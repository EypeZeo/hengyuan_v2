"""Resumable record pass: what the verifier derived from the settled part of a lake, kept on disk.

A lake only grows, and a sealed segment never changes, so replaying every record of every past day each
time costs more every week (2026-12: over eight hours, past the scheduler's limit) and always ends in the
same state. A checkpoint is that state: everything the record pass knew after the last settled segment.
The next verify loads it and replays only what came later.

What is NOT skipped: every segment, settled or not, is still hashed against the manifest on every verify.
Same bytes and same code give the same state, so the checkpoint is used only if both still hold: the
verifier's own sources (``code_key``) and the name and SHA-256 of every segment it covers. Anything else
(another version, a changed manifest entry, a damaged file) makes it unusable and the pass starts over.

The file is a pickle written and read by this tool on the operator's machine; its digest catches a torn or
rotted file, not somebody who can already write to that directory.
"""

from __future__ import annotations

import hashlib
import os
import pickle
from datetime import date, timedelta
from pathlib import Path
from typing import Any

FORMAT = 1
SETTLE_DAYS = 2  # the newest days are always replayed: their segments may still be arriving
GAP_PATIENCE_DAYS = 14  # a missing segment number younger than this is waited for, an older one is accepted
STEP_DAYS = 7  # a first pass saves its progress this often, so a killed one resumes instead of restarting

_SOURCES = (
    "bridge.py",
    "envelope.py",
    "verify/checkpoint.py",
    "verify/reader.py",
    "verify/report.py",
    "verify/streams.py",
)


def _digest(base: Path) -> str:
    """Digest of the sources that decide the pass (line endings normalised: a checkout is not a change)."""
    h = hashlib.sha256(b"format %d\n" % FORMAT)
    for rel in _SOURCES:
        h.update(rel.encode("ascii") + b"\0" + (base / rel).read_bytes().replace(b"\r\n", b"\n") + b"\0")
    return h.hexdigest()


# Taken when the code is loaded: a file edited during a pass of hours must not sign what the old code found.
_LOADED = _digest(Path(__file__).resolve().parent.parent)


def code_key() -> str:
    return _LOADED


def save(path: Path, state: Any) -> None:
    body = pickle.dumps({"key": code_key(), "state": state}, protocol=pickle.HIGHEST_PROTOCOL)
    tmp = path.with_name(path.name + ".tmp")
    with open(tmp, "wb") as fh:
        fh.write(hashlib.sha256(body).digest())
        fh.write(body)
        fh.flush()
        os.fsync(fh.fileno())
    os.replace(tmp, path)


def load(path: Path) -> Any | None:
    """The saved state, or ``None`` if there is none that this code may use."""
    try:
        raw = path.read_bytes()
    except OSError:
        return None
    digest, body = raw[:32], raw[32:]
    if hashlib.sha256(body).digest() != digest:
        return None
    try:
        obj = pickle.loads(body)
    except Exception:  # noqa: BLE001 - an unreadable checkpoint only costs a full pass
        return None
    return obj["state"] if isinstance(obj, dict) and obj.get("key") == code_key() else None


def segment_day(name: str) -> date | None:
    """``raw/<venue>/<cls>/<YYYYMMDD>/<HH>-<segseq>.jsonl.zst`` -> the day."""
    try:
        day = name.split("/")[3]
        return date(int(day[:4]), int(day[4:6]), int(day[6:8]))
    except (IndexError, ValueError):
        return None


def _segseq(name: str) -> int | None:
    try:
        return int(name.rsplit("/", 1)[1].split("-", 1)[1].split(".", 1)[0])
    except (IndexError, ValueError):
        return None


def settled_before(names: list[str], damaged: set[str]) -> date | None:
    """Segments of days strictly before the result are settled; ``None`` if nothing is.

    Segment numbers are drawn from one counter for all classes, so a missing number is a segment that has
    not been pulled yet (an interrupted pull) or never will be (lost in a crash). A recent one holds the
    settled part back to just before its day. So does a file that does not match its manifest entry.
    """
    days = {n: d for n in names if (d := segment_day(n)) is not None}
    if not days:
        return None
    newest = max(days.values())
    cut = newest - timedelta(days=SETTLE_DAYS - 1)
    by_seq = sorted((s, days[n]) for n in days if (s := _segseq(n)) is not None)
    for (a, day_a), (b, _) in zip(by_seq, by_seq[1:], strict=False):
        if b > a + 1 and newest - day_a <= timedelta(days=GAP_PATIENCE_DAYS):
            cut = min(cut, day_a)
            break
    return min([cut, *(days[n] for n in damaged if n in days)])
