#pragma once

#include <string>
#include "common/Clock.h"

// 买家对已完成订单的评价（REQ-011 排序数据来源之一）。
// 一单一评：orderId 唯一；只有 OrderStatus::Completed 且属于买家的订单可评。
struct Rating {
    long long id = 0;
    long long orderId = 0;
    long long productId = 0;
    long long buyerId = 0;
    int score = 5;                 // 1~5 星
    std::string content;
    Clock::TimePoint at{};
};
