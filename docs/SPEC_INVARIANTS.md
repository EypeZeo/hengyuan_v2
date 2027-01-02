# SPEC_INVARIANTS.md — 机械可核查的规格不变量清单

来源：`docs/SUBMITPORT_REAL_IMPLEMENTATION_SPEC.md`（当前 Revision 73 / Architect review round 72）+
`docs/BINANCE_PRIVATE_REST_L4_SPEC.md`（当前 Revision 72；其 Revision N 对应 round N 至 Revision 67，68–72 的 changelog 不再标 round；注意 L4 文件内部的 round 计数与
SUBMITPORT 文件不是同一套编号（SUBMITPORT 的 Revision N 对应 round N-1），两者靠 changelog 里的 "see L4 revision N" 互相交叉引用）。

> **方向更新（2026-08，owner 决策）**：真实自动下单已成为明确开发目标——L4 spec（rev 72）是下一
> 实现里程碑，L5 spec（rev 73）紧随其后，两份均为已接受的实现蓝图（见 `CLAUDE.md`）。本清单历史条目
> 中出现的"`SubmitPort` 永久 mock-only"等表述记录的是**当时该轮的范围裁决**，已被本方向更新取代；
> 字段 / ABI / 不变量级别的权威事实不受影响。

## 这份清单解决什么问题

两份 spec 经过几十轮审阅后，绝大多数新 bug 不是原始设计缺陷，而是标记为
"self-inflicted"、"conflicts between round-N fixes themselves"、
"one branch updated, sibling states/docs still on old semantics" 的**同一个事实在 prose 里被复述多处，
改一处漏了另一处**。这份清单把这些反复被确认过的"权威事实"从 changelog 里提取出来，作为独立于正文的
一等公民产物，配合 `tools/spec_xref_check.py` 做机械交叉核查——而不是每次改动都要求审阅者凭记忆判断
"还有没有别的地方也提到这个"。

## 用法

修改任一 spec **或已落地的 header** 前，运行：

```bash
python tools/spec_xref_check.py is_exchange_final AuditAppendResult
```

搜索范围是两份 spec **加上** `native/include/hengyuan/durable_control_plane.hpp`、
`order_lifecycle.hpp`——一旦某条不变量落地成代码，spec↔代码漂移就是最主要的失效模式，只搜 prose
看不见它。不带参数运行会检查本文件登记的全部符号；`--quiet` 只报问题（CI 模式）；登记符号在所有
被搜文件里零命中时退出码为 1（清单过期信号），由
`.github/workflows/ci-spec-verification.yml` 作为门禁。

**这个工具已经抓到过真实漂移**：`FrameTimeKind` 的枚举值在移植进 header 时被写成
`ServerCorrected`，而 spec §6.1.1 的权威定义是 `ServerCorrectedUtc`——把 spec 与 header 的命中并排
列出来的那一刻就暴露了。同时暴露的还有一个更隐蔽的语义错误：header 当时把默认值设成
`UnknownBootstrap` 并自称"fail-closed"，实际恰恰相反——`UnknownBootstrap` 是**被排除在** age/TTL
计算之外的，未打戳的帧会静默通过所有陈旧性检查；spec 的默认值 `ServerCorrectedUtc` 配
`recorded_utc_ms=0` 反而会算出极大的 age 而触发 hard-lag 围栏，才是真正的失败关闭。

## 不变量清单

每条格式：`符号名` — 当前生效的权威定义 | 首次确立 round | 曾经因为"漏改兄弟处"导致 bug 的 round（如有）

### 状态机 / 分类函数

- `OrderType` — `{Limit, LimitIoc}`，都是交易所的 `type=LIMIT`，时效分别为 GTC、IOC（`order_time_in_force()`）。回包与查询必须
  回同一个值。`OrderIntentCreated` 记录的 `detail_code` 记类型（`1` = IOC，其余按 GTC），恢复时读回；后续记录的 `detail_code`
  另有用途。IOC 过期回包按 `Submitting → Accepted`/`PartialFill` `→ Expired` 两帧落盘。放行 IOC 的闸门只有签名范围
  `authorizes()`；人工确认门、撤单、`authorizes_exit()` 只认 `Limit`。| 首次确立 2027-01-02（ADR-019 D7 修订）
- `is_exchange_final` — 权威返回集合仅为 `{Filled, Cancelled, Rejected, Expired}`。**不包括**
  `Reconciled`（round 24 曾被错误纳入，与 §6.5 的权威定义矛盾，round 24 修复移除）；**不包括**
  `EscalatedToOperator`（这是它和 `is_terminal()` 的关键区别，round 9 引入这个区分，为了不让 compaction
  丢弃一个未解决的升级订单仍需要的快照）。| 首次确立 round 9 | self-inflicted: round 15→16
  （曾遗漏 `AbortedPreSend` 导致 checkpoint 永久泄漏，round 16 修复补上；但 round 17 该状态本身被整体
  移除，这个特判又变得没有意义——见下一条）
  - **代码现状（2026-10-25 更正）：已定义，并已有生产调用点。** `order_lifecycle.hpp` 的这个谓词现在被恢复
    扫描（`durable_audit_sink.hpp` 跳过已终局的订单）、编排器 Gate 13、`order_tracker.hpp` 的槽位释放与
    `drain_reconcile_events()` 使用。此前这里写着"除 ABI 测试外无任何生产调用点"，是相关 PR 合入后没有回头更新
    的过期措辞；压实侧的保留规则是否使用它，本次更正没有核对。
  - **不要**把 `order_lifecycle.hpp:93`（`validate_transition` 开头的 `is_terminal(from)` →
    `AlreadyTerminal`）改成 `is_exchange_final`：那里是纯状态机守卫（"没有任何自动转移离开此状态"），
    改了会**放行** `Reconciled →` 和 `EscalatedToOperator →` 的自动转移，是回归而非修复。
- **[已裁决] `Reconciled` 不是活跃转移目标** — 曾经的分歧：spec round 24 说"no code path in this
  design ever targets it as a live transition"，但代码 `order_lifecycle.hpp` 的 `validate_transition`
  在 `case OrderState::Ambiguous` 下曾**明确放行** `Ambiguous → Reconciled`，两者不能同时为真。
  **裁决：改代码，采纳 spec 一侧。** `Ambiguous` 现在直接指向 reconciliation 查询实际发现的具体
  exchange-final 状态（`Filled`/`Cancelled`/`Rejected`/`Expired`）或 `EscalatedToOperator`，不再有
  任何路径指向 `Reconciled`——这也更贴近 L4 spec 里 `apply_confirmed_state()` 的真实设计（把
  `confirmed_state` 映射到对应的具体 `OrderState`，而不是丢弃细节塞进一个通用"已核实"桶）。
  `Reconciled` 枚举值本身**保留**（不像 `AbortedPreSend` 那样整体删除），仅作为历史/文档意义上的
  标记——`is_terminal(Reconciled)` 仍为 `true`，`is_exchange_final(Reconciled)` 仍为 `false`，
  但由于该值现在彻底不可达，这两个判定实际上已经不会再被触发。
  **刻意未做的事**：`Ambiguous → Accepted`/`Ambiguous → PartialFill`（"发现订单其实还活着，需要继续
  跟踪"这类结果）没有加进来——这属于轨道 A 第 3 项（reconcile/poll 循环）的范围，不属于这次纯状态机
  层面的裁决，留到那时候一起设计,避免本次改动的范围超出"消除 spec/代码矛盾"这一件事。
- `OrderState::AbortedPreSend` — **已被移除，不是活跃状态**。round 17 的结论：`Submitting` 只在 Gate 9
  `OrderSubmitPrepared` 真正 `.acked()` 之后才会被设置一次，pre-send 失败根本不会经过 `Submitting`，
  因此这个状态、它的 transition、`is_terminal()`/`is_exchange_final()` 里的特判全部撤销。**任何 spec
  文本如果还把 `AbortedPreSend` 当作活跃状态处理，即为过期表述。**2026-10-25 补记：R-18 / R-22 提议的
  NotSent 闭合（docs/NOTSENT_CLOSURE_DESIGN.md，formal/notsent_closure.tla）不是它的复活**——它是一个
  事先决定了不发送的所有者写下的正向持久事实，不能由追加失败、超时或恢复推出；旧的双发反例仍是
  formal/durable_log_recovery_abortedpresend.cfg，新模型里另有同构的必败配置。| 引入 round 13(rev14)，
  废弃 round 17(rev18)
- `Submitting` 状态赋值时机 — 权威定义：仅在 **Gate 9**，`OrderSubmitPrepared` 被 `.acked()` 之后设置
  一次；**不在 Gate 6**（in-flight 注册）设置。| round 17 修正（此前版本的 pseudocode 注释曾在 Gate 6
  处赋值，是当时那一整条矛盾链的根源）

### ABI / 结构体

- `AuditAppendResult` — 权威定义：**struct**（不是裸 enum），必须带 `.sequence` 字段 +
  `.acked()` 方法；两份文件内所有 `append_*`/`append_durable` 的返回值比较都必须用 `.acked()`。
  唯一定义位置：共享头 `hengyuan/durable_control_plane.hpp`（round 10 起强制——此前两份文件各自维护
  同名 mirror 定义，是 ODR 问题）。| 首次确立 round 9(rev10) | self-inflicted 修复 round 14(rev15)
- `OrderRecoveryCheckpoint` — 权威定义：**不含** `own_sequence`/`last_event_sequence` 字段
  （round 14 曾引入又在 round 15 撤回——该字段要求写入前先知道自己尚未分配的 sequence，逻辑循环，
  在 group commit 下不可构造）。checkpoint 的 sequence 一律从 frame header 解码时读取；后续引用一律用
  `AuditAppendResult.sequence`（写入后立即捕获），从不预测。| 引入 round 13(rev14) | self-inflicted
  修复 round 14→15(rev15→16)
- `ExportOutboxRing` — 权威定义：固定容量 SPSC ring，**唯一所有者是 durable sink**（不是
  `ExternalAnchorClient`——round 15 曾有归属矛盾：prose 说 export worker 拥有/耗尽 FIFO，
  `ExternalAnchorClient` 接口注释又说 client 自己维护，round 16 修复统一到 sink 唯一所有）。
  | 首次确立 round 15(rev16) | self-inflicted 修复 round 16(rev17)
- `ExportTuple` — round 17(rev18) 才补齐实际结构定义（此前 `ExportOutboxRing`/`ExternalAnchorClient`
  已经在引用一个未定义的类型）。
- `DecodedOrderFrame` — §6.1.4 replay 循环用的解码后 frame 类型；同状态 replay 分支必须传
  `record.event`（不是原始 `DecodedOrderFrame` 本身）——round 14 的类型安全修复遗漏了一个分支，
  round 15 才补齐两个分支一致。
- `FrameTimeKind` / `recorded_utc_ms` — 权威位置：**frame header**（不是任一 payload 字段），
  被完整 frame MAC 覆盖，所有 frame 类型统一读取、统一写入。（round 18 之前曾要求逐个 payload 各自
  携带，对没有该字段的 payload 类型直接不可实现。）**枚举定义站点是
  `hengyuan/durable_control_plane.hpp`**（spec §6.1.1 的 CANONICAL 块自己这么写的），枚举名与数值
  必须与 spec 逐字一致：`ServerCorrectedUtc = 0`、`UnknownBootstrap = 1`。数值是 wire ABI 且被 MAC
  覆盖，重新编号会让所有历史帧被静默重解释。
  - **默认值必须是 `ServerCorrectedUtc`**，不是看起来更保守的 `UnknownBootstrap`：后者被排除在
    age/TTL 计算之外，未打戳的帧会静默通过陈旧性检查；前者配 `recorded_utc_ms=0` 会算出极大 age
    而触发 hard-lag 围栏。spec 对"无可信时钟"的失败关闭手段是**拒绝 append**，不是靠这个默认值。
  - `UnknownBootstrap` 仅对 spec §6.1.1 那张封闭 allowlist 里的 record type 合法；其余类型在无时钟时
    必须拒绝/推迟 append。
- `ExportTuple` — **tip 锚点记录**，字段为 `store_uuid_lo`/`store_uuid_hi`/`generation`/`sequence`/
  `tip_mac`(32 字节)/`key_id`/`enqueued_utc_ms`/`time_kind`。outbox 导出的是**持久化日志的链尖**，
  **没有 payload 字段**。`time_kind` 按 spec 原样是裸 `std::uint8_t`（承载 `FrameTimeKind` 值的
  wire 字段），不是枚举成员——照抄，不要"改进"。
  - **反面教材（本条存在的原因）**：初版 header 在这里**虚构**了一个 `payload[256]` + `payload_len` +
    `set_payload()` + `payload_view()`，与 spec 字段几乎零重叠；随后还在那个虚构缓冲区上"发现并修复"
    了一个越界读，并为它写了 4 个测试。全部 381 个测试通过、符号级 xref 也通过。
    **单元测试证明类型「行为符合它自己的写法」，完全不证明「它是照 spec 写的」**。
    定义级检查由 `tools/spec_enum_diff.py` 负责。
- `ExportOutboxRing` — `class`（**不是** `SpscRing` 的别名），`kCapacity = 256`，消费侧是**两阶段**：
  `peek_oldest()` 读取但**不移除**；只有在外部锚点真正 Ack 且 `LastRemoteAckedTip` 已持久更新后，才
  调用 `pop_after_remote_ack()` 推进 head。**pop-on-read 的环会在远端确认前就丢帧**，正是两阶段设计
  要防的那类数据丢失。所有权（round 16 P0）：环由 durable sink **独占**，`ExternalAnchorClient` 是
  无队列、无积压、无重试状态的纯传输客户端。
  - `size()` 的 load 顺序：**先读 `head_` 再读 `tail_`**。生产者推进 `tail_`、消费者推进 `head_`
    （与 `hy::SpscRing` 的索引角色相反），后读 `tail_` 保证 `tail >= head`，结果不会无符号下溢。
- `.xgc` / `CompactionIntentGcAuthorizedWire` — **当前权威版本：v2 / 316 字节 /
  `HY-COMPINTENT-GC-v2`**，内嵌 `DurableCleanupAuthEvidence`；legacy v1（204 字节）只作为 fail-closed
  识别对象，不再是活跃写入格式（round 67 引入 v1/204B，round 71 升级到 v2/316B）。**任何 spec 文本里
  把 "204B" 或 "v1" 当作活跃格式描述均为过期表述**——round 72(rev73) 本身就是在修复正文残留的
  204B/顺序错误引用，是这份清单存在意义最直接的证据。
- `CompactionIntentGcAuthorizedWire` 清理顺序（PostSeal/Abandon 终止路径）— 权威顺序：
  **CAPTURE → unlink C/A → CREATE `.xgc`(v2/316B) → TipExportProducerResume（幂等）→ GC `.x1` →
  clear Intent → unlink `.xgc`**。`TipExportProducerResume` 是幂等操作，**不是** Mode B 恢复判定的
  证据来源（round 72 明确排除这个曾经的误用）。

### `SubmitOutcome` / `OrchestratorGate`（rules_version fast-reject，部分落地）

- `SubmitOutcome::StaleRulesVersion = 5`、`OrchestratorGate::SubmitStaleRulesVersion = 21` — **数值
  照抄 spec**（`SUBMITPORT_REAL_IMPLEMENTATION_SPEC.md:789`/`:842`），故意跳过 `SubmitOutcome::
  RateLimited = 4` 和 `OrchestratorGate` 的 `SubmitPartialFill=18`/`SubmitFilled=19`/
  `SubmitRateLimited=20` 三个值——这三个值在代码里**尚未存在**，编号上留空，不是"下一个可用位置往上排"。
  `tools/spec_enum_diff.py` 把 `RateLimited` 记为 `MISSING_IN_CODE`（警告，非冲突），这是故意的当前
  状态，不是待修的 bug。
- `rules_version`（`SymbolRules` 的字段，`account_truth.hpp`）+ `SubmitPort::CurrentRulesVersionFn`/
  `current_rules_version()`（`live_submit_orchestrator.hpp`）+ `orchestrate_submit()` 里紧跟在
  `pre_trade_rules_snapshot` 捕获之后的 Gate 1 快速拒绝——这是 spec §2.1/§2.2 TOCTOU 防护链**已落地
  的部分**。`ctx.pre_trade_rules_snapshot` 是从 `*ctx.symbol_rules` 捕获的唯一副本，全程只用它，
  `validate_pre_trade()` 和 `SubmitPort::call()` 都不再二次解引用原始指针——这才是真正关闭 TOCTOU
  窗口的机制，Gate 1 本身只是快速失败，不是正确性的来源（spec 原话）。
  - **刻意未做的事**（都不是遗漏，是明确的范围裁决）：Gate 1 的位置是插在既有"Gate 6+7 预交易校验"
    块的开头，**不是**挪到整个函数最前面（spec 自己的 §3 把它排在 Audit 之前）——把它挪到最前面等于
    要连带重排 Audit/KillSwitch/DryRun/Signer/Depth 这几个既有 gate 的顺序，是单独一件更大的事。
    `SubmitOutcome::RateLimited`、`PartialFill`/`Filled` 的 fill-data 路由、L4 的限流冻结接线，全部
    留待后续（冻结的进程内部分后来已接上，见“崩溃恢复 / Freeze 子系统”）。
  - **一个真实的 GCC-only 发现**：`live_submit_evidence_harness.cpp` 里有第二个 `switch
    (OrchestratorGate)`（`gate_name()` 辅助函数），MSVC `/W4` 没有对新增枚举值缺失 case 报警，GCC
    `-Wswitch` 报了——本仓库"两边工具链都要跑"这条规则又抓到一次真实分歧。
- `OrchestratorGate::NotReady = 23`（私网流迁移 M3a，`PRIVATE_STREAM_MIGRATION_DESIGN.md` §5.4）— **spec 之外的追加值**，
  接在 spec 钉死的最后一个值 `AuditWriteNotAcked = 22` 之后；`tools/spec_enum_diff.py` 对 `OrchestratorGate` 只查数值冲突
  （delta 区块不查成员），这个值零冲突，也不会被它感知——正确性靠 `test_live_submit_orchestrator.cpp` 里钉死数值的用例。
  - **位置**：Gate 2b，在 Gate 1（审计）和 Gate 2（熔断）**之后**、Gate 3（证据）之前，不是设计文档表里写的“最前面”：审计 sink
    必须能记下这次拒绝，熔断被触发时也要继续报告自己（`KillSwitchNotNormal`），所以就绪门排在两者之后；两个顺序都有用例钉死
    （用例 AuditCheckedBeforeReadiness / KillSwitchCheckedBeforeReadiness / ReadinessCheckedBeforeEvidence /
    ReadinessCheckedBeforeEveryLaterGate，在 test_live_submit_orchestrator.cpp）。
  - **未接线 = 拒单**（`ctx.readiness == nullptr` → `NotReadyReason::Unwired`），与周围所有可空字段的“未接线 = 行为不变”
    相反，这是刻意的反向：一个忘了接就绪门的调用点不能是静默放行。拒绝落审计环为 `PreflightFailed`，`detail_code` =
    `NotReadyReason`，`detail_msg` = 原因名；先于任何 durable 写入（没有 Intent 帧）、先于任何发送。
  - 原因的优先级是固定的（`NoProbe` > `KillSwitchNotNormal` > `TradeScopeInvalidated` > `StartupNotReady` > `FeedDown` / `BarrierSweeping` >
    `ClockNotReady`），`authorize()` 每次决定前先用新读到的 `FeedObservation` 刷新屏障，所以正确性不依赖主循环有没有跑过。
    `GenerationMismatch` 是屏障 `observe()` 之后结构上不可达的防御分支（保留是为了屏障将来被改动时令牌不会悄悄变弱）。
  - 两个 `gate_name()` 穷举 switch（`live_submit_evidence_harness.cpp`、`live_submit_preflight_harness.cpp`）补了 `NotReady` 的
    case——上一条的 GCC `-Wswitch` 硬约束，这次在写代码时就核对了，没有等 GCC 来报。
  - `test_submit_readiness_guard.cpp`：每个构造 `OrchestratorContext` 的生产位置都被固定（个数 + 给 `.readiness` 的确切文本，
    显式 `nullptr` 会被抓到）；`SyntheticReadiness` 只允许三个演练/线束文件使用；`SubmitReadyToken` 只有一个铸造点和一个友元；
    每个 `drain_user_data_events()` 调用的屏障参数被固定（旧 listenKey 流的三个无屏障调用点已随 M5b-2 删除，之后守卫不再允许无屏障的调用点）。
- 屏障的扫描传输（私网流迁移 M3b，`PRIVATE_STREAM_MIGRATION_DESIGN.md` §5.3）— **没有新的跨线程原语、没有新的原子量**：请求走一条
  `SweepRequestRing`（`SpscRing<SweepRequest,4>`，热线程写、对账线程读，最新的 epoch 胜出）；回答是 `ReconcileEventKind::SweepDone`
  标记，**夹在既有的 `ReconcileEventRing` 里**，不是设计文档草案里的第二条报告环（偏离了批准的 5 行计划，理由：FIFO 让“标记排在它之前
  产生的每个裁决之后”由构造保证，第二条环需要一个计数器加一条“发布够数才应用报告”的规则）。内存序只由已有的 `SpscRing` 提供；
  TSan/ARM64 覆盖来自 test_sweep_concurrency（三张清单都登记了，没有新的负控，因为没有新的原子协议）。
  - **四条顺序**（缺一条，模型的 ReconciledIsSwept 或 TokensOnlyWhenReady 就会破；formal/reconnect_sweep.tla 每条一个开关、每个开关一份
    必须失败的配置，CI 的 Model: reconnect_sweep 步骤反向检查它们）：① `poll_once()` **先取请求、后排空入口环**（请求之前发出的订单
    一定已在环里）；② 标记在 FIFO 里排在它之前产生的每个裁决之后，所以 `drain_reconcile_events()` 弹出标记时，之前的裁决都已持久确认
    并发布（持久追加失败时队首阻塞，标记留在环里，没有任何旁路）；③ 回答按 epoch 校验：只有对当前 epoch 的回答才算；
    ④ 热线程先 `observe()` 再应用回答，`account_fresh` 由热线程求值（`SweepAccountProbe`），不跨线程传谓词（M5a-1 起按清扫纪元回答、不再按请求发出的时刻，见下面 “账户刷新”）。
  - **失败关闭的几处取舍**（刻意的，不是遗漏）：`SweepAccountProbe` 未接线 ⇒ 账户永不“新鲜” ⇒ 屏障永不完成（M5 之前没有东西刷新账户，
    所以 M3b 本身不会放行任何订单）；升级给操作员的订单永久计入 `unresolved`（`count_unknown_fate()` = 不可轮询的未终态订单 + 已升级
    未平的订单）——有一笔这样的订单，屏障就回不到 `Reconciled`（操作员的回路不存在，设计文档附录 D）；事件环满时裁决推迟、订单保持
    “未回答”，标记推送失败则重试（`marker_push_failures`）；请求环满时请求被撤回（`on_sweep_request_undelivered`，下一次再发同一个
    epoch，不计超时）；一次扫描里的查询不比订单自己的节奏慢，等待上限 `sweep_retry_interval_ms`。
  - **接线**：`OrchestratorContext` 里的 sweep 成员（`SweepPump*`）在 `orchestrate_submit()` 最前面 `service()`，先于对账排空；`drain_reconcile_events()`
    的第 8 个参数是标记的接收者，**不传就把标记消费并丢弃**（屏障永不完成，同样失败关闭）。生产里只有编排器传它，所有线束/演练不传；
    没有任何生产的 `poll_once()` 调用传 `SweepJob`（M5 接线并写进守卫）。
  - `test_barrier_sweep_guard.cpp`：`poll_once()` 里取请求在排空入口环之前；标记只有一个制造点（`poll_once()`），屏障报告只有两个应用点
    （`SweepPump` 与 `SyntheticReadiness`）；请求只由 `SweepPump` 制造和推送、只由 `SweepJob` 弹出；每个生产 `drain_reconcile_events()`
    调用的参数个数与 sink 参数的确切文本被固定；没有生产的 `poll_once()` 带 `SweepJob`。
- 路径 ③ 的持久优先（私网流迁移 M4，`PRIVATE_STREAM_MIGRATION_DESIGN.md` §6，审计 P1-002 的第二条路径；Owner 于 2026-11-01 说“合并 220 221 222，开始 M4”，对 PR #224 说“合并 224 225”；Tier B；PR #224，合并提交 9675b6c）— `drain_user_data_events()` 先落持久帧、
  再折进 `PositionTruth`。**没有新的跨线程原语、没有新的原子量**：影子、待定表、发布者全部是热线程独占状态（发布者不可拷贝不可移动，须比每次排空调用
  都长寿）；并发覆盖仍来自 test_reconcile_concurrency / test_sweep_concurrency，它们的热线程现在也带影子。
  - **持久影子 `DurableShadow`**（`order_durable_path.hpp`，纯函数头，只依赖 `order_lifecycle.hpp`）：`OrderFillContext` 的每个槽位记下“日志现在对
    这个订单说了什么”（最后一个已确认帧的状态、累计成交量的高水位——与恢复扫描自己的高水位一致、`maybe_submitting`）和订单发出时的数量
    `intended_qty_ticks`（0 = 未知，此时任何成交都被拒绝）。**它只在持久 ACK 之后移动**（`OrderFillContext::durable_acked()`），并且**每一处**写订单帧
    的地方都必须移动它：编排器的 7 个帧统一经 `detail::append_order_frame()`（Intent 在登记之前确认，所以对它是空操作）、对账发布者、用户数据发布者；
    恢复路径在 `apply_recovery()` 里用 `shadow_of_recovered()` 播种（恢复出的 `Ambiguous` 检查点可能对应日志里的 `Submitting`，ABI 钉住的检查点说不出
    来，所以影子带 `maybe_submitting`，第一个 ACK 之后才变确切）。超前（ACK 之前就动）与落后（漏一处）都会让之后规划的帧非法、下次启动整本日志 `Corrupt`，
    所以 `test_order_durable_path_guard.cpp` 逐点钉死：谁能追加订单帧（按文件的计数表）、谁能移动影子（计数）、谁能赋值影子（只有 `OrderFillContext` 的三处）、
    每个写者内部的文本次序（规划 → 追加 → 影子 → 折叠 → 环记录）、`track()` 必须带数量。
  - **规划**（`plan_observation()` / `plan_resolution()` / `state_path()`，全由 `validate_transition()` 推导，不抄状态表）：目标只能是交易所能说的 7 个状态
    （对账路径多一个本地决定 `EscalatedToOperator`）；结果是 Write（可带**一帧** `Ambiguous` 前缀）、Stale（日志已说过或已更晚，不写）、Unreachable（写了
    就会破坏回放或自相矛盾，拒绝）。前缀只在它为真的地方给：`Submitting` 到只有 `Ambiguous` 才到得了的状态，或恢复订单中两种可能末帧不都合法的目标；
    `Accepted`/`PartialFill` 永不补（`→ Ambiguous` 不是边，也不是事实）；影子仍为 `Intent` = 有写者漏了 ACK 点，一律拒绝。**写者侧对每一帧都检查成交量**
    （不降、不超 `intended_qty_ticks`、无意图量则拒绝任何成交），比恢复扫描严——扫描只对“同状态重复帧”检查，状态转移帧只看 `validate_transition()`，所以
    转移帧上的超量或回退会被它静默接受（蓝图附录 D 的 L-51，随 M4 合入后的文档同步登记；收紧扫描是格式兼容性决定，不在 M4）。任务 1A.7-C0 已补
    `CancelRequested → Accepted / PartialFill`（L4 §6.6 的撤单未赢观察），同状态累计成交增长也会写帧；REST 的当前快照允许双向收敛，
    WS 则把无新增成交量的迟到 `NEW/PARTIALLY_FILLED` 判为 Stale，只有更大累计量能证明撤单中的新成交，避免旧报告把状态倒退。
  - **持久撤单准备**：`OrderCancelPrepared` 属于 v6 订单帧，记录工作单的数字订单号、撤单别名、标的和精度。写入限定为独占打开后对恢复出的实际工作单的首个追加。
    Testnet 执行入口核对绑定账户和交易所工作状态，收到准备帧 ACK 才发出一次 DELETE。重启查询使用保存的数字订单号和精度。查询仍为工作状态时可持久化累计成交的增长，
    订单留在撤单待确认状态。终态未写入时保留恢复记录和在途资源。已有的交易所 `PENDING_CANCEL` 观察仍遵循其原有状态转换规则。
  - **撤单结果未知（`CancelUnknown`）**：带 `pending_cancel` 的订单在本进程内超过预算仍无交易所终态即标记（预算同 R-10 隔离判据：已发送查询满
    5 次且满 5000 ms，或满 15000 ms；未发出的查询不计数）。标记是 reconcile 线程的内存状态，不新增 `OrderState`、不写持久帧，重启后重新计时。
    标记不升级、不释放、不改状态，订单继续按在途节奏查询，并计入 `count_unknown_fate()`，之后的扫描不能使 barrier 进入 `Reconciled`，直到交易所终态
    使其移出跟踪表。标记出现之前已经完成的扫描不撤销。撤单暂存不依赖 barrier，其他工作单的撤单不受影响。
  - **撤单重发**：`resend_recovered_testnet_cancel` 只对恢复出的待确认撤单使用。交易所按数字订单号查询仍为工作状态、累计成交与日志一致时，用同一订单号和
    已记录的撤单别名再发一次 DELETE，每次独占打开至多一次。发送前追加一帧与原准备帧身份相同的 `OrderCancelPrepared`，获得 ACK 才发送。扫描只接受订单号、
    别名、标的、精度和累计成交都相符的重复帧。重发帧之后永远不得写 `OrderCancelNotSent`（第一次 DELETE 可能已经发出），重发被本地拒绝时撤单仍为待确认。
    重复帧沿用 v6 布局；早于本条的版本读到重复帧会判日志损坏，只能向前升级。`--cancel-only` 在本次激活有 Owner 授权、且没有新的工作单可撤时，经 `PrivateStreamPipeline::take_cancel_resend()` 认领一个 `CancelUnknown` 订单，再走 `resend_handed_off_cancel`（门与新撤单相同：熔断状态、授权、槽位归属，每个槽位代次认领一次）。该认领同时读 reconcile 侧跟踪表、写 hot 侧认领记录，只允许单线程同时驱动两个 tick 的进程调用。不带授权的 `resend_recovered_testnet_cancel` 仍没有程序调用。
  - **撤单请求未发送**：同步调用确认未进入请求写入阶段后，可在同一独占打开期间追加 v6 的 `OrderCancelNotSent`。该帧必须紧随同一撤单准备帧，并匹配订单身份、
    撤单别名、原工作状态和累计成交。收到该帧的 ACK 才清除待确认撤单，保留原订单及在途资源。重开日志后可发起新撤单。写入阶段及之后的错误、进程中断或该帧未获确认，
    均沿用只读恢复流程。
  - **主进程撤单请求**：`PrivateStreamPipeline::hot_tick()` 在排空订单事件后检查 `Triggered` 或 `Latched`，每次最多暂存一个请求。候选须为日志已确认的实单，
    处于 `Accepted` 或 `PartialFill`，且具备一致的数字订单号。原撤单尚待确认的订单、模拟订单和身份冲突订单不参与选择。
    `take_automatic_cancel()` 领取前复查在途代次、熔断修订号和预验授权。授权须匹配环境、账户、存储身份、运行身份和品种，且交易所时间上界在有效期内。
    同一个在途代次最多领取一次。调用发生在主线程，网络发送由撤单执行器负责。
  - **Owner 撤单授权**：`OwnerCancelAuthority` 使用预置的环境专用 P-256 公钥验证二进制撤单授权。签名绑定账户、日志身份、进程启动标识、标的、序号与到期时间。
    安装须使用新鲜的交易所时钟。新授权须使用更高序号，撤销的序号在本次启动期间不可重装。持久执行器重新核对熔断状态与版本、日志身份、交易所账户和已恢复工作单。
    撤单准备帧获得写盘确认后才可发送。TLS 握手完成后、HTTP 写入前再次检查熔断状态和当前授权。此时失去授权按 `OrderCancelNotSent` 处理。
  - **撤单日志交接**：主循环领取撤单请求后，停止私有数据流、等待生产者退出并排空剩余事件。随后销毁流水线，将日志对象移交执行器。
    执行器在原有独占锁内重扫日志并核对最新流水序号。重启时，已有准备帧且结果未知的订单由恢复循环按数字订单号查询，仍在工作的响应保留待确认状态。
    本地公钥登记绑定已经核验的环境、账户和日志身份，登记文件只可新建。运行时从该文件加载验签公钥。
  - **`UserDataDurablePublisher`**（`binance_user_data_event.hpp`）+ `drain_user_data_events(..., durable)`：一份报告被解析、与本次排空里同一订单的其他报告合并
    （最新的胜出：较新的替换、较旧的丢弃、互相矛盾的拒绝后者；一串成交只落一帧）、按影子规划、写入、ACK 之后才 `consume_delta()`/`apply_fill()` 并写环记录
    （持久模式下环里的记录就是落盘的帧，带**累计**成交量；旧的内存优先路径仍写增量记录）。队头阻塞与对账发布者一致：有观察未持久时排空**什么也不弹**（环满、
    会话计丢弃、屏障拦截新单）。**拒绝**（无法映射的状态、读不出的成交量、在途但不在上下文表里的订单、与提交时记录的方向不符、与日志或与自己矛盾）：计数、在环里留
    一条无成交的痕迹、调用 `ReconnectBarrier::on_event_refused()`——丢失事件的同一个软屏障，所以由一次 REST 清扫去读真相，而不是本进程去猜。控制事件
    （`serverShutdown` 等）与迟到成交告警在两种模式下一样工作。
  - **对账发布者以影子为准**（`ReconcileDurablePublisher::next_acked(..., shadows)`，`drain_reconcile_events()` 传入已有的 `fill_context`）：用户数据发布者成为
    同一批订单帧的第二个写者之后，对账线程的 `prior_state` 不再等于日志的状态——一个迟到的旧 REST 答案（`PartialFill`）落在 WS 已推到 `Filled` 的日志后面，
    就是整本日志 `Corrupt`。有影子的订单按影子规划：Write 写规划指定的帧；Stale 不写帧但事件照常应用（终态仍释放槽位）；Unreachable 不写、计数（`refused()`），
    事件照常应用（日志保持可回放，交易所仍是真相，槽位不泄漏）。影子精确为 `Ambiguous` 时不再补多余的 `OrderAmbiguous`（单写者时代的行为多写一帧）；不在表里的
    订单仍走 `prior_state` 路径。
  - **编排器**：`OrchestratorContext` 的 `user_data_durable` 字段（`UserDataDurablePublisher*`）原样传给排空；**未接发布者时排空仍是旧的内存优先行为**（只允许没有持久
    sink 的场景），不像对账环那样失败关闭——现有 7 个以上测试靠它测屏障联动，生产里没有任何地方构造带 WS 环的上下文（M5 接线）。`test_submit_readiness_guard.cpp`
    把每个生产 `drain_user_data_events()` 的第 9 个参数钉住（编排器必须传 `ctx.user_data_durable`；原来 6 个参数的 listenKey 线束已随 M5b-2 删除），
    `test_order_durable_path_guard.cpp` 钉住“凡是给上下文接了 `user_data_events` 的生产文件也必须接 `user_data_durable`”（今天空转，M5 接线时生效）。
  - **证据**：`test_order_durable_path.cpp`（规划器的逐格表、对恢复扫描规则的性质测试与“拒绝无遗漏”的暴力路由搜索、对真实 `DurableAuditSink` 的差分——每个 Write 计划都
    能重启回放、每个拒绝要么被扫描判 `Corrupt` 要么是成交量自相矛盾——以及多订单随机游走：重开后的日志与每个未完结订单的影子逐一相等；两个写者共享影子的游走）、
    `test_user_data_durable.cpp`（34 例：次序、合并、失败与重试、`Ambiguous` 前缀、每一种拒绝与它通知屏障）、`test_live_submit_orchestrator.cpp` 里的 LiveSubmitShadowTest
    （每个 ACK 点之后的影子，失败时不动；经 `orchestrate_submit()` 的持久 WS 路径；该路径零分配）、`test_startup_recovery.cpp`（播种）。
- 账户刷新（私网流迁移 M5a-1，`PRIVATE_STREAM_MIGRATION_DESIGN.md` §5.2 / §5.3；Owner 2026-11-03 “开始 M5a”；Tier B；PR #228，合并提交 `2777c27`）— 屏障的 Reconciled 条件里有 “账户快照被这次清扫刷新过”，而
  `GET /api/v3/account` 是阻塞调用，只能在对账线程上做。**唯一新增的跨线程东西是一条 SPSC 环** `AccountUpdateRing`（沿用 `SpscRing<AccountUpdate, 4>`，没有新原子量、没有新负控）：
  `AccountRefresher`（对账线程）周期性地取账户（更新带纪元 0，只服务交易），并经 `SweepJob` 的 “推标记前” 钩子（`SweepAccountStep`）在**每个清扫纪元**取一次（更新带该纪元）；
  `AccountHolder`（热线程）弹出环，保留按取数开始时刻最新的一份，并回答三个问题：`refreshed_by(epoch)`（给 `SweepAccountProbe`）、`fresh(now, limits)`（给 `RecoveryObservation::account_fresh`）、`view()`（给 `OrchestratorContext::account`）。
  - **“被这次清扫刷新过” 是纪元标签，不是时钟读数。** 步骤在 `poll_once()` 里、**所有订单都已得到回答之后、`SweepDone` 标记之前**运行（同一线程的程序次序），所以它取到的账户一定比清扫找到的一切更新；
    它发布的更新带着纪元，热线程只凭标签回答。第一版曾按时钟比较（“取数开始于请求之后？”），**那不够**：周期刷新可能恰好落在请求发出之后、清扫最后一个订单被回答之前，
    其间发生的成交就在清扫里、不在那份账户里；毫秒级时钟下同一毫秒的两件事也无法区分。所以周期更新（纪元 0）永远不算数，早纪元的更新也不回答晚纪元（晚纪元的更新回答早纪元：它的步骤也在早纪元的回答之后）。
    `SweepAccountProbe` 因此由 `fresh_since(时刻)` 改为 `refreshed_by(纪元)`（M3b 的签名变更；三个旧测试夹具随之改成按纪元回答，`SweepPump` 只多问一句 `done.epoch`）。
    这也推翻了 Owner 此前 “按推荐” 的 “戳 = 取数开始时刻、必须晚于清扫请求” 的判据——那个判据对**交易用**的新鲜度仍然成立（见下），对**清扫**不够。
  - **次序**：更新先推账户环、标记后推事件环；热线程弹出标记（acquire）之后才问，`refreshed_by()` 先排空账户环（acquire）——对账线程在推标记之前做的一切（账户更新在内）此时可见。
    步骤没有交付（限流拒绝、传输失败、环满）不拖住标记：热线程找不到该纪元的更新，屏障保持 `Sweeping`，换新纪元再问。
  - **戳 = 取数开始的稳态毫秒**（只管交易用的新鲜度，与清扫无关）：更新带取数开始前读的时钟，所以只会让快照看起来比实际旧；全进程一个稳态时钟（`ctx.now_ms`、屏障观察、清扫请求、账户戳），持有者用它重新盖章
    （`AccountSnapshotBuilder`）。`fresh()` 用的就是 `validate_pre_trade()` 的谓词（`check_freshness()`，同一份 `ExposureLimits`），只有一个 “账户新鲜” 的定义。
  - **`unconfirmed` 的热线程版**（`tally_recovered_orders_by_shadow()`）：原来的 `tally_recovered_orders()` 同时读在途注册表（热线程独占的普通内存，没有原子量）和跟踪器（对账线程的），两线程进程里没有一个线程能安全地调它。
    新版只读热线程拥有的东西——注册表和 M4 的持久影子（每个订单帧的写者都在持久 ACK 之后移动它）——所以没有任何值跨线程，也没有新原子量。**这偏离了 Owner 此前 “按推荐” 的 “对账线程每 tick 发布一个原子计数” 的方案**，理由即此。
    分类：不在途 ⇒ 已结；在途但影子是交易所终态 ⇒ 已结；影子 `Accepted` / `PartialFill` ⇒ 已知存活；其余（没有上下文条目、`Ambiguous`、`EscalatedToOperator`、`CancelRequested`）⇒ 未确认。
    与跟踪器版唯一的差别：恢复为 `Accepted` 的订单从一开始就算已知存活（跟踪器版要等对账线程接手之后）——这不会让订单提前出去，因为屏障的清扫会问每个被跟踪的订单，`Reconciled` 又是发单的独立条件。
  - **守卫**（`test_barrier_sweep_guard.cpp` 新增 5 个测试）：`poll_once()` 里 `before_marker(` 恰好一次且先于标记的制造与推送；账户环只有一个生产者（`AccountRefresher`）和一个消费者（`AccountHolder`），`SweepAccountProbe{` / `SweepAccountStep{` 各只有一个制造点；
    `refreshed_by()` 先 `poll()` 后比较、且函数体里不出现 `fetch_started_ms`（清扫问题永远不凭时钟回答）；`account_refresh.hpp` 之外只有私网流流水线（M5a-2b，见下面 “私网流流水线”）命名 `AccountRefresher` / `AccountHolder` / `sweep_step(` / `sweep_probe(`，
    并按逐字钉住的方式连接；影子计数的签名不含 `OrderTracker`、函数体不出现 `tracker` / `for_each_active` / `atomic`，生产调用方只有流水线一处。
  - **接线的状态（M5a-2 起）**：只有私网流流水线创建刷新器、持有者与带步骤的 `SweepJob`（守卫钉住），而没有任何进程创建流水线——屏障在进程里因此仍然不会完成，M5b 的线束迁移才会接上。
    真实的取账户端口与带 uid 的重载是 M5a-2a 的 `RestAccountFetcher` 与 `fetch_account(out, uid)`（见下面 “真实取账户端口与账户 uid”）。
  - **证据**：`test_account_refresh.cpp`（40 例：刷新器——首次立即取、周期与重试间隔及其下限、环满丢弃、非正时钟不取、越界结果算失败、清扫步骤总是取并带纪元；持有者——按取数开始时刻保留最新、重新盖章、`refreshed_by()` 只凭标签回答并自己先排空环、`fresh()` 与 `validate_pre_trade()` 同谓词；`poll_once()` 钩子——每个纪元一次、在所有回答之后与标记之前、环满重试的是标记不是步骤、结束的清扫不跑步骤；端到端——屏障只在清扫自己取的账户上完成，周期更新无论早于或晚于请求都不行，步骤失败则保持 `Sweeping` 而下一次清扫恢复）、`test_account_refresh_concurrency.cpp`（2 例，两个真实线程：Reconciled 时持有的账户必须取在该纪元最后一次查询之后；环不满则从无 `reports_account_stale`）、`test_startup_recovery.cpp`（影子计数 +6）、`test_barrier_sweep_guard.cpp`（+5）。MSVC（`/W4 /WX`，Release）全量构建零警告零错误，全量 ctest 3485 个用例：3482 通过、2 个按设计禁用（微基准）、1 个既有的跳过、0 失败；WSL2 GCC-14：`none` 23 个受影响目标 781 例、`address`（ASan+UBSan）19 个目标 580 例全绿，官方 `thread` 层 214/214（跑在补三条单线程测试之前；它们不在 concurrency 清单里），三个负控照常报数据竞争。变异检查 56 个变异体（账户刷新 35、清扫钩子与探针 11、影子计数 7、`poll_once()` 3）：54 个被杀死，2 个等价——AR06（`>` 与 `>=`，观测不可区分）、AR13（`fresh()` 的 `held_` 与默认快照时间戳 0 被 `check_freshness()` 判 `NeverFetched` 重叠）；第一轮存活的 AR25（重试间隔的下限）、AR38（越界结果）、BS07（已结束的清扫不跑步骤）补了测试后杀死，另有 5 个变异体因 `/WX` 编译不过、改写后也被杀死；三个金丝雀先于其余运行，都由语义测试杀死。
- 真实取账户端口与账户 uid（私网流迁移 M5a-2a，`PRIVATE_STREAM_MIGRATION_DESIGN.md` §5.2 / §5.5；Owner 2026-11-03 “开始 M5a” 覆盖；Tier B；PR #229，合并提交 bdbd96b）— 上一条的刷新器通过 `AccountFetchPort`
  取账户，这一片给出生产一侧：`rest_account_fetcher.hpp` 的 `RestAccountFetcher`（`BinancePrivateRestClient::fetch_account()` 的适配器），以及存储绑定需要的账户 uid。
  - **uid 是交易所报告的，不是配置的。** `parse_account_response()` 多一个返回 `uid` 的重载：`uid` 字段必需、必须是正整数（0 是 “没有账户”，负数、小数、字符串、超出 `uint64` 的都拒绝），
    快照与 uid **都**只在整份应答被接受时才赋值（任何失败路径上两个输出都不动）；不要 uid 的旧重载不看这个字段。`BinancePrivateRestClient::fetch_account(out, uid[, cfg])` 与旧重载共用一个实现体
    （同一个请求、同一道入口守卫、同一份预算），只在是否要求 uid 上不同。`store_binding_writer.hpp` 的头注释早就要求 “接线时传交易所对交易密钥报告的 UID”；这是那个值的来源。
  - **`account_fetch_outcome_of()`：每个 `PrivateRestError` 一个回答。** “请求没有离开进程”的（`InvalidConfig`、`ClockNotFresh`、`SigningFailed`、`ClockSkewTooLarge`、`RateLimitExhausted`、`RateLimitFrozen`）⇒ `NotSent`；
    “试过网络或应答不可用”的（解析、连接、TLS、写读、HTTP 状态、JSON、格式、容量）⇒ `Failed`；`None` ⇒ `Fetched`；没人定义的值 ⇒ `Failed`，永远不是成功。逐枚举写全（`-Wswitch`
    让新枚举不会悄悄落进 `Failed`）。适配器只在整体成功时才给调用方的快照赋值（不管客户端对自己拿到的缓冲区做了什么），异常不出这个 `noexcept` 端口（算 `Failed`，单独计数），
    计数器与 `last_error` 说明发生了什么。刷新器对 `NotSent` 与 `Failed` 一视同仁（按重试间隔再试），区别只在计数器里。
  - **线程约束（本片发现）。** `fetch_account()` 要签名，`BoundHmacCredentials` 只在绑定它的线程上应答（F11），客户端的限流追踪器也属于同一个线程（`spot_rate_limit_budget.hpp`：一个文档化的契约，不是强制的）。
    所以这个适配器只能在拥有凭据的线程上调用。今天的真实线束是**一个循环线程**，热半部与对账半部在同一处 tick（`live_submit_preflight_harness.cpp`）；一个真正独立的对账线程需要在它自己身上绑定的凭据，
    和两个线程都够得着的限流源——那是一个本片不取的设计分叉（蓝图：待定）。在错误的线程上用，适配器不会做出怪事：签名被拒 ⇒ `SigningFailed` ⇒ `NotSent` ⇒ 屏障停在 `Sweeping`
    （失败关闭，计数器可见）；有测试（凭据在另一个线程绑定）。
  - **启动读取 `fetch_exchange_account_uid()`**：启动时调一次，给 `ensure_store_binding()`；与端口分开是有意的——绑定只做一次，周期与清扫的取数用不着 uid。只在应答良好时才给 `uid_out` 赋值，不抛异常（异常算 `Read`）。
  - **未接线**：没有生产代码创建 `RestAccountFetcher` 或调用启动读取（M5a-2b 的流水线与 M5b 的线束才会）。
  - **证据**：test_binance_private_rest.cpp（+10：ParseAccountResponseUid 6 例——uid 随快照返回、19 位与 uint64 最大值不丢失、字段在余额之后也读得到、缺失或不可用的 uid（0、负数、小数、字符串、null、布尔、超出 uint64、数组）一概拒绝且两个输出都不动、好 uid 救不了坏应答、旧重载不看这个字段；FetchAccount 三例走真实客户端对回环 TLS——返回交易所的 uid、没有 uid 的应答被拒且不动任何输出、没有时钟同步时失败关闭；入口守卫一例——空凭据）、test_rest_account_fetcher.cpp（15 例：映射表逐枚举与越界值、适配器只在整体成功时赋值（含恶意写缓冲区的客户端）、异常不出端口、刷新器视角下 NotSent 与 Failed 都按重试间隔再试、启动读取只在好应答时给 uid 且不抛、真实客户端对回环 TLS 的好应答 / HTTP 401 / 无时钟 / 无凭据 / 凭据绑在另一个线程均不发出请求）。MSVC（/W4 /WX）三个 REST 目标（157 + 15 + 32 例）全绿。变异检查 33 个变异体（解析与客户端 13、适配器 20）：32 个被杀死，1 个等价（RU03：uid 为 0 的拒绝已经覆盖 “字段不是 uint64” 的情形，两种写法观测不可区分）；canary 先于其余运行，都由语义测试杀死（适配器的第一个 canary 被 static_assert 在编译期杀死，换成了运行期 canary）；因 /WX 编译不过的变异体改写后也被杀死。
- 私网流流水线（私网流迁移 M5a-2b，`PRIVATE_STREAM_MIGRATION_DESIGN.md` §5.6；Owner 2026-11-03 “开始 M5a” 覆盖；Tier B；PR #229，合并提交 bdbd96b）— `private_stream_pipeline.hpp` 的 `PrivateStreamPipeline<Session>`：
  把 M2–M5a-1 的部件接成一个组合根。**它不新增任何状态机、规则或跨线程原语**——只回答 “谁把什么交给谁、按什么次序跑、哪个线程拥有什么、StartupRecovery 等的那些事实从哪里读”。
  - **两个节拍。** `hot_tick(now)`：监督器 `poll` → 持有者 `poll` → 恢复状态机 `update`（到期时应用一次恢复）→ `drain_hot_inputs()`。`reconcile_tick(now)`：刷新器的周期取数 → 带清扫作业的 `poll_once()`
    （作业的账户步骤在最后一个回答之后、标记之前运行，见上一条 “账户刷新”）。`drain_hot_inputs()` 是从 `orchestrate_submit()` 顶部**原样**抽出来的三段排空（清扫泵 `service()`、对账排空、用户数据排空），
    `orchestrate_submit()` 与热节拍共用这一个定义，所以 “下单的周期” 与 “不下单的周期” 的排空次序不会分叉（`orchestrate_submit` 的既有测试原样通过；既有守卫按调用点计数，调用点个数不变）。
  - **谁拥有什么。** 流水线拥有环（to-reconcile、对账事件、清扫请求、账户更新）、订单跟踪器、清扫作业、刷新器、持有者、监督器、恢复状态机、就绪判定（含屏障）、清扫泵、迟到成交告警与两个持久发布者；
    进程的持久存储、内存审计环、**唯一的** `KillSwitch`、`PositionTruth`、在途注册表、成交上下文、用户数据事件环（会话工厂的 `Deps::ring` 指向它，所以它先于流水线存在）、时钟发布者、限流追踪器，
    以及所有碰网络的函数指针（查询端口、取账户端口、符号规则）按引用或按值传入（`PipelineParts`）。热半部与对账半部是两个按缓存行对齐的成员组；两半之间唯一共享的是环。流水线不创建线程、不自己连任何东西
    （监督器在热线程的 `poll()` 里通过工厂连）。
  - **`observe_recovery()`：StartupRecovery 等待的事实只在一个函数里读，节拍与就绪探针共用**，“就绪” 因此不论在哪里被问都按同样的事实判断：时钟发布者新鲜、exchangeInfo 已载入（进程设置）、存储打开且未栅栏且扫描干净、
    恢复已应用（只一次，由存储的检查点和进程的规则查询；规则查询没接则按 “未知符号” 失败关闭 ⇒ RepopulateIncomplete）、仍未确认的恢复订单（热线程用注册表加持久影子数，`tally_recovered_orders_by_shadow()`）、
    账户新鲜**且存储已绑定**、用户数据流已连接并验证。
  - **存储绑定是一道门。** `bind_store(环境, 交易所报告的 uid, 时刻)` 是 `ensure_store_binding()` 的**第一个生产调用方**（守卫钉住：树里只有这一个生产源包含写侧头文件，它的唯一一次调用的第五个实参就是 `exchange_uid`，
    不是任何配置字段；uid 来自 `rest_account_fetcher.hpp` 的启动读取）。在得到 “可以使用该存储” 的裁决之前，账户不算新鲜，进程不能就绪。被拒绝的绑定（别的环境或账户、读不了的绑定、有历史的未绑定 Production 存储、
    已栅栏的存储）让进程一直不就绪，原因在 `binding_status()` 里，由调用方停进程。每次调用都重新对照存储判定（被拒绝不是被记住的状态）。**有意的取舍**：被拒绝的绑定不去拨 `KillSwitch`，也不新增 DegradedReason——
    绑定是启动前提，不是运行中的事件；门是 `account_fresh`，StartupRecovery 的枚举与状态机因此不变。
  - **线程。** 今天的真实线束是一个循环线程，它按两个节拍各调一次；这也是真实 REST 适配器唯一允许的排布（凭据与限流追踪器都属于一个线程，见上一条）。两个线程各跑一半也是支持的（两半之间只有环），
    但真实的取数端口要等 “那条线程上自己的凭据 + 两线程共享的限流源” 的设计之后才能放到对账线程上。
  - **守卫（七处 “尚无生产接线” 的钉子随之改成 “只有流水线”，每处带理由）**：`poll_once()` 只有流水线传清扫作业（实参 `&reconcile_.job`）；账户更新环由流水线拥有但只有头文件里的刷新器推、持有者弹；
    刷新器 / 持有者 / `sweep_step(` / `sweep_probe(` 只出现在 `account_refresh.hpp` 和流水线里，且流水线的接法逐字钉住（作业拿刷新器的步骤、泵拿持有者的探针、两者共用一个环）；影子计数的生产调用方只有流水线一处；
    `OrchestratorContext` 的生产构造点多一处（流水线，`readiness` 取它自己拥有的那个）；迟到成交告警只有流水线造一个，从存储的 `recovered_operator_resolved()` 列表与总数和进程唯一的 `KillSwitch` 造出，上下文的 `kill_switch` 是同一个；
    存储绑定的写侧只有流水线包含。
  - **接线的状态**：M5a-2b 时没有任何进程创建流水线；M5b-1 起预检线束创建它（见下一条）。真实 WS 会话在回环服务端上被证明过，对真实交易所没有证明过——那是 Owner 的 Testnet 联调。
  - **证据**：test_private_stream_pipeline.cpp（18 例，脚本化的会话 + 真实持久存储 + 真实屏障 / 恢复 / 清扫 / 发布者：从无到令牌逐步断言；业务上下文通过就绪门；没有存储绑定、没有 exchangeInfo、没有流、没有新鲜时钟、存储未打开、存储已栅栏、清扫的账户被拒、账户过期各自都让进程不就绪或降级；绑定每次重新判定且记录时刻，被拒的绑定让一个完美的进程出局；未完成的订单被恢复、排队、被询问，直到交易所回答才就绪（成交进 PositionTruth、槽位释放、审计记录用 tick 的时钟）；规则查询没接则失败关闭；上下文带着配置的限额承载整套接线；两半互相独立）、test_private_stream_pipeline_loopback.cpp（3 例，真实 WS API 会话 + 真实工厂 + 真实监督器对本地 TLS WebSocket 服务端：签了名的订阅经 TLS 走到令牌；连接被掐断后出局，重新签名、重新清扫的下一代把它带回；线上来的执行报告被流水线的排空取走）、test_private_stream_pipeline_concurrency.cpp（2 例，两个真实线程各跑一半，在 TSan 与 ARM64 清单里，第二例让对账线程问交易所、热线程把回答写成持久帧，重启后日志里没有未完成订单）、三个守卫文件里更新的钉子。MSVC（/W4 /WX）全量构建零警告零错误，全量 ctest 3525 个用例：3522 通过、2 个按设计禁用、1 个既有的跳过、0 失败；WSL2 GCC-14：none 20 个受影响目标 758 例、address（ASan+UBSan）17 个目标 592 例全绿，官方 thread 层 216/216（含新的两线程流水线测试），三个负控照常报数据竞争；变异检查 40 个变异体（流水线 38、抽出的排空 2）：37 个被杀死，3 个等价或不可触发——PL13、PL14（多算或早算一次影子计数：恢复前后、就绪后都数不出任何东西）、PL08（扫描状态恒为干净：扫描失败的存储同时被栅栏，流水线另外读栅栏）；两个 canary 先于其余运行，都由语义测试杀死；变异设计催生了两条测试（时钟从未发布、存储未打开）和三处断言（绑定记录的时刻、排空用的 tick 时钟、上下文带着配置的限额）；gtest 发现步骤的偶发超时（构建环境的已知抖动）重跑后判定。

- 预检线束迁到私网流流水线（私网流迁移 M5b-1，`PRIVATE_STREAM_MIGRATION_DESIGN.md` §5.7；Owner 2026-11-05 “开始 M5b，按推荐” 覆盖；Tier B；PR #231，合并提交 dd333c3）— `live_submit_preflight_harness.cpp`
  由 listenKey 加合成就绪迁到 `PrivateStreamPipeline<BinanceWsApiUserDataSession>`：它是流水线的**第一个生产创建方**，Gate 2b 第一次问到真实的就绪（真实的屏障、恢复、账户与存储绑定）。
  - **启动次序**：时钟同步 → exchangeInfo → 注册表刷新 → `fetch_exchange_account_uid()` → 会话工厂与流水线 → `bind_store(Testnet, uid, 墙钟)`，被拒绝则进程不启动（此时没有任何东西需要撤销）→ `set_exchange_info_loaded(true)`
    → 公共行情流水线与 io 线程 → 循环。线束里的 ScratchStoreCleanup（一个小 RAII 类）让任何一条退出路径都删掉临时存储（含 `.binding*` 四个文件）。账户 uid 只打印位数。
  - **一个循环线程**：每圈先 `hot_tick(steady)`、再 `reconcile_tick(steady)`，时钟是会话的稳定时钟（账户盖章也用它，`ctx.now_ms` 同一个）；60 秒一次的 `sync_clock()` 仍在这个线程上。REST 客户端、会话工厂和下单路径共用这个线程和**一个**限流追踪器。
    工厂要自己的 `BoundHmacCredentials`（客户端拥有第一份），所以从同一个仍受保护的加载器在同一线程上再绑一次。监督策略与公共行情相同（`make_public_feed_policy()`：23 小时计划轮换，连续失败十次则终止、线束以退出码 2 结束）。
  - **安全性质不变，且第一次可测**：`ctx.submit_port` 始终是 mock，`ctx.confirmation` 永不绑定。订单只经 `preflight_probe.hpp` 进入上下文——`plan_preflight_probe()`（开仓 = 以卖一价买，平仓 = 以买一价卖；价格非正、动作不是开平仓、
    规则给不出数量则不探）、`preflight_quantity_ticks()`（`min_qty_ticks` 向上取整到步长，**带溢出检查**；原来的内联写法没有）、`fill_preflight_order()`（把确认重置为默认、安装给定的 mock 端口，不碰流水线接好的线）。
    新守卫（`test_submit_readiness_guard.cpp` +2）：哪些生产文件可以提到 `ctx.confirmation` / `ctx.submit_port` 是一张带计数的短名单，线束不在其中；线束里唯一的 `.submit_port` 赋值是 mock，`fill_preflight_order(` 与
    `orchestrate_submit(` 各一处，真实端口只用于诊断打印。线束从守卫的上下文表（kContexts）、合成就绪使用者名单（kSyntheticUsers）、用户数据排空表（kUserDataDrains）与 `test_reconcile_durable_guard.cpp` 的排空钉子里撤出（它不再按类型名构造上下文，也不再自己排空）。
  - **启动探针**：1h 的策略很少翻转，一次不探的运行什么也证明不了；屏障 Reconciled、恢复 Ready、深度在跟踪、公共行情有效的第一刻，线束自己问一次链（开仓形，最多三次、间隔五秒，直到停在 `OperatorNotConfirmed`）。
    每个探针（无论来源）在确认门之前都会往临时存储写一帧 Intent（Gate 10b，真实的持久路径），存储退出时删除。
  - **联调报告**：运行中，监督器状态、代次、是否已验证、屏障或恢复状态每变一次打一行；一代结束时打一行它的结束原因、失败阶段、订阅应答与 `session.subscriptions` 的状态和错误码、retryAfter、事件与错误计数；
    退出时打印 `=== Private stream joint-run report ===`（存储绑定、恢复、屏障计数、清扫的作业与泵、账户的持有者 / 刷新器 / REST、监督器、工厂、最后一代会话、就绪拒绝按原因分列、持久发布者、迟到成交告警与熔断、探针结果），
    最后一行 `joint-run criteria: reconciled_once / account_refreshed_by_sweep / recovery_ready / probe_reached_OperatorNotConfirmed / all_met`。
  - **未做 / 留给后面**：Owner 的 Testnet 联调本身（AI 会话不运行它；2026-11-07 已通过，见 “预检探针按交易所的最小名义金额定量” 条目的联调结果）；L-39（从未登录的连接上的 `session.subscriptions`）与签名订阅所需的权限当时是未验证项，联调回答了它们；独立的对账线程（L-53）；listenKey 整套的退役（M5b-2，已于 PR #236 完成，见 “listenKey 整套的退役” 条目）。
  - **证据**：test_preflight_probe.cpp（16 例：数量取整——恰在步长网格上、向上取整、无步长、坏规则无量、溢出无量与恰好落在最后一个能表示的网格点；计划——开仓以卖一买、平仓以买一卖、无动作与枚举外的值、价格非正、各动作只看自己那一侧、没有数量的品种；填充——订单与环境进入上下文、环境的两个标志就是上下文的标志、流水线接好的线不动、被绑定的确认被整个重置、另一个提交端口被换成 mock）、test_private_stream_pipeline.cpp（+2 例，并给 “上下文承载限流追踪器” 加了断言：真实就绪之后带订单的上下文停在 EXACTLY OperatorNotConfirmed、令牌的代次是在线的那一代、提交端口从未被调用；流不在线时同一个上下文停在 NotReady）、test_live_submit_preflight_harness.cpp 的夹具改用同样的两个函数（7 例原样通过；顺带修了它的全局陷阱计数器——原来一个走到提交端口的测试会给同一进程里之后跑的每个测试留下 1，--gtest_shuffle / --gtest_repeat 下后者的 “从未被调用” 断言就失败，现在每个夹具重置它，100 次洗牌重复全过）、test_submit_readiness_guard.cpp（+2 例，线束撤出三张表）、test_reconcile_durable_guard.cpp 与 test_operator_resolution_guard.cpp 的钉子随之更新。MSVC（/W4 /WX，Release）全量构建零警告零错误，全量 ctest 3554 个登记用例：3551 通过、2 个按设计禁用、1 个既有的跳过、0 失败（第一次跑只登记了 3438 个：gtest 的“发现”步骤在 ALL_BUILD 与 WSL 构建并行的负载下静默地只登记了 5 个目标的一部分测试，逐目标核对 `--gtest_list_tests` 并重新发现后重跑）；WSL2 GCC-14（-Wall -Wextra -Wconversion）：none 与 address（ASan+UBSan）各 11 个受影响目标 239 例全绿，线束本身在两层下都编译通过；官方 thread 层没有跑——本片不改任何并发代码。变异检查 52 个变异体（preflight_probe.hpp 38、线束源码 10、流水线上下文接线 4）：全部被杀死、0 个存活；PP26 因 /WX 编译不过（OrderType 只有一个枚举值），改写为 PP26b 后杀死；H10（线束自己 poll_once）第一轮存活，补守卫断言后杀死；E01（上下文丢掉限流追踪器）只有本片的端到端测试能杀死——M5a 的接线测试原先没有钉住的一处。tools/spec_xref_check.py、spec_enum_diff.py、concurrency_targets_check.py 通过；closure_ledger_check.py 原有 13 个发现（线束推翻了十一个条目里 “没有程序运行 StartupRecovery / SweepJob” 的断言），按账本 2026-11-05 M5b-1 备注处理后 0 个发现（状态、结果、门禁结论不变）。

- 账户快照的资产范围（首次 Testnet 联调的发现，`BINANCE_PRIVATE_REST_L4_SPEC.md` §4.3.1；Owner 2026-11-06 “开始” 覆盖，2026-11-07 “合并 233”；Tier B；PR #233，合并提交 657a072）— `account_truth.hpp`（`AccountAssetScope`、`AccountParseReport`）、
  `binance_private_rest.hpp`（`parse_account_response_impl()` 的范围参数、`BinancePrivateRestClient::set_account_scope()` 与 `last_account_report()`）、`live_submit_preflight_harness.cpp`：
  - **发现**：Owner 的第一次 Testnet 联调停在启动的 uid 读取（`PrivateRestError=MalformedResponse`）。`GET /api/v3/account` 在 Spot Testnet 上列出 **517 个余额，全部非零**（Testnet 给每个账户发了所有资产），其中有多字节的名字
    （一个 5 个字符共 15 字节，一个 2 个字符共 6 字节）。快照最多 `kMaxAssets`（32）个资产，名字至多 `kAssetNameLen` 减一个可见 ASCII 字节；原合同（§4.3）是 “每个非零资产都必须表示，否则整次读取失败”，
    这样的账户永远读不了。账户刷新（屏障的 Reconciled 条件）读的是同一份答复，所以问题不止启动时读 uid 那一次。tools/r6_account_shape_probe.py（Owner 跑，只打印字段名、类型和计数，不打印密钥、uid 的值与任何金额；
    它按解析器的检查顺序逐项复核同一份答复）把原因定位到第 0 个条目的名字，其次才是容量。
  - **合同**：未声明范围时合同不变（默认仍是全部或失败，容量仍是 `kMaxAssets`）。调用方可以声明自己需要的资产，即它交易的每个品种的基础资产与计价资产：`validate_pre_trade()` 读的恰好就是它们（买查计价资产，卖查基础资产；
    敞口上限来自 `ExposureLimits`，不来自快照）。声明之后：（a）每个 `balances[]` 条目的形状照旧整体判定，条目必须是对象且 `asset`、`free`、`locked` 是字符串（§4.1）；
    （b）名字不在范围内的条目只被计数，不转换、不查名字、不占槽，所以它既不会让读取失败，也不会挤掉声明过的资产；
    （c）范围内的资产照旧逐项严格判定（转换、名字、重名、容量，零余额不占槽，非零必须表示）；范围内但答复里没有的资产就是不存在，下单前的检查因找不到余额而拒绝（失败关闭）；
    （d）是否保留只由完整的名字决定（逐字节、区分大小写），条目的其他性质不会让声明过的资产被跳过。范围是固定容量（16 个名字，不超过快照的槽数）的值类型，名字按值存放、校验与 `AccountSnapshotBuilder::add_asset()` 一致；
    空范围就是 “没有声明”。快照、uid 与报告都只在整体成功时才被赋值（§4.4 不变）。
  - **不静默**：每个被跳过的条目都进报告：条目数 = 已表示 + 零余额 + 范围外（对每一份被接受的答复成立）。线束在启动读完 uid 之后打印一行
    `Exchange account read: entries=… represented=… zero_in_scope=… out_of_scope=…`。
  - **声明的位置**：`set_account_scope()` 在客户端上设置一次，在第一次账户读取（线束的 uid 读取）之前，由拥有客户端的线程调用；空范围被拒绝。今天只有预检线束声明，两个名字就是订单路径用的基础资产与计价资产（线束里的两个常量，同一份）；
    operator 工具读原始答复、从不建快照，不需要也不可以有范围。守卫（`test_operator_resolution_guard.cpp` +1 例）：`set_account_scope` 只出现在定义和线束的那一处调用里，线束的调用在 uid 读取之前，
    两次 `add` 的实参就是那两个常量，operator 工具的文件一个都不提这几个名字。
  - **未做 / 留给后面**：生产组合根（M5 还没接线）要从注册表里的品种派生范围；快照的容量不变（517 个资产会破坏审计定下的快照体积预算、每次账户刷新都要复制、`find()` 变成扫描全部）；不加 `omitZeroBalances`
    （这个账户的 517 个全部非零，没用）；线束里其他从未对真实交易所运行过的路径（签名订阅的权限与 L-39、深度、K 线）当时仍待 Owner 的联调，2026-11-07 的联调回答了它们（见 “预检探针按交易所的最小名义金额定量” 条目的联调结果）。
  - **证据**：test_account_snapshot_boundary.cpp（+7 例：范围类型——默认为空、什么也不声明；名字按值存放、按完整名字查找；十一个字符可以、十二个被拒绝而不截断；空 / 不可见 / 重复的名字被拒绝且什么也不改；
    十六个名字可以、第十七个被拒绝而不扰动其余；平凡可复制的小值类型且拷贝互相独立；外加一个固定种子、与朴素参考模型比对的模糊测试）、test_binance_private_rest.cpp（+13 例：ParseAccountResponseScope 10 例——首次联调形状的答复
    （517 个条目、多字节名字、uid 在最后）在没有范围时整份被拒绝（先是名字，全 ASCII 时是容量），声明 BTC 与 USDT 后读通并报告 517 / 2 / 0 / 515；范围外条目从不转换也不查名字；每个条目的形状在范围内外都照旧整体判定；
    范围内的资产照旧逐项严格（负数、小数过多、指数、溢出、重名、零余额、不在答复里）；只由完整的名字决定；uid 仍然必需、失败时什么都不动；报告相加且说明有没有声明范围；六百个条目里十六个声明的资产全部保留；
    外加一个固定种子的差分模糊测试——范围只会去掉失败、从不改变它保留的东西；BoundCredentialsFixture 3 例——空范围被拒绝、TLS 回环上同一份答复在没有范围时被拒绝而声明后读通且 uid 返回、失败的读取不动报告）、
    test_operator_resolution_guard.cpp（+1 例）。MSVC（/W4 /WX，Release）全量构建零警告零错误，全量 ctest 3574 个登记用例（我新增的 21 个都在）、0 失败，2 个按设计禁用、1 个既有的跳过；这一次 CMake 4.4 的 gtest “发现” 步骤的竞争
    让 ALL_BUILD 连死两次，改成 PRE_TEST 发现（ctest 时才发现，不再有构建时步骤）后一次通过，登记数与各可执行文件自报的 3573 个加 1 个自定义用例一致。WSL2 GCC-14（-Wall -Wextra -Wconversion -Werror）：none 与 address（ASan+UBSan）
    各 10 个受影响目标全绿；GCC 抓出我新测试里 5 处 MSVC 看不到的告警（三个 range-for 复制、两个 dangling else），已修。线束在 none 层编译通过；address 层没有编译它（ASan 下它的编译峰值超过 5 GB，把 7.6 GB 的虚拟机拖住 40 多分钟，
    CI 的 sanitizer 作业会在最终头上编译它）。变异检查 43 个变异体（AccountAssetScope 13、范围解析 16、客户端 6、线束源码 8）：40 个被杀死、3 个存活——AS11 与 AS12 是两处防御性夹紧（`size()` 与 `name_at()` 的长度夹紧：`add()` 保证
    它们永远不会越界，经公开接口不可观察，与快照里同形的夹紧一样，只是这里没有破坏用的测试钩子）、H08 是线束里一行日志（`main()` 没有测试）。5 个变异体第一轮因 /WX 的 “未引用的形参” 编译不过（不算检出），加 `(void)x;` 改写后全部杀死；
    三个 canary 先于其余运行，都由语义测试杀死，AS05、AS08、AS09 由测试里的编译期断言杀死。tools/spec_xref_check.py、spec_enum_diff.py、concurrency_targets_check.py、closure_ledger_check.py 通过。
- 预检探针按交易所的最小名义金额定量（首次 Testnet 联调的第二个发现，`PRIVATE_STREAM_JOINT_RUN.md`；Owner 2026-11-07 “合并 233，重新跑了你看看” 之后的修复，同日 “合并 234”；Tier A；PR #234，合并提交 7b221ca）— `preflight_probe.hpp`（`preflight_quantity_ticks(rules, price_ticks)`、`pre_trade_check_name()`）、`live_submit_preflight_harness.cpp`：
  - **发现**：#233 合入后 Owner 第一次对 Testnet 完整跑通（`joint_run.log`；设定 240 秒，3094 圈 × 50 毫秒约 155 秒时提前结束）：公共行情（深度 1 次快照、K 线回填 52 根）、签名订阅（`subscribe_status=200`，`verify_status=200`，`subscriptions_listed=1`）、清扫（1 次开始 1 次完成、0 个超时）、账户刷新（25 次送达）、
    启动恢复（`Ready`）、令牌（`readiness: authorized=3`）全部在线，四个判据里三个满足；唯独三次启动探针都停在 `gate=PreTradeFailed`，不是预期的 `OperatorNotConfirmed`（`probe_reached_OperatorNotConfirmed=no`）。
  - **原因**：探针的数量是 LOT_SIZE 的最小单位（`qty=1`，0.00001 BTC）。价格 75 920.32 上这是 0.7592 USDT，而 Testnet 的 BTCUSDT `NOTIONAL.minNotional` 是 5.0 USDT（公开的 `exchangeInfo`，2026-11-07 读取：tick 0.01、step 与 minQty 0.00001、maxQty 9000），
    预交易检查的 `BelowMinNotional` 必然拒绝这个订单。所有的测试夹具都躲过了它：夹具的规则带着 `min_notional_ticks = 1000`（0.00001 USDT），与任何真实品种的最小名义金额毫无关系。
    **日志本身没有写出是哪个检查**：线束只打印门的名字，没有打印结果里的 `pre_trade_detail`；审计环在内存里，随进程消失。所以这次运行只能证明 “探针过不了 `BelowMinNotional`”（算术；`Audit records written: 3` 与每次探针恰写一条拒绝记录相符，
    也就是链是在检查里被拒、不是在 “没接规则或账户” 的早退里，但这个计数不是证明），不能排除排在它前面的检查（`AccountCannotTrade`、账户时间戳新鲜度）也同时拒绝；下一次联调会直接打印出来。
  - **修复**：`preflight_quantity_ticks(rules, price_ticks)`（新重载）：LOT_SIZE 的网格（`min_qty_ticks` 向上取整到步长）上，第一个名义金额也够 `min_notional_ticks` 的点。名义金额与 `validate_pre_trade()` 用同一套带检查的算术
    （`checked_notional` 的乘积、`rescale_notional_ceil` 向上取整到 `kBalanceScale`），所以两者在边界上不会分歧——名义金额恰好等于最小值就够，少一点就不够。名义金额随数量单调不降，所以先按步数加倍找到上界、再二分：最多约 124 次求值，答案离下界多远都一样。
    没有最小名义金额（`<= 0`）时就是下界本身；没有可表示的数量够得着最小值（乘积或缩放先溢出）、价格非正、下界给不出数量、或答案超过 `max_qty_ticks`（与门一样，只对带步长的规则判）时返回无，从不返回回绕的值。
    `plan_preflight_probe()` 在探针自己的价格上定量（开仓是卖一价，平仓是买一价：同一个最小名义金额，卖在买一价上可能要多一个单位）。首次联调的价格 75 920.32 上是 7 个单位（0.00007 BTC，5.3144 USDT；6 个是 4.5552）。
  - **可诊断**：`pre_trade_check_name()`（17 个裁决各有名字，`switch` 没有 `default`：新增裁决是编译错误）；线束在 `PreTradeFailed` 时把裁决名打进 WARN 行（`... got PreTradeFailed / reason=BelowMinNotional`，与 `NotReady` 的 `reason=` 同形），
    并在启动时打印一行 `Symbol rules (as the exchange reports them): ...`（交易所的过滤器，公开数据）。
  - **联调结果**（Owner 在 #234 合入当天重跑；设定 240 秒，2982 圈 × 50 毫秒，约 150 秒以上时结束；密钥带 USER_DATA 与 USER_STREAM 权限，这是 Owner 的说法）：`joint-run criteria` 四项全 yes（`all_met=yes`）。启动探针第一次就停在 `OperatorNotConfirmed`：
    `OPEN BUY price=7602001 qty=7`（76 020.01，7 个单位 = 0.00007 BTC = 5.3214 USDT；6 个单位是 4.5612）。上一次拒绝同一条链的就是最小名义金额：账户与链都没变，只有数量变了，探针就走到了确认门。`Symbol rules` 一行与公开的 exchangeInfo 逐项一致
    （price_scale=2、qty_scale=5、step=min_qty=1、min_notional=500000000）。账户读取 `entries=517 represented=2 zero_in_scope=0 out_of_scope=515`；签名订阅 `subscribe_status=200`，`verify_status=200`，`subscriptions_listed=1`
    （**L-39 在 Testnet 上的答案：未登录的连接上 `session.subscriptions` 回答，恰好列出那一个订阅，“恰好一个”的严格判定通过，这一步保留**）；清扫 1 次开始 1 次完成，账户 25 次送达，恢复 Ready，令牌签发 1 次，深度 1 次快照、1116 个事件、0 次重同步，K 线回填 52 根。
    **签名订阅需要什么权限**：带 USER_DATA 与 USER_STREAM 的密钥被接受；只有 USER_DATA 的密钥没有试过（官方文档说这个方法需要 USER_STREAM），所以手册写 “USER_DATA + USER_STREAM，不要 TRADE”，不写 “USER_DATA 就够”。
    **噪声（不是缺陷）**：26 次账户 REST 里有 1 次 TLS 握手失败，两次运行都是 1 / 26，被刷新器吸收（stale=0）；一次周期性时钟重同步失败（线束不打印错误名，10 秒后重试）；单线程循环里的 REST 调用是同步的，Owner 的线路上每次约 2 秒，
    状态行里 Connecting 与 verified=yes 同时出现是显示滞后（L-53 的现象）。**没有证明的**：真实订单与成交的形状（清扫查询的是空集）、重连与断网、几分钟以上的运行、强杀重启、生产环境、只有 USER_DATA 的密钥。
  - **已知、未改**：`preflight_quantity_ticks(rules)`（单参数）把下界取整到 “步长的倍数”，而 `validate_pre_trade()`（以及交易所的公式）把网格锚在 `min_qty` 上（`(qty - minQty) % stepSize == 0`）。两者只在 `min_qty` 不是步长的整数倍时分歧；
    没有已知的 Binance 品种如此，BTCUSDT 是 1 比 1。头文件注释写明了这个假设；真遇到时，门会以 `QtyStepViolation` 拒绝，现在日志里看得见。
  - **未做 / 留给后面**：真正的下单数量策略（6b-2，“数量来自一个固定的小额配置上限”）；线束里其他还没有交易所证据的路径（`Close` 方向的探针、只有 USER_DATA 的密钥能否订阅、重连与断网、订单与成交的真实形状）仍待联调。
  - **证据**：test_preflight_probe.cpp（16 → 36 例，+20：新重载 16 例——没有最小名义金额时就是下界；首次联调的真实规则与价格（7 个单位，6 个不够，下界单独是 `BelowMinNotional`）；恰等于最小值够、少一点不够；原生刻度低于、等于、高于 8 三种缩放（高于时向上取整，含一个向下取整会差一个单位的例子）；只取步长网格上的点；无步长则每个 tick 都是数量；下界已经够；离下界约九百亿步的答案；答案紧贴溢出边缘（加倍一步就溢出，二分仍要找到它）；没有可表示的数量够得着；最小值永远够不着；答案超过最大数量、以及最大数量只对带步长的规则判；非正的价格；没有下界的规则；外加一个固定种子的差分模糊测试——2000 轮随机规则、价格与贴着边界的最小名义金额，以 `validate_pre_trade()` 自己的裁决为裁判，从下界往上逐点走到第一个 `Ok`，要求新函数与它一致）；计划 +3 例（在探针自己的价格上定量；首次联调的盘口给出门接受的开仓与平仓订单；够不着最小值则不探）；`pre_trade_check_name()` 1 例（17 个名字互不相同，枚举范围内没有 Unknown，枚举外是 Unknown）；test_live_submit_preflight_harness.cpp +2 例（夹具可选真实的 Testnet 规则与首次联调的盘口：整条链停在恰好 `OperatorNotConfirmed`；老探针——最小单位——停在 `PreTradeFailed`，裁决是 `BelowMinNotional`）。MSVC（/W4 /WX，Release）零警告零错误，相关 ctest（探针、线束、两个守卫、流水线、账户真相与预交易）135/135；WSL2 GCC-14（-Wall -Wextra -Wconversion -Werror）none 与 address（ASan+UBSan）各 5 个受影响目标共 112 例全绿，线束本身在 none 层编译通过；GCC 抓出我辅助函数里的一处 dangling-else（`if` 包着 gtest 的 EXPECT_NE 宏），已修。变异检查 33 个变异体（PP01–PP29 是计划与定量函数，PN01–PN04 是名字函数）：29 个被杀死，4 个存活——PP08、PP18、PP28 等价（零最小值走搜索也立即达到；加倍从 2 起步、或忘记上一个不够的步数，二分只是范围更宽，结果相同），PP20 是去掉加倍上限后的有符号溢出（未定义行为，MSVC 不拦；这条路径由测试走到，UBSan 层是它的拦截处，address 层已跑过）。变异设计催生了两条测试（答案紧贴溢出边缘；下界已够但超过最大数量）和一处代码简化（二分里跟踪的上界状态是冗余的，最终重算已经裁决）；PN03（少一个 case）被测试而不是编译器杀死：MSVC 的 C4062 默认关闭，只有 GCC 的 -Wswitch 保证完整，头文件注释已据实改正。tools/spec_xref_check.py（它抓到我写的一个代码里不存在的限定名，已改）、spec_enum_diff.py、concurrency_targets_check.py、closure_ledger_check.py 通过。
- listenKey 整套的退役（私网流迁移 M5b-2，`PRIVATE_STREAM_MIGRATION_DESIGN.md` §7；Owner 2026-11-05 “开始 M5b，按推荐” 与 2026-11-07 “开始 M5b-2” 覆盖；Tier B；PR #236，合并提交 5f860a9）— `binance_private_rest.hpp`、`binance_user_data_event.hpp`，守卫 test_listenkey_retirement_guard.cpp：
  - **为什么现在**：官方现货变更日志（2026-01-21 条目，蓝图 `5.7` 的 P-07）确认 REST 的 userDataStream 三个端点与 WS API 的 userDataStream.start / ping / stop 自 2026-02-20 起不再提供（Testnet 更早，P-32）。迁移的 M0 至 M5b-1 造出了替代路径
    （签名订阅的 WS API 会话、重连屏障、发单就绪令牌、流水线），Owner 的 Testnet 联调（2026-11-07，`all_met=yes`）在真实交易所上走通了它。旧栈从那以后只是不可能成功的死代码——而且在回环测试里仍然会“通过”，这是它留在树里最糟的地方。
  - **删了什么**（约 3300 行）：四个头——listenKey 发布者、续期调度器、listenKey 的 WebSocket 会话、旧监督器——和各自的测试；`binance_private_rest.hpp` 里的三个 REST 调用（创建 / 续期 / 关闭 listenKey）连同响应解析、两个常量
    （长度与权重）和它们共用的调用助手；H6 演示（真实凭据加 listenKey 的冷启动线束）；live_submit_reconcile_harness_demo 里的真实 listenKey 会话、io 线程、TLS 上下文和用户数据排空（剩下一个无网络的对账循环：它不再有独特的用途，只因守卫钉着它的排空调用而留着，
    删不删是另一个决定）；test_user_data_ws_concurrency 去掉 listenKey 发布者那一半（事件环那一半被 WS API 会话共用，所以仍在 TSan 与 ARM64 清单里），test_ws_parser_allocation 去掉旧解析器那一半（取代它的 WsApiCodec 在 test_binance_ws_api_codec.cpp 里量）。
  - **没删的**：共用的事件类型 `UserDataWsEvent` 与事件环 `UserDataWsEventRing`、`map_binance_order_status`（WS API 会话与编解码器在用）；ListenKeyExpired 是**保留的枚举值**——数值 3 不动，后面的种类不挪号，
    生产里没有任何东西产生或消费它；`PrivateRestEndpoint` 不动（listenKey 的三个调用走显式权重，本来就没有端点种类，显式权重的路径由操作员工具的两个原始读继续使用和测试）；重连屏障对 “世代 0 = 未盖章” 的合并规则不动——
    旧会话是唯一产生未盖章事件的来源，之后没有生产者；要不要把它收紧成失败关闭是另一个决定。
  - **守卫**：新增 test_listenkey_retirement_guard.cpp（8 例）：生产树（include/ 与 src/）按两个视图扫描——代码视图（去注释、字面量内容置空）与字面量视图（去注释、字面量保留）；被退役的文件不存在；代码视图里没有任何带 listenKey / listen_key 的标识符（任何大小写）
    和旧会话、旧监督器、旧解析器及其配置 / 统计类型的名字，也没有对被退役头的 include；字面量里没有 “/api/v3/userDataStream”、“userDataStream.start / ping / stop”、“listenKey”（活着的 userDataStream.subscribe.signature 与 unsubscribe 不被匹配）；
    唯一的幸存者是 ListenKeyExpired = 3，在 binance_user_data_event.hpp 里恰好一次。扫描器自带负控（注释里的、字面量里的、活的会话 / 方法名、保留枚举值只在它的家里豁免一次、改了数值就是命中）。
    test_submit_readiness_guard.cpp：用户数据排空的表只剩编排器一行，新增 NoUserDataDrainWithoutABarrierAnAlarmAndADurablePublisherIsLeft（表里每一行必须传满九个参数并写明屏障、告警与发布者，“演示例外” 不再存在；判断本身是个小函数，
    新增的负控 ARowThatLeavesOutAnArgumentIsNotComplete 对六种缺口各给一行已知答案）；test_rest_freeze_guard.cpp 去掉旧会话的连接点一行；test_reconcile_durable_guard.cpp 去掉 H6 演示的一行，对账演示的排空调用数 2 → 1；
    test_barrier_sweep_guard.cpp 里 “poll_once() 的调用者至少 5 个” 的金丝雀（扫描器有没有失明）降到 3——H6 演示与对账演示的最终排空各去掉一个，剩流水线、干跑装置与对账演示。
    退役守卫的扫描器负控另有：标识符左右词边界各一例，两个视图的接线（活着的方法名 userDataStream.subscribe.signature 只在字面量视图里）。
  - **账本与文档**：P0-001 现在只被一个不调用它的程序装配（预检线束），open 钉子去掉 H6 演示；FI-043 的 open 钉子去掉 create_listen_key，备注改为 “旧路径已删；重连（换代）在真实端点上仍未验证，联调只经历了一代”；账本另一处 “限度” 句更新；
    NATIVE_ARCHITECTURE 的网络传输、公共行情、演示 / 线束三行与 “只有两个冷启动线束” 一句；L4 规范文件头列出的已实现方法去掉三个 listenKey 方法。没有改任何 FI 条目的状态与结果。
    CLAUDE.md “Current honest state” 里 “两个冷启动线束（含 H6 演示）” 一句按事实改成一个，ci-native-sanitizers.yml 里 test_user_data_ws_concurrency 的注释去掉已删的发布者（只有这两处文字，没有规则、没有步骤被改）。
  - **未做 / 留给后面**：重连屏障对世代 0 的收紧（上面）；对账演示本身的去留；线束的启动诊断（`.env` 解析状态与行号、`sync_clock()` / `fetch_exchange_info()` 失败的错误名、信任库检查——一个 Tier A）；L-53、L-50 的根治。
  - **证据**：MSVC（`/W4 /WX`，Release）全树构建零警告，全量 ctest 3541 例全绿（登记 3543，2 个 Disabled、1 个 Skipped，与此前相同）。第一次全量跑出过一个失败：test_barrier_sweep_guard 里 “poll_once() 的调用者至少 5 个” 的金丝雀，
    删掉 H6 演示与对账演示的最终排空后只剩 3 个——改成 3，重跑全绿。WSL2 两次建不出虚拟机（HCS 0x800705aa），按 CLAUDE.md 的规则改在 tokyo-vps（2 vCPU，GCC-14.2，`-Werror`）上验证同一份工作树：none 层 15 个受影响目标共 427 例 + 两个线束编译通过并全绿，
    address 层（ASan + UBSan）同样 15 个目标 427 例全绿，thread 层是官方的 wsl_verify.sh thread——concurrency_targets_check 0 个发现，并发清单 227 例全绿（含 UserDataWsEventRingConcurrency），三个负控（宽松环、导出工作者双消费者、宽松邮箱）仍然各报出一次数据竞争。
    变异检查 66 个变异体：63 个被杀死，3 个对照按设计存活（注释里提到被退役的名字；字面量里是活着的 userDataStream.subscribe.signature；活着的会话类名），0 个构建失败，金丝雀被语义测试杀死——证明守卫读的确实是被变异的树。
    三组：退役守卫对树 39 个（每个数据表项一个：6 个带 listenKey 的标识符、9 个旧类型与函数名、3 个对旧头的 include、8 个被退役的字面量、5 个被退役文件的回归、5 个对保留枚举值的破坏；另 3 个对照），已改的表对树 6 个，
    扫描器自身与表的判断 21 个（词边界、两个视图的接线、豁免的范围与数值、扫描根与后缀、字面量检查反向等）。动手前按分析补强了三处——标识符左右词边界各一个负控、两个视图的接线断言、排空表的判断函数与它的负控——补强前的版本没有跑过变异。
    其它：spec_xref_check、spec_enum_diff、concurrency_targets_check、closure_ledger_check、doc_site 的 build_site.py --check 通过。没有对交易所做任何事：被删的代码本来就不能对它成功。

### 标的身份（`SymbolRegistry`，FI-039）

- `refresh_from_exchange_info()` — `symbol_id` 是列表位置。同一个 `SymbolRegistry` 对象发布过的每个
  `symbol_id`，之后的刷新必须在同一位置给出同一个名字，否则整批拒绝：不追加持久快照、不发布、版本号不变，旧快照继续生效。
  改名、重排、在已发布序号之前插入、条数变少（含只删尾部，否则该序号之后会被别的标的占用）、重名、空名或无结尾的名字都拒绝；
  只允许在尾部追加新名字；拒因经可选的出参返回。重排按拒绝处理，不做按名字重映射。检查由 owner 线程在持久写入之前完成，发布仍在 `mu_` 写锁内。
  - **跨重启**（`bind_recorded_symbol_names` + `require_recorded_names`，2026-12-29）：`--scope-run`、`--cancel-only` 与 `--owner-reset` 打开控制面日志后、
    读取凭据之前，把日志快照给出的 `symbol_id` → 名字交给注册表，首次刷新按上面同样的规则核对：改名或缺号拒绝启动，被拒的列表不写进日志。
    日志自身不能给出一一对应时（同一序号两个名字、名字不是标的名、同一名字占两个序号）这三种模式都拒绝启动，没有解除或迁移工具；
    此时要撤单只能在交易所侧操作。
  - **没有覆盖**：核对依据只是这份日志。日志与锚点一起被换回旧副本，或从未记录过任何标的时，首次刷新仍接受任意顺序（L-50 的相邻问题）。
    预检与 `--owner-reset-drill` 用不落盘的 sink，没有核对依据。
  - **拒绝之后做什么没有规定**：旧快照（含已下架标的的 `is_trading`）继续生效，`current_rules_version()` 不变；目前没有运行期
    刷新调度，唯一的生产调用者是预检线束的冷启动。

### 存储的控制面日志（`store_control_log.hpp`）

- `open_store_control_log` — `--scope-run`、`--cancel-only` 与 `--owner-reset`（2026-12-30 起）在读取凭据之前打开审计日志同目录的 `control.log`，用同一个 `KeyRing`
  和审计密钥 id（与 `native/src/hy_r6_prepare_drill.cpp` 创建的布局相同），`SymbolRegistry` 的快照追加到它。快照没有得到持久确认就不发布，
  进程在第一个签名请求之前退出。
  - **绝不创建**：存储里没有任何记录说明它有过控制面日志，日志连同锚点一起被删之后与“从来没有过”无法区分。本仓库创建绑定存储的工具
    都在报告成功之前写好这份日志和一个已确认的快照，所以缺失的日志、或没有一帧完整记录的日志，一律拒绝。
  - **拒绝启动**：缺失（链接也算缺失）；被别的进程占用或打不开；恢复失败（密钥不符、损坏、短于锚点）；没有完整的帧。拒绝时不改动日志文件。
    最后一次追加被撕裂时按 `ControlPlaneLogSink` 的既有规则截掉后接受。
  - **单写者**：`ControlPlaneLogSink` 自己的独占锁（`control.log.cp.lock`），不等待；次序是先审计日志后控制面日志，与 `hy_operator_resolve` 相同。
  - **没有覆盖**：日志与锚点一起被换回同一存储的旧副本看不出来；两份日志仍不互相记录对方的身份（L-50）；
    快照在核对交易所账户 UID 之前追加；每次启动追加一帧，没有压缩。预检与 `--owner-reset-drill` 仍用不落盘的 sink。
  - 429/418 冻结写在同一份日志里（见“崩溃恢复 / Freeze 子系统”）。

### 容量 / 生命周期

- `InFlightRegistry` / `kMaxInFlight` — 容量 64，`register_submit()` 在满时**失败关闭**（拒绝第 65 笔，
  绝不驱逐已跟踪订单）。全仓库**唯一**的 `mark_resolved()` 调用点是
  `live_submit_orchestrator.hpp` 的 `case SubmitOutcome::Rejected:`。
  - **这是正确行为，不是 bug**：`Rejected` 是四种 outcome 里唯一属于 `is_exchange_final` 的，即唯一
    能证明订单从未在交易所挂上的。`Accepted`/`Timeout`/`NetworkError` 保留槽位正是为了在订单可能仍
    存活时阻断盲目重发。**"提前释放槽位"是危险修法**——会把 COID 交还给一个交易所仍持有的订单，
    造成重复下单，比下面的耗尽问题严重得多。
  - **真正的缺口是缺组件，不是逻辑错**：`native/` 里没有任何东西驱动 `Accepted`/`Ambiguous` 订单走向
    终态（`determine_reconcile_action()` 无生产调用点），所以第二个 `mark_resolved()` 调用点还不存在。
    在生命周期驱动器落地前，每一笔非拒绝订单都单调消耗容量，64 笔后提交通道停摆。
  - 行为已由 `test_durable_control_plane_abi.cpp` 的 `InFlightRegistryCapacity.*` 钉死——那两个测试是
    **把现状记录为"正确但不完整"**，不是 bug 报告。
  - **[已关闭，Ambiguous 分支]**：`order_tracker.hpp`（新文件）新增 `OrderTracker`/`poll_once()`/
    `drain_reconcile_events()`，是 `determine_reconcile_action()` 的第一个生产调用点。热线程
    （`live_submit_orchestrator.hpp` 的 `orchestrate_submit()`）与对账线程之间只通过两条
    `SpscRing<T,N>`（`ToReconcileRing`/`ReconcileEventRing`）交接，`InFlightRegistry`/`AuditRingSink`
    继续保持单一写者（热线程），`OrderTracker` 单一写者（对账线程）——没有给这两个结构体加原子量。
    `InFlightRegistry` 新增 `InFlightHandle{slot_index, generation}` + `mark_resolved_handle()`
    防止跨线程陈旧消息误释放被复用的槽位（ABA）。第二个 `mark_resolved*()` 调用点现在存在于
    `drain_reconcile_events()`，仅当 `is_exchange_final(resulting_state)` 为真时才释放。跨线程真实
    并发由 `test_reconcile_concurrency.cpp` 验证（WSL2 TSan 通过，见 `tools/wsl_verify.sh thread`）。
    **仍未关闭的部分**：`Accepted`/`PartialFill`（"仍然存活"而非"已解决"）发现后不会被持续轮询直到
    成交/撤单——那是 spec L4 §6.6 的独立机制，不在这次范围内，见 `order_tracker.hpp` 文件头的
    "明确排除的范围"。`OrderTracker` 本身仍是纯内存态，进程崩溃后其查询次数/退避进度归零，效率损失
    而非正确性问题（`InFlightRegistry` 现状同等级别，不是新引入的回归）。
  - **[R-10 已落地；L-30 的挂钟部分已闭合，见本条末尾]**：未知隔离判据（Owner 决策 2026-09-29）取代了原先的
    "第 3 次不可判定即升级"——常量 kMaxQueryAttempts 与成员函数 should_escalate 已从 `OrderRecord`
    删除（此处刻意不加反引号：账本对反引号内的符号要求在被搜索文件里至少出现一次，已删除的符号会让
    检查器误报账本过期）。`determine_reconcile_action(rec, now_mono_ms, now_wall_ms, UnknownQuarantinePolicy)` 在
    ① 实发查询不少于 5 次且自首次进入 `Ambiguous` 起不少于 5000 ms，或 ② 该时长不少于 15000 ms
    （绝对上限，与查询次数无关）时返回 `EscalateToOperator`；三个参数在 `ReconcilePollPolicy` 的
    `quarantine` 成员中可配置，退化配置（`hard_cap_ms <= 0`）失败关闭为升级。经过时间
    取单调时钟与挂钟两个读数中较大者：挂钟只提前、不延后（蓝图 V-07 的唯一例外）。"实发"用
    `QueryOutcome::NotSent` 区分——本地限流拒绝、签名时钟不新鲜、凭据或参数缺失、未接线的
    `QueryPort` 都不计入 `OrderRecord::query_attempts`（原先它们与真实的不可判定同等计数，是
    `binance_private_rest.hpp` 里登记过的 KNOWN COUPLING），但耗掉的时间仍走 ② 的上限。锚点
    `OrderRecord::unknown_since_mono_ms/_wall_ms` 由 `OrderTracker::track()`（`poll_once()` 兜底）在
    对账线程上首次见到 `Ambiguous` 时盖一次戳，此后不再移动。`query_attempts` 饱和于 255，不回绕。
    **L-30（“首次进入未知”没有持久锚点）——挂钟部分已闭合**：不新增任何持久字段，复用持久帧头里
    已被 MAC 覆盖的 `recorded_utc_ms`。`recovery_scan` 在重放中记下订单首次进入 `Ambiguous` 的那一帧的
    时间（`Submitting` 被重映射成 `Ambiguous` 的订单取其 `Submitting` 帧，即“命运可能变得未知”的最早
    时刻，偏向更早隔离），仅当帧时间类型是 `ServerCorrectedUtc` 时才记；结果放进内存里的
    `OrderRecoveryCheckpoint::unknown_since_utc_ms`（盘上格式不变）。`checkpoint_to_order_record()` 经
    `recovered_wall_anchor()` 的合理性检查（不早于 2001-09-09，不晚于当前挂钟加 60 秒）后种入
    `OrderRecord::unknown_since_wall_ms` 并置 `wall_anchor_recovered`；不合理就当未设，回落到“首次见到时
    盖戳”。于是未决累计时间的**挂钟部分**跨重启与崩溃循环持续累计（含停机时间）；单调锚点仍随进程重来，
    由 `OrderTracker::track()` 盖戳。**宽松版规则（Owner 默认选择）**：来自持久日志的挂钟读数含停机时间，
    所以它只有在这个进程已对该订单实发至少一次查询之后才可触发升级——每个恢复出来的订单先得到一次权威
    查询再谈隔离，否则每次计划内重启遇到一笔未决订单都会在第一次查询之前隔离并让本次运行进入
    `Degraded`；在此之前只有（全新的）单调读数计数，所以永远发不出查询的订单仍被 15 s 上限约束。
    **仍然成立的限制**：① `query_attempts` 与单调锚点不持久；一个每次都活不到发出一次查询的崩溃循环
    不会被隔离，但这样的进程无法下单（启动恢复以此为门），不产生新敞口；② 帧头时间的时钟域取决于
    调用方传给 `append_durable()` 的 `now_ms`——现有 harness 传的是单调读数，会被合理性检查拒绝、不产生
    挂钟锚点，生产接线必须先把这个时钟域定为服务器校正后的 UTC；③ 对账线程的升级与解决事件曾经没有持久化
    （SAFE-03），所以升级本身不跨重启，而是靠重新恢复后再次触发——SAFE-03 切片 1 已在排空一侧持久化它们，
    见下一条。FI-042 的崩溃循环子判据由此可测。
  - **[SAFE-03 切片 1 已落地：对账排空先持久确认、再发布]**（审计 P1-002 的第一条路径，蓝图 6.0.3）：此前
    `drain_reconcile_events()` 把解决事件写进内存审计环、折进 `PositionTruth`、释放槽位，整个过程没有任何
    持久记录——进程若在这之后、下一次恢复之前崩溃，日志仍说“未知”，而它的后果（持仓、已放出的槽位、随后的
    下一单）早已离开进程。现在固定次序为：权威远端状态 → 持久 ACK → 发布到内存（审计环、
    `consume_delta`/`PositionTruth`）→ 释放槽位。持久追加是同步的，蓝图明令不得为时延而异步化（这是对账
    路径，不是行情热路径）。
    - **`ReconcileDurablePublisher`**（`order_tracker.hpp`，热线程独占，须比每次排空调用都长寿，不可拷贝不可移动——
      待定事件只能有一个主人；`set_port()` 只在没有待定事件时才允许换端口）持有注入的
      `DurableOrderAuditPort`（原样搬到 `durable_order_audit_port.hpp`，因为 `order_tracker.hpp` 不能包含
      编排器头文件）和**一个**待定事件。`next_acked()` 只在 ACK 之后才交出事件；ACK 没到，事件留在发布者里，
      审计环、`PositionTruth`、`OrderFillContext`（`consume_delta()` 会推进共享基线，所以它只在 ACK 之后
      才调用，重试不会少记）、槽位全部原样不动，下一次排空重试同一次追加，其后排队的事件不被触碰——
      队头阻塞是有意的：持久失败是接收器级别的（`DurableAuditSink` 首次 I/O 失败即永久围栏），不是某一条
      记录的问题，越过卡住的事件发布后面的只会让日志与内存的次序偏离交易所报告的次序。
    - **每个**事件都先落盘，包括仍活跃的 `Accepted`/`PartialFill` 与 `EscalatedToOperator`，帧用既有的
      `OrderEvent` 帧类型和 `OrderReconciled`/`OrderEscalated`（帧解码器本就放行，不新增记录类型，
      `DurableRecordType` 不动）。
    - **回放合法性（最容易漏的一点）**：`recovery_scan` 对同一订单只接受“重复同一状态”或 `validate_transition()`
      合法的下一帧，否则**整本日志**判 `Corrupt`；而恢复扫描把日志里最后一帧是 `Submitting` 的订单重映射成
      `Ambiguous` 检查点、`apply_recovery()` 只在内存里登记它，重映射本身并不落盘。`Submitting` 之后只允许
      `Accepted`/`Rejected`/`Filled`/`PartialFill`，所以对这类订单的 `Cancelled`/`Expired`/`CancelRequested`/
      `EscalatedToOperator` 解决帧会让下次启动 `Corrupt`——恰恰发生在恢复机制本该救场的场景里。因此 `ReconcileEvent` 新增 `prior_state`
      （`poll_once()` 在两个发射点填入本次轮询的起始状态；默认 `Intent` = 未提供），发布者在
      `prior_state == Ambiguous` 且 `validate_transition(Submitting, 结果) != Ok` 时先落一帧 `OrderAmbiguous`
      （`resulting_state=Ambiguous`、无成交、无交易所订单号）再落解决帧；已活跃的订单（`prior_state` 为
      `Accepted`/`PartialFill`）从不加这一帧（`Accepted → Ambiguous` 本身就非法）；重试不重复该帧。
    - **编排器**：`reconcile_durable` 是 `OrchestratorContext` 的指针字段（并发测试每轮新建 ctx，待定事件不能放在
      ctx 里）；接了 `reconcile_events` 却没接发布者 → 失败关闭，`orchestrate_submit()` 根本不排空（结果留在
      环里、槽位保持），因为另一种选择就是不留持久记录地发布到内存。`drain_reconcile_events()` 的尾部默认参数
      `durable = nullptr` 保留“仅内存”的旧行为，只允许用于没有持久接收器、永远不会有事件的演示线束（原来两个，H6 演示已随 M5b-2 删除，剩对账演示一个），
      以及只测内存半边的测试；`test_reconcile_durable_guard.cpp` 钉死每个生产调用点的参数个数（7 = 持久，
      6 = 仅内存，附理由表）、持久调用第七个参数的确切文本（显式 `nullptr` 也是七个参数）以及 `next_acked()`
      的唯一调用者。
    - **崩溃语义**：ACK 之前崩溃 → 日志仍是 `Ambiguous`/`Accepted`/`PartialFill` → 重启按未知恢复并再次权威
      对账，恰好一次地落定（`DurableReconcileLogTest.ACrashBetweenTheExchangeAnswerAndTheDurableAckLeavesTheOrderRecoverableAndItConvergesOnce`）；
      ACK 之后、内存发布之前崩溃 → 日志已终态，重启不再对账（`...AnAcknowledgedResolutionIsNotReconciledAgainAfterACrash`）。
      后者意味着这一笔成交不会经恢复折进 `PositionTruth`——这与任何在崩溃前已完结的订单完全相同
      （`PositionTruth` 仍是内存态，持仓的权威来源不是日志，审计 F7）；变的是窗口：从“无界”缩成同一线程上
      ACK 到 `apply_fill` 之间的几条指令。
    - **帧头时间**沿用上一条的限制②：排空的 `now_ms` 进入 `append_durable()` 的帧头，与 `ctx.now_ms` 同一
      时钟域，生产接线必须先把它定为服务器校正后的 UTC。
    - **仍未覆盖**：路径 ③ `drain_user_data_events()`（同样只写内存审计环；Owner 2026-10-13 决定并入“私网流迁移”
      一起设计，其持久帧同样必须满足回放合法性）；同步 POST 路径（路径 ①）的逐分支复核已补齐（测试
      LiveSubmitOutcomeAckTest）。**后续任务 1A.7-C0 已处理当时的另一个缺口**：`poll_once()` 现在轮询
      `CancelRequested`，支持其回到 `Accepted`/`PartialFill` 或进入终态；同状态累计成交增长、环满重试和 sweep answered
      都走统一事件路径。真实 DELETE、撤单结果未知及 Testnet 验收仍不属于该切片。
  - **[SAFE-03 切片 2 已落地：只有 Intent 的孤儿不再是未决订单；重复单在写 Intent 帧之前就被拒]**（SUBMITPORT 规格
    第 9 轮“Intent-only orphans”——规格里写了、代码里从未实现的那一条）：`orchestrate_submit()` 在 Gate 10b 把
    `Intent` 帧持久确认**在** CONFIRM、端口校验、在途登记、真实限流扣费**之前**，所以这些本地拒绝
    （`OperatorNotConfirmed`、`ConfirmationMismatch`、`SubmitPortInvalid`、`InFlightRegistryUnavailable`、Gate 12c 的
    `RateLimitExhausted`、在途表已满）都会留下一个最后一帧是 `Intent` 的客户端订单号——它从未发出过
    （`OrderSubmitPrepared` 在发送之前就已落盘）。此前恢复扫描把它当成与任何未决订单一样的检查点：登记进在途表、
    排进对账，可没有任何东西会去解决一个 `Intent`——一个就足以让启动恢复停在对账阶段直到超时降级，
    `kMaxInFlight` + 1 个就让整本日志 `CapacityExceeded`（用真实日志的探针验证过）。注意在途表满时的拒绝恰恰
    是孤儿最常见的来源，所以“64 笔未决订单 + 若干孤儿”必须仍是 `Recovered`。
    - **扫描**（`DurableAuditSink`）：最后状态为 `Intent` 的订单号不产生 `OrderRecoveryCheckpoint`，只计数
      （`recovered_intent_orphans`）；预算 `kMaxIntentOrphans` = 4096（Owner 决定，2026-10-13；4096 × 256 字节 =
      1 MiB 的 Intent 帧）与 `kMaxInFlight` 分开，超过则 `RecoveryScanStatus::CapacityExceeded`（接收器围栏，
      与其他扫描失败同等对待）；只有孤儿的日志是 `Clean`。构造函数的可选第四参数 `max_intent_orphans` 只能
      收紧、不能放宽（大于 `kMaxIntentOrphans` 的值被夹回），测试因此不必写 4096 帧就能到达边界。孤儿留在日志里
      供审计；规格还设想的压实归档（`kIntentOrphanRetainMs`）本片不做，所以压实存在之前，预算是唯一的界。
    - **SAFE-07a 运行期限额**：`PrivateStreamPipeline` 将恢复扫描计数和接收器的限额传给唯一的 `IntentOrphanBudget`，
      同一提交线程的所有上下文副本访问该对象。恢复条目的拒绝原因记为 `RecoveredUnknown`。运行期仅计入已持久确认 `Intent` 且
      类 A 关闭未获持久确认的尝试，并分别记录原始拒绝原因。在途表登记重复订单与容量耗尽使用不同的拒绝原因。
      计数达到限额的 25%、50%、75% 和 90% 时按向上取整的阈值设置内存告警位。累计达到 90% 后，
      编排器在追加下一条 `Intent` 前返回 `IntentOrphanBudgetExceeded`。原始段可验证归档与 S7 离线恢复见
      [NOTSENT_CLOSURE_DESIGN.md](NOTSENT_CLOSURE_DESIGN.md#5-格式与版本)。源段压实仍待实现。
    - **重复单**：编排器在 Gate 10 之前加了只读的在途预检（Gate 9b）：同一订单号已在途时，在写任何持久帧之前就
      以 `DuplicateInFlight` 拒绝。此前第二个 `Intent` 帧先落盘、到 Gate 12b 才被登记表拒绝，而 `Submitting` /
      `Accepted` 之后的 `Intent` 是非法转移，下次启动整本日志 `Corrupt`。Gate 12b 的登记保留（它同时是容量检查，
      也是真正占槽的那一步）。预检与登记之间没有别的线程：登记表只属于热线程。
    - **不变**：回放合法性规则一字未改——首帧必须是 `Intent`，同状态的重复帧只要成交量单调且不超过意图即可，
      其余转移必须满足 `validate_transition()`；因此“被拒的尝试又用同一个订单号重来并且发出去了”仍是一个正常的
      未决订单（先两个 `Intent` 帧，再 `Submitting`）。
    - **仍未覆盖**：孤儿的压实归档；发送前拒绝的持久“关闭帧”；已经终态的订单号被复用（终态之后再来一个
      `Intent` 仍是 `Corrupt`，Gate 9b 只看在途表，不看日志）。
    - 旁注（既有，与本片无关，已用探针验证）：日志在崩溃后带着被撕裂的尾巴重新打开时，扫描只在逻辑上丢弃那段尾巴，
      **不做物理截断**；之后任何一次成功的追加都落在撕裂字节之后，再下一次启动判 `Corrupt`——失败关闭，但恰好发生
      在崩溃恢复本该救场的场景里。另立一片（已落地，见下一条）。
  - **[SAFE-03 切片 3 已落地：崩溃窗口——撕裂的尾巴被物理截断，控制面日志容忍“锚点落后一帧”]**（蓝图 L-36；Owner 决定，
    2026-10-14：撕裂的字节直接丢弃，不留旁文件）：`append_and_fsync()` 追加在文件的**物理**末尾，而两个接收器的恢复扫描
    此前只在逻辑上跳过撕裂的尾巴、从不截断——崩溃后重新打开、成功追加一次，再下一次启动就把“撕裂前缀 + 新帧开头”读成一帧：
    `Corrupt`、围栏（在两个接收器的真实日志上用探针验证过）。失败关闭，但恰好发生在崩溃恢复本该救场的场景里。另有一个不对称：
    `ControlPlaneLogSink` 只拿锚点和最后一帧比，把“日志已 fsync、锚点还没写”这个合法的崩溃窗口（锚点落后一帧）判成
    `Corrupt`，`DurableAuditSink` 则一直容忍它——而且从来没有测试覆盖过。
    - **`DurableLogStore::truncate_log(new_size)`**：把日志缩到恰好 `new_size` 字节并让新大小落盘；永不扩大（`new_size` 大于
      当前大小返回 false、不动文件），等于当前大小是成功的空操作，幂等且崩溃安全（新大小落盘之前崩溃，只是把撕裂的尾巴
      留给下一次扫描再丢一次）。失败返回 false，`last_write_status()` 说明原因。
    - **`detail::discard_torn_tail()`** 是整个代码库里唯一缩短日志的地方，返回 `TornTail`：`None`（文件正好止于帧
      边界）、`Dropped`（已截断，新大小已落盘）、`TooLong`（尾巴不小于日志里最大的一帧——一次追加中途崩溃留下的字节严格
      少于一帧，所以更长的不是撕裂追加，拒绝截断，免得扫描缺陷变成数据丢失）、`IoError`（截断失败，或偏移不可能）。两个接收器
      经 `detail::cut_torn_tail()` 把它映射到 `RecoveryScanStatus`：`Clean`（`None`/`Dropped`）、`Corrupt`（`TooLong`，字节
      原样保留）、`IoError`（围栏：尾巴仍在盘上，下一次追加会落到它后面）。
    - **先验后截**：只有锚点校验通过之后才截断——`DurableAuditSink` 的主日志与密钥轮换旁文件、`ControlPlaneLogSink` 的每一条路径
      （包括“根本没有完整帧”的首帧分支）。校验失败的日志、含有“完整但错误”的帧的日志都**一字节不动**：那些字节是证据，
      不是残渣。`recovered_torn_tail_bytes()` / `recovered_rotation_torn_tail_bytes()` 报告截掉了多少字节。
    - **锚点落后一帧**：`ControlPlaneLogSink::finalize_scan_with_anchor_check()` 与密钥轮换旁文件的扫描现在接受“锚点恰好落后
      一帧，且锚点的 MAC 等于最后一帧**之前**那一帧的 MAC”（`prev_of_last_mac`）；落后两帧或更多、或者 MAC 不符，仍然是
      `Corrupt`/围栏——回滚的锚点不是崩溃。“没有锚点而日志里恰有一帧”的首次追加窗口刻意保持 `IoError`（更严格，不放宽）。
    - **测试接缝**：`DurableLogStoreTestHooks`（只存在于 `native/tests/`，生产头里只有无条件的 `friend` 声明）让接下来的 N 次
      `truncate_log()` 失败，一个 RAII 守卫保证用完复位。回归测试覆盖：1..N-1 字节的每一个撕裂前缀长度（切完
      继续追加、再重启仍可回放）、首帧从未完成、`KeyRotated` 帧之后与旁文件的撕裂尾巴、锚点落后 1/2 帧与外来 MAC、落后加撕裂、
      完整但错误的帧、锚点超前的尾部删除、截断被拒绝后的围栏与下次启动自愈。
    - **仍未覆盖**：没有 TLA+ 模型（需要改必需检查所在的 workflow，另议）；撕裂的字节不保存；上述“无锚点恰一帧”窗口；
      Intent-only 孤儿的压实归档（蓝图 L-37）；POSIX 分支的 `truncate_log` 只由 WSL2/GCC 与 ASan 两个本地层以及 CI 覆盖，
      不在 MSVC 变异检查之内。

  - **[D5 切片 R1 已落地：读者先行——`OrderOperatorResolved` 帧与帧格式 v6]**（`docs/OPERATOR_RESOLUTION_DESIGN.md` §7、§10；
    Owner 2026-10-25 “开始”，“合并”；Tier B；PR #203，合并提交 a4372ba）：被困订单的“回头路”（离线工具，切片 R3）会写下的闭合帧，恢复读者现在能读、能校验，
    但**没有任何生产代码能写它**：工具是 R3，R1 只让读者先行（`docs/NOTSENT_CLOSURE_DESIGN.md` §5 第 4 条）。
    - **新增符号**：`AuditEventType::OrderOperatorResolved` = 22（只在 v6 帧里合法）；`kFrameFormatVersionV6` = 6
      （`kFrameFormatVersion` 仍是 5——控制面各记录的编解码都按它写、按它严格校验，那些存储永远不会有 v6）；
      `is_legal_audit_event_type_for_version()`；`encode_order_event_frame()` 末尾的 `format_version` 参数（默认 5；对读不了的
      版本、对该版本里非法的事件类型返回 0、什么都不写）；`DecodedOrderFrame` 带上 `format_version`；
      `validate_operator_resolution()`（只有 `EscalatedToOperator` → `Rejected` 一条边）；`operator_resolution_frame.hpp`
      冻结 `detail_code` 的位布局，`is_valid_absent_detail_code()` 判形状；`OperatorResolvedOrder` 与 `kMaxOperatorResolved`
      = 1024（`durable_control_plane.hpp`）；`AuditSinkOpenMode`（`Trading` / `OperatorOpen`）、`RecoveryOverflow`、
      `DurableAuditSink` 的 `recovered_operator_resolved()` / `recovery_overflow()` / `write_format_version()`。
    - **帧格式**：v6 与 v5 布局完全相同（256 字节），只多一个合法事件类型；读者读 5 和 6，v5 帧里出现事件 22 是
      `MalformedEnum`（不是“提前”），5 与 6 之外的版本是 `UnknownVersion`。版本字节在 MAC 之内，改标签必须重新签名。
    - **读者规则**（`DurableAuditSink::run_recovery_scan_impl()`，设计 §7.2；任何一条不满足 = 整本日志 `Corrupt`，接收器围栏）：
      ① 前一状态必须是 `Submitting`（`OrderSubmitPrepared` 之后）、`Ambiguous` 或 `EscalatedToOperator`——前两者经
      `validate_transition()`，第三者**只**经 `validate_operator_resolution()`；② 帧必须说 `Rejected`、成交与交易所订单号为 0，
      且品种、方向、价格、数量、模式与 Intent 帧一致；③ `detail_code` 是 ABSENT 的形状（种类 1，第 4 至 9 位全置位，
      保留位为 0，负数无效）——置位只是声明，读者核实不了，保证在协议与工具；④ 它是该订单号的**最后一帧**（之后任何帧，
      同状态重复的 `Rejected` 也算，都是 `Corrupt`）；⑤ 只在 v6 帧里合法。本片补的两条：订单先前出现过交易所订单号或成交的，
      不得被结清；事件 22 永远不能是一个订单号的首帧（即使它自称 `Intent`）。
    - **版本不回退**：一个存储里帧版本单调不减，v5 帧出现在 v6 帧之后是 `Corrupt`（存储可以从 v6 起头）。写者随存储尖端走：
      `write_version_` 只由恢复扫描赋值一次（取见到的最高版本），所以今天所有存储仍写 v5、一字节不变；而操作员工具写下第一个
      v6 帧之后，交易进程接着写的也是 v6——否则下次启动就会撞上“v6 之后的 v5”，把整本日志判 `Corrupt`。`append_durable()`
      遇到写版本里非法的事件（v5 存储上的事件 22）围栏，且不写任何字节。
    - **产物**：被结清的订单是终态（`Rejected`）——不进 `recovered_checkpoints()`、不算孤儿、不进在途表、`StartupRecovery` 不再
      等它；`recovered_operator_resolved()` 按日志顺序列出它们（订单号、品种、方向、数量、帧序号），给切片 R4 的迟到成交告警用（R4 已落地，见 “D5 切片 R4”）。
      这个表必须**完整**才有用（被错误结清的挂单可能几周后才成交），所以满额（`kMaxOperatorResolved`）是失败关闭的：交易进程
      `CapacityExceeded`。
    - **`OperatorOpen`**：只给离线工具（切片 R3）。同一次扫描，但三个界（未决订单 `kMaxInFlight`、Intent 孤儿预算、操作员结清表）
      改为计数而不是失败，接收器保持可用——否则最需要操作员的存储（未决订单超过 64 笔）恰恰写不进去那一帧；
      `recovery_overflow()` 说明列表没装下什么。`Corrupt` 与 `IoError` 照旧围栏。每个界都写成“不是 `OperatorOpen` 就严格”，
      枚举的越界值不会变成宽松。交易进程**不得**用这个模式。
    - **守卫**（`test_operator_resolution_guard.cpp`，读源码）：事件 22 只被定义处、编解码和读者提及（逐文件钉次数）；除 sink
      头文件外没有任何源文件出现 `OperatorOpen`；`validate_operator_resolution()` 只有读者调用；`write_version_` 全库只赋值一次，
      `encode_order_event_frame()` 全库只有一个生产调用且以 `write_version_` 为版本。控制面仍是 `kFrameFormatVersion`。
      `validate_transition()` 对 `EscalatedToOperator` 出发的每条边仍是 `AlreadyTerminal`（`test_order_lifecycle.cpp`）。
      导出器（`durable_audit_export.hpp`）同读 v5/v6、同样拒绝版本回退，清单报告最高版本和首个 v6 帧序号。
      `kFrameFormatVersionV6` 只用于编解码、sink 和导出器的只读核验。
    - **仍未覆盖**：写事件 22 的一方（切片 R3 的离线工具）；证据原语（R2，已落地，见下一条）；迟到成交告警（R4）；环境与账户绑定
      （R5，生产启用的前置）；NotSent 的状态与事件（`docs/NOTSENT_CLOSURE_DESIGN.md` S2/S3，**已落地**，见下面的 “Q23 切片 S2/S3” 条目：在同一个 v6 里追加了事件 23 与状态 12）；迁移（没有真实
      日志之前不需要）。

  - **[D5 切片 R2 已落地：证据原语——栅栏算术、查询结果分类、`allOrders` 窗口、结论函数]**（`docs/OPERATOR_RESOLUTION_DESIGN.md` §5、
    §6、§10；Owner 2026-10-25 “开始”，“合并”；Tier B；PR #205，合并提交 99d8cb4）：离线工具（切片 R3）判断“交易所没有这个订单，也永远不会有”所需的全部**决策**，做成只吃
    普通值的纯函数，每一条拒绝都能用表格用例钉住；**没有任何生产代码调用它们**（工具是 R3），对账路径不变——`query_order()` 仍把一切
    不是正向匹配的答案折叠成 `Inconclusive`。
    - **两个头文件**：`operator_resolution_evidence.hpp` 是决策（不分配、不解析 JSON、不抛异常，`#include` 清单固定）；
      `operator_resolution_response.hpp` 是全库唯一解析交易所 JSON 的地方（simdjson 的 DOM，整份文档校验，会分配，只给离线工具）。
      两者都不被任何生产头文件包含（响应头包含决策头除外）。
    - **时间与栅栏**（设计 §5.2、O4）：`ExchangeMs` 是交易所时间的强类型；落在 `kMinPlausibleExchangeMs` 至 `kMaxPlausibleExchangeMs`
      （2020-01-01 至 2100-01-01）之外的读数是垃圾，永远满足不了栅栏——解析失败而默认成 0 的 serverTime 若被当作锁基准，“读 − 锁”会大到
      凭空通过。`FenceParams` 的默认值同时是下限：`recv_window_ms` = `clock_skew_ms` = 60 s、`margin_ms` = 30 s、`read_lag_ms` = 120 s，
      只许调大（上限 1 小时），合计 `kDefaultEvidenceWaitMs` = 4.5 分钟。证据读最早在“锁基准 + W + B + 余量 + L”，`FenceVerdict`
      的边界精确到毫秒；读在锁之前、时间不合理、参数越界各有各的判定；全部运算 checked，不回绕。
    - **点查分类**（`classify_point_query()`）：只有“HTTP 400 且错误体 `code` 恰为 -2013”是 `PointQueryVerdict::NoSuchOrder`——状态是
      声明的一部分（真实表现由 R6 的 Testnet 演练测量）。`-2026` 是**另一个码**（`Archived`），意思是订单存在过；带 orderId 的成功响应
      是 `OrderExists`；其它整数错误码是 `OtherError`；其余（非 JSON、截断、重复键、类型不对、尾部垃圾、BOM、坏 UTF-8、超过
      `kMaxEvidenceBodyBytes`、状态不对）一律 `Unusable`。每个证据枚举的零值都是“没有证据”（`Unusable`、`Malformed`、
      `NotEvaluated`、`Unset`），没填的判定永远不算数。
    - **列表分类**（`scan_orders_array()`、`classify_all_orders_page()`、`classify_open_orders_page()`）：每个元素必须是带唯一字符串
      clientOrderId 的对象，否则整页不可用；订单号按 JSON 反转义后的整串相等匹配，不看前缀；`allOrders` 还要求每个元素的 symbol 等于
      请求的品种（错品种的页什么也证明不了）；满 `kAllOrdersPageLimit`（1000）条的页是 `PossiblyTruncated`——官方文档没有任何截断
      标记，只能靠条数；只有 HTTP 200 算数。
    - **`allOrders` 窗口**（`plan_all_orders_windows()`）：每页不超过 `kAllOrdersMaxSpanMs`（24 小时少 1 秒）、至多 `kAllOrdersMaxPages`
      （14）页，首尾相接（下一页起点 = 上一页终点，无论交易所把终点算开区间还是闭区间都不留缝）；要多于 14 页就拒绝，交给操作员。
      区间（`all_orders_range()`）从**较早的**锚点往前 2W 起，到证据读基准止；锚点是发送开始那一帧的服务器校正时间，以及客户端订单号里的
      时间戳（`client_order_id_timestamp()` 按 `make_client_order_id()` 的语法严格解析）。设计写的是“优先帧时间，否则订单号”，取最小值
      只会更早：更多页，绝不留缝。
    - **结论**（`conclude_absent()`）：只有持有锁、栅栏与读延迟已过、点查说无此单、`allOrders` 的每一页都 `Clear`（页数与由同样输入
      重新算出的计划一一对应，工具递不进一个更短的区间）、`openOrders` 也 `Clear`、操作员已确认，才给出 `AbsentConclusionStatus::Absent`
      和帧的 `detail_code`；第一个不满足的条件按协议顺序报告。造 `detail_code` 的 `make_absent_detail_code()` 只被它调用。
    - **守卫**（`test_operator_resolution_guard.cpp`，读源码）：两个证据头文件不被任何生产文件包含（响应头包含决策头除外）；决策头的
      `#include` 清单固定、不出现任何分配 / 抛异常 / 容器 / JSON 的名字；`make_absent_detail_code()` 只在 `conclude_absent()` 里被调用；
      六个声明位只出现在帧头与决策头。
    - **仍未覆盖**：发请求、读 `serverTime`、取锁、确认输入、写帧的工具（切片 R3）；迟到成交告警（R4）；环境与账户绑定（R5，生产启用的
      前置）；`-2013` 的状态码与读延迟 L 的真实表现（R6，Testnet 演练）；发送开始那一帧的服务器校正时间怎样从日志里取出来——检查点里的
      `unknown_since_utc_ms` 对 `Ambiguous` 订单是 Ambiguous 那一帧的时间，不是发送开始的时间，R3 要么自己扫日志，要么加一个只在内存里的
      字段（订单号里的时间戳在此之前兜底，且因为取最小值，不会因此出错）。

  - **[D5 切片 R3-0 已落地：工具的持久层数据源——检查点的两个事实、共享规则、写者 `append_operator_resolution()`、品种名折叠]**
    （`docs/OPERATOR_RESOLUTION_DESIGN.md` §6、§10；Owner 2026-10-26 “开始，按这个切法做R3-0”；Tier B；PR #207，合并提交 f7b964c）：离线工具（切片 R3a / R3b）要问交易所
    “这个订单存在吗”，持久层得先给出三样东西——订单的模式与发送开始时间、写闭合帧的唯一入口、`symbol_id` 对应的交易所品种名。本片只补这三样：
    **没有任何生产代码调用写者**（工具是 R3a），没有改任何帧格式，没有改控制面日志的格式或追加路径。
    - **检查点的两个事实**（`OrderRecoveryCheckpoint`，`durable_control_plane.hpp`；只在内存里，是恢复扫描本来就持有、之前被丢掉的数据）：
      `mode`（Intent 帧的模式；默认 `DryRun` = 被拒绝，没填的检查点永远不会被结清）与 `send_started_utc_ms`（第一个让订单进入 `Submitting` 的帧的服务器校正时间，
      0 = 没有可信的时间；之后重复的 `Submitting` 帧、没有时间的首帧之后补上时间的重复帧、`Ambiguous` 帧都不会移动它）。`unknown_since_utc_ms` 不变——
      对 `Ambiguous` 订单它仍是 Ambiguous 帧的时间，所以发送开始时间要单独存（这是 R2 “仍未覆盖”里留给 R3 的那个缺口）。
    - **共享规则**（`operator_resolution_rules.hpp`，L1 纯逻辑）：`check_resolution()` 是 R1 写进恢复扫描的设计 §7.2 规则 1 至 3 与 6，原样搬出：
      读者（`DurableAuditSink::accepts_operator_resolution()`）与写者的预检是**同一个函数**，所以写者放行的帧下次启动一定接受，不会把整本日志变成 `Corrupt`。
      返回 `ResolutionCheck`——第一条被打破的规则；零值 `NotChecked` 不是通过。
    - **写者**（`DurableAuditSink::append_operator_resolution()`）：`OrderOperatorResolved` 进入日志的唯一方法，也是一个存储得到第一个 v6 帧的唯一方法。
      只在 `AuditSinkOpenMode::OperatorOpen` 的接收器上有用；只收事件 22；只收 `recovered_checkpoints()` 里的订单（最终态订单、Intent 孤儿、不认识的订单号、
      `OperatorOpen` 扫描里超出检查点容量的订单都不在里面）；只收 `Live` 订单（`DryRun` 订单没到过交易所——这一条只有写者拒绝，读者不需要）；一个会话里每个订单
      一次；再用 `check_resolution()` 对着检查点核对；存储里已结清的订单数（恢复读到的加上本会话已确认的）达到 `kMaxOperatorResolved` 时再拒绝一个
      （`ResolvedTableFull`）——读者的另一条规则是交易进程打不开结清表超限的存储，写者不能把存储推到那一步，而且一旦到了就没有回头路。**每一条拒绝都发生在碰日志之前**：不写字节、不围栏、写版本不动、`recovered_checkpoints()` 不被编辑——
      只有追加本身能围栏（与 `append_durable()` 一样）。成功 = 帧已持久且确认：`write_format_version()` 变成 6（存储的尖端现在是 v6，版本不回退规则要求之后
      的一切都是 v6），该订单在 `operator_resolved_this_session()` 里标记为已结清。结果 `OperatorResolutionAppend{status, check, append}`：
      `OperatorAppendStatus` 的零值是 `NotAttempted`，`AuditAppendResult` 默认是 `Failed`——没填的结果不是成功。
    - **版本的写入点**：`write_version_` 全库只赋值两次——恢复扫描一次，操作员帧被确认之后一次。`append_durable()` 与写者共用 `append_impl(rec, now_ms, version)`；
      `encode_order_event_frame()` 仍只有一个生产调用点，版本参数就是 `version`。
    - **品种名**（`ControlPlaneLogSink::recovered_symbol_name()`、`recovered_snapshot_count()`）：审计日志只记 `symbol_id`，交易所品种名只存在于控制面日志持久化的
      符号注册表快照里，按**位置**给出（`SymbolRegistry::refresh_from_exchange_info()`：第 i 个就是 `symbol_id == i`）。恢复扫描把每个快照折叠进每个 id 的名字表：
      名字必须是 `[A-Z0-9]{1,19}` 且在 20 字节字段内以 NUL 结尾（解码器逐字节拷贝，什么都不检查）；**每个**提到这个 id 的快照都给同一个名字才是 `Known`；两个快照不一致、
      或有一个名字不是品种，就是 `Conflict`，而且是永久的——之后某个快照改回原名也不恢复。没有快照提到的 id、`kMaxSymbols` 及之后的 id、以及恢复没有得到
      `Clean` / `Recovered` 的日志（哪怕坏帧之前的快照已经折叠过）一律 `Unknown`；撕裂的尾部不被折叠。较短的快照对它没列出的 id 什么也不说（那些订单是在更早的快照下
      下的，那个快照命名了它们）。只读；20 个出参的 `recover_control_plane()` 没动。R3b-3 起 `Known` 还带第一个给出名字的快照帧的墙钟时间 `named_since_ms`，工具用它拒绝不早于订单的名字（见 “D5 切片 R3b-3”）。
    - **守卫**（`test_operator_resolution_guard.cpp`，读源码）：`validate_operator_resolution()` 只在 `check_resolution()` 里被调用；`check_resolution()` 全库只有读者与写者
      两个调用（各在自己的函数体里一次）；`append_operator_resolution()` 没有生产调用方；`write_version_` 恰好两次赋值（一次在恢复扫描，一次在写者里、在 `acked()` 之后）；
      `encode_order_event_frame()` 的唯一生产调用以 `version` 为版本；`append_impl()` 两个调用，一个传 `write_version_`、一个传 `kFrameFormatVersionV6`。
    - **仍未覆盖**：工具本身——请求、确认输入、证据附件、取锁、真实传输（切片 R3a / R3b）；迟到成交告警（R4）；环境与账户绑定（R5）；**审计日志与控制面日志之间没有绑定**
      （与蓝图 L-48 同类）：换掉控制面日志文件，旧订单的 `symbol_id` 可能被新快照命名成另一个品种而仍是 `Known`——所以 R3a 的确认短语必须把品种名亮给操作员；
      `OperatorOpen` 扫描里超出 `kMaxInFlight` 的未决订单本次会话不可结清（`recovery_overflow().checkpoints` 给出数量；先结清列出的，数量降到容量以内后交易进程才能再打开）。

  - **[D5 切片 R3a 已落地：离线工具的流程——端口、确认短语与读行器、证据文件、`resolve_order()`]**
    （`docs/OPERATOR_RESOLUTION_DESIGN.md` §6、§10；Owner 2026-10-27 “同意，开始R3a”，对 PR #210 说“合并”；Tier B；PR #210，合并提交 7b66a62）：设计 §6 的操作员步骤现在是代码，跑在四个**注入的端口**上
    （交易所读、睡眠、控制台、证据存储），对着回环假交易所证明整条流程（含**落后于真实状态的读**、错误码、翻页）；**没有真实传输、没有命令行、没有任何密钥处理**（R3b）。
    四个新头文件只有工具会包含，生产代码里没有任何一方包含它们（守卫钉住）。
    - **端口**（`operator_resolution_ports.hpp`，只有接口）：`ExchangeReadPort`（`server_time()` / `query_order()` / `all_orders()` / `open_orders()` / `account_summary()`，
      全是只读 GET；答案是交易所的原样 `HttpRead{transport_ok, http_status, body}`，零值不是答案，传输没完成就是 `transport_ok == false` 而不是空的 200）、`SleepPort`、
      `ConsolePort`（`write_line()` / `read_line(timeout)`）、`EvidenceStorePort`（`store(stem, contents)`）。真实实现必须守的几条写在头文件注释里：只读密钥；密钥与签名留在实现内部
      （所以进不了证据文件）；不加工交易所的答案。
    - **确认短语**（`operator_resolution_confirmation.hpp`，L1，不分配）：`ABSENT <订单号> <品种> <环境> <账户 UID> <证据 SHA-256 的前 8 位十六进制>`，逐字节一致才算
      （不 trim、不折叠大小写，多一个空格都是 `WrongPhrase`）。各字段先过文法——订单号 ≤ 36 字符 `[A-Za-z0-9._:/-]`、品种 `[A-Z0-9]{1,19}`、环境 `TESTNET` / `PRODUCTION`（越界值没有名字）、
      UID ≠ 0、摘要 64 位小写十六进制——任何一项不合文法，短语就无效（`InvalidPhrase`），不存在能确认它的输入。**设计 §6 要的是订单号、结论、环境名与摘要前 8 位；这里多绑了两样**，
      因为日志给不了它们：**品种名**（审计日志只记 `symbol_id`，名字来自控制面日志，二者互不绑定，蓝图 L-50——亮出名字才让操作员看到工具要问交易所什么）与**账户 UID**（没有任何存储记录
      订单发往哪个账户，`fetch_account()` 又丢掉了 UID，蓝图 L-48——工具验不了，只能让操作员说出来并写进证据文件）。最长的有效短语 104 字节、缓冲区 192 字节，由 `static_assert`
      （`kLongestPhraseBytes`）钉住，所以 “短语放不下” 不是任何被接受的输入会遇到的情形。
    - **读行器**（`OperatorLineReader`）：新写的一次性读行器——现有 `OperatorInputResult` 只有 7 字节（它只收 `CONFIRM`），OperatorConfirmationGate 是下单门，都装不下短语。
      **循环是复制而不是模板化**，为的是不碰下单确认这条在用的路径；字节来源（`OperatorTimedRead`）与原生标准输入适配器照用。CR 或 LF 结束一行；超过 192 字节的行读到行尾丢掉并返回 `TooLong`
      （尾巴不会变成之后某个回答的开头）；超时 / 输入结束 / I/O 错误不留线程；一个实例只读一次（第二次是 `AlreadyRead`）；超过 5 分钟的超时是无效输入。
      `judge_confirmation()` 给出 `Confirmed` / `WrongPhrase` / `NoLine` / `InvalidPhrase`，零值 `NotAsked` 不是确认。
    - **证据文件**（`operator_resolution_bundle.hpp`）：一个**确定**的 JSON 文档（固定键序、只有整数、没有本地化、没有时钟——同样的证据永远同样的摘要）：格式名 `hy-operator-evidence/1`、
      工具版本、订单号、品种、环境、操作员声明的 UID、栅栏四个参数、**每一次 `serverTime` 读数**（`lock` / `wait` / `read`）、两个基准时间、帧锚点（可能是 `null`）、`allOrders` 区间、
      账户摘要（仅展示，不是证据）、三类分类结论，以及**每个请求的参数和交易所的原始答案**（HTTP 状态与正文，原样）。正文按字节放进 JSON 字符串：可见 ASCII 照旧、JSON 要求的转义照做、
      其余一切字节（控制字符、DEL、≥ 0x80）写成 `\u00XX`——恒为合法 JSON，读者把每个码点 0..255 当一个字节就拿回原文，所以一个有敌意或损坏的正文既破坏不了文档也不会被它改动。
      API 密钥与签名工具根本看不到（端口持有），不可能进文件。帧的 `detail_msg` = `op=<标签>;ev=<摘要前 32 位>`，标签 1–24 字符 `[A-Za-z0-9._-]`（`;` 与 `=` 不在内，63 字符放得下）。
    - **会话**（`begin_operator_session()`）：栅栏的基准 `lock_ref` 是取锁之后的**第一次** `serverTime`（设计 §5.2）；它属于锁，不属于订单，所以一个会话可以结清多个订单，只有第一个要等。
      接收器必须已打开、未围栏、是 `OperatorOpen`（以 `OperatorOpen` 打开存储本身就是取锁）；栅栏参数过 `validate_fence_params()`；读数要合理。`list_unresolved_orders()` 是设计 §6 第 3 步的清单：
      状态、模式、品种（以及名字状态）、方向、价格 / 数量、发送开始时间、本工具能否结清（`check_order_resolvable()` 的结果）与本会话是否已结清。
    - **`resolve_order()`**（`ResolveStatus` 20 个值，零值 `NotRun` 不是成功）按这个顺序；**第 7 步之前任何日志都没有被写过，任何一个拒绝都让两份日志逐字节不变**：
      0. 请求与会话（`SessionNotReady`、`BadRequest`：环境名、UID ≠ 0、订单号文法、标签文法、超时 > 0）；
      1. **不需要交易所就知道的拒绝，没有流量、没有等待**：接收器可用（`AuditNotUsable`）、订单在检查点里（`NoSuchUnresolvedOrder`）、本会话没结清过（`AlreadyResolvedThisSession`）、不是 `DryRun`
         （`DryRunOrder`）、共享规则的**订单一半**（`NotResolvable`）、结清表有位置（`TableFull`）、品种名 `Known` 且合文法（`SymbolNameNotKnown`）；
      2. **栅栏**：`earliest = lock_ref + W + B + 余量 + L`（默认 60 + 60 + 30 + 120 = 270 s，只许调大，上限 1 小时），**用交易所时钟数**，本地时钟只决定睡多久。等待之前先用 `earliest` 当读时间把
         `allOrders` 区间与窗口计划算一遍：没有锚点、或要超过 14 个窗口的，当场拒绝（`NoUsableRange`），不白等 4.5 分钟（等待期间区间继续变长，真正读时会再算一遍，仍超限则在**等待之后、第一个证据请求之前**拒绝）。
         然后循环：读 `serverTime`（没有、不合理或倒退 → `ServerTimeUnavailable`），`check_evidence_read()` 满足就出循环，否则睡 `min(剩余 + 250 ms, 30 s)`；本地睡眠总量超过 “栅栏跨度 + 120 s”
         → `FenceWaitTimedOut`（交易所时钟必须跟得上，不跟就拒绝，不猜）。`+ 250 ms` 的垫子来自一个真实的缺陷：时钟略慢时，剩余时间每次睡后按固定比例缩小，用整数毫秒最终停在 “睡了但挪不动”，
         等待在最后一毫秒上空转到超时（流程测试里慢时钟用例发现的）；多睡 250 ms 无害；
      3. **证据**：点查询、计划里的每个 `allOrders` 窗口、`openOrders`——都在满足栅栏的那次读数**之后**；任何一次传输失败 → `EvidenceReadFailed`；账户摘要仅供展示；
      4. 先**不带**操作员的话问一次 `conclude_absent()`，**无论结论如何都先建证据文件并存下来**——拒绝也留证据；
      5. 结论不是 “只差确认” → 打印原因与各项分类，**不问任何人**（`EvidenceNotAbsent`）；证据存不下来 → `EvidenceStoreFailed`，也不问（没有证据文件就没有确认）；
      6. 展示摘要（订单字段、日志里的状态与发送开始时间、环境与 UID “由您声明、本工具未验证”、交易所时钟与等待时间、各查询结果、账户摘要、**A-D5-1 至 A-D5-4 四条工具查不了的假设**与
         “到交易所自己的订单与成交历史里看过”、证据文件名与 SHA-256），给出短语，读一行（默认 5 分钟）；
      7. 带着确认再问一次 `conclude_absent()`；再读一次 `serverTime` 作为帧时间；**帧由检查点和结论构造**（模式、`symbol_id`、价格、数量、方向来自检查点，`resulting_state = Rejected`，
         `detail_code` 是 `conclude_absent()` 给的位；操作员键入的内容里只有标签进了帧），交给 `append_operator_resolution()`，它再用读者自己的规则预检一遍。
    - **共享规则的小重构**（行为不变，裁决顺序由测试钉住）：`target_of(const OrderRecoveryCheckpoint&)` 从接收器的私有函数搬进规则头；规则头新增 `check_order_resolvable()`（规则 1 与 6，只看订单）与
      `check_frame()`（规则 2 与 3），`check_resolution()` 先后调用二者——工具要在等待之前就说清楚订单为什么不能结清；接收器新增 `operator_resolved_table_has_room()`（写者与工具共用）。
    - **守卫**（`test_operator_resolution_guard.cpp`，读源码）新增：四个工具头只被工具包含（确认头只被端口 / 证据文件 / 流程头包含），其余生产代码都不包含；`OperatorOpen` 只有接收器头与流程头
      （流程头两次，且只比较、不构造接收器）；`append_operator_resolution()` 只有接收器头（定义）与流程头（一次调用，参数恰为 `rec` 与 `append_ref->count()`，即刚读到的交易所时间）；
      `check_order_resolvable()` 在流程头里先于第一次交易所请求与第一次睡眠被问到，`check_frame()` 只有规则头自己调用；帧由检查点与结论构成（`conclude_absent()` 恰两次、`rec.detail_code` 只赋值一次且来自
      `fin`、`in.operator_confirmed` 只在 `ConfirmationVerdict::Confirmed` 之后变真、流程头不出现 `make_absent_detail_code` / `kAbsentRequiredBits`）；确认头的 `#include` 清单固定、不出现任何
      分配 / 容器 / 异常的名字（`= delete` 只有读行器的两个）。
    - **验证**：新增 test_operator_resolution_confirmation（22）、test_operator_resolution_bundle（9）、test_operator_resolution_flow（51；对着真实的审计日志与控制面日志临时文件、会按订单状态与可见时间返回答案的回环假交易所、
      会前进的假时钟、可编排的控制台与证据存储）；守卫 15 → 19。MSVC 全量（`/W4 /WX`）3033 个用例 3032 通过、1 个既有跳过、0 失败；GCC-14 `none` 3042/3042；ASan+UBSan 在 11 个触及目标上 359 个用例零报告。
      **变异检查**：341 个变异（流程头 152、确认头 93、证据文件头 78、规则头 11、接收器 7）= 330 杀死 + 11 等价；其中 329 个被各自头文件的专用测试杀死（CF49 是被头文件自己的 `static_assert` 在编译期杀死的），1 个（BD45，判决名 `Listed`）要靠流程测试。
      首轮发现并用测试关闭的真实缺口：已围栏 / 已关闭的接收器（会话与 `resolve_order()` 各一处）、列表的字段、确认文法的字符边界（改成 256 个字节值对照字面清单）、读行器对 “截止后才到的换行” 的处理、证据文件的头字段与逐字节格式
      （整份文档逐字节对照、转义逐字节对照、四个栅栏参数用互不相同的值）、屏幕上给操作员看的内容与拒绝原因、`AppendFailed` 与 `AppendRefused` 的映射、帧时间必须在确认之后重新读取、写者必须用**该订单自己**的检查点（多个订单字段互不相同才分得出）、
      证据文件名的消毒、默认 5 分钟的确认等待、结论必须用会话自己的栅栏参数、等待提示向上取整。三处冗余被删除而不是记成等价：循环里重复的 `is_plausible`（`check_evidence_read()` 已经拒绝并给出 `ImplausibleTime`）、等待之后重复的区间检查
      （计划检查已覆盖）、以及一个把剩余秒数多报 1 的取整错误（`remaining / 1000 + 1`）。11 个等价变异：LS07、RS14、RS15（名字查询对非 `Known` 的订单本来就是空串，且 `Known` 蕴含文法）、RS92（短语的各字段在此之前都已校验，不可能无效）、
      RS97（`conclude_absent()` 是纯函数，第二次只差操作员的话）、CF50（缓冲区的任意上界；下界 104 由 `static_assert` 钉住）、CF68（同一个 `static_assert` 使缓冲区溢出不可达）、CF75 / CF78 / CF79（与现有 OperatorInputReader 逐字一致的截止时间防御分支，
      输出等价且没有时钟注入点无法确定性触发）、CF93（`size` 永远不超过缓冲区）。
    - **仍未覆盖**：真实传输、命令行、KEK / 密钥来源、`PrivateRestEndpoint` / ResponseKind / 许可 / 配速 / 冻结守卫的新项（R3b）；迟到成交告警（R4）；环境与账户绑定（R5，生产启用的前置）；
      `-2013` 的真实状态码与读延迟 L（R6，Testnet 演练——回环假交易所只证明**过程**，不证明交易所的行为）。**账户 UID 与环境只是操作员的声明**，工具验不了（L-48）；**品种名与审计日志之间没有绑定**
      （L-50），所以短语把品种名亮给操作员、假设 A-D5-4 要他自己核对。确认的等待最长 5 分钟，期间已读的证据不会更新——持锁时旧进程已停是 A-D5-1，由操作员保证，工具查不了。

  - **[D5 切片 R3b-1 已落地：离线工具的真实交易所读——客户端的原样回传 GET、`BinanceExchangeReadPort`、账户 UID 核对]**
    （`docs/OPERATOR_RESOLUTION_DESIGN.md` §6、§10；Owner 2026-10-29 “开始R3b-1，按推荐”，对 PR #212 说“合并”；Tier B；PR #212，合并提交 f06a3a2）：R3a 四个端口里的**交易所读**现在有了真实实现，走已有的认证 REST 客户端；
    **仍然没有命令行、没有 KEK / 密钥来源、没有证据目录与终端适配器**（R3b-2）；测试里只有回环 TLS 夹具与合成凭据，**没有任何真实流量，也没有 Testnet 流量**。
    - **缺口与做法**：客户端交易路径的 `fetch_signed_body_coro()` 把 200 以外的一切状态折成 HttpStatus 并扔掉正文，而工具唯一的 “订单不存在” 证据就是 HTTP 400 的正文 `{"code":-2013}`；
      SignedJson 的 256 KiB 上限也装不下一页 `allOrders`（最多 1000 个订单，约 0.6 MB）。所以新增**一条并行的协程** `fetch_signed_raw_coro()`：只能 GET（动词不是参数），**任何**状态都连同正文原样返回；
      其余与孪生者一样严——许可的主机与响应上限、预算许可、逐阶段超时、用后关闭连接、异常折成当时的阶段（超出上限是 Read 失败，不是被截断的答案）。**交易路径的三条协程、`PrivateRestEndpoint`、`query_order()`、
      `fetch_account()` 一个字没动**（唯一被删的一行是 `sync_clock()` 的函数头，函数体原样搬进私有的 `sync_clock_impl()`）。
    - **客户端新方法**（都是 `noexcept`；只在交易所真的回答时才给 `out` 赋值——任何 HTTP 状态都是回答，只有传输会失败）：`fetch_order_raw()`（`/api/v3/order`，权重 4）、`fetch_all_orders_raw()`
      （`/api/v3/allOrders` 的一页，`limit` 1..1000，权重 20）、`fetch_open_orders_raw()`（`/api/v3/openOrders` 不带品种，权重 80）、`fetch_account_raw()`（`/api/v3/account?omitZeroBalances=true`，权重 20）、
      `read_server_time()`（与 `sync_clock()` 同一次往返、同样发布时钟快照与同样的拒绝，并把交易所的 `serverTime` 交出来）。共用私有的 `signed_get_raw()`，顺序与兄弟方法一致：入口守卫 → 许可
      → 时钟门（`ClockNotFresh`：不签名不发送）→ 预算（在时钟门之后：过期的时钟不烧预算）→ 签名 → 网络；本地拒绝一律不发送、不赋值。`PrivateRestEndpoint` 是 L4 spec 的转录、封闭的，
      **没有 `allOrders` / `openOrders` 的槽位**，所以这两个用显式权重（20、80，Binance 文档的 IP 权重），与曾经的 listenKey 调用（M5b-2 已退役）同型；都记在 Reconciliation 车道。
    - **ResponseKind 新档 OrderList = 1 MiB**（`allOrders` 的一页与 `openOrders`；等于默认策略上限，`static_assert` 钉住不超过它）；点查询与账户仍用 SignedJson（256 KiB）——两档的接线由测试钉住（300 KiB 的答案：
      页可以、点查询与账户不行）。
    - **传输头**（`operator_resolution_transport.hpp`，仅离线工具）：`BinanceExchangeReadPort`（实现 `ExchangeReadPort` 的五个读）、`RealSleeper`、`summarize_account()`。端口多做四件事：
      (1) **原样**：任何状态连同正文；没完成的请求是 `transport_ok == false`，**绝不是空的 200**；
      (2) **配速**：相邻两个请求之间固定隔 `kDefaultRequestSpacing`（500 ms），经注入的 `SleepPort` 睡（第一个请求之前不睡；客户端本地拒绝的请求没有到网络，不算数）；
      (3) **限流闩**：回答是 429 / 418 / 403 就把回答原样交出，**此后什么也不再发**（每个读都失败为 “未完成”，`halted()` 为真）——再追着一个刚说过停的交易所发请求，就是 429 变 418 的路；
      (4) **一次时钟刷新**：客户端说 `ClockNotFresh`（快照 5 分钟过期）时读一次 `serverTime`（这本身就发布快照），把同一个请求重发**一次**；此前什么都没签、没发。其它任何失败**不重发**。
    - **账户 UID 核对（改了 R3a 的端口与流程）**：R3a 的 `account_summary()`（自由文本）换成 `account()`，返回 `AccountView{summary, uid}`。`resolve_order()` 在**所有无需流量的拒绝与区间预检之后、第一次等待与第一个证据请求之前**
      问**一次**账户：交易所没说出 UID（请求失败，或答案里不是恰好一个正整数 `uid`）→ `ResolveStatus::AccountUnverified`（20）；说出的与操作员声明的不同 → `AccountUidMismatch`（21，
      `OperatorResolutionOutcome::exchange_account_uid` 带回交易所说的）。两种都**不写任何东西、不问任何人**（两份日志逐字节不变）。证据文件新增 `account_uid_reported`（与 `account_uid_claimed` 并排；
      格式名 `hy-operator-evidence/1` 不变——还没有任何真实文件）；确认页的文字从 “未验证” 改为 “由您声明；交易所对这把 API 密钥报告的相同”。**这验证的是 “操作员说的 UID 就是这把密钥读到的账户”，
      不是 “订单是从这个账户发出的”**——日志里仍没有记录订单发往哪个账户（L-48，R5）。
    - **`summarize_account()`**（纯函数）：UID 必须是**恰好一个**正整数成员 `uid`（重复键、浮点、负数、字符串、0、超出 64 位一律没有 UID）；摘要行**只由解析出的字段组装**——账户类型、权限、前 8 个余额的 free / locked，
      名字只留 `[A-Za-z0-9._-]`、其余每字节一个 `?`、最多 16 字符，金额只认 “数字加至多一个内部小数点、≤ 24 字符”，整行 ≤ 640 字符，永远是可打印 ASCII 的单行（对 0..255 的每个码点验证过）。
    - **守卫**：冻结守卫的连接钉子 3 → 4（async_resolve / async_connect 各 4）、签名点与时钟令牌点 3 → 4，并新增：原始协程只命名 verb::get、签名里没有动词参数、不比较 http::status::ok；
      协程只有一个调用者（`signed_get_raw()`，恰五处命名）。操作员守卫新增：传输头不被任何生产文件包含；五个原始读只被客户端（定义）与传输头（各一次调用）命名；传输头不命名任何下单 / listenKey /
      exchangeInfo / HTTP 动词；流程里账户先于第一次等待与第一个证据请求、两个拒绝先于第一次睡眠、端口里没有自由文本的账户摘要了。
    - **验证**：新增 test_binance_private_rest_raw（32；对着可编排的回环 TLS 夹具：任何状态与正文逐字节回传、请求形状与签名按 HMAC 重算核对、百分号编码、预算边界——每个读恰好差 1 权重被拒、恰好够用一次、再要就拒且不发送、体积上限的两侧边界与 OrderList / SignedJson 两档的接线、静默 / 截断 / 断连 / 拒绝连接 / 握手超时 / 不被信任的证书 / 主机名不符 / 响应头超限、`read_server_time()` 的失败不改输出）、test_operator_resolution_transport（36；`summarize_account()` 的表驱动与对 0..255 每个码点的可打印 ASCII 验证、端口的配速 / 闩 / 时钟刷新 / 不重发、整个 `resolve_order()` 对着真实 TLS 的五条路径）、流程测试 51 → 58、守卫 19 → 24、冻结守卫 +3。
      MSVC 全量（`/W4 /WX`）构建零警告零错误；全量 ctest 3119 个用例：3117 通过（含 1 个既有跳过）、2 个既有禁用、0 失败。WSL2 GCC-14 `none` 全量 3125 通过、0 失败（相对 R3a 合并时恰好多 83 项）；ASan+UBSan 在 12 个触及目标上共 489 个用例（64 + 24 + 19 + 9 + 58 + 24 + 24 + 32 + 20 + 32 + 36 + 147）零报告。
      **变异检查**：208 个变异（传输头 118、客户端原始读 68、流程 15、证据文件 4、响应上限 3）= 196 杀死 + 5 等价 + 7 无法触发的防御分支，0 个无法解释（另有 10 个原写法因 `/WX` 的未使用变量 / 参数告警构建失败，已改写后重跑，不算检出）。其中 FU06 由守卫杀死，RC04（去掉显式的 header_limit）只有冻结守卫的文本钉子能杀——许可的响应头上限与 Beast 的默认上限恰好同为 8 KiB。
      首轮暴露并用测试关闭的真实缺口：失败的时钟刷新不得为不会发生的重发多等一个间隔（TR112）；原始协程的主机名校验（RC14）——我原先的 “换主机证书” 用例因证书链不被信任而失败，没有测到主机名，改为信任签发它的根 CA，只让名字不符；`allOrders` 的 `end` 比 `start` 早 1 ms 必须被拒（RC43）；以及 `RealSleeper` 本身、名字截断长度、各类本地拒绝不算 “已发出” 的计数、`limit` 透传、失败不重发、握手阶段与超时的归属。
      5 个等价变异：TR11、TR12（对 0 或负数 `sleep_for` 本来就立即返回）、TR14（类型错误时值仍为 0，被 “UID 必须为正” 兜住）、TR86（`!transport_ok` 与 `http_status != 200` 互为冗余）、RC16（显式 `close()` 与流析构等价）。7 个无法触发：TR53、RC29、RC62（异常出口，需要 bad_alloc）、TR108、TR111（重试次数已由循环上界限定、刷新不会连续失败两次）、RC09（对回环夹具无法让写阶段失败）、RC30（密钥已绑定时 `key_len == 0` 不可能）。
    - **仍未覆盖**：命令行、KEK / 密钥来源、证据目录与终端适配器（R3b-2）；迟到成交告警（R4）；环境与账户绑定（R5，生产启用的前置）；`-2013` 的真实状态码、读延迟 L 与 **Testnet 的 `/api/v3/account` 是否带 `uid`**
      （R6，Testnet 演练——回环夹具只证明**过程**，不证明交易所的行为；若 Testnet 不带 `uid`，流程会以 `AccountUnverified` 拒绝，那时需要 Owner 决定）。L-50 的附加防线（“发送时间早于第一个命名该 id 的快照” ⇒ `Unknown`）仍未做，留给 R3b-2。

  - **[D5 切片 R3b-2 已落地：离线工具的命令行 `hy_operator_resolve`——参数文法、KEK 与密钥文件、只读专用凭据、终端适配器与证据目录、退出码]**
    （`docs/OPERATOR_RESOLUTION_DESIGN.md` §6、§10；Owner 2026-10-31 “开始R3b-2，按推荐”——三项推荐：专用只读凭据名、`--kek-file`、L-50 的附加防线拆给 R3b-3，对 PR #214 说“合并”；Tier B；PR #214，合并提交 bdaece6）：被困订单第一次有了**可执行的出口**——
    `hy_operator_resolve`（HY_BUILD_DEMO 下构建的一个薄 `main()`，其余在四个头文件里）。**仍然没有任何真实流量**：测试里只有回环 TLS 与合成凭据，我没有对真实交易所或 Testnet 发过一个字节，仓库里也没有任何真实或 Testnet 凭据；
    **第一次真跑是 Owner 自己的动作（R6）**，而且在 R3b-3（L-50 的附加防线）与 R5（环境与账户绑定）之前不应用于生产。
    - **文件，各管一件事**：`operator_resolution_cli.hpp`（参数文法与用法文字，纯函数，不开文件）；`operator_resolution_terminal.hpp`（`StdConsole`、`DirectoryEvidenceStore`）；`operator_resolution_tool.hpp`
      （`run_operator_tool()`、`ToolExit`、`ExchangeProvider`、`ToolEnvironment`——**不含 Boost 与 OpenSSL**：交易所经 `ExchangeProvider` 进来，所以整个工具在默认构建里就能对着假交易所跑）；
      `operator_resolution_real_exchange.hpp`（`RealExchangeProvider`：凭据、限流器、TLS 客户端——四个里唯一要 Boost 与 OpenSSL 的）；`src/hy_operator_resolve.cpp`（`main()`：把进程接到这些头上，
      守卫把整个函数体钉成一段文本）。前三个头的 include 列表由守卫钉成精确列表（加一个 include 要有理由）。
    - **参数文法**（`parse_tool_args()`；只有长选项，`--名 值`，每个至多一次；找不到的选项、缺值、看起来像选项的值、重复、值不合文法一律拒绝；**没有任何有意义的默认值**）：两个模式。`--list`
      列出两份日志里未结清的订单，**不要凭据、不联网**；不带 `--list` 就结清**一个**订单，此时 `--coid`、`--env testnet|production`、`--uid`、`--operator`、`--credentials-file` 全部必填，与 `--list` 混用是拒绝而不是猜。
      两种模式都必填：`--audit-log` / `--control-log`（两份日志的基路径）、`--kek-file` / `--key-file`、`--audit-key-id` / `--control-key-id`。数字只认十进制数字（无符号、无空格、无前导零、不溢出：`--uid 0123` 是笔误，不是数）；
      `--uid` 必须为正；订单号与标签走流程已有的文法；路径非空、至多 4096 字符、不含控制字符；`--audit-log` 与 `--control-log`、`--kek-file` 与 `--key-file`、凭据文件与 KEK 文件、凭据文件与密钥文件
      如果字符串相同就拒绝（工具另在磁盘上检查：不同写法的同一个文件也拒绝）；`--help` 不是错误，先出现的问题先报，失败信息只点选项名、从不回显值。
    - **事件顺序，以及为什么**（`run_operator_tool()`，守卫钉住顺序）：(1) 解析；(2) 磁盘上的 “是不是同一个文件”；(3) 结清模式**先**向 `ExchangeProvider` 要交易所——凭据载入、客户端建好——**此时一份日志也没碰**，所以凭据文件缺了或错了，两份日志逐字节不变、
      从没持过锁；(4) KEK 读进 `KeyRing` 后**立刻擦掉**载入器里的那份；密钥文件载入；两个密钥号都必须在里面——错的 KEK、坏掉或缺的密钥文件、不存在的密钥号都在打开任何日志之前被拒绝；(5) 两份日志必须已经存在
      （sink 的构造会**创建**缺失的日志，打错路径就会 “列出” 一个空库）；结清模式还要求 `--control-log` 就是审计日志目录下的 `control.log`——429/418 冻结只记在那里，见“崩溃恢复 / Freeze 子系统”；(6) 审计日志以 `OperatorOpen` 打开——**这就是独占锁，所以交易进程必须已停**——然后是控制面日志；两者都打开并检查通过之后，**才** `begin_operator_session()`：
      栅栏从锁之后的第一次 `serverTime` 起算，在锁之前的读数是保护不了任何东西的栅栏；(7) `--list` 打印后退出；否则结清一个订单（每次运行一个，下一个再运行一次——幂等）。**任何一步失败都不写任何日志**；流程只在最后那一步写日志，且只写那一帧。
      控制面日志里的冻结在 `--list` 退出之后、会话开始之前恢复；另外写入日志的只有本次运行收到的 429/418 冻结（控制面日志）。
    - **密钥材料与凭据**：KEK 经 `KekLoader` 从 `--kek-file` 读（0600 / 不是符号链接 / 恰好 32 字节 / 锁内存 / 擦除，这些检查对着给定的路径做）；日志密钥来自 `--key-file`（`HYKEYS01` 包裹密钥，`load_audit_key_file()`）加**显式**的密钥号——
      `KeyRing` 不能枚举密钥号，不猜；一个日志只在它被写入时的密钥号下打开，错的密钥号是 `Corrupt`（“未授权的身份替换”）而不是写入。凭据来自 `--credentials-file`（`SecureEnvLoader`：0600、不是符号链接、至多 4096 字节、锁内存），
      **专用只读密钥，名字是工具自己的**：`EnvironmentBinding::operator_testnet()` / `operator_production()` 是各自交易孪生的**副本**（同主机、同 WS 主机、同传输策略，由构造保证），只换两个名字——
      `HENGYUAN_OPERATOR_TESTNET_API_KEY` / `HENGYUAN_OPERATOR_TESTNET_API_SECRET`、`HENGYUAN_OPERATOR_LIVE_API_KEY` / `HENGYUAN_OPERATOR_LIVE_API_SECRET`；载入器的白名单只含所选环境的那两个，
      **所以带着交易密钥名字的文件（或工具的名字旁边多一个任何别的名字）在读到任何一个值之前就被拒绝**，选了另一个环境的名字也是。私有的 `with_credential_env_keys()` 是这类绑定存在的唯一途径，只有这两个工厂调用它（守卫）。
      **路径来自命令行**——`kek_loader.hpp` 与 `env_loader.hpp` 的注释写着它们的路径不来自命令行（编译进去的或调用者决定的常量）。那条规则保护无人值守的进程；这个工具由操作员运行，操作员是它所读一切的信任根，
      载入器对文件本身做的每一项检查对给定的任何路径照做。（前一个离线工具 `durable_audit_log_export` 把 KEK 以十六进制放在命令行上，那会出现在进程列表与 shell 历史里；文件路径不会，所以不沿用。）
    - **终端**（`StdConsole`）：只输出可打印 ASCII，别的字节一律 `?`——流程写的每一行本来就是（账户摘要由解析出的字段组装），这是最后一跳的纵深防御：一个转义序列不能改写操作员终端上看到的东西；每次 `read_line()` 新建一个
      `OperatorLineReader`（一个读行器只是一次读），字节源是原生标准输入适配器；**Windows 控制台里键入的字符不回显**（该适配器读的是按键事件；粘贴可用；POSIX 终端由 tty 回显）——这一点我没有在交互式控制台上验证。
    - **证据目录**（`DirectoryEvidenceStore`）：`<审计日志>.operator-evidence/<订单号>-<读取时刻>.json`；目录不存在就建（一层，POSIX 上仅属主），原位不是目录就失败；**排他创建**（已存在的文件绝不被碰，更不覆盖），写完刷盘，POSIX 上再刷目录项，
      然后才说 “已存储”——流程在这之后才写帧；任何一步失败都不留文件（目录项刷不下去的，已建的文件也删掉）。Windows 上用到的调用没有目录刷新，只做了 `FlushFileBuffers`。文件名 stem 只含 `[A-Za-z0-9._-]`、至多 128 字符，
      路径分隔符、盘符冒号、`..` 进不去。
    - **退出码**：0 = 订单已结清、帧已持久（`--list`、`--help` 也是 0）；2 = 命令行；3 = KEK、密钥文件或密钥号；4 = 日志（缺失、不是存储自己的控制面日志、被锁、围栏、没有干净恢复）；5 = 凭据或交易所客户端；6 = 会话没能开始；7 = 已记录的 429/418 冻结不能靠等待结束或无法判定，或者订单已结清但日志没有记下本次收到的冻结；
      40 + 流程状态（`ResolveStatus`，例如 55 证据没有显示 “无此单”、57 没有确认、59 帧没能追加）；70 = 没有人预料的异常。**除 0 之外的每个码都表示没有写帧，可能的例外只有 7、59 与 70**——用法文字这样写，说明跑 `--list` 看订单是否还在。
    - **限流器与信任库**：客户端接一个与交易 demo 同样配置的 `SpotRateLimitTracker`（6000 权重 / 分钟减 500 的余量；Reconciliation 车道得到剩余的 10% = 550；最坏的一次运行——一次点查、十四个 `allOrders` 窗口、`openOrders`、账户——
      权重 384，再加约十二次时钟读数各 1，约 396）。`RealExchangeProvider` 默认要求 `client.init()`（机器自己的 TLS 信任库不空）：**这台 Windows 机器上 OpenSSL 的默认 CA 路径不存在，所以工具在这里会明确拒绝启动**（客户端没有别的信任来源，工具也不另加）——
      真跑要在 OpenSSL 有 CA 包的机器上（Linux 主机或 WSL）。`TrustStoreCheck` 的 Skip 档只给测试用（本地假交易所的证书通过测试接缝受信，检查看不见），`main()` 用默认值，守卫钉住。
    - **`--list` 并非严格只读**：它也要拿两份日志的独占锁（所以交易进程必须已停），恢复扫描也可能裁掉撕裂的尾巴（交易进程重启时同样会做）；它不要凭据、不发任何请求、不写帧。
    - **守卫**（操作员守卫 24 → 31）：每个头被谁包含都钉成清单（流程头现在只被工具头包含，传输头只被真实交易所头与入口包含，新增的四个头各有自己的清单）；`OperatorOpen` 只被 sink 头、流程头与工具头命名，工具头恰好一次；
      三个无 Boost 的头有精确 include 列表且不命名任何 Boost / OpenSSL / 客户端 / 凭据类型；五个文件不命名任何下单 / listenKey / exchangeInfo / 原始读 / `PrivateRestEndpoint`；两个操作员工厂只被绑定头（定义）与真实交易所头（各一次使用）命名，
      五个文件不命名交易工厂 `testnet` / `production`；`run_parsed()` 里交易所 → KEK → 擦 KEK → 密钥文件 → 日志存在 → 审计日志（`OperatorOpen`）→ 控制面日志 → `--list` 停 → `begin_operator_session()` → 一次 `resolve_order()` 的顺序，
      密钥块读后即擦；证据目录写入器只用排他创建且刷盘在先、只有一处 `remove`；`main()` 的整个函数体是钉住的文本，不命名任何存储、密钥或 `TrustStoreCheck`。
    - **验证**：新增 test_operator_resolution_cli（26）、test_operator_resolution_tool（40）、test_operator_resolution_real_exchange（13；仅 HY_BUILD_DEMO 下）、守卫 24 → 31、test_binance_environment 25 → 30。
      MSVC 全量（`/W4 /WX`）构建零警告零错误；全量 ctest 3210 个用例：3208 通过（含 1 个既有跳过）、2 个既有禁用、0 失败（相对 R3b-1 合并时的 3119 恰好多 91 项 = 26 + 40 + 13 + 7 + 5）。
      WSL2 的虚拟机连续两次建不出来（HCS 0x800705aa：宿主内存余量不足），按 `CLAUDE.md` 的约定改在 tokyo-vps 上验证（2 vCPU / 5.9 GB，GCC-14.2）：触及的 10 个目标（cli 26、工具 42、真实交易所 14、守卫 31、流程 58、传输 36、环境 30、
      私有 REST 147、原始读 32、冻结守卫 24；工具与真实交易所多出的 2 与 1 个是只在 Linux 上编译的用例：KEK 与凭据文件的权限、KEK 的符号链接）`none`（Release，`-Wall -Wextra -Wpedantic -Werror -Wconversion -Wsign-conversion -Wshadow`）
      构建零警告、全部通过；同样 10 个目标 ASan+UBSan（detect_stack_use_after_return、halt_on_error）零报告。完整的 `none` / ASan / TSan / ARM64 矩阵由 CI 与那唯一一次手动 sanitizer 运行给出。
      **变异检查**（306 个独特变异：参数文法 78、终端 44、工具 128、真实交易所 37、绑定 12、入口 7；三份 MSVC 副本并行，每个变异先重建再运行；构建失败不算检出）= **283 杀死 + 12 等价 + 11 无法触发，0 个无法解释**。
      其中 4 个只有 POSIX 的测试能杀（TM42、TM43 目录权限；TL24、TL25 KEK 权限与符号链接的文字），在 VPS 上用 GCC 单独检出；11 个原写法因 `/WX` 的未使用变量 / 参数告警构建失败，已改写后重跑，不算检出。
      首轮暴露并用测试关闭的真实缺口：最后一个控制字符（0x1f）也必须被控制台替换（TM04）；解析被拒绝时不得把已收集的一半选项交出去（CL68）；真实工具里端口自己的 500 ms 配速没有被任何测试看着（RE24）——真实交易所测试现在断言除第一个请求外
      每个请求之前都隔了一个间隔。只有守卫能杀的 6 个（RE07 载入器不擦、RE18 客户端不接限流器、TL72 不擦 KEK、TL82 不擦密钥块、TM30 / TM35 证据目录写入器的文本与顺序）：这些行为从外面看不见，守卫钉的是文本与顺序。
      12 个等价：CL66（`--list` 里的同路径检查：凭据路径为空，不可能与必填路径相同）、RE09 / RE10（绑定错误与空凭据指针互相蕴含）、RE15（订单限额：读请求只记权重）、RE16（限流器不配置时的默认值正好是我们配置的那组数）、TL92 / TL93
      （围栏标志与恢复状态互相蕴含）、TL128（空操作）、TM38 / TM39 / TM41 / TM44（占了目录位置的文件、没建成的目录——后面的 `create()` 本来就会失败）。11 个无法触发：RE25（解析之后环境不可能越界）、TL116（追加失败的说明：需要真实的 I/O 故障）、
      TL26 / TL27 / TL28（没有输入能触发的状态的文字：读错误、锁失败、不可用的审计日志上的会话）、TL55 / TL56（要写满 4096 个只有意图的订单或 1024 个已结清订单才看得出的两个计数）、TL78（密钥文件读不出）、
      TM32 / TM36 / TM37（`fsync` / 目录刷新失败、异常出口：需要有故障的文件系统）。
    - **仍未覆盖**：L-50 的附加防线（“发送时间早于第一个命名该 id 的快照” ⇒ `Unknown`；**R3b-3，须在 Owner 第一次真跑之前合入**）；迟到成交告警（R4）；环境与账户绑定（R5，生产启用的前置）；`-2013` 的真实状态码、读延迟 L
      与 **Testnet 的 `/api/v3/account` 是否带 `uid`**（R6，Testnet 演练——若不带，流程以 `AccountUnverified` 拒绝，那时需要 Owner 决定）；工具对真实交易所的任何一次运行；Windows 控制台的回显。

  - **[D5 切片 R3b-3 已落地：L-50 的附加防线——一个品种名只对不早于日志首次给出它的时刻发送的订单有效]**
    （`docs/OPERATOR_RESOLUTION_DESIGN.md` §6、§10；Owner 2026-10-31 “开始R3b-3，按推荐”，对 PR #216 说“合并”；Tier B；PR #216，合并提交 8b8ad5f）：R3-0 的品种名折叠只能回答 “控制面日志里每个快照都同意”，
    回答不了 “这是不是订单下单当时在用的那份日志”。若控制面日志在订单之后被删除重建，一个旧的 `symbol_id` 可能被改给另一个品种、仍然是 `Known`，工具就会拿错误的品种去问交易所——
    “没有这个订单” 对一个错误的品种是真话，而这个工具恰恰拿这句真话去结清订单。R3b-3 加一道便宜的防线（L-50 的根治——审计日志与控制面日志互相记录对方的存储身份——仍然开放；R5 的环境与账户绑定不是它）：**名字只对不早于日志首次给出它的时刻发送的订单有效**。
    **仍然没有任何真实流量**：工具对真实或 Testnet 交易所一次也没有运行过；本片须在 Owner 第一次真跑（R6）之前合入。
    - **sink 记录什么**（`ControlPlaneLogSink`）：折叠表的每个槽多一个 `first_named_ms`——**日志里第一个**给出该 id 合规名字的快照帧、由其 MAC 保护的帧头时间读作墙钟时间
      （`frame_wall_time_ms()`：`ServerCorrectedUtc` 帧取 `recorded_utc_ms`，别的时间类型取 0；注册表自己写的快照，帧头时间就是 exchangeInfo 响应里的交易所 `serverTime`）。
      一经设定就不再动：之后一致的快照不动它，更早的时间（时钟回拨）也不把它拉回去，第一个提及没有墙钟时间时也不被后来有时间的快照 “补上”——那是不太谨慎的读法，而本 sink 的写者永远盖 `ServerCorrectedUtc`。
      `recovered_symbol_name()` 的 `Known` 回答现在带 `named_since_ms`；别的状态为 0。`SymbolNameStatus` 新增 `NotNamedAtOrderTime = 3`——**sink 自己永远不回答它**（sink 不认识订单），只有下面的判定函数产生。
    - **判定**（`symbol_for_order()`，`operator_resolution_flow.hpp`；`resolve_order()` 与 `list_unresolved_orders()` **都**经它、不再直接问日志，守卫钉住）：订单的发送时间取**最早的**锚点
      （`earliest_send_anchor()`，`operator_resolution_evidence.hpp`：检查点的帧时间——只在该帧带墙钟时间时才有——与订单号里的时间戳，两者中较早者；不合理的帧时间不算锚点，`all_orders_range()` 另行拒绝它）。
      `Known` 且有锚点时：`锚点 < named_since_ms`（严格小于），或 `named_since_ms` 不是合理的日期（0、负数、早于 2020 年、晚于 2100 年：那一帧没有墙钟时间，或时间是垃圾）⇒ `NotNamedAtOrderTime`，名字不交出。
      恰好等于首次命名的时刻则通过（名字从日志得到它的那一刻起有效）。`Unknown`、`Conflict` 原样通过；**没有任何锚点的订单不在这里被判**——区间检查在发出任何请求之前就拒绝它，拒绝的先后次序与原来一样。
      因为列表与结清共用这一个函数，列表不会对一个结清会因品种而拒绝的订单说 “can be resolved”。
    - **没有余量，取最早**：快照时间是交易所时钟，订单号时间戳是本地时钟（至多比交易所时钟差 B），所以在首次快照之后 B 之内发出的订单可能被误拒——这是接受的一侧：误拒把操作员送到手工路径，另一种错误则拿错误的品种结清订单；
      不在宽松的一侧加余量。取最早的锚点同理：它对日志的要求最高。`allOrders` 的区间现在也由同一个 `earliest_send_anchor()` 起算（行为不变，原有的区间测试照旧通过）——“订单何时发出” 只有一个定义，守卫钉住两处调用。
    - **工具**：`--list` 对该状态写 “cannot be resolved: the control-plane log does not show that it named this symbol before this order was sent (first named at <毫秒，或 an unknown time>)”；
      结清模式因同一原因停在 `SymbolNameNotKnown`（退出码 50，不变），再多打印一行说明与 “Nothing was written.”。`UnresolvedOrderSummary` 与 `OperatorResolutionOutcome` 多一个 `symbol_named_since_ms`，`symbol_status` 说明是哪一种。
    - **对既有测试的影响**：六个流程测试里订单发送于数天之前，而夹具的快照默认只比订单早一小时——正是这道防线要拒绝的情形；它们现在把首个快照放到订单之前六十天，测的仍然是区间而不是品种。
    - **压缩的前提**：这个 sink 没有压缩（`supports_compaction()` 恒为 false）。若将来加了压缩，必须把每个槽的 `first_named_ms` 带过去——否则这道防线会拒绝所有比压缩更早的订单（失败闭合，但会让工具什么也结清不了）。
    - **守卫**（操作员守卫 31 → 32）：`recovered_symbol_name` 只在 sink 头里定义、在流程头里恰好被调用一次（就在 `symbol_for_order()` 里）；`symbol_for_order` 与 `frame_anchor_of` 各自的出现次数；
      `earliest_send_anchor` 在证据头里两次（定义与 `all_orders_range()` 里的一次调用）、在流程头里一次；判定函数里的调用以检查点自己的 `frame_anchor_of(cp)` 与 `cp.client_order_id.view()` 为参数，区间函数里的以 `frame_anchor`、`client_order_id` 为参数；
      `resolve_order()` 与 `list_unresolved_orders()` 各一次 `symbol_for_order(names, cp)`，前者在第一次交易所请求与第一次睡眠之前。
    - **验证**：新增测试 27 个：折叠与回读 5（test_symbol_name_fold 20 → 25）、发送锚点 4（test_operator_resolution_evidence 42 → 46）、流程 11（test_operator_resolution_flow 58 → 69）、
      工具的列表与结清说明 6（test_operator_resolution_tool 40 → 46）、守卫 1（31 → 32）；另有 6 个既有流程测试改用更早的首个快照（见上），折叠测试的辅助函数现在对每个非 `Known` 的答案断言时间为 0。
      MSVC（`/W4 /WX`）全量构建零警告零错误；全量 ctest 3237 个用例（相对 R3b-2 合并时的 3210 恰好多 27 项）：3235 通过（含 1 个既有跳过：`SealIdWatermarkLoader.DirectoryIdentityChangeThenStickyFenceAreDistinct`，Windows 上设计如此）、2 个既有禁用、0 失败。（第一次全量 ctest 在三份变异副本同时编译的负载下有一个私有 REST 夹具测试 `BoundCredentialsFixture.AClientWithoutATrackerIsNotCountedAndNotRefused` 超时失败——本片没有碰那个文件——单独重跑它所在夹具的 45 个用例全部通过，空闲机器上整个 ctest 重跑为 100%。）
      GCC-14.2，在 WSL2（本地的 GCC 一侧）上：触及的 11 个测试目标加 `hy_operator_resolve`——`none`（Release，`-Wall -Wextra -Wpedantic -Werror -Wconversion -Wsign-conversion -Wshadow`）零警告，`address`（RelWithDebInfo，ASan+UBSan，
      泄漏检测、返回后栈使用检测、严格字符串检查、出错即中止）零报告；两档的 11 个测试可执行文件全部通过：test_symbol_name_fold 25、test_control_plane_log_sink 28、test_operator_resolution_evidence 46、
      test_operator_resolution_flow 69、test_operator_resolution_tool 48（比 MSVC 多的 2 个是只在 Linux 上编译的用例）、test_operator_resolution_guard 32、test_operator_resolution_response 24、test_operator_resolution_bundle 9、
      test_operator_resolution_transport 36、test_operator_resolution_real_exchange 14、test_operator_resolution_cli 26。tokyo-vps 上另跑了一遍 `none`（源码以 LF 字节同步），结果相同。完整的 `none` / ASan / TSan / ARM64 矩阵由 CI 与那唯一一次手动 sanitizer 运行给出。
      **变异检查**（62 个独特变异：sink 13、发送锚点 10、流程 26、工具 13；三份 MSVC 副本并行，每个变异先重建再运行；构建失败不算检出）= **60 杀死 + 2 等价，0 个无法解释**。金丝雀（SK01、FL06、TL01）都由各自的运行期测试杀死，没有靠编译期断言。2 个原写法因 `/WX` 的未使用参数告警构建失败（EV10、TL07），已改写（EV10b、TL07b）后重跑并杀死，不算检出。没有一个只有守卫能杀：绕过判定函数的两个（FL22 结清直接问日志、FL23 列表直接问日志）也被行为测试杀死，守卫另外钉住文本。只在第二阶段才被杀的是 SK03（把负的首次命名时间记成 0）：折叠测试不检查负数，流程的 “没有可用时间” 用例杀了它。2 个等价：EV07（订单号时间戳等于帧时间时取哪一个——同一个值）、TL11（结清说明的条件里 “且结果是 `SymbolNameNotKnown`” 这一项：`NotNamedAtOrderTime` 只会在 `resolve_order()` 以 `SymbolNameNotKnown` 停下的地方出现，所以多余——留着是为了日后调整顺序时不说错话）。逐个变异的覆盖：sink 的时间记录与回读（SK01 至 SK13：不记、迟 1 毫秒、负数记成 0、取最后一次提及的时间、取最小的时间、第一个提及没有时间时被后来的补上、不看时间类型、取负载里的时间、帧时间一律当 0、非 Known 状态也报时间、Known 不报时间、新状态与 Known 同值）；锚点（EV01 至 EV10b：不合理的帧时间当锚点、合理范围两端的边界、帧时间或订单号不算数、取较晚者、只在没有帧时间时才用订单号、区间忽略任一锚点）；判定与两处使用（FL01 至 FL26：负的发送时间、帧锚点缺失或晚 1 秒、Unknown / Conflict 也被判、没有锚点时被拒、`<` 变 `<=` / `>` / 加 1 毫秒余量、名字的时间差 1 毫秒、不合理时间的各种放行、永不拒绝 / 一律拒绝、拒绝时报成别的状态、名字泄漏、判定忽略任一锚点、问错的 id、两个绕过、不报时间、区间忽略检查点的帧时间）；工具的说明（TL01 至 TL13）。
    - **仍未覆盖**：迟到成交告警（R4）；环境与账户绑定（R5，生产启用的前置——这道防线只防 “日志被重建”，不防 “拿错了环境或账户的日志”：旧日志的快照比订单早，名字照样 `Known`）；
      `-2013` 的真实状态码、读延迟 L 与 **Testnet 的 `/api/v3/account` 是否带 `uid`**（R6，Testnet 演练）；工具对真实或 Testnet 交易所的任何一次运行。

  - **[D5 切片 R4 已落地：迟到成交告警——被操作员结清的订单，交易所一开口就熔断]**
    （`docs/OPERATOR_RESOLUTION_DESIGN.md` §9 “R-late”、§10；Owner 2026-10-31 “开始R4，按推荐”，对 PR #218 说“合并”；Tier B；PR #218，合并提交 df9b363）：被离线工具结清的订单（`OrderOperatorResolved`）是终局且无人跟踪的——“交易所没有这个订单，栅栏之后也永远不会有”。
    如果这个证明错了（读延迟比工具假设的大，或工具查的是不该查的账户或环境），订单其实活着；恢复不为它登记任何东西，而 `drain_user_data_events()` 对不在途的 COID 一向直接 `continue`（“预期之内的未命中”）：
    没有审计记录、没有计数、没有仓位效果，仓位漂移而没有任何东西说一声（L-47）。R4 就是这一声。
    **仍然没有任何进程接线**：没有进程运行实盘排空循环（M5 之前），所以这个告警在树里只被测试驱动、没有被任何程序创建；守卫钉住这一点。
    - **看什么**（`LateFillAlarm`，`late_fill_alarm.hpp`）：恰好 `recovered_operator_resolved()` 列出的 COID——不是 “任何自己的、不在途的 COID”（那会把合法的迟到重复事件误报，设计文档已明说另属一个设计）。
      表是恢复列表的**视图**（不拷贝、没有堆分配），所以持有列表的 sink 必须比告警活得久；列表要么完整，要么交易打开已经失败（`kMaxOperatorResolved`）。构造时再给 `resolved_total`（`recovered_operator_resolved_total()`）：
      它与列表长度不等（`OperatorOpen` 打开且溢出了），或列表比告警装得下的更长，`complete()` 为假，**构造时就熔断**——有洞的名单不是名单。
    - **做什么**：排空函数遇到一个 ExecutionReport 事件，其 COID 在表里**且不在途**（二者同时成立只可能是被重用的 id，注册表里在途的那个才是被跟踪的），告警：
      ① `KillSwitch::trigger()`——只从 Normal 或 Armed 升到 `Triggered`（`Triggered` 不再计数，Latched 永不降级），于是 Gate 2 与 Gate 2b 拒绝此后的每一单；排空发生在门之前，**排空到这条报告的那次调用本身就被拒**，
      报告与下一次发单之间没有缝隙。停在 `Triggered` 而不是 Latched：Latched 是 flatten 完成之后的终态锁，这里没有任何自动平仓（`determine_emergency_policy()` 恒为 OperatorManualOnly）；两者对两道门的效果相同，也都只有 `operator_reset()` 能解除。
      ② 写审计：每个被监视订单的**第一条**报告写一条 `UserDataStreamEventObserved`；报告每次让熔断动了一下就写一条 `KillSwitchTriggered`（品种、方向、意图数量取自恢复的条目，交易所订单号、执行类型与状态取自报告；`detail_msg` 是固定文字 “late report: operator-resolved order” / “breaker: report on operator-resolved order”）。
      **先熔断后审计**：审计缺失（空指针）或已满只丢记录（`stats().audit_failed` 计数），挡不住熔断。**去重只对审计环、不对熔断**：操作员复位（重启的等价物）之后，同一订单的下一条报告重新熔断，并写 `KillSwitchTriggered`。
    - **什么算数：该 COID 的任何执行报告**——有成交与否、什么执行类型都算。设计文档写的是 “`executedQty > 0`”；告警根本不读数量，这是有意的：一条报告就是 “这个订单存在（过）” 的证据，而这正是操作员的证明说不可能的事；
      读错一个数量就是漏报，而漏报正是本片要消灭的唯一失败。代价是对不带成交的报告（撤销、过期）也熔断——它同样推翻了证明，重启即可解除。**这是 Owner 说 “按推荐” 时采用的、偏向收紧的默认值**：若想收窄回字面的 `executedQty > 0`，改动局限在 `on_execution_report()` 的入口判断。
    - **位置**：钩子在 `drain_user_data_events()` 的循环顶部，在 `ReconnectBarrier` 的旧代次过滤**之前**。那道过滤的理由是 “让这一代对账完成的清扫已经反映了它说的一切”，对没有任何东西清扫的、已结清的订单不成立，所以旧代次的报告也必须拉响告警
      （屏障照旧丢弃并计数那条事件，别的什么都没变）。告警之后这条报告走与任何不被跟踪的报告一样的路：不折进 `PositionTruth`、没有 `OrderFillContext`、没有普通的 `UserDataStreamEventObserved`。
    - **不做**：不把成交折进仓位（品种与方向在条目里，数量刻度不在；“带成交的解决” 是 K3，要先有账务 / `PositionTruth` 的恢复路径）；不修复任何东西——熔断之后这个进程相信的仓位是错的，要操作员去看账户。
      **只在内存里**：熔断（SAFE-04 才会持久）与审计环重启即忘。持久的告警记录**不能**是以已结清 COID 为键的订单帧——恢复扫描把操作员帧之后同一 COID 的任何帧都读作 `Corrupt`（设计 §7.2 第 4 条）——所以它需要自己的记录类型（M4 / SAFE-04）；
      M4 改造这个排空函数时，钩子必须仍在屏障过滤之前。
    - **接线**：OrchestratorContext 的 late_fill 成员（可空；未设置 = 排空照旧忽略这种报告），编排器把它作为排空的第八个参数传入。告警与上下文必须指**同一个** `KillSwitch`（告警按引用、上下文按指针，没有东西能互相检查）。
    - **守卫**（`test_submit_readiness_guard.cpp`，7 → 9）：编排器的排空调用传 `ctx.late_fill`（第八个参数的文字被钉住，显式的 `nullptr` 是 “没有告警的排空” 的伪装）；三个 listenKey 旧 harness 的 8 处调用不传（它们只开一个没有任何结清订单的临时存储，或根本没有存储）；
      钩子在屏障过滤之前，且先问表、再问注册表、最后才进告警；`include/` 与 `src/` 里没有任何 `LateFillAlarm` 的构造点，也没有对 `.late_fill` 的赋值——哪天有进程接线，这条会失败，接哪一个存储的列表、哪一个 `KillSwitch` 成为评审项，而不是顺带的副作用。
    - **验证**：新增测试 45 个：告警本身、排空集成与恢复往返 37（新目标 test_late_fill_alarm：告警 22、排空 12、恢复 3）、编排器入口 6（test_live_submit_orchestrator 101 → 107：同一次调用被拒、没挂告警的对照、别的订单不拦、没有 readiness 也拦、旧代次的报告也拦、拉响告警的那次调用零分配）、守卫 2（test_submit_readiness_guard 7 → 9；排空调用的钉子另由 7 个参数扩为第八个参数）。
      MSVC（/W4 /WX）全量构建零警告零错误；全量 ctest 3282 个用例（相对 R3b-3 合并时的 3237 恰好多 45 项）：3280 通过（含 1 个既有跳过：SealIdWatermarkLoader.DirectoryIdentityChangeThenStickyFenceAreDistinct，Windows 上设计如此）、2 个既有禁用、0 失败。（ALL_BUILD 又撞上了 CMake 4.4 的 gtest 发现竞态——退出码 1，只丢发现这一步；逐个重跑发现脚本后，ctest -N 的 3282 与各可执行文件自己列出的 3281 加 1 个自检吻合。）
      GCC-14.2，在 tokyo-vps 上（本地 WSL2 连续两次建不出虚拟机：HCS 0x800705aa，按 CLAUDE.md 的既定规则改用 VPS；源码以 LF 字节同步、逐文件核对 md5）：触及的 12 个测试可执行文件加 4 个 harness 可执行文件（只编译，它们用旧的参数表调用排空）——none（Release，-Wall -Wextra -Wpedantic -Werror -Wconversion -Wsign-conversion -Wshadow）零警告，12 个测试可执行文件全部通过；address（RelWithDebInfo，ASan+UBSan，泄漏检测、返回后栈使用检测、严格字符串检查、出错即中止）零报告，6 个测试可执行文件全部通过（不含那几个巨型翻译单元：VPS 只有 5.9 GB）。首个提交之后又加了 5 个测试，最终源码再跑了一遍三个有改动的目标（test_late_fill_alarm 37、test_live_submit_orchestrator 107、test_submit_readiness_guard 9），两档同样零警告零报告。完整的 none / ASan / TSan / ARM64 矩阵由 CI 与那唯一一次手动 sanitizer 运行给出。
      **变异检查**（70 个独特变异：告警本身 52、排空钩子 13、编排器传参 3、守卫探针 2；两份 MSVC 副本并行，每个变异先重建再运行；构建失败不算检出）= **70 个全部杀死，0 个幸存**。金丝雀（LF01、UD01、OR01）在两份副本里都由 test_late_fill_alarm 或 test_live_submit_orchestrator 的运行期测试杀死。2 个原写法因 /WX 的未使用参数告警构建失败（LF09、LF52），已改写（LF09b、LF52b）后重跑并杀死，不算检出。68 个在第一阶段就被行为测试杀死；**只有守卫能杀的 2 个**：OR03（把传给排空的第八个参数写成 ctx.late_fill != nullptr ? ctx.late_fill : nullptr——行为不变，文字钉子拒绝）与 UD09（去掉钩子里对表的预检——行为等价：on_execution_report 自己会找、对陌生 id 返回假，预检只省一次注册表扫描；被守卫钉住的文字杀死，不是被行为杀死）。逐个变异的覆盖：告警的记录（LF01 至 LF14：时间、模式、品种、订单号、交易所订单号、数量、方向取反与恒为 Buy、执行类型、文字、状态总取与反取、缺审计被解引用、缺审计与被拒的记录不计数）；一条报告做什么（LF15 至 LF28：观察记录每条都写 / 只在重复时写、熔断记录连首条也写 / 只在首条写、两类记录的类型互换、每条都是首条、从不记得已告警、三个计数各不计、熔断只在首条、陌生报告回真、命中回假）；熔断（LF30 至 LF36：Armed 不升级、Triggered 再触发、Latched 也算熔断、改为 arm、改为 latch、做了不报告、报告了不做）；表（LF40 至 LF48：空表什么都找得到、空 id 不排除、首项找不到、末项找不到、比较取反、两个方向的前缀匹配、总返回第一项、“未找到”就是 0）；构造（LF50 至 LF56：超容量不截断、容量与总数各不属于完整、总数偏高与偏低仍算完整、不完整不熔断、完整反而熔断）；排空钩子（UD01 至 UD13：报告各字段、审计与时间的传递、可空性、事件种类、在途排除的取消与取反、告警与屏障过滤的次序、传错 id）；编排器传参（OR01 至 OR03）；守卫探针（GD01、GD02：生产头里出现告警的构造点、对 late_fill 成员的赋值）。
    - **仍未覆盖**：持久的告警记录与持久的熔断（M4 / SAFE-04）；把成交折进仓位（K3）；任何进程对告警的接线（M5）；告警只看得见到达排空函数的报告——事件环满时被丢弃的报告（会话的 push_dropped 计数）看不见：
      丢弃会让屏障退回重新清扫，但清扫只覆盖被跟踪的订单，一个已结清订单的报告丢了就是丢了；环境与账户绑定（R5，生产启用的前置——告警能在证明被推翻后叫停进程，但挡不住 “拿错了环境的日志” 这个错误本身）；
      `-2013` 的真实状态码、读延迟 L 与 **Testnet 的 `/api/v3/account` 是否带 `uid`**（R6，Testnet 演练）；工具与告警对真实或 Testnet 交易所的任何一次运行。

  - **[D5 切片 R5 已落地：存储的环境与账户绑定——日志记下它属于哪个交易所环境、哪个账户，工具与交易进程都据此核对]**
    （`docs/OPERATOR_RESOLUTION_DESIGN.md` §9 “R-env”、§10；Owner 2026-10-31 “开始规划并实现R5以及M5”，对 PR #220 说“合并”；Tier B；PR #220，合并提交 3363115）：审计日志按 COID 与 symbol_id 记订单；`mode` 只有 DryRun / Live，存储身份（`<log>.storeid`）只是随机标签——没有任何一处记 “发往 Binance Production、账户 123”。
    于是离线工具可以被指向 Testnet，对一个活在 Production 的订单读到干净的 “无此单”（对错了交易所的真话，恰是它的结论承受不起的），交易进程也可以拿 Production 凭据去开一个 Testnet 填过的存储（或反过来、或别的账户的）。此前唯一的防线是操作员确认短语（A-D5-3）。
    - **文件**：`<log>.binding.tip`，70 字节，经 `DurableLogStore::write_tip_anchor()` 写（临时文件、刷盘、改名，与 tip anchor 和存储身份同一种崩溃一致的写法），小端：
      `[版本 u8 = 1][store_uuid_lo u64][store_uuid_hi u64][环境 u8：1 = Testnet、2 = Production][账户 uid u64][绑定时间 i64 毫秒][key_id u32][MAC 32 字节 = HMAC(key_id 对应的密钥, 前面全部)]`。
      由存储自己的密钥环签名，并以 uuid 绑在这个存储上：拷到别的存储的绑定文件什么都不是。做成边车文件而不是存储身份的字段：身份文件的布局与导出路径（`ExportTuple`）共用，改它等于动导出 ABI。环境码从 1 起（全零文件不是环境）；账户 uid 0 不是账户。
    - **两个头文件，有意拆开**：`store_binding.hpp` 读与判定（`read_store_binding()`、`judge_store_binding()`、`StoreBindingRead`），`store_binding_writer.hpp` 写（`bind_store()`、`ensure_store_binding()`）。离线工具只包含前者，守卫钉住：检查的人若能自己写下答案，检查就什么也没检查，所以工具连那个函数的名字都叫不出。
    - **读的规则**：没有文件 = `Unbound`；文件存在但读不了（I/O 错误、不是 70 字节、版本不对、MAC 不通过、密钥环没有它声明的密钥、别的存储的 uuid、存储没有身份即 uuid 0/0、环境不是 1 / 2、账户 0）= `Unreadable`，**不是** “没有绑定”——否则一个有绑定却读不出的存储会冒充旧存储通过。一个目录占着文件名也是 `Unreadable`。
    - **写的规则**（`bind_store()`）：只写一次，从不改——同值再写是 `AlreadyBound`（什么也不写，原来的绑定时间不变），异值是 `Conflict`，读不了的文件绝不覆盖（`Unreadable`）；写完读回，不一致是 `WriteFailed`。要换环境或账户就换存储。
    - **交易进程的策略**（`ensure_store_binding()`）：无帧的存储绑定到进程所运行的环境与账户（`BoundNew`）；已绑定的，两者都必须一致（`Verified`，否则 `EnvironmentMismatch` / `AccountMismatch`，先说环境）；读不了的拒绝（`Unreadable`）；
      **有帧但没有绑定的旧存储**：Testnet 允许并绑定（`BoundLegacyTestnet`，首次使用即信任——演练存储没有猜错会伤到的东西），**Production 拒绝**（`UnboundProductionStoreWithHistory`）——把已有订单的存储 “事后” 绑到进程碰巧是的那个环境，是对无人能归属的订单的首次使用即信任；**没有覆盖通道**（丢了绑定的 Production 存储归档后重建）。
      sink 重载还要求 sink 已打开、没围栏、是 `Trading` 模式（它的锁就是 “唯一写者”）；历史由 `DurableAuditSink::frame_count()`（恢复找到的帧数加之后追加的）判定，是全树唯一的调用点。
    - **工具的用法**（`operator_resolution_tool.hpp`、`operator_resolution_flow.hpp`）：两份日志都打开并检查通过之后，工具用 sink 自己的 uuid 读一次绑定；`--list` 在列表里带一行绑定（不判定：列表模式没有声明环境）；结清时 `begin_operator_session()` 带着它，
      `resolve_order()` 在**账户检查之后、栅栏等待之前**判定一次——用操作员声明的环境和交易所对这把密钥报告的账户（不是操作员声明的 UID，虽然那时二者相等），所以拒绝的形状与账户检查一样：只有会话的时钟读数与账户请求，没有等待、没有证据读取、没有存储、没人被问、两份日志原样。
      放行的只有两种：`Match`，或 **Testnet 且没有绑定**（旧存储：控制台说两次——放行时一次、确认页一次——证据文件记 `"store_binding":{"status":"Unbound",...}`）；其余一律拒绝：Production 没有绑定 = `StoreNotBound`（22，退出码 62）、读不了 = `StoreBindingUnreadable`（23，63）、环境不符 = `StoreEnvironmentMismatch`（24，64）、账户不符 = `StoreAccountMismatch`（25，65）。
      工具另有一行告诉操作员绑定文件在哪、工具从不写它、该怎么办（Production 的缺失或损坏：手工结清）。不传绑定的 `begin_operator_session()` = `Unbound`（对 Production 是收紧的一侧）。
    - **证据文件**（`operator_resolution_bundle.hpp`）：新增 `store_binding` 对象（`status`、`environment`、`account_uid`、`bound_at_ms`，没有时后三项为 `null`，键永远在），放在 `account_uid_reported` 之后；格式名 `hy-operator-evidence/1` 不变——与 R3b-1 加 `account_uid_reported` 时同一个理由：还没有任何真实文件。
    - **守卫**（`test_operator_resolution_guard.cpp`，新增 3 个测试，并更新工具头的精确包含列表与 `--list` / 会话调用的文字钉子）：没有任何生产源包含 `store_binding_writer.hpp`（M5 接线会是第一个，到时带理由加钉子）；`bind_store()` / `ensure_store_binding()` / `encode_store_binding()` 只在写侧头文件里出现、次数固定；离线工具的 14 个源文件不命名任何写绑定或写 tip anchor 的东西；
      读只有工具里一处（参数是 `options.audit_log`、`*ring`、sink 的 uuid 两半），判定只有流程里一处（参数是 `session.binding`、`store_env`、`*account.uid`），在账户检查之后、第一次等待或证据读取之前，四个拒绝状态各出现一次且都在第一次 `sleep_for` 之前，放行条件的文字被钉住；`frame_count()` 的调用点全树只有一个，Production 旧存储的拒绝与 sink 重载的入口条件的文字被钉住。
    - **不做 / 局限**：绑定记录的是**调用方的声明**（凭据的环境绑定、`GET /api/v3/account` 报的 uid），这个头文件记录与比较、验证不了；声明错了，写下的绑定也错——所以交易侧接线（M5）必须传交易所对**要拿去交易的那把密钥**报告的 uid，不是配置里的值。不保护密钥环已泄露的存储（文件由它签名）。
      **仍无任何生产调用方**：`ensure_store_binding()` 在树里只被测试调用，M5 才接线。存储身份被重建（`.storeid.tip` 被删后重新生成）会让旧绑定成为 `Unreadable`——有意：身份变了，“同一个存储” 的前提就没了。
      **L-50 的根治不在本片**：审计日志与控制面日志互相记录对方的存储身份仍然开放——设计原把它与 L-48 一起算在 R5 名下，这一片只绑定了审计存储的环境与账户；控制面日志被换掉的情形，仍只靠 R3b-3 的时间防线挡（那个条目里 “根治是 R5 的环境与账户绑定” 的说法由此更正）。
    - **验证**：新增测试 56 个：新目标 test_store_binding 36（格式与偏移逐字节钉住、每个字节都受 MAC 保护且密钥号在验证前读出、读的每一种拒绝——大小、篡改、别的存储的文件、存储没有身份、密钥环没有的密钥、签名正确但环境或账户无效、版本不是 1、目录占着文件名；写一次的全部分支与写失败不留半个绑定；判定真值表；交易进程策略全表；sink 重载对 OperatorOpen / 围栏 / 未打开的拒绝；密钥轮换后旧绑定仍可验证；`frame_count()` 随重启保持）、流程 10（test_operator_resolution_flow 69 → 79：Testnet 无绑定放行并说两次、Production 无绑定拒绝、两种环境匹配、环境不符两个方向、账户不符六种差异乘两种环境、读不了的绑定乘两种环境、账户检查在先、无流量的拒绝在先、同一会话的第二个订单再判、环境映射）、工具 7（46 → 53：工具不写绑定、Production 要绑定、绑定匹配、环境不符、账户不符、读不了的绑定两种来源、`--list` 显示）、守卫 3（32 → 35）；证据文件的黄金串与摘要敏感性用例更新（9 个，不增），CLI 用法文字多两处断言。
      MSVC（/W4 /WX）全量构建零警告零错误；全量 ctest 3338 个登记用例（相对 R4 合并时的 3282 恰好多 56 项）：3336 通过（含 1 个既有跳过：SealIdWatermarkLoader.DirectoryIdentityChangeThenStickyFenceAreDistinct，Windows 上设计如此）、2 个既有禁用、0 失败。（这次 ALL_BUILD 没有撞上 CMake 4.4 的 gtest 发现竞态——0 个发现脚本失败；ctest -N 的 3338 与各可执行文件自己列出的 3337 加 1 个自检吻合。）
      GCC-14.2，本地 WSL2（源码经 tools/wsl_sync.sh 同步）：none（Release，-Wall -Wextra -Wpedantic -Werror -Wconversion -Wsign-conversion -Wshadow）零警告，触及的 12 个测试可执行文件加 hy_operator_resolve（只编译）全部通过（store_binding 36、flow 79、bundle 9、tool 55、cli 26、guard 35、transport 36、real_exchange 14、append 26、reader 38、sink 80、export 42）；
      address（RelWithDebInfo，ASan+UBSan，泄漏检测、返回后栈使用检测、严格字符串检查、出错即中止）6 个测试可执行文件（store_binding、flow、bundle、tool、cli、guard）零报告。GCC 与 UBSan 各在新测试里找出一个问题——`if (x) EXPECT_EQ(...)` 的 -Werror=dangling-else，以及对空 vector 的 data() 做 memcpy——都是测试代码，已改；被测代码没动。完整的 none / ASan / TSan / ARM64 矩阵由 CI 与那唯一一次手动 sanitizer 运行给出。
      **变异检查**（124 个独特变异：读侧 28、写侧与策略 43、sink 访问器 3、流程 23、证据文件 7、工具 12、用法文字 2、守卫探针 6；两份 MSVC 副本并行，每个变异先重建再运行；构建失败不算检出）= **119 杀死 + 3 等价 + 2 无法触发，0 个无法解释**。
      金丝雀（SB01、FL01、TL01）在两份副本里都由各自的运行期测试杀死，没有靠编译期断言。3 个原写法因 /WX 的未使用变量或参数告警构建失败（SB03、SB06、FL15），已改写（SB03b、SB06b、FL15b）后重跑，不算检出。**只有守卫能杀的 7 个**：6 个守卫探针（GD01 至 GD06：工具或流程包含写侧头文件、工具读第二次、流程判第二次、工具问 sink 的帧数、读侧头文件得到写 tip anchor 的能力）和 FL09（判定用操作员声明的账户而不是交易所报告的——那时二者相等，行为不变；守卫钉住参数文字 `*account.uid`）；它们被守卫的文字钉子杀死，不是被行为杀死。
      3 个等价：SB06b（不查密钥环有没有文件声明的密钥——找不到时密钥块全零，MAC 必然不通过，结果仍是 Unreadable）、SB07（MAC 不通过时不立即返回——解码失败留下全零的字段，后面的 uuid、环境、账户检查照样拒绝）、SW16（不看 write_tip_anchor 的失败——写后读回发现文件不在，同样是 WriteFailed）。2 个无法触发：SB04（存在性探测本身出错，需要父目录的权限错误，测试里无法可移植地造出）、SW17（写后读回的逐项比较——同一个密钥环、同一个路径，读回不可能与写入的不同）。
      其余都由行为测试在第一阶段杀死。逐类的覆盖：读侧（SB01 至 SB28：读回什么都没有或状态错、目录占着文件名被当作无绑定、早期拒绝都说 Unbound、uuid 的两半各自或同时不比、有身份缺失的存储认领 0/0 的文件、环境无效或账户 0 被相信、更长的文件被截成 70 字节、版本与 MAC 不查、MAC 少盖一个字节、密钥号读错位置、38 字节的边界、uuid 两半读反、文件名变了、判定先说账户、较小的账户通过、无绑定当作匹配、读不了当作无绑定、环境码与名字）；
      写侧（SW01 至 SW17：环境、账户、时间、密钥号各写成别的值，uuid 两半写反，MAC 少盖一个字节，账户 0 与无环境可绑定，无身份的存储可绑定，读不了的文件被覆盖，“相同” 的判定少一个条件或用或，AlreadyBound 与 Conflict 互换，缺密钥时仍写）与策略（SW20 至 SW51：坏声明的各个半边、无身份、五种判定的状态映射、Production 旧存储的拒绝条件的各种弱化、Legacy 与 New 的各种互换、sink 重载的三个入口条件各去掉一个、历史判定的四种篡改、签名用的密钥、可用状态集合与名字）；sink 访问器（SK01 至 SK03）；
      流程（FL01 至 FL23：四个拒绝状态的各种互换、放行条件的各种弱化与反转、判定忽略会话的绑定、结果不记入、两处控制台文字去掉或改写、证据文件不记、会话不保存、拒绝文字改写、环境映射）；证据文件（BD01 至 BD07：状态恒为 Bound、字段的条件反转、环境与账户与时间写成别的字段、空值分支少一个键、键名）；工具（TL01 至 TL12：uuid 两半读反、会话不带绑定、列表不带绑定、三行列表文字改写、列表的环境与时间字段、四个解释行的条件各去掉一个、解释文字）；用法文字（CL01、CL02）。

  - **[D5 切片 R6 第一步已落地：只读 Testnet 探针——量出三个设计与代码都假设过、没人量过的交易所事实]**
    （`docs/OPERATOR_RESOLUTION_DESIGN.md` §9、§10 的 R6 行；Owner 2026-11-01 同意把 R6 的 Testnet 探测放在 M5a 之前、由他来跑，对 PR #221 说“合并 220 221 222”；Tier A；PR #221，合并提交 0ef2b4e）：`tools/r6_testnet_probe.py` 是一个独立的 Python 脚本（不在 `native/` 里，不是 `hy_operator_resolve`），只发 5 个 GET（`time`、`account`、`order`、`allOrders`、`openOrders`），只连 `testnet.binance.vision`（没有改主机的参数），读与工具同一组只读凭据变量 `HENGYUAN_OPERATOR_TESTNET_API_KEY` / `..._SECRET`（环境或 `--env-file`），HMAC-SHA256 签名；不下单、不撤单、不写文件，不打印密钥、密钥串、签名，`uid` 只打印 “present, N digits”；传输失败最多重试三次（每次重新签名）并打印异常类名。**我没有也不会用真实凭据运行它**——Owner 在本机填 `.env`、运行、只贴回输出末尾的 JSON 块。
    - **量出的事实**（Owner 2026-11-01 在 Binance Spot Testnet 上用一把只含 `USER_DATA` 权限的 HMAC 只读密钥运行）：(1) `GET /api/v3/account` → HTTP 200，带 `uid`（整数、19 位十进制、非零），`accountType` 为 SPOT、`canTrade` 为真——所以工具的账户核对（R3b-1）与交易侧的 `ensure_store_binding()`（R5，M5 接线）可以在 Testnet 上用它；19 位十进制可能超出 int64，代码里账户 uid 一律按完整范围的 uint64 处理（命令行文法、账户读取、绑定文件），这一点现在有了真实的理由。(2) 查一个不存在的订单 → **HTTP 400，`code` -2013，`msg` “Order does not exist.”**，正是设计的假设（`classify_point_query()` 把 “HTTP 400 且 `code` 恰为 -2013” 当作无此单）。(3) `order`、`allOrders`、`openOrders` 对这把密钥都有应答；`allOrders`（最近一小时、`limit` 1）与 `openOrders` 返回 200 和 0 行（还没下过单）。
    - **没有量出的**：`allOrders` 的读延迟 L（需要在 Testnet 下几张单，Owner 的动作，探针不含）；`-2026`（订单存在过但已归档）的真实表现（需要一张已归档的订单）；真实的 `hy_operator_resolve` 对 Testnet 的一次运行（运行手册一节与崩溃窗口订单的演练，R6 的其余部分）；Production 的 `uid` 与 -2013 表现（只读的 Production 凭据 `HENGYUAN_OPERATOR_LIVE_*` 至今没有用过）。Owner 到 Testnet 的链路慢（往返 1.7 至 3.4 秒），从那台机器量的任何延迟都会有噪声。
    - **关闭了的开放问题**：上面 R3b-1、R3b-2、R3b-3 与 R4 条目的 “仍未覆盖” 把 “Testnet 的 `/api/v3/account` 是否带 `uid`（若不带，流程会以 `AccountUnverified` 挡住演练）” 与 “`-2013` 的真实状态码” 记为未量，设计 §9 把 “`-2013` 的状态是声明的一部分、真实表现由 R6 测量” 当作假设；这两件现已量过：Testnet 带 `uid`，工具不会挡住演练；不存在的订单就是 HTTP 400 / -2013。那几个条目保持写作当时的原文，答案在这里。
    - **验证**：py_compile、ruff check（E、F、W）通过；离线自检（假传输）覆盖恰好 5 个 GET、请求头带密钥且查询带 `timestamp` / `recvWindow` / `signature`、输出里没有密钥 / 密钥串 / `uid` 的值、`uid` 存在与缺失两条路径、没有凭据时退出码 2 且不发任何请求、`.env` 解析。没有触碰 `native/`，所以原生 CI 没有运行。

  - **D5 R6：生成可恢复的 Testnet 演练存储。** `native/src/hy_r6_prepare_drill.cpp` 只接受新输出目录和非零 Testnet 账户 UID。入口生成该目录专用的随机 KEK 与封装日志密钥，只写入 Testnet 环境绑定，不载入交易所凭据。它先确认品种快照与账户绑定，再确认同一订单的 Intent 与 Prepared 写入，然后关闭日志。恢复时该订单出现在未结清列表中，状态为 `Ambiguous`，品种为 BTCUSDT。写入中断后的目录保留供检查，重试须指定新目录。`--cancel-prepared` 是只供演练的第二个入口，它打开已有的 Testnet 演练存储（账户 UID 须一致，订单须是已在交易所挂着且没有待定撤单的 Live BTCUSDT 订单），只追加一帧 `OrderCancelPrepared`，不发 DELETE，留下“撤单已记录、请求未发出”的状态供 `--cancel-only` 重发演练（`test_r6_cancel_prepared.cpp`，拒绝路径另见 `test_r6_prepared_drill.cmake`）。
    - 验证（2026-11-15）：MSVC Release 完整构建通过，3,739 项测试通过，1 项跳过、3 项禁用。GCC 14.2 定向测试 108 项通过，ASan/UBSan 定向测试 61 项通过。命令行测试确认两个订单帧、账户绑定、恢复列单和重复目录拒绝。结清流程使用本地 TLS 服务验证。
    - 结清工具的每次交易所时间读取最多尝试三次，遵守现有请求间隔和本地限流。可重试的失败包括 DNS、连接、发送、接收错误、TLS 握手超时或连接中断，以及超过 2 秒的时钟采样。签名读取也可在 TLS 握手超时或连接中断后重新尝试，每次重新签名，最多尝试三次。证书或主机名校验失败、TLS 协议错误、无效回应和异常时钟立即停止读取。HTTP 403、418 或 429 在响应头解析完成后停止本轮后续请求。命令行工具的 HTTP 响应读取时限为 20 秒。诊断报告失败阶段、HTTP 状态、无效 UID 或不合格的往返时间，不输出响应正文。同一会话以取得锁后的首个有效交易所时间为计时起点，默认在满足 270 秒后开始订单查询。
    - 回归测试使用本地 TLS 服务模拟握手超时和断开、证书与主机名拒绝、响应中断、往返超过采样时限、HTTP 拒绝和无效 UID。完整流程确认重试后仍从原计时起点等待，且在 270 秒前不查订单。MSVC Release 完整构建通过，3,774 项测试通过、1 项跳过、3 项禁用。GCC 14.2 定向测试 252 项通过，ASan/UBSan 定向测试 62 项通过。
    - 结清工具在 Windows 交互控制台显示 `Confirm>`，回显输入并支持 Backspace 删除上一字符，包括跨行退格。确认最多等待五分钟，Enter 提交后仍逐字节精确匹配当轮完整确认行。退出码 57 说明失败原因，包括输入超时、内容不符、输入结束、输入过长或读取失败。
    - Windows 控制台离线验证使用隔离控制台的输入事件和屏幕缓冲区，五项测试通过后构建 Windows EXE。MSVC Release 完整测试 3,779 项通过、1 项跳过、3 项禁用。GCC 14.2 定向测试 218 项通过。
    - 2026-11-15，Owner 在 Windows 上完成 Spot Testnet 结清演练。交易所时钟等待 271 秒，点查无此订单，订单历史与挂单查询均通过，人工确认后持久写入结清记录。复查未结清订单为零。[脱敏演练记录](NATIVE_EXIT_SAFETY_RUNBOOK.md#result-on-2026-11-15)
    - 2026-11-15 和 2026-11-17 的两次独立 Spot Testnet 采样中，受理后的首次有效 `allOrders` 查询均命中，两笔订单各自的可见时间上界为 4.088 秒和 3.477 秒。等待参数 L 为 120 秒。归档响应 `-2026` 已离线验证，真实 Testnet 样本待取得。[11 月 15 日采样记录](NATIVE_EXIT_SAFETY_RUNBOOK.md#sampling-from-order-acceptance-on-2026-11-15)、[11 月 17 日采样记录](NATIVE_EXIT_SAFETY_RUNBOOK.md#sampling-from-order-acceptance-on-2026-11-17)

  - **[Q23 切片 S2/S3 已落地：读者先行——`OrderNeverSent` 帧与订单状态 `NeverSent`]**（`docs/NOTSENT_CLOSURE_DESIGN.md` §4.3、§4.6、§8；
    Owner 2026-11-12 看过计划说“开始，命名按你的建议”。Tier B）：PR #250 合入持久闭合帧的读取和校验（设计 §5 第 4 条）。
    S4 提供 `append_never_sent()`，S5 在 `Prepared` 后处理类 B 拒绝，S6 在 `Prepared` 前处理类 A 拒绝。
    - **新增符号**：`AuditEventType::OrderNeverSent` = 23（只在 v6 帧里合法）；`OrderState::NeverSent` = 12（只在 v6 帧里合法；终态，
      **不是**交易所终态）；`is_legal_order_state_for_version()`（与事件类型的版本界同形：v5 的界仍是 `EscalatedToOperator`，v6 多一个值）；
      `encode_order_event_frame()` 对该版本里非法的状态同样返回 0、什么都不写；`is_resolved()`（`is_exchange_final()` 或 `NeverSent`，
      `is_exchange_final()` 的含义一字未改）；`validate_transition()` 的两条新边 `Intent` → `NeverSent` 与 `Submitting` → `NeverSent`（
      **没有** `Ambiguous` → `NeverSent`）；`never_sent_rules.hpp`（`ClosureTarget`、`ClosureCheck`、`check_closure()`、`pairing_holds()`，
      恢复扫描和写入共用规则）；`DurableAuditSink::recovered_never_sent()`。**命名**：设计文档里的 “NotSent” 在代码里叫
      `OrderNeverSent` / `NeverSent`，因为 `QueryOutcome::NotSent`（`order_tracker.hpp`）已经表示“对账**查询**没有离开进程”，两者不能混。
    - **帧格式**：v6 与 v5 布局完全相同（256 字节）；v6 的合法事件上界由 22 升到 23、合法状态上界由 11 升到 12；v5 帧里出现事件 23 或状态 12
      各自都是 `MalformedEnum`（事件与状态分别检查，只查一个的读者会放过另一个）。
    - **读者规则**（`run_recovery_scan_impl()`，设计 §4.6；任何一条不满足 = 整本日志 `Corrupt`，接收器围栏）：① 订单此前的状态只能是
      `Intent`（类 A）或 `Submitting`（类 B，`Prepared` 之后），经共享状态机——`Ambiguous` 及其后的任何状态都不行（恢复不能闭合可能已越过发送
      边界的订单）；② 订单此前没有出现过交易所订单号或成交；③ 事件类型与结果状态是同一个事实说两遍——只说一半的帧在日志的任何位置都是
      `Corrupt`，作为某订单号的首帧也是；④ 帧不带交易所订单号、成交与均价，且品种、方向、价格、数量、模式与 Intent 帧一致；⑤ 它是该订单号的
      **最后一帧**（之后任何帧，重复的闭合与操作员的闭合也算，都是 `Corrupt`；先被操作员结清的订单也不能再被闭合）；⑥ 只在 v6 帧里合法。
      `detail_code` 是拒绝原因，**不检查**（未知的值不是损坏：帧有 MAC，读者不该让一个说明性字段变成让存储打不开的办法）。
      读者无法核实“它真的没有越过边界”——只有写者知道它是否取得了发送 claim——这条保证在协议里（`formal/notsent_closure.tla` 的
      `NotSentImpliesNeverCrossed`）与写者里；读者能做的，是拒绝一切与日志已经显示的事实相矛盾的帧。
    - **产物**：被闭合的订单既不进 `recovered_checkpoints()`、也不算 Intent 孤儿，不占在途表与孤儿预算，`StartupRecovery` 不等它；只计数
      （`recovered_never_sent()`），不留列表——后续阶段是否要再认出这类订单（像迟到成交告警认操作员结清的订单那样）是写者切片的问题：类 A 闭合
      跟在每一次本地拒绝之后，集合可能很大。导出器（`durable_audit_export.hpp`）同读 v6 帧，事件名 `ORDER_NEVER_SENT`、状态名 `NeverSent`。
    - **源码检查**（`test_never_sent_guard.cpp`）验证共享闭合规则独占帧的构造、编排器在类 A 持久确认后更新返回状态，以及
      `check_closure()` 仅由恢复扫描和写入口调用。`is_resolved()` 仅由恢复扫描调用，`recovered_never_sent()` 没有生产读者。
      `test_order_lifecycle.cpp` 覆盖两条进入 `NeverSent` 的状态迁移，禁止离开该状态。`test_order_durable_path.cpp` 覆盖该状态收到交易所报告的拒绝。
    - **后续工作**包括 S7 有条件迁移、压实保留策略，以及已闭合订单收到迟到成交时的识别和告警。S5/S6 的槽位释放分别见下文。

  - **[Q23 切片 S4 已落地：闭合帧的写入口——`append_never_sent()` 与 `NeverSentWrites` 开关]**（`docs/NOTSENT_CLOSURE_DESIGN.md` §4.3 至 §4.5、§5.4、§8；
    Owner 2026-11-13 对计划里的两个待定点答“不保留审计日志，显式的构造配置，继续下一步操作”。Tier B）：PR #252 合入持久闭合帧的唯一写入口。S5/S6 通过 `DurableOrderAuditPort` 调用该入口。
    - **新增符号**：`NeverSentWrites`（`Disabled` / `Enabled`，默认 `Disabled`，`DurableAuditSink` 的构造参数，排在 `open_mode` 之后）、
      `DurableAuditSink::append_never_sent()`（返回 `NeverSentAppend`：`NeverSentAppendStatus`、`ClosureCheck`、`AuditAppendResult`）、
      `DurableAuditSink::never_sent_writes()`。
    - **开关是显式的构造配置**，默认关闭。`test_never_sent_guard.cpp` 检查只有两个测试程序显式启用 `NeverSentWrites`。
      2026-11-07 Testnet 联调的审计日志按 Owner 决定不保留，设计 §5.7 与 D2 允许该批日志直接升级 v6。
      `append_never_sent()` 持久确认首条闭合帧后，`write_format_version()` 为 6。
    - **写入口的判断顺序**（全部在写之前，拒绝时不写、不围栏）：开关（`NotEnabled`）、打开方式（`NotTradingOpen`：离线操作员工具永远不写这个帧）、围栏（`SinkFenced`）、
      客户端订单号（`EmptyClientOrderId`）、最后 `never_sent::check_closure()`（`Refused`，附具体的 `ClosureCheck`）。最后一步与恢复读者用的是**同一个函数**，所以写者放行的帧，
      下一次启动必接受。目标订单 `ClosureTarget` 由调用者给出：sink 没有在途订单，核实不了它，只核对帧与它一致。
    - **失败的语义**（设计 §4.5）：追加本身失败 = `AppendFailed`，I/O 失败照 `append_durable()` 围栏，**帧可能已经落盘**（测试用“tip anchor 写不进去”造出这个窗口）：调用者必须让订单
      原地不动，保留资源与订单号。此后的追加由 sink 拒绝。恢复扫描如读到有效闭合帧，则按 `NeverSent` 恢复。
      若闭合帧缺失或因尾部撕裂被截除，类 A 保留 `Intent`，类 B 按 `Prepared` 恢复为 `Ambiguous`，等待对账或操作员处置。
      持久确认后 `write_version_` 升到 6。
    - **sink 不做的事**：不跟踪它闭合过哪些订单号，也不知道该订单号有 Intent 帧、之后没有任何帧——“闭合帧是最后一帧”由调用者的在途槽位生命周期保证（设计 §4.4：确认之后才释放槽位）；
      违反它的后果是下一次启动 `Corrupt`、存储拒绝打开（`test_never_sent_writer.cpp` 里“旧 AbortedPreSend 双发场景”的用例钉死这一点，是 round 13 那个设计的必拒用例）。
    - **源码检查**：`test_operator_resolution_guard.cpp` 检查 `write_version_` 的三处赋值和 `append_impl()` 的三个调用者。
      `test_never_sent_guard.cpp` 检查共享规则的调用位置、`DurableOrderAuditPort` 的写入适配器，以及编排器的六类本地拒绝和最终授权拒绝。
    - S7 通过已验证的 v5 归档旁文件启用 v6。生产进程装配、目标主机迁移验证与压实保留策略仍待完成。
  - **Q23 S6：类 A 拒绝的持久关闭。** `orchestrate_submit()` 在 Intent 确认之后、Prepared 之前处理类 A 本地拒绝，并调用 `DurableOrderAuditPort::append_never_sent()`。返回值保留拒绝原因，并通过 `closure` 返回写入结果；仅 `Appended` 将返回订单转换到 `NeverSent`。其他结果保留 `Intent`，提交端口不被调用。
    - `OrderAttemptWatermark` 对尝试关闭的系统生成订单号按 `(timestamp_ms, sequence)` 维护最高值。`DurableAuditSink` 在追加 Intent 前拒绝相同或更小的值，在尝试写入关闭帧之前更新最高值，并从恢复扫描中的关闭帧重建它。该检查使用固定存储，不受上下文重建或最近 64 个订单号缓存淘汰影响。同一存储的调用者须递增时间与序号组合；旧格式的订单号仍可读取。
    - `native/src/live_submit_evidence_harness.cpp` 与 `native/src/live_submit_preflight_harness.cpp` 显式启用 `NeverSentWrites`；默认构造仍关闭写入。每次成功关闭的本地拒绝产生 Intent 与 NeverSent 两个订单帧，共 512 字节。写入帧数受 `max_order_frames` 限制，默认对应现有 1 GiB 读取上限，构造配置只能收紧；到达上限返回失败并以 `FenceReason::LogLimit` 停止追加。日志压缩与持久化服务调度属于单独的实现任务。
    - 回归范围：六种拒绝原因、关闭返回状态、追加失败、恢复结果、重复订单号、无动态分配，以及 Q19 的拒绝写入成本。发送前最终授权与 Prepared 之后的类 B 拒绝由 S5 实现。
    - 验证（2026-11-14）：MSVC Release 完整构建通过，CTest 登记 3718 项，执行 3715 项、零失败，其中 1 项跳过，另外 3 项禁用；Q19 成本用例显式运行通过。GCC-14 普通构建与 ASan/UBSan 的相关回归通过，规格引用、枚举对应和并发目标检查通过。32 次拒绝的平均耗时：Windows 禁用关闭写入时 4.06 ms，启用时 7.90 ms；WSL2 对应为 6.02 ms 与 11.63 ms。每次日志增长分别为 256 与 512 字节；测量反映该主机的同步文件写入。

  - **SAFE-04 持久熔断**：限制先在内存中生效，收到持久写入确认后才发布已确认状态。写入期间拒绝新增提交授权，撤单循环等待写入结束。操作员重置只有在写入确认后才发布正常状态。持久模式启动时，缺失记录或历史正常记录均转为锁存。无法读取、无法独占或临时文件尚未收敛时，保持锁存并保留原有文件。最终提交授权与状态发布按同一把短锁排序，已经领取最终授权的请求按在途请求处理。
    - 子进程测试分别在限制写入确认后及限制发布、写入之前异常退出。新进程恢复相同的已确认限制，或从历史正常记录恢复为锁存，并拒绝旧版本的提交授权。TLC 检查 1,348 个不同状态，四项故障变体和两项可达性检查均返回预期结果。参见 [SAFE-04 模型](../formal/README.md#safe-04-persistent-kill-switch-and-final-submit-claim)。
    - 操作员重置由私有流进程在恢复完成、账户新鲜且当前订阅已对账后消费。重置授权签名绑定环境、账户、存储身份、当前熔断修订号、有效期及本次运行生成的随机值。签名核验后在持久写入的临界区复查修订号、恢复条件和保守估计的交易所时间。持久化失败时保留锁存并推进修订号。原生程序的 `--owner-reset-drill` 使用独立 Testnet 临时存储，参数依次为 P-256 公钥 DER 文件、控制目录、Testnet 只读操作员凭据文件和可选的运行秒数。
    - 生产重置公钥由 `--enroll-reset-owner PRODUCTION` 登记。命令独占打开已绑定的订单存储，并从该存储读取账户与 UUID。登记文件使用重置专用格式，已有文件时拒绝登记。生产验签实例只为与登记相同的环境、账户和存储签发挑战。
    - `--owner-reset PRODUCTION` 对已绑定的现有订单存储独占运行，使用本账户只读凭据。程序只接受当前挑战的签名。挑战由本次随机标识、当前熔断修订号和绝对有效期限定，同一挑战只处理一次。状态变化、过期或拒绝后重新生成挑战，持久重置成功后继续处理私有流。
    - `Triggered` 和 `Latched` 推进 `scope_epoch`，熔断记录把状态与代次一起写入。重置继承限制后的代次，`Armed` 在本次运行中只暂停新的提交。持久模式的冷启动以恢复后的修订号使已签发范围失效，包括中断时只来得及写入 `Armed` 的情况。v1 熔断记录以修订号恢复代次。
    - 2026-11-21，Windows 原生程序在 Spot Testnet 使用只读凭据和临时软件 P-256 密钥完成签名重置演练。存储绑定返回 BoundNew，重置返回 Applied，修订号由 0 变为 1，进程退出码为 0。
  - **Q23 S5：发送前最终授权与类 B 拒绝。** `orchestrate_submit()` 在 `Prepared` 持久确认之后调用 `SubmitReadiness::claim()`。就绪状态与原令牌的签发者、订阅代次、屏障 epoch、熔断 revision 必须相符；最终检查包含授权期限、原确认的有效期、原在途句柄、限流预留、账户和规则，以及审计、签名与深度状态。期限采用单调时钟，默认 5000 ms，在就绪状态读取完成后检查。提交、Prepared 和内存审计使用同一份原订单参数。
    - `SubmitAuthority` 的 epoch 使用 acquire/release 原子操作，claim 和 revoke 在同一原子值上排序。撤销使此前签发的令牌失效；一次成功的 claim 消费该 epoch。WebSocket 会话在停止请求、错误与结束事件时公布停止状态并撤销；预检程序为会话与 `PrivateStreamPipeline` 传入同一个 authority。`KillSwitch` 的发布锁按顺序仲裁最终提交授权和状态变化。写盘与发布使用独立的锁，状态读取无需等待磁盘同步。
    - 有范围代次的提交在 `authorize()` 检查代次，最终 `claim()` 在熔断发布的同一临界区重新核对它并消费提交令牌。范围模式使用 `TradeScopeExecution`，先按本次运行身份安装已验签的范围，再在最终临界区复查范围有效期与熔断代次并消费同一份提交权。
    - `FinalAuthorizationRefused` 返回具体 `final_refusal`。仅 `ClosureAppendStatus::Appended` 将订单变为 `NeverSent`，按原槽位代次释放在途登记，并移除对应成交上下文、退回仍有效的原限流窗口额度。其他关闭结果保留 `Submitting` 和资源。成功 claim 之后不写关闭帧；恢复时，仅有 Prepared 的订单继续进入不确定结果处理。
    - `OrderReservation` 不可复制、不可直接构造，绑定所属限流器、配置代次与窗口截止。过期、重新配置或消费后的票据不能授权发送；旧票据不能退回新窗口的额度。全部新增发送检查保持无动态内存分配。
    - 回归包括撤销与 claim 的两种次序、同 epoch 单次消费、发布可见性、断流与代次变化、熔断触发后重置、授权与确认期限、槽位复用、限流配置变更、追加失败及实际文件恢复。`test_submit_authority_concurrency.cpp` 同时加入本地 TSan 和 ARM64 CI 的重复测试；`tsan_control_relaxed_submit_authority.cpp` 将发布所需的内存序降为 relaxed，验证 TSan 能报告数据竞争。
    - 验证（2026-11-14）：MSVC Release 完整构建通过，CTest 登记 3765 项，3761 项通过、1 项跳过、3 项禁用，零失败；最后的增量构建与 44 项相关测试通过。GCC-14 普通构建和 ASan/UBSan 均编译了两个提交测试程序与 22 个测试目标，每个配置的相关 CTest 都有 631 项通过、2 项禁用。TSan 并发测试 219 项全部通过，4 个负向控制均报告数据竞争并返回 66。ARM64 重复测试已接入 CI，本次未运行硬件验证。
    - 2026-11-15，S5/S6 随 PR #254 合入。ASan/UBSan、TSan 及其负向对照、ARM64 硬件测试均已在 CI 通过。[CI 运行记录](https://github.com/EypeZeo/hengyuan_v2/actions/runs/43611195442)
    - Linux 验证在 tokyo-vps 的独立临时目录运行。ASan/UBSan 串行构建使用 -O2 -g1 -DNDEBUG -fno-var-tracking-assignments，并启用 -fsanitize=address,undefined、-fno-sanitize-recover=all 与 -fno-omit-frame-pointer；运行时启用内存泄漏、返回后的栈访问和严格字符串检查，检测到错误时立即终止。

### durable 审计日志（`DurableAuditSink`，轨道 A 第四项，最小闭环切片）

- 范围模式在同一日志追加安装、撤销和 `OrderScopedPrepared` 帧。后者用原订单的价格、数量和保存的精度计费。扫描重建最大序号与各范围占用，拒绝同一订单重复扣款、未安装序号和参数不匹配。已确认的 `NeverSent` 归还对应占用。重启后需要本次运行身份的签名重新安装范围。
- 已登记账户政策的存储使用 `OrderAccountScopedPrepared` 同时扣减范围额度和账户日额度。两者与 `OrderRestrictedExitPrepared` 经同一日志恢复。退出仅允许已签署的 BTCUSDT 限价卖出，总量受已登记数量和新鲜可用余额限制。交易所 UTC 日期由确认的时钟区间确定，并在最终取得提交授权前复查。扣款只在持久确认的 `NeverSent` 后归还。

上一条提到的"`OrderTracker` 仍是纯内存态"就是这一项要关闭的缺口：进程一崩，`InFlightRegistry`/
`OrderTracker` 的在途订单追踪全部丢失。两份 spec 里"durable 审计日志"字面上是一整套很大的子系统
（HMAC 链式帧格式 + tip anchor 本地文件 + 外部锚定服务网络客户端 + compaction/generation 切换 +
seal journal + L4 冻结子系统持久化 + group-commit 批量提交 SLA）；已和用户确认范围，这一轮只做能
真正闭环解决"崩溃后 InFlightRegistry/OrderRecord 状态丢失"的最小垂直切片。以下是这一轮决定要偏离
spec 字面文本的地方，连同理由——**不是遗漏，是范围裁决**：

- **`AuditRecord`（`audit_trail.hpp`）新增 `resulting_state`/`filled_qty_ticks`/`avg_fill_price_ticks`
  三个字段** [已实现]。不是可选项：`order_tracker.hpp` 的 `drain_reconcile_events()` 对六种
  exchange-final 状态（`Accepted`/`PartialFill`/`Filled`/`Cancelled`/`Rejected`/`Expired`）里的
  Reconciled 结果统一写 `AuditEventType::OrderReconciled`，具体是哪一种、成交了多少，在这三个字段
  加上去之前会在写审计记录的那一刻就永久丢失——`recovery_scan()` 不可能凭空补回来。
  `live_submit_orchestrator.hpp` 里所有带 `client_order_id` 的审计记录（`OrderIntentCreated` 到
  `OrderAccepted`/`OrderRejected`/`OrderAmbiguous` 全部路径，含提前失败的 `PreflightFailed`/
  `RateLimitApproaching`）也同步补上 `ar.resulting_state = result.order.state`，否则逐 COID 重放只
  在"被 reconcile 过"的那一段有精确状态，其余路径全靠 `event_type` 猜，猜不出具体状态。
- **`OrderRecoveryCheckpoint`（`durable_control_plane.hpp`）加 `symbol_id`/`exchange_order_id`
  两个字段** [已实现]，不追随 spec 当前文本（`SUBMITPORT_REAL_IMPLEMENTATION_SPEC.md:1289`）那个更大
  的、带 `RecoveredOrderRecord`/`side`/`order_type`/`rules_snapshot_at_submit: SymbolRules` 联查/
  `kMaxEscalated` 升级台账的版本——那个版本本身在代码里从未移植过，追上去会把 symbol registry 快照
  恢复也拖进这一轮。`rules_version`/`query_attempts`/`last_poll_completed_utc_ms` 恢复后一律归零/
  never-polled，这是效率损失不是正确性问题（同上一条 `OrderTracker` 纯内存态的定性）。
- **`DurableAuditSink` 这一轮做成独立的具体类，不继承 spec 里的 `DurableControlPlaneSink`**
  （`BINANCE_PRIVATE_REST_L4_SPEC.md:4707`，14 个纯虚 L4-owned 方法：`append_rate_freeze`/
  `append_freeze_probe_attempt`/`append_seal_journal_apply`/... 已用 grep 核实）。字面继承会强迫这
  14 个方法全部 stub 才能实例化，而这些全部是 L4 冻结/合规子系统的持久化，明确排除在这一轮之外。
- **只写 `DurableRecordType::OrderEvent` 帧**，L4-owned 的其余 16 种记录类型（`RateLimitFreeze`/
  `SymbolRegistrySnapshot`/`GenerationBridge`/`FreezeProbeAttempt`/... ）这一轮都不产生。
- **`ExternalAnchorClient` 真实网络实现不做**，比照 `SubmitPort`/`QueryPort` 先例。`ExportOutboxRing`
  （已有，纯内存）每次 `append_durable()` 成功 Acked 后照常 push 一个 tip 记录进去保留接线点；
  `try_push()` 失败（环满，因为还没有消费者）不 fail/fence 本地写入——本地落盘才是正确性关键的部分。
- **compaction / generation 切换 / seal journal 不做**，日志无限增长，这是已知缺口，等后续单独排期。
- **§6.1.1.2 密钥派生/轮换/KEK 包裹存储不做**：`DurableAuditSink` 构造时接收一个预先派生好的原始
  key，`key_id` 固定为 0，不做轮换。**真实上线前这一点必须补上**，不是可以无限期搁置的简化。
  **[Phase 0 已补上底座，Phase 2 已接入]**——见下方"Phase 0：共享 durability 基础设施"/
  "Phase 2：DurableAuditSink 接入 KeyRing"两个小节；`key_id` 现在是真实值，不再固定为 0，但真正的
  运行时轮换仍然是 Phase 4 的范围。
- **只读写帧格式 v3，不做 v1/v2 历史格式解码**：这个代码库从未写过 durable 帧，没有历史格式要兼容；
  版本号不对时，实际代码路径是 `decode_order_event_frame` 返回 `UnknownVersion`，
  `run_recovery_scan()` 把它和其他非 `Ok`/`Truncated` 状态一样映射成 `RecoveryScanStatus::Corrupt`
  ——**订正**：这条记录原文写的"一律 `IoError`"是描述失真，`IoError` 在这个类里专门留给文件锁/打开
  失败、读日志 I/O 失败、非空日志缺失 tip-anchor 三种场景，版本不匹配走的是 `Corrupt` 路径，不是
  `IoError`。**[Phase 0 已升级到 v4]**——见下方小节，v3 落地当天到升级只隔了一天，零真实数据，
  零迁移成本。
- **HMAC-SHA256 用 vendored 实现（新文件 `sha256.hpp`），不用 `binance_signer.hpp` 已有的 OpenSSL
  封装**：`native/CMakeLists.txt` 里 OpenSSL 只在 `HY_BUILD_DEMO=ON` 时才链接，而 `tools/wsl_verify.sh`
  的 TSan job 和 `CLAUDE.md` 自己文档化的 MSVC 标准验证流程都没有传这个开关——挂在它后面意味着
  durable log 在这个仓库自己的两条"标准验证流程"里都不会被默认测试到，是实质性覆盖率倒退。用 RFC
  4231 + NIST 官方已知答案测试向量钉死正确性，不是凭感觉相信自制实现。
- **这一轮的"启动恢复集成"只做 `recovery_scan()` 输出重建 `InFlightRegistry`，不改
  `live_submit_orchestrator.hpp` 的 Gate 6/8/9**（即 `orchestrate_submit()` 本身还不会真的调用
  `append_durable()`）——那是触及热提交路径 gate 顺序的独立大改动，留到后续排期。

**[已实现]** 以上全部决策已落地：`sha256.hpp`（vendored SHA-256/HMAC-SHA256，RFC 4231 + NIST 已知答案
测试向量钉死正确性）、`durable_frame_codec.hpp`（纯内存帧编解码，spec 定义的 version+record_type+
sequence_number+time_kind+recorded_utc_ms+length+payload+prev_mac+mac 格式，HMAC 覆盖包括 prev_mac
在内的全部字段，构成真正的哈希链）、`durable_audit_sink.hpp`（`DurableAuditSink`：跨平台文件锁
POSIX flock/Windows 无共享 CreateFileA、每次 append 同步 fsync、本地 tip anchor 原子替换含 POSIX
目录 fsync（Windows 侧诚实声明不做等价的目录持久化）、`recovery_scan()` 含截断/校验和损坏两类失败
分离处理 + tip anchor 交叉核对 + 逐 COID 重放）、`checkpoint_to_order_record()`/
`repopulate_in_flight_registry()`（启动恢复集成辅助函数）。

测试阶段（`test_durable_audit_sink.cpp`，真实文件 I/O）抓到的真实问题：
- **GCC-only 编译错误**：`durable_audit_sink.hpp` 只 include 了 `<fcntl.h>`，没有 `<sys/file.h>`。
  `<fcntl.h>` 自己也定义了一个叫 `flock` 的 POSIX record-lock **struct**，和 `<sys/file.h>` 里
  BSD 风格的 `flock()` **函数**同名——没有后者的声明时，GCC 把 `::flock(fd, LOCK_EX|LOCK_NB)` 解析成
  了对 `struct flock` 的聚合初始化，而不是函数调用。MSVC 这条分支完全不存在（Windows 侧用的是
  `CreateFileA` 独占打开），两边工具链都要跑的规则又抓到一次真正的分歧。
- **测试自己的建模错误，不是实现 bug，但值得记录**：最初的"截断写入"测试是先让两次 `append_durable()`
  都真正成功（tip anchor 正确前进到 seq 1），再事后截断日志文件字节——这其实模拟的是"删除日志尾部"
  （tip anchor 指向的 seq 在截断后的日志里已经读不到），必然是 `Corrupt`，而不是真实崩溃场景（真实
  崩溃时，只有日志字节的写入可能被打断，tip anchor 从未被更新到那笔未完成的 append，所以 anchor 应该
  还停在上一笔成功的 seq）。改用"只写入一笔真实帧的前缀字节、绕过 `append_durable()`"才是真正复现
  崩溃场景，验证通过——这个反例反而确认了"anchor 领先于日志尾 = 尾部删除攻击"这条判定规则本身是对的，
  留作 test_durable_audit_sink.cpp 的 AnchorAheadOfTruncatedLogIsCorruptTailDeletion 测试单独钉死这个场景。

验证：MSVC 481/481、WSL2 GCC-14 none/address/thread 三模式全绿（TSan 负控制仍正确报出注入的竞争）、
`spec_xref_check.py`/`spec_enum_diff.py` 均 exit 0。

### Phase 0：共享 durability 基础设施（KEK/密钥轮换底座 + keyed frame v4）

**[已实现]** `DurableControlPlaneSink` 真实实现 / `orchestrate_submit` 热路径接入 / 密钥轮换 /
`ExternalAnchorClient` 总路线图（5 个 Phase）的第一个执行单元。给 `§6.1.1.2` 的密钥轮换建一个真正
可用的底座，并把这个底座接进现有帧格式——**这一轮不做**`DurableAuditSink` 本身切换到用这套底座
（Phase 2，**已接入**，见下方对应小节）、真正的运行时轮换生命周期（Phase 4）、`ControlPlaneSink`
（Phase 1，**已实现**）。

- **KEK 权威来源 = 独立的 0600/0400 权限文件**（用户决策），复用 `env_loader.hpp` 已有的权限检查/
  反符号链接/mlock/安全擦除模式，但独立成新类 KekLoader（`kek_loader.hpp`）——载荷是定长 32
  字节原始 KEK，不是 .env key=value 文本，硬凑复用 SecureEnvLoader 会让权限检查和载荷解析逻辑
  纠缠，所以是并列的新类，不是继承/复用。KEK 文件路径与 Binance API secret 文件路径分开。
- **KEK 包裹算法 = 基于已有 HMAC-SHA256 的 keystream 构造**（用户决策，不引入 OpenSSL、不新
  vendor AES-GCM，理由同 `sha256.hpp` 自己的"两条标准 CI 验证链都要覆盖"原则）：`HY-KEKWRAP-v1`——
  从 KEK 派生独立的 encrypt/tag 子密钥（`HMAC-SHA256(KEK, "HY-KEKWRAP-v1-ENC"/"HY-KEKWRAP-v1-TAG")`，
  密钥分离，不用同一把 key 既加密又算完整性标签）；keystream 按 32 字节分块用
  `HMAC-SHA256(enc_subkey, "HY-KEKWRAP-v1" || key_id || salt || block_counter)` 生成，和明文 HMAC
  key 逐块异或得到 `wrapped_key_blob`；完整性标签
  `tag = HMAC-SHA256(tag_subkey, "HY-KEKWRAP-v1-TAG" || key_id || salt || wrapped_key_blob)`。
  **这不是标准库/第三方提供的 AEAD，是这个仓库自己拼的构造**，没有第三方 known-answer 向量可以
  对照，正确性靠往返测试 + 篡改测试（`test_key_ring.cpp`）+ 结构化推理，测试文件头部必须显式声明
  这一点，不能含糊成"标准算法"。KeyRing（`key_ring.hpp`）持有这套逻辑，未知 `key_id` 查找返回
  明确失败（不是默认值/静默失败），`retire(key_id)` 只做"退役请求一到就真退役 + 安全擦除进程内
  明文副本"，不追踪"谁还在用哪个 key_id"——那是调用方（Phase 2/4）的责任。
- **帧格式 v3 → v4**：当前帧格式（`durable_frame_codec.hpp`）完全没有 `key_id` 字段——已直接读
  代码确认布局是 `[format_version][record_type][sequence_number][time_kind][recorded_utc_ms]
  [payload_length][payload][prev_mac][mac]`，87 字节固定开销，`encode_order_event_frame`/
  `decode_order_event_frame` 对 key 选择完全无感知。v4 在 `format_version`/`record_type` 之后、
  `sequence_number` 之前插入 `key_id: u32 LE`，固定开销变成 91 字节，`kFrameFormatVersion` 从 3
  改成 4。**v3 落地到升级只隔一天，`git log` 核实全仓库历史里没有任何真实 v3 日志产物、没有任何
  deploy/prod 分支**——升版本零迁移成本，和"这个代码库从未写过 durable 帧"这条既有理由完全一致。
  新增两阶段解码能力（先读 `key_id`，查 key，再验证整帧 MAC）供 Phase 2 接入时使用。
- **tip-anchor 的 `key_id` 落地，wire 格式不变**：tip-anchor 布局（`durable_audit_sink.hpp`）本来
  就有 `key_id` 字段（`kTipAnchorSize` 已经把这 4 字节算进去了），只是 `encode_tip_anchor`/
  `decode_tip_anchor` 硬编码成 0/直接丢弃——这一轮让这两个纯函数真正读写 `key_id`。顺带发现并
  修正一个小问题：tip-anchor 的版本字节此前直接复用 `kFrameFormatVersion` 这同一个常量，不是
  独立版本号——拆成独立的 `kTipAnchorFormatVersion`，避免"帧格式以后再变一次"被迫连带绑架
  tip-anchor 格式。**订正一处本轮早先记录里的不准确表述**：原计划设想"这一轮只改这两个纯函数
  本身，不改 `DurableAuditSink` 类的调用逻辑"——实际执行时发现这站不住脚：`durable_frame_codec.hpp`
  的 `encode_order_event_frame` 签名新增了必填的 `key_id` 参数后，`DurableAuditSink::
  append_durable()`（调用帧编码）和两个 `write_tip_anchor()` 平台分支（调用 tip-anchor 编码）
  **不加任何参数就无法编译**——这不是可以绕开的选择，是编译期的硬约束。实际做法：在这些既有调用点
  插入字面量 `/*key_id=*/0u`（明确注释标注"这是编译兼容占位，不是功能变化，真正的 KeyRing 接入是
  Phase 2 的范围"），行为和这一轮之前完全一致（一直都是隐式的固定 key，现在只是变成显式的 0）——
  没有引入任何新的运行时行为，只是把"能编译"这个约束诚实地记下来，而不是假装这一轮真的完全没碰
  `DurableAuditSink`。
- **单写者 + recovery 契约（文档化，Phase 2/4 落地时照做）**：写入必须由单一 owner 线程串行化；
  recovery 遇到未知/已退役 `key_id` 必须直接 fence，不允许"试其他 key"——spec 原文
  （`SUBMITPORT_REAL_IMPLEMENTATION_SPEC.md:1230`）已经这么要求，这里只是把它落成这个仓库自己的
  ledger 记录。

`spec_enum_diff.py`/`spec_xref_check.py` 均**零改动**——本轮零新增枚举。

### 崩溃恢复 / Freeze 子系统

**[已实现：进程内部分]** `rest_rate_limit_freeze.hpp` 的 `parse_retry_after()`（L4 §7.3 的取值表）与
`RestRateLimitFreeze`（一个进程所有私有 REST 客户端共用的 429/418 冻结状态）。不变量：
- **只能延长**：状态是一个 `steady_clock` 截止时刻，写入取最大值；418 缺头或头不合法、以及无法表示的等待值
  都是“直到进程退出”，进程内没有解除手段。
- **冻结期间没有任何签名请求离开进程**，撤单也不例外。检查是写出之前的最后一步，中间没有挂起点，所以
  `PrivateRestError::RateLimitFrozen` 等于“这次请求没有写出任何字节”。检查之后才由其他线程记下的冻结拦不住
  这一次请求，它按交易所的真实回答分类。
- **被冻结拒绝的下单不得记为 `Ambiguous`**：已知冻结时在 Gate 8 拒绝，不写任何帧；最终检查时拒绝写
  `never_sent::Reason::SendsFrozen`；claim 之后由端口拒绝写 `SendsFrozenAfterClaim`。已经发出、收到 429/418
  的订单仍是 `Ambiguous`。查询记为 `QueryOutcome::NotSent`（不计次数）；重发的撤单仍不得写
  `OrderCancelNotSent`。
- **忘不掉**：客户端构造函数与两个签名协程都以无默认值的引用接收冻结对象，漏传不能编译；生产代码中创建冻结对象的
  位置由 `test_rest_freeze_guard` 固定。
- **未实现**：`FreezeProbeCredit`、公开接口（`/time`、`exchangeInfo`）的冻结。进程内没有操作员解除；写进日志的永久冻结由离线工具解除，见下。

**[已实现：`--scope-run`、`--cancel-only` 与 `--owner-reset`]** `durable_rate_freeze.hpp` 的 `DurableRateFreeze` 把这个冻结写进存储的控制面日志，
并在下一个进程签名任何请求之前恢复它（§7.3.1）。不变量：
- **重启后的等待绝不比重启前短**：有新鲜的交易所时钟时，记录的截止时刻取交易所时间的上界加剩余等待，恢复时减去交易所时间的
  下界，两边的误差都只会延长等待。没有时（从未同步、超过有效期、本机时钟跳变）不编造 UTC：帧记为
  `FrameTimeKind::UnknownBootstrap`，只带一个不短于 420 s 的时长。本机墙钟从不变成截止时刻。
- **时长只能在一个进程内从头服满**：`restore()` 开始等待时写 `FreezeWaitArm`，等完后 `record_wait_served()` 写
  `FreezeWaitSatisfied`，此后的启动不再重等。进程在此之前结束，只留下 Arm，它什么也不算，下一个进程重新等满。没有交易所时间
  截止时刻的一段随即写 `FreezeClear{ConservativeWaitCompleted}` 关闭；两条记录之间中断时由下一次启动补写。带截止时刻的一段只记
  “时长已服满”，截止时刻仍按交易所时钟判断，过了之后由探活关闭（见下）。
- **写入次序**：新的一段冻结先写 `FreezeEpochWatermark`，得到确认后才写 `RateLimitFreeze`；未解除的一段再次变长、或来了更严重的回答时（更短的 418 晚于更长的 429）沿用原 epoch，
  来源取较严重者，已知截止时刻照抄不清零，带时长的帧把 `wait_generation` 加一（不能再加时按写入失败处理）。
  `ControlPlaneLogSink` 不检查这些约定，由写入方保证（它检查等待证据与 `FreezeClear`，见下）。
- **读不懂就不启动**：来源未定义、epoch 为 0、时间为负、没有任何等待信息，或日志恢复状态不是正常，都按永久冻结处理并拒绝启动。
  永久冻结（418 缺头或头不合法、无法表示的等待值）同样写盘，恢复后仍是永久，这三个模式都拒绝启动，直到 Owner 签名解除（见下）。
- **单线程**：这三个模式的全部签名 REST 请求与控制面日志都在主线程；预检线束在每个可能收到 429/418 的步骤之后、以及进程
  正常退出之前写入。没有新内容时只是一次 acquire 读取和一次比较；发送路径上没有新增的锁或内存分配。
- **写入没有得到确认**：内存中的冻结改为永久并报警，进程不立即退出（它持有唯一的副本）；没能记下的等待期过后，
  或到达本次运行的时限时，以退出码 2 结束。
- **恢复次序**：先读日志再读凭据；需要交易所时间时只先发一次不签名的 `/time`。等待在进程内进行，`--cancel-only` 剩余时间超过本次
  时限则不启动，并提示到交易所网站或应用撤单。
- **仍有的窗口与缺口**：从响应头到达至冻结帧刷盘之间被杀，这次冻结丢失（`native/tests/test_rate_freeze_restart.cmake` 固定了这一点）；冻结期间启动时的
  那次 `/time` 与既有的周期对时不记 `FreezeProbeAttempt`，与 §7.3.1 不符（只有关闭一段时的那次探活记）；运行中到期的一段要到下一次启动才关闭；
  预检与 `--owner-reset-drill` 用临时存储，没有控制面日志，既不写也不恢复冻结。

**[已实现：`hy_operator_resolve`]** 离线工具结清订单时用同一个 `DurableRateFreeze`（`operator_resolution_freeze.hpp` 的 `FreezeKeepingExchange`，
它包在真实的读端口外面，流程没有别的途径到达交易所）。不变量：
- **已记录的冻结结束之前没有签名请求**：恢复在两份日志都打开、`--list` 已退出之后，会话开始之前；需要交易所时间时只先发一次不签名的 `/time`。
  有结束时刻的在进程内等完（没有交易所时间的记录只能这样服完），等待期间两份日志都锁着；永久、读不懂、拿不到交易所时间的，以退出码 7 结束。
- **本次收到的 429/418 在下一个请求之前写入同一份日志**：每个签名请求之后写一次，析构时再写一次，所以拒绝与异常的出口也不例外。
  写入没有得到确认时报警，退出码不为 0；工具不会留在进程里等到等待期结束（与线束不同）。
- **只认存储自己的控制面日志**：结清模式下 `--control-log` 必须与 `store_control_log_path()` 是同一个文件，否则以退出码 4 拒绝，不发任何请求；
  `--list` 不受此限。工具从不创建控制面日志。看不出来的只有连同旧 tip 锚点一起放回去的旧日志（与线束相同）。
- **仍有的窗口**：从响应头到达至冻结帧刷盘之间被杀，这次冻结丢失；`/time` 自己收到的 429/418 不记录。

**[已实现：等待证据]** `freeze_clear_rules.hpp` 的 `check_wait_arm()`、`check_wait_satisfied()` 与 `check_freeze_clear()`，
`ControlPlaneLogSink` 在追加前与恢复时用同一套判定。不变量：
- **证据只认当前这一段、这个时长、这个代数**：只对单个未解除、非永久、时长大于 0、代数大于 0 的冻结有效；新的带时长回答把代数加一，
  旧的 Arm 与 Satisfied 作废；新 epoch 从没有证据开始；两个未解除的 epoch 不收任何证据。
- **时间由 sink 自己量**：`FreezeWaitSatisfied` 必须引用**本对象**写下并得到确认的 Arm，且从确认起单调时钟走满时长；载荷里自报的
  已过时间不作证据。上一个进程的 Arm 量不出任何东西。恢复时只能核对帧的次序与内容，时间由当时写它的进程量过（持有存储密钥者能伪造，
  与其他帧相同）。
- **`ConservativeWaitCompleted` 解除**：非永久、`deadline_utc_ms == 0`、当前代数已有 Satisfied、解除帧的时长与代数等于折叠值。
  缺任何一项都不写一个字节；日志里出现这样的帧时冻结继续有效。
- **等待证据本身不写 `FreezeProbeAttempt`，不发任何请求**；`--scope-run`、`--cancel-only`（`pass_recorded_freeze`）与 `hy_operator_resolve`
  在等待循环结束后、第一个签名请求之前记录。记录写失败只告警：本次照常继续（时间确实等过了），下一次启动重新等。

**[已实现：截止时刻已过的探活解除]** `DurableRateFreeze::close_expired_deadline()`，判定在 `freeze_clear_rules.hpp` 的 `check_probe_attempt()` 与
`check_freeze_clear()`（`ProbeVerified`），追加前与恢复时同一套。调用方：`--scope-run`、`--cancel-only`、`--owner-reset` 与 `hy_operator_resolve`，
在 `restore()` 判定已过之后、第一个签名请求之前。不变量：
- **只解除有截止时刻、非永久、单个未解除的一段**，且时长大于 0 时当前代数已有 `FreezeWaitSatisfied`。探活只会关闭一段，从不缩短等待。
- **先记尝试再发请求**：`FreezeProbeAttempt` 序号从 1 连续递增，每段至多 8 个，得到确认后才发 `GET /api/v3/time`；进程中途结束也算用掉一次。
  `not_before_utc_ms` 为记录时刻加 2 s 至 300 s 的整数退避，重启后从日志读回；未到时间不探活。
- **解除要有本对象写的尝试**：`FreezeClear{ProbeVerified}` 只在同一个 sink 对象为该 epoch 写过尝试之后接受；证据绑定冻结记录的截止时刻，
  `server_time_ms` 不早于它，MAC（`"HY-FREEZE-TIME-PROOF-v1"`，签日志帧的密钥）覆盖全部字段。
- **拿不到结论就保持打开**：探活被答 429/418、或交易所时间早于截止时刻，本次不发签名请求；线束在其他失败时按已过继续（交易所时钟先前已经
  说明过了），离线工具分不清原因，一律停下（退出码 7）。
- **弱于规范**：MAC 只说明记录未被改过，不说明时间来自交易所；主机名只检查非空且有结尾；`server_time_ms` 不按时钟偏移复算。探活的 429/418
  不写成新的冻结帧（与 `/time` 的既有缺口相同）。证据只有单元测试与本地 TLS 服务器，线束里的接线没有端到端用例（线束只连固定主机）。

**[已实现：永久冻结的操作员解除]** `freeze_clear_rules.hpp` 的 `check_freeze_clear()` 判定一条 `FreezeClear` 是否合法，`ControlPlaneLogSink`
在追加前与恢复时用同一个函数；`owner_freeze_clear.hpp` 与离线工具 `hy_freeze_clear` 是唯一的写入方（§7.3.1，`FreezeClearKind::OperatorAuthorized`）。不变量：
- **只解除被点名的那一个永久冻结**：来源必须恰好是 2，epoch 与唯一未解除的冻结相同，等待值与等待代数等于折叠值，压实代数为 0（本仓库没有压实），
  `bound_tip_seq` / `bound_tip_mac` 恰好是解除帧的前一帧，`mac` 用签日志帧的同一把密钥验证。`OperatorAuthorized` 的其余情形一律
  不合法；`ProbeVerified` 在永久冻结与没有截止时刻的冻结上不合法（另见下一段）。
- **不合法的解除不是解除**：追加时返回 `Failed`，不写一个字节，也不围栏；日志里真有这样一帧时冻结继续有效，恢复不报告它，只计数
  （`recovered_refused_clears()`）。残缺的解除帧按撕裂尾部截掉，冻结仍在。
- **不止一个未解除的 epoch，或冻结记录违反约定（epoch 为 0、时间为负、来源未定义）时，没有任何东西能解除**，保持冻结；`DurableRateFreeze` 不会写出这种日志。
- **签名只对一个存储的一次冻结有效一次**：Owner 用专用登记（`<log>.owner-freeze.pub`，格式标记 `HYFRZPK1`）的 P-256 密钥签署一份明文请求的原始字节，
  请求绑定环境、账户、存储 uuid、密钥编号、冻结 epoch 与日志末帧（序号和 MAC）。之后写入任何一帧，包括解除帧本身，都使它失效。
- **先得到确认再算生效**：追加未获确认时工具以退出码 3 报告“未确认”，由下一次打开日志决定。工具与线束互斥：先取审计日志锁，再取控制面日志锁，都不等待。
- **与规范不符之处**：L4 §10 与 L5 要求 `OperatorAuthorized` 有已发布的交易所时钟（`ServerCorrectedUtc`）。离线工具没有，帧如实记为
  `FrameTimeKind::UnknownBootstrap`，请求的一小时有效期按本机时钟计算，只是辅助；防重放靠日志末帧绑定。规范没有定义 `mac` 的规范化输入，
  这里取 `"HY-FREEZE-CLEAR-v1"`（含结尾 NUL）加整个载荷（`mac` 置零）的 HMAC-SHA256；`kek_key_id` 与别处一样指 `KeyRing` 中的密钥编号。
- **sink 仍不检查**：Owner 签名（帧里没有字段，持有存储密钥者能写出合法的解除帧）、存储 uuid（控制面日志不知道自己属于哪个存储，由工具核对）、
  真实时间，以及交易所是否真的解除了封禁——工具同样无从得知，只把这一点写进 Owner 签署的文字里。

- `FreezeProbeCredit` — 8 次总尝试上限，durable-persisted attempt count（跨崩溃循环不重置），
  exponential backoff 上限 5 分钟；持久化写入必须走 L4-owned 的
  `DurableControlPlaneSink::append_freeze_probe_attempt()`，**不能**调用 L5-only 的
  `DurableAuditSink::append_durable()`（round 16 曾错误调用后者，重新引入 round 9 已经关闭的
  L4-depends-on-L5 循环依赖，round 17 修复）。
- `wait_ok`（`try_reserve_probe(..., bool wait_ok)` 参数）— **不可信任调用方传入的布尔值**；
  sink 侧必须独立重新验证 `conservative_wait_ms == 0 || matching sink-verified FreezeWaitSatisfied`
  才能 Ack（round 30 修复，此前调用方可以在 wait 真正满足前伪造 Ack）。
- `wait_generation` — compaction 保留/fold 规则仅针对**当前** `wait_generation`；跨代（新的未知 429
  之后）不得重新匹配旧代的 `WaitSatisfied`（round 31 引入，round 32 发现 legacy `gen=0→1` 升级路径
  重新打开了这个漏洞，round 32 修复：绝不 promote legacy Satisfy）。

**[已实现，最小垂直切片]** 以上三条不变量此前只有行为描述，没有对应的持久化类型可指——`native/
include/hengyuan/durable_control_plane.hpp` 里 L4 §10（`docs/BINANCE_PRIVATE_REST_L4_SPEC.md:2449-
5327`，占整份 spec 文件一半以上，约 35 个类型）此前只转写了 6 个，freeze 子系统的 payload 类型全部
缺失。这一轮补上这三条不变量的 ABI 载体（只转写字段，不实现行为，和这个头文件其余部分同一治理级别：
"no append(), no fsync, no MAC verification, no recovery_scan()"）：

- `SealQueryStatus` — 4 值（`Found=0`/`NotFound=1`/`TransportUnavailable=2`/`Corrupt=3`）。spec 原文
  显式警告**不可复用 `RecoveryScanStatus`**：那个枚举没有 `Found`，且会把"传输层不可用"和"记录确实
  不存在"混为一谈（round 39 P0）。首次移植 this round（`BINANCE_PRIVATE_REST_L4_SPEC.md:2501`）。
- `FreezeClearKind` — 3 值（`ProbeVerified=0`/`ConservativeWaitCompleted=1`/`OperatorAuthorized=2`），
  为下面 `FreezeClearPayload` 的 clear_kind 字段提供载体，也是 `wait_ok`/`wait_generation` 两条不变量
  第一次有类型可以挂。首次移植 this round（`BINANCE_PRIVATE_REST_L4_SPEC.md:2570`）。
- `FreezeProbePurpose` — 2 值（`DeadlineOrVerify=0`/`ClockRepublishOrVerify=1`）；`ClockRepublishOrVerify`
  可以在同一响应上以 `ProbeVerified` 清除冻结（round 29 P0 撤回了此前"republish 永不清除"的判断）。
  首次移植 this round（`BINANCE_PRIVATE_REST_L4_SPEC.md:2616`）。
- `RateLimitFreezePayload` — `FreezeProbeCredit`/`wait_generation` 两条不变量的持久化载体；
  `conservative_wait_ms` 字段是**这一帧自己的**等待贡献量，不是重新陈述的运行时最大值——恢复重放/
  在线所有者都必须对同一 epoch 下的全部帧取 `max(deadline)`/`max(wait)`/`max(wait_generation)`，
  绝不能只看最新一帧（round 23/31）。`pad[3]` 字段是 spec 原文自带的，不是本轮计算出来的对齐字节。
  首次移植 this round（`BINANCE_PRIVATE_REST_L4_SPEC.md:2576`）。
- `FreezeProbeAttemptPayload` — `FreezeProbeCredit`（8 次上限 + 指数退避上限 5 分钟）的持久化载体；
  `cleared` 字段写入时必须是 `false`（sink 拒绝调用方传入 `true`）。首次移植 this round
  （`BINANCE_PRIVATE_REST_L4_SPEC.md:2623`）。
- `FreezeTimeProbeProof` — MAC 覆盖范围含 `freeze_epoch`/`bound_deadline_utc_ms`/`request_nonce`，
  防的是跨 episode 重放，不是第三方可验证证明，只是本地防篡改。首次移植 this round
  （`BINANCE_PRIVATE_REST_L4_SPEC.md:2694`）。
- `FreezeClearPayload` — 唯一的终态清除记录；`bound_conservative_wait_ms` 字段**仅供参考**——sink
  必须要求一条独立的、sink 自己验证过的 `FreezeWaitSatisfied` 记录（`wait_ok` 不变量，round 30），
  不能仅凭这个字段数值相等就放行。首次移植 this round（`BINANCE_PRIVATE_REST_L4_SPEC.md:2715`）。
- `FreezeWaitArmPayload` / `FreezeWaitSatisfiedPayload` — `wait_ok`/`wait_generation`（round 30/31/32）
  现在有了对应的持久化结构；`FreezeWaitSatisfiedPayload` 的 arm_ordinal/arm_frame_seq 字段与对应 Arm
  记录的绑定关系，此前只在不变量文字里隐含，没有类型可以指。首次移植 this round
  （`BINANCE_PRIVATE_REST_L4_SPEC.md:2747` / `2760`）。
- `CompactedFreezeWaitEvidencePayload` — compaction-only 单帧折叠替代品；**禁止**用一对
  `FreezeWaitArm`+`FreezeWaitSatisfied` 双帧代替（round 33/34）。首次移植 this round
  （`BINANCE_PRIVATE_REST_L4_SPEC.md:2779`）。
- `FreezeEpochWatermarkPayload` — `next_freeze_epoch` 命名的是**下一个未使用的值**，不是"正在消费的
  epoch"（round 21 P0 措辞裁决）；默认值必须是 `1`，不是 `0`——`0` 是保留值。首次移植 this round
  （`BINANCE_PRIVATE_REST_L4_SPEC.md:2810`）。

### DurableControlPlaneSink 接口族（L4 §10 接口表面收尾）

**[已实现]** L4 §10（`BINANCE_PRIVATE_REST_L4_SPEC.md:2449-5327`）此前只转写了 6 个原始类型 +
freeze-episode 一轮的 3 枚举 8 struct。这一轮补上 L4-owned 接口本身——三个抽象类
（`DurableControlPlaneSink`/`ExternalAnchorClient`/`OperatorOverrideSidecar`）连同它们方法签名
依赖的 7 个 payload 结构体。补完之后，L4 §10 唯一仍未转写的是 seal-journal/`.xgc` wire-format
家族（§10.1/§10.3，约 2,400 行，密集互相引用），维持既有裁决——"compaction / generation 切换 /
seal journal 不做，日志无限增长，这是已知缺口，等后续单独排期"（上面 durable 审计日志条目原话）。

- `LastRemoteAckedTip` — 追溯性补漏：这是紧邻已转写的 `ExportTuple`/`ExportOutboxRing` 的
  §10.2.1 类型（导出 worker 与 compaction seal 路径共同维护的 tip 断点），此前完全缺失，连文件
  自己的"尚未转写"清单都没点名——本轮修正这个疏漏。首次移植 this round
  （`BINANCE_PRIVATE_REST_L4_SPEC.md:4586`）。
- `EndpointWeightConfig` — 唯一来自 §7.4 而非 §10 的类型，因为 `append_weight_config`/
  `recover_control_plane` 硬依赖它才必须挂在这个文件里；已用 grep 核实 `native/include/hengyuan/
  *.hpp` 里此前完全不存在这个符号（只有作为枚举判别符的 `EndpointWeightConfigSet` 是同名不同物）。
  首次移植 this round（`BINANCE_PRIVATE_REST_L4_SPEC.md:2339`）。
- `SymbolRegistrySnapshotPayload` / `RateLimitUsageSnapshotPayload` / `OperatorOverridePayload` /
  `GenerationBridgePayload` / `GenerationSeal` — 首次移植 this round
  （`BINANCE_PRIVATE_REST_L4_SPEC.md:2880` / `2889` / `2903` / `2940` / `2973`）。
  `GenerationBridgePayload::bridge_mac` 的 MAC 域固定用 `new_key_id`（而非"当前生效的 key"）——照抄，
  不要"简化"。`GenerationSeal` 内嵌一个 `GenerationBridgePayload bridge{}` 成员。
- `DurableControlPlaneSink`（`BINANCE_PRIVATE_REST_L4_SPEC.md:4707`）——**口径更正**：14 个
  `append_*` + 1 个 `recover_control_plane` = **15 个纯虚声明**，不是此前准备文档里写的 16；
  `virtual ~DurableControlPlaneSink() = default;` 不是纯虚，不计入。**已知的、本轮刻意不解决的
  接口差距**：`append_seal_journal_apply` 的 spec 签名参数类型 `SealJournalAppliedView` 属于仍然
  排除在外的 seal-journal 家族——本轮只前向声明该类型（不完整类型，仅出现在函数声明里合法，不定义
  它），这保住了接口签名的逐字转写，同时不把 seal-journal wire format 本身提前拖进这一轮。
  `ExternalAnchorClient`（5 个纯虚方法，`:4659`）与 `OperatorOverrideSidecar`（3 个纯虚方法，
  `:4999`）两者均无 seal-journal 依赖，完整转写、无前向声明需要。
- **抽象类治理规则（本文件第一次出现 vtable 类型）**：不再适用
  `is_trivially_copyable_v`/`is_standard_layout_v`；改用 `static_assert(std::is_abstract_v<T>)` +
  `static_assert(std::has_virtual_destructor_v<T>)`。`tools/spec_enum_diff.py` 对方法签名没有
  等价的 diff 能力（只解析 `enum class` 块）——这是本轮明确承认、不解决的验证缺口，补偿手段是
  `test_durable_control_plane_sink_interface_abi.cpp` 里手写的 stub 子类：每个接口一个具体子类
  覆写全部纯虚方法，覆写签名与基类纯虚不完全一致就是编译错误，起到 `is_trivially_copyable_v` 对
  结构体同等的"证明形状为真"作用。
- 补充上面 durable 审计日志条目：`DurableControlPlaneSink` 现在是 `durable_control_plane.hpp`
  里真实存在的类（此前只是 spec 里的假设性引用）；`DurableAuditSink` 不继承它的裁决维持不变，
  本轮不重新审视。

`spec_enum_diff.py`/`spec_xref_check.py` 均**零改动**——前者对本轮新增的 3 个接口类 + 7 个结构体
没有任何 `enum class` 需要处理（match tally 数字不变）；后者的搜索文件列表已经包含
`durable_control_plane.hpp` 与 `account_truth.hpp`，新符号通过 ledger 反引号自动被下一次抓取，
无需手工登记列表。

---

> **⚠ 冻结通知（2026-08-23，owner 决策）**
>
> 从这里开始的全部 Seal-journal / compaction 条目（Round A–G，共 14 条 `[已实现]`）所描述的
> 子系统**已冻结**：代码全部保留、CI 继续全量跑（含 TSan/ASan 与全部 TLA+ 负控），但**停止
> 扩展**，并已从「走向实盘」的关键路径上移出。理由、精确文件清单、以及**解冻条件**见
> `docs/SEAL_JOURNAL_FREEZE_NOTE.md`。
>
> 下面这些条目**仍然是准确的实现记录**，不因冻结而失效——它们是将来一旦解冻时的续接上下文。
> 冻结的是继续开发，不是既有事实，也不是验证。
>
> 冻结**不影响** `durable_audit_sink.hpp` / `durable_log_store.hpp` / `durable_frame_codec.hpp`
> 这三个真能工作的审计落盘组件（真 fsync、真 MAC 链、真 `recovery_scan()`）——它们不在冻结
> 范围内，且是后续实盘审计的落地方案。

---

### Seal-journal Round A（`.xgc` 家族 3 轮之第 1 轮）

**[已实现]** L4 §10 唯一仍未转写的 seal-journal/`.xgc` wire-format 家族体量巨大（约 2,400 spec 行，
密集互相引用），一轮做不完，研究确认自然分成 3 轮：**Round A**（这一轮，id/journal 管理集群 +
`SealJournalAppliedView` 收尾）、**Round B**（未来，Started 五元组：`SealExportStartedWire`/
`SealExportStartedMigrationWire`/`SealStartedCleanupTombstoneWire`/`SealStartedAbandonWire`，
依赖本轮的 `SealJournalIntakeCloseControl` 拓扑字段）、**Round C**（未来，编译意图 GC 家族：
`CompactionCandidateIntentWire`/`CompactionIntentTransitionWire`/`CompactionIntentGcAuthorizedWire`，
耦合最密集、体量最大，研究确认不可再切）。崩溃窗口表格（`BINANCE_PRIVATE_REST_L4_SPEC.md:5080-
5146`）、§10.1/10.2/10.3 程序性说明文字、must-pass 故障注入清单（`:5259-5327`）——两轮并行研究均
确认零新增具名类型，纯行为/程序文本，和 `DurableControlPlaneSink` 方法体本身同一治理级别（只转写
签名不实现行为），不转写，也不做"仅作 TLA+ 模型锚点"式的部分转写（会引用尚不存在的类型，产生
半成品）。

- `SealIdWatermark` / `SealJournalCommitWatermark` — 首次移植 this round
  （`BINANCE_PRIVATE_REST_L4_SPEC.md:3009` / `3028`）。`SealIdWatermark` 的 next_candidate_id/
  next_request_id 字段默认值是 **1 不是 0**（"next_* is the NEXT allocatable value"，同
  `FreezeEpochWatermarkPayload` 的 next_freeze_epoch 字段裁决同源）。
- `kMaxSealHandoffProducers`/`kSealJournalIntakeCloseDeadlineMs`/`kSealJournalIntakeCloseMaxPollIters`/
  `SealHandoffRingId`（类型别名）— 首次移植 this round（`BINANCE_PRIVATE_REST_L4_SPEC.md:3050-3057`）。
  spec 原文自带 `static_assert(kMaxSealHandoffProducers <= 8, ...)`（`registered_producer_mask` 是
  `uint8_t`，位宽上限），照抄，不省略。
- **`SealJournalIntakeCloseProducerSlot`/`SealJournalIntakeCloseControl` — 本文件第二次出现
  atomic 承载的 RAM-only 治理类型**（第一次是 `ExportOutboxRing`）：spec 原文显式声明"RAM control
  block; NOT a durable breadcrumb"，两者都含 `std::atomic<...>` 成员，**不是**
  `is_trivially_copyable_v`。治理沿用 `ExportOutboxRing` 已有先例：`struct`（不是 `class`，因为
  spec 里零方法体、零行为，和 `ExportOutboxRing` 不同）+ 显式 `= default` 构造函数 + 四个
  `= delete`（拷贝/移动构造+赋值——一旦声明拷贝构造 `= delete`，编译器会抑制隐式默认构造函数生成，
  这一步不能省略）+ `hy::kCacheLine` 替换 spec 原文的
  `alignas(std::hardware_destructive_interference_size)`（GCC 12+ 对裸 std 常量报
  `-Winterference-size`，本仓库 `-Werror`，`ExportOutboxRing` 自己的注释已经解释过这条偏离，不
  重复）。spec 第 3092-3095 行有一段**注释掉的伪字段**（`close_deadline_steady`）——不是真实成员，
  转写时保留为注释，不当作真字段加入。
- `SealJournalTombstoneWire` — 首次移植 this round（`BINANCE_PRIVATE_REST_L4_SPEC.md:3116`）。
  和这个头文件其余每一个"Wire"类型同规矩：C++ struct 本身只有 `mac[32]`，完整 108 字节 packed
  布局只记在注释里，不展开成真实字段。
- `SealJournalOriginKey` — 首次移植 this round（`BINANCE_PRIVATE_REST_L4_SPEC.md:4363`）。spec
  原文明确 `entry_mac` **故意不**是这个 de-dup key 的一部分。
- `is_seal_journal_embeddable_type` — 首次移植 this round
  （`BINANCE_PRIVATE_REST_L4_SPEC.md:4373`）。对 `DurableRecordType` 17 个值里的 8 个返回
  `true`（`OrderEvent`/`OrderCheckpoint`/`RateLimitFreeze`/`FreezeEpochWatermark`/
  `FreezeProbeAttempt`/`FreezeClear`/`FreezeWaitArm`/`FreezeWaitSatisfied`），其余 9 个 `false`——
  已用完整枚举值核对穷举覆盖，不是抽样。
- `kSealJournalFormatVersion`/`kSealJournalFixedMetaBytes`/`kSealJournalMaxEmbeddedBytes`/
  `kSealJournalMaxEntryBytes` — 首次移植 this round（`BINANCE_PRIVATE_REST_L4_SPEC.md:4448-4452`）。
  最后一个是求和表达式（`kSealJournalFixedMetaBytes + kSealJournalMaxEmbeddedBytes` = 4234），spec
  自己就没写成独立字面量，转写时保留表达式形式。
- **`SealJournalAppliedView` 从前向声明变成真实定义**（`BINANCE_PRIVATE_REST_L4_SPEC.md:4478`）——
  这是本轮的核心收尾：`DurableControlPlaneSink::append_seal_journal_apply` 此前因为这个类型是
  不完整类型而无法在测试里真正调用，本轮之后和其余 14 个方法一样可以构造真实参数、通过基类引用
  真正调用；`test_durable_control_plane_sink_interface_abi.cpp` 相应更新，删除此前描述这个限制的
  文件头注释段落。类型本身的定义位置也从"紧邻 `DurableControlPlaneSink` 类之前的前向声明"移到
  "和 Round A 其余家族成员一起、更靠前的位置"——`DurableControlPlaneSink` 现在像看到
  `GenerationSeal`/`RateLimitFreezePayload` 等其他依赖类型一样，自然看到一个完整类型，不再需要
  前向声明这个折中手段。

`spec_enum_diff.py`/`spec_xref_check.py` 均**零改动**——本轮零新增枚举；`durable_control_plane.hpp`
已在 xref 搜索列表里，新符号靠 ledger 反引号自动被下一次抓取。

### Seal-journal Round B（Started 五元组，`.xgc` 家族 3 轮之第 2 轮）

**[已实现]** 按上一小节写死的 3 轮划分，这一轮做 Round B——`SealExportStartedWire`（含别名
`SealExportStarted`）、`SealExportStartedMigrationWire`、`SealStartedCleanupTombstoneWire`、
`SealStartedAbandonWire`。Round C（`CompactionCandidateIntentWire`/`CompactionIntentTransitionWire`/
`CompactionIntentGcAuthorizedWire`）维持"耦合最密集、不可再切"的既有裁决，这一轮不碰。

- `SealExportStartedWire`（`L`，别名 `using SealExportStarted = SealExportStartedWire;`）——首次
  移植 this round（`BINANCE_PRIVATE_REST_L4_SPEC.md:3124-3200`）。v2/238B 当前版
  （`kSealExportStartedFormatVersion=2`/`kSealExportStartedWireBytes=238`）；legacy v1/192B
  （`kSealExportStartedLegacyV1Bytes=192`，fail-closed、immutable、never rewritten）；draft-only
  234B（`kSealExportStartedDraft234Bytes=234`，永远 Corrupt）。MAC 域 `HY-SEALSTART-v2`。**拓扑
  字段（`registered_producer_mask`/`producer_count`/`ring_id[8]`）必须与
  `SealJournalIntakeCloseControl`（Round A）冻结拓扑字节相等**——spec 原文"Topology MUST match
  frozen SealJournalIntakeCloseControl (round-54/55)"，连同"Forbidden: try-all / current-key
  fallback when kek_key_id wrapper missing"这句禁止性文字一并照抄进 MAC 域注释，这是 Round A→
  Round B 唯一的跨轮次绑定关系，Round A 小节（上方）已经预告过。
- **`V`（`seal-export-started.v2`）不是独立类型**——是同一个 `SealExportStartedWire` C++ 类型用于
  第二个文件，只有拓扑元组 + `kek_key_id` 允许和 L 不同（L↔V closed-field-bind 规则，
  `BINANCE_PRIVATE_REST_L4_SPEC.md:3900-3914`），不需要为 V 建第二个 struct——记录这个判断避免
  未来误以为漏转写了一个类型。
- `SealExportStartedMigrationWire`（`M`/`.mig`）——首次移植 this round
  （`BINANCE_PRIVATE_REST_L4_SPEC.md:3202-3230`）。`kSealExportStartedMigrationFormatVersion=2`/
  `kSealExportStartedMigrationWireBytes=208`，草稿态 `kSealExportStartedMigrationDraft136Bytes=136`。
  MAC 域 `HY-SEALSTARTMIG-v2`。字段本质是 L/V 两个文件的 SHA-256 摘要 + trailer MAC，不是业务字段
  的拷贝——"sole KEK used to verify L (explicit; no try-all)"这句禁止性文字照抄。
- `SealStartedCleanupTombstoneWire`（`C`/`.clr`）——首次移植 this round
  （`BINANCE_PRIVATE_REST_L4_SPEC.md:3232-3289`）。`kSealStartedCleanupFormatVersion=2`/
  `kSealStartedCleanupWireBytes=304`，草稿态 `kSealStartedCleanupDraft176Bytes=176`（"never
  CleanupInProgress; never pad to 304"）。MAC 域 `HY-SEALSTARTCLR-v2`。`phase` 单调递增，5 个值
  （`kSealStartedCleanupPhaseAuthorized=0`/`MGone=1`/`VGone=2`/`LGone=3`/`ClrPending=4`）。
- `SealStartedAbandonWire`（`A`/`.abd`）——首次移植 this round
  （`BINANCE_PRIVATE_REST_L4_SPEC.md:3291-3335`）。`kSealStartedAbandonFormatVersion=1`/
  `kSealStartedAbandonWireBytes=192`。MAC 域 `HY-SEALSTARTABD-v1`。`phase` 单调递增，8 个值
  （`kSealStartedAbandonPhaseAuthorized=0`/`CGone=1`/`MGone=2`/`VGone=3`/`LGone=4`/`GenGone=5`/
  `ResumeAuthorized=6`/`AbdPending=7`）；`abandon_reason` 只定义了一个值
  （`kSealStartedAbandonReasonNotFound=1`，spec 字段注释写"AuthenticatedNotFound"、常量名是
  `NotFound`，两处措辞都照抄不统一）。`kSealStartedKindNativeV2=1`/`kSealStartedKindMigratedV2=2`
  两个 `started_kind` 常量被 Cleanup 和 Abandon 两个类型共享，只定义一次。
- **`phase`/`started_kind`/`abandon_reason` 一律 `constexpr std::uint8_t` 命名常量，不用
  `enum class`**——spec 原文对这整个家族的小状态字段（含尚未转写的 Round C 的
  `terminal_disposition`）统一这么写；本仓库已转写的 `RateLimitFreezePayload` 的 source 字段也是裸
  `std::uint8_t` 先例。这四个类型本身又都只有 `mac[32]`（同 Round A 的"Wire 类型只有 mac[32]"规矩），
  这些常量只作为自由 `constexpr` 存在，不是任何 struct 的真实字段。

`spec_enum_diff.py`/`spec_xref_check.py` 均**零改动**——本轮零新增枚举（全部是 `constexpr
std::uint8_t`/`std::uint32_t`/`std::size_t` 常量，不是 `enum class`）；xref 搜索列表已覆盖
`durable_control_plane.hpp`。

### Seal-journal Round C（CompactionCandidateIntent GC 家族，`.xgc` 家族 3 轮之第 3/最后一轮）

**[已实现，声明层]** 按 3 轮划分做完最后一轮——`CompactionCandidateIntentWire`（Intent 生命周期）、
`CompactionIntentTransitionWire`（`.x1`，crash-verifiable 路径证明）、
`CompactionIntentGcAuthorizedWire`（`.xgc`，GC 授权凭证）。**范围边界，务必明确**：这一轮和 Round
A/B 同一治理级别——只转写字段布局/常量/spec 原文注释，**不实现 encode/decode、不实现真实文件发布、
不实现 MAC 验证、不实现恢复状态机、不实现并发所有权协议**。合并后只能宣称"L4 §10 的具名类型声明
已经齐全"，`.x1`/`.xgc` 的持久化、GC、恢复逻辑**没有落地，也不是"P0 已关闭"**——这三个类型和这个
文件里其余每一个"Wire"类型一样只有 `mac[32]` 一个真实成员，`cleanup_auth_flags`/`phase`/
`terminal_transition_mac` 等字段目前只存在于注释里的 packed 布局描述中，代码里没有可读可写的真实
字段。

- `CompactionCandidateIntentWire` — 首次移植 this round
  （`BINANCE_PRIVATE_REST_L4_SPEC.md:3375-3447`）。`phase` 5 个值（`kCompactionCandidateIntent
  PhaseBuilding=0`/`Reserved=1`/`StartedPublished=2`/`PostSealFinalizing=3`/
  `AbandonFinalizing=4`）——**这是独立于上面 Round B `SealStartedCleanupTombstoneWire`/
  `SealStartedAbandonWire` 各自 phase 的第三套状态机，命名空间不重叠，语义也不能混用**。合法链只有
  两条：`Building→Reserved→StartedPublished→PostSealFinalizing` 或
  `Building→Reserved→StartedPublished→AbandonFinalizing`；REPLACE 只能沿链单调前进，且必须先有
  对应的 `CompactionIntentTransitionWire`（见下条）。
- `CompactionIntentTransitionWire`（`.x1`）— 首次移植 this round
  （`BINANCE_PRIVATE_REST_L4_SPEC.md:3494-3515`）。没有自己的 phase 枚举，`from_phase`/`to_phase`
  引用上面 `CompactionCandidateIntentWire` 的同一套 phase 常量。存在的唯一理由：`Intent.phase`
  单独 REPLACE 无法证明历史路径（跨重启不能验证 no-cross/no-skip），必须靠这个 no-replace 的
  transition 收据链（`prev_transition_mac` 形成哈希链）补上crash-verifiable 的路径证明。
- `CompactionIntentGcAuthorizedWire`（`.xgc`）— 首次移植 this round
  （`BINANCE_PRIVATE_REST_L4_SPEC.md:3602-3689`，这一轮体量最大、注释最密的类型）。延伸本文件第
  124-132 行既有条目（v2/316B 权威版本 + CAPTURE→unlink C/A→CREATE .xgc→
  TipExportProducerResume→GC .x1→clear Intent→unlink .xgc 清理顺序，不重复）。这一轮新增记录：
  `terminal_disposition` 3 个值（`PreSealAbandonClear=0`/`PostSealFinalizingClear=1`/
  `AbandonFinalizingClear=2`）；`cleanup_auth_flags` 是**位标志**（不是顺序枚举）——
  `kCompactionIntentGcAuthFlagJournalDrain=1u<<0`/`PostSealBound=1u<<1`/`GenGone=1u<<2`/
  `ResumeAuthorized=1u<<3`/`GateAbsentAtCreate=1u<<4`，转写时保留 `1u << N` 移位写法而非算成
  十进制字面量。legacy v1/204B（`kCompactionIntentGcAuthorizedLegacyV1Bytes`）继续 fail-closed
  only，不是活跃写入格式。

**里程碑（声明层，非实现层）**：这一轮完成后，`durable_control_plane.hpp` 顶部"尚未转写清单"清空
——L4 §10 除了永久排除的崩溃窗口表格（`BINANCE_PRIVATE_REST_L4_SPEC.md:5080-5146`）和
§10.1/10.2/10.3 程序性说明文字（纯行为文本，和 `DurableControlPlaneSink` 方法体不实现行为同一
治理级别）之外，全部具名类型已经转写。这不等于 L4 §10 已经实现——见下方"为未来 codec/recovery
轮记录的设计输入"。

`spec_enum_diff.py`/`spec_xref_check.py` 均**零改动**——本轮零新增枚举。

#### 为未来 codec/recovery 轮记录的设计输入（这一轮不实现，只记录供复用）

两轮外部（GPT）评审对这三个类型提出了实现级约束，判定为未来 codec/recovery 轮（真正给这些类型写
encode/decode、真实文件发布、MAC 验证、恢复状态机、并发锁）的输入，不是这一轮的缺口——记录在这里
避免真正做那一轮时重新分析一遍 spec：

- **`cleanup_auth_flags` 按 disposition 的合法组合真值表**（需要真实字段可读后才能测）：
  `PreSealAbandonClear` 必须 `bit1..4 == 0`；`PostSealFinalizingClear` 必须
  `bit0(JournalDrain) | bit1(PostSealBound)` 都置位；`AbandonFinalizingClear` 必须
  `bit0 | bit2(GenGone) | bit3(ResumeAuthorized)` 都置位；`bit4(GateAbsentAtCreate)` 只允许在
  recovery reconstruction 路径出现，且此时 `gate_trailer_mac` 必须全零；live path 下 `bit4`
  必须是 0 且必须捕获真实 C/A 的 trailer MAC；未定义的高位必须是 0。
- **candidate-scoped 单写者/lease 契约**：`.x1`/Intent/`.xgc` 的写入必须由同一 owner actor 串行化
  （按 `build_nonce` 加锁）；`.x1` 完整落盘 + 父目录 flush 之后才能 REPLACE Intent phase；`.xgc`
  只能由完成终态前置校验的同一 owner 创建；recovery 必须先取得排他所有权才能补 REPLACE/GC `.x1`/
  清 Intent；不允许多个线程或多个 recovery 实例同时扫描清理同一 candidate。
- **CAPTURE→unlink→CREATE `.xgc` 的故障注入矩阵**：capture/校验/unlink/`.xgc` create 之间禁止
  yield；C/A unlink 后、`.xgc` 尚未创建时崩溃只能走 reconstruction 分支；reconstruction 必须重新
  验证 GenerationSeal/bridge/tip/Intent/`.x1`，不能从已删除的 C/A 或进程内缓存恢复；每个关键步骤
  （capture 后/unlink 后/`.xgc` publish 前后/每条 `.x1` unlink 后/Intent unlink 后/`.xgc` unlink
  前后）都需要独立的断电测试点。
- **`terminal_transition_mac`/`intent_mac` 必须是 owner 重新验证后导出的，不能信任调用者传入**：
  创建 `.xgc` 时必须重新走完整 `.x1` 链验证，`intent_mac` 必须等于当前 Intent 的真实 trailer
  MAC，`terminal_transition_mac` 必须等于链上最高 seq 的 `.x1` 真实 trailer MAC，唯一允许全零的
  情况是 Building-only PreSeal clear。
- **性能/内存/文件名边界**（真正写 codec 时的约束，不是这一轮 ABI 声明的约束）：固定
  `std::array<std::byte, 316>` 预分配缓冲，不用 `memcpy` 整个 C++ struct 当磁盘格式、不用
  reinterpret_cast/`#pragma pack`；文件名用固定长度 hex buffer，不用可空 `const char*`／
  `snprintf` 截断；`.x1` 最多 3 条，recovery 应定点读取而非全目录扫描；
  `SealJournalIntakeCloseControl` 的拓扑字段必须先由 owner 复制成不可变快照，再进入任何 MAC 输入，
  不能在编码时读取会被其他线程并发修改的 live 控制块。

### Seal-journal Round D（CompactionCandidateIntent codec/genesis 落地，六版方案演进记录）[已实现]

上面记录的 codec/recovery 设计输入的第一个真实实现轮，已落地并通过 MSVC + WSL2/GCC-14 双工具链
验证（见本节末尾"实测证据"）。方案在提交实现代码之前经过六轮外部（GPT）Architect 审查，前五版
均被 REJECT——逐条记录被拒理由，避免以后重新踩同样的坑：

- **第一版**：设想中的 CompactionIntentManager 的 `.xgc` CREATE 依赖调用方传入未经验证的
  GateCaptureEvidence（这两个名字从未落地实现，仅存在于第一版方案文字里）——HMAC 只证明"持
  key 的写入者"，不证明"gate 事实为真"；真实 C/A
  （`.clr`/`.abd`）codec 在这个仓库里完全不存在，任何调用方都能构造一个"看起来合法"的证据签发
  永久性的 GC 授权。
- **第二版**：收回了 `.xgc`-from-evidence，但 `authorize_preseal_building_clear()`（Building
  现状不能证明"没有遗留 Started/journal/C/A/generation 文件"）和通用 `raise_intent_phase()`
  （Intent/`.x1` 自洽不能证明 watermark/started/C-A-bridge-tip-journal 这些本轮不存在的 durable
  事实真的发生过）是同一个问题换皮；另外发现 ID 生命周期规则自相矛盾（Building 要求 id=0、
  Reserved+ 要求 id≠0、immutable 比较又要求 REPLACE 前后逐字节相等，连
  `Building→Reserved` 第一次合法转移都构造不出来），以及 `KeyRing::pin_active_key()` 无参数——
  `KeyRing` 本身允许多个 live key，无参数版本在 rotation 后会选错 key。
- **第三版**：收窄到"codec + genesis-only"（这个方向本身被审查认可，此后未再被推翻），但
  `CandidateLease` 按路径检查身份之后仍按路径打开 artifact——检查和打开之间存在 TOCTOU 窗口，
  candidate 目录可以被 rename/recreate（不需要 symlink），锁保护的是旧 handle，写入却落到新目录。
- **第四版**：修了 directory-handle TOCTOU（POSIX `openat`/`linkat`/`renameat2`，Windows NT
  handle-relative），但 `CandidateLease::dir_handle()` 公开返回 `const CandidateDirHandle&`——
  `const` 只限制 C++ 成员访问，不限制底层文件系统副作用，调用方能保存引用跨线程用、在
  release/move 之后继续用，绕过"同一 candidate 单写者"约束；`PinnedKeyHandle` 只在 **debug
  build** 断言 `KeyRing` 析构时 pin 计数为零，**Release 下是真实的 use-after-free**。
- **第五版**：收回了公开 handle、`KeyRing` 全 build type fail-closed 析构，这两个 P0 被认可
  关闭。但 `CandidateLease` 仍公开接受任意 `std::string_view` 文件名的
  `publish_no_replace`/publish_replace/read_exact/unlink_file（后三个同样从未落地，仅存在于
  第五版方案文字里）——目录 handle 只固定了
  pathname resolution 的起点，**不会自动挡住 `..`**，任何拿到 `CandidateLease` 的代码理论上都能
  用 `../sibling` 之类的名字逃出目录写/删任意 sibling 文件，让"Round D 只有 genesis 一个写操作"
  这句范围声明变成假的；另外 `release()` 是一个没有 owner-thread 检查的 `void` 方法，可以被非
  owner 线程在 owner 正在发起 I/O 时并发调用，关掉一个还在用的 handle。
- **第六版（本轮采用）**：`CandidateLease` 公开面收窄到只剩生命周期状态查询
  （`acquire`/`release`/`held`/`fenced`/`last_identity_diagnostic`），不导出任何 handle 类型；
  真正的读写是唯一 friend `IntentStore` 才能调用的私有 typed 方法
  （`create_intent_genesis_no_replace`/`read_intent_genesis`/`read_x1_frame`），文件名不是
  参数——编译期固定字面量或受限 hex 格式化，物理上没有字符串输入面可以被用来路径穿越；
  `owner_thread_hash_`/`held_`/`fenced_` 全部改成 `std::atomic`，`release()` 返回
  `ReleaseStatus{Released,WrongOwner,NotHeld}`，非 owner 调用在触碰任何 handle 之前就已经
  返回；identity 不匹配变成 sticky fence，附带固定大小、不含堆分配字符串的
  `CandidateIdentityDiagnostic`。

**本轮最终范围**：
1. 三个类型（`CompactionCandidateIntentWire`/`CompactionIntentTransitionWire`/
   `CompactionIntentGcAuthorizedWire`）从 `mac[32]`-only 升格为真实具名字段，加 offset/size
   `static_assert`；真实 encode/decode（固定 `std::array` 缓冲，MAC 域字符串复用既有注释里的
   `HY-COMPINTENT-v1`/`HY-COMPINTENT-X-v1`/`HY-COMPINTENT-GC-v2`，`constant_time_equal` 比较）；
   `.xgc` 204B legacy fail-closed；decode 成功返回不可绕过的
   `VerifiedCompactionCandidateIntent`/`VerifiedTransition` 类型，MAC 已验证是类型层面的前置
   条件而不是运行时的希望。
2. 完整语义校验规则（ID 生命周期两层拆分——永久不可变字段 vs. `Building→Reserved` 唯一一次
   `0/0→nonzero/nonzero`；完整 `.x1` 链校验；`validate_intent_transition()` 纯函数）——为
   Round E/F 固化规则，**本轮生产代码不调用它来产生真实转移**，只在 codec/property 测试里覆盖。
3. `IntentStore`：唯一写操作是 `create_building_intent()`（Intent genesis，phase=Building，
   candidate_id/request_id 均为 0，CREATE_NEW/no-replace）；两个只读诊断
   （`load_and_validate_intent`/`inspect_x1_chain`）+ `load_and_match_building_genesis()`（复用
   codec 的永久不可变字段比较，不重写比较逻辑）。**没有 `raise_intent_phase()`，没有任何 `.x1`
   写入方法，没有任何 `.xgc` 写入方法**——这是本轮反复被审查纠正之后收敛出的边界：genesis
   不依赖任何本轮无法验证的 durable 事实（不需要 watermark/started/gate 证据），是唯一被证明
   安全的写操作。
4. `CandidateLease`：candidate-directory-scoped，文件身份绑定（POSIX `openat`/`linkat`/
   `renameat2`，Windows NT handle-relative，`windows_native_io.hpp` 承载），owner-thread
   confined（atomic 字段，无 mutex），identity mismatch 触发 sticky fence。
5. `KeyRing::pin_key(key_id)`（按 wire 里解出来的 `kek_key_id` 键控，不是无参数版本）+
   `retire()` 迁移到 `RetireStatus`；`~KeyRing()` 全 build type fail-closed（活跃 pin 非零直接
   `std::terminate()`）。
6. `RoundDActual.tla`（只建模本轮真实公开的 API，三个 model switch 对应六轮审查里三个有真实
   反例的安全性发现——HandleRelativeIo=v3 TOCTOU、HandleEncapsulated=v4 handle 逃逸、
   OwnerThreadCheckedOnRelease=v5 release() 无 owner 检查——每个切到 FALSE 都必须让对应
   invariant 违反，否则说明模型已经不再能区分它本该证明的那个历史发现）+ `RoundEFDesign.tla`
   （未来完整设计的独立模型，不接入 Round D 的 production traceability，没有回归控制——本轮
   没有真实事故可以拿来回归，防止被误读为"已实现"）。
7. Clang-only fuzz target（独立 `LABELS fuzz`，带 timeout/seed/RSS 上限，不进默认 CTest）+
   GCC/MSVC 都能跑的确定性 corpus runner（两者调用同一个 fuzz target 函数，不会各测各的）。

**本轮明确不做**（不是疏漏，是六轮审查反复确认过的范围切割）：真实 C/A（`.clr`/`.abd`）codec；
`TipExportProducerResume`（本仓库目前不存在这个符号）；任何 `.x1`/`.xgc` 写入/GC/物理清理；
完整 §10.3 CURRENT-flip 世代切换集成；主 `DurableLogStore` 文件的真实物理 GC/truncate；
publish_replace/unlink_file（Round D 没有真实调用点，留给 Round E/F 按各自需求重新设计）；
TLA+ 模型继续排除 compaction 的完整 fault-injection 矩阵（`formal/README.md` 已声明）。

**Round D/E/F 边界**：
- Round D（本轮）：真实 codec + Intent genesis-only + 只读诊断 + candidate-scoped 租约 + keyed
  key pin。不推进 Intent phase，不写 `.x1`，不写 `.xgc`。
- Round E（未来）：真实 C/A codec；`SealIdWatermark`/`SealExportStarted` 等真实 durable 前置
  事实的 codec/验证（Slice 1 已启动，见下面"Seal-journal Round E Slice 1"小节）；只有这些都存在
  之后，phase 推进能力才能被安全地暴露为 production API（且必须要求调用方持有由这些真实 codec
  产出的不可伪造 receipt，manager 重新验证 receipt+Intent+当前文件状态，不接受裸的 to_phase/ID
  参数）。
- Round F（未来，依赖 D+E）：真实 `.xgc` CREATE/reconstruction；`TipExportProducerResume`；
  `.x1`/Intent/`.xgc` 物理 GC 尾段；主日志真实 compaction/retention；`KeyRing::retire()` 真正
  可用（前提条件解除）。**本轮完成不等于日志无限增长或 `KeyRing::retire()` 可用性问题已解决——
  这两个仍然属于 Round F。**

`spec_enum_diff.py`/`spec_xref_check.py` 需要重跑——三个类型从 `mac[32]`-only 升格为真实字段
（不是新增枚举），新增头文件（`compaction_intent_codec.hpp`/`compaction_breadcrumb_io.hpp`/
`windows_native_io.hpp`/`compaction_lease.hpp`/`compaction_intent_store.hpp`）需要加入 xref
搜索列表。

**实测证据（2026-08-09）**：

- 真实 filesystem bug（不是审查发现，是让代码在真实 NTFS/junction/sharing-violation 上跑起来
  之后才发现的）：`open_directory()` 打开目录 handle 时缺 `FILE_WRITE_DATA`，导致
  `FlushFileBuffers(dir_handle)` 在 Windows 上永远失败（`ERROR_ACCESS_DENIED`）——genesis 写入
  永远只能报告 `PublishedNamespaceUncertain`，从未报告过 `DurablyPublished`，"durable" 这条
  路径事实上不可达。修复后用真实临时目录端到端验证过。
- `CandidateLease::release()`/`check_can_operate()` 的检查顺序 bug：owner-thread 检查排在
  `held_` 检查之前，导致从未 `acquire()` 过的 lease 调用 `release()` 被错误分类成 `WrongOwner`
  而不是 `NotHeld`——同样是跑真实测试才发现，不是代码审查发现。
- 一个平台层面的真实发现（不是 bug，是这一版设计的额外收益）：只要 `CandidateLease` 在某个
  子目录内持有任何缺 share-delete 权限的 handle，Windows 会拒绝重命名/删除该子树内**任何**
  对象（不只是被持有的那一个，包括所有祖先目录），对任何进程都一样——用一次性探测程序验证过
  （remove_all/rename 都失败）。这意味着 Round D 设计要防的那个"外部重命名目录"TOCTOU，在
  Windows 上已经被操作系统自身的 handle 语义结构性挡住了；`RoundDActual.tla` 对应的目录身份
  fencing 测试因此在 test_compaction_intent_store.cpp 里改成 POSIX-only（POSIX `rename()`
  从不关心 open fd，这个场景在 POSIX 上真实可达，由 WSL2/GCC-14 那条验证腿实际执行）。
- MSVC Release 全量 ctest：875/875（compaction intent codec、compaction breadcrumb I/O
  detail、CandidateLease（含真实跨进程互斥测试，独立子进程 helper）、IntentStore（含目录身份
  fencing）、windows_native_io（含真实 NTFS junction 创建验证 reparse-point 拒绝）、fuzz 语料库
  runner 各自的测试套件）。
- WSL2 GCC-14（镜像 ci-native.yml）：900/900，含两个 POSIX-only 的目录身份 fencing 测试与
  跨进程互斥测试。
- `RoundDActual.tla`：主配置 22 states 无违反；三个回归控制（v3bug/v4bug/v5bug）均按预期
  违反各自对应的 invariant；liveness 配置 22 states 无违反（EventualResolution 成立）。
  整个状态空间在构造上就是有限的（8 个布尔量 + 有界计数器），不需要 constraint。
- `RoundEFDesign.tla`：主配置 + liveness 配置各 7 states，均无违反。
- Clang-only fuzz target 本身未在本地环境验证——两个本地验证环境（Windows/WSL2 Ubuntu-24.04）
  都没有 Clang 工具链；GCC/MSVC 均可跑的确定性语料库 runner 已验证，8 个种子文件（含两个针对
  fuzz target 固定 key 的真实 MAC 有效编码）跑通。

### Seal-journal Round E Slice 1（SealIdWatermark/SealExportStartedWire durable-precondition codec）[已实现]

Round D 自己的"Round D/E/F 边界"（上面）声明 Round E 需要"`SealIdWatermark`/`SealExportStarted` 等
真实 durable 前置事实的 codec/验证"。这是 Round E 的第一个切片——只做这两个类型的 codec，不做真实 C/A
（`.clr`/`.abd`）codec，不做 receipt 概念，不做 `raise_intent_phase()` 或任何 phase 推进 API，不接入
`IntentStore`/`CandidateLease`/任何 manager，不写任何文件。方案本身经过一轮外部（GPT）Architect
审查——第一版被 REJECT（把 `SealExportStartedWire` 的拓扑校验错误降级成可选项，会放行 MAC 正确但拓扑
伪造的输入；`SealIdWatermark` 没有 allocator 安全语义），本节是修订后的范围声明。

**`SealIdWatermark`**（`durable_control_plane.hpp:726-736`，字段已经真实、只缺 codec）：
- Wire 顺序：`store_uuid_lo`(u64)/`store_uuid_hi`(u64)/`next_candidate_id`(u64)/`next_request_id`(u64)/
  `mac`(u8[32])，共 64 字节，新增 `kSealIdWatermarkWireBytes = 64`。
- MAC 域：`HMAC(KEK, "HY-SEALIDWM-v1" || store_uuid_lo || store_uuid_hi || next_candidate_id ||
  next_request_id)`（照抄结构体自己的注释）。没有 `format_version`/`total_bytes`/`kek_key_id` 字段，
  也没有 peek-kek-key-id 函数。
- **allocator 安全语义**：decode 拒绝 `next_candidate_id==0` 或 `next_request_id==0`（0 从来不是
  合法的 candidate_id/request_id，一个持久化的 `next_*==0` watermark 本身就是矛盾/已损坏状态）。
  `UINT64_MAX` **不**在 decode 阶段拒绝——一个完整 MAC 校验通过的 `UINT64_MAX` 允许被读出（用于
  recovery 诊断）；真正的上界 fence 是**未来**"reservation API"（推进 watermark 的写路径）递增前的
  职责，Slice 1 没有任何写路径/reservation API，所以这条约束在这一轮没有代码要写。
- **明确不做**：跨文件单调性（同一个 store 连续两次读到的 watermark，后一次的 `next_*` 必须
  >= 前一次）不是单文件 decode 能证明的性质，属于以后 breadcrumb store/recovery 那一层。

**`SealExportStartedWire`**（`durable_control_plane.hpp:910-967`，别名 `SealExportStarted`，本轮从
`mac[32]`-only 升格为真实字段）：
- Wire 顺序照抄 `:917-936` 的偏移注释：`format_version`(u32)/`total_bytes`(u32)/`store_uuid_lo`(u64)/
  `store_uuid_hi`(u64)/`candidate_id`(u64)/`source_generation`(u32)/`baseline_tip_seq`(u64)/
  `baseline_tip_mac`(u8[32])/`baseline_key_id`(u32)/`new_generation`(u32)/`new_final_seq`(u64)/
  `new_final_tip_mac`(u8[32])/`new_key_id`(u32)/`request_id`(u64)/`content_root`(u8[32])/
  `kek_key_id`(u32)/`registered_producer_mask`(u8)/`producer_count`(u8)/`ring_id`(u32[8])/`mac`(u8[32])，
  共 238 字节（`kSealExportStartedWireBytes`，已存在）。MAC 域：`"HY-SEALSTART-v2"`（照抄 `:952-957`）。
  `peek_seal_export_started_kek_key_id` 偏移 168。
- **host struct 不是 wire layout**：238 字节里 u32 后接 u64 会有 C++ 对齐 padding，host `sizeof`
  几乎肯定不等于 238。禁止 `#pragma pack`/`reinterpret_cast` 序列化/`memcpy(sizeof)`/
  offsetof==disk offset/`static_assert(sizeof==238)`；唯一的 wire 权威是 encoder/decoder 里
  显式的逐字段 LE 读写（跟 `CompactionCandidateIntentWire` 一个套路）。ABI 测试删掉
  `sizeof==32u` 之后只断言 `is_trivially_copyable_v`/`is_standard_layout_v` + wire-byte-constant，
  不对 host sizeof/offsetof 下注。
- **拓扑语义校验（`validate_seal_export_started_shape()`，MAC 比较之前运行，fail-fast，跟
  `compaction_intent_codec.hpp` 已有的 `MalformedField` 检查顺序一致）**：
  1. `registered_producer_mask` 只含 `[0, kMaxSealHandoffProducers)` 范围内的 bit 且非零；
  2. `producer_count == popcount(mask)` 且落在 `[1, kMaxSealHandoffProducers]`；
  3. mask 置位的每个 `ring_id[i]` 非零，未置位的每个 `ring_id[i]` 必须为零；
  4. 所有置位槽的 `ring_id` 两两不同；
  5. `candidate_id != 0`、`request_id != 0`、`new_generation == source_generation + 1`（防
     `source_generation==UINT32_MAX` 溢出）；
  6. `kek_key_id`/`baseline_key_id`/`new_key_id` 的 0 值——**不做**非零校验：grep 过
     `key_ring.hpp` 全文，没有找到任何"key_id==0 是保留值/非法值"的既有契约（`Entry.key_id{0}`
     只是内部空槽位哨兵，不是 wire 层面的禁止值；`CompactionCandidateIntentWire.kek_key_id` 本身
     也从未拒绝 0）。既然没有既有契约，就不发明一条没有依据的规则——这是显式记录的开放问题，不是
     遗漏，留给以后如果出现真实契约时再收紧。
  失败一律返回 `MalformedField`（这个 codec 文件自己定义 `SealJournalPreconditionDecodeStatus`，
  不复用 `CompactionWireDecodeStatus`——两个类型族没有实际耦合，复用会造成误导）。
- **decoder 输入长度契约**：跟 `decode_compaction_candidate_intent_wire` 一致，只要求
  `in.size() >= kSealExportStartedWireBytes`（不够 `Truncated`），只读取/认证前 N 字节，不关心
  span 后面是否有多余字节——这不是安全漏洞（MAC 只覆盖前 N 字节内容，附加垃圾字节不改变认证结果），
  "必须恰好 N 字节"这条更严格的契约属于**未来**的 I/O 读取层（照 `read_validated_exact` 的模式），
  这一轮没有 I/O 层代码。

**落地位置**：新建 `native/include/hengyuan/seal_journal_precondition_codec.hpp`，一个文件同时装
两个类型的 codec（spec 自己的"Round D/E/F 边界"原文就是把这两个类型并列成一组"durable 前置事实"）。
Governance: L1（纯内存计算，无文件 I/O）。`VerifiedSealIdWatermark`/`VerifiedSealExportStarted`
私有构造、按值持有（不保存输入/MAC/key span 的引用），跟 `VerifiedCompactionCandidateIntent` 一个
套路；所有函数 `noexcept`；`decode_*` 的失败路径先 `out.reset()`，不允许部分填充。

**本轮明确不做**：真实 C/A（`.clr`/`.abd`）codec；receipt 概念；`raise_intent_phase()`；接入
`IntentStore`/`CandidateLease`/任何 manager；任何文件 I/O；`SealJournalCommitWatermark`/
`SealJournalTombstoneWire`/`SealExportStartedMigrationWire`/`SealStartedCleanupTombstoneWire`/
`SealStartedAbandonWire` 的升格（全部保持现状不动）；`SealIdWatermark` 的跨文件单调性证明；
`SealExportStartedWire` 的 kek_key_id/baseline_key_id/new_key_id 非零校验（开放问题，见上）。

`tools/spec_xref_check.py` 需要把新头文件加入其 SEARCH_FILES 列表。`spec_enum_diff.py` 这轮不新增
`enum class`，预期零新发现。

**实测证据（2026-08-09）**：

- `test_seal_journal_precondition_codec.cpp`（新建，28 个测试）：SealIdWatermarkCodec 测试套件 7 个
  （round-trip、单字节 MAC 篡改检测、错 key、截断、`next_candidate_id`/`next_request_id` 为 0
  拒绝各 1 个、`UINT64_MAX` 且 MAC 正确必须解码成功）；SealExportStartedCodec 测试套件 18 个（round-trip
  含 `ring_id[8]` 逐元素比较、未知 format_version、错误 total_bytes、MAC 篡改、错 key、截断、
  legacy-192B/draft-234B 均按 `Truncated` 拒绝、以及 P0-1 要求的 10 条"MAC 正确但字段非法"语义
  拒绝测试——空 mask、mask 满容量下正确接受、`producer_count`/`popcount` 不匹配、置位槽 `ring_id`
  为零、未置位槽 `ring_id` 非零、重复 `ring_id`、`candidate_id`/`request_id` 为零各 1 个、
  `new_generation` 不等于 `source_generation+1`、`source_generation==UINT32_MAX` 溢出防护）；
  `peek_seal_export_started_kek_key_id` 测试 2 个（MAC 篡改后仍可 peek、缓冲区过短拒绝）；一个 2000
  次迭代的属性测试确认两个 decode 函数对任意随机字节都不崩溃。
- MSVC Release 全量 ctest：904/904。
- WSL2 GCC-14 Release（镜像 ci-native.yml）：931/931。
- WSL2 ASan+UBSan（镜像 ci-native-sanitizers.yml 的 asan-ubsan-full job，含 `HY_BUILD_DEMO=ON`
  的全部二进制）：931/931，无 ASan/UBSan 报告。
- WSL2 TSan 并发测试套件：47/47；两个负控 tsan_control_relaxed_ring/
  tsan_control_export_worker_dual_consumer 均按预期以非零退出码报出
  `WARNING: ThreadSanitizer: data race`（这两个控制跟本轮改动无关——Round E Slice 1 是纯内存
  codec，不碰任何并发/线程代码——之所以仍然重跑，是因为 `tools/wsl_verify.sh all` 的 `thread`
  模式本身就会跑这两个控制，用来证明 TSan 在本机确实还能检测到注入的数据竞争，不是这条验证腿本身
  失效了）。
- `spec_xref_check.py --quiet`：398 个符号、33045 个匹配点，全部可定位。
- `spec_enum_diff.py`：0 个新发现（本轮无新增 `enum class`，符合预期）。

### Seal-journal Round E Slice 2a（SealJournalCommitWatermark/SealJournalTombstoneWire commit/tombstone codec）[已实现]

Round E Slice 1（上面）做了 `SealIdWatermark`/`SealExportStartedWire` 两个 durable-precondition 类型的
codec，并明确把 `SealJournalCommitWatermark`/`SealJournalTombstoneWire` 排除在那一轮之外。这是 Round E
的第二个切片——只做这两个类型的 codec（编码/解码/MAC 验证 + 字段语义校验），`SealJournalTombstoneWire`
从 `mac[32]`-only 升格为真实具名字段；不写任何文件 I/O，不接入 `IntentStore`/`CandidateLease`/任何
manager，不做 receipt 概念，不做 `raise_intent_phase()`，不碰真实 C/A（`.clr`/`.abd`——那是并行轨道
Slice 2b 的范围）。方案本身经过一轮外部 Architect 审查，发现两个真实的规则遗漏并已修订进本条目：
P0-3（两条非零校验规则，见下）与 P1-2（`UINT64_MAX` 上界 fence 的 reader/writer 职责边界，见下）；
另确认一个并行安全要求（独立 worktree 开发，不共享 checkout）。

**`SealJournalCommitWatermark`**（`durable_control_plane.hpp:754-764`，字段已经真实、只缺 codec）：
- Wire 顺序照抄字段声明顺序：`store_uuid_lo`(u64)/`store_uuid_hi`(u64)/`candidate_id`(u64)/
  `highest_committed_journal_seq`(u64)/`kek_key_id`(u32)/`mac`(u8[32])，共 68 字节，新增
  `kSealJournalCommitWatermarkWireBytes = 68` + `static_assert(8+8+8+8+4+32 == ...)`。没有
  `format_version`/`total_bytes` 字段（不要照抄 Compaction 模板硬凑这两个字段，`SealIdWatermark`
  已是先例）。
- MAC 域（LE，无 padding）：`HMAC(KEK[kek_key_id], "HY-SEALJRNHW-v1" || store_uuid_lo ||
  store_uuid_hi || candidate_id || highest_committed_journal_seq || kek_key_id)`（照抄结构体自己的注释）。
- `peek_seal_journal_commit_watermark_kek_key_id`：偏移 `8+8+8+8=32`（有 `kek_key_id` 字段，decode
  前需要先按 key_id 解析 KEK）。
- **语义校验（P0-3 修订）**：decode 拒绝 `candidate_id == 0`——这个 id 由 `SealIdWatermark` 分配
  （`next_candidate_id` 起始于 1），0 从来不是合法的已保留 id。`highest_committed_journal_seq` **允许**
  为 0——结构体注释明确写"0 = none yet"，这是合法的初始状态（"这个 candidate 还没有任何 commit 过的
  journal entry"），**不要**对它加非零校验。
- **`UINT64_MAX` 边界（P1-2 修订，这版提示词新加）**：`highest_committed_journal_seq == UINT64_MAX`
  时 decode **必须允许**读出（不要拒绝）——与 `SealIdWatermark` 的 `next_candidate_id`/`next_request_id`
  对 `UINT64_MAX` 的处理方式同一个先例：一个 MAC 校验完全通过的 `UINT64_MAX` 状态代表这个 counter
  已经用尽，运维需要能诊断出这个状态（比如判断"这个 candidate 的 journal 已经不能再往前推进了"），
  不能因为数值很大就当成损坏拒绝。但这**不代表**未来允许有代码直接对一个 `UINT64_MAX` 的值做未检查的
  `+1`——那会无符号回绕到 0，是真正的 bug 来源。这轮的 codec 不实现任何写路径（没有
  reservation/推进 watermark 的函数），所以这条 fence 规则本身没有代码可写，边界如下：
  1. **reader（本 codec 文件）**：允许读出 `UINT64_MAX`，不允许在 decode 阶段以"数值太大"为由拒绝；
  2. **writer（未来某个负责推进 `highest_committed_journal_seq` 的函数）**：必须在 `+1` 之前
     fail-closed（推进前检查 `== UINT64_MAX` 即拒绝，不许回绕到 0）。
  这条规则在 codec 文件头部注释里明确写清楚，并列为**未来任何实现 journal watermark 推进逻辑的
  Slice 必须验收的一项**，不能被默认忽略。

**`SealJournalTombstoneWire`**（`durable_control_plane.hpp:858-879`，本轮从 `mac[32]`-only 升格为
真实字段）：
- Wire 顺序照抄偏移注释：`format_version`(u32，=1)/`total_bytes`(u32，=108)/`store_uuid_lo`(u64)/
  `store_uuid_hi`(u64)/`kek_key_id`(u32)/`candidate_id`(u64)/`journal_seq`(u64)/`entry_mac`(u8[32])/
  `mac`(u8[32])，共 108 字节（`kSealJournalTombstoneFormatVersion`/`kSealJournalTombstoneBytes` 已存在，
  不重新定义）。MAC 域：`HMAC(KEK[kek_key_id], "HY-SEALJRNTS-v1" || format_version || total_bytes ||
  store_uuid_lo || store_uuid_hi || kek_key_id || candidate_id || journal_seq || entry_mac)`
  （照抄 `:868-870`）。`peek_seal_journal_tombstone_kek_key_id`：偏移 `4+4+8+8=24`。
- **语义校验（P0-3 修订）**：decode 拒绝 `candidate_id == 0` 或 `journal_seq == 0`——`journal_seq`
  从 1 开始严格递增分配（`docs/BINANCE_PRIVATE_REST_L4_SPEC.md:5059`），0 不可能是任何真实 entry 的
  编号。注意与 `SealJournalCommitWatermark.highest_committed_journal_seq` 的规则**不同**——watermark
  的 0 是合法初始值，tombstone 的 0 永远非法，两者含义不同，不要类比错。
- **host struct 不是 wire layout**：108 字节里 u32 后接 u64 会有 C++ 对齐 padding，host `sizeof`
  几乎肯定不等于 108。禁止 `#pragma pack`/`reinterpret_cast` 序列化/`memcpy(sizeof)`/
  offsetof==disk offset/`static_assert(sizeof==108)`；唯一的 wire 权威是 encoder/decoder 里显式的
  逐字段 LE 读写（跟 `SealExportStartedWire` 升格一个套路）。ABI 测试删掉 `sizeof==32u` 那一行之后
  只断言 `is_trivially_copyable_v`/`is_standard_layout_v` + wire-byte-constant，不对 host sizeof
  /offsetof 下注。
- **`entry_mac` 的"明确不做"**：字段注释写"MUST equal the Applied / journal entry_mac"——这是
  **跨文件**一致性要求（要跟另一份 journal entry 记录的 mac 比对），单文件 decode 函数证明不了这件事，
  本 codec 只把它当作一个普通的 32 字节字段编解码，**不**在 decode 里验证这条规则。

**两个类型共同的 codec 规则**（都实现于新文件 `native/include/hengyuan/seal_journal_commit_tombstone_codec.hpp`，
一个文件装两个类型的 codec。Governance: L1，纯内存计算，无文件 I/O；结构参考
`seal_journal_precondition_codec.hpp`，同一套 `detail::write_u32_le`/`read_u32_le`/
`write_u64_le`/`read_u64_le`/`write_u8`/`read_u8`/`write_bytes`/`read_bytes` 原语来自
`durable_frame_codec.hpp`，`crypto::HmacSha256`/`crypto::constant_time_equal` 来自 `sha256.hpp`）：
- 自己定义 `SealJournalCommitTombstoneDecodeStatus` 枚举（`Ok`/`Truncated`/`UnknownVersion`/
  `TotalBytesInvalid`/`MalformedField`/`ChecksumMismatch`，不复用其它 codec 文件的枚举——这两个类型族
  没有实际耦合）。`SealJournalCommitWatermark` 没有 `format_version`/`total_bytes` 字段，其 decode
  只会用到 `Ok`/`Truncated`/`MalformedField`/`ChecksumMismatch`。
- `VerifiedSealJournalCommitWatermark`/`VerifiedSealJournalTombstoneWire`：私有构造函数，成员按值持有
  完整 struct（不保存输入/MAC/key span 的引用），所有函数 `noexcept`；decode 函数的
  `std::optional<VerifiedX>&` out 参数在任何失败路径都先 `out.reset()`，不允许部分填充。
- **MAC 比较之前先做语义校验**（`candidate_id`/`journal_seq` 非零检查），跟
  `compaction_intent_codec.hpp`/`seal_journal_precondition_codec.hpp` 已有的检查顺序一致——fail-fast
  的字段形状检查先于 MAC，MAC 检查是最后、唯一决定"是否可信"的门。
- **decoder 输入长度契约**：接受 `std::span<const std::byte>`，只要求 `in.size() >= kXxxWireBytes`
  （不够就 `Truncated`），只读取/认证前 N 字节，不关心调用者传入的 span 后面是否还有多余字节——这
  不是安全漏洞（MAC 只覆盖前 N 字节内容，附加垃圾字节不改变认证结果），"必须恰好 N 字节"这条更严格
  的契约属于未来 I/O 读取层。
- **写侧 shape gate（这版提示词新加的一条）**：两个 `encode_*` 函数**必须**在写入任何字节之前先调用
  对应的 `validate_*_shape()`（watermark 检查 `candidate_id != 0`；tombstone 检查 `candidate_id != 0
  && journal_seq != 0`）——语义非法直接返回 `0`（不写任何输出字节，不计算 MAC），成功才继续正常的
  逐字段 LE 写入 + HMAC。这是防止未来某个写路径不小心把语义非法的值签成"MAC 正确"的 durable record。

**明确不做**：真实 C/A（`.clr`/`.abd`）codec；receipt 概念；`raise_intent_phase()`；接入
`IntentStore`/`CandidateLease`/任何 manager；任何文件 I/O；`SealJournalOriginKey` 的 codec（该类型
是纯内存去重索引 key，两个字段没有 `mac[32]`，没有 wire 格式，不需要 codec）；`entry_mac` 的跨文件
一致性验证（见上）；`docs/SPEC_INVARIANTS.md` 的 ledger 状态翻 `[已实现]`（留给协调者合并两边工作
之后统一处理）；`tools/spec_xref_check.py` 的改动（同样是协调者统一处理的部分）。

**验收要求（未来 Slice 必须遵守，不能被默认忽略）**：任何实现 journal watermark 推进逻辑（对
`highest_committed_journal_seq` 做 `+1`）的 Slice，必须在 `+1` 之前对 `UINT64_MAX` fail-closed
（见上 P1-2 的 writer 边界），并以测试验收。

**实测证据（2026-08-11，协调者合并 Slice 2a+2b 后统一补入）**：
- test_seal_journal_commit_tombstone_codec.cpp（新建，28 个测试）：SealJournalCommitWatermarkCodec / 
  SealJournalTombstoneWireCodec / Peek 两个 / RefusesToEncodeSemanticallyInvalidInput 两个 / 合并
  属性测试（固定种子 2000 次迭代、长度 `trial % 200`、两个 decode 都跑、断言不崩溃 + 状态闭合 +
  失败时 out 为空 + 成功时重复调用结果一致）——负测试（MAC 正确但 candidate_id/journal_seq 为 0）
  用测试文件内部的 raw signer 辅助函数构造（生产 `encode_*` 现在会拒绝语义非法的输入）。
- `test_durable_control_plane_seal_journal_abi.cpp`：新增 `SealJournalCommitWatermark.WireByteConstant
  MatchesSpec`（`kSealJournalCommitWatermarkWireBytes == 68`）；原计划的 ShapeIsJustTheTrailerMac
  测试因 sizeof==32u 断言不再成立而改名为 WireByteConstantsMatchSpec（删掉 sizeof 断言、保留常量
  断言）；两个类型的 IsTriviallyCopyableStandardLayout 测试原样保留。
- native/CMakeLists.txt 注册新的 test_seal_journal_commit_tombstone_codec 目标（照
  test_seal_journal_precondition_codec 的四件套形状）。
- MSVC Release 全量 ctest（Slice 2a+2b 合并后的集成分支）：983/983。
- WSL2 GCC-14 Release（镜像 `ci-native.yml`，含 `HY_BUILD_DEMO=ON` 的全部二进制）：1010/1010。
- WSL2 ASan+UBSan（定向构建本轮四个相关 test 目标：
  test_seal_journal_commit_tombstone_codec/test_seal_export_migration_cleanup_abandon_codec/
  test_durable_control_plane_seal_journal_abi/test_durable_control_plane_seal_journal_started_abi，
  避开 WSL VM 全量 `HY_BUILD_DEMO=ON` ASan 构建已知的 OOM 问题）：102/102，无 ASan/UBSan 报告。
- TSan：本轮未重跑——两个切片都是纯内存 codec，不碰任何并发/线程代码，Slice 1 的先例（上面）已经
  确认本机 TSan 负控仍能检测注入的数据竞争，不为跟并发无关的改动重复这条验证腿。
- `spec_xref_check.py --quiet`：440 个符号、36088 个匹配点，全部可定位（新增两个 codec 头文件的
  SEARCH_FILES 注册；ledger 正文里若干处误用反引号包裹的非符号 prose——测试名 prose 引用、worktree
  目录名、记忆条目名——改成纯文本，不是真实的 spec/code drift）。
- `spec_enum_diff.py`：0 个新发现（`SealJournalCommitTombstoneDecodeStatus`/`SealStartedWireDecodeStatus`
  均已在代码中定义，跟 spec 无冲突）。

### Seal-journal Round E Slice 2b（SealExportStartedMigrationWire/SealStartedCleanupTombstoneWire/SealStartedAbandonWire durable-precondition codec）[已实现]

Round E Slice 1（上面）给"Round A"/"Round B"两个 Wire 类型集群里的 2 个类型
（`SealIdWatermark`/`SealExportStartedWire`）做了真实 codec。"Round B" 集群（`durable_control_
plane.hpp` 里 `SealExportStartedWire` 紧邻的三个姊妹类型，对应
`test_durable_control_plane_seal_journal_started_abi.cpp` 覆盖的测试文件边界）还有三个仍是
`mac[32]`-only：`SealExportStartedMigrationWire`（`.mig`）、`SealStartedCleanupTombstoneWire`
（`.clr`）、`SealStartedAbandonWire`（`.abd`）。这一轮（Slice 2b）给这三个类型做同样的
encode/decode/MAC 验证 codec，跟 Slice 1 一样的governance（L1，纯内存计算，无文件 I/O，不接入
`IntentStore`/`CandidateLease`/任何 manager，不做 receipt，不做 `raise_intent_phase()`）。

**并行开发说明**：这一轮跟另一个"Round A"集群（`SealJournalCommitWatermark`/
`SealJournalTombstoneWire`，Slice 2a）并行开发，各自在独立的 git worktree
（hengyuan_v2_slice2b/hengyuan_v2_slice2a）里进行，避免共享 checkout 导致互相打断工作目录
（上一轮 Round E Slice 1 + 形式化建模那次并行工作真实发生过两次分支切换互相干扰，详见记忆
project_shared_workdir_branch_collision）。`tools/spec_xref_check.py` 的注册和这个 ledger
条目从 `[计划中]` 翻成 `[已实现]`，都统一放到两边合并之后由协调者做，不在各自轨道自己的 commit
里做。

**字段表**（已从 `durable_control_plane.hpp:1007-1159` 核实，不是猜的）：

- `SealExportStartedMigrationWire`（208 字节）：`format_version`(u32)/`total_bytes`(u32)/
  `store_uuid_lo`(u64)/`store_uuid_hi`(u64)/`candidate_id`(u64)/`request_id`(u64)/
  `legacy_kek_key_id`(u32)/`v2_kek_key_id`(u32)/`legacy_file_digest`(u8[32])/
  `v2_file_digest`(u8[32])/`legacy_mac`(u8[32])/`v2_mac`(u8[32])/`mac`(u8[32])。MAC 域用
  `v2_kek_key_id`：`HMAC(KEK[v2_kek_key_id], "HY-SEALSTARTMIG-v2" || format_version ||
  total_bytes || store_uuid_lo || store_uuid_hi || candidate_id || request_id ||
  legacy_kek_key_id || v2_kek_key_id || legacy_file_digest || v2_file_digest || legacy_mac ||
  v2_mac)`。peek 对 `v2_kek_key_id`，偏移 `4+4+8+8+8+8+4=44`。
- `SealStartedCleanupTombstoneWire`（304 字节，23 个字段）：`format_version`/`total_bytes`/
  `store_uuid_lo`/`store_uuid_hi`/`candidate_id`/`request_id`/`kek_key_id`/`started_kind`(u8)/
  `present_mask`(u8)/`phase`(u8)/`reserved0`(u8)/`source_generation`/`baseline_tip_seq`/
  `baseline_tip_mac`/`baseline_key_id`/`new_generation`/`new_final_seq`/`new_final_tip_mac`/
  `new_key_id`/`content_root`/`digest_L`/`digest_V`/`digest_M`/`mac`。MAC 域见
  `durable_control_plane.hpp:1095-1101`。
- `SealStartedAbandonWire`（192 字节，17 个字段）：`format_version`/`total_bytes`/
  `store_uuid_lo`/`store_uuid_hi`/`candidate_id`/`request_id`/`kek_key_id`/`started_kind`(u8)/
  `abandon_reason`(u8)/`present_mask`(u8)/`phase`(u8)/`source_generation`/`baseline_tip_seq`/
  `baseline_tip_mac`/`baseline_key_id`/`content_root`/`digest_C`/`mac`。MAC 域见
  `durable_control_plane.hpp:1149-1153`。

**落地位置**：新建 `native/include/hengyuan/seal_export_migration_cleanup_abandon_codec.hpp`。
自己的 `SealStartedWireDecodeStatus` 枚举（`Ok`/`Truncated`/`UnknownVersion`/
`TotalBytesInvalid`/`MalformedField`/`ReservedNonzero`/`ChecksumMismatch`，不复用 Slice 1 的
`SealJournalPreconditionDecodeStatus`——两个类型族没有实际耦合）。

**Decode gate 顺序**：长度 gate（`in.size() >= kXxxWireBytes`，不够 → `Truncated`）→
`format_version`/`total_bytes` 校验（不等于活动版本 → `UnknownVersion`；`total_bytes` 不等于
对应常量 → `TotalBytesInvalid`）→ 其余字段 LE 解码 → `validate_*_shape()` 语义校验（失败 →
`MalformedField`/`ReservedNonzero`）→ HMAC 比较（失败 → `ChecksumMismatch`）→ 构造
`VerifiedX`。这不是"MAC 已经覆盖所以能省略"的检查——同一把 KEK 签出的、来自未来 ABI 版本或
写错的 producer 的字节，MAC 仍然可能正确；decoder 如果只按当前固定偏移硬解，会把不同版本的
字节错误解释成当前字段的值，破坏"升级 fail-closed"这条边界。

**`validate_*_shape()` 规则（MAC 比较之前跑，fail-fast，跟 `compaction_intent_codec.hpp`/
`seal_journal_precondition_codec.hpp` 已有的检查顺序一致）**：

- 三个类型均要求 `candidate_id != 0 && request_id != 0`——这些 id 全部由 `SealIdWatermark`
  分配（`next_candidate_id{1}`/`next_request_id{1}` 起始于 1），0 从来不是合法的已保留 id。
- `SealExportStartedMigrationWire`：无额外语义校验（没有 topology/phase 结构）。
  `legacy_file_digest`/`v2_file_digest`/`legacy_mac`/`v2_mac` 是密码学输出，不加"不能全零"的
  通用拒绝——密码学输出理论上可以是零，只有协议明确规定某个 bit 情况下必须全零时才检查，这几
  个字段没有这种规定。
- `SealStartedCleanupTombstoneWire`：
  - `started_kind ∈ {kSealStartedKindNativeV2, kSealStartedKindMigratedV2}`；
  - `present_mask` 必须严格等于 `started_kind` 对应的闭合集合——`durable_control_plane.hpp:
    1058` 自己的注释"bit0=L, bit1=V, bit2=M at authorize time"，
    `docs/BINANCE_PRIVATE_REST_L4_SPEC.md:3985-3989`"L is v2...V/M/C absent →
    NativeV2Started"确认 NativeV2 的文件集合就是 {L}——present_mask 是"at authorize time"的
    快照，CREATE_NEW 只发生一次、发生在任何 unlink 之前：`started_kind==NativeV2` 时
    `present_mask==0b001`；`MigratedV2` 时 `==0b111`；其它组合 `MalformedField`；
  - `phase ∈ [kSealStartedCleanupPhaseAuthorized, kSealStartedCleanupPhaseClrPending]`
    （0..4，范围检查跟 `is_legal_generation_transition` 同一个套路）；
  - `reserved0 == 0`（`ReservedNonzero`）；
  - `source_generation != UINT32_MAX && new_generation == source_generation + 1`——这是同一个
    wire 内部两个字段的代数关系（不是跨文件比对，`docs/BINANCE_PRIVATE_REST_L4_SPEC.md:5084`
    "new_generation = Started.new_generation (== source_generation+1 for legal compaction;
    UINT32_MAX refused earlier)"确认这条关系式），溢出防护用无符号显式 guard；
  - **digest_L/digest_V/digest_M 的 canonical-zero 规则**：`durable_control_plane.hpp:1072`
    自己的注释只给 `digest_L` 写了"or zeros if bit0 clear"，`digest_V`/`digest_M` 没有单独的
    同款注释——但三者结构上是同一类字段（`.clr` 的这三个 digest 都是"CREATE_NEW 时从已认证的
    Started 记录拷贝的摘要"，`docs/BINANCE_PRIVATE_REST_L4_SPEC.md:4025`"copy proof fields +
    digests + kind/mask from admitted Started"；NativeV2Started 本身只有 L，V/M 在磁盘上不
    存在——既然 Started 侧根本没有 V/M 可供拷贝，`.clr` 里对应的 digest_V/digest_M 唯一合理的
    canonical 值就是全零，是把已经写明的模式套用到结构相同的另外两个字段，不是发明新规则）：
    `started_kind==NativeV2` 时 `digest_V`/`digest_M` 必须全零；`MigratedV2` 时不检查（三个
    digest 都对应"文件存在"，密码学输出理论上仍可以是零）。
  - **明确不做**：所有"`== Started.X`"标注的字段（`baseline_tip_seq`/`baseline_tip_mac`/
    `baseline_key_id`/`new_final_seq`/`new_final_tip_mac`/`new_key_id`/`content_root`）——
    需要读另一份 `SealExportStartedWire`/bridge 记录才能验证，单文件 decode 证明不了，明确
    排除；`phase` 单调递增，同样排除。
- `SealStartedAbandonWire`：
  - `started_kind ∈ {1,2}`；
  - `present_mask` 低三位（L/V/M）必须严格等于 `started_kind` 对应集合（同上推导，
    `docs/BINANCE_PRIVATE_REST_L4_SPEC.md:3303`同款注释）；bit3（C）可以是 0 或 1（两者都
    合法——`docs/BINANCE_PRIVATE_REST_L4_SPEC.md:436`/`4092-4093`明确 A0 时 no-C:
    `present_mask.C=0`+`digest_C=0`，with-C: `bit3=1`+真实摘要，两条路径都合法）；高 4 位
    必须是 0；
  - `bit3(C)==0` 时 `digest_C` 必须全零——唯一一条"必须全零"的规则，直接来自
    `docs/BINANCE_PRIVATE_REST_L4_SPEC.md:436`/`4092-4093`的显式规定；`bit3==1` 时
    digest_C 是否等于真实 C 文件内容摘要是跨文件比对，明确排除；
  - `abandon_reason == kSealStartedAbandonReasonNotFound`（代码库目前只定义这一个值，注释
    写法读起来像封闭枚举）；
  - `phase ∈ [kSealStartedAbandonPhaseAuthorized, kSealStartedAbandonPhaseAbdPending]`
    （0..7）；
  - **明确不做**：`baseline_tip_seq`/`baseline_tip_mac`/`baseline_key_id`/`content_root` 的
    跨文件一致性；phase 单调性；bit3=1 时 digest_C 与真实文件的比对。

**写侧 shape gate**：三个新 `encode_*` 函数在写入任何字节之前先调用对应的
`validate_*_shape()`——语义非法直接返回 `0`（不写任何输出字节，不计算 MAC）。**已知遗留**：
Slice 1 已经合并的 `encode_seal_id_watermark_wire`/`encode_seal_export_started_wire` 目前
仍是"无条件写入并签 MAC，shape 只在 decode 时验证"，没有这个 gate——本轮不回头改 Slice 1
代码（避免范围蔓延），只在这里记一笔：未来如果要接入真实写路径，需要先给这两个 Slice 1
encoder 也补上同款 gate。

**本轮明确不做**：真实文件 I/O；`SealJournalOriginKey` 的 codec（内存去重 key，没有
`mac[32]`，不需要）；`SealJournalIntakeCloseControl`/`SealJournalIntakeCloseProducerSlot` 的
codec（RAM-only atomic 控制块，非 durable）；Fuzz 基础设施（2000 次随机字节属性测试保留，但
不替代真正的 fuzz——这轮的 parser 处理固定、可信的本地 sidecar 格式，fuzz 标记
NEEDS_EVIDENCE，不是这轮发布阻断项）；TLA+（纯 encode/decode，没有新的并发状态机或持久化
写路径，不为了"覆盖率"造模型）。

**实测证据**：Slice 2a 与 Slice 2b 由协调者在同一次合并（`codex/round-e-slice2-integration`）后
统一验证，实测数字记在上面"Seal-journal Round E Slice 2a"条目的"实测证据"小节——两边共用同一套
MSVC/WSL2/ASan+UBSan 验证腿，不重复记录。

### Seal-journal Round E breadcrumb L2 loaders（7 个 durable-precondition 类型的真实只读文件
I/O）[已实现]

Slice 1/2a/2b（上面）给 `SealIdWatermark`/`SealExportStartedWire`/`SealJournalCommitWatermark`/
`SealJournalTombstoneWire`/`SealExportStartedMigrationWire`/`SealStartedCleanupTombstoneWire`/
`SealStartedAbandonWire` 七个类型都做了真实 L1（纯内存，MAC 验证）codec。Round D 的"边界"小节
（本文档"Seal-journal Round D"条目）早就写明：receipt 概念 / `raise_intent_phase()` 生产 API /
manager 接入，必须等这些真实 codec **都**存在**之后**才能安全开放——现在满足了这个前提，但下一步
不是直接跳去做 phase-advancement API。

**为什么不直接做 receipt/raise_intent_phase()/manager**：`CandidateLease`/`IntentStore`
（Round D，唯一已经落地的 L2 写路径）自己的 ledger 记录了 6 轮外部 Architect 审查、前 5 版全部被
拒的真实历史（本文档"Seal-journal Round D"条目"第一版"到"第六版"）。拒绝理由包括：可伪造的
evidence 对象、`raise_intent_phase()` 本身就是同一个问题换皮、ID 生命周期规则自相矛盾、TOCTOU、
handle 通过 public accessor 泄漏导致 UAF、写方法接受任意字符串文件名导致路径穿越、`release()`
没有 owner-thread 检查。这些全部是 phase-advancement/manager 级别的设计问题，需要单一权威反复
审查才收敛，不适合分给互不通气的多方并行做。

**这一轮做什么**：receipt/manager 逻辑要用的"读取一份已经在磁盘上的 durable precondition 记录"
这个能力本身还不存在（之前全是 L1 codec，没有真正的文件 I/O）。这一轮只做**只读** L2 I/O——不涉及
Round D 那 5 次被拒设计里任何一个写路径特有的问题（可伪造 evidence / ID 生命周期 / 路径穿越写 /
release 无 owner 检查全部是写语义）。仍然**明确不做**：receipt 概念、`raise_intent_phase()`、
`IntentStore`/`CandidateLease`/任何 manager 的 phase-advancement 接入、任何写方法。

**关键架构发现（阻塞性，已解决）**：起初设想给 `SealIdWatermark`/`SealExportStartedWire`/M/C/A
五个类型新建一个独立的 SealBreadcrumbLease 类（这个类从未落地，只是被否决的设计方案名字）。
这是错的——
`docs/BINANCE_PRIVATE_REST_L4_SPEC.md:3152-3163` 的文件名列表（"Filenames (breadcrumb dir) —
round-56/57/64"）把 `seal-export-started`/`.v2`/`.mig`/`.clr`/`.abd` 和
`compaction-candidate-intent`/`.x1`/`.xgc`（Round D 已经在管的三个文件）列在**同一个目录**里，
逐字面确认无疑。如果新建一个独立的 lease 类去开同一个物理目录，会在 Round D 已有的锁文件
（`compaction-candidate.lock`）之外产生一套完全不协调的第二把锁——两个类各自的 owner-thread/
fenced 状态互相看不见对方，等于在类间层面重新制造 Round D 六轮审查专门要消灭的那类协调漏洞。
**决定**：不新建 breadcrumb 类，直接扩展 `CandidateLease`（`compaction_lease.hpp`）本体，复用它
已经审查过、已经在生产可用的 handle/锁/atomic 机制，新增 6 个 friend-only 定长只读方法（类/文件
名不改，保留六轮审查历史的最小 diff）。`SealJournalCommitWatermark`/`SealJournalTombstoneWire`
所在的 `seal-journal/<store_uuid_lo_hex16><store_uuid_hi_hex16>/`
（`durable_control_plane.hpp:750`/`871`、`BINANCE_PRIVATE_REST_L4_SPEC.md:4392`）是另一个、
名字明确不同的目录，这个确实需要一个新的独立类：`SealJournalStoreLease`（新文件
`seal_journal_store_lease.hpp` + `seal_journal_store_io.hpp`，只读子集，不
`#include compaction_breadcrumb_io.hpp`——那个文件头注释明确写死"DO NOT include this file from
anywhere except compaction_lease.hpp"，这个边界不动，`seal_journal_store_io.hpp`是独立、只读的
重复实现，不是耦合）。

**`SealIdWatermark` 文件名（新增决定，不是 transcribe）**：跟 L/V/M/C/A 五个类型不同，
`SealIdWatermark` 在整个仓库/spec 里之前**没有任何字面量文件名**。这一轮把它定为
`seal-id-watermark`（`ValidatedArtifactName::for_seal_id_watermark()`），跟其余 kebab-case
命名一致，作为这一轮的设计决定明确记录，不是从既有契约里抄出来的。

**`kek_key_id` 契约**：`SealIdWatermark` 的 wire 里没有 `kek_key_id` 字段、没有 peek 函数
（跟本仓库其它六个类型都不同）——调用方必须显式传入 `kek_key_id`，绝不能加"当前 active key"
兜底（那正是 Round D 第二版被拒的漏洞在 `KeyRing` 层面的翻版；`KeyRing::pin_active_key()` 已经
因为这个确切原因被移除）。Module 1（下面）的 `SealIdWatermarkLoader::load()` 必须把 `kek_key_id`
作为显式参数。

**5 模块划分（协调者 + 4 个独立外包，完整拆解见协调者本地计划文档，未入库）**：
- **模块 0（协调者，本条目状态为 [进行中] 期间已落地的部分）**：`CandidateLease` 新增 6 个
  friend-only 方法（`read_seal_id_watermark`/`read_seal_export_started`（L/V 用
  `legacy_or_greenfield` 布尔选择文件名，同一个方法，不是两个）/`read_seal_export_started_migration`/
  `read_seal_started_cleanup_tombstone`/`read_seal_started_abandon`）；`ValidatedArtifactName`
  新增 5 个对应 factory；新建 `SealJournalStoreLease`（`read_seal_journal_commit_watermark`/
  `read_seal_journal_tombstone` 两个 friend-only 方法）。Friend 类名冻结（其余模块必须原样使用，
  不得自行更名）：`SealIdWatermarkLoader`/`SealExportStartedLoader`/
  `SealExportStartedMigrationLoader`/`SealStartedCleanupTombstoneLoader`/
  `SealStartedAbandonLoader`（`CandidateLease` 的友元）、`SealJournalCommitWatermarkLoader`/
  `SealJournalTombstoneLoader`（`SealJournalStoreLease` 的友元）。测试通过
  `hy::test_only::CandidateLeaseSealBreadcrumbTestAccess`/
  `hy::test_only::SealJournalStoreLeaseTestAccess` 两个协调者自用的 test-only friend 驱动
  （生产代码不 include，只有对应测试文件用）——因为下面 4 个模块的真实 loader 类在这一步落地时
  还不存在。
- **模块 1-4（外包，尚未落地，本条目 [进行中] 状态直到全部并入才翻 [已实现]）**：模块 1 =
  `SealIdWatermarkLoader` + `SealExportStartedLoader`；模块 2 = `SealJournalCommitWatermarkLoader`
  + `SealJournalTombstoneLoader`（后者依赖前者读出的 `highest_committed_journal_seq` 才知道该
  扫哪些 `journal_seq`，不是互相独立）；模块 3 = `SealExportStartedMigrationLoader` +
  `SealStartedCleanupTombstoneLoader`；模块 4 = `SealStartedAbandonLoader`。四个模块互相之间
  零依赖，只依赖模块 0 已经冻结的方法签名 + 已经合并的 L1 `decode_*` 函数；聚合函数
  `load_all_breadcrumb_preconditions()` 由协调者在四个模块都落地后自己写（需要同时知道 1/3/4
  三个模块各自的返回类型，故意不下放，避免破坏"互相零上下文"）。

**验证（模块 0-4 + 协调者聚合函数全部并入后的最终实测，2026-08-12）**：
- `test_compaction_lease.cpp` 新增 SealBreadcrumbLoaders/SealBreadcrumbLoadersDirectoryFencing
  测试套件（round-trip、NotFound、WrongSize、NotHeld、WrongOwner，以及证明"扩展 CandidateLease
  而非新建"这个决定本身成立的关键测试——目录 rename/recreate 触发的 sticky fence 对新方法和
  Round D 原有方法一视同仁，POSIX-only，Windows 上该场景结构性不可达的理由跟
  `test_compaction_intent_store.cpp` 的 IntentStoreDirectoryFencing 测试套件完全一致）；新建
  `test_seal_journal_store_lease.cpp`，同款生命周期 + fencing 覆盖，外加多 candidate/多 seq
  共享同一目录的场景（证明"per-store not per-candidate"这个容易被误读的性质）。
- Modules 1-4（`test_seal_id_watermark_export_started_loader.cpp`/
  `test_seal_journal_commit_tombstone_loader.cpp`/`test_seal_started_migration_cleanup_loader.cpp`/
  `test_seal_started_abandon_loader.cpp`）各自独立交付，复核后发现两处需要修的问题：
  (1) Module 2 的 `SealJournalCommitWatermarkLoader`/`SealJournalTombstoneLoader` 头文件
  在 `hy` 命名空间里定义了自己的 `enum class LoadStatus`，跟 Module 1/3/4 复用的
  `hy::LoadStatus`（来自 `compaction_intent_store.hpp`）同名——两者字段集合确实不同
  （`StoreDirFenced` vs `CandidateFenced`，语义上不该合并），但同名会在任何同时
  `#include` 两边的翻译单元里造成重定义编译错误（协调者聚合函数正是这样的翻译单元）。
  修复：重命名为 `SealJournalStoreLoadStatus`，不复用 `hy::LoadStatus`。
  (2) Module 1 的 `SealExportStartedLoader` round-trip 测试对 `std::uint8_t[32]` 字段
  （`baseline_tip_mac`/`new_final_tip_mac`/`content_root`）用 EXPECT_EQ 直接比较——C
  数组退化成指针比较地址而非内容，测试恒定失败（无论产品代码是否正确）。修复：改用
  `std::memcmp`，跟本仓库其它 mac[32] 字段的既有测试写法一致。
- 协调者新建 `seal_journal_breadcrumb_precondition_aggregate.hpp`
  （`load_all_breadcrumb_preconditions()`），只组合 Modules 1/3/4（breadcrumb 目录，同一个
  `CandidateLease`），不含 Module 2（`seal-journal/<store_uuid>/` 是不同目录，用
  `SealJournalStoreLease`，混进同一个函数会模糊这轮 ledger 条目特意保留的目录边界区分）；
  新建 `test_seal_journal_breadcrumb_precondition_aggregate.cpp` 验证组合本身（每个字段的
  状态互相独立、没有提前 return）。
- MSVC Release 全量 ctest：1084/1084（`SealIdWatermarkLoader.DirectoryIdentityChangeThen
  StickyFenceAreDistinct` 之外的两个 fencing 测试都标了 `#ifndef _WIN32`，1 个 skip 是
  预期行为，理由跟 IntentStoreDirectoryFencing 的既有 POSIX-only 说明完全一致）。
- WSL2 GCC-14 Release（镜像 `ci-native.yml`，含 `HY_BUILD_DEMO=ON` 全部二进制，两个
  POSIX-only fencing 测试这里真的会跑）：1111/1111。
- WSL2 ASan+UBSan（定向构建本轮全部相关 test 目标：test_compaction_lease/
  test_compaction_intent_store/test_seal_journal_store_lease/
  test_seal_id_watermark_export_started_loader/test_seal_journal_commit_tombstone_loader/
  test_seal_started_migration_cleanup_loader/test_seal_started_abandon_loader/
  test_seal_journal_breadcrumb_precondition_aggregate，避开 WSL VM 全量
  `HY_BUILD_DEMO=ON` ASan 构建已知的 OOM 问题）：123/123，无 ASan/UBSan 报告。
- WSL2 TSan：`CandidateLease` 本体被改了，负控 tsan_control_relaxed_ring 重新确认仍然以
  非零退出码报出 `WARNING: ThreadSanitizer: data race`（本机 TSan 检测能力未失效）；
  test_compaction_lease（含新的 SealBreadcrumbLoaders/跨进程互斥测试）在 TSan 下全部
  通过，未发现新的数据竞争。
- `spec_xref_check.py --quiet`：460 个符号、38155 个匹配点，全部可定位（新注册
  `seal_journal_store_lease.hpp`/`seal_journal_store_io.hpp`/四个模块的 loader 头文件/
  聚合头文件；ledger 正文修了几处误用反引号包裹非符号 prose 的地方，同 Slice 2a/2b 的
  同类修复）。
- `spec_enum_diff.py`：0 个新发现。

### Seal-journal Round E receipt + raise_intent_phase()（Building->Reserved）[已实现]

Round E breadcrumb L2 loaders（上面）落地后，receipt 概念 / `raise_intent_phase()` 的前提（7 个
durable-precondition 类型都有真实 L1 codec + L2 只读 I/O）第一次全部满足。这一轮做 Round D 六轮
审查刻意排除的那类写路径——Intent phase 推进——但只做 Building→Reserved 一条边，其余三条边
（Reserved→StartedPublished / StartedPublished→{PostSealFinalizing,AbandonFinalizing}）推迟到
这一条边真正落地、复核通过之后再逐条设计，不比照 Round D 五版被拒历史里"一次性设计全部写路径"
那类失败模式。

**三轮对抗性审查收敛出的设计（协调者本地 scratchpad，未入库，`receipt_raise_intent_phase_design_
{v1,v2,v3}.md`）**：
- v1（四条边全设计）被查出三处真实 bug：`StartedPublished→PostSealFinalizing`/`AbandonFinalizing`
  两条边的字段映射表比对了 `CompactionCandidateIntentWire` 根本没有的字段、`phase >=
  kSealStartedCleanupPhaseAuthorized`（== 0）恒真死代码、`AbandonFinalizing` 边接受 `GenGone`
  过宽（`GenGone` 不代表 tip 已重新核对，只有 `ResumeAuthorized` 代表）。
- v2 收窄到只做 Building→Reserved，修正上述三处（推迟另外三条边，不是修复后仍然一次性做完）；
  同时诚实记录 `friend class hy::IntentPhaseAdvancer` 授予的是对 `CandidateLease` **整个类**
  私有面的编译期访问权（C++ friend 是类粒度不是方法粒度），不是这版设计能消除的风险。
- v3 修 v2 唯一未过关的一项：`.x1` 写入的幂等重试直接复用 `write_validated_no_replace`/`_win`
  本身的语义，但没配上 `IntentStore::genesis_provenance_memory_*` 那套同进程 provenance-memory
  防护——Windows 上首次写入可能返回 `PublishedNamespaceUncertain`，崩溃重试会看到"文件已存在且
  字节相同"就误判 `DurablyPublished`，违反 L4 spec"Forbidden: Intent REPLACE without prior
  durable matching `.x1`"。修复：`IntentPhaseAdvancer` 新增跟 `genesis_provenance_memory_*`
  同款的 `X1WriteProvenanceMemory`（键为 build_nonce+transition_seq+encoded bytes，而非
  GenesisRequest）。v3 同时钉死两个开放问题：`raise_intent_phase(build_nonce)` 只接受
  `build_nonce`（不接受裸 `to_phase`，不接受 candidate_id/request_id 参数——两个 id 完全由这次
  调用内部从新鲜读取的 `SealIdWatermark`（`next_candidate_id - 1`/`next_request_id - 1`）派生，
  见下面"实现层面对 watermark 严格 == 判断的落地方式"）；`SealIdWatermarkLoader::load()` 的
  `kek_key_id` 从当前 Intent 自己的 `kek_key_id` 字段读，不另外传参。

**实现层面对 watermark 严格 `==` 判断的落地方式（v3 之后、写代码时才发现需要明确记录的一点）**：
设计文档的字段映射表写的是"`next_candidate_id == candidate_id + 1`"，隐含 candidate_id 是一个
独立获得、可能过期的值。但 v3 把 `raise_intent_phase()` 的参数收窄到只有 `build_nonce` 之后，
candidate_id/request_id 不再是调用方传入的独立值——`IntentPhaseAdvancer` 直接把这次读到的
watermark 的 `next_candidate_id - 1`/`next_request_id - 1` 当成要绑定的 id。这让"严格 ==
判断"在实现里体现为"永远用最新一次读取派生"，不是"比较两个独立获得的值"——原设计文档里
"严格 == 不是 >"这条分析结论仍然成立（排除了"watermark 已经继续往前推了好几个"这种场景被放行
的风险），只是承载它的机制从"一次显式比较"变成了"派生方式本身"。诚实记录这个差异，不假装
按字面实现了一次独立比较。

**明确不做（跟 v1/v2/v3 一致）**：`.xgc`/GC 授权（Round F）；journal drain-completeness 前置
检查；Reserved→StartedPublished 及之后任何边；`SealIdWatermark` 本身的**写入**（`raise_intent_
phase()` 只读取、绑定已经 durable 的 watermark 状态，不负责让它变成 durable——本仓库目前没有任何
代码路径写 `SealIdWatermark`，这是这一轮明确划定在范围外的前置依赖，真实部署前必须先有）。

**运营范围（用户已确认，2026-08-15）**：这一轮**只做到"类存在、测试证明逻辑对"**，不接入任何
真实会被调用的生产代码路径——`Reserved→StartedPublished`/PreSeal-abandon 清理路径都还不存在，
一旦真实调用会永久卡住 candidate 目录和已分配的 id（跟 spec 自己写明的"crash 后 id 永久消耗"
同一类不可逆），要清理只能靠仓外人工手段。

**交付物**：
- `compaction_lease.hpp`：新增 `write_x1_frame_no_replace()`/`replace_intent_phase()` 两个
  friend-only 写方法（`CandidateLease` 有史以来第 2/3 个写方法，第 1 个是 Round D 的
  `create_intent_genesis_no_replace()`），新增 `friend class hy::IntentPhaseAdvancer`
  （第 8 个 friend）。`replace_intent_phase()` 需要 REPLACE 语义（Round D 的 genesis 写入
  一直是 CREATE_NEW-only，这个仓库历史上第一次需要"覆盖已存在文件"这个原语）：新增
  `windows_native_io.hpp::rename_with_replace()`（`ReplaceIfExists=TRUE` 版
  `rename_no_replace()`）、`compaction_breadcrumb_io.hpp::write_validated_replace()`（POSIX，
  普通 `renameat()` 本身已经是原子 replace，不需要 no-replace 那套 renameat2/linkat 回退，
  也没有 byte-compare-on-collision 分支——REPLACE 没有"already exists"这个失败态可以区分）、
  `compaction_lease.hpp` 内 `write_validated_replace_win()`（组合 helper，镜像
  `write_validated_no_replace_win()` 结构）。
- 新文件 `intent_phase_advancer.hpp`：`PhaseAdvanceStatus` 枚举、`SealIdWatermarkAdvanceReceipt`
  （私有构造 + `IntentPhaseAdvancer` 唯一 friend，不作为跨调用对象暴露——receipt 生产+消费在
  同一次 `raise_intent_phase()` 调用内完成，关闭 TOCTOU 窗口）、`IntentPhaseAdvancer` 本体
  （构造接收 `CandidateLease&`/`KeyRing&`，复用同一把已审查过的锁，不新开）。`raise_intent_
  phase(build_nonce)`：读取现有 Intent（必须 Building 且 build_nonce 匹配；已经 Reserved 及以后
  且 build_nonce 匹配则返回 `AlreadyAtOrPastTargetPhase`，幂等安全）→ 读取+MAC 验证
  `SealIdWatermark` receipt → 派生 candidate_id/request_id → 复用既有
  `validate_intent_transition()` 做语义校验（不重新实现 ID 生命周期/immutable 字段/chain 规则）
  → `write_x1_frame_no_replace()`（带 `X1WriteProvenanceMemory` 幂等重试防护）→ 确认 durable
  后才 `replace_intent_phase()`。
- 新测试 `test_intent_phase_advancer.cpp`：成功路径（watermark 派生 id 正确绑定）、`.x1` 先于
  Intent REPLACE durable 的顺序验证、同实例重试返回 `AlreadyAtOrPastTargetPhase`、
  ForeignBuildNonce/IntentNotFound/WatermarkNotFound/WatermarkCorrupt（含 watermark 全零场景，
  见下面"验证"小节的说明）/WatermarkForeignStore/LeaseNotHeld 各类拒绝路径。`SealIdWatermark`
  无生产写入路径，测试用裸文件 I/O 直接种一份 watermark（不经过 lease，因为只读方法才是
  friend-gated，写字节本身不需要）。

**验证（2026-08-15）**：
- MSVC Release 全量构建：0 warning（`/W4`）。全量 ctest：1093/1093（1 个既有 POSIX-only fencing
  skip，跟既有说明一致）。过程中发现并修了两处自己的 bug：测试 fixture 把 watermark 写到了
  错误文件名（`compaction-id-watermark`，应为 `ValidatedArtifactName::for_seal_id_watermark()`
  实际返回的 `seal-id-watermark`）；`IntentPhaseAdvancer` 里一段
  `next_candidate_id/next_request_id == 0` 检查是死代码——`decode_seal_id_watermark_wire()`
  自己已经在解码阶段拒绝零值（Round E Slice 1 的 allocator-safety 检查），这一步永远不可达，
  删除并把 watermark store_uuid 不匹配的状态从原先设想的"WatermarkNotYetAdvanced"改名为更准确的
  `WatermarkForeignStore`（不再跟一个已经不可能出现的场景共用同一个名字）。
- WSL2 GCC-14 Release（镜像 `ci-native.yml`，`HY_BUILD_DEMO=ON`）：1122/1122。
- WSL2 ASan+UBSan：全量 `HY_BUILD_DEMO=ON` ASan 构建在这台 WSL VM 上有已知 OOM 问题（跟
  breadcrumb loaders 那轮完全一致的限制），改用同一个规避方式——只构建本轮相关的 9 个测试目标
  （test_compaction_lease/test_compaction_intent_store/test_intent_phase_advancer/
  test_seal_journal_store_lease/四个 loader 测试/test_seal_journal_breadcrumb_precondition_
  aggregate），`-DHY_BUILD_DEMO=OFF`：92/92，无 ASan/UBSan 报告。
- WSL2 TSan：`ctest -L concurrency`：58/58。两个负控
  （tsan_control_relaxed_ring/tsan_control_export_worker_dual_consumer）均以非零退出码正确
  报出 `WARNING: ThreadSanitizer: data race`（本机 TSan 检测能力未失效）。验证过程中一次因
  WSL VM 瞬时中断导致的构建被杀掉，留下一个 0 字节的 tsan_control_export_worker_dual_consumer
  可执行文件（增量构建系统没能感知到这是被杀掉的半成品，误判"已经是最新"）——删除后强制重新
  link 即恢复正常；记录下来是因为这跟真正的代码 bug表现相似（负控没报错），必须先排除环境因素
  再下结论，不能直接假设"负控没触发 = 代码有问题"或反过来"退出码 0 = 一切正常"（这次 WSL
  外层脚本本身的退出码在这次环境中断后也不可靠，靠读实际 ctest/日志内容而非退出码本身确认结果，
  跟本轮更早发现的"exit code 经过 `| tail` 管道会被掩盖"是同一类教训）。

**同轮并行派发的两份独立产出（跟上面的 `IntentPhaseAdvancer` 实现互相零文件交集，按"下一轮
2-模型并行派发协议"隔离 worktree 完成，协调者复核后一并整合进本条目，不单开 ledger 条目）**：
- **Grok 4.6**：新增 `formal/RoundEFDesignReceiptVerified.tla`（+ .cfg / _liveness.cfg 两个模型
  检查配置）——`RoundEFDesign.tla`（未来设计参考模型，跟生产代码无可追溯关系）的独立姊妹模型，
  不修改原文件。新增 receiptVerified BOOLEAN 变量，按"消费型"（不是单调）建模：VerifyReceipt
  置真，`Transition` 要求为真后立即消费回假——跟 `IntentPhaseAdvancer` 真实实现里"receipt 只在
  `raise_intent_phase()` 一次调用内生产+消费，不跨调用持久化"这条设计决定同构。协调者用 TLC
  独立重跑全部结果，与 Grok 报告完全一致；并额外做了一次这个仓库一贯的"控制必须失败"验证
  （去掉 receiptVerified 守卫，确认 TLC 报出预期的不变量违反）——未发现问题，无需修复。
- **DeepSeek V4 Flash**：新增 `native/src/seal_journal_cross_file_audit.cpp`（只读诊断工具，
  非生产代码路径，从不获取 lease，只用 plain std::ifstream）——扫描一个构造出的 fixture breadcrumb
  目录，报告 92 条跨文件 MUST-equal 规则（entry_mac 等字段必须在多个文件间一致）的
  Verified/Violated/N/A 状态，喂给未来字段映射表的实证基础；`--self-check` 模式跑满 97 个
  单点注入 + 4 个 clean 场景的完整矩阵。协调者复核了 key material 处理、7 个 `decode_*`
  wrapper 的 peek→pin→decode 模式、`InjectionSpec.field` 的生命周期修复（`std::string` 而非
  悬空 `string_view`）、3 处 `KeyRing` 构造点的双 key 修复，并独立在 MSVC + WSL2 GCC-14 双工具链
  各跑一次完整构建 + 全量 ctest（MSVC 1085/1085，1 个既有 skip；WSL2 1114/1114），外加直接运行
  `--self-check` 本身确认 97+4 项全部符合预期——未发现问题，无需修复。

**最终整合**：三份互相零文件交集的产出（`IntentPhaseAdvancer` 本体、Grok 的 TLA+ 模型、
DeepSeek 的审计工具）合并进同一个集成分支，仅 `native/CMakeLists.txt` 有两处独立、不重叠的插入点
需要协调者手工按顺序应用（`add_executable(seal_journal_cross_file_audit ...)` +
`add_test(seal_journal_cross_file_audit_selfcheck)` 来自 DeepSeek，
`add_executable(test_intent_phase_advancer ...)` 来自协调者自己），应用后 `grep -c
add_executable` 确认无重复/无遗漏行。

### Seal-journal Round E SealIdWatermark advance（`raise_intent_phase()` 折进 watermark 推进）[已实现]

上一轮（"Seal-journal Round E receipt + raise_intent_phase()"，见上）明确划定"SealIdWatermark
本身的写入"在范围外，假设有某个外部 actor 已经先把 watermark 推进到 durable 状态——但复核发现
这个假设从未被本仓库任何代码路径满足过（"明确不做"清单里那句"本仓库目前没有任何代码路径写
SealIdWatermark"本身就已经暗示了这一点），而 L4 spec 把"durable watermark advance → `.x1` →
Intent REPLACE"写成同一个 id-reserve 步骤，不是一个解耦的前置条件。这一轮把 watermark advance
折进 `raise_intent_phase()` 本身，修正这个从未真正成立的假设。

**两轮对抗性审查**（协调者本地 scratchpad，未入库，`receipt_raise_intent_phase_design_
{v4,v5}.md`）：
- v4（提议同时折入 `SealIdWatermark` advance + `SealJournalCommitWatermark` CREATE_NEW）第一轮
  审查给出 4 项发现。协调者独立核实后推翻其中头号发现——审查 agent 认为每个 candidate 各自一份
  独立目录、store 内多个 candidate 会各自 bootstrap 出冲突的 `next_candidate_id=1`；但
  `compaction_intent_store.hpp:109`（"Refuses AlreadyExists if a genesis already exists on
  disk"）+ L4 spec"refuse if a prior Intent still exists"只有在同一个目录被多个连续 candidate
  复用时才成立（如果每个 candidate 各自新目录，物理上不可能"已存在"）——`CandidateLease` 管的
  目录是 store 级别、跨多个 candidate 生命周期复用的单一目录，`seal-id-watermark` 放在这里没有
  跨 candidate 冲突。另外三项发现确认成立：`next_candidate_id` 方向需要从"减一"改成直接用
  `next_*` 本身（旧假设下"减一"是对的，但既然 advance 本身现在就在这次调用里发生，"减一"会
  重复消耗）；`CandidateLease`/`SealJournalStoreLease` 两把锁协调是真实开放问题、本仓库没有
  先例；同进程重试在 advance 成功但下游（`.x1`/Intent REPLACE）失败后，如果不加防护会每次重试
  多烧一个 id。
- v5 收窄范围：只折入 `SealIdWatermark` advance，`SealJournalCommitWatermark` CREATE_NEW 整体
  推迟到专门设计两把锁协调方案的下一轮（不在这轮内尝试）；修正 id 派生方向；新增
  `WatermarkAdvanceProvenanceMemory` 同进程幂等重试防护（跟 `X1WriteProvenanceMemory` 形状不同：
  X1 只在"不确定"结果时才需要记忆，但 watermark advance 一旦 `DurablyPublished` 就已经消耗
  完毕，不管下游成功与否，所以要在 `DurablyPublished` 观测到的当下就记，不是只在"不确定"分支
  记）。第二轮审查发现一项"新"问题（watermark advance 排在 `validate_intent_transition()`
  的 before-state 检查之前，一个注定失败的 transition 也会先烧掉一个 id）——协调者核实后确认
  不成立：`intent_permanently_immutable_fields_match(before, after)` 因为 `after` 是从
  `before` 拷贝构造、只改 phase/candidate_id/request_id，按构造方式恒真；
  `is_legal_candidate_ids_for_phase(before.phase, ...)` 已经在 `raise_intent_phase()` 现有
  Step 0（`before.phase != Building` 检查，watermark 读取之前）覆盖，不会走到 advance 之后才
  发现失败。其余核实项（目录复用读法、`X1WriteProvenanceMemory` 类比是否连贯、bootstrap 遇到
  `PublishedNamespaceUncertain` 的处理、fence 检查顺序、跟 `genesis_provenance_memory_` 的类比
  是否准确）全部确认成立，v5 无需 v6。

**这一轮做的事**：
- `compaction_lease.hpp`：新增 `create_seal_id_watermark_no_replace()`/
  `replace_seal_id_watermark()` 两个 friend-only 写方法（`CandidateLease` 有史以来第 4/5 个写
  方法），复用已有的 `write_validated_no_replace`/`write_validated_replace`（及各自 `_win`
  变体）原语，不新增底层 I/O 原语。
- `intent_phase_advancer.hpp`：`raise_intent_phase()` 的 Step 1 从"只读 watermark、`next_* - 1`
  派生 id"改成"读取或（NotFound 时）bootstrap watermark → `candidate_id = next_candidate_id`/
  `request_id = next_request_id`（不再减一）→ UINT64_MAX fence 检查 → CREATE_NEW（bootstrap）
  或 REPLACE（advance）写回 `next_*+1`"，全部在同一次调用内完成，advance 成功后才继续走
  `.x1`/Intent REPLACE（未改动）。新增 `WatermarkAdvanceProvenanceMemory`（同进程记忆
  `(build_nonce, bound_candidate_id, bound_request_id, advanced)`，`DurablyPublished` 一出现
  就记录，同 build_nonce 的后续调用直接复用绑定的 id，不重新派生）。新增
  `PhaseAdvanceStatus::WatermarkExhausted`（`next_candidate_id`/`next_request_id` 已经是
  UINT64_MAX）、`WatermarkAdvanceFailed`（watermark CREATE_NEW/REPLACE 返回 `NotPublished`，
  含"bootstrap 时跟另一个进程的真实 watermark 写入撞车"这个窄场景——调用方直接重试整个
  `raise_intent_phase()` 调用即可，重试的新鲜读取会看到真实已存在的 watermark，走正常
  非-bootstrap 路径）。原有的 `WatermarkNotFound` 状态因为 NotFound 现在触发 bootstrap 而不再
  可达，从枚举里移除。
- `test_intent_phase_advancer.cpp`：`plant_watermark_reserving()` 测试 helper 修正方向（不再
  `+1`，直接存 `candidate_id`/`request_id` 本身）；原 RefusesWithoutWatermark 测试改名
  BootstrapsWatermarkWhenAbsentAndBindsOneOne，断言 bootstrap 成功绑定 1/1 且 watermark 文件
  推进到 `next_*=2`；新增 RefusesWhenWatermarkAtUint64Max（fence 检查）；新增
  RetryAfterX1FailureReusesSameWatermarkBoundIdsInsteadOfBurningAnother（预置一个字节不同的
  `.x1` seq=1 占位文件制造下游写入失败，验证 watermark 已经推进但同一个 advancer 实例重试时
  绑定同一对 id，不是新的一对）。

**明确不做（跟 v4/v5 一致）**：`SealJournalCommitWatermark` CREATE_NEW（推迟到下一轮，届时设计
`CandidateLease`/`SealJournalStoreLease` 两把锁的协调方案）；`.xgc`/GC 授权；journal
drain-completeness 前置检查；Reserved→StartedPublished 及之后任何边。运营范围延续上一轮"只做到
类存在、测试证明逻辑对，不接入生产路径"（未变，未重新征求用户确认，因为范围本身没有扩大）。

**验证（2026-08-15）**：
- MSVC Release 全量构建：0 warning。全量 ctest：1096/1096（1 个既有 POSIX-only skip）。
- WSL2 GCC-14 Release（`HY_BUILD_DEMO=ON`）：1125/1125（1123 基线 + 本轮新增 2 个测试）。
- WSL2 ASan+UBSan（同前几轮的 OOM 规避：只构建本轮相关的 9 个测试目标 + compaction_lease_holder
  跨进程测试辅助可执行文件——第一次目标列表遗漏了这个辅助程序，导致
  `CandidateLease.CrossProcessMutualExclusion` 因"找不到可执行文件"而非真实 bug 失败，补上目标
  后确认是构建范围问题不是代码问题）：94/94，无 ASan/UBSan 报告。
- WSL2 TSan：`ctest -L concurrency`：58/58。两个负控均正确报出 `WARNING: ThreadSanitizer: data
  race`。
- `tools/spec_xref_check.py --quiet`、`tools/spec_enum_diff.py`：均 clean（跟之前几轮相同的
  既有、无关警告）。

### Seal-journal Round E SealJournalCommitWatermark CREATE_NEW + 两把锁协调[已实现]

上一轮（"Seal-journal Round E SealIdWatermark advance"，见上）明确把 `SealJournalCommitWatermark`
CREATE_NEW 推迟到"专门设计两把锁协调方案的下一轮"。L4 spec 原文
（`docs/BINANCE_PRIVATE_REST_L4_SPEC.md:3839-3843`）："Reserved: after durable SealIdWatermark
advance + CREATE_NEW SealJournalCommitWatermark for this candidate_id (same id-reserve step as
§10.1): publish `.x1` seq=1 ... THEN REPLACE Intent."——这一轮做后半句：把 `.jhw`
（`seal-journal/<store_uuid>/<candidate_id_hex16>.jhw`）的 CREATE_NEW 折进
`raise_intent_phase()`，插在 watermark advance 产出 candidate_id 之后、构造 `.x1` 之前（`.jhw`
的 `candidate_id` 字段本身就依赖 watermark advance 的输出，两步顺序不能颠倒）。这是
`IntentPhaseAdvancer` 第一次需要同时持有两把完全独立的锁（`CandidateLease` +
`SealJournalStoreLease`，互不共享任何状态）。

**一轮对抗性审查**（协调者本地 scratchpad，未入库，`jhw_create_new_two_lock_design_v1.md`）：
核实全部 8 条声明，草稿的核心结论（两把锁确实是这个仓库第一次出现、`.jhw` CREATE_NEW 必须晚于
watermark advance、`.jhw` 需要跟 `X1WriteProvenanceMemory` 同款（不是跟
`WatermarkAdvanceProvenanceMemory` 同款）的幂等重试防护——因为 `.jhw` 是 no-replace CREATE_NEW,
跟 `.x1` 是同一类原语，不是 watermark 的 REPLACE-advance）全部确认成立。审查同时指出草稿三处
可执行层面的缺口（草稿本身没有编译期/运行期可验证性,是写代码时才会暴露的那类问题，不是设计
思路错误）：
1. 草稿提议的写方法签名遗漏了 `candidate_id` 参数——`SealJournalArtifactName::
   for_commit_watermark(candidate_id)` 需要它才能构造文件名，跟已有的读方法
   `read_seal_journal_commit_watermark(candidate_id, out)` 签名一致，草稿的写方法却只有
   encoded bytes 一个参数，物理上无法确定要写哪个文件。
2. 草稿把 Windows 写原语放错了文件——`seal_journal_store_io.hpp` 只有平台无关部分 + POSIX-only
   部分（`#ifndef _WIN32`），Windows 版本应该跟既有的 `read_validated_exact_win` 一样放在
   `seal_journal_store_lease.hpp` 自己的 `#ifdef _WIN32` 块里。
3. 草稿没有设计新的写结果类型——`SealJournalStoreLease` 目前只有 `SealJournalLeaseReadResult`，
   新写方法需要一个类比 `CandidateLease` 的 `LeaseWriteResult` 的 `SealJournalLeaseWriteResult`。
审查同时核实草稿"未决问题"里的第 3 条本可以不必悬而未决——L4 spec 3024 行明确写"Lifetime:
CREATE_NEW at durable id-reserve (highest=0)"，`highest_committed_journal_seq` 在 CREATE_NEW
时必须是 0，不是草稿以为的"看起来合理但没找到明文依据"。

**这一轮做的事**：
- `seal_journal_store_io.hpp`：新增 `PublishCommitState`/`PublishProvenance`/`PublishResult`
  （跟 `compaction_breadcrumb_io.hpp` 同款词汇表，复制不共享，同一条信任边界理由）+ POSIX
  `write_validated_no_replace()`（CREATE_NEW only，这个文件依然没有 REPLACE/delete 原语）。
- `seal_journal_store_lease.hpp`：新增 Windows `write_validated_no_replace_win()`（镜像
  `compaction_lease.hpp` 同名函数），新增 `SealJournalLeaseWriteResult`，新增
  `create_seal_journal_commit_watermark_no_replace(candidate_id, encoded_watermark)`
  friend-only 写方法（这个类有史以来第一个写方法），新增
  `friend class hy::IntentPhaseAdvancer`（第 3 个 friend）。新增
  **LOCK ORDER 文档**：`CandidateLease` 必须先于 `SealJournalStoreLease` 获取，释放顺序相反——
  这个仓库第一次需要跨两把锁的调用路径，没有先例可循，这条规则只能靠文档纪律，编译器不强制。
- `intent_phase_advancer.hpp`：构造函数改成同时接收 `CandidateLease&` +
  `SealJournalStoreLease&`（调用方负责按 LOCK ORDER 顺序各自 acquire 好、持有整个调用期间，
  这个类本身不 acquire/release 任何一把锁）。`raise_intent_phase()` 在 watermark advance
  之后、构造 `.x1` 之前插入 `.jhw` CREATE_NEW，新增 `JhwWriteProvenanceMemory`（跟
  `X1WriteProvenanceMemory` 同形状，键为 `(build_nonce, candidate_id, encoded .jhw bytes)`,
  只在 `PublishedNamespaceUncertain` 时才记忆——因为 candidate_id 到这一步已经被
  `WatermarkAdvanceProvenanceMemory` 钉死，`.jhw` 内容对同一个 build_nonce 永远确定，定成功/
  定失败都可以安全地在重试时重新推导，不需要跟 watermark advance 那种"一旦 Durable 就已经
  消耗、必须记忆"的逻辑）。新增 `PhaseAdvanceStatus::SealJournalStoreLeaseNotHeld/
  SealJournalStoreLeaseFenced/SealJournalStoreLeaseDirectoryIdentityChanged/JhwWriteFailed`。
- `test_intent_phase_advancer.cpp`：全部改用 TwoLeases 测试 helper（同时 acquire 两把锁，按
  LOCK ORDER 顺序 release），新增 WritesDurableJhwAndX1BeforeReplacingIntent（验证 `.jhw`
  真实落盘、字段正确）、RefusesWithoutSealJournalStoreLease（对称于既有的
  RefusesWithoutCandidateLease，原 RefusesWithoutLease 改名）；既有的
  RetryAfterX1FailureReusesSameWatermarkBoundIdsInsteadOfBurningAnother 顺带验证了 `.jhw`
  CREATE_NEW 在重试路径上的 byte-compare-on-collision 自愈行为（不需要额外测试，这个场景
  天然被这条既有用例的重试步骤覆盖到）。

**明确不做（这一轮之后 Building→Reserved 的两个 id-reserve 写终于都做完了，但仍然不做）**：
`.xgc`/GC 授权；journal drain-completeness 前置检查；Reserved→StartedPublished 及之后任何边；
`highest_committed_journal_seq` 后续的 REPLACE-with-monotonic-CAS（`.jhw` 生命周期里 CREATE_NEW
之后的部分，属于 StartedPublished 及之后，本仓库目前完全没有）。运营范围延续"只做到类存在、
测试证明逻辑对，不接入生产路径"（未变）。

**验证（2026-08-15）**：
- MSVC Release 全量构建：0 warning。全量 ctest：1097/1097（1096 基线 + 本轮新增 1 个测试，1 个
  既有 POSIX-only skip）。
- WSL2 GCC-14 Release（`HY_BUILD_DEMO=ON`）：1126/1126（1125 基线 + 本轮新增 1 个测试）。
- WSL2 ASan+UBSan（同前几轮的 OOM 规避，这次目标列表一次性包含了
  compaction_lease_holder，没有重复上一轮"漏掉辅助程序"那个失误）：95/95，无 ASan/UBSan 报告。
- WSL2 TSan：`ctest -L concurrency`：58/58。两个负控均正确报出 `WARNING: ThreadSanitizer: data
  race`。
- `tools/spec_xref_check.py --quiet`、`tools/spec_enum_diff.py`：均 clean（跟之前几轮相同的
  既有、无关警告）。

### Round F：两把锁顺序 TLA+ 模型 + `.jhw` 审计工具扩展[已实现]

PR #40 引入的 `CandidateLease`/`SealJournalStoreLease` 两把锁顺序约束（只靠
`seal_journal_store_lease.hpp` 的文档纪律，编译器不强制）此前没有任何形式化模型或跨文件审计
工具覆盖。这一轮按已建立的"2-模型并行派发协议"（见本文件历史，PR #38 的 Grok 4.6/DeepSeek V4
Flash 分工先例）派发两块零文件交集、只读/纯新增的独立准备工作：**真正写 Reserved→
StartedPublished 这条边（需要真实的 "publish NativeV2Started" 写路径，跟 Round D 五版被拒
历史同一量级的设计风险）继续由协调者自己做，不外包，这一轮两块产出都不触碰这条边**。

**Grok 4.6：`formal/RoundELockOrder.tla`（+ .cfg 正确配置 + _bug.cfg 负控）**——单进程状态机
（不是两个并发调用者的死锁模型）：布尔量 candidateLeaseHeld/sealJournalLeaseHeld/
jhwWritten；AcquireSealJournalLease 的正确 Next 要求 candidateLeaseHeld 已经为真才能
获取内锁；WriteJhw 要求两把锁都已持有（对应 `raise_intent_phase()` Step 1b）；
ReleaseCandidateLease 要求内锁已经为假才能放外锁。安全不变式 `LockOrderRespected ==
sealJournalLeaseHeld => candidateLeaseHeld`（guard-implies-invariant）。_bug.cfg 用常量
RequireCandidateHeldForSealJournal = FALSE 换掉 AcquireSealJournalLease 的
candidateLeaseHeld guard，TLC 必须报出 `Invariant LockOrderRespected is violated`——这个
模型刻意带负控，不沿用 `RoundEFDesignReceiptVerified.tla`（上一轮 Grok 自己的产出）"没有历史
事故可以回归、所以没有负控"的先例，因为这次的锁顺序是一条真实、当前只靠文档约束的规则。
协调者独立用 TLC 重跑两个配置：`RoundELockOrder.cfg`（10 states generated / 6 distinct /
depth 6，无违反）、`RoundELockOrder_bug.cfg`（12 states generated / 8 distinct / depth 7，
`Error: Invariant LockOrderRespected is violated`，反例状态序列跟设计预期完全一致：
AcquireSealJournalLease 在 candidateLeaseHeld=FALSE 时直接把 sealJournalLeaseHeld 置真）
——结果跟 Grok 自己报告的完全一致，未发现问题，无需修复。

**DeepSeek V4 Flash：扩展 `native/src/seal_journal_cross_file_audit.cpp`（对已有文件的 diff，
不是新文件）**——新增第 8 种 artifact 类型 `SealJournalCommitWatermark`（`.jhw`，
`<candidate_id_hex16>.jhw`，位于 `seal-journal/<store_uuid>/`，一个跟其余 7 种完全不同的目录
scope）：新增 `scan_seal_journal_store()`（按 Intent 的 `candidate_id` 选取要审计的那一份
`.jhw`，跟 breadcrumb 目录扫描分开调用后合并进同一个 BreadcrumbSet）；CLI 新增
`--seal-journal-dir`（默认 `<dir>/seal-journal`，跟 `--gen` 写出的布局一致）；规则表
92→97 条，新增 5 条（依据 `intent_phase_advancer.hpp` Step 1b 的真实写入代码）：
`JHW.store_uuid_lo/hi==Intent.store_uuid_lo/hi`、`JHW.candidate_id==Intent.candidate_id`
（`Intent.phase < Reserved` 时 Unverifiable）、`JHW.kek_key_id==Intent.kek_key_id`（用的是
Intent 自己的 key，不是 L 的——这条边 L 还不存在）、`JHW.candidate_id+1==WM.next_candidate_id`
（**严格相等，不是现有 L/Intent-vs-WM 规则用的 `<` 区间不等式**，因为 `.jhw` 绑定的是
advance 之前那个精确的 `next_candidate_id` 值）。刻意排除
`highest_committed_journal_seq==0` 进规则表——那是新建 watermark 的 decode-time/shape 属性
（`validate_seal_journal_commit_watermark_shape()` 已经在编码层面保证），不是跨文件
MUST-equal 规则。首轮 `--self-check` 抓到 2 处真实级联（往 `Intent.store_uuid_lo/hi` 注入错误
值时，除了原有的 L/X1[1-3] 也会连带违反新的 `JHW.store_uuid_lo/hi==Intent.store_uuid_lo/hi`
规则；往 `Intent.candidate_id`/`WM.next_candidate_id` 注入时同理连带触发
`JHW.candidate_id+1==WM.next_candidate_id`）——这正是这个工具"control must still fail"纪律
在起作用，期望违反集已经据此补全。协调者复核：读完整 diff（509 行）、独立在 MSVC 上构建 0
警告 + 直接运行 `--self-check`（102 injections + 3 clean scenarios + empty dir，全部 PASS，
跟 DeepSeek 报告的数字完全一致）+ 手工冒烟测试（`--gen`→`--audit` 干净往返 0 violated；单独
注入 `JHW.kek_key_id==Intent.kek_key_id` 后 `--audit` 精确报出这一条 VIOLATED，其余不受影响）+
独立在 WSL2 GCC-14 上构建 + 跑 `--self-check`（结果一致）——未发现问题，无需修复。

**这一轮之后仍然明确不做**：Reserved→StartedPublished 及之后任何边；`.xgc`/GC 授权；journal
drain-completeness 前置检查；`highest_committed_journal_seq` 的 REPLACE-with-monotonic-CAS。

**CI 集成**：RoundELockOrder.tla/.cfg/_bug.cfg 接入 PR #41 刚合并的 `ci-spec-verification.yml`
`tla-model-check-all` 合并 job，作为第 8 个 model step（m_lockorder），跟其余 7 个模型同样的
`continue-on-error: true` + Aggregate 汇总模式；`.jhw` 审计工具扩展不需要任何 CMakeLists.txt
改动（`add_executable(seal_journal_cross_file_audit ...)` 早已注册，`--self-check` 走的还是
同一个 seal_journal_cross_file_audit_selfcheck ctest）。

**验证（2026-08-16）**：
- MSVC Release 全量构建：0 warning。全量 ctest：1097/1097（跟上一轮相同——这一轮没有新增 C++
  测试，audit 工具的自检内容本身在既有的 seal_journal_cross_file_audit_selfcheck 里扩展，
  1 个既有 POSIX-only skip）。
- WSL2 GCC-14 Release（`HY_BUILD_DEMO=ON`）：1126/1126（跟上一轮相同）。
- WSL2 ASan+UBSan（同前几轮的 OOM 规避，目标列表含 compaction_lease_holder +
  seal_journal_cross_file_audit）：95/95，无 ASan/UBSan 报告；audit 工具 `--self-check` 在
  ASan/UBSan 下同样 102+3+1 全过。
- WSL2 TSan：`ctest -L concurrency`：58/58。两个负控均正确报出 `WARNING: ThreadSanitizer: data
  race`。
- `tools/spec_xref_check.py --quiet`、`tools/spec_enum_diff.py`：均 clean（跟之前几轮相同的
  既有、无关警告）。
- `formal/RoundELockOrder.tla`：协调者独立用 TLC 重跑正确配置 + 负控配置，结果与 Grok 报告完全
  一致（见上）。

### Round G：raise_intent_phase() 幂等重试 TLA+ 模型 + store 级别 `.jhw`/`.jts` 诊断工具[已实现]

延续 Round F 的 2-模型并行派发协议，这一轮的两块候选（同样零文件交集、只读/纯新增）分别补上：
`raise_intent_phase()` 内部三个 provenance-memory 结构（`WatermarkAdvanceProvenanceMemory`/
`JhwWriteProvenanceMemory`/`X1WriteProvenanceMemory`）各自不同的 armed 规则从未被形式化验证过；
`seal_journal_cross_file_audit.cpp` 只审计一个 Intent 选中的那一份 `.jhw`，没有任何工具能一次性
列出一个 store 目录里全部 candidate 各自的 `.jhw`/`.jts`。**Reserved→StartedPublished 这条真正
的下一个实现边继续留给协调者自己做，不外包，这一轮两块产出都不触碰它。**

**Grok 4.6：`formal/RoundERetryIdempotency.tla`（+ .cfg 正确配置 + _bug.cfg 负控）**——单进程
状态机（同 RoundELockOrder.tla 先例）：变量 watermarkAdvanced/boundCandidateId/
firstBoundCandidateId（history/ghost，记住第一次绑定的 id，状态不变式需要"看见上一态"时必须
靠它，因为 CI 抓的是 INVARIANT 行不是 temporal property）/jhwWritten/x1Written。正确 Next 的
AdvanceWatermark(id) 要求 `~watermarkAdvanced`（对应真实代码 `watermark_provenance_memory_.
has_value() && advanced` 就直接复用绑定值、不重新推导）；`.jhw`/`.x1` 两步（选项 (a)，未
建模各自的 provenance-memory/Uncertain 状态，只要求它们必须晚于 watermarkAdvanced）。安全
不变式 `NeverRebindsCandidateId == watermarkAdvanced => boundCandidateId = firstBoundCandidateId`。
_bug.cfg 用常量 ReuseBoundIdsOnRetry=FALSE 去掉 `~watermarkAdvanced` guard，TLC 必须报出
`Invariant NeverRebindsCandidateId is violated`。设计偏离（均已在报告里说明理由，核实后认为
合理，不需要改）：id 空间不含单独的 request_id 变量（`(candidate_id, request_id)` 是同一次
advance 一起 spend 的一对，拆开只会放大状态空间，不改变负控本身）；MaxCandidateId 钉死为 2
（负控必须能选到一个不同的 id，否则两次 Advance 仍可能巧合绑同一个值，负控会空转）；没有单独
建模"重试"动作（重试第 1 步本身就是再次调用 AdvanceWatermark，正确版本已经被 guard 挡住）。
协调者独立用 TLC 重跑：正确配置 11 states generated / 9 distinct / depth 4，无违反；负控配置
`Error: Invariant NeverRebindsCandidateId is violated`，反例状态序列（Init → 第一次
AdvanceWatermark 绑定一个 id → 第二次 AdvanceWatermark 在 watermarkAdvanced 已经为真时
绑定另一个 id）跟设计预期完全一致——具体 states generated/distinct 数字（6/5 vs Grok 报告的
5/4）因 TLC 多 worker 并行搜索在找到第一个反例后提前退出、探索顺序不确定而有微小出入，属于
TLC 已知的良性非确定性，不是真实差异（错误字符串、反例结构完全一致）。未发现问题，无需修复。

**DeepSeek V4 Flash：新文件 `native/src/seal_journal_store_dump.cpp`**——纯只读诊断工具（不
获取任何 lease，跟 `seal_journal_cross_file_audit.cpp` 同一套纪律）：`seal_journal_store_dump
--dir <store 目录> [--kek-hex <64hex>]`，枚举目录、按文件名模式识别 `.jhw`（`<16hex>.jhw`）/
`.jts`（`<16hex>-<16hex>.jts`），复用已有的 `encode/decode_seal_journal_commit_watermark_wire`/
`decode_seal_journal_tombstone_wire`，MAC/解码结果三态分类（valid/invalid/decode failed）,
按 candidate_id 分组展示、`.jts` 按 journal_seq 排序，文件名跟解码字段矛盾（candidate_id 或
journal_seq 不一致）单独报 warning 不中断，无法识别的文件名/非常规文件（目录等）同样只警告
跳过。没有 `--self-check`/`--gen` 模式（那是审计工具的自证方式，这个是纯展示型诊断工具），
不需要 ctest 注册。协调者复核：读完整文件（470 行）、独立在 MSVC 上构建 0 警告 + 用
`seal_journal_cross_file_audit --gen --seal-journal-dir` 生成的真实 fixture 加上手工构造的
损坏/不完整 `.jts`（复制 `.jhw` 字节冒充 `.jts`，触发"decode failed: truncated"）、未知文件、
非常规目录条目做端到端冒烟测试，输出完全符合预期（正确分组、正确报告字段、正确警告、不中断、
exit 0）——在 MSVC 和 WSL2 GCC-14 上各自独立复现同一测试，结果一致；未发现问题，无需修复。

**CI 集成**：RoundERetryIdempotency.tla/.cfg/_bug.cfg 接入 `ci-spec-verification.yml`
`tla-model-check-all` 合并 job，作为第 9 个 model step（m_retryidempotency）；
seal_journal_store_dump 新增 CMakeLists.txt 注册（add_executable/
target_link_libraries/hengyuan_set_warnings，紧跟在 seal_journal_cross_file_audit 后面），
无 ctest 条目。

**这一轮之后仍然明确不做**：Reserved→StartedPublished 及之后任何边；`.xgc`/GC 授权；journal
drain-completeness 前置检查；Intent REPLACE 本身的幂等重试建模（这次只建模前三步）；
`.jhw`/`.x1` 的 `PublishedNamespaceUncertain` 误判场景的形式化验证（Grok 报告里明确点出这是
另一条性质，这次选项 (a) 没做）。

**验证（2026-08-16）**：
- MSVC Release 全量构建：0 warning。全量 ctest：1097/1097（跟上一轮相同——这一轮没有新增
  ctest 条目，1 个既有 POSIX-only skip）。
- WSL2 GCC-14 Release（`HY_BUILD_DEMO=ON`）：1126/1126（跟上一轮相同）。
- WSL2 ASan+UBSan（同前几轮的 OOM 规避，目标列表含 compaction_lease_holder +
  seal_journal_cross_file_audit + seal_journal_store_dump）：95/95，无 ASan/UBSan 报告；
  audit 工具 `--self-check` 同样 102+3+1 全过；store_dump 端到端冒烟测试在 ASan/UBSan 下同样
  干净。
- WSL2 TSan：`ctest -L concurrency`：58/58。两个负控均正确报出 `WARNING: ThreadSanitizer: data
  race`。
- `tools/spec_xref_check.py --quiet`、`tools/spec_enum_diff.py`：均 clean（跟之前几轮相同的
  既有、无关警告）。
- `formal/RoundERetryIdempotency.tla`：协调者独立用 TLC 重跑正确配置 + 负控配置，结果与 Grok
  报告一致（见上，状态计数的微小出入已说明原因）。

### Seal-journal Round E Reserved->StartedPublished（NativeV2Started）[已实现]

Round G 之后，用户在"继续外包派发 2 个任务"和"开始设计真正的下一条实现边"之间选择了后者——这一轮
不再外包，协调者自己设计并实现 `raise_started_published()`：`IntentPhaseAdvancer`（
`native/include/hengyuan/intent_phase_advancer.hpp`）新增的第二个写方法，Reserved->
StartedPublished 边（`.x1` seq=2），仅覆盖 NativeV2Started（greenfield）路径。同一个类现在实现
两条边；MigratedV2Started（V+M legacy-companion 写路径）与 StartedPublished->{PostSealFinalizing,
AbandonFinalizing} 两条终边不在这一轮范围内。**跟 raise_intent_phase() 一样，这一整轮是
test-only**——本仓库没有任何生产调用路径会走到这个函数，也没有任何 PostSeal 恢复实现能正确处理
它写出的 L 文件（见下面"操作性风险"）。

**设计经过 3 轮对抗性审查才定稿（v1→v2→v3），过程中两轮各自发现真实问题，均已独立核实并修正**：

- **Finding 0（第一轮发现，最终定性为设计纪律而非需要修复的 bug）**：`walk_x1_chain_raw()`
  （`compaction_intent_codec.hpp`）的 `TerminalBranchConflict` 检查（校验 `after.phase` 等于
  链条终点的 `to_phase`）只在传入的链条恰好是 3 帧时才生效——对 1 帧（Building->Reserved）和
  2 帧（Reserved->StartedPublished）链条都会被静默跳过。v1 曾提议删掉这个 `size()==3` 门槛来
  堵住这个校验缺口，但这会破坏 `IntentStore::inspect_x1_chain()`（`compaction_intent_store.hpp`）
  在文档化的崩溃恢复窗口期（`.x1` seq=1 已落盘但 Intent REPLACE 还没到达，磁盘上的
  `Intent.phase` 因此合法地落后于链条）对这种宽松行为的合法依赖——协调者独立读
  `inspect_x1_chain()` 源码核实后确认 v1 的修复方案本身是错的，改为 v2 的正确做法：
  `raise_intent_phase()`（既有）与 `raise_started_published()`（新增）各自在调用未改动的
  `walk_x1_chain_raw` 之后，自己额外加一条 `after.phase == 本边目标 phase` 的显式检查——编译器
  不强制，但对整个状态机是闭合的（合法链条拓扑只有 1/2/3 帧三种，两条尚未实现的 3 帧终边落地时
  会自动被共享函数自身的 `size()==3` 检查覆盖）。
- **字段绑定表遗漏（第一轮发现）**：v1/v2 的 Step 2 绑定字段列表漏了
  `started.new_generation == before.target_generation`——通过 L4 spec 的
  `CURRENT.generation == C.new_generation`（约 3882 行）和 `CURRENT == I.target_generation`
  （约 4257-4258 行）传递约束同一个 `CURRENT`，v2 已补上。
- **引用错误（第二轮发现）**：v2 的说明文字里有一处引用张冠李戴（"recovery one-step lag"那句话
  误标为出自 `intent_phase_advancer.hpp`，实际出自 L4 spec 文档）和一处不精确的先例引用
  （`create_seal_journal_commit_watermark_no_replace` 被引作 `CandidateLease` 同类先例，实际
  定义在 `SealJournalStoreLease` 上）——v3 已修正，协调者独立复核（`sed`/`grep` 核对原文）确认
  修正无误。
- 第三轮审查结论："design is ready for implementation... No v4 needed."

**跟 raise_intent_phase() 一个根本不同的信任模型**：`SealIdWatermark`/`SealJournalCommitWatermark`
的内容完全由 `raise_intent_phase()` 内部从已有的 Intent 状态推导出来，调用方没有任何东西需要提供。
`SealExportStartedWire` 描述的是真实的、已经完成的 seal 输出（`new_generation`/`new_final_seq`/
`new_final_tip_mac`/`content_root`），本仓库没有真实的 compaction 执行引擎能算出这些字段——
`raise_started_published()` 无法自己推导，因此 `started` 是调用方提供的参数，在 Step 2 里做校验
（不是信任）：先逐字段核对跟这个 Intent 自己的 store_uuid/candidate_id/request_id/
source_generation/target_generation/baseline 四元组/kek_key_id 是否绑定一致（不一致返回
`StartedForeignBinding`），再调用既有的 `validate_seal_export_started_shape()` 校验拓扑自洽性
（不通过返回 `StartedShapeInvalid`）。

**操作性风险，比 raise_intent_phase() 更尖锐**：`SealExportStartedWire` 自己的文档注释
（`durable_control_plane.hpp:951-952`）写着"Presence forces PostSeal recovery even when no local
seal Ack was observed"——未来一个真实的 PostSeal 恢复实现（本仓库目前不存在）一旦看到这个
test-only 调用写出的 L 文件，会被强制当成"真的发生过一次 seal 尝试"的证据，即便实际上什么都没
发生。在 StartedPublished->{PostSealFinalizing, AbandonFinalizing} 及至少 PreSeal-abandon 清理
的雏形落地之前，不能把这两个函数接进任何真实的 compaction 触发流程。

**实现内容**：
- `CandidateLease::create_seal_export_started_no_replace()`（`compaction_lease.hpp`）——第 6 个
  写方法，CREATE_NEW-only（这个 L 文件只在 StartedPublished 写一次；PostSeal/Abandon 清理会
  最终 unlink 它，不在这一轮范围内），跟 `create_seal_id_watermark_no_replace` 完全同一套
  CREATE_NEW 模式。
- `IntentPhaseAdvancer::raise_started_published(build_nonce, started)`——Step 0 读 Intent（要求
  phase==Reserved，past 且 ids 合法返回 `AlreadyAtOrPastTargetPhase` 幂等重试）；Step 1 用既有
  的 `CandidateLease::read_x1_frame()` 读回 durable 的 seq=1 `.x1` 帧（缺失/损坏分别返回
  `SeqOneX1NotFound`/`SeqOneX1Corrupt`）；Step 2 校验 `started`（见上）；Step 3 构造 `after`
  （ids 不变）+ seq=2 `CompactionIntentTransitionWire`；Step 4 直接调用
  `compaction_codec_detail::walk_x1_chain_raw`（不经过 `validate_intent_transition()`——那个
  函数硬编码 `before.phase == Building`，是 Building->Reserved 专用，这条边不能复用）+ 显式的
  `after.phase == StartedPublished` 检查（Finding 0 的纪律）；Step 5 CREATE_NEW L 文件，配
  `StartedWriteProvenanceMemory`（跟 `JhwWriteProvenanceMemory` 同一个形状——只在 `Uncertain`
  时需要同进程记忆，因为内容一旦 `started` 参数确定就是确定性的，Definite 成功/失败都可以在
  重试时安全地重新推导）；Step 6 复用既有的 `write_x1_frame_no_replace`/
  `X1WriteProvenanceMemory`（本来就按 `transition_seq` 泛化，不需要改动）写 `.x1` seq=2；
  Step 7 复用既有的 `replace_intent_phase` REPLACE Intent 到 StartedPublished。
- 新增 5 个 `PhaseAdvanceStatus` 枚举值：`SeqOneX1NotFound`/`SeqOneX1Corrupt`/
  `StartedForeignBinding`/`StartedShapeInvalid`/`StartedWriteFailed`。
- `test_intent_phase_advancer.cpp` 新增 8 个测试：成功路径（验证 Intent.phase、L 文件内容、`.x1`
  seq=2 落盘）、幂等重试、仍在 Building 时拒绝、外部绑定不一致拒绝、拓扑不自洽拒绝、外部
  build_nonce 拒绝、seq=1 `.x1` 缺失拒绝、seq=1 `.x1` 损坏拒绝。

**验证（2026-08-16）**：
- MSVC Release 全量构建：0 warning。全量 ctest：1105/1105（含新增 8 个测试；1 个既有
  POSIX-only skip）。
- WSL2 GCC-14 Release（`HY_BUILD_DEMO=ON`）：1134/1134。
- WSL2 ASan+UBSan（同前几轮的 OOM 规避手法，`HY_BUILD_DEMO=OFF` 目标构建：
  test_intent_phase_advancer + compaction_lease_holder + seal_journal_cross_file_audit）：
  IntentPhaseAdvancer 测试 20/20（含新增 8 个），audit 工具 `--self-check` 1/1，均无 ASan/UBSan
  报告。
- WSL2 TSan：`ctest -L concurrency`：58/58（含 `CandidateLease` 系列，覆盖新增写方法所在的类）。
  两个负控均正确报出 `WARNING: ThreadSanitizer: data race`。
- `tools/spec_xref_check.py --quiet`：500 个符号、31 个文件、43037 个引用点，OK。
  `tools/spec_enum_diff.py`：OK（跟之前几轮相同的既有、无关警告——`SubmitOutcome::RateLimited`
  尚未在代码中实现，跟本轮无关）。

**这一轮之后仍然明确不做**：MigratedV2Started 写路径；StartedPublished->{PostSealFinalizing,
AbandonFinalizing} 两条终边；`.xgc`/GC 授权；任何真实网络 seal 调用；把这两个函数接进任何真实的
compaction 触发流程（见上"操作性风险"）。

### Seal-journal Round E StartedPublished->{PostSealFinalizing, AbandonFinalizing}[已实现]

PR #44 合并后，用户明确要求继续做 `IntentPhaseAdvancer` 剩下的两条边——`StartedPublished->
PostSealFinalizing` 和 `StartedPublished->AbandonFinalizing`（`.x1` seq=3，二选一，互斥）。这两条
边正是上一轮头注释里点名"字段映射表在早期草稿（v1）里被查出真实 bug、推迟到未来一轮"的那两条：

1. 字段映射表比对了 `CompactionCandidateIntentWire` 根本没有的字段（写死在一个想象中的/过时的
   struct 形状上）。
2. 死代码前置检查 `phase >= kSealStartedCleanupPhaseAuthorized`，而
   `kSealStartedCleanupPhaseAuthorized == 0`——恒真，等于没检查。
3. `AbandonFinalizing` 边把 `GenGone`（phase 5）当作足够的授权证据，但 `GenGone` 只证明 gen-N+1
   目录已经改名挪走，不证明 tip 已经针对 abandon baseline 重新核对过——只有 `ResumeAuthorized`
   （phase 6）才证明这个。

本仓库没有任何代码路径能真正走完 `.clr`/`.abd` 的真实授权流程（完整状态机、
`TipExportProducerResume`、journal drain-completeness 检查、`.xgc` 全都不存在）。用户确认采用
方案 (b)：`raise_post_seal_finalizing()`/`raise_abandon_finalizing()` 本身对 `.clr`/`.abd`
**只读**（复用已经落地、在 `seal_journal_breadcrumb_precondition_aggregate.hpp` 里已经使用的
`SealStartedCleanupTombstoneLoader`/`SealStartedAbandonLoader`），从不写入——测试直接用
std::ofstream 种文件（跟本文件已有的 `plant_watermark()`/`test_compaction_lease.cpp` 的
`write_raw_file()` 同一先例），不需要给 `CandidateLease` 新增任何写方法或 friend。两条边合并成
一轮/一个 PR：结构上近乎镜像对称（都是"读一份已 durable 的终态证据 + 3-帧 `.x1` 链校验 + Intent
REPLACE"），且 `AlreadyAtOppositeTerminalPhase` 这类跨分支保护（PostSeal 看到 Intent 已经在
AbandonFinalizing，反之亦然）只有两条边都实现了才能被真实测试到。

**设计经过 1 轮 Explore 双 agent 研究 + 1 轮 Plan agent 设计 + 1 轮 DeepSeek 对抗性审查，9 条发现
逐条对照实际代码验证后确认为真实问题，全部采纳**：

1. **最大简化**：原计划打算新增一个 test-only planter 类 + `CandidateLease` 两个新 CREATE_NEW
   写方法 + 新 friend，理由是"这样两个新函数只读的属性能在 diff 里被肉眼核实"——审查指出这个属性
   不依赖 planter 存在，函数体是否调用 lease 写方法是函数体自己的事，且本仓库已有
   `plant_watermark()`/`write_raw_file()` 直接 ofstream 种文件的先例。采纳后这一轮完全不改
   `compaction_lease.hpp`。
2. **Step 0 三分支不对称**：跨分支判定（`AlreadyAtOppositeTerminalPhase`）漏了 ids 合法性核对，
   一条 `candidate_id==0` 的损坏记录会被误判成"对面已完成"而不是 `IllegalTransition`——已用
   `is_legal_candidate_ids_for_phase()` 的真实签名核实并修正，三个分支（本函数目标终态/对面
   终态/其余）现在统一核对 ids 合法性。
3. **`walk_x1_chain_raw()` 不校验帧的 candidate_id/request_id**（`compaction_intent_codec.hpp`
   的 ForeignBinding 检查只比对 store_uuid/kek_key_id/generations/baseline/build_nonce）——两个
   新函数读回 seq=1/seq=2 帧后补一条显式 ids 核对；**这个防御性缺口在已合并的
   `raise_started_published()` 里同样存在**，这一轮顺手给它的 Step 1 也补上同样两行（新增回归
   测试 RefusesStartedPublishedWhenSeqOneX1IdsMismatch）。
4. `LoadStatus::IoError` 必须显式映射到 `ClrCorrupt`/`AbdCorrupt`（已用
   `seal_started_abandon_loader.hpp` 的真实分支核实是可达分支，不是理论上的）。
5/6. "明确不做"清单本来遗漏了两条真实省略——`.clr` 跟已落盘的 L 文件之间的跨文件字段核对完全不做
   （`seal_export_migration_cleanup_abandon_codec.hpp` 自己的注释已经写明"explicitly out of
   scope"）；Abandon 边 spec 的 Forbidden 从句是"`ResumeAuthorized` 且 A 仍在磁盘"的合取，这一轮
   只落地 phase 精确相等这一半（`.abd` 文件不存在时 loader 已经返回 `NotFound`，隐式满足但不是
   独立显式检查）——均已补进头注释 SCOPE 段落。
7. 事实性用词修正：`SealStartedCleanupTombstoneLoader`/`SealStartedAbandonLoader` 不是"落地未
   使用"，已经在 `seal_journal_breadcrumb_precondition_aggregate.hpp` 里被使用。
8. Planter 改直接种文件后新增的提醒：`encode_seal_started_cleanup_tombstone_wire`/
   `encode_seal_started_abandon_wire` 在形状不合法时**静默返回 0**（不是 assert）——测试 helper
   （plant_clr/plant_abd）的 `ASSERT_EQ(编码返回值, 期望字节数)` 是防止这类 bug 静默写出空
   文件的关键一环，不是可省略的装饰。
9. 正面确认（不用改）：新终态落地后，既有 `raise_started_published()` 对 phase∈{3,4} 已正确返回
   `AlreadyAtOrPastTargetPhase`（幂等重试语义恰好正确），未改动。

**实现内容**（`native/include/hengyuan/intent_phase_advancer.hpp`）：
- 两个新公开方法，均只接受 `build_nonce`（证据文件不是这次调用产生的，是读一份已经存在的）：
  `raise_post_seal_finalizing()`（要求 `.clr` 已 `phase==kSealStartedCleanupPhaseAuthorized`）、
  `raise_abandon_finalizing()`（要求 `.abd` 已
  `phase==kSealStartedAbandonPhaseResumeAuthorized(6)`，`.abd` 本身从不被 unlink——spec:
  "while A is still on disk"）。
- 新私有 helper `read_verified_seq1_and_seq2()`：两个新函数共用，读回 durable 的 seq=1/seq=2
  `.x1` 帧、MAC 验证、核对 ids（Finding 3）。返回 `bool` + out-param 失败状态（不复用
  `PhaseAdvanceStatus` 里的某个真实枚举值当"成功"哨兵——那本身是个隐患，被在实现阶段自己发现并
  改掉了，改用 `bool` + `out_failure_status` 更明确）。`raise_started_published()` 自己的单帧
  Step 1 保持原样、不重构成调用这个 helper（尽量不动已发布代码的结构），只加两行 ids 核对
  （Finding 3）。
- 两个函数各自 Step 0-6：读 Intent（三分支前置检查，Finding 2）→ 读 seq1/seq2 → 读 `.clr`/`.abd`
  并核对绑定字段+phase 门槛（Finding 2 的 bug #2/#3 修法：`.clr` 精确等于 `Authorized(0)`；`.abd`
  精确等于 `ResumeAuthorized(6)`，不是 `>=`）→ 构造 `after`+seq=3 `CompactionIntentTransitionWire`
  → `walk_x1_chain_raw`（3 帧链条，`TerminalBranchConflict` 这次真的会触发,显式检查仍保留做防御性
  冗余）→ CREATE_NEW `.x1` seq=3（复用既有 `X1WriteProvenanceMemory`）→ `replace_intent_phase`。
- 新增 8 个 `PhaseAdvanceStatus` 枚举值：`SeqTwoX1NotFound`/`SeqTwoX1Corrupt`（两个新函数共用）、
  `AlreadyAtOppositeTerminalPhase`、`ClrNotFound`/`ClrCorrupt`/`ClrKeyNotFound`/
  `ClrForeignBinding`/`ClrNotAuthorized`（PostSeal 专用）、`AbdNotFound`/`AbdCorrupt`/
  `AbdKeyNotFound`/`AbdForeignBinding`/`AbdNotResumeAuthorized`（Abandon 专用）。
- `test_intent_phase_advancer.cpp` 新增 32 个测试：1 个 `raise_started_published()` 的 Finding 3
  回归测试，PostSeal 15 个，Abandon 16 个（成功路径、幂等重试、Reserved/Building 时拒绝、跨分支
  拒绝、外部 build_nonce、证据缺失/损坏、phase 门槛不满足——含最重要的
  RefusesAbandonAtGenGoneNotResumeAuthorized 直接对应 bug #3，以及证明门槛精确相等而非 `>=`
  的 RefusesAbandonFinalizingWhenAbdAtAbdPending——绑定字段不一致、seq=1/seq=2 `.x1` 缺失/
  损坏）。

**验证（2026-08-16）**：
- MSVC Release 全量构建：0 warning。全量 ctest：1137/1137（含新增 32 个 + 1 个回填测试；1 个
  既有 POSIX-only skip）。
- WSL2 GCC-14 Release（`HY_BUILD_DEMO=ON`）：1166/1166。
- WSL2 ASan+UBSan（`HY_BUILD_DEMO=OFF` 目标构建：test_intent_phase_advancer +
  compaction_lease_holder + seal_journal_cross_file_audit）：53/53，均无 ASan/UBSan 报告。
- WSL2 TSan：**这一轮未单独重跑**——`test_intent_phase_advancer` 本来就不在
  `wsl_verify.sh` 的 run_thread 目标列表里（`raise_intent_phase()`/`raise_started_published()`
  落地时就是如此），这一轮不改 `compaction_lease.hpp`，没有新的并发/共享状态改动理由改变这一点。
- `tools/spec_xref_check.py --quiet` / `tools/spec_enum_diff.py`：OK，同前几轮。

**这一轮之后仍然明确不做**：`.clr` 跟 L 文件的跨文件字段核对；Abandon 边"A present"独立显式检查；
`.xgc`/GC 授权；`TipExportProducerResume`（本仓库不存在这个符号）；真实 unlink M/V/L 或 A；
`PostSealCommittedProof` 完整 4 项门槛（仅实现"`.clr` 已 Authorized"/"`.abd` 已
ResumeAuthorized"这一半，`CURRENT.generation` 核对/`LastRemoteAckedTip` 覆盖检查/
`GenerationBridge` 绑定/journal drain-completeness 继续不做）；MigratedV2Started；生产环境接线
（继续 test-only，风险比 `raise_started_published()` 更尖锐——test-only 调用现在能把 `Intent.
phase` 推到终态，未来真实的 PostSeal/Abandon 恢复实现会被迫当成"真实清理流程已完成"的证据）。

### Seal-journal Round E `.xgc`（CompactionIntentGcAuthorizedWire）decode + loader[已实现]

PR #45 合并后，用户要求继续做 `.xgc`/GC 授权那一轮——本仓库自 Round D 起每一轮"明确不做"清单里
都挂着、从未真正开工的最后一块拼图。

**范围确认经过（研究阶段派了 2 个 Explore agent，结果一处被证伪，记进本条目作为经验）**：第一个
agent 核实"现有代码到底有多少"，第二个核实"spec 到底要求什么"。第二个 agent 的 spec 结论是真实
且关键的：真正合法的 `.xgc` CREATE，spec（`BINANCE_PRIVATE_REST_L4_SPEC.md:3624-3671`）要求
`.clr`/`.abd` 必须先被真实 unlink 掉才能写 `.xgc`（"Forbidden: CREATE while L/V/M/Started still
present"），且 `PostSealFinalizingClear`/`AbandonFinalizingClear` 两个 disposition 都硬性要求
`cleanup_auth_flags` bit0（journal drain-complete）——这两件事本仓库都做不到，用户据此确认这一轮
范围收窄为"只读 decode + loader"，跟 `CompactionIntentGcAuthorizedWire` struct 自己的文档注释
（`durable_control_plane.hpp:1710-1715`）"can decode/verify... but no production code path ever
constructs/publishes one"完全一致。

**但第一个 agent 的结论是假的**：两个 agent 都报告"`encode_compaction_intent_gc_authorized_wire`/
`decode_compaction_intent_gc_authorized_wire`/`VerifiedX` 包装类完全不存在，grep 零匹配"。真正
打开 `compaction_intent_codec.hpp` 准备写这部分代码时才发现，这三样东西——外加
`native/tests/test_compaction_intent_codec.cpp` 里完整的 CompactionIntentGcAuthorizedCodec
测试组（round-trip、legacy v1 拒绝、total_bytes 不符、undefined flag bits、disposition 越界、
MAC 篡改检测、截断 buffer，8 个测试）——**从 PR #34（"Round D — CompactionCandidateIntent
codec/genesis"，2026-08-09，本仓库最早的一轮）就已经存在**，`git blame` 直接确认，不是任何并发
写入或时序问题。类名是 `VerifiedGcAuthorized`（不是猜测中的 VerifiedCompactionIntentGcAuthorized）。
**教训，记进这一轮**：任何 agent 报告"某某代码完全不存在"这种否定性结论，在真正开始写代码填补那个
"空白"之前，必须自己用 Grep 工具原地复核一遍——这条纪律此前主要用于"审查类 agent 的发现是否
真实"，这次证明同样适用于"探索类 agent 的'找不到'结论"，且后果更严重（如果没有在写代码前发现，
会直接产出跟已有代码重复定义、编译失败的废弃工作）。

**重新核实后的真实缺口**（这才是这一轮实际做的）：`peek_compaction_intent_gc_authorized_kek_
key_id()` 不存在；`ValidatedArtifactName::for_xgc(build_nonce)` 只是注释占位
（`compaction_breadcrumb_io.hpp:174-176`）；`CandidateLease` 没有任何 `.xgc` 读方法或 friend；
没有任何 loader 类。

**已确认 `decode_compaction_intent_gc_authorized_wire()` 自己的既有分层设计（不是这一轮的产出，
只是核实清楚）**：跟 `CompactionCandidateIntentWire`/`CompactionIntentTransitionWire` 两个兄弟
类型同一种"inline 逐字段检查"风格（不是 `seal_export_migration_cleanup_abandon_codec.hpp` 那种
独立 `validate_*_shape()` 函数风格）——`decode_*` 只做结构+MAC 校验，**不**调用
`is_legal_cleanup_auth_flags()` 那套 disposition/flag 组合业务规则，是有意的分层（HMAC 只证明
"持有 key 的人写的"，业务合法性是独立纯函数的职责，见 `compaction_intent_codec.hpp:482-487` 的
既有注释），这一轮的 loader 沿用同一条边界，不额外调用 `is_legal_cleanup_auth_flags()`。

**实现内容**：
- `peek_compaction_intent_gc_authorized_kek_key_id()`（`compaction_intent_codec.hpp`）——固定
  偏移量 +24 读 4 字节 `kek_key_id`，不认证，照抄 `peek_compaction_candidate_intent_kek_key_id`
  的模式。
- `CompactionIntentGcAuthorizedLoader`（新文件 `compaction_intent_gc_authorized_loader.hpp`）
  ——照抄 `seal_started_abandon_loader.hpp` 的 peek-then-pin-then-decode 模式，唯一的结构性
  差异：`.xgc` 文件名带 `build_nonce`（不是固定字面量），所以 `load()`/`load_from()` 比既有六个
  breadcrumb loader 多接一个 `build_nonce` 参数。
- `CandidateLease::read_compaction_intent_gc_authorized(build_nonce, out)` + `friend class
  hy::CompactionIntentGcAuthorizedLoader;`（`compaction_lease.hpp`）——只读，没有加任何写/
  CREATE_NEW 方法。
- `ValidatedArtifactName::for_xgc(build_nonce)`（`compaction_breadcrumb_io.hpp`）——把已经写好
  10 天的注释占位变成真实实现，跟 `for_x1()` 同一个 `format_hex16` 模式，去掉 `transition_seq`
  那一段（`.xgc` 是每个 candidate 一份，不是每个 transition 一份）。
- 新测试文件 `test_compaction_intent_gc_authorized_loader.cpp`（18 个测试，照抄
  `test_seal_started_abandon_loader.cpp` 的 mock-lease 单测结构：round-trip、5 类 outcome/
  read-status 映射、format_version/total_bytes 非法、MAC 三处篡改点、未知 key、4000 次随机字节
  property 测试、`static_assert` 构造性检查——外加一个既有六个 loader 测试文件都没有的第 13 项：
  用真实 `CandidateLease` + std::ofstream 直接种 `.xgc` 文件（跟 `plant_watermark()` /
  plant_clr / plant_abd 同一先例），端到端验证 `for_xgc(build_nonce)` 命名 + 新读方法真的接得上，并验证
  `build_nonce` 不同时正确返回 `NotFound`，证明 `.xgc` 身份真的按 `build_nonce` 区分）。
- `test_compaction_intent_codec.cpp` 给新 peek 函数补 2 个测试（成功读取；buffer 太短返回
  false）。

**实现过程中真实抓到的一个 UBSan bug（不是这一轮引入的新设计问题，是复制既有测试模板时带出来的
既有缺陷，被新的随机种子/参数第一次触发）**：新 loader 测试文件的 mock lease
（MockCandidateLeaseForGcAuthorized::read_compaction_intent_gc_authorized）里
`std::memcpy(out.data(), canned_bytes.data(), n)` 在 canned_bytes 为空、`n==0` 时，
canned_bytes.data() 可能返回 nullptr——`memcpy` 第二个参数在 glibc/GCC 下带 nonnull 标注，
即使长度是 0，传 nullptr 仍然是 UB，WSL2 UBSan 4000 次随机字节 property 测试真的踩中并报出
"null pointer passed as argument 2, which is declared to never be null"。这一行代码是逐字照抄
已经合并的 `test_seal_started_abandon_loader.cpp` 的 mock 结构写的——核实后确认
`test_seal_started_abandon_loader.cpp` 和 `test_seal_started_migration_cleanup_loader.cpp`
两个已合并文件里有完全相同的未加保护写法，只是这两个文件里 property 测试用的固定 RNG 种子（跟这
一轮相同的 `0xC0FFEE`）配合各自不同的 wire-字节数分布上界，此前的具体随机序列凑巧没有同时踩中
"len==0 且 read_status==Ok"这个组合，不代表那两个文件的写法本身是安全的。这一轮把自己新增的
mock 加了 `if (n > 0)` 保护并确认修复后 4000 次迭代全过；另外两个已合并文件的同一个 bug 已经
spawn 一个独立后续任务去修，不在这个 PR 里顺手改（保持这个 PR 的改动范围只覆盖 `.xgc` 相关文件）。

**明确不做**：`.xgc` CREATE/写路径；真实 C/A unlink（需要单写者锁协议 + fault-injection 崩溃
安全矩阵，本条目上面"Seal-journal Round E `.xgc`"研究阶段记录的要求）；journal
drain-completeness 检查；`TipExportProducerResume`（本仓库不存在这个符号）；调用
`is_legal_cleanup_auth_flags()`（loader 沿用 decode 自己的既有分层，不在这一轮新增调用点）；
任何生产环境接线。

**验证（2026-08-18）**：
- MSVC Release 全量构建：0 warning。全量 ctest：1157/1157（含新增 20 个测试；1 个既有
  POSIX-only skip）。
- WSL2 GCC-14 Release（`HY_BUILD_DEMO=ON`）：1186/1186。
- WSL2 ASan+UBSan（`HY_BUILD_DEMO=OFF` 定向构建：test_compaction_intent_gc_authorized_loader +
  test_compaction_intent_codec + test_compaction_lease + compaction_lease_holder）：真实抓到
  上述 UBSan bug 并修复后，55/55（`.xgc` 相关）全过，无 ASan/UBSan 报告。
- WSL2 TSan：这一轮改了 `compaction_lease.hpp`（新 friend + 新读方法），`test_compaction_lease`
  在 `wsl_verify.sh` 的 run_thread 目标列表里，这次没有跳过——`ctest -L concurrency`
  58/58，两个负控均正确报出 `WARNING: ThreadSanitizer: data race`。
- `tools/spec_xref_check.py --quiet` / `tools/spec_enum_diff.py`：OK，同前几轮。

### Seal-journal Round E MigratedV2Started（V+M companion 写路径，重新诠释为"L 已是 238B v2"场景）[已实现]

PR #46（`.xgc` decode + loader）合并后，用户要求"下一步该怎么做？请你自主推进"。派了 2 轮
Explore agent 研究才收敛到这一轮的真实范围。

**第一轮排查（journal drain-completeness，已否决）**：本仓库没有任何生产 lease 类支持目录枚举
（`SealJournalStoreLease`/`CandidateLease` 全部只有固定文件名或参数化的单文件读写，这是六轮
review 定下的安全纪律），且 `.jts` 在 `.jhw` 已经被删除后（drain-complete 的目标状态本身）结构性
地无法用现有的 `SealJournalTombstoneLoader::scan_up_to_watermark`（依赖存活的 `.jhw` 才能算出
探测范围）枚举到。即使只做 spec 里"journal side"那半句窄定义，也需要先给 `SealJournalStoreLease`
发明一个前所未有的目录枚举原语——用户确认放弃这个方向。

**第二轮排查（MigratedV2Started，范围收窄）**：最初假设跟 `raise_started_published()` 同构。
核实后发现 spec 里唯一具体的 V+M 写序程序（`BINANCE_PRIVATE_REST_L4_SPEC.md:4002-4016`）明确
标注"Offline migration (operator tool only — never hot-path auto-upgrade)"——前置条件是"L 已经
是一份 legacy 192 字节格式的预先存在文件"，本仓库从未 decode/encode 过这个格式（只有一个字节数
常量 `kSealExportStartedLegacyV1Bytes = 192`，没有对应的字段布局/codec）。用户确认范围：只做
V+M 的写步骤（spec 步骤 3-5），把"L"重新诠释成本仓库真正会写的 238 字节 v2 L（即
`raise_started_published()` 已经写过的那份）——不碰 legacy 192B 格式，在头注释里显式声明这是
对 spec offline-migration 步骤的诚实改编，不是字面场景的完整实现。用户随后对第一版计划提出
ExitPlanMode 拒绝（无附言），紧接着转发一份 GPT Tier B 评审（10 条发现），要求据此优化调整
方案再执行。

**GPT Tier B 评审 10 条发现，逐条核实后采纳情况**：
1. **（已用 Grep 核实为真）`encode_seal_export_started_wire()`（`seal_journal_precondition_
   codec.hpp`）不会先调用 `validate_seal_export_started_shape()`**——只有对应的 `decode_*` 才在
   MAC 校验前调用；这跟本文件（`seal_export_migration_cleanup_abandon_codec.hpp`）自己的三个
   `encode_*` 都先 shape-validate、不合法返回 0 的纪律不一样，是该文件自己头注释里已经承认的
   已知未回填缺口。**采纳**：新增 Step 3.5，构造 V 后、编码前，自己调用一次
   `validate_seal_export_started_shape(v)`，不合法 → `VShapeInvalid`，不写任何文件。
2. V 应该整体复制 L 再覆盖可变字段（`SealExportStartedWire v = l;` 再覆盖
   `kek_key_id`/`registered_producer_mask`/`producer_count`/`ring_id`），不是逐字段列出 closed
   set——更不容易漏字段（`new_key_id` 是最容易漏的一个，测试
   PublishesVWithClosedFieldsCopiedFromL 专门断言这个字段）。**采纳**。
3. `VKeyNotFound` 单独存在；M 不需要独立的 key-not-found——复用 V 那次已经 pin 成功的同一把
   `v_kek_key_id`。**采纳**（`MigratedV2StartedPublishStatus` 枚举没有为 M 单开 key-not-found
   分支，`publish()` 的 Step 4 直接复用 Step 3 的 `v_pin`）。
4. 不额外做存在性预读——直接走既有 CREATE_NEW + collision byte-compare，不加一次 syscall、不开
   TOCTOU 窗口。**确认，非改动**（本来就这么设计）。
5. 不合并/削减 V 和 M 各自的 fsync 边界——V 必须先确认 `DurablyPublished` 才能进入 Step 4。
   **确认，非改动**。
6. `PublishedNamespaceUncertain` 必须逐文件保守处理，V 和 M 完全独立、各自立即 `return`，同一
   实例同样入参重试即使命中 byte-equal 碰撞也必须仍然返回 `PublishUncertain`——跟
   `X1WriteProvenanceMemory` 等既有 provenance-memory 同一纪律。**采纳**：`VWriteProvenanceMemory`/
   `MWriteProvenanceMemory` 两个独立结构体，`Uncertain` 分支各自立即 `return`，`DurablyPublished`
   才 `reset()`。
7. 线程安全边界写进类头注释——单 owner 线程，不为这条冷路径加锁。**采纳**（头注释点 4）。
8. 既有的 null/UB 防护纪律显式保持——构造函数用引用、磁盘字节全部走固定长度
   `std::array<std::byte,N>` + fixed-extent `std::span`、decode 前严格 read-exact-size →
   peek → pin → decode 的顺序。**确认，非改动**。
9. MAC 比较继续只经由既有 `decode_*` 内部的 `constant_time_equal()` 发生，本类自己不用
   memcmp/== 直接比对任何 MAC 字节。**采纳**（头注释点 8；`m.legacy_mac`/`m.v2_mac` 只是复制
   L/V 各自已验证的 trailer，不参与判定）。
10. 测试列表补全（幂等重试、M 的 MAC 只能用 v_kek_key_id 验证、VShapeInvalid 时验证 V/M 都不
    存在、legacy-192-byte-sized L 的显式回归等）。**采纳**，见下方测试小节。

**实现内容**：
- 新文件 `native/include/hengyuan/migrated_v2_started_publisher.hpp`——
  `MigratedV2StartedPublisher` 类，非 phase-advancer（不属于 `IntentPhaseAdvancer`，从不推进
  `Intent.phase`）。`publish(build_nonce, v_kek_key_id, registered_producer_mask,
  producer_count, ring_id)` 实现 Step 0（读+验证 Intent，精确要求
  `phase == StartedPublished`）→ Step 1（读 L 的原始字节+decode+MAC 验证，`.mac` 供 Step 4
  的 `legacy_file_digest` 输入用真实磁盘字节而非重建）→ Step 2（核对 L 绑定字段真的匹配这个
  Intent，含 `L.new_generation == Intent.target_generation`）→ Step 3（整体复制 L 构造 V + 
  shape-validate + pin `v_kek_key_id` + 编码 + CREATE_NEW，`Uncertain` 立即返回）→ Step 4
  （只在 V 确认 `DurablyPublished` 后执行：SHA-256(L 原始字节)/SHA-256(V 编码字节) 作为
  `legacy_file_digest`/`v2_file_digest`；`legacy_mac`/`v2_mac` 直接复制 L/V 各自已验证的
  trailer；复用 Step 3 的 pin 编码 M + CREATE_NEW，`Uncertain` 立即返回）。
- `compaction_lease.hpp` 新增：`friend class hy::MigratedV2StartedPublisher;` +
  `CandidateLease::create_seal_export_started_migration_no_replace()`（CREATE_NEW，方法体
  照抄 `create_seal_export_started_no_replace` 的模式，文件名用既有的
  `ValidatedArtifactName::for_seal_export_started_migration()`）。V 复用既有的
  `create_seal_export_started_no_replace(/*legacy_or_greenfield=*/false, ...)`——这个方法本来
  就支持写两个文件名中的任意一个，这一轮只是第一次拿 `false` 调它，不需要新增方法。
- 新测试文件 `native/tests/test_migrated_v2_started_publisher.cpp`（15 个测试，真实文件 I/O，
  两把不同字节内容的 KeyRing key 分别签 L 和 V/M，使"M 的 MAC 只能用 v_kek_key_id 验证"这条
  断言真正有意义而非平凡为真）：成功路径（PublishesVWithClosedFieldsCopiedFromL 逐字段断言 V
  跟 L 完全一致，尤其 `new_key_id`；PublishesMWithCorrectDigestsAndMacs 用重新编码的 L/V 字节
  独立核算 digest/mac 是否吻合）；MacOnlyVerifiesUnderVKeyNotLegacyKey（M 的字节用 L 的 key
  decode 必须返回 `ChecksumMismatch`）；IdempotentRetrySameInputsReturnsPublished；
  RefusesWhileReserved/RefusesWhilePostSealFinalizing（后者真实调用
  `raise_post_seal_finalizing()` 把 Intent 推过 StartedPublished，证明门槛是精确相等不是
  `>=`）；RefusesForeignBuildNonce；L 相关三个（`LNotFound`、MAC 篡改 `LCorrupt`、**legacy
  192 字节尺寸的 L 显式回归 `LCorrupt`**——证明这个类复用的 `decode_seal_export_started_wire`
  只认 238 字节 v2）；RefusesWhenLForeignBinding；RefusesIllegalTopologyAndWritesNeitherVNorM
  （`registered_producer_mask==0`，并验证 V/M 事后都不存在）；RefusesWhenVKeyNotFound；
  VWriteConflictReturnsVWriteFailed/MWriteConflictReturnsMWriteFailed。
- 源码走查（非跑起来的测试，`Uncertain` 路径本身是既有四个 `raise_*` 函数的测试套件都没有强行
  构造过的平台级不确定性场景，这一轮同样不专门造 mock 触发）：确认 `VWriteProvenanceMemory`/
  `MWriteProvenanceMemory` 相互独立、`Uncertain` 分支在源码里确实立即 `return` 不下坠到下一步
  （`migrated_v2_started_publisher.hpp:313`/`:383`）。

**明确不做**（头注释显式声明）：legacy 192 字节 L 格式的 decode/校验；真实 operator 交互/CLI；
接入任何真实触发流程；`.clr`/`.abd`/`.xgc` 相关的任何东西。

**验证（2026-08-22）**：
- MSVC Release 全量构建：0 warning（`/W4`）。全量 ctest：1172/1172（含新增 15 个测试；1 个既有
  POSIX-only skip）。
- WSL2 GCC-14 Release（`none` 档，`HY_BUILD_DEMO=ON`）：1201/1201。
- WSL2 ASan+UBSan（`address` 档，`HY_BUILD_DEMO=OFF` 定向构建：
  test_migrated_v2_started_publisher + test_compaction_lease + compaction_lease_holder +
  test_compaction_intent_store，规避这台 WSL2 VM 在全量 demo ASan 构建下的既知 OOM）：48/48，
  无 ASan/UBSan 报告。
- WSL2 TSan（`thread` 档）：这一轮改了 `compaction_lease.hpp`（新 friend + 新写方法），从设计
  阶段起就规划了 address/thread 两档，不是先跳过再回头补——`tools/wsl_verify.sh` 的
  `run_thread()` 目标列表新增 test_migrated_v2_started_publisher（跟已有的
  test_compaction_lease/compaction_lease_holder/test_compaction_intent_store 同一条
  "本地覆盖比 CI 的 tsan-concurrency job 更宽"的既有先例，CI 那个 job 本身只构建纯并发原语，
  不构建这几个）。`ctest -L concurrency` 73/73（含新增 15 个测试），两个负控
  tsan_control_relaxed_ring/`tsan_control_export_worker_dual_consumer` 均正确报出
  `WARNING: ThreadSanitizer: data race`。
- `tools/spec_xref_check.py --quiet`：OK（`migrated_v2_started_publisher.hpp` 已加入该工具的
  搜索文件列表；测试名/ExitPlanMode 工具名按既有惯例去掉反引号）。
  `tools/spec_enum_diff.py`：OK（唯一警告是既有的 `SubmitOutcome::RateLimited` spec-ahead-of-code，
  跟这一轮无关）。

### Phase 1：共享 DurableLogStore + ControlPlaneLogSink（以下 DurableLogStore/ControlPlaneLogSink
及其成员方法均为本轮新引入的实现层符号，代码落地前不作为 spec_xref_check.py 反引号登记项）

`DurableControlPlaneSink` 真实实现 / `orchestrate_submit` 热路径接入 / 密钥轮换 /
`ExternalAnchorClient` 总路线图（5 个 Phase）的第二个执行单元，紧接上面"Phase 0：共享 durability
基础设施"小节交付的 KEK/KeyRing/keyed frame v4 底座。这一轮把这套底座接成一个真正能用的
`DurableControlPlaneSink` 具体实现（新类 ControlPlaneLogSink），并顺带抽取一个 `DurableAuditSink`/
ControlPlaneLogSink 两者共用的平台 I/O 层。

**范围决定及其演变**：起点是用户拍板"只做持久化机制，业务规则验证留待后续"——11 个 append 方法
只做真实的 fsync/哈希链帧/tip-anchor/KeyRing 支持的真实 key_id 选择，不实现每个方法自己
SPEC-METHOD 注释里那些跨帧业务校验规则（`wait_generation` 顺序、`attempt_ordinal` 不允许跳号、
compaction 会话 baseline 校验等）。第一版计划据此设计了 `recover_control_plane` 的纯
latest-frame-wins fold，并把文件锁/fsync/tip-anchor 平台代码按 `DurableAuditSink` 现成模式重新
实现一份（不碰那个文件）。用户随后转发一份外部（GPT）评审，指出两处架构级风险，核实后确认都成立，
拍板了两处修正：

1. **纯 latest-frame-wins 会把已被 `FreezeClear` 清除的 freeze 重新报告为 active、把过期
   `WaitSatisfied` 当作当前证据**——完整修复需要跨帧推理，属于业务规则范畴，但这个具体安全隐患
   足够窄、足够关键，值得在这一轮堵上。**决定**：只加两条窄的安全关键 fold 规则（见下方
   ControlPlaneLogSink 条目），append 时序校验（`attempt_ordinal` 不跳号等）依然全部延后——
   这不推翻原有范围决定，只是把"recovery 不能把已撤销的危险状态报告为仍然有效"划进机制范畴，
   而不是业务范畴。
2. **文件锁/fsync/tip-anchor 平台代码不应该在新 sink 里重新抄一份**——会形成两套独立维护的崩溃
   一致性代码，长期语义漂移。**决定**：这一轮抽取共享的 DurableLogStore（`durable_log_store.hpp`，
   新文件），`DurableAuditSink` 重构为委托调用——**纯重构，不改变对外行为**，验证依据是
   `test_durable_audit_sink.cpp` 本轮零改动、原样重跑全绿。

**这一轮仍然不做**：11 个 append 方法的跨帧业务校验规则本体（`wait_generation` 顺序、
`attempt_ordinal` 不允许跳号、`arm_ordinal`/`satisfaction_ordinal` 引用完整性、compaction 会话
baseline 校验等）——刻意延后，`recover_control_plane` 里 `out_uncleared_epoch_count` 仍是 0/1
简化、`out_has_wait_arm` 仍是纯 latest-wins。真正的运行时密钥轮换生命周期（Phase 4 的范围）也不做
——ControlPlaneLogSink 的 active_key_id 构造后不可变，没有运行时切换接口。

- **DurableLogStore（新文件 `durable_log_store.hpp`）**——非多态、非 ABI 冻结的内部实现细节类
  （不同于 `DurableControlPlaneSink` 这种 spec-pinned 接口），把 `DurableAuditSink` 现有的文件锁
  （POSIX flock/Windows 无共享 CreateFileA）、open/close、append_and_fsync、tip-anchor 原子替换
  （`.tmp`写+rename/MoveFileEx+父目录fsync）原样搬迁。新增两个读取原语：read_whole_log（行为
  与 `DurableAuditSink` 现有 `read_entire_log` 逐字节等价，供其委托调用，是"零行为变化"验证的
  核心）、read_chunk（有界流式读取，仅供 ControlPlaneLogSink 使用——`DurableAuditSink` 不改
  行为，继续用整份读入）。
- **`DurableAuditSink` 的重构（改 `durable_audit_sink.hpp`）**——私有面新增一个 DurableLogStore
  成员，7 个私有 I/O 方法体替换为对它的薄委托调用。类的公开接口/行为一律不变；本轮**不改**它的
  `key_id=0u` 硬编码调用点（那是 Phase 2 的范围，与这次重构无关）。
- **ControlPlaneLogSink（新文件 `control_plane_log_sink.hpp`）**——`DurableControlPlaneSink` 的
  真实实现，基于 DurableLogStore：
  - active_key_id 是构造参数，**构造后不可变**（`const` 成员），没有运行时切换接口；每次
    `append_*` 都做一次实时的 `KeyRing::active_key()` 查找（从不跨调用缓存）。查找失败（未知/
    已退役 key_id）→ append 返回 `Failed`，**不 fence**（可恢复的配置错误）。
  - **恢复时 key 解析的处理不同于 append 时**：`peek_frame_key_id()` 读出每帧自己的 key_id，
    查找失败（未知/已退役/环境不匹配）→ **`Corrupt`（fence）**——已落盘、MAC 链上的帧签名 key
    在恢复时解析不出来，说明当前进程的 `KeyRing` 环境和写入时不匹配，唯一安全选择是拒绝恢复。
    前提条件：调用方必须在构造这个 sink 之前，把日志里所有仍被引用的 key_id 都通过
    `load_wrapped_key()` 加载进 `KeyRing`。
  - `recover_control_plane`：对多数记录类型是 latest-frame-wins（同 Phase 0 之前的原始设计），
    但对 `RateLimitFreeze`/`FreezeClear`/`FreezeWaitSatisfied` 三者加三条**安全关键** fold 规则：
    (a) 扫描到**合法**的 `FreezeClear` 帧时（`check_freeze_clear()`，见上文冻结子系统），`out_has_freeze` 置 false，
    之后若有更新的 `RateLimitFreeze` 帧再重新置 true；(b) `out_has_wait_satisfied` 只有在当前这一段里有合法的
    `FreezeWaitSatisfied`（引用在它之前的合法 Arm，见上文“等待证据”）且其 `wait_generation` 仍等于折叠值时才为 true，
    跨代、跨段的残留证据一律视为不满足；(c) 未解除的一段冻结取它**全部**帧的
    折叠（`fold_rate_limit_freeze`：最晚截止时刻、最长等待、最大代数、最严重来源），不是最后一帧——否则较短的一帧会缩短等待、
    普通 429 会盖掉永久冻结；出现第二个未解除的 epoch 时合并两者并报告 2（“多于一个”），此后任何单个 epoch 的解除或等待证据都不作数。
    这三条是从"业务规则"里挑出来实现的部分。8 槽 `FreezeProbeAttemptPayload` 环：索引 0 最老，
    最后一个已填充索引最新。
  - 恢复扫描是**流式**的（通过 DurableLogStore 的 read_chunk 原语，按帧边界读取，先校验
    `payload_length` 不超过本轮新引入的 kMaxControlPlaneFrameBytes 常量再分配/读取），不整份读入文件——防止
    恶意/损坏文件在启动期把内存吃爆；这一点特意不同于 `DurableAuditSink`（后者保留整份读入以维持
    行为不变）。
  - `supports_compaction()` 返回 `false`；`append_compacted_freeze_snapshot`/
    `append_compacted_wait_evidence`/`append_seal_journal_apply` 均返回 `Failed`、不 fence——与
    这个接口里其余"不支持的记录类型返回 Failed"的既有写法一致，不新增 `AuditAppendResult::Status`
    第 3 个值。
- **`control_plane_frame_codec.hpp`（新文件）**——11 种 payload 类型各自的 encode/decode 函数对
  + 帧封装函数，复用 `durable_frame_codec.hpp` 的 `detail::` 原语，不修改那个文件本身（它的定位
  仍是 OrderEvent 专用）。`SymbolRegistrySnapshotPayload` 的变长 `SymbolRules` 数组：本地定义
  一个新常量 kMaxSnapshotSymbols = 64（`durable_control_plane.hpp:531` 注释引用的 `kMaxSymbols`
  常量未在该文件定义，只在不相关的 `binance_json_parser.hpp`/`input_validator.hpp` 里定义，这是
  既存小缺口，非本轮引入）。**防溢出纪律**：decode 时先校验 `payload_length` 派生的 entry_count
  不超过 kMaxSnapshotSymbols，校验通过后才做基于它的乘法/缓冲区定位，不允许先乘后比较——
  `entry_count` 来自不可信的帧头字段。所有 `pad[3]` 等保留字段 encode 时清零、decode 时校验
  必须为零。

`spec_enum_diff.py` 本轮**零改动**（零新增枚举）；`spec_xref_check.py --quiet` 需重跑并通过——
新增文字里非 spec 转写的实现层标识符（DurableLogStore、ControlPlaneLogSink、
kMaxSnapshotSymbols 等）均未加反引号，避免误报"未在任何搜索文件命中"。

### Phase 2：DurableAuditSink 接入 KeyRing

`DurableControlPlaneSink` 真实实现 / `orchestrate_submit` 热路径接入 / 密钥轮换 /
`ExternalAnchorClient` 总路线图的第三个执行单元。Phase 0（PR #18）建了 KEK/KeyRing/keyed-frame-v4
底座；Phase 1（PR #22）用这套底座建了第一个真实消费者 ControlPlaneLogSink，同时把
`DurableAuditSink` 的平台 I/O 抽成共享的 DurableLogStore，但没有接 KeyRing——`append_durable()`
仍然用字面量 `key_id=0u`，tip-anchor 也是同样的硬编码（见上面"durable 审计日志"条目 §6.1.1.2
bullet 和"Phase 0"小节开篇行）。这一轮把 `DurableAuditSink` 接上真正的 KeyRing，范围完全对齐早就
写好的预告：先支持按 key_id 正确验证，**不要求这一步就有运行时轮换**——真正的运行时密钥轮换生命
周期依然是 Phase 4 的范围，`KeyRing` 本身无内部并发保护这一点也已经在 Phase 1 那轮外部评审里定过
调（运行时轮换的并发安全设计整体留给 Phase 4），这一轮不重复展开。

设计上尽量镜像 ControlPlaneLogSink（Phase 1 建立的先例），但有三处刻意不同，照搬会引入真实回归：

1. **`finalize_scan_with_anchor_check()` 保留 4 参数签名和"迟到 fsync 窗口"容忍分支**——
   `DurableAuditSink` 版本比 `ControlPlaneLogSink` 的同名方法多一个 `macs_by_sequence` 参数，
   包含一段 `anchor.sequence_number < log_tip_sequence` 时仍可判 Clean 的容忍逻辑（只要 anchor
   声称的 mac 匹配日志里对应 sequence 的真实帧 mac）。这一轮只换这个方法内部解析 anchor 签名
   key 的来源，不向 `ControlPlaneLogSink` 的 3 参数版本看齐。
2. **`peek_frame_key_id()` 失败不等于 `Corrupt`**——它自己的头注释明确写了"返回 false 不代表
   Corrupt"，只需要 6 字节；`decode_order_event_frame()` 自己的 Truncated 判断需要 27 字节。
   如果 peek 失败就直接返回 `Corrupt`，会把真正的断尾崩溃（残留字节 < 6）误判成损坏——round-6-P0
   torn-write-vs-corruption 区分本身要保护的场景。正确处理：peek 失败时用全零哑元 key 继续调用
   `decode_order_event_frame`，让它自己的 27 字节长度检查接管，正确分类成 `Truncated`；只有
   peek **成功**之后 `key_ring_.active_key()` 查找失败，才是真正的"签名 key 在当前环境解析不出
   来"，返回 `Corrupt`。
3. **tip-anchor 改为 peek 自身的 `key_id` 字段，而不是直接假设 active_key_id_**——新增
   `detail::peek_tip_anchor_key_id()`（同 `peek_frame_key_id` 的哲学：只读 key_id 字段，不验证
   MAC，返回 false 只代表长度不够）。MAC 验证通过之后，还新增一条一致性校验：**非空日志时，
   anchor 自己的 `key_id` 必须等于构造函数传入的 active_key_id_，不一致即 `Corrupt`**——防止
   "重启时把 active_key_id 参数悄悄换成别的值，却被静默当成有效接受"这种配置错误/未授权身份
   切换。用现有的 `RecoveryScanStatus::Corrupt`，不发明新枚举值。

其余改动：构造函数签名变为 `(const std::string& path, KeyRing& key_ring, std::uint32_t
active_key_id)`；移除原来持有原始 key 的私有成员和手工 HMAC block-derive 逻辑（职责移交
`KeyRing`，Phase 0 已建立）；`append_durable()` 每次实时 `key_ring_.active_key(active_key_id_, ...)` 查找（实现层
私有成员命名，不作为登记符号），失败 `Failed` 不 fence（可纠正的配置错误，同 Phase 1
ControlPlaneLogSink 内部 append_generic 辅助方法的先例，这是本轮**唯一新增**的 Failed-不-fence
路径——既有的"encode/I/O 失败一律 fence"行为不变，不是这一轮范围）；`ExportTuple.key_id` 从字面量
`0` 改成 active_key_id_；没有 `set_active_key_id()`（Phase 4 才做）。

**明确排除的范围**（外部评审提过、核实后判定不适用/超出这一轮边界，附理由，避免未来误以为遗漏）：

- **legacy `key_id=0` 数据迁移不做**：`git log` 确认这个仓库从未写过真实 durable 帧（`SubmitPort`
  仍是 mock-only），零真实部署数据=零迁移成本——同 Phase 0（v3→v4）、Phase 1（DurableLogStore
  重构）已经用过两次的理由。
- **不可变 key 快照架构不做**：Phase 1 那轮外部评审已经提过同一个问题，用户当时的拍板是"运行时
  轮换的并发安全设计整体留给 Phase 4"，这一轮不重新翻案。
- **`BinanceEnvironment` 环域绑定/独立密码学评审不做**：Phase 0 已经最大限度披露过 HY-KEKWRAP-v1
  "不是标准 AEAD"的边界；"上线前需要真正的密码学评审"是 `CLAUDE.md` 本身早就声明的、这整个仓库
  的常态背景，不是这一轮的缺口；环域绑定是超出"接入 KeyRing 做 key 选择"范围的架构改动。
- **recovery 改流式扫描不做**：和"接入 KeyRing"无关，且正面违反 Phase 1 刚定的"`DurableAuditSink`
  保持整份读入以维持行为不变"这一决定。

**测试范围**：`test_durable_audit_sink.cpp` 16 个既有用例，15 个只改构造机制（`DurableAuditSink
sink(base_path_, test_key())` → `DurableAuditSink sink(base_path_, *key_ring_, 1)`），断言不变；
原有的"错误 key 重启即 Corrupt"用例重新表述为"用一个从未加载过该 key_id 的 KeyRing 做恢复"，镜像
Phase 1 ControlPlaneLogSink 测试套件里对应的未知帧签名 key 场景（并补上原来漏掉的 `fenced()`
断言）。新增 3 个测试：MAC 验证成功但 anchor 的 key_id 与 active_key_id_ 不一致依然拒绝（直接
验证第 3 条设计要点）、断尾 < 6 字节场景（直接验证第 2 条设计要点的 torn-tail 修正）、跨真正独立
`KeyRing` 实例的持久化重建（用 `add_key()` 拿到的 wrapped-key 记录在一个全新 `KeyRing` 对象上
`load_wrapped_key()`，而不是像其余测试那样跨"重启前后"复用同一个内存 `KeyRing` 对象——这是外部
评审指出的一个真实测试质量问题，之前包括 Phase 1 的 ControlPlaneLogSink 测试套件在内都没有真正
测过这条路径）。

`spec_enum_diff.py`/`spec_xref_check.py` 均**零改动**——本轮零新增枚举。

### Phase 3：orchestrate_submit() 接入热提交路径（durable-before-send）

`DurableControlPlaneSink` 真实实现 / `orchestrate_submit` 热路径接入 / 密钥轮换 /
`ExternalAnchorClient` 总路线图的第四个执行单元。Phase 0-2（PR #18/#22/#23）建好了
KeyRing/DurableLogStore/`DurableAuditSink` 底座并接上了真实 key 选择，但 `orchestrate_submit()`
（`live_submit_orchestrator.hpp`）从未真正调用过 `DurableAuditSink`——热路径至今只写内存态的
`AuditRingSink`（fire-and-forget，进程崩溃即丢失）。这一轮实现
`SUBMITPORT_REAL_IMPLEMENTATION_SPEC.md` §3/§6.2/§6.4（**权威出处订正**：早期一轮 subagent 调研
把这部分内容误标成本文件的行号——本文件只有 780 行，不存在那些行号；真正的出处已直接读源码核实，
是 `SUBMITPORT_REAL_IMPLEMENTATION_SPEC.md` 的 §3 行748-869、§6.2-6.4 行1546-1672）规定的
durable-before-send 纪律：网络发送前必须先拿到 `OrderIntentCreated`（CONFIRM 之前）和
`OrderSubmitPrepared`（发送前）两个真实落盘 Ack，响应结果本身也必须先落盘 Ack 才能转态/释放
in-flight 槽位。

**新增符号**：
- `AuditEventType::OrderSubmitPrepared = 20`——顺序取现有枚举末尾的下一个空位。两份 spec 都从未
  把 `AuditEventType` 转写成真正的 ` ```cpp ` 代码块（只在 prose 里提及这个记录类型），因此这个
  新增值**完全不会被 `spec_enum_diff.py` 感知**——它只 diff 从 spec 代码块里提取出的枚举定义；
  这里不能声称这条变更会被那个工具捕获，正确性靠 `spec_xref_check.py` + 人工审阅。
- `OrchestratorGate::AuditWriteNotAcked = 22`——spec 钉死的数值
  （`SUBMITPORT_REAL_IMPLEMENTATION_SPEC.md:845`），延续 `SubmitStaleRulesVersion = 21` 已经建立
  的先例：18-20（`SubmitPartialFill`/`SubmitFilled`/`SubmitRateLimited`）继续刻意留空，不重新编号
  占用。
- `DurableOrderAuditPort`（`live_submit_orchestrator.hpp` 新增；SAFE-03 切片 1 起原样搬到
  `durable_order_audit_port.hpp`，好让 `order_tracker.hpp` 命名同一类型；函数指针注入结构体，
  `AppendFn`/`FencedFn`/`user_data`，`SubmitPort` 已经建立的风格）+
  `OrchestratorContext` 新增的 `durable_audit` 字段（值类型，未接线时 `is_valid()==false`，按 fenced
  处理）——外部评审 + 用户拍板的依赖注入方式：`durable_audit` 是真实文件 I/O，和 `SubmitPort`
  代表的真实网络 I/O 同一类依赖，这个文件"只有 `SubmitPort` 被注入 fake、其余依赖
  （`AuditRingSink`/`KillSwitch`/`InFlightRegistry`）直接用真实实例"的既有测试哲学对
  `durable_audit` 不适用。`make_durable_order_audit_port(DurableAuditSink&)` 提供薄 adapter，
  给少量真实文件 I/O 集成测试使用；其余既有 gate 逻辑测试改用一个轻量确定性 fake 后端，可以精确
  构造"仅 Intent 失败"/"仅 Prepared 失败"/"仅 Outcome 失败"，不再需要靠破坏磁盘文件这种粗粒度
  手法做故障注入。

**连带修复（必须和新枚举值同一提交，否则留下不安全中间态）**：`durable_frame_codec.hpp` 的
`is_legal_audit_event_type()` 硬编码上界是当前最后一个枚举值（`RateLimitApproaching`）——每次
`decode_order_event_frame` 都会跑这个范围检查。新增 `OrderSubmitPrepared` 后如果不同步把上界抬高
到它，`encode` 阶段不会报错，但任何后续 `run_recovery_scan()`（包括真实进程重启，也包括这一轮
新增的"重启验证 3 帧落盘"集成测试）会把合法的 `OrderSubmitPrepared` 帧误判成 `Corrupt`——这是
追踪 wire 路径才发现的连带缺口，两份 spec 的 prose 都没有明写。

**第二处连带修复（实现阶段实测发现，不是设计阶段能预见的）**：`live_submit_orchestrator.hpp` 新增
`#include <hengyuan/durable_audit_sink.hpp>` 后，MSVC 编译立即在 `order_tracker.hpp`/
`transport_policy.hpp` 里报出一批 `min`/`max` 相关的 C2589/C2059 语法错误——根因是
`durable_log_store.hpp`（经由 `durable_audit_sink.hpp` 传递 include）在 Windows 下 include
`<windows.h>` 时从未定义 `NOMINMAX`，而这次新增的 include 顺序恰好把它排到了
`order_tracker.hpp`/`transport_policy.hpp`（两者都用到 `std::numeric_limits<T>::max()` 一类的
标识符）前面，导致 windows.h 的 `min`/`max` 宏在同一个编译单元里污染了后续代码。这是一个此前
一直存在、但从未被两个 include 顺序同时触发过的潜伏缺陷，不是这一轮设计本身引入的新问题——修复
方式是给 `durable_log_store.hpp`、以及同样有这个隐患的 `kek_loader.hpp`/`env_loader.hpp`（都用
同一段 `WIN32_LEAN_AND_MEAN` + `#include <windows.h>` 写法）统一补上 `#ifndef NOMINMAX #define
NOMINMAX #endif`，随核心实现提交一起落地。

**行为改变**：`Submitting` 转态时机从"in-flight 注册成功后立即转"后移到"`OrderSubmitPrepared`
真正落盘 Ack 之后"——spec 明确指出这是修正一处历史 P0（`OrderState::AbortedPreSend` 当初被引入
就是为了绕开"转态和 in-flight 注册绑死、Gate 7/8 失败路径没有合法转态可撤销"这个坑，后来该状态
本身又被移除，见上面事件时间线第 5 条）。响应结果（Gate 13 的 5 分支 switch）同样先落盘 Ack、
再转态/释放，失败时 `result.order.state` 完全不碰，天然停在进入 switch 时的 `Submitting`，靠
代码顺序自然达成"失败时留在 Submitting"，不需要显式回滚。

**显眼披露（刻意不修，不是遗漏）**：outcome 阶段落盘失败时，订单静默停在 `Submitting`、
`InFlightRegistry` 槽位不释放、也不推入 `ctx.to_reconcile`（spec §6.4 原文："do NOT transition
to Ambiguous in the hope of reconciling in THIS process — that path is unreachable under a
fenced sink"）——如果进程本身不崩溃、不重启，这个订单会在进程剩余生命周期里一直卡在
`Submitting`，没有任何主动告警，直到下一次进程重启由 `recovery_scan()` 重新归类成 `Ambiguous`
才继续 reconciliation。这是 spec 自己的保守设计（fenced sink 下这个进程已经没有安全的方式继续），
这一轮刻意不修。

**明确排除的范围**（外部评审提过，核实后判定不适用/超出这一轮边界，附理由）：

- **不发明 `fence_and_stop_l5()`/`escalate_via_out_of_band_channel()`**：这两个名字只在 spec
  prose 里松散重复出现，全仓库 `native/` 从未真正定义过任一签名。`durable_control_plane.hpp`
  自己的治理原则是"TRANSCRIBE, NEVER INVENT"。"停止 L5"这个效果已经由 Phase 2 建立的
  `DurableAuditSink` 自我 fence 纪律自动保证——一旦真正 Failed，之后每次 `append_durable()` 都
  立即返回 `Failed`，下一次 `orchestrate_submit()` 会在最早的 Gate 5（Intent）就重新失败，到不了
  CONFIRM/in-flight/发送。`DurableOrderAuditPort::fenced()` 已经足够让调用方按需查询、自行决定是否
  告警。
- **不把 `AuditAppendResult::Status` 从 2 值扩成 4 值**：这个类型的 2 值定义（`Acked=0`/`Failed=1`）
  已经在 Phase 1 的 ledger 里明确记录过"不引入第 3 个值"，这一轮不翻案。规格自己对"Failed"的所有
  子情况都执行同样保守的动作（不转态、不释放、留给 recovery 判定真相），更细的状态区分对正确性
  没有实际增益。
- **不新增跨 context/sink 的共享 cacheline 对齐提交栅栏**：这个代码库从 Phase 0 起反复确认的架构
  前提是单一热线程调用 `orchestrate_submit()`，`DurableAuditSink` 自己的头注释也明写"单写者，
  无内部同步"——多线程并发提交本来就被架构排除，不是这一轮引入的新风险。
- **不给 `OrderSubmitPrepared` record 补新固定大小 wire 类型**：这一轮的安全属性只要求"recovery
  能正确判断订单曾经到达 Prepared 边界"，现有 `AuditRecord` 的 COID/symbol/price/qty/
  `resulting_state` 已经足够；更完整的取证记录是合理的未来增强，不是这一轮的范围。
- **`EscalatedToOperator`/`EscalatedLedger`/`OrderOperatorResolved`/§6.5 容量记账生命周期不做**：
  用户已明确确认这一轮不做，留待后续单独排期——这是 InFlightRegistry 容量耗尽的独立问题，和
  "接入 durable-before-send 门禁"是两件不同的事。
  （2026-10-25 补记：`OrderOperatorResolved` 的证据 / 栅栏 / 离线工具 / 读者规则已有设计与模型，见 docs/OPERATOR_RESOLUTION_DESIGN.md 与
  formal/operator_resolution.tla；仍无实现，`EscalatedLedger` 的容量记账部分仍未排期。）
- **`is_exchange_final()`/`is_terminal()` 在释放点的用法维持现状不变**：已核实今天 Gate 13 逐分支
  硬编码"只有 `Rejected` 释放"，恰好和 `is_exchange_final()` 对这 5 个可达结果（`Accepted`/
  `Rejected`/`Timeout`/`NetworkError`/`StaleRulesVersion`）的判定完全一致；把它泛化成真正的
  `is_exchange_final()` 驱动释放是 `PartialFill`/`Filled` 那部分的事，这一轮不做。

**已核实为真、但判定为既有限制、这一轮不处理**：`AuditRingSink` 固定 1024 容量
（`audit_trail.hpp:127`），满了不自动 drain，`can_submit_order()` 报 `Unavailable` 而不是覆盖旧
记录——这是刻意设计（ADR-019 D10），从这个文件存在第一天起 Gate 1（`AuditUnavailable`）就依赖
这个容量上限，和 durable audit 的健康状况完全独立。这一轮没有新增任何 `ctx.audit->append()`
调用点（Prepared 阶段刻意没有内存态副本），不会让这个既有限制变得更差，也不会修它。

**测试范围**：既有 39 个 `orchestrate_submit`/`OrchestratorContext` 测试（`test_live_submit_
orchestrator.cpp` 32 + `test_reconcile_concurrency.cpp` 相关线程用例）改接一个默认"从不失败"的
fake `DurableOrderAuditPort` 后端，断言不变；新增 4 个用 fake 精确构造的故障场景用例（Intent 失败
/Prepared 失败/Outcome 失败/端口完全未接线），直接验证三处"失败时不转态/不释放"的安全关键行为；
新增至少 2-3 个真实文件 I/O 集成测试（真实 `KeyRing`+`DurableAuditSink`+
`make_durable_order_audit_port`），验证端口 adapter 接线正确、3 帧按正确顺序真实落盘且可恢复。
`native/src/live_submit_evidence_harness.cpp` 的 `gate_name()` 穷举 switch（无 `default:`）补
`AuditWriteNotAcked` 一个 case——`OrchestratorGate` 一旦加进这个值，这是硬编译约束，不是可选项；
该文件的测试 fixture 同步接上真实 `KeyRing`+`DurableAuditSink`，否则演示场景会全部先在新 Gate 5
处失败（fixture 是这个 harness 自己的本地结构体名，未登记进 `spec_xref_check.py` 的搜索文件列表，
不作为跨文件核对符号）。

`spec_enum_diff.py` 对本轮两个新枚举值分别确认：`OrderSubmitPrepared` 不参与 diff（两份 spec 都
未把 `AuditEventType` 转写成代码块）；`AuditWriteNotAcked` 走既有的仅追加数值模式，零冲突。
`spec_xref_check.py --quiet` 需重跑并通过。

### Phase 4：真正的运行时密钥轮换生命周期（DurableAuditSink + ControlPlaneLogSink）

`DurableControlPlaneSink` 真实实现总路线图的第五个执行单元（Phase 0-3 均已合并：PR #18/#22/#23/#24）。
`KeyRing`（Phase 0）本身早就支持持有多个 key_id、按 id 查找、按 id 退役，但 `DurableAuditSink`/
`ControlPlaneLogSink` 从 Phase 0 起就反复明确把"真正的运行时密钥轮换"排除在范围外：两个类的
`active_key_id_` 都是构造参数、`const` 成员，构造后不可变，没有 `set_active_key_id()` 或任何运行时
切换入口——每一轮的 ledger 都写着同一句话"运行时轮换的并发安全设计整体留给 Phase 4"。这一轮把这句
反复出现的欠账还上，并按用户明确要求，给轮换动作本身落一条专门的、可验证的 durable 记录，而不是
只靠"后续帧的 key_id 变了"这种间接证据。

**执行过程中的一次真实自我纠错，记在这里避免以后重复踩坑**：最初的设计把这条记录做成
`DurableRecordType::KeyRotated = 17`，调研当时错误地认为两份 spec 文档从未把 `DurableRecordType`
转写成真正的代码块（把它和 Phase 3 `AuditEventType` 的情况搞混了）。`tools/spec_enum_diff.py`
在实现落地后立刻抓到了这个错误——`DurableRecordType` **确实**是一个真正 spec-transcribed 的
代码块（`docs/BINANCE_PRIVATE_REST_L4_SPEC.md:2511-2561`，止于 `SealJournalApplied=16`），该工具
对这类"持久化 wire discriminator"零容忍任何 spec 里没有的新枚举值，判定为 `NAME_CONFLICT`，
build-failing，且没有 delta/白名单机制可以绕过（跟 `OrchestratorGate` 那种 spec 自己标注"...
existing N values unchanged ..."的 delta 区块性质完全不同）。伪造一段"spec 提案"塞进 spec 文档来
让检查通过，比问题本身更违反 TRANSCRIBE 纪律。用户确认后的最终方案：**`KeyRotated` 完全不进
`DurableRecordType`，改成一个独立的、非 spec 治理的全新 wire 记录**（`KeyRotatedRecord`，
`control_plane_frame_codec.hpp`），用一个专属 marker 字节（`0xFE`，刻意选在 `kFrameFormatVersion`
(4) 和共享信封版本号任何可预见的未来增长范围之外）取代 `DurableRecordType` 在共享信封里的结构位置，
扫描时先 peek 这个 marker 字节，是就走独立解码路径，不是才走既有的 `read_control_plane_header`/
`DurableRecordType` 分发。

**关键设计事实**：
- `key_ring.hpp` **零改动**——`add_key()`/`load_wrapped_key()`/`active_key()`/`retire()`/
  `wipe_all()` 早就是完整底座，`kMaxLiveKeys=16` 的注释本身就说明了"key 轮换是罕见的、operator
  触发的事件，不是热路径容量限制"。
- **"writer-quiesce 协议"是免费的，不是这一轮要新设计的东西**：直接读过 `kill_switch.hpp`——
  它是这仓库唯一的另一个"operator 触发、热线程观察"的控制态类，完全没有原子量/跨线程同步原语，
  隐含约定就是"只从 owning 线程调用"。全仓库没有任何一处跨线程原子控制标志的先例；唯一的跨线程
  模式是 `ToReconcileRing`/`ReconcileEventRing` 这一对 SPSC 环，且专用于热线程↔对账线程这一个
  特定边界。`rotate_active_key()` 和 `append_*()`/`run_recovery_scan()` 一样只允许从 owning 线程
  调用，不需要发明任何新同步原语——没有并发写者需要被 quiesce。
- **`KeyRotated` 记录签名约定照抄 `durable_control_plane.hpp` 已有的 `GenerationBridgePayload`**
  （round-12 P0，压缩边界的密钥过渡记录）：帧本身签在 `new_key_id` 下（轮换发生时 `new_key_id`
  已经在 KeyRing 里验证过可解析），`old_key_id` 作为已认证的 payload 数据带在里面——理由原文是
  "绝不能允许验证方为了兼容一次轮换就尝试多个 key，那会把'这条消息是被这一个特定 key 签的'弱化成
  '被我们认识的任意一个 key 签的'"。不是发明新规则，是 TRANSCRIBE 已有先例。
- **`DurableAuditSink` 与 `ControlPlaneLogSink` 对 `KeyRotatedRecord` 的落盘位置不对称，是刻意的**：
  `DurableAuditSink` 的主日志格式从 Phase 0 起就明确写死"只写 `DurableRecordType::OrderEvent`"，
  它的 `run_recovery_scan()` 直接调用 `decode_order_event_frame`，完全没有先 peek 再分发的机制。
  真要把这条记录混进它的主日志，需要教会它的 recovery scan 支持变长帧/多类型分发——这是对一个已经
  稳定四轮的核心文件的真实结构改动，外部评审（用户）确认后采用的方案是：`DurableAuditSink` 用一个
  独立 sidecar 日志（`<path>.keyrotations`/`.keyrotations.lock`/`.keyrotations.tip`，复用 Phase 1
  的 `DurableLogStore`）专门承载这条记录，主日志格式完全不动。`ControlPlaneLogSink` 天生支持多种
  记录类型混在同一日志流（recovery scan 本来就已经是"先读通用 header 再分发"的结构），直接在扫描
  循环最前面加一段 marker 字节 peek 前置分支即可复用同一日志——两个类分别选了"独立 sidecar"和
  "内联主日志"，各自贴合自己已经建立四轮的架构边界。

**新增符号**：
- `KeyRotatedRecord`（`control_plane_frame_codec.hpp`，概念名，无对应 struct——它是一组自由函数 +
  常量）：`kKeyRotatedRecordMarker = 0xFE`（占据共享信封 `format_version` 字节的同一结构位置，
  但语义上跟 `DurableRecordType` 完全无关）、`kKeyRotatedHeaderSize`(22)、`kKeyRotatedFrameSize`
  (=22+16+32+32=102)、`encode_key_rotated_frame`/`decode_key_rotated_frame`/
  `DecodedKeyRotatedFrame`/`peek_is_key_rotated_record`/`peek_key_rotated_record_key_id`——**不复用**
  `write_control_plane_header`/`read_control_plane_header`/`ControlPlaneFrameHeader`（那三者硬编码
  `DurableRecordType` 类型），完全独立手写编解码，字段顺序为
  `[marker u8][key_id u32][sequence_number u64][time_kind u8][recorded_utc_ms i64][payload 16B]
  [prev_mac 32B][mac 32B]`。**`durable_control_plane.hpp` 的 `DurableRecordType` 枚举本身
  这一轮零改动**——`is_legal_durable_record_type()` 的上界也维持 `SealJournalApplied` 不变，
  两者都不需要任何连带修复，因为 `KeyRotated` 压根不经过这条校验路径。
- `KeyRotationPayload{old_key_id, new_key_id, log_sequence_at_rotation}`（16 字节固定大小，struct
  定义在 `durable_control_plane.hpp`，跟其余 payload struct 一致；`kNoPriorTipSequence` 同处）——
  内容不变，只是不再被塞进 `DurableRecordType` 家族的信封。`kNoPriorTipSequence`（`UINT64_MAX`）
  表示轮换发生在还从未写过任何帧的空日志上，没有 tip 可谈。
- **`peek_is_key_rotated_record()`/`peek_key_rotated_record_key_id()` 的"先 peek marker 字节再决定
  怎么解码"是两个消费者（sidecar 扫描、`ControlPlaneLogSink` 混合类型扫描）都必须遵守的前置步骤**——
  `key_id` 在这个格式里位于偏移 1（`[marker][key_id]...`），跟 `durable_frame_codec.hpp` 既有的
  `peek_frame_key_id()`（假设 `[format_version][record_type][key_id]...`，偏移 2）**不是同一个
  偏移量，两者不能混用**——`DurableAuditSink` 的 sidecar 扫描一开始误用了 `peek_frame_key_id()`，
  被 RotationSidecarSurvivesRestart 测试（测试方法名，同下方"测试范围"一节的说明，不加反引号）
  直接跑挂，修正为调用
  `peek_key_rotated_record_key_id()` 后通过；这是实现阶段发现的第二个自我纠错，记在这里防止
  以后又混用。
- `DurableAuditSink::rotate_active_key(new_key_id, now_ms) -> bool`：`active_key_id_` 从 `const`
  改为可变（这是本轮唯一必须打破的既有不变量）；`write_tip_anchor()` 私有方法新增显式 `key_id`
  参数（原来直接读成员），唯一现有调用点（`append_durable()` 内部）显式传 `active_key_id_`，
  零行为改变——`rotate_active_key()` 需要在还没翻转 `active_key_id_` 之前就用 `new_key_id` 签名
  主日志的重新锚定，显式参数是唯一干净的做法（先翻转成员再签名、失败再回滚，违反这仓库反复确立的
  "先落盘、后翻转，绝不翻转后回滚"纪律）。新增 sidecar 相关私有成员
  （`rotation_log_store_`/`rotation_log_open_`/`rotation_fenced_`/`rotation_next_sequence_`/
  `rotation_tip_mac_`）——sidecar 出问题（打不开/损坏）**不 fence 主日志、不影响 `append_durable()`
  正常工作**，只是让 `rotate_active_key()` 从此失败关闭。sidecar 自己的 recovery 大幅简化（只有
  `KeyRotated` 一种固定帧类型，不需要分发；不折叠任何跨记录状态，因为每条轮换记录是永久历史事实，
  不是"未解决、需要恢复"的状态；因此**不维护有界内存历史数组**，跟主日志的 `recovered_checkpoints()`
  语义不同，离线审计需要直接读原始 sidecar 文件）。新增只读访问器 `active_key_id()`/
  `rotation_log_open()`/`rotation_fenced()`。
- **`rotate_active_key()` 的关键正确性设计——重新锚定主日志 tip 关闭"崩溃窗口"**：如果轮换只是
  简单地翻转内存里的 `active_key_id_`、不重新签名主日志现有的 tip-anchor，那么"翻转成功返回"和
  "下一次真正 append 之前"之间存在一个崩溃窗口——此时重启若用新 key_id 构造，会发现 tip-anchor
  还是旧 key 签的，触发 Phase 2 那条"anchor.key_id 必须等于 active_key_id_"一致性检查，被误判成
  `Corrupt`，即使数据完全没问题。所以 `rotate_active_key()` 必须在真正翻转 `active_key_id_` 之前，
  先用 `new_key_id` 重新签名主日志现有 tip 的 anchor（`next_sequence_==0` 的空日志例外，此时没有
  tip 可谈，第一次 `append_durable()` 自然会用新 key 正确写出第一条帧+anchor）。这一步失败按
  `append_durable()` 同样的自我熔断纪律 fence 主日志（真实 I/O 失败，不是可纠正的配置错误）。
- **sidecar 落盘与主日志重新锚定之间没有跨文件原子性，是刻意的、如实披露的取舍**：两步之间崩溃，
  会让 sidecar 显示"一次被记录但未完成的轮换尝试"——这是诚实的取证信息，不是 bug，不需要两阶段
  提交去消除（这本来就是罕见的、operator 驱动的事件，不是需要跨进程协调的高频路径）。
- `ControlPlaneLogSink::rotate_active_key(new_key_id, now_ms) -> bool`：`active_key_id_` 同样从
  `const` 改为可变；`finish_append()` 新增显式 `key_id` 参数（原来直接读成员），两个现有调用点
  （`append_snapshot()`、`append_generic()`）都显式传 `active_key_id_`，零行为改变。
  `rotate_active_key()` **不走 `append_generic()`**——它内部按（还没翻转的）`active_key_id_`
  解析签名 key，这里恰恰需要显式用 `new_key_id` 签，理由同上；直接手写 encode + `finish_append`
  （显式 `key_id`）。`run_recovery_scan()` 的扫描循环在调用既有的 `read_control_plane_header`/
  `switch (hdr.record_type)` **之前**，新增一段 `peek_is_key_rotated_record()` 前置分支——命中就
  走独立的 `decode_key_rotated_frame` 路径（同样校验哈希链、不折叠跨记录状态，理由同 sidecar），
  未命中才继续走原有的 `DurableRecordType` 分发。`KeyRotated` **不是** `switch` 里的一个
  `case`（它压根不属于 `DurableRecordType`），所以这里不存在"漏加 case 会不会被 `-Wswitch`
  捕获"的问题——用不同的机制（marker 字节 peek）从根本上绕开了这个顾虑，不需要像 Phase 3 的
  `gate_name()` 那样依赖穷举 switch 的编译期强制。

**明确排除的范围（附理由）**：
- **不做旧 key 的自动退役**：`KeyRing::retire()` 早就存在，但 L4 spec 自己把"销毁 wrapped blob"
  绑定在压缩/归档密封之后——这个仓库目前没有一条真正在跑的压缩/归档管线。在还不知道旧帧是否已经
  不需要恢复的情况下自动 `retire()` 旧 key 是危险的。这一轮只提供轮换*机制*，退役依然是 operator
  的显式手动动作，同 Phase 0 早就写好的"`retire()` 只管退役本身，谁还在用哪个 key_id 是调用方的
  责任"。
- **不做跨线程的轮换触发通道**：见上方"writer-quiesce 协议是免费的"——真要支持一个独立的 operator
  线程/进程触发轮换，需要一个新的命令通道（例如仿照 `ToReconcileRing` 的 SPSC 环模式），是独立的、
  这一轮没有被要求的功能。
- **不做重启时从 KeyRotated 历史自动推导/校验 `active_key_id_`**：`active_key_id_` 完全来自外部
  构造参数（operator 配置）；一次成功的实时轮换之后，operator 必须记得在下一次重启时把外部配置
  更新成新 key_id，否则重启会被 Phase 2 那条一致性检查判成 `Corrupt`（即使数据完全没问题）。让
  recovery 转而信任日志自己的 `KeyRotated` 历史来推导"当前应该是哪个 key"，是一个更大的信任模型
  变化（把权威来源从外部配置移到日志内容本身），需要单独评估，不是这一轮顺带做的事。这一点作为
  已知的操作纪律显式披露（同 ADR-019 D4"轮换需要有责任人和文档化流程"的既有先例），不是 bug。

**测试范围**（测试方法名是测试文件自己的本地标识符，未登记进 `spec_xref_check.py` 的搜索文件列表，
同 Phase 3 "Fixture" 一条的先例，不作为跨文件核对符号，这里不加反引号）：`test_durable_audit_sink.cpp`
新增轮换用例，含关键回归测试 CrashBetweenRotateAndFirstAppendStillRecoversCleanly（append→rotate
含主日志重新锚定→销毁 sink 模拟崩溃→用新 key_id 重启，验证 `recovery_status()` 不是 `Corrupt`，
直接验证上面"崩溃窗口"设计的正确性）以及 sidecar 跨重启延续性测试。`test_control_plane_log_sink.cpp`
新增对称用例（RotateActiveKeyRequiresNewKeyAlreadyLoaded/
RotateActiveKeySucceedsAndSubsequentAppendUsesNewKey/CrashImmediatelyAfterRotateStillRecoversCleanly/
RotateActiveKeyFailsClosedWhenFenced）加 RecoveryScanAcceptsKeyRotatedFrameWithoutCorrupting
证明扫描循环里新增的 marker peek 前置分支真正生效、没有被现有的 `DurableRecordType` 分发路径
误判/吞掉。

`spec_xref_check.py --quiet`/`tools/spec_enum_diff.py` 均已重跑确认：前者 exit 0，后者
`0 value conflict(s), 0 name conflict(s)`（`KeyRotatedRecord` 完全不经过它的 spec-vs-code 枚举
比对，因为它压根不是任何枚举的成员）。`key_ring.hpp`/`kek_loader.hpp`/`durable_control_plane.hpp`
的 `DurableRecordType` 枚举本身，三者均零改动。

### Phase 5：ExportOutboxRing 消费者（best-effort telemetry）—— export-worker 排水循环 +
### LastRemoteAckedTip 面包屑持久化 + Store 身份

`DurableControlPlaneSink` 真实实现总路线图的第六个、也是当前排期的最后一个执行单元（Phase 0-4 均已
合并：PR #18/#22/#23/#24/#25）。用户最初要求的措辞是"`ExternalAnchorClient` 真实网络实现"，撞到
一堵硬墙：两份 spec 都从未规定这个接口该讲什么协议、连接对端是什么、用什么认证方案——`docs/BINANCE_PRIVATE_REST_L4_SPEC.md`
原文明确说这是"这份 spec 不发明的真实基础设施"，这条判断本身早就记在这份清单更早的位置（见本节
之前"比照 `SubmitPort`/`QueryPort` 先例，真实网络实现不做"的既有记录）。用户确认后的方向：
`ExternalAnchorClient` 接口继续保持可注入（同 `SubmitPort` 先例，永久 mock-only），这一轮改做
它旁边真正缺失、真正可独立验证、不需要发明协议或依赖外部基础设施的东西——`ExportOutboxRing`
（`durable_control_plane.hpp`，早已完整实现的 256 容量 SPSC 环）至今没有任何消费者，
`LastRemoteAckedTip`（导出基线面包屑，ABI 早已定义）也从未有代码真正读写过。用户随后把范围收窄到
只做"export-worker 排水循环 + `LastRemoteAckedTip` 持久化"，明确排除启动时重建程序（§10.2.1）、
`OperatorOverrideSidecar` 真实实现+准入算法、append 路径的背压式围栏——三者均需要这一轮之外的
独立基础设施（离线 operator 工具、实时 `/time` 探测、对一个已稳定四轮的核心 `append_durable()`
的真实行为改动），不是"给已经在跑的 ring 建一个消费者"这件事本身的自然延伸。

**两轮外部 GPT 审查触发的自我纠错，记在这里防止以后重复踩坑**：

第一轮审查核实为真、已采纳的点：`LastRemoteAckedTipStore` 原设计完全没有对新写入值做单调性/身份
校验，直接违反了研究阶段已经引用过的 spec 原文"under monotonic (generation, sequence) CAS"；
`read()` 原设计只返回 `bool`，把"从未导出过"和"文件损坏"混成一种失败，跟这个仓库
`RecoveryScanStatus` 的多值区分传统不一致；`LastRemoteAckedTipStore` 原设计持有活的 `KekLoader&`
并逐次调用 `is_loaded()`/`get()`，有 TOCTOU 风险，且偏离了 `KeyRing::KeyRing()` 自己"构造时拷贝
一次 KEK，不持有外部活引用"的既有先例；breadcrumb wire 格式原设计漏掉了这个仓库每一处 wire 格式
都有的 format-version 字节。同一轮还核实了 `DurableAuditSink::append_durable()` 产出的
`ExportTuple` 现在 `store_uuid_lo/hi` 永远是 0——这是一个真实存在、早于本轮就有的语义空洞（外部
锚定服务分不清两个不同的 store），用户单独确认后同意"顺便加上，小而纯增量的 store UUID 机制"
（`generation` 字段依然保持硬编码为 0——那是压缩/generation 切换子系统 round-12 的范围，是一个
不同大小的问题，这一轮不碰）。

第二轮审查抓到了第一轮实现里一个真正的自我矛盾，是本轮最严重的一处修正：store-identity"降级"路径
原设计在身份文件损坏或首次生成后落盘失败时，仍然继续用 `(0,0)` 或未持久化的内存态 UUID 往
`export_outbox_` 里塞 tuple——这恰好复现了引入这套机制本来要修的那个语义空洞，只是从"永远是 0"
变成"有条件地是 0 或不稳定"，反而更隐蔽。修正为：`store_identity_degraded_ == true` 时，
`append_durable()` 整个跳过 `export_outbox_` 的 push，效果等同于压根没接导出通道，绝不发送零身份
或跨重启会变化的身份。第二轮审查还指出两处会在 `noexcept` 路径下触发 `std::terminate()` 的真实
风险：`std::filesystem::exists()` 的裸重载和 `std::random_device` 的构造函数都可能抛异常，而
这两个类的每一个公开方法都声明为 `noexcept`。修正为：`std::filesystem::exists(path, error_code&)`
的不抛异常重载，以及用 Windows `BCryptGenRandom`/Linux `getrandom()` 的薄封装取代
`std::random_device`——这直接照抄 `kek_loader.hpp` 自 Phase 0 起就确立的"裸平台 API、不借助任何
会抛异常的 C++ 标准库设施"纪律，`std::random_device` 是这一版计划里唯一偏离这条纪律的地方。

两轮审查里被判定为"已经是既有范围决定，重复提出但没有新论据"而拒绝的点：完整启动重建程序、
`OperatorOverrideSidecar`、append 路径背压围栏、真正的生产线程调度器——均为用户在两轮
AskUserQuestion 里已经明确排除的范围。被判定为"改动面明显超出'小而纯增量'"而拒绝、改为纯披露
的点：`set_export_outbox(ExportOutboxRing*)` 改成构造期非空引用注入（会改变一个已稳定三轮、被
大量既有测试依赖的公开 API 默认行为，只做既有注释加固，不改签名）；store_uuid 与主日志创世帧内容
做密码学绑定（能防"整个目录树被复制导致身份碰撞"，但是比"给 store 一个持久身份"更大的一块独立
设计，这一轮只做披露不实现）。

**关键设计事实**：
- `ExportOutboxRing`/`ExportTuple` 早已完整实现（256 容量、two-phase `peek_oldest()`/
  `pop_after_remote_ack()`、SPSC、零堆分配），只有 `DurableAuditSink` 接了 producer 端
  （`set_export_outbox()`）；`ControlPlaneLogSink` 这一轮维持"完全没接"的现状不变。
- `LastRemoteAckedTip` 的 MAC 原本设计在裸 KEK 下计算，不走 `KeyRing` 按 key_id 派生——这是这个
  仓库里唯一一个信任边界不经过 `KeyRing` 的 durable 结构，是刻意的、独立的设计点。但
  `DurableAuditSink` 的构造函数签名（`(path, KeyRing&, active_key_id)`）根本没有 `KekLoader&`——
  给新的 store-identity 机制引入裸 KEK 签名会强迫改这个已稳定四轮的构造函数签名，牵连所有既有
  调用点，不是"纯增量"。**store-identity 因此改用已经可用的 `key_ring_`/`active_key_id_` 签名，
  跟 tip-anchor 自己的签名方式完全一致**——`LastRemoteAckedTip` 自己的裸 KEK 签名维持不变（它是
  `export_worker.hpp` 里独立的 `LastRemoteAckedTipStore` 概念，不依赖 `DurableAuditSink` 的
  `KeyRing`）。
- `DurableLogStore::write_tip_anchor()`/`read_tip_anchor()`（Phase 1 共享基础设施）完全通用，
  这一轮第三次复用它（`LastRemoteAckedTipStore` 一次、`DurableAuditSink` 新增的 store-identity
  sidecar 一次）——`read_tip_anchor()` 把"文件不存在"和"I/O 失败"合并成同一个 `false`，这个仓库
  不改这个共享原语（已被两个生产 sink 共用四轮，改动面不成比例），Absent vs IoError 的区分改在
  调用方这一层用 `std::filesystem::exists(path, error_code&)` 做。
- `order_tracker.hpp` 的 `poll_once()`/`ReconcilePollPolicy`/`reconcile_backoff_delay_ms()` 是
  直接仿照的既有先例，包括"至今没有真正的生产线程驱动"这一点——`run_export_worker_once()` 同样是
  纯 `noexcept` 自由函数，不内建线程/sleep，调用方决定驱动节奏。
- `export_tip_and_wait_bounded()` 返回 `AuditAppendResult`（不是 `bool`）——真正的"远端拒绝"和
  "传输层失败"在这一层共用同一个 `Failed`/未 `acked()` 语义，spec 原文没有在这一层进一步区分，
  这一轮不发明区分。
- **最小状态链**（本轮实际交付的因果顺序，任一环节失败就停在那一步，不静默推进）：
  `main-log Ack` → 已持久化且非降级的 store identity → `try_push()`（满则丢弃，
  既有先例不改）→ `ExternalAnchorClient::export_tip_and_wait_bounded` 远端 Ack → `LastRemoteAckedTip`
  原子落盘（内建单调性/身份校验）→ `pop_after_remote_ack`（落盘成功后才做，pop 前防御性
  re-peek 核对 head 未变）。这条链本身就是"best-effort telemetry"的定义——不保证每一条 tuple
  最终都被导出，只保证凡是被导出/落盘的都真实、完整、单调。

**新增符号**：
- `export_worker.hpp`（新文件）：`kLastRemoteAckedTipFormatVersion`(1)、
  `kLastRemoteAckedTipContentSize`(65)、`kLastRemoteAckedTipWireSize`(97)、
  `encode_last_remote_acked_tip`/`decode_last_remote_acked_tip`（MAC 覆盖全部字段，含
  format-version 字节，签名 key 是调用方传入的裸 KEK span，不是 `KeyRing` 查找）。
- `LastRemoteAckedTipReadStatus{Absent, Valid, Corrupt, IoError}`/
  `LastRemoteAckedTipWriteStatus{Ok, Regressed, Conflicting, IoError}`——全新的、非 spec 治理的
  本地小枚举，不涉及任何已转写的 spec 枚举，不会重演 Phase 4 那次 `DurableRecordType` 的教训。
  `Regressed`：新 `(generation, sequence)` 落后于磁盘已有值。`Conflicting`：同一位置（或同一
  `store_uuid`）但 `tip_mac`/`key_id` 不同——跟 `Corrupt`（读时 MAC/尺寸校验失败）是两个独立的
  判定层，`Corrupt` 是"文件本身读不出一个自洽的值"，`Conflicting` 是"文件给出的自洽值跟即将写入
  的新值语义冲突"，概念上不合并。
- `LastRemoteAckedTipStore`：构造时拷贝一次 KEK（`kek_copy_`，析构 `secure_wipe()`，同
  `KeyRing::KeyRing()` 先例，不持有 `KekLoader&`）；`open()` 把 `acquire_lock()` 的结果记进
  `lock_held_`，`write()`/`read()` 内部强制检查 `lock_held_`，不再只信任调用方自己检查过
  `open()` 的返回值——两个独立实例意外指向同一路径时，没拿到锁的那个会被内部拒绝，不会绕过
  "单调 CAS" 直接写穿。
- `ExportWorkerPolicy{base_retry_interval_ms, backoff_multiplier, max_retry_interval_ms}` +
  `export_worker_backoff_delay_ms()`——无状态公式，`consecutive_failures` 由调用方传入/维护，
  同 `ReconcilePollPolicy` 先例；真正的生产调度器（GPT 第二轮审查建议的"入队时一次唤醒 + 有界
  定时器退避"混合等待，避免每笔 append 都做内核唤醒）不在本轮范围内，这个具体形状记在这里作为
  未来独立回合的参考起点。
- `ExportRunStatus{Empty, Exported, RemoteRejected, BaselineWriteFailed, BaselineConflict,
  InternalInconsistency}` + `run_export_worker_once(ExportOutboxRing&, ExternalAnchorClient&,
  LastRemoteAckedTipStore&) noexcept`——必须只从唯一一个专属 export-worker 线程调用（单消费者
  契约，tsan_control_export_worker_dual_consumer 提供真实的 TSan 负控制）；pop 前重新
  `peek_oldest()` 核对 head 未变（`InternalInconsistency` 覆盖这个正常场景下不该发生、出现即
  说明契约被违反的情形）；`ExternalAnchorClient` 的纯虚方法在既有 ABI 里已经声明 `noexcept`
  （Round A/B，非本轮新增）——实现若抛出会在自身栈展开时直接 `std::terminate()`，发生在控制权
  返回本函数之前，worker 侧代码拦截不到也不需要尝试拦截，这跟这仓库其余每一个 `noexcept` 虚接口
  （例如 `SubmitPort`）的既有契约一致，不是本轮引入的新风险。
- `durable_audit_sink.hpp` 新增 store-identity 小节（仿照文件里已有的 tip-anchor 本地 wire-format
  小节写法）：`kStoreIdentityFormatVersion`(1)、`kStoreIdentitySize`(53)。新增私有成员：
  第三个 `DurableLogStore` sidecar `store_identity_store_`（`<path>.storeid`/`.lock`/`.tip`，
  同 `rotation_log_store_` 的既有接线模式）、`store_uuid_lo_`/`store_uuid_hi_`（默认 0）、
  `store_identity_degraded_`（默认 false）。新增只读访问器：`store_uuid_lo()`/`store_uuid_hi()`/
  `store_identity_degraded()`。**构造函数签名不变**，只在函数体里追加：首次运行用平台原生 CSPRNG
  （`BCryptGenRandom`/`getrandom()`，不用会抛异常的 `std::random_device`）生成新身份，用当前
  `active_key_id_` 对应的 `key_ring_` 密钥签名并落盘；已有身份文件则用文件自带的 `key_id`（不是
  当前 `active_key_id_`）做一次 `key_ring_` 查找校验 MAC，同 tip-anchor 自己"用帧自带 key_id
  校验"的既有模式一致，允许身份文件是在更早的 key 下签的。**身份 sidecar 出问题（打不开/损坏/
  首次落盘失败）不 fence 主日志、不影响 `append_durable()` 正常工作**，只设置
  `store_identity_degraded_ = true`——同 rotation sidecar 自己"绝不能 fence 主 sink"的既有原则
  一致。**关键修正**：`append_durable()` 里 push 进 `export_outbox_` 的条件从
  `if (export_outbox_)` 改成 `if (export_outbox_ && !store_identity_degraded_)`——身份不可信
  （无论是"文件损坏"还是"首次生成后落盘失败，内存里有值但不稳定"）时，整个导出通道跟"没接
  `export_outbox_`"完全一样地静默跳过，绝不发送零身份或跨重启会变化的身份。
  `ExportTuple.store_uuid_lo/hi` 从永远是 0 改成填 `store_uuid_lo_/hi_`；`generation` 维持
  硬编码为 0 不变。
- `set_export_outbox(ExportOutboxRing*)`（Phase 2 既有 API，可空、默认不设置、不拥有所有权）——
  这一轮**签名和行为均不改**，只加固既有注释，明确此前隐含但没写清楚的生命周期契约：只应在
  worker/提交线程开始排水之前完成一次性配置，运行期间不得 `reset` 或让所指向的 `ExportOutboxRing`
  提前析构。

**明确排除/降级为"记录但不实现"的范围（附理由）**：
- 不做启动时重建程序（§10.2.1 正常路径+降级路径）+ 不做 append 路径背压式围栏——用户两轮
  AskUserQuestion 已明确排除。已知后果，本轮如实披露而非新发现：`ExportOutboxRing` 纯内存，
  进程重启会丢失尚未导出的 tuple，两个具体崩溃窗口——(a) 本地日志已落盘、tuple 还没 push 进 ring
  之前崩溃；(b) baseline 已落盘、ring 还没真正 pop 之前崩溃。两者都不会腐化本地审计日志本身的
  正确性，只是那条 tuple 的导出/baseline 记录可能重复或延后。**这个通道的输出不得被未来任何代码
  当作 rollback 检测或 hard-lag 判定的输入，除非启动重建和背压围栏先被建出来**——这是本轮对
  "best-effort telemetry, not a safety mechanism"这个定性的直接可执行约束，不是免责声明。
  **满环丢弃不再是静默的**（审计 F-B-003，Owner 2026-11-10 定：保持 best-effort，不建围栏）：ring 已满时
  `append_impl()` 仍照常落盘并返回 Acked，被拒的那条 tuple 记入 `DurableAuditSink::export_outbox_dropped()`
  （普通计数器，由 append 线程读取，不是原子量）。计数只让丢失看得见，不改变上面那条约束：它依然不是
  hard-lag 证据。
- 不做 `OperatorOverrideSidecar` 真实实现 + 准入算法——需要离线 operator 工具 + 实时 `/time`
  探测，这两样都不存在，属于独立基础设施工作。
- `ExternalAnchorUnavailable` 依然没有任何代码设置/检查它——设置它需要上面
  第一条排除的启动重建路径存在。
- `ExternalAnchorClient` 接口零改动，不新增真实网络实现子类，继续可注入（同 `SubmitPort` 先例）；
  `ControlPlaneLogSink` 零改动。
- store_uuid 不与主日志内容做密码学绑定——当前设计只保证"同一个 store 目录跨重启身份稳定"，不
  保证"这个目录树没有被整个复制/克隆到别处"；真正堵上这个洞需要把身份 MAC 纳入主日志创世帧的
  哈希，是比"给 store 一个持久身份"更大的一块独立设计，这里只做披露。

**测试范围**：`test_export_worker.cpp`（新文件）覆盖 `ExportRunStatus` 每个分支、
`LastRemoteAckedTipReadStatus`/`LastRemoteAckedTipWriteStatus` 每个分支（含
WriteWithoutOpenFailsClosed/SecondStoreOnSameLockedPathFailsClosed 两个专门验证锁生命周期强制
校验真的生效的用例，测试方法名同上方"测试范围"惯例不加反引号）、`export_worker_backoff_delay_ms`
独立单元测试。tsan_control_export_worker_dual_consumer.cpp（新文件，不进常规 ctest，同
tsan_control_relaxed_ring 角色，手工 TSan 验证）证明违反单消费者契约会被真实抓到。
`test_durable_audit_sink.cpp` 新增 store-identity 用例，含
TamperedStoreIdentityFileDisablesExportWithoutFencingMainLog（核心断言：篡改后新追加的 tuple
完全不出现在 `export_outbox_` 里，不是出现但带零身份）和
StoreIdentityWriteFailureDisablesExportEvenWithInMemoryUuid（验证首次落盘失败时即使内存里已经
生成了随机 UUID，导出仍然被禁用）。

`spec_xref_check.py --quiet`/`tools/spec_enum_diff.py` 均已重跑确认：前者 exit 0，后者
`0 value conflict(s), 0 name conflict(s)`（本轮三个新枚举都是全新本地小枚举，不涉及任何已转写的
spec 枚举）。`control_plane_log_sink.hpp`/`durable_control_plane.hpp`/`durable_log_store.hpp`
三者均零改动。

## 已知的"自我引入"事件时间线（供交叉核查脚本的验证用例）

1. round 14→15：`AuditAppendResult` 缺 `.sequence` 字段（P0 self-inflicted）
2. round 14→15：`OrderRecoveryCheckpoint::own_sequence` 循环依赖（P0 self-inflicted, cross-file）
3. round 14→15：`advance_replayed_fill` 分支遗漏 `record.event` 类型统一（P0 self-inflicted）
4. round 15→16：`ExportOutboxRing` 归属矛盾（P0，round 15 自己的修复引入）
5. round 16→17：`is_exchange_final()` 遗漏 `AbortedPreSend`（P1，随后 round 17 该状态本身被移除，
   这个修复本身作废）
6. round 24：`is_exchange_final()` 错误包含 `Reconciled`（P0 self-inflicted，与 §6.5 权威定义矛盾）
7. round 62→63：ClrAbandoned 收敛逻辑遗漏 A0 `.abd` 步骤（P0）
8. round 63→64：`no Started + no A + (G|T) → Corrupt` 规则在合法 PreSeal-build 崩溃下出现假阳性
   （P0，round 64 引入的规则本身有漏洞）
9. round 71→72：Mode B `PhysicalCleanupPreconditions` 在合法 mid-GC 崩溃后不可构造
   （P0，round 71 自己的修复引入）
10. round 72→73：正文残留 204B/v1 引用与 round 71 已经升级到 316B/v2 的 ABI 矛盾
    （P0 residual，round 72 修复了 ABI 但正文其余引用没跟上）

这份时间线本身就是"改一处漏改兄弟处"模式的证据——`spec_xref_check.py` 至少应该能在给定符号名时，
正确列出上述每一对 round 里两处矛盾表述各自所在的行号，作为脚本本身是否可用的验证基准。

## 维护规则

- 每当审阅（人工或本工具）发现一个新的 self-inflicted / sibling-not-updated bug，先把涉及的符号名
  和权威定义补进`## 不变量清单`，再修正 spec 正文——清单要先于正文修复更新，否则下一次交叉核查还是
  漏的。
- 不追求一次性覆盖全部 7000+ 行 changelog；优先登记 changelog 里明确标注过
  "self-inflicted" / "sibling ... not updated" / "contradicts ... authoritative" 的符号。
