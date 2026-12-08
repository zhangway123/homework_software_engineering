// ModerationService：举报/投诉工单与管理员只读查看私信（REQ-005）
#pragma once

#include <string>
#include <vector>

#include "common/Clock.h"
#include "common/Result.h"
#include "model/ComplaintTicket.h"
#include "model/Message.h"
#include "store/Store.h"

struct ModerationService {
    explicit ModerationService(Store& store, Clock& clock) : store(store), clock(clock) {}

    // 买家对某商品发起举报/投诉工单
    Result<long long> createTicket(long long reporterId, long long productId,
                                   const std::string& reason);

    // 管理员看全部；买卖双方只看自己相关工单
    std::vector<ComplaintTicket> listTicketsFor(long long accountId);

    // 管理员凭工单只读查看该商品下买卖双方会话；先写审计日志再返回内容
    Result<std::vector<Message>> viewConversationWithTicket(long long adminId,
                                                            long long ticketId);

    Status closeTicket(long long adminId, long long ticketId);

private:
    Store& store;
    Clock& clock;
};
