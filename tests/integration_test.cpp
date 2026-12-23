// 集成测试：二手交易系统服务层（GTest）
//
// 集成方式：自底向上（bottom-up）。各服务已分别做过单元测试，
// 这里用真实的 Store + FakeClock 把它们按依赖顺序组合起来，
// 不使用 mock/stub，验证模块之间的数据契约与状态流转。
//
// 覆盖模块（9 个）：
//   AuthService、ProductService、TradeService、ReturnService、SearchService、
//   MessageService、RatingService、ModerationService、NotificationService
//
// 运行：make -C tests integration
//       make -C tests integration GTEST_DIR=/path/to/googletest

#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <vector>

#include "service/AuthService.h"
#include "service/MessageService.h"
#include "service/ModerationService.h"
#include "service/NotificationService.h"
#include "service/ProductService.h"
#include "service/RatingService.h"
#include "service/ReturnService.h"
#include "service/SearchService.h"
#include "service/TradeService.h"

namespace {

class MarketplaceIntegrationTest : public ::testing::Test {
protected:
    Store store;
    FakeClock clock{Clock::TimePoint{}};

    AuthService auth{store, clock};
    ProductService products{store, clock};
    TradeService trades{store, clock};
    ReturnService returns{store, clock};
    SearchService search{store, clock};
    MessageService messages{store, clock};
    RatingService ratings{store, clock};
    ModerationService moderation{store, clock};
    NotificationService notifications{store, clock};

    long long admin = 0;
    long long seller = 0;
    long long buyer = 0;

    void SetUp() override {
        auto a = auth.ensurePresetAdmin("admin", "admin1234");
        ASSERT_TRUE(a.ok()) << a.msg;
        admin = a.value;

        auto s = auth.createAccount("seller01", "passw0rd", Seller, admin);
        ASSERT_TRUE(s.ok()) << s.msg;
        seller = s.value;

        auto b = auth.createAccount("buyer01", "passw0rd", Buyer, admin);
        ASSERT_TRUE(b.ok()) << b.msg;
        buyer = b.value;

        ASSERT_TRUE(auth.recharge(admin, buyer, 1000.0).ok());
    }

    // AuthService -> ProductService：建草稿、保存、提交审核、管理员发布
    long long publishProduct(const std::string& title, const std::string& description,
                             const std::string& category, double price, int remaining) {
        auto created = products.addProduct(seller);
        EXPECT_TRUE(created.ok()) << created.msg;
        if (!created.ok()) return 0;

        const long long productId = created.value;
        EXPECT_TRUE(
            products.saveDraft(seller, productId, title, description, category, price, remaining).ok());

        auto review = products.submitForReview(seller, productId);
        EXPECT_TRUE(review.ok()) << review.msg;
        if (!review.ok()) return productId;

        EXPECT_TRUE(products.review(admin, review.value, true, "ok").ok());
        return productId;
    }

    // ProductService -> TradeService：预约、确认、付款、发货、收货
    long long completeOrder(long long productId) {
        auto reservation = trades.reserve(buyer, productId, 1);
        EXPECT_TRUE(reservation.ok()) << reservation.msg;
        if (!reservation.ok()) return 0;

        EXPECT_TRUE(trades.confirmReservation(seller, reservation.value, -1).ok());
        auto order = trades.buy(buyer, reservation.value);
        EXPECT_TRUE(order.ok()) << order.msg;
        if (!order.ok()) return 0;

        EXPECT_TRUE(trades.ship(seller, order.value).ok());
        EXPECT_TRUE(trades.confirmReceipt(buyer, order.value).ok());
        return order.value;
    }

    static bool hasNotification(const std::vector<Notification>& list,
                                NotificationType type) {
        return std::any_of(list.begin(), list.end(),
                           [type](const Notification& n) { return n.type == type; });
    }

    static bool hasAudit(const std::vector<AuditLog>& list, const std::string& action) {
        return std::any_of(list.begin(), list.end(),
                           [&action](const AuditLog& l) { return l.action == action; });
    }
};

// 场景 1：Auth + Product + Search
// 审核门禁决定商品能否被搜索到。
TEST_F(MarketplaceIntegrationTest, ReviewGateControlsSearchVisibility) {
    auto created = products.addProduct(seller);
    ASSERT_TRUE(created.ok()) << created.msg;
    const long long productId = created.value;
    ASSERT_TRUE(
        products.saveDraft(seller, productId, "复古相机", "九五新数码相机", "数码", 120.0, 5).ok());

    SearchQuery query;
    query.keyword = "相机";

    auto beforeReview = search.search(query);
    ASSERT_TRUE(beforeReview.ok()) << beforeReview.msg;
    EXPECT_TRUE(beforeReview.value.empty()) << "草稿不应被搜索到";

    auto review = products.submitForReview(seller, productId);
    ASSERT_TRUE(review.ok()) << review.msg;
    auto pendingReview = search.search(query);
    ASSERT_TRUE(pendingReview.ok());
    EXPECT_TRUE(pendingReview.value.empty()) << "待审核商品不应被搜索到";

    ASSERT_TRUE(products.review(admin, review.value, true, "ok").ok());
    auto afterReview = search.search(query);
    ASSERT_TRUE(afterReview.ok()) << afterReview.msg;
    ASSERT_EQ(afterReview.value.size(), 1u);
    EXPECT_EQ(afterReview.value[0].productId, productId);
    EXPECT_DOUBLE_EQ(afterReview.value[0].price, 120.0);
    EXPECT_EQ(afterReview.value[0].remaining, 5);

    SearchQuery otherCategory;
    otherCategory.category = "图书";
    auto filtered = search.search(otherCategory);
    ASSERT_TRUE(filtered.ok());
    EXPECT_TRUE(filtered.value.empty());
}

// 场景 2：Auth + Product + Trade + Rating + Search
// 完成交易后，评价、浏览、销量进入搜索排序。
TEST_F(MarketplaceIntegrationTest, CompletedTradeDrivesRatingAndSearchRanking) {
    const long long productId =
        publishProduct("复古相机", "九五新数码相机", "数码", 100.0, 3);
    ASSERT_NE(productId, 0);
    const long long orderId = completeOrder(productId);
    ASSERT_NE(orderId, 0);

    EXPECT_EQ(store.orders.at(orderId).status, OrderStatus::Completed);
    EXPECT_DOUBLE_EQ(store.accounts.at(seller).balance, 100.0);
    EXPECT_DOUBLE_EQ(trades.escrowBalance(), 0.0);

    ASSERT_TRUE(ratings.rate(buyer, orderId, 5, "很好").ok());
    EXPECT_EQ(ratings.rate(buyer, orderId, 4, "").code, Err::InvalidState);

    ASSERT_TRUE(ratings.recordView(buyer, productId).ok());
    ASSERT_TRUE(ratings.recordView(admin, productId).ok());
    ASSERT_TRUE(ratings.recordView(buyer, productId).ok());  // 24h 内去重

    SearchQuery query;
    query.keyword = "相机";
    auto result = search.search(query);
    ASSERT_TRUE(result.ok()) << result.msg;
    ASSERT_EQ(result.value.size(), 1u);

    const SearchItem& item = result.value[0];
    EXPECT_EQ(item.productId, productId);
    EXPECT_EQ(item.sales30d, 1);
    EXPECT_EQ(item.views30d, 2);
    EXPECT_EQ(item.ratingCount, 1);
    EXPECT_DOUBLE_EQ(item.ratingAvg, 5.0);
    EXPECT_DOUBLE_EQ(item.ratingScore, 100.0);
    EXPECT_DOUBLE_EQ(item.salesScore, 100.0);
    EXPECT_DOUBLE_EQ(item.viewScore, 100.0);
    EXPECT_DOUBLE_EQ(item.totalScore, 100.0);
}

// 场景 3：Auth + Product + Trade + Return + Notification
// 收货后退货，资金从卖家余额扣回买家，并产生通知与审计。
TEST_F(MarketplaceIntegrationTest, ReturnAfterCompletedOrderRefundsAndNotifies) {
    const long long productId =
        publishProduct("机械键盘", "热插拔轴体", "外设", 100.0, 2);
    ASSERT_NE(productId, 0);
    const long long orderId = completeOrder(productId);
    ASSERT_NE(orderId, 0);

    EXPECT_DOUBLE_EQ(store.accounts.at(buyer).balance, 900.0);
    EXPECT_DOUBLE_EQ(store.accounts.at(seller).balance, 100.0);

    auto applied = returns.apply(buyer, orderId, "质量问题");
    ASSERT_TRUE(applied.ok()) << applied.msg;
    const long long returnId = applied.value;

    ASSERT_TRUE(returns.review(admin, returnId).ok());
    ASSERT_TRUE(returns.confirmDelivered(buyer, returnId, "SF123").ok());
    ASSERT_TRUE(returns.confirmArrival(admin, returnId).ok());
    ASSERT_TRUE(returns.confirmReceived(seller, returnId).ok());

    EXPECT_EQ(store.orders.at(orderId).status, OrderStatus::Returned);
    EXPECT_EQ(store.returnRequests.at(returnId).status, ReturnStatus::Refunded);
    EXPECT_DOUBLE_EQ(store.accounts.at(buyer).balance, 1000.0);
    EXPECT_DOUBLE_EQ(store.accounts.at(seller).balance, 0.0);
    EXPECT_DOUBLE_EQ(trades.escrowBalance(), 0.0);

    EXPECT_TRUE(hasNotification(notifications.listFor(buyer),
                                NotificationType::ReturnRefunded));
    EXPECT_TRUE(hasNotification(notifications.listFor(seller),
                                NotificationType::ReturnRefunded));

    bool allowed = false;
    const auto audit = notifications.listAudit(admin, allowed);
    EXPECT_TRUE(allowed);
    EXPECT_TRUE(hasAudit(audit, "return_received"));

    bool buyerAllowed = true;
    notifications.listAudit(buyer, buyerAllowed);
    EXPECT_FALSE(buyerAllowed);
}

// 场景 4：Auth + Product + Message + Moderation + Notification
// 买卖双方会话可被复用于举报工单，管理员凭工单只读查看并留痕。
TEST_F(MarketplaceIntegrationTest, MessagingAndModerationReuseSameConversation) {
    const long long productId =
        publishProduct("复古相机", "九五新数码相机", "数码", 200.0, 5);
    ASSERT_NE(productId, 0);

    auto conversation = messages.openConversation(buyer, productId);
    ASSERT_TRUE(conversation.ok()) << conversation.msg;
    const long long conversationId = conversation.value;

    auto reopened = messages.openConversation(buyer, productId);
    ASSERT_TRUE(reopened.ok());
    EXPECT_EQ(reopened.value, conversationId) << "同一买卖双方重复打开应幂等";

    ASSERT_TRUE(messages.send(buyer, conversationId, MessageKind::Text, "还有货吗").ok());
    ASSERT_TRUE(messages.send(seller, conversationId, MessageKind::Text, "有的").ok());
    auto listed = messages.list(buyer, conversationId);
    ASSERT_TRUE(listed.ok()) << listed.msg;
    ASSERT_EQ(listed.value.size(), 2u);

    auto ticket = moderation.createTicket(buyer, productId, "描述不符");
    ASSERT_TRUE(ticket.ok()) << ticket.msg;

    auto viewed = moderation.viewConversationWithTicket(admin, ticket.value);
    ASSERT_TRUE(viewed.ok()) << viewed.msg;
    ASSERT_EQ(viewed.value.size(), 2u);
    EXPECT_EQ(viewed.value[0].content, "还有货吗");

    EXPECT_EQ(moderation.viewConversationWithTicket(buyer, ticket.value).code,
              Err::Forbidden);
    EXPECT_TRUE(moderation.closeTicket(admin, ticket.value).ok());

    EXPECT_TRUE(hasNotification(notifications.listFor(seller),
                                NotificationType::TicketCreated));

    bool allowed = false;
    const auto audit = notifications.listAudit(admin, allowed);
    EXPECT_TRUE(allowed);
    EXPECT_TRUE(hasAudit(audit, "view_private_conversation"));
}

}  // namespace
