"""FI-041: the decision table of the four ``gate`` jobs, run against the shell text the workflows really contain.

``native: gate``, ``py_core: gate``, ``recorder: gate`` and ``spec: gate`` are required checks: a pull request merges on
their word. Each may pass in exactly two situations -- the path decision said "run" and every guarded job succeeded, or it
said "do not run" and every guarded job was skipped -- and every other combination (a failed or cancelled job, a missing
decision, a job skipped that had to run) must fail. This file cuts the script out of each workflow and runs it in bash for
every combination of job results and decisions, so a weakened comparison is caught whatever it looks like. The workflows
are read as text, like ``test_mypy_gate_config.py`` reads its own; there is no YAML parser in ``requirements.txt``.

CI runs this file only when ``py_core: pytest`` runs, so ``ci-python.yml`` decides "run" for a change under
``py_core/`` and for a change to any of the four workflows read here; the last test below holds it to that.
"""

from __future__ import annotations

import itertools
import os
import re
import shutil
import subprocess
from dataclasses import dataclass
from pathlib import Path

import pytest

_WORKFLOWS = Path(__file__).resolve().parents[2] / ".github" / "workflows"
_RESULTS = ("success", "failure", "cancelled", "skipped")
_DECISIONS = ("true", "false", "")


@dataclass(frozen=True)
class Gate:
    name: str
    guarded: tuple[str, ...]  # jobs that run only when the path decision says so
    always: tuple[str, ...] = ()  # jobs with no path decision: they must have succeeded every time
    unwatched: tuple[str, ...] = ()  # jobs left out of the gate by a recorded decision


_GATES = {
    # windows-msvc: owner decision of 2026-11-28 (P2-009 in the closure ledger): waiting for it would double the wait of a PR.
    "ci-native.yml": Gate("native: gate", ("native-build-test",), unwatched=("windows-msvc",)),
    "ci-python.yml": Gate("py_core: gate", ("pytest",)),
    "ci-recorder.yml": Gate("recorder: gate", ("lock-311", "latest", "bundle")),
    "ci-spec-verification.yml": Gate(
        "spec: gate", ("spec-invariant-xref", "tla-model-check-all"), ("repo-consistency",)
    ),
}


def _workflow(filename: str) -> str:
    return (_WORKFLOWS / filename).read_text(encoding="utf-8")


def _jobs(text: str) -> dict[str, str]:
    """Job id -> the job's own text (every line indented below the id)."""
    body = text.split("\njobs:\n", 1)[1]
    parts = re.split(r"^  ([\w-]+):\n", body, flags=re.MULTILINE)
    return dict(zip(parts[1::2], parts[2::2], strict=True))


def _setting(job: str, key: str) -> str | None:
    match = re.search(rf"^    {key}: *(.+)$", job, flags=re.MULTILINE)
    return match.group(1).strip() if match else None


def _gate_script(gate: str) -> tuple[dict[str, str], str]:
    """The gate's environment (variable -> the ``needs`` expression it is filled from) and its shell script."""
    assert gate.count("        run: |\n") == 1, "the gate is one step with one script"
    head, script = gate.split("        run: |\n")
    env = dict(re.findall(r"^          (\w+): \$\{\{ needs\.([\w.-]+) \}\}$", head, flags=re.MULTILINE))
    lines = list(itertools.takewhile(lambda line: not line.strip() or line.startswith(" " * 10), script.splitlines()))
    return env, "\n".join(line[10:] for line in lines)


def _bash() -> str:
    if os.name != "nt":
        found = shutil.which("bash")
        assert found, "bash is required"
        return found
    # On Windows a bare `bash` may be the WSL launcher; Git for Windows brings the right one.
    git = shutil.which("git")
    for parent in Path(git).resolve().parents if git else ():
        candidate = parent / "usr" / "bin" / "bash.exe"
        if candidate.is_file():
            return str(candidate)
    pytest.skip("Git for Windows' bash was not found")


@pytest.mark.parametrize("filename", _GATES)
def test_the_gate_passes_in_exactly_the_two_situations_it_is_meant_to(filename: str) -> None:
    expected = _GATES[filename]
    env, script = _gate_script(_jobs(_workflow(filename))["gate"])
    jobs = (*expected.guarded, *expected.always)
    variables = {source: variable for variable, source in env.items()}
    assert set(variables) == {"changes.result", "changes.outputs.run", *(f"{job}.result" for job in jobs)}

    cases = []
    for changes, run, *results in itertools.product(_RESULTS, _DECISIONS, *(_RESULTS for _ in jobs)):
        values = {"changes.result": changes, "changes.outputs.run": run}
        values |= {f"{job}.result": result for job, result in zip(jobs, results, strict=True)}
        want = {"true": "success", "false": "skipped"}.get(run)
        passes = (
            changes == "success"
            and want is not None
            and all(values[f"{job}.result"] == want for job in expected.guarded)
            and all(values[f"{job}.result"] == "success" for job in expected.always)
        )
        cases.append((values, passes))
    assert sum(passes for _, passes in cases) == 2

    # One bash, one subshell per case: the script's own `exit` and `set -e` stay inside it.
    program = [f"gate() (\n{script}\n)"]
    for values, _ in cases:
        assignments = " ".join(f"{variables[source]}='{value}'" for source, value in values.items())
        program.append(f'{assignments} gate > /dev/null 2>&1; echo "$?"')
    done = subprocess.run(
        [_bash(), "-s"], input="\n".join(program).encode() + b"\n", capture_output=True, check=True, timeout=300
    )
    codes = [int(line) for line in done.stdout.split()]
    assert len(codes) == len(cases), done.stderr.decode(errors="replace")
    wrong = [(values, code) for (values, passes), code in zip(cases, codes, strict=True) if (code == 0) != passes]
    assert not wrong, f"{len(wrong)} of {len(cases)} combinations decided wrongly, first: {wrong[0]}"


@pytest.mark.parametrize("filename", _GATES)
def test_the_gate_reports_on_every_pull_request_and_watches_every_job(filename: str) -> None:
    expected = _GATES[filename]
    text = _workflow(filename)
    jobs = _jobs(text)

    # A path filter on the trigger is the original FI-041 hole: no run, so no check at all.
    trigger = re.search(r"^  pull_request:\n((?:    .*\n)+)", text, flags=re.MULTILINE)
    assert trigger
    assert not re.search(r"^    paths(-ignore)?:", trigger.group(1), flags=re.MULTILINE)

    gate = jobs["gate"]
    assert _setting(gate, "name") == f'"{expected.name}"'
    assert _setting(gate, "if") == "always()", "a gate that can be skipped counts as passed"
    watched = {"changes", *expected.guarded, *expected.always}
    assert set(re.findall(r"[\w-]+", _setting(gate, "needs") or "")) == watched
    assert set(jobs) == watched | {"gate", *expected.unwatched}, "a job the gate does not watch can fail without blocking the merge"
    for job in expected.guarded:
        assert _setting(jobs[job], "if") == "needs.changes.outputs.run == 'true'"
    for job in ("changes", *expected.always):
        assert _setting(jobs[job], "if") is None


def test_a_change_to_any_gated_workflow_runs_this_file() -> None:
    text = _workflow("ci-python.yml")
    pattern = re.search(r"^          PATTERN: '(.+)'$", _jobs(text)["changes"], flags=re.MULTILINE)
    push = re.search(r"^  push:\n((?:    .*\n)+)", text, flags=re.MULTILINE)
    assert pattern and push
    on_push = set(re.findall(r"^      - '(.+)'$", push.group(1), flags=re.MULTILINE))

    for filename in _GATES:
        path = f".github/workflows/{filename}"
        assert re.search(pattern.group(1), path), f"a pull request that edits only {filename} would not run its gate test"
        assert path in on_push, f"a push that edits only {filename} would not run its gate test"
    # Not a blanket match: a workflow this file does not read must not start the Python job.
    assert not re.search(pattern.group(1), ".github/workflows/main-merge-guard.yml")
