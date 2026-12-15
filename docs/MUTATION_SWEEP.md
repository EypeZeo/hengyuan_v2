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

（待 C2、C3 填写）
