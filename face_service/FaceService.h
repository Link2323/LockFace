#pragma once

#include <windows.h>
#include <string>
#include <memory>
#include <atomic>

#include "../vision/liveness_types.h"
#include "authentication_residency.h"
#include "credential_repository.h"
#include "pipe_server.h"
#include "../storage/credential_store.h"
#include "../common/config_util.h"

namespace facelogin {

// Windows service implementing the face recognition pipeline.
// Runs as LOCAL SYSTEM (owns user-scope DPAPI credentials
// and credential provider IPC).
//
// Lifecycle:
//   1. ServiceMain called by SCM
//   2. HandlerEx handles stop/shutdown and session-change events
//   3. Run() is the main loop: accept pipe connections, process auth requests
//
// The face recognition pipeline:
//   Webcam -> SCRFD detection (+5 keypoints) -> 5-point similarity alignment
//   -> 128-D SFace embedding -> Match against stored DB -> dual MiniFAS silent
//   anti-spoof check -> Send credentials

class FaceService {
public:
    ~FaceService();

    // Service entry points
    static void WINAPI ServiceMain(DWORD argc, LPWSTR* argv);
    static DWORD WINAPI HandlerEx(DWORD control, DWORD eventType,
                                   LPVOID eventData, LPVOID context);

    // Install/uninstall the service
    static bool Install(const std::wstring& exePath);
    static bool Uninstall();

private:
    void Run();          // Main service loop
    void Stop();         // Heavy cleanup; called by the service main thread
    void RequestStop();  // Non-blocking SCM control-handler path
    bool Initialize();   // Load DB/config and start the model lifecycle worker
    bool ProcessAuthRequest();  // Handle one auth session

    // The parent binds the first worker embedding to a SID; later binding
    // frames must match that SID or the round is rejected as a face swap.
    // identityMissDistance (optional) collects the closest identity distance
    // seen on Retry verdicts within one auth round, for the failure log —
    // distinguishing "just above threshold" from "way off" post-mortem.
    // roundBest (optional) accumulates the best-distance accepted binding
    // frame of the round as a progressive-learning candidate (best wins);
    // yawDeg/pitchDeg ride along as the candidate's pose for the cone gate.
    // expectedBindings is the tier's probe count (BindingCountRequired),
    // snapshotted by the caller at round start — log denominators only; the
    // wire-level sequence stays enforced by AuthExchangeValidator.
    BindingDecision VerifyIdentityBinding(
        CredentialRepository::Round& templates,
        const std::vector<float>& embedding, unsigned int bindingIndex,
        float preNorm, float yawDeg, float pitchDeg,
        unsigned int expectedBindings,
        std::optional<CredentialStore::IdentityMatch>& lockedIdentity,
        std::wstring& initialSid,
        float* identityMissDistance = nullptr,
        LearningSample* roundBest = nullptr) const;

    // Public-pipe message helpers. STATUS is advisory and needs no ACK;
    // terminal/control responses use explicit bounded acknowledgements before
    // disconnect so no path depends on unbounded FlushFileBuffers.
    bool SendStatusMessage(const std::wstring& text);
    bool SendTerminalMessage(const std::wstring& message);
    bool SendControlResponse(const std::wstring& message);
    bool SendAcknowledgedMessage(const std::wstring& message,
                                 const wchar_t* expectedAck);
    bool SendAuthErrorMessage(const std::wstring& message);

    std::shared_ptr<AuthWorkerClient> LoadAuthenticationWorker(const AppConfig& config,
                                                              std::wstring& errorMessage);

    // Service state
    SERVICE_STATUS_HANDLE m_hStatus = nullptr;
    SERVICE_STATUS m_status = {};
    std::atomic<bool> m_running{false};

    // Components
    std::unique_ptr<PipeServer> m_pipeServer;
    std::unique_ptr<CredentialRepository> m_repository;

    // Configuration. Single source of truth: mirror members were removed —
    // readers go through m_config directly (all reads and the CONFIG_RELOAD
    // write happen on the public-pipe thread; the auth deadline constant is
    // ipc::AUTH_TIMEOUT_SECONDS).
    AppConfig m_config;

    std::wstring m_dataDir;
    std::wstring m_modelsDir;

    AuthenticationResidency m_residency;

};

} // namespace facelogin
