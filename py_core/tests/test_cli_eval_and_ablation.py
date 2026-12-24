"""CLI ``portfolio-eval``、``ablate-filter`` 与 ``AblationResult`` 序列化测试。"""

from __future__ import annotations

import json
import math
from datetime import UTC, datetime, timedelta
from decimal import Decimal
from pathlib import Path
from typing import Any

import pandas as pd
import pytest

from py_core.backtests.cli import (
    NON_AUTH_NOTICE,
    _build_benchmark_paper_bars,
    _parse_candidate_spec,
    build_parser,
    cmd_ablate_filter,
    cmd_portfolio_eval,
    main,
)
from py_core.manual_ohlcv import OhlcvTimeframe
from py_core.research.data_time import TimeInfoQuality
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
from py_core.strategies.base import Strategy


class _LeakyDummyStrategy(Strategy):
    """故意窥探未来价格的桩策略，用于验证 CLI 因果门禁阻断。"""

    def generate_signals(self, df: pd.DataFrame) -> pd.Series[Any]:
        future_up = (df["close"].shift(-1) > df["close"]).fillna(False).astype(float)
        return future_up


def _utc(year: int, month: int, day: int) -> datetime:
    return datetime(year, month, day, tzinfo=UTC)


def _write_4h_regime_ohlcv_csv(path: Path, *, bars: int = 120) -> None:
    """构造含趋势、高波动下挫、低效震荡与恢复的 120 根确定性 4h K 线。"""
    start = datetime(2026, 7, 1, 0, 0, tzinfo=UTC)
    lines = ["timestamp_utc,open,high,low,close,volume"]
    price = 100.0
    for i in range(bars):
        ts = (start + timedelta(hours=4 * i)).strftime("%Y-%m-%dT%H:%M:%SZ")
        if i < 40:
            price += 0.8 + 0.1 * math.sin(i * 0.5)
        elif i < 65:
            shock = 3.5 if i % 2 == 0 else -5.0
            price = max(50.0, price + shock)
        elif i < 90:
            price = max(50.0, price + (1.2 if i % 2 == 0 else -1.15))
        else:
            price += 0.9 + 0.1 * math.cos(i * 0.4)
        open_p = max(50.0, price - 0.15)
        high_p = max(open_p, price) * 1.01
        low_p = min(open_p, price) * 0.99
        lines.append(
            f"{ts},{open_p:.4f},{high_p:.4f},{low_p:.4f},{price:.4f},100"
        )
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")


def _make_record(trial_id: str, **overrides: Any) -> ExperimentRecord:
    defaults: dict[str, Any] = {
        "trial_id": trial_id,
        "family_id": "STR-TREND-01",
        "purpose": "cli eval test",
        "status": ExperimentStatus.COMPLETED,
        "parameters": params_from_mapping({"trend_bars": 8, "max_hold_bars": 12}),
        "data_version": "binance-spot-v1",
        "data_start_utc": _utc(2026, 7, 1),
        "data_end_utc": _utc(2026, 7, 30),
        "code_version": "strategy_sha256:0123456789abcdef",
        "cost_model": "fee_10bps_slippage_5bps_source_public_schedule",
        "train_start_utc": _utc(2026, 7, 1),
        "train_end_utc": _utc(2026, 7, 15),
        "eval_start_utc": _utc(2026, 7, 16),
        "eval_end_utc": _utc(2026, 7, 30),
        "causal_check": CausalCheck.PREFIX_DIFFERENTIAL,
        "random_seed": 7,
        "observed_at_utc": _utc(2026, 7, 31),
        "recorded_by": "researcher-a",
        "influenced_selection": False,
        "parent_trial_id": None,
        "blind_set_id": "holdout-2026",
        "failure_reason": None,
    }
    return ExperimentRecord(**{**defaults, **overrides})


def _setup_registry(tmp_path: Path) -> tuple[Path, Path]:
    reg_path = tmp_path / "experiments.jsonl"
    log_path = tmp_path / "blind_access.jsonl"
    registry = ExperimentRegistry(reg_path)
    access_log = BlindSetAccessLog(log_path)
    registry.register(_make_record("t-pass"))
    access_log.record(
        BlindSetAccess(
            blind_set_id="holdout-2026",
            kind=BlindAccessKind.FINAL_EVALUATION,
            accessed_at_utc=_utc(2026, 7, 31),
            recorded_by="researcher-a",
            trial_id="t-pass",
        )
    )
    registry.register(
        _make_record(
            "t-deny",
            family_id="STR-SMA-01",
            causal_check=CausalCheck.INDEX_ONLY,
            blind_set_id=None,
        )
    )
    return reg_path, log_path


def test_cli_portfolio_eval_multi_candidate_json_markdown_and_admission(
    tmp_path: Path,
    capsys: pytest.CaptureFixture[str],
) -> None:
    ohlcv = tmp_path / "btc_4h.csv"
    _write_4h_regime_ohlcv_csv(ohlcv)
    reg_path, log_path = _setup_registry(tmp_path)
    out_json = tmp_path / "eval.json"
    out_md = tmp_path / "eval.md"

    cand_trend = json.dumps(
        {
            "name": "trend_a",
            "strategy": "py_core.strategies.trend:TrendFollowingStrategy",
            "params": {"trend_bars": 8, "max_hold_bars": 12},
            "trial_id": "t-pass",
        }
    )
    cand_sma = json.dumps(
        {
            "name": "sma_b",
            "strategy": "py_core.strategies.sma_crossover:SmaCrossoverStrategy",
            "params": {"fast_window": 5, "slow_window": 15},
            "trial_id": "t-deny",
        }
    )

    args = build_parser().parse_args(
        [
            "portfolio-eval",
            "--ohlcv",
            str(ohlcv),
            "--candidate",
            cand_trend,
            "--candidate",
            cand_sma,
            "--candidate",
            "sma_short=py_core.strategies.sma_crossover:SmaCrossoverStrategy",
            "--benchmark",
            "cash_flat",
            "--experiment-registry",
            str(reg_path),
            "--blind-set-access-log",
            str(log_path),
            "--bootstrap-resamples",
            "100",
            "--output-json",
            str(out_json),
            "--output-markdown",
            str(out_md),
            "--json",
        ]
    )
    rc = cmd_portfolio_eval(args)
    assert rc == 0

    payload = json.loads(capsys.readouterr().out)
    assert payload["non_authorizing"] is True
    assert payload["benchmark_name"] == "cash_flat"
    assert payload["n_observations"] == 120
    assert len(payload["candidates"]) == 3

    by_name = {c["name"]: c for c in payload["candidates"]}
    assert by_name["trend_a"]["admitted"] is True
    assert by_name["trend_a"]["trial_id"] == "t-pass"
    assert by_name["sma_b"]["admitted"] is False
    assert by_name["sma_b"]["trial_id"] == "t-deny"
    assert by_name["sma_short"]["admitted"] is None

    assert json.loads(out_json.read_text(encoding="utf-8")) == payload
    md_text = out_md.read_text(encoding="utf-8")
    assert "# 多候选实验族评估报告（非交易授权）" in md_text
    assert "`trend_a`" in md_text
    assert "`sma_short`" in md_text


def test_cli_portfolio_eval_buy_hold_markdown_and_main_dispatch(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
    capsys: pytest.CaptureFixture[str],
) -> None:
    ohlcv = tmp_path / "btc_4h.csv"
    _write_4h_regime_ohlcv_csv(ohlcv, bars=60)

    monkeypatch.setattr(
        "sys.argv",
        [
            "cli",
            "portfolio-eval",
            "--ohlcv",
            str(ohlcv),
            "--candidate",
            "trend=py_core.strategies.trend:TrendFollowingStrategy",
            "--benchmark",
            "buy_hold",
            "--bootstrap-resamples",
            "60",
        ],
    )
    with pytest.raises(SystemExit) as exc:
        main()
    assert exc.value.code == 0

    out = capsys.readouterr().out
    assert "# 多候选实验族评估报告（非交易授权）" in out
    assert "`buy_hold`" in out
    assert NON_AUTH_NOTICE.strip() in out


def test_cli_portfolio_eval_error_paths(
    tmp_path: Path,
    capsys: pytest.CaptureFixture[str],
) -> None:
    # 1. OHLCV 缺失
    args = build_parser().parse_args(
        [
            "portfolio-eval",
            "--ohlcv",
            str(tmp_path / "missing.csv"),
            "--candidate",
            "a=py_core.strategies.trend:TrendFollowingStrategy",
        ]
    )
    assert cmd_portfolio_eval(args) == 1
    assert "OHLCV 文件不存在" in capsys.readouterr().err

    ohlcv = tmp_path / "btc_4h.csv"
    _write_4h_regime_ohlcv_csv(ohlcv, bars=50)

    # 2. --require-admission 缺少 --experiment-registry
    args = build_parser().parse_args(
        [
            "portfolio-eval",
            "--ohlcv",
            str(ohlcv),
            "--candidate",
            "a=py_core.strategies.trend:TrendFollowingStrategy",
            "--require-admission",
        ]
    )
    assert cmd_portfolio_eval(args) == 1
    assert "--require-admission" in capsys.readouterr().err

    # 3. 指定的台账文件不存在
    args = build_parser().parse_args(
        [
            "portfolio-eval",
            "--ohlcv",
            str(ohlcv),
            "--candidate",
            "a=py_core.strategies.trend:TrendFollowingStrategy",
            "--experiment-registry",
            str(tmp_path / "no_reg.jsonl"),
        ]
    )
    assert cmd_portfolio_eval(args) == 1
    assert "实验台账文件不存在" in capsys.readouterr().err

    # 4. 损坏的 --candidate 语法
    for bad in (
        "",
        "missing_equals",
        "bad=missing_colon",
        "[]",
        '{"name":"","strategy":"m:C"}',
        '{"name":"a","strategy":"no_colon"}',
        '{"name":"a","strategy":"m:C","params":[]}',
        '{"name":"a","strategy":"m:C","trial_id":""}',
    ):
        with pytest.raises((ValueError, TypeError)):
            _parse_candidate_spec(bad)

    args = build_parser().parse_args(
        [
            "portfolio-eval",
            "--ohlcv",
            str(ohlcv),
            "--candidate",
            "bad_spec",
        ]
    )
    assert cmd_portfolio_eval(args) == 1
    assert "portfolio-eval 执行失败" in capsys.readouterr().err

    # 5. 重复候选名
    args = build_parser().parse_args(
        [
            "portfolio-eval",
            "--ohlcv",
            str(ohlcv),
            "--candidate",
            "dup=py_core.strategies.trend:TrendFollowingStrategy",
            "--candidate",
            "dup=py_core.strategies.sma_crossover:SmaCrossoverStrategy",
        ]
    )
    assert cmd_portfolio_eval(args) == 1
    assert "duplicate" in capsys.readouterr().err

    # 6. 未来函数策略必须被因果核验阻断
    leaky_spec = f"{__name__}:_LeakyDummyStrategy"
    args = build_parser().parse_args(
        [
            "portfolio-eval",
            "--ohlcv",
            str(ohlcv),
            "--candidate",
            f"leaky={leaky_spec}",
            "--allow-external-strategy",
        ]
    )
    assert cmd_portfolio_eval(args) == 1
    assert "portfolio-eval 执行失败" in capsys.readouterr().err

    # 7. _build_benchmark_paper_bars 边界校验
    empty_df = pd.DataFrame(columns=["open", "high", "low", "close", "volume"])
    with pytest.raises(ValueError, match="DatetimeIndex"):
        _build_benchmark_paper_bars(
            empty_df,
            timeframe=OhlcvTimeframe("4h"),
            source_id="test",
            quality=TimeInfoQuality.OBSERVED,
            fx_quote_to_cny=Decimal("7.2"),
            target_signal=0.0,
        )

    idx = pd.date_range("2026-07-01", periods=2, freq="4h", tz="UTC")
    small_df = pd.DataFrame(
        {"open": [100.0, 101.0], "high": [102.0, 103.0], "low": [99.0, 100.0], "close": [101.0, 102.0], "volume": [10.0, 10.0]},
        index=idx,
    )
    with pytest.raises(ValueError, match="non-negative"):
        _build_benchmark_paper_bars(
            small_df,
            timeframe=OhlcvTimeframe("4h"),
            source_id="test",
            quality=TimeInfoQuality.OBSERVED,
            fx_quote_to_cny=Decimal("7.2"),
            target_signal=1.0,
            receipt_delay=timedelta(seconds=-1),
        )


def test_cli_ablate_filter_return_and_defensive_with_exports(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
    capsys: pytest.CaptureFixture[str],
) -> None:
    ohlcv = tmp_path / "btc_4h.csv"
    _write_4h_regime_ohlcv_csv(ohlcv)
    out_json = tmp_path / "ablation.json"
    out_md = tmp_path / "ablation.md"

    args = build_parser().parse_args(
        [
            "ablate-filter",
            "--ohlcv",
            str(ohlcv),
            "--strategy",
            "py_core.strategies.trend:TrendFollowingStrategy",
            "--strategy-params",
            '{"trend_bars": 8, "max_hold_bars": 12}',
            "--objective",
            "defensive_improvement",
            "--n-resamples",
            "100",
            "--output-json",
            str(out_json),
            "--output-markdown",
            str(out_md),
            "--json",
        ]
    )
    rc = cmd_ablate_filter(args)
    assert rc == 0

    payload = json.loads(capsys.readouterr().out)
    assert payload["non_authorizing"] is True
    assert payload["objective"] == "defensive_improvement"
    assert payload["observations"] > 0
    assert [s["stage"] for s in payload["stages"]] == [
        "A0_fixed",
        "A1_vol_target",
        "A2_regime_cap",
        "A3_er_filter",
        "A4_recovery_hysteresis",
    ]
    assert len(payload["incremental_comparisons"]) == 4
    assert len(payload["vs_baseline_comparisons"]) == 4
    assert json.loads(out_json.read_text(encoding="utf-8")) == payload

    md_text = out_md.read_text(encoding="utf-8")
    assert "# A0–A4 市场过滤器增量消融报告（非交易授权）" in md_text
    assert "## 阶段指标" in md_text
    assert "## 增量比较（相邻阶段）" in md_text
    assert "## 相对 A0 基线比较" in md_text

    # return_improvement + Markdown stdout + main() 分发
    monkeypatch.setattr(
        "sys.argv",
        [
            "cli",
            "ablate-filter",
            "--ohlcv",
            str(ohlcv),
            "--strategy",
            "py_core.strategies.sma_crossover:SmaCrossoverStrategy",
            "--strategy-params",
            '{"fast_window": 5, "slow_window": 15}',
            "--objective",
            "return_improvement",
            "--n-resamples",
            "80",
        ],
    )
    with pytest.raises(SystemExit) as exc:
        main()
    assert exc.value.code == 0

    out = capsys.readouterr().out
    assert "return_improvement" in out
    assert NON_AUTH_NOTICE.strip() in out


def test_cli_ablate_filter_error_paths(
    tmp_path: Path,
    capsys: pytest.CaptureFixture[str],
) -> None:
    # 1. OHLCV 缺失
    args = build_parser().parse_args(
        [
            "ablate-filter",
            "--ohlcv",
            str(tmp_path / "missing.csv"),
            "--strategy",
            "py_core.strategies.trend:TrendFollowingStrategy",
        ]
    )
    assert cmd_ablate_filter(args) == 1
    assert "OHLCV 文件不存在" in capsys.readouterr().err

    ohlcv = tmp_path / "btc_4h.csv"
    _write_4h_regime_ohlcv_csv(ohlcv, bars=60)

    # 2. 股票日内年化因子必须失败关闭
    args = build_parser().parse_args(
        [
            "ablate-filter",
            "--ohlcv",
            str(ohlcv),
            "--strategy",
            "py_core.strategies.trend:TrendFollowingStrategy",
            "--market",
            "a_share",
            "--timeframe",
            "4h",
        ]
    )
    assert cmd_ablate_filter(args) == 1
    assert "ablate-filter 执行失败" in capsys.readouterr().err

    # 3. recovery_hold_bars=0 违反 A0–A4 合同
    args = build_parser().parse_args(
        [
            "ablate-filter",
            "--ohlcv",
            str(ohlcv),
            "--strategy",
            "py_core.strategies.trend:TrendFollowingStrategy",
            "--recovery-hold-bars",
            "0",
        ]
    )
    assert cmd_ablate_filter(args) == 1
    assert "recovery_hold_bars" in capsys.readouterr().err

    # 4. 未来函数策略必须被因果核验阻断
    leaky_spec = f"{__name__}:_LeakyDummyStrategy"
    args = build_parser().parse_args(
        [
            "ablate-filter",
            "--ohlcv",
            str(ohlcv),
            "--strategy",
            leaky_spec,
            "--allow-external-strategy",
        ]
    )
    assert cmd_ablate_filter(args) == 1
    assert "ablate-filter 执行失败" in capsys.readouterr().err
