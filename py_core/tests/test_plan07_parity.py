"""PLAN-07 研究与执行一致性对拍测试（Python 侧单测 + 黄金夹具漂移防护）。"""

from __future__ import annotations

import json
from dataclasses import replace
from pathlib import Path

from py_core.research.parity_harness import (
    PlannedSide,
    PlannerConfig,
    PlannerInputs,
    PlanReason,
    TargetPositionPlanner,
    balance_to_qty_ticks,
    build_plan07_golden_fixture,
    position_consistent,
    run_plan07_parity_replay,
    verify_restart_equivalence,
)

_REPO_ROOT = Path(__file__).resolve().parents[2]
_SPEC_PATH = _REPO_ROOT / "native" / "tests" / "fixtures" / "strategy_spec" / "sma_crossover_btc_1h.spec.toml"
_GOLDEN_PATH = _REPO_ROOT / "native" / "tests" / "fixtures" / "plan07" / "spot_replay_parity.golden.json"


def test_balance_to_qty_ticks_matches_cpp_floor_semantics() -> None:
    assert balance_to_qty_ticks(123_456_789, 8) == 123_456_789
    assert balance_to_qty_ticks(123_456_789, 5) == 123_456
    assert balance_to_qty_ticks(999, 5) == 0
    assert balance_to_qty_ticks(0, 0) == 0
    assert balance_to_qty_ticks(-1, 5) is None
    assert balance_to_qty_ticks(100, 9) is None
    assert balance_to_qty_ticks(100, -1) is None


def test_position_consistent_matches_cpp_overflow_and_tolerance() -> None:
    assert position_consistent(100, 98, 2) is True
    assert position_consistent(100, 97, 2) is False
    assert position_consistent(100, 100, -1) is False
    # int64 overflow fails closed
    assert position_consistent(-(1 << 63), 1, 10) is False
    assert position_consistent((1 << 63) - 1, -1, 10) is False
    assert position_consistent(-(1 << 63) - 1, 0, 10) is False


def test_target_position_planner_all_gates_and_lot_lattice() -> None:
    # Invalid config fails closed
    bad = TargetPositionPlanner(PlannerConfig(target_qty_ticks=100, min_qty_ticks=0, step_size_ticks=10))
    assert bad.plan(PlannerInputs(feed_valid=True, warmup_complete=True, position_consistent=True, order_in_flight_or_unknown=False)).reason is PlanReason.INVALID_CONFIG

    cfg = PlannerConfig(
        target_qty_ticks=1000,
        min_qty_ticks=100,
        step_size_ticks=50,
        max_qty_ticks=400,
        base_reserve_ticks=200,
        cooldown_bars=2,
    )
    planner = TargetPositionPlanner(cfg)

    # Default PlannerInputs is fail-closed
    assert planner.plan(PlannerInputs()).reason is PlanReason.FEED_INVALID
    assert planner.plan(PlannerInputs(feed_valid=True)).reason is PlanReason.WARMUP_INCOMPLETE
    assert planner.plan(PlannerInputs(feed_valid=True, warmup_complete=True)).reason is PlanReason.POSITION_DIVERGED
    assert planner.plan(
        PlannerInputs(feed_valid=True, warmup_complete=True, position_consistent=True)
    ).reason is PlanReason.ORDER_IN_FLIGHT

    ok_base = PlannerInputs(
        target_signal=1.0,
        base_total_ticks=200,
        base_free_ticks=200,
        bar_index=10,
        feed_valid=True,
        warmup_complete=True,
        order_in_flight_or_unknown=False,
        position_consistent=True,
    )
    # Negative balance -> InvalidConfig
    assert planner.plan(replace(ok_base, base_total_ticks=-1)).reason is PlanReason.INVALID_CONFIG

    # Buy capped by max_qty_ticks=400
    buy_intent = planner.plan(ok_base)
    assert buy_intent.has_intent is True
    assert buy_intent.side is PlannedSide.BUY
    assert buy_intent.qty_ticks == 400
    assert buy_intent.reason is PlanReason.INTENT

    # Cooldown suppresses bars 10 and 11, lifts at bar 12
    planner.note_not_executed(10)
    assert planner.plan(replace(ok_base, bar_index=11)).reason is PlanReason.COOLDOWN_ACTIVE
    assert planner.plan(replace(ok_base, bar_index=12)).reason is PlanReason.INTENT

    # Fractional signal + floor + lot lattice
    frac = planner.plan(replace(ok_base, bar_index=12, target_signal=0.33, base_total_ticks=200))
    # desired = floor(1000 * 0.33) = 330 -> lattice(330) = 100 + ((230)//50)*50 = 300
    assert frac.side is PlannedSide.BUY and frac.qty_ticks == 300

    # AtTarget when actual == desired
    at_target = planner.plan(replace(ok_base, bar_index=12, target_signal=1.0, base_total_ticks=1200))
    assert at_target.side is PlannedSide.NONE and at_target.reason is PlanReason.AT_TARGET

    # NaN / negative signal -> desired 0 -> Sell capped by base_free_ticks & max_qty_ticks
    sell = planner.plan(
        replace(ok_base, bar_index=12, target_signal=float("nan"), base_total_ticks=700, base_free_ticks=260)
    )
    # actual = 500, raw sell = min(500, free=260, max=400) = 260 -> lattice(260) = 250
    assert sell.side is PlannedSide.SELL and sell.qty_ticks == 250

    # Dust when diff < min_qty_ticks
    dust = planner.plan(replace(ok_base, bar_index=12, target_signal=0.0, base_total_ticks=250, base_free_ticks=250))
    assert dust.side is PlannedSide.NONE and dust.reason is PlanReason.DUST


def test_checked_in_plan07_golden_fixture_matches_live_python_code() -> None:
    assert _GOLDEN_PATH.exists(), f"missing PLAN-07 golden fixture: {_GOLDEN_PATH}"
    checked_in = json.loads(_GOLDEN_PATH.read_text(encoding="utf-8"))
    regenerated = build_plan07_golden_fixture(_SPEC_PATH)
    assert checked_in == regenerated


def test_restart_equivalence_detects_tampering() -> None:
    _, result = run_plan07_parity_replay(_SPEC_PATH)
    assert verify_restart_equivalence(result) is True

    # Tamper with a post-restart expected qty -> must fail restart equivalence
    tampered_steps = list(result.steps)
    target_idx = result.restart_after_bar + 1
    tampered_steps[target_idx] = replace(
        tampered_steps[target_idx],
        expected_qty_ticks=tampered_steps[target_idx].expected_qty_ticks + 100,
    )
    assert verify_restart_equivalence(replace(result, steps=tuple(tampered_steps))) is False

    # Tamper with a post-restart base_total_ticks -> must fail
    tampered_base = list(result.steps)
    tampered_base[target_idx] = replace(
        tampered_base[target_idx],
        base_total_ticks=tampered_base[target_idx].base_total_ticks + 1,
    )
    assert verify_restart_equivalence(replace(result, steps=tuple(tampered_base))) is False

    # Tamper with final_delta_ticks -> must fail
    tampered_final = dict(result.final_delta_ticks)
    tampered_final["BTC"] += 1
    assert verify_restart_equivalence(replace(result, final_delta_ticks=tampered_final)) is False
