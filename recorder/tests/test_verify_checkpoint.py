"""The checkpointed verify must give, at every stage of a growing lake, the verdict of a full replay."""

from __future__ import annotations

import json
import random
import shutil
from datetime import date
from pathlib import Path

import pytest
from lake import SPOT_DEPTH, SPOT_TRADE, USDM_AGG, LakeBuilder

from hy_recorder.cli import main
from hy_recorder.verify import checkpoint as ckpt
from hy_recorder.verify import report as vreport
from hy_recorder.verify import verify_lake

DAYS = 12


def _msg(stream: str, **data) -> bytes:
    return json.dumps({"stream": stream.split(":", 1)[1], "data": data}).encode()


def _write_days(b: LakeBuilder, days: range, rng: random.Random, ids: dict[str, int]) -> None:
    """One generation per connection over several days, so every chain crosses segment and day borders."""
    gd = b.open_conn("spot_depth", [SPOT_DEPTH])
    gt = b.open_conn("spot_trade", [SPOT_TRADE])
    gm = b.open_conn("usdm_market", [USDM_AGG])
    for day in days:
        for step in range(0, 24, 3):
            if day == 5 and step == 12:  # a depth gap nobody explained, then a new generation
                ids["u"] += 7
            if day == 5 and step == 15:
                gd = b.open_conn("spot_depth", [SPOT_DEPTH])
            first = ids["u"] + 1
            ids["u"] += rng.randint(1, 5)
            b.record("spot", "depth", SPOT_DEPTH, _msg(SPOT_DEPTH, U=first, u=ids["u"]), gd)
            if step % 6 == 3:
                body = json.dumps({"lastUpdateId": ids["u"], "bids": [], "asks": []}).encode()
                b.record("spot", "snapshot", "spot:snapshot:BTCUSDT", body, gd, kind="s")
            ids["t"] += 3 if (day, step) == (3, 9) else 1  # two trades the exchange never sent
            b.record("spot", "trade", SPOT_TRADE, _msg(SPOT_TRADE, t=ids["t"]), gt)
            ids["a"] += 1
            b.record("usdm", "market", USDM_AGG, _msg(USDM_AGG, a=ids["a"], f=1, l=1), gm)
            if (day, step) == (6, 3):
                b.next_q()  # a record that was numbered and never written
            b.event("CLOCK_PROBE", venue="spot", rtt_us=1, offset_ms=0.0)
            b.clock.advance(3 * 3600)


@pytest.fixture(scope="module")
def full_lake(tmp_path_factory) -> Path:
    root = tmp_path_factory.mktemp("full")
    rng, ids = random.Random(7), {"u": 1000, "t": 50, "a": 900}
    b = LakeBuilder(root)
    _write_days(b, range(0, 8), rng, ids)
    b.stop(clean=False)  # an unclean end whose tail is sealed
    b2 = LakeBuilder(root)
    b2.clock.advance(8 * 86400 + 600)
    _write_days(b2, range(8, DAYS), rng, ids)
    b2.stop()
    return root


def _events(root: Path, sub: str) -> list[dict]:
    return [json.loads(x) for fp in sorted((root / sub).glob("*.jsonl")) for x in fp.read_text().splitlines()]


def _put(root: Path, sub: str, events: list[dict]) -> None:
    (root / sub).mkdir(parents=True, exist_ok=True)
    (root / sub / "20260101.jsonl").write_text("".join(json.dumps(e) + "\n" for e in events))


def _grow(src: Path, dst: Path, n: int, skip: frozenset[str] = frozenset()) -> None:
    """``dst`` becomes the lake with its first ``n`` sealed segments, all pulled except ``skip``."""
    seals = _events(src, "manifest")[:n]
    for e in seals:
        if e["name"] not in skip and not (dst / e["name"]).exists():
            (dst / e["name"]).parent.mkdir(parents=True, exist_ok=True)
            shutil.copyfile(src / e["name"], dst / e["name"])
    _put(dst, "manifest", [e for e in seals if e["name"] not in skip])
    upto = seals[-1]["wall_us"]
    _put(dst, "ledger", [e for e in _events(src, "ledger") if e["t"] <= upto])


def verdict(rep) -> tuple:
    d = rep.to_dict()
    seg = {k: d["segments"][k] for k in ("sealed", "bytes", "pruned")}
    issues = sorted(json.dumps(i.as_dict(), sort_keys=True) for i in rep.issues)
    return (
        issues,
        json.dumps([d["streams"], d["runs"], seg, d["issue_counts"]], sort_keys=True),
        rep.exit_code,
    )


def test_every_stage_of_a_growing_lake_gets_the_verdict_of_a_full_replay(full_lake, tmp_path):
    lake, cp = tmp_path / "lake", tmp_path / "cp.bin"
    total = len(_events(full_lake, "manifest"))
    reused = []
    for n in [*range(20, total, 23), total]:
        _grow(full_lake, lake, n)
        rep = verify_lake(lake, checkpoint=cp)
        assert verdict(rep) == verdict(verify_lake(lake)), n
        reused.append(rep.segments["from_checkpoint"])
        assert rep.segments["from_checkpoint"] + rep.segments["replayed"] == n
    assert reused[0] == 0 and reused[-1] > total / 2  # it is not equal because nothing was ever reused
    codes = {i.code for i in rep.issues}
    assert {"TRADE_ID_GAP", "DEPTH_GAP", "SEQ_HOLE", "RUN_NOT_STOPPED_CLEANLY"} <= codes


def test_only_the_newest_days_are_replayed(full_lake, tmp_path, monkeypatch):
    lake, cp = tmp_path / "lake", tmp_path / "cp.bin"
    _grow(full_lake, lake, len(_events(full_lake, "manifest")))
    verify_lake(lake, checkpoint=cp)
    read: list[str] = []

    class Spy(vreport.SegmentReader):
        def __init__(self, path):
            read.append(path.parent.name)
            super().__init__(path)

    monkeypatch.setattr(vreport, "SegmentReader", Spy)
    rep = verify_lake(lake, checkpoint=cp)
    newest = sorted({p.parent.name for p in lake.rglob("*.jsonl.zst")})[-ckpt.SETTLE_DAYS :]
    assert sorted(set(read)) == newest and len(read) == rep.segments["replayed"]
    assert "taken from the checkpoint" in rep.render_text()


def test_a_settled_segment_is_still_hashed(full_lake, tmp_path):
    lake, cp = tmp_path / "lake", tmp_path / "cp.bin"
    _grow(full_lake, lake, len(_events(full_lake, "manifest")))
    verify_lake(lake, checkpoint=cp)
    victim = sorted(lake.rglob("raw/spot/trade/*/*.zst"))[0]
    data = bytearray(victim.read_bytes())
    data[len(data) // 2] ^= 0xFF
    victim.write_bytes(data)
    rep = verify_lake(lake, checkpoint=cp)
    assert rep.exit_code == 1 and [i.stream for i in rep.issues if i.code == "SHA_MISMATCH"] == [
        victim.relative_to(lake).as_posix()
    ]


def test_an_interrupted_pass_resumes_from_its_last_step(full_lake, tmp_path, monkeypatch):
    lake, cp = tmp_path / "lake", tmp_path / "cp.bin"
    _grow(full_lake, lake, len(_events(full_lake, "manifest")))
    monkeypatch.setattr(ckpt, "STEP_DAYS", 3)
    real, saves = ckpt.save, []

    def killed_after_the_second(path, state):
        real(path, state)
        saves.append(len(state.segments))
        if len(saves) == 2:
            raise KeyboardInterrupt

    monkeypatch.setattr(ckpt, "save", killed_after_the_second)
    with pytest.raises(KeyboardInterrupt):
        verify_lake(lake, checkpoint=cp)
    monkeypatch.setattr(ckpt, "save", real)
    rep = verify_lake(lake, checkpoint=cp)
    assert rep.segments["from_checkpoint"] == saves[1] > 0
    assert verdict(rep) == verdict(verify_lake(lake))


def test_a_segment_still_missing_holds_the_checkpoint_back_and_may_arrive_later(full_lake, tmp_path):
    lake, cp = tmp_path / "lake", tmp_path / "cp.bin"
    seals = _events(full_lake, "manifest")
    late = next(
        e["name"]
        for e in seals
        if "/trade/" in e["name"] and e["first"]["t"] > seals[0]["wall_us"] + 4 * 86400e6
    )
    _grow(full_lake, lake, len(seals), skip=frozenset({late}))
    assert verify_lake(lake, checkpoint=cp).exit_code == 1  # its records are missing: that is a failure
    done = ckpt.load(cp).segments
    assert done and max(ckpt.segment_day(n) for n in done) < ckpt.segment_day(late)
    _grow(full_lake, lake, len(seals))
    rep = verify_lake(lake, checkpoint=cp)
    assert rep.segments["from_checkpoint"] == len(done)
    assert verdict(rep) == verdict(verify_lake(lake))


def test_a_segment_older_than_the_checkpoint_starts_the_pass_over(full_lake, tmp_path, monkeypatch):
    lake, cp = tmp_path / "lake", tmp_path / "cp.bin"
    seals = _events(full_lake, "manifest")
    late = next(e["name"] for e in seals if "/trade/" in e["name"])
    monkeypatch.setattr(ckpt, "GAP_PATIENCE_DAYS", -1)  # as if the hole were old enough to be given up
    _grow(full_lake, lake, len(seals), skip=frozenset({late}))
    verify_lake(lake, checkpoint=cp)
    _grow(full_lake, lake, len(seals))
    said: list[str] = []
    rep = verify_lake(lake, checkpoint=cp, log=said.append)
    assert rep.segments["from_checkpoint"] == 0 and any("starting over" in s for s in said)
    assert verdict(rep) == verdict(verify_lake(lake))


@pytest.mark.parametrize("damage", ["torn", "other_code", "other_bytes", "not_a_pickle"])
def test_a_checkpoint_that_does_not_fit_is_ignored(full_lake, tmp_path, monkeypatch, damage):
    lake, cp = tmp_path / "lake", tmp_path / "cp.bin"
    _grow(full_lake, lake, len(_events(full_lake, "manifest")))
    verify_lake(lake, checkpoint=cp)
    if damage == "torn":
        cp.write_bytes(cp.read_bytes()[:-10])
    elif damage == "not_a_pickle":
        cp.write_bytes(b"x")
    elif damage == "other_code":
        monkeypatch.setattr(ckpt, "code_key", lambda: "another version")
    else:
        state = ckpt.load(cp)
        state.segments[next(iter(state.segments))] = "0" * 64
        ckpt.save(cp, state)
    rep = verify_lake(lake, checkpoint=cp)
    assert rep.segments["from_checkpoint"] == 0 and verdict(rep) == verdict(verify_lake(lake))


def test_the_code_key_covers_every_module_the_pass_runs_and_ignores_line_endings(tmp_path):
    base = Path(ckpt.__file__).parent
    not_part_of_the_pass = {"verify/__init__.py", "verify/acks.py"}
    modules = {"verify/" + p.name for p in base.glob("*.py")} - not_part_of_the_pass
    assert modules | {"bridge.py", "envelope.py"} == set(ckpt._SOURCES)
    (tmp_path / "verify").mkdir()
    for rel in ckpt._SOURCES:
        text = (base.parent / rel).read_bytes().replace(b"\r\n", b"\n")
        (tmp_path / rel).write_bytes(text.replace(b"\n", b"\r\n"))
    assert ckpt._digest(tmp_path) == ckpt.code_key()
    (tmp_path / "bridge.py").write_bytes(b"# changed\n")
    assert ckpt._digest(tmp_path) != ckpt.code_key()


def test_settled_before_waits_for_recent_holes_and_damaged_files():
    def name(day: int, seq: int) -> str:
        return "raw/spot/trade/202612%02d/00-%06d.jsonl.zst" % (day, seq)

    names = [name(d, d) for d in range(1, 31)]
    assert ckpt.settled_before(names, set()) == date(2026, 12, 29)
    assert ckpt.settled_before([n for n in names if n != name(20, 20)], set()) == date(2026, 12, 19)
    assert ckpt.settled_before([n for n in names if n != name(5, 5)], set()) == date(2026, 12, 29)
    assert ckpt.settled_before(names, {name(10, 10)}) == date(2026, 12, 10)
    assert ckpt.settled_before([], set()) is None


def test_the_cli_takes_a_checkpoint_and_refuses_it_without_hashes(full_lake, tmp_path, capsys):
    cp = tmp_path / "cp.bin"
    assert main(["verify", "--root", str(full_lake), "--checkpoint", str(cp)]) == 1
    assert cp.exists() and "RESULT: FAIL" in capsys.readouterr().out
    assert main(["verify", "--root", str(full_lake), "--checkpoint", str(cp), "--no-hash"]) == 2
    with pytest.raises(ValueError):
        verify_lake(full_lake, check_hashes=False, checkpoint=cp)
