"""PLAN-10 离线纸面影子回放与观测流水线（docs/RESEARCH_EXECUTION_PLAN.md §10.2、§11、§12）。

将仓库已有的纯逻辑组件串联为一条确定性的端到端离线纸面/影子交易观测链路：
1. 点时数据门禁：``py_core.research.data_time.decision_read_verdict``（未来可用时间、
   未收盘周期、缺失真实回执一律失败关闭）与 ``find_grid_gaps`` 缺口扫描；
2. 策略因果信号：经由 ``py_core.strategies.base.checked_signals``（SAFE-05）；
3. 四维安全门禁与五态显示：``py_core.research.market_filter.derive_risk_display`` 与
   ``combine_target_weight``（``UNKNOWN`` / ``CRISIS`` 禁止新开多仓，允许风险退出）；
4. 执行规划与影子成交：``py_core.research.parity_harness.TargetPositionPlanner``
   加上可配置的保守滑点（买入向上取整、卖出向下取整）、部分成交、最小名义金额、
   资金不足（``INFEASIBLE_CAPITAL`` 保留闲置余额）及基础/报价/第三方资产手续费；
5. 三账本会计投影：``py_core.research.ledgers`` 的 ``TradingAssetAccount``（资产）、
   ``PerformanceAccount``（资金流调整单位净值与回撤）与 ``AllInCnyAccount``（CNY 综合收益）；
6. 观测对比、三态通知与断点续跑：影子 vs 参考决策/费用偏差度量、§10.2 通知记录
   （发送接收 / 平台送达 / Owner 已读 / 失败，恒定 ``grants_trading_authority=False``）、
   JSONL 导出与 ``verify_paper_restart_equivalence``。

纯离线逻辑：无网络 I/O、无交易所连接、无凭据读取、不具实盘交易授权效力（全部产物
携带 ``non_authorizing=True``）。
"""

from __future__ import annotations

import json
import math
from collections.abc import Sequence
from dataclasses import dataclass
from datetime import UTC, datetime, timedelta
from decimal import ROUND_CEILING, ROUND_FLOOR, Decimal
from enum import StrEnum
from numbers import Integral, Real
from pathlib import Path
from typing import Any

import pandas as pd

from py_core.backtests.annualization import timeframe_seconds
from py_core.manual_ohlcv import OhlcvTimeframe
from py_core.research.data_time import (
    DataTimeInfo,
    DecisionReadVerdict,
    GridIntegrityReport,
    TimeInfoQuality,
    decision_read_verdict,
    find_grid_gaps,
)
from py_core.research.ledgers import (
    AllInCnyAccount,
    FlowEvent,
    FlowEventKind,
    LedgerEvent,
    LedgerEventKind,
    PerformanceAccount,
    TradingAssetAccount,
)
from py_core.research.market_filter import (
    DimensionStatus,
    RiskDimensions,
    RiskDisplayState,
    WeightCaps,
    combine_target_weight,
    derive_risk_display,
)
from py_core.research.parity_harness import (
    BALANCE_SCALE,
    PlanReason,
    PlannedIntent,
    PlannedSide,
    PlannerConfig,
    PlannerInputs,
    TargetPositionPlanner,
    balance_to_qty_ticks,
)
from py_core.strategies.base import Strategy, checked_signals

__all__ = [
    "CnyHistoryEntry",
    "DecisionDriftEntry",
    "InMemoryNotificationSink",
    "NotificationDeliveryStage",
    "NotificationRecord",
    "PaperBar",
    "PaperReplayCheckpoint",
    "PaperReplayEngine",
    "PaperReplayResult",
    "PaperStepObservation",
    "PerfHistoryEntry",
    "ShadowDriftReport",
    "ShadowExecutionConfig",
    "ShadowFillRecord",
    "ShadowFillStatus",
    "build_paper_bars_from_strategy",
    "compare_shadow_vs_reference",
    "run_paper_replay",
    "verify_paper_restart_equivalence",
]

_BALANCE_TEN = Decimal(10) ** BALANCE_SCALE
_BALANCE_QUANT = Decimal("1e-8")
_BPS_DENOM = Decimal("10000")
_ZERO = Decimal(0)


class ShadowFillStatus(StrEnum):
    """单根 bar 在影子执行层上的处理结论。"""

    NO_INTENT = "no_intent"
    FILLED = "filled"
    PARTIALLY_FILLED = "partially_filled"
    INFEASIBLE_CAPITAL = "infeasible_capital"
    REJECTED_SAFETY_GATE = "rejected_safety_gate"
    REJECTED_DATA_TIME = "rejected_data_time"


class NotificationDeliveryStage(StrEnum):
    """规划 §10.2：通知投递三阶段状态加显式失败态。"""

    FAILED = "failed"
    PROVIDER_ACCEPTED = "provider_accepted"
    PLATFORM_DELIVERED = "platform_delivered"
    OWNER_READ = "owner_read"


def _require_utc(value: datetime, name: str) -> None:
    if value.tzinfo is None or value.utcoffset() != UTC.utcoffset(value):
        raise ValueError(f"{name} must be timezone-aware UTC, got {value!r}")


def _require_decimal_positive(value: Decimal, name: str) -> Decimal:
    if not isinstance(value, Decimal) or not value.is_finite() or value <= _ZERO:
        raise ValueError(f"{name} must be a positive finite Decimal, got {value!r}")
    return value


def _require_decimal_nonnegative(value: Decimal, name: str) -> Decimal:
    if not isinstance(value, Decimal) or not value.is_finite() or value < _ZERO:
        raise ValueError(f"{name} must be a non-negative finite Decimal, got {value!r}")
    return value


def _require_nonempty_str(value: str, name: str) -> str:
    if not isinstance(value, str) or not value.strip():
        raise ValueError(f"{name} must be a non-empty string, got {value!r}")
    return value


def _require_int_nonnegative(value: int, name: str) -> int:
    if isinstance(value, bool) or not isinstance(value, Integral) or int(value) < 0:
        raise ValueError(f"{name} must be a non-negative integer, got {value!r}")
    return int(value)


def _default_healthy_dimensions() -> RiskDimensions:
    ok = DimensionStatus(ok=True, reason="ok", since_index=0)
    return RiskDimensions(
        operational_safety=ok,
        owner_risk_budget=ok,
        market_state=ok,
        venue_asset_event=ok,
    )


def _quantize_scale(value: Decimal, scale: int, rounding: str) -> Decimal:
    quantum = Decimal(1) if scale == 0 else Decimal(1).scaleb(-scale)
    return value.quantize(quantum, rounding=rounding)


def _decimal_to_balance_ticks(value: Decimal) -> int:
    scaled = (value * _BALANCE_TEN).to_integral_value(rounding=ROUND_FLOOR)
    return int(scaled)


def _sanitize_unit_signal(value: float) -> float:
    if isinstance(value, bool) or not isinstance(value, Real):
        return 0.0
    as_float = float(value)
    if not math.isfinite(as_float):
        return 0.0
    return min(1.0, max(0.0, as_float))


@dataclass(frozen=True, slots=True)
class PaperBar:
    """纸面/影子回放的单根决策 K 线与当步运行上下文。"""

    bar_index: int
    event_time_utc: datetime
    period_end_utc: datetime
    decision_time_utc: datetime
    time_info: DataTimeInfo
    open_price: Decimal
    high_price: Decimal
    low_price: Decimal
    close_price: Decimal
    volume: Decimal
    fx_quote_to_cny: Decimal = Decimal("7.2")
    target_signal: float = 0.0
    warmup_complete: bool = True
    feed_valid: bool = True
    order_in_flight_or_unknown: bool = False
    position_consistent: bool = True
    risk_dimensions: RiskDimensions | None = None
    raw_market_state: RiskDisplayState = RiskDisplayState.NORMAL
    weight_caps: WeightCaps | None = None
    external_cost_cny: Decimal = _ZERO
    deposit_quote: Decimal = _ZERO

    def __post_init__(self) -> None:
        _require_int_nonnegative(self.bar_index, "bar_index")
        _require_utc(self.event_time_utc, "event_time_utc")
        _require_utc(self.period_end_utc, "period_end_utc")
        _require_utc(self.decision_time_utc, "decision_time_utc")
        if self.period_end_utc < self.event_time_utc:
            raise ValueError("period_end_utc must be >= event_time_utc.")
        _require_decimal_positive(self.open_price, "open_price")
        _require_decimal_positive(self.high_price, "high_price")
        _require_decimal_positive(self.low_price, "low_price")
        _require_decimal_positive(self.close_price, "close_price")
        if self.high_price < self.low_price:
            raise ValueError(f"high_price ({self.high_price}) must be >= low_price ({self.low_price}).")
        _require_decimal_nonnegative(self.volume, "volume")
        _require_decimal_positive(self.fx_quote_to_cny, "fx_quote_to_cny")
        _require_decimal_nonnegative(self.external_cost_cny, "external_cost_cny")
        _require_decimal_nonnegative(self.deposit_quote, "deposit_quote")


@dataclass(frozen=True, slots=True)
class ShadowExecutionConfig:
    """纸面影子成交、滑点、收费资产与数据门禁配置。"""

    symbol: str
    base_asset: str
    quote_asset: str
    qty_scale: int
    price_scale: int
    planner_config: PlannerConfig
    slippage_bps: Decimal = Decimal("5")
    fee_bps: Decimal = Decimal("10")
    fee_asset_override: str | None = None
    fee_asset_price_in_quote: Decimal | None = None
    fill_ratio: Decimal = Decimal("1")
    min_notional_quote: Decimal = Decimal("10")
    require_receipt: bool = False
    timeframe: OhlcvTimeframe | None = None

    def __post_init__(self) -> None:
        _require_nonempty_str(self.symbol, "symbol")
        base = _require_nonempty_str(self.base_asset, "base_asset").strip()
        quote = _require_nonempty_str(self.quote_asset, "quote_asset").strip()
        if base == quote:
            raise ValueError("base_asset and quote_asset must be distinct.")
        for name, scale in (("qty_scale", self.qty_scale), ("price_scale", self.price_scale)):
            if isinstance(scale, bool) or not isinstance(scale, Integral) or not (0 <= int(scale) <= BALANCE_SCALE):
                raise ValueError(f"{name} must be an integer in [0, {BALANCE_SCALE}], got {scale!r}")
        _require_decimal_nonnegative(self.slippage_bps, "slippage_bps")
        if self.slippage_bps >= _BPS_DENOM:
            raise ValueError(f"slippage_bps must be < 10000, got {self.slippage_bps!r}")
        _require_decimal_nonnegative(self.fee_bps, "fee_bps")
        if self.fee_bps >= _BPS_DENOM:
            raise ValueError(f"fee_bps must be < 10000, got {self.fee_bps!r}")
        _require_decimal_positive(self.fill_ratio, "fill_ratio")
        if self.fill_ratio > Decimal("1"):
            raise ValueError(f"fill_ratio must be <= 1, got {self.fill_ratio!r}")
        _require_decimal_nonnegative(self.min_notional_quote, "min_notional_quote")
        if self.fee_asset_override is not None:
            fee_asset = _require_nonempty_str(self.fee_asset_override, "fee_asset_override").strip()
            if self.fee_asset_price_in_quote is None:
                raise ValueError("fee_asset_price_in_quote is required when fee_asset_override is set.")
            _require_decimal_positive(self.fee_asset_price_in_quote, "fee_asset_price_in_quote")
            if fee_asset in (base, quote):
                raise ValueError("fee_asset_override should be a third-party fee asset distinct from base/quote.")


@dataclass(frozen=True, slots=True)
class ShadowFillRecord:
    """单步影子成交或拒绝明细。"""

    event_id: str
    bar_index: int
    side: PlannedSide
    status: ShadowFillStatus
    planned_qty_ticks: int
    filled_qty_ticks: int
    reference_price: Decimal
    execution_price: Decimal
    notional_quote: Decimal
    fee_asset: str | None
    fee_quantity: Decimal
    fee_quote_equiv: Decimal
    slippage_cost_quote: Decimal
    reason: str


@dataclass(frozen=True, slots=True)
class NotificationRecord:
    """规划 §10.2 通知可观测记录：三阶段状态恒定不授予交易权限。"""

    notification_id: str
    bar_index: int
    timestamp_utc: datetime
    channel: str
    severity: str
    category: str
    summary: str
    provider_accepted: bool
    platform_delivered: bool
    owner_read: bool
    failure_reason: str | None = None
    grants_trading_authority: bool = False

    def __post_init__(self) -> None:
        _require_nonempty_str(self.notification_id, "notification_id")
        _require_int_nonnegative(self.bar_index, "bar_index")
        _require_utc(self.timestamp_utc, "timestamp_utc")
        _require_nonempty_str(self.channel, "channel")
        _require_nonempty_str(self.severity, "severity")
        _require_nonempty_str(self.category, "category")
        if self.grants_trading_authority:
            raise ValueError("notifications must never grant trading authority (§10.2).")
        if self.owner_read and not self.platform_delivered:
            raise ValueError("owner_read requires platform_delivered.")
        if self.platform_delivered and not self.provider_accepted:
            raise ValueError("platform_delivered requires provider_accepted.")
        if self.failure_reason is not None and self.owner_read:
            raise ValueError("a failed notification cannot be marked owner_read.")

    @property
    def stage(self) -> NotificationDeliveryStage:
        if self.failure_reason is not None or not self.provider_accepted:
            return NotificationDeliveryStage.FAILED
        if self.owner_read:
            return NotificationDeliveryStage.OWNER_READ
        if self.platform_delivered:
            return NotificationDeliveryStage.PLATFORM_DELIVERED
        return NotificationDeliveryStage.PROVIDER_ACCEPTED


class InMemoryNotificationSink:
    """离线通知采集器，模拟接受、平台送达、Owner 已读与独立失败注入。"""

    def __init__(
        self,
        *,
        default_channel: str = "feishu",
        auto_deliver: bool = True,
        fail_provider_categories: frozenset[str] = frozenset(),
        fail_delivery_categories: frozenset[str] = frozenset(),
    ) -> None:
        self._default_channel = _require_nonempty_str(default_channel, "default_channel")
        self._auto_deliver = auto_deliver
        self._fail_provider_categories = fail_provider_categories
        self._fail_delivery_categories = fail_delivery_categories
        self._records: list[NotificationRecord] = []
        self._index_by_id: dict[str, int] = {}

    def emit(
        self,
        bar_index: int,
        timestamp_utc: datetime,
        severity: str,
        category: str,
        summary: str,
        *,
        channel: str | None = None,
    ) -> NotificationRecord:
        notif_id = f"notif-{len(self._records) + 1:06d}"
        chosen_channel = self._default_channel if channel is None else channel
        if category in self._fail_provider_categories:
            rec = NotificationRecord(
                notification_id=notif_id,
                bar_index=bar_index,
                timestamp_utc=timestamp_utc,
                channel=chosen_channel,
                severity=severity,
                category=category,
                summary=summary,
                provider_accepted=False,
                platform_delivered=False,
                owner_read=False,
                failure_reason="provider_rejected_or_timeout",
            )
        elif category in self._fail_delivery_categories:
            rec = NotificationRecord(
                notification_id=notif_id,
                bar_index=bar_index,
                timestamp_utc=timestamp_utc,
                channel=chosen_channel,
                severity=severity,
                category=category,
                summary=summary,
                provider_accepted=True,
                platform_delivered=False,
                owner_read=False,
                failure_reason="platform_delivery_failed",
            )
        else:
            rec = NotificationRecord(
                notification_id=notif_id,
                bar_index=bar_index,
                timestamp_utc=timestamp_utc,
                channel=chosen_channel,
                severity=severity,
                category=category,
                summary=summary,
                provider_accepted=True,
                platform_delivered=self._auto_deliver,
                owner_read=False,
                failure_reason=None,
            )
        self._index_by_id[notif_id] = len(self._records)
        self._records.append(rec)
        return rec

    def mark_delivered(self, notification_id: str) -> NotificationRecord:
        idx = self._lookup_index(notification_id)
        cur = self._records[idx]
        if cur.failure_reason is not None or not cur.provider_accepted:
            raise ValueError(f"cannot mark failed notification {notification_id!r} as delivered.")
        updated = NotificationRecord(
            notification_id=cur.notification_id,
            bar_index=cur.bar_index,
            timestamp_utc=cur.timestamp_utc,
            channel=cur.channel,
            severity=cur.severity,
            category=cur.category,
            summary=cur.summary,
            provider_accepted=True,
            platform_delivered=True,
            owner_read=cur.owner_read,
            failure_reason=None,
        )
        self._records[idx] = updated
        return updated

    def mark_owner_read(self, notification_id: str) -> NotificationRecord:
        idx = self._lookup_index(notification_id)
        cur = self._records[idx]
        if not cur.platform_delivered:
            raise ValueError(f"cannot mark undelivered notification {notification_id!r} as owner_read.")
        updated = NotificationRecord(
            notification_id=cur.notification_id,
            bar_index=cur.bar_index,
            timestamp_utc=cur.timestamp_utc,
            channel=cur.channel,
            severity=cur.severity,
            category=cur.category,
            summary=cur.summary,
            provider_accepted=True,
            platform_delivered=True,
            owner_read=True,
            failure_reason=None,
        )
        self._records[idx] = updated
        return updated

    def records(self) -> tuple[NotificationRecord, ...]:
        return tuple(self._records)

    def _lookup_index(self, notification_id: str) -> int:
        if notification_id not in self._index_by_id:
            raise KeyError(f"unknown notification_id {notification_id!r}")
        return self._index_by_id[notification_id]


@dataclass(frozen=True, slots=True)
class PaperStepObservation:
    """单根 bar 的完整可观测状态（供漂移比对与 JSONL 导出）。"""

    bar_index: int
    decision_time_utc: datetime
    read_verdict: DecisionReadVerdict
    risk_display: RiskDisplayState
    new_risk_allowed: bool
    effective_target_signal: float
    planned_intent: PlannedIntent
    fill: ShadowFillRecord
    base_available: Decimal
    quote_available: Decimal
    valuation_quote: Decimal
    valuation_cny: Decimal
    nav: Decimal | None
    drawdown: Decimal | None

    def to_json_dict(self) -> dict[str, Any]:
        return {
            "bar_index": self.bar_index,
            "decision_time_utc": self.decision_time_utc.isoformat(),
            "read_verdict": self.read_verdict.value,
            "risk_display": self.risk_display.value,
            "new_risk_allowed": self.new_risk_allowed,
            "effective_target_signal": self.effective_target_signal,
            "planned_side": self.planned_intent.side.value,
            "planned_qty_ticks": self.planned_intent.qty_ticks,
            "planned_reason": self.planned_intent.reason.value,
            "fill_event_id": self.fill.event_id,
            "fill_status": self.fill.status.value,
            "filled_qty_ticks": self.fill.filled_qty_ticks,
            "reference_price": str(self.fill.reference_price),
            "execution_price": str(self.fill.execution_price),
            "notional_quote": str(self.fill.notional_quote),
            "fee_asset": self.fill.fee_asset,
            "fee_quantity": str(self.fill.fee_quantity),
            "fee_quote_equiv": str(self.fill.fee_quote_equiv),
            "slippage_cost_quote": str(self.fill.slippage_cost_quote),
            "base_available": str(self.base_available),
            "quote_available": str(self.quote_available),
            "valuation_quote": str(self.valuation_quote),
            "valuation_cny": str(self.valuation_cny),
            "nav": None if self.nav is None else str(self.nav),
            "drawdown": None if self.drawdown is None else str(self.drawdown),
        }


@dataclass(frozen=True, slots=True)
class PerfHistoryEntry:
    """绩效账重放日志条目（通过公开 API 精确恢复高水位与份额）。"""

    kind: str  # "flow" | "mark"
    flow: FlowEvent | None = None
    valuation: Decimal | None = None


@dataclass(frozen=True, slots=True)
class CnyHistoryEntry:
    """CNY 综合账重放日志条目。"""

    kind: str  # "deposit" | "withdrawal" | "external_cost" | "mark"
    event_id: str | None = None
    amount_cny: Decimal | None = None
    valuation_cny: Decimal | None = None


@dataclass(frozen=True, slots=True)
class PaperReplayCheckpoint:
    """断点续跑状态快照（不含任何私钥或授权凭据）。"""

    last_bar_index: int
    last_cooldown_trigger_bar: int | None
    asset_events: tuple[LedgerEvent, ...]
    perf_history: tuple[PerfHistoryEntry, ...]
    cny_history: tuple[CnyHistoryEntry, ...]
    next_event_seq: int


@dataclass(frozen=True, slots=True)
class DecisionDriftEntry:
    """单根 bar 上影子执行相对参考路径的决策/成交差异。"""

    bar_index: int
    shadow_side: PlannedSide
    reference_side: PlannedSide
    shadow_filled_qty_ticks: int
    reference_filled_qty_ticks: int
    shadow_status: ShadowFillStatus
    reference_status: ShadowFillStatus
    fee_diff_quote: Decimal
    slippage_diff_quote: Decimal


@dataclass(frozen=True, slots=True)
class ShadowDriftReport:
    """影子 vs 参考路径的累计决策与执行偏差汇总。"""

    total_bars: int
    diverged_steps: tuple[DecisionDriftEntry, ...]
    shadow_total_fee_quote: Decimal
    reference_total_fee_quote: Decimal
    shadow_total_slippage_quote: Decimal
    reference_total_slippage_quote: Decimal
    final_valuation_diff_quote: Decimal
    all_in_pnl_diff_cny: Decimal | None
    non_authorizing: bool = True


@dataclass(frozen=True, slots=True)
class PaperReplayResult:
    """一次完整纸面影子回放的不可变观测产物。"""

    observations: tuple[PaperStepObservation, ...]
    notifications: tuple[NotificationRecord, ...]
    grid_report: GridIntegrityReport | None
    final_balances: dict[str, Decimal]
    final_nav: Decimal | None
    final_drawdown: Decimal | None
    cny_summary: dict[str, Decimal | None]
    checkpoint: PaperReplayCheckpoint
    non_authorizing: bool = True

    def export_jsonl(self, path: Path) -> int:
        """按行写出全部步观测记录为 JSONL，返回写入行数。"""
        path.parent.mkdir(parents=True, exist_ok=True)
        lines = [json.dumps(obs.to_json_dict(), ensure_ascii=False) for obs in self.observations]
        content = "\n".join(lines) + ("\n" if lines else "")
        path.write_text(content, encoding="utf-8")
        return len(lines)


class PaperReplayEngine:
    """逐 bar 推进的有状态纸面影子回放引擎，支持无损检查点恢复。"""

    def __init__(
        self,
        config: ShadowExecutionConfig,
        *,
        initial_quote_deposit: Decimal,
        initial_fx_quote_to_cny: Decimal = Decimal("7.2"),
        initial_fee_asset_deposit: Decimal = _ZERO,
        notification_sink: InMemoryNotificationSink | None = None,
    ) -> None:
        _require_decimal_positive(initial_quote_deposit, "initial_quote_deposit")
        _require_decimal_positive(initial_fx_quote_to_cny, "initial_fx_quote_to_cny")
        _require_decimal_nonnegative(initial_fee_asset_deposit, "initial_fee_asset_deposit")

        self._config = config
        self._planner = TargetPositionPlanner(config.planner_config)
        self._asset_account = TradingAssetAccount()
        self._perf_account = PerformanceAccount()
        self._cny_account = AllInCnyAccount()
        self._sink = notification_sink if notification_sink is not None else InMemoryNotificationSink()

        self._asset_events: list[LedgerEvent] = []
        self._perf_history: list[PerfHistoryEntry] = []
        self._cny_history: list[CnyHistoryEntry] = []
        self._next_seq = 1
        self._last_bar_index = -1
        self._last_cooldown_trigger_bar: int | None = None

        self._apply_asset_event(
            LedgerEvent(
                event_id="init-quote-deposit",
                kind=LedgerEventKind.DEPOSIT,
                asset=config.quote_asset,
                quantity=initial_quote_deposit,
            )
        )
        initial_val_quote = initial_quote_deposit
        if initial_fee_asset_deposit > _ZERO:
            if config.fee_asset_override is None or config.fee_asset_price_in_quote is None:
                raise ValueError("initial_fee_asset_deposit requires config.fee_asset_override.")
            self._apply_asset_event(
                LedgerEvent(
                    event_id="init-fee-deposit",
                    kind=LedgerEventKind.DEPOSIT,
                    asset=config.fee_asset_override,
                    quantity=initial_fee_asset_deposit,
                )
            )
            initial_val_quote += initial_fee_asset_deposit * config.fee_asset_price_in_quote

        self._apply_perf_flow(FlowEvent(event_id="init-flow", kind=FlowEventKind.DEPOSIT, quantity=initial_val_quote))
        initial_val_cny = initial_val_quote * initial_fx_quote_to_cny
        self._apply_cny_deposit("init-cny-deposit", initial_val_cny)
        self._apply_cny_mark(initial_val_cny)

    @classmethod
    def _empty(
        cls,
        config: ShadowExecutionConfig,
        *,
        notification_sink: InMemoryNotificationSink | None = None,
    ) -> PaperReplayEngine:
        instance = cls.__new__(cls)
        instance._config = config
        instance._planner = TargetPositionPlanner(config.planner_config)
        instance._asset_account = TradingAssetAccount()
        instance._perf_account = PerformanceAccount()
        instance._cny_account = AllInCnyAccount()
        instance._sink = notification_sink if notification_sink is not None else InMemoryNotificationSink()
        instance._asset_events = []
        instance._perf_history = []
        instance._cny_history = []
        instance._next_seq = 1
        instance._last_bar_index = -1
        instance._last_cooldown_trigger_bar = None
        return instance

    @classmethod
    def from_checkpoint(
        cls,
        checkpoint: PaperReplayCheckpoint,
        config: ShadowExecutionConfig,
        *,
        notification_sink: InMemoryNotificationSink | None = None,
    ) -> PaperReplayEngine:
        """从不可变检查点精确恢复三账本与规划器冷却期。"""
        engine = cls._empty(config, notification_sink=notification_sink)
        for ev in checkpoint.asset_events:
            engine._apply_asset_event(ev)
        for entry in checkpoint.perf_history:
            if entry.kind == "flow" and entry.flow is not None:
                engine._apply_perf_flow(entry.flow)
            elif entry.kind == "mark" and entry.valuation is not None:
                engine._apply_perf_mark(entry.valuation)
            else:
                raise ValueError(f"invalid PerfHistoryEntry in checkpoint: {entry!r}")
        for cny_entry in checkpoint.cny_history:
            if cny_entry.kind == "deposit" and cny_entry.event_id is not None and cny_entry.amount_cny is not None:
                engine._apply_cny_deposit(cny_entry.event_id, cny_entry.amount_cny)
            elif cny_entry.kind == "external_cost" and cny_entry.event_id is not None and cny_entry.amount_cny is not None:
                engine._apply_cny_external_cost(cny_entry.event_id, cny_entry.amount_cny)
            elif cny_entry.kind == "mark" and cny_entry.valuation_cny is not None:
                engine._apply_cny_mark(cny_entry.valuation_cny)
            else:
                raise ValueError(f"invalid CnyHistoryEntry in checkpoint: {cny_entry!r}")
        if checkpoint.last_cooldown_trigger_bar is not None:
            engine._planner.note_not_executed(checkpoint.last_cooldown_trigger_bar)
            engine._last_cooldown_trigger_bar = checkpoint.last_cooldown_trigger_bar
        engine._last_bar_index = checkpoint.last_bar_index
        engine._next_seq = checkpoint.next_event_seq
        return engine

    def checkpoint(self) -> PaperReplayCheckpoint:
        return PaperReplayCheckpoint(
            last_bar_index=self._last_bar_index,
            last_cooldown_trigger_bar=self._last_cooldown_trigger_bar,
            asset_events=tuple(self._asset_events),
            perf_history=tuple(self._perf_history),
            cny_history=tuple(self._cny_history),
            next_event_seq=self._next_seq,
        )

    @property
    def notifications(self) -> InMemoryNotificationSink:
        return self._sink

    def step(self, bar: PaperBar) -> PaperStepObservation:
        """按固定安全门禁顺序推进一根 K 线并更新三账本。"""
        if bar.bar_index <= self._last_bar_index:
            raise ValueError(
                f"bar_index must strictly increase (last={self._last_bar_index}, got={bar.bar_index})."
            )
        self._last_bar_index = bar.bar_index

        if bar.deposit_quote > _ZERO:
            pre_deposit_val = self._compute_valuation_quote(bar.close_price)
            self._apply_perf_mark(pre_deposit_val)
            dep_seq = self._alloc_seq()
            self._apply_asset_event(
                LedgerEvent(
                    event_id=f"bar-{bar.bar_index}-deposit-{dep_seq}",
                    kind=LedgerEventKind.DEPOSIT,
                    asset=self._config.quote_asset,
                    quantity=bar.deposit_quote,
                )
            )
            self._apply_perf_flow(
                FlowEvent(
                    event_id=f"bar-{bar.bar_index}-flow-{dep_seq}",
                    kind=FlowEventKind.DEPOSIT,
                    quantity=bar.deposit_quote,
                )
            )
            self._apply_cny_deposit(
                f"bar-{bar.bar_index}-cny-deposit-{dep_seq}",
                bar.deposit_quote * bar.fx_quote_to_cny,
            )

        if bar.external_cost_cny > _ZERO:
            cost_seq = self._alloc_seq()
            self._apply_cny_external_cost(f"bar-{bar.bar_index}-extcost-{cost_seq}", bar.external_cost_cny)

        dims = bar.risk_dimensions if bar.risk_dimensions is not None else _default_healthy_dimensions()
        risk_display, risk_gate = derive_risk_display(dims, raw_market_state=bar.raw_market_state)
        new_risk_allowed = risk_gate > 0.0

        verdict = decision_read_verdict(
            bar.time_info,
            bar.decision_time_utc,
            require_receipt=self._config.require_receipt,
            period_end_utc=bar.period_end_utc,
        )
        if verdict is not DecisionReadVerdict.READABLE:
            self._sink.emit(
                bar.bar_index,
                bar.decision_time_utc,
                "warning",
                "data_time_rejected",
                f"bar {bar.bar_index} rejected by point-in-time gate: {verdict.value}",
            )
            intent = PlannedIntent(PlannedSide.NONE, 0, PlanReason.FEED_INVALID)
            fill = self._make_noop_fill(
                bar,
                PlannedSide.NONE,
                0,
                ShadowFillStatus.REJECTED_DATA_TIME,
                verdict.value,
            )
            return self._finalize_observation(bar, verdict, risk_display, new_risk_allowed, 0.0, intent, fill)

        signal = _sanitize_unit_signal(bar.target_signal)
        if bar.weight_caps is not None:
            signal = min(signal, combine_target_weight(bar.weight_caps))

        balances = self._asset_account.state()
        base_avail = balances.available(self._config.base_asset)
        base_ticks = balance_to_qty_ticks(_decimal_to_balance_ticks(base_avail), self._config.qty_scale)
        base_ticks_nonneg = 0 if base_ticks is None else base_ticks

        intent = self._planner.plan(
            PlannerInputs(
                target_signal=signal,
                base_total_ticks=base_ticks_nonneg,
                base_free_ticks=base_ticks_nonneg,
                bar_index=bar.bar_index,
                feed_valid=bar.feed_valid,
                warmup_complete=bar.warmup_complete,
                order_in_flight_or_unknown=bar.order_in_flight_or_unknown,
                position_consistent=bar.position_consistent,
            )
        )

        if not intent.has_intent:
            fill = self._make_noop_fill(
                bar,
                intent.side,
                0,
                ShadowFillStatus.NO_INTENT,
                intent.reason.value,
            )
            return self._finalize_observation(bar, verdict, risk_display, new_risk_allowed, signal, intent, fill)

        if intent.side is PlannedSide.BUY and not new_risk_allowed:
            self._trigger_cooldown(bar.bar_index)
            self._sink.emit(
                bar.bar_index,
                bar.decision_time_utc,
                "critical",
                "safety_gate_blocked",
                f"BUY intent blocked on bar {bar.bar_index} with risk_display={risk_display.value}",
            )
            fill = self._make_noop_fill(
                bar,
                intent.side,
                intent.qty_ticks,
                ShadowFillStatus.REJECTED_SAFETY_GATE,
                f"blocked_by_{risk_display.value}",
            )
            return self._finalize_observation(bar, verdict, risk_display, new_risk_allowed, signal, intent, fill)

        fill = self._execute_shadow_fill(bar, intent)
        return self._finalize_observation(bar, verdict, risk_display, new_risk_allowed, signal, intent, fill)

    def _execute_shadow_fill(self, bar: PaperBar, intent: PlannedIntent) -> ShadowFillRecord:
        cfg = self._config
        step_size = cfg.planner_config.step_size_ticks
        min_qty = cfg.planner_config.min_qty_ticks

        raw_partial = (Decimal(intent.qty_ticks) * cfg.fill_ratio).to_integral_value(rounding=ROUND_FLOOR)
        raw_ticks = int(raw_partial)
        if raw_ticks < min_qty:
            exec_ticks = 0
        else:
            exec_ticks = min_qty + ((raw_ticks - min_qty) // step_size) * step_size

        if exec_ticks <= 0:
            self._trigger_cooldown(bar.bar_index)
            self._sink.emit(
                bar.bar_index,
                bar.decision_time_utc,
                "warning",
                "infeasible_capital",
                f"bar {bar.bar_index} fill_ratio reduced qty below min_qty_ticks",
            )
            return self._make_noop_fill(bar, intent.side, intent.qty_ticks, ShadowFillStatus.INFEASIBLE_CAPITAL, "below_min_qty")

        slip_factor = cfg.slippage_bps / _BPS_DENOM
        if intent.side is PlannedSide.BUY:
            raw_price = bar.close_price * (Decimal(1) + slip_factor)
            exec_price = _quantize_scale(raw_price, cfg.price_scale, ROUND_CEILING)
            notional_round = ROUND_CEILING
        else:
            raw_price = bar.close_price * (Decimal(1) - slip_factor)
            exec_price = _quantize_scale(raw_price, cfg.price_scale, ROUND_FLOOR)
            notional_round = ROUND_FLOOR

        qty = Decimal(exec_ticks).scaleb(-cfg.qty_scale)
        notional_quote = (qty * exec_price).quantize(_BALANCE_QUANT, rounding=notional_round)
        if exec_price <= _ZERO or notional_quote < cfg.min_notional_quote:
            self._trigger_cooldown(bar.bar_index)
            self._sink.emit(
                bar.bar_index,
                bar.decision_time_utc,
                "warning",
                "infeasible_capital",
                f"bar {bar.bar_index} notional {notional_quote} < min_notional_quote {cfg.min_notional_quote}",
            )
            return self._make_noop_fill(bar, intent.side, intent.qty_ticks, ShadowFillStatus.INFEASIBLE_CAPITAL, "below_min_notional")

        fee_asset: str | None = None
        fee_qty = _ZERO
        fee_quote_equiv = _ZERO
        if cfg.fee_bps > _ZERO:
            fee_rate = cfg.fee_bps / _BPS_DENOM
            if cfg.fee_asset_override is not None and cfg.fee_asset_price_in_quote is not None:
                fee_asset = cfg.fee_asset_override
                fee_quote_equiv = (notional_quote * fee_rate).quantize(_BALANCE_QUANT, rounding=ROUND_CEILING)
                fee_qty = (fee_quote_equiv / cfg.fee_asset_price_in_quote).quantize(_BALANCE_QUANT, rounding=ROUND_CEILING)
            elif intent.side is PlannedSide.BUY:
                fee_asset = cfg.base_asset
                fee_qty = (qty * fee_rate).quantize(_BALANCE_QUANT, rounding=ROUND_CEILING)
                fee_quote_equiv = (fee_qty * exec_price).quantize(_BALANCE_QUANT, rounding=ROUND_CEILING)
            else:
                fee_asset = cfg.quote_asset
                fee_qty = (notional_quote * fee_rate).quantize(_BALANCE_QUANT, rounding=ROUND_CEILING)
                fee_quote_equiv = fee_qty

        balances = self._asset_account.state()
        insufficient = False
        if intent.side is PlannedSide.BUY and balances.available(cfg.quote_asset) < notional_quote:
            insufficient = True
        elif intent.side is PlannedSide.SELL and balances.available(cfg.base_asset) < qty:
            insufficient = True
        elif fee_asset is not None and cfg.fee_asset_override is not None and balances.available(fee_asset) < fee_qty:
            insufficient = True

        if insufficient:
            self._trigger_cooldown(bar.bar_index)
            self._sink.emit(
                bar.bar_index,
                bar.decision_time_utc,
                "warning",
                "infeasible_capital",
                f"bar {bar.bar_index} insufficient balance for {intent.side.value}",
            )
            return self._make_noop_fill(bar, intent.side, intent.qty_ticks, ShadowFillStatus.INFEASIBLE_CAPITAL, "insufficient_balance")

        event_id = f"shadow-{bar.bar_index}-{self._alloc_seq()}"
        kind = LedgerEventKind.BUY_FILL if intent.side is PlannedSide.BUY else LedgerEventKind.SELL_FILL
        applied_fee_asset = fee_asset if fee_qty > _ZERO else None
        applied_fee_qty = fee_qty if fee_qty > _ZERO else None
        ledger_event = LedgerEvent(
            event_id=event_id,
            kind=kind,
            asset=cfg.base_asset,
            asset_quantity=qty,
            counter_asset=cfg.quote_asset,
            counter_quantity=notional_quote,
            fee_asset=applied_fee_asset,
            fee_quantity=applied_fee_qty,
        )
        self._apply_asset_event(ledger_event)

        slippage_cost = (abs(exec_price - bar.close_price) * qty).quantize(_BALANCE_QUANT, rounding=ROUND_CEILING)
        status = ShadowFillStatus.FILLED if exec_ticks == intent.qty_ticks else ShadowFillStatus.PARTIALLY_FILLED
        return ShadowFillRecord(
            event_id=event_id,
            bar_index=bar.bar_index,
            side=intent.side,
            status=status,
            planned_qty_ticks=intent.qty_ticks,
            filled_qty_ticks=exec_ticks,
            reference_price=bar.close_price,
            execution_price=exec_price,
            notional_quote=notional_quote,
            fee_asset=applied_fee_asset,
            fee_quantity=fee_qty,
            fee_quote_equiv=fee_quote_equiv,
            slippage_cost_quote=slippage_cost,
            reason=status.value,
        )

    def _make_noop_fill(
        self,
        bar: PaperBar,
        side: PlannedSide,
        planned_qty_ticks: int,
        status: ShadowFillStatus,
        reason: str,
    ) -> ShadowFillRecord:
        return ShadowFillRecord(
            event_id=f"noop-{bar.bar_index}-{self._alloc_seq()}",
            bar_index=bar.bar_index,
            side=side,
            status=status,
            planned_qty_ticks=planned_qty_ticks,
            filled_qty_ticks=0,
            reference_price=bar.close_price,
            execution_price=bar.close_price,
            notional_quote=_ZERO,
            fee_asset=None,
            fee_quantity=_ZERO,
            fee_quote_equiv=_ZERO,
            slippage_cost_quote=_ZERO,
            reason=reason,
        )

    def _finalize_observation(
        self,
        bar: PaperBar,
        verdict: DecisionReadVerdict,
        risk_display: RiskDisplayState,
        new_risk_allowed: bool,
        signal: float,
        intent: PlannedIntent,
        fill: ShadowFillRecord,
    ) -> PaperStepObservation:
        valuation_quote = self._compute_valuation_quote(bar.close_price)
        valuation_cny = valuation_quote * bar.fx_quote_to_cny
        self._apply_perf_mark(valuation_quote)
        self._apply_cny_mark(valuation_cny)
        balances = self._asset_account.state()
        return PaperStepObservation(
            bar_index=bar.bar_index,
            decision_time_utc=bar.decision_time_utc,
            read_verdict=verdict,
            risk_display=risk_display,
            new_risk_allowed=new_risk_allowed,
            effective_target_signal=signal,
            planned_intent=intent,
            fill=fill,
            base_available=balances.available(self._config.base_asset),
            quote_available=balances.available(self._config.quote_asset),
            valuation_quote=valuation_quote,
            valuation_cny=valuation_cny,
            nav=self._perf_account.nav(),
            drawdown=self._perf_account.drawdown(),
        )

    def _compute_valuation_quote(self, close_price: Decimal) -> Decimal:
        balances = self._asset_account.state()
        val = balances.available(self._config.quote_asset) + balances.available(self._config.base_asset) * close_price
        if self._config.fee_asset_override is not None and self._config.fee_asset_price_in_quote is not None:
            val += balances.available(self._config.fee_asset_override) * self._config.fee_asset_price_in_quote
        return val

    def _trigger_cooldown(self, bar_index: int) -> None:
        self._planner.note_not_executed(bar_index)
        self._last_cooldown_trigger_bar = bar_index

    def _alloc_seq(self) -> int:
        seq = self._next_seq
        self._next_seq += 1
        return seq

    def _apply_asset_event(self, event: LedgerEvent) -> None:
        self._asset_account.apply(event)
        self._asset_events.append(event)

    def _apply_perf_flow(self, flow: FlowEvent) -> None:
        self._perf_account.apply_flow(flow)
        self._perf_history.append(PerfHistoryEntry(kind="flow", flow=flow))

    def _apply_perf_mark(self, valuation: Decimal) -> None:
        self._perf_account.mark(valuation)
        self._perf_history.append(PerfHistoryEntry(kind="mark", valuation=valuation))

    def _apply_cny_deposit(self, event_id: str, amount_cny: Decimal) -> None:
        self._cny_account.record_deposit(event_id, amount_cny)
        self._cny_history.append(CnyHistoryEntry(kind="deposit", event_id=event_id, amount_cny=amount_cny))

    def _apply_cny_external_cost(self, event_id: str, amount_cny: Decimal) -> None:
        self._cny_account.record_external_cost(event_id, amount_cny)
        self._cny_history.append(CnyHistoryEntry(kind="external_cost", event_id=event_id, amount_cny=amount_cny))

    def _apply_cny_mark(self, valuation_cny: Decimal) -> None:
        self._cny_account.mark_total_value_cny(valuation_cny)
        self._cny_history.append(CnyHistoryEntry(kind="mark", valuation_cny=valuation_cny))

    def result(
        self,
        observations: tuple[PaperStepObservation, ...],
        grid_report: GridIntegrityReport | None,
    ) -> PaperReplayResult:
        return PaperReplayResult(
            observations=observations,
            notifications=self._sink.records(),
            grid_report=grid_report,
            final_balances=dict(self._asset_account.state().balances),
            final_nav=self._perf_account.nav(),
            final_drawdown=self._perf_account.drawdown(),
            cny_summary=self._cny_account.summary(),
            checkpoint=self.checkpoint(),
        )


def run_paper_replay(
    bars: Sequence[PaperBar],
    config: ShadowExecutionConfig,
    *,
    initial_quote_deposit: Decimal,
    initial_fx_quote_to_cny: Decimal = Decimal("7.2"),
    initial_fee_asset_deposit: Decimal = _ZERO,
    notification_sink: InMemoryNotificationSink | None = None,
) -> PaperReplayResult:
    """运行整段离线纸面影子回放并返回不可变观测产物。"""
    engine = PaperReplayEngine(
        config,
        initial_quote_deposit=initial_quote_deposit,
        initial_fx_quote_to_cny=initial_fx_quote_to_cny,
        initial_fee_asset_deposit=initial_fee_asset_deposit,
        notification_sink=notification_sink,
    )
    return _drive_engine(engine, bars, config)


def _drive_engine(
    engine: PaperReplayEngine,
    bars: Sequence[PaperBar],
    config: ShadowExecutionConfig,
    *,
    gap_source_bars: Sequence[PaperBar] | None = None,
) -> PaperReplayResult:
    observations = tuple(engine.step(bar) for bar in bars)
    grid_report: GridIntegrityReport | None = None
    scan_bars = bars if gap_source_bars is None else gap_source_bars
    if config.timeframe is not None and scan_bars:
        grid_report = find_grid_gaps([b.time_info for b in scan_bars], config.timeframe)
        if (
            grid_report.gaps
            or grid_report.duplicate_event_times
            or grid_report.non_monotonic_indices
            or grid_report.non_utc_indices
        ):
            last_bar = bars[-1] if bars else scan_bars[-1]
            engine.notifications.emit(
                last_bar.bar_index,
                last_bar.decision_time_utc,
                "warning",
                "grid_gap_detected",
                (
                    f"grid gaps={len(grid_report.gaps)} "
                    f"duplicates={len(grid_report.duplicate_event_times)} "
                    f"non_monotonic={len(grid_report.non_monotonic_indices)}"
                ),
            )
    return engine.result(observations, grid_report)


def compare_shadow_vs_reference(
    shadow: PaperReplayResult,
    reference: PaperReplayResult,
) -> ShadowDriftReport:
    """对照影子运行与无滑点/参考回放，输出每步决策/成交差异与累计成本偏差。"""
    s_obs = shadow.observations
    r_obs = reference.observations
    if len(s_obs) != len(r_obs):
        raise ValueError(f"observation length mismatch: shadow={len(s_obs)} reference={len(r_obs)}.")

    diverged: list[DecisionDriftEntry] = []
    shadow_fee = _ZERO
    ref_fee = _ZERO
    shadow_slip = _ZERO
    ref_slip = _ZERO

    for s_step, r_step in zip(s_obs, r_obs, strict=True):
        if s_step.bar_index != r_step.bar_index:
            raise ValueError(f"bar_index mismatch: shadow={s_step.bar_index} reference={r_step.bar_index}.")
        shadow_fee += s_step.fill.fee_quote_equiv
        ref_fee += r_step.fill.fee_quote_equiv
        shadow_slip += s_step.fill.slippage_cost_quote
        ref_slip += r_step.fill.slippage_cost_quote

        if (
            s_step.planned_intent.side is not r_step.planned_intent.side
            or s_step.fill.filled_qty_ticks != r_step.fill.filled_qty_ticks
            or s_step.fill.status is not r_step.fill.status
        ):
            diverged.append(
                DecisionDriftEntry(
                    bar_index=s_step.bar_index,
                    shadow_side=s_step.planned_intent.side,
                    reference_side=r_step.planned_intent.side,
                    shadow_filled_qty_ticks=s_step.fill.filled_qty_ticks,
                    reference_filled_qty_ticks=r_step.fill.filled_qty_ticks,
                    shadow_status=s_step.fill.status,
                    reference_status=r_step.fill.status,
                    fee_diff_quote=s_step.fill.fee_quote_equiv - r_step.fill.fee_quote_equiv,
                    slippage_diff_quote=s_step.fill.slippage_cost_quote - r_step.fill.slippage_cost_quote,
                )
            )

    final_val_diff = (s_obs[-1].valuation_quote - r_obs[-1].valuation_quote) if s_obs else _ZERO
    s_allin = shadow.cny_summary.get("all_in_pnl_cny")
    r_allin = reference.cny_summary.get("all_in_pnl_cny")
    allin_diff = (s_allin - r_allin) if (s_allin is not None and r_allin is not None) else None

    return ShadowDriftReport(
        total_bars=len(s_obs),
        diverged_steps=tuple(diverged),
        shadow_total_fee_quote=shadow_fee,
        reference_total_fee_quote=ref_fee,
        shadow_total_slippage_quote=shadow_slip,
        reference_total_slippage_quote=ref_slip,
        final_valuation_diff_quote=final_val_diff,
        all_in_pnl_diff_cny=allin_diff,
    )


def verify_paper_restart_equivalence(
    bars: Sequence[PaperBar],
    split_index: int,
    config: ShadowExecutionConfig,
    *,
    initial_quote_deposit: Decimal,
    initial_fx_quote_to_cny: Decimal = Decimal("7.2"),
    initial_fee_asset_deposit: Decimal = _ZERO,
) -> bool:
    """验证检查点重启续跑与不中断连续运行的状态及结果逐字段一致。"""
    if isinstance(split_index, bool) or not isinstance(split_index, Integral) or not (1 <= int(split_index) < len(bars)):
        raise ValueError(f"split_index must be in [1, {len(bars) - 1}], got {split_index!r}")
    split = int(split_index)

    full = run_paper_replay(
        bars,
        config,
        initial_quote_deposit=initial_quote_deposit,
        initial_fx_quote_to_cny=initial_fx_quote_to_cny,
        initial_fee_asset_deposit=initial_fee_asset_deposit,
    )

    first_half = run_paper_replay(
        bars[:split],
        config,
        initial_quote_deposit=initial_quote_deposit,
        initial_fx_quote_to_cny=initial_fx_quote_to_cny,
        initial_fee_asset_deposit=initial_fee_asset_deposit,
    )
    resumed_engine = PaperReplayEngine.from_checkpoint(first_half.checkpoint, config)
    resumed_tail = _drive_engine(resumed_engine, bars[split:], config, gap_source_bars=bars)

    return (
        resumed_tail.observations == full.observations[split:]
        and resumed_tail.final_balances == full.final_balances
        and resumed_tail.final_nav == full.final_nav
        and resumed_tail.final_drawdown == full.final_drawdown
        and resumed_tail.cny_summary == full.cny_summary
    )


def build_paper_bars_from_strategy(
    ohlcv: pd.DataFrame,
    strategy: Strategy,
    *,
    timeframe: OhlcvTimeframe,
    source_id: str,
    quality: TimeInfoQuality = TimeInfoQuality.OBSERVED,
    availability_basis: str | None = None,
    fx_quote_to_cny: Decimal = Decimal("7.2"),
    receipt_delay: timedelta = timedelta(seconds=1),
) -> tuple[PaperBar, ...]:
    """经 SAFE-05 checked_signals() 将策略信号与 OHLCV 组装为带点时元数据的 PaperBar 序列。"""
    if not isinstance(ohlcv.index, pd.DatetimeIndex) or ohlcv.empty:
        raise ValueError("ohlcv must have a non-empty DatetimeIndex.")
    if receipt_delay < timedelta(0):
        raise ValueError("receipt_delay must be non-negative.")

    signals, _ = checked_signals(strategy, ohlcv)
    bar_span = timedelta(seconds=timeframe_seconds(timeframe))

    bars: list[PaperBar] = []
    for idx, ts_raw in enumerate(ohlcv.index):
        event_ts = ts_raw.to_pydatetime()
        if event_ts.tzinfo is None:
            event_ts = event_ts.replace(tzinfo=UTC)
        else:
            event_ts = event_ts.astimezone(UTC)
        period_end = event_ts + bar_span
        available_at = period_end if quality is not TimeInfoQuality.UNKNOWN else None
        received_at = (period_end + receipt_delay) if quality is TimeInfoQuality.OBSERVED else None
        decision_at = period_end + receipt_delay
        basis = "close_plus_span" if (quality is TimeInfoQuality.MODELED and availability_basis is None) else availability_basis

        time_info = DataTimeInfo(
            event_time_utc=event_ts,
            available_at_utc=available_at,
            received_at_utc=received_at,
            revision_id=0,
            source_id=source_id,
            quality=quality,
            availability_basis=basis,
        )
        raw_sig = float(signals.iloc[idx])
        warmup_done = not math.isnan(raw_sig)
        row = ohlcv.iloc[idx]
        bars.append(
            PaperBar(
                bar_index=idx,
                event_time_utc=event_ts,
                period_end_utc=period_end,
                decision_time_utc=decision_at,
                time_info=time_info,
                open_price=Decimal(str(row["open"])),
                high_price=Decimal(str(row["high"])),
                low_price=Decimal(str(row["low"])),
                close_price=Decimal(str(row["close"])),
                volume=Decimal(str(row["volume"])),
                fx_quote_to_cny=fx_quote_to_cny,
                target_signal=0.0 if not warmup_done else raw_sig,
                warmup_complete=warmup_done,
            )
        )
    return tuple(bars)
