"""PLAN-06 市场过滤器、四维风险状态接口与 A0–A4 配对消融测试。"""

from __future__ import annotations

import math
from datetime import UTC, datetime, timedelta
from typing import Any

import numpy as np
import pandas as pd
import pytest

from py_core.research.market_filter import (
    AblationConfig,
    AblationStage,
    AblationVerdict,
    AllocationMode,
    DimensionStatus,
    FilterObjective,
    MarketRegimeConfig,
    RiskDimensions,
    RiskDisplayState,
    VolatilityTargetConfig,
    WeightCaps,
    combine_target_weight,
    compute_annualized_volatility,
    compute_efficiency_ratio,
    compute_volatility_target_weights,
    derive_risk_display,
    evaluate_market_regime,
    run_filter_ablation,
)
from py_core.strategies.base import LookaheadBiasError, Strategy
from py_core.strategies.pullback import PullbackStrategy
from py_core.strategies.trend import TrendFollowingStrategy

_BASE_DT = datetime(2024, 1, 1, tzinfo=UTC)


def _make_4h_df(closes: list[float]) -> pd.DataFrame:
    index = pd.DatetimeIndex([_BASE_DT + timedelta(hours=4 * i) for i in range(len(closes))])
    return pd.DataFrame(
        {
            "open": closes,
            "high": closes,
            "low": closes,
            "close": closes,
            "volume": [1000.0] * len(closes),
        },
        index=index,
    )


class _PeekingStrategy(Strategy):
    def generate_signals(self, df: pd.DataFrame) -> pd.Series[Any]:
        future = df["close"].shift(-1) > df["close"]
        return future.fillna(False).astype(float)


# ---------------------------------------------------------------------------
# §5.2 显式权重上限合成（取最小、不连乘、运行安全优先）
# ---------------------------------------------------------------------------


def test_combine_target_weight_takes_min_not_product_and_respects_safety() -> None:
    assert AllocationMode.FIXED_ALLOCATION.value == "fixed_allocation"
    assert AllocationMode.VOLATILITY_TARGET.value == "volatility_target"

    caps = WeightCaps(w_strategy=0.5, w_vol=0.4, w_market=0.3, w_account=0.6, w_scope=0.8)
    assert combine_target_weight(caps) == 0.3

    unsafe = WeightCaps(w_strategy=0.5, w_vol=0.4, w_market=0.3, operational_safe=False)
    assert combine_target_weight(unsafe) == 0.0


@pytest.mark.parametrize("bad_weight", [-0.01, 1.01, float("nan"), float("inf"), True])
def test_weight_caps_rejects_invalid_weights(bad_weight: Any) -> None:
    with pytest.raises(ValueError):
        WeightCaps(w_strategy=bad_weight)


# ---------------------------------------------------------------------------
# §5.2 因果波动率目标与 §7.3 ER
# ---------------------------------------------------------------------------


def test_volatility_target_formula_floor_and_causality() -> None:
    cfg = VolatilityTargetConfig(
        fast_window=3,
        slow_window=5,
        periods_per_year=365.0,
        sigma_target_annual=0.20,
        sigma_floor_annual=0.10,
        w_max=0.80,
    )
    # Completely flat prices -> realized vol is 0, floored by sigma_floor_annual=0.10
    # -> w_vol = min(0.80, 0.20 / 0.10) = 0.80 with zero RuntimeWarning.
    flat = pd.Series([100.0] * 10)
    sigma_flat = compute_annualized_volatility(flat, cfg)
    w_flat = compute_volatility_target_weights(flat, cfg)
    assert all(np.isnan(sigma_flat.iloc[i]) for i in range(5))
    assert sigma_flat.iloc[5] == pytest.approx(0.10)
    assert w_flat.iloc[5] == pytest.approx(0.80)

    # Causality check: perturbing future bars does not alter earlier volatility or weights.
    base = pd.Series([100.0, 102.0, 99.0, 103.0, 101.0, 104.0, 102.0, 106.0, 103.0, 108.0])
    perturbed = base.copy()
    perturbed.iloc[7:] = [500.0, 10.0, 900.0]

    w_base = compute_volatility_target_weights(base, cfg)
    w_pert = compute_volatility_target_weights(perturbed, cfg)
    assert np.allclose(w_base.iloc[5:7].to_numpy(), w_pert.iloc[5:7].to_numpy())

    # Exact formula check on bar 6 (returns indices 1..6).
    rets = base.pct_change(periods=1, fill_method=None)
    expected_sigma = max(
        math.sqrt(365.0) * float(rets.iloc[4:7].std(ddof=1)),
        math.sqrt(365.0) * float(rets.iloc[2:7].std(ddof=1)),
        cfg.sigma_floor_annual,
    )
    assert compute_annualized_volatility(base, cfg).iloc[6] == pytest.approx(expected_sigma)
    assert w_base.iloc[6] == pytest.approx(min(cfg.w_max, cfg.sigma_target_annual / expected_sigma))


@pytest.mark.parametrize(
    "kwargs",
    [
        {"fast_window": 1, "slow_window": 5, "periods_per_year": 365.0, "sigma_target_annual": 0.2, "sigma_floor_annual": 0.1},
        {"fast_window": 6, "slow_window": 5, "periods_per_year": 365.0, "sigma_target_annual": 0.2, "sigma_floor_annual": 0.1},
        {"fast_window": 3, "slow_window": 5, "periods_per_year": 0.0, "sigma_target_annual": 0.2, "sigma_floor_annual": 0.1},
        {"fast_window": 3, "slow_window": 5, "periods_per_year": 365.0, "sigma_target_annual": -0.1, "sigma_floor_annual": 0.1},
        {"fast_window": 3, "slow_window": 5, "periods_per_year": 365.0, "sigma_target_annual": 0.2, "sigma_floor_annual": 0.0},
        {"fast_window": 3, "slow_window": 5, "periods_per_year": 365.0, "sigma_target_annual": 0.2, "sigma_floor_annual": 0.1, "w_max": 0.0},
    ],
)
def test_volatility_config_validation(kwargs: dict[str, Any]) -> None:
    with pytest.raises(ValueError):
        VolatilityTargetConfig(**kwargs)


def test_volatility_and_er_reject_invalid_series() -> None:
    cfg = VolatilityTargetConfig(3, 5, 365.0, 0.2, 0.1)
    with pytest.raises(ValueError, match="finite positive"):
        compute_annualized_volatility(pd.Series([100.0, 0.0, 102.0]), cfg)
    with pytest.raises(ValueError, match="finite prices"):
        compute_efficiency_ratio(pd.Series([100.0, float("nan"), 102.0]), window=2)
    with pytest.raises(ValueError, match=">= 2"):
        compute_efficiency_ratio(pd.Series([100.0, 101.0, 102.0]), window=1)


def test_efficiency_ratio_extremes_and_causality() -> None:
    # Monotone trend -> ER = 1.0
    mono = pd.Series([10.0, 11.0, 12.0, 13.0, 14.0])
    er_mono = compute_efficiency_ratio(mono, window=3)
    assert np.isnan(er_mono.iloc[2])
    assert er_mono.iloc[3] == pytest.approx(1.0)
    assert er_mono.iloc[4] == pytest.approx(1.0)

    # Flat prices -> ER = 0.0 (no division by zero)
    er_flat = compute_efficiency_ratio(pd.Series([50.0, 50.0, 50.0, 50.0]), window=2)
    assert er_flat.iloc[2] == 0.0

    # Choppy price returns to start -> net move 0, path > 0 -> ER = 0.0
    chop = pd.Series([100.0, 110.0, 100.0, 110.0, 100.0])
    er_chop = compute_efficiency_ratio(chop, window=4)
    assert er_chop.iloc[4] == pytest.approx(0.0)


# ---------------------------------------------------------------------------
# §7.1–§7.3 四维风险维护、五态显示与恢复迟滞状态机
# ---------------------------------------------------------------------------


def test_four_risk_dimensions_priority_and_unknown_lock() -> None:
    ok = DimensionStatus(ok=True)
    bad = DimensionStatus(ok=False, reason="stale feed", since_index=3)

    # Operational safety failure ALWAYS forces UNKNOWN and 0.0 even when market is NORMAL.
    dims_op = RiskDimensions(operational_safety=bad, owner_risk_budget=ok, market_state=ok, venue_asset_event=ok)
    assert derive_risk_display(dims_op, raw_market_state=RiskDisplayState.NORMAL) == (RiskDisplayState.UNKNOWN, 0.0)

    # Owner risk budget or venue event failure tightens immediately to CRISIS and 0.0.
    dims_budget = RiskDimensions(operational_safety=ok, owner_risk_budget=bad, market_state=ok, venue_asset_event=ok)
    assert derive_risk_display(dims_budget, raw_market_state=RiskDisplayState.NORMAL) == (RiskDisplayState.CRISIS, 0.0)

    dims_venue = RiskDimensions(operational_safety=ok, owner_risk_budget=ok, market_state=ok, venue_asset_event=bad)
    assert derive_risk_display(dims_venue, raw_market_state=RiskDisplayState.STRESS) == (RiskDisplayState.CRISIS, 0.0)

    # All healthy -> reflects market state and allows cap combination.
    dims_ok = RiskDimensions(operational_safety=ok, owner_risk_budget=ok, market_state=ok, venue_asset_event=ok)
    assert derive_risk_display(dims_ok, raw_market_state=RiskDisplayState.RECOVERY) == (RiskDisplayState.RECOVERY, 1.0)


def test_market_regime_immediate_tightening_hysteresis_and_unknown_recovery() -> None:
    close = pd.Series([100.0 + i for i in range(12)])
    # Thresholds: stress=0.50, crisis=0.80, recovery_exit=0.40, hold=2
    vols = pd.Series(
        [
            0.30,  # 0: NORMAL (1.0)
            0.55,  # 1: immediate STRESS (0.5)
            0.85,  # 2: immediate CRISIS (0.1)
            0.60,  # 3: below crisis, >= stress -> stays CRISIS under hysteresis (0.1)
            0.45,  # 4: below stress, but > recovery_exit (0.40) -> stays CRISIS (0.1)
            0.35,  # 5: <= 0.40 -> RECOVERY streak 1 (0.4)
            0.45,  # 6: above recovery_exit while in RECOVERY -> streak reset, stays RECOVERY (0.4)
            0.35,  # 7: <= 0.40 -> RECOVERY streak 1 (0.4)
            0.35,  # 8: <= 0.40 -> RECOVERY streak 2 == hold -> NORMAL (1.0)
            0.30,  # 9: operational_safe=False -> UNKNOWN (0.0)
            0.45,  # 10: op_safe restored, vol > 0.40 -> stays UNKNOWN (0.0)
            0.30,  # 11: vol <= 0.40 -> RECOVERY streak 1 (0.4)
        ]
    )
    op_safe = [True] * 9 + [False, True, True]
    cfg = MarketRegimeConfig(
        stress_vol_threshold=0.50,
        crisis_vol_threshold=0.80,
        stress_cap=0.50,
        crisis_cap=0.10,
        recovery_hold_bars=2,
        recovery_cap=0.40,
        recovery_exit_vol_threshold=0.40,
    )
    res = evaluate_market_regime(close, vols, cfg, operational_safe=op_safe)
    assert res.states == (
        RiskDisplayState.NORMAL,
        RiskDisplayState.STRESS,
        RiskDisplayState.CRISIS,
        RiskDisplayState.CRISIS,
        RiskDisplayState.CRISIS,
        RiskDisplayState.RECOVERY,
        RiskDisplayState.RECOVERY,
        RiskDisplayState.RECOVERY,
        RiskDisplayState.NORMAL,
        RiskDisplayState.UNKNOWN,
        RiskDisplayState.UNKNOWN,
        RiskDisplayState.RECOVERY,
    )
    assert list(res.market_caps) == pytest.approx([1.0, 0.5, 0.1, 0.1, 0.1, 0.4, 0.4, 0.4, 1.0, 0.0, 0.0, 0.4])


def test_market_regime_er_cap_takes_min_and_validates_inputs() -> None:
    # Choppy series -> ER == 0.0 on bar 4 -> cap reduced to min(0.5, 0.25) = 0.25
    close = pd.Series([100.0, 110.0, 100.0, 110.0, 100.0])
    vols = pd.Series([0.30, 0.30, 0.30, 0.30, 0.55])
    cfg = MarketRegimeConfig(
        stress_vol_threshold=0.50,
        crisis_vol_threshold=0.80,
        stress_cap=0.50,
        crisis_cap=0.10,
        er_window=4,
        er_low_threshold=0.30,
        er_low_cap=0.25,
    )
    res = evaluate_market_regime(close, vols, cfg)
    assert np.isnan(res.market_caps.iloc[0])
    assert res.market_caps.iloc[4] == pytest.approx(0.25)

    with pytest.raises(ValueError, match="identical index"):
        evaluate_market_regime(close, pd.Series([0.3, 0.3]), cfg)
    with pytest.raises(ValueError, match="operational_safe length"):
        evaluate_market_regime(close, vols, cfg, operational_safe=[True, True])


@pytest.mark.parametrize(
    "kwargs",
    [
        {"stress_vol_threshold": 0.5, "crisis_vol_threshold": 0.5, "stress_cap": 0.5, "crisis_cap": 0.1},
        {"stress_vol_threshold": 0.5, "crisis_vol_threshold": 0.8, "stress_cap": 0.2, "crisis_cap": 0.3},
        {"stress_vol_threshold": 0.5, "crisis_vol_threshold": 0.8, "stress_cap": 0.5, "crisis_cap": 0.1, "er_window": 4},
        {"stress_vol_threshold": 0.5, "crisis_vol_threshold": 0.8, "stress_cap": 0.5, "crisis_cap": 0.1, "er_window": 4, "er_low_threshold": 0.0},
        {"stress_vol_threshold": 0.5, "crisis_vol_threshold": 0.8, "stress_cap": 0.5, "crisis_cap": 0.1, "recovery_hold_bars": 2, "recovery_cap": 0.05},
        {"stress_vol_threshold": 0.5, "crisis_vol_threshold": 0.8, "stress_cap": 0.5, "crisis_cap": 0.1, "recovery_hold_bars": 2, "recovery_exit_vol_threshold": 0.6},
        {"stress_vol_threshold": 0.5, "crisis_vol_threshold": 0.8, "stress_cap": 0.5, "crisis_cap": 0.1, "recovery_hold_bars": 0, "recovery_exit_vol_threshold": 0.4},
    ],
)
def test_market_regime_config_validation(kwargs: dict[str, Any]) -> None:
    with pytest.raises(ValueError):
        MarketRegimeConfig(**kwargs)


# ---------------------------------------------------------------------------
# §6.1 & §7.3 A0–A4 配对区块消融框架
# ---------------------------------------------------------------------------


def _make_ablation_config(
    *,
    objective: FilterObjective = FilterObjective.DEFENSIVE_IMPROVEMENT,
    max_drawdown_tolerance: float = 0.0,
    max_return_loss_tolerance: float = 0.01,
) -> AblationConfig:
    return AblationConfig(
        fixed_allocation=0.5,
        vol_config=VolatilityTargetConfig(
            fast_window=6,
            slow_window=12,
            periods_per_year=2190.0,
            sigma_target_annual=0.35,
            sigma_floor_annual=0.10,
            w_max=0.5,
        ),
        regime_config=MarketRegimeConfig(
            stress_vol_threshold=0.60,
            crisis_vol_threshold=1.00,
            stress_cap=0.30,
            crisis_cap=0.10,
            er_window=10,
            er_low_threshold=0.25,
            er_low_cap=0.20,
            recovery_hold_bars=3,
            recovery_cap=0.25,
            recovery_exit_vol_threshold=0.50,
        ),
        objective=objective,
        fee_bps=10.0,
        slippage_bps=5.0,
        max_drawdown_tolerance=max_drawdown_tolerance,
        max_return_loss_tolerance=max_return_loss_tolerance,
        block_length=4.0,
        n_resamples=60,
        seed=42,
    )


def test_run_filter_ablation_a0_to_a4_deterministic_with_trend_and_pullback() -> None:
    rng = np.random.default_rng(123)
    # Mix a calm uptrend with a volatile crash segment so all regimes trigger.
    r1 = rng.normal(0.002, 0.008, size=80)
    r2 = rng.normal(-0.012, 0.045, size=35)
    r3 = rng.normal(0.003, 0.009, size=85)
    closes = list(100.0 * np.cumprod(1.0 + np.concatenate([r1, r2, r3])))
    df = _make_4h_df(closes)

    cfg_def = _make_ablation_config(objective=FilterObjective.DEFENSIVE_IMPROVEMENT)
    trend = TrendFollowingStrategy(trend_bars=12, max_hold_bars=40)
    res_1 = run_filter_ablation(trend, df, cfg_def)
    res_2 = run_filter_ablation(trend, df, cfg_def)

    assert res_1 == res_2  # deterministic under fixed seed
    assert res_1.non_authorizing is True
    assert res_1.observations > 100
    assert [s.stage for s in res_1.stages] == [
        AblationStage.A0_FIXED,
        AblationStage.A1_VOL_TARGET,
        AblationStage.A2_REGIME_CAP,
        AblationStage.A3_ER_FILTER,
        AblationStage.A4_RECOVERY_HYSTERESIS,
    ]
    assert len(res_1.incremental_comparisons) == 4
    assert len(res_1.vs_baseline_comparisons) == 4
    # A4 vs A0 must reduce exposure during the volatile crash.
    assert res_1.vs_baseline_comparisons[-1].exposure_delta < 0.0

    # Also works cleanly with STR-PULLBACK-01 under RETURN_IMPROVEMENT objective.
    cfg_ret = _make_ablation_config(objective=FilterObjective.RETURN_IMPROVEMENT)
    pullback = PullbackStrategy(trend_bars=12, zscore_bars=10, entry_z=-1.5, max_hold_bars=8)
    res_pb = run_filter_ablation(pullback, df, cfg_ret)
    assert res_pb.objective is FilterObjective.RETURN_IMPROVEMENT
    assert all(c.mean_return_interval is not None for c in res_pb.incremental_comparisons)


def test_ablation_rejects_peeking_strategy_via_safe05_gate() -> None:
    df = _make_4h_df([100.0 + (i % 5) for i in range(60)])
    cfg = _make_ablation_config()
    with pytest.raises(LookaheadBiasError):
        run_filter_ablation(_PeekingStrategy(), df, cfg)


def test_ablation_handles_insufficient_data_and_validates_config() -> None:
    # Very short post-warmup series (< 2 bars after warmup) -> INSUFFICIENT_DATA.
    df_short = _make_4h_df([100.0 + i for i in range(14)])
    strat = TrendFollowingStrategy(trend_bars=12, max_hold_bars=10)
    res = run_filter_ablation(strat, df_short, _make_ablation_config(), causal_points=1)
    assert res.observations < 2
    assert all(c.verdict is AblationVerdict.INSUFFICIENT_DATA for c in res.incremental_comparisons)

    # Validation checks on AblationConfig and run_filter_ablation inputs.
    base = _make_ablation_config()
    with pytest.raises(ValueError, match="fixed_allocation"):
        AblationConfig(
            fixed_allocation=0.0,
            vol_config=base.vol_config,
            regime_config=base.regime_config,
            objective=FilterObjective.DEFENSIVE_IMPROVEMENT,
        )
    with pytest.raises(ValueError, match="er_window"):
        AblationConfig(
            fixed_allocation=0.5,
            vol_config=base.vol_config,
            regime_config=MarketRegimeConfig(0.5, 0.8, 0.5, 0.1, recovery_hold_bars=2),
            objective=FilterObjective.DEFENSIVE_IMPROVEMENT,
        )
    with pytest.raises(ValueError, match="recovery_hold_bars"):
        AblationConfig(
            fixed_allocation=0.5,
            vol_config=base.vol_config,
            regime_config=MarketRegimeConfig(0.5, 0.8, 0.5, 0.1, er_window=5, er_low_threshold=0.3),
            objective=FilterObjective.DEFENSIVE_IMPROVEMENT,
        )
    with pytest.raises(ValueError, match="at least 3"):
        run_filter_ablation(strat, _make_4h_df([100.0, 101.0]), base)
    with pytest.raises(ValueError, match="operational_safe"):
        run_filter_ablation(strat, df_short, base, operational_safe=[True])
    bad_open = df_short.copy()
    bad_open.loc[bad_open.index[0], "open"] = 0.0
    with pytest.raises(ValueError, match="open prices"):
        run_filter_ablation(strat, bad_open, base, causal_points=1)


def test_ablation_return_and_defensive_verdict_branches() -> None:
    # Construct a deterministic shock series where the trend strategy is still holding
    # through a multi-bar volatile drawdown so volatility/regime caps actively cut drawdown.
    closes = (
        [100.0 + 0.5 * i for i in range(30)]
        + [114.0, 108.0, 113.0, 104.0, 111.0, 96.0, 102.0, 88.0, 80.0, 85.0]
        + [86.0 + 0.5 * i for i in range(40)]
    )
    df = _make_4h_df(closes)
    strat = TrendFollowingStrategy(trend_bars=6, max_hold_bars=60)

    # Defensive objective with generous return loss tolerance -> improved on drawdown-reducing steps.
    res_def = run_filter_ablation(
        strat,
        df,
        _make_ablation_config(objective=FilterObjective.DEFENSIVE_IMPROVEMENT, max_return_loss_tolerance=1.0),
    )
    assert any(c.verdict is AblationVerdict.IMPROVED for c in res_def.vs_baseline_comparisons)

    # Defensive objective with zero return loss tolerance on a strong choppy uptrend where A1 cuts
    # both drawdown and return too much -> exercises the return-loss rejection branch.
    res_def_strict = run_filter_ablation(
        strat,
        df,
        _make_ablation_config(objective=FilterObjective.DEFENSIVE_IMPROVEMENT, max_return_loss_tolerance=0.0),
    )
    assert any(c.verdict is AblationVerdict.NOT_IMPROVED for c in res_def_strict.vs_baseline_comparisons)

    # On a monotonically rising series where mdd == 0, A1 cannot improve drawdown -> NOT_IMPROVED.
    up_df = _make_4h_df([100.0 * (1.01 ** i) for i in range(60)])
    res_up = run_filter_ablation(
        strat,
        up_df,
        _make_ablation_config(objective=FilterObjective.DEFENSIVE_IMPROVEMENT, max_return_loss_tolerance=1.0),
    )
    assert all(c.verdict is AblationVerdict.NOT_IMPROVED for c in res_up.vs_baseline_comparisons)

    # Return objective on same rising series -> NOT_IMPROVED (lower exposure lowers return).
    res_ret = run_filter_ablation(
        strat,
        up_df,
        _make_ablation_config(objective=FilterObjective.RETURN_IMPROVEMENT, max_drawdown_tolerance=0.0),
    )
    assert all(c.verdict is AblationVerdict.NOT_IMPROVED for c in res_ret.vs_baseline_comparisons)
