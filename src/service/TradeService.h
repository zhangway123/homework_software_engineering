//Trade Service
#pragma once

#include "common/Result.h"
#include "common/Clock.h"
#include "store/Store.h"
#include <vector>

struct TradeService {
    // 时钟由 main 统一创建并注入，测试时可换成 FakeClock 验证超时（REQ-014）
    explicit TradeService(Store& store, Clock& clock) : store(store), clock(clock) {}

    // 买家预约商品：扣减余量并生成预约记录（REQ-001 / REQ-019）
    Result<long long> reserve(long long buyerId, long long productId, int amount = 1);

    // 买家取消预约，恢复余量（REQ-012）；expectedVersion 用于乐观锁（REQ-019）
    Result<long long> cancelReservation(long long buyerId, long long reservationId,
                                        long long expectedVersion = -1);

    // 卖家确认预约，可同时调整价格（REQ-014）；changedPrice 用 double 保留金额小数
    Result<long long> confirmReservation(
        long long sellerId,
        long long reservationId,
        double changedPrice = -1,
        long long expectedVersion = -1
    );

    // 买家付款，货款进入平台托管（REQ-014 / REQ-015）
    Result<long long> buy(long long buyerId, long long reservationId,
                          long long expectedVersion = -1);

    // 平台当前托管的货款总额（REQ-015）
    double escrowBalance();

    // 只读查询，按账号可见性过滤（REQ-017）
    std::vector<Reservation> listReservationsFor(long long accountId);
    std::vector<Order> listOrdersFor(long long accountId);

    // 内部/管理员全量视图
    std::vector<Reservation> listReservations();
    std::vector<Order> listOrders();

    // 卖家发货，订单进入已发货状态（REQ-015）
    Status ship(long long sellerId, long long orderId, long long expectedVersion = -1);

    // 买家确认收货，托管货款转给卖家（REQ-015）
    Status confirmReceipt(long long buyerId, long long orderId,
                          long long expectedVersion = -1);

    // 商品下架/隐藏后，已产生交易由管理员裁决继续或终止（REQ-010）
    Status adminResolveOrder(long long adminId, long long orderId,
                             bool continueTrade, const std::string& note);

    // 扫描并处理全部超时（REQ-012 / REQ-014 / REQ-015），并发送通知。
    int sweepTimeouts();

private:
    Store& store;
    Clock& clock;
};
