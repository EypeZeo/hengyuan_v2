"""Stage B candidate C3: 28-day trend with a buffer band and volatility-targeted weight (preregistration §3).

Unlike the other strategies, the signal is the target weight itself: 0 when flat, otherwise ``min(0.50, 0.25 / sigma)`` with
``sigma = max(annualised std over 42 bars, annualised std over 168 bars, 0.30)``.

Enter when the 168-bar return exceeds +2%, leave when it is at or below -2%, otherwise keep the state. After the holding limit the
strategy waits for the exit condition before it may enter again. Research only.
"""

from __future__ import annotations

import math
from numbers import Integral, Real
from typing import Any

import pandas as pd

from py_core.strategies.base import Strategy, validate_signal_output
from py_core.strategies.trend import MAX_HOLD_BARS_4H_21D, TREND_BARS_4H_28D

_DECISION_INTERVAL = pd.Timedelta(4, unit="h")
# 4-hour periods per 365-day year.
_PERIODS_PER_YEAR = 2190

_FLAT = 0
_HOLDING = 1
_AWAIT_RESET = 2


class BufferedTrendStrategy(Strategy):
    def __init__(
        self,
        trend_bars: int = TREND_BARS_4H_28D,
        max_hold_bars: int = MAX_HOLD_BARS_4H_21D,
        buffer: float = 0.02,
        vol_target: float = 0.25,
        vol_short_bars: int = 42,
        vol_long_bars: int = 168,
        vol_floor: float = 0.30,
        max_weight: float = 0.50,
    ) -> None:
        for name, bars in (
            ("trend_bars", trend_bars),
            ("max_hold_bars", max_hold_bars),
            ("vol_short_bars", vol_short_bars),
            ("vol_long_bars", vol_long_bars),
        ):
            if isinstance(bars, bool) or not isinstance(bars, Integral) or bars < 2:
                raise ValueError(f"{name} must be an integer of at least 2, got {bars!r}")
        for name, value in (("buffer", buffer), ("vol_target", vol_target), ("vol_floor", vol_floor), ("max_weight", max_weight)):
            if isinstance(value, bool) or not isinstance(value, Real) or not math.isfinite(float(value)) or value <= 0:
                raise ValueError(f"{name} must be a finite positive number, got {value!r}")
        if max_weight > 1:
            raise ValueError(f"max_weight must be at most 1, got {max_weight!r}")
        self.trend_bars = int(trend_bars)
        self.max_hold_bars = int(max_hold_bars)
        self.buffer = float(buffer)
        self.vol_target = float(vol_target)
        self.vol_short_bars = int(vol_short_bars)
        self.vol_long_bars = int(vol_long_bars)
        self.vol_floor = float(vol_floor)
        self.max_weight = float(max_weight)

    def generate_signals(self, df: pd.DataFrame) -> pd.Series[Any]:
        intervals = df.index[1:] - df.index[:-1]
        if not (intervals == _DECISION_INTERVAL).all():
            raise ValueError("C3 needs contiguous 4-hour bars")
        close = df["close"].astype(float)
        past_return = close.pct_change(periods=self.trend_bars, fill_method=None)
        returns = close.pct_change(fill_method=None)
        annual = math.sqrt(_PERIODS_PER_YEAR)
        short_vol = returns.rolling(self.vol_short_bars, min_periods=self.vol_short_bars).std(ddof=1) * annual
        long_vol = returns.rolling(self.vol_long_bars, min_periods=self.vol_long_bars).std(ddof=1) * annual

        values: list[float] = []
        state = _FLAT
        held_bars = 0
        for i in range(len(close)):
            trend = float(past_return.iloc[i])
            short_i = float(short_vol.iloc[i])
            long_i = float(long_vol.iloc[i])
            if not (math.isfinite(trend) and math.isfinite(short_i) and math.isfinite(long_i)):
                values.append(float("nan"))
                continue
            weight = min(self.max_weight, self.vol_target / max(short_i, long_i, self.vol_floor))

            if state == _FLAT:
                if trend > self.buffer:
                    state = _HOLDING
                    held_bars = 1
                    values.append(weight)
                else:
                    values.append(0.0)
            elif state == _HOLDING:
                if trend <= -self.buffer:
                    state = _FLAT
                    held_bars = 0
                    values.append(0.0)
                elif held_bars >= self.max_hold_bars:
                    state = _AWAIT_RESET
                    held_bars = 0
                    values.append(0.0)
                else:
                    held_bars += 1
                    values.append(weight)
            else:  # _AWAIT_RESET
                if trend <= -self.buffer:
                    state = _FLAT
                values.append(0.0)

        signal = pd.Series(values, index=df.index, dtype=float)
        validate_signal_output(signal, df)
        return signal
