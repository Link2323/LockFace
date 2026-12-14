// Exercises the console state machine without enrollment, IPC or disk state.
#include "camera_calibration.h"
#include "preview_exposure.h"
using namespace facelogin;
using namespace std::chrono_literals;

// Exercise the real preview controller without touching installed profiles.
// Measure one reversible AE backlight response on this exact graph.
static bool ProbePreview(WebcamCaptureDS& camera, OnnxDetector& detector) {
    CameraProfile profile;
    auto& e = profile.exposureRange;
    auto& g = profile.gainRange;
    auto& light = profile.lights[0];
    light.control = AutoLightControl::Backlight;
    long originalE{}, originalG{};
    bool manual{}, manualGain{};
    if (!camera.GetExposure(&originalE,&manual) || !camera.GetGain(&originalG,&manualGain) ||
        !camera.GetExposureRange(&e.low,&e.high,&e.step) ||
        !camera.GetGainRange(&g.low,&g.high,&g.step) ||
        (manual && !camera.SetExposure(originalE,false))) return false;
    unsigned long long sequence{};
    auto sample = [&](const char* label, int& median, bool* inBand = nullptr) {
        std::vector<float> readings;
        const auto start = std::chrono::steady_clock::now();
        while (std::chrono::steady_clock::now()-start < 2200ms) {
            FrameImage frame;
            if (!camera.GrabFrame(frame,&sequence,sequence)) {
                std::this_thread::sleep_for(3ms);
                continue;
            }
            const auto face = detector.DetectLargestFace(frame);
            if (face && std::chrono::steady_clock::now()-start >= 1400ms)
                readings.push_back(FaceBoxLuma(frame,*face));
        }
        if (readings.size()<8) return false;
        std::sort(readings.begin(),readings.end());
        median = static_cast<int>(std::round(readings[readings.size()/2]));
        const auto good = std::count_if(readings.begin(),readings.end(),[](float y) { return y>=50 && y<=120; });
        if (inBand) *inBand = good*5 >= static_cast<int>(readings.size())*4;
        std::printf("%s median=%d range=%.1f..%.1f inBand=%d/%d\n",label,median,
            readings.front(),readings.back(),int(good),int(readings.size()));
        return true;
    };
    const bool ok = [&] {
        if (!sample("baseline",light.before) ||
            !camera.ReadAutoLight(light.control,light.range,light.baseline)) return false;
        light.target = light.range.high;
        if (!camera.ChangeAutoLight(light,true) || !sample("backlight",light.boosted) ||
            !camera.RestoreAutoLight() || !sample("return",light.returned)) return false;
        light.result = ClassifyResponse(light.before,light.boosted,light.returned,1);
        if (!light.Verified() || !MatchesControls(camera,profile)) return false;
        PreviewExposure preview(camera,profile);
        preview.Begin();
        preview.Prepare(detector,0);
        int result{};
        bool inBand{};
        return sample("preview",result,&inBand) && inBand;
    }();
    const bool lightOk = camera.RestoreAutoLight();
    const bool gainOk = camera.SetGain(originalG,manualGain);
    const bool exposureOk = camera.SetExposure(originalE,manual);
    for (const auto& line : Logger::Instance().GetRecentLogs()) {
        for (auto key : {L"] Preview retained",L"] Sensor settle"}) {
            const auto pos = line.find(key);
            if (pos != std::wstring::npos) std::printf("%ls\n",line.c_str()+pos+2);
        }
    }
    std::printf("previewOk=%d restoreLight=%d restoreGain=%d restoreExposure=%d\n",
                ok,lightOk,gainOk,exposureOk);
    return ok && lightOk && gainOk && exposureOk;
}

int wmain(int argc, wchar_t** argv) {
    const bool preview = argc == 4 && std::wstring(argv[3]) == L"--preview";
    if ((argc != 3 && !preview) || !WebcamCaptureDS::InitializeCOM()) return 2;
    struct Guard { ~Guard() { WebcamCaptureDS::ShutdownCOM(); } } guard;
    std::wstring path;
    for (const auto& device : WebcamCaptureDS::ListCameras()) {
        if (device.friendlyName != argv[1]) continue;
        if (!path.empty() || device.devicePath.empty()) return 2;
        path = device.devicePath;
    }
    OnnxDetector detector;
    if (path.empty() || !detector.Initialize(argv[2])) return 2;
    if (preview) {
        WebcamCaptureDS camera;
        return camera.Initialize(1280,720,path) && ProbePreview(camera,detector) ? 0 : 1;
    }
    bool valid = true;
    for (int w : {640,1280}) {
        WebcamCaptureDS camera;
        if (!camera.Initialize(w,w == 640 ? 480 : 720,path)) return 1;
        auto end = CameraCalibration::Clock::now()+10s;
        CameraCalibration run(camera,end);
        unsigned long long seq{};
        int previousStage = -1;
        while (!run.done && CameraCalibration::Clock::now() < end+200ms) {
            FrameImage frame;
            if (!camera.GrabFrame(frame,&seq,seq)) {
                if (!run.CheckSource()) break;
                std::this_thread::sleep_for(3ms);
                continue;
            }
            auto face = detector.DetectLargestFace(frame);
            run.Feed(frame,face ? &*face : nullptr);
            if (previousStage != run.stage) {
                previousStage = run.stage;
                if (previousStage == 0 || previousStage == 6) {
                    std::printf("%s\n",previousStage ? "Slowly turn your head left and right" : "Hold still");
                    std::fflush(stdout);
                }
            }
            if (run.done || seq%30 == 0)
                std::printf("seq=%llu ms=%lld stage=%d luma=%.1f\n",seq,
                    std::chrono::duration_cast<std::chrono::milliseconds>(CameraCalibration::Clock::now()-(end-10s)).count(),
                    run.stage.load(),face ? FaceBoxLuma(frame,*face) : -1.f);
        }
        run.Abort();
        for (const auto& line : Logger::Instance().GetRecentLogs()) {
            const auto pos = line.find(L"] Calibration ");
            if (pos != std::wstring::npos) std::printf("%ls\n",line.c_str()+pos+2);
        }
        Logger::Instance().ClearLogs();
        const auto& p = run.profile;
        std::printf("%d stage=%d ok=%d gain=%d exposure=%d auto=%d cap=%ld\n",
            w,run.stage.load(),run.success,int(p.gain),int(p.exposure),int(p.automatic),p.cap);
        for (const auto& s : p.lights) if (s.Enabled())
            std::printf("manual=%d control=%d %ld->%ld luma=%d->%d->%d response=%d stable=%d fps=%.1f\n",
                s.manual,int(s.control),s.baseline,s.target,s.before,s.boosted,s.returned,
                s.responseMs,s.settledMs,s.fps10/10.);
        for (const auto& s : p.samples) if (s.settledMs || s.exposure)
            std::printf("E=%ld G=%ld Y=%d response=%d stable=%d fps=%.1f changed=%.1f quality=%d\n",
                s.exposure,s.gain,s.luma,s.responseMs,s.settledMs,s.fps10/10.,s.changedFps10/10.,s.sharpness1000);
        valid = valid && run.success;
    }
    return valid ? 0 : 1;
}
