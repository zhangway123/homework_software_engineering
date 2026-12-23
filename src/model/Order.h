#pragma once
#include "Reservation.h"
#include "Enums.h"
#include "common/Clock.h"

struct Order{
    int id = 0;
    int reservationId = 0;
    int buyerId = 0;
    int sellerId = 0;
    int commodityId = 0;

    double commodityPrice = 0;
    int amount = 0;

    double totalPrice = 0;

    OrderStatus status = OrderStatus::PendingPayment;

    // 乐观锁版本号（REQ-019）
    long long version = 0;

    Clock::TimePoint payDeadline{}, paidAt{}, shippedAt{}, receivedAt{};

    static Order create(long long orderId, Reservation res, Account buyer){
        Order o;
        o.id = orderId;
        o.reservationId = res.id;
        o.buyerId = buyer.id;
        o.sellerId = res.sellerId;
        o.commodityId = res.commodityId;

        o.commodityPrice = res.commodityPrice;
        o.amount = res.amount;
        o.totalPrice = o.commodityPrice * o.amount;

        o.status = OrderStatus::PendingPayment;

        // 时间字段（payDeadline / paidAt / shippedAt / receivedAt）按约定暂不填写
        return o;
    }



};
