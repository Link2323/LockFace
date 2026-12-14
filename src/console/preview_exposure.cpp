#include "preview_exposure.h"
#include "preview_light.h"

#include <utility>

namespace facelogin {
namespace {
constexpr std::chrono::seconds kExposureWatchInterval(3);
constexpr std::chrono::seconds kExposureTuneCooldown(10);
} // namespace

PreviewExposure::PreviewExposure(WebcamCaptureDS& camera, std::wstring statePath)
    : m_camera(camera), m_recordBase(statePath), m_statePath(TunePath(statePath)) {
    CameraProfile profile;
    if (LoadProfile(statePath,profile) && profile.Active() && MatchesControls(camera,profile))
        m_profile = profile;
    m_canRetest = m_profile && m_profile->NeedsReview() && SeparatePreviewRecord(*m_profile,statePath);
}

PreviewExposure::PreviewExposure(WebcamCaptureDS& camera, const CameraProfile& profile)
    : m_camera(camera) {
    if (profile.Active() && MatchesControls(camera,profile)) m_profile = profile;
}

GainTuneConfig PreviewExposure::TuneConfig() {
    GainTuneConfig config;
    ConfigureTune(BuildSensorKnobs(), config);
    config.previewLight = true;
    config.persistPath = m_statePath;
    config.recovery = &m_recovery;
    return config;
}

void PreviewExposure::Begin() {
    m_replay = ReplayExposureState(BuildSensorKnobs(), m_statePath);
}

void PreviewExposure::Prepare(OnnxDetector& detector, int rotation) {
    m_recovery = {};
    auto config = TuneConfig();
    // No pre-replay measurement exists to prove an early response. Model
    // loading absorbs some or all of this existing driver settle interval.
    while (m_replay.wrote && std::chrono::steady_clock::now() - m_replay.startedAt <
                                std::chrono::milliseconds(config.settleMs)) {
        FrameImage discard;
        m_camera.GrabFrame(discard);
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    const auto grab = [this](FrameImage& frame, unsigned long long& sequence) {
        return m_camera.GrabFrame(frame, &sequence);
    };
    const auto running = [] { return false; };
    auto knobs = BuildSensorKnobs();
    bool handled = false;
    bool manual{};
    const bool modeKnown = knobs.exposureIsManual(manual);
    FACELOGIN_INFO(L"Preview exposure profile=%d manual=%d autoLight=%d manualLight=%d review=%d",
                   !!m_profile,modeKnown ? int(manual) : -1,m_profile && m_profile->HasLight(false),
                   m_profile && m_profile->HasLight(true),m_profile && m_profile->NeedsReview());
    if (knobs.changeAutoLight && modeKnown && knobs.profile->HasLight(manual)) {
        m_quickChecks = 2;
        FrameImage frame;
        unsigned long long sequence{};
        if (grab(frame,sequence)) {
            RotateFrame(frame,rotation);
            if (const auto face = detector.DetectLargestFace(frame)) {
                const float luma = FaceBoxLuma(frame,*face);
                config.backlit = BacklitFace(frame,luma);
                handled = AdjustLight(luma,sequence,detector,rotation,config,running);
            }
        }
        // Let the frame thread retry a missing face with a fresh baseline.
        if (!handled && !knobs.manualFallback) handled = true;
    }
    if (!handled) TuneFaceExposure(knobs,grab,detector,running,rotation,config);
    m_lastTune = std::chrono::steady_clock::now();
    m_lastWatch = m_lastTune;
    m_pendingLuma = -1.0f;
}

bool PreviewExposure::AdjustLight(float luma, unsigned long long sequence, OnnxDetector& detector,
                                  int rotation, const GainTuneConfig& cfg,
                                  const std::function<bool()>& paused) {
    if (luma < 0 || luma >= cfg.minFaceLuma) return false;
    if (m_lightHeld) return true;
    bool haveSequence = true;
    auto measure = [&](float& value) {
        return detail::GrabMeasure(
            [this](FrameImage& f, unsigned long long& s) { return m_camera.GrabFrame(f,&s); },
            detector,paused,rotation,cfg,sequence,haveSequence,value);
    };
    const auto result = TryPreviewLight(luma,BuildSensorKnobs(),cfg,measure,paused,m_excluded);
    return result != PreviewLightResult::Unavailable || m_excluded != 0;
}

SensorKnobs PreviewExposure::BuildSensorKnobs() {
    SensorKnobs knobs;
    knobs.exposureRange = [this](long& mn, long& mx, long& st) {
        return m_camera.GetExposureRange(&mn, &mx, &st);
    };
    knobs.exposureGet = [this](long& v) { return m_camera.GetExposure(&v); };
    knobs.exposureSet = [this](long v) { return m_camera.SetExposure(v); };
    knobs.exposureSetAuto = [this](long v) { return m_camera.SetExposure(v, false); };
    knobs.exposureIsManual = [this](bool& manual) {
        long value = 0;
        return m_camera.GetExposure(&value, &manual);
    };
    knobs.gainRange = [this](long& mn, long& mx, long& st) {
        return m_camera.GetGainRange(&mn, &mx, &st);
    };
    knobs.gainGet = [this](long& v) { return m_camera.GetGain(&v); };
    knobs.gainSet = [this](long v) { return m_camera.SetGain(v); };
    if (m_profile && m_profile->Active()) {
        ApplyProfile(knobs,*m_profile,[this](const AutoLightSetting& s,bool enable) {
            if (!m_camera.ChangeAutoLight(s,enable)) return false;
            m_lightHeld = enable;
            return true;
        });
        knobs.responseObserved = [this](MeasuredControl control, bool responded) {
            if (m_profile->Observe(control,responded)) SaveProfile(m_recordBase,*m_profile);
        };
    }
    return knobs;
}

void PreviewExposure::Observe(const FrameImage& frame,
                              const OnnxDetector::Detection* det,
                              unsigned long long frameSequence, OnnxDetector& detector, int rotation,
                              const std::function<bool()>& paused) {
    // A capture in flight must see one stable capture domain — never move the
    // sensor between its PAD/embedding frames.
    if (paused()) {
        m_retest.Interrupt();
        return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (m_canRetest && !m_retest.Finished() &&
        (m_retest.Running() || (!m_lightHeld && det && now-m_lastTune >= std::chrono::milliseconds(750)))) {
        long exposure{};
        bool manual{};
        std::optional<bool> mode;
        if (m_camera.GetExposure(&exposure,&manual)) mode = manual;
        if (m_retest.Feed(*m_profile,mode,det ? FaceBoxLuma(frame,*det) : -1.f,now,
                [this,&paused](const AutoLightSetting& s,bool enabled) {
                    return !paused() && m_camera.CheckLight(s,enabled);
                },
                [this,&paused](const AutoLightSetting& s,bool enable) {
                    return (!enable || !paused()) && m_camera.ChangeAutoLight(s,enable);
                },
                [this,&paused](const CameraProfile& recovered) {
                    return !paused() && SaveProfile(m_recordBase,recovered);
                })) {
            m_lastWatch = now;
            if (m_retest.Finished() && mode && m_profile->HasLight(*mode)) {
                m_excluded = 0;
                m_quickChecks = 2;
            }
            return;
        }
    }
    const bool quick = m_quickChecks > 0;
    if (now - m_lastWatch < (quick ? std::chrono::milliseconds(750) : kExposureWatchInterval)) return;
    if (quick) {
        --m_quickChecks;
        FACELOGIN_INFO(L"Preview check luma=%.1f held=%d remaining=%d",
                       det ? FaceBoxLuma(frame,*det) : -1.f,m_lightHeld,m_quickChecks);
        if (!det) return;
    } else {
        m_excluded = 0;
    }
    m_lastWatch = now;
    auto cfg = TuneConfig();
    if (det && m_recovery.pending) {
        const float luma = FaceBoxLuma(frame, *det);
        if (luma >= cfg.minFaceLuma && luma <= cfg.maxFaceLuma) {
            // Retry on the watch cadence, independently of identity/PAD and
            // the write cooldown. A failed check never refreshes the cache.
            m_recovery.attempted = false;
            ConfirmPendingFaceTune(BuildSensorKnobs(),
                [this](FrameImage& f, unsigned long long& s) { return m_camera.GrabFrame(f, &s); },
                detector, paused,
                rotation, frameSequence, cfg);
            return;
        }
    }
    if (!quick && now - m_lastTune < kExposureTuneCooldown) return;
    if (PreferAutoExposureWithoutGain(BuildSensorKnobs())) {
        m_pendingLuma = -1.0f;
        return;
    }
    if (!det) {
        if (m_lightHeld) return;
        m_pendingLuma = -1.0f;
        if (!IsSceneWhiteout(frame) && !IsSceneBright(frame) &&
            !IsSceneDark(frame, cfg)) return;
        m_lastTune = now;
        TuneFaceExposure(BuildSensorKnobs(),
                         [this](FrameImage& f, unsigned long long& s) {
                             return m_camera.GrabFrame(f, &s);
                         }, detector,
                         paused,
                         rotation, cfg);
        return;
    }
    const float luma = FaceBoxLuma(frame, *det);
    const bool outOfBand =
        luma >= 0.0f && (luma < cfg.minFaceLuma || luma > cfg.maxFaceLuma ||
                        detail::CanShortenExposure(luma, BuildSensorKnobs(), cfg));
    if (!outOfBand) {
        m_pendingLuma = -1.0f;
        return;
    }
    // Two consecutive out-of-band cycles (3 s apart): single readings jitter
    // with face fill ratio, and one spurious hit must not move the sensor.
    if (quick) {
        // Fast retries only apply to verified light controls.
        if (luma < cfg.minFaceLuma) {
            cfg.backlit = BacklitFace(frame,luma);
            AdjustLight(luma,frameSequence,detector,rotation,cfg,paused);
            m_lastWatch = std::chrono::steady_clock::now();
            return;
        }
        if (!m_lightHeld || luma <= cfg.maxFaceLuma) return;
    } else if (m_pendingLuma < 0.0f ||
               std::fabs(luma - m_pendingLuma) > 40.0f) {
        m_pendingLuma = luma;
        return;
    }
    m_pendingLuma = -1.0f;
    m_lastTune = now;
    FACELOGIN_INFO(L"Preview exposure watch: face luma %.0f (band %.0f–%.0f), correction/shortening "
                   L"— re-tuning",
                   luma, cfg.minFaceLuma, cfg.maxFaceLuma);
    // Runs inline on the frame thread: the preview image pauses for the tune
    // budget (hundreds of ms) once per drift event — invisible next to a
    // washed-out preview. The trigger luma is this frame's; the tune grabs
    // its own fresh settle frames.
    cfg.backlit = BacklitFace(frame,luma);
    if (AdjustLight(luma,frameSequence,detector,rotation,cfg,paused)) {
        if (!m_lightHeld) m_quickChecks = 2;
        m_lastWatch = std::chrono::steady_clock::now();
        return;
    }
    TuneFaceExposure(luma, BuildSensorKnobs(),
                     [this](FrameImage& f, unsigned long long& s) {
                         return m_camera.GrabFrame(f, &s);
                     },
                     detector, paused,
                     rotation, cfg);
}

} // namespace facelogin
