#include "ModerationService.h"

#include <algorithm>
#include <chrono>
#include <mutex>
#include <string>
#include <utility>

#include "model/Notification.h"
#include "service/Activity.h"

namespace {
constexpr std::chrono::seconds kMessageRetention{30 * 24 * 60 * 60};

std::string conversationKey(long long productId, long long buyerId, long long sellerId) {
    return std::to_string(productId) + ":" + std::to_string(buyerId) + ":" +
           std::to_string(sellerId);
}
}  // namespace

Result<long long> ModerationService::createTicket(long long reporterId, long long productId,
                                                  const std::string& reason) {
    std::lock_guard<std::mutex> lock(store.mutexLock);

    auto reporterIt = store.accounts.find(reporterId);
    if (reporterIt == store.accounts.end())
        return Result<long long>::fail(Err::Unauthorized, "invalid account id");
    if (!reporterIt->second.hasAbility(Buyer))
        return Result<long long>::fail(Err::Forbidden, "Only buyers can report a product");

    auto productIt = store.products.find(productId);
    if (productIt == store.products.end())
        return Result<long long>::fail(Err::NotFound, "invalid product id");
    if (productIt->second.sellerId == reporterId)
        return Result<long long>::fail(Err::InvalidArg, "cannot report your own product");
    if (reason.empty())
        return Result<long long>::fail(Err::InvalidArg, "举报/投诉理由不能为空");

    const Clock::TimePoint now = clock.now();
    long long id = store.newId();
    ComplaintTicket ticket;
    ticket.id = id;
    ticket.productId = productId;
    ticket.buyerId = reporterId;
    ticket.sellerId = productIt->second.sellerId;
    ticket.reporterId = reporterId;
    ticket.reason = reason;
    ticket.status = TicketStatus::Pending;
    ticket.createdAt = now;
    store.complaintTickets[id] = ticket;

    activity::notify(store, ticket.sellerId, NotificationType::TicketCreated, id,
                     "商品 #" + std::to_string(productId) +
                         " 收到举报/投诉，等待管理员处理",
                     now);
    activity::notifyAdmins(store, NotificationType::TicketCreated, id,
                           "收到工单 #" + std::to_string(id) + "（商品 #" +
                               std::to_string(productId) + "），请处理",
                           now);
    activity::audit(store, reporterId, "create_ticket", "ticket", id,
                    "product=" + std::to_string(productId), now);
    return Result<long long>::good(id);
}

std::vector<ComplaintTicket> ModerationService::listTicketsFor(long long accountId) {
    std::lock_guard<std::mutex> lock(store.mutexLock);
    std::vector<ComplaintTicket> out;

    auto accountIt = store.accounts.find(accountId);
    if (accountIt == store.accounts.end()) return out;
    const bool isAdmin = accountIt->second.hasAbility(Admin);

    for (const auto& entry : store.complaintTickets) {
        const ComplaintTicket& t = entry.second;
        if (isAdmin || t.buyerId == accountId || t.sellerId == accountId ||
            t.reporterId == accountId)
            out.push_back(t);
    }
    std::sort(out.begin(), out.end(),
              [](const ComplaintTicket& a, const ComplaintTicket& b) { return a.id < b.id; });
    return out;
}

Result<std::vector<Message>> ModerationService::viewConversationWithTicket(
    long long adminId, long long ticketId) {
    std::lock_guard<std::mutex> lock(store.mutexLock);

    auto adminIt = store.accounts.find(adminId);
    if (adminIt == store.accounts.end())
        return Result<std::vector<Message>>::fail(Err::Unauthorized, "invalid account id");
    if (!adminIt->second.hasAbility(Admin))
        return Result<std::vector<Message>>::fail(Err::Forbidden, "No Accessibility!");

    auto ticketIt = store.complaintTickets.find(ticketId);
    if (ticketIt == store.complaintTickets.end())
        return Result<std::vector<Message>>::fail(Err::NotFound, "invalid ticket id");
    if (ticketIt->second.status == TicketStatus::Closed)
        return Result<std::vector<Message>>::fail(Err::InvalidState, "ticket is closed");

    ComplaintTicket& ticket = ticketIt->second;
    const std::string key =
        conversationKey(ticket.productId, ticket.buyerId, ticket.sellerId);
    auto convIt = store.conversationIndex.find(key);
    if (convIt == store.conversationIndex.end())
        return Result<std::vector<Message>>::fail(Err::NotFound, "conversation not found");

    const long long conversationId = convIt->second;

    // 审计优先：先写日志，成功后才返回内容（REQ-005）
    const Clock::TimePoint now = clock.now();
    activity::audit(store, adminId, "view_private_conversation", "conversation",
                    conversationId, "ticket=" + std::to_string(ticketId), now);
    ticket.status = TicketStatus::Processing;

    std::vector<Message> out;
    auto idsIt = store.messageIdsByConversation.find(conversationId);
    if (idsIt != store.messageIdsByConversation.end()) {
        out.reserve(idsIt->second.size());
        for (long long id : idsIt->second) {
            auto msgIt = store.messages.find(id);
            if (msgIt == store.messages.end()) continue;
            const Message& m = msgIt->second;
            if (m.conversationId != conversationId) continue;
            if (now - m.sentAt > kMessageRetention) continue;
            out.push_back(m);
        }
    }
    std::sort(out.begin(), out.end(), [](const Message& a, const Message& b) {
        if (a.sentAt != b.sentAt) return a.sentAt < b.sentAt;
        return a.id < b.id;
    });
    return Result<std::vector<Message>>::good(std::move(out));
}

Status ModerationService::closeTicket(long long adminId, long long ticketId) {
    std::lock_guard<std::mutex> lock(store.mutexLock);

    auto adminIt = store.accounts.find(adminId);
    if (adminIt == store.accounts.end())
        return Status::fail(Err::Unauthorized, "invalid account id");
    if (!adminIt->second.hasAbility(Admin))
        return Status::fail(Err::Forbidden, "No Accessibility!");

    auto ticketIt = store.complaintTickets.find(ticketId);
    if (ticketIt == store.complaintTickets.end())
        return Status::fail(Err::NotFound, "invalid ticket id");
    if (ticketIt->second.status == TicketStatus::Closed)
        return Status::fail(Err::InvalidState, "ticket already closed");

    ticketIt->second.status = TicketStatus::Closed;
    activity::audit(store, adminId, "close_ticket", "ticket", ticketId, "closed", clock.now());
    return Status::good();
}
