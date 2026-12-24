"""
向量化 OHLCV 回测 — 本地 CLI 示例入口（P2-BT-01 / P2-STRAT-01）

独立脚本，不依赖 app/interfaces/cli/main.py。
所有输出均为回测估算值，不代表财务建议或交易授权。

用法（--signals 与 --strategy 二选一）：
    python -m research.backtests.cli run \\
        --ohlcv path/to/ohlcv.csv \\
        --signals path/to/signals.csv \\
        --initial-capital 100000 \\
        --fee-bps 10 \\
        --slippage-bps 5 \\
        --fee-source research_assumption

    python -m research.backtests.cli run \\
        --ohlcv path/to/ohlcv.csv \\
        --strategy py_core.strategies.sma_crossover:SmaCrossoverStrategy \\
        --strategy-params '{"fast_window": 5, "slow_window": 20}' \\
        --fee-source research_assumption

登记实验台账时 --fee-source 必填（account_measured / public_schedule / research_assumption），
缺省拒绝；不登记请加 --no-experiment-registry。

OHLCV CSV 格式（必须包含以下列，timestamp 为 UTC ISO 8601）：
    timestamp_utc,open,high,low,close,volume

Signals CSV 格式（仅需 timestamp_utc 与 signal 两列，signal 值 0 或 1）：
    timestamp_utc,signal
"""

from __future__ import annotations

import argparse
import csv
import hashlib
import importlib.util
import json
import shutil
import sys
import uuid
from datetime import UTC, datetime, timedelta
from decimal import Decimal, InvalidOperation
from pathlib import Path
from typing import Any

import pandas as pd

from py_core.backtests.annualization import (
    annualization_factor_for,
    timeframe_seconds,
)
from py_core.backtests.artifact_export import (
    _dumps,
    _dumps_line,
    _write_completion_marker,
    export_risk_aware_backtest_artifacts,
    serialize_causal_fields,
)
from py_core.backtests.models import BacktestConfig, BacktestResult
from py_core.backtests.risk_integration import run_risk_aware_backtest
from py_core.backtests.vectorized_engine import (
    _run_vectorized_backtest_on_df,
    records_to_dataframe,
    resolve_annualization_factor,
)
from py_core.manual_ohlcv import (
    CanonicalMarketSymbol,
    ManualMarket,
    NormalizedOhlcvRecord,
    OhlcvTimeframe,
)
from py_core.research.admission import evaluate_admission
from py_core.research.data_time import DataTimeInfo, TimeInfoQuality
from py_core.research.experiments import (
    BlindAccessKind,
    BlindSetAccess,
    BlindSetAccessLog,
    BlindSetStatus,
    CausalCheck,
    ExperimentRecord,
    ExperimentRegistry,
    ExperimentStatus,
    RegistryCorruptError,
    RegistryFormatError,
    is_admission_eligible,
    params_from_mapping,
    verify_blind_set_usage,
)
from py_core.research.market_filter import (
    AblationConfig,
    FilterObjective,
    MarketRegimeConfig,
    VolatilityTargetConfig,
    run_filter_ablation,
)
from py_core.research.paper_replay import (
    PaperBar,
    ShadowExecutionConfig,
    ShadowFillStatus,
    build_paper_bars_from_strategy,
    compare_shadow_vs_reference,
    run_paper_replay,
    verify_paper_restart_equivalence,
)
from py_core.research.parity_harness import PlannerConfig
from py_core.research.portfolio_report import (
    CandidateEvaluationConfig,
    candidate_from_paper_replay,
    evaluate_candidate_family,
    extract_period_returns,
    summarize_experiment_registry,
)
from py_core.risk.risk_config import RiskConfig
from py_core.strategies.base import (
    DEFAULT_CAUSAL_POINTS,
    CausalEvidence,
    LookaheadBiasError,
    checked_signals,
    load_strategy,
)

NON_AUTH_NOTICE = (
    "\n[NOTICE] All outputs are BACKTESTING ESTIMATES ONLY.\n"
    "NOT financial advice. NOT trading authorization.\n"
    "NOT dry-run readiness. NOT live readiness.\n"
)

DEFAULT_EXPERIMENT_REGISTRY = ".var/research/experiments.jsonl"


# 费率来源类别（研究执行计划 4.1/4.2）：回测登记必须说明手续费数字从哪来，
# 否则以后看不出一个结果用的是账户实测费率还是随手填的数字。
FEE_SOURCES = ("account_measured", "public_schedule", "research_assumption")


def fee_source_error(args: argparse.Namespace) -> str | None:
    """登记启用时必须给出 ``--fee-source``；缺省不静默填成“研究假设”，而是在回测之前拒绝。"""
    if getattr(args, "no_experiment_registry", False):
        return None
    if getattr(args, "fee_source", None) in FEE_SOURCES:
        return None
    return f"实验登记需要 --fee-source（{' / '.join(FEE_SOURCES)}）：必须说明手续费数字的来源；不登记请加 --no-experiment-registry"


def register_backtest_trial(
    args: argparse.Namespace,
    *,
    records: list[NormalizedOhlcvRecord],
    causal_evidence: CausalEvidence | None,
    strategy_params: dict[str, Any],
    run_id: str,
    blind_set_sha256: str | None = None,
) -> ExperimentRecord:
    """把一次回测运行登记进实验台账（任务 3.2：登记所有候选，含诊断性回测）。

    登记**发生在产物落盘之后**：产物已存在而登记失败是研究纪律事故，调用方必须
    把它当作失败 loudly 报告，不能静默吞掉（否则台账只剩获胜参数）。无训练的全
    样本回测如实登记为没有训练窗口的评估运行；``--strategy`` 路径因果检查是
    ``prefix_differential``，``--signals`` 路径如实登记 ``index_only``——后者登记
    合法但过不了准入必要条件（:func:`is_admission_eligible`）。

    Raises:
        RegistryFormatError: 记录不满足登记合同（含 trial_id 重复）。
        RegistryCorruptError: 台账文件损坏。
        OSError: 台账文件不可写。
    """
    if not records:
        raise ValueError("no OHLCV records to register")
    fee_source = getattr(args, "fee_source", None)
    if fee_source not in FEE_SOURCES:
        raise ValueError(f"--fee-source must be one of {FEE_SOURCES}, got {fee_source!r}")
    trial_id = getattr(args, "trial_id", None) or run_id
    family = getattr(args, "experiment_family", None)
    if not family:
        family = args.strategy.split(":", 1)[0].rsplit(".", 1)[-1] if args.strategy else "signals_csv"

    causal_check = CausalCheck.PREFIX_DIFFERENTIAL if causal_evidence is not None else CausalCheck.INDEX_ONLY

    fingerprint = ohlcv_fingerprint(Path(args.ohlcv), records)
    if fingerprint.get("kind") == "file_sha256":
        data_version = f"ohlcv_sha256:{fingerprint['sha256'][:16]}"
    else:
        data_version = "ohlcv_summary:" + json.dumps(fingerprint, sort_keys=True, ensure_ascii=False)

    strategy_fingerprint = strategy_source_fingerprint(args.strategy)
    if strategy_fingerprint is not None and strategy_fingerprint.get("source_available"):
        code_version = f"strategy_sha256:{strategy_fingerprint['sha256'][:16]}"
    elif args.strategy:
        code_version = f"strategy_spec:{args.strategy}"
    else:
        code_version = "signals_csv"

    parameters = dict(strategy_params)
    parameters.update(
        {
            "market": args.market,
            "symbol": args.symbol,
            "timeframe": args.timeframe,
            "initial_capital": args.initial_capital,
        }
    )
    blind_set_id = getattr(args, "blind_set_id", None)
    if blind_set_id and blind_set_sha256:
        parameters["blind_set_sha256"] = blind_set_sha256

    data_start = records[0].event_time_utc
    data_end = records[-1].event_time_utc
    record = ExperimentRecord(
        trial_id=trial_id,
        family_id=family,
        purpose=f"{args.command}: research backtest run (non-authorizing)",
        status=ExperimentStatus.COMPLETED,
        parameters=params_from_mapping(parameters),
        data_version=data_version,
        data_start_utc=data_start,
        data_end_utc=data_end,
        code_version=code_version,
        cost_model=f"fee_{args.fee_bps:g}bps_slippage_{args.slippage_bps:g}bps_source_{fee_source}",
        eval_start_utc=data_start,
        eval_end_utc=data_end,
        causal_check=causal_check,
        observed_at_utc=datetime.now(UTC),
        recorded_by="backtests.cli",
        blind_set_id=blind_set_id or None,
    )
    # 任务 3.2 的登记入口与 save_results 同一约定：自动创建 .var 下的目录。
    registry_path = Path(args.experiment_registry)
    registry_path.parent.mkdir(parents=True, exist_ok=True)
    registry = ExperimentRegistry(registry_path)
    registry.register(record)
    return record


def precheck_blind_set(args: argparse.Namespace) -> str:
    """独立保留数据（盲测库）访问纪律的**事前**检查（任务 3.2 / V-16）。

    ``--blind-set-id`` 给出时：manifest 文件的 sha256 固定这份冻结数据的身份；访问
    日志显示该集合已被研究读取污染（TAINTED）或已被别的 trial 的冻结评估用掉
    （SPENT）时，在回测与登记发生之前直接拒绝——台账里不留违约记录，评估不白跑。
    返回 manifest 的 ``sha256:<前16位>``（进因果证据与登记参数）。

    Raises:
        RegistryFormatError: 纪律拒绝（污染/复用/形状问题）。
        OSError: manifest 不可读或访问日志不可写。
        ValueError: 参数配对不完整。
    """
    blind_set_id = getattr(args, "blind_set_id", None)
    if not blind_set_id:
        raise ValueError("precheck_blind_set() requires --blind-set-id")
    if not getattr(args, "strategy", None):
        raise RegistryFormatError(
            f"blind set {blind_set_id!r} cannot be spent by a precomputed --signals run "
            "(causal_check=index_only): final-evaluation conclusions require --strategy "
            "(causal_check=prefix_differential, SAFE-05 / D1)"
        )
    manifest = getattr(args, "blind_set_manifest", None)
    if not manifest:
        raise ValueError("--blind-set-manifest is required with --blind-set-id: a blind set is pinned by its frozen content")
    digest = hashlib.sha256(Path(manifest).read_bytes()).hexdigest()
    blind_sha = f"sha256:{digest[:16]}"

    log_path = Path(args.blind_set_access_log)
    log_path.parent.mkdir(parents=True, exist_ok=True)
    access_log = BlindSetAccessLog(log_path)
    status = access_log.status_of(blind_set_id)
    if status is BlindSetStatus.TAINTED_BY_RESEARCH:
        raise RegistryFormatError(
            f"blind set {blind_set_id!r} was read for research purposes and is permanently tainted; "
            "it can no longer serve as independent holdout evidence (V-16)"
        )
    if status is BlindSetStatus.SPENT_BY_FINAL_EVALUATION:
        raise RegistryFormatError(
            f"blind set {blind_set_id!r} was already spent by a final evaluation; "
            "one holdout serves exactly one final evaluation"
        )
    return blind_sha


def record_blind_set_access(args: argparse.Namespace, *, trial_id: str) -> None:
    """登记一次 FINAL_EVALUATION 访问并跑 usage 双保险（在 trial 登记之后调用）。"""
    access_log = BlindSetAccessLog(Path(args.blind_set_access_log))
    access_log.record(
        BlindSetAccess(
            blind_set_id=args.blind_set_id,
            kind=BlindAccessKind.FINAL_EVALUATION,
            accessed_at_utc=datetime.now(UTC),
            recorded_by="backtests.cli",
            trial_id=trial_id,
        )
    )
    registry = ExperimentRegistry(Path(args.experiment_registry))
    violations = verify_blind_set_usage(registry, access_log)
    if violations:
        for violation in violations:
            print(
                f"[ERROR] blind-set usage violation: trial={violation.trial_id} "
                f"set={violation.blind_set_id} code={violation.code.value}",
                file=sys.stderr,
            )
        raise RegistryFormatError("the blind-set access log does not support this trial's claim")


def validate_run_id(run_id: str) -> None:
    """校验 run_id 可以安全拼进输出文件路径。

    Raises:
        ValueError: run_id 为空，或包含 "/"、"\\" 或 ".."。
    """
    if not run_id:
        raise ValueError("run_id 不能为空")
    if "/" in run_id or "\\" in run_id or ".." in run_id:
        raise ValueError(f"run_id 不能包含路径分隔符或 '..'，收到: {run_id!r}")


def _parse_strategy_params(raw: str | None) -> dict[str, Any]:
    """解析 --strategy-params 传入的 JSON 对象字符串。None/空字符串视为无参数。

    改用单个 JSON 对象而不是重复的 "key=value" 参数——后者对重复 key、空 key、科学计数、
    布尔值这些情况的类型推断没有明确定义，JSON 把类型解析完全交给 json.loads()，没有歧义。

    Raises:
        ValueError: 不是合法 JSON。
        TypeError: 合法 JSON 但顶层不是对象（dict）——这是类型检查失败，不是值检查失败，
            故用 TypeError 而非 ValueError（ruff TRY004）。
    """
    if not raw:
        return {}
    try:
        parsed = json.loads(raw)
    except json.JSONDecodeError as exc:
        raise ValueError(f"--strategy-params 不是合法的 JSON: {exc}") from exc
    if not isinstance(parsed, dict):
        raise TypeError(
            f"--strategy-params 必须是一个 JSON 对象（dict），收到: {type(parsed).__name__}"
        )
    return parsed


def ohlcv_fingerprint(ohlcv_path: Path, records: list[NormalizedOhlcvRecord]) -> dict[str, Any]:
    """OHLCV 数据的可复现性指纹。优先用源文件内容的 SHA-256；文件不存在时（理论上不会发生，
    调用方在这之前已经检查过路径存在）退化成"记录数 + 首尾时间戳"摘要。"""
    if ohlcv_path.exists():
        digest = hashlib.sha256(ohlcv_path.read_bytes()).hexdigest()
        return {"kind": "file_sha256", "path": str(ohlcv_path), "sha256": digest}
    first_ts = records[0].event_time_utc.isoformat() if records else None
    last_ts = records[-1].event_time_utc.isoformat() if records else None
    return {
        "kind": "record_summary",
        "record_count": len(records),
        "first_timestamp_utc": first_ts,
        "last_timestamp_utc": last_ts,
    }


def strategy_source_fingerprint(strategy_spec: str | None) -> dict[str, Any] | None:
    """尝试定位 strategy_spec 对应模块的磁盘文件并算 SHA-256。定位不到时返回一个明确标注
    "source_available": False 的字典，不是报错——不是每个可 import 的策略模块都保证有对应
    的 .py 文件路径。strategy_spec 为 None（走 --signals 路径）时直接返回 None。"""
    if strategy_spec is None:
        return None
    module_path = strategy_spec.split(":", 1)[0] if ":" in strategy_spec else strategy_spec
    try:
        spec = importlib.util.find_spec(module_path)
    except (ImportError, ValueError):
        spec = None
    if spec is None or spec.origin is None:
        return {"spec": strategy_spec, "source_available": False}
    source_path = Path(spec.origin)
    if not source_path.is_file():
        return {"spec": strategy_spec, "source_available": False}
    digest = hashlib.sha256(source_path.read_bytes()).hexdigest()
    return {
        "spec": strategy_spec,
        "source_available": True,
        "source_path": str(source_path),
        "sha256": digest,
    }


def _parse_timestamp_utc(s: str) -> datetime:
    """Parse ISO 8601 timestamp string, return UTC-aware datetime."""
    s = s.strip()
    # Try with offset
    for fmt in (
        "%Y-%m-%dT%H:%M:%S%z",
        "%Y-%m-%dT%H:%M:%S.%f%z",
        "%Y-%m-%d %H:%M:%S%z",
        "%Y-%m-%dT%H:%M:%SZ",
    ):
        try:
            return datetime.strptime(s, fmt).astimezone(UTC)
        except ValueError:
            continue
    # Try naive → assume UTC
    for fmt in (
        "%Y-%m-%dT%H:%M:%S",
        "%Y-%m-%dT%H:%M:%S.%f",
        "%Y-%m-%d %H:%M:%S",
        "%Y-%m-%d",
    ):
        try:
            return datetime.strptime(s, fmt).replace(tzinfo=UTC)
        except ValueError:
            continue
    raise ValueError(f"无法解析时间戳: {s!r}")


def load_ohlcv_csv(
    path: Path,
    *,
    market: str = "crypto_spot",
    symbol: str = "BTC/USDT",
    timeframe: str = "1d",
) -> list[NormalizedOhlcvRecord]:
    """从 CSV 文件加载 NormalizedOhlcvRecord 列表。

    CSV 必须包含以下列：timestamp_utc, open, high, low, close, volume
    """
    records: list[NormalizedOhlcvRecord] = []
    with path.open(newline="", encoding="utf-8") as f:
        reader = csv.DictReader(f)
        for row in reader:
            records.append(
                NormalizedOhlcvRecord(
                    market=ManualMarket(market),
                    symbol=CanonicalMarketSymbol(symbol),
                    timeframe=OhlcvTimeframe(timeframe),
                    event_time_utc=_parse_timestamp_utc(row["timestamp_utc"]),
                    open_price=Decimal(row["open"]),
                    high_price=Decimal(row["high"]),
                    low_price=Decimal(row["low"]),
                    close_price=Decimal(row["close"]),
                    volume=Decimal(row["volume"]),
                )
            )
    if not records:
        raise ValueError(f"OHLCV 文件无有效记录: {path}")
    return records


def load_signals_csv(
    path: Path,
    ohlcv_records: list[NormalizedOhlcvRecord],
) -> pd.Series[Any]:
    """从 CSV 文件加载 signal Series，索引为 UTC DatetimeIndex。

    CSV 必须包含以下列：timestamp_utc, signal
    """
    rows: list[dict[str, Any]] = []
    with path.open(newline="", encoding="utf-8") as f:
        reader = csv.DictReader(f)
        for row in reader:
            rows.append(
                {
                    "timestamp_utc": _parse_timestamp_utc(row["timestamp_utc"]),
                    "signal": float(row["signal"]),
                }
            )
    if not rows:
        raise ValueError(f"Signals 文件无有效记录: {path}")

    df_sig = pd.DataFrame(rows)
    df_sig = df_sig.set_index("timestamp_utc")
    df_sig.index = pd.DatetimeIndex(df_sig.index)
    signals: pd.Series[Any] = df_sig["signal"]
    return signals


def load_signals_from_strategy(
    strategy_spec: str,
    strategy_params: dict[str, Any],
    df: pd.DataFrame,
    *,
    allow_external: bool,
    causal_points: int = DEFAULT_CAUSAL_POINTS,
    blind_set_hash: str | None = None,
) -> tuple[pd.Series[Any], CausalEvidence]:
    """用策略框架在已经构建好的 df 上生成 signal Series，并先过因果门禁（SAFE-05）。

    df 由调用方构建一次并传入（不在这里再调用 records_to_dataframe()）——避免策略生成和
    回测执行各自独立构建一次同样的 DataFrame。``blind_set_hash`` 是本次评价所用独立保留
    数据的固定内容哈希（D1 预留槽位）：给出时原样写进因果证据，作为"这份评价用的是哪一
    份冻结盲测库"的机械线索；数据本体与访问纪律由调用方的访问日志承担。

    Raises:
        LookaheadBiasError: 前缀截断差分发现信号依赖了该 bar 之后才存在的数据。
    """
    strategy = load_strategy(strategy_spec, allow_external=allow_external, **strategy_params)
    return checked_signals(strategy, df, points=causal_points, blind_set_hash=blind_set_hash)


def save_results(
    result: BacktestResult,
    output_dir: Path,
    *,
    strategy_spec: str | None = None,
    strategy_params: dict[str, Any] | None = None,
    signals_path: str | None = None,
    ohlcv_fingerprint_info: dict[str, Any] | None = None,
    strategy_fingerprint_info: dict[str, Any] | None = None,
) -> None:
    """将回测结果序列化写入 output_dir，原子发布。

    先在 output_dir 的同级临时目录下把所有文件写完；全部成功后用
    output_dir.mkdir(exist_ok=False) 做一次真正原子的排他占位（不管 output_dir 是否已存在、
    是否为空，两个平台语义一致——之前用"检查已存在且非空，再 rename"的写法在 POSIX 上对一个
    已存在的空目录会被静默替换掉，跟 Windows 上 rename 对已存在空目录直接报错的行为不一致，
    是一个真实的 check-then-act 竞争窗口，不只是理论上的），再把临时目录里的文件逐个搬进去。
    中途失败/被杀不会在 output_dir 留下"写了一半"的残留；已存在的目标目录也不会被静默覆盖。

    Raises:
        FileExistsError: output_dir 已存在（不管是否为空）。
    """
    output_dir.parent.mkdir(parents=True, exist_ok=True)
    tmp_dir = output_dir.parent / f".tmp-{output_dir.name}-{uuid.uuid4().hex}"
    tmp_dir.mkdir(parents=True, exist_ok=False)

    try:
        # metrics.json
        metrics_dict: dict[str, Any] = {
            "output_label": result.output_label,
            "non_auth_assertion": result.non_auth_assertion,
            "total_return": result.metrics.total_return,
            "annualized_return": result.metrics.annualized_return,
            "annualized_volatility": result.metrics.annualized_volatility,
            "sharpe_ratio": result.metrics.sharpe_ratio,
            "max_drawdown": result.metrics.max_drawdown,
            "calmar_ratio": result.metrics.calmar_ratio,
            "win_rate": result.metrics.win_rate,
            "exposure": result.metrics.exposure,
            "turnover": result.metrics.turnover,
            "cost_impact_bps": result.metrics.cost_impact_bps,
            "cost_impact_total": result.metrics.cost_impact_total,
        }
        # AUDIT PYJSON-CLI-041: this used to be bare json.dumps(metrics_dict, indent=2) --
        # metrics.calmar_ratio (or, since the batch-4 metrics.py fixes, sharpe_ratio too) can
        # be float("inf")/float("-inf") whenever a strategy has no measured drawdown or zero
        # return variance, and json.dumps serializes that as the bare token `Infinity`/
        # `-Infinity`, which is not valid JSON (RFC 8259 has no such literal). That made
        # every artifact from such a run rejected by any strict parser while looking fine to
        # Python's own json.load. save_results() is reached from cmd_run(), a live CLI path,
        # so this was not a theoretical residue -- artifact_export.py already closed this
        # exact gap with _dumps()/_dumps_line() (which replace non-finite floats with `null`
        # and set allow_nan=False as a safety net); this function now reuses those same
        # helpers instead of a second, incomplete implementation of the same fix.
        (tmp_dir / "metrics.json").write_text(_dumps(metrics_dict), encoding="utf-8")

        # validation_report.json
        vr_dict: dict[str, Any] = {
            "timestamp_monotonic": result.validation_report.timestamp_monotonic,
            "no_nan_close": result.validation_report.no_nan_close,
            "no_future_shift_detected": result.validation_report.no_future_shift_detected,
            "bar_count": result.validation_report.bar_count,
            "is_valid": result.validation_report.is_valid,
            "issues": result.validation_report.issues,
            **serialize_causal_fields(result.validation_report),
        }
        (tmp_dir / "validation_report.json").write_text(_dumps(vr_dict), encoding="utf-8")

        # equity_curve.jsonl
        with (tmp_dir / "equity_curve.jsonl").open("w", encoding="utf-8") as f:
            for ts, eq in zip(result.timestamps, result.equity_curve, strict=True):
                f.write(_dumps_line({"timestamp_utc": ts.isoformat(), "equity": eq}) + "\n")

        # positions.jsonl
        with (tmp_dir / "positions.jsonl").open("w", encoding="utf-8") as f:
            for ts, pos in zip(result.timestamps, result.positions, strict=True):
                f.write(_dumps_line({"timestamp_utc": ts.isoformat(), "position": pos}) + "\n")

        # trades.jsonl
        with (tmp_dir / "trades.jsonl").open("w", encoding="utf-8") as f:
            for tr in result.fills_approx:
                f.write(
                    _dumps_line(
                        {
                            "bar_index": tr.bar_index,
                            "timestamp_utc": tr.timestamp_utc.isoformat(),
                            "direction": tr.direction,
                            "execution_price": tr.execution_price,
                            "position_before": tr.position_before,
                            "position_after": tr.position_after,
                            "position_change": tr.position_change,
                            "estimated_cost_rate": tr.estimated_cost_rate,
                            "note": tr.note,
                        }
                    )
                    + "\n"
                )

        # run_manifest.json — provenance for reproducibility/audit (P2-STRAT-01)
        manifest: dict[str, Any] = {
            "created_at": datetime.now(UTC).isoformat(),
            "output_label": result.output_label,
            "non_auth_assertion": result.non_auth_assertion,
            "strategy_spec": strategy_spec,
            "strategy_params": strategy_params,
            "signals_path": signals_path,
            "ohlcv_fingerprint": ohlcv_fingerprint_info,
            "strategy_fingerprint": strategy_fingerprint_info,
            "python_version": sys.version,
            "pandas_version": pd.__version__,
        }
        (tmp_dir / "run_manifest.json").write_text(_dumps(manifest), encoding="utf-8")
    except Exception:
        shutil.rmtree(tmp_dir, ignore_errors=True)
        raise

    try:
        output_dir.mkdir(parents=True, exist_ok=False)
    except FileExistsError:
        shutil.rmtree(tmp_dir, ignore_errors=True)
        raise FileExistsError(f"输出目录已存在，拒绝覆盖: {output_dir}") from None

    for produced in tmp_dir.iterdir():
        produced.rename(output_dir / produced.name)
    tmp_dir.rmdir()
    # Audit PY-PUB-014: same per-file rename loop as artifact_export.py, so the same
    # partially-published window. The marker is written last and is what
    # is_complete_run() checks.
    _write_completion_marker(output_dir)


def cmd_run_risk_aware(args: argparse.Namespace) -> int:
    """执行风险感知回测子命令（P2-RM-03）。"""
    print(NON_AUTH_NOTICE)
    print("[NOTICE] run-risk-aware — NON-AUTHORIZING RESEARCH USE ONLY\n")

    ohlcv_path = Path(args.ohlcv).resolve()
    if not ohlcv_path.exists():
        print(f"[ERROR] OHLCV 文件不存在: {ohlcv_path}", file=sys.stderr)
        return 1

    if bool(args.strategy) == bool(args.signals):
        print("[ERROR] 必须且只能提供 --strategy 或 --signals 之一", file=sys.stderr)
        return 1

    fee_error = fee_source_error(args)
    if fee_error is not None:
        print(f"[ERROR] {fee_error}", file=sys.stderr)
        return 1

    # 独立保留数据（盲测库）纪律的事前检查：与 run 子命令同一合同。
    blind_hash: str | None = None
    if getattr(args, "blind_set_id", None):
        try:
            blind_hash = precheck_blind_set(args)
        except (RegistryFormatError, OSError, ValueError) as exc:
            print(f"[ERROR] 盲测库访问纪律拒绝: {exc}", file=sys.stderr)
            return 1

    print(f"[INFO] 加载 OHLCV: {ohlcv_path}")
    records = load_ohlcv_csv(
        ohlcv_path,
        market=args.market,
        symbol=args.symbol,
        timeframe=args.timeframe,
    )
    print(f"[INFO] 已加载 {len(records)} 条 OHLCV 记录")

    strategy_params: dict[str, Any] = {}
    signals_path_str: str | None = None
    causal_evidence: CausalEvidence | None = None
    if args.strategy:
        strategy_params = _parse_strategy_params(args.strategy_params)
        df = records_to_dataframe(records)
        try:
            signals, causal_evidence = load_signals_from_strategy(
                args.strategy,
                strategy_params,
                df,
                allow_external=args.allow_external_strategy,
                causal_points=getattr(args, "causal_points", DEFAULT_CAUSAL_POINTS),
                blind_set_hash=blind_hash,
            )
        except LookaheadBiasError as exc:
            print(f"[ERROR] 因果核验失败: {exc}", file=sys.stderr)
            return 1
        print(f"[INFO] 使用策略生成 Signals: {args.strategy}")
        print(
            "[INFO] causal_check: prefix_differential"
            f"（采样 {causal_evidence.points_compared} 个 bar，数据摘要 {causal_evidence.data_digest}）"
        )
    else:
        signals_path = Path(args.signals).resolve()
        if not signals_path.exists():
            print(f"[ERROR] Signals 文件不存在: {signals_path}", file=sys.stderr)
            return 1
        signals_path_str = str(signals_path)
        print(f"[INFO] 加载 Signals: {signals_path}")
        signals = load_signals_csv(signals_path, records)
        print(f"[INFO] 已加载 {len(signals)} 条 Signal")
        print("[WARN] 预计算 Signals 只做索引/时间戳检查（causal_check=index_only），不构成因果核验通过")

    config = BacktestConfig(
        initial_capital=args.initial_capital,
        fee_bps=args.fee_bps,
        slippage_bps=args.slippage_bps,
    )

    risk_config = RiskConfig(
        risk_fraction=Decimal(str(args.risk_fraction)),
        max_position_fraction=Decimal(str(args.max_position_fraction)),
        max_notional=Decimal(str(args.max_notional)),
        max_risk_per_trade=Decimal(str(args.max_risk_per_trade)),
    )

    stop_distance_fraction: Decimal | None = None
    if args.stop_distance_fraction is not None:
        stop_distance_fraction = Decimal(str(args.stop_distance_fraction))
        # Audit PY-RISK-005: the old --stop-distance flag was documented in price
        # units, so an existing invocation would pass something like 500 here. Reject
        # it loudly rather than silently sizing the position ~1000x differently --
        # the whole point of the rename is that the wrong unit can no longer pass
        # through unnoticed.
        if not (Decimal(0) < stop_distance_fraction <= Decimal(1)):
            print(
                f"[ERROR] --stop-distance-fraction 必须在 (0, 1] 区间内，"
                f"当前值 {stop_distance_fraction}。它是价格的比例（0.02 = 2%），"
                f"不是绝对报价金额。",
                file=sys.stderr,
            )
            return 2

    print("[INFO] 运行风险感知回测...")
    result = run_risk_aware_backtest(
        config, records, signals, risk_config, stop_distance_fraction, causal_evidence=causal_evidence
    )

    # 输出绩效摘要
    bm = result.base_result.metrics
    rm = result.risk_metrics
    from py_core.risk.risk_decision_artifact import RiskDecisionStatus

    decision_counts = {
        str(RiskDecisionStatus.ACCEPTED): sum(
            1 for d in result.risk_decisions if d.status == RiskDecisionStatus.ACCEPTED
        ),
        str(RiskDecisionStatus.CAPPED): sum(
            1 for d in result.risk_decisions if d.status == RiskDecisionStatus.CAPPED
        ),
        str(RiskDecisionStatus.REJECTED): sum(
            1 for d in result.risk_decisions if d.status == RiskDecisionStatus.REJECTED
        ),
    }

    print("\n===== 风险感知回测绩效摘要 =====")
    print(f"  output_label         : {result.output_label}")
    print(f"  non_authorizing      : {result.non_authorizing}")
    print(f"  bar_count            : {result.base_result.validation_report.bar_count}")
    print("  --- 基础回测 ---")
    print(f"  base total_return    : {bm.total_return:.4%}")
    print(f"  base sharpe_ratio    : {bm.sharpe_ratio:.4f}")
    print(f"  base max_drawdown    : {bm.max_drawdown:.4%}")
    print("  --- 风险调整 ---")
    print(f"  risk total_return    : {rm.total_return:.4%}")
    print(f"  risk sharpe_ratio    : {rm.sharpe_ratio:.4f}")
    print(f"  risk max_drawdown    : {rm.max_drawdown:.4%}")
    print("  --- 决策统计 ---")
    for status, count in decision_counts.items():
        print(f"  {status:10s}          : {count}")
    print("================================")

    # 导出 artifacts
    run_id = getattr(args, "run_id", None) or uuid.uuid4().hex[:8]
    validate_run_id(run_id)
    output_root = Path(getattr(args, "output", ".var/risk-aware-backtests"))
    run_dir = export_risk_aware_backtest_artifacts(
        run_id=run_id,
        result=result,
        config=config,
        risk_config=risk_config,
        output_dir=output_root,
        stop_distance_fraction=stop_distance_fraction,
        ohlcv_path=str(ohlcv_path),
        signals_path=signals_path_str or "",
        strategy_spec=args.strategy,
        strategy_params=strategy_params if args.strategy else None,
        ohlcv_fingerprint_info=ohlcv_fingerprint(ohlcv_path, records),
        strategy_fingerprint_info=strategy_source_fingerprint(args.strategy),
    )
    print(f"\n[INFO] Artifacts 已保存至: {run_dir}")

    # 实验登记（任务 3.2）：与 run 子命令同一合同，失败 loudly 报告。
    if not getattr(args, "no_experiment_registry", False):
        try:
            record = register_backtest_trial(
                args,
                records=records,
                causal_evidence=causal_evidence,
                strategy_params=strategy_params,
                run_id=run_id,
                blind_set_sha256=blind_hash,
            )
            if getattr(args, "blind_set_id", None):
                record_blind_set_access(args, trial_id=record.trial_id)
                print(f"[INFO] blind set {args.blind_set_id}: final-evaluation access recorded and verified")
        except (RegistryFormatError, RegistryCorruptError, OSError, ValueError) as exc:
            print(f"[ERROR] 实验登记失败: {exc}", file=sys.stderr)
            return 1
        eligible = is_admission_eligible(record)
        print(
            f"[INFO] experiment registry: trial_id={record.trial_id} family={record.family_id} "
            f"causal_check={record.causal_check.value} admission_eligible={eligible}"
        )
        if not eligible:
            print("[WARN] run registered but NOT admission-eligible: it must not carry final-evaluation conclusions")

    print(NON_AUTH_NOTICE)
    return 0


def cmd_run(args: argparse.Namespace) -> int:
    """执行回测子命令。"""
    print(NON_AUTH_NOTICE)

    ohlcv_path = Path(args.ohlcv).resolve()
    if not ohlcv_path.exists():
        print(f"[ERROR] OHLCV 文件不存在: {ohlcv_path}", file=sys.stderr)
        return 1

    if bool(args.strategy) == bool(args.signals):
        print("[ERROR] 必须且只能提供 --strategy 或 --signals 之一", file=sys.stderr)
        return 1

    fee_error = fee_source_error(args)
    if fee_error is not None:
        print(f"[ERROR] {fee_error}", file=sys.stderr)
        return 1

    # 独立保留数据（盲测库）纪律的事前检查：污染或已用掉的集合在回测发生之前拒绝。
    blind_hash: str | None = None
    if getattr(args, "blind_set_id", None):
        try:
            blind_hash = precheck_blind_set(args)
        except (RegistryFormatError, OSError, ValueError) as exc:
            print(f"[ERROR] 盲测库访问纪律拒绝: {exc}", file=sys.stderr)
            return 1

    print(f"[INFO] 加载 OHLCV: {ohlcv_path}")
    records = load_ohlcv_csv(
        ohlcv_path,
        market=args.market,
        symbol=args.symbol,
        timeframe=args.timeframe,
    )
    print(f"[INFO] 已加载 {len(records)} 条 OHLCV 记录")

    # 只构建一次 df——策略生成信号和回测执行都用这同一份，不重复调用
    # records_to_dataframe()。
    df = records_to_dataframe(records)

    strategy_params: dict[str, Any] = {}
    signals_path_str: str | None = None
    causal_evidence: CausalEvidence | None = None
    if args.strategy:
        strategy_params = _parse_strategy_params(args.strategy_params)
        try:
            signals, causal_evidence = load_signals_from_strategy(
                args.strategy,
                strategy_params,
                df,
                allow_external=args.allow_external_strategy,
                causal_points=getattr(args, "causal_points", DEFAULT_CAUSAL_POINTS),
                blind_set_hash=blind_hash,
            )
        except LookaheadBiasError as exc:
            print(f"[ERROR] 因果核验失败: {exc}", file=sys.stderr)
            return 1
        print(f"[INFO] 使用策略生成 Signals: {args.strategy}")
        print(
            "[INFO] causal_check: prefix_differential"
            f"（采样 {causal_evidence.points_compared} 个 bar，数据摘要 {causal_evidence.data_digest}）"
        )
    else:
        signals_path = Path(args.signals).resolve()
        if not signals_path.exists():
            print(f"[ERROR] Signals 文件不存在: {signals_path}", file=sys.stderr)
            return 1
        signals_path_str = str(signals_path)
        print(f"[INFO] 加载 Signals: {signals_path}")
        signals = load_signals_csv(signals_path, records)
        print(f"[INFO] 已加载 {len(signals)} 条 Signal")
        print("[WARN] 预计算 Signals 只做索引/时间戳检查（causal_check=index_only），不构成因果核验通过")

    config = BacktestConfig(
        initial_capital=args.initial_capital,
        fee_bps=args.fee_bps,
        slippage_bps=args.slippage_bps,
        risk_free_rate=args.risk_free_rate,
        annualization_factor=args.annualization_factor,
    )

    annualization_factor = resolve_annualization_factor(config, records)
    if args.annualization_factor is None:
        print(
            f"[INFO] 年化因子自动推导: {annualization_factor:g}"
            f"（market={args.market}, timeframe={args.timeframe}）"
        )
    else:
        print(f"[INFO] 年化因子（显式指定）: {annualization_factor:g}")

    print("[INFO] 运行回测...")
    result = _run_vectorized_backtest_on_df(
        config, df, signals, annualization_factor=annualization_factor, causal_evidence=causal_evidence
    )

    # 输出绩效摘要
    m = result.metrics
    print("\n===== 回测绩效摘要 =====")
    print(f"  output_label         : {result.output_label}")
    print(f"  bar_count            : {result.validation_report.bar_count}")
    print(f"  total_return         : {m.total_return:.4%}")
    print(f"  annualized_return    : {m.annualized_return:.4%}")
    print(f"  annualized_volatility: {m.annualized_volatility:.4%}")
    print(f"  sharpe_ratio         : {m.sharpe_ratio:.4f}")
    print(f"  max_drawdown         : {m.max_drawdown:.4%}")
    print(f"  calmar_ratio         : {m.calmar_ratio:.4f}")
    print(f"  win_rate             : {m.win_rate:.4%}")
    print(f"  exposure             : {m.exposure:.4%}")
    print(f"  turnover             : {m.turnover:.4f}")
    print(f"  cost_impact_bps      : {m.cost_impact_bps:.4f}")
    print(f"  cost_impact_total    : {m.cost_impact_total:.2f}")
    print(f"  fills_approx count   : {len(result.fills_approx)}")
    print("========================")

    # 保存结果
    run_id = getattr(args, "run_id", None) or uuid.uuid4().hex[:8]
    validate_run_id(run_id)
    output_dir = Path(".var") / "backtests" / run_id
    save_results(
        result,
        output_dir,
        strategy_spec=args.strategy,
        strategy_params=strategy_params if args.strategy else None,
        signals_path=signals_path_str,
        ohlcv_fingerprint_info=ohlcv_fingerprint(ohlcv_path, records),
        strategy_fingerprint_info=strategy_source_fingerprint(args.strategy),
    )
    print(f"\n[INFO] 结果已保存至: {output_dir.resolve()}")

    # 实验登记（任务 3.2）：登记所有候选，发生在产物落盘之后；失败 loudly 报告。
    if not getattr(args, "no_experiment_registry", False):
        try:
            record = register_backtest_trial(
                args,
                records=records,
                causal_evidence=causal_evidence,
                strategy_params=strategy_params,
                run_id=run_id,
                blind_set_sha256=blind_hash,
            )
            if getattr(args, "blind_set_id", None):
                record_blind_set_access(args, trial_id=record.trial_id)
                print(f"[INFO] blind set {args.blind_set_id}: final-evaluation access recorded and verified")
        except (RegistryFormatError, RegistryCorruptError, OSError, ValueError) as exc:
            print(f"[ERROR] 实验登记失败: {exc}", file=sys.stderr)
            return 1
        eligible = is_admission_eligible(record)
        print(
            f"[INFO] experiment registry: trial_id={record.trial_id} family={record.family_id} "
            f"causal_check={record.causal_check.value} admission_eligible={eligible}"
        )
        if not eligible:
            print("[WARN] run registered but NOT admission-eligible: it must not carry final-evaluation conclusions")

    print(NON_AUTH_NOTICE)
    return 0


def cmd_check_admission(args: argparse.Namespace) -> int:
    """裁定实验台账中的指定 trial 是否通过 SAFE-05 / D1 策略回测准入门禁。"""
    registry_path = Path(args.experiment_registry)
    if not registry_path.exists():
        print(f"[ERROR] 实验台账文件不存在: {registry_path}", file=sys.stderr)
        return 1

    try:
        registry = ExperimentRegistry(registry_path)
        access_log = BlindSetAccessLog(Path(args.blind_set_access_log))
    except (RegistryCorruptError, OSError) as exc:
        print(f"[ERROR] 读取台账或盲测库访问日志失败: {exc}", file=sys.stderr)
        return 1

    decision = evaluate_admission(
        registry,
        args.trial_id,
        access_log=access_log,
        require_blind_set=not args.allow_without_blind_set,
    )

    if args.json:
        print(json.dumps(decision.to_dict(), ensure_ascii=False, indent=2))
    else:
        verdict = "ADMITTED" if decision.admitted else "DENIED"
        causal_text = decision.causal_check.value if decision.causal_check is not None else "none"
        print(
            f"[ADMISSION] verdict={verdict} trial_id={decision.trial_id} "
            f"causal_check={causal_text} blind_set_id={decision.blind_set_id or 'none'}"
        )
        for issue in decision.reasons:
            print(f"  - [{issue.code.value}] {issue.message}")
        print(f"[BOUNDARY] {decision.coverage_boundary}")

    return 0 if decision.admitted else 1


def _resolve_assets(
    symbol: str,
    base_override: str | None,
    quote_override: str | None,
) -> tuple[str, str]:
    if base_override is not None and quote_override is not None:
        return base_override, quote_override
    if "/" in symbol:
        parts = symbol.split("/", 1)
        default_base, default_quote = parts[0].strip(), parts[1].strip()
    else:
        default_base, default_quote = "BTC", "USDT"
    return (
        base_override if base_override is not None else default_base,
        quote_override if quote_override is not None else default_quote,
    )


def _format_decimal_opt(value: Decimal | None) -> str | None:
    return None if value is None else str(value)


def cmd_paper_replay(args: argparse.Namespace) -> int:
    """运行 PLAN-10 离线纸面影子回放与观测对比（无网络、无实盘授权）。"""
    ohlcv_path = Path(args.ohlcv).resolve()
    if not ohlcv_path.exists():
        print(f"[ERROR] OHLCV 文件不存在: {ohlcv_path}", file=sys.stderr)
        return 1

    try:
        initial_quote_deposit = Decimal(args.initial_quote_deposit)
        fx_quote_to_cny = Decimal(args.fx_quote_to_cny)
        slippage_bps = Decimal(args.slippage_bps)
        fee_bps = Decimal(args.fee_bps)
        fill_ratio = Decimal(args.fill_ratio)
        min_notional_quote = Decimal(args.min_notional_quote)
        strategy_params = _parse_strategy_params(args.strategy_params)
        timeframe = OhlcvTimeframe(args.timeframe)
        quality = TimeInfoQuality(args.time_quality)
        base_asset, quote_asset = _resolve_assets(
            args.symbol, args.base_asset, args.quote_asset
        )
        run_id = args.run_id or uuid.uuid4().hex[:8]
        validate_run_id(run_id)
        records = load_ohlcv_csv(
            ohlcv_path,
            market=args.market,
            symbol=args.symbol,
            timeframe=args.timeframe,
        )
        df = records_to_dataframe(records)
        strategy = load_strategy(
            args.strategy,
            allow_external=args.allow_external_strategy,
            **strategy_params,
        )
        config = ShadowExecutionConfig(
            symbol=args.symbol,
            base_asset=base_asset,
            quote_asset=quote_asset,
            qty_scale=args.qty_scale,
            price_scale=args.price_scale,
            planner_config=PlannerConfig(
                target_qty_ticks=args.target_qty_ticks,
                min_qty_ticks=args.min_qty_ticks,
                step_size_ticks=args.step_size_ticks,
                max_qty_ticks=args.max_qty_ticks,
                base_reserve_ticks=0,
                cooldown_bars=args.cooldown_bars,
            ),
            slippage_bps=slippage_bps,
            fee_bps=fee_bps,
            fill_ratio=fill_ratio,
            min_notional_quote=min_notional_quote,
            require_receipt=args.require_receipt,
            timeframe=timeframe,
        )
        bars = build_paper_bars_from_strategy(
            df,
            strategy,
            timeframe=timeframe,
            source_id=args.source_id,
            quality=quality,
            fx_quote_to_cny=fx_quote_to_cny,
        )
        result = run_paper_replay(
            bars,
            config,
            initial_quote_deposit=initial_quote_deposit,
            initial_fx_quote_to_cny=fx_quote_to_cny,
        )
        drift = None
        if args.compare_zero_cost_reference:
            ref_cfg = ShadowExecutionConfig(
                symbol=config.symbol,
                base_asset=config.base_asset,
                quote_asset=config.quote_asset,
                qty_scale=config.qty_scale,
                price_scale=config.price_scale,
                planner_config=config.planner_config,
                slippage_bps=Decimal(0),
                fee_bps=Decimal(0),
                fill_ratio=Decimal(1),
                min_notional_quote=config.min_notional_quote,
                require_receipt=config.require_receipt,
                timeframe=config.timeframe,
            )
            ref_result = run_paper_replay(
                bars,
                ref_cfg,
                initial_quote_deposit=initial_quote_deposit,
                initial_fx_quote_to_cny=fx_quote_to_cny,
            )
            drift = compare_shadow_vs_reference(result, ref_result)

        restart_equivalent: bool | None = None
        if args.verify_restart_split is not None:
            restart_equivalent = verify_paper_restart_equivalence(
                bars,
                args.verify_restart_split,
                config,
                initial_quote_deposit=initial_quote_deposit,
                initial_fx_quote_to_cny=fx_quote_to_cny,
            )
            if not restart_equivalent:
                print("[ERROR] 断点续跑一致性验证未通过", file=sys.stderr)
                return 1
    except (
        InvalidOperation,
        LookaheadBiasError,
        PermissionError,
        ValueError,
        TypeError,
        ImportError,
        AttributeError,
        OSError,
    ) as exc:
        print(f"[ERROR] paper-replay 执行失败: {exc}", file=sys.stderr)
        return 1

    obs = result.observations
    summary: dict[str, Any] = {
        "non_authorizing": True,
        "run_id": run_id,
        "symbol": args.symbol,
        "base_asset": base_asset,
        "quote_asset": quote_asset,
        "timeframe": args.timeframe,
        "strategy": args.strategy,
        "bar_count": len(obs),
        "filled_count": sum(1 for o in obs if o.fill.status is ShadowFillStatus.FILLED),
        "partially_filled_count": sum(
            1 for o in obs if o.fill.status is ShadowFillStatus.PARTIALLY_FILLED
        ),
        "rejected_data_time_count": sum(
            1 for o in obs if o.fill.status is ShadowFillStatus.REJECTED_DATA_TIME
        ),
        "rejected_safety_gate_count": sum(
            1 for o in obs if o.fill.status is ShadowFillStatus.REJECTED_SAFETY_GATE
        ),
        "infeasible_capital_count": sum(
            1 for o in obs if o.fill.status is ShadowFillStatus.INFEASIBLE_CAPITAL
        ),
        "final_balances": {k: str(v) for k, v in sorted(result.final_balances.items())},
        "final_nav": _format_decimal_opt(result.final_nav),
        "final_drawdown": _format_decimal_opt(result.final_drawdown),
        "cny_summary": {k: _format_decimal_opt(v) for k, v in result.cny_summary.items()},
        "notification_count": len(result.notifications),
        "grid_gap_count": len(result.grid_report.gaps) if result.grid_report is not None else 0,
        "data_fingerprint": ohlcv_fingerprint(ohlcv_path, records),
        "strategy_fingerprint": strategy_source_fingerprint(args.strategy),
    }
    if drift is not None:
        summary["drift_report"] = {
            "total_bars": drift.total_bars,
            "diverged_step_count": len(drift.diverged_steps),
            "shadow_total_fee_quote": str(drift.shadow_total_fee_quote),
            "reference_total_fee_quote": str(drift.reference_total_fee_quote),
            "shadow_total_slippage_quote": str(drift.shadow_total_slippage_quote),
            "reference_total_slippage_quote": str(drift.reference_total_slippage_quote),
            "final_valuation_diff_quote": str(drift.final_valuation_diff_quote),
            "all_in_pnl_diff_cny": _format_decimal_opt(drift.all_in_pnl_diff_cny),
        }
    if restart_equivalent is not None:
        summary["restart_equivalent"] = restart_equivalent

    if args.output_dir is not None:
        out_dir = Path(args.output_dir)
        out_dir.mkdir(parents=True, exist_ok=True)
        obs_path = out_dir / f"{run_id}_observations.jsonl"
        summary_path = out_dir / f"{run_id}_summary.json"
        written_rows = result.export_jsonl(obs_path)
        summary["artifacts"] = {
            "observations_jsonl": str(obs_path),
            "observations_rows": written_rows,
            "summary_json": str(summary_path),
        }
        summary_path.write_text(_dumps(summary), encoding="utf-8")

    if args.json:
        print(_dumps(summary))
    else:
        print("\n===== 纸面影子回放摘要 (PLAN-10) =====")
        print(f"  run_id                 : {run_id}")
        print(f"  symbol / timeframe     : {args.symbol} / {args.timeframe}")
        print(f"  bar_count              : {summary['bar_count']}")
        print(f"  filled / partial       : {summary['filled_count']} / {summary['partially_filled_count']}")
        print(f"  rejected (time / safe) : {summary['rejected_data_time_count']} / {summary['rejected_safety_gate_count']}")
        print(f"  final_nav              : {summary['final_nav']}")
        print(f"  final_drawdown         : {summary['final_drawdown']}")
        print(f"  all_in_pnl_cny         : {summary['cny_summary'].get('all_in_pnl_cny')}")
        print("=======================================")
        print(NON_AUTH_NOTICE)
    return 0


def cmd_experiment_report(args: argparse.Namespace) -> int:
    """汇总实验台账准入状态与分布，支持导出 JSON 与 Markdown 报告。"""
    registry_path = Path(args.experiment_registry)
    if not registry_path.exists():
        print(f"[ERROR] 实验台账文件不存在: {registry_path}", file=sys.stderr)
        return 1

    try:
        registry = ExperimentRegistry(registry_path)
        access_log = BlindSetAccessLog(Path(args.blind_set_access_log))
    except (RegistryCorruptError, OSError) as exc:
        print(f"[ERROR] 读取台账或盲测库访问日志失败: {exc}", file=sys.stderr)
        return 1

    report = summarize_experiment_registry(
        registry,
        access_log=access_log,
        require_blind_set=not args.allow_without_blind_set,
    )
    if args.output_json is not None:
        report.export_json(Path(args.output_json))
    if args.output_markdown is not None:
        report.export_markdown(Path(args.output_markdown))

    if args.json:
        print(_dumps(report.to_dict()))
    else:
        print(report.to_markdown())
        print(NON_AUTH_NOTICE)
    return 0


def _parse_candidate_spec(raw: str) -> tuple[str, str, dict[str, Any], str | None]:
    """解析 --candidate 参数：JSON 对象或 'name=module:ClassName' 简写。"""
    text = raw.strip()
    if not text:
        raise ValueError("--candidate must not be empty.")
    if text.startswith("{"):
        parsed = json.loads(text)
        if not isinstance(parsed, dict):
            raise TypeError("--candidate JSON must be an object.")
        name = parsed.get("name")
        strategy = parsed.get("strategy")
        params = parsed.get("params", {})
        trial_id = parsed.get("trial_id")
        if not isinstance(name, str) or not name.strip():
            raise ValueError("--candidate JSON requires non-empty string 'name'.")
        if not isinstance(strategy, str) or ":" not in strategy.strip():
            raise ValueError(
                "--candidate JSON requires 'strategy' in 'module:ClassName' format."
            )
        if not isinstance(params, dict):
            raise TypeError("--candidate JSON 'params' must be an object.")
        if trial_id is not None and (
            not isinstance(trial_id, str) or not trial_id.strip()
        ):
            raise ValueError(
                "--candidate JSON 'trial_id' must be a non-empty string or null."
            )
        return (
            name.strip(),
            strategy.strip(),
            params,
            trial_id.strip() if trial_id is not None else None,
        )

    if "=" not in text:
        raise ValueError(
            f"--candidate must be JSON or 'name=module:ClassName', got {raw!r}."
        )
    name_part, strategy_part = text.split("=", 1)
    name = name_part.strip()
    strategy = strategy_part.strip()
    if not name or ":" not in strategy:
        raise ValueError(
            f"--candidate shorthand must be 'name=module:ClassName', got {raw!r}."
        )
    return name, strategy, {}, None


def _build_benchmark_paper_bars(
    ohlcv: pd.DataFrame,
    *,
    timeframe: OhlcvTimeframe,
    source_id: str,
    quality: TimeInfoQuality,
    fx_quote_to_cny: Decimal,
    target_signal: float,
    availability_basis: str | None = None,
    receipt_delay: timedelta = timedelta(seconds=1),
) -> tuple[PaperBar, ...]:
    """为基准（cash_flat=0.0 / buy_hold=1.0）构造与策略同时间语义的 PaperBar 序列。"""
    if not isinstance(ohlcv.index, pd.DatetimeIndex) or ohlcv.empty:
        raise ValueError("ohlcv must have a non-empty DatetimeIndex.")
    if receipt_delay < timedelta(0):
        raise ValueError("receipt_delay must be non-negative.")

    bar_span = timedelta(seconds=timeframe_seconds(timeframe))
    bars: list[PaperBar] = []
    for idx, ts_raw in enumerate(ohlcv.index):
        event_ts = ts_raw.to_pydatetime()
        if event_ts.tzinfo is None:
            event_ts = event_ts.replace(tzinfo=UTC)
        else:
            event_ts = event_ts.astimezone(UTC)
        period_end = event_ts + bar_span
        available_at = period_end if quality is not TimeInfoQuality.UNKNOWN else None
        received_at = (
            (period_end + receipt_delay)
            if quality is TimeInfoQuality.OBSERVED
            else None
        )
        decision_at = period_end + receipt_delay
        basis = (
            "close_plus_span"
            if (quality is TimeInfoQuality.MODELED and availability_basis is None)
            else availability_basis
        )
        time_info = DataTimeInfo(
            event_time_utc=event_ts,
            available_at_utc=available_at,
            received_at_utc=received_at,
            revision_id=0,
            source_id=source_id,
            quality=quality,
            availability_basis=basis,
        )
        row = ohlcv.iloc[idx]
        bars.append(
            PaperBar(
                bar_index=idx,
                event_time_utc=event_ts,
                period_end_utc=period_end,
                decision_time_utc=decision_at,
                time_info=time_info,
                open_price=Decimal(str(row["open"])),
                high_price=Decimal(str(row["high"])),
                low_price=Decimal(str(row["low"])),
                close_price=Decimal(str(row["close"])),
                volume=Decimal(str(row["volume"])),
                fx_quote_to_cny=fx_quote_to_cny,
                target_signal=target_signal,
                warmup_complete=True,
            )
        )
    return tuple(bars)


def cmd_portfolio_eval(args: argparse.Namespace) -> int:
    """运行多候选离线纸面回放并输出联合配对评估与 §12.3 裁定报告。"""
    ohlcv_path = Path(args.ohlcv).resolve()
    if not ohlcv_path.exists():
        print(f"[ERROR] OHLCV 文件不存在: {ohlcv_path}", file=sys.stderr)
        return 1

    registry: ExperimentRegistry | None = None
    access_log: BlindSetAccessLog | None = None
    if args.require_admission and args.experiment_registry is None:
        print(
            "[ERROR] 启用 --require-admission 时必须提供 --experiment-registry",
            file=sys.stderr,
        )
        return 1
    if args.experiment_registry is not None:
        registry_path = Path(args.experiment_registry)
        if not registry_path.exists():
            print(f"[ERROR] 实验台账文件不存在: {registry_path}", file=sys.stderr)
            return 1
        try:
            registry = ExperimentRegistry(registry_path)
            access_log = BlindSetAccessLog(Path(args.blind_set_access_log))
        except (RegistryCorruptError, OSError) as exc:
            print(f"[ERROR] 读取台账或盲测库访问日志失败: {exc}", file=sys.stderr)
            return 1

    try:
        candidate_specs = [_parse_candidate_spec(raw) for raw in args.candidate]
        initial_quote_deposit = Decimal(args.initial_quote_deposit)
        fx_quote_to_cny = Decimal(args.fx_quote_to_cny)
        slippage_bps = Decimal(args.slippage_bps)
        fee_bps = Decimal(args.fee_bps)
        fill_ratio = Decimal(args.fill_ratio)
        min_notional_quote = Decimal(args.min_notional_quote)
        timeframe = OhlcvTimeframe(args.timeframe)
        quality = TimeInfoQuality(args.time_quality)
        base_asset, quote_asset = _resolve_assets(
            args.symbol, args.base_asset, args.quote_asset
        )
        records = load_ohlcv_csv(
            ohlcv_path,
            market=args.market,
            symbol=args.symbol,
            timeframe=args.timeframe,
        )
        df = records_to_dataframe(records)
        exec_config = ShadowExecutionConfig(
            symbol=args.symbol,
            base_asset=base_asset,
            quote_asset=quote_asset,
            qty_scale=args.qty_scale,
            price_scale=args.price_scale,
            planner_config=PlannerConfig(
                target_qty_ticks=args.target_qty_ticks,
                min_qty_ticks=args.min_qty_ticks,
                step_size_ticks=args.step_size_ticks,
                max_qty_ticks=args.max_qty_ticks,
                base_reserve_ticks=0,
                cooldown_bars=args.cooldown_bars,
            ),
            slippage_bps=slippage_bps,
            fee_bps=fee_bps,
            fill_ratio=fill_ratio,
            min_notional_quote=min_notional_quote,
            require_receipt=args.require_receipt,
            timeframe=timeframe,
        )
        bench_signal = 0.0 if args.benchmark == "cash_flat" else 1.0
        bench_bars = _build_benchmark_paper_bars(
            df,
            timeframe=timeframe,
            source_id=args.source_id,
            quality=quality,
            fx_quote_to_cny=fx_quote_to_cny,
            target_signal=bench_signal,
        )
        bench_replay = run_paper_replay(
            bench_bars,
            exec_config,
            initial_quote_deposit=initial_quote_deposit,
            initial_fx_quote_to_cny=fx_quote_to_cny,
        )
        bench_returns = extract_period_returns(bench_replay)

        candidates = []
        for name, strategy_spec, params, trial_id in candidate_specs:
            strategy = load_strategy(
                strategy_spec,
                allow_external=args.allow_external_strategy,
                **params,
            )
            bars = build_paper_bars_from_strategy(
                df,
                strategy,
                timeframe=timeframe,
                source_id=args.source_id,
                quality=quality,
                fx_quote_to_cny=fx_quote_to_cny,
            )
            replay = run_paper_replay(
                bars,
                exec_config,
                initial_quote_deposit=initial_quote_deposit,
                initial_fx_quote_to_cny=fx_quote_to_cny,
            )
            candidates.append(
                candidate_from_paper_replay(name, replay, trial_id=trial_id)
            )

        eval_config = CandidateEvaluationConfig(
            hac_lag=args.hac_lag,
            bootstrap_block_length=args.bootstrap_block_length,
            bootstrap_resamples=args.bootstrap_resamples,
            alpha=args.alpha,
            family_alpha=args.family_alpha,
            random_seed=args.random_seed,
            min_observations=args.min_observations,
            require_admission=args.require_admission,
        )
        report = evaluate_candidate_family(
            args.benchmark,
            bench_returns,
            candidates,
            eval_config,
            registry=registry,
            access_log=access_log,
            require_blind_set=not args.allow_without_blind_set,
        )
    except (
        InvalidOperation,
        LookaheadBiasError,
        PermissionError,
        ValueError,
        TypeError,
        ImportError,
        AttributeError,
        OSError,
    ) as exc:
        print(f"[ERROR] portfolio-eval 执行失败: {exc}", file=sys.stderr)
        return 1

    if args.output_json is not None:
        report.export_json(Path(args.output_json))
    if args.output_markdown is not None:
        report.export_markdown(Path(args.output_markdown))

    if args.json:
        print(_dumps(report.to_dict()))
    else:
        print(report.to_markdown())
        print(NON_AUTH_NOTICE)
    return 0


def cmd_ablate_filter(args: argparse.Namespace) -> int:
    """运行 PLAN-06 A0–A4 市场过滤器增量消融并导出 JSON / Markdown 报告。"""
    ohlcv_path = Path(args.ohlcv).resolve()
    if not ohlcv_path.exists():
        print(f"[ERROR] OHLCV 文件不存在: {ohlcv_path}", file=sys.stderr)
        return 1

    try:
        strategy_params = _parse_strategy_params(args.strategy_params)
        market = ManualMarket(args.market)
        timeframe = OhlcvTimeframe(args.timeframe)
        periods_per_year = annualization_factor_for(market, timeframe)
        records = load_ohlcv_csv(
            ohlcv_path,
            market=args.market,
            symbol=args.symbol,
            timeframe=args.timeframe,
        )
        df = records_to_dataframe(records)
        strategy = load_strategy(
            args.strategy,
            allow_external=args.allow_external_strategy,
            **strategy_params,
        )
        vol_config = VolatilityTargetConfig(
            fast_window=args.vol_fast_window,
            slow_window=args.vol_slow_window,
            periods_per_year=periods_per_year,
            sigma_target_annual=args.sigma_target_annual,
            sigma_floor_annual=args.sigma_floor_annual,
            w_max=args.w_max,
        )
        regime_config = MarketRegimeConfig(
            stress_vol_threshold=args.stress_vol_threshold,
            crisis_vol_threshold=args.crisis_vol_threshold,
            stress_cap=args.stress_cap,
            crisis_cap=args.crisis_cap,
            er_window=args.er_window,
            er_low_threshold=args.er_low_threshold,
            er_low_cap=args.er_low_cap,
            recovery_hold_bars=args.recovery_hold_bars,
            recovery_cap=args.recovery_cap,
            recovery_exit_vol_threshold=args.recovery_exit_vol_threshold,
        )
        ablation_config = AblationConfig(
            fixed_allocation=args.fixed_allocation,
            vol_config=vol_config,
            regime_config=regime_config,
            objective=FilterObjective(args.objective),
            fee_bps=args.fee_bps,
            slippage_bps=args.slippage_bps,
            max_drawdown_tolerance=args.max_drawdown_tolerance,
            max_return_loss_tolerance=args.max_return_loss_tolerance,
            block_length=args.block_length,
            n_resamples=args.n_resamples,
            alpha=args.alpha,
            seed=args.seed,
        )
        result = run_filter_ablation(
            strategy,
            df,
            ablation_config,
            causal_points=args.causal_points,
        )
    except (
        LookaheadBiasError,
        PermissionError,
        ValueError,
        TypeError,
        ImportError,
        AttributeError,
        OSError,
    ) as exc:
        print(f"[ERROR] ablate-filter 执行失败: {exc}", file=sys.stderr)
        return 1

    if args.output_json is not None:
        result.export_json(Path(args.output_json))
    if args.output_markdown is not None:
        result.export_markdown(Path(args.output_markdown))

    if args.json:
        print(_dumps(result.to_dict()))
    else:
        print(result.to_markdown())
        print(NON_AUTH_NOTICE)
    return 0


def build_parser() -> argparse.ArgumentParser:
    parser = argparse.ArgumentParser(
        prog="python -m research.backtests.cli",
        description="P2-BT-01 向量化 OHLCV 回测 CLI（仅供研究，非交易授权）",
    )
    subparsers = parser.add_subparsers(dest="command")

    run_parser = subparsers.add_parser("run", help="运行回测")
    run_parser.add_argument("--ohlcv", required=True, help="OHLCV CSV 文件路径")
    run_parser.add_argument(
        "--signals", default=None, help="Signals CSV 文件路径（与 --strategy 二选一）"
    )
    run_parser.add_argument(
        "--strategy",
        default=None,
        help='策略 spec，形如 "py_core.strategies.sma_crossover:SmaCrossoverStrategy"'
        "（与 --signals 二选一）",
    )
    run_parser.add_argument(
        "--strategy-params",
        default=None,
        help='策略构造参数，JSON 对象字符串，例如 \'{"fast_window": 5, "slow_window": 20}\'',
    )
    run_parser.add_argument(
        "--allow-external-strategy",
        action="store_true",
        help="允许加载 py_core.strategies 命名空间之外的策略模块（默认不允许）",
    )
    run_parser.add_argument(
        "--causal-points",
        type=int,
        default=DEFAULT_CAUSAL_POINTS,
        help="因果核验（前缀截断差分）的采样点数（默认 8，只对 --strategy 生效）；预计算的 --signals 只做索引检查",
    )
    run_parser.add_argument(
        "--initial-capital", type=float, default=100000.0, help="初始资本（默认 100000）"
    )
    run_parser.add_argument("--fee-bps", type=float, default=10.0, help="手续费 bps（默认 10）")
    run_parser.add_argument("--slippage-bps", type=float, default=5.0, help="滑点 bps（默认 5）")
    run_parser.add_argument(
        "--fee-source",
        choices=FEE_SOURCES,
        default=None,
        help="手续费来源类别（登记启用时必填，无默认）：account_measured 账户实测 / public_schedule 公开费率 / research_assumption 研究假设",
    )
    run_parser.add_argument(
        "--risk-free-rate", type=float, default=0.0, help="年化无风险利率（默认 0.0）"
    )
    run_parser.add_argument(
        "--annualization-factor",
        type=float,
        default=None,
        help="年化因子（默认自动从 --market + --timeframe 推导：crypto_spot 按 7×24 全年，"
        "如 1d→365、1h→8760；显式传值可覆盖）",
    )
    run_parser.add_argument("--market", default="crypto_spot", help="市场类型（默认 crypto_spot）")
    run_parser.add_argument("--symbol", default="BTC/USDT", help="交易对符号（默认 BTC/USDT）")
    run_parser.add_argument("--timeframe", default="1d", help="时间周期（默认 1d）")
    run_parser.add_argument("--run-id", default=None, help="自定义 run_id（用于输出目录）")
    run_parser.add_argument(
        "--experiment-registry",
        default=DEFAULT_EXPERIMENT_REGISTRY,
        help=f"实验登记台账（JSONL）路径（默认 {DEFAULT_EXPERIMENT_REGISTRY}）",
    )
    run_parser.add_argument(
        "--no-experiment-registry",
        action="store_true",
        help="跳过实验登记（默认登记每一次运行；任务 3.2：登记所有候选）",
    )
    run_parser.add_argument(
        "--experiment-family",
        default=None,
        help="实验族 id（默认取策略模块名；--signals 路径默认 signals_csv）",
    )
    run_parser.add_argument(
        "--trial-id",
        default=None,
        help="实验 trial_id（默认跟随 run_id；重跑必须换新的 trial_id）",
    )
    run_parser.add_argument(
        "--blind-set-id",
        default=None,
        help="独立保留数据（盲测库）的 id；给出时本次运行作为一次冻结评估记入访问日志",
    )
    run_parser.add_argument(
        "--blind-set-manifest",
        default=None,
        help="盲测库清单文件路径（其 sha256 固定数据身份；--blind-set-id 必填配对）",
    )
    run_parser.add_argument(
        "--blind-set-access-log",
        default=".var/research/blind_access.jsonl",
        help="盲测库访问日志（JSONL）路径（默认 .var/research/blind_access.jsonl）",
    )

    # ── run-risk-aware subcommand ────────────────────────────────────────────
    rra_parser = subparsers.add_parser("run-risk-aware", help="运行风险感知回测（P2-RM-03）")
    rra_parser.add_argument("--ohlcv", required=True, help="OHLCV CSV 文件路径")
    rra_parser.add_argument(
        "--signals", default=None, help="Signals CSV 文件路径（与 --strategy 二选一）"
    )
    rra_parser.add_argument(
        "--strategy",
        default=None,
        help='策略 spec，形如 "py_core.strategies.sma_crossover:SmaCrossoverStrategy"'
        "（与 --signals 二选一）",
    )
    rra_parser.add_argument(
        "--strategy-params",
        default=None,
        help='策略构造参数，JSON 对象字符串，例如 \'{"fast_window": 5, "slow_window": 20}\'',
    )
    rra_parser.add_argument(
        "--allow-external-strategy",
        action="store_true",
        help="允许加载 py_core.strategies 命名空间之外的策略模块（默认不允许）",
    )
    rra_parser.add_argument(
        "--causal-points",
        type=int,
        default=DEFAULT_CAUSAL_POINTS,
        help="因果核验（前缀截断差分）的采样点数（默认 8，只对 --strategy 生效）；预计算的 --signals 只做索引检查",
    )
    rra_parser.add_argument(
        "--initial-capital", type=float, default=100000.0, help="初始资本（默认 100000）"
    )
    rra_parser.add_argument("--fee-bps", type=float, default=10.0, help="手续费 bps（默认 10）")
    rra_parser.add_argument("--slippage-bps", type=float, default=5.0, help="滑点 bps（默认 5）")
    rra_parser.add_argument(
        "--fee-source",
        choices=FEE_SOURCES,
        default=None,
        help="手续费来源类别（登记启用时必填，无默认）：account_measured 账户实测 / public_schedule 公开费率 / research_assumption 研究假设",
    )
    rra_parser.add_argument(
        "--risk-fraction",
        type=float,
        default=0.02,
        help="每次交易风险比例（默认 0.02）",
    )
    rra_parser.add_argument(
        "--max-position-fraction",
        type=float,
        default=0.20,
        help="最大仓位比例（默认 0.20）",
    )
    rra_parser.add_argument(
        "--max-notional",
        type=float,
        default=20000.0,
        help="最大名义金额（默认 20000）",
    )
    rra_parser.add_argument(
        "--max-risk-per-trade",
        type=float,
        default=0.01,
        help="每笔最大风险（默认 0.01）",
    )
    rra_parser.add_argument(
        "--stop-distance-fraction",
        type=float,
        default=None,
        help="止损距离，表示为价格的比例（0 < x <= 1，例如 0.02 = 2%%；可选）。"
             "注意：不是绝对报价金额 —— 见 PY-RISK-005。",
    )
    rra_parser.add_argument(
        "--output",
        default=".var/risk-aware-backtests",
        help="输出根目录（默认 .var/risk-aware-backtests）",
    )
    rra_parser.add_argument("--market", default="crypto_spot", help="市场类型（默认 crypto_spot）")
    rra_parser.add_argument("--symbol", default="BTC/USDT", help="交易对符号（默认 BTC/USDT）")
    rra_parser.add_argument("--timeframe", default="1d", help="时间周期（默认 1d）")
    rra_parser.add_argument("--run-id", default=None, help="自定义 run_id（用于输出目录）")
    rra_parser.add_argument(
        "--experiment-registry",
        default=DEFAULT_EXPERIMENT_REGISTRY,
        help=f"实验登记台账（JSONL）路径（默认 {DEFAULT_EXPERIMENT_REGISTRY}）",
    )
    rra_parser.add_argument(
        "--no-experiment-registry",
        action="store_true",
        help="跳过实验登记（默认登记每一次运行；任务 3.2：登记所有候选）",
    )
    rra_parser.add_argument(
        "--experiment-family",
        default=None,
        help="实验族 id（默认取策略模块名；--signals 路径默认 signals_csv）",
    )
    rra_parser.add_argument(
        "--trial-id",
        default=None,
        help="实验 trial_id（默认跟随 run_id；重跑必须换新的 trial_id）",
    )
    rra_parser.add_argument(
        "--blind-set-id",
        default=None,
        help="独立保留数据（盲测库）的 id；给出时本次运行作为一次冻结评估记入访问日志",
    )
    rra_parser.add_argument(
        "--blind-set-manifest",
        default=None,
        help="盲测库清单文件路径（其 sha256 固定数据身份；--blind-set-id 必填配对）",
    )
    rra_parser.add_argument(
        "--blind-set-access-log",
        default=".var/research/blind_access.jsonl",
        help="盲测库访问日志（JSONL）路径（默认 .var/research/blind_access.jsonl）",
    )

    # ── check-admission subcommand (SAFE-05 / D1 / P1-004) ───────────────────
    admit_parser = subparsers.add_parser(
        "check-admission",
        help="校验实验台账中的指定 trial 是否通过策略回测准入门禁（SAFE-05 / D1）",
    )
    admit_parser.add_argument("--trial-id", required=True, help="待裁定的实验 trial_id")
    admit_parser.add_argument(
        "--experiment-registry",
        default=DEFAULT_EXPERIMENT_REGISTRY,
        help=f"实验登记台账（JSONL）路径（默认 {DEFAULT_EXPERIMENT_REGISTRY}）",
    )
    admit_parser.add_argument(
        "--blind-set-access-log",
        default=".var/research/blind_access.jsonl",
        help="盲测库访问日志（JSONL）路径（默认 .var/research/blind_access.jsonl）",
    )
    admit_parser.add_argument(
        "--allow-without-blind-set",
        action="store_true",
        help="仅用于进入盲测前的中间阶段筛选：不强制要求 blind_set_id（若记录已引用 blind_set_id 仍强制核验访问日志）",
    )
    admit_parser.add_argument(
        "--json",
        action="store_true",
        help="以确定性 JSON 格式输出准入裁定结果（含覆盖边界声明）",
    )

    # ── paper-replay subcommand (PLAN-10) ────────────────────────────────────
    pr_parser = subparsers.add_parser(
        "paper-replay",
        help="运行离线纸面影子回放（点时门禁 + 4D 风控 + 影子成交 + 三账本，无实盘授权）",
    )
    pr_parser.add_argument("--ohlcv", required=True, help="OHLCV CSV 文件路径")
    pr_parser.add_argument("--strategy", required=True, help="策略 spec（module:ClassName）")
    pr_parser.add_argument("--strategy-params", default=None, help="策略构造参数 JSON 对象字符串")
    pr_parser.add_argument(
        "--allow-external-strategy",
        action="store_true",
        help="允许加载 py_core.strategies 命名空间之外的策略模块",
    )
    pr_parser.add_argument("--market", default="crypto_spot", help="市场类型（默认 crypto_spot）")
    pr_parser.add_argument("--symbol", default="BTC/USDT", help="交易对符号（默认 BTC/USDT）")
    pr_parser.add_argument("--base-asset", default=None, help="显式覆盖基础资产符号")
    pr_parser.add_argument("--quote-asset", default=None, help="显式覆盖报价资产符号")
    pr_parser.add_argument("--timeframe", default="4h", help="K 线周期（默认 4h）")
    pr_parser.add_argument("--source-id", default="offline_csv", help="数据源 ID（默认 offline_csv）")
    pr_parser.add_argument(
        "--time-quality",
        choices=[q.value for q in TimeInfoQuality],
        default=TimeInfoQuality.OBSERVED.value,
        help="点时时间质量（默认 observed）",
    )
    pr_parser.add_argument("--require-receipt", action="store_true", help="要求存在真实接收时间回执")
    pr_parser.add_argument("--initial-quote-deposit", default="1000", help="初始报价资产入金（默认 1000）")
    pr_parser.add_argument("--fx-quote-to-cny", default="7.2", help="报价货币兑 CNY 汇率（默认 7.2）")
    pr_parser.add_argument("--qty-scale", type=int, default=3, help="数量精度标度（默认 3）")
    pr_parser.add_argument("--price-scale", type=int, default=2, help="价格精度标度（默认 2）")
    pr_parser.add_argument("--target-qty-ticks", type=int, default=100, help="满仓目标数量 ticks（默认 100）")
    pr_parser.add_argument("--min-qty-ticks", type=int, default=10, help="最小下单数量 ticks（默认 10）")
    pr_parser.add_argument("--step-size-ticks", type=int, default=10, help="下单数量步长 ticks（默认 10）")
    pr_parser.add_argument("--max-qty-ticks", type=int, default=200, help="单笔最大数量 ticks（默认 200）")
    pr_parser.add_argument("--cooldown-bars", type=int, default=1, help="未成交冷却 bar 数（默认 1）")
    pr_parser.add_argument("--slippage-bps", default="5", help="单边保守滑点 bps（默认 5）")
    pr_parser.add_argument("--fee-bps", default="10", help="手续费 bps（默认 10）")
    pr_parser.add_argument("--fill-ratio", default="1", help="成交比例 (0, 1]（默认 1）")
    pr_parser.add_argument("--min-notional-quote", default="5", help="最小名义金额（默认 5）")
    pr_parser.add_argument("--run-id", default=None, help="自定义 run_id（用于产物命名）")
    pr_parser.add_argument("--output-dir", default=None, help="导出 JSONL 观测日志与汇总 JSON 的目录")
    pr_parser.add_argument(
        "--compare-zero-cost-reference",
        action="store_true",
        help="同时运行零滑点/零手续费参考路径并输出偏差报告",
    )
    pr_parser.add_argument(
        "--verify-restart-split",
        type=int,
        default=None,
        help="在指定 bar 索引拆分运行，验证断点续跑等价性",
    )
    pr_parser.add_argument("--json", action="store_true", help="输出确定性 JSON 汇总")

    # ── experiment-report subcommand ─────────────────────────────────────────
    rep_parser = subparsers.add_parser(
        "experiment-report",
        help="汇总实验台账准入状态与分布，导出 JSON / Markdown 报告（非交易授权）",
    )
    rep_parser.add_argument(
        "--experiment-registry",
        default=DEFAULT_EXPERIMENT_REGISTRY,
        help=f"实验登记台账（JSONL）路径（默认 {DEFAULT_EXPERIMENT_REGISTRY}）",
    )
    rep_parser.add_argument(
        "--blind-set-access-log",
        default=".var/research/blind_access.jsonl",
        help="盲测库访问日志（JSONL）路径（默认 .var/research/blind_access.jsonl）",
    )
    rep_parser.add_argument(
        "--allow-without-blind-set",
        action="store_true",
        help="中间筛选模式：不强制要求 blind_set_id",
    )
    rep_parser.add_argument("--output-json", default=None, help="导出 JSON 报告路径")
    rep_parser.add_argument("--output-markdown", default=None, help="导出 Markdown 报告路径")
    rep_parser.add_argument("--json", action="store_true", help="以 JSON 输出汇总")

    # ── portfolio-eval subcommand ────────────────────────────────────────────
    pe_parser = subparsers.add_parser(
        "portfolio-eval",
        help="运行多候选离线纸面回放并输出联合配对评估与 §12.3 裁定报告（非交易授权）",
    )
    pe_parser.add_argument("--ohlcv", required=True, help="OHLCV CSV 文件路径")
    pe_parser.add_argument(
        "--candidate",
        action="append",
        required=True,
        help=(
            "候选策略（可重复）：JSON 对象 "
            '\'{"name":"a","strategy":"mod:Cls","params":{},"trial_id":"t1"}\' '
            "或简写 'name=mod:Cls'"
        ),
    )
    pe_parser.add_argument(
        "--benchmark",
        choices=("cash_flat", "buy_hold"),
        default="cash_flat",
        help="配对基准（默认 cash_flat）",
    )
    pe_parser.add_argument(
        "--allow-external-strategy",
        action="store_true",
        help="允许加载 py_core.strategies 命名空间之外的策略模块",
    )
    pe_parser.add_argument("--market", default="crypto_spot", help="市场类型（默认 crypto_spot）")
    pe_parser.add_argument("--symbol", default="BTC/USDT", help="交易对符号（默认 BTC/USDT）")
    pe_parser.add_argument("--base-asset", default=None, help="显式覆盖基础资产符号")
    pe_parser.add_argument("--quote-asset", default=None, help="显式覆盖报价资产符号")
    pe_parser.add_argument("--timeframe", default="4h", help="K 线周期（默认 4h）")
    pe_parser.add_argument("--source-id", default="offline_csv", help="数据源 ID（默认 offline_csv）")
    pe_parser.add_argument(
        "--time-quality",
        choices=[q.value for q in TimeInfoQuality],
        default=TimeInfoQuality.OBSERVED.value,
        help="点时时间质量（默认 observed）",
    )
    pe_parser.add_argument("--require-receipt", action="store_true", help="要求存在真实接收时间回执")
    pe_parser.add_argument("--initial-quote-deposit", default="1000", help="初始报价资产入金（默认 1000）")
    pe_parser.add_argument("--fx-quote-to-cny", default="7.2", help="报价货币兑 CNY 汇率（默认 7.2）")
    pe_parser.add_argument("--qty-scale", type=int, default=3, help="数量精度标度（默认 3）")
    pe_parser.add_argument("--price-scale", type=int, default=2, help="价格精度标度（默认 2）")
    pe_parser.add_argument("--target-qty-ticks", type=int, default=100, help="满仓目标数量 ticks（默认 100）")
    pe_parser.add_argument("--min-qty-ticks", type=int, default=10, help="最小下单数量 ticks（默认 10）")
    pe_parser.add_argument("--step-size-ticks", type=int, default=10, help="下单数量步长 ticks（默认 10）")
    pe_parser.add_argument("--max-qty-ticks", type=int, default=200, help="单笔最大数量 ticks（默认 200）")
    pe_parser.add_argument("--cooldown-bars", type=int, default=1, help="未成交冷却 bar 数（默认 1）")
    pe_parser.add_argument("--slippage-bps", default="5", help="单边保守滑点 bps（默认 5）")
    pe_parser.add_argument("--fee-bps", default="10", help="手续费 bps（默认 10）")
    pe_parser.add_argument("--fill-ratio", default="1", help="成交比例 (0, 1]（默认 1）")
    pe_parser.add_argument("--min-notional-quote", default="5", help="最小名义金额（默认 5）")
    pe_parser.add_argument(
        "--experiment-registry",
        default=None,
        help="可选实验登记台账（JSONL）路径；给出时核验携带 trial_id 候选的准入门禁",
    )
    pe_parser.add_argument(
        "--blind-set-access-log",
        default=".var/research/blind_access.jsonl",
        help="盲测库访问日志（JSONL）路径（默认 .var/research/blind_access.jsonl）",
    )
    pe_parser.add_argument(
        "--allow-without-blind-set",
        action="store_true",
        help="中间筛选模式：准入核验不强制要求 blind_set_id",
    )
    pe_parser.add_argument(
        "--require-admission",
        action="store_true",
        help="要求所有候选通过准入门禁（需配合 --experiment-registry）",
    )
    pe_parser.add_argument("--hac-lag", type=int, default=4, help="HAC Bartlett 滞后阶数（默认 4）")
    pe_parser.add_argument(
        "--bootstrap-block-length", type=float, default=5.0, help="平稳区块自助法期望块长（默认 5.0）"
    )
    pe_parser.add_argument(
        "--bootstrap-resamples", type=int, default=400, help="自助法重抽样次数（默认 400）"
    )
    pe_parser.add_argument("--alpha", type=float, default=0.05, help="单候选配对置信水平 alpha（默认 0.05）")
    pe_parser.add_argument(
        "--family-alpha", type=float, default=0.05, help="固定实验族检验显著性水平（默认 0.05）"
    )
    pe_parser.add_argument("--random-seed", type=int, default=42, help="自助法随机种子（默认 42）")
    pe_parser.add_argument("--min-observations", type=int, default=20, help="最小样本量门槛（默认 20）")
    pe_parser.add_argument("--output-json", default=None, help="导出 JSON 报告路径")
    pe_parser.add_argument("--output-markdown", default=None, help="导出 Markdown 报告路径")
    pe_parser.add_argument("--json", action="store_true", help="以 JSON 输出评估报告")

    # ── ablate-filter subcommand (PLAN-06) ───────────────────────────────────
    af_parser = subparsers.add_parser(
        "ablate-filter",
        help="运行 A0–A4 市场过滤器增量消融（SAFE-05 因果核验，非交易授权）",
    )
    af_parser.add_argument("--ohlcv", required=True, help="OHLCV CSV 文件路径")
    af_parser.add_argument("--strategy", required=True, help="策略 spec（module:ClassName）")
    af_parser.add_argument("--strategy-params", default=None, help="策略构造参数 JSON 对象字符串")
    af_parser.add_argument(
        "--allow-external-strategy",
        action="store_true",
        help="允许加载 py_core.strategies 命名空间之外的策略模块",
    )
    af_parser.add_argument(
        "--causal-points",
        type=int,
        default=DEFAULT_CAUSAL_POINTS,
        help="因果核验（前缀截断差分）的采样点数（默认 8）",
    )
    af_parser.add_argument("--market", default="crypto_spot", help="市场类型（默认 crypto_spot）")
    af_parser.add_argument("--symbol", default="BTC/USDT", help="交易对符号（默认 BTC/USDT）")
    af_parser.add_argument("--timeframe", default="4h", help="K 线周期（默认 4h）")
    af_parser.add_argument(
        "--objective",
        choices=[obj.value for obj in FilterObjective],
        default=FilterObjective.DEFENSIVE_IMPROVEMENT.value,
        help="预声明过滤器评估目标（默认 defensive_improvement）",
    )
    af_parser.add_argument("--fixed-allocation", type=float, default=1.0, help="A0 固定配置比例（默认 1.0）")
    af_parser.add_argument("--vol-fast-window", type=int, default=5, help="快速波动率窗口（默认 5）")
    af_parser.add_argument("--vol-slow-window", type=int, default=15, help="慢速波动率窗口（默认 15）")
    af_parser.add_argument(
        "--sigma-target-annual", type=float, default=0.4, help="年化目标波动率（默认 0.4）"
    )
    af_parser.add_argument(
        "--sigma-floor-annual", type=float, default=0.05, help="年化波动率下限（默认 0.05）"
    )
    af_parser.add_argument("--w-max", type=float, default=1.0, help="波动率目标最大仓位上限（默认 1.0）")
    af_parser.add_argument(
        "--stress-vol-threshold", type=float, default=0.5, help="STRESS 年化波动率阈值（默认 0.5）"
    )
    af_parser.add_argument(
        "--crisis-vol-threshold", type=float, default=1.0, help="CRISIS 年化波动率阈值（默认 1.0）"
    )
    af_parser.add_argument("--stress-cap", type=float, default=0.5, help="STRESS 仓位上限（默认 0.5）")
    af_parser.add_argument("--crisis-cap", type=float, default=0.2, help="CRISIS 仓位上限（默认 0.2）")
    af_parser.add_argument("--er-window", type=int, default=10, help="Kaufman ER 窗口（默认 10）")
    af_parser.add_argument(
        "--er-low-threshold", type=float, default=0.3, help="低效率 ER 阈值（默认 0.3）"
    )
    af_parser.add_argument("--er-low-cap", type=float, default=0.5, help="低效率 ER 仓位上限（默认 0.5）")
    af_parser.add_argument(
        "--recovery-hold-bars", type=int, default=3, help="RECOVERY 驻留 bar 数（默认 3）"
    )
    af_parser.add_argument("--recovery-cap", type=float, default=None, help="RECOVERY 仓位上限（可选）")
    af_parser.add_argument(
        "--recovery-exit-vol-threshold",
        type=float,
        default=None,
        help="RECOVERY 退出年化波动率阈值（可选）",
    )
    af_parser.add_argument("--fee-bps", type=float, default=10.0, help="手续费 bps（默认 10.0）")
    af_parser.add_argument("--slippage-bps", type=float, default=5.0, help="滑点 bps（默认 5.0）")
    af_parser.add_argument(
        "--max-drawdown-tolerance", type=float, default=0.0, help="收益改进目标最大回撤容忍（默认 0.0）"
    )
    af_parser.add_argument(
        "--max-return-loss-tolerance", type=float, default=0.0, help="防御改进目标最大收益损失容忍（默认 0.0）"
    )
    af_parser.add_argument("--block-length", type=float, default=6.0, help="配对自助法块长（默认 6.0）")
    af_parser.add_argument("--n-resamples", type=int, default=200, help="配对自助法重抽样次数（默认 200）")
    af_parser.add_argument("--alpha", type=float, default=0.05, help="配对置信水平 alpha（默认 0.05）")
    af_parser.add_argument("--seed", type=int, default=42, help="随机种子（默认 42）")
    af_parser.add_argument("--output-json", default=None, help="导出 JSON 报告路径")
    af_parser.add_argument("--output-markdown", default=None, help="导出 Markdown 报告路径")
    af_parser.add_argument("--json", action="store_true", help="以 JSON 输出消融报告")

    return parser


def main() -> None:
    parser = build_parser()
    args = parser.parse_args()

    if args.command == "run":
        sys.exit(cmd_run(args))
    elif args.command == "run-risk-aware":
        sys.exit(cmd_run_risk_aware(args))
    elif args.command == "check-admission":
        sys.exit(cmd_check_admission(args))
    elif args.command == "paper-replay":
        sys.exit(cmd_paper_replay(args))
    elif args.command == "experiment-report":
        sys.exit(cmd_experiment_report(args))
    elif args.command == "portfolio-eval":
        sys.exit(cmd_portfolio_eval(args))
    elif args.command == "ablate-filter":
        sys.exit(cmd_ablate_filter(args))
    else:
        parser.print_help()
        sys.exit(1)


if __name__ == "__main__":
    main()
