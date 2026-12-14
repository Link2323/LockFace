#include "webcam_capture_dshow.h"
#include <thread>
#include "../common/logger.h"
#include <oaidl.h>
#include <oleauto.h>
#include <new>
#include <utility>

#pragma comment(lib, "strmiids.lib")

namespace facelogin {

using Microsoft::WRL::ComPtr;

// ============================================================================
// Static COM helpers
// ============================================================================

thread_local bool WebcamCaptureDS::s_comOwned = false;
thread_local int  WebcamCaptureDS::s_comRefCount = 0;

bool WebcamCaptureDS::InitializeCOM() {
    if (s_comRefCount == 0) {
        HRESULT hr = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
        if (hr == RPC_E_CHANGED_MODE) {
            // WebView2 initializes LockFaceConsole's UI thread as STA. Do
            // not try to change it to MTA: DirectShow operates correctly in
            // that existing apartment, which remains owned by the UI host.
            FACELOGIN_INFO(L"DS using existing COM apartment");
        } else if (FAILED(hr)) {
            FACELOGIN_ERROR(L"DS CoInitializeEx(COINIT_MULTITHREADED) failed: 0x%08X", hr);
            return false;
        } else {
            s_comOwned = true;
        }
    }
    s_comRefCount++;
    return true;
}

void WebcamCaptureDS::ShutdownCOM() {
    if (s_comRefCount > 0) {
        s_comRefCount--;
        if (s_comRefCount == 0 && s_comOwned) {
            CoUninitialize();
            s_comOwned = false;
        }
    }
}

// ============================================================================
// Construction / destruction
// ============================================================================

WebcamCaptureDS::WebcamCaptureDS()
    : m_callback(this)
{
    InitializeCriticalSection(&m_frameCs);
}

WebcamCaptureDS::~WebcamCaptureDS() {
    Shutdown();
    DeleteCriticalSection(&m_frameCs);
}

// ============================================================================
// SampleCB — ISampleGrabberCB
// ============================================================================

STDMETHODIMP WebcamCaptureDS::GrabberCB::QueryInterface(REFIID riid, void** ppv) {
    if (riid == IID_IUnknown || riid == IID_ISampleGrabberCB) {
        *ppv = static_cast<ISampleGrabberCB*>(this);
        AddRef();
        return S_OK;
    }
    *ppv = nullptr;
    return E_NOINTERFACE;
}

STDMETHODIMP_(ULONG) WebcamCaptureDS::GrabberCB::AddRef() {
    return InterlockedIncrement(&m_refCount);
}

STDMETHODIMP_(ULONG) WebcamCaptureDS::GrabberCB::Release() {
    return InterlockedDecrement(&m_refCount);
}

STDMETHODIMP WebcamCaptureDS::GrabberCB::SampleCB(double, IMediaSample*) {
    return S_OK;
}

STDMETHODIMP WebcamCaptureDS::GrabberCB::BufferCB(double, BYTE* buffer, long len) {
    // A failed SetFormat may leave the graph at its default resolution.
    // Never count a truncated RGB24 sample as a fresh frame.
    if (!buffer || len <= 0 || len < ((m_parent->m_width*3LL+3)&~3LL)*m_parent->m_height)
        return S_OK;

    EnterCriticalSection(&m_parent->m_frameCs);

    if (m_parent->m_frameSize < len) {
        delete[] m_parent->m_frameBuffer;
        m_parent->m_frameBuffer = new (std::nothrow) BYTE[len];
        if (!m_parent->m_frameBuffer) {
            LeaveCriticalSection(&m_parent->m_frameCs);
            return E_OUTOFMEMORY;
        }
        m_parent->m_frameSize = len;
    }

    memcpy(m_parent->m_frameBuffer, buffer, len);
    m_parent->m_frameReady = true;
    m_parent->m_receivedAt = std::chrono::steady_clock::now();
    ++m_parent->m_frameSeq;

    LeaveCriticalSection(&m_parent->m_frameCs);
    return S_OK;
}

// ============================================================================
// Camera enumeration
// ============================================================================

static bool GetPin(IBaseFilter* pFilter, PIN_DIRECTION dir, ComPtr<IPin>& pin) {
    ComPtr<IEnumPins> enumPins;
    if (FAILED(pFilter->EnumPins(enumPins.GetAddressOf()))) return false;

    ComPtr<IPin> current;
    while (enumPins->Next(1, current.ReleaseAndGetAddressOf(), nullptr) == S_OK) {
        PIN_DIRECTION pinDir;
        if (SUCCEEDED(current->QueryDirection(&pinDir)) && pinDir == dir) {
            pin = std::move(current);
            return true;
        }
    }
    return false;
}

bool WebcamCaptureDS::FindMoniker(const std::wstring& devicePath,
                                  ComPtr<IMoniker>& chosen) {
    ComPtr<ICreateDevEnum> devEnum;
    HRESULT hr = CoCreateInstance(CLSID_SystemDeviceEnum, nullptr,
                                  CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&devEnum));
    if (FAILED(hr)) {
        FACELOGIN_ERROR(L"DS CoCreateInstance(SystemDeviceEnum) failed: 0x%08X", hr);
        return false;
    }

    ComPtr<IEnumMoniker> enumMoniker;
    hr = devEnum->CreateClassEnumerator(CLSID_VideoInputDeviceCategory,
                                        enumMoniker.GetAddressOf(), 0);
    if (FAILED(hr) || !enumMoniker) {
        FACELOGIN_WARN(L"DS: no video capture devices found (pEnum=%p, hr=0x%08X)",
                       (void*)enumMoniker.Get(), hr);
        return false;
    }

    // Match the configured DirectShow DevicePath. A configured path is
    // authoritative: right after boot the configured camera can drop off the
    // enumeration for tens of seconds (USB re-enumeration churn, observed
    // 2026-09-13: matched at preload, 0x80070003 on activation ~12 s later,
    // back in enumeration ~10 s after that). Falling back to the first
    // moniker then silently put a DIFFERENT camera on the auth critical path
    // — two guaranteed empty-scene failures per cold boot — so an absent
    // configured camera fails after any caller-supplied enumeration window
    // with the existing "摄像头不可用"
    // report; only a host with no camera configured at all may take the
    // first device.
    ComPtr<IMoniker> match;
    std::wstring matchName;
    ComPtr<IMoniker> first;
    std::wstring firstName, firstPath;
    ComPtr<IMoniker> moniker;
    ULONG fetched = 0;
    while (enumMoniker->Next(1, moniker.ReleaseAndGetAddressOf(), &fetched) == S_OK &&
           fetched == 1) {
        ComPtr<IPropertyBag> bag;
        std::wstring friendly;
        std::wstring dsPath;
        if (SUCCEEDED(moniker->BindToStorage(nullptr, nullptr, IID_PPV_ARGS(&bag)))) {
            VARIANT var; VariantInit(&var);
            if (SUCCEEDED(bag->Read(L"FriendlyName", &var, nullptr)) && var.vt == VT_BSTR) {
                friendly = var.bstrVal;
            }
            VariantClear(&var);
            {
                if (SUCCEEDED(bag->Read(L"DevicePath", &var, nullptr)) && var.vt == VT_BSTR) {
                    dsPath = var.bstrVal;
                }
                VariantClear(&var);
            }
        }
        if (!first) {
            first = moniker;
            firstName = friendly;
            firstPath = dsPath;
        }
        if (!devicePath.empty() && !match && dsPath == devicePath) {
            match = moniker;
            matchName = friendly;
        }
        fetched = 0;
    }

    if (match) {
        m_devicePath = devicePath;
        chosen = std::move(match);
        FACELOGIN_INFO(L"DS: using configured camera (matched DevicePath, \"%s\")",
                       matchName.c_str());
    } else if (first && devicePath.empty()) {
        m_devicePath = firstPath;
        chosen = std::move(first);
        FACELOGIN_INFO(L"DS: no camera configured — using first device (\"%s\")",
                       firstName.c_str());
    } else {
        FACELOGIN_WARN(L"DS: configured camera not found in enumeration "
                       L"(device absent or not ready)");
        return false;
    }
    return true;
}

bool WebcamCaptureDS::BindMoniker(IMoniker* pMoniker, ComPtr<IBaseFilter>& filter) {
    IBaseFilter* raw = nullptr;
    const HRESULT hr = pMoniker->BindToObject(nullptr, nullptr, IID_IBaseFilter,
                                               (void**)&raw);
    if (FAILED(hr)) {
        FACELOGIN_ERROR(L"DS BindToObject (camera) failed: 0x%08X", hr);
        return false;
    }
    filter.Attach(raw);
    // Graph-build step detail — DEBUG; the final "DirectShow webcam
    // initialized" line at the end of Initialize() is the INFO-level summary.
    FACELOGIN_DEBUG(L"DS: bound video capture device");
    return true;
}

bool WebcamCaptureDS::FindCamera(const std::wstring& devicePath,
                                 ComPtr<IBaseFilter>& filter,
                                 std::chrono::steady_clock::time_point enumerationDeadline) {
    ComPtr<IMoniker> moniker;
    while (!FindMoniker(devicePath, moniker)) {
        // Re-enumerate only. Never repeat activation or change the device.
        using namespace std::chrono;
        if (steady_clock::now() + milliseconds(200) >= enumerationDeadline) return false;
        std::this_thread::sleep_for(milliseconds(200));
        if (steady_clock::now() >= enumerationDeadline) return false;
    }
    return BindMoniker(moniker.Get(), filter);
}

std::vector<CameraDeviceInfo> WebcamCaptureDS::ListCameras() {
    std::vector<CameraDeviceInfo> devices;
    if (!InitializeCOM()) return devices;

    ComPtr<ICreateDevEnum> devEnum;
    HRESULT hr = CoCreateInstance(CLSID_SystemDeviceEnum, nullptr,
                                  CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&devEnum));
    if (FAILED(hr)) {
        ShutdownCOM();
        return devices;
    }

    ComPtr<IEnumMoniker> enumerator;
    hr = devEnum->CreateClassEnumerator(CLSID_VideoInputDeviceCategory,
                                        enumerator.GetAddressOf(), 0);
    if (FAILED(hr) || !enumerator) {
        ShutdownCOM();
        return devices;
    }

    ComPtr<IMoniker> moniker;
    ULONG fetched = 0;
    while (enumerator->Next(1, moniker.ReleaseAndGetAddressOf(), &fetched) == S_OK &&
           fetched == 1) {
        ComPtr<IPropertyBag> bag;
        if (SUCCEEDED(moniker->BindToStorage(nullptr, nullptr,
                                             IID_PPV_ARGS(&bag)))) {
            CameraDeviceInfo info;
            VARIANT value;
            VariantInit(&value);
            if (SUCCEEDED(bag->Read(L"DevicePath", &value, nullptr)) &&
                value.vt == VT_BSTR && value.bstrVal) {
                info.devicePath = value.bstrVal;
            }
            VariantClear(&value);
            VariantInit(&value);
            if (SUCCEEDED(bag->Read(L"FriendlyName", &value, nullptr)) &&
                value.vt == VT_BSTR && value.bstrVal) {
                info.friendlyName = value.bstrVal;
            }
            VariantClear(&value);
            if (!info.devicePath.empty() || !info.friendlyName.empty()) {
                devices.push_back(std::move(info));
            }
        }
        fetched = 0;
    }
    ShutdownCOM();
    return devices;
}

// ============================================================================
// Filter graph construction
// ============================================================================

// Device-independent half of graph construction: FilterGraph, the RGB24
// SampleGrabber and the Null Renderer. Touches no capture device, so it is
// safe to run during lock-screen preload.
bool WebcamCaptureDS::BuildSkeleton() {
    HRESULT hr = CoCreateInstance(CLSID_FilterGraph, nullptr, CLSCTX_INPROC_SERVER,
                                  IID_PPV_ARGS(&m_pGraph));
    if (FAILED(hr)) {
        FACELOGIN_ERROR(L"DS CoCreateInstance(FilterGraph) failed: 0x%08X", hr);
        return false;
    }

    ComPtr<IBaseFilter> grabberFilter;
    hr = CoCreateInstance(CLSID_SampleGrabber, nullptr, CLSCTX_INPROC_SERVER,
                          IID_PPV_ARGS(&grabberFilter));
    if (FAILED(hr)) {
        FACELOGIN_ERROR(L"DS CoCreateInstance(SampleGrabber) failed: 0x%08X", hr);
        return false;
    }

    hr = m_pGraph->AddFilter(grabberFilter.Get(), L"Sample Grabber");
    if (FAILED(hr)) {
        return false;
    }

    // ISampleGrabber is the locally declared minimal interface (Win10+ SDK
    // dropped it), so QI goes through its explicit IID — no __uuidof.
    hr = grabberFilter->QueryInterface(
        IID_ISampleGrabber, reinterpret_cast<void**>(m_pGrabber.ReleaseAndGetAddressOf()));
    // grabberFilter releases on scope exit — the graph owns its reference now
    if (FAILED(hr)) {
        FACELOGIN_ERROR(L"DS QueryInterface(ISampleGrabber) failed: 0x%08X", hr);
        return false;
    }

    // Configure Sample Grabber: RGB24, BufferCB (not buffered)
    {
        AM_MEDIA_TYPE mt = {};
        mt.majortype  = MEDIATYPE_Video;
        mt.subtype    = MEDIASUBTYPE_RGB24;
        mt.formattype = FORMAT_VideoInfo;
        hr = m_pGrabber->SetMediaType(&mt);
        if (FAILED(hr)) {
            FACELOGIN_ERROR(L"DS SetMediaType(RGB24) failed: 0x%08X", hr);
            return false;
        }

        hr = m_pGrabber->SetBufferSamples(FALSE);
        if (FAILED(hr)) {
            FACELOGIN_ERROR(L"DS SetBufferSamples(FALSE) failed: 0x%08X", hr);
            return false;
        }

        hr = m_pGrabber->SetCallback(&m_callback, 1);  // 1 = BufferCB
        if (FAILED(hr)) {
            FACELOGIN_ERROR(L"DS SetCallback failed: 0x%08X", hr);
            return false;
        }
    }

    hr = CoCreateInstance(CLSID_NullRenderer, nullptr, CLSCTX_INPROC_SERVER,
                          IID_PPV_ARGS(&m_pNullRenderer));
    if (FAILED(hr)) {
        FACELOGIN_ERROR(L"DS CoCreateInstance(NullRenderer) failed: 0x%08X", hr);
        return false;
    }

    hr = m_pGraph->AddFilter(m_pNullRenderer.Get(), L"Null Renderer");
    if (FAILED(hr)) {
        FACELOGIN_ERROR(L"DS AddFilter(NullRenderer) failed: 0x%08X", hr);
        return false;
    }

    // Software only: no capture filter, device binding or connected pins.
    // Failure is optional; Initialize can still use Intelligent Connect.
    hr = CoCreateInstance(CLSID_AVIDec, nullptr, CLSCTX_INPROC_SERVER,
                          IID_PPV_ARGS(&m_pDecoder));
    if (SUCCEEDED(hr)) {
        hr = m_pGraph->AddFilter(m_pDecoder.Get(), L"AVI Decompressor");
        if (FAILED(hr)) {
            m_pDecoder.Reset();
        }
    }
    if (FAILED(hr)) {
        FACELOGIN_DEBUG(L"DS: optional AVI Decompressor unavailable: 0x%08X", hr);
    }

    // Software-only candidates: do not bind or query the camera during preload.
    hr = CoCreateInstance(CLSID_MjpegDec, nullptr, CLSCTX_INPROC_SERVER,
                          IID_PPV_ARGS(&m_pMjpegDecoder));
    if (SUCCEEDED(hr)) {
        hr = m_pGraph->AddFilter(m_pMjpegDecoder.Get(), L"MJPEG Decompressor");
        if (FAILED(hr)) m_pMjpegDecoder.Reset();
    }
    if (FAILED(hr)) {
        FACELOGIN_DEBUG(L"DS: optional MJPEG Decompressor unavailable: 0x%08X", hr);
    }

    return true;
}

bool WebcamCaptureDS::ConnectCapture(IPin* pCaptureOut, IPin* pGrabberIn,
                                      const GUID& captureSubtype) {
    m_directDecoder = false;
    m_directMjpeg = false;
    bool preferDecoder = captureSubtype == MEDIASUBTYPE_YUY2;
    bool useMjpeg = false;
    if (captureSubtype == MEDIASUBTYPE_MJPG && m_pMjpegDecoder) {
        if (m_pDecoder) {
            const HRESULT hr = m_pGraph->RemoveFilter(m_pDecoder.Get());
            if (FAILED(hr)) {
                FACELOGIN_ERROR(L"DS unused AVI decoder RemoveFilter failed: 0x%08X", hr);
                return false;
            }
            m_pDecoder.Reset();
        }
        m_pDecoder = std::move(m_pMjpegDecoder);
        preferDecoder = useMjpeg = true;
    }
    if (m_pMjpegDecoder) {
        const HRESULT hr = m_pGraph->RemoveFilter(m_pMjpegDecoder.Get());
        if (FAILED(hr)) {
            FACELOGIN_ERROR(L"DS unused MJPEG decoder RemoveFilter failed: 0x%08X", hr);
            return false;
        }
        m_pMjpegDecoder.Reset();
    }
    if (m_pDecoder) {
        ComPtr<IPin> decoderIn;
        ComPtr<IPin> decoderOut;
        HRESULT directHr = VFW_E_TYPE_NOT_ACCEPTED;
        if (preferDecoder &&
            GetPin(m_pDecoder.Get(), PINDIR_INPUT, decoderIn) &&
            GetPin(m_pDecoder.Get(), PINDIR_OUTPUT, decoderOut)) {
            directHr = m_pGraph->ConnectDirect(pCaptureOut, decoderIn.Get(), nullptr);
            if (SUCCEEDED(directHr)) {
                directHr = m_pGraph->ConnectDirect(decoderOut.Get(), pGrabberIn, nullptr);
            }
            if (SUCCEEDED(directHr)) {
                m_directDecoder = true;
                m_directMjpeg = useMjpeg;
                return true;
            }
        }

        // Both ends must be disconnected, including the successful first
        // leg when the second fails. Never retry with a partially wired graph.
        bool disconnected = true;
        for (IPin* pin : {pCaptureOut, decoderIn.Get(), decoderOut.Get(), pGrabberIn}) {
            if (pin) {
                const HRESULT hr = m_pGraph->Disconnect(pin);
                if (FAILED(hr)) {
                    FACELOGIN_ERROR(L"DS decoder rollback Disconnect failed: 0x%08X", hr);
                    disconnected = false;
                }
            }
        }
        const HRESULT removeHr = m_pGraph->RemoveFilter(m_pDecoder.Get());
        if (FAILED(removeHr)) {
            FACELOGIN_ERROR(L"DS decoder rollback RemoveFilter failed: 0x%08X", removeHr);
            return false;
        }
        m_pDecoder.Reset();
        if (!disconnected) return false;
        if (preferDecoder) {
            FACELOGIN_DEBUG(L"DS: direct decoder connection unavailable: 0x%08X; "
                            L"using Intelligent Connect", directHr);
        }
    }

    const HRESULT hr = m_pGraph->Connect(pCaptureOut, pGrabberIn);
    if (FAILED(hr)) {
        FACELOGIN_ERROR(L"DS Connect(capture→grabber) failed: 0x%08X", hr);
        return false;
    }
    return true;
}

// Device-dependent half: add the capture filter, negotiate the resolution,
// manually connect  Capture → SampleGrabber → Null Renderer,  and query
// IMediaControl. Data only flows once the caller Run()s the graph.
bool WebcamCaptureDS::AttachCapture(IBaseFilter* pCapture, int width, int height) {
    GUID captureSubtype = GUID_NULL;
    HRESULT hr = m_pGraph->AddFilter(pCapture, L"Video Capture");
    if (FAILED(hr)) {
        FACELOGIN_ERROR(L"DS AddFilter(capture) failed: 0x%08X", hr);
        return false;
    }

    // Try to set resolution via IAMStreamConfig
    {
        ComPtr<IPin> captureOut;
        if (GetPin(pCapture, PINDIR_OUTPUT, captureOut)) {
            ComPtr<IAMStreamConfig> config;
            hr = captureOut->QueryInterface(IID_PPV_ARGS(&config));
            if (SUCCEEDED(hr)) {
                AM_MEDIA_TYPE* pmt = nullptr;
                hr = config->GetFormat(&pmt);
                if (SUCCEEDED(hr) && pmt) {
                    // Use direct software decoders only for native YUY2/MJPG.
                    captureSubtype = pmt->subtype;
                    if (pmt->formattype == FORMAT_VideoInfo) {
                        auto* pVih = (VIDEOINFOHEADER*)pmt->pbFormat;
                        pVih->bmiHeader.biWidth  = width;
                        pVih->bmiHeader.biHeight = height;
                        pVih->bmiHeader.biSizeImage = width * height * 3;
                        hr = config->SetFormat(pmt);
                        if (SUCCEEDED(hr))
                            FACELOGIN_DEBUG(L"DS: set capture format %dx%d", width, height);
                        else
                            FACELOGIN_WARN(L"DS SetFormat failed: 0x%08X, using default", hr);
                    }
                    FreeMediaType(*pmt);
                    CoTaskMemFree(pmt);
                }
            }
        }
    }

    // Manually connect the graph:
    //    Capture output → SampleGrabber input
    //    SampleGrabber output → Null Renderer input
    // This ensures data flows through the SampleGrabber so BufferCB fires.
    {
        // The skeleton added the grabber under a known name; recover its
        // IBaseFilter from the graph for pin lookup.
        ComPtr<IBaseFilter> grabberFilter;
        hr = m_pGraph->FindFilterByName(L"Sample Grabber",
                                        grabberFilter.GetAddressOf());
        if (FAILED(hr) || !grabberFilter) {
            FACELOGIN_ERROR(L"DS: Sample Grabber filter missing from graph");
            return false;
        }

        ComPtr<IPin> grabberIn;
        ComPtr<IPin> grabberOut;
        ComPtr<IPin> nullIn;
        if (!GetPin(grabberFilter.Get(), PINDIR_INPUT, grabberIn) ||
            !GetPin(grabberFilter.Get(), PINDIR_OUTPUT, grabberOut) ||
            !GetPin(m_pNullRenderer.Get(), PINDIR_INPUT, nullIn)) {
            FACELOGIN_ERROR(L"DS: failed to get pins for graph connection");
            return false;
        }

        ComPtr<IPin> captureOut;
        if (!GetPin(pCapture, PINDIR_OUTPUT, captureOut)) {
            FACELOGIN_ERROR(L"DS: failed to get pins for graph connection");
            return false;
        }

        // Connect capture → grabber
        if (!ConnectCapture(captureOut.Get(), grabberIn.Get(), captureSubtype)) {
            return false;
        }

        // The source pin has negotiated its native format now. The grabber
        // downstream sees decoded RGB24 and cannot identify that mode.
        m_captureMode.clear();
        AM_MEDIA_TYPE actual{};
        if (SUCCEEDED(captureOut->ConnectionMediaType(&actual))) {
            if (actual.formattype == FORMAT_VideoInfo && actual.pbFormat &&
                actual.cbFormat >= sizeof(VIDEOINFOHEADER)) {
                const auto& v = *reinterpret_cast<const VIDEOINFOHEADER*>(actual.pbFormat);
                wchar_t subtype[40]{};
                if (v.AvgTimePerFrame > 0 && StringFromGUID2(actual.subtype, subtype, 40)) {
                    m_captureMode = std::to_wstring(v.bmiHeader.biWidth) + L"x" +
                        std::to_wstring(v.bmiHeader.biHeight) + subtype +
                        std::to_wstring(v.AvgTimePerFrame);
                }
            }
            FreeMediaType(actual);
        }

        // Connect grabber → null renderer
        hr = m_pGraph->Connect(grabberOut.Get(), nullIn.Get());
        if (FAILED(hr)) {
            FACELOGIN_ERROR(L"DS Connect(grabber→null) failed: 0x%08X", hr);
            return false;
        }

        AM_MEDIA_TYPE decoded{};
        if (FAILED(m_pGrabber->GetConnectedMediaType(&decoded))) return false;
        const auto* video = decoded.formattype == FORMAT_VideoInfo &&
            decoded.cbFormat >= sizeof(VIDEOINFOHEADER) ?
            reinterpret_cast<const VIDEOINFOHEADER*>(decoded.pbFormat) : nullptr;
        bool valid = video && decoded.subtype == MEDIASUBTYPE_RGB24 &&
            video->bmiHeader.biWidth > 0 && video->bmiHeader.biWidth <= 16384 &&
            video->bmiHeader.biHeight > 0 && video->bmiHeader.biHeight <= 16384;
        if (valid) {
            m_width = video->bmiHeader.biWidth;
            m_height = video->bmiHeader.biHeight;
        }
        FreeMediaType(decoded);
        if (!valid) {
            FACELOGIN_ERROR(L"DS: invalid decoded camera format");
            return false;
        }
        FACELOGIN_DEBUG(L"DS: graph connected capture→grabber→null");
    }

    // Query IMediaControl
    hr = m_pGraph->QueryInterface(IID_PPV_ARGS(&m_pControl));
    if (FAILED(hr)) {
        FACELOGIN_ERROR(L"DS QueryInterface(IMediaControl) failed: 0x%08X", hr);
        return false;
    }

    return true;
}

// ============================================================================
// Public API
// ============================================================================

bool WebcamCaptureDS::Preload(const std::wstring& devicePath) {
    if (m_initialized || m_preloadValid) return m_preloadValid;

    if (!InitializeCOM()) {
        FACELOGIN_ERROR(L"DS: COM init failed (preload)");
        return false;
    }
    if (!FindMoniker(devicePath, m_pMoniker)) {
        ShutdownCOM();
        return false;
    }
    if (!BuildSkeleton()) {
        FACELOGIN_WARN(L"DS: graph skeleton build failed — full init at AUTH_START");
        DiscardPreload();
        ShutdownCOM();
        return false;
    }
    m_preloadDevicePath = devicePath;
    m_preloadValid = true;
    FACELOGIN_INFO(L"DS preload: camera moniker resolved + graph skeleton ready "
                   L"(device not activated)");
    return true;
}

void WebcamCaptureDS::ResetGraphResources() {
    m_pGrabber.Reset();
    m_pNullRenderer.Reset();
    m_pCapture.Reset();
    m_pDecoder.Reset();
    m_pMjpegDecoder.Reset();
    m_pGraph.Reset();
    m_pMoniker.Reset();
    m_preloadDevicePath.clear();
    m_preloadValid = false;
    m_directDecoder = false;
    m_directMjpeg = false;
}

void WebcamCaptureDS::DiscardPreload() {
    m_pControl.Reset();
    ResetGraphResources();
}

bool WebcamCaptureDS::Initialize(int preferredWidth, int preferredHeight,
                                 const std::wstring& devicePath,
                                 std::chrono::steady_clock::time_point enumerationDeadline) {
    if (m_initialized) return true;

    m_width  = preferredWidth;
    m_height = preferredHeight;

    if (!InitializeCOM()) {
        FACELOGIN_ERROR(L"DS: COM init failed");
        return false;
    }

    // Prefer the preload (registry enumeration + graph skeleton) built while
    // the desktop was locked: BindToObject — the device ACTIVATION — runs
    // here for the first time. A stale moniker (device list changed while
    // locked) re-enumerates; a preload mismatch or failure falls through to
    // the full legacy construction.
    if (m_preloadValid && devicePath == m_preloadDevicePath) {
        if (BindMoniker(m_pMoniker.Get(), m_pCapture)) {
            // The activation is done; the moniker (a device-registry pointer)
            // is no longer needed while the graph streams.
            m_pMoniker.Reset();
        } else {
            FACELOGIN_WARN(L"DS: preloaded moniker no longer binds — re-enumerating");
            ComPtr<IMoniker> fresh;
            const bool rebound = FindMoniker(devicePath, fresh) &&
                                 BindMoniker(fresh.Get(), m_pCapture);
            if (!rebound) DiscardPreload();
        }
    } else {
        DiscardPreload();
    }

    if (!m_pGraph && !BuildSkeleton()) {
        FACELOGIN_ERROR(L"DS: failed to build capture graph");
        DiscardPreload();
        ShutdownCOM();
        return false;
    }
    if (!m_pCapture && !FindCamera(devicePath, m_pCapture, enumerationDeadline)) {
        FACELOGIN_ERROR(L"DS: no camera found — check if camera is connected and "
                        L"drivers are installed.");
        DiscardPreload();
        ShutdownCOM();
        return false;
    }
    if (!AttachCapture(m_pCapture.Get(), m_width, m_height)) {
        FACELOGIN_ERROR(L"DS: failed to build capture graph");
        DiscardPreload();
        ShutdownCOM();
        return false;
    }

    HRESULT hr = m_pControl->Run();
    if (FAILED(hr)) {
        FACELOGIN_ERROR(L"DS IMediaControl::Run failed: 0x%08X", hr);
        Shutdown();
        return false;
    }

    m_initialized = true;
    FACELOGIN_INFO(L"DirectShow webcam initialized: %dx%d RGB24%s%s",
                   m_width, m_height,
                   m_preloadValid ? L" (preloaded skeleton)" : L"",
                   m_directDecoder ? (m_directMjpeg ? L" (MJPEG direct)" : L" (AVI direct)") : L" (Intelligent Connect)");
    return true;
}

void WebcamCaptureDS::Pause() {
    if (m_pControl && m_initialized) {
        m_pControl->Stop();
        // Discard any stale frame so the next resume starts fresh
        EnterCriticalSection(&m_frameCs);
        m_frameReady = false;
        LeaveCriticalSection(&m_frameCs);
        FACELOGIN_INFO(L"DS: graph stopped (camera LED off)");
    }
}

long long WebcamCaptureDS::SourceAgeMs() {
    using namespace std::chrono;
    EnterCriticalSection(&m_frameCs);
    const auto age = m_frameReady ? duration_cast<milliseconds>(steady_clock::now()-m_receivedAt).count() : -1;
    LeaveCriticalSection(&m_frameCs);
    return age;
}

bool WebcamCaptureDS::GrabFrame(FrameImage& outFrame, unsigned long long* frameSequence,
                                unsigned long long afterSequence) {
    if (!m_initialized) return false;

    EnterCriticalSection(&m_frameCs);

    if (!m_frameReady || !m_frameBuffer || m_frameSize == 0 ||
        m_frameSeq <= afterSequence) {
        LeaveCriticalSection(&m_frameCs);
        return false;
    }

    long stride = (m_width * 3 + 3) & ~3;
    outFrame.set_size(m_height, m_width);

    // DirectShow RGB24 is bottom-up (biHeight > 0 in VIDEOINFOHEADER
    // means the first scan line is the bottom of the image).
    // FrameImage uses top-down indexing, so we flip vertically.
    //
    // DShow RGB24 byte order: B, G, R
    // RgbPixel struct order: red, green, blue → mem layout = R, G, B
    // → need to swap R↔B

    const BYTE* src = m_frameBuffer;
    for (int row = 0; row < m_height; row++) {
        int srcRow = m_height - 1 - row;  // flip bottom-up → top-down
        const BYTE* srcRowPtr = src + srcRow * stride;
        for (int col = 0; col < m_width; col++) {
            const BYTE* pixel = srcRowPtr + col * 3;
            RgbPixel& dst = outFrame(row, col);
            dst.red   = pixel[2];   // byte 2 of BGR = R
            dst.green = pixel[1];   // byte 1 of BGR = G
            dst.blue  = pixel[0];   // byte 0 of BGR = B
        }
    }

    if (frameSequence) *frameSequence = m_frameSeq;

    LeaveCriticalSection(&m_frameCs);
    return true;
}

// ============================================================================
// Gain controls (face_gain_tune.h)
// ============================================================================

// The procamp interface lives on the capture filter. QI per call — the tune
// touches it a handful of times per graph init, so caching adds state for
// nothing.
bool WebcamCaptureDS::GetGainRange(long* pMin, long* pMax, long* pStep) {
    *pMin = *pMax = *pStep = 0;
    if (!m_pCapture) return false;
    ComPtr<IAMVideoProcAmp> procAmp;
    if (FAILED(m_pCapture->QueryInterface(IID_PPV_ARGS(&procAmp))))
        return false;
    long def = 0, caps = 0;
    return SUCCEEDED(procAmp->GetRange(VideoProcAmp_Gain,
                                       pMin, pMax, pStep, &def, &caps));
}

bool WebcamCaptureDS::GetGain(long* pValue, bool* pManual) {
    *pValue = 0;
    if (pManual) *pManual = false;
    if (!m_pCapture) return false;
    ComPtr<IAMVideoProcAmp> procAmp;
    if (FAILED(m_pCapture->QueryInterface(IID_PPV_ARGS(&procAmp))))
        return false;
    long flags = 0;
    const bool ok = SUCCEEDED(procAmp->Get(VideoProcAmp_Gain, pValue, &flags));
    if (ok && pManual) *pManual = (flags & VideoProcAmp_Flags_Manual) != 0;
    return ok;
}

bool WebcamCaptureDS::SetGain(long value, bool manual) {
    if (!m_pCapture) return false;
    ComPtr<IAMVideoProcAmp> procAmp;
    if (FAILED(m_pCapture->QueryInterface(IID_PPV_ARGS(&procAmp))))
        return false;
    return SUCCEEDED(procAmp->Set(VideoProcAmp_Gain, value,
                                  manual ? VideoProcAmp_Flags_Manual
                                         : VideoProcAmp_Flags_Auto));
}

// Exposure time lives on IAMCameraControl (a separate interface from the
// procamp gain above). Same QI-per-call policy.
bool WebcamCaptureDS::GetExposureRange(long* pMin, long* pMax, long* pStep) {
    *pMin = *pMax = *pStep = 0;
    if (!m_pCapture) return false;
    ComPtr<IAMCameraControl> camCtrl;
    if (FAILED(m_pCapture->QueryInterface(IID_PPV_ARGS(&camCtrl))))
        return false;
    long def = 0, caps = 0;
    return SUCCEEDED(camCtrl->GetRange(CameraControl_Exposure,
                                       pMin, pMax, pStep, &def, &caps));
}

bool WebcamCaptureDS::GetExposure(long* pValue, bool* pManual) {
    *pValue = 0;
    if (pManual) *pManual = false;
    if (!m_pCapture) return false;
    ComPtr<IAMCameraControl> camCtrl;
    if (FAILED(m_pCapture->QueryInterface(IID_PPV_ARGS(&camCtrl))))
        return false;
    long flags = 0;
    const bool ok = SUCCEEDED(camCtrl->Get(CameraControl_Exposure, pValue, &flags));
    if (ok && pManual) *pManual = (flags & CameraControl_Flags_Manual) != 0;
    return ok;
}

bool WebcamCaptureDS::SetExposure(long value, bool manual) {
    if (!m_pCapture) return false;
    ComPtr<IAMCameraControl> camCtrl;
    if (FAILED(m_pCapture->QueryInterface(IID_PPV_ARGS(&camCtrl))))
        return false;
    return SUCCEEDED(camCtrl->Set(CameraControl_Exposure, value,
                                  manual ? CameraControl_Flags_Manual
                                         : CameraControl_Flags_Auto));
}

namespace {
long ProcAmpProperty(AutoLightControl control) {
    if (control == AutoLightControl::Gain) return VideoProcAmp_Gain;
    return control == AutoLightControl::Backlight ?
        VideoProcAmp_BacklightCompensation : VideoProcAmp_Brightness;
}
}

bool WebcamCaptureDS::ReadAutoLight(AutoLightControl control, ControlRange& range, long& value) {
    if (!m_pCapture || (control != AutoLightControl::Brightness &&
        control != AutoLightControl::Backlight && control != AutoLightControl::Gain)) return false;
    ComPtr<IAMVideoProcAmp> proc;
    long def{}, caps{}, mode{};
    const auto id = ProcAmpProperty(control);
    return SUCCEEDED(m_pCapture.As(&proc)) &&
        SUCCEEDED(proc->GetRange(id,&range.low,&range.high,&range.step,&def,&caps)) &&
        (caps & VideoProcAmp_Flags_Manual) &&
        SUCCEEDED(proc->Get(id,&value,&mode)) && mode == VideoProcAmp_Flags_Manual &&
        range.Contains(value);
}

bool WebcamCaptureDS::ChangeAutoLight(const AutoLightSetting& s, bool enable) {
    if (!enable) return m_borrowedLight.Enabled() && RestoreAutoLight();
    if (m_borrowedLight.Enabled()) return false;
    ComPtr<IAMVideoProcAmp> proc;
    if (!m_pCapture || FAILED(m_pCapture.As(&proc))) return false;
    auto apply = [&](AutoLightControl c, ControlRange expected, long base, long target) {
        ControlRange range;
        long value{}, exposure{};
        bool manual{};
        return GetExposure(&exposure,&manual) && int(manual) == s.manual &&
            ReadAutoLight(c,range,value) && range == expected && value == base &&
            range.Contains(target) && target > base &&
            SUCCEEDED(proc->Set(ProcAmpProperty(c),target,VideoProcAmp_Flags_Manual));
    };
    const bool pair = s.control == AutoLightControl::Combined;
    const auto first = pair ? AutoLightControl::Backlight : s.control;
    if (!apply(first,s.range,s.baseline,s.target)) return false;
    m_borrowedLight = s;
    m_borrowedLight.control = first;
    if (pair) {
        if (!apply(AutoLightControl::Brightness,s.secondRange,s.secondBaseline,s.secondTarget)) {
            RestoreAutoLight();
            return false;
        }
        m_borrowedLight.control = s.control;
    }
    long exposure{};
    bool manual{};
    if (GetExposure(&exposure,&manual) && int(manual) == s.manual && CheckLight(s,true)) return true;
    RestoreAutoLight();
    return false;
}

bool WebcamCaptureDS::CheckLight(const AutoLightSetting& s, bool enabled) {
    auto check = [&](AutoLightControl c, ControlRange r, long expected) {
        ControlRange range;
        long v{};
        return ReadAutoLight(c,range,v) && r == range && v == expected;
    };
    const bool pair = s.control == AutoLightControl::Combined;
    return check(pair ? AutoLightControl::Backlight : s.control,s.range,enabled ? s.target : s.baseline) &&
        (!pair || check(AutoLightControl::Brightness,s.secondRange,enabled ? s.secondTarget : s.secondBaseline));
}

bool WebcamCaptureDS::RestoreAutoLight() {
    if (!m_borrowedLight.Enabled()) return true;
    const auto s = m_borrowedLight;
    ComPtr<IAMVideoProcAmp> proc;
    if (!m_pCapture || FAILED(m_pCapture.As(&proc))) return false;
    auto restore = [&](AutoLightControl c, ControlRange expected, long base, long target) {
        ControlRange range;
        long value{};
        if (!ReadAutoLight(c,range,value) || range != expected) return false;
        // Leave changes made by another camera application alone.
        return value != target || (SUCCEEDED(proc->Set(ProcAmpProperty(c),base,VideoProcAmp_Flags_Manual)) &&
            ReadAutoLight(c,range,value) && value == base);
    };
    const bool pair = s.control == AutoLightControl::Combined;
    const bool second = !pair || restore(AutoLightControl::Brightness,s.secondRange,s.secondBaseline,s.secondTarget);
    if (!restore(pair ? AutoLightControl::Backlight : s.control,s.range,s.baseline,s.target) || !second)
        return false;
    m_borrowedLight = {};
    return true;
}

void WebcamCaptureDS::Shutdown() {
    if (!RestoreAutoLight()) FACELOGIN_ERROR(L"Failed to restore camera light control");
    m_borrowedLight = {};
    // Stop streaming first so BufferCB stops firing
    if (m_pControl) {
        m_pControl->Stop();
    }
    m_pControl.Reset();

    // Break the callback reference before releasing the graph. Relying on the
    // filter's final destruction to detach it retained callback/filter state on
    // some camera drivers across repeated auth cycles.
    if (m_pGrabber) {
        m_pGrabber->SetCallback(nullptr, 1);
    }
    ResetGraphResources();

    ShutdownCOM();

    EnterCriticalSection(&m_frameCs);
    delete[] m_frameBuffer;
    m_frameBuffer = nullptr;
    m_frameSize = 0;
    m_frameReady = false;
    m_initialized = false;
    LeaveCriticalSection(&m_frameCs);
}

} // namespace facelogin
