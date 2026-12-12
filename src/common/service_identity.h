#pragma once
#include <windows.h>
#include <winsvc.h>

namespace facelogin {
// A password must never be sent to an unverified pipe-name squatter.
// Match both the SCM service PID and its SYSTEM token before writing anything.
inline bool IsSystemServicePipe(HANDLE pipe) {
    ULONG pid = 0;
    if (!GetNamedPipeServerProcessId(pipe, &pid)) return false;
    SC_HANDLE scm = OpenSCManagerW(nullptr, nullptr, SC_MANAGER_CONNECT);
    if (!scm) return false;
    SC_HANDLE service = OpenServiceW(scm, L"LockFaceService", SERVICE_QUERY_STATUS);
    SERVICE_STATUS_PROCESS status{};
    DWORD bytes = 0;
    const bool matches = service && QueryServiceStatusEx(service, SC_STATUS_PROCESS_INFO,
        reinterpret_cast<BYTE*>(&status), sizeof(status), &bytes) &&
        status.dwCurrentState == SERVICE_RUNNING && status.dwProcessId == pid;
    if (service) CloseServiceHandle(service);
    CloseServiceHandle(scm);
    if (!matches) return false;
    HANDLE process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process) return false;
    HANDLE token = nullptr;
    bool system = false;
    if (OpenProcessToken(process, TOKEN_QUERY, &token)) {
        alignas(TOKEN_USER) BYTE user[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]{};
        DWORD size = 0;
        system = GetTokenInformation(token, TokenUser, user, sizeof(user), &size) &&
            IsWellKnownSid(reinterpret_cast<TOKEN_USER*>(user)->User.Sid, WinLocalSystemSid);
        CloseHandle(token);
    }
    CloseHandle(process);
    return system;
}

} // namespace facelogin
