#include "../common/ui_language.h"
#include "WebviewHost.h"
#include "embedded_navigation.h"
#include "EnrollmentWizard.h"
#include "privacy_withdrawal.h"
#include "../common/logger.h"
#include "../common/secure_clear.h"
#include "../common/text_util.h"
#include "resource.h"
#include "version.h"
#include <wtsapi32.h>
#include <dwmapi.h>
#include <shlobj.h>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <wrl/event.h>

#pragma comment(lib, "user32.lib")
#pragma comment(lib, "wtsapi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "advapi32.lib")

static const wchar_t* WND_CLASS = L"LockFaceWv2Wnd";
static constexpr int CLIENT_HEIGHT_CSS = 630;

static void AdjustAppWindowRect(RECT& rect, DWORD style, UINT dpi, bool customFrame) {
    const LONG clientTop = rect.top;
    AdjustWindowRectExForDpi(&rect, style, FALSE, 0, dpi);
    if (customFrame) rect.top = clientTop - MulDiv(1, dpi, USER_DEFAULT_SCREEN_DPI);
}

// Per-user LockFace registry key (HKCU\SOFTWARE\LockFace). Hosts the privacy
// consent record (below) and the appearance preference (here).
static const wchar_t* kUserPrefsKeyPath = L"SOFTWARE\\LockFace";
static const wchar_t* kThemeModeName = L"ThemeMode";

// The console applies language changes on its next launch. Keep document
// selection in the same language as the already-created page.
static bool ConsoleIsEnglish() {
    static const bool english = facelogin::ui::IsEnglish();
    return english;
}

enum class ThemePref { System, Light, Dark };

// The appearance menu persists its choice here; a missing or unrecognized
// value means "follow the Windows app mode".
static ThemePref ReadThemePref() {
    wchar_t buf[8] = {};
    DWORD size = sizeof(buf), type = 0;
    ThemePref pref = ThemePref::System;
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kUserPrefsKeyPath, 0, KEY_READ, &key)
            != ERROR_SUCCESS) {
        return pref;
    }
    const LSTATUS st = RegQueryValueExW(key, kThemeModeName, nullptr, &type,
                                        reinterpret_cast<LPBYTE>(buf), &size);
    RegCloseKey(key);
    if (st == ERROR_SUCCESS && type == REG_SZ) {
        if (wcscmp(buf, L"light") == 0) pref = ThemePref::Light;
        else if (wcscmp(buf, L"dark") == 0) pref = ThemePref::Dark;
    }
    return pref;
}

static bool WriteThemeMode(const std::wstring& mode) {
    HKEY key = nullptr;
    const LSTATUS st = RegCreateKeyExW(HKEY_CURRENT_USER, kUserPrefsKeyPath, 0,
                                       nullptr, 0, KEY_WRITE, nullptr, &key, nullptr);
    if (st != ERROR_SUCCESS) {
        FACELOGIN_WARN(L"Theme preference write failed: HKCU key create err=%ld", st);
        return false;
    }
    const LSTATUS put = RegSetValueExW(key, kThemeModeName, 0, REG_SZ,
                                       reinterpret_cast<const BYTE*>(mode.c_str()),
                                       static_cast<DWORD>((mode.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(key);
    if (put != ERROR_SUCCESS) FACELOGIN_WARN(L"Theme preference write failed err=%ld", put);
    return put == ERROR_SUCCESS;
}

static COLORREF AppBackgroundColor() {
    bool dark;
    switch (ReadThemePref()) {
    case ThemePref::Light: dark = false; break;
    case ThemePref::Dark:  dark = true;  break;
    default: {
        DWORD light = 1;
        DWORD size = sizeof(light);
        dark = RegGetValueW(HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
            L"AppsUseLightTheme", RRF_RT_REG_DWORD, nullptr, &light, &size) == ERROR_SUCCESS &&
            light == 0;
        break;
    }
    }
    // Match styles.css: Codex's neutral gray-900 application surface.
    return dark ? RGB(24, 24, 24) : RGB(255, 255, 255);
}

static void ApplyWindowTheme(HWND hWnd, ICoreWebView2Controller* controller) {
    const COLORREF background = AppBackgroundColor();
    const BOOL dark = background != RGB(255, 255, 255);
    // Unsupported DWM attributes are ignored on older Windows versions.
    DwmSetWindowAttribute(hWnd, DWMWA_USE_IMMERSIVE_DARK_MODE, &dark, sizeof(dark));
    DwmSetWindowAttribute(hWnd, DWMWA_CAPTION_COLOR, &background, sizeof(background));
    const COLORREF text = dark ? RGB(223, 223, 223) : RGB(26, 28, 31);
    DwmSetWindowAttribute(hWnd, DWMWA_TEXT_COLOR, &text, sizeof(text));
    if (controller) {
        ICoreWebView2Controller2* c2 = nullptr;
        if (SUCCEEDED(controller->QueryInterface(IID_PPV_ARGS(&c2)))) {
            const COREWEBVIEW2_COLOR color = {
                255, GetRValue(background), GetGValue(background), GetBValue(background)};
            c2->put_DefaultBackgroundColor(color);
            c2->Release();
        }
    }
    InvalidateRect(hWnd, nullptr, TRUE);
}

using Microsoft::WRL::Callback;

static HRESULT OnNavigationCompleted(HWND hWnd) {
    WebviewHost* self = (WebviewHost*)GetWindowLongPtrW(hWnd, GWLP_USERDATA);
    if (self && self->m_controller) {
        self->m_controller->put_IsVisible(TRUE);
        self->ResizeWebView(hWnd);
    }
    return S_OK;
}

static HRESULT OnControllerCreated(HWND hWnd, HRESULT hr, ICoreWebView2Controller* ctrl) {
    if (FAILED(hr) || !ctrl) {
        FACELOGIN_ERROR(L"WebView2 controller creation failed: hr=0x%08X", hr);
        return hr;
    }
    WebviewHost* self = (WebviewHost*)GetWindowLongPtrW(hWnd, GWLP_USERDATA);
    if (!self) return E_FAIL;
    ctrl->AddRef();
    self->m_controller = ctrl;
    // Created hidden: the controller's composition surface has no frame until
    // the browser paints the first document, and over this already-visible
    // window that surface reads as black between the white startup fill and
    // the content. The navigation handler reveals it with content ready.
    ctrl->put_IsVisible(FALSE);
    ctrl->get_CoreWebView2(&self->m_webview);

    // Settings
    bool supportsCustomFrame = false;
    ICoreWebView2Settings* settings = nullptr;
    self->m_webview->get_Settings(&settings);
    if (settings) {
        settings->put_AreDefaultContextMenusEnabled(FALSE);
        settings->put_AreDevToolsEnabled(FALSE);
        // The page is a fixed-form tool UI (no responsive fallback): one
        // accidental Ctrl+wheel shrinks the CSS viewport and pushes the
        // capture/save buttons outside the overflow-hidden body, with no way
        // to scroll to them. Zoom has no user value here — disable it.
        settings->put_IsZoomControlEnabled(FALSE);
        ICoreWebView2Settings9* settings9 = nullptr;
        if (SUCCEEDED(settings->QueryInterface(IID_PPV_ARGS(&settings9)))) {
            supportsCustomFrame = SUCCEEDED(settings9->put_IsNonClientRegionSupportEnabled(TRUE));
            settings9->Release();
        }
        // Kill the browser accelerator set entirely: F5/Ctrl+R would reload the
        // page and reset all enrollment state mid-capture, Ctrl+P pops a print
        // dialog, F3/Ctrl+F are find keys with no find UI behind them. Keys the
        // UI relies on (Enter submit, Esc cancel, Tab focus, IME composition,
        // Ctrl+C/V/A editing in fields and the log viewer) are page-level, not
        // browser accelerators, and keep working.
        ICoreWebView2Settings3* settings3 = nullptr;
        if (SUCCEEDED(settings->QueryInterface(IID_PPV_ARGS(&settings3)))) {
            settings3->put_AreBrowserAcceleratorKeysEnabled(FALSE);
            settings3->Release();
        }
        settings->Release();
    }

    ApplyWindowTheme(hWnd, ctrl);

    // Load HTML from embedded resource (compiled into EXE)
    HRSRC hRes = FindResourceW(nullptr, MAKEINTRESOURCEW(IDR_INDEX_HTML), RT_RCDATA);
    std::string htmlContent;
    if (hRes) {
        HGLOBAL hData = LoadResource(nullptr, hRes);
        DWORD size = SizeofResource(nullptr, hRes);
        if (hData && size > 0) {
            const char* p = static_cast<const char*>(LockResource(hData));
            htmlContent.assign(p, size);
            FACELOGIN_INFO(L"Loaded HTML from embedded resource (%lu bytes)", size);
        }
    }
    if (htmlContent.empty()) {
        htmlContent = self->m_html; // fallback
        FACELOGIN_WARN(L"Failed to load HTML from resource, using fallback");
    }

    // Stamp the build version into the page — the footer placeholder in
    // index.html reads it. Compile-time constant from version.h (CMake
    // project() version); no IPC needed.
    const std::string versionPh = "__APP_VERSION__";
    for (size_t pos = htmlContent.find(versionPh); pos != std::string::npos;
         pos = htmlContent.find(versionPh, pos + strlen(FACELOGIN_APP_VERSION))) {
        htmlContent.replace(pos, versionPh.size(), FACELOGIN_APP_VERSION);
    }

    const std::string chromePh = "__WINDOW_CHROME_CLASS__";
    const size_t chromePos = htmlContent.find(chromePh);
    if (chromePos != std::string::npos) {
        // A resource-load failure uses the plain fallback page, which has no
        // window buttons. Keep its native caption so it remains operable.
        if (supportsCustomFrame) self->EnableCustomFrame();
        htmlContent.replace(chromePos, chromePh.size(), self->m_customFrame ? "custom-frame" : "");
    }

    auto navigation = Callback<ICoreWebView2NavigationStartingEventHandler>(
        [page = facelogin::EmbeddedNavigation(htmlContent)](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* args) mutable {
            LPWSTR uri = nullptr;
            const HRESULT result = args->get_Uri(&uri);
            const bool allow = page.Allow(SUCCEEDED(result) && uri ? uri : L"");
            CoTaskMemFree(uri);
            return allow ? S_OK : args->put_Cancel(TRUE);
        });
    auto frame = Callback<ICoreWebView2NavigationStartingEventHandler>(
        [](ICoreWebView2*, ICoreWebView2NavigationStartingEventArgs* args) {
            return args->put_Cancel(TRUE);
        });
    auto popup = Callback<ICoreWebView2NewWindowRequestedEventHandler>(
        [](ICoreWebView2*, ICoreWebView2NewWindowRequestedEventArgs* args) {
            return args->put_Handled(TRUE);
        });
    EventRegistrationToken guard{};
    if (!navigation || !frame || !popup ||
        FAILED(self->m_webview->add_NavigationStarting(navigation.Get(), &guard)) ||
        FAILED(self->m_webview->add_FrameNavigationStarting(frame.Get(), &guard)) ||
        FAILED(self->m_webview->add_NewWindowRequested(popup.Get(), &guard))) {
        FACELOGIN_ERROR(L"Cannot restrict WebView2 navigation");
        PostMessageW(hWnd, WM_CLOSE, 0, 0);
        return E_FAIL;
    }

    // Register host object
    HostObject* host = new HostObject(self->m_wizard, hWnd);
    VARIANT v; VariantInit(&v);
    v.vt = VT_DISPATCH;
    host->QueryInterface(IID_IDispatch, (void**)&v.pdispVal);
    self->m_webview->AddHostObjectToScript(L"host", &v);
    v.pdispVal->Release();
    host->Release();

    auto navCb = Callback<ICoreWebView2NavigationCompletedEventHandler>(
        [hWnd](ICoreWebView2*, ICoreWebView2NavigationCompletedEventArgs*) {
            return OnNavigationCompleted(hWnd);
        });
    EventRegistrationToken navToken;
    if (!navCb || FAILED(self->m_webview->add_NavigationCompleted(navCb.Get(), &navToken)) ||
        FAILED(self->m_webview->NavigateToString(facelogin::Utf8ToWstr(htmlContent).c_str()))) {
        FACELOGIN_ERROR(L"Cannot load the embedded console page");
        PostMessageW(hWnd, WM_CLOSE, 0, 0);
        return E_FAIL;
    }

    self->ResizeWebView(hWnd);
    return S_OK;
}

static HRESULT OnEnvironmentCreated(HWND hWnd, HRESULT hr, ICoreWebView2Environment* env) {
    if (FAILED(hr) || !env) {
        FACELOGIN_ERROR(L"WebView2 environment creation failed: hr=0x%08X", hr);
        return hr;
    }
    WebviewHost* self = (WebviewHost*)GetWindowLongPtrW(hWnd, GWLP_USERDATA);
    if (!self) return E_FAIL;
    env->AddRef();
    self->m_env = env;

    // Create controller
    auto cb = Callback<ICoreWebView2CreateCoreWebView2ControllerCompletedHandler>(
        [hWnd](HRESULT result, ICoreWebView2Controller* ctrl) {
            return OnControllerCreated(hWnd, result, ctrl);
        });
    env->CreateCoreWebView2Controller(hWnd, cb.Get());
    return S_OK;
}

// ==========================================================================
// WebviewHost
// ==========================================================================

WebviewHost::WebviewHost(HINSTANCE hInst, facelogin::EnrollmentWizard* w)
    : m_hInstance(hInst), m_wizard(w) {
    // Fallback HTML in case file can't be read
    m_html = "<!DOCTYPE html><html><head><meta charset='UTF-8'><style>"
        "body{display:flex;align-items:center;justify-content:center;"
        "height:100vh;font-family:Segoe UI,sans-serif;color-scheme:light dark;"
        "background:Canvas;color:CanvasText}"
        "h1{font-size:18px;font-weight:500}"
        "</style></head><body><h1>index.html not found — please ensure it is next to the .exe</h1></body></html>";
}

WebviewHost::~WebviewHost() {
    if (m_controller) { m_controller->Close(); m_controller->Release(); }
    if (m_webview)    m_webview->Release();
    if (m_env)        m_env->Release();
}

int WebviewHost::Run() {
    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = WndProc;
    wc.hInstance = m_hInstance;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hIcon   = LoadIconW(m_hInstance, MAKEINTRESOURCEW(IDI_ENROLLMENT_ICON));
    wc.hIconSm = LoadIconW(m_hInstance, MAKEINTRESOURCEW(IDI_ENROLLMENT_ICON));
    // WM_ERASEBKGND fills the startup gap with the current application theme.
    wc.hbrBackground = nullptr;
    wc.lpszClassName = WND_CLASS;
    RegisterClassExW(&wc);

    // --- Compute window size with DPI-aware content fitting ---
    int scrW = GetSystemMetrics(SM_CXSCREEN), scrH = GetSystemMetrics(SM_CYSCREEN);

    // Get the monitor DPI so we can convert CSS pixels to physical pixels.
    // Allow a full 640x360 preview together with the current brand/navigation,
    // consent controls, capture progress and action row. A shorter client area
    // flex-shrinks the viewport and introduces side bands in a 16:9 frame.
    HDC hdc = GetDC(nullptr);
    int dpiY = GetDeviceCaps(hdc, LOGPIXELSY);
    ReleaseDC(nullptr, hdc);
    float dpiScale = dpiY / 96.0f;

    // Desired client area in CSS pixels:
    //   Width: just above content max-width (640px) for comfortable margin
    //   Height: fits the cam page capture state exactly (no dead space below
    //          the capture button, no viewport stretch, no scrollbars)
    int clientWCss = 680;

    int clientHCss = CLIENT_HEIGHT_CSS;

    // Convert to physical pixels for the window manager
    int clientW = static_cast<int>(clientWCss * dpiScale);
    int clientH = static_cast<int>(clientHCss * dpiScale);

    RECT rc = {0, 0, clientW, clientH};
    DWORD style = WS_OVERLAPPEDWINDOW & ~WS_MAXIMIZEBOX;
    AdjustAppWindowRect(rc, style, static_cast<UINT>(dpiY), false);
    int actualWndW = rc.right - rc.left;
    int actualWndH = rc.bottom - rc.top;

    m_hWnd = CreateWindowExW(0, WND_CLASS, L"LockFace Console v" FACELOGIN_APP_VERSION_W,
        style,
        (scrW - actualWndW)/2, (scrH - actualWndH)/2, actualWndW, actualWndH,
        nullptr, nullptr, m_hInstance, this);
    if (!m_hWnd) return 1;

    ApplyWindowTheme(m_hWnd, m_controller);

    ShowWindow(m_hWnd, SW_SHOW);
    UpdateWindow(m_hWnd);

    // Register for session notifications (lock/unlock) to handle camera contention
    WTSRegisterSessionNotification(m_hWnd, NOTIFY_FOR_THIS_SESSION);
    m_sessionNotifRegistered = true;

    MSG msg;
    while (GetMessageW(&msg, nullptr, 0, 0)) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }
    return 0;
}

LRESULT CALLBACK WebviewHost::WndProc(HWND hWnd, UINT msg, WPARAM wp, LPARAM lp) {
    WebviewHost* self;
    if (msg == WM_CREATE) {
        self = (WebviewHost*)((CREATESTRUCT*)lp)->lpCreateParams;
        SetWindowLongPtrW(hWnd, GWLP_USERDATA, (LONG_PTR)self);
    } else {
        self = (WebviewHost*)GetWindowLongPtrW(hWnd, GWLP_USERDATA);
    }
    if (self) return self->HandleMessage(hWnd, msg, wp, lp);
    return DefWindowProcW(hWnd, msg, wp, lp);
}

// Pushes the focus/minimize snapshot into the wizard's frame-loop pacing and
// mirrors minimize into WebView2 visibility: a hidden controller suspends
// Chromium composition and throttles page timers, which also parks the JS
// preview poll. Focus loss alone keeps rendering — the window is still on
// screen; only minimize changes visibility.
void WebviewHost::UpdateBackgroundState() {
    if (m_wizard) {
        m_wizard->SetUnfocused(!m_foregroundActive);
        m_wizard->SetMinimized(m_minimized);
    }
    if (m_controller)
        m_controller->put_IsVisible(m_minimized ? FALSE : TRUE);
}

LRESULT WebviewHost::HandleMessage(HWND hWnd, UINT msg, WPARAM wp, LPARAM lp) {
    switch (msg) {
    case WM_NCCALCSIZE:
        if (m_customFrame && wp) {
            auto* params = reinterpret_cast<NCCALCSIZE_PARAMS*>(lp);
            const LONG outerTop = params->rgrc[0].top;
            const LRESULT result = DefWindowProcW(hWnd, msg, wp, lp);
            // Side/bottom resize borders are mostly outside DWM's visible
            // frame. Its top resize border is visible unless reduced here.
            params->rgrc[0].top = outerTop +
                MulDiv(1, GetDpiForWindow(hWnd), USER_DEFAULT_SCREEN_DPI);
            return result;
        }
        break;
    case WM_SYSCOMMAND:
        // WebView2 drag regions can request maximize on double click. This
        // fixed-height tool deliberately has no maximize button or state.
        if ((wp & 0xfff0) == SC_MAXIMIZE) return 0;
        break;
    case WM_ACTIVATE:
        // LOWORD(wp): WA_ACTIVE/WA_CLICKACTIVE gained the foreground,
        // WA_INACTIVE lost it. Minimization is tracked in WM_SIZE — a
        // restore does not always reactivate, so the two signals stay
        // independent and this handler only writes plain members.
        m_foregroundActive = LOWORD(wp) != WA_INACTIVE;
        UpdateBackgroundState();
        break;
    case WM_ERASEBKGND: {
        RECT rect;
        GetClientRect(hWnd, &rect);
        HDC dc = reinterpret_cast<HDC>(wp);
        const COLORREF previous = SetDCBrushColor(dc, AppBackgroundColor());
        FillRect(dc, &rect, static_cast<HBRUSH>(GetStockObject(DC_BRUSH)));
        SetDCBrushColor(dc, previous);
        return 1;
    }
    case WM_SETTINGCHANGE:
    case WM_THEMECHANGED:
        ApplyWindowTheme(hWnd, m_controller);
        break;
    case WM_CREATE: {
        // Set the window icon (large + small) from the embedded resource
        HICON hIcon = LoadIconW(m_hInstance, MAKEINTRESOURCEW(IDI_ENROLLMENT_ICON));
        if (hIcon) {
            SendMessageW(hWnd, WM_SETICON, ICON_BIG,   reinterpret_cast<LPARAM>(hIcon));
            SendMessageW(hWnd, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(hIcon));
        }

        // WebView2 user data folder must be an absolute path in a per-user
        // writable location: the install dir is ACL-locked to
        // SYSTEM+Administrators and WebView2's sandboxed child processes
        // cannot write there. Derive it from %LOCALAPPDATA% (stable, unlike
        // the inherited TEMP env) and create it recursively before handing
        // it to the loader. The chosen folder and any failure HRESULT are
        // logged — environment creation is otherwise completely silent.
        std::wstring wv2DataDir;
        wchar_t localAppData[MAX_PATH] = {};
        if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_LOCAL_APPDATA, nullptr, 0, localAppData)) && localAppData[0]) {
            wv2DataDir = std::wstring(localAppData) + L"\\LockFace\\WebView2";
            int mkErr = SHCreateDirectoryExW(nullptr, wv2DataDir.c_str(), nullptr);
            if (mkErr != ERROR_SUCCESS && mkErr != ERROR_ALREADY_EXISTS && mkErr != ERROR_FILE_EXISTS) {
                FACELOGIN_WARN(L"WebView2: create UDF dir failed err=%d: %s", mkErr, wv2DataDir.c_str());
                wv2DataDir.clear();
            }
        }
        if (wv2DataDir.empty()) {
            wchar_t tempPath[MAX_PATH] = {};
            if (GetTempPathW(MAX_PATH, tempPath) && tempPath[0]) {
                wv2DataDir = std::wstring(tempPath) + L"LockFaceConsole.WebView2";
                CreateDirectoryW(wv2DataDir.c_str(), nullptr);
            }
        }
        FACELOGIN_INFO(L"WebView2 user data folder: %s",
                       wv2DataDir.empty() ? L"(loader default)" : wv2DataDir.c_str());

        // The loader gives WEBVIEW2_USER_DATA_FOLDER priority over the
        // userDataFolder argument and checks existence, not emptiness: a host
        // that carries the variable set to "" (Wails's go-webview2 does this
        // via preventEnvAndRegistryOverrides) silently discards our folder and
        // falls back to the exe-adjacent default. Remove it so our choice is
        // the one that counts, no matter who launched us.
        SetEnvironmentVariableW(L"WEBVIEW2_USER_DATA_FOLDER", nullptr);

        auto cb = Callback<ICoreWebView2CreateCoreWebView2EnvironmentCompletedHandler>(
            [hWnd](HRESULT result, ICoreWebView2Environment* env) {
                return OnEnvironmentCreated(hWnd, result, env);
            });
        CreateCoreWebView2EnvironmentWithOptions(
            nullptr, wv2DataDir.empty() ? nullptr : wv2DataDir.c_str(), nullptr, cb.Get());
        return 0;
    }
    case WM_GETMINMAXINFO: {
        // Keep the same client height on every page, including enough room
        // for capture progress without shrinking the 16:9 preview. Width can
        // vary from 420 to 680 CSS px; page bodies scroll where necessary.
        // Track sizes are physical px — apply the monitor DPI scale the same
        // way Run() does for the initial size, so this stays correct if the
        // user changes display scaling while the app is open.
        const UINT dpi = GetDpiForWindow(hWnd);
        float dpiScale = dpi / 96.0f;
        DWORD style = static_cast<DWORD>(GetWindowLongW(hWnd, GWL_STYLE));
        RECT rcMin = {0, 0, static_cast<int>(420 * dpiScale), static_cast<int>(CLIENT_HEIGHT_CSS * dpiScale)};
        RECT rcMax = {0, 0, static_cast<int>(680 * dpiScale), static_cast<int>(CLIENT_HEIGHT_CSS * dpiScale)};
        AdjustAppWindowRect(rcMin, style, dpi, m_customFrame);
        AdjustAppWindowRect(rcMax, style, dpi, m_customFrame);
        MINMAXINFO* mmi = reinterpret_cast<MINMAXINFO*>(lp);
        mmi->ptMinTrackSize.x = rcMin.right - rcMin.left;
        mmi->ptMinTrackSize.y = rcMin.bottom - rcMin.top;
        mmi->ptMaxTrackSize.x = rcMax.right - rcMax.left;
        mmi->ptMaxTrackSize.y = rcMax.bottom - rcMax.top;
        return 0;
    }

    case WM_SIZE:
        ResizeWebView(hWnd);
        // Minimize/restore transitions feed the preview pacing tiers (and
        // WebView2 visibility); every other resize leaves them alone.
        if (m_minimized != (wp == SIZE_MINIMIZED)) {
            m_minimized = (wp == SIZE_MINIMIZED);
            UpdateBackgroundState();
            // Camera lifecycle, mirroring the session-lock path: a minimized
            // window has nobody watching the preview, so the camera is
            // released outright instead of idling at the throttled rate, and
            // restored on un-minimize only if it was live at minimize (the
            // JS layer keeps its cam-tab state and keeps polling either
            // way). A capture in flight is never killed by the taskbar — it
            // keeps the camera and falls back to the low pipeline cadence.
            if (m_wizard) {
                if (m_minimized) {
                    if (!m_wizard->IsCaptureRunning()) {
                        m_previewActiveAtMinimize = m_wizard->IsPreviewRunning();
                        if (m_previewActiveAtMinimize) {
                            FACELOGIN_INFO(L"WebviewHost: minimized — releasing camera");
                            m_wizard->StopPreview();
                        }
                    }
                } else if (m_previewActiveAtMinimize) {
                    FACELOGIN_INFO(L"WebviewHost: restored — restarting camera");
                    m_wizard->StartPreview();
                    m_previewActiveAtMinimize = false;
                }
            }
        }
        return 0;

    case WM_MOVE:
        // Moving without resizing sends no WM_SIZE, and Chromium keeps a
        // cached copy of the webview's screen origin for placing native
        // popups (the <select> dropdowns). Re-asserting put_Bounds with an
        // unchanged rect is a no-op — NotifyParentWindowPositionChanged is
        // the documented "parent window moved" signal that refreshes that
        // cached origin. Without it the first dropdown after a move flashes
        // at the old location before snapping to the new one.
        if (m_controller) m_controller->NotifyParentWindowPositionChanged();
        return 0;

    case WM_WTSSESSION_CHANGE:
        if (m_wizard) {
            switch (wp) {
            case WTS_SESSION_LOCK:
                m_wizard->SetSessionLocked(true);
                // Win+L pressed — release camera so login credential provider can use it.
                // Snapshot first: restore on unlock only if the UI had the
                // preview running (it powers the camera off on non-cam tabs).
                m_previewActiveAtLock = m_wizard->IsPreviewRunning();
                FACELOGIN_INFO(L"WebviewHost: session locked — releasing camera "
                               L"(preview was %s)",
                               m_previewActiveAtLock ? L"active" : L"inactive");
                m_wizard->StopPreview();
                break;
            case WTS_SESSION_UNLOCK:
                m_wizard->SetSessionLocked(false);
                // User returned — restart preview only if it was running when
                // the session locked (cam tab active at that moment).
                if (m_previewActiveAtLock) {
                    FACELOGIN_INFO(L"WebviewHost: session unlocked — waiting for camera release");
                    m_wizard->ResumePreviewAfterUnlock();
                } else {
                    FACELOGIN_INFO(L"WebviewHost: session unlocked — camera stays off "
                                   L"(preview was not active at lock)");
                }
                m_previewActiveAtLock = false;
                break;
            }
        }
        return 0;

    case WM_CLOSE:
        DestroyWindow(hWnd);
        return 0;

    case WM_DESTROY:
        if (m_sessionNotifRegistered) {
            WTSUnRegisterSessionNotification(hWnd);
            m_sessionNotifRegistered = false;
        }
        if (m_wizard) m_wizard->StopPreview();
        if (m_controller) { m_controller->Close(); m_controller->Release(); m_controller = nullptr; }
        if (m_webview)    { m_webview->Release(); m_webview = nullptr; }
        if (m_env)        { m_env->Release(); m_env = nullptr; }
        PostQuitMessage(0);
        return 0;
    }
    return DefWindowProcW(hWnd, msg, wp, lp);
}

void WebviewHost::ResizeWebView(HWND hWnd) {
    if (m_controller) {
        RECT rc; GetClientRect(hWnd, &rc);
        m_controller->put_Bounds(rc);
    }
}

void WebviewHost::EnableCustomFrame() {
    if (m_customFrame) return;
    m_customFrame = true;
    RECT rect;
    GetClientRect(m_hWnd, &rect);
    // Remove the caption style itself: shrinking its non-client rectangle
    // leaves DWM painting clipped icon/caption-button fragments at the top.
    // Keep WS_THICKFRAME, WS_SYSMENU and WS_MINIMIZEBOX for native resizing,
    // the system menu and taskbar minimize/restore behavior.
    const DWORD style = static_cast<DWORD>(GetWindowLongW(m_hWnd, GWL_STYLE)) & ~WS_CAPTION;
    SetWindowLongW(m_hWnd, GWL_STYLE, static_cast<LONG>(style));
    AdjustAppWindowRect(rect, style, GetDpiForWindow(m_hWnd), true);
    const MARGINS margins = {1, 1, 1, 1};
    DwmExtendFrameIntoClientArea(m_hWnd, &margins);
    SetWindowPos(m_hWnd, nullptr, 0, 0, rect.right - rect.left,
                 rect.bottom - rect.top,
                 SWP_NOMOVE | SWP_NOZORDER | SWP_NOACTIVATE | SWP_FRAMECHANGED);
}

// ==========================================================================
// HostObject
// ==========================================================================

// Single source of truth for the host-object method surface. Each X() row is
// one JS-callable method: script-visible name, internal DISPID, and the
// statement(s) its DISPATCH_METHOD invocation runs. GetIDsOfNames and the
// Invoke switch below are both generated from this table, so name, id and
// dispatch cannot drift apart. Names resolve at runtime (WebView2 host
// objects have no static type library), so DISPID values are internal only
// and gaps left by removed methods are fine. Bodies may `return` an HRESULT
// directly (argument errors) or fall through to the common S_OK. Keep
// comments inside the table /* */-style: the rows are backslash-continued
// macro arguments, where // would eat the continuation.
#define WEBVIEW_HOST_METHODS(X) \
    X(StartPreview, 1, if (res) *res = MakeBool(m_wizard->StartPreview())) \
    X(StopPreview, 2, m_wizard->StopPreview()) \
    X(GetUsername, 4, if (res) *res = MakeStr(m_wizard->GetUsername())) \
    X(CaptureFaceSamples, 5, { \
        /* Multi-angle capture: optional int argument = angle index */ \
        /* (0=front, 1=left +30°, 2=right −30°); defaults to 0 when absent. */ \
        int angle = 0; \
        if (p->cArgs >= 1) { \
            if (p->rgvarg[0].vt == VT_I4)      angle = p->rgvarg[0].lVal; \
            else if (p->rgvarg[0].vt == VT_R8) angle = static_cast<int>(p->rgvarg[0].dblVal); \
            else return DISP_E_BADPARAMCOUNT; \
        } \
        if (res) *res = MakeBool(m_wizard->CaptureFaceSamples(angle)); \
    }) \
    X(ValidatePassword, 6, { \
        if (p->cArgs < 1) return DISP_E_BADPARAMCOUNT; \
        std::wstring pass(p->rgvarg[0].vt == VT_BSTR ? p->rgvarg[0].bstrVal : L""); \
        /* The COM entry point owns the only plaintext password buffer on */ \
        /* this path (everything downstream takes it by const&) — the */ \
        /* guard zeroes it on every exit, including the DISP_E returns. */ \
        /* Boundary: the rgvarg BSTR itself is owned and freed un-zeroed by */ \
        /* the WebView2/OLE marshaling layer and cannot be scrubbed here */ \
        /* (security audit 1.9.0, finding 1 — recorded boundary; applies to */ \
        /* every BSTR password entry below). */ \
        facelogin::SecureWStringGuard passGuard(pass); \
        if (res) *res = MakeBool(m_wizard->ValidatePassword(pass)); \
    }) \
    X(SaveEnrollment, 7, { \
        /* DISPPARAMS.rgvarg is in REVERSE order: rgvarg[0] is the LAST JS */ \
        /* argument. JS calls SaveEnrollment(password, label), so rgvarg[0] */ \
        /* is the label and rgvarg[1] is the password. (Reading them the */ \
        /* other way round stored the password as the face label — see the */ \
        /* first-enrollment password bug.) */ \
        if (p->cArgs < 1) return DISP_E_BADPARAMCOUNT; \
        std::wstring label = OptionalArg(p, 0); \
        std::wstring pass; \
        facelogin::SecureWStringGuard passGuard(pass); \
        if (p->cArgs >= 2) { \
            pass = (p->rgvarg[1].vt == VT_BSTR) ? std::wstring(p->rgvarg[1].bstrVal) : L""; \
        } else { \
            /* Backward compat: a single-argument call is the password. */ \
            pass = (p->rgvarg[0].vt == VT_BSTR) ? std::wstring(p->rgvarg[0].bstrVal) : L""; \
        } \
        if (res) *res = MakeBool(m_wizard->SaveEnrollment(pass, label)); \
    }) \
    X(GetConfig, 13, if (res) *res = MakeStr(m_wizard->GetConfig())) \
    X(BeginConfigSave, 14, { \
        if (p->cArgs < 1) return DISP_E_BADPARAMCOUNT; \
        std::string json; \
        if (p->rgvarg[0].vt == VT_BSTR && p->rgvarg[0].bstrVal) { \
            json = facelogin::WstrToUtf8(p->rgvarg[0].bstrVal); \
        } \
        if (res) *res = MakeBool(m_wizard->BeginConfigSave(json)); \
    }) \
    X(GetLogLines, 15, if (res) *res = MakeStr(m_wizard->GetLogLines())) \
    X(GetServiceLogLines, 16, if (res) *res = MakeStr(m_wizard->GetServiceLogLines())) \
    X(ClearLog, 17, if (res) *res = MakeBool(m_wizard->ClearLog())) \
    X(GetUserSid, 18, if (res) *res = MakeStr(m_wizard->GetUserSid())) \
    X(GetAccountType, 19, if (res) *res = MakeStr(m_wizard->GetAccountType())) \
    X(GetLatestFrameAndFaces, 20, { \
        const std::string version = facelogin::WstrToUtf8(OptionalArg(p, 0)); \
        if (res) *res = MakeStr(m_wizard->GetLatestFrameAndFaces(version)); \
    }) \
    X(GetCameraList, 21, if (res) *res = MakeStr(m_wizard->GetCameraList())) \
    X(BeginAccountQuery, 22, if (res) *res = MakeBool(m_wizard->BeginAccountQuery())) \
    X(PollAccountQuery, 23, if (res) *res = MakeStr(m_wizard->PollAccountQuery())) \
    X(SaveEnrollmentAppend, 24, { \
        std::wstring label = OptionalArg(p, 0); /* face label */ \
        if (res) *res = MakeBool(m_wizard->SaveEnrollmentAppend(label)); \
    }) \
    X(DeleteFace, 25, { \
        if (p->cArgs < 1) return DISP_E_BADPARAMCOUNT; \
        if (p->rgvarg[0].vt != VT_I4) return DISP_E_TYPEMISMATCH; \
        if (res) *res = MakeBool(m_wizard->DeleteFace(p->rgvarg[0].lVal)); \
    }) \
    X(ClearAllFaces, 26, if (res) *res = MakeBool(m_wizard->ClearAllFaces())) \
    X(RenameFace, 27, { \
        if (p->cArgs < 2) return DISP_E_BADPARAMCOUNT; \
        if (p->rgvarg[1].vt != VT_I4) return DISP_E_TYPEMISMATCH; \
        std::wstring label = OptionalArg(p, 0); \
        if (res) *res = MakeBool(m_wizard->RenameFace(p->rgvarg[1].lVal, label)); \
    }) \
    X(RefreshAccountIdentity, 29, { \
        /* Single argument (password), so rgvarg[0] is it — no reverse-order */ \
        /* ambiguity. Same access pattern as ValidatePassword. */ \
        if (p->cArgs < 1) return DISP_E_BADPARAMCOUNT; \
        std::wstring pass(p->rgvarg[0].vt == VT_BSTR ? p->rgvarg[0].bstrVal : L""); \
        facelogin::SecureWStringGuard passGuard(pass); \
        if (res) *res = MakeBool(m_wizard->RefreshAccountIdentity(pass)); \
    }) \
    X(GetCaptureStatus, 30, if (res) *res = MakeStr(m_wizard->GetCaptureStatus())) \
    X(ClearStaleAccountUpn, 31, if (res) *res = MakeBool(m_wizard->ClearStaleAccountUpn())) \
    X(GetAuthWorkerLogLines, 32, if (res) *res = MakeStr(m_wizard->GetAuthWorkerLogLines())) \
    X(GetCredentialProviderLogLines, 33, if (res) *res = MakeStr(m_wizard->GetCredentialProviderLogLines())) \
    X(ClearFileLog, 34, { \
        std::wstring source = OptionalArg(p, 0); /* "service" | "worker" | "cp" */ \
        if (res) *res = MakeBool(m_wizard->ClearFileLog(source)); \
    }) \
    X(CancelCapture, 35, m_wizard->CancelCapture()) \
    X(GetLearningStatus, 37, if (res) *res = MakeStr(m_wizard->GetLearningStatus())) \
    X(GetLicenseDocument, 38, if (res) *res = MakeStr(ReadUiLicenseDocument(OptionalArg(p, 0)))) \
    X(GetPrivacyConsent, 39, if (res) *res = MakeStr(GetPrivacyConsentJson())) \
    X(AcceptPrivacyConsent, 40, if (res) *res = MakeBool(RecordPrivacyConsent())) \
    X(WithdrawPrivacyConsent, 41, if (res) *res = MakeBool(m_wizard->WithdrawPrivacyConsent())) \
    X(MinimizeWindow, 42, PostMessageW(m_hWnd, WM_SYSCOMMAND, SC_MINIMIZE, 0)) \
    X(CloseWindow, 43, PostMessageW(m_hWnd, WM_CLOSE, 0, 0)) \
    X(GetThemeMode, 44, { \
        switch (ReadThemePref()) { \
        case ThemePref::Light: if (res) *res = MakeStr("light"); break; \
        case ThemePref::Dark:  if (res) *res = MakeStr("dark");  break; \
        default:               if (res) *res = MakeStr("system"); break; \
        } \
    }) \
    X(SetThemeMode, 45, { \
        /* Single BSTR argument: "system" | "light" | "dark". Persisted */ \
        /* under kUserPrefsKeyPath, then the window dressing (DWM caption, */ \
        /* WebView2 default background) re-derives from the same record. */ \
        std::wstring mode = (p->cArgs >= 1 && p->rgvarg[0].vt == VT_BSTR) \
            ? std::wstring(p->rgvarg[0].bstrVal) : L""; \
        bool ok = (mode == L"system" || mode == L"light" || mode == L"dark") && \
                  WriteThemeMode(mode); \
        if (ok) { \
            WebviewHost* self = (WebviewHost*)GetWindowLongPtrW(m_hWnd, GWLP_USERDATA); \
            ApplyWindowTheme(m_hWnd, self ? self->m_controller : nullptr); \
        } \
        if (res) *res = MakeBool(ok); \
    }) \
    X(GetUiLanguage, 50, if (res) *res = MakeStr(ConsoleIsEnglish() ? "en" : "zh-CN")) \
    X(RecalibrateCamera, 55, if (res) *res = MakeBool(m_wizard->Recalibrate())) \
    X(SkipCalibration, 56, m_wizard->SkipCalibration()) \
    X(GetPreviewHealth, 53, if (res) *res = MakeStr(m_wizard->GetPreviewHealth())) \
    X(ReconnectPreview, 54, if (res) *res = MakeBool(m_wizard->RestartPreview())) \
    X(GetLanguageMode, 51, if (res) *res = MakeStr(facelogin::WstrToUtf8(facelogin::ui::LanguageMode()))) \
    X(SetLanguageMode, 52, { \
        if (res) *res = MakeBool(facelogin::ui::SetLanguageMode(OptionalArg(p, 0))); \
    }) \
    X(GetEnrollmentSaveStatus, 47, if (res) *res = MakeStr(m_wizard->GetEnrollmentSaveStatus())) \
    X(GetConfigSaveStatus, 48, if (res) *res = MakeStr(m_wizard->GetConfigSaveStatus())) \
    X(GetAccountSaveStatus, 49, if (res) *res = MakeStr(m_wizard->GetAccountSaveStatus())) \
    X(SetPreviewSize, 46, { \
        /* Canvas backing pixels for preview JPEG encoding. JS calls */ \
        /* SetPreviewSize(width, height); rgvarg is in reverse order, so */ \
        /* rgvarg[1] is width and rgvarg[0] is height. JS numbers arrive */ \
        /* as VT_I4 or VT_R8 (same handling as CaptureFaceSamples). */ \
        if (p->cArgs < 2) return DISP_E_BADPARAMCOUNT; \
        auto hostArgInt = [](const VARIANT& v) -> int { \
            if (v.vt == VT_I4) return v.lVal; \
            if (v.vt == VT_R8) return static_cast<int>(v.dblVal); \
            if (v.vt == VT_UI4) return static_cast<int>(v.ulVal); \
            if (v.vt == VT_I2) return v.iVal; \
            return -1; \
        }; \
        const int width = hostArgInt(p->rgvarg[1]); \
        const int height = hostArgInt(p->rgvarg[0]); \
        if (width < 0 || height < 0) return DISP_E_TYPEMISMATCH; \
        m_wizard->SetPreviewSize(width, height); \
    })

struct HostMethodEntry { const wchar_t* name; DISPID id; };
static constexpr HostMethodEntry kHostMethods[] = {
#define HOST_METHOD_ROW(name, id, body) { L#name, id },
    WEBVIEW_HOST_METHODS(HOST_METHOD_ROW)
#undef HOST_METHOD_ROW
};
static constexpr bool HostMethodIdsUnique() {
    for (size_t i = 0; i < sizeof(kHostMethods) / sizeof(kHostMethods[0]); ++i)
        for (size_t j = i + 1; j < sizeof(kHostMethods) / sizeof(kHostMethods[0]); ++j)
            if (kHostMethods[i].id == kHostMethods[j].id) return false;
    return true;
}
static_assert(HostMethodIdsUnique(), "duplicate DISPID in WEBVIEW_HOST_METHODS");

STDMETHODIMP HostObject::QueryInterface(REFIID riid, void** ppv) {
    if (!ppv) return E_POINTER;
    if (riid == IID_IUnknown || riid == IID_IDispatch) { *ppv = (IDispatch*)this; AddRef(); return S_OK; }
    *ppv = nullptr;
    return E_NOINTERFACE;
}
STDMETHODIMP_(ULONG) HostObject::AddRef()  { return InterlockedIncrement(&m_refCount); }
STDMETHODIMP_(ULONG) HostObject::Release() {
    ULONG c = InterlockedDecrement(&m_refCount);
    if (c == 0) delete this;
    return c;
}

STDMETHODIMP HostObject::GetIDsOfNames(REFIID, LPOLESTR* names, UINT cNames, LCID, DISPID* ids) {
    if (cNames != 1) return E_INVALIDARG;
    std::wstring n(names[0]);
    for (const auto& m : kHostMethods) {
        if (n == m.name) { *ids = m.id; return S_OK; }
    }
    return DISP_E_UNKNOWNNAME;
}

// Read an optional (may be absent) string argument at position argIdx from the
// DISPPARAMS rgvarg array (0 = last JS argument). Returns empty when absent or
// not a BSTR. WebView2's host object passes arguments with VT_BSTR.
static std::wstring OptionalArg(DISPPARAMS* p, UINT argIdx) {
    if (!p || p->cArgs < argIdx + 1) return L"";
    if (p->rgvarg[argIdx].vt != VT_BSTR) return L"";
    return std::wstring(p->rgvarg[argIdx].bstrVal);
}

static VARIANT MakeStr(const std::string& s) {
    VARIANT v; VariantInit(&v);
    if (!s.empty()) {
        int wlen = MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), nullptr, 0);
        if (wlen <= 0) {
            v.vt = VT_BSTR;
            v.bstrVal = SysAllocString(L"");
            return v;
        }
        v.vt = VT_BSTR;
        v.bstrVal = SysAllocStringLen(nullptr, wlen);
        MultiByteToWideChar(CP_UTF8, 0, s.data(), static_cast<int>(s.size()), v.bstrVal, wlen);
    } else { v.vt = VT_BSTR; v.bstrVal = SysAllocString(L""); }
    return v;
}
static VARIANT MakeBool(bool v) { VARIANT var; VariantInit(&var); var.vt = VT_BOOL; var.boolVal = v ? VARIANT_TRUE : VARIANT_FALSE; return var; }
static VARIANT MakeInt(int v)  { VARIANT var; VariantInit(&var); var.vt = VT_I4; var.lVal = v; return var; }

static std::string ReadLicenseDocument(const std::wstring& name) {
    // Expose only the four canonical documents shipped beside the console.
    // The allow-list also prevents path traversal through the WebView bridge.
    if (name != L"LICENSE.txt" && name != L"THIRD_PARTY_NOTICES.txt" &&
        name != L"MODEL_LICENSES.txt" && name != L"PRIVACY.txt" &&
        name != L"MODEL_LICENSES.en.txt" && name != L"PRIVACY.en.txt") {
        return "Unsupported license document.";
    }

    wchar_t exePath[MAX_PATH] = {};
    DWORD length = GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    if (length == 0 || length >= MAX_PATH) return "Unable to locate the console license files.";
    const auto path = std::filesystem::path(exePath).parent_path() / name;
    std::ifstream file(path, std::ios::binary);
    if (!file) return "License document is unavailable. Reinstall LockFace or restore the license files beside LockFaceConsole.exe.";
    return std::string(std::istreambuf_iterator<char>(file), std::istreambuf_iterator<char>());
}

static std::string ReadUiLicenseDocument(const std::wstring& name) {
    if (ConsoleIsEnglish() && (name == L"PRIVACY.txt" || name == L"MODEL_LICENSES.txt")) {
        return ReadLicenseDocument(name.substr(0, name.size() - 4) + L".en.txt");
    }
    return ReadLicenseDocument(name);
}

// ==========================================================================
// Per-user privacy consent record
// ==========================================================================
// The console's camera gate remembers each Windows user's acceptance under
// HKCU\SOFTWARE\LockFace. The installer's machine-wide record only acknowledges
// reading the notice; the same value names here record biometric consent.
// ConsentVersion pins which
// notice text was accepted, ConsentTime when. ConsentWithdrawalPending is
// independent and blocks resumption until deletion and cleanup complete. The
// gate silently resumes while the recorded version still matches the
// 版本：x.y line of the shipped PRIVACY.txt, and reopens on a notice revision,
// a missing record, or an explicit withdrawal from the settings screen.

static const wchar_t* kConsentVersionName = L"ConsentVersion";
static const wchar_t* kConsentTimeName    = L"ConsentTime";

// Recorded values are constrained to these charsets before they are embedded
// in the host JSON, so a hand-edited registry value cannot inject structure
// into the page.
static bool IsVersionChar(wchar_t c) {
    return (c >= L'0' && c <= L'9') || c == L'.';
}
static bool IsTimeChar(wchar_t c) {
    return (c >= L'0' && c <= L'9') || c == L'+' || c == L'-' ||
           c == L':' || c == L'T' || c == L'Z';
}
static bool ValidChars(const std::wstring& s, bool (*pred)(wchar_t)) {
    if (s.empty() || s.size() >= 64) return false;
    for (wchar_t c : s) if (!pred(c)) return false;
    return true;
}

// Extract the 版本：x.y line from the UTF-8 PRIVACY.txt beside the exe. An
// empty result means "cannot determine" — callers then never auto-resume.
static std::wstring ReadNoticeVersion() {
    const std::string text = ReadLicenseDocument(L"PRIVACY.txt");
    // UTF-8 bytes of "版本：" (版 U+7248, 本 U+672C, ： U+FF1A).
    static const char kNeedle[] = "\xE7\x89\x88\xE6\x9C\xAC\xEF\xBC\x9A";
    size_t pos = text.find(kNeedle, 0, sizeof(kNeedle) - 1);
    if (pos == std::string::npos) return L"";
    pos += sizeof(kNeedle) - 1;
    std::string ver;
    while (pos < text.size() &&
           ((text[pos] >= '0' && text[pos] <= '9') || text[pos] == '.')) {
        ver += text[pos++];
    }
    if (ver.empty() || ver.front() == '.' || ver.back() == '.') return L"";
    return facelogin::Utf8ToWstr(ver);
}

static std::wstring NowRfc3339Local() {
    SYSTEMTIME lt;
    GetLocalTime(&lt);
    TIME_ZONE_INFORMATION tzi = {};
    GetTimeZoneInformation(&tzi);
    // Windows bias is the minutes added to local time to get UTC, so the
    // RFC 3339 offset sign is flipped: UTC+8 has bias -480 → "+08:00".
    LONG bias = tzi.Bias;
    wchar_t sign = (bias <= 0) ? L'+' : L'-';
    LONG absBias = (bias < 0) ? -bias : bias;
    wchar_t buf[40] = {};
    swprintf_s(buf, L"%04u-%02u-%02uT%02u:%02u:%02u%c%02ld:%02ld",
               lt.wYear, lt.wMonth, lt.wDay, lt.wHour, lt.wMinute, lt.wSecond,
               sign, absBias / 60, absBias % 60);
    return buf;
}

static bool ReadConsentRecord(std::wstring* version, std::wstring* time) {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kUserPrefsKeyPath, 0, KEY_READ, &key)
            != ERROR_SUCCESS) {
        return false;
    }
    wchar_t vbuf[64] = {}, tbuf[64] = {};
    DWORD vsize = sizeof(vbuf), tsize = sizeof(tbuf), vtype = 0, ttype = 0;
    bool ok =
        RegQueryValueExW(key, kConsentVersionName, nullptr, &vtype,
                         reinterpret_cast<LPBYTE>(vbuf), &vsize) == ERROR_SUCCESS &&
        vtype == REG_SZ &&
        RegQueryValueExW(key, kConsentTimeName, nullptr, &ttype,
                         reinterpret_cast<LPBYTE>(tbuf), &tsize) == ERROR_SUCCESS &&
        ttype == REG_SZ;
    RegCloseKey(key);
    if (!ok) return false;
    std::wstring v(vbuf), t(tbuf);
    if (!ValidChars(v, IsVersionChar) || !ValidChars(t, IsTimeChar)) return false;
    *version = v;
    *time = t;
    return true;
}

static bool RecordPrivacyConsent() {
    if (facelogin::PrivacyWithdrawal().Read() != facelogin::PrivacyWithdrawalState::None) {
        FACELOGIN_WARN(L"Privacy consent refused: finish the pending withdrawal first");
        return false;
    }
    const std::wstring ver = ReadNoticeVersion();
    if (ver.empty()) {
        FACELOGIN_WARN(L"Privacy consent not recorded: PRIVACY.txt version line unreadable");
        return false;
    }
    const std::wstring now = NowRfc3339Local();
    HKEY key = nullptr;
    LSTATUS st = RegCreateKeyExW(HKEY_CURRENT_USER, kUserPrefsKeyPath, 0, nullptr,
                                 0, KEY_WRITE, nullptr, &key, nullptr);
    if (st != ERROR_SUCCESS) {
        FACELOGIN_WARN(L"Privacy consent not recorded: HKCU key create failed err=%ld", st);
        return false;
    }
    bool ok =
        RegSetValueExW(key, kConsentVersionName, 0, REG_SZ,
                       reinterpret_cast<const BYTE*>(ver.c_str()),
                       static_cast<DWORD>((ver.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS &&
        RegSetValueExW(key, kConsentTimeName, 0, REG_SZ,
                       reinterpret_cast<const BYTE*>(now.c_str()),
                       static_cast<DWORD>((now.size() + 1) * sizeof(wchar_t))) == ERROR_SUCCESS;
    RegCloseKey(key);
    if (ok) FACELOGIN_INFO(L"Privacy consent recorded for notice version %s", ver.c_str());
    else    FACELOGIN_WARN(L"Privacy consent record write failed");
    return ok;
}

static std::string GetPrivacyConsentJson() {
    std::wstring ver, time;
    const bool has = ReadConsentRecord(&ver, &time);
    const std::wstring notice = ReadNoticeVersion();
    const auto withdrawal = facelogin::PrivacyWithdrawal().Read();
    std::string json = "{\"withdrawalPending\":" +
        std::string(withdrawal != facelogin::PrivacyWithdrawalState::None ? "true" : "false") +
        ",\"noticeVersion\":\"" + facelogin::WstrToUtf8(notice) +
                       "\",\"record\":";
    if (has) {
        json += "{\"version\":\"" + facelogin::WstrToUtf8(ver) +
                "\",\"time\":\"" + facelogin::WstrToUtf8(time) + "\"}";
    } else {
        json += "null";
    }
    json += "}";
    return json;
}

STDMETHODIMP HostObject::Invoke(DISPID id, REFIID, LCID, WORD wFlags, DISPPARAMS* p, VARIANT* res, EXCEPINFO*, UINT*) {
    if (!m_wizard) return E_FAIL;
    if (res) VariantInit(res);

    // In sync mode, WebView2 calls DISPATCH_PROPERTYGET first to get the
    // method object, then DISPATCH_METHOD with DISPID_VALUE to invoke.
    if (wFlags & DISPATCH_PROPERTYGET) {
        m_lastDispId = id;
        if (res) {
            res->vt = VT_DISPATCH;
            res->pdispVal = this;
            AddRef();
        }
        return S_OK;
    }

    if (wFlags & DISPATCH_METHOD) {
        // DISPID_VALUE means "invoke the previously resolved method"
        if (id == DISPID_VALUE) id = m_lastDispId;

        // One case per WEBVIEW_HOST_METHODS row: adding a method = adding
        // its row there; the dispatch below cannot be left behind.
        switch (id) {
#define HOST_METHOD_CASE(name, did, body) case did: { body; break; }
        WEBVIEW_HOST_METHODS(HOST_METHOD_CASE)
#undef HOST_METHOD_CASE
        default: return DISP_E_MEMBERNOTFOUND;
        }
        return S_OK;
    }

    return DISP_E_MEMBERNOTFOUND;
}
