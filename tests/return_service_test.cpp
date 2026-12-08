// ReturnService 单元测试（GTest 重写版）
//
// 对应历史冒烟测试：build/return_smoke.cpp（44 个 CHECK）与
// build/sweep_smoke.cpp 中的 ReturnService 部分。
// 覆盖退货子功能的全部分支：申请、审核、寄回、管理员确认送达、
// 卖家确认收货（托管 Held / Released 两条退款路径）、7 天超时清扫、
// 可见性列表与审计/通知副作用。
//
// 构建与运行见 tests/Makefile：
//   make -C tests test
//   make -C tests coverage

#include <gtest/gtest.h>

#include <chrono>
#include <string>
#include <vector>

#include "service/Activity.h"
#include "service/ReturnService.h"

namespace {

using namespace std::chrono;

constexpr long long kBuyer = 1;
constexpr long long kSeller = 2;
constexpr long long kAdmin = 3;
constexpr long long kOtherBuyer = 4;
constexpr long long kOtherSeller = 5;
constexpr long long kMissing = 999;

class ReturnServiceTest : public ::testing::Test {
protected:
    Store store;
    FakeClock clock{Clock::TimePoint{}};
    ReturnService service{store, clock};

    void SetUp() override {
        store.accounts[kBuyer] =
            Account::create(kBuyer, Buyer, "buyer", "hash");
        store.accounts[kBuyer].balance = 1000.0;
        store.accounts[kSeller] =
            Account::create(kSeller, Seller, "seller", "hash");
        store.accounts[kAdmin] =
            Account::create(kAdmin, Admin, "admin", "hash");
        store.accounts[kOtherBuyer] =
            Account::create(kOtherBuyer, Buyer, "buyer2", "hash");
        store.accounts[kOtherBuyer].balance = 1000.0;
        store.accounts[kOtherSeller] =
            Account::create(kOtherSeller, Seller, "seller2", "hash");
        store.nextId = 1000;
    }

    long long addOrder(OrderStatus status, long long buyerId = kBuyer,
                       long long sellerId = kSeller, double unitPrice = 100.0,
                       int amount = 1) {
        Order o{};
        o.id = static_cast<int>(store.newId());
        o.buyerId = static_cast<int>(buyerId);
        o.sellerId = static_cast<int>(sellerId);
        o.commodityId = 7;
        o.commodityPrice = unitPrice;
        o.amount = amount;
        o.totalPrice = unitPrice * amount;
        o.status = status;
        store.orders[o.id] = o;
        return o.id;
    }

    // 直接构造指定状态的退货单，用于隔离单个接口的状态前置条件。
    long long addReturn(const Order& order, ReturnStatus status,
                        const std::string& tracking = "",
                        Clock::TimePoint approveAt = Clock::TimePoint{}) {
        ReturnRequest r = ReturnRequest::create(store.newId(), order, "test");
        r.status = status;
        r.trackingNo = tracking;
        r.approveAt = approveAt;
        store.returnRequests[r.id] = r;
        return r.id;
    }

    long long attachEscrow(const Order& order, EscrowStatus status,
                           double sellerBalance = 0.0) {
        EscrowRecord e = EscrowRecord::create(store.newId(), order);
        e.status = status;
        store.escrows[e.id] = e;
        if (status == EscrowStatus::Released) {
            store.accounts[kSeller].balance = sellerBalance;
        }
        return e.id;
    }

    Order orderById(long long id) const { return store.orders.at(id); }

    int notificationCount(long long accountId, NotificationType type) const {
        int count = 0;
        for (const auto& kv : store.notifications) {
            if (kv.second.accountId == accountId && kv.second.type == type)
                ++count;
        }
        return count;
    }

    int returnCountForOrder(long long orderId) const {
        int count = 0;
        for (const auto& kv : store.returnRequests) {
            if (kv.second.orderId == orderId) ++count;
        }
        return count;
    }

    int auditCount(const std::string& action) const {
        int count = 0;
        for (const auto& kv : store.auditLogs) {
            if (kv.second.action == action) ++count;
        }
        return count;
    }

    const AuditLog* findAudit(const std::string& action) const {
        for (const auto& kv : store.auditLogs) {
            if (kv.second.action == action) return &kv.second;
        }
        return nullptr;
    }

    static Clock::TimePoint sevenDaysAgo(Clock::TimePoint now) {
        return now - seconds(7 * 24 * 60 * 60);
    }
};

// ---------------------------------------------------------------- apply

TEST_F(ReturnServiceTest, ApplyCreatesPendingRequestForPaidOrder) {
    const long long orderId = addOrder(OrderStatus::Paid);

    const auto result = service.apply(kBuyer, orderId, "质量问题");

    ASSERT_TRUE(result.ok()) << result.msg;
    const ReturnRequest& r = store.returnRequests.at(result.value);
    EXPECT_EQ(r.orderId, orderId);
    EXPECT_EQ(r.buyerId, kBuyer);
    EXPECT_EQ(r.sellerId, kSeller);
    EXPECT_EQ(r.reason, "质量问题");
    EXPECT_EQ(r.status, ReturnStatus::Pending);
    EXPECT_EQ(r.version, 0);
    EXPECT_EQ(r.applyAt, clock.now());

    EXPECT_EQ(auditCount("return_apply"), 1);
    const AuditLog* log = findAudit("return_apply");
    ASSERT_NE(log, nullptr);
    EXPECT_EQ(log->actorId, kBuyer);
    EXPECT_EQ(log->targetId, result.value);
    EXPECT_EQ(notificationCount(kSeller, NotificationType::ReturnApplied), 1);
}

TEST_F(ReturnServiceTest, ApplyAcceptsShippedAndCompletedOrders) {
    for (OrderStatus status : {OrderStatus::Shipped, OrderStatus::Completed}) {
        SCOPED_TRACE(static_cast<int>(status));
        const long long orderId = addOrder(status);
        EXPECT_TRUE(service.apply(kBuyer, orderId).ok());
    }
}

TEST_F(ReturnServiceTest, ApplyRejectsUnknownAccount) {
    const long long orderId = addOrder(OrderStatus::Paid);

    const auto result = service.apply(kMissing, orderId);

    EXPECT_EQ(result.code, Err::Unauthorized);
    EXPECT_TRUE(store.returnRequests.empty());
}

TEST_F(ReturnServiceTest, ApplyRejectsAccountWithoutBuyerAbility) {
    const long long orderId = addOrder(OrderStatus::Paid);

    const auto result = service.apply(kSeller, orderId);

    EXPECT_EQ(result.code, Err::Forbidden);
    EXPECT_TRUE(store.returnRequests.empty());
}

TEST_F(ReturnServiceTest, ApplyRejectsUnknownOrder) {
    const auto result = service.apply(kBuyer, 424242);

    EXPECT_EQ(result.code, Err::NotFound);
    EXPECT_TRUE(store.returnRequests.empty());
}

TEST_F(ReturnServiceTest, ApplyRejectsOrderOfAnotherBuyer) {
    const long long orderId = addOrder(OrderStatus::Paid, kOtherBuyer);

    const auto result = service.apply(kBuyer, orderId);

    EXPECT_EQ(result.code, Err::Forbidden);
    EXPECT_TRUE(store.returnRequests.empty());
}

TEST_F(ReturnServiceTest, ApplyRejectsOrderNotInReturnableState) {
    for (OrderStatus status : {OrderStatus::PendingPayment, OrderStatus::Closed,
                               OrderStatus::Returned}) {
        SCOPED_TRACE(static_cast<int>(status));
        const long long orderId = addOrder(status);
        const auto result = service.apply(kBuyer, orderId);
        EXPECT_EQ(result.code, Err::InvalidState);
    }
}

TEST_F(ReturnServiceTest, ApplyRejectsDuplicateActiveRequest) {
    for (ReturnStatus status :
         {ReturnStatus::Pending, ReturnStatus::Approved, ReturnStatus::Shipped,
          ReturnStatus::Delivered, ReturnStatus::Arrived}) {
        SCOPED_TRACE(static_cast<int>(status));
        const long long orderId = addOrder(OrderStatus::Paid);
        const long long rid = addReturn(orderById(orderId), status);

        const auto result = service.apply(kBuyer, orderId);

        EXPECT_EQ(result.code, Err::InvalidState);
        EXPECT_NE(result.msg.find("already exists"), std::string::npos);
        EXPECT_EQ(returnCountForOrder(orderId), 1) << "rid=" << rid;
    }
}

TEST_F(ReturnServiceTest, ApplyAllowsNewRequestAfterTerminalState) {
    for (ReturnStatus status :
         {ReturnStatus::Rejected, ReturnStatus::Closed,
          ReturnStatus::Received, ReturnStatus::Refunded}) {
        SCOPED_TRACE(static_cast<int>(status));
        const long long orderId = addOrder(OrderStatus::Paid);
        addReturn(orderById(orderId), status);

        const auto result = service.apply(kBuyer, orderId);

        EXPECT_TRUE(result.ok()) << result.msg;
        EXPECT_EQ(returnCountForOrder(orderId), 2);
    }
}

// --------------------------------------------------------------- review

TEST_F(ReturnServiceTest, ReviewRejectsUnknownAdmin) {
    const long long orderId = addOrder(OrderStatus::Paid);
    const long long rid = addReturn(orderById(orderId), ReturnStatus::Pending);

    EXPECT_EQ(service.review(kMissing, rid).code, Err::Unauthorized);
}

TEST_F(ReturnServiceTest, ReviewRejectsNonAdmin) {
    const long long orderId = addOrder(OrderStatus::Paid);
    const long long rid = addReturn(orderById(orderId), ReturnStatus::Pending);

    EXPECT_EQ(service.review(kBuyer, rid).code, Err::Forbidden);
    EXPECT_EQ(store.returnRequests.at(rid).status, ReturnStatus::Pending);
}

TEST_F(ReturnServiceTest, ReviewRejectsUnknownRequest) {
    EXPECT_EQ(service.review(kAdmin, 987654).code, Err::NotFound);
}

TEST_F(ReturnServiceTest, ReviewRejectsRequestNotPending) {
    const long long orderId = addOrder(OrderStatus::Paid);
    const long long rid =
        addReturn(orderById(orderId), ReturnStatus::Approved);

    EXPECT_EQ(service.review(kAdmin, rid).code, Err::InvalidState);
}

TEST_F(ReturnServiceTest, ReviewRejectRequiresReason) {
    const long long orderId = addOrder(OrderStatus::Paid);
    const long long rid = addReturn(orderById(orderId), ReturnStatus::Pending);

    const auto status = service.review(kAdmin, rid, false, "");

    EXPECT_EQ(status.code, Err::InvalidArg);
    EXPECT_EQ(store.returnRequests.at(rid).status, ReturnStatus::Pending);
}

TEST_F(ReturnServiceTest, ReviewRejectWithReasonUpdatesStateAndNotifiesBuyer) {
    const long long orderId = addOrder(OrderStatus::Paid);
    const long long rid = addReturn(orderById(orderId), ReturnStatus::Pending);

    const auto status = service.review(kAdmin, rid, false, "商品已使用");

    ASSERT_TRUE(status.ok()) << status.msg;
    const ReturnRequest& r = store.returnRequests.at(rid);
    EXPECT_EQ(r.status, ReturnStatus::Rejected);
    EXPECT_EQ(r.reviewReason, "商品已使用");
    EXPECT_EQ(r.approveAt, clock.now());
    EXPECT_EQ(r.version, 1);
    EXPECT_EQ(notificationCount(kBuyer, NotificationType::ReturnRejected), 1);
    EXPECT_EQ(notificationCount(kSeller, NotificationType::ReturnRejected), 0);

    const AuditLog* log = findAudit("return_reject");
    ASSERT_NE(log, nullptr);
    EXPECT_EQ(log->actorId, kAdmin);
    EXPECT_EQ(log->detail, "商品已使用");
    EXPECT_EQ(auditCount("return_approve"), 0);
}

TEST_F(ReturnServiceTest, ReviewApproveUpdatesStateAndNotifiesBothParties) {
    const long long orderId = addOrder(OrderStatus::Paid);
    const long long rid = addReturn(orderById(orderId), ReturnStatus::Pending);

    const auto status = service.review(kAdmin, rid, true, "材料齐全");

    ASSERT_TRUE(status.ok()) << status.msg;
    const ReturnRequest& r = store.returnRequests.at(rid);
    EXPECT_EQ(r.status, ReturnStatus::Approved);
    EXPECT_EQ(r.reviewReason, "材料齐全");
    EXPECT_EQ(r.approveAt, clock.now());
    EXPECT_EQ(r.version, 1);
    EXPECT_EQ(notificationCount(kBuyer, NotificationType::ReturnApproved), 1);
    EXPECT_EQ(notificationCount(kSeller, NotificationType::ReturnApproved), 1);

    const AuditLog* log = findAudit("return_approve");
    ASSERT_NE(log, nullptr);
    EXPECT_EQ(log->actorId, kAdmin);
    EXPECT_EQ(log->targetId, rid);
}

// ------------------------------------------------------ confirmDelivered

TEST_F(ReturnServiceTest, ConfirmDeliveredRejectsUnknownBuyer) {
    const long long orderId = addOrder(OrderStatus::Paid);
    const long long rid =
        addReturn(orderById(orderId), ReturnStatus::Approved);

    EXPECT_EQ(service.confirmDelivered(kMissing, rid, "SF1").code,
              Err::Unauthorized);
}

TEST_F(ReturnServiceTest, ConfirmDeliveredRejectsNonBuyerRole) {
    const long long orderId = addOrder(OrderStatus::Paid);
    const long long rid =
        addReturn(orderById(orderId), ReturnStatus::Approved);

    EXPECT_EQ(service.confirmDelivered(kSeller, rid, "SF1").code,
              Err::Forbidden);
}

TEST_F(ReturnServiceTest, ConfirmDeliveredRejectsUnknownRequest) {
    EXPECT_EQ(service.confirmDelivered(kBuyer, 13579, "SF1").code,
              Err::NotFound);
}

TEST_F(ReturnServiceTest, ConfirmDeliveredRejectsOtherBuyersRequest) {
    const long long orderId = addOrder(OrderStatus::Paid, kOtherBuyer);
    const long long rid =
        addReturn(orderById(orderId), ReturnStatus::Approved);

    EXPECT_EQ(service.confirmDelivered(kBuyer, rid, "SF1").code,
              Err::Forbidden);
}

TEST_F(ReturnServiceTest, ConfirmDeliveredRequiresApprovedState) {
    const long long orderId = addOrder(OrderStatus::Paid);
    const long long rid = addReturn(orderById(orderId), ReturnStatus::Pending);

    EXPECT_EQ(service.confirmDelivered(kBuyer, rid, "SF1").code,
              Err::InvalidState);
}

TEST_F(ReturnServiceTest, ConfirmDeliveredRequiresTrackingNumber) {
    const long long orderId = addOrder(OrderStatus::Paid);
    const long long rid =
        addReturn(orderById(orderId), ReturnStatus::Approved);

    const auto status = service.confirmDelivered(kBuyer, rid, "");

    EXPECT_EQ(status.code, Err::InvalidArg);
    EXPECT_EQ(store.returnRequests.at(rid).status, ReturnStatus::Approved);
}

TEST_F(ReturnServiceTest, ConfirmDeliveredSucceedsWithinSevenDays) {
    const long long orderId = addOrder(OrderStatus::Paid);
    const long long rid = addReturn(orderById(orderId), ReturnStatus::Approved,
                                   "", clock.now());

    const auto status = service.confirmDelivered(kBuyer, rid, "SF123");

    ASSERT_TRUE(status.ok()) << status.msg;
    const ReturnRequest& r = store.returnRequests.at(rid);
    EXPECT_EQ(r.status, ReturnStatus::Delivered);
    EXPECT_EQ(r.trackingNo, "SF123");
    EXPECT_EQ(r.deliveredAt, clock.now());
    EXPECT_EQ(r.version, 1);
    EXPECT_EQ(notificationCount(kSeller, NotificationType::ReturnShipped), 1);
    EXPECT_EQ(notificationCount(kAdmin, NotificationType::ReturnShipped), 1);
    EXPECT_EQ(auditCount("return_delivered"), 1);
}

TEST_F(ReturnServiceTest, ConfirmDeliveredAtExactDeadlineStillSucceeds) {
    // 边界：now - approveAt == 7 天，条件为 “>” 而非 “>=”，应允许寄回。
    const long long orderId = addOrder(OrderStatus::Paid);
    const long long rid = addReturn(orderById(orderId), ReturnStatus::Approved,
                                   "", clock.now());
    clock.advance(seconds(7 * 24 * 60 * 60));

    EXPECT_TRUE(service.confirmDelivered(kBuyer, rid, "SF-BOUNDARY").ok());
    EXPECT_EQ(store.returnRequests.at(rid).status, ReturnStatus::Delivered);
}

TEST_F(ReturnServiceTest, ConfirmDeliveredClosesReturnWhenSevenDaysExpired) {
    const long long orderId = addOrder(OrderStatus::Paid);
    const long long rid = addReturn(orderById(orderId), ReturnStatus::Approved,
                                   "", clock.now());
    clock.advance(seconds(7 * 24 * 60 * 60 + 1));

    const auto status = service.confirmDelivered(kBuyer, rid, "SF-LATE");

    EXPECT_EQ(status.code, Err::Expired);
    const ReturnRequest& r = store.returnRequests.at(rid);
    EXPECT_EQ(r.status, ReturnStatus::Closed);
    EXPECT_EQ(r.trackingNo, "");
    EXPECT_EQ(r.version, 1);
    EXPECT_EQ(notificationCount(kBuyer, NotificationType::ReturnRejected), 1);
    EXPECT_EQ(notificationCount(kSeller, NotificationType::ReturnRejected), 1);
    const AuditLog* log = findAudit("return_ship_timeout");
    ASSERT_NE(log, nullptr);
    EXPECT_EQ(log->actorId, 0);
    EXPECT_EQ(store.orders.at(orderId).status, OrderStatus::Paid);
    EXPECT_EQ(store.accounts.at(kBuyer).balance, 1000.0);
}

// -------------------------------------------------------- confirmArrival

TEST_F(ReturnServiceTest, ConfirmArrivalRejectsUnknownAdmin) {
    const long long orderId = addOrder(OrderStatus::Paid);
    const long long rid = addReturn(orderById(orderId), ReturnStatus::Delivered,
                                    "SF1");

    EXPECT_EQ(service.confirmArrival(kMissing, rid).code, Err::Unauthorized);
}

TEST_F(ReturnServiceTest, ConfirmArrivalRejectsNonAdmin) {
    const long long orderId = addOrder(OrderStatus::Paid);
    const long long rid = addReturn(orderById(orderId), ReturnStatus::Delivered,
                                    "SF1");

    EXPECT_EQ(service.confirmArrival(kBuyer, rid).code, Err::Forbidden);
}

TEST_F(ReturnServiceTest, ConfirmArrivalRejectsUnknownRequest) {
    EXPECT_EQ(service.confirmArrival(kAdmin, 24680).code, Err::NotFound);
}

TEST_F(ReturnServiceTest, ConfirmArrivalRequiresDeliveredState) {
    const long long orderId = addOrder(OrderStatus::Paid);
    const long long rid =
        addReturn(orderById(orderId), ReturnStatus::Approved);

    EXPECT_EQ(service.confirmArrival(kAdmin, rid).code, Err::InvalidState);
}

TEST_F(ReturnServiceTest, ConfirmArrivalRejectsMissingTrackingNumber) {
    const long long orderId = addOrder(OrderStatus::Paid);
    // 手工构造“已送达但无单号”的异常数据，覆盖防御性分支。
    const long long rid =
        addReturn(orderById(orderId), ReturnStatus::Delivered, "");

    EXPECT_EQ(service.confirmArrival(kAdmin, rid).code, Err::InvalidState);
}

TEST_F(ReturnServiceTest, ConfirmArrivalSucceeds) {
    const long long orderId = addOrder(OrderStatus::Paid);
    const long long rid = addReturn(orderById(orderId), ReturnStatus::Delivered,
                                    "SF1");

    const auto status = service.confirmArrival(kAdmin, rid);

    ASSERT_TRUE(status.ok()) << status.msg;
    const ReturnRequest& r = store.returnRequests.at(rid);
    EXPECT_EQ(r.status, ReturnStatus::Arrived);
    EXPECT_EQ(r.arrivedAt, clock.now());
    EXPECT_EQ(r.version, 1);
    EXPECT_EQ(notificationCount(kSeller, NotificationType::ReturnArrived), 1);
    const AuditLog* log = findAudit("return_arrival");
    ASSERT_NE(log, nullptr);
    EXPECT_EQ(log->actorId, kAdmin);
}

// ------------------------------------------------------- confirmReceived

TEST_F(ReturnServiceTest, ConfirmReceivedRejectsUnknownSeller) {
    const long long orderId = addOrder(OrderStatus::Completed);
    const long long rid = addReturn(orderById(orderId), ReturnStatus::Arrived,
                                    "SF1");

    EXPECT_EQ(service.confirmReceived(kMissing, rid).code, Err::Unauthorized);
}

TEST_F(ReturnServiceTest, ConfirmReceivedRejectsNonSellerRole) {
    const long long orderId = addOrder(OrderStatus::Completed);
    const long long rid = addReturn(orderById(orderId), ReturnStatus::Arrived,
                                    "SF1");

    EXPECT_EQ(service.confirmReceived(kBuyer, rid).code, Err::Forbidden);
}

TEST_F(ReturnServiceTest, ConfirmReceivedRejectsUnknownRequest) {
    EXPECT_EQ(service.confirmReceived(kSeller, 112233).code, Err::NotFound);
}

TEST_F(ReturnServiceTest, ConfirmReceivedRejectsOtherSellersRequest) {
    const long long orderId = addOrder(OrderStatus::Completed);
    const long long rid = addReturn(orderById(orderId), ReturnStatus::Arrived,
                                    "SF1");

    EXPECT_EQ(service.confirmReceived(kOtherSeller, rid).code, Err::Forbidden);
}

TEST_F(ReturnServiceTest, ConfirmReceivedRequiresArrivedState) {
    const long long orderId = addOrder(OrderStatus::Completed);
    const long long rid = addReturn(orderById(orderId), ReturnStatus::Delivered,
                                    "SF1");

    EXPECT_EQ(service.confirmReceived(kSeller, rid).code, Err::InvalidState);
}

TEST_F(ReturnServiceTest, ConfirmReceivedRejectsMissingOrder) {
    Order orphan{};
    orphan.id = 7777;
    orphan.buyerId = static_cast<int>(kBuyer);
    orphan.sellerId = static_cast<int>(kSeller);
    orphan.totalPrice = 100.0;
    ReturnRequest r = ReturnRequest::create(store.newId(), orphan, "x");
    r.status = ReturnStatus::Arrived;
    r.trackingNo = "SF1";
    store.returnRequests[r.id] = r;

    EXPECT_EQ(service.confirmReceived(kSeller, r.id).code, Err::NotFound);
}

TEST_F(ReturnServiceTest, ConfirmReceivedRejectsMissingBuyerAccount) {
    const long long orderId = addOrder(OrderStatus::Completed, kOtherBuyer);
    const long long rid = addReturn(orderById(orderId), ReturnStatus::Arrived,
                                    "SF1");
    store.accounts.erase(kOtherBuyer);

    EXPECT_EQ(service.confirmReceived(kSeller, rid).code, Err::NotFound);
}

TEST_F(ReturnServiceTest, ConfirmReceivedRejectsMissingEscrow) {
    const long long orderId = addOrder(OrderStatus::Completed);
    const long long rid = addReturn(orderById(orderId), ReturnStatus::Arrived,
                                    "SF1");

    EXPECT_EQ(service.confirmReceived(kSeller, rid).code, Err::NotFound);
}

TEST_F(ReturnServiceTest, ConfirmReceivedRefundsHeldEscrowAndClosesOrder) {
    const long long orderId = addOrder(OrderStatus::Completed);
    const Order order = orderById(orderId);
    const long long escrowId = attachEscrow(order, EscrowStatus::Held);
    const long long rid = addReturn(order, ReturnStatus::Arrived, "SF1");

    const auto status = service.confirmReceived(kSeller, rid);

    ASSERT_TRUE(status.ok()) << status.msg;
    const EscrowRecord& escrow = store.escrows.at(escrowId);
    EXPECT_EQ(escrow.status, EscrowStatus::Refunded);
    EXPECT_EQ(escrow.refundedAt, clock.now());
    EXPECT_EQ(store.accounts.at(kBuyer).balance, 1100.0);
    EXPECT_EQ(store.accounts.at(kSeller).balance, 0.0);

    const ReturnRequest& r = store.returnRequests.at(rid);
    EXPECT_EQ(r.status, ReturnStatus::Refunded);
    EXPECT_EQ(r.receivedAt, clock.now());
    EXPECT_EQ(r.version, 1);
    EXPECT_EQ(store.orders.at(orderId).status, OrderStatus::Returned);
    EXPECT_EQ(notificationCount(kBuyer, NotificationType::ReturnRefunded), 1);
    EXPECT_EQ(notificationCount(kSeller, NotificationType::ReturnRefunded), 1);

    const AuditLog* log = findAudit("return_received");
    ASSERT_NE(log, nullptr);
    EXPECT_EQ(log->actorId, kSeller);
    EXPECT_EQ(log->detail, "refund=100.000000");
}

TEST_F(ReturnServiceTest, ConfirmReceivedClawsBackFromSellerForReleasedEscrow) {
    const long long orderId = addOrder(OrderStatus::Completed);
    const Order order = orderById(orderId);
    const long long escrowId =
        attachEscrow(order, EscrowStatus::Released, 100.0);
    const long long rid = addReturn(order, ReturnStatus::Arrived, "SF1");

    const auto status = service.confirmReceived(kSeller, rid);

    ASSERT_TRUE(status.ok()) << status.msg;
    EXPECT_EQ(store.escrows.at(escrowId).status, EscrowStatus::Refunded);
    EXPECT_EQ(store.accounts.at(kSeller).balance, 0.0);
    EXPECT_EQ(store.accounts.at(kBuyer).balance, 1100.0);
    EXPECT_EQ(store.orders.at(orderId).status, OrderStatus::Returned);
}

TEST_F(ReturnServiceTest, ConfirmReceivedRejectsInsufficientSellerBalance) {
    const long long orderId = addOrder(OrderStatus::Completed);
    const Order order = orderById(orderId);
    const long long escrowId =
        attachEscrow(order, EscrowStatus::Released, 50.0);
    const long long rid = addReturn(order, ReturnStatus::Arrived, "SF1");

    const auto status = service.confirmReceived(kSeller, rid);

    EXPECT_EQ(status.code, Err::InvalidState);
    EXPECT_EQ(store.escrows.at(escrowId).status, EscrowStatus::Released);
    EXPECT_EQ(store.accounts.at(kSeller).balance, 50.0);
    EXPECT_EQ(store.accounts.at(kBuyer).balance, 1000.0);
    EXPECT_EQ(store.returnRequests.at(rid).status, ReturnStatus::Arrived);
    EXPECT_EQ(store.orders.at(orderId).status, OrderStatus::Completed);
}

TEST_F(ReturnServiceTest, ConfirmReceivedRejectsAlreadyRefundedEscrow) {
    const long long orderId = addOrder(OrderStatus::Completed);
    const Order order = orderById(orderId);
    attachEscrow(order, EscrowStatus::Refunded);
    const long long rid = addReturn(order, ReturnStatus::Arrived, "SF1");

    EXPECT_EQ(service.confirmReceived(kSeller, rid).code, Err::InvalidState);
    EXPECT_EQ(store.accounts.at(kBuyer).balance, 1000.0);
}

// ------------------------------------------------------- sweepTimeouts

TEST_F(ReturnServiceTest, SweepClosesOnlyExpiredApprovedReturns) {
    const long long orderId = addOrder(OrderStatus::Completed);
    const Order order = orderById(orderId);
    const long long expired = addReturn(order, ReturnStatus::Approved, "",
                                        sevenDaysAgo(clock.now()) - seconds(1));
    const long long exact = addReturn(order, ReturnStatus::Approved, "",
                                      sevenDaysAgo(clock.now()));
    const long long pending = addReturn(order, ReturnStatus::Pending);

    EXPECT_EQ(service.sweepTimeouts(), 1);

    EXPECT_EQ(store.returnRequests.at(expired).status, ReturnStatus::Closed);
    EXPECT_EQ(store.returnRequests.at(exact).status, ReturnStatus::Approved);
    EXPECT_EQ(store.returnRequests.at(pending).status, ReturnStatus::Pending);
    EXPECT_EQ(notificationCount(kBuyer, NotificationType::ReturnRejected), 1);
    EXPECT_EQ(notificationCount(kSeller, NotificationType::ReturnRejected), 1);
    const AuditLog* log = findAudit("return_timeout_close");
    ASSERT_NE(log, nullptr);
    EXPECT_EQ(log->actorId, 0);
    EXPECT_EQ(store.orders.at(orderId).status, OrderStatus::Completed);
}

TEST_F(ReturnServiceTest, SweepCountsEveryExpiredReturn) {
    const long long orderId = addOrder(OrderStatus::Completed);
    const Order order = orderById(orderId);
    addReturn(order, ReturnStatus::Approved, "",
              sevenDaysAgo(clock.now()) - seconds(1));
    addReturn(order, ReturnStatus::Approved, "",
              sevenDaysAgo(clock.now()) - seconds(60));

    EXPECT_EQ(service.sweepTimeouts(), 2);
    EXPECT_EQ(service.sweepTimeouts(), 0) << "重复清扫不应重复处理";
}

TEST_F(ReturnServiceTest, SweepWithNoReturnsReturnsZero) {
    EXPECT_EQ(service.sweepTimeouts(), 0);
}

// ------------------------------------------------------------ listings

TEST_F(ReturnServiceTest, ListReturnsForFiltersByAccountAndSortsById) {
    const long long first = addReturn(
        orderById(addOrder(OrderStatus::Paid)), ReturnStatus::Pending);
    const long long second = addReturn(
        orderById(addOrder(OrderStatus::Paid, kOtherBuyer)), ReturnStatus::Approved);
    const long long third = addReturn(
        orderById(addOrder(OrderStatus::Paid, kBuyer, kOtherSeller)),
        ReturnStatus::Pending);

    EXPECT_TRUE(service.listReturnsFor(kMissing).empty());

    const auto admin = service.listReturnsFor(kAdmin);
    ASSERT_EQ(admin.size(), 3u);
    EXPECT_EQ(admin[0].id, first);
    EXPECT_EQ(admin[1].id, second);
    EXPECT_EQ(admin[2].id, third);

    const auto buyer = service.listReturnsFor(kBuyer);
    ASSERT_EQ(buyer.size(), 2u);
    EXPECT_EQ(buyer[0].id, first);
    EXPECT_EQ(buyer[1].id, third);

    const auto seller = service.listReturnsFor(kSeller);
    ASSERT_EQ(seller.size(), 2u);
    EXPECT_EQ(seller[0].id, first);
    EXPECT_EQ(seller[1].id, second);
}

TEST_F(ReturnServiceTest, ListReturnsReturnsAllSorted) {
    const long long first = addReturn(
        orderById(addOrder(OrderStatus::Paid)), ReturnStatus::Pending);
    const long long second = addReturn(
        orderById(addOrder(OrderStatus::Paid, kOtherBuyer)), ReturnStatus::Rejected);

    const auto all = service.listReturns();

    ASSERT_EQ(all.size(), 2u);
    EXPECT_EQ(all[0].id, first);
    EXPECT_EQ(all[1].id, second);
}

TEST_F(ReturnServiceTest, ListReturnsOnEmptyStoreReturnsEmpty) {
    EXPECT_TRUE(service.listReturns().empty());
    EXPECT_TRUE(service.listReturnsFor(kAdmin).empty());
}

}  // namespace
