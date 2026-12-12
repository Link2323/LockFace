#include "dpapi_util.h"

namespace facelogin {

bool DpapiUtil::IsSystemContext() {
    HANDLE token = nullptr;
    if (!OpenThreadToken(GetCurrentThread(), TOKEN_QUERY, TRUE, &token)) {
        if (GetLastError() != ERROR_NO_TOKEN ||
            !OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return false;
    }
    BYTE storage[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE] = {};
    DWORD size = 0;
    const bool system = GetTokenInformation(token, TokenUser, storage, sizeof(storage), &size) &&
        IsWellKnownSid(reinterpret_cast<TOKEN_USER*>(storage)->User.Sid, WinLocalSystemSid);
    CloseHandle(token);
    return system;
}

std::vector<uint8_t> DpapiUtil::Protect(const std::vector<uint8_t>& plaintext) {
    return Protect(plaintext.data(), plaintext.size());
}

std::vector<uint8_t> DpapiUtil::Protect(const std::wstring& plaintext) {
    auto bytes = reinterpret_cast<const uint8_t*>(plaintext.data());
    size_t byteSize = plaintext.size() * sizeof(wchar_t);
    return Protect(bytes, byteSize);
}

std::vector<uint8_t> DpapiUtil::Protect(const uint8_t* data, size_t size) {
    if (!data || size == 0) return {};
    DATA_BLOB blobIn{static_cast<DWORD>(size), const_cast<uint8_t*>(data)};
    DATA_BLOB blobOut = {};

    if (!CryptProtectData(&blobIn, L"LockFace encrypted credential",
                          nullptr, nullptr, nullptr,
                          kFlags, &blobOut)) {
        return {};
    }

    std::vector<uint8_t> result(blobOut.pbData, blobOut.pbData + blobOut.cbData);
    LocalFree(blobOut.pbData);
    return result;
}

std::vector<uint8_t> DpapiUtil::Unprotect(const std::vector<uint8_t>& ciphertext) {
    return Unprotect(ciphertext.data(), ciphertext.size());
}

std::vector<uint8_t> DpapiUtil::Unprotect(const uint8_t* data, size_t size) {
    if (!data || size == 0) return {};
    DATA_BLOB blobIn{static_cast<DWORD>(size), const_cast<uint8_t*>(data)};
    DATA_BLOB blobOut = {};

    if (!CryptUnprotectData(&blobIn, nullptr, nullptr, nullptr, nullptr,
                            kFlags, &blobOut)) {
        return {};
    }

    std::vector<uint8_t> result(blobOut.pbData, blobOut.pbData + blobOut.cbData);

    SecureZeroMemory(blobOut.pbData, blobOut.cbData);
    LocalFree(blobOut.pbData);
    return result;
}

} // namespace facelogin
