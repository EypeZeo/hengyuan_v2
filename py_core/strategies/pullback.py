"""STR-PULLBACK-01 顺势回调策略候选（PLAN-06，研究规划 §5.1）。

4 小时连续 K 线决策，固定第一批研究规则：
- 14 日上升趋势参考（``trend_bars = 84``），严格截至上一周期（``t - 1``），
  不读取当根收盘价；
- 过去 7 日价格标准化窗口（``zscore_bars = 42``），均值与样本标准差均排除当前值
  （基于 ``t - zscore_bars .. t - 1``）；
- 进入阈值第一批只比较两个预注册候选：``z <= -1.5`` 与 ``z <= -2.0``；
- 回到均值（``z >= 0`` 或平坦窗口下 ``close >= mean``）、趋势失效（``trend <= 0``）
  或达到 72 小时持有上限（``max_hold_bars = 18``），任一满足即生成退出意图；
- 退出后进入复位等待（``_AWAIT_RESET``）：当且仅当先观察到 ``z > entry_z``
  （回调结束）或 ``trend <= 0``（趋势失效），才回到空仓等待下一次新回调，避免
  触及持有上限后在同一次深回调里次根立即重复买入。

历史不足（warm-up）时输出 ``NaN``；本模块为纯研究策略，不具实盘交易授权效力。
"""

from __future__ import annotations

import math
from numbers import Integral, Real
from typing import Any

import pandas as pd

from py_core.strategies.base import Strategy, validate_signal_output

#: 研究规划 §5.1 冻结的第一批默认参数（4h 决策）：14 日趋势 = 84 个 4h bar。
PULLBACK_TREND_BARS_4H_14D = 84
#: 7 日标准化窗口 = 42 个 4h bar。
PULLBACK_ZSCORE_BARS_4H_7D = 42
#: 72 小时持有上限 = 18 个 4h bar。
PULLBACK_MAX_HOLD_BARS_4H_72H = 18
#: 第一批预注册的两个进入阈值候选。
PULLBACK_ENTRY_Z_CANDIDATES: tuple[float, float] = (-1.5, -2.0)

_DECISION_INTERVAL = pd.Timedelta(4, unit="h")

_FLAT = 0
_HOLDING = 1
_AWAIT_RESET = 2


class PullbackStrategy(Strategy):
    """STR-PULLBACK-01：上升趋势中回调进入 + 均值回归/趋势失效/持有上限退出 + 复位门槛。"""

    def __init__(
        self,
        trend_bars: int = PULLBACK_TREND_BARS_4H_14D,
        zscore_bars: int = PULLBACK_ZSCORE_BARS_4H_7D,
        entry_z: float = PULLBACK_ENTRY_Z_CANDIDATES[0],
        max_hold_bars: int = PULLBACK_MAX_HOLD_BARS_4H_72H,
    ) -> None:
        for name, bars in (("trend_bars", trend_bars), ("max_hold_bars", max_hold_bars)):
            if isinstance(bars, bool) or not isinstance(bars, Integral) or bars <= 0:
                raise ValueError(f"{name} 必须为正整数，当前值为 {bars!r}")
        if isinstance(zscore_bars, bool) or not isinstance(zscore_bars, Integral) or zscore_bars < 2:
            raise ValueError(f"zscore_bars 必须为不小于 2 的整数，当前值为 {zscore_bars!r}")
        if (
            isinstance(entry_z, bool)
            or not isinstance(entry_z, Real)
            or not math.isfinite(float(entry_z))
            or float(entry_z) >= 0.0
        ):
            raise ValueError(f"entry_z 必须为有限负数，当前值为 {entry_z!r}")
        entry_z_float = float(entry_z)

        self.trend_bars: int = int(trend_bars)
        self.zscore_bars: int = int(zscore_bars)
        self.entry_z: float = entry_z_float
        self.max_hold_bars: int = int(max_hold_bars)

    def generate_signals(self, df: pd.DataFrame) -> pd.Series[Any]:
        intervals = df.index[1:] - df.index[:-1]
        if not (intervals == _DECISION_INTERVAL).all():
            raise ValueError("STR-PULLBACK-01 需要连续的 4 小时 K 线")

        close = df["close"].astype(float)
        # 严格排除当前 bar：趋势、均值与标准差全部只用到 t - 1。
        prev_close = close.shift(1)
        prev_trend = prev_close.pct_change(periods=self.trend_bars, fill_method=None)
        rolling_mean = prev_close.rolling(window=self.zscore_bars, min_periods=self.zscore_bars).mean()
        rolling_std = prev_close.rolling(window=self.zscore_bars, min_periods=self.zscore_bars).std(ddof=1)

        values: list[float] = []
        state = _FLAT
        held_bars = 0

        for i in range(len(close)):
            trend = float(prev_trend.iloc[i])
            mean_i = float(rolling_mean.iloc[i])
            std_i = float(rolling_std.iloc[i])
            close_i = float(close.iloc[i])

            if not (math.isfinite(trend) and math.isfinite(mean_i) and math.isfinite(std_i)):
                values.append(float("nan"))
                continue

            if std_i > 0.0:
                z_float = (close_i - mean_i) / std_i
                z_val: float | None = z_float
                mean_reverted = z_float >= 0.0
                reset_observed = trend <= 0.0 or z_float > self.entry_z
            else:
                # 过去窗口价格完全平坦（std == 0）：不除以零，也不把无波动误判为回调进入。
                z_val = None
                mean_reverted = close_i >= mean_i
                reset_observed = trend <= 0.0 or close_i >= mean_i

            if state == _FLAT:
                if trend > 0.0 and z_val is not None and z_val <= self.entry_z:
                    state = _HOLDING
                    held_bars = 1
                    values.append(1.0)
                else:
                    values.append(0.0)
            elif state == _HOLDING:
                if trend <= 0.0 or mean_reverted:
                    # 趋势失效或已回到均值：进入条件已解除，无需额外等待复位。
                    state = _FLAT
                    held_bars = 0
                    values.append(0.0)
                elif held_bars >= self.max_hold_bars:
                    # 触及持有上限：若当下仍处于满足进入条件的回调区间，须先观察复位才可再入。
                    state = _FLAT if reset_observed else _AWAIT_RESET
                    held_bars = 0
                    values.append(0.0)
                else:
                    held_bars += 1
                    values.append(1.0)
            else:  # _AWAIT_RESET
                if reset_observed:
                    state = _FLAT
                values.append(0.0)

        signal = pd.Series(values, index=df.index, dtype=float)
        validate_signal_output(signal, df)
        return signal
