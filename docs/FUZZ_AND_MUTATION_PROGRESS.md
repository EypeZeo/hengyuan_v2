# 解析器 fuzz 与变异测试清扫：进度

目标：给处理外部输入的解析器建立 fuzz 目标并长跑，同时对关键头文件做自动化变异清扫，把存活变异补成测试或逐条写明等价理由。全程离线、确定性（fuzz 用固定种子，变异用固定抽样种子），不使用任何凭据、不连交易所。
本文件随每个 PR 更新；上下文被压缩后先读它再继续。

## 里程碑

| 里程碑 | 内容 | 状态 | PR |
|---|---|---|---|
| F1 | fuzz 驱动 + decimal、durable frame 两个目标 + 重放 ctest + 语料 | 已提交，等 CI 与合并 | FUZZ_PR |
| F2 | leading_error_code、用户数据事件解析、WS API codec 三个目标 | 未开始 | |
| F3 | 在远程验证机上长跑（address 档），语料与结果入库 | 未开始 | |
| C1 | tools/mutation_sweep.py + mutation_targets.json + 自测 | 未开始 | |
| C2 | 清扫 spot_ledger_projection、durable_spot_ledger、spot_ledger_feeder、spot_ledger_reconcile_gate | 未开始 | |
| C3 | 清扫 binance_private_rest 相关头、order_tracker | 未开始 | |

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
| leading_error_code | `binance_private_rest.hpp:leading_error_code` | 与朴素参照一致 | F2 |
| 用户数据事件解析 | `binance_user_data_event.hpp` | 待 F2 阅读后写明 | F2 |
| WS API codec | `binance_ws_api_codec.hpp:WsApiCodec::parse` | 待 F2 阅读后写明 | F2 |

### 观察（不是缺陷结论）

- `parse_decimal_to_ticks_with_scale` 与 `parse_balance_decimal_to_ticks` 接受空整数部分（".5" 解析为 0.5）。头文件注释没有说这是允许还是不允许；fuzz 的参照实现按现状接受，并把它记在这里，等 Owner 看是否要收紧。币安不会发这种串。
- `decode_order_event_frame` 对任何合法的 `DurableRecordType` 都返回 Ok，不要求是 OrderEvent；编码只会写 OrderEvent。调用方（recovery_scan）负责按类型分派。断言里没有要求两者一致。
- 解码会就地把 `client_order_id` 与 `detail_msg` 的末字节置 0，而原 MAC 覆盖的是未置 0 的线上字节；所以"解码后重新编码"得到的 MAC 与原帧可以不同，断言比较内容而不是 MAC。

## F1 验证记录

- MSVC /W4 /WX 零警告；`ctest -R fuzz_replay` 2/2 通过；对 decimal 做了 200 万次、对 frame 做了 300 万次盲变异（无覆盖）无违例。
- WSL2（GCC 14.2，Ninja）：`none` 与 `address`（ASan+UBSan）两档重放通过；`address` 加覆盖各 60 秒冒烟：decimal 83.5 万次执行、覆盖 261 条边；durable_frame 49.8 万次执行、覆盖 280 条边；无违例、无 sanitizer 报告。
- 对 fuzz 目标自身的变异自检（改被测头文件，目标重放必须失败）：decimal 4 个（多保留一位小数、多接受一个非零超出位、溢出界限差一、balance 接受第九位）、frame 8 个（不校验 MAC、不校验载荷长度、短帧当完整帧、时间类型范围放宽、方向范围放宽、订单号末字节不置 0、消息末字节不置 0、payload 前置检查），共 12 个，全部使重放失败。
- `tools/closure_ledger_check.py` findings 0。

## 发现

F1 暂无。

## 长跑结果

尚未开始（F3）。

## 变异清扫结果

尚未开始。

## 待 Owner 决定

暂无（上面的两条观察只是记录）。
