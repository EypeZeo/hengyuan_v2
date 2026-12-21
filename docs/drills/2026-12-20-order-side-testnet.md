# 订单侧核查：Testnet 真实交易所运行（2026-12-19 至 2026-12-20）

## 范围

- 对应 LEDGER-01 的"订单侧"核查（`spot_ledger_order_side.hpp`、`spot_ledger_order_side_probe.hpp`）：reconcile gate 在余额出现差异时，向交易所查询订单自己的成交记录，与账本已入账的数量比较，判断差异是否是"账本还没收到的成交"。
- 目标是第一次在真实交易所上让这条路径跑到 `LedgerBehindFits`。**这个目标没有达到**，见"结果"。
- 只用 Testnet。没有生产凭证，没有生产资金。运行用的 Testnet 软件测试私钥由 Claude 在会话里生成并签发，仅用于本机的 Testnet scope，不进入仓库。

## 方法

- 工具：`live_submit_preflight_harness --scope-run TESTNET`，环境变量 `HY_SPOT_LEDGER=1` 与 `HY_TESTNET_USER_DATA_HOLD=2:8000`（每收到 2 笔成交，把用户数据流扣住 8 秒；只在 Testnet scope-run 下生效，实现见 `user_data_hold_relay.hpp`）。
- 订单：用 `hy_scope submit` 交替提交 BTCUSDT 的 SELL 与 BUY 限价单，数量 15 tick（0.00015 BTC），价格越过对手价以便立即成交。
- scope 授权：策略版本 2，单笔名义上限 25，总敞口上限 60,000 USDT（测试账户本来就持有约 1 BTC，敞口上限要高于它）。
- 并发测试 `test_user_data_hold_relay_concurrency` 在 WSL2 的 thread 档通过，249/249，4 个 negative control 仍然报出 data race；它已加入 TSan 与 ARM64 的目标列表。

## 结果

### 第一次运行（1500 秒）

| 项 | 值 |
| --- | --- |
| 下单 | 5 笔限价单成交，加上更早一次运行留下的 1 笔挂单（6477908） |
| hold | 进入 HOLDING 两次，每次都按时释放 |
| gate | 第一次 hold 期间 `blocked (balance_mismatch)`：BTC 期望 100075000，实际 100090000，`could_be_in_flight_fill=yes`，释放后回到 `verified`（`comparisons=136 differences=0 deferred=1`） |
| 订单侧 | `order_side=no_evidence order_side_queries=1` |
| 账本 | `trades_seen=5 posted=5`，`clean=yes healthy=yes`，BTC delta -15000，USDT delta +696885900 |

- 账本的 5 笔成交与交易所 `myTrades` 一一对应（成交号 1430549、1430552、1430561、1430568、1430578）。
- 6477908 不在账本里的原因：它是更早一次运行挂出的限价买单，一直没成交，直到 09:11:29（UTC）才成交，已经在这次运行结束之后。它不是漏记。

### `no_evidence` 的原因（本次新发现）

第一次运行的日志只有 `order_side_queries=1`，那是 gate 调用探针的轮数，不是向交易所发出的查询数。给探针加上"最近一轮"诊断（`SpotLedgerOrderSideProbe::last_round()`，harness 在 gate 差异那一行之后打印）后重跑，同一场景得到：

```
Spot ledger order side last round: open=1 answered=0 asked=0 first_unanswered_outcome=-1 feeder_complete=yes port_valid=yes ... | probe rounds=1 queries=0 unanswered=0
```

- `open=1 asked=0`：账本侧的 feeder 认为有 1 笔订单可能还会成交，但 reconcile tracker 里没有这笔订单的记录，探针没有可发的查询，于是整轮证据不完整。
- 原因是下单响应已经是 FILLED 的订单不会被推进 reconcile tracker，而 feeder 在下单时就保留了它，直到收到成交回报才关闭。回报被 hold 扣住时，这笔订单正是"交易所已成交、账本还没入账"的那一种，也是这个探针要查的那一种。
- 所以探针在它最该起作用的场景里拿不到证据。这不是网络或交易所的问题。

### 恢复订单让整条提交路径起不来（本次新发现）

第一次运行结束时留下一笔未成交的挂单。重启后：

- `recovered_orders=1 applied_orders=1`，barrier sweep 超时：`sweeps_completed=0 sweep_timeouts=1`，`readiness: authorized=0`，没有任何新订单被接受。对照：没有恢复订单的运行里 `sweeps_completed=1`，`authorized=6`。
- 原因：`durable_audit_sink.hpp:checkpoint_to_order_record` 产生的恢复记录没有 `rules_snapshot_at_submit.symbol`，`binance_private_rest.hpp:query_order_impl` 对空 symbol 一律返回 `NotSent`，所以 reconcile 永远问不出这笔订单的结局。
- 验证：在 `startup_recovery.hpp:apply_recovery` 里把已有的 `rules` 填进恢复记录后（仅本地实验，没有提交），同一场景 sweep 完成（`sweeps_completed=1 sweep_timeouts=0`）。
- 这也让第二次运行一开始的探针询问得到 `NotSent`（`first_symbol_empty=yes`）。

### 第二次运行（带上述实验补丁，用于越过恢复订单）

下了 4 笔订单（SELL、BUY、SELL、BUY，订单号 6539230、6539254、6539316、6539375），全部 `accepted`。hold 进入 HOLDING 两次，gate 两次 `blocked (balance_mismatch)` 后恢复 `verified`，两次订单侧结果都是 `no_evidence`，诊断都是 `open=1 asked=0`。账本入账 4 笔（`trades_seen=4 posted=4`，`clean=yes healthy=yes`），BTC delta 0，USDT delta +293250；`readiness: authorized=4`，`sweeps_completed=1`。

## 能证明什么

- hold 中继能在真实交易所上让账本稳定地落后于交易所，gate 能发现这个差异、标出 `could_be_in_flight_fill=yes`，并在流恢复后回到 `verified`。
- 账本入账的成交与交易所记录一致。
- 订单侧探针接入真实 gate 并被调用；它的"最近一轮"诊断能说明为什么没有证据。

## 不能证明什么

- **订单侧探针没有在真实交易所上产生过证据。** `LedgerBehindFits` 只在单元测试里出现过，真实运行两次都是 `no_evidence`。
- 没有验证带手续费或 BNB 抵扣的路径：这个 Testnet 账户手续费为 0。
- 单个账户、单个交易对、两次运行，不是统计结论。
- 实验补丁（恢复记录填入 rules）没有合入，也没有回归测试；它只证明了原因。

## 状态影响

- 没有关闭任何 FI 条目，没有改变任何 FI 状态。
- 两个新发现需要各自的设计与修复，不在这个分支里做：
  1. 订单侧探针要覆盖"下单响应已 FILLED、成交回报未到"的订单（tracker 里没有它）。
  2. 恢复出来的在途订单要带上 symbol，否则 reconcile 无法解决它，barrier sweep 超时，提交路径起不来。

## 后续（探针覆盖 FILLED-at-submit 订单）

- 发现 1 的修复在分支 `claude/order-side-feeder-expectation`：`SpotLedgerFeeder::expectation_for` 用 feeder 在下单登记时保留的内容（coid、symbol identity 里的名字、side、三个 scale、下单价与下单量）构造查询期望，`SpotLedgerOrderSideProbe::collect` 对 feeder 仍开着而 tracker 不持有的订单用它去问交易所。这需要 `OrderFillContextEntry::intended_price_ticks`（交易所回答要与下单价逐字段匹配，解析器没有放宽）。价格、数量或 identity 缺失时不发查询，计入 unanswered，证据保持不完整（`first_unanswered_outcome=101`）。
- 这只有单元测试证据（`OrderSideProbeUntrackedTest`）。真实交易所上是否产生 `ledger_behind_fits` 仍待 Testnet 重跑（`HY_TESTNET_USER_DATA_HOLD=2:8000`）。

## 第三次运行：#409 与 #410 合并后（master b44ee57）

修复合并后，用新建的 Testnet store（`hy_r6_prepare_drill --empty`，新的软件测试私钥）在 master 上重跑，同样的 hold 设置（`HY_TESTNET_USER_DATA_HOLD=2:8000`）。

| 项 | 值 |
| --- | --- |
| 下单 | 9 笔限价单：8 笔成交并入账，1 笔挂着没成交、运行结束后撤销；`readiness: authorized=9`，没有恢复订单 |
| hold | 进入 HOLDING 4 次（`holds=4 fills_seen=8`），每次按时释放 |
| gate | 两次 hold 期间 `blocked (reason=ledger_behind_orders)`，释放后回到 `verified`；收尾 `comparisons=80 differences=0 deferred=3` |
| 订单侧 | 两次都是 `order_side=ledger_behind_fits`：BTC 实际比账本多 15000（在途 BUY，`expected=100090000 actual=100105000`）和少 15000（在途 SELL，`expected=100090000 actual=100075000`） |
| 诊断 | `open=2 answered=2 asked=2`（第一次）、`open=1 answered=1 asked=1`（第二次），`first_unanswered_outcome=-1`，`first_symbol_empty=no` |
| 账本 | `trades_seen=8 posted=8`，`rejected=0 unconfirmed=0`，`clean=yes healthy=yes`；BTC delta 0，USDT delta +207750 |

- 这是订单侧探针第一次在真实交易所上给出非 `no_evidence` 的结果，方向和数量都与交易所一致。
- 其中一笔 SELL（6604398）下单时是 NEW（挂着），之后才成交，账本最终也入账，说明"挂单后成交"的订单与"下单即 FILLED"的订单在这条路径上都能被覆盖。
- 在此之前第一个 store 出现过一次 POST 没有送到交易所（`state=4` Ambiguous，交易所上没有对应订单），这是网络抖动；这笔 Ambiguous 订单挡住了后续所有下单，所以该 store 作废、重建。它说明一笔没有结局的 Ambiguous 订单会让提交路径一直关着，这是预期行为，不是缺陷。
- 运行结束时有一笔自己下的 BUY 还挂着（6605091），已在交易所上撤销（Testnet）。

### 这次仍然不能证明什么

- 仍是单个账户、单个交易对、手续费为 0，带手续费或 BNB 抵扣的路径没有验证。
- hold 期间 gate 是否正好做一次比较有运气成分：同一次运行里 4 次 hold 只有 2 次碰上 gate 比较；没碰上的两次什么都没有发生，不算失败。
- `LedgerBehindNoFit`、`LedgerAheadOfOrders` 等其它判定仍然只有单元测试证据。
- 恢复订单路径（#410）在这次运行里没有被触发（没有恢复订单）。它在重启场景下的真实效果见下一节。

## 第四次运行：留一笔挂单后重启（2026-12-21，master 567e700）

目的：在真实交易所上看 #410（恢复出来的在途订单带上 symbol）的效果。第一次运行里这个场景让 barrier sweep 超时、`readiness: authorized=0`。新建 Testnet store（新的软件测试私钥），不用 hold，`HY_SPOT_LEDGER=1`。

步骤与结果：

| 步骤 | 做法 | 结果 |
| --- | --- | --- |
| 1 | 启动，安装第一份 grant，提交一笔 BUY 限价单，价格低于买一约 1500 USDT（挂单） | 订单 6870829 `accepted state=2`，交易所上是 NEW，没有成交 |
| 2 | 用 `taskkill /F` 强制结束 harness（模拟崩溃，挂单仍在） | 结束进程前交易所上查到订单是 NEW |
| 3 | 同一个 store 重启 | `Scope recovery: high_water=1 active=0 unresolved=1`；`recovered_orders=1 applied_orders=1`；`sweeps_completed=1 sweep_timeouts=0`；`barrier=Reconciled` |
| 4 | 安装新的 grant，提交一笔越过对手价的 SELL | 订单 6871252 `accepted state=6`，已成交 15 tick；`readiness: authorized=1` |
| 5 | 在交易所上撤销 6870829（Testnet，用测试密钥的独立脚本） | 交易所上 CANCELED |
| 6 | 再次重启同一个 store（60 秒） | `Scope recovery: high_water=2 active=0 unresolved=0`；`recovered_orders=0`；`sweeps_completed=1`；`authorized=0`（这次没有下单） |

- 对照第一次运行：同样是"一笔未成交挂单 + 重启"，当时 `sweeps_completed=0 sweep_timeouts=1 authorized=0`，没有任何新订单被接受；现在 sweep 正常完成，恢复订单存在时新订单能被接受并成交。
- 步骤 5 到步骤 6 之间恢复订单从 `unresolved=1` 变为 `unresolved=0`，说明 reconcile 向交易所问到了结局（CANCELED）并落盘。这一次的运行中没有直接打印恢复订单的结局，是靠下一次启动的恢复计数推断的。
- 账本：`trades_seen=1 posted=1`，`clean=yes healthy=yes`，BTC delta -15000，USDT delta +675409500，与交易所成交 1469211 一致；重启后账本以 `opening: recovered` 接上。
- 结束时交易所上没有挂单；store、测试私钥与签名文件已删除。

### 这次不能证明什么

- 只有一个恢复订单、一个交易对、一次运行；订单在重启期间状态没有变化（始终 NEW），没有覆盖"重启期间已成交"或"重启期间部分成交"的恢复订单。
- 恢复订单的结局是靠重启计数推断的，不是日志里的直接记录。
- 手续费为 0，带手续费或 BNB 抵扣的路径没有验证。
- 起步时 harness 有两次 `TlsHandshake` 失败（`could not read the account uid`），重试后正常；这是网络问题，和被验证的路径无关。
