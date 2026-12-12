#pragma once

#include "enrollment_manager.h"
#include "template_learner.h"
#include "../common/config_util.h"
#include <memory>

namespace facelogin {

// Public-pipe thread owns administration and one round at a time. The learner
// is the only other reader/writer and never outlives the store or its lock.
class CredentialRepository {
public:
    explicit CredentialRepository(const std::wstring& directory);
    ~CredentialRepository();
    CredentialRepository(const CredentialRepository&) = delete;
    CredentialRepository& operator=(const CredentialRepository&) = delete;

    bool Initialize(const AppConfig& config);
    bool Execute(const std::wstring& sid, const enrollment::Request& request,
                 enrollment::Snapshot& snapshot);
    bool Delete(const std::wstring& sid, uint32_t faceId);
    bool Withdraw(const std::wstring& sid);
    void RetryWithdrawals();
    bool Reload();

    void ConfigureLearning(const AppConfig& config);
    void StopLearning() { m_learner.reset(); }
    void SubmitLearningCandidate(const LearningSample& best);
    std::wstring BuildLearningStatusJson() const;

    // All worker callbacks run synchronously on the pipe thread. A round
    // holds a stable snapshot until every credential has been delivered.
    class Round {
    public:
        explicit Round(CredentialRepository& owner);
        ~Round();
        Round(const Round&) = delete;
        Round& operator=(const Round&) = delete;
        bool valid = false;
        double decryptMs = 0;
        size_t Count() const { return valid ? store.GetUserCount() : 0; }
        std::optional<CredentialStore::IdentityMatch> Match(
            const std::vector<float>& embedding, float threshold, float& distance);
        std::vector<CredentialStore::AccountFaceDistance> Distances(
            const std::wstring& sid, const std::vector<float>& embedding);
        std::optional<CredentialStore::MatchResult> Credential(
            const CredentialStore::IdentityMatch& identity);
    private:
        CredentialStore& store;
        CRITICAL_SECTION& lock;
    };

private:
    bool Administer(bool invalidateLearning, const std::function<bool()>& operation);
    void StartLearning();
    CredentialStore m_store;
    CRITICAL_SECTION m_lock{};
    LearningConfig m_learning;
    int m_learningBakDay = 0;
    std::unique_ptr<TemplateLearner> m_learner;
};

} // namespace facelogin
