#pragma once

#include "recognizer_profile.h"

namespace facelogin {

// Maximum number of user accounts in the database. One Windows machine
// typically has ≤5 local accounts; this cap keeps the lock-screen tile list
// short and prevents abuse.
inline constexpr size_t kMaxUsers = 5;

inline constexpr uint32_t kCredentialMagic = 0x474F4C46;
using CredentialHeader = uint32_t[5];

// Only an availability hint for LogonUI. The service must still verify the
// protected copy after decryption. Legacy formats are service-only.
inline bool ValidCredentialHeader(const CredentialHeader& h, uint64_t bytes) {
    return bytes > sizeof(h) && bytes <= 1024 * 1024 &&
           h[0] == kCredentialMagic && h[1] == kCredentialDatabaseVersion &&
           h[2] <= kMaxUsers && h[3] == kRecognizerModelTag &&
           h[4] == bytes - sizeof(h);
}

} // namespace facelogin
