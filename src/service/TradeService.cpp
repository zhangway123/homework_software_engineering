//Trade Service
#include "TradeService.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <mutex>
#include <string>

#include "service/Activity.h"

namespace {
// 卖家确认后买家须在 2 小时内付款，超时自动取消（REQ-014）
constexpr std::chrono::seconds kPaymentTimeout{2 * 60 * 60};
// 预约后 24 小时卖家未确认，自动取消（REQ-012）
constexpr std::chrono::seconds kConfirmTimeout{24 * 60 * 60};
// 付款后 7 天卖家未发货，交易无效并退款（REQ-015）
constexpr std::chrono::seconds kShipTimeout{7 * 24 * 60 * 60};
// 发货后 7 天买家未确认收货，自动打款给卖家（REQ-015）
constexpr std::chrono::seconds kReceiptTimeout{7 * 24 * 60 * 60};

template <typename T>
Status checkVersion(const T& entity, long long expectedVersion) {
    if (expectedVersion >= 0 && entity.version != expectedVersion)
        return Status::fail(Err::VersionConflict, "页面已过期，请刷新后重试");
    return Status::good();
}

// 预约占用的库存回到商品；商品已被删除时忽略
void releaseStock(Store& store, const Reservation& r) {
    auto productIt = store.products.find(r.commodityId);
    if (productIt != store.products.end()) {
        productIt->second.remaining += r.amount;
        ++productIt->second.version;
    }
}

// 订单对应的托管记录；同一订单只会有一条
EscrowRecord* findEscrow(Store& store, long long orderId) {
    for (auto& entry : store.escrows) {
        if (entry.second.orderId == orderId)
            return &entry.second;
    }
    return nullptr;
}

// 同一买家对同一商品只能有一条进行中的预约（REQ-001 / REQ-019）
bool hasActiveReservation(const Store& store, long long buyerId, long long productId) {
    for (const auto& entry : store.reservations) {
        const Reservation& r = entry.second;
        if (r.purchaserId == buyerId && r.commodityId == productId &&
            (r.status == ReservationStatus::Pending ||
             r.status == ReservationStatus::Confirmed))
            return true;
    }
    return false;
}

void notifyReservationCancelled(Store& store, const Reservation& r, const std::string& why,
                                Clock::TimePoint now) {
    activity::notify(store, r.purchaserId, NotificationType::ReservationCancelled, r.id,
                     "预约 #" + std::to_string(r.id) + " 已取消：" + why, now);
    activity::notify(store, r.sellerId, NotificationType::ReservationCancelled, r.id,
                     "预约 #" + std::to_string(r.id) + " 已取消：" + why, now);
}
}  // namespace

Result<long long> TradeService::reserve(long long buyerId, long long productId, int amount) {
    std::lock_guard<std::mutex> lock(store.mutexLock);

    if (amount <= 0)
        return Result<long long>::fail(Err::InvalidArg, "amount must be positive");

    auto accountIt = store.accounts.find(buyerId);
    if (accountIt == store.accounts.end())
        return Result<long long>::fail(Err::Unauthorized, "invalid account id");
    if (!accountIt->second.hasAbility(Buyer))
        return Result<long long>::fail(Err::Forbidden, "No Accessibility!");

    auto productIt = store.products.find(productId);
    if (productIt == store.products.end())
        return Result<long long>::fail(Err::NotFound, "invalid product id");

    Commodity& product = productIt->second;

    if (product.sellerId == buyerId)
        return Result<long long>::fail(Err::Forbidden, "cannot reserve your own product");
    if (!product.can_reserve() || product.remaining < amount)
        return Result<long long>::fail(Err::OutOfStock, "Can Not Reserve!");

    if (hasActiveReservation(store, buyerId, productId))
        return Result<long long>::fail(Err::DuplicateReservation, "product already reserved");

    product.remaining -= amount;
    ++product.version;

    const Clock::TimePoint now = clock.now();
    long long reservationId = store.newId();
    Reservation r = Reservation::create(reservationId, product, accountIt->second, amount);
    r.createdAt = now;
    r.version = 0;

    store.reservations[reservationId] = r;
    activity::audit(store, buyerId, "reserve", "reservation", reservationId,
                    "product=" + std::to_string(productId) + " amount=" + std::to_string(amount),
                    now);
    activity::notify(store, product.sellerId, NotificationType::ReservationCreated,
                     reservationId,
                     "商品 #" + std::to_string(productId) + " 有新的预约，请 24 小时内确认",
                     now);
    return Result<long long>::good(reservationId);
}

Result<long long> TradeService::cancelReservation(long long buyerId, long long reservationId,
                                                  long long expectedVersion) {
    std::lock_guard<std::mutex> lock(store.mutexLock);

    auto accountIt = store.accounts.find(buyerId);
    if (accountIt == store.accounts.end())
        return Result<long long>::fail(Err::Unauthorized, "invalid account id");
    if (!accountIt->second.hasAbility(Buyer))
        return Result<long long>::fail(Err::Forbidden, "No Accessibility!");

    auto reservationIt = store.reservations.find(reservationId);
    if (reservationIt == store.reservations.end())
        return Result<long long>::fail(Err::NotFound, "invalid reservation id");

    Reservation& r = reservationIt->second;

    // 只能取消自己的预约（REQ-017：服务端独立鉴权）
    if (r.purchaserId != buyerId)
        return Result<long long>::fail(Err::Forbidden, "not your reservation");
    // 卖家确认后买家不可再取消（REQ-012）
    if (r.status != ReservationStatus::Pending)
        return Result<long long>::fail(Err::InvalidState, "only pending reservation can be cancelled");
    if (Status s = checkVersion(r, expectedVersion); !s.ok())
        return Result<long long>::fail(s.code, s.msg);

    releaseStock(store, r);
    r.status = ReservationStatus::Cancelled;
    ++r.version;

    const Clock::TimePoint now = clock.now();
    notifyReservationCancelled(store, r, "买家手动取消", now);
    activity::audit(store, buyerId, "cancel_reservation", "reservation", r.id, "manual", now);
    return Result<long long>::good(reservationId);
}

Result<long long> TradeService::confirmReservation(
    long long sellerId,
    long long reservationId,
    double changedPrice,
    long long expectedVersion
) {
    std::lock_guard<std::mutex> lock(store.mutexLock);

    auto accountIt = store.accounts.find(sellerId);
    if (accountIt == store.accounts.end())
        return Result<long long>::fail(Err::Unauthorized, "invalid account id");
    if (!accountIt->second.hasAbility(Seller))
        return Result<long long>::fail(Err::Forbidden, "No Accessibility!");

    auto reservationIt = store.reservations.find(reservationId);
    if (reservationIt == store.reservations.end())
        return Result<long long>::fail(Err::NotFound, "invalid reservation id");

    Reservation& r = reservationIt->second;

    // 只能确认自己商品的预约
    if (r.sellerId != sellerId)
        return Result<long long>::fail(Err::Forbidden, "not your reservation");
    if (r.status != ReservationStatus::Pending)
        return Result<long long>::fail(Err::InvalidState, "invalid reservation status");
    if (Status s = checkVersion(r, expectedVersion); !s.ok())
        return Result<long long>::fail(s.code, s.msg);

    // 前端校验不可信，服务端仍需独立校验（REQ-017）
    if (changedPrice != -1) {
        if (!std::isfinite(changedPrice) || changedPrice <= 0)
            return Result<long long>::fail(
                Err::InvalidArg, "changed price must be a positive finite number");
        r.commodityPrice = changedPrice;
    }

    r.status = ReservationStatus::Confirmed;
    r.confirmedAt = clock.now();
    ++r.version;

    activity::notify(store, r.purchaserId, NotificationType::ReservationConfirmed,
                     r.id,
                     "预约 #" + std::to_string(r.id) + " 已被卖家确认，请在 2 小时内付款",
                     r.confirmedAt);
    activity::audit(store, sellerId, "confirm_reservation", "reservation", r.id, "ok",
                    r.confirmedAt);
    return Result<long long>::good(reservationId);
}

Result<long long> TradeService::buy(long long buyerId, long long reservationId,
                                    long long expectedVersion) {
    std::lock_guard<std::mutex> lock(store.mutexLock);

    auto accountIt = store.accounts.find(buyerId);
    if (accountIt == store.accounts.end())
        return Result<long long>::fail(Err::Unauthorized, "invalid account id");
    if (!accountIt->second.hasAbility(Buyer))
        return Result<long long>::fail(Err::Forbidden, "No Accessibility!");

    auto reservationIt = store.reservations.find(reservationId);
    if (reservationIt == store.reservations.end())
        return Result<long long>::fail(Err::NotFound, "invalid reservation id");

    Reservation& r = reservationIt->second;

    if (r.purchaserId != buyerId)
        return Result<long long>::fail(Err::Forbidden, "not your reservation");
    if (r.status != ReservationStatus::Confirmed)
        return Result<long long>::fail(Err::InvalidState, "reservation not confirmed yet");
    if (Status s = checkVersion(r, expectedVersion); !s.ok())
        return Result<long long>::fail(s.code, s.msg);

    // 确认后 2 小时未付款：自动取消并释放余量（REQ-014）
    const Clock::TimePoint now = clock.now();
    if (r.confirmedAt != Clock::TimePoint{} && now - r.confirmedAt > kPaymentTimeout) {
        releaseStock(store, r);
        r.status = ReservationStatus::Cancelled;
        ++r.version;
        notifyReservationCancelled(store, r, "确认后 2 小时未付款", now);
        activity::audit(store, 0, "payment_timeout", "reservation", r.id, "auto cancel", now);
        return Result<long long>::fail(Err::Expired, "payment timeout, reservation cancelled");
    }

    Account& buyer = accountIt->second;
    double totalPrice = r.commodityPrice * r.amount;

    if (buyer.balance < totalPrice)
        return Result<long long>::fail(Err::InsufficientBalance, "insufficient balance");

    buyer.balance -= totalPrice;

    long long orderId = store.newId();
    store.orders[orderId] = Order::create(orderId, r, buyer);

    Order& order = store.orders[orderId];
    // 货款由平台托管，确认收货后再转给卖家（REQ-015）
    order.status = OrderStatus::Paid;
    order.paidAt = now;
    // 记录本应适用的付款截止时间，供前端展示（REQ-014）
    order.payDeadline = r.confirmedAt + kPaymentTimeout;
    order.version = 0;

    // 货款进入平台托管：生成托管记录，卖家此时还不能拿到钱（REQ-015）
    long long escrowId = store.newId();
    EscrowRecord escrow = EscrowRecord::create(escrowId, order);
    escrow.heldAt = now;
    store.escrows[escrowId] = escrow;

    // 预约对应的库存已在 reserve 时扣减，这里只推进状态
    r.status = ReservationStatus::Completed;
    ++r.version;

    activity::audit(store, buyerId, "pay", "order", orderId,
                    "amount=" + std::to_string(totalPrice), now);
    activity::notify(store, r.sellerId, NotificationType::OrderPaid, orderId,
                     "订单 #" + std::to_string(orderId) + " 买家已付款，货款进入平台托管，请 7 天内发货",
                     now);
    return Result<long long>::good(orderId);
}

Status TradeService::ship(long long sellerId, long long orderId, long long expectedVersion) {
    std::lock_guard<std::mutex> lock(store.mutexLock);

    auto accountIt = store.accounts.find(sellerId);
    if (accountIt == store.accounts.end())
        return Status::fail(Err::Unauthorized, "invalid account id");
    if (!accountIt->second.hasAbility(Seller))
        return Status::fail(Err::Forbidden, "No Accessibility!");

    auto orderIt = store.orders.find(orderId);
    if (orderIt == store.orders.end())
        return Status::fail(Err::NotFound, "invalid order id");

    Order& order = orderIt->second;

    if (order.sellerId != sellerId)
        return Status::fail(Err::Forbidden, "not your order");
    if (order.status != OrderStatus::Paid)
        return Status::fail(Err::InvalidState, "only paid order can be shipped");
    if (Status s = checkVersion(order, expectedVersion); !s.ok()) return s;

    order.status = OrderStatus::Shipped;
    order.shippedAt = clock.now();
    ++order.version;

    activity::audit(store, sellerId, "ship", "order", order.id, "ok", order.shippedAt);
    activity::notify(store, order.buyerId, NotificationType::OrderShipped, order.id,
                     "订单 #" + std::to_string(order.id) + " 卖家已发货，请及时确认收货",
                     order.shippedAt);
    return Status::good();
}

Status TradeService::confirmReceipt(long long buyerId, long long orderId,
                                    long long expectedVersion) {
    std::lock_guard<std::mutex> lock(store.mutexLock);

    auto accountIt = store.accounts.find(buyerId);
    if (accountIt == store.accounts.end())
        return Status::fail(Err::Unauthorized, "invalid account id");
    if (!accountIt->second.hasAbility(Buyer))
        return Status::fail(Err::Forbidden, "No Accessibility!");

    auto orderIt = store.orders.find(orderId);
    if (orderIt == store.orders.end())
        return Status::fail(Err::NotFound, "invalid order id");

    Order& order = orderIt->second;

    if (order.buyerId != buyerId)
        return Status::fail(Err::Forbidden, "not your order");
    if (order.status != OrderStatus::Shipped)
        return Status::fail(Err::InvalidState, "only shipped order can be confirmed");
    if (Status s = checkVersion(order, expectedVersion); !s.ok()) return s;

    auto escrowIt = std::find_if(
        store.escrows.begin(), store.escrows.end(),
        [orderId](const std::pair<const long long, EscrowRecord>& entry) {
            return entry.second.orderId == orderId && entry.second.status == EscrowStatus::Held;
        }
    );
    if (escrowIt == store.escrows.end())
        return Status::fail(Err::NotFound, "escrow record not found");

    auto sellerIt = store.accounts.find(order.sellerId);
    if (sellerIt == store.accounts.end())
        return Status::fail(Err::NotFound, "seller account not found");

    const Clock::TimePoint now = clock.now();
    sellerIt->second.balance += escrowIt->second.amount;
    escrowIt->second.status = EscrowStatus::Released;
    escrowIt->second.releasedAt = now;

    order.status = OrderStatus::Completed;
    order.receivedAt = now;
    ++order.version;

    activity::audit(store, buyerId, "confirm_receipt", "order", order.id, "escrow released", now);
    activity::notify(store, order.sellerId, NotificationType::OrderCompleted, order.id,
                     "订单 #" + std::to_string(order.id) + " 买家已确认收货，货款已转入您的余额",
                     now);
    return Status::good();
}

Status TradeService::adminResolveOrder(long long adminId, long long orderId,
                                       bool continueTrade, const std::string& note) {
    std::lock_guard<std::mutex> lock(store.mutexLock);

    auto adminIt = store.accounts.find(adminId);
    if (adminIt == store.accounts.end())
        return Status::fail(Err::Unauthorized, "invalid account id");
    if (!adminIt->second.hasAbility(Admin))
        return Status::fail(Err::Forbidden, "No Accessibility!");

    auto orderIt = store.orders.find(orderId);
    if (orderIt == store.orders.end())
        return Status::fail(Err::NotFound, "invalid order id");
    Order& order = orderIt->second;
    if (order.status != OrderStatus::Paid &&
        order.status != OrderStatus::Shipped &&
        order.status != OrderStatus::Completed)
        return Status::fail(Err::InvalidState, "order cannot be arbitrated in current state");

    const Clock::TimePoint now = clock.now();
    if (continueTrade) {
        activity::audit(store, adminId, "order_arbitrate", "order", order.id,
                        "continue " + note, now);
        activity::notify(store, order.buyerId, NotificationType::OrderArbitration, order.id,
                         "订单 #" + std::to_string(order.id) +
                             " 经管理员裁决继续交易" +
                             (note.empty() ? "" : "：" + note),
                         now);
        activity::notify(store, order.sellerId, NotificationType::OrderArbitration, order.id,
                         "订单 #" + std::to_string(order.id) +
                             " 经管理员裁决继续交易" +
                             (note.empty() ? "" : "：" + note),
                         now);
        return Status::good();
    }

    if (note.empty())
        return Status::fail(Err::InvalidArg, "终止交易时必须填写裁决理由");

    EscrowRecord* escrow = findEscrow(store, order.id);
    auto buyerIt = store.accounts.find(order.buyerId);
    if (escrow == nullptr || buyerIt == store.accounts.end())
        return Status::fail(Err::NotFound, "escrow or buyer not found");

    const bool wasCompleted = order.status == OrderStatus::Completed;
    const double amount = escrow->amount;

    if (escrow->status == EscrowStatus::Held) {
        buyerIt->second.balance += amount;
        escrow->status = EscrowStatus::Refunded;
        escrow->refundedAt = now;
        order.status = OrderStatus::Closed;
    }
    else if (escrow->status == EscrowStatus::Released) {
        auto sellerIt = store.accounts.find(order.sellerId);
        if (sellerIt == store.accounts.end())
            return Status::fail(Err::NotFound, "seller account not found");
        if (sellerIt->second.balance < amount)
            return Status::fail(Err::InvalidState, "seller balance insufficient for refund");
        sellerIt->second.balance -= amount;
        buyerIt->second.balance += amount;
        escrow->status = EscrowStatus::Refunded;
        escrow->refundedAt = now;
        order.status = wasCompleted ? OrderStatus::Returned : OrderStatus::Closed;
    }
    else {
        return Status::fail(Err::InvalidState, "escrow already refunded");
    }

    ++order.version;
    // 交易终止，库存回到商品（若商品仍存在）
    auto productIt = store.products.find(order.commodityId);
    if (productIt != store.products.end()) {
        productIt->second.remaining += order.amount;
        ++productIt->second.version;
    }

    activity::notify(store, order.buyerId, NotificationType::OrderArbitration, order.id,
                     "订单 #" + std::to_string(order.id) +
                         " 经管理员裁决终止交易，托管货款已退还：" + note,
                     now);
    activity::notify(store, order.sellerId, NotificationType::OrderArbitration, order.id,
                     "订单 #" + std::to_string(order.id) +
                         " 经管理员裁决终止交易，货款已退回买家：" + note,
                     now);
    activity::audit(store, adminId, "order_arbitrate", "order", order.id,
                    "terminate " + note, now);
    return Status::good();
}

int TradeService::sweepTimeouts() {
    std::lock_guard<std::mutex> lock(store.mutexLock);

    const Clock::TimePoint now = clock.now();
    int changed = 0;

    // 1) 预约超时：待确认 24 小时、已确认 2 小时未付款（REQ-012 / REQ-014）
    for (auto& entry : store.reservations) {
        Reservation& r = entry.second;

        bool expired = false;
        if (r.status == ReservationStatus::Pending)
            expired = now - r.createdAt > kConfirmTimeout;
        else if (r.status == ReservationStatus::Confirmed)
            expired = now - r.confirmedAt > kPaymentTimeout;
        if (!expired)
            continue;

        releaseStock(store, r);
        r.status = ReservationStatus::Cancelled;
        ++r.version;
        notifyReservationCancelled(store, r, "超时未处理，系统自动取消", now);
        activity::audit(store, 0, "timeout_cancel", "reservation", r.id, "auto", now);
        ++changed;
    }

    // 2) 订单超时：卖家 7 天未发货 / 买家 7 天未确认收货（REQ-015）
    for (auto& entry : store.orders) {
        Order& order = entry.second;

        if (order.status == OrderStatus::Paid && now - order.paidAt > kShipTimeout) {
            EscrowRecord* escrow = findEscrow(store, order.id);
            auto buyerIt = store.accounts.find(order.buyerId);
            if (escrow == nullptr || escrow->status != EscrowStatus::Held ||
                buyerIt == store.accounts.end())
                continue;

            buyerIt->second.balance += escrow->amount;
            escrow->status = EscrowStatus::Refunded;
            escrow->refundedAt = now;
            order.status = OrderStatus::Closed;
            ++order.version;

            // 交易无效，商品库存回到商品（若商品仍存在）
            auto productIt = store.products.find(order.commodityId);
            if (productIt != store.products.end()) {
                productIt->second.remaining += order.amount;
                ++productIt->second.version;
            }

            activity::notify(store, order.buyerId, NotificationType::ShipTimeoutRefund,
                             order.id,
                             "订单 #" + std::to_string(order.id) +
                                 " 卖家 7 天未发货，交易关闭，托管货款已全额退还",
                             now);
            activity::notify(store, order.sellerId, NotificationType::ShipTimeoutRefund,
                             order.id,
                             "订单 #" + std::to_string(order.id) +
                                 " 因 7 天未发货已关闭，托管货款已退还买家",
                             now);
            activity::audit(store, 0, "ship_timeout_refund", "order", order.id, "auto", now);
            ++changed;
        }
        else if (order.status == OrderStatus::Shipped &&
                 now - order.shippedAt > kReceiptTimeout) {
            EscrowRecord* escrow = findEscrow(store, order.id);
            auto sellerIt = store.accounts.find(order.sellerId);
            if (escrow == nullptr || escrow->status != EscrowStatus::Held ||
                sellerIt == store.accounts.end())
                continue;

            sellerIt->second.balance += escrow->amount;
            escrow->status = EscrowStatus::Released;
            escrow->releasedAt = now;
            order.status = OrderStatus::Completed;
            order.receivedAt = now;
            ++order.version;

            activity::notify(store, order.buyerId, NotificationType::OrderCompleted, order.id,
                             "订单 #" + std::to_string(order.id) +
                                 " 已 7 天未确认收货，系统自动确认并打款给卖家",
                             now);
            activity::notify(store, order.sellerId, NotificationType::OrderCompleted, order.id,
                             "订单 #" + std::to_string(order.id) +
                                 " 已自动完成，货款已转入您的余额",
                             now);
            activity::audit(store, 0, "auto_complete", "order", order.id, "auto", now);
            ++changed;
        }
    }

    return changed;
}

double TradeService::escrowBalance() {
    std::lock_guard<std::mutex> lock(store.mutexLock);
    double total = 0;
    for (const auto& entry : store.escrows) {
        if (entry.second.status == EscrowStatus::Held)
            total += entry.second.amount;
    }
    return total;
}

std::vector<Reservation> TradeService::listReservationsFor(long long accountId) {
    std::lock_guard<std::mutex> lock(store.mutexLock);
    std::vector<Reservation> out;

    auto accountIt = store.accounts.find(accountId);
    if (accountIt == store.accounts.end()) return out;
    const bool isAdmin = accountIt->second.hasAbility(Admin);

    for (const auto& entry : store.reservations) {
        const Reservation& r = entry.second;
        if (isAdmin || r.purchaserId == accountId || r.sellerId == accountId)
            out.push_back(r);
    }
    std::sort(out.begin(), out.end(),
              [](const Reservation& a, const Reservation& b) { return a.id < b.id; });
    return out;
}

std::vector<Order> TradeService::listOrdersFor(long long accountId) {
    std::lock_guard<std::mutex> lock(store.mutexLock);
    std::vector<Order> out;

    auto accountIt = store.accounts.find(accountId);
    if (accountIt == store.accounts.end()) return out;
    const bool isAdmin = accountIt->second.hasAbility(Admin);

    for (const auto& entry : store.orders) {
        const Order& o = entry.second;
        if (isAdmin || o.buyerId == accountId || o.sellerId == accountId)
            out.push_back(o);
    }
    std::sort(out.begin(), out.end(),
              [](const Order& a, const Order& b) { return a.id < b.id; });
    return out;
}

std::vector<Reservation> TradeService::listReservations() {
    std::lock_guard<std::mutex> lock(store.mutexLock);
    std::vector<Reservation> out;
    out.reserve(store.reservations.size());
    for (const auto& entry : store.reservations) out.push_back(entry.second);
    std::sort(out.begin(), out.end(),
              [](const Reservation& a, const Reservation& b) { return a.id < b.id; });
    return out;
}

std::vector<Order> TradeService::listOrders() {
    std::lock_guard<std::mutex> lock(store.mutexLock);
    std::vector<Order> out;
    out.reserve(store.orders.size());
    for (const auto& entry : store.orders) out.push_back(entry.second);
    std::sort(out.begin(), out.end(),
              [](const Order& a, const Order& b) { return a.id < b.id; });
    return out;
}
