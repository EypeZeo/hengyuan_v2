# 撤单重发的 Testnet 演练(2026-12-25)

## 范围

- 对应 1A.7-C2 的撤单重发:`--cancel-only` 持 Owner 授权时,对一笔一直没有终态的撤单用同一订单号和同一别名再发一次 DELETE。
- Spot Testnet,交易密钥为 `.env.r6-trade`,下单和撤单的 Owner 签名用本次生成的软件 P-256 测试密钥(演练后删除)。没有生产凭证和资金。
- 本机 Windows MSVC Release 构建,代码为 `3cd7de7`。

## 做法

"撤单准备已落盘、DELETE 没发出"由离线子命令 `hy_r6_prepare_drill --cancel-prepared` 造出,撤单执行路径没有加任何故障注入。

| 步骤 | 结果 |
|---|---|
| `hy_r6_prepare_drill --empty` 建存储,登记下单与撤单公钥 | 完成 |
| `--scope-run TESTNET` + `hy_scope submit` 挂 `BTCUSDT` 买单,15 tick(0.00015 BTC),价格比买一低约 2% | orderId 8446873,价格 48120.17,`NEW`,成交 0 |
| 强制结束 `--scope-run` 进程,运行 `--cancel-prepared ... --scales 2 5 8` | 写入准备帧,别名 `HYC-402aa9880551370add2c98d97a8d7a21`;交易所订单仍 `NEW` |
| `--cancel-only`,**不签**授权书(反向对照,45 秒) | `CANCEL_UNKNOWN`,退出码 2;订单仍 `NEW` |
| `--cancel-only`,签授权书 | `Owner grant installed.` → `CANCEL_UNKNOWN ... Sending the same cancel again` → `Cancellation confirmed and recorded.`,退出码 0 |
| 交易所核对 | 订单 `CANCELED`,成交 0,无挂单 |
| 第三次 `--cancel-only` | `No unresolved orders in the log.` |

## 别名复用试探

另挂两笔 `LIMIT_MAKER` 买单(orderId 8448022、8448023),用同一个撤单 `newClientOrderId` 先后撤销:两次都是 HTTP 200、`CANCELED`,响应回显该别名。之后无挂单。
即 Testnet 在第一笔订单撤销后,接受同一个别名用于另一笔订单的撤销。

## 不能证明什么

- 本次重发发出的 DELETE 是这个别名第一次到达 Binance。"第一次 DELETE 到达了交易所但没生效"造不出来。
- 进程中断是用工具写日志模拟的,不是在发送瞬间真的崩溃。
- 别名试探是两笔不同订单的顺序撤销,不是同一订单上两个在途的同名 DELETE;生产环境的别名规则未验证。
- 按订单号查询时返回的仍是原 `clientOrderId`,看不到撤单别名,与 2026-11-20 的记录一致。
