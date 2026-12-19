#pragma once

#include "authentication_residency.h"
#include "credential_repository.h"
#include "pipe_server.h"

namespace facelogin {

class AuthenticationCoordinator {
public:
    AuthenticationCoordinator(PipeServer& pipe, CredentialRepository& repository,
                              AuthenticationResidency& residency, const AppConfig& config,
                              const std::atomic<bool>& running)
        : m_pipeServer(pipe), m_repository(repository), m_residency(residency),
          m_config(config), m_running(running) {}

    bool ProcessAuthRequest();

private:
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
        unsigned int expectedBindings, DWORD workerPid, unsigned int probe,
        std::optional<CredentialStore::IdentityMatch>& lockedIdentity,
        std::wstring& initialSid,
        float* identityMissDistance = nullptr,
        LearningSample* roundBest = nullptr) const;

    // Public-pipe message helpers. STATUS is advisory and needs no ACK;
    // terminal/control responses use explicit bounded acknowledgements before
    // disconnect so no path depends on unbounded FlushFileBuffers.
    bool SendStatusMessage(const std::wstring& text);
    bool SendTerminalMessage(const std::wstring& message);
    bool SendAuthErrorMessage(const std::wstring& message);

    PipeServer& m_pipeServer;
    CredentialRepository& m_repository;
    AuthenticationResidency& m_residency;
    const AppConfig& m_config;
    const std::atomic<bool>& m_running;
};

} // namespace facelogin
