#pragma once

#include <windows.h>
#include <wincrypt.h>
#include <string>
#include <string_view>

namespace facelogin {

// NavigateToString may report about:blank or the HTML encoded as a data URI.
// Only the controller's initial document may reach the privileged host object.
class EmbeddedNavigation {
public:
    explicit EmbeddedNavigation(const std::string& html) {
        constexpr DWORD flags = CRYPT_STRING_BASE64 | CRYPT_STRING_NOCRLF;
        DWORD length = 0;
        const auto* bytes = reinterpret_cast<const BYTE*>(html.data());
        const auto size = static_cast<DWORD>(html.size());
        if (!size || !CryptBinaryToStringW(bytes, size, flags, nullptr, &length)) return;
        encoded_.resize(length);
        if (!CryptBinaryToStringW(bytes, size, flags, encoded_.data(), &length)) {
            encoded_.clear();
            return;
        }
        encoded_.resize(length);
    }

    bool Allow(std::wstring_view uri) {
        if (!initial_) return false;
        initial_ = false;
        constexpr std::wstring_view prefix = L"data:text/html;charset=utf-8;base64,";
        const bool allowed = uri == L"about:blank" ||
            (!encoded_.empty() && uri.starts_with(prefix) && uri.substr(prefix.size()) == encoded_);
        std::wstring{}.swap(encoded_);
        return allowed;
    }

private:
    bool initial_ = true;
    std::wstring encoded_;
};

} // namespace facelogin
