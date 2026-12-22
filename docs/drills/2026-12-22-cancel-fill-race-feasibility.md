# 撤单与成交竞态的 Testnet 演练：可行性核对（2026-12-22）

## 范围

- 对应 1A.7 里"撤单与成交竞态仍待 Testnet 验证"（FI-016、FI-053）。目标：让一笔工作单在撤单请求在途时被成交，观察撤单收敛和累计成交入账。
- 只用 Testnet 软件测试密钥，没有生产凭证和资金。没有写任何代码，没有提交过演练结果。

## 方法

- 撤单一侧用现有的 `live_submit_preflight_harness --cancel-only`：打开已绑定的 store，恢复工作单，由 Owner 授权文件（`owner-cancel-<activation>.grant` 与同名 `.sig`）放行后发一次 DELETE。竞态窗口在授权文件安装之后、DELETE 发出之前。
- 成交一侧：另起脚本用同一账户的 `selfTradePreventionMode=NONE` 下一笔对手单去吃这笔挂单。

## 结果：造不出可控的竞态

- 一个挂单要被对手单吃到，它必须是该方向上的最优价（价格优先），或者排在队首。BTCUSDT 在 Testnet 上价差一直是 1 个最小价位（0.01）：15 次采样全是 0.01，买一约 4.1 至 4.8 BTC、卖一约 55 BTC，都是别人的挂单。
- 我的买单要么落在买一（排在 4 BTC 以上的队尾），要么在买一之下（被买一先吃）；价差只有一格，插不进去。对手卖单会先吃掉买一的全部，再轮到我的单，需要卖出远超账户持有量（约 1 BTC）的数量。
- 试探：把买单挂在买一加一格，它正好等于卖一，直接成交（订单 7166930，立即 FILLED，不是挂单）；随后同价的卖单（7166931）只是挂着，之后已撤销。**这次试探没有检验 `selfTradePreventionMode=NONE`**：买单是被卖盘吃掉的，没有发生同账户互吃，所以同账户自成交是否可行仍然未知。
- 第二个 Testnet 账户也不能解决：队列优先是交易所范围的，不是账户范围的。

## 能证明什么

- 在当前 Testnet 的 BTCUSDT 盘口上，没有办法让一笔自己的挂单在指定时刻成交，所以这条竞态现在不能在 Testnet 上按需复现。
- 没有残留：交易所上没有挂单（核对过），没有留下 store、密钥或进程。

## 不能证明什么

- 没有验证撤单与成交竞态本身，也没有验证撤单响应在订单已成交或部分成交时的真实样子。该项在 TODOLIST 里仍然是"仍待 Testnet 验证"。
- 价差只采样了一小段时间（15 次，约 30 秒）；盘口在别的时段可能出现多格价差，那时可以按这里的方法再试。

## 可能的出路（需要 Owner 决定，不在本次范围）

1. 换一个盘口薄的 Testnet 交易对：线束固定为 BTCUSDT 单标的，改动属于设计变更。
2. 在原生层加一个故障注入点，在 DELETE 前后让测试服务端把订单改成成交状态：覆盖的是本地收敛逻辑，不是真实交易所的响应样子，离线测试里已有近似覆盖。
3. 等盘口出现多格价差时按需重试，成本低，但不能保证出现。

## 后续（同日）：取到交易所响应样本，并补注入测试

Owner 选了第 2 条。原记录说注入覆盖不了真实响应样子，这一点改用另一种方式补上：不抢竞态，直接对一笔已经结束的订单发 DELETE。

### Testnet 样本

| 订单 | 下单结果 | 随后 DELETE | 再按 `orderId` 查 |
| --- | --- | --- | --- |
| ETHUSDT 4713241（买 0.004） | `FILLED` | `400 {"code":-2011,"msg":"Unknown order sent."}` | `FILLED`，原 `clientOrderId`，`orderListId:-1` |
| BTCUSDT 7182145、7182162 | `EXPIRED`（`expiryReason: EXECUTION_RULE_PRICE_RANGE_EXCEEDED`） | 同上 `-2011` | `EXPIRED`，成交量 0 |

- BTCUSDT 当时的参考价是 25282.62，价格区间规则是 ±15%，而盘口在 29736 / 29819，落在区间外，所以吃单一律 `EXPIRED`。在这种时段用 BTCUSDT 做成交类演练会失败。
- 取样后两个交易对都没有挂单。账户的测试资产多了 0.004 ETH。

### 注入测试（`native/tests/test_binance_private_rest.cpp`）

测试服务端在 DELETE 到达时把订单改成已结束，其余走真实代码（撤单执行器、启动恢复、对账查询、持久日志）。生产代码没有改。

- `DeleteAfterFullFillResolvesToFilledOnRestartAndCountsTheFillOnce`：执行器收到 `-2011` 后不记终态；重启后按 `orderId` 查到 `FILLED`，释放槽位，成交量只记一次；第三次启动没有待恢复订单，也不再发 DELETE。
- `DeleteAfterExpiryResolvesToExpiredOnRestartWithNoPosition`：同上，终态为 `EXPIRED`，持仓为 0。
- `PartialFillBetweenReadAndDeleteIsRecordedWithTheCancel`：读到工作单之后、DELETE 之前发生部分成交，撤单返回带成交量的 `CANCELED`，日志收口。

去掉 `CancelRequested` 到 `Filled` / `Expired` 的合法查询转移后，前两个测试失败。

### 仍不能证明什么

- 交易所端 DELETE 与撮合同时到达的情形。
- 部分成交后撤单的响应样子没有从 Testnet 取到，测试用的是构造的响应。
- 线束（`--cancel-only` 之后重启）没有在 Testnet 上按这条路径跑过。

