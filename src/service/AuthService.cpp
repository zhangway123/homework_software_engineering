#include "AuthService.h"

#include <cctype>
#include <string>

#include "common/Password.h"
#include "service/Activity.h"

namespace {

size_t utf8Length(const std::string& s) {
    size_t count = 0;
    for (unsigned char c : s) {
        if ((c & 0xC0) != 0x80) ++count;
    }
    return count;
}

bool hasControlOrSpace(const std::string& s) {
    for (unsigned char c : s) {
        if (std::isspace(c) || std::iscntrl(c)) return true;
    }
    return false;
}

Status validateUsername(const std::string& name) {
    const size_t len = utf8Length(name);
    if (len < 4 || len > 20)
        return Status::fail(Err::InvalidArg, "用户名需为 4–20 位");
    if (hasControlOrSpace(name))
        return Status::fail(Err::InvalidArg, "用户名不能包含空白或控制字符");
    return Status::good();
}

Status validatePassword(const std::string& password) {
    if (password.size() < 8)
        return Status::fail(Err::InvalidArg, "密码至少 8 位");
    bool letter = false, digit = false;
    for (unsigned char c : password) {
        if (std::isalpha(c)) letter = true;
        if (std::isdigit(c)) digit = true;
    }
    if (!letter || !digit)
        return Status::fail(Err::InvalidArg, "密码需同时包含字母和数字");
    return Status::good();
}

bool validRole(Role role) {
    const unsigned r = static_cast<unsigned>(role);
    return r == static_cast<unsigned>(Buyer) ||
           r == static_cast<unsigned>(Seller) ||
           r == static_cast<unsigned>(Buyer | Seller) ||
           r == static_cast<unsigned>(Admin);
}

}  // namespace

Result<long long> AuthService::registerUser(std::string name, std::string password) {
    std::lock_guard<std::mutex> lock(store.mutexLock);

    if (Status s = validateUsername(name); !s.ok()) return Result<long long>::fail(s.code, s.msg);
    if (Status s = validatePassword(password); !s.ok()) return Result<long long>::fail(s.code, s.msg);

    if (store.usernameIndex.count(name))
        return Result<long long>::fail(Err::InvalidArg, "该用户名已被注册");

    long long id = store.newId();
    store.accounts[id] = Account::create(id, static_cast<Role>(Buyer | Seller),
                                         name, hashPassword(password));
    store.usernameIndex[name] = id;
    activity::audit(store, id, "register", "account", id, "self registration", clock.now());
    return Result<long long>::good(id);
}

Result<long long> AuthService::login(std::string name, std::string password) {
    std::lock_guard<std::mutex> lock(store.mutexLock);

    // 登录失败统一提示，不区分“用户不存在”和“密码错误”（REQ-027）
    auto userIt = store.usernameIndex.find(name);
    if (userIt == store.usernameIndex.end()) {
        activity::audit(store, 0, "login", "account", 0, "unknown user", clock.now());
        return Result<long long>::fail(Err::Unauthorized, "invalid username or password");
    }

    auto accountIt = store.accounts.find(userIt->second);
    if (accountIt == store.accounts.end() ||
        !verifyPassword(password, accountIt->second.passwordHash)) {
        activity::audit(store, userIt->second, "login", "account", userIt->second,
                        "failed", clock.now());
        return Result<long long>::fail(Err::Unauthorized, "invalid username or password");
    }

    activity::audit(store, userIt->second, "login", "account", userIt->second,
                    "success", clock.now());
    return Result<long long>::good(userIt->second);
}

Result<long long> AuthService::createAccount(std::string name, std::string password,
                                             Role role, long long actorId) {
    std::lock_guard<std::mutex> lock(store.mutexLock);

    if (!validRole(role))
        return Result<long long>::fail(Err::InvalidArg,
                                       "非法角色：管理员不能与买家/卖家叠加");
    if (Status s = validateUsername(name); !s.ok()) return Result<long long>::fail(s.code, s.msg);
    if (Status s = validatePassword(password); !s.ok()) return Result<long long>::fail(s.code, s.msg);
    if (store.usernameIndex.count(name))
        return Result<long long>::fail(Err::InvalidArg, "该用户名已被注册");

    long long id = store.newId();
    store.accounts[id] = Account::create(id, role, name, hashPassword(password));
    store.usernameIndex[name] = id;
    activity::audit(store, actorId, "create_account", "account", id,
                    "role=" + std::to_string(static_cast<unsigned>(role)), clock.now());
    return Result<long long>::good(id);
}

Result<long long> AuthService::ensurePresetAdmin(std::string name, std::string password) {
    std::lock_guard<std::mutex> lock(store.mutexLock);

    auto existing = store.usernameIndex.find(name);
    if (existing != store.usernameIndex.end()) {
        auto accountIt = store.accounts.find(existing->second);
        if (accountIt != store.accounts.end() && accountIt->second.hasAbility(Admin))
            return Result<long long>::good(existing->second);
        return Result<long long>::fail(Err::InvalidState,
                                       "preset admin name is taken by a non-admin account");
    }

    if (Status s = validateUsername(name); !s.ok()) return Result<long long>::fail(s.code, s.msg);
    if (Status s = validatePassword(password); !s.ok()) return Result<long long>::fail(s.code, s.msg);

    long long id = store.newId();
    store.accounts[id] = Account::create(id, Admin, name, hashPassword(password));
    store.usernameIndex[name] = id;
    activity::audit(store, 0, "create_preset_admin", "account", id, name, clock.now());
    return Result<long long>::good(id);
}

Result<Account> AuthService::getAccount(long long id) {
    std::lock_guard<std::mutex> lock(store.mutexLock);
    auto it = store.accounts.find(id);
    if (it == store.accounts.end())
        return Result<Account>::fail(Err::NotFound, "invalid account id");
    return Result<Account>::good(it->second);
}

Status AuthService::recharge(long long actorId, long long targetId, double amount) {
    std::lock_guard<std::mutex> lock(store.mutexLock);

    auto it = store.accounts.find(targetId);
    if (it == store.accounts.end())
        return Status::fail(Err::Unauthorized, "invalid account id");
    if (amount <= 0)
        return Status::fail(Err::InvalidArg, "amount must be positive");

    it->second.balance += amount;
    activity::audit(store, actorId, "recharge", "account", targetId,
                    "amount=" + std::to_string(amount), clock.now());
    return Status::good();
}
