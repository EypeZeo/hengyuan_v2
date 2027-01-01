# HengYuan v2 路书变更日志（v2.5.6 至 v2.11.0，归档）

2027-01-01 随 v2.12.0 从路书附录 B 原样移出，小节编号 B.0A 至 B.6 不变。正文里“附录 B 的 B.x”指本文件。本文件只作历史查阅，不再更新；其中的章节链接指向当时的路书。当前状态见 [STATUS.md](../STATUS.md)。

### B.0A v2.11.0 研究与自动执行规划（2026-11-15）

- 研究与执行并行；D1、研究账务、现货候选、范围批准和最小运行能力为 P0。
- 衍生品、复杂市场分类、远程写入管理按独立经济与资源条件推进。
- 2026-11-17 更新第 0.1 节的源码范围及 Q23 的合入、测试和待验证事项。R6 的运行状态见第 2.1 节和操作员处置运行手册。
- PR #259 增加成交及深度字段校验、深度回放连续性检查和延迟基准输入校验。PR #260 收紧深度价位和小数格式。PR #261 校验 WebSocket 收盘 K 线及时间戳。PR #262 拒绝无效成交价格和数量，并检查 REST K 线回补的连续性。PR #263 修复自定义倍率的定点转换。
- 主路书、研究规划、范围设计、运行说明和 HTML 共同维护；具体金额、期限和实盘风险配置仍需 Owner 批准。

### B.0 v2.10.0（2026-11-11 Sentinel 管理面整合）

- 基点：主干 `db40fa4`（状态补录的 PR 合入之后）。v2.9.0 按原字节归档并记 SHA-256（`0.1`）；原 B.0 顺延为 B.1，其后各节依次顺延（原 B.1 至 B.5 改为 B.2 至 B.6），本指南与 `docs/AUDIT_CLOSURE_LEDGER.md` 里指向它们的引用已同步。本次改文档、生成 HTML 与 `tools/doc_site/` 的校验脚本与站点布局常量，没有改任何实现、规格枚举、CI 或授权。
- 输入：《HengYuan v2 Sentinel v3.4：个人自用安全架构与实施路线》（Codex 与 ChatGPT Pro 联合设计，2026-11-10，820 行；SHA-256 见 G.5）。输入只被当作设计提案：其中对仓库的断言逐条对照了主干（`KillSwitch::state_` 是普通字段、树里没有 libsodium、OpenSSL 仅在 `HY_BUILD_DEMO` 下查找、`submit_port.call()` 在编排器里、E1 与 FI-047 的状态）全部属实；产品能力、日期与标准编号等外部事实**没有复核**，登记为 G.5 的复核债务。
- 结论：**采纳**其安全目标、进程职责与信任边界、操作授权合同、故障时的行为、实施阶段、八个开放条件与测试目录；**改写**它与路书的整合方式——不把方案并入 E1，而是新增站点 E4（任务 6.10 至 6.16），E1 只取低成本子集（任务 6.8、6.9 与任务 6.3、6.4、6.7 的增补）。理由：E2（灰度验收）以 E1 为前提，并入会让 FIDO2、Cloudflare 与后量子工作挡住灰度上线，而远程写通道不在生产准入路径上（`1.5.3` 第 9 条；管理面的低成本子集在 E1 内，因而在序 5 的 E1 部署基线之内）；**不作为现行合同**：已批准范围内的自动下单不再逐单确认（改为 R-25 待决）；**暂缓**：Cloudflare、验证码、TOTP 与短信、后量子、受控更新与多渠道通知——全部可选，由 Owner 通过 R-24 至 R-28 决定。
- 对输入的更正：(1) 第 1 节“当前本地主线最新合并为 PR #239、L-62 的 PR #240 尚未进入”已过期——主干含 PR #238 至 #244，L-54、L-60、L-61、L-62 已解除，L-64 部分解除，L-59 的 EMA 一半已解除；(2) 第 14.2 节的路书对应位置按真实内容校正：`5.4` 是 API 凭据安全（操作员认证凭据作为 `5.4.3` 增补）、`5.6` 是开源组件清单（管理面候选组件作为增补）、`5.9` 是跨组件执行安全合同（不改，新增 `5.10`）、`6.9` 里已有任务 6.1 至 6.7，其中 6.3、6.4、6.7 与管理面直接相关；(3) 输入的 `SEC-*` 标签不占 FI 编号，登记为 `7.5` 的计划目录；(4) 输入的名称 Sentinel 与 `6.6`、`8.5` 的在线有效性监控区分（`5.10.1` 第 5 条）；(5) 输入第 16.2 节的实施前登记簿含主机、域名、设备与接收者信息，本仓库是公开的，**不入库**（`5.4.3`）；(6) 输入第 4.5、7.1 节的“范围批准下的自动下单”与 R-20 的“逐单 CONFIRM 门不得跳过”冲突，不静默采纳。
- 结构变更：站点 26 → 27（新增 E4；线路 E 的站点间距由 360 改为 290，容纳第五个站点）；任务 62 → 71（新增 6.8 至 6.16）；故障用例 58 不变（`SEC-*` 是 `7.5` 的计划目录）；结构化标注 29 → 30（新增 RATIONALE：管理面独立成站点 E4）。新增 `5.4.3`、`5.6` 的候选组件段、`5.10`（5.10.1 至 5.10.11）、`6.10`、`7.5`，附录 C 的 R-24 至 R-28，附录 D 的 L-66 至 L-70，附录 G 的 G.5。
- 同步：`0.1`、`0.2`、`1.2`、`1.3`（E1 的依赖与预估、新增 E4 行）、`1.5.3` 第 9 条、`2.5`、`2.6`、任务 6.3、6.4、6.7、目录与 `附录 E`。
- 没有改：任何 FI 的状态与计数；任何站点或任务的既有状态；`docs/AUDIT_CLOSURE_LEDGER.md` 的条目（没有新的缺陷项或 FI）；R-20 的拓扑与恢复政策（HA-0 至 HA-3 只是任务 6.7 的交付分期）。
- 仍然开放：L-66 至 L-70；G.5 的外部事实复核债务（R-24 至 R-28 已于同日回答，见下一条）；`5.10.11` 第 1 条的前提（SAFE-04、任务 1A.6 至 1A.8、L-53、TB-2、TB-3）。
- 证据：`build_site.py --check`、`verify_site.py`、`verify_gates.py`、`verify_interaction.mjs`、`verify_nojs.mjs`、`closure_ledger_check.py`（含 `--self-test`）、HTML 字节比较与 `git diff --check` 的实际输出记在 PR 里；G.4 的“最终 diff 仅含文档”是 v2.9.0 的验收口径，本次因站点数、任务数与标注数的校验常量改变而修改了 `tools/doc_site/`。

**2026-11-11 Owner 对 R-24、R-25、R-27 的回答**（PR #246 合入 `96973ed` 之后，Owner 在给出的选项里作答；R-26、R-28 没有单独询问）：

- R-24：**不建**生产远程写通道，灰度毕业后再评估。站点 E4 与任务 6.10 至 6.16 保持 `[TODO: P2]` 但不开工；站点 E1 的低成本子集（任务 6.8、6.9 与任务 6.3、6.4、6.7 的增补）照常。R-26（入口形态）与 R-28（验证码）因此不发生，记为暂缓、R-24 重开时再问——这是按 R-24 的结果记的，不是 Owner 的回答。
- R-25：目标授权合同选定**范围批准下的自动下单，尽早设计**。起草者推荐过“灰度前保持逐单、之后另设计”，Owner 选了更早的一项，按他的选择记录。这只关闭方案选择（`OWNER_DECIDED`），不是放权：逐单 CONFIRM 门在新合同通过独立验收之前保持（R-20），首笔实盘订单仍由 Owner 本人执行；新合同在 SAFE-04 与任务 1A.6 完成之前只能设计、不能实现或启用；R-24 不建远程通道，所以范围由 Owner 在本机用命令行签署。设计与验收的切片尚未登记：它是 Tier B、零代码，待 Owner 看过计划说“开始”（同日已开始，见下一条）。
- R-27：通知渠道选**飞书（主）加 Telegram（备）**，短信与来电不开。任务 6.4 的渠道问题关闭，适配器与真机实测没有做；后量子与受控更新随站点 E4 暂缓。
- 同步：附录 C 的 R-24 至 R-28；`0.2`；`1.3` 的 E4 行；`1.5.3` 第 9 条、`2.6` 第 8 条、`5.10.1` 第 4 条、`5.10.3` 的操作表、`5.10.7`、`6.4`、`6.10`（引言与依赖）、`6.11`、`6.12`、`6.13`、`6.15`、`6.16`；没有改任何站点、任务或 FI 的状态与计数。

**2026-11-11 范围批准的设计切片（R-25）**（Owner 于 2026-11-11 对计划说“按你的推荐来，开始”——签署密钥与撤销／有效期两点按推荐，2026-11-12 对 PR #248 说“合并 248”；Tier B，零代码；PR #248 于 2026-11-12 合入，合并提交 `9208552`）：

- 新增 `docs/SCOPE_APPROVAL_DESIGN.md`：目标授权合同的设计。六条原则（放宽需要签名、收紧不需要；范围是机器门的合取，不替代；范围不可变、带序号；额度只凭“没发出”的证明归还；失败关闭；只管增加风险的订单）；树内现状；范围对象与规范编码；本机签署、安装与撤销（没有审批服务，执行核心只多一个本机入口）；额度语义（收费随 `Prepared` 帧、重启由持久帧重算、禁止“泄漏防护”超时释放）；最终门第八项与 claim 同一线性化点；绝对到期与上界估计；熔断终结范围；回滚的三种情形与一个声明的限度；替换逐单 CONFIRM 的五个阶段与“独立验收”的定义；计划的故障用例 `SCP-*`（没有 FI 编号）；实现切片 S-A 至 S-I；给 Owner 的 D1 至 D10。
- 新增 TLA+ 模型 `formal/scope_approval.tla`：设计配置（4,185,049 个状态）满足全部性质；12 个开关各有一份必须失败的配置，另有 5 个可达性探针、一个手动的饱和运行（13,057,720 个状态）；22 个单行变异中 18 个被杀死、4 个等价。**已接入** `ci-spec-verification.yml`（第 13 个模型）：这一步是 PR 的最后一个提交，PR 说明里写明 Owner 不同意可单独撤回，他合并了整个 PR；真实 CI 上 `Model: scope_approval` 通过（JDK 21、`tla2tools.jar` v1.7.4，`L3` 整个作业约 4 分 44 秒）。
- 建模与读树时的发现：(1) 树里**没有任何验签代码**（`native/` 无非对称验签，OpenSSL 只在 `HY_BUILD_DEMO` 下被查找），验签库选型是新的依赖决定；(2) 现有的 `try_get_pessimistic_server_now_ms()` 给的是时间的**下界**（为“K 线是否已收盘”服务），用在过期判定上方向恰好相反，设计要求一个新的上界函数；(3) 只靠序号高水位挡不住存储被清空后的旧文件重放（高水位回到 0），必须把范围绑定到存储身份；(4) 对一份从未安装的序号做撤销，必须同时抬高高水位，否则它之后还能装上；(5) 恢复为 `Ambiguous` 的订单若被“泄漏防护”超时退额度，等于凭空多出一笔授权；(6) 熔断与范围终结必须在同一次原子追加里，否则锁存已持久而终结未写入时崩溃，重启后范围又有效了（这是对 SAFE-04 的一条新要求，已写入该任务）；(7) 计数器若“忘记”了一个订单，退款时会下溢，模型的第一版据此先报了 `TypeOK` 而不是预算，改为饱和减之后才显示真正的危害。
- 没有改：任何实现、枚举取值、日志字节、授权、站点、任务或 FI 的状态与计数（任务仍是 71，FI 仍是 58，站点仍是 27）；逐单 CONFIRM 门保持；首笔实盘订单仍由 Owner 本人执行。设计里的 D3 至 D10 是起草者的默认值：Owner 合并了 PR，但没有逐条对它们表态，所以它们仍是默认值、待他逐条确认。
- 仍然开放：验签库选型与硬件密钥的设备能力核实（外部事实，未核）；整份旧副本恢复的缓解（交易所侧见证，S-I）；两份日志的耦合方式（D9，S-B）；实现切片 S-A 至 S-I 都需要 Owner 选定与“开始”，它们的启用与验收依赖任务 1A.6、SAFE-04 与 1A.7。

**2026-11-12 Q23 切片 S2/S3：NotSent 闭合的读者侧**（Owner 于 2026-11-12 对计划说“开始，命名按你的建议”，对提交说“验证通过就提交并开 PR”，对 PR #250 说“合并 250，然后继续自主推进”；Tier B；PR #250 于 2026-11-12 合入，合并提交 `979a94b`）：

- 合入的内容：S2（codec 读者）与 S3（状态机与恢复）合为一片，只做**读者侧**。事件 `AuditEventType::OrderNeverSent` = 23 与订单状态 `OrderState::NeverSent` = 12 只在 v6 帧里合法（v5 的两个上界不动，今天所有存储仍写 v5，日志字节不变）；`validate_transition()` 新增两条边 `Intent` → `NeverSent`、`Submitting` → `NeverSent`（没有 `Ambiguous` → `NeverSent`），`is_resolved()` 是 `is_exchange_final()` 或 `NeverSent`（`is_exchange_final()` 一字未改）；恢复扫描按 `docs/NOTSENT_CLOSURE_DESIGN.md` §4.6 读取并校验，闭合的订单只计数（`recovered_never_sent()`），不进检查点、不算 `Intent` 孤儿；规则在新头文件 `never_sent_rules.hpp`（`check_closure()`），读者现在用，S4、S6 的写者以后调用同一个函数。**树里没有任何生产代码能写这个帧**，`test_never_sent_guard` 钉死这一点。命名：设计里的 “NotSent” 在代码里叫 `OrderNeverSent` / `NeverSent`，因为 `QueryOutcome::NotSent`（R-10）已经表示“对账查询没有离开进程”。
- 我在片内定的决定（Owner 合并 PR 时没有逐条表态，仍是我的默认值）：`detail_code`（拒绝原因）不检查；被闭合的订单只计数、不留列表；`append_durable()` 不改；sink 里不加“已闭合”标志位（`NeverSent` 是终态，其后一切帧都被现有规则拒绝）。
- 证据：MSVC（`/W4 /WX`）全量零警告、ctest 3658/3658；57 个变异体全部被杀死（规则 18、状态机 9、codec 8、sink 15、`audit_trail` 1、守卫 6），没有等价变异体；四个静态检查（`spec_xref_check`、`spec_enum_diff`、`concurrency_targets_check`、`closure_ledger_check`）0 发现；本地 WSL2 连续失败两次（16 路并行把 7.6 GB 的虚拟机内存耗尽；`Wsl/Service/E_UNEXPECTED`），按 `CLAUDE.md` 改在 tokyo-vps 上跑 GCC-14 `none` 与 `address`（ASan+UBSan）18 个目标，全过、零警告；CI 的 `native-build-test` 全量通过；手动 `CI Native Sanitizers` run `43225788623`：三个任务全部成功（ASan+UBSan 全量、TSan 并发测试与负控、ARM64 弱内存序硬件）。`address` 层抓到我自己一个测试里的 GCC `-Werror=stringop-truncation`（96 字符字面量传给 64 字节缓冲区的 `set_detail()`），在同一个 PR 里修掉。
- 同步的文档：`docs/SPEC_INVARIANTS.md`（新条目）、`docs/NOTSENT_CLOSURE_DESIGN.md`（头部、§4.6、§8）、`docs/NATIVE_ARCHITECTURE.md`（都在 PR #250 里）；本条、主题表 Q23 一行、`docs/AUDIT_CLOSURE_LEDGER.md` 一行与设计文档头部的合入记录（本次状态补录）。FI-055、FI-056 的状态、门禁结论与证据不变：读者不是写者，发送路径上还没有任何代码写这个帧。
- 仍然开放：写者 S4（sink 追加，故障注入）、S5（最终门，任务 1A.6、FI-055，要新增一个 TSan 负控）、S6（类 A 闭合，SAFE-07、FI-056，Q19 先量成本）、S7（迁移与“写 v6”的开关，仅当存在真实日志）；每一片都是 Tier B，须 Owner 选定、计划与“开始”。风险（PR #250 里写明）：读者证明不了“写者不会写出读者拒绝的帧”，那是 S4 与 S6 的证据；`is_terminal()` 现在含 `NeverSent`，但它在生产里只有 `validate_transition()` 自己调用，没有行为变化——真正要在写者切片里改的是 `is_exchange_final()` 的消费者（`order_tracker.hpp` 的在途槽位遍历与 `mark_resolved` 的触发、`live_submit_orchestrator.hpp` 的终态分支、`startup_recovery.hpp` 的检查点判断），它们看不见被 `NeverSent` 闭合的订单，S4、S6 要让它们认 `is_resolved()` 并按设计 §4.4 的顺序释放；旧二进制读到含事件 23 的日志会 `MalformedEnum`（失败关闭），S7 的迁移清单要列这一点。

**2026-11-13 Q23 切片 S4：NotSent 闭合的写入口**（Owner 于 2026-11-13 对 S4 的计划答“不保留审计日志，显式的构造配置，继续下一步操作”——我把这条回复读作“开始”，并在回复里说明了——对 PR #252 说“合并 252，然后继续自主推进”；Tier B；PR #252 于 2026-11-13 合入，合并提交 `5bbbf43`）：

- 合入的内容：`DurableAuditSink::append_never_sent()`——事件 23 进入日志的唯一入口——与默认关闭的构造开关 `NeverSentWrites`（`DurableAuditSink` 构造函数里排在 `open_mode` 之后的参数）。判断顺序：开关、打开方式（离线操作员工具永不写这个帧）、围栏、空订单号、`never_sent::check_closure()`（与恢复读者是同一个函数，写者放行的帧下一次启动必接受）；所有拒绝都在写之前、不围栏；只有追加本身会围栏，而追加失败不等于没写（帧可能已落盘，调用者必须让订单原地不动，下一次启动：帧落了读成闭合、没落读成 `Ambiguous`、撕裂的尾部被切掉）；成功之后 `write_version_` 才升到 6（第三处赋值）。调用者给出 `ClosureTarget`（sink 没有在途订单）；sink 不跟踪闭合过的订单号（“闭合帧是最后一帧”由调用者的槽位生命周期保证，违反它的后果是下一次启动 `Corrupt`，旧 `AbortedPreSend` 双发场景作为必拒用例保留）。**树里没有任何调用者，也没有任何进程打开开关**，`test_never_sent_guard` 钉死这两点；今天所有存储仍写 v5。
- Owner 的决定（2026-11-13，对计划里两个待定点的回答）：不保留 2026-11-07 Testnet 联调留下的审计日志——设计 §5.7 / D2 的“直接升 v6”适用，不做迁移清单；写 v6 的开关是显式的构造配置（不是 `AuditSinkOpenMode` 的新值、存储里的标志或环境变量）。
- 我在片内定的决定（Owner 合并 PR 时没有逐条表态，仍是我的默认值）：写入口收调用者的 `ClosureTarget`；sink 不跟踪闭合过的订单号；开关与存储的版本无关（`Disabled` 的 sink 重开一个 v6 存储照样拒绝）；空订单号单独拒绝（`EmptyClientOrderId`）。S2/S3 留下的几处注释把 S4 说成“最终门的写者”，已按设计 §8 改正：S4 是 sink 的写入，S5 是最终门，S6 是类 A 闭合。
- 证据：MSVC（`/W4 /WX`）全量零警告、ctest 3678/3678（之后写者测试加了 2 个用例，21/21）；27 个变异体全部被杀死（写入口 17、构造开关 4、守卫 6），没有等价变异体；四个静态检查（`spec_xref_check`、`spec_enum_diff`、`concurrency_targets_check`、`closure_ledger_check`）0 发现；WSL2 GCC-14 `none` 全量 3690 个测试 0 失败、`address`（ASan+UBSan）18 个目标 0 失败；CI 的 `native-build-test` 全量通过；手动 `CI Native Sanitizers` run `43385045781`：三个任务全部成功（ASan+UBSan 全量、TSan 并发测试与负控、ARM64 弱内存序硬件）。故障注入用“`<log>.tip.tmp` 这个名字被目录占住”造出“帧已落盘、anchor 没写”的窗口（Windows 与 Linux 上都是写文件失败）。
- 同步的文档：`docs/SPEC_INVARIANTS.md`（新条目，并改正 S2/S3 条目里“写者是 S4/S6”的说法）、`docs/NOTSENT_CLOSURE_DESIGN.md`（头部、§8 的 S4 行、§9 D2 的记录）、`docs/NATIVE_ARCHITECTURE.md`（都在 PR #252 里）；本条、主题表 Q23 一行、`docs/AUDIT_CLOSURE_LEDGER.md` 一行与设计文档头部的合入记录（本次状态补录）。FI-055、FI-056 的状态、门禁结论与证据不变：写入口没有调用者，发送路径上还没有任何代码写这个帧。
- 仍然开放：调用者 S5（最终门，任务 1A.6、FI-055，要新增一个 TSan 负控）、S6（类 A 闭合，SAFE-07、FI-056，Q19 先量出每次拒绝多一条持久链的成本）；`is_exchange_final()` 的消费者（`order_tracker.hpp`、`live_submit_orchestrator.hpp`、`startup_recovery.hpp`）要随调用者学会 `is_resolved()`；S7（迁移与读者先行开关，仅当存在要保留的真实日志）。风险（PR #252 里写明）：sink 证明不了“订单从未越过边界”，这是调用者的责任；sink 不跟踪闭合过的订单号；打开开关的第一次闭合会把 v5 存储推到 v6，不可逆，没有迁移清单；`write_version_` 与 `append_impl()` 两条守卫的钉子被有意改过。

### B.1 v2.9.0（2026-10-23 学术工程复核；含其后至 2026-11-11 的状态补录）

- 基点 `72a3f18`，v2.8.0 按原字节归档并校验 SHA-256（0.1）；以下 B.2/B.3 均为历史记录，不是现行协议裁定。本次只改文档、ADR 补充与生成 HTML，未修改任何实现或授权配置。
- 正文修正盲测调参、COID 自身所有权、持久同步成本、异步真实 ACK、队列成交/收益界混用、强平选择机制及未回执驱逐政策；F.1 至 F.9 给出数学前提、故障/预算与迁移合同。
- 补丁包和四研究附件的输入哈希、采纳位置与来源在 G.1/G.2；P-33 至 P-42 新增，Spot 成功撤单权重和 -2011 等按复核结论更正原附件。来源冲突不通过猜测消除。
- Owner 已确定 R-18/22 统一闭合、R2/180 天/5 美元规划、单活自动围栏冷备及有限自动恢复、付费源候选和仅撤单隔离；maxT 强制评审但不新增否决阈值。实现及逐源购买/权限不随文档批准。
- R-13 与 R-17 至 R-23 的方案/方法子问题已有决定，仍保留实施、实验、供应商与授权条件；G.3 固定登记 23 个复核主题：9 个官方事实子项确认、14 个仍开放，不声称原 R 队列净关闭 9 条。
- 站点 26、任务 62、FI 57、结构化标注 29 个身份与既有完成勾选保持不变；新增情景挂既有任务/FI 的子矩阵，不制造通过记录。文档 QA 与生成视图必须另行验证（G.4）。

**2026-10-24 复核与状态补录**（基点 `459d5e2`，PR #197 合入之后）：

- 复核：G.1 的五个输入 SHA-256 与原文件逐一一致；F.5、F.6 引用的代码事实属实（`durable_frame_codec.hpp` 的 v5、165 字节载荷、256 字节完整帧；POSIX 每次追加同步日志、tip anchor 临时文件与父目录共三次；有日志而首个 anchor 缺失时 `durable_audit_sink.hpp` 返回 `IoError`）；P-33 至 P-35 与 Q01 对照官方现货变更日志 2026-03-27 条目属实；P-11 与 Q12 对照官方衍生品变更日志（2026-04-10 条目写的是“描述更新”）与现行流文档（仍写“最新一单”）属实，冲突仍在。
- 修正：`recorder/DATA_DICTIONARY.md` 的 §2.6 此前仍把“04-14 起为最大单”写成事实并引用 P-11，已改为与 P-11 一致；持久真值源描述里的“165 字节 MAC 链帧”改为“165 字节载荷、256 字节完整帧”；G.3 的 Q11 记入 Owner 2026-10-24 的说明（此前调试时关掉了本机校时，一直忘了恢复，`OWNER_REPORTED_CAUSE`，主题仍开放）。F.2 所说“`deflated_sharpe.py` 的注释方向错误”已核实：DSR-SIGMA-056 注释的标签（相关试验更保守、真实技能差异更宽松）是对的，但它给的比值（0.30、2.54）按“替代量 / 真实离散度”的定义写反了，数值对应的是“真实离散度 / 替代量”；`walk_forward.py` 里“不会抬高结果”的理由也不成立（被跳过的交易可能是亏损单）。两处只是代码注释，已随同一 PR 改正（只改注释，没有改行为）；`recorder/hy_recorder/verify/streams.py` 里把“04-14 起为最大单”当事实写的注释与常量说明也一并改为与 P-11 一致（常量只用于按日期分段的 `FORCEORDER_PRE_EPOCH` 警告，行为不变）。
- 状态补录：私网流迁移 M3b 合入（PR #191，`ca6ac64`）：`0.1` 的执行正确性线、`6.1.4` 的用户数据流现状行、任务 1A.4 的完成情况、第七卷 FI-009、FI-011、FI-043（基线改为 `ca6ac64`，状态仍为 `PARTIAL`）与附录 D 的 L-46 据此更新；`docs/PRIVATE_STREAM_MIGRATION_DESIGN.md` 的页眉、§5.3 与 §7，以及 `docs/AUDIT_CLOSURE_LEDGER.md` 的三条基线同步。
- 未做：站点预期完成日期的重估（见 `1.3` 后的日期状态）；R-18 至 R-23 的实现、F.1 至 F.9 的任何一项实现；Q10 至 Q23 的任何一个主题都没有因这次复核关闭。

**2026-10-25 Q23 切片 1：NotSent 语义冻结与协议模型**（Owner 于 2026-10-24 批准计划后开始；Tier B，零代码）：

- 新增 `docs/NOTSENT_CLOSURE_DESIGN.md`：树内现状（含 Gate 12d 到 `submit_port.call()` 之间没有门）、NotSent 的证明条件（只能是事先决定不发送的所有者写下的正向事实，不能由追加失败、超时或恢复推出）、决定字与线性化、类 A（发送前拒绝）与类 B（最终门拒绝）的写入条件与内容、释放规则、失败与迟到、恢复与重放表、v5/v6 规则、协议依赖的假设、后续切片 S2 至 S7、待 Owner 确认的 D1 至 D4。
- 新增 TLA+ 模型 `formal/notsent_closure.tla`：设计配置（95,664 个状态）满足 `NotSentImpliesNeverCrossed`、`ReleaseNeedsProof`、`NoClaimUnderRevoke`、`NoDoubleSend`、`ReplayLegal` 等全部性质与活性；8 个开关各有一份必须失败的配置，另有 3 个可达性探针、两个环境假设（独占日志打开；对账能否结论“交易所没有这个订单”）各一对“少了它还剩什么 / 会坏什么”的配置、饱和运行；9 个单行变异中 7 个被杀死、2 个等价。旧 `durable_log_recovery` 模型与它的两个反例未改动，结果不变。
- 建模中的一个意外发现：今天的对账**不能**把“交易所没有这个订单”当结论（`query_order` 把一切非正向匹配折叠成 `Inconclusive`），所以 `Prepared` 之后没有闭合帧、又从未发出的订单（崩溃在 ACK 与发送之间，或 NotSent 帧丢了）永远得不到对账结论，只会走 R-10 隔离升级给操作员，并永久计入清扫未决数（L-46）。NotSent 因此不是锦上添花：它是被最终门拒绝的订单唯一的自动出口；崩溃在 ACK 与发送之间的订单没有 NotSent，只能靠操作员闭合路径（设计文档 D5）。
- 没有改任何实现、枚举取值、日志字节或 CI。新模型已于 2026-10-25 随 PR #200 接入 `ci-spec-verification.yml`（Owner 回复“合并，同意”后）。Q23、FI-055、FI-056、任务 1A.6 与 SAFE-07 的状态都不变：仍然开放。
- 附带更正 `docs/SPEC_INVARIANTS.md` 里 `is_exchange_final` “无生产调用点”的过期措辞（它已被恢复扫描、编排器 Gate 13 与 `OrderTracker` 使用）。

**2026-10-25 D5：操作员解决的设计与模型**（Owner 于 2026-10-25 说“先做D5吧”；Tier B，零代码）：

- 新增 `docs/OPERATOR_RESOLUTION_DESIGN.md`：为什么一个被困订单就是一块砖（重启后按设计的启动路径永远到不了 `Ready`；日志不可编辑；对账不能结论“交易所没有它”；规格 §6.5 第 4 条的出口至今没有实现）；在规格 §6.5 之上补出缺口——离线工具、证据与栅栏的合同（`recvWindow` 的两次检查、读延迟、全部用交易所时钟度量）、帧与读者规则；v1 只做“交易所没有此订单”（落成 `Rejected`、零成交，不需要账务恢复）；与规格的一处偏离（操作员边放进恢复读者专用的函数，而不是 `validate_transition`，理由写在文中）；实现切片 R1 至 R6；待 Owner 确认的 O1 至 O6。
- 新增 TLA+ 模型 `formal/operator_resolution.tla`：设计配置（39,248 个状态）满足 `ClosedAbsentIsTrue`（闭合帧之前和之后，交易所都从未接受该请求），活性在明确写出的公平性假设下成立；5 个设计开关各有必败配置，2 个环境假设（今天没有操作员路径；对账无法匹配存在的订单）各有一对配置，3 个探针；12 个变异中 10 个被杀死、2 个等价。模型的第一个活性反例说明：操作员若每次都在关闭前放弃，任何设计都无法保证进展——因此用放弃次数预算和对死进程重启的强公平性来表达。
- 读代码时发现的残余风险登记为附录 D 的 L-47（用户数据流对不在途 COID 的成交静默丢弃）与 L-48（存储不记录交易所环境与账户），并在 L-46 补上“重启也清不掉”与指向本设计的处置。
- 模型随该 PR 接入 `ci-spec-verification.yml`（Owner 的“合并”即同意，M3b 先例）。没有改任何实现、枚举取值或日志字节。Q23、FI-055、FI-056、任务 1A.6 与 SAFE-07 的状态都不变。

**2026-10-25 D0 宿主被提供商关停约 24 小时 49 分，以及恢复**（Owner 告知续费到期；Tier A，零代码）：

- 事实（来自宿主自己的记录）：`tokyo-vps-8t` 在 2026-10-24 约 01:04Z 之后被提供商关停，Owner 续费后于 2026-10-25 01:52Z 开机。录制器随开机自行启动（服务已启用），账本 run 6 的 `PROC_START` 带 `prev_clean:false`；4 个被硬关机截断的 `.part` 段由录制器抢救并封存（`SEGMENT_RECOVERED`，`truncated:true`，截断处之后的数据没有了，原件留在宿主的 `recovered/`）；开机后时钟约 25 秒未对时（`CLOCK_STATE`，偏移约 0.9 秒，L-32 仍然成立）。BTC 与 ETH 的六条连接在这段时间全部没有录到，空洞永久存在；停机前的数据没有丢：恢复后维保一次拉回 92 个文件（699.6 MB），250 个段全部回执，0 错误，0 丢失，宿主上没有未回执段。
- 误诊与更正：停机期间维保只报出 `PULL_FAILED` 与 `HOST_UNREACHABLE`；执行会话一度把它判成本机 TUN 代理吞了 SSH 端口。TUN 会在本机接受 TCP 握手，“连得上但没有 SSH 横幅”对宿主宕机与代理拦截看起来完全一样，Owner 告知真因后更正，续费后同一条路由（仍经 TUN 网卡）上的 SSH 立即恢复，证明代理从未拦截。`recorder/MAINTENANCE.md` 的 `HOST_UNREACHABLE` 一行据此改为先查提供商面板与续费日期。
- 验证：用包含停机边界的三天数据（2026-10-23 至 25）跑了 `verify`。边界处只有 run 5 的 `RUN_NOT_STOPPED_CLEANLY`（WARN）与 run 6 未封存尾部的 `CRASH_TAIL_HOLE`（INFO），没有 FAIL，所以停机缺口既不让周验证失败，也不需要 `acks.jsonl`（这个子集的窗口起点附近因为只取了部分文件而有伪影，不计入）。整湖的周验证尚未运行，下一次在 2026-10-27 之后。
- 登记附录 D 的 L-49。没有改任何实现、枚举取值、日志字节或 CI。

**2026-10-25 D5 切片 R1：恢复读者接受 `OrderOperatorResolved`（帧格式 v6）**（Owner 于 2026-10-25 对 R1 说“开始”，对 PR #203 说“合并”；Tier B；PR #203 于 2026-10-25T13:10Z 合入，合并提交 `a4372ba`）：

- 内容（读者半边）：`AuditEventType::OrderOperatorResolved` = 22，只在 v6 帧里合法，订单事件读者读 5 与 6（v5 帧里的事件 22 是 `MalformedEnum`，5 与 6 之外是 `UnknownVersion`）；`validate_operator_resolution` 是离开 `EscalatedToOperator` 的唯一一条边，不进共享的 `validate_transition`（有测试钉住后者对该状态出发的每条边仍是 `AlreadyTerminal`）；恢复扫描按设计 §7.2 校验该帧，并另加两条：先前出现过交易所订单号或成交的订单不得被结清，事件 22 永远不是一个订单号的首帧；被结清的订单是终态，只进有界列表 `recovered_operator_resolved()`（`kMaxOperatorResolved` = 1024，交易进程超出即 `CapacityExceeded`，供后续的迟到成交告警 R4）。`AuditSinkOpenMode::OperatorOpen` 只给离线工具用，三个容量界改为计数而不失败。`detail_code` 的位布局冻结在 `operator_resolution_frame.hpp`。
- 版本规则：一个存储里帧版本单调不减（v5 帧出现在 v6 帧之后 = `Corrupt`，存储可以从 v6 起头），所以写者必须随存储尖端的版本走：`DurableAuditSink::write_version_` 只由恢复扫描赋值一次，今天所有存储仍写 v5；导出校验器同读 v5/v6、同拒版本回退，清单报告日志里最高的版本。
- **没有任何生产代码能写 v6 帧或事件 22**（写者是切片 R3）：日志字节不变，控制面记录仍按 `kFrameFormatVersion` = 5 严格读写。所以被困订单的出口今天仍然不存在，L-46 的处置不变。
- 证据：MSVC /W4 /WX 0 警告、2828 个测试（2827 通过，1 个 Windows 设计内的跳过）；GCC-14 `none` 2837/2837；本地 ASan+UBSan 6 个触及目标全过；手动 `CI Native Sanitizers`（run 40192803504，只派发一次）全绿：全量 ASan 2837/2837 且 0 条 sanitizer 报告、TSan 212/212 加三个负控、ARM64 96/96 ×10；变异检查 65/65 被语义测试杀死，另有 6 个守卫负控全部被守卫测试杀死；变异检查抓出的三处冗余已删除。
- 与批准的计划的差别：非法事件的拒绝放在 `encode_order_event_frame` 里（效果相同：sink 围栏且不写任何字节）；`detail_code` 布局放进新头文件，`tools/spec_xref_check.py` 的搜索范围因此加了这个文件。
- 同步的文档：`docs/OPERATOR_RESOLUTION_DESIGN.md` 的状态行与 §10、`docs/AUDIT_CLOSURE_LEDGER.md` 的 D5 注记、本附录 D 的 L-46 与 L-47、`docs/NATIVE_ARCHITECTURE.md` 的持久化一行与 `docs/SPEC_INVARIANTS.md` 的条目（后者随 PR #203 已入）。没有改任何 FI 条目，`closure_ledger_check.py` 0 发现。
- 仍然开放：R2 至 R6（均为 Tier B，须 Owner 选定、计划与“开始”）；NotSent 的 S2/S3 会在同一个 v6 里再追加；D5 的 O1 至 O6 决策。Q23、FI-055、FI-056、任务 1A.6 与 SAFE-07 的状态都不变。

**2026-10-26 D5 切片 R2：离线工具的证据原语（栅栏算术、查询结果分类、`allOrders` 窗口、结论函数）**（Owner 于 2026-10-25 对 R2 说“开始”，对 PR #205 说“合并”；Tier B；PR #205 于 2026-10-26T11:09Z 合入，合并提交 `99d8cb4`）：

- 内容（纯逻辑，没有任何生产代码调用）：`operator_resolution_evidence.hpp`（不分配、不解析 JSON、不抛异常）——`ExchangeMs` 与合理时间范围（2020-01-01 至 2100-01-01，范围外的读数永远满足不了栅栏）；栅栏 `FenceParams`（W = B = 60 s、余量 30 s、L = 120 s，同时是下限，只许调大）与 `check_evidence_read()`（证据读最早在锁基准 + 270 s，边界精确到毫秒）；`allOrders` 窗口 `plan_all_orders_windows()`（每页 24 小时少 1 秒、至多 14 页、首尾相接）；COID 时间戳 `client_order_id_timestamp()`；要覆盖的区间 `all_orders_range()`（较早的锚点往前 2W 起，到证据读基准止）；结论 `conclude_absent()`（造 `detail_code` 的函数只被它调用）。`operator_resolution_response.hpp`（simdjson DOM，会分配，只给离线工具）——`classify_point_query()`（只有 HTTP 400 且错误码 -2013 算“无此单”；`-2026` 是另一个码，表示订单存在过）、`classify_all_orders_page()` 与 `classify_open_orders_page()`（整串 COID 匹配、`allOrders` 逐元素校验 symbol、满 1000 条的页当作可能被截断）。每个判定都往“没有证据”这边失败，每个证据枚举的零值都是“没有证据”。
- 两个头文件不被任何生产文件包含（守卫钉住，响应头包含决策头除外），对账路径不变，日志字节不变。
- 证据：MSVC /W4 /WX 全量 2899 个测试（2898 通过，1 个 Windows 设计内的跳过）；GCC-14 `none` 2908/2908；ASan+UBSan 本地三个新目标 42 + 24 + 13 全过；手动 `CI Native Sanitizers`（run 40208925781，只派发一次）全绿：全量 ASan 2908/2908 且 0 条报告、TSan 与三个负控、ARM64 96/96；变异检查 142 个可检变异体 137 个被检出（14 个在编译期被测试里的 `static_assert` 抓住），5 个幸存者是公开接口到不了的防御分支；第一轮暴露的三个测试缺口已补并重跑检出。
- 与批准的计划的差别：多了 `conclude_absent()`（六项声明由它从各次读的判定推出，不由调用者传入）；响应解析拆成第二个头文件（simdjson 会分配）；区间取较早的锚点（设计写的是“优先帧时间，否则 COID”，取最小值只会更早）；计划外的加固（逐元素 symbol 校验、拒绝 BOM、合理时间范围）。
- 给 R3 的发现：检查点里的 `unknown_since_utc_ms` 对 `Ambiguous` 的订单是 Ambiguous 那一帧的时间，不是发送开始的时间，R3 要自己扫日志取 Prepared / Submitting 帧的时间；日志里只有 `symbol_id`，工具需要控制面日志里的符号表快照才能得到品种名。
- 同步的文档：`docs/OPERATOR_RESOLUTION_DESIGN.md` 的状态行与 §10、`docs/AUDIT_CLOSURE_LEDGER.md` 的 D5 注记、本附录 D 的 L-46、`docs/NATIVE_ARCHITECTURE.md` 的持久化一行；`docs/SPEC_INVARIANTS.md` 的条目随 PR #205 已入。没有改任何 FI 条目。
- 仍然开放：R3 至 R6（均为 Tier B，须 Owner 选定、计划与“开始”）；NotSent 的 S2/S3 会在同一个 v6 里再追加；D5 的 O1 至 O6 决策。Q23、FI-055、FI-056、任务 1A.6 与 SAFE-07 的状态都不变。

**2026-10-26 D5 切片 R3-0：离线工具的持久层数据源（检查点的两个事实、共享规则、写者、品种名折叠）**（Owner 于 2026-10-26 对 R3 的切法（R3-0 → R3a → R3b）说“开始，按这个切法做R3-0”，对 PR #207 说“合并”；Tier B；PR #207 于 2026-10-27T11:53Z 合入，合并提交 `f7b964c`）：

- 内容（持久层，没有任何生产代码调用写者）：`operator_resolution_rules.hpp` 的 `check_resolution()`——R1 写进恢复扫描的设计 §7.2 规则 1 至 3 与 6，原样搬出，读者与写者共用，所以写者放行的帧下次启动一定接受，不会把整本日志变成 `Corrupt`；`DurableAuditSink::append_operator_resolution()` 是 `OrderOperatorResolved` 进入日志的唯一方法（也是一个存储得到第一个 v6 帧的唯一方法）：只在 `OperatorOpen` 的接收器上、只收事件 22、只收 `recovered_checkpoints()` 里的 `Live` 订单、一个会话里每个订单一次、结清表不满（`ResolvedTableFull`：否则交易进程会 `CapacityExceeded` 且没有回头路）、再过 `check_resolution()`；每条拒绝都发生在碰日志之前（不写字节、不围栏、写版本不动），成功后写版本变 6（`write_version_` 全库恰好两次赋值，守卫钉住）。`OrderRecoveryCheckpoint` 加 `mode` 与 `send_started_utc_ms`（只在内存里；后者是第一个让订单进入 `Submitting` 的帧的服务器校正时间，R2 留下的缺口）。`ControlPlaneLogSink::recovered_symbol_name()` 把符号注册表快照按 `symbol_id` 折叠：每个提到这个 id 的快照都给同一个合格名字（`[A-Z0-9]{1,19}`）才是 `Known`，任何不一致永久 `Conflict`，恢复没得到 `Clean` / `Recovered` 的日志一律 `Unknown`。
- 没有改任何帧格式或控制面日志格式，今天所有存储仍写 v5；被困订单的出口今天仍然不存在（调用方是 R3a 的工具），L-46 的处置不变。
- 证据：MSVC /W4 /WX 全量 2947 个测试（2946 通过，1 个 Windows 设计内的跳过）；GCC-14 `none` 2955/2955（提交 ef569cf，最终 head 多一个测试用例，由 CI 的 GCC 构建与手动工作流覆盖）；本地 ASan+UBSan 6 个触及目标共 206 个测试全过；手动 `CI Native Sanitizers`（run 40492659972，只派发一次）全绿：全量 ASan 2956/2956 且 0 条报告、TSan 212/212 加三个负控、ARM64 96/96 ×10；变异检查 87 个互不相同的变异体 80 个被检出（其中 4 个守卫负控），7 个等价幸存者（公开接口观察不到）；第一轮暴露一个真缺口（空 COID 被当成订单），已补测试并重跑检出。
- 与批准的计划的差别：多了写者拒绝 `ResolvedTableFull`；规则搬进单独的头文件由读者与写者共用；GCC 的 `-Warray-bounds` 抓到 `operator_resolved_this_session()` 内联时的一处（MSVC 没报），访问器加了数组自身的界。
- 给 R3a 的发现：审计日志与控制面日志之间没有绑定，换掉控制面日志后旧订单的 `symbol_id` 可能被命名成另一个品种而仍是 `Known`，登记为附录 D 的 L-50；R3a 的确认短语必须把品种名亮给操作员。
- 同步的文档：`docs/OPERATOR_RESOLUTION_DESIGN.md` 的状态行与 §10（旧的“R3 工具”一行拆成 R3-0 / R3a / R3b）、`docs/AUDIT_CLOSURE_LEDGER.md` 的 D5 注记、本附录 D 的 L-46 与新的 L-50、`docs/NATIVE_ARCHITECTURE.md` 的持久化一行；`docs/SPEC_INVARIANTS.md` 的条目随 PR #207 已入。没有改任何 FI 条目。
- 仍然开放：R3a、R3b 与 R4 至 R6（均为 Tier B，须 Owner 选定、计划与“开始”）；NotSent 的 S2/S3 会在同一个 v6 里再追加；D5 的 O1 至 O6 决策。Q23、FI-055、FI-056、任务 1A.6 与 SAFE-07 的状态都不变。

**2026-10-29 D5 切片 R3a：离线工具的流程（端口、确认短语与读行器、证据文件、`resolve_order()`）**（Owner 于 2026-10-27 对 R3a 说“同意，开始R3a”（同时同意把 CI 里 `native-build-test` 的超时从 20 分钟提到 30 分钟，PR #209，`c4e0fd7`），2026-10-29 对 PR #210 说“合并”；Tier B；PR #210 于 2026-10-29T12:18Z 合入，合并提交 `7b66a62`）：

- 内容（离线工具的流程；没有真实传输、没有命令行、没有任何密钥处理；生产代码里没有任何一方包含新增的四个头文件，守卫钉住）：`operator_resolution_ports.hpp`——四个注入的端口（交易所只读 GET、睡眠、控制台、证据存储），答案是交易所的原样 `HttpRead`，零值不是答案；`operator_resolution_confirmation.hpp`（不分配）——确认短语 `ABSENT <订单号> <品种> <环境> <账户 UID> <证据 SHA-256 前 8 位>`，逐字节一致才算，以及一次性读行器 `OperatorLineReader`；`operator_resolution_bundle.hpp`——证据文件（确定的 JSON：栅栏参数、每次 `serverTime` 读数、每个请求的参数与交易所的原始答案）及其 SHA-256；`operator_resolution_flow.hpp`——`begin_operator_session()`（栅栏基准是取锁之后的第一次 `serverTime`，一个会话可结清多个订单，只有第一个要等）、`list_unresolved_orders()` 与 `resolve_order()`：不需要交易所就知道的拒绝（无流量、无等待）→ 按交易所时钟数的栅栏等待（睡眠步长 `min(剩余 + 250 ms, 30 s)`，本地睡眠超过栅栏跨度 + 120 s 就拒绝）→ 栅栏之后的全部证据读 → 先不带操作员的话问一次结论并存下证据文件（拒绝也留证据）→ 展示摘要与短语 → 带确认再问一次 → 帧由检查点与结论构造 → `append_operator_resolution()`；第 7 步之前没有任何日志被写过，任何拒绝都让两份日志逐字节不变。
- 没有改任何帧格式或控制面日志格式，今天所有存储仍写 v5；被困订单的出口今天仍然不存在（流程没有可运行的入口：命令行是 R3b），L-46 的处置不变。共享规则拆成 `check_order_resolvable()`（规则 1、6，只看订单）与 `check_frame()`（规则 2、3），`check_resolution()` 先后调用二者，行为与裁决顺序不变；`target_of(检查点)` 搬进规则头；接收器新增 `operator_resolved_table_has_room()`。
- 证据：MSVC /W4 /WX 全量 3033 个测试（3032 通过，1 个 Windows 设计内的跳过）；GCC-14 `none` 3042/3042；本地 ASan+UBSan 11 个触及目标共 359 个测试全过；手动 `CI Native Sanitizers`（run 40707737142，只派发一次）全绿：全量 ASan 3042/3042 且 0 条报告、TSan 212/212 加三个负控、ARM64 96/96 ×10；变异检查 341 个变异体 330 个被检出（其中 1 个由头文件自己的 `static_assert` 在编译期抓住），11 个等价幸存者（防御性冗余或不可达的分支，逐个理由见 `docs/SPEC_INVARIANTS.md` 的 R3a 条目）；第一轮暴露的真缺口（已围栏 / 已关闭的接收器、确认文法的字符边界、读行器对截止后才到的换行、证据文件的头字段与逐字节格式、屏幕上给操作员看的内容、`AppendFailed` 与 `AppendRefused` 的映射、帧时间必须在确认之后重新读取、写者必须用该订单自己的检查点等）都补了测试并重跑检出，3 处冗余检查被删除。
- 与批准的计划的差别：确认短语多绑了品种名与账户 UID（日志给不了它们，工具验不了，只能让操作员亮出来并写进证据文件；L-50、L-48）；读行器新写而不是复用（现有 `OperatorInputResult` 只有 7 字节，`OperatorConfirmationGate` 是下单门）；规则的订单一半与帧一半拆开，让工具在等待之前就说清订单为什么不能结清；测试发现并修了一个真实缺陷（时钟略慢时等待在最后一毫秒上空转，加 250 ms 垫子）和一个提示取整错误；GCC 抓到两处 MSVC 看不到的 `-Werror`。
- 给 R3b 的契约与发现：命令行必须先以 `OperatorOpen` 打开存储（取锁）再调用 `begin_operator_session()`——流程验证不了取锁时点；端口的真实实现要守的约定（只读密钥、答案原样、传输失败不是空的 200、账户摘要是一行可打印 ASCII）；`PrivateRestEndpoint` / `ResponseKind` / 许可 / 配速 / 冻结守卫的新项；KEK 的来源仍待 Owner 决定。没有新的附录 D 条目。
- 同步的文档：`docs/OPERATOR_RESOLUTION_DESIGN.md` 的状态行与 §10、`docs/AUDIT_CLOSURE_LEDGER.md` 的 D5 注记、本附录 D 的 L-46 与 L-50、`docs/NATIVE_ARCHITECTURE.md` 的持久化一行；`docs/SPEC_INVARIANTS.md` 的条目随 PR #210 已入。没有改任何 FI 条目。
- 仍然开放：R3b 与 R4 至 R6（均为 Tier B，须 Owner 选定、计划与“开始”）；NotSent 的 S2/S3 会在同一个 v6 里再追加；D5 的 O1 至 O6 决策。Q23、FI-055、FI-056、任务 1A.6 与 SAFE-07 的状态都不变。

**2026-10-30 D5 切片 R3b-1：离线工具的真实交易所读（客户端的原样回传 GET、`BinanceExchangeReadPort`、账户 UID 核对）**（Owner 于 2026-10-29 对 R3b 的切法（R3b-1 → R3b-2）与各项推荐说“开始R3b-1，按推荐”，2026-10-30 对 PR #212 说“合并”；Tier B；PR #212 于 2026-10-30T15:47Z 合入，合并提交 `f06a3a2`）：

- 内容（R3a 的交易所读端口有了真实实现；没有命令行、KEK 来源、证据目录与终端适配器；生产代码里没有任何一方包含新的传输头，守卫钉住）：客户端 `binance_private_rest.hpp` 新增并行协程 `fetch_signed_raw_coro()`（只能 GET，任何状态连同正文原样返回，受许可的主机与响应上限约束；交易路径的三条协程、`PrivateRestEndpoint`、`query_order()`、`fetch_account()` 一个字没动）与五个读方法 `fetch_order_raw()` / `fetch_all_orders_raw()` / `fetch_open_orders_raw()` / `fetch_account_raw()` / `read_server_time()`（共用私有的 `signed_get_raw()`；`allOrders` / `openOrders` 用显式权重 20 / 80，因为 `PrivateRestEndpoint` 是 L4 spec 的转录、封闭的）；`ResponseKind` 新档 `OrderList` = 1 MiB；`operator_resolution_transport.hpp`——`BinanceExchangeReadPort`（固定间隔配速 500 ms、429 / 418 / 403 之后不再发送的闩、一次时钟刷新且只重发一次、其它失败不重发）、`RealSleeper`、`summarize_account()`（摘要只由解析出的字段组装，永远是可打印 ASCII 单行）。
- 改了 R3a 的端口与流程：`account_summary()` 换成 `account()`，返回 `AccountView{summary, uid}`；`resolve_order()` 在等待之前向交易所问这把密钥属于哪个账户，没说出 UID 即 `AccountUnverified`、与操作员声明的不同即 `AccountUidMismatch`，都不写任何东西；证据文件新增 `account_uid_reported`。这验证的是“声明的 UID 就是密钥读到的账户”，不是“订单是从这个账户发出的”——L-48 的根治仍是 R5。
- 证据：MSVC /W4 /WX 全量 3119 个测试（3117 通过，含 1 个设计内的跳过；2 个既有禁用）；GCC-14 `none` 3125/3125；本地 ASan+UBSan 12 个触及目标共 489 个测试零报告；手动 `CI Native Sanitizers`（run 41075992891，只派发一次）全绿：全量 ASan 3125/3125 且 0 条报告、TSan 212/212 加三个负控、ARM64 96/96 ×10；变异检查 208 个变异体 196 个被检出，5 个等价与 7 个无法触发的防御分支幸存（逐个理由见 `docs/SPEC_INVARIANTS.md` 的 R3b-1 条目）；第一轮暴露并补了测试的真缺口：失败的时钟刷新不得为不会发生的重发多等一个间隔、原始协程的主机名校验（原先的“换主机证书”用例因证书链不被信任而失败，没有测到主机名）、`allOrders` 的 end 比 start 早 1 ms 必须被拒。
- 与批准的计划的差别：范围没有变；加了计划外的限流闩（429 / 418 / 403 之后不再发送）；UID 核对放在等待之前、只问一次，所以展示给操作员的账户摘要是等待之前读的；原始协程与孪生者重复了连接代码（为的是不碰交易路径），冻结守卫把 `async_resolve` / `async_connect` 钉在 4 / 4。首个 head 上 `Analyze (python)` 在上传结果处无错误信息地中断，CodeQL 默认设置的运行不能通过 API 重跑，所以推了一个不改任何文件的空提交重新触发。
- 给 R3b-2 的契约与发现：命令行应给客户端接一个 `SpotRateLimitTracker`（Reconciliation 车道只有默认限额的 10%，一次完整运行最坏约 400 权重；今天本地只有固定间隔，没有真正的权重预算）；Testnet 的 `/api/v3/account` 是否带 `uid` 未验证（不发 Testnet 流量），若不带，流程会以 `AccountUnverified` 拒绝而挡住 R6 的演练，那时需要 Owner 决定（2026-11-01 已测：带，见 R6 条目）；KEK 的来源与只读密钥的环境变量名（`HENGYUAN_OPERATOR_*`）仍待 Owner 决定；L-50 的附加防线仍未做。没有新的附录 D 条目。
- 同步的文档：`docs/OPERATOR_RESOLUTION_DESIGN.md` 的状态行与 §10、`docs/AUDIT_CLOSURE_LEDGER.md` 的 D5 注记、本附录 D 的 L-46、L-48 与 L-50、`docs/NATIVE_ARCHITECTURE.md` 的持久化一行；`docs/SPEC_INVARIANTS.md` 的条目随 PR #212 已入。没有改任何 FI 条目。
- 仍然开放：R3b-2 与 R4 至 R6（均为 Tier B，须 Owner 选定、计划与“开始”）；NotSent 的 S2/S3 会在同一个 v6 里再追加；D5 的 O1 至 O6 决策。Q23、FI-055、FI-056、任务 1A.6 与 SAFE-07 的状态都不变。

**2026-10-31 D5 切片 R3b-2：离线工具的命令行 `hy_operator_resolve`：严格的参数文法、`--list`、KEK 文件与密钥文件、只读专用凭据、终端适配器与证据目录、退出码**（Owner 于 2026-10-31 对 R3b-2 说“开始R3b-2，按推荐”——三项推荐：专用只读凭据名、`--kek-file`、L-50 的附加防线拆给 R3b-3，对 PR #214 说“合并”；Tier B；PR #214 于 2026-10-31T02:55Z 合入，合并提交 `bdaece6`）：

- 内容（被困订单第一次有了可执行的出口；工具是一个可执行文件，但没有对真实或 Testnet 交易所运行过一次）：四个头文件各管一件事——`operator_resolution_cli.hpp`（参数文法：只有长选项、每个至多一次、没有有意义的默认值、数字只认十进制数字、两个参数指向同一个文件就拒绝；`--list` 与结清一个订单两个模式，混用是拒绝不是猜）、`operator_resolution_terminal.hpp`（`StdConsole` 只输出可打印 ASCII；`DirectoryEvidenceStore` 排他创建 `<审计日志>.operator-evidence/<订单号>-<读取时刻>.json`，写后刷盘再刷目录项才说“已存储”，不覆盖已有文件）、`operator_resolution_tool.hpp`（`run_operator_tool()`；不含 Boost 与 OpenSSL，交易所经 `ExchangeProvider` 进来）、`operator_resolution_real_exchange.hpp`（`RealExchangeProvider`：凭据、限流器、TLS 客户端），外加薄的 `src/hy_operator_resolve.cpp`（`HY_BUILD_DEMO` 下构建）。`EnvironmentBinding::operator_testnet()` / `operator_production()` 是交易孪生的副本，只换两个凭据名（`HENGYUAN_OPERATOR_TESTNET_API_KEY` / `_API_SECRET`、`HENGYUAN_OPERATOR_LIVE_API_KEY` / `_API_SECRET`），载入器白名单只含所选环境的这两个，所以带着交易密钥名字的文件在读到任何一个值之前就被拒绝。事件顺序（守卫钉住）：先要凭据（此时一份日志也没碰）、再读 KEK（读进 `KeyRing` 后立刻擦）、密钥文件与两个密钥号、两份日志必须已存在（sink 的构造会创建缺失的日志）、审计日志以 `OperatorOpen` 打开（即独占锁）、控制面日志，两者都开好之后才 `begin_operator_session()`；`--list` 在此之前返回，否则恰好一次 `resolve_order()`。退出码：0 / 2 至 6 / 40 + 流程状态 / 70，除 0 之外都表示没有写帧，可能的例外只有 59 与 70。客户端接了与交易 demo 同样配置的 `SpotRateLimitTracker`（Reconciliation 车道 550 权重 / 分钟，最坏一次运行约 396）。
- 证据：MSVC /W4 /WX 全量 3210 个用例（3208 通过，含 1 个设计内的跳过；2 个既有禁用）；WSL2 的虚拟机连续两次建不出来（HCS 0x800705aa），按约定改在 tokyo-vps 上验证：触及的 10 个目标 GCC-14 `none`（`-Werror -Wconversion -Wshadow`）零警告全过，ASan+UBSan 零报告；手动 `CI Native Sanitizers`（run 41124458556，只派发一次）全绿：ASan 全量 3219/3219 零报告、TSan 212/212 加三个负控、ARM64 96/96 ×10；变异检查 306 个变异 283 被检出（其中 4 个只有 POSIX 的测试能杀，在 VPS 上用 GCC 单独检出）、12 等价、11 无法触发，0 个无法解释（逐个理由见 `docs/SPEC_INVARIANTS.md`）。首轮暴露并补了测试的缺口：控制台要替换最后一个控制字符 0x1f、解析被拒时不得交出收集了一半的选项、真实工具里端口自己的 500 ms 配速要有断言。
- 与批准的计划的差别：范围没有变；多了 `TrustStoreCheck`（`RealExchangeProvider` 默认要求机器的 TLS 信任库不空；Skip 只给测试用，`main()` 用默认值，守卫钉住）——**这台 Windows 机器上 OpenSSL 的默认 CA 路径不存在，所以工具在这里会明确拒绝启动，真跑要在有 CA 包的 Linux 主机或 WSL 上**。路径来自命令行是对 `kek_loader.hpp` 与 `env_loader.hpp` “路径不来自命令行”注释的有意例外（操作员是工具所读一切的信任根，载入器对文件本身的检查照做；前一个离线工具把 KEK 以十六进制放在命令行上，那更糟）。
- 给 R3b-3 / R6 的契约与发现：L-50 的附加防线（R3b-3）须在 Owner 第一次真跑之前合入；Testnet 的 `/api/v3/account` 是否带 `uid` 仍未验证，若不带，流程会以 `AccountUnverified` 拒绝而挡住 R6 的演练，那时需要 Owner 决定（2026-11-01 已测：带，见 R6 条目）；Owner 要先在交易所建一把只读 API 密钥，放进只含上述两个名字的 `.env`（仅属主可读）；Windows 控制台里键入的字符不回显（共用的标准输入适配器读的是按键事件，粘贴可用，未在交互式控制台上验证）；`--list` 并非严格只读（它也要拿两份日志的独占锁，恢复扫描可能裁掉撕裂的尾巴）；证据目录在 Windows 上只做了 `FlushFileBuffers`，没有目录刷新。没有新的附录 D 条目。
- 同步的文档：`docs/OPERATOR_RESOLUTION_DESIGN.md` 的状态行与 §10、`docs/AUDIT_CLOSURE_LEDGER.md` 的 D5 注记、本附录 D 的 L-46、L-48 与 L-50、`docs/NATIVE_ARCHITECTURE.md` 的持久化一行、`docs/SPEC_INVARIANTS.md` 条目里的 PR 号与合并提交。没有改任何 FI 条目。
- 仍然开放：R3b-3（L-50 的附加防线）与 R4 至 R6（均为 Tier B，须 Owner 选定、计划与“开始”）；NotSent 的 S2/S3 会在同一个 v6 里再追加；D5 的 O1 至 O6 决策。Q23、FI-055、FI-056、任务 1A.6 与 SAFE-07 的状态都不变。

**2026-10-31 D5 切片 R3b-3：L-50 的附加防线——一个品种名只对不早于日志首次给出它的时刻发送的订单有效**（Owner 于 2026-10-31 对 R3b-3 说“开始R3b-3，按推荐”，对 PR #216 说“合并”；Tier B；PR #216 于 2026-10-31T06:14Z 合入，合并提交 `8b8ad5f`）：

- 内容（工具第一次有了对 “这是不是下单当时在用的那份控制面日志” 的防线；仍然没有对真实或 Testnet 交易所运行过一次）：`ControlPlaneLogSink` 的折叠表每个槽多记 `first_named_ms`——日志里**第一个**给出该 id 合规名字的快照帧、由其 MAC 保护的帧头时间读作墙钟时间（`frame_wall_time_ms()`；注册表自己写的快照，它就是 exchangeInfo 响应里的交易所 `serverTime`），一经设定不再动（之后一致的快照、更早的时间、后来才有时间的快照都不动它）；`Known` 的查询结果带 `named_since_ms`，`SymbolNameStatus` 新增 `NotNamedAtOrderTime = 3`（sink 自己永远不回答它）。`symbol_for_order()`（`operator_resolution_flow.hpp`）是工具唯一向日志要名字的地方——`resolve_order()` 与 `list_unresolved_orders()` 都经它，守卫钉住：订单的发送时间取最早的锚点（`earliest_send_anchor()`：检查点的帧时间与订单号时间戳中较早者，不合理的帧时间不算），`锚点 < 首次命名时刻`（严格小于，不加余量）或首次命名的时间不是合理的日期 ⇒ `NotNamedAtOrderTime`，名字不交出；`Unknown`、`Conflict` 原样通过，没有锚点的订单仍由区间检查在发出任何请求之前拒绝（先后次序不变）。`allOrders` 区间现在也由同一个 `earliest_send_anchor()` 起算。工具：`--list` 写出原因与 “first named at <毫秒>”，结清模式停在 `SymbolNameNotKnown`（退出码 50，不变）并多一行说明。
- 证据：MSVC（`/W4 /WX`）全量 ctest 3237 个用例（相对 R3b-2 恰好多 27）：3235 通过（含 1 个既有跳过）、2 个既有禁用、0 失败；GCC-14.2 在 WSL2 上 `none`（`-Werror -Wconversion -Wshadow`）零警告、`address`（ASan+UBSan）零报告，触及的 11 个测试目标全部通过，tokyo-vps 上另跑一遍 `none` 结果相同；变异检查 62 个独特变异 = 60 杀死 + 2 等价，0 个无法解释（金丝雀由运行期测试杀死；没有一个只有守卫能杀）；CI（head `209becb`）九项必需检查全部成功，`native-build-test` 15 分 21 秒，L1 台账交叉引用与 L3 TLA+ 全模型也成功；手动 `CI Native Sanitizers`（run 41172013511，只派发一次）全部成功：ASan+UBSan 全量 3246/3246、零报告；TSan 并发测试 212/212，三个负控都如期报告了注入的数据竞争；ARM64 真实弱内存序硬件 96 个并发用例 ×10 轮通过。
- 与批准的计划的差别：范围没有变；顺手收成一个定义的是 “订单何时发出”（`earliest_send_anchor()`，`allOrders` 区间与新判定共用，区间的行为不变）；`named_since_ms` 与两个结构里的 `symbol_named_since_ms` 让拒绝能说出 “since when”；6 个订单发送于数天之前的既有区间测试因此改用更早的首个快照（测的仍然是区间）。
- 给 R5 / R6 的契约与发现：这道防线只防 “日志被重建”，不防 “拿错了环境或账户的日志”（旧日志的快照比订单早，名字照样 `Known`）——那是 R5。误拒的窗口是首次快照之后 B 之内发出的订单（交易所时钟对本地时钟）；若 R6 里遇到误拒，`--list` 给出的 “first named at” 毫秒数就是判断依据。这个 sink 没有压缩；将来若加，必须把每个槽的 `first_named_ms` 带过去，否则这道防线会拒绝所有比压缩更早的订单。
- 同步的文档：`docs/OPERATOR_RESOLUTION_DESIGN.md` 的状态行与 §10、`docs/AUDIT_CLOSURE_LEDGER.md` 的 D5 注记、本附录 D 的 L-46 与 L-50、`docs/NATIVE_ARCHITECTURE.md` 的持久化一行、`docs/SPEC_INVARIANTS.md` 条目里的 PR 号与合并提交。没有改任何 FI 条目。
- 仍然开放：R4 至 R6（均为 Tier B，须 Owner 选定、计划与“开始”）；NotSent 的 S2/S3 会在同一个 v6 里再追加；D5 的 O1 至 O6 决策。Q23、FI-055、FI-056、任务 1A.6 与 SAFE-07 的状态都不变。

**2026-10-31 D5 切片 R4：迟到成交告警：对已被操作员结清的订单，交易所一开口（该 COID 的任何执行报告）就熔断并写审计**（Owner 于 2026-10-31 对 R4 说“开始R4，按推荐”，对 PR #218 说“合并”；Tier B；PR #218 于 2026-10-31T10:43Z 合入，合并提交 `df9b363`）：

- 内容（L-47 有了处置；告警还没有被任何进程创建——M5 之前没有进程运行实盘排空循环，守卫钉住这一点）：`LateFillAlarm`（`late_fill_alarm.hpp`）是 `recovered_operator_resolved()` 的视图（不拷贝、没有堆分配）；`drain_user_data_events()` 尾部新增可空参数 `late_fill`，钩子在循环顶部、`ReconnectBarrier` 的旧代次过滤**之前**——那道过滤的理由对没有任何东西清扫的已结清订单不成立：ExecutionReport 事件、COID 在表里且不在途 ⇒ **先熔断**（`KillSwitch::trigger()`，只从 Normal 或 Armed 升到 Triggered）、**后写审计**（每个被监视订单的第一条报告写 `UserDataStreamEventObserved`，报告每次让熔断动了一下就写 `KillSwitchTriggered`）；`OrchestratorContext::late_fill` 作为排空的第八个参数传入，排空发生在门之前，所以排空到这条报告的那次调用本身就被 Gate 2 拒绝。去重只对审计、不对熔断（操作员复位后再来一条报告重新熔断）；表不完整（`resolved_total` 与列表不符或超过容量）则构造时就熔断；审计缺失或已满只丢记录并计数、挡不住熔断。
- 证据：MSVC（`/W4 /WX`）全量 ctest 3282 个用例（相对 R3b-3 恰好多 45）：3280 通过（含 1 个既有跳过）、2 个既有禁用、0 失败；GCC-14.2 在 tokyo-vps 上（WSL2 连续两次建不出虚拟机，按既定规则改用 VPS）`none` 零警告、`address` 零报告；变异检查 70 个独特变异 = 70 个杀死（68 个由行为测试在第一阶段杀死；OR03 与 UD09 只被守卫的文字钉子杀死，后者行为等价），0 幸存；CI（head `0aa0e16`）九项必需检查全部成功，`native-build-test` 10 分 51 秒，L1 台账交叉引用与 L3 TLA+ 全模型也成功；手动 `CI Native Sanitizers`（run 41193147565，只派发一次，派发于最终 head）：TSan 并发测试 212/212，三个负控都如期报告了注入的数据竞争；ARM64 真实弱内存序硬件 96 个并发用例 ×10 轮通过；ASan+UBSan 全量任务 3291/3291 通过、0 报告（Owner 在它出结果之前说了“合并”，结果后来补上：run 41193147565 成功）。
- 与设计文字的差别 / 默认值：触发条件比 R-late 的字面要求（`executedQty > 0`）宽一档——该 COID 的**任何**执行报告都熔断，不读成交量（一条报告就推翻了 “交易所没有它”，读错一个数量就是漏报；代价是对撤销、过期这类不带成交的报告也停下进程，重启即可解除；想收窄回字面，改动只在 `on_execution_report()` 的入口判断）；停在 Triggered 而不是 Latched（没有任何自动平仓）；只在内存里（持久的告警记录不能是以已结清 COID 为键的订单帧——恢复扫描把操作员帧之后同一 COID 的任何帧读作 Corrupt——需要自己的记录类型）。
- 给 M4 / M5 / R5 / R6 的契约与发现：M4 改造排空函数时钩子必须仍在屏障过滤之前；M5 接线时告警与 `OrchestratorContext::kill_switch` 必须指同一个 `KillSwitch`（没有东西能互相检查）；告警只看得见到达排空函数的报告——事件环满时被丢弃的报告看不见（丢弃让屏障重新清扫，清扫只覆盖被跟踪的订单）；告警挡不住 “拿错了环境或账户的日志” 这个错误本身，那是 R5。
- 同步的文档：`docs/OPERATOR_RESOLUTION_DESIGN.md` 的状态行、§9 与 §10、`docs/AUDIT_CLOSURE_LEDGER.md` 的 D5 注记、本附录 D 的 L-46 与 L-47、`docs/NATIVE_ARCHITECTURE.md` 的持久化一行、`docs/SPEC_INVARIANTS.md` 条目里的 PR 号与合并提交。没有改任何 FI 条目。
- 仍然开放：R5 与 R6（均为 Tier B，须 Owner 选定、计划与“开始”）；M4（持久优先的用户数据排空）与 SAFE-04（持久熔断）里的持久告警记录；M5（进程接线）；NotSent 的 S2/S3 会在同一个 v6 里再追加；D5 的 O1 至 O6 决策。Q23、FI-055、FI-056、任务 1A.6 与 SAFE-07 的状态都不变。

**2026-11-01 D5 切片 R5：存储的环境与账户绑定：日志记下它属于哪个交易所环境、哪个账户，离线工具据此核对（L-48）**（Owner 于 2026-10-31 对 R5 与 M5 说“开始规划并实现R5以及M5。D0按你推荐的来”，对 PR #220 说“合并”；Tier B；PR #220 于 2026-11-01T05:48Z 合入，合并提交 `3363115`）：

- 内容（L-48 的工具一侧有了处置；交易侧还没有调用方——M5 接线）：`<log>.binding.tip`（70 字节：版本、存储 uuid、环境、账户 uid、绑定时间、key id、HMAC），由存储自己的密钥环签名并以 uuid 绑定到这个存储；`store_binding.hpp` 读与判定（读不了的文件是 `Unreadable`，**不是** “没有绑定”）、`store_binding_writer.hpp` 写（`bind_store()` 写一次、从不改；`ensure_store_binding()`：无帧的存储绑定，有帧的 Testnet 旧存储绑定并标注，有帧的 Production 旧存储拒绝，没有覆盖通道）；离线工具只包含读侧，守卫钉住。`resolve_order()` 在账户检查之后、栅栏等待之前判定一次（操作员声明的环境加交易所对这把密钥报告的账户）：`Match` 或 Testnet 且无绑定才放行，其余四种拒绝（状态 22 至 25，退出码 62 至 65）；证据文件新增 `store_binding` 对象；`--list` 带一行绑定；`DurableAuditSink::frame_count()`。
- 证据：MSVC（`/W4 /WX`）全量 ctest 3338 个登记用例（相对 R4 恰好多 56）：3336 通过（含 1 个既有跳过）、2 个既有禁用、0 失败；GCC-14.2 在本地 WSL2 上 `none` 零警告（12 个测试可执行文件加 `hy_operator_resolve`）、`address` 零报告（6 个）——GCC 与 UBSan 各在新测试里找出一个问题（dangling-else、对空 vector 的 memcpy），已改；变异检查 124 个独特变异 = 119 杀死 + 3 等价 + 2 无法触发，0 无法解释（只有守卫能杀的 7 个）；CI（head `2218f8b`）全部 23 项检查成功（含 `native-build-test` 14 分 52 秒、L1 台账交叉引用、L3 TLA+ 全模型与 CodeQL 的四个分析）；手动 `CI Native Sanitizers`（run 41271758367，只派发一次）全部成功：ASan+UBSan 全量 3347/3347 通过、0 报告；TSan 并发测试 212/212，三个负控都如期报告了注入的数据竞争；ARM64 真实弱内存序硬件 96 个并发用例 ×10 轮通过。
- 与设计文字的差别 / 默认值：设计把 “审计日志与控制面日志互相记录对方的存储身份”（L-50 的根治）也算在 R5 名下；R5 只做了 L-48（环境与账户，只绑审计存储），那一半仍然开放。旧 Production 存储（有帧、无绑定）交易进程拒绝，没有覆盖通道；旧 Testnet 存储首次使用即信任（`BoundLegacyTestnet`）；存储身份被重建会让旧绑定成为 `Unreadable`；证据文件格式名不变（同 R3b-1：还没有真实文件）。
- 给 M5 / R6 的契约与发现：M5 接线时必须传交易所对要拿去交易的那把密钥报告的 uid（不是配置里的值）；守卫要求给第一个包含写侧头文件的位置加钉子和理由；Testnet 的 `/api/v3/account` 是否带 `uid` 仍是开放问题（R6；2026-11-01 已测：带，19 位十进制，见 R6 条目）。
- 同步的文档：设计文档的状态行 / §9 / §10、SPEC 条目的 PR 号与合并提交（并更正 R3b-3 条目里 “根治是 R5” 的说法）、`docs/AUDIT_CLOSURE_LEDGER.md` 的 D5 注记、`docs/NATIVE_ARCHITECTURE.md` 的持久化一行、本附录 D 的 L-46、L-48 与 L-50，以及上面 R4 条目里 “ASan 全量任务在合并时仍在运行” 一句的最终结果（run 41193147565 成功：ASan+UBSan 3291/3291，0 报告）。没有改任何 FI 条目。
- 仍然开放：R6（Tier B，须 Owner 选定、计划与“开始”）；L-50 的根治（两个日志互相记录存储身份）；M4、M5；SAFE-04 里的持久告警与熔断；NotSent 的 S2/S3；D5 的 O1 至 O6 决策。Q23、FI-055、FI-056、任务 1A.6 与 SAFE-07 的状态都不变。

**2026-11-01 D5 切片 R6 第一步：只读 Testnet 探针，量出账户 `uid`、不存在订单的应答与三个读端点**（Owner 于 2026-11-01 同意把 R6 的 Testnet 探测放在 M5a 之前、由他来跑，对 PR #221 说“合并 220 221 222”；Tier A；PR #221 于 2026-11-01T06:11Z 合入，合并提交 `0ef2b4e`）：

- 内容（工具，不碰 `native/`）：`tools/r6_testnet_probe.py` 只发 5 个 GET（`time`、`account`、`order`、`allOrders`、`openOrders`），只连 `testnet.binance.vision`（没有改主机的参数），读与离线工具同一组只读凭据变量 `HENGYUAN_OPERATOR_TESTNET_API_KEY` / `..._SECRET`（环境或 `--env-file`，`.env.example` 只有变量名），HMAC-SHA256 签名；不下单、不撤单、不写文件，不打印密钥、密钥串、签名，`uid` 只打印 “present, N digits”，输出末尾是一个可直接贴回的 JSON 块；传输失败最多重试三次（每次重新签名）并打印异常类名。**我没有也不会用真实凭据运行它**，由 Owner 在本机填 `.env` 运行。
- 实测（Owner 在 Binance Spot Testnet 上用一把只含 `USER_DATA` 权限的 HMAC 只读密钥运行）：`GET /api/v3/account` → HTTP 200，带 `uid`（整数、19 位十进制、非零），`accountType` 为 SPOT、`canTrade` 为真；查一个不存在的订单 → **HTTP 400，`code` -2013，`msg` “Order does not exist.”**，与设计的假设（R2 的 `classify_point_query()`）一致；`order`、`allOrders`（最近一小时、`limit` 1）、`openOrders` 对这把密钥都有应答，后两者 200 且 0 行（还没下过单）。19 位十进制可能超出 int64，代码里账户 uid 一律按完整范围的 uint64 处理（命令行文法、账户读取、绑定文件）。
- 没有量到的：`allOrders` 的读延迟 L（需要在 Testnet 下几张单，Owner 的动作，探针不含）；`-2026`（订单存在过但已归档）的真实表现；真实的 `hy_operator_resolve` 对 Testnet 的一次运行（运行手册一节与崩溃窗口订单的演练，R6 的其余部分）；Production 的 `uid` 与 -2013 表现（只读的 Production 凭据 `HENGYUAN_OPERATOR_LIVE_*` 至今没有用过）。Owner 到 Testnet 的链路慢（往返 1.7 至 3.4 秒），从那台机器量的任何延迟都会有噪声。
- 关闭了的开放问题：上面 R3b-1、R3b-2 与 R5 条目的 “契约与发现” 里 “Testnet 的 `/api/v3/account` 是否带 `uid`，若不带流程会以 `AccountUnverified` 挡住演练” 现已量过——带，不会挡住（那三句各加了一个指向本条目的括号）；设计 §9 里 “`-2013` 的状态是声明的一部分、真实表现由 R6 测量” 的 Testnet 部分也量过。
- 给 M5 的契约与发现：M5 的 Testnet 联调不能用这把只读密钥——它需要另一把能下单的 HMAC 交易密钥（`TRADE`，加上读取与订阅所需的权限）；**不需要 Ed25519**——设计用的是签名订阅 `userDataStream.subscribe.signature`，HMAC 即可（`5.7` 的 P-25），只有 `session.logon` 才只认 Ed25519，而设计明确不引入它；官方文档没有说明签名订阅究竟要哪一项权限，联调时核对。密钥由 Owner 在 Testnet 上自己创建，生成步骤到 M5 联调时再给。（这一句更正 PR #226 里的写法：那里误写成还需要一把登记过公钥的 Ed25519 密钥。）
- 同步的文档：`docs/SPEC_INVARIANTS.md` 的 R6 条目、设计文档的状态行 / §9 / §10 的 R6 行 / Owner 句、`docs/AUDIT_CLOSURE_LEDGER.md` 的 D5 注记，以及本附录 D 的 L-46（“R6 未开始”）。没有改任何 FI 条目与台账状态。
- 仍然开放：R6 的其余部分（运行手册一节、崩溃窗口订单的演练、`-2026`、读延迟 L；Tier B，须 Owner 选定、计划与“开始”）；L-50 的根治；M4、M5；SAFE-04 里的持久告警与熔断；NotSent 的 S2/S3；D5 的 O1 至 O6 决策。Q23、FI-055、FI-056、任务 1A.6 与 SAFE-07 的状态都不变。

**2026-11-02 迁移 M4：路径 ③ 的持久优先：用户数据流排空先落持久帧、再折进 `PositionTruth`（审计 P1-002 的第二条路径）**（Owner 于 2026-11-01 说“合并 220 221 222，开始 M4”，对 PR #224 说“合并 224 225”；Tier B；PR #224 于 2026-11-02T15:02Z 合入，合并提交 `9675b6c`）：

- 内容（路径 ③ 的代码有了持久出口；没有任何生产进程运行它——M5 接线）：`order_durable_path.hpp`（纯函数头，只依赖 `order_lifecycle.hpp`）的规划器 `plan_observation()` / `plan_resolution()` / `state_path()` 全由 `validate_transition()` 推导（它与 `is_terminal()` 因此改成 `constexpr`），给出 Write（可带**一帧** `Ambiguous` 前缀）/ Stale（日志已说过或已更晚）/ Unreachable（写了会破坏回放或自相矛盾）；`DurableShadow` = 日志对这个订单说了什么（状态、`maybe_submitting`、累计成交量高水位）；`OrderFillContext` 每个槽位带影子与发送时的数量 `intended_qty_ticks`，影子**只在持久 ACK 之后移动**，每一处写订单帧的地方（编排器的 7 个帧统一经唯一的 `detail::append_order_frame()`、对账发布者、用户数据发布者）都要移动它，恢复路径在 `apply_recovery()` 里用 `shadow_of_recovered()` 播种；`UserDataDurablePublisher`（热线程独占、零堆分配的定长表，每订单一槽，`kMaxInFlight` 个；较新替换较旧、互相矛盾拒绝后者；队头阻塞）与 `drain_user_data_events(..., durable)`（第 9 个参数）：同一订单的报告合并成一帧，ACK 之后才折叠并写环记录；`ReconcileDurablePublisher::next_acked(..., shadows)` 以影子为准；无法落盘的一律拒绝——按原因计数、环里留一条无成交的痕迹、经 `ReconnectBarrier::on_event_refused()` 通知软屏障（拒绝的事件等同丢失的事件，由 REST 清扫去读真相）；守卫 `test_order_durable_path_guard` 钉住所有写者、影子的移动点与每个写者内部的文本次序（规划 → 追加 → 影子 → 折叠 → 环记录）。
- 证据：MSVC（`/W4 /WX`）全量 ctest 3432 个登记用例（相对 R5 合并时的 3338 恰好多 94）：3430 个运行、全部通过，2 个既有禁用，0 失败；GCC-14.2 在本地 WSL2 上 `none` 零警告 0 失败、`address`（ASan+UBSan）0 失败 0 报告，官方 `wsl_verify.sh thread` 212/212 并发用例通过且三个负控仍如期失败；GCC 专有的两个编译错误（`-Wdangling-else`、ASan 构建下给 `std::vector<int>` 用 initializer-list 赋值的 `-Warray-bounds`）各被 CI 与 ASan 层抓到一个，已改；变异检查 113 个变异体 = 108 杀死 + 5 等价（OR07、OD08、OD11、OD14、OD21，逐个核对；OD11 与 OD14 对全部 12 个状态 × 7 个目标穷举核对过今天不可达），第一轮 101 杀死 / 11 存活 / 1 构建失败，其中 7 个是测试缺口，补测试后全部杀死；CI（head `74eefe7`）九项必需检查全部成功（共 20 项检查，含 `native-build-test` 15 分 31 秒、L1 台账交叉引用、L3 TLA+ 全模型与 CodeQL 的四个分析）；手动 `CI Native Sanitizers`（run 41451980374，在 `fc419bc` 上只派发一次；之后的 head 只多了 master 的纯文档合并，代码树相同）全部成功：ASan+UBSan 全量 3441/3441 通过、0 报告；TSan 并发测试 212/212，三个负控都如期报告了注入的数据竞争；ARM64 真实弱内存序硬件 96 个并发用例 ×10 轮通过。
- 与设计草图的差别 / 默认值（设计 §6.4 有 8 条）：① **对账发布者也以影子为准**——超出批准的 5 行计划，但没有它 M4 本身会写出非法帧：两条路径观察同一个订单，迟到的旧 REST 答案（`PartialFill`）落在 WS 已推到 `Filled` 的日志后面就是整本日志 `Corrupt`；有影子的订单：Stale 不写帧、事件照常应用，Unreachable 不写帧、计数、事件照常应用，影子精确为 `Ambiguous` 时不再补多余的 `OrderAmbiguous`；② 规划器的前缀是 0 或 1 帧，不是草图的 0 至 2 帧；③ **写者侧对每一帧都检查成交量，比恢复扫描严**（L-51）；④ 拒绝不是只计数，还通知软屏障；⑤ `SpscRing` 没有窥视接口，所以排空把事件先弹进发布者自己的定长表，合并规则由规划器决定；⑥ **编排器未接发布者时仍是旧的内存优先，不像对账环那样失败关闭**（取舍：现有 7 个以上编排器测试靠“只接 WS 环”测屏障联动，生产里没有任何地方构造带 WS 环的上下文；用守卫钉成“不可能无意发生”）；⑦ `validate_transition()` 与 `is_terminal()` 改 `constexpr`；⑧ 没有新的跨线程状态，因此没有新的 TSan 负控。持久模式下环里的记录就是落盘的帧（带累计成交量）；旧路径仍写增量记录，字节不变。
- 给 M5 与后续的契约和发现：M5 接线必须同时给上下文接 `user_data_events` 与 `user_data_durable`（守卫钉住，今天空转），发布者必须比每次排空调用都长寿，新增的订单帧写者必须走统一入口（影子漏更新一处就是不变量破洞）；R4 的契约保持：迟到成交告警的钩子仍在循环顶部、屏障旧代次过滤之前；对账路径的 Unreachable “照常应用” 意味着内存可以领先日志（日志落后但合法，重启后订单按日志里的旧状态恢复并再次对账），两个终态矛盾的来源目前只有计数、没有熔断（SAFE-04 的范围）；同步 fsync 进入 WS 排空路径的时延没有测量（P1-002 的 `budget` 段仍缺）。登记两条新的缺口：L-51（恢复扫描对状态转移帧不检查成交量）与 L-52（`CancelRequested` 之后的部分成交在日志里无法表示）。
- 同步的文档：设计文档的基线段 / §1 / §6.4 标题 / §7 的 M4 行 / §10 三行（**更正：原写 “合并后 P1-002 可由 PARTIAL 转 CLOSED”，实际没有转**——`runtime` 与 `budget` 两段仍缺）、SPEC 条目的 PR 号与合并提交（并更正它引用的测试例数 31 → 34）、`docs/AUDIT_CLOSURE_LEDGER.md` 的 P1-002（`code` 段由 MISSING 改为 PRESENT，这是一个判断，写在台账的备注里）与 FI-031 的备注、本附录 D 的 L-47、L-51 与 L-52，以及 SAFE-03 / P1-002 在正文里的几处 “路径 ③ 仍无持久出口” 的说法。没有改任何 FI 条目的状态与结果。
- 仍然开放：M5（进程接线：创建会话、`SweepJob` 与 `SweepPump`、账户刷新器、真实的 `StartupRecovery`、listenKey 整套的退役与 Owner 的 Testnet 联调；Owner 已定顺序 M5a → M5b）；L-50 的根治（排在 M5b 之后）；R6 的其余部分；SAFE-04 里的持久告警与熔断；NotSent 的 S2/S3；D5 的 O1 至 O6 决策。Q23、FI-055、FI-056、任务 1A.6 与 SAFE-07 的状态都不变。

**2026-11-05 迁移 M5a：账户刷新通道、真实取账户端口与私网流流水线（M5 的前一半：接线；审计 P1-002、任务 1A.4）**（Owner 于 2026-11-03 说“开始 M5a”，对 PR #228 与 #229 于 2026-11-05 说“合并 228 229，然后继续自主推进”；Tier B；PR #228 于 2026-11-05T11:15Z 合入，合并提交 `2777c27`；PR #229 于 2026-11-05T11:32Z 合入，合并提交 `bdbd96b`）：

- 内容（部件接成了一个组合根；**没有任何生产进程创建它**——M5b 的线束迁移）：#228 的 `account_refresh.hpp`（`AccountRefresher` 在对账线程取账户、`AccountHolder` 在热线程持有，之间一条 `SpscRing<AccountUpdate, 4>`；更新带清扫纪元）、`SweepJob::before_marker()` / `SweepAccountStep`（`poll_once()` 在最后一个回答之后、标记之前每个纪元取一次）、`SweepAccountProbe` 由 `fresh_since(时刻)` 改为 `refreshed_by(纪元)`、`tally_recovered_orders_by_shadow()`（热线程版的未确认计数）；#229 的账户 `uid` 重载（`parse_account_response()` / `fetch_account(out, uid)`）、`rest_account_fetcher.hpp`（`RestAccountFetcher`：`PrivateRestError` → `NotSent` / `Failed`，异常不出端口；`fetch_exchange_account_uid()` 给存储绑定的启动读取）、`private_stream_pipeline.hpp`（`PrivateStreamPipeline<Session>`：热 / 对账两个节拍、`observe_recovery()` 是 StartupRecovery 等的全部事实被读取的唯一地方、`bind_store()` 是 `ensure_store_binding()` 的第一个生产调用方、`make_context()`）、`drain_hot_inputs()`（从 `orchestrate_submit()` 顶部原样抽出，下单周期与热节拍共用）、七处 “尚无生产接线” 的守卫钉子改成 “只有流水线”
- 证据：#228——MSVC（`/W4 /WX`）全量 ctest 3485 个登记用例（3482 通过、2 个既有禁用、1 个既有跳过、0 失败），WSL2 GCC-14 `none` 23 个目标 781 例 / `address` 19 个目标 580 例全绿，官方 `thread` 214/214 且三个负控照常失败；变异检查 56 个 = 54 杀死 + 2 等价（AR06、AR13），第一轮 5 个存活里 3 个是测试缺口（补测试后杀死）；CI 九项必需检查全绿，手动 Sanitizer（run 41637276635）ASan+UBSan 3494/3494、TSan 214/214、ARM64 98/98。#229——MSVC 全量 ctest 3525 个登记用例（3522 通过、2 个既有禁用、1 个既有跳过、0 失败），WSL2 `none` 20 个目标 758 例 / `address` 17 个目标 592 例，官方 `thread` 216/216（含新的两线程流水线测试）；变异检查 REST 一侧 33 个 = 32 杀死 + 1 等价（RU03）、流水线 40 个 = 37 杀死 + 3 等价（PL08、PL13、PL14）；CI 九项必需检查全绿，手动 Sanitizer（run 41841990876）ASan+UBSan 3542/3542、TSan 216/216、ARM64 100/100。GCC 专有问题与上次一样只在 WSL2 / CI 层才看得见（本片无）；gtest 的 “发现” 步骤在负载下偶发 5 秒超时（构建环境的已知抖动），重试即过
- 与设计草图的差别 / 默认值：① **“被这次清扫刷新过” 是纪元标签，不是时钟读数**——推翻了 Owner 此前 “按推荐” 的 “戳 = 取数开始时刻、必须晚于清扫请求” 的判据（周期刷新可能落在请求之后、清扫最后一个回答之前，其间发生的成交就在清扫里、不在那份账户里；毫秒时钟下同一毫秒的两件事也无法区分），所以清扫的账户步骤在 `poll_once()` 里每个纪元都取一次、带纪元，周期更新（纪元 0）永远不算数，这也改变了 M3b 的 `SweepAccountProbe` 签名；② **`unconfirmed` 由热线程用在途注册表加持久影子直接数，不是对账线程发布的原子计数**——偏离了 Owner 的 “按推荐”，因为注册表是热线程独占的普通内存，原函数两线程里无人能安全地调；③ **`drain_hot_inputs()` 的抽取**（热节拍需要与下单周期完全相同的排空次序）；④ **存储绑定的门是 `account_fresh`，不是 `KillSwitch`，也不是新的 `DegradedReason`**——绑定是启动前提而不是运行中的事件；⑤ **取账户端口只能跑在持有凭据的线程上**（见下一条）；⑥ 原计划的 a-2a / a-2b 两个 PR 合成了一个：工作流只对以 master 为目标的 PR 运行，叠起来的分支没有 CI
- 给 M5b 与后续的契约和发现：**F11 + 限流追踪器的线程归属**——`fetch_account()` 要签名、要从追踪器预留权重，`BoundHmacCredentials` 在别的线程上签名失败、追踪器 “别的线程不得触碰”；今天的真实线束是一个循环线程（热半部与对账半部在同一处 tick），M5b 沿用它；真正独立的对账线程需要 “在它自己身上绑定的凭据 + 两线程共享的限流源”，登记为 L-53（设计分叉，未取）；用错线程的行为是失败关闭（签名被拒 ⇒ `NotSent` ⇒ 屏障停在 `Sweeping`），有测试。M5b 接线必须：先 `fetch_exchange_account_uid()` 取交易所对交易密钥报告的 uid、再 `bind_store()`、再 `set_exchange_info_loaded(true)`；`PipelineParts` 的所有引用都要比流水线长寿；会话工厂的 `Deps::ring` 必须是传给流水线的那个用户数据环；`orchestrate_submit()` 用 `make_context()` 的拷贝填订单字段；被拒绝的绑定让进程永远不就绪，由线束停进程；每次清扫多一个权重 20 的 `GET /api/v3/account`（对账车道）
- 同步的文档：设计文档 §5.5 / §5.6（实现时才暴露的偏离与发现）与 §7 的 M5 行 / §10、SPEC 的三条条目（账户刷新、真实取账户端口与账户 uid、私网流流水线）及其 PR 号与合并提交、`docs/NATIVE_ARCHITECTURE.md` 的两处、`docs/AUDIT_CLOSURE_LEDGER.md` 的备注行（P1-002 与各 FI 条目的状态与结果不变）、本附录 D 的 L-53。没有改任何 FI 条目的状态与结果；P1-002 仍为 PARTIAL（`runtime` 与 `budget` 两段仍缺：没有进程运行这些路径）。
- 仍然开放：**M5b**（线束迁移：`live_submit_preflight_harness` 与 `live_submit_reconcile_harness_demo` 改用流水线、listenKey 整套的退役、Owner 的 Testnet 联调——Tier B，须计划与“开始”）；L-53；L-50 的根治（排在 M5b 之后）；R6 的其余部分（读延迟 L 未测）；SAFE-04 里的持久告警与熔断；NotSent 的 S2/S3；D5 的 O1 至 O6 决策。Q23、FI-055、FI-056、任务 1A.6 与 SAFE-07 的状态都不变。

**2026-11-05 迁移 M5b-1：预检线束迁到私网流流水线（M5 后一半的第一片：第一个创建流水线的进程；审计 P1-002、任务 1A.4）**（Owner 于 2026-11-05 说“开始 M5b，按推荐”，对 PR #231 于 2026-11-06 说“合并”；Tier B；PR #231 于 2026-11-06T11:33Z 合入，合并提交 `dd333c3`）：

- 内容（**线束没有对交易所运行过，也不由 AI 会话运行；联调是 Owner 的**）：`live_submit_preflight_harness.cpp` 由 listenKey 加合成就绪改为 `PrivateStreamPipeline<BinanceWsApiUserDataSession>`——一个循环线程；启动次序是时钟同步 → exchangeInfo → 注册表 → 交易所报告的账户 uid → 会话工厂（从同一个加载器、同一个线程上再绑一份凭据）与流水线 → `bind_store()`（被拒绝则不启动）→ `set_exchange_info_loaded(true)` → 公共行情与 io 线程 → 循环（每圈 `hot_tick` 再 `reconcile_tick`）；启动探针（屏障 Reconciled、恢复 Ready、深度在跟踪、行情有效的第一刻，线束自己对订单路径问一次，最多三次）；联调报告（状态变化逐行、一代结束一行、退出时各部件计数与最后一行 `joint-run criteria`；账户 uid 只打印位数）；日志不缓冲。新的纯逻辑头文件 `preflight_probe.hpp`：带溢出检查的数量取整 `preflight_quantity_ticks()`、`plan_preflight_probe()`、`fill_preflight_order()`（把确认重置为默认、安装给定的 mock 端口）。Owner 的联调手册 `docs/PRIVATE_STREAM_JOINT_RUN.md`；账本的十一个条目随之改写（见下）
- 证据：MSVC（`/W4 /WX`）全量 ctest 3554 个登记用例（3551 通过、2 个既有禁用、1 个既有跳过、0 失败），WSL2 GCC-14 `none` / `address` 各 11 个受影响目标 239 例全绿且线束两层下编译通过（官方 `thread` 层没有跑：不改任何并发代码）；变异检查 52 个 = 52 杀死（`preflight_probe.hpp` 38、线束源码 10 由守卫杀死、流水线上下文接线 4）；第一轮存活的 H10（线束自己 `poll_once()`）补守卫断言后杀死，`E01`（上下文丢掉限流追踪器）只有本片的端到端测试能杀死——M5a 接线测试原先漏掉的一处；CI 九项必需检查全绿，手动 Sanitizer（run 42039126107）三个作业成功（ASan+UBSan 全量 3562 个用例 0 失败、2 个按设计禁用；TSan 并发测试 216/216 与负控；ARM64 Release 100/100），同一个头 `adda64b`。**对 Testnet 的证据是 Owner 的联调，还没有**
- 与计划的差别 / 默认值：① **订单进上下文的那一段抽成了纯逻辑头文件**（原来内联在 `main()` 里，没有任何测试够得着，取整没有溢出检查）；② **启动探针**是计划里没有的行为（1h 的策略很少翻转，默认 60 秒的运行大概率一次也不探，也就什么都不证明）；③ **工厂要自己的凭据绑定**——REST 客户端拥有第一份，线束从同一个仍受保护的加载器在同一线程上再绑一份，同一个密钥在进程里有两份锁定的拷贝；④ **日志不缓冲**（一个半路死掉的运行不能把已经打印的行带走）；⑤ 同一个 PR 里修了被动到的测试的全局陷阱计数器（洗牌重复下的隔离）
- 给后续的契约和发现：**`closure_ledger_check.py` 是 “第一个运行这些库的进程” 的绊线**——账本里 P1-002 与 FI-001/002/003/004/009/011/020/022/031/043 带 `absent:native/src/*.cpp#StartupRecovery|SweepJob`，线束一提到就触发（它不在 CI 里，代码 PR 会悄悄弄断它）；处理是状态、结果、门禁结论一律不变（没有运行日志、没有强杀重启、没有对真实端点的验证，`runtime` 段仍缺），还有别的 “尚未” 断言的条目删去这一条，只剩它一条的（FI-004、FI-022、FI-031）改成 `open:` 钉住线束的存储是临时存储；`test_operator_resolution_guard` 现在把线束钉成 `bind_store()` 的唯一调用方（uid 只能来自交易所）；`test_submit_readiness_guard` 新增两个守卫（哪些生产文件可以提到 `ctx.confirmation` / `ctx.submit_port`、线束只经流水线的两个节拍移动私网流）；gtest 的 “发现” 步骤在并行负载下会**静默地**只登记一个目标的一部分测试（5 个目标，`ctest` 报 100% 通过而总数少了一百多个），全量 ctest 之前要用 `--gtest_list_tests` 逐目标核对登记数；每个探针在确认门之前往临时存储写一帧 Intent（Gate 10b，真实的持久路径）
- 同步的文档：设计 §5.7 与 M5b-1 / M5b-2 两行、SPEC 条目 “预检线束迁到私网流流水线”、`docs/NATIVE_ARCHITECTURE.md`、`docs/PRIVATE_STREAM_JOINT_RUN.md`、`docs/AUDIT_CLOSURE_LEDGER.md` 的十一个条目与日期备注、本附录。没有改任何 FI 条目的状态与结果
- 仍然开放：**Owner 的 Testnet 联调**（两个未验证项会直接出现在日志里：L-39 从未登录的连接上的 `session.subscriptions`，与签名订阅所需的权限）；**M5b-2**（listenKey 整套的退役与 H6 演示的删除，建议联调通过之后再合）；L-53；L-50 的根治（排在 M5b 之后）；R6 的其余部分（读延迟 L 未测）；SAFE-04 里的持久告警与熔断；NotSent 的 S2/S3；D5 的 O1 至 O6 决策。Q23、FI-055、FI-056、任务 1A.6 与 SAFE-07 的状态都不变。

**2026-11-07 迁移 M5b-1 的 Testnet 联调通过；联调里发现并修了两个问题：账户资产范围（PR #233）与预检探针的定量（PR #234）**（Owner 于 2026-11-06 对 #233 的计划说“开始”，于 2026-11-07 说“合并 233”与“合并 234”；#233 为 Tier B，于 2026-11-07 合入，合并提交 `657a072`；#234 为 Tier A，于 2026-11-07 合入，合并提交 `7b221ca`）：

- 内容（**联调是 Owner 的：他在自己的 Windows 机器上用自己的 Testnet HMAC 密钥运行预检线束；AI 会话不运行线束、不读 `.env`，下面的事实来自他贴回的 `joint_run.log`、探针脚本的输出和截图**）：四次尝试。① 2026-11-06：`failed to load .env (status=6)`——`.env` 里是 R6 探针的 OPERATOR 变量名，线束只认 `HENGYUAN_BINANCE_TESTNET_API_KEY` / `_SECRET`，载入器整份文件拒绝任何其他名字（另：这台 Windows 机器上 vcpkg 的 OpenSSL 默认 CA 目录不存在，每次握手失败关闭，同一个 PowerShell 窗口里把 `SSL_CERT_FILE` 指向 Git for Windows 的 `ca-bundle.crt` 即可；这一条是预先查出来的，没有成为一次失败）。② 2026-11-06：`could not read the account uid ... PrivateRestError=MalformedResponse`——Testnet 账户的 `GET /api/v3/account` 列出 517 个余额、全部非零，还有多字节的名字；快照最多 32 个资产、名字至多 11 个可见 ASCII 字节，而 L4 规范 §4.3 要求“每个非零资产都必须表示，否则整次读取失败”（账户刷新读的是同一份答复，屏障也永远对不了账）→ **PR #233**：`AccountAssetScope` 与 `AccountParseReport`，调用方声明自己需要的资产（线束声明 BTC 与 USDT，下单前的检查读的恰好就是它们），范围外的条目只计数、不转换、不查名字、不占槽，每个条目的形状照旧整体判定，未声明则默认合同不变（规范 §4.3.1）。③ 2026-11-07（#233 合入后）：第一次完整跑通，四个判据三个满足，三次启动探针都停在 `gate=PreTradeFailed`——探针的数量是 LOT_SIZE 的最小单位 0.00001 BTC，价格 75 920.32 上是 0.76 USDT，而 BTCUSDT 的 `NOTIONAL.minNotional` 是 5.0 USDT（公开的 `exchangeInfo`）；测试夹具的规则带着 0.00001 USDT 的最小名义金额，所以没有测试看到过；日志只写了门的名字，具体的裁决无从直接核实 → **PR #234**：`preflight_quantity_ticks(rules, price_ticks)` 按最小名义金额定量（与 `validate_pre_trade()` 同一套带检查的算术，加倍加二分，最多约 124 次求值）、`pre_trade_check_name()`、线束在 `PreTradeFailed` 时打印 `reason=`、启动时打印一行 `Symbol rules`。④ 2026-11-07（用 #234 的分支编出的线束，随后合入）：`joint-run criteria` 四项全 yes；第 ③ 次的原因因此被反证：账户与链都没变，只有数量变了，探针就走到了确认门，所以上一次拒绝它的就是最小名义金额。
- 结果（第 ④ 次，约 150 秒，密钥带 USER_DATA 与 USER_STREAM 权限）：账户读取 `entries=517 represented=2 zero_in_scope=0 out_of_scope=515`，uid 19 位；存储绑定 `BoundNew`；签名订阅 `subscribe_status=200`、`verify_status=200`、`subscriptions_listed=1`；屏障 Down → Sweeping → Reconciled，清扫 1 次开始 1 次完成、0 个超时，账户 25 次送达（26 次尝试中 1 次 `TlsHandshake` 失败，被刷新器吸收），恢复 `Ready`，令牌签发 1 次；公共行情：深度 1 次快照、应用 1116 个事件、0 次重同步，K 线回填 52 根；启动探针第一次就停在 `OperatorNotConfirmed`（`OPEN BUY price=7602001 qty=7`，76 020.01，7 个单位 = 0.00007 BTC = 5.3214 USDT，6 个单位是 4.5612）；`Symbol rules` 一行与公开的 `exchangeInfo` 逐项一致。**L-39 的答案**：Testnet 在一个从未 `session.logon` 的会话上回答 `session.subscriptions`，列表恰好是刚确认的那一个订阅，“恰好一个”的严格判定通过——**保留这一步，不放宽、不移除**。**签名订阅的权限**：带 USER_DATA 与 USER_STREAM 的密钥被接受，只有 USER_DATA 的密钥没有试过（官方文档说这个方法需要 USER_STREAM），所以手册按 “USER_DATA + USER_STREAM，不要 TRADE” 写。
- 噪声（不是缺陷）：账户 REST 的 `TlsHandshake` 失败两次运行都是 1 / 26；一次周期性时钟重同步失败（`WARN: periodic clock resync failed, retrying sooner`，线束不打印错误名，10 秒后重试）；单线程循环里的 REST 调用是同步的、Owner 的线路上每次约 2 秒，所以状态行里 `supervisor=Connecting verified=yes` 的显示滞后（L-53 的现象）。这台机器到 Testnet 的线路不稳，生产在东京节点。
- 联调**没有**证明的：真实订单与成交的形状（清扫查询的是空集，没有订单）、重连与断网（运行没有经历）、几分钟以上的运行、强杀重启、生产环境、只有 USER_DATA 的密钥能否订阅。本文与账本里 “没有对交易所运行过” 的说法，对预检线束自此应读作 “只对 Testnet 运行过一次完整的启动”。
- 与计划的差别 / 默认值：① 联调不是一次通过而是四次，两个问题都出在 “第一次用真实数据” 的地方（账户的形状、探针的定量），都不在流水线本身；② #233 是对 L4 规范 §4.3 的仲裁（Tier B）：不加大容量（517 个资产会破坏审计定下的快照体积预算、每次账户刷新都要复制），改为显式声明范围，默认合同不动；③ #234 没有改单参数的 `preflight_quantity_ticks(rules)`：它把下界取整到 “步长的倍数”，而门（以及交易所的公式）把网格锚在 `min_qty` 上，两者只在 `min_qty` 不是步长整数倍时分歧，没有已知的 Binance 品种如此（BTCUSDT 是 1 比 1），头文件注释写明了这个假设。
- 给后续的契约和发现：① **测试夹具的规则要取自真实交易所的过滤器**：夹具里 0.00001 USDT 的最小名义金额让一个必然被拒的探针通过了每个测试；端到端夹具现在可选 Testnet 的真实 BTCUSDT 规则与联调的盘口。② **日志必须写出被拒的原因**：门的名字不够，审计环随进程消失；现在 `PreTradeFailed` 打印裁决名，启动时打印 `Symbol rules`。③ 本附录 R6 条目里 “M5 的 Testnet 联调不能用这把只读密钥——它需要另一把能下单的 HMAC 交易密钥（`TRADE`，加上读取与订阅所需的权限）” 与 “官方文档没有说明签名订阅究竟要哪一项权限” 都**不对**：联调进程不下单，带 USER_DATA 与 USER_STREAM 的密钥就走通了（线束的提交端口是 mock、确认永不绑定，给 `TRADE` 只多一分风险）；官方文档说得明白，签名订阅 `userDataStream.subscribe.signature` 是 USER_STREAM 方法（2026-11-06 核对）。④ Windows 的两个坑（两套变量名、`SSL_CERT_FILE`）已写进手册。⑤ `spec_xref_check.py` 登记 SPEC 条目里每一个反引号括起来的标识符形状的词：限定名（`类::成员`）、不带括号的函数名和测试里的宏要不加反引号写。
- 同步的文档：SPEC 的 “账户快照的资产范围” 与 “预检探针按交易所的最小名义金额定量” 两条（PR 号、合并提交与联调结果）、设计 §3（L-39）、§5.7、§7 的 M5b-1 / M5b-2 两行、手册 `docs/PRIVATE_STREAM_JOINT_RUN.md`（证明什么、密钥权限、两套变量名、Windows 的 CA 包、失败表、首次联调记录）、`docs/AUDIT_CLOSURE_LEDGER.md` 的一条日期备注与 FI-033、FI-057 的备注、本附录的 L-39 与完成记录 ⑪ / ⑫、状态行。没有改任何 FI 条目的状态与结果：FI-057 仍为 PARTIAL（`CAPABILITY_UNSUPPORTED` 分类与私网流降级状态仍不存在，生产端点没有证据）。
- 仍然开放：**M5b-2**（listenKey 整套的退役与 H6 演示的删除；联调已通过，Tier B，须计划与“开始”，合并须 Owner 的“合并”）；线束的启动诊断（`.env` 的解析状态与行号、`sync_clock()` / `fetch_exchange_info()` 失败的 REST 错误名、信任库检查——一个 Tier A）；L-53；L-50 的根治（排在 M5b 之后）；R6 的其余部分（读延迟 L 未测）；SAFE-04 里的持久告警与熔断；NotSent 的 S2/S3；D5 的 O1 至 O6 决策。Q23、FI-055、FI-056、任务 1A.6 与 SAFE-07 的状态都不变。

**2026-11-07 迁移 M5b-2：listenKey 整套的退役（审计 P1-002、任务 1A.4）**（Owner 于 2026-11-05 说“开始 M5b，按推荐”、于 2026-11-07 说“开始 M5b-2”，对 PR #236 于 2026-11-07 说“合并 236”；Tier B；PR #236 于 2026-11-07 合入，合并提交 `5f860a9`）：

- 内容（**删除，没有新的行为**；交易所已于 2026-02-20 撤掉 REST 的 listenKey 三个端点与 WS API 的 `userDataStream.start / ping / stop`，旧栈只剩在回环测试里“通过”的死代码）：删四个头——listenKey 发布者、续期调度器、listenKey 的 WebSocket 会话、旧监督器——和各自的测试；`binance_private_rest.hpp` 里创建 / 续期 / 关闭 listenKey 三个调用、响应解析、两个常量和它们共用的调用助手；H6 演示 `live_submit_real_credentials_demo.cpp`；`live_submit_reconcile_harness_demo` 里真实的 listenKey 会话、io 线程、TLS 上下文与用户数据排空（剩一个无网络的对账循环：mock 查询口，每个节拍一次 `poll_once()` 与一次 `drain_reconcile_events()`）；`test_user_data_ws_concurrency` 的发布者一半与 `test_ws_parser_allocation` 的旧解析器一半；`test_binance_private_rest.cpp` 里 listenKey 的整套套件。共用的 `UserDataWsEvent` 与事件环、`map_binance_order_status` 保留（WS API 会话与编解码器在用）；`UserDataEventKind::ListenKeyExpired = 3` 作为**保留枚举值**留下（数值不动，后面的种类不挪号，生产里没有任何东西产生或消费它）；`PrivateRestEndpoint` 不动（listenKey 的三个调用走显式权重，本来就没有端点种类；显式权重这条路由操作员工具的两个原始读继续使用和测试）；重连屏障对 “世代 0 = 未盖章，总是合并” 的规则不动
- 守卫：新增 `test_listenkey_retirement_guard.cpp`（8 例）——生产树（`include/` 与 `src/`）按两个视图扫描：代码视图（去注释、字面量内容置空）与字面量视图（去注释、字面量保留）；被退役的文件不存在；代码里没有带 listenKey / listen_key 的标识符（任何大小写）、没有旧会话 / 监督器 / 解析器及其配置类型的名字、没有对被退役头的 include；字面量里没有 `/api/v3/userDataStream`、`userDataStream.start / ping / stop`、`listenKey`（活着的 `userDataStream.subscribe.signature` 与 `unsubscribe` 不被匹配）；唯一的幸存者是保留枚举值，在 `binance_user_data_event.hpp` 里恰好一次；扫描器自带负控。`test_submit_readiness_guard.cpp` 的用户数据排空表只剩编排器一行，新增 NoUserDataDrainWithoutABarrierAnAlarmAndADurablePublisherIsLeft 与它的负控（“演示例外”不再存在）；`test_rest_freeze_guard.cpp`、`test_reconcile_durable_guard.cpp` 各去掉被删文件的一行（对账演示的排空调用数 2 → 1）；`test_barrier_sweep_guard.cpp` 里 `poll_once()` 调用者的金丝雀 5 → 3
- 证据：MSVC（`/W4 /WX`）全树零警告，全量 ctest 3541 例全绿（登记 3543，2 个既有禁用、1 个既有跳过）；WSL2 连续两次建不出虚拟机（HCS `0x800705aa`），按 `CLAUDE.md` 的规则改在 tokyo-vps（GCC-14，`-Werror`）上验证同一份工作树：`none` 层 15 个目标 427 例加两个线束的编译、`address` 层（ASan+UBSan）15 个目标 427 例、官方 `wsl_verify.sh thread` 并发清单 227/227 且三个负控照样各报出一次数据竞争；变异检查 66 个 = 63 杀死 + 3 个按设计应当存活的对照（注释里的提及、活着的方法名字面量、活着的会话类名），金丝雀被语义测试杀死；CI 所有必需检查全绿，手动 Sanitizer（run 42352434624，头 `bd0cd1f`）三个作业成功（ASan+UBSan 全量 3552/3552，另 2 个按设计禁用；TSan 并发测试 215/215 与三个负控；ARM64 Release 99/99）
- 与计划的差别 / 默认值：① 计划的非目标之外多改了两处文字——`CLAUDE.md` “Current honest state” 里 “两个冷启动线束” 一句（含已删的 H6 演示）和 `ci-native-sanitizers.yml` 里一行已过期的注释；PR 正文把它们列为 “需要你看的” 第一条，Owner 没有否决；② 设计 §7 原写 “REST listenKey 调用与端点种类” 都要删，但这三个调用本来就没有端点种类（显式权重），所以 `PrivateRestEndpoint` 不动；③ 变异前按分析补强了三处守卫（标识符左右词边界各一个负控、两个视图的接线断言、排空表的判断函数与它的负控），补强前的版本没有跑过变异；④ 对账演示没有删，只是去掉了它的网络部分（它不再有独特的用途，只因 `test_reconcile_durable_guard` 钉着它的排空调用而留着——删不删是另一个决定）
- 给后续的契约和发现：① **删调用方时要找出所有带下限或计数的守卫**：全量 ctest 才暴露了 `test_barrier_sweep_guard` 里 “`poll_once()` 的调用者至少 5 个” 的金丝雀（它防的是扫描器失明，删掉两个调用者后只剩 3 个）；只跑相关目标看不到它。② **重连屏障的 “世代 0 总是合并” 现在没有生产者**（旧会话是唯一产生未盖章事件的来源），它是一个潜在的失败开放口——要不要收紧成失败关闭（未盖章 = 拒绝）是另一个决定，没有在这一片里做。③ `ListenKeyExpired = 3` 是保留的数值；回收它需要另议（后面的种类号不动）。④ 退役守卫读的是源码树（`HY_NATIVE_SOURCE_DIR`），所以它的变异检查对生产文件的变异体不需要重新编译，只要重跑守卫的可执行文件；守卫自己的扫描器应当有 “必须存活” 的对照变异体。⑤ 工具：WSL2 的虚拟机连续两次建不出来时 tokyo-vps 完全够用，但经 `tar` 上传的文件保留本机的修改时间，**早于 VPS 上旧目标文件的源文件会让构建复用旧二进制**——ASan 层把守卫测试读成 12 例而不是 13 例才发现；要对照测试数，上传后 `touch`
- 同步的文档：SPEC 的 “listenKey 整套的退役” 条目、`docs/AUDIT_CLOSURE_LEDGER.md`（P0-001 与 FI-043 的 `open:` 钉子、三处旧叙述）、`docs/NATIVE_ARCHITECTURE.md`、`docs/BINANCE_PRIVATE_REST_L4_SPEC.md` 的文件头、`CLAUDE.md` 一句、设计 §7 的 M5b-2 行与基线段、本附录的状态行与完成记录 ⑬。没有改任何 FI 条目的状态与结果
- 仍然开放：对账演示的去留；重连屏障世代 0 的收紧；线束的启动诊断（`.env` 的解析状态与行号、`sync_clock()` / `fetch_exchange_info()` 失败的 REST 错误名、信任库检查——一个 Tier A）；L-53；L-50 的根治；R6 的其余部分（读延迟 L 未测）；SAFE-04 里的持久告警与熔断；NotSent 的 S2/S3；D5 的 O1 至 O6 决策；联调没有证明的东西（真实订单与成交的形状、重连与断网、几分钟以上的运行、强杀重启、生产环境、只有 USER_DATA 的密钥能否订阅）。Q23、FI-055、FI-056、任务 1A.6 与 SAFE-07 的状态都不变。

**2026-11-09 四模型全仓只读审计的分诊与第一批修复**（Owner 于 2026-11-09 交来四份审计报告并说“根据这四份审计报告来修复问题和调整代码以及其他内容，看看路书是否有调整的必要”；基点 `a61d100`；Tier A 直接修，Tier B 只给计划；Tier A 的 PR 是 #238，合并提交 `288dedf`）：

- 输入与方法：四份报告共 43 条发现（A 12、B 12、C 5、D 14）。报告是未经核实的主张：主线会话逐条对照 `a61d100` 的代码重读、复现或证伪，逐条裁定在 `docs/AUDIT_2026_11_09_TRIAGE.md`。结果：**没有一条 P0 成立**——报告 D 的 P0（F-D-001）引用了仓库里不存在的函数、成员与工作流文件，整条作废，D 的 `.gitattributes` 与脚本编码两条的前提也与仓库不符；七条被评为 P1 的发现里：一条属实且比报告写的更严重（POST 回报，见下），四条重评为 P2（walk-forward 的重叠折、同状态成交增长、清扫的账户步骤、录制器 seal），两条是 Owner 已知的策略取舍（Sanitizer 是否必需、自动 revert 受规则集阻碍）；其余多数属实但级别下调。报告 C 实际由 GPT-6 Astra（High）产出，文件名沿用了旧的模型名。可靠性次序（以本次核实为据）：C ≈ B > A > D。
- 已修（Tier A，PR #238，每个发现一个提交，每个修复有新测试并经变异检查）：最小名义金额改用向下取整比较（F-A-001）；`RiskGate` 的 Armed 下“减仓”须不超过持仓（F-A-007、F-C-003）；模拟成交的金额溢出整笔拒绝（F-A-006）；EMA/RSI 窗口超过计数器宽度时 `init()` 拒绝（F-A-008）；十进制刻度的域检查提前（F-A-011）；klines 时间戳域（F-B-006）；Windows 日志存储的读循环与 `SetFilePointerEx`（F-B-008、F-B-009）；py_core 的 walk-forward 拼接前拒绝重叠折（F-A-004）、回测的有限值校验（F-A-005）、两个字面量算子（F-A-010）；TLA+ 的恒真谓词（F-C-005）；维保任务时限的参数化（F-D-005）；两个脚本进 CI（F-D-006，新作业 `repo-consistency`，被 `spec: gate` 无条件要求）；守卫共用一个认原始字符串的源码扫描器（F-B-001、F-B-010、F-D-007，独立的 PR #240）；README、`CLAUDE.md`、`NATIVE_ARCHITECTURE.md` 里“从未用过真实凭据 / 没有进程创建流水线 / listenKey 调用”的过时说法（F-C-004、F-D-010）；`position_truth.hpp` 与 `ExportOutboxRing::try_push` 两处注释（只改注释）。
- **核实中新发现、四份报告都没写到的一条（L-54）**：`parse_submit_order_response()` 接受 `map_binance_order_status()` 的全部八种状态，`orchestrate_submit()` 把它原样写成持久帧；`EXPIRED_IN_MATCH`、`CANCELED`、`PENDING_CANCEL` 会变成 `validate_transition()` 不允许的 `Submitting → 终态` 帧，下次启动恢复判整份日志 Corrupt。真实交易所在默认配置下不应回这些，所以不是今天会发生的事；但它是首个真实 `SubmitPort` 调用者出现之前必须关闭的缺口，与报告 A 的 F-A-012（超量成交、`FILLED` 配零成交）同一个修法。
- 排队（Tier B，各给了不超过 5 行的计划，等 Owner 说“开始”）：TB-1 POST 回报校验（L-54，**须在任何真实 `SubmitPort` 调用者之前**）；TB-2 清扫的同状态成交增长（L-55）；TB-3 清扫账户步骤的失效（L-56）；TB-4 录制器 seal 失败的原子性（L-57）；TB-5 `SymbolRules` 过滤器保真度（L-58，格点语义须 Owner 先定）。
- 需要 Owner 决定的（见 triage 文档 §3）：EMA 中段 NaN 的规格语义（L-59）；每次追加后擦除密钥栈副本（L-60）；`ExportOutboxRing` 满环是围栏还是尽力而为（L-61）；供应链固定（L-64）；Sanitizer 是否列为必需检查。
- 对路书的调整：本条；附录 D 新增 L-54 至 L-65 共 12 行（只登记仍开放的缺口，已修的不登记）；`0.1` 的“现货实盘闭环”一行改掉过时的“listenKey 迁移为硬前置”；站点表 B3 一行改掉已完成的“账户 UID 解析与 harness 装配”（状态标记不动，是否置 `[DONE]` 由 Owner 定）。**没有**改任何 FI、站点、任务的状态或计数：FI 条目随各 Tier B 切片带着证据一起登记（TB-1 登记了“POST 回报畸形”类用例 FI-058（登记时改为 `PRE_D3`，见 2026-11-11 条目）；TB-2 与 TB-3 是既有 FI-031、FI-043 的子情形）。四份报告提出的路书改写（A 的 RM-A-001 至 RM-A-014、C 的 RM-C-001 至 RM-C-008、B 与 D 的同类）**没有逐条采纳**：与已核实缺陷直接对应的部分已经落成上面的修复与队列；其余是设计级改写（研究统计接口的拆分、在线检测的错误保证、三情景成交、可见时间隔离的准入条件等），没有对应的已核实缺陷，是否立项由 Owner 选定，原文保留在报告里。报告预留的 `FI-058` 至 `FI-105`、`V-21` 至 `V-32`、`L-54` 至 `L-77` 号段没有采用各自自拟的编号，改按顺序分配。
- 证据：MSVC（`/W4 /WX`）全树零警告，全量 ctest 3558/3558 通过（登记 3560：2 个既有禁用、1 个既有跳过）；WSL2 GCC-14（`-Werror`）`none` 档 20 个目标 476 例通过；py_core 765 passed / 2 skipped、ruff 干净；TLC 跑 `inflight_lifecycle` 的安全与活性两个配置通过、负控照样违反 `NoLiveOrderIsUntracked`；`spec_xref_check`、`spec_enum_diff`、`concurrency_targets_check`、`closure_ledger_check` 均 0 发现；actionlint 对改过的工作流干净；变异检查（把旧行为放回去、重建、新测试必须失败）：MSVC 上 6 个 C++ 变体与 3 个 py_core 变体全部被杀死；ASan+UBSan 档与 F-A-011、F-B-006 的 UBSan 变体的结果见 PR #238 正文。未跑官方 `thread` 档（没有并发代码改动）
- 同步的文档：`docs/AUDIT_2026_11_09_TRIAGE.md`（新）、本附录与 `0.1`、站点表 B3、附录 D；README、`CLAUDE.md` 的 “Current honest state”、`docs/NATIVE_ARCHITECTURE.md`（在 PR #238 里）。没有改 `docs/SPEC_INVARIANTS.md` 与 `docs/AUDIT_CLOSURE_LEDGER.md`。
- 仍然开放：上面的队列与决策；M5b-2 遗留的对账演示去留、重连屏障世代 0 的收紧、线束的启动诊断；L-53；L-50 的根治；R6 的其余部分；SAFE-04；NotSent 的 S2/S3；D5 的 O1 至 O6。
- 与审计无关的观察：D0 维保 2026-11-09 的结果是 WARN——24 小时内 9 次 `STREAM_STALL`、141 次 `WS_CONNECT_FAIL`，重连空洞 778 至 1896 秒（`latest.txt`）；录制器自身运行正常（上线 8.9 天，重启 0 次）。

**2026-11-11 审计第一批与四个切片的合入（状态补录）**（Owner 于 2026-11-10 说“合并238 240”，就五件待决事项回复“按你推荐的来”并说“开始”（= TB-1）；于 2026-11-11 说“合并 241 242 243 244”；以下合并提交都在 `563a1f0`（PR #239）之后）：

- 合入：PR #238（审计 Tier A 批，`288dedf`）；PR #240（守卫共用的源码扫描器，`f02b715`，附录 D 的 L-62 解除）；PR #243（供应链固定，`756bdf8`）；PR #242（EMA 中段 NaN 对齐，`200a9ca`）；PR #241（POST 回复校验，TB-1，`1e104d7`）；PR #244（密钥栈副本擦除与导出环满计数，`e0eba54`）。合并方式一律是按 head 固定的 merge commit，每合一个先 `update-branch` 并等 CI 全绿（规则集要求分支与主干同步）。
- Owner 的决策（2026-11-10，对 `docs/AUDIT_2026_11_09_TRIAGE.md` §3 的回复）：EMA 中段 NaN 以原生侧“保持状态”为准（L-59，RSI 尚未对齐）；每次追加后擦除密钥栈副本、接受热路径多一次 64 字节擦除（L-60，MSVC 上实测每个作用域约 15.5 ns）；`ExportOutboxRing` 保持尽力而为并加丢弃计数（L-61）；供应链固定（L-64，部分）；B3 置 `[DONE]`。Sanitizer 是否列为必需检查不在他的回复里（规则集由 Owner 管理），没有动。
- TB-1（PR #241，L-54，审计 F-A-012）：`parse_submit_order_response()` 只认三类回复并钉死成交量（`NEW` 成交为零；`PARTIALLY_FILLED` 严格居中；`FILLED` 等于发出量），其余一律按 `NetworkError`（未知结果）；`orchestrate_submit()` 在 Accepted 分支之前再加一道守卫（状态必须是 `Submitting` 的合法后继，三条边各有编译期 `static_assert`），不依赖端口是否守规矩。`EXPIRED_IN_MATCH` 一类回复不再能写出让下次启动判整份日志 Corrupt 的帧（真实日志重开测试证明）。登记为 FI-058（`7.2`，`PARTIAL`）：11-09 的条目曾写“PRE_OWNER_LIVE”，改登记在更早的 `PRE_D3`，因为这个缺口必须在任何真实 `SubmitPort` 调用者之前关闭。L-51 在恢复扫描一侧仍开放。
- 同步：`1.2` 与 `1.3` 的站点 B3 `[WIP]` → `[DONE]`（完成日期 2026-11-07，证据写在 `1.3`），附录 D 的 L-29 随之解除；`0.2`、`1.5.1`；附录 D 的 L-54、L-59 至 L-62、L-64；`4.5`、`7.1`、`7.2` 新增并计入 FI-058（注册表 58 条，`PARTIAL` 25）；`docs/AUDIT_CLOSURE_LEDGER.md` 新增 FI-058 的条目与总览；`docs/AUDIT_2026_11_09_TRIAGE.md` 的合并提交与状态；交互视图的故障用例计数 57 → 58（`tools/doc_site/` 的三个校验脚本）。
- 证据：#241——MSVC（`/W4 /WX`）全量零警告、ctest 3574/3574，WSL2 GCC-14 `none` 全量 3584/3584，10 个变体全部被杀死，tokyo-vps 上 ASan+UBSan 三个目标（156 + 121 + 12 例）通过，手动 `CI Native Sanitizers` run `42835345546` 成功；#242——py_core 779 例通过、ruff 0 发现，MSVC 与 GCC 的 `strategy_spec` 三个目标 54 例通过，8 个变体全部被杀死（其中一个起初存活，补了 window 为 3 的用例后被杀死）；#243——CI 21/21（含哈希模式下的 `py_core: pytest`），全新目录的 configure 在 Windows 与 WSL2 上都检出到钉死的提交，`Main Merge Guard` 在 `756bdf8` 的 push 上以新的 `actions/github-script` SHA 实跑成功；#244——MSVC 全量零警告、ctest 3580/3580，tokyo-vps 上 ASan+UBSan 11 个可执行文件 360 例通过，10 个变体全部被杀死，手动 `CI Native Sanitizers` run `42841227751` 成功。
- 没有改：任何实现授权、规格枚举与 CI 的结构；`FillStatus::Rejected` 的注释（还没写到“也包括算术溢出”）；TB-2 至 TB-5、RSI 的 NaN 对齐、固定 CI 里不带版本的 `ruff` 与 `pytest`、校验固定状态的检查器，仍等 Owner 逐个说“开始”。

**2026-11-23 SAFE-06 完成（状态补录）**：本条据此把 `6.0.5` 的任务 SAFE-06 置为 `[DONE: 2026-11-23]`；上文各条是当时的快照，保持原样。

- 合入：P2-003 发单回执校验（PR #298，`5558830`）；P2-005 订单跟踪器的单调时钟类型（PR #300，`03004d8`）；P1-005 请求起点校验与回填衔接（PR #303，`83ddc64`）。三项的台账登记分别为 PR #299、#302、#304，台账里 P1-005、P2-003、P2-005 均为 `CLOSED`/`CLEARED`。
- 证据：P2-003、P2-005 的运行记录是主干上的 CI Native（run 45013300448、45030024077）；P1-005 的是主干上的 `py_core: pytest`（run 45181346243）。P2-005 合入后同一提交上定时的 CI Native Sanitizers 因托管运行器失联失败，手动重跑（run 45172626757）ASan+UBSan 全量、TSan 与 ARM64 全部通过。
- 覆盖边界：编译期枚举穷尽性检查只开在 `SubmitOutcome` 的处理 `switch`（`live_submit_orchestrator.hpp`，MSVC C4061、GCC `-Wswitch-enum`，均已用新增枚举成员的负向对照验证会编译失败），不是全仓启用。实测：对 167 个翻译单元加 `-Wswitch-enum`（GCC-14，仅语法检查，不当错误），生产代码标出 14 处、测试标出 4 处，其余按枚举分派的 `switch` 已显式列出全部成员；MSVC 的 C4061 数量未测。是否全仓启用由 Owner 决定。
- 没有改：任何实现授权、规格枚举与 CI 的结构；SAFE-06 之外任务的状态。

**2026-11-25 枚举穷尽性检查全仓启用与 P2-008 关闭（状态补录）**：本条补充上文 2026-11-23 SAFE-06 条目的“覆盖边界”一句，该句是当时的快照，保持原样。

- 枚举穷尽性：PR #308（合并提交 `fc5c44d`）在 `native/cmake/CompilerWarnings.cmake` 的 `hengyuan_set_warnings` 里对 GCC/Clang 加 `-Wswitch-enum`，对 MSVC 加 `/w44061 /w44062`（两者默认关闭，`/W4` 也不含），所有本仓目标一律适用，不再只是 `live_submit_orchestrator.hpp` 的 `SubmitOutcome` 处理 `switch`。给任何枚举新增成员，漏列该成员的 `switch` 现在都会编译失败；`default:` 仍然合法，仍是枚举范围之外取值（线上数据强转成 enum class）的运行时回退。
- 改动面：19 处原先靠 `default:` 兜住的 `switch`（生产 14、测试 5）在 `default:` 前显式列出了漏掉的成员，行为不变。MSVC 用全量编译数据库对 188 个翻译单元重新扫描，改前生产 14 / 测试 5，改后 0 / 0；MSVC 与 GCC-14 各用“给 `OrderState` 临时加成员”的负向对照确认会编译失败，均已还原。
- 有意保留的例外：`order_tracker.hpp` 的 `is_legal_query_target` 与 `operator_resolution_rules.hpp` 的 `check_order_resolvable` 两个 `switch` 用局部 pragma 关闭该检查，原因写在各自注释里——它们的 `default` 是失败即拒绝，新增状态天然被拒；且 `test_never_sent_guard.cpp` 钉住这两个活路径文件不得出现 `OrderState::NeverSent`。`order_lifecycle.hpp` 是状态机本体，补列保留，该守卫对它的计数由 6 改为 7。
- P2-008 与 BKL-003 `PARTIAL` → `CLOSED`：`native: windows-msvc` 作业（REM-0.1，PR #306）已在主分支上成功运行，原语层与租约层的两个联接测试在 Windows 上真实执行并通过，防跳过步骤确认没有被 `GTEST_SKIP` 放过。控制面层仍没有单独的联接用例，台账 `seg.test` 已如实写明。P2-009 保持 `REMEDIATING`：Windows 作业尚未纳入必需检查。Sanitizer 在相关改动合入主分支后运行，保留每周和手动触发。
- 没有改：规则集与必需检查；任何实现授权；Sanitizer 触发方式。

**2026-11-25 P2-007 关闭（状态补录）**：本条据此把 P2-007 与 BKL-002 置为 `CLOSED`；上文各条是当时的快照，保持原样。

- 门禁：PR #310（合并提交 `015d17c`）让 `py_core: pytest` 带 `--cov`，`py_core/pyproject.toml` 设分支覆盖、`source = ["."]`、`fail_under = 90`（Owner 指定），排除 `tests/` 与 `tools/`；`coverage==7.17.5`、`pytest-cov==7.1.0` 进入带 sha256 哈希的锁文件。`py_core: pytest` 的检查名不变，所以 `py_core: gate` 与规则集都不用动。
- 口径更正：首次汇报的 91% 只统计了被测试导入的文件；把四个无人导入的 `tools/` 脚本（0%）算进去是 87%，库代码（排除 `tools/`）是 92.80%。门禁据此只管库代码，`tools/` 不在保护内，这是 Owner 的取舍。主分支运行（CI Python run 45615056999）实测 92.79%。
- 回归保护：`py_core/tests/test_coverage_gate_config.py` 钉住阈值下限、`--cov` 在 CI 命令里且不被命令行覆盖、分支覆盖与 source、omit 范围、锁文件里的两个哈希固定版本；六种破坏都被抓到。
- 没有改：规则集与必需检查；任何 py_core 业务代码。

**2026-11-28 CI 触发方式的两项决定（状态补录）**：本条据此补充上文 REM-0.1 的覆盖矩阵；上文各条是当时的快照，保持原样。

- Sanitizer：`ci-native-sanitizers.yml` 新增 `push`（`master`，路径 `native/**` 与该文件本身）触发，每周定时与手动派发保留。它不在 PR 上、不是必需检查，所以不拖慢合并；一次全量约 1 小时，问题在合入后一小时内可见，而不是最多一周。并发组仍排队不取消，一串连续合并最多多跑一次。
- `native: windows-msvc`：**不**放进 `native: gate`。它要 23 至 39 分钟，Linux 构建要 14 至 19 分钟，进 gate 会让每个动 `native/` 的 PR 等待翻倍；作业继续在 PR 与 master 上并行运行但不拦合并，碰到 `windows_native_io.hpp`、`compaction_lease.hpp`、`env_loader.hpp` 等 Windows 专属路径的改动，由合并者在合并前确认它通过。
- P2-009 保持 `REMEDIATING`：Windows 作业不在 gate 内属于 Owner 的取舍，台账 `open:` 仍指向 gate 的 `needs` 行；Sanitizer 合入后触发的第一次主干运行记录待登记。
- 没有改：规则集与必需检查；Sanitizer 作业内容；任何 native 代码。

### B.2 v2.8.0（历史修订）

**输入与基点**：两份增量审计提案——《HengYuan v2.8.0 增量审计提案：模块一至模块三》（跨状态机暗病、C++ 性能与 I/O、订单安全与容灾、全天候情报）与《模块四至模块七》（因果回测、在线失效诊断、小本金与市场状态、增量路书）；修订基点为远端主干 `58b60d0`（PR #190）。本版只修订规划条目、跨组件合同、故障注册表、否决规则与附录，不改任何代码与规格文档，代码状态断言的基线不变。

**结构变更**

- 新增 `5.5.1` 至 `5.5.6`（情报的权限边界与分层架构、统一事件模式、事件状态机与交叉验证、事件与订单流联合确认门、情报分阶段启用与资源预算、时点视图与因果级别）、`5.9 跨组件执行安全合同`（`5.9.1` 至 `5.9.7`）、`6.1.9 撤单通道、看门狗与只减风险路径`、`6.1.10 持久化与热路径性能`、`8.4 市场状态与策略权重矩阵`、`8.5 在线有效性监控与失效归因`、`8.6 仓位规模与退出规则`；`6.5` 更名为“宏观点时日历、多源情报与文本特征工程”。
- `0.3` 新增“不得混用的表述对”；`4.1.2` 写明六段证据的逐段口径，并定为全部任务的完成定义；`7.1` 写明门禁标签的含义与逐级累积判定、验证级别释义与注册表维护规则。
- 站点由 25 个增至 26 个（新增 D4 多源情报与事件确认门）；任务条目由 47 条增至 62 条（SAFE-07、1A.6、1A.7、1A.8、PERF-01、PERF-02、2.4、2.5、2.6、3.4、3.5、4.5、4.6、6.6、6.7）；故障用例由 45 条增至 57 条（FI-046 至 FI-057）；否决模式由 13 条增至 20 条（V-14 至 V-20）；待审查项增加 R-17 至 R-23；已知限制增加 L-42 至 L-45（L-41 留给 PR #192）；结构化标注由 25 条增至 29 条（新增扩展接入点 INTEL-SOURCE-01 与三条设计依据）。
- 变更日志顺延：原 B.1 v2.7.0 改为 B.2，其后各节依次顺延（当时的编号；v2.10.0 起各节再顺延一位）；v2.7.0 的冻结副本存于 `docs/archive/HengYuan_v2_TODOLIST_v2.7.0.md`（SHA256 `d1e91cc5…aa630`，即主干 `e6d8434` 上的原文：基点 `58b60d0` 之后合入了 PR #191 与 #192），并在 `.gitattributes` 中固定其换行规则。
- 同源交互视图同步：`tools/doc_site/build_site.py` 把线路 D 的站距由 320 调为 300 以容纳 D4；`verify_site.py`、`verify_interaction.mjs`、`verify_nojs.mjs` 中的站点、任务、故障用例与标注计数随之更新；`docs/AUDIT_CLOSURE_LEDGER.md` 补录 FI-046 至 FI-057 的裁定块并重新生成总览。

**审计条目的整合对照**

| 审计条目 | 蓝图位置 | 处置 |
| :--- | :--- | :--- |
| 1.1 三个状态机不是一个原子协议；统一发单授权合同 | `5.9.1`、`5.9.2`、任务 1A.6、FI-055、V-19、L-40 | 采纳；屏障状态改用代码中的真名；最后一门之后拒发的持久记录列为 R-22 |
| 1.1.3 对账发布者的队头阻塞 | `5.9.3`、SAFE-03、PERF-01、L-44 | 采纳“保留语义队头阻塞并有界化”；存储降级统一记为 `STORAGE_DEGRADED` |
| 1.2 L-37 的 4096 个 `Intent` 孤儿 | SAFE-07、FI-056、R-18、L-37 | 采纳；补登 FI-056（审计给了验收内容、没有编号） |
| 1.3 L-39 的订阅校验回退 | `5.9.4`、任务 1A.4、FI-057、L-39 | 采纳；补登 FI-057；私网流重试触限的状态记为 `SESSION_DEGRADED` |
| 2.1 预写日志合同、持久化服务、组提交与分层降尾延迟 | `5.9.1`、`5.9.3`、PERF-01、FI-046 | 采纳；分层表的“P0 至 P4”改称“第 1 层至第 5 层”，以免与任务优先级混淆 |
| 2.2 内存、CPU 与网络栈 | PERF-02 | 采纳为“先基准、无收益不启用”的门槛，不预设任何调优必然有效 |
| 2.3 订单权威边界、结果未知、双路径去重、时钟域 | `5.9.7`、任务 1A.3、1A.5、`6.9` 任务 6.2 | 采纳；`SUBMIT_UNKNOWN` 并入 `6.1.3` 的语义状态 `UNKNOWN`，不新增枚举 |
| 2.4 清道夫、看门狗与撤单 | `5.9.5`、任务 1A.7、1A.8、FI-053、L-42 | 采纳；系统侧状态称“只减风险状态”，`CANCEL_ONLY` 只指交易所的标的状态 |
| 2.5 L-34 的异地冷备与恢复演练 | 任务 4.5、FI-048、R-19、L-34 | 采纳；“零出口流量费”不作普遍保证，须实测 |
| 2.6 主机崩溃、异地容灾与围栏 | `5.9.6`、任务 6.7、FI-047、V-14、R-20、L-45 | 采纳；补写单节点拓扑下主机重建的最低围栏（由 Owner 吊销旧密钥） |
| 2.7 模块二的验收矩阵 | FI-046、FI-047、FI-053、FI-055 与既有的 FI-005、FI-009、FI-034 | 逐行分配到对应用例 |
| 3.1 至 3.5 全天候情报 | `5.5`、`5.5.1` 至 `5.5.5`、站点 D4、任务 2.1、2.2、2.4 至 2.6、FI-049、FI-054、V-18、R-21 | 采纳；情报 Stage A 至 E 改称“情报阶段一至五”，源优先级 P0 至 P2 改称“第一批至第三批” |
| 3.6 修订优先级与审计语言 | `1.5`、`2.6`、`0.3` | 采纳 |
| 4.1 单步因果沙箱与因果分级 | `5.5.6`、任务 3.4、FI-052、P1-004 | 采纳；因果分级 C0 至 C4 改称“因果 0 级至 4 级”（简记 CL0 至 CL4），以免与线路 C 的站点编号混淆 |
| 4.2 锚定滚动验证、盲测库、试验登记、正交性与统计合取门 | 任务 3.1、3.2、3.3、V-16 | 采纳 |
| 4.3 三轨队列模型 | 任务 4.2、V-20 | 采纳 |
| 4.4 分数凯利与退出状态机 | `8.6`、任务 3.5、FI-051、V-17 | 采纳 |
| 5.1 至 5.3 在线有效性监控、四维归因与死因矩阵 | `8.5`、任务 6.6、FI-050 | 采纳；归因维度 A 至 D 改称预测、执行、成本、系统四个维度 |
| 6.1 70 美元起步与资金阶段 | `8.1`、`8.2`、任务 1C.5 | 采纳；阶段界限是规划口径，不是可成交保证 |
| 6.2、6.3 市场状态分类与恢复 | `8.4`、任务 4.6 | 采纳；“UNKNOWN/TRANSITION”记为 `UNKNOWN_TRANSITION`，以免与订单语义状态 `UNKNOWN` 混淆 |
| 7.1 Top 10 修复清单 | 分配到上列各行 | 排名不跨越 `1.5` 的准入序 |
| 7.2、7.3 FI-046 至 FI-055 | `7.2` 至 `7.4` | 采纳；门禁登记与级别见下文 |
| 7.4 V-14 至 V-20 | `5.8` | 采纳；三处修订见下文 |
| 7.5、7.6 实施顺序与完成定义 | `1.5`、`2.6`、`4.1.2` | 采纳；跨线批次与线内优先级的关系见下文 |

**执行序与优先级**

- `1.5` 序 2 的准入条件增列 FI-046、FI-053、FI-055、FI-056、FI-057；序 3 增列重启一致性报告；序 5 增列 FI-047，灰度毕业另需 FI-048、FI-050；序 6 增列因果 2 级（FI-052）、退出合同（FI-051）与情报用例（FI-049、FI-054）；序 7 增列 `8.4`。
- `1.5.3` 新增第 7 条（情报与研究不授权交易）与第 8 条（性能优化后置且不改持久语义）。
- 输入报告的 P0、P1、P2 是跨线的实施批次；本蓝图的任务优先级是线内优先级，门禁另由卷 7 约束。例如任务 6.7 是 P1，但它关闭的 FI-047 登记在 `PRE_OWNER_LIVE`，照样阻塞首笔真实资金订单。
- 站点 B5、B7、D1、D2、E1、E2 按新增任务复估工时（低置信度）；全部预期完成日期未重排，仍待 R-15 的产能假设。

**事实核验（输入报告的 `[文档事实]` 与本版新正文依赖的代码事实）**

| 断言 | 核验结果 |
| :--- | :--- |
| SAFE-03 切片 1 只覆盖路径 ②，路径 ③ 仍有同形缺口；对账发布者有意队头阻塞，同步 fsync 的时延与成本未测量 | 成立（`6.0.4` 切片 1 的完成情况与限度） |
| L-37、L-38、L-39、L-40 的原文 | 成立（附录 D；L-38 的“约 28 MB 地址空间、其中 4 MiB 常驻”见其限度） |
| 卷 7 为 `PARTIAL` 22、`NOT_TESTABLE_YET` 19、`IMPLEMENTED` 4；全树没有撤单路径；启动恢复状态机没有被任何程序引用 | 成立（`4.5`）；基点 `58b60d0` 抽查：`native/include` 与 `native/src` 下没有撤单路径，`native/src` 不引用 `StartupRecovery` |
| `SubmitReadyToken` 不是租约 | 成立：`native/include/hengyuan/submit_readiness.hpp` 第 20 行的注释 |
| 孤儿预算为 4096，运行期没有孤儿计数 | 成立：`durable_control_plane.hpp` 的 `kMaxIntentOrphans`；`recovered_intent_orphans` 只出现在 `durable_audit_sink.hpp` 与 `startup_recovery.hpp` |
| SAFE-05 默认只抽样 8 个位置，预计算信号可能只有 `index_only` | 成立（`6.0.5`） |
| `6.6` 的净化与禁区默认长度为零，DSR 的样本量与基准离散度有已知缺陷，实验登记与盲测不存在 | 成立（`6.6` 的现状） |
| 公开深度不含订单级标识；强平流每 1000 ms 至多一条 | 成立（P-09、P-11） |
| 约 70 美元时做市默认关闭；资本不足返回 `INFEASIBLE_CAPITAL` | 成立（`8.1`、任务 1C.5） |
| 录制段的拉取依赖工作站，离线约 9 至 18 天后开始永久丢数据 | 成立（L-34） |
| fsync 延迟注入接缝 | 基点上不存在，本版据此把 FI-046 判为 `NOT_TESTABLE_YET` |

**与输入报告的取舍说明**

- **单表登记**：注册表的每条用例只属于一张门禁表（交互视图与关闭清单工具都按所在节判定门禁），本版写明三个门禁依次判定、逐级累积，输入报告的双标签折叠为首个标签；只有 FI-048、FI-050 偏离首个标签，由 `PRE_D3` 改登 `CANARY`：二者只能在影子与灰度运行中验证，输入报告 7.5 也把它们列为 P1 而非生产资金阻断项，登在 `PRE_D3` 会让序 2 的验收等待一个序 5 之后才有数据的组件。
- **验证级别**：输入报告的“L2 + Runtime”“L2 + Recovery”“L3 + Runtime”拆为验证级别（按 `7.1` 新写明的释义，L3 首次使用）与六段证据中 Runtime 段的要求（写入“证据产物”列）；“L1/L2”写作“L1 与 L2”。
- **用例分工**：FI-046 只管延迟与超时，写入失败与磁盘满仍归 FI-005；FI-053 只管撤单结果未知，撤单与成交竞态的收敛仍归 FI-034，仅可撤单时禁止新单仍归 FI-016；FI-055 与 FI-043、FI-057 与 FI-011 和 FI-043 的分工写在各自的行内。
- **补登两条**：输入报告对 L-37 与 L-39 给出了验收内容但没有编号，本版登记为 FI-056、FI-057，以满足 STAGE-TASK-01“任务须声明关闭的用例”。
- **否决模式**：V-15 写明编排器 Gate 10b、12d 与对账排空的既有同步追加是 SAFE-03 明定的持久合同，不追溯否决，由 PERF-01 解除（L-44）；V-17 注明与 V-01、V-02 同源；V-20 删去与 V-05 重复的“强平累加”半句，对应用例改为研究准入门拒绝（输入报告所列的 FI-049、FI-052 并不检验队列模型）。
- **同步范围**：输入报告要求新增用例同步附录 E；附录 E 只登记标注，故改为“只在新增扩展接入点或标注时同步”。
- **命名消歧**：除上表各行所列之外，存储、私网流与在线监控三种降级状态分别命名为 `STORAGE_DEGRADED`、`SESSION_DEGRADED` 与 `DEGRADED`；连接代次、发单授权纪元与交易纪元在附录 A 分立。
- **外部事实**：撤单接口语义与全部情报数据源的接口、字段与速率限制未经核验，一律标注 `EXTERNAL_PROTOCOL_VERIFICATION_REQUIRED`，不进入任何完成条件；输入报告中的阈值与示例只作校准起点，不写入门禁。
- **拓扑**：容灾的备用节点与 ADR-018 的东京单节点拓扑不一致，是否部署与围栏手段列为 R-20；在其定案之前，单节点重建同样适用 `5.9.6`。
- **只增不减**：既有 45 条用例的级别、门禁、状态与基线一律未动；新增释义（R-17）若被否决，只改 `7.1` 与新增用例的登记，不影响既有裁定。

### B.3 v2.7.0（权威调研整合版）

**依据与方法**：以《HengYuan v2 系统演进、微观策略与工程避坑权威指导报告》（时点 2026-09-28）为输入，将其中的一致性与防前视不变量编入各 Stage 任务、站点图与故障注入注册表。交易所协议事实逐条以官方文档核验并登记于 `5.7`；代码现状逐条以 `a7d4183` 的静态读取核验；未能核验的内容不写入任何完成条件。

**结构变更**

- 新增 `1.5 生产准入执行序与并行线路`（执行与准入顺序的唯一权威定义）、`3.1.4 微观结构认知基线`、`5.7 外部协议事实核验台账`、`5.8 代码评审一票否决模式`、`6.1.7 最小账务投影内核（前移自 Stage 5）`与 `8.3 强平反弹确认门`。
- `0.5` 由 `1.4` 之后移回 `卷 0`，修正编号错位，锚点不变；`1.4` 的“远端正干”笔误更正为“远端主干”，并新增第 8 条执行序同步规则。
- 站点由 24 个增至 25 个（新增 E3 完整双树总账与财报）；故障用例由 41 条增至 45 条（FI-042 至 FI-045）；任务条目由 42 条增至 47 条（LEDGER-01、1C.5、3.3、4.4、SPOT-03）；结构化标注由 21 条增至 25 条。
- 证据分级新增“协议证据”类型与 `EXTERNAL_PROTOCOL_VERIFICATION_REQUIRED` 用词。
- 同源交互视图同步：`tools/doc_site/build_site.py` 的基线日、跨线弧（新增 E0 至 C1）、换乘站（新增 E0）与进行中站点提示文案，以及 `verify_site.py`、`verify_interaction.mjs`、`verify_nojs.mjs` 中的站点、用例、任务、跨线弧与标注计数；新增 v2.6.1 归档副本并在 `.gitattributes` 中固定其换行规则。
- 部分原先以无键子项书写的任务条目改为带键字段，使交互视图任务卡片完整呈现正文。

**执行序与优先级**

- 数据录制 D0 列为最高并行优先级，立即开工，不等待现货闭环线路；依赖列改为无站点级前置。
- 最小账务投影内核 E0 升为 P0 并前移至 Stage 1B 之前；C1 的真实网络验收以 E0 为前置；原 Stage 5 的完整总账与财报改由新站点 E3 承担。
- 执行顺序固化为：Stage 0 安全债务、Stage 1A 现货权威对账、最小 Stage 5 账务内核、Stage 1B USD-M、Stage 1C 小本金基差与资金费套利、Stage 3 与 Stage 4 统计显著的订单流增强、做市与强平反弹。
- C3 不再以 C2 为前置，线路 C 站点顺序调整为 C0、C1、C3、C2；D1 升为 P0，SAFE-05 改为仅约束其验收；套利经济性门禁（任务 1C.4）升为 P0。
- 预期完成日期按新执行序与逾期项重估（低置信度）；B3 与 B4 的状态确认日期更新为 2026-09-28。

**内容整合**

- 未知状态消解：确立“HTTP 失败不等于订单失败”与“订单不存在不等于未发送”两条协议铁律；给出从意图到终态的语义状态表；`UNKNOWN_QUARANTINE` 由现有 `EscalatedToOperator` 承载并禁止新增并列枚举；查询结果分类、退避抖动种子、隔离判据与出隔离流程；资源占用绑定至终态持久确认；崩溃恢复一律按未知处理。
- 重连权威对账屏障与迟到事件合并键；私网流订阅方式受 Ed25519 限制的澄清；执行报告须解析佣金与成交标识。
- 微观结构：L2 与 L3 认知纠正、`L2ConservativeQueueModel` 命名、强平流的截尾冲击感知器定性与语义分段、RPI 流动性缺口、强平反弹九门确认表（核心四重条件为补深度、价差、微价格与成交流）。
- 小本金套利：费率常数禁令与实时费率来源；共同对冲步长、双腿预留与碎股风险求解器；经济性门禁由点估计升级为区块重采样 95% 置信下界。
- 投研治理：时点可见性四元组与 $t_{available} \le t_{decision}$ 硬不变量；按过去拟合的滚动标准化；按标签区间的净化与按记忆长度的禁区；DSR 与 PSR 的工程准入阈值、有效样本量与试验登记；宏观点时数据由“只读历史初值”收紧为“只读当时可见的版本”。

**Owner 决策与整改（2026-09-29，并入本版本）**

- R-10 已决策：未知隔离的升级条件为“不可判定或订单不存在次数不少于 5 且自首次进入未知起不少于 5000 ms”与“自首次进入未知起挂钟不少于 15 s”二者任一。本次只改蓝图，代码仍为 `kMaxQueryAttempts = 3`，实现状态 `PLANNED`；核实 `OrderRecord` 没有首次进入未知的时间戳与持久记录，故只写“未决累计时间不得因重启清零”的不变量，并登记已知限制 L-30，不预设字段与机制。
- R-12 已决策：允许引入 Ed25519 签名后端。同时新增 `5.2` 的风险与攻击面台账 E-01 至 E-09、任务 SPOT-03（P1，不阻塞 P0）、故障用例 FI-045、否决模式 V-09 至 V-11 与待审查项 R-16；算法层与会话协议层分开表述，平台限定 `session.logon` 与会话内订阅仅接受 Ed25519。
- 数据录制：新增地域可达性实测、USD-M 行情流路径分类与现货、USD-M 深度桥接规则（`5.7` 的 P-20 至 P-23）；任务 4.1 增写应用层消息载荷保真、仅已验证区间可称订单簿可用、代次起点快照与失败重试、429 深度休眠、滚动清理与可审计驱逐、录制节点物理与出口隔离及分级上线门禁；新增否决模式 V-12、V-13。
- 决策与实施状态分离：上述决策均不表示已实施；R-10、SPOT-03 与 FI-045 分别标注 `PLANNED`、`TODO` 与 `NOT_TESTABLE_YET`。

**事实更正与核验（相对 v2.6.1）**

| 类别 | 要点 |
| :--- | :--- |
| 协议状态升级 | “官方已宣布停用 REST 用户数据流端点”更正为“已于 2026-02-20 07:00 UTC 下线”（现货变更日志 2026-01-21 条目） |
| 协议事实补全 | 强平快照由窗口最新单改为最大单（2026-04-14）；合约历史成交 1 个月与权重 200、聚合成交 48 小时、账户成交 3 个月、账户强平单 90 天；RPI 不在普通深度；合约 503 分变体语义；`session.logon` 仅支持 Ed25519；服务端关闭事件无固定提前量；USD-M 行情流按 `/public`、`/market`、`/private` 分类且旧路径下 `/market` 类流静默无数据；现货与 USD-M 的深度桥接规则不同 |
| 代码现状补全 | 查询结果仅有查得与不可判定两类；第 3 次不可判定即进入隔离；执行报告未解析佣金与成交标识；账户解析丢弃账户 UID；研究栈以常数费率回测、以逐期条数计通缩夏普样本量 |
| 基线推进 | 代码基线由 `5aa4242` 推进至 `a7d4183`（#114）；6b-0e 原语合入而装配未完成；6c 进入 PR #115 审查；GATE-00 第一项已满足；定时 CodeQL 出现零步骤失败 |
| 结构错位 | `0.5` 位于 `卷 1` 内的编号错位已修正 |

**与输入报告的取舍说明**

- 报告中的示例代码不转录，沿用 v2.6.1 的约定改为语义表格与公式。
- 报告以数量级算例给出的手续费基点不写入任何门禁阈值，只保留“须取自实时费率来源”的约束。
- 报告建议的客户端订单号编码格式不采纳为强制格式，改为“本地意图标识在账本生命周期内不复用”的可验证约束。
- 报告的订单管理系统状态名作为语义状态使用，代码承载映射到现有枚举，以免诱导出重复实现。
- “合约逐笔成交查询窗口缩短至 1 个月”一项不见于报告正文，由本次修订以官方变更日志（2026-03-19 条目）直接核验后写入。
- 报告将 0.95 定位为本系统工程准入阈值而非文献常数，本文保持该定位；强平与做市类策略采用 0.975。

**2026-09-30 站点 D0 转为进行中（在制验证补录）**：依据 `1.4` 第 4 条，站点 D0 与任务 4.1 由 `[TODO: P0]` 改为 `[WIP: 执行者@2026-09-29]`：已开 PR #117（只改 `recorder/**` 与其专属工作流），并有可复核的终态证据。证据均取自录制宿主（Debian 12、1 个 vCPU、Python 3.11.2、与代理面板同机）：

- D0-0：逐流数据字典与 2026-09-29 的真实样本；RPI 深度与 ETH 不在首轮。
- D0-1：校验器负向对照（注入缺口、篡改一字节、删账本项、删序号）均使校验失败；真实数据校验通过，现货与 USD-M 深度已验证时长占比约 99.98%，桥接耗时约 1.5 秒，零缺口；含一次强杀的四次运行共 36 段回放校验通过；段文件被 pandas、Polars、DuckDB 与 zstd 命令行读到相同行数。
- D0-2：压测至实测速率的 30 倍零丢弃，接收路径 p99 不超过 336 微秒，30 倍时单核占用不超过 45%（含同进程的合成交易所）；真实 64 MB tmpfs 上保留阶梯依序发生且不停机，真实磁盘写满时释放保留文件、停止写入并仍写出停止记录；停滞监控对阻塞事件循环与卡死写入线程分别以退出码 70 与 71 退出；断网时每条连接的重连间隔指数增长且无崩溃循环。
- D0-3：unit 的全部沙箱与资源指令在同参数瞬时单元中通过，无一需剔除；`systemd-analyze verify` 干净（发现 `StartLimitIntervalSec` 须在 `[Unit]` 并已修正）；强杀后 11.2 秒由 systemd 拉起并恢复 8 个遗留段，优雅停止 5.4 秒；同机 63 分钟基线对比无回归（PSI 处理器压力均值 0.91 对 0.87，代理进程内存不变，无 OOM）；默认优先级的占核进程与录制器竞争 60 秒，录制器零丢弃、事件循环最长滞后 0.107 秒；无监听端口。
- D0-4：24 小时影子运行（单标的、四条连接）自 2026-09-29 18:33:55 UTC 起进行中；截至本条写入的约 8.5 小时内主进程未重启、零丢弃。整点封存缺陷（低频类的段跨整点不封存）由真实拉取暴露并已修复，修复后首个整点的镜像校验通过。
- 尚缺：24 小时报告与 CI 终态（PR #117 与本文档 PR #116 的 CI 曾因私有仓库的 Actions 额度耗尽而无法运行，仓库改为公开后重新运行）；站点保持 `[WIP]`，置为 `[DONE]` 需 `0.3` 节证据分级下的合并提交与 D0-4 报告。

**2026-09-30 R-10 与 L-30 落地（状态补录）**：R-10 的未知隔离判据（合并提交 `ee97a59`）、升级事件补全订单身份（`3e2bd8d`）与 L-30 的挂钟部分（`8fa47ba`）已合入主干。本条只据此更新 `6.1.3`、FI-042、附录 C 的 R-10 与附录 D 的 L-25、L-30 的状态；上文各条 B.3 记录是当时的决策与整改快照，保持原样。证据：全量单元测试在 MSVC 与 GCC-14 通过，TSan（含两个负控）、ARM64 弱内存序与 ASan+UBSan 通过（各 PR 评论）；R-10 与 L-30 共 28 个脚本化变异体除 1 个等价变异外全部被杀。仍未做的部分见 `6.1.3` 的“隔离判据的现状与限制”。

**2026-10-01 基线之后的合并、D0-4 完成与重启存活（状态补录）**：自基线 `a7d4183` 起，主干合入了 6c 离线导出（PR #115，`680d3bf`）、D0 录制器与离线校验器（PR #117，`de80552`）、R-10 与 L-30（PR #119 至 #121，`ee97a59`、`3e2bd8d`、`8fa47ba`）、录制器 `pull` 的连接层重试（PR #123，`24483bf`）、校验器对“尚无封存段的实时运行”的修正（PR #124，`7a81a21`），以及文档 PR #116、#118、#122。本条据此更新站点 B4 与 D0、`4.1` 的进展、附录 C 的 R-05 与附录 D 的 L-31、L-32；上文各条 B.3 记录是当时的快照，保持原样。

- D0-4：24 小时影子运行（2026-09-29 18:33:55 UTC 起，连续 33.2 小时、`NRestarts=0`）校验 PASS，深度已验证时长 99.995%，429、418、403、451 为 0，同机代理无回归；23.5 小时连接轮换处每条连接留下 5 至 7 秒缺口，现货丢 60 个成交号、USD-M 丢 41 个聚合成交号，经 REST 独立核对，轮换窗口里没有其他差异；报告见 PR #117 的评论。
- 重启存活：重启后宿主 14 秒内回来，录制器在开机后 11 秒自启（`prev_clean=true`），2 秒内重新桥接，录制中断 30.5 秒；`x-ui`、`xray`、`fail2ban` 自启且监听端口不变；开机后约一分钟内宿主时钟偏慢约 180 毫秒（L-32）。重启后立刻 `verify` 曾因新运行尚无封存段误报 `SEQ_HOLE`（PR #124 修正，04:00 UTC 整点封存后拉取校验为 PASS）。
- 门禁：主干合并后的 `Main Merge Guard`、CI Native、CI Spec Verification 与 CI Recorder 均为 `success`。`CI Native Sanitizers` 的 TSan 作业中，`tsan_control_export_worker_dual_consumer` 负控在主干上失败（run `36810545639`，该作业的 89 项并发测试通过、另一个负控正常）：它依赖线程的真实交错，WSL2 实验中被钉到单个 CPU 时旧写法只有 25/30 次报告，固定三线程先后顺序的写法在 16 核与单 CPU 下都是 30/30，去掉消费者读的变异体 0/30；修复另行评估，在此之前该作业不能作为 TSan 证据。
- 尚缺：48 小时保留清理的首次实机触发（最早的段在 2026-10-01 18:00 UTC 到期）；D0-5（ETH、RPI、更多标的、先连后断的轮换）待 Owner 决定范围；站点 D0 保持 `[WIP]`，置为 `[DONE]` 需 `0.3` 节证据分级下的 D0-5 或 Owner 对范围的确认。

**2026-10-07 基线之后的合并与门禁现状（状态补录）**：自上一条补录（2026-10-01）起，主干合入了 TSan 两个负控的确定性改写（PR #126，`a6739fa`；PR #129，`d401ed7`）、文档站点工具两类 CodeQL 告警的修复（PR #127，`819844e`）、`SecureEnvLoader` 与 `KekLoader` 的 TOCTOU 修复（PR #128，`eb0250f`）、录制器轮换缺口修复与时钟标记（PR #130，`99b871f`）与运维工具（PR #131，`e06fec3`）、CodeQL 通道清理（PR #132，`826f7f3`）、四处头注释与台账来源行的校准（PR #133，`adfc4ee`）、维保对停顿类事件的补判（PR #134，`c09a430`）。本条据此更新 `0.1`、`0.2`、`2.2.2`、`2.2.3`、`2.3`、`2.5`、`2.6`、GATE-00、站点 A0、A1 与 D0、`4.1` 的进展、FI-041、P2-007、BKL-002、SUPP-008、REM-0.9、附录 C 的 R-02 与附录 D 的 L-04、L-31、L-32、E-08；上文各条 B.3 记录是当时的快照，保持原样（含 2026-10-01 条目里“在此之前该作业不能作为 TSan 证据”一句，已被下文取代）。

- 门禁：仓库自 2026-09-30 公开。GitHub 默认配置的 CodeQL 自 2026-10-01 真实扫描，首轮 4 条告警均已由代码修复关闭（#1 至 #3 为文档站点工具，PR #127；#4 为 `env_loader.hpp` 的 `lstat` 后 `open` 竞态，PR #128，主干分析于 2026-10-02 13:18 UTC 标为已修复），开放告警 0 条。仓库自带的高级配置 workflow 与默认配置不可并存（2026-10-05 的定时 run `37357701001`：构建与分析成功，上传阶段被拒），已于 PR #132 删除，`CLAUDE.md` 的工作流清单同步更正。密钥扫描与推送保护已启用，Dependabot 告警已开启、安全更新仍关闭。分支保护与 rulesets：2026-10-06 的 API 实测为 `master` 未受保护、rulesets 为空，必需检查方案仍待 Owner 决策。
- TSan：`tsan_control_export_worker_dual_consumer`（PR #126）与 `tsan_control_relaxed_ring`（PR #129）都改写为不依赖线程调度——前者固定三线程先后顺序；后者让一个元素经过环，生产者先入队再以松弛序发布阶段标志，消费者以松弛序等待标志后再出队。两个负控仍必须报告数据竞争，把环或标志恢复为 release/acquire 的两个变异体必须保持静默。2026-10-05 的定时 `CI Native Sanitizers` run `37258555091`（基于 `d401ed7`）三个作业均 `success`，TSan 作业因此恢复为可引用的 TSan 证据。
- 加载器 TOCTOU：`SecureEnvLoader` 与 `KekLoader` 改为一次 `open`（`O_NOFOLLOW|O_NONBLOCK|O_NOCTTY|O_CLOEXEC`）后对描述符 `fstat`，状态映射不变；新增的交换竞争测试在旧实现上 16 核 30/30 次失败、单 CPU 26 至 27/30 次失败，新实现从不失败；28 个脚本化变异体杀死 24 个，存活的 4 个（去掉 `O_NOCTTY`、`O_CLOEXEC`）在测试里不可观测。
- 录制器：48 小时保留清理已在宿主实机触发（2026-10-03 的宿主探针：`PRUNED_ACKED` 234 条、未回执驱逐 0 条；2026-10-06 为 710 条、0 条）。轮换缺口的根因（PR #130）：WebSocket 库默认 `close_timeout=5`，离开 `async with connect(...)` 时等待 TCP 关闭最长 5 秒，而 Binance 不及时关闭，`WS_CLOSE` 到 `WS_OPEN` 实测 5.15 至 5.53 秒，另加 0.1 至 0.3 秒抖动休眠；改为 0.25 秒并取消轮换后的休眠。同一 PR 加入 `CLOCK_STATE` 账本事件（读 `/run/systemd/timesync/synchronized` 标记，超过 3 小时视为陈旧），日报列出未对时区间。发布 `43472458d4f68517` 于 2026-10-06 部署（重启一次，保留上一版以便回滚），宿主 journald 改为持久化（上限 200 MB）。缺口的实机复测待下一次自然轮换（约 2026-10-07 11:19 UTC，预期在 1 秒以内）。先连后断仍未做。
- 运维：PR #131 加入本机计划任务（每日 pull、只读宿主探针、阈值评估，每周完整 verify 与报告；findings 分 INFO、WARN、CRIT，退出码 0、1、2）。首轮阅读原始账本时发现一个盲点：2026-10-05 约 16:54 UTC 四条连接同时静默并在约 30 秒内无法重连（各连接约 31 至 53 秒无数据，宿主机 journal 该窗口无内核或系统消息，更像出口网络的短暂抖动），账本记得对，维保却没有报；原因是探针计 20 类事件而 `evaluate()` 只判 6 类，由 PR #134 补齐（结构测试保证两张表的并集恰好等于探针所计种类）。
- 尚缺：D0-5（ETH、RPI、更多标的、先连后断的轮换）待 Owner 决定范围；轮换缺口的实机复测；站点 D0 保持 `[WIP]`，置为 `[DONE]` 的条件不变。

**2026-10-07 必需检查生效（站点 A0、A1 转为 `[DONE]`，状态补录）**：依据 `1.4` 第 3 条，站点 A0、A1 由 `[TODO: P0]` 改为 `[DONE]`，任务 GATE-00 置为 `[DONE: 2026-10-07]`；可指认的合并提交：PR #110、#127、#128、#132（第一、二项，见上文各条）与本条的 PR #137（`e75316c`）、#139（`37226fe`）。经过：

- 方案：Owner 选“完整范围（九项必需检查）、必须与 master 同步（strict）、不设绕过名单”。因四个 CI workflow 的 `pull_request` 触发带工作流级路径过滤，没有运行的 workflow 其检查永远 Pending 而阻止合并（GitHub 文档），先改 workflow：PR #137 让 `ci-native.yml`、`ci-python.yml`、`ci-recorder.yml`、`ci-spec-verification.yml` 在每个 PR 上都运行，路径判断移到 job 级的 `changes`，由总是运行的 `gate`（失败即关闭）汇总；`push.paths`、`ci-native-sanitizers.yml` 与 `main-merge-guard.yml` 不变。
- 验证：从 YAML 抽出真实脚本的本地自测（304 种 gate 输入组合只有两种通过）；探针 PR #138（已关闭）在 `py_core` 上跑出跳过分支与三个负向对照（`changes` 失败、该跑的作业被跳过、作业失败，gate 都失败；run `37576887683`、`37577000207`、`37577094694`、`37577199620`）；#137 自身 20 项检查全绿；合并后主干 `e75316c` 的 push 运行四个 workflow 全绿（CI Native run `37586509738`）；#139 在新 workflow 下首次跑出另外三个 workflow 的跳过分支（run `37586573354`、`37586573350`、`37586573441`、`37586573322`），其 `statusCheckRollup.state` 为 `SUCCESS`，合并守卫对 #137、#139 两次合并都判 ok（run `37586509800`、`37586973845`）。
- 规则集：Owner 于 2026-10-07 创建并启用 `master-gate`（id 24635472），配置见 `2.2.3`。GitHub 在 `pull_request` 规则里自己补上了公开预览参数 `require_extra_approval_for_unattributed_changes: true`（省略时的默认值，创建后读回才发现，官方 REST 文档页未列该字段），启用前在 JSON 里改为显式 `false`；规则集读回与 JSON 逐项一致，`bypass_actors` 为空，`current_user_can_bypass` 为 `never`。Owner 的第一次启用命令因 PowerShell 5.1 吃掉内层双引号而得到 404，没有副作用，runbook 已改写。
- 生效实测：`rules/branches/master` 列出 4 条规则；故意失败的探针 #140：`py_core: gate` 失败，`mergeStateStatus` 为 `BLOCKED`，`gh pr merge` 被拒（`the base branch policy prohibits the merge`），未试 `--admin`；纯文档探针 #141：四个 gate 绿、五项 CodeQL 绿，`mergeStateStatus` 为 `CLEAN`；落后于 `master` 的 #141 在 #142 合并后 `mergeStateStatus` 为 `BEHIND`，`gh pr merge` 被拒（`the head branch is not up to date with the base branch`），而 #142 本身（纯文档，四个 gate 为 success、被守护作业为 skipped）在规则集下合并成功（`ff55fd6`，合并守卫判 ok，run `37592066194`）。
- 尚缺：没有 MSVC 或 Windows 作业；Sanitizer 仍为周更且不是必需检查；各 `changes` 路径正则与 `push.paths` 要人工保持一致（盲区转移到了这里）；合并守卫的回滚推送被规则集拦下一事按规则语义推断、未实测。

**2026-10-07 SAFE-05 合并、轮换缺口实机复测、D0-5a 启动（状态补录）**：本条据此更新 `6.0.5` 的任务 SAFE-05、D1 站点的依赖说明、`2.6`、`3.2`、`4.2` 的 P1-004 行、附录 D 的 L-31，以及 D0 站点与任务 4.1 的进展；上文各条 B.3 记录是当时的快照，保持原样。

- SAFE-05（PR #146，合并提交 `68c393a`，Owner 明确说“合并”）：受检入口 `checked_signals()`、6 个取信号入口全部改走它、引擎在 reindex 之前校验原始索引、`lag.n < 1` 解析期拒绝、报告新增 `causal_check` 等字段；py_core 测试 691 → 728，变异体 17 个杀死 16 个，前后对比与开销见 `6.0.5` 的完成情况。任务置为 `[DONE: 2026-10-07]`；P1-004 的关闭裁定归 GATE-01。覆盖边界：差分只在被采样的 bar 上生效，预计算信号只是 `index_only`。
- 轮换缺口实机复测：run 3（2026-10-06T11:49:43Z 起）的第一次自然轮换在 2026-10-07 11:19:43 至 44 UTC。账本里 WS_CLOSE（reason rotation）到下一个 WS_OPEN 的缺口：spot_trade 0.289 秒、usdm_market 0.295 秒、usdm_depth_btcusdt 0.566 秒、spot_depth_btcusdt 0.603 秒（修复前 5.15 至 5.53 秒）；同一次轮换丢失的成交号：现货 0 个，USD-M 聚合成交号 2 个（修复前 60 个与 41 个，经 REST 独立核对）；两条深度流在旧连接关闭后 1.12 秒与 1.18 秒内重新桥接。日报行 `rotations (running recorder, last 24 h): 4, hole 0.29-0.60 s`，该次维保 `level OK`、无发现。L-31 因此转为“已实机复测”，先连后断推迟。
- D0-5 范围由 Owner 决定为先只加 ETH（D0-5a）。依据：录制器的 `symbols` 列表派生连接布局（1 至 10 个标的），配置层与路由层本有单测，但此前没有多标的端到端运行证据；BTCUSDT 压缩体量 2026-10-03 至 10-06 为 0.29 / 0.35 / 0.57 / 0.50 GB/天（USD-M 深度约占 70%），ETH 按不超过 BTC 估计；本地 D 盘约 202 GB 可用；轮换时重新桥接的 REST 权重约为预算的三分之一（现货 100/300、USD-M 40/120 每分钟）。推迟项与触发条件：RPI 深度（2026-09-30 实测 BTC、ETH、SOL、XRP、ADA、SUI 上与普通深度逐帧相同、只增加体量，API 吃单方吃不到 RPI 流动性；触发：策略要交易 BNB、DOGE、LINK、PEPE 这类有差异的标的，或探测发现主标的出现差异）；更多标的（触发：ETH 通过、存储策略确定、D1 或 C3 给出标的清单；超过 4 至 5 个标的前需先错开轮换，属代码改动）；先连后断的轮换（触发：实测缺口 ≥ 1 秒，或研究需要无缺口窗口）。
- D0-5a 的执行：本地演练 PR #147（合并提交 `b5e8788`）用合成交易所对 BTCUSDT 与 ETHUSDT 端到端跑 6 条连接、同时轮换、校验与日报，4 个录制器变异体全部被杀死，录制器测试 359 → 360 项；宿主上 21 个核心录制器文件与主干逐字节一致；Owner 在聊天里明确同意宿主写入后，2026-10-07T12:14Z 把 `/etc/hy-recorder/recorder.toml`（已备份）的 `symbols` 改为 `["BTCUSDT","ETHUSDT"]`，`config-check` 通过后重启：run 3 干净停止，run 4 启动（`prev_clean=true`），六条连接 0.56 秒内全部打开，四条深度流 1.97 至 2.46 秒内桥接，无告警类事件。
- 尚缺：D0-5a 的 24 小时影子运行结果（判据同 D0-4：零丢弃、两个标的深度已验证时长不低于 99.9%、429/418/403/451 为 0、同机代理无回归、校验通过、六条连接的第一次轮换缺口都已测量）；站点 D0 保持 `[WIP]`，D0-5 的其余项推迟；SAFE-05 之外的 Stage 0 任务仍待。

**2026-10-07 GATE-01 批 1：审计缺陷关闭清单（状态补录）**：本条据此更新 `1.2`、`1.3` 的站点 A2（`[TODO: P0]` → `[WIP: 执行者@2026-10-07]`）、`2.6`、任务 GATE-01、`4.2` 的 P1-004 与 P2-008 行、`4.3` 的 SUPP-003、005、006、007 行、`4.4` 的 BKL-003，并新增 `4.5`；上文各条 B.3 记录是当时的快照，保持原样。

- 清单与工具（PR #149）：`docs/AUDIT_CLOSURE_LEDGER.md` 对 26 项审计缺陷逐项给出旧标识到现行符号、测试、PR 与 CI run 的映射和六段判定；`tools/closure_ledger_check.py` 机械核对（引用、状态与证据的一致、与本卷表格的一致，`--online` 核对 PR 与 CI run），`--self-test` 含 55 个负向对照。
- 改判：P1-004 `REMEDIATING` → `PARTIAL`（缺准入合同，属 D1）；P2-008 与 BKL-003 `DEFERRED` → `PARTIAL`（原语层联接测试已存在，仅 Windows 编译、CI 从未执行）。
- 更正：SUPP-003、SUPP-005 的描述（凭据加锁次序、环境绑定引用悬挂，不是“ClockSync 内部锁”与“Python 绑定”），SUPP-006、SUPP-007 的 PR 归属（PR #8、#5，不是 PR #60），冻结原文的 `25528c3` 实为 PR #61；P3-002 的依赖钉死现状。
- 计数：`REMEDIATING` 11，`DEFERRED` 3，`PARTIAL` 3，`CLOSED` 9。待 Owner 确认的解释：Fault 段的 `PRESENT:UT` 分级（5 项依赖，3 项 `CLOSED` 在 `--strict-fault` 下降为 `PARTIAL`）。
- 尚缺：批 2——第 7 卷 45 条故障用例的逐项裁定；工具尚未接入 CI（接入是 `ci-spec-verification.yml` 的一步，需 Owner 同意）；站点 A2 保持 `[WIP]`。

**2026-10-08 自查与漂移收口（状态补录）**：PR #149 合入（`16a8c11`）后，对代码、文档与计划做了一轮核对并收口，PR #150。本条据此更新 `0.1` 头表、`1.3` 表后说明与 A2、`1.5.1`、`4.5`、`5.7`、任务 GATE-01 与 REM-0.9、附录 D 的 L-33 至 L-35；上文各条 B.3 记录是当时的快照，保持原样。

- 机械核对无漂移：蓝图 39 个提交哈希全部在主干历史里，58 组“PR 号与哈希”中 51 组等于合并提交（其余是头或基线引用，以及冻结原文的 `25528c3`，实为 PR #61）；25 个站点的图、类名、表三处一致，47 个任务的勾选框与标记一致，第 7 卷 45 条与正文一致；`CLAUDE.md` 的工作流清单属实，四个门禁 workflow 的 `push.paths` 与 `changes` 正则一致；规则集 `master-gate` 与启用时的配置一致；代码扫描、密钥扫描、Dependabot 开放告警均为 0；2026-09-28 以来 236 次 CI 运行中的非成功项均有解释；维保工具快照与主干录制器代码逐字节一致；协议变更日志较 09-29 无新增。
- 发现并处置：模块地图缺 53 个头文件与 4 个可运行程序、README 缺 `recorder/` 与 `tools/` 且构建命令缺 `-DHY_BUILD_DEMO=ON`（本 PR 修复）；`.gitignore` 不含密钥文件名（本 PR 修复）；7 个并发测试不在 CI 的 TSan 清单（L-33，T1 获批）；录制器拉取依赖工作站在线（L-34，接受）；`PositionTruth` 的累加与静默空操作（L-35，未排期）；执行正确性线 6 项任务只完成 SAFE-05、5 个站点逾期（见 `1.3` 表后说明，重排待 Owner）；D0-5a 的 24 小时判定所依赖的会话内定时任务已丢失，改为手动执行。
- 与此前计划的偏离：SAFE-05 的采样不含末根（末根的前缀等于全量）、“缓存”由证据复用替代；GATE-01 批 1 计划写 31 项而交付 26 项裁定（5 条暂缓台账随来源项）、工具文件名与计划不同。
- 尚缺：D0-5a 判定与相关文档更正；GATE-01 批 2；T1 的执行；日期重排。

**2026-10-08 GATE-01 批 2：故障用例复验（状态补录）**：本条据此更新 `0.1`、`1.3` 的 A2、`2.6`、任务 GATE-01、`4.5`、`7.1` 与第 7 卷全部 45 行的“基线”列，以及 FI-005、008、010、016、034、038 的状态与 FI-041 的现状；上文各条 B.3 记录是当时的快照，保持原样。PR #151，基线主干 `6cb56bd`。

- 范围与规则：45 条逐项裁定，规则见 `docs/AUDIT_CLOSURE_LEDGER.md` 的 `1.5`；`tools/closure_ledger_check.py` 增加 `FI` 条目类型与 `nofile:` 引用，核对账本与第 7 卷的状态、验证级别、门禁标签、基线列逐项一致，三个门禁标签各自汇总。
- 结果：`PARTIAL` 20、`NOT_TESTABLE_YET` 25、`IMPLEMENTED` 0，三个门禁全部阻塞；六条改判 `PARTIAL`（见 `4.5`）；FI-041 不关闭。
- 顺带修的工具问题：`--self-test` 与账本内容耦合，换项后会抛栈——改为干净失败；`DEFERRED` 项不再允许没有 `bkl:`。
- 尚缺：任务 GATE-01 与站点 A2 置 `[DONE]`（批 2 合并后由纯文档 PR 填入合并提交）；T1、日期重排。

**2026-10-08 D0-5a 判定通过（状态补录）**：D0-5a 的 24 小时影子运行（run 4，2026-10-07T12:14:10Z 起，BTCUSDT 与 ETHUSDT）已手动判定——会话内的定时任务此前丢失。本条据此更新 `0.1` 头表的数据与投研行、站点 D0 与任务 4.1 的进展、附录 D 的 L-31，以及 REM-0.9 的 2026-10-08 条；上文各条 B.3 记录是当时的快照，保持原样。

- 判定：校验 PASS（FAIL 0，WARN 8——7 条是 run 2 的 USD-M BTC 深度 `KEYFRAME_UNCOVERED`，早于本窗口，1 条是 run 4 仍在运行——INFO 68 是活湖尾部）；零丢弃；ETH 深度已验证时长现货 99.9975%、USD-M 99.9967%（BTC 按账本推算约 99.997%）；429、418、403、451 为 0；同机代理无重启、无 OOM，内存与 IO 压力为 0，CPU 压力 `some` 约 2%（D0-4 约 0.84%，是第二个标的带来的预期增量）。逐项表见 PR #153 的评论（`issuecomment-6060717892`）。
- 第一次轮换（2026-10-08 11:44:12 UTC）：六条连接的缺口 0.292、0.304、0.541、0.650、0.651、0.920 秒；丢失现货成交号 12 个（BTC）与 0 个（ETH），USD-M 聚合成交号 BTC 2 个与 ETH 4 个，run 4 全程没有其他编号跳变；最大缺口离附录 D L-31 的 1 秒触发条件只差 0.08 秒。
- 体量与资源：双标的约 1.2 GB/天（单标的 0.31 至 0.72 GB/天）；录制器单核 4.8%，匿名内存 164 MB；本机 D 盘剩余 201.6 GB。
- 局限：已封存数据覆盖 run 4 的前 23.76 小时，最后不足整点的片段留给下一次每周完整校验；同机进程的证据是状态与现值，没有 D0-4 那样的逐分钟采样对照；BTC 在 run 4 内的已验证时长按账本推算，不是 `verify` 直接输出。
- 同日对齐：录制器 `README.md`、`DATA_DICTIONARY.md` 与部署样例改为双标的（PR #153，`86671ba`）。
- 尚缺：D0-5 的其余项（RPI 深度、更多标的、先连后断的轮换）按触发条件推迟；站点 D0 保持 `[WIP]`。

**2026-10-09 GATE-01 置 [DONE]（状态补录）**：PR #151（批 2，`eae1357`）合入后，本条据此更新 `1.2`、`1.3` 的站点 A2、`2.6` 的“门禁可信度”一条、`4.5` 的引言与任务 GATE-01；上文各条 B.3 记录是当时的快照，保持原样。

- 依据：两批合计 71 项（审计缺陷 26、故障用例 45）已按 `4.1.2` 的六段证据链逐项裁定，关闭清单与核对工具均已在主干（PR #149、PR #151）；Sanitizer 侧的凭据是真实成功的 run `37258555091`，被取消与失败的 run 没有被采用。`[DONE]` 只表示“清单成立”：45 条故障用例没有一条通过门禁（`PARTIAL` 20、`NOT_TESTABLE_YET` 25），11 项审计缺陷仍是 `REMEDIATING`。
- 尚缺：核对工具与站点 html 复现检查尚未接入 CI（建议 T3，需 Owner 同意）。

**2026-10-09 T1 合入（状态补录）**：PR #152（`3abb0e5`，Owner 明确说“合并”）合入后，本条据此更新附录 D 的 L-33；上文各条 B.3 记录是当时的快照，保持原样。

- 内容：TSan 与 ARM64 作业补齐此前从未被构建的带 `concurrency` 标签的目标，本地 `thread` 档与 CI 对齐，新增守卫 `tools/concurrency_targets_check.py`；证据与取舍见附录 D 的 L-33 与 PR #152 的评论。
- 尚缺：守卫接入 CI（建议 T3）；下一次计划的 Sanitizer 运行（2026-10-12 03:00 UTC）是新清单在主干上的第一次例行运行。

**2026-10-10 SAFE-01 切片 1 合入（状态补录）**：PR #156（`7a58b68`，Owner 明确选定并说“合并”）合入后，本条据此更新 `4.2` 的 P2-001、P2-002 行（`REMEDIATING` → `CLOSED`）、`4.5` 的计数、第 7 卷的 FI-037 行、任务 SAFE-01（`[TODO: P0]` → `[WIP]`）与 `0.1` 的“执行正确性线”；上文各条 B.3 记录是当时的快照，保持原样。

- 依据：代码与测试两段在主干上，合并后的 CI Native run `38046172981` 成功；Fault 段按 `1.3` 的解释记为 `PRESENT:UT`（命名的 L0 负向测试），所以 `--strict-fault` 下依赖 `UT` 级证据的项由 5 项变为 7 项（P2-001、P2-002 在其中，它们在该模式下降为 `PARTIAL`）。
- 限度：FI-037 仍是 `PARTIAL`（响应尺寸策略仍无生产调用点）；SAFE-01 的其余部分未动，任务只到 `[WIP]`，站点 B5 仍是 `[TODO]`。核对工具的 `open:` 引用按设计失效后已随本条前移。
- 尚缺：SAFE-01 的其余切片、SAFE-02 至 SAFE-04 与 SAFE-06、私网流迁移；日期重排仍待 Owner 给出产能假设。

**2026-10-10 SAFE-01 切片 2 合入（状态补录）**：PR #159（`8c616a4`，Owner 明确说“合并”）合入后，本条据此更新 `4.2` 的 P1-001 行（`REMEDIATING` → `CLOSED`）、`4.5` 的计数、第 7 卷的 FI-032 行（`PARTIAL` → `IMPLEMENTED`）与故障用例计数、任务 SAFE-01 的完成情况与 `0.1` 的“执行正确性线”；上文各条 B.3 记录是当时的快照，保持原样。

- 依据：代码、类型性质测试与源码扫描护栏在主干上，合并后的 CI Native run `38059104630` 成功；FI-032 是第一条通过门禁的故障用例（`IMPLEMENTED` + `PASS` + 成功的 `run:`）。Fault 段为 `PRESENT:UT`，所以 `--strict-fault` 下依赖 `UT` 级证据的项由 7 项变为 8 项（P1-001 在其中）。P1-001 的 `closure:` 一栏原写“SAFE-01 完成，FI-032 的单测通过，三个结构体同时收口”；按“本项自己的三段证据齐备”关闭，SAFE-01 整个任务仍是 `[WIP]`。
- 限度：快照与 K 线客户端未接线（护栏钉为 `KnownUnwired`，只防连接点增加）；响应尺寸策略、时钟幅度校验、限流归账与类型化许可均未动；任务只到 `[WIP]`，站点 B5 仍是 `[TODO]`。账本里 P2-001 原指向 `endpoint_permitted` 的引用随本条改为 `endpoint_permit`。
- 尚缺：SAFE-01 切片 3（快照与 K 线接线、响应尺寸）及其后的时钟与限流部分、SAFE-02 至 SAFE-04 与 SAFE-06、私网流迁移；日期重排仍待 Owner 给出产能假设。

**2026-10-11 SAFE-01 切片 3 合入（状态补录）**：PR #161（`21154dc`，Owner 明确说“合并”）合入后，本条据此更新第 7 卷的 FI-037 行（仍为 `PARTIAL`，“实测”与基线改为端点一半已对三个 REST 客户端全部接线）、任务 SAFE-01 的完成情况与 `0.1` 的“执行正确性线”；上文各条 B.3 记录是当时的快照，保持原样。

- 依据：代码、类型性质测试与源码扫描护栏在主干上；没有审计项状态变化（`4.2`、`4.5` 的计数不变），FI-037 仍是 `PARTIAL`、门禁 `BLOCKED`（尺寸一半未接线）。
- 限度：响应尺寸策略、时钟幅度校验、限流归账与类型化许可均未动；任务只到 `[WIP]`，站点 B5 仍是 `[TODO]`；上文切片 2 那条“快照与 K 线未接线、护栏钉为 `KnownUnwired`”已被本切片取代。
- 尚缺：SAFE-01 切片 4（时钟幅度与限流）、响应尺寸策略、SAFE-02 至 SAFE-04 与 SAFE-06、私网流迁移；日期重排仍待 Owner 给出产能假设。

**2026-10-11 SAFE-02 合入（状态补录）**：PR #163（`2a7e383`，Owner 明确说“合并”）合入后，本条据此更新 `4.2` 的 P1-003 行（`REMEDIATING` → `CLOSED`）、`4.5` 的计数、第 7 卷的 FI-033 行（`PARTIAL` → `IMPLEMENTED`）与故障用例计数、任务 SAFE-02（`[TODO: P0]` → `[DONE]`）与 `0.1` 的“执行正确性线”；上文各条 B.3 记录是当时的快照，保持原样。

- 依据：代码、类型性质测试、固定种子的模糊测试在主干上，合并后的 CI Native run `38123300184` 成功；FI-033 是第二条通过门禁的故障用例（`IMPLEMENTED` + `PASS` + 成功的 `run:`）。Fault 段为 `PRESENT:UT`，所以 `--strict-fault` 下依赖 `UT` 级证据的项由 8 项变为 9 项（P1-003 在其中）。P1-003 的 `closure:` 一栏原写“SAFE-02 完成，FI-033 的模糊测试报告取得”，两条都已满足。
- 限度：容量仍为 32；`SymbolRules`/`ParsedExchangeInfo` 的同形问题未动；账户拉取的调用方若用两个不同时基的时钟比较，须自己按时钟误差界设置 `max_future_skew_ms`。
- 尚缺：SAFE-01 的响应尺寸策略、时钟幅度校验与限流归账（切片 4，两项设计决策待 Owner 定）、SAFE-03、SAFE-04、SAFE-06、私网流迁移；日期重排仍待 Owner 给出产能假设。

**2026-10-11 SAFE-01 切片 4 合入（状态补录）**：PR #165（`a0a7eed`，Owner 明确说“合并”）合入后，本条据此更新第 7 卷的 FI-040 行（`NOT_TESTABLE_YET` → `IMPLEMENTED`）与 FI-015 行（仍为 `PARTIAL`，“实测”与基线改为偏移校验已接线）、故障用例计数、任务 SAFE-01 的完成情况与 `0.1` 的“执行正确性线”；上文各条 B.3 记录是当时的快照，保持原样。

- 依据：代码、类型与冻结护栏测试、全链失败关闭单测在主干上，合并后的 CI Native run `38135428885` 成功；FI-040 是第三条通过门禁的故障用例（`IMPLEMENTED` + `PASS` + 成功的 `run:`）。FI-015 不转：编排器自己没有时钟就绪门，`submit_order` 在时钟过期时仍以 `NetworkError` 进入既有的不明确路径，也没有“时钟告警”产物。没有审计项因此转态（P1-001、P2-001、P2-002 早已 `CLOSED`），`--strict-fault` 的项数不变。
- 限度：本机时钟偏差超过 5 秒时冷启动现在失败；时钟同步与订单轮询共用 Reconciliation 道；许可可复制；追踪器单线程所有；公开行情客户端不记账。
- 过程记录：本 PR 的 ASan 阶段抓到一个测试 bug（对同一个响应器的 50 次 `sync_clock` 循环，其 `serverTime` 在构造时定死，ASan 下约 125 ms 一次 TLS 往返，第 40 次已落后本地时钟 5 秒以上），已修；本机 WSL2 虚拟机因宿主提交内存被占满两次创建失败（HCS `0x800705aa`），修复后的复核按 `CLAUDE.md` 的回退规则在 `tokyo-vps` 上做；WSL2 ASan 阶段两个并行编译（各约 3.5 GB）会把 7.6 GB 的虚拟机 OOM 掉，现一次只编译一个目标。
- 尚缺：SAFE-01 的类型化时钟令牌与响应尺寸策略、SAFE-03、SAFE-04、SAFE-06、私网流迁移；日期重排仍待 Owner 给出产能假设。

**2026-10-12 SAFE-01 切片 5 合入（状态补录）**：PR #167（`8de0dad`，Owner 明确说“开始”后实现、说“合并”后合入）合入后，本条据此更新第 7 卷的 FI-037 行（`PARTIAL` → `IMPLEMENTED`）与 FI-015 行（仍为 `PARTIAL`，基线与“实测”更新）、故障用例计数、任务 SAFE-01 的完成情况与 `0.1` 的“执行正确性线”；上文各条 B.3 记录是当时的快照，保持原样。

- 依据：代码、类型与冻结护栏测试、逐种类的读取上限单测在主干上，合并后的 CI Native run `38250100406` 成功；FI-037 是第四条通过门禁的故障用例（`IMPLEMENTED` + `PASS` + 成功的 `run:`）。FI-015 不转：编排器自己没有时钟就绪门，也没有“时钟告警”产物。没有审计项因此转态（P1-001、P2-001、P2-002 早已 `CLOSED`），`--strict-fault` 的项数不变。
- 限度：令牌是值不是租约；超限读取与普通读取失败共用 `Read`；`exchangeInfo` 上限 4 MiB → 1 MiB 是唯一的行为变化；公开行情客户端仍不记账。
- 尚缺：编排器级的时钟就绪门与任务 1A.1 的时钟状态机（要先做规格取舍）、SAFE-01 里公开行情客户端的限流归账、SAFE-03、SAFE-04、SAFE-06、私网流迁移；日期重排仍待 Owner 给出产能假设。

**2026-10-13 SAFE-03 切片 1 合入（状态补录）**：PR #169（`38d59cf`，Owner 明确说“开始”后实现、说“合并”后合入）合入后，本条据此更新第 7 卷的 FI-031 行（`NOT_TESTABLE_YET` → `PARTIAL`）、故障用例计数、任务 SAFE-03 的完成情况与标记、`0.1` 的“执行正确性线”以及几处“升级与解决事件尚未持久化”的表述；上文各条 B.3 记录是当时的快照，保持原样。

- 依据：代码、类型与护栏测试、假端口与真实日志的单元测试在主干上，合并后的 CI Native run `38387135049` 成功；P1-002 由 `REMEDIATING` 转 `PARTIAL`（对账路径落地，用户数据流路径未做）。FI-031 转 `PARTIAL` 而不是 `IMPLEMENTED`：用户数据流路径仍无持久出口，启动恢复状态机尚未接入运行中的程序，判定信号是单元测试，没有端到端重启运行日志。故障用例通过门禁的仍是 4 条。
- 限度：队头阻塞；同步 fsync 的时延与成本未测量；ACK 到内存发布之间崩溃的成交不经恢复折进 `PositionTruth`；帧头时间沿用 L-30；`CancelRequested` 订单不再被轮询（既有缺口）。
- 尚缺：SAFE-03 的用户数据流路径与路径 ① 逐分支复核、SAFE-04、SAFE-06、SAFE-01 里公开行情客户端的限流归账与编排器级时钟就绪门、私网流迁移；日期重排仍待 Owner 给出产能假设。

**2026-10-13 SAFE-03 切片 2 合入（状态补录）**：PR #172（`6a3cd87`，Owner 明确说“开始”并定 `kMaxIntentOrphans` 取 4096 后实现、说“合并”后合入）合入后，本条据此更新第 7 卷的 FI-001 行、任务 SAFE-03 的完成情况与路径 ① 的说法、`0.1` 的“执行正确性线”，并在附录 D 新增 L-36 与 L-37；上文各条 B.3 记录是当时的快照，保持原样。

- 依据：代码、类型、真实日志上的单元测试与变异检查在主干上，合并后的 CI Native run `38409128359` 成功。FI-001 仍是 `PARTIAL`：证据仍是单元测试，没有强杀进程的测试，启动恢复状态机尚未接入运行中的程序。路径 ① 的逐分支复核已由 PR #171 补齐（只有测试，没有生产代码改动）。
- 限度：孤儿没有压实归档（L-37）；已终态订单号复用仍会让日志 `Corrupt`；没有运行期孤儿计数；撕裂尾部不做物理截断是既有缺口（L-36），不在本片。
- 尚缺：SAFE-03 的用户数据流路径（并入私网流迁移一起设计）、SAFE-04、SAFE-06、SAFE-01 里公开行情客户端的限流归账与编排器级时钟就绪门、私网流迁移；L-36 是一个独立的候选切片；日期重排仍待 Owner 给出产能假设。

**2026-10-14 SAFE-03 切片 3 合入（状态补录）**：PR #177（`0758969`，Owner 明确说“开始，撕裂字节直接丢弃，允许下载文件”后实现、说“合并”后合入）合入后，本条据此更新第 7 卷的 FI-004 行与“持久化”现状行、任务 SAFE-03 的完成情况、附录 D 的 L-36 与 `0.1` 的“执行正确性线”行；账本 FI-004 的引用与说明同步。

- 依据：代码、类型、真实文件上的单元测试与变异检查在主干上，合并后的 CI Native run `38572490528` 与手动触发的 CI Native Sanitizers run `38566374093` 成功。FI-004 仍是 `PARTIAL`：证据仍是单元测试，启动恢复状态机尚未接入运行中的程序。
- 限度：撕裂字节不保存；运行期没有人读取 `recovered_torn_tail_bytes()`；POSIX 分支的 `truncate_log()` 不在变异检查之内；没有新增 TLA+ 模型；“没有锚点且恰有一帧”的首次追加窗口仍是 `IoError`。
- 尚缺：SAFE-03 的用户数据流路径（并入私网流迁移一起设计）、SAFE-04、SAFE-06、SAFE-01 里公开行情客户端的限流归账与编排器级时钟就绪门、私网流迁移（M0 协议核对已于 2026-10-14 完成，PR #176，`5.7` 的 P-24 至 P-31）；L-37（孤儿压实）仍未排期；日期重排仍待 Owner 给出产能假设。

**2026-10-17 L-38 合入（状态补录）**：PR #180（`53780fd`，Owner 看过计划说“开始”后实现、说“合并”后合入）合入后，本条据此更新附录 D 的 L-38；`docs/NATIVE_ARCHITECTURE.md` 的模块地图随该 PR 一并加了 `ws_frame_limits.hpp`。

- 依据：代码、两个计数测试可执行文件与变异检查在主干上；合并前 PR 的九项必需检查全绿，手动触发的 CI Native Sanitizers run `38908041065` 三个作业成功（ASan+UBSan 完整套件 2412 项 0 失败，含 18 个新测试）；合并后 Main Merge Guard 成功，CI Native run `39026470049` 与 CI Spec Verification run `39026470020` 成功。本机 MSVC 登记 2406 项、运行 2404 项，GCC 14 运行 2412 项，均 0 失败；20 个变异体全部被杀；`latency_bench` 的解析项稳态无退化。
- 限度：每个解析器构造时约 28 MB 地址空间（4 MiB 常驻），分配失败从构造函数抛出，`PublicFeedPipeline::create()` 不拦截；大于 4 MiB 的 body 由“接受并分配”变为“拒绝”，会话读上限本来就挡在同一个数字，只有直接调用 `parse()` 的代码看得到；会话与解析器的联动靠共用常量 `kWsReadMessageMaxBytes`，没有测试证明三个调用点真的传了它；首次触及大帧仍有缺页（不是分配）；REST 编解码器每次调用建局部 parser，按设计每次分配（冷路径）；`latency_bench` 在 MSVC 默认 1 MiB 栈上本来就栈溢出（修复前同样，未改）。
- 尚缺：#179 的 `WsApiCodec` 测试自带的探针副本待 #179 合入后改用共用的 `alloc_probe.hpp`（Tier A）；`latency_bench` 的栈上环改到堆上（极小的 Tier A）。

**2026-10-17 私网流迁移 M1 合入（状态补录）**：PR #179（`4702b20`，Owner 于 2026-10-15 说“合并，按推荐，开始，可以下载”——D1 至 D7 按推荐、M1 开始、允许下载官方文档——后实现，于 2026-10-17 说“合并”后合入）合入后，本条据此更新 `0.1` 的“执行正确性线”、`5.2` 的签名验收说明、`5.7` 的 P-31、`6.1.4` 的“用户数据流”现状行与任务 1A.4 的完成情况；账本 FI-035 的断言与说明随该 PR 一并改过；设计文档 `docs/PRIVATE_STREAM_MIGRATION_DESIGN.md` 的状态（提案 → 已接受）、§4.3、§7 与 §8 已在 PR #174 里同步，该文档随 PR #174（`ec3eea2`）于同日合入主干（M1 的代码头注释引用它）。

- 依据：代码、类型、测试与变异检查在主干上；合并前 PR 的九项必需检查全绿，手动触发的 CI Native Sanitizers run `39028635547` 三个作业成功；合并后 Main Merge Guard 与 CI Native run `39030605787` 成功。本机 MSVC 登记 2478 项、运行 2476 项，GCC 14 运行 2484 项，均 0 失败；ASan+UBSan 目标运行 9 个可执行文件 0 报告；变异检查 93 个变异体中 92 个被预期用例杀死，1 个等价（`ts < 0` 与 16 字节时间戳缓冲的检查冗余），守卫另有 9 个负控。
- 一个测出来的错误：编解码器头注释写着“解析器内存在构造时一次分配”，分配测试的第一版就证明这是错的（simdjson 的 DOM 文档缓冲在第一次解析时才分配，之后每遇到更大的输入重新分配），修法是构造函数自己做一次最大尺寸的预热解析；同一个探针随后对现有行情解析器做的探测促成了 PR #180（L-38）。#180 先于本 PR 合入，本 PR 的测试因此改用它的共用探针（单独一个提交），上一条补录“尚缺”里的“待 #179 合入后改用共用探针”已在 #179 内完成。
- 限度：没有任何代码调用这些类型，也没有对真实或 Testnet 端点验证过——协议事实只来自官方文档，订阅应答的真实形状、`recvWindow` 的真实效果与“同一账户能否在两条连接上同时订阅”仍待 M2 联调与 M5；权重常数来自文档，已知种类的权重变了不会被发现；“拒绝而不是转义”缩小了可发送的值域，将来经 WS API 下单若某个参数需要这些字符，须在那一片单独论证；分配证据只数 `operator new` 系列，不数裸 `malloc`；FI-035 仍是 `NOT_TESTABLE_YET`：编解码器读出佣金，但没有任何代码消费它。
- 尚缺：M2 至 M5（会话、屏障与就绪门、路径 ③、退役与联调）；SAFE-03 的用户数据流路径（并入 M4）、SAFE-04、SAFE-06、SAFE-01 里公开行情客户端的限流归账与编排器级时钟就绪门；L-37（孤儿压实）仍未排期；`latency_bench` 的栈上环改到堆上（极小的 Tier A，已开 PR #182）；日期重排仍待 Owner 给出产能假设。

**2026-10-18 私网流迁移 M2 与 M2b 合入（状态补录）**：PR #184（`f853947`，Owner 于 2026-10-17 看过 M2 的 5 行计划说“开始”后实现、说“合并”后合入）与 PR #185（`781d1f2`，Owner 在合并 #184 的同一条消息（2026-10-17）里说“按推荐，开始 M2b”，实现后于 2026-10-18 说“合并”后合入）合入后，本条据此更新 `0.1` 的“执行正确性线”、`6.1.4` 的“用户数据流”现状行、任务 1A.4 的完成情况与附录 D 的 L-39；设计文档 `docs/PRIVATE_STREAM_MIGRATION_DESIGN.md` 的 §4.3（实现情况）与 §7（M2 改为已完成、新增 M2b 行）同步；`latency_bench` 的栈上环改到堆上已于 2026-10-17 合入（PR #182，`e3678ec`）。

- 依据：PR #184——九项必需检查全绿，手动触发的 CI Native Sanitizers run `39048237479` 三个作业成功（ASan+UBSan 全量 37 分钟）；本机 MSVC 登记 2526 项、运行 2524 项，GCC 14 运行 2532 项，均 0 失败；ASan+UBSan 目标 11 个可执行文件 0 报告；`thread` 层 210 个并发用例通过、三个 TSan 负控都报出数据竞争；本地带 Boost 与 OpenSSL 的 TSan 跑会话测试 36 个 0 报告；变异检查 47 个变异体全部被杀死、守卫 11 个负控符合预期、只有 TSan 看得见的信箱变异体 M9 与 M10 被报告。PR #185——九项必需检查全绿，手动触发的 CI Native Sanitizers run `39094464878` 三个作业成功（ASan+UBSan 全量 37 分钟）；本机 MSVC 登记 2545 项、运行 2543 项，GCC 14 运行 2551 项，均 0 失败、0 警告；ASan+UBSan 目标 6 个可执行文件 0 报告；本地 TSan 跑会话测试 51 个 0 报告；变异检查 39 个变异体中 34 个被杀死（33 个被预期用例）、5 个存活且各有解释（2 个等价、2 个防御性代码没有确定性测试、1 个是没有复现旧缺陷的弱变异体，忠实复现旧顺序的变异体被杀死），守卫 11 个负控符合预期。

- 三个测出来或自己发现的错误：① PR #184 合并时没有设计要求的 `session.subscriptions` 校验——M2 的计划没有把它列进范围，也没有列为非目标，是我的遗漏；在 #184 的正文里披露后由 M2b 补上。② PR #184 正文说四种工厂拒绝都不花预算，核对后只有两种成立（凭据签不了名时先预留了 4 权重）；已在 #184 上贴勘误，M2b 把签名挪到预留之前并补上断言。③ 一个真正的潜伏竞争：`fail()` 与 `end_with()` 先置 `stop_`、后写统计与结束原因，`stopped()` 为真时 `end_cause()` 可能还是 `None`（M2b 第一次完整 ctest 里一个测试因此失败了一次），且 `do_stop()` 可以抢先把原因写成 `Requested` 而 `errors == 1`；M2b 改为先占原因、再写统计、最后置 `stop_`，并用两个自旋测试和忠实复现旧顺序的变异体钉住。

- 限度：会话至今只对本地回环 TLS 服务端测过，没有任何进程创建它，从未对真实或 Testnet 端点验证过——订阅应答、`session.subscriptions` 应答、`retryAfter`、`serverShutdown` 与 ping 节奏都只来自官方文档的形状（见 L-39：交易所是否会在从未 `session.logon` 的会话上回答 `session.subscriptions` 未知）；“恰好一个订阅”是严格的；事件可以早于 `is_connected()` 到达；CI 的 TSan 作业不带 `HY_BUILD_DEMO`，只看得见信箱，会话层的 TSan 只在本地跑；工厂的三个预留一个接一个地做，车道只够付一部分时已预留的部分不退还；两处防御性代码（订阅写完成之前不发第二个写、响应计时器只结束自己武装的那个等待）没有确定性测试。

- 尚缺：M3 至 M5（屏障与就绪门、路径 ③、退役与联调）；SAFE-03 的用户数据流路径（并入 M4）、SAFE-04、SAFE-06、SAFE-01 里公开行情客户端的限流归账与编排器级时钟就绪门；L-37（孤儿压实）仍未排期；日期重排仍待 Owner 给出产能假设。

**2026-10-19 私网流迁移 M3a 合入（状态补录）**：PR #188（`62c4647`，Owner 于 2026-10-18 看过把 M3 拆成 M3a（纯逻辑与门）和 M3b（清扫的传输）的计划，说“开始 M3a”，实现后于 2026-10-19 说“合并”后合入）合入后，本条据此更新 `0.1` 的“执行正确性线”、`6.1.4` 的“用户数据流”现状行、任务 1A.4 的完成情况、第七卷 FI-009、FI-011、FI-020、FI-043 四条（`NOT_TESTABLE_YET` 改判 `PARTIAL`，计数变为 `PARTIAL` 22、`NOT_TESTABLE_YET` 19）与附录 D 的 L-40；设计文档 `docs/PRIVATE_STREAM_MIGRATION_DESIGN.md` 的 §5（M3a 的实现情况）与 §7（M3 拆成 M3a 已完成与 M3b）同步，`docs/AUDIT_CLOSURE_LEDGER.md` 的四条故障用例同步改判。

- 依据：PR #188——九项必需检查全绿，手动触发的 CI Native Sanitizers run `39200977302` 三个作业成功；本机 MSVC 登记 2694 项、运行 2692 项，GCC 14 运行 2700 项，均 0 失败、0 警告；ASan+UBSan 目标 11 个可执行文件与证据线束 0 报告；`thread` 层 210 个并发用例通过、三个 TSan 负控都报出数据竞争；变异检查 133 个变异体（屏障 / 就绪 / 适配器 / 合成就绪 / 编排器 / 排空 124 个，守卫负控 9 个）：104 个被预期用例杀死、6 个被别的用例杀死、6 个在编译期被 `static_assert` 杀死、8 个存活且各有解释（等价或纵深防御），守卫 9 个全部杀死；第一轮 135 个变异体里 14 个存活，推动了一处代码简化（换代处冗余的计数基线重置）和四处测试。

- 偏离设计的三处（PR 正文已披露）与两个测出来的错误：① Gate 2b 放在审计门与熔断门**之后**，不是设计 §5.4 写的“最前面”（审计 sink 必须能记下这次拒绝，熔断被触发时要继续报告自己）；② 预检线束没有接真实的 `StartupRecovery`——线束仍跑在已退役的 listenKey 流上，没有 WS API 的代次可读，用合成就绪加横幅明说，真实接线移到 M5；③ 没有在生产代码里加测试钩子，而是每个夹具带一个 `SyntheticReadiness` 成员（真实组件加脚本化观察）。测出来的错误：④ 随机游走里不带花括号的 `if (…) ASSERT_EQ(…)` 触发 GCC `-Werror=dangling-else`，MSVC 看不见，写完 GCC 构建才报；⑤ “无等待”的哨兵原先是 0，一个（假设的）负的稳态时钟读数会被当成“还在等待”，极端读数测试找出来后改为 `int64` 最小值。

- 限度：屏障与令牌只对脚本化的观察、真实的 `PublicFeedSupervisor` 加假会话和本地回环服务端测过，从未对真实或 Testnet 端点验证过；清扫没有传输、没有进程把真实会话读进屏障，所以真实路径上屏障会一直是 `Sweeping`、每个订单都被拒（失败即关闭）；`stale_after_ms = 60 s` 来自文档记载的 ping 节奏，没有对真实连接测过；令牌不是租约（L-40）；`GenerationMismatch` 是结构上不可达的防御分支；一个与本片无关的发现：Windows 上 `DurableAuditSinkTest.EveryTornPrefixLengthIsCutAndTheLogKeepsGrowing` 在干净主干上 20 次失败 3 次，另一个会话已开 PR #187（只改测试）修它。

- 尚缺：M3b（清扫的跨线程传输、TSan 负控、屏障的 TLA+ 模型）、M4、M5（含真实 `StartupRecovery` 与真实会话读进屏障的接线）；SAFE-03 的用户数据流路径（并入 M4）、SAFE-04、SAFE-06、SAFE-01 里公开行情客户端的限流归账与编排器级时钟就绪门；L-37（孤儿压实）仍未排期；日期重排仍待 Owner 给出产能假设。

**2026-10-20 D0 离线校验的已知缺口确认合入（状态补录）**：PR #190（`58b60d0`，Owner 于 2026-10-19 看过计划说“开始做方案A”，实现后于 2026-10-20 说“合并”后合入）合入后，本条据此更新 `0.1` 的“数据与投研”行、站点 D0 的现状与附录 D 的 L-41；只改 `recorder/**`（校验器、命令行与文档），宿主和录制路径没有动。

- 起因：2026-10-17 的周验证起，`latest.txt` 一直是 CRIT（`VERIFY_FAIL`，随后 `NO_RECENT_SUCCESS`）。两条 `AGGTRADE_ID_GAP` 是同一个事件：2026-10-13T02:20:32.6Z，run 4 代次 6，连接 `usdm_market`（BTC 与 ETH 的 aggTrade、markPrice、强平共用这一条连接），BTCUSDT 缺 2 个聚合成交（`a` 为 3482940130 至 3482940131，13 个 trade id），ETHUSDT 缺 21 个（`a` 为 3115872539 至 3115872559，74 个 trade id），事件时间上分别约 0.70 秒与 0.75 秒。全湖 32,064,804 条 aggTrade 记录（470 段）只有这两处跳号，没有一处回退。归因是推断而不是证实：同连接上两个标的的 `markPrice@1s` 在缺口里照常到达，其余五条连接同一时刻平滑，`q` 连续，账本在缺口的 `q` 区间内没有任何事件，最像交易所侧的推送丢失；本机访问 `fapi` 返回 HTTP 451，没有做 REST `aggTrades?fromId=` 对照（对照也只能证明这些聚合成交存在，证明不了是谁丢的）。账本无从解释这样的缺口，所以 `verify` 永远判失败：维保级别失去区分度（之后任何新的真实失败只让计数加一），`last_verify_utc` 只在通过时更新，每次维保都重跑约两小时的整湖验证。

- 内容：`verify` 的最后一步读数据湖根目录的 `acks.jsonl`（或 `--acks` 指定的文件）。只有 `TRADE_ID_GAP`、`AGGTRADE_ID_GAP`、`MARK_CADENCE_GAP` 可被确认，完整性、顺序、序号空洞、深度缺口都不可；一条确认必须与那条失败的 `code`、`stream`、`run`、`gen`、`q` 与全部 `detail` 逐项相同，至多用一次，匹配的失败降为 INFO（`explained_by` 为 `ACK:<id>`，`RESULT` 行末尾加 `ACKED=<n>`）；写错的行或读不了的文件本身判失败（`ACK_INVALID`，含行号），没有匹配到缺口的确认报 WARN（`ACK_UNMATCHED`，含行号），没有文件就是没有确认。`maint.py` 没改：验证通过后 `last_verify_utc` 与 `last_success_utc` 自然恢复。规则见 `recorder/DATA_DICTIONARY.md` §6，流程（确认前必须查清的四条事实、行格式）见 `recorder/MAINTENANCE.md` 的“已知缺口确认”。

- 依据：PR #190——九项必需检查全绿；`recorder/tests/test_verify_acks.py` 77 个用例（三类缺口端到端、每个身份字段改一位都不匹配、35 种坏行、重复条目、读不了的文件、BOM 与 CRLF、深层嵌套不崩、命令行与 `do_verify`），recorder 套件 444 通过、3 跳过，`ruff` 为零；61 个脚本化变异体全部被杀（第一轮存活 1 个，是应用时的“可确认码”检查，补了手工构造 `Ack` 的单测后杀死）。落地：2026-10-20 把两条确认（`AGG-20261013-BTC`、`AGG-20261013-ETH`）写入本机数据湖的 `acks.jsonl`，刷新运维 `tool\` 快照到 `58b60d0`（旧树留作 `tool.old-20261020`），对含该缺口的整段 `raw/usdm/market/20261013/02-001968.jsonl.zst` 用真实的 `AggTradeVerifier` 复现出这两条失败，两条确认都匹配；随后强制跑了一次维保：`latest.txt` 为 `level OK`，`verify` 为 `RESULT: PASS (FAIL=0 WARN=13 INFO=326 ACKED=2)`，`VERIFY_FAIL` 与 `NO_RECENT_SUCCESS` 两条 CRIT 解除，`state.json` 的 `last_success_utc` 与 `last_verify_utc` 前移到这次运行（耗时 268 分钟，期间本机同时在做别的构建，CPU 被抢占）；同一次运行里最近 24 小时无计划外关闭，六次计划内轮换的缺口为 0.31 至 0.62 秒

- 限度：确认降级的是告警，不是数据——这 23 个聚合成交在数据湖里永久缺失，取数时要避开（它们在 `verify` 里以 INFO 与 `explained_by: ACK:<id>` 出现）；没有 REST 回填，录制器也没有在线的 id 链检测（`GAP_DETECTED` 式），交易所侧丢包仍只有离线校验能发现（L-41）；确认是人工判断，护栏是逐项精确匹配、确认前的四条事实、每次维保 `verify:` 行里的 `ACKED=<n>`，以及删掉一行失败就回来；确认文件在数据湖里，不入库。同一天的另一个观察：2026-10-19 共 11 次 `STREAM_STALL`，其中 9 次集中在 12:08 至 13:54Z（6 次在 `usdm_depth_ethusdt`），每次重连空洞 0.48 至 2.83 秒，数据无损坏，此后没有再出现；全账本合计 22 次，另两处集中在 10-05 的出口抖动与 10-16 的宿主重启日；未处理。

- 尚缺：新缺口出现时按 `MAINTENANCE.md` 逐条查清再写确认；是否补洞（REST 回填需要不被 451 的出口，湖里还要有区别于 WebSocket 原文的记录种类）是另一个 Tier B 计划；M3b（私网流迁移的清扫传输）已在 PR #191 等 Owner 的“合并”，其他 Tier B 项仍待 Owner 选定。

### B.4 v2.6.1（整合升级版）

**结构变更**

- 文档重构为“元数据区 + 站点图 + 按技术域分卷 + 附录”四段式结构，正文主体改为卷、章、节、条目四级。
- 新增技术路线站点图（线路总览与站点明细），并确立“合并即同步”的更新协议。
- 新增扩展接入点、设计依据与模块边界三类结构化标注，作为后续增删的官方接入位置。
- 三类结构化标注由章节内就地注释改为 `附录 E` 集中登记，正文不再出现原始 HTML 注释；标注在代码围栏内逐行保留原始语法，兼顾渲染安全与脚本可解析性。
- 新增 `附录 E 结构化标注索引` 与 `0.5 结构化标注与机器可读索引`，同步更新目录、术语表与站点图更新协议。
- 新增术语表、待审查队列与已知限制清单三个附录；变更日志改为全系列聚合。
- 移除全部示例代码片段，改为语义表格描述；修正数学公式与图表语法以符合标准渲染规范。
- 新增同源交互视图：`tools/doc_site/build_site.py` 从本 Markdown 解析生成单文件、零外部请求的 `.html`，站点图在该视图中以线路动画与筛选呈现，`tools/doc_site/verify_site.py` 对二者做逐项一致性校验；本 Markdown 保持权威副本地位，生成物不含手工数据与生成时间戳。

**内容整合**

- 将此前以“修订说明”“更正批注”“脚注标记”形式存在的全部修正**无痕并入正文**，正文中不再保留对历史表述的对照批注。
- 将后续特性、优化项、技术债务与规划工作按主题归入对应卷章，其中安全债务、终态持久化、熔断、门禁可用性、数据录制、投研治理与账务运维均已落位到具体章节与站点。
- 目录与全部页内锚点按新结构重新生成并逐条校验。
- 修正 `1.2` 线路总览与 `1.3` 站点明细之间唯一一处状态冲突：A0「平台门禁能力决策」的节点标记与类名原为已完工，与该节点自身的内联标记及明细表的待实现状态相互矛盾，现统一为待实现；其余 23 个站点的标记、类名与明细表状态经逐项比对一致。

**事实更正（相对冻结原文 v2.5.6）**

| 类别 | 数量 | 要点 |
| :--- | :---: | :--- |
| 事实性错误 | 7 | 已废弃组件被写为实施前置；平台门禁能力被假定存在；周更检测作业被假定可运行；缺陷定位指向无构造函数的文件；文档漂移位置指向已修好的文件；合并守卫策略方向写反；不存在的 MSVC 作业被假定会失败 |
| 严重失真 | 12 | 已存在的存活订单驱动器被列为待实现；演练 harness 的“零网络写入”实为零订单写入；告警打印被描述为流程停止点；零调用点的校验函数被当作已生效；白名单上界被当作已修复；终态持久化范围少算一条同形路径；内存锁存被当作不存在；枚举缺省分支被当作现存未定义行为；过期注释被当作唯一问题；签名策略被以现在时描述；定点舍入能力被高估；目标架构类型被以现在时描述 |
| 遗漏 | 10 | 合并区间漏列 16 个 PR；当次推送仅 3 条通道运行的实测；代码扫描空绿；合并守卫的回滚方式；本地落后提交数确认；研究栈规模实测；两个被引用文件不存在；形式化模型自述缺 3 个章节；规格修订编号口径歧义；演练证据文件的未跟踪状态 |
| 语义收紧 | 6 | 工作树与分支概念分离；“已合入”与“已验收”分层；不可执行动作改为可执行表述；删除无法核验的关注数；补充检测作业当前是否跑得完；截图证据的时点声明属性 |

**2026-09-26 在制验证补录（历史记录）**：本条记录 6b-0b 尚未合并时的中间状态；最终状态见下方合并收尾条目。

**2026-09-26 V11/V12 变异补验**：补上两项原先仅在编译期失败的变异的运行时负控：分别移除 `ready_for()` 的环境、构建绑定比较，同时显式消费未使用形参，使 MSVC `/WX` 构建成功；各有 2 项绑定测试按预期失败。恢复原件并核对哈希及标记清零后，相关 46 项均通过。历史 162 项运行日志在仓库外，无法当作当前版本的完整 CI 运行证据；B2 保持 WIP、无完成日期。

**2026-09-26 跨平台补验**：WSL/GCC-14 `none` 全量 CTest 2032/2032（并行 8，27.89 秒），替代早先超时的串行尝试；同一工作树的 39 项新测试在 GCC `none` 随机顺序 30 轮与 ASan+UBSan 随机顺序 10 轮均通过，无 sanitizer 报告。属于本地运行结果，CI 与主干合并证据尚缺，站点状态不变。

**2026-09-26 G3 存活项重判**：将原“等价/冗余”改判为可触发的测试缺口；增加限流配置耗尽与真实编排器禁止提交的负控。G3 变异在 MSVC `/WX` 下可编译，导致该负控失败（原默认预算误放第 73 笔），恢复原头文件后相关 47/47 通过；其余 11 项在 `6.1.3` 逐项说明边界。全量 MSVC/GCC 需基于新增负控后的版本再验，B2 仍为 WIP。

**2026-09-26 当前版本完整变异终态补验**：MSVC 全量 2036 通过、1 跳过（共 2037 项）；WSL/GCC-14 `none` 全量 2033/2033；ASan+UBSan 定向 40/40；GCC `none` 随机顺序 30 轮与 ASan+UBSan 随机顺序 10 轮，均每轮 40 项通过；当前版本 162 项变异 152 捕获、10 存活、0 编译失败，原件恢复哈希一致。ARM64 与远端 CI 已取得成功终态，PR #108 合并证据见下一条。

**2026-09-26 远端门禁终态补录**：PR #108 合并提交 `8d81fda` 与最终 follow-up PR #110 均取得 CI Native、CI Spec Verification、CI Native Sanitizers 的成功结果；最终 follow-up run `36238442566`、`36238444607`、`36238447723` 可定位，Sanitizers 的 ASan+UBSan、TSan/负控与 ARM64 job 均成功；合并后 Spec run `36242510677` 与 Main Merge Guard `36242510653` 亦成功。

**2026-09-26 B2/NOW-01 合并收尾**：PR #108 已合入远端主干，merge commit 为 `8d81fda`；验证收尾 PR #110 合并为 `5aa4242`，合并后主干包含 `VerifiedDryRunEvidence`、测试注册与 harness 接线。基于代码、合并、运行和平台四类证据，B2 站点、NOW-01 子批次与 `1.2`/`1.3`/`6.1.3`/附录 B 已同步标为 `[DONE]`。路线图元数据随后由 docs-only PR #111 合入，不改变已合入的 6b-0b 代码。

### B.5 v2.6.0（证据核验修订版）

- 以本地工作树静态读取、远端 PR 与 CI 记录、平台接口实测三类证据，对全部状态断言逐条复核。
- 确立证据分级（代码、合并、运行、平台）与 `UNVERIFIED` 标注规则。
- 引入门禁可用性修复作为最高优先先决项。
- 更正缺陷定位、扩展终态持久化范围、修正固定点算术能力口径。

### B.6 v2.5.6（冻结基线）

- 冻结基线为提交 `8ed8a46`（PR #69）。
- 建立审计缺陷映射矩阵、补充审计台账与暂缓台账三张表。
- 建立 41 项故障注入注册表与标签门禁判定准则。
- 建立分阶段垂直切片实施路线。
