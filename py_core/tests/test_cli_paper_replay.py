"""PLAN-10 统一回测 CLI ``paper-replay`` 子命令测试。"""

from __future__ import annotations

import json
from datetime import UTC, datetime, timedelta
from decimal import Decimal
from pathlib import Path
from typing import Any

import pandas as pd
import pytest

from py_core.backtests.cli import NON_AUTH_NOTICE, build_parser, cmd_paper_replay, main
from py_core.strategies.base import Strategy


class _LeakyDummyStrategy(Strategy):
    """故意窥探未来价格的桩策略，用于验证 CLI 因果门禁阻断。"""

    def generate_signals(self, df: pd.DataFrame) -> pd.Series[Any]:
        future_up = (df["close"].shift(-1) > df["close"]).fillna(False).astype(float)
        return future_up


def _write_4h_ohlcv_csv(path: Path, *, bars: int = 40) -> None:
    start = datetime(2026, 9, 1, 0, 0, tzinfo=UTC)
    lines = ["timestamp_utc,open,high,low,close,volume"]
    for i in range(bars):
        ts = (start + timedelta(hours=4 * i)).strftime("%Y-%m-%dT%H:%M:%SZ")
        # 先升后跌再回升，确保 TrendFollowingStrategy 触发买入与卖出
        if i < 25:
            price = 100.0 + i * 0.5
        elif i < 33:
            price = 112.0 - (i - 25) * 2.5
        else:
            price = 95.0 + (i - 33) * 1.0
        lines.append(f"{ts},{price},{price * 1.01:.2f},{price * 0.99:.2f},{price},100")
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")


def test_cli_paper_replay_json_drift_restart_and_artifacts(
    tmp_path: Path,
    capsys: pytest.CaptureFixture[str],
) -> None:
    ohlcv = tmp_path / "btc_4h.csv"
    out_dir = tmp_path / "out"
    _write_4h_ohlcv_csv(ohlcv)

    args = build_parser().parse_args(
        [
            "paper-replay",
            "--ohlcv",
            str(ohlcv),
            "--strategy",
            "py_core.strategies.trend:TrendFollowingStrategy",
            "--strategy-params",
            '{"trend_bars": 8, "max_hold_bars": 12}',
            "--initial-quote-deposit",
            "500",
            "--run-id",
            "p10-json-01",
            "--output-dir",
            str(out_dir),
            "--compare-zero-cost-reference",
            "--verify-restart-split",
            "20",
            "--json",
        ]
    )
    rc = cmd_paper_replay(args)
    assert rc == 0

    payload = json.loads(capsys.readouterr().out)
    assert payload["non_authorizing"] is True
    assert payload["run_id"] == "p10-json-01"
    assert payload["bar_count"] == 40
    assert payload["filled_count"] >= 1
    assert payload["restart_equivalent"] is True
    assert payload["drift_report"]["total_bars"] == 40
    assert Decimal(payload["drift_report"]["shadow_total_fee_quote"]) > Decimal(0)
    assert Decimal(payload["drift_report"]["shadow_total_slippage_quote"]) > Decimal(0)

    obs_path = Path(payload["artifacts"]["observations_jsonl"])
    summary_path = Path(payload["artifacts"]["summary_json"])
    assert obs_path.is_file()
    assert summary_path.is_file()
    assert payload["artifacts"]["observations_rows"] == 40
    assert len(obs_path.read_text(encoding="utf-8").splitlines()) == 40


def test_cli_paper_replay_human_output_and_explicit_assets(
    tmp_path: Path,
    capsys: pytest.CaptureFixture[str],
) -> None:
    ohlcv = tmp_path / "eth_4h.csv"
    _write_4h_ohlcv_csv(ohlcv)

    args = build_parser().parse_args(
        [
            "paper-replay",
            "--ohlcv",
            str(ohlcv),
            "--strategy",
            "py_core.strategies.trend:TrendFollowingStrategy",
            "--strategy-params",
            '{"trend_bars": 8, "max_hold_bars": 12}',
            "--symbol",
            "ETH/FDUSD",
            "--base-asset",
            "ETH",
            "--quote-asset",
            "FDUSD",
        ]
    )
    rc = cmd_paper_replay(args)
    assert rc == 0
    captured = capsys.readouterr().out
    assert "PLAN-10" in captured
    assert "ETH/FDUSD" in captured
    assert NON_AUTH_NOTICE.strip() in captured


def test_cli_paper_replay_require_receipt_rejects_modeled_bars(
    tmp_path: Path,
    capsys: pytest.CaptureFixture[str],
) -> None:
    ohlcv = tmp_path / "btc_4h.csv"
    _write_4h_ohlcv_csv(ohlcv, bars=20)

    args = build_parser().parse_args(
        [
            "paper-replay",
            "--ohlcv",
            str(ohlcv),
            "--strategy",
            "py_core.strategies.trend:TrendFollowingStrategy",
            "--strategy-params",
            '{"trend_bars": 6, "max_hold_bars": 8}',
            "--time-quality",
            "modeled",
            "--require-receipt",
            "--json",
        ]
    )
    assert cmd_paper_replay(args) == 0
    payload = json.loads(capsys.readouterr().out)
    assert payload["rejected_data_time_count"] == 20
    assert payload["filled_count"] == 0


def test_cli_paper_replay_fails_closed_on_bad_inputs_and_lookahead(
    tmp_path: Path,
    capsys: pytest.CaptureFixture[str],
) -> None:
    missing = tmp_path / "missing.csv"
    args_missing = build_parser().parse_args(
        [
            "paper-replay",
            "--ohlcv",
            str(missing),
            "--strategy",
            "py_core.strategies.trend:TrendFollowingStrategy",
        ]
    )
    assert cmd_paper_replay(args_missing) == 1
    assert "不存在" in capsys.readouterr().err

    ohlcv = tmp_path / "btc_4h.csv"
    _write_4h_ohlcv_csv(ohlcv, bars=20)

    args_bad_dec = build_parser().parse_args(
        [
            "paper-replay",
            "--ohlcv",
            str(ohlcv),
            "--strategy",
            "py_core.strategies.trend:TrendFollowingStrategy",
            "--slippage-bps",
            "not-a-decimal",
        ]
    )
    assert cmd_paper_replay(args_bad_dec) == 1

    args_bad_split = build_parser().parse_args(
        [
            "paper-replay",
            "--ohlcv",
            str(ohlcv),
            "--strategy",
            "py_core.strategies.trend:TrendFollowingStrategy",
            "--strategy-params",
            '{"trend_bars": 6, "max_hold_bars": 8}',
            "--verify-restart-split",
            "999",
        ]
    )
    assert cmd_paper_replay(args_bad_split) == 1

    args_leaky = build_parser().parse_args(
        [
            "paper-replay",
            "--ohlcv",
            str(ohlcv),
            "--strategy",
            f"{_LeakyDummyStrategy.__module__}:{_LeakyDummyStrategy.__name__}",
            "--allow-external-strategy",
        ]
    )
    assert cmd_paper_replay(args_leaky) == 1
    assert "失败" in capsys.readouterr().err


def test_cli_main_dispatches_paper_replay(
    tmp_path: Path,
    monkeypatch: pytest.MonkeyPatch,
) -> None:
    ohlcv = tmp_path / "btc_4h.csv"
    _write_4h_ohlcv_csv(ohlcv, bars=20)
    monkeypatch.setattr(
        "sys.argv",
        [
            "cli",
            "paper-replay",
            "--ohlcv",
            str(ohlcv),
            "--strategy",
            "py_core.strategies.trend:TrendFollowingStrategy",
            "--strategy-params",
            '{"trend_bars": 6, "max_hold_bars": 8}',
            "--json",
        ],
    )
    with pytest.raises(SystemExit) as exc_info:
        main()
    assert exc_info.value.code == 0
