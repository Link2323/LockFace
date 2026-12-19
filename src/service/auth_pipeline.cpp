#include "auth_pipeline.h"
#include "auth_frame_preparation.h"
#include "auth_frame_stream.h"

#include "../common/logger.h"
#include "../vision/camera_motion.h"
#include "../vision/face_align.h"
#include "../vision/face_gain_tune.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <future>
#include <thread>
#include <utility>

namespace facelogin {

static double ElapsedMs(std::chrono::steady_clock::time_point start) {
    return std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - start).count();
}

// Pacing between discarded auth frames (no face, bad grab, retry). This is
// the legacy 30 ms grab-loop pace and counts against the shared 5 s auth
// budget; changing it invalidates the measured unlock baselines.
static constexpr auto kDiscardRetryPace = std::chrono::milliseconds(30);
static constexpr auto kCameraStallTimeout = std::chrono::milliseconds(200);
static constexpr wchar_t kCameraInterrupted[] = L"摄像头画面已中断，请检查连接后重试";

bool AuthPipeline::GrabCameraFrame(FrameImage& frame, unsigned long long& sequence) {
    if (m_sourceInterrupted) return false;
    const bool grabbed = m_callbacks.grabFrame(frame, sequence);
    const auto now = std::chrono::steady_clock::now();
    if (grabbed && (!m_haveSourceFrame || sequence > m_lastSourceSequence)) {
        m_haveSourceFrame = true;
        m_lastSourceSequence = sequence;
        m_lastSourceFrameAt = now;
    } else if (m_haveSourceFrame && now - m_lastSourceFrameAt >= kCameraStallTimeout) {
        m_sourceInterrupted = true;
        FACELOGIN_ERROR(L"Camera source stopped supplying fresh frames for 200ms during authentication");
        // Push the explanation before terminal cleanup or pending inference
        // joins, so the selected lock-screen tile can show it immediately.
        m_callbacks.reportStatus(kCameraInterrupted);
        return false;
    }
    return grabbed;
}

// Mean luma over the face bbox — the capture condition that dominates
// identity-match distance (dark chips shift embeddings; the exposure
// governor, face_gain_tune.h, owns keeping this in band). Used for
// exposure recovery, failed-round tune progress and outcome logging.
static float FaceRegionLuma(const FrameImage& frame, const FaceRect& r) {
    return FaceBoxLuma(frame, static_cast<float>(r.left()),
                       static_cast<float>(r.top()),
                       static_cast<float>(r.right()),
                       static_cast<float>(r.bottom()));
}

AuthPipeline::AuthPipeline(OnnxDetector& detector,
                           OnnxRecognizer& recognizer,
                           OnnxAntiSpoof& antiSpoof,
                           AuthPipelineConfig config,
                           AuthPipelineCallbacks callbacks)
    : m_detector(detector),
      m_recognizer(recognizer),
      m_antiSpoof(antiSpoof),
      m_config(config),
      m_callbacks(std::move(callbacks)) {}

// IoU gate between consecutive counted frames: a face that teleports between
// frame N-1 and N breaks the PAD evidence chain (different skin, different
// distance), so the frame is discarded instead of counted.
static bool PositionDiscontinuous(const FaceRect& faceRect, const FaceRect& prevRect) {
    const auto interW = std::max<long>(0,
        std::min(faceRect.right(), prevRect.right()) -
        std::max(faceRect.left(), prevRect.left()) + 1);
    const auto interH = std::max<long>(0,
        std::min(faceRect.bottom(), prevRect.bottom()) -
        std::max(faceRect.top(), prevRect.top()) + 1);
    const double inter = static_cast<double>(interW) * interH;
    const double uni = static_cast<double>(faceRect.width()) * faceRect.height() +
        static_cast<double>(prevRect.width()) * prevRect.height() - inter;
    return uni > 0.0 && inter / uni < 0.35;
}

AuthPipelineResult AuthPipeline::Run() {
    m_haveSourceFrame = false;
    m_sourceInterrupted = false;
    AuthPipelineResult result;
    if (!m_callbacks.grabFrame || !m_callbacks.isCancelled ||
        !m_callbacks.isClientDisconnected || !m_callbacks.reportStatus ||
        !m_callbacks.verifyBinding) {
        result.errorMessage = L"认证组件状态异常，请使用密码登录";
        FACELOGIN_ERROR(L"AuthPipeline callbacks are incomplete");
        return result;
    }
    if (!m_antiSpoof.IsInitialized()) {
        result.errorMessage = L"活体检测模块不可用，请使用密码登录";
        FACELOGIN_ERROR(L"AuthPipeline refused to run without anti-spoof");
        return result;
    }

    const auto localDeadline = ipc::MakeAuthDeadline(m_config.authTimeoutSeconds * 1000);
    const auto authDeadline = m_config.authDeadline == ipc::AuthDeadline{} ||
        localDeadline < m_config.authDeadline ? localDeadline : m_config.authDeadline;
    const auto interrupted = [&]() {
        if (m_callbacks.isCancelled()) {
            result.outcome = AuthOutcome::Cancelled;
            return true;
        }
        if (ipc::RemainingAuthTimeMs(authDeadline) == 0) {
            result.outcome = AuthOutcome::TimedOut;
            return true;
        }
        if (m_sourceInterrupted) {
            result.outcome = AuthOutcome::Failed;
            result.errorMessage = kCameraInterrupted;
            return true;
        }
        return false;
    };
    if (interrupted()) return result;

    try {
        const SensorKnobs& sensorKnobs = m_callbacks.sensorKnobs;
        const auto grabFrame = [this](FrameImage& frame, unsigned long long& sequence) {
            return GrabCameraFrame(frame, sequence);
        };

        PreparedAuthFrames prepared;
        if (!PrepareFrames(prepared, sensorKnobs, interrupted, grabFrame)) {
            PersistFailedRoundTuneProgress(prepared);
            return result;
        }

        m_callbacks.reportStatus(L"正在识别...");
        // No per-round echo of the PAD threshold/check counts here: the
        // active config (threshold included) is logged once per load by
        // LoadConfig, and "need N" appears in the failure line.

        AuthLoopState state{std::chrono::steady_clock::now()};
        state.sensorKnobsWired = m_config.exposureControl &&
            (sensorKnobs.exposureSet || sensorKnobs.gainSet || sensorKnobs.changeAutoLight ||
             sensorKnobs.exposureSetAuto);
        AuthFrameStream frames(m_detector, m_config.cameraRotation, grabFrame, [&] {
            return interrupted() || m_callbacks.isClientDisconnected() ||
                state.timing.WindowExpired(std::chrono::steady_clock::now());
        });

        const auto loopStart = std::chrono::steady_clock::now();
        const AuthLoopStop stop = RunLivenessLoop(state, frames, prepared, sensorKnobs,
                                                  interrupted);
        FACELOGIN_INFO(L"Auth loop ms: wall=%.1f captureAndPace=%.1f detect=%.1f "
                       L"embedding=%.1f verify=%.1f pad=%.1f counted=%d/%d "
                       L"stale=%d noFace=%d embeddingMiss=%d bindingRetry=%d",
                       ElapsedMs(loopStart), frames.WaitMs(), frames.DetectMs(),
                       state.embeddingMs, state.verifyMs, state.padMs, state.totalChecked,
                       AntiSpoofCheckCount(m_config.unlockFrames), frames.StaleFrames(),
                       state.noFace, state.embeddingMisses, state.bindingRetries);
        if (stop == AuthLoopStop::ClientDisconnected) result.outcome = AuthOutcome::Cancelled;
        if (stop == AuthLoopStop::Interrupted || stop == AuthLoopStop::ClientDisconnected) {
            PersistFailedRoundTuneProgress(prepared);
            return result;
        }

        AuthPipelineResult final = ResolveOutcome(stop, state);
        if (final.outcome != AuthOutcome::Succeeded) PersistFailedRoundTuneProgress(prepared);
        return final;
    } catch (const std::exception& e) {
        FACELOGIN_ERROR(L"AuthPipeline threw: %hs", e.what());
        result.errorMessage = L"认证过程异常，请使用密码登录";
        return result;
    }
}

// Per-iteration pre-frame gates: cancellation, disconnect, the 8 s PAD window
// and the 2.5 s empty-scene fast fail. nullopt = keep going.
std::optional<AuthLoopStop> AuthPipeline::CheckLoopGates(
    AuthLoopState& state, const std::function<bool()>& interrupted) {
    if (interrupted()) return AuthLoopStop::Interrupted;
    if (m_callbacks.isClientDisconnected()) {
        FACELOGIN_INFO(L"Client disconnected during anti-spoof — aborting");
        return AuthLoopStop::ClientDisconnected;
    }
    const auto now = std::chrono::steady_clock::now();
    if (state.timing.WindowExpired(now)) return AuthLoopStop::WindowExpired;
    if (state.timing.ShouldFailEmptyScene(now)) {
        FACELOGIN_INFO(L"No face detected within 2.5s — failing fast (empty scene)");
        return AuthLoopStop::EmptyScene;
    }
    return std::nullopt;
}

// The counted-frame anti-spoof loop: PAD inference on frame N overlapped with
// capture+detection of frame N+1, identity bindings on the planned frames.
// Returns how it ended; Interrupted/ClientDisconnected leave the terminal
// outcome to Run (already written by the interrupted lambda).
AuthLoopStop AuthPipeline::RunLivenessLoop(AuthLoopState& state,
                                           AuthFrameStream& frames,
                                           PreparedAuthFrames& prepared,
                                           const SensorKnobs& sensorKnobs,
                                           const std::function<bool()>& interrupted) {
    const int totalChecks = AntiSpoofCheckCount(m_config.unlockFrames);
    AuthFrame next = std::move(prepared.seed);    // warmup SCRFD pre-run seed, if fresh
    std::optional<unsigned long long> discardedThrough;
    while (state.totalChecked < totalChecks) {
        if (const auto stop = CheckLoopGates(state, interrupted)) return *stop;

        if (!next.valid) {
            if (!frames.Grab(next)) {
                if (interrupted()) return AuthLoopStop::Interrupted;
                continue;                       // grab failure: legacy 30 ms pace already served
            }
        }
        AuthFrame cur = std::move(next);
        next = AuthFrame{};

        if (state.totalChecked == 0) {
            if (discardedThrough && cur.seq <= *discardedThrough) {
                std::this_thread::sleep_for(kDiscardRetryPace);
                continue;
            }
            const auto correction = CorrectExposureBeforeFirstCount(
                state, prepared, cur, sensorKnobs, interrupted);
            if (correction == PreCountCorrection::Interrupted)
                return AuthLoopStop::Interrupted;
            if (correction == PreCountCorrection::Corrected) {
                discardedThrough = m_lastSourceSequence;
                continue;
            }
        }
        if (!cur.det) {
            ++state.noFace;
            std::this_thread::sleep_for(kDiscardRetryPace);
            continue;
        }

        const FaceRect faceRect(static_cast<long>(cur.det->x1),
                                static_cast<long>(cur.det->y1),
                                static_cast<long>(cur.det->x2),
                                static_cast<long>(cur.det->y2));
        // Latest observed face luma feeds the failed-round progress rule: a
        // face that appears after a no-face recovery is the only proof the
        // climb reached anything photographable.
        prepared.lastFaceLuma = FaceRegionLuma(cur.frame, faceRect);

        const auto faceNow = std::chrono::steady_clock::now();
        state.timing.OnFaceDetected(faceNow);
        if (state.timing.ShouldFailPersistentAttack(faceNow)) {
            if (state.totalChecked == 0 && state.sawUnknownFace) {
                FACELOGIN_INFO(L"Face present but no enrolled identity matched for 2s — "
                               L"failing fast (unknown face; width=%ld px, face luma=%.0f)",
                               state.retryFaceWidth, state.retryFaceLuma);
            } else {
                FACELOGIN_INFO(L"PAD persistently below threshold for 2s — failing fast (likely attack)");
            }
            return AuthLoopStop::Attack;
        }

        // Strict 5-frame plan: anchor frames are the first bound frame (locks
        // the SID) and the last counted frame (tail anchor), with the
        // counted-3 consensus frame between them — bindings land on counted
        // frames 1/3/5. The 3- and 2-frame tiers bind EVERY counted frame,
        // so the tier's frames carry all bindings (required by the pass
        // condition in ResolveOutcome and by the parent's probe-exchange
        // validator) and the IoU-only path never runs.
        const bool isAnchor = m_config.unlockFrames != 5 || state.bindingCount == 0 ||
                              state.totalChecked == totalChecks - 1;
        const bool isConsensusFrame = state.totalChecked == 2;

        auto scoreFuture = std::async(std::launch::async, [&cur, &faceRect, &state, this] {
            const auto start = std::chrono::steady_clock::now();
            const auto score = m_antiSpoof.Predict(cur.frame, faceRect);
            state.padMs += ElapsedMs(start);
            return score;
        });

        if (isAnchor || isConsensusFrame) {
            switch (AttemptBinding(state, cur, faceRect, scoreFuture)) {
            case BindingDisposition::Bound:
                break;
            case BindingDisposition::Discard:
                if (!state.totalChecked) {
                    state.retryBeforeCount = true;
                    discardedThrough = cur.seq;
                }
                continue;
            case BindingDisposition::RetryTimedOut:
                return AuthLoopStop::IdentityRetryTimedOut;
            case BindingDisposition::Rejected:
                return AuthLoopStop::IdentityRejected;
            }
        } else if (state.havePrevRect &&
                   PositionDiscontinuous(faceRect, state.prevRect)) {
            scoreFuture.get();
            FACELOGIN_WARN(L"Face position discontinuity during anti-spoof — frame skipped");
            std::this_thread::sleep_for(kDiscardRetryPace);
            continue;
        }

        // Advance the pacing anchor to the frame being consumed BEFORE
        // prefetching N+1: the guard for N+1 must measure from frame N,
        // not the stale N-1 anchor. Optimistic update is safe because
        // every path from here that skips counting frame N (invalid PAD
        // score, cancel) terminates the loop outright.
        frames.AdvanceAnchor(cur);

        if (const auto stop = PrefetchNextFrame(state, frames, next, scoreFuture,
                                                totalChecks, interrupted))
            return *stop;
        if (const auto stop = CountPadFrame(state, scoreFuture, faceRect, interrupted))
            return *stop;
    }
    return AuthLoopStop::CountingComplete;
}

// Overlap window: PAD(N) is running while the main thread produces frame
// N+1's capture+detection. The +1 accounts for this frame being counted as
// totalChecked+1; skip prefetch when it would be the last frame. A wasted
// prefetch (this frame later fails on an invalid PAD score) costs CPU only,
// never latency.
std::optional<AuthLoopStop> AuthPipeline::PrefetchNextFrame(
    AuthLoopState& state, AuthFrameStream& frames, AuthFrame& next,
    std::future<float>& scoreFuture, int totalChecks,
    const std::function<bool()>& interrupted) {
    if (state.totalChecked + 1 >= totalChecks) return std::nullopt;
    AuthFrame candidate;
    if (frames.Grab(candidate)) {
        next = std::move(candidate);
    } else if (interrupted()) {
        // Cancellation or timeout must abort before frame N is counted.
        scoreFuture.get();
        return AuthLoopStop::Interrupted;
    }
    // Grab failure: leave the slot empty — frame N still counts, and the
    // next iteration grabs fresh at loop pace.
    return std::nullopt;
}

// Never adjust a sensor once a frame contributes identity or PAD evidence.
// Only a discarded embedding/identity attempt may request a mild correction.
PreCountCorrection AuthPipeline::CorrectExposureBeforeFirstCount(
    AuthLoopState& state, PreparedAuthFrames& prepared, const AuthFrame& cur,
    const SensorKnobs& sensorKnobs, const std::function<bool()>& interrupted) {
    const auto grabFrame = [this](FrameImage& frame, unsigned long long& sequence) {
        return GrabCameraFrame(frame, sequence);
    };
    if (!state.sensorKnobsWired) return PreCountCorrection::NotNeeded;
    auto& cfg = prepared.tuneConfig;
    const float luma = cur.det ? FaceBoxLuma(cur.frame,*cur.det) : -1.f;
    const bool retry = std::exchange(state.retryBeforeCount,false);
    const auto stopped = [&] { return interrupted() || m_callbacks.isClientDisconnected(); };
    if (cur.det) {
        if (luma < 0.f) return PreCountCorrection::NotNeeded;
        if (luma >= cfg.minFaceLuma && luma <= cfg.maxFaceLuma) {
            if (!prepared.tuneRecovery.pending || prepared.tuneRecovery.attempted)
                return PreCountCorrection::NotNeeded;
            state.timing.Suspend(std::chrono::steady_clock::now());
            ConfirmPendingFaceTune(sensorKnobs,grabFrame,m_detector,stopped,
                                   m_config.cameraRotation,cur.seq,cfg);
            state.timing.Resume(std::chrono::steady_clock::now());
            return interrupted() ? PreCountCorrection::Interrupted : PreCountCorrection::Corrected;
        }
        // Even a very dim detected face can bind. Reserve the dark recovery
        // threshold for the tuner after a miss, or a scene without a face.
        if (!state.lateTuneBudget || (!retry && luma < kBrightSceneLuma))
            return PreCountCorrection::NotNeeded;
    } else if (prepared.sceneRecoveryAttempted ||
               !(IsSceneDark(cur.frame,cfg) || IsSceneBright(cur.frame) || IsSceneWhiteout(cur.frame))) {
        return PreCountCorrection::NotNeeded;
    }

    state.timing.Suspend(std::chrono::steady_clock::now());
    FACELOGIN_INFO(L"Pre-count exposure recovery: reason=%s luma=%.1f seq=%llu",
        !cur.det ? L"no face" : retry ? L"binding retry" : L"overexposed",luma,cur.seq);
    bool replayed = false;
    if (!prepared.replayAttempted && !stopped()) {
        prepared.replayAttempted = true;
        const auto replay = ReplayExposureState(sensorKnobs,cfg.persistPath);
        replayed = replay.wrote;
        if (replayed) {
            // Never stack another adjustment on a pre-replay frame. Keep
            // polling the source watchdog within the original auth deadline.
            const auto until = replay.startedAt + std::chrono::milliseconds(cfg.settleMs);
            FrameImage discard;
            unsigned long long seq{};
            while (std::chrono::steady_clock::now() < until && !stopped()) {
                grabFrame(discard,seq);
                std::this_thread::sleep_for(std::chrono::milliseconds(10));
            }
        }
    }
    if (!replayed && !stopped()) {
        if (cur.det) {
            --state.lateTuneBudget;
            cfg.backlit = BacklitFace(cur.frame,luma);
            TuneFaceExposure(luma,sensorKnobs,grabFrame,m_detector,stopped,m_config.cameraRotation,cfg);
        } else {
            prepared.sceneRecoveryAttempted = true;
            TuneFaceExposure(sensorKnobs,grabFrame,m_detector,stopped,m_config.cameraRotation,cfg);
        }
    }
    state.timing.Resume(std::chrono::steady_clock::now());
    return interrupted() ? PreCountCorrection::Interrupted : PreCountCorrection::Corrected;
}

// Identity binding on an anchor or consensus frame: embedding, then the
// parent's binding verdict. Every path that does not keep counting the frame
// joins the in-flight PAD inference (scoreFuture) before returning — the
// async task captures the frame by reference and the caller destroys it on
// the next iteration.
BindingDisposition AuthPipeline::AttemptBinding(AuthLoopState& state,
                                                AuthFrame& cur,
                                                const FaceRect& faceRect,
                                                std::future<float>& scoreFuture) {
    float preNorm = cur.preNorm;
    auto embedding = std::move(cur.embedding);
    if (embedding.empty()) {
        const auto start = std::chrono::steady_clock::now();
        embedding = m_recognizer.ComputeEmbedding(cur.frame, cur.det->kps, &preNorm);
        state.embeddingMs += ElapsedMs(start);
    }
    if (embedding.empty()) {
        ++state.embeddingMisses;
        scoreFuture.get();
        std::this_thread::sleep_for(kDiscardRetryPace);
        return BindingDisposition::Discard;
    }

    const float yaw = EstimateYawDeg(cur.det->kps);
    const float pitch = EstimatePitchDeg(cur.det->kps);
    const auto verifyStart = std::chrono::steady_clock::now();
    const BindingDecision decision =
        m_callbacks.verifyBinding(embedding, state.bindingCount, preNorm, yaw, pitch);
    state.verifyMs += ElapsedMs(verifyStart);
    // Only submitted probes advance the ordinal. Empty embeddings never cross IPC.
    const unsigned int probe = state.bindingCount + state.bindingRetries + 1;
    const auto verdict = decision.kind == BindingDecisionKind::Accept ? L"accept" :
                         decision.kind == BindingDecisionKind::Retry ? L"retry" : L"reject";
    const float luma = FaceRegionLuma(cur.frame, faceRect);
    FACELOGIN_INFO(L"Match diagnostic: pid=%lu probe=%u binding=%u verdict=%s "
                   L"seq=%llu width=%ld luma=%.1f yawDeg=%.1f pitchDeg=%.1f sharpness=%.4f",
                   GetCurrentProcessId(), probe, state.bindingCount + 1, verdict,
                   cur.seq, faceRect.width(), luma, yaw, pitch,
                   RegionSharpness(cur.frame, faceRect.left(), faceRect.top(),
                                   faceRect.right(), faceRect.bottom()));
    if (decision.kind == BindingDecisionKind::Retry) {
        ++state.bindingRetries;
        scoreFuture.get();
        if (!state.haveRetryConditions) {
            state.retryFaceWidth = faceRect.width();
            state.retryFaceLuma = luma;
            state.haveRetryConditions = true;
        }
        state.sawUnknownFace = true;
        if (state.timing.OnIdentityRetry(std::chrono::steady_clock::now())) {
            FACELOGIN_INFO(L"Identity matching failed continuously for 2s — "
                           L"failing fast (bindings=%u/%d, counted=%d, "
                           L"width=%ld px, face luma=%.0f)",
                           state.bindingCount,
                           BindingCountRequired(m_config.unlockFrames),
                           state.totalChecked, faceRect.width(),
                           luma);
            return BindingDisposition::RetryTimedOut;
        }
        std::this_thread::sleep_for(kDiscardRetryPace);
        return BindingDisposition::Discard;
    }
    if (decision.kind == BindingDecisionKind::Reject) {
        scoreFuture.get();
        state.identityError = decision.errorMessage.empty()
            ? L"活体验证期间人脸不匹配，请重试"
            : decision.errorMessage;
        return BindingDisposition::Rejected;
    }
    state.timing.OnIdentityAccepted();
    ++state.bindingCount;
    state.boundFaceWidth = faceRect.width();
    state.boundFaceLuma = luma;
    return BindingDisposition::Bound;
}

// Waits for the overlapped PAD verdict on a frame that survived identity and
// continuity, then counts it. Returns nullopt when the frame was counted;
// Interrupted (outcome already set) and PadInferenceError are terminal.
std::optional<AuthLoopStop> AuthPipeline::CountPadFrame(
    AuthLoopState& state, std::future<float>& scoreFuture, const FaceRect& faceRect,
    const std::function<bool()>& interrupted) {
    const float score = scoreFuture.get();
    if (interrupted()) return AuthLoopStop::Interrupted;
    if (!std::isfinite(score) || score < 0.0f || score > 1.0f) {
        FACELOGIN_ERROR(L"Anti-spoof inference returned invalid score: %.4f", score);
        return AuthLoopStop::PadInferenceError;
    }

    ++state.totalChecked;
    state.prevRect = faceRect;
    state.havePrevRect = true;
    if (score >= m_config.antiSpoofThreshold) {
        state.timing.OnPadScore(true);
    }
    FACELOGIN_DEBUG(L"Anti-spoof frame %d: score=%.3f (pass=%d)",
                    state.totalChecked, score, state.timing.PassCount());
    return std::nullopt;
}

// Maps the loop's terminal state to the user-facing outcome. Only
// CountingComplete with complete evidence succeeds; every other stop picks
// the most specific honest failure message.
AuthPipelineResult AuthPipeline::ResolveOutcome(AuthLoopStop stop,
                                                const AuthLoopState& state) const {
    const int totalChecks = AntiSpoofCheckCount(m_config.unlockFrames);
    const int passRequired = AntiSpoofPassRequired(totalChecks);
    const auto requiredBindings =
        static_cast<unsigned int>(BindingCountRequired(m_config.unlockFrames));
    AuthPipelineResult result;
    const bool livenessPassed = stop == AuthLoopStop::CountingComplete &&
        state.totalChecked == totalChecks &&
        state.timing.PassCount() >= passRequired &&
        state.bindingCount == requiredBindings;
    if (livenessPassed) {
        FACELOGIN_INFO(L"Liveness passed — tail anchor bound, authentication evidence "
                       L"complete (width=%ld px, face luma=%.0f)",
                       state.boundFaceWidth, state.boundFaceLuma);
        result.outcome = AuthOutcome::Succeeded;
        return result;
    }

    FACELOGIN_WARN(L"Authentication evidence incomplete: identity=%u/%u, "
                   L"PAD=%d/%d passed (need %d)",
                   state.bindingCount, requiredBindings, state.timing.PassCount(),
                   state.totalChecked, passRequired);
    if (stop == AuthLoopStop::PadInferenceError) {
        result.errorMessage = L"活体检测模块异常，请使用密码登录";
    } else if (stop == AuthLoopStop::IdentityRejected) {
        result.errorMessage = state.identityError;
    } else if (!state.timing.AnyFaceSeen()) {
        result.errorMessage = L"未检测到人脸";
    } else if (stop == AuthLoopStop::IdentityRetryTimedOut ||
               (state.totalChecked == 0 && state.sawUnknownFace) ||
               (state.timing.IdentityRetryPending() &&
                state.bindingCount < requiredBindings &&
                state.timing.PassCount() == state.totalChecked)) {
        result.errorMessage = state.bindingCount == 0
            ? L"未识别到已注册人脸，请使用密码登录"
            : L"人脸匹配持续失败，请调整位置或光照后重试";
    } else {
        result.errorMessage = L"未通过活体检测，请使用真实人脸";
    }
    return result;
}

// Failed-round progress rule (2026-10-16 09:24–09:25 post-mortem): a round
// whose knob writes moved a no-face or out-of-band scene toward the band
// lost that progress at the per-round process boundary — the next worker
// replayed the previous combo and repeated the same climb, oscillating
// forever in a genuinely dark room. When the round carries face-backed
// evidence of progress, persist the recorded write target so the next round
// resumes instead of restarting. Success rounds never enter: their ordinary
// in-band saves stay the only writers.
void AuthPipeline::PersistFailedRoundTuneProgress(const PreparedAuthFrames& prepared) const {
    const auto& cfg = prepared.tuneConfig;
    if (cfg.persistPath.empty()) return;
    const auto verdict = EvaluateFailedRoundTuneProgress(
        prepared.triggerFaceLuma, prepared.lastFaceLuma, prepared.tuneWrites, cfg);
    if (verdict == TuneProgressVerdict::NotNeeded) {
        if (prepared.tuneWrites.wrote) {
            FACELOGIN_INFO(L"Failed-round tune progress not saved: trigger luma %.0f, "
                           L"settled %.0f, last face %.0f — no face-backed gain",
                           prepared.triggerFaceLuma, prepared.tuneWrites.lastSettledLuma,
                           prepared.lastFaceLuma);
        }
        return;
    }
    if (SaveTuneKnobState(cfg.persistPath, prepared.tuneWrites.lastWritten)) {
        FACELOGIN_INFO(L"Failed-round tune progress saved (%s): trigger luma %.0f, "
                       L"settled %.0f, last face %.0f — exposure %ld (manual), gain %ld",
                       verdict == TuneProgressVerdict::SaveFaceAppeared
                           ? L"face appeared" : L"settled toward band",
                       prepared.triggerFaceLuma, prepared.tuneWrites.lastSettledLuma,
                       prepared.lastFaceLuma,
                       prepared.tuneWrites.lastWritten.hasExposure
                           ? prepared.tuneWrites.lastWritten.exposure : 0,
                       prepared.tuneWrites.lastWritten.hasGain
                           ? prepared.tuneWrites.lastWritten.gain : 0);
    } else {
        FACELOGIN_WARN(L"Failed to save failed-round tune progress");
    }
}

} // namespace facelogin
