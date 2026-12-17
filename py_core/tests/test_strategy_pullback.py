"""STR-PULLBACK-01（PullbackStrategy）测试：状态机、严格排除当根值、边界与 SAFE-05 因果门。"""

from __future__ import annotations

from datetime import UTC, datetime, timedelta
from pathlib import Path
from typing import Any

import numpy as np
import pandas as pd
import pytest

from py_core.backtests.cli import build_parser, cmd_run
from py_core.research.experiments import CausalCheck, ExperimentRegistry
from py_core.strategies.base import checked_signals
from py_core.strategies.pullback import (
    PULLBACK_ENTRY_Z_CANDIDATES,
    PULLBACK_MAX_HOLD_BARS_4H_72H,
    PULLBACK_TREND_BARS_4H_14D,
    PULLBACK_ZSCORE_BARS_4H_7D,
    PullbackStrategy,
)

_BASE_DT = datetime(2024, 1, 1, tzinfo=UTC)


def _make_df(closes: list[float], *, step_hours: int = 4) -> pd.DataFrame:
    index = pd.DatetimeIndex([_BASE_DT + timedelta(hours=step_hours * i) for i in range(len(closes))])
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


def _write_ohlcv_csv(path: Path, closes: list[float]) -> None:
    lines = ["timestamp_utc,open,high,low,close,volume"]
    for bar, close in enumerate(closes):
        stamp = (_BASE_DT + timedelta(hours=4 * bar)).strftime("%Y-%m-%dT%H:%M:%SZ")
        lines.append(f"{stamp},{close},{close},{close},{close},1000")
    path.write_text("\n".join(lines) + "\n", encoding="utf-8")


def test_frozen_first_batch_defaults_match_plan() -> None:
    assert PULLBACK_TREND_BARS_4H_14D == 84
    assert PULLBACK_ZSCORE_BARS_4H_7D == 42
    assert PULLBACK_MAX_HOLD_BARS_4H_72H == 18
    assert PULLBACK_ENTRY_Z_CANDIDATES == (-1.5, -2.0)

    strategy = PullbackStrategy()
    assert strategy.trend_bars == 84
    assert strategy.zscore_bars == 42
    assert strategy.entry_z == -1.5
    assert strategy.max_hold_bars == 18


@pytest.mark.parametrize(
    "bad",
    [
        {"trend_bars": 0},
        {"trend_bars": -1},
        {"trend_bars": True},
        {"max_hold_bars": 0},
        {"max_hold_bars": False},
        {"zscore_bars": 1},
        {"zscore_bars": True},
        {"entry_z": 0.0},
        {"entry_z": 1.5},
        {"entry_z": float("nan")},
        {"entry_z": float("-inf")},
        {"entry_z": True},
    ],
)
def test_invalid_parameters_are_rejected(bad: dict[str, Any]) -> None:
    with pytest.raises(ValueError):
        PullbackStrategy(**bad)


def test_non_4h_or_gapped_bars_are_rejected() -> None:
    strat = PullbackStrategy(trend_bars=3, zscore_bars=3, entry_z=-1.5, max_hold_bars=3)
    with pytest.raises(ValueError, match="连续的 4 小时 K 线"):
        strat.generate_signals(_make_df([100.0, 101.0, 102.0, 103.0], step_hours=1))

    gapped = _make_df([100.0, 101.0, 102.0, 103.0], step_hours=4).drop(
        index=_BASE_DT + timedelta(hours=8)
    )
    with pytest.raises(ValueError, match="连续的 4 小时 K 线"):
        strat.generate_signals(gapped)


def test_trend_and_zscore_strictly_exclude_current_bar_and_exit_on_mean_reversion() -> None:
    # trend_bars=3, zscore_bars=3 -> warmup = max(3+1, 3) = 4 bars (indices 0..3 -> NaN).
    # Bar 4: prev_trend = close[3]/close[0] - 1 = 103/100 - 1 > 0
    #        z window = close[1..3] = [101, 102, 103] -> mean=102, std=1.0
    #        close[4] = 100.0 -> z = (100 - 102)/1 = -2.0 <= -1.5 -> ENTER (1.0)
    # Bar 5: prev_trend = close[4]/close[1] - 1 = 100/101 - 1 < 0 -> TREND EXIT (0.0)
    closes = [100.0, 101.0, 102.0, 103.0, 100.0, 100.5]
    strat = PullbackStrategy(trend_bars=3, zscore_bars=3, entry_z=-1.5, max_hold_bars=5)
    sig = strat.generate_signals(_make_df(closes))

    assert all(np.isnan(sig.iloc[i]) for i in range(4))
    assert sig.iloc[4] == 1.0  # entered even though close[4] dropped below close[1] (trend uses t-1!)
    assert sig.iloc[5] == 0.0  # trend at t-1 turned negative -> exit


def test_mean_reversion_exit_allows_fresh_reentry() -> None:
    # Warmup=5 (trend_bars=4, zscore_bars=3 -> first valid index 5).
    # Build steady uptrend then sharp 1-bar pullback -> enter -> bounce back to mean -> exit -> second pullback -> re-enter.
    closes = [
        100.0, 101.0, 102.0, 103.0, 104.0,  # 0..4 warmup
        105.0,  # 5: trend>0, z>0 -> 0.0
        101.5,  # 6: window [103, 104, 105] mean=104 std=1 -> z=-2.5 -> enter (1.0)
        104.0,  # 7: window [104, 105, 101.5] mean=103.5 -> close>=mean (z>=0) -> mean-reversion exit (0.0)
        106.0,  # 8: trend>0, z>0 -> 0.0
        107.0,  # 9: trend>0, z>0 -> 0.0
        108.0,  # 10: trend>0, z>0 -> 0.0
        104.0,  # 11: window [106, 107, 108] mean=107 std=1 -> z=-3.0 -> re-enter (1.0)
    ]
    strat = PullbackStrategy(trend_bars=4, zscore_bars=3, entry_z=-1.5, max_hold_bars=5)
    sig = strat.generate_signals(_make_df(closes))

    assert sig.iloc[5] == 0.0
    assert sig.iloc[6] == 1.0
    assert sig.iloc[7] == 0.0
    assert sig.iloc[11] == 1.0


def test_max_hold_exit_requires_reset_before_reentry() -> None:
    # trend_bars=6, zscore_bars=3, max_hold_bars=2, entry_z=-1.5.
    # Warmup = 7 bars (0..6).
    closes = [
        100.0, 102.0, 104.0, 106.0, 108.0, 110.0, 112.0,  # 0..6 warmup
        106.0,  # 7: prev [108,110,112] mean=110 std=2 -> z=-2.0 -> ENTER (held=1) -> 1.0
        105.0,  # 8: prev [110,112,106] mean=109.33 std=3.055 -> z=-1.42 -> still <0, trend>0 -> HOLD (held=2) -> 1.0
        101.0,  # 9: held==max_hold_bars (2), z = (101 - 107.67)/3.786 = -1.76 <= -1.5, trend=105/104-1>0
                #    -> EXIT to AWAIT_RESET (0.0)
        95.0,   # 10: still deep pullback (trend=101/106-1<0 -> resets to FLAT on bar 10, stays 0.0)
    ]
    strat = PullbackStrategy(trend_bars=6, zscore_bars=3, entry_z=-1.5, max_hold_bars=2)
    sig = strat.generate_signals(_make_df(closes))
    assert sig.iloc[7] == 1.0
    assert sig.iloc[8] == 1.0
    assert sig.iloc[9] == 0.0
    assert sig.iloc[10] == 0.0

    # Specifically verify staying in AWAIT_RESET while trend > 0 and z <= entry_z across consecutive bars,
    # then resetting when z > entry_z, and re-entering on a new pullback afterwards.
    closes_reset = [
        50.0, 52.0, 54.0, 56.0, 58.0, 60.0, 110.0, 112.0, 114.0,  # 0..8
        108.0,  # 9: trend=114/54>0, prev [110,112,114] mean=112 std=2 -> z=-2.0 -> ENTER (held=1)
        102.0,  # 10: held==1==max_hold_bars, prev [112,114,108] mean=111.33 std=3.055 -> z=-3.05 <= -1.5 -> EXIT to AWAIT_RESET
        92.0,   # 11: trend=102/58>0, prev [114,108,102] mean=108 std=6 -> z=-2.67 <= -1.5 -> STILL AWAIT_RESET (0.0!)
        105.0,  # 12: trend=92/60>0, prev [108,102,92] mean=100.67 std=8.08 -> z=+0.54 > -1.5 -> RESETS to FLAT (0.0)
        107.0,  # 13: flat (0.0)
        108.0,  # 14: flat (0.0)
        109.0,  # 15: flat (0.0)
        103.0,  # 16: prev [107,108,109] mean=108 std=1 -> z=-5.0, trend=109/108-1>0 -> RE-ENTER (1.0)
    ]
    strat_1 = PullbackStrategy(trend_bars=6, zscore_bars=3, entry_z=-1.5, max_hold_bars=1)
    sig_1 = strat_1.generate_signals(_make_df(closes_reset))
    assert sig_1.iloc[9] == 1.0
    assert sig_1.iloc[10] == 0.0  # max hold exit -> AWAIT_RESET
    assert sig_1.iloc[11] == 0.0  # blocked by AWAIT_RESET despite trend > 0 and z <= -1.5!
    assert sig_1.iloc[12] == 0.0  # reset observed -> FLAT (no entry on reset bar)
    assert sig_1.iloc[16] == 1.0  # re-entry allowed after reset


def test_flat_window_zero_std_produces_no_runtime_warning() -> None:
    # Rising earlier so trend > 0, then completely flat z-score window (std == 0).
    closes = [100.0, 105.0, 110.0, 110.0, 110.0, 110.0, 109.0, 110.0]
    strat = PullbackStrategy(trend_bars=3, zscore_bars=3, entry_z=-1.5, max_hold_bars=3)
    sig = strat.generate_signals(_make_df(closes))
    assert sig.iloc[5] == 0.0
    assert sig.iloc[6] == 0.0


@pytest.mark.parametrize("entry_z", PULLBACK_ENTRY_Z_CANDIDATES)
def test_pullback_strategy_passes_safe05_prefix_differential_gate(entry_z: float) -> None:
    rng = np.random.default_rng(7)
    steps = rng.normal(loc=0.002, scale=0.02, size=240)
    closes = list(100.0 * np.cumprod(1.0 + steps))
    df = _make_df(closes)

    strat = PullbackStrategy(entry_z=entry_z)
    sig, evidence = checked_signals(strat, df, points=8)
    assert len(sig) == len(df)
    assert len(evidence.sample_positions) >= 1


def test_pullback_strategy_loads_via_cli_and_registers_prefix_differential(
    tmp_path: Path, monkeypatch: pytest.MonkeyPatch
) -> None:
    rng = np.random.default_rng(11)
    closes = list(100.0 * np.cumprod(1.0 + rng.normal(loc=0.001, scale=0.015, size=180)))
    ohlcv = tmp_path / "ohlcv_4h.csv"
    registry_path = tmp_path / "experiments.jsonl"
    _write_ohlcv_csv(ohlcv, closes)
    monkeypatch.chdir(tmp_path)

    argv = [
        "run",
        "--ohlcv",
        str(ohlcv),
        "--strategy",
        "py_core.strategies.pullback:PullbackStrategy",
        "--strategy-params",
        '{"entry_z": -2.0}',
        "--timeframe",
        "4h",
        "--fee-source",
        "research_assumption",
        "--experiment-registry",
        str(registry_path),
        "--trial-id",
        "t-pullback-cli",
        "--run-id",
        "t-pullback-cli",
    ]
    assert cmd_run(build_parser().parse_args(argv)) == 0
    record = ExperimentRegistry(registry_path).by_trial("t-pullback-cli")
    assert record is not None
    assert record.causal_check is CausalCheck.PREFIX_DIFFERENTIAL
