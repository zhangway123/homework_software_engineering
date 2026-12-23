#pragma once
#include "model/Enums.h"
#include "model/Commodity.h"
#include "model/EscrowRecord.h"
#include <mutex>
#include "model/Account.h"
#include "model/ReviewApplication.h"
#include "model/Reservation.h"
#include "model/Order.h"
#include "model/ReturnRequest.h"
#include "model/Conversation.h"
#include "model/Message.h"
#include "model/Notification.h"
#include "model/AuditLog.h"
#include "model/ComplaintTicket.h"
#include "model/Rating.h"
#include "model/ViewRecord.h"
#include "model/ScoreConfig.h"

#include <string>
#include <unordered_map>
#include <vector>

struct ReadyState {
    bool storageReady = true;
    bool initialized = false;
};

struct Store{
    std::mutex mutexLock;
    long long nextId = 1;
    long long newId() {return nextId ++;};

    ReadyState readyState;

    std::unordered_map<std::string, long long> usernameIndex;  // 唯一性用

    std::unordered_map<long long, Account> accounts;
    std::unordered_map<long long, Commodity> products;
    std::unordered_map<long long, ReviewApplication> reviewApps;
    std::unordered_map<long long, Reservation> reservations;
    std::unordered_map<long long, Order> orders;
    std::unordered_map<long long, EscrowRecord> escrows;
    std::unordered_map<long long, ReturnRequest> returnRequests;

    // 会话与消息表（REQ-006）
    std::unordered_map<long long, Conversation> conversations;
    std::unordered_map<long long, Message> messages;
    std::unordered_map<std::string, long long> conversationIndex;
    std::unordered_map<long long, std::vector<long long>> messageIdsByConversation;

    // 通知 / 审计 / 举报工单（REQ-005/008/012/014/015/016/017/026）
    std::unordered_map<long long, Notification> notifications;
    std::unordered_map<long long, AuditLog> auditLogs;
    std::unordered_map<long long, ComplaintTicket> complaintTickets;

    // 综合排序数据源（REQ-011）
    std::unordered_map<long long, Rating> ratings;
    std::unordered_map<long long, ViewRecord> viewRecords;
    std::unordered_map<long long, long long> ratingByOrder;   // orderId -> ratingId，一单一评
    std::unordered_map<std::string, long long> viewKeyIndex;  // "productId:viewerId" -> viewId
    ScoreConfig scoreConfig;
};
