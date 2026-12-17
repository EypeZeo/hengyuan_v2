# 变异清扫（mutation sweep）

目的：检验测试是不是真的在检查代码。对一个头文件的函数体做小的机械改动（比较符号、算术、布尔、整数常量、删除守卫、取反条件、交换赋值），只构建并运行相关测试，看测试会不会失败。
改了仍然全绿的变异叫存活：要么缺一个测试，要么是等价变异。进度见 `docs/FUZZ_AND_MUTATION_PROGRESS.md`。

## 工具

`tools/mutation_sweep.py`（只依赖标准库）；配置 `tools/mutation_targets.json`。

```powershell
python tools/mutation_sweep.py --list spot_ledger_feeder
python tools/mutation_sweep.py spot_ledger_feeder --confirm-dedicated-worktree --build-dir native/build-msvc --prefix 'call "...\vcvarsall.bat" x64 >nul 2>&1 &&'
python tools/mutation_sweep.py --assert-untouched origin/master
python tools/mutation_sweep.py --self-test
```

- 变异原位修改头文件，所以只能在专用 git 工作树里运行（`--confirm-dedicated-worktree`）。每次变异前后头文件字节哈希必须等于原件，还原在 `finally` 里；开始前头文件必须是已提交的样子。
- `--assert-untouched BASE`：配置里的任何头文件出现在相对 BASE 的提交差异里就失败。变异过的头文件绝不能被提交。
- 状态文件（可续跑）默认放在构建目录下的 `mutation_state/`，不入库。
- 单个头文件的变异数超过上限（默认 200）时按固定种子抽样，抽样结果按源码顺序执行。

结果分类：`killed`（相关测试失败）、`timeout`（构建或测试超时）、`survived`（相关测试仍通过）、`build-failed`（变异后无法编译，没有信息）、`skipped`（落在配置排除的范围里，原因写在配置里）。

算子：`==`↔`!=`；`<`→`<=`、`<=`→`<`、`>`→`>=`、`>=`→`>`；二元 `+`↔`-`；`&&`↔`||`；`true`↔`false`；十进制整数常量 ±1；删除守卫（`if (c) stmt;` 或不带 else 的 `if (c) {…}`）；取反 `if` 条件；交换相邻两条单行赋值。
只改函数体：注释、字符串与字符字面量、预处理行、函数签名、类级初始化都不动。

## 存活变异怎么处理（不许静默）

1. 补一个测试：在变异下失败，在原代码上通过（PR 正文里写变异与测试的对应）。
2. 写等价变异说明：在配置的 `equivalent` 里加一条（operator、line_text、index、reason），并在下面的登记表里写明为什么这个变异不可能改变可观察行为。
3. 死代码：登记在下面，生产代码不删（删代码是另一个决定）。

## 登记表

等价变异与死代码按头文件登记；暂无条目的头文件尚未清扫完。

### spot_ledger_projection.hpp

清扫结果：200 个变异，179 杀、2 超时、5 无法编译、14 存活（全部在配置的 `equivalent` 里）、0 未决。

| 行 | 变异 | 结论 | 理由 |
|---|---|---|---|
| 95、309、438 | 相邻赋值交换 | 等价 | 两条赋值写互不相关的字段，顺序不可观察 |
| 123 | `length = 0` 改 1 | 等价 | 首字节为零的 coid 仍被拒绝：字符循环读到该零字节，它不在字符表里 |
| 183、279 | 局部变量初值 | 等价 | 初值从不被读：使用前一定被 `pow10_i64` 或 `ledger_rescale_exact` 赋值 |
| 184 | `pow10_i64` 失败分支 | 死代码 | 距离不超过 18 时 `pow10_i64` 必然成功，此处不可达 |
| 185 | `from_scale < to_scale` 改 `<=` | 等价 | scale 相等的情形在前面已经返回 |
| 186 | `value > 0` 改 `value > 1` | 等价 | 只在 value 为 1 时不同，而 1 乘以最大 10^18 不会溢出 |
| 187 | `value < 0` 改 `value <= 0` | 等价 | 只在 value 为 0 时不同，而 0 不会小于下界 |
| 198 | `b > 0` 改 `b >= 0` | 等价 | 只在 b 为 0 时不同，而 `a > max` 对 int64 永不成立 |
| 458 | 两个上限检查之间的 `||` 改 `&&` | 仅越界读才可观察 | 守卫保护的是种子数组的越界读；变异后越界读是未定义行为，普通构建看不出，address 层（ASan）会报 |
| 571 | 资产名长度守卫 | 死代码（防御） | `apply_delta_to` 只接收 `valid_canonical_execution` 已限制在 15 字符以内的名字 |
| 576 | `apply_delta_to` 末尾的 `return false` | 死代码（防御） | `assets_required()` 已先拒绝需要超过表容量的事件 |

被新测试杀死的 60 个存活变异见 `native/tests/test_spot_ledger_validation.cpp`（校验、缩放、`check()` 干跑、容量、种子、哈希黄金值）。

### order_tracker.hpp

清扫结果：200 个变异（总计 417 个，固定种子 1 抽样 200 个），165 杀、2 超时（变异使测试挂起，按被检出计）、11 无法编译、22 存活（全部在配置的 `equivalent` 里）、0 未决。

| 行 | 变异 | 结论 | 理由 |
|---|---|---|---|
| 194 | `max_interval_ms <= 0` 改 `<` | 等价 | `base > 0` 且 `max == 0` 时第 198 行仍返回 0；`base <= 0` 时左支已命中 |
| 198 | 删除 `interval > max` 提前返回 / `>` 改 `>=` | 等价 | 第 202 行（`attempt > 0`）与第 209 行（`attempt == 0`）在所有路径上都把结果钳到 `max_interval_ms` |
| 256、564、591、728、730、815、837、838、878、879、975、986、1029 | 相邻赋值交换（13 处） | 等价 | 两条赋值写互不相关的结构体字段或独立成员/输出参数，顺序不可观察 |
| 269 | `count_ > 0` 改 `>=` | 防御性等价 | `untrack()` 仅在找到活跃槽后到达此处，`count_ >= 1` 恒为不变量 |
| 335 | `i < kMaxInFlight` 改 `<=` | 仅越界读才可观察 | 越界读取 `slots_[kMaxInFlight]` 属未定义行为，普通 MSVC 构建不可靠观测，由 ASan（address 档）捕获 |
| 350 | `n > UINT32_MAX` 改 `>=` | 等价 | `n == UINT32_MAX` 时三目两侧均返回 `UINT32_MAX` |
| 370 | 删除 `if (coid.empty()) return kNotFound;` | 等价 | `track()` 拒绝空 COID，无活跃槽持有空串，完整线性扫描仍返回 `kNotFound` |
| 718 | 删除 `escalated.transition_to(EscalatedToOperator)` 失败返回 | 死代码（防御） | 仅在 `ambiguous` 分支内到达，`Ambiguous -> EscalatedToOperator` 恒成功，且第 722 行直接赋 `ev.resulting_state` |
| 1125 | `safe_delta_qty_ticks > 0` 改 `>=` | 等价 | `PositionTruth::apply_fill()` 入口即有 `if (qty_delta_ticks <= 0) return;`，传 0 为无操作 |

被新测试杀死的 24 个存活变异（23 杀 + 1 编译期拦截）见 `native/tests/test_order_tracker_validation.cpp`（退避边界与零倍乘防除零、空 COID 拒绝、`for_each_active_record`、`is_legal_ambiguous_target`/`is_legal_query_target`、`is_valid_query_result` 负价/零量非零价/负与零交易所订单号、`pending_cancel` 错单号与在途重写、`ReconcileDurablePublisher` 重映射失败与重试不双写、`publish_planned` `intended_qty_ticks == 1` 边界）。
