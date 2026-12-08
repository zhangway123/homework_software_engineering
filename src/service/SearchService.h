// SearchService（REQ-011 商品查询与排序 / REQ-013 售罄商品可搜索）
#pragma once

#include <string>
#include <vector>

#include "common/Clock.h"
#include "common/Result.h"
#include "store/Store.h"

// 查询条件（DTO，不持久化）
struct SearchQuery {
    std::string keyword;                  // 可空；对 title / description 做忽略大小写的包含匹配
    std::string category;                 // 可空；精确匹配
    bool hasPriceRange = false;
    double minPrice = 0;                  // 闭区间下界
    double maxPrice = 0;                  // 闭区间上界；要求 min <= max
    bool hasStatus = false;               // 是否按状态过滤
    ProductStatus status = ProductStatus::Published;
    bool soldOutOnly = false;             // status=soldout 的虚拟筛选
};

// 一条搜索结果（DTO，只返回副本）
struct SearchItem {
    long long productId = 0;
    std::string title;
    std::string category;
    double price = 0;
    int remaining = 0;
    ProductStatus status = ProductStatus::Published;
    bool soldOut = false;                 // Published 且 remaining == 0
    int sales30d = 0;                     // 近 30 天已完成订单件数
    int views30d = 0;                     // 近 30 天去重 UV
    double ratingAvg = 0;                 // 近 30 天评价均值（1~5）
    int ratingCount = 0;

    double matchScore = 0;                // 0~100
    double ratingScore = 0;               // 0~100，(avg-1)/4*100
    double viewScore = 0;                 // 0~100，按候选集最大值归一化
    double salesScore = 0;                // 0~100，按候选集最大值归一化
    double totalScore = 0;                // 四项按 ScoreConfig 加权
};

struct SearchService {
    explicit SearchService(Store& store, Clock& clock) : store(store), clock(clock) {}

    // 匹配度：关键词命中标题 100、只命中描述 60、未命中不返回；关键词为空记 100。
    // 评价：近 30 天该商品评价均值；无评价取同分类均值；再线性映射到 0~100。
    // 浏览量/销量：按候选集最大值归一化到 0~100。
    // 权重来自 Store::scoreConfig（默认 0.5/0.2/0.1/0.2），损坏时回退默认。
    // 只返回匹配状态过滤的商品；默认仅 Published（含售罄）。
    // 排序：总分降序；同分按发布时间倒序；再按 id 升序。
    Result<std::vector<SearchItem>> search(const SearchQuery& query);

private:
    Store& store;
    Clock& clock;
};
