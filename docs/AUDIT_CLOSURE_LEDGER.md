# 审计缺陷与故障用例关闭清单（GATE-01）

<!-- ledger-meta baseline=f5ce782 -->
<!-- ledger-meta fi_baseline=6cb56bd -->
<!-- ledger-meta adjudicated=2026-10-07 -->

**范围**：批 1——蓝图 `4.2` 的 17 项上游审计缺陷与 `4.3` 的 9 项补充审计（共 26 项）；`4.4` 的 5 项暂缓台账是其中 P2-006、P2-007、P2-008、P3-001、P3-002 的解冻条件视图，随来源项裁定。批 2——蓝图第 7 卷的 45 条故障用例。批 3——蓝图 v2.8.0 新增的 12 条故障用例（FI-046 至 FI-057）。
**基线**：批 1 为主干 `f5ce782`（2026-10-07），批 2 为主干 `6cb56bd`（2026-10-08），批 3 为主干 `58b60d0`（2026-10-22）。
**权威性**：本文件是蓝图 `4.2`、`4.3`、`4.4` 状态词的逐项复验记录。蓝图表中的状态词、BKL 台账状态与 FI 状态必须与本文件一致，由 `tools/closure_ledger_check.py` 机械核对；二者不一致时先改本文件的证据，再改蓝图。

核对命令（Windows PowerShell 与 bash 均可）：

```bash
python tools/closure_ledger_check.py
python tools/closure_ledger_check.py --online
python tools/closure_ledger_check.py --self-test
```

## v2.9.0 合同复核补记（2026-10-23）

文档复核基点 `72a3f18`。蓝图本次修订不改变本清单的任何缺陷/FI 状态、门禁标签、验证级别或既有证据；设计确认不等于实施关闭。FI 注册表仍为 57 条，适用项仍须逐项验证，不先过滤缺失实现。

- FI-050：归因改为证据与可能原因集，允许共同原因/未定因；正常期验收使用预注册误报预算及区间，不承诺真实市场零误报。实现仍未开工。
- FI-051：时间屏障依据可交易净优势衰减和独立硬上限，不以信号自相关半衰期直接替代；退出未知保护不变。
- FI-055/056：S5/S6 已实现发送前最终授权和 `NeverSent` 持久关闭。FI-055 的真实进程延迟注入须覆盖完整的日志、anchor 与目录同步。FI-056 已覆盖运行期孤儿计数、分级告警、原始日志段归档和 S7 离线迁移恢复。源段压实、多代归档以及目标主机中断验证仍待完成。
- FI-046/047/048/049/054 及相关回归的细分故障与预算条件见蓝图 F.9。自动围栏和有限自动恢复、R2/180 天保留均未实现；不提高 ImplPathStatus，也不豁免首笔实盘之前的恢复、监控和 Owner 授权。
- 2026-10-25（Q23 切片 1）：FI-055/056 里 NotSent 的语义已冻结于 `docs/NOTSENT_CLOSURE_DESIGN.md`，协议有模型 `formal/notsent_closure.tla`（模型层：设计配置无反例，8 个开关各有必败配置）。两条用例的状态、门禁结论与证据不变：模型不证明实现，实现、迁移与负控仍未做。
- 2026-11-12（Q23 切片 S2/S3，PR #250，`979a94b`）：NotSent 的**读者侧**已落地（事件 `OrderNeverSent` = 23、状态 `NeverSent` = 12、codec 的 v6 合法集合、`never_sent_rules.hpp`、恢复表 §4.6）。FI-055/056 的状态、门禁结论与证据不变：读者不是写者，发送路径上还没有任何代码写这个帧；写者（S4 至 S6）、迁移（S7）与负控的实现侧用例仍未做。
- 2026-11-13（Q23 切片 S4，PR #252，`5bbbf43`）：NotSent 的**写入口**已落地（`append_never_sent()`、默认关闭的构造开关 `NeverSentWrites`）。FI-055/056 的状态、门禁结论与证据不变：写入口没有调用者，发送路径上还没有任何代码写这个帧；调用者（S5、S6）、迁移（S7）与负控的实现侧用例仍未做。
- 2026-11-15（Q23 S5/S6，PR #254）合入发送前最终授权与两类 `NeverSent` 本地拒绝。FI-055 的测试覆盖授权撤销、熔断后持久关闭和时限边界。FI-056 的测试覆盖本地拒绝、活动日志容量和重启后的孤儿预算。两项的实现覆盖均为 `PARTIAL`，完整故障场景均为 `NOT_RUN`，`PRE_D3` 仍为 `BLOCKED`。[ASan/UBSan、TSan 与 ARM64 运行记录](https://github.com/EypeZeo/hengyuan_v2/actions/runs/43611195442)
- 2026-10-25（D5）：被困订单的出口（L-46）有了设计与模型（`docs/OPERATOR_RESOLUTION_DESIGN.md`、`formal/operator_resolution.tla`），与 FI-002、FI-003、FI-009、FI-011、FI-043 的状态与证据无关，一律不变；实现 R1（恢复读者）已于 2026-10-25 合入（PR #203，`a4372ba`），R2（证据原语）已于 2026-10-26 合入（PR #205，`99d8cb4`），R3-0（工具的持久层数据源）已于 2026-10-27 合入（PR #207，`f7b964c`），R3a（工具的流程：端口、确认短语与读行器、证据文件、`resolve_order()`，对着回环假交易所）已于 2026-10-29 合入（PR #210，`7b66a62`），R3b-1（离线工具的真实交易所读：客户端的原样回传 GET、`BinanceExchangeReadPort` 与配速 / 限流闩、账户 UID 与密钥所属账户的核对）已于 2026-10-30 合入（PR #212，`f06a3a2`），R3b-2（离线工具的命令行 `hy_operator_resolve`：严格的参数文法、`--list`、KEK 文件与密钥文件、只读专用凭据、终端适配器与证据目录、退出码）已于 2026-10-31 合入（PR #214，`bdaece6`），R3b-3（L-50 的附加防线：一个品种名只对不早于日志首次给出它的时刻发送的订单有效）已于 2026-10-31 合入（PR #216，`8b8ad5f`），R4（迟到成交告警：对已被操作员结清的订单，交易所一开口（该 COID 的任何执行报告）就熔断并写审计）已于 2026-10-31 合入（PR #218，`df9b363`），R5（存储的环境与账户绑定：日志记下它属于哪个交易所环境、哪个账户，离线工具据此核对）已于 2026-11-01 合入（PR #220，`3363115`），R6 的第一步（只读 Testnet 探针 `tools/r6_testnet_probe.py`：账户 `uid` 是否存在、不存在订单的真实应答、三个读端点是否可读；Owner 在 Testnet 上运行并贴回结果）已于 2026-11-01 合入（PR #221，`0ef2b4e`），都不改变上述任何一项的状态与证据，R6 的其余部分（运行手册、崩溃窗口演练、读延迟 L 的测量）未开始。
- 2026-11-02（私网流迁移 M4）：用户数据流排空（审计 P1-002 的路径 ③）先落持久帧、再折进 `PositionTruth`（PR #224，`9675b6c`）。P1-002 的 `code` 段由 MISSING 改为 PRESENT（判断：持久出口已在代码里，未接发布者时的内存优先由守卫钉住并随 M5 删除；若认为这仍算缺口，改回 MISSING 即可），状态仍为 PARTIAL——`runtime` 与 `budget` 两段仍缺（没有进程运行这条排空，同步 fsync 的时延没有测量）；FI-031 的备注随之更新，状态与结果不变。其余条目的状态与证据不变。
- 2026-11-05（私网流迁移 M5a）：账户刷新通道、真实取账户端口与私网流流水线接线完成（PR #228，`2777c27`；PR #229，`bdbd96b`）。没有任何进程创建流水线，所以 P1-002 与各 FI 条目的状态、结果与证据均不变——P1-002 的 `runtime` 与 `budget` 两段仍缺；新的缺口 L-53（独立对账线程的凭据与限流）登记在蓝图附录 D。
- 2026-11-05（私网流迁移 M5b-1）：预检线束迁到私网流流水线（PR #231，`dd333c3`），是**第一个创建流水线的进程**：启动恢复状态机、重连屏障与清扫、账户通道、存储绑定和持久排空在这个冷启动线束里被真正运行。它的存储是每次运行新建的临时存储（固定测试密钥，永远没有上一次运行的订单），线束自述“不是恢复路径”，也还没有对交易所运行过（Owner 的 Testnet 联调手册：`docs/PRIVATE_STREAM_JOINT_RUN.md`）。因此 P1-002 与 FI-001/002/003/004/009/011/020/022/031/043 里 “没有任何 `native/src/*.cpp` 提到 StartupRecovery / SweepJob” 的 `absent:` 断言被推翻（这正是它们存在的目的）：还有别的“尚未”断言的条目直接删去这一条（P1-002、FI-001/002/003/009/011/020/043），只剩它一条的（FI-004、FI-022、FI-031）改成 `open:` 钉住线束的存储是临时存储——它变成持久存储的那天断言失败，迫使这些条目前移；备注里 “未接入任何程序” 的句子改写成 “只有预检线束运行，临时存储，未对交易所运行”。**所有条目的状态、结果与门禁结论不变**：没有运行日志，没有强杀重启，没有对真实端点的验证，`runtime` 段仍缺。
- 2026-11-07（预检线束的 Testnet 联调通过）：Owner 在自己的机器上用自己的 Testnet 密钥运行预检线束，`joint-run criteria` 四项全 yes（`all_met=yes`）——这是**第一次对真实交易所的证据**：签名订阅被接受、`session.subscriptions` 恰好列出那一个订阅（蓝图 L-39 在 Testnet 上的答案）、屏障对账一次（清扫 1 次，空的临时存储、没有订单）、账户由清扫刷新、启动恢复 Ready、订单路径走到 `OperatorNotConfirmed`；联调里修了两个问题（PR #233 账户资产范围，`657a072`；PR #234 探针按最小名义金额定量，`7b221ca`）。下面各条里 “没有对交易所运行过” 的说法，对预检线束自此应读作 “只对 Testnet 运行过一次完整的启动（空的临时存储、没有订单、没有强杀重启、没有重连）”，对生产进程仍然成立。**所有条目的状态、结果与门禁结论不变**：`runtime` 段仍缺（没有持久存储上的运行日志、没有强杀重启、没有订单与成交），FI-057 仍为 PARTIAL（`CAPABILITY_UNSUPPORTED` 分类与降级状态仍不存在，生产端点没有证据）。
- 2026-12-26（订单提交路径的进程崩溃恢复测试）：`order_submit_crash_probe` 与 9 个 `OrderSubmitCrash*` ctest 用例在提交与对账终态前后以 `std::_Exit` 退出进程，再由新进程在同一持久存储上恢复；提交与查询端口是本地伪端口。FI-002、FI-003 由 `NOT_TESTABLE_YET` 改判 `PARTIAL`；FI-001、FI-031、FI-058 状态不变、补证据；五条的 `result`、`gate_result` 不变。进程退出不是外部强杀（`SIGKILL`），更不是断电。
- 2026-12-27（429/418 冻结跨重启）：`--scope-run` 与 `--cancel-only` 把冻结写进存储的控制面日志，下一次启动先服完剩余等待再签名；7 个 `RateFreeze*` ctest 场景用真实客户端、本地 TLS 服务器与 `std::_Exit` 验证。FI-012、FI-013 仍为 `PARTIAL`，`result`、`gate_result` 不变，补证据并改写仍缺的部分。没有对真实端点验证。
- 2026-12-27（永久 418 冻结的操作员解除）：离线工具 `hy_freeze_clear` 凭 Owner 对明文请求的签名写入一条 `FreezeClear{OperatorAuthorized}`；控制面日志在追加与恢复时都拒绝不合法的解除。FI-013 仍为 `PARTIAL`，`result`、`gate_result` 不变，补证据并改写仍缺的部分；FI-012 不变（带等待的冻结不能由操作员解除）。只有临时密钥、本地存储与本地 TLS 服务器的证据，没有经历过真实封禁。
- 2026-12-28（离线工具的 429/418 冻结）：`hy_operator_resolve` 结清订单前恢复控制面日志里的冻结，并把自己收到的写回同一份日志；6 个 `RateFreezeOperatorTool*` ctest 场景用工具的真实流程、真实客户端、本地 TLS 服务器与进程退出验证。FI-012、FI-013 仍为 `PARTIAL`，`result`、`gate_result` 不变，补证据并改写仍缺的部分。没有对真实端点验证。
- 2026-12-29（标的编号的跨重启核对）：`--scope-run` 与 `--cancel-only` 的首次刷新按控制面日志记录的 `symbol_id` → 名字核对，改名、缺号或日志自相矛盾即拒绝启动。FI-039 仍为 `PARTIAL`，`result`、`gate_result` 不变，补证据并改写仍缺的部分。
- 2026-12-31（外部强杀测试的主干运行记录）：FI-001、FI-002、FI-003 补引主干 CI Native 运行 53117597231；判定不变，仍为 `PARTIAL`。
- 2026-12-31（下单过程的外部强杀测试）：`OrderSubmitForcedKill` 每次运行从外部强杀连续下单的子进程 8 次，再由新进程核对持久日志。FI-001、FI-002、FI-003 仍为 `PARTIAL`，`result`、`gate_result` 不变，补证据并改写仍缺的部分。没有断电测试，没有对真实端点验证。
- 2026-12-31（下单得不到可用回复的端到端测试）：11 个 `SubmitFaultRepliesWire` 用例在本地 TLS 交易所上覆盖 5xx、`-1007`、读超时与连接中断。FI-006、FI-007 仍为 `PARTIAL`，`result`、`gate_result` 不变，补证据。没有对真实端点验证。
- 2026-12-31（用户数据流回报路径的崩溃注入）：5 个 `OrderStreamCrash*` ctest 场景在回报帧前后以 `std::_Exit` 退出进程，再由新进程恢复。FI-031 仍为 `PARTIAL`，`result`、`gate_result` 不变，补证据。回报事件是本地构造的，没有对真实端点验证。
- 2026-12-31（闸门判定表触发范围）：FI-041 改判 `IMPLEMENTED`、`PASS`，门禁通过；依据是 PR #440 与主干 CI Python 运行 53098838499。
- 2026-12-29（等待时长的记录与解除）：没有交易所时间的冻结在一个进程内等满后写入 `FreezeWaitSatisfied`，没有截止时刻的随即写 `FreezeClear{ConservativeWaitCompleted}`；控制面日志在追加与恢复时都拒绝不合法的证据，时间由写入进程的单调时钟量。FI-012、FI-013 仍为 `PARTIAL`，`result`、`gate_result` 不变；FI-012 补证据并改写说明。没有对真实端点验证。

本次只同步合同说明；本表与蓝图状态一致性仍由下列核对工具验证，不能用文档合并关闭未执行的故障用例。

## 1 裁定规则

### 1.1 状态词与六段证据链

状态词沿用蓝图 `4.1.1`（`REMEDIATING`、`DEFERRED`、`PARTIAL`、`CLOSED`），六段证据链沿用 `4.1.2`：Code → Contract → Fault → Test → Runtime → Budget。每一段只有三种判定：

| 判定 | 含义 |
| :---: | :--- |
| `PRESENT` | 该段证据完整成立，且全部引用可被机械核对 |
| `NA` | 该缺陷的修复不经过这一段所指的路径；必须写明理由，且只有下表允许的类别才可使用 |
| `MISSING` | 证据不完整或不存在；必须写明缺的是什么。部分满足也记 `MISSING`，已有的部分以引用列出 |

规则：**`CLOSED` 当且仅当六段均无 `MISSING`**，工具双向核对——缺段的不得标 `CLOSED`，六段齐全的不得停在未关闭。`CLOSED` 必须引用至少一个已合并 PR，且不得再带“缺陷仍在”的引用；未关闭的项必须带至少一个“缺陷仍在”的引用（`open:` 或 `absent:`），修复落地删掉对应符号的那天，核对就会失败，迫使本文件与蓝图同步前移。

### 1.2 缺陷类别与可使用 `NA` 的段

| 类别 | 含义 | 可 `NA` 的段 | Runtime 段凭据 |
| :---: | :--- | :--- | :--- |
| `live` | 触及外部 I/O、时钟、崩溃恢复或资金路径 | 无 | 须有真实、测试网或崩溃恢复运行日志（`log:` 引用） |
| `lib` | 纯库逻辑，行为由确定性测试完全覆盖 | Budget | 一次真实成功的 CI run（`run:` 引用） |
| `type` | 靠类型或编译期封闭 | Fault、Runtime、Budget | 无要求 |
| `build` | 构建与 CI 配置 | Fault、Budget | 一次真实成功的 CI run（`run:` 引用） |
| `doc` | 纯文档或纯文本配置，无执行路径 | Fault、Test、Runtime、Budget | 无要求 |

Code 与 Contract 两段永不可 `NA`。仓库至今没有任何真实或测试网运行日志（`CLAUDE.md` 的“当前诚实状态”），所以 `live` 类缺陷现阶段不可能被关闭——这是规则的结果，不是对个别项的判断。

### 1.3 Fault 段的分级（待 Owner 确认的解释）

`4.1.2` 要求 Fault 段记录故障注入用例及其执行结果。较早关闭的 SUPP 缺陷没有对应的 FI 编号，因此这里使用以下两种分级。

- `PRESENT:FI` 要求所引用的每条 FI 用例均为 `IMPLEMENTED`，且 `result` 和 `gate_result` 均为 `PASS`。每条用例须包含格式有效的 `run:` 引用。CI 运行的实际结果由 `--online` 检查。
- `PRESENT:UT`——没有 FI 编号可引时，引用一个**命名的 L0 负向测试**，它把缺陷条件注入进去并断言被拒；本仓库自己的 FI 用例也把 L0 单元测试当证据产物（FI-032、FI-037）。
- 这是对 `4.1.2` 的一个解释，不是修改；它由 Owner 在合并本 PR 时确认。若要求只认 FI 编号，用 `--strict-fault` 运行核对工具，会列出全部依赖 `UT` 级证据的项，这些项随之降为 `PARTIAL`。

### 1.4 门禁结果

`CLOSED` → `CLEARED`；`DEFERRED` → `DEFERRED`（带解冻条件的显式暂缓，不阻塞其门禁）；`REMEDIATING` 与 `PARTIAL` → `BLOCKED`。

### 1.5 故障用例（第 7 卷）的裁定规则

故障用例本身就是 `4.1.2` 里的 Fault 段，所以不再套六段判定，而按蓝图 `7.1` 的门禁准则逐条裁定“实装路径存在、验证级别满足、执行结果为通过”三件事：

| 字段 | 取值与规则 |
| :--- | :--- |
| `status` | `NOT_TESTABLE_YET` 表示缺少可执行的注入手段或被测实现。`PARTIAL` 表示至少有一项单测直接验证了用例的一部分不变量。`IMPLEMENTED` 表示被测路径已实现，验证级别满足要求并有成功运行记录。 |
| `result` | `NOT_RUN`、`PASS`、`FAIL`；`PASS` 只允许配 `IMPLEMENTED` |
| `gate_result` | `PASS` 当且仅当 `status` 为 `IMPLEMENTED`、`result` 为 `PASS` 且引用了真实成功的 `run:`；其余一律 `BLOCKED`（`7.1`：`PARTIAL`、缺失或未执行直接阻塞） |
| `open` | 未 `IMPLEMENTED` 的用例必须带至少一个可失败的“尚未”断言（`open:`、`absent:`、`nofile:`、`countN:`），实现落地的那天它会失败，迫使状态前移 |
| `refs` | `PARTIAL` 必须引用已经存在的东西（`test:`、`code:` 等）；`NOT_TESTABLE_YET` 可以为空 |
| `gate_tag`、`level`、`baseline` | 必须与蓝图 `7.2` 至 `7.4` 里该行的所在节、验证级别、基线列逐项相同；`baseline` 是复验该行所依据的主干提交 |

判为 `PARTIAL` 的标准是**有单测直接断言了该用例要保证的结果的一部分**；只是周边机制存在（例如只有常量或数据结构的预留）不够。

### 1.6 引用记法

引用以 `种类:路径#内容` 书写，由工具逐条解析。符号引用按整词匹配，`A::B` 要求 B 出现在 A 之后；带引号的内容按字面匹配。

`open` 字段记录尚未完成的条件。`absent:`、`nofile:` 和 `countN:` 用于核对已实现的行为时，写在 `refs` 或对应的 `seg.*` 中。

| 引用 | 含义 | 核对 |
| :--- | :--- | :--- |
| `code:` `test:` | 现行代码符号、测试用例 | 文件存在，符号存在 |
| `open:` | 缺陷位置，声明“仍在” | 文件存在，内容仍在；消失即失败 |
| `absent:` | 声明“不存在”的东西（路径可用通配符） | 内容不得出现 |
| `nofile:` | 声明没有任何文件匹配这个路径或通配符 | 匹配到文件即失败 |
| `countN:` | 声明某内容在文件中恰好出现 N 次 | 次数必须相等 |
| `doc:` `bp:` `frozen:` | 规格文字、蓝图文字、冻结原文（v2.5.6）里的旧标识 | 文字存在 |
| `ignored:` | `.gitignore` 必须忽略的路径 | `git check-ignore` |
| `pr:N@SHA` | 已合并 PR 及其合并提交前缀 | 合并提交在 `HEAD` 历史中；`--online` 再查 GitHub 的合并状态与提交前缀 |
| `run:ID@SHA/文件[作业]` | CI run、被测提交、workflow 文件与可选作业名 | 离线检查引用格式。`--online` 还检查运行是否完成并成功，以及提交、workflow 和所指定的作业是否相符。 |
| `fi:FI-nnn=状态` | 故障用例及其在蓝图注册表中的状态 | 必须与蓝图第 7 卷一致 |
| `log:` | 真实运行日志文件 | 文件存在 |

## 2 总览

下表由 `python tools/closure_ledger_check.py --emit-overview` 生成，核对工具会比对它与明细是否一致。

<!-- overview:begin -->
| 审计 ID | 等级 | 类别 | 状态 | 阻塞门禁 | 门禁结果 | 缺失段 |
| :---: | :---: | :---: | :---: | :--- | :---: | :--- |
| **P0-001** | CRITICAL | live | REMEDIATING | 实盘订单提交 | BLOCKED | code, fault, test, runtime, budget |
| **P1-001** | HIGH | lib | CLOSED | 真实网络调用 | CLEARED | — |
| **P1-002** | HIGH | live | PARTIAL | 订单生命周期 | BLOCKED | runtime, budget |
| **P1-003** | HIGH | lib | CLOSED | 账户数据解析 | CLEARED | — |
| **P1-004** | HIGH | lib | CLOSED | 策略回测准入 | CLEARED | — |
| **P1-005** | HIGH | lib | CLOSED | 数据质量门禁 | CLEARED | — |
| **P2-001** | MEDIUM | lib | CLOSED | REST 通信门禁 | CLEARED | — |
| **P2-002** | MEDIUM | lib | CLOSED | REST 通信门禁 | CLEARED | — |
| **P2-003** | MEDIUM | lib | CLOSED | 下单状态转换 | CLEARED | — |
| **P2-004** | MEDIUM | live | REMEDIATING | 实盘发单风控 | BLOCKED | fault, runtime, budget |
| **P2-005** | MEDIUM | lib | CLOSED | 订单跟踪器 | CLEARED | — |
| **P2-006** | MEDIUM | lib | DEFERRED | 鲁棒性优化 | DEFERRED | code, contract, fault, test, runtime, budget |
| **P2-007** | MEDIUM | build | CLOSED | CI 增强 | CLEARED | — |
| **P2-008** | MEDIUM | lib | CLOSED | 平台安全测试 | CLEARED | — |
| **P2-009** | MEDIUM | build | REMEDIATING | 全项目研发准入 | BLOCKED | code, test |
| **P3-001** | LOW | lib | DEFERRED | 日志健壮性 | DEFERRED | code, contract, fault, test, runtime, budget |
| **P3-002** | LOW | build | DEFERRED | 供应链安全 | DEFERRED | code, contract, test, runtime |
| **SUPP-001** | MEDIUM | build | CLOSED | 无（蓝图 4.3 不登记阻塞门禁） | CLEARED | — |
| **SUPP-002** | MEDIUM | type | CLOSED | 无（蓝图 4.3 不登记阻塞门禁） | CLEARED | — |
| **SUPP-003** | MEDIUM | lib | CLOSED | 无（蓝图 4.3 不登记阻塞门禁） | CLEARED | — |
| **SUPP-004** | HIGH | lib | CLOSED | 无（蓝图 4.3 不登记阻塞门禁） | CLEARED | — |
| **SUPP-005** | HIGH | type | CLOSED | 无（蓝图 4.3 不登记阻塞门禁） | CLEARED | — |
| **SUPP-006** | LOW | doc | CLOSED | 无（蓝图 4.3 不登记阻塞门禁） | CLEARED | — |
| **SUPP-007** | LOW | doc | CLOSED | 无（蓝图 4.3 不登记阻塞门禁） | CLEARED | — |
| **SUPP-008** | LOW | doc | CLOSED | 无（蓝图 4.3 不登记阻塞门禁） | CLEARED | — |
| **SUPP-009** | MEDIUM | lib | CLOSED | 无（蓝图 4.3 不登记阻塞门禁） | CLEARED | — |

| 门禁 | 结果 | 未关闭或暂缓的项 |
| :--- | :---: | :--- |
| 实盘订单提交 | BLOCKED | P0-001 |
| 真实网络调用 | CLEARED | — |
| 订单生命周期 | BLOCKED | P1-002 |
| 账户数据解析 | CLEARED | — |
| 策略回测准入 | CLEARED | — |
| 数据质量门禁 | CLEARED | — |
| REST 通信门禁 | CLEARED | — |
| 下单状态转换 | CLEARED | — |
| 实盘发单风控 | BLOCKED | P2-004 |
| 订单跟踪器 | CLEARED | — |
| 鲁棒性优化 | DEFERRED | P2-006 |
| CI 增强 | CLEARED | — |
| 平台安全测试 | CLEARED | — |
| 全项目研发准入 | BLOCKED | P2-009 |
| 日志健壮性 | DEFERRED | P3-001 |
| 供应链安全 | DEFERRED | P3-002 |
| 无（蓝图 4.3 不登记阻塞门禁） | CLEARED | — |

状态计数：REMEDIATING 3，DEFERRED 3，PARTIAL 1，CLOSED 19，合计 26。

| 故障用例 | 门禁标签 | 级别 | 实装状态 | 结果 | 门禁结果 | 基线 |
| :---: | :---: | :---: | :---: | :---: | :---: | :---: |
| **FI-001** | PRE_D3 | L1 | PARTIAL | NOT_RUN | BLOCKED | 9ed492c |
| **FI-002** | PRE_D3 | L1 | PARTIAL | NOT_RUN | BLOCKED | 9ed492c |
| **FI-003** | PRE_D3 | L1 | PARTIAL | NOT_RUN | BLOCKED | 9ed492c |
| **FI-004** | PRE_D3 | L1 | PARTIAL | NOT_RUN | BLOCKED | 0758969 |
| **FI-005** | PRE_D3 | L1 | PARTIAL | NOT_RUN | BLOCKED | 6cb56bd |
| **FI-006** | PRE_D3 | L1 | PARTIAL | NOT_RUN | BLOCKED | 6cb56bd |
| **FI-007** | PRE_D3 | L1 | PARTIAL | NOT_RUN | BLOCKED | 6cb56bd |
| **FI-008** | PRE_D3 | L1 | PARTIAL | NOT_RUN | BLOCKED | 35d6319 |
| **FI-009** | PRE_D3 | L1 | PARTIAL | NOT_RUN | BLOCKED | ca6ac64 |
| **FI-010** | PRE_OWNER_LIVE | L1 | PARTIAL | NOT_RUN | BLOCKED | 6cb56bd |
| **FI-011** | PRE_OWNER_LIVE | L2 | PARTIAL | NOT_RUN | BLOCKED | ca6ac64 |
| **FI-012** | PRE_OWNER_LIVE | L2 | PARTIAL | NOT_RUN | BLOCKED | 8821e97 |
| **FI-013** | PRE_OWNER_LIVE | L2 | PARTIAL | NOT_RUN | BLOCKED | 8821e97 |
| **FI-014** | PRE_OWNER_LIVE | L2 | NOT_TESTABLE_YET | NOT_RUN | BLOCKED | 6cb56bd |
| **FI-015** | PRE_D3 | L1 | PARTIAL | NOT_RUN | BLOCKED | 8de0dad |
| **FI-016** | PRE_D3 | L1 | PARTIAL | NOT_RUN | BLOCKED | 6cb56bd |
| **FI-017** | PRE_OWNER_LIVE | L1 | NOT_TESTABLE_YET | NOT_RUN | BLOCKED | 6cb56bd |
| **FI-018** | PRE_D3 | L1 | PARTIAL | NOT_RUN | BLOCKED | 6cb56bd |
| **FI-019** | PRE_OWNER_LIVE | L2 | NOT_TESTABLE_YET | NOT_RUN | BLOCKED | 6cb56bd |
| **FI-020** | PRE_OWNER_LIVE | L2 | PARTIAL | NOT_RUN | BLOCKED | 62c4647 |
| **FI-021** | PRE_OWNER_LIVE | L1 | NOT_TESTABLE_YET | NOT_RUN | BLOCKED | 6cb56bd |
| **FI-022** | PRE_D3 | L1 | PARTIAL | NOT_RUN | BLOCKED | 6cb56bd |
| **FI-023** | PRE_D3 | L1 | PARTIAL | NOT_RUN | BLOCKED | 6cb56bd |
| **FI-024** | PRE_D3 | L1 | PARTIAL | NOT_RUN | BLOCKED | 6cb56bd |
| **FI-025** | CANARY | L4 | NOT_TESTABLE_YET | NOT_RUN | BLOCKED | 6cb56bd |
| **FI-026** | CANARY | L4 | NOT_TESTABLE_YET | NOT_RUN | BLOCKED | 6cb56bd |
| **FI-027** | CANARY | L4 | NOT_TESTABLE_YET | NOT_RUN | BLOCKED | 6cb56bd |
| **FI-028** | CANARY | L4 | NOT_TESTABLE_YET | NOT_RUN | BLOCKED | 6cb56bd |
| **FI-029** | PRE_OWNER_LIVE | L2 | NOT_TESTABLE_YET | NOT_RUN | BLOCKED | 6cb56bd |
| **FI-030** | PRE_D3 | L1 | PARTIAL | NOT_RUN | BLOCKED | 6cb56bd |
| **FI-031** | PRE_D3 | L1 | PARTIAL | NOT_RUN | BLOCKED | 9ed492c |
| **FI-032** | PRE_D3 | L0 | IMPLEMENTED | PASS | PASS | 8c616a4 |
| **FI-033** | PRE_D3 | L0 | IMPLEMENTED | PASS | PASS | 2a7e383 |
| **FI-034** | PRE_D3 | L1 | PARTIAL | NOT_RUN | BLOCKED | 6cb56bd |
| **FI-035** | PRE_OWNER_LIVE | L1 与 L2 | PARTIAL | NOT_RUN | BLOCKED | 35d6319 |
| **FI-036** | PRE_D3 | L0 | IMPLEMENTED | PASS | PASS | a9a20e4 |
| **FI-037** | PRE_D3 | L0 | IMPLEMENTED | PASS | PASS | 8de0dad |
| **FI-038** | PRE_D3 | L1 | PARTIAL | NOT_RUN | BLOCKED | 6cb56bd |
| **FI-039** | PRE_D3 | L1 | PARTIAL | NOT_RUN | BLOCKED | 9ed492c |
| **FI-040** | PRE_D3 | L1 | IMPLEMENTED | PASS | PASS | a0a7eed |
| **FI-041** | PRE_D3 | L0 | IMPLEMENTED | PASS | PASS | 6cb56bd |
| **FI-042** | PRE_D3 | L1 | PARTIAL | NOT_RUN | BLOCKED | 6cb56bd |
| **FI-043** | PRE_D3 | L1 | PARTIAL | NOT_RUN | BLOCKED | ca6ac64 |
| **FI-044** | PRE_OWNER_LIVE | L1 | NOT_TESTABLE_YET | NOT_RUN | BLOCKED | 6cb56bd |
| **FI-045** | PRE_OWNER_LIVE | L1 | NOT_TESTABLE_YET | NOT_RUN | BLOCKED | 6cb56bd |
| **FI-046** | PRE_D3 | L2 | NOT_TESTABLE_YET | NOT_RUN | BLOCKED | 58b60d0 |
| **FI-047** | PRE_OWNER_LIVE | L3 | NOT_TESTABLE_YET | NOT_RUN | BLOCKED | 58b60d0 |
| **FI-048** | CANARY | L2 | NOT_TESTABLE_YET | NOT_RUN | BLOCKED | 58b60d0 |
| **FI-049** | PRE_D3 | L2 | NOT_TESTABLE_YET | NOT_RUN | BLOCKED | 58b60d0 |
| **FI-050** | CANARY | L2 | NOT_TESTABLE_YET | NOT_RUN | BLOCKED | 58b60d0 |
| **FI-051** | PRE_D3 | L2 | NOT_TESTABLE_YET | NOT_RUN | BLOCKED | 58b60d0 |
| **FI-052** | PRE_D3 | L1 | NOT_TESTABLE_YET | NOT_RUN | BLOCKED | 58b60d0 |
| **FI-053** | PRE_D3 | L2 | PARTIAL | NOT_RUN | BLOCKED | 58b60d0 |
| **FI-054** | PRE_D3 | L1 与 L2 | NOT_TESTABLE_YET | NOT_RUN | BLOCKED | 58b60d0 |
| **FI-055** | PRE_D3 | L3 | PARTIAL | NOT_RUN | BLOCKED | 58b60d0 |
| **FI-056** | PRE_D3 | L1 | PARTIAL | NOT_RUN | BLOCKED | 58b60d0 |
| **FI-057** | PRE_D3 | L2 | PARTIAL | NOT_RUN | BLOCKED | 58b60d0 |
| **FI-058** | PRE_D3 | L1 | PARTIAL | NOT_RUN | BLOCKED | 9ed492c |
| **FI-059** | PRE_OWNER_LIVE | L1 | PARTIAL | NOT_RUN | BLOCKED | 01043c3 |
| **FI-060** | PRE_OWNER_LIVE | L1 | PARTIAL | NOT_RUN | BLOCKED | 01043c3 |

| 门禁标签 | 适用用例 | IMPLEMENTED | PARTIAL | NOT_TESTABLE_YET | 门禁结果 |
| :--- | :---: | :---: | :---: | :---: | :---: |
| PRE_D3 | 38 | 6 | 27 | 5 | BLOCKED |
| PRE_OWNER_LIVE | 16 | 0 | 8 | 8 | BLOCKED |
| CANARY | 6 | 0 | 0 | 6 | BLOCKED |

故障用例计数：NOT_TESTABLE_YET 19，PARTIAL 35，IMPLEMENTED 6，合计 60，其中门禁 PASS 6 条。
<!-- overview:end -->

## 3 复验发现（与蓝图原文不一致之处）

1. **P1-004 由 `REMEDIATING` 改判 `PARTIAL`。** SAFE-05（PR #146，合并提交 `68c393a07`）已合入，Code、Fault（UT 级）、Test、Runtime、Budget 五段齐备。缺的是 Contract 段里的“准入合同”：预计算信号只得 `index_only`，要求实验登记必须带 `causal_check == "prefix_differential"` 属于 D1，目前不存在。`REMEDIATING`（修复未完成）已不准确，`PARTIAL` 才准确；关闭条件是 D1 的准入合同落地。
2. **P2-008 由 `DEFERRED` 改判 `PARTIAL`。** 蓝图写“待编写平台专有测试”，但 `OpenDirectory.RejectsDirectoryJunction`（`native/tests/test_windows_native_io.cpp`）已经用真实 NTFS 目录联接断言 `open_directory` 返回 `RejectedReparsePoint`，`compaction_lease.hpp` 据此拒绝租约。缺口有两处：该测试在 `#ifdef _WIN32` 之内，只在 Windows 编译，而 CI 没有任何 Windows 作业，所以它从未在 CI 里执行；租约层与控制面层没有端到端的联接测试。BKL-003 随之改为 `PARTIAL`。
3. **SUPP-003、SUPP-005 的描述更正（状态不变）。** 冻结原文把 `L4-LOCK-ORDER-003` 写成“ClockSync 内部锁”、把 `L4-BINDING-REF-005` 写成“pybind11 绑定”。PR #60 在这两个标签下实际修的是凭据缓冲区必须先加锁再写入密钥（`binance_signer.hpp`、`binance_environment.hpp`），以及 `EnvironmentBinding` 的引用悬挂（`binance_environment.hpp`）。本仓库的历史里没有出现过 pybind11 绑定源文件。顺带观察（不在本次裁定范围）：`ClockOffsetPublisher` 是单互斥量、无嵌套加锁，`test_binance_clock_sync.cpp` 没有并发用例，冻结原文所写“并发压力测试通过”找不到对应的测试。
4. **SUPP-006、SUPP-007 的归属更正（状态不变）。** PR #60 对 L4 规格的改动只有标题与状态行（11 行补丁），冻结原文所写“PR #60 文档校准”不成立。现行规格与代码在可核对的细节上一致（TTL、`recvWindow`、发布机制、非保留字符集）：字符集规则由 PR #5 引入，发布机制的措辞由 PR #8 引入。
5. **冻结原文的“PR #60（`25528c3`）”哈希是错的。** `25528c3` 是 PR #61 的合并提交；PR #60 的合并提交是 `b1107a291`。
6. **P3-002 的描述更正（状态不变）。** `py_core/requirements.txt` 是 `==` 精确钉死，只是没有哈希；浮动区间在 `py_core/pyproject.toml` 与 `recorder/pyproject.toml` 的声明里。GitHub Actions 全部按主版本标签引用，Dependabot 只监控 `github-actions`。**2026-11-10 更新**（Owner 决定固定供应链；审计 F-B-007、F-D-008，路书 L-64）：Actions 现在按提交摘要引用（行尾 `# vX.Y.Z` 注释记着确切版本；Dependabot 仍会为它们开升级 PR，改的是摘要与注释），`FetchContent` 的 simdjson 与 googletest 按提交摘要，`py_core/requirements.txt` 逐文件带 sha256（pip 因此自动进入 `--require-hashes`）。仍然浮动的：CI 里不带版本的 `pip install ruff`（`ci-python.yml`）、录制器 CI 的 `pytest>=8 ruff`（`ci-recorder.yml`）、apt 包、两个 `pyproject.toml` 里的浮动区间；Dependabot 的监控范围仍只有 `github-actions`；没有校验固定状态的检查。所以状态仍是 `DEFERRED`，探针换成了仍然成立的缺口。
7. **P0-001 的现状。** 真实 POST 适配器只被一个程序装配：`live_submit_preflight_harness.cpp`。它的默认预检模式装配后不使用，订单走 mock 端口；`--scope-run` 模式把真实端口交给 `ScopeTradingRuntime`，对 Owner 签署范围内的本机请求经 `orchestrate_submit` 发出真实订单，Testnet 记录见 `docs/drills/2026-12-20-order-side-testnet.md`。没有由策略信号触发真实下单的进程，生产环境没有运行记录（原来的第二个，H6 演示 `live_submit_real_credentials_demo.cpp` 装配后“刻意从不 `.call()`”，已于 M5b-2（PR #236）随 listenKey 整套删除）。
8. **Sanitizer 凭据。** run `37258555091`（`CI Native Sanitizers`，定时触发，提交 `d401ed78e`）三个作业全部成功：ASan+UBSan 28.5 分钟（上限 90）；TSan 1.0 分钟（上限 25，只构建十个并发目标，构建 25 秒、并发测试 3 秒，随后两个负控步骤均成功，即 TSan 报出了被注入的竞争）；ARM64 1.4 分钟。同一 workflow 的 run `35556436339`、`34801501343`、`34078573391` 是被取消的，`36810545639` 是失败的（TSan 负控当时依赖调度）；它们不是证据，`--online` 会先用这四个真实 run 证明核对工具拒收它们。
9. **批 2：45 条故障用例没有一条能通过门禁。** 复验后 `PARTIAL` 20、`NOT_TESTABLE_YET` 25、`IMPLEMENTED` 0；三个门禁标签（`PRE_D3` 28 条、`PRE_OWNER_LIVE` 13 条、`CANARY` 4 条）全部 `BLOCKED`。
10. **批 2 改判六条（`NOT_TESTABLE_YET` → `PARTIAL`）**，每条都有直接断言其不变量一部分的单测：FI-005（`/dev/full` 真实写入失败被分类为 DiskFull 且接收器栅栏）、FI-008（重复成交事件不重复累计）、FI-010（序号缺口检出并重同步）、FI-016（非 TRADING 标的拒绝新订单；撤单一半不存在）、FI-034（撤单中直接转成交、非法回退被拒）、FI-038（容量耗尽后失败关闭、持续接受的订单不耗尽注册表）。其余 39 条状态不变，但“尚未”的断言都改成了可失败的引用。
11. **FI-041 不关闭。** 出路已落地并实测（纯文档 PR 都得到四个 gate；探针 #140 证明红色 PR 被平台拒绝合并），缺的是闸门判定表的入库回归测试：PR #137 时的 304 种输入自测只在一次性本地脚本里，仓库里没有对应文件。**2026-12-26 更新**：回归测试已入库（`py_core/tests/test_ci_gate_decision_table.py`），仍不关闭：只改另外三个 workflow 的 PR 不会触发它。**2026-12-31 再更新**：触发范围已补齐并在主干运行成功，FI-041 改判 `IMPLEMENTED`。
12. **系统性发现。** 撤单只有单笔、由操作员启动的路径：私有 REST 客户端有 DELETE，`live_submit_preflight_harness --cancel-only` 持 Owner 授权每次运行至多发出一次；交易进程（`--scope-run`）没有自动撤单，也没有批量撤单与看门狗（FI-016、FI-034 的共同缺口）；启动恢复状态机只被预检线束运行（M5b-1 起；临时存储、不含上一次运行的订单，线束自述“不是恢复路径”），没有在持久存储上运行的进程（FI-001、FI-004、FI-022 共同的缺口）；`check_clock_skew` 在复验基线 `6cb56bd` 时零生产调用点（FI-015、FI-040），已于 2026-10-11 随 PR #165 接到 `sync_clock` 的发布路径；“对账屏障”只被预检线束运行（FI-002、FI-003、FI-009、FI-043 共同的缺口；私网流迁移 M3a/M3b 之后，重连屏障与扫描传输以库的形式存在，M5b-1 起预检线束经流水线运行它们，对本地回环服务端证明过，没有对交易所运行过，也没有强杀重启，缺口仍在）。**更正（2026-12-27）：** 上文说启动恢复没有在持久存储上运行过、对账屏障没有对交易所运行过、没有强杀重启，这三点已过时：`--scope-run` 在持久存储上运行启动恢复与屏障；2026-12-21 的 Testnet 人工演练（`docs/drills/2026-12-20-order-side-testnet.md` 第四次运行）用 `taskkill /F` 强制结束后重启同一存储，恢复出 1 笔挂单，sweep 完成，屏障为 `Reconciled`。范围限于这一次人工演练：单账户、单交易对、单笔挂单，重启期间订单状态没有变化；生产环境没有运行过，运行恢复的仍只有这个线束。
13. **批 3（蓝图 v2.8.0，主干 `58b60d0`）：新增 12 条故障用例同样没有一条能通过门禁。** FI-056、FI-057 判 `PARTIAL`（理由见各自的 note），其余 10 条判 `NOT_TESTABLE_YET`；注册表合计 57 条：`PARTIAL` 24、`NOT_TESTABLE_YET` 29、`IMPLEMENTED` 4，门禁 PASS 仍为 4 条（FI-032、FI-033、FI-037、FI-040）。各条的门禁登记与验证级别依据蓝图 `7.1` 在 v2.8.0 写明的释义（待 R-17 确认）；FI-048、FI-050 偏离输入报告的首个门禁标签，理由见蓝图 `附录 B` 的 B.2。
14. **补登 FI-058（POST 回复的状态集与成交量不自洽），判 `PARTIAL`（2026-11-11，主干 `1e104d7`）。** 缺口来自 2026-11-09 审计分诊核实时的发现（蓝图附录 D 的 L-54），PR #241 关闭了它的代码一侧：解析器与编排器守卫都有单测，真实日志上一份过期回复之后重开恢复为 `Recovered`；没有强杀注入，也从未对真实交易所观察过这类回复。注册表合计 58 条：`PARTIAL` 25、`NOT_TESTABLE_YET` 29、`IMPLEMENTED` 4，门禁 PASS 仍为 4 条。

## 4 明细

每项一个 `ledger` 块；`seg.*` 行是六段判定，`--` 之后是说明。

### 4.1 上游审计（蓝图 4.2）

```ledger
id: P0-001
legacy: P0-001
title: 实盘发单编排器：真实订单提交、未知状态对账与全局限流
severity: CRITICAL
kind: live
status: REMEDIATING
task: 1A.1 至 1A.3
gate: 实盘订单提交
gate_result: BLOCKED
open: open:native/src/live_submit_preflight_harness.cpp#real_submit_port_unused
refs: pr:71@8ea914030 pr:72@24dd06f24 pr:119@ee97a59ff pr:120@3e2bd8da0 pr:121@8fa47bab2
seg.code: MISSING code:native/include/hengyuan/binance_private_rest.hpp#submit_order code:native/include/hengyuan/binance_submit_adapter.hpp#make_binance_submit_port code:native/include/hengyuan/live_submit_orchestrator.hpp#orchestrate_submit code:native/include/hengyuan/spot_rate_limit_budget.hpp#PartitionedRateBudget -- 真实 POST（PR #72）、限流分道（PR #71）、未知状态隔离判据（PR #119 至 #121）均已合入；预检线束的 `--scope-run` 经 orchestrate_submit 调用真实端口，订单来自 Owner 签署范围内的本机请求；默认预检模式只装配、不调用。缺口是没有由策略信号触发真实下单的进程，1A.1 至 1A.3 也未完成
seg.contract: PRESENT doc:docs/SUBMITPORT_REAL_IMPLEMENTATION_SPEC.md#SubmitPort doc:docs/SPEC_INVARIANTS.md#orchestrate_submit -- 规格 rev 73 与不变量台账已定义
seg.fault: MISSING fi:FI-001=PARTIAL fi:FI-002=PARTIAL fi:FI-003=PARTIAL fi:FI-004=PARTIAL fi:FI-005=PARTIAL fi:FI-006=PARTIAL fi:FI-007=PARTIAL -- FI-001 至 007 无一项按门禁通过（FI-005 已于批 2 改判 PARTIAL，FI-002、FI-003 于 2026-12-26 改判 PARTIAL）
seg.test: MISSING test:native/tests/test_live_submit_orchestrator.cpp#SubmitTimeoutAmbiguous test:native/tests/test_binance_submit_adapter.cpp#RealSubmitDispatchThroughCompositeAdapterSignsAndParses test:native/tests/test_spot_rate_limit_budget.cpp#LaneIsolationStrategyExhaustionDoesNotAffectOthers -- 现有单元与桩测试只覆盖 mock 与注入路径；FI-002、FI-003 另有伪端口的进程退出类崩溃测试（OrderSubmitCrash*，不经真实适配器与交易所），FI-005 的场景仍不覆盖
seg.runtime: MISSING -- 仓库内没有真实或测试网提交的运行日志文件；`--scope-run` 的 Testnet 下单与强制结束后重启只有人工演练记录（docs/drills/2026-12-20-order-side-testnet.md），生产环境没有记录
seg.budget: MISSING -- 没有对真实 POST 路径的时延与请求配额的量化测量，限流分道只有单元级验证
closure: 1A.1 至 1A.3 完成并经 LIVE-01 在测试网取得运行日志后复审；FI-001 至 007 通过
```

```ledger
id: P1-001
legacy: P1-001
title: 私有 REST 配置暴露可注入主机与自签 CA（行情快照与 K 线客户端另有同名字段）
severity: HIGH
kind: lib
status: CLOSED
task: SAFE-01
gate: 真实网络调用
gate_result: CLEARED
refs: code:native/include/hengyuan/rest_test_seam.hpp#RestTestSeam test:native/tests/test_rest_config_surface.cpp#NoRestConfigTypeCanNameAConnectTargetOverride pr:159@8c616a4
seg.code: PRESENT absent:native/include/hengyuan/binance_private_rest.hpp#"std::string connect_host_override" absent:native/include/hengyuan/binance_private_rest.hpp#"std::string extra_trusted_ca_pem_path" absent:native/include/hengyuan/binance_rest_snapshot.hpp#"std::string connect_host_override" absent:native/include/hengyuan/binance_rest_snapshot.hpp#"std::string extra_trusted_ca_pem_path" absent:native/include/hengyuan/binance_klines_rest.hpp#"std::string connect_host_override" absent:native/include/hengyuan/binance_klines_rest.hpp#"std::string extra_trusted_ca_pem_path" code:native/include/hengyuan/rest_test_seam.hpp#RestTestSeam pr:159@8c616a4 -- 三个配置结构体都不再有这两个字段；连接目标覆盖与额外信任锚只能经 RestTestSeam 传入，它的字段私有、只有定义在 native/tests/ 的 RestTestSeamBuilder 能填；私有客户端的接缝只能由测试钩子安装，快照与 K 线的 fetch 函数把它作为最后一个带默认值的参数
seg.contract: PRESENT doc:docs/BINANCE_PRIVATE_REST_L4_SPEC.md#EnvironmentBinding bp:"任务 SAFE-01" -- 环境一次绑定且不可变；SAFE-01 规定三处一并收口为仅测试接缝类型可注入
seg.fault: PRESENT:UT test:native/tests/test_rest_config_surface.cpp#NoRestConfigTypeCanNameAConnectTargetOverride test:native/tests/test_rest_config_surface.cpp#NoRestConfigTypeCanNameAnExtraTrustAnchor test:native/tests/test_rest_config_surface.cpp#OnlyTheBuilderCanFillIt fi:FI-032=IMPLEMENTED -- FI-032 的类型性质：三个配置类型没有这两个成员（带旧形状的正对照），接缝不能由生产代码填充
seg.test: PRESENT test:native/tests/test_rest_freeze_guard.cpp#NoProductionTypeDeclaresAConnectTargetOrATrustAnchorMemberAgain test:native/tests/test_rest_freeze_guard.cpp#TheBuilderIsOnlyEverNamedByTheSeamHeadersFriendDeclaration -- 源码扫描护栏另行断言生产代码不再声明这两类成员、接缝构建器只出现在接缝头文件的友元声明里；23 个变异体（含三个配置各自把字段加回来、接缝字段改公开）全部被预期用例杀死
seg.runtime: PRESENT run:"38059104630@8c616a4d7/ci-native.yml[native-build-test]" -- 合并后主干上真实成功的 CI Native run（GCC-14 Release 全量构建与测试）
seg.budget: NA -- 删除字段不增加运行期成本
```

```ledger
id: P1-002
legacy: P1-002
title: 订单跟踪器对账终态只写内存环形缓冲即释放槽位（用户数据流排空函数同形）
severity: HIGH
kind: live
status: PARTIAL
task: SAFE-03
gate: 订单生命周期
gate_result: BLOCKED
open: open:native/include/hengyuan/binance_user_data_event.hpp#"UserDataDurablePublisher* durable = nullptr"
refs: pr:169@38d59cf pr:224@9675b6c code:native/include/hengyuan/binance_user_data_event.hpp#UserDataDurablePublisher code:native/include/hengyuan/order_durable_path.hpp#plan_observation code:native/include/hengyuan/order_tracker.hpp#ReconcileDurablePublisher code:native/include/hengyuan/order_tracker.hpp#drain_reconcile_events code:native/include/hengyuan/binance_user_data_event.hpp#drain_user_data_events test:native/tests/test_order_tracker.cpp#TheDurableAckComesBeforeEveryMemoryEffect test:native/tests/test_reconcile_durable_guard.cpp#EveryProductionDrainCallIsPinnedWithItsDurableArgument
seg.code: PRESENT code:native/include/hengyuan/binance_user_data_event.hpp#drain_user_data_events code:native/include/hengyuan/binance_user_data_event.hpp#UserDataDurablePublisher code:native/include/hengyuan/order_durable_path.hpp#plan_observation code:native/include/hengyuan/order_tracker.hpp#ReconcileDurablePublisher -- 对账排空与用户数据流排空都先持久确认再折进内存：ReconcileDurablePublisher（PR #169）与 UserDataDurablePublisher（经 drain_user_data_events 的 durable 参数，M4，PR #224；规划器 order_durable_path.hpp 与持久影子 DurableShadow）。限度：drain_user_data_events 未接发布者时仍是内存优先（默认参数；编排器的 user_data_durable 字段默认为空）；原来这样调用的两个 listenKey 演练的调用点已随 M5b-2（PR #236）删除，守卫钉住不再有无屏障、无告警、无发布者的调用点；接了 WS 环的上下文必须同时接发布者（守卫钉住；M5b-1 起只有预检线束经流水线接了它，存储是每次运行新建的临时存储，没有对交易所运行过）
seg.contract: PRESENT doc:docs/SPEC_INVARIANTS.md#drain_reconcile_events bp:"任务 SAFE-03" -- 规格与任务已定义“先持久确认、再释放”
seg.fault: PRESENT:UT test:native/tests/test_startup_recovery.cpp#ACrashBetweenTheExchangeAnswerAndTheDurableAckLeavesTheOrderRecoverableAndItConvergesOnce test:native/tests/test_startup_recovery.cpp#AnAcknowledgedResolutionIsNotReconciledAgainAfterACrash test:native/tests/test_startup_recovery.cpp#ARecoveredSubmittingOrderEscalatedToTheOperatorLeavesALogThatReplaysAndKeepsItOpen -- 对账路径的两个崩溃位置在真实日志上注入（FI-031 的单元测试级证据）；用户数据流路径（M4）：持久追加失败时不折进内存、不弹出队头、同一观察重试，每个 Write 计划都能在真实 DurableAuditSink 日志上重启回放，但没有在“交易所已推、持久未确认”的位置杀进程的注入
seg.test: PRESENT test:native/tests/test_order_tracker.cpp#AResolutionThatStaysUnacknowledgedKeepsBeingRetriedAndNeverPublishesAlone test:native/tests/test_live_submit_orchestrator.cpp#ADurableFailureHoldsTheResolutionAndTheSlotUntilTheSinkAcknowledges test:native/tests/test_reconcile_concurrency.cpp#HotThreadAndReconcileThreadRaceCleanly -- 对账路径：次序在追加调用内部观察、失败不发布且恰好一次地重试、队头阻塞、回放合法性前缀及其边界、编排器失败关闭、两个真实线程之后重放日志；24 个变异体全部被预期用例杀死。用户数据流路径（M4）：次序（ACK 先于每一个内存效果）、合并与丢弃较旧、失败与重试、每一种拒绝并通知屏障、影子不超前（守卫逐点钉住）、对真实 DurableAuditSink 的差分与随机游走；113 个变异体 = 108 杀死 + 5 等价
seg.runtime: MISSING -- 对账路径的崩溃恢复只有单元测试级证据（真实 DurableAuditSink 日志上的重启，CI 上随全量测试通过），没有端到端的重启运行日志（启动恢复状态机自 M5b-1 起只由预检线束运行，存储是临时存储，不含上一次运行的订单）；用户数据流路径同样只有单元测试级证据，M5b-1 起只有预检线束经流水线运行这条排空，还没有对交易所运行过，联调日志尚未取得
seg.budget: MISSING -- 同步 fsync 进入对账路径后的时延与成本仍未测量（每个事件一帧，需要前缀时两帧）；用户数据流路径同样未测量（M4 的合并发布者让 fsync 次数与订单数而不是成交数成正比，仍在热线程上）
closure: SAFE-03 完成；FI-031 的崩溃重启恢复日志取得
```

```ledger
id: P1-003
legacy: P1-003
title: 账户真值快照：资产计数越界、无界字符串长度、余额相加未检查、未来时间戳不被拒绝
severity: HIGH
kind: lib
status: CLOSED
task: SAFE-02
gate: 账户数据解析
gate_result: CLEARED
refs: code:native/include/hengyuan/account_truth.hpp#AccountSnapshotBuilder test:native/tests/test_account_snapshot_boundary.cpp#NoFieldOfASnapshotOrABalanceCanBeWrittenFromOutside pr:163@2a7e383
seg.code: PRESENT absent:native/include/hengyuan/account_truth.hpp#"std::size_t asset_count{0};" absent:native/include/hengyuan/account_truth.hpp#"for (std::size_t i = 0; i < asset_count; ++i)" absent:native/include/hengyuan/account_truth.hpp#"std::int64_t total() const noexcept { return free_ticks + locked_ticks; }" code:native/include/hengyuan/account_truth.hpp#AccountSnapshotBuilder code:native/include/hengyuan/account_truth.hpp#check_freshness pr:163@2a7e383 -- AssetBalance 与 AccountSnapshot 的字段全部私有，非空快照只能经 AccountSnapshotBuilder 得到：拒绝空名称、超长名称（不截断）、可见 ASCII 之外的字节、重名、负余额、free + locked 溢出、第 33 个资产与非正时间戳；读取侧再钳一次（asset_count() 钳到容量，asset_name() 按存储长度读、不再 strlen，total() 为检查运算）；check_freshness 对未来时间戳返回 FromTheFuture（容差钳在 0 至 10 s）
seg.contract: PRESENT doc:docs/BINANCE_PRIVATE_REST_L4_SPEC.md#AccountSnapshot bp:"任务 SAFE-02" -- 任务规定私有化数组与计数、仅经安全工厂构造
seg.fault: PRESENT:UT test:native/tests/test_binance_private_rest.cpp#FI033MalformedAccountDataNeverBecomesAMalformedSnapshot test:native/tests/test_account_snapshot_boundary.cpp#FI033NoSequenceOfAssetsMakesABrokenSnapshotOrDisturbsABuilderThatRefused fi:FI-033=IMPLEMENTED -- FI-033 的畸形快照模糊测试：解析路径 3 万个变异请求体、工厂层 3000 轮随机资产序列、读取侧 2 万次随机写坏计数与名称长度，全部固定种子；出来的快照必须满足全部承诺，被拒绝时输出原样不动
seg.test: PRESENT test:native/tests/test_account_snapshot_boundary.cpp#ThirtyTwoAssetsFitAndTheThirtyThirdIsRefusedWithoutDisturbingTheRest test:native/tests/test_account_snapshot_boundary.cpp#ACountBeyondTheCapacityIsClampedByEveryReader test:native/tests/test_account_snapshot_boundary.cpp#PreTradeNamesItAndHonoursTheLimitsTolerance -- 类型性质（没有任何字段可写，带旧形状的正对照）、工厂逐条规则、读取侧钳制、未来时间戳与极值算术；24 个变异体全部被预期用例杀死
seg.runtime: PRESENT run:"38123300184@2a7e3833/ci-native.yml[native-build-test]" -- 合并后主干上真实成功的 CI Native run（GCC-14 Release 全量构建与测试）
seg.budget: PRESENT pr:163@2a7e383 -- 实测开销见 PR #163 正文：13.7 KB 请求体（232 个条目、32 个非零）的解析从 41.4 至 41.6 µs 变为 43.2 至 43.5 µs（多 1.8 µs，+4.3%）；满 32 资产快照经工厂构建约 2.6 至 2.9 µs；账户拉取每 10 至 30 秒一次，前面是一次 HTTPS 往返
```

```ledger
id: P1-004
legacy: P1-004
title: 回测命令行与滚动验证放行未来函数策略
severity: HIGH
kind: lib
status: CLOSED
task: SAFE-05
gate: 策略回测准入
gate_result: CLEARED
refs: pr:146@68c393a07 pr:391@c3ffcbad7 code:py_core/strategies/base.py#CausalEvidence test:py_core/tests/test_safe05_causal_gate.py#test_cli_run_labels_a_precomputed_signals_file_index_only
seg.code: PRESENT code:py_core/strategies/base.py#checked_signals code:py_core/strategies/base.py#LookaheadBiasError code:py_core/backtests/vectorized_engine.py#validate_inputs code:py_core/research/admission.py#evaluate_admission code:py_core/backtests/cli.py#cmd_check_admission -- 6 个取信号入口全部改走受检入口，引擎在重排之前校验原始索引，解析期拒绝 lag.n < 1；PR #391 补齐准入门禁 evaluate_admission()/assert_admission_eligible()、CLI check-admission 子命令，并在 precheck_blind_set() 事前拒绝 --signals（index_only）消耗一次性盲测库
seg.contract: PRESENT doc:docs/STRATEGY_SPEC.md#checked_signals doc:docs/RESEARCH_EXECUTION_PLAN.md#"准入拦截已由 PR #391" code:py_core/research/admission.py#CAUSAL_COVERAGE_BOUNDARY_NOTICE code:py_core/research/admission.py#AdmissionRejectionCode bp:"任务 SAFE-05" -- STRATEGY_SPEC 2.3 与研究执行计划 4.3 定义的登记侧准入下限（COMPLETED、prefix_differential、训练窗口、盲测库访问纪律）已由 PR #391 强制执行：诊断性 --signals 仍可如实登记为 index_only，但不能消耗盲测库且在 check-admission / assert_admission_eligible 中以确定性拒绝码失败关闭；采样覆盖边界与 0/1 信号局限固化于 CAUSAL_COVERAGE_BOUNDARY_NOTICE 并随每次裁定输出
seg.fault: PRESENT:UT test:py_core/tests/test_safe05_causal_gate.py#test_gate_rejects_each_realistic_leak test:py_core/tests/test_safe05_causal_gate.py#test_cli_run_refuses_a_peeking_strategy test:py_core/tests/test_safe05_causal_gate.py#test_walk_forward_rejects_a_peeking_strategy_and_accepts_an_honest_one test:py_core/tests/test_research_admission.py#test_weaker_causal_check_is_denied_by_admission_gate test:py_core/tests/test_cli_experiment_registry.py#test_precomputed_signals_are_refused_from_spending_a_blind_set -- 偷看下一根收盘、全样本归一化等泄露在每个入口都被拒；index_only / not_run、无训练窗口、盲测库污染/未记账/复用均在准入门禁或盲测事前检查被拒；PR #146 变异检查 17 个杀死 16 个（唯一幸存者为等价变异）
seg.test: PRESENT test:py_core/tests/test_safe05_causal_gate.py#test_no_production_code_calls_generate_signals_outside_the_gate test:py_core/tests/test_safe05_causal_gate.py#test_engine_rejects_a_signal_index_shifted_by_a_day test:py_core/tests/test_safe05_causal_gate.py#test_schema_rejects_a_lag_that_does_not_look_back test:py_core/tests/test_research_admission.py#test_admitted_when_all_floor_and_blind_set_conditions_hold test:py_core/tests/test_research_admission.py#test_cli_check_admission_admitted_and_denied_human_and_json -- PR #146 的 37 个因果门用例（含 AST 防绕过测试）叠加 PR #391 新增准入门禁与 CLI 回归测试，research/admission.py 100% 语句与分支覆盖，py_core 全量 1208 通过、总分支覆盖 93.12%、ruff 与 mypy 为零
seg.runtime: PRESENT run:37618152776@68c393a07/ci-python.yml run:"50046805721@c3ffcbad7/ci-python.yml[py_core: pytest]" -- PR #146 与 PR #391 合并提交上的主干 CI Python（pytest + 分支覆盖率门禁 + ruff + mypy）均真实运行全绿
seg.budget: PRESENT pr:146@68c393a07 -- 实测开销见 PR #146 正文：20000 根 K 线下单次求值 157 ms，门禁 k=8 为 0.80 s（5.1 倍）、k=16 为 1.44 s（9.2 倍）；流水线 walk-forward 0.83 → 1.00 s，PBO 35.6 → 36.4 s，CPCV 4.8 → 5.0 s；PR #391 的准入裁定仅作台账内存/JSONL 线性核验，无额外回测运行期开销
```

```ledger
id: P1-005
legacy: P1-005
title: 公共 REST 行情客户端跨页连续性与请求起点过滤、回填报告缺连续性字段
severity: HIGH
kind: lib
status: CLOSED
task: SAFE-06
gate: 数据质量门禁
gate_result: CLEARED
refs: pr:303@83ddc64 code:py_core/market_data/warehouse.py#is_contiguous
seg.code: PRESENT code:py_core/market_data/binance_public_rest.py#"页首 K 线早于请求游标" code:py_core/market_data/warehouse_backfill.py#BackfillContinuityError code:py_core/market_data/warehouse_backfill.py#"is_contiguous: bool" -- 每一页（含首页）的第一根 open_time 不得早于该页请求的游标，否则整页拒绝（BinanceKlineGapError），所以返回的每一根都不早于请求起点；已有覆盖时，首根拉取 bar 必须恰好等于覆盖终点，否则在写入前抛 BackfillContinuityError；BackfillReport 增加 is_contiguous，名称与语义同 warehouse.py 的 Coverage.is_contiguous。新标的（无已存数据）不做衔接断言：交易所可能在上市日之前没有数据，没有已存端点可留洞
seg.contract: PRESENT bp:"任务 SAFE-06" -- 任务已定义请求窗口与游标语义
seg.fault: PRESENT:UT test:py_core/tests/test_binance_public_rest.py#test_first_page_that_starts_before_the_request_start_is_rejected_whole test:py_core/tests/test_warehouse_backfill.py#test_fetched_head_that_leaves_a_hole_after_the_stored_tail_is_refused_before_any_write -- 注入起点之前的首页和存量尾部之后留洞的拉取头，核对整页拒绝、写入前拒绝且磁盘不变；5 个变异体全部被杀死
seg.test: PRESENT test:py_core/tests/test_binance_public_rest.py#test_first_page_starting_exactly_at_the_request_start_is_accepted test:py_core/tests/test_binance_public_rest.py#test_later_page_that_starts_before_its_cursor_is_rejected test:py_core/tests/test_warehouse_backfill.py#test_fresh_identity_may_start_later_than_start_utc_and_is_contiguous test:py_core/tests/test_warehouse_backfill.py#test_report_is_not_contiguous_when_the_stored_data_already_had_a_gap test:py_core/tests/test_market_data_cli.py#test_cmd_backfill_prints_continuity_and_reports_a_hole_as_an_error -- 起点边界（等于通过、早于拒绝）、新标的、存量已有缺口时报告为否、命令行输出与退出码
seg.runtime: PRESENT run:"45181346243@83ddc6428/ci-python.yml[py_core: pytest]" -- 主分支合并提交上的 py_core 全量测试真实运行并通过（作业未被路径过滤跳过）。
seg.budget: NA -- 每页一次整数比较，回填一次时间戳比较，不增加可测的运行期成本
```

```ledger
id: P2-001
legacy: P2-001
title: 传输策略未接线，白名单计数超限可致越界读取
severity: MEDIUM
kind: lib
status: CLOSED
task: SAFE-01
gate: REST 通信门禁
gate_result: CLEARED
refs: code:native/include/hengyuan/transport_policy.hpp#validate_policy code:native/include/hengyuan/transport_policy.hpp#check_endpoint code:native/include/hengyuan/binance_private_rest.hpp#endpoint_permit pr:156@7a58b68
seg.code: PRESENT code:native/include/hengyuan/transport_policy.hpp#"count > kMaxEndpoints" code:native/include/hengyuan/binance_private_rest.hpp#endpoint_permit pr:156@7a58b68 -- contains() 的遍历钳制到数组容量，validate_policy 与 check_endpoint 拒绝超界计数；私有 REST 客户端的 7 个联网入口在签名、解析、连接之前先过 endpoint_permit()（PR #159 起它签发类型化的 EndpointPermit，联网协程只收许可、不收主机字符串）
seg.contract: PRESENT doc:docs/BINANCE_PRIVATE_REST_L4_SPEC.md#TransportPolicy bp:"任务 SAFE-01" -- 规格与任务已定义“发起连接前强制检查”
seg.fault: PRESENT:UT test:native/tests/test_transport_policy.cpp#CountAboveCapacityIsClampedNotWalked test:native/tests/test_transport_policy.cpp#RejectsEndpointCountAboveCapacity test:native/tests/test_binance_private_rest.cpp#SyncClockIsRefusedBeforeAnyNetworkAttempt -- 把“计数超界”与“白名单不含绑定主机”注入进去并断言被拒（FI-037 的端点一半；响应尺寸一半仍属 FI-037）
seg.test: PRESENT test:native/tests/test_transport_policy.cpp#EndpointCheckFailsClosedOnACorruptAllowlistEvenForAListedHost test:native/tests/test_binance_private_rest.cpp#BlockedEndpointFixture -- 4 个策略用例与 8 个接线用例；14 个突变体（钳制、两处上界、7 个联网入口各一、恒真、恒假、错主机）全部被预期用例杀死
seg.runtime: PRESENT run:"38046172981@7a58b686/ci-native.yml[native-build-test]" -- 合并后主干上真实成功的 CI Native run（GCC-14 Release 全量构建与测试）
seg.budget: NA -- 每个联网方法多一次最多 4 项的主机名比较，相对一次 TLS 握手可忽略
```

```ledger
id: P2-002
legacy: P2-002
title: 账户查询在凭据为空时解引用（唯一缺少空凭据守卫的公开 REST 方法）
severity: MEDIUM
kind: lib
status: CLOSED
task: SAFE-01
gate: REST 通信门禁
gate_result: CLEARED
refs: code:native/include/hengyuan/binance_private_rest.hpp#fetch_account test:native/tests/test_binance_private_rest.cpp#NullCredentialsFailsClosedEvenWithAFreshClock pr:156@7a58b68
seg.code: PRESENT code:native/include/hengyuan/binance_private_rest.hpp#fetch_account pr:156@7a58b68 -- fetch_account(out, cfg) 入口先判 creds_，与其余使用凭据的方法一致
seg.contract: PRESENT doc:docs/BINANCE_PRIVATE_REST_L4_SPEC.md#fetch_account bp:"任务 SAFE-01" -- 兄弟方法的“空凭据折叠为 NotSent”即合同
seg.fault: PRESENT:UT test:native/tests/test_binance_private_rest.cpp#NullCredentialsFailsClosedEvenWithAFreshClock -- 空凭据加上一份新鲜时钟（让无守卫的代码越过时钟门禁）后返回 SigningFailed，且 out 保持原样；去掉守卫的突变体被它杀死
seg.test: PRESENT test:native/tests/test_binance_private_rest.cpp#NullCredentialsFailsClosedEvenWithAFreshClock -- 同上，加 14 个突变体里的 M04
seg.runtime: PRESENT run:"38046172981@7a58b686/ci-native.yml[native-build-test]" -- 合并后主干上真实成功的 CI Native run
seg.budget: NA -- 一次指针判空，不增加可测的运行期成本
```

```ledger
id: P2-003
legacy: P2-003
title: 发单结果处理与交易所订单号校验
severity: MEDIUM
kind: lib
status: CLOSED
task: SAFE-06
gate: 下单状态转换
gate_result: CLEARED
refs: pr:298@5558830
seg.code: PRESENT code:native/include/hengyuan/live_submit_orchestrator.hpp#"switch (resp.outcome) {" code:native/include/hengyuan/live_submit_orchestrator.hpp#"resp.exchange_order_id <= 0" code:native/include/hengyuan/binance_private_rest.hpp#parse_submit_order_response -- 受理回执须包含正的交易所订单号和有效状态。未知结果及无效受理回执写为 Ambiguous，保留在途槽位和预留额度，持久写入确认后交给对账。新增枚举成员必须显式处理。
seg.contract: PRESENT doc:docs/SUBMITPORT_REAL_IMPLEMENTATION_SPEC.md#"Post-send result validation" bp:"任务 SAFE-06" -- 规定异常发单回执的持久化与对账顺序。
seg.fault: PRESENT:UT test:native/tests/test_live_submit_orchestrator.cpp#UnknownOutcomeValuesBecomeAmbiguousAndAreReconciled test:native/tests/test_live_submit_orchestrator.cpp#AnUnacknowledgedUnknownOutcomeIsPublishedNowhere -- 模拟未知结果及结果帧写入未确认，核对在途状态和对账发布。
seg.test: PRESENT test:native/tests/test_binance_private_rest.cpp#NonPositiveExchangeOrderIdIsNetworkError test:native/tests/test_live_submit_orchestrator.cpp#UnknownOutcomePersistsAmbiguousAsTheThirdFrameAndReopensWithoutNeverSent test:native/tests/test_account_risk_submit.cpp#FilledReplyWithoutExchangeOrderIdStaysAmbiguousAndKeepsExitReservation -- 核对订单号校验、重启恢复及受限退出的预留数量。
seg.runtime: PRESENT run:"45013300448@5558830ab/ci-native.yml[native-build-test]" -- 主分支合并提交上的 GCC-14 Release 构建及完整回归通过。
seg.budget: NA -- 回执校验使用整数和枚举比较，沿用已有的结果帧写入与对账发布。
```

```ledger
id: P2-004
legacy: P2-004
title: 熔断开关状态为普通非原子字段，缺跨重启持久化与发布次序
severity: MEDIUM
kind: live
status: REMEDIATING
task: SAFE-04
gate: 实盘发单风控
gate_result: BLOCKED
open: open:docs/HengYuan_v2_全自动量化实盘系统实施指南与TODOLIST.md#"目标主机的进程与主机重启验证待完成"
refs: code:native/include/hengyuan/kill_switch.hpp#KillSwitch test:native/tests/test_kill_switch.cpp#OnlyOperatorResetClears
seg.code: PRESENT code:native/include/hengyuan/durable_kill_switch.hpp#DurableKillSwitchStore -- 已接入持久状态恢复、限制发布与最终提交授权的排序
seg.contract: PRESENT doc:docs/SPEC_INVARIANTS.md#KillSwitch bp:"任务 SAFE-04" -- 任务已定义持久锁存与线性化次序
seg.fault: MISSING fi:FI-023=PARTIAL fi:FI-036=IMPLEMENTED -- 子进程恢复与形式化检查已通过，FI-036 已有 CI 线程检测运行记录；FI-023 的验证机重启记录已有（见演练记录），目标主机的重启保持锁定记录待补充
seg.test: PRESENT test:native/tests/test_durable_kill_switch.cpp#RestrictiveWriteKeepsReadersAvailableAndBlocksNormalClaims -- 覆盖写入未返回时的读与授权、重置发布和恢复
seg.runtime: MISSING doc:docs/drills/2026-11-29-safe-04-host-restart.md#"不能证明什么" -- 验证机（2 核，非目标主机）上一次真实主机重启后，锁存保持已验证；目标主机重启后的锁存验证待完成
seg.budget: MISSING code:native/tests/helpers/kill_switch_latency_probe.cpp#"write.trigger_us" -- 测量程序已有（kill_switch_latency_probe：真实同步落盘下 reset_persistent 与 trigger 的 p50/p95/p99/最大值，以及读线程在写入期间与空闲时读快照和最终授权的延迟分布），冒烟测试进 ctest；目标主机上的实测数据尚无，延迟预算的数字由 Owner 确定。2026-11-29 在 Windows 开发机上手动跑过一次作程序自检（写入 p50 约 3.4 ms），不是目标主机数据；2026-12-03 在远程 Linux 验证机（2 核虚拟机，ext4，非目标主机）上跑 5000 次、1 个读线程：reset 写入 p50 约 2.3 ms、p99 约 25.9 ms、最大约 33 ms，trigger 写入 p50 约 2.3 ms、p99 约 25.2 ms、最大约 31 ms；写入期间读快照 p99 不超过 119 ns、读最终授权 p99 不超过 111 ns，但这两项的最大值都约 27 ms，与写入的最大值同量级，原因未查明（2 核机器上写线程、读线程与主线程竞争核心时的调度延迟也会造成这种尾部，需要在目标主机上复核），同样不是目标主机数据
closure: SAFE-04 完成；FI-036 的线程检测压力日志与 FI-023 的重启保持锁定日志取得
```

```ledger
id: P2-005
legacy: P2-005
title: 订单跟踪器的轮询与超时计时接口不强制单调时钟
severity: MEDIUM
kind: lib
status: CLOSED
task: SAFE-06
gate: 订单跟踪器
gate_result: CLEARED
refs: pr:300@03004d8 code:native/include/hengyuan/order_tracker.hpp#reconcile_wall_now_ms test:native/tests/test_order_tracker.cpp#WallClockSteppingBackwardsNeverPostponesQuarantine
seg.code: PRESENT code:native/include/hengyuan/order_tracker.hpp#ReconcileTime code:native/include/hengyuan/order_tracker.hpp#"void note_polled(std::string_view coid, ReconcileTime now) noexcept {" -- track、note_polled、poll_once 的计时参数改为 steady_clock 毫秒时间点，传入挂钟或裸整数无法编译；poll_gate_closed 用 elapsed_since_ms 计算间隔。类型约束止于 poll_once：内部辅助函数 poll_gate_closed 等仍以 int64 毫秒接收其换算值（R-10 的 wall_now_ms 隔离判据不变）
seg.contract: PRESENT doc:docs/SPEC_INVARIANTS.md#OrderTracker bp:"任务 SAFE-06" -- 任务已定义单调时钟约束
seg.fault: PRESENT:UT test:native/tests/test_order_tracker.cpp#RetryWaitUsesSteadyTimeAcrossClockReversalAndWallClockSteps test:native/tests/test_order_tracker.cpp#RetryWaitDoesNotOverflowAcrossTimePointExtremes -- 注入时钟回拨与挂钟跳变，以及时间点取极值，核对重试等待不被延后也不溢出
seg.test: PRESENT test:native/tests/test_order_tracker.cpp#RetryWaitUsesSteadyTimeAcrossClockReversalAndWallClockSteps test:native/tests/test_order_tracker.cpp#RetryWaitDoesNotOverflowAcrossTimePointExtremes -- 轮询与退避计时的单调性与溢出边界
seg.runtime: PRESENT run:"45030024077@03004d8b4/ci-native.yml[native-build-test]" -- 主分支合并提交上的 GCC-14 Release 构建及完整回归通过。
seg.budget: NA -- 类型层面的约束，不增加运行期成本
```

```ledger
id: P2-006
legacy: P2-006
title: 声明为不抛异常的持久审计接收器构造函数在初始化列表里做字符串拼接
severity: MEDIUM
kind: lib
status: DEFERRED
gate: 鲁棒性优化
gate_result: DEFERRED
bkl: BKL-001
trigger: 启动持久层重构并引入固定大小静态预分配缓冲区时激活
open: open:native/include/hengyuan/durable_audit_sink.hpp#'rotation_log_store_(path + ".keyrotations"' open:native/include/hengyuan/control_plane_log_sink.hpp#'log_store_(path, path + ".cp.lock", path + ".cp.tip")' open:native/include/hengyuan/export_worker.hpp#'log_store_(path + ".unused_log", path + ".lock", path + ".tip")'
seg.code: MISSING -- 三处同形构造函数仍在 noexcept 初始化列表中拼接路径，分配失败将直接终止进程
seg.contract: MISSING -- 尚无静态预分配缓冲区的设计合同
seg.fault: MISSING -- 没有对应的 FI 编号
seg.test: MISSING -- 没有分配失败注入测试
seg.runtime: MISSING -- 未排期，无运行证据
seg.budget: MISSING -- 未排期
closure: 见解冻条件
```

```ledger
id: P2-007
legacy: P2-007
title: 代码扫描曾被短路空绿；Python 通道缺综合覆盖率门禁
severity: MEDIUM
kind: build
status: CLOSED
gate: CI 增强
gate_result: CLEARED
bkl: BKL-002
trigger: 仓库转为公开或获得高级安全授权时激活——条件已满足（仓库 2026-09-30 公开，默认配置 CodeQL 2026-10-01 启用）；剩余 Python 综合覆盖率门禁
refs: pr:310@015d17c pr:132@826f7f36f pr:127@819844e19 pr:128@eb0250f19 pr:137@e75316caf
seg.code: PRESENT code:.github/workflows/ci-python.yml#"--cov" code:py_core/pyproject.toml#fail_under code:py_core/requirements.txt#pytest-cov -- 代码扫描部分已落地（默认配置 CodeQL，自带高级配置已于 PR #132 移除）；Python 通道现在测量分支覆盖率并在低于 fail_under 时失败
seg.contract: PRESENT doc:docs/REQUIRED_CHECKS_RUNBOOK.md#CodeQL code:py_core/pyproject.toml#fail_under -- 必需检查与 CodeQL 的契约见 runbook 与蓝图 2.2.3；覆盖率阈值合同在 pyproject.toml 的 fail_under（Owner 于 2026-11-25 定为 90，口径：库代码，排除 tests/ 与 tools/）
seg.fault: NA -- 构建与 CI 配置缺陷，没有运行期故障路径
seg.test: PRESENT test:py_core/tests/test_coverage_gate_config.py#test_fail_under_is_not_below_the_floor_the_owner_set test:py_core/tests/test_coverage_gate_config.py#test_ci_python_workflow_runs_pytest_with_cov -- 配置回归保护：fail_under 不得低于 90、--cov 必须在 CI 命令里且不得被 --cov-fail-under 或 --no-cov 覆盖、分支覆盖与 source 保持整个目录、omit 只能是 tests/tools/环境目录、coverage 与 pytest-cov 在锁文件里带哈希；六种破坏（降阈值、去 --cov、命令行覆盖阈值、扩大 omit、收窄 source、删 pin）都被抓到
seg.runtime: PRESENT run:"45615056999@015d17c08/ci-python.yml[py_core: pytest]" -- 主分支合并提交上的 py_core: pytest 带覆盖率门禁通过：Required test coverage of 90.0% reached，总覆盖率 92.79%（库代码，排除 tests/ 与 tools/）。
seg.budget: NA -- 覆盖率运行使测试步骤增加约 10 秒，不构成预算问题
```

```ledger
id: P2-008
legacy: P2-008
title: Windows 平台缺少目录联接与重解析点防穿透专项测试
severity: MEDIUM
kind: lib
status: CLOSED
task: REM-0.1
gate: 平台安全测试
gate_result: CLEARED
bkl: BKL-003
refs: pr:306@82f4351 code:native/include/hengyuan/windows_native_io.hpp#open_directory code:native/include/hengyuan/compaction_lease.hpp#RejectedSymlinkOrReparse
seg.code: PRESENT code:native/include/hengyuan/windows_native_io.hpp#open_directory code:native/include/hengyuan/compaction_lease.hpp#RejectedSymlinkOrReparse code:native/include/hengyuan/env_loader.hpp#FILE_ATTRIBUTE_REPARSE_POINT -- 原语层与租约层都拒绝重解析点
seg.contract: PRESENT code:native/include/hengyuan/windows_native_io.hpp#RejectedReparsePoint -- 原语的返回值即合同；租约层把它映射为 RejectedSymlinkOrReparse
seg.fault: PRESENT:UT test:native/tests/test_windows_native_io.cpp#RejectsDirectoryJunction test:native/tests/test_compaction_lease.cpp#AcquireRejectsALinkedCandidateDirectoryAndTouchesNothingBehindIt -- 真实 NTFS 目录联接：原语层断言 open_directory 返回 RejectedReparsePoint，租约层断言 acquire 返回 RejectedSymlinkOrReparse 且链接指向的目录里没有被创建任何文件；租约层用例在 POSIX 上用符号链接走同一断言；两个变异体被杀死
seg.test: PRESENT test:native/tests/test_windows_native_io.cpp#RejectsDirectoryJunction test:native/tests/test_compaction_lease.cpp#AcquireRejectsALinkedCandidateDirectoryAndTouchesNothingBehindIt -- 原语层与租约层各有端到端的联接用例；创建链接失败是断言失败而不是跳过；控制面层没有单独的联接用例
seg.runtime: PRESENT run:"45400328252@82f435174/ci-native.yml[native: windows-msvc]" -- 主分支合并提交上的 MSVC Release 构建（/W4 /WX /permissive-）与完整回归通过，其中两个联接用例各通过一次，且防跳过步骤确认它们没有被 GTEST_SKIP 放过。
seg.budget: NA -- 测试覆盖项，不改变运行期路径
```

```ledger
id: P2-009
legacy: P2-009
title: CI Native 缺少机械强制的多平台与 Sanitizer 门禁
severity: MEDIUM
kind: build
status: REMEDIATING
task: REM-0.1
gate: 全项目研发准入
gate_result: BLOCKED
open: open:.github/workflows/ci-native.yml#"needs: [changes, native-build-test]"
refs: pr:110@5aa42428d pr:137@e75316caf pr:126@a6739fa1a pr:129@d401ed78e
seg.code: MISSING code:.github/workflows/ci-native.yml#"windows-msvc" code:.github/workflows/ci-native-sanitizers.yml#"branches: [master]" -- 已新增 native: windows-msvc 作业（REM-0.1），它不在 native: gate 的 needs 里，也不是必需检查：Owner 于 2026-11-28 认为每个 PR 都等它会让等待翻倍，改为关键节点再确认；Sanitizer 通道现在在合入 master 且改动 native/** 之后自动触发，不在 PR 上、不是必需检查
seg.contract: PRESENT doc:docs/REQUIRED_CHECKS_RUNBOOK.md#gate bp:"任务 REM-0.1" -- 必需检查与 gate 汇总的契约见 runbook；REM-0.1 定义了覆盖矩阵
seg.fault: NA -- 构建与 CI 配置缺陷，没有运行期故障路径；Sanitizer 作业内的两个负控另行证明检测有效
seg.test: MISSING -- MSVC 构建测试作业已在主分支上成功运行（见 seg.runtime），但它不在 native: gate 内，也不是必需检查；Sanitizer 不是每次提交触发
seg.runtime: PRESENT run:37586509738@e75316caf/ci-native.yml run:"45400328252@82f435174/ci-native.yml[native: windows-msvc]" run:"37258555091@d401ed78e/ci-native-sanitizers.yml[ASan+UBSan: full suite]" run:"46150177240@a9a20e4e4/ci-native-sanitizers.yml[ASan+UBSan: full suite]" -- 已有真实成功的 CI Native、Windows 与 Sanitizer run（见引用）；合入 master 后由 push 自动触发的第一次 Sanitizer 主干运行（a9a20e4）三个作业（ARM64、TSan、ASan+UBSan）均 success
seg.budget: PRESENT run:"37258555091@d401ed78e/ci-native-sanitizers.yml[ASan+UBSan: full suite]" -- 实测：ASan+UBSan 28.5 分钟（上限 90）、TSan 1.0 分钟（上限 25，只构建并发目标）、ARM64 1.4 分钟；每次提交触发的预算前提尚待评估
closure: REM-0.1 新增 Windows 与 MSVC 必需作业，Sanitizer 在预算前提下改为每次提交触发
```

```ledger
id: P3-001
legacy: P3-001
title: 交易记录器使用裸文件打开与格式化写入，缺跨平台文件锁保护
severity: LOW
kind: lib
status: DEFERRED
gate: 日志健壮性
gate_result: DEFERRED
bkl: BKL-004
trigger: 交易记录器迁移至跨平台独占文件 I/O 时激活，可复用持久日志存储中的既有实现
open: open:native/include/hengyuan/trade_logger.hpp#'std::fopen(path.c_str(), "w")' open:native/src/binance_dry_run_demo.cpp#TradeLogger
refs: code:native/include/hengyuan/durable_log_store.hpp#flock
seg.code: MISSING -- TradeLogger 仍用 std::fopen 与 fprintf，没有锁；它只被 binance_dry_run_demo 使用，不在交易路径上；可复用的跨平台锁在 durable_log_store.hpp
seg.contract: MISSING -- 尚无独占文件 I/O 的合同
seg.fault: MISSING -- 没有对应的 FI 编号
seg.test: MISSING -- 没有并发写入测试
seg.runtime: MISSING -- 未排期
seg.budget: MISSING -- 未排期
closure: 见解冻条件
```

```ledger
id: P3-002
legacy: P3-002
title: 外部动作与依赖采用浮动主版本标签，缺少摘要锁死
severity: LOW
kind: build
status: DEFERRED
gate: 供应链安全
gate_result: DEFERRED
bkl: BKL-005
trigger: 执行生产环境供应链依赖锁死时激活
open: open:.github/workflows/ci-python.yml#"pip install ruff" open:.github/workflows/ci-recorder.yml#"pytest>=8"
refs: code:.github/dependabot.yml#github-actions
seg.code: MISSING -- GitHub Actions、FetchContent 依赖与 py_core/requirements.txt 已固定到摘要；CI 里不带版本的 pip install ruff（ci-python.yml）与 pytest>=8 ruff（ci-recorder.yml）仍浮动，apt 包与两个 pyproject.toml 的浮动区间也是；Dependabot 只监控 github-actions
seg.contract: MISSING -- 只有 py_core/requirements.txt 头部注释写了哈希的选取与升级办法，没有覆盖 Actions 与 FetchContent 的依赖锁死策略文件
seg.fault: NA -- 供应链配置缺陷，没有运行期故障路径
seg.test: MISSING -- 没有校验锁死状态的检查
seg.runtime: MISSING -- 未排期
seg.budget: NA -- 摘要固定不改变运行期成本
closure: 见解冻条件
```

### 4.2 补充审计（蓝图 4.3）

```ledger
id: SUPP-001
legacy: BUILD-TSAN-GUARD
title: 构建缺少对线程检测运行环境的统一守卫（三个线程相关目标曾静默跳过 TSan）
severity: MEDIUM
kind: build
status: CLOSED
gate: 无（蓝图 4.3 不登记阻塞门禁）
gate_result: CLEARED
refs: code:native/CMakeLists.txt#"AUDIT BUILD-TSAN-GUARD-001" pr:60@b1107a291
seg.code: PRESENT code:native/CMakeLists.txt#CMAKE_CROSSCOMPILING_EMULATOR code:native/CMakeLists.txt#"AUDIT BUILD-TSAN-GUARD-001" -- 逐目标的重复设置收口为一个全局变量，新建目标自动继承；三个曾漏设的目标因此补齐
seg.contract: PRESENT doc:native/cmake/Sanitizers.cmake#"-DHY_SANITIZER=thread" -- 构建脚本头注释定义 HY_SANITIZER 取值与互斥语义
seg.fault: NA -- 构建配置缺陷，没有运行期故障路径；同作业的两个 TSan 负控负责证明检测仍然有效
seg.test: PRESENT test:native/tests/tsan_control_relaxed_ring.cpp#main test:native/tests/tsan_control_export_worker_dual_consumer.cpp#main -- 两个负控必须在 TSan 下失败，由 TSan 作业判定
seg.runtime: PRESENT run:"37258555091@d401ed78e/ci-native-sanitizers.yml[TSan: concurrency tests]" -- 真实成功的 Sanitizer run：TSan 作业的步骤记录里，并发测试与两个负控步骤（TSan 必须报出被注入的竞争）均为 success
seg.budget: PRESENT run:"37258555091@d401ed78e/ci-native-sanitizers.yml[ASan+UBSan: full suite]" -- TSan 作业 1.0 分钟（上限 25，只构建并发目标），ASan+UBSan 28.5 分钟（上限 90）
```

```ledger
id: SUPP-002
legacy: CLOCKPAIR-API
title: 时钟读数对 API 的整型与时间类型混用（两个独立来源的时间戳可被拼成一对）
severity: MEDIUM
kind: type
status: CLOSED
gate: 无（蓝图 4.3 不登记阻塞门禁）
gate_result: CLEARED
refs: code:native/include/hengyuan/binance_clock_sync.hpp#"AUDIT L4-CLOCKPAIR-API-002" pr:60@b1107a291
seg.code: PRESENT code:native/include/hengyuan/binance_clock_sync.hpp#ClockPairSample code:native/include/hengyuan/binance_clock_sync.hpp#fetch_clock_pair -- ClockPairSample 改为非聚合类型，构造只经 fetch_clock_pair 与测试钩子
seg.contract: PRESENT code:native/include/hengyuan/binance_clock_sync.hpp#"Construction is now restricted to fetch_clock_pair()" doc:docs/BINANCE_PRIVATE_REST_L4_SPEC.md#ClockOffsetPublisher -- 头文件注释与规格 2.2 定义构造约束
seg.fault: NA -- 编译期封闭：调用方无法用两个独立来源的整型拼出一对，故障在类型层面不可构造
seg.test: PRESENT test:native/tests/test_binance_clock_sync.cpp#is_aggregate_v test:native/tests/test_binance_clock_sync.cpp#NormalRttComputesCorrectly -- static_assert(!std::is_aggregate_v<ClockPairSample>) 在每次编译时执行，ComputeClockOffset 用例在每次 CI 中运行
seg.runtime: NA -- 纯类型与纯函数逻辑，无外部 I/O 与崩溃恢复路径
seg.budget: NA -- 头文件内联的类型约束，无运行期成本
```

```ledger
id: SUPP-003
legacy: LOCK-ORDER
title: 凭据缓冲区必须先加锁、后写入密钥（冻结原文把位置写成 ClockSync，见第 3 节第 3 条）
severity: MEDIUM
kind: lib
status: CLOSED
gate: 无（蓝图 4.3 不登记阻塞门禁）
gate_result: CLEARED
refs: code:native/include/hengyuan/binance_signer.hpp#"AUDIT L4-LOCK-ORDER-003" code:native/include/hengyuan/binance_environment.hpp#"AUDIT L4-LOCK-ORDER-003" pr:60@b1107a291
seg.code: PRESENT code:native/include/hengyuan/binance_signer.hpp#"AUDIT L4-LOCK-ORDER-003" code:native/include/hengyuan/binance_environment.hpp#"AUDIT L4-LOCK-ORDER-003" -- 缓冲区在仍为全零时先 mlock 或 VirtualLock，再复制密钥
seg.contract: PRESENT code:native/include/hengyuan/binance_signer.hpp#"Locking empty memory first and only" -- 头文件注释写明次序约束
seg.fault: PRESENT:UT test:native/tests/test_binance_signer.cpp#LockSeesEmptyBufferBeforeSecretIsWritten test:native/tests/test_binance_environment.cpp#LockSeesEmptyBuffersBeforeCredentialsAreWritten -- 注入加锁桩，断言每次复制都发生在加锁成功之后
seg.test: PRESENT test:native/tests/test_binance_signer.cpp#StubPairingFailurePath test:native/tests/test_binance_environment.cpp#LockFailurePathWipesAndReportsError test:native/tests/test_binance_signer.cpp#RealSyscallSmoke -- 加锁失败路径清零并报错；真实系统调用只有冒烟用例
seg.runtime: PRESENT run:37586509738@e75316caf/ci-native.yml -- GCC-14 Release 全量 ctest（含上述用例）；Windows 的 VirtualLock 路径只在本机 MSVC 构建执行，CI 没有 Windows 作业
seg.budget: NA -- 凭据装载发生在进程启动期，一次性加锁与写入，不在热路径，次序调整不增加调用次数
```

```ledger
id: SUPP-004
legacy: RESERVED-PARAM
title: 查询签名未拦截调用方传入的保留参数（timestamp、signature）
severity: HIGH
kind: lib
status: CLOSED
gate: 无（蓝图 4.3 不登记阻塞门禁）
gate_result: CLEARED
refs: code:native/include/hengyuan/binance_environment.hpp#"AUDIT L4-RESERVED-PARAM-004" pr:60@b1107a291
seg.code: PRESENT code:native/include/hengyuan/binance_query_signing.hpp#is_reserved_query_key code:native/include/hengyuan/binance_query_signing.hpp#"detail::is_reserved_query_key(kv.first)" code:native/include/hengyuan/binance_environment.hpp#ReservedParamName -- 判定函数与强制调用点都存在，命中即返回 ReservedParamName
seg.contract: PRESENT code:native/include/hengyuan/binance_query_signing.hpp#"those two are appended by build_signed_query()" -- 头文件注释定义：timestamp 与 signature 只能由签名器自己追加
seg.fault: PRESENT:UT test:native/tests/test_binance_query_signing.cpp#RejectsReservedTimestampKey test:native/tests/test_binance_query_signing.cpp#RejectsReservedSignatureKey -- 调用方传入保留键必须被拒
seg.test: PRESENT test:native/tests/test_binance_query_signing.cpp#RejectsReservedTimestampKey test:native/tests/test_binance_query_signing.cpp#RejectsReservedSignatureKey test:native/tests/test_binance_query_signing.cpp#PercentEncodesKeyToo -- 键与值都做百分号编码
seg.runtime: PRESENT run:37586509738@e75316caf/ci-native.yml -- GCC-14 Release 全量 ctest
seg.budget: NA -- 请求构造路径（非行情热路径）上对少量键做常数次字符串比较
```

```ledger
id: SUPP-005
legacy: BINDING-REF
title: EnvironmentBinding 引用悬挂（冻结原文写作“pybind11 绑定”，见第 3 节第 3 条）
severity: HIGH
kind: type
status: CLOSED
gate: 无（蓝图 4.3 不登记阻塞门禁）
gate_result: CLEARED
refs: code:native/include/hengyuan/binance_environment.hpp#"AUDIT L4-BINDING-REF-005" pr:60@b1107a291
seg.code: PRESENT code:native/include/hengyuan/binance_environment.hpp#"AUDIT L4-BINDING-REF-005" code:native/include/hengyuan/binance_environment.hpp#load_and_bind_credentials -- 成员 binding_ 与仅为其而设的删除右值重载已移除，BoundHmacCredentials 不再保存对 EnvironmentBinding 的引用
seg.contract: PRESENT code:native/include/hengyuan/binance_environment.hpp#"this used to take `const EnvironmentBinding&`" -- 头文件注释记录了修复前后的生命周期合同
seg.fault: NA -- 编译期封闭：悬挂引用的来源（保存引用的成员）已删除，故障在类型层面不可构造
seg.test: PRESENT test:native/tests/test_binance_environment.cpp#AcceptsTemporaryEnvironmentBinding -- 修复前传入临时对象无法编译，现在必须编译并成功
seg.runtime: NA -- 类型层面的生命周期约束，无运行期路径
seg.budget: NA -- 删除成员，运行期成本只减不增
```

```ledger
id: SUPP-006
legacy: DOC-DRIFT-1
title: L4 规格与 ClockSync 实现细节漂移
severity: LOW
kind: doc
status: CLOSED
gate: 无（蓝图 4.3 不登记阻塞门禁）
gate_result: CLEARED
refs: pr:8@67d30ffbd pr:60@b1107a291
seg.code: PRESENT code:native/include/hengyuan/binance_clock_sync.hpp#"kOffsetTtlMs = 5 * 60 * 1000" code:native/include/hengyuan/binance_clock_sync.hpp#"mutable std::mutex mu_" code:native/include/hengyuan/transport_policy.hpp#"recv_window_ms{5000}" -- 规格 2.2 中可核对的三处细节对应的代码常量
seg.contract: PRESENT doc:docs/BINANCE_PRIVATE_REST_L4_SPEC.md#"fresh for 5 minutes" doc:docs/BINANCE_PRIVATE_REST_L4_SPEC.md#"mutex-guarded" doc:docs/BINANCE_PRIVATE_REST_L4_SPEC.md#"(currently defaults to 5000ms)" -- 规格 2.2 的三处文字与上面的代码常量一致
seg.fault: NA -- 纯文档校准，无运行期故障路径
seg.test: NA -- 一致性由本清单的 doc: 与 code: 引用在每次核对时检查
seg.runtime: NA -- 纯文档校准，无执行路径
seg.budget: NA -- 纯文档校准，无运行期成本
```

```ledger
id: SUPP-007
legacy: DOC-DRIFT-2
title: 查询签名字符集编码规则的文档说明漂移
severity: LOW
kind: doc
status: CLOSED
gate: 无（蓝图 4.3 不登记阻塞门禁）
gate_result: CLEARED
refs: pr:5@5f0b78ac2 pr:60@b1107a291
seg.code: PRESENT code:native/include/hengyuan/binance_query_signing.hpp#is_unreserved code:native/include/hengyuan/binance_query_signing.hpp#append_percent_encoded -- 非保留字符集 A-Za-z0-9-._~ 之外一律百分号编码
seg.contract: PRESENT doc:docs/BINANCE_PRIVATE_REST_L4_SPEC.md#"A-Za-z0-9-._~" -- 规格 2 的编码规则与代码一致
seg.fault: NA -- 纯文档校准，无运行期故障路径
seg.test: NA -- 一致性由本清单的 doc: 与 code: 引用在每次核对时检查；编码行为本身由 SUPP-009 的单测覆盖
seg.runtime: NA -- 纯文档校准，无执行路径
seg.budget: NA -- 纯文档校准，无运行期成本
```

```ledger
id: SUPP-008
legacy: GITIGNORE
title: 忽略规则未覆盖测试数据与中间产物
severity: LOW
kind: doc
status: CLOSED
gate: 无（蓝图 4.3 不登记阻塞门禁）
gate_result: CLEARED
refs: pr:60@b1107a291 pr:116@0c33f9437
seg.code: PRESENT code:.gitignore#"*.obj" code:.gitignore#"*.o" -- 对象文件规则 *.obj、*.o 由 PR #116 补入
seg.contract: PRESENT doc:.gitignore#"# Build artifacts" -- .gitignore 自身即规则的唯一合同
seg.fault: NA -- 纯文本配置，无运行期故障路径
seg.test: PRESENT ignored:scratch.obj ignored:scratch.o ignored:native/build-msvc/CMakeCache.txt -- git check-ignore 在每次核对时执行
seg.runtime: NA -- 纯文本配置，无执行路径
seg.budget: NA -- 纯文本配置，无运行期成本
```

```ledger
id: SUPP-009
legacy: TEST-GAP
title: 缺少空载荷与极值特殊字符的签名单测
severity: MEDIUM
kind: lib
status: CLOSED
gate: 无（蓝图 4.3 不登记阻塞门禁）
gate_result: CLEARED
refs: pr:60@b1107a291
seg.code: PRESENT code:native/include/hengyuan/binance_signer.hpp#"payload.empty()" code:native/include/hengyuan/binance_query_signing.hpp#kMaxQueryLen code:native/include/hengyuan/binance_query_signing.hpp#append_percent_encoded -- 被补测的三个行为：空载荷拒签、查询串长度上界、百分号编码
seg.contract: PRESENT code:native/include/hengyuan/binance_signer.hpp#"Fail-closed: returns empty span on any error" doc:docs/BINANCE_PRIVATE_REST_L4_SPEC.md#percent-encoded -- 签名器失败即关闭；规格要求签名前先编码
seg.fault: PRESENT:UT test:native/tests/test_binance_signer.cpp#EmptyPayloadRefused test:native/tests/test_binance_query_signing.cpp#OneByteOverMaxLengthFails test:native/tests/test_binance_query_signing.cpp#EmptyCanonicalQueryRejected -- 空载荷与超长查询串必须被拒
seg.test: PRESENT test:native/tests/test_binance_query_signing.cpp#PercentEncodesReservedCharacters test:native/tests/test_binance_query_signing.cpp#MaxLengthBoundarySucceeds test:native/tests/test_binance_signer.cpp#EmptySecretFails -- 极值与特殊字符的边界向量
seg.runtime: PRESENT run:37586509738@e75316caf/ci-native.yml -- GCC-14 Release 全量 ctest
seg.budget: NA -- 测试补全，不改变运行期代码路径
```

### 4.3 故障用例（蓝图第 7 卷）

全部 `result: NOT_RUN`、`gate_result: BLOCKED`，`baseline` 为主干 `6cb56bd`。`note` 行是裁定的一句话理由。

```ledger
id: FI-001
title: 网络发送前进程被强杀
gate_tag: PRE_D3
scope: 按产品
stage: 1A
level: L1
status: PARTIAL
result: NOT_RUN
gate_result: BLOCKED
baseline: 9ed492c
open: open:native/src/live_submit_preflight_harness.cpp#"scratch_store_cleanup.emplace(durable_audit_path);"
refs: test:native/tests/test_live_submit_orchestrator.cpp#AuditWriteNotAckedAtIntentGate test:native/tests/test_live_submit_orchestrator.cpp#HappyPathDurableAuditSequence test:native/tests/test_live_submit_orchestrator.cpp#DurableAuditPortNotWiredFailsClosedAtIntentGate test:native/tests/test_durable_audit_sink.cpp#TornTailAfterAnIntentOnlyOrderLeavesAnOrphanNotACheckpoint test:native/tests/test_startup_recovery.cpp#AnIntentOnlyOrderIsNeitherRegisteredNorReconciledAndStartupReachesReady test:native/tests/test_live_submit_orchestrator.cpp#NothingIsSentWhenThePreparedAckFails pr:172@6a3cd87 test:native/CMakeLists.txt#OrderSubmitCrashAfterIntent test:native/CMakeLists.txt#OrderSubmitCrashAfterPrepared test:native/CMakeLists.txt#OrderSubmitForcedKill pr:441@86111f9 run:"53117597231@86111f92f/ci-native.yml[native-build-test]"
note: 发送前的意图落盘、写不进就不发单已有单测。2026-12-26 增加进程退出类崩溃测试（真实 orchestrate_submit、真实 DurableAuditSink 与其恢复扫描、apply_recovery、启动恢复与重连屏障；提交与查询端口是本地伪端口；退出方式是 std::_Exit，在依赖注入的端口里触发，不改生产代码）：Intent 落盘后退出，新进程回放为 Clean、只有一个 Intent 孤儿、零发送、零查询、启动恢复到 Ready，再重启一次结果相同。Prepared 落盘后、进入提交端口之前退出也属于“发送前”，但此时日志并不干净：进程分不清它和“已发送”，按设计恢复为 Ambiguous、零发送，查询得不到结果就一直未知，超过硬上限后持久升级人工，再重启仍不发单。2026-12-31 增加外部强杀测试 OrderSubmitForcedKill：子进程在持久日志上连续下单（本地伪端口，回复即成交），由父进程到时从外部强杀并等它退出（POSIX 为 SIGKILL，Windows 为 TerminateProcess），杀的时刻不由子进程选；新进程核对每笔进过提交端口的订单都有已落盘的 Prepared、日志状态只会是 Clean 或 Recovered、至多一笔未结订单且经查询落定或保持未知、不重发。强杀不是断电：已写数据仍在操作系统缓存里；没有任何常驻进程在持久存储上运行启动恢复；2026-12-31 主干 CI Native 运行通过（含本用例引用的进程级测试）。
```

```ledger
id: FI-002
title: 网络发送后、收到确认前崩溃
gate_tag: PRE_D3
scope: 按产品
stage: 1A
level: L1
status: PARTIAL
result: NOT_RUN
gate_result: BLOCKED
baseline: 9ed492c
open: open:native/src/live_submit_preflight_harness.cpp#"scratch_store_cleanup.emplace(durable_audit_path);"
refs: test:native/CMakeLists.txt#OrderSubmitCrashAfterSend test:native/CMakeLists.txt#OrderSubmitCrashAfterPrepared test:native/CMakeLists.txt#OrderSubmitForcedKill pr:441@86111f9 run:"53117597231@86111f92f/ci-native.yml[native-build-test]"
note: 2026-12-26 增加进程退出类崩溃测试：伪提交端口记下这次发送后以 std::_Exit 退出（没有任何回复到达调用方），新进程在同一存储上回放为 Recovered、订单 Ambiguous、占住在途槽位；对账屏障未对账前新订单与同一意图都被拒（NotReady），绕过屏障时同一意图仍被恢复出的槽位拒绝；按同一 clientOrderId 查询，查询无结果的两次重启都保持未知且日志一帧不增；只有查询给出 Filled 后才持久落定、释放槽位、成交计一次；提交端口自始至终只进入一次。交易所、查询与私网流都是脚本化的本地伪实现，没有对真实交易所验证；2026-12-31 增加外部强杀测试 OrderSubmitForcedKill：子进程在持久日志上连续下单（本地伪端口，回复即成交），由父进程到时从外部强杀并等它退出（POSIX 为 SIGKILL，Windows 为 TerminateProcess），杀的时刻不由子进程选；新进程核对每笔进过提交端口的订单都有已落盘的 Prepared、日志状态只会是 Clean 或 Recovered、至多一笔未结订单且经查询落定或保持未知、不重发。强杀不是断电：已写数据仍在操作系统缓存里；没有常驻进程在持久存储上运行启动恢复（撤单专用模式之外）；2026-12-31 主干 CI Native 运行通过（含本用例引用的进程级测试）。
```

```ledger
id: FI-003
title: 收到确认后、状态迁移持久化前崩溃
gate_tag: PRE_D3
scope: 按产品
stage: 1A
level: L1
status: PARTIAL
result: NOT_RUN
gate_result: BLOCKED
baseline: 9ed492c
open: open:native/src/live_submit_preflight_harness.cpp#"scratch_store_cleanup.emplace(durable_audit_path);"
refs: test:native/CMakeLists.txt#OrderSubmitCrashAfterPartialFillReply test:native/CMakeLists.txt#OrderSubmitCrashAfterFilledReply test:native/CMakeLists.txt#OrderSubmitForcedKill pr:441@86111f9 run:"53117597231@86111f92f/ci-native.yml[native-build-test]"
note: 2026-12-26 增加进程退出类崩溃测试：回复（部分成交 4/10，或全部成交）已到达、结果帧写入之前以 std::_Exit 退出，新进程恢复出的订单是 Ambiguous、没有交易所订单号与成交量；重启后按客户端订单号查询，把状态、累计成交与交易所订单号持久补全，成交只计一次；部分成交的订单保持占槽，再重启后从日志恢复出补全过的值并继续对账到终态，持仓不重复累计；提交端口只进入一次。查询端口是本地伪实现；2026-12-31 增加外部强杀测试 OrderSubmitForcedKill：子进程在持久日志上连续下单（本地伪端口，回复即成交），由父进程到时从外部强杀并等它退出（POSIX 为 SIGKILL，Windows 为 TerminateProcess），杀的时刻不由子进程选；新进程核对每笔进过提交端口的订单都有已落盘的 Prepared、日志状态只会是 Clean 或 Recovered、至多一笔未结订单且经查询落定或保持未知、不重发。强杀不是断电：已写数据仍在操作系统缓存里；2026-12-31 主干 CI Native 运行通过（含本用例引用的进程级测试）。
```

```ledger
id: FI-004
title: 预写日志尾部损坏
gate_tag: PRE_D3
scope: 全部
stage: 0 与 1A
level: L1
status: PARTIAL
result: NOT_RUN
gate_result: BLOCKED
baseline: 0758969
open: open:native/src/live_submit_preflight_harness.cpp#"scratch_store_cleanup.emplace(durable_audit_path);"
refs: test:native/tests/test_durable_audit_sink.cpp#TornTailWriteDiscardsOnlyTheIncompleteRecord test:native/tests/test_durable_audit_sink.cpp#TornTailUnderSixBytesIsRecoveredNotCorrupt test:native/tests/test_durable_audit_sink.cpp#AnchorAheadOfTruncatedLogIsCorruptTailDeletion test:native/tests/test_startup_recovery.cpp#EachUnhealthyDurableLogConditionDegradesWithItsOwnReason test:native/tests/test_durable_audit_sink.cpp#EveryTornPrefixLengthIsCutAndTheLogKeepsGrowing test:native/tests/test_durable_audit_sink.cpp#ACompleteButWrongFrameIsCorruptAndNothingBehindItIsCut test:native/tests/test_durable_audit_sink.cpp#AnAnchorAheadOfTheLogTogetherWithATornTailIsCorruptAndNothingIsCut test:native/tests/test_control_plane_log_sink.cpp#EveryTornPrefixLengthIsCutAndTheLogKeepsGrowing test:native/tests/test_durable_log_store.cpp#DiscardTornTailRefusesATailOfAWholeFrameOrMoreAndLeavesTheBytes pr:177@0758969
note: 撕裂尾部与尾部被删能被恢复扫描区分并拒绝，不健康的日志状态在恢复状态机里各有降级原因；PR #177 起撕裂尾部在锚点校验通过之后被物理截断（真实日志上验证第二帧的每个撕裂前缀长度：截断后下一次追加落在帧边界，再重启仍可回放），完整但错误的帧与锚点超前于日志的尾部删除一字节不动、整本日志 Corrupt，截断被操作系统拒绝则围栏；撤单专用模式拒绝被围栏的持久日志。常规交易的增仓限制与恢复报告仍需运行验证。
```

```ledger
id: FI-005
title: 常规磁盘满或同步失败
gate_tag: PRE_D3
scope: 全部
stage: 1A
level: L1
status: PARTIAL
result: NOT_RUN
gate_result: BLOCKED
baseline: 6cb56bd
open: absent:native/include/hengyuan/durable_log_store.hpp#reserve
refs: test:native/tests/test_durable_log_store.cpp#AppendAndFsyncOnDevFullIsClassifiedDiskFull code:native/include/hengyuan/durable_audit_sink.hpp#"FenceReason::DiskFull"
note: 复验改判（NOT_TESTABLE_YET → PARTIAL）：真实的 /dev/full 写入失败被分类为 DiskFull，持久审计接收器据此失败即关闭（栅栏）；“保留空间只给应急退出与应急撤单”不存在。
```

```ledger
id: FI-006
title: 交易所返回 5xx 或超时码
gate_tag: PRE_D3
scope: 按产品
stage: 1A
level: L1
status: PARTIAL
result: NOT_RUN
gate_result: BLOCKED
baseline: 6cb56bd
open: absent:native/include/hengyuan/binance_private_rest.hpp#-1007
refs: test:native/tests/test_live_submit_orchestrator.cpp#SubmitTimeoutAmbiguous test:native/tests/test_live_submit_orchestrator.cpp#TimeoutPushesToReconcileRing test:native/tests/test_binance_private_rest.cpp#MalformedJsonIsNetworkError code:native/include/hengyuan/binance_private_rest.hpp#"Any non-2xx HTTP status is NetworkError" test:native/tests/test_submit_fault_replies_wire.cpp#Http503TimeoutCodeIsSettledByQuery test:native/tests/test_submit_fault_replies_wire.cpp#Http400TimeoutCodeIsNotARejection test:native/tests/test_submit_fault_replies_wire.cpp#NoAnswerBeforeTheReadTimeoutIsSettledByQuery
note: 任何非 2xx 与解析失败都折叠为 NetworkError，进入 Ambiguous 并推入对账环，不会重发——偏保守；唯一的例外是 HTTP 400 加 SUBMITPORT 规格 §4.4.1 白名单里的码（PR #382），那是确定的 Rejected，5xx 与 -1007 不在其内；代码里没有对 5xx 与 -1007 的显式区分。2026-12-31 增加定向查询的端到端测试（真实 orchestrate_submit、组合 SubmitPort 与私有 REST 客户端、本地 TLS 交易所、poll_once 与持久优先对账发布器；持久端口是测试替身，对账时钟是虚拟的）：POST 得到 500、502、503、504、带 -1007 的 400、非 JSON 的 200 或读超时后，订单记为未知并占槽，同一意图被 DuplicateInFlight 拒绝；先后两次无用的查询回复（-2013、503）不写帧、不放槽；查询给出结果后只落定一次、成交计一次，POST 始终一次。
```

```ledger
id: FI-007
title: 网络重置或掉线
gate_tag: PRE_D3
scope: 按产品
stage: 1A
level: L1
status: PARTIAL
result: NOT_RUN
gate_result: BLOCKED
baseline: 6cb56bd
open: absent:native/include/hengyuan/kill_switch.hpp#disconnect
refs: test:native/tests/test_live_submit_orchestrator.cpp#SubmitNetworkErrorAmbiguous test:native/tests/test_live_submit_orchestrator.cpp#NetworkErrorPushesToReconcileRing test:native/tests/test_submit_fault_replies_wire.cpp#ADroppedConnectionIsSettledByQuery test:native/tests/test_submit_fault_replies_wire.cpp#ACutBodyIsSettledByQuery test:native/tests/test_submit_fault_replies_wire.cpp#BytesThatAreNotHttpAreSettledByQuery
note: 网络错误被标记为可能已发送并推入对账环有单测；“进入断网熔断状态”不存在（熔断开关里没有断网相关的状态）。2026-12-31 增加端到端测试（test_submit_fault_replies_wire）：本地 TLS 交易所收下 POST 后直接断开、只发一半正文或发出非 HTTP 字节，订单都记为未知、不重发、按同一 clientOrderId 查询落定。断网熔断状态仍不存在。
```

```ledger
id: FI-008
title: WebSocket 重复事件
gate_tag: PRE_D3
scope: 全部
stage: 1A 与 5
level: L1
status: PARTIAL
result: NOT_RUN
gate_result: BLOCKED
baseline: 35d6319
open: absent:native/include/hengyuan/*.hpp#dedup_trace
refs: test:native/tests/test_binance_user_data_event.cpp#DuplicateFillEventDoesNotDoubleApply test:native/tests/test_order_fill_context.cpp#DedupSafetyWorkedNumericScenario test:native/tests/test_spot_ledger_projection.cpp#DuplicateAndConflictingEventsNeverReachTheWalTwice test:native/tests/test_spot_ledger_projection.cpp#SameTradeIdWithDifferentContentIsAConflictNotASecondFill test:native/tests/test_spot_ledger_feeder.cpp#RedeliveryIsRecognisedAndAGapIsRefusedAndCounted test:native/tests/test_private_stream_pipeline_loopback.cpp#AFillRedeliveredOnTheWireIsPostedToTheSpotLedgerOnce
note: 复验改判（NOT_TESTABLE_YET → PARTIAL）：去重由累计成交差分承担（OrderFillContext），重复成交事件不会重复累计的单测已存在；回环测试已有（PR #334：同一成交经真实 TLS 会话投递两遍，账务只入账一次，佣金只记一次）；但没有“去重轨迹”产物，也没有对真实或 Testnet 回报的证据。LEDGER-01（PR #326）在账务一侧增加了第二道去重：成交号加累计成交差分，重复事件返回已应用且不进 WAL，同一成交号内容不同按冲突拒绝；这道去重现在接到了用户数据流事件上：转换与观察者（PR #329、#331、#332）让每条成交报告逐笔进入账务，喂入器的单测用真实的环与排空覆盖重复投递和缺口；但只接了预检线束且默认关闭，所以仍是 PARTIAL。
```

```ledger
id: FI-009
title: 旧连接迟到事件
gate_tag: PRE_D3
scope: 按产品
stage: 1A
level: L1
status: PARTIAL
result: NOT_RUN
gate_result: BLOCKED
baseline: ca6ac64
open: absent:native/src/*.cpp#make_feed_observation
refs: test:native/tests/test_durable_control_plane_abi.cpp#StaleGenerationDoesNotReleaseReusedSlot test:native/tests/test_binance_ws_api_user_data_session.cpp#SubscribesOnceAndDeliversEventsStampedWithTheGenerationAndTheSubscription test:native/tests/test_reconnect_barrier.cpp#AnEventOfAnOlderGenerationIsDroppedAndCountedOnceReconciled test:native/tests/test_binance_user_data_event.cpp#AnOlderGenerationsFillIsDroppedOnceTheNewGenerationIsReconciled test:native/tests/test_binance_user_data_event.cpp#ARotationEndToEnd
note: 复验改判（NOT_TESTABLE_YET → PARTIAL）：现有“代次”测试里的 `StaleGenerationDoesNotReleaseReusedSlot` 说的是在途槽位的代次，不是连接代次。私网流迁移 M2 起，新的 WS API 会话给每个事件盖上自己的连接代次（`UserDataWsEvent::generation`）；M3a 起，`ReconnectBarrier::admit_event()` 经 `drain_user_data_events()` 在某一代次对账完成（Reconciled）后丢弃更旧代次的事件并计数、完成之前照常合并（状态机表、排空接线与轮换全程测试覆盖）。M3b 起：对账清扫在热线程与对账线程之间的传输已在树里（请求环、夹在对账事件环里的完成标记、热线程的 `SweepPump`；单元、编排器与两线程并发测试覆盖，顺序由 formal/reconnect_sweep.tla 的必须失败的负控钉住），M5b-1 起预检线束经流水线运行它，把真实会话读进屏障（对本地回环服务端证明过），状态变化逐行打印。仍缺：对真实端点验证过（Owner 的 Testnet 联调），以及联调日志这一“代次日志”产物。
```

```ledger
id: FI-010
title: 增量深度发生序号跳跃或乱序
gate_tag: PRE_OWNER_LIVE
scope: 全部
stage: 4
level: L1
status: PARTIAL
result: NOT_RUN
gate_result: BLOCKED
baseline: 6cb56bd
open: absent:native/include/hengyuan/depth_manager.hpp#trace
refs: test:native/tests/test_depth_manager.cpp#TrackingDetectsGap test:native/tests/test_depth_manager.cpp#ResyncOnGapInBufferedEvents test:native/tests/test_depth_manager.cpp#OverflowedBufferForcesResyncInsteadOfTracking
note: 复验改判（NOT_TESTABLE_YET → PARTIAL）：序号缺口检出、丢弃本地簿并重新拉快照重放缓冲的行为已有单测；“深度重同步轨迹”产物不存在。
```

```ledger
id: FI-011
title: 收到服务端关闭文本事件
gate_tag: PRE_OWNER_LIVE
scope: 现货
stage: 1A
level: L2
status: PARTIAL
result: NOT_RUN
gate_result: BLOCKED
baseline: ca6ac64
open: absent:native/src/*.cpp#make_feed_observation
refs: test:native/tests/test_binance_ws_api_user_data_session.cpp#AServerShutdownLeadsToAFreshSignedGeneration test:native/tests/test_binance_ws_api_user_data_session.cpp#AServerShutdownAfterTheSubscriptionIsDeliveredAndEndsTheGeneration test:native/tests/test_binance_ws_api_user_data_session.cpp#ADrainedServerShutdownEndsTheGenerationAtOnceAndTheNextOneNeedsItsOwnSweep test:native/tests/test_reconnect_barrier.cpp#ServerShutdownEndsTheGenerationBeforeTheSupervisorNoticesAnything test:native/tests/test_binance_user_data_event.cpp#ServerShutdownEndsItsGenerationAtOnce
note: 复验改判（NOT_TESTABLE_YET → PARTIAL）：旧的 listenKey 会话和公共行情会话都不处理服务端关闭事件。私网流迁移 M2 起，新的 WS API 会话把 serverShutdown 先交付进事件环再结束本代，监督器随后用新的签名请求开新一代（回环测试覆盖）；M3a 起，`drain_user_data_events()` 读到 serverShutdown / eventStreamTerminated 就让 `ReconnectBarrier::on_generation_ended()` 立刻把本代记为结束（监督器还没发现会话停止时屏障已是 Down，且该代次此后不会因会话仍显示已连接而回来），新代次必须自己的清扫完成才放行（状态机表、排空接线与真实回环会话测试覆盖）。M3b 起：清扫的跨线程传输已在树里（见 FI-009），新代次的清扫回报现在能真的从对账线程回到屏障，只被单元、编排器与并发测试驱动；M5b-1 起预检线束经流水线运行它。仍缺：对真实端点验证过（Owner 的 Testnet 联调），也没有“重连日志”产物（线束逐行打印状态变化，联调后才有）。
```

```ledger
id: FI-012
title: 触发 429 且带重试等待
gate_tag: PRE_OWNER_LIVE
scope: 按产品
stage: 1A
level: L2
status: PARTIAL
result: NOT_RUN
gate_result: BLOCKED
baseline: 8821e97
open: open:native/src/live_submit_preflight_harness.cpp#"they have no such log and forget it."
refs: test:native/tests/test_rest_rate_limit_freeze_wire.cpp#AfterOneRateLimitAnswerNoSignedCallReachesTheExchangeWhateverCallGotIt test:native/tests/test_rest_rate_limit_freeze_wire.cpp#TheWaitIsReadFromTheHeadersOfTheAnswer test:native/tests/test_rest_rate_limit_freeze_wire.cpp#AFreezeThatArrivesWhileConnectingStopsTheRequestBeforeItsFirstByte test:native/tests/test_rest_rate_limit_freeze_wire.cpp#AFreezeThatArrivesAfterTheClaimClosesTheOrderAsNeverSent test:native/tests/test_rest_rate_limit_freeze.cpp#FollowsTheTableForEveryKindOfAnswer test:native/tests/test_binance_private_rest.cpp#AFreezeNeverClosesAResendAndDoesNotSpendItWhenKnownInTime test:native/CMakeLists.txt#RateFreezeRestartTimed429 test:native/CMakeLists.txt#RateFreezeRestartUnnamed429 test:native/CMakeLists.txt#RateFreezeRestartNoExchangeTime test:native/CMakeLists.txt#RateFreezeCrashBeforeTheRecord test:native/CMakeLists.txt#RateFreezeRestartNoExchangeTimeServed test:native/CMakeLists.txt#RateFreezeHarnessServesTheWait test:native/CMakeLists.txt#RateFreezeOwnerResetServesTheWait test:native/CMakeLists.txt#RateFreezeOwnerResetPermanent test:native/CMakeLists.txt#RateFreezeOperatorToolServesTheWait test:native/tests/test_control_plane_log_sink.cpp#AnArmOfAnEarlierProcessMeasuresNothing test:native/tests/test_control_plane_log_sink.cpp#RecoveryCreditsNoRecordThatTheSinkWouldHaveRefused test:native/tests/test_durable_rate_freeze.cpp#AWaitThatWasNotServedToTheEndIsWaitedAllOverAgain test:native/tests/test_durable_rate_freeze.cpp#TheWaitIsNeverShorterAfterwardsWhateverTheClockErrorsWere test:native/tests/test_control_plane_log_sink.cpp#EveryFrameOfAnEpisodeCounts test:native/tests/test_store_control_log.cpp#TheRecordedFreezeIsRestoredBeforeTheFirstSignedRequest test:native/CMakeLists.txt#RateFreezeOperatorToolFrozen test:native/CMakeLists.txt#RateFreezeOperatorToolNoExchangeTime test:native/CMakeLists.txt#RateFreezeOperatorToolWaits test:native/CMakeLists.txt#RateFreezeOperatorToolAnswered429 test:native/tests/test_operator_resolution_tool.cpp#AFreezeTheRunMeetsIsRecordedBeforeTheNextRequestWhicheverRequestMetIt test:native/tests/test_operator_resolution_tool.cpp#OnlyTheStoresOwnControlPlaneLogIsAcceptedForResolving
note: 复验改判（NOT_TESTABLE_YET → PARTIAL）：进程内冻结已实现：私有 REST 客户端从响应头读 `Retry-After`（L4 §7.3 的取值表；缺头按 300 s 桶窗加 120 s），之后下单、查询、撤单、账户读取和工具的原始读取在等待期结束前都不发送，撤单也不例外；同一进程的客户端共用一个冻结对象，漏传不能编译。`--scope-run`、`--cancel-only` 与 `--owner-reset` 把冻结写进控制面日志，重启后先服完剩余等待再发签名请求，等待不会变短；没有交易所时间的记录要在一个进程内从头等满，等满后写入等待证据并关闭这一段，之后的启动不再重等；中途退出的进程不留证据。`hy_operator_resolve` 结清订单时同样先恢复、后签名，并记录自己收到的冻结。证据只有本地 TLS 服务器、进程退出测试和单元测试。未实现：从收到 429 到冻结帧刷盘之间被杀仍会丢失；预检与 `--owner-reset-drill` 用临时存储，没有控制面日志，不写也不恢复冻结；按作用域区分（现在一律冻结全部签名请求）；公开的 `/time`、`exchangeInfo` 不受约束也不触发冻结；没有限流审计日志产物，没有对真实端点验证。
```

```ledger
id: FI-013
title: 触发 418 地址封禁
gate_tag: PRE_OWNER_LIVE
scope: 按产品
stage: 1A
level: L2
status: PARTIAL
result: NOT_RUN
gate_result: BLOCKED
baseline: 8821e97
open: absent:native/include/hengyuan/binance_private_rest.hpp#FreezeProbeCredit
refs: test:native/tests/test_rest_rate_limit_freeze_wire.cpp#AfterOneRateLimitAnswerNoSignedCallReachesTheExchangeWhateverCallGotIt test:native/tests/test_rest_rate_limit_freeze_wire.cpp#TheWaitIsReadFromTheHeadersOfTheAnswer test:native/tests/test_rest_rate_limit_freeze.cpp#NothingEndsAPermanentOne test:native/CMakeLists.txt#RateFreezeRestartTimed418 test:native/CMakeLists.txt#RateFreezeRestartPermanent418 test:native/tests/test_durable_rate_freeze.cpp#APermanentFreezeStaysPermanentWithoutAskingForTheTime test:native/tests/test_control_plane_log_sink.cpp#APermanentFreezeSurvivesALaterTimedFrame test:native/CMakeLists.txt#RateFreezeRestartPermanent418Cleared test:native/tests/test_owner_freeze_clear.cpp#TheSignedRequestEndsTheFreezeOnceAndTheNextFreezeIsANewOne test:native/tests/test_owner_freeze_clear.cpp#ASignedRequestForSomethingElseIsRefused test:native/tests/test_control_plane_log_sink.cpp#AnIllegalClearInTheLogLeavesTheFreezeInForce test:native/CMakeLists.txt#RateFreezeOperatorToolPermanent test:native/CMakeLists.txt#RateFreezeOperatorToolAnswered418 test:native/CMakeLists.txt#RateFreezeRestartDeadlineProbed test:native/CMakeLists.txt#RateFreezeRestartDeadlineProbeRefused test:native/tests/test_control_plane_log_sink.cpp#AnIllegalProbeClearIsNeitherWrittenNorBelieved test:native/tests/test_operator_resolution_tool.cpp#AProbeThatIsNotAnsweredEndsTheRunBeforeAnythingIsSigned
note: 复验改判（NOT_TESTABLE_YET → PARTIAL）：与 FI-012 同一个冻结状态：418 带 `Retry-After` 按原值冻结、不截短，缺头或不合法则永久冻结，没有自动解除。`--scope-run`、`--cancel-only` 与 `--owner-reset` 重启后恢复封禁；永久冻结恢复后仍是永久，这三个模式都拒绝启动，未结订单只能在交易所撤销，直到 Owner 签名、由离线工具 `hy_freeze_clear` 写入解除帧（绑定存储、冻结 epoch 与日志末帧）。`hy_operator_resolve` 遇到永久冻结同样不发任何请求，并记录自己收到的 418。解除不查询交易所，封禁是否真的结束由 Owner 确认。有截止时刻的冻结在到期后的下一次启动由一次记录在案的 `/time` 探活关闭（`FreezeClear{ProbeVerified}`，每段至多 8 次、带退避），只有本地测试证据。未实现：冻结期间全部 `/time` 走 `FreezeProbeCredit`、运行中到期即探活、解封后的权威对账、封禁恢复报告；离线解除没有交易所时间，不满足规范对 `ServerCorrectedUtc` 的要求。冻结期间 Ambiguous 订单仍按 R-10 的 15 s 上限转交操作员。
```

```ledger
id: FI-014
title: 收到合约系统级过载码
gate_tag: PRE_OWNER_LIVE
scope: 合约
stage: 1B
level: L2
status: NOT_TESTABLE_YET
result: NOT_RUN
gate_result: BLOCKED
baseline: 6cb56bd
open: absent:native/include/hengyuan/*.hpp#-1008
note: 合约线未开工。
```

```ledger
id: FI-015
title: 本地与交易所时钟偏差超限
gate_tag: PRE_D3
scope: 全部
stage: 1A
level: L1
status: PARTIAL
result: NOT_RUN
gate_result: BLOCKED
baseline: 8de0dad
open: absent:native/include/hengyuan/*.hpp#ClockAlarm
refs: test:native/tests/test_binance_clock_sync.cpp#DriftBeyondToleranceIsNotFresh test:native/tests/test_binance_clock_sync.cpp#StaleSnapshotFails test:native/tests/test_binance_private_rest.cpp#ARefusedOffsetLeavesEverySignedCallFailingClosedWithoutANetworkAttempt test:native/tests/test_binance_private_rest.cpp#SyncClockRefusesAnOffsetBeyondTheRecvWindowAndPublishesNothing code:native/include/hengyuan/binance_private_rest.hpp#sync_clock test:native/tests/test_binance_clock_sync.cpp#AFreshSnapshotIssuesTheTimestampTheRawFunctionComputes code:native/include/hengyuan/binance_clock_sync.hpp#issue_clock_ready_token code:native/include/hengyuan/submit_readiness.hpp#ClockNotReady test:native/tests/test_submit_readiness.cpp#AClockThatCannotSignRefusesAndNeedsNoNewSweepWhenItIsBack test:native/tests/test_submit_final_gate.cpp#InvalidSigningClockRefusesThePreparedOrder
note: PR #167 之后签名时间戳只能来自时钟就绪令牌（ClockReadyToken，私有构造函数，唯一的签发者是 issue_clock_ready_token，快照从未发布、过期、挂钟漂移或溢出都不签发，build_signed_query 不再接受整数），偏移幅度校验与全链失败关闭沿用 PR #165。编排器的时钟门在 SubmitReadiness::evaluate：签不出时间戳就以 ClockNotReady 拒绝，Gate 2b 在写 Intent 之前查一次，Prepared 落盘之后、发送之前由 claim 再查一次。通过第二次检查后、签名前时钟才过期的，submit_order 仍返回 NetworkError，走既有的不明确路径。仍缺“时钟告警”这个证据产物（拒绝只在审计记录里写 ClockNotReady）；任务 1A.1 的时钟状态机也未实现。
```

```ledger
id: FI-016
title: 标的状态变为仅可撤单
gate_tag: PRE_D3
scope: 现货
stage: 1A
level: L1
status: PARTIAL
result: NOT_RUN
gate_result: BLOCKED
baseline: 6cb56bd
open: open:native/include/hengyuan/binance_private_rest.hpp#'rules.is_trading = (status_sv == "TRADING");' open:native/include/hengyuan/binance_private_rest.hpp#'binding_.environment() != BinanceEnvironment::Testnet'
refs: test:native/tests/test_account_truth.cpp#SymbolNotTrading test:native/tests/test_binance_private_rest.cpp#CancelTestnetSpotOrderUsesEmergencyDeleteWithBothIdentities
note: 非 TRADING 标的的新增订单由预检拒绝。Testnet 单笔撤单适配器已验证，交易进程尚未接入 CANCEL_ONLY 下的撤单与改单执行。
```

```ledger
id: FI-017
title: 合约状态变为交割中、结算中或关闭
gate_tag: PRE_OWNER_LIVE
scope: 合约
stage: 1B
level: L1
status: NOT_TESTABLE_YET
result: NOT_RUN
gate_result: BLOCKED
baseline: 6cb56bd
open: absent:native/include/hengyuan/*.hpp#DELIVERING
note: 合约线未开工。
```

```ledger
id: FI-018
title: 未知过滤器类型或标的状态
gate_tag: PRE_D3
scope: 全部
stage: 1A
level: L1
status: PARTIAL
result: NOT_RUN
gate_result: BLOCKED
baseline: 6cb56bd
open: open:native/include/hengyuan/binance_private_rest.hpp#'rules.is_trading = (status_sv == "TRADING");'
refs: test:native/tests/test_binance_private_rest.cpp#ValidResponseWithMultipleSymbolsAndUnknownFilterSkipped
note: 未知标的状态按“非 TRADING”失败关闭；未知过滤器类型按当前兼容原则跳过，待策略明确后裁决。
```

```ledger
id: FI-019
title: 密钥权限失效或被后台吊销
gate_tag: PRE_OWNER_LIVE
scope: 全部
stage: 1A
level: L2
status: NOT_TESTABLE_YET
result: NOT_RUN
gate_result: BLOCKED
baseline: 6cb56bd
open: absent:native/include/hengyuan/*.hpp#revoked
note: 没有权限状态与派生权限的重算，也没有移动端告警；-2015 只出现在测试用的响应样本里。
```

```ledger
id: FI-020
title: 私有数据流心跳假死
gate_tag: PRE_OWNER_LIVE
scope: 全部
stage: 1A
level: L2
status: PARTIAL
result: NOT_RUN
gate_result: BLOCKED
baseline: 62c4647
open: absent:native/src/*.cpp#make_feed_observation
refs: test:native/tests/test_binance_ws_api_user_data_session.cpp#PingFramesAreCountedAndKeepTheActivityClockMoving test:native/tests/test_binance_ws_api_user_data_session.cpp#ASilentRealConnectionIsDeclaredDeadStoppedAndReplaced test:native/tests/test_binance_ws_api_user_data_session.cpp#PingsKeepAQuietRealConnectionAlive test:native/tests/test_reconnect_barrier.cpp#ASilentConnectionIsDeadWhateverTcpSaysAndTheLoopIsToldToStopIt test:native/tests/test_submit_readiness.cpp#ASilentConnectionIsRefusedStoppedAndReplacedByAnUnsweptGeneration
note: 复验改判（NOT_TESTABLE_YET → PARTIAL）：会话有空闲超时旋钮、监督器有重连退避。私网流迁移 M2 起，新的 WS API 会话暴露 `last_activity_steady_ms()`（数据帧与服务端 ping 控制帧都会刷新）和 ping 计数；M3a 起，`ReconnectBarrier` 以 `stale_after_ms`（默认 60 秒，即三个 ping 间隔）为判据：这么久没有任何帧就判定连接已死、回到 Down，并通过 `take_stop_request()` 让循环停掉这条会话、由监督器开新一代（新一代从“未清扫”开始）；有服务端 ping 的安静账户不会被误判（状态机表、监督器端到端与真实回环会话测试覆盖，含边界与分钟级判据的缩放）。M5b-1 起预检线束的主循环经流水线执行这一步（对本地回环服务端证明过）。仍缺：对真实端点验证过（Owner 的 Testnet 联调）与“数据状态日志”产物。
```

```ledger
id: FI-021
title: 套利两腿中第一腿成交而第二腿未知
gate_tag: PRE_OWNER_LIVE
scope: 全部
stage: 1C
level: L1
status: NOT_TESTABLE_YET
result: NOT_RUN
gate_result: BLOCKED
baseline: 6cb56bd
open: absent:native/include/hengyuan/*.hpp#second_leg
note: 两腿套利线未开工。
```

```ledger
id: FI-022
title: 策略主进程崩溃退出
gate_tag: PRE_D3
scope: 全部
stage: 1A
level: L1
status: PARTIAL
result: NOT_RUN
gate_result: BLOCKED
baseline: 6cb56bd
open: open:native/src/live_submit_preflight_harness.cpp#"scratch_store_cleanup.emplace(durable_audit_path);"
refs: test:native/tests/test_startup_recovery.cpp#BootstrapsUntilClockAndExchangeInfoAreReady test:native/tests/test_durable_audit_sink.cpp#RepopulateInFlightRegistryHelperRegistersEveryCheckpoint test:native/tests/test_durable_audit_sink.cpp#SeedPositionTruthFoldsEachRecoveredCheckpointsFilledAmount
note: 恢复状态机和日志回放已有单元测试。原生撤单模式可加载持久订单日志，对待确认撤单按数字订单号恢复。策略主进程的崩溃注入仍待验证。
```

```ledger
id: FI-023
title: 触发熔断（持久化锁存）
gate_tag: PRE_D3
scope: 全部
stage: 0 与 1A
level: L1
status: PARTIAL
result: NOT_RUN
gate_result: BLOCKED
baseline: 6cb56bd
open: open:docs/HengYuan_v2_全自动量化实盘系统实施指南与TODOLIST.md#"目标主机的进程与主机重启验证待完成"
refs: doc:docs/drills/2026-11-29-safe-04-host-restart.md#"不能证明什么" test:native/tests/test_durable_kill_switch.cpp#NonNormalStateAndRevisionSurviveRestartWithoutAutomaticReset test:native/tests/test_durable_kill_switch.cpp#PreviouslyPersistedNormalStateIsLatchedOnDefaultRestart test:native/CMakeLists.txt#KillSwitchProcessRecovery
note: 已验证限制写入前后异常退出时的新进程恢复，以及 Spot Testnet 上绑定当前存储和修订号的签名重置；2026-11-29 在远程 Linux 验证机（2 核）上完成一次真实主机重启，重启后全新进程仍恢复到限制状态并拒绝最终授权（记录见 docs/drills/2026-11-29-safe-04-host-restart.md，该记录写明它不是目标主机、不区分 fsync）。目标主机的进程与主机重启验证待完成。
```

```ledger
id: FI-024
title: 证书失效、握手降级或帧畸形
gate_tag: PRE_D3
scope: 全部
stage: 1A
level: L1
status: PARTIAL
result: NOT_RUN
gate_result: BLOCKED
baseline: 6cb56bd
open: open:native/tests/test_binance_ws_api_user_data_session.cpp#FramesThatAreNotFramesAreCountedAndTheSessionKeepsReading
refs: test:native/tests/test_binance_klines_rest.cpp#AnUntrustedCertificateIsRejected test:native/tests/test_binance_klines_rest.cpp#TlsHandshakeStageTimeout test:native/tests/test_binance_private_rest.cpp#TrueAfterLoadingAKnownGoodCertFile test:native/tests/test_tls_downgrade.cpp#TheFixtureServesAClientThatAcceptsTls11 test:native/tests/test_tls_downgrade.cpp#TheSignedAccountReadIsRefused test:native/tests/test_tls_downgrade.cpp#TheOrderPostIsRefused test:native/tests/test_tls_downgrade.cpp#TheCancelDeleteIsRefusedAsNotSent test:native/tests/test_tls_downgrade.cpp#EveryProductionTlsContextIsATls12Client test:native/tests/test_binance_ws_api_user_data_session.cpp#AServerThatOffersOnlyTls11EndsTheSessionBeforeTheUpgradeRequest
note: 不受信任的证书被拒、握手阶段超时有单测。2026-12-26 补上握手降级的测试：本地服务器只提供 TLS 1.1、证书可信且主机名相符，私有 REST 的读时间、账户、下单、撤单、工具原始读取与 exchangeInfo，以及 K 线与深度快照客户端，都在握手阶段因协议版本失败，服务器没有读到任何请求；私有流会话在升级请求之前结束。WebSocket 会话的 TLS 上下文由启动它的程序传入，另有源码扫描钉住 include/ 与 src/ 下每个上下文都是 TLS 1.2 客户端。仍缺：畸形帧只计数、私有流会话继续读取，不关闭通道；没有传输告警日志。
```

```ledger
id: FI-025
title: 外部在移动端或网页端手动下单
gate_tag: CANARY
scope: 全部
stage: 6
level: L4
status: NOT_TESTABLE_YET
result: NOT_RUN
gate_result: BLOCKED
baseline: 6cb56bd
open: nofile:docs/drills/*l4*
note: L4 演练尚未开始，没有 L4 演练日志（docs/drills/ 下目前只有 SAFE-04 的 L1 主机重启记录，文件名不含 l4）。
```

```ledger
id: FI-026
title: 外部手动撤单
gate_tag: CANARY
scope: 全部
stage: 6
level: L4
status: NOT_TESTABLE_YET
result: NOT_RUN
gate_result: BLOCKED
baseline: 6cb56bd
open: nofile:docs/drills/*l4*
note: L4 演练尚未开始，没有 L4 演练日志（docs/drills/ 下目前只有 SAFE-04 的 L1 主机重启记录，文件名不含 l4）。
```

```ledger
id: FI-027
title: 外部账户资金划转
gate_tag: CANARY
scope: 全部
stage: 6
level: L4
status: NOT_TESTABLE_YET
result: NOT_RUN
gate_result: BLOCKED
baseline: 6cb56bd
open: nofile:docs/drills/*l4*
note: L4 演练尚未开始，没有 L4 演练日志（docs/drills/ 下目前只有 SAFE-04 的 L1 主机重启记录，文件名不含 l4）。
```

```ledger
id: FI-028
title: 外部修改持仓模式或杠杆
gate_tag: CANARY
scope: 全部
stage: 6
level: L4
status: NOT_TESTABLE_YET
result: NOT_RUN
gate_result: BLOCKED
baseline: 6cb56bd
open: nofile:docs/drills/*l4*
note: L4 演练尚未开始，没有 L4 演练日志（docs/drills/ 下目前只有 SAFE-04 的 L1 主机重启记录，文件名不含 l4）。
```

```ledger
id: FI-029
title: 租约续期失败或到期失效
gate_tag: PRE_OWNER_LIVE
scope: 合约
stage: 1B
level: L2
status: NOT_TESTABLE_YET
result: NOT_RUN
gate_result: BLOCKED
baseline: 6cb56bd
open: nofile:native/include/hengyuan/*futures*
note: 合约线未开工。
```

```ledger
id: FI-030
title: 预检校验中途元数据变更
gate_tag: PRE_D3
scope: 全部
stage: 1A
level: L1
status: PARTIAL
result: NOT_RUN
gate_result: BLOCKED
baseline: 6cb56bd
open: absent:native/include/hengyuan/live_submit_orchestrator.hpp#refresh_from_exchange_info
refs: test:native/tests/test_live_submit_orchestrator.cpp#StaleRulesVersionBlocksBeforePreTrade test:native/tests/test_binance_submit_adapter.cpp#RegistryRefreshMakesSnapshotStaleAndBlocksBeforeSubmit
note: 规则版本失效会在预检前拦截发单；拦截之后“触发元数据重新对账”由谁驱动没有实现。
```

```ledger
id: FI-031
title: 对账确认终态后、终态持久确认前崩溃
gate_tag: PRE_D3
scope: 全部
stage: 0 与 1A
level: L1
status: PARTIAL
result: NOT_RUN
gate_result: BLOCKED
baseline: 9ed492c
open: open:native/src/live_submit_preflight_harness.cpp#"scratch_store_cleanup.emplace(durable_audit_path);"
refs: test:native/tests/test_startup_recovery.cpp#ACrashBetweenTheExchangeAnswerAndTheDurableAckLeavesTheOrderRecoverableAndItConvergesOnce test:native/tests/test_startup_recovery.cpp#AnAcknowledgedResolutionIsNotReconciledAgainAfterACrash test:native/tests/test_startup_recovery.cpp#ARecoveredSubmittingOrderResolvedToCancelledLeavesALogThatReplaysClean test:native/tests/test_order_tracker.cpp#TheDurableAckComesBeforeEveryMemoryEffect test:native/tests/test_order_tracker.cpp#AnUnacknowledgedAppendPublishesNothingAndTheNextDrainRetriesTheSameResolution code:native/include/hengyuan/order_tracker.hpp#ReconcileDurablePublisher pr:169@38d59cf test:native/CMakeLists.txt#OrderSubmitCrashBeforeFinalAck test:native/CMakeLists.txt#OrderSubmitCrashAfterFinalAck test:native/CMakeLists.txt#OrderStreamCrashBeforeFinalFrame test:native/CMakeLists.txt#OrderStreamCrashAfterFinalFrame test:native/CMakeLists.txt#OrderStreamCrashBeforePartialFrame test:native/CMakeLists.txt#OrderStreamCrashAfterPartialFrame test:native/CMakeLists.txt#OrderStreamCrashBetweenFrames
note: PR #169 之后对账路径的前置阻塞已解除：每个解决事件先取得持久确认再发布到内存并释放槽位。2026-12-26 增加进程退出类崩溃测试（真实对账循环与持久优先发布器，伪查询端口，std::_Exit）：查询已给出 Filled、终态帧写入之前退出，新进程仍按未知恢复、重新查询、终态只落定一次、成交计一次；终态帧已确认、内存发布之前退出，新进程回放为 Clean、不查询、不重复记账（内存持仓只由未结订单重建，已终态订单的成交不在其中）；两种情况提交端口都只进入一次。2026-12-31 增加用户数据流排空路径（PR #224，9675b6c）的进程退出类崩溃测试（编排器的 drain_hot_inputs、真实 drain_user_data_events 与 UserDataDurablePublisher；回报事件在本地构造后放进环，不经 WebSocket 会话与解析器）：终态或部分成交的帧写入之前退出，新进程仍是已受理、无成交，经查询落定；帧已确认、记账之前退出，终态订单回放为 Clean，部分成交订单从日志恢复出成交量且只计一次；恢复出的未知订单先写 Ambiguous 帧、再写结果帧，在两帧之间退出后仍可回放并经查询落定；各退出点上持仓都还没有记这笔回报。进程退出不是外部强杀，更不是断电；还没有 CI 运行记录。
```

```ledger
id: FI-032
title: 生产构建传入可注入主机或自签 CA
gate_tag: PRE_D3
scope: 全部
stage: 0
level: L0
status: IMPLEMENTED
result: PASS
gate_result: PASS
baseline: 8c616a4
refs: test:native/tests/test_rest_config_surface.cpp#NoRestConfigTypeCanNameAConnectTargetOverride test:native/tests/test_rest_config_surface.cpp#NoRestConfigTypeCanNameAnExtraTrustAnchor test:native/tests/test_rest_config_surface.cpp#OnlyTheBuilderCanFillIt code:native/include/hengyuan/rest_test_seam.hpp#RestTestSeam run:"38059104630@8c616a4d7/ci-native.yml[native-build-test]"
note: PR #159 之后三个结构体（P1-001）都不再暴露可注入主机与自签 CA 字段，只有测试接缝类型能携带它们；判定信号是单元测试失败（类型性质测试），主干 CI Native 的全量构建与测试已成功。这是故障用例中第一条门禁通过的，其余各条与它无关。
```

```ledger
id: FI-033
title: 传入畸形或越界账户快照
gate_tag: PRE_D3
scope: 全部
stage: 0
level: L0
status: IMPLEMENTED
result: PASS
gate_result: PASS
baseline: 2a7e383
refs: test:native/tests/test_binance_private_rest.cpp#FI033MalformedAccountDataNeverBecomesAMalformedSnapshot test:native/tests/test_account_snapshot_boundary.cpp#FI033NoSequenceOfAssetsMakesABrokenSnapshotOrDisturbsABuilderThatRefused code:native/include/hengyuan/account_truth.hpp#AccountSnapshotBuilder run:"38123300184@2a7e3833/ci-native.yml[native-build-test]"
note: PR #163 之后账户快照的字段全部私有，唯一的构造路径是 AccountSnapshotBuilder，畸形资产（空/超长/不可见字节的名称、重名、负数或溢出的余额、超过 32 个）被拒绝而不是截断，读取侧按容量再钳一次；判定信号是单元测试失败（含固定种子的模糊测试），主干 CI Native 的全量构建与测试已成功。2026-11-06 首次 Testnet 联调读到一个有 517 个非零资产的账户，按这条默认合同整份被拒；L4 规范 §4.3.1（PR #233，合并提交 657a072）增加了可选的资产范围（AccountAssetScope）：声明了范围的读取只转换并存储声明的资产、其余只计数，未声明时默认合同不变，本条的状态与结果不变（范围的模糊测试 FuzzAScopeOnlyRemovesFailuresAndNeverChangesWhatItKeeps 在 test_binance_private_rest.cpp）。
```

```ledger
id: FI-034
title: 撤单与成交并发竞争
gate_tag: PRE_D3
scope: 全部
stage: 1A
level: L1
status: PARTIAL
result: NOT_RUN
gate_result: BLOCKED
baseline: 6cb56bd
open: open:docs/HengYuan_v2_全自动量化实盘系统实施指南与TODOLIST.md#"撤单与成交并发仍待验证"
refs: test:native/tests/test_order_tracker.cpp#AFillWhileTheCancelIsUnknownIsPublishedOnce test:native/tests/test_order_lifecycle.cpp#CancelRequestedToFilled test:native/tests/test_order_lifecycle.cpp#InvalidTransitionDoesNotChangeState test:native/tests/test_order_tracker.cpp#AcceptedOrderDiscoversCancelRequestedViaLivePoll test:native/tests/test_binance_private_rest.cpp#QuerySpotCancelOrderUsesNumericIdAndValidatesCanceledIdentity
note: 本地测试覆盖撤单期间的状态变化、累计成交、数字订单号复查，以及撤单结果未知期间的部分成交只入账一次。独立 Testnet 样本验证了零成交撤单。交易进程中的撤单与成交并发仍待 Testnet 验证。
```

```ledger
id: FI-035
title: 支付手续费的资产余额耗尽
gate_tag: PRE_OWNER_LIVE
scope: 现货
stage: 1A 与 5
level: L1 与 L2
status: PARTIAL
result: NOT_RUN
gate_result: BLOCKED
baseline: 35d6319
open: absent:native/include/hengyuan/*.hpp#fee_rate absent:native/include/hengyuan/*.hpp#fee_estimate
refs: test:native/tests/test_spot_ledger_projection.cpp#CommissionUsesTheReportedAssetNotAFeeRateAssumption test:native/tests/test_spot_ledger_feeder.cpp#EveryFillOfABurstIsPostedEvenThoughNoOrderIsInFlight
note: 私网流迁移 M1 起，新的 WS API 编解码（WsApiCodec）读出成交回报里的佣金、佣金资产和成交号，并随 UserDataWsEvent 携带；但没有任何生产代码消费它们。复验改判（NOT_TESTABLE_YET → PARTIAL）：LEDGER-01（PR #326）的账务投影只以成交回报里的实际佣金和佣金资产入账，不取费率预估，由直接断言这一点的单测覆盖（费用记在回报所报资产上，不是假定的 BNB）。用户数据流事件到规范成交的转换与进程接线已完成（PR #329、#331、#332），成交报告的佣金经喂入器进入账务；但只接了预检线束且默认关闭。仍缺：余额耗尽的告警、费率预估的更新、对真实或 Testnet 回报的运行证据。
```

```ledger
id: FI-036
title: 跨线程高并发读写熔断开关
gate_tag: PRE_D3
scope: 全部
stage: 0
level: L0
status: IMPLEMENTED
result: PASS
gate_result: PASS
baseline: a9a20e4
refs: test:native/tests/test_durable_kill_switch.cpp#SnapshotsRemainConsistentWhileTheSwitchEscalates test:native/tests/test_submit_readiness.cpp#KillPublishedDuringFinalCheckPreventsClaim code:formal/kill_switch.tla#ClaimMatchesPublication run:"46150177240@a9a20e4e4/ci-native-sanitizers.yml[TSan: concurrency tests + negative control]"
note: 主干 push 触发的 Sanitizer 运行（a9a20e4）里，TSan 作业以 halt_on_error=1 跑 ctest -L concurrency，239 项全部通过，其中 KillSwitchConcurrency.SnapshotsRemainConsistentWhileTheSwitchEscalates（四个读线程对 1000 次 trigger 加一次 latch）零数据竞争，同一作业的两个负控仍然被 TSan 报出竞争，所以这个“零竞争”不是检测失效。发布与授权的先后由 SubmitReadyToken.KillPublishedDuringFinalCheckPreventsClaim（单线程确定性交错，不带 concurrency 标签，TSan 不会增加信息）与 formal/kill_switch.tla 的 ClaimMatchesPublication 覆盖。压力量级不大（四读线程、千次升级），不是长时间 soak；本条不代表 P2-004 的主机重启验证已完成。
```

```ledger
id: FI-037
title: 传输策略未接线导致绕过白名单与尺寸检查
gate_tag: PRE_D3
scope: 全部
stage: 0
level: L0
status: IMPLEMENTED
result: PASS
gate_result: PASS
baseline: 8de0dad
refs: test:native/tests/test_transport_policy.cpp#EachKindGetsItsOwnCapUnderTheDefaultPolicy test:native/tests/test_transport_policy.cpp#ThePolicyCeilingClampsEveryKindAndNeverRaisesOne test:native/tests/test_binance_private_rest.cpp#TheServerTimeAnswerIsReadUpToItsCapAndNotOneByteMore test:native/tests/test_binance_private_rest.cpp#ASignedAnswerIsReadUpToItsCapAndNotOneByteMore test:native/tests/test_binance_private_rest.cpp#TheExchangeInfoAnswerIsReadUpToOneMiBAndNotOneByteMore test:native/tests/test_binance_private_rest.cpp#AZeroPolicyCeilingRefusesEveryNetworkMethodBeforeAnyNetworkAttempt test:native/tests/test_binance_rest_snapshot.cpp#TheAnswerIsReadUpToOneMiBAndNotOneByteMore test:native/tests/test_binance_klines_rest.cpp#ThePolicyCeilingBoundsTheReadBelowTheCapOfTheKind test:native/tests/test_rest_freeze_guard.cpp#EveryParserLimitInTheRestClientsComesOutOfThePermit test:native/tests/test_binance_rest_snapshot.cpp#AHostOutsideTheBindingsAllowlistIsRefusedBeforeAnyNetworkAttempt code:native/include/hengyuan/transport_policy.hpp#issue_endpoint_permit code:native/include/hengyuan/transport_policy.hpp#response_cap_bytes run:"38250100406@8de0dad5/ci-native.yml[native-build-test]"
note: PR #167 之后两半都已接线并有单测：端点一半（P2-001，PR #156、#159、#161）之外，响应尺寸一半由 EndpointPermit 携带——issue_endpoint_permit(policy, host, kind) 取“种类上限”与“策略的 max_response_bytes”中较小者（白名单不通过、未知种类、零上限都不签发），三个 REST 客户端在读到第一个字节之前把它交给解析器的 header_limit() 与 body_limit()，不再有任何写死的字面量（5 处全部取自许可，冻结护栏钉死）；每个种类“恰好上限能读完、多一个字节在读取阶段被拒”，策略上限低于种类上限时夹住读取，零上限在联网前被拒。check_response_size 仍然没有生产调用点（读取侧由解析器的限额强制，该函数留作可单测的纯判断）；exchangeInfo 的读取上限由 4 MiB 收紧到 1 MiB（过滤后的调用不到 300 KiB）。判定信号是单元测试失败，24 个变异体全部被预期用例杀死，主干 CI Native 的全量构建与测试已成功。
```

```ledger
id: FI-038
title: 在途注册表 64 槽被未对账订单占满
gate_tag: PRE_D3
scope: 现货
stage: 1A
level: L1
status: PARTIAL
result: NOT_RUN
gate_result: BLOCKED
baseline: 6cb56bd
open: absent:native/include/hengyuan/order_tracker.hpp#quarantine_count
refs: test:native/tests/test_durable_control_plane_abi.cpp#ExhaustsAtKMaxInFlightAndThenFailsClosed test:native/tests/test_durable_control_plane_abi.cpp#OnlyExplicitResolutionReturnsCapacity test:native/tests/test_durable_control_plane_abi.cpp#InvalidOnEmptyCoidOrDuplicateOrCapacityExhausted test:native/tests/test_order_tracker.cpp#SustainedAcceptedOrdersDoNotExhaustInFlightRegistry code:native/include/hengyuan/order_lifecycle.hpp#InFlightRegistrationStatus code:native/include/hengyuan/live_submit_orchestrator.hpp#InFlightCapacityExceeded test:native/tests/test_never_sent_runtime_budget.cpp#DuplicateAndCapacityAreDistinctEvenWhenTheTableIsFull test:native/tests/test_live_submit_orchestrator.cpp#ARefusalBecauseTheRegistryIsFullLeavesAnOrphanNotAnOpenOrder
note: 复验改判（NOT_TESTABLE_YET → PARTIAL）：容量耗尽后失败关闭、只有显式终态才归还容量、持续接受的订单不会耗尽注册表的单测已存在。容量耗尽与重复客户端订单号已可区分：register_submit_detailed 返回 InFlightRegistrationStatus（CapacityExhausted 与 Duplicate），编排器分别停在 InFlightCapacityExceeded 与 DuplicateInFlight；旧的 register_submit 仍只返回无效句柄。隔离计数不可观测。
```

```ledger
id: FI-039
title: 交易所信息刷新导致标的序号漂移
gate_tag: PRE_D3
scope: 现货
stage: 1A
level: L1
status: PARTIAL
result: NOT_RUN
gate_result: BLOCKED
baseline: 9ed492c
open: open:native/src/live_submit_preflight_harness.cpp#unrecorded_control_plane
refs: test:native/tests/test_store_control_log.cpp#AnotherSymbolAtARecordedIdIsRefusedAndTheLogIsLeftAsItWas test:native/tests/test_store_control_log.cpp#ALogThatGivesAnIdTwoNamesBindsNothing test:native/tests/test_symbol_registry.cpp#FirstRefreshThatRenamesARecordedIdIsRefused test:native/tests/test_symbol_registry.cpp#FirstRefreshThatLeavesARecordedIdOutIsRefused code:native/include/hengyuan/store_control_log.hpp#bind_recorded_symbol_names test:native/tests/test_symbol_registry.cpp#ReorderedSymbolsAreRefused test:native/tests/test_symbol_registry.cpp#RemovedSymbolInTheMiddleIsRefused test:native/tests/test_symbol_registry.cpp#RemovedTrailingSymbolIsRefusedSoItsIdCannotBeReused test:native/tests/test_symbol_registry.cpp#AppendedSymbolIsPublishedAndPublishedIdsKeepTheirNames test:native/tests/test_symbol_registry.cpp#DuplicateNameIsRefused code:native/include/hengyuan/symbol_registry.hpp#identity_refusal
note: 同一个注册表对象内，刷新在持久写入与发布之前按名字核对已发布的 symbol_id：改名、重排、前插、删除与重名一律整批拒绝，原快照保留，拒因经 SymbolRefreshRefusal 返回；只允许在尾部追加新标的。跨重启：`--scope-run` 与 `--cancel-only` 在读取凭据之前用控制面日志记录的 symbol_id → 名字约束首次刷新，改名、缺号或日志自相矛盾即拒绝启动，被拒的列表不写进日志。仍缺：依据只是这份日志（换回旧副本或从未记录过时不约束）；不落盘的模式没有核对；没有运行日志，没有对真实端点验证。
```

```ledger
id: FI-040
title: 恶意时钟接口返回合理时延与巨幅偏移
gate_tag: PRE_D3
scope: 全部
stage: 0 与 1A
level: L1
status: IMPLEMENTED
result: PASS
gate_result: PASS
baseline: a0a7eed
refs: test:native/tests/test_binance_private_rest.cpp#SyncClockRefusesAnOffsetBeyondTheRecvWindowAndPublishesNothing test:native/tests/test_binance_private_rest.cpp#ARefusedSyncLeavesThePreviouslyPublishedSnapshotInPlace test:native/tests/test_transport_policy.cpp#BeyondWindowFails code:native/include/hengyuan/binance_private_rest.hpp#sync_clock code:native/include/hengyuan/transport_policy.hpp#check_clock_skew run:"38135428885@a0a7eed0/ci-native.yml[native-build-test]"
note: PR #165 之后 sync_clock 在发布前用传输策略的 check_clock_skew（本地请求中点对 serverTime，上界为绑定环境的 recv_window_ms）判偏移幅度，越界返回 ClockSkewTooLarge 且不发布，此前已发布的快照不被覆盖；本地假交易所回答“合理时延加 ±8 s、+1 h、−24 h 的巨幅偏移”，客户端一律拒绝；判定信号是单元测试失败，36 个变异体（含偏移校验永不触发、取反、上界放大千倍、检测到仍发布）全部被预期用例杀死，主干 CI Native 的全量构建与测试已成功。
```

```ledger
id: FI-041
title: PR 触及路径过滤并集之外导致零检查合并
gate_tag: PRE_D3
scope: 全部
stage: 0
level: L0
status: IMPLEMENTED
result: PASS
gate_result: PASS
baseline: 6cb56bd
refs: code:.github/workflows/ci-native.yml#"native: gate" code:.github/workflows/ci-python.yml#"py_core: gate" code:.github/workflows/ci-recorder.yml#"recorder: gate" code:.github/workflows/ci-spec-verification.yml#"spec: gate" pr:137@e75316caf pr:139@37226fe48 doc:docs/REQUIRED_CHECKS_RUNBOOK.md#gate test:py_core/tests/test_ci_gate_decision_table.py#test_the_gate_passes_in_exactly_the_two_situations_it_is_meant_to test:py_core/tests/test_ci_gate_decision_table.py#test_the_gate_reports_on_every_pull_request_and_watches_every_job test:py_core/tests/test_ci_gate_decision_table.py#test_a_change_to_any_gated_workflow_runs_this_file pr:440@eb2ed85 run:"53098838499@eb2ed8589/ci-python.yml[pytest]"
note: 出路已落地并实测：纯文档 PR（#139、#141、#142、#150）都得到四个 gate 与五项 CodeQL，被守护作业为 skipped；探针 #140 证明红色 PR 被平台拒绝合并。2026-12-26 闸门的判定表有了入库的回归测试：从四个 workflow 里取出闸门脚本，用 bash 跑遍各作业结果与路径判定的组合，每个闸门恰有两种通过；同时钉住 PR 触发不带路径过滤、闸门总是运行、不在闸门内的作业只有 Owner 决定留在外面的 windows-msvc。2026-12-31 `py_core: changes` 的匹配式与 `push.paths` 覆盖另外三个带 gate 的 workflow（PR #440，合并提交 `eb2ed85`），主干 CI Python 运行成功，四个闸门的判定表在任一闸门改动时都会检查。`native: windows-msvc` 按 Owner 2026-11-28 的决定不在闸门内（见 P2-009）。
```

```ledger
id: FI-042
title: 提交遭遇 5xx 或超时，随后查询返回订单不存在
gate_tag: PRE_D3
scope: 按产品
stage: 1A
level: L1
status: PARTIAL
result: NOT_RUN
gate_result: BLOCKED
baseline: 6cb56bd
open: absent:native/include/hengyuan/*.hpp#reserved_funds
refs: test:native/tests/test_order_lifecycle.cpp#DefaultsAreTheOwnersNumbers test:native/tests/test_order_lifecycle.cpp#HardCapEscalatesWhateverTheQueryCount test:native/tests/test_startup_recovery.cpp#ACrashLoopDoesNotResetTheUnresolvedTime pr:119@ee97a59ff pr:121@8fa47bab2
note: R-10 判据与崩溃循环不重置累计时间（挂钟部分）已有单测；仍缺订单不存在与传输失败的区分、退避抖动、资金预留、出隔离流程与升级事件持久化。
```

```ledger
id: FI-043
title: 用户数据流连接代次由 N 跳至 N+1
gate_tag: PRE_D3
scope: 按产品
stage: 1A
level: L1
status: PARTIAL
result: NOT_RUN
gate_result: BLOCKED
baseline: ca6ac64
open: absent:native/src/*.cpp#make_feed_observation
refs: test:native/tests/test_binance_ws_api_user_data_session.cpp#EveryGenerationSignsAgainAndNeverReplaysAnOldRequest test:native/tests/test_reconnect_barrier.cpp#ARotationRunsDownThenSweepingThenReconciledInThatOrder test:native/tests/test_submit_readiness.cpp#ARotationBlocksFromTheMomentTheOldConnectionIsGoneUntilTheNewOneIsSwept test:native/tests/test_live_submit_orchestrator.cpp#AGenerationChangeRefusesEveryOrderUntilItsSweepIsAnswered test:native/tests/test_binance_ws_api_user_data_session.cpp#ADroppedConnectionIsDownAtOnceAndTheNextGenerationNeedsItsOwnSweep test:native/tests/test_sweep_orchestrator.cpp#ARefusedCallPostsTheSweepRequestAndTheNextCallAfterTheAnswerSendsTheOrder test:native/tests/test_sweep_concurrency.cpp#TheBarrierIsReconciledOnlyOnceEveryOrderThatPrecededTheRequestIsResolvedAndPublished
note: 复验改判（NOT_TESTABLE_YET → PARTIAL）：私网流迁移 M2 起，树内有订阅式会话（`BinanceWsApiUserDataSession`，签名订阅，每个代次重新签名、不重放旧请求；回环测试覆盖）；M3a 起，`ReconnectBarrier`（Down / Sweeping / Reconciled(G)）与 `SubmitReadiness`/`SubmitReadyToken` 存在，`orchestrate_submit()` 的 Gate 2b 在没有令牌时拒单（`OrchestratorGate::NotReady`，未接线同样拒单）：代次变化时从旧连接消失起就拒单，直到新代次自己的清扫回报（状态机表、监督器端到端、编排器与真实回环会话测试覆盖）。M3b 起，清扫的跨线程传输也在树里（请求环 + 夹在对账事件环里的完成标记 + 热线程的 `SweepPump`：编排器测试里一次被拒的调用发出请求，对账线程回答，下一次调用才放行；两线程测试里屏障只在请求之前发出的每个订单都已裁决并发布之后才变成 Reconciled）。M5b-1 起预检线束经流水线运行它们，并在清扫里刷新账户快照（对本地回环服务端证明过，没有对交易所运行过）。仍缺：重连（换代）在真实端点上的验证（2026-11-07 的 Testnet 联调只经历了一代，没有重连），也没有“重连屏障轨迹”产物；旧的 listenKey 路径已于 M5b-2（PR #236）删除。
```

```ledger
id: FI-044
title: 两腿套利在共同步长未求解时发起第一腿
gate_tag: PRE_OWNER_LIVE
scope: 全部
stage: 1C
level: L1
status: NOT_TESTABLE_YET
result: NOT_RUN
gate_result: BLOCKED
baseline: 6cb56bd
open: absent:native/include/hengyuan/*.hpp#INFEASIBLE_CAPITAL
note: 两腿套利线未开工。
```

```ledger
id: FI-045
title: Ed25519 签名后端的签名与后端故障
gate_tag: PRE_OWNER_LIVE
scope: 现货
stage: 1A
level: L1
status: NOT_TESTABLE_YET
result: NOT_RUN
gate_result: BLOCKED
baseline: 6cb56bd
open: absent:native/include/hengyuan/*.hpp#Ed25519
refs: bp:"任务 SPOT-03"
note: 仓库只有 HMAC 后端，任务 SPOT-03 为 P1 可选；本用例仅在签名后端为 Ed25519 时适用。
```

**批 3（蓝图 v2.8.0）**：FI-046 至 FI-057 在主干 `58b60d0` 上按本节同一规则裁定，`baseline` 均为 `58b60d0`；“尚未”的断言写成可失败的引用，实现落地时核对会失败、迫使本文件与蓝图前移。

```ledger
id: FI-046
title: fsync 延迟与超时
gate_tag: PRE_D3
scope: 全部
stage: 0 与 1A
level: L2
status: NOT_TESTABLE_YET
result: NOT_RUN
gate_result: BLOCKED
baseline: 58b60d0
open: absent:native/include/hengyuan/*.hpp#StorageDegraded absent:native/include/hengyuan/*.hpp#STORAGE_DEGRADED
note: 没有 fsync 延迟注入接缝，也没有存储降级状态；写入失败与磁盘满归 FI-005，不在本条。
```

```ledger
id: FI-047
title: 主机接管与旧实例复活
gate_tag: PRE_OWNER_LIVE
scope: 全部
stage: 6
level: L3
status: NOT_TESTABLE_YET
result: NOT_RUN
gate_result: BLOCKED
baseline: 58b60d0
open: absent:native/include/hengyuan/*.hpp#trading_epoch
note: 单节点拓扑，没有围栏控制面与交易纪元（蓝图 L-45）；拓扑待 R-20。
```

```ledger
id: FI-048
title: 工作站离线 30 天与冷备恢复
gate_tag: CANARY
scope: 全部
stage: 4
level: L2
status: NOT_TESTABLE_YET
result: NOT_RUN
gate_result: BLOCKED
baseline: 58b60d0
open: absent:recorder/hy_recorder/*.py#REMOTE_ACKED
note: 录制段只由开发工作站拉取，没有异地冷备（蓝图 L-34）；对象存储选型待 R-19。
```

```ledger
id: FI-049
title: 假公告与盘口背离
gate_tag: PRE_D3
scope: 全部
stage: 2 与 3
level: L2
status: NOT_TESTABLE_YET
result: NOT_RUN
gate_result: BLOCKED
baseline: 58b60d0
open: absent:py_core/*/*.py#CORROBORATED
note: 情报管线未开工；本条只在情报事件接入策略决策（情报阶段四）起适用。
```

```ledger
id: FI-050
title: 在线失效归因
gate_tag: CANARY
scope: 全部
stage: 6
level: L2
status: NOT_TESTABLE_YET
result: NOT_RUN
gate_result: BLOCKED
baseline: 58b60d0
open: absent:py_core/*/*.py#incident_id absent:native/include/hengyuan/*.hpp#incident_id
note: 没有在线有效性监控。
```

```ledger
id: FI-051
title: 时间止损与退出单超时
gate_tag: PRE_D3
scope: 全部
stage: 1A、3 与 6
level: L2
status: NOT_TESTABLE_YET
result: NOT_RUN
gate_result: BLOCKED
baseline: 58b60d0
open: absent:native/include/hengyuan/*.hpp#ExitPending absent:py_core/*/*.py#EXIT_PENDING
note: 没有退出状态机；撤单只有操作员启动的 `--cancel-only`，没有退出单超时触发的撤单。
```

```ledger
id: FI-052
title: 因果沙箱拒绝泄露产物
gate_tag: PRE_D3
scope: 全部
stage: 3
level: L1
status: NOT_TESTABLE_YET
result: NOT_RUN
gate_result: BLOCKED
baseline: 58b60d0
open: absent:py_core/*/*.py#PointInTimeStore absent:py_core/*/*.py#CausalView
note: SAFE-05 的前缀差分只在被采样的 bar 上生效，时点视图与单步沙箱不存在；本条只适用于经任务 3.3 准入门申请准入的策略。
```

```ledger
id: FI-053
title: 撤单结果未知
gate_tag: PRE_D3
scope: 按产品
stage: 1A
level: L2
status: PARTIAL
result: NOT_RUN
gate_result: BLOCKED
baseline: 58b60d0
open: open:docs/HengYuan_v2_全自动量化实盘系统实施指南与TODOLIST.md#"撤单期间部分成交的组合验证仍待完成"
refs: test:native/tests/test_binance_private_rest.cpp#CancelTestnetSpotOrderPreservesInconclusiveAfterHttpFailure test:native/tests/test_binance_private_rest.cpp#UnappliedDeleteIsReportedCancelUnknownUntilTheExchangeSaysFinal test:native/tests/test_order_tracker.cpp#PendingCancelTheExchangeNeverAnswersBecomesUnknownAtTheHardCap test:native/tests/test_binance_private_rest.cpp#TheSameDeleteGoesOutOncePerOpenAndClosesTheOrder test:native/tests/test_binance_private_rest.cpp#TheOwnerAuthorizedResendNeedsALiveGrantAndReusesTheRecordedAlias test:native/tests/test_private_stream_pipeline.cpp#ACancelTheExchangeNeverAppliesIsClaimedForResendOnceAndOnlyUnderTheCancelGates test:native/tests/test_binance_private_rest.cpp#AResendThatLosesToTheFirstDeleteLeavesTheCancelPending test:native/tests/test_durable_audit_sink.cpp#RecoveryRejectsACancelNotSentThatFollowsAResend
note: 已绑定的独占 Testnet 日志保存撤单意图，并支持按数字订单号恢复。能够确认请求未进入写入阶段时，可用 OrderCancelNotSent 恢复原工作状态。待确认撤单超过预算仍无交易所终态时记为 CancelUnknown：继续查询、保留在途资源、计入对账未决数并打印给操作员；`--cancel-only` 持 Owner 授权时可先落盘、再用同一订单号和别名重发一次 DELETE；交易主进程不重发。2026-12-25 在 Testnet 上从“撤单准备已落盘、DELETE 未发出”的状态走通了重发；第一次 DELETE 已到达但未生效的情况未验证。交易主进程仍需只减风险状态下的自动触发，以及超时与部分成交的 Testnet 组合验证。
```

```ledger
id: FI-054
title: 情报源陈旧、乱序、修订
gate_tag: PRE_D3
scope: 全部
stage: 2
level: L1 与 L2
status: NOT_TESTABLE_YET
result: NOT_RUN
gate_result: BLOCKED
baseline: 58b60d0
open: absent:py_core/*/*.py#source_auth_state
note: 情报管线未开工；本条只在情报事件接入策略决策起适用。
```

```ledger
id: FI-055
title: 令牌签发后的时间窗
gate_tag: PRE_D3
scope: 按产品
stage: 1A
level: L3
status: PARTIAL
result: NOT_RUN
gate_result: BLOCKED
baseline: 58b60d0
open: open:docs/NOTSENT_CLOSURE_DESIGN.md#"真实进程的完整持久化延迟注入待执行"
refs: code:native/include/hengyuan/submit_authority.hpp#SubmitAuthority test:native/tests/test_submit_readiness.cpp#RevocationDuringFinalCheckWinsTheClaimCompareExchange test:native/tests/test_submit_final_gate.cpp#RevokedAuthorityRefusesThePreparedOrder test:native/tests/test_submit_final_gate.cpp#KillTriggerAfterPreparedWritesClassBClosureAndReleasesResources test:native/tests/test_submit_final_gate.cpp#AuthorizationTtlExpiresAtTheInclusiveBoundary test:native/tests/test_submit_authority_concurrency.cpp#RevokeThenClaimRejectsTheOldEpoch
note: S5 在 Prepared 持久确认后复核发送条件并一次性消费授权。测试覆盖撤销竞争、熔断后的持久拒绝及资源释放、授权到期边界。待对真实进程注入完整的日志、anchor 与目录同步延迟，验证目标主机时效并记录从签发到发送决定的时间线。
```

```ledger
id: FI-056
title: 孤儿累积与归档崩溃
gate_tag: PRE_D3
scope: 全部
stage: 0 与 1A
level: L1
status: PARTIAL
result: NOT_RUN
gate_result: BLOCKED
baseline: 58b60d0
open: open:native/include/hengyuan/durable_control_plane.hpp#"kIntentOrphanRetainMs are not implemented yet" open:docs/NOTSENT_CLOSURE_DESIGN.md#"源段压实与多代归档策略仍待实现"
refs: test:native/tests/test_durable_audit_sink.cpp#AnOrderThatMovedPastIntentIsNeverAnOrphan test:native/tests/test_durable_audit_sink.cpp#TheIntentOrphanBudgetIsAnExactBound test:native/tests/test_startup_recovery.cpp#AnIntentOrphanBudgetOverrunDegradesStartupAsAFailedRecoveryScan test:native/tests/test_never_sent_orphans.cpp#RepeatedClosuresStayBelowSmallBudgetAndWatermarkSurvivesEvictionAndRestart test:native/tests/test_never_sent_class_a.cpp#FiveFrameLimitKeepsThirdIntentWhenItsClosureHitsTheLimit test:native/tests/test_never_sent_budget.cpp#FailedClosureWithoutAFrameRestoresTheIntentOrphanOnRestart test:native/tests/test_never_sent_runtime_budget.cpp#EveryClassARefusalHasAnAccurateReasonBucketForEveryUnclosedStatus test:native/tests/test_never_sent_class_a.cpp#NinetyPercentStopsTheNextRequestBeforeAnyNewIntent test:native/tests/test_private_stream_pipeline.cpp#RuntimeOrphanBudgetSeedsRecoveryOnceAndSharesItAcrossContexts test:native/tests/test_durable_audit_export.cpp#ArchiveStagingPublishesTheCompleteFileOnlyAtTheFinalPath test:native/tests/test_durable_audit_export.cpp#StrictArchiveSourceRefusesAStaleAnchorAndDefaultExportStillAllowsIt test:native/tests/test_never_sent_reader.cpp#TheVerifierReadsAClosureLogAndReportsVersion6 test:native/tests/test_durable_audit_export.cpp#RawSegmentArchivePreservesTheAnchorIdentityAndLogBytes test:native/tests/test_never_sent_writer.cpp#APartialFirstV6FrameIsCutBackToTheArchivedV5Boundary test:native/tests/test_never_sent_writer.cpp#ACorruptOrTruncatedMigrationArchiveFailsClosedWithoutCuttingTheSource
note: S6 覆盖类 A 拒绝的 NeverSent 持久记录、活动日志帧数上限和写入失败后的孤儿恢复。SAFE-07a 覆盖恢复计数初始化、运行期拒绝分类、分级告警和达到 90% 阈值后停止写入新 Intent。原始段归档保存原有帧、锚点和存储标识。S7 离线测试覆盖迁移清单截断、首个 v6 帧撕裂和完整 v6 帧落盘后锚点滞后。CTest S7ProcessRecovery 通过独立子进程退出和重启覆盖后两种恢复状态。源段压实、多代归档及目标主机实际中断恢复仍待验证。
```

```ledger
id: FI-057
title: 订阅校验不受支持与额外订阅
gate_tag: PRE_D3
scope: 现货
stage: 1A
level: L2
status: PARTIAL
result: NOT_RUN
gate_result: BLOCKED
baseline: 58b60d0
open: absent:native/include/hengyuan/*.hpp#CapabilityUnsupported absent:native/include/hengyuan/*.hpp#CAPABILITY_UNSUPPORTED
refs: test:native/tests/test_binance_ws_api_user_data_session.cpp#TheStreamIsConnectedOnlyOnceTheListingNamesExactlyTheConfirmedSubscription test:native/tests/test_binance_ws_api_user_data_session.cpp#AListingThatIsNotExactlyTheConfirmedSubscriptionEndsTheSession test:native/tests/test_binance_ws_api_user_data_session.cpp#ARefusedListingEndsTheSessionAndKeepsStatusCodeAndRetryAfter
note: PARTIAL：回环单测断言只有订阅列表恰好列出刚确认的订阅时流才算已连接，列表不符或列表请求被拒答时会话结束并保留状态码（不以订阅确认推定就绪）；能力不受支持的单独分类与私网流降级状态不存在；2026-11-07 起 Testnet 上有了交易所一侧的证据（蓝图 L-39：未登录的连接上 `session.subscriptions` 回 200 并恰好列出那一个订阅），生产端点仍无。
```

```ledger
id: FI-058
title: POST 回复的状态集与成交量不自洽
gate_tag: PRE_D3
scope: 现货
stage: 1A
level: L1
status: PARTIAL
result: NOT_RUN
gate_result: BLOCKED
baseline: 9ed492c
open: absent:native/tests/*.cpp#SIGKILL
refs: test:native/tests/test_binance_private_rest.cpp#AReplysStatusAndExecutedQuantityMustAgreeWithEachOtherAndWithWhatWasSent test:native/tests/test_live_submit_orchestrator.cpp#AReplyThatNamesAStateNoNewOrderCanBeInIsAnUnknownResultNotADurableFrame test:native/tests/test_live_submit_orchestrator.cpp#AnExpiredInMatchReplyLeavesALogTheNextStartCanRecoverFrom pr:241@1e104d7 test:native/CMakeLists.txt#OrderSubmitCrashBadReplyBeforeOutcome test:native/CMakeLists.txt#OrderSubmitCrashBadReplyAfterOutcome
note: PARTIAL：解析器只认 NEW（成交为零）、PARTIALLY_FILLED（严格居中）、FILLED（等于发出量），编排器另有守卫把不是 Submitting 合法后继的回复按未知结果处理（单测，PR #241）。2026-12-26 增加进程退出类崩溃测试：回复自称 EXPIRED，在未知结果帧写入之前与确认之后分别以 std::_Exit 退出，新进程都回放为 Recovered（不是 Corrupt）、订单 Ambiguous、无交易所订单号、不记为 NeverSent、提交端口只进入一次，查询给出 Expired 后才持久落定。崩溃测试只走编排器的状态守卫且只用了 EXPIRED 一种；成交量自相矛盾的回复由解析器拒绝，没有崩溃注入；从未对真实交易所观察过这类回复；进程退出不是外部强杀，更不是断电。
```

```ledger
id: FI-059
title: 交易范围签名或执行身份不符
gate_tag: PRE_OWNER_LIVE
scope: 现货
stage: 1A
level: L1
status: PARTIAL
result: NOT_RUN
gate_result: BLOCKED
baseline: 01043c3
open: open:docs/SCOPE_APPROVAL_DESIGN.md#"生产账户与 YubiKey 实机签名仍待验证"
refs: code:native/include/hengyuan/trade_scope_grant.hpp#VerifiedTradeScope test:native/tests/test_trade_scope_approval.cpp#TradeScopeGrant test:native/tests/test_trade_scope_approval.cpp#AccountRiskPolicySignatureBindsStoreVersionAndLimits
note: 规范载荷、P-256 签名、执行身份与生产安装检查已有实现。生产设备与账户验证待完成。
```

```ledger
id: FI-060
title: 交易范围额度确认与恢复
gate_tag: PRE_OWNER_LIVE
scope: 现货
stage: 1A
level: L1
status: PARTIAL
result: NOT_RUN
gate_result: BLOCKED
baseline: 01043c3
open: open:docs/SCOPE_APPROVAL_DESIGN.md#"生产账户与 YubiKey 实机签名仍待验证"
refs: code:native/include/hengyuan/durable_audit_sink.hpp#trade_scope_balance test:native/tests/test_durable_audit_sink.cpp#MixedLegacyAndScopedPreparedReplayChargesQuoteAndRequiresReactivation test:native/tests/test_trade_scope_approval.cpp#AccountPeriodCapSurvivesScopeReplacementAndResetsAtUtcDayBoundary
note: Prepared 同时记录范围额度和账户 UTC 日额度。持久确认的 NeverSent 归还对应扣款。订单日志恢复范围序号、已用日额度和受限退出保留量。
```
