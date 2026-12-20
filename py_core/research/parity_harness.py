"""PLAN-07 研究与执行一致性对拍底座（docs/RESEARCH_EXECUTION_PLAN.md §11）。

本模块提供 Python 侧与 C++ 执行内核逐字段对齐的确定性重放合同：
1. ``TargetPositionPlanner``：按 ``native/include/hengyuan/target_position_planner.hpp``
   逐分支镜像的电平触发规划器（相同门禁顺序、保守向下取整、步长网格、冷却期与失败关闭默认）；
2. ``run_plan07_parity_replay()``：驱动 ``StrategySpec`` 信号评估 → ``TargetPositionPlanner``
   → 真实规模模拟成交（含部分成交、base/quote/第三方资产扣费、重复成交再投递与门禁拦截）
   → ``TradingAssetAccount`` 精确 Decimal 投影 → 换算为 ``kBalanceScale = 8`` 整数 tick 增量；
3. ``verify_restart_equivalence()``：在中途断点处拆分重放，验证从持久化余额与状态重启后
   继续运行产生与不中断运行完全一致的规划意图与最终资产余额；
4. ``build_plan07_golden_fixture()``：生成离线确定性 JSON 黄金夹具，供 C++ 侧
   ``native/tests/test_plan07_parity.cpp`` 驱动真实 ``StreamingEvaluator``、
   ``TargetPositionPlanner``、``SpotLedgerProjection`` 与 ``DurableSpotLedgerStore`` 逐笔核验。

纯离线逻辑：无网络 I/O、无真实凭据、不具实盘交易授权效力。
"""

from __future__ import annotations

import math
from dataclasses import dataclass
from decimal import Decimal
from enum import StrEnum
from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd

from py_core.research.ledgers import (
    LedgerEvent,
    LedgerEventKind,
    TradingAssetAccount,
)
from py_core.strategy_spec import evaluator, schema

__all__ = [
    "BALANCE_SCALE",
    "CanonicalFillRecord",
    "ParityReplayResult",
    "ParityStepRecord",
    "PlanReason",
    "PlannedIntent",
    "PlannedSide",
    "PlannerConfig",
    "PlannerInputs",
    "TargetPositionPlanner",
    "balance_to_qty_ticks",
    "build_plan07_golden_fixture",
    "position_consistent",
    "run_plan07_parity_replay",
    "verify_restart_equivalence",
]

BALANCE_SCALE = 8
_BALANCE_TEN = Decimal(10) ** BALANCE_SCALE
_INT64_MIN = -(1 << 63)
_INT64_MAX = (1 << 63) - 1


class PlannedSide(StrEnum):
    """镜像 ``hy::PlannedSide``。"""

    NONE = "None"
    BUY = "Buy"
    SELL = "Sell"


class PlanReason(StrEnum):
    """镜像 ``hy::PlanReason``。"""

    INTENT = "Intent"
    AT_TARGET = "AtTarget"
    DUST = "Dust"
    FEED_INVALID = "FeedInvalid"
    WARMUP_INCOMPLETE = "WarmupIncomplete"
    ORDER_IN_FLIGHT = "OrderInFlight"
    COOLDOWN_ACTIVE = "CooldownActive"
    INVALID_CONFIG = "InvalidConfig"
    POSITION_DIVERGED = "PositionDiverged"


@dataclass(frozen=True, slots=True)
class PlannerConfig:
    """镜像 ``hy::PlannerConfig``。"""

    target_qty_ticks: int = 0
    min_qty_ticks: int = 0
    step_size_ticks: int = 0
    max_qty_ticks: int = 0
    base_reserve_ticks: int = 0
    cooldown_bars: int = 1


@dataclass(frozen=True, slots=True)
class PlannerInputs:
    """镜像 ``hy::PlannerInputs``（所有安全布尔值默认失败关闭）。"""

    target_signal: float = 0.0
    base_total_ticks: int = 0
    base_free_ticks: int = 0
    bar_index: int = 0
    feed_valid: bool = False
    warmup_complete: bool = False
    order_in_flight_or_unknown: bool = True
    position_consistent: bool = False


@dataclass(frozen=True, slots=True)
class PlannedIntent:
    """镜像 ``hy::PlannedIntent``。"""

    side: PlannedSide
    qty_ticks: int
    reason: PlanReason

    @property
    def has_intent(self) -> bool:
        return self.side is not PlannedSide.NONE


def balance_to_qty_ticks(balance_ticks: int, qty_scale: int) -> int | None:
    """镜像 ``hy::balance_to_qty_ticks()``：按向下取整从 10^-8 账本 tick 换算到标的 qty 标度。"""
    if balance_ticks < 0 or qty_scale < 0 or qty_scale > BALANCE_SCALE:
        return None
    divisor = 10 ** (BALANCE_SCALE - qty_scale)
    return balance_ticks // divisor


def position_consistent(
    account_change_ticks: int,
    fill_derived_change_ticks: int,
    tolerance_ticks: int,
) -> bool:
    """镜像 ``hy::position_consistent()``（含 int64 溢出失败关闭）。"""
    if tolerance_ticks < 0:
        return False
    a = account_change_ticks
    b = fill_derived_change_ticks
    if a < _INT64_MIN or a > _INT64_MAX or b < _INT64_MIN or b > _INT64_MAX:
        return False
    diff = a - b
    if diff <= _INT64_MIN or diff > _INT64_MAX:
        return False
    return abs(diff) <= tolerance_ticks


class TargetPositionPlanner:
    """镜像 ``hy::TargetPositionPlanner``：电平触发、逐门禁失败关闭与步长网格对齐。"""

    def __init__(self, cfg: PlannerConfig) -> None:
        self._cfg = cfg
        self._cooldown_until_bar = 0

    def note_not_executed(self, bar_index: int) -> None:
        self._cooldown_until_bar = bar_index + self._cfg.cooldown_bars

    def _config_valid(self) -> bool:
        c = self._cfg
        return (
            c.target_qty_ticks >= 0
            and c.min_qty_ticks > 0
            and c.step_size_ticks > 0
            and c.base_reserve_ticks >= 0
            and (c.max_qty_ticks == 0 or c.max_qty_ticks >= c.min_qty_ticks)
        )

    def _align_to_lot_lattice(self, raw: int) -> int:
        c = self._cfg
        if raw < c.min_qty_ticks:
            return 0
        return c.min_qty_ticks + ((raw - c.min_qty_ticks) // c.step_size_ticks) * c.step_size_ticks

    def plan(self, inputs: PlannerInputs) -> PlannedIntent:
        if not self._config_valid():
            return PlannedIntent(PlannedSide.NONE, 0, PlanReason.INVALID_CONFIG)
        if not inputs.feed_valid:
            return PlannedIntent(PlannedSide.NONE, 0, PlanReason.FEED_INVALID)
        if not inputs.warmup_complete:
            return PlannedIntent(PlannedSide.NONE, 0, PlanReason.WARMUP_INCOMPLETE)
        if not inputs.position_consistent:
            return PlannedIntent(PlannedSide.NONE, 0, PlanReason.POSITION_DIVERGED)
        if inputs.order_in_flight_or_unknown:
            return PlannedIntent(PlannedSide.NONE, 0, PlanReason.ORDER_IN_FLIGHT)
        if inputs.bar_index < self._cooldown_until_bar:
            return PlannedIntent(PlannedSide.NONE, 0, PlanReason.COOLDOWN_ACTIVE)
        if inputs.base_total_ticks < 0 or inputs.base_free_ticks < 0:
            return PlannedIntent(PlannedSide.NONE, 0, PlanReason.INVALID_CONFIG)

        s = 0.0 if math.isnan(inputs.target_signal) else inputs.target_signal
        s = min(1.0, max(0.0, s))
        if s >= 1.0:
            desired = self._cfg.target_qty_ticks
        elif s > 0.0:
            desired = math.floor(float(self._cfg.target_qty_ticks) * s)
        else:
            desired = 0

        actual = max(0, inputs.base_total_ticks - self._cfg.base_reserve_ticks)
        if desired == actual:
            return PlannedIntent(PlannedSide.NONE, 0, PlanReason.AT_TARGET)

        side = PlannedSide.BUY
        raw = desired - actual
        if raw < 0:
            side = PlannedSide.SELL
            raw = actual - desired
            raw = min(raw, inputs.base_free_ticks)
        if self._cfg.max_qty_ticks > 0:
            raw = min(raw, self._cfg.max_qty_ticks)

        qty = self._align_to_lot_lattice(raw)
        if qty == 0:
            return PlannedIntent(PlannedSide.NONE, 0, PlanReason.DUST)
        return PlannedIntent(side, qty, PlanReason.INTENT)


@dataclass(frozen=True, slots=True)
class CanonicalFillRecord:
    """跨语言规范成交事件与该步后精确账本 tick 增量。"""

    event_time_ms: int
    trade_id: int
    exchange_order_id: int
    symbol_id: int
    side: str
    client_order_id: str
    symbol: str
    base_asset: str
    quote_asset: str
    commission_asset: str
    last_price_ticks: int
    last_fill_qty_ticks: int
    cumulative_filled_qty_ticks: int
    last_quote_qty_ticks: int
    cumulative_quote_qty_ticks: int
    commission_ticks: int
    expected_apply_result: str
    expected_delta_ticks: dict[str, int]


@dataclass(frozen=True, slots=True)
class ParityStepRecord:
    """单根 bar 的完整跨语言对拍记录。"""

    bar_index: int
    expected_signal: float | None
    warmup_complete: bool
    feed_valid: bool
    order_in_flight_or_unknown: bool
    position_consistent: bool
    base_total_ticks: int
    base_free_ticks: int
    expected_side: PlannedSide
    expected_qty_ticks: int
    expected_reason: PlanReason
    note_not_executed: bool
    executions: tuple[CanonicalFillRecord, ...]


@dataclass(frozen=True, slots=True)
class ParityReplayResult:
    """PLAN-07 全链路重放结果。"""

    effective_warmup: int
    restart_after_bar: int
    planner_config: PlannerConfig
    opening_balances_ticks: dict[str, int]
    steps: tuple[ParityStepRecord, ...]
    final_delta_ticks: dict[str, int]


def _ticks_to_decimal(ticks: int, scale: int) -> Decimal:
    return Decimal(ticks) / (Decimal(10) ** scale)


def _account_delta_ticks(
    account: TradingAssetAccount,
    opening_balances_ticks: dict[str, int],
) -> dict[str, int]:
    snapshot = account.state()
    deltas: dict[str, int] = {}
    for asset, opening_ticks in opening_balances_ticks.items():
        bal_dec = snapshot.available(asset)
        bal_ticks_dec = bal_dec * _BALANCE_TEN
        bal_ticks = int(bal_ticks_dec)
        if Decimal(bal_ticks) != bal_ticks_dec:
            raise AssertionError(f"non-integer balance ticks for {asset}: {bal_dec}")
        deltas[asset] = bal_ticks - opening_ticks
    return deltas


def _make_parity_ohlcv(n_bars: int = 120, *, seed: int = 1) -> pd.DataFrame:
    """生成价格对齐到 2 位小数（``price_scale = 2``）的确定性 1h OHLCV。

    前段平稳预热、中段温和震荡上行（触发 20/50 SMA 金叉且 RSI < 70，驱动多笔买入与重启断点）、
    后段震荡回落（触发死叉与卖出平仓），保证全生命周期在每一版夹具中均稳定覆盖。
    """
    rng = np.random.default_rng(seed)
    prices = np.empty(n_bars, dtype=np.float64)
    p = 100.0
    for i in range(n_bars):
        jitter = float(rng.uniform(-0.08, 0.08))
        if i < 45:
            delta = (0.35 if i % 2 == 0 else -0.35) + jitter
        elif i < 88:
            delta = (0.75 if i % 2 == 0 else -0.35) + jitter
        else:
            delta = (-1.15 if i % 2 == 0 else 0.25) + jitter
        p = max(10.0, round(p + delta, 2))
        prices[i] = p
    highs = np.round(prices * 1.001, 2)
    lows = np.round(prices * 0.999, 2)
    idx = pd.date_range("2024-01-01", periods=n_bars, freq="h", tz="UTC")
    return pd.DataFrame(
        {
            "open": prices,
            "high": highs,
            "low": lows,
            "close": prices,
            "volume": 1000.0,
        },
        index=idx,
    )


def _apply_execution_to_account(
    account: TradingAssetAccount,
    *,
    trade_id: int,
    side: str,
    base_asset: str,
    quote_asset: str,
    commission_asset: str,
    last_fill_qty_ticks: int,
    last_quote_qty_ticks: int,
    commission_ticks: int,
    qty_scale: int,
    quote_scale: int,
    commission_scale: int,
) -> str:
    kind = LedgerEventKind.BUY_FILL if side == "Buy" else LedgerEventKind.SELL_FILL
    has_fee = commission_ticks > 0
    event = LedgerEvent(
        event_id=f"trade-{trade_id}",
        kind=kind,
        asset=base_asset,
        asset_quantity=_ticks_to_decimal(last_fill_qty_ticks, qty_scale),
        counter_asset=quote_asset,
        counter_quantity=_ticks_to_decimal(last_quote_qty_ticks, quote_scale),
        fee_asset=commission_asset if has_fee else None,
        fee_quantity=_ticks_to_decimal(commission_ticks, commission_scale) if has_fee else None,
    )
    applied = account.apply(event)
    return "Applied" if applied else "AlreadyApplied"


def run_plan07_parity_replay(
    spec_path: Path,
    *,
    bars_df: pd.DataFrame | None = None,
    n_bars: int = 120,
    seed: int = 1,
) -> tuple[pd.DataFrame, ParityReplayResult]:
    """运行 PLAN-07 全链路确定性重放（信号 → 规划器 → 成交/手续费/重复投递 → 账本投影）。"""
    df = _make_parity_ohlcv(n_bars=n_bars, seed=seed) if bars_df is None else bars_df.copy()
    spec = schema.load_spec(spec_path)
    effective_warmup = evaluator.compute_effective_warmup(spec)
    signal_series = evaluator.evaluate_spec(spec, df)
    signals = signal_series.to_numpy(dtype=np.float64)

    price_scale = 2
    qty_scale = 5
    quote_scale = 8
    commission_scale = 8
    # price_scale(2) + qty_scale(5) = 7 -> *10 -> quote_scale(8)
    quote_mul = 10 ** (quote_scale - (price_scale + qty_scale))

    planner_cfg = PlannerConfig(
        target_qty_ticks=1000,  # 0.01000 BTC
        min_qty_ticks=100,  # 0.00100 BTC
        step_size_ticks=100,
        max_qty_ticks=600,  # 0.00600 BTC per order -> forces multi-bar step-in
        base_reserve_ticks=200,  # 0.00200 BTC operator reserve
        cooldown_bars=2,
    )
    opening_balances_ticks: dict[str, int] = {
        "BTC": 200_000,  # 0.00200000 BTC (equals operator reserve)
        "USDT": 200_000_000_000,  # 2000.00000000 USDT
        "BNB": 500_000_000,  # 5.00000000 BNB
    }

    account = TradingAssetAccount()
    for asset, ticks in opening_balances_ticks.items():
        account.apply(
            LedgerEvent(
                event_id=f"open-{asset}",
                kind=LedgerEventKind.DEPOSIT,
                asset=asset,
                quantity=_ticks_to_decimal(ticks, BALANCE_SCALE),
            )
        )

    planner = TargetPositionPlanner(planner_cfg)
    steps: list[ParityStepRecord] = []

    next_trade_id = 1001
    next_order_id = 5001
    buy_orders_filled = 0
    sell_orders_filled = 0
    cooldown_injected = False
    fault_feed_bar = effective_warmup + 4
    fault_diverge_bar = effective_warmup + 5
    fault_inflight_bar = effective_warmup + 6
    restart_after_bar = -1
    base_time_ms = 1_704_067_200_000  # 2024-01-01T00:00:00Z

    for bar_idx in range(len(df)):
        raw_sig = float(signals[bar_idx])
        sig_out = None if math.isnan(raw_sig) else raw_sig
        warmup_done = (bar_idx + 1) > effective_warmup

        feed_valid = bar_idx != fault_feed_bar
        pos_consistent = bar_idx != fault_diverge_bar
        in_flight = bar_idx == fault_inflight_bar

        btc_bal_ticks = opening_balances_ticks["BTC"] + _account_delta_ticks(account, opening_balances_ticks)["BTC"]
        base_qty_ticks = balance_to_qty_ticks(btc_bal_ticks, qty_scale)
        if base_qty_ticks is None:
            raise AssertionError(f"negative BTC balance ticks at bar {bar_idx}: {btc_bal_ticks}")

        inputs = PlannerInputs(
            target_signal=raw_sig,
            base_total_ticks=base_qty_ticks,
            base_free_ticks=base_qty_ticks,
            bar_index=bar_idx,
            feed_valid=feed_valid,
            warmup_complete=warmup_done,
            order_in_flight_or_unknown=in_flight,
            position_consistent=pos_consistent,
        )
        intent = planner.plan(inputs)
        note_not_exec = False
        executions: list[CanonicalFillRecord] = []

        if intent.has_intent:
            if not cooldown_injected and intent.side is PlannedSide.BUY:
                # 首次买单意图模拟操作员/预检拒单 -> 触发 2 根 bar 冷却期。
                planner.note_not_executed(bar_idx)
                note_not_exec = True
                cooldown_injected = True
            else:
                price_ticks = round(float(df["close"].iloc[bar_idx]) * (10**price_scale))
                order_id = next_order_id
                next_order_id += 1
                coid = f"hy-p07-{order_id}"
                ts_ms = base_time_ms + bar_idx * 3_600_000

                if intent.side is PlannedSide.BUY:
                    buy_orders_filled += 1
                    if buy_orders_filled == 1:
                        # 订单 1：两笔部分成交 + 买入手续费从基础资产 BTC 扣除 + 一次重复投递！
                        leg1_qty = intent.qty_ticks // 2
                        leg2_qty = intent.qty_ticks - leg1_qty
                        legs = [
                            (leg1_qty, "BTC", 1_000, False),  # 0.00001000 BTC fee
                            (leg1_qty, "BTC", 1_000, True),  # exact duplicate redelivery
                            (leg2_qty, "BTC", 1_500, False),  # 0.00001500 BTC fee
                        ]
                        cum_qty = 0
                        cum_quote = 0
                        prev_trade_id = next_trade_id
                        for qty_leg, fee_asset, fee_ticks, is_dup in legs:
                            quote_leg = price_ticks * qty_leg * quote_mul
                            if is_dup:
                                tid = prev_trade_id
                                c_qty = cum_qty
                                c_quote = cum_quote
                            else:
                                tid = next_trade_id
                                next_trade_id += 1
                                prev_trade_id = tid
                                cum_qty += qty_leg
                                cum_quote += quote_leg
                                c_qty = cum_qty
                                c_quote = cum_quote
                            verdict = _apply_execution_to_account(
                                account,
                                trade_id=tid,
                                side="Buy",
                                base_asset="BTC",
                                quote_asset="USDT",
                                commission_asset=fee_asset,
                                last_fill_qty_ticks=qty_leg,
                                last_quote_qty_ticks=quote_leg,
                                commission_ticks=fee_ticks,
                                qty_scale=qty_scale,
                                quote_scale=quote_scale,
                                commission_scale=commission_scale,
                            )
                            executions.append(
                                CanonicalFillRecord(
                                    event_time_ms=ts_ms,
                                    trade_id=tid,
                                    exchange_order_id=order_id,
                                    symbol_id=1,
                                    side="Buy",
                                    client_order_id=coid,
                                    symbol="BTCUSDT",
                                    base_asset="BTC",
                                    quote_asset="USDT",
                                    commission_asset=fee_asset,
                                    last_price_ticks=price_ticks,
                                    last_fill_qty_ticks=qty_leg,
                                    cumulative_filled_qty_ticks=c_qty,
                                    last_quote_qty_ticks=quote_leg,
                                    cumulative_quote_qty_ticks=c_quote,
                                    commission_ticks=fee_ticks,
                                    expected_apply_result=verdict,
                                    expected_delta_ticks=_account_delta_ticks(account, opening_balances_ticks),
                                )
                            )
                    else:
                        # 后续买单：第三方资产 BNB 扣费。
                        tid = next_trade_id
                        next_trade_id += 1
                        quote_leg = price_ticks * intent.qty_ticks * quote_mul
                        fee_ticks = 250_000  # 0.00250000 BNB
                        verdict = _apply_execution_to_account(
                            account,
                            trade_id=tid,
                            side="Buy",
                            base_asset="BTC",
                            quote_asset="USDT",
                            commission_asset="BNB",
                            last_fill_qty_ticks=intent.qty_ticks,
                            last_quote_qty_ticks=quote_leg,
                            commission_ticks=fee_ticks,
                            qty_scale=qty_scale,
                            quote_scale=quote_scale,
                            commission_scale=commission_scale,
                        )
                        executions.append(
                            CanonicalFillRecord(
                                event_time_ms=ts_ms,
                                trade_id=tid,
                                exchange_order_id=order_id,
                                symbol_id=1,
                                side="Buy",
                                client_order_id=coid,
                                symbol="BTCUSDT",
                                base_asset="BTC",
                                quote_asset="USDT",
                                commission_asset="BNB",
                                last_price_ticks=price_ticks,
                                last_fill_qty_ticks=intent.qty_ticks,
                                cumulative_filled_qty_ticks=intent.qty_ticks,
                                last_quote_qty_ticks=quote_leg,
                                cumulative_quote_qty_ticks=quote_leg,
                                commission_ticks=fee_ticks,
                                expected_apply_result=verdict,
                                expected_delta_ticks=_account_delta_ticks(account, opening_balances_ticks),
                            )
                        )
                        if restart_after_bar < 0:
                            # 在第二笔买单完成后设置中途重启验证点：此时既有部分成交、重复投递，又有持仓待后续平仓。
                            restart_after_bar = bar_idx
                else:
                    # 卖单：报价资产 USDT 扣费。
                    sell_orders_filled += 1
                    tid = next_trade_id
                    next_trade_id += 1
                    quote_leg = price_ticks * intent.qty_ticks * quote_mul
                    fee_ticks = 50_000  # 0.00050000 USDT
                    verdict = _apply_execution_to_account(
                        account,
                        trade_id=tid,
                        side="Sell",
                        base_asset="BTC",
                        quote_asset="USDT",
                        commission_asset="USDT",
                        last_fill_qty_ticks=intent.qty_ticks,
                        last_quote_qty_ticks=quote_leg,
                        commission_ticks=fee_ticks,
                        qty_scale=qty_scale,
                        quote_scale=quote_scale,
                        commission_scale=commission_scale,
                    )
                    executions.append(
                        CanonicalFillRecord(
                            event_time_ms=ts_ms,
                            trade_id=tid,
                            exchange_order_id=order_id,
                            symbol_id=1,
                            side="Sell",
                            client_order_id=coid,
                            symbol="BTCUSDT",
                            base_asset="BTC",
                            quote_asset="USDT",
                            commission_asset="USDT",
                            last_price_ticks=price_ticks,
                            last_fill_qty_ticks=intent.qty_ticks,
                            cumulative_filled_qty_ticks=intent.qty_ticks,
                            last_quote_qty_ticks=quote_leg,
                            cumulative_quote_qty_ticks=quote_leg,
                            commission_ticks=fee_ticks,
                            expected_apply_result=verdict,
                            expected_delta_ticks=_account_delta_ticks(account, opening_balances_ticks),
                        )
                    )

        steps.append(
            ParityStepRecord(
                bar_index=bar_idx,
                expected_signal=sig_out,
                warmup_complete=warmup_done,
                feed_valid=feed_valid,
                order_in_flight_or_unknown=in_flight,
                position_consistent=pos_consistent,
                base_total_ticks=base_qty_ticks,
                base_free_ticks=base_qty_ticks,
                expected_side=intent.side,
                expected_qty_ticks=intent.qty_ticks,
                expected_reason=intent.reason,
                note_not_executed=note_not_exec,
                executions=tuple(executions),
            )
        )

    if buy_orders_filled < 2 or sell_orders_filled < 1 or restart_after_bar < 0:
        raise AssertionError(
            f"parity scenario did not exercise full lifecycle: buys={buy_orders_filled}, "
            f"sells={sell_orders_filled}, restart_after_bar={restart_after_bar}"
        )

    result = ParityReplayResult(
        effective_warmup=effective_warmup,
        restart_after_bar=restart_after_bar,
        planner_config=planner_cfg,
        opening_balances_ticks=opening_balances_ticks,
        steps=tuple(steps),
        final_delta_ticks=_account_delta_ticks(account, opening_balances_ticks),
    )
    return df, result


def verify_restart_equivalence(result: ParityReplayResult) -> bool:
    """验证 §11 第 4 条：在 ``restart_after_bar`` 中途重启后继续运行与不中断运行结果逐笔一致。"""
    qty_scale = 5
    quote_scale = 8
    commission_scale = 8

    # 1. 重建重启前持久化账本（只通过成交日志重放，不偷读内存快照）。
    restarted_account = TradingAssetAccount()
    for asset, ticks in result.opening_balances_ticks.items():
        restarted_account.apply(
            LedgerEvent(
                event_id=f"open-{asset}",
                kind=LedgerEventKind.DEPOSIT,
                asset=asset,
                quantity=_ticks_to_decimal(ticks, BALANCE_SCALE),
            )
        )
    for step in result.steps[: result.restart_after_bar + 1]:
        for ex in step.executions:
            _apply_execution_to_account(
                restarted_account,
                trade_id=ex.trade_id,
                side=ex.side,
                base_asset=ex.base_asset,
                quote_asset=ex.quote_asset,
                commission_asset=ex.commission_asset,
                last_fill_qty_ticks=ex.last_fill_qty_ticks,
                last_quote_qty_ticks=ex.last_quote_qty_ticks,
                commission_ticks=ex.commission_ticks,
                qty_scale=qty_scale,
                quote_scale=quote_scale,
                commission_scale=commission_scale,
            )

    # 2. 冷启动新规划器（电平触发：从恢复后的账本余额起步），继续运行剩余所有 bar。
    restarted_planner = TargetPositionPlanner(result.planner_config)
    for step in result.steps[result.restart_after_bar + 1 :]:
        btc_bal = (
            result.opening_balances_ticks["BTC"]
            + _account_delta_ticks(restarted_account, result.opening_balances_ticks)["BTC"]
        )
        base_qty = balance_to_qty_ticks(btc_bal, qty_scale)
        if base_qty != step.base_total_ticks:
            return False
        intent = restarted_planner.plan(
            PlannerInputs(
                target_signal=float("nan") if step.expected_signal is None else step.expected_signal,
                base_total_ticks=base_qty,
                base_free_ticks=base_qty,
                bar_index=step.bar_index,
                feed_valid=step.feed_valid,
                warmup_complete=step.warmup_complete,
                order_in_flight_or_unknown=step.order_in_flight_or_unknown,
                position_consistent=step.position_consistent,
            )
        )
        if (
            intent.side is not step.expected_side
            or intent.qty_ticks != step.expected_qty_ticks
            or intent.reason is not step.expected_reason
        ):
            return False
        if step.note_not_executed:
            restarted_planner.note_not_executed(step.bar_index)
        for ex in step.executions:
            verdict = _apply_execution_to_account(
                restarted_account,
                trade_id=ex.trade_id,
                side=ex.side,
                base_asset=ex.base_asset,
                quote_asset=ex.quote_asset,
                commission_asset=ex.commission_asset,
                last_fill_qty_ticks=ex.last_fill_qty_ticks,
                last_quote_qty_ticks=ex.last_quote_qty_ticks,
                commission_ticks=ex.commission_ticks,
                qty_scale=qty_scale,
                quote_scale=quote_scale,
                commission_scale=commission_scale,
            )
            if verdict != ex.expected_apply_result:
                return False
            if _account_delta_ticks(restarted_account, result.opening_balances_ticks) != ex.expected_delta_ticks:
                return False

    return _account_delta_ticks(restarted_account, result.opening_balances_ticks) == result.final_delta_ticks


def build_plan07_golden_fixture(
    spec_path: Path,
    *,
    spec_relative_path: str = "../strategy_spec/sma_crossover_btc_1h.spec.toml",
    n_bars: int = 120,
    seed: int = 1,
) -> dict[str, Any]:
    """构建可供 JSON 序列化（``allow_nan=False``）的 PLAN-07 跨语言黄金夹具字典。"""
    df, result = run_plan07_parity_replay(spec_path, n_bars=n_bars, seed=seed)
    if not verify_restart_equivalence(result):
        raise AssertionError("restart equivalence check failed while building PLAN-07 golden fixture")

    return {
        "schema_version": 1,
        "spec_relative_path": spec_relative_path,
        "effective_warmup": result.effective_warmup,
        "restart_after_bar": result.restart_after_bar,
        "scales": {
            "price_scale": 2,
            "qty_scale": 5,
            "quote_scale": 8,
            "commission_scale": 8,
            "balance_scale": BALANCE_SCALE,
        },
        "planner_config": {
            "target_qty_ticks": result.planner_config.target_qty_ticks,
            "min_qty_ticks": result.planner_config.min_qty_ticks,
            "step_size_ticks": result.planner_config.step_size_ticks,
            "max_qty_ticks": result.planner_config.max_qty_ticks,
            "base_reserve_ticks": result.planner_config.base_reserve_ticks,
            "cooldown_bars": result.planner_config.cooldown_bars,
        },
        "opening_balances_ticks": dict(result.opening_balances_ticks),
        "final_delta_ticks": dict(result.final_delta_ticks),
        "bars": [
            {
                "open": float(df["open"].iloc[i]),
                "high": float(df["high"].iloc[i]),
                "low": float(df["low"].iloc[i]),
                "close": float(df["close"].iloc[i]),
                "volume": float(df["volume"].iloc[i]),
            }
            for i in range(len(df))
        ],
        "steps": [
            {
                "bar_index": step.bar_index,
                "expected_signal": step.expected_signal,
                "warmup_complete": step.warmup_complete,
                "feed_valid": step.feed_valid,
                "order_in_flight_or_unknown": step.order_in_flight_or_unknown,
                "position_consistent": step.position_consistent,
                "base_total_ticks": step.base_total_ticks,
                "base_free_ticks": step.base_free_ticks,
                "expected_side": step.expected_side.value,
                "expected_qty_ticks": step.expected_qty_ticks,
                "expected_reason": step.expected_reason.value,
                "note_not_executed": step.note_not_executed,
                "executions": [
                    {
                        "event_time_ms": ex.event_time_ms,
                        "trade_id": ex.trade_id,
                        "exchange_order_id": ex.exchange_order_id,
                        "symbol_id": ex.symbol_id,
                        "side": ex.side,
                        "client_order_id": ex.client_order_id,
                        "symbol": ex.symbol,
                        "base_asset": ex.base_asset,
                        "quote_asset": ex.quote_asset,
                        "commission_asset": ex.commission_asset,
                        "last_price_ticks": ex.last_price_ticks,
                        "last_fill_qty_ticks": ex.last_fill_qty_ticks,
                        "cumulative_filled_qty_ticks": ex.cumulative_filled_qty_ticks,
                        "last_quote_qty_ticks": ex.last_quote_qty_ticks,
                        "cumulative_quote_qty_ticks": ex.cumulative_quote_qty_ticks,
                        "commission_ticks": ex.commission_ticks,
                        "expected_apply_result": ex.expected_apply_result,
                        "expected_delta_ticks": dict(ex.expected_delta_ticks),
                    }
                    for ex in step.executions
                ],
            }
            for step in result.steps
        ],
    }
