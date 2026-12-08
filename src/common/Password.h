#pragma once

#include <string>

// 口令哈希：PBKDF2-HMAC-SHA256 + 16 字节随机盐。
// 存储格式：pbkdf2-sha256$<iterations>$<saltHex>$<hashHex>
//
// 说明：需求 REQ-017 写的是 bcrypt/Argon2。本项目不引入第三方依赖，
// 这里使用同类的慢哈希 KDF（PBKDF2-HMAC-SHA256，20000 轮）实现，
// 保证数据库中不再出现明文口令；若后续允许引入依赖，可平滑替换为
// bcrypt/Argon2id 而不改变上层接口。
std::string hashPassword(const std::string& password);

// 校验口令；stored 不是合法哈希格式时返回 false（不接受明文回退）。
bool verifyPassword(const std::string& password, const std::string& stored);

// 仅供测试：对已知向量做自检，成功返回 true。
bool passwordSelfTest();
