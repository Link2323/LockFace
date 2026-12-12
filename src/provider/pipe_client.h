#pragma once

#include <windows.h>
#include "../common/ipc_protocol.h"
#include <string>
#include <functional>

namespace facelogin {

// Named pipe client for the credential provider DLL.
// Connects to the LockFace service to send/receive authentication messages.
//
// Runs in LogonUI.exe (SYSTEM context on Secure Desktop).
// The authentication worker waits on an OVERLAPPED ReadFile event and the
// stop event together, so data delivery and cancellation are both immediate.
// Every message is delivered through callbacks — terminal results have NO
// second polling channel.
//
// OnResponseCallback: called from the authentication worker exactly once,
// when the terminal message arrives or the pipe breaks.  The credential
// transitions state there and triggers re-enumeration.
// OnStatusCallback: called from the same thread for STATUS: messages.

using OnResponseCallback = std::function<void(bool success, const std::wstring& message)>;
using OnStatusCallback = std::function<void(const std::wstring& message)>;

class PipeClient {
public:
    PipeClient() = default;
    ~PipeClient();

    // Non-copyable
    PipeClient(const PipeClient&) = delete;
    PipeClient& operator=(const PipeClient&) = delete;

    // Connect to the LockFace named pipe server.
    // Retries for up to timeoutMs (pipe server may not be ready yet).
    // pipeName overrides ipc::PIPE_NAME for dev/test tools only.
    // hCancel: optional manual-reset event; once signaled, the retry loop
    // aborts immediately and Connect returns false. The handle must remain
    // valid for the duration of the call — pass it only from the thread that
    // owns the event's lifetime (the input-detection thread; its stop event
    // is closed only after that thread is joined).
    bool Connect(DWORD timeoutMs = 5000, const wchar_t* pipeName = nullptr,
                 HANDLE hCancel = nullptr);

    // Send a message to the server. Returns true on success.
    // hCancel: optional manual-reset event aborting a pending overlapped
    // write (same validity contract as Connect). Cancellation aborts only
    // this write via CancelIoEx; the pipe handle itself stays open.
    bool SendMessage(const std::wstring& message,
                     DWORD timeoutMs = ipc::AUTH_TIMEOUT_MS,
                     HANDLE hCancel = nullptr);

    // Read on the calling worker, with no additional thread. The caller owns
    // this client and the borrowed stop event until this method returns.
    // Callbacks must not destroy the client or call Disconnect.
    bool ReadResponses(OnResponseCallback onResponse, OnStatusCallback onStatus,
                       ipc::AuthDeadline deadline, HANDLE stop);

    void Disconnect();

private:
    HANDLE m_hPipe = INVALID_HANDLE_VALUE;
    bool m_connected = false;
};

} // namespace facelogin
