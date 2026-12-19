"""多候选实验族评估、§12.3 轮次裁定与离线报告导出。

将仓库已有的统计校验（PLAN-05：``hac.estimate_sharpe_hac``、
``paired_bootstrap.compare_paired_mean`` / ``evaluate_fixed_family``）、准入门禁
（SAFE-05 / D1：``admission.evaluate_admission``）与纸面影子回放产物（PLAN-10：
``paper_replay.PaperReplayResult``）汇总为可复现的 JSON / Markdown 研究报告。

严格离线、确定性：无网络 I/O、无交易所连接、不具任何实盘交易授权效力（全部报告
携带 ``non_authorizing=True``）。
"""

from __future__ import annotations

import json
import math
from collections import Counter
from collections.abc import Sequence
from dataclasses import dataclass
from decimal import Decimal
from enum import StrEnum
from numbers import Integral, Real
from pathlib import Path
from typing import Any

import numpy as np

from py_core.research.admission import evaluate_admission
from py_core.research.experiments import BlindSetAccessLog, ExperimentRegistry
from py_core.research.hac import HacStatus, estimate_sharpe_hac
from py_core.research.paired_bootstrap import (
    compare_paired_mean,
    evaluate_fixed_family,
)
from py_core.research.paper_replay import PaperReplayResult

__all__ = [
    "CandidateEvaluationConfig",
    "CandidateInput",
    "CandidateReport",
    "FamilyEvaluationReport",
    "RegistrySummaryReport",
    "RoundDecision",
    "candidate_from_paper_replay",
    "evaluate_candidate_family",
    "extract_period_returns",
    "summarize_experiment_registry",
]


class RoundDecision(StrEnum):
    """研究规划 §12.3：每轮实验结束后的四选一确定性裁定。"""

    CONTINUE = "continue"
    GATHER_MORE_INFO = "gather_more_info"
    CREATE_NEW_VERSION = "create_new_version"
    STOP = "stop"


def _require_nonempty_str(value: str, name: str) -> str:
    if not isinstance(value, str) or not value.strip():
        raise ValueError(f"{name} must be a non-empty string, got {value!r}")
    return value


def _require_finite_float(value: float, name: str) -> float:
    if isinstance(value, bool) or not isinstance(value, Real):
        raise TypeError(f"{name} must be a finite real number, got {value!r}")
    result = float(value)
    if not math.isfinite(result):
        raise ValueError(f"{name} must be finite, got {value!r}")
    return result


def _require_int_min(value: int, name: str, minimum: int) -> int:
    if isinstance(value, bool) or not isinstance(value, Integral) or int(value) < minimum:
        raise ValueError(f"{name} must be an integer >= {minimum}, got {value!r}")
    return int(value)


def _finite_or_none(value: float | None) -> float | None:
    if value is None:
        return None
    return value if math.isfinite(value) else None


def _fmt_float(value: float | None, digits: int = 6) -> str:
    return "n/a" if value is None else f"{value:.{digits}f}"


def _fmt_decimal(value: Decimal | None) -> str:
    return "n/a" if value is None else str(value)


def _write_json(path: Path, payload: dict[str, Any]) -> Path:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(
        json.dumps(payload, ensure_ascii=False, indent=2, allow_nan=False) + "\n",
        encoding="utf-8",
    )
    return path


def _write_text(path: Path, content: str) -> Path:
    path.parent.mkdir(parents=True, exist_ok=True)
    path.write_text(content, encoding="utf-8")
    return path


def _validate_returns_tuple(values: Sequence[float], name: str) -> tuple[float, ...]:
    if not values:
        raise ValueError(f"{name} must not be empty.")
    cleaned = tuple(_require_finite_float(v, f"{name}[]") for v in values)
    return cleaned


@dataclass(frozen=True, slots=True)
class CandidateEvaluationConfig:
    """多候选实验族统计评估与 §12.3 裁定参数。"""

    hac_lag: int = 4
    bootstrap_block_length: float = 5.0
    bootstrap_resamples: int = 400
    alpha: float = 0.05
    family_alpha: float = 0.05
    random_seed: int = 42
    min_observations: int = 20
    require_admission: bool = False

    def __post_init__(self) -> None:
        _require_int_min(self.hac_lag, "hac_lag", 0)
        block_len = _require_finite_float(
            self.bootstrap_block_length, "bootstrap_block_length"
        )
        if block_len < 1.0:
            raise ValueError(
                f"bootstrap_block_length must be >= 1.0, got {block_len!r}"
            )
        _require_int_min(self.bootstrap_resamples, "bootstrap_resamples", 2)
        alpha = _require_finite_float(self.alpha, "alpha")
        if not (0.0 < alpha < 1.0):
            raise ValueError(f"alpha must be in (0, 1), got {alpha!r}")
        family_alpha = _require_finite_float(self.family_alpha, "family_alpha")
        if not (0.0 < family_alpha < 1.0):
            raise ValueError(f"family_alpha must be in (0, 1), got {family_alpha!r}")
        _require_int_min(self.random_seed, "random_seed", 0)
        _require_int_min(self.min_observations, "min_observations", 2)


@dataclass(frozen=True, slots=True)
class CandidateInput:
    """单个候选策略的对齐周期收益序列与可选账本摘要。"""

    name: str
    returns: tuple[float, ...]
    trial_id: str | None = None
    final_nav: Decimal | None = None
    max_drawdown: Decimal | None = None
    all_in_pnl_cny: Decimal | None = None

    def __post_init__(self) -> None:
        _require_nonempty_str(self.name, "name")
        object.__setattr__(
            self,
            "returns",
            _validate_returns_tuple(self.returns, f"returns({self.name})"),
        )


def extract_period_returns(result: PaperReplayResult) -> tuple[float, ...]:
    """从 ``PaperReplayResult`` 的单位净值序列提取逐周期净收益。"""
    if not result.observations:
        raise ValueError("PaperReplayResult has no observations.")
    returns: list[float] = []
    prev_nav = Decimal(1)
    for obs in result.observations:
        if obs.nav is None or obs.nav <= Decimal(0):
            raise ValueError(
                f"observation bar {obs.bar_index} has non-positive or missing nav: {obs.nav!r}"
            )
        period_ret = (obs.nav - prev_nav) / prev_nav
        returns.append(float(period_ret))
        prev_nav = obs.nav
    return tuple(returns)


def candidate_from_paper_replay(
    name: str,
    result: PaperReplayResult,
    *,
    trial_id: str | None = None,
) -> CandidateInput:
    """将一次 ``PLAN-10`` 离线纸面回放产物转换为候选评估输入。"""
    returns = extract_period_returns(result)
    drawdowns = [obs.drawdown for obs in result.observations if obs.drawdown is not None]
    max_dd = max(drawdowns) if drawdowns else None
    return CandidateInput(
        name=name,
        returns=returns,
        trial_id=trial_id,
        final_nav=result.final_nav,
        max_drawdown=max_dd,
        all_in_pnl_cny=result.cny_summary.get("all_in_pnl_cny"),
    )


@dataclass(frozen=True, slots=True)
class CandidateReport:
    """单个候选的 HAC、配对自助法、准入门禁与 §12.3 裁定明细。"""

    name: str
    trial_id: str | None
    n_observations: int
    mean_return: float
    hac_status: HacStatus
    hac_sharpe: float | None
    hac_se: float | None
    hac_lag: int
    adjacent_hac_statuses: tuple[tuple[int, HacStatus], ...]
    paired_mean_diff: float
    paired_ci_lower: float
    paired_ci_upper: float
    paired_one_sided_lower: float
    admitted: bool | None
    admission_reasons: tuple[str, ...]
    final_nav: Decimal | None
    max_drawdown: Decimal | None
    all_in_pnl_cny: Decimal | None
    decision: RoundDecision
    decision_reason: str

    def to_dict(self) -> dict[str, Any]:
        return {
            "name": self.name,
            "trial_id": self.trial_id,
            "n_observations": self.n_observations,
            "mean_return": _finite_or_none(self.mean_return),
            "hac_status": self.hac_status.value,
            "hac_sharpe": _finite_or_none(self.hac_sharpe),
            "hac_se": _finite_or_none(self.hac_se),
            "hac_lag": self.hac_lag,
            "adjacent_hac_statuses": [
                {"lag": lag, "status": status.value}
                for lag, status in self.adjacent_hac_statuses
            ],
            "paired_mean_diff": _finite_or_none(self.paired_mean_diff),
            "paired_ci_lower": _finite_or_none(self.paired_ci_lower),
            "paired_ci_upper": _finite_or_none(self.paired_ci_upper),
            "paired_one_sided_lower": _finite_or_none(self.paired_one_sided_lower),
            "admitted": self.admitted,
            "admission_reasons": list(self.admission_reasons),
            "final_nav": None if self.final_nav is None else str(self.final_nav),
            "max_drawdown": None if self.max_drawdown is None else str(self.max_drawdown),
            "all_in_pnl_cny": (
                None if self.all_in_pnl_cny is None else str(self.all_in_pnl_cny)
            ),
            "decision": self.decision.value,
            "decision_reason": self.decision_reason,
        }


@dataclass(frozen=True, slots=True)
class FamilyEvaluationReport:
    """多候选实验族配对评估报告（固定 ``non_authorizing=True``）。"""

    benchmark_name: str
    n_observations: int
    benchmark_hac_status: HacStatus
    benchmark_hac_sharpe: float | None
    benchmark_hac_se: float | None
    candidates: tuple[CandidateReport, ...]
    fixed_family_winner: str
    fixed_family_mean_diff: float
    fixed_family_p_value: float
    round_decision: RoundDecision
    round_reason: str
    non_authorizing: bool = True

    def to_dict(self) -> dict[str, Any]:
        return {
            "non_authorizing": self.non_authorizing,
            "benchmark_name": self.benchmark_name,
            "n_observations": self.n_observations,
            "benchmark_hac_status": self.benchmark_hac_status.value,
            "benchmark_hac_sharpe": _finite_or_none(self.benchmark_hac_sharpe),
            "benchmark_hac_se": _finite_or_none(self.benchmark_hac_se),
            "fixed_family_winner": self.fixed_family_winner,
            "fixed_family_mean_diff": _finite_or_none(self.fixed_family_mean_diff),
            "fixed_family_p_value": _finite_or_none(self.fixed_family_p_value),
            "round_decision": self.round_decision.value,
            "round_reason": self.round_reason,
            "candidates": [cand.to_dict() for cand in self.candidates],
        }

    def to_markdown(self) -> str:
        lines = [
            "# 多候选实验族评估报告（非交易授权）",
            "",
            (
                f"- Benchmark: `{self.benchmark_name}` (n={self.n_observations}, "
                f"HAC={self.benchmark_hac_status.value}, "
                f"Sharpe={_fmt_float(self.benchmark_hac_sharpe, 4)}, "
                f"SE={_fmt_float(self.benchmark_hac_se, 4)})"
            ),
            (
                f"- Fixed-family winner: `{self.fixed_family_winner}` "
                f"(mean_diff={self.fixed_family_mean_diff:.6f}, "
                f"p_value={self.fixed_family_p_value:.4f})"
            ),
            (
                f"- Round decision (§12.3): **{self.round_decision.value}** "
                f"({self.round_reason})"
            ),
            f"- non_authorizing: `{self.non_authorizing}`",
            "",
            "| Candidate | HAC | Sharpe | Paired Diff | 1-Sided Lower | Admitted | All-In CNY | Decision |",
            "| --- | --- | ---: | ---: | ---: | --- | ---: | --- |",
        ]
        for c in self.candidates:
            admitted_txt = "n/a" if c.admitted is None else str(c.admitted)
            lines.append(
                f"| `{c.name}` | {c.hac_status.value} | {_fmt_float(c.hac_sharpe, 4)} | "
                f"{c.paired_mean_diff:.6f} | {c.paired_one_sided_lower:.6f} | "
                f"{admitted_txt} | {_fmt_decimal(c.all_in_pnl_cny)} | {c.decision.value} |"
            )
        lines.append("")
        return "\n".join(lines)

    def export_json(self, path: Path) -> Path:
        return _write_json(path, self.to_dict())

    def export_markdown(self, path: Path) -> Path:
        return _write_text(path, self.to_markdown())


@dataclass(frozen=True, slots=True)
class RegistrySummaryReport:
    """实验台账准入与分布汇总报告（固定 ``non_authorizing=True``）。"""

    total_trials: int
    admitted_count: int
    denied_count: int
    families: dict[str, int]
    causal_checks: dict[str, int]
    trials: tuple[dict[str, Any], ...]
    non_authorizing: bool = True

    def to_dict(self) -> dict[str, Any]:
        return {
            "non_authorizing": self.non_authorizing,
            "total_trials": self.total_trials,
            "admitted_count": self.admitted_count,
            "denied_count": self.denied_count,
            "families": dict(self.families),
            "causal_checks": dict(self.causal_checks),
            "trials": list(self.trials),
        }

    def to_markdown(self) -> str:
        lines = [
            "# 实验台账准入汇总报告（非交易授权）",
            "",
            f"- Total trials: {self.total_trials}",
            f"- Admitted: {self.admitted_count} / Denied: {self.denied_count}",
            f"- Families: {json.dumps(self.families, ensure_ascii=False, sort_keys=True)}",
            f"- Causal checks: {json.dumps(self.causal_checks, ensure_ascii=False, sort_keys=True)}",
            f"- non_authorizing: `{self.non_authorizing}`",
            "",
            "| Trial ID | Family | Status | Causal Check | Blind Set | Admitted |",
            "| --- | --- | --- | --- | --- | --- |",
        ]
        for row in self.trials:
            lines.append(
                f"| `{row['trial_id']}` | `{row['family_id']}` | {row['status']} | "
                f"{row['causal_check']} | {row['blind_set_id'] or 'none'} | {row['admitted']} |"
            )
        lines.append("")
        return "\n".join(lines)

    def export_json(self, path: Path) -> Path:
        return _write_json(path, self.to_dict())

    def export_markdown(self, path: Path) -> Path:
        return _write_text(path, self.to_markdown())


def _decide_candidate(
    *,
    n_observations: int,
    hac_status: HacStatus,
    paired_mean_diff: float,
    paired_one_sided_lower: float,
    family_p_value: float,
    admitted: bool | None,
    all_in_pnl_cny: Decimal | None,
    config: CandidateEvaluationConfig,
) -> tuple[RoundDecision, str]:
    if n_observations < config.min_observations:
        return (
            RoundDecision.GATHER_MORE_INFO,
            f"observations {n_observations} < min_observations {config.min_observations}",
        )
    if hac_status is not HacStatus.OK:
        return (
            RoundDecision.GATHER_MORE_INFO,
            f"HAC status is {hac_status.value}",
        )
    if config.require_admission and admitted is not True:
        return (
            RoundDecision.CREATE_NEW_VERSION,
            "admission gate not satisfied for this candidate",
        )
    positive_cny = all_in_pnl_cny is None or all_in_pnl_cny > Decimal(0)
    if (
        paired_one_sided_lower > 0.0
        and family_p_value <= config.family_alpha
        and positive_cny
    ):
        return (
            RoundDecision.CONTINUE,
            "one-sided paired lower bound > 0 and family p-value <= family_alpha",
        )
    if paired_mean_diff > 0.0:
        return (
            RoundDecision.GATHER_MORE_INFO,
            "positive point excess return but insufficient statistical/economic margin",
        )
    return (
        RoundDecision.STOP,
        "non-positive excess mean return against benchmark",
    )


def _overall_decision(reports: Sequence[CandidateReport]) -> tuple[RoundDecision, str]:
    decision_set = {r.decision for r in reports}
    for candidate_decision in (
        RoundDecision.CONTINUE,
        RoundDecision.GATHER_MORE_INFO,
        RoundDecision.CREATE_NEW_VERSION,
        RoundDecision.STOP,
    ):
        if candidate_decision in decision_set:
            matching = [r.name for r in reports if r.decision is candidate_decision]
            return candidate_decision, f"driven by candidate(s): {', '.join(matching)}"
    return RoundDecision.STOP, "no candidates evaluated"  # pragma: no cover


def evaluate_candidate_family(
    benchmark_name: str,
    benchmark_returns: Sequence[float],
    candidates: Sequence[CandidateInput],
    config: CandidateEvaluationConfig | None = None,
    *,
    registry: ExperimentRegistry | None = None,
    access_log: BlindSetAccessLog | None = None,
    require_blind_set: bool = True,
) -> FamilyEvaluationReport:
    """在共同样本窗口上对 benchmark 与多个候选做联合配对评估与 §12.3 裁定。"""
    _require_nonempty_str(benchmark_name, "benchmark_name")
    bench = _validate_returns_tuple(benchmark_returns, f"returns({benchmark_name})")
    if len(bench) < 2:
        raise ValueError("at least two observations are required.")
    if not candidates:
        raise ValueError("at least one candidate is required.")

    seen_names: set[str] = {benchmark_name}
    n_obs = len(bench)
    for cand in candidates:
        if cand.name in seen_names:
            raise ValueError(f"duplicate or benchmark-colliding candidate name: {cand.name!r}")
        seen_names.add(cand.name)
        if len(cand.returns) != n_obs:
            raise ValueError(
                f"candidate {cand.name!r} length {len(cand.returns)} != benchmark length {n_obs}"
            )

    cfg = config if config is not None else CandidateEvaluationConfig()
    bench_hac = estimate_sharpe_hac(bench, lag=cfg.hac_lag)
    matrix = np.column_stack([bench, *[c.returns for c in candidates]]).astype(np.float64)
    rng = np.random.default_rng(cfg.random_seed)
    family_test = evaluate_fixed_family(
        matrix,
        block_length=cfg.bootstrap_block_length,
        n_resamples=cfg.bootstrap_resamples,
        rng=rng,
    )

    candidate_reports: list[CandidateReport] = []
    for idx, cand in enumerate(candidates):
        cand_hac = estimate_sharpe_hac(cand.returns, lag=cfg.hac_lag)
        pair_matrix = matrix[:, [0, idx + 1]]
        paired = compare_paired_mean(
            pair_matrix,
            block_length=cfg.bootstrap_block_length,
            n_resamples=cfg.bootstrap_resamples,
            rng=rng,
            alpha=cfg.alpha,
        )
        admitted: bool | None = None
        reasons: tuple[str, ...] = ()
        if registry is not None and cand.trial_id is not None:
            decision = evaluate_admission(
                registry,
                cand.trial_id,
                access_log=access_log,
                require_blind_set=require_blind_set,
            )
            admitted = decision.admitted
            reasons = tuple(issue.code.value for issue in decision.reasons)

        round_dec, round_reason = _decide_candidate(
            n_observations=n_obs,
            hac_status=cand_hac.primary.status,
            paired_mean_diff=paired.mean_difference,
            paired_one_sided_lower=paired.one_sided_lower,
            family_p_value=family_test.p_value,
            admitted=admitted,
            all_in_pnl_cny=cand.all_in_pnl_cny,
            config=cfg,
        )
        candidate_reports.append(
            CandidateReport(
                name=cand.name,
                trial_id=cand.trial_id,
                n_observations=n_obs,
                mean_return=float(np.mean(np.asarray(cand.returns, dtype=np.float64))),
                hac_status=cand_hac.primary.status,
                hac_sharpe=cand_hac.primary.sharpe_ratio,
                hac_se=cand_hac.primary.standard_error,
                hac_lag=cand_hac.primary.lag,
                adjacent_hac_statuses=tuple(
                    (adj.lag, adj.status) for adj in cand_hac.sensitivity
                ),
                paired_mean_diff=paired.mean_difference,
                paired_ci_lower=paired.lower,
                paired_ci_upper=paired.upper,
                paired_one_sided_lower=paired.one_sided_lower,
                admitted=admitted,
                admission_reasons=reasons,
                final_nav=cand.final_nav,
                max_drawdown=cand.max_drawdown,
                all_in_pnl_cny=cand.all_in_pnl_cny,
                decision=round_dec,
                decision_reason=round_reason,
            )
        )

    winner_name = candidates[family_test.winner].name
    overall_dec, overall_reason = _overall_decision(candidate_reports)
    return FamilyEvaluationReport(
        benchmark_name=benchmark_name,
        n_observations=n_obs,
        benchmark_hac_status=bench_hac.primary.status,
        benchmark_hac_sharpe=bench_hac.primary.sharpe_ratio,
        benchmark_hac_se=bench_hac.primary.standard_error,
        candidates=tuple(candidate_reports),
        fixed_family_winner=winner_name,
        fixed_family_mean_diff=family_test.mean_difference,
        fixed_family_p_value=family_test.p_value,
        round_decision=overall_dec,
        round_reason=overall_reason,
    )


def summarize_experiment_registry(
    registry: ExperimentRegistry,
    *,
    access_log: BlindSetAccessLog | None = None,
    require_blind_set: bool = True,
) -> RegistrySummaryReport:
    """汇总实验台账中全部 trial 的准入状态、家族分布与因果检查分布。"""
    records = registry.all_records()
    families: Counter[str] = Counter()
    causal_checks: Counter[str] = Counter()
    admitted_count = 0
    denied_count = 0
    rows: list[dict[str, Any]] = []

    for rec in records:
        families[rec.family_id] += 1
        causal_checks[rec.causal_check.value] += 1
        decision = evaluate_admission(
            registry,
            rec.trial_id,
            access_log=access_log,
            require_blind_set=require_blind_set,
        )
        if decision.admitted:
            admitted_count += 1
        else:
            denied_count += 1
        rows.append(
            {
                "trial_id": rec.trial_id,
                "family_id": rec.family_id,
                "status": rec.status.value,
                "causal_check": rec.causal_check.value,
                "blind_set_id": rec.blind_set_id,
                "admitted": decision.admitted,
                "admission_reasons": [issue.code.value for issue in decision.reasons],
            }
        )

    return RegistrySummaryReport(
        total_trials=len(records),
        admitted_count=admitted_count,
        denied_count=denied_count,
        families=dict(sorted(families.items())),
        causal_checks=dict(sorted(causal_checks.items())),
        trials=tuple(rows),
    )
