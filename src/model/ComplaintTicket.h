#pragma once

#include <string>
#include "common/Clock.h"

// 举报/投诉工单（REQ-005）：管理员只有凭工单才能只读查看该商品下
// 买卖双方的会话。
enum class TicketStatus { Pending, Processing, Closed };

struct ComplaintTicket {
    long long id = 0;
    long long productId = 0;
    long long buyerId = 0;
    long long sellerId = 0;
    long long reporterId = 0;
    std::string reason;
    TicketStatus status = TicketStatus::Pending;
    Clock::TimePoint createdAt{};
};
