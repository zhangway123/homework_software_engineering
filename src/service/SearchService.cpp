// SearchService：REQ-011 商品查询与排序
#include "SearchService.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

constexpr std::chrono::hours kWindow{24 * 30};

std::string trim(const std::string& s) {
    size_t begin = 0;
    size_t end = s.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(s[begin]))) ++begin;
    while (end > begin && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
    return s.substr(begin, end - begin);
}

std::string toLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

bool contains(const std::string& haystack, const std::string& needle) {
    return haystack.find(needle) != std::string::npos;
}

bool weightsUsable(const ScoreConfig& c) {
    if (c.matchWeight < 0 || c.ratingWeight < 0 || c.viewWeight < 0 || c.salesWeight < 0)
        return false;
    return std::fabs(c.matchWeight + c.ratingWeight + c.viewWeight + c.salesWeight - 1.0) < 1e-6;
}

double clampScore(double v) {
    if (v < 0) return 0;
    if (v > 100) return 100;
    return v;
}

}  // namespace

Result<std::vector<SearchItem>> SearchService::search(const SearchQuery& query) {
    std::lock_guard<std::mutex> lock(store.mutexLock);

    if (query.hasPriceRange && (query.minPrice < 0 || query.maxPrice < query.minPrice)) {
        return Result<std::vector<SearchItem>>::fail(Err::InvalidArg, "invalid price range");
    }

    const auto now = clock.now();
    const std::string keyword = toLower(trim(query.keyword));
    const std::string category = trim(query.category);

    ScoreConfig weights = store.scoreConfig;
    if (!weightsUsable(weights)) weights = ScoreConfig{};

    // 一次遍历预聚合，避免对每个商品重复扫描订单/评价/浏览（D-024）
    std::unordered_map<long long, double> ratingSumByProduct;
    std::unordered_map<long long, int> ratingCountByProduct;
    std::unordered_map<std::string, double> ratingSumByCategory;
    std::unordered_map<std::string, int> ratingCountByCategory;
    std::unordered_map<long long, std::unordered_set<long long>> viewersByProduct;
    std::unordered_map<long long, int> salesByProduct;

    for (const auto& entry : store.ratings) {
        const Rating& r = entry.second;
        const auto age = now - r.at;
        if (age < std::chrono::seconds::zero() || age > kWindow) continue;
        ratingSumByProduct[r.productId] += r.score;
        ++ratingCountByProduct[r.productId];
        auto productIt = store.products.find(r.productId);
        if (productIt != store.products.end()) {
            ratingSumByCategory[productIt->second.category] += r.score;
            ++ratingCountByCategory[productIt->second.category];
        }
    }

    for (const auto& entry : store.viewRecords) {
        const ViewRecord& v = entry.second;
        const auto age = now - v.at;
        if (age < std::chrono::seconds::zero() || age > kWindow) continue;
        viewersByProduct[v.productId].insert(v.viewerId);
    }

    for (const auto& entry : store.orders) {
        const Order& order = entry.second;
        if (order.status != OrderStatus::Completed) continue;
        const auto age = now - order.receivedAt;
        if (age < std::chrono::seconds::zero() || age > kWindow) continue;
        salesByProduct[order.commodityId] += order.amount > 0 ? order.amount : 1;
    }

    std::vector<SearchItem> items;
    for (const auto& entry : store.products) {
        const Commodity& product = entry.second;

        if (query.hasStatus) {
            if (product.status != query.status) continue;
        } else if (product.status != ProductStatus::Published) {
            continue;
        }
        if (query.soldOutOnly &&
            (product.status != ProductStatus::Published || product.remaining != 0)) {
            continue;
        }
        if (!category.empty() && product.category != category) continue;
        if (query.hasPriceRange &&
            (product.price < query.minPrice || product.price > query.maxPrice)) {
            continue;
        }

        double matchScore = 100.0;
        if (!keyword.empty()) {
            if (contains(toLower(product.title), keyword)) {
                matchScore = 100.0;
            } else if (contains(toLower(product.description), keyword)) {
                matchScore = 60.0;
            } else {
                continue;
            }
        }

        const int ratingCount = ratingCountByProduct[product.id];
        double ratingAvg = 0;
        if (ratingCount > 0) {
            ratingAvg = ratingSumByProduct[product.id] / ratingCount;
        } else {
            // 无评价的商品取所在分类均值（REQ-011）
            const int categoryCount = ratingCountByCategory[product.category];
            if (categoryCount > 0)
                ratingAvg = ratingSumByCategory[product.category] / categoryCount;
        }
        double ratingScore = 0;
        if (ratingAvg > 0)
            ratingScore = clampScore((ratingAvg - 1.0) / 4.0 * 100.0);

        SearchItem item;
        item.productId = product.id;
        item.title = product.title;
        item.category = product.category;
        item.price = product.price;
        item.remaining = product.remaining;
        item.status = product.status;
        item.soldOut = product.status == ProductStatus::Published && product.remaining == 0;
        item.sales30d = salesByProduct[product.id];
        item.views30d = static_cast<int>(viewersByProduct[product.id].size());
        item.ratingAvg = ratingAvg;
        item.ratingCount = ratingCount;
        item.matchScore = matchScore;
        item.ratingScore = ratingScore;
        items.push_back(std::move(item));
    }

    int maxViews = 0;
    int maxSales = 0;
    for (const SearchItem& item : items) {
        maxViews = std::max(maxViews, item.views30d);
        maxSales = std::max(maxSales, item.sales30d);
    }

    for (SearchItem& item : items) {
        item.viewScore = maxViews > 0 ? 100.0 * item.views30d / maxViews : 0.0;
        item.salesScore = maxSales > 0 ? 100.0 * item.sales30d / maxSales : 0.0;
        item.totalScore = weights.matchWeight * item.matchScore +
                          weights.ratingWeight * item.ratingScore +
                          weights.viewWeight * item.viewScore +
                          weights.salesWeight * item.salesScore;
    }

    std::sort(items.begin(), items.end(), [&](const SearchItem& a, const SearchItem& b) {
        if (a.totalScore != b.totalScore) return a.totalScore > b.totalScore;
        // 同分按发布时间倒序（REQ-011）
        const auto pa = store.products.find(a.productId);
        const auto pb = store.products.find(b.productId);
        const Clock::TimePoint ta = pa == store.products.end()
            ? Clock::TimePoint{} : pa->second.publishedAt;
        const Clock::TimePoint tb = pb == store.products.end()
            ? Clock::TimePoint{} : pb->second.publishedAt;
        if (ta != tb) return ta > tb;
        return a.productId < b.productId;
    });

    return Result<std::vector<SearchItem>>::good(std::move(items));
}
