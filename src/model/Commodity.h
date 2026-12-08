#pragma once
#include <string>
#include <utility>
#include "Enums.h"
#include "common/Clock.h"

struct Commodity {
    long long id = 0;
    long long sellerId = 0;
    std::string title, description, category;
    double price = 0;
    int remaining = 0;
    ProductStatus status = ProductStatus::Draft;

    // 最后一次保存时间（草稿自最后一次保存起保留 30 天，REQ-007）
    Clock::TimePoint savedAt{};

    // 乐观锁版本号（REQ-019）：任何写操作成功 +1；写请求携带旧版本则拒绝。
    long long version = 0;

    // 首次审核通过（上架）时间；同分排序按发布时间倒序（REQ-011）
    Clock::TimePoint publishedAt{};

    // 审核驳回理由；仅 Rejected 状态对卖家可见（REQ-025/026）
    std::string rejectReason;

    // 每日提交审核次数（REQ-026：同一商品每天不超过 5 次）
    long long submitDay = -1;
    int submitCount = 0;

    static Commodity create(long long myId, long long mySellerId){
        Commodity c;
        c.id = myId;
        c.sellerId = mySellerId;
        c.status = ProductStatus::Draft;
        // 显式初始化全部可编辑字段，避免未初始化标量被发布（D-005）
        c.title.clear();
        c.description.clear();
        c.category.clear();
        c.price = 0;
        c.remaining = 0;
        c.savedAt = Clock::TimePoint{};
        return c;
    }

    void modify
    (
        std::string myName,
        std::string myDescription,
        std::string myCategory,
        double myPrice,
        int myRemaining
    )
    {
        title = std::move(myName);
        description = std::move(myDescription);
        category = std::move(myCategory);
        price = myPrice;
        remaining = myRemaining;
    }

    bool can_reserve() const {
        return remaining > 0 && (status == ProductStatus::Published);
    }
};
