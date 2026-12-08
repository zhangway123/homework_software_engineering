#pragma once

#include <string>
#include "common/Clock.h"

// 敏感操作审计（REQ-017）：登录、审核、下架/隐藏、托管/打款、退款、
// 角色变更、查看私信、订单状态流转等必须留痕。
struct AuditLog {
    long long id = 0;
    long long actorId = 0;        // 0 表示系统（自动超时任务）
    std::string action;           // login / review / remove / hide / pay / ship ...
    std::string targetType;       // account / product / order / return / conversation
    long long targetId = 0;
    std::string detail;           // 结果、理由等
    Clock::TimePoint at{};
};
