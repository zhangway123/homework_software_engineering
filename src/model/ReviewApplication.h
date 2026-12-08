#pragma once
#include <string>
#include "Enums.h"
#include "Commodity.h"
#include "common/Clock.h"

struct ReviewApplication{
    long long id = 0, productId = 0, sellerId = 0, reviewerId = 0;
    std::string rejectReason;
    ReviewStatus status = ReviewStatus::Pending;
    ReviewType type = ReviewType::Create;

    Commodity pastSnapshot;
    Commodity snapshot;

    Clock::TimePoint createdAt{};
    Clock::TimePoint reviewedAt{};
};
