#pragma once

#include "authentication_coordinator.h"

namespace facelogin {

// Exactly one request on an already-connected public pipe. The accept loop
// owns disconnect, even for malformed messages and timeouts.
class RequestDispatcher {
public:
    RequestDispatcher(PipeServer& pipe, CredentialRepository& repository,
                      AuthenticationResidency& residency, AppConfig& config,
                      const std::wstring& dataDir, AuthenticationCoordinator& auth)
        : m_pipeServer(pipe), m_repository(repository), m_residency(residency),
          m_config(config), m_dataDir(dataDir), m_auth(auth) {}
    void Dispatch();

private:
    bool SendControlResponse(const std::wstring& message);
    PipeServer& m_pipeServer;
    CredentialRepository& m_repository;
    AuthenticationResidency& m_residency;
    AppConfig& m_config;
    const std::wstring& m_dataDir;
    AuthenticationCoordinator& m_auth;
};

} // namespace facelogin
