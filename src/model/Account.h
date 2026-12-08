#pragma once
#include <string>
#include <utility>
#include "Enums.h"

struct Account{
    long long id = 0;
    Role role = Buyer;
    std::string userName;
    // PBKDF2-HMAC-SHA256 哈希，绝不存明文（REQ-017 / D-002）
    std::string passwordHash;
    double balance = 0;

    // passwordHash 参数按“已哈希后的值”处理；生产路径由 AuthService 先
    // 调用 hashPassword()，单元测试可直接传占位值。
    static Account create(long long myId, Role myRole, std::string myName,
                          std::string myPasswordHash){
        Account a;
        a.id = myId;
        a.role = myRole;
        a.userName = std::move(myName);
        a.passwordHash = std::move(myPasswordHash);
        a.balance = 0;   // 新账户余额从 0 开始
        return a;
    }

    bool hasAbility(Role r) const {
        return (role & r) != 0;
    }
};
