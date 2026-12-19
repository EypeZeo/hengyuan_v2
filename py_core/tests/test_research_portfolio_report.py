"""多候选实验族评估、§12.3 轮次裁定与 CLI ``experiment-report`` 测试。"""

from __future__ import annotations

import json
import math
from datetime import UTC, datetime, timedelta
from decimal import Decimal
from pathlib import Path
from typing import Any

import pytest

from py_core.backtests.cli import (
    NON_AUTH_NOTICE,
    build_parser,
    cmd_experiment_report,
    main,
)
from py_core.research.data_time import DataTimeInfo, TimeInfoQuality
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
from py_core.research.hac import HacStatus
from py_core.research.paper_replay import (
    PaperBar,
    PaperReplayResult,
    ShadowExecutionConfig,
    run_paper_replay,
)
from py_core.research.parity_harness import PlannerConfig
from py_core.research.portfolio_report import (
    CandidateEvaluationConfig,
    CandidateInput,
    RoundDecision,
    candidate_from_paper_replay,
    evaluate_candidate_family,
    extract_period_returns,
    summarize_experiment_registry,
)

_T0 = datetime(2026, 8, 1, 0, 0, tzinfo=UTC)


def _utc(year: int, month: int, day: int) -> datetime:
    return datetime(year, month, day, tzinfo=UTC)


def _make_record(trial_id: str, **overrides: Any) -> ExperimentRecord:
    defaults: dict[str, Any] = {
        "trial_id": trial_id,
        "family_id": "STR-TREND-01",
        "purpose": "portfolio report test",
        "status": ExperimentStatus.COMPLETED,
        "parameters": params_from_mapping({"trend_bars": 84}),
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
        "random_seed": 7,
        "observed_at_utc": _utc(2025, 1, 2),
        "recorded_by": "researcher-a",
        "influenced_selection": False,
        "parent_trial_id": None,
        "blind_set_id": "holdout-2026",
        "failure_reason": None,
    }
    return ExperimentRecord(**{**defaults, **overrides})


def _make_paper_bars(closes: list[str], signals: list[float]) -> tuple[PaperBar, ...]:
    bars: list[PaperBar] = []
    for i, (close_s, sig) in enumerate(zip(closes, signals, strict=True)):
        ev_ts = _T0 + timedelta(hours=4 * i)
        end_ts = ev_ts + timedelta(hours=4)
        p = Decimal(close_s)
        info = DataTimeInfo(
            event_time_utc=ev_ts,
            available_at_utc=end_ts,
            received_at_utc=end_ts,
            revision_id=0,
            source_id="offline_test",
            quality=TimeInfoQuality.OBSERVED,
        )
        bars.append(
            PaperBar(
                bar_index=i,
                event_time_utc=ev_ts,
                period_end_utc=end_ts,
                decision_time_utc=end_ts,
                time_info=info,
                open_price=p,
                high_price=p,
                low_price=p,
                close_price=p,
                volume=Decimal(10),
                target_signal=sig,
            )
        )
    return tuple(bars)


def _setup_registry(tmp_path: Path) -> tuple[Path, Path, ExperimentRegistry, BlindSetAccessLog]:
    reg_path = tmp_path / "experiments.jsonl"
    log_path = tmp_path / "blind_access.jsonl"
    registry = ExperimentRegistry(reg_path)
    access_log = BlindSetAccessLog(log_path)
    registry.register(_make_record("t-pass"))
    registry.register(
        _make_record(
            "t-deny",
            family_id="STR-PULLBACK-01",
            causal_check=CausalCheck.INDEX_ONLY,
            blind_set_id=None,
        )
    )
    access_log.record(
        BlindSetAccess(
            blind_set_id="holdout-2026",
            kind=BlindAccessKind.FINAL_EVALUATION,
            accessed_at_utc=_utc(2025, 1, 2),
            recorded_by="researcher-a",
            trial_id="t-pass",
        )
    )
    return reg_path, log_path, registry, access_log


def test_config_and_input_validation_errors() -> None:
    with pytest.raises(ValueError, match="hac_lag"):
        CandidateEvaluationConfig(hac_lag=-1)
    with pytest.raises(ValueError, match="bootstrap_block_length"):
        CandidateEvaluationConfig(bootstrap_block_length=0.5)
    with pytest.raises(ValueError, match="bootstrap_resamples"):
        CandidateEvaluationConfig(bootstrap_resamples=1)
    with pytest.raises(ValueError, match="alpha"):
        CandidateEvaluationConfig(alpha=1.0)
    with pytest.raises(ValueError, match="family_alpha"):
        CandidateEvaluationConfig(family_alpha=0.0)
    with pytest.raises(ValueError, match="min_observations"):
        CandidateEvaluationConfig(min_observations=1)
    with pytest.raises(ValueError, match="non-empty"):
        CandidateInput(name="  ", returns=(0.01, 0.02))
    with pytest.raises(ValueError, match="must not be empty"):
        CandidateInput(name="c1", returns=())
    with pytest.raises(ValueError, match="finite"):
        CandidateInput(name="c1", returns=(0.01, math.nan))
    with pytest.raises(ValueError, match="finite real"):
        CandidateInput(name="c1", returns=(True, 0.02))  # type: ignore[arg-type]

    with pytest.raises(ValueError, match="at least two"):
        evaluate_candidate_family("bm", (0.01,), (CandidateInput("c1", (0.02,)),))
    with pytest.raises(ValueError, match="at least one"):
        evaluate_candidate_family("bm", (0.01, 0.02), ())
    with pytest.raises(ValueError, match="duplicate"):
        evaluate_candidate_family("bm", (0.01, 0.02), (CandidateInput("bm", (0.02, 0.03)),))
    with pytest.raises(ValueError, match="length"):
        evaluate_candidate_family("bm", (0.01, 0.02), (CandidateInput("c1", (0.01, 0.02, 0.03)),))


def test_evaluate_candidate_family_covers_all_round_decisions_and_exports(tmp_path: Path) -> None:
    _, _, registry, access_log = _setup_registry(tmp_path)
    n = 40
    bench = tuple(0.0 for _ in range(n))
    strong = tuple(0.012 + (0.002 if i % 2 == 0 else -0.001) for i in range(n))
    weak_pos = tuple(0.0005 + (0.01 if i % 2 == 0 else -0.01) for i in range(n))
    flat_const = tuple(0.005 for _ in range(n))
    loser = tuple(-0.008 + (0.001 if i % 2 == 0 else -0.001) for i in range(n))

    cfg = CandidateEvaluationConfig(
        hac_lag=2,
        bootstrap_block_length=3.0,
        bootstrap_resamples=300,
        random_seed=11,
        min_observations=20,
        require_admission=True,
    )
    report = evaluate_candidate_family(
        "cash_flat",
        bench,
        (
            CandidateInput("winner_admitted", strong, trial_id="t-pass", all_in_pnl_cny=Decimal("120.5")),
            CandidateInput("denied_trial", strong, trial_id="t-deny", all_in_pnl_cny=Decimal(50)),
            CandidateInput("weak_positive", weak_pos, trial_id="t-pass", all_in_pnl_cny=Decimal(10)),
            CandidateInput("const_zero_var", flat_const, trial_id="t-pass"),
            CandidateInput("loser", loser, trial_id="t-pass", all_in_pnl_cny=Decimal(-20)),
        ),
        cfg,
        registry=registry,
        access_log=access_log,
    )

    by_name = {c.name: c for c in report.candidates}
    assert report.non_authorizing is True
    assert report.round_decision is RoundDecision.CONTINUE
    assert by_name["winner_admitted"].decision is RoundDecision.CONTINUE
    assert by_name["winner_admitted"].admitted is True
    assert by_name["denied_trial"].decision is RoundDecision.CREATE_NEW_VERSION
    assert by_name["denied_trial"].admitted is False
    assert by_name["weak_positive"].decision is RoundDecision.GATHER_MORE_INFO
    assert by_name["const_zero_var"].hac_status is HacStatus.ZERO_VARIANCE
    assert by_name["const_zero_var"].decision is RoundDecision.GATHER_MORE_INFO
    assert by_name["loser"].decision is RoundDecision.STOP

    json_path = report.export_json(tmp_path / "reports" / "family.json")
    md_path = report.export_markdown(tmp_path / "reports" / "family.md")
    parsed = json.loads(json_path.read_text(encoding="utf-8"))
    assert parsed["non_authorizing"] is True
    assert parsed["round_decision"] == "continue"
    assert len(parsed["candidates"]) == 5
    md_text = md_path.read_text(encoding="utf-8")
    assert "winner_admitted" in md_text
    assert "non_authorizing: `True`" in md_text

    # Short sample triggers GATHER_MORE_INFO regardless of excess return
    short = evaluate_candidate_family(
        "cash_flat",
        bench[:10],
        (CandidateInput("short_cand", strong[:10]),),
        CandidateEvaluationConfig(hac_lag=1, bootstrap_block_length=2.0, bootstrap_resamples=100, min_observations=20),
    )
    assert short.round_decision is RoundDecision.GATHER_MORE_INFO
    assert short.candidates[0].hac_status is HacStatus.OK or short.candidates[0].decision is RoundDecision.GATHER_MORE_INFO

    # Only STOP candidates -> overall STOP
    stop_only = evaluate_candidate_family(
        "cash_flat",
        bench,
        (CandidateInput("loser_only", loser),),
        CandidateEvaluationConfig(hac_lag=2, bootstrap_block_length=3.0, bootstrap_resamples=100, min_observations=10),
    )
    assert stop_only.round_decision is RoundDecision.STOP


def test_paper_replay_to_candidate_integration_and_invalid_nav_guards() -> None:
    closes = [str(100 + i) for i in range(24)]
    cfg = ShadowExecutionConfig(
        symbol="BTCUSDT",
        base_asset="BTC",
        quote_asset="USDT",
        qty_scale=3,
        price_scale=2,
        planner_config=PlannerConfig(target_qty_ticks=100, min_qty_ticks=10, step_size_ticks=10),
        slippage_bps=Decimal(0),
        fee_bps=Decimal(0),
    )
    active = run_paper_replay(
        _make_paper_bars(closes, [1.0] * 24),
        cfg,
        initial_quote_deposit=Decimal(100),
    )
    flat = run_paper_replay(
        _make_paper_bars(closes, [0.0] * 24),
        cfg,
        initial_quote_deposit=Decimal(100),
    )
    cand = candidate_from_paper_replay("trend_active", active, trial_id="t-paper")
    bench_rets = extract_period_returns(flat)
    assert len(cand.returns) == 24
    assert cand.final_nav is not None and cand.final_nav > Decimal(1)
    assert cand.max_drawdown is not None
    assert cand.all_in_pnl_cny is not None and cand.all_in_pnl_cny > Decimal(0)

    rep = evaluate_candidate_family(
        "flat",
        bench_rets,
        (cand,),
        CandidateEvaluationConfig(hac_lag=2, bootstrap_block_length=3.0, bootstrap_resamples=200, min_observations=10),
    )
    assert rep.candidates[0].paired_mean_diff > 0.0

    with pytest.raises(ValueError, match="no observations"):
        extract_period_returns(PaperReplayResult((), (), None, {}, None, None, {}, active.checkpoint))

    bad_obs = type(active.observations[0])(
        bar_index=0,
        decision_time_utc=active.observations[0].decision_time_utc,
        read_verdict=active.observations[0].read_verdict,
        risk_display=active.observations[0].risk_display,
        new_risk_allowed=True,
        effective_target_signal=0.0,
        planned_intent=active.observations[0].planned_intent,
        fill=active.observations[0].fill,
        base_available=Decimal(0),
        quote_available=Decimal(0),
        valuation_quote=Decimal(0),
        valuation_cny=Decimal(0),
        nav=Decimal(0),
        drawdown=Decimal(0),
    )
    with pytest.raises(ValueError, match="non-positive or missing nav"):
        extract_period_returns(PaperReplayResult((bad_obs,), (), None, {}, None, None, {}, active.checkpoint))


def test_summarize_registry_and_cli_experiment_report(
    tmp_path: Path,
    capsys: pytest.CaptureFixture[str],
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    reg_path, log_path, registry, access_log = _setup_registry(tmp_path)
    summary = summarize_experiment_registry(registry, access_log=access_log)
    assert summary.total_trials == 2
    assert summary.admitted_count == 1
    assert summary.denied_count == 1
    assert summary.families == {"STR-PULLBACK-01": 1, "STR-TREND-01": 1}
    assert summary.non_authorizing is True

    out_json = tmp_path / "out" / "registry.json"
    out_md = tmp_path / "out" / "registry.md"
    args_json = build_parser().parse_args(
        [
            "experiment-report",
            "--experiment-registry",
            str(reg_path),
            "--blind-set-access-log",
            str(log_path),
            "--output-json",
            str(out_json),
            "--output-markdown",
            str(out_md),
            "--json",
        ]
    )
    assert cmd_experiment_report(args_json) == 0
    payload = json.loads(capsys.readouterr().out)
    assert payload["total_trials"] == 2
    assert payload["admitted_count"] == 1
    assert out_json.is_file()
    assert out_md.is_file()
    assert "t-pass" in out_md.read_text(encoding="utf-8")

    # Markdown stdout path
    args_md = build_parser().parse_args(
        [
            "experiment-report",
            "--experiment-registry",
            str(reg_path),
            "--blind-set-access-log",
            str(log_path),
        ]
    )
    assert cmd_experiment_report(args_md) == 0
    stdout_md = capsys.readouterr().out
    assert "# 实验台账准入汇总报告" in stdout_md
    assert NON_AUTH_NOTICE.strip() in stdout_md

    # Missing registry -> exit 1
    args_missing = build_parser().parse_args(
        ["experiment-report", "--experiment-registry", str(tmp_path / "nope.jsonl")]
    )
    assert cmd_experiment_report(args_missing) == 1
    assert "不存在" in capsys.readouterr().err

    # Corrupt registry -> exit 1
    corrupt_path = tmp_path / "corrupt.jsonl"
    corrupt_path.write_text("{not valid json\n", encoding="utf-8")
    args_corrupt = build_parser().parse_args(
        ["experiment-report", "--experiment-registry", str(corrupt_path)]
    )
    assert cmd_experiment_report(args_corrupt) == 1
    assert "失败" in capsys.readouterr().err

    # main() dispatch
    monkeypatch.setattr(
        "sys.argv",
        [
            "cli",
            "experiment-report",
            "--experiment-registry",
            str(reg_path),
            "--blind-set-access-log",
            str(log_path),
            "--json",
        ],
    )
    with pytest.raises(SystemExit) as exc_info:
        main()
    assert exc_info.value.code == 0
