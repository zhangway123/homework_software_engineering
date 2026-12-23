#include "ui/WebUI.h"

#include "service/AuthService.h"
#include "service/MessageService.h"
#include "service/ModerationService.h"
#include "service/NotificationService.h"
#include "service/ProductService.h"
#include "service/RatingService.h"
#include "service/ReturnService.h"
#include "service/SearchService.h"
#include "service/TradeService.h"
#include "model/ScoreConfig.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <limits>
#include <memory>
#include <random>
#include <sstream>
#include <string>
#include <thread>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#error "WebUI 目前只实现了 Windows (winsock2) 版本，Linux 下请改用 BSD socket"
#endif

namespace {

// 100 并发压测时 accept 队列不能只有 8；Windows 上 SOMAXCONN 取系统上限
constexpr int kBacklog = SOMAXCONN;
constexpr size_t kMaxRequestBytes = 1024 * 1024;  // 1 MiB，防止测试时误发超大请求

// ---------- 线程池参数 ----------
// 线程数公式：N = 核数 × (1 + 平均I/O等待 / 平均计算)。
// W/C 先在本地压测插桩得到稳定值，再替换这个常量（见方案文档）。
constexpr double kWaitComputeRatio = 0.30;
constexpr std::size_t kPoolMin = 8;    // 下限：吸收尚未发数据的空闲连接
constexpr std::size_t kPoolMax = 32;   // 上限：防止线程爆炸与过度上下文切换
constexpr std::size_t kMaxPending = 256;

std::size_t resolveThreadCount(unsigned requested) {
    if (requested > 0) return requested;
    unsigned cores = std::thread::hardware_concurrency();
    if (cores == 0) cores = 4;
    const double n = static_cast<double>(cores) * (1.0 + kWaitComputeRatio);
    const std::size_t threads = static_cast<std::size_t>(std::ceil(n));
    return std::clamp<std::size_t>(threads, kPoolMin, kPoolMax);
}

// 连接句柄：谁最后持有谁负责关闭。任务被队列丢弃时也会析构 -> closesocket。
struct ClientConnection {
    explicit ClientConnection(SOCKET s) : socket(s) {}
    ~ClientConnection() {
        if (socket != INVALID_SOCKET) ::closesocket(socket);
    }
    SOCKET socket;
};

// 阻塞 recv/send 必须有超时，否则一个慢连接会长期占住一个 worker
void configureClientSocket(SOCKET client) {
    DWORD timeoutMs = 2000;
    ::setsockopt(client, SOL_SOCKET, SO_RCVTIMEO,
                 reinterpret_cast<const char*>(&timeoutMs), sizeof timeoutMs);
    ::setsockopt(client, SOL_SOCKET, SO_SNDTIMEO,
                 reinterpret_cast<const char*>(&timeoutMs), sizeof timeoutMs);
    int one = 1;
    ::setsockopt(client, IPPROTO_TCP, TCP_NODELAY,
                 reinterpret_cast<const char*>(&one), sizeof one);
}

// ---------- 基础工具 ----------

std::string trim(const std::string& s) {
    size_t begin = 0;
    size_t end = s.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(s[begin]))) ++begin;
    while (end > begin && std::isspace(static_cast<unsigned char>(s[end - 1]))) --end;
    return s.substr(begin, end - begin);
}

std::string toLower(std::string s) {
    std::transform(s.begin(), s.end(), s.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return s;
}

std::string urlDecode(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        const char c = s[i];
        if (c == '+') {
            out.push_back(' ');
        } else if (c == '%' && i + 2 < s.size() &&
                   std::isxdigit(static_cast<unsigned char>(s[i + 1])) &&
                   std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
            out.push_back(static_cast<char>(std::stoi(s.substr(i + 1, 2), nullptr, 16)));
            i += 2;
        } else {
            out.push_back(c);
        }
    }
    return out;
}

std::unordered_map<std::string, std::string> parseQuery(const std::string& target) {
    std::unordered_map<std::string, std::string> params;
    const size_t mark = target.find('?');
    if (mark == std::string::npos) return params;

    std::string rest = target.substr(mark + 1);
    size_t pos = 0;
    while (pos <= rest.size()) {
        const size_t next = rest.find('&', pos);
        const std::string pair = rest.substr(pos, next == std::string::npos ? std::string::npos
                                                                           : next - pos);
        const size_t eq = pair.find('=');
        const std::string key = urlDecode(eq == std::string::npos ? pair : pair.substr(0, eq));
        const std::string value = eq == std::string::npos ? std::string() : urlDecode(pair.substr(eq + 1));
        if (!key.empty()) params[key] = value;
        if (next == std::string::npos) break;
        pos = next + 1;
    }
    return params;
}

bool parseNumber(const std::string& text, double& out) {
    if (text.empty()) return false;
    try {
        size_t used = 0;
        out = std::stod(text, &used);
        return used == text.size();
    } catch (...) {
        return false;
    }
}

// 从 request.target 解析搜索条件；数字字段非法时返回 false
bool parseSearchQuery(const std::string& target, SearchQuery& query) {
    const auto params = parseQuery(target);
    auto get = [&params](const char* key) {
        const auto it = params.find(key);
        return it == params.end() ? std::string() : it->second;
    };

    query.keyword = get("keyword");
    query.category = get("category");

    // 状态过滤（REQ-011）；soldout 是 Published + remaining==0 的虚拟状态
    const std::string statusText = toLower(trim(get("status")));
    query.hasStatus = false;
    query.soldOutOnly = false;
    if (!statusText.empty()) {
        query.hasStatus = true;
        if (statusText == "draft") query.status = ProductStatus::Draft;
        else if (statusText == "pending" || statusText == "pendingreview")
            query.status = ProductStatus::PendingReview;
        else if (statusText == "published") query.status = ProductStatus::Published;
        else if (statusText == "soldout" || statusText == "sold_out" ||
                 statusText == "sold-out") {
            query.status = ProductStatus::Published;
            query.soldOutOnly = true;
        }
        else if (statusText == "offshelf" || statusText == "off_shelf")
            query.status = ProductStatus::OffShelf;
        else if (statusText == "hidden") query.status = ProductStatus::Hidden;
        else if (statusText == "rejected") query.status = ProductStatus::Rejected;
        else return false;
    }

    const std::string minText = get("minPrice");
    const std::string maxText = get("maxPrice");
    if (minText.empty() && maxText.empty()) return true;

    query.hasPriceRange = true;
    query.minPrice = 0;
    query.maxPrice = std::numeric_limits<double>::max();
    if (!minText.empty() && !parseNumber(minText, query.minPrice)) return false;
    if (!maxText.empty() && !parseNumber(maxText, query.maxPrice)) return false;
    return true;
}

std::string jsonEscape(const std::string& in) {
    std::string out;
    out.reserve(in.size() + 8);
    for (char c : in) {
        switch (c) {
            case '"':  out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    // 其它控制字符忽略即可，测试页面用不到
                } else {
                    out += c;
                }
        }
    }
    return out;
}

// 极简 JSON 字符串字段提取：够测试页面用，遇到嵌套/数组等复杂结构请换真正的 JSON 库
bool jsonStringField(const std::string& body, const std::string& key, std::string& out) {
    const std::string needle = "\"" + key + "\"";
    size_t pos = body.find(needle);
    if (pos == std::string::npos) return false;

    pos = body.find(':', pos + needle.size());
    if (pos == std::string::npos) return false;
    ++pos;
    while (pos < body.size() && std::isspace(static_cast<unsigned char>(body[pos]))) ++pos;
    if (pos >= body.size() || body[pos] != '"') return false;
    ++pos;

    std::string value;
    while (pos < body.size()) {
        char c = body[pos++];
        if (c == '\\' && pos < body.size()) {
            char esc = body[pos++];
            switch (esc) {
                case 'n':  value += '\n'; break;
                case 'r':  value += '\r'; break;
                case 't':  value += '\t'; break;
                case '"':  value += '"';  break;
                case '\\': value += '\\'; break;
                case '/':  value += '/';  break;
                default:   value += esc;  break;  // \uXXXX 简化为原始字符
            }
            continue;
        }
        if (c == '"') {
            out = value;
            return true;
        }
        value += c;
    }
    return false;
}

// 数字字段：只做测试页够用的解析，不支持对象/数组
bool jsonNumberField(const std::string& body, const std::string& key, double& out) {
    const std::string needle = "\"" + key + "\"";
    size_t pos = body.find(needle);
    if (pos == std::string::npos) return false;

    pos = body.find(':', pos + needle.size());
    if (pos == std::string::npos) return false;
    ++pos;
    while (pos < body.size() && std::isspace(static_cast<unsigned char>(body[pos]))) ++pos;

    size_t end = pos;
    while (end < body.size()) {
        char c = body[end];
        if (std::isdigit(static_cast<unsigned char>(c)) || c == '-' || c == '+' ||
            c == '.' || c == 'e' || c == 'E') {
            ++end;
        } else {
            break;
        }
    }
    if (end == pos) return false;

    try {
        out = std::stod(body.substr(pos, end - pos));
    } catch (...) {
        return false;
    }
    return true;
}

// 受检的 double -> 整型转换：拒绝非有限值、小数和越界值（S-01）
bool checkedInt(double value, int& out) {
    if (!std::isfinite(value) || std::trunc(value) != value) return false;
    if (value < static_cast<double>(std::numeric_limits<int>::min()) ||
        value > static_cast<double>(std::numeric_limits<int>::max()))
        return false;
    out = static_cast<int>(value);
    return true;
}

bool checkedLongLong(double value, long long& out) {
    if (!std::isfinite(value) || std::trunc(value) != value) return false;
    // double 能精确表示的整数上限是 2^53；超出后已无法可靠还原原始 ID
    constexpr double kExactIntegerLimit = 9007199254740992.0;  // 2^53
    if (value < -kExactIntegerLimit || value > kExactIntegerLimit) return false;
    out = static_cast<long long>(value);
    return true;
}

bool jsonIntField(const std::string& body, const std::string& key, int& out) {
    double value = 0;
    if (!jsonNumberField(body, key, value)) return false;
    return checkedInt(value, out);
}

bool jsonLongField(const std::string& body, const std::string& key, long long& out) {
    double value = 0;
    if (!jsonNumberField(body, key, value)) return false;
    return checkedLongLong(value, out);
}

bool jsonBoolField(const std::string& body, const std::string& key, bool& out) {
    const std::string needle = "\"" + key + "\"";
    size_t pos = body.find(needle);
    if (pos == std::string::npos) return false;

    pos = body.find(':', pos + needle.size());
    if (pos == std::string::npos) return false;
    ++pos;
    while (pos < body.size() && std::isspace(static_cast<unsigned char>(body[pos]))) ++pos;

    if (body.compare(pos, 4, "true") == 0)  { out = true;  return true; }
    if (body.compare(pos, 5, "false") == 0) { out = false; return true; }
    return false;
}

std::string okJson() { return "{\"ok\":true}"; }

std::string errorJson(const std::string& msg, int code) {
    return "{\"ok\":false,\"code\":" + std::to_string(code) +
           ",\"msg\":\"" + jsonEscape(msg) + "\"}";
}

// 把业务错误码映射成 HTTP 状态码（REQ-017：未授权 401 / 越权 403）。
int statusForJson(const std::string& json) {
    const std::string key = "\"code\":";
    const size_t pos = json.find(key);
    if (pos == std::string::npos) return 200;

    size_t i = pos + key.size();
    bool negative = false;
    if (i < json.size() && json[i] == '-') { negative = true; ++i; }
    int value = 0;
    bool any = false;
    while (i < json.size() && std::isdigit(static_cast<unsigned char>(json[i]))) {
        any = true;
        value = value * 10 + (json[i] - '0');
        ++i;
    }
    if (!any) return 200;
    if (negative) return 400;  // -1：请求体字段缺失

    switch (static_cast<Err>(value)) {
        case Err::InvalidArg:           return 400;
        case Err::Unauthorized:         return 401;
        case Err::Forbidden:            return 403;
        case Err::NotFound:             return 404;
        case Err::InvalidState:
        case Err::VersionConflict:
        case Err::OutOfStock:
        case Err::DuplicateReservation: return 409;
        case Err::Locked:
        case Err::LimitExceeded:        return 429;
        case Err::Expired:              return 410;
        case Err::InsufficientBalance:  return 402;
        default:                        return 200;
    }
}

const char* reasonForStatus(int status) {
    switch (status) {
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 402: return "Payment Required";
        case 403: return "Forbidden";
        case 404: return "Not Found";
        case 409: return "Conflict";
        case 410: return "Gone";
        case 429: return "Too Many Requests";
        default:  return "OK";
    }
}

// ---------- HTTP 收发 ----------

std::string httpResponse(int status, const char* reason,
                         const std::string& contentType, const std::string& body,
                         const std::string& extraHeaders = "") {
    std::string response;
    response += "HTTP/1.1 " + std::to_string(status) + " " + reason + "\r\n";
    response += "Content-Type: " + contentType + "\r\n";
    response += "Content-Length: " + std::to_string(body.size()) + "\r\n";
    response += "Cache-Control: no-store\r\n";
    response += extraHeaders;  // 每个头自带 "\r\n"
    response += "Connection: close\r\n";
    response += "\r\n";
    response += body;
    return response;
}

// 32 位十六进制随机会话 id
std::string randomToken() {
    std::random_device rd;
    std::mt19937_64 gen(rd() ^ (static_cast<uint64_t>(rd()) << 32));
    static const char* hex = "0123456789abcdef";
    std::string token;
    token.reserve(32);
    for (int i = 0; i < 32; ++i)
        token += hex[static_cast<size_t>(gen() & 0xF)];
    return token;
}

std::string cookieValue(const std::string& cookieHeader, const std::string& name) {
    size_t pos = 0;
    while (pos < cookieHeader.size()) {
        size_t end = cookieHeader.find(';', pos);
        if (end == std::string::npos) end = cookieHeader.size();
        std::string part = trim(cookieHeader.substr(pos, end - pos));
        size_t equals = part.find('=');
        if (equals != std::string::npos && trim(part.substr(0, equals)) == name)
            return trim(part.substr(equals + 1));
        pos = end + 1;
    }
    return "";
}

bool sendAll(SOCKET socket, const std::string& data) {
    size_t sent = 0;
    while (sent < data.size()) {
        int n = ::send(socket, data.data() + sent,
                       static_cast<int>(data.size() - sent), 0);
        if (n <= 0) return false;
        sent += static_cast<size_t>(n);
    }
    return true;
}

struct HttpRequest {
    std::string method;
    std::string target;
    std::string body;
    std::string cookie;
    bool valid = false;
};

HttpRequest readRequest(SOCKET client) {
    HttpRequest request;
    std::string data;
    char buffer[4096];

    size_t headerEnd = data.find("\r\n\r\n");
    while (headerEnd == std::string::npos) {
        int n = ::recv(client, buffer, sizeof(buffer), 0);
        if (n <= 0) return request;
        data.append(buffer, static_cast<size_t>(n));
        if (data.size() > kMaxRequestBytes) return request;
        headerEnd = data.find("\r\n\r\n");
    }

    std::istringstream head(data.substr(0, headerEnd));
    std::string line;
    if (!std::getline(head, line)) return request;
    if (!line.empty() && line.back() == '\r') line.pop_back();

    std::istringstream firstLine(line);
    std::string version;
    if (!(firstLine >> request.method >> request.target >> version)) return request;

    request.body = data.substr(headerEnd + 4);

    size_t contentLength = 0;
    while (std::getline(head, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t colon = line.find(':');
        if (colon == std::string::npos) continue;
        const std::string name = toLower(trim(line.substr(0, colon)));
        if (name == "content-length") {
            try {
                contentLength = static_cast<size_t>(std::stoul(trim(line.substr(colon + 1))));
            } catch (...) {
                contentLength = 0;
            }
        } else if (name == "cookie") {
            request.cookie = trim(line.substr(colon + 1));
        }
    }

    while (request.body.size() < contentLength) {
        int n = ::recv(client, buffer, sizeof(buffer), 0);
        if (n <= 0) break;
        request.body.append(buffer, static_cast<size_t>(n));
        if (request.body.size() > kMaxRequestBytes) return HttpRequest{};
    }
    if (request.body.size() > contentLength) request.body.resize(contentLength);

    request.valid = true;
    return request;
}

// ---------- 页面公共资源（/assets/app.css、/assets/app.js） ----------

const std::string& appCss() {
    static const std::string css = R"CSS(
:root{
  --bg:#f3f5f4; --surface:#ffffff; --ink:#17211f; --ink-2:#3d4a47; --muted:#788683;
  --line:#e6ebe9; --line-strong:#d2dbd8; --primary:#11685a; --primary-dark:#0c5247;
  --primary-soft:#e7f2ef; --accent:#e2892f; --accent-soft:#fdf2e4; --price:#c94f3d;
  --radius:14px;
  --shadow-sm:0 1px 2px rgba(16,35,30,.05),0 1px 3px rgba(16,35,30,.06);
  --shadow-md:0 8px 24px rgba(16,35,30,.09);
  font-family:"PingFang SC","Microsoft YaHei","Segoe UI",system-ui,-apple-system,sans-serif;
}
*{box-sizing:border-box}
[hidden]{display:none !important}
html,body{margin:0;padding:0;background:var(--bg);color:var(--ink);font-size:14px;line-height:1.5;-webkit-font-smoothing:antialiased}
h1,h2,h3,p{margin:0}
a{color:inherit;text-decoration:none}
button{font-family:inherit;cursor:pointer}

.btn{display:inline-flex;align-items:center;justify-content:center;gap:6px;height:40px;padding:0 18px;
     border:1px solid transparent;border-radius:10px;background:none;color:var(--ink-2);
     font-size:14px;font-weight:600;cursor:pointer;transition:background .15s,border-color .15s,color .15s,box-shadow .15s}
.btn-primary{background:var(--primary);color:#fff;box-shadow:0 6px 14px rgba(17,104,90,.18)}
.btn-primary:hover{background:var(--primary-dark)}
.btn-outline{background:#fff;border-color:var(--line-strong);color:var(--ink-2)}
.btn-outline:hover{border-color:var(--primary);color:var(--primary)}
.btn-ghost{background:transparent;color:var(--muted)}
.btn-ghost:hover{background:#f0f3f2;color:var(--ink-2)}
.btn-sm{height:34px;padding:0 14px;font-size:13px;border-radius:9px}
.btn-block{width:100%}
.btn:disabled{opacity:.5;cursor:not-allowed}

.site-header{position:sticky;top:0;z-index:20;background:rgba(255,255,255,.94);
  border-bottom:1px solid var(--line);backdrop-filter:blur(10px)}
.header-inner{max-width:1160px;height:68px;margin:0 auto;padding:0 24px;display:flex;align-items:center;gap:18px}
.logo{display:flex;align-items:center;gap:10px;font-size:19px;font-weight:800;letter-spacing:.5px;white-space:nowrap}
.logo-mark{width:36px;height:36px;border-radius:11px;display:grid;place-items:center;color:#fff;
  background:linear-gradient(140deg,#17806d,#0d574b);box-shadow:0 4px 10px rgba(17,104,90,.22);
  font-size:18px;font-weight:700}
.nav{display:flex;align-items:center;gap:4px;min-width:0;overflow:auto}
.nav-link{padding:8px 13px;border-radius:9px;font-size:13.5px;font-weight:600;color:var(--muted);white-space:nowrap}
.nav-link:hover{background:#f1f4f3;color:var(--ink-2)}
.nav-link.active{background:var(--primary-soft);color:var(--primary-dark)}
.header-actions{margin-left:auto;display:flex;align-items:center;gap:10px;min-width:0}
.user-menu{display:flex;align-items:center;gap:9px;min-width:0;padding:3px 8px 3px 4px;border-radius:999px}
.avatar{flex:none;width:32px;height:32px;border-radius:50%;display:grid;place-items:center;
  background:linear-gradient(145deg,#cfe4de,#a9cec4);color:var(--primary-dark);
  font-size:13px;font-weight:700;border:2px solid #fff;box-shadow:var(--shadow-sm)}
.who{font-size:12.5px;color:var(--muted);overflow:hidden;text-overflow:ellipsis;white-space:nowrap}

.page{max-width:1160px;margin:0 auto;padding:22px 24px 64px}
.crumb{display:flex;align-items:center;gap:8px;margin-bottom:14px;font-size:12.5px;color:var(--muted)}
.crumb .sep{color:#b6c0bd}
.crumb .current{color:var(--ink-2);font-weight:600}
.page-head{display:flex;align-items:flex-end;justify-content:space-between;gap:18px;flex-wrap:wrap;margin-bottom:18px}
.page-title{font-size:26px;font-weight:800;letter-spacing:.4px}
.page-head .hint{margin-top:7px}

.card{background:var(--surface);border:1px solid var(--line);border-radius:var(--radius);
  padding:22px;box-shadow:var(--shadow-sm)}
.card h2{font-size:16px;font-weight:800;letter-spacing:.2px;margin:0 0 6px}
.hint{color:var(--muted);font-size:12.5px;line-height:1.6}
.role-note{color:var(--muted);font-size:12.5px;line-height:1.6;margin:0 0 12px}
.section-gap{margin-top:20px;padding-top:18px;border-top:1px dashed var(--line)}
.stack{display:flex;flex-direction:column;gap:20px}
.workbench{display:grid;grid-template-columns:minmax(0,1.12fr) minmax(0,.88fr);gap:20px;align-items:start}

label.field{display:block;font-size:12.5px;color:var(--muted);margin-bottom:12px}
label.field input,label.field select{display:block;width:100%;margin-top:6px;height:42px;padding:0 12px;
  border-radius:10px;border:1px solid var(--line-strong);background:#fff;color:var(--ink);
  font:inherit;font-size:13.5px;outline:none;transition:border-color .15s,box-shadow .15s}
label.field input:focus,label.field select:focus{border-color:var(--primary);box-shadow:0 0 0 3px rgba(17,104,90,.10)}
label.field input::placeholder{color:#a8b2af}
.row{display:grid;grid-template-columns:1fr 1fr;gap:12px}
.row3{display:grid;grid-template-columns:1fr 1fr 1fr;gap:12px}
input[type=number]{appearance:textfield}

.result{margin:12px 0 0;padding:9px 12px;border-radius:9px;font-size:13px;line-height:1.5;word-break:break-word;
  background:#f4faf8;border:1px solid #dbeae5;color:var(--ink-2)}
.result.good{background:var(--primary-soft);border-color:rgba(17,104,90,.28);color:var(--primary-dark)}
.result.bad{background:#fbeeeb;border-color:rgba(201,79,61,.28);color:#a83a2b}

.tag{display:inline-block;padding:1px 8px;border-radius:999px;font-size:11px;font-weight:600;
  background:rgba(17,104,90,.10);color:var(--primary-dark);border:1px solid rgba(17,104,90,.22)}
.tag.published{background:var(--primary-soft);color:var(--primary-dark);border-color:rgba(17,104,90,.30)}
.tag.rejected{background:#fbeeeb;color:#a83a2b;border-color:rgba(201,79,61,.28)}
.tag.offshelf{background:#eef1f0;color:#6c7976;border-color:var(--line-strong)}
.tag.cancelled{background:#f6eeea;color:#9c6a52;border-color:#e6d5ca}
.tag.soldout{background:var(--accent-soft);color:#a8641a;border-color:rgba(226,137,47,.35)}
.tag.info{background:#eef4fa;color:#35699f;border-color:#cfe0f0}

.list{list-style:none;margin:10px 0 0;padding:0;display:flex;flex-direction:column;gap:8px;
  max-height:300px;overflow:auto}
.list li{padding:9px 12px;border-radius:10px;background:#f7f9f8;border:1px solid var(--line);
  font-size:12px;font-family:ui-monospace,Consolas,monospace;line-height:1.6;color:var(--ink-2)}
.list .empty{color:var(--muted);text-align:center;border-style:dashed;background:transparent;font-family:inherit}

.search-panel{margin-bottom:4px}
.search-head{display:flex;align-items:flex-end;justify-content:space-between;gap:18px;flex-wrap:wrap}
.search-meta{margin-top:6px;font-size:12.5px;color:var(--muted)}
.search-meta b{color:var(--primary-dark);font-weight:700}
.search-form{display:flex;flex-wrap:wrap;align-items:flex-end;gap:12px;margin-top:18px;
  padding:14px;border-radius:12px;background:#f6f8f7;border:1px solid var(--line)}
.search-form .field-inline{display:flex;flex-direction:column;gap:6px;font-size:12px;color:var(--muted)}
.search-form .field-inline input{height:42px;padding:0 13px;border-radius:10px;border:1px solid var(--line-strong);
  background:#fff;color:var(--ink);font:inherit;font-size:13.5px;outline:none;transition:border-color .15s,box-shadow .15s}
.search-form .field-inline input:focus{border-color:var(--primary);box-shadow:0 0 0 3px rgba(17,104,90,.10)}
.search-form .grow{flex:1 1 250px}
.search-form .narrow{flex:0 1 128px}
.search-form .btn{height:42px}

.product-grid{display:grid;grid-template-columns:repeat(3,minmax(0,1fr));gap:18px;margin-top:18px}
.product-grid .empty{grid-column:1/-1;padding:26px;border:1px dashed var(--line-strong);border-radius:var(--radius);
  color:var(--muted);text-align:center;font-size:13px}
.product-card{overflow:hidden;border:1px solid var(--line);border-radius:var(--radius);background:#fff;
  transition:transform .18s,box-shadow .18s,border-color .18s}
.product-card:hover{transform:translateY(-3px);border-color:#d7e2de;box-shadow:var(--shadow-md)}
.thumb{position:relative;aspect-ratio:4/3;display:grid;place-items:center;font-size:62px;overflow:hidden}
.thumb::after{content:"";position:absolute;right:-24%;bottom:-34%;width:78%;height:90%;border-radius:50%;
  background:rgba(255,255,255,.38);filter:blur(2px)}
.thumb .emoji{position:relative;z-index:1;filter:drop-shadow(0 8px 12px rgba(20,40,34,.16))}
.grad-1{background:linear-gradient(140deg,#e8eef7 0%,#d3dfef 100%)}
.grad-2{background:linear-gradient(140deg,#f5ece1 0%,#ecd9c2 100%)}
.grad-3{background:linear-gradient(140deg,#e6f1ec 0%,#cfe5dc 100%)}
.grad-4{background:linear-gradient(140deg,#f3eaf0 0%,#e5d3df 100%)}
.grad-5{background:linear-gradient(140deg,#eef0e4 0%,#dde3c8 100%)}
.grad-6{background:linear-gradient(140deg,#f1eaea 0%,#e3cfcf 100%)}
.cond-badge{position:absolute;top:10px;left:10px;z-index:2;padding:3px 9px;border-radius:7px;
  background:rgba(255,255,255,.92);color:var(--ink-2);font-size:11px;font-weight:600;backdrop-filter:blur(4px)}
.soldout-badge{position:absolute;top:10px;right:10px;z-index:2;padding:3px 9px;border-radius:7px;
  background:rgba(23,33,31,.78);color:#fff;font-size:11px;font-weight:700;letter-spacing:.4px}
.product-body{padding:14px 16px 15px}
.product-name{display:-webkit-box;height:42px;overflow:hidden;font-size:14px;font-weight:600;line-height:1.5;
  -webkit-line-clamp:2;-webkit-box-orient:vertical}
.product-price-row{display:flex;align-items:baseline;gap:8px;margin-top:9px}
.price{color:var(--price);font-size:19px;font-weight:800;letter-spacing:.2px}
.price .sym{margin-right:1px;font-size:13px;font-weight:700}
.stock{font-size:11.5px;color:var(--muted)}
.product-meta{margin-top:6px;font-size:11.5px;color:var(--muted)}
.product-foot{display:flex;align-items:center;justify-content:space-between;gap:8px;margin-top:12px;
  padding-top:12px;border-top:1px dashed var(--line);flex-wrap:wrap}
.score-pill{display:inline-flex;align-items:center;gap:5px;padding:3px 9px;border-radius:999px;
  background:var(--primary-soft);color:var(--primary-dark);font-size:11.5px;font-weight:700}
.card-actions{display:flex;gap:8px;margin-left:auto}

.chat-layout{display:grid;grid-template-columns:300px minmax(0,1fr);gap:20px;align-items:start}
.conv-list{list-style:none;margin:10px 0 0;padding:0;display:flex;flex-direction:column;gap:7px;
  max-height:520px;overflow:auto}
.conv-item{padding:11px 12px;border:1px solid var(--line);border-radius:11px;background:#f7f9f8;cursor:pointer;
  transition:border-color .15s,background .15s}
.conv-item:hover{border-color:var(--line-strong);background:#fff}
.conv-item.active{border-color:rgba(17,104,90,.42);background:var(--primary-soft)}
.conv-title{font-size:13px;font-weight:700;color:var(--ink)}
.conv-sub{font-size:11.5px;color:var(--muted);margin-top:3px;line-height:1.5}
.conv-list .empty{color:var(--muted);text-align:center;padding:16px 0;font-size:12.5px}
.msg-pane{display:flex;flex-direction:column;min-height:560px}
.msg-head{display:flex;align-items:baseline;justify-content:space-between;gap:12px;
  padding-bottom:12px;border-bottom:1px solid var(--line)}
.msg-list{flex:1;display:flex;flex-direction:column;gap:10px;padding:16px 4px;overflow:auto;max-height:440px}
.msg-list .empty{color:var(--muted);text-align:center;font-size:12.5px;margin:auto}
.msg-row{display:flex;flex-direction:column;gap:4px;align-items:flex-start;max-width:78%}
.msg-row.mine{align-self:flex-end;align-items:flex-end}
.bubble{padding:9px 13px;border-radius:12px;font-size:13.5px;line-height:1.6;white-space:pre-wrap;word-break:break-word;
  background:#f1f4f3;color:var(--ink);border:1px solid var(--line)}
.msg-row.mine .bubble{background:var(--primary);color:#fff;border-color:var(--primary)}
.msg-meta{font-size:11px;color:var(--muted)}
.composer{display:flex;gap:10px;padding-top:12px;border-top:1px solid var(--line)}
.composer input{flex:1;min-width:0;height:44px;padding:0 14px;border-radius:11px;border:1px solid var(--line-strong);
  background:#fff;color:var(--ink);font:inherit;font-size:13.5px;outline:none;transition:border-color .15s,box-shadow .15s}
.composer input:focus{border-color:var(--primary);box-shadow:0 0 0 3px rgba(17,104,90,.10)}
.escrow-line{display:flex;align-items:center;justify-content:space-between;gap:12px;
  padding:12px 14px;border-radius:11px;background:var(--primary-soft);color:var(--primary-dark);
  font-size:13px;font-weight:700}

@media(max-width:1080px){
  .product-grid{grid-template-columns:repeat(2,minmax(0,1fr))}
  .workbench{grid-template-columns:1fr}
  .chat-layout{grid-template-columns:1fr}
}
@media(max-width:820px){
  .product-grid{grid-template-columns:1fr}
  .header-inner{gap:12px;padding:0 16px}
  .who{display:none}
  .nav-link{padding:7px 9px;font-size:12.5px}
  .page{padding:18px 16px 48px}
  .row,.row3{grid-template-columns:1fr}
}

/* 订单 / 预约 / 退货卡片 */
.orders-head{display:flex;align-items:flex-end;justify-content:space-between;gap:20px;margin-bottom:16px;flex-wrap:wrap}
.orders-head .page-title{font-size:26px}
.orders-head p{margin-top:7px;font-size:13px;color:var(--muted)}
.order-tabs{display:flex;gap:28px;margin-bottom:20px;padding:0 4px;border-bottom:1px solid var(--line);overflow:auto}
.order-tab{position:relative;display:flex;align-items:center;gap:6px;padding:13px 2px 14px;
  color:var(--muted);font-size:14px;cursor:pointer;white-space:nowrap}
.order-tab:hover{color:var(--ink-2)}
.order-tab.active{color:var(--ink);font-weight:700}
.order-tab.active::after{content:"";position:absolute;left:0;right:0;bottom:-1px;height:2.5px;
  border-radius:2px;background:var(--primary)}
.tab-count{min-width:18px;height:18px;padding:0 5px;display:grid;place-items:center;border-radius:999px;
  background:#edf1f0;color:var(--muted);font-size:10.5px;font-weight:700}
.order-tab.active .tab-count{background:var(--primary-soft);color:var(--primary-dark)}
.order-card{overflow:hidden;margin-bottom:16px;border:1px solid var(--line);border-radius:var(--radius);
  background:#fff;box-shadow:var(--shadow-sm)}
.order-card-head{display:flex;align-items:center;justify-content:space-between;gap:16px;
  padding:12px 20px;border-bottom:1px solid var(--line);background:#fafbfb;font-size:12.5px;color:var(--muted)}
.order-head-left{display:flex;align-items:center;gap:18px;flex-wrap:wrap}
.order-no{color:var(--ink-2);font-weight:600;letter-spacing:.2px}
.status{display:inline-flex;align-items:center;gap:6px;padding:4px 10px;border-radius:999px;
  font-size:12px;font-weight:700;white-space:nowrap}
.status::before{content:"";width:6px;height:6px;border-radius:50%;background:currentColor}
.status-info{background:#e9f1fb;color:#2d6cb5}
.status-warn{background:var(--accent-soft);color:#b26a15}
.status-ship{background:var(--primary-soft);color:var(--primary-dark)}
.status-done{background:#eef1f0;color:#6c7976}
.status-bad{background:#fbeeeb;color:#a83a2b}
.order-card-body{display:flex;align-items:center;gap:22px;padding:18px 20px;flex-wrap:wrap}
.order-product{display:flex;align-items:center;gap:15px;flex:1;min-width:240px}
.thumb-sm{position:relative;flex:none;width:92px;height:76px;display:grid;place-items:center;
  border-radius:11px;font-size:32px;overflow:hidden}
.thumb-sm::after{content:"";position:absolute;right:-22%;bottom:-30%;width:76%;height:86%;
  border-radius:50%;background:rgba(255,255,255,.4)}
.thumb-sm span{position:relative;z-index:1}
.op-info{min-width:0}
.op-info h3{overflow:hidden;font-size:14.5px;font-weight:700;white-space:nowrap;text-overflow:ellipsis}
.op-spec{margin-top:5px;font-size:12.5px;color:var(--muted);line-height:1.5}
.op-seller{margin-top:3px;font-size:12px;color:var(--muted)}
.op-seller b{color:var(--ink-2);font-weight:600}
.order-amount{flex:none;width:150px;text-align:right}
.amount-label{display:block;font-size:12px;color:var(--muted)}
.amount{display:block;margin-top:3px;color:var(--ink);font-size:20px;font-weight:800;letter-spacing:.2px}
.amount .sym{margin-right:1px;font-size:13px}
.amount-note{display:block;margin-top:2px;font-size:11px;color:var(--muted)}
.order-actions{flex:none;width:170px;display:flex;flex-direction:column;align-items:stretch;gap:8px}
.order-card-foot{display:flex;align-items:center;justify-content:space-between;gap:18px;
  padding:11px 20px;border-top:1px dashed var(--line);background:#fdfefe;font-size:12px;color:var(--muted)}
.hint.warn{color:#a8641a}
.hint.info{color:#35699f}
/* 卡片底部的倒计时：等宽数字逐秒跳动，临近/超过截止时间时变红 */
.countdown{color:inherit;font-variant-numeric:tabular-nums;letter-spacing:.3px;font-weight:800}
.countdown.due{color:#b3261e}
.hint.expired{color:#b3261e}
.empty-card{padding:44px;border:1px dashed var(--line-strong);border-radius:var(--radius);
  color:var(--muted);text-align:center;font-size:13px;background:#fff}
.summary-strip{display:grid;grid-template-columns:repeat(auto-fit,minmax(190px,1fr));gap:14px;margin-bottom:20px}
.summary-tile{padding:16px 18px;border:1px solid var(--line);border-radius:var(--radius);
  background:#fff;box-shadow:var(--shadow-sm)}
.summary-tile span{display:block;font-size:12px;color:var(--muted)}
.summary-tile b{display:block;margin-top:6px;font-size:22px;font-weight:800;color:var(--ink)}
.summary-tile.primary{background:var(--primary-soft);border-color:rgba(17,104,90,.24)}
.summary-tile.primary b{color:var(--primary-dark)}
.op-shell{max-width:640px;margin:24px auto}
.op-fields .field{display:block;font-size:12.5px;color:var(--muted);margin-bottom:14px}
.op-fields input,.op-fields select,.op-fields textarea{display:block;width:100%;margin-top:6px;
  height:44px;padding:0 12px;border-radius:10px;border:1px solid var(--line-strong);background:#fff;
  color:var(--ink);font:inherit;font-size:13.5px;outline:none;transition:border-color .15s,box-shadow .15s}
.op-fields textarea{height:auto;min-height:96px;padding:10px 12px;resize:vertical}
.op-fields input:focus,.op-fields select:focus,.op-fields textarea:focus{
  border-color:var(--primary);box-shadow:0 0 0 3px rgba(17,104,90,.10)}
.op-actions{display:flex;gap:10px;margin-top:20px}
.op-actions .btn{flex:1}

@media(max-width:820px){
  .order-card-body{gap:14px}
  .order-amount{width:100%;text-align:left}
  .order-actions{width:100%;flex-direction:row}
  .order-actions .btn{flex:1}
  .order-card-head{align-items:flex-start;flex-direction:column;gap:8px}
}
)CSS";
    return css;
}

const std::string& appJs() {
    static const std::string js = R"JS(
const ERROR_NAMES = {
  0: 'Ok', 1: 'InvalidArg', 2: 'Unauthorized', 3: 'Forbidden',
  4: 'NotFound', 5: 'InvalidState', 6: 'VersionConflict', 7: 'OutOfStock',
  8: 'DuplicateReservation', 9: 'Locked', 10: 'LimitExceeded', 11: 'Expired',
  12: 'InsufficientBalance'
};
const ROLE_BITS = { all: 7, shop: 3, buyer: 1, seller: 2, admin: 4 };

function el(id) { return document.getElementById(id); }
function val(id) { const node = el(id); return node ? String(node.value) : ''; }
function num(id) { return Number(val(id)); }

function roleName(role) {
  if (role === 4) return '管理员';
  const parts = [];
  if (role & 1) parts.push('买家');
  if (role & 2) parts.push('卖家');
  return parts.length ? parts.join(' + ') : '未知角色';
}

function describe(data) {
  if (data && data.ok) return '✓ ok';
  const code = data && data.code !== undefined ? (ERROR_NAMES[data.code] || data.code) : '?';
  return '✗ ' + (data && data.msg ? data.msg : '请求失败') + '  [Err::' + code + ']';
}

function show(target, kind, text) {
  const node = typeof target === 'string' ? el(target) : target;
  if (!node) return;
  node.hidden = false;
  node.className = 'result ' + kind;
  node.textContent = text;
}

async function getJson(path) {
  const response = await fetch(path, { cache: 'no-store' });
  return response.json();
}

async function post(path, payload) {
  const response = await fetch(path, {
    method: 'POST',
    headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify(payload || {})
  });
  return response.json();
}

async function loadMe() {
  try {
    const data = await getJson('/api/me');
    return data.ok ? data : null;
  } catch (error) {
    return null;
  }
}

function fmtTime(ms) {
  if (!ms) return '—';
  const d = new Date(Number(ms));
  const p = (n) => String(n).padStart(2, '0');
  return (d.getMonth() + 1) + '-' + p(d.getDate()) + ' ' + p(d.getHours()) + ':' + p(d.getMinutes());
}

/* ---- 卡片倒计时：告知还有多久可以确认 / 付款 / 发货 / 退货 ---- */
const MINUTE_MS = 60 * 1000;
const HOUR_MS = 60 * MINUTE_MS;
const DAY_MS = 24 * HOUR_MS;

// 截止时间 = 状态流转时间戳 + 时限；时间戳缺失（0）时返回 0，表示该状态没有倒计时
function deadlineAfter(stamp, span) {
  const base = Number(stamp) || 0;
  return base > 0 ? base + span : 0;
}

// 剩余毫秒 -> 「1 天 02:03:04」；不足一天时显示 HH:MM:SS
function fmtRemain(ms) {
  const total = Math.max(0, Math.floor(Number(ms) / 1000));
  const days = Math.floor(total / 86400);
  const hours = Math.floor((total % 86400) / 3600);
  const mins = Math.floor((total % 3600) / 60);
  const secs = total % 60;
  const pad = (n) => String(n).padStart(2, '0');
  return (days > 0 ? days + ' 天 ' : '') + pad(hours) + ':' + pad(mins) + ':' + pad(secs);
}

// 页面上所有倒计时共用一个每秒 ticker；卡片重绘后自动丢弃已脱离 DOM 的节点
const countdownNodes = new Set();
let countdownTimer = null;

function tickCountdowns() {
  const now = Date.now();
  countdownNodes.forEach((node) => {
    if (!node.isConnected) { countdownNodes.delete(node); return; }
    const remain = Number(node.dataset.deadline || 0) - now;
    node.textContent = fmtRemain(remain);
    node.classList.toggle('due', remain <= 10 * MINUTE_MS);
    const hint = node.closest('.hint');
    if (hint) hint.classList.toggle('expired', remain <= 0);
  });
  if (!countdownNodes.size) {
    clearInterval(countdownTimer);
    countdownTimer = null;
  }
}

function mountCountdown(node, deadline) {
  const remain = Number(deadline) - Date.now();
  node.dataset.deadline = String(deadline);
  node.textContent = fmtRemain(remain);
  node.classList.toggle('due', remain <= 10 * MINUTE_MS);
  countdownNodes.add(node);
  if (!countdownTimer) countdownTimer = setInterval(tickCountdowns, 1000);
}

function applyMe(me) {
  if (!me) return;
  const who = el('who');
  if (who) {
    who.textContent = '#' + me.id + ' ' + me.username + ' · ' + roleName(me.role)
      + ' · ¥' + Number(me.balance || 0).toFixed(2);
  }
  const logout = el('logoutBtn');
  if (logout) logout.hidden = false;
  document.querySelectorAll('[data-role]').forEach((node) => {
    const need = ROLE_BITS[node.dataset.role] || 0;
    node.hidden = (me.role & need) === 0;
  });
}

async function bootNav() {
  const me = await loadMe();
  if (!me) {
    location.href = '/';
    return null;
  }
  applyMe(me);
  const logout = el('logoutBtn');
  if (logout) {
    logout.addEventListener('click', async () => {
      try { await post('/api/logout', {}); } catch (error) { /* ignore */ }
      location.href = '/';
    });
  }
  return me;
}

async function refreshMe() {
  const me = await loadMe();
  if (me) applyMe(me);
  return me;
}

window.addEventListener('focus', refreshMe);
document.addEventListener('visibilitychange', () => { if (!document.hidden) refreshMe(); });

function renderRows(id, items, toLine) {
  const host = el(id);
  if (!host) return;
  host.innerHTML = '';
  if (!items || !items.length) {
    const li = document.createElement('li');
    li.className = 'empty';
    li.textContent = '暂无数据';
    host.appendChild(li);
    return;
  }
  for (const item of items) {
    const li = document.createElement('li');
    for (const part of toLine(item)) {
      if (typeof part === 'string') {
        li.appendChild(document.createTextNode(part));
      } else {
        const tag = document.createElement('span');
        tag.className = 'tag ' + (part.kind || '');
        tag.textContent = part.text;
        li.appendChild(tag);
      }
    }
    host.appendChild(li);
  }
}

const GRADS = ['grad-1', 'grad-2', 'grad-3', 'grad-4', 'grad-5', 'grad-6'];

function gradFor(id) {
  return GRADS[Math.abs(Number(id) || 0) % GRADS.length];
}

function emojiFor(category) {
  const map = [['数码', '⌨️'], ['键盘', '⌨️'], ['鼠标', '🖱️'], ['图书', '📚'],
               ['教材', '📚'], ['家居', '🛋️'], ['家具', '🪑'], ['运动', '🏀'],
               ['户外', '🏕️'], ['服饰', '👟'], ['鞋', '👟'], ['配件', '🎧']];
  for (const pair of map) {
    if (category && category.includes(pair[0])) return pair[1];
  }
  return '📦';
}

function openOp(op, id, version) {
  let url = '/op?op=' + encodeURIComponent(op) + '&id=' + encodeURIComponent(id || 0);
  if (version !== undefined && version !== null) url += '&v=' + encodeURIComponent(version);
  location.href = url;
}

function makeCard(opts) {
  const card = document.createElement('article');
  card.className = 'order-card';

  const head = document.createElement('div');
  head.className = 'order-card-head';
  const left = document.createElement('div');
  left.className = 'order-head-left';
  (opts.head || []).forEach((text, index) => {
    const span = document.createElement('span');
    if (index > 0) span.className = 'order-no';
    span.textContent = text;
    left.appendChild(span);
  });
  const status = document.createElement('span');
  status.className = 'status ' + (opts.statusKind || 'status-info');
  status.textContent = opts.status || '';
  head.append(left, status);

  const body = document.createElement('div');
  body.className = 'order-card-body';

  const product = document.createElement('div');
  product.className = 'order-product';
  const thumb = document.createElement('div');
  thumb.className = 'thumb-sm ' + (opts.grad || 'grad-1');
  const emoji = document.createElement('span');
  emoji.textContent = opts.emoji || '📦';
  thumb.appendChild(emoji);
  const info = document.createElement('div');
  info.className = 'op-info';
  const title = document.createElement('h3');
  title.textContent = opts.title || '(无标题)';
  info.appendChild(title);
  (opts.info || []).forEach((line) => {
    const p = document.createElement('p');
    p.className = line.bold ? 'op-seller' : 'op-spec';
    p.textContent = line.text || '';
    info.appendChild(p);
  });
  product.append(thumb, info);

  const amount = document.createElement('div');
  amount.className = 'order-amount';
  const label = document.createElement('span');
  label.className = 'amount-label';
  label.textContent = opts.amountLabel || '金额';
  const value = document.createElement('span');
  value.className = 'amount';
  const sym = document.createElement('span');
  sym.className = 'sym';
  sym.textContent = '¥';
  value.append(sym, document.createTextNode(Number(opts.amount || 0).toFixed(2)));
  amount.append(label, value);
  if (opts.amountNote) {
    const note = document.createElement('span');
    note.className = 'amount-note';
    note.textContent = opts.amountNote;
    amount.appendChild(note);
  }

  const actions = document.createElement('div');
  actions.className = 'order-actions';
  (opts.actions || []).forEach((action) => {
    const btn = document.createElement('button');
    btn.type = 'button';
    btn.className = 'btn ' + (action.kind || 'btn-outline') + ' btn-sm';
    btn.textContent = action.text;
    if (action.disabled) btn.disabled = true;
    else btn.addEventListener('click', action.run);
    actions.appendChild(btn);
  });

  body.append(product, amount, actions);
  card.append(head, body);

  if (opts.foot) {
    const foot = document.createElement('div');
    foot.className = 'order-card-foot';
    const hint = document.createElement('span');
    hint.className = 'hint ' + (opts.footKind || '');
    const footText = String(opts.foot);
    // foot 里的 {time} 占位符会被替换成逐秒更新的剩余时间
    if (opts.deadline && footText.indexOf('{time}') >= 0) {
      const parts = footText.split('{time}');
      const countdown = document.createElement('b');
      countdown.className = 'countdown';
      hint.appendChild(document.createTextNode(parts[0]));
      hint.appendChild(countdown);
      if (parts[1]) hint.appendChild(document.createTextNode(parts[1]));
      hint.title = '截止时间：' + fmtTime(opts.deadline);
      mountCountdown(countdown, Number(opts.deadline));
    } else {
      // 时间戳缺失（例如历史数据）时不留裸露的占位符
      hint.textContent = footText.split('{time}').join('—');
    }
    foot.appendChild(hint);
    card.appendChild(foot);
  }
  return card;
}
)JS";
    return js;
}

std::string headerHtml(const std::string& active) {
    auto link = [&active](const std::string& key, const std::string& href,
                          const std::string& label, const std::string& role) {
        std::string html = "<a class=\"nav-link" + std::string(key == active ? " active" : "") +
                           "\" data-role=\"" + role + "\" href=\"" + href + "\">" + label + "</a>";
        return html;
    };
    return "<header class=\"site-header\"><div class=\"header-inner\">"
           "<a class=\"logo\" href=\"/products\"><span class=\"logo-mark\">↻</span><span>流转二手</span></a>"
           "<nav class=\"nav\">" +
           link("products", "/products", "商品", "all") +
           link("messages", "/messages", "消息", "shop") +
           link("orders", "/orders", "我的订单", "buyer") +
           link("seller", "/seller", "卖家中心", "seller") +
           link("admin", "/admin", "管理后台", "admin") +
           link("account", "/account", "测试准备", "all") +
           link("help", "/help", "帮助", "all") +
           "</nav>"
           "<div class=\"header-actions\">"
           "<div class=\"user-menu\"><span class=\"avatar\">二</span>"
           "<span id=\"who\" class=\"who\">未登录</span></div>"
           "<button type=\"button\" id=\"logoutBtn\" class=\"btn btn-outline btn-sm\" hidden>退出登录</button>"
           "</div></div></header>";
}

std::string pageHtml(const std::string& title, const std::string& active,
                     const std::string& body, const std::string& script) {
    return "<!DOCTYPE html><html lang=\"zh-CN\"><head><meta charset=\"utf-8\">"
           "<meta name=\"viewport\" content=\"width=device-width, initial-scale=1\">"
           "<title>" + title + " · 流转二手</title>"
           "<link rel=\"stylesheet\" href=\"/assets/app.css\"></head><body>" +
           headerHtml(active) +
           "<main class=\"page\">" + body + "</main>"
           "<script src=\"/assets/app.js\"></script><script>" + script + "</script>"
           "</body></html>";
}

long long toMillis(Clock::TimePoint point) {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               point.time_since_epoch()).count();
}

void serveOne(WebUI& ui, SOCKET client) {
    HttpRequest request = readRequest(client);
    if (!request.valid) return;

    std::string path = request.target;
    size_t query = path.find('?');
    if (query != std::string::npos) path.resize(query);


    // 由于 OpenAPI 要求的是公开的接口，所以这里不做身份认证 <114514>
    if (request.method == "GET" &&
        path == "/v1/ready") {

        sendAll(client, ui.readyResponse());

        return;
    }
    // 身份只从会话 Cookie 推导，前端传的 id 一概不信
    const long long accountId = ui.sessionAccount(request.cookie);

    std::string response;
    std::string logExtra;

    const char* jsonType = "application/json; charset=utf-8";

    if (request.method == "GET" && (path == "/" || path == "/index.html")) {
        response = httpResponse(200, "OK", "text/html; charset=utf-8", ui.registrationPage());
    } else if (request.method == "GET" && path == "/products") {
        response = httpResponse(200, "OK", "text/html; charset=utf-8", ui.productPage());
    } else if (request.method == "GET" && path == "/orders") {
        response = httpResponse(200, "OK", "text/html; charset=utf-8", ui.ordersPage());
    } else if (request.method == "GET" && path == "/seller") {
        response = httpResponse(200, "OK", "text/html; charset=utf-8", ui.sellerPage());
    } else if (request.method == "GET" && path == "/admin") {
        response = httpResponse(200, "OK", "text/html; charset=utf-8", ui.adminPage());
    } else if (request.method == "GET" && path == "/messages") {
        response = httpResponse(200, "OK", "text/html; charset=utf-8", ui.messagesPage());
    } else if (request.method == "GET" && path == "/account") {
        response = httpResponse(200, "OK", "text/html; charset=utf-8", ui.accountPage());
    } else if (request.method == "GET" && path == "/op") {
        response = httpResponse(200, "OK", "text/html; charset=utf-8", ui.opPage());
    } else if (request.method == "GET" && path == "/help") {
        // 静态帮助页：不读 Cookie、不调 Service，未登录也能看
        response = httpResponse(200, "OK", "text/html; charset=utf-8", ui.helpPage());
    } else if (request.method == "GET" && path == "/assets/app.css") {
        response = httpResponse(200, "OK", "text/css; charset=utf-8", appCss());
    } else if (request.method == "GET" && path == "/assets/app.js") {
        response = httpResponse(200, "OK", "application/javascript; charset=utf-8", appJs());
    } else if (request.method == "GET" && path == "/api/me") {
        response = httpResponse(200, "OK", jsonType, ui.meJson(request.cookie));
    } else if (request.method == "GET" && path == "/api/users") {
        response = httpResponse(200, "OK", jsonType, ui.registeredUsersJson(accountId));
    } else if (request.method == "GET" && path == "/api/products") {
        response = httpResponse(200, "OK", jsonType, ui.productsJson(accountId));
    } else if (request.method == "GET" && path == "/api/reviews") {
        response = httpResponse(200, "OK", jsonType, ui.reviewsJson(accountId));
    } else if (request.method == "GET" && path == "/api/reservations") {
        response = httpResponse(200, "OK", jsonType, ui.reservationsJson(accountId));
    } else if (request.method == "GET" && path == "/api/orders") {
        response = httpResponse(200, "OK", jsonType, ui.ordersJson(accountId));
    } else if (request.method == "GET" && path == "/api/returns") {
        response = httpResponse(200, "OK", jsonType, ui.returnsJson(accountId));
    } else if (request.method == "GET" && path == "/api/escrow") {
        response = httpResponse(200, "OK", jsonType, ui.escrowJson(accountId));
    } else if (request.method == "GET" && path == "/api/notifications") {
        response = httpResponse(200, "OK", jsonType, ui.notificationsJson(accountId));
    } else if (request.method == "GET" && path == "/api/audit") {
        response = httpResponse(200, "OK", jsonType, ui.auditJson(accountId));
    } else if (request.method == "GET" && path == "/api/tickets") {
        response = httpResponse(200, "OK", jsonType, ui.ticketsJson(accountId));
    } else if (request.method == "GET" && path == "/api/score-config") {
        response = httpResponse(200, "OK", jsonType, ui.scoreConfigJson());
    } else if (request.method == "GET" && path == "/api/moderation/conversation") {
        const auto params = parseQuery(request.target);
        const auto it = params.find("ticketId");
        double ticketIdValue = 0;
        long long ticketId = 0;
        const bool valid = it != params.end() &&
                           parseNumber(it->second, ticketIdValue) &&
                           checkedLongLong(ticketIdValue, ticketId);
        const std::string json = valid
            ? ui.moderationConversationJson(ticketId, accountId)
            : errorJson("invalid ticketId", static_cast<int>(Err::InvalidArg));
        response = httpResponse(200, "OK", jsonType, json);
        logExtra = "  " + json;
    } else if (request.method == "GET" && path == "/api/search") {
        std::string json;
        if (accountId == 0) {
            json = errorJson("请先登录", static_cast<int>(Err::Unauthorized));
        } else {
            SearchQuery query;
            json = parseSearchQuery(request.target, query)
                ? ui.searchJson(query, accountId)
                : errorJson("invalid price range", static_cast<int>(Err::InvalidArg));
        }
        response = httpResponse(200, "OK", jsonType, json);
        logExtra = "  " + json;
    } else if (request.method == "GET" && path == "/api/conversations") {
        const std::string json = ui.conversationsJson(accountId);
        response = httpResponse(200, "OK", jsonType, json);
        logExtra = "  " + json;
    } else if (request.method == "GET" && path == "/api/messages") {
        const auto params = parseQuery(request.target);
        const auto it = params.find("conversationId");
        double conversationIdValue = 0;
        long long conversationId = 0;
        const bool valid = it != params.end() &&
                           parseNumber(it->second, conversationIdValue) &&
                           checkedLongLong(conversationIdValue, conversationId);
        const std::string json = valid
            ? ui.messagesJson(conversationId, accountId)
            : errorJson("invalid conversationId", static_cast<int>(Err::InvalidArg));
        response = httpResponse(200, "OK", jsonType, json);
        logExtra = "  " + json;
    } else if (request.method == "POST" && path == "/api/conversations") {
        const std::string json = ui.handleOpenConversation(request.body, accountId);
        response = httpResponse(200, "OK", jsonType, json);
        logExtra = "  " + json;
    } else if (request.method == "POST" && path == "/api/messages") {
        const std::string json = ui.handleSendMessage(request.body, accountId);
        response = httpResponse(200, "OK", jsonType, json);
        logExtra = "  " + json;
    } else if (request.method == "POST" && path == "/api/register") {
        WebReply reply = ui.handleRegister(request.body);
        response = httpResponse(200, "OK", jsonType, reply.json, reply.setCookie);
        logExtra = "  " + reply.json;
    } else if (request.method == "POST" && path == "/api/login") {
        WebReply reply = ui.handleLogin(request.body);
        response = httpResponse(200, "OK", jsonType, reply.json, reply.setCookie);
        logExtra = "  " + reply.json;
    } else if (request.method == "POST" && path == "/api/logout") {
        WebReply reply = ui.handleLogout(request.cookie);
        response = httpResponse(200, "OK", jsonType, reply.json, reply.setCookie);
        logExtra = "  " + reply.json;
    } else if (request.method == "POST" && path == "/api/dev/account") {
        std::string json = ui.handleCreateAccount(request.body, accountId);
        response = httpResponse(200, "OK", jsonType, json);
        logExtra = "  " + json;
    } else if (request.method == "POST" && path == "/api/account/recharge") {
        std::string json = ui.handleRecharge(request.body, accountId);
        response = httpResponse(200, "OK", jsonType, json);
        logExtra = "  " + json;
    } else if (request.method == "POST" && path == "/api/products") {
        std::string json = ui.handleAddProduct(accountId);
        response = httpResponse(200, "OK", jsonType, json);
        logExtra = "  " + json;
    } else if (request.method == "POST" && path == "/api/products/draft") {
        std::string json = ui.handleSaveDraft(request.body, accountId);
        response = httpResponse(200, "OK", jsonType, json);
        logExtra = "  " + json;
    } else if (request.method == "POST" && path == "/api/products/submit") {
        std::string json = ui.handleSubmitReview(request.body, accountId);
        response = httpResponse(200, "OK", jsonType, json);
        logExtra = "  " + json;
    } else if (request.method == "POST" && path == "/api/products/modify") {
        std::string json = ui.handleSubmitModification(request.body, accountId);
        response = httpResponse(200, "OK", jsonType, json);
        logExtra = "  " + json;
    } else if (request.method == "POST" && path == "/api/review") {
        std::string json = ui.handleReview(request.body, accountId);
        response = httpResponse(200, "OK", jsonType, json);
        logExtra = "  " + json;
    } else if (request.method == "POST" && path == "/api/products/remove") {
        std::string json = ui.handleRemoveFromShelf(request.body, accountId);
        response = httpResponse(200, "OK", jsonType, json);
        logExtra = "  " + json;
    } else if (request.method == "POST" && path == "/api/products/hide") {
        std::string json = ui.handleHideProduct(request.body, accountId);
        response = httpResponse(200, "OK", jsonType, json);
        logExtra = "  " + json;
    } else if (request.method == "POST" && path == "/api/products/restore") {
        std::string json = ui.handleRestoreProduct(request.body, accountId);
        response = httpResponse(200, "OK", jsonType, json);
        logExtra = "  " + json;
    } else if (request.method == "POST" && path == "/api/reservations") {
        std::string json = ui.handleReserve(request.body, accountId);
        response = httpResponse(200, "OK", jsonType, json);
        logExtra = "  " + json;
    } else if (request.method == "POST" && path == "/api/reservations/cancel") {
        std::string json = ui.handleCancelReservation(request.body, accountId);
        response = httpResponse(200, "OK", jsonType, json);
        logExtra = "  " + json;
    } else if (request.method == "POST" && path == "/api/reservations/confirm") {
        std::string json = ui.handleConfirmReservation(request.body, accountId);
        response = httpResponse(200, "OK", jsonType, json);
        logExtra = "  " + json;
    } else if (request.method == "POST" && path == "/api/reservations/buy") {
        std::string json = ui.handleBuy(request.body, accountId);
        response = httpResponse(200, "OK", jsonType, json);
        logExtra = "  " + json;
    } else if (request.method == "POST" && path == "/api/orders/ship") {
        std::string json = ui.handleShip(request.body, accountId);
        response = httpResponse(200, "OK", jsonType, json);
        logExtra = "  " + json;
    } else if (request.method == "POST" && path == "/api/orders/receipt") {
        std::string json = ui.handleConfirmReceipt(request.body, accountId);
        response = httpResponse(200, "OK", jsonType, json);
        logExtra = "  " + json;
    } else if (request.method == "POST" && path == "/api/admin/orders/resolve") {
        std::string json = ui.handleResolveOrder(request.body, accountId);
        response = httpResponse(200, "OK", jsonType, json);
        logExtra = "  " + json;
    } else if (request.method == "POST" && path == "/api/returns") {
        std::string json = ui.handleReturnApply(request.body, accountId);
        response = httpResponse(200, "OK", jsonType, json);
        logExtra = "  " + json;
    } else if (request.method == "POST" && path == "/api/returns/review") {
        std::string json = ui.handleReturnReview(request.body, accountId);
        response = httpResponse(200, "OK", jsonType, json);
        logExtra = "  " + json;
    } else if (request.method == "POST" && path == "/api/returns/delivered") {
        std::string json = ui.handleReturnDelivered(request.body, accountId);
        response = httpResponse(200, "OK", jsonType, json);
        logExtra = "  " + json;
    } else if (request.method == "POST" && path == "/api/returns/arrival") {
        std::string json = ui.handleReturnArrival(request.body, accountId);
        response = httpResponse(200, "OK", jsonType, json);
        logExtra = "  " + json;
    } else if (request.method == "POST" && path == "/api/returns/received") {
        std::string json = ui.handleReturnReceived(request.body, accountId);
        response = httpResponse(200, "OK", jsonType, json);
        logExtra = "  " + json;
    } else if (request.method == "POST" && path == "/api/ratings") {
        std::string json = ui.handleRate(request.body, accountId);
        response = httpResponse(200, "OK", jsonType, json);
        logExtra = "  " + json;
    } else if (request.method == "POST" && path == "/api/views") {
        std::string json = ui.handleView(request.body, accountId);
        response = httpResponse(200, "OK", jsonType, json);
        logExtra = "  " + json;
    } else if (request.method == "POST" && path == "/api/score-config") {
        std::string json = ui.handleSetScoreConfig(request.body, accountId);
        response = httpResponse(200, "OK", jsonType, json);
        logExtra = "  " + json;
    } else if (request.method == "POST" && path == "/api/tickets") {
        std::string json = ui.handleCreateTicket(request.body, accountId);
        response = httpResponse(200, "OK", jsonType, json);
        logExtra = "  " + json;
    } else if (request.method == "POST" && path == "/api/tickets/close") {
        std::string json = ui.handleCloseTicket(request.body, accountId);
        response = httpResponse(200, "OK", jsonType, json);
        logExtra = "  " + json;
    } else if (request.method == "POST" && path == "/api/notifications/read") {
        std::string json = ui.handleMarkNotificationsRead(accountId);
        response = httpResponse(200, "OK", jsonType, json);
        logExtra = "  " + json;
    } else {
        response = httpResponse(404, "Not Found", jsonType,
                                "{\"ok\":false,\"msg\":\"not found\"}");
    }

    // 按 JSON 业务错误码修正 HTTP 状态（401/403/404/409/...）
    if (response.rfind("HTTP/1.1 200 OK", 0) == 0) {
        const size_t bodyPos = response.find("\r\n\r\n");
        if (bodyPos != std::string::npos) {
            const std::string body = response.substr(bodyPos + 4);
            const int status = statusForJson(body);
            if (status != 200)
                response = httpResponse(status, reasonForStatus(status), jsonType, body);
        }
    }

    std::cout << "[web] " << request.method << " " << path << logExtra << "\n";
    sendAll(client, response);
}

}  // namespace

// ---------- WebUI ----------

WebUI::WebUI(AuthService& authService, ProductService& productService,
             TradeService& tradeService, ReturnService& returnService,
             SearchService& searchService, RatingService& ratingService,
             ModerationService& moderationService,
             NotificationService& notificationService,
             MessageService& messageService,
             unsigned short listenPort, unsigned threadCount)
    : auth(authService), products(productService), trades(tradeService),
      returns(returnService), search(searchService), ratings(ratingService),
      moderation(moderationService), notifications(notificationService),
      messages(messageService),
      port(listenPort),
      demoMode_(std::getenv("OI_DEMO") != nullptr),
      secureCookie_(std::getenv("OI_HTTPS") != nullptr),
      pool(resolveThreadCount(threadCount), kMaxPending) {}

WebUI::~WebUI() {
    pool.stop();  // 幂等；先 join worker，避免它们访问已析构的 Store / UI 成员
}

void WebUI::run() {
    // 不开 std::unitbuf：每次 << 都 flush 会在多线程下既撕日志又拖慢压测。
    // 控制台本身按行刷新；重定向到文件时按块刷新，够用。
    WSADATA wsa{};
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
        std::cerr << "[web] WSAStartup failed\n";
        return;
    }

    SOCKET listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (listener == INVALID_SOCKET) {
        std::cerr << "[web] socket() failed: " << WSAGetLastError() << "\n";
        WSACleanup();
        return;
    }

    BOOL reuse = TRUE;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR,
               reinterpret_cast<const char*>(&reuse), sizeof(reuse));

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);  // 只监听本机
    address.sin_port = htons(port);

    if (::bind(listener, reinterpret_cast<sockaddr*>(&address), sizeof(address)) == SOCKET_ERROR) {
        std::cerr << "[web] bind() failed on port " << port
                  << " (port in use? try another one)\n";
        closesocket(listener);
        WSACleanup();
        return;
    }

    if (::listen(listener, kBacklog) == SOCKET_ERROR) {
        std::cerr << "[web] listen() failed: " << WSAGetLastError() << "\n";
        closesocket(listener);
        WSACleanup();
        return;
    }

    std::cout << "[web] registration test page: http://127.0.0.1:" << port << "/\n";
    std::cout << "[web] thread pool: logical_cores=" << std::thread::hardware_concurrency()
              << " w/c=" << kWaitComputeRatio
              << " threads=" << pool.size()
              << " queue_max=" << kMaxPending << "\n";
    std::cout << "[web] press Ctrl+C to stop\n";

    // 主线程只负责 accept + 入队；每个连接由一个 worker 同步处理。
    // 连接对象用 shared_ptr 管理：submit 失败或进程停止时，析构即 closesocket。
    for (;;) {
        SOCKET client = ::accept(listener, nullptr, nullptr);
        if (client == INVALID_SOCKET) continue;

        configureClientSocket(client);
        auto conn = std::make_shared<ClientConnection>(client);
        const bool queued = pool.submit([this, conn] {
            serveOne(*this, conn->socket);
        });
        if (!queued) {
            // 队列满：回 503 后让 conn 析构关闭连接
            static const char kBusy[] =
                "HTTP/1.1 503 Service Unavailable\r\n"
                "Content-Length: 0\r\n"
                "Connection: close\r\n\r\n";
            ::send(client, kBusy, sizeof(kBusy) - 1, 0);
        }
    }
}

std::string WebUI::registrationPage() const {
    return R"HTML(<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>注册测试 · 二手交易平台</title>
<style>
:root{
  --bg:#f3f5f4; --surface:#ffffff; --ink:#17211f; --ink-2:#3d4a47; --muted:#788683;
  --line:#e6ebe9; --line-strong:#d2dbd8; --primary:#11685a; --primary-dark:#0c5247;
  --primary-soft:#e7f2ef; --accent:#e2892f; --price:#c94f3d;
  --radius:14px;
  --shadow-sm:0 1px 2px rgba(16,35,30,.05),0 1px 3px rgba(16,35,30,.06);
  --shadow-md:0 8px 24px rgba(16,35,30,.09);
  font-family:"PingFang SC","Microsoft YaHei","Segoe UI",system-ui,-apple-system,sans-serif;
}
*{box-sizing:border-box}
[hidden]{display:none !important}
html,body{margin:0;padding:0;background:var(--bg);color:var(--ink);font-size:14px;line-height:1.5;-webkit-font-smoothing:antialiased}
h1,h2,h3,p{margin:0}
a{color:inherit;text-decoration:none}
button{font-family:inherit}
svg{display:block}

.btn{display:inline-flex;align-items:center;justify-content:center;gap:6px;height:44px;padding:0 18px;
     border:1px solid transparent;border-radius:10px;background:none;color:var(--ink-2);
     font-size:14px;font-weight:600;cursor:pointer;transition:background .15s,border-color .15s,color .15s,box-shadow .15s}
.btn-primary{background:var(--primary);color:#fff;box-shadow:0 6px 14px rgba(17,104,90,.18)}
.btn-primary:hover{background:var(--primary-dark)}
.btn-outline{background:#fff;border-color:var(--line-strong);color:var(--ink-2)}
.btn-outline:hover{border-color:var(--primary);color:var(--primary)}
.btn-ghost{background:transparent;color:var(--muted)}
.btn-ghost:hover{background:#f0f3f2;color:var(--ink-2)}
.btn-sm{height:36px;padding:0 14px;font-size:13px;border-radius:9px}
.btn-block{width:100%}
.btn:disabled{opacity:.55;cursor:wait}

.login-page{min-height:100vh;display:grid;grid-template-columns:1.06fr .94fr;background:var(--surface)}

.brand-panel{position:relative;display:flex;flex-direction:column;padding:48px 64px 40px;overflow:hidden;color:#fff;
  background:
    radial-gradient(900px 520px at 92% 6%,rgba(88,190,165,.34),transparent 62%),
    radial-gradient(700px 480px at -8% 96%,rgba(228,160,74,.20),transparent 55%),
    linear-gradient(155deg,#0b4c42 0%,#11685a 48%,#1a7f6c 100%)}
.brand-panel::before{content:"";position:absolute;right:-160px;top:52%;width:520px;height:520px;
  border:1px solid rgba(255,255,255,.10);border-radius:50%;pointer-events:none;
  box-shadow:0 0 0 70px rgba(255,255,255,.035),0 0 0 140px rgba(255,255,255,.02)}
.brand-panel::after{content:"";position:absolute;inset:0;pointer-events:none;opacity:.9;
  background-image:linear-gradient(rgba(255,255,255,.028) 1px,transparent 1px),
                   linear-gradient(90deg,rgba(255,255,255,.028) 1px,transparent 1px);
  background-size:44px 44px;
  mask-image:linear-gradient(180deg,transparent,#000 55%,transparent)}
.brand-top{position:relative;z-index:1;display:flex;align-items:center;gap:11px;font-size:19px;font-weight:700;letter-spacing:.6px}
.logo-mark{width:36px;height:36px;border-radius:11px;display:grid;place-items:center;color:#fff;font-size:18px;font-weight:700;
  background:rgba(255,255,255,.14);border:1px solid rgba(255,255,255,.28);backdrop-filter:blur(6px)}
.brand-copy{position:relative;z-index:1;margin-top:84px;max-width:500px}
.eyebrow{display:inline-flex;align-items:center;gap:8px;margin-bottom:20px;padding:6px 13px;
  border:1px solid rgba(255,255,255,.22);border-radius:999px;background:rgba(255,255,255,.07);
  color:rgba(255,255,255,.78);font-size:12px;letter-spacing:1.5px}
.eyebrow .dot{width:6px;height:6px;border-radius:50%;background:#6fd7b9;box-shadow:0 0 0 4px rgba(111,215,185,.16)}
.brand-title{font-size:44px;line-height:1.28;font-weight:800;letter-spacing:1px}
.brand-title em{font-style:normal;color:#8fe0c7}
.brand-sub{max-width:430px;margin-top:20px;font-size:15px;line-height:1.85;color:rgba(255,255,255,.68)}
.brand-features{position:relative;z-index:1;display:grid;gap:14px;margin:auto 0 0;padding-top:46px;list-style:none}
.brand-features li{display:flex;align-items:center;gap:12px;font-size:13.5px;color:rgba(255,255,255,.82)}
.feature-tick{flex:none;width:22px;height:22px;display:grid;place-items:center;border-radius:50%;
  background:rgba(255,255,255,.12);color:#8fe0c7;font-size:12px;font-weight:700}
.brand-foot{position:relative;z-index:1;display:flex;justify-content:space-between;margin-top:38px;
  padding-top:20px;border-top:1px solid rgba(255,255,255,.12);font-size:12px;color:rgba(255,255,255,.45)}

.form-panel{display:grid;place-items:center;padding:48px 56px;
  background:radial-gradient(680px 460px at 100% 0%,#f2f7f5,transparent 60%),#fbfcfc}
.login-card{width:min(430px,100%)}
.login-card h1{font-size:29px;font-weight:800;letter-spacing:.5px}
.login-welcome{margin-top:10px;font-size:14px;color:var(--muted)}

.tabs{display:inline-flex;gap:4px;margin:24px 0 20px;padding:4px;border-radius:11px;background:#e9eeec}
.tab{padding:8px 24px;border:0;border-radius:8px;background:transparent;color:var(--muted);
     font-size:13.5px;font-weight:600;cursor:pointer;transition:color .15s,background .15s}
.tab:hover{color:var(--ink-2)}
.tab.active{background:#fff;color:var(--ink);box-shadow:var(--shadow-sm)}
.panel{display:none}
.panel.active{display:block}

.field{margin-bottom:16px}
.field-label{display:flex;justify-content:space-between;align-items:baseline;margin-bottom:8px;
  font-size:13px;font-weight:600;color:var(--ink-2)}
.hint{font-size:12px;font-weight:400;color:var(--muted)}
.input-shell{display:flex;align-items:center;gap:10px;height:48px;padding:0 14px;
  border:1px solid var(--line-strong);border-radius:11px;background:#fff;
  transition:border-color .15s,box-shadow .15s}
.input-shell:focus-within{border-color:var(--primary);box-shadow:0 0 0 4px rgba(17,104,90,.10)}
.input-shell input{flex:1;min-width:0;border:0;outline:0;background:transparent;color:var(--ink);
  font:inherit;font-size:14px}
.input-shell input::placeholder{color:#a8b2af}
.check{display:flex;align-items:center;gap:9px;margin:2px 0 20px;font-size:12.5px;color:var(--ink-2);cursor:pointer}
.check input{width:15px;height:15px;margin:0;accent-color:var(--primary)}
#submitBtn,#loginBtn{height:48px;font-size:15px;border-radius:11px}

.result{margin:14px 0 0;padding:11px 13px;border-radius:10px;font-size:13px;line-height:1.55;word-break:break-word;
  background:#f4faf8;border:1px solid #dbeae5;color:var(--ink-2)}
.result.good{background:var(--primary-soft);border-color:rgba(17,104,90,.28);color:var(--primary-dark)}
.result.bad{background:#fbeeeb;border-color:rgba(201,79,61,.28);color:#a83a2b}

.session{margin-top:22px;padding-top:18px;border-top:1px dashed var(--line)}
.who{font-size:12.5px;color:var(--muted)}
.who.on{color:var(--primary-dark);font-weight:600}
.who-actions{display:flex;gap:10px;align-items:center;margin-top:10px}

.login-note{display:flex;gap:10px;margin-top:18px;padding:13px 14px;border:1px solid #dbeae5;
  border-radius:11px;background:#f4faf8;color:var(--ink-2);font-size:12.5px;line-height:1.65}
.login-note b{font-weight:700}
.help-entry{margin:12px 0 0;text-align:right;font-size:12.5px}
.help-entry a{color:var(--primary-dark);font-weight:600;text-decoration:none}
.help-entry a:hover{text-decoration:underline}

.users-block{margin-top:26px;padding-top:20px;border-top:1px solid var(--line)}
.users-head{display:flex;align-items:center;justify-content:space-between;margin-bottom:10px;
  font-size:13px;font-weight:700;color:var(--ink)}
.badge{min-width:24px;padding:2px 8px;display:inline-grid;place-items:center;border-radius:999px;
  background:var(--primary-soft);color:var(--primary-dark);font-size:11.5px;font-weight:700}
.users{list-style:none;margin:0 0 10px;padding:0;display:flex;flex-direction:column;gap:8px;
  max-height:240px;overflow:auto}
.users li{display:flex;justify-content:space-between;gap:12px;padding:9px 12px;border-radius:9px;
  background:#f7f9f8;border:1px solid var(--line);font-size:13px;
  font-family:ui-monospace,Consolas,monospace}
.uid{color:var(--primary);flex:none}
.uname{color:var(--ink-2);overflow:hidden;text-overflow:ellipsis;white-space:nowrap}
.empty{color:var(--muted);justify-content:center;text-align:center;border-style:dashed !important;background:transparent !important}

@media(max-width:1080px){
  .brand-panel{padding:44px 40px 34px}
  .brand-title{font-size:36px}
  .form-panel{padding:44px 32px}
}
@media(max-width:820px){
  .login-page{grid-template-columns:1fr}
  .brand-panel{min-height:340px}
  .brand-copy{margin-top:40px}
  .brand-features{display:none}
}
</style>
</head>
<body>
<body>
<div class="login-page">
  <section class="brand-panel">
    <div class="brand-top">
      <span class="logo-mark">↻</span>
      <span>流转二手</span>
    </div>
    <div class="brand-copy">
      <span class="eyebrow"><span class="dot"></span>TRUSTED SECOND-HAND MARKET</span>
      <h1 class="brand-title">让每一件闲置，<br>遇见<em>下一位主人</em>。</h1>
      <p class="brand-sub">校园与社区的可信二手交易平台。预约制交易、平台托管资金，
        从预约到收货，每一步都有记录。</p>
    </div>
    <ul class="brand-features">
      <li><span class="feature-tick">✓</span>关键词搜索 + 优先级推荐，快速找到心仪好物</li>
      <li><span class="feature-tick">✓</span>预约 · 确认 · 付款 · 收货全流程留痕，交易更安心</li>
      <li><span class="feature-tick">✓</span>平台托管货款，买家确认收货后再打款给卖家</li>
    </ul>
    <div class="brand-foot">
      <span>© 2026 流转二手</span>
      <span>UML 课程设计 · 界面演示</span>
    </div>
  </section>

  <section class="form-panel">
    <div class="login-card">
      <h1>欢迎回来</h1>
      <p class="login-welcome">登录账号，或创建新账号，继续发现值得流转的好物。</p>

      <nav class="tabs">
        <button type="button" class="tab active" data-panel="registerForm">注册</button>
        <button type="button" class="tab" data-panel="loginForm">登录</button>
      </nav>

      <form id="registerForm" class="panel active" autocomplete="off" novalidate>
        <div class="field">
          <label class="field-label" for="username">
            <span>用户名</span><span class="hint">唯一，4–20 位</span>
          </label>
          <div class="input-shell">
            <input id="username" name="username" type="text" maxlength="20"
                   placeholder="例如 alice_zhang" required>
          </div>
        </div>
        <div class="field">
          <label class="field-label" for="password">
            <span>密码</span><span class="hint">至少 8 位，需含字母和数字</span>
          </label>
          <div class="input-shell">
            <input id="password" name="password" type="password"
                   placeholder="例如 passw0rd" required>
          </div>
        </div>
        <div class="field">
          <label class="field-label" for="confirm"><span>确认密码</span></label>
          <div class="input-shell">
            <input id="confirm" type="password" placeholder="再输入一次" required>
          </div>
        </div>
        <button class="btn btn-primary btn-block" type="submit" id="submitBtn">创建账号</button>
        <p id="registerResult" class="result" hidden></p>
      </form>

      <form id="loginForm" class="panel" autocomplete="off" novalidate>
        <div class="field">
          <label class="field-label" for="loginUsername">
            <span>用户名</span><span class="hint">注册时使用的用户名</span>
          </label>
          <div class="input-shell">
            <input id="loginUsername" type="text" placeholder="已注册的用户名" required>
          </div>
        </div>
        <div class="field">
          <label class="field-label" for="loginPassword"><span>密码</span></label>
          <div class="input-shell">
            <input id="loginPassword" type="password" placeholder="注册时设置的密码" required>
          </div>
        </div>
        <button class="btn btn-primary btn-block" type="submit" id="loginBtn">登录</button>
        <p id="loginResult" class="result" hidden></p>
      </form>

      <div class="session">
        <p id="who" class="who">当前登录：未登录</p>
        <div class="who-actions">
          <a id="enterProducts" class="btn btn-outline btn-sm" href="/products" hidden>进入商品页 →</a>
          <button type="button" id="logoutBtn" class="btn btn-ghost btn-sm" hidden>退出登录</button>
        </div>
      </div>

      <div class="login-note">
        <span><b>账号只保存在内存里</b>，关闭程序即清空；管理员账号由平台预置，不参与买卖。</span>
      </div>

      <p class="help-entry"><a href="/help">第一次使用？查看使用帮助 →</a></p>

      <div class="users-block">
        <div class="users-head">
          <span>本次会话已注册</span>
          <span id="count" class="badge">0</span>
        </div>
        <ul id="users" class="users"><li class="empty">还没有注册账号</li></ul>
        <p class="hint">注册成功后，切到「登录」页即可用同一账号测试登录。</p>
      </div>
    </div>
  </section>
</div>
<script>
const ERROR_NAMES = {
  0: 'Ok', 1: 'InvalidArg', 2: 'Unauthorized', 3: 'Forbidden',
  4: 'NotFound', 5: 'InvalidState', 6: 'VersionConflict', 7: 'OutOfStock',
  8: 'DuplicateReservation', 9: 'Locked', 10: 'LimitExceeded', 11: 'Expired',
  12: 'InsufficientBalance'
};

const registerForm = document.getElementById('registerForm');
const loginForm = document.getElementById('loginForm');
const usersEl = document.getElementById('users');
const countEl = document.getElementById('count');
const submitBtn = document.getElementById('submitBtn');
const loginBtn = document.getElementById('loginBtn');
const whoEl = document.getElementById('who');
const logoutBtn = document.getElementById('logoutBtn');
const enterProducts = document.getElementById('enterProducts');

function roleName(role) {
  if (role === 4) return '管理员';
  const parts = [];
  if (role & 1) parts.push('买家');
  if (role & 2) parts.push('卖家');
  return parts.length ? parts.join(' + ') : '未知角色';
}

// 登录状态由服务端会话 Cookie 决定，页面只负责显示
async function refreshMe() {
  try {
    const response = await fetch('/api/me', { cache: 'no-store' });
    const me = await response.json();
    if (me.ok) {
      whoEl.textContent = '当前登录：#' + me.id + ' ' + me.username + ' · ' + roleName(me.role);
      whoEl.classList.add('on');
      logoutBtn.hidden = false;
      enterProducts.hidden = false;
    } else {
      whoEl.textContent = '当前登录：未登录';
      whoEl.classList.remove('on');
      logoutBtn.hidden = true;
      enterProducts.hidden = true;
    }
  } catch (error) {
    whoEl.textContent = '当前登录：无法连接服务';
    whoEl.classList.remove('on');
  }
}

logoutBtn.addEventListener('click', async () => {
  try {
    await fetch('/api/logout', { method: 'POST' });
  } catch (error) {
    // 忽略网络错误，下面统一刷新状态
  }
  await refreshMe();
});

// Service 层的 msg 统一映射成中文提示，同时保留原始文案便于调试
const FRIENDLY = {
  'username taken': '该用户名已被注册（username taken）',
  'invalid username or password': '用户名或密码错误（invalid username or password）'
};

function show(el, kind, text) {
  el.hidden = false;
  el.className = 'result ' + kind;
  el.textContent = text;
}

function errorName(code) { return ERROR_NAMES[code] || code; }

function friendly(message) { return FRIENDLY[message] || message; }

function validate(username, password, confirm) {
  const len = Array.from(username).length;
  if (len < 4 || len > 20) return '用户名需为 4–20 位';
  if (Array.from(password).length < 8) return '密码至少 8 位';
  if (!/[A-Za-z]/.test(password) || !/[0-9]/.test(password)) return '密码需同时包含字母和数字';
  if (password !== confirm) return '两次输入的密码不一致';
  return '';
}

async function refreshUsers() {
  try {
    const response = await fetch('/api/users', { cache: 'no-store' });
    const list = await response.json();
    countEl.textContent = list.length;
    usersEl.innerHTML = '';
    if (!list.length) {
      usersEl.innerHTML = '<li class="empty">还没有注册账号</li>';
      return;
    }
    for (const user of list) {
      const li = document.createElement('li');
      const id = document.createElement('span');
      id.className = 'uid';
      id.textContent = '#' + user.id;
      const name = document.createElement('span');
      name.className = 'uname';
      name.textContent = user.username;
      li.append(id, name);
      usersEl.appendChild(li);
    }
  } catch (error) {
    usersEl.innerHTML = '<li class="empty">无法连接服务</li>';
  }
}

// 注册 / 登录 标签页切换
document.querySelectorAll('.tab').forEach((tab) => {
  tab.addEventListener('click', () => {
    document.querySelectorAll('.tab').forEach((t) => t.classList.toggle('active', t === tab));
    document.querySelectorAll('.panel').forEach((panel) =>
      panel.classList.toggle('active', panel.id === tab.dataset.panel));
  });
});

// 支持直接打开 http://127.0.0.1:8080/#login
if (location.hash === '#login') document.querySelector('.tab[data-panel="loginForm"]').click();

registerForm.addEventListener('submit', async (event) => {
  event.preventDefault();
  const resultEl = document.getElementById('registerResult');
  const username = document.getElementById('username').value.trim();
  const password = document.getElementById('password').value;
  const confirm = document.getElementById('confirm').value;

  if (!username || !password) { show(resultEl, 'bad', '请填写用户名和密码'); return; }

  // 前端只做即时提示；服务端 AuthService 会再次强制校验（D-004）
  const problem = validate(username, password, confirm);
  if (problem) { show(resultEl, 'bad', '✗ ' + problem); return; }

  submitBtn.disabled = true;
  try {
    const response = await fetch('/api/register', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ username, password })
    });
    const data = await response.json();
    if (data.ok) {
      show(resultEl, 'good', '✓ 注册成功：' + data.username + '（id=' + data.id + '）');
      document.getElementById('password').value = '';
      document.getElementById('confirm').value = '';
      document.getElementById('loginUsername').value = username;  // 方便接着测登录
      await refreshUsers();
    } else {
      show(resultEl, 'bad', '✗ ' + friendly(data.msg) + '  [Err::' + errorName(data.code) + ']');
    }
  } catch (error) {
    show(resultEl, 'bad', '✗ 请求失败：无法连接本地服务');
  } finally {
    submitBtn.disabled = false;
  }
});

loginForm.addEventListener('submit', async (event) => {
  event.preventDefault();
  const resultEl = document.getElementById('loginResult');
  const username = document.getElementById('loginUsername').value.trim();
  const password = document.getElementById('loginPassword').value;

  if (!username || !password) { show(resultEl, 'bad', '请填写用户名和密码'); return; }

  loginBtn.disabled = true;
  try {
    const response = await fetch('/api/login', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ username, password })
    });
    const data = await response.json();
    if (data.ok) {
      show(resultEl, 'good', '✓ 登录成功：' + data.username + '（id=' + data.id + '），身份已写入会话');
      await refreshMe();
    } else {
      // 登录失败统一提示，不区分用户不存在 / 密码错误（REQ-027）
      show(resultEl, 'bad', '✗ ' + friendly(data.msg) + '  [Err::' + errorName(data.code) + ']');
      await refreshMe();
    }
  } catch (error) {
    show(resultEl, 'bad', '✗ 请求失败：无法连接本地服务');
  } finally {
    loginBtn.disabled = false;
  }
});

refreshUsers();
refreshMe();
</script>
</body>
</html>)HTML";
}

std::string WebUI::helpPage() const {
    return R"HTML(<!DOCTYPE html>
<html lang="zh-CN">
<head>
<meta charset="utf-8">
<meta name="viewport" content="width=device-width, initial-scale=1">
<title>使用帮助 · 流转二手</title>
<link rel="stylesheet" href="/assets/app.css">
<style>
  .help-grid{display:grid;grid-template-columns:repeat(auto-fit,minmax(220px,1fr));gap:14px;margin-bottom:16px}
  .help-card + .help-card{margin-top:16px}
  .help-steps,.help-tips{margin:10px 0 0;padding-left:20px;display:flex;flex-direction:column;gap:8px;
    font-size:13.5px;line-height:1.7;color:var(--ink-2,#3d4a47)}
  .help-steps b{color:var(--primary-dark,#0c5247)}
  .help-actions{display:flex;gap:10px;margin-top:20px;flex-wrap:wrap}
</style>
</head>
<body>
<header class="site-header"><div class="header-inner">
  <a class="logo" href="/"><span class="logo-mark">↻</span><span>流转二手</span></a>
  <nav class="nav"><a class="nav-link active" href="/help">帮助</a></nav>
  <div class="header-actions">
    <a class="btn btn-outline btn-sm" href="/">登录 / 注册</a>
    <a class="btn btn-primary btn-sm" href="/products">逛逛商品</a>
  </div>
</div></header>

<main class="page">
  <nav class="crumb"><span>首页</span><span class="sep">/</span><span class="current">使用帮助</span></nav>
  <div class="page-head">
    <div>
      <h1 class="page-title">三分钟上手</h1>
      <p class="hint">预约制的校园二手交易平台：先预约，卖家确认后付款，货款由平台托管，确认收货后才打给卖家。</p>
    </div>
  </div>

  <section class="help-grid">
    <div class="card"><h2>买家</h2><p class="hint">浏览或搜索商品 → 预约 → 等卖家确认 → 付款 → 收货。</p></div>
    <div class="card"><h2>卖家</h2><p class="hint">发布商品 → 管理员审核通过后上架 → 确认预约 → 发货。</p></div>
    <div class="card"><h2>管理员</h2><p class="hint">审核新发布的商品和退货申请，不参与买卖。</p></div>
  </section>

  <section class="card help-card">
    <h2>一次完整的交易</h2>
    <ol class="help-steps">
      <li><b>预约</b>：买家下单后库存立即锁定，卖家 24 小时内确认（可调整价格）。</li>
      <li><b>付款</b>：卖家确认后 2 小时内付款，货款进入平台托管。</li>
      <li><b>发货</b>：卖家 7 天内发货。</li>
      <li><b>收货</b>：买家确认收货，货款打给卖家；7 天未确认则自动打款。</li>
    </ol>
    <p class="hint" style="margin-top:10px">任一环节超时，系统会自动取消或流转，库存同步返还。</p>
  </section>

  <section class="card help-card">
    <h2>小贴士</h2>
    <ul class="help-tips">
      <li>账号只保存在内存里，重启程序会清空；管理员账号由系统预置，不能自助注册。</li>
      <li>一个账号可以同时是买家和卖家。</li>
      <li>有问题先通过「消息」联系对方；退货在「我的订单」里发起。</li>
      <li>页面上的库存可能过期，以提交时服务端返回的结果为准。</li>
    </ul>
  </section>

  <div class="help-actions">
    <a class="btn btn-primary" href="/">去登录 / 注册</a>
    <a class="btn btn-outline" href="/products">先逛逛商品</a>
  </div>
</main>
</body>
</html>)HTML";
}

std::string WebUI::productPage() const {
    return pageHtml("商品", "products", R"BODY(
  <nav class="crumb"><span>首页</span><span class="sep">/</span><span class="current">商品浏览</span></nav>
  <section class="search-panel">
    <div class="search-head">
      <div>
        <h1 class="page-title">发现值得流转的好物</h1>
        <p class="search-meta">综合排序权重：<b>匹配度 50%</b> · <b>近期评价 20%</b>
          · <b>浏览量 10%</b> · <b>近 30 天销量 20%</b> · 售罄商品仍可被搜索到</p>
      </div>
    </div>
    <form id="searchForm" class="search-form">
      <label class="field-inline grow">关键词<input id="searchKeyword" placeholder="标题 / 描述，可空"></label>
      <label class="field-inline narrow">分类<input id="searchCategory" placeholder="精确匹配"></label>
      <label class="field-inline narrow">状态
        <select id="searchStatus">
          <option value="published">已发布</option>
          <option value="soldout">售罄</option>
        </select>
      </label>
      <label class="field-inline narrow">最低价<input id="searchMinPrice" type="number" step="0.01" min="0" placeholder="可空"></label>
      <label class="field-inline narrow">最高价<input id="searchMaxPrice" type="number" step="0.01" min="0" placeholder="可空"></label>
      <button class="btn btn-primary" type="submit">搜索</button>
    </form>
    <p id="pageResult" class="result" hidden></p>
    <div id="searchList" class="product-grid"><p class="empty">正在加载商品…</p></div>
  </section>
)BODY", R"JS(
let me = null;

(async function init() {
  me = await bootNav();
  if (!me) return;
  if (!(me.role & 1) && !(me.role & 4)) {
    location.href = (me.role & 2) ? '/seller' : '/account';
    return;
  }
  el('searchForm').addEventListener('submit', (event) => { event.preventDefault(); search(); });
  await search();
})();

async function search() {
  const params = new URLSearchParams();
  const keyword = val('searchKeyword').trim();
  const category = val('searchCategory').trim();
  const status = val('searchStatus');
  const minPrice = val('searchMinPrice').trim();
  const maxPrice = val('searchMaxPrice').trim();
  if (keyword) params.set('keyword', keyword);
  if (category) params.set('category', category);
  if (status) params.set('status', status);
  if (minPrice) params.set('minPrice', minPrice);
  if (maxPrice) params.set('maxPrice', maxPrice);
  try {
    const data = await getJson('/api/search?' + params.toString());
    if (!data.ok) {
      show('pageResult', 'bad', describe(data));
      return;
    }
    show('pageResult', 'good', '✓ 命中 ' + data.items.length + ' 件商品，已按综合得分排序');
    renderCards(data.items);
  } catch (error) {
    show('pageResult', 'bad', '✗ 请求失败：无法连接本地服务');
  }
}

function renderCards(items) {
  const host = el('searchList');
  host.innerHTML = '';
  if (!items.length) {
    const empty = document.createElement('p');
    empty.className = 'empty';
    empty.textContent = '没有找到符合条件的商品，换个关键词试试';
    host.appendChild(empty);
    return;
  }
  items.forEach((it, index) => {
    const card = document.createElement('article');
    card.className = 'product-card';

    const thumb = document.createElement('div');
    thumb.className = 'thumb ' + GRADS[index % GRADS.length];
    const badge = document.createElement('span');
    badge.className = 'cond-badge';
    badge.textContent = it.category || '二手好物';
    const emoji = document.createElement('span');
    emoji.className = 'emoji';
    emoji.textContent = emojiFor(it.category);
    thumb.append(badge, emoji);
    if (it.soldOut) {
      const sold = document.createElement('span');
      sold.className = 'soldout-badge';
      sold.textContent = '已售罄';
      thumb.appendChild(sold);
    }

    const body = document.createElement('div');
    body.className = 'product-body';
    const name = document.createElement('h3');
    name.className = 'product-name';
    name.textContent = it.title || '(无标题)';

    const priceRow = document.createElement('div');
    priceRow.className = 'product-price-row';
    const price = document.createElement('span');
    price.className = 'price';
    const sym = document.createElement('span');
    sym.className = 'sym';
    sym.textContent = '¥';
    price.append(sym, document.createTextNode(Number(it.price).toFixed(2)));
    const stock = document.createElement('span');
    stock.className = 'stock';
    stock.textContent = '剩 ' + it.remaining + ' 件';
    priceRow.append(price, stock);

    const meta = document.createElement('div');
    meta.className = 'product-meta';
    meta.textContent = '匹配 ' + Number(it.matchScore).toFixed(0)
      + ' · 评价 ' + (it.ratingCount ? Number(it.ratingAvg).toFixed(1) + '★' : '—')
      + ' · 浏览 ' + it.views30d + ' · 销量 ' + it.sales30d;

    const foot = document.createElement('div');
    foot.className = 'product-foot';
    const score = document.createElement('span');
    score.className = 'score-pill';
    score.textContent = '综合 ' + Number(it.totalScore).toFixed(1);

    const actions = document.createElement('div');
    actions.className = 'card-actions';
    if (me.role & 1) {
      const chat = document.createElement('button');
      chat.type = 'button';
      chat.className = 'btn btn-outline btn-sm';
      chat.textContent = '联系卖家';
      chat.addEventListener('click', () => openChat(it.productId));
      actions.appendChild(chat);

      const reserve = document.createElement('button');
      reserve.type = 'button';
      reserve.className = 'btn btn-primary btn-sm';
      reserve.textContent = it.soldOut ? '已售罄' : '预约';
      reserve.disabled = it.soldOut;
      reserve.addEventListener('click', () => reserveProduct(it.productId));
      actions.appendChild(reserve);

      const report = document.createElement('button');
      report.type = 'button';
      report.className = 'btn btn-ghost btn-sm';
      report.textContent = '举报';
      report.addEventListener('click', () => reportProduct(it.productId));
      actions.appendChild(report);
    }
    foot.append(score, actions);

    body.append(name, priceRow, meta, foot);
    card.append(thumb, body);
    host.appendChild(card);
  });
}

async function recordView(productId) {
  // 浏览量来源：详情页/操作触达时记录，服务端 24 小时内去重（REQ-011）
  try { await post('/api/views', { productId: Number(productId) }); } catch (error) { /* ignore */ }
}

async function reserveProduct(productId) {
  await recordView(productId);
  const data = await post('/api/reservations', { productId: productId, amount: 1 });
  show('pageResult', data.ok ? 'good' : 'bad',
       data.ok ? '✓ 预约成功 #' + data.reservationId + '，可在「我的订单」付款' : describe(data));
}

async function openChat(productId) {
  await recordView(productId);
  const data = await post('/api/conversations', { productId: productId });
  if (data.ok) {
    location.href = '/messages?cid=' + data.conversationId;
  } else {
    show('pageResult', 'bad', describe(data));
  }
}

async function reportProduct(productId) {
  await recordView(productId);
  const reason = window.prompt('请填写举报/投诉理由（管理员将凭工单查看该商品下的买卖双方会话）：');
  if (!reason) return;
  const data = await post('/api/tickets', { productId: Number(productId), reason: reason });
  show('pageResult', data.ok ? 'good' : 'bad',
       data.ok ? '✓ 已提交工单 #' + data.ticketId : describe(data));
}
)JS");
}

std::string WebUI::ordersPage() const {
    return pageHtml("我的订单", "orders", R"BODY(
  <nav class="crumb"><span>首页</span><span class="sep">/</span><span class="current">我的订单</span></nav>
  <div class="orders-head">
    <div>
      <h1 class="page-title">我的订单</h1>
      <p>集中管理预约、付款、收货与售后进度。</p>
    </div>
    <button class="btn btn-outline btn-sm" type="button" id="refreshBtn">刷新</button>
  </div>
  <p id="pageResult" class="result" hidden></p>
  <div class="order-tabs">
    <span class="order-tab active" data-filter="all">全部 <span class="tab-count" id="countAll">0</span></span>
    <span class="order-tab" data-filter="reservation">预约 <span class="tab-count" id="countReservation">0</span></span>
    <span class="order-tab" data-filter="order">订单 <span class="tab-count" id="countOrder">0</span></span>
    <span class="order-tab" data-filter="return">退货 <span class="tab-count" id="countReturn">0</span></span>
  </div>
  <div id="cardList"></div>
)BODY", R"JS(
const RES_STATUS = [
  { text: '预约中 · 待卖家确认', kind: 'status-warn' },
  { text: '已确认 · 待付款', kind: 'status-info' },
  { text: '已完成', kind: 'status-done' },
  { text: '已取消', kind: 'status-bad' }
];
const ORDER_STATUS = [
  { text: '待付款', kind: 'status-warn' },
  { text: '待发货', kind: 'status-warn' },
  { text: '待收货', kind: 'status-ship' },
  { text: '已完成', kind: 'status-done' },
  { text: '已关闭', kind: 'status-bad' },
  { text: '已退货', kind: 'status-bad' }
];
const RETURN_STATUS = [
  { text: '待审核', kind: 'status-warn' },
  { text: '已通过 · 待寄回', kind: 'status-info' },
  { text: '已寄回 · 待管理员确认', kind: 'status-ship' },
  { text: '已寄回 · 待管理员确认送达', kind: 'status-ship' },
  { text: '已收到 · 退款中', kind: 'status-done' },
  { text: '已退款', kind: 'status-done' },
  { text: '已驳回', kind: 'status-bad' },
  { text: '已关闭', kind: 'status-bad' },
  { text: '已确认送达 · 待卖家收货', kind: 'status-ship' }
];

let me = null;
let products = {};
let state = { reservations: [], orders: [], returns: [] };
let filter = 'all';

(async function init() {
  me = await bootNav();
  if (!me) return;
  if (!(me.role & 1)) { location.href = '/products'; return; }  // 仅买家可看“我的订单”
  el('refreshBtn').addEventListener('click', refresh);
  document.querySelectorAll('.order-tab').forEach((tab) => {
    tab.addEventListener('click', () => {
      filter = tab.dataset.filter;
      document.querySelectorAll('.order-tab').forEach((item) => item.classList.toggle('active', item === tab));
      render();
    });
  });
  await refresh();
})();

async function refresh() {
  try {
    const [productList, reservations, orders, returns] = await Promise.all([
      getJson('/api/products'), getJson('/api/reservations'), getJson('/api/orders'), getJson('/api/returns')
    ]);
    products = {};
    for (const product of productList) products[product.id] = product;
    state.reservations = reservations.filter((item) => item.purchaserId === me.id).sort((a, b) => b.id - a.id);
    state.orders = orders.filter((item) => item.buyerId === me.id).sort((a, b) => b.id - a.id);
    state.returns = returns.filter((item) => item.buyerId === me.id).sort((a, b) => b.id - a.id);
    setCount('countAll', state.reservations.length + state.orders.length + state.returns.length);
    setCount('countReservation', state.reservations.length);
    setCount('countOrder', state.orders.length);
    setCount('countReturn', state.returns.length);
    render();
  } catch (error) {
    show('pageResult', 'bad', '✗ 请求失败：无法连接本地服务');
  }
}

function setCount(id, value) {
  const node = el(id);
  if (node) node.textContent = value;
}

function productOf(id) {
  return products[id] || {};
}

function render() {
  const host = el('cardList');
  host.innerHTML = '';
  const cards = [];
  if (filter === 'all' || filter === 'reservation') {
    state.reservations.forEach((item) => cards.push(reservationCard(item)));
  }
  if (filter === 'all' || filter === 'order') {
    state.orders.forEach((item) => cards.push(orderCard(item)));
  }
  if (filter === 'all' || filter === 'return') {
    state.returns.forEach((item) => cards.push(returnCard(item)));
  }
  if (!cards.length) {
    const empty = document.createElement('div');
    empty.className = 'empty-card';
    empty.textContent = '暂无记录，去商品页预约心仪好物吧';
    host.appendChild(empty);
    return;
  }
  cards.forEach((card) => host.appendChild(card));
}

function reservationCard(r) {
  const product = productOf(r.commodityId);
  const status = RES_STATUS[r.status] || { text: '未知状态', kind: 'status-done' };
  const actions = [];
  if (r.status === 0) {
    actions.push({ text: '取消预约', kind: 'btn-outline', run: () => {
      if (!window.confirm('确定取消该预约？库存将释放。')) return;
      doAction('/api/reservations/cancel', { reservationId: r.id, version: r.version }, '✓ 预约已取消', refresh);
    } });
  }
  if (r.status === 1) {
    actions.push({ text: '立即付款', kind: 'btn-primary', run: () => {
      doAction('/api/reservations/buy', { reservationId: r.id, version: r.version }, '✓ 付款成功，货款已进入托管', refresh);
    } });
  }
  if (r.status === 0 || r.status === 1) {
    actions.push({ text: '联系卖家', kind: 'btn-ghost', run: () => openChat(r.commodityId) });
  }
  // 待确认：预约后 24 小时；已确认：卖家确认后 2 小时内付款
  const deadline = r.status === 0 ? deadlineAfter(r.createdAt, 24 * HOUR_MS)
                 : r.status === 1 ? deadlineAfter(r.confirmedAt, 2 * HOUR_MS) : 0;
  const hints = [
    '卖家需在 {time} 内确认预约，超时将自动取消并释放库存',
    '请在 {time} 内完成付款，超时预约将自动取消并释放库存',
    '本笔预约已完成，可到订单列表中查看进度',
    '该预约已取消，库存已释放'
  ];
  return makeCard({
    head: ['预约单号 RSV-' + String(r.id).padStart(4, '0')],
    status: status.text,
    statusKind: status.kind,
    title: product.title || ('商品 #' + r.commodityId),
    emoji: emojiFor(product.category),
    grad: gradFor(r.commodityId),
    info: [
      { text: '商品 #' + r.commodityId + ' · 数量 ' + r.amount + ' 件' },
      { text: '卖家账号 #' + r.sellerId + ' · 平台资金托管' }
    ],
    amountLabel: '预约单价',
    amount: r.commodityPrice,
    amountNote: '合计 ¥' + (Number(r.commodityPrice) * Number(r.amount)).toFixed(2),
    actions: actions,
    foot: hints[r.status] || '',
    footKind: r.status === 0 || r.status === 1 ? 'warn' : '',
    deadline: deadline
  });
}

function orderCard(o) {
  const product = productOf(o.commodityId);
  const status = ORDER_STATUS[o.status] || { text: '未知状态', kind: 'status-done' };
  const actions = [];
  if (o.status === 2) {
    actions.push({ text: '确认收货', kind: 'btn-primary', run: () => {
      doAction('/api/orders/receipt', { orderId: o.id, version: o.version }, '✓ 已确认收货，货款已转给卖家', refresh);
    } });
  }
  if (o.status === 2 || o.status === 3) {
    actions.push({ text: '申请退货', kind: 'btn-outline', run: () => openOp('return', o.id) });
    actions.push({ text: '联系卖家', kind: 'btn-ghost', run: () => openChat(o.commodityId) });
  }
  if (o.status === 3) {
    actions.push({ text: '评价', kind: 'btn-ghost', run: () => rateOrder(o.id) });
  }
  // 待付款用 payDeadline；待发货 / 待收货各 7 天；完成后 7 天退货窗口
  const deadline = o.status === 0 ? (Number(o.payDeadline) || 0)
                 : o.status === 1 ? deadlineAfter(o.paidAt, 7 * DAY_MS)
                 : o.status === 2 ? deadlineAfter(o.shippedAt, 7 * DAY_MS)
                 : o.status === 3 ? deadlineAfter(o.receivedAt, 7 * DAY_MS) : 0;
  const hints = [
    '请在 {time} 内完成付款，超时订单将自动关闭并释放库存',
    '卖家需在 {time} 内发货，超时订单自动关闭并退款',
    '请在 {time} 内确认收货，超时将自动打款给卖家',
    '交易已完成，可在 {time} 内申请退货',
    '订单已关闭，货款已退回买家',
    '退货已完成，货款已退回买家'
  ];
  return makeCard({
    head: ['订单号 ORD-' + String(o.id).padStart(6, '0')],
    status: status.text,
    statusKind: status.kind,
    title: product.title || ('商品 #' + o.commodityId),
    emoji: emojiFor(product.category),
    grad: gradFor(o.commodityId),
    info: [
      { text: '商品 #' + o.commodityId + ' · 数量 ' + o.amount + ' 件' },
      { text: '卖家账号 #' + o.sellerId + ' · 平台资金托管' }
    ],
    amountLabel: '实付金额',
    amount: o.totalPrice,
    amountNote: o.status === 3 ? '货款已结算给卖家' : '货款由平台托管中',
    actions: actions,
    foot: hints[o.status] || '',
    footKind: o.status === 0 ? 'warn' : (o.status === 1 || o.status === 2 ? 'info' : ''),
    deadline: deadline
  });
}

function returnCard(r) {
  const order = state.orders.find((item) => item.id === r.orderId) || {};
  const product = productOf(order.commodityId);
  const status = RETURN_STATUS[r.status] || { text: '未知状态', kind: 'status-done' };
  const actions = [];
  if (r.status === 1) {
    actions.push({ text: '填写快递单号', kind: 'btn-primary', run: () => openOp('tracking', r.id) });
  }
  // 审核通过后 7 天内买家须寄回，超时视为交易达成
  const deadline = r.status === 1 ? deadlineAfter(r.approveAt, 7 * DAY_MS) : 0;
  const hints = [
    '等待管理员审核',
    '请在 {time} 内寄回并填写快递单号，超时视为交易达成',
    '买家已寄出，等待管理员确认送达',
    '已寄出，等待管理员确认送达',
    '卖家已确认，退款处理中',
    '货款已退回您的余额',
    '管理员驳回了退货申请，交易维持',
    '退货流程已关闭，交易维持',
    '管理员已确认送达，等待卖家确认收货'
  ];
  return makeCard({
    head: ['退货单号 RET-' + String(r.id).padStart(4, '0'), '订单 #' + r.orderId],
    status: status.text,
    statusKind: status.kind,
    title: product.title || ('商品 #' + (order.commodityId || '—')),
    emoji: emojiFor(product.category),
    grad: gradFor(order.commodityId || r.id),
    info: [
      { text: '退货理由：' + (r.reason || '—') },
      { text: r.trackingNo ? '快递单号：' + r.trackingNo : '尚未填写快递单号' }
    ],
    amountLabel: '退款金额',
    amount: order.totalPrice || 0,
    amountNote: r.status === 5 ? '已退回买家余额' : '退款来自平台托管或卖家余额',
    actions: actions,
    foot: hints[r.status] || '',
    footKind: r.status === 1 ? 'info' : '',
    deadline: deadline
  });
}

async function doAction(path, payload, okText, after) {
  const data = await post(path, payload);
  show('pageResult', data.ok ? 'good' : 'bad', data.ok ? okText : describe(data));
  if (!data.ok && data.code === 6) {
    // 旧页面版本冲突：1 秒内提示并刷新到最新数据（REQ-019）
    show('pageResult', 'bad', '页面已过期，1 秒后自动刷新…');
    setTimeout(() => location.reload(), 1000);
    return data;
  }
  if (data.ok) {
    await refresh();
    await refreshMe();
  }
  return data;
}

async function rateOrder(orderId) {
  const score = Number(window.prompt('评分（1~5 星）：', '5'));
  if (!score || score < 1 || score > 5) return;
  const content = window.prompt('评价内容（可空）：', '') || '';
  const data = await post('/api/ratings', { orderId: Number(orderId), score: score, content: content });
  show('pageResult', data.ok ? 'good' : 'bad', data.ok ? '✓ 评价已提交' : describe(data));
}

async function openChat(productId) {
  const data = await post('/api/conversations', { productId: Number(productId) });
  if (data.ok) location.href = '/messages?cid=' + data.conversationId;
  else show('pageResult', 'bad', describe(data));
}
)JS");
}

std::string WebUI::sellerPage() const {
    return pageHtml("卖家中心", "seller", R"BODY(
  <nav class="crumb"><span>首页</span><span class="sep">/</span><span class="current">卖家中心</span></nav>
  <div class="orders-head">
    <div>
      <h1 class="page-title">卖家中心</h1>
      <p>发布商品、处理预约与订单、完成退货，全部在一处操作。</p>
    </div>
    <button class="btn btn-primary btn-sm" type="button" id="newProductBtn">＋ 发布新商品</button>
  </div>
  <p id="pageResult" class="result" hidden></p>
  <div class="order-tabs">
    <span class="order-tab active" data-filter="product">商品 <span class="tab-count" id="countProduct">0</span></span>
    <span class="order-tab" data-filter="reservation">预约 <span class="tab-count" id="countReservation">0</span></span>
    <span class="order-tab" data-filter="order">订单 <span class="tab-count" id="countOrder">0</span></span>
    <span class="order-tab" data-filter="return">退货 <span class="tab-count" id="countReturn">0</span></span>
  </div>
  <div id="cardList"></div>
)BODY", R"JS(
const PRODUCT_STATUS = [
  { text: '草稿', kind: 'status-done' },
  { text: '审核中', kind: 'status-warn' },
  { text: '已发布', kind: 'status-ship' },
  { text: '已下架', kind: 'status-bad' },
  { text: '已隐藏', kind: 'status-bad' },
  { text: '审核驳回', kind: 'status-bad' }
];
const RES_STATUS = [
  { text: '待确认', kind: 'status-warn' },
  { text: '已确认 · 待付款', kind: 'status-info' },
  { text: '已完成', kind: 'status-done' },
  { text: '已取消', kind: 'status-bad' }
];
const ORDER_STATUS = [
  { text: '待付款', kind: 'status-warn' },
  { text: '待发货', kind: 'status-warn' },
  { text: '待收货', kind: 'status-ship' },
  { text: '已完成', kind: 'status-done' },
  { text: '已关闭', kind: 'status-bad' },
  { text: '已退货', kind: 'status-bad' }
];
const RETURN_STATUS = [
  { text: '待审核', kind: 'status-warn' },
  { text: '待买家寄回', kind: 'status-info' },
  { text: '买家已寄回', kind: 'status-ship' },
  { text: '买家已寄回 · 待管理员确认', kind: 'status-ship' },
  { text: '已确认 · 退款中', kind: 'status-done' },
  { text: '已退款', kind: 'status-done' },
  { text: '已驳回', kind: 'status-bad' },
  { text: '已关闭', kind: 'status-bad' },
  { text: '已确认送达 · 待卖家收货', kind: 'status-ship' }
];

let me = null;
let products = {};
let state = { products: [], reservations: [], orders: [], returns: [] };
let filter = 'product';

(async function init() {
  me = await bootNav();
  if (!me) return;
  if (!(me.role & 2)) { location.href = '/products'; return; }  // 仅卖家可进卖家中心
  el('newProductBtn').addEventListener('click', () => openOp('newProduct', 0));
  document.querySelectorAll('.order-tab').forEach((tab) => {
    tab.addEventListener('click', () => {
      filter = tab.dataset.filter;
      document.querySelectorAll('.order-tab').forEach((item) => item.classList.toggle('active', item === tab));
      render();
    });
  });
  await refresh();
})();

async function refresh() {
  try {
    const [productList, reservations, orders, returns] = await Promise.all([
      getJson('/api/products'), getJson('/api/reservations'), getJson('/api/orders'), getJson('/api/returns')
    ]);
    products = {};
    for (const product of productList) products[product.id] = product;
    state.products = productList.filter((item) => item.sellerId === me.id).sort((a, b) => b.id - a.id);
    state.reservations = reservations.filter((item) => item.sellerId === me.id).sort((a, b) => b.id - a.id);
    state.orders = orders.filter((item) => item.sellerId === me.id).sort((a, b) => b.id - a.id);
    state.returns = returns.filter((item) => item.sellerId === me.id).sort((a, b) => b.id - a.id);
    setCount('countProduct', state.products.length);
    setCount('countReservation', state.reservations.length);
    setCount('countOrder', state.orders.length);
    setCount('countReturn', state.returns.length);
    render();
  } catch (error) {
    show('pageResult', 'bad', '✗ 请求失败：无法连接本地服务');
  }
}

function setCount(id, value) {
  const node = el(id);
  if (node) node.textContent = value;
}

function render() {
  const host = el('cardList');
  host.innerHTML = '';
  const cards = [];
  if (filter === 'product') state.products.forEach((item) => cards.push(productCard(item)));
  if (filter === 'reservation') state.reservations.forEach((item) => cards.push(reservationCard(item)));
  if (filter === 'order') state.orders.forEach((item) => cards.push(orderCard(item)));
  if (filter === 'return') state.returns.forEach((item) => cards.push(returnCard(item)));
  if (!cards.length) {
    const empty = document.createElement('div');
    empty.className = 'empty-card';
    empty.textContent = filter === 'product' ? '还没有商品，点击右上角「发布新商品」开始' : '暂无记录';
    host.appendChild(empty);
    return;
  }
  cards.forEach((card) => host.appendChild(card));
}

function productCard(p) {
  const status = PRODUCT_STATUS[p.status] || { text: '未知', kind: 'status-done' };
  const actions = [];
  if (p.status === 0 || p.status === 3 || p.status === 5) {
    actions.push({ text: '编辑资料', kind: 'btn-outline', run: () => openOp('editProduct', p.id) });
    actions.push({ text: '提交审核', kind: 'btn-primary', run: () => {
      doAction('/api/products/submit', { productId: p.id, version: p.version }, '✓ 已提交审核', refresh);
    } });
  }
  if (p.status === 3) {
    actions.push({ text: '恢复草稿', kind: 'btn-ghost', run: () => {
      doAction('/api/products/restore', { productId: p.id }, '✓ 已恢复为草稿', refresh);
    } });
  }
  if (p.status === 2) {
    actions.push({ text: '修改并重新审核', kind: 'btn-outline', run: () => openOp('editPublished', p.id) });
    actions.push({ text: '下架商品', kind: 'btn-outline', run: () => {
      if (!window.confirm('确定下架该商品？进行中的预约会被终止。')) return;
      doAction('/api/products/remove', { productId: p.id, version: p.version }, '✓ 商品已下架', refresh);
    } });
  }
  const hints = [
    '草稿可继续编辑，提交审核后由管理员处理',
    '审核中，暂不可编辑或预约',
    '已发布，买家可搜索与预约',
    '已下架，买家不可见，可重新编辑后提交审核',
    '已被管理员隐藏',
    '审核被驳回，请根据理由修改后再次提交'
  ];
  const info = [
    { text: '分类：' + (p.category || '—') + ' · 余量 ' + p.remaining + ' 件' },
    { text: p.description || '暂无描述' }
  ];
  if (p.status === 5 && p.rejectReason) {
    info.push({ text: '驳回理由：' + p.rejectReason, bold: true });
  }
  return makeCard({
    head: ['商品编号 PRD-' + String(p.id).padStart(4, '0')],
    status: status.text,
    statusKind: status.kind,
    title: p.title || '(未命名草稿)',
    emoji: emojiFor(p.category),
    grad: gradFor(p.id),
    info: info,
    amountLabel: '售价',
    amount: p.price,
    amountNote: '余量 ' + p.remaining + ' 件',
    actions: actions,
    foot: hints[p.status] || ''
  });
}

function reservationCard(r) {
  const product = products[r.commodityId] || {};
  const status = RES_STATUS[r.status] || { text: '未知', kind: 'status-done' };
  const actions = [];
  if (r.status === 0) {
    actions.push({ text: '确认预约', kind: 'btn-primary', run: () => openOp('confirmReservation', r.id, r.version) });
  }
  // 待确认：买家预约后 24 小时内要确认；已确认：买家需在 2 小时内付款
  const deadline = r.status === 0 ? deadlineAfter(r.createdAt, 24 * HOUR_MS)
                 : r.status === 1 ? deadlineAfter(r.confirmedAt, 2 * HOUR_MS) : 0;
  const hints = [
    '买家预约后 24 小时内需确认，剩余 {time}，超时自动取消并释放库存',
    '已确认，等待买家在 {time} 内付款',
    '交易已完成',
    '预约已取消，库存已释放'
  ];
  return makeCard({
    head: ['预约单号 RSV-' + String(r.id).padStart(4, '0')],
    status: status.text,
    statusKind: status.kind,
    title: product.title || ('商品 #' + r.commodityId),
    emoji: emojiFor(product.category),
    grad: gradFor(r.commodityId),
    info: [
      { text: '买家账号 #' + r.purchaserId + ' · 数量 ' + r.amount + ' 件' },
      { text: '商品 #' + r.commodityId }
    ],
    amountLabel: '预约单价',
    amount: r.commodityPrice,
    amountNote: '合计 ¥' + (Number(r.commodityPrice) * Number(r.amount)).toFixed(2),
    actions: actions,
    foot: hints[r.status] || '',
    footKind: r.status === 0 ? 'warn' : (r.status === 1 ? 'info' : ''),
    deadline: deadline
  });
}

function orderCard(o) {
  const product = products[o.commodityId] || {};
  const status = ORDER_STATUS[o.status] || { text: '未知', kind: 'status-done' };
  const actions = [];
  if (o.status === 1) {
    actions.push({ text: '发货', kind: 'btn-primary', run: () => {
      doAction('/api/orders/ship', { orderId: o.id, version: o.version }, '✓ 已发货', refresh);
    } });
  }
  // 待付款用 payDeadline；付款后 7 天内发货；发货后 7 天收货窗口；完成后 7 天退货窗口
  const deadline = o.status === 0 ? (Number(o.payDeadline) || 0)
                 : o.status === 1 ? deadlineAfter(o.paidAt, 7 * DAY_MS)
                 : o.status === 2 ? deadlineAfter(o.shippedAt, 7 * DAY_MS)
                 : o.status === 3 ? deadlineAfter(o.receivedAt, 7 * DAY_MS) : 0;
  const hints = [
    '等待买家在 {time} 内付款',
    '买家已付款，请在 {time} 内发货，超时自动关闭并退款',
    '已发货，等待买家在 {time} 内确认收货',
    '交易完成，货款已结算；买家可在 {time} 内申请退货',
    '订单已关闭',
    '买家已退货，货款已退回'
  ];
  return makeCard({
    head: ['订单号 ORD-' + String(o.id).padStart(6, '0')],
    status: status.text,
    statusKind: status.kind,
    title: product.title || ('商品 #' + o.commodityId),
    emoji: emojiFor(product.category),
    grad: gradFor(o.commodityId),
    info: [
      { text: '买家账号 #' + o.buyerId + ' · 数量 ' + o.amount + ' 件' },
      { text: '商品 #' + o.commodityId + ' · 平台资金托管' }
    ],
    amountLabel: '成交金额',
    amount: o.totalPrice,
    amountNote: o.status === 3 ? '已结算到您的余额' : '货款由平台托管中',
    actions: actions,
    foot: hints[o.status] || '',
    footKind: o.status === 1 ? 'warn' : o.status === 2 ? 'info' : '',
    deadline: deadline
  });
}

function returnCard(r) {
  const order = state.orders.find((item) => item.id === r.orderId) || {};
  const product = products[order.commodityId] || {};
  const status = RETURN_STATUS[r.status] || { text: '未知', kind: 'status-done' };
  const actions = [];
  if (r.status === 8) {
    actions.push({ text: '确认收到退货', kind: 'btn-primary', run: () => {
      if (!window.confirm('确认已收到买家退回的商品？货款将从您的余额扣回并退给买家。')) return;
      doAction('/api/returns/received', { returnId: r.id }, '✓ 已确认收到退货，退款完成', refresh);
    } });
  }
  // 审核通过后买家需在 7 天内寄回
  const deadline = r.status === 1 ? deadlineAfter(r.approveAt, 7 * DAY_MS) : 0;
  const hints = [
    '等待管理员审核',
    '已通过，等待买家在 {time} 内寄回',
    '买家已寄出，等待管理员确认送达',
    '买家已寄回，等待管理员确认送达',
    '退款处理中',
    '已退款给买家',
    '退货申请被驳回，交易维持',
    '退货流程已关闭，交易维持',
    '管理员已确认送达，请确认收到退货'
  ];
  return makeCard({
    head: ['退货单号 RET-' + String(r.id).padStart(4, '0'), '订单 #' + r.orderId],
    status: status.text,
    statusKind: status.kind,
    title: product.title || ('订单 #' + r.orderId),
    emoji: emojiFor(product.category),
    grad: gradFor(order.commodityId || r.id),
    info: [
      { text: '买家账号 #' + r.buyerId + ' · 理由：' + (r.reason || '—') },
      { text: r.trackingNo ? '快递单号：' + r.trackingNo : '买家尚未填写快递单号' }
    ],
    amountLabel: '退款金额',
    amount: order.totalPrice || 0,
    amountNote: r.status === 5 ? '已从您的余额扣回' : '退款来自平台托管或卖家余额',
    actions: actions,
    foot: hints[r.status] || '',
    footKind: r.status === 3 ? 'warn' : (r.status === 1 ? 'info' : ''),
    deadline: deadline
  });
}

async function doAction(path, payload, okText, after) {
  const data = await post(path, payload);
  show('pageResult', data.ok ? 'good' : 'bad', data.ok ? okText : describe(data));
  if (!data.ok && data.code === 6) {
    // 旧页面版本冲突：1 秒内提示并刷新到最新数据（REQ-019）
    show('pageResult', 'bad', '页面已过期，1 秒后自动刷新…');
    setTimeout(() => location.reload(), 1000);
    return data;
  }
  if (data.ok) {
    await refresh();
    await refreshMe();
  }
  return data;
}
)JS");
}

std::string WebUI::adminPage() const {
    return pageHtml("管理后台", "admin", R"BODY(
  <nav class="crumb"><span>首页</span><span class="sep">/</span><span class="current">管理后台</span></nav>
  <div class="orders-head">
    <div>
      <h1 class="page-title">管理后台</h1>
      <p>审核商品、处理退货裁决、下架违规商品。</p>
    </div>
    <button class="btn btn-outline btn-sm" type="button" id="refreshBtn">刷新</button>
  </div>
  <p id="pageResult" class="result" hidden></p>
  <div class="summary-strip">
    <div class="summary-tile primary"><span>平台托管中</span><b id="escrowValue">¥0.00</b></div>
    <div class="summary-tile"><span>待审核申请</span><b id="pendingReviews">0</b></div>
    <div class="summary-tile"><span>待处理退货</span><b id="pendingReturns">0</b></div>
  </div>
  <div class="order-tabs">
    <span class="order-tab active" data-filter="review">审核 <span class="tab-count" id="countReview">0</span></span>
    <span class="order-tab" data-filter="return">退货裁决 <span class="tab-count" id="countReturn">0</span></span>
    <span class="order-tab" data-filter="product">商品 <span class="tab-count" id="countProduct">0</span></span>
    <span class="order-tab" data-filter="order">订单 <span class="tab-count" id="countOrder">0</span></span>
    <span class="order-tab" data-filter="ticket">工单 <span class="tab-count" id="countTicket">0</span></span>
    <span class="order-tab" data-filter="audit">审计 <span class="tab-count" id="countAudit">0</span></span>
  </div>
  <div id="cardList"></div>
)BODY", R"JS(
const PRODUCT_STATUS = [
  { text: '草稿', kind: 'status-done' },
  { text: '审核中', kind: 'status-warn' },
  { text: '已发布', kind: 'status-ship' },
  { text: '已下架', kind: 'status-bad' },
  { text: '已隐藏', kind: 'status-bad' },
  { text: '审核驳回', kind: 'status-bad' }
];
const REVIEW_STATUS = [
  { text: '待审核', kind: 'status-warn' },
  { text: '已通过', kind: 'status-done' },
  { text: '已驳回', kind: 'status-bad' }
];
const REVIEW_TYPE = ['新发布', '修改'];
const RETURN_STATUS = [
  { text: '待审核', kind: 'status-warn' },
  { text: '已通过 · 待寄回', kind: 'status-info' },
  { text: '买家已寄出', kind: 'status-ship' },
  { text: '已寄回 · 待管理员确认送达', kind: 'status-ship' },
  { text: '已确认 · 退款中', kind: 'status-done' },
  { text: '已退款', kind: 'status-done' },
  { text: '已驳回', kind: 'status-bad' },
  { text: '已关闭', kind: 'status-bad' },
  { text: '已确认送达 · 待卖家收货', kind: 'status-ship' }
];
const ORDER_STATUS = [
  { text: '待付款', kind: 'status-warn' },
  { text: '待发货', kind: 'status-warn' },
  { text: '待收货', kind: 'status-ship' },
  { text: '已完成', kind: 'status-done' },
  { text: '已关闭', kind: 'status-bad' },
  { text: '已退货', kind: 'status-bad' }
];

let products = {};
let state = { reviews: [], returns: [], products: [], orders: [], tickets: [], audit: [] };
let filter = 'review';

(async function init() {
  const me = await bootNav();
  if (!me) return;
  if (!(me.role & 4)) { location.href = '/products'; return; }  // 仅管理员可进管理后台
  el('refreshBtn').addEventListener('click', refresh);
  document.querySelectorAll('.order-tab').forEach((tab) => {
    tab.addEventListener('click', () => {
      filter = tab.dataset.filter;
      document.querySelectorAll('.order-tab').forEach((item) => item.classList.toggle('active', item === tab));
      render();
    });
  });
  await refresh();
})();

async function refresh() {
  try {
    const [productList, reviews, returns, orders, escrow, tickets, audit] = await Promise.all([
      getJson('/api/products'), getJson('/api/reviews'), getJson('/api/returns'),
      getJson('/api/orders'), getJson('/api/escrow'), getJson('/api/tickets'),
      getJson('/api/audit')
    ]);
    products = {};
    for (const product of productList) products[product.id] = product;
    state.reviews = reviews.slice().sort((a, b) => b.id - a.id);
    state.returns = returns.slice().sort((a, b) => b.id - a.id);
    state.products = productList.slice().sort((a, b) => b.id - a.id);
    state.orders = orders.slice().sort((a, b) => b.id - a.id);
    state.tickets = (tickets.items || []).sort((a, b) => b.id - a.id);
    state.audit = (audit.items || []).slice(0, 100);
    el('escrowValue').textContent = '¥' + Number(escrow.balance || 0).toFixed(2);
    el('pendingReviews').textContent = state.reviews.filter((item) => item.status === 0).length;
    el('pendingReturns').textContent = state.returns.filter((item) => item.status === 0).length;
    setCount('countReview', state.reviews.length);
    setCount('countReturn', state.returns.length);
    setCount('countProduct', state.products.length);
    setCount('countOrder', state.orders.length);
    setCount('countTicket', state.tickets.length);
    setCount('countAudit', state.audit.length);
    render();
  } catch (error) {
    show('pageResult', 'bad', '✗ 请求失败：无法连接本地服务');
  }
}

function setCount(id, value) {
  const node = el(id);
  if (node) node.textContent = value;
}

function render() {
  const host = el('cardList');
  host.innerHTML = '';
  const cards = [];
  if (filter === 'review') state.reviews.forEach((item) => cards.push(reviewCard(item)));
  if (filter === 'return') state.returns.forEach((item) => cards.push(returnCard(item)));
  if (filter === 'product') state.products.forEach((item) => cards.push(productCard(item)));
  if (filter === 'order') state.orders.forEach((item) => cards.push(orderCard(item)));
  if (filter === 'ticket') state.tickets.forEach((item) => cards.push(ticketCard(item)));
  if (filter === 'audit') state.audit.forEach((item) => cards.push(auditCard(item)));
  if (!cards.length) {
    const empty = document.createElement('div');
    empty.className = 'empty-card';
    empty.textContent = '暂无数据';
    host.appendChild(empty);
    return;
  }
  cards.forEach((card) => host.appendChild(card));
}

function reviewCard(r) {
  const product = products[r.productId] || {};
  const status = REVIEW_STATUS[r.status] || { text: '未知', kind: 'status-done' };
  const actions = [];
  if (r.status === 0) {
    actions.push({ text: '通过', kind: 'btn-primary', run: () => {
      doAction('/api/review', { reviewApplicationId: r.id, approval: true, reason: '' }, '✓ 审核已通过', refresh);
    } });
    actions.push({ text: '驳回', kind: 'btn-outline', run: () => openOp('review', r.id) });
  }
  return makeCard({
    head: ['审核申请 REV-' + String(r.id).padStart(4, '0'), '商品 #' + r.productId],
    status: status.text,
    statusKind: status.kind,
    title: product.title || ('商品 #' + r.productId),
    emoji: emojiFor(product.category),
    grad: gradFor(r.productId),
    info: [
      { text: '类型：' + (REVIEW_TYPE[r.type] || '—') + ' · 卖家账号 #' + r.sellerId },
      { text: r.rejectReason ? '驳回理由：' + r.rejectReason : '等待管理员给出结论' }
    ],
    amountLabel: '商品售价',
    amount: product.price || 0,
    amountNote: '余量 ' + (product.remaining === undefined ? '—' : product.remaining) + ' 件',
    actions: actions,
    foot: r.status === 0 ? '审核通过后商品立即对买家可见' : '该申请已处理'
  });
}

function productCard(p) {
  const status = PRODUCT_STATUS[p.status] || { text: '未知', kind: 'status-done' };
  const actions = [];
  if (p.status === 2) {
    actions.push({ text: '违规隐藏', kind: 'btn-primary', run: () => {
      if (!window.confirm('判定违规并隐藏？进行中的预约会被终止。')) return;
      doAction('/api/products/hide', { productId: p.id }, '✓ 商品已隐藏', refresh);
    } });
    actions.push({ text: '下架商品', kind: 'btn-outline', run: () => {
      if (!window.confirm('确定下架该商品？进行中的预约会被终止。')) return;
      doAction('/api/products/remove', { productId: p.id, version: p.version }, '✓ 商品已下架', refresh);
    } });
  }
  if (p.status === 4) {
    actions.push({ text: '恢复为草稿', kind: 'btn-primary', run: () => {
      doAction('/api/products/restore', { productId: p.id }, '✓ 已恢复为草稿', refresh);
    } });
  }
  const info = [
    { text: '卖家账号 #' + p.sellerId + ' · 分类 ' + (p.category || '—') },
    { text: '余量 ' + p.remaining + ' 件 · ' + (p.description || '暂无描述') }
  ];
  if (p.rejectReason) info.push({ text: '驳回理由：' + p.rejectReason, bold: true });
  return makeCard({
    head: ['商品编号 PRD-' + String(p.id).padStart(4, '0')],
    status: status.text,
    statusKind: status.kind,
    title: p.title || '(未命名草稿)',
    emoji: emojiFor(p.category),
    grad: gradFor(p.id),
    info: info,
    amountLabel: '售价',
    amount: p.price,
    amountNote: '余量 ' + p.remaining + ' 件',
    actions: actions,
    foot: p.status === 2 ? '已发布商品可被搜索与预约' : ''
  });
}

function returnCard(r) {
  const order = state.orders.find((item) => item.id === r.orderId) || {};
  const product = products[order.commodityId] || {};
  const status = RETURN_STATUS[r.status] || { text: '未知', kind: 'status-done' };
  const actions = [];
  if (r.status === 0) {
    actions.push({ text: '通过', kind: 'btn-primary', run: () => {
      doAction('/api/returns/review', { returnId: r.id, approval: true, reason: '' }, '✓ 已通过退货申请', refresh);
    } });
    actions.push({ text: '驳回', kind: 'btn-outline', run: () => openOp('returnReview', r.id) });
  }
  if (r.status === 3) {
    actions.push({ text: '确认快递送达', kind: 'btn-primary', run: () => {
      doAction('/api/returns/arrival', { returnId: r.id }, '✓ 已确认快递送达', refresh);
    } });
  }
  return makeCard({
    head: ['退货单号 RET-' + String(r.id).padStart(4, '0'), '订单 #' + r.orderId],
    status: status.text,
    statusKind: status.kind,
    title: product.title || ('订单 #' + r.orderId),
    emoji: emojiFor(product.category),
    grad: gradFor(order.commodityId || r.id),
    info: [
      { text: '买家 #' + r.buyerId + ' · 理由：' + (r.reason || '—') },
      { text: r.trackingNo ? '快递单号：' + r.trackingNo : '买家尚未填写快递单号' }
    ],
    amountLabel: '退款金额',
    amount: order.totalPrice || 0,
    amountNote: '退款来源：托管货款或卖家余额',
    actions: actions,
    foot: returnHint(r),
    footKind: r.status === 1 ? 'info' : '',
    deadline: r.status === 1 ? deadlineAfter(r.approveAt, 7 * DAY_MS) : 0
  });
}

function returnHint(r) {
  const hints = [
    '通过后买家需在 7 天内寄回商品',
    '已通过，买家需在 {time} 内寄回商品，超时视为交易达成',
    '买家已寄出，等待管理员确认送达',
    '买家已寄回，等待管理员确认送达',
    '卖家已确认收到，退款处理中',
    '已退款完成',
    '退货申请已驳回',
    '退货流程已关闭',
    '已确认送达，等待卖家确认收货'
  ];
  return hints[r.status] || '';
}

function ticketCard(t) {
  const product = products[t.productId] || {};
  const actions = [];
  if (t.status !== 2) {
    actions.push({ text: '查看会话', kind: 'btn-primary', run: () => viewTicketConversation(t.id) });
    actions.push({ text: '关闭工单', kind: 'btn-outline', run: () => {
      doAction('/api/tickets/close', { ticketId: t.id }, '✓ 工单已关闭', refresh);
    } });
  }
  const statusText = ['待处理', '处理中', '已关闭'][t.status] || '未知';
  return makeCard({
    head: ['工单 TKT-' + String(t.id).padStart(4, '0'), '商品 #' + t.productId],
    status: statusText,
    statusKind: t.status === 0 ? 'status-warn' : 'status-done',
    title: product.title || ('商品 #' + t.productId),
    emoji: emojiFor(product.category),
    grad: gradFor(t.productId),
    info: [
      { text: '举报人 #' + t.reporterId + ' · 买家 #' + t.buyerId + ' · 卖家 #' + t.sellerId },
      { text: '理由：' + (t.reason || '—') }
    ],
    amountLabel: '商品售价',
    amount: product.price || 0,
    amountNote: '仅可查看该商品下买卖双方会话',
    actions: actions,
    foot: t.status === 2 ? '工单已关闭' : '凭工单只读查看会话，操作已写审计日志'
  });
}

function auditCard(a) {
  const card = document.createElement('article');
  card.className = 'order-card';
  const head = document.createElement('div');
  head.className = 'order-card-head';
  head.textContent = '#' + a.id + ' · ' + new Date(Number(a.at)).toLocaleString();
  const body = document.createElement('div');
  body.className = 'order-card-body';
  const info = document.createElement('div');
  info.className = 'op-info';
  const title = document.createElement('h3');
  title.textContent = a.action + ' · ' + a.targetType + ' #' + a.targetId;
  const detail = document.createElement('p');
  detail.className = 'op-spec';
  detail.textContent = '操作人 #' + a.actorId + ' · ' + (a.detail || '—');
  info.append(title, detail);
  body.appendChild(info);
  card.append(head, body);
  return card;
}

async function viewTicketConversation(ticketId) {
  const data = await getJson('/api/moderation/conversation?ticketId=' + ticketId);
  if (!data.ok) { show('pageResult', 'bad', describe(data)); return; }
  const lines = (data.items || []).map((m) => '#' + m.senderId + ': ' + m.content).join('\n');
  const host = el('pageResult');
  host.hidden = false;
  host.className = 'result';
  host.style.whiteSpace = 'pre-wrap';
  host.textContent = lines || '该会话暂无消息';
}

function orderCard(o) {
  const product = products[o.commodityId] || {};
  const status = ORDER_STATUS[o.status] || { text: '未知', kind: 'status-done' };
  const actions = [];
  // 商品下架/隐藏后，已产生的交易由管理员裁决（REQ-010）
  if (o.status === 1 || o.status === 2 || o.status === 3) {
    actions.push({ text: '保留交易', kind: 'btn-outline', run: () => {
      const note = window.prompt('裁决说明（可空）：', '') || '';
      doAction('/api/admin/orders/resolve', { orderId: o.id, continueTrade: true, note: note },
               '✓ 已裁决继续交易', refresh);
    } });
    actions.push({ text: '终止并退款', kind: 'btn-primary', run: () => {
      const note = window.prompt('终止交易理由（必填）：', '商品违规下架');
      if (!note) return;
      if (!window.confirm('终止交易并将托管货款退还给买家？')) return;
      doAction('/api/admin/orders/resolve', { orderId: o.id, continueTrade: false, note: note },
               '✓ 交易已终止并退款', refresh);
    } });
  }
  // 待付款用 payDeadline；待发货 / 待收货各 7 天；完成后 7 天退货窗口
  const deadline = o.status === 0 ? (Number(o.payDeadline) || 0)
                 : o.status === 1 ? deadlineAfter(o.paidAt, 7 * DAY_MS)
                 : o.status === 2 ? deadlineAfter(o.shippedAt, 7 * DAY_MS)
                 : o.status === 3 ? deadlineAfter(o.receivedAt, 7 * DAY_MS) : 0;
  const hints = [
    '买家需在 {time} 内完成付款',
    '卖家需在 {time} 内发货，超时自动退款关闭',
    '买家需在 {time} 内确认收货，超时自动打款给卖家',
    '交易已完成，买家可在 {time} 内申请退货',
    '订单已关闭',
    '订单已退货'
  ];
  return makeCard({
    head: ['订单号 ORD-' + String(o.id).padStart(6, '0')],
    status: status.text,
    statusKind: status.kind,
    title: product.title || ('商品 #' + o.commodityId),
    emoji: emojiFor(product.category),
    grad: gradFor(o.commodityId),
    info: [
      { text: '买家 #' + o.buyerId + ' · 卖家 #' + o.sellerId + ' · 数量 ' + o.amount },
      { text: '商品 #' + o.commodityId + ' · 平台资金托管' }
    ],
    amountLabel: '订单金额',
    amount: o.totalPrice,
    amountNote: o.status === 3 ? '已结算给卖家' : '托管中或已退款',
    actions: actions,
    foot: hints[o.status] || '',
    footKind: o.status === 1 || o.status === 2 ? 'info' : '',
    deadline: deadline
  });
}

async function doAction(path, payload, okText, after) {
  const data = await post(path, payload);
  show('pageResult', data.ok ? 'good' : 'bad', data.ok ? okText : describe(data));
  if (!data.ok && data.code === 6) {
    // 旧页面版本冲突：1 秒内提示并刷新到最新数据（REQ-019）
    show('pageResult', 'bad', '页面已过期，1 秒后自动刷新…');
    setTimeout(() => location.reload(), 1000);
    return data;
  }
  if (data.ok) {
    await refresh();
    await refreshMe();
  }
  return data;
}
)JS");
}

std::string WebUI::opPage() const {
    return pageHtml("操作", "account", R"BODY(
  <nav class="crumb"><span>首页</span><span class="sep">/</span><span class="current">填写信息</span></nav>
  <div class="op-shell">
    <section class="card">
      <h2 id="opTitle">操作</h2>
      <p class="hint" id="opHint">请填写必要信息后确认。</p>
      <form id="opForm" class="op-fields" style="margin-top:18px"></form>
      <p id="pageResult" class="result" hidden></p>
      <div class="op-actions">
        <a class="btn btn-outline" id="cancelBtn" href="/">取消</a>
        <button class="btn btn-primary" type="submit" form="opForm">确认</button>
      </div>
    </section>
  </div>
)BODY", R"JS(
const OPS = {
  return: {
    title: '申请退货', hint: '提交后由管理员审核，审核通过后请在 7 天内寄回商品。',
    back: '/orders',
    fields: [{ name: 'reason', label: '退货理由', type: 'textarea', value: '商品与描述不符' }],
    submit: (values) => post('/api/returns', { orderId: Number(values.id), reason: values.reason })
  },
  tracking: {
    title: '填写快递单号', hint: '请填写寄回商品的快递单号，卖家确认收到后完成退款。',
    back: '/orders',
    fields: [{ name: 'trackingNo', label: '快递单号', value: '' }],
    submit: (values) => post('/api/returns/delivered', { returnId: Number(values.id), trackingNo: values.trackingNo })
  },
  confirmReservation: {
    title: '确认预约', hint: '可修改成交价格，填写 -1 表示维持原价。',
    back: '/seller',
    fields: [{ name: 'changedPrice', label: '新价格（-1 不修改）', type: 'number', value: '-1' }],
    submit: (values) => post('/api/reservations/confirm', {
      reservationId: Number(values.id), changedPrice: Number(values.changedPrice),
      version: values.version
    })
  },
  review: {
    title: '商品审核', hint: '选择结论；驳回时必须填写理由。',
    back: '/admin',
    fields: [
      { name: 'approval', label: '结论', type: 'select', options: [['true', '通过'], ['false', '驳回']] },
      { name: 'reason', label: '驳回理由', type: 'textarea', value: '' }
    ],
    submit: (values) => post('/api/review', {
      reviewApplicationId: Number(values.id), approval: values.approval === 'true', reason: values.reason
    })
  },
  returnReview: {
    title: '退货裁决', hint: '选择结论；驳回时必须填写理由。',
    back: '/admin',
    fields: [
      { name: 'approval', label: '结论', type: 'select', options: [['true', '通过'], ['false', '驳回']] },
      { name: 'reason', label: '审核意见', type: 'textarea', value: '' }
    ],
    submit: (values) => post('/api/returns/review', {
      returnId: Number(values.id), approval: values.approval === 'true', reason: values.reason
    })
  },
  newProduct: {
    title: '发布新商品', hint: '保存为草稿后可在卖家中心提交审核。',
    back: '/seller',
    fields: [
      { name: 'title', label: '标题', value: '' },
      { name: 'description', label: '描述', value: '' },
      { name: 'category', label: '分类', value: '' },
      { name: 'price', label: '价格', type: 'number', value: '0' },
      { name: 'remaining', label: '余量', type: 'number', value: '1' }
    ],
    submit: async (values) => {
      const created = await post('/api/products', {});
      if (!created.ok) return created;
      return post('/api/products/draft', {
        productId: created.productId, title: values.title, description: values.description,
        category: values.category, price: Number(values.price), remaining: Number(values.remaining)
      });
    }
  },
  editProduct: {
    title: '编辑商品', hint: '仅草稿与已下架商品可编辑，保存后仍为草稿。',
    back: '/seller',
    prefill: async (id) => {
      const list = await getJson('/api/products');
      return list.find((item) => item.id === id) || null;
    },
    fields: [
      { name: 'title', label: '标题', value: '' },
      { name: 'description', label: '描述', value: '' },
      { name: 'category', label: '分类', value: '' },
      { name: 'price', label: '价格', type: 'number', value: '0' },
      { name: 'remaining', label: '余量', type: 'number', value: '1' }
    ],
    submit: (values) => post('/api/products/draft', {
      productId: Number(values.id), title: values.title, description: values.description,
      category: values.category, price: Number(values.price), remaining: Number(values.remaining),
      version: values.version
    })
  },
  editPublished: {
    title: '修改已发布商品', hint: '提交后进入审核，审核期间商品对买家不可见，已有预约会被终止。',
    back: '/seller',
    prefill: async (id) => {
      const list = await getJson('/api/products');
      return list.find((item) => item.id === id) || null;
    },
    fields: [
      { name: 'title', label: '标题', value: '' },
      { name: 'description', label: '描述', value: '' },
      { name: 'category', label: '分类', value: '' },
      { name: 'price', label: '价格', type: 'number', value: '0' },
      { name: 'remaining', label: '余量', type: 'number', value: '1' }
    ],
    submit: (values) => post('/api/products/modify', {
      productId: Number(values.id), title: values.title, description: values.description,
      category: values.category, price: Number(values.price), remaining: Number(values.remaining),
      version: values.version
    })
  }
};

(async function init() {
  if (!(await bootNav())) return;
  const params = new URLSearchParams(location.search);
  const key = params.get('op') || '';
  const id = Number(params.get('id') || 0);
  const urlVersion = params.get('v');
  const spec = OPS[key];
  if (!spec) {
    el('opTitle').textContent = '未知操作';
    el('opHint').textContent = '请从对应中心点击按钮进入。';
    el('opForm').hidden = true;
    return;
  }
  document.title = spec.title + ' · 流转二手';
  el('opTitle').textContent = spec.title;
  el('opHint').textContent = spec.hint || '';
  el('cancelBtn').href = spec.back || '/';

  let source = null;
  if (spec.prefill && id) {
    try { source = await spec.prefill(id); } catch (error) { source = null; }
  }
  buildForm(spec, id, source);

  el('opForm').addEventListener('submit', async (event) => {
    event.preventDefault();
    // 版本号来源：URL 参数（列表卡片带入）或 prefill 得到的商品快照
    let version = urlVersion !== null ? Number(urlVersion) : -1;
    if (source && source.version !== undefined) version = Number(source.version);
    const values = { id: id, version: version };
    spec.fields.forEach((field) => {
      const node = el('op_' + field.name);
      values[field.name] = node ? node.value : '';
    });
    const data = await spec.submit(values);
    if (!data.ok) {
      show('pageResult', 'bad', describe(data));
      if (data.code === 6) {
        show('pageResult', 'bad', '页面已过期，1 秒后自动刷新…');
        setTimeout(() => location.reload(), 1000);
      }
      return;
    }
    show('pageResult', 'good', '✓ 操作成功，正在返回…');
    setTimeout(() => { location.href = spec.back || '/'; }, 700);
  });
})();

function buildForm(spec, id, source) {
  const host = el('opForm');
  host.innerHTML = '';
  spec.fields.forEach((field) => {
    const label = document.createElement('label');
    label.className = 'field';
    label.textContent = field.label;
    let node = null;
    if (field.type === 'select') {
      node = document.createElement('select');
      field.options.forEach((pair) => {
        const option = document.createElement('option');
        option.value = pair[0];
        option.textContent = pair[1];
        node.appendChild(option);
      });
    } else if (field.type === 'textarea') {
      node = document.createElement('textarea');
    } else {
      node = document.createElement('input');
      node.type = field.type || 'text';
      if (field.type === 'number') node.step = '0.01';
    }
    node.id = 'op_' + field.name;
    let initial = field.value !== undefined ? field.value : '';
    if (source && source[field.name] !== undefined) initial = source[field.name];
    if (field.name === 'reason') initial = '';
    node.value = initial;
    label.appendChild(node);
    host.appendChild(label);
  });
}
)JS");
}

std::string WebUI::messagesPage() const {
    return pageHtml("消息", "messages", R"BODY(
  <nav class="crumb"><span>首页</span><span class="sep">/</span><span class="current">消息</span></nav>
  <div class="page-head">
    <div>
      <h1 class="page-title">消息</h1>
      <p class="hint">买卖双方就商品沟通，同一商品同一买家的会话唯一，消息保留 30 天。</p>
    </div>
    <button class="btn btn-outline btn-sm" type="button" id="refreshBtn">刷新</button>
  </div>
  <p id="pageResult" class="result" hidden></p>
  <div class="chat-layout">
    <aside class="card">
      <h2>会话</h2>
      <ul id="convList" class="conv-list"><li class="empty">暂无会话</li></ul>
    </aside>
    <section class="card msg-pane">
      <div class="msg-head">
        <h2 id="msgTitle">请选择会话</h2>
        <span id="msgSub" class="hint"></span>
      </div>
      <div id="msgList" class="msg-list"><p class="empty">暂无消息</p></div>
      <form id="msgForm" class="composer">
        <input id="msgInput" placeholder="输入消息…" autocomplete="off" maxlength="2000">
        <button class="btn btn-primary" type="submit">发送</button>
      </form>
    </section>
  </div>
)BODY", R"JS(
let me = null;
let currentId = 0;
let conversations = [];

(async function init() {
  me = await bootNav();
  if (!me) return;
  el('refreshBtn').addEventListener('click', loadConversations);
  el('msgForm').addEventListener('submit', sendMessage);
  await loadConversations();
  const cid = Number(new URLSearchParams(location.search).get('cid') || 0);
  if (cid) {
    await selectConversation(cid);
  } else if (conversations.length) {
    await selectConversation(conversations[0].id);
  }
  setInterval(() => { if (currentId) loadMessages(); }, 5000);
})();

async function loadConversations() {
  try {
    const data = await getJson('/api/conversations');
    if (!data.ok) {
      show('pageResult', 'bad', describe(data));
      return;
    }
    conversations = data.items;
    renderConversations();
  } catch (error) {
    show('pageResult', 'bad', '✗ 请求失败：无法连接本地服务');
  }
}

function renderConversations() {
  const host = el('convList');
  host.innerHTML = '';
  if (!conversations.length) {
    const li = document.createElement('li');
    li.className = 'empty';
    li.textContent = '暂无会话，去商品页点「联系卖家」发起';
    host.appendChild(li);
    return;
  }
  for (const conv of conversations) {
    const li = document.createElement('li');
    li.className = 'conv-item' + (conv.id === currentId ? ' active' : '');
    const title = document.createElement('div');
    title.className = 'conv-title';
    title.textContent = '会话 #' + conv.id + ' · 商品 ' + conv.productId;
    const sub = document.createElement('div');
    sub.className = 'conv-sub';
    sub.textContent = '买家 ' + conv.buyerId + ' · 卖家 ' + conv.sellerId
      + ' · 最近活跃 ' + fmtTime(conv.lastMessageAt || conv.createdAt);
    li.append(title, sub);
    li.addEventListener('click', () => selectConversation(conv.id));
    host.appendChild(li);
  }
}

async function selectConversation(id) {
  currentId = id;
  renderConversations();
  const conv = conversations.find((item) => item.id === id);
  el('msgTitle').textContent = '会话 #' + id + (conv ? ' · 商品 ' + conv.productId : '');
  el('msgSub').textContent = conv ? '买家 ' + conv.buyerId + ' · 卖家 ' + conv.sellerId : '';
  await loadMessages();
}

async function loadMessages() {
  try {
    const data = await getJson('/api/messages?conversationId=' + currentId);
    if (!data.ok) {
      show('pageResult', 'bad', describe(data));
      return;
    }
    renderMessages(data.items);
  } catch (error) {
    show('pageResult', 'bad', '✗ 请求失败：无法连接本地服务');
  }
}

function renderMessages(items) {
  const host = el('msgList');
  host.innerHTML = '';
  if (!items.length) {
    const empty = document.createElement('p');
    empty.className = 'empty';
    empty.textContent = '还没有消息，打个招呼吧';
    host.appendChild(empty);
    return;
  }
  for (const msg of items) {
    const row = document.createElement('div');
    row.className = 'msg-row' + (msg.senderId === me.id ? ' mine' : '');
    const bubble = document.createElement('div');
    bubble.className = 'bubble';
    bubble.textContent = msg.kind === 1 ? '[图片] ' + msg.content : msg.content;
    const meta = document.createElement('div');
    meta.className = 'msg-meta';
    meta.textContent = '#' + msg.senderId + ' · ' + fmtTime(msg.sentAt);
    row.append(bubble, meta);
    host.appendChild(row);
  }
  host.scrollTop = host.scrollHeight;
}

async function sendMessage(event) {
  event.preventDefault();
  if (!currentId) {
    show('pageResult', 'bad', '请先在左侧选择一个会话');
    return;
  }
  const content = val('msgInput').trim();
  if (!content) {
    show('pageResult', 'bad', '消息内容不能为空');
    return;
  }
  const data = await post('/api/messages', { conversationId: currentId, kind: 'text', content: content });
  if (!data.ok) {
    show('pageResult', 'bad', describe(data));
    return;
  }
  el('msgInput').value = '';
  el('pageResult').hidden = true;
  await loadMessages();
  await loadConversations();
}
)JS");
}

std::string WebUI::accountPage() const {
    return pageHtml("测试准备", "account", R"BODY(
  <nav class="crumb"><span>首页</span><span class="sep">/</span><span class="current">测试准备</span></nav>
  <div class="page-head">
    <div>
      <h1 class="page-title">测试准备</h1>
      <p class="hint">管理员可创建账号、调整排序权重；所有用户可充值并查看站内通知。</p>
    </div>
  </div>
  <p id="pageResult" class="result" hidden></p>
  <div class="workbench">
    <div class="stack">
      <section class="card" data-role="admin">
        <h2>创建账号（仅管理员）</h2>
        <p class="role-note">管理员账号由系统预置，不开放自助注册。</p>
        <form id="accountForm">
          <div class="row3">
            <label class="field">用户名<input id="accName" value="seller01"></label>
            <label class="field">密码<input id="accPass" value="passw0rd"></label>
            <label class="field">角色
              <select id="accRole">
                <option value="2">卖家</option>
                <option value="1">买家</option>
                <option value="3">买家 + 卖家</option>
                <option value="4">管理员</option>
              </select>
            </label>
          </div>
          <button class="btn btn-primary" type="submit">创建账号</button>
        </form>
      </section>
      <section class="card">
        <h2>账户充值</h2>
        <form id="balanceForm">
          <label class="field">充值金额<input id="balanceAmount" type="number" min="0.01" step="0.01" value="1000"></label>
          <button class="btn btn-outline" type="submit">充值</button>
        </form>
      </section>
      <section class="card" data-role="admin">
        <h2>综合排序权重</h2>
        <p class="role-note">四项之和须为 1；默认 0.5 / 0.2 / 0.1 / 0.2。</p>
        <form id="scoreForm">
          <div class="row">
            <label class="field">匹配度<input id="wMatch" type="number" step="0.01" value="0.5"></label>
            <label class="field">近期评价<input id="wRating" type="number" step="0.01" value="0.2"></label>
          </div>
          <div class="row">
            <label class="field">浏览量<input id="wView" type="number" step="0.01" value="0.1"></label>
            <label class="field">销量<input id="wSales" type="number" step="0.01" value="0.2"></label>
          </div>
          <button class="btn btn-outline" type="submit">保存权重</button>
        </form>
      </section>
    </div>
    <div class="stack">
      <section class="card">
        <h2>站内通知 <button class="btn btn-ghost btn-sm" id="readAllBtn" type="button">全部已读</button></h2>
        <ul id="notifList" class="list"><li class="empty">暂无通知</li></ul>
      </section>
      <section class="card" data-role="admin">
        <h2>本次会话已注册</h2>
        <ul id="users" class="list"><li class="empty">还没有注册账号</li></ul>
      </section>
    </div>
  </div>
)BODY", R"JS(
let me = null;

(async function init() {
  me = await bootNav();
  if (!me) return;

  el('balanceForm').addEventListener('submit', async (event) => {
    event.preventDefault();
    const data = await post('/api/account/recharge', { amount: num('balanceAmount') });
    show('pageResult', data.ok ? 'good' : 'bad',
         data.ok ? '✓ 充值成功，当前余额 ¥' + Number(data.balance).toFixed(2) : describe(data));
    if (data.ok) await refreshMe();
  });

  if (me.role & 4) {
    el('accountForm').addEventListener('submit', async (event) => {
      event.preventDefault();
      const data = await post('/api/dev/account', {
        username: val('accName'), password: val('accPass'), role: num('accRole')
      });
      show('pageResult', data.ok ? 'good' : 'bad',
           data.ok ? '✓ 创建成功：' + data.username + '（id=' + data.id + '）' : describe(data));
      if (data.ok) await refreshUsers();
    });
    el('scoreForm').addEventListener('submit', async (event) => {
      event.preventDefault();
      const data = await post('/api/score-config', {
        matchWeight: num('wMatch'), ratingWeight: num('wRating'),
        viewWeight: num('wView'), salesWeight: num('wSales')
      });
      show('pageResult', data.ok ? 'good' : 'bad', data.ok ? '✓ 权重已保存' : describe(data));
    });
    await refreshUsers();
    await loadScoreConfig();
  }

  el('readAllBtn').addEventListener('click', async () => {
    await post('/api/notifications/read', {});
    await refreshNotifications();
  });
  await refreshNotifications();
  setInterval(refreshNotifications, 5000);
})();

async function refreshUsers() {
  try {
    const users = await getJson('/api/users');
    renderRows('users', users, (user) => ['#' + user.id, '  ', user.username]);
  } catch (error) {
    show('pageResult', 'bad', '✗ 请求失败：无法连接本地服务');
  }
}

async function loadScoreConfig() {
  try {
    const data = await getJson('/api/score-config');
    if (!data.ok) return;
    el('wMatch').value = data.matchWeight;
    el('wRating').value = data.ratingWeight;
    el('wView').value = data.viewWeight;
    el('wSales').value = data.salesWeight;
  } catch (error) { /* ignore */ }
}

async function refreshNotifications() {
  try {
    const data = await getJson('/api/notifications');
    if (!data.ok) return;
    const items = data.items || [];
    renderRows('notifList', items, (n) => [
      '#' + n.id + ' ', n.text, n.read ? '' : '（未读）'
    ]);
  } catch (error) { /* ignore */ }
}
)JS");
}

long long WebUI::sessionAccount(const std::string& cookieHeader) const {
    const std::string token = cookieValue(cookieHeader, "sid");
    if (token.empty()) return 0;
    std::lock_guard<std::mutex> lock(uiMutex);
    auto it = sessions.find(token);
    return it == sessions.end() ? 0 : it->second;
}

std::string WebUI::readyResponse() const {
    // 1. 获取当前系统状态的副本
    const auto state = auth.readReadyState();

    // 2. 指定响应内容类型
    const char* type =
        "application/json; charset=utf-8";

    // 3. 存储尚未就绪
    if (!state.storageReady) {
        return httpResponse(
            503,
            "Service Unavailable",
            type,
            R"({"code":"NOT_READY","message":"Storage unavailable"})"
        );
    }

    // 4. 构造 JSON 正文
    std::string body =
        R"({"ready":true,"contract":"common-v1","project":"market","initialized":)";

    body += state.initialized ? "true" : "false";

    body += "}";

    // 5. 构造完整 HTTP 响应
    return httpResponse(
        200,
        "OK",
        type,
        body
    );
}

std::string WebUI::createSession(long long accountId) {
    const std::string token = randomToken();  // 生成 token 不碰共享状态，放在锁外
    {
        std::lock_guard<std::mutex> lock(uiMutex);
        sessions[token] = accountId;
    }
    return token;
}

void WebUI::destroySession(const std::string& cookieHeader) {
    const std::string token = cookieValue(cookieHeader, "sid");
    if (token.empty()) return;
    std::lock_guard<std::mutex> lock(uiMutex);
    sessions.erase(token);
}

std::string WebUI::meJson(const std::string& cookieHeader) {
    const long long id = sessionAccount(cookieHeader);
    if (id == 0) return "{\"ok\":false,\"msg\":\"未登录\"}";

    Result<Account> result = auth.getAccount(id);
    if (!result.ok())
        return errorJson(result.msg, static_cast<int>(result.code));

    const Account& account = result.value;
    return "{\"ok\":true,\"id\":" + std::to_string(account.id) +
           ",\"username\":\"" + jsonEscape(account.userName) + "\"" +
           ",\"role\":" + std::to_string(static_cast<unsigned>(account.role)) +
           ",\"balance\":" + std::to_string(account.balance) + "}";
}

WebReply WebUI::handleRegister(const std::string& body) {
    std::string username;
    std::string password;
    if (!jsonStringField(body, "username", username) ||
        !jsonStringField(body, "password", password)) {
        std::cout << "[register] missing username/password\n";
        return {errorJson("请求体缺少 username / password", -1), ""};
    }

    // 格式校验在 AuthService 内完成（服务端唯一权威，D-004）。
    Result<long long> result = auth.registerUser(username, password);
    if (!result.ok()) {
        std::cout << "[register] '" << username << "' failed: " << result.msg
                  << " (code=" << static_cast<int>(result.code) << ")\n";
        return {errorJson(result.msg, static_cast<int>(result.code)), ""};
    }

    {
        std::lock_guard<std::mutex> lock(uiMutex);
        registered.push_back({result.value, username});
    }
    std::cout << "[register] '" << username << "' ok, id=" << result.value << "\n";
    return {"{\"ok\":true,\"id\":" + std::to_string(result.value) +
                ",\"username\":\"" + jsonEscape(username) + "\",\"msg\":\"注册成功\"}",
            ""};
}

WebReply WebUI::handleLogin(const std::string& body) {
    std::string username;
    std::string password;
    if (!jsonStringField(body, "username", username) ||
        !jsonStringField(body, "password", password)) {
        std::cout << "[login] missing username/password\n";
        return {errorJson("请求体缺少 username / password", -1), ""};
    }

    Result<long long> result = auth.login(username, password);
    if (!result.ok()) {
        std::cout << "[login] '" << username << "' failed: " << result.msg
                  << " (code=" << static_cast<int>(result.code) << ")\n";
        return {errorJson(result.msg, static_cast<int>(result.code)), ""};
    }

    // 登录成功：建立服务端会话并种 HttpOnly Cookie，页面之后都用会话身份
    const std::string token = createSession(result.value);
    std::cout << "[login] '" << username << "' ok, id=" << result.value
              << ", session=" << token << "\n";
    return {"{\"ok\":true,\"id\":" + std::to_string(result.value) +
                ",\"username\":\"" + jsonEscape(username) + "\",\"msg\":\"登录成功\"}",
            "Set-Cookie: sid=" + token + "; HttpOnly; Path=/; SameSite=Lax" +
                (secureCookie_ ? "; Secure" : "") + "\r\n"};
}

WebReply WebUI::handleLogout(const std::string& cookieHeader) {
    destroySession(cookieHeader);
    std::cout << "[logout] session cleared\n";
    return {okJson(), "Set-Cookie: sid=; Max-Age=0; HttpOnly; Path=/; SameSite=Lax" +
                          std::string(secureCookie_ ? "; Secure" : "") + "\r\n"};
}



std::string WebUI::handleCreateAccount(const std::string& body, long long accountId) {
    // 后台建号仅管理员可用（REQ-003 / REQ-004 / D-001）
    if (accountId == 0)
        return errorJson("请先登录", static_cast<int>(Err::Unauthorized));
    Result<Account> caller = auth.getAccount(accountId);
    if (!caller.ok())
        return errorJson(caller.msg, static_cast<int>(caller.code));
    if (!caller.value.hasAbility(Admin))
        return errorJson("仅管理员可创建账号", static_cast<int>(Err::Forbidden));

    std::string username;
    std::string password;
    int roleValue = 0;
    if (!jsonStringField(body, "username", username) ||
        !jsonStringField(body, "password", password) ||
        !jsonIntField(body, "role", roleValue)) {
        std::cout << "[dev] missing username/password/role\n";
        return errorJson("请求体缺少 username / password / role", -1);
    }

    // 测试页允许 Buyer、Seller、Buyer|Seller（需求允许买卖同一账号）与 Admin
    const unsigned rawRole = static_cast<unsigned>(roleValue);
    const bool validRole =
        rawRole == static_cast<unsigned>(Buyer) ||
        rawRole == static_cast<unsigned>(Seller) ||
        rawRole == static_cast<unsigned>(Buyer | Seller) ||
        rawRole == static_cast<unsigned>(Admin);
    if (!validRole)
        return errorJson("非法角色", static_cast<int>(Err::InvalidArg));

    Role role = static_cast<Role>(rawRole);

    Result<long long> result = auth.createAccount(username, password, role, accountId);
    if (!result.ok()) {
        std::cout << "[dev] '" << username << "' failed: " << result.msg
                  << " (code=" << static_cast<int>(result.code) << ")\n";
        return errorJson(result.msg, static_cast<int>(result.code));
    }

    std::cout << "[dev] '" << username << "' ok, id=" << result.value
              << ", role=" << static_cast<unsigned>(role) << "\n";
    return "{\"ok\":true,\"id\":" + std::to_string(result.value) +
           ",\"username\":\"" + jsonEscape(username) + "\"" +
           ",\"role\":" + std::to_string(static_cast<unsigned>(role)) + "}";
}

std::string WebUI::handleRecharge(const std::string& body, long long accountId) {
    if (accountId == 0)
        return errorJson("请先登录", static_cast<int>(Err::Unauthorized));

    double amount = 0;
    if (!jsonNumberField(body, "amount", amount))
        return errorJson("请求体缺少 amount", -1);

    // 自助充值保留原行为（D-020 本次不处理）；actorId 用于审计。
    Status status = auth.recharge(accountId, accountId, amount);
    if (!status.ok()) {
        std::cout << "[auth] recharge " << accountId << " failed: " << status.msg
                  << " (code=" << static_cast<int>(status.code) << ")\n";
        return errorJson(status.msg, static_cast<int>(status.code));
    }

    Result<Account> account = auth.getAccount(accountId);
    const double balance = account.ok() ? account.value.balance : 0;
    std::cout << "[auth] recharge " << accountId << " ok, amount=" << amount
              << ", balance=" << balance << "\n";
    return "{\"ok\":true,\"amount\":" + std::to_string(amount) +
           ",\"balance\":" + std::to_string(balance) + "}";
}

std::string WebUI::handleAddProduct(long long accountId) {
    if (accountId == 0)
        return errorJson("请先登录", static_cast<int>(Err::Unauthorized));

    Result<long long> result = products.addProduct(accountId);
    if (!result.ok()) {
        std::cout << "[product] add by " << accountId << " failed: " << result.msg
                  << " (code=" << static_cast<int>(result.code) << ")\n";
        return errorJson(result.msg, static_cast<int>(result.code));
    }

    std::cout << "[product] add by " << accountId << " ok, productId=" << result.value << "\n";
    return "{\"ok\":true,\"productId\":" + std::to_string(result.value) + "}";
}

std::string WebUI::handleSaveDraft(const std::string& body, long long accountId) {
    if (accountId == 0)
        return errorJson("请先登录", static_cast<int>(Err::Unauthorized));

    long long productId = 0;
    if (!jsonLongField(body, "productId", productId))
        return errorJson("请求体缺少 productId", -1);

    std::string title;
    std::string description;
    std::string category;
    double price = 0;
    int remaining = 0;
    jsonStringField(body, "title", title);
    jsonStringField(body, "description", description);
    jsonStringField(body, "category", category);
    if (!jsonNumberField(body, "price", price))
        return errorJson("请求体缺少 price", static_cast<int>(Err::InvalidArg));
    if (!jsonIntField(body, "remaining", remaining))
        return errorJson("remaining 必须是非负整数", static_cast<int>(Err::InvalidArg));

    long long version = -1;
    jsonLongField(body, "version", version);  // 缺省 -1 表示不做乐观锁校验

    Status status = products.saveDraft(accountId, productId, title, description, category,
                                       price, remaining, version);
    if (!status.ok()) {
        std::cout << "[product] saveDraft " << productId << " by " << accountId
                  << " failed: " << status.msg
                  << " (code=" << static_cast<int>(status.code) << ")\n";
        return errorJson(status.msg, static_cast<int>(status.code));
    }

    std::cout << "[product] saveDraft " << productId << " by " << accountId << " ok\n";
    return okJson();
}

std::string WebUI::handleSubmitReview(const std::string& body, long long accountId) {
    if (accountId == 0)
        return errorJson("请先登录", static_cast<int>(Err::Unauthorized));

    long long productId = 0;
    if (!jsonLongField(body, "productId", productId))
        return errorJson("请求体缺少 productId", -1);

    long long version = -1;
    jsonLongField(body, "version", version);

    Result<long long> result = products.submitForReview(accountId, productId, version);
    if (!result.ok()) {
        std::cout << "[product] submit " << productId << " by " << accountId
                  << " failed: " << result.msg
                  << " (code=" << static_cast<int>(result.code) << ")\n";
        return errorJson(result.msg, static_cast<int>(result.code));
    }

    std::cout << "[product] submit " << productId << " by " << accountId
              << " ok, reviewId=" << result.value << "\n";
    return "{\"ok\":true,\"reviewApplicationId\":" + std::to_string(result.value) + "}";
}

std::string WebUI::handleSubmitModification(const std::string& body, long long accountId) {
    if (accountId == 0)
        return errorJson("请先登录", static_cast<int>(Err::Unauthorized));

    long long productId = 0;
    if (!jsonLongField(body, "productId", productId))
        return errorJson("请求体缺少 productId", -1);

    std::string title, description, category;
    double price = 0;
    int remaining = 0;
    jsonStringField(body, "title", title);
    jsonStringField(body, "description", description);
    jsonStringField(body, "category", category);
    if (!jsonNumberField(body, "price", price))
        return errorJson("请求体缺少 price", static_cast<int>(Err::InvalidArg));
    if (!jsonIntField(body, "remaining", remaining))
        return errorJson("remaining 必须是非负整数", static_cast<int>(Err::InvalidArg));

    long long version = -1;
    jsonLongField(body, "version", version);

    Result<long long> result = products.submitModification(
        accountId, productId, title, description, category, price,
        remaining, version);
    if (!result.ok())
        return errorJson(result.msg, static_cast<int>(result.code));
    return "{\"ok\":true,\"reviewApplicationId\":" + std::to_string(result.value) + "}";
}

std::string WebUI::handleHideProduct(const std::string& body, long long accountId) {
    if (accountId == 0)
        return errorJson("请先登录", static_cast<int>(Err::Unauthorized));
    long long productId = 0;
    if (!jsonLongField(body, "productId", productId))
        return errorJson("请求体缺少 productId", -1);
    Status status = products.hideForViolation(accountId, productId);
    if (!status.ok()) return errorJson(status.msg, static_cast<int>(status.code));
    return okJson();
}

std::string WebUI::handleRestoreProduct(const std::string& body, long long accountId) {
    if (accountId == 0)
        return errorJson("请先登录", static_cast<int>(Err::Unauthorized));
    long long productId = 0;
    if (!jsonLongField(body, "productId", productId))
        return errorJson("请求体缺少 productId", -1);

    Result<Account> caller = auth.getAccount(accountId);
    if (!caller.ok()) return errorJson(caller.msg, static_cast<int>(caller.code));

    Status status = caller.value.hasAbility(Admin)
        ? products.restoreHidden(accountId, productId)
        : products.restoreToDraft(accountId, productId);
    if (!status.ok()) return errorJson(status.msg, static_cast<int>(status.code));
    return okJson();
}

std::string WebUI::handleReview(const std::string& body, long long accountId) {
    if (accountId == 0)
        return errorJson("请先登录", static_cast<int>(Err::Unauthorized));

    long long reviewApplicationId = 0;
    bool approval = false;
    if (!jsonLongField(body, "reviewApplicationId", reviewApplicationId) ||
        !jsonBoolField(body, "approval", approval))
        return errorJson("请求体缺少 reviewApplicationId / approval", -1);

    std::string reason;
    jsonStringField(body, "reason", reason);

    Status status = products.review(accountId, reviewApplicationId, approval, reason);
    if (!status.ok()) {
        std::cout << "[review] " << reviewApplicationId << " by " << accountId
                  << " failed: " << status.msg
                  << " (code=" << static_cast<int>(status.code) << ")\n";
        return errorJson(status.msg, static_cast<int>(status.code));
    }

    std::cout << "[review] " << reviewApplicationId << " by " << accountId << " ok, "
              << (approval ? "approved" : "rejected") << "\n";
    return okJson();
}

std::string WebUI::handleRemoveFromShelf(const std::string& body, long long accountId) {
    if (accountId == 0)
        return errorJson("请先登录", static_cast<int>(Err::Unauthorized));

    long long productId = 0;
    if (!jsonLongField(body, "productId", productId))
        return errorJson("请求体缺少 productId", -1);

    Status status = products.removeFromShelf(accountId, productId);
    if (!status.ok()) {
        std::cout << "[product] remove " << productId << " by " << accountId
                  << " failed: " << status.msg
                  << " (code=" << static_cast<int>(status.code) << ")\n";
        return errorJson(status.msg, static_cast<int>(status.code));
    }

    std::cout << "[product] remove " << productId << " by " << accountId << " ok\n";
    return okJson();
}

std::string WebUI::handleReserve(const std::string& body, long long accountId) {
    if (accountId == 0)
        return errorJson("请先登录", static_cast<int>(Err::Unauthorized));

    long long productId = 0;
    int amount = 1;
    if (!jsonLongField(body, "productId", productId))
        return errorJson("请求体缺少 productId", -1);
    // amount 缺省按 1 件处理；显式传入时必须是正整数
    if (body.find("\"amount\"") != std::string::npos &&
        !jsonIntField(body, "amount", amount))
        return errorJson("amount 必须是正整数", static_cast<int>(Err::InvalidArg));

    Result<long long> result = trades.reserve(accountId, productId, amount);
    if (!result.ok()) {
        std::cout << "[trade] reserve product " << productId << " by " << accountId
                  << " failed: " << result.msg
                  << " (code=" << static_cast<int>(result.code) << ")\n";
        return errorJson(result.msg, static_cast<int>(result.code));
    }

    std::cout << "[trade] reserve product " << productId << " by " << accountId
              << " ok, reservationId=" << result.value << "\n";
    return "{\"ok\":true,\"reservationId\":" + std::to_string(result.value) + "}";
}

std::string WebUI::handleCancelReservation(const std::string& body, long long accountId) {
    if (accountId == 0)
        return errorJson("请先登录", static_cast<int>(Err::Unauthorized));

    long long reservationId = 0;
    if (!jsonLongField(body, "reservationId", reservationId))
        return errorJson("请求体缺少 reservationId", -1);

    long long version = -1;
    jsonLongField(body, "version", version);

    Result<long long> result = trades.cancelReservation(accountId, reservationId, version);
    if (!result.ok()) {
        std::cout << "[trade] cancel reservation " << reservationId << " by " << accountId
                  << " failed: " << result.msg
                  << " (code=" << static_cast<int>(result.code) << ")\n";
        return errorJson(result.msg, static_cast<int>(result.code));
    }

    std::cout << "[trade] cancel reservation " << reservationId << " by " << accountId << " ok\n";
    return "{\"ok\":true,\"reservationId\":" + std::to_string(result.value) + "}";
}

std::string WebUI::handleConfirmReservation(const std::string& body, long long accountId) {
    if (accountId == 0)
        return errorJson("请先登录", static_cast<int>(Err::Unauthorized));

    long long reservationId = 0;
    double changedPrice = -1;
    if (!jsonLongField(body, "reservationId", reservationId))
        return errorJson("请求体缺少 reservationId", -1);
    jsonNumberField(body, "changedPrice", changedPrice);
    long long version = -1;
    jsonLongField(body, "version", version);

    Result<long long> result = trades.confirmReservation(
        accountId, reservationId, changedPrice, version);
    if (!result.ok()) {
        std::cout << "[trade] confirm reservation " << reservationId << " by " << accountId
                  << " failed: " << result.msg
                  << " (code=" << static_cast<int>(result.code) << ")\n";
        return errorJson(result.msg, static_cast<int>(result.code));
    }

    std::cout << "[trade] confirm reservation " << reservationId << " by " << accountId << " ok\n";
    return "{\"ok\":true,\"reservationId\":" + std::to_string(result.value) + "}";
}

std::string WebUI::handleBuy(const std::string& body, long long accountId) {
    if (accountId == 0)
        return errorJson("请先登录", static_cast<int>(Err::Unauthorized));

    long long reservationId = 0;
    if (!jsonLongField(body, "reservationId", reservationId))
        return errorJson("请求体缺少 reservationId", -1);
    long long version = -1;
    jsonLongField(body, "version", version);

    Result<long long> result = trades.buy(accountId, reservationId, version);
    if (!result.ok()) {
        std::cout << "[trade] buy reservation " << reservationId << " by " << accountId
                  << " failed: " << result.msg
                  << " (code=" << static_cast<int>(result.code) << ")\n";
        return errorJson(result.msg, static_cast<int>(result.code));
    }

    std::cout << "[trade] buy reservation " << reservationId << " by " << accountId
              << " ok, orderId=" << result.value << "\n";
    return "{\"ok\":true,\"orderId\":" + std::to_string(result.value) + "}";
}

std::string WebUI::handleShip(const std::string& body, long long accountId) {
    if (accountId == 0)
        return errorJson("请先登录", static_cast<int>(Err::Unauthorized));

    long long orderId = 0;
    if (!jsonLongField(body, "orderId", orderId))
        return errorJson("请求体缺少 orderId", -1);
    long long version = -1;
    jsonLongField(body, "version", version);

    Status status = trades.ship(accountId, orderId, version);
    if (!status.ok()) {
        std::cout << "[trade] ship order " << orderId << " by " << accountId
                  << " failed: " << status.msg
                  << " (code=" << static_cast<int>(status.code) << ")\n";
        return errorJson(status.msg, static_cast<int>(status.code));
    }

    std::cout << "[trade] ship order " << orderId << " by " << accountId << " ok\n";
    return okJson();
}

std::string WebUI::handleConfirmReceipt(const std::string& body, long long accountId) {
    if (accountId == 0)
        return errorJson("请先登录", static_cast<int>(Err::Unauthorized));

    long long orderId = 0;
    if (!jsonLongField(body, "orderId", orderId))
        return errorJson("请求体缺少 orderId", -1);
    long long version = -1;
    jsonLongField(body, "version", version);

    Status status = trades.confirmReceipt(accountId, orderId, version);
    if (!status.ok()) {
        std::cout << "[trade] confirm receipt " << orderId << " by " << accountId
                  << " failed: " << status.msg
                  << " (code=" << static_cast<int>(status.code) << ")\n";
        return errorJson(status.msg, static_cast<int>(status.code));
    }

    std::cout << "[trade] confirm receipt " << orderId << " by " << accountId
              << " ok, escrow released\n";
    return okJson();
}

std::string WebUI::handleResolveOrder(const std::string& body, long long accountId) {
    if (accountId == 0)
        return errorJson("请先登录", static_cast<int>(Err::Unauthorized));

    long long orderId = 0;
    bool continueTrade = false;
    if (!jsonLongField(body, "orderId", orderId) ||
        !jsonBoolField(body, "continueTrade", continueTrade))
        return errorJson("请求体缺少 orderId / continueTrade",
                         static_cast<int>(Err::InvalidArg));
    std::string note;
    jsonStringField(body, "note", note);

    Status status = trades.adminResolveOrder(accountId, orderId, continueTrade, note);
    if (!status.ok()) return errorJson(status.msg, static_cast<int>(status.code));
    return okJson();
}

std::string WebUI::handleReturnApply(const std::string& body, long long accountId) {
    if (accountId == 0)
        return errorJson("请先登录", static_cast<int>(Err::Unauthorized));

    long long orderId = 0;
    if (!jsonLongField(body, "orderId", orderId))
        return errorJson("请求体缺少 orderId", -1);

    std::string reason;
    jsonStringField(body, "reason", reason);

    Result<long long> result = returns.apply(accountId, orderId, reason);
    if (!result.ok()) {
        std::cout << "[return] apply for order " << orderId << " by " << accountId
                  << " failed: " << result.msg
                  << " (code=" << static_cast<int>(result.code) << ")\n";
        return errorJson(result.msg, static_cast<int>(result.code));
    }

    std::cout << "[return] apply for order " << orderId << " by " << accountId
              << " ok, returnId=" << result.value << "\n";
    return "{\"ok\":true,\"returnId\":" + std::to_string(result.value) + "}";
}

std::string WebUI::handleReturnReview(const std::string& body, long long accountId) {
    if (accountId == 0)
        return errorJson("请先登录", static_cast<int>(Err::Unauthorized));

    long long returnId = 0;
    bool approval = false;
    if (!jsonLongField(body, "returnId", returnId) ||
        !jsonBoolField(body, "approval", approval))
        return errorJson("请求体缺少 returnId / approval", -1);

    std::string reason;
    jsonStringField(body, "reason", reason);

    Status status = returns.review(accountId, returnId, approval, reason);
    if (!status.ok()) {
        std::cout << "[return] review " << returnId << " by " << accountId
                  << " failed: " << status.msg
                  << " (code=" << static_cast<int>(status.code) << ")\n";
        return errorJson(status.msg, static_cast<int>(status.code));
    }

    std::cout << "[return] review " << returnId << " by " << accountId << " ok, "
              << (approval ? "approved" : "rejected") << "\n";
    return okJson();
}

std::string WebUI::handleReturnDelivered(const std::string& body, long long accountId) {
    if (accountId == 0)
        return errorJson("请先登录", static_cast<int>(Err::Unauthorized));

    long long returnId = 0;
    if (!jsonLongField(body, "returnId", returnId))
        return errorJson("请求体缺少 returnId", -1);

    std::string trackingNo;
    jsonStringField(body, "trackingNo", trackingNo);

    Status status = returns.confirmDelivered(accountId, returnId, trackingNo);
    if (!status.ok()) {
        std::cout << "[return] deliver " << returnId << " by " << accountId
                  << " failed: " << status.msg
                  << " (code=" << static_cast<int>(status.code) << ")\n";
        return errorJson(status.msg, static_cast<int>(status.code));
    }

    std::cout << "[return] deliver " << returnId << " by " << accountId << " ok\n";
    return okJson();
}

std::string WebUI::handleReturnArrival(const std::string& body, long long accountId) {
    if (accountId == 0)
        return errorJson("请先登录", static_cast<int>(Err::Unauthorized));

    long long returnId = 0;
    if (!jsonLongField(body, "returnId", returnId))
        return errorJson("请求体缺少 returnId", -1);

    Status status = returns.confirmArrival(accountId, returnId);
    if (!status.ok())
        return errorJson(status.msg, static_cast<int>(status.code));
    return okJson();
}

std::string WebUI::handleReturnReceived(const std::string& body, long long accountId) {
    if (accountId == 0)
        return errorJson("请先登录", static_cast<int>(Err::Unauthorized));

    long long returnId = 0;
    if (!jsonLongField(body, "returnId", returnId))
        return errorJson("请求体缺少 returnId", -1);

    Status status = returns.confirmReceived(accountId, returnId);
    if (!status.ok()) {
        std::cout << "[return] receive " << returnId << " by " << accountId
                  << " failed: " << status.msg
                  << " (code=" << static_cast<int>(status.code) << ")\n";
        return errorJson(status.msg, static_cast<int>(status.code));
    }

    std::cout << "[return] receive " << returnId << " by " << accountId
              << " ok, refunded\n";
    return okJson();
}

// TODO(REQ-006)：仿照下面的 productsJson / returnsJson，新增两个只读接口：
//   std::string WebUI::conversationsJson(long long accountId)
//     -> messages.listConversations(accountId)
//        字段：id / productId / buyerId / sellerId / createdAt（可选 lastMessageAt）
//   std::string WebUI::messagesJson(long long conversationId, long long accountId)
//     -> 调 messages.list(accountId, conversationId)
//        字段：id / conversationId / senderId / kind / content / sentAt / read
// 注意：
//   - content 一定要走 jsonEscape，图片地址也按字符串处理；
//   - 时间建议转成毫秒时间戳（duration_cast<milliseconds>(tp.time_since_epoch()).count()）
//     或 "YYYY-MM-DD HH:MM:SS"，前后端用同一种；
//   - 权限判断不要写在这里，交给 MessageService（非参与方返回 Forbidden）。
std::string WebUI::conversationsJson(long long accountId) {
    if (accountId == 0) {
        return errorJson("请先登录", static_cast<int>(Err::Unauthorized));
    }
    const std::vector<Conversation> list = messages.listConversations(accountId);
    std::string json = "{\"ok\":true,\"items\":[";
    for (size_t i = 0; i < list.size(); ++i) {
        const Conversation& conv = list[i];
        if (i != 0) json += ",";
        json += "{\"id\":" + std::to_string(conv.id) +
                ",\"productId\":" + std::to_string(conv.productId) +
                ",\"buyerId\":" + std::to_string(conv.buyerId) +
                ",\"sellerId\":" + std::to_string(conv.sellerId) +
                ",\"createdAt\":" + std::to_string(toMillis(conv.createdAt)) +
                ",\"lastMessageAt\":" + std::to_string(toMillis(conv.lastMessageAt)) + "}";
    }
    json += "]}";
    return json;
}

std::string WebUI::messagesJson(long long conversationId, long long accountId) {
    if (accountId == 0) {
        return errorJson("请先登录", static_cast<int>(Err::Unauthorized));
    }
    const Result<std::vector<Message>> result = messages.list(accountId, conversationId);
    if (!result.ok()) {
        return errorJson(result.msg, static_cast<int>(result.code));
    }
    std::string json = "{\"ok\":true,\"items\":[";
    const std::vector<Message>& list = result.value;
    for (size_t i = 0; i < list.size(); ++i) {
        const Message& msg = list[i];
        if (i != 0) json += ",";
        json += "{\"id\":" + std::to_string(msg.id) +
                ",\"conversationId\":" + std::to_string(msg.conversationId) +
                ",\"senderId\":" + std::to_string(msg.senderId) +
                ",\"kind\":" + std::to_string(static_cast<int>(msg.kind)) +
                ",\"content\":\"" + jsonEscape(msg.content) + "\"" +
                ",\"sentAt\":" + std::to_string(toMillis(msg.sentAt)) + "}";
    }
    json += "]}";
    return json;
}

std::string WebUI::handleOpenConversation(const std::string& body, long long accountId) {
    if (accountId == 0) {
        return errorJson("请先登录", static_cast<int>(Err::Unauthorized));
    }
    long long productId = 0;
    if (!jsonLongField(body, "productId", productId)) {
        return errorJson("请求体缺少 productId", static_cast<int>(Err::InvalidArg));
    }
    const Result<long long> result = messages.openConversation(accountId, productId);
    if (!result.ok()) {
        return errorJson(result.msg, static_cast<int>(result.code));
    }
    return "{\"ok\":true,\"conversationId\":" + std::to_string(result.value) + "}";
}

std::string WebUI::handleSendMessage(const std::string& body, long long accountId) {
    if (accountId == 0) {
        return errorJson("请先登录", static_cast<int>(Err::Unauthorized));
    }
    long long conversationId = 0;
    if (!jsonLongField(body, "conversationId", conversationId)) {
        return errorJson("请求体缺少 conversationId", static_cast<int>(Err::InvalidArg));
    }
    std::string kindText = "text";
    jsonStringField(body, "kind", kindText);
    std::string content;
    if (!jsonStringField(body, "content", content)) {
        return errorJson("请求体缺少 content", static_cast<int>(Err::InvalidArg));
    }
    const MessageKind kind = kindText == "image" ? MessageKind::Image : MessageKind::Text;
    const Result<long long> result = messages.send(accountId, conversationId, kind, content);
    if (!result.ok()) {
        return errorJson(result.msg, static_cast<int>(result.code));
    }
    return "{\"ok\":true,\"messageId\":" + std::to_string(result.value) + "}";
}

std::string WebUI::handleRate(const std::string& body, long long accountId) {
    if (accountId == 0)
        return errorJson("请先登录", static_cast<int>(Err::Unauthorized));
    long long orderId = 0;
    int score = 0;
    if (!jsonLongField(body, "orderId", orderId) ||
        !jsonIntField(body, "score", score))
        return errorJson("请求体缺少 orderId / score", static_cast<int>(Err::InvalidArg));
    std::string content;
    jsonStringField(body, "content", content);
    Status status = ratings.rate(accountId, orderId, score, content);
    if (!status.ok()) return errorJson(status.msg, static_cast<int>(status.code));
    return okJson();
}

std::string WebUI::handleView(const std::string& body, long long accountId) {
    if (accountId == 0)
        return errorJson("请先登录", static_cast<int>(Err::Unauthorized));
    long long productId = 0;
    if (!jsonLongField(body, "productId", productId))
        return errorJson("请求体缺少 productId", static_cast<int>(Err::InvalidArg));
    Status status = ratings.recordView(accountId, productId);
    if (!status.ok()) return errorJson(status.msg, static_cast<int>(status.code));
    return okJson();
}

std::string WebUI::scoreConfigJson() {
    Result<ScoreConfig> result = ratings.getScoreConfig();
    if (!result.ok()) return errorJson(result.msg, static_cast<int>(result.code));
    const ScoreConfig& c = result.value;
    return "{\"ok\":true,\"matchWeight\":" + std::to_string(c.matchWeight) +
           ",\"ratingWeight\":" + std::to_string(c.ratingWeight) +
           ",\"viewWeight\":" + std::to_string(c.viewWeight) +
           ",\"salesWeight\":" + std::to_string(c.salesWeight) + "}";
}

std::string WebUI::handleSetScoreConfig(const std::string& body, long long accountId) {
    if (accountId == 0)
        return errorJson("请先登录", static_cast<int>(Err::Unauthorized));
    ScoreConfig config;
    if (!jsonNumberField(body, "matchWeight", config.matchWeight) ||
        !jsonNumberField(body, "ratingWeight", config.ratingWeight) ||
        !jsonNumberField(body, "viewWeight", config.viewWeight) ||
        !jsonNumberField(body, "salesWeight", config.salesWeight))
        return errorJson("请求体缺少四个权重字段", static_cast<int>(Err::InvalidArg));
    Status status = ratings.setScoreConfig(accountId, config);
    if (!status.ok()) return errorJson(status.msg, static_cast<int>(status.code));
    return okJson();
}

std::string WebUI::handleCreateTicket(const std::string& body, long long accountId) {
    if (accountId == 0)
        return errorJson("请先登录", static_cast<int>(Err::Unauthorized));
    long long productId = 0;
    if (!jsonLongField(body, "productId", productId))
        return errorJson("请求体缺少 productId", static_cast<int>(Err::InvalidArg));
    std::string reason;
    if (!jsonStringField(body, "reason", reason))
        return errorJson("请求体缺少 reason", static_cast<int>(Err::InvalidArg));
    Result<long long> result = moderation.createTicket(accountId, productId, reason);
    if (!result.ok()) return errorJson(result.msg, static_cast<int>(result.code));
    return "{\"ok\":true,\"ticketId\":" + std::to_string(result.value) + "}";
}

std::string WebUI::ticketsJson(long long accountId) {
    if (accountId == 0)
        return errorJson("请先登录", static_cast<int>(Err::Unauthorized));
    const std::vector<ComplaintTicket> list = moderation.listTicketsFor(accountId);
    std::string json = "{\"ok\":true,\"items\":[";
    for (size_t i = 0; i < list.size(); ++i) {
        const ComplaintTicket& t = list[i];
        if (i != 0) json += ",";
        json += "{\"id\":" + std::to_string(t.id) +
                ",\"productId\":" + std::to_string(t.productId) +
                ",\"buyerId\":" + std::to_string(t.buyerId) +
                ",\"sellerId\":" + std::to_string(t.sellerId) +
                ",\"reporterId\":" + std::to_string(t.reporterId) +
                ",\"reason\":\"" + jsonEscape(t.reason) + "\"" +
                ",\"status\":" + std::to_string(static_cast<int>(t.status)) +
                ",\"createdAt\":" + std::to_string(toMillis(t.createdAt)) + "}";
    }
    json += "]}";
    return json;
}

std::string WebUI::moderationConversationJson(long long ticketId, long long accountId) {
    if (accountId == 0)
        return errorJson("请先登录", static_cast<int>(Err::Unauthorized));
    Result<std::vector<Message>> result =
        moderation.viewConversationWithTicket(accountId, ticketId);
    if (!result.ok()) return errorJson(result.msg, static_cast<int>(result.code));

    std::string json = "{\"ok\":true,\"items\":[";
    const std::vector<Message>& list = result.value;
    for (size_t i = 0; i < list.size(); ++i) {
        const Message& msg = list[i];
        if (i != 0) json += ",";
        json += "{\"id\":" + std::to_string(msg.id) +
                ",\"conversationId\":" + std::to_string(msg.conversationId) +
                ",\"senderId\":" + std::to_string(msg.senderId) +
                ",\"kind\":" + std::to_string(static_cast<int>(msg.kind)) +
                ",\"content\":\"" + jsonEscape(msg.content) + "\"" +
                ",\"sentAt\":" + std::to_string(toMillis(msg.sentAt)) + "}";
    }
    json += "]}";
    return json;
}

std::string WebUI::handleCloseTicket(const std::string& body, long long accountId) {
    if (accountId == 0)
        return errorJson("请先登录", static_cast<int>(Err::Unauthorized));
    long long ticketId = 0;
    if (!jsonLongField(body, "ticketId", ticketId))
        return errorJson("请求体缺少 ticketId", static_cast<int>(Err::InvalidArg));
    Status status = moderation.closeTicket(accountId, ticketId);
    if (!status.ok()) return errorJson(status.msg, static_cast<int>(status.code));
    return okJson();
}

std::string WebUI::notificationsJson(long long accountId) {
    if (accountId == 0)
        return errorJson("请先登录", static_cast<int>(Err::Unauthorized));
    const std::vector<Notification> list = notifications.listFor(accountId);
    std::string json = "{\"ok\":true,\"items\":[";
    for (size_t i = 0; i < list.size(); ++i) {
        const Notification& n = list[i];
        if (i != 0) json += ",";
        json += "{\"id\":" + std::to_string(n.id) +
                ",\"type\":" + std::to_string(static_cast<int>(n.type)) +
                ",\"refId\":" + std::to_string(n.refId) +
                ",\"text\":\"" + jsonEscape(n.text) + "\"" +
                ",\"at\":" + std::to_string(toMillis(n.at)) +
                ",\"read\":" + (n.read ? "true" : "false") + "}";
    }
    json += "]}";
    return json;
}

std::string WebUI::handleMarkNotificationsRead(long long accountId) {
    if (accountId == 0)
        return errorJson("请先登录", static_cast<int>(Err::Unauthorized));
    Status status = notifications.markAllRead(accountId);
    if (!status.ok()) return errorJson(status.msg, static_cast<int>(status.code));
    return okJson();
}

std::string WebUI::auditJson(long long accountId) {
    if (accountId == 0)
        return errorJson("请先登录", static_cast<int>(Err::Unauthorized));
    bool allowed = false;
    const std::vector<AuditLog> list = notifications.listAudit(accountId, allowed);
    if (!allowed)
        return errorJson("仅管理员可查看审计日志", static_cast<int>(Err::Forbidden));

    std::string json = "{\"ok\":true,\"items\":[";
    for (size_t i = 0; i < list.size(); ++i) {
        const AuditLog& a = list[i];
        if (i != 0) json += ",";
        json += "{\"id\":" + std::to_string(a.id) +
                ",\"actorId\":" + std::to_string(a.actorId) +
                ",\"action\":\"" + jsonEscape(a.action) + "\"" +
                ",\"targetType\":\"" + jsonEscape(a.targetType) + "\"" +
                ",\"targetId\":" + std::to_string(a.targetId) +
                ",\"detail\":\"" + jsonEscape(a.detail) + "\"" +
                ",\"at\":" + std::to_string(toMillis(a.at)) + "}";
    }
    json += "]}";
    return json;
}

std::string WebUI::searchJson(const SearchQuery& query, long long accountId) {
    if (accountId == 0)
        return errorJson("请先登录", static_cast<int>(Err::Unauthorized));

    Result<Account> me = auth.getAccount(accountId);
    if (!me.ok()) return errorJson(me.msg, static_cast<int>(me.code));

    const bool isAdmin = me.value.hasAbility(Admin);
    if (!isAdmin && !me.value.hasAbility(Buyer))
        return errorJson("仅买家或管理员可搜索", static_cast<int>(Err::Forbidden));

    SearchQuery effective = query;
    if (!isAdmin) {
        // 买家只能查已发布/售罄；不能借 status 参数看到草稿、审核中、下架、隐藏
        if (query.hasStatus && query.status != ProductStatus::Published)
            return errorJson("无权按该状态查询", static_cast<int>(Err::Forbidden));
        effective.hasStatus = true;
        effective.status = ProductStatus::Published;
    }

    Result<std::vector<SearchItem>> result = search.search(effective);
    if (!result.ok()) {
        return errorJson(result.msg, static_cast<int>(result.code));
    }

    std::string json = "{\"ok\":true,\"items\":[";
    const auto& items = result.value;
    for (size_t i = 0; i < items.size(); ++i) {
        const SearchItem& item = items[i];
        if (i != 0) json += ",";
        json += "{\"productId\":" + std::to_string(item.productId) +
                ",\"title\":\"" + jsonEscape(item.title) + "\"" +
                ",\"category\":\"" + jsonEscape(item.category) + "\"" +
                ",\"price\":" + std::to_string(item.price) +
                ",\"remaining\":" + std::to_string(item.remaining) +
                ",\"status\":" + std::to_string(static_cast<int>(item.status)) +
                ",\"soldOut\":" + (item.soldOut ? "true" : "false") +
                ",\"sales30d\":" + std::to_string(item.sales30d) +
                ",\"views30d\":" + std::to_string(item.views30d) +
                ",\"ratingAvg\":" + std::to_string(item.ratingAvg) +
                ",\"ratingCount\":" + std::to_string(item.ratingCount) +
                ",\"matchScore\":" + std::to_string(item.matchScore) +
                ",\"ratingScore\":" + std::to_string(item.ratingScore) +
                ",\"viewScore\":" + std::to_string(item.viewScore) +
                ",\"salesScore\":" + std::to_string(item.salesScore) +
                ",\"totalScore\":" + std::to_string(item.totalScore) + "}";
    }
    json += "]}";
    return json;
}

std::string WebUI::productsJson(long long accountId) {
    if (accountId == 0)
        return errorJson("请先登录", static_cast<int>(Err::Unauthorized));
    const std::vector<Commodity> list = products.listProductsFor(accountId);
    std::string json = "[";
    for (size_t i = 0; i < list.size(); ++i) {
        const Commodity& c = list[i];
        if (i != 0) json += ",";
        json += "{\"id\":" + std::to_string(c.id) +
                ",\"sellerId\":" + std::to_string(c.sellerId) +
                ",\"title\":\"" + jsonEscape(c.title) + "\"" +
                ",\"description\":\"" + jsonEscape(c.description) + "\"" +
                ",\"category\":\"" + jsonEscape(c.category) + "\"" +
                ",\"price\":" + std::to_string(c.price) +
                ",\"remaining\":" + std::to_string(c.remaining) +
                ",\"status\":" + std::to_string(static_cast<int>(c.status)) +
                ",\"version\":" + std::to_string(c.version) +
                ",\"savedAt\":" + std::to_string(toMillis(c.savedAt)) +
                ",\"publishedAt\":" + std::to_string(toMillis(c.publishedAt)) +
                ",\"rejectReason\":\"" + jsonEscape(c.rejectReason) + "\"}";
    }
    json += "]";
    return json;
}

std::string WebUI::reviewsJson(long long accountId) {
    if (accountId == 0)
        return errorJson("请先登录", static_cast<int>(Err::Unauthorized));
    const std::vector<ReviewApplication> list = products.listReviewsFor(accountId);
    std::string json = "[";
    for (size_t i = 0; i < list.size(); ++i) {
        const ReviewApplication& r = list[i];
        if (i != 0) json += ",";
        json += "{\"id\":" + std::to_string(r.id) +
                ",\"productId\":" + std::to_string(r.productId) +
                ",\"sellerId\":" + std::to_string(r.sellerId) +
                ",\"reviewerId\":" + std::to_string(r.reviewerId) +
                ",\"status\":" + std::to_string(static_cast<int>(r.status)) +
                ",\"type\":" + std::to_string(static_cast<int>(r.type)) +
                ",\"rejectReason\":\"" + jsonEscape(r.rejectReason) + "\"" +
                ",\"createdAt\":" + std::to_string(toMillis(r.createdAt)) +
                ",\"reviewedAt\":" + std::to_string(toMillis(r.reviewedAt)) + "}";
    }
    json += "]";
    return json;
}

std::string WebUI::reservationsJson(long long accountId) {
    if (accountId == 0)
        return errorJson("请先登录", static_cast<int>(Err::Unauthorized));
    const std::vector<Reservation> list = trades.listReservationsFor(accountId);
    std::string json = "[";
    for (size_t i = 0; i < list.size(); ++i) {
        const Reservation& r = list[i];
        if (i != 0) json += ",";
        json += "{\"id\":" + std::to_string(r.id) +
                ",\"sellerId\":" + std::to_string(r.sellerId) +
                ",\"purchaserId\":" + std::to_string(r.purchaserId) +
                ",\"commodityId\":" + std::to_string(r.commodityId) +
                ",\"amount\":" + std::to_string(r.amount) +
                ",\"commodityPrice\":" + std::to_string(r.commodityPrice) +
                ",\"status\":" + std::to_string(static_cast<int>(r.status)) +
                ",\"version\":" + std::to_string(r.version) +
                ",\"createdAt\":" + std::to_string(toMillis(r.createdAt)) +
                ",\"confirmedAt\":" + std::to_string(toMillis(r.confirmedAt)) + "}";
    }
    json += "]";
    return json;
}

std::string WebUI::ordersJson(long long accountId) {
    if (accountId == 0)
        return errorJson("请先登录", static_cast<int>(Err::Unauthorized));
    const std::vector<Order> list = trades.listOrdersFor(accountId);
    std::string json = "[";
    for (size_t i = 0; i < list.size(); ++i) {
        const Order& o = list[i];
        if (i != 0) json += ",";
        json += "{\"id\":" + std::to_string(o.id) +
                ",\"reservationId\":" + std::to_string(o.reservationId) +
                ",\"buyerId\":" + std::to_string(o.buyerId) +
                ",\"sellerId\":" + std::to_string(o.sellerId) +
                ",\"commodityId\":" + std::to_string(o.commodityId) +
                ",\"amount\":" + std::to_string(o.amount) +
                ",\"totalPrice\":" + std::to_string(o.totalPrice) +
                ",\"status\":" + std::to_string(static_cast<int>(o.status)) +
                ",\"version\":" + std::to_string(o.version) +
                ",\"payDeadline\":" + std::to_string(toMillis(o.payDeadline)) +
                ",\"paidAt\":" + std::to_string(toMillis(o.paidAt)) +
                ",\"shippedAt\":" + std::to_string(toMillis(o.shippedAt)) +
                ",\"receivedAt\":" + std::to_string(toMillis(o.receivedAt)) + "}";
    }
    json += "]";
    return json;
}

std::string WebUI::returnsJson(long long accountId) {
    if (accountId == 0)
        return errorJson("请先登录", static_cast<int>(Err::Unauthorized));
    const std::vector<ReturnRequest> list = returns.listReturnsFor(accountId);
    std::string json = "[";
    for (size_t i = 0; i < list.size(); ++i) {
        const ReturnRequest& r = list[i];
        if (i != 0) json += ",";
        json += "{\"id\":" + std::to_string(r.id) +
                ",\"orderId\":" + std::to_string(r.orderId) +
                ",\"buyerId\":" + std::to_string(r.buyerId) +
                ",\"sellerId\":" + std::to_string(r.sellerId) +
                ",\"reason\":\"" + jsonEscape(r.reason) + "\"" +
                ",\"reviewReason\":\"" + jsonEscape(r.reviewReason) + "\"" +
                ",\"trackingNo\":\"" + jsonEscape(r.trackingNo) + "\"" +
                ",\"status\":" + std::to_string(static_cast<int>(r.status)) +
                ",\"version\":" + std::to_string(r.version) +
                ",\"applyAt\":" + std::to_string(toMillis(r.applyAt)) +
                ",\"approveAt\":" + std::to_string(toMillis(r.approveAt)) +
                ",\"deliveredAt\":" + std::to_string(toMillis(r.deliveredAt)) +
                ",\"arrivedAt\":" + std::to_string(toMillis(r.arrivedAt)) +
                ",\"receivedAt\":" + std::to_string(toMillis(r.receivedAt)) + "}";
    }
    json += "]";
    return json;
}

std::string WebUI::escrowJson(long long accountId) {
    if (accountId == 0)
        return errorJson("请先登录", static_cast<int>(Err::Unauthorized));
    Result<Account> me = auth.getAccount(accountId);
    if (!me.ok()) return errorJson(me.msg, static_cast<int>(me.code));
    if (!me.value.hasAbility(Admin))
        return errorJson("仅管理员可查看平台托管总额", static_cast<int>(Err::Forbidden));
    return "{\"ok\":true,\"balance\":" + std::to_string(trades.escrowBalance()) + "}";
}

std::string WebUI::registeredUsersJson(long long accountId) {
    // 仅管理员可见；其他身份返回空数组，避免泄露注册名单
    if (accountId == 0) return "[]";
    Result<Account> me = auth.getAccount(accountId);
    if (!me.ok() || !me.value.hasAbility(Admin)) return "[]";

    std::vector<RegisteredAccount> snapshot;
    {
        std::lock_guard<std::mutex> lock(uiMutex);
        snapshot = registered;
    }

    std::string json = "[";
    for (size_t i = 0; i < snapshot.size(); ++i) {
        if (i != 0) json += ",";
        json += "{\"id\":" + std::to_string(snapshot[i].id) +
                ",\"username\":\"" + jsonEscape(snapshot[i].username) + "\"}";
    }
    json += "]";
    return json;
}
