//Product Service
#pragma once

#include <string>
#include <vector>
#include "common/Result.h"
#include "common/Clock.h"
#include "store/Store.h"

struct ProductService {

    explicit ProductService(Store& store, Clock& clock):store(store), clock(clock){}

    // 卖家创建商品草稿（REQ-004 / REQ-007）；草稿箱最多 10 篇
    Result<long long> addProduct(long long accountId);

    // 卖家编辑自己的草稿/被驳回/已下架商品（REQ-007 / REQ-025）
    // expectedVersion >= 0 时做乐观锁校验（REQ-019）
    Status saveDraft(
        long long sellerId,
        long long productId,
        const std::string& title,
        const std::string& description,
        const std::string& category,
        double price,
        int remaining,
        long long expectedVersion = -1
    );

    // 草稿/驳回/下架商品提交审核，返回审核申请 id（REQ-008）
    Result<long long> submitForReview(long long sellerId, long long productId,
                                      long long expectedVersion = -1);

    // 已发布商品修改：生成 Modify 审核、审核期不可见、终止已有预约（REQ-009）
    Result<long long> submitModification(
        long long sellerId,
        long long productId,
        const std::string& title,
        const std::string& description,
        const std::string& category,
        double price,
        int remaining,
        long long expectedVersion = -1
    );

    // 管理员审核（REQ-008 / REQ-009 / REQ-026）
    Status review(
        long long adminId,
        long long reviewApplicationId,
        bool approval,
        const std::string& reason
    );

    // 下架商品（卖家只能下架自己的商品，管理员可下架任意商品，REQ-010）
    Status removeFromShelf(long long operatorId, long long productId);

    // 管理员判定违规并隐藏（REQ-010 / REQ-025）
    Status hideForViolation(long long adminId, long long productId);

    // 仅管理员可把违规隐藏商品恢复为草稿（REQ-025）
    Status restoreHidden(long long adminId, long long productId);

    // 卖家把已下架商品恢复为草稿（REQ-025）
    Status restoreToDraft(long long sellerId, long long productId);

    // 清理超过 30 天未保存的草稿，并在到期前 3 天提醒（REQ-007）
    int sweepTimeouts();

    // 只读查询（按账号可见性过滤，REQ-025 / REQ-017）
    std::vector<ReviewApplication> listReviewsFor(long long accountId);
    std::vector<Commodity> listProductsFor(long long accountId);

    // 内部/管理员全量视图（WebUI 不应直接暴露给普通用户）
    std::vector<ReviewApplication> listReviews();
    std::vector<Commodity> listProducts();

private:
    Store& store;
    Clock& clock;
};
