#include "request_dispatcher.h"
#include "../common/ipc_protocol.h"
#include "../common/logger.h"
#include "../common/dpapi_util.h"
#include "../common/secure_clear.h"

namespace facelogin {

bool RequestDispatcher::SendControlResponse(const std::wstring& message) {
    return m_pipeServer.SendAcknowledgedMessage(message, ipc::MSG_CONTROL_ACK);
}

void RequestDispatcher::Dispatch() {
    std::wstring request;
    SecureWStringGuard requestGuard(request);
    if (!m_pipeServer.ReadMessage(request, 30000)) {
        return;
    }

    // Requests can contain a plaintext enrollment password. Never log payloads.
    FACELOGIN_DEBUG(L"Received pipe request");

    if (request.compare(0, wcslen(enrollment::kRequestPrefix), enrollment::kRequestPrefix) == 0) {
        std::wstring response(enrollment::kError);
        enrollment::Request operation;
        enrollment::Snapshot snapshot;
        std::wstring callerSid;
        if (m_pipeServer.IsClientPrivileged() && DpapiUtil::IsSystemContext() &&
            m_pipeServer.GetClientSid(callerSid) && enrollment::DecodeRequest(request, operation)) {
            const bool ok = m_repository.Execute(callerSid, operation, snapshot);
            if (ok && !enrollment::EncodeSnapshot(snapshot, response)) response = enrollment::kError;
        }
        SecureClearWString(request);
        SendControlResponse(response);
        return;
    }
    const std::wstring protectPrefix(ipc::MSG_PROTECT_PASSWORD_PREFIX);
    if (request.compare(0, protectPrefix.size(), protectPrefix) == 0) {
        std::wstring response(ipc::MSG_PROTECT_PASSWORD_ERROR);
        const size_t chars = request.size() - protectPrefix.size();
        if (m_pipeServer.IsClientPrivileged() && DpapiUtil::IsSystemContext() &&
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
    }
    else if (request.starts_with(ipc::MSG_WITHDRAW_CONSENT_PREFIX)) {
        std::wstring sid, callerSid;
        bool deleted = false;
        // Bind withdrawal to the actual caller, never a self-reported SID.
        if (m_pipeServer.IsClientPrivileged() && DpapiUtil::IsSystemContext() &&
            m_pipeServer.GetClientSid(callerSid) &&
            ipc::ParseWithdrawConsent(request, sid) && sid == callerSid) {
            deleted = m_repository.Withdraw(sid);
        }
        SendControlResponse(deleted ? ipc::MSG_WITHDRAW_CONSENT_OK : ipc::MSG_WITHDRAW_CONSENT_ERROR);
    }
    else if (request.compare(0, wcslen(ipc::MSG_DELETE_ENROLLMENT_PREFIX),
                             ipc::MSG_DELETE_ENROLLMENT_PREFIX) == 0) {
        std::wstring sid;
        uint32_t faceId = 0;
        bool deleted = false;
        if (m_pipeServer.IsClientPrivileged() &&
            ipc::ParseDeleteEnrollment(request, sid, faceId)) {
            deleted = m_repository.Delete(sid, faceId);
        }
        SendControlResponse(deleted ? ipc::MSG_DELETE_ENROLLMENT_OK
                                    : ipc::MSG_DELETE_ENROLLMENT_ERROR);
    }
    else if (request == ipc::MSG_RELOAD_DB) {
        // Honor LoadDatabase()'s return value: a corrupt users.dat (bad
        // magic, length fields out of range, truncated read) returns false
        // and clears the in-memory user list. Reporting success here would
        // leave the service with an empty database while logging "reloaded",
        // causing every subsequent auth to fail as "no registered users"
        // until the service is restarted. Surface the failure instead.
        const bool reloaded = m_repository.Reload();
        if (reloaded) {
            if (!SendControlResponse(ipc::MSG_RELOAD_OK)) {
                FACELOGIN_WARN(L"RELOAD_DB: control response delivery failed");
            }
            FACELOGIN_INFO(L"Database reloaded");
        } else {
            if (!SendControlResponse(ipc::MSG_CONFIG_RELOAD_ERROR)) {
                FACELOGIN_WARN(L"RELOAD_DB: failure response delivery failed");
            }
            FACELOGIN_ERROR(L"Database reload failed — users.dat parse error; "
                            L"authentication disabled until a valid reload");
        }
    }
    else if (request == ipc::MSG_CONFIG_RELOAD) {
        AppConfig reloadedConfig = LoadConfig(m_dataDir);
        m_config = std::move(reloadedConfig);
        m_repository.ConfigureLearning(m_config);

        const bool modelStateOk = m_residency.ReloadConfig(m_config);

        if (!SendControlResponse(modelStateOk
                ? ipc::MSG_CONFIG_RELOAD_OK
                : ipc::MSG_CONFIG_RELOAD_ERROR)) {
            FACELOGIN_WARN(L"CONFIG_RELOAD: control response delivery failed");
        }
        FACELOGIN_INFO(L"Configuration reloaded: thr=%.2f antiSpoof=%.3f rotation=%d",
                      m_config.match_threshold, m_config.anti_spoof_threshold,
                      m_config.camera_rotation);
    }
    else if (request == ipc::MSG_LEARNING_STATUS) {
        // Read-only observability query from the console's learning
        // view. In-memory snapshot + era windows; both are owned by this
        // (public-pipe) thread, so no extra locking is needed beyond the
        // learner's own status critical section.
        if (!SendControlResponse(m_repository.BuildLearningStatusJson())) {
            FACELOGIN_WARN(L"LEARNING_STATUS: response delivery failed");
        }
    }
    else if (request == ipc::MSG_AUTH_REQUEST) {
        FACELOGIN_INFO(L"Received request: AUTH_REQUEST");
        if (!m_pipeServer.CanRequestAuthentication()) {
            FACELOGIN_WARN(L"Rejected unauthorized authentication request");
            return;
        }
        m_auth.ProcessAuthRequest();
    }
    else {
        FACELOGIN_WARN(L"Unknown pipe request");
    }
}

} // namespace facelogin
