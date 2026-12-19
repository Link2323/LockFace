#include "authentication_coordinator.h"
#include "../common/ipc_protocol.h"
#include "../common/logger.h"
#include "../common/recognizer_profile.h"
#include "../common/registry_util.h"
#include "../common/secure_clear.h"
#include "../vision/liveness_types.h"

namespace facelogin {

static void SecureClearMatchPassword(std::optional<CredentialStore::MatchResult>& match) {
    if (match) {
        SecureClearWString(match->password);
    }
}

BindingDecision AuthenticationCoordinator::VerifyIdentityBinding(
    CredentialRepository::Round& templates,
    const std::vector<float>& embedding, unsigned int bindingIndex,
    float preNorm, float yawDeg, float pitchDeg,
    unsigned int expectedBindings, DWORD workerPid, unsigned int probe,
    std::optional<CredentialStore::IdentityMatch>& lockedIdentity,
    std::wstring& initialSid, float* identityMissDistance,
    LearningSample* roundBest) const {
    float bestDistance = -1.0f;
    auto identity = templates.Match(embedding, m_config.match_threshold, bestDistance);
    const auto logMatch = [&](const wchar_t* verdict) {
        FACELOGIN_INFO(L"Match diagnostic: pid=%lu probe=%u binding=%u verdict=%s "
                       L"distance=%.4f threshold=%.4f",
                       workerPid, probe, bindingIndex + 1, verdict, bestDistance,
                       EmbeddingThresholdForDim(m_config.match_threshold, embedding.size()));
    };
    if (!identity) {
        logMatch(L"retry");
        // Track the closest miss of the round for the failure log: "0.81
        // against 0.80" (marginal capture conditions) is a different problem
        // from "0.95" (wrong face / broken enrollment).
        if (identityMissDistance && bestDistance >= 0.0f &&
            (*identityMissDistance < 0.0f || bestDistance < *identityMissDistance)) {
            *identityMissDistance = bestDistance;
        }
        return BindingDecision{BindingDecisionKind::Retry, {}};
    }

    if (roundBest && m_config.ema_learning &&
        (!roundBest->faceId || identity->distance < roundBest->distance)) {
        roundBest->sid = identity->sid;
        roundBest->username = identity->username;
        roundBest->faceId = identity->faceId;
        roundBest->faceLabel = identity->faceLabel;
        roundBest->embedding = embedding;
        roundBest->distance = identity->distance;
        roundBest->norm = preNorm;
        roundBest->probeYawDeg = yawDeg;
        roundBest->probePitchDeg = pitchDeg;
        // Landing clarity of THIS frame: how much the hit slot beat the
        // account's second-nearest face (negative secondFaceDistance = the
        // account has a single comparable face — no wrong-slot risk).
        roundBest->faceMargin = (identity->secondFaceDistance >= 0.0f)
            ? (identity->secondFaceDistance - identity->distance)
            : 1e9f;
        roundBest->accountFaces = templates.Distances(identity->sid, embedding);
    }

    if (bindingIndex == 0) {
        if (lockedIdentity) {
            logMatch(L"reject");
            return BindingDecision{BindingDecisionKind::Reject,
                                   L"身份验证状态异常，请使用密码登录"};
        }
        if (identity->sid.empty()) {
            logMatch(L"reject");
            FACELOGIN_ERROR(L"Matched credential has an empty SID — enrollment data is invalid");
            return BindingDecision{BindingDecisionKind::Reject,
                                   L"身份数据无效，请使用密码登录并重新录入人脸"};
        }
        initialSid = identity->sid;
        lockedIdentity = std::move(identity);
        logMatch(L"accept");
        FACELOGIN_INFO(L"Identity locked: %s (distance=%.4f) [1/%u]",
                       lockedIdentity->username.c_str(), lockedIdentity->distance,
                       expectedBindings);
        return BindingDecision{BindingDecisionKind::Accept, {}};
    }

    if (!lockedIdentity || bindingIndex > 2 || identity->sid.empty() ||
        identity->sid != initialSid) {
        logMatch(L"reject");
        FACELOGIN_WARN(L"Identity changed during anti-spoof — rejecting face swap");
        return BindingDecision{BindingDecisionKind::Reject,
                               L"活体验证期间人脸不匹配，请重试"};
    }

    logMatch(L"accept");
    // Binding evidence is "same SID as the locked frame"; the RID tail is
    // enough here, the full SID stays on the CP log's success line.
    const size_t lastDash = initialSid.rfind(L'-');
    const std::wstring sidTail = lastDash == std::wstring::npos
                                     ? initialSid
                                     : initialSid.substr(lastDash + 1);
    FACELOGIN_INFO(L"Identity confirmed: sid=…-%s [%u/%u]", sidTail.c_str(),
                   bindingIndex + 1, expectedBindings);
    return BindingDecision{BindingDecisionKind::Accept, {}};
}

bool AuthenticationCoordinator::SendStatusMessage(const std::wstring& text) {
    // STATUS is advisory UI text. Message-mode pipes preserve ordering, and
    // the Credential Provider keeps an event-driven read pending, so forcing
    // FlushFileBuffers here only blocks the authentication supervisor until
    // LogonUI consumes a non-terminal update. Terminal messages use the
    // explicit bounded ACK contract below.
    return m_pipeServer.WriteMessage(
        std::wstring(ipc::MSG_STATUS_PREFIX) + text);
}

bool AuthenticationCoordinator::SendTerminalMessage(const std::wstring& message) {
    return m_pipeServer.SendAcknowledgedMessage(message, ipc::MSG_AUTH_ACK);
}

bool AuthenticationCoordinator::SendAuthErrorMessage(const std::wstring& message) {
    return SendTerminalMessage(ipc::BuildAuthErrorMessage(message));
}

bool AuthenticationCoordinator::ProcessAuthRequest() {
    const auto authDeadline = ipc::MakeAuthDeadline();
    CredentialRepository::Round templates(m_repository);
    if (ipc::RemainingAuthTimeMs(authDeadline) == 0) {
        SendTerminalMessage(ipc::MSG_AUTH_TIMEOUT);
        return false;
    }
    if (!templates.valid) {
        FACELOGIN_ERROR(L"Authentication template decryption failed");
        SendAuthErrorMessage(L"账户凭据不可用，请使用密码登录");
        return false;
    }
    if (templates.Count() == 0) {
        FACELOGIN_WARN(L"No registered users");
        SendAuthErrorMessage(L"没有注册用户");
        return false;
    }

    std::optional<CredentialStore::IdentityMatch> lockedIdentity;
    std::wstring initialSid;
    AuthWorkerResult workerResult;
    float identityMissDistance = -1.0f;
    LearningSample roundBest;
    SecureVectorGuard<float> roundBestGuard(roundBest.embedding);   // best frame of the round, learning candidate
    // Tier snapshot at round start: the acquired worker was spawned with
    // this generation's config, and a mid-round reload must not shift log
    // denominators under an in-flight exchange.
    const unsigned int expectedBindings =
        static_cast<unsigned int>(BindingCountRequired(m_config.unlock_frames));
    // Outlives the residency-use scope below: the success path reaps the
    // worker only after AUTH_SUCCESS has been delivered to the CP.
    std::shared_ptr<AuthWorkerClient> worker;

    {
        // Prevent SESSION_UNLOCK from killing the worker between the public
        // request and its terminal response. The worker itself owns all model
        // and camera objects; this guard protects only the parent control
        // channel and lifecycle state.
        auto backendUse = m_residency.Acquire(authDeadline, [this] {
            SendStatusMessage(L"正在加载模型...");
        });
        worker = backendUse.worker;
        if (ipc::RemainingAuthTimeMs(authDeadline) == 0) {
            workerResult.outcome = AuthOutcome::TimedOut;
        } else if (!worker || !worker->IsReady()) {
            const auto& loadError = backendUse.error;
            FACELOGIN_ERROR(L"Authentication worker is not ready");
            workerResult.errorMessage = loadError.empty()
                ? L"认证工作进程加载失败，请使用密码登录"
                : loadError;
        } else {
            AuthWorkerCallbacks callbacks;
            callbacks.reportStatus = [this](const std::wstring& text) {
                SendStatusMessage(text);
            };
            callbacks.isCancelled = [this]() {
                return !m_running || m_pipeServer.IsClientDisconnected();
            };
            callbacks.verifyBinding = [this, &templates, &lockedIdentity, &initialSid,
                                       &identityMissDistance, &roundBest,
                                       expectedBindings, workerPid = worker->ProcessId(), probe = 0u](
                const std::vector<float>& embedding, unsigned int bindingIndex,
                float preNorm, float yawDeg, float pitchDeg) mutable {
                return VerifyIdentityBinding(templates, embedding, bindingIndex, preNorm,
                                             yawDeg, pitchDeg, expectedBindings, workerPid, ++probe,
                                             lockedIdentity, initialSid,
                                             &identityMissDistance, &roundBest);
            };
            workerResult = worker->Authenticate(std::move(callbacks), authDeadline);
        }
    }

    // Every worker has handled at most one request. The replacement decision
    // follows the complete parent-side result: a valid worker success can
    // still fail closed if the SID/credential disappeared before the single
    // final decrypt or if the public pipe breaks. In those cases preload a
    // fresh worker only when the lifecycle still says the desktop is locked.
    switch (workerResult.outcome) {
    case AuthOutcome::Cancelled:
        m_residency.WorkerConsumed(true);
        return false;
    case AuthOutcome::TimedOut:
        m_residency.WorkerConsumed(true);
        FACELOGIN_INFO(L"Authentication timed out in worker");
        SendTerminalMessage(ipc::MSG_AUTH_TIMEOUT);
        return false;
    case AuthOutcome::Failed:
    default: {
        m_residency.WorkerConsumed(true);
        const std::wstring message = workerResult.errorMessage.empty()
            ? L"认证工作进程执行失败，请使用密码登录"
            : workerResult.errorMessage;
        if (identityMissDistance >= 0.0f) {
            FACELOGIN_WARN(L"Authentication worker failed: %s (closest identity distance=%.3f, threshold=%.3f)",
                           message.c_str(), identityMissDistance, m_config.match_threshold);
        } else {
            FACELOGIN_WARN(L"Authentication worker failed: %s", message.c_str());
        }
        SendAuthErrorMessage(message);
        return false;
    }
    case AuthOutcome::Succeeded:
        break;
    }
    if (!lockedIdentity) {
        m_residency.WorkerConsumed(true);
        FACELOGIN_ERROR(L"Worker reported success without a parent-bound identity");
        SendAuthErrorMessage(L"身份验证状态异常，请使用密码登录");
        return false;
    }

    if (ipc::RemainingAuthTimeMs(authDeadline) == 0) {
        m_residency.WorkerConsumed(true);
        SendTerminalMessage(ipc::MSG_AUTH_TIMEOUT);
        return false;
    }

    auto credential = templates.Credential(*lockedIdentity);
    if (!credential) {
        m_residency.WorkerConsumed(true);
        FACELOGIN_ERROR(L"Authorized identity could not provide a password credential");
        SendAuthErrorMessage(L"账户凭据不可用，请使用密码登录");
        return false;
    }
    if (ipc::RemainingAuthTimeMs(authDeadline) == 0) {
        SecureClearMatchPassword(credential);
        m_residency.WorkerConsumed(true);
        SendTerminalMessage(ipc::MSG_AUTH_TIMEOUT);
        return false;
    }

    std::wstring domain = L".";
    wchar_t computerName[MAX_COMPUTERNAME_LENGTH + 1] = {};
    DWORD size = ARRAYSIZE(computerName);
    if (GetComputerNameW(computerName, &size)) domain = computerName;

    std::wstring message = ipc::BuildAuthSuccessMessage(
        credential->sid, credential->upn, domain, credential->username,
        credential->password);
    // The CP acknowledges as soon as it has copied and scrubbed the transport
    // buffer, before entering LogonUI callbacks. This bounded handshake
    // replaces the former unbounded FlushFileBuffers call.
    const bool writeOk = SendTerminalMessage(message);
    SecureClearWString(message);
    if (!writeOk) {
        m_residency.WorkerConsumed(true);
        FACELOGIN_WARN(L"Failed to send authentication credentials");
        SecureClearMatchPassword(credential);
        return false;
    }

    // Learning candidate: a memory-only push; the learner thread waits out
    // the post-unlock busy window before any work (template_learner.h).
    m_repository.SubmitLearningCandidate(roundBest);

    // The worker self-terminated when it sent AuthSucceeded; reclaim its Job
    // only now. CompleteTerminal used to run inside Authenticate(), placing
    // the process-teardown wait (0–2 ms dev machine, 15–40 ms slow machine)
    // between the match verdict and AUTH_SUCCESS. Delivery — the ACK above —
    // is the critical path; the reap is not.
    const auto reapStart = std::chrono::steady_clock::now();
    worker->Stop();
    workerResult.cleanupMs = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - reapStart).count();

    FACELOGIN_INFO(L"Authentication template decrypt/parse: %.3f ms", templates.decryptMs);
    FACELOGIN_INFO(L"Credentials sent for %s\\%s", domain.c_str(),
                   credential->username.c_str());
    FACELOGIN_INFO(L"Identity binding complete: user=%s, distance=%.4f, same_sid=%u/%u",
                   credential->username.c_str(), lockedIdentity->distance,
                   expectedBindings, expectedBindings);
    if (workerResult.hasTiming) {
        FACELOGIN_INFO(L"Authentication worker timing: camera_init=%.1f ms, pipeline=%.1f ms, total=%.1f ms; supervisor=%.1f ms, cleanup=%.1f ms",
                       workerResult.timing.cameraInitMs,
                       workerResult.timing.pipelineMs,
                       workerResult.timing.totalMs,
                       workerResult.supervisorElapsedMs,
                       workerResult.cleanupMs);
    }
    SecureClearMatchPassword(credential);
    // A successful public credential handoff does not speculatively start a
    // second model worker. If Windows rejects the credential and sends another
    // AUTH_REQUEST, the ordinary fallback starts one then.
    m_residency.WorkerConsumed(false);
    WriteRegDword(REGVAL_USER_LOGGED_IN, 1);
    return true;
}

} // namespace facelogin
