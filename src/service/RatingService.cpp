#include "RatingService.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <mutex>
#include <string>

#include "service/Activity.h"

namespace {

bool configUsable(const ScoreConfig& c) {
    if (c.matchWeight < 0 || c.ratingWeight < 0 || c.viewWeight < 0 || c.salesWeight < 0)
        return false;
    const double sum = c.matchWeight + c.ratingWeight + c.viewWeight + c.salesWeight;
    return std::fabs(sum - 1.0) < 1e-6;
}

}  // namespace

Status RatingService::rate(long long buyerId, long long orderId, int score,
                           const std::string& content) {
    std::lock_guard<std::mutex> lock(store.mutexLock);

    auto buyerIt = store.accounts.find(buyerId);
    if (buyerIt == store.accounts.end())
        return Status::fail(Err::Unauthorized, "invalid account id");
    if (!buyerIt->second.hasAbility(Buyer))
        return Status::fail(Err::Forbidden, "No Accessibility!");
    if (score < 1 || score > 5)
        return Status::fail(Err::InvalidArg, "score must be 1..5");

    auto orderIt = store.orders.find(orderId);
    if (orderIt == store.orders.end())
        return Status::fail(Err::NotFound, "invalid order id");
    const Order& order = orderIt->second;
    if (order.buyerId != buyerId)
        return Status::fail(Err::Forbidden, "not your order");
    if (order.status != OrderStatus::Completed)
        return Status::fail(Err::InvalidState, "only completed orders can be rated");
    if (store.ratingByOrder.count(orderId))
        return Status::fail(Err::InvalidState, "order already rated");

    long long id = store.newId();
    Rating r;
    r.id = id;
    r.orderId = orderId;
    r.productId = order.commodityId;
    r.buyerId = buyerId;
    r.score = score;
    r.content = content;
    r.at = clock.now();
    store.ratings[id] = r;
    store.ratingByOrder[orderId] = id;

    activity::audit(store, buyerId, "rate", "order", orderId,
                    "score=" + std::to_string(score), r.at);
    return Status::good();
}

Status RatingService::recordView(long long accountId, long long productId) {
    std::lock_guard<std::mutex> lock(store.mutexLock);

    auto accountIt = store.accounts.find(accountId);
    if (accountIt == store.accounts.end())
        return Status::fail(Err::Unauthorized, "invalid account id");
    if (!accountIt->second.hasAbility(Buyer) && !accountIt->second.hasAbility(Admin))
        return Status::fail(Err::Forbidden, "No Accessibility!");

    auto productIt = store.products.find(productId);
    if (productIt == store.products.end())
        return Status::fail(Err::NotFound, "invalid product id");
    if (productIt->second.status != ProductStatus::Published)
        return Status::fail(Err::InvalidState, "only published products can be viewed");

    const Clock::TimePoint now = clock.now();
    const std::string key = std::to_string(productId) + ":" + std::to_string(accountId);
    auto existing = store.viewKeyIndex.find(key);
    if (existing != store.viewKeyIndex.end()) {
        auto viewIt = store.viewRecords.find(existing->second);
        if (viewIt != store.viewRecords.end() &&
            now - viewIt->second.at <= std::chrono::hours(24)) {
            return Status::good();  // 24 小时内去重
        }
    }

    long long id = store.newId();
    ViewRecord v;
    v.id = id;
    v.productId = productId;
    v.viewerId = accountId;
    v.at = now;
    store.viewRecords[id] = v;
    store.viewKeyIndex[key] = id;
    return Status::good();
}

Result<ScoreConfig> RatingService::getScoreConfig() {
    std::lock_guard<std::mutex> lock(store.mutexLock);
    ScoreConfig config = store.scoreConfig;
    if (!configUsable(config)) config = ScoreConfig{};
    return Result<ScoreConfig>::good(config);
}

Status RatingService::setScoreConfig(long long adminId, const ScoreConfig& config) {
    std::lock_guard<std::mutex> lock(store.mutexLock);

    auto adminIt = store.accounts.find(adminId);
    if (adminIt == store.accounts.end())
        return Status::fail(Err::Unauthorized, "invalid account id");
    if (!adminIt->second.hasAbility(Admin))
        return Status::fail(Err::Forbidden, "No Accessibility!");
    if (!configUsable(config))
        return Status::fail(Err::InvalidArg,
                            "权重须为非负数且四项之和为 1");

    store.scoreConfig = config;
    activity::audit(store, adminId, "set_score_config", "config", 0,
                    "match=" + std::to_string(config.matchWeight) +
                        " rating=" + std::to_string(config.ratingWeight) +
                        " view=" + std::to_string(config.viewWeight) +
                        " sales=" + std::to_string(config.salesWeight),
                    clock.now());
    return Status::good();
}

std::vector<Rating> RatingService::listRatingsForProduct(long long productId) {
    std::lock_guard<std::mutex> lock(store.mutexLock);
    std::vector<Rating> out;
    for (const auto& entry : store.ratings) {
        if (entry.second.productId == productId) out.push_back(entry.second);
    }
    std::sort(out.begin(), out.end(),
              [](const Rating& a, const Rating& b) { return a.id < b.id; });
    return out;
}
