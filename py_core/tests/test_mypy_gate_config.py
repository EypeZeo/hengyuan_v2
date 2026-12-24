"""Type gate (follow-up to audit P2-007): regression guard for the py_core mypy gate's own configuration.

The gate is four pieces that must stay together: ``pyproject.toml`` carries ``[tool.mypy]``, ``ci-python.yml`` runs
``python -m mypy`` as a failing step, ``requirements.txt`` pins mypy and the pandas stubs with hashes, and the stubs
match the pinned pandas. Removing or weakening any one of them leaves a green CI that no longer type-checks anything,
which is the failure this file exists to catch. It reads the files as text and TOML; it does not run mypy (the CI step
does).
"""

from __future__ import annotations

import re
import tomllib
from pathlib import Path

_PY_CORE = Path(__file__).resolve().parents[1]
_REPO_ROOT = _PY_CORE.parent


def _mypy_config() -> dict:
    with (_PY_CORE / "pyproject.toml").open("rb") as fh:
        return tomllib.load(fh)["tool"]["mypy"]


def _pin(name: str) -> str:
    lines = (_PY_CORE / "requirements.txt").read_text(encoding="utf-8").splitlines()
    for i, line in enumerate(lines):
        match = re.fullmatch(rf"{re.escape(name)}==(\S+) \\", line)
        if match:
            assert lines[i + 1].startswith("    --hash=sha256:"), f"{name} has no sha256 hash"
            return match.group(1)
    raise AssertionError(f"{name} is not pinned with an exact version in requirements.txt")


def test_the_whole_library_and_the_tools_are_checked_and_only_tests_are_left_out() -> None:
    config = _mypy_config()
    assert config["files"] == ["."]
    omitted = set(config["exclude"])
    assert "^tests/" in omitted
    # tools/ joined the gate once its findings were cleared; putting it back, or leaving anything else out beyond
    # environment noise, would be code leaving the gate.
    assert omitted <= {"^tests/", r"^\.venv/", r"\.egg-info/"}


def test_missing_imports_are_errors_except_for_pyarrow() -> None:
    config = _mypy_config()
    # A global switch would turn a typed package that loses its stubs into Any without a word.
    assert "ignore_missing_imports" not in config
    allowed = [o for o in config.get("overrides", []) if o.get("ignore_missing_imports")]
    assert [sorted(o["module"]) for o in allowed] == [["pyarrow", "pyarrow.*"]]


def test_optional_and_untyped_function_checks_stay_on() -> None:
    config = _mypy_config()
    assert config["no_implicit_optional"] is True
    assert config["check_untyped_defs"] is True


def test_ci_python_workflow_runs_mypy_as_a_failing_step() -> None:
    workflow = (_REPO_ROOT / ".github" / "workflows" / "ci-python.yml").read_text(encoding="utf-8")
    lines = workflow.splitlines()
    runs = [i for i, line in enumerate(lines) if re.match(r"\s*run:\s*python -m mypy\s*$", line)]
    assert runs, "ci-python.yml no longer runs mypy"
    for i in runs:
        step = "\n".join(lines[max(0, i - 4) : i + 1])
        assert "continue-on-error" not in step, "the mypy step must fail the job"
        assert "|| true" not in lines[i]


def test_mypy_and_the_pandas_stubs_are_pinned_with_hashes() -> None:
    _pin("mypy")
    _pin("pandas-stubs")


def test_pandas_stubs_follow_the_pinned_pandas_release() -> None:
    # pandas-stubs 2.3.x describes pandas 2.3.x; 3.x stubs describe a different API and report errors that are not real.
    pandas_major_minor = ".".join(_pin("pandas").split(".")[:2])
    stubs_major_minor = ".".join(_pin("pandas-stubs").split(".")[:2])
    assert stubs_major_minor == pandas_major_minor
