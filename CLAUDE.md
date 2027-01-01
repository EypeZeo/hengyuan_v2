# CLAUDE.md — HengYuan v2 Native Core

## Identity

v2 is the native C++20/23 low-latency execution kernel, split out of the original HengYuan monorepo (`D:\My_Projects\hengyuan`) for one reason: that repo's Python-side task-packet/ADR process (~300+ docs) was slowing down native iteration that doesn't need it. This repo carries no formal multi-model role matrix, no task-packet-per-commit requirement, no mandated Architect/Opus review ceremony. Sonnet (or whichever model is driving) has full authority to design, implement, and land native engineering changes directly.

**This file is the single source of engineering rules.** `AGENTS.md` is a one-line pointer to it, so rules written here apply identically to every client (Claude Desktop, OpenCode, Codex, Cursor).

## Relationship to v1

`native/` here is a point-in-time copy of `hengyuan/native/` as of 2026-07-18 (through the D12-9 L5-review round-2 fixes, F1–F11). It is not synced automatically — treat this as the new source of truth for native development going forward, and treat v1's `native/` as frozen/historical.

`docs/adr/ADR-016`, `ADR-018`, `ADR-019` are carried over verbatim as engineering reference — their technical content (risk gate matrix, Tokyo-single-node topology, L5 gate chain) is still accurate regardless of which repo hosts it. They are not re-litigated here; they're context, not a gate.

## Engineering Mandate & Performance Discipline

Chase the numbers. Every line of code written must satisfy the strict requirements of sub-microsecond crypto trading:

1. **Zero Heap Allocation**: Absolute zero dynamic memory allocations (`new`, `malloc`, `std::string` concatenation) on the Hot Path. Use `std::span<char>` and `std::string_view` for zero-copy memory views.
2. **False Sharing Prevention**: Multi-thread/multi-process atomic control blocks and coordinator flags must be cacheline-aligned via `alignas(std::hardware_destructive_interference_size)`.
3. **Branch Prediction & Compile-Time Delegation**: Maximize the use of `constexpr`/`consteval` to push logic to compile-time. Embed C++20 `[[likely]]` and `[[unlikely]]` attributes to guide CPU execution pipelines straight.
4. **Busy-Waiting & Thread Pinning**: Lock-free SPSC queues must use busy-waiting active polling loops with hardware hint `_mm_pause()` to eliminate OS context-switch latency. Support processor affinity masking (Core Pinning) for strategy threads.
5. **Arithmetic Safety**: Enforce strong typing. Zero tolerance for implicit numeric conversions. Code must natively prevent integer overflows under arithmetic operations on position matching and PnL scaling.

## Task execution tiers

Every task is either **Tier A (mechanical)** or **Tier B (design)**. State the tier as your first line of output.

### Tier A — mechanical: spec-faithful porting, test completion, compile fixes

Applies when: no design decisions, no concurrency, no state-machine changes.

1. Zero preamble. Read the target files, then edit directly — no proposals, no explanations.
2. Read only this file + the task's files. Do not read the full specs or `docs/SPEC_INVARIANTS.md`; landed headers are the source of truth for field layouts.
3. Port fields exactly as specified. Do not "improve" types, do not refactor neighbors, do not touch other modules.
4. Validate at the minimum tier: MSVC incremental build + `ctest -R "<related tests>"`.
5. Report in the Output Style format below; 风险 may be empty, 建议下一步 may be "无".

### Tier B — design: concurrency, memory order, state machines, spec↔code arbitration, new components

Applies when: shared state, gate order, lifetime, or a spec/code contradiction changes.

1. First read this file + target headers + the relevant `docs/SPEC_INVARIANTS.md` entries.
2. Output a ≤5-line plan (change surface / invariant impact / validation tier / explicit non-goals); wait for "开始" before writing code.
3. Deliver evidence: a regression test + the sanitizer tier the change needs.
4. Validation tiers by change type:
   - concurrency / shared state → WSL2 `thread` (both negative controls must still fail)
   - memory / lifetime → WSL2 `address`
   - everything else → MSVC + WSL2 `none`
   - integrator before merge → `wsl_verify.sh all` + push CI
5. 风险 in the report must not be empty.

### Both tiers

- One file, one concern per edit. Stay inside the assigned slice.
- **New native work names what it closes** (owner-approved plan, 2027-01-01): the PR says which FI
  case it closes or which `hy_trader` assembly segment it connects; otherwise it is not started.
  Fixing a found defect is exempt. Expanding performance, fuzz or mutation work is paused; what CI
  already runs keeps running. Paused directions are listed in the roadmap, section 1.5.4.
- Each client works in its own git worktree: `git status` clean at start, commit per task (message carries the slice name), never touch main or another client's worktree.
- **`master` only accepts merge commits from a merged PR — treat your local `master` as read-only.** Since 2026-10-07 the platform enforces this too: repository ruleset `master-gate` (owner-managed; no AI session changes it — see `docs/REQUIRED_CHECKS_RUNBOOK.md`) requires a PR (0 approvals, merge commits only), nine required checks (`native: gate`, `spec: gate`, `recorder: gate`, `py_core: gate` plus CodeQL's `Analyze (actions)`, `Analyze (c-cpp)`, `Analyze (javascript-typescript)`, `Analyze (python)` and `CodeQL`), and a branch that is up to date with `master`, with no bypass list. A direct `git push origin HEAD:master` is rejected by the pull-request rule (by design never tested with a real push), and `gh pr merge` refuses a red PR and a stale one (both observed on probe PRs #140 and #141). The routine merge is `gh pr update-branch N`, wait for the checks, then `gh pr merge N --merge --match-head-commit <head sha>`; an emergency bypass is the owner's call alone (set the ruleset to Disabled in Settings, merge, set it back to Active). `main-merge-guard.yml` stays as defense in depth: it checks every push to `master` against GitHub's PR records (`pr.merge_commit_sha === <pushed sha>` and a `SUCCESS` check rollup on the PR head) and, on a mismatch, reverts with a plain `git revert` push under a `revert(main-merge-guard): ...` commit. Under the ruleset that push is expected to be blocked (no bypass list; inferred from the rule semantics, not exercised), so a red guard is an alarm to answer with a revert PR, not a self-healing mechanism. Do the actual work in your worktree or a named branch, and land it on `master` only through a merged PR — never a direct `git push origin HEAD:master`.
- Report `file:symbol` only. No code dumps, no tutorials, no "可以考虑"-style advice.

## Local Validation Runbook (Windows + MSVC)

Local environment has MSVC 19.51 available via `vcvarsall.bat`. To validate any C++ change locally before committing, always utilize this exact sequence:

```powershell
# 1. Initialize MSVC 64-bit developer environment
& "D:\VC_IDE\VS_Studio\VC\Auxiliary\Build\vcvarsall.bat" x64

# 2. Optimization: CMAKE_BUILD_TYPE=Release supplies each toolchain's own default
# (MSVC /O2, GCC -O3) -- /Ot /Oi /arch:AVX2 / -march=native are NOT currently
# configured; adding them is a performance change requiring its own
# before/after benchmark evidence (see "Run frequency" below), not a
# configure-line default. -ffast-math is explicitly EXCLUDED, not merely
# unconfigured: it breaks IEEE754 semantics and directly conflicts with
# Engineering Mandate §5 (Arithmetic Safety). Do not add it.
# HY_BUILD_DEMO=ON matches ci-native.yml/ci-native-sanitizers.yml(ASan job) --
# without it, the L4/L5 Binance targets (test_binance_signer,
# test_binance_environment, test_binance_query_signing, ...) are gated out by
# if(HY_BUILD_DEMO) and never get built at all. Iterating on pure compute
# core only (no L4/L5/Boost/OpenSSL path) can drop it (CMakeLists.txt's own
# default is OFF) for a faster configure/build; HY_BUILD_TESTS (default ON)
# is unaffected either way.
cmake -B native/build-msvc -S native -DCMAKE_BUILD_TYPE=Release -DHY_BUILD_DEMO=ON

# 3. Build with zero-warning threshold (/W4 /WX /permissive- enforced --
#    see native/cmake/CompilerWarnings.cmake; -Wall -Wextra -Wconversion is
#    the WSL2/GCC tier's equivalent, not this one)
cmake --build native/build-msvc --config Release

# 4. Execute unit test harness
cd native/build-msvc && ctest -C Release --output-on-failure
```

Dev-loop shortcut (Tier A tasks): steps 2–3 are incremental once configured; use
`ctest -C Release -R "<test-name-regex>"` to run only the tests the change touches. The
full `ctest` run above is the pre-commit tier.

## Local Validation Runbook (WSL2 + GCC, sanitizers)

**MSVC passing does not mean GCC passes, and neither means the sanitizers pass.** CI
(`ci-native.yml`, `ci-native-sanitizers.yml`) builds with GCC-14 on `ubuntu-24.04`, and only
the sanitizer jobs can see memory-safety and data-race bugs at all — MSVC has never once
caught one of those in this repo, and the reverse is also true (GCC's `-Wconversion`/
`-Wmaybe-uninitialized` have flagged things MSVC's `/W4` didn't). Both toolchains must be run
before trusting a change; treat one green build as half a signal, not a full one.

The repo has 6 CI workflows total; the other 4 (`ci-python.yml`, `ci-spec-verification.yml`,
`ci-recorder.yml`, `main-merge-guard.yml`) stay independent of each other, deliberately so a
failure in one can't mask or block another (`ci-python.yml`'s own AUDIT CI-PY-013 comment
states this reasoning explicitly). Since PR #137 the four CI workflows (`ci-native.yml` included)
run on every PR: a `changes` job compares the PR's changed files with that workflow's own path
regex (`push.paths` carries the same list and must stay in step), the heavy jobs run only on a
match, and an always-running `gate` job (`native: gate`, `spec: gate`, `recorder: gate`,
`py_core: gate`) passes only if the heavy jobs succeeded when they had to run or were skipped
when they did not. The gates are the checks the ruleset requires, so a PR that touches nothing
of a channel is not blocked by that channel. CodeQL is GitHub's *default setup* (Settings → Code security),
not a workflow file here: an advanced `codeql.yml` cannot upload its results while the default
setup is on, and failed every Monday once the owner enabled it. `ci-native-sanitizers.yml` also runs a third job,
`arm64-weak-memory`, on `ubuntu-24.04-arm` — this is **not TSan**: its configure step is
literally named "Release, no sanitizer" (`HY_SANITIZER` is unset). It's the only *hardware*
verification in the matrix: an uninstrumented Release build run 10x
(`ctest -L concurrency --repeat until-fail:10`) on real weak-memory-order silicon, catching an
acquire/release-downgraded-to-relaxed bug that TSan's software model can verify but x86
hardware itself never reveals (x86 gives acquire/release ordering for free even when the code
only asked for relaxed). "Both toolchains" above means MSVC + WSL2/GCC; this arm64 job is a
third, hardware-only leg on top of that, not a third toolchain for the same two sanitizer
tiers.

WSL2 (Ubuntu-24.04, matching CI's runner exactly) is the local way to run the GCC side and the
sanitizers MSVC cannot provide (ASan/UBSan; MSVC has ASan but no TSan/UBSan).

One-time setup (interactive — `sudo` needs a password, this cannot be scripted/run headlessly):
```bash
wsl -d Ubuntu-24.04 -- bash -lc "sudo apt-get update && sudo apt-get install -y g++-14 cmake libboost-dev libboost-system-dev libssl-dev ccache ninja-build mold"
```

Then, for every run:
```powershell
# Sync the current working tree (including uncommitted changes) into WSL2's native
# filesystem — building on /mnt/... crosses the 9p protocol and is markedly slower
# for FetchContent's many-small-file simdjson/googletest builds.
wsl -d Ubuntu-24.04 -- bash -lc "bash ~/repos/hengyuan_v2/tools/wsl_sync.sh"

# none = mirrors ci-native.yml (plain GCC-14 Release)
# address = mirrors ci-native-sanitizers.yml's ASan+UBSan job
# thread = mirrors the TSan concurrency job, INCLUDING the two negative
#          controls that must themselves fail with a reported data race:
#          tsan_control_relaxed_ring (a deliberately-racy ring using relaxed
#          atomics where acquire/release was required -- proves TSan still
#          catches that downgrade) and tsan_control_export_worker_dual_consumer
#          (Phase 5 ExportOutboxRing's single-consumer contract violated by a
#          second consumer -- proves TSan still catches that) — see
#          tools/wsl_verify.sh and formal/README.md's TLA+ controls for the
#          same "the control must still fail" discipline.
wsl -d Ubuntu-24.04 -- bash -lc "bash ~/repos/hengyuan_v2/tools/wsl_verify.sh all"
```

**Run frequency — do not run `all` every iteration:**
- dev loop → `none` only
- before commit → `address` (plus `thread` only if the change touches concurrency/shared state)
- before merge → `all`

`tools/wsl_verify.sh` auto-detects ccache/ninja/mold (installed by the one-time setup above)
and turns repeat edit/build/verify loops into mostly cache hits.

**WSL2 instability → auto-fallback to `tokyo-vps`, no need to ask each time (owner decision,
2026-09-04; host order since superseded for compilation by "Remote build hosts" below —
`tokyo-build` first, then WSL2, then `tokyo-vps`):** WSL2 on this machine periodically wedges (`Wsl/Service/E_UNEXPECTED`, sometimes
self-inflicted by overlapping `wsl.exe` invocations from the same session). If a WSL2
validation step (any `wsl_verify.sh` tier, or the one-time setup) fails, hangs, or times out
**twice in a row**, stop retrying WSL2 for that validation and continue from the `tokyo-vps`
SSH alias instead (see `reference_tokyo_vps.md` memory for the standing per-turn-remote-work
authorization this already falls under) — mirror the same `none`/`address`/`thread`/`all`
tiers there via the repo synced onto the VPS, same run-frequency discipline as above. Do not
re-ask permission for this fallback each time; just do it and report which path was used in
the final validation summary.

**A real finding from standing this up, worth remembering**: on this toolchain (GCC 14.2,
WSL2), TSan silently misses races on multi-word struct copies at `-O1` and even at `-O2`
(RelWithDebInfo's default) — confirmed with standalone repros before touching the real code.
`native/cmake/Sanitizers.cmake` therefore forces `-O0` specifically for `HY_SANITIZER=thread`,
overriding the build type's default optimization. Do not "clean up" that override without
re-running `tsan_control_relaxed_ring` and confirming it still reports a race at whatever
optimization level you switch to — a TSan job that stops detecting races reports the same
"no error" output as one that's actually working.

Also WSL2-specific: TSan can fail outright at startup with `FATAL: ThreadSanitizer: unexpected
memory mapping`, caused by WSL2's default ASLR layout conflicting with TSan's fixed shadow-memory
region. `native/CMakeLists.txt` works around this via `CROSSCOMPILING_EMULATOR` (wrapping every
invocation, including CMake's own build-time `gtest_discover_tests` enumeration, with
`setarch <arch> -R`); `tools/wsl_verify.sh` applies the same wrapper to the TSan control binary,
which isn't ctest-registered. Harmless on runners that don't need it (plain Ubuntu CI).

## Remote build hosts (tokyo-build / WSL2 / tokyo-vps)

Owner decision, 2026-11-23. Host order for Linux-side **compilation**: `tokyo-build` > local
WSL2 > `tokyo-vps`. This replaces the "WSL2 first" ordering above; the WSL2 rule "two failures
in a row → stop retrying WSL2" stays and now applies after `tokyo-build` is unavailable. MSVC
builds stay local. Validation tiers (`none`/`address`/`thread`/`all`) and run frequency are
unchanged.

- **`tokyo-build`**: Tencent Cloud, 8 vCPU / 32 GB, Ubuntu 24.04, pay-as-you-go, normally
  powered **off** (~¥2/h while on). Reach it with `ssh tokyo-build` (user `ubuntu`, key-only);
  the alias and key live in the owner's `~/.ssh` — never put IPs or key material in this repo.
- **Build only.** Tencent Cloud prohibits using its services for any cryptocurrency-related
  activity, direct or indirect (trading, settlement, ...). On `tokyo-build` never run ctest,
  test binaries, harnesses or sanitizer runs; never connect to any exchange or market-data/chain
  endpoint (testnet and public data included); never fetch or store market/backtest data; never
  place API keys, key files or credential configs there. Run verification on
  `tokyo-vps` or local WSL2.
- **Configure every build directory on `tokyo-build`** with
  `-DCMAKE_GTEST_DISCOVER_TESTS_DISCOVERY_MODE=PRE_TEST` before compiling. This defers
  GoogleTest executable discovery to CTest. Pass `-DHY_BUILD_TESTS=OFF` when test binaries
  are unnecessary.
- **Fixed tree**: `~/repos/hengyuan_v2` (not a git repo) with persistent build dirs
  (`native/build-linux-{none,asan,tsan}`); never a per-task directory (it discards FetchContent
  and ccache). Sync = `git archive HEAD` → one scp → temp dir, strip CR → `rsync -rc --delete
  --exclude 'native/build-*'` (`-c` keeps mtimes so ninja stays incremental). Parallelism:
  `-j8` none, `-j6` address/thread (an ASan translation unit can need ~3 GB; drop `-j` on
  `cc1plus Killed`); `tokyo-vps` stays `-j1`.
- Before running a binary built on `tokyo-build` on another host, check that OS and runtime
  libs (libasan/libtsan) match; otherwise rebuild incrementally there.
- **Power is the owner's action.** Agents never run `poweroff`/`shutdown`/`reboot` on it. Before
  the first Linux compile of a session, ask the owner to power it on; after a round, if no
  compile is expected in the next few tasks or ~1 hour, tell the owner it can be shut down
  (console "关机不收费"; an in-OS or default shutdown keeps billing). If it is unreachable after
  3 probes ~15 s apart, fall back to WSL2, then `tokyo-vps`. A small one-off incremental
  compile while it is off does not warrant asking for power-on: use WSL2, then `tokyo-vps`.
- Infrastructure changes (security group, EIP, billing, sshd, system upgrades) only on explicit
  owner request. Say in the validation summary which host was actually used.

## py_core (research stack)

`py_core` (~66 tracked files, ~15,300 lines as of 2026-08-29 — AUDIT PYDOC-STALE-048: this
count drifts with every batch of work and is not kept in sync by hand; run
`git ls-files py_core | grep -v .venv | wc -l` / `... | xargs cat | wc -l` for the current
number rather than trusting this one) is the quantitative research stack running
parallel to the native execution stack (the 2026-08 dual-track roadmap's other half). It has
its own CI channel, `ci-python.yml` (the `py_core: changes` job gates `pytest` on `py_core/**`;
`py_core: gate` is the required check) and deliberately kept independent of
`ci-native.yml`/`ci-spec-verification.yml` — same "a failure in one channel must not mask or
block another" reasoning as the arm64 job above.

**Local validation**:
```bash
cd py_core
python -m pip install -r requirements.txt
pip install -e . --no-deps
python -m pytest tests/ -q
```
Python version is whatever `py_core/pyproject.toml`'s `requires-python` says (currently
`>=3.13`) if it ever diverges from CI's pinned 3.13.

**Lint status**: `ruff check .` is a **hard gate** in `ci-python.yml` — a PR that introduces a
new finding fails CI. It started advisory-only (`continue-on-error`) because no linter had
ever run over `py_core` before the workflow existed; the pre-existing 70-finding backlog was
triaged and fixed to zero across the batch-4 py_core audit (PRs #62-#65), then the gate was
promoted to blocking. Keep it at zero — do not reintroduce `continue-on-error`.

**Tier A/B still applies**: mechanical porting/test-completion/fixes are Tier A, new
statistical methods/concurrency/state-machine design are Tier B — same judgment call as the
native side above, just in Python.

**The lesson `ci-python.yml`'s own AUDIT CI-PY-013 comment records, worth not re-learning**:
`main-merge-guard.yml` treats "no workflow matched the changed paths" as a PASS (by design, so
a docs-only PR isn't blocked forever). Since PR #137 every PR gets a `py_core: gate`, but the
gate also passes with `pytest` skipped whenever the `py_core: changes` regex does not match, so
the same blind spot now lives in that regex: a change touching `py_core` behavior through files
outside it can merge with zero verification even though the gate and the merge guard are green.
If a change affects `py_core` behavior, confirm `py_core: pytest` actually ran (not skipped); a
green gate or a green merge guard alone doesn't mean it did.

## Live-trading direction & boundary

**Development direction (owner decision, 2026-08): real auto order submission is the explicit
target.** The two specs are accepted implementation blueprints:

- `docs/BINANCE_PRIVATE_REST_L4_SPEC.md` (rev 72) — signed read-only client + durable
  control-plane store. Implementation present; production integration and validation remain.
- `docs/SUBMITPORT_REAL_IMPLEMENTATION_SPEC.md` (rev 73) — the L5 POST adapter. Depends on L4; production integration and validation remain.

Implementation-level acceptance for each is defined by its own fault-injection matrix passing
against real code, plus this repo's MSVC/WSL2/sanitizer discipline — not a v1-style review
ceremony. Much of L4 §10's ABI surface is already ported into
`native/include/hengyuan/durable_control_plane.hpp` (tracked in `docs/SPEC_INVARIANTS.md`).

Current operating state: `docs/STATUS.md` is the single source — what works, what does not, the
one current goal and the blockers, each with its evidence. Read it before relying on any status
written elsewhere, and update it in the same PR when a change moves an item. Three facts that are
easy to get wrong: `live_submit_preflight_harness --scope-run` has submitted real orders on Testnet
inside an Owner-signed scope (the default mode still uses a mock submit port); no strategy signal
has ever triggered an order; nothing has run in production and no real funds were used.
See docs/NATIVE_EXIT_SAFETY_RUNBOOK.md for the recorded scope and remaining checks.

**What remains true regardless of any file in this repo:** nobody but the account owner can
create a real Binance API key, decide to risk real money, or do the physical/legal things
(IP allowlisting, SSH hardening, GitHub security settings) that precede real order submission.
No AI session submits a real order, handles a real credential, or treats "the code compiles"
as "this is authorized for live." The first live order remains the owner's own action.

## What actually changed vs. the old repo

- No required GPT-5.5 spec → Sonnet impl → Opus review → GPT-5.5 close-out pipeline for native engineering changes.
- No task-packet-per-change requirement.
- No mandated run note / review note per commit.
- ADRs are carried forward as engineering reference only — focus completely on autonomous, aggressive, high-quality development loops.

## Output Style for Claude

Default language for this repo is Chinese, with English technical identifiers preserved. Claude Code should be concise but explicit, skipping generic filler text:

```
完成：[Modified implementation components/headers]
验证：[Exact local compilation/GTest output summary]
风险 / 突破：[Optimizations achieved, latency reductions, or remaining gaps]
建议下一步：[Next targeted task or component]
```
