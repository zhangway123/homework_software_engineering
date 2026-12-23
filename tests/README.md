# 单元测试：退货子功能（ReturnService）

本目录把项目里原来的临时冒烟测试整理、归纳后，用 GoogleTest 重新实现为
可重复执行的单元测试套件。

- 被测子功能：`src/service/ReturnService.cpp` —— 退货申请 → 管理员审核 →
  买家寄回 → 管理员确认送达 → 卖家确认收货/退款，以及 7 天超时清扫和
  按账号可见性查询。
- 测试框架：GoogleTest 1.14.0（静态链接，位于 `oi/.tools/googletest-1.14.0-src`）。
- 结果：**49 个用例全部通过**；语句覆盖率 **99.57%**（233 行中 232 行），
  分支执行率 **99.55%**（446 个分支中 444 个），超过作业要求的 80%。

---

## 1. 历史单元测试盘点

原先的测试散落在 `software/build/` 下，均为手写 `CHECK` 宏的临时程序，
不计入 `make` 目标，也不随项目提交：

| 文件 | 规模 | 覆盖内容 | 与本套件的关系 |
|---|---:|---|---|
| `build/return_smoke.cpp` | 131 行 / 44 个 CHECK | 退货全流程、越权、重复申请、7 天超时、托管退款、已打款后从卖家余额扣回 | **主要重写来源**，全部行为均保留并扩展边界 |
| `build/sweep_smoke.cpp` | 114 行 / 39 个 CHECK | 商品草稿、预约/付款超时、发货超时、退货 7 天超时（其中退货部分 4 个 CHECK） | 退货部分并入 `Sweep*` 用例 |
| `build/sweeper_smoke.cpp` | 92 行 / 11 个 CHECK | 后台 `TimeoutSweeper` 线程启停 | 属于线程调度，不在本子功能范围内 |
| `build/e2e.sh` | 20 个 HTTP check | 注册→发布→预约→付款→发货→收货→退货的端到端流程 | 集成测试，保留原状；本套件在服务层做等价单元验证 |

上述历史测试的汇总结果见 `review/test_and_validation.md`（114 个断言全部通过）。
原文件未删除、未修改，便于对照。

## 2. 为什么选 ReturnService

- 分支多、状态机明确，适合做判定/条件/路径覆盖；
- 依赖少：只需要 `Store`、`FakeClock` 和模型对象，不需要启动 HTTP 服务；
- 原冒烟测试已覆盖主流程，重写时可以逐条对照，保证行为不回退。

## 3. 用例设计

测试夹具 `ReturnServiceTest` 每个用例使用独立的 `Store`、`FakeClock`
（时间从 epoch 开始，可精确推进），预置买家/卖家/管理员/其他买家/其他卖家
五类账号。测试直接构造订单与托管记录，从而单独验证每个接口的前置条件。

| 接口 | 用例数 | 覆盖的等价类 / 边界 / 状态 |
|---|---:|---|
| `apply` | 9 | 订单状态 Paid/Shipped/Completed 可申请；PendingPayment/Closed/Returned 拒绝；无账号→Unauthorized；无 Buyer 能力→Forbidden；他人订单→Forbidden；未知订单→NotFound；五种进行中退货状态均拒绝重复申请；Rejected/Closed/Received/Refunded 后可重新申请 |
| `review` | 7 | 未知管理员/非管理员/未知申请/非 Pending；驳回空理由→InvalidArg；驳回与通过两条路径的状态、版本号、理由、双方通知、审计 |
| `confirmDelivered` | 9 | 未知买家/非买家角色/他人申请/未知申请/未审核/空单号；审核后 6 天 23:59:59 可寄回、**恰好 7 天**仍可寄回（`>` 边界）、7 天 + 1 秒→Expired 且流程 Closed、不退款 |
| `confirmArrival` | 6 | 未知管理员/非管理员/未知申请/非 Delivered；已送达但单号缺失的防御分支；正常确认送达 |
| `confirmReceived` | 12 | 未知卖家/非卖家角色/他人申请/未知申请/非 Arrived；订单、买家、托管记录缺失；托管 Held→直接退款；Released→从卖家余额扣回；卖家余额不足→拒绝且不产生部分修改；已退款→拒绝 |
| `sweepTimeouts` | 3 | 只关闭“Approved 且超过 7 天”的记录；恰好 7 天不关闭；多条记录计数；重复清扫幂等；空库返回 0 |
| `listReturnsFor` / `listReturns` | 3 | 未知账号返回空；管理员看全部；买家/卖家只看与自己相关的记录；按 id 升序；空库 |
| **合计** | **49** | — |

覆盖准则：

- **语句覆盖**：所有 `ReturnService.cpp` 可执行语句，除 1 行逻辑上不可达的
  防御代码外全部执行；
- **判定 / 分支覆盖**：每个 `if` 的真、假分支均被用例走到；
- **条件覆盖**：对 `order.status != Paid && != Shipped && != Completed`、
  `hasAbility()` 角色位掩码、`now - approveAt > 7d`、`escrow->status` 三分支、
  `seller.balance < amount` 等复合条件分别构造真假组合；
- **路径覆盖**：Held 托管退款路径、Released 托管扣回路径、超时关闭路径、
  审核通过/驳回路径均独立验证；
- **边界值**：7 天期限的 `7d`（通过）与 `7d+1s`（过期）；
- **副作用断言**：审计日志的 actor/action/detail、通知的接收者与类型、
  返回状态中的版本号与时间戳。

## 4. 构建与运行

前置依赖：MinGW/MSYS2 g++ 14+；GoogleTest 静态库已构建在
`oi/.tools/googletest-1.14.0-src/lib`。若缺失，可重新构建：

```bash
cd ../../.tools/googletest-1.14.0-src
mkdir -p lib
g++ -std=c++17 -O2 -Igoogletest/include -Igoogletest -c googletest/src/gtest-all.cc -o lib/gtest-all.o
g++ -std=c++17 -O2 -Igoogletest/include -Igoogletest -c googletest/src/gtest_main.cc -o lib/gtest_main.o
ar rcs lib/libgtest.a lib/gtest-all.o
ar rcs lib/libgtest_main.a lib/gtest_main.o
```

运行测试（在 `software/tests` 下）：

```bash
make test        # 编译并运行 49 个用例
make coverage    # --coverage 重新编译，运行后用 gcov 输出覆盖率
make clean
```

也可以在项目根目录执行 `make test`（转发到本目录）。

## 5. 执行结果

```text
[==========] 49 tests from 1 test suite ran. (0 ms total)
[  PASSED  ] 49 tests.
```

覆盖率（`gcov -b -c`，仅统计 `ReturnService.cpp`）：

```text
File '../src/service/ReturnService.cpp'
Lines executed:99.57% of 233
Branches executed:99.55% of 446
Taken at least once:63.23% of 446
Calls executed:83.16% of 469
```

说明：

- 唯一未执行的语句是 `confirmReceived` 中 Released 路径内的
  `seller account not found` 防御分支。该分支在单线程调用契约下不可达：
  入口已校验 `sellerId` 的账号存在且是卖家，而内层查询的正是同一个
  `r.sellerId == sellerId`，因此账号不可能在两次查找之间消失。
- `Taken at least once` 的 63% 主要来自 C++ 异常清理（`throw`）弧——
  正常路径不会触发；实际业务判定的每个分支结果都已被执行。

### 测试有效性验证（变异测试）

为避免“测试只是复述实现”，对 `ReturnService.cpp` 的副本注入了 10 个典型缺陷，
重新编译并运行本套件，结果 **10/10 全部被杀死**：

| 变异 | 注入的缺陷 | 捕获用例 |
|---|---|---|
| M1 | 7 天超时判断 `>` 改为 `>=` | `ConfirmDeliveredAtExactDeadlineStillSucceeds`、`SweepClosesOnlyExpiredApprovedReturns` |
| M2 | 管理员鉴权恒真 | `ReviewRejectsNonAdmin`、`ConfirmArrivalRejectsNonAdmin` |
| M3 | 卖家扣款改为扣 0 | `ConfirmReceivedClawsBackFromSellerForReleasedEscrow` |
| M4 | 订单买家归属检查失效 | `ApplyRejectsOrderOfAnotherBuyer` |
| M5 | 审核通过/驳回结果反转 | 驳回与通过两个用例 |
| M6 | Escrow Held 分支恒真 | Released 扣回、余额不足、已退款三个用例 |
| M7 | 重复申请检查失效 | `ApplyRejectsDuplicateActiveRequest` |
| M8 | 空快递单号检查失效 | `ConfirmDeliveredRequiresTrackingNumber` |
| M9 | 寄回人归属检查失效 | `ConfirmDeliveredRejectsOtherBuyersRequest` |
| M10 | 买家退款改为退 0 | Held 退款与 Released 扣回两个用例 |

说明：变异测试在临时目录中对源码副本进行，不修改仓库内业务源码。

## 6. 与旧测试的对应关系（摘要）

| 旧冒烟测试断言 | 新用例 |
|---|---|
| 非本人订单不能申请退货 | `ApplyRejectsOrderOfAnotherBuyer` |
| 同一订单不能重复申请 | `ApplyRejectsDuplicateActiveRequest` |
| 未审核不能寄回 / 不能确认收货 | `ConfirmDeliveredRequiresApprovedState` / `ConfirmReceivedRequiresArrivedState` |
| 仅管理员可审核 | `ReviewRejectsNonAdmin` |
| 驳回须给理由 | `ReviewRejectRequiresReason` |
| 超 7 天未寄回关闭且不退款 | `ConfirmDeliveredClosesReturnWhenSevenDaysExpired`、`SweepClosesOnlyExpiredApprovedReturns` |
| 正常退货退回买家余额 | `ConfirmReceivedRefundsHeldEscrowAndClosesOrder` |
| 已打款后退货从卖家余额扣回 | `ConfirmReceivedClawsBackFromSellerForReleasedEscrow` |
| 管理员确认送达后才能卖家确认收货 | `ConfirmArrivalRequiresDeliveredState` |
| 别的卖家不能替卖家确认 | `ConfirmReceivedRejectsOtherSellersRequest` |
| —（新增）| 未知账号/未知订单/未知申请、缺失订单/买家/托管、余额不足、重复申请状态矩阵、7 天边界、审计与通知断言、列表可见性与排序 |

## 7. 持续集成（GitHub Actions）

工作流文件：[.github/workflows/ci.yml](../.github/workflows/ci.yml)。

- **触发条件**：任意分支 `push`、`pull_request`，以及手动 `workflow_dispatch`；
- **运行环境**：`ubuntu-latest`，使用系统 `g++` 与 `make`；
- **依赖准备**：从官方源码下载并编译 GoogleTest 1.14.0，构建结果用
  `actions/cache` 缓存（缓存键包含版本与运行平台）；
- **测试执行**：`make -C tests test`，运行全部 GTest 用例；
- **覆盖率门禁**：随后执行 `make coverage`，解析 gcov 结果，要求
  `ReturnService.cpp` 行覆盖率 **≥ 80%**，否则 CI 失败；
- **产物**：覆盖率日志与 `.gcov` 报告通过 `actions/upload-artifact` 上传。

注意：GitHub Actions 只识别 `.github/workflows/`（目录名必须为复数）。
原文件位于 `.github/workflow/ci.yml`，不会被执行，已随本次配置迁移为
`.github/workflows/ci.yml`。

本地等价验证命令：

```bash
cd tests
make test GTEST_DIR=/path/to/googletest-1.14.0
make coverage GTEST_DIR=/path/to/googletest-1.14.0
```

## 8. 集成测试（9 个模块）

集成方式为**自底向上**：各服务已完成单元测试，这里用真实的 `Store` 和
`FakeClock` 将它们按依赖顺序组合，不使用 mock/stub，验证跨模块的数据契约
和状态流转。源码见 [integration_test.cpp](integration_test.cpp)。

覆盖模块：`AuthService`、`ProductService`、`TradeService`、`ReturnService`、
`SearchService`、`MessageService`、`RatingService`、`ModerationService`、
`NotificationService`（共 9 个，满足“至少 5 个模块”）。

| 场景 | 模块组合 | 验证点 |
|---|---|---|
| 审核门禁与搜索可见性 | Auth + Product + Search | 草稿、待审核不可搜索；审核通过后可搜索；分类过滤 |
| 交易完成驱动评价与排序 | Auth + Product + Trade + Rating + Search | 预约→付款→发货→收货；评价、浏览、销量进入 `totalScore` |
| 售后退款与通知 | Auth + Product + Trade + Return + Notification | 收货后退货；卖家余额扣回、买家退款；通知与审计权限 |
| 消息与举报工单 | Auth + Product + Message + Moderation + Notification | 会话幂等；工单复用会话；管理员只读查看并留痕 |

```bash
cd tests
make integration
```

结果：**4 个场景全部通过**，CI 中在单元测试之后执行
`make integration`。

## 9. 崩溃用例复现与修复验证（附加）

用 `-fsanitize=float-cast-overflow -fsanitize-undefined-trap-on-error`
构建项目，可把“越界 double → 整型”的未定义行为变成 Illegal instruction。

修复前（`--expect crash`）四个用例均崩溃，退出码 3221225501；
修复后（默认 `--expect alive`）应返回 `code=1` 且服务存活：

```bash
make sanitize-build     # 生成 build/san/app_float_trap.exe（Windows）
python crash_repro.py --exe build/san/app_float_trap.exe --case conv
# result: server alive
# response: {"ok":false,"code":1,"msg":"invalid conversationId"}
```

可选用例：`conv`、`ticket`、`role`、`score`。
修复内容：`WebUI.cpp` 新增 `checkedInt()`/`checkedLongLong()`，查询参数、
`role`、`score` 在转换前检查有限性、整数性与范围。

## 10. 局限

- 本套件是服务层单元测试，不覆盖 `WebUI.cpp` 的 HTTP 路由与 JSON 解析；
  这部分仍由 `build/e2e.sh` 负责。
- `ReturnService` 的并发安全仅依赖 `store.mutexLock`；本套件不构造多线程
  竞争（并发行为已有 `verify_concurrency.sh` / `verify_stress.sh` 覆盖）。
- 后台 `TimeoutSweeper` 线程的启停仍由 `build/sweeper_smoke.cpp` 覆盖。
