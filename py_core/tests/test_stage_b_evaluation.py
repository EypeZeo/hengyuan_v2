"""Stage B evaluator, candidate C3 and the exposure-matched control, on synthetic data only."""

from __future__ import annotations

import math
import random
from datetime import UTC, datetime, timedelta
from decimal import Decimal
from itertools import pairwise

import numpy as np
import pandas as pd
import pytest

from py_core.research.plan04_comparison import (
    CashContribution,
    ComparisonBar,
    ExecutionAssumptions,
    compare_cash_flows,
)
from py_core.research.stage_b_evaluation import (
    CANDIDATES,
    CONTROL_ALLOCATIONS,
    candidate_decisions,
    control_grid,
    daily_differences,
    decide,
    match_control,
    replay_hold,
    replay_targets,
    stressed,
)
from py_core.strategies.base import check_signal_prefixes
from py_core.strategies.buffered_trend import BufferedTrendStrategy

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


def _bars(closes: list[float], opens: list[float] | None = None) -> tuple[ComparisonBar, ...]:
    opens = opens or [closes[0], *closes[:-1]]
    return tuple(
        ComparisonBar(_START + index * _STEP, Decimal(f"{o:.2f}"), Decimal(f"{c:.2f}"), Decimal("7.1"))
        for index, (o, c) in enumerate(zip(opens, closes, strict=True))
    )


def _walk(count: int, seed: int, volatility: float = 0.012) -> list[float]:
    rng = random.Random(seed)
    price, prices = 10_000.0, []
    for index in range(count):
        price *= math.exp(rng.gauss(0.0015 if (index // 200) % 2 == 0 else -0.0012, volatility))
        prices.append(price)
    return prices


def _funding(bars: tuple[ComparisonBar, ...], monthly: int = 0) -> tuple[CashContribution, ...]:
    later = [
        CashContribution(bar.open_time_utc, Decimal(monthly))
        for before, bar in pairwise(bars)
        if monthly and before.open_time_utc.month != bar.open_time_utc.month
    ]
    return (CashContribution(bars[0].open_time_utc, Decimal(1000)), *later)


def _no_gaps(bars: tuple[ComparisonBar, ...]) -> tuple[bool, ...]:
    return (False,) * len(bars)


def _candidate(name: str):
    return next(candidate for candidate in CANDIDATES if candidate.name == name)


# ── agreement with the PLAN-04 engine ────────────────────────────────────────


@pytest.mark.parametrize("seed", [1, 2, 3])
@pytest.mark.parametrize(("name", "plan04_trial"), [("C1", "trend_14d"), ("C2", "trend_28d")])
def test_without_gaps_a_yes_no_candidate_trades_exactly_as_in_plan04(seed: int, name: str, plan04_trial: str) -> None:
    bars = _bars(_walk(900, seed))
    funding = _funding(bars, monthly=200)
    plan04 = compare_cash_flows(bars, funding, _EXECUTION, include_allocation_reference=True)
    trials = {outcome.name: outcome for outcome in plan04.outcomes}
    candidate = _candidate(name)

    replay = replay_targets(bars, _no_gaps(bars), funding, _EXECUTION, candidate_decisions(candidate, bars, _no_gaps(bars)))

    expected = trials[plan04_trial]
    assert len(expected.fills) >= 4
    assert replay.fills == expected.fills
    assert replay.terminal_cny == expected.terminal_cny
    assert replay.max_drawdown == expected.max_drawdown
    assert replay.mean_base_exposure == expected.mean_base_exposure
    assert replay.all_in_pnl_cny == expected.all_in_pnl_cny

    held = replay_hold(bars, _no_gaps(bars), funding, _EXECUTION, Decimal("0.5"))
    assert held.fills == trials["buy_hold_allocated"].fills
    assert held.mean_base_exposure == trials["buy_hold_allocated"].mean_base_exposure


# ── missing bars ─────────────────────────────────────────────────────────────


def test_a_missing_bar_makes_no_decision() -> None:
    assert decide([0.0, 0.5, 0.0, 0.0], [False, True, False, False]) == (0, 0, 0, 0)
    assert decide([0.5, 0.0, 0.0], [False, True, False]) == (Decimal("0.5"), Decimal("0.5"), 0)
    assert decide([float("nan"), 0.5], [False, False]) == (0, Decimal("0.5"))


def test_nothing_is_filled_on_a_missing_bar_and_the_order_waits_for_the_next_open() -> None:
    bars = _bars([100.0] * 6)
    gaps = (False, False, True, False, False, False)
    decisions = decide([0.0, 0.5, 0.0, 0.5, 0.0, 0.0], gaps)

    replay = replay_targets(bars, gaps, _funding(bars), _EXECUTION, decisions)

    assert [(fill.side, fill.open_time_utc) for fill in replay.fills] == [
        ("buy", bars[3].open_time_utc),
        ("sell", bars[5].open_time_utc),
    ]


def test_the_control_waits_for_an_open_that_is_not_missing() -> None:
    bars = _bars([100.0] * 4)
    gaps = (True, True, False, False)

    replay = replay_hold(bars, gaps, _funding(bars), _EXECUTION, Decimal("0.2"))

    assert [fill.open_time_utc for fill in replay.fills] == [bars[2].open_time_utc]


# ── reducing towards a target ────────────────────────────────────────────────


def _rising() -> tuple[ComparisonBar, ...]:
    return _bars([100.0, 100.0, 150.0, 200.0, 200.0, 100.0, 100.0])


def test_a_holding_ten_points_over_its_target_is_reduced_and_never_added_to() -> None:
    bars = _rising()
    # Target 40% throughout, then 50% at the low: the holding grows to about 57% and is cut back; it is not topped up.
    decisions = tuple(Decimal(value) for value in ("0.4", "0.4", "0.4", "0.4", "0.4", "0.5", "0.5"))

    replay = replay_targets(
        bars, _no_gaps(bars), _funding(bars), _EXECUTION, decisions, rebalance_threshold=Decimal("0.10")
    )

    assert [fill.side for fill in replay.fills] == ["buy", "sell"]
    sell = replay.fills[1]
    assert sell.open_time_utc == bars[4].open_time_utc
    assert sell.quantity < replay.fills[0].quantity


def test_without_a_threshold_the_holding_is_left_alone() -> None:
    bars = _rising()
    decisions = (Decimal("0.4"),) * len(bars)

    replay = replay_targets(bars, _no_gaps(bars), _funding(bars), _EXECUTION, decisions)

    assert [fill.side for fill in replay.fills] == ["buy"]


# ── candidate C3 ─────────────────────────────────────────────────────────────


def _frame(closes: list[float]) -> pd.DataFrame:
    return pd.DataFrame({"close": closes}, index=pd.date_range(_START, periods=len(closes), freq="4h"))


def _small_c3(**overrides: float) -> BufferedTrendStrategy:
    settings = {"trend_bars": 2, "max_hold_bars": 3, "vol_short_bars": 2, "vol_long_bars": 2, "vol_floor": 5.0}
    return BufferedTrendStrategy(**{**settings, **overrides})


def test_c3_keeps_its_state_inside_the_band_and_waits_for_an_exit_after_the_holding_limit() -> None:
    # Two-bar returns after the warm-up. The +1% while waiting is inside the band and must not end the wait.
    two_bar = [0.03, 0.01, -0.01, -0.03, 0.03, 0.03, 0.03, 0.03, 0.01, 0.03, -0.03, 0.03]
    closes = [100.0, 100.0]
    for change in two_bar:
        closes.append(closes[-2] * (1 + change))

    signal = _small_c3().generate_signals(_frame(closes))

    held = [value > 0 for value in signal.iloc[2:]]
    assert signal.iloc[:2].isna().all()
    assert held == [True, True, True, False, True, True, True, False, False, False, False, True]


def test_c3_weight_is_the_volatility_target_over_the_larger_volatility_with_a_floor_and_a_cap() -> None:
    closes = _walk(600, seed=7, volatility=0.04)
    frame = _frame(closes)
    returns = np.diff(closes) / closes[:-1]

    signal = BufferedTrendStrategy().generate_signals(frame)

    assert signal.iloc[:168].isna().all()
    held = [i for i in range(168, 600) if signal.iloc[i] > 0]
    assert held
    for i in held:
        sigma = max(
            math.sqrt(2190) * np.std(returns[i - 42 : i], ddof=1),
            math.sqrt(2190) * np.std(returns[i - 168 : i], ddof=1),
            0.30,
        )
        assert signal.iloc[i] == pytest.approx(min(0.50, 0.25 / sigma), rel=1e-9)
    assert max(signal.iloc[held]) < 0.5

    quiet = BufferedTrendStrategy().generate_signals(_frame([100.0 * 1.0003**i for i in range(400)]))
    assert quiet.max() == 0.5


def test_c3_uses_no_later_bar() -> None:
    _, positions = check_signal_prefixes(BufferedTrendStrategy(), _frame(_walk(700, seed=11)), points=40)

    assert len(positions) == 40


@pytest.mark.parametrize("candidate", CANDIDATES, ids=lambda candidate: candidate.name)
def test_every_candidate_yields_targets_within_its_allocation(candidate) -> None:
    bars = _bars(_walk(1500, seed=5))

    decisions = candidate_decisions(candidate, bars, _no_gaps(bars))

    assert len(decisions) == len(bars)
    assert 0 < max(decisions) <= Decimal("0.5")
    assert min(decisions) == 0


def test_the_registered_parameters() -> None:
    c1, c2, c3, c4 = (candidate.strategy() for candidate in CANDIDATES)

    assert (c1.trend_bars, c1.max_hold_bars, c2.trend_bars, c2.max_hold_bars) == (84, 126, 168, 126)
    assert (c3.trend_bars, c3.max_hold_bars, c3.buffer, c3.vol_target, c3.vol_floor, c3.max_weight) == (
        168, 126, 0.02, 0.25, 0.30, 0.50,
    )
    assert (c3.vol_short_bars, c3.vol_long_bars) == (42, 168)
    assert (c4.trend_bars, c4.zscore_bars, c4.entry_z, c4.max_hold_bars) == (84, 42, -1.5, 18)
    assert [candidate.rebalance_threshold for candidate in CANDIDATES] == [None, None, Decimal("0.10"), None]


# ── control and comparison ───────────────────────────────────────────────────


def test_the_control_grid_runs_from_nothing_to_half_of_each_deposit() -> None:
    assert (CONTROL_ALLOCATIONS[0], CONTROL_ALLOCATIONS[1], CONTROL_ALLOCATIONS[-1]) == (0, Decimal("0.01"), Decimal("0.5"))
    assert len(CONTROL_ALLOCATIONS) == 51
    bars = _bars(_walk(300, seed=9))
    grid = control_grid(bars, _no_gaps(bars), _funding(bars), _EXECUTION, CONTROL_ALLOCATIONS[::10])

    exposures = [exposure for _, exposure in grid]
    assert exposures[0] == 0
    assert exposures == sorted(exposures)
    assert match_control(grid, exposures[3] + Decimal("0.001")) == grid[3][0]


def test_a_tie_in_exposure_takes_the_smaller_allocation() -> None:
    grid = ((Decimal("0.2"), Decimal("0.3")), (Decimal("0.1"), Decimal("0.1")))

    assert match_control(grid, Decimal("0.2")) == Decimal("0.1")


def test_daily_differences_are_zero_against_itself_and_need_the_same_days() -> None:
    bars = _bars(_walk(60, seed=4))
    held = replay_hold(bars, _no_gaps(bars), _funding(bars), _EXECUTION, Decimal("0.3"))

    differences = daily_differences(held, held)

    assert len(differences) == len(held.daily_nav) - 1
    assert set(differences) == {0.0}
    shorter = replay_hold(bars[:30], _no_gaps(bars[:30]), _funding(bars[:30]), _EXECUTION, Decimal("0.3"))
    with pytest.raises(ValueError, match="same"):
        daily_differences(held, shorter)


def test_stress_costs_raise_only_fee_and_slippage() -> None:
    harsher = stressed(_EXECUTION)

    assert (harsher.trade_fee_rate, harsher.slippage_rate) == (Decimal("0.002"), Decimal("0.0015"))
    assert harsher.conversion_fee_rate == _EXECUTION.conversion_fee_rate


def test_a_fixed_monthly_cost_is_refused() -> None:
    from dataclasses import replace

    bars = _bars([100.0] * 3)
    with pytest.raises(ValueError, match="listed apart"):
        replay_hold(bars, _no_gaps(bars), _funding(bars), replace(_EXECUTION, strategy_monthly_cost_cny=Decimal(30)), Decimal("0.5"))
