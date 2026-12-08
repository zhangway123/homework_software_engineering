#include "NotificationService.h"

#include <algorithm>
#include <mutex>
#include <vector>

namespace {
constexpr size_t kMaxNotifications = 200;
constexpr size_t kMaxAuditLogs = 500;
}

std::vector<Notification> NotificationService::listFor(long long accountId) {
    std::lock_guard<std::mutex> lock(store.mutexLock);
    std::vector<Notification> out;
    if (store.accounts.find(accountId) == store.accounts.end()) return out;

    for (const auto& entry : store.notifications) {
        if (entry.second.accountId == accountId) out.push_back(entry.second);
    }
    std::sort(out.begin(), out.end(),
              [](const Notification& a, const Notification& b) { return a.id > b.id; });
    if (out.size() > kMaxNotifications) out.resize(kMaxNotifications);
    return out;
}

Status NotificationService::markAllRead(long long accountId) {
    std::lock_guard<std::mutex> lock(store.mutexLock);
    auto accountIt = store.accounts.find(accountId);
    if (accountIt == store.accounts.end())
        return Status::fail(Err::Unauthorized, "invalid account id");

    for (auto& entry : store.notifications) {
        if (entry.second.accountId == accountId) entry.second.read = true;
    }
    return Status::good();
}

std::vector<AuditLog> NotificationService::listAudit(long long adminId, bool& allowed) {
    std::lock_guard<std::mutex> lock(store.mutexLock);
    allowed = false;
    auto adminIt = store.accounts.find(adminId);
    if (adminIt == store.accounts.end()) return {};
    if (!adminIt->second.hasAbility(Admin)) return {};
    allowed = true;

    std::vector<AuditLog> out;
    out.reserve(store.auditLogs.size());
    for (const auto& entry : store.auditLogs) out.push_back(entry.second);
    std::sort(out.begin(), out.end(),
              [](const AuditLog& a, const AuditLog& b) { return a.id > b.id; });
    if (out.size() > kMaxAuditLogs) out.resize(kMaxAuditLogs);
    return out;
}
