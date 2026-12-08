# 需求与代码追踪矩阵（Requirements Traceability）

- 需求基准：`software/requirements.md`（21 条：REQ-001、003～019、025～027）
- 状态定义：
  - **FULL**：需求的可验证行为全部实现；
  - **PARTIAL**：主路径可用，但存在明确未实现/不符合的验收点；
  - **MISSING**：未找到实现；
  - **INCORRECT**：存在实现，但关键行为与需求相悖；
  - **UNVERIFIED**：无法从代码或测试确认。
- 代码位置均相对 `software/`。

---

## 1. 总览矩阵

| 需求 ID | 摘要 | 分类/优先级 | 实现模块与代码位置 | 实现状态 | 验证状态 | 分析结论 |
|---|---|---|---|---|---|---|
| REQ-001 | 商品预约、余量扣减、防重复、售罄/并发边界 | 功能/高 | `TradeService.cpp:47-82` `reserve`；`Commodity.h:41-43` `can_reserve`；`TradeService.cpp:34-44` `hasActiveReservation` | FULL | 已测：20 并发 + 100 并发×10 轮；余量 1→0，成功 1、失败 99，预约 1 条 | 主路径与并发不变量符合；通知不在本需求内 |
| REQ-003 | 注册/登录；管理员预置或后台创建 | 功能/高 | `AuthService.cpp:5-35`；`WebUI.cpp:3254-3333`；`WebUI.cpp:1128-1131`、`3335-3370` | PARTIAL | 已测：注册/登录可用；匿名可建管理员（D-001） | 注册登录可用；管理员“预置/后台”实际是公开测试接口，权限模型被绕过 |
| REQ-004 | 买家/卖家/管理员角色权限；管理员互斥 | 功能/高 | `Enums.h:3` Role 位掩码；`Account.h:23-25`；各 Service 的 `hasAbility` 检查；`WebUI.cpp:3335-3369` 角色白名单 | PARTIAL | 已测：买家发货被拒、非管理员审核被拒、`role=6` 被拒 | 操作级鉴权基本到位；但管理员可被匿名创建，读接口无授权，见 D-001/D-003 |
| REQ-005 | 管理员凭举报工单只读查看私信、监管、审计 | 功能/高 | 无；`MessageService.h:53-61` 注释说明未实现；`Store.h` 无工单/审计表 | MISSING | 未执行（功能不存在） | 整条缺失，见 D-011/D-012 |
| REQ-006 | 买卖双方文字/图片沟通；消息留存 30 天 | 功能/中 | `MessageService.cpp:66-351`；`WebUI.cpp:3744-3823`；`TimeoutSweeper.cpp:61-82` | PARTIAL | 已测：文字发送/列表/会话幂等；sweeper 清理 30 天消息；图片被拒；空白文本可发 | 文字与 30 天留存达标；图片未实现（D-017），校验细节不符（D-022） |
| REQ-007 | 草稿保存、草稿箱 10 篇、30 天保留、3 天提醒、双窗口 | 功能/中 | `ProductService.cpp:22-72`、`208-227`；`Commodity.h:14-15` | PARTIAL | 已测：保存/30 天删除通过；12 篇草稿全部成功；双窗口保存无冲突 | 保存与 30 天删除达标；10 篇上限、3 天提醒、双窗口提示缺失（D-015/D-007） |
| REQ-008 | 草稿提交审核、批准发布、双方通知 | 功能/高 | `ProductService.cpp:74-162`；`WebUI.cpp:3443-3488` | PARTIAL | 已测：提交/通过/驳回可用 | 审核主流程可用；发布通知完全缺失（D-009） |
| REQ-009 | 已发布商品修改需重新审核，审核期不可见、终止预约 | 功能/中 | `ProductService.cpp:61-64`、`88-92`、`101`、`150`；无修改入口 | MISSING | 已测：对 Published 调 saveDraft 被拒 | 整条缺失；`ReviewType::Modify` 分支不可达（D-006） |
| REQ-010 | 卖家/管理员下架、管理员违规隐藏、已交易裁决 | 功能/高 | `ProductService.cpp:164-204` `removeFromShelf` | PARTIAL | 已测：卖家/管理员下架生效；状态为 OffShelf | 下架可用；违规隐藏、恢复、已交易裁决缺失（D-010） |
| REQ-011 | 关键词/分类/价格/状态查询；四项加权排序；可配置权重 | 功能/高 | `SearchService.cpp:38-112`；`SearchService.h:12-32`；`WebUI.cpp:3825-3849` | PARTIAL | 已测：关键词/分类/价格可用；`status` 参数无效；权重硬编码 0.8/0.2 | 仅匹配度+销量，缺评价/浏览量/状态过滤/配置/发布时间 tie-break（D-008） |
| REQ-012 | 买家取消预约；24h 未确认自动取消并释放余量；通知 | 功能/高 | `TradeService.cpp:84-110`、`281-302` | PARTIAL | 已测：手动取消、24h 超时释放余量（sweep_smoke） | 取消/超时/余量正确；双方通知缺失（D-009） |
| REQ-013 | 售罄展示、仍可搜索、不可预约 | 功能/中 | `SearchService.cpp:88-90`；`WebUI.cpp:1892-1897`；`Commodity.h:41-43` | FULL | 已测：余量 0 时 `soldOut=true`、仍出现在搜索结果、再预约被拒 | 符合 |
| REQ-014 | 卖家确认；2h 内付款；超时取消并通知 | 功能/高 | `TradeService.cpp:112-204`、`281-302` | PARTIAL | 已测：确认/付款/2h 超时取消（sweep_smoke、e2e） | 主流程正确；超时通知缺失；`payDeadline`/`PendingPayment` 未用（D-009/D-023） |
| REQ-015 | 平台托管；确认收货打款；7 天未发货退款；7 天未收货自动打款 | 功能/高 | `TradeService.cpp:150-279`、`304-337`；`EscrowRecord.h` | PARTIAL | 已测：付款托管、收货打款、7 天退款、7 天自动打款（e2e/sweep_smoke） | 资金流转正确；退款/关闭通知缺失（D-009）；自助充值破坏资金真实性（D-020） |
| REQ-016 | 退货申请→管理员审核→寄回→管理员确认送达+卖家确认→退款；7 天超时 | 功能/中 | `ReturnService.cpp:35-232`；`WebUI.cpp:3638-3730` | PARTIAL | 已测：完整退货、7 天超时、卖家余额扣回（return_smoke、e2e） | 主流程正确；缺管理员确认送达/单号校验/通知（D-018/D-009） |
| REQ-017 | 前后端分离；敏感信息不上前端；接口脱敏；HTTPS；密码哈希；敏感接口 401/403；审计 100% | 非功能/高 | `WebUI.cpp` 全部路由；`Account.h:9`；`AuthService.cpp:31`；无审计表 | INCORRECT | 已测：7 个 GET 无鉴权返回 200+数据；匿名建管理员；明文密码代码确认；HTTP 明文 | 架构前后端分离成立，但安全验收多项失败（D-001/D-002/D-003/D-012/D-021） |
| REQ-018 | APP+网站功能一致；5 秒内跨端同步；旧版本不覆盖 | 非功能/中 | 仅 `WebUI.cpp`（Windows Web）；消息页 5s 轮询（3024）；无 APP | MISSING | 未执行（无 APP/无跨端客户端） | 整条缺失；Web 端仅消息轮询（D-019） |
| REQ-019 | 并发加锁、旧页面失效、乐观锁 version+页面令牌、账实一致 | 非功能/高 | 全局 `store.mutexLock`；`TradeService.cpp:47-82`；无 version/令牌 | PARTIAL | 已测：100 并发×10 轮全部 1 成功/99 失败/余量 0/1 条预约；同一买家 10 并发仅 1 条；双窗口保存无冲突 | 库存/重复预约不变量完全通过；版本号、页面令牌、旧页面失效缺失（D-007） |
| REQ-025 | 七种商品状态及可见性/可操作性；状态流转记录操作人时间 | 功能/中 | `Enums.h:5`（5 个状态）；`ProductService.cpp` 状态机；`WebUI.cpp:3851-3868` 全量返回 | PARTIAL | 已测：草稿/待审核/已发布/下架可见性部分可用；驳回后为 Draft；Hidden 不可达；`/api/products` 泄露全部状态 | 状态集缺“审核驳回”，Hidden 无入口，无流转审计，可见性被读接口破坏（D-003/D-010/D-016） |
| REQ-026 | 驳回必填理由、退回草稿、理由可见、通知、每日 5 次 | 功能/中 | `ProductService.cpp:146-158`；`WebUI.cpp:3464-3488` | PARTIAL | 已测：空理由驳回成功；同日 6 次提交全部成功；卖家列表无驳回理由 | 驳回后回草稿可用；理由必填/通知/5 次上限/Rejected 状态缺失（D-016/D-009） |
| REQ-027 | 用户名+密码+手机号注册；手机号唯一；用户名/手机号登录；5 次锁定；统一错误 | 功能/中 | `AuthService.cpp:5-35`；`WebUI.cpp:3254-3302`；`Account.h` | PARTIAL | 已测：用户名注册/登录可用；统一错误提示通过；6 次错误后仍可登录；手机号不保存；`skipValidation` 可绕过 | 用户名/密码主路径可用；手机号、锁定、服务端强校验缺失（D-004/D-013/D-014） |

---

## 2. 状态统计

| 状态 | 数量 | 需求 ID |
|---|---:|---|
| FULL | 2 | REQ-001、REQ-013 |
| PARTIAL | 15 | REQ-003、004、006、007、008、010、011、012、014、015、016、019、025、026、027 |
| MISSING | 3 | REQ-005、REQ-009、REQ-018 |
| INCORRECT | 1 | REQ-017 |
| UNVERIFIED | 0 | — |
| **合计** | **21** | |

---

## 3. 逐条验收点对照

### REQ-001 商品预约（FULL）

| 验收点 | 代码/测试 | 结果 |
|---|---|---|
| 已发布且余量>0 才可预约 | `Commodity::can_reserve`（`Commodity.h:41-43`）、`TradeService.cpp:68-69` | 通过 |
| 扣减余量 | `TradeService.cpp:74` | 通过 |
| 同买家同商品不可重复 | `hasActiveReservation`（`TradeService.cpp:34-44`）、`71-72` | 通过（并发 10 次仅 1 条） |
| 余量 0 拒绝 | `can_reserve`、`68-69` | 通过 |
| 两人抢最后一件按时间先后 | 全局互斥锁串行化；100 并发×10 轮成功 1/失败 99 | 通过 |
| 旧页面按实际余量 | 服务端每次锁内重新读取 `remaining` | 通过 |
| 非本人商品 | `TradeService.cpp:66-67` | 通过 |

### REQ-003 注册与登录（PARTIAL）

- 通过：`AuthService::registerUser/login` 可用；登录后按角色返回权限；统一失败提示。
- 缺口：管理员账号没有“系统预置/受限后台创建”，而是匿名可调用的 `/api/dev/account`（D-001）；管理员与买卖身份互斥仅在角色白名单层面成立。

### REQ-004 角色与权限（PARTIAL）

- 通过：`Role` 位掩码（Buyer=1/Seller=2/Admin=4）；`addProduct` 要求 Seller、`review` 要求 Admin、`ship` 要求 Seller、`buy` 要求 Buyer；`role=6` 被拒。
- 缺口：读接口未鉴权导致角色可见性失效（D-003）；管理员可匿名创建（D-001）。

### REQ-005 管理员监管（MISSING）

- 未找到 `ComplaintTicket`、`AuditLog`、`ModerationService`；`MessageService` 明确只允许会话参与方读取（`MessageService.cpp:214-247`），管理员无法凭工单查看。
- 影响：REQ-005 全部验收点无法执行。

### REQ-006 买卖沟通（PARTIAL）

- 通过：`openConversation` 幂等（`MessageService.cpp:66-120`）；`send` 参与者校验（150-194）；`list` 按时间排序（214-247）；30 天清理（318-351，sweeper_smoke 验证）。
- 缺口：图片消息整体拒绝（172-176）；Text 未 trim；非法 kind 当 Text（D-017/D-022）。

### REQ-007 草稿与草稿箱（PARTIAL）

- 通过：`addProduct` 建草稿并记 `savedAt`；`saveDraft` 仅属主可改、仅 Draft/OffShelf；`sweepTimeouts` 删除超 30 天草稿（sweep_smoke 验证）。
- 缺口：无 10 篇上限、无到期前 3 天提醒、无“已在其他窗口打开”提示、无版本冲突（D-015/D-007）。

### REQ-008 提交审核与批准发布（PARTIAL）

- 通过：`submitForReview` 生成 `ReviewApplication` 并置 `PendingReview`；`review(approval=true)` 应用快照并置 `Published`，驳回回草稿。
- 缺口：批准发布后卖家/管理员通知缺失（D-009）。

### REQ-009 已发布商品修改（MISSING）

- `saveDraft` 与 `submitForReview` 都只接受 Draft/OffShelf（`ProductService.cpp:61-64`、`88-92`）。
- `ReviewType::Modify` 仅在 `review` 的驳回分支出现（150），但没有任何代码把 `type` 设为 Modify（101 恒为 Create）。
- 无“审核期间不可见 + 终止已有预约 + 通知”的实现。

### REQ-010 下架与违规（PARTIAL）

- 通过：卖家属主或管理员可下架 Published 商品；下架时终止 Pending/Confirmed 预约并归还库存（`ProductService.cpp:180-203`）。
- 缺口：`Hidden` 状态从未赋值；无管理员“违规隐藏”与恢复；已完成交易无裁决（D-010）。

### REQ-011 查询与排序（PARTIAL）

- 通过：关键词命中标题/描述、分类精确、价格闭区间、仅 Published（含售罄）、结果降序。
- 缺口：无状态过滤；无评价/浏览量；权重硬编码 0.8/0.2 而非配置；同分按 id 升序而非发布时间倒序；`Rating/ViewRecord/ScoreConfig` 仅注释（D-008）。

### REQ-012 取消与超时（PARTIAL）

- 通过：手动取消仅 Pending（`TradeService.cpp:102-107`）；24h 未确认自动取消（`281-302`，sweep_smoke）；余量恢复。
- 缺口：取消结果通知买卖双方缺失（D-009）。

### REQ-013 售罄（FULL）

- `SearchItem.soldOut = (remaining == 0)`；`can_reserve` 拒绝 0 余量；SearchService 不因售罄排除商品。已测通过。

### REQ-014 确认与交易完成（PARTIAL）

- 通过：`confirmReservation` 校验属主与 Pending，可改价；`buy` 校验 Confirmed、2h 超时取消、余额扣减、建订单与托管；超时清扫。
- 缺口：超时/取消通知缺失；`payDeadline` 未赋值、`PendingPayment` 未使用（D-023）。

### REQ-015 托管（PARTIAL）

- 通过：付款后 `EscrowRecord(Held)`；卖家余额不变；确认收货后 `Released` 并加卖家余额；7 天未发货 `Refunded` 并退买家；7 天未收货自动打款（e2e、sweep_smoke、return_smoke）。
- 缺口：退款/关闭通知缺失；自助充值可凭空增加余额（D-020）。

### REQ-016 退货（PARTIAL）

- 通过：申请（仅买家、已付款/已发货/已完成且无进行中申请）、管理员审核（驳回需理由）、7 天内寄回、卖家确认收货后退款、超时关闭不退款。
- 缺口：无管理员“确认快递送达”节点；`trackingNo` 可为空；通知缺失（D-018/D-009）。

### REQ-017 前后端分离与安全（INCORRECT）

| 判断标准 | 结果 | 证据 |
|---|---|---|
| 前端产物/本地存储无明文密码等 | 未发现密钥/连接串；但注册页有 `skipValidation` 测试开关 | `WebUI.cpp:1495-1498` |
| 接口响应手机号/姓名/地址脱敏 | 系统未采集手机号/姓名/地址，无法满足 REQ-027 且无脱敏实现 | `Account.h`；注册表单 |
| 全部接口 HTTPS；密码 bcrypt/Argon2 | 明文 HTTP；明文密码 | `WebUI.cpp:1222-1267`、`Account.h:9`、`AuthService.cpp:31` |
| 未授权敏感接口 401/403；审计 100% | 匿名可建管理员并审批；读接口 200；无审计 | D-001/D-003/D-012 |

### REQ-018 多端（MISSING）

- 仓库只有 Windows Web UI（`WebUI.cpp:22-27` 对非 Windows `#error`），无 APP；无统一同步协议；仅消息页 5 秒轮询（3024），其余页面手动刷新。

### REQ-019 并发与一致性（PARTIAL）

| 判断标准 | 结果 |
|---|---|
| 100 并发抢 1 件，成功 1/失败 99，余量 0，重复 10 轮 | 通过（已执行） |
| 同一买家并发 10 次仅 1 条预约 | 通过（已执行） |
| 预约记录数 + 剩余余量 = 初始余量 | 通过（20 并发与 100 并发测试） |
| 冲突请求明确错误码 | 通过（OutOfStock/DuplicateReservation） |
| 旧页面失效、乐观锁 version、页面令牌 | 未实现（D-007） |

### REQ-025 状态全集（PARTIAL）

- 已实现状态：Draft、PendingReview、Published、OffShelf、Hidden（枚举存在但不可达）；售罄用 Published+remaining=0 表达（`Commodity.h:45-52` 注释）。
- 缺“审核驳回”状态；驳回后直接回 Draft（D-016）；无状态流转操作人/时间；`/api/products` 向所有人返回所有状态（D-003）。

### REQ-026 审核不通过（PARTIAL）

- 通过：驳回后回 Draft；卖家可再次提交。
- 缺口：理由非必填、卖家不可见理由、无通知、无每日 5 次上限、无 Rejected 状态（D-016/D-009）。

### REQ-027 注册登录方式（PARTIAL）

- 通过：用户名字符数/密码字母数字在 UI 层校验（可绕过）；用户名唯一；登录失败统一提示“用户名或密码错误”（`AuthService.cpp:26-33`）。
- 缺口：无手机号字段/唯一性/11 位校验/手机号登录；无 5 次锁定；`skipValidation` 绕过服务端校验；管理员非预置（D-004/D-013/D-014/D-001）。

---

## 4. 需求 → 缺陷映射

| 需求 | 相关缺陷 |
|---|---|
| REQ-003 | D-001 |
| REQ-004 | D-001、D-003 |
| REQ-005 | D-011、D-012 |
| REQ-006 | D-017、D-022、D-025 |
| REQ-007 | D-007、D-015 |
| REQ-008 | D-009 |
| REQ-009 | D-006、D-007 |
| REQ-010 | D-010 |
| REQ-011 | D-008 |
| REQ-012 | D-009 |
| REQ-014 | D-009、D-023 |
| REQ-015 | D-009、D-020 |
| REQ-016 | D-009、D-018 |
| REQ-017 | D-001、D-002、D-003、D-012、D-021 |
| REQ-018 | D-019 |
| REQ-019 | D-007、D-024 |
| REQ-025 | D-003、D-010、D-016 |
| REQ-026 | D-009、D-016 |
| REQ-027 | D-004、D-013、D-014 |
