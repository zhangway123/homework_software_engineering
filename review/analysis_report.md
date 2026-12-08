# 二手交易系统 代码审查与需求实现分析报告

- 审查基准：`software/requirements.md`（v0.1，2026-10-16，共 21 条需求）
- 审查对象：`software/src/` 全部 34 个文件（C++ 源码约 6604 行）、`software/Makefile`、`software/build/` 下的既有测试脚本
- 审查日期：2026-12-07
- 审查方式：需求逐条追踪 + 静态代码审查 + 现有测试执行 + 针对可疑问题构造 HTTP 复现
- 审查原则：以需求为唯一判据；结论均可追溯到源码行号或可复现实验

---

## 1. 项目目标与需求概述

项目是一个“预约制二手交易平台”，核心业务是：买家预约 → 卖家确认 → 买家付款进入平台托管 → 卖家发货 → 买家确认收货 → 平台打款；同时包含商品发布审核、草稿、下架、退货、买卖双方消息、搜索排序、并发一致性与敏感数据安全等要求。

需求文档共 21 条：

| 分类 | 需求 ID |
|---|---|
| 功能需求（18 条） | REQ-001、003、004、005、006、007、008、009、010、011、012、013、014、015、016、025、026、027 |
| 非功能需求（3 条） | REQ-017（安全）、REQ-018（多端）、REQ-019（并发一致性） |

需求优先级：高 11 条，中 10 条（以文档标注为准）。文档中没有 REQ-002 与 REQ-020～024，本报告不臆造。

---

## 2. 技术栈与整体架构

### 2.1 技术栈

- 语言：C++17
- 构建：GNU Make + MinGW g++（`-std=c++17 -Wall -Wextra -Isrc`，链接 `-lws2_32`）
- 运行环境：Windows（`WebUI.cpp` 对非 Windows 直接 `#error`）
- HTTP：手写 Winsock2 阻塞式 HTTP/1.1 服务器，固定线程池
- 存储：纯内存 `Store`（`std::unordered_map`），统一 `std::mutex` 保护，无数据库、无持久化
- 前端：服务端内嵌 HTML/CSS/JS（`WebUI.cpp` 中以原始字符串返回），原生 `fetch`
- 测试：无独立测试目录、无 CI；`build/` 下有三个临时冒烟测试源码和一个 bash e2e 脚本

### 2.2 架构分层

```
浏览器
  │ HTTP (127.0.0.1，明文)
  ▼
WebUI（WebUI.cpp：路由、会话 Cookie、页面、JSON 序列化、参数解析）
  │ 直接调用 Service（UI 不写业务规则）
  ▼
Service 层
  AuthService / ProductService / TradeService / ReturnService
  SearchService / MessageService / TimeoutSweeper
  │ 所有方法在 store.mutexLock 下读写
  ▼
Store（内存表 + nextId + 少量索引）
  │
  ▼
Model（Account/Commodity/Reservation/Order/EscrowRecord/ReturnRequest/
       ReviewApplication/Conversation/Message/Enums）
```

### 2.3 模块清单

| 模块 | 文件 | 核心职责 | 主要输入 | 主要输出 | 依赖 |
|---|---|---|---|---|---|
| 公共基础 | `src/common/Result.h`、`Clock.h`、`ThreadPool.h` | 错误码、可注入时钟、有界线程池 | — | Result/Status、TimePoint、任务执行 | STL |
| 模型 | `src/model/*.h` | 账户、商品、预约、订单、托管、退货、审核、会话、消息 | — | 数据结构 | Enums/Clock |
| 存储 | `src/store/Store.h` | 全部内存表、互斥锁、全局 id、会话索引 | — | 表数据 | 模型 |
| 认证 | `AuthService` | 注册、登录、后台建号、充值 | 用户名/密码/角色 | 账户 id、账户快照 | Store、Clock |
| 商品 | `ProductService` | 建草稿、存草稿、提交审核、审核、下架、草稿清理 | 卖家 id、商品字段 | 商品/审核申请 id | Store、Clock |
| 交易 | `TradeService` | 预约、取消、卖家确认、付款、发货、收货、托管、超时 | 买家/卖家/预约/订单 id | 预约/订单 id、托管余额 | Store、Clock |
| 退货 | `ReturnService` | 退货申请、管理员审核、寄回、卖家确认收货、超时关闭 | 订单/退货 id | 退货 id、退款结果 | Store、Clock |
| 搜索 | `SearchService` | 关键词/分类/价格过滤与综合排序 | SearchQuery | SearchItem 列表 | Store、Clock |
| 消息 | `MessageService` | 会话幂等创建、发消息、列消息/会话、30 天清理 | 会话/发送者/内容 | 消息/会话 | Store、Clock |
| 后台清扫 | `TimeoutSweeper` | 每 30 秒调用四个 Service 的 sweep | — | 变更计数、日志 | 四个 Service |
| Web UI | `WebUI` | HTTP 路由、会话、页面、JSON、参数校验 | HTTP 请求 | HTTP 响应 | 六个 Service |
| 入口 | `main.cpp` | 组装对象、解析端口/线程数、启动 | 命令行 | 进程 | 全部 |
| 测试资产 | `build/e2e.sh`、`build/*_smoke.cpp` | HTTP 全流程、退款、超时、清扫线程冒烟 | — | 断言结果 | Service/WebUI |

> 说明：`Rating.h`、`ScoreConfig.h`、`ViewRecord.h` 只有注释、没有可编译结构体；`Store` 中也没有对应表。它们不构成模块，属于未实现占位。

### 2.4 核心数据流

1. **注册/登录**：`POST /api/register|/api/login` → `WebUI::handleRegister/handleLogin` → `AuthService::registerUser/login` → `Store.accounts/usernameIndex` → 返回 `Set-Cookie: sid=...`，后续身份只从 Cookie 推导（`sessionAccount`）。
2. **商品发布**：`POST /api/products` → `addProduct` 建 `Draft` → `POST /api/products/draft` → `saveDraft` 写字段与 `savedAt` → `POST /api/products/submit` → `submitForReview` 生成 `ReviewApplication` 并把商品置 `PendingReview` → `POST /api/review` → `review` 置 `Published`。
3. **交易与托管**：`reserve` 扣减 `remaining` 并建 `Reservation(Pending)` → `confirmReservation` 置 `Confirmed` 记 `confirmedAt` → `buy` 校验 2 小时时限、扣买家余额、建 `Order(Paid)` 和 `EscrowRecord(Held)` → `ship` 置 `Shipped` → `confirmReceipt` 把托管金额转入卖家并置 `Completed`。
4. **超时**：`TimeoutSweeper` 每 30 秒依次调用 `ProductService/TradeService/ReturnService/MessageService::sweepTimeouts`；预约 24h、付款 2h、发货 7d、收货 7d、退货寄回 7d、草稿/消息 30d。
5. **退货**：`apply` 建 `ReturnRequest(Pending)` → 管理员 `review` → 买家 `confirmDelivered` 填单号并置 `Delivered` → 卖家 `confirmReceived` 退款（托管中直接退；已打款则从卖家余额扣回）→ 订单 `Returned`。
6. **消息**：买家 `openConversation`（按 `productId:buyerId:sellerId` 幂等）→ `send` 写 `messages` 并维护 `messageIdsByConversation` 和 `lastMessageAt` → `list` 参与者只读、按时间排序。

---

## 3. 需求实现总体情况

| 状态 | 数量 | 需求 |
|---|---:|---|
| FULL（完整实现） | 2 | REQ-001、REQ-013 |
| PARTIAL（部分实现） | 15 | REQ-003、004、006、007、008、010、011、012、014、015、016、019、025、026、027 |
| MISSING（未实现） | 3 | REQ-005、REQ-009、REQ-018 |
| INCORRECT（实现错误/严重违背） | 1 | REQ-017 |
| UNVERIFIED（无法确认） | 0 | — |
| **合计** | **21** | |

详细逐条追踪见 `requirements_traceability.md`。

---

## 4. 缺陷清单（按优先级）

> 可信度：CONFIRMED = 已由代码或复现实验确认；LIKELY = 代码证据强但未完全复现；UNCERTAIN = 需更多信息。
> 本报告所有 CONFIRMED 项均有源码行号或 HTTP 复现记录。

| ID | 优先级 | 可信度 | 标题 | 关联需求 |
|---|---|---|---|---|
| D-001 | P0 | CONFIRMED | 未鉴权的 `/api/dev/account` 可匿名创建管理员并执行管理操作 | REQ-003/004/017 |
| D-002 | P1 | CONFIRMED | 密码明文存储、明文比较 | REQ-017 |
| D-003 | P1 | CONFIRMED | 多个只读接口无需登录，泄露跨用户与未公开商品数据 | REQ-004/017/025 |
| D-004 | P1 | CONFIRMED | 注册格式校验可被客户端 `skipValidation` 绕过 | REQ-017/027 |
| D-005 | P1 | CONFIRMED | `Commodity` 价格/余量未初始化，可发布出 `remaining=284439362` 的商品 | REQ-001/011/013 |
| D-006 | P1 | CONFIRMED | “已发布商品修改后重新审核”流程完全缺失 | REQ-009 |
| D-007 | P1 | CONFIRMED | 无版本号/页面令牌/旧页面失效机制 | REQ-007/009/019 |
| D-008 | P1 | CONFIRMED | 综合排序缺状态过滤、评价、浏览量、可配置权重、发布时间 tie-break | REQ-011 |
| D-009 | P1 | CONFIRMED | 站内通知系统完全缺失 | REQ-008/012/014/015/016/026 |
| D-010 | P1 | CONFIRMED | 违规隐藏状态不可达、无恢复、已交易商品无裁决 | REQ-010/025 |
| D-011 | P1 | CONFIRMED | 管理员凭工单查看私信与监管功能缺失 | REQ-005 |
| D-012 | P1 | MISSING=CONFIRMED | 敏感操作无审计日志 | REQ-017 |
| D-013 | P2 | CONFIRMED | 注册缺手机号、唯一性校验与手机号登录 | REQ-027 |
| D-014 | P2 | CONFIRMED | 连续 5 次密码错误不锁定 | REQ-027 |
| D-015 | P2 | CONFIRMED | 草稿 10 篇上限与到期前 3 天提醒缺失 | REQ-007 |
| D-016 | P2 | CONFIRMED | 驳回理由非必填、卖家看不到理由、无当日 5 次上限、无“审核驳回”状态 | REQ-025/026 |
| D-017 | P2 | CONFIRMED | 图片消息被整体拒绝 | REQ-006 |
| D-018 | P2 | CONFIRMED | 退货流程缺管理员确认送达/单号校验，通知缺失 | REQ-016 |
| D-019 | P2 | CONFIRMED | 仅 Web 端、无 APP，跨端 5 秒同步未实现 | REQ-018 |
| D-020 | P2 | CONFIRMED | 任意登录用户可无限自助充值 | REQ-015/017（风险） |
| D-021 | P2 | CONFIRMED | 全链路明文 HTTP，无 TLS/Secure Cookie | REQ-017 |
| D-022 | P3 | CONFIRMED | 消息内容校验不符文档约定（空白文本可发、未知 kind 当 Text） | REQ-006（文档约定） |
| D-023 | P3 | CONFIRMED | 余额不足错误码语义不符；`payDeadline`/`PendingPayment` 未使用 | REQ-014 |
| D-024 | P3 | LIKELY | 搜索 O(商品数×订单数) 且在全局锁内；全局大锁可扩展性风险 | REQ-019（间接） |
| D-025 | P3 | CONFIRMED | 消息清空后会话与索引永不清理 | REQ-006（维护性） |

**统计：P0 = 1，P1 = 11，P2 = 9，P3 = 4，合计 25。**

---

## 5. 缺陷详细分析

### D-001 未鉴权接口可匿名创建管理员（P0 / CONFIRMED）

- **关联需求**：REQ-003（管理员由系统预置或后台创建）、REQ-004（管理员与其他角色互斥）、REQ-017（敏感接口未授权调用必须 401/403）。
- **位置**：`src/ui/WebUI.cpp:1128-1131`（路由直接调用 `handleCreateAccount(request.body)`，不传会话身份）、`src/ui/WebUI.cpp:3335-3370`（`handleCreateAccount` 不检查任何登录态/管理员身份）、`src/service/AuthService.cpp:37-48`（`createAccount` 只查用户名重复）。
- **原因**：路由把“后台建号”当成本地测试接口暴露在公网可达的 HTTP 路由中，且服务端没有对调用者身份做任何校验；`role` 允许直接传 `4`（Admin）。
- **触发**：无需 Cookie，`POST /api/dev/account {"username":"anonadmin","password":"passw0rd","role":4}`。
- **复现**（已执行）：返回 `{"ok":true,"id":13,"username":"anonadmin","role":4}`；随后用该账号登录成功，并对一个真实待审核商品执行 `/api/review` 审批通过，返回 `{"ok":true}`。
- **影响**：任意匿名用户可获得完整管理员权限（审核、下架、退货裁决等），并可用同一接口批量创建任意角色账号，彻底破坏 REQ-003/004/017 的权限模型。属于交付阻断级缺陷。
- **修复建议**：删除该路由或仅在编译期 `#ifdef DEV_BUILD` 下启用；后台建号必须由已登录管理员调用，并在服务端校验 `hasAbility(Admin)`；管理员账号建议由启动时配置文件/环境变量预置，或只允许离线 CLI 创建。
- **回归测试**：未登录调用 `/api/dev/account` 必须 401/403；以买家/卖家身份调用必须 403；以管理员身份创建 Admin 成功；用 `role=6`（Admin|Seller）必须失败。

### D-002 密码明文存储与明文比较（P1 / CONFIRMED）

- **关联需求**：REQ-017 判断标准 3：“密码仅以 bcrypt/Argon2 哈希存储，数据库中明文密码记录数为 0”。
- **位置**：`src/model/Account.h:9`（`std::string password`）、`AuthService.cpp:13/31/44`（注册/建号直接保存，登录直接 `!=` 比较）。
- **原因**：账户模型没有哈希字段，也没有引入任何 KDF 依赖。
- **触发**：任何注册/建号流程；登录时明文比较。
- **影响**：内存转储、调试日志、后续持久化都会暴露明文口令；明确违反安全需求。当前 `/api/me` 未返回密码，因此不是即时远程泄露，但属于需求级安全缺陷。
- **修复建议**：增加 `passwordHash`/`salt`（bcrypt 或 Argon2id），注册时哈希、登录时校验；迁移期禁止明文比较；日志不得打印密码。
- **回归测试**：注册后断言 `Store.accounts[id]` 不含明文密码；用错误密码、正确密码分别登录；对哈希做已知向量校验。

### D-003 只读接口未鉴权，泄露跨用户与未公开商品数据（P1 / CONFIRMED）

- **关联需求**：REQ-004（角色只能执行被授权操作）、REQ-017（敏感接口 401/403 100%、敏感信息脱敏）、REQ-025（草稿/待审核仅卖家本人与管理员可见）。
- **位置**：`src/ui/WebUI.cpp:1073-1086`（`/api/users`、`/api/products`、`/api/reviews`、`/api/reservations`、`/api/orders`、`/api/returns`、`/api/escrow` 全部直接返回数据，不检查 `accountId`）；`WebUI.cpp:3851-3868`（`productsJson` 返回所有状态的商品）、`3870-3886`（所有审核申请含驳回理由）、`3888-3959`（所有预约/订单/退货与托管余额）。
- **原因**：鉴权只写在少数写接口里（如 `handleRecharge` 检查 `accountId==0`），读接口一律开放；UI 端的“按卖家/买家过滤”发生在前端 JS，服务端直接返回全量。
- **触发**：无 Cookie `GET /api/orders` 等。
- **复现**（已执行）：上述 7 个接口均返回 HTTP 200 且带真实数据，例如订单返回 `buyerId/sellerId/totalPrice/status`；商品接口返回草稿与审核中商品。
- **影响**：任何人可读取全部用户的预约、订单、退货理由、快递单号、托管总额，以及不属于自己的草稿/待审核商品；违反 REQ-025 可见性矩阵与 REQ-017 的鉴权要求。
- **修复建议**：读接口按会话身份过滤：买家/卖家只返回与自身相关的记录；商品列表对买家只返回 `Published`，草稿/待审核/下架/隐藏仅属主卖家与管理员可见；管理员列表接口校验 Admin。
- **回归测试**：无 Cookie 访问上述接口返回 401；买家读取不到他人订单；其他卖家读取不到草稿；管理员可读全部；`/api/products` 对买家不包含 Draft/PendingReview/OffShelf/Hidden。

### D-004 注册格式校验可被 `skipValidation` 绕过（P1 / CONFIRMED）

- **关联需求**：REQ-027（用户名 4–20 位且唯一、密码至少 8 位含字母数字；服务端校验）。
- **位置**：`src/ui/WebUI.cpp:3264-3285`（服务端信任请求体里的 `"skipValidation":true` 并跳过全部校验）；`AuthService.cpp:5-18`（Service 层不校验格式）。
- **触发**：`POST /api/register {"username":"z","password":"q","skipValidation":true}`。
- **复现**（已执行）：返回 `{"ok":true,"id":17,"username":"z","msg":"注册成功"}`；不带该字段时同样请求返回“用户名需为 4–20 位”。
- **影响**：任何客户端可创建 1 字符用户名、1 字符弱密码账号；违反 REQ-027，且为撞库/弱口令留下入口。前端页面还公开展示了该复选框（`WebUI.cpp:1495-1498`）。
- **修复建议**：删除 `skipValidation` 分支；格式校验下移到 `AuthService::registerUser`（服务端唯一权威）；测试需要构造异常数据时用独立测试入口而非生产接口。
- **回归测试**：弱用户名/弱密码/重复用户名/重复手机号均返回明确错误；绕过字段不再生效。

### D-005 `Commodity` 字段未初始化导致已发布商品余量/价格异常（P1 / CONFIRMED）

- **关联需求**：REQ-001（按实际余量预约）、REQ-011（展示余量与价格并排序）、REQ-013（售罄判定）。
- **位置**：`src/model/Commodity.h:17-23`（`Commodity c;` 后只设置 `id/sellerId/status`，`price/remaining/title/...` 未初始化）；`ProductService.cpp:94-109`（`submitForReview` 不校验字段是否已填写）；`ProductService.cpp:140-145`（审核通过直接把快照写入商品并置 `Published`）。
- **触发**：`POST /api/products` 建草稿后**不调用** `/api/products/draft`，直接 `/api/products/submit`，管理员通过。
- **复现**（已执行）：发布后的商品为 `{"id":76,"price":0.000000,"remaining":284439362,"status":2}`。
- **影响**：未定义行为（读取未初始化标量）；商品以 0 元、2.8 亿件库存上架，可被无限预约，搜索排序与售罄判断全部失真。REQ-017 明确要求“服务端独立校验，不依赖前端”，因此“正常 UI 会先保存草稿”不能作为免责理由。
- **修复建议**：`Commodity::create` 显式初始化全部字段；`submitForReview` 校验标题非空、价格 > 0、余量 >= 0 等；审核通过前再次校验快照完整性；建议开启编译器 `-Wmaybe-uninitialized`/UBSan（Windows 下可用 `-fsanitize=undefined` 的 MSYS2 构建验证）。
- **回归测试**：不保存草稿直接提交必须被拒绝；创建后各字段为确定的 0/空值；审核通过的商品价格/余量在合法范围。

### D-006 已发布商品修改与重新审核流程缺失（P1 / CONFIRMED）

- **关联需求**：REQ-009（卖家可修改已发布商品；修改须审核；审核期间不可见；已有预约需终止并通知）。
- **位置**：`ProductService.cpp:61-64`（`saveDraft` 只允许 `Draft/OffShelf`）、`88-92`（`submitForReview` 只允许 `Draft/OffShelf`）；`ProductService.cpp:101`（审核类型恒为 `Create`）；`ProductService.cpp:150` 的 `Modify` 分支永远不会进入；WebUI 没有“修改已发布商品”的路由。
- **复现**（已执行）：对 `Published` 商品调用 `/api/products/draft` 返回 `{"ok":false,"code":5,"msg":"only draft or offshelf can be edited"}`。
- **影响**：REQ-009 整条需求未实现；卖家无法修改已发布商品，也无法触发“审核期间隐藏 + 终止预约 + 通知买家”。`ReviewApplication.pastSnapshot` 的回滚能力形同虚设。
- **修复建议**：新增 `editPublishedProduct`：保存 `pastSnapshot`，生成 `type=Modify` 的审核申请，商品置 `PendingReview`（对买家不可见），并遍历该商品 `Pending/Confirmed` 预约置 `Cancelled`、归还库存、发通知；审核通过应用新快照，驳回回滚 `pastSnapshot` 并恢复 `Published`。
- **回归测试**：修改已发布商品 → 审核期间买家搜索不到；预约被终止且库存恢复；通过后内容更新并恢复可见；驳回后仍为旧版本且可见。

### D-007 无版本号/页面令牌/旧页面失效机制（P1 / CONFIRMED）

- **关联需求**：REQ-019（乐观锁 `version` + 页面令牌；版本不一致拒绝；旧页面 1 秒内提示并刷新；重复打开页面旧页面失效）；REQ-007（双窗口保存草稿版本冲突）。
- **位置**：`src/model/Commodity.h:6-16`（无 `version`）；`ProductService.cpp:39-72`（`saveDraft` 无版本参数、无比较）；`src/common/Result.h:7` 的 `VersionConflict` 从未使用；`WebUI` 无页面令牌。
- **复现**（已执行）：同一草稿两个“窗口”先后保存，两次都返回 `{"ok":true}`，没有版本冲突；创建 12 篇草稿全部成功。
- **影响**：并发/旧页面写入按“最后写入者覆盖”，无法满足 REQ-019 的“旧版本覆盖新数据次数为 0”。虽然 100 并发预约的库存不变量成立（见测试报告），但页面级一致性要求未满足。
- **修复建议**：给 `Commodity`（以及草稿、预约等可变实体）加 `version`；写接口携带版本号，`saveDraft/submit/cancel/confirm/buy` 在锁内比较版本，不一致返回 `VersionConflict`；前端保存后轮询/推送并在 1 秒内提示刷新；为页面发放短期令牌，旧令牌写操作一律拒绝。
- **回归测试**：双窗口保存旧版本必须返回版本冲突；重复打开同一编辑页后旧页写操作 100% 被拒；刷新后数据与新窗口一致。

### D-008 综合排序未按需求实现（P1 / CONFIRMED）

- **关联需求**：REQ-011（关键词/分类/价格/状态查询；匹配度 50% + 评价 20% + 浏览量 10% + 销量 20%；归一化 0–100；权重可配置；同分按发布时间倒序；无评价取分类均值；浏览量 24h 去重）。
- **位置**：`SearchService.cpp:14-16`（硬编码 `0.8/0.2`）、`38-109`（只按关键词匹配与销量）；`SearchService.h:12-18`（`SearchQuery` 无 `status`）、`21-32`（`SearchItem` 无评价/浏览量字段）、`37-43`（注释自认“当前阶段只用匹配度和销量”）；`SearchService.cpp:105-109`（同分按销量、再按 id 升序，而非发布时间倒序）。
- **复现**（已执行）：`/api/search?category=c&status=OffShelf` 与 `status=Published`、无 `status` 返回完全相同的商品集合，证明状态参数被忽略；结果中的 `totalScore` 恒为 `0.8*match + 0.2*sales`。
- **影响**：REQ-011 的高优先级排序规则只实现了一部分；`Rating/ViewRecord/ScoreConfig` 仍是注释占位，无法按评价、浏览量排序，权重也不可配置；同分顺序与需求不符。
- **修复建议**：启用 `Rating/ViewRecord/ScoreConfig` 模型与 Store 表；`recordView` 按 `(productId, viewerId)` 24h 去重；统计近 30 天评价均值（无评价取分类均值）与 UV；归一化四项后按配置权重加权；`publishedAt` 在审核通过时写入并用于同分倒序；`SearchQuery` 增加状态过滤。
- **回归测试**：人工核算 3 个商品的四项分数与顺序；修改销量/评价/浏览量后排序变化符合权重；同分商品按发布时间倒序；`status` 过滤生效；售罄商品仍可被搜索。

### D-009 站内通知系统完全缺失（P1 / CONFIRMED）

- **关联需求**：REQ-008（批准发布后卖家与管理员均收到通知）、REQ-012（取消结果通知买卖双方）、REQ-014（超时取消通知双方）、REQ-015（退款关闭通知双方）、REQ-016（退货各节点）、REQ-026（驳回通知卖家）。
- **位置**：`src/store/Store.h:23-63` 无通知表；全仓 `grep notification/notify` 仅命中线程池条件变量与 `MessageService` 注释；`ProductService::review`、`TradeService::sweepTimeouts`、`ReturnService::*` 均无通知调用。
- **影响**：所有要求“通知”的验收点均无法通过；用户只能反复刷新页面自行发现状态变化。
- **修复建议**：新增 `Notification` 模型与 Store 表（接收人、类型、业务 id、已读、时间），在审核通过/驳回、预约取消/超时、付款、发货、退款、退货节点写入；UI 增加通知列表与未读计数；通知在锁外发送，避免持锁调用其他服务。
- **回归测试**：发布审核通过后卖家与管理员各有一条通知；买家取消/系统超时后双方各有一条；退款关闭后双方各有一条；驳回后卖家收到含理由的通知。

### D-010 违规隐藏、状态恢复与已交易商品裁决缺失（P1 / CONFIRMED）

- **关联需求**：REQ-010（管理员可判定违规并隐藏，效果等同下架；已预约终止；已交易由管理员参考双方意见裁决）、REQ-025（“已下架”与“违规隐藏”恢复权限不同：下架卖家可重新提交，隐藏仅管理员可恢复）。
- **位置**：`Enums.h:5` 定义了 `Hidden`，但全仓无任何 `ProductStatus::Hidden` 赋值；`ProductService.cpp:164-204` 卖家与管理员都走同一路径置 `OffShelf`；无“恢复”接口；已交易（`Completed`）预约在 `removeFromShelf` 中被跳过，后续无裁决流程。
- **复现**（已执行）：管理员对已发布商品执行 `/api/products/remove`，结果为 `status=3`（OffShelf），没有 `status=4`（Hidden）的入口。
- **影响**：REQ-010 的“违规隐藏”和 REQ-025 的恢复权限差异无法实现；已付款交易在下架后没有管理员裁决机制。
- **修复建议**：新增 `hideForViolation(adminId, productId)` 置 `Hidden` 并记录操作人/时间；新增 `restore`：卖家只能恢复 `OffShelf` 到草稿重提，管理员才能恢复 `Hidden`；对 `Completed` 订单提供“继续/终止交易”裁决入口并联动退货。
- **回归测试**：管理员隐藏后买家不可见；卖家无法恢复 Hidden；卖家可重提 OffShelf；已付款订单下架后管理员裁决生效。

### D-011 管理员凭工单查看私信与监管功能缺失（P1 / CONFIRMED）

- **关联需求**：REQ-005（存在举报/投诉工单时，管理员凭工单只读查看该商品下买卖双方会话，不可导出、不可浏览无关会话、写审计日志）。
- **位置**：`MessageService.h:53-61` 注释明确说明当前没有 `ComplaintTicket/AuditLog`，因此不提供管理员查看接口；`MessageService.cpp:214-247` 的 `list` 只允许会话参与方；`Store.h` 无工单表。
- **影响**：REQ-005 整条未实现；管理员无法依据沟通记录判断违规。
- **修复建议**：新增 `ComplaintTicket`（商品、举报人、状态）与 `ModerationService::viewConversationWithTicket(adminId, ticketId)`：校验管理员、工单处理中、工单商品/买卖双方与会话一致；只返回副本；先写 `AuditLog`，日志失败则不返回内容。
- **回归测试**：无工单时管理员查看被拒；工单商品不匹配被拒；可查看范围内会话只读；访问无关会话 403；审计记录 100%。

### D-012 敏感操作无审计日志（P1 / CONFIRMED）

- **关联需求**：REQ-017（审核、禁售/下架、打款、退款、角色变更、查看私信、订单状态流转全部服务端鉴权并留审计日志，留痕率 100%）。
- **位置**：`Store.h` 无 `AuditLog` 表；`ProductService::review/removeFromShelf`、`TradeService::buy/ship/confirmReceipt/sweepTimeouts`、`ReturnService::review/confirmReceived`、`AuthService::createAccount/recharge`、`WebUI::handleCreateAccount` 均无日志写入（只有 `std::cout` 调试输出）。
- **影响**：无法追溯谁在何时执行了敏感操作，REQ-017 验收直接失败；出现纠纷时无证据链。
- **修复建议**：新增 `AuditLog{id, actorId, action, targetType, targetId, at, detail, result}`；在所有敏感 Service 方法内（持锁时）写入；`std::cout` 不能替代审计。
- **回归测试**：逐一调用审核/下架/打款/退款/角色变更/查看私信，断言审计表新增记录且操作人、目标、时间正确；失败操作也应有记录。

### D-013 注册缺手机号、唯一性校验与手机号登录（P2 / CONFIRMED）

- **关联需求**：REQ-027（注册须提供用户名、密码与手机号；手机号唯一 11 位；登录支持“用户名或手机号 + 密码”）。
- **位置**：`Account.h:5-10` 无手机号字段；`WebUI.cpp:1470-1501` 注册表单只有用户名/密码/确认密码；`WebUI.cpp:3254-3302` 与 `AuthService.cpp:5-18` 不接收/不校验手机号；`AuthService.cpp:27-33` 只按用户名查索引。
- **复现**（已执行）：注册时携带 `phone` 字段仍成功但不保存；用手机号作为用户名登录返回“用户名或密码错误”。
- **影响**：REQ-027 的手机号相关验收全部失败；REQ-017 的手机号脱敏验收也因无数据而无从满足。
- **修复建议**：`Account` 增加 `phone`，新增 `phoneIndex` 保证唯一；注册校验 11 位数字；登录按“用户名或手机号”解析；接口响应统一脱敏为 `138****1234`。
- **回归测试**：重复手机号拒绝；非 11 位拒绝；用户名/手机号两种方式登录成功；响应中无明文手机号。

### D-014 连续密码错误不锁定（P2 / CONFIRMED）

- **关联需求**：REQ-027（连续 5 次密码错误锁定 15 分钟）。
- **位置**：`AuthService.cpp:20-35` 无失败计数、无锁定时间、无 `Locked` 使用（`Result.h:8` 的 `Locked` 闲置）。
- **复现**（已执行）：同一账号连续 6 次错误密码后，第 7 次正确密码仍登录成功。
- **影响**：可无限暴力尝试口令，违反 REQ-027。
- **修复建议**：在账户或独立表中记录 `failedCount/lockedUntil`；失败 5 次锁定 15 分钟；锁定期间返回统一错误；成功登录清零。
- **回归测试**：5 次失败后正确密码也被拒；15 分钟后恢复；成功登录后计数清零。

### D-015 草稿 10 篇上限与 3 天提醒缺失（P2 / CONFIRMED）

- **关联需求**：REQ-007（草稿箱最多 10 篇，超出拒绝新建；到期前 3 天站内提醒；到期自动删除）。
- **位置**：`ProductService.cpp:22-37`（`addProduct` 不统计草稿数）、`208-227`（`sweepTimeouts` 只做 30 天删除，无 3 天提醒）。
- **复现**（已执行）：连续创建 12 篇草稿，12/12 成功。
- **影响**：可无限建草稿；到期前无提醒；30 天删除虽实现，但用户可能到期才发现内容丢失。
- **修复建议**：`addProduct` 在锁内统计该卖家 `Draft` 数量，>=10 返回 `LimitExceeded`；`sweepTimeouts` 对剩余 3 天的草稿生成一次性提醒（需通知模块）；删除前按需求处理。
- **回归测试**：第 11 篇草稿被拒且不覆盖旧草稿；剩余 3 天时产生提醒；第 31 天草稿被清理。

### D-016 审核驳回规则不完整（P2 / CONFIRMED）

- **关联需求**：REQ-026（驳回须说明理由，理由必填，站内通知卖家，可修改后再提交，同一商品每天不超过 5 次）、REQ-025（“审核驳回”状态仅卖家可见并显示理由）。
- **位置**：`ProductService.cpp:146-158`（驳回不校验 `reason` 非空）；`WebUI.cpp:3464-3488`（`reason` 可选）；`Enums.h:5` 无 `Rejected` 状态；`ProductService.cpp:74-109` 无每日计数；`WebUI.cpp:3851-3868` 的 `productsJson` 不返回驳回理由，卖家页面也不展示。
- **复现**（已执行）：管理员以空理由驳回返回 `{"ok":true}`；商品回到 `status=0`（Draft），没有“审核驳回”状态；同一商品当日连续提交 6 次全部成功。
- **影响**：卖家不知道驳回原因；无法限制恶意反复提交；REQ-025 的七状态矩阵缺一项。
- **修复建议**：驳回时 `reason.empty()` 返回 `InvalidArg`；新增 `Rejected` 状态或独立的驳回记录并在卖家端展示；按商品记录每日提交次数，超过 5 次返回 `LimitExceeded`；接入通知。
- **回归测试**：空理由驳回失败；驳回后卖家可见理由；第 6 次提交被拒；次日恢复。

### D-017 图片消息被整体拒绝（P2 / CONFIRMED）

- **关联需求**：REQ-006（消息形式：文字、图片）。
- **位置**：`MessageService.cpp:172-176` 直接返回 `image message not supported yet`；`WebUI.cpp:3817` 只把 `"image"` 映射为 `MessageKind::Image`，其余一律 Text。
- **复现**（已执行）：发送 `kind=image, content=a.png` 返回 `{"ok":false,"code":1,"msg":"image message not supported yet"}`。
- **影响**：图片消息不可用，REQ-006 部分未实现。
- **修复建议**：实现 `looksLikeImageUrl`（非空、长度上限、扩展名白名单），或增加文件上传接口与静态资源服务；继续只存地址不存二进制。
- **回归测试**：合法图片地址成功、非法扩展名失败、空地址失败；消息列表正确回显。

### D-018 退货流程缺口（P2 / CONFIRMED）

- **关联需求**：REQ-016（管理员审核通过 → 买家寄回并提供单号 → **管理员确认快递送达**、卖家确认收到 → 退款；7 天未寄回则交易维持；通知双方）。
- **位置**：`ReturnService.cpp:111-147`（`confirmDelivered` 不要求单号非空，直接置 `Delivered`；无“管理员确认送达”步骤）、`149-214`（只有卖家确认收货）；通知缺失（见 D-009）。
- **影响**：空单号可推进流程；管理员缺少“确认送达”节点；与需求描述不完全一致。
- **修复建议**：`confirmDelivered` 校验 `trackingNo` 非空并记录；新增管理员 `confirmArrival` 状态流转；接入通知；可考虑对 `trackingNo` 做格式校验。
- **回归测试**：空单号被拒；管理员确认送达后才能由卖家确认收货；超 7 天关闭且不退款。

### D-019 多端支持与跨端同步缺失（P2 / CONFIRMED）

- **关联需求**：REQ-018（手机 APP 与桌面网站功能一致；一端保存后另一端刷新或 5 秒内自动同步；断网恢复 30 秒内同步）。
- **位置**：`WebUI.cpp:22-27` 仅 Windows Winsock 实现，无移动端；`WebUI.cpp:3024` 只有消息页每 5 秒轮询；`app.js` 的 `window.addEventListener('focus', refreshMe)` 只刷新账户信息（`WebUI.cpp:835-836`）；订单/商品/卖家/管理页需手动刷新（如 `refreshBtn`）。
- **影响**：REQ-018 无法验收；跨端数据一致性只能依赖手动刷新。
- **修复建议**：若交付范围包含 APP，需单独实现移动端；Web 端为订单/商品/管理页增加 5 秒轮询或服务端推送；统一时间戳与版本号，断网恢复后拉取最新。
- **回归测试**：两端执行同一功能清单；一端写操作后 5 秒内另一端可见；断网恢复 30 秒内同步。

### D-020 任意登录用户可无限自助充值（P2 / CONFIRMED）

- **关联需求**：REQ-015（货款托管与支付真实性）、REQ-017（敏感操作服务端鉴权）。需求没有明确“充值”业务，但这是测试准备页的便利功能。
- **位置**：`AuthService.cpp:61-73`（`recharge` 只校验金额 > 0）、`WebUI.cpp:3372-3393`（任何登录用户可给自己充值）。
- **影响**：用户可凭空增加余额，绕过真实支付完成交易，破坏托管资金模型的真实性；如果作为交付系统保留，属于严重业务风险。
- **修复建议**：生产构建移除该接口，或改为管理员专用并接入真实支付回调；至少限制单笔/日累计额度并写审计。
- **回归测试**：非管理员调用被拒；支付未成功前余额不变；审计记录完整。

### D-021 全链路明文 HTTP（P2 / CONFIRMED）

- **关联需求**：REQ-017 判断标准 3（全部接口经 HTTPS 传输）。
- **位置**：`WebUI.cpp:1222-1267` 直接 `bind` 明文 socket；`WebUI.cpp:3326` 会话 Cookie 只有 `HttpOnly; SameSite=Lax`，没有 `Secure`。
- **影响**：当前只监听 `127.0.0.1`，本地演示风险有限；但作为交付系统不满足 HTTPS 要求，凭据与会话可被窃听。
- **修复建议**：在反向代理（Nginx/Caddy）终止 TLS，或引入 TLS 库；Cookie 加 `Secure`；增加 HSTS、CSP、X-Content-Type-Options 等响应头。
- **回归测试**：所有接口仅 HTTPS 可达；HTTP 自动跳转；Cookie 带 Secure；抓包无明文口令。

### D-022 消息内容校验与文档约定不一致（P3 / CONFIRMED）

- **关联需求**：REQ-006 的模型注释约定（Text 去首尾空白后不能为空；Image 扩展名白名单）；需求正文只写“文字、图片”。
- **位置**：`MessageService.cpp:163-171`（只判 `content.empty()`，未 trim；长度上限有）、`WebUI.cpp:3817`（未知 kind 一律当 Text）。
- **复现**（已执行）：发送 `content="   "` 返回 `{"ok":true,"messageId":75}`。
- **影响**：可产生空白消息；非法 kind 不被拒绝；体验与文档约定不符。
- **修复建议**：Text 先 trim 再判空；未知 kind 返回 `InvalidArg`；图片按白名单校验。
- **回归测试**：纯空白被拒；未知 kind 被拒；超长被拒；合法消息成功。

### D-023 余额不足错误码与订单字段语义问题（P3 / CONFIRMED）

- **关联需求**：REQ-014（2 小时内付款、付款即成交）、REQ-015（托管）。
- **位置**：`TradeService.cpp:181-182`（余额不足返回 `Err::InvalidState`）、`Order.h:20`（`payDeadline` 存在但从未赋值）、`TradeService.cpp:186-192`（订单直接置 `Paid`，`OrderStatus::PendingPayment` 从未使用）。
- **影响**：前端无法区分“余额不足”与“状态非法”；订单卡片依赖的 `payDeadline` 永远为 0，倒计时逻辑退化；枚举存在死代码。
- **修复建议**：余额不足使用专门错误（可新增 `InsufficientBalance` 或 `InvalidArg` 并给出明确提示）；要么删除 `PendingPayment/payDeadline`，要么按“创建待付款订单 → 支付回调置 Paid”建模；保证 UI 字段有值。
- **回归测试**：余额不足返回可识别错误码；订单支付前后状态与时间字段符合模型；前端倒计时正确。

### D-024 搜索与全局锁的可扩展性风险（P3 / LIKELY）

- **关联需求**：REQ-019（并发写一致性）间接相关；需求未给出吞吐指标。
- **位置**：`SearchService.cpp:39`（整个搜索持 `store.mutexLock`）、`49-60`（对每个商品遍历全部订单统计销量，复杂度 O(P×O)）；`ProductService::listProducts`、`TradeService::listOrders` 等也在全局锁内复制全表。
- **影响**：数据量增大时搜索会长时间阻塞所有读写；100 并发预约的压测通过，但属于小数据量下的锁串行化，不是可扩展方案。
- **修复建议**：增加 `ratingsByProduct`、`salesByProduct30d` 等索引/预聚合；读操作使用读写锁或快照；搜索分页与缓存。
- **回归测试**：构造 10 万订单/1 万商品的基准，测量 P95 延迟与锁等待；并发读写下无超时。

### D-025 空会话与索引不清理（P3 / CONFIRMED）

- **关联需求**：REQ-006（消息留存 30 天）。
- **位置**：`MessageService.cpp:318-351` 删除过期消息并清理 `messageIdsByConversation`，但从不删除 `conversations` 与 `conversationIndex`；代码注释（346-348）也承认“会话表会缓慢增长，可接受”。
- **影响**：长期运行时会话表与索引无限增长；重新打开同一商品会产生“复用旧空会话”，不影响功能但占用内存。
- **修复建议**：删除最后一条消息且 `createdAt` 超过保留期的会话，同时删除对应索引；或定期压缩。
- **回归测试**：消息全部过期后会话与索引被清理；重新打开会新建会话。

---

## 6. 风险评估

| 风险 | 等级 | 说明 |
|---|---|---|
| 权限提升 | 极高 | D-001 使匿名用户成为管理员，任何后续业务数据都可被操作。 |
| 数据泄露 | 高 | D-003 暴露全部订单、退货理由、快递单号、草稿；D-002 明文口令。 |
| 业务正确性 | 高 | D-005 未初始化库存可导致无限预约/错误定价；D-008 排序不符合需求；D-006 修改重审缺失。 |
| 一致性 | 中高 | D-007 无版本控制；虽有全局锁保证库存不超卖，但页面级旧写会覆盖新数据。 |
| 合规/审计 | 高 | D-011/D-012 监管与审计缺失，REQ-005/017 无法验收。 |
| 交付完整性 | 高 | REQ-005/009/018 三条整条缺失；15 条部分实现。 |
| 可运维性 | 中 | 无持久化、无 CI、测试资产位于 `build/` 且未纳入版本管理；进程重启数据全失。 |
| 性能 | 低-中 | 全局互斥锁 + O(P×O) 搜索；当前规模可用，扩展性不足。 |

---

## 7. 测试与验证结果摘要

- 构建：`make -B -j4` 成功，`-Wall -Wextra` 无警告。
- 现有测试：4 套（`return_smoke` 44 断言、`sweep_smoke` 39、`sweeper_smoke` 11、`e2e.sh` 20 检查）全部通过，共 114 个断言。
- 补充验证：5 组脚本，覆盖鉴权/数据暴露、注册绕过、业务规则、并发 20 买家、100 并发 × 10 轮压力；发现并确认 D-001/003/004/005/006/007/008/015/016/017/025 等。
- 并发结论：REQ-019 的“100 并发抢 1 件，成功 1、失败 99、余量 0、预约 1 条，重复 10 轮一致”全部通过；“同一买家并发 10 次仅 1 条预约”通过。说明全局互斥锁下的库存不变量是可靠的。
- 详细命令、输出与未执行项见 `test_and_validation.md`。

---

## 8. 未分析范围与限制

- `software/report4/`、`software/software_repport/`、`software/uml/`、`report.tex/pdf`、`实验*` 等文档/归档材料未纳入代码审查；它们不是需求基准。
- 未做真实多端 APP、HTTPS 抓包、数据库明文密码扫描——对应功能/组件不存在（见测试报告“未执行项”）。
- 未使用 Valgrind/ASan 做内存级未初始化检测（Windows/MinGW 环境限制）；D-005 通过 HTTP 观察到 `remaining=284439362`，已足以确认。
- 未修改任何业务源码、配置或原始测试；仅重新构建了 `build/` 产物，并在 `software/review/` 新增本报告。

---

## 9. 总体结论

项目已经搭建出清晰的分层架构，核心交易主链路（预约 → 确认 → 付款托管 → 发货 → 收货 → 打款）和退货主链路可以跑通，库存扣减/回补、托管金额、超时清扫在现有测试与 100 并发 × 10 轮压力下表现正确，代码整体可读性较好，Service 层普遍使用了锁与鉴权，模型与需求术语基本对齐。

但以 `requirements.md` 为基准，当前实现**不能视为需求完成**：

1. 存在 1 个 P0 级权限提升漏洞（匿名创建管理员），以及明文口令、未鉴权读接口两个 P1 级安全问题；
2. REQ-005、REQ-009、REQ-018 三条整条未实现，15 条仅部分实现；
3. REQ-019 虽然库存不变量通过，但版本号/页面令牌/旧页面失效完全缺失；
4. REQ-011 的排序只实现两项、REQ-017 的审计与脱敏基本缺失；
5. 通知系统整体缺失，导致 6 条需求的验收点无法通过。

建议在继续功能开发前，优先修复 P0/P1 安全与正确性问题，再按需求补齐审核修改、监管审计、通知与搜索排序，最后补一套可纳入 CI 的自动化测试。

---

## 10. 后续改进建议（按顺序）

1. **立即**：关闭/门控 `/api/dev/account`；所有读接口按会话与角色过滤；密码改哈希；移除 `skipValidation`；初始化 `Commodity` 并在提交/审核时做字段校验。
2. **高优先**：实现通知模块与审计日志（两者是 REQ-005/008/012/014/015/016/017/026 的共同基础设施）；实现已发布商品修改重审与版本控制。
3. **中优先**：补齐草稿箱上限/提醒、审核驳回规则与状态、违规隐藏与恢复、退货管理员确认送达、手机号注册/登录与锁定。
4. **体验与扩展**：搜索四项加权与可配置权重、发布时间 tie-break、浏览量去重与评价统计；多端同步方案；HTTPS 与安全响应头。
5. **工程化**：把 `build/` 下的冒烟测试迁入 `tests/` 并接入 CI；增加并发/安全回归；增加持久化（数据库或快照）以避免重启丢数据；对全局锁与搜索做索引化改造。
