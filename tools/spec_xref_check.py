#!/usr/bin/env python3
"""Cross-reference checker for docs/SPEC_INVARIANTS.md.

Given a set of symbol names (state names, field names, struct/function names that
SPEC_INVARIANTS.md records as having a single authoritative definition), this lists
every place the spec documents AND the ported C++ headers mention that symbol, so a
reviewer can confirm each site was updated consistently instead of relying on memory
across a 7000+ line changelog.

Searching the headers as well as the specs is the point, not a convenience: once an
invariant is ported to code (Layer 2), spec-vs-code drift is exactly the failure mode
this is meant to catch, and it is invisible if only the prose is searched.

This does not judge correctness -- it only surfaces "here are all the touch points for
this symbol"; a human (or an agent doing a narrowly-scoped check) still has to read each
one against the invariant's current authoritative definition in SPEC_INVARIANTS.md.

Exit codes (so this can gate CI):
    0  every checked symbol was found in at least one searched file
    1  a checked symbol was found nowhere -- the ledger has gone stale, or the symbol
       was renamed/removed on one side without the ledger being updated
    2  the ledger itself could not be parsed

Usage:
    python tools/spec_xref_check.py                       # check every registered symbol
    python tools/spec_xref_check.py is_exchange_final      # check only the given symbols
    python tools/spec_xref_check.py --list                # print the registered symbols and exit
    python tools/spec_xref_check.py --quiet               # only report problems (CI mode)
"""
from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parent.parent
INVARIANTS_FILE = REPO_ROOT / "docs" / "SPEC_INVARIANTS.md"

# The spec prose and the code it has been ported into. A symbol registered in the
# ledger should appear in at least one of these; drift between them is the thing
# worth looking at.
SEARCH_FILES = [
    REPO_ROOT / "docs" / "SUBMITPORT_REAL_IMPLEMENTATION_SPEC.md",
    REPO_ROOT / "docs" / "BINANCE_PRIVATE_REST_L4_SPEC.md",
    # Every header the specs name as an owning definition site. The first version
    # of this list had only the two below, which left SubmitOutcome,
    # OrchestratorGate, SubmitPort, SubmitResponse, OrchestratorContext,
    # AuditRecord and SymbolRules entirely unsearched — a symbol can only drift
    # unnoticed in a file nobody looks at.
    REPO_ROOT / "native" / "include" / "hengyuan" / "durable_control_plane.hpp",
    REPO_ROOT / "native" / "include" / "hengyuan" / "order_lifecycle.hpp",
    REPO_ROOT / "native" / "include" / "hengyuan" / "live_submit_orchestrator.hpp",
    REPO_ROOT / "native" / "include" / "hengyuan" / "audit_trail.hpp",
    REPO_ROOT / "native" / "include" / "hengyuan" / "account_truth.hpp",
    REPO_ROOT / "native" / "include" / "hengyuan" / "order_tracker.hpp",
    REPO_ROOT / "native" / "include" / "hengyuan" / "durable_frame_codec.hpp",
    REPO_ROOT / "native" / "include" / "hengyuan" / "durable_audit_sink.hpp",
    # Phase 1 (docs/SPEC_INVARIANTS.md): the platform lock/fsync/tip-anchor
    # code durable_audit_sink.hpp used to carry directly (including the
    # flock/CreateFileA identifiers the ledger's own GCC-only finding names)
    # moved into this shared file when ControlPlaneLogSink started reusing
    # it -- without adding it here, that finding would silently stop being
    # checkable the moment the code it describes moved to a new home.
    REPO_ROOT / "native" / "include" / "hengyuan" / "durable_log_store.hpp",
    # Phase 4 (docs/SPEC_INVARIANTS.md): these two have existed since Phase 1
    # but were never added here -- Phase 4 puts genuinely new, load-bearing
    # symbols in both (KeyRotationPayload's codec family, ControlPlaneLogSink's
    # rotate_active_key()/finish_append()), the exact same "a symbol can only
    # drift unnoticed in a file nobody looks at" gap the durable_log_store.hpp
    # entry above was added to close.
    REPO_ROOT / "native" / "include" / "hengyuan" / "control_plane_frame_codec.hpp",
    REPO_ROOT / "native" / "include" / "hengyuan" / "control_plane_log_sink.hpp",
    # Phase 5 (docs/SPEC_INVARIANTS.md): export_worker.hpp is a new file whose
    # symbols (LastRemoteAckedTipStore, ExportRunStatus, etc.) would otherwise
    # be unsearchable the moment they're registered -- same "a symbol can only
    # drift unnoticed in a file nobody looks at" gap the durable_log_store.hpp/
    # control_plane_frame_codec.hpp entries above were added to close.
    REPO_ROOT / "native" / "include" / "hengyuan" / "export_worker.hpp",
    # Round D (docs/SPEC_INVARIANTS.md): the three Compaction*Wire types were
    # promoted from mac[32]-only markers to real named fields, and four brand
    # new headers carry their codec/I/O implementation -- the same "a symbol
    # can only drift unnoticed in a file nobody looks at" gap every entry
    # above was added to close.
    REPO_ROOT / "native" / "include" / "hengyuan" / "compaction_intent_codec.hpp",
    REPO_ROOT / "native" / "include" / "hengyuan" / "compaction_breadcrumb_io.hpp",
    REPO_ROOT / "native" / "include" / "hengyuan" / "windows_native_io.hpp",
    REPO_ROOT / "native" / "include" / "hengyuan" / "compaction_lease.hpp",
    REPO_ROOT / "native" / "include" / "hengyuan" / "compaction_intent_store.hpp",
    # key_ring.hpp has existed since Phase 0 but was never added here either --
    # Round D adds genuinely new, load-bearing symbols to it (RetireStatus,
    # PinnedKeyHandle, pin_key()), so this is the same pre-existing gap as
    # above, closed now that it's actually load-bearing.
    REPO_ROOT / "native" / "include" / "hengyuan" / "key_ring.hpp",
    # Round E Slice 1 (docs/SPEC_INVARIANTS.md "Seal-journal Round E Slice 1"):
    # SealIdWatermark/SealExportStartedWire codec, same gap as Round D above.
    REPO_ROOT / "native" / "include" / "hengyuan" / "seal_journal_precondition_codec.hpp",
    # Round E Slice 2a (docs/SPEC_INVARIANTS.md "Seal-journal Round E Slice 2a"):
    # SealJournalCommitWatermark/SealJournalTombstoneWire codec, same gap as above.
    REPO_ROOT / "native" / "include" / "hengyuan" / "seal_journal_commit_tombstone_codec.hpp",
    # Round E Slice 2b (docs/SPEC_INVARIANTS.md "Seal-journal Round E Slice 2b"):
    # SealExportStartedMigrationWire/SealStartedCleanupTombstoneWire/SealStartedAbandonWire
    # codec, same gap as above.
    REPO_ROOT / "native" / "include" / "hengyuan" / "seal_export_migration_cleanup_abandon_codec.hpp",
    # Round E breadcrumb L2 loaders (docs/SPEC_INVARIANTS.md "Seal-journal Round E
    # breadcrumb L2 loaders"): CandidateLease's six new friend-only read methods live
    # in the already-registered compaction_lease.hpp/compaction_breadcrumb_io.hpp above,
    # but the two new files below (SealJournalStoreLease) are the same "a symbol can
    # only drift unnoticed in a file nobody looks at" gap every entry above closes.
    REPO_ROOT / "native" / "include" / "hengyuan" / "seal_journal_store_lease.hpp",
    # The signed REST client holds the cancel executor entries SPEC_INVARIANTS.md names (resend_recovered_testnet_cancel).
    REPO_ROOT / "native" / "include" / "hengyuan" / "binance_private_rest.hpp",
    REPO_ROOT / "native" / "include" / "hengyuan" / "seal_journal_store_io.hpp",
    # Round E breadcrumb L2 loaders, Modules 1-4 (docs/SPEC_INVARIANTS.md "Seal-journal
    # Round E breadcrumb L2 loaders"): the four independently-authored loader headers,
    # same "a symbol can only drift unnoticed in a file nobody looks at" gap.
    REPO_ROOT / "native" / "include" / "hengyuan" / "seal_id_watermark_export_started_loader.hpp",
    REPO_ROOT / "native" / "include" / "hengyuan" / "seal_journal_commit_tombstone_loader.hpp",
    REPO_ROOT / "native" / "include" / "hengyuan" / "seal_started_migration_cleanup_loader.hpp",
    REPO_ROOT / "native" / "include" / "hengyuan" / "seal_started_abandon_loader.hpp",
    REPO_ROOT / "native" / "include" / "hengyuan" / "seal_journal_breadcrumb_precondition_aggregate.hpp",
    # Round E receipt + raise_intent_phase() (docs/SPEC_INVARIANTS.md "Seal-journal
    # Round E receipt + raise_intent_phase() (Building->Reserved)"): IntentPhaseAdvancer
    # and its receipt/status types are new load-bearing symbols, same gap as above.
    REPO_ROOT / "native" / "include" / "hengyuan" / "intent_phase_advancer.hpp",
    # Round E MigratedV2Started (docs/SPEC_INVARIANTS.md "Seal-journal Round E
    # MigratedV2Started (V+M companion write path)"): MigratedV2StartedPublisher and
    # its status enum are new load-bearing symbols, same gap as above.
    REPO_ROOT / "native" / "include" / "hengyuan" / "migrated_v2_started_publisher.hpp",
    # SAFE-03 slice 1 (docs/SPEC_INVARIANTS.md "SAFE-03 切片 1 已落地"): DurableOrderAuditPort moved out of
    # live_submit_orchestrator.hpp into this header so that order_tracker.hpp can name it, taking its registered
    # members (AppendFn/FencedFn) with it -- the same "a symbol can only drift unnoticed in a file nobody looks
    # at" gap every entry above closes.
    REPO_ROOT / "native" / "include" / "hengyuan" / "durable_order_audit_port.hpp",
    # Private-stream migration M3a (docs/SPEC_INVARIANTS.md "SubmitOutcome / OrchestratorGate", NotReady = 23): the reconnect barrier, the
    # readiness token and its synthetic twin are new load-bearing symbols (FeedObservation, NotReadyReason's enumerators, SubmitReadyToken,
    # SyntheticReadiness) -- the same "a symbol can only drift unnoticed in a file nobody looks at" gap every entry above closes.
    REPO_ROOT / "native" / "include" / "hengyuan" / "reconnect_barrier.hpp",
    REPO_ROOT / "native" / "include" / "hengyuan" / "submit_readiness.hpp",
    REPO_ROOT / "native" / "include" / "hengyuan" / "synthetic_readiness.hpp",
    # Private-stream migration M3b (docs/SPEC_INVARIANTS.md "屏障的扫描传输"): the sweep's transport -- SweepRequestRing, SweepJob, the SweepSink and
    # SweepAccountProbe callbacks, and the hot thread's SweepPump -- are new load-bearing symbols, the same gap.
    REPO_ROOT / "native" / "include" / "hengyuan" / "barrier_sweep.hpp",
    REPO_ROOT / "native" / "include" / "hengyuan" / "sweep_pump.hpp",
    # Private-stream migration M5a-1 (docs/SPEC_INVARIANTS.md "账户刷新"): the account refresher / holder and the epoch-tagged update are new
    # load-bearing symbols, the same gap.
    REPO_ROOT / "native" / "include" / "hengyuan" / "account_refresh.hpp",
    # Private-stream migration M5a-2a (docs/SPEC_INVARIANTS.md "真实取账户端口与账户 uid"): the real account port, its error mapping and the startup uid read.
    REPO_ROOT / "native" / "include" / "hengyuan" / "rest_account_fetcher.hpp",
    # Private-stream migration M5a-2b (docs/SPEC_INVARIANTS.md "私网流流水线"): the composition root, its parts struct, config and the facts it reads for StartupRecovery.
    REPO_ROOT / "native" / "include" / "hengyuan" / "private_stream_pipeline.hpp",
    # Emergency cancellation uses the kill state and Owner-signed grants.
    REPO_ROOT / "native" / "include" / "hengyuan" / "kill_switch.hpp",
    REPO_ROOT / "native" / "include" / "hengyuan" / "owner_cancel_approval.hpp",
    # D5 slice R1 (docs/SPEC_INVARIANTS.md "D5 切片 R1"): the frozen bit layout of an OrderOperatorResolved frame's
    # detail_code and its shape predicate are new load-bearing symbols -- the same gap every entry above closes.
    REPO_ROOT / "native" / "include" / "hengyuan" / "operator_resolution_frame.hpp",
    # D5 slice R2 (docs/SPEC_INVARIANTS.md "D5 切片 R2"): the evidence decisions (fence, windows, conclusion) and the parser of
    # the exchange's answers -- two more load-bearing sets of symbols that no spec names.
    REPO_ROOT / "native" / "include" / "hengyuan" / "operator_resolution_evidence.hpp",
    REPO_ROOT / "native" / "include" / "hengyuan" / "operator_resolution_response.hpp",
    # D5 slice R3-0 (docs/SPEC_INVARIANTS.md "D5 切片 R3-0"): the shared resolution rule the recovery reader and the operator
    # writer both apply -- one more load-bearing symbol set that no spec names.
    REPO_ROOT / "native" / "include" / "hengyuan" / "operator_resolution_rules.hpp",
    # D5 slice R3a (docs/SPEC_INVARIANTS.md "D5 切片 R3a"): the offline operator tool's procedure over injected ports -- the
    # confirmation phrase and its judge, the ports, the evidence file, and the flow itself.
    REPO_ROOT / "native" / "include" / "hengyuan" / "operator_resolution_confirmation.hpp",
    REPO_ROOT / "native" / "include" / "hengyuan" / "operator_resolution_ports.hpp",
    REPO_ROOT / "native" / "include" / "hengyuan" / "operator_resolution_bundle.hpp",
    REPO_ROOT / "native" / "include" / "hengyuan" / "operator_resolution_flow.hpp",
    # D5 slice R3b-1 (docs/SPEC_INVARIANTS.md "D5 切片 R3b-1"): the offline tool's real exchange port over the private REST client --
    # BinanceExchangeReadPort, RealSleeper, summarize_account(), and the client's raw reads live here or are used here.
    REPO_ROOT / "native" / "include" / "hengyuan" / "operator_resolution_transport.hpp",
    # D5 slice R3b-2 (docs/SPEC_INVARIANTS.md "D5 切片 R3b-2"): the offline tool's command line -- the argument grammar (cli), the real console and
    # evidence directory (terminal), the tool from the arguments to the exit code (tool), and its real exchange (credentials, TLS client).
    REPO_ROOT / "native" / "include" / "hengyuan" / "operator_resolution_cli.hpp",
    REPO_ROOT / "native" / "include" / "hengyuan" / "operator_resolution_terminal.hpp",
    REPO_ROOT / "native" / "include" / "hengyuan" / "operator_resolution_tool.hpp",
    REPO_ROOT / "native" / "include" / "hengyuan" / "operator_resolution_real_exchange.hpp",
    REPO_ROOT / "native" / "include" / "hengyuan" / "binance_environment.hpp",
    # D5 slice R5 (docs/SPEC_INVARIANTS.md "D5 切片 R5"): the audit store's environment-and-account binding -- the format, the reader and the
    # judgement (store_binding.hpp) and the write-once writer with the trading process's policy (store_binding_writer.hpp).
    REPO_ROOT / "native" / "include" / "hengyuan" / "store_binding.hpp",
    REPO_ROOT / "native" / "include" / "hengyuan" / "store_binding_writer.hpp",
    # Private-stream migration M4 (docs/SPEC_INVARIANTS.md "路径 ③ 的持久优先"): the pure planner of which frames make a WebSocket observation replayable and
    # the DurableShadow it plans against (order_durable_path.hpp), and the fill context that holds one shadow per order (order_fill_context.hpp).
    REPO_ROOT / "native" / "include" / "hengyuan" / "order_durable_path.hpp",
    REPO_ROOT / "native" / "include" / "hengyuan" / "order_fill_context.hpp",
    # Q23 slices S2/S3 (docs/SPEC_INVARIANTS.md "Q23 切片 S2/S3"): the closure rule (never_sent_rules.hpp: ClosureTarget,
    # ClosureCheck, check_closure, pairing_holds) is a new load-bearing symbol set -- the same gap every entry above closes.
    REPO_ROOT / "native" / "include" / "hengyuan" / "never_sent_rules.hpp",
    REPO_ROOT / "native" / "include" / "hengyuan" / "never_sent_runtime_budget.hpp",
    REPO_ROOT / "native" / "include" / "hengyuan" / "submit_authority.hpp",
    REPO_ROOT / "native" / "include" / "hengyuan" / "spot_rate_limit_budget.hpp",
    # The in-process 429/418 freeze (docs/SPEC_INVARIANTS.md, the freeze subsystem section): RestRateLimitFreeze and parse_retry_after live here.
    REPO_ROOT / "native" / "include" / "hengyuan" / "rest_rate_limit_freeze.hpp",
    # The control-plane log --scope-run and --cancel-only open beside the audit log.
    REPO_ROOT / "native" / "include" / "hengyuan" / "store_control_log.hpp",
    # The 429/418 freeze in that log: DurableRateFreeze writes and restores it.
    REPO_ROOT / "native" / "include" / "hengyuan" / "durable_rate_freeze.hpp",
    # The exchange port through which the offline operator tool obeys and records that freeze.
    REPO_ROOT / "native" / "include" / "hengyuan" / "operator_resolution_freeze.hpp",
    # Which FreezeClear ends a freeze, and the Owner-signed request behind the only one that is ever written.
    REPO_ROOT / "native" / "include" / "hengyuan" / "freeze_clear_rules.hpp",
    REPO_ROOT / "native" / "include" / "hengyuan" / "owner_freeze_clear.hpp",
]

_LEDGER_SECTION_START = "## 不变量清单"
_LEDGER_SECTION_END = "## 已知的"

# Matches `symbol_name` inside backticks, restricted to identifier-shaped tokens
# (letters/digits/underscore, optional leading dot for file-extension-style symbols
# like `.xgc`, optional :: for scoped names like OrderState::AbortedPreSend).
_BACKTICK_SYMBOL_RE = re.compile(r"`(\.?[A-Za-z_][A-Za-z0-9_:]*)`")

# Symbols too generic to be useful as a search key on their own (would just match
# noise throughout the prose). Extend this if the ledger grows more single-word entries.
_STOPWORDS = {
    "Filled", "Cancelled", "Rejected", "Expired", "Submitting", "Corrupt",
    "IoError", "Started", "Found", "NotFound", "true", "false",
}


def _configure_utf8_output() -> None:
    """Spec files are UTF-8 and contain em-dashes / CJK punctuation; force both
    streams to match regardless of the host console's default codepage (e.g. cp936
    on zh-CN Windows), otherwise output is silently mangled into mojibake."""
    for stream in (sys.stdout, sys.stderr):
        if hasattr(stream, "reconfigure"):
            stream.reconfigure(encoding="utf-8")


def extract_registered_symbols(invariants_text: str) -> list[str]:
    section_start = invariants_text.find(_LEDGER_SECTION_START)
    if section_start == -1:
        raise SystemExit(
            f"error: could not find the '{_LEDGER_SECTION_START}' section in {INVARIANTS_FILE}"
        )
    section_end = invariants_text.find(_LEDGER_SECTION_END, section_start)
    # Searching from section_start already guarantees ordering, but state it
    # explicitly: a silently-inverted slice would yield an empty symbol list, and an
    # empty list would make this whole check pass vacuously -- the exact failure mode
    # the ledger exists to prevent.
    if section_end != -1 and section_end <= section_start:
        raise SystemExit(
            f"error: '{_LEDGER_SECTION_END}' precedes '{_LEDGER_SECTION_START}' in "
            f"{INVARIANTS_FILE}; refusing to parse a malformed ledger"
        )
    section = invariants_text[section_start:section_end if section_end != -1 else None]

    seen: dict[str, None] = {}
    for match in _BACKTICK_SYMBOL_RE.finditer(section):
        symbol = match.group(1)
        if symbol in _STOPWORDS:
            continue
        seen[symbol] = None
    if not seen:
        raise SystemExit(
            f"error: parsed the ledger section in {INVARIANTS_FILE} but found no symbols; "
            f"this check would pass vacuously, so treating it as a failure"
        )
    return list(seen.keys())


def find_occurrences(symbol: str) -> dict[Path, list[tuple[int, str]]]:
    pattern = re.compile(re.escape(symbol))
    results: dict[Path, list[tuple[int, str]]] = {}
    for path in SEARCH_FILES:
        if not path.exists():
            continue
        hits: list[tuple[int, str]] = []
        for lineno, line in enumerate(path.read_text(encoding="utf-8").splitlines(), start=1):
            if pattern.search(line):
                hits.append((lineno, line.strip()))
        if hits:
            results[path] = hits
    return results


def main() -> int:
    _configure_utf8_output()

    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument(
        "symbols",
        nargs="*",
        help="symbol names to check; default = every symbol registered in SPEC_INVARIANTS.md",
    )
    parser.add_argument(
        "--list", action="store_true",
        help="print the registered symbol list and exit, without searching",
    )
    parser.add_argument(
        "--quiet", action="store_true",
        help="suppress the per-occurrence listing; report only missing symbols and the summary",
    )
    args = parser.parse_args()

    if not INVARIANTS_FILE.exists():
        print(f"error: {INVARIANTS_FILE} not found", file=sys.stderr)
        return 2
    missing_search_files = [p for p in SEARCH_FILES if not p.exists()]
    if missing_search_files:
        # Not fatal on its own -- but silently searching fewer files than intended is
        # how a check quietly stops checking, so say so loudly.
        for p in missing_search_files:
            print(f"warning: search target missing, not searched: {p}", file=sys.stderr)

    registered = extract_registered_symbols(INVARIANTS_FILE.read_text(encoding="utf-8"))

    if args.list:
        for s in registered:
            print(s)
        return 0

    symbols = args.symbols or registered
    total_touch_points = 0
    not_found: list[str] = []

    for symbol in symbols:
        occurrences = find_occurrences(symbol)
        count = sum(len(hits) for hits in occurrences.values())
        total_touch_points += count
        if not occurrences:
            not_found.append(symbol)
            print(f"\n=== `{symbol}` — NOT FOUND in any searched file ===")
            continue
        if args.quiet:
            continue
        files_summary = ", ".join(
            f"{p.relative_to(REPO_ROOT).as_posix()}×{len(h)}" for p, h in occurrences.items()
        )
        print(f"\n=== `{symbol}` — {count} occurrence(s) across {files_summary} ===")
        for path, hits in occurrences.items():
            rel = path.relative_to(REPO_ROOT).as_posix()
            for lineno, text in hits:
                print(f"  {rel}:{lineno}: {text}")

    print(
        f"\n{len(symbols)} symbol(s) checked, {total_touch_points} total touch point(s) "
        f"across {len(SEARCH_FILES)} searched file(s)."
    )
    if not_found:
        print(
            f"\nFAIL: {len(not_found)} registered symbol(s) found nowhere: "
            f"{', '.join('`' + s + '`' for s in not_found)}\n"
            f"The ledger ({INVARIANTS_FILE.relative_to(REPO_ROOT).as_posix()}) is stale, or a "
            f"symbol was renamed/removed on one side without updating it. Fix the ledger or "
            f"restore the symbol.",
            file=sys.stderr,
        )
        return 1

    print(
        f"OK. Verify each touch point against its authoritative definition in "
        f"{INVARIANTS_FILE.relative_to(REPO_ROOT).as_posix()} before editing."
    )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
