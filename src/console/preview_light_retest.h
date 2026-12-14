#pragma once
#include "../vision/camera_profile.h"
#include "../common/logger.h"
#include <chrono>
#include <functional>
#include <optional>

namespace facelogin {

// Only a linked, distinct preview record may requalify a disabled light.
// The normal profile selector and authentication policy stay fail-closed.
inline bool SeparatePreviewRecord(const CameraProfile& p, const std::wstring& base) {
    const std::wstring key(p.authKey.begin(),p.authKey.end());
    return base.size() >= key.size() && key.find_first_not_of(L"0123456789abcdef") == key.npos &&
           !base.ends_with(key);
}

// Run on fresh detector frames so a round trip never blocks preview delivery.
class PreviewLightRetest {
    using Clock = std::chrono::steady_clock;
    enum class Phase { Waiting, Baseline, Boosted, Returned, Done };
    Phase phase = Phase::Waiting;
    Clock::time_point started{};
    int slot = -1, before = 0, boosted = 0;
    std::array<int,5> readings{};
    int count = 0;
    bool interrupted = false;

public:
    bool Finished() const { return phase == Phase::Done; }
    bool Running() const { return phase != Phase::Waiting && !Finished(); }
    void Interrupt() { if (Running()) interrupted = true; }

    // True consumes this observation, including the final rollback frame.
    bool Feed(CameraProfile& profile, std::optional<bool> manual, float luma, Clock::time_point now,
              const std::function<bool(const AutoLightSetting&,bool)>& check,
              const std::function<bool(const AutoLightSetting&,bool)>& change,
              const std::function<bool(const CameraProfile&)>& save) {
        if (Finished()) return false;
        if (!Running()) {
            if (!manual || !profile.Active() || profile.HasLight(*manual) || luma < 15 || luma >= 50)
                return false;
            for (int i=0; i<static_cast<int>(profile.lights.size()); ++i) {
                const auto& s = profile.lights[i];
                if (s.manual != int(*manual) || profile.deviations[i+2] != 3 || !s.Verified() ||
                    luma+s.boosted-s.before > 120) continue;
                // A pair cannot isolate which disabled component responded.
                if (s.control == AutoLightControl::Combined) continue;
                slot = i;
                break;
            }
            if (slot < 0) return false;
            phase = Phase::Baseline;
            started = now;
            FACELOGIN_INFO(L"Preview retest slot=%d manual=%d started",slot,*manual);
        }
        const auto& s = profile.lights[slot];
        auto abort = [&](const wchar_t* reason) {
            const bool restored = phase != Phase::Boosted || change(s,false);
            FACELOGIN_INFO(L"Preview retest slot=%d stopped=%s restored=%d",slot,reason,restored);
            phase = Phase::Done;
            return true;
        };
        if (interrupted || !manual || s.manual != int(*manual)) return abort(L"interrupted or mode changed");
        if (luma < 0 || !std::isfinite(luma)) return abort(L"face lost");
        const auto elapsed = now - started;
        if (elapsed > std::chrono::seconds(3)) return abort(L"timeout");
        if (phase != Phase::Baseline && elapsed < std::chrono::milliseconds(700)) return true;
        readings[count++ % readings.size()] = static_cast<int>(std::lround(luma));
        if (count < static_cast<int>(readings.size())) return true;
        auto sorted = readings;
        std::sort(sorted.begin(),sorted.end());
        if (sorted.back()-sorted.front() > 8) return true;
        const int value = sorted[2];
        if (!check(s,phase == Phase::Boosted)) return abort(L"readback");
        if (phase == Phase::Baseline) {
            before = value;
            if (before < 15 || before >= 50 || before+s.boosted-s.before > 120)
                return abort(L"baseline");
            if (!change(s,true)) return abort(L"write");
            phase = Phase::Boosted;
        } else if (phase == Phase::Boosted) {
            boosted = value;
            if (!change(s,false)) return abort(L"rollback");
            phase = Phase::Returned;
        } else {
            const bool effective = boosted <= 120 &&
                ClassifyResponse(before,boosted,value,1) == Response::Effective;
            bool saved = false;
            if (effective) {
                auto recovered = profile;
                recovered.deviations[slot+2] = 0;
                if ((saved = save(recovered))) profile = recovered;
            }
            FACELOGIN_INFO(L"Preview retest slot=%d before=%d boosted=%d returned=%d effective=%d saved=%d",
                           slot,before,boosted,value,effective,saved);
            phase = Phase::Done;
        }
        started = now;
        count = 0;
        return true;
    }
};

} // namespace facelogin
