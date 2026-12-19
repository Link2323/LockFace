#include "auth_pipeline.h"
#include "auth_frame_preparation.h"
#include "../common/logger.h"
#include "../vision/exposure_warmup.h"
#include "../vision/face_align.h"

#include <algorithm>
#include <cmath>
#include <future>
#include <thread>
#include <utility>

namespace facelogin {

namespace {
// Owns both the asynchronous job and its frame. Destroying the future joins
// before the frame is destroyed, including cancellation and exception exits.
class WarmupDetection {
public:
    explicit WarmupDetection(OnnxDetector& detector) : m_detector(detector) {}
    WarmupDetection(const WarmupDetection&) = delete;
    WarmupDetection& operator=(const WarmupDetection&) = delete;

    bool Pending() const { return m_future.valid(); }

    void Poll(AuthFrame& seed) {
        if (Pending() && m_future.wait_for(std::chrono::seconds(0)) == std::future_status::ready)
            Finish(seed);
    }

    void Start(const FrameImage& frame, unsigned long long sequence, int rotation,
               OnnxRecognizer* speculative = nullptr) {
        m_frame = frame;
        RotateFrame(m_frame, rotation);
        m_sequence = sequence;
        m_grabWall = std::chrono::steady_clock::now();
        m_future = std::async(std::launch::async, [this, speculative] {
            auto det = m_detector.DetectLargestFace(m_frame);
            if (speculative && det) {
                const GainTuneConfig bounds;
                const float luma = FaceBoxLuma(m_frame, *det);
                if (luma >= bounds.minFaceLuma && luma <= bounds.maxFaceLuma)
                    m_embedding = speculative->ComputeEmbedding(m_frame, det->kps, &m_preNorm);
            }
            return det;
        });
    }

    void Finish(AuthFrame& seed) {
        if (!Pending()) return;
        auto detection = m_future.get();
        seed = AuthFrame{true, std::move(m_frame), m_sequence,
                         std::move(detection), m_grabWall, std::move(m_embedding), m_preNorm};
        m_embedding.clear();
        m_preNorm = 0;
    }

private:
    OnnxDetector& m_detector;
    FrameImage m_frame;
    std::vector<float> m_embedding;
    float m_preNorm = 0;
    unsigned long long m_sequence = 0;
    std::chrono::steady_clock::time_point m_grabWall{};
    // Must be last: its destructor waits before any captured state is released.
    std::future<std::optional<OnnxDetector::Detection>> m_future;
};
} // namespace

// The caller owns the deadline and result. All sensor calls stay on its
// camera/COM thread; only detection runs asynchronously. Every exit joins
// the pending detection before its input frame or detector can be released.
bool AuthPipeline::PrepareFrames(PreparedAuthFrames& prepared,
                                 const SensorKnobs& sensorKnobs,
                                 const std::function<bool()>& interrupted,
                                 const decltype(AuthPipelineCallbacks::grabFrame)& grabFrame) {
    // Pre-run SCRFD during exposure warmup: the warmup loop only consumes
    // mean luma, so an async thread can detect the newest sample for
    // free. When the gate opens, a frame + detection from warmup seeds the
    // prefetch slot, removing the first serial grab+detect from the
    // critical path. The seed is a real, distinct, rotated camera frame
    // and the first counted frame has no pacing anchor yet, so no
    // invariant is touched. Seeds older than 400 ms (slow dark-room
    // convergence) are discarded and the loop grabs fresh exactly like
    // the legacy behavior.
    constexpr double kSeedMaxAgeMs = 400.0;
    constexpr float kSeedFaceLumaDrift = 10.0f;
    auto& seed = prepared.seed;
    WarmupDetection detection(m_detector);

    // Keep the current image until recognition shows a need for correction.
    // A mode query only controls reuse of the preceding warmup detection.
    bool manualExposure = false;
    const bool driverOwned = !m_config.exposureControl;
    const bool stableSeedMode = driverOwned || (sensorKnobs.exposureIsManual &&
        sensorKnobs.exposureIsManual(manualExposure));

    // Let auto-exposure settle before the first PAD frame. Adaptive gate
    // (see exposure_warmup.h): sample the mean luma of distinct frames
    // and proceed once a 2-sample window is stable, or at the 10-sample
    // cap. A settled scene opens the gate after two distinct frames —
    // already stricter than the legacy 3-iteration discard, which usually
    // completed before the camera's first frame — while slow-converging
    // scenes (cold start, dark room) wait for real stability instead of
    // proceeding with under-exposed frames. Failed grabs and duplicate
    // buffered frames (same frame sequence) don't count as samples;
    // maxAttempts bounds a dead camera. Mean luma is rotation-invariant,
    // so warmup frames skip RotateFrame. The 10 ms poll pace keeps the
    // alignment waste to a fresh 30 fps frame at ~5 ms average.
    const ExposureWarmupConfig warmupConfig;
    ExposureWarmup warmup(warmupConfig);
    const auto warmupStart = std::chrono::steady_clock::now();
    unsigned long long lastSeq = 0;
    bool haveLastSeq = false;
    double firstFrameMs = -1;
    bool reused = false;
    for (int attempts = 0; attempts < warmupConfig.maxAttempts; ++attempts) {
        if (interrupted()) {
            return false;
        }
        FrameImage warmFrame;
        unsigned long long seq = 0;
        if (!grabFrame(warmFrame, seq) || (haveLastSeq && seq <= lastSeq)) {
            std::this_thread::sleep_for(std::chrono::milliseconds(10));
            continue;
        }
        if (!haveLastSeq)
            firstFrameMs = std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - warmupStart).count();
        const auto previousWarmSeq = lastSeq;
        const bool hadPreviousWarm = haveLastSeq;
        haveLastSeq = true;
        lastSeq = seq;
        detection.Poll(seed);
        const bool gateOpened = warmup.Feed(MeanLuma(warmFrame));
        // Validate even an in-flight speculative result against the latest frame.
        if (driverOwned && gateOpened) detection.Finish(seed);
        // A completed detection from the preceding sample already belongs
        // to this stable two-frame window. Keep it when the exposure mode
        // is known and face luma agrees, rather than start another
        // detection and move the first
        // counted frame's pacing anchor forward by one camera period.
        // An unstable/capped window, missing face or older
        // sample keeps the original latest/pending detection path.
        bool reuseCompleted = gateOpened && warmup.Settled() &&
            stableSeedMode && hadPreviousWarm &&
            seed.valid && seed.det && seed.seq == previousWarmSeq &&
            std::chrono::duration<double, std::milli>(
                std::chrono::steady_clock::now() - seed.grabWall).count() <= kSeedMaxAgeMs;
        if (reuseCompleted) {
            FrameImage latest = warmFrame;
            RotateFrame(latest, m_config.cameraRotation);
            const GainTuneConfig bounds;
            const float olderLuma = FaceBoxLuma(seed.frame, *seed.det);
            const float latestLuma = FaceBoxLuma(latest, *seed.det);
            reuseCompleted = olderLuma >= bounds.minFaceLuma &&
                olderLuma <= bounds.maxFaceLuma &&
                latestLuma >= bounds.minFaceLuma &&
                latestLuma <= bounds.maxFaceLuma &&
                std::fabs(latestLuma - olderLuma) <= kSeedFaceLumaDrift;
        }
        if (!detection.Pending() && !reuseCompleted)
            detection.Start(warmFrame, seq, m_config.cameraRotation,
                            driverOwned && !hadPreviousWarm ? &m_recognizer : nullptr);
        if (gateOpened) {
            reused = reuseCompleted;
            break;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    FACELOGIN_INFO(L"Exposure warmup: %d samples, %.0f ms%s",
                   warmup.Samples(),
                   std::chrono::duration<double, std::milli>(
                       std::chrono::steady_clock::now() - warmupStart).count(),
                   warmup.Settled() ? L" — stable" : L" — cap reached, proceeding");

    detection.Finish(seed);
    if (interrupted()) return false;
    if (seed.valid && std::chrono::duration<double, std::milli>(
                          std::chrono::steady_clock::now() - seed.grabWall).count()
                          > kSeedMaxAgeMs) {
        seed = AuthFrame{};                      // stale seed: grab fresh like the legacy loop
    }

    // Preserve fresh-frame warmup even when the driver owns all controls.
    if (driverOwned) {
        if (!warmup.Settled()) seed = AuthFrame{};
        FACELOGIN_INFO(L"Driver exposure: firstFrame=%.0f ms reused=%d embeddingReady=%d",
                       firstFrameMs, reused && seed.valid, !seed.embedding.empty());
        return true;
    }

    // Defer both cached writes and V3 until the pre-count quality gate.
    auto& tuneCfg = prepared.tuneConfig;
    ConfigureTune(sensorKnobs, tuneCfg);
    tuneCfg.persistPath = m_config.tuneStatePath;
    if (!tuneCfg.persistPath.empty()) tuneCfg.recovery = &prepared.tuneRecovery;
    tuneCfg.writes = &prepared.tuneWrites;
    if (seed.valid && seed.det)
        prepared.triggerFaceLuma = FaceBoxLuma(seed.frame, *seed.det);
    return true;
}

} // namespace facelogin
