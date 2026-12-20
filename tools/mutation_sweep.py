#!/usr/bin/env python3
"""Mutation sweep for native C++ headers: change the code under test in small, mechanical ways and see whether the tests notice.

A test suite that stays green when `<` becomes `<=` or a guard is deleted is not checking that line. This tool mutates one header at a time (function
bodies only), builds only the test targets that cover that header, runs only the related tests, restores the header, and records one of five outcomes:

  killed        the related tests failed (the mutation was noticed)
  timeout       the build or the tests did not finish in time (an infinite loop counts as noticed, but is reported apart)
  survived      the related tests still passed: either a missing test or an equivalent mutant
  build-failed  the mutated header did not compile (no information; the heuristic parser is not a compiler)
  skipped       the mutation lies in a range the configuration excludes, with the reason written down

A survivor is closed in one of three ways, never silently: a new test that fails under the mutation and passes on the original; an `equivalent` entry
in tools/mutation_targets.json with a written reason (the mutation cannot change observable behaviour); or a note that the line is dead code.

Operators (function bodies only; comments, string and character literals, preprocessor lines, signatures and class-level initialisers are never touched):
  == <-> !=        < -> <=   <= -> <   > -> >=   >= -> >        + <-> - (binary)       && <-> ||       true <-> false
  decimal integer constant +1 / -1           delete a guard (`if (c) stmt;` or `if (c) {...}` without else)
  negate an `if` condition                   swap two adjacent single-line assignments

Safety: the header is mutated IN PLACE, so a sweep runs only in a dedicated git worktree (--confirm-dedicated-worktree). Before and after every mutation the
header's bytes must equal the original's (hash) and the restore is in a `finally`; `--assert-untouched BASE` fails if any configured header is in the
commit diff against BASE. Nothing here talks to a network, an exchange, or a credential.

Usage:
    python tools/mutation_sweep.py --list spot_ledger_feeder                    # show the mutants (after sampling), build nothing
    python tools/mutation_sweep.py spot_ledger_feeder --confirm-dedicated-worktree \\
        --build-dir native/build-msvc [--prefix '"...\\vcvarsall.bat" x64 >nul 2>&1 &&']
    python tools/mutation_sweep.py --assert-untouched origin/master             # the commit must not carry a mutated header
    python tools/mutation_sweep.py --check-config                               # the configuration is well-formed
    python tools/mutation_sweep.py --self-test                                  # the tool against a toy header and stub build/test commands

Exit codes: 0 done (see the report for survivors; `--fail-on-unjustified` makes an unjustified survivor exit 1) / 1 findings / 2 the tool could not do its job.
"""

from __future__ import annotations

import argparse
import dataclasses
import hashlib
import json
import os
import random
import re
import shlex
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from collections.abc import Iterable
from pathlib import Path
from typing import Any

REPO_ROOT = Path(__file__).resolve().parents[1]
DEFAULT_CONFIG = REPO_ROOT / "tools" / "mutation_targets.json"

KILLED = "killed"
TIMEOUT = "timeout"
SURVIVED = "survived"
BUILD_FAILED = "build-failed"
SKIPPED = "skipped"
CLASSES = (KILLED, TIMEOUT, SURVIVED, BUILD_FAILED, SKIPPED)


# --------------------------------------------------------------------------------------------------------------------------------------------------
# Masking: the text with comments, literals and preprocessor lines blanked out (same length, same line breaks), so a scan sees only code.
# --------------------------------------------------------------------------------------------------------------------------------------------------
def _is_number_separator(text: str, i: int) -> bool:
    """True when the `'` at text[i] is a digit separator (100'000), not the start of a character literal."""
    j = i
    while j > 0 and (text[j - 1].isalnum() or text[j - 1] in "_'"):
        j -= 1
    return j < i and text[j].isdigit()


def mask_source(text: str) -> str:
    out = list(text)
    n = len(text)
    i = 0

    def blank(a: int, b: int) -> None:
        for k in range(a, b):
            if out[k] not in "\r\n":
                out[k] = " "

    while i < n:
        c = text[i]
        nxt = text[i + 1] if i + 1 < n else ""
        if c == "/" and nxt == "/":
            j = text.find("\n", i)
            j = n if j < 0 else j
            blank(i, j)
            i = j
        elif c == "/" and nxt == "*":
            j = text.find("*/", i + 2)
            j = n if j < 0 else j + 2
            blank(i, j)
            i = j
        elif c == '"' and i > 0 and text[i - 1] == "R":
            m = re.match(r'"([^()\\ \t\n]{0,16})\(', text[i:])
            if m is None:
                i += 1
                continue
            end_marker = ")" + m.group(1) + '"'
            j = text.find(end_marker, i + m.end())
            j = n if j < 0 else j + len(end_marker)
            blank(i, j)
            i = j
        elif c == '"':
            j = i + 1
            while j < n and text[j] != '"' and text[j] != "\n":
                j += 2 if text[j] == "\\" else 1
            j = min(j + 1, n)
            blank(i, j)
            i = j
        elif c == "'":
            if _is_number_separator(text, i):
                i += 1
                continue
            j = i + 1
            while j < n and text[j] != "'" and text[j] != "\n":
                j += 2 if text[j] == "\\" else 1
            j = min(j + 1, n)
            blank(i, j)
            i = j
        else:
            i += 1
    masked = "".join(out)
    # Preprocessor lines (with continuations) are not code either.
    lines = masked.split("\n")
    in_pp = False
    for k, line in enumerate(lines):
        stripped = line.lstrip()
        if in_pp or stripped.startswith("#"):
            continued = line.rstrip("\r").endswith("\\")
            lines[k] = re.sub(r"[^\r]", " ", line)
            in_pp = continued
    return "\n".join(lines)


# --------------------------------------------------------------------------------------------------------------------------------------------------
# Function bodies
# --------------------------------------------------------------------------------------------------------------------------------------------------
_TYPE_KEYWORDS = ("namespace", "struct", "class", "union", "enum", "extern")
_QUALIFIERS = ("const", "noexcept", "override", "final", "volatile", "mutable", "constexpr")
_NOEXCEPT_CLAUSE = re.compile(r"noexcept\s*\([^()]*\)$")


def _skip_template_prefix(header: str) -> str:
    """Drops a leading `template <...>` (by counting angle brackets, not by a pattern that could backtrack)."""
    if not header.startswith("template"):
        return header
    start = header.find("<")
    if start < 0:
        return header
    depth = 0
    for pos in range(start, len(header)):
        if header[pos] == "<":
            depth += 1
        elif header[pos] == ">":
            depth -= 1
            if depth == 0:
                return header[pos + 1 :].lstrip()
    return header


def _is_type_header(header: str) -> bool:
    h = _skip_template_prefix(header)
    for word in _TYPE_KEYWORDS:
        if h.startswith(word) and (len(h) == len(word) or not (h[len(word)].isalnum() or h[len(word)] == "_")):
            return True
    return False


def _is_function_header(header: str) -> bool:
    """True when the text before a `{` ends like a function signature: `)` followed only by qualifiers, ref-qualifiers and a trailing return type."""
    h = header.rstrip()
    arrow = h.rfind("->")
    if arrow != -1 and ")" in h[:arrow] and not any(c in h[arrow + 2 :] for c in ";{}"):
        h = h[:arrow].rstrip()
    changed = True
    while changed:
        changed = False
        found = _NOEXCEPT_CLAUSE.search(h)
        if found is not None:
            h = h[: found.start()].rstrip()
            changed = True
        for ref in ("&&", "&"):
            if h.endswith(ref):
                h = h[: -len(ref)].rstrip()
                changed = True
        for word in _QUALIFIERS:
            if h.endswith(word) and not (len(h) > len(word) and (h[-len(word) - 1].isalnum() or h[-len(word) - 1] == "_")):
                h = h[: -len(word)].rstrip()
                changed = True
    return h.endswith(")")


_UNARY_AFTER = frozenset({"return", "case", "else", "throw", "co_return", "co_yield", "co_await", "sizeof", "new", "delete", "typeid", "and", "or", "not"})
_CONTROL = re.compile(r"^(?:if|for|while|switch|catch|else|do|try)\b")


@dataclasses.dataclass(frozen=True)
class Body:
    start: int  # first character after `{`
    end: int  # index of the closing `}`
    name: str


def _function_name(header: str) -> str:
    m = re.search(r"([~\w:]+|operator\s*[^\s(]+)\s*\(", header)
    return m.group(1) if m else "<lambda>"


def find_bodies(masked: str) -> list[Body]:
    bodies: list[Body] = []
    stack: list[str] = []  # 'func' | 'inner' | 'type' | 'other'
    starts: list[int] = []
    names: list[str] = []
    seg_start = 0
    for i, c in enumerate(masked):
        if c == "{":
            header = masked[seg_start:i].strip()
            top = stack[-1] if stack else "type"
            if top in ("func", "inner"):
                kind = "inner"
            elif top == "other":
                kind = "other"
            elif _is_type_header(header):
                kind = "type"
            elif _is_function_header(header) and not _CONTROL.match(header):
                kind = "func"
            else:
                kind = "other"
            stack.append(kind)
            starts.append(i + 1)
            names.append(_function_name(header) if kind == "func" else "")
            seg_start = i + 1
        elif c == "}":
            if stack:
                kind = stack.pop()
                start = starts.pop()
                name = names.pop()
                if kind == "func":
                    bodies.append(Body(start, i, name))
            seg_start = i + 1
        elif c == ";":
            seg_start = i + 1
    bodies.sort(key=lambda b: b.start)
    return bodies


# --------------------------------------------------------------------------------------------------------------------------------------------------
# Mutants
# --------------------------------------------------------------------------------------------------------------------------------------------------
@dataclasses.dataclass(frozen=True)
class Mutant:
    operator: str
    start: int
    end: int
    replacement: str
    line: int
    function: str
    original: str  # the stripped source line, for the report and for matching `equivalent` entries
    index: int  # n-th mutant of this operator on this line

    @property
    def key(self) -> str:
        digest = hashlib.sha1(f"{self.operator}|{self.original}|{self.index}".encode()).hexdigest()[:10]
        return f"{self.operator}@{self.line}:{digest}"


def _prev_char(masked: str, i: int) -> str:
    j = i - 1
    while j >= 0 and masked[j] in " \t\r\n":
        j -= 1
    return masked[j] if j >= 0 else ""


def _next_char(masked: str, i: int) -> str:
    j = i
    while j < len(masked) and masked[j] in " \t\r\n":
        j += 1
    return masked[j] if j < len(masked) else ""


def _prev_word(masked: str, i: int) -> str:
    j = i - 1
    while j >= 0 and masked[j] in " \t\r\n":
        j -= 1
    k = j
    while k >= 0 and (masked[k].isalnum() or masked[k] == "_"):
        k -= 1
    return masked[k + 1 : j + 1]


def _operand_end(ch: str) -> bool:
    return ch.isalnum() or ch in "_)]"


def _template_angles(masked: str, lo: int, hi: int) -> set[int]:
    """Positions of `<` and `>` in masked[lo:hi] that open and close a template argument list (heuristic)."""
    marked: set[int] = set()
    allowed = set("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789_:, \t\r\n*&<>")
    for i in range(lo, hi):
        if masked[i] != "<":
            continue
        if i + 1 < hi and masked[i + 1] in "<=":
            continue
        if not (masked[i - 1].isalnum() or masked[i - 1] == "_") or masked[i - 1].isdigit() and not _prev_word(masked, i)[0:1].isalpha():
            continue
        depth = 0
        j = i
        while j < hi and masked[j] in allowed:
            if masked[j] == "<":
                depth += 1
            elif masked[j] == ">":
                depth -= 1
                if depth == 0:
                    break
            j += 1
        if j < hi and masked[j] == ">" and depth == 0:
            # `a < b && c > d` contains `&&` between the angle brackets and is stopped by the character set; a single `&` is a reference in a template list.
            segment = masked[i : j + 1]
            if "&&" in segment and segment.count("&&") > segment.count("<") - 1:
                continue
            depth = 0
            for k in range(i, j + 1):
                if masked[k] == "<":
                    depth += 1
                    marked.add(k)
                elif masked[k] == ">":
                    depth -= 1
                    marked.add(k)
    return marked


def _matching_paren(masked: str, i: int) -> int:
    depth = 0
    for j in range(i, len(masked)):
        if masked[j] == "(":
            depth += 1
        elif masked[j] == ")":
            depth -= 1
            if depth == 0:
                return j
    return -1


def _statement_end(masked: str, i: int) -> int:
    """End (exclusive) of the statement starting at i: a `{...}` block, or up to and including the next `;` outside parentheses and braces."""
    while i < len(masked) and masked[i] in " \t\r\n":
        i += 1
    if i >= len(masked):
        return -1
    if masked[i] == "{":
        depth = 0
        for j in range(i, len(masked)):
            if masked[j] == "{":
                depth += 1
            elif masked[j] == "}":
                depth -= 1
                if depth == 0:
                    return j + 1
        return -1
    paren = 0
    brace = 0
    for j in range(i, len(masked)):
        c = masked[j]
        if c == "(":
            paren += 1
        elif c == ")":
            paren -= 1
        elif c == "{":
            brace += 1
        elif c == "}":
            brace -= 1
            if brace < 0:
                return -1
        elif c == ";" and paren == 0 and brace == 0:
            return j + 1
    return -1


_ASSIGN_LINE = re.compile(r"^(\s*)([A-Za-z_][\w]*(?:(?:\.|->)[A-Za-z_]\w*|\[[^\]\n]*\])*)\s*=(?!=)\s*[^;\n]*;\s*$")


def generate_mutants(text: str) -> list[Mutant]:
    masked = mask_source(text)
    bodies = find_bodies(masked)
    line_starts = [0]
    for m in re.finditer("\n", text):
        line_starts.append(m.end())

    def line_of(pos: int) -> int:
        lo, hi = 0, len(line_starts) - 1
        while lo < hi:
            mid = (lo + hi + 1) // 2
            if line_starts[mid] <= pos:
                lo = mid
            else:
                hi = mid - 1
        return lo + 1

    def line_text(line: int) -> str:
        a = line_starts[line - 1]
        b = line_starts[line] if line < len(line_starts) else len(text)
        return text[a:b].strip()

    raw: list[tuple[str, int, int, str, str]] = []  # operator, start, end, replacement, function

    def add(operator: str, start: int, end: int, replacement: str, function: str) -> None:
        raw.append((operator, start, end, replacement, function))

    for body in bodies:
        lo, hi = body.start, body.end
        angles = _template_angles(masked, lo, hi)
        i = lo
        while i < hi:
            c = masked[i]
            two = masked[i : i + 2]
            three = masked[i : i + 3]
            if _prev_word(masked, i) == "operator":
                i += 1
                continue
            if two in ("==", "!="):
                add("eq_ne", i, i + 2, "!=" if two == "==" else "==", body.name)
                i += 2
                continue
            if two == "&&" or two == "||":
                add("and_or", i, i + 2, "||" if two == "&&" else "&&", body.name)
                i += 2
                continue
            if c in "<>" and i not in angles:
                if three in ("<=>", "<<=", ">>="):
                    i += 3
                    continue
                if two in ("<<", ">>"):
                    i += 2
                    continue
                if two in ("<=", ">="):
                    if _operand_end(_prev_char(masked, i)):
                        add("relational", i, i + 2, c, body.name)
                    i += 2
                    continue
                if i > lo and masked[i - 1] == "-" and c == ">":
                    i += 1
                    continue
                if _operand_end(_prev_char(masked, i)):
                    add("relational", i, i + 1, c + "=", body.name)
                i += 1
                continue
            if c in "+-":
                nxt = masked[i + 1] if i + 1 < hi else ""
                prv = masked[i - 1] if i > lo else ""
                number_exponent = prv in "eE" and re.search(r"\d\.?\d*[eE]$", masked[max(lo, i - 12) : i]) is not None
                if (
                    two not in ("++", "--", "+=", "-=", "->")
                    and prv not in "+-"
                    and _operand_end(_prev_char(masked, i))
                    and _prev_word(masked, i) not in _UNARY_AFTER
                    and not number_exponent
                    and nxt != ">"
                ):
                    add("add_sub", i, i + 1, "-" if c == "+" else "+", body.name)
                i += 2 if two in ("++", "--", "+=", "-=", "->") else 1
                continue
            if c.isalpha() or c == "_":
                j = i
                while j < hi and (masked[j].isalnum() or masked[j] == "_"):
                    j += 1
                word = masked[i:j]
                if word in ("true", "false"):
                    add("true_false", i, j, "false" if word == "true" else "true", body.name)
                i = j
                continue
            if c.isdigit() and (i == lo or not (masked[i - 1].isalnum() or masked[i - 1] in "_.")):
                m = re.match(r"(\d[\d']*)([uUlLzZ]*)(?![\w.])", masked[i:hi])
                if m is not None:
                    digits = m.group(1).replace("'", "")
                    value = int(digits)
                    suffix = m.group(2)
                    add("int_plus", i, i + m.end(), f"{value + 1}{suffix}", body.name)
                    if value > 0:
                        add("int_minus", i, i + m.end(), f"{value - 1}{suffix}", body.name)
                    i += m.end()
                    continue
                j = i
                while j < hi and (masked[j].isalnum() or masked[j] in "_.'"):
                    j += 1
                i = max(j, i + 1)
                continue
            i += 1

        # if statements: delete the guard, negate the condition
        for m in re.finditer(r"\bif\b", masked[lo:hi]):
            at = lo + m.start()
            j = at + 2
            while j < hi and masked[j] in " \t\r\n":
                j += 1
            if masked.startswith("constexpr", j) or masked.startswith("consteval", j) or j >= hi or masked[j] != "(":
                continue
            close = _matching_paren(masked, j)
            if close < 0 or close >= hi:
                continue
            condition = masked[j + 1 : close]
            top_level_semicolon = False
            depth = 0
            for ch in condition:
                depth += ch == "("
                depth -= ch == ")"
                if ch == ";" and depth == 0:
                    top_level_semicolon = True
            if top_level_semicolon or not condition.strip():
                continue
            add("negate_condition", j + 1, close, "!(" + text[j + 1 : close] + ")", body.name)
            end = _statement_end(masked, close + 1)
            if end < 0 or end > hi:
                continue
            k = end
            while k < hi and masked[k] in " \t\r\n":
                k += 1
            if masked.startswith("else", k) and not (k + 4 < len(masked) and (masked[k + 4].isalnum() or masked[k + 4] == "_")):
                continue
            add("delete_guard", at, end, ";", body.name)

        # swap two adjacent single-line assignments
        a_line = line_of(lo)
        b_line = line_of(hi)
        for ln in range(a_line, b_line):
            first = text[line_starts[ln - 1] : line_starts[ln]]
            second_end = line_starts[ln + 1] if ln + 1 < len(line_starts) else len(text)
            second = text[line_starts[ln] : second_end]
            if line_starts[ln - 1] < lo or second_end > hi + 1:
                continue
            if masked[line_starts[ln - 1] : line_starts[ln]].strip() == "" or masked[line_starts[ln] : second_end].strip() == "":
                continue
            m1 = _ASSIGN_LINE.match(masked[line_starts[ln - 1] : line_starts[ln]].rstrip("\r\n"))
            m2 = _ASSIGN_LINE.match(masked[line_starts[ln] : second_end].rstrip("\r\n"))
            if m1 is None or m2 is None:
                continue
            f_body = first.rstrip("\r\n")
            s_body = second.rstrip("\r\n")
            f_eol = first[len(f_body) :]
            s_eol = second[len(s_body) :]
            if f_body.strip() == s_body.strip():
                continue
            add("swap_assignments", line_starts[ln - 1], second_end, s_body + (f_eol or "\n") + f_body + s_eol, body.name)

    seen: set[tuple[str, int, int, str]] = set()
    counters: dict[tuple[str, int], int] = {}
    mutants: list[Mutant] = []
    for operator, start, end, replacement, function in sorted(raw, key=lambda r: (r[1], r[0], r[2], r[3])):
        key = (operator, start, end, replacement)
        if key in seen:
            continue
        seen.add(key)
        line = line_of(start)
        original = line_text(line)
        if original.startswith("static_assert"):
            continue
        n = counters.get((operator, line), 0)
        counters[(operator, line)] = n + 1
        mutants.append(Mutant(operator, start, end, replacement, line, function, original, n))
    return mutants


def apply_mutant(text: str, mutant: Mutant) -> str:
    return text[: mutant.start] + mutant.replacement + text[mutant.end :]


# --------------------------------------------------------------------------------------------------------------------------------------------------
# Configuration
# --------------------------------------------------------------------------------------------------------------------------------------------------
@dataclasses.dataclass
class HeaderConfig:
    name: str
    path: str
    targets: list[str]
    ctest_regex: str
    max_mutants: int
    seed: int
    skips: list[dict[str, Any]]
    equivalent: list[dict[str, Any]]


class ConfigError(Exception):
    pass


def load_config(path: Path) -> dict[str, HeaderConfig]:
    try:
        raw = json.loads(path.read_text(encoding="utf-8"))
    except (OSError, ValueError) as error:
        raise ConfigError(f"cannot read {path}: {error}") from error
    if not isinstance(raw, dict) or raw.get("version") != 1 or not isinstance(raw.get("headers"), dict):
        raise ConfigError("the configuration needs {\"version\": 1, \"headers\": {...}}")
    defaults = raw.get("defaults", {})
    result: dict[str, HeaderConfig] = {}
    for name, entry in raw["headers"].items():
        if not isinstance(entry, dict):
            raise ConfigError(f"{name}: not an object")
        for field in ("path", "targets", "ctest_regex"):
            if field not in entry:
                raise ConfigError(f"{name}: missing {field}")
        if not isinstance(entry["targets"], list) or not entry["targets"] or not all(isinstance(t, str) for t in entry["targets"]):
            raise ConfigError(f"{name}: targets must be a non-empty list of names")
        skips = entry.get("skip", [])
        equivalent = entry.get("equivalent", [])
        for skip in skips:
            if not isinstance(skip, dict) or not str(skip.get("reason", "")).strip():
                raise ConfigError(f"{name}: every skip needs a written reason")
            if not any(k in skip for k in ("lines", "function", "operator")):
                raise ConfigError(f"{name}: a skip needs lines, function or operator")
        for eq in equivalent:
            if not isinstance(eq, dict) or not str(eq.get("reason", "")).strip() or "line_text" not in eq or "operator" not in eq:
                raise ConfigError(f"{name}: every equivalent entry needs operator, line_text and a written reason")
        result[name] = HeaderConfig(
            name=name,
            path=str(entry["path"]),
            targets=list(entry["targets"]),
            ctest_regex=str(entry["ctest_regex"]),
            max_mutants=int(entry.get("max_mutants", defaults.get("max_mutants", 200))),
            seed=int(entry.get("seed", defaults.get("seed", 1))),
            skips=list(skips),
            equivalent=list(equivalent),
        )
    return result


def _in_lines(spec: Any, line: int) -> bool:
    if isinstance(spec, int):
        return line == spec
    a, _, b = str(spec).partition("-")
    return int(a) <= line <= int(b or a)


def skip_reason(config: HeaderConfig, mutant: Mutant) -> str | None:
    for skip in config.skips:
        if "lines" in skip and not _in_lines(skip["lines"], mutant.line):
            continue
        if "function" in skip and skip["function"] != mutant.function:
            continue
        if "operator" in skip and skip["operator"] != mutant.operator:
            continue
        return str(skip["reason"])
    return None


def equivalent_reason(config: HeaderConfig, mutant: Mutant) -> str | None:
    for eq in config.equivalent:
        if eq["operator"] == mutant.operator and eq["line_text"].strip() == mutant.original and int(eq.get("index", 0)) == mutant.index:
            return str(eq["reason"])
    return None


def sample_mutants(mutants: list[Mutant], limit: int, seed: int) -> list[Mutant]:
    if len(mutants) <= limit:
        return list(mutants)
    chosen = random.Random(seed).sample(range(len(mutants)), limit)
    return [mutants[k] for k in sorted(chosen)]


# --------------------------------------------------------------------------------------------------------------------------------------------------
# Running
# --------------------------------------------------------------------------------------------------------------------------------------------------
@dataclasses.dataclass
class Options:
    build_command: str
    test_command: str
    build_dir: str
    prefix: str
    build_timeout: int
    test_timeout: int
    state_path: Path | None
    git_check: bool
    cwd: Path
    retest_survived: bool = False  # drop the survivors from a resumed state: new tests may have killed them


class SweepError(Exception):
    pass


def _kill_tree(proc: subprocess.Popen[str]) -> None:
    try:
        if os.name == "nt":
            subprocess.run(["taskkill", "/F", "/T", "/PID", str(proc.pid)], capture_output=True, check=False)
        else:
            os.killpg(os.getpgid(proc.pid), signal.SIGKILL)
    except (OSError, ProcessLookupError):
        pass


def run_command(command: str, cwd: Path, timeout: int) -> tuple[int | None, str]:
    """Runs a shell command; (None, output) on timeout (the whole process tree is killed)."""
    kwargs: dict[str, Any] = {}
    if os.name != "nt":
        kwargs["start_new_session"] = True
    proc = subprocess.Popen(
        command,
        shell=True,
        cwd=str(cwd),
        stdin=subprocess.DEVNULL,  # a detached run has no console: an inherited stdin makes cmd.exe fail at once
        stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
        text=True,
        encoding="utf-8",
        errors="replace",
        **kwargs,
    )
    try:
        out, _ = proc.communicate(timeout=timeout)
        return proc.returncode, out or ""
    except subprocess.TimeoutExpired:
        _kill_tree(proc)
        try:
            out, _ = proc.communicate(timeout=30)
        except subprocess.TimeoutExpired:
            out = ""
        return None, out or ""


def file_hash(path: Path) -> str:
    return hashlib.sha256(path.read_bytes()).hexdigest()


def git_path_clean(path: Path, cwd: Path) -> bool:
    result = subprocess.run(["git", "status", "--porcelain", "--", str(path)], cwd=str(cwd), capture_output=True, text=True, check=False)
    return result.returncode == 0 and result.stdout.strip() == ""


def _quote(value: str) -> str:
    """A path that contains a space is quoted for the shell (the templates are written with bare {build_dir} and {header})."""
    if " " not in value or value.startswith('"'):
        return value
    return f'"{value}"' if os.name == "nt" else shlex.quote(value)


def _format(template: str, config: HeaderConfig, options: Options, header: Path) -> str:
    return template.format(
        build_dir=_quote(options.build_dir),
        targets=" ".join(config.targets),
        regex=config.ctest_regex,
        header=_quote(str(header)),
        test_timeout=options.test_timeout,
    )


def run_one(mutated: str, header: Path, config: HeaderConfig, options: Options, original_bytes: bytes, original_hash: str) -> tuple[str, str]:
    """Applies one mutated text to the header, builds, tests, and restores. Returns (class, detail)."""
    try:
        header.write_bytes(mutated.encode("utf-8"))
        build = (options.prefix + " " if options.prefix else "") + _format(options.build_command, config, options, header)
        code, out = run_command(build, options.cwd, options.build_timeout)
        if code is not None and code != 0:
            # A compiler that dies under memory pressure looks like a broken mutant: look once more before calling it one.
            code, out = run_command(build, options.cwd, options.build_timeout)
        if code is None:
            return TIMEOUT, "build timed out"
        if code != 0:
            return BUILD_FAILED, " ".join(out.strip().split())[-300:]  # the tail of the compiler's words, for diagnosing a broken environment
        test = (options.prefix + " " if options.prefix else "") + _format(options.test_command, config, options, header)
        code, out = run_command(test, options.cwd, options.test_timeout)
        if code is None:
            return TIMEOUT, "tests timed out"
        if "No tests were found" in out:
            raise SweepError("the test command found no tests: check ctest_regex and targets for " + config.name)
        return (SURVIVED if code == 0 else KILLED), ""
    finally:
        header.write_bytes(original_bytes)
        if file_hash(header) != original_hash:
            raise SweepError("the header was not restored byte for byte: " + str(header))


def load_state(path: Path | None) -> dict[str, Any]:
    if path is None or not path.exists():
        return {}
    try:
        value = json.loads(path.read_text(encoding="utf-8"))
        return value if isinstance(value, dict) else {}
    except (OSError, ValueError):
        return {}


def save_state(path: Path | None, state: dict[str, Any]) -> None:
    if path is None:
        return
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(".tmp")
    tmp.write_text(json.dumps(state, indent=1, sort_keys=True), encoding="utf-8")
    os.replace(tmp, path)


@dataclasses.dataclass
class Result:
    mutant: Mutant
    outcome: str
    detail: str
    justification: str  # the skip reason, or the equivalent-mutant reason of a survivor


def sweep(config: HeaderConfig, options: Options, limit: int | None = None, only_lines: str | None = None, log: Any = print) -> list[Result]:
    header = (options.cwd / config.path).resolve()
    if not header.is_file():
        raise SweepError(f"no such header: {header}")
    original_bytes = header.read_bytes()
    original_hash = hashlib.sha256(original_bytes).hexdigest()
    if options.git_check and not git_path_clean(header, options.cwd):
        raise SweepError(f"{header} has uncommitted changes: a sweep needs the header exactly as committed")
    text = original_bytes.decode("utf-8")
    mutants = generate_mutants(text)
    if only_lines is not None:
        mutants = [m for m in mutants if _in_lines(only_lines, m.line)]
    mutants = sample_mutants(mutants, limit if limit is not None else config.max_mutants, config.seed)

    state = load_state(options.state_path)
    if state.get("header_hash") != original_hash:
        state = {"header": config.name, "header_hash": original_hash, "results": {}}
    if options.retest_survived:
        state["results"] = {key: value for key, value in state["results"].items() if value.get("outcome") != SURVIVED}
    results: list[Result] = []
    try:
        for n, mutant in enumerate(mutants, 1):
            reason = skip_reason(config, mutant)
            if reason is not None:
                results.append(Result(mutant, SKIPPED, "", reason))
                continue
            known = state["results"].get(mutant.key)
            if known is not None and known["outcome"] != BUILD_FAILED:  # a build failure may be the machine, not the mutant: try it again on a resume
                results.append(Result(mutant, known["outcome"], known.get("detail", ""), equivalent_reason(config, mutant) or ""))
                continue
            started = time.time()
            if file_hash(header) != original_hash:
                raise SweepError("the header differs from the original before a mutation: " + str(header))
            outcome, detail = run_one(apply_mutant(text, mutant), header, config, options, original_bytes, original_hash)
            justification = (equivalent_reason(config, mutant) or "") if outcome == SURVIVED else ""
            results.append(Result(mutant, outcome, detail, justification))
            state["results"][mutant.key] = {"outcome": outcome, "detail": detail}
            save_state(options.state_path, state)
            log(f"[{n}/{len(mutants)}] {outcome:<12} {mutant.operator:<18} line {mutant.line:<5} {mutant.original[:90]}  ({time.time() - started:.0f}s)")
            if outcome == BUILD_FAILED and detail:
                log("      " + detail[-200:])
            sys.stdout.flush()
    finally:
        header.write_bytes(original_bytes)
        if options.git_check and not git_path_clean(header, options.cwd):
            print("WARNING: the header is not clean after the sweep: " + str(header), file=sys.stderr)
    if file_hash(header) != original_hash:
        raise SweepError("the header was not restored at the end of the sweep: " + str(header))
    return results


def summarize(results: Iterable[Result]) -> dict[str, int]:
    counts = {name: 0 for name in CLASSES}
    counts["survived-justified"] = 0
    for r in results:
        counts[r.outcome] += 1
        if r.outcome == SURVIVED and r.justification:
            counts["survived-justified"] += 1
    return counts


def format_report(config: HeaderConfig, results: list[Result]) -> str:
    counts = summarize(results)
    unjustified = counts[SURVIVED] - counts["survived-justified"]
    lines = [
        f"## {config.name} ({config.path})",
        (
            f"mutants: {len(results)}  killed: {counts[KILLED]}  timeout: {counts[TIMEOUT]}  survived: {counts[SURVIVED]} "
            f"(justified {counts['survived-justified']}, open {unjustified})  build-failed: {counts[BUILD_FAILED]}  skipped: {counts[SKIPPED]}"
        ),
    ]
    for r in results:
        if r.outcome == SURVIVED:
            tag = f"equivalent: {r.justification}" if r.justification else "OPEN"
            lines.append(f"  survived  line {r.mutant.line}  {r.mutant.operator}  `{r.mutant.original}`  ->  {tag}")
    skipped: dict[str, int] = {}
    for r in results:
        if r.outcome == SKIPPED:
            skipped[r.justification] = skipped.get(r.justification, 0) + 1
    for reason, count in sorted(skipped.items()):
        lines.append(f"  skipped {count}: {reason}")
    return "\n".join(lines)


# --------------------------------------------------------------------------------------------------------------------------------------------------
# Self-test: the tool against a toy header and stub build/test commands (no compiler, no network).
# --------------------------------------------------------------------------------------------------------------------------------------------------
TOY_HEADER = """// toy.hpp -- a header the sweep is tested on. Comments such as `a == b`, `x < y` and `true` are never mutated.
#pragma once
#include <array>
#include <cstdint>
#define TOY_LIMIT (1 + 2)

namespace toy {

inline constexpr std::int64_t kLimit = 10 + 5;  // class-level initialiser: not a function body

struct Counter {
    std::int64_t n{0};
    std::array<int, 3> cells{};
    bool bump(std::int64_t by) {
        if (by < 0) return false;
        n += by;
        return n <= kLimit;
    }
    bool equal(std::int64_t a, std::int64_t b) const { return a == b; }
    std::int64_t span(std::int64_t a, std::int64_t b) const { return a + b; }
    bool both(bool a, bool b) const { return a && b; }
    bool flag() const { return true; }
    const char* name() const { return "x == y && true < 3"; }
    std::int64_t twice() const { return 2 * n; }
    std::int64_t cell_sum() const {
        std::array<int, 3> local{};
        int total = 0;
        total = 1;
        n_copy = total;
        return static_cast<std::int64_t>(local.size()) + total;
    }
    std::int64_t n_copy{0};
    std::int64_t guarded(std::int64_t v) {
        if (v > 100) {
            return -1;
        }
        return v;
    }
};

}  // namespace toy
"""


def _stub_script() -> str:
    return r'''
import sys, time
mode, header = sys.argv[1], sys.argv[2]
text = open(header, encoding="utf-8", newline="").read()
if mode == "build":
    # a header "does not compile" when `a && b` became `a || b` (a stand-in for a mutation the compiler refuses)
    sys.exit(1 if "return a || b;" in text else 0)
# test: the toy tests check a few lines and nothing else
must = ["if (by < 0) return false;", "return a == b;", "return a + b;", "return a && b;", "return true;", "if (v > 100) {"]
if "return 2 * n;" not in text:
    time.sleep(30)  # an infinite loop stand-in: the sweep's own timeout must end it
sys.exit(0 if all(m in text for m in must) else 1)
'''


def self_test() -> int:
    failures: list[str] = []

    def check(condition: bool, message: str) -> None:
        if not condition:
            failures.append(message)

    # -- the masking ---------------------------------------------------------------------------------------------------------------
    masked = mask_source(TOY_HEADER)
    check(len(masked) == len(TOY_HEADER), "masking changed the length")
    check("a == b`" not in masked.split("\n")[0], "a comment was not masked")
    check('"x == y' not in masked and "x == y" not in masked, "a string literal was not masked")
    check("TOY_LIMIT" not in masked, "a preprocessor line was not masked")
    check(mask_source("int a = 100'000; char c = '<';").count("'") == 1, "a digit separator or a character literal was mishandled")

    # -- the mutants ---------------------------------------------------------------------------------------------------------------
    mutants = generate_mutants(TOY_HEADER)
    by_line: dict[int, list[Mutant]] = {}
    for m in mutants:
        by_line.setdefault(m.line, []).append(m)
    lines = TOY_HEADER.split("\n")

    def ops_on(text_fragment: str) -> list[str]:
        out: list[str] = []
        for number, line in enumerate(lines, 1):
            if text_fragment in line:
                out.extend(m.operator for m in by_line.get(number, []))
        return out

    check(not any("10 + 5" in m.original for m in mutants), "a class-level initialiser was mutated")
    check(not any(m.original.startswith("//") or m.original.startswith("#") for m in mutants), "a comment or preprocessor line was mutated")
    check(not any("x == y" in m.original and m.operator != "int_plus" and m.operator != "int_minus" for m in mutants if "name()" in m.original), "a string literal was mutated")
    check(not any(m.function == "" for m in mutants), "a mutant without a function")
    check("relational" in ops_on("if (by < 0) return false;"), "`<` in a condition was not mutated")
    check(ops_on("if (by < 0) return false;").count("delete_guard") == 1, "the guard `if (by < 0) return false;` cannot be deleted")
    check("negate_condition" in ops_on("if (by < 0) return false;"), "the condition was not negated")
    check(ops_on("return n <= kLimit;").count("relational") == 1, "`<=` was not mutated exactly once")
    check(sorted(ops_on("return a == b;")) == ["eq_ne"], "`==` mutants: " + str(ops_on("return a == b;")))
    check(ops_on("return a + b;") == ["add_sub"], "`+` mutants: " + str(ops_on("return a + b;")))
    check(ops_on("return a && b;") == ["and_or"], "`&&` mutants: " + str(ops_on("return a && b;")))
    check(ops_on("bool flag() const { return true; }") == ["true_false"], "`true` mutants: " + str(ops_on("bool flag() const { return true; }")))
    check(sorted(ops_on("return 2 * n;")) == ["int_minus", "int_plus"], "integer constant mutants: " + str(ops_on("return 2 * n;")))
    check(ops_on("std::array<int, 3> local{};").count("relational") == 0, "a template bracket was mutated")
    check(ops_on("n += by;") == [], "`+=` was mutated: " + str(ops_on("n += by;")))
    check("swap_assignments" in ops_on("total = 1;"), "two adjacent assignments were not swapped")
    check(ops_on("return -1;").count("add_sub") == 0, "a unary minus was mutated")
    check(len({m.key for m in mutants}) == len(mutants), "mutant keys are not unique")
    sampled_a = sample_mutants(mutants, 7, 5)
    sampled_b = sample_mutants(mutants, 7, 5)
    check(sampled_a == sampled_b and len(sampled_a) == 7, "sampling is not deterministic")
    check([m.start for m in sampled_a] == sorted(m.start for m in sampled_a), "a sample is not in source order")
    for m in mutants:
        check(apply_mutant(TOY_HEADER, m) != TOY_HEADER, f"mutant {m.key} changes nothing")

    # -- the runner, with stub commands --------------------------------------------------------------------------------------------
    work = Path(tempfile.mkdtemp(prefix="mutation_sweep_selftest_"))
    try:
        (work / "include").mkdir()
        header = work / "include" / "toy.hpp"
        header.write_bytes(TOY_HEADER.encode("utf-8"))
        (work / "stub.py").write_text(_stub_script(), encoding="utf-8")
        have_git = shutil.which("git") is not None
        if have_git:
            for args in (["init", "-q"], ["add", "-A"], ["-c", "user.email=t@example.invalid", "-c", "user.name=selftest", "commit", "-q", "-m", "toy"]):
                subprocess.run(["git"] + args, cwd=str(work), capture_output=True, check=False)
        py = f'"{sys.executable}"'
        config = HeaderConfig(
            name="toy",
            path="include/toy.hpp",
            targets=["toy_test"],
            ctest_regex="Toy",
            max_mutants=100,
            seed=3,
            skips=[{"operator": "swap_assignments", "reason": "self-test skip"}],
            equivalent=[],
        )
        options = Options(
            build_command=f"{py} stub.py build {{header}}",
            test_command=f"{py} stub.py test {{header}}",
            build_dir="unused",
            prefix="",
            build_timeout=60,
            test_timeout=10,
            state_path=work / "state.json",
            git_check=have_git,
            cwd=work,
        )
        before = header.read_bytes()
        quiet: Any = lambda *_: None
        results = sweep(config, options, limit=None, log=quiet)
        check(header.read_bytes() == before, "the header was not restored")
        counts = summarize(results)
        for outcome in CLASSES:
            check(counts[outcome] > 0, f"no mutant ended as {outcome}: {counts}")
        check(sum(counts[c] for c in CLASSES) == len(results), "classes do not add up")
        # a mutant on a line the toy tests check is killed; on a line they do not check it survives
        for r in results:
            if r.mutant.original.endswith("return a == b; }") and r.outcome != SKIPPED:
                check(r.outcome == KILLED, "a mutant of a checked line survived")
            if r.mutant.original.endswith("return 2 * n; }") and r.outcome != SKIPPED:
                check(r.outcome == TIMEOUT, "the stub's timeout mutant was not reported as timeout: " + r.outcome)
        # resume: a second run reads the state and runs nothing new
        again = sweep(config, options, limit=None, log=quiet)
        check([(r.mutant.key, r.outcome) for r in again] == [(r.mutant.key, r.outcome) for r in results], "a resumed sweep differs")
        # a sweep refuses a dirty header and a header that changes under it
        if have_git:
            header.write_bytes(before + b"// dirty\n")
            try:
                sweep(config, options, log=quiet)
                check(False, "a dirty header was accepted")
            except SweepError:
                pass
            header.write_bytes(before)
        # an equivalent entry justifies a survivor
        survivors = [r for r in results if r.outcome == SURVIVED]
        if survivors:
            s = survivors[0].mutant
            config.equivalent = [{"operator": s.operator, "line_text": s.original, "index": s.index, "reason": "self-test"}]
            options.state_path = work / "state2.json"
            second = sweep(config, options, log=quiet)
            check(any(r.justification == "self-test" and r.mutant.key == s.key for r in second), "an equivalent entry did not justify its survivor")
        check("survived" in format_report(config, results), "the report lists no survivor")
    finally:
        shutil.rmtree(work, ignore_errors=True)

    if failures:
        print("mutation_sweep self-test FAILED:")
        for failure in failures:
            print("  - " + failure)
        return 1
    print(f"mutation_sweep self-test passed ({len(mutants)} mutants generated on the toy header, {len(results)} run)")
    return 0


# --------------------------------------------------------------------------------------------------------------------------------------------------
# Command line
# --------------------------------------------------------------------------------------------------------------------------------------------------
def assert_untouched(config: dict[str, HeaderConfig], base: str, cwd: Path) -> int:
    result = subprocess.run(["git", "diff", "--name-only", f"{base}...HEAD"], cwd=str(cwd), capture_output=True, text=True, check=False)
    if result.returncode != 0:
        print("git diff failed: " + result.stderr.strip(), file=sys.stderr)
        return 2
    changed = {line.strip() for line in result.stdout.splitlines() if line.strip()}
    dirty = subprocess.run(["git", "status", "--porcelain"], cwd=str(cwd), capture_output=True, text=True, check=False).stdout.splitlines()
    changed |= {line[3:].strip() for line in dirty}
    offending = sorted(h.path for h in config.values() if h.path in changed)
    if offending:
        print("a configured header is part of the change (a mutated header must never be committed):")
        for path in offending:
            print("  " + path)
        return 1
    print(f"no configured header is touched relative to {base}")
    return 0


def main(argv: list[str]) -> int:
    for stream in (sys.stdout, sys.stderr):  # a GBK console must not kill a sweep over one compiler message
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(encoding="utf-8", errors="replace")
    parser = argparse.ArgumentParser(description=__doc__.split("\n")[0], formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("headers", nargs="*", help="names from the configuration")
    parser.add_argument("--config", default=str(DEFAULT_CONFIG))
    parser.add_argument("--list", action="store_true", help="print the mutants that would run and exit")
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--check-config", action="store_true")
    parser.add_argument("--assert-untouched", metavar="BASE")
    parser.add_argument("--confirm-dedicated-worktree", action="store_true", help="this checkout is a dedicated worktree: the header is mutated in place")
    parser.add_argument("--build-dir", default="native/build-msvc")
    parser.add_argument("--prefix", default="", help="shell text put before every command, e.g. an environment setup `call vcvarsall.bat x64 &&`")
    parser.add_argument("--build-command", default="cmake --build {build_dir} --config Release --target {targets}")
    parser.add_argument("--test-command", default="ctest --test-dir {build_dir} -C Release -R \"{regex}\" --timeout {test_timeout} --output-on-failure")
    parser.add_argument("--build-timeout", type=int, default=1800)
    parser.add_argument("--test-timeout", type=int, default=300)
    parser.add_argument("--max-mutants", type=int)
    parser.add_argument("--only-lines", help="a line or a range a-b")
    parser.add_argument("--state-dir", help="where the resumable state lives (default: <build-dir>/mutation_state, never committed)")
    parser.add_argument("--report", help="write the markdown report here")
    parser.add_argument("--fail-on-unjustified", action="store_true")
    parser.add_argument("--retest-survived", action="store_true", help="run the survivors of a resumed state again (after adding tests)")
    args = parser.parse_args(argv)

    if args.self_test:
        return self_test()
    try:
        configs = load_config(Path(args.config))
    except ConfigError as error:
        print(f"configuration error: {error}", file=sys.stderr)
        return 2
    cwd = REPO_ROOT
    if args.check_config:
        missing = [h.path for h in configs.values() if not (cwd / h.path).is_file()]
        if missing:
            print("configured headers that do not exist: " + ", ".join(missing))
            return 1
        print(f"configuration ok: {len(configs)} headers")
        return 0
    if args.assert_untouched:
        return assert_untouched(configs, args.assert_untouched, cwd)
    if not args.headers:
        print("name at least one header (see --config), or use --self-test / --check-config / --assert-untouched", file=sys.stderr)
        return 2
    unknown = [h for h in args.headers if h not in configs]
    if unknown:
        print("not in the configuration: " + ", ".join(unknown), file=sys.stderr)
        return 2

    if args.list:
        for name in args.headers:
            config = configs[name]
            text = (cwd / config.path).read_text(encoding="utf-8")
            all_mutants = generate_mutants(text)
            chosen = sample_mutants(all_mutants, args.max_mutants or config.max_mutants, config.seed)
            print(f"{name}: {len(all_mutants)} mutants, {len(chosen)} after sampling (seed {config.seed})")
            for m in chosen:
                reason = skip_reason(config, m)
                print(f"  {m.key:<32} line {m.line:<5} {m.function[:28]:<28} {m.original[:80]}" + (f"   [skipped: {reason}]" if reason else ""))
        return 0

    if not args.confirm_dedicated_worktree:
        print("a sweep mutates the header in place: run it in a dedicated worktree and pass --confirm-dedicated-worktree", file=sys.stderr)
        return 2
    state_dir = Path(args.state_dir) if args.state_dir else cwd / args.build_dir / "mutation_state"
    reports: list[str] = []
    exit_code = 0
    for name in args.headers:
        config = configs[name]
        options = Options(
            build_command=args.build_command,
            test_command=args.test_command,
            build_dir=args.build_dir,
            prefix=args.prefix,
            build_timeout=args.build_timeout,
            test_timeout=args.test_timeout,
            state_path=state_dir / f"{name}.json",
            git_check=True,
            cwd=cwd,
            retest_survived=args.retest_survived,
        )
        try:
            results = sweep(config, options, limit=args.max_mutants, only_lines=args.only_lines)
        except SweepError as error:
            print(f"sweep of {name} stopped: {error}", file=sys.stderr)
            return 2
        report = format_report(config, results)
        print(report)
        reports.append(report)
        counts = summarize(results)
        if args.fail_on_unjustified and counts[SURVIVED] > counts["survived-justified"]:
            exit_code = 1
    if args.report:
        Path(args.report).write_text("\n\n".join(reports) + "\n", encoding="utf-8")
    return exit_code


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
