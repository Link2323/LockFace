#include "enrollment_accounts.h"
#include "../common/logger.h"
#include "../common/json_util.h"
#include <sstream>
#include <utility>

namespace facelogin {
EnrollmentAccounts::EnrollmentAccounts(const std::wstring&,
    session_identity::SessionIdentity identity, const EnrollmentServiceClient& serviceClient)
    : m_identity(std::move(identity)), m_serviceClient(serviceClient) {}

bool EnrollmentAccounts::QueryAccount(enrollment::Snapshot& account) const {
    enrollment::Request request;
    request.sid = session_identity::GetCurrentProcessUserSid();
    return !request.sid.empty() && m_serviceClient.AccountRequest(request, account);
}

bool EnrollmentAccounts::SaveTemplates(const std::vector<EnrollmentTemplate>& templates,
    const std::wstring& password, const std::wstring& label, bool append,
    EnrollmentSaveOutcome& outcome) {
    outcome = {};
    m_saveStatus = "failed";
    if (templates.empty() || templates.size() > kMaxFacesPerUser) return false;
    const auto sid = session_identity::GetCurrentProcessUserSid();
    if (sid.empty() || (append && sid != m_identity.sid)) return false;
    enrollment::Snapshot current;
    if (!QueryAccount(current)) return false;
    enrollment::Request request;
    request.operation = enrollment::Operation::SaveTemplates;
    request.sid = sid;
    request.username = m_identity.username;
    request.upn = m_identity.upn;
    request.replace = templates.size() > 1;
    if (!current.found && (password.empty() ||
        !m_serviceClient.ProtectPassword(password, request.encryptedPassword))) return false;
    request.faces.reserve(templates.size());
    for (const auto& prepared : templates) {
        FaceRecord face;
        face.embedding = prepared.embedding;
        face.label = templates.size() > 1 || label.empty() ? prepared.label : label;
        face.nominalYaw = static_cast<float>(prepared.targetYaw);
        face.nominalPitch = 0;
        request.faces.push_back(std::move(face));
    }
    enrollment::Snapshot saved;
    const bool confirmed = m_serviceClient.AccountRequest(request, saved);
    outcome.persisted = confirmed;
    m_saveStatus = confirmed ? "saved" : "failed";
    return confirmed;
}

std::string EnrollmentAccounts::AccountSnapshotJson(bool repair) const {
    enrollment::Snapshot account;
    if (!QueryAccount(account)) return R"({"ok":false})";
    if (repair && account.found) {
        // Repair a legacy machine SID and/or an empty MSA UPN in one request.
        // Never overwrite a different user SID or a non-empty UPN.
        const auto sid = session_identity::GetCurrentProcessUserSid();
        const bool repairSid = !sid.empty() && sid != account.sid &&
            session_identity::SidIsUserAccount(sid) && !session_identity::SidIsUserAccount(account.sid);
        const auto current = session_identity::ReadSessionIdentity();
        const bool repairUpn = (account.sid == sid || repairSid) && account.upn.empty() &&
            current.accountType == "msa" && !current.upn.empty();
        if (repairSid || repairUpn) {
            enrollment::Snapshot saved;
            if (!WriteIdentity(account, repairUpn ? current.upn : account.upn, {}, saved))
                return R"({"ok":false})";
            account = std::move(saved);
        }
    }
    const auto change = AccountChangeFor(account);
    std::ostringstream js;
    js << "{\"ok\":true,\"state\":" << change.state;
    if (change.state == 2) js << ",\"upn\":\"" << JsonEscapeUtf8(change.currentUpn) << "\"";
    js << ",\"faces\":[";
    for (size_t i = 0; i < account.faces.size(); ++i) {
        if (i) js << ",";
        js << "{\"id\":" << account.faces[i].id << ",\"label\":\""
           << JsonEscapeUtf8(account.faces[i].label) << "\"}";
    }
    js << "]}";
    return js.str();
}

bool EnrollmentAccounts::DeleteFace(int faceId) {
    m_saveStatus = "failed";
    if (faceId <= 0) return false;
    const bool confirmed = m_serviceClient.DeleteEnrollment(session_identity::GetCurrentProcessUserSid(), static_cast<uint32_t>(faceId));
    m_saveStatus = confirmed ? "saved" : "failed";
    return confirmed;
}

bool EnrollmentAccounts::ClearAllFaces() {
    const bool confirmed = m_serviceClient.DeleteEnrollment(session_identity::GetCurrentProcessUserSid());
    m_saveStatus = confirmed ? "saved" : "failed";
    return confirmed;
}

bool EnrollmentAccounts::WithdrawConsent() {
    const bool confirmed = m_serviceClient.WithdrawConsent(session_identity::GetCurrentProcessUserSid());
    m_saveStatus = confirmed ? "saved" : "failed";
    return confirmed;
}

bool EnrollmentAccounts::RenameFace(int faceId, const std::wstring& label) {
    m_saveStatus = "failed";
    if (faceId <= 0) return false;
    enrollment::Request request;
    request.operation = enrollment::Operation::Rename;
    request.sid = session_identity::GetCurrentProcessUserSid();
    request.faceId = static_cast<uint32_t>(faceId);
    request.label = label;
    enrollment::Snapshot saved;
    const bool confirmed = !request.sid.empty() && m_serviceClient.AccountRequest(request, saved);
    m_saveStatus = confirmed ? "saved" : "failed";
    return confirmed;
}

EnrollmentAccounts::AccountChange EnrollmentAccounts::AccountChangeFor(const enrollment::Snapshot& account) const {
    AccountChange change;
    const auto current = session_identity::ReadSessionIdentity();
    if (current.accountType != "local" && current.accountType != "msa") return change;
    if (!account.found) return change;
    change.currentUpn = current.upn;
    if (current.accountType == "local" && session_identity::HasUpn(account.upn)) change.state = 1;
    else if (current.accountType == "msa" && account.upn != current.upn) change.state = 2;
    return change;
}

bool EnrollmentAccounts::WriteIdentity(const enrollment::Snapshot& account,
    const std::wstring& upn, const std::vector<uint8_t>& password, enrollment::Snapshot& saved) const {
    if (!account.found) return false;
    enrollment::Request request;
    request.operation = enrollment::Operation::UpdateIdentity;
    request.previousSid = account.sid;
    request.sid = session_identity::GetCurrentProcessUserSid();
    request.username = m_identity.username;
    request.upn = upn;
    request.encryptedPassword = password;
    return !request.sid.empty() && m_serviceClient.AccountRequest(request, saved);
}

bool EnrollmentAccounts::UpdateIdentity(const enrollment::Snapshot& account,
    const std::wstring& upn, const std::vector<uint8_t>& password) {
    enrollment::Snapshot saved;
    const bool confirmed = WriteIdentity(account, upn, password, saved);
    m_saveStatus = confirmed ? "saved" : "failed";
    return confirmed;
}

bool EnrollmentAccounts::RefreshAccountIdentity(const std::wstring& password) {
    enrollment::Snapshot account;
    if (password.empty() || !QueryAccount(account)) return false;
    const auto change = AccountChangeFor(account);
    if (!change.state || !session_identity::ValidatePassword(m_identity, password)) return false;
    std::vector<uint8_t> encrypted;
    if (!m_serviceClient.ProtectPassword(password, encrypted)) return false;
    return UpdateIdentity(account, change.state == 2 ? change.currentUpn : L"", encrypted);
}

bool EnrollmentAccounts::ClearStaleAccountUpn() {
    enrollment::Snapshot account;
    if (!QueryAccount(account) || AccountChangeFor(account).state != 1 ||
        account.upn.find(L'@') == std::wstring::npos) return false;
    return UpdateIdentity(account, L"");
}
} // namespace facelogin
