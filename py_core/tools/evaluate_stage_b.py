"""Run the stage B development gates on the prepared inputs and register every trial (preregistration §6-§8).

    python -B -m py_core.tools.evaluate_stage_b --input-dir <stage-b>/inputs --output-dir <stage-b>/results

All settings are the registered ones; there is no option to change them. The output directory must not exist, and the working
tree must be clean so that the recorded commit is the code that ran.
"""

from __future__ import annotations

import argparse
import csv
import json
import os
import subprocess
from datetime import UTC, datetime
from pathlib import Path
from typing import Any

from py_core.research.experiments import (
    CausalCheck,
    ExperimentRecord,
    ExperimentRegistry,
    ExperimentStatus,
    params_from_mapping,
)
from py_core.research.plan04_history import load_historical_market
from py_core.research.stage_b_evaluation import CANDIDATES
from py_core.research.stage_b_gates import (
    FAMILY_ID,
    Market,
    Settings,
    evaluate,
    neighbours,
    parameters,
)

SYMBOLS = ("BTCUSDT", "ETHUSDT")
COST_MODEL = "research_assumption: fee 10bp slippage 5bp per side, conversion 0.2%; stress 20bp and 15bp"


def load_market(input_dir: Path, symbol: str) -> Market:
    market = load_historical_market(input_dir / f"{symbol}.json")
    with (input_dir / f"{symbol}-flags.csv").open(encoding="utf-8", newline="") as handle:
        missing = {datetime.fromisoformat(row["open_time_utc"]) for row in csv.DictReader(handle) if row["gap"] == "1"}
    gaps = tuple(bar.open_time_utc in missing for bar in market.bars)
    if sum(gaps) != len(missing):
        raise ValueError(f"{symbol}: a flagged missing bar is not in the series")
    return Market(symbol, market.data_version, market.bars, gaps, market.execution)


def register(
    registry: ExperimentRegistry, markets: tuple[Market, ...], report: dict[str, Any], *, code_version: str, observed: datetime
) -> None:
    for market in markets:
        start = market.bars[0].open_time_utc
        end = datetime(2024, 1, 1, tzinfo=UTC)
        for candidate in CANDIDATES:
            result = report["results"][candidate.name][market.symbol]
            base_id = f"stageB-r1-{candidate.name}-{market.symbol}"
            trials: list[tuple[str, str | None, dict[str, float], int]] = [
                (base_id, None, parameters(candidate.strategy()), result["base"]["fills"])
            ]
            for (name, value, neighbour), outcome in zip(neighbours(candidate), result["neighbours"], strict=True):
                trials.append((f"{base_id}-{name}={value}", base_id, parameters(neighbour.strategy()), outcome["fills"]))
            for trial_id, parent, values, fills in trials:
                registry.register(ExperimentRecord(
                    trial_id=trial_id,
                    family_id=FAMILY_ID,
                    parent_trial_id=parent,
                    purpose="stage B development gates" if parent is None else "stage B G5 neighbour, not eligible for selection",
                    status=ExperimentStatus.COMPLETED if fills else ExperimentStatus.NO_TRADE,
                    parameters=params_from_mapping({**values, "symbol": market.symbol}),
                    data_version=market.data_version,
                    data_start_utc=start,
                    data_end_utc=end,
                    code_version=code_version,
                    cost_model=COST_MODEL,
                    eval_start_utc=start,
                    eval_end_utc=end,
                    random_seed=Settings().seed,
                    causal_check=CausalCheck.PREFIX_DIFFERENTIAL,
                    observed_at_utc=observed,
                    recorded_by="py_core.tools.evaluate_stage_b",
                    influenced_selection=True,
                ))


def run(input_dir: Path, output_dir: Path, *, settings: Settings, code_version: str) -> dict[str, Any]:
    if output_dir.exists():
        raise FileExistsError(f"output directory already exists: {output_dir}")
    markets = tuple(load_market(input_dir, symbol) for symbol in SYMBOLS)
    report = evaluate(markets, settings)
    observed = datetime.now(UTC)
    report["code_version"] = code_version
    report["observed_at_utc"] = observed.isoformat()
    output_dir.mkdir(parents=True)
    registry = ExperimentRegistry(output_dir / "experiments.jsonl")
    register(registry, markets, report, code_version=code_version, observed=observed)
    if len(registry.by_family(FAMILY_ID)) != report["n_trials"]:
        raise RuntimeError("the registered trials do not match the trial count used by G4")
    (output_dir / "report.json").write_text(json.dumps(report, indent=2) + "\n", encoding="utf-8")
    return report


def _committed_code_version() -> str:
    root = Path(__file__).resolve().parents[2]

    def git(*arguments: str) -> str:
        return subprocess.run(["git", "-C", str(root), *arguments], capture_output=True, text=True, check=True).stdout.strip()

    if git("status", "--porcelain", "--untracked-files=no", "--", "py_core", "docs"):
        raise ValueError("commit the code and notes before running the evaluation")
    return git("rev-parse", "HEAD")


def main() -> None:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--input-dir", type=Path, required=True)
    parser.add_argument("--output-dir", type=Path, required=True)
    args = parser.parse_args()
    try:
        settings = Settings(workers=max(1, (os.cpu_count() or 2) - 2))
        report = run(args.input_dir, args.output_dir, settings=settings, code_version=_committed_code_version())
    except (OSError, ValueError, KeyError, subprocess.CalledProcessError) as error:
        parser.error(str(error))
    print(json.dumps({key: report[key] for key in ("outcome", "candidate", "failed_gates")}, indent=2))


if __name__ == "__main__":
    main()
