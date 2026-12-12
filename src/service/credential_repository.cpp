#include "credential_repository.h"
#include "../common/logger.h"
#include "../common/dpapi_util.h"
#include "../common/json_util.h"
#include "../common/time_util.h"
#include <sstream>
#include <ctime>

namespace facelogin {

CredentialRepository::CredentialRepository(const std::wstring& directory) {
    m_store.SetDataDir(directory);
    InitializeCriticalSection(&m_lock);
}

CredentialRepository::~CredentialRepository() {
    StopLearning();
    DeleteCriticalSection(&m_lock);
}

bool CredentialRepository::Initialize(const AppConfig& config) {
    bool ok = DpapiUtil::IsSystemContext() && m_store.ValidateStartupFiles();
    if (ok) {
        // A failed cleanup leaves the durable deny list in force.
        m_store.RetryPendingWithdrawals();
        ok = m_store.LoadDatabase();
    }
    m_store.ReleasePlaintext();
    if (!ok) {
        FACELOGIN_ERROR(L"Failed to initialize credential database");
        return false;
    }
    FACELOGIN_INFO(L"Loaded %zu registered user(s)", m_store.GetUserCount());
    ConfigureLearning(config);
    return true;
}

bool CredentialRepository::Administer(bool invalidateLearning, const std::function<bool()>& operation) {
    // Join outside the lock. A pending commit may itself be waiting for it.
    if (invalidateLearning) StopLearning();
    EnterCriticalSection(&m_lock);
    const bool ok = operation();
    m_store.ReleasePlaintext();
    LeaveCriticalSection(&m_lock);
    if (invalidateLearning) StartLearning();
    return ok;
}

bool CredentialRepository::Execute(const std::wstring& sid, const enrollment::Request& request,
                                   enrollment::Snapshot& snapshot) {
    const bool write = request.operation != enrollment::Operation::Query;
    return Administer(write, [&] {
        const bool ok = enrollment::Execute(m_store, sid, request, snapshot);
        if (!ok && write) m_store.LoadDatabase(); // discard any uncommitted edit
        return ok;
    });
}

bool CredentialRepository::Delete(const std::wstring& sid, uint32_t faceId) {
    return Administer(true, [&] { return m_store.DeletePersistedFace(sid, faceId); });
}

bool CredentialRepository::Withdraw(const std::wstring& sid) {
    return Administer(true, [&] { return m_store.WithdrawPersistedAccount(sid); });
}

void CredentialRepository::RetryWithdrawals() {
    EnterCriticalSection(&m_lock);
    const bool pending = m_store.HasPendingWithdrawals();
    LeaveCriticalSection(&m_lock);
    if (pending) Administer(true, [&] { return m_store.RetryPendingWithdrawals(); });
}

bool CredentialRepository::Reload() {
    const bool ok = Administer(false, [&] { return m_store.LoadDatabase(); });
    if (m_learner) m_learner->ResetEraWindows();
    return ok;
}

CredentialRepository::Round::Round(CredentialRepository& owner)
    : store(owner.m_store), lock(owner.m_lock) {
    EnterCriticalSection(&lock);
    const auto start = std::chrono::steady_clock::now();
    valid = store.RestorePlaintext();
    decryptMs = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
}

CredentialRepository::Round::~Round() {
    store.ReleasePlaintext();
    LeaveCriticalSection(&lock);
}

std::optional<CredentialStore::IdentityMatch> CredentialRepository::Round::Match(
    const std::vector<float>& embedding, float threshold, float& distance) {
    if (!valid) return {};
    return store.FindBestIdentity(embedding.data(), embedding.size(), threshold, &distance);
}

std::vector<CredentialStore::AccountFaceDistance> CredentialRepository::Round::Distances(
    const std::wstring& sid, const std::vector<float>& embedding) {
    if (!valid) return {};
    return store.GetAccountFaceDistances(sid, embedding.data(), embedding.size());
}

std::optional<CredentialStore::MatchResult> CredentialRepository::Round::Credential(
    const CredentialStore::IdentityMatch& identity) {
    if (!valid) return {};
    return store.LoadCredentialForSid(identity.sid, identity.distance);
}

void CredentialRepository::ConfigureLearning(const AppConfig& config) {
    m_learning.enabled = config.ema_learning;
    m_learning.alpha = config.learning_alpha;
    m_learning.distanceGate = config.learning_distance_gate;
    m_learning.normFloor = config.learning_norm_floor;
    m_learning.minIntervalSec = config.learning_min_interval_sec;
    if (!m_learning.enabled) StopLearning();
    else if (m_learner) m_learner->UpdateConfig(m_learning);
    else StartLearning();
}

void CredentialRepository::StartLearning() {
    if (!m_learning.enabled) return;
    TemplateLearner::Hooks hooks;
    hooks.fetchTemplate = [this](const std::wstring& sid, uint32_t faceId,
                                 TemplateLearner::TemplateSnapshot& out) {
        Round access(*this);
        if (!access.valid) return false;
        for (const auto& user : m_store.GetUsers()) {
            if (user.sid != sid) continue;
            for (const auto& face : user.faces) {
                if (face.id != faceId) continue;
                out.embedding = face.embedding;
                out.nominalYaw = face.nominalYaw;
                out.nominalPitch = face.nominalPitch;
                return true;
            }
        }
        return false;
    };
    hooks.commit = [this](const LearningSample& sample, const std::vector<float>& blended, float) {
        Round access(*this);
        if (!access.valid || !m_store.UpdateTemplateFace(sample.sid, sample.faceId, blended)) return false;
        // Commit on the learner thread before resealing. No dirty plaintext
        // may be kept alive between the update and a later timer tick.
        const int today = LocalDayStamp();
        if (!m_store.SaveDatabase(m_learningBakDay != today)) {
            FACELOGIN_ERROR(L"Template update could not be persisted");
            return false;
        }
        m_learningBakDay = today;
        return true;
    };
    m_learner = std::make_unique<TemplateLearner>(m_learning, std::move(hooks));
}

void CredentialRepository::SubmitLearningCandidate(const LearningSample& best) {
    if (best.faceId && m_learner) m_learner->Enqueue(best);
}

// LEARNING_STATUS body. Compact single-message JSON (short keys, no pretty
// printing): the public pipe has no fragmentation, so the payload has to
// stay well inside the client's fixed read buffer.
std::wstring CredentialRepository::BuildLearningStatusJson() const {
    auto localTime = [](std::chrono::system_clock::time_point tp,
                        wchar_t* buf, size_t len) {
        const std::time_t tt = std::chrono::system_clock::to_time_t(tp);
        std::tm localTm{};
        if (localtime_s(&localTm, &tt) != 0) {
            wcsncpy_s(buf, len, L"?", _TRUNCATE);
            return;
        }
        swprintf_s(buf, len, L"%04d-%02d-%02d %02d:%02d:%02d",
                   localTm.tm_year + 1900, localTm.tm_mon + 1, localTm.tm_mday,
                   localTm.tm_hour, localTm.tm_min, localTm.tm_sec);
    };

    std::wostringstream ss;
    ss << L"{\"enabled\":" << (m_learning.enabled ? L"true" : L"false")
       << L",\"gate_cap\":" << m_learning.distanceGate
       << L",\"alpha\":" << m_learning.alpha
       << L",\"interval\":" << m_learning.minIntervalSec;

    ss << L",\"faces\":[";
    bool first = true;
    if (m_learner) {
        for (const LearningFaceStatus& st : m_learner->FaceStatuses()) {
            if (!first) ss << L",";
            first = false;
            wchar_t last[24] = L"";
            if (st.hadAccept) localTime(st.lastAccept, last, 24);
            // Slot-level era window (2026-09-05): the p20 of THIS slot's
            // processed distances, or -1 while it holds fewer than 5 entries
            // (the gate then falls back to the account's pooled window).
            ss << L"{\"user\":\"" << JsonEscape(st.username) << L"\""
               << L",\"face\":" << st.faceId
               << L",\"label\":\"" << JsonEscape(st.faceLabel) << L"\""
               << L",\"total\":" << st.acceptedTotal
               << L",\"today\":" << st.acceptedToday
               << L",\"last\":\"" << last << L"\""
               << L",\"era_p20\":" << st.eraP20
               << L",\"era_rounds\":" << st.eraRounds
               << L"}";
        }
    }
    ss << L"]";

    ss << L",\"recent\":[";
    first = true;
    if (m_learner) {
        for (const LearningEvent& ev : m_learner->RecentEvents(24)) {
            if (!first) ss << L",";
            first = false;
            wchar_t t[24] = L"";
            localTime(ev.time, t, 24);
            ss << L"{\"t\":\"" << t << L"\""
               << L",\"user\":\"" << JsonEscape(ev.username) << L"\""
               << L",\"face\":" << ev.faceId
               << L",\"label\":\"" << JsonEscape(ev.faceLabel) << L"\""
               << L",\"ok\":" << (ev.accepted ? L"true" : L"false")
               << L",\"reason\":\"" << (ev.reason ? ev.reason : L"") << L"\""
               << L",\"d\":" << ev.distance
               << L",\"gate\":" << ev.gate;
            if (ev.accepted) ss << L",\"alpha\":" << ev.alphaUsed;
            ss << L"}";
        }
    }
    ss << L"]}";
    return ss.str();
}

} // namespace facelogin
