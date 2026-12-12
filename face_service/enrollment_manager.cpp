#include "enrollment_manager.h"
#include "../common/account_identity.h"
#include <algorithm>

namespace facelogin::enrollment {
namespace {
size_t OwnRecord(const CredentialStore& store, const std::wstring& caller) {
    auto index = store.FindUserIndex(caller);
    if (index < store.GetUsers().size()) return index;
    std::wstring domain, username;
    if (!account_identity::ResolveUserSid(caller, domain, username)) return store.GetUsers().size();
    // Repair historical machine-domain SIDs only when the SAM name matches
    // the authenticated user and the old SID does not resolve to a user.
    const auto& users = store.GetUsers();
    for (size_t i = 0; i < users.size(); ++i) {
        std::wstring oldDomain, oldUser;
        if (!users[i].username.empty() && _wcsicmp(users[i].username.c_str(), username.c_str()) == 0 &&
            !account_identity::ResolveUserSid(users[i].sid, oldDomain, oldUser)) return i;
    }
    return users.size();
}
}

bool Execute(CredentialStore& store, const std::wstring& callerSid,
             const Request& q, Snapshot& snapshot) {
    snapshot = {};
    if (callerSid.empty() || (!q.sid.empty() && q.sid != callerSid)) return false;
    if (!store.LoadDatabase()) return false;
    auto index = OwnRecord(store, callerSid);
    const bool exists = index < store.GetUsers().size();
    if (q.operation != Operation::Query) {
        std::wstring domain, username;
        if (!account_identity::ResolveUserSid(callerSid, domain, username)) return false;
        if (q.operation == Operation::SaveTemplates) {
            if (q.username.empty() || q.faces.empty() || q.faces.size() > kMaxFacesPerUser ||
                _wcsicmp(q.username.c_str(), username.c_str()) != 0) return false;
            for (const auto& f : q.faces) if (!ValidFace(f)) return false;
            if (exists && store.GetUsers()[index].sid != callerSid) return false; // repair first
            if (!exists && (q.encryptedPassword.empty() ||
                store.FindUserIndex(callerSid, q.upn, q.username) < store.GetUsers().size())) return false;
            // A lost response must not append the exact same captured template
            // again. Fresh captures have different vectors; replays are no-ops.
            const bool replay = exists && !q.replace && std::all_of(q.faces.begin(), q.faces.end(), [&](const FaceRecord& f) {
                const auto& stored = store.GetUsers()[index].faces;
                return std::any_of(stored.begin(), stored.end(), [&](const FaceRecord& old) {
                    return old.embedding == f.embedding && old.label == f.label &&
                        old.nominalYaw == f.nominalYaw && old.nominalPitch == f.nominalPitch;
                });
            });
            if (!replay) {
                if (exists && !q.replace && store.GetUsers()[index].faces.size() + q.faces.size() > kMaxFacesPerUser) return false;
                if (exists && q.replace && !store.ClearFacesForAccount(callerSid)) return false;
                for (const auto& f : q.faces) {
                    if (!store.AddFace(q.username, q.upn, callerSid, q.encryptedPassword,
                                       f.embedding, f.label, nullptr, f.nominalYaw, f.nominalPitch)) return false;
                }
            }
        } else if (q.operation == Operation::Rename) {
            if (!exists || !store.RenameFace(callerSid, q.faceId, q.label)) return false;
        } else if (q.operation == Operation::UpdateIdentity) {
            if (!exists || q.previousSid != store.GetUsers()[index].sid || q.username.empty() ||
                _wcsicmp(q.username.c_str(), username.c_str()) != 0) return false;
            const auto password = q.encryptedPassword.empty() ? store.GetUsers()[index].encryptedPassword : q.encryptedPassword;
            if (!store.UpdateAccountIdentity(index, q.username, q.upn, callerSid, password)) return false;
        } else return false;
        if (!store.SaveDatabase()) return false;
        index = OwnRecord(store, callerSid);
    }
    if (index < store.GetUsers().size()) {
        const auto& user = store.GetUsers()[index];
        snapshot.found = true; snapshot.username = user.username; snapshot.upn = user.upn; snapshot.sid = user.sid;
        for (const auto& face : user.faces) {
            FaceMetadata metadata; metadata.id = face.id; metadata.label = face.label;
            snapshot.faces.push_back(std::move(metadata));
        }
    }
    return true;
}
} // namespace facelogin::enrollment
