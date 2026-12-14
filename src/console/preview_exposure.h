#pragma once

#include "preview_light_retest.h"
#include "../vision/face_gain_tune.h"
#include "../vision/webcam_capture_dshow.h"

namespace facelogin {

// Owns exposure state for one preview session, but never owns the camera or
// detector. Begin/Prepare run before the frame thread starts; Observe runs
// only on that thread. Destroy after the thread joins.
class PreviewExposure {
public:
    PreviewExposure(WebcamCaptureDS& camera, std::wstring statePath);
    // An isolated in-memory calibration for the offline preview probe.
    PreviewExposure(WebcamCaptureDS& camera, const CameraProfile& profile);
    PreviewExposure(const PreviewExposure&) = delete;
    PreviewExposure& operator=(const PreviewExposure&) = delete;

    // Replay before model loading, then use that elapsed time for settling.
    void Begin();
    // Frame thread only.
    bool RecoveredPreview() const {
        return m_retest.Finished() && m_profile && !m_profile->NeedsReview();
    }
    void Prepare(OnnxDetector& detector, int rotation);
    void Observe(const FrameImage& frame, const OnnxDetector::Detection* detection,
                 unsigned long long sequence, OnnxDetector& detector, int rotation,
                 const std::function<bool()>& paused);

private:
    SensorKnobs BuildSensorKnobs();
    GainTuneConfig TuneConfig();
    bool AdjustLight(float luma, unsigned long long sequence, OnnxDetector& detector,
                     int rotation, const GainTuneConfig& cfg, const std::function<bool()>& paused);

    PreviewLightRetest m_retest;
    bool m_canRetest = false;
    unsigned m_excluded = 0;
    int m_quickChecks = 0;
    bool m_lightHeld = false;

    WebcamCaptureDS& m_camera;
    std::wstring m_recordBase, m_statePath;
    std::optional<CameraProfile> m_profile;
    ExposureReplay m_replay;
    FaceTuneRecovery m_recovery;
    std::chrono::steady_clock::time_point m_lastWatch{};
    std::chrono::steady_clock::time_point m_lastTune{};
    float m_pendingLuma = -1.0f;
};

} // namespace facelogin
