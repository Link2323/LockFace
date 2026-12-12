#pragma once

#include <windows.h>
#include "../common/recognizer_profile.h"
#include "../common/ipc_protocol.h"

#include <cstdint>
#include <string>
#include <vector>

namespace facelogin::auth_worker {

inline constexpr uint32_t kProtocolMagic = 0x4B574C46; // "FLWK"
// v10: WorkerConfig appends exposureControl (U32 0/1).
// v9: WorkerConfig.fastUnlock (I32 0/1) became unlockFrames (I32 5/3/2) at
// the same trailing position — three unlock tiers (strict 5 / standard 3 /
// ultra-fast 2, AppConfig unlock_frames; binding probes = tier count except
// the 5-frame tier binds 1/3/5). v8: pinned SFace 128-D probes; mixed
// R50/SFace binaries fail version checks.
// v7: WorkerConfig gained the trailing fastUnlock flag (fast unlock mode:
// 3 counted PAD frames, every frame binds — AppConfig fast_unlock). v6:
// WorkerConfig dropped the lowLightEnhance flag (recognizer-side
// low-light stretch deleted 2026-09-13 — the sensor-level exposure
// governor owns dark scenes now; face-service.md). v5: MatchProbe gained
// two trailing floats — the frame's yaw/pitch pose estimates (progressive-
// learning pose-cone gate, docs/work/in-progress/progressive-learning-v2.md §3). v4
// appended the pre-normalization recognizer norm.
inline constexpr uint16_t kProtocolVersion = 10;
inline constexpr uint32_t kMaxPayloadBytes = 16 * 1024;
inline constexpr uint32_t kEmbeddingDimension = static_cast<uint32_t>(kRecognizerDimension);
// The recognizer L2-normalizes every production embedding before it crosses
// the worker boundary. Keep a little numerical tolerance, but reject zero,
// denormalized and attacker-scaled vectors before the parent matcher sees them.
inline constexpr float kMinEmbeddingNorm = 0.90f;
inline constexpr float kMaxEmbeddingNorm = 1.10f;
inline constexpr float kMaxAuthTimingMs = 120000.0f;
inline constexpr float kAuthTimingConsistencyToleranceMs = 10.0f;

enum class MessageType : uint16_t {
    Hello = 1,
    Init = 2,
    Ready = 3,
    StartAuth = 4,
    Status = 5,
    MatchProbe = 6,
    MatchAccept = 7,
    MatchRetry = 8,
    MatchReject = 9,
    AuthSucceeded = 10,
    AuthFailed = 11,
    AuthTimedOut = 12,
    Fatal = 13,
    Cancel = 14,
};

enum class ReadStatus {
    Ok,
    Timeout,
    Closed,
    Invalid,
    IoError,
};

#pragma pack(push, 1)
struct MessageHeader {
    uint32_t magic = kProtocolMagic;
    uint16_t version = kProtocolVersion;
    uint16_t type = 0;
    uint64_t requestId = 0;
    uint32_t payloadSize = 0;
};
#pragma pack(pop)
static_assert(sizeof(MessageHeader) == 20, "worker protocol header layout changed");

struct Message {
    MessageType type = MessageType::Fatal;
    uint64_t requestId = 0;
    std::vector<uint8_t> payload;
};

// Pure parent-side state machine for one authentication exchange. Keeping the
// request-id and binding-order checks here makes the fail-closed rules directly
// unit-testable instead of duplicating ad-hoc counters in the supervisor.
// expectedBindings comes from the tier the worker was spawned with (3 for the
// 5- and 3-frame tiers, 2 for the ultra-fast tier); any invalid value clamps
// to 3 — the stricter direction.
class AuthExchangeValidator {
public:
    AuthExchangeValidator(uint64_t requestId, unsigned int expectedBindings = 3)
        : m_requestId(requestId),
          m_expectedBindings(expectedBindings == 2 ? 2 : 3) {}

    bool HasExpectedRequestId(uint64_t requestId) const {
        return requestId == m_requestId;
    }
    bool IsExpectedProbe(unsigned int bindingIndex) const {
        return m_acceptedBindings < m_expectedBindings &&
               bindingIndex == m_acceptedBindings;
    }
    bool AcceptProbe(unsigned int bindingIndex) {
        if (!IsExpectedProbe(bindingIndex)) return false;
        ++m_acceptedBindings;
        return true;
    }
    bool CanSucceed() const { return m_acceptedBindings == m_expectedBindings; }
    unsigned int AcceptedBindings() const { return m_acceptedBindings; }

private:
    uint64_t m_requestId = 0;
    unsigned int m_expectedBindings = 3;
    unsigned int m_acceptedBindings = 0;
};

class PayloadWriter {
public:
    void WriteU32(uint32_t value);
    void WriteI32(int32_t value);
    void WriteFloat(float value);
    void WriteWString(const std::wstring& value);
    void WriteFloatVector(const std::vector<float>& value);
    const std::vector<uint8_t>& Data() const { return m_data; }

private:
    std::vector<uint8_t> m_data;
};

class PayloadReader {
public:
    explicit PayloadReader(const std::vector<uint8_t>& data) : m_data(data) {}

    bool ReadU32(uint32_t& value);
    bool ReadI32(int32_t& value);
    bool ReadFloat(float& value);
    bool ReadWString(std::wstring& value, uint32_t maxChars = 2048);
    bool ReadFloatVector(std::vector<float>& value, uint32_t maxValues);
    bool Done() const { return m_offset == m_data.size(); }

private:
    bool ReadBytes(void* destination, size_t size);

    const std::vector<uint8_t>& m_data;
    size_t m_offset = 0;
};

// Owns one read and one write end of the private parent/worker channels.
class Channel {
public:
    Channel() = default;
    Channel(HANDLE readHandle, HANDLE writeHandle);
    ~Channel();
    Channel(const Channel&) = delete;
    Channel& operator=(const Channel&) = delete;
    Channel(Channel&& other) noexcept;
    Channel& operator=(Channel&& other) noexcept;

    bool IsValid() const;
    bool Write(MessageType type, uint64_t requestId,
               const std::vector<uint8_t>& payload = {});
    ReadStatus Read(Message& message, DWORD timeoutMs,
                    DWORD pollIntervalMs = 5);
    void Close();

private:
    ReadStatus WaitForBytes(DWORD bytes, DWORD timeoutMs,
                            DWORD pollIntervalMs) const;
    ReadStatus ReadExact(void* destination, DWORD bytes, DWORD timeoutMs,
                         DWORD pollIntervalMs) const;
    bool WriteExact(const void* source, DWORD bytes) const;

    HANDLE m_read = INVALID_HANDLE_VALUE;
    HANDLE m_write = INVALID_HANDLE_VALUE;
};

struct WorkerConfig {
    int cameraRotation = 0;
    float antiSpoofThreshold = 0.28f;
    int authTimeoutSeconds = ipc::AUTH_TIMEOUT_SECONDS;
    std::wstring cameraDevice;
    // v7 trailing field, re-typed in place at v9. Unlock tier: counted PAD
    // frames — 5 strict (binds 1/3/5), 3 standard (every frame binds),
    // 2 ultra-fast (every frame binds). Wire format: I32, one of {5,3,2}.
    int unlockFrames = 3;
    bool exposureControl = true;
};

// Success-path timing is returned with the terminal message so the worker can
// hand control back before doing any synchronous file logging. These values
// are diagnostic only and never participate in the authentication decision.
struct AuthTiming {
    float cameraInitMs = 0.0f;
    float pipelineMs = 0.0f;
    float totalMs = 0.0f;
};

std::vector<uint8_t> EncodeConfig(const WorkerConfig& config);
bool DecodeConfig(const std::vector<uint8_t>& payload, WorkerConfig& config);

std::vector<uint8_t> EncodeWString(const std::wstring& value);
bool DecodeWString(const std::vector<uint8_t>& payload, std::wstring& value,
                   uint32_t maxChars = 2048);

std::vector<uint8_t> EncodeMatchProbe(unsigned int bindingIndex,
                                      const std::vector<float>& embedding,
                                      float preNorm,
                                      float yawDeg,
                                      float pitchDeg);
bool DecodeMatchProbe(const std::vector<uint8_t>& payload,
                      unsigned int& bindingIndex,
                      std::vector<float>& embedding,
                      float& preNorm,
                      float& yawDeg,
                      float& pitchDeg);

std::vector<uint8_t> EncodeAuthTiming(const AuthTiming& timing);
bool DecodeAuthTiming(const std::vector<uint8_t>& payload, AuthTiming& timing);

} // namespace facelogin::auth_worker
