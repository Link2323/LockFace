#pragma once

#include "../storage/credential_store.h"
#include "../storage/enrollment_protocol.h"

namespace facelogin::enrollment {

// Caller privilege and SYSTEM identity are checked by the pipe dispatch.
// This operation additionally binds all queries and writes to the token SID.
// A write is committed atomically; false must never be presented as completed.
bool Execute(CredentialStore& store, const std::wstring& callerSid,
             const Request& request, Snapshot& snapshot);

} // namespace facelogin::enrollment
