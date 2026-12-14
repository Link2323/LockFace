// Desktop-only experiment for the 2BDF:02B1. No image or raw extension
// payload leaves memory. Vendor properties are strictly read-only.
#include "webcam_capture_dshow.h"
#include "face_gain_tune.h"
#include "camera_motion.h"
#include <ks.h>
#include <ksmedia.h>
#include <ksproxy.h>
#include <vidcap.h>
#include <array>
#include <vector>

namespace facelogin {
using Microsoft::WRL::ComPtr;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;

class CameraControlProbe {
    WebcamCaptureDS& camera;
    OnnxDetector& detector;
    ComPtr<IAMVideoProcAmp> proc;
    ComPtr<IAMCameraControl> control;
    ComPtr<IKsControl> ks;
    DWORD node = MAXDWORD;
    unsigned long long sequence = 0;
    struct Value { long value{}, mode{}; };
    Value brightness, backlight, gain, exposure;
    std::array<std::vector<BYTE>,17> reference;

    void Extensions(bool first) {
        if (!ks || node == MAXDWORD) return;
        KSP_NODE request{};
        request.NodeId = node;
        request.Property.Set = {0xa29e7641,0xde04,0x47e3,{0x8b,0x2b,0xf4,0x34,0x1a,0xff,0x88,0x88}};
        request.Property.Flags = KSPROPERTY_TYPE_GET | KSPROPERTY_TYPE_TOPOLOGY;
        for (ULONG i=0; i<reference.size(); ++i) {
            request.Property.Id = i+1;
            std::array<BYTE,4096> bytes{};
            ULONG size = 0;
            auto hr = ks->KsProperty(&request.Property,sizeof(request),bytes.data(),
                                     static_cast<ULONG>(bytes.size()),&size);
            if (FAILED(hr) || !size || size > bytes.size()) {
                std::printf(" %lu:err%08lX",i+1,static_cast<ULONG>(hr));
                continue;
            }
            if (first) {
                reference[i].assign(bytes.begin(),bytes.begin()+size);
                std::printf(" %lu:%lu",i+1,size);
            } else if (size != reference[i].size() ||
                       !std::equal(reference[i].begin(),reference[i].end(),bytes.begin())) {
                std::printf(" %lu:changed",i+1);
            }
        }
    }

    void Snapshot(const char* tag, bool first = false) {
        std::printf("snapshot %s",tag);
        for (long i=0; i<17; ++i) {
            Value v;
            HRESULT hr = i<10 ? proc->Get(i,&v.value,&v.mode)
                              : control->Get(i-10,&v.value,&v.mode);
            if (SUCCEEDED(hr)) std::printf(" %c%ld=%ld/%ld",i<10?'P':'C',i%10,v.value,v.mode);
        }
        std::printf(" XU");
        Extensions(first);
        std::puts("");
        std::fflush(stdout);
    }

    static double Median(std::vector<double>& v) {
        if (v.empty()) return -1;
        std::sort(v.begin(),v.end());
        return v[v.size()/2];
    }

    bool Sample(const char* name,int hold=1550) {
        auto start = Clock::now(), last = start;
        int frames=0, tail=0;
        std::vector<double> center,face,contrast,white,black;
        while (Clock::now()-start < std::chrono::milliseconds(hold)) {
            FrameImage f;
            if (!camera.GrabFrame(f,&sequence,sequence)) {
                if (Clock::now()-last > (frames ? 200ms : 1500ms)) return false;
                std::this_thread::sleep_for(3ms);
                continue;
            }
            last=Clock::now();
            ++frames;
            if (last-start < std::chrono::milliseconds(hold-600)) continue;
            ++tail;
            center.push_back(FaceBoxLuma(f,f.nc()*.25f,f.nr()*.25f,f.nc()*.75f,f.nr()*.75f));
            auto d = detector.DetectLargestFace(f);
            if (!d) continue;
            double sum=0, sum2=0;
            int n=0, hi=0, lo=0;
            for (long y=std::max(0L,long(d->y1)); y<std::min<long>(f.nr(),long(d->y2)); y+=2)
                for (long x=std::max(0L,long(d->x1)); x<std::min<long>(f.nc(),long(d->x2)); x+=2) {
                    auto p=f(y,x);
                    double v=.299*p.red+.587*p.green+.114*p.blue;
                    sum+=v; sum2+=v*v; hi+=v>=245; lo+=v<=10; ++n;
                }
            if (!n) continue;
            face.push_back(sum/n);
            contrast.push_back(std::sqrt(std::max(0.,sum2/n-(sum/n)*(sum/n))));
            white.push_back(100.*hi/n);
            black.push_back(100.*lo/n);
        }
        long e,g,b,l;
        bool manual;
        long flags;
        if (!camera.GetExposure(&e,&manual) || !camera.GetGain(&g) ||
            FAILED(proc->Get(0,&b,&flags)) || FAILED(proc->Get(8,&l,&flags))) return false;
        std::printf("%s %ld %d %ld %ld %ld %.1f %.1f %.1f %.1f %.1f %zu/%d %.1f\n",
            name,e,manual,g,b,l,Median(center),Median(face),Median(contrast),
            Median(black),Median(white),face.size(),tail,frames*1000./hold);
        std::fflush(stdout);
        return tail>=3;
    }

    bool Motion() {
        for (long value : {-4,-3,-2}) {
            if (!camera.SetExposure(value) || !Sample("settling",650)) return false;
            auto start=Clock::now();
            CameraMotion m;
            int x=0,y=0,w=0,h=0,total=0;
            float low=2,high=-2;
            std::vector<double> levels;
            while (Clock::now()-start<3s) {
                FrameImage f;
                if (!camera.GrabFrame(f,&sequence,sequence)) {
                    std::this_thread::sleep_for(2ms);
                    continue;
                }
                ++total;
                auto d=detector.DetectLargestFace(f);
                if (!d) continue;
                if (!m.frames) {
                    w=int((d->x2-d->x1)*.8f);
                    h=int((d->y2-d->y1)*.8f);
                    x=int((d->x1+d->x2-w)/2);
                    y=int((d->y1+d->y2-h)/2);
                }
                m.Add(f,x,y,w,h);
                float nose=(d->kps[4]-d->x1)/std::max(1.f,d->x2-d->x1);
                low=std::min(low,nose);
                high=std::max(high,nose);
                levels.push_back(FaceBoxLuma(f,*d));
            }
            std::printf("motion E=%ld face=%.1f total=%d detected=%zu changed=%d quality=%.3f movement=%.3f\n",
                value,Median(levels),total,levels.size(),m.updates,m.Quality(),high-low);
        }
        return true;
    }

    bool Combined() {
        if (!camera.SetExposure(exposure.value,false)) return false;
        for (auto [b,l] : {std::pair{128,0},{128,8},{160,8},{192,8},{224,8},{255,8},
                            {192,8},{128,8},{128,0},{255,0},{128,0}}) {
            if (FAILED(proc->Set(0,b,VideoProcAmp_Flags_Manual)) ||
                FAILED(proc->Set(8,l,VideoProcAmp_Flags_Manual)) ||
                !Sample("combined",2600)) return false;
        }
        return true;
    }

    bool Scan() {
        const auto automatic = [&] { return camera.SetExposure(exposure.value,false); };
        if (!automatic() || !Sample("auto",2800)) return false;
        Snapshot("auto",true);
        if (!camera.SetExposure(-4) || !camera.SetGain(255) || !Sample("manual")) return false;
        Snapshot("manual");
        for (long v : {64,128,192,255})
            if (!camera.SetGain(v) || !Sample("gain")) return false;
        for (long e : {-5,-4,-3,-2,-3,-4})
            if (!camera.SetExposure(e) || !Sample("exposure")) return false;
        Snapshot("manual_return");
        if (!automatic() || !Sample("auto_return",2300)) return false;
        Snapshot("auto_return");
        for (bool ae : {true,false}) {
            if (!ae && (!camera.SetExposure(-4) || !camera.SetGain(255))) return false;
            for (long v : {0,1,2,3,4,5,6,7,8,0})
                if (FAILED(proc->Set(8,v,VideoProcAmp_Flags_Manual)) || !Sample("backlight")) return false;
            for (long v : {128,64,1,128,160,192,224,255,128})
                if (FAILED(proc->Set(0,v,VideoProcAmp_Flags_Manual)) || !Sample("brightness")) return false;
        }
        return true;
    }

    bool Restore() {
        bool ok = SUCCEEDED(proc->Set(0,brightness.value,brightness.mode));
        ok = SUCCEEDED(proc->Set(8,backlight.value,backlight.mode)) && ok;
        ok = SUCCEEDED(proc->Set(9,gain.value,gain.mode)) && ok;
        ok = SUCCEEDED(control->Set(4,exposure.value,exposure.mode)) && ok;
        std::this_thread::sleep_for(400ms);
        for (auto [id,saved] : {std::pair{0,brightness},{8,backlight},{9,gain},{14,exposure}}) {
            Value v;
            HRESULT hr=id==14 ? control->Get(4,&v.value,&v.mode) : proc->Get(id,&v.value,&v.mode);
            if (FAILED(hr) || v.mode != saved.mode || (saved.mode==2 && v.value!=saved.value)) ok=false;
        }
        std::printf("restore=%s\n",ok?"verified":"FAILED");
        return ok;
    }
public:
    CameraControlProbe(WebcamCaptureDS& c, OnnxDetector& d):camera(c),detector(d){}
    bool Run(bool combined, bool motion) {
        auto& filter = camera.m_pCapture;
        if (FAILED(filter.As(&proc)) || FAILED(filter.As(&control)) ||
            FAILED(proc->Get(0,&brightness.value,&brightness.mode)) ||
            FAILED(proc->Get(8,&backlight.value,&backlight.mode)) ||
            FAILED(proc->Get(9,&gain.value,&gain.mode)) ||
            FAILED(control->Get(4,&exposure.value,&exposure.mode))) return false;
        ComPtr<IKsTopologyInfo> topo;
        if (SUCCEEDED(filter.As(&topo)) && SUCCEEDED(filter.As(&ks))) {
            DWORD count=0;
            topo->get_NumNodes(&count);
            for (DWORD i=0; i<count; ++i) {
                GUID id{};
                if (SUCCEEDED(topo->get_NodeType(i,&id)) && id==KSNODETYPE_DEV_SPECIFIC) {
                    node=i;
                    break;
                }
            }
        }
        std::printf("mode %ls node=%lu\n",camera.CaptureMode().c_str(),node);
        std::puts("stage E manual G brightness BLC center face sd black% white% detections fps");
        bool measured=motion ? Motion() : combined ? Combined() : Scan();
        return Restore() && measured;
    }
};
} // namespace facelogin

int wmain(int argc,wchar_t** argv) {
    using namespace facelogin;
    const bool combined = argc==4 && std::wstring(argv[3])==L"--combined";
    const bool motion = argc==4 && std::wstring(argv[3])==L"--motion";
    if ((!combined && !motion && argc!=3) || !WebcamCaptureDS::InitializeCOM()) return 2;
    struct Guard { ~Guard(){ WebcamCaptureDS::ShutdownCOM(); } } guard;
    int w=std::wstring(argv[1])==L"640"?640:std::wstring(argv[1])==L"1280"?1280:0;
    std::wstring path;
    for (const auto& device : WebcamCaptureDS::ListCameras()) {
        if (device.friendlyName!=L"4K USB Camera" ||
            device.devicePath.find(L"vid_2bdf&pid_02b1")==std::wstring::npos) continue;
        if (!path.empty()) return 2;
        path=device.devicePath;
    }
    OnnxDetector detector;
    WebcamCaptureDS camera;
    if (!w || path.empty() || !detector.Initialize(argv[2]) ||
        !camera.Initialize(w,w==640?480:720,path)) return 2;
    return CameraControlProbe(camera,detector).Run(combined,motion)?0:1;
}
