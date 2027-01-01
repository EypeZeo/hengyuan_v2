"""Stage B gates, outcomes and the evaluation tool, on synthetic data only."""

from __future__ import annotations

import csv
import json
import math
import random
from datetime import UTC, datetime, timedelta
from decimal import Decimal
from itertools import pairwise
from pathlib import Path

import pandas as pd
import pytest

from py_core.research.experiments import ExperimentRegistry
from py_core.research.plan04_comparison import ComparisonBar, ExecutionAssumptions
from py_core.research.plan04_risk import DailyNav
from py_core.research.stage_b_evaluation import (
    CANDIDATES,
    Replay,
    candidate_decisions,
    replay_hold,
    replay_targets,
)
from py_core.research.stage_b_gates import (
    GATES,
    Market,
    Settings,
    decide_outcome,
    funding_schedule,
    neighbours,
    parameters,
    permutation_means,
    segment_drawdown,
    shift,
    shift_offsets,
    trial_count,
    warmup_consistent,
)
from py_core.strategies.trend import TrendFollowingStrategy
from py_core.tools import evaluate_stage_b

_START = datetime(2020, 1, 1, tzinfo=UTC)
_STEP = timedelta(hours=4)
_EXECUTION = ExecutionAssumptions(
    price_tick=Decimal("0.01"),
    quantity_step=Decimal("0.00001"),
    min_notional=Decimal(5),
    trade_fee_rate=Decimal("0.001"),
    conversion_fee_rate=Decimal("0.002"),
    slippage_rate=Decimal("0.0005"),
)
_SMALL = Settings(
    resamples=200,
    permutations=20,
    segments=((datetime(2020, 3, 1, tzinfo=UTC), datetime(2020, 5, 1, tzinfo=UTC)),),
    warmup_starts=(datetime(2020, 6, 1, tzinfo=UTC),),
    allocations=tuple(Decimal(percent) / 100 for percent in range(0, 51, 10)),
)


def _prices(count: int, seed: int) -> list[str]:
    rng = random.Random(seed)
    price, prices = 10_000.0, []
    for index in range(count):
        price *= math.exp(rng.gauss(0.0015 if (index // 200) % 2 == 0 else -0.0012, 0.012))
        prices.append(f"{price:.2f}")
    return prices


def _bars(count: int, seed: int = 1) -> tuple[ComparisonBar, ...]:
    closes = _prices(count, seed)
    return tuple(
        ComparisonBar(_START + index * _STEP, Decimal(closes[max(index - 1, 0)]), Decimal(close), Decimal("7.1"))
        for index, close in enumerate(closes)
    )


def _market(count: int = 1200, seed: int = 1) -> Market:
    bars = _bars(count, seed)
    return Market("BTCUSDT", "synthetic", bars, (False,) * count, _EXECUTION)


# ── neighbours and trials ────────────────────────────────────────────────────


def test_each_neighbour_changes_exactly_one_registered_parameter() -> None:
    expected = {
        "C1": {"trend_bars": [63, 105], "max_hold_bars": [95, 158]},
        "C2": {"trend_bars": [126, 210], "max_hold_bars": [95, 158]},
        "C3": {"trend_bars": [126, 210], "max_hold_bars": [95, 158], "buffer": [0.01, 0.03], "vol_target": [0.2, 0.3]},
        "C4": {"trend_bars": [63, 105], "zscore_bars": [32, 53], "max_hold_bars": [14, 23], "entry_z": [-1.25, -1.75]},
    }
    for candidate in CANDIDATES:
        base = parameters(candidate.strategy())
        seen: dict[str, list[float]] = {}
        for name, value, neighbour in neighbours(candidate):
            changed = parameters(neighbour.strategy())
            assert {key for key in base if base[key] != changed[key]} == {name}
            assert changed[name] == value
            assert (neighbour.weighted, neighbour.rebalance_threshold) == (candidate.weighted, candidate.rebalance_threshold)
            seen.setdefault(name, []).append(value)
        assert seen == expected[candidate.name]
    assert trial_count(CANDIDATES, 2) == 56


# ── G6 and G7 ────────────────────────────────────────────────────────────────


def test_a_shift_rotates_the_decisions_and_a_missing_bar_still_makes_none() -> None:
    decisions = tuple(Decimal(value) for value in (1, 2, 3, 4, 5))

    assert shift(decisions, 2, (False,) * 5) == (4, 5, 1, 2, 3)
    assert shift(decisions, 2, (False, False, True, False, False)) == (4, 5, 5, 2, 3)


def test_offsets_keep_the_margin_from_both_ends_and_repeat_with_the_seed() -> None:
    settings = Settings(permutations=500)

    offsets = shift_offsets(1000, settings)

    assert offsets == shift_offsets(1000, settings)
    assert len(offsets) == 500 and min(offsets) >= 180 and max(offsets) <= 820
    with pytest.raises(ValueError, match="too short"):
        shift_offsets(359, settings)


def test_parallel_permutations_equal_serial_ones() -> None:
    market = _market()
    candidate = CANDIDATES[0]
    funding = funding_schedule(market.bars, 1000, 0)
    decisions = candidate_decisions(candidate, market.bars, market.gaps)
    control = replay_hold(market.bars, market.gaps, funding, market.execution, Decimal("0.2"))
    serial = Settings(permutations=8)
    parallel = Settings(permutations=8, workers=2)

    first = permutation_means(market, funding, decisions, None, control, serial)

    assert len(set(first)) > 1
    assert permutation_means(market, funding, decisions, None, control, parallel) == first


def _nav_replay(values: list[str]) -> Replay:
    points = tuple(DailyNav(_START + index * _STEP, Decimal(value)) for index, value in enumerate(values, start=1))
    zero = Decimal(0)
    return Replay(points, points, (), zero, zero, zero, zero, zero, zero, zero, 0)


def test_a_segment_drawdown_starts_from_the_nav_carried_into_it() -> None:
    replay = _nav_replay(["2.0", "1.6", "1.8", "0.9", "3.0"])
    stamp = [point.as_of_utc for point in replay.close_nav]

    assert segment_drawdown(replay, stamp[0], stamp[2]) == Decimal("0.2")
    assert segment_drawdown(replay, stamp[2], stamp[4]) == Decimal("0.5")
    with pytest.raises(ValueError, match="no data"):
        segment_drawdown(replay, stamp[4], stamp[4] + _STEP)


# ── G8 ───────────────────────────────────────────────────────────────────────


def _frame(count: int) -> pd.DataFrame:
    return pd.DataFrame({"close": [float(value) for value in _prices(count, 3)]}, index=pd.date_range(_START, periods=count, freq="4h"))


class _DependsOnStart(TrendFollowingStrategy):
    def generate_signals(self, df: pd.DataFrame) -> pd.Series:
        close = df["close"]
        return (close > close.expanding().mean()).astype(float)


def test_warm_up_length_must_not_change_the_signal_once_flat() -> None:
    frame = _frame(1500)
    for candidate in CANDIDATES:
        assert warmup_consistent(candidate.strategy, frame, _SMALL), candidate.name
    assert not warmup_consistent(lambda: _DependsOnStart(trend_bars=84), frame, _SMALL)
    with pytest.raises(ValueError, match="not enough history"):
        warmup_consistent(CANDIDATES[0].strategy, frame, Settings(warmup_starts=(_START + 10 * _STEP,)))


# ── G9 funding and the outcomes ──────────────────────────────────────────────


def test_the_initial_sum_comes_first_and_deposits_at_each_new_month() -> None:
    bars = _bars(400)

    schedule = funding_schedule(bars, 1000, 200)

    assert [(item.open_time_utc.month, item.amount_cny) for item in schedule] == [(1, 1000), (2, 200), (3, 200)]
    assert all(item.open_time_utc.hour == 0 and item.open_time_utc.day == 1 for item in schedule)
    assert len(funding_schedule(bars, 1000, 0)) == 1


def _results(**failures: dict[str, tuple[str, ...]]) -> dict:
    results = {}
    for name in ("C1", "C2", "C3", "C4"):
        given = failures.get(name, {"failed": ("G2", "G4"), "lower": 0.001})
        results[name] = {
            symbol: {"gates": {gate: gate not in given["failed"] for gate in GATES}, "lower_bound": given["lower"]}
            for symbol in ("BTCUSDT", "ETHUSDT")
        }
    return results


def test_the_largest_worst_lower_bound_is_selected_and_ties_follow_the_registered_order() -> None:
    results = _results(C2={"failed": (), "lower": 0.002}, C3={"failed": (), "lower": 0.003}, C4={"failed": (), "lower": 0.003})

    assert decide_outcome(results)["candidate"] == "C4"
    results["C4"]["ETHUSDT"]["lower_bound"] = 0.001
    assert decide_outcome(results)["candidate"] == "C3"


def test_one_missed_gate_other_than_g1_allows_one_revision_and_anything_else_stops() -> None:
    assert decide_outcome(_results())["outcome"] == "stop"
    assert decide_outcome(_results(C1={"failed": ("G7",), "lower": 0.001}))["outcome"] == "revise_once"
    assert decide_outcome(_results(C1={"failed": ("G1",), "lower": 0.001}))["outcome"] == "stop"
    # A gate missed on one symbol only still counts as missed.
    results = _results(C1={"failed": (), "lower": 0.001})
    results["C1"]["ETHUSDT"]["gates"]["G3"] = False
    assert decide_outcome(results)["failed_gates"]["C1"] == ["G3"]


# ── the tool ─────────────────────────────────────────────────────────────────


def _write_inputs(directory: Path, count: int) -> None:
    directory.mkdir()
    end = _START + count * _STEP
    with (directory / "quote-rates.csv").open("w", encoding="utf-8", newline="") as handle:
        writer = csv.writer(handle)
        writer.writerow(("observed_at_utc", "available_at_utc", "quote_cny_rate"))
        day = _START
        while day < end:
            writer.writerow((day, day, "7.1"))
            day += timedelta(days=1)
    for seed, symbol in enumerate(evaluate_stage_b.SYMBOLS):
        bars = _bars(count, seed)
        with (directory / f"{symbol}-dev-bars.csv").open("w", encoding="utf-8", newline="") as handle:
            writer = csv.writer(handle)
            writer.writerow(("open_time_utc", "close_time_utc", "open_price", "close_price"))
            writer.writerows((bar.open_time_utc, bar.open_time_utc + _STEP, bar.open_price, bar.close_price) for bar in bars)
        (directory / f"{symbol}-flags.csv").write_text(
            f"open_time_utc,gap,short_minutes\n{bars[500].open_time_utc},1,\n{bars[600].open_time_utc},0,120\n", encoding="utf-8"
        )
        execution = {name: str(getattr(_EXECUTION, name)) for name in _EXECUTION.__dataclass_fields__}
        (directory / f"{symbol}.json").write_text(json.dumps({
            "symbol": symbol, "data_version": f"synthetic-{symbol}", "start_utc": _START.isoformat(), "end_utc": end.isoformat(),
            "bars_csv": f"{symbol}-dev-bars.csv", "quote_rates_csv": "quote-rates.csv", "max_rate_age_hours": 168,
            "execution": execution,
        }), encoding="utf-8")


def _check_gates_against_the_numbers(result: dict) -> None:
    """Each gate recomputed from the reported figures with the registered thresholds."""
    gates, base, control = result["gates"], result["base"], result["control"]
    assert gates["G2"] == (result["lower_bound"] > 0 and result["stress_lower_bound"] > 0)
    assert gates["G3"] == (base["max_drawdown"] - control["max_drawdown"] <= 0.05 + 1e-12)
    assert gates["G4"] == (result["psr"] >= 0.95 and result["dsr"] >= 0.95)
    positive = sum(entry["mean_daily_difference"] > 0 for entry in result["neighbours"])
    assert gates["G5"] == (positive >= {4: 4, 8: 7}[len(result["neighbours"])])
    assert gates["G6"] == (result["mean_daily_difference"] > result["permutation_95th"])
    assert gates["G7"] == all(entry["candidate"] - entry["control"] <= 0.10 + 1e-12 for entry in result["segments"])
    assert gates["G9"] == all(entry["difference_cny"] > 0 for entry in result["deposits"])
    assert result["lower_bound"] < result["mean_daily_difference"]
    assert result["stress"]["trade_fees_cny"] > base["trade_fees_cny"]
    assert abs(base["mean_exposure"] - control["mean_exposure"]) <= 0.06
    assert result["deposits"][0]["candidate_all_in_pnl_cny"] == base["all_in_pnl_cny"]
    assert result["deposits"][0]["control_all_in_pnl_cny"] == control["all_in_pnl_cny"]


def test_the_tool_reports_every_gate_and_registers_every_trial(tmp_path: Path) -> None:
    _write_inputs(tmp_path / "inputs", 1500)

    report = evaluate_stage_b.run(tmp_path / "inputs", tmp_path / "results", settings=_SMALL, code_version="a" * 40)

    assert report["n_trials"] == 56
    assert report["outcome"] in {"select", "revise_once", "stop"}
    for candidate in CANDIDATES:
        for symbol in evaluate_stage_b.SYMBOLS:
            result = report["results"][candidate.name][symbol]
            assert set(result["gates"]) == set(GATES)
            assert result["n_trials"] == 56
            assert len(result["neighbours"]) == len(neighbours(candidate))
            assert [entry["monthly_cny"] for entry in result["deposits"]] == [0, 200, 500]
            _check_gates_against_the_numbers(result)
            # Costs can change when C3 rebalances, so only the in-and-out candidates must end lower under stress.
            if candidate.rebalance_threshold is None:
                assert result["stress"]["terminal_cny"] < result["base"]["terminal_cny"]
    registry = ExperimentRegistry(tmp_path / "results" / "experiments.jsonl")
    assert len(registry.all_records()) == 56
    assert all(a.trial_id != b.trial_id for a, b in pairwise(registry.all_records()))
    assert json.loads((tmp_path / "results" / "report.json").read_text(encoding="utf-8"))["code_version"] == "a" * 40
    with pytest.raises(FileExistsError):
        evaluate_stage_b.run(tmp_path / "inputs", tmp_path / "results", settings=_SMALL, code_version="a" * 40)


def test_a_flagged_bar_becomes_a_gap_and_a_short_bar_does_not(tmp_path: Path) -> None:
    _write_inputs(tmp_path / "inputs", 700)

    market = evaluate_stage_b.load_market(tmp_path / "inputs", "BTCUSDT")

    assert [index for index, gap in enumerate(market.gaps) if gap] == [500]
    held = replay_targets(
        market.bars, market.gaps, funding_schedule(market.bars, 1000, 0), market.execution, (Decimal("0.5"),) * 700
    )
    assert held.fills[0].open_time_utc == market.bars[1].open_time_utc
