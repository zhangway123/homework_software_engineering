# 测试与验证报告

- 项目：二手交易系统（`software/`）
- 验证日期：2026-12-07
- 环境：Windows 11 + MSYS2/MinGW g++ 14.2.0，`make` 4.4.1，Git Bash，curl
- 服务端：`build/app.exe`，`127.0.0.1:8099`，线程池自动估算（日志显示逻辑核数、w/c=0.30、上限 32）
- 原则：不修改业务源码/配置/原始测试；新增验证脚本全部放在系统临时目录 `C:/Users/14691/AppData/Local/Temp/oi_review/`，不进入仓库。

---

## 1. 测试方法

| 方法 | 用途 |
|---|---|
| 全量编译 | 确认源码可构建、无 `-Wall -Wextra` 警告 |
| 现有冒烟测试（C++） | 验证退款/退货、四类超时清扫、后台清扫线程 |
| 现有端到端脚本（bash+curl） | 走真实 HTTP 验证注册→发布→预约→付款→发货→收货→退货全流程 |
| 针对性 HTTP 复现 | 验证鉴权、数据暴露、注册绕过、业务规则缺口 |
| 并发压力（curl+xargs） | 按 REQ-019 验收标准构造 100 并发 × 10 轮、同一买家并发重复提交 |
| 静态检索（grep） | 确认通知/审计/隐藏/版本冲突等能力是否存在于代码 |

---

## 2. 构建结果

命令：

```bash
cd software
make -B -j4
```

结果：9 个编译单元全部编译成功，链接 `build/app.exe` 成功，无 warning/error。

```text
g++ -std=c++17 -Wall -Wextra -Isrc -MMD -MP -c src/main.cpp -o build/obj/main.o
...（其余 8 个文件同样成功）
g++ build/obj/... -o build/app.exe -lws2_32
```

> 说明：`make -B` 只重建 `build/` 下的对象与可执行文件，未改动任何源码或测试源码。

---

## 3. 现有测试执行结果

现有测试位于 `software/build/`（源码注释说明为“临时冒烟测试，不随项目提交”）：

1. `return_smoke.cpp`：退货状态流转与退款，44 个 `CHECK`；
2. `sweep_smoke.cpp`：四个 Service 的超时清理，39 个 `CHECK`；
3. `sweeper_smoke.cpp`：后台 `TimeoutSweeper` 线程，11 个 `CHECK`；
4. `e2e.sh`：HTTP 全流程，20 个 `check`。

为不污染原目录，三个 C++ 冒烟测试重新编译到临时目录：

```bash
g++ -std=c++17 -Wall -Wextra -Isrc build/return_smoke.cpp src/service/*.cpp -o /tmp/oi_review/return_smoke.exe
g++ ... build/sweep_smoke.cpp ...   -o /tmp/oi_review/sweep_smoke.exe
g++ ... build/sweeper_smoke.cpp ... -o /tmp/oi_review/sweeper_smoke.exe
```

### 3.1 结果汇总

| 套件 | 断言/检查数 | 通过 | 失败 | 未执行 | 输出 |
|---|---:|---:|---:|---:|---|
| `return_smoke` | 44 | 44 | 0 | 0 | `all return-flow checks passed`，exit 0 |
| `sweep_smoke` | 39 | 39 | 0 | 0 | `all sweep checks passed`，exit 0 |
| `sweeper_smoke` | 11 | 11 | 0 | 0 | `[sweeper] closed 2 ...`；`all sweeper checks passed`，exit 0 |
| `e2e.sh` | 20 | 20 | 0 | 0 | 20 行 `ok`，exit 0 |
| **合计** | **114** | **114** | **0** | **0** | — |

### 3.2 e2e 覆盖的业务点（全部通过）

买家登录、管理员审核通过、付款生成托管、买家越权发货被拒、卖家发货、不存在订单收货返回 NotFound、买家确认收货、托管清零、订单 Completed、买家申请退货、非管理员审核被拒、驳回无理由被拒、管理员通过退货、买家填单号、卖家确认收到、退款后托管归零、订单 Returned、退货 Refunded、买家余额 900、卖家余额 100。

### 3.3 冒烟测试覆盖的规则（全部通过）

- 草稿 30 天保留：29 天保留、31 天清理、已发布不清理；
- 预约 24 小时未确认自动取消并归还库存；
- 确认后 2 小时未付款自动取消并归还库存；
- 付款后 7 天未发货：订单关闭、托管全额退买家、卖家 0 收入；
- 发货后 7 天未确认收货：自动打款卖家、订单 Completed；
- 退货审核通过后 7 天未寄回：退货关闭、交易维持；
- 退货正常路径、已打款后退货从卖家余额扣回、重复申请拒绝、越权拒绝；
- 后台线程启动即清扫、`stop()` 1 秒内退出、重复 `stop()` 安全、重复清扫不重复扣减。

---

## 4. 补充针对性验证

### 4.1 脚本与结果

| 脚本 | 覆盖内容 | 关键结果 |
|---|---|---|
| `verify_auth.sh` | 未登录访问读接口、匿名建管理员、注册绕过、空理由驳回、已发布修改、搜索 status 参数 | 全部按“缺陷预期”复现 |
| `verify_concurrency.sh` | 20 个不同买家抢 1 件；同一买家 10 并发 | A：success=1、oos=19、dup=0、remaining=0、rows=1；B：success=1、dup=9、rows=1、remaining=4 |
| `verify_stress.sh` | REQ-019：100 并发 × 10 轮 | 10 轮均为 success=1、oos=99、rows=1、remaining=0；`STRESS_RESULT fail=0` |
| `verify_business.sh` | 草稿上限、版本冲突、每日提交上限、驳回状态、图片消息、未初始化字段、手机号、下架/隐藏 | 12/12 草稿；双保存均成功；6/6 提交；驳回后 status=0；图片被拒；空白文本成功；`remaining=284439362`；手机号未保存；下架后 status=3 |
| 登录锁定检查（内联） | REQ-027 连续 5 次错误锁定 | 6 次错误后正确密码仍登录成功；`role=6` 被拒 |

### 4.2 复现细节与原始输出

#### （1）未登录访问读接口（D-003）

```text
GET /api/users         -> HTTP 200, []
GET /api/products      -> HTTP 200, [{"id":4,...,"status":2}]
GET /api/reviews       -> HTTP 200, [{"id":5,...,"rejectReason":""}]
GET /api/reservations  -> HTTP 200, [{"id":6,"sellerId":2,"purchaserId":1,...,"status":2}]
GET /api/orders        -> HTTP 200, [{"id":7,"buyerId":1,"sellerId":2,"totalPrice":100,...}]
GET /api/returns       -> HTTP 200, [{"id":12,"reason":"...","trackingNo":"SF1","status":5}]
GET /api/escrow        -> HTTP 200, {"ok":true,"balance":0}
```

结论：无需 Cookie，全部返回 200 与真实业务数据，未返回 401/403。

#### （2）匿名创建管理员并执行管理操作（D-001）

```text
POST /api/dev/account {"username":"anonadmin","password":"passw0rd","role":4}
-> {"ok":true,"id":13,"username":"anonadmin","role":4}
POST /api/login {"username":"anonadmin","password":"passw0rd"}
-> {"ok":true,"id":13,...,"msg":"登录成功"}
POST /api/review {"reviewApplicationId":16,"approval":true,"reason":""}
-> {"ok":true}
```

结论：全程无任何登录态即可创建 Admin；随后该 Admin 成功审批商品。

#### （3）注册校验绕过（D-004）

```text
POST /api/register {"username":"z","password":"q","skipValidation":true}
-> {"ok":true,"id":17,"username":"z","msg":"注册成功"}
POST /api/register {"username":"zz","password":"qq"}
-> {"ok":false,"code":1,"msg":"用户名需为 4–20 位"}
```

#### （4）未初始化字段（D-005）

```text
创建商品后不保存草稿，直接提交并由管理员通过：
{"id":76,...,"price":0.000000,"remaining":284439362,"status":2}
```

结论：`Commodity::create` 未初始化 `price/remaining/title`，服务端又未校验，导致 UB 值被发布。

#### （5）草稿/版本/提交次数（D-007/D-015/D-016）

```text
连续创建草稿成功数 = 12 / 12
同一草稿窗口1保存 -> {"ok":true}
同一草稿窗口2保存 -> {"ok":true}
同一商品当日提交 6 次成功 6 次
空理由驳回 -> {"ok":true}
```

#### （6）搜索状态过滤（D-008）

```text
/api/search?category=c                  -> 商品集合 S
/api/search?category=c&status=OffShelf  -> 商品集合 S
/api/search?category=c&status=Published -> 商品集合 S
```

三者在商品集合与 `totalScore` 上完全一致；`totalScore = 0.8*matchScore + 0.2*salesScore`。

#### （7）图片消息与空白文本（D-017/D-022）

```text
kind=image, content=a.png -> {"ok":false,"code":1,"msg":"image message not supported yet"}
kind=text, content="   "  -> {"ok":true,"messageId":75}
```

#### （8）手机号与锁定（D-013/D-014）

```text
注册携带 phone=13800138000 -> {"ok":true,...}（未保存）
用手机号登录 -> {"ok":false,"code":2,"msg":"invalid username or password"}
连续 6 次错误密码后，正确密码 -> {"ok":true,...}
role=6（Admin|Seller）-> {"ok":false,"code":1,"msg":"非法角色"}
```

#### （9）下架与隐藏（D-010）

```text
管理员 /api/products/remove -> {"ok":true}
商品状态 -> status=3（OffShelf）
```

结论：没有把状态置为 4（Hidden）的接口，也没有恢复接口。

#### （10）并发压力（REQ-019 正向结论）

```text
round 1: success=1 oos=99 rows=1 remaining=0
...
round 10: success=1 oos=99 rows=1 remaining=0
STRESS_RESULT fail=0
```

同一买家并发 10 次：`success=1 duplicate=9 rows=1 remaining=4`（初始余量 5）。

---

## 5. 缺陷复现状态

| 缺陷 | 复现方式 | 状态 |
|---|---|---|
| D-001 匿名建管理员 | HTTP 无 Cookie 建号并审批 | 已复现 |
| D-002 明文密码 | 源码证据（`Account.h:9`、`AuthService.cpp:31`） | 已确认（未做内存转储） |
| D-003 读接口未鉴权 | 7 个 GET 无 Cookie | 已复现 |
| D-004 注册绕过 | `skipValidation:true` | 已复现 |
| D-005 未初始化字段 | 不保存草稿直接发布 | 已复现（`remaining=284439362`） |
| D-006 已发布修改缺失 | 对 Published 调 saveDraft 被拒 | 已复现 |
| D-007 无版本冲突 | 双窗口保存均成功 | 已复现 |
| D-008 排序缺项 | `status` 参数无效、权重硬编码 | 已复现 |
| D-009 通知缺失 | 源码/全仓检索无 Notification | 已确认（功能不存在，无法运行） |
| D-010 隐藏状态不可达 | 下架后 status=3；无 Hidden 赋值 | 已复现/已确认 |
| D-011 监管查看缺失 | 源码/注释/无工单表 | 已确认 |
| D-012 审计缺失 | 全仓无 AuditLog | 已确认 |
| D-013 手机号缺失 | 注册携带 phone 被忽略、手机号登录失败 | 已复现 |
| D-014 无锁定 | 6 次错误后仍登录成功 | 已复现 |
| D-015 草稿上限/提醒 | 12/12 创建成功 | 已复现 |
| D-016 驳回规则 | 空理由成功、6 次提交成功、无 Rejected | 已复现 |
| D-017 图片消息 | 发送 image | 已复现 |
| D-018 退货缺口 | 源码：无管理员送达确认、单号不校验 | 已确认（未构造空单号 HTTP 用例） |
| D-019 多端缺失 | 源码：仅 Windows Web | 已确认（无 APP 可测） |
| D-020 自助充值 | `AuthService.cpp:61-73`；e2e 使用充值 1000 | 已确认 |
| D-021 明文 HTTP | 服务为 `http://127.0.0.1`，无 TLS | 已确认 |
| D-022 消息校验 | 空白文本成功 | 已复现 |
| D-023 错误码/字段 | 源码：余额不足返回 InvalidState；payDeadline 未赋值 | 已确认 |
| D-024 性能风险 | 源码 O(P×O)+全局锁 | 未做基准，LIKELY |
| D-025 空会话 | 源码：只删消息不删会话 | 已确认 |

---

## 6. 未能执行或无法执行的测试

| 项目 | 原因 | 替代/说明 |
|---|---|---|
| REQ-018 移动端 APP 与双端一致性 | 仓库没有 APP 客户端 | 只能确认 Web 端行为与同步缺口 |
| HTTPS 抓包/证书检查 | 服务端只实现明文 HTTP | 直接以 HTTP 明文访问，D-021 成立 |
| 数据库明文密码扫描 | 无数据库、无持久化，账户只在内存 | 以源码证据确认明文存储 |
| JMeter/Locust 正式压测 | 环境未安装 | 用 `curl + xargs -P` 完成 100 并发 × 10 轮等价验证 |
| Valgrind/ASan 未初始化检测 | Windows/MinGW 下不可用 | HTTP 已观察到 `remaining=284439362` |
| 管理员凭工单查看私信 | 工单/审计功能不存在 | 无法构造正向/越权用例 |
| 双窗口页面令牌 1 秒提示 | 页面令牌机制不存在 | 只能验证双保存均成功 |
| 每日 5 次提交跨天恢复 | 无“日”维度记录 | 已确认同日 6 次成功，跨天无意义 |
| 30 天消息留存真实等待 | 需要 30 天 | 用 `FakeClock` 冒烟测试验证 |

---

## 7. 建议增加的回归测试

### 7.1 安全与鉴权

1. 无 Cookie/买家/卖家分别调用 `/api/dev/account`、`/api/products`（草稿/待审核）、`/api/reviews`、`/api/orders`、`/api/reservations`、`/api/returns`、`/api/escrow`，断言 401/403 且无数据。
2. 匿名创建 Admin 必须失败；`role=6` 必须失败；管理员创建买家/卖家成功后角色正确。
3. 注册：重复用户名、重复手机号、非 11 位手机号、弱密码、`skipValidation:true` 均失败；数据库中密码字段不是明文。
4. 连续 5 次错误密码锁定 15 分钟；第 6 次正确密码仍被拒；15 分钟后恢复。
5. 所有敏感操作后审计表新增记录（操作人、动作、目标、时间、结果）。

### 7.2 商品与审核

6. 不保存草稿直接提交审核 → 拒绝；`price<=0`、`remaining<0`、空标题 → 拒绝。
7. 第 11 篇草稿被拒；第 31 天草稿被清理；到期前 3 天产生提醒。
8. 双窗口保存草稿：旧版本返回 `VersionConflict`；刷新后数据与新窗口一致。
9. 驳回空理由失败；驳回后卖家可见理由；同日第 6 次提交失败；次日恢复。
10. 已发布商品修改：审核期买家不可见；已有预约被取消并归还库存；通过后更新、驳回后回滚旧版本。

### 7.3 交易与退货

11. 100 并发 × 10 轮预约（已完成，纳入 CI）；同一买家 10 并发（已完成）。
12. 付款后 7 天未发货退款、发货后 7 天自动打款、24h/2h 超时（已有，纳入 CI）。
13. 退货：空单号被拒；管理员确认送达后才能卖家确认收货；超 7 天关闭不退款；通知双方。
14. 下架已付款订单后的管理员裁决（继续/终止）与退货联动。

### 7.4 搜索与展示

15. 关键词/分类/价格/状态过滤组合；售罄商品可搜索不可预约。
16. 四项分数人工核算；修改销量/评价/浏览量后排序变化；权重配置生效；同分按发布时间倒序。
17. 买家接口不返回草稿/待审核/下架/隐藏商品；其他卖家不可见。

### 7.5 消息与多端

18. 会话幂等、非参与方 403、30 天清理、图片地址白名单、空白文本拒绝。
19. Web 端订单/商品/管理页 5 秒内同步；断网恢复 30 秒内同步（如纳入交付范围）。

### 7.6 工程化

20. 将 `build/*_smoke.cpp` 与 `e2e.sh` 迁入 `tests/`，加入 Makefile 目标与 CI；每次提交运行全部 114+ 断言与安全回归。

---

## 8. 测试覆盖范围声明

- **已覆盖**：`src/` 全部 34 个文件（含 `WebUI.cpp` 3977 行中的 C++ 逻辑与内嵌页面脚本）、`Makefile`、`build/e2e.sh`、3 个冒烟测试源码。
- **未覆盖**：`software/report4/`、`software/software_repport/`、`software/uml/`、`report.tex/pdf`、`实验*` 归档；这些不是本次需求基准的实现代码。
- **未做**：真实移动端、HTTPS、数据库、真实支付、长时间运行（内存增长/会话表增长）、大规模性能基准。
- **结论**：上述未覆盖项不影响已确认缺陷的有效性；但 REQ-018、REQ-005 等“功能不存在”类结论属于代码级确认，而非运行时测试。
