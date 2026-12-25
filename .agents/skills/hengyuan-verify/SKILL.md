---
name: hengyuan-verify
description: Verify HengYuan v2 changes locally with its Windows C++ build, focused CTest suites, Python checks, or an offline runtime scenario.
---

# Verify HengYuan v2 changes

Read the Local Validation Runbook and the live-trading boundary in [CLAUDE.md](../../../CLAUDE.md). Select checks by the behavior affected.

## Native C++

Use an x64 Visual Studio developer environment. In PowerShell 7, run Visual Studio's `Common7/Tools/Launch-VsDevShell.ps1` with `-Arch amd64 -HostArch amd64 -SkipAutomaticLocation` when `cl.exe` is unavailable. Use `vswhere.exe` to locate Visual Studio if needed.

- For a focused change, build the affected target with `cmake --build native/build-msvc --config Release --target <target>`. Run `ctest --test-dir native/build-msvc -C Release -R '<regex>' --output-on-failure --no-tests=error`. Follow the runbook's full MSVC sequence before committing C++ changes.
- Configure an absent or stale build directory using the runbook. Use `HY_BUILD_DEMO=ON` for targets that depend on Boost or OpenSSL. Run the documented GCC and sanitizer checks when the change affects portability or concurrency.
- For a runtime change, use an existing offline executable, replay, or test that exercises the affected entry point. Use temporary or synthetic data and check its output, exit status, or generated records. Keep exchange calls and order submission outside local verification.

## Python

Use the supported Python version and research environment described in the runbook. From `py_core`, run `python -m pytest <affected-test-path> -q` and `ruff check .`. Run the broader suite when shared behavior changes. If a change crosses C++ and Python, run the relevant checks for both.

Report the commands and observed results. Identify checks deferred to CI or to a different environment.
