// Exercise AuthPipeline::Run itself, including its async PAD/detection and
// binding Retry branches. Only inference is replaced; no production test hook
// is needed and no face image, model or Windows credential is consumed.
#include "auth_pipeline.h"
#include "../../src/common/logger.h"
#include "../../src/vision/camera_motion.h"

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>
#include <utility>

namespace {
std::atomic<float> g_padScore{1.0f};
std::atomic<int> g_minDetectLuma{0};
std::atomic<bool> g_smallBacklitFace{false};
std::atomic<unsigned int> g_detectCalls{0};
std::atomic<int> g_detectionDelayMs{0};
std::atomic<unsigned int> g_activeDetections{0};
int g_lastEmbeddingMarker = 0;
std::atomic<int> g_embeddingCalls{0};
int g_failures = 0;

void Check(bool condition, const char* description) {
    if (!condition) {
        std::fprintf(stderr, "FAIL: %s\n", description);
        ++g_failures;
    }
}
} // namespace

// These definitions replace onnx_models.cpp ONLY in this development target.
namespace facelogin {
OnnxDetector::~OnnxDetector() = default;
OnnxRecognizer::~OnnxRecognizer() = default;
MiniFasEvaluator::~MiniFasEvaluator() = default;
OnnxAntiSpoof::~OnnxAntiSpoof() = default;

bool OnnxAntiSpoof::Initialize(const std::wstring&, const std::wstring&) {
    m_initialized = true;
    return true;
}

std::optional<OnnxDetector::Detection> OnnxDetector::DetectLargestFace(const FrameImage& frame) {
    ++g_activeDetections;
    struct DetectionFinished {
        ~DetectionFinished() { --g_activeDetections; }
    } finished;
    ++g_detectCalls;
    if (const int delay = g_detectionDelayMs.load(); delay > 0)
        std::this_thread::sleep_for(std::chrono::milliseconds(delay));
    if (frame.size() == 0 ||
        frame(frame.nr() / 2, frame.nc() / 2).red < g_minDetectLuma.load()) return std::nullopt;
    if (g_smallBacklitFace.load())
        return Detection{65, 65, 94, 94, 1.0f,
                         {72, 72, 87, 72, 80, 80, 72, 88, 87, 88}};
    return Detection{20, 20, 119, 119, 1.0f,
                     {60, 45, 100, 45, 80, 80, 60, 100, 100, 100}};
}

std::vector<float> OnnxRecognizer::ComputeEmbedding(const FrameImage& frame, const float[10],
                                                   float* preNorm) {
    g_lastEmbeddingMarker = frame(0, 0).red;
    ++g_embeddingCalls;
    if (preNorm) *preNorm = 10.0f;
    std::vector<float> embedding(128, 0.0f);
    embedding.front() = 1.0f;
    return embedding;
}

float OnnxAntiSpoof::Predict(const FrameImage&, const FaceRect&) {
    return g_padScore.load();
}
} // namespace facelogin

namespace {
using namespace facelogin;
using Clock = std::chrono::steady_clock;

AuthPipelineResult Run(int unlockFrames,
                       const decltype(AuthPipelineCallbacks::verifyBinding)& binding,
                       const std::function<bool()>& cancelled = [] { return false; },
                       const std::function<bool()>& frozen = [] { return false; },
                       int timeoutSeconds = ipc::AUTH_TIMEOUT_SECONDS,
                       const std::function<bool()>& disconnected = [] { return false; },
                       const std::function<void(AuthPipelineCallbacks&, AuthPipelineConfig&)>& setup = {}) {
    OnnxDetector detector;
    OnnxRecognizer recognizer;
    OnnxAntiSpoof pad;
    Check(pad.Initialize({}, {}), "inference double initializes");
    FrameImage fixture(160, 160);
    for (size_t i = 0; i < fixture.size(); ++i) fixture[i] = RgbPixel(80, 80, 80);
    unsigned long long sequence = 0;
    AuthPipelineCallbacks callbacks;
    callbacks.grabFrame = [&](FrameImage& frame, unsigned long long& seq) {
        frame = fixture;
        if (!frozen()) ++sequence;
        seq = sequence;
        return true;
    };
    callbacks.isCancelled = cancelled;
    callbacks.isClientDisconnected = disconnected;
    callbacks.reportStatus = [](const std::wstring&) {};
    callbacks.verifyBinding = binding;
    AuthPipelineConfig config;
    config.unlockFrames = unlockFrames;
    config.authTimeoutSeconds = timeoutSeconds;
    if (setup) setup(callbacks, config);
    return AuthPipeline(detector, recognizer, pad, config, std::move(callbacks)).Run();
}

void TestExposureOptOut() {
    unsigned int bindings = 0, sensorCalls = 0;
    unsigned long long sequence = 0;
    g_padScore = 1.0f;
    const auto result = Run(3,
        [&](const std::vector<float>&, unsigned int, float, float, float) {
            ++bindings;
            return BindingDecision{BindingDecisionKind::Accept, {}};
        }, [] { return false; }, [] { return false; }, ipc::AUTH_TIMEOUT_SECONDS,
        [] { return false; }, [&](AuthPipelineCallbacks& callbacks, AuthPipelineConfig& config) {
            config.exposureControl = false;
            auto& knobs = callbacks.sensorKnobs;
            knobs.exposureGet = knobs.gainGet = [&](long&) { ++sensorCalls; return false; };
            knobs.exposureSet = knobs.exposureSetAuto = knobs.gainSet =
                [&](long) { ++sensorCalls; return false; };
            knobs.exposureIsManual = [&](bool&) { ++sensorCalls; return false; };
            knobs.exposureRange = knobs.gainRange =
                [&](long&, long&, long&) { ++sensorCalls; return false; };
            callbacks.grabFrame = [&](FrameImage& frame, unsigned long long& seq) {
                frame = FrameImage(160, 160);
                for (size_t i = 0; i < frame.size(); ++i) frame[i] = RgbPixel(35, 35, 35);
                seq = ++sequence;
                return true;
            };
        });
    Check(sensorCalls == 0, "disabled exposure control leaves the sensor alone in a dark scene");
    Check(result.outcome == AuthOutcome::Succeeded && bindings == 3,
          "exposure opt-out keeps normal identity checks");
}

void TestPersistentMissAfterPartialEvidence(int unlockFrames, unsigned int accepted) {
    g_padScore = 1.0f;
    unsigned int accepts = 0, retries = 0;
    const auto start = Clock::now();
    const auto result = Run(unlockFrames,
        [&](const std::vector<float>&, unsigned int index, float, float, float) {
            Check(index == accepts, "Retry preserves the pending binding index");
            if (accepts < accepted) {
                ++accepts;
                return BindingDecision{BindingDecisionKind::Accept, {}};
            }
            ++retries;
            return BindingDecision{BindingDecisionKind::Retry, {}};
        });
    const double elapsed = std::chrono::duration<double>(Clock::now() - start).count();
    Check(accepts == accepted && retries > 1, "partial evidence followed by repeated identity misses");
    Check(result.outcome == AuthOutcome::Failed,
          "insufficient identity evidence never authenticates");
    Check(elapsed >= 1.9 && elapsed < 3.5,
          "persistent identity misses fail near 2s instead of waiting 8s");
    Check(result.errorMessage == L"人脸匹配持续失败，请调整位置或光照后重试",
          "partial identity failure is not reported as a PAD rejection");
    std::printf("Partial evidence (%d frames, %u bindings): %.3f s\n",
                unlockFrames, accepted, elapsed);
}

void TestTransientMissRecovers(int unlockFrames) {
    Logger::Instance().ClearLogs();
    g_padScore = 1.0f;
    unsigned int accepts = 0, retries = 0;
    const auto result = Run(unlockFrames,
        [&](const std::vector<float>&, unsigned int index, float, float, float) {
            Check(index == accepts, "recovery keeps binding indices ordered");
            if (index == 1 && retries++ < 3) {
                return BindingDecision{BindingDecisionKind::Retry, {}};
            }
            ++accepts;
            return BindingDecision{BindingDecisionKind::Accept, {}};
        });
    Check(result.outcome == AuthOutcome::Succeeded &&
              accepts == static_cast<unsigned int>(BindingCountRequired(unlockFrames)),
          "transient identity misses recover only after every binding the tier requires");
    unsigned int probes = 0, accepted = 0;
    for (const auto& line : Logger::Instance().GetRecentLogs()) {
        if (line.find(L"Match diagnostic:") == std::wstring::npos) continue;
        ++probes;
        const bool retry = probes >= 2 && probes <= 4;
        const auto key = L"pid=" + std::to_wstring(GetCurrentProcessId()) +
            L" probe=" + std::to_wstring(probes) + L" binding=" + std::to_wstring(accepted + 1) +
            (retry ? L" verdict=retry" : L" verdict=accept");
        Check(line.find(key) != std::wstring::npos &&
              line.find(L"luma=80.0 yawDeg=") != std::wstring::npos &&
              line.find(L"pitchDeg=") != std::wstring::npos &&
              line.find(L"sharpness=0.0000") != std::wstring::npos,
              "match log pairs accepted and retried probes with their frame measurements");
        if (!retry) ++accepted;
    }
    Check(probes == accepts + 3 && accepted == accepts, "one diagnostic per submitted probe");
}

void TestPadFailureRemainsPadFailure() {
    g_padScore = 0.0f;
    const auto result = Run(3,
        [](const std::vector<float>&, unsigned int, float, float, float) {
            return BindingDecision{BindingDecisionKind::Accept, {}};
        });
    Check(result.outcome == AuthOutcome::Failed && result.errorMessage == L"未通过活体检测，请使用真实人脸",
          "matching identity cannot bypass failing PAD scores");
    const auto ultra = Run(2,
        [](const std::vector<float>&, unsigned int, float, float, float) {
            return BindingDecision{BindingDecisionKind::Accept, {}};
        });
    Check(ultra.outcome == AuthOutcome::Failed && ultra.errorMessage == L"未通过活体检测，请使用真实人脸",
          "ultra tier matching identity cannot bypass failing PAD scores");
}

// The ultra-fast tier counts two PAD frames and binds both. The evidence
// chain must survive the shorter plan: ordered indices 0→1, two distinct
// frames, and the same ≥60 ms pacing guard between counted frames.
void TestUltraFastTierEvidence() {
    g_padScore = 1.0f;
    unsigned long long sequence = 0;
    unsigned int bindings = 0;
    std::vector<int> markers;
    std::vector<Clock::time_point> grabs;
    const auto result = Run(2,
        [&](const std::vector<float>&, unsigned int index, float, float, float) {
            Check(index == bindings, "ultra tier binding indices are ordered 0 then 1");
            ++bindings;
            markers.push_back(g_lastEmbeddingMarker);
            return BindingDecision{BindingDecisionKind::Accept, {}};
        }, [] { return false; }, [] { return false; }, ipc::AUTH_TIMEOUT_SECONDS,
        [] { return false; }, [&](AuthPipelineCallbacks& callbacks, AuthPipelineConfig&) {
            callbacks.grabFrame = [&](FrameImage& frame, unsigned long long& seq) {
                frame = FrameImage(160, 160);
                for (size_t i = 0; i < frame.size(); ++i) frame[i] = RgbPixel(80, 80, 80);
                seq = ++sequence;
                frame(0, 0) = RgbPixel(static_cast<unsigned char>(seq), 80, 80);
                grabs.push_back(Clock::now());
                return true;
            };
        });
    Check(result.outcome == AuthOutcome::Succeeded && bindings == 2,
          "ultra tier succeeds with exactly two bindings");
    Check(markers.size() == 2 && markers[0] < markers[1],
          "ultra tier binds two distinct frames");
    if (markers.size() == 2 && markers[0] >= 1 && markers[1] <= static_cast<int>(grabs.size()))
        Check(grabs[markers[1] - 1] - grabs[markers[0] - 1] >= std::chrono::milliseconds(60),
              "ultra tier keeps at least 60ms between counted frames");
}

void TestRecoveryResetsClockInPipeline() {
    g_padScore = 1.0f;
    unsigned int accepts = 0, retryIndex = 0;
    Clock::time_point retryStart{};
    const auto result = Run(3,
        [&](const std::vector<float>&, unsigned int index, float, float, float) {
            if (index != 0) {
                if (retryIndex != index) {
                    retryIndex = index;
                    retryStart = Clock::now();
                }
                if (Clock::now() - retryStart < std::chrono::milliseconds(1200)) {
                    return BindingDecision{BindingDecisionKind::Retry, {}};
                }
            }
            ++accepts;
            return BindingDecision{BindingDecisionKind::Accept, {}};
        });
    Check(result.outcome == AuthOutcome::Succeeded && accepts == 3,
          "accepted binding resets the clock even when total retry time exceeds 2s");
}

void TestIdentityRejectRemainsTerminal() {
    g_padScore = 1.0f;
    const auto result = Run(3,
        [](const std::vector<float>&, unsigned int index, float, float, float) {
            return index == 0
                ? BindingDecision{BindingDecisionKind::Accept, {}}
                : BindingDecision{BindingDecisionKind::Reject, L"活体验证期间人脸不匹配，请重试"};
        });
    Check(result.outcome == AuthOutcome::Failed && result.errorMessage == L"活体验证期间人脸不匹配，请重试",
          "explicit identity rejection is not converted into a retry");
}

void TestInvalidPadRemainsTerminal() {
    g_padScore = -1.0f;
    const auto result = Run(3,
        [](const std::vector<float>&, unsigned int, float, float, float) {
            return BindingDecision{BindingDecisionKind::Accept, {}};
        });
    Check(result.outcome == AuthOutcome::Failed && result.errorMessage == L"活体检测模块异常，请使用密码登录",
          "invalid PAD inference still fails closed with its own error");
}

void TestCancelDuringIdentityRetry() {
    g_padScore = 1.0f;
    const auto start = Clock::now();
    const auto result = Run(3,
        [](const std::vector<float>&, unsigned int index, float, float, float) {
            return BindingDecision{index == 0 ? BindingDecisionKind::Accept
                                             : BindingDecisionKind::Retry, {}};
        }, [&] { return Clock::now() - start >= std::chrono::milliseconds(300); });
    Check(result.outcome == AuthOutcome::Cancelled && result.errorMessage.empty(),
          "cancellation wins over identity failure and joins inference work");
}

void TestPacingSkipsStaleFramesAndRetainsRetryAnchor() {
    g_padScore = 1.0f;
    // Warmup: 1,2. After counting 2, duplicate 2 and backward 1 must be
    // discarded. Identity retries 3 once; the same uncounted 3 remains usable.
    const std::vector<unsigned long long> sequences{1, 2, 2, 1, 3, 3, 4};
    size_t grabs = 0;
    std::vector<int> bindings;
    const auto result = Run(3,
        [&](const std::vector<float>&, unsigned int, float, float, float) {
            bindings.push_back(g_lastEmbeddingMarker);
            return BindingDecision{bindings.size() == 2 ? BindingDecisionKind::Retry
                                                       : BindingDecisionKind::Accept, {}};
        }, [] { return false; }, [] { return false; }, ipc::AUTH_TIMEOUT_SECONDS,
        [] { return false; }, [&](AuthPipelineCallbacks& callbacks, AuthPipelineConfig&) {
            callbacks.grabFrame = [&](FrameImage& frame, unsigned long long& seq) {
                seq = grabs < sequences.size() ? sequences[grabs] : grabs;
                ++grabs;
                frame = FrameImage(160, 160);
                for (size_t i = 0; i < frame.size(); ++i) frame[i] = RgbPixel(80, 80, 80);
                frame(0, 0) = RgbPixel(static_cast<unsigned char>(seq), 80, 80);
                return true;
            };
        });
    Check(result.outcome == AuthOutcome::Succeeded && bindings == std::vector<int>({2, 3, 3, 4}),
          "counted-frame dedup rejects stale/backward sequences but Retry does not advance the anchor");
    Check(grabs == sequences.size(), "frame pacing consumes exactly the expected fresh/retry frames");
}

void TestFrozenCameraHonorsTimeout() {
    g_padScore = 1.0f;
    unsigned int accepts = 0;
    const auto start = Clock::now();
    const auto result = Run(3,
        [&](const std::vector<float>&, unsigned int, float, float, float) {
            ++accepts;
            return BindingDecision{BindingDecisionKind::Accept, {}};
        }, [&] { return Clock::now() - start >= std::chrono::milliseconds(1500); },
        [&] { return accepts != 0; }, 1, [] { return false; },
        [](AuthPipelineCallbacks&, AuthPipelineConfig& config) {
            config.authDeadline = ipc::MakeAuthDeadline(90);
        });
    Check(accepts == 1, "frozen camera cannot supply more identity evidence");
    Check(result.outcome == AuthOutcome::TimedOut,
          "waiting for a new camera sequence honors the authentication deadline");
    std::printf("Frozen camera: %.3f s, timedOut=%d, cancelled=%d\n",
                std::chrono::duration<double>(Clock::now() - start).count(),
                result.outcome == AuthOutcome::TimedOut, result.outcome == AuthOutcome::Cancelled);
}

void TestCameraStallReportsBeforeAuthTimeout() {
    for (int failure = 0; failure < 3; ++failure) {
        unsigned int bindings = 0, notices = 0;
        unsigned long long sequence = 0;
        const auto start = Clock::now();
        Clock::time_point notified{};
        const auto result = Run(3,
            [&](const std::vector<float>&, unsigned int, float, float, float) {
                ++bindings;
                return BindingDecision{BindingDecisionKind::Accept, {}};
            }, [&] { return Clock::now() - start > std::chrono::milliseconds(1500); },
            [] { return false; }, ipc::AUTH_TIMEOUT_SECONDS, [] { return false; },
            [&](AuthPipelineCallbacks& callbacks, AuthPipelineConfig&) {
                callbacks.reportStatus = [&](const std::wstring& text) {
                    if (text == L"摄像头画面已中断，请检查连接后重试") {
                        ++notices;
                        notified = Clock::now();
                    }
                };
                callbacks.grabFrame = [&](FrameImage& frame, unsigned long long& seq) {
                    if (bindings && failure == 1) return false;
                    frame = FrameImage(160, 160);
                    for (size_t i = 0; i < frame.size(); ++i) frame[i] = RgbPixel(80, 80, 80);
                    if (!bindings) ++sequence;
                    seq = bindings && failure == 2 ? sequence - 1 : sequence;
                    return true;
                };
            });
        Check(result.outcome == AuthOutcome::Failed &&
                  result.errorMessage == L"摄像头画面已中断，请检查连接后重试",
              "source stalls have a specific failure instead of the five-second timeout");
        Check(bindings == 1, "a stalled camera cannot complete partial authentication");
        Check(notices == 1 && notified - start < std::chrono::milliseconds(450),
              "camera interruption is pushed once without waiting for the global deadline");
        std::printf("Camera stall mode=%d: %.3f s, notices=%u\n", failure,
            std::chrono::duration<double>(Clock::now() - start).count(), notices);
    }
}

void TestShortCameraGapRecovers() {
    for (bool missingBuffer : {false, true}) {
        unsigned int bindings = 0, interruptions = 0;
        unsigned long long sequence = 0;
        Clock::time_point gapStart{};
        const auto result = Run(3,
            [&](const std::vector<float>&, unsigned int, float, float, float) {
                if (++bindings == 1) gapStart = Clock::now();
                return BindingDecision{BindingDecisionKind::Accept, {}};
            }, [] { return false; }, [] { return false; }, ipc::AUTH_TIMEOUT_SECONDS,
            [] { return false; }, [&](AuthPipelineCallbacks& callbacks, AuthPipelineConfig&) {
                callbacks.reportStatus = [&](const std::wstring& text) {
                    if (text == L"摄像头画面已中断，请检查连接后重试") ++interruptions;
                };
                callbacks.grabFrame = [&](FrameImage& frame, unsigned long long& seq) {
                    const bool gap = bindings == 1 && Clock::now() - gapStart < std::chrono::milliseconds(120);
                    if (gap && missingBuffer) return false;
                    frame = FrameImage(160, 160);
                    for (size_t i = 0; i < frame.size(); ++i) frame[i] = RgbPixel(80, 80, 80);
                    if (!gap) ++sequence;
                    seq = sequence;
                    return true;
                };
            });
        Check(result.outcome == AuthOutcome::Succeeded && bindings == 3 && interruptions == 0,
              "120ms source gaps recover without false interruption or lost identity checks");
    }
}

void TestCameraStallPreparationAndCancellation() {
    for (int scene = 0; scene < 3; ++scene) {
        unsigned int bindings = 0;
        unsigned long long sequence = 0;
        const auto start = Clock::now();
        const auto result = Run(3,
            [&](const std::vector<float>&, unsigned int, float, float, float) {
                ++bindings;
                return BindingDecision{BindingDecisionKind::Accept, {}};
            }, [&] { return scene == 2 && Clock::now() - start >= std::chrono::milliseconds(80); },
            [] { return false; }, ipc::AUTH_TIMEOUT_SECONDS, [] { return false; },
            [&](AuthPipelineCallbacks& callbacks, AuthPipelineConfig& config) {
                if (scene == 1) config.authDeadline = ipc::MakeAuthDeadline(350);
                callbacks.grabFrame = [&](FrameImage& frame, unsigned long long& seq) {
                    if (scene == 1) return false; // never supplied its first frame
                    frame = FrameImage(160, 160);
                    for (size_t i = 0; i < frame.size(); ++i) frame[i] = RgbPixel(80, 80, 80);
                    if (scene == 2 && bindings == 0) ++sequence;
                    seq = sequence;
                    return true;
                };
            });
        if (scene == 0)
            Check(result.outcome == AuthOutcome::Failed && bindings == 0 &&
                      result.errorMessage == L"摄像头画面已中断，请检查连接后重试",
                  "source stalls during warmup fail before any identity binding");
        else
            Check(result.outcome == (scene == 1 ? AuthOutcome::TimedOut : AuthOutcome::Cancelled),
                  "first-frame waiting and earlier cancellation preserve their own terminal states");
    }
}

void TestFrozenCameraHonorsDisconnect() {
    g_padScore = 1.0f;
    unsigned int accepts = 0;
    const auto start = Clock::now();
    const auto result = Run(3,
        [&](const std::vector<float>&, unsigned int, float, float, float) {
            ++accepts;
            return BindingDecision{BindingDecisionKind::Accept, {}};
        }, [&] { return Clock::now() - start >= std::chrono::milliseconds(1000); },
        [&] { return accepts != 0; }, 15,
        [&] { return Clock::now() - start >= std::chrono::milliseconds(80); });
    Check(result.outcome == AuthOutcome::Cancelled && accepts == 1,
          "client disconnect aborts a frozen camera without counting stale evidence");
    Check(Clock::now() - start < std::chrono::milliseconds(800),
          "frozen camera observes disconnect before watchdog cancellation");
}

void TestPreparationConsumesAuthBudget() {
    unsigned int bindings = 0;
    const auto result = Run(3,
        [&](const std::vector<float>&, unsigned int, float, float, float) {
            ++bindings;
            return BindingDecision{BindingDecisionKind::Accept, {}};
        }, [] { return false; }, [] { return false; }, 1, [] { return false; },
        [](AuthPipelineCallbacks& callbacks, AuthPipelineConfig&) {
            callbacks.sensorKnobs.gainRange = [](long&, long&, long&) { return false; };
            callbacks.sensorKnobs.exposureGet = [](long& value) { value = -5; return true; };
            callbacks.sensorKnobs.exposureSetAuto = [](long) { return true; };
            callbacks.sensorKnobs.exposureIsManual = [](bool& manual) {
                std::this_thread::sleep_for(std::chrono::milliseconds(1100));
                manual = false;
                return true;
            };
        });
    Check(result.outcome == AuthOutcome::TimedOut && bindings == 0,
          "exposure preparation consumes the authentication budget before any binding");
}

void TestExpiredHostDeadlineNeverBinds() {
    unsigned int bindings = 0;
    const auto result = Run(3,
        [&](const std::vector<float>&, unsigned int, float, float, float) {
            ++bindings;
            return BindingDecision{BindingDecisionKind::Accept, {}};
        }, [] { return false; }, [] { return false; }, ipc::AUTH_TIMEOUT_SECONDS,
        [] { return false; }, [](AuthPipelineCallbacks&, AuthPipelineConfig& config) {
            config.authDeadline = ipc::MakeAuthDeadline(0);
        });
    Check(result.outcome == AuthOutcome::TimedOut && bindings == 0,
          "an expired host deadline cannot restart a fresh pipeline budget");
}

enum class LightScene { Usable, Retry, Critical, Reject, PadFailure, Late, Manual, Bright, AfterCount, Backlit, BacklitRetry };

void TestCalibratedAutoLight(LightScene scene) {
    const auto start = Clock::now();
    g_minDetectLuma = scene == LightScene::Late ? 35 : 20;
    g_padScore = scene == LightScene::PadFailure ? 0.f : 1.f;
    int bindings = 0, boosts = 0, manualWrites = 0, attempts = 0;
    const bool backlit = scene == LightScene::Backlit || scene == LightScene::BacklitRetry;
    const bool retry = scene == LightScene::Retry || scene == LightScene::BacklitRetry;
    bool manual = scene == LightScene::Manual;
    unsigned long long sequence = 0;
    const auto result = Run(3,
        [&](const std::vector<float>&, unsigned int index, float, float, float) {
            ++attempts;
            Check(index == static_cast<unsigned>(bindings),"fallback never advances the binding index");
            if (scene == LightScene::Reject) return BindingDecision{BindingDecisionKind::Reject, {}};
            if (retry && attempts == 1) {
                Check(!boosts,"try dim face before light adjustment");
                return BindingDecision{BindingDecisionKind::Retry, {}};
            }
            ++bindings;
            return BindingDecision{BindingDecisionKind::Accept, {}};
        }, [] { return false; }, [] { return false; }, ipc::AUTH_TIMEOUT_SECONDS,
        [] { return false; }, [&](AuthPipelineCallbacks& callbacks, AuthPipelineConfig&) {
            callbacks.grabFrame = [&](FrameImage& frame, unsigned long long& seq) {
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
                frame = FrameImage(160,160);
                unsigned char y = boosts ? 76 :
                    scene == LightScene::Critical || (scene == LightScene::AfterCount && bindings) ? 22 :
                    scene == LightScene::Late && sequence < 3 ? 34 :
                    scene == LightScene::Bright ? 125 : 38;
                for (size_t i=0; i<frame.size(); ++i) frame[i]=RgbPixel(y,y,y);
                if (backlit && !boosts) {
                    // Bright background and a face ROI with mean luma 24.7.
                    for (size_t i=0; i<frame.size(); ++i) frame[i]=RgbPixel(190,190,190);
                    for (int row=20; row<120; ++row)
                        for (int col=20; col<120; ++col) {
                            const unsigned char v = col < 50 ? 24 : 25;
                            frame(row,col)=RgbPixel(v,v,v);
                        }
                }
                seq = ++sequence;
                return true;
            };
            auto& knobs = callbacks.sensorKnobs;
            knobs.exposureIsManual = [&](bool& m) { m=manual; return true; };
            knobs.exposureGet = [](long& v) { v=-4; return true; };
            knobs.exposureSetAuto = [&](long) { ++manualWrites; manual=false; return true; };
            knobs.exposureSet = [&](long) { ++manualWrites; return true; };
            CameraProfile profile;
            profile.automatic = Response::Effective;
            profile.lights[0] = {AutoLightControl::Backlight,{0,8,1},0,8,38,76,39};
            profile.lights[0].result = Response::Effective;
            ApplyProfile(knobs,profile,[&](const AutoLightSetting&,bool enable) {
                Check(enable && !bindings,"AE adjustment precedes all counted frames");
                ++boosts;
                return true;
            });
        });
    g_minDetectLuma = 0;
    g_padScore = 1.f;
    const bool reject = scene == LightScene::Reject;
    const bool failed = reject || scene == LightScene::PadFailure;
    Check(result.outcome == (failed ? AuthOutcome::Failed : AuthOutcome::Succeeded) &&
          bindings == (reject ? 0 : 3) && boosts == int(retry) && !manualWrites,
          "a detected dim face only needs light after a recoverable miss");
    std::printf("Recognition first scene=%d duration=%.0f ms attempts=%d boosts=%d bindings=%d\n",
        int(scene),std::chrono::duration<double,std::milli>(Clock::now()-start).count(),attempts,boosts,bindings);
}

void TestRecognitionFirst() {
    for (auto scene : {LightScene::Usable,LightScene::Retry,LightScene::Critical,LightScene::Reject,
                       LightScene::PadFailure,LightScene::Late,LightScene::Manual,LightScene::Bright,
                       LightScene::AfterCount,LightScene::Backlit,LightScene::BacklitRetry})
        TestCalibratedAutoLight(scene);
}

void TestReconnectWithIneffectiveGain(bool supportsAuto, bool calibrated = false) {
    g_minDetectLuma = 20;
    g_padScore = 1.0f;
    long exposure = -4, gain = 128;
    int gainWrites = 0, bindings = 0, autoWrites = 0;
    unsigned long long sequence = 0;
    const auto result = Run(3,
        [&](const std::vector<float>&, unsigned int, float, float, float) {
            ++bindings;
            return BindingDecision{BindingDecisionKind::Accept, {}};
        }, [] { return false; }, [] { return false; }, ipc::AUTH_TIMEOUT_SECONDS,
        [] { return false; }, [&](AuthPipelineCallbacks& callbacks, AuthPipelineConfig&) {
            callbacks.grabFrame = [&](FrameImage& frame, unsigned long long& seq) {
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
                frame = FrameImage(160, 160);
                const unsigned char y = autoWrites ? 76 : exposure == -4 ? 2 : exposure == -3 ? 27 : 45;
                for (size_t i = 0; i < frame.size(); ++i) frame[i] = RgbPixel(y, y, y);
                seq = ++sequence;
                return true;
            };
            auto& knobs = callbacks.sensorKnobs;
            knobs.exposureRange = [](long& lo, long& hi, long& step) {
                lo = -11; hi = -2; step = 1; return true;
            };
            knobs.exposureGet = [&](long& value) { value = exposure; return true; };
            knobs.exposureSet = [&](long value) { exposure = value; return true; };
            knobs.exposureIsManual = [&](bool& manual) { manual = !autoWrites; return true; };
            if (supportsAuto) {
                knobs.exposureSetAuto = [&](long) { ++autoWrites; return true; };
            }
            knobs.gainRange = [](long& lo, long& hi, long& step) {
                lo = 0; hi = 255; step = 1; return true;
            };
            knobs.gainGet = [&](long& value) { value = gain; return true; };
            knobs.gainSet = [&](long value) { gain = value; ++gainWrites; return true; };
            if (calibrated) {
                CameraProfile profile;
                profile.exposure = Response::Effective;
                profile.gain = Response::Ineffective;
                profile.cap = -3;
                ApplyProfile(knobs,profile);
            }
        });
    g_minDetectLuma = 0;
    const bool controls = calibrated ? gainWrites == 0 && exposure == -3 && autoWrites == 0
                          : supportsAuto ? autoWrites == 1 && exposure == -4 && gainWrites == 0
                                       : exposure == -2 && gainWrites == 2;
    Check(result.outcome == AuthOutcome::Succeeded && bindings == 3 && controls,
          "dark reconnect with inert gain leaves time for all bindings within the original deadline");
}

void TestNoFaceDarkRecovery(bool lateEntry = false, bool padPass = true,
                           int timeoutSeconds = ipc::AUTH_TIMEOUT_SECONDS,
                           bool cancelAfterWrite = false, bool backlit = false) {
    // Detection stays unavailable until the real orchestration brightens the
    // sensor. No pre-existing face box is available to trigger face tuning.
    g_minDetectLuma = 50;
    g_smallBacklitFace = backlit;
    g_padScore = padPass ? 1.0f : 0.0f;
    long gain = 50;
    unsigned int writes = 0, bindings = 0;
    unsigned long long sequence = 0;
    const auto start = Clock::now();
    const auto result = Run(3,
        [&](const std::vector<float>&, unsigned int, float, float, float) {
            ++bindings;
            return BindingDecision{BindingDecisionKind::Accept, {}};
        }, [&] { return cancelAfterWrite && writes > 0; }, [] { return false; }, timeoutSeconds,
        [] { return false; }, [&](AuthPipelineCallbacks& callbacks, AuthPipelineConfig&) {
            callbacks.grabFrame = [&](FrameImage& frame, unsigned long long& seq) {
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
                frame = FrameImage(160, 160);
                const auto luma = static_cast<unsigned char>(lateEntry && sequence < 4
                    ? 40 : 20 + (gain - 50) * 8);
                for (size_t i = 0; i < frame.size(); ++i) frame[i] = RgbPixel(luma, luma, luma);
                if (backlit) {
                    for (size_t i = 0; i < frame.size(); ++i) frame[i] = RgbPixel(180, 180, 180);
                    for (long y = 65; y < 95; ++y)
                        for (long x = 65; x < 95; ++x) frame(y, x) = RgbPixel(luma, luma, luma);
                }
                seq = ++sequence;
                return true;
            };
            auto& knobs = callbacks.sensorKnobs;
            knobs.exposureGet = [](long& value) { value = -5; return true; };
            knobs.exposureIsManual = [](bool& manual) { manual = true; return true; };
            knobs.gainRange = [](long& lo, long& hi, long& step) {
                lo = 0; hi = 63; step = 1; return true;
            };
            knobs.gainGet = [&](long& value) { value = gain; return true; };
            knobs.gainSet = [&](long value) { gain = value; ++writes; return true; };
        });
    g_minDetectLuma = 0;
    g_smallBacklitFace = false;
    if (cancelAfterWrite) {
        Check(result.outcome == AuthOutcome::Cancelled && writes == 1 && bindings == 0,
              "cancellation during dark recovery stops before any identity evidence");
    } else if (timeoutSeconds == 1) {
        Check(result.outcome == AuthOutcome::TimedOut && bindings == 0 &&
              Clock::now() - start < std::chrono::milliseconds(1500),
              "dark recovery shares the original deadline and cannot extend authentication");
    } else if (!padPass) {
        Check(writes > 0 && result.outcome == AuthOutcome::Failed,
              "successful dark recovery cannot bypass failed PAD evidence");
    } else {
        Check(writes > 0 && result.outcome == AuthOutcome::Succeeded && bindings == 3,
              "no-face dark scene brightens before detection, then requires all identity bindings");
    }
    std::printf("No-face dark recovery (late=%d, PAD=%d, timeout=%d, cancel=%d, backlit=%d): "
                "%.3f s, writes=%u, bindings=%u, succeeded=%d\n",
                lateEntry, padPass, timeoutSeconds, cancelAfterWrite, backlit,
                std::chrono::duration<double>(Clock::now() - start).count(),
                writes, bindings, result.outcome == AuthOutcome::Succeeded);
}
enum class TuneRecoveryScene { Stable, PadFailure, IdentityReject, Cancel, Disconnect, Drift, Frozen };

void TestBrightFallbackFinishesBeforeBinding() {
    long exposure = -10, gain = 63;
    std::vector<long> exposureWrites;
    unsigned long long sequence = 0;
    unsigned int bindings = 0;
    g_padScore = 1.0f;
    const auto result = Run(3,
        [&](const std::vector<float>&, unsigned int, float, float, float) {
            ++bindings;
            if (bindings == 1) {
                Check(exposureWrites.empty() && gain == 63,"try a slightly bright face before tuning");
                return BindingDecision{BindingDecisionKind::Retry, {}};
            }
            Check(exposureWrites.size() == 2 && gain < 63,
                  "accepted bindings follow fallback and fine gain correction");
            return BindingDecision{BindingDecisionKind::Accept, {}};
        }, [] { return false; }, [] { return false; }, ipc::AUTH_TIMEOUT_SECONDS,
        [] { return false; }, [&](AuthPipelineCallbacks& callbacks, AuthPipelineConfig&) {
            auto& knobs = callbacks.sensorKnobs;
            knobs.exposureRange = [](long& lo, long& hi, long& step) {
                lo = -11; hi = -1; step = 1; return true;
            };
            knobs.exposureGet = [&](long& value) { value = exposure; return true; };
            knobs.exposureSet = [&](long value) {
                exposure = value; exposureWrites.push_back(value); return true;
            };
            knobs.exposureIsManual = [](bool& manual) { manual = true; return true; };
            knobs.gainRange = [](long& lo, long& hi, long& step) {
                lo = 0; hi = 63; step = 1; return true;
            };
            knobs.gainGet = [&](long& value) { value = gain; return true; };
            knobs.gainSet = [&](long value) { gain = value; return true; };
            callbacks.grabFrame = [&](FrameImage& frame, unsigned long long& seq) {
                std::this_thread::sleep_for(std::chrono::milliseconds(30));
                seq = ++sequence;
                const auto luma = static_cast<unsigned char>(
                    (exposure == -11 ? 38.0f : 121.0f) * (1.0f + 0.01f * (gain - 63)));
                frame = FrameImage(160, 160);
                for (size_t i = 0; i < frame.size(); ++i) frame[i] = RgbPixel(luma, luma, luma);
                return true;
            };
        });
    Check(result.outcome == AuthOutcome::Succeeded && bindings == 4,
          "bright fallback retains all identity and PAD checks");
    Check(exposureWrites == std::vector<long>({-11, -10}),
          "preparation and pre-count correction do not repeat the coarse exposure round trip");
}

void TestInterruptedTuneRecovery(TuneRecoveryScene scene = TuneRecoveryScene::Stable) {
    wchar_t dir[MAX_PATH]{}, path[MAX_PATH]{};
    Check(GetTempPathW(MAX_PATH, dir) && GetTempFileNameW(dir, L"ftr", 0, path),
          "create interrupted-tune checkpoint");
    if (!*path) return;
    struct Cleanup { const wchar_t* path; ~Cleanup() { DeleteFileW(path); } } cleanup{path};
    long exposure = -9;
    bool hideNext = false;
    bool lost = false;
    unsigned int afterLoss = 0;
    std::vector<long> writes;
    SensorKnobs knobs;
    knobs.exposureRange = [](long& lo, long& hi, long& step) {
        lo = -11; hi = -1; step = 1; return true;
    };
    knobs.exposureGet = [&](long& value) { value = exposure; return true; };
    knobs.exposureSet = [&](long value) {
        exposure = value; writes.push_back(value); hideNext = value == -8; return true;
    };
    knobs.exposureIsManual = [](bool& manual) { manual = true; return true; };
    knobs.gainRange = [](long& lo, long& hi, long& step) {
        lo = 0; hi = 63; step = 1; return true;
    };
    knobs.gainGet = [](long& value) { value = 63; return true; };
    knobs.gainSet = [](long) { return true; };
    Check(SaveTuneKnobState(path, knobs), "seed interrupted-tune checkpoint");
    g_minDetectLuma = 1;
    g_padScore = scene == TuneRecoveryScene::PadFailure ? 0.0f : 1.0f;
    for (int round = 0; round < (scene == TuneRecoveryScene::Stable ? 2 : 1); ++round) {
        unsigned long long sequence = 0;
        unsigned int bindings = 0;
        const size_t startWrites = writes.size();
        const auto result = Run(3,
            [&](const std::vector<float>&, unsigned int, float, float, float) {
                // A recoverable miss starts the interrupted-write path.
                if (exposure == -9) return BindingDecision{BindingDecisionKind::Retry, {}};
                ++bindings;
                return BindingDecision{scene == TuneRecoveryScene::IdentityReject
                    ? BindingDecisionKind::Reject : BindingDecisionKind::Accept, {}};
            }, [&] { return scene == TuneRecoveryScene::Cancel && afterLoss >= 3; },
            [] { return false; }, scene == TuneRecoveryScene::Frozen ? 1 : ipc::AUTH_TIMEOUT_SECONDS,
            [&] { return scene == TuneRecoveryScene::Disconnect && afterLoss >= 3; },
            [&](AuthPipelineCallbacks& callbacks, AuthPipelineConfig& config) {
                config.tuneStatePath = path;
                callbacks.sensorKnobs = knobs;
                callbacks.grabFrame = [&](FrameImage& frame, unsigned long long& seq) {
                    std::this_thread::sleep_for(std::chrono::milliseconds(30));
                    frame = FrameImage(160, 160);
                    if (lost) ++afterLoss;
                    const unsigned char luma = exposure == -9 ? 22
                        : scene == TuneRecoveryScene::Drift && lost ? 60 + afterLoss % 30 : 80;
                    for (size_t i = 0; i < frame.size(); ++i) frame[i] = RgbPixel(luma, luma, luma);
                    if (hideNext) {
                        frame(80, 80) = RgbPixel(0, 0, 0); hideNext = false; lost = true;
                    }
                    if (scene != TuneRecoveryScene::Frozen || afterLoss < 2) ++sequence;
                    seq = sequence; return true;
                };
            });
        TuneKnobState saved;
        const bool stable = scene == TuneRecoveryScene::Stable || scene == TuneRecoveryScene::PadFailure ||
            scene == TuneRecoveryScene::IdentityReject;
        Check(LoadTuneKnobState(path, saved) && saved.exposure == (stable ? -8 : -9),
              "only independently settled recovery replaces stale checkpoint");
        if (scene == TuneRecoveryScene::Stable)
            Check(result.outcome == AuthOutcome::Succeeded && bindings == 3, "recovered tune retains all identity/PAD evidence");
        else if (scene == TuneRecoveryScene::PadFailure || scene == TuneRecoveryScene::IdentityReject)
            Check(result.outcome == AuthOutcome::Failed && bindings > 0, "settled exposure cannot bypass identity or PAD rejection");
        else if (scene == TuneRecoveryScene::Cancel || scene == TuneRecoveryScene::Disconnect)
            Check(result.outcome == AuthOutcome::Cancelled && bindings == 0,
                  "resumed settling aborts before binding on cancellation or disconnect");
        else if (scene == TuneRecoveryScene::Frozen)
            Check(result.outcome == AuthOutcome::Failed &&
                      result.errorMessage == L"摄像头画面已中断，请检查连接后重试" && bindings == 0,
                  "source stalls during exposure recovery fail before binding or the global deadline");
        if (round == 1)
            Check(writes.size() == startWrites, "unchanged scene retry does not undo recovered exposure");
    }
    g_minDetectLuma = 0;
    g_padScore = 1.0f;
    std::printf("Interrupted tune recovery scene=%d: checks complete\n", static_cast<int>(scene));
}

void TestTuneRecoveries() {
    for (auto scene : {TuneRecoveryScene::Stable, TuneRecoveryScene::PadFailure,
                       TuneRecoveryScene::IdentityReject, TuneRecoveryScene::Cancel,
                       TuneRecoveryScene::Disconnect, TuneRecoveryScene::Drift,
                       TuneRecoveryScene::Frozen}) TestInterruptedTuneRecovery(scene);
}

enum class SeedScene { Manual, Auto, UnknownMode, Drift, Dark, Bright,
                       Expired, ControlWrite, PadFailure, IdentityReject, Cancel, Duplicate };

void TestManualWarmupSeed(SeedScene scene = SeedScene::Manual, int rotation = 0,
                          int unlockFrames = 3, bool driverOwned = false) {
    g_embeddingCalls = 0;
    g_detectCalls = 0;
    g_padScore = scene == SeedScene::PadFailure ? 0.0f : 1.0f;
    unsigned long long sequence = 0;
    unsigned int bindings = 0;
    int firstMarker = 0;
    bool wrote = false, cancelled = false;
    bool duplicateReturned = false;
    std::vector<int> markers;
    std::vector<Clock::time_point> grabs;
    const auto result = Run(unlockFrames,
        [&](const std::vector<float>&, unsigned int, float, float, float) {
            if (bindings++ == 0) firstMarker = g_lastEmbeddingMarker;
            markers.push_back(g_lastEmbeddingMarker);
            if (scene == SeedScene::IdentityReject)
                return BindingDecision{BindingDecisionKind::Reject, L"test identity rejection"};
            return BindingDecision{BindingDecisionKind::Accept, {}};
        }, [&] { return cancelled; }, [] { return false; }, ipc::AUTH_TIMEOUT_SECONDS,
        [] { return false; }, [&](AuthPipelineCallbacks& callbacks, AuthPipelineConfig& config) {
            config.cameraRotation = rotation;
            config.exposureControl = !driverOwned;
            callbacks.sensorKnobs.exposureIsManual = [&](bool& manual) {
                Check(!driverOwned, "driver mode never queries the sensor");
                manual = scene != SeedScene::Auto && !wrote;
                return scene != SeedScene::UnknownMode;
            };
            if (scene == SeedScene::Auto || scene == SeedScene::ControlWrite) {
                callbacks.sensorKnobs.exposureGet = [](long& value) { value = -8; return true; };
                callbacks.sensorKnobs.exposureSetAuto = [&](long) { wrote = true; return true; };
            }
            callbacks.grabFrame = [&](FrameImage& frame, unsigned long long& seq) {
                if (sequence == 1) {
                    const auto deadline = Clock::now() + std::chrono::seconds(1);
                    while (g_detectCalls == 0 && Clock::now() < deadline)
                        std::this_thread::yield();
                    // Simulate a slower camera cadence, letting the first
                    // asynchronous detection finish before sample two.
                    if (driverOwned) {
                        while (!g_embeddingCalls && Clock::now() < deadline)
                            std::this_thread::yield();
                        Check(g_embeddingCalls == 1, "first embedding starts before sample two");
                    }
                    std::this_thread::sleep_for(std::chrono::milliseconds(
                        scene == SeedScene::Expired ? 450 : 40));
                    if (scene == SeedScene::Cancel) cancelled = true;
                    if (scene == SeedScene::Duplicate && !duplicateReturned) {
                        duplicateReturned = true;
                        frame = FrameImage(160, 160);
                        for (size_t i = 0; i < frame.size(); ++i) frame[i] = RgbPixel(80, 80, 80);
                        seq = sequence;
                        return true;
                    }
                }
                frame = FrameImage(160, 160);
                for (size_t i = 0; i < frame.size(); ++i) frame[i] = RgbPixel(80, 80, 80);
                seq = ++sequence;
                if (sequence == 2) {
                    const unsigned char luma = scene == SeedScene::Drift ? 95
                        : scene == SeedScene::Dark ? 45 : scene == SeedScene::Bright ? 125 : 80;
                    // Change only the face ROI; the whole-frame warmup still
                    // opens, so this exercises the separate face drift guard.
                    for (long y = 20; y < 120; ++y)
                        for (long x = 20; x < 120; ++x) frame(y, x) = RgbPixel(luma, luma, luma);
                }
                const RgbPixel marker(static_cast<unsigned char>(seq), 80, 80);
                frame(0, 0) = frame(0, 159) = frame(159, 0) = frame(159, 159) = marker;
                grabs.push_back(Clock::now());
                return true;
            };
        });
    if (scene == SeedScene::Cancel) {
        Check(result.outcome == AuthOutcome::Cancelled && bindings == 0,
              "cancellation at the stable gate releases async detection without binding");
    } else {
        const bool mayReuse = scene == SeedScene::Manual || scene == SeedScene::Auto ||
            scene == SeedScene::PadFailure || scene == SeedScene::IdentityReject ||
            scene == SeedScene::Duplicate || scene == SeedScene::ControlWrite;
        Check(!wrote,"usable warmup does not switch exposure mode");
        if (driverOwned)
            Check(g_embeddingCalls == static_cast<int>(bindings) + (mayReuse ? 0 : 1),
                  "reuse only the matching embedding and discard speculative misses");
        Check(mayReuse ? firstMarker == 1 : firstMarker > 1,
              "only stable known-mode, fresh, unchanged warmup evidence is reused");
        if (scene == SeedScene::IdentityReject) {
            Check(result.outcome == AuthOutcome::Failed && bindings == 1 && result.errorMessage == L"test identity rejection",
                  "reused seed cannot bypass identity rejection");
        } else if (scene == SeedScene::PadFailure) {
            Check(result.outcome == AuthOutcome::Failed &&
                      bindings == static_cast<unsigned int>(BindingCountRequired(unlockFrames)),
                  "reused seed cannot bypass failed PAD");
        } else {
            Check(result.outcome == AuthOutcome::Succeeded &&
                      bindings == static_cast<unsigned int>(BindingCountRequired(unlockFrames)),
                  "warmup seed preserves every identity binding the tier requires");
        }
        for (size_t i = 1; i < markers.size(); ++i) {
            Check(markers[i] > markers[i - 1], "reused seed bindings use increasing distinct frames");
            Check(grabs[markers[i] - 1] - grabs[markers[i - 1] - 1] >= std::chrono::milliseconds(60),
                  "reused seed retains at least 60ms between bound-frame captures");
        }
    }
    g_padScore = 1.0f;
    std::printf("Warmup seed scene=%d rotation=%d frames=%d: first=%d, bindings=%u, success=%d\n",
                static_cast<int>(scene), rotation, unlockFrames, firstMarker, bindings, result.outcome == AuthOutcome::Succeeded);
}

// Exit while SCRFD still owns its input. Preparation must join before Run
// returns, and neither cancellation nor expiry may produce identity evidence.
void TestPendingWarmupExit(bool expireDeadline) {
    g_detectCalls = 0;
    g_detectionDelayMs = 100;
    unsigned int bindings = 0;
    const auto result = Run(3,
        [&](const std::vector<float>&, unsigned int, float, float, float) {
            ++bindings;
            return BindingDecision{BindingDecisionKind::Accept, {}};
        }, [&] { return !expireDeadline && g_detectCalls.load() > 0; },
        [] { return false; }, ipc::AUTH_TIMEOUT_SECONDS,
        [] { return false; }, [&](AuthPipelineCallbacks&, AuthPipelineConfig& config) {
            if (expireDeadline) config.authDeadline = ipc::MakeAuthDeadline(30);
        });
    Check(g_detectCalls > 0 && g_activeDetections == 0,
          "pending warmup detection is joined before the pipeline returns");
    Check(bindings == 0 && result.outcome ==
          (expireDeadline ? AuthOutcome::TimedOut : AuthOutcome::Cancelled),
          "pending warmup exit preserves the shared deadline/cancel terminal state");
    g_detectionDelayMs = 0;
}

void TestWarmupSeeds() {
    TestPendingWarmupExit(false);
    TestPendingWarmupExit(true);
    for (auto scene : {SeedScene::Manual, SeedScene::Auto, SeedScene::UnknownMode,
                       SeedScene::Drift, SeedScene::Dark, SeedScene::Bright,
                       SeedScene::Expired, SeedScene::ControlWrite, SeedScene::PadFailure,
                       SeedScene::IdentityReject, SeedScene::Cancel, SeedScene::Duplicate})
        TestManualWarmupSeed(scene);
    TestManualWarmupSeed(SeedScene::Manual, 90);
    TestManualWarmupSeed(SeedScene::Drift, 90);
    TestManualWarmupSeed(SeedScene::Manual, 0, 5);
    TestManualWarmupSeed(SeedScene::Manual, 0, 2);
    for (auto scene : {SeedScene::Auto, SeedScene::Drift, SeedScene::Dark,
                       SeedScene::Bright, SeedScene::Expired, SeedScene::PadFailure,
                       SeedScene::IdentityReject, SeedScene::Cancel, SeedScene::Duplicate})
        TestManualWarmupSeed(scene, 0, 3, true);
    TestManualWarmupSeed(SeedScene::Auto, 90, 2, true);
    TestManualWarmupSeed(SeedScene::Auto, 0, 5, true);
}
} // namespace

int main(int argc, char** argv) {
    FrameImage edge(64, 64);
    for (long y = 0; y < 64; ++y)
        for (long x = 0; x < 64; ++x)
            edge(y, x) = x < 32 ? RgbPixel(0,0,0) : RgbPixel(255,255,255);
    Check(RegionSharpness(edge, -1, -1, 64, 64) > 0 &&
          RegionSharpness(edge, 0, 0, 24, 24) == -1,
          "sharpness clips border samples and marks small regions unavailable");
    if (argc == 2 && std::strcmp(argv[1], "--recognition-first") == 0) {
        TestRecognitionFirst();
        return g_failures == 0 ? 0 : 1;
    }
    if (argc == 2 && std::strcmp(argv[1], "--camera-stall") == 0) {
        TestCameraStallReportsBeforeAuthTimeout();
        TestShortCameraGapRecovers();
        TestCameraStallPreparationAndCancellation();
        TestFrozenCameraHonorsTimeout();
        TestFrozenCameraHonorsDisconnect();
        return g_failures == 0 ? 0 : 1;
    }
    if (argc == 2 && std::strcmp(argv[1], "--bright-fallback") == 0) {
        TestBrightFallbackFinishesBeforeBinding();
        return g_failures == 0 ? 0 : 1;
    }
    if (argc == 2 && std::strcmp(argv[1], "--tune-recovery") == 0) {
        TestTuneRecoveries();
        return g_failures == 0 ? 0 : 1;
    }
    if (argc == 2 && std::strcmp(argv[1], "--warmup-seed") == 0) {
        TestWarmupSeeds();
        return g_failures == 0 ? 0 : 1;
    }
    TestExposureOptOut();
    TestBrightFallbackFinishesBeforeBinding();
    TestTuneRecoveries();
    TestWarmupSeeds();
    TestNoFaceDarkRecovery();
    TestRecognitionFirst();
    TestReconnectWithIneffectiveGain(false);
    TestReconnectWithIneffectiveGain(true);
    TestReconnectWithIneffectiveGain(false,true);
    if (argc == 2 && std::strcmp(argv[1], "--dark-recovery") == 0)
        return g_failures == 0 ? 0 : 1;
    TestNoFaceDarkRecovery(false, true, ipc::AUTH_TIMEOUT_SECONDS, false, true);
    TestNoFaceDarkRecovery(true);
    TestNoFaceDarkRecovery(false, false);
    TestNoFaceDarkRecovery(false, true, 1);
    TestNoFaceDarkRecovery(false, true, ipc::AUTH_TIMEOUT_SECONDS, true);
    TestPersistentMissAfterPartialEvidence(3, 1);
    TestPersistentMissAfterPartialEvidence(3, 2);
    TestPersistentMissAfterPartialEvidence(5, 2);
    TestPersistentMissAfterPartialEvidence(2, 1);
    TestTransientMissRecovers(3);
    TestTransientMissRecovers(5);
    TestTransientMissRecovers(2);
    TestRecoveryResetsClockInPipeline();
    TestPadFailureRemainsPadFailure();
    TestUltraFastTierEvidence();
    TestIdentityRejectRemainsTerminal();
    TestInvalidPadRemainsTerminal();
    TestCancelDuringIdentityRetry();
    TestPacingSkipsStaleFramesAndRetainsRetryAnchor();
    TestFrozenCameraHonorsTimeout();
    TestCameraStallReportsBeforeAuthTimeout();
    TestShortCameraGapRecovers();
    TestCameraStallPreparationAndCancellation();
    TestFrozenCameraHonorsDisconnect();
    TestPreparationConsumesAuthBudget();
    TestExpiredHostDeadlineNeverBinds();
    if (g_failures == 0) std::puts("AuthPipelineTest: all checks passed");
    return g_failures == 0 ? 0 : 1;
}
