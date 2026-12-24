"""市场过滤器、四维风险状态接口与 A0–A4 增量消融（PLAN-06，研究规划 §5.2、§6.1、§7.1–§7.3）。

合同要点：
- **显式仓位上限合成**（§5.2）：``w_target = min(w_strategy, w_vol, w_market, w_account, w_scope)``，
  未启用的可选上限取 ``1.0``，不在多层重复连乘降仓系数；运行安全条件不满足时新增风险权限
  强制归零。
- **因果波动率目标**（§5.2）：
  ``sigma_a = max(sqrt(B) * sigma_fast, sqrt(B) * sigma_slow, sigma_floor_a)``，
  ``w_vol = min(w_max, sigma_target_a / sigma_a)``；仅读取 ``<= t`` 历史，warm-up 期间输出 ``NaN``。
- **四类风险分别维护与五态显示**（§7.1–§7.2）：运行安全、所有者风险预算、市场状态、
  资产与交易场所事件各自独立保存原因与状态；``UNKNOWN`` 不能因市场恢复平静自动解除；
  风险收紧即时生效，风险恢复受驻留迟滞（hysteresis）约束。
- **A0–A4 增量消融**（§6.1、§7.3）：策略信号必须经 ``checked_signals()``（SAFE-05）；
  预先声明目标（收益改进或防御改进），在共同样本窗口上用 ``compare_paired_mean()``
  （PLAN-05 配对平稳区块自助法）评估每一层增量，所有输出标记 ``non_authorizing=True``。
"""

from __future__ import annotations

import json
import math
from collections.abc import Sequence
from dataclasses import dataclass, replace
from enum import StrEnum
from numbers import Integral, Real
from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd

from py_core.research.paired_bootstrap import PairedMeanInterval, compare_paired_mean
from py_core.strategies.base import DEFAULT_CAUSAL_POINTS, Strategy, checked_signals

__all__ = [
    "AblationConfig",
    "AblationResult",
    "AblationStage",
    "AblationVerdict",
    "AllocationMode",
    "DimensionStatus",
    "FilterObjective",
    "MarketRegimeConfig",
    "RegimeEvaluation",
    "RiskDimensions",
    "RiskDisplayState",
    "StageComparison",
    "StageMetrics",
    "VolatilityTargetConfig",
    "WeightCaps",
    "combine_target_weight",
    "compute_annualized_volatility",
    "compute_efficiency_ratio",
    "compute_volatility_target_weights",
    "derive_risk_display",
    "evaluate_market_regime",
    "run_filter_ablation",
]


class AllocationMode(StrEnum):
    """研究规划 §5.2：显式区分固定配置比例与波动率目标仓位模式。"""

    FIXED_ALLOCATION = "fixed_allocation"
    VOLATILITY_TARGET = "volatility_target"


class RiskDisplayState(StrEnum):
    """研究规划 §7.1：五态显示与市场策略接口。"""

    NORMAL = "NORMAL"
    STRESS = "STRESS"
    CRISIS = "CRISIS"
    UNKNOWN = "UNKNOWN"
    RECOVERY = "RECOVERY"


class FilterObjective(StrEnum):
    """研究规划 §6.1：预注册的市场过滤器评估目标（不能看到结果后再选）。"""

    RETURN_IMPROVEMENT = "return_improvement"
    DEFENSIVE_IMPROVEMENT = "defensive_improvement"


class AblationStage(StrEnum):
    """研究规划 §7.3：A0–A4 增量消融阶段。"""

    A0_FIXED = "A0_fixed"
    A1_VOL_TARGET = "A1_vol_target"
    A2_REGIME_CAP = "A2_regime_cap"
    A3_ER_FILTER = "A3_er_filter"
    A4_RECOVERY_HYSTERESIS = "A4_recovery_hysteresis"


class AblationVerdict(StrEnum):
    """单步增量的预注册判定结论。"""

    IMPROVED = "IMPROVED"
    NOT_IMPROVED = "NOT_IMPROVED"
    INSUFFICIENT_DATA = "INSUFFICIENT_DATA"


def _validate_unit_weight(name: str, value: float) -> float:
    if (
        isinstance(value, bool)
        or not isinstance(value, Real)
        or not math.isfinite(float(value))
        or float(value) < 0.0
        or float(value) > 1.0
    ):
        raise ValueError(f"{name} must be a finite float in [0, 1], got {value!r}")
    return float(value)


def _validate_positive_float(name: str, value: float) -> float:
    if (
        isinstance(value, bool)
        or not isinstance(value, Real)
        or not math.isfinite(float(value))
        or float(value) <= 0.0
    ):
        raise ValueError(f"{name} must be a finite positive number, got {value!r}")
    return float(value)


def _validate_non_negative_float(name: str, value: float) -> float:
    if (
        isinstance(value, bool)
        or not isinstance(value, Real)
        or not math.isfinite(float(value))
        or float(value) < 0.0
    ):
        raise ValueError(f"{name} must be a finite non-negative number, got {value!r}")
    return float(value)


def _validate_int_min(name: str, value: int, minimum: int) -> int:
    if isinstance(value, bool) or not isinstance(value, Integral) or int(value) < minimum:
        raise ValueError(f"{name} must be an integer >= {minimum}, got {value!r}")
    return int(value)


@dataclass(frozen=True, slots=True)
class WeightCaps:
    """研究规划 §5.2：多层目标权重上限集合（取最小值，不连乘）。"""

    w_strategy: float
    w_vol: float = 1.0
    w_market: float = 1.0
    w_account: float = 1.0
    w_scope: float = 1.0
    operational_safe: bool = True

    def __post_init__(self) -> None:
        _validate_unit_weight("w_strategy", self.w_strategy)
        _validate_unit_weight("w_vol", self.w_vol)
        _validate_unit_weight("w_market", self.w_market)
        _validate_unit_weight("w_account", self.w_account)
        _validate_unit_weight("w_scope", self.w_scope)


def combine_target_weight(caps: WeightCaps) -> float:
    """按 §5.2 合成最终目标权重：运行不安全直接归零，否则取五项上限的最小值。"""
    if not caps.operational_safe:
        return 0.0
    return min(caps.w_strategy, caps.w_vol, caps.w_market, caps.w_account, caps.w_scope)


@dataclass(frozen=True, slots=True)
class VolatilityTargetConfig:
    """研究规划 §5.2：双窗口年化波动率估计与目标仓位参数。"""

    fast_window: int
    slow_window: int
    periods_per_year: float
    sigma_target_annual: float
    sigma_floor_annual: float
    w_max: float = 1.0

    def __post_init__(self) -> None:
        fast = _validate_int_min("fast_window", self.fast_window, 2)
        slow = _validate_int_min("slow_window", self.slow_window, fast)
        if slow < fast:
            raise ValueError("slow_window must be >= fast_window")
        _validate_positive_float("periods_per_year", self.periods_per_year)
        _validate_positive_float("sigma_target_annual", self.sigma_target_annual)
        _validate_positive_float("sigma_floor_annual", self.sigma_floor_annual)
        w_max = _validate_unit_weight("w_max", self.w_max)
        if w_max == 0.0:
            raise ValueError("w_max must be > 0")


def compute_annualized_volatility(close: pd.Series[Any], config: VolatilityTargetConfig) -> pd.Series[Any]:
    """严格因果的双窗口年化波动率：``max(sqrt(B)*sigma_fast, sqrt(B)*sigma_slow, sigma_floor_a)``。"""
    prices = close.astype(float)
    if (prices <= 0.0).any() or not np.all(np.isfinite(prices.to_numpy(dtype=float))):
        raise ValueError("close series must contain finite positive prices")

    returns = prices.pct_change(periods=1, fill_method=None)
    scale = math.sqrt(config.periods_per_year)
    sigma_fast = returns.rolling(window=config.fast_window, min_periods=config.fast_window).std(ddof=1) * scale
    sigma_slow = returns.rolling(window=config.slow_window, min_periods=config.slow_window).std(ddof=1) * scale

    fast_arr = sigma_fast.to_numpy(dtype=float)
    slow_arr = sigma_slow.to_numpy(dtype=float)
    out = np.full(len(prices), float("nan"), dtype=float)
    valid = np.isfinite(fast_arr) & np.isfinite(slow_arr)
    out[valid] = np.maximum(np.maximum(fast_arr[valid], slow_arr[valid]), config.sigma_floor_annual)
    return pd.Series(out, index=prices.index, dtype=float)


def compute_volatility_target_weights(close: pd.Series[Any], config: VolatilityTargetConfig) -> pd.Series[Any]:
    """按 §5.2 计算因果波动率目标上限 ``w_vol = min(w_max, sigma_target_a / sigma_a)``。"""
    sigma_a = compute_annualized_volatility(close, config)
    sigma_arr = sigma_a.to_numpy(dtype=float)
    weights = np.full(len(sigma_arr), float("nan"), dtype=float)
    valid = np.isfinite(sigma_arr)
    weights[valid] = np.minimum(config.w_max, config.sigma_target_annual / sigma_arr[valid])
    return pd.Series(weights, index=close.index, dtype=float)


def compute_efficiency_ratio(close: pd.Series[Any], window: int) -> pd.Series[Any]:
    """因果 Kaufman 趋势效率指标 ``ER = |C_t - C_{t-W}| / sum(|C_k - C_{k-1}|)``（§7.3 A3）。"""
    win = _validate_int_min("window", window, 2)
    prices = close.astype(float)
    if not np.all(np.isfinite(prices.to_numpy(dtype=float))):
        raise ValueError("close series must contain finite prices")

    net_move = (prices - prices.shift(win)).abs().to_numpy(dtype=float)
    path_len = prices.diff().abs().rolling(window=win, min_periods=win).sum().to_numpy(dtype=float)

    er = np.full(len(prices), float("nan"), dtype=float)
    valid = np.isfinite(net_move) & np.isfinite(path_len)
    nonzero = valid & (path_len > 0.0)
    flat = valid & (path_len == 0.0)
    er[nonzero] = np.clip(net_move[nonzero] / path_len[nonzero], 0.0, 1.0)
    er[flat] = 0.0
    return pd.Series(er, index=prices.index, dtype=float)


@dataclass(frozen=True, slots=True)
class DimensionStatus:
    """单一风险维度的独立状态与原因（研究规划 §7.1）。"""

    ok: bool
    reason: str = ""
    since_index: int | None = None


@dataclass(frozen=True, slots=True)
class RiskDimensions:
    """研究规划 §7.1：四类风险分别维护，单一枚举不承担全部事实。"""

    operational_safety: DimensionStatus
    owner_risk_budget: DimensionStatus
    market_state: DimensionStatus
    venue_asset_event: DimensionStatus


def derive_risk_display(
    dimensions: RiskDimensions,
    *,
    raw_market_state: RiskDisplayState,
) -> tuple[RiskDisplayState, float]:
    """从四维独立状态派生五态显示与硬安全闸门（0.0 = 禁止新增风险，1.0 = 放行至上限合成）。

    不变量（§7.1–§7.2）：
    - 运行安全不满足时，恒定显示 ``UNKNOWN`` 且新增风险权限为 ``0.0``，绝不因市场状态恢复
      ``NORMAL`` 而解除；
    - 所有者风险预算或交易所/资产事件不满足时，立即收紧为 ``CRISIS`` 且新增风险权限为 ``0.0``。
    """
    if not dimensions.operational_safety.ok:
        return RiskDisplayState.UNKNOWN, 0.0
    if not dimensions.owner_risk_budget.ok or not dimensions.venue_asset_event.ok:
        return RiskDisplayState.CRISIS, 0.0
    return raw_market_state, 1.0


@dataclass(frozen=True, slots=True)
class MarketRegimeConfig:
    """研究规划 §7.2–§7.3：冻结参考阈值驱动的市场状态机与恢复迟滞配置。"""

    stress_vol_threshold: float
    crisis_vol_threshold: float
    stress_cap: float
    crisis_cap: float
    er_window: int | None = None
    er_low_threshold: float | None = None
    er_low_cap: float = 1.0
    recovery_hold_bars: int = 0
    recovery_cap: float | None = None
    recovery_exit_vol_threshold: float | None = None

    def __post_init__(self) -> None:
        stress_th = _validate_positive_float("stress_vol_threshold", self.stress_vol_threshold)
        crisis_th = _validate_positive_float("crisis_vol_threshold", self.crisis_vol_threshold)
        if crisis_th <= stress_th:
            raise ValueError("crisis_vol_threshold must be > stress_vol_threshold")

        stress_cap = _validate_unit_weight("stress_cap", self.stress_cap)
        crisis_cap = _validate_unit_weight("crisis_cap", self.crisis_cap)
        if crisis_cap > stress_cap:
            raise ValueError("crisis_cap must be <= stress_cap")

        if (self.er_window is None) != (self.er_low_threshold is None):
            raise ValueError("er_window and er_low_threshold must be set together or both omitted")
        if self.er_window is not None and self.er_low_threshold is not None:
            _validate_int_min("er_window", self.er_window, 2)
            er_th = _validate_unit_weight("er_low_threshold", self.er_low_threshold)
            if er_th == 0.0:
                raise ValueError("er_low_threshold must be > 0")
            _validate_unit_weight("er_low_cap", self.er_low_cap)

        hold = _validate_int_min("recovery_hold_bars", self.recovery_hold_bars, 0)
        if self.recovery_cap is not None:
            rec_cap = _validate_unit_weight("recovery_cap", self.recovery_cap)
            if rec_cap < crisis_cap:
                raise ValueError("recovery_cap must be >= crisis_cap")
        if self.recovery_exit_vol_threshold is not None:
            exit_th = _validate_positive_float("recovery_exit_vol_threshold", self.recovery_exit_vol_threshold)
            if exit_th > stress_th:
                raise ValueError("recovery_exit_vol_threshold must be <= stress_vol_threshold")
        if hold == 0 and self.recovery_exit_vol_threshold is not None:
            raise ValueError("recovery_exit_vol_threshold requires recovery_hold_bars > 0")


@dataclass(frozen=True, slots=True)
class RegimeEvaluation:
    """市场过滤器逐 bar 评估结果：五态序列与对应 ``w_market`` 上限序列。"""

    states: tuple[RiskDisplayState, ...]
    market_caps: pd.Series[Any]


def evaluate_market_regime(
    close: pd.Series[Any],
    annualized_vol: pd.Series[Any],
    config: MarketRegimeConfig,
    *,
    operational_safe: Sequence[bool] | None = None,
) -> RegimeEvaluation:
    """逐 bar 评估市场五态与 ``w_market`` 上限（即时收紧 + 可选 ER + 恢复驻留迟滞）。"""
    if len(close) != len(annualized_vol) or not close.index.equals(annualized_vol.index):
        raise ValueError("close and annualized_vol must share an identical index")
    n = len(close)
    if operational_safe is not None and len(operational_safe) != n:
        raise ValueError("operational_safe length must match close length")

    er_values: np.ndarray | None = None
    if config.er_window is not None:
        er_values = compute_efficiency_ratio(close, config.er_window).to_numpy(dtype=float)

    vol_arr = annualized_vol.to_numpy(dtype=float)
    rec_cap = config.recovery_cap if config.recovery_cap is not None else config.stress_cap
    rec_exit_th = (
        config.recovery_exit_vol_threshold
        if config.recovery_exit_vol_threshold is not None
        else config.stress_vol_threshold
    )

    states: list[RiskDisplayState] = []
    caps: list[float] = []
    current = RiskDisplayState.NORMAL
    calm_streak = 0

    for i in range(n):
        op_ok = True if operational_safe is None else bool(operational_safe[i])
        vol = float(vol_arr[i])

        if not op_ok or not math.isfinite(vol):
            # 运行不安全或关键波动率缺失 -> UNKNOWN，强制新增风险权限归零。
            current = RiskDisplayState.UNKNOWN
            calm_streak = 0
            states.append(current)
            caps.append(0.0)
            continue

        # 即时收紧（无滞后）：CRISIS / STRESS 优先。
        if vol >= config.crisis_vol_threshold:
            current = RiskDisplayState.CRISIS
            calm_streak = 0
            cap = config.crisis_cap
        elif vol >= config.stress_vol_threshold:
            if current is RiskDisplayState.CRISIS and config.recovery_hold_bars > 0:
                # 危机尚未降到解除阈值以下，不自动跳回较低档。
                cap = config.crisis_cap
            else:
                current = RiskDisplayState.STRESS
                calm_streak = 0
                cap = config.stress_cap
        else:
            # 波动率低于 stress 阈值：检查是否需要经过 RECOVERY 驻留迟滞。
            if config.recovery_hold_bars > 0 and current in (
                RiskDisplayState.CRISIS,
                RiskDisplayState.RECOVERY,
                RiskDisplayState.UNKNOWN,
            ):
                if vol <= rec_exit_th:
                    calm_streak += 1
                    if calm_streak >= config.recovery_hold_bars:
                        current = RiskDisplayState.NORMAL
                        calm_streak = 0
                        cap = 1.0
                    else:
                        current = RiskDisplayState.RECOVERY
                        cap = rec_cap
                else:
                    # 虽低于 stress，但尚未跌破恢复迟滞下沿 -> 维持紧缩。
                    calm_streak = 0
                    if current is RiskDisplayState.CRISIS:
                        cap = config.crisis_cap
                    elif current is RiskDisplayState.UNKNOWN:
                        cap = 0.0
                    else:
                        cap = rec_cap
            else:
                current = RiskDisplayState.NORMAL
                calm_streak = 0
                cap = 1.0

        # A3：可选趋势效率指标 ER，只做上限取小（不连乘）。
        if er_values is not None and config.er_low_threshold is not None:
            er_i = float(er_values[i])
            if not math.isfinite(er_i):
                cap = float("nan")
            elif er_i < config.er_low_threshold:
                cap = min(cap, config.er_low_cap)

        states.append(current)
        caps.append(cap)

    return RegimeEvaluation(states=tuple(states), market_caps=pd.Series(caps, index=close.index, dtype=float))


@dataclass(frozen=True, slots=True)
class AblationConfig:
    """研究规划 §6.1 & §7.3：A0–A4 配对消融配置（须预声明目标与容忍范围）。"""

    fixed_allocation: float
    vol_config: VolatilityTargetConfig
    regime_config: MarketRegimeConfig
    objective: FilterObjective
    fee_bps: float = 10.0
    slippage_bps: float = 5.0
    max_drawdown_tolerance: float = 0.0
    max_return_loss_tolerance: float = 0.0
    block_length: float = 6.0
    n_resamples: int = 200
    alpha: float = 0.05
    seed: int = 42

    def __post_init__(self) -> None:
        alloc = _validate_unit_weight("fixed_allocation", self.fixed_allocation)
        if alloc == 0.0:
            raise ValueError("fixed_allocation must be > 0")
        _validate_non_negative_float("fee_bps", self.fee_bps)
        _validate_non_negative_float("slippage_bps", self.slippage_bps)
        _validate_non_negative_float("max_drawdown_tolerance", self.max_drawdown_tolerance)
        _validate_non_negative_float("max_return_loss_tolerance", self.max_return_loss_tolerance)
        _validate_positive_float("block_length", self.block_length)
        _validate_int_min("n_resamples", self.n_resamples, 20)
        if self.regime_config.er_window is None or self.regime_config.er_low_threshold is None:
            raise ValueError("A0-A4 ablation requires regime_config with er_window and er_low_threshold")
        if self.regime_config.recovery_hold_bars < 1:
            raise ValueError("A0-A4 ablation requires regime_config.recovery_hold_bars >= 1")


@dataclass(frozen=True, slots=True)
class StageMetrics:
    """单个消融阶段在共同样本窗口上的净值、回撤、暴露与换手摘要。"""

    stage: AblationStage
    observations: int
    mean_bar_return: float
    total_return: float
    max_drawdown: float
    mean_exposure: float
    turnover: float


@dataclass(frozen=True, slots=True)
class StageComparison:
    """两阶段配对区块比较结论（候选相对基准）。"""

    candidate: AblationStage
    benchmark: AblationStage
    objective: FilterObjective
    mean_return_interval: PairedMeanInterval | None
    drawdown_improvement: float
    exposure_delta: float
    verdict: AblationVerdict
    reason: str


def _finite_or_none(value: float | None) -> float | None:
    if value is None:
        return None
    return value if math.isfinite(value) else None


def _stage_metrics_to_dict(metrics: StageMetrics) -> dict[str, Any]:
    return {
        "stage": metrics.stage.value,
        "observations": metrics.observations,
        "mean_bar_return": _finite_or_none(metrics.mean_bar_return),
        "total_return": _finite_or_none(metrics.total_return),
        "max_drawdown": _finite_or_none(metrics.max_drawdown),
        "mean_exposure": _finite_or_none(metrics.mean_exposure),
        "turnover": _finite_or_none(metrics.turnover),
    }


def _stage_comparison_to_dict(comp: StageComparison) -> dict[str, Any]:
    interval = comp.mean_return_interval
    interval_dict: dict[str, float | None] | None = None
    if interval is not None:
        interval_dict = {
            "mean_difference": _finite_or_none(interval.mean_difference),
            "lower": _finite_or_none(interval.lower),
            "upper": _finite_or_none(interval.upper),
            "one_sided_lower": _finite_or_none(interval.one_sided_lower),
        }
    return {
        "candidate": comp.candidate.value,
        "benchmark": comp.benchmark.value,
        "objective": comp.objective.value,
        "mean_return_interval": interval_dict,
        "drawdown_improvement": _finite_or_none(comp.drawdown_improvement),
        "exposure_delta": _finite_or_none(comp.exposure_delta),
        "verdict": comp.verdict.value,
        "reason": comp.reason,
    }


@dataclass(frozen=True, slots=True)
class AblationResult:
    """PLAN-06 A0–A4 完整配对消融报告（研究用途，非授权）。"""

    objective: FilterObjective
    observations: int
    stages: tuple[StageMetrics, ...]
    incremental_comparisons: tuple[StageComparison, ...]
    vs_baseline_comparisons: tuple[StageComparison, ...]
    non_authorizing: bool = True

    def to_dict(self) -> dict[str, Any]:
        return {
            "non_authorizing": self.non_authorizing,
            "objective": self.objective.value,
            "observations": self.observations,
            "stages": [_stage_metrics_to_dict(stage) for stage in self.stages],
            "incremental_comparisons": [
                _stage_comparison_to_dict(comp)
                for comp in self.incremental_comparisons
            ],
            "vs_baseline_comparisons": [
                _stage_comparison_to_dict(comp)
                for comp in self.vs_baseline_comparisons
            ],
        }

    def to_markdown(self) -> str:
        lines = [
            "# A0–A4 市场过滤器增量消融报告（非交易授权）",
            "",
            f"- Objective: `{self.objective.value}`",
            f"- Common post-warmup observations: `{self.observations}`",
            f"- non_authorizing: `{self.non_authorizing}`",
            "",
            "## 阶段指标",
            "",
            "| Stage | Obs | Mean Bar Return | Total Return | Max Drawdown | Mean Exposure | Turnover |",
            "| --- | ---: | ---: | ---: | ---: | ---: | ---: |",
        ]
        for s in self.stages:
            lines.append(
                f"| `{s.stage.value}` | {s.observations} | {s.mean_bar_return:.6f} | "
                f"{s.total_return:.6f} | {s.max_drawdown:.6f} | "
                f"{s.mean_exposure:.4f} | {s.turnover:.4f} |"
            )
        lines.extend(
            [
                "",
                "## 增量比较（相邻阶段）",
                "",
                "| Candidate | Benchmark | Mean Diff | 1-Sided Lower | DD Improvement | Exposure Delta | Verdict | Reason |",
                "| --- | --- | ---: | ---: | ---: | ---: | --- | --- |",
            ]
        )
        for comp in self.incremental_comparisons:
            iv = comp.mean_return_interval
            diff_txt = "n/a" if iv is None else f"{iv.mean_difference:.6f}"
            low_txt = "n/a" if iv is None else f"{iv.one_sided_lower:.6f}"
            lines.append(
                f"| `{comp.candidate.value}` | `{comp.benchmark.value}` | "
                f"{diff_txt} | {low_txt} | {comp.drawdown_improvement:.6f} | "
                f"{comp.exposure_delta:.4f} | {comp.verdict.value} | {comp.reason} |"
            )
        lines.extend(
            [
                "",
                "## 相对 A0 基线比较",
                "",
                "| Candidate | Benchmark | Mean Diff | 1-Sided Lower | DD Improvement | Exposure Delta | Verdict | Reason |",
                "| --- | --- | ---: | ---: | ---: | ---: | --- | --- |",
            ]
        )
        for comp in self.vs_baseline_comparisons:
            iv = comp.mean_return_interval
            diff_txt = "n/a" if iv is None else f"{iv.mean_difference:.6f}"
            low_txt = "n/a" if iv is None else f"{iv.one_sided_lower:.6f}"
            lines.append(
                f"| `{comp.candidate.value}` | `{comp.benchmark.value}` | "
                f"{diff_txt} | {low_txt} | {comp.drawdown_improvement:.6f} | "
                f"{comp.exposure_delta:.4f} | {comp.verdict.value} | {comp.reason} |"
            )
        lines.append("")
        return "\n".join(lines)

    def export_json(self, path: Path) -> Path:
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(
            json.dumps(self.to_dict(), ensure_ascii=False, indent=2, allow_nan=False)
            + "\n",
            encoding="utf-8",
        )
        return path

    def export_markdown(self, path: Path) -> Path:
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(self.to_markdown(), encoding="utf-8")
        return path


def _simulate_weighted_net_returns(
    open_prices: pd.Series[Any],
    target_weights: pd.Series[Any],
    *,
    fee_bps: float,
    slippage_bps: float,
) -> tuple[np.ndarray, np.ndarray, np.ndarray]:
    """按 next-bar-open 语义与线性费率/滑点计算每 bar 净收益、持仓暴露与单边换手。"""
    positions = target_weights.shift(1).fillna(0.0).to_numpy(dtype=float)
    opens = open_prices.to_numpy(dtype=float)
    fwd_ret = np.zeros(len(opens), dtype=float)
    fwd_ret[:-1] = (opens[1:] - opens[:-1]) / opens[:-1]

    turnover = np.empty(len(positions), dtype=float)
    turnover[0] = abs(positions[0])
    turnover[1:] = np.abs(positions[1:] - positions[:-1])

    cost_rate = turnover * (fee_bps + slippage_bps) / 10000.0
    net_ret = positions * fwd_ret - cost_rate
    return net_ret, positions, turnover


def _max_drawdown(returns: np.ndarray) -> float:
    equity = np.cumprod(1.0 + returns)
    peaks = np.maximum.accumulate(equity)
    drawdowns = 1.0 - equity / peaks
    return float(np.max(drawdowns)) if drawdowns.size > 0 else 0.0


def _compare_pair(
    candidate: StageMetrics,
    benchmark: StageMetrics,
    cand_returns: np.ndarray,
    bench_returns: np.ndarray,
    config: AblationConfig,
    rng: np.random.Generator,
) -> StageComparison:
    drawdown_improvement = benchmark.max_drawdown - candidate.max_drawdown
    exposure_delta = candidate.mean_exposure - benchmark.mean_exposure

    if len(cand_returns) < 2:
        return StageComparison(
            candidate=candidate.stage,
            benchmark=benchmark.stage,
            objective=config.objective,
            mean_return_interval=None,
            drawdown_improvement=drawdown_improvement,
            exposure_delta=exposure_delta,
            verdict=AblationVerdict.INSUFFICIENT_DATA,
            reason="fewer than two common post-warmup bars available for paired bootstrap",
        )

    matrix = np.column_stack((bench_returns, cand_returns))
    interval = compare_paired_mean(
        matrix,
        block_length=config.block_length,
        n_resamples=config.n_resamples,
        rng=rng,
        alpha=config.alpha,
    )

    if config.objective is FilterObjective.RETURN_IMPROVEMENT:
        dd_ok = drawdown_improvement >= -config.max_drawdown_tolerance
        ret_ok = interval.one_sided_lower > 0.0
        if ret_ok and dd_ok:
            verdict = AblationVerdict.IMPROVED
            reason = "one-sided paired return lower bound > 0 within drawdown tolerance"
        elif not ret_ok:
            verdict = AblationVerdict.NOT_IMPROVED
            reason = "one-sided paired return lower bound <= 0"
        else:
            verdict = AblationVerdict.NOT_IMPROVED
            reason = "max drawdown worsened beyond pre-registered tolerance"
    else:
        dd_ok = drawdown_improvement > 0.0
        ret_ok = interval.one_sided_lower >= -config.max_return_loss_tolerance
        if dd_ok and ret_ok:
            verdict = AblationVerdict.IMPROVED
            reason = "max drawdown improved with paired return lower bound within loss tolerance"
        elif not dd_ok:
            verdict = AblationVerdict.NOT_IMPROVED
            reason = "max drawdown did not improve"
        else:
            verdict = AblationVerdict.NOT_IMPROVED
            reason = "paired return lower bound dropped beyond pre-registered loss tolerance"

    return StageComparison(
        candidate=candidate.stage,
        benchmark=benchmark.stage,
        objective=config.objective,
        mean_return_interval=interval,
        drawdown_improvement=drawdown_improvement,
        exposure_delta=exposure_delta,
        verdict=verdict,
        reason=reason,
    )


def run_filter_ablation(
    strategy: Strategy,
    df: pd.DataFrame,
    config: AblationConfig,
    *,
    causal_points: int = DEFAULT_CAUSAL_POINTS,
    operational_safe: Sequence[bool] | None = None,
) -> AblationResult:
    """运行 A0–A4 市场过滤器增量消融，信号经 ``checked_signals()`` 因果核验。"""
    if len(df) < 3:
        raise ValueError("at least 3 OHLCV bars are required for ablation")
    if operational_safe is not None and len(operational_safe) != len(df):
        raise ValueError("operational_safe length must match df length")

    raw_signal, _ = checked_signals(strategy, df, points=causal_points)
    close = df["close"].astype(float)
    open_prices = df["open"].astype(float)
    if (open_prices <= 0.0).any() or not np.all(np.isfinite(open_prices.to_numpy(dtype=float))):
        raise ValueError("open prices must be finite positive numbers")

    ann_vol = compute_annualized_volatility(close, config.vol_config)
    w_vol_series = compute_volatility_target_weights(close, config.vol_config)

    # A2：仅 STRESS/CRISIS 仓位限制（关闭 ER 与恢复迟滞）。
    cfg_a2 = replace(
        config.regime_config,
        er_window=None,
        er_low_threshold=None,
        er_low_cap=1.0,
        recovery_hold_bars=0,
        recovery_exit_vol_threshold=None,
    )
    # A3：加入 ER 过滤（仍关闭恢复迟滞）。
    cfg_a3 = replace(
        config.regime_config,
        recovery_hold_bars=0,
        recovery_exit_vol_threshold=None,
    )
    # A4：完整配置（含恢复驻留与迟滞）。
    cfg_a4 = config.regime_config

    eval_a2 = evaluate_market_regime(close, ann_vol, cfg_a2, operational_safe=operational_safe)
    eval_a3 = evaluate_market_regime(close, ann_vol, cfg_a3, operational_safe=operational_safe)
    eval_a4 = evaluate_market_regime(close, ann_vol, cfg_a4, operational_safe=operational_safe)

    sig_arr = raw_signal.to_numpy(dtype=float)
    vol_w_arr = w_vol_series.to_numpy(dtype=float)
    cap_a2_arr = eval_a2.market_caps.to_numpy(dtype=float)
    cap_a3_arr = eval_a3.market_caps.to_numpy(dtype=float)
    cap_a4_arr = eval_a4.market_caps.to_numpy(dtype=float)

    stage_order = (
        AblationStage.A0_FIXED,
        AblationStage.A1_VOL_TARGET,
        AblationStage.A2_REGIME_CAP,
        AblationStage.A3_ER_FILTER,
        AblationStage.A4_RECOVERY_HYSTERESIS,
    )
    weight_lists: dict[AblationStage, list[float]] = {stage: [] for stage in stage_order}

    for i in range(len(df)):
        op_ok = True if operational_safe is None else bool(operational_safe[i])
        sig_i = float(sig_arr[i])
        w_strat = 0.0 if not math.isfinite(sig_i) else min(1.0, max(0.0, sig_i)) * config.fixed_allocation
        w_vol_i = float(vol_w_arr[i])
        c2_i = float(cap_a2_arr[i])
        c3_i = float(cap_a3_arr[i])
        c4_i = float(cap_a4_arr[i])

        weight_lists[AblationStage.A0_FIXED].append(
            combine_target_weight(WeightCaps(w_strategy=w_strat, operational_safe=op_ok))
        )
        weight_lists[AblationStage.A1_VOL_TARGET].append(
            combine_target_weight(
                WeightCaps(w_strategy=w_strat, w_vol=w_vol_i if math.isfinite(w_vol_i) else 0.0, operational_safe=op_ok)
            )
        )
        weight_lists[AblationStage.A2_REGIME_CAP].append(
            combine_target_weight(
                WeightCaps(
                    w_strategy=w_strat,
                    w_vol=w_vol_i if math.isfinite(w_vol_i) else 0.0,
                    w_market=c2_i if math.isfinite(c2_i) else 0.0,
                    operational_safe=op_ok,
                )
            )
        )
        weight_lists[AblationStage.A3_ER_FILTER].append(
            combine_target_weight(
                WeightCaps(
                    w_strategy=w_strat,
                    w_vol=w_vol_i if math.isfinite(w_vol_i) else 0.0,
                    w_market=c3_i if math.isfinite(c3_i) else 0.0,
                    operational_safe=op_ok,
                )
            )
        )
        weight_lists[AblationStage.A4_RECOVERY_HYSTERESIS].append(
            combine_target_weight(
                WeightCaps(
                    w_strategy=w_strat,
                    w_vol=w_vol_i if math.isfinite(w_vol_i) else 0.0,
                    w_market=c4_i if math.isfinite(c4_i) else 0.0,
                    operational_safe=op_ok,
                )
            )
        )

    # 共同后预热窗口：所有阶段都具备有效信号、波动率与 ER，且排除无下一开盘价的末根 bar。
    ready_mask = np.isfinite(sig_arr) & np.isfinite(vol_w_arr) & np.isfinite(cap_a3_arr)
    ready_indices = np.flatnonzero(ready_mask)
    # 信号在 t 产出、t+1 开盘生效，因此有效收益区间起点为首个就绪信号之后的下一根。
    eval_start = int(ready_indices[0]) + 1 if ready_indices.size > 0 else len(df)
    eval_end = len(df) - 1  # 不含最后一根（无 next_open）

    stage_metrics: dict[AblationStage, StageMetrics] = {}
    stage_returns: dict[AblationStage, np.ndarray] = {}

    for stage in stage_order:
        w_series = pd.Series(weight_lists[stage], index=df.index, dtype=float)
        net_ret, pos, turnover = _simulate_weighted_net_returns(
            open_prices,
            w_series,
            fee_bps=config.fee_bps,
            slippage_bps=config.slippage_bps,
        )
        if eval_start < eval_end:
            sl_ret = net_ret[eval_start:eval_end]
            sl_pos = pos[eval_start:eval_end]
            sl_turn = turnover[eval_start:eval_end]
            obs = int(sl_ret.size)
            mean_ret = float(np.mean(sl_ret))
            tot_ret = float(np.prod(1.0 + sl_ret) - 1.0)
            mdd = _max_drawdown(sl_ret)
            mean_exp = float(np.mean(sl_pos))
            total_turn = float(np.sum(sl_turn))
        else:
            sl_ret = np.empty(0, dtype=float)
            obs = 0
            mean_ret = 0.0
            tot_ret = 0.0
            mdd = 0.0
            mean_exp = 0.0
            total_turn = 0.0

        stage_returns[stage] = sl_ret
        stage_metrics[stage] = StageMetrics(
            stage=stage,
            observations=obs,
            mean_bar_return=mean_ret,
            total_return=tot_ret,
            max_drawdown=mdd,
            mean_exposure=mean_exp,
            turnover=total_turn,
        )

    rng = np.random.default_rng(config.seed)
    incremental = tuple(
        _compare_pair(
            stage_metrics[stage_order[idx]],
            stage_metrics[stage_order[idx - 1]],
            stage_returns[stage_order[idx]],
            stage_returns[stage_order[idx - 1]],
            config,
            rng,
        )
        for idx in range(1, len(stage_order))
    )
    vs_baseline = tuple(
        _compare_pair(
            stage_metrics[stage],
            stage_metrics[AblationStage.A0_FIXED],
            stage_returns[stage],
            stage_returns[AblationStage.A0_FIXED],
            config,
            rng,
        )
        for stage in stage_order[1:]
    )

    return AblationResult(
        objective=config.objective,
        observations=stage_metrics[AblationStage.A0_FIXED].observations,
        stages=tuple(stage_metrics[s] for s in stage_order),
        incremental_comparisons=incremental,
        vs_baseline_comparisons=vs_baseline,
    )
