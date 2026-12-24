# 解析器 fuzz 与变异测试清扫：进度

目标：给处理外部输入的解析器建立 fuzz 目标并长跑，同时对关键头文件做自动化变异清扫，把存活变异补成测试或逐条写明等价理由。全程离线、确定性（fuzz 用固定种子，变异用固定抽样种子），不使用任何凭据、不连交易所。
本文件随每个 PR 更新；上下文被压缩后先读它再继续。

## 里程碑

| 里程碑 | 内容 | 状态 | PR |
|---|---|---|---|
| F1 | fuzz 驱动 + decimal、durable frame 两个目标 + 重放 ctest + 语料 | 已合并（2026-12-15，与 F2 同一个 PR） | [#386](https://github.com/EypeZeo/hengyuan_v2/pull/386) |
| F2 | leading_error_code、用户数据成交转换、WS API codec 三个目标 | 已合并（2026-12-15，与 F1 同一个 PR） | [#386](https://github.com/EypeZeo/hengyuan_v2/pull/386) |
| F3 | 在远程验证机上长跑（address 档），语料与结果入库 | 已合并 | [#389](https://github.com/EypeZeo/hengyuan_v2/pull/389) |
| C1 | tools/mutation_sweep.py + mutation_targets.json + 自测 | 已合并 | [#387](https://github.com/EypeZeo/hengyuan_v2/pull/387) |
| C2 | 清扫 spot_ledger_projection、durable_spot_ledger、spot_ledger_feeder、spot_ledger_reconcile_gate | 四个头文件全部清扫完成、0 未决（projection [#390](https://github.com/EypeZeo/hengyuan_v2/pull/390)、durable [#398](https://github.com/EypeZeo/hengyuan_v2/pull/398)；feeder 与 reconcile_gate [#400](https://github.com/EypeZeo/hengyuan_v2/pull/400)） | 已合并 |
| C3 | 清扫 binance_private_rest 相关头、order_tracker | 全部完成、0 未决：order_tracker [#395](https://github.com/EypeZeo/hengyuan_v2/pull/395)、binance_private_rest.hpp [#403](https://github.com/EypeZeo/hengyuan_v2/pull/403)；binance_query_signing、binance_signer、binance_environment、rest_account_fetcher、binance_submit_adapter [#405](https://github.com/EypeZeo/hengyuan_v2/pull/405) | 已合并 |

## fuzz 基础设施（F1）

- 仓库里已有一个 Clang/libFuzzer 的 harness（`native/fuzz/fuzz_compaction_intent_codec.cpp`，选项 `HY_BUILD_FUZZ`，ctest 标签 `fuzz`）。本机、WSL2、远程验证机上都没有 clang，所以那个 harness 从未在这些机器上跑过；这里不动它。
- 新增 `native/fuzz/fuzz_driver.cpp`：只依赖标准库的驱动，目标实现 libFuzzer 的入口 `LLVMFuzzerTestOneInput`（因此换成 Clang 时同一个目标也能直接链 libFuzzer）。只给语料路径时只重放（这就是 ctest 的 `fuzz_replay_<name>`，秒级、确定性，MSVC 与 Linux 各档都跑）；`--seconds=N` / `--max-execs=N` 时做变异循环（SplitMix64，位翻转、字节替换、特殊值、插入/删除/复制片段、跨语料拼接、截断）；`--out=DIR` 写出带来新覆盖的输入；`--minimize` 选出覆盖全部边的最小子集。崩溃、sanitizer 报告、失败的断言、超过 10 秒的挂起，都会先把正在运行的输入写成 `<out>/crash-<hash>`。
- 覆盖反馈：`-DHY_FUZZ_COVERAGE=ON`（仅 GCC）给目标自己的翻译单元加 `-fsanitize-coverage=trace-pc`，驱动里的回调把（返回地址, 上一个地址）散列进 64K 的位图。MSVC 或未开选项时是盲变异，驱动报告 `edges=0`。
- CMake：`hy_add_fuzz_target(name)` 生成可执行文件 `hyfuzz_<name>` 与 ctest `fuzz_replay_<name>`（语料 `native/fuzz/corpus/<name>/`，回归 `native/fuzz/regressions/<name>/`）。
- 语料只来自测试里已有的输入和合成输入（`native/fuzz/corpus/*` 由生成脚本按文档化的帧布局和测试用例构造），不含任何真实账户数据、签名、密钥、录制数据。

运行方法（Linux，GCC，带覆盖与 ASan+UBSan）：

```bash
cmake -S native -B native/build-fuzz -G Ninja -DCMAKE_BUILD_TYPE=Release -DHY_FUZZ_COVERAGE=ON -DHY_SANITIZER=address
cmake --build native/build-fuzz --target hyfuzz_decimal hyfuzz_durable_frame
native/build-fuzz/hyfuzz_decimal --seconds=600 --max-len=300 --out=/tmp/new_corpus native/fuzz/corpus/decimal
```

## fuzz 目标

| 目标 | 被测函数 | 断言（除不崩溃、无 ASan/UBSan 报告外） | 状态 |
|---|---|---|---|
| decimal | `binance_decimal.hpp`：`parse_decimal_to_ticks_with_scale`、`parse_balance_decimal_to_ticks`、`format_ticks_to_decimal` | 与独立实现的精确换算逐位一致（按数字串比较，与 INT64_MAX 的数字串对比判溢出）；格式化再解析得到同一个值；scale 8 时两个解析器一致 | F1 |
| durable_frame | `durable_frame_codec.hpp`：`decode_order_event_frame`、`peek_frame_key_id`、`encode_order_event_frame`、`decode_audit_record`（经前者） | 状态值在六个之内、帧大小为 0 或固定值；peek 与解码的 key id 一致；把 MAC 修复后再解码（走到 MAC 之后的部分）；Ok 帧的枚举值都在文档化的范围内；Ok 帧重新编码后解出同一内容；有效帧任意一位翻转或截短都不被接受 | F1 |
| leading_error_code | `binance_private_rest.hpp:leading_error_code`、`classify_submit_http_failure`、`is_pre_engine_rejection_code` | 输入前两字节是 HTTP 状态、其余是响应体。与按文档语法手写的参照逐值一致（`{"code":` 之后可选负号、至多六位数字、无前导零、以 `,` 或 `}` 结束，否则 0）；提交应答只有在 HTTP 400 且错误码属于规格点名的 13 个（-1013、-1100..-1106、-1111、-1116、-1117、-1118、-1121）时才是 Rejected，这个清单在目标里重写了一遍，生产清单改了而规格没改会让目标失败 | F2 |
| user_data_feed | `spot_ledger_feed.hpp:convert_user_data_fill`（用户数据流的成交事件转为账本记录；这是 `binance_user_data_event.hpp` 里"解析"之后真正吃外部文本的一层，解析本身已由 WS codec 目标覆盖） | 12 字节头 + 六段文本字段；`out` 只在 Converted 时写（其余结果下逐字节不变）；拒绝的先后次序（NotAFill、UnknownOrder、UnknownSymbol、SideMismatch、BadNumber）；QuoteRegression 仅当累计成交额低于账本已持有值；Converted 的记录的价格、数量、累计量与文本按独立实现换算一致，手续费资产与数值按规则落位，通过 `valid_canonical_execution`；同一事件对同一账本转换两次结果相同 | F2 |
| ws_api_codec | `binance_ws_api_codec.hpp:WsApiCodec::parse` | 超过 `kWsApiMaxMessageBytes` 的帧恰好是 FrameTooLarge；失败时 `out` 保持空（kind Unknown）；Ok 的响应状态在 100..599、订阅列表不超过上限；Ok 的 executionReport 客户端订单号 1..36 位且字符集合法、累计成交量非空（否则必须是 ExecutionReportIncomplete）；所有文本字段在缓冲内以 NUL 结尾；解析器可复用：同一帧中间夹一个无关帧再解析，结果逐字段相同 | F2 |

### 观察（不是缺陷结论）

- `parse_decimal_to_ticks_with_scale` 与 `parse_balance_decimal_to_ticks` 接受空整数部分（".5" 解析为 0.5）。头文件注释没有说这是允许还是不允许；fuzz 的参照实现按现状接受，并把它记在这里，等 Owner 看是否要收紧。币安不会发这种串。
- `decode_order_event_frame` 对任何合法的 `DurableRecordType` 都返回 Ok，不要求是 OrderEvent；编码只会写 OrderEvent。调用方（recovery_scan）负责按类型分派。断言里没有要求两者一致。
- 解码会就地把 `client_order_id` 与 `detail_msg` 的末字节置 0，而原 MAC 覆盖的是未置 0 的线上字节；所以"解码后重新编码"得到的 MAC 与原帧可以不同，断言比较内容而不是 MAC。

## F1 与 F2 验证记录

- MSVC /W4 /WX 零警告；`ctest -R fuzz_replay` 2/2 通过；对 decimal 做了 200 万次、对 frame 做了 300 万次盲变异（无覆盖）无违例。
- WSL2（GCC 14.2，Ninja）：`none` 与 `address`（ASan+UBSan）两档重放通过；`address` 加覆盖各 60 秒冒烟：decimal 83.5 万次执行、覆盖 261 条边；durable_frame 49.8 万次执行、覆盖 280 条边；无违例、无 sanitizer 报告。
- 对 fuzz 目标自身的变异自检（改被测头文件，目标重放必须失败）：decimal 4 个（多保留一位小数、多接受一个非零超出位、溢出界限差一、balance 接受第九位）、frame 8 个（不校验 MAC、不校验载荷长度、短帧当完整帧、时间类型范围放宽、方向范围放宽、订单号末字节不置 0、消息末字节不置 0、payload 前置检查），共 12 个，全部使重放失败。
- F2：五个目标的重放全部通过（MSVC）。F2 的三个目标另做了盲变异（MSVC，无覆盖）各 200 万到 300 万次，无违例。对 F2 目标的变异自检 16 个（leading_error_code 5：接受七位数字、接受前导零、逗号不再结束、-2010 进名单、任何 4xx 都算拒绝；ws_api_codec 6：状态上界放宽、不完整报告被采用、客户端订单号允许空格、文本可以占满缓冲、帧大小界限差一、订阅列表不限；user_data_feed 5：side 不符被忽略、trade id 0 不算成交、成交额相等算回退、手续费解析被忽略、成交额按数量精度解析），首轮有 3 个存活（文本占满缓冲、trade id 0、成交额相等），原因是目标的断言太弱；加强了拒绝次序、QuoteRegression 条件、side 冲突和手续费的断言并补了边界种子后全部被捕获。
- 远程验证机（GCC，g++-14，Ninja）：`none` 与 `asan-lean`（ASan+UBSan）两档，五个目标的重放各 5/5 通过。第一次 `none` 构建被 `-Wclass-memaccess` 拦下（`fuzz_user_data_feed.cpp` 对平凡数据结构做 memset，MSVC 不报，已改成显式 `void*`）；第一次 `asan-lean` 被 UBSan 抓到目标自己的 `put()` 把空 `string_view` 的空指针传给 memcpy（目标的问题，不是被测代码），已修。
- 偏差，如实记录：本机 WSL2 在这个任务里连续两次失败（构建进程消失，随后 `CreateInstance/HCS` 错误），按规则改用远程验证机，并且没有跑 `wsl_verify.sh all`（含 TSan 与两个负对照）：这些目标是单线程纯函数，没有共享状态，TSan 档对它们没有信息量；完整矩阵由 PR 上的 CI 跑。
- F2 目标的"带覆盖的 ASan+UBSan 冒烟"（`HY_FUZZ_COVERAGE=ON`）留给 F3 在远程验证机上做，因为 WSL2 不可用。

## 发现

F1 暂无。

## 长跑结果

F3 在远程验证机上跑完（2026-12-15 15:00 到 2026-12-16 05:35 UTC，一次只跑一个目标，`nice`，每轮 30 分钟，种子 1001 起每轮不同）。构建：GCC-14，RelWithDebInfo `-O2`，`HY_SANITIZER=address`（ASan+UBSan），`HY_FUZZ_COVERAGE=ON`。每个目标先回放已入库的语料与回归目录，再变异；达标条件是累计不少于 2 小时且不少于 5000 万次执行（上限 6 小时）。

| 目标 | 轮数 | 累计秒数 | 累计执行次数 | 到达的边 | 发现 |
|---|---|---|---|---|---|
| decimal | 5 | 9000 | 56,033,395 | 240 | 0 |
| durable_frame | 6 | 10800 | 52,433,798 | 292 | 0 |
| ws_api_codec | 7 | 12600 | 56,763,672 | 779 | 0 |
| user_data_feed | 6 | 10800 | 59,642,830 | 815 | 0 |
| leading_error_code | 5 | 9000 | 55,067,352 | 132 | 0 |

所有轮次退出码 0，没有 sanitizer 报告、没有失败检查、没有超时输入，所以没有新的回归目录。每个目标结束后用 `--minimize` 求出覆盖同样的边的最小子集，只把种子里没有的条目并入 `native/fuzz/corpus/<目标>/`（文件名 `f3_` 加内容哈希前缀）：decimal 1 个、durable_frame 3 个、ws_api_codec 73 个、user_data_feed 36 个、leading_error_code 1 个，共 114 个，合计不到 100 KB。语料全部来自仓库已有的种子经变异产生，不含任何真实账户数据、签名、密钥或录制数据。

没有覆盖的：compaction_intent 的 libFuzzer 目标（需要 clang）不在此次范围内；这些目标是纯解析器，长跑没有连接任何交易所或行情端点。

## 变异清扫工具（C1）

- `tools/mutation_sweep.py`：只依赖标准库；用法、算子、结果分类与安全约束见 `docs/MUTATION_SWEEP.md`。配置 `tools/mutation_targets.json`：每个头文件的相关测试目标、ctest 正则、`skip`（必须写原因）、`equivalent`（必须写原因）、每头文件变异上限（默认 200，固定种子抽样）。
- 自测 `--self-test`：在玩具头文件和桩构建/测试命令上检查：哪些变异必须出现、哪些位置绝不能被改（注释、字符串字面量、预处理行、类级初始化、模板尖括号、一元负号、`+=`）、五个结果类别（killed、timeout、survived、build-failed、skipped）都能被报告、头文件逐字节还原、可续跑、脏头文件被拒、等价条目能给存活变异定性。自测已加入 `ci-spec-verification.yml`（`--self-test` 与 `--check-config`）。Windows（Python 3.13）与 Linux（Python 3.12）上都通过。
- 真实试跑（MSVC，feeder 头文件，4 个变异）：2 个被杀、2 个存活，每个变异约 31 秒（构建两个目标加 ctest）；存活的那两个留给 C2 处理。
- 工具不是编译器：函数体识别、比较符号与模板尖括号的区分是启发式的，识别错了的变异会成为 build-failed，不影响结论，只浪费时间。

## 变异清扫结果

C2 进行中。

### spot_ledger_projection（已完成）

200 个变异：179 被杀、2 超时（变异使测试挂起，按被检出计）、5 无法编译、14 存活且全部有书面理由、0 未决。第一轮清扫存活 74 个，新增 `native/tests/test_spot_ledger_validation.cpp`（18 个用例）后存活降到 14：

- 事件校验逐字段的两侧边界（时间、trade id、订单 id、side、四个 scale 的 18/19、价格与数量与报价的正负和累计关系、手续费为零时的 scale 与资产、coid/symbol/资产名的字符表与长度、单字符资产名）。
- `ledger_rescale_exact`（缩放溢出的最后一个可行值与第一个不可行值、两个方向、不整除一律拒绝、scale 18/19）、`ledger_checked_add`。
- `check()` 干跑：买卖两侧、base/quote/手续费三条腿各自溢出时返回 ArithmeticOverflow，状态哈希不变（durable store 在写帧之前调用它）。
- 订单与 coid 绑定、订单表（kLedgerMaxOrders）与事件日志（kLedgerMaxEvents）满载时的 CapacityExceeded、资产表满载时只数新资产（含手续费资产与 base 或 quote 相同的情形）。
- 种子：`export_seed` 的时钟与保留期边界、`load_seed` 的每一条拒绝规则与上限、`has_order`/`is_fenced`。
- 事件哈希、状态哈希（含两个围栏）的黄金值：这两个哈希写进 WAL 帧与检查点，改动必须是有意的格式变更。

存活的 14 个：等价变异 10 个，不可达的防御代码 3 个（见 `docs/MUTATION_SWEEP.md` 登记表），1 个只在越界读（未定义行为）时才有可观察差别。

### order_tracker（C3 第一部分，已完成）

200 个变异（全量 417 个，种子 1 抽样）：165 被杀、2 超时（按被检出计）、11 无法编译、22 存活且全部有书面理由、0 未决。第一轮清扫存活 46 个，新增 `native/tests/test_order_tracker_validation.cpp`（7 组用例）后未决存活降为 0：

- `reconcile_backoff_delay_ms` 边界值（`base_interval_ms == 1`、`max_interval_ms == 1`、`backoff_multiplier == 0` 防除零）。
- `OrderTracker::track` 空 COID 拒绝与 `for_each_active_record` 活跃槽过滤。
- `is_legal_ambiguous_target` / `is_legal_query_target`（拒绝非法目标、`CancelRequested -> Expired`）。
- `is_valid_query_result` 数值边界（负均价、零成交量伴非零均价、负 `exchange_order_id` 拒绝与 0 允许）。
- `poll_once` 中 `pending_cancel.present()` 路径（订单号错配退回 `Inconclusive`、`Accepted`/`PartialFill` 重写为 `CancelRequested`、`Filled` 保持终态、`Inconclusive` 不误入）。
- `ReconcileDurablePublisher::next_acked` 重映射帧写入失败、重映射成功但决议帧失败后的重试不双写，以及 `publish_planned` `intended_qty_ticks == 1` 上界拒绝超额成交量。

存活的 22 个：等价变异 20 个、不可达防御代码 1 个（第 718 行）、越界读 UB 1 个（第 335 行，由 ASan 捕获），明细见 `docs/MUTATION_SWEEP.md`。

### binance_private_rest.hpp（C3 第二部分，已完成）

200 个变异（全量 1399 个，种子 1 抽样）：160 被杀、9 无法编译、31 存活且全部有书面理由、0 未决。首轮存活 68 个：把本来就在测这个头的 `test_binance_submit_adapter`、`test_operator_resolution_transport`、`test_rest_account_fetcher`、`test_account_snapshot_boundary` 加进目标集后杀死 49 个（因此首轮目标集不全，这一轮是配置问题而不是测试缺口）；其余补了测试（见 `docs/MUTATION_SWEEP.md`）。

存活的 31 个：等价或不可达 30 个，1 个（第 1714 行 `rtt / 2` 改 `/ 3`）不是已证等价而是不可测：只在时钟偏差落在 recv window 边界 rtt/6 毫秒之内时结论才变，而客户端读真实时钟、没有时钟接缝。这一条留作已知缺口。

### C3 的五个相关头文件（C3 第三部分，已完成）

| 头文件 | 变异 | 杀 | 存活（全有理由） | 无法编译 | 未决 | 首轮存活 |
|---|---|---|---|---|---|---|
| `rest_account_fetcher.hpp` | 4 | 3 | 0 | 1 | 0 | 1 |
| `binance_submit_adapter.hpp` | 17 | 17 | 0 | 0 | 0 | 3 |
| `binance_signer.hpp` | 73 | 41 | 31 | 1 | 0 | 34 |
| `binance_query_signing.hpp` | 129 | 114 | 14 | 1 | 0 | 29 |
| `binance_environment.hpp` | 63 | 56 | 6 | 1 | 0 | 10 |

全部是全量扫描（没有抽样）。生产代码零改动。理由明细见 `docs/MUTATION_SWEEP.md`；有两类要单独记一笔，因为它们不是已证等价：

- `binance_signer.hpp` 的 OpenSSL 1.1 旧分支（9 条）与 OpenSSL 内部失败分支（5 条）：本构建与 CI 都是 OpenSSL 3，旧分支不被编译；失败分支没有注入接缝。两类都登记为不可测。
- `binance_query_signing.hpp` 第 128、134 行：只在越界读写（未定义行为）时才有区别，断言看不见。

## 待 Owner 决定

暂无（上面的两条观察只是记录）。
