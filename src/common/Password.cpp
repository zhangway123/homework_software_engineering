#include "common/Password.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <random>
#include <sstream>
#include <vector>

namespace {

constexpr uint32_t kSha256K[64] = {
    0x428a2f98u, 0x71374491u, 0xb5c0fbcfu, 0xe9b5dba5u, 0x3956c25bu, 0x59f111f1u,
    0x923f82a4u, 0xab1c5ed5u, 0xd807aa98u, 0x12835b01u, 0x243185beu, 0x550c7dc3u,
    0x72be5d74u, 0x80deb1feu, 0x9bdc06a7u, 0xc19bf174u, 0xe49b69c1u, 0xefbe4786u,
    0x0fc19dc6u, 0x240ca1ccu, 0x2de92c6fu, 0x4a7484aau, 0x5cb0a9dcu, 0x76f988dau,
    0x983e5152u, 0xa831c66du, 0xb00327c8u, 0xbf597fc7u, 0xc6e00bf3u, 0xd5a79147u,
    0x06ca6351u, 0x14292967u, 0x27b70a85u, 0x2e1b2138u, 0x4d2c6dfcu, 0x53380d13u,
    0x650a7354u, 0x766a0abbu, 0x81c2c92eu, 0x92722c85u, 0xa2bfe8a1u, 0xa81a664bu,
    0xc24b8b70u, 0xc76c51a3u, 0xd192e819u, 0xd6990624u, 0xf40e3585u, 0x106aa070u,
    0x19a4c116u, 0x1e376c08u, 0x2748774cu, 0x34b0bcb5u, 0x391c0cb3u, 0x4ed8aa4au,
    0x5b9cca4fu, 0x682e6ff3u, 0x748f82eeu, 0x78a5636fu, 0x84c87814u, 0x8cc70208u,
    0x90befffau, 0xa4506cebu, 0xbef9a3f7u, 0xc67178f2u};

inline uint32_t rotr(uint32_t x, uint32_t n) {
    return (x >> n) | (x << (32 - n));
}

class Sha256 {
public:
    Sha256() { reset(); }

    void reset() {
        h_[0] = 0x6a09e667u; h_[1] = 0xbb67ae85u;
        h_[2] = 0x3c6ef372u; h_[3] = 0xa54ff53au;
        h_[4] = 0x510e527fu; h_[5] = 0x9b05688cu;
        h_[6] = 0x1f83d9abu; h_[7] = 0x5be0cd19u;
        bufferLen_ = 0;
        totalLen_ = 0;
    }

    void update(const uint8_t* data, size_t len) {
        totalLen_ += len;
        while (len > 0) {
            const size_t take = std::min(len, sizeof(buffer_) - bufferLen_);
            std::memcpy(buffer_ + bufferLen_, data, take);
            bufferLen_ += take;
            data += take;
            len -= take;
            if (bufferLen_ == sizeof(buffer_)) {
                transform(buffer_);
                bufferLen_ = 0;
            }
        }
    }

    void final(uint8_t out[32]) {
        const uint64_t bitLen = totalLen_ * 8;
        buffer_[bufferLen_++] = 0x80;
        if (bufferLen_ > 56) {
            while (bufferLen_ < 64) buffer_[bufferLen_++] = 0;
            transform(buffer_);
            bufferLen_ = 0;
        }
        while (bufferLen_ < 56) buffer_[bufferLen_++] = 0;
        for (int i = 7; i >= 0; --i)
            buffer_[bufferLen_++] = static_cast<uint8_t>((bitLen >> (i * 8)) & 0xFF);
        transform(buffer_);
        for (int i = 0; i < 8; ++i) {
            out[i * 4 + 0] = static_cast<uint8_t>(h_[i] >> 24);
            out[i * 4 + 1] = static_cast<uint8_t>(h_[i] >> 16);
            out[i * 4 + 2] = static_cast<uint8_t>(h_[i] >> 8);
            out[i * 4 + 3] = static_cast<uint8_t>(h_[i]);
        }
    }

private:
    void transform(const uint8_t* block) {
        uint32_t w[64];
        for (int i = 0; i < 16; ++i) {
            w[i] = (static_cast<uint32_t>(block[i * 4]) << 24) |
                   (static_cast<uint32_t>(block[i * 4 + 1]) << 16) |
                   (static_cast<uint32_t>(block[i * 4 + 2]) << 8) |
                   static_cast<uint32_t>(block[i * 4 + 3]);
        }
        for (int i = 16; i < 64; ++i) {
            const uint32_t s0 = rotr(w[i - 15], 7) ^ rotr(w[i - 15], 18) ^ (w[i - 15] >> 3);
            const uint32_t s1 = rotr(w[i - 2], 17) ^ rotr(w[i - 2], 19) ^ (w[i - 2] >> 10);
            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        uint32_t a = h_[0], b = h_[1], c = h_[2], d = h_[3];
        uint32_t e = h_[4], f = h_[5], g = h_[6], h = h_[7];
        for (int i = 0; i < 64; ++i) {
            const uint32_t S1 = rotr(e, 6) ^ rotr(e, 11) ^ rotr(e, 25);
            const uint32_t ch = (e & f) ^ (~e & g);
            const uint32_t temp1 = h + S1 + ch + kSha256K[i] + w[i];
            const uint32_t S0 = rotr(a, 2) ^ rotr(a, 13) ^ rotr(a, 22);
            const uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
            const uint32_t temp2 = S0 + maj;
            h = g; g = f; f = e; e = d + temp1;
            d = c; c = b; b = a; a = temp1 + temp2;
        }
        h_[0] += a; h_[1] += b; h_[2] += c; h_[3] += d;
        h_[4] += e; h_[5] += f; h_[6] += g; h_[7] += h;
    }

    uint32_t h_[8];
    uint8_t buffer_[64];
    size_t bufferLen_;
    uint64_t totalLen_;
};

std::array<uint8_t, 32> sha256(const uint8_t* data, size_t len) {
    Sha256 ctx;
    ctx.update(data, len);
    std::array<uint8_t, 32> out{};
    ctx.final(out.data());
    return out;
}

std::array<uint8_t, 32> hmacSha256(const std::vector<uint8_t>& key,
                                  const std::vector<uint8_t>& message) {
    std::vector<uint8_t> k = key;
    if (k.size() > 64) {
        const auto digest = sha256(k.data(), k.size());
        k.assign(digest.begin(), digest.end());
    }
    k.resize(64, 0);

    std::vector<uint8_t> ipad(64), opad(64);
    for (size_t i = 0; i < 64; ++i) {
        ipad[i] = static_cast<uint8_t>(k[i] ^ 0x36);
        opad[i] = static_cast<uint8_t>(k[i] ^ 0x5c);
    }

    std::vector<uint8_t> inner = ipad;
    inner.insert(inner.end(), message.begin(), message.end());
    const auto innerHash = sha256(inner.data(), inner.size());

    std::vector<uint8_t> outer = opad;
    outer.insert(outer.end(), innerHash.begin(), innerHash.end());
    return sha256(outer.data(), outer.size());
}

std::vector<uint8_t> pbkdf2(const std::vector<uint8_t>& password,
                            const std::vector<uint8_t>& salt,
                            int iterations, size_t dkLen) {
    std::vector<uint8_t> out;
    out.reserve(dkLen);
    uint32_t blockIndex = 1;
    while (out.size() < dkLen) {
        std::vector<uint8_t> msg = salt;
        msg.push_back(static_cast<uint8_t>((blockIndex >> 24) & 0xFF));
        msg.push_back(static_cast<uint8_t>((blockIndex >> 16) & 0xFF));
        msg.push_back(static_cast<uint8_t>((blockIndex >> 8) & 0xFF));
        msg.push_back(static_cast<uint8_t>(blockIndex & 0xFF));

        std::array<uint8_t, 32> u = hmacSha256(password, msg);
        std::array<uint8_t, 32> t = u;
        for (int i = 1; i < iterations; ++i) {
            std::vector<uint8_t> prev(u.begin(), u.end());
            u = hmacSha256(password, prev);
            for (size_t j = 0; j < t.size(); ++j) t[j] ^= u[j];
        }
        const size_t take = std::min(dkLen - out.size(), t.size());
        out.insert(out.end(), t.begin(), t.begin() + take);
        ++blockIndex;
    }
    return out;
}

std::string toHex(const uint8_t* data, size_t len) {
    static const char* hex = "0123456789abcdef";
    std::string out;
    out.reserve(len * 2);
    for (size_t i = 0; i < len; ++i) {
        out.push_back(hex[(data[i] >> 4) & 0xF]);
        out.push_back(hex[data[i] & 0xF]);
    }
    return out;
}

bool fromHex(const std::string& text, std::vector<uint8_t>& out) {
    if (text.size() % 2 != 0) return false;
    out.clear();
    out.reserve(text.size() / 2);
    auto nibble = [](char c) -> int {
        if (c >= '0' && c <= '9') return c - '0';
        if (c >= 'a' && c <= 'f') return c - 'a' + 10;
        if (c >= 'A' && c <= 'F') return c - 'A' + 10;
        return -1;
    };
    for (size_t i = 0; i < text.size(); i += 2) {
        const int hi = nibble(text[i]);
        const int lo = nibble(text[i + 1]);
        if (hi < 0 || lo < 0) return false;
        out.push_back(static_cast<uint8_t>((hi << 4) | lo));
    }
    return true;
}

bool constantTimeEqual(const std::vector<uint8_t>& a, const std::vector<uint8_t>& b) {
    if (a.size() != b.size()) return false;
    uint8_t diff = 0;
    for (size_t i = 0; i < a.size(); ++i) diff |= static_cast<uint8_t>(a[i] ^ b[i]);
    return diff == 0;
}

constexpr int kIterations = 20000;
constexpr size_t kSaltBytes = 16;
constexpr size_t kHashBytes = 32;
constexpr const char* kPrefix = "pbkdf2-sha256";

std::vector<uint8_t> bytesOf(const std::string& s) {
    return std::vector<uint8_t>(s.begin(), s.end());
}

}  // namespace

std::string hashPassword(const std::string& password) {
    std::random_device rd;
    std::mt19937_64 gen(rd());
    std::vector<uint8_t> salt(kSaltBytes);
    for (auto& b : salt) b = static_cast<uint8_t>(gen() & 0xFF);

    const std::vector<uint8_t> derived =
        pbkdf2(bytesOf(password), salt, kIterations, kHashBytes);

    std::ostringstream out;
    out << kPrefix << '$' << kIterations << '$' << toHex(salt.data(), salt.size())
        << '$' << toHex(derived.data(), derived.size());
    return out.str();
}

bool verifyPassword(const std::string& password, const std::string& stored) {
    if (stored.rfind(std::string(kPrefix) + "$", 0) != 0) return false;

    std::vector<std::string> parts;
    size_t start = 0;
    while (start <= stored.size()) {
        const size_t pos = stored.find('$', start);
        parts.push_back(stored.substr(start, pos == std::string::npos ? std::string::npos
                                                                      : pos - start));
        if (pos == std::string::npos) break;
        start = pos + 1;
    }
    if (parts.size() != 4) return false;

    int iterations = 0;
    try {
        iterations = std::stoi(parts[1]);
    } catch (...) {
        return false;
    }
    if (iterations <= 0) return false;

    std::vector<uint8_t> salt, expected;
    if (!fromHex(parts[2], salt) || !fromHex(parts[3], expected)) return false;
    if (expected.empty()) return false;

    const std::vector<uint8_t> actual =
        pbkdf2(bytesOf(password), salt, iterations, expected.size());
    return constantTimeEqual(actual, expected);
}

bool passwordSelfTest() {
    // 已知向量：PBKDF2-HMAC-SHA256
    const std::string password = "password";
    const std::string salt = "salt";
    const auto dk1 = pbkdf2(bytesOf(password), bytesOf(salt), 1, 32);
    const std::string hex1 = toHex(dk1.data(), dk1.size());
    if (hex1 != "120fb6cffcf8b32c43e7225256c4f837a86548c92ccc35480805987cb70be17b") {
        return false;
    }
    const auto dk2 = pbkdf2(bytesOf(password), bytesOf(salt), 2, 32);
    const std::string hex2 = toHex(dk2.data(), dk2.size());
    if (hex2 != "ae4d0c95af6b46d32d0adff928f06dd02a303f8ef3c251dfd6e2d85a95474c43") {
        return false;
    }
    // SHA-256("abc")
    const std::string abc = "abc";
    const auto digest = sha256(reinterpret_cast<const uint8_t*>(abc.data()), abc.size());
    if (toHex(digest.data(), digest.size()) !=
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") {
        return false;
    }
    // 端到端
    const std::string stored = hashPassword("passw0rd");
    return verifyPassword("passw0rd", stored) && !verifyPassword("wrong", stored);
}
