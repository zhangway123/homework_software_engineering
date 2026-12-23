//Authentication Service
#pragma once
#include "common/Result.h"
#include "common/Clock.h"
#include <string>
#include "model/Account.h"
#include "store/Store.h"

struct AuthService{
    explicit AuthService(Store& store, Clock& clock):store(store), clock(clock){}

    // 自助注册：用户名 + 密码；服务端强校验（REQ-027 / D-004）
    Result<long long> registerUser(std::string name, std::string password);

    // 登录：用户名 + 密码
    Result<long long> login(std::string name, std::string password);

    // 管理员后台建号（REQ-003）；不开放自助注册管理员
    Result<long long> createAccount(std::string name, std::string password, Role role,
                                    long long actorId = 0);

    // 启动时预置管理员（REQ-003）；已存在则直接返回其 id
    Result<long long> ensurePresetAdmin(std::string name, std::string password);

    // 按 id 取账户快照（包含 passwordHash，调用方不得序列化该字段）
    Result<Account> getAccount(long long id);

    // 充值：actorId 用于审计；权限策略由 UI 层决定
    Status recharge(long long actorId, long long targetId, double amount);
    
    ReadyState readReadyState() const {
        std::lock_guard<std::mutex> lock(
            store.mutexLock
        );

        return store.readyState;
    }
private:
    
    Store& store;
    Clock& clock;
};
