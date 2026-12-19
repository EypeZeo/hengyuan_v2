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

### durable_spot_ledger.hpp

清扫结果：200 个变异，175 杀、0 超时、11 无法编译、14 存活（全部在配置的 `equivalent` 里）、0 未决。首轮 41 个存活；新增 `test_durable_ledger_forged_files`（带密钥的人把字段改掉再重新签名，账本仍须拒绝）和锚文件写失败用例后降为 14。

| 行 | 变异 | 结论 | 理由 |
|---|---|---|---|
| 162 | 临时种子清理处 `\|\|` 改 `&&` | 等价 | 区分两者要求"删除报错但文件已不在"或"报成功但文件还在"；删不掉的目录（带文件）两项都成立，已有用例覆盖 |
| 192、342、368、438、818 | 相邻赋值交换 | 等价 | 两条赋值写互不相关的成员（或同值重置），顺序不可观察 |
| 588 | `encode_opening` 的资产检查 | 死代码（防御） | `AccountSnapshot` 构造时已拒绝空名、超长名和放不下的总额 |
| 679 | `reserve_events` 的 `catch` 返回值 | 死代码（防御） | 只在 `bad_alloc` 时到达，没有分配失败注入点 |
| 746 | 帧头版本/类型/保留字节检查的 `return false` 改 `return true` | 等价 | 变异后 `decode_frame` 返回未填充的事件，`recover()` 随即对零事件 `apply` 被拒，仍是 Corrupt；追加路径不解码 |
| 792 | `write_checkpoint` 的状态守卫 | 死代码（防御） | 所有调用方（recover、append、rotate、retry）调用时状态都是 Ready 或 Degraded，`retry_checkpoint` 先有自己的守卫 |
| 810 | `read_image` 失败的 `return false` | 等价 | 镜像按零初始化，读失败时循环找不到有效记录，同样返回 false |
| 812 | 槽循环 `<` 改 `<=` | 仅越界读才可观察 | 多读第三个槽，越过镜像末尾，未定义行为，没有定义的可观察结果 |
| 867 | `decode_tip` 的长度检查（两个变异） | 死代码 | 唯一调用方传入的 span 恰为 `kSpotLedgerTipSize` 字节 |

被新测试杀死的变异见 `native/tests/test_durable_ledger_forged_files.cpp`：开篇快照和种子的每个头字段与资产槽、种子与上一个 epoch 的 tip 的衔接、帧头与规范化校验、保留字节为零、tip/checkpoint 的版本与密钥号、checkpoint 落后时的状态哈希、WAL 超容量、种子缺口与残留临时文件、配置缺省身份、锚文件写失败。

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

### spot_ledger_feeder.hpp

清扫结果：198 个变异（该头文件的全部变异，不到抽样上限 200），175 杀、0 超时、7 无法编译、16 存活（全部在配置的 `equivalent` 里）、0 未决。首轮 48 个存活；新增 `test_spot_ledger_feeder_boundaries`（20 个用例）后降为 16。

| 行 | 变异 | 结论 | 理由 |
|---|---|---|---|
| 93、181、279 | 循环 `<` 改 `<=` | 等价（仅满表才越界） | 多访问最后一槽之后的零值 Meta 或不存在的订单槽：不含交易所 id、未关闭、`order_at` 拒绝，都被跳过；只有表满时才会越界读 |
| 117、164、165 | 局部变量初值 | 等价 | 初值从不被读：转换函数先赋值，失败时在使用前已返回 |
| 119 | `out.count >= out.orders.size()` 改 `>` | 等价 | `orders` 与 feeder 的表都是 `kMaxInFlight` 个，每个订单至多加一个 bound，`count` 在最后一个订单之前到不了容量 |
| 124、197 | `exchange_order_id > 0` 改 `>=` | 等价 | id 为 0 时 `posted_qty_balance_ticks` 找不到订单，置 0 并返回 true；`has_order(0)` 为 false |
| 125 | `out.complete = false` 改 true | 死代码 | 账本里某订单的累计量，一定是同一数量以同样的 tick 记到基础资产余额后才存在，所以意图量能转换时它也不会溢出 |
| 131、172、173 | 相邻赋值交换 | 等价 | 写互不相关的字段，顺序不可观察 |
| 132 | `intended > posted` 改 `>=` | 等价 | 相等时两个分支都是 0 |
| 218 | `exchange_order_id > 0` 改 `>=` | 等价 | `is_fenced(0)` 为 false：只有正的交易所 id 才会被围栏 |
| 253 | `meta_count_ < meta_.size()` 改 `<=` | 等价 | `meta_` 与表同为 `kMaxInFlight`，Meta 只与表项一同新增，表接受订单时 Meta 表一定没满 |

被新测试杀死的变异见 `native/tests/test_spot_ledger_feeder_boundaries.cpp`：交易所 id 为 1 的订单、没有 id 的订单从报告里取 id 且不被无 id 报告清掉、没有 id 的保留订单、关闭的订单、过小的输出表且不越界写、bound 等于意图量减账本已记、多订单各用各的数量、无法界定的订单（未知数量、未知 symbol、超出余额精度的 scale）、`order_side_entry` 的各项拒绝、非执行报告被忽略、trade id 为 0 与 -1、同一订单重复登记、表满的丢弃计数、仍被账本持有的已关闭订单不被驱逐、轮换后被驱逐订单的重复送达不算异常。

### spot_ledger_reconcile_gate.hpp

清扫结果：109 个变异（该头文件的全部变异，不到抽样上限 200），95 杀、0 超时、2 无法编译、12 存活（全部在配置的 `equivalent` 里）、0 未决。首轮 25 个存活；新增 `test_spot_ledger_reconcile_gate_boundaries`（8 个用例）后降为 12。

| 行 | 变异 | 结论 | 理由 |
|---|---|---|---|
| 146、188、189、192、195、250、255、258、264、265、271 | 相邻赋值交换 | 等价 | 写 gate 里互不相关的成员，顺序不可观察 |
| 238 | `if (!in_flight.valid()) return;` 删除守卫 | 等价 | `InFlightBoundsSource::fill` 本身是 `valid() && fn(...)`，没有来源时返回 false，下一行同样返回 |

被新测试杀死的变异见 `native/tests/test_spot_ledger_reconcile_gate_boundaries.cpp`：开篇快照在第一次查看之后才变得可读时解除它自己造成的阻塞、账本不健康后恢复时保留自己的原因直到比较了快照、开篇快照读一次就保留（之后文件没了也不变）、快照戳恰好等于账本变更时刻时算延后并计数、差异之后又比较基线时清掉差异、一致比较后清掉第一条差异的数量和名字但不动它的种类、滞后在边界处仍是滞后而过边界一毫秒成为"成交未送达"。

### binance_private_rest.hpp

清扫结果：200 个变异（全量 1399 个，种子 1 抽样），160 杀、0 超时、9 无法编译、31 存活（全部在配置的 `equivalent` 里）、0 未决。首轮 68 个存活。其中 49 个靠把 `test_binance_submit_adapter`、`test_operator_resolution_transport`、`test_rest_account_fetcher`、`test_account_snapshot_boundary` 加进目标集就被杀（这些测试本来就在测这个头，只是没进扫描）；其余的补了测试，见下。1238、2189、2324 三行另做了定点重测（含抽样之外的 6 个变异），全部被杀。

| 行 | 变异 | 结论 | 理由 |
|---|---|---|---|
| 258、712、733、1047、2547 | 局部变量初值改 | 等价 | 初值从不被读：解析/拷贝函数成功时先赋值，失败时在使用前已返回 |
| 453 | `digits > 1` 改 `> 0` | 等价 | 只在单个数字 '0' 时不同，两边都返回 0 |
| 454 | `i >= size` 改 `>` | 等价（越界读） | 只在 `i == size()` 时不同，那是读视图末尾之后一个字节（未定义行为）；任何调用方那里都不会是 ',' 或 '}'，只有对精确大小缓冲区的 sanitizer 才能分辨 |
| 517、1785、1976、2331、2529 | 24 字节缓冲区改 23 或 25 | 等价 | int64 的 `%lld` 或 `to_chars` 最多 20 个字符加结束符 |
| 719、1366、2245、2246 | 相邻赋值交换 | 等价 | 写互不相关的成员，顺序不可观察 |
| 1309 | 删除 `SSL_set_tlsext_host_name` 失败分支 | 不可达 | 该调用只在内存分配失败时失败，测试造不出来 |
| 1714 | 请求中点 `rtt / 2` 改 `/ 3` | **不可测，不是已证等价** | 只在时钟偏差恰好落在 recv window 边界 rtt/6 毫秒之内时结论才变；客户端读的是真实时钟，没有时钟接缝，无法确定性地摆到那里 |
| 1788、1979、2335、2435、2436 | `snprintf` 返回值检查 | 不可达或等价 | `%lld`/`%zu` 至少输出 1 个字符、永不截断进 24 或 8 字节缓冲区，所以 `n <= 0` 与 `n < 0` 一致，失败分支走不到 |
| 1997 | 删除 `build_canonical_query` 失败的守卫 | 等价 | 失败时 query 是默认的空对象，下一行的 `build_signed_query` 拒绝空 query，返回同一个 `not_sent()` |
| 2101 | 删除 `endpoint_permit` 失败的守卫 | 不可达 | 主机与策略都取自客户端自己的绑定，两个环境都会签出 permit |
| 2116、2548 | `key_len == 0` 改 `== 1` | 不可达 | 绑定时 `is_valid_api_key()` 保证密钥非空，`key_len` 到不了 0 或 1 |
| 2352、2544 | 删除 `build_signed_query` 失败的守卫 | 不可达 | 该函数只在 query 为空（上一个检查已排除）或时间戳越界（时钟令牌带的是校验过的服务器时间）时失败 |
| 2396 | noexcept 函数的 catch-all 返回值 | 不可达 | try 块里没有任何测试能造出的输入会抛出，只有内存分配失败才会 |
| 2535 | `business_params.size() + 1` 改 `+ 2` | 不可达 | 所有调用方最多传 4 个业务参数，上限 8 远没碰到 |

被新测试杀死的变异见 `native/tests/test_binance_private_rest.cpp` 末尾（连接超时 0 回落到默认值、取消查询的最小订单号与零数量零价格拒绝、`percent_encode_append` 的非保留集边界字符、`orderId` 为 0 仍是 Found 订单、提交应答每一条拒绝路径的完整 NetworkError 形状与平均价溢出、`record_tls_handshake_failure` 的库来源判定、本地拒绝时不外发任何请求与完整失败形状、单位数 recvWindow、价格与数量 scale 越界、恢复式取消的各道守卫：时钟、绑定缺失、绑定环境不符、订单未知、订单交易所 id 冲突、DryRun、尚未进入工作状态、账户不可交易、账户 uid 不符、预备帧未能落盘、授权请求的无效句柄、代数为 0、COID 无终止符）、`native/tests/test_binance_private_rest_raw.cpp` 末尾（原始读取的 HTTP/1.1 版本、单位数 startTime/endTime/limit、服务器时间应答被截断时不带诊断也干净失败、非 HTTP 应答记 `malformed_http` 而截断应答不记）。测试帮手 `tls_routing_acceptor.hpp` 新增 `Request::http_version` 与 `Reply::raw()`。

### rest_account_fetcher.hpp

清扫结果：4 个变异（全量），3 杀、1 无法编译、0 存活。首轮 1 个存活：`fetch_exchange_account_uid` 里 `uid` 的初值 0 改 1。`test_rest_account_fetcher.cpp` 新增一个应答 None 却不写 uid 的客户端，证明助手交出的是 0、不是调用方原来的值，杀死该变异。无等价条目。

### binance_submit_adapter.hpp

清扫结果：17 个变异（全量），17 杀、0 存活。首轮 3 个存活：客户端为空时返回 `{NetworkError, 0, -1}` 里的 `0` 与 `-1`。`test_binance_submit_adapter.cpp` 的两个空指针测试现在断言完整的失败形态（`exchange_order_id == 0`、`error_code == -1`），全部杀死。无等价条目。

### binance_signer.hpp

清扫结果：73 个变异（全量），41 杀、0 超时、1 无法编译、31 存活（全部在配置的 `equivalent` 里）、0 未决。首轮 34 个存活：3 个靠新测试杀死（`MemoryLockBehavior` 缺一半时拒绝、恰为缓冲区大小的 256 字节密钥被接受、成功后再被拒绝的重新初始化只解锁一次）。

| 行 | 变异 | 结论 | 理由 |
|---|---|---|---|
| 118、123、130、131、220、223、225、230、243 | OpenSSL 1.1 旧分支里的各种变异 | 不可测 | 在 `#else` 里，OpenSSL 3 的本构建与 CI 都不编译；token 级变异器改的是从未进入目标文件的代码 |
| 95、208 | `OSSL_PARAM_construct_utf8_string` 的 `bsize` 0 改 1 | 等价（观察得出） | OpenSSL 的 HMAC provider 通过指针把摘要名当 C 字符串读，签名结果不变 |
| 98 | `EVP_MAC_init(ctx_, nullptr, 0, ...)` 的 key 长度 0 改 1 | 等价 | key 指针为空，长度不被使用 |
| 141 | 十六进制编码两个赋值交换 | 等价 | 写不同元素，顺序不可观察 |
| 195、198、201、204、215 | `EVP_MAC_fetch`、`EVP_MAC_CTX_new`、带密钥的 `EVP_MAC_init` 的失败分支 | 不可测，不是已证等价 | 要 OpenSSL 内部失败才能到达，没有注入接缝 |
| 240、241 删除守卫 | 对空指针调用 free | 等价 | `EVP_MAC_CTX_free(nullptr)` 与 `EVP_MAC_free(nullptr)` 是文档规定的空操作 |
| 240、241 取反条件 | 不释放 | 等价（只泄漏） | 唯一差别是泄漏，断言看不见（ASan 档的 LeakSanitizer 能看见）；destroy 之后 `initialized_` 为假，不会使用悬空指针 |
| 246 | `secret_len_ = 0` 与相邻赋值交换、初值 0 改 1 | 等价 | 写独立成员；destroy 到下一次 init_impl 之间没人读 `secret_len_` |

### binance_query_signing.hpp

清扫结果：129 个变异（全量），114 杀、0 超时、1 无法编译、14 存活（全部在配置的 `equivalent` 里）、0 未决。首轮 29 个存活：15 个靠新测试杀死（非保留字符集的边界字符、恰为 32 个参数被接受、重复键无论排在哪都能找到、`detail::append_percent_encoded` 与 `append_literal` 在带哨兵的小缓冲区上的边界、短于 13 位的时间戳不补零、从非属主线程签名返回 `SigningFailed`）。

| 行 | 变异 | 结论 | 理由 |
|---|---|---|---|
| 128 | `order` 填充起点 0 改 1 | 等价 | `order` 值初始化，`order[0]` 本来就是 0 |
| 128 | 填充循环 `<` 改 `<=` | 不可测 | 多写的一个元素从不被读；只在 32 个参数时越界写（未定义行为，断言看不见） |
| 131 | 比较器 `<` 改 `<=` | 等价 | 合法输入的键互不相同，两者对每一对给出同样的顺序；重复键排序后立即被拒绝 |
| 134 | 相邻检查起点 1 改 0 | 不可测 | 读 `order[-1]`（未定义行为，没有确定的结果） |
| 230（4 个） | 时间戳范围检查的删除或改动 | 等价 | 越界时间戳格式化超过 13 位，数字循环在 13 位停止，第 252 行的 `v != 0` 返回同样的 `QueryTooLarge` |
| 248 | `n < 13` 改 `<= 13` | 等价 | 只在时间戳至少 10^13 时才有区别，那已被拒绝 |
| 252 | 删除 `v != 0` 守卫 | 等价 | 第 230 行之后不可达 |
| 258（3 个）、275 | 缓冲区容量检查 | 等价 | 算术上不可能超：最多 2048+11+13+11+64 = 2147，恰等于缓冲区大小（`MaxLengthCanonicalQueryDoesNotOverflowSignedQuery` 就站在这个边界上） |

### binance_environment.hpp

清扫结果：63 个变异（全量），56 杀、0 超时、1 无法编译、6 存活（全部在配置的 `equivalent` 里）、0 未决。首轮 10 个存活：4 个靠新测试杀死（testnet REST 允许列表恰有一项、`copy_api_key` 缓冲区恰等于密钥长度被接受而短一字节被拒、`MemoryLockBehavior` 缺一半时拒绝、签名器拒绝密钥后 api key 只解锁一次）。

| 行 | 变异 | 结论 | 理由 |
|---|---|---|---|
| 199、210、214、355 | 相邻赋值交换 | 等价 | 写互不相关的成员，顺序不可观察 |
| 272 | 删除 `api_key_len_ == 0` 守卫 | 等价 | 长度为 0 时通用路径给出同样的 true 和 written == 0 |
| 272 | `== 0` 改 `== 1` | 不可达 | `is_valid_api_key()` 保证已绑定的密钥是固定的有效长度 |
