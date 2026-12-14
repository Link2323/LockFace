#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <string>

namespace facelogin {
class WebcamCaptureDS;
enum class Response : int { Unknown, Unsupported, Effective, Ineffective };

struct ControlRange {
    long low{}, high{}, step{};
    bool Contains(long v) const {
        return step > 0 && low <= v && v <= high &&
               (static_cast<long long>(v)-low)%step == 0;
    }
    bool operator==(const ControlRange&) const = default;
};

struct StageReading {
    long exposure{}, gain{};
    int luma{}, responseMs{}, settledMs{}, fps10{}, changedFps10{}, sharpness1000{};
};

enum class MeasuredControl { Exposure, Gain, AutoLight };
enum class AutoLightControl : int { None, Backlight, Brightness, Gain, Combined };

struct AutoLightSetting {
    AutoLightControl control{};
    ControlRange range;
    long baseline{}, target{};
    int before{}, boosted{}, returned{};
    int manual{}, responseMs{}, settledMs{}, fps10{};
    ControlRange secondRange;
    long secondBaseline{}, secondTarget{};
    Response result{};
    bool Enabled() const { return control != AutoLightControl::None; }
    bool Verified() const;
};

struct CameraProfile {
    static constexpr int currentVersion = 3;
    int version = currentVersion;
    // AE and manual evidence must never share a slot.
    static constexpr std::array controls{
        AutoLightControl::Backlight, AutoLightControl::Brightness, AutoLightControl::Gain,
        AutoLightControl::Combined, AutoLightControl::Backlight, AutoLightControl::Brightness,
        AutoLightControl::Combined};
    static constexpr int manualStart = 4;
    static MeasuredControl LightId(int i) {
        return static_cast<MeasuredControl>(static_cast<int>(MeasuredControl::AutoLight)+i);
    }
    std::array<AutoLightSetting,controls.size()> lights{};
    std::array<int,2+controls.size()> deviations{};
    int skipped{};
    std::array<wchar_t,64> authKey{};
    ControlRange exposureRange, gainRange;
    Response gain{}, exposure{}, automatic{};
    long cap = -4;
    // AE, fixed, gain, gain return, exposure, exposure return, motion -4/-3/-2
    std::array<StageReading,9> samples{};
    bool Active() const { return !skipped && version == currentVersion; }
    bool NeedsReview() const { return !Active() || std::ranges::find(deviations,3) != deviations.end(); }
    bool Available(MeasuredControl c) const {
        const auto i = static_cast<size_t>(c);
        return Active() && i < deviations.size() && deviations[i] < 3 &&
            (i < 2 ? (i ? gain : exposure) == Response::Effective : lights[i-2].Verified());
    }
    bool HasLight(bool manual) const {
        for (int i=0; i<static_cast<int>(lights.size()); ++i)
            if (lights[i].manual == int(manual) && Available(LightId(i))) return true;
        return false;
    }
    bool PreferAuto() const {
        const auto& ae = samples[0];
        const bool fast = ae.settledMs <= 1500;
        return (fast && (HasLight(false) || (automatic == Response::Effective &&
                ae.luma >= 50 && ae.luma <= 120))) ||
            (!Available(MeasuredControl::Gain) && !Available(MeasuredControl::Exposure) &&
             !HasLight(true) && (HasLight(false) || automatic == Response::Effective));
    }
    int BestLight(bool manual, float luma, bool backlit, unsigned excluded) const {
        int best = -1;
        float cost = 1e6f;
        bool sufficient = false;
        for (int i=0; i<static_cast<int>(lights.size()); ++i) {
            const auto& s = lights[i];
            if (s.manual != int(manual) || !Available(LightId(i))) continue;
            const float predicted = luma + s.boosted - s.before;
            if (predicted > 120) continue;
            if (s.control == AutoLightControl::Combined) {
                const int first = manual ? manualStart : 0;
                if (sufficient || !Available(LightId(first)) || !Available(LightId(first+1))) continue;
            } else if (predicted >= 50) sufficient = true;
            if (excluded & (1u<<i)) continue;
            const float score = std::abs(predicted-75.f) + (predicted < 50 ? 80 : 0)
                + (s.responseMs+s.settledMs)/100.f + deviations[i+2]*20
                - (backlit && s.control == AutoLightControl::Backlight ? 20 : 0);
            if (score < cost) { best = i; cost = score; }
        }
        return best;
    }
    bool Observe(MeasuredControl control, bool responded) {
        if (!Available(control)) return false;
        auto& count = deviations[static_cast<size_t>(control)];
        const int previous = count;
        count = responded ? 0 : count+1;
        return count != previous;
    }
};

inline Response ClassifyResponse(int before, int moved, int back, int direction) {
    if (std::min({before,moved,back}) < 15 || std::max({before,moved,back}) > 225 ||
        std::abs(before-back) > 5) return Response::Unknown;
    int a = (moved-before)*direction, b = (moved-back)*direction;
    if (std::min(a,b) >= 5) return Response::Effective;
    if (std::max(std::abs(a),std::abs(b)) <= 2) return Response::Ineffective;
    return Response::Unknown;
}

inline bool AutoLightSetting::Verified() const {
    return result == Response::Effective && Enabled() &&
        range.Contains(baseline) && range.Contains(target) && target > baseline &&
        ClassifyResponse(before,boosted,returned,1) == Response::Effective;
}

inline bool MotionVerified(const StageReading& base, const StageReading& target) {
    return base.changedFps10 >= 150 && target.changedFps10 >= 150 &&
        target.changedFps10*4 >= base.changedFps10*3 &&
        base.sharpness1000 >= 50 && target.sharpness1000*4 >= base.sharpness1000*3;
}

// Empty when the driver or negotiated mode cannot be identified.
std::wstring CameraRecordBase(const WebcamCaptureDS& camera, const std::wstring& dir);
bool LoadProfile(const std::wstring& base, CameraProfile& profile);
bool SaveProfile(const std::wstring& base, const CameraProfile& profile);
bool MatchesControls(WebcamCaptureDS& camera, const CameraProfile& profile);
inline std::wstring TunePath(const std::wstring& base) {
    return base.empty() ? L"" : base + L".state";
}
} // namespace facelogin
