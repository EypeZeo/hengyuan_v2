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
