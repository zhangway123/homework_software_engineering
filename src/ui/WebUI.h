#pragma once
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "common/ThreadPool.h"

struct AuthService;
struct ProductService;
struct TradeService;
struct ReturnService;
struct SearchService;
struct SearchQuery;
struct MessageService;
struct RatingService;
struct ModerationService;
struct NotificationService;
struct ScoreConfig;

// 一次 HTTP 响应需要携带的内容：JSON 正文 + 可选的 Set-Cookie
struct WebReply {
    std::string json;
    std::string setCookie;  // 非空时写入 Set-Cookie 响应头
};

// 一个极简的本地 Web 界面，用于手工测试注册、商品与审核流程。
// 职责与 ConsoleUI 一致：只负责收输入、调 Service、展示 Result。
//
// 登录后 UI 会种一个 HttpOnly 的会话 Cookie，页面上的卖家 / 管理员身份
// 全部由服务端会话推导，前端不再手填 id。
struct WebUI {
    explicit WebUI(AuthService& authService, ProductService& productService,
                   TradeService& tradeService, ReturnService& returnService,
                   SearchService& searchService, RatingService& ratingService,
                   ModerationService& moderationService,
                   NotificationService& notificationService,
                   MessageService& messageService,
                   unsigned short port = 8080, unsigned threadCount = 0);
    ~WebUI();  // 停线程池：先 join worker，再让成员析构

    void run();

    // 公共 API
    std::string readyResponse() const;


    // 页面
    std::string registrationPage() const;
    std::string helpPage() const;
    std::string productPage() const;
    std::string ordersPage() const;
    std::string sellerPage() const;
    std::string adminPage() const;
    std::string messagesPage() const;
    std::string accountPage() const;
    std::string opPage() const;

    WebReply handleRegister(const std::string& body);
    WebReply handleLogin(const std::string& body);
    WebReply handleLogout(const std::string& cookieHeader);

    std::string meJson(const std::string& cookieHeader);
    long long sessionAccount(const std::string& cookieHeader) const;

    // 后台建号（仅管理员，D-001）
    std::string handleCreateAccount(const std::string& body, long long accountId);
    std::string handleRecharge(const std::string& body, long long accountId);
    std::string handleAddProduct(long long accountId);
    std::string handleSaveDraft(const std::string& body, long long accountId);
    std::string handleSubmitReview(const std::string& body, long long accountId);
    std::string handleSubmitModification(const std::string& body, long long accountId);
    std::string handleReview(const std::string& body, long long accountId);
    std::string handleRemoveFromShelf(const std::string& body, long long accountId);
    std::string handleHideProduct(const std::string& body, long long accountId);
    std::string handleRestoreProduct(const std::string& body, long long accountId);

    std::string handleReserve(const std::string& body, long long accountId);
    std::string handleCancelReservation(const std::string& body, long long accountId);
    std::string handleConfirmReservation(const std::string& body, long long accountId);
    std::string handleBuy(const std::string& body, long long accountId);
    std::string handleShip(const std::string& body, long long accountId);
    std::string handleConfirmReceipt(const std::string& body, long long accountId);
    std::string handleResolveOrder(const std::string& body, long long accountId);

    std::string handleReturnApply(const std::string& body, long long accountId);
    std::string handleReturnReview(const std::string& body, long long accountId);
    std::string handleReturnDelivered(const std::string& body, long long accountId);
    std::string handleReturnArrival(const std::string& body, long long accountId);
    std::string handleReturnReceived(const std::string& body, long long accountId);

    // 消息 / 会话（REQ-006）
    std::string handleOpenConversation(const std::string& body, long long accountId);
    std::string handleSendMessage(const std::string& body, long long accountId);
    std::string conversationsJson(long long accountId);
    std::string messagesJson(long long conversationId, long long accountId);

    // 搜索（REQ-011 / REQ-013）
    std::string searchJson(const SearchQuery& query, long long accountId);

    // 评价 / 浏览 / 权重（REQ-011）
    std::string handleRate(const std::string& body, long long accountId);
    std::string handleView(const std::string& body, long long accountId);
    std::string scoreConfigJson();
    std::string handleSetScoreConfig(const std::string& body, long long accountId);

    // 举报工单与管理员查看私信（REQ-005）
    std::string handleCreateTicket(const std::string& body, long long accountId);
    std::string ticketsJson(long long accountId);
    std::string moderationConversationJson(long long ticketId, long long accountId);
    std::string handleCloseTicket(const std::string& body, long long accountId);

    // 通知与审计（REQ-008/009/.../017）
    std::string notificationsJson(long long accountId);
    std::string handleMarkNotificationsRead(long long accountId);
    std::string auditJson(long long accountId);

    // 按账号可见性过滤的只读列表（REQ-017 / REQ-025）
    std::string productsJson(long long accountId);
    std::string reviewsJson(long long accountId);
    std::string reservationsJson(long long accountId);
    std::string ordersJson(long long accountId);
    std::string returnsJson(long long accountId);
    std::string escrowJson(long long accountId);
    std::string registeredUsersJson(long long accountId);

private:
    struct RegisteredAccount {
        long long id = 0;
        std::string username;
    };

    std::string createSession(long long accountId);
    void destroySession(const std::string& cookieHeader);

    AuthService& auth;
    ProductService& products;
    TradeService& trades;
    ReturnService& returns;
    SearchService& search;
    RatingService& ratings;
    ModerationService& moderation;
    NotificationService& notifications;
    MessageService& messages;
    unsigned short port;
    bool demoMode_ = false;     // OI_DEMO=1 才允许自助充值
    bool secureCookie_ = false; // OI_HTTPS=1 时给 Cookie 加 Secure

    std::vector<RegisteredAccount> registered;
    std::unordered_map<std::string, long long> sessions;

    mutable std::mutex uiMutex;

    // 必须【最后声明】：成员逆序析构，worker 先 join，再释放 sessions / registered。
    ThreadPool pool;
};
