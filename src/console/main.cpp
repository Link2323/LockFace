#include "../common/ui_language.h"
#include <windows.h>
#include <shellapi.h>
#include <shlobj.h>
#include <string>
#include "WebviewHost.h"
#include "EnrollmentWizard.h"
#include "../common/logger.h"
#include "../common/registry_util.h"

// ============================================================================
// Check admin elevation; re-launch if needed
// ============================================================================
static bool EnsureAdmin() {
    BOOL isElevated = FALSE;
    HANDLE hToken = nullptr;
    if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &hToken)) {
        TOKEN_ELEVATION elevation;
        DWORD size = sizeof(TOKEN_ELEVATION);
        if (GetTokenInformation(hToken, TokenElevation, &elevation, size, &size))
            isElevated = elevation.TokenIsElevated;
        CloseHandle(hToken);
    }
    if (!isElevated) {
        wchar_t exePath[MAX_PATH];
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        SHELLEXECUTEINFOW sei = {};
        sei.cbSize = sizeof(sei);
        sei.lpVerb = L"runas";
        sei.lpFile = exePath;
        sei.nShow = SW_SHOWNORMAL;
        if (ShellExecuteExW(&sei)) return true;
        MessageBoxW(nullptr,
            L"This application requires Administrator privileges to set up face login.",
            L"Administrator Required", MB_ICONERROR);
        return true;
    }
    return false; // already elevated, continue
}

// ============================================================================
// WinMain
// ============================================================================
int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance,
                     LPWSTR lpCmdLine, int nCmdShow) {
    UNREFERENCED_PARAMETER(hPrevInstance);
    UNREFERENCED_PARAMETER(lpCmdLine);
    UNREFERENCED_PARAMETER(nCmdShow);

    if (EnsureAdmin()) return 0;

    // A private namespace keeps unelevated processes from reserving the name.
    // Both handles intentionally live until the process exits.
    DWORD session = 0;
    if (!ProcessIdToSessionId(GetCurrentProcessId(), &session)) return 1;
    const auto boundaryName = L"LockFaceConsole" + std::to_wstring(session);
    HANDLE boundary = CreateBoundaryDescriptorW(boundaryName.c_str(), 0);
    BYTE admins[SECURITY_MAX_SID_SIZE]{};
    DWORD size = sizeof(admins);
    if (!boundary || !CreateWellKnownSid(WinBuiltinAdministratorsSid, nullptr, admins, &size) ||
        !AddSIDToBoundaryDescriptor(&boundary, admins)) return 1;
    HANDLE space = CreatePrivateNamespaceW(nullptr, boundary, L"LockFaceConsole");
    if (!space && GetLastError() == ERROR_ALREADY_EXISTS)
        space = OpenPrivateNamespaceW(boundary, L"LockFaceConsole");
    DeleteBoundaryDescriptor(boundary);
    if (!space) return 1;
    HANDLE instanceMutex = CreateMutexW(nullptr, FALSE, L"LockFaceConsole\\Instance");
    if (!instanceMutex) return 1;
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        MessageBoxW(nullptr, facelogin::ui::Text(L"LockFace 控制台已在运行。"),
                    L"LockFace Console", MB_OK | MB_ICONWARNING | MB_TOPMOST);
        CloseHandle(instanceMutex);
        return 0;
    }

    // Resolve once so the preflight and inference use the same directory.
    auto dataDir = ReadRegString(REGVAL_DATA_PATH, L"");
    const bool fallback = dataDir.empty();
    if (fallback) {
        wchar_t programData[MAX_PATH]{};
        dataDir = SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_COMMON_APPDATA, nullptr, 0, programData))
            ? std::wstring(programData) + L"\\LockFace" : L"C:\\ProgramData\\LockFace";
    }
    const auto modelsDir = dataDir + L"\\models";
    // Check models exist. The enrollment app uses the ONNX pipeline
    // exclusively (SCRFD detection + SFace recognition); no landmark
    // model is loaded at runtime anymore (the 5 keypoints come from SCRFD).
    std::wstring detPath = modelsDir + L"\\det_10g_gnkps.onnx";
    std::wstring recPath = modelsDir + L"\\face_recognition_sface_2021dec.onnx";

    if (GetFileAttributesW(detPath.c_str()) == INVALID_FILE_ATTRIBUTES ||
        GetFileAttributesW(recPath.c_str()) == INVALID_FILE_ATTRIBUTES) {
        std::wstring msg = L"Face recognition models are missing.\n\n"
            L"Expected files:\n  " + detPath + L"\n  " + recPath;
        MessageBoxW(nullptr, msg.c_str(), L"Models Not Found", MB_ICONERROR);
        return 1;
    }

    // COM for WebView2 + WIC
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);

    // Limit preview inference threads before the first model initialization.
    facelogin::SetOnnxThreadCap(4);

    facelogin::EnrollmentWizard wizard(dataDir, fallback);

    WebviewHost host(hInstance, &wizard);

    int result = host.Run();

    CoUninitialize();
    return result;
}
