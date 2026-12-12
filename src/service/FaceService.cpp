#include "../common/ui_language.h"
#include "FaceService.h"
#include "../common/logger.h"
#include "../common/ipc_protocol.h"
#include "../common/registry_util.h"
#include "../common/config_util.h"
#include "../common/data_path.h"
#include "../common/acl_util.h"
#include "../common/text_util.h"
#include "request_dispatcher.h"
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

    // Publish the run flag before SCM can immediately request a stop.
    service.m_running = true;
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
    workerConfig.exposureControl = appConfig.exposure_control;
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
    AuthenticationCoordinator auth(*m_pipeServer, *m_repository, m_residency, m_config, m_running);
    RequestDispatcher dispatcher(*m_pipeServer, *m_repository, m_residency, m_config, m_dataDir, auth);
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

        dispatcher.Dispatch();
        m_pipeServer->Disconnect();
    }
}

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
