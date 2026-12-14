#include "camera_calibration.h"

namespace facelogin {
using namespace std::chrono_literals;

const wchar_t* CameraCalibration::LightName(AutoLightControl control) {
    switch (control) {
    case AutoLightControl::Brightness: return L"brightness";
    case AutoLightControl::Backlight: return L"backlight";
    case AutoLightControl::Gain: return L"gain";
    case AutoLightControl::Combined: return L"backlight+brightness";
    default: return L"none";
    }
}

bool CameraCalibration::CheckSource() {
    if (done) return false;
    const auto age = sourceAge_();
    const auto elapsed = now_()-begun_;
    if (connected_() && (age < 0 ? elapsed < 5s : age < 1000)) return true;
    stalled = true;
    FACELOGIN_WARN(L"Calibration source stopped stage=%d sourceAgeMs=%lld",stage.load(),age);
    Abort();
    return false;
}

void CameraCalibration::Enter(int next, int direction) {
    direction_ = direction;
    before_ = next ? profile.samples[next-1].luma : 0;
    if (next == 4 && !haveGain_) before_ = profile.samples[1].luma;
    gate_.emplace(cfg_,static_cast<float>(before_),direction);
    start_ = now_();
    frames_ = 0;
    motion_ = {};
    minNose_ = 2;
    maxNose_ = -2;
    stage = next;
}

bool CameraCalibration::Start() {
    auto& e = profile.exposureRange;
    auto& g = profile.gainRange;
    if (!exposure_.get(&originalE_,&manualE_) ||
        !exposure_.range(&e.low,&e.high,&e.step) ||
        !e.Contains(originalE_) || e.high == e.low) return false;
    haveGain_ = gain_.get(&originalG_,&manualG_);
    if (!gain_.range(&g.low,&g.high,&g.step)) {
        g = {};
        if (haveGain_) return false;
        profile.gain = Response::Unsupported;
    } else if (!haveGain_ || !g.Contains(originalG_) || g.high == g.low) return false;
    touched_ = true;
    autoSet_ = !manualE_ || exposure_.set(originalE_,false);
    Enter(0);
    return true;
}

void CameraCalibration::Finish(bool ok) {
    if (done) return;
    motion_ = {};
    if (touched_ && connected_()) {
        const bool lightOk = !lightOn_ || changeLight_(trial_,false);
        bool gainOk = !haveGain_ || gain_.set(originalG_,manualG_);
        bool exposureOk = exposure_.set(originalE_,manualE_);
        if (!lightOk || !gainOk || !exposureOk) {
            FACELOGIN_ERROR(L"Camera calibration could not restore original controls");
            ok = false;
        }
    } else ok = false;
    // An interrupted manual step may have a response timestamp but no
    // settled sample. Only publish complete measurements.
    for (auto& sample : profile.samples) if (!sample.settledMs) sample = {};
    FACELOGIN_INFO(L"Calibration finished stage=%d ok=%d skip=%d stalled=%d totalMs=%lld",
        stage.load(),ok,skip.load(),stalled,
        std::chrono::duration_cast<std::chrono::milliseconds>(now_()-begun_).count());
    success = ok;
    done = true;
}

void CameraCalibration::Abort() { Finish(false); }

bool CameraCalibration::TryLight(bool manual, int baseline) {
    const int first = manual ? profile.manualStart : 0;
    const int end = manual ? static_cast<int>(profile.lights.size()) : profile.manualStart;
    nextLight_ = std::max(nextLight_,first);
    // In good lighting leave room for the full motion sequence. In dim
    // lighting, collect independent AE evidence before risking loss of face.
    const auto reserve = !manual ? (baseline < 50 ? 4s : 7500ms) :
        profile.exposure == Response::Effective ? 4500ms : 0ms;
    while (nextLight_ < end && deadline_-now_() >= reserve+600ms) {
        const int i = nextLight_++;
        AutoLightSetting s;
        s.control = profile.controls[i];
        s.manual = manual;
        s.before = baseline;
        if (s.control == AutoLightControl::Combined) {
            const auto& a = profile.lights[first];
            const auto& b = profile.lights[first+1];
            if (!a.Verified() || !b.Verified() || a.boosted >= 50 || b.boosted >= 50) continue;
            s.range = a.range;
            s.baseline = a.baseline;
            s.target = a.target;
            s.secondRange = b.range;
            s.secondBaseline = b.baseline;
            s.secondTarget = b.target;
        } else {
            if (!readLight_(s.control,s.range,s.baseline)) {
                profile.lights[i].result = Response::Unsupported;
                continue;
            }
            if (!s.range.Contains(s.baseline) || s.baseline >= s.range.high) continue;
            const auto steps = (static_cast<long long>(s.range.high)-s.baseline)/s.range.step;
            if (!steps) continue;
            s.target = static_cast<long>(s.baseline + (s.control == AutoLightControl::Gain ?
                std::max(1LL,steps/4) : steps)*s.range.step);
        }
        if (!changeLight_(s,true)) continue;
        trial_ = s;
        lightProgress = i == first ? 1 : 3;
        lightOn_ = true;
        frames_ = 0;
        start_ = now_();
        gate_.emplace(cfg_,static_cast<float>(baseline),1);
        return true;
    }
    return false;
}

void CameraCalibration::MeasureLight(int luma) {
    long shutter{}, gain{};
    bool manual{}, gainManual{};
    auto matches = [&](AutoLightControl c, ControlRange expected, long target, long base) {
        ControlRange range;
        long value{};
        return readLight_(c,range,value) && range == expected && value == (lightOn_ ? target : base);
    };
    const bool pair = trial_.control == AutoLightControl::Combined;
    if (!exposure_.get(&shutter,&manual) || int(manual) != trial_.manual ||
        (manual && (shutter != fixedE_ || (haveGain_ &&
            (!gain_.get(&gain,&gainManual) || !gainManual || gain != fixedG_)))) ||
        !matches(pair ? AutoLightControl::Backlight : trial_.control,trial_.range,trial_.target,trial_.baseline) ||
        (pair && !matches(AutoLightControl::Brightness,trial_.secondRange,trial_.secondTarget,trial_.secondBaseline))) {
        FACELOGIN_WARN(L"Calibration readback mismatch control=%s enabled=%d",LightName(trial_.control),lightOn_);
        return Abort();
    }
    if (lightOn_) {
        trial_.boosted = luma;
        if (!changeLight_(trial_,false)) return Abort();
        lightOn_ = false;
        ++lightProgress;
        start_ = now_();
        gate_.emplace(cfg_,static_cast<float>(luma),-1);
        return;
    }
    trial_.returned = luma;
    if (std::abs(luma-trial_.before) > 5) {
        FACELOGIN_WARN(L"Calibration baseline drift control=%s before=%d returned=%d limit=5",
            LightName(trial_.control),trial_.before,luma);
        return Abort();
    }
    trial_.result = ClassifyResponse(trial_.before,trial_.boosted,luma,1);
    profile.lights[nextLight_-1] = trial_;
    trial_ = {};
    if (!TryLight(manual,luma) && !Advance()) Finish(profile.HasLight(false) || profile.HasLight(true));
}

bool CameraCalibration::Advance() {
    const auto& e = profile.exposureRange;
    const auto& g = profile.gainRange;
    const auto& s = profile.samples;
    switch (stage.load()) {
    case 0: {
        bool manual{};
        if (!exposure_.get(&fixedE_,&manual) || !e.Contains(fixedE_)) return false;
        profile.automatic = autoSet_ && !manual && s[0].luma >= 50 && s[0].luma <= 120
            ? Response::Effective : Response::Unknown;
        if (!nextLight_ && autoSet_ && !manual && s[0].luma <= 120 &&
            TryLight(false,s[0].luma)) return true;
        if (!exposure_.set(fixedE_,true)) return false;
        if (haveGain_ && (!gain_.get(&fixedG_,nullptr) || !g.Contains(fixedG_) ||
            !gain_.set(fixedG_,true))) return false;
        Enter(1);
        return true;
    }
    case 1:
        if (haveGain_) {
            auto span = static_cast<long long>(g.high)-g.low;
            auto move = std::max(1LL,span/g.step/4)*g.step;
            alternateG_ = static_cast<long>(fixedG_ + (fixedG_+move <= g.high ? move : -move));
            if (!g.Contains(alternateG_) || !gain_.set(alternateG_,true)) return false;
            Enter(2,alternateG_ > fixedG_ ? 1 : -1);
            return true;
        }
        break;
    case 2:
        if (!gain_.set(fixedG_,true)) return false;
        Enter(3,-direction_);
        return true;
    case 3:
        profile.gain = ClassifyResponse(s[1].luma,s[2].luma,s[3].luma,-direction_);
        if (std::abs(s[1].luma-s[3].luma) > 5) return false;
        break;
    case 4:
        if (!exposure_.set(fixedE_,true)) return false;
        Enter(5,-direction_);
        return true;
    case 5:
        profile.exposure = ClassifyResponse(s[haveGain_ ? 3 : 1].luma,s[4].luma,
                                             s[5].luma,-direction_);
        if (std::abs(s[haveGain_ ? 3 : 1].luma-s[5].luma) > 5) return false;
        if (s[5].luma <= 120 && TryLight(true,s[5].luma)) return true;
        if (profile.exposure == Response::Unknown && profile.gain != Response::Effective &&
            !profile.HasLight(false) && !profile.HasLight(true)) return false;
        if (profile.exposure != Response::Effective || e.step != 1 ||
            !e.Contains(-4) || !e.Contains(-3) || !exposure_.set(-4,true)) {
            Finish(true);
            return true;
        }
        Enter(6);
        return true;
    default: {
        const int i = stage.load();
        if (!MotionVerified(s[6],s[i])) {
            Finish(true);
            return true;
        }
        profile.cap = i-10;
        if (i == 8 || !e.Contains(i-9) || !exposure_.set(i-9,true)) Finish(true);
        else Enter(i+1);
        return true;
    }
    }
    const bool up = fixedE_ == e.low || (s[1].luma < 95 && fixedE_ < e.high);
    alternateE_ = fixedE_ + (up ? e.step : -e.step);
    if (!e.Contains(alternateE_) || !exposure_.set(alternateE_,true)) return false;
    Enter(4,up ? 1 : -1);
    return true;
}

void CameraCalibration::Feed(const FrameImage& frame, const OnnxDetector::Detection* det) {
    if (!CheckSource()) return;
    auto now = now_();
    int i = stage.load();
    if (last_ != Clock::time_point{} && now-last_ >= 200ms) {
        FACELOGIN_INFO(L"Calibration processing gap stage=%d gapMs=%lld sourceAgeMs=%lld",i,
            std::chrono::duration_cast<std::chrono::milliseconds>(now-last_).count(),sourceAge_());
        // Do not count a gap as stable time or as motion evidence.
        if (i >= 6) Enter(i);
        else gate_.emplace(cfg_,0.f,0);
    }
    const bool partial = profile.HasLight(false) || profile.HasLight(true) ||
        profile.gain == Response::Effective || profile.exposure == Response::Effective;
    if (skip || now >= deadline_) {
        FACELOGIN_INFO(L"Calibration limit stage=%d skip=%d partial=%d",i,skip.load(),partial);
        Finish(i >= 6 || (!skip && partial));
        return;
    }
    last_ = now;
    if (det) lastFace_ = now;
    if (i < 0) {
        // A stale manual setting may hide the face completely. Allow AE to
        // recover detection before requiring a face for any manual probe.
        if (!Start()) Abort();
        return;
    }
    if (!det) {
        // Exposure transitions can briefly hide the face. Never compare
        // through a gap or use it as motion evidence.
        if (i >= 6) return Finish(true);
        if (i == 0 && lastFace_ == Clock::time_point{}) return;
        if (now-lastFace_ > 400ms) {
            FACELOGIN_INFO(L"Calibration lost face stage=%d partial=%d sourceAgeMs=%lld",i,partial,sourceAge_());
            return Finish(partial);
        }
        gate_.emplace(cfg_,0.f,0);
        return;
    }
    auto& s = profile.samples[i];
    const int ms = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(now-start_).count());
    float luma = FaceBoxLuma(frame,*det);
    if (trial_.Enabled()) {
        if (ms > 2000) {
            FACELOGIN_WARN(L"Calibration settle timeout control=%s enabled=%d waitMs=%d",
                LightName(trial_.control),lightOn_,ms);
            if (lightOn_ && !changeLight_(trial_,false))
                return Abort();
            lightOn_ = false;
            trial_ = {};
            if (!i) {
                autoSet_ = false;
                if (!Advance()) Finish(partial);
            } else Finish(partial);
            return;
        }
        ++frames_;
        if (lightOn_ && !trial_.responseMs && luma-trial_.before >= 5) trial_.responseMs = ms;
        if (gate_->Feed(luma,ms)) {
            if (lightOn_) {
                trial_.settledMs = ms;
                trial_.fps10 = (frames_-1)*10000/std::max(1,ms);
            }
            FACELOGIN_INFO(L"Calibration stage=%d control=%s enabled=%d boostResponseMs=%d settledMs=%d sourceAgeMs=%lld",
                i,LightName(trial_.control),lightOn_,trial_.responseMs,ms,sourceAge_());
            MeasureLight(static_cast<int>(std::round(luma)));
        }
        return;
    }
    ++frames_;
    if (i >= 6) {
        if (ms < 350) return;
        if (luma < 20 || luma > 220) return Finish(true);
        if (!motion_.frames) {
            width_ = static_cast<int>((det->x2-det->x1)*.8f);
            height_ = static_cast<int>((det->y2-det->y1)*.8f);
            left_ = static_cast<int>((det->x1+det->x2-width_)/2);
            top_ = static_cast<int>((det->y1+det->y2-height_)/2);
        }
        motion_.Add(frame,left_,top_,width_,height_);
        float nose = (det->kps[4]-det->x1)/std::max(1.f,det->x2-det->x1);
        minNose_ = std::min(minNose_,nose);
        maxNose_ = std::max(maxNose_,nose);
        if (ms < 1500) return;
        if (maxNose_-minNose_ >= .06f)
            s.changedFps10 = motion_.updates*10000/(ms-350);
        s.sharpness1000 = static_cast<int>(motion_.Quality()*1000);
    } else {
        if (!s.responseMs && direction_ && (luma-before_)*direction_ >= 5) s.responseMs = ms;
        if (!gate_->Feed(luma,ms)) {
            if (i == 0 && ms >= 2000) {
                autoSet_ = false;
                if (!Advance()) Abort();
            }
            return;
        }
        if (luma < 15 || luma > 225) {
            FACELOGIN_INFO(L"Calibration luma outside measurable range stage=%d luma=%.1f waitMs=%d partial=%d",
                i,luma,ms,partial);
            return Finish(partial);
        }
    }
    bool manual{}, gainManual{};
    if (!exposure_.get(&s.exposure,&manual) ||
        (haveGain_ && !gain_.get(&s.gain,&gainManual))) return Abort();
    if (i && (!manual || s.exposure != (i >= 6 ? i-10 : i == 4 ? alternateE_ : fixedE_) ||
        (haveGain_ && (!gainManual || s.gain != (i == 2 ? alternateG_ : fixedG_))))) return Abort();
    s.luma = static_cast<int>(std::round(luma));
    s.settledMs = ms;
    FACELOGIN_INFO(L"Calibration stage=%d responseMs=%d settledMs=%d sourceAgeMs=%lld",
        i,s.responseMs,ms,sourceAge_());
    s.fps10 = i >= 6 ? motion_.frames*10000/(ms-350) : (frames_-1)*10000/std::max(1,ms);
    if (skip || now_() >= deadline_) return Finish(i >= 6 || (!skip && partial));
    if (!Advance()) Finish(partial);
}
} // namespace facelogin
