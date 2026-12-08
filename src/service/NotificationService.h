// NotificationService：站内通知读取与审计查询（REQ-008/012/.../017）
#pragma once

#include <vector>

#include "common/Clock.h"
#include "common/Result.h"
#include "model/AuditLog.h"
#include "model/Notification.h"
#include "store/Store.h"

struct NotificationService {
    explicit NotificationService(Store& store, Clock& clock) : store(store), clock(clock) {}

    std::vector<Notification> listFor(long long accountId);
    Status markAllRead(long long accountId);

    // 审计日志仅管理员可读
    std::vector<AuditLog> listAudit(long long adminId, bool& allowed);

private:
    Store& store;
    Clock& clock;
};
