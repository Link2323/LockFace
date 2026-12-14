#pragma once
#include "../vision/camera_motion.h"
#include "../vision/face_gain_tune.h"
#include "../vision/webcam_capture_dshow.h"
#include <atomic>

namespace facelogin {

// One capture graph. The frame thread owns all probes and restores controls
// before publishing completion. Only the UI commits a finished session.
class CameraCalibration {
public:
    using Clock = std::chrono::steady_clock;
    // The production adapter and deterministic sensor tests share the same
    // range, mode, restore and timing paths.
    template<class Camera>
    CameraCalibration(Camera& camera, Clock::time_point deadline,
                      std::function<Clock::time_point()> now = Clock::now)
        : connected_([&camera] { return camera.IsInitialized(); }),
          sourceAge_([&camera] { return camera.SourceAgeMs(); }),
          readLight_([&camera](AutoLightControl c, ControlRange& r, long& v) {
              return camera.ReadAutoLight(c,r,v);
          }),
          changeLight_([&camera](const AutoLightSetting& s, bool enable) {
              const auto started = Clock::now();
              const bool ok = camera.ChangeAutoLight(s,enable);
              FACELOGIN_INFO(L"Calibration control=%s enable=%d manual=%d target=%ld writeMs=%lld ok=%d",
                  LightName(s.control),enable,s.manual,enable ? s.target : s.baseline,Elapsed(started),ok);
              return ok;
          }),
          exposure_(camera,true), gain_(camera,false), now_(std::move(now)), deadline_(deadline) {}
    void Feed(const FrameImage& frame, const OnnxDetector::Detection* det);
    void Abort();
    bool CheckSource();
    bool stalled{};
    std::atomic<int> stage{-1}, lightProgress{};
    std::atomic<bool> skip{}, done{};
    bool success{};
    CameraProfile profile;
private:
    static long long Elapsed(Clock::time_point start) {
        return std::chrono::duration_cast<std::chrono::milliseconds>(Clock::now()-start).count();
    }
    static const wchar_t* LightName(AutoLightControl control);
    bool Start();
    bool Advance();
    void Enter(int next, int direction = 0);
    void Finish(bool ok);
    struct Control {
        std::function<bool(long*,long*,long*)> range;
        std::function<bool(long*,bool*)> get;
        std::function<bool(long,bool)> set;
        template<class Camera>
        Control(Camera& c, bool exposure) {
            range = [&c,exposure](long* a,long* b,long* s) {
                return exposure ? c.GetExposureRange(a,b,s) : c.GetGainRange(a,b,s);
            };
            get = [&c,exposure](long* v,bool* manual) {
                return exposure ? c.GetExposure(v,manual) : c.GetGain(v,manual);
            };
            set = [&c,exposure](long v,bool manual) {
                const auto started = Clock::now();
                const bool ok = exposure ? c.SetExposure(v,manual) : c.SetGain(v,manual);
                FACELOGIN_INFO(L"Calibration control=%s manual=%d target=%ld writeMs=%lld ok=%d",
                    exposure ? L"exposure" : L"gain",manual,v,Elapsed(started),ok);
                return ok;
            };
        }
    };
    std::function<bool()> connected_;
    std::function<long long()> sourceAge_;
    std::function<bool(AutoLightControl,ControlRange&,long&)> readLight_;
    std::function<bool(const AutoLightSetting&,bool)> changeLight_;
    AutoLightSetting trial_;
    bool lightOn_{};
    int nextLight_{};
    bool TryLight(bool manual, int baseline);
    void MeasureLight(int luma);
    Control exposure_, gain_;
    std::function<Clock::time_point()> now_;
    Clock::time_point deadline_, begun_{now_()}, start_{}, last_{}, lastFace_{};
    long originalE_{}, originalG_{}, fixedE_{}, fixedG_{}, alternateE_{}, alternateG_{};
    bool manualE_{}, manualG_{}, haveGain_{}, touched_{}, autoSet_{};
    int frames_{}, direction_{}, before_{}, left_{}, top_{}, width_{}, height_{};
    float minNose_{}, maxNose_{};
    GainTuneConfig cfg_;
    std::optional<detail::FaceSettleGate> gate_;
    CameraMotion motion_;
};
} // namespace facelogin
