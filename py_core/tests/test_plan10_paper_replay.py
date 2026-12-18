"""PLAN-10 离线纸面影子回放、漂移观测、三态通知与断点续跑测试。"""

from __future__ import annotations

import json
import math
from datetime import UTC, datetime, timedelta
from decimal import Decimal
from pathlib import Path

import numpy as np
import pandas as pd
import pytest

from py_core.manual_ohlcv import OhlcvTimeframe
from py_core.research.data_time import (
    DataTimeInfo,
    DecisionReadVerdict,
    TimeInfoQuality,
)
from py_core.research.ledgers import FlowEvent, FlowEventKind, LedgerEvent, LedgerEventKind
from py_core.research.market_filter import (
    DimensionStatus,
    RiskDimensions,
    RiskDisplayState,
    WeightCaps,
)
from py_core.research.paper_replay import (
    CnyHistoryEntry,
    InMemoryNotificationSink,
    NotificationDeliveryStage,
    NotificationRecord,
    PaperBar,
    PaperReplayCheckpoint,
    PaperReplayEngine,
    PaperReplayResult,
    PerfHistoryEntry,
    ShadowExecutionConfig,
    ShadowFillStatus,
    build_paper_bars_from_strategy,
    compare_shadow_vs_reference,
    run_paper_replay,
    verify_paper_restart_equivalence,
)
from py_core.research.parity_harness import PlannedSide, PlannerConfig
from py_core.strategies.pullback import PullbackStrategy
from py_core.strategies.trend import TrendFollowingStrategy

_T0 = datetime(2026, 10, 1, 0, 0, tzinfo=UTC)


def _healthy_dims() -> RiskDimensions:
    ok = DimensionStatus(ok=True, reason="ok", since_index=0)
    return RiskDimensions(
        operational_safety=ok,
        owner_risk_budget=ok,
        market_state=ok,
        venue_asset_event=ok,
    )


def _make_bar(
    idx: int,
    *,
    close: str = "100",
    target_signal: float = 0.0,
    hours_step: int = 4,
    quality: TimeInfoQuality = TimeInfoQuality.OBSERVED,
    available_offset_h: int = 4,
    receipt_offset_h: int | None = 4,
    decision_offset_h: int = 4,
    risk_dimensions: RiskDimensions | None = None,
    raw_market_state: RiskDisplayState = RiskDisplayState.NORMAL,
    weight_caps: WeightCaps | None = None,
    external_cost_cny: str = "0",
    deposit_quote: str = "0",
    fx_quote_to_cny: str = "7.2",
    warmup_complete: bool = True,
    feed_valid: bool = True,
    order_in_flight_or_unknown: bool = False,
    position_consistent: bool = True,
) -> PaperBar:
    event_ts = _T0 + timedelta(hours=idx * hours_step)
    period_end = event_ts + timedelta(hours=hours_step)
    available_at = None if quality is TimeInfoQuality.UNKNOWN else event_ts + timedelta(hours=available_offset_h)
    received_at = (
        None
        if (receipt_offset_h is None or quality is not TimeInfoQuality.OBSERVED)
        else event_ts + timedelta(hours=receipt_offset_h)
    )
    decision_at = event_ts + timedelta(hours=decision_offset_h)
    basis = "modeled_bar_close" if quality is TimeInfoQuality.MODELED else None
    info = DataTimeInfo(
        event_time_utc=event_ts,
        available_at_utc=available_at,
        received_at_utc=received_at,
        revision_id=0,
        source_id="binance_spot_4h",
        quality=quality,
        availability_basis=basis,
    )
    p = Decimal(close)
    return PaperBar(
        bar_index=idx,
        event_time_utc=event_ts,
        period_end_utc=period_end,
        decision_time_utc=decision_at,
        time_info=info,
        open_price=p,
        high_price=p,
        low_price=p,
        close_price=p,
        volume=Decimal("10"),
        fx_quote_to_cny=Decimal(fx_quote_to_cny),
        target_signal=target_signal,
        warmup_complete=warmup_complete,
        feed_valid=feed_valid,
        order_in_flight_or_unknown=order_in_flight_or_unknown,
        position_consistent=position_consistent,
        risk_dimensions=risk_dimensions,
        raw_market_state=raw_market_state,
        weight_caps=weight_caps,
        external_cost_cny=Decimal(external_cost_cny),
        deposit_quote=Decimal(deposit_quote),
    )


def _base_config(**overrides: object) -> ShadowExecutionConfig:
    defaults: dict[str, object] = {
        "symbol": "BTCUSDT",
        "base_asset": "BTC",
        "quote_asset": "USDT",
        "qty_scale": 3,
        "price_scale": 2,
        "planner_config": PlannerConfig(
            target_qty_ticks=100,  # 0.100 BTC
            min_qty_ticks=10,
            step_size_ticks=10,
            max_qty_ticks=200,
            base_reserve_ticks=0,
            cooldown_bars=2,
        ),
        "slippage_bps": Decimal("10"),
        "fee_bps": Decimal("10"),
        "fill_ratio": Decimal("1"),
        "min_notional_quote": Decimal("5"),
        "require_receipt": False,
        "timeframe": None,
    }
    defaults.update(overrides)
    return ShadowExecutionConfig(**defaults)  # type: ignore[arg-type]


def test_validation_guards_fail_closed_on_invalid_configs_bars_and_notifications() -> None:
    naive_ts = datetime(2026, 10, 1, 0, 0)
    bar = _make_bar(0)

    with pytest.raises(ValueError, match="UTC"):
        PaperBar(
            bar_index=0,
            event_time_utc=naive_ts,
            period_end_utc=bar.period_end_utc,
            decision_time_utc=bar.decision_time_utc,
            time_info=bar.time_info,
            open_price=Decimal("100"),
            high_price=Decimal("100"),
            low_price=Decimal("100"),
            close_price=Decimal("100"),
            volume=Decimal("1"),
        )
    with pytest.raises(ValueError, match="period_end_utc"):
        PaperBar(
            bar_index=0,
            event_time_utc=bar.period_end_utc,
            period_end_utc=bar.event_time_utc,
            decision_time_utc=bar.decision_time_utc,
            time_info=bar.time_info,
            open_price=Decimal("100"),
            high_price=Decimal("100"),
            low_price=Decimal("100"),
            close_price=Decimal("100"),
            volume=Decimal("1"),
        )
    with pytest.raises(ValueError, match="high_price"):
        PaperBar(
            bar_index=0,
            event_time_utc=bar.event_time_utc,
            period_end_utc=bar.period_end_utc,
            decision_time_utc=bar.decision_time_utc,
            time_info=bar.time_info,
            open_price=Decimal("100"),
            high_price=Decimal("90"),
            low_price=Decimal("95"),
            close_price=Decimal("100"),
            volume=Decimal("1"),
        )
    with pytest.raises(ValueError, match="bar_index"):
        _make_bar(-1)
    with pytest.raises(ValueError, match="positive"):
        _make_bar(0, close="0")
    with pytest.raises(ValueError, match="non-negative"):
        _make_bar(0, deposit_quote="-1")

    with pytest.raises(ValueError, match="distinct"):
        _base_config(base_asset="USDT", quote_asset="USDT")
    with pytest.raises(ValueError, match="qty_scale"):
        _base_config(qty_scale=9)
    with pytest.raises(ValueError, match="slippage_bps"):
        _base_config(slippage_bps=Decimal("10000"))
    with pytest.raises(ValueError, match="fee_bps"):
        _base_config(fee_bps=Decimal("10000"))
    with pytest.raises(ValueError, match="fill_ratio"):
        _base_config(fill_ratio=Decimal("1.5"))
    with pytest.raises(ValueError, match="fee_asset_price_in_quote"):
        _base_config(fee_asset_override="BNB", fee_asset_price_in_quote=None)
    with pytest.raises(ValueError, match="third-party"):
        _base_config(fee_asset_override="USDT", fee_asset_price_in_quote=Decimal("1"))

    with pytest.raises(ValueError, match="trading authority"):
        NotificationRecord(
            notification_id="n1",
            bar_index=0,
            timestamp_utc=_T0,
            channel="feishu",
            severity="info",
            category="test",
            summary="x",
            provider_accepted=True,
            platform_delivered=True,
            owner_read=False,
            grants_trading_authority=True,
        )
    with pytest.raises(ValueError, match="owner_read"):
        NotificationRecord(
            notification_id="n1",
            bar_index=0,
            timestamp_utc=_T0,
            channel="feishu",
            severity="info",
            category="test",
            summary="x",
            provider_accepted=True,
            platform_delivered=False,
            owner_read=True,
        )
    with pytest.raises(ValueError, match="platform_delivered"):
        NotificationRecord(
            notification_id="n1",
            bar_index=0,
            timestamp_utc=_T0,
            channel="feishu",
            severity="info",
            category="test",
            summary="x",
            provider_accepted=False,
            platform_delivered=True,
            owner_read=False,
        )
    with pytest.raises(ValueError, match="failed notification"):
        NotificationRecord(
            notification_id="n1",
            bar_index=0,
            timestamp_utc=_T0,
            channel="feishu",
            severity="info",
            category="test",
            summary="x",
            provider_accepted=True,
            platform_delivered=True,
            owner_read=True,
            failure_reason="delayed_err",
        )


def test_data_time_gate_blocks_future_unclosed_and_missing_receipt() -> None:
    cfg = _base_config(require_receipt=True)
    bars = (
        # Bar 0: decision before period close -> PERIOD_NOT_CLOSED
        _make_bar(0, target_signal=1.0, decision_offset_h=2, available_offset_h=2, receipt_offset_h=2),
        # Bar 1: closed, but available_at > decision_at -> AVAILABLE_AFTER_DECISION
        _make_bar(1, target_signal=1.0, available_offset_h=5, decision_offset_h=4, receipt_offset_h=4),
        # Bar 2: MODELED quality under require_receipt=True -> RECEIPT_UNRECORDED
        _make_bar(2, target_signal=1.0, quality=TimeInfoQuality.MODELED),
        # Bar 3: UNKNOWN quality -> UNKNOWN_AVAILABLE_TIME
        _make_bar(3, target_signal=1.0, quality=TimeInfoQuality.UNKNOWN),
    )
    res = run_paper_replay(bars, cfg, initial_quote_deposit=Decimal("100"))
    assert [o.read_verdict for o in res.observations] == [
        DecisionReadVerdict.PERIOD_NOT_CLOSED,
        DecisionReadVerdict.AVAILABLE_AFTER_DECISION,
        DecisionReadVerdict.RECEIPT_UNRECORDED,
        DecisionReadVerdict.UNKNOWN_AVAILABLE_TIME,
    ]
    assert all(o.fill.status is ShadowFillStatus.REJECTED_DATA_TIME for o in res.observations)
    assert res.final_balances["USDT"] == Decimal("100")
    assert all(n.category == "data_time_rejected" and not n.grants_trading_authority for n in res.notifications)


def test_4d_risk_gate_blocks_new_buy_while_allowing_sell_exit_and_caps_weight() -> None:
    cfg = _base_config(
        slippage_bps=Decimal("0"),
        fee_bps=Decimal("0"),
        planner_config=PlannerConfig(
            target_qty_ticks=100,
            min_qty_ticks=10,
            step_size_ticks=10,
            max_qty_ticks=200,
            base_reserve_ticks=0,
            cooldown_bars=1,
        ),
    )
    bad_op = RiskDimensions(
        operational_safety=DimensionStatus(ok=False, reason="clock_skew", since_index=1),
        owner_risk_budget=DimensionStatus(ok=True, reason="ok", since_index=0),
        market_state=DimensionStatus(ok=True, reason="ok", since_index=0),
        venue_asset_event=DimensionStatus(ok=True, reason="ok", since_index=0),
    )
    bad_budget = RiskDimensions(
        operational_safety=DimensionStatus(ok=True, reason="ok", since_index=0),
        owner_risk_budget=DimensionStatus(ok=False, reason="loss_pause", since_index=2),
        market_state=DimensionStatus(ok=True, reason="ok", since_index=0),
        venue_asset_event=DimensionStatus(ok=True, reason="ok", since_index=0),
    )
    bars = (
        # Bar 0: weight_caps caps target_signal=1.0 down to 0.5 -> buy 50 ticks (0.050 BTC)
        _make_bar(
            0,
            close="100",
            target_signal=1.0,
            weight_caps=WeightCaps(w_strategy=1.0, w_market=0.5),
        ),
        # Bar 1: operational_safety bad + try to scale up to 1.0 -> UNKNOWN blocks BUY + triggers cooldown
        _make_bar(
            1,
            close="100",
            target_signal=1.0,
            risk_dimensions=bad_op,
            raw_market_state=RiskDisplayState.NORMAL,
        ),
        # Bar 2: even during CRISIS (bad owner_risk_budget), exit signal (0.0) MUST still sell existing 0.050 BTC
        _make_bar(
            2,
            close="110",
            target_signal=0.0,
            risk_dimensions=bad_budget,
        ),
    )
    res = run_paper_replay(bars, cfg, initial_quote_deposit=Decimal("20"))
    obs = res.observations

    assert obs[0].effective_target_signal == 0.5
    assert obs[0].fill.status is ShadowFillStatus.FILLED
    assert obs[0].fill.filled_qty_ticks == 50

    assert obs[1].risk_display is RiskDisplayState.UNKNOWN
    assert obs[1].new_risk_allowed is False
    assert obs[1].fill.status is ShadowFillStatus.REJECTED_SAFETY_GATE
    assert any(n.category == "safety_gate_blocked" and n.severity == "critical" for n in res.notifications)

    assert obs[2].risk_display is RiskDisplayState.CRISIS
    assert obs[2].new_risk_allowed is False
    assert obs[2].fill.side is PlannedSide.SELL
    assert obs[2].fill.status is ShadowFillStatus.FILLED
    assert obs[2].fill.filled_qty_ticks == 50
    assert res.final_balances["BTC"] == Decimal("0")
    assert res.final_balances["USDT"] == Decimal("20.5")  # 20 - 5 + 5.5 = 20.5


def test_buy_base_fee_sell_quote_fee_partial_fill_deposit_and_external_cost() -> None:
    cfg = _base_config(
        slippage_bps=Decimal("10"),  # 100 * 1.001 = 100.10 buy, 110 * 0.999 = 109.89 sell
        fee_bps=Decimal("10"),       # 0.1%
        fill_ratio=Decimal("0.5"),   # 100 -> 50 ticks -> PARTIALLY_FILLED
        min_notional_quote=Decimal("1"),
    )
    bars = (
        # Bar 0: buy 50 ticks (0.050 BTC) @ 100.10 -> quote spent 5.005, base fee 0.00005 BTC -> net 0.04995 BTC
        _make_bar(0, close="100", target_signal=1.0),
        # Bar 1: deposit 100 USDT mid-run (NAV unchanged at deposit) + external cost 7.2 CNY
        _make_bar(1, close="110", target_signal=0.0, deposit_quote="100", external_cost_cny="7.2"),
    )
    res = run_paper_replay(bars, cfg, initial_quote_deposit=Decimal("20"))
    b0, b1 = res.observations

    assert b0.fill.status is ShadowFillStatus.PARTIALLY_FILLED
    assert b0.fill.fee_asset == "BTC"
    assert b0.base_available == Decimal("0.04995")
    # bar 1 plans SELL floor(0.04995*1000)=49 ticks, partial 0.5 -> 24 ticks -> aligned to step 10 = 20 ticks (0.020 BTC)
    assert b1.fill.side is PlannedSide.SELL
    assert b1.fill.status is ShadowFillStatus.PARTIALLY_FILLED
    assert b1.fill.filled_qty_ticks == 20
    assert b1.fill.fee_asset == "USDT"
    assert b1.base_available == Decimal("0.02995")
    assert res.cny_summary["external_costs_cny"] == Decimal("7.2")
    assert res.cny_summary["all_in_pnl_cny"] == res.cny_summary["investment_pnl_cny"] - Decimal("7.2")  # type: ignore[operator]
    assert res.non_authorizing is True


def test_third_party_bnb_fee_and_infeasible_capital_paths() -> None:
    cfg_bnb = _base_config(
        slippage_bps=Decimal("0"),
        fee_bps=Decimal("10"),
        fee_asset_override="BNB",
        fee_asset_price_in_quote=Decimal("200"),
        min_notional_quote=Decimal("5"),
    )
    # Only 2 USDT balance -> notional 10 USDT -> insufficient_balance preserves 2 USDT untouched
    res_low = run_paper_replay(
        (_make_bar(0, close="100", target_signal=1.0),),
        cfg_bnb,
        initial_quote_deposit=Decimal("2"),
        initial_fee_asset_deposit=Decimal("1"),
    )
    assert res_low.observations[0].fill.status is ShadowFillStatus.INFEASIBLE_CAPITAL
    assert res_low.final_balances["USDT"] == Decimal("2")
    assert res_low.final_balances["BNB"] == Decimal("1")

    # Tiny fill_ratio reducing qty below min_qty_ticks -> INFEASIBLE_CAPITAL ("below_min_qty")
    cfg_tiny = _base_config(fill_ratio=Decimal("0.05"))
    res_tiny = run_paper_replay((_make_bar(0, close="100", target_signal=1.0),), cfg_tiny, initial_quote_deposit=Decimal("50"))
    assert res_tiny.observations[0].fill.status is ShadowFillStatus.INFEASIBLE_CAPITAL
    assert res_tiny.observations[0].fill.reason == "below_min_qty"

    # High min_notional_quote -> INFEASIBLE_CAPITAL ("below_min_notional")
    cfg_min_not = _base_config(min_notional_quote=Decimal("1000"))
    res_not = run_paper_replay((_make_bar(0, close="100", target_signal=1.0),), cfg_min_not, initial_quote_deposit=Decimal("50"))
    assert res_not.observations[0].fill.status is ShadowFillStatus.INFEASIBLE_CAPITAL
    assert res_not.observations[0].fill.reason == "below_min_notional"

    # Insufficient third-party BNB fee asset -> INFEASIBLE_CAPITAL
    res_no_bnb = run_paper_replay(
        (_make_bar(0, close="100", target_signal=1.0),),
        cfg_bnb,
        initial_quote_deposit=Decimal("50"),
        initial_fee_asset_deposit=Decimal("0.00001"),
    )
    assert res_no_bnb.observations[0].fill.status is ShadowFillStatus.INFEASIBLE_CAPITAL
    assert res_no_bnb.final_balances["USDT"] == Decimal("50")

    # Non-finite target_signal -> sanitized to 0.0 (no intent)
    res_nan = run_paper_replay(
        (_make_bar(0, close="100", target_signal=float("nan")),),
        _base_config(),
        initial_quote_deposit=Decimal("50"),
    )
    assert res_nan.observations[0].effective_target_signal == 0.0
    assert res_nan.observations[0].fill.status is ShadowFillStatus.NO_INTENT

    # Happy third-party BNB fee execution + error if initial_fee_asset_deposit without override
    res_bnb = run_paper_replay(
        (_make_bar(0, close="100", target_signal=1.0),),
        cfg_bnb,
        initial_quote_deposit=Decimal("50"),
        initial_fee_asset_deposit=Decimal("1"),
    )
    assert res_bnb.observations[0].fill.fee_asset == "BNB"
    assert res_bnb.final_balances["BNB"] < Decimal("1")
    assert res_bnb.final_balances["BTC"] == Decimal("0.100")

    with pytest.raises(ValueError, match="fee_asset_override"):
        PaperReplayEngine(_base_config(), initial_quote_deposit=Decimal("10"), initial_fee_asset_deposit=Decimal("1"))


def test_shadow_vs_reference_drift_and_grid_gap_notifications() -> None:
    bars = (
        _make_bar(0, close="100", target_signal=1.0),
        _make_bar(1, close="105", target_signal=1.0),
        # Skip bar time slot (hours=3*4 instead of 2*4) to trigger find_grid_gaps warning
        _make_bar(3, close="110", target_signal=0.0),
    )
    ref_cfg = _base_config(slippage_bps=Decimal("0"), fee_bps=Decimal("0"), timeframe=OhlcvTimeframe("4h"))
    shd_cfg = _base_config(slippage_bps=Decimal("20"), fee_bps=Decimal("10"), fill_ratio=Decimal("0.6"), timeframe=OhlcvTimeframe("4h"))

    ref = run_paper_replay(bars, ref_cfg, initial_quote_deposit=Decimal("100"))
    shd = run_paper_replay(bars, shd_cfg, initial_quote_deposit=Decimal("100"))

    same = compare_shadow_vs_reference(ref, ref)
    assert len(same.diverged_steps) == 0
    assert same.final_valuation_diff_quote == Decimal("0")

    drift = compare_shadow_vs_reference(shd, ref)
    assert drift.non_authorizing is True
    assert drift.total_bars == 3
    assert len(drift.diverged_steps) == 3
    assert drift.shadow_total_fee_quote > Decimal("0")
    assert drift.shadow_total_slippage_quote > Decimal("0")
    assert drift.final_valuation_diff_quote != Decimal("0")
    assert ref.grid_report is not None and len(ref.grid_report.gaps) == 1
    assert any(n.category == "grid_gap_detected" for n in ref.notifications)

    with pytest.raises(ValueError, match="length mismatch"):
        compare_shadow_vs_reference(shd, PaperReplayResult((), (), None, {}, None, None, {}, shd.checkpoint))
    with pytest.raises(ValueError, match="bar_index mismatch"):
        altered = run_paper_replay((_make_bar(1, close="100"),), ref_cfg, initial_quote_deposit=Decimal("100"))
        compare_shadow_vs_reference(altered, run_paper_replay((_make_bar(0, close="100"),), ref_cfg, initial_quote_deposit=Decimal("100")))


def test_notification_sink_stages_failures_and_jsonl_export(tmp_path: Path) -> None:
    sink = InMemoryNotificationSink(
        default_channel="feishu",
        auto_deliver=False,
        fail_provider_categories=frozenset({"prov_fail"}),
        fail_delivery_categories=frozenset({"deliv_fail"}),
    )
    n1 = sink.emit(0, _T0, "info", "fill", "order ok")
    assert n1.stage is NotificationDeliveryStage.PROVIDER_ACCEPTED
    n1_deliv = sink.mark_delivered(n1.notification_id)
    assert n1_deliv.stage is NotificationDeliveryStage.PLATFORM_DELIVERED
    n1_read = sink.mark_owner_read(n1.notification_id)
    assert n1_read.stage is NotificationDeliveryStage.OWNER_READ

    n_prov = sink.emit(1, _T0, "critical", "prov_fail", "timeout")
    assert n_prov.stage is NotificationDeliveryStage.FAILED
    with pytest.raises(ValueError, match="failed"):
        sink.mark_delivered(n_prov.notification_id)

    n_deliv = sink.emit(2, _T0, "warning", "deliv_fail", "rate limited")
    assert n_deliv.provider_accepted is True
    assert n_deliv.stage is NotificationDeliveryStage.FAILED
    with pytest.raises(ValueError, match="undelivered"):
        sink.mark_owner_read(n_deliv.notification_id)

    with pytest.raises(KeyError):
        sink.mark_delivered("notif-missing")

    res = run_paper_replay((_make_bar(0, close="100", target_signal=1.0),), _base_config(), initial_quote_deposit=Decimal("50"))
    out_file = tmp_path / "sub" / "observations.jsonl"
    count = res.export_jsonl(out_file)
    assert count == 1
    lines = out_file.read_text(encoding="utf-8").splitlines()
    assert len(lines) == 1
    parsed = json.loads(lines[0])
    assert parsed["fill_status"] == "filled"
    assert parsed["valuation_quote"] == str(res.observations[0].valuation_quote)


def test_restart_equivalence_preserves_cooldown_nav_and_cny_summary() -> None:
    cfg = _base_config(slippage_bps=Decimal("10"), fee_bps=Decimal("10"), fill_ratio=Decimal("0.7"))
    bad_op = RiskDimensions(
        operational_safety=DimensionStatus(ok=False, reason="halt", since_index=1),
        owner_risk_budget=DimensionStatus(ok=True, reason="ok", since_index=0),
        market_state=DimensionStatus(ok=True, reason="ok", since_index=0),
        venue_asset_event=DimensionStatus(ok=True, reason="ok", since_index=0),
    )
    bars = (
        _make_bar(0, close="100", target_signal=0.6),
        # Bar 1 triggers safety gate + cooldown (cooldown_bars=2 => bar 2 suppressed, bar 3 allowed)
        _make_bar(1, close="95", target_signal=1.0, risk_dimensions=bad_op),
        _make_bar(2, close="98", target_signal=1.0, deposit_quote="25", external_cost_cny="3.6"),
        _make_bar(3, close="105", target_signal=1.0),
        _make_bar(4, close="112", target_signal=0.0, fx_quote_to_cny="7.25"),
    )
    for split in (1, 2, 3, 4):
        assert verify_paper_restart_equivalence(
            bars,
            split,
            cfg,
            initial_quote_deposit=Decimal("100"),
            initial_fx_quote_to_cny=Decimal("7.2"),
        )

    # Bad checkpoint entries fail loudly
    dummy_cp = PaperReplayCheckpoint(
        last_bar_index=0,
        last_cooldown_trigger_bar=None,
        asset_events=(LedgerEvent(event_id="d1", kind=LedgerEventKind.DEPOSIT, asset="USDT", quantity=Decimal("10")),),
        perf_history=(PerfHistoryEntry(kind="flow", flow=None),),
        cny_history=(),
        next_event_seq=2,
    )
    with pytest.raises(ValueError, match="PerfHistoryEntry"):
        PaperReplayEngine.from_checkpoint(dummy_cp, cfg)

    dummy_cp2 = PaperReplayCheckpoint(
        last_bar_index=0,
        last_cooldown_trigger_bar=None,
        asset_events=(),
        perf_history=(PerfHistoryEntry(kind="flow", flow=FlowEvent("f1", FlowEventKind.DEPOSIT, Decimal("10"))),),
        cny_history=(CnyHistoryEntry(kind="mark", valuation_cny=None),),
        next_event_seq=2,
    )
    with pytest.raises(ValueError, match="CnyHistoryEntry"):
        PaperReplayEngine.from_checkpoint(dummy_cp2, cfg)


def test_end_to_end_strategy_builders_for_trend_and_pullback() -> None:
    n = 110
    idx = pd.date_range(_T0, periods=n, freq="4h", tz="UTC")
    # Uptrend with two sharp pullbacks so both STR-TREND-01 and STR-PULLBACK-01 fire cleanly
    closes = [100.0 + 0.4 * i for i in range(n)]
    closes[95] = closes[94] * 0.90
    closes[96] = closes[94] * 0.89
    closes[102] = closes[101] * 0.88
    ohlcv = pd.DataFrame(
        {
            "open": closes,
            "high": [c * 1.01 for c in closes],
            "low": [c * 0.99 for c in closes],
            "close": closes,
            "volume": [10.0] * n,
        },
        index=idx,
    )
    tf = OhlcvTimeframe("4h")
    cfg = _base_config(timeframe=tf)

    trend_bars = build_paper_bars_from_strategy(
        ohlcv,
        TrendFollowingStrategy(trend_bars=12, max_hold_bars=20),
        timeframe=tf,
        source_id="binance_4h_trend",
        quality=TimeInfoQuality.MODELED,
    )
    pullback_bars = build_paper_bars_from_strategy(
        ohlcv,
        PullbackStrategy(trend_bars=20, zscore_bars=12, entry_z=-1.5, max_hold_bars=6),
        timeframe=tf,
        source_id="binance_4h_pullback",
    )

    trend_res = run_paper_replay(trend_bars, cfg, initial_quote_deposit=Decimal("200"))
    pb_res = run_paper_replay(pullback_bars, cfg, initial_quote_deposit=Decimal("200"))

    assert trend_res.observations[0].planned_intent.side is PlannedSide.NONE
    assert any(o.fill.status is ShadowFillStatus.FILLED for o in trend_res.observations)
    assert any(o.fill.status is ShadowFillStatus.FILLED for o in pb_res.observations)
    assert math.isfinite(float(trend_res.final_nav or 0))
    assert not any(math.isnan(o.effective_target_signal) for o in trend_res.observations)

    # Naive DatetimeIndex normalization + validation
    ohlcv_naive = ohlcv.copy()
    ohlcv_naive.index = ohlcv_naive.index.tz_localize(None)
    naive_bars = build_paper_bars_from_strategy(
        ohlcv_naive,
        TrendFollowingStrategy(trend_bars=12, max_hold_bars=20),
        timeframe=tf,
        source_id="naive_idx",
        quality=TimeInfoQuality.UNKNOWN,
    )
    assert naive_bars[0].event_time_utc.tzinfo is UTC
    assert naive_bars[0].time_info.quality is TimeInfoQuality.UNKNOWN

    with pytest.raises(ValueError, match="DatetimeIndex"):
        build_paper_bars_from_strategy(ohlcv.reset_index(drop=True), TrendFollowingStrategy(), timeframe=tf, source_id="bad")
    with pytest.raises(ValueError, match="receipt_delay"):
        build_paper_bars_from_strategy(
            ohlcv,
            TrendFollowingStrategy(trend_bars=12, max_hold_bars=20),
            timeframe=tf,
            source_id="bad",
            receipt_delay=timedelta(seconds=-1),
        )
    # Non-increasing bar_index rejected
    engine = PaperReplayEngine(cfg, initial_quote_deposit=Decimal("100"))
    engine.step(_make_bar(0))
    with pytest.raises(ValueError, match="strictly increase"):
        engine.step(_make_bar(0))
    with pytest.raises(ValueError, match="split_index"):
        verify_paper_restart_equivalence((_make_bar(0), _make_bar(1)), 2, cfg, initial_quote_deposit=Decimal("100"))
