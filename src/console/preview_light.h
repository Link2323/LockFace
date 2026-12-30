#pragma once
#include "../vision/face_gain_tune.h"

namespace facelogin {

// Display-only shadow curve. The original frame belongs to capture and must
// never be passed to Apply. Anchor highlights to avoid clipping the background.
class PreviewShadows {
public:
    void Observe(float face) {
        const float target = face > 0 && face < 74
            ? std::max(0.45f, std::log(74.f/200.f) / std::log(face/200.f)) : 1.f;
        gamma = initialized ? gamma + 0.3f * (target - gamma) : target;
        initialized = true;
    }
    bool Active() const { return gamma < 0.99f; }
    void Apply(FrameImage& display) const {
        if (!Active()) return;
        std::array<uint8_t,256> lut{};
        // Gamma alone can turn a near-black level of 4 into 34 on a dark
        // face. Limit gain to 3x so noise stays dark while 23 still reaches 69.
        for (int i = 0; i < 256; ++i) {
            const long lifted = i >= 200 ? i : std::lround(200 * std::pow(i/200.f,gamma));
            lut[i] = static_cast<uint8_t>(std::min(3L * i, lifted));
        }
        auto* data = display.raw();
        for (size_t i = 0; i < display.size()*3; ++i) data[i] = lut[data[i]];
    }
private:
    float gamma = 1.f;
    bool initialized = false;
};

// One preview-only decision per fresh baseline. Never stack a second
// control on an improvement just because the target is still out of reach.
enum class PreviewLightResult { Unavailable, Retry, Held, Partial };

inline PreviewLightResult TryPreviewLight(
    float before, const SensorKnobs& knobs, const GainTuneConfig& cfg,
    const std::function<bool(float&)>& measure, const std::function<bool()>& paused,
    unsigned& excluded) {
    using Result = PreviewLightResult;
    bool manual{};
    if (!knobs.profile || !knobs.changeAutoLight || !knobs.exposureIsManual ||
        !knobs.exposureIsManual(manual) || before < 0 || before >= cfg.minFaceLuma ||
        (!manual && !knobs.preferAuto && knobs.manualFallback)) return Result::Unavailable;

    const auto& profile = *knobs.profile;
    // Prefer a verified control expected to reach the band over one that
    // would only partially improve a darker scene.
    int i = profile.BestLight(manual,before,cfg.backlit,excluded);
    if (i < 0) return Result::Unavailable;
    const auto& s = profile.lights[i];
    const wchar_t* name = s.control == AutoLightControl::Backlight ? L"backlight" :
        s.control == AutoLightControl::Brightness ? L"brightness" :
        s.control == AutoLightControl::Gain ? L"gain" : L"backlight+brightness";
    if (paused()) return Result::Retry;
    if (!knobs.changeAutoLight(s,true)) {
        FACELOGIN_INFO(L"Preview light control=%s before=%.1f write failed",name,before);
        excluded |= 1u << i;
        return Result::Retry;
    }

    int samples = 0, usefulTail = 0;
    float last = -1.f, after{};
    const auto sample = [&](float& value) {
        if (!measure(value)) return false;
        ++samples;
        last = value;
        const bool useful = value <= cfg.maxFaceLuma && value-before >= 5 &&
            (value >= cfg.minFaceLuma || value-before >= 10);
        usefulTail = useful ? usefulTail+1 : 0;
        return true;
    };
    const bool stable = detail::SettleFace(sample,paused,cfg,after,before,1);
    const bool cancelled = paused();
    bool current{};
    const bool sameMode = knobs.exposureIsManual(current) && current == manual;
    const bool complete = stable || (samples == cfg.settleFrames && usefulTail >= 8);
    const bool keep = !cancelled && sameMode && complete && usefulTail > 0;
    if (stable && !cancelled && sameMode && knobs.responseObserved)
        knobs.responseObserved(CameraProfile::LightId(i),after-before >= 5 && after <= cfg.maxFaceLuma);

    const wchar_t* reason = cancelled ? L"paused" : !sameMode ? L"mode changed" :
        !stable && samples < cfg.settleFrames ? L"face lost or grab failed" :
        last > cfg.maxFaceLuma ? L"overexposed" : !complete ? L"unstable" :
        !keep ? L"insufficient rise" : last < cfg.minFaceLuma ? L"partial" : L"in band";
    FACELOGIN_INFO(L"Preview light control=%s before=%.1f after=%.1f samples=%d tail=%d stable=%d action=%s reason=%s",
        name,before,last,samples,usefulTail,stable,keep ? L"retain" : L"restore",reason);
    if (keep) {
        excluded = 0;
        return last < cfg.minFaceLuma ? Result::Partial : Result::Held;
    }
    if (!knobs.changeAutoLight(s,false)) {
        FACELOGIN_ERROR(L"Preview light restoration failed: %s",name);
        return Result::Retry;
    }
    if (stable || samples == cfg.settleFrames) excluded |= 1u << i;
    return Result::Retry;
}

} // namespace facelogin
