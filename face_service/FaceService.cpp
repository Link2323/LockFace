#include "../common/ui_language.h"
#include "FaceService.h"
#include "auth_pipeline.h"
#include "../vision/face_align.h"
#include "../common/logger.h"
#include "../common/ipc_protocol.h"
#include "../common/registry_util.h"
#include "../common/config_util.h"
#include "../common/data_path.h"
#include "../common/acl_util.h"
#include "../common/secure_clear.h"
#include "../common/dpapi_util.h"
#include "../common/text_util.h"
#include "../common/json_util.h"
#include "../common/embedding_math.h"
#include "../common/time_util.h"
#include "enrollment_manager.h"
#include <shlobj.h>
#include <algorithm>
#include <chrono>
#include <ctime>
#include <sstream>
#include <thread>
#include <vector>
#include <wtsapi32.h>

#pragma comment(lib, "wtsapi32.lib")

namespace facelogin {

static constexpr wchar_t SERVICE_NAME[] = L"LockFaceService";

// Decide whether the service should preload models immediately. At the sign-in
// screen or an already-locked console we preserve cold-logon responsiveness;
// when the service starts while the desktop is already unlocked, it stays in
// the low-memory state until WTS_SESSION_LOCK (AUTH_REQUEST is the fallback).
static bool ShouldPreloadModelsAtStartup() {
    const DWORD sessionId = WTSGetActiveConsoleSessionId();
    if (sessionId == 0xFFFFFFFF) return true;

    LPWSTR buffer = nullptr;
    DWORD bytes = 0;
    if (WTSQuerySessionInformationW(WTS_CURRENT_SERVER_HANDLE, sessionId,
                                    WTSSessionInfoEx, &buffer, &bytes)) {
        bool shouldPreload = true;
        const auto* info = reinterpret_cast<const WTSINFOEXW*>(buffer);
        if (bytes >= sizeof(WTSINFOEXW) && info->Level == 1) {
            const auto& level = info->Data.WTSInfoExLevel1;
            if (level.UserName[0] != L'\0') {
                if (level.SessionFlags == WTS_SESSIONSTATE_UNLOCK) {
                    shouldPreload = false;
                } else if (level.SessionFlags == WTS_SESSIONSTATE_LOCK) {
                    shouldPreload = true;
                } else {
                    shouldPreload = ReadRegDword(REGVAL_USER_LOGGED_IN, 0) == 0;
                }
            }
        }
        WTSFreeMemory(buffer);
        return shouldPreload;
    }

    // Fail toward availability when state cannot be queried. The registry is
    // only a hint and AUTH_REQUEST remains a second-chance load trigger.
    return ReadRegDword(REGVAL_USER_LOGGED_IN, 0) == 0;
}

static void SecureClearMatchPassword(std::optional<CredentialStore::MatchResult>& match) {
    if (match) {
        SecureClearWString(match->password);
    }
}

FaceService::~FaceService() {
    m_residency.Stop();

}

void WINAPI FaceService::ServiceMain(DWORD argc, LPWSTR* argv) {
    UNREFERENCED_PARAMETER(argc);
    UNREFERENCED_PARAMETER(argv);

    FaceService service;

    service.m_hStatus = RegisterServiceCtrlHandlerExW(
        SERVICE_NAME, HandlerEx, &service);

    if (!service.m_hStatus) {
        FACELOGIN_ERROR(L"RegisterServiceCtrlHandler failed: %lu", GetLastError());
        return;
    }

    service.m_status.dwServiceType = SERVICE_WIN32_OWN_PROCESS;
    service.m_status.dwCurrentState = SERVICE_START_PENDING;
    service.m_status.dwControlsAccepted = SERVICE_ACCEPT_STOP | SERVICE_ACCEPT_SHUTDOWN
        | SERVICE_ACCEPT_SESSIONCHANGE;
    service.m_status.dwWin32ExitCode = NO_ERROR;
    service.m_status.dwServiceSpecificExitCode = 0;
    service.m_status.dwCheckPoint = 0;
    service.m_status.dwWaitHint = 10000;
    SetServiceStatus(service.m_hStatus, &service.m_status);

    if (!service.Initialize()) {
        service.m_status.dwCurrentState = SERVICE_STOPPED;
        service.m_status.dwWin32ExitCode = ERROR_SERVICE_SPECIFIC_ERROR;
        service.m_status.dwServiceSpecificExitCode = 1;
        SetServiceStatus(service.m_hStatus, &service.m_status);
        return;
    }

    service.m_status.dwCurrentState = SERVICE_RUNNING;
    SetServiceStatus(service.m_hStatus, &service.m_status);

    FACELOGIN_INFO(L"LockFaceService started");

    service.Run();
    // HandlerEx only requested the stop. Perform joins, job teardown and pipe
    // destruction on this service-main thread so SCM control delivery never
    // waits on a synchronous I/O operation.
    service.Stop();

    service.m_status.dwCurrentState = SERVICE_STOPPED;
    service.m_status.dwWin32ExitCode = NO_ERROR;
    SetServiceStatus(service.m_hStatus, &service.m_status);
    FACELOGIN_INFO(L"LockFaceService stopped");
}

DWORD WINAPI FaceService::HandlerEx(DWORD control, DWORD eventType,
                                     LPVOID eventData, LPVOID context) {

    auto* pService = static_cast<FaceService*>(context);

    switch (control) {
    case SERVICE_CONTROL_STOP:
    case SERVICE_CONTROL_SHUTDOWN:
        pService->m_status.dwCurrentState = SERVICE_STOP_PENDING;
        pService->m_status.dwControlsAccepted = 0;
        pService->m_status.dwWaitHint = 20000;
        pService->m_status.dwCheckPoint = 1;
        SetServiceStatus(pService->m_hStatus, &pService->m_status);
        pService->RequestStop();
        return NO_ERROR;
    case SERVICE_CONTROL_SESSIONCHANGE: {
        // Session notifications drive model residency. HandlerEx only queues a
        // lifecycle request; the model worker performs all heavy work.
        auto* evt = reinterpret_cast<WTSSESSION_NOTIFICATION*>(eventData);
        if (evt && evt->cbSize == sizeof(WTSSESSION_NOTIFICATION)
            && evt->dwSessionId == WTSGetActiveConsoleSessionId()) {
            if (eventType == WTS_SESSION_LOGON) {
                FACELOGIN_INFO(L"Session LOGON: session=%lu → UserLoggedIn=1",
                              evt->dwSessionId);
                WriteRegDword(REGVAL_USER_LOGGED_IN, 1);
                pService->m_residency.RequestUnload(L"session logon");
            } else if (eventType == WTS_SESSION_LOGOFF) {
                FACELOGIN_INFO(L"Session LOGOFF: session=%lu → UserLoggedIn=0",
                              evt->dwSessionId);
                // UserLoggedIn=0 drives the service's own model-preload
                // decision on the next logon (ShouldPreloadModels) — the
                // credential provider no longer reads it (cold-boot auto-
                // trigger removed 2026-08; recognition waits for input).
                WriteRegDword(REGVAL_USER_LOGGED_IN, 0);
                pService->m_residency.RequestLoad(L"session logoff");
            } else if (eventType == WTS_SESSION_LOCK) {
                // The queued model request logs itself ("Model load
                // requested: session lock") — no extra line here.
                pService->m_residency.RequestLoad(L"session lock");
            } else if (eventType == WTS_SESSION_UNLOCK) {
                pService->m_residency.RequestUnload(L"session unlock");
            } else {
                // Connect/disconnect and remote-session events are not part of
                // the active-console face-auth lifecycle.
                FACELOGIN_DEBUG(L"Session change ignored: eventType=%lu", eventType);
            }
        }
        return NO_ERROR;
    }
    case SERVICE_CONTROL_INTERROGATE:
        SetServiceStatus(pService->m_hStatus, &pService->m_status);
        return NO_ERROR;
    default:
        return ERROR_CALL_NOT_IMPLEMENTED;
    }
}

bool FaceService::Initialize() {
    // Resolve the data directory through the security whitelist check
    // (security #3 — DataPath registry redirection defense). The registry
    // DataPath value is trusted only if it points at a allow-listed location
    // (EXE dir in production; EXE dir / ProgramData / hint in development).
    // A rejected path is fail-closed: the service refuses to start rather
    // than load models / users.dat from an attacker-controlled directory.
    {
        std::wstring reason;
        m_dataDir = ResolveSecureDataDir(L"", &reason);
        if (m_dataDir.empty()) {
            FACELOGIN_ERROR(L"Refusing to start — data directory rejected: %s",
                            reason.c_str());
            return false;
        }
    }
    // Create or heal the data directory with a locked-down DACL (see
    // common/acl_util.h): this cuts the loose %ProgramData% inheritance and
    // loose trusted-owner directory. Low-privilege owners are rejected, not
    // taken over. The developer's own
    // build tree (development mode with the data directory at the EXE dir)
    // is left untouched — tightening it would lock the developer out of
    // their own build output. `data\` is secured separately from its parent
    // because it and its files may carry explicit loose ACEs that parent
    // propagation does not override. Its entire subtree excludes Users,
    // mirroring the installer's SetDataDirectoryACL posture.
    const bool devOwnTree = !IsProductionExePath() &&
                            lstrcmpiW(m_dataDir.c_str(), GetExeDirPath().c_str()) == 0;
    if (devOwnTree) {
        CreateDirectoryW(m_dataDir.c_str(), nullptr);
    } else if (!EnsureSecureDirectory(m_dataDir) ||
               !EnsureSecureDirectory(m_dataDir + L"\\data", /*allowUserRead=*/false)) {
        FACELOGIN_ERROR(L"Refusing to start — cannot secure data directory: %s",
                        m_dataDir.c_str());
        return false;
    }
    m_modelsDir = m_dataDir + L"\\models";

    // Attach the log file before LoadConfig: LoadConfig logs the active
    // config (incl. the PAD threshold) exactly once per load, and calling it
    // before SetLogFile silently dropped the startup line — leaving the
    // pipeline's per-auth echo as the only record of the active threshold.
    std::wstring logPath = m_dataDir + L"\\log\\service.log";
    Logger::Instance().SetLogFile(logPath);
    Logger::Instance().SetMinLevel(LogLevel::Info);

    // Load configuration from config.json (defaults when the file is absent).
    // Must happen before camera init — the configured camera_device is used
    // below.
    m_config = LoadConfig(m_dataDir);

    FACELOGIN_INFO(L"=== LockFaceService initializing ===");
    FACELOGIN_INFO(L"Data dir: %s", m_dataDir.c_str());
    FACELOGIN_INFO(L"Models dir: %s", m_modelsDir.c_str());

    m_repository = std::make_unique<CredentialRepository>(m_dataDir);
    if (!m_repository->Initialize(m_config)) return false;

    m_pipeServer = std::make_unique<PipeServer>();

    // The parent owns no camera or ONNX session. Each worker handles one request.
    FACELOGIN_INFO(L"Authentication worker will initialize DirectShow on demand%s",
                   m_config.camera_device.empty() ? L"" : L" (configured device)");

    AuthenticationResidency::WorkerLoader loader = [this](const AppConfig& config, std::wstring& error) {
        return LoadAuthenticationWorker(config, error);
    };
    if (!m_residency.Start(m_config, std::move(loader))) {
        FACELOGIN_ERROR(L"Failed to start model lifecycle worker");
        return false;
    }

    const bool preload = ShouldPreloadModelsAtStartup();
    if (preload) {
        m_residency.RequestLoad(L"service startup / sign-in screen");
    } else {
        FACELOGIN_INFO(L"Unlocked desktop detected at startup — models remain unloaded until lock");
    }

    FACELOGIN_INFO(L"Liveness method: antispoof (mandatory, fail-closed; session-aware model residency)");
    FACELOGIN_INFO(L"Match threshold: %.3f", m_config.match_threshold);
    FACELOGIN_INFO(L"Initialization complete (pipe listening; model worker ready)");

    return true;
}

// ============================================================================
// Session-aware model residency
// ============================================================================

std::shared_ptr<AuthWorkerClient> FaceService::LoadAuthenticationWorker(
    const AppConfig& appConfig, std::wstring& errorMessage) {
    auth_worker::WorkerConfig workerConfig;
    // The production service remains in Session 0, where the worker always
    // uses the proven DirectShow path.
    workerConfig.cameraRotation = appConfig.camera_rotation;
    workerConfig.antiSpoofThreshold = appConfig.anti_spoof_threshold;
    workerConfig.authTimeoutSeconds = ipc::AUTH_TIMEOUT_SECONDS;
    workerConfig.cameraDevice = Utf8ToWstr(appConfig.camera_device);
    workerConfig.unlockFrames = appConfig.unlock_frames;

    auto worker = std::make_shared<AuthWorkerClient>(std::move(workerConfig));
    if (!worker->Start(errorMessage)) return {};
    return worker;
}

void FaceService::Run() {
    m_running = true;
    ULONGLONG nextWithdrawalRetry = GetTickCount64() + 30000;

    while (m_running) {
        if (GetTickCount64() >= nextWithdrawalRetry) {
            m_repository->RetryWithdrawals();
            nextWithdrawalRetry = GetTickCount64() + 30000;
        }
        if (!m_pipeServer->WaitForClient(30000)) {
            if (!m_running) break;
            continue;
        }

        std::wstring request;
        SecureWStringGuard requestGuard(request);
        if (!m_pipeServer->ReadMessage(request, 30000)) {
            m_pipeServer->Disconnect();
            continue;
        }

        // Requests can contain a plaintext enrollment password. Never log payloads.
        FACELOGIN_DEBUG(L"Received pipe request");

        if (request.compare(0, wcslen(enrollment::kRequestPrefix), enrollment::kRequestPrefix) == 0) {
            std::wstring response(enrollment::kError);
            enrollment::Request operation;
            enrollment::Snapshot snapshot;
            std::wstring callerSid;
            if (m_pipeServer->IsClientPrivileged() && DpapiUtil::IsSystemContext() &&
                m_pipeServer->GetClientSid(callerSid) && enrollment::DecodeRequest(request, operation)) {
                const bool ok = m_repository->Execute(callerSid, operation, snapshot);
                if (ok && !enrollment::EncodeSnapshot(snapshot, response)) response = enrollment::kError;
            }
            SecureClearWString(request);
            SendControlResponse(response);
            m_pipeServer->Disconnect();
            continue;
        }
        const std::wstring protectPrefix(ipc::MSG_PROTECT_PASSWORD_PREFIX);
        if (request.compare(0, protectPrefix.size(), protectPrefix) == 0) {
            std::wstring response(ipc::MSG_PROTECT_PASSWORD_ERROR);
            const size_t chars = request.size() - protectPrefix.size();
            if (m_pipeServer->IsClientPrivileged() && DpapiUtil::IsSystemContext() &&
                chars > 0 && chars <= ipc::MAX_PASSWORD_CHARS &&
                request.find(L'\0') == std::wstring::npos) {
                const auto encrypted = DpapiUtil::Protect(
                    reinterpret_cast<const uint8_t*>(request.data() + protectPrefix.size()),
                    chars * sizeof(wchar_t));
                if (!encrypted.empty() && encrypted.size() <= 4096) {
                    response = ipc::MSG_PROTECT_PASSWORD_OK_PREFIX;
                    constexpr wchar_t hex[] = L"0123456789ABCDEF";
                    for (uint8_t byte : encrypted) {
                        response.push_back(hex[byte >> 4]);
                        response.push_back(hex[byte & 15]);
                    }
                }
            }
            SecureClearWString(request);
            SendControlResponse(response);
            m_pipeServer->Disconnect();
        }
        else if (request.starts_with(ipc::MSG_WITHDRAW_CONSENT_PREFIX)) {
            std::wstring sid, callerSid;
            bool deleted = false;
            // Bind withdrawal to the actual caller, never a self-reported SID.
            if (m_pipeServer->IsClientPrivileged() && DpapiUtil::IsSystemContext() &&
                m_pipeServer->GetClientSid(callerSid) &&
                ipc::ParseWithdrawConsent(request, sid) && sid == callerSid) {
                deleted = m_repository->Withdraw(sid);
            }
            SendControlResponse(deleted ? ipc::MSG_WITHDRAW_CONSENT_OK : ipc::MSG_WITHDRAW_CONSENT_ERROR);
            m_pipeServer->Disconnect();
        }
        else if (request.compare(0, wcslen(ipc::MSG_DELETE_ENROLLMENT_PREFIX),
                                 ipc::MSG_DELETE_ENROLLMENT_PREFIX) == 0) {
            std::wstring sid;
            uint32_t faceId = 0;
            bool deleted = false;
            if (m_pipeServer->IsClientPrivileged() &&
                ipc::ParseDeleteEnrollment(request, sid, faceId)) {
                deleted = m_repository->Delete(sid, faceId);
            }
            SendControlResponse(deleted ? ipc::MSG_DELETE_ENROLLMENT_OK
                                        : ipc::MSG_DELETE_ENROLLMENT_ERROR);
            m_pipeServer->Disconnect();
        }
        else if (request == ipc::MSG_RELOAD_DB) {
            // Honor LoadDatabase()'s return value: a corrupt users.dat (bad
            // magic, length fields out of range, truncated read) returns false
            // and clears the in-memory user list. Reporting success here would
            // leave the service with an empty database while logging "reloaded",
            // causing every subsequent auth to fail as "no registered users"
            // until the service is restarted. Surface the failure instead.
            const bool reloaded = m_repository->Reload();
            if (reloaded) {
                if (!SendControlResponse(ipc::MSG_RELOAD_OK)) {
                    FACELOGIN_WARN(L"RELOAD_DB: control response delivery failed");
                }
                m_pipeServer->Disconnect();
                FACELOGIN_INFO(L"Database reloaded");
            } else {
                if (!SendControlResponse(ipc::MSG_CONFIG_RELOAD_ERROR)) {
                    FACELOGIN_WARN(L"RELOAD_DB: failure response delivery failed");
                }
                m_pipeServer->Disconnect();
                FACELOGIN_ERROR(L"Database reload failed — users.dat parse error; "
                                L"authentication disabled until a valid reload");
            }
        }
        else if (request == ipc::MSG_CONFIG_RELOAD) {
            AppConfig reloadedConfig = LoadConfig(m_dataDir);
            m_config = std::move(reloadedConfig);
            m_repository->ConfigureLearning(m_config);

            const bool modelStateOk = m_residency.ReloadConfig(m_config);

            if (!SendControlResponse(modelStateOk
                    ? ipc::MSG_CONFIG_RELOAD_OK
                    : ipc::MSG_CONFIG_RELOAD_ERROR)) {
                FACELOGIN_WARN(L"CONFIG_RELOAD: control response delivery failed");
            }
            m_pipeServer->Disconnect();
            FACELOGIN_INFO(L"Configuration reloaded: thr=%.2f antiSpoof=%.3f rotation=%d",
                          m_config.match_threshold, m_config.anti_spoof_threshold,
                          m_config.camera_rotation);
        }
        else if (request == ipc::MSG_LEARNING_STATUS) {
            // Read-only observability query from the console's learning
            // view. In-memory snapshot + era windows; both are owned by this
            // (public-pipe) thread, so no extra locking is needed beyond the
            // learner's own status critical section.
            if (!SendControlResponse(m_repository->BuildLearningStatusJson())) {
                FACELOGIN_WARN(L"LEARNING_STATUS: response delivery failed");
            }
            m_pipeServer->Disconnect();
        }
        else if (request == ipc::MSG_AUTH_REQUEST) {
            FACELOGIN_INFO(L"Received request: AUTH_REQUEST");
            ProcessAuthRequest();
            m_pipeServer->Disconnect();
        }
        else {
            FACELOGIN_WARN(L"Unknown pipe request");
            m_pipeServer->Disconnect();
        }
    }
}

// Session events arrive via HandlerEx → SERVICE_CONTROL_SESSIONCHANGE.
// eventType carries WTS_SESSION_LOGON / WTS_SESSION_LOGOFF.
// eventData is a WTSSESSION_NOTIFICATION with the session ID.
// We only care about the console session (session 1).

void FaceService::Stop() {
    m_running = false;
    if (m_pipeServer) {
        m_pipeServer->RequestShutdown();
    }
    if (m_repository) m_repository->StopLearning();
    m_residency.Stop();
    if (m_pipeServer) {
        m_pipeServer->Close();
    }
}

void FaceService::RequestStop() {
    m_running = false;
    if (m_pipeServer) {
        m_pipeServer->RequestShutdown();
    }
}

// ============================================================================
// Shared auth-session helpers (public pipe + identity binding)
// ============================================================================

BindingDecision FaceService::VerifyIdentityBinding(
    CredentialRepository::Round& templates,
    const std::vector<float>& embedding, unsigned int bindingIndex,
    float preNorm, float yawDeg, float pitchDeg,
    unsigned int expectedBindings,
    std::optional<CredentialStore::IdentityMatch>& lockedIdentity,
    std::wstring& initialSid, float* identityMissDistance,
    LearningSample* roundBest) const {
    float bestDistance = -1.0f;
    auto identity = templates.Match(embedding, m_config.match_threshold, bestDistance);
    if (!identity) {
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
            return BindingDecision{BindingDecisionKind::Reject,
                                   L"身份验证状态异常，请使用密码登录"};
        }
        if (identity->sid.empty()) {
            FACELOGIN_ERROR(L"Matched credential has an empty SID — enrollment data is invalid");
            return BindingDecision{BindingDecisionKind::Reject,
                                   L"身份数据无效，请使用密码登录并重新录入人脸"};
        }
        initialSid = identity->sid;
        lockedIdentity = std::move(identity);
        FACELOGIN_INFO(L"Identity locked: %s (distance=%.4f) [1/%u]",
                       lockedIdentity->username.c_str(), lockedIdentity->distance,
                       expectedBindings);
        return BindingDecision{BindingDecisionKind::Accept, {}};
    }

    if (!lockedIdentity || bindingIndex > 2 || identity->sid.empty() ||
        identity->sid != initialSid) {
        FACELOGIN_WARN(L"Identity changed during anti-spoof — rejecting face swap");
        return BindingDecision{BindingDecisionKind::Reject,
                               L"活体验证期间人脸不匹配，请重试"};
    }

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

bool FaceService::SendStatusMessage(const std::wstring& text) {
    // STATUS is advisory UI text. Message-mode pipes preserve ordering, and
    // the Credential Provider keeps an event-driven read pending, so forcing
    // FlushFileBuffers here only blocks the authentication supervisor until
    // LogonUI consumes a non-terminal update. Terminal messages use the
    // explicit bounded ACK contract below.
    return m_pipeServer->WriteMessage(
        std::wstring(ipc::MSG_STATUS_PREFIX) + text);
}

bool FaceService::SendTerminalMessage(const std::wstring& message) {
    return SendAcknowledgedMessage(message, ipc::MSG_AUTH_ACK);
}

bool FaceService::SendControlResponse(const std::wstring& message) {
    return SendAcknowledgedMessage(message, ipc::MSG_CONTROL_ACK);
}

bool FaceService::SendAcknowledgedMessage(const std::wstring& message,
                                          const wchar_t* expectedAck) {
    if (!m_pipeServer->WriteMessage(message)) return false;

    std::wstring ack;
    if (!m_pipeServer->ReadMessage(ack, ipc::PIPE_ACK_TIMEOUT_MS)) {
        FACELOGIN_WARN(L"Pipe response ACK not received within %lu ms",
                       ipc::PIPE_ACK_TIMEOUT_MS);
        return false;
    }
    const bool valid = ack == expectedAck;
    if (!valid) {
        FACELOGIN_WARN(L"Unexpected pipe response ACK");
    }
    SecureClearWString(ack);
    return valid;
}

bool FaceService::SendAuthErrorMessage(const std::wstring& message) {
    return SendTerminalMessage(ipc::BuildAuthErrorMessage(message));
}

bool FaceService::ProcessAuthRequest() {
    const auto authDeadline = ipc::MakeAuthDeadline();
    CredentialRepository::Round templates(*m_repository);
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
                return !m_running || m_pipeServer->IsClientDisconnected();
            };
            callbacks.verifyBinding = [this, &templates, &lockedIdentity, &initialSid,
                                       &identityMissDistance, &roundBest,
                                       expectedBindings](
                const std::vector<float>& embedding, unsigned int bindingIndex,
                float preNorm, float yawDeg, float pitchDeg) {
                return VerifyIdentityBinding(templates, embedding, bindingIndex, preNorm,
                                             yawDeg, pitchDeg, expectedBindings,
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
    m_repository->SubmitLearningCandidate(roundBest);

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

bool FaceService::Install(const std::wstring& exePath) {
    SC_HANDLE hSCManager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ALL_ACCESS);
    if (!hSCManager) {
        FACELOGIN_ERROR(L"OpenSCManager failed: %lu", GetLastError());
        return false;
    }

    SC_HANDLE hService = CreateServiceW(
        hSCManager, SERVICE_NAME, facelogin::ui::Text(L"LockFace 人脸认证服务"),
        SERVICE_ALL_ACCESS, SERVICE_WIN32_OWN_PROCESS,
        SERVICE_AUTO_START, SERVICE_ERROR_NORMAL,
        exePath.c_str(), nullptr, nullptr, nullptr,
        nullptr, nullptr);

    if (!hService) {
        DWORD err = GetLastError();
        if (err != ERROR_SERVICE_EXISTS) {
            FACELOGIN_ERROR(L"CreateService failed: %lu", err);
            CloseServiceHandle(hSCManager);
            return false;
        }
        hService = OpenServiceW(hSCManager, SERVICE_NAME, SERVICE_ALL_ACCESS);
        if (!hService) {
            CloseServiceHandle(hSCManager);
            return false;
        }
    }

    SERVICE_DESCRIPTIONW desc = {};
    desc.lpDescription = const_cast<LPWSTR>(
        facelogin::ui::Text(L"LockFace — 基于人脸识别的 Windows 登录认证服务"));
    ChangeServiceConfig2W(hService, SERVICE_CONFIG_DESCRIPTION, &desc);

    SERVICE_FAILURE_ACTIONSW fa = {};
    SC_ACTION actions[3] = {};
    actions[0].Type = SC_ACTION_RESTART;
    actions[0].Delay = 60000;
    actions[1].Type = SC_ACTION_RESTART;
    actions[1].Delay = 60000;
    actions[2].Type = SC_ACTION_RESTART;
    actions[2].Delay = 60000;
    fa.dwResetPeriod = 86400;
    fa.lpRebootMsg = nullptr;
    fa.lpCommand = nullptr;
    fa.cActions = 3;
    fa.lpsaActions = actions;
    ChangeServiceConfig2W(hService, SERVICE_CONFIG_FAILURE_ACTIONS, &fa);

    CloseServiceHandle(hService);
    CloseServiceHandle(hSCManager);

    FACELOGIN_INFO(L"Service installed: %s", exePath.c_str());
    return true;
}

bool FaceService::Uninstall() {
    SC_HANDLE hSCManager = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_ALL_ACCESS);
    if (!hSCManager) {
        FACELOGIN_ERROR(L"Uninstall: OpenSCManager failed err=%lu", GetLastError());
        return false;
    }

    SC_HANDLE hService = OpenServiceW(hSCManager, SERVICE_NAME, SERVICE_STOP | DELETE);
    if (!hService) {
        DWORD err = GetLastError();
        if (err == ERROR_SERVICE_DOES_NOT_EXIST) {
            CloseServiceHandle(hSCManager);
            return true;
        }
        FACELOGIN_ERROR(L"Uninstall: OpenService failed err=%lu", err);
        CloseServiceHandle(hSCManager);
        return false;
    }

    SERVICE_STATUS status;
    ControlService(hService, SERVICE_CONTROL_STOP, &status);

    for (int i = 0; i < 30; i++) {
        QueryServiceStatus(hService, &status);
        if (status.dwCurrentState == SERVICE_STOPPED) break;
        Sleep(1000);
    }

    if (!DeleteService(hService)) {
        // Marks-for-deletion failures (service still running, handle held by
        // another process) leave the registration behind — say so instead of
        // logging "uninstalled".
        FACELOGIN_WARN(L"Uninstall: DeleteService failed err=%lu (service may "
                       L"remain registered until reboot)", GetLastError());
    }
    CloseServiceHandle(hService);
    CloseServiceHandle(hSCManager);

    FACELOGIN_INFO(L"Service uninstalled");
    return true;
}

} // namespace facelogin
