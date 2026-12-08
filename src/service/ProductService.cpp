//Product Service
#include "ProductService.h"

#include <algorithm>
#include <chrono>
#include <mutex>
#include <string>

#include "service/Activity.h"

namespace {
// 草稿自最后一次保存起保留 30 天（REQ-007）
constexpr std::chrono::seconds kDraftRetention{30 * 24 * 60 * 60};
constexpr int kMaxSubmitsPerDay = 5;

// 只把可编辑字段拷进商品，id / sellerId / status / version 由服务自己维护
void applyEditableFields(Commodity& target, const Commodity& source) {
    target.title       = source.title;
    target.description = source.description;
    target.category    = source.category;
    target.price       = source.price;
    target.remaining   = source.remaining;
}

Status checkVersion(const Commodity& product, long long expectedVersion) {
    if (expectedVersion >= 0 && product.version != expectedVersion)
        return Status::fail(Err::VersionConflict, "页面已过期，请刷新后重试");
    return Status::good();
}

// 上架前完整性校验：服务端独立校验，不依赖前端（REQ-017）
Status validateListing(const Commodity& product) {
    if (product.title.empty())
        return Status::fail(Err::InvalidArg, "商品标题不能为空");
    if (product.price <= 0)
        return Status::fail(Err::InvalidArg, "商品价格必须大于 0");
    if (product.remaining < 0)
        return Status::fail(Err::InvalidArg, "商品余量不能为负");
    return Status::good();
}

// 以 UTC 天序号表示“哪一天”，用于每日提交次数限制（REQ-026）
long long dayNumber(Clock::TimePoint tp) {
    return std::chrono::duration_cast<std::chrono::hours>(tp.time_since_epoch()).count() / 24;
}

bool isDraftLike(ProductStatus s) {
    return s == ProductStatus::Draft || s == ProductStatus::Rejected;
}

// 终止商品下所有进行中的预约，归还库存并通知买家（REQ-009 / REQ-010）
void cancelActiveReservations(Store& store, Commodity& product, long long actorId,
                              const std::string& reason, Clock::TimePoint now) {
    for (auto& entry : store.reservations) {
        Reservation& r = entry.second;
        if (r.commodityId != product.id) continue;
        if (r.status != ReservationStatus::Pending &&
            r.status != ReservationStatus::Confirmed) continue;

        r.status = ReservationStatus::Cancelled;
        ++r.version;
        product.remaining += r.amount;

        activity::notify(store, r.purchaserId, NotificationType::ReservationCancelled,
                         r.id,
                         "商品 #" + std::to_string(product.id) + " 的预约已取消：" +
                             reason + "，请重新预约",
                         now);
        activity::audit(store, actorId, "cancel_reservation", "reservation", r.id,
                        reason, now);
    }
}
}  // namespace

Result<long long> ProductService::addProduct(long long accountId) {
    std::lock_guard<std::mutex> lock(store.mutexLock);

    auto accountIt = store.accounts.find(accountId);
    if (accountIt == store.accounts.end())
        return Result<long long>::fail(Err::Unauthorized, "invalid account id");

    if (!accountIt->second.hasAbility(Seller))
        return Result<long long>::fail(Err::Forbidden, "No Accessibility!");

    long long id = store.newId();
    store.products[id] = Commodity::create(id, accountId);
    store.products[id].savedAt = clock.now();   // 草稿 30 天保留期的起点（REQ-007）
    store.products[id].version = 0;

    activity::audit(store, accountId, "create_product", "product", id, "draft", clock.now());
    return Result<long long>::good(id);
}

Status ProductService::saveDraft(
    long long sellerId,
    long long productId,
    const std::string& title,
    const std::string& description,
    const std::string& category,
    double price,
    int remaining,
    long long expectedVersion
) {
    std::lock_guard<std::mutex> lock(store.mutexLock);

    auto accountIt = store.accounts.find(sellerId);
    if (accountIt == store.accounts.end())
        return Status::fail(Err::Unauthorized, "invalid account id");
    if (!accountIt->second.hasAbility(Seller))
        return Status::fail(Err::Forbidden, "No Accessibility!");

    auto productIt = store.products.find(productId);
    if (productIt == store.products.end())
        return Status::fail(Err::NotFound, "invalid product id");
    Commodity& product = productIt->second;
    if (product.sellerId != sellerId)
        return Status::fail(Err::Forbidden, "not your product");
    // 草稿、被驳回、已下架商品可编辑；已发布商品须走修改审核（REQ-009）
    if (product.status != ProductStatus::Draft &&
        product.status != ProductStatus::Rejected &&
        product.status != ProductStatus::OffShelf)
        return Status::fail(Err::InvalidState, "only draft/rejected/offshelf can be edited");
    if (price < 0 || remaining < 0)
        return Status::fail(Err::InvalidArg, "price and remaining must be non-negative");
    if (Status s = checkVersion(product, expectedVersion); !s.ok()) return s;

    product.modify(title, description, category, price, remaining);
    // 每次保存都重新计时（REQ-007：自最后一次保存起保留 30 天）
    product.savedAt = clock.now();
    ++product.version;
    activity::audit(store, sellerId, "save_draft", "product", productId, "ok", clock.now());
    return Status::good();
}

Result<long long> ProductService::submitForReview(long long sellerId, long long productId,
                                                  long long expectedVersion) {
    std::lock_guard<std::mutex> lock(store.mutexLock);

    auto accountIt = store.accounts.find(sellerId);
    if (accountIt == store.accounts.end())
        return Result<long long>::fail(Err::Unauthorized, "invalid account id");
    if (!accountIt->second.hasAbility(Seller))
        return Result<long long>::fail(Err::Forbidden, "No Accessibility!");

    auto productIt = store.products.find(productId);
    if (productIt == store.products.end())
        return Result<long long>::fail(Err::NotFound, "invalid product id");
    Commodity& product = productIt->second;
    if (product.sellerId != sellerId)
        return Result<long long>::fail(Err::Forbidden, "not your product");
    // 草稿/驳回可首次或再次提交；已下架商品可编辑后重新提交（REQ-025）
    if (product.status != ProductStatus::Draft &&
        product.status != ProductStatus::Rejected &&
        product.status != ProductStatus::OffShelf)
        return Result<long long>::fail(Err::InvalidState,
                                       "only draft/rejected/offshelf can be submitted");
    if (Status s = checkVersion(product, expectedVersion); !s.ok())
        return Result<long long>::fail(s.code, s.msg);
    if (Status s = validateListing(product); !s.ok())
        return Result<long long>::fail(s.code, s.msg);

    const Clock::TimePoint now = clock.now();
    const long long today = dayNumber(now);
    if (product.submitDay == today && product.submitCount >= kMaxSubmitsPerDay) {
        return Result<long long>::fail(Err::LimitExceeded,
                                       "同一商品每天最多提交 5 次，请次日再试");
    }
    if (product.submitDay == today) ++product.submitCount;
    else { product.submitDay = today; product.submitCount = 1; }

    long long reviewId = store.newId();
    ReviewApplication ra;
    ra.id = reviewId;
    ra.productId = productId;
    ra.sellerId = sellerId;
    ra.reviewerId = 0;
    ra.status = ReviewStatus::Pending;
    ra.type = ReviewType::Create;
    ra.snapshot = product;      // 待审内容
    ra.pastSnapshot = product;  // 新发布没有旧版本，占位
    ra.createdAt = now;

    store.reviewApps[reviewId] = ra;
    product.status = ProductStatus::PendingReview;  // 审核期间不可见（REQ-009）
    product.rejectReason.clear();
    ++product.version;
    activity::audit(store, sellerId, "submit_review", "product", productId,
                    "review=" + std::to_string(reviewId), now);

    return Result<long long>::good(reviewId);
}

Result<long long> ProductService::submitModification(
    long long sellerId, long long productId,
    const std::string& title, const std::string& description,
    const std::string& category, double price, int remaining,
    long long expectedVersion
) {
    std::lock_guard<std::mutex> lock(store.mutexLock);

    auto accountIt = store.accounts.find(sellerId);
    if (accountIt == store.accounts.end())
        return Result<long long>::fail(Err::Unauthorized, "invalid account id");
    if (!accountIt->second.hasAbility(Seller))
        return Result<long long>::fail(Err::Forbidden, "No Accessibility!");

    auto productIt = store.products.find(productId);
    if (productIt == store.products.end())
        return Result<long long>::fail(Err::NotFound, "invalid product id");
    Commodity& product = productIt->second;
    if (product.sellerId != sellerId)
        return Result<long long>::fail(Err::Forbidden, "not your product");
    if (product.status != ProductStatus::Published)
        return Result<long long>::fail(Err::InvalidState,
                                       "only published products can be modified");
    if (Status s = checkVersion(product, expectedVersion); !s.ok())
        return Result<long long>::fail(s.code, s.msg);

    Commodity candidate = product;
    candidate.modify(title, description, category, price, remaining);
    if (Status s = validateListing(candidate); !s.ok())
        return Result<long long>::fail(s.code, s.msg);

    const Clock::TimePoint now = clock.now();
    const long long today = dayNumber(now);
    if (product.submitDay == today && product.submitCount >= kMaxSubmitsPerDay) {
        return Result<long long>::fail(Err::LimitExceeded,
                                       "同一商品每天最多提交 5 次，请次日再试");
    }
    if (product.submitDay == today) ++product.submitCount;
    else { product.submitDay = today; product.submitCount = 1; }

    long long reviewId = store.newId();
    ReviewApplication ra;
    ra.id = reviewId;
    ra.productId = productId;
    ra.sellerId = sellerId;
    ra.reviewerId = 0;
    ra.status = ReviewStatus::Pending;
    ra.type = ReviewType::Modify;
    ra.pastSnapshot = product;   // 审核期间保留旧版本
    ra.snapshot = candidate;     // 审核通过后生效的新内容
    ra.createdAt = now;
    store.reviewApps[reviewId] = ra;

    // 审核期间商品不可见，已有预约终止并释放库存（REQ-009）
    cancelActiveReservations(store, product, sellerId, "商品修改审核中", now);
    product.status = ProductStatus::PendingReview;
    product.rejectReason.clear();
    ++product.version;

    activity::audit(store, sellerId, "submit_modification", "product", productId,
                    "review=" + std::to_string(reviewId), now);
    return Result<long long>::good(reviewId);
}

Status ProductService::review(
    long long adminId,
    long long reviewApplicationId,
    bool approval,
    const std::string& reason
) {
    std::lock_guard<std::mutex> lock(store.mutexLock);

    auto adminIt = store.accounts.find(adminId);
    if (adminIt == store.accounts.end())
        return Status::fail(Err::Unauthorized, "invalid account id");
    if (!adminIt->second.hasAbility(Admin))
        return Status::fail(Err::Forbidden, "No Accessibility!");

    auto raIt = store.reviewApps.find(reviewApplicationId);
    if (raIt == store.reviewApps.end())
        return Status::fail(Err::NotFound, "invalid review application id");

    ReviewApplication& ra = raIt->second;
    auto productIt = store.products.find(ra.productId);
    if (productIt == store.products.end())
        return Status::fail(Err::NotFound, "product not found for this review");

    if (ra.status != ReviewStatus::Pending)
        return Status::fail(Err::InvalidState, "review already processed");
    if (!approval && reason.empty())
        return Status::fail(Err::InvalidArg, "驳回时必须填写理由");

    Commodity& product = productIt->second;
    const Clock::TimePoint now = clock.now();

    ra.reviewerId = adminId;
    ra.reviewedAt = now;

    if (approval) {
        ra.status = ReviewStatus::Approved;
        ra.rejectReason.clear();
        applyEditableFields(product, ra.snapshot);   // 生效待审内容
        product.status = ProductStatus::Published;
        if (product.publishedAt == Clock::TimePoint{}) product.publishedAt = now;
        product.rejectReason.clear();
        ++product.version;

        activity::notify(store, ra.sellerId, NotificationType::ProductApproved,
                         product.id,
                         "商品 #" + std::to_string(product.id) + " 审核通过并已发布", now);
        activity::notifyAdmins(store, NotificationType::ProductApproved, product.id,
                               "商品 #" + std::to_string(product.id) + " 已审核通过并发布", now);
        activity::audit(store, adminId, "review_approve", "product", product.id,
                        "review=" + std::to_string(ra.id), now);
    }
    else {
        ra.status = ReviewStatus::Rejected;
        ra.rejectReason = reason;

        if (ra.type == ReviewType::Modify) {
            // 已发布商品修改被驳回：保持修改前版本并恢复可见（REQ-009）
            applyEditableFields(product, ra.pastSnapshot);
            product.status = ProductStatus::Published;
            ++product.version;
            activity::notify(store, ra.sellerId, NotificationType::ProductRejected,
                             product.id,
                             "商品 #" + std::to_string(product.id) +
                                 " 的修改被驳回：" + reason + "；线上仍为旧版本",
                             now);
        }
        else {
            // 新发布被驳回：退回“审核驳回”状态，卖家可见理由（REQ-025/026）
            product.status = ProductStatus::Rejected;
            product.rejectReason = reason;
            ++product.version;
            activity::notify(store, ra.sellerId, NotificationType::ProductRejected,
                             product.id,
                             "商品 #" + std::to_string(product.id) +
                                 " 审核被驳回：" + reason + "；修改后可再次提交",
                             now);
        }
        activity::audit(store, adminId, "review_reject", "product", product.id,
                        "review=" + std::to_string(ra.id) + " reason=" + reason, now);
    }

    return Status::good();
}

Status ProductService::removeFromShelf(long long operatorId, long long productId){
    std::lock_guard<std::mutex> lock(store.mutexLock);

    auto accountIt = store.accounts.find(operatorId);
    if (accountIt == store.accounts.end())
        return Status::fail(Err::Unauthorized, "invalid account id");

    auto productIt = store.products.find(productId);
    if (productIt == store.products.end())
        return Status::fail(Err::NotFound, "invalid product id");

    Account& account = accountIt->second;
    Commodity& product = productIt->second;

    // 先鉴权：商品属主卖家或管理员均可下架（REQ-010）
    const bool isOwnerSeller = account.hasAbility(Seller) && product.sellerId == operatorId;
    const bool isAdmin = account.hasAbility(Admin);
    if (!isOwnerSeller && !isAdmin)
        return Status::fail(Err::Forbidden, "No Accessibility!");

    // 鉴权通过后再校验状态，避免向非属主泄露商品状态
    if (product.status != ProductStatus::Published)
        return Status::fail(Err::InvalidState, "only Published products can be removed");

    const Clock::TimePoint now = clock.now();
    // 商品被预约时终止进行中的预约并归还占用余量（REQ-010）
    cancelActiveReservations(store, product, operatorId, "商品已下架", now);

    product.status = ProductStatus::OffShelf;
    ++product.version;

    if (isAdmin && !isOwnerSeller) {
        activity::notify(store, product.sellerId, NotificationType::ProductHidden,
                         product.id,
                         "商品 #" + std::to_string(product.id) + " 已被管理员下架", now);
    }
    activity::audit(store, operatorId, "remove_from_shelf", "product", product.id,
                    isAdmin ? "admin" : "seller", now);
    return Status::good();
}

Status ProductService::hideForViolation(long long adminId, long long productId) {
    std::lock_guard<std::mutex> lock(store.mutexLock);

    auto adminIt = store.accounts.find(adminId);
    if (adminIt == store.accounts.end())
        return Status::fail(Err::Unauthorized, "invalid account id");
    if (!adminIt->second.hasAbility(Admin))
        return Status::fail(Err::Forbidden, "No Accessibility!");

    auto productIt = store.products.find(productId);
    if (productIt == store.products.end())
        return Status::fail(Err::NotFound, "invalid product id");

    Commodity& product = productIt->second;
    if (product.status != ProductStatus::Published &&
        product.status != ProductStatus::OffShelf)
        return Status::fail(Err::InvalidState, "only published/offshelf can be hidden");

    const Clock::TimePoint now = clock.now();
    if (product.status == ProductStatus::Published)
        cancelActiveReservations(store, product, adminId, "商品被判违规隐藏", now);

    product.status = ProductStatus::Hidden;
    ++product.version;
    activity::notify(store, product.sellerId, NotificationType::ProductHidden,
                     product.id,
                     "商品 #" + std::to_string(product.id) + " 被判违规并隐藏", now);
    activity::audit(store, adminId, "hide_violation", "product", product.id, "ok", now);
    return Status::good();
}

Status ProductService::restoreHidden(long long adminId, long long productId) {
    std::lock_guard<std::mutex> lock(store.mutexLock);

    auto adminIt = store.accounts.find(adminId);
    if (adminIt == store.accounts.end())
        return Status::fail(Err::Unauthorized, "invalid account id");
    if (!adminIt->second.hasAbility(Admin))
        return Status::fail(Err::Forbidden, "No Accessibility!");

    auto productIt = store.products.find(productId);
    if (productIt == store.products.end())
        return Status::fail(Err::NotFound, "invalid product id");
    Commodity& product = productIt->second;
    if (product.status != ProductStatus::Hidden)
        return Status::fail(Err::InvalidState, "only hidden products can be restored by admin");

    product.status = ProductStatus::Draft;
    ++product.version;
    activity::notify(store, product.sellerId, NotificationType::ProductRestored, product.id,
                     "商品 #" + std::to_string(product.id) + " 已被管理员恢复为草稿",
                     clock.now());
    activity::audit(store, adminId, "restore_hidden", "product", product.id, "ok", clock.now());
    return Status::good();
}

Status ProductService::restoreToDraft(long long sellerId, long long productId) {
    std::lock_guard<std::mutex> lock(store.mutexLock);

    auto productIt = store.products.find(productId);
    if (productIt == store.products.end())
        return Status::fail(Err::NotFound, "invalid product id");
    Commodity& product = productIt->second;
    if (product.sellerId != sellerId)
        return Status::fail(Err::Forbidden, "not your product");
    // 违规隐藏只有管理员能恢复（REQ-025）
    if (product.status == ProductStatus::Hidden)
        return Status::fail(Err::Forbidden, "only admin can restore a hidden product");
    if (product.status != ProductStatus::OffShelf)
        return Status::fail(Err::InvalidState, "only offshelf products can be restored");

    product.status = ProductStatus::Draft;
    ++product.version;
    activity::audit(store, sellerId, "restore_offshelf", "product", product.id, "ok", clock.now());
    return Status::good();
}

int ProductService::sweepTimeouts() {
    std::lock_guard<std::mutex> lock(store.mutexLock);

    const Clock::TimePoint now = clock.now();
    int removed = 0;

    for (auto it = store.products.begin(); it != store.products.end();) {
        Commodity& product = it->second;
        // 只清理草稿/驳回（驳回等同草稿）；其他状态走各自状态机
        if (!isDraftLike(product.status)) {
            ++it;
            continue;
        }
        const auto age = now - product.savedAt;
        if (age > kDraftRetention) {
            it = store.products.erase(it);
            ++removed;
            continue;
        }
        ++it;
    }

    return removed;
}

std::vector<ReviewApplication> ProductService::listReviewsFor(long long accountId) {
    std::lock_guard<std::mutex> lock(store.mutexLock);
    std::vector<ReviewApplication> out;

    auto accountIt = store.accounts.find(accountId);
    if (accountIt == store.accounts.end()) return out;

    const bool isAdmin = accountIt->second.hasAbility(Admin);
    const bool isSeller = accountIt->second.hasAbility(Seller);
    for (const auto& entry : store.reviewApps) {
        const ReviewApplication& ra = entry.second;
        if (isAdmin || (isSeller && ra.sellerId == accountId))
            out.push_back(ra);
    }
    std::sort(out.begin(), out.end(),
              [](const ReviewApplication& a, const ReviewApplication& b) { return a.id < b.id; });
    return out;
}

std::vector<Commodity> ProductService::listProductsFor(long long accountId) {
    std::lock_guard<std::mutex> lock(store.mutexLock);
    std::vector<Commodity> out;

    auto accountIt = store.accounts.find(accountId);
    if (accountIt == store.accounts.end()) return out;

    const bool isAdmin = accountIt->second.hasAbility(Admin);
    const bool isSeller = accountIt->second.hasAbility(Seller);

    for (const auto& entry : store.products) {
        const Commodity& c = entry.second;
        if (isAdmin || c.status == ProductStatus::Published ||
            (isSeller && c.sellerId == accountId)) {
            out.push_back(c);
        }
    }
    std::sort(out.begin(), out.end(),
              [](const Commodity& a, const Commodity& b) { return a.id < b.id; });
    return out;
}

std::vector<ReviewApplication> ProductService::listReviews() {
    std::lock_guard<std::mutex> lock(store.mutexLock);
    std::vector<ReviewApplication> out;
    out.reserve(store.reviewApps.size());
    for (const auto& entry : store.reviewApps) out.push_back(entry.second);
    std::sort(out.begin(), out.end(),
              [](const ReviewApplication& a, const ReviewApplication& b) { return a.id < b.id; });
    return out;
}

std::vector<Commodity> ProductService::listProducts() {
    std::lock_guard<std::mutex> lock(store.mutexLock);
    std::vector<Commodity> out;
    out.reserve(store.products.size());
    for (const auto& entry : store.products) out.push_back(entry.second);
    std::sort(out.begin(), out.end(),
              [](const Commodity& a, const Commodity& b) { return a.id < b.id; });
    return out;
}
