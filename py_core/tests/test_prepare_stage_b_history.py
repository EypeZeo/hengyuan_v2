"""Tests for the stage B development-segment preparation (preregistration §2)."""

from __future__ import annotations

import csv
import io
import json
from datetime import UTC, date, datetime, timedelta
from decimal import Decimal
from pathlib import Path
from zipfile import ZipFile

import pytest

from py_core.research.plan04_history import load_historical_market
from py_core.tools.prepare_stage_b_history import parse_kline, prepare_development

_EPOCH = datetime(1970, 1, 1, tzinfo=UTC)
_START = date(2023, 11, 1)
_END = date(2024, 1, 1)
_SLOTS = 61 * 6


def _ms(value: datetime) -> int:
    return (value - _EPOCH) // timedelta(milliseconds=1)


def _row(opened: datetime, close: str = "11", minutes: float = 240, opening: str = "10") -> list[str]:
    low, high = "1", "1000"
    return [str(_ms(opened)), opening, high, low, close, "1", str(_ms(opened + timedelta(minutes=minutes)) - 1),
            "1", "1", "1", "1", "0"]


def _slots() -> list[datetime]:
    first = datetime(_START.year, _START.month, _START.day, tzinfo=UTC)
    return [first + timedelta(hours=4 * index) for index in range(_SLOTS)]


def _raw(
    directory: Path,
    *,
    drop: tuple[int, ...] = (),
    short: dict[int, float] | None = None,
    extra: list[list[str]] | None = None,
    usdt_days: int = 0,
) -> Path:
    directory.mkdir()
    short = short or {}
    for symbol in ("BTCUSDT", "ETHUSDT"):
        months: dict[str, list[list[str]]] = {}
        for index, opened in enumerate(_slots()):
            if index not in drop:
                row = _row(opened, close=str(100 + index), minutes=short.get(index, 240))
                months.setdefault(f"{opened:%Y-%m}", []).append(row)
        months["2023-12"].extend(extra or [])
        for month, rows in months.items():
            text = io.StringIO()
            csv.writer(text).writerows(rows)
            with ZipFile(directory / f"{symbol}-4h-{month}.zip", "w") as archive:
                archive.writestr(f"{symbol}-4h-{month}.csv", text.getvalue())
    ecb = ["TIME_PERIOD,CURRENCY,OBS_VALUE"]
    day = _START - timedelta(days=3)
    while day < _END:
        ecb += [f"{day},CNY,8", f"{day},USD,1.25"]
        day += timedelta(days=1)
    (directory / "ecb.csv").write_text("\n".join(ecb) + "\n", encoding="utf-8")
    # A candle opened on day D is usable from D+1; these give the last `usdt_days` days of the segment a price.
    last = datetime(_END.year, _END.month, _END.day, tzinfo=UTC)
    candles = [[_ms(last - timedelta(days=n + 2)) // 1000, 0.5, 0.5, 0.5, 0.5, 1] for n in range(usdt_days)]
    (directory / "coinbase-1.json").write_text(json.dumps(candles), encoding="utf-8")
    return directory


def _prepare(tmp_path: Path, raw: Path) -> tuple[Path, dict[str, object]]:
    output = tmp_path / "inputs"
    return output, prepare_development(raw, output, start=_START, end=_END)


def test_a_missing_bar_is_filled_with_the_previous_close_and_flagged(tmp_path: Path) -> None:
    output, quality = _prepare(tmp_path, _raw(tmp_path / "raw", drop=(7, 8)))

    market = load_historical_market(output / "BTCUSDT.json")
    assert len(market.bars) == _SLOTS
    assert [market.bars[i].open_price for i in (7, 8)] == [Decimal(106), Decimal(106)]
    assert [market.bars[i].close_price for i in (6, 7, 8, 9)] == [Decimal(106), Decimal(106), Decimal(106), Decimal(109)]
    flags = list(csv.DictReader((output / "BTCUSDT-flags.csv").open(encoding="utf-8")))
    assert [(row["open_time_utc"], row["gap"]) for row in flags] == [
        (str(_slots()[7]), "1"),
        (str(_slots()[8]), "1"),
    ]
    symbol = quality["symbols"]["BTCUSDT"]
    assert symbol["gap_bars"] == 2
    assert symbol["gap_ranges"] == [[_slots()[7].isoformat(), _slots()[8].isoformat()]]


def test_more_than_one_percent_missing_publishes_nothing(tmp_path: Path) -> None:
    allowed = _SLOTS // 100
    _prepare(tmp_path / "ok", _raw(tmp_path / "raw-ok", drop=tuple(range(1, 1 + allowed))))

    with pytest.raises(ValueError, match="insufficient data"):
        _prepare(tmp_path / "bad", _raw(tmp_path / "raw-bad", drop=tuple(range(1, 2 + allowed))))
    assert not (tmp_path / "bad" / "inputs").exists()


def test_a_bar_cut_short_is_an_ordinary_bar_and_is_recorded(tmp_path: Path) -> None:
    output, quality = _prepare(tmp_path, _raw(tmp_path / "raw", short={3: 1.0, 4: 120.0}))

    market = load_historical_market(output / "ETHUSDT.json")
    assert market.bars[3].close_price == Decimal(103)
    assert quality["symbols"]["ETHUSDT"]["gap_bars"] == 0
    assert quality["symbols"]["ETHUSDT"]["short_bars"] == [
        [_slots()[3].isoformat(), "1"],
        [_slots()[4].isoformat(), "120"],
    ]
    flags = list(csv.DictReader((output / "ETHUSDT-flags.csv").open(encoding="utf-8")))
    assert [(row["gap"], row["short_minutes"]) for row in flags] == [("0", "1"), ("0", "120")]


def test_days_without_a_usdt_price_count_it_as_one_dollar_and_are_listed(tmp_path: Path) -> None:
    output, quality = _prepare(tmp_path, _raw(tmp_path / "raw", usdt_days=2))

    market = load_historical_market(output / "BTCUSDT.json")
    assert market.bars[0].quote_cny_rate == Decimal("6.4")
    assert market.bars[-1].quote_cny_rate == Decimal("3.2")
    assert quality["usdt_usd_fallback_days"] == 61 - 2
    assert quality["usdt_usd_fallback_ranges"] == [["2023-11-01", "2023-12-29"]]


def test_the_held_out_year_is_out_of_reach(tmp_path: Path) -> None:
    raw = _raw(tmp_path / "raw")

    with pytest.raises(ValueError, match="held out"):
        prepare_development(raw, tmp_path / "inputs", start=_START, end=date(2024, 1, 2))


def test_the_series_must_begin_on_the_first_day(tmp_path: Path) -> None:
    with pytest.raises(ValueError, match="must begin"):
        _prepare(tmp_path, _raw(tmp_path / "raw", drop=tuple(range(6))))


def test_a_repeated_bar_is_refused(tmp_path: Path) -> None:
    raw = _raw(tmp_path / "raw", extra=[_row(_slots()[-1])])

    with pytest.raises(ValueError, match="repeated or unordered"):
        _prepare(tmp_path, raw)


def test_a_close_recorded_one_millisecond_late_is_a_full_bar() -> None:
    bar = parse_kline(_row(datetime(2023, 11, 1, tzinfo=UTC), minutes=240 + 1 / 60_000))

    assert bar.short_minutes is None


@pytest.mark.parametrize(
    "row",
    [
        _row(datetime(2023, 11, 1, 1, tzinfo=UTC)),
        _row(datetime(2023, 11, 1, tzinfo=UTC), minutes=241),
        _row(datetime(2023, 11, 1, tzinfo=UTC), minutes=0),
        _row(datetime(2023, 11, 1, tzinfo=UTC), close="2000"),
    ],
    ids=["off-grid open", "closes after its period", "no duration", "price outside range"],
)
def test_a_malformed_bar_is_refused(row: list[str]) -> None:
    with pytest.raises(ValueError):
        parse_kline(row)
