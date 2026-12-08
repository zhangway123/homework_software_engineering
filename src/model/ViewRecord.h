#pragma once

#include "common/Clock.h"

// 商品详情页的一次浏览（REQ-011 浏览量来源）。
// 同一 (productId, viewerId) 24 小时内只记一条，由 RatingService::recordView 去重；
// 统计口径为近 30 天去重后的 viewerId 数量。
struct ViewRecord {
    long long id = 0;
    long long productId = 0;
    long long viewerId = 0;
    Clock::TimePoint at{};
};
