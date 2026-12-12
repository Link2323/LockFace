#pragma once

#include <windows.h>
#include <objbase.h>
#include <oaidl.h>
#include <string>

// WebView2 uses MIDL `interface` keyword
#ifndef interface
#define interface struct
#endif
#include <WebView2.h>

namespace facelogin {
class EnrollmentWizard;
}

// Main window + WebView2 host
class WebviewHost {
public:
    WebviewHost(HINSTANCE hInstance, facelogin::EnrollmentWizard* wizard);
    ~WebviewHost();
    int Run();
    void ResizeWebView(HWND hWnd);
    void EnableCustomFrame();

    HINSTANCE m_hInstance;
    HWND     m_hWnd = nullptr;
    facelogin::EnrollmentWizard* m_wizard;

    ICoreWebView2Controller*  m_controller = nullptr;
    ICoreWebView2*            m_webview    = nullptr;
    ICoreWebView2Environment* m_env        = nullptr;
    bool m_sessionNotifRegistered = false;
    bool m_customFrame = false;
    // Preview state snapshot taken at WTS_SESSION_LOCK, before the camera is
    // released. The unlock restore must only bring the camera back if the UI
    // actually had it on (cam tab active) — the JS layer owns that state and
    // stops the preview when switching to faces/settings/logs, so an
    // unconditional restart would leave the camera live behind those screens
    // with the JS "viewing" flag desynchronized (nobody stops it again).
    bool m_previewActiveAtLock = false;
    // Same snapshot for minimize/restore: the camera is released outright
    // when the window goes to the taskbar (nobody can see the preview), and
    // brought back on restore only if it was live at minimize. Independent
    // of the lock flag — a session can lock while minimized and vice versa.
    bool m_previewActiveAtMinimize = false;
    // Focus/minimize snapshot for preview pacing (see UpdateBackgroundState).
    bool m_foregroundActive = true;
    bool m_minimized = false;

    std::string m_html;

private:
    static LRESULT CALLBACK WndProc(HWND hWnd, UINT msg, WPARAM wp, LPARAM lp);
    LRESULT HandleMessage(HWND hWnd, UINT msg, WPARAM wp, LPARAM lp);
    // Pushes m_foregroundActive/m_minimized into the wizard's pacing flag and
    // mirrors minimize into WebView2 controller visibility.
    void UpdateBackgroundState();
};

class HostObject : public IDispatch {
public:
    HostObject(facelogin::EnrollmentWizard* w, HWND hWnd)
        : m_wizard(w), m_hWnd(hWnd), m_refCount(1), m_lastDispId(0) {}

    STDMETHOD(QueryInterface)(REFIID riid, void** ppv);
    STDMETHOD_(ULONG, AddRef)();
    STDMETHOD_(ULONG, Release)();
    STDMETHOD(GetTypeInfoCount)(UINT*) override { return E_NOTIMPL; }
    STDMETHOD(GetTypeInfo)(UINT, LCID, ITypeInfo**) override { return E_NOTIMPL; }
    STDMETHOD(GetIDsOfNames)(REFIID, LPOLESTR*, UINT, LCID, DISPID*) override;
    STDMETHOD(Invoke)(DISPID, REFIID, LCID, WORD, DISPPARAMS*, VARIANT*, EXCEPINFO*, UINT*) override;

private:
    facelogin::EnrollmentWizard* m_wizard;
    HWND m_hWnd;
    ULONG m_refCount;
    DISPID m_lastDispId;
};
