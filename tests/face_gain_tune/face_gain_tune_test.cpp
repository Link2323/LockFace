#include "face_gain_tune.h"
#include "../../src/console/preview_light.h"
#include "../../src/console/preview_light_retest.h"
#include "../../src/console/camera_calibration.h"

#include <vector>
#include <fstream>
#include <sstream>

using namespace facelogin;

namespace {
int failures = 0;
void Check(bool ok, const char* label) {
    if (!ok) { std::fprintf(stderr, "FAIL: %s\n", label); ++failures; }
}

struct Sensor {
    long exposure = -4;
    long gain = 50;
    std::vector<long> gainWrites;
    SensorKnobs Knobs() {
        return {
            [](long& lo, long& hi, long& step) { lo = -7; hi = -1; step = 1; return true; },
            [this](long& v) { v = exposure; return true; },
            [this](long v) { exposure = v; return true; },
            [](long& lo, long& hi, long& step) { lo = 0; hi = 63; step = 1; return true; },
            [this](long& v) { v = gain; return true; },
            [this](long v) { gain = v; gainWrites.push_back(v); return true; },
            [](bool& manual) { manual = true; return true; }
        };
    }
    float Luma() const { return 27.0f + static_cast<float>(gain - 50) * 2.5f; }
};

struct StateFile {
    std::wstring path;
    StateFile() {
        wchar_t dir[MAX_PATH]{}, file[MAX_PATH]{};
        if (GetTempPathW(MAX_PATH, dir) && GetTempFileNameW(dir, L"flt", 0, file)) path = file;
        Check(!path.empty(), "create temporary state file");
    }
    ~StateFile() { if (!path.empty()) DeleteFileW(path.c_str()); }
};

GainTuneConfig Config(const StateFile& file) {
    GainTuneConfig cfg;
    cfg.persistPath = file.path;
    cfg.settleMs = 0; // deterministic measurements; production keeps its 900 ms floor
    return cfg;
}
const auto noCancel = [] { return false; };

struct CalibrationSensor {
    bool connected = true, manual = true, gainManual = false;
    long exposure = -4, gain = 128;
    int writes = 0;
    bool IsInitialized() { return connected; }
    long long age = 0;
    long long SourceAgeMs() const { return age; }
    bool lights = true, independentGain = false;
    AutoLightControl boosted{};
    bool ReadAutoLight(AutoLightControl c,ControlRange& range,long& value) {
        if (c == AutoLightControl::Gain) {
            if (!independentGain) return false;
            range = {0,255,1};
            value = gain;
            return true;
        }
        if (!lights) return false;
        range = {0,8,1};
        value = boosted == c || boosted == AutoLightControl::Combined ? 8 : 0;
        return true;
    }
    bool ChangeAutoLight(const AutoLightSetting& s,bool enable) {
        if (s.control == AutoLightControl::Gain) gain = enable ? s.target : s.baseline;
        boosted = enable ? s.control : AutoLightControl::None;
        return true;
    }
    bool GetExposureRange(long* a,long* b,long* step) { *a=-11; *b=-2; *step=1; return true; }
    bool GetGainRange(long* a,long* b,long* step) { *a=0; *b=255; *step=1; return true; }
    bool GetExposure(long* v,bool* mode) { *v=exposure; if (mode) *mode=manual; return true; }
    bool GetGain(long* v,bool* mode) { *v=gain; if (mode) *mode=gainManual; return true; }
    bool SetExposure(long v,bool mode) { ++writes; exposure=v; manual=mode; return true; }
    bool SetGain(long v,bool mode) { ++writes; gain=v; gainManual=mode; return true; }
};

void TestCalibrationSourceTimeout() {
    using namespace std::chrono_literals;
    CalibrationSensor camera;
    auto now = CameraCalibration::Clock::now();
    CameraCalibration run(camera,now+10s,[&] { return now; });
    camera.age = -1;
    now += 4999ms;
    Check(run.CheckSource(),"startup grace while waiting for first callback");
    now += 1ms;
    Check(!run.CheckSource() && run.done && run.stalled && !run.success && !camera.writes,
          "startup timeout does not write controls");

    CameraCalibration active(camera,now+10s,[&] { return now; });
    camera.age = 0;
    FrameImage frame(100,100);
    active.Feed(frame,nullptr);
    camera.age = 999;
    Check(active.CheckSource(),"short source pause while adjusting");
    camera.age = 1000;
    Check(!active.CheckSource() && active.stalled && !active.success && camera.manual,
          "true stall restores original mode without waiting for another frame");
}

void TestCalibrationDrift() {
    using namespace std::chrono_literals;
    CalibrationSensor camera;
    auto now = CameraCalibration::Clock::now();
    CameraCalibration run(camera,now+10s,[&] { return now; });
    FrameImage frame(100,100);
    OnnxDetector::Detection face{10,10,89,89};
    for (int n=0; n<205 && !run.done; ++n) {
        now += 50ms;
        const unsigned char y = camera.boosted == AutoLightControl::Backlight ? 75 :
            run.lightProgress == 2 ? 45 : 51;
        for (size_t j=0; j<frame.size(); ++j) frame[j]=RgbPixel(y,y,y);
        run.Feed(frame,&face);
    }
    const auto logs = Logger::Instance().GetRecentLogs();
    Check(run.done && !run.stalled && !run.success && camera.manual &&
          std::ranges::any_of(logs,[](const auto& line) {
              return line.find(L"baseline drift control=backlight before=51 returned=45") != std::wstring::npos;
          }),"baseline drift is reported separately from source failure");
}

void TestLightAbort() {
    using namespace std::chrono_literals;
    CalibrationSensor sensor;
    auto now = CameraCalibration::Clock::now();
    CameraCalibration run(sensor,now+10s,[&] { return now; });
    FrameImage frame(100,100);
    for (size_t i=0; i<frame.size(); ++i) frame[i]=RgbPixel(35,35,35);
    OnnxDetector::Detection face{10,10,89,89};
    for (int i=0; i<25; ++i) {
        now += 50ms;
        run.Feed(frame,&face);
    }
    Check(sensor.boosted==AutoLightControl::Backlight,"backlight probe active before cancellation");
    run.Abort();
    Check(!run.success && sensor.boosted==AutoLightControl::None && sensor.manual,
          "cancel restores temporary light and shutter mode");
}

void TestAutoLight() {
    using namespace std::chrono_literals;
    for (auto working : {AutoLightControl::Backlight,AutoLightControl::Brightness}) {
        CalibrationSensor sensor;
        auto now = CameraCalibration::Clock::now();
        CameraCalibration run(sensor,now+10s,[&] { return now; });
        FrameImage frame(100,100);
        OnnxDetector::Detection face{10,10,89,89};
        for (int n=0; n<205 && !run.done; ++n) {
            now += 50ms;
            unsigned char y = sensor.boosted == working ? 78 : 32;
            for (size_t j=0; j<frame.size(); ++j) frame[j]=RgbPixel(y,y,y);
            run.Feed(frame,&face);
        }
        const int index = working == AutoLightControl::Backlight ? 0 : 1;
        Check(run.success && run.profile.lights[index].control == working && run.profile.PreferAuto() &&
              sensor.boosted == AutoLightControl::None && sensor.manual,
              "AE boost requires return evidence and restores the camera");
        StateFile file;
        CameraProfile read;
        Check(SaveProfile(file.path,run.profile) && LoadProfile(file.path,read) &&
              read.lights[index].Verified(),"verified auto control survives mode profile round trip");
        DeleteFileW((file.path+L".profile").c_str());
        Sensor manual;
        auto knobs = manual.Knobs();
        knobs.exposureIsManual = [](bool& m){ m=false; return true; };
        int changes = 0;
        ApplyProfile(knobs,read,[&](const AutoLightSetting& s,bool enable) {
            ++changes;
            return sensor.ChangeAutoLight(s,enable);
        });
        auto cfg = Config(file);
        ConfigureTune(knobs,cfg);
        auto measure = [](float& y){ y=78; return true; };
        TuneFaceExposure(78,knobs,measure,noCancel,cfg);
        Check(changes==0,"in-band AE needs no boost");
        TuneFaceExposure(32,knobs,measure,noCancel,cfg);
        Check(changes==1 && sensor.boosted==working && manual.gainWrites.empty(),
              "dim AE uses calibrated image control only");
        TuneFaceExposure(140,knobs,measure,noCancel,cfg);
        Check(changes==2 && sensor.boosted==AutoLightControl::None,"undo boost before overexposure correction");
    }
}

void TestIndependentAutoGain() {
    using namespace std::chrono_literals;
    CalibrationSensor sensor;
    sensor.lights = false;
    sensor.independentGain = true;
    sensor.gainManual = true;
    auto now = CameraCalibration::Clock::now();
    CameraCalibration run(sensor,now+10s,[&] { return now; });
    FrameImage frame(100,100);
    OnnxDetector::Detection face{10,10,89,89};
    for (int n=0; n<205 && !run.done; ++n) {
        now += 50ms;
        const unsigned char y = sensor.gain > 128 ? 70 : 35;
        for (size_t j=0; j<frame.size(); ++j) frame[j]=RgbPixel(y,y,y);
        // Switching away from AE hides the face for this camera.
        run.Feed(frame,run.stage > 0 ? nullptr : &face);
    }
    StateFile file;
    const auto& p = run.profile;
    Check(run.success && p.BestLight(false,35,false,0)==2 &&
          p.lights[0].result==Response::Unsupported && p.gain==Response::Unknown &&
          p.BestLight(true,35,false,0)<0 && sensor.gain==128 && sensor.manual &&
          SaveProfile(file.path,p),"AE gain evidence survives loss of face during manual test");
    DeleteFileW((file.path+L".profile").c_str());
}

void TestPreviewLightWindow() {
    for (int scenario=0; scenario<7; ++scenario) {
        CameraProfile p;
        p.lights[0] = {AutoLightControl::Backlight,{0,8,1},0,8,39,70,40};
        p.lights[0].result = Response::Effective;
        Sensor sensor;
        auto knobs = sensor.Knobs();
        knobs.exposureIsManual = [](bool& m) { m=false; return true; };
        bool on = false;
        int observations = 0;
        ApplyProfile(knobs,p,[&](const AutoLightSetting&,bool enable) { on=enable; return true; });
        knobs.responseObserved = [&](MeasuredControl,bool) { ++observations; };
        GainTuneConfig cfg;
        ConfigureTune(knobs,cfg);
        cfg.previewLight = scenario != 1;
        int count = 0;
        auto measure = [&](float& value) {
            ++count;
            value = count%2 ? 57.f : 64.f;
            if (scenario == 2) value = 130;
            if (scenario == 3 && count == 39) return false;
            if (scenario == 4 && count == 39) value = 27;
            if (scenario == 5) value = count%2 ? 24.f : 26.f;
            return true;
        };
        TuneFaceExposure(24,knobs,measure,[&] { return scenario==6 && count==39; },cfg);
        Check(on == (scenario==0) && !observations && sensor.gainWrites.empty(),
              "preview retains sustained useful light only, without learning unstable evidence");
    }
}

void TestPreviewShadows() {
    PreviewShadows shadows;
    FrameImage original(1,2);
    original[0] = {23,23,23};
    original[1] = {200,225,255};
    FrameImage display = original;
    shadows.Observe(23);
    shadows.Apply(display);
    Check(display[0].red >= 65 && display[0].red <= 76 && original[0].red == 23,
          "preview lifts shadows only on the display copy");
    Check(display[1].red == 200 && display[1].green == 225 && display[1].blue == 255,
          "preview preserves highlights");
    FrameImage ramp(1,256);
    for (int i=0; i<256; ++i) {
        const auto v = static_cast<uint8_t>(i);
        ramp[i] = {v,v,v};
    }
    shadows.Apply(ramp);
    Check(ramp[0].red == 0 && ramp[4].red <= 12 && ramp[8].red <= 24,
          "dark-face preview keeps near-black camera noise dark");
    for (int i=1; i<256; ++i)
        Check(ramp[i].red >= ramp[i-1].red && ramp[i].red >= i,
              "preview shadow curve preserves tone order and never darkens");
    for (int i=0; i<20; ++i) shadows.Observe(85);
    Check(!shadows.Active(),"shadow correction fades out on well-lit faces");
}

CameraProfile DisabledPreviewLight() {
    CameraProfile profile;
    profile.lights[0] = {AutoLightControl::Backlight,{0,8,1},0,8,37,65,38};
    profile.lights[0].result = Response::Effective;
    profile.deviations[2] = 3;
    return profile;
}

void TestPreviewRetest() {
    auto profile = DisabledPreviewLight();
    Check(!profile.HasLight(false) && profile.NeedsReview(),"disabled backlight is not used normally");
    profile.authKey.fill(L'a');
    Check(!SeparatePreviewRecord(profile,std::wstring(64,L'a')) &&
          SeparatePreviewRecord(profile,std::wstring(64,L'b')), "never retest a shared auth record");
    PreviewLightRetest guarded;
    const auto now = std::chrono::steady_clock::now();
    Check(!guarded.Feed(profile,true,23,now,{},{},{}) &&
          !guarded.Feed(profile,false,70,now,{},{},{}) &&
          !guarded.Feed(profile,false,12,now,{},{},{}),
          "skip mismatched mode, adequate light and unreliable dark baseline");
    Check(guarded.Feed(profile,false,23,now,{},{},{}) &&
          guarded.Feed(profile,false,23,now+std::chrono::seconds(4),{},{},{}) &&
          guarded.Finished() && profile.NeedsReview(),"timed out baseline remains disabled");
    auto run = [](int peak,int returned,bool saveOk,bool interrupt,bool readOk,bool expectRecovery) {
        auto p = DisabledPreviewLight();
        p.deviations[1] = 2;
        PreviewLightRetest retest;
        bool on = false;
        int writes = 0, saves = 0;
        for (int i=0; i<80; ++i) {
            if (interrupt && i == 6) retest.Interrupt();
            retest.Feed(p,false,static_cast<float>(on ? peak : writes ? returned : 23),
                std::chrono::steady_clock::time_point{} + std::chrono::milliseconds(i*100),
                [&](const AutoLightSetting&,bool enabled) { return enabled == on && (!enabled || readOk); },
                [&](const AutoLightSetting&,bool enabled) { ++writes; on = enabled; return true; },
                [&](const CameraProfile& candidate) {
                    ++saves;
                    Check(candidate.deviations[1]==2 && candidate.HasLight(false),"only retested slot changes");
                    return saveOk;
                });
        }
        Check(writes==2 && !on && retest.Finished(),"one round trip and no repeated attempts");
        Check(p.HasLight(false)==expectRecovery && p.NeedsReview()!=expectRecovery,
              "only verified and persisted preview light recovers");
        Check(saves==int(expectRecovery || !saveOk),"no write for inconclusive evidence");
    };
    run(44,24,true,false,true,true);
    run(25,23,true,false,true,false);
    run(44,31,true,false,true,false);
    run(44,23,false,false,true,false);
    run(44,23,true,true,true,false);
    run(44,23,true,false,false,false);
    run(130,23,true,false,true,false);
    run(-1,23,true,false,true,false);
}

void TestPreviewPartialLight() {
    Sensor sensor;
    auto knobs = sensor.Knobs();
    knobs.exposureIsManual = [](bool& manual) { manual=false; return true; };
    CameraProfile profile;
    profile.lights[0] = {AutoLightControl::Backlight,{0,8,1},0,8,39,70,40};
    profile.lights[0].result = Response::Effective;
    bool on = false;
    ApplyProfile(knobs,profile,[&](const AutoLightSetting&,bool enable) { on=enable; return true; });
    GainTuneConfig cfg;
    cfg.previewLight = true;
    cfg.settleMs = 0;
    ConfigureTune(knobs,cfg);
    auto measure = [&](float& y) { y=on ? 44.31f : 23.f; return true; };
    unsigned excluded = 0;
    const auto result = TryPreviewLight(23,knobs,cfg,measure,noCancel,excluded);
    Check(result == PreviewLightResult::Partial && on,"preview keeps measured improvement from 23 to 44 even below 50");
    const auto lost = [](float&) { return false; };
    Check(TryPreviewLight(23,knobs,cfg,lost,noCancel,excluded)==PreviewLightResult::Retry &&
          !on && !excluded,"brief loss restores and leaves candidate eligible");
    const auto bright = [](float& y) { y=131; return true; };
    Check(TryPreviewLight(23,knobs,cfg,bright,noCancel,excluded)==PreviewLightResult::Retry &&
          !on && excluded==1,"overexposure restores and excludes failed candidate");
    cfg.settleMs = 900;
    excluded = 0;
    int samples = 0;
    auto shimmer = [&](float& y) { y = ++samples%2 ? 41.f : 46.f; return true; };
    Check(TryPreviewLight(23,knobs,cfg,shimmer,noCancel,excluded)==PreviewLightResult::Partial &&
          on && samples==40,"sustained partial improvement survives plateau timeout");
}

void TestMultipleStrategies() {
    using namespace std::chrono_literals;
    CalibrationSensor camera;
    auto now = CameraCalibration::Clock::now();
    CameraCalibration run(camera,now+10s,[&] { return now; });
    FrameImage frame(100,100);
    OnnxDetector::Detection face{10,10,89,89};
    for (int n=0; n<205 && !run.done; ++n) {
        now += 50ms;
        unsigned char y = 32;
        if (camera.manual) {
            if (camera.boosted == AutoLightControl::Brightness) y = 76;
        } else if (camera.boosted == AutoLightControl::Combined) y = 65;
        else if (camera.boosted != AutoLightControl::None) y = 45;
        for (size_t j=0; j<frame.size(); ++j) frame[j]=RgbPixel(y,y,y);
        run.Feed(frame,&face);
    }
    auto p = run.profile;
    Check(run.success && p.lights[0].Verified() && p.lights[1].Verified() &&
          p.lights[3].Verified() && p.lights[4].result == Response::Ineffective &&
          p.lights[5].Verified(),"measure multiple strategies independently in each mode");
    StateFile file;
    Check(SaveProfile(file.path,p) && LoadProfile(file.path,p),"combined profile roundtrip");
    auto invalid = p;
    invalid.version = 2;
    Check(!SaveProfile(file.path,invalid),"reject obsolete calibration");
    invalid = p;
    invalid.lights[3].secondTarget = 7;
    Check(!SaveProfile(file.path,invalid),"reject unverified pair parameters");
    DeleteFileW((file.path+L".profile").c_str());
    Check(p.BestLight(false,32,false,0)==3 && p.BestLight(true,32,false,0)==5 &&
          p.BestLight(false,42,false,0)!=3,"combination only when singles fall short");
    p.lights[3].boosted = 130;
    Check(p.BestLight(false,32,false,0)!=3,"avoid predicted overexposure");
    p.lights[0].boosted = 66;
    p.lights[1].boosted = 75;
    Check(p.BestLight(false,32,false,0)==1 && p.BestLight(false,32,true,0)==0,
          "backlight preference depends on scene");
    Sensor sensor;
    auto knobs = sensor.Knobs();
    knobs.exposureIsManual = [](bool& m) { m=false; return true; };
    std::vector<AutoLightControl> sequence;
    ApplyProfile(knobs,p,[&](const AutoLightSetting& s,bool enable) {
        sequence.push_back(enable ? s.control : AutoLightControl::None);
        return camera.ChangeAutoLight(s,enable);
    });
    knobs.responseObserved = [&](MeasuredControl c,bool ok) { p.Observe(c,ok); };
    auto cfg = Config(file);
    TuneWriteTracker writes;
    cfg.writes = &writes;
    ConfigureTune(knobs,cfg);
    auto measure = [&](float& y) {
        y = camera.boosted == AutoLightControl::Backlight ? 66.f :
            camera.boosted == AutoLightControl::Brightness ? 140.f : 32.f;
        return true;
    };
    TuneFaceExposure(32,knobs,measure,noCancel,cfg);
    Check(sequence == std::vector{AutoLightControl::Brightness,AutoLightControl::None,
          AutoLightControl::Backlight} && p.BestLight(false,32,false,0)==0,
          "roll back actual overshoot, verify baseline, switch and demote");
    TuneFaceExposure(32,knobs,measure,noCancel,cfg);
    Check(sequence.size()==3,"do not repeat attempts during late correction");
    for (int n=0; n<2; ++n) p.Observe(CameraProfile::LightId(1),false);
    Check(p.NeedsReview() && !p.Available(CameraProfile::LightId(1)) &&
          p.Available(CameraProfile::LightId(0)) && p.Available(CameraProfile::LightId(5)),
          "separate deviation streak for each mode and control");

    p.gain = p.exposure = Response::Effective;
    p.samples[0].settledMs = 1800;
    knobs = sensor.Knobs();
    bool pinned = false;
    knobs.exposureIsManual = [&](bool& m) { m=pinned; return true; };
    knobs.exposureSet = [&](long v) { pinned=true; sensor.exposure=v; return true; };
    p.lights[5] = {};
    writes = {};
    ApplyProfile(knobs,p,[](const AutoLightSetting&,bool) {
        Check(false,"slow AE must yield to verified manual gain");
        return false;
    });
    ConfigureTune(knobs,cfg);
    TuneFaceExposure(78,knobs,measure,noCancel,cfg);
    Check(!pinned && sensor.gainWrites.empty(),"in-band frame leaves camera alone");
    TuneFaceExposure(27,knobs,[&](float& y) { y=sensor.Luma(); return true; },noCancel,cfg);
    Check(!knobs.preferAuto && pinned && sensor.exposure==-4 && !sensor.gainWrites.empty(),
          "slow AE and no motion clearance favor gain");
}

void TestCalibrationSession() {
    using namespace std::chrono_literals;
    using Clock = CameraCalibration::Clock;
    for (int scenario = 0; scenario < 9; ++scenario) {
        CalibrationSensor sensor;
        sensor.lights = false;
        auto now = Clock::time_point{} + 1s;
        CameraCalibration run(sensor,now+10s,[&] { return now; });
        FrameImage frame(100,100);
        OnnxDetector::Detection face{10,10,89,89};
        for (int n=0; n<210 && !run.done; ++n) {
            now += 50ms;
            unsigned char y = sensor.exposure == -3 ? 95 : 62;
            if (scenario == 1 && sensor.gain > 128) y += 15;
            if (run.stage == 2) {
                if (scenario == 2) run.skip = true;
                if (scenario == 3) {
                    sensor.connected = false;
                    const int writes = sensor.writes;
                    run.Abort();
                    Check(sensor.writes == writes,"disconnected camera receives no restoration");
                    break;
                }
                if (scenario == 4) { now += 1s; sensor.age = 1000; }
                if (scenario == 8 && sensor.age == 0) { now += 350ms; sensor.age = 10; }
            }
            if (run.stage == 6 && scenario == 5) run.skip = true;
            for (size_t j=0; j<frame.size(); ++j) {
                // Translate vertical stripes one pixel per fresh frame.
                const auto value = static_cast<unsigned char>(scenario == 7 && run.stage >= 6
                    ? y + (((j%100+n)%8 < 4) ? 15 : -15) : y);
                frame[j]=RgbPixel(value,value,value);
            }
            if (scenario == 7) face.kps[4] = 44.f + static_cast<float>(n%12);
            run.Feed(frame,scenario == 6 ? nullptr : &face);
        }
        Check(run.done && run.success == (scenario < 2 || scenario == 5 || scenario == 7 || scenario == 8),"bounded calibration outcome");
        if (scenario != 3)
            Check(sensor.exposure == -4 && sensor.manual && sensor.gain == 128 && !sensor.gainManual,
                  "probe restores both controls and modes");
        if (run.success) {
            Check(run.profile.gain == (scenario == 1 ? Response::Effective : Response::Ineffective)
                  && run.profile.exposure == Response::Effective,"reversible response measurement");
            Check(run.profile.cap == (scenario == 7 ? -2 : -4),
                  "only measured movement and clear updates allow longer exposure");
            StateFile file;
            Check(SaveProfile(file.path,run.profile),"completed session can be persisted");
            DeleteFileW((file.path+L".profile").c_str());
        }
    }
}

void TestCalibrationStartsInAutoExposure() {
    using namespace std::chrono_literals;
    using Clock = CameraCalibration::Clock;
    CalibrationSensor sensor;
    sensor.lights = false;
    auto now = Clock::time_point{} + 1s;
    CameraCalibration run(sensor,now+10s,[&] { return now; });
    FrameImage frame(100,100);
    for (size_t i=0; i<frame.size(); ++i) frame[i]=RgbPixel(62,62,62);
    OnnxDetector::Detection face{10,10,89,89};
    now += 50ms;
    run.Feed(frame,&face);
    Check(!run.done && run.stage == 0 && !sensor.manual && sensor.writes == 1,
          "capability probing starts only after enabling camera auto exposure");
}

void TestCameraProfiles() {
    Check(ClassifyResponse(129,92,126,-1)==Response::Effective, "USB exposure curve");
    Check(ClassifyResponse(125,125,124,-1)==Response::Ineffective, "USB inert gain");
    Check(ClassifyResponse(125,125,108,-1)==Response::Unknown, "ambient drift invalidates return");
    Check(ClassifyResponse(40,59,41,1)==Response::Effective, "working gain");
    Check(ClassifyResponse(5,6,5,1)==Response::Unknown, "black frames cannot prove inert gain");
    CameraProfile profile;
    profile.exposure = Response::Effective;
    profile.gain = Response::Ineffective;
    profile.exposureRange = {-11,-2,1};
    profile.gainRange = {0,255,1};
    StateFile file;
    CameraProfile read;
    Check(SaveProfile(file.path,profile) && LoadProfile(file.path,read) &&
          read.gain == profile.gain && !LoadProfile(file.path+L"-other",read), "profile isolated roundtrip");
    profile.cap = -3;
    profile.samples[6] = {-4,128,62,0,1500,300,240,200};
    profile.samples[7] = {-3,128,95,0,1500,300,80,200};
    Check(!SaveProfile(file.path,profile) && LoadProfile(file.path,read) && read.cap == -4,
          "30 callbacks with eight updates cannot unlock -3 or replace previous profile");
    profile.samples[7].changedFps10 = 220;
    profile.samples[7].sharpness1000 = 100;
    Check(!SaveProfile(file.path,profile),"motion blur rejects longer exposure");
    profile.samples[7].sharpness1000 = 175;
    Check(SaveProfile(file.path,profile),"verified exposure accepted");
    Sensor sensor;
    auto knobs = sensor.Knobs();
    ApplyProfile(knobs,profile);
    auto cfg = Config(file);
    ConfigureTune(knobs,cfg);
    TuneFaceExposure(35.f,knobs,[&](float& y) { y = sensor.exposure == -3 ? 75.f : 35.f; return true; },
                     noCancel,cfg);
    Check(sensor.exposure == -3 && sensor.gainWrites.empty(),"skip inert gain and use verified exposure");
    sensor.exposure = -2;
    ApplyTuneKnobState(knobs,{true,-2,false,0,true,true});
    Check(sensor.exposure == -2,"replay does not darken intact longer exposure");
    profile.automatic = Response::Effective;
    profile.samples[0].luma = 80;
    knobs = sensor.Knobs();
    knobs.exposureSetAuto = [](long) { return false; };
    ApplyProfile(knobs,profile);
    Check(!ReplayExposureState(knobs,L"").usingAutoExposure,"failed AE preserves manual fallback");
    knobs.exposureSetAuto = [](long) { return true; };
    Check(ReplayExposureState(knobs,L"").usingAutoExposure,"fast stable AE wins");
    Check(profile.Observe(MeasuredControl::Exposure,false) && profile.Observe(MeasuredControl::Exposure,true) && profile.deviations[0]==0,
          "matching response resets deviation streak");
    for (int i = 0; i < 3; ++i) profile.Observe(MeasuredControl::Exposure,false);
    knobs = sensor.Knobs();
    ApplyProfile(knobs,profile);
    Check(profile.NeedsReview() && !knobs.exposureRange && knobs.preferAuto,"review isolates stale exposure");
    auto path = file.path+L".profile";
    { std::ofstream corrupt(path,std::ios::binary); corrupt << "bad"; }
    Check(!LoadProfile(file.path,read),"corrupt profile rejected");
    DeleteFileW(path.c_str());
}

void TestBrightFineCorrectionAvoidsExposureRoundTrip() {
    StateFile file;
    Sensor sensor;
    sensor.exposure = -10;
    sensor.gain = 63;
    auto knobs = sensor.Knobs();
    std::vector<long> exposureWrites;
    knobs.exposureRange = [](long& lo, long& hi, long& step) {
        lo = -11; hi = -1; step = 1; return true;
    };
    knobs.exposureSet = [&](long value) {
        sensor.exposure = value; exposureWrites.push_back(value); return true;
    };
    const auto lumaNow = [&] {
        return (sensor.exposure == -11 ? 38.0f : 120.4f) *
               (1.0f + 0.01f * static_cast<float>(sensor.gain - 63));
    };
    const auto measure = [&](float& luma) { luma = lumaNow(); return true; };
    auto cfg = Config(file);
    for (int round = 0; round < 2; ++round)
        TuneFaceExposure(lumaNow(), knobs, measure, noCancel, cfg);
    Check(exposureWrites == std::vector<long>({-11, -10}),
          "fine gain after exposure fallback prevents a repeated coarse round trip");
    Check(lumaNow() >= cfg.minFaceLuma && lumaNow() <= cfg.maxFaceLuma,
          "bright fine correction lands in the face band");
}

void TestFallbackFineCorrectionMustSettle() {
    for (bool cancel : {false, true}) {
        StateFile file;
        Sensor sensor;
        sensor.exposure = -10;
        sensor.gain = 63;
        auto knobs = sensor.Knobs();
        knobs.exposureRange = [](long& lo, long& hi, long& step) {
            lo = -11; hi = -1; step = 1; return true;
        };
        auto cfg = Config(file);
        FaceTuneRecovery recovery;
        cfg.recovery = &recovery;
        cfg.maxSteps = 1;
        Check(SaveTuneKnobState(file.path, knobs), "seed fallback fine correction checkpoint");
        const auto measure = [&](float& luma) {
            if (!sensor.gainWrites.empty()) return false;
            luma = sensor.exposure == -11 ? 38.0f : 120.4f;
            return true;
        };
        const auto cancelled = [&] { return cancel && !sensor.gainWrites.empty(); };
        Check(TuneFaceExposure(120.4f, knobs, measure, cancelled, cfg) == 3 &&
                  sensor.gainWrites.size() == 1 && recovery.pending,
              "post-fallback trim respects gain budget and retains unconfirmed write");
        TuneKnobState saved;
        Check(LoadTuneKnobState(file.path, saved) && saved.gain == 63,
              "lost face or cancellation during final trim never saves unconfirmed gain");
    }
}

void TestConsecutiveDarkUnlocks() {
    StateFile file;
    Sensor sensor;
    const auto knobs = sensor.Knobs();
    auto cfg = Config(file);
    cfg.maxSteps = 1; // force a budget-limited off-band checkpoint
    Check(SaveTuneKnobState(file.path, knobs), "seed old in-band state");
    const auto measure = [&](float& luma) { luma = sensor.Luma(); return true; };
    Check(TuneFaceExposure(sensor.Luma(), knobs, measure, noCancel, cfg) == 1,
          "first dark round exhausts its step budget");
    Check(sensor.gain == 55 && sensor.Luma() < 50, "first round ends below target at gain 55");
    TuneKnobState saved;
    Check(LoadTuneKnobState(file.path, saved) && saved.gain == 55,
          "off-band settled progress replaces stale gain 50");
    sensor.gainWrites.clear();
    Check(!ApplyTuneKnobState(knobs, saved) && sensor.gainWrites.empty(),
          "next graph preserves progress without rolling back");
    cfg.maxSteps = 3;
    Check(TuneFaceExposure(sensor.Luma(), knobs, measure, noCancel, cfg) <= 2,
          "second round continues progress and reaches target within two steps");
    Check(sensor.gain > 55 && sensor.Luma() >= 56, "second round converges with margin");
    const long convergedGain = sensor.gain;
    Check(LoadTuneKnobState(file.path, saved) && saved.gain == convergedGain, "converged state saved");
    Check(!ApplyTuneKnobState(knobs, saved), "third graph does not rewrite intact controls");
    Check(TuneFaceExposure(sensor.Luma(), knobs, measure, noCancel, cfg) == 0,
          "third round needs no tuning");
    sensor.gain = 0;
    sensor.exposure = -5;
    Check(ApplyTuneKnobState(knobs, saved) && sensor.gain == convergedGain && sensor.exposure == -4,
          "power loss restores the latest converged state");
}

void TestMeasuredGainConvergesWithMargin() {
    // Approximate the user's 11:41 trace: gain 50 gives luma 25, gain 58
    // gives 46, gain 60 is borderline, gain 62 is stable around 55.
    // The old controller needed five writes spread over three unlocks.
    for (float slope : {2.4f, 4.0f}) {
        StateFile file;
        Sensor sensor;
        const auto knobs = sensor.Knobs();
        auto cfg = Config(file);
        const auto lumaNow = [&] { return 25.0f + (sensor.gain - 50) * slope; };
        const auto measure = [&](float& luma) { luma = lumaNow(); return true; };
        Check(TuneFaceExposure(lumaNow(), knobs, measure, noCancel, cfg) == 2,
              "settled response converges in two gain writes in one round");
        Check(sensor.exposure == -4 && sensor.gain <= 63,
              "gain prediction respects physical range and avoids slower exposure");
        Check(lumaNow() >= 56 && lumaNow() <= 90, "gain lands inside the band with margin");
        sensor.gainWrites.clear();
        Check(TuneFaceExposure(lumaNow() - 5.0f, knobs, measure, noCancel, cfg) == 0 &&
              sensor.gainWrites.empty(), "small next-round brightness drop does not re-trigger");
    }
}

void TestUnconfirmedProgressIsNotSaved() {
    // Lost face, cancellation, oscillation and exhausted sample budget before
    // the time floor must all preserve the previous checkpoint.
    for (int scenario = 0; scenario < 4; ++scenario) {
        StateFile file;
        Sensor sensor;
        const auto knobs = sensor.Knobs();
        auto cfg = Config(file);
        cfg.settleFrames = 4;
        if (scenario == 3) cfg.settleMs = 60000;
        Check(SaveTuneKnobState(file.path, knobs), "seed checkpoint before failed measurement");
        int samples = 0;
        bool cancelled = false;
        const auto measure = [&](float& luma) {
            ++samples;
            if (scenario == 0) return false;
            if (scenario == 1) cancelled = true;
            luma = scenario == 2 ? (samples % 2 ? 10.0f : 100.0f) : 45.0f;
            return true;
        };
        TuneFaceExposure(27.0f, knobs, measure, [&] { return cancelled; }, cfg);
        TuneKnobState saved;
        Check(LoadTuneKnobState(file.path, saved) && saved.gain == 50,
              "unconfirmed/cancelled write does not replace checkpoint");
        Check(sensor.gainWrites.size() == 1, "no further writes after unconfirmed measurement");
    }
}

void TestPendingTuneConfirmation() {
    // Exercise the shared entry used by worker and preview:
    // changing the knobs is insufficient; resumption must measure and check
    // the same manual combo before and after a fresh stable window.
    for (int scenario = 0; scenario < 11; ++scenario) {
        StateFile file;
        Sensor sensor;
        auto knobs = sensor.Knobs();
        FaceTuneRecovery recovery;
        auto cfg = Config(file);
        cfg.recovery = &recovery;
        Check(SaveTuneKnobState(file.path, knobs), "seed pending confirmation checkpoint");
        TuneFaceExposure(27, knobs, [](float&) { return false; }, noCancel, cfg);
        Check(recovery.pending && sensor.gain == 55, "lost settle measurement retains pending write");
        cfg.settleMs = 900;
        cfg.settleFrames = 10;
        if (scenario == 4) sensor.gain = 56;
        if (scenario == 5) knobs.exposureIsManual = [](bool& manual) { manual = false; return true; };
        if (scenario == 6) { recovery.beforeLuma = 80; recovery.direction = 1; }
        if (scenario == 9) knobs.exposureIsManual = [](bool&) { return false; };
        if (scenario == 10) knobs.gainGet = [](long&) { return false; };
        int samples = 0;
        bool cancelled = false;
        const auto measure = [&](float& luma) {
            ++samples;
            std::this_thread::sleep_for(std::chrono::milliseconds(30));
            luma = scenario == 3 ? 60.0f + samples : scenario == 7 ? 130.0f : 80.0f;
            if (scenario == 2) cancelled = true;
            if (scenario == 8 && samples == 2) sensor.gain = 56;
            return scenario != 1;
        };
        const bool confirmed = ConfirmPendingFaceTune(knobs, measure, [&] { return cancelled; }, cfg);
        TuneKnobState saved;
        Check(confirmed == (scenario == 0), "only unchanged, uncancelled stable in-band recovery confirms");
        Check(LoadTuneKnobState(file.path, saved) && saved.gain == (scenario == 0 ? 55 : 50),
              "lost, drifting, no-response, changed-mode/value or off-band recovery keeps checkpoint");
        if (scenario != 0) {
            TuneFaceExposure(80, knobs, measure, noCancel, cfg);
            Check(LoadTuneKnobState(file.path, saved) && saved.gain == 50,
                  "an in-band observation cannot bypass a failed independent confirmation");
        }
    }
}

void TestDarkFallbackAndBrightRecovery() {
    StateFile file;
    Sensor sensor;
    const auto knobs = sensor.Knobs();
    auto cfg = Config(file);
    sensor.gain = 63;
    auto darkMeasure = [&](float& luma) {
        luma = 20.0f * std::pow(2.0f, static_cast<float>(sensor.exposure + 4));
        return true;
    };
    Check(TuneFaceExposure(20.0f, knobs, darkMeasure, noCancel, cfg) > 0 && sensor.exposure > -4,
          "exhausted gain still permits existing extreme-dark exposure fallback");
    TuneKnobState saved;
    Check(LoadTuneKnobState(file.path, saved) && saved.exposure == sensor.exposure,
          "fallback persists settled exposure");
    const long before = sensor.exposure;
    auto brightMeasure = [&](float& luma) {
        luma = 170.0f * std::pow(2.0f, static_cast<float>(sensor.exposure - before));
        return true;
    };
    Check(TuneFaceExposure(170.0f, knobs, brightMeasure, noCancel, cfg) == 1 && sensor.exposure < before,
          "persisted dark-room state still adjusts down when room becomes bright");
}

void TestUnavailableGainFallsBackToExposure() {
    // The integrated camera exposes exposure but no VideoProcAmp_Gain. The
    // host still installs gain callbacks, whose DirectShow calls return false.
    for (bool missingRange : {true, false}) {
        StateFile file;
        Sensor sensor;
        auto knobs = sensor.Knobs();
        auto cfg = Config(file);
        if (missingRange)
            knobs.gainRange = [](long&, long&, long&) { return false; };
        else
            knobs.gainGet = [](long&) { return false; };
        const auto measure = [&](float& luma) {
            luma = 20.0f * std::exp2(static_cast<float>(sensor.exposure + 4));
            return true;
        };
        Check(TuneFaceExposure(20.0f, knobs, measure, noCancel, cfg) == 2 &&
                  sensor.exposure == -2,
              "unavailable gain lets dark face pass exposure cap");
        TuneKnobState saved;
        Check(LoadTuneKnobState(file.path, saved) && saved.exposure == -2 &&
                  (missingRange || !saved.hasGain),
              "settled exposure is saved when gain cannot be tuned");
    }
}

void TestGainlessCameraPrefersAutoExposure() {
    Sensor sensor;
    auto knobs = sensor.Knobs();
    knobs.gainRange = [](long&, long&, long&) { return false; };
    bool manual = true;
    int manualWrites = 0, autoWrites = 0;
    knobs.exposureIsManual = [&](bool& out) { out = manual; return true; };
    knobs.exposureSet = [&](long v) {
        sensor.exposure = v; manual = true; ++manualWrites; return true;
    };
    knobs.exposureSetAuto = [&](long v) {
        Check(v == sensor.exposure, "AE restore does not change exposure value");
        manual = false; ++autoWrites; return true;
    };
    sensor.exposure = -3;
    TuneKnobState stale;
    stale.hasExposure = true;
    stale.exposure = -4;
    Check(ApplyTuneKnobState(knobs, stale) && !manual && autoWrites == 1 &&
              manualWrites == 0 && sensor.exposure == -3,
          "gainless camera restores AE instead of replaying stale manual exposure");
    const auto measure = [&](float& luma) { luma = 36.0f; return true; };
    Check(TuneFaceExposure(36.0f, knobs, measure, noCancel) == 0 &&
              autoWrites == 1 && manualWrites == 0,
          "face tuning leaves gainless camera in AE");
    Check(!detail::CanShortenExposure(118.0f, knobs, GainTuneConfig{}),
          "AE cannot trigger manual exposure shortening");

    // A driver that rejects AE restoration retains the manual fallback.
    manual = true;
    sensor.exposure = -4;
    knobs.exposureSetAuto = [](long) { return false; };
    const auto manualMeasure = [&](float& luma) {
        luma = 20.0f * std::exp2(static_cast<float>(sensor.exposure + 4));
        return true;
    };
    auto cfg = GainTuneConfig{};
    cfg.settleMs = 0;
    Check(TuneFaceExposure(20.0f, knobs, manualMeasure, noCancel, cfg) == 2 &&
              sensor.exposure == -2,
          "failed AE restoration retains bounded manual exposure fallback");
}
} // namespace

void TestWhiteoutEvidence() {
    FrameImage frame(100, 100);
    Check(!IsSceneWhiteout(frame) && !IsSceneWhiteout(FrameImage{}),
          "dark and empty frames do not trigger recovery");
    for (long y = 0; y < frame.nr(); ++y)
        for (long x = 0; x < frame.nc(); ++x) frame(y, x) = RgbPixel(255, 255, 255);
    Check(IsSceneWhiteout(frame), "widespread clipping triggers recovery evidence");
    for (long y = 40; y < 60; ++y)
        for (long x = 40; x < 60; ++x) frame(y, x) = RgbPixel(30, 30, 30);
    Check(!IsSceneWhiteout(frame), "bright background with dark central subject is excluded");
    for (long y = 0; y < frame.nr(); ++y)
        for (long x = 0; x < frame.nc(); ++x) frame(y, x) = RgbPixel(230, 230, 230);
    Check(!IsSceneWhiteout(frame), "bright but unclipped empty scene is excluded");
}

void TestNoFaceRecovery() {
    StateFile file;
    Sensor sensor;
    auto knobs = sensor.Knobs();
    auto cfg = Config(file);
    Check(SaveTuneKnobState(file.path, knobs), "save pre-recovery checkpoint");
    float recovered = -1.0f;
    int samples = 0;
    auto measure = [&](WhiteoutSample& sample) {
        ++samples;
        sample = {sensor.exposure > -6, sensor.exposure <= -6 ? 80.0f : -1.0f};
        return true;
    };
    Check(RecoverSceneWhiteout(knobs, measure, noCancel, recovered, cfg) == 2 &&
          sensor.exposure == -6 && recovered == 80.0f && samples >= 6,
          "no-face clipping reduces exposure until settled detection returns");
    TuneKnobState saved;
    Check(LoadTuneKnobState(file.path, saved) && saved.exposure == -4,
          "recovery alone never overwrites the face checkpoint");
    Check(TuneFaceExposure(recovered, knobs, [](float&) { return false; }, noCancel, cfg) == 0 &&
          LoadTuneKnobState(file.path, saved) && saved.exposure == -6,
          "settled face handoff can persist the recovered in-band settings");

    sensor.exposure = -4;
    samples = 0;
    auto transient = [&](WhiteoutSample& sample) {
        sample = {++samples == 1, -1.0f}; return true;
    };
    Check(RecoverSceneWhiteout(knobs, transient, noCancel, recovered, cfg) == 0 &&
          sensor.exposure == -4, "single clipped frame cannot trigger a write");

    auto clipped = [](WhiteoutSample& sample) { sample = {true, -1.0f}; return true; };
    cfg.maxSteps = 2;
    Check(RecoverSceneWhiteout(knobs, clipped, noCancel, recovered, cfg) == 2 &&
          sensor.exposure == -6 && recovered < 0,
          "persistent clipping has a strict write budget and no face handoff");
    sensor.exposure = -7;
    Check(RecoverSceneWhiteout(knobs, clipped, noCancel, recovered, cfg) == 0,
          "exposure lower bound is respected");
    sensor.exposure = -4;
    Check(RecoverSceneWhiteout(knobs, clipped, [] { return true; }, recovered, cfg) == 0,
          "cancellation before recovery writes nothing");
    Check(RecoverSceneWhiteout(knobs, clipped, [&] { return sensor.exposure < -4; },
                              recovered, cfg) == 1 && recovered < 0,
          "cancellation after a write stops without handoff");
    sensor.exposure = -4;
    Check(RecoverSceneWhiteout(knobs, [](WhiteoutSample&) { return false; },
                              noCancel, recovered, cfg) == 0,
          "dead camera does not change controls");
    auto failedAfterWrite = [&](WhiteoutSample& sample) {
        sample = {true, -1.0f}; return sensor.exposure == -4;
    };
    Check(RecoverSceneWhiteout(knobs, failedAfterWrite, noCancel, recovered, cfg) == 1 &&
          recovered < 0, "lost camera after write prevents another write or handoff");
    sensor.exposure = -4;
    cfg.settleMs = 900;
    cfg.settleFrames = 2;
    Check(RecoverSceneWhiteout(knobs, clipped, noCancel, recovered, cfg) == 0,
          "sample agreement before actuator lag expires cannot authorize a write");
    cfg.settleMs = 0;
    cfg.settleFrames = 4;
    samples = 0;
    auto unstableAfterWrite = [&](WhiteoutSample& sample) {
        sample = {true, sensor.exposure < -4 ? (++samples % 2 ? 80.0f : 160.0f) : -1.0f};
        return true;
    };
    Check(RecoverSceneWhiteout(knobs, unstableAfterWrite, noCancel, recovered, cfg) == 1 &&
          recovered < 0, "unstable face readings prevent handoff and stacked writes");
    sensor.exposure = -4;
    knobs.exposureSet = {};
    Check(RecoverSceneWhiteout(knobs, clipped, noCancel, recovered, cfg) == 0,
          "unsupported exposure control is a no-op");
}

void TestResponseGate() {
    GainTuneConfig cfg;
    detail::FaceSettleGate fast(cfg, 30, 1);
    for (int ms = 0; ms <= 120; ms += 40)
        Check(!fast.Feed(30, ms), "unchanged old frames cannot complete early");
    for (int ms = 160; ms < 360; ms += 40)
        Check(!fast.Feed(60, ms), "directional response needs a full plateau");
    Check(fast.Feed(60, 360), "real response and 200ms plateau finish before 900ms");
    detail::FaceSettleGate delayed(cfg, 30, 1);
    for (int ms = 0; ms < 900; ms += 50)
        Check(!delayed.Feed(30, ms), "long stale plateau is not response evidence");
    Check(delayed.Feed(30, 900), "no-response path retains original 900ms gate");
    detail::FaceSettleGate transient(cfg, 30, 1);
    Check(!transient.Feed(60, 100) && !transient.Feed(30, 150), "flash resets plateau");
    for (int ms = 200; ms < 900; ms += 50)
        Check(!transient.Feed(30, ms), "old frames after flash cannot finish early");
    detail::FaceSettleGate wrong(cfg, 60, -1);
    for (int ms = 0; ms < 900; ms += 50)
        Check(!wrong.Feed(80, ms), "opposite-direction lighting change is not actuator evidence");
    detail::FaceSettleGate ramp(cfg, 30, 1);
    for (int ms = 0; ms < 900; ms += 40)
        Check(!ramp.Feed(40.0f + ms / 20.0f, ms), "ongoing ramp does not satisfy plateau");
    detail::FaceSettleGate slowDrift(cfg, 30, 1);
    for (int ms = 0; ms < 1300; ms += 40)
        Check(!slowDrift.Feed(60.0f - ms * 0.0035f, ms),
              "small-range drift stays unconfirmed even after the 900ms fallback");
}

void TestDarkSceneEvidence() {
    FrameImage frame(90, 90);
    for (size_t i = 0; i < frame.size(); ++i) frame[i] = RgbPixel(230, 230, 230);
    Check(!IsSceneDark(frame) && !IsSceneDark(FrameImage{}),
          "bright/invalid frames cannot authorize dark recovery");
    for (long y = 30; y < 60; ++y)
        for (long x = 30; x < 60; ++x) frame(y, x) = RgbPixel(20, 20, 20);
    Check(IsSceneDark(frame) && CentralSceneLuma(frame) == 20,
          "bright background cannot mask central darkness");
    for (long y = 30; y < 60; ++y)
        for (long x = 30; x < 60; ++x) frame(y, x) = RgbPixel(31, 31, 31);
    Check(!IsSceneDark(frame), "ordinary no-face brightness is left alone");
    for (size_t i = 0; i < frame.size(); ++i) frame[i] = RgbPixel(180, 180, 180);
    for (long y = 30; y < 46; ++y)
        for (long x = 30; x < 46; ++x) frame(y, x) = RgbPixel(20, 20, 20);
    Check(FaceBoxLuma(frame, 30, 30, 59, 59) > 120 && IsSceneDark(frame),
          "a small dark subject still triggers when most central pixels are bright");
    for (size_t i = 0; i < frame.size(); ++i) frame[i] = RgbPixel(180, 180, 180);
    frame(40, 40) = RgbPixel(0, 0, 0);
    Check(!IsSceneDark(frame), "isolated black pixel cannot authorize a sensor write");
}

void TestNoFaceDarkRecovery() {
    StateFile file;
    Sensor sensor;
    auto knobs = sensor.Knobs();
    auto cfg = Config(file);
    Check(SaveTuneKnobState(file.path, knobs), "seed checkpoint before dark bootstrap");
    float recovered = -1;
    int samples = 0;
    const auto responsive = [&](DarkSceneSample& sample) {
        ++samples;
        sample.sceneLuma = 20.0f + (sensor.gain - 50) * 8;
        sample.faceLuma = sample.sceneLuma >= 50 ? sample.sceneLuma : -1.0f;
        return true;
    };
    Check(RecoverSceneDarkness(knobs, responsive, noCancel, recovered, cfg) == 1 &&
          sensor.gain == 55 && recovered == 60 && samples >= 4,
          "no face box needed to boost gain and hand off a settled face");
    TuneKnobState saved;
    Check(LoadTuneKnobState(file.path, saved) && saved.gain == 50,
          "dark bootstrap never persists unvalidated settings itself");

    for (int scenario = 0; scenario < 8; ++scenario) {
        sensor.gain = 50;
        sensor.exposure = -5;
        sensor.gainWrites.clear();
        samples = 0;
        cfg = Config(file);
        auto candidate = sensor.Knobs();
        if (scenario == 3) { cfg.settleMs = 900; cfg.settleFrames = 2; }
        if (scenario == 7) { candidate.gainSet = {}; candidate.exposureSet = {}; }
        const auto measure = [&](DarkSceneSample& sample) {
            ++samples;
            sample = {20.0f, -1.0f};
            if (scenario == 1 && samples > 1) sample.sceneLuma = 80;
            if (scenario == 2) return false;
            if (scenario == 4 && !sensor.gainWrites.empty()) return false;
            if (scenario == 5 && !sensor.gainWrites.empty())
                sample.faceLuma = samples % 2 ? 60.0f : 100.0f;
            return true;
        };
        const auto cancel = [&] {
            return scenario == 0 || (scenario == 6 && !sensor.gainWrites.empty());
        };
        const int writes = RecoverSceneDarkness(candidate, measure, cancel, recovered, cfg);
        Check(writes == (scenario >= 4 && scenario <= 6 ? 1 : 0) && recovered < 0,
              "cancel/transient/dead camera/unsettled/unsupported never stack writes or hand off");
    }
    sensor.gain = 50;
    sensor.exposure = -5;
    cfg = Config(file);
    samples = 0;
    const auto emptyRoom = [&](DarkSceneSample& sample) {
        sample = {20.0f + (sensor.gain - 50) * 2, -1.0f}; return true;
    };
    Check(RecoverSceneDarkness(knobs, emptyRoom, noCancel, recovered, cfg) == 2 && recovered < 0,
          "persistent no-face scene obeys total write budget");
    Check(LoadTuneKnobState(file.path, saved) && saved.gain == 50,
          "empty room cannot overwrite the face checkpoint");

    sensor.gain = 63;
    sensor.exposure = -6;
    const auto exposureResponse = [&](DarkSceneSample& sample) {
        sample.sceneLuma = 20 * std::exp2(static_cast<float>(sensor.exposure + 6));
        sample.faceLuma = sample.sceneLuma >= 50 ? sample.sceneLuma : -1;
        return true;
    };
    Check(RecoverSceneDarkness(knobs, exposureResponse, noCancel, recovered, cfg) == 2 &&
          sensor.exposure == -4 && recovered == 80,
          "gain exhaustion uses single exposure steps until a settled face returns");
    const auto darkness = [](DarkSceneSample& sample) { sample = {20, -1}; return true; };
    sensor.exposure = -4;
    Check(RecoverSceneDarkness(knobs, darkness, noCancel, recovered, cfg) == 0,
          "blind exposure search respects frame-rate cap");
    sensor.exposure = -5;
    sensor.gain = 50;
    Check(RecoverSceneDarkness(knobs, darkness, noCancel, recovered, cfg) == 2 &&
          sensor.exposure == -4,
          "confirmed dead gain switches to bounded exposure fallback");

    sensor.gain = 50;
    sensor.exposure = -5;
    bool manual = false;
    auto autoKnobs = sensor.Knobs();
    autoKnobs.exposureIsManual = [&](bool& value) { value = manual; return true; };
    autoKnobs.exposureSet = [&](long value) { sensor.exposure = value; manual = true; return true; };
    autoKnobs.gainSet = [&](long value) {
        Check(manual, "dark bootstrap freezes AE before boosting gain");
        sensor.gain = value; return true;
    };
    Check(RecoverSceneDarkness(autoKnobs, responsive, noCancel, recovered, cfg) == 2 &&
          manual && recovered == 60,
          "AE takeover and gain together obey the total two-write limit");
}

void TestDarkReconnect() {
    StateFile file;
    auto cfg = Config(file);
    Sensor sensor;
    auto knobs = sensor.Knobs();
    float recovered = -1;
    int samples = 0;
    const auto scene = [&](DarkSceneSample& sample) {
        sample = sensor.exposure == -4 ? DarkSceneSample{2, ++samples % 2 ? -1.0f : 14.0f}
                                       : DarkSceneSample{8, 60};
        return true;
    };
    Check(RecoverSceneDarkness(knobs, scene, noCancel, recovered, cfg) == 1 &&
          sensor.exposure == -3 && recovered == 60 && sensor.gainWrites.empty(),
          "intermittent faint detections do not starve dark reconnect recovery");
    sensor = Sensor{};
    const auto black = [](DarkSceneSample& sample) { sample = {2, -1}; return true; };
    Check(RecoverSceneDarkness(knobs, black, noCancel, recovered, cfg) == 2 &&
          sensor.exposure == -3 && recovered < 0 && sensor.gainWrites.size() == 1,
          "covered lens stays within two writes and never gets a second long exposure");
    TuneKnobState saved;
    Check(!LoadTuneKnobState(file.path, saved), "no-face rescue never persists a blind write");
    sensor = Sensor{};
    const auto face = [&](float& luma) {
        if (sensor.exposure == -4) return false; // too dark to track through a gain write
        luma = 62;
        return true;
    };
    Check(TuneFaceExposure(14, knobs, face, noCancel, cfg) == 1 &&
          sensor.exposure == -3 && sensor.gainWrites.empty(),
          "barely detectable dark face gets photons before tracking is lost");
}

void TestDarkReconnectAtExposureLimit() {
    StateFile file;
    Sensor sensor;
    sensor.exposure = -2;
    sensor.gain = 63;
    bool manual = true;
    int autoWrites = 0;
    auto knobs = sensor.Knobs();
    knobs.exposureRange = [](long& lo, long& hi, long& step) {
        lo = -11; hi = -2; step = 1; return true;
    };
    knobs.exposureIsManual = [&](bool& value) { value = manual; return true; };
    knobs.exposureSetAuto = [&](long v) {
        ++autoWrites;
        manual = false;
        return v == -2;
    };
    auto cfg = Config(file);
    TuneWriteTracker round;
    cfg.writes = &round;
    const auto measure = [&](float& value) { value = manual ? 18.0f : 76.0f; return true; };
    Check(TuneFaceExposure(18, knobs, measure, noCancel, cfg) == 1 &&
          !manual && autoWrites == 1 && sensor.gainWrites.empty(),
          "dark manual maximum after reconnect restarts AE and confirms face brightness");
    TuneKnobState saved;
    Check(LoadTuneKnobState(file.path, saved) && saved.hasExposureMode && !saved.exposureManual,
          "confirmed AE recovery preserves automatic mode");
    manual = true;
    TuneFaceExposure(18, knobs, measure, noCancel, cfg);
    Check(autoWrites == 1, "late correction cannot restart AE twice in the same round");
    round = {};
    float recovered = -1;
    const auto scene = [&](DarkSceneSample& sample) {
        sample = manual ? DarkSceneSample{2, -1} : DarkSceneSample{20, 76};
        return true;
    };
    Check(RecoverSceneDarkness(knobs, scene, noCancel, recovered, cfg) == 1 &&
          autoWrites == 2 && recovered == 76, "AE restores detection even without a face box");
    round = {};
    manual = true;
    TuneFaceExposure(70, knobs, measure, noCancel, cfg);
    Check(autoWrites == 2, "normal manual face retains its mode");
    const auto lost = [](float&) { return false; };
    Check(SaveTuneKnobState(file.path, knobs), "seed manual checkpoint before interrupted AE");
    Check(TuneFaceExposure(31, knobs, lost, noCancel, cfg) == 1 &&
          autoWrites == 3 && LoadTuneKnobState(file.path, saved) && saved.exposureManual,
          "lost face during AE settling cannot overwrite the manual checkpoint");
    round = {};
    manual = true;
    knobs.exposureSetAuto = [&](long) { ++autoWrites; return false; };
    Check(TuneFaceExposure(18, knobs, measure, noCancel, cfg) == 0 &&
          autoWrites == 4 && manual, "unsupported AE does not claim a sensor write");
    round = {};
    Check(TuneFaceExposure(18, knobs, measure, [] { return true; }, cfg) == 0 &&
          autoWrites == 4, "cancelled recovery cannot change mode");
    sensor.exposure = -4;
    knobs.exposureSetAuto = [&](long v) { manual = false; return v == -4; };
    Check(RecoverSceneDarkness(knobs, scene, noCancel, recovered, cfg) == 1 &&
          !manual && recovered == 76 && sensor.exposure == -4,
          "severe reconnect darkness retries metering before walking manual exposure");
}

void TestShortExposurePolicy() {
    StateFile file;
    Sensor sensor;
    auto knobs = sensor.Knobs();
    auto cfg = Config(file);
    sensor.exposure = -6;
    const auto gainOnly = [&](float& luma) { luma = sensor.Luma(); return true; };
    Check(TuneFaceExposure(27, knobs, gainOnly, noCancel, cfg) <= 2 && sensor.exposure == -6,
          "dark face uses responsive gain without sacrificing short exposure");
    sensor.gain = 50;
    cfg.maxSteps = 1;
    Check(TuneFaceExposure(27, knobs, gainOnly, noCancel, cfg) == 1 && sensor.exposure == -6,
          "gain budget exhaustion is not evidence that longer exposure is necessary");
    cfg.maxSteps = 3;
    sensor.exposure = -4;
    const auto bright = [&](float& luma) {
        luma = 118.0f * std::exp2(static_cast<float>(sensor.exposure + 4)); return true;
    };
    Check(TuneFaceExposure(118, knobs, bright, noCancel, cfg) == 1 && sensor.exposure == -5,
          "in-band but slow 62.5ms exposure shortens to 31.25ms with margin");
    Check(TuneFaceExposure(59, knobs, bright, noCancel, cfg) == 0,
          "next authentication reuses short exposure without another search");
    sensor.exposure = -3;
    Check(TuneFaceExposure(80, knobs, bright, noCancel, cfg) == 0 && sensor.exposure == -3,
          "insufficient light margin does not speculate with a darker exposure");
    sensor.exposure = -5;
    Check(TuneFaceExposure(118, knobs, bright, noCancel, cfg) == 0,
          "already 30fps-compatible exposure avoids needless shorter probes");
    sensor.exposure = -8;
    sensor.gain = 63;
    auto photon = [&](float& luma) {
        luma = 30.0f * std::exp2(static_cast<float>(sensor.exposure + 8)); return true;
    };
    // Extend the mock range to test that a dark face does not jump -8 -> -4.
    knobs.exposureRange = [](long& lo, long& hi, long& step) { lo=-10; hi=-1; step=1; return true; };
    Check(TuneFaceExposure(30, knobs, photon, noCancel, cfg) == 1 && sensor.exposure == -7,
          "gain exhaustion adds only the one exposure stop actually needed");
    sensor.exposure = -5;
    sensor.gain = 50;
    bool manual = false;
    int pins = 0;
    knobs.exposureIsManual = [&](bool& out) { out=manual; return true; };
    knobs.exposureSet = [&](long v) { sensor.exposure=v; manual=true; ++pins; return true; };
    knobs.gainSet = [&](long v) { Check(manual, "gain must never race AE"); sensor.gain=v; return true; };
    Check(TuneFaceExposure(27, knobs, gainOnly, noCancel, cfg) >= 2 && pins == 1 && sensor.exposure == -5,
          "automatic exposure is pinned at its current short value before gain");
    manual = false;
    sensor.gain = 50;
    knobs.exposureSet = [](long) { return false; };
    Check(TuneFaceExposure(27, knobs, gainOnly, noCancel, cfg) == 0 && sensor.gain == 50,
          "failed manual takeover cannot start gain tuning against AE");
    knobs = sensor.Knobs();
    sensor.exposure = -6;
    sensor.gain = 0;
    sensor.gainWrites.clear();
    const auto deadGain = [&](float& luma) {
        luma = 30.0f * std::exp2(static_cast<float>(sensor.exposure + 6)); return true;
    };
    Check(TuneFaceExposure(30, knobs, deadGain, noCancel, cfg) == 3 &&
          sensor.gainWrites.size() == 2 && sensor.exposure == -5,
          "dead gain gets no repeated second pass and exposure recovers in one stop");
}

void TestReplayRestoresManualModeAtSameValue() {
    StateFile file;
    Sensor sensor;
    sensor.exposure = -5;
    sensor.gain = 22;
    bool manual = true;
    int exposureWrites = 0;
    auto knobs = sensor.Knobs();
    knobs.exposureIsManual = [&](bool& value) { value = manual; return true; };
    knobs.exposureSet = [&](long value) {
        sensor.exposure = value;
        manual = true;
        ++exposureWrites;
        return true;
    };
    Check(SaveTuneKnobState(file.path, knobs), "save settled manual camera settings");
    TuneKnobState saved;
    Check(LoadTuneKnobState(file.path, saved), "reload settled camera settings");
    // Driver reset observed on 10-12: exposure reads -5 again, but AE is on
    // and gain has returned to zero. Restoring only gain leaves AE in control.
    manual = false;
    sensor.gain = 0;
    Check(ApplyTuneKnobState(knobs, saved) && manual && sensor.gain == 22 &&
              exposureWrites == 1,
          "same exposure value still restores the saved manual mode");
    Check(!ApplyTuneKnobState(knobs, saved) && exposureWrites == 1,
          "intact mode and values do not incur another replay write");
}

void TestTakeoverStopsAfterLandingInBand() {
    StateFile file;
    Sensor sensor;
    sensor.exposure = -5;
    sensor.gain = 22;
    bool manual = false;
    int exposureWrites = 0;
    auto knobs = sensor.Knobs();
    knobs.exposureIsManual = [&](bool& value) { value = manual; return true; };
    knobs.exposureSet = [&](long value) {
        sensor.exposure = value;
        manual = true;
        ++exposureWrites;
        return true;
    };
    const auto measure = [&](float& luma) {
        luma = manual ? (55.5f + (sensor.gain - 22) * 5.0f) *
                           std::exp2(static_cast<float>(sensor.exposure + 5))
                      : 26.0f;
        return true;
    };
    const auto cfg = Config(file);
    const int steps = TuneFaceExposure(26, knobs, measure, [] { return false; }, cfg);
    Check(steps == 1 && exposureWrites == 1 && sensor.gainWrites.empty() &&
              sensor.exposure == -5 && sensor.gain == 22,
          "settled AE takeover in band avoids gain overshoot and corrective exposure writes");
    TuneKnobState saved;
    Check(LoadTuneKnobState(file.path, saved) && saved.exposure == -5 && saved.gain == 22,
          "in-band takeover persists the settled controls without backtracking");
}

void TestReplayPreservesAutoMode() {
    StateFile file;
    Sensor sensor;
    sensor.exposure = -5;
    sensor.gain = 22;
    bool manual = false;
    int manualWrites = 0, autoWrites = 0;
    auto knobs = sensor.Knobs();
    knobs.exposureIsManual = [&](bool& value) { value = manual; return true; };
    knobs.exposureSet = [&](long value) {
        sensor.exposure = value; manual = true; ++manualWrites; return true;
    };
    knobs.exposureSetAuto = [&](long value) {
        sensor.exposure = value; manual = false; ++autoWrites; return true;
    };
    Check(SaveTuneKnobState(file.path, knobs), "save an automatic exposure observation");
    TuneKnobState saved;
    Check(LoadTuneKnobState(file.path, saved), "reload automatic exposure observation");
    sensor.exposure = -4;
    Check(!ApplyTuneKnobState(knobs, saved) && !manual && manualWrites == 0 && autoWrites == 0,
          "AE numeric changes are not mistaken for lost manual settings");
    manual = true;
    Check(ApplyTuneKnobState(knobs, saved) && !manual && autoWrites == 1 && manualWrites == 0,
          "saved automatic mode is restored when another graph left manual mode");
}

void TestLegacyReplayAndFailedModeRestore() {
    StateFile file;
    {
        std::ofstream output(file.path);
        output << "exposure=-5\ngain=22\n";
    }
    Sensor sensor;
    sensor.exposure = -5;
    sensor.gain = 22;
    auto knobs = sensor.Knobs();
    bool manual = false;
    knobs.exposureIsManual = [&](bool& value) { value = manual; return true; };
    knobs.exposureSet = [&](long value) { sensor.exposure = value; manual = true; return true; };
    TuneKnobState saved;
    Check(LoadTuneKnobState(file.path, saved) && !saved.hasExposureMode,
          "old two-line state has no claimed exposure mode");
    Check(!ApplyTuneKnobState(knobs, saved) && !manual,
          "legacy replay keeps its value-only behavior");
    saved.hasExposureMode = true;
    saved.exposureManual = true;
    sensor.gain = 0;
    knobs.exposureSet = [](long) { return false; };
    Check(!ApplyTuneKnobState(knobs, saved) && sensor.gainWrites.empty() && !manual,
          "failed manual restoration does not replay gain against AE");
}

// Optional replay of ExposureResponseProbe CSV through the actual gate.
void ReplayResponseCsv(const char* path) {
    std::ifstream input(path);
    Check(input.good(), "open real-camera response trace");
    std::string line, key;
    std::vector<std::pair<long long,float>> samples;
    float before = -1;
    int direction = 0;
    int groups = 0;
    const auto flush = [&] {
        if (samples.empty()) return;
        ++groups;
        std::vector<float> tail;
        for (size_t i = samples.size() > 10 ? samples.size()-10 : 0; i < samples.size(); ++i)
            tail.push_back(samples[i].second);
        std::sort(tail.begin(), tail.end());
        const float final = tail[tail.size()/2];
        if (before >= 0) {
            GainTuneConfig cfg;
            detail::FaceSettleGate gate(cfg, before, direction);
            bool accepted = false;
            for (size_t i = 0; i < samples.size() && i < static_cast<size_t>(cfg.settleFrames); ++i) {
              auto [ms,luma] = samples[i];
              if (gate.Feed(luma,ms)) {
                std::printf("TRACE %s gate=%lldms accepted=%.1f tail=%.1f drift=%.1f\n",
                            key.c_str(),ms,luma,final,luma-final);
                accepted = true;
                break;
              }
            }
            if (!accepted) std::printf("TRACE %s unconfirmed within sample budget\n", key.c_str());
        }
        before=final;
        samples.clear();
    };
    std::getline(input,line);
    while (std::getline(input,line)) {
        std::stringstream row(line);
        std::vector<std::string> cells;
        std::string cell;
        while(std::getline(row,cell,',')) cells.push_back(cell);
        if(cells.size()!=8) continue;
        const std::string next=cells[0]+"/"+cells[1];
        if(next!=key) { flush(); key=next; direction=std::stoi(cells[7]); }
        samples.push_back({static_cast<long long>(std::stod(cells[2])),std::stof(cells[5])});
    }
    flush();
    Check(groups > 1, "response trace contains baseline and actuator measurements");
}

void TestFailedRoundProgressVerdict() {
    const GainTuneConfig cfg;  // band 50–120, settleTol 6
    TuneWriteTracker writes;
    Check(EvaluateFailedRoundTuneProgress(3.0f, 3.0f, writes, cfg) ==
          TuneProgressVerdict::NotNeeded, "no knob write disables the rule");
    writes.wrote = true;
    Check(EvaluateFailedRoundTuneProgress(60.0f, 60.0f, writes, cfg) ==
          TuneProgressVerdict::NotNeeded, "in-band start never persists on failure");
    writes.lastSettledLuma = 12.0f;
    Check(EvaluateFailedRoundTuneProgress(3.0f, 3.0f, writes, cfg) ==
          TuneProgressVerdict::SaveSettledGain, "settled move beyond settleTol saves");
    Check(EvaluateFailedRoundTuneProgress(3.0f, 12.0f, writes, cfg) ==
          TuneProgressVerdict::SaveSettledGain, "saved verdict ignores loop face luma on dark start");
    writes.lastSettledLuma = 8.0f;
    Check(EvaluateFailedRoundTuneProgress(3.0f, 8.0f, writes, cfg) ==
          TuneProgressVerdict::NotNeeded, "improvement below settleTol is noise");
    writes.lastSettledLuma = -1.0f;
    Check(EvaluateFailedRoundTuneProgress(43.0f, 43.0f, writes, cfg) ==
          TuneProgressVerdict::NotNeeded, "unconfirmed write carries no face-backed proof");
    writes.lastSettledLuma = 84.0f;
    Check(EvaluateFailedRoundTuneProgress(43.0f, 43.0f, writes, cfg) ==
          TuneProgressVerdict::SaveSettledGain, "landing inside the band from dark saves");
    writes.lastSettledLuma = 170.0f;
    Check(EvaluateFailedRoundTuneProgress(230.0f, 230.0f, writes, cfg) ==
          TuneProgressVerdict::SaveSettledGain, "over-bright side is symmetric");
    writes.lastSettledLuma = -1.0f;
    Check(EvaluateFailedRoundTuneProgress(-1.0f, 12.0f, writes, cfg) ==
          TuneProgressVerdict::SaveFaceAppeared, "credible appearing face saves");
    Check(EvaluateFailedRoundTuneProgress(-1.0f, 3.0f, writes, cfg) ==
          TuneProgressVerdict::NotNeeded, "noise-floor face is not credible progress");
    Check(EvaluateFailedRoundTuneProgress(-1.0f, -1.0f, writes, cfg) ==
          TuneProgressVerdict::NotNeeded, "scene that stayed empty never persists");
    Check(EvaluateFailedRoundTuneProgress(-1.0f, 250.0f, writes, cfg) ==
          TuneProgressVerdict::NotNeeded, "whiteout-level appearing face is excluded");
    Check(EvaluateFailedRoundTuneProgress(230.0f, 230.0f, TuneWriteTracker{}, cfg) ==
          TuneProgressVerdict::NotNeeded, "bright-side rule also requires a write");
}

void TestWriteTrackerFeedsFailedRoundRule() {
    // Budget-limited dark round (settle confirmed, still out of band): the
    // tracker must record the write target and the settled luma so a failed
    // round can persist them; an unconfirmed round records the target but
    // never earns a save.
    {
        StateFile file;
        Sensor sensor;
        const auto knobs = sensor.Knobs();
        auto cfg = Config(file);
        cfg.maxSteps = 1;
        TuneWriteTracker tracker;
        cfg.writes = &tracker;
        const auto measure = [&](float& luma) { luma = sensor.Luma(); return true; };
        Check(TuneFaceExposure(sensor.Luma(), knobs, measure, noCancel, cfg) == 1,
              "budget-limited dark round applies one gain step");
        Check(sensor.gain == 55, "round ends at gain 55");
        Check(tracker.wrote && tracker.lastWritten.hasGain && tracker.lastWritten.gain == 55,
              "tracker records the write target");
        Check(tracker.lastSettledLuma >= 39.0f && tracker.lastSettledLuma < 50.0f,
              "tracker records the settled but out-of-band luma");
        Check(EvaluateFailedRoundTuneProgress(27.0f, 39.5f, tracker, cfg) ==
              TuneProgressVerdict::SaveSettledGain,
              "budget-limited failed round earns a progress save");
        Check(SaveTuneKnobState(file.path, tracker.lastWritten),
              "tracker target is persistable");
        TuneKnobState saved;
        Check(LoadTuneKnobState(file.path, saved) && saved.gain == 55,
              "persisted failed-round progress replays the write target");
    }
    {
        StateFile file;
        Sensor sensor;
        const auto knobs = sensor.Knobs();
        auto cfg = Config(file);
        cfg.settleFrames = 4;
        TuneWriteTracker tracker;
        cfg.writes = &tracker;
        Check(SaveTuneKnobState(file.path, knobs), "seed checkpoint before unconfirmed round");
        TuneFaceExposure(27.0f, knobs, [](float&) { return false; }, noCancel, cfg);
        Check(tracker.wrote && tracker.lastSettledLuma < 0.0f,
              "unconfirmed round records its write target but no settled luma");
        Check(EvaluateFailedRoundTuneProgress(27.0f, -1.0f, tracker, cfg) ==
              TuneProgressVerdict::NotNeeded,
              "unconfirmed write cannot earn a failed-round save");
        TuneKnobState saved;
        Check(LoadTuneKnobState(file.path, saved) && saved.gain == 50,
              "checkpoint unchanged after unconfirmed failed round");
    }
}

void TestBrightSceneEvidence() {
    // Bright-side twin of the dark evidence: an over-exposed scene that
    // never reaches the strict clip thresholds must still authorize the
    // no-face recovery entry (2026-10-16 12:39: -4/gain63 in daylight,
    // three empty-scene rounds with zero knob writes).
    FrameImage frame(90, 90);
    for (size_t i = 0; i < frame.size(); ++i) frame[i] = RgbPixel(120, 120, 120);
    Check(!IsSceneBright(frame) && !IsSceneBright(FrameImage{}),
          "ordinary brightness and invalid frames cannot authorize bright recovery");
    for (size_t i = 0; i < frame.size(); ++i) frame[i] = RgbPixel(220, 220, 220);
    Check(IsSceneBright(frame),
          "over-exposed but unclipped scene triggers bright recovery evidence");
    for (long y = 30; y < 60; ++y)
        for (long x = 30; x < 60; ++x) frame(y, x) = RgbPixel(60, 60, 60);
    Check(!IsSceneBright(frame),
          "bright background with a dark central subject keeps bright recovery off");
    for (size_t i = 0; i < frame.size(); ++i) frame[i] = RgbPixel(179, 179, 179);
    Check(!IsSceneBright(frame), "just under the bright floor is left alone");
}

int main(int argc, char** argv) {
    if (argc == 3 && std::string(argv[1]) == "--dark-frame") {
        // Temporary RGB PPM exported from a user-supplied preview crop. Keep
        // personal camera imagery outside committed regression fixtures.
        std::ifstream input(argv[2], std::ios::binary);
        std::string magic;
        long width = 0, height = 0, maximum = 0;
        input >> magic >> width >> height >> maximum;
        if (!input || magic != "P6" || maximum != 255 ||
            width < 3 || height < 3 || width > 4096 || height > 4096) return 2;
        input.get();
        FrameImage frame(height, width);
        for (size_t i = 0; i < frame.size(); ++i) {
            unsigned char pixel[3]{};
            input.read(reinterpret_cast<char*>(pixel), 3);
            frame[i] = RgbPixel(pixel[0], pixel[1], pixel[2]);
        }
        if (!input) return 2;
        std::printf("Backlit preview: central luma=%.2f, dark trigger=%d\n",
                    CentralSceneLuma(frame), IsSceneDark(frame));
        Check(IsSceneDark(frame), "dark face against bright background must trigger recovery");
        return failures ? 1 : 0;
    }
    TestCalibrationSourceTimeout();
    TestCalibrationDrift();
    TestLightAbort();
    TestAutoLight();
    TestPreviewLightWindow();
    TestPreviewShadows();
    TestPreviewRetest();
    TestPreviewPartialLight();
    TestIndependentAutoGain();
    TestMultipleStrategies();
    TestCalibrationSession();
    TestCalibrationStartsInAutoExposure();
    TestCameraProfiles();
    TestResponseGate();
    TestBrightFineCorrectionAvoidsExposureRoundTrip();
    TestFallbackFineCorrectionMustSettle();
    TestShortExposurePolicy();
    if(argc==2) ReplayResponseCsv(argv[1]);
    TestWhiteoutEvidence();
    TestNoFaceRecovery();
    TestDarkSceneEvidence();
    TestBrightSceneEvidence();
    TestNoFaceDarkRecovery();
    TestDarkReconnect();
    TestDarkReconnectAtExposureLimit();
    TestConsecutiveDarkUnlocks();
    TestMeasuredGainConvergesWithMargin();
    TestUnconfirmedProgressIsNotSaved();
    TestPendingTuneConfirmation();
    TestDarkFallbackAndBrightRecovery();
    TestUnavailableGainFallsBackToExposure();
    TestGainlessCameraPrefersAutoExposure();
    TestReplayRestoresManualModeAtSameValue();
    TestTakeoverStopsAfterLandingInBand();
    TestReplayPreservesAutoMode();
    TestLegacyReplayAndFailedModeRestore();
    TestFailedRoundProgressVerdict();
    TestWriteTrackerFeedsFailedRoundRule();
    std::printf("FaceGainTuneTest: %s (%d failures)\n", failures ? "FAIL" : "PASS", failures);
    return failures ? 1 : 0;
}
