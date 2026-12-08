// RatingService：评价、浏览量、排序权重（REQ-011）
#pragma once

#include <vector>

#include "common/Clock.h"
#include "common/Result.h"
#include "model/Rating.h"
#include "model/ScoreConfig.h"
#include "store/Store.h"

struct RatingService {
    explicit RatingService(Store& store, Clock& clock) : store(store), clock(clock) {}

    // 买家评价已完成订单：一单一评，1~5 星
    Status rate(long long buyerId, long long orderId, int score,
                const std::string& content = "");

    // 记录商品详情浏览：同一 (productId, viewerId) 24 小时内去重
    Status recordView(long long accountId, long long productId);

    // 读取/修改综合排序权重（管理端可改，REQ-011）
    Result<ScoreConfig> getScoreConfig();
    Status setScoreConfig(long long adminId, const ScoreConfig& config);

    std::vector<Rating> listRatingsForProduct(long long productId);

private:
    Store& store;
    Clock& clock;
};
