#pragma once

#include "secure_clear.h"
#include "recognizer_profile.h"

namespace facelogin {

// Maximum faces one account may enroll. Multi-angle enrollment uses up to 3
// (正面/左转/右转), so this is also the natural per-account limit. AddFace
// rejects when the account already has this many faces.
inline constexpr size_t kMaxFacesPerUser = 3;

// Sentinel for an in-memory face with no nominal angle. Any value
// outside the physical ±90° range means invalid; 1000 is preserved by
// serialization round-trips. Validity predicate:
// IsValidNominalAngle in face_align.h (physical angle domain).
inline constexpr float kNominalAngleInvalid = 1000.0f;

// One enrolled face for a user account. Each face carries a per-account
// id and a user-given label (defaults to L"脸N" where N = id). New ids reuse
// the smallest free slot (deleting #2 then re-adding gives #2 again), keeping
// the user-visible list compact.
//
// nominalYaw/nominalPitch: the enrollment POSE TARGET of this slot
// (kAngleTargets: 正面 0/0, 左转 +30/0, 右转 -30/0), not a measured average —
// a fixed target keeps the ±25° learning cones of the three slots disjoint
// even when the user under-turned (docs/work/in-progress/progressive-learning-v2.md §3).
// In-memory faces added without angles carry kNominalAngleInvalid; the learner's cone gate treats that as "no cone
// information" (pass) until re-enrollment.
struct FaceRecord {
    ~FaceRecord() { SecureClearVector(embedding); SecureClearWString(label); }
    FaceRecord() = default;
    FaceRecord(const FaceRecord&) = default;
    FaceRecord(FaceRecord&&) noexcept = default;
    FaceRecord& operator=(const FaceRecord& other) {
        if (this != &other) {
            SecureClearVector(embedding);
            SecureClearWString(label);
            id = other.id;
            label = other.label;
            embedding = other.embedding;
            nominalYaw = other.nominalYaw;
            nominalPitch = other.nominalPitch;
        }
        return *this;
    }
    FaceRecord& operator=(FaceRecord&& other) noexcept {
        if (this != &other) {
            SecureClearVector(embedding);
            SecureClearWString(label);
            id = other.id;
            label = std::move(other.label);
            embedding = std::move(other.embedding);
            nominalYaw = other.nominalYaw;
            nominalPitch = other.nominalPitch;
        }
        return *this;
    }
    uint32_t           id = 0;
    std::wstring       label;              // display name; "脸N" if user left blank
    std::vector<float> embedding;          // pinned SFace embedding is 128-D
    float              nominalYaw = kNominalAngleInvalid;
    float              nominalPitch = kNominalAngleInvalid;
};

} // namespace facelogin
