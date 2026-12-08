// 通知与审计的共享小工具。
//
// 约定：调用方必须已持有 store.mutexLock；这里只做内存表写入，
// 不发网络请求、不回调其他 Service，避免死锁。
#pragma once

#include <string>
#include <utility>

#include "common/Clock.h"
#include "model/Account.h"
#include "model/AuditLog.h"
#include "model/Notification.h"
#include "store/Store.h"

namespace activity {

inline void notify(Store& store, long long accountId, NotificationType type,
                   long long refId, std::string text, Clock::TimePoint now) {
    if (accountId <= 0) return;
    if (store.accounts.find(accountId) == store.accounts.end()) return;

    Notification n;
    n.id = store.newId();
    n.accountId = accountId;
    n.type = type;
    n.refId = refId;
    n.text = std::move(text);
    n.at = now;
    store.notifications[n.id] = std::move(n);
}

inline void notifyAdmins(Store& store, NotificationType type, long long refId,
                         const std::string& text, Clock::TimePoint now) {
    for (const auto& entry : store.accounts) {
        if (entry.second.hasAbility(Admin))
            notify(store, entry.first, type, refId, text, now);
    }
}

inline void audit(Store& store, long long actorId, std::string action,
                  std::string targetType, long long targetId,
                  std::string detail, Clock::TimePoint now) {
    AuditLog log;
    log.id = store.newId();
    log.actorId = actorId;
    log.action = std::move(action);
    log.targetType = std::move(targetType);
    log.targetId = targetId;
    log.detail = std::move(detail);
    log.at = now;
    store.auditLogs[log.id] = std::move(log);
}

}  // namespace activity
