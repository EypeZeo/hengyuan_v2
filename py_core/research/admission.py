"""策略回测准入门禁（SAFE-05 / D1 / P1-004）。

合同（docs/RESEARCH_EXECUTION_PLAN.md §4.3、docs/STRATEGY_SPEC.md §2.3）：

- 实验台账如实登记每一次运行（包括 ``--signals`` 预计算信号产生的 ``index_only``
  诊断回测），但「登记合法」不等于「具备准入资格」。
- 进入后续阶段或承载最终评价结论的候选，必须通过本模块的显式准入门禁：
  1. 台账中存在该 ``trial_id`` 且状态为 ``COMPLETED``；
  2. ``causal_check`` 必须为 ``prefix_differential``（``index_only`` 与 ``not_run``
     一律拒绝，不得承载最终评价结论）；
  3. 训练窗口（``train_start_utc`` / ``train_end_utc``）必须存在（无训练窗口的
     全样本回测仅作诊断）；
  4. 独立保留数据（盲测库）核验：默认强制要求 ``blind_set_id`` 与访问日志
     ``BlindSetAccessLog`` 支撑（未污染、已记账、未复用）。中间阶段若尚未进入
     盲测评估，可显式传 ``require_blind_set=False``，但一旦记录引用了
     ``blind_set_id``，就必须提供访问日志并通过联动核验。
- **覆盖边界声明**：前缀截断差分（``checked_signals()``）仅在预热后的采样 bar
  上生效，不能数学证明手写策略在未采样 bar 或 0/1 常值信号下不存在隐藏依赖；
  通过本门禁仅满足登记侧的必要下限，不替代统计区间、成本压力或任何实盘授权。

本模块是纯逻辑：不访问网络、不修改台账或访问日志、不触碰任何交易路径。
"""

from __future__ import annotations

from dataclasses import dataclass
from enum import StrEnum
from typing import Any

from py_core.research.experiments import (
    BlindSetAccessLog,
    CausalCheck,
    ExperimentRegistry,
    ExperimentStatus,
    RegistryUsageViolationCode,
    is_admission_eligible,
    verify_blind_set_usage,
)

__all__ = [
    "CAUSAL_COVERAGE_BOUNDARY_NOTICE",
    "AdmissionDecision",
    "AdmissionDeniedError",
    "AdmissionIssue",
    "AdmissionRejectionCode",
    "assert_admission_eligible",
    "evaluate_admission",
]

CAUSAL_COVERAGE_BOUNDARY_NOTICE = (
    "Coverage boundary (STRATEGY_SPEC §2.3 / RESEARCH_EXECUTION_PLAN §4.3): "
    "causal_check=prefix_differential inspects sampled bars after warmup only; "
    "it cannot mathematically prove zero hidden dependency on unsampled bars or constant/0-1 signals. "
    "Precomputed signals (index_only) never carry final-evaluation conclusions. "
    "Passing this gate is a necessary registry floor only — NOT statistical proof and NOT live trading authorization."
)


class AdmissionRejectionCode(StrEnum):
    """准入门禁的确定性拒绝码（失败关闭）。"""

    TRIAL_NOT_FOUND = "TRIAL_NOT_FOUND"
    STATUS_NOT_COMPLETED = "STATUS_NOT_COMPLETED"
    CAUSAL_CHECK_INSUFFICIENT = "CAUSAL_CHECK_INSUFFICIENT"
    MISSING_TRAINING_WINDOW = "MISSING_TRAINING_WINDOW"
    MISSING_BLIND_SET_REFERENCE = "MISSING_BLIND_SET_REFERENCE"
    BLIND_SET_ACCESS_LOG_REQUIRED = "BLIND_SET_ACCESS_LOG_REQUIRED"
    BLIND_SET_TAINTED = "BLIND_SET_TAINTED"
    BLIND_SET_NO_RECORDED_ACCESS = "BLIND_SET_NO_RECORDED_ACCESS"
    BLIND_SET_REUSED = "BLIND_SET_REUSED"


_VIOLATION_TO_REJECTION: dict[RegistryUsageViolationCode, tuple[AdmissionRejectionCode, str]] = {
    RegistryUsageViolationCode.BLIND_SET_TAINTED: (
        AdmissionRejectionCode.BLIND_SET_TAINTED,
        "blind set was read for research purposes and is permanently tainted (V-16).",
    ),
    RegistryUsageViolationCode.BLIND_SET_NO_RECORDED_ACCESS: (
        AdmissionRejectionCode.BLIND_SET_NO_RECORDED_ACCESS,
        "blind set has no recorded final-evaluation access in the access log.",
    ),
    RegistryUsageViolationCode.BLIND_SET_REUSED: (
        AdmissionRejectionCode.BLIND_SET_REUSED,
        "blind set was already spent by another trial; one holdout serves exactly one final evaluation.",
    ),
}


@dataclass(frozen=True, slots=True)
class AdmissionIssue:
    """单条准入拒绝理由。"""

    code: AdmissionRejectionCode
    message: str


@dataclass(frozen=True, slots=True)
class AdmissionDecision:
    """一次准入门禁裁定结果，强制附带因果覆盖边界声明。"""

    trial_id: str
    admitted: bool
    reasons: tuple[AdmissionIssue, ...]
    causal_check: CausalCheck | None
    blind_set_id: str | None
    coverage_boundary: str = CAUSAL_COVERAGE_BOUNDARY_NOTICE

    def to_dict(self) -> dict[str, Any]:
        """转为确定性 JSON 可序列化字典。"""
        return {
            "trial_id": self.trial_id,
            "admitted": self.admitted,
            "causal_check": self.causal_check.value if self.causal_check is not None else None,
            "blind_set_id": self.blind_set_id,
            "reasons": [{"code": issue.code.value, "message": issue.message} for issue in self.reasons],
            "coverage_boundary": self.coverage_boundary,
        }


class AdmissionDeniedError(ValueError):
    """候选未通过策略回测准入门禁；携带完整裁定对象。"""

    def __init__(self, decision: AdmissionDecision) -> None:
        self.decision = decision
        codes = ", ".join(issue.code.value for issue in decision.reasons)
        super().__init__(f"trial {decision.trial_id!r} denied admission ({codes})")


def evaluate_admission(
    registry: ExperimentRegistry,
    trial_id: str,
    *,
    access_log: BlindSetAccessLog | None = None,
    require_blind_set: bool = True,
) -> AdmissionDecision:
    """按 SAFE-05 / D1 合同裁定指定 ``trial_id`` 是否满足登记侧准入门禁。

    Args:
        registry: 已加载的实验登记台账。
        trial_id: 待裁定的实验 ``trial_id``。
        access_log: 盲测库访问日志；当记录引用 ``blind_set_id`` 时必填。
        require_blind_set: 默认 ``True``（失败关闭，要求最终评估关联独立盲测库）；
            仅在尚未进入盲测阶段的中间筛选环节显式传 ``False``。

    Returns:
        :class:`AdmissionDecision`：包含 ``admitted`` 布尔结论、全部拒绝理由与
        ``coverage_boundary`` 声明。
    """
    record = registry.by_trial(trial_id)
    if record is None:
        return AdmissionDecision(
            trial_id=trial_id,
            admitted=False,
            reasons=(
                AdmissionIssue(
                    AdmissionRejectionCode.TRIAL_NOT_FOUND,
                    f"trial_id {trial_id!r} does not exist in the experiment registry.",
                ),
            ),
            causal_check=None,
            blind_set_id=None,
        )

    issues: list[AdmissionIssue] = []

    if record.status is not ExperimentStatus.COMPLETED:
        issues.append(
            AdmissionIssue(
                AdmissionRejectionCode.STATUS_NOT_COMPLETED,
                f"trial status is {record.status.value!r}; admission requires 'completed'.",
            )
        )

    if record.causal_check is not CausalCheck.PREFIX_DIFFERENTIAL:
        issues.append(
            AdmissionIssue(
                AdmissionRejectionCode.CAUSAL_CHECK_INSUFFICIENT,
                f"causal_check is {record.causal_check.value!r}; admission requires 'prefix_differential' "
                "(index_only / not_run cannot carry final-evaluation conclusions).",
            )
        )

    if record.train_start_utc is None or record.train_end_utc is None:
        issues.append(
            AdmissionIssue(
                AdmissionRejectionCode.MISSING_TRAINING_WINDOW,
                "train_start_utc and train_end_utc are required; full-sample runs without a training window are diagnostic only.",
            )
        )

    if record.blind_set_id is None:
        if require_blind_set:
            issues.append(
                AdmissionIssue(
                    AdmissionRejectionCode.MISSING_BLIND_SET_REFERENCE,
                    "blind_set_id is required for final-evaluation admission (pass require_blind_set=False only for pre-holdout stage checks).",
                )
            )
    elif access_log is None:
        issues.append(
            AdmissionIssue(
                AdmissionRejectionCode.BLIND_SET_ACCESS_LOG_REQUIRED,
                f"trial references blind_set_id={record.blind_set_id!r} but no BlindSetAccessLog was provided to verify it.",
            )
        )
    elif record.status is ExperimentStatus.COMPLETED:
        for violation in verify_blind_set_usage(registry, access_log):
            if violation.trial_id == record.trial_id:
                rej_code, rej_msg = _VIOLATION_TO_REJECTION[violation.code]
                issues.append(AdmissionIssue(rej_code, f"blind_set_id={violation.blind_set_id!r}: {rej_msg}"))

    admitted = (not issues) and is_admission_eligible(record)
    return AdmissionDecision(
        trial_id=record.trial_id,
        admitted=admitted,
        reasons=tuple(issues),
        causal_check=record.causal_check,
        blind_set_id=record.blind_set_id,
    )


def assert_admission_eligible(
    registry: ExperimentRegistry,
    trial_id: str,
    *,
    access_log: BlindSetAccessLog | None = None,
    require_blind_set: bool = True,
) -> AdmissionDecision:
    """强制拦截入口：通过返回裁定对象，不通过抛出 :class:`AdmissionDeniedError`。"""
    decision = evaluate_admission(
        registry,
        trial_id,
        access_log=access_log,
        require_blind_set=require_blind_set,
    )
    if not decision.admitted:
        raise AdmissionDeniedError(decision)
    return decision
