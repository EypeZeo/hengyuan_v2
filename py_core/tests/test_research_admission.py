"""策略回测准入门禁测试（SAFE-05 / D1 / P1-004）。

覆盖：
- ``evaluate_admission`` 与 ``assert_admission_eligible`` 的全部拒绝码与通过路径；
- ``index_only`` / ``not_run`` / 缺失训练窗口 / 非 COMPLETED 状态 / 缺失或违规盲测库
  的失败关闭行为；
- 覆盖边界声明（STRATEGY_SPEC §2.3 / RESEARCH_EXECUTION_PLAN §4.3）在裁定对象与
  JSON 序列化中的显式携带；
- CLI ``check-admission`` 子命令的正常/拒绝/缺失文件/损坏文件/``--json`` 与
  ``--allow-without-blind-set`` 路径。
"""

from __future__ import annotations

import json
from dataclasses import replace
from datetime import UTC, datetime
from pathlib import Path
from typing import Any

import pytest

from py_core.backtests.cli import build_parser, cmd_check_admission, main
from py_core.research.admission import (
    CAUSAL_COVERAGE_BOUNDARY_NOTICE,
    AdmissionDeniedError,
    AdmissionRejectionCode,
    assert_admission_eligible,
    evaluate_admission,
)
from py_core.research.experiments import (
    BlindAccessKind,
    BlindSetAccess,
    BlindSetAccessLog,
    CausalCheck,
    ExperimentRecord,
    ExperimentRegistry,
    ExperimentStatus,
    params_from_mapping,
)


def _utc(year: int, month: int, day: int) -> datetime:
    return datetime(year, month, day, tzinfo=UTC)


def _make_record(**overrides: Any) -> ExperimentRecord:
    defaults: dict[str, Any] = {
        "trial_id": "t-admit-001",
        "family_id": "STR-TREND-01",
        "purpose": "walk-forward admission check",
        "status": ExperimentStatus.COMPLETED,
        "parameters": params_from_mapping({"fast": 10, "slow": 40}),
        "data_version": "binance-spot-v1",
        "data_start_utc": _utc(2024, 1, 1),
        "data_end_utc": _utc(2024, 12, 31),
        "code_version": "strategy_sha256:0123456789abcdef",
        "cost_model": "fee_10bps_slippage_5bps_source_public_schedule",
        "train_start_utc": _utc(2024, 1, 1),
        "train_end_utc": _utc(2024, 6, 30),
        "eval_start_utc": _utc(2024, 7, 1),
        "eval_end_utc": _utc(2024, 12, 31),
        "causal_check": CausalCheck.PREFIX_DIFFERENTIAL,
        "random_seed": 42,
        "observed_at_utc": _utc(2025, 1, 2),
        "recorded_by": "researcher-a",
        "influenced_selection": False,
        "parent_trial_id": None,
        "blind_set_id": "holdout-2026",
        "failure_reason": None,
    }
    return ExperimentRecord(**{**defaults, **overrides})


def _make_access(
    *,
    blind_set_id: str = "holdout-2026",
    kind: BlindAccessKind = BlindAccessKind.FINAL_EVALUATION,
    trial_id: str | None = "t-admit-001",
    day: int = 2,
) -> BlindSetAccess:
    return BlindSetAccess(
        blind_set_id=blind_set_id,
        kind=kind,
        accessed_at_utc=_utc(2025, 1, day),
        recorded_by="researcher-a",
        trial_id=trial_id,
    )


def test_admitted_when_all_floor_and_blind_set_conditions_hold(tmp_path: Path) -> None:
    registry = ExperimentRegistry(tmp_path / "experiments.jsonl")
    log = BlindSetAccessLog(tmp_path / "blind_access.jsonl")
    registry.register(_make_record())
    log.record(_make_access())

    decision = assert_admission_eligible(registry, "t-admit-001", access_log=log)
    assert decision.admitted is True
    assert decision.reasons == ()
    assert decision.causal_check is CausalCheck.PREFIX_DIFFERENTIAL
    assert decision.blind_set_id == "holdout-2026"
    assert decision.coverage_boundary == CAUSAL_COVERAGE_BOUNDARY_NOTICE

    payload = decision.to_dict()
    assert payload["admitted"] is True
    assert payload["trial_id"] == "t-admit-001"
    assert payload["causal_check"] == "prefix_differential"
    assert payload["blind_set_id"] == "holdout-2026"
    assert payload["reasons"] == []
    assert "prefix_differential" in payload["coverage_boundary"]


def test_unknown_trial_is_denied_with_trial_not_found(tmp_path: Path) -> None:
    registry = ExperimentRegistry(tmp_path / "experiments.jsonl")
    decision = evaluate_admission(registry, "missing-trial")
    assert decision.admitted is False
    assert decision.causal_check is None
    assert decision.blind_set_id is None
    assert [issue.code for issue in decision.reasons] == [AdmissionRejectionCode.TRIAL_NOT_FOUND]
    assert decision.to_dict()["causal_check"] is None


@pytest.mark.parametrize("causal", [CausalCheck.INDEX_ONLY, CausalCheck.NOT_RUN])
def test_weaker_causal_check_is_denied_by_admission_gate(tmp_path: Path, causal: CausalCheck) -> None:
    registry = ExperimentRegistry(tmp_path / "experiments.jsonl")
    log = BlindSetAccessLog(tmp_path / "blind_access.jsonl")
    registry.register(_make_record(causal_check=causal))
    log.record(_make_access())

    with pytest.raises(AdmissionDeniedError) as exc_info:
        assert_admission_eligible(registry, "t-admit-001", access_log=log)
    assert [issue.code for issue in exc_info.value.decision.reasons] == [
        AdmissionRejectionCode.CAUSAL_CHECK_INSUFFICIENT
    ]


@pytest.mark.parametrize(
    ("status", "failure_reason"),
    [
        (ExperimentStatus.PLANNED, None),
        (ExperimentStatus.FAILED, "boom"),
        (ExperimentStatus.NO_TRADE, None),
        (ExperimentStatus.SUPERSEDED, None),
    ],
)
def test_non_completed_status_is_denied(
    tmp_path: Path, status: ExperimentStatus, failure_reason: str | None
) -> None:
    registry = ExperimentRegistry(tmp_path / "experiments.jsonl")
    log = BlindSetAccessLog(tmp_path / "blind_access.jsonl")
    registry.register(_make_record(status=status, failure_reason=failure_reason))
    log.record(_make_access())

    decision = evaluate_admission(registry, "t-admit-001", access_log=log)
    assert decision.admitted is False
    assert [issue.code for issue in decision.reasons] == [AdmissionRejectionCode.STATUS_NOT_COMPLETED]


def test_full_sample_run_without_training_window_is_denied(tmp_path: Path) -> None:
    registry = ExperimentRegistry(tmp_path / "experiments.jsonl")
    log = BlindSetAccessLog(tmp_path / "blind_access.jsonl")
    registry.register(_make_record(train_start_utc=None, train_end_utc=None))
    log.record(_make_access())

    decision = evaluate_admission(registry, "t-admit-001", access_log=log)
    assert decision.admitted is False
    assert [issue.code for issue in decision.reasons] == [AdmissionRejectionCode.MISSING_TRAINING_WINDOW]


def test_missing_blind_set_denied_by_default_but_allowed_when_pre_holdout(tmp_path: Path) -> None:
    registry = ExperimentRegistry(tmp_path / "experiments.jsonl")
    registry.register(_make_record(blind_set_id=None))

    strict = evaluate_admission(registry, "t-admit-001")
    assert strict.admitted is False
    assert [issue.code for issue in strict.reasons] == [AdmissionRejectionCode.MISSING_BLIND_SET_REFERENCE]

    pre_holdout = evaluate_admission(registry, "t-admit-001", require_blind_set=False)
    assert pre_holdout.admitted is True
    assert pre_holdout.reasons == ()


def test_blind_set_reference_without_access_log_fails_closed(tmp_path: Path) -> None:
    registry = ExperimentRegistry(tmp_path / "experiments.jsonl")
    registry.register(_make_record(blind_set_id="holdout-2026"))

    decision = evaluate_admission(registry, "t-admit-001", access_log=None, require_blind_set=False)
    assert decision.admitted is False
    assert [issue.code for issue in decision.reasons] == [AdmissionRejectionCode.BLIND_SET_ACCESS_LOG_REQUIRED]


def test_blind_set_violations_map_to_explicit_rejection_codes(tmp_path: Path) -> None:
    # 1. Untouched blind set (no recorded access)
    reg1 = ExperimentRegistry(tmp_path / "reg1.jsonl")
    log1 = BlindSetAccessLog(tmp_path / "log1.jsonl")
    reg1.register(_make_record(trial_id="t-untouched"))
    d1 = evaluate_admission(reg1, "t-untouched", access_log=log1)
    assert [i.code for i in d1.reasons] == [AdmissionRejectionCode.BLIND_SET_NO_RECORDED_ACCESS]

    # 2. Tainted blind set (research read polluted it)
    reg2 = ExperimentRegistry(tmp_path / "reg2.jsonl")
    log2 = BlindSetAccessLog(tmp_path / "log2.jsonl")
    reg2.register(_make_record(trial_id="t-tainted"))
    log2.record(_make_access(kind=BlindAccessKind.RESEARCH, trial_id=None, day=1))
    log2.record(_make_access(kind=BlindAccessKind.FINAL_EVALUATION, trial_id="t-tainted", day=2))
    d2 = evaluate_admission(reg2, "t-tainted", access_log=log2)
    assert [i.code for i in d2.reasons] == [AdmissionRejectionCode.BLIND_SET_TAINTED]

    # 3. Reused blind set (another trial spent it first)
    reg3 = ExperimentRegistry(tmp_path / "reg3.jsonl")
    log3 = BlindSetAccessLog(tmp_path / "log3.jsonl")
    reg3.register(_make_record(trial_id="t-first"))
    reg3.register(_make_record(trial_id="t-second"))
    log3.record(_make_access(trial_id="t-first", day=1))
    log3.record(_make_access(trial_id="t-second", day=2))
    d3_first = evaluate_admission(reg3, "t-first", access_log=log3)
    d3_second = evaluate_admission(reg3, "t-second", access_log=log3)
    assert d3_first.admitted is True
    assert d3_second.admitted is False
    assert [i.code for i in d3_second.reasons] == [AdmissionRejectionCode.BLIND_SET_REUSED]


def test_multiple_violations_are_all_reported_together(tmp_path: Path) -> None:
    registry = ExperimentRegistry(tmp_path / "experiments.jsonl")
    bad = replace(
        _make_record(),
        causal_check=CausalCheck.INDEX_ONLY,
        train_start_utc=None,
        train_end_utc=None,
        blind_set_id=None,
    )
    registry.register(bad)

    decision = evaluate_admission(registry, bad.trial_id)
    assert decision.admitted is False
    assert {issue.code for issue in decision.reasons} == {
        AdmissionRejectionCode.CAUSAL_CHECK_INSUFFICIENT,
        AdmissionRejectionCode.MISSING_TRAINING_WINDOW,
        AdmissionRejectionCode.MISSING_BLIND_SET_REFERENCE,
    }


def test_cli_check_admission_admitted_and_denied_human_and_json(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    reg_path = tmp_path / "experiments.jsonl"
    log_path = tmp_path / "blind_access.jsonl"
    registry = ExperimentRegistry(reg_path)
    log = BlindSetAccessLog(log_path)

    registry.register(_make_record(trial_id="t-good"))
    log.record(_make_access(trial_id="t-good"))
    registry.register(_make_record(trial_id="t-index", causal_check=CausalCheck.INDEX_ONLY, blind_set_id=None))
    registry.register(_make_record(trial_id="t-preholdout", blind_set_id=None))

    # Human output: admitted
    args_ok = build_parser().parse_args(
        [
            "check-admission",
            "--trial-id",
            "t-good",
            "--experiment-registry",
            str(reg_path),
            "--blind-set-access-log",
            str(log_path),
        ]
    )
    assert cmd_check_admission(args_ok) == 0
    out_ok = capsys.readouterr().out
    assert "verdict=ADMITTED" in out_ok
    assert "[BOUNDARY]" in out_ok

    # JSON output: denied index_only
    args_bad = build_parser().parse_args(
        [
            "check-admission",
            "--trial-id",
            "t-index",
            "--experiment-registry",
            str(reg_path),
            "--blind-set-access-log",
            str(log_path),
            "--json",
        ]
    )
    assert cmd_check_admission(args_bad) == 1
    parsed = json.loads(capsys.readouterr().out)
    assert parsed["admitted"] is False
    codes = {item["code"] for item in parsed["reasons"]}
    assert "CAUSAL_CHECK_INSUFFICIENT" in codes
    assert "MISSING_BLIND_SET_REFERENCE" in codes
    assert parsed["coverage_boundary"] == CAUSAL_COVERAGE_BOUNDARY_NOTICE

    # Human output: denied prints each rejection code
    args_bad_human = build_parser().parse_args(
        [
            "check-admission",
            "--trial-id",
            "t-index",
            "--experiment-registry",
            str(reg_path),
            "--blind-set-access-log",
            str(log_path),
        ]
    )
    assert cmd_check_admission(args_bad_human) == 1
    out_bad = capsys.readouterr().out
    assert "verdict=DENIED" in out_bad
    assert "[CAUSAL_CHECK_INSUFFICIENT]" in out_bad

    # Pre-holdout flag admits valid trial without blind_set_id
    args_pre = build_parser().parse_args(
        [
            "check-admission",
            "--trial-id",
            "t-preholdout",
            "--experiment-registry",
            str(reg_path),
            "--allow-without-blind-set",
        ]
    )
    assert cmd_check_admission(args_pre) == 0


def test_cli_check_admission_fails_closed_on_missing_or_corrupt_files(
    tmp_path: Path, capsys: pytest.CaptureFixture[str]
) -> None:
    missing = tmp_path / "does_not_exist.jsonl"
    args_missing = build_parser().parse_args(
        ["check-admission", "--trial-id", "t-1", "--experiment-registry", str(missing)]
    )
    assert cmd_check_admission(args_missing) == 1
    assert "不存在" in capsys.readouterr().err

    corrupt_reg = tmp_path / "corrupt.jsonl"
    corrupt_reg.write_text("{not json\n", encoding="utf-8")
    args_corrupt = build_parser().parse_args(
        ["check-admission", "--trial-id", "t-1", "--experiment-registry", str(corrupt_reg)]
    )
    assert cmd_check_admission(args_corrupt) == 1
    assert "读取台账或盲测库访问日志失败" in capsys.readouterr().err


def test_cli_main_dispatches_check_admission(tmp_path: Path, monkeypatch: pytest.MonkeyPatch) -> None:
    reg_path = tmp_path / "experiments.jsonl"
    log_path = tmp_path / "blind_access.jsonl"
    ExperimentRegistry(reg_path).register(_make_record(trial_id="t-main"))
    BlindSetAccessLog(log_path).record(_make_access(trial_id="t-main"))

    monkeypatch.setattr(
        "sys.argv",
        [
            "cli",
            "check-admission",
            "--trial-id",
            "t-main",
            "--experiment-registry",
            str(reg_path),
            "--blind-set-access-log",
            str(log_path),
        ],
    )
    with pytest.raises(SystemExit) as exc_info:
        main()
    assert exc_info.value.code == 0
