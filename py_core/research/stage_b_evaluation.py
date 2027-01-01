"""Replay stage B candidates and their matched buy-and-hold control (docs/STAGE_B_PREREGISTRATION.md §3-§5).

PLAN-04's engine takes a yes/no signal and a gapless market. This one takes a target weight per bar, may reduce a holding towards it,
and does nothing on bars flagged as missing. Order rounding, fees and the three ledgers are PLAN-04's, and on a gapless market with a
yes/no signal both engines give the same fills.

The readings of the preregistration this file relies on are listed in docs/STAGE_B_EVALUATION_NOTES.md.
"""

from __future__ import annotations

import math
from collections.abc import Callable, Sequence
from dataclasses import dataclass, replace
from datetime import time, timedelta
from decimal import ROUND_FLOOR, Decimal
from itertools import pairwise

import pandas as pd

from py_core.research.ledgers import (
    AllInCnyAccount,
    FlowEvent,
    FlowEventKind,
    LedgerEvent,
    LedgerEventKind,
    PerformanceAccount,
    TradingAssetAccount,
)
from py_core.research.plan04_comparison import (
    CashContribution,
    ComparisonBar,
    ExecutionAssumptions,
    Fill,
    _order_fill,
    _round_to_step,
    _validate,
    _value_cny,
)
from py_core.research.plan04_risk import DailyNav
from py_core.strategies.base import Strategy, check_signal_prefixes
from py_core.strategies.buffered_trend import BufferedTrendStrategy
from py_core.strategies.pullback import PullbackStrategy
from py_core.strategies.trend import (
    TREND_BARS_4H_14D,
    TREND_BARS_4H_28D,
    TrendFollowingStrategy,
)

_ZERO = Decimal(0)
_ONE = Decimal(1)
_CNY, _QUOTE, _BASE = "CNY", "quote", "base"
_INTERVAL = timedelta(hours=4)
ALLOCATION = Decimal("0.5")
# The control grid of §5: 0% to 50% of each net deposit in steps of one point.
CONTROL_ALLOCATIONS = tuple(Decimal(percent) / 100 for percent in range(51))


@dataclass(frozen=True, slots=True)
class Candidate:
    name: str
    strategy: Callable[[], Strategy]
    # True when the signal already is the target weight; otherwise a yes/no signal is held at ALLOCATION.
    weighted: bool = False
    # Reduce a holding once it exceeds its target by this much. Holdings are never added to.
    rebalance_threshold: Decimal | None = None


CANDIDATES: tuple[Candidate, ...] = (
    Candidate("C1", lambda: TrendFollowingStrategy(trend_bars=TREND_BARS_4H_14D)),
    Candidate("C2", lambda: TrendFollowingStrategy(trend_bars=TREND_BARS_4H_28D)),
    Candidate("C3", BufferedTrendStrategy, weighted=True, rebalance_threshold=Decimal("0.10")),
    Candidate("C4", lambda: PullbackStrategy(entry_z=-1.5)),
)


@dataclass(frozen=True, slots=True)
class Replay:
    daily_nav: tuple[DailyNav, ...]
    # Unit NAV at every bar close, for drawdowns inside a date range.
    close_nav: tuple[DailyNav, ...]
    fills: tuple[Fill, ...]
    mean_base_exposure: Decimal
    max_drawdown: Decimal
    terminal_cny: Decimal
    investment_pnl_cny: Decimal
    all_in_pnl_cny: Decimal
    trade_fees_cny: Decimal
    conversion_fees_cny: Decimal
    rejected_orders: int


def stressed(execution: ExecutionAssumptions) -> ExecutionAssumptions:
    """The stress costs of §4: 20 bp fee and 15 bp slippage per side."""
    return replace(execution, trade_fee_rate=Decimal("0.002"), slippage_rate=Decimal("0.0015"))


def decide(weights: Sequence[float], gaps: Sequence[bool]) -> tuple[Decimal, ...]:
    """The target decided at each close: warm-up is flat, and a missing bar keeps the previous decision."""
    decisions: list[Decimal] = []
    previous = _ZERO
    for weight, gap in zip(weights, gaps, strict=True):
        if not gap:
            if math.isnan(weight):
                previous = _ZERO
            elif 0 <= weight <= 1:
                previous = Decimal(repr(float(weight)))
            else:
                raise ValueError(f"target weight must be between 0 and 1, got {weight!r}")
        decisions.append(previous)
    return tuple(decisions)


def candidate_decisions(candidate: Candidate, bars: Sequence[ComparisonBar], gaps: Sequence[bool]) -> tuple[Decimal, ...]:
    """Run the strategy through the prefix differential (gate G1) and turn its signal into target weights."""
    frame = pd.DataFrame(
        {"close": [float(bar.close_price) for bar in bars]},
        index=pd.DatetimeIndex([bar.open_time_utc for bar in bars]),
    )
    signal, positions = check_signal_prefixes(candidate.strategy(), frame)
    if not positions:
        raise ValueError(f"{candidate.name} produced no signal that could be checked for lookahead")
    scale = 1.0 if candidate.weighted else float(ALLOCATION)
    return decide([float(value) * scale for value in signal], gaps)


def _replay(
    bars: tuple[ComparisonBar, ...],
    gaps: tuple[bool, ...],
    contributions: tuple[CashContribution, ...],
    execution: ExecutionAssumptions,
    *,
    decisions: tuple[Decimal, ...] | None = None,
    rebalance_threshold: Decimal | None = None,
    hold_allocation: Decimal | None = None,
) -> Replay:
    _validate(bars, contributions, execution)
    if execution.strategy_monthly_cost_cny:
        raise ValueError("fixed costs are listed apart from stage B results; strategy_monthly_cost_cny must be 0")
    if len(gaps) != len(bars) or (decisions is not None and len(decisions) != len(bars)):
        raise ValueError("gaps and decisions must have one entry per bar")
    funding = {item.open_time_utc: item.amount_cny for item in contributions}

    assets = TradingAssetAccount()
    performance = PerformanceAccount()
    owner = AllInCnyAccount()
    fills: list[Fill] = []
    daily_nav: list[DailyNav] = []
    close_nav: list[DailyNav] = []
    max_drawdown = trade_fees = conversion_fees = exposure_sum = terminal_value = _ZERO
    allocated_quote = previous_target = _ZERO
    buy_due = exit_pending = False
    rejected_orders = 0

    for index, (bar, gap) in enumerate(zip(bars, gaps, strict=True)):
        performance.mark(_value_cny(assets.state(), bar.open_price, bar.quote_cny_rate))
        max_drawdown = max(max_drawdown, performance.drawdown() or _ZERO)
        funding_cny = funding.get(bar.open_time_utc)
        if funding_cny is not None:
            deposit_id = f"deposit-{index}"
            performance.apply_flow(FlowEvent(deposit_id, FlowEventKind.DEPOSIT, funding_cny))
            owner.record_deposit(deposit_id, funding_cny)
            fee_cny = funding_cny * execution.conversion_fee_rate
            conversion_fees += fee_cny
            units = (funding_cny - fee_cny) / bar.quote_cny_rate
            assets.apply(LedgerEvent(deposit_id, LedgerEventKind.DEPOSIT, _QUOTE, quantity=units))
            if hold_allocation:
                allocated_quote += units * hold_allocation
                buy_due = True

        side, available = None, _ZERO
        if not gap:
            balance = assets.state()
            cash, holding = balance.available(_QUOTE), balance.available(_BASE)
            if decisions is None:
                if buy_due:
                    side, available = "buy", min(cash, allocated_quote)
                    buy_due = False
            else:
                target = decisions[index - 1] if index else _ZERO
                equity = cash + holding * bar.open_price
                sellable = holding >= execution.quantity_step
                exit_pending = sellable and (exit_pending or not target)
                if exit_pending:
                    side, available = "sell", holding
                elif target and not previous_target:
                    side, available = "buy", min(cash, equity * target)
                elif (
                    target
                    and sellable
                    and rebalance_threshold is not None
                    and holding * bar.open_price / equity - target >= rebalance_threshold
                ):
                    keep = _round_to_step(equity * target / bar.open_price, execution.quantity_step, ROUND_FLOOR)
                    side, available = "sell", holding - keep
                previous_target = target

        if side is not None:
            fill = _order_fill(bar, execution, side, available)
            if fill is None:
                rejected_orders += 1
            else:
                is_buy = side == "buy"
                notional = fill.quantity * fill.price
                assets.apply(LedgerEvent(
                    f"fill-{index}",
                    LedgerEventKind.BUY_FILL if is_buy else LedgerEventKind.SELL_FILL,
                    _BASE,
                    asset_quantity=fill.quantity,
                    counter_asset=_QUOTE,
                    counter_quantity=notional,
                    fee_asset=(_BASE if is_buy else _QUOTE) if fill.fee else None,
                    fee_quantity=fill.fee or None,
                ))
                if decisions is None:
                    allocated_quote -= notional
                fills.append(fill)
                trade_fees += fill.fee * (fill.price if is_buy else _ONE) * bar.quote_cny_rate
                exit_pending = False

        close_balance = assets.state()
        terminal_value = _value_cny(close_balance, bar.close_price, bar.quote_cny_rate)
        if terminal_value > 0:
            exposure_sum += close_balance.available(_BASE) * bar.close_price * bar.quote_cny_rate / terminal_value
        performance.mark(terminal_value)
        max_drawdown = max(max_drawdown, performance.drawdown() or _ZERO)
        next_open = bar.open_time_utc + _INTERVAL
        nav = performance.nav()
        if nav is not None:
            close_nav.append(DailyNav(next_open, nav))
            if next_open.time() == time.min:
                daily_nav.append(DailyNav(next_open, nav))

    owner.mark_total_value_cny(terminal_value)
    summary = owner.summary()
    investment_pnl, all_in_pnl = summary["investment_pnl_cny"], summary["all_in_pnl_cny"]
    if investment_pnl is None or all_in_pnl is None:
        raise ValueError("the CNY account has no terminal valuation")
    return Replay(
        daily_nav=tuple(daily_nav),
        close_nav=tuple(close_nav),
        fills=tuple(fills),
        mean_base_exposure=exposure_sum / len(bars),
        max_drawdown=max_drawdown,
        terminal_cny=terminal_value,
        investment_pnl_cny=investment_pnl,
        all_in_pnl_cny=all_in_pnl,
        trade_fees_cny=trade_fees,
        conversion_fees_cny=conversion_fees,
        rejected_orders=rejected_orders,
    )


def replay_targets(
    bars: Sequence[ComparisonBar],
    gaps: Sequence[bool],
    contributions: Sequence[CashContribution],
    execution: ExecutionAssumptions,
    decisions: Sequence[Decimal],
    *,
    rebalance_threshold: Decimal | None = None,
) -> Replay:
    """Trade towards ``decisions``; the target decided at one close is executed at the next open that is not missing."""
    return _replay(
        tuple(bars), tuple(gaps), tuple(contributions), execution,
        decisions=tuple(decisions), rebalance_threshold=rebalance_threshold,
    )


def replay_hold(
    bars: Sequence[ComparisonBar],
    gaps: Sequence[bool],
    contributions: Sequence[CashContribution],
    execution: ExecutionAssumptions,
    allocation: Decimal,
) -> Replay:
    """Buy ``allocation`` of each net deposit at the first open that is not missing, and never sell."""
    if not _ZERO <= allocation <= _ONE:
        raise ValueError(f"allocation must be between 0 and 1, got {allocation}")
    return _replay(tuple(bars), tuple(gaps), tuple(contributions), execution, hold_allocation=allocation)


def control_grid(
    bars: Sequence[ComparisonBar],
    gaps: Sequence[bool],
    contributions: Sequence[CashContribution],
    execution: ExecutionAssumptions,
    allocations: Sequence[Decimal] = CONTROL_ALLOCATIONS,
) -> tuple[tuple[Decimal, Decimal], ...]:
    """Mean base exposure of the buy-and-hold control at every allocation; it does not depend on the candidate."""
    return tuple(
        (allocation, replay_hold(bars, gaps, contributions, execution, allocation).mean_base_exposure)
        for allocation in allocations
    )


def match_control(grid: Sequence[tuple[Decimal, Decimal]], candidate_exposure: Decimal) -> Decimal:
    """The allocation whose exposure is closest to the candidate's; the smaller one on a tie."""
    return min(grid, key=lambda point: (abs(point[1] - candidate_exposure), point[0]))[0]


def daily_differences(candidate: Replay, control: Replay) -> tuple[float, ...]:
    """Candidate minus control daily unit-NAV returns, over the same UTC day ends."""
    days = [point.as_of_utc for point in candidate.daily_nav]
    if days != [point.as_of_utc for point in control.daily_nav] or len(days) < 2:
        raise ValueError("candidate and control need the same two or more daily observations")
    return tuple(
        float((after.nav / before.nav - _ONE) - (control_after.nav / control_before.nav - _ONE))
        for (before, after), (control_before, control_after) in zip(
            pairwise(candidate.daily_nav), pairwise(control.daily_nav), strict=True
        )
    )
