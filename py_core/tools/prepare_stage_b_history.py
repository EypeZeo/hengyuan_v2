"""Prepare the stage B development segment (docs/STAGE_B_PREREGISTRATION.md §2) from local archives.

PLAN-04's preparation takes one calendar year and refuses any irregularity. The development segment spans 2017-08-17 to 2024-01-01, where the
exchange has missing 4-hour bars and bars cut short by maintenance, and USDT/USD has no source before 2021-05:

- a missing bar is filled with the previous close and flagged ``gap``; no decision or fill may use it. More than 1% missing is refused;
- a bar that exists but closed early is an ordinary bar (flagged ``short``), with the period boundary as its close time;
- a day without a USDT/USD close is priced at 1 USD and recorded.

The manifests have PLAN-04's format, so ``load_historical_market`` validates them. The flags are written next to them; a consumer must read them.
The held-out year is out of reach: an end date past 2024-01-01 is refused.
"""

from __future__ import annotations

import argparse
import csv
import io
import json
from bisect import bisect_left
from collections.abc import Sequence
from dataclasses import asdict, dataclass
from datetime import UTC, date, datetime, timedelta
from decimal import Decimal
from pathlib import Path
from tempfile import TemporaryDirectory
from zipfile import BadZipFile, ZipFile

from py_core.research.plan04_comparison import ExecutionAssumptions
from py_core.research.plan04_history import load_historical_market
from py_core.tools.prepare_plan04_history import _midnight, _price, _usd_cny, _usdt_usd

DEVELOPMENT_START = date(2017, 8, 17)
DEVELOPMENT_END = date(2024, 1, 1)
MAX_GAP_RATIO = Decimal("0.01")

_EPOCH = datetime(1970, 1, 1, tzinfo=UTC)
_DAY = timedelta(days=1)
_FOUR_HOURS = timedelta(hours=4)
_MILLISECOND = timedelta(milliseconds=1)
_SYMBOL_STEPS = {"BTCUSDT": Decimal("0.00001"), "ETHUSDT": Decimal("0.0001")}


@dataclass(frozen=True, slots=True)
class Bar:
    opened: datetime
    open_price: Decimal
    close_price: Decimal
    gap: bool = False
    # How long the exchange actually traded, when less than the full period.
    short_minutes: Decimal | None = None


def parse_kline(row: Sequence[str]) -> Bar:
    """One Binance Spot bar with millisecond timestamps (every archive before 2025)."""
    if len(row) != 12:
        raise ValueError("Binance Spot kline must have twelve fields")
    try:
        opened = _EPOCH + int(row[0]) * _MILLISECOND
        traded = (int(row[6]) + 1) * _MILLISECOND - int(row[0]) * _MILLISECOND
    except (ValueError, OverflowError) as error:
        raise ValueError("invalid Binance Spot kline timestamp") from error
    # The archive once records a close 1 ms late, on the next period's opening instant (2017-09-06 12:00).
    if (opened - _EPOCH) % _FOUR_HOURS or not timedelta(0) < traded <= _FOUR_HOURS + _MILLISECOND:
        raise ValueError(f"invalid 4-hour kline boundary at {opened.isoformat()}")
    opening, high, low, closing = map(_price, row[1:5])
    if not low <= min(opening, closing) <= max(opening, closing) <= high:
        raise ValueError(f"invalid kline price range at {opened.isoformat()}")
    # A close time a few milliseconds off the boundary is not a shortened bar.
    short = None if _FOUR_HOURS - traded < timedelta(minutes=1) else Decimal(traded // _MILLISECOND) / 60_000
    return Bar(opened, opening, closing, short_minutes=short)


def _months(start: date, end: date) -> list[tuple[int, int]]:
    months = []
    year, month = start.year, start.month
    while date(year, month, 1) < end:
        months.append((year, month))
        year, month = (year + 1, 1) if month == 12 else (year, month + 1)
    return months


def _read_bars(raw_dir: Path, symbol: str, start: date, end: date) -> list[Bar]:
    bars: list[Bar] = []
    for year, month in _months(start, end):
        stem = f"{symbol}-4h-{year}-{month:02d}"
        with (
            ZipFile(raw_dir / f"{stem}.zip") as archive,
            archive.open(f"{stem}.csv") as member,
            io.TextIOWrapper(member, encoding="utf-8") as handle,
        ):
            for row in csv.reader(handle):
                bar = parse_kline(row)
                if (bar.opened.year, bar.opened.month) != (year, month):
                    raise ValueError(f"{stem} contains a kline from a different month")
                if bars and bar.opened <= bars[-1].opened:
                    raise ValueError(f"repeated or unordered kline at {bar.opened.isoformat()}")
                if _midnight(start) <= bar.opened < _midnight(end):
                    bars.append(bar)
    return bars


def fill_gaps(bars: Sequence[Bar], start: date, end: date) -> list[Bar]:
    """A contiguous series from the first bar to ``end``; refuses one with more than 1% of it missing."""
    if not bars or bars[0].opened.date() != start:
        raise ValueError(f"the series must begin on {start.isoformat()}")
    filled: list[Bar] = []
    by_open = {bar.opened: bar for bar in bars}
    expected = bars[0].opened
    while expected < _midnight(end):
        bar = by_open.get(expected)
        if bar is None:
            previous = filled[-1].close_price
            bar = Bar(expected, previous, previous, gap=True)
        filled.append(bar)
        expected += _FOUR_HOURS
    missing = sum(bar.gap for bar in filled)
    if Decimal(missing) > MAX_GAP_RATIO * len(filled):
        raise ValueError(f"insufficient data: {missing} of {len(filled)} bars are missing, more than {MAX_GAP_RATIO:%}")
    return filled


def _quote_rates(
    start: date, end: date, usd_cny: dict[date, Decimal], usdt_usd: dict[datetime, Decimal]
) -> tuple[list[tuple[datetime, datetime, Decimal]], list[date]]:
    observation_days = sorted(usd_cny)
    rates, fallback = [], []
    for index in range((end - start).days):
        day = _midnight(start) + index * _DAY
        previous = bisect_left(observation_days, day.date()) - 1
        if previous < 0:
            raise ValueError(f"no prior ECB observation for {day.date()}")
        observed = observation_days[previous]
        if day not in usdt_usd:
            fallback.append(day.date())
        rates.append((_midnight(observed), day, usd_cny[observed] * usdt_usd.get(day, Decimal(1))))
    return rates, fallback


def _ranges(items: Sequence[datetime] | Sequence[date], step: timedelta) -> list[list[str]]:
    result: list[list[datetime | date]] = []
    for item in items:
        if result and item - result[-1][1] == step:
            result[-1][1] = item
        else:
            result.append([item, item])
    return [[first.isoformat(), last.isoformat()] for first, last in result]


def _write_csv(path: Path, header: tuple[str, ...], rows: Sequence[tuple[object, ...]]) -> None:
    with path.open("x", encoding="utf-8", newline="") as handle:
        writer = csv.writer(handle)
        writer.writerow(header)
        writer.writerows(rows)


def prepare_development(
    raw_dir: Path, output: Path, *, start: date = DEVELOPMENT_START, end: date = DEVELOPMENT_END
) -> dict[str, object]:
    """Validate both markets, then publish the input directory; returns the data-quality record."""
    if not start < end <= DEVELOPMENT_END:
        raise ValueError(f"the segment must end by {DEVELOPMENT_END.isoformat()}; later data is held out")
    if output.exists():
        raise FileExistsError(f"output directory already exists: {output}")
    rates, fallback = _quote_rates(start, end, _usd_cny(raw_dir / "ecb.csv"), _usdt_usd(raw_dir))
    symbols: dict[str, object] = {}
    quality: dict[str, object] = {
        "start": start.isoformat(),
        "end": end.isoformat(),
        "usdt_usd_fallback_days": len(fallback),
        "usdt_usd_fallback_ranges": _ranges(fallback, _DAY),
        "symbols": symbols,
    }
    output.parent.mkdir(parents=True, exist_ok=True)
    with TemporaryDirectory(prefix=".stage-b-", dir=output.parent) as temporary:
        stage = Path(temporary)
        _write_csv(stage / "quote-rates.csv", ("observed_at_utc", "available_at_utc", "quote_cny_rate"), rates)
        for symbol, step in _SYMBOL_STEPS.items():
            bars = fill_gaps(_read_bars(raw_dir, symbol, start, end), start, end)
            bars_file = f"{symbol}-dev-bars.csv"
            _write_csv(
                stage / bars_file,
                ("open_time_utc", "close_time_utc", "open_price", "close_price"),
                [(bar.opened, bar.opened + _FOUR_HOURS, bar.open_price, bar.close_price) for bar in bars],
            )
            _write_csv(
                stage / f"{symbol}-flags.csv",
                ("open_time_utc", "gap", "short_minutes"),
                [(bar.opened, int(bar.gap), bar.short_minutes or "") for bar in bars if bar.gap or bar.short_minutes],
            )
            # Base costs of the preregistration (§4). Hosting is listed apart from the results, so no monthly cost here;
            # the conversion fee is PLAN-04's and applies to the candidates and their control alike.
            execution = ExecutionAssumptions(
                price_tick=Decimal("0.01"),
                quantity_step=step,
                min_notional=Decimal(5),
                trade_fee_rate=Decimal("0.001"),
                conversion_fee_rate=Decimal("0.002"),
                slippage_rate=Decimal("0.0005"),
                strategy_monthly_cost_cny=Decimal(0),
            )
            manifest = {
                "symbol": symbol,
                "data_version": f"binance-{symbol.lower()}-4h-{start}-{end}-ecb-cb-v1",
                "start_utc": bars[0].opened.isoformat(),
                "end_utc": _midnight(end).isoformat(),
                "bars_csv": bars_file,
                "quote_rates_csv": "quote-rates.csv",
                "max_rate_age_hours": 168,
                "execution": {key: str(value) for key, value in asdict(execution).items()},
            }
            manifest_path = stage / f"{symbol}.json"
            manifest_path.write_text(json.dumps(manifest, indent=2) + "\n", encoding="utf-8")
            load_historical_market(manifest_path)
            symbols[symbol] = {
                "first_bar": bars[0].opened.isoformat(),
                "bars": len(bars),
                "gap_bars": sum(bar.gap for bar in bars),
                "gap_ranges": _ranges([bar.opened for bar in bars if bar.gap], _FOUR_HOURS),
                "short_bars": [[bar.opened.isoformat(), str(bar.short_minutes)] for bar in bars if bar.short_minutes],
            }
        (stage / "data-quality.json").write_text(json.dumps(quality, indent=2) + "\n", encoding="utf-8")
        stage.rename(output)
    return quality


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--raw-dir", type=Path, required=True)
    parser.add_argument("--output-dir", type=Path, required=True)
    args = parser.parse_args()
    try:
        prepare_development(args.raw_dir, args.output_dir)
    except (OSError, ValueError, KeyError, BadZipFile) as error:
        parser.error(str(error))


if __name__ == "__main__":
    main()
