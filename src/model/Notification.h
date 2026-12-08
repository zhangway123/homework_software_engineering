#pragma once

#include <string>
#include "common/Clock.h"

// 站内通知（REQ-008/012/014/015/016/026/007）
// 所有写入都在 Service 持 store.mutexLock 时完成。
enum class NotificationType {
    ProductApproved,
    ProductRejected,
    ProductHidden,
    ProductRestored,
    TicketCreated,
    ReservationCreated,
    ReservationCancelled,
    ReservationConfirmed,
    PaymentTimeout,
    OrderPaid,
    OrderShipped,
    OrderCompleted,
    ShipTimeoutRefund,
    OrderArbitration,
    ReturnApplied,
    ReturnApproved,
    ReturnRejected,
    ReturnShipped,
    ReturnArrived,
    ReturnRefunded,
    DraftExpiring
};

struct Notification {
    long long id = 0;
    long long accountId = 0;      // 接收者
    NotificationType type = NotificationType::ProductApproved;
    long long refId = 0;          // 关联的商品/预约/订单/退货/草稿 id
    std::string text;
    Clock::TimePoint at{};
    bool read = false;
};
