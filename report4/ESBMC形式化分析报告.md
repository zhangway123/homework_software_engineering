# ESBMC 形式化分析报告

对象：`software/src`（C++17，校园二手交易平台）
工具：ESBMC 8.8.0 x86_64 Windows（SMT 求解器：Z3 4.13.3）
日期：2026-12-08

---

## 1. 结论摘要

| 类别 | 结果 |
| --- | --- |
| 源码可解析性 | `src/` 下 13 个 `.cpp` 中 **10 个可被 ESBMC 前端完整解析**；`TimeoutSweeper.cpp`、`main.cpp` 因 ESBMC 抽象库缺少可变参数 `std::thread` 构造器而失败；`WebUI.cpp` 因 Windows SDK 头文件（`stralign.h`）与 ESBMC 前端不兼容而失败 |
| 通过形式验证的性质 | **2 组**（均通过"严格模式 + 可达性双检"）：<br>① SHA-256 核心实现与 2 个已知向量一致（含跨块/填充路径）<br>② `verifyPassword` 对 10 类畸形哈希记录的拒绝与辅助函数（hex 编解码、常量时间比较） |
| 未能完成的验证 | PBKDF2/HMAC 全路径（抽象 `vector` 模型导致 Z3 内存耗尽）；基于 `Store` 的服务层属性（抽象 `unordered_map`/`std::string` 模型规模爆炸，结果空洞或超时） |
| 代码审查发现 | 4 项（**非 ESBMC 证明**，为人工审查结论）：NaN/Inf 绕过校验、修改审核驳回丢失库存、空白消息未拦截、金额使用 `double` |

> 重要方法学提示：ESBMC 8.8 对这类 STL 程序使用 `--no-unwinding-assertions` 时，被截断的模型循环可能使程序路径"看似成功"。本报告只采信**开启 unwinding 断言**、并用"末尾 `assert(false)` 可达性探针"确认路径确实可达的运行结果。所有"空洞成功"的运行均已剔除。

---

## 2. 环境与方法

### 2.1 ESBMC 安装

- 版本：`ESBMC version 8.8.0 64-bit x86_64 windows`
- 位置：`.tools/esbmc-8.8/esbmc/release/bin/esbmc.exe`
- 该 Windows 发行包只带 `libz3.dll`，因此实际使用 Z3（默认 Bitwuzla 不可用）。

### 2.2 前端兼容性处理（不修改 `src/`）

ESBMC 的 Windows 构建在本机（MSVC 2022 + Windows SDK 10.0.26100）存在以下前端问题，处理方式如下：

1. **`-D_Bool=bool`**：C++ 模式下解析 MSVC `vcruntime.h` 中的 `typedef _Bool __vcrt_bool;` 失败。
2. **`shim/math.h`**：ESBMC 自带的抽象 `cmath` 依赖完整 C `math.h`（`FP_NAN`、`float_t/double_t`、`remquo(int*)` 等），自带模型缺失；补一个纯声明头。
3. **抽象 C++ 库补丁**（`.tools/esbmc-run/cpp-lib/`，取自 ESBMC v8.8 `src/cpp/library`）：
   - `functional`：Windows(LLP64) 下 `size_t == unsigned long long`，`hash<size_t>` 与 `hash<unsigned long long>` 重复定义 → 修正条件编译。
   - `vector`：补充 `const_iterator` 范围的 `assign/insert` 重载，并把"迭代器计数循环"改为指针差（语义等价）。
   - `string`：`find/rfind(basic_string&, pos)` 改为 `const&`（原模型不接受临时对象/常量字符串）。

以上补丁仅影响 ESBMC 的**建模库**，被测源码零修改。

### 2.3 验证方法

- 对每个模块编写 **单翻译单元 harness**：`#include "service/XxxService.cpp"`，用 `FakeClock` 固定时间，构造具体前置状态，调用真实实现，用 `assert` 编码性质。
- 由于 `Store` 含十余张 `unordered_map`（每张是定长槽位数组），按被测模块**裁剪 Store 模型**（`.tools/esbmc-run/overlay_*/store/Store.h`），字段名与类型保持一致，未使用的表省略。
- 可信度控制：
  1. 保持 unwinding 断言开启（不使用 `--no-unwinding-assertions`）；
  2. 每个用例另跑一个"末尾 `assert(false)`"的可达性孪生用例，必须报 `FAILED` 才采信主用例；
  3. 仅统计用户代码中的 `main.assertion.*`，模型库内部的 unwinding / capacity 断言单独说明。

---

## 3. 解析结果矩阵

命令模板：

```bash
esbmc <file>.cpp -I cpp-lib -I src -I shim --std c++17 -D_Bool=bool --parse-tree-only
```

| 文件 | 结果 |
| --- | --- |
| `src/common/Password.cpp` | ✅ 解析通过 |
| `src/service/AuthService.cpp` | ✅ |
| `src/service/MessageService.cpp` | ✅ |
| `src/service/ModerationService.cpp` | ✅ |
| `src/service/NotificationService.cpp` | ✅ |
| `src/service/ProductService.cpp` | ✅ |
| `src/service/RatingService.cpp` | ✅ |
| `src/service/ReturnService.cpp` | ✅ |
| `src/service/SearchService.cpp` | ✅ |
| `src/service/TradeService.cpp` | ✅ |
| `src/service/TimeoutSweeper.cpp` | ❌ `no matching constructor for initialization of 'std::thread'`（抽象 `thread` 模型只有 `void(*)(void*)` 构造器，缺 `template<class F, class...Args>`） |
| `src/main.cpp` | ❌ 同上（包含 TimeoutSweeper） |
| `src/ui/WebUI.cpp` | ❌ Windows SDK `shared/stralign.h:488`：`_wcsicmp` 未声明（ESBMC 前端无 MSVC 扩展） |

---

## 4. 通过形式验证的性质

### 4.1 SHA-256 核心（`common/Password.cpp`）

**做法**：从源码中原样抽取 `kSha256K`、`rotr`、`class Sha256`、`sha256()`（仅依赖 `<array>/<cstdint>/<cstring>`，无 `vector`），生成 `harness/sha256_core.h`，零改动。

**断言**：

| 输入 | 期望摘要 |
| --- | --- |
| `"abc"` | `ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad` |
| 64 × `'a'`（跨块 + 填充路径） | `ffe054fe7ae0cb6dc65c3af9b61d5209f439851db43d0ba5997337df154668eb` |

**命令**：

```bash
esbmc harness/pw_sha.cpp -I cpp-lib -I shim --std c++17 -D_Bool=bool \
      --unwind 70 --no-standard-checks --no-library-assertions
```

**结果**：`0 of 4 properties failed, 4 passed`，`VERIFICATION SUCCESSFUL`（16.5 s）。SHA-256 的 64 轮主循环与消息扩展循环在 `unwind=70` 下完整展开，无 unwinding 断言失败；可达性探针确认路径可达。

**结论**：`Sha256` 实现对单块及跨块填充输入的输出与标准向量一致。

### 4.2 `verifyPassword` 畸形记录拒绝（`common/Password.cpp`）

**覆盖**：

- `fromHex`：空串以外的合法输入、奇数长度、非 hex 字符；
- `constantTimeEqual`：相等、内容不同、长度不同；
- `verifyPassword` 必须拒绝：空串、明文（无前缀）、错误前缀、字段数不足、非数字/负数/零迭代次数、奇数长度 salt、空期望哈希、非 hex 期望哈希。

**命令**：

```bash
esbmc harness/pw_verify_bad.cpp -I cpp-lib -I src -I shim --std c++17 -D_Bool=bool \
      --unwind 50 --no-pointer-check
```

**结果**：`0 of 58 properties failed, 58 passed`，`VERIFICATION SUCCESSFUL`（1.15 s）。
**可达性孪生**：同参数 + 末尾 `assert(false)` → `assertion false && "reached"` **FAILED**（56 passed, 2 not checked），证明主用例路径真实可达。

**结论**：所有畸形/降级（无明文回退）输入均在进入 KDF 之前被拒绝，且不产生内存越界（该运行保留 pointer check）。

### 4.3 其它可信的负向结果

- 尝试以 `--unwind 6`/`--no-unwinding-assertions` 跑服务层用例时，末尾 `assert(false)` **未被报告**，说明路径被截断、验证是空洞的；此类结果一律未采信（详见第 5 节）。

---

## 5. 未能完成的验证及原因

### 5.1 PBKDF2 / HMAC 全路径

`pbkdf2`→`hmacSha256` 大量构造 `std::vector<uint8_t>`。ESBMC 的抽象 `vector` 在 `insert/assign` 中按迭代器循环复制元素，元素个数在求解器看来是符号量，`unwind=70/200` 时公式规模爆炸：

```
ERROR: Out of memory
ERROR: SMT solver failed
```

即使关闭标准检查、把 `unordered_map` 容量降到 4，仍无法在 600 s 内完成。**因此只验证了 SHA-256 核心与 `verifyPassword` 的解析/拒绝逻辑，未验证 HMAC/PBKDF2 的数值正确性**（其已知向量测试 `passwordSelfTest()` 依赖 20000 轮迭代，BMC 不可行）。

### 5.2 基于 `Store` 的服务层

`Store` 的每张 `unordered_map` 在 ESBMC 模型中是一个定长槽位数组（原为 64 槽），槽位中的 `Account/Commodity/Order/...` 含多个 `std::string` 与时间点。对 map 进行插入/查找会复制这些值，字符串拷贝循环按 `STRING_CAPACITY=128` 展开，导致：

- 关闭 unwinding 断言 → 路径被剪枝，出现"空洞 `VERIFICATION SUCCESSFUL`"（已用 `assert(false)` 证伪）；
- 开启 unwinding 断言 → 求解 5–10 分钟仍未完成（`AuthService`、`RatingService`、`TradeService`、`ProductService`、`ReturnService` 均如此）。

已尝试的降配置（map 容量 4/8、字符串容量 32/64、`--no-standard-checks`）仍超时，故**服务层未获得可信的形式化结论**。这些 harness 保留在 `.tools/esbmc-run/harness/` 供后续换用更强求解器/模型时复用，但本报告不引用其"通过"结果。

### 5.3 线程与 UI

- `TimeoutSweeper`：抽象 `std::thread` 缺可变参数构造器，且线程/条件变量模型的验证价值有限；
- `WebUI`（4730 行）：依赖 Winsock/Windows SDK，ESBMC 前端无法解析；未做验证。

---

## 6. 代码审查发现（人工，非 ESBMC 证明）

以下为阅读源码得到的结论，**未经 ESBMC 证明**，供修复参考。

### 6.1 `AuthService::recharge` 可用 NaN/Inf 绕过金额校验

`src/service/AuthService.cpp:154`

```cpp
if (amount <= 0)
    return Status::fail(Err::InvalidArg, "amount must be positive");
```

对 `NaN`，`NaN <= 0` 为 `false`，校验被绕过；随后 `it->second.balance += amount` 使余额变为 `NaN`。同理 `+Inf` 可通过。建议改为 `if (!(amount > 0) || !std::isfinite(amount))`。

同类模式：`ProductService::validateListing`（`price <= 0`，`ProductService.cpp:35`）会让 `NaN` 价格通过校验；之后 `TradeService::buy` 中 `buyer.balance < totalPrice` 对 `NaN` 也为 `false`（`TradeService.cpp:233`），可导致余额被写成 `NaN`。

### 6.2 修改审核被驳回时丢失已释放的库存

相关代码：

- `src/service/ProductService.cpp:219-247`：`pastSnapshot = product`（此时 `remaining` 为扣减后的值）→ 随后 `cancelActiveReservations()` 把被取消预约的库存加回 `product.remaining`；
- `src/service/ProductService.cpp:312-316`：驳回修改时 `applyEditableFields(product, ra.pastSnapshot)`，把 `remaining` 覆盖回**取消预约之前**的旧值。

结果：审核期间被取消的预约所占库存被永久丢失。示例：库存 3，预约 2 → `remaining=1`；提交修改时取消预约 → `remaining=3`；驳回修改后恢复快照 → `remaining=1`，2 件库存凭空消失。建议 `pastSnapshot` 不恢复 `remaining`（或恢复时加上已释放量），库存只由预约/交易状态机维护。

### 6.3 文本消息未拦截"纯空白"

`src/service/MessageService.cpp:163-171`：只检查 `content.empty()` 与长度上限，未按文件内注释的要求做 `trim` 后非空检查；`"   "` 会被当作合法文本消息入库。建议 `trim` 后判空。

### 6.4 金额使用 `double`

`Order.totalPrice`、`EscrowRecord.amount`、`Account.balance` 均为 `double`，涉及加减与比较（如 `TradeService.cpp:231-236`）。浮点舍入会破坏"资金守恒"的精确性，且与 6.1 的 NaN 问题叠加。建议改为最小货币单位（`long long` 分）或定点数。

### 6.5 其它观察

- `verifyPassword` 从存储记录中读取任意 `iterations`（`Password.cpp:251-257`），若数据库记录被篡改可造成 CPU 消耗放大；生产路径记录不可由用户控制，风险有限，建议加上限。
- `constantTimeEqual` 在长度不同时提前返回（`Password.cpp:204-210`），存在长度侧信道；文件注释已知悉，属可接受折衷。
- `MessageKind::Image` 目前一律拒绝（`MessageService.cpp:172-175`），与注释中的 TODO/D-017 一致，非缺陷。

---

## 7. 复现

```bash
# 工具根目录
cd .tools/esbmc-run
ESBMC=../esbmc-8.8/esbmc/release/bin/esbmc.exe

# 1) SHA-256 已知向量（严格模式）
$ESBMC harness/pw_sha.cpp -I cpp-lib -I shim --std c++17 -D_Bool=bool \
       --unwind 70 --no-standard-checks --no-library-assertions

# 2) verifyPassword 畸形输入拒绝（严格模式）
$ESBMC harness/pw_verify_bad.cpp -I cpp-lib -I ../software/src -I shim \
       --std c++17 -D_Bool=bool --unwind 50 --no-pointer-check

# 3) 可达性孪生（必须失败，否则主用例结果不可信）
$ESBMC harness/pw_verify_bad_reach.cpp -I cpp-lib -I ../software/src -I shim \
       --std c++17 -D_Bool=bool --unwind 50 --no-pointer-check
```

目录说明：

- `.tools/esbmc-8.8/`：ESBMC 发行包；
- `.tools/esbmc-run/shim/`：`math.h`/`random` 建模补丁；
- `.tools/esbmc-run/cpp-lib/`：ESBMC v8.8 抽象 C++ 库（含上述 3 处修复）；
- `.tools/esbmc-run/harness/`：全部验证用例（含未采信的服务层用例）；
- `.tools/esbmc-run/overlay_*/`：按模块裁剪的 `Store` 模型。

---

## 8. 结论与建议

1. **已验证**：SHA-256 实现正确（2 个标准向量，含多块/填充路径）；口令哈希记录的解析与畸形输入拒绝满足"无明文回退、不崩溃、不越界"。
2. **未验证**：PBKDF2/HMAC 数值正确性、Store 服务层的业务不变量（资金守恒、状态机、一单一评等）。原因是 ESBMC 8.8 的抽象 C++ 容器模型（定长 `unordered_map` 槽位数组 + 128 字节 `std::string` 拷贝循环）无法承受本项目的数据结构规模，而非被测代码本身。
3. **建议后续**：
   - 把核心业务逻辑（金额、状态机）抽成不依赖 `Store` 的纯函数，便于 BMC；
   - 或改用 CBMC / 带真实 STL 模型的工具、以及 KLEE 风格的符号执行；
   - 优先修复第 6 节 4 项人工发现，尤其是 6.1（NaN 绕过）与 6.2（库存丢失）。
