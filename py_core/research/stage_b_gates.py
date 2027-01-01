"""The nine development-segment gates and the three outcomes (docs/STAGE_B_PREREGISTRATION.md §6-§8).

The registered constants are the defaults of ``Settings``; tests shrink them, the evaluation tool does not. The readings of the
preregistration used here are listed in docs/STAGE_B_EVALUATION_NOTES.md.
"""

from __future__ import annotations

import math
import random
from collections.abc import Callable, Mapping, Sequence
from concurrent.futures import ProcessPoolExecutor
from dataclasses import dataclass, field
from datetime import UTC, datetime
from decimal import ROUND_HALF_UP, Decimal
from functools import partial
from itertools import pairwise
from statistics import NormalDist
from typing import Any

import numpy as np
import pandas as pd

from py_core.research.paired_bootstrap import compare_paired_mean
from py_core.research.plan04_comparison import (
    CashContribution,
    ComparisonBar,
    ExecutionAssumptions,
)
from py_core.research.stage_b_evaluation import (
    ALLOCATION,
    CANDIDATES,
    CONTROL_ALLOCATIONS,
    Candidate,
    Replay,
    candidate_decisions,
    control_grid,
    daily_differences,
    match_control,
    replay_hold,
    replay_targets,
    stressed,
)
from py_core.strategies.base import Strategy, check_signal_prefixes
from py_core.strategies.buffered_trend import BufferedTrendStrategy
from py_core.strategies.pullback import PullbackStrategy
from py_core.strategies.trend import TrendFollowingStrategy
from py_core.validation.deflated_sharpe import compute_deflated_sharpe_ratio

FAMILY_ID = "STAGE-B-R1"
GATES = ("G1", "G2", "G3", "G4", "G5", "G6", "G7", "G8", "G9")
# §7: a tie between passing candidates goes to the first of these.
TIE_ORDER = ("C1", "C2", "C4", "C3")
_ONE = Decimal(1)
_ZERO = Decimal(0)


def _utc(year: int, month: int = 1, day: int = 1) -> datetime:
    return datetime(year, month, day, tzinfo=UTC)


@dataclass(frozen=True, slots=True)
class Settings:
    seed: int = 20270101
    resamples: int = 5000
    block_days: int = 20
    report_block_days: tuple[int, ...] = (10, 40)
    # One-sided 98.75%: 0.05 shared by the four candidates.
    alpha: float = 0.0125
    permutations: int = 1000
    # 30 days of 4-hour bars.
    min_shift_bars: int = 180
    segments: tuple[tuple[datetime, datetime], ...] = (
        (_utc(2018), _utc(2019)),
        (_utc(2020, 3), _utc(2020, 5)),
        (_utc(2021, 5), _utc(2021, 8)),
        (_utc(2022), _utc(2023)),
    )
    warmup_starts: tuple[datetime, ...] = tuple(_utc(year) for year in range(2018, 2024))
    warmup_multiples: tuple[int, ...] = (1, 2, 4)
    deposits_cny: tuple[int, ...] = (0, 200, 500)
    initial_cny: int = 1000
    allocations: tuple[Decimal, ...] = field(default=CONTROL_ALLOCATIONS)
    workers: int = 1


@dataclass(frozen=True, slots=True)
class Market:
    symbol: str
    data_version: str
    bars: tuple[ComparisonBar, ...]
    gaps: tuple[bool, ...]
    execution: ExecutionAssumptions


# ── candidates and neighbours ────────────────────────────────────────────────


def parameters(strategy: Strategy) -> dict[str, float]:
    """The numeric parameters G5 perturbs (N7)."""
    if isinstance(strategy, TrendFollowingStrategy):
        return {"trend_bars": strategy.trend_bars, "max_hold_bars": strategy.max_hold_bars}
    if isinstance(strategy, BufferedTrendStrategy):
        return {
            "trend_bars": strategy.trend_bars,
            "max_hold_bars": strategy.max_hold_bars,
            "buffer": strategy.buffer,
            "vol_target": strategy.vol_target,
        }
    if isinstance(strategy, PullbackStrategy):
        return {
            "trend_bars": strategy.trend_bars,
            "zscore_bars": strategy.zscore_bars,
            "max_hold_bars": strategy.max_hold_bars,
            "entry_z": strategy.entry_z,
        }
    raise TypeError(f"no registered parameters for {type(strategy).__name__}")


_FIXED_NEIGHBOURS = {"entry_z": (-1.25, -1.75), "buffer": (0.01, 0.03), "vol_target": (0.20, 0.30)}


def _scaled(bars: float, factor: str) -> int:
    return int((Decimal(int(bars)) * Decimal(factor)).quantize(_ONE, rounding=ROUND_HALF_UP))


def neighbours(candidate: Candidate) -> tuple[tuple[str, float, Candidate], ...]:
    """Every registered neighbour: one parameter changed at a time. They are never eligible for selection."""
    base = candidate.strategy()
    result = []
    for name, value in parameters(base).items():
        changes = _FIXED_NEIGHBOURS.get(name) or (_scaled(value, "0.75"), _scaled(value, "1.25"))
        for change in changes:
            settings = {**parameters(base), name: change}
            factory: Callable[[], Strategy] = partial(type(base), **settings)
            result.append(
                (name, change, Candidate(f"{candidate.name}:{name}={change}", factory, candidate.weighted, candidate.rebalance_threshold))
            )
    return tuple(result)


def trial_count(candidates: Sequence[Candidate], symbols: int) -> int:
    """Every configuration of the family on every symbol is one attempt (N10)."""
    return symbols * sum(1 + len(neighbours(candidate)) for candidate in candidates)


# ── statistics ───────────────────────────────────────────────────────────────


def bootstrap(differences: Sequence[float], block_days: int, settings: Settings) -> tuple[float, float]:
    """Mean daily difference and its one-sided lower bound; the same seed for every comparison."""
    values = np.asarray(differences, dtype=np.float64)
    interval = compare_paired_mean(
        np.column_stack([np.zeros_like(values), values]),
        block_length=block_days,
        n_resamples=settings.resamples,
        rng=np.random.default_rng(settings.seed),
        alpha=settings.alpha,
    )
    return interval.mean_difference, interval.one_sided_lower


def sharpe_probabilities(differences: Sequence[float], n_trials: int) -> tuple[float, float]:
    """PSR against zero and the deflated ratio; both 0 for a series that never differs."""
    if len(set(differences)) < 2:
        return 0.0, 0.0
    result = compute_deflated_sharpe_ratio(list(differences), n_trials=n_trials)
    return NormalDist().cdf(result.sharpe_ratio / result.sharpe_ratio_std_error), result.deflated_sharpe_ratio


def segment_drawdown(replay: Replay, start: datetime, end: datetime) -> Decimal:
    """Largest fall of close NAV from its peak within (start, end], the peak starting from the NAV carried into the range."""
    before = [point.nav for point in replay.close_nav if point.as_of_utc <= start]
    inside = [point.nav for point in replay.close_nav if start < point.as_of_utc <= end]
    if not inside:
        raise ValueError(f"no data between {start.date()} and {end.date()}")
    peak = before[-1] if before else _ONE
    worst = _ZERO
    for nav in inside:
        peak = max(peak, nav)
        worst = max(worst, (peak - nav) / peak)
    return worst


def shift(decisions: Sequence[Decimal], offset: int, gaps: Sequence[bool]) -> tuple[Decimal, ...]:
    """Rotate the decisions against the prices; a missing bar still makes no decision."""
    rotated = [*decisions[-offset:], *decisions[:-offset]]
    for index, gap in enumerate(gaps):
        if gap:
            rotated[index] = rotated[index - 1] if index else _ZERO
    return tuple(rotated)


def shift_offsets(bar_count: int, settings: Settings) -> tuple[int, ...]:
    low, high = settings.min_shift_bars, bar_count - settings.min_shift_bars
    if low > high:
        raise ValueError("the series is too short to shift by the required margin from both ends")
    rng = random.Random(settings.seed)
    return tuple(rng.randint(low, high) for _ in range(settings.permutations))


# Set once per worker process so that each task only sends an offset.
_SHIFT_STATE: tuple = ()


def _shift_init(*state: object) -> None:
    global _SHIFT_STATE
    _SHIFT_STATE = state


def _shifted_mean(offset: int) -> float:
    market, funding, decisions, threshold, control = _SHIFT_STATE
    replay = replay_targets(
        market.bars, market.gaps, funding, market.execution, shift(decisions, offset, market.gaps), rebalance_threshold=threshold
    )
    return float(np.mean(daily_differences(replay, control)))


def permutation_means(
    market: Market,
    funding: Sequence[CashContribution],
    decisions: Sequence[Decimal],
    threshold: Decimal | None,
    control: Replay,
    settings: Settings,
) -> tuple[float, ...]:
    offsets = shift_offsets(len(market.bars), settings)
    state = (market, tuple(funding), tuple(decisions), threshold, control)
    if settings.workers <= 1:
        _shift_init(*state)
        return tuple(_shifted_mean(offset) for offset in offsets)
    with ProcessPoolExecutor(max_workers=settings.workers, initializer=_shift_init, initargs=state) as pool:
        return tuple(pool.map(_shifted_mean, offsets, chunksize=10))


def warmup_consistent(strategy: Callable[[], Strategy], frame: pd.DataFrame, settings: Settings) -> bool:
    """G8: from one start, more history must not change the signal once every version has warmed up and is flat (N11)."""
    lookback = int(max(value for name, value in parameters(strategy()).items() if name.endswith("_bars") and name != "max_hold_bars"))
    for start_time in settings.warmup_starts:
        start = int(frame.index.searchsorted(start_time))
        if start - max(settings.warmup_multiples) * lookback < 0 or start >= len(frame):
            raise ValueError(f"not enough history around {start_time.date()} for the warm-up check")
        versions = [
            check_signal_prefixes(strategy(), frame.iloc[start - multiple * lookback :], points=1)[0].to_numpy()[multiple * lookback :]
            for multiple in settings.warmup_multiples
        ]
        flat = np.logical_and.reduce([version == 0 for version in versions])
        if not flat.any():
            return False
        first = int(np.argmax(flat))
        reference = np.nan_to_num(versions[-1][first:])
        for version in versions[:-1]:
            if not np.all(np.isclose(np.nan_to_num(version[first:]), reference, rtol=1e-9, atol=1e-12)):
                return False
    return True


# ── evaluation ───────────────────────────────────────────────────────────────


def funding_schedule(bars: Sequence[ComparisonBar], initial: int, monthly: int) -> tuple[CashContribution, ...]:
    """The initial sum at the first open, then the deposit at the first open of every later month."""
    later = tuple(
        CashContribution(current.open_time_utc, Decimal(monthly))
        for previous, current in pairwise(bars)
        if monthly and previous.open_time_utc.month != current.open_time_utc.month
    )
    return (CashContribution(bars[0].open_time_utc, Decimal(initial)), *later)


class _Symbol:
    """One market with its control grid, which does not depend on any candidate."""

    def __init__(self, market: Market, settings: Settings) -> None:
        self.market = market
        self.settings = settings
        self.funding = {monthly: funding_schedule(market.bars, settings.initial_cny, monthly) for monthly in settings.deposits_cny}
        self.frame = pd.DataFrame(
            {"close": [float(bar.close_price) for bar in market.bars]},
            index=pd.DatetimeIndex([bar.open_time_utc for bar in market.bars]),
        )
        self.grid = control_grid(market.bars, market.gaps, self.funding[0], market.execution, settings.allocations)
        self._controls: dict[tuple[Decimal, int, bool], Replay] = {}

    def control(self, allocation: Decimal, monthly: int = 0, *, stress: bool = False) -> Replay:
        key = (allocation, monthly, stress)
        if key not in self._controls:
            execution = stressed(self.market.execution) if stress else self.market.execution
            self._controls[key] = replay_hold(
                self.market.bars, self.market.gaps, self.funding[monthly], execution, allocation
            )
        return self._controls[key]

    def run(
        self, candidate: Candidate, decisions: Sequence[Decimal], monthly: int = 0, *, stress: bool = False
    ) -> Replay:
        execution = stressed(self.market.execution) if stress else self.market.execution
        return replay_targets(
            self.market.bars, self.market.gaps, self.funding[monthly], execution, decisions,
            rebalance_threshold=candidate.rebalance_threshold,
        )


def _summary(replay: Replay) -> dict[str, Any]:
    return {
        "terminal_cny": float(replay.terminal_cny),
        "all_in_pnl_cny": float(replay.all_in_pnl_cny),
        "max_drawdown": float(replay.max_drawdown),
        "mean_exposure": float(replay.mean_base_exposure),
        "fills": len(replay.fills),
        "rejected_orders": replay.rejected_orders,
        "trade_fees_cny": float(replay.trade_fees_cny),
    }


def evaluate_candidate(context: _Symbol, candidate: Candidate, n_trials: int) -> dict[str, Any]:
    """Every gate of one candidate on one symbol."""
    settings, market = context.settings, context.market
    decisions = candidate_decisions(candidate, market.bars, market.gaps)  # raises unless prefix_differential passes (G1)
    base = context.run(candidate, decisions)
    allocation = match_control(context.grid, base.mean_base_exposure)
    control = context.control(allocation)
    differences = daily_differences(base, control)
    mean, lower = bootstrap(differences, settings.block_days, settings)

    stress = context.run(candidate, decisions, stress=True)
    stress_mean, stress_lower = bootstrap(
        daily_differences(stress, context.control(allocation, stress=True)), settings.block_days, settings
    )
    psr, dsr = sharpe_probabilities(differences, n_trials)

    neighbour_results: list[dict[str, Any]] = []
    for name, value, neighbour in neighbours(candidate):
        replay = context.run(neighbour, candidate_decisions(neighbour, market.bars, market.gaps))
        matched = match_control(context.grid, replay.mean_base_exposure)
        neighbour_results.append({
            "parameter": name,
            "value": value,
            "control_allocation": float(matched),
            "mean_daily_difference": float(np.mean(daily_differences(replay, context.control(matched)))),
            "fills": len(replay.fills),
        })
    positive = sum(result["mean_daily_difference"] > 0 for result in neighbour_results)

    shifted = permutation_means(
        market, context.funding[0], decisions, candidate.rebalance_threshold, control, settings
    )
    percentile = float(np.quantile(shifted, 0.95))

    segments: list[dict[str, Any]] = [
        {
            "start": start.date().isoformat(),
            "end": end.date().isoformat(),
            "candidate": float(segment_drawdown(base, start, end)),
            "control": float(segment_drawdown(control, start, end)),
        }
        for start, end in settings.segments
    ]

    deposits: list[dict[str, Any]] = []
    for monthly in settings.deposits_cny:
        replay = base if monthly == 0 else context.run(candidate, decisions, monthly)
        held = context.control(allocation, monthly)
        deposits.append({
            "monthly_cny": monthly,
            "candidate_all_in_pnl_cny": float(replay.all_in_pnl_cny),
            "control_all_in_pnl_cny": float(held.all_in_pnl_cny),
            "difference_cny": float(replay.all_in_pnl_cny - held.all_in_pnl_cny),
        })

    gates = {
        "G1": True,
        "G2": lower > 0 and stress_lower > 0,
        "G3": base.max_drawdown <= control.max_drawdown + Decimal("0.05"),
        "G4": psr >= 0.95 and dsr >= 0.95,
        "G5": positive >= math.ceil(Decimal("0.8") * len(neighbour_results)),
        "G6": mean > percentile,
        "G7": all(segment["candidate"] <= segment["control"] + 0.10 for segment in segments),
        "G8": warmup_consistent(candidate.strategy, context.frame, settings),
        "G9": all(entry["difference_cny"] > 0 for entry in deposits),
    }
    return {
        "gates": gates,
        "control_allocation": float(allocation),
        "base": _summary(base),
        "control": _summary(control),
        "stress": _summary(stress),
        "daily_observations": len(differences),
        "mean_daily_difference": mean,
        "lower_bound": lower,
        "stress_mean_daily_difference": stress_mean,
        "stress_lower_bound": stress_lower,
        "other_block_lower_bounds": {days: bootstrap(differences, days, settings)[1] for days in settings.report_block_days},
        "psr": psr,
        "dsr": dsr,
        "n_trials": n_trials,
        "neighbours": neighbour_results,
        "neighbours_positive": positive,
        "permutation_95th": percentile,
        "permutation_share_below": sum(value < mean for value in shifted) / len(shifted),
        "segments": segments,
        "deposits": deposits,
    }


def decide_outcome(results: Mapping[str, Mapping[str, Mapping[str, Any]]]) -> dict[str, Any]:
    """§7 and §8 from ``results[candidate][symbol]``."""
    failed = {
        name: [gate for gate in GATES if not all(result["gates"][gate] for result in by_symbol.values())]
        for name, by_symbol in results.items()
    }
    passing = [name for name, gates in failed.items() if not gates]
    if passing:
        chosen = max(
            passing,
            key=lambda name: (min(result["lower_bound"] for result in results[name].values()), -TIE_ORDER.index(name)),
        )
        return {"outcome": "select", "candidate": chosen, "failed_gates": failed}
    near = [name for name, gates in failed.items() if len(gates) == 1 and gates[0] != "G1"]
    return {"outcome": "revise_once" if near else "stop", "candidate": None, "near_miss": near, "failed_gates": failed}


def evaluate(
    markets: Sequence[Market], settings: Settings, candidates: Sequence[Candidate] = CANDIDATES
) -> dict[str, Any]:
    n_trials = trial_count(candidates, len(markets))
    results: dict[str, dict[str, Any]] = {candidate.name: {} for candidate in candidates}
    references: dict[str, Any] = {}
    for market in markets:
        context = _Symbol(market, settings)
        for candidate in candidates:
            results[candidate.name][market.symbol] = evaluate_candidate(context, candidate, n_trials)
        references[market.symbol] = {
            "hold_cny_terminal": float(settings.initial_cny),
            "hold_usdt": _summary(context.control(_ZERO)),
            "buy_and_hold_half": _summary(context.control(ALLOCATION)),
        }
    return {
        "family_id": FAMILY_ID,
        "n_trials": n_trials,
        "results": results,
        "references": references,
        **decide_outcome(results),
    }
