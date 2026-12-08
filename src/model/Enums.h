#pragma once

enum Role : unsigned { Buyer = 1, Seller = 2, Admin = 4 };

// 注意：保持既有数值不变（JSON/前端按数值映射）；新增状态追加在末尾。
enum class ProductStatus { Draft, PendingReview, Published, OffShelf, Hidden, Rejected };

enum class ReservationStatus {Pending, Confirmed, Completed, Cancelled};

enum class ReviewStatus      { Pending, Approved, Rejected };

// 审核类型：新发布 / 已发布商品修改（REQ-008、REQ-009）
enum class ReviewType        { Create, Modify };

enum class OrderStatus       { PendingPayment, Paid, Shipped, Completed, Closed , Returned};

enum class EscrowStatus      { Held, Released, Refunded };

// Arrived 追加在末尾，表示管理员已确认退货快递送达（REQ-016），
// 不改变既有 0~7 的数值，避免前端/测试映射失效。
enum class ReturnStatus      { Pending, Approved, Shipped, Delivered, Received, Refunded, Rejected, Closed, Arrived };

// TODO(REQ-006 消息)：在下面新增消息类型枚举，Message::kind 用它：
enum class MessageKind       { Text, Image };
// Text 的 content 存正文；Image 的 content 只存图片地址/相对路径，不存二进制。
// 只需要这两个值，不要复用 OrderStatus 之类的交易枚举。
