# LEDGER-01 崩溃恢复 × 随机事件序列：性质测试进度

目标：为 durable spot ledger 及其周边写一套"崩溃恢复 × 随机事件序列"的性质测试矩阵，并跑到零违例。全程离线、确定性，不使用任何凭据、不连交易所。
本文件随每个 PR 更新；上下文被压缩后先读它再继续。

## 里程碑

| 里程碑 | 内容 | 状态 | PR |
|---|---|---|---|
| M1 | 参考模型 + 事件生成器 + 单次崩溃矩阵（8 个崩溃状态 × 6 种写操作），不变量 I1 I2 I3 | 已合并（2026-12-14） | [#383](https://github.com/EypeZeo/hengyuan_v2/pull/383) |
| M2 | 随机序列 + 多次崩溃 + 撕裂尾部 + recover() 幂等 + 浸泡入口 | 已合并（2026-12-15） | [#384](https://github.com/EypeZeo/hengyuan_v2/pull/384) |
| M3 | 纪元切换（会话内与启动时）与崩溃的组合，不变量 I4 | 已合并（2026-12-15） | [#385](https://github.com/EypeZeo/hengyuan_v2/pull/385) |
| M4 | feeder 与 gate 层（经 drain_user_data_events 的真实 drain 路径），不变量 I5 I6 | 已提交，等 CI 与合并 | [#388](https://github.com/EypeZeo/hengyuan_v2/pull/388) |
| M5 | 浸泡：address / none / thread 层，累计不少于 1,000,000 条随机序列，零违例 | 已完成（2026-12-17，累计 1,012,000 条，零违例）；thread 档不适用 | 本 PR |

## 不变量清单与依据

只列规格或代码已经明确保证的行为；没有依据的不写，写进"待 Owner 决定"。

| 编号 | 不变量 | 依据 | 状态 |
|---|---|---|---|
| I1 | 任意崩溃点之后 recover()，每个资产的余额、已入账订单的累计进度、事件数、WAL 序号都等于模型认定的"已持久"集合；连续两次 recover() 结果相同；epoch 0 的 `state_hash()` 等于对同一批事件做纯重放得到的值 | `durable_spot_ledger.hpp` 文件头（检查点只有在重放到其序号能复现状态哈希时才被接受；撕裂的尾部在投影前丢弃）；`recover()` | M1 已测 |
| I2 | 同一笔成交再投递是空操作（AlreadyApplied）；累计量缺口、同 trade id 内容冲突、已关闭订单的再投递一律拒绝（Rejected），从不入账第二次 | `spot_ledger_projection.hpp` 文件头（"Replaying the same event is a no-op; reusing a trade id with different content is a conflict. Missing earlier fills and late out-of-order fills fail closed."）；`check()`；`RetiredOrder` 的围栏语义 | M1 已测 |
| I3 | 崩溃点 BeforeWalAppend 之后该成交不存在；其后四个崩溃点（帧已 fsync）之后该成交存在且仅一次；WAL 序号与事件数一致、无空洞；恢复后能接收下一笔成交 | `append_execution()` 的执行顺序（先 fsync 帧，其后才有 take_crash）；`test_spot_ledger_projection.cpp: EveryPostWriteCrashPointReplaysExactlyOnce` 的单点版本 | M1 已测（逐点精确断言） |
| I4 | 纪元切换：BeforeSeedCommit 崩溃后恢复的是完整的旧纪元；AfterSeedCommit 崩溃后恢复的是新纪元，余额跨纪元守恒，活跃订单保留进度，其余订单被围栏 | `rotate_epoch()` 注释（提交点是下一纪元种子的原子写；其后失败由 recover() 完成切换） | M1 测单次；M3 测组合（已测） |
| I5 | feeder：每个 TRADE 报告恰好落在一个计数里（posted、already_applied、not_converted、rejected、unconfirmed、retired_refused，`trades_seen` 等于它们之和）；无法转换、被投影拒绝、未确认的成交让 clean() 为 false，未确认或 store 不在 Ready 让 healthy() 为 false；上下文装不下记一次 context_dropped 并让 clean() 为 false；终态报告关闭订单，evict_closed() 只放走已关闭、不在 live、账本不持有的订单 | `spot_ledger_feeder.hpp` 文件头（"every counter that is not 'posted' or 'already applied' is an anomaly the operator must be able to see ... Nothing is retried or guessed"）；`on_report()`、`retain()`、`evict_closed()` 的注释；`drain_user_data_events()` 在一切过滤之前调用 tap | M4 已测 |
| I6 | reconcile gate：只有逐资产与"开户快照 + 账本"相差不超过一个 tick 的比较才让它 Verified，有差异的比较一律 Blocked；比开户之后账本最近一次变化更早取的快照不比较（记一次推迟），变化超过 `kReconcileMaxDeferMs` 无快照回答则关闭；账本不健康立即关闭；账本从不被快照或订单侧证据改写 | `spot_ledger_reconcile_gate.hpp` 文件头（"The ledger is never touched ... Fail closed ... A snapshot is compared only if its fetch began after the ledger last changed"） | M4 已测 |

## 崩溃点 × 写操作矩阵（M1）

格内：**R** = 该操作会走到这个崩溃点（预期 CrashInjected，恢复后核对模型）；**U** = 走不到（预期操作与无崩溃时完全一样，装着的崩溃点不得改变它）。

| 崩溃点 \ 操作 | append 新订单 | append 已有订单的后续成交 | 再投递 | 缺口/冲突被拒 | 记录开户快照 | rotate_epoch |
|---|---|---|---|---|---|---|
| None（对照） | 无崩溃 | 无崩溃 | 无崩溃 | 无崩溃 | 无崩溃 | 无崩溃 |
| BeforeWalAppend | R | R | U | U | U | U |
| AfterWalAppendBeforeTip | R | R | U | U | U | U |
| AfterWalTipBeforeProjection | R | R | U | U | U | U |
| AfterProjectionBeforeCheckpoint | R | R | U | U | U | U |
| AfterCheckpoint | R | R | U | U | U | U |
| BeforeSeedCommit | U | U | U | U | U | R |
| AfterSeedCommit | U | U | U | U | U | R |

每个格子在种子生成的历史之上运行：1 到 12 笔成交，最多 10 个订单，三个品种（三种量/价/计价精度，其中两个依赖精确换算），手续费分别为无、BNB、基础资产、计价资产。每个格子之后做：崩溃（或不崩溃）→ 丢弃 store → 新 store 恢复 → 与模型逐项核对 → 再恢复一次 → 再投递崩溃的那笔、再投递三笔旧报告、再来一笔新成交 → 重启核对。

## 已知局限（没有覆盖，原因）

- `WriteUnconfirmed`（fsync 或写失败）路径：需要可注入故障的文件层，目前代码里没有；不自己发明。
- 磁盘文件被篡改（MAC、检查点哈希）：属于篡改检测，不是崩溃恢复；`test_spot_ledger_epoch.cpp` 和 `test_spot_ledger_projection.cpp` 已有单点用例。
- M4 的 feeder 测试里崩溃的追加不构造撕裂尾部（那是 M2 的内容）：崩溃后必有重启，新 feeder 的计数从零开始，崩溃的成交再投递一次。
- 撕裂的尾部由 M2 覆盖：在 AfterWalAppendBeforeTip 崩溃后，把当前纪元 WAL 的末帧截去 1..277 字节（等价于写帧中途崩溃）；恢复必须丢弃这些字节（`recovered_torn_bytes()` 等于残留字节数）、该成交不持久、再投递恰好入账一次。其余崩溃点的撕裂不单独构造，因为帧在这些点之前已 fsync。

## M1 验证记录

MSVC 构建零警告，1 个测试 144 个格子约 7 秒；远程 Linux（GCC-14）`none` 4.3 秒、`asan-lean` 6.8 秒，均通过；本地 WSL2 构建连续两次失败（被中断、进程消失），按规则改用远程验证机，未再重试。13 个变异（见 PR 正文）全部使新测试失败。

## M2 验证记录

`test_spot_ledger_property_sequences.cpp`：每条序列约 40 步（`HY_PROP_STEPS`），步骤按权重随机：新订单或已有订单的后续成交、再投递、缺口成交（被拒）、普通重启、纪元切换（随机保留一部分活跃订单）、在随机追加崩溃点崩溃（含撕裂尾部）。每次重启与模型逐项核对，随后再投递崩溃的那笔成交、随机再重启一次核对幂等；序列结束时把所有出现过的成交再投递一遍并最后重启一次。默认 12 条序列（`HY_PROP_SEEDS` 每单位 4 条）。测试自带覆盖计数，默认规模下每类步骤和每个崩溃点都必须至少出现一次，否则失败。MSVC 零警告，默认规模约 3.7 秒，覆盖：appends=241、再投递空操作/被拒=31/17、缺口=19、普通重启=33、二次重启=65、切换=20、撕裂尾部=13、崩溃成交丢失/保留=33/84，五个崩溃点各 19..32 次。5 个变异（尾部字节数不上报、不截断撕裂尾部、围栏失效、切换不围栏、切换不保留活跃进度）全部使新测试失败。

## M3 验证记录

`test_spot_ledger_property_epochs.cpp`：与 M2 同类的随机序列（默认 12 条、每条 50 步，`HY_PROP_STEPS` 可调），但偏重纪元边界。步骤：干净切换、在种子提交前崩溃（恢复后仍是完整的旧纪元，同一切换再试成功）、在种子提交后崩溃（恢复完成切换，新纪元事件数为 0，再切换被拒为 EmptyEpoch，可再恢复一次）、重启后立刻切换（启动时切换）、空纪元上的切换（必须 EmptyEpoch 且状态不变）、以及新纪元里的追加崩溃与撕裂尾部。模型认定：余额跨纪元守恒，活跃订单保留进度，其余订单被围栏，新纪元事件从零计。已关闭纪元的 WAL 字节在关闭时捕获（一半的切换在切换前先释放 store 读取，另一半在切换后读取，因为 Windows 不允许读取 store 正在打开的文件），序列中和结束时必须逐字节不变。MSVC 零警告，默认规模约 10 秒；覆盖计数（默认规模）：干净切换 69、种子前崩溃 21、种子后崩溃 27、启动切换 19、空纪元被拒 97、纪元号最高 13、新纪元内追加 214、新纪元内撕裂尾部 10、已关闭纪元检查 2971 次，任一类为 0 时测试自身失败。5 个变异（recover 只认到纪元 1、空纪元可切换、新纪元帧链从零开始、种子丢掉围栏、切换时截断已关闭纪元的末帧）全部使新测试失败。

限制：围栏保留期（7 天）不在序列里推进时间，已由 `test_spot_ledger_epoch.cpp` 单点覆盖；`recover()` 本身不能被注入崩溃。

## M4 验证记录

两个测试文件、三类性质，全部经真实的 `drain_user_data_events()`（tap 在一切过滤之前）与 `SpotLedgerFeeder`、`SpotLedgerReconcileGate`：

- `test_spot_ledger_property_feeder.cpp`（报告流）：随机批次，每批 1 到 6 条报告：下一笔有效成交、已入账成交的再投递、有缺口的成交、没人登记的订单、数字读不出、side 与订单矛盾、不是成交的报告（NEW、trade id -1），以及在随机追加崩溃点崩溃的成交（之后进程重启：新 store 恢复、新 feeder 计数归零，崩溃的成交再投递恰好入账一次或认作已入账）。每次 drain 之后 feeder 的每个计数器逐项等于模型，`trades_seen` 等于各桶之和，`clean()`/`healthy()`/`last_*_failure` 等于模型，账本与模型逐项一致（Rig::matches()）。
- 同一文件（表的性质）：随机登记订单、成交、撤单、再投递、订单离开 live（不论是否已被终态报告关闭）、`evict_closed()`；模型维护"live 登记了/feeder 保留了/已关闭"三个集合和 `context_dropped`，核对 `retained()`、`may_still_fill()`、`open_orders()`、`closed_untracked()`，以及 `evict_closed()` 恰好释放哪些。另有一个直接用例：未恢复的 store 上 `healthy()` 为 false，恢复后为 true。
- `test_spot_ledger_property_gate.cpp`（gate）：随机交错：账本入账成交、交易所余额漂移（存款、取款、漏掉的成交，有时被解释清）、一个 tick 的舍入噪声、时钟跳变（有时超过 30 秒）、快照取样、update()（给或不给快照，健康或不健康）。不带 order side 时整个状态机（状态、原因、返回值、比较与推迟计数）与按文件头规则写的模型逐步一致；带随机 order side 证据时，比较的结论仍与模型一致，差异的原因只能是文件头列的三种之一，且永不 Verified。两种情形下每次 update() 前后账本的 WAL 序号、事件数、状态哈希都不变，并与模型逐项核对。
- MSVC 零警告。默认规模：feeder 12 条序列（posted 582、已入账 137、未知订单 106、数字读不出 120、side 矛盾 69、被拒 113、非成交 143、未确认 50、重启 91、多条批 319、终态 58），表 6 条序列（posted 438、已入账 151、未转换 34、context_dropped 126、撤单 106、evict 12），gate 每种 12 条序列（比较一致 29/15、有差异 183/207、一 tick 噪声 376/369、推迟 288/277、同戳跳过 141/149、不健康 68/63、无快照 99/109、快照落后于账本 113、order side 询问 207、阻塞后重开 8/2）；任一类为 0 时测试自身失败。
- 变异（改被测头文件，新测试必须失败）：feeder 16 个、gate 11 个、reconciler 4 个，共 31 个，29 个被捕获（清单见 PR 正文）。2 个存活，都不是缺口：
  1. `healthy()` 不看 `unconfirmed`：等价。每一个可达的"未确认"结果（CrashInjected、CapacityExceeded、Corrupt、WriteUnconfirmed）都让 store 不在 Ready，所以 `unconfirmed==0` 这一项与 store 状态项互为冗余，除非有可注入故障的文件层，否则无法让二者分开（见已知局限的 WriteUnconfirmed）。`healthy()` 不看 store 状态的变异则被直接用例捕获。
  2. gate 的 `block_on_difference()` 里 `steady_now_ms - lag_since_ms_ > kReconcileMaxDeferMs` 的升级分支：死代码。该分支只在 reason 已是 LedgerBehindOrders 时才可能为真，而 `step()` 开头（第 169 行）已经在同一次调用里把它升级成 FillNotDelivered，随后 `reason_ == FillNotDelivered` 直接返回；其余情形下 `lag_since_ms_` 刚被置成当前时刻。生产代码不动，记在这里。

## 发现

M1、M2、M3、M4 暂无缺陷。

## 浸泡结果

M5 在远程验证机（GCC 14，2 核）上跑完，四个属性测试（`test_spot_ledger_property_sequences`、`_epochs`、`_feeder`、`_gate`）按块运行，每块用不同的起始种子，种子区间互不重叠。一个 `HY_PROP_SEEDS` 单位是 22 条序列，数字取自测试自己打印的 `sequences=`。账本的文件放在 tmpfs 上（fsync 在内存里完成，这是能跑到百万级的原因）。

| 档 | 构建 | 序列数 | 块数 | 起始种子区间 | 失败 |
|---|---|---|---|---|---|
| none | GCC 14 Release，无 sanitizer | 704,000 | 64 | 2,000,000 – 2,252,000（每块 +4,000） | 0 |
| address | GCC 14 RelWithDebInfo，ASan + UBSan，`detect_leaks=1`、`detect_stack_use_after_return=1`、`halt_on_error=1` | 308,000 | 28 | 10,000,000 起（每块 +4,000） | 0 |
| 合计 | | 1,012,000 | | | 0 |

分测试：none 档 sequences 128,000、epochs 128,000、feeder 192,000、gate 256,000；address 档 sequences 56,000、epochs 56,000、feeder 84,000、gate 112,000。每块每个测试的退出码都是 0，没有任何违例，没有保存任何失败日志。

偏差和没做的事：

- **thread 档不适用，没有跑。** 四个属性测试是单线程的，没有共享状态；CLAUDE.md 要求的"两个 `tsan_control_*` 负对照必须仍然失败"属于改动并发代码时的验证，本任务没有改并发代码，也没有改任何生产代码。
- **没有跑完整的 `wsl_verify.sh all`。** 本机 WSL2 连续两次失败，按 CLAUDE.md 改用远程验证机；该机器上跑的是上面两档。完整矩阵（含 TSan 与 arm64 弱内存序）由 CI 在 PR 上跑。
- address 档用 `HY_SANITIZER=address`（ASan + UBSan）、RelWithDebInfo，编译选项 `-O2 -DNDEBUG`；none 档是 Release。

## 待 Owner 决定

暂无。

## 复现方法

测试失败时会打印 `seed=… point=… op=…` 和每一步的结果。`HY_PROP_SEEDS`（M1：每个格子的种子数，默认 3；M2：每单位 4 条序列，默认 3 即 12 条）、`HY_PROP_STEPS`（M2 每条序列步数，默认 40）与 `HY_PROP_SEED_BASE`（起始种子，默认 0）放大规模；CI 只跑默认值。

```powershell
$env:HY_PROP_SEEDS = "200"; $env:HY_PROP_SEED_BASE = "0"
ctest -C Release -R LedgerPropertyTest --output-on-failure
```
