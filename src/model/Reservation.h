#pragma once
#include "Commodity.h"
#include "Account.h"
#include "Enums.h"
#include "common/Clock.h"

struct Reservation{
    int id = 0;
    int sellerId = 0;
    int purchaserId = 0;
    int commodityId = 0;

    double commodityPrice = 0;
    int amount = 0;

    Clock::TimePoint createdAt{};
    Clock::TimePoint confirmedAt{};

    ReservationStatus status = ReservationStatus::Pending;

    // 乐观锁版本号（REQ-019）：取消/确认/付款时校验旧页面版本
    long long version = 0;

    static Reservation create(long long reservationId, Commodity commodity, Account purchaser, int amount){
        Reservation r;
        r.id = reservationId;
        r.status = ReservationStatus::Pending;
        r.purchaserId = purchaser.id;
        r.sellerId = commodity.sellerId;
        r.commodityId = commodity.id;
        r.amount = amount;
        r.commodityPrice = commodity.price;

        return r;
    }

};
