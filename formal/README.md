# formal/ — TLA+ crash-recovery models

Layer 3 of `docs/SPEC_INVARIANTS.md`'s mechanization plan: mechanically verify
crash-safety properties of the durable-log design in
`docs/SUBMITPORT_REAL_IMPLEMENTATION_SPEC.md` / `docs/BINANCE_PRIVATE_REST_L4_SPEC.md`
with TLC (exhaustive model checking) instead of relying on another round of human/LLM
review to notice a contradiction.

Three independent models live here: `durable_log_recovery.tla` (the OrderEvent/Gate 8-9
crash-safety boundary), `freeze_episode_recovery.tla` (the L4 §10 freeze-episode
probe/Arm/WaitSatisfied/Clear state machine, further down this file), and
`inflight_lifecycle.tla` (the InFlightRegistry slot lifecycle, added by the full-repo
audit — see its own section at the bottom). Each has its own config table and MUST be
run separately. Two further models closed the audit's remaining named gaps:
`key_rotation.tla` (the two-step key rotation crash protocol, KEY-ROTATE-008) and
`depth_snapshot_bootstrap.tla` (the Binance depth snapshot bootstrap state machine,
MD-BOOK-002) — see their sections below. Four later models: `reconnect_sweep.tla` (the reconnect barrier and its sweep, private-stream migration M3a/M3b), `notsent_closure.tla` (the final send claim and the NotSent closure, Q23 slice 1), `operator_resolution.tla` (the operator's way back for an order nothing else can close, D5) and `scope_approval.tla` (a signed scope in place of the per-order CONFIRM, R-25).

## Setup (one-time)

TLC needs Java (already available locally — `java -version`). Fetch the official
TLA+ tools jar (pinned; not vendored in git — see `.gitignore`):

```bash
mkdir -p formal/tools
curl -sL -o formal/tools/tla2tools.jar https://github.com/tlaplus/tlaplus/releases/download/v1.7.4/tla2tools.jar
```

## The configs, and what each one MUST report

Run every one of these, not just the first. Three of them are *expected to fail* —
they are the model's own self-tests, and a run where they stop failing is a run where
the model has silently stopped proving anything.

| Config | Expected result |
|---|---|
| `durable_log_recovery.cfg` | **No error found** — the current (revision 73) design |
| `durable_log_recovery_buggy.cfg` | **`NoDoubleSend` violated** — regression control #1 |
| `durable_log_recovery_abortedpresend.cfg` | **`NoDoubleSend` violated** — regression control #2 |
| `durable_log_recovery_probe.cfg` | **`LateFsyncUnreachable` violated** — reachability probe |
| `durable_log_recovery_liveness.cfg` | **No error found** — `EventualResolution` holds |
| `durable_log_recovery_saturation.cfg` | **No error found** — bound-saturation check, manual only |

TLC exits `0` on success and `12` on an invariant violation, so CI inverts the check
for the three expected-to-fail configs (see `.github/workflows/ci-spec-verification.yml`).

```bash
cd formal
java -cp tools/tla2tools.jar tlc2.TLC -config durable_log_recovery.cfg durable_log_recovery.tla
```

### Why three configs must fail

- **`_buggy`** reintroduces the pre-revision-14 recovery bug (a Prepared-only durable
  frame recovers as `"Submitting"` instead of `"Ambiguous"`), which permits a second
  `Send` after crash+recover.
- **`_abortedpresend`** reintroduces revision 13's `AbortedPreSend` compensation —
  treating a `Failed` durable append as *proof* the operation did not happen. This is
  the config that makes the writer fence **load-bearing**: with the fence in place
  nothing else in the model discriminates it, so without this control the fence would
  be unverified decoration. Note it needs no crash at all.
- **`_probe`** asserts `LateFsyncUnreachable`, a claim we *want* refuted.
  `state[c] = "Intent"` coexisting with a durable `Prepared` frame is the unique
  signature of "the bytes landed but the caller was told Failed". If TLC cannot
  violate this, the late-fsync split is never exercised and every "no error" result
  from the main config is worth correspondingly less.

## Recorded results (2026-07-26, TLC 2.19, Java 25)

| Config | States (distinct) | Depth | Result |
|---|---|---|---|
| main | 239,633 | 39 | no error |
| buggy | 353 | — | `NoDoubleSend` violated ✓ |
| abortedpresend | 1,587 | — | `NoDoubleSend` violated ✓ |
| probe | 5 | — | `LateFsyncUnreachable` violated ✓ |
| liveness | 62,256 | 33 | no error (`EventualResolution` holds) |
| saturation | 527,876 | 40 | no error |

**Saturation check** (guards against a too-tight bound giving false confidence):
main at `MaxLogLen=9 / MaxCrashes=3 / MaxAppendFailures=2` → 239,633 states;
saturation at `MaxLogLen=12 / MaxCrashes=4 / MaxAppendFailures=3` → 527,876 states.
State count grew 2.2×, violations stayed at zero — so the smaller bound is not
masking anything. Re-run this pair whenever the model changes.

**Action coverage** (`-coverage 1` on the main config) — every action is live, in
particular the dangerous branches:

```
LandForWaitingCaller   28134 states     LandAfterAbandon (late fsync)   8280 states
AckAppend              21169 states     LoseAfterAbandon               8098 states
FailAppend             31290 states     OperatorRepairRestart          2267 states
Crash                  19916 states
```

## Scope

`durable_log_recovery.tla` models the Gate 8/9 `OrderSubmitPrepared` crash-safety
boundary (spec revision 14, round 13) — the single most important safety property in
either spec: **the real network POST is invoked at most once per client-order-id,
ever, across any number of process crashes** — plus the durable-append failure
semantics that make that property non-trivial.

The append is deliberately **not atomic**. `AckAppend` requires the bytes to have
landed (storage is honest about success) while `FailAppend` does *not* require that
they did not land (storage lies about failure — the late fsync). That asymmetry is
the spec's revision-14 P0 finding, and modeling it is what distinguishes this model
from the first revision, where the append was one atomic step and the whole crash
window was inexpressible.

It deliberately does **not** model compaction, GC, seal/journal, or the
freeze/rate-limit subsystem (spec rounds 30–72). This work only has changelog-level
grounding on that part of the design, not full prose+pseudocode depth — modeling it
without that would produce something that looks rigorous while encoding guesses,
which is worse than not modeling it at all. Extend the model once that depth is
actually read and ported into `native/include/hengyuan/durable_control_plane.hpp`
(Layer 2), the same discipline Layers 1 and 2 already follow.

**Known resolution limit:** because the writer is serialized on `WriterIdle`, a
late-landing frame is always appended before any subsequent frame. The sharper hazard
§6.1.1.1 describes — a late write occupying a sequence number a later frame already
used — needs the sequence-number/hash-chain layer and is out of this model's
resolution. What *is* covered is a late land racing `recovery_scan()`.

## Traps to not walk back into

These are load-bearing and non-obvious; each one produced a wrong result during
development before being fixed.

1. **The liveness config has no `CONSTRAINT` line. Do not add one.** TLC's liveness
   checker runs on the *constrained* state graph, so a state whose successors were
   pruned by a constraint has no outgoing edges and TLC treats stuttering there as a
   legal infinite behavior — reporting `EventualResolution` as violated with a trace
   that looks exactly like a real deadlock. Finiteness there comes from action guards
   (`MaxCrashes`, `MaxAppendFailures`, `OutcomeLatched`) instead, which is why those
   budgets are modeled as guarded variables rather than constraint clauses.
2. **`CHECK_DEADLOCK FALSE` is required in every config.** `Crash` is budget-guarded,
   so legitimate terminal states exist and would otherwise be reported as deadlocks.
   Nothing is lost — `EventualResolution` is strictly stronger than deadlock-freedom.
3. **`sendCount <= 3` in `StateConstraint` must not be tightened to 1** — that would
   make `NoDoubleSend` unfalsifiable by construction and every run would pass vacuously.
4. **Fairness is declared per-COID** (`\A c : WF_vars(A(c))`), never
   `WF_vars(\E c : A(c))` — the latter only promises that *some* COID progresses.
5. **`WF_vars(LandAfterAbandon \/ LoseAfterAbandon)` is on the disjunction**, not on
   each disjunct. On each separately it would force one of the two outcomes and make
   the other unreachable; on neither, an abandoned write pins `WriterIdle` false
   forever and deadlocks the model.
6. **No fairness on `Crash`, `FailAppend`, or `NetworkDeliver`** — we never assume a
   crash happens, that storage fails, or that a packet arrives.
7. **`pendingAppend` is a record with an `active` flag, not a record-or-string union.**
   TLC refuses to fingerprint a state where a string sentinel is compared against a
   record. Clearing the writer assigns the canonical `IdleWriter` value rather than
   flipping `active` in place, so an idle writer has one representation instead of
   many stale-field variants.

## Files

- `durable_log_recovery.tla` — the model (plain TLA+, not PlusCal — compact enough
  that the extra translation step isn't worth it at this scope).
- `durable_log_recovery*.cfg` — see the table above.
- `tools/tla2tools.jar` — gitignored; fetch with the command at the top.

---

# `freeze_episode_recovery.tla` — L4 §10 freeze-episode slice (轨道 C)

A second, **separate** model — not an extension of `durable_log_recovery.tla`, which
explicitly disclaims the freeze/rate-limit subsystem in its own header (see this
file's earlier section). Grounding for just the freeze-episode slice now exists
(`docs/BINANCE_PRIVATE_REST_L4_SPEC.md:2570-2816`), so this model covers exactly that
slice: the probe → Arm → WaitSatisfied → Clear state machine backing
`docs/SPEC_INVARIANTS.md`'s three already-documented freeze-subsystem invariants
(`FreezeProbeCredit`, `wait_ok`, `wait_generation`). It does **not** cover the much
larger compaction/generation-switch/seal-journal machinery in the rest of §10.

## The configs, and what each one MUST report

| Config | Expected result |
|---|---|
| `freeze_episode_recovery.cfg` | **No error found** — the current (correct) design |
| `freeze_episode_recovery_wait_ok_bug.cfg` | **`NoPrematureConservativeClear` violated** — regression control #1 (round 30) |
| `freeze_episode_recovery_generation_bug.cfg` | **`WaitSatisfiedOnlyForCurrentGeneration` violated** — regression control #2 (round 31/32) |
| `freeze_episode_recovery_probe.cfg` | **`AbandonedArmUnreachable` violated** — reachability probe |
| `freeze_episode_recovery_liveness.cfg` | **No error found** — `EventualFreezeResolution` holds |
| `freeze_episode_recovery_saturation.cfg` | **No error found** — bound-saturation check, manual only |

```bash
cd formal
java -cp tools/tla2tools.jar tlc2.TLC -config freeze_episode_recovery.cfg freeze_episode_recovery.tla
```

### Why three configs must fail

- **`_wait_ok_bug`** reintroduces round 30's bug: the sink Acks a `WaitSatisfied`
  frame without independently verifying real elapsed wait time, trusting whatever the
  caller's frame claims instead. `SinkVerifiesWaitIndependently = FALSE` drops the
  `AckAppend` guard that would otherwise refuse to Ack a forged claim.
- **`_generation_bug`** reintroduces round 31/32's bug: a `ConservativeWaitCompleted`
  clear accepts a `WaitSatisfied` bound to any generation `<=` the current one, not
  just an exact match — `PromoteLegacyGenerationCorrectly = FALSE` loosens the
  generation check that `AckAppend`/`LandAfterAbandon` re-verify at durability time
  (deliberately re-verified there, not at request time — see the model's own comment
  on `ClearViaConservativeWaitCompleted` for why a request-time-only check would be
  racy against `BumpGeneration`).
- **`_probe`** asserts `AbandonedArmUnreachable`, a claim we *want* refuted:
  `armed.active` alongside `~armedThisSession` and `~satisfied.active` is the unique
  signature of "this session Armed, then crashed before ever claiming
  `WaitSatisfied`" (spec:2745's "abandoned across process restart" rule). If TLC
  cannot violate this, that rule is never actually exercised.

## Recorded results (2026-08-01, TLC 2.19)

| Config | States (distinct) | Depth | Result |
|---|---|---|---|
| main | 4,995,065 | 61 | no error |
| wait_ok_bug | 588 | — | `NoPrematureConservativeClear` violated ✓ |
| generation_bug | 2,393 | — | `WaitSatisfiedOnlyForCurrentGeneration` violated ✓ |
| probe | 31 | — | `AbandonedArmUnreachable` violated ✓ |
| liveness | 70,835 | 32 | no error (`EventualFreezeResolution` holds) |
| saturation | 6,978,870 | 61 | no error |

**Saturation check**: main at `MaxCrashes=2` (others held at
`Fails=2/Probes=9/Episodes=3`) → 4,995,065 states; saturation at `MaxCrashes=3` (same
others) → 6,978,870 states. State count grew 1.4×, violations stayed at zero. Unlike
`durable_log_recovery.tla`'s saturation check (which bumps 2 independent budgets
together), this one bumps only `MaxCrashes` — an earlier attempt bumping all 4
independent budgets simultaneously (`Crashes=3/Fails=3/Probes=10/Episodes=4`) was
still growing past 17M states after 4 minutes with no end in sight, since this
model's 4 independent budgets multiply combinatorially in a way
`durable_log_recovery.tla`'s 2 do not.

## Design notes specific to this model

- **No growing append-only log.** Unlike `durable_log_recovery.tla`'s `durableLog`
  sequence, this model tracks only the LATEST record of each frame kind as scalar
  durable state (`armed`, `satisfied`, `clearKind`) — matching what
  `recover_control_plane()` actually reconstructs (latest-per-kind, not a full
  replay). One consequence: an abandoned write's durable effect applies directly at
  land time (`DurableEffect`), not via a separate log-scanning `Recover()` action —
  there is no log to scan.
- **A cleared episode's evidence is not wiped by the clear itself** — only
  `DetectFreeze` (starting the next episode) resets `armed`/`satisfied`/
  `probeAttempts`. This is what lets `NoPrematureConservativeClear` and
  `WaitSatisfiedOnlyForCurrentGeneration` check what justified a clear *after* it
  happened, without the check racing its own side effect.
- **Known resolution limit**: `ClearViaProbeVerified`'s actual ground-truth condition
  (serverTime genuinely past deadline) is not modeled — the guard only requires a
  genuine attempt was made. Neither regression target involves that path, so a full
  ghost-truth treatment would add complexity without discriminating power for a real
  historical bug.

## Files

- `freeze_episode_recovery.tla` — the model.
- `freeze_episode_recovery*.cfg` — see the table above.

---

## `inflight_lifecycle.tla` — InFlightRegistry slot lifecycle

Added by the full-repository audit (finding FORMAL-GAP-017). The argument for it is
empirical rather than aesthetic: that audit found real defects in three subsystems —
the InFlightRegistry lifecycle, two-step key rotation, and depth-snapshot bootstrap —
and **all three were on this file's own "deliberately not modeled" list**, while the
two subsystems that DO have models came through the same review with no findings. The
shortfall in this repo's formal coverage was breadth, not depth.

This model closes the highest-value of the three.

### What it models

`orchestrate_submit()` → `ToReconcileRing` → `poll_once()` → `ReconcileEventRing` →
`drain_reconcile_events()` → slot release. Deliberately abstract about everything else:
no durable log, no crash/recovery, no key material, no wall-clock or backoff. Those
either have their own model or are outside this property's resolution, and modeling
them here without that depth would produce something that looks rigorous while encoding
guesses — the same rule this file's Scope section already states for
`durable_log_recovery.tla`.

### The defect it discriminates

EXEC-INFLIGHT-003. An order the exchange **Accepted** kept its InFlightRegistry slot —
correctly, since it is resting on the book and a blind resubmit must stay blocked — but
was never handed to anything that could later discover it had filled or been cancelled.
`drain_reconcile_events()` releases a slot only on `is_exchange_final()`, so the slot
became unreleasable for the life of the process; 64 of them fail-closed every
subsequent submit. That violates the invariant the whole gate chain rests on: an
accepted request must eventually reach a terminal state.

### The configs, and what each one MUST report

| Config | Expected result |
|---|---|
| `inflight_lifecycle.cfg` | **No error found** — the current design |
| `inflight_lifecycle_untracked_bug.cfg` | **`NoLiveOrderIsUntracked` violated** — regression control |
| `inflight_lifecycle_liveness.cfg` | **No error found** — `EventualSlotRelease` holds |
| `inflight_lifecycle_saturation.cfg` | **No error found** — bound-saturation check, manual only |

```bash
cd formal
java -cp tools/tla2tools.jar tlc2.TLC -config inflight_lifecycle.cfg inflight_lifecycle.tla
```

**Why the control must fail.** `TrackAcceptedOrders = FALSE` reinstates the pre-audit
behaviour: `SubmitAccepted` takes a slot without pushing to `ToReconcileRing`. Since
`poll_once()` only ever sees what arrives on that ring, the order is stranded
immediately. If this config ever stops failing, the model has stopped discriminating
the defect it was written for and every clean run of the main config is worth
correspondingly less — same inversion discipline as `durable_log_recovery_buggy.cfg`
and the TSan negative controls.

### Recorded results (2026-08-08, TLC 2.19, Java 25)

| Config | States (distinct) | Depth | Result |
|---|---|---|---|
| main | 286,636 | 19 | no error |
| untracked_bug | — | 2 | `NoLiveOrderIsUntracked` violated ✓ |
| liveness | 12,825 | 15 | no error (`EventualSlotRelease` holds) |
| saturation | 29,110,403 | 28 | no error |

The regression control's counterexample is **two states deep** (Init → `SubmitAccepted`)
— the defect needed no crash, no concurrency and no unusual ordering to reach, which is
consistent with the runtime repro that found it.

**Saturation check**: main at `COIDs=3 / MaxSlots=2 / MaxQueryAttempts=2` → 286,636
states; saturation at `COIDs=4 / MaxQueryAttempts=3` → 29,110,403 states. A 101× growth
with violations still at zero, so the smaller bound is not masking anything. Note that
`MaxSlots` is deliberately NOT also raised: `COIDs=4 / MaxSlots=3 / MaxQueryAttempts=3`
exceeds 50M distinct states and buys no additional discrimination, given the
counterexample above is 2 states deep. Re-run this pair whenever the model changes.

### Still not modeled

The full-repository audit's three findings (EXEC-INFLIGHT-003, KEY-ROTATE-008,
MD-BOOK-002) are now all closed: `inflight_lifecycle.tla` above covers the first,
`key_rotation.tla` and `depth_snapshot_bootstrap.tla` below cover the other two. Each
was fixed in production code with unit-level regression tests first; the models exist
to exhaustively check the crash/interleaving windows those tests reach only by
construction.

---

## `key_rotation.tla` — two-step key rotation, crash safety (audit KEY-ROTATE-008)

The first of the two models that close this file's former "Still not modeled" list.
`rotate_active_key()` is a two-step DURABLE protocol
(`native/include/hengyuan/durable_audit_sink.hpp:502-551`): (1) append a `KeyRotated`
frame to the SIDECAR log plus the sidecar's own tip anchor — two separate fsyncs, each
independently crash-able; (2) re-anchor the MAIN log's tip under the new key — legally
skipped when the main log is empty. Only after both steps are durable does
`active_key_id_` flip. A crash between the two steps leaves the sidecar saying
"rotated to N" while the main tip anchor is still signed under the old key.

Recovery (`finalize_scan_with_anchor_check()`, lines 790-862) accepts that mismatch and
completes step 2 ONLY when all three of these hold — and only then:

- (a) the restart is configured with the NEW key,
- (b) the sidecar's last record proves old→new (note: the sidecar FRAME scan is what
  establishes `last_rotation_`, line 934; a torn sidecar anchor only sets
  `rotation_fenced_`, which gates future rotations, not the repair),
- (c) the main anchor is still signed by the OLD key.

Any other mismatch is Corrupt: the sink fences permanently and nothing is auto-repaired
(lines 843-845). The review checklist's parenthetical (that a torn sidecar anchor must
also force Corrupt) does NOT match the shipped code: the frame alone establishes the
proof the repair consults, so the model follows the code — a torn sidecar anchor plus
the (a)(b)(c) triple still repairs. The model's regression control is calibrated to the
code's actual rule.

`key_ring.hpp`'s retention lifecycle (audit KEY-RETIRE-009) is modeled as a separate
boot-level fact (`ring_keys`): a key that ever signed retained content must still be
loadable at recovery, or the scan fails closed — "the active key flipped" is not "the
old key is retired".

### The configs, and what each one MUST report

| Config | Expected result |
|---|---|
| `key_rotation.cfg` | **No error found** — the current design |
| `key_rotation_onestep_bug.cfg` | **`RepairOnlyOnProvenMismatch` violated** — regression control |
| `key_rotation_liveness.cfg` | **No error found** — `EventualConsistencyOrFenced` holds |

```bash
cd formal
java -cp tools/tla2tools.jar tlc2.TLC -config key_rotation.cfg key_rotation.tla
```

**Why the control must fail.** `RepairOnlyWhenProven = FALSE` reinstates the simpler
(but wrong) protocol the review explicitly warned against: recovery decides whether to
re-anchor from the main anchor's key_id alone — mismatch vs the configured key ⇒
rewrite — ignoring the sidecar proof entirely. That turns an operator
misconfiguration (restart configured with the new key while no rotation ever happened,
or a stale config after a completed one) into a silently "repaired" log instead of the
required fail-closed Corrupt + fence — exactly the unauthorized-identity-swap class of
confusion the sidecar consultation exists to prevent. If it ever stops failing, the
model has stopped discriminating the protection KEY-ROTATE-008 added, and every clean
run of the main config is worth correspondingly less — same inversion discipline as
`durable_log_recovery_buggy.cfg` and the TSan negative controls.

**Crash cuts explored.** The `Crash` action fires from every Running state, so TLC
reaches every cut exhaustively, including: before step 1 (nothing durable); between the
sidecar frame and the sidecar anchor (torn sidecar); between step 1 and step 2 (the
canonical interrupted rotation, repaired); inside step 2's anchor write (torn main
anchor, `"none"` → fail closed); after step 2 (rotation complete); and around an
empty-log rotation (step 2 legally skipped — recovery is Clean, never a repair).
Combined with the boot's nondeterministic choice of configured key and ring contents,
every (config, durable-state) mismatch combo is reached.

**Invariant-to-code map.**

| Invariant | Real code it pins |
|---|---|
| `RepairOnlyOnProvenMismatch` | the (a)(b)(c) gate at `durable_audit_sink.hpp:843-847`; negative controls `AnchorKeyMismatchNotProvenBySidecarIsStillCorrupt` / `NoRotationMeansAnchorKeyMismatchIsCorrupt` |
| `NoDataUnverifiableAfterRotation` | KEY-RETIRE-009's fail-closed lookups at lines 670/748/812 (`key_ring.hpp` `retire()`/`active_key()`); tests `ObservedKeyIdsReportsEveryKeyThatSignedTheLog` / `RetiringAnObservedKeyIsWhatBreaksRecovery` |
| `IoFailureFencesRotationOrSink` | the self-fencing failure branches at lines 519-523 / 528-532 / 541-545 |
| `FlipOnlyAfterStepsDurable` | the durable-before-flip ordering documented at lines 480-496 |
| `AnchorImpliesNonEmptyLog` | structural: the anchor is only ever written behind a frame |
| `EventualConsistencyOrFenced` (liveness) | recovery always lands in repair-consistent or fail-closed-fenced (lines 796-862) |

**The liveness fairness assumption, and why it is honest.** "A crash between the two
steps eventually restores a consistent state" is only checkable under (1) a bounded
crash budget (`MaxCrashes`, an action guard — never a `CONSTRAINT`: a pruned successor
set makes TLC's liveness checker treat stuttering as a legal infinite behavior, the
exact trap `durable_log_recovery_liveness.cfg`'s comment documents) and (2)
`WF_vars(RecoveryScan)`. That fairness corresponds to a real operating fact: a crashed
process is restarted by the supervisor, and `DurableAuditSink`'s constructor
unconditionally runs both recovery scans (`durable_audit_sink.hpp:320-331`), completing
an interrupted rotation's step 2 inside that same constructor (lines 746-754). The
model assumes the re-anchor I/O eventually succeeds; a transient failure returns
IoError and fences, and the next restart's scan re-attempts it — the same supervisor
loop.

### Recorded results (2026-08-09, TLC 2.19, Java 25)

| Config | States (distinct) | Depth | Exit | Result |
|---|---|---|---|---|
| main | 346 | 10 | 0 | no error |
| onestep_bug | 318 | — | 12 | `RepairOnlyOnProvenMismatch` violated ✓ |
| liveness | 346 | 10 | 0 | no error (`EventualConsistencyOrFenced` holds) |

The regression control's counterexample is `RecoveryScan(boot old) → AppendFirst →
Crash → RecoveryScan(boot new, unproven repair)` — the operator-misconfig path needs no
torn writes or exotic cuts to reach.

### Files

- `key_rotation.tla` — the model.
- `key_rotation*.cfg` — see the table above.

---

## `depth_snapshot_bootstrap.tla` — Binance depth snapshot bootstrap (audit MD-BOOK-002)

The second model closing this file's former "Still not modeled" list. `DepthManager`
(`native/include/hengyuan/depth_manager.hpp`) is a single-owner, synchronous,
in-memory state machine: Buffering → (REST snapshot) → Syncing → (replay) → Tracking,
with `start_buffering()` resync back to Buffering. This is NOT a crash-safety model —
there is no persistence and no concurrency here, and none is invented: the
`SnapshotRefreshGate` worker/mailbox (`snapshot_refresh_gate.hpp`) is a separate
subsystem whose own header defers TLA+ modeling of it to a future round, so the whole
fetch+apply cycle is abstracted to one atomic action.

The model is built on the real `U`/`u` window semantics of Binance depthUpdate events:
each event carries `[U, u]` (first/last update id covered), and the replay's continuity
rules (`apply_snapshot()`, lines 147-202) are modeled branch-for-branch: per-event
stale drop (`u <= lastUpdateId`), first-kept bridge check (`U <= lastUpdateId+1`), the
Tracking gap check (`U > last_applied_u + 1` ⇒ re-buffer the gap event itself), and
`OrderBook::apply_delta()`'s outcome never changing the control flow
(`record_apply_result()`, lines 210-221 — the sequence is consumed even on
OutsideWindow/InvalidInput).

### The configs, and what each one MUST report

| Config | Expected result |
|---|---|
| `depth_snapshot_bootstrap.cfg` | **No error found** — the current design |
| `depth_snapshot_bootstrap_drop_before_snapshot_bug.cfg` | **`TrackingImpliesBookConsistent` violated** — regression control #1 |
| `depth_snapshot_bootstrap_overflow_still_track_bug.cfg` | **`NoOverflowThenTracking` violated** — regression control #2 |
| `depth_snapshot_bootstrap_first_bridge_disabled_bug.cfg` | **`FirstBridgeConstraint` violated** — regression control #3 |
| `depth_snapshot_bootstrap_liveness.cfg` | **No error found** — `EventualBootstrap` holds |

```bash
cd formal
java -cp tools/tla2tools.jar tlc2.TLC -config depth_snapshot_bootstrap.cfg depth_snapshot_bootstrap.tla
```

### Why three configs must fail

- **`_drop_before_snapshot_bug`** (`BufferEventsInBuffering = FALSE`) reinstates the
  drop-before-snapshot behavior: events arriving while Buffering are discarded instead
  of buffered for replay. The real replay has NO mid-buffer continuity check after the
  first kept event (lines 172-197), so the hole is invisible to the machine itself:
  it enters Tracking on a book that diverges from a never-drop reference. The violated
  invariant is the bootstrap-complete consistency check (`TrackingImpliesBookConsistent`
  ≈ `book_consistent`); the protection mechanism disabled is the Buffering branch of
  `on_depth_event()` (lines 104-122, tests `BuffersEventsBeforeSnapshot` /
  `OverflowedBufferForcesResyncInsteadOfTracking`).
- **`_overflow_still_track_bug`** (`RejectSnapshotOnOverflow = FALSE`) reinstates
  applying a snapshot over a known-incomplete buffered prefix: the fail-closed overflow
  gate at lines 150-158 is disabled, so the machine enters Tracking with
  `buf_overflowed_` still set — a silent hole it will never notice. Violates
  `NoOverflowThenTracking` (test `OverflowedBufferForcesResyncInsteadOfTracking`).
- **`_first_bridge_disabled_bug`** (`CheckFirstBridge = FALSE`) reinstates entering
  Tracking without verifying `U <= lastUpdateId+1` on the first kept event — a book
  built across the snapshot/stream boundary gap. Violates `FirstBridgeConstraint`
  (lines 181-189, test `ResyncOnGapInBufferedEvents`).

If any of the three ever stops failing, the model has stopped discriminating that
protection, and every clean run of the main config is worth correspondingly less.

**Invariant-to-code map.**

| Invariant | Real code it pins |
|---|---|
| `NoOverflowThenTracking` | `apply_snapshot()`'s overflow rejection, `depth_manager.hpp:150-158` |
| `StaleIncrementsDropped` | the replay's per-event drop, lines 176-179 |
| `FirstBridgeConstraint` | the first-kept bridge check, lines 181-189 |
| `TrackingGapForcesRebuffer` | the Tracking gap branch incl. the re-buffered event itself, lines 124-133 |
| `SequenceAlwaysConsumedOnRejection` | `record_apply_result()` + the unconditional `last_applied_u_ = u`, lines 135-138, 210-221 |
| `TrackingImpliesBookConsistent` | the never-drop reference comparison (`book_consistent`, modeled as `~episode_dropped`) |
| `EventualBootstrap` (liveness) | the resync/fetch loop eventually lands in Tracking |

**The liveness fairness assumption, and why it is honest.** `EventualBootstrap` is
checked with `WF_vars(ApplySnapshot(S))` per snapshot value and a bounded delivery
budget (`MaxDeliveries`, an action guard — the same no-`CONSTRAINT` discipline as every
liveness config in this directory). The fairness corresponds to a real operating fact:
the hot thread polls `needs_snapshot()` every iteration and `SnapshotRefreshGate`
fetches asynchronously, retrying after each failure's finite `kCooldown`
(`snapshot_refresh_gate.hpp`) — so the fetch+apply cycle is eventually taken and
eventually succeeds, and every fetch-reject / bridge-resync cycle consumes the delivery
budget, so after finitely many cycles a fetch lands in Tracking.

### Recorded results (2026-08-09, TLC 2.19, Java 25)

| Config | States (distinct) | Depth | Exit | Result |
|---|---|---|---|---|
| main | 198,202 | 11 | 0 | no error |
| drop_before_snapshot_bug | 48 | — | 12 | `TrackingImpliesBookConsistent` violated ✓ |
| overflow_still_track_bug | 1,208 | — | 12 | `NoOverflowThenTracking` violated ✓ |
| first_bridge_disabled_bug | 1,160 | — | 12 | `FirstBridgeConstraint` violated ✓ |
| liveness | 198,202 | 11 | 0 | no error (`EventualBootstrap` holds) |

The drop-before-snapshot counterexample is four states deep (Init → two dropped
deliveries → snapshot applied over the incomplete prefix), matching how directly the
defect reaches a diverged book.

### Files

- `depth_snapshot_bootstrap.tla` — the model.
- `depth_snapshot_bootstrap*.cfg` — see the table above.

---

## `RoundDActual.tla` — CandidateLease / IntentStore's real public API (Round D)

Models the REAL, shipped Round D API (`native/include/hengyuan/compaction_lease.hpp`,
`compaction_intent_store.hpp`), not a generic file-lease design. Deliberately narrow:
`CreateGenesis` is the only filesystem write in the state space, and there is no
generalized "artifact name" anywhere -- matching the real API, whose one write method
takes no filename parameter at all (it always targets a compile-time-fixed literal).

**Why this one has three regression controls, not one.** Six external Architect
reviews rejected five successive designs before the shipped one (see
`compaction_lease.hpp`'s own top-of-file comment for the full history). Three of those
findings are safety properties with a real, reachable counterexample in an earlier
design, not style opinions -- exactly what `inflight_lifecycle.tla`'s section above
argues is worth a control: a MODEL SWITCH that reintroduces the rejected design and
MUST make the corresponding invariant fail.

### The configs, and what each one MUST report

| Config | Expected result |
|---|---|
| `RoundDActual.cfg` | **No error found** — the current (shipped) design |
| `RoundDActual_v3bug.cfg` | **`NeverWritesIntoWrongObject` violated** — regression control #1 |
| `RoundDActual_v4bug.cfg` | **`NoCapabilityUseAfterInvalidation` violated** — regression control #2 |
| `RoundDActual_v5bug.cfg` | **`NonOwnerReleaseNeverClearsHeld` violated** — regression control #3 |
| `RoundDActual_liveness.cfg` | **No error found** — `EventualResolution` holds |

```bash
cd formal
java -cp tools/tla2tools.jar tlc2.TLC -config RoundDActual.cfg RoundDActual.tla
```

### Why three configs must fail

- **`_v3bug`** (`HandleRelativeIo = FALSE`) reintroduces the design rejected in review
  v3: check identity by path, then separately open the artifact by path again. An
  external rename/recreate between the two steps redirects the write into a directory
  the caller no longer controls -- this is the TOCTOU finding that drove the entire
  v4+ handle-relative redesign. Counterexample: `Acquire → ExternalIdentityChange →
  CreateGenesis` (4 states).
- **`_v4bug`** (`HandleEncapsulated = FALSE`) reintroduces review v4's finding: a
  public accessor exposing the underlying handle let a caller hold a reference past
  the lease's own lifetime. Counterexample: `Acquire → BorrowHandle → ReleaseByOwner →
  UseHandleViaCapability` (5 states) -- the capability gets used after `held` already
  went false.
- **`_v5bug`** (`OwnerThreadCheckedOnRelease = FALSE`) reintroduces review v5's
  finding: `release()` with no owner-thread check, so any thread could clear `held`
  while the owner is still using it. Counterexample: `Acquire → ReleaseByNonOwner` (3
  states) -- the shortest of the three, matching how directly reachable the bug was.

### Recorded results (2026-08-09, TLC 2.19, Java 25)

| Config | States (distinct) | Depth | Result |
|---|---|---|---|
| main | 22 | 7 | no error |
| v3bug | 5 | 4 | `NeverWritesIntoWrongObject` violated ✓ |
| v4bug | 25 | 5 | `NoCapabilityUseAfterInvalidation` violated ✓ |
| v5bug | 5 | 3 | `NonOwnerReleaseNeverClearsHeld` violated ✓ |
| liveness | 22 | 7 | no error (`EventualResolution` holds) |

The entire state space is finite by construction (8 booleans + `createAttempts`
bounded by `MaxCreateAttempts`) -- no `CONSTRAINT` needed anywhere, unlike this file's
other three models, all of which track an unbounded sequence. No saturation check is
needed for the same reason: there is no bound to second-guess.

### What is deliberately NOT in this model

KeyRing pin/retire (a separate subsystem with its own real coverage --
`test_key_ring.cpp`'s `KeyRingDestroyedWithLivePinTerminates` death test already
exercises that fail-closed property directly, against a real `std::terminate()`, which
a TLA+ model would only restate); the `.x1`/`.xgc` phase-raise/GC state machine (Round
D never writes either -- see `RoundEFDesign.tla` below, a genuinely separate model with
no production traceability of its own); and cross-process mutual exclusion (an
OS-level guarantee already exercised for real by
`test_compaction_lease.cpp`'s `CrossProcessMutualExclusion` test against an actual
second process, which a single-process TLA+ model cannot add confidence to).

### Files

- `RoundDActual.tla` — the model.
- `RoundDActual*.cfg` — see the table above.

---

## `RoundEFDesign.tla` — future `.x1`/`.xgc` state machine (independent, no production traceability)

A genuinely separate model, not an extension of `RoundDActual.tla`. It formalizes
rules that already exist as real, unit-tested pure functions in
`native/include/hengyuan/compaction_intent_codec.hpp` (`walk_x1_chain_raw`,
`is_legal_candidate_id_transition`, `is_legal_cleanup_auth_flags`) but for which **no
production write path exists anywhere in this codebase yet** -- Round D deliberately
never calls any of them (see that file's own SCOPE comment).

This inverts the usual grounding direction: everywhere else in this directory, prose
spec grounding precedes the model (see the Scope note at the top of this file). Here,
tested CODE precedes the model, but there is no production BEHAVIOR to check the model
against yet -- so, unlike every other model in this directory, **it has no regression
control**. There is no historical incident to regress against. Do not add a "must
fail" config for it without a real one to point at.

### The config, and what it MUST report

| Config | Expected result |
|---|---|
| `RoundEFDesign.cfg` | **No error found** |
| `RoundEFDesign_liveness.cfg` | **No error found** — `EventuallyTerminal` holds |

```bash
cd formal
java -cp tools/tla2tools.jar tlc2.TLC -config RoundEFDesign.cfg RoundEFDesign.tla
```

### Recorded results (2026-08-09, TLC 2.19, Java 25)

| Config | States (distinct) | Depth | Result |
|---|---|---|---|
| main | 7 | 5 | no error |
| liveness | 7 | 5 | no error (`EventuallyTerminal` holds) |

A tiny, fully-enumerable state space (5 phases × 4 seq values × 2 idsBound × 2
gcAuthorized, most of it unreachable) -- no `CONSTRAINT` needed here either.

### Files

- `RoundEFDesign.tla` — the model.
- `RoundEFDesign*.cfg` — see the table above.

---

## `reconnect_sweep.tla` — the reconnect barrier and its sweep (private-stream migration M3a/M3b, design risk R9)

The pure-logic barrier (`reconnect_barrier.hpp`), the sweep transport between the hot thread and the reconcile thread
(`barrier_sweep.hpp`, `sweep_pump.hpp`, `order_tracker.hpp`'s `poll_once()` / `drain_reconcile_events()`), and the token
decision (`submit_readiness.hpp`'s `authorize()`), reduced to what two claims rest on. The design that makes them true is five
decisions; the model has one switch for each, and **a config that turns a switch off MUST fail** — that is what keeps the model
from proving nothing.

**What it checks**

- `ReconciledIsSwept`: when the barrier becomes Reconciled, every order the hot thread had admitted before that sweep's request
  was posted is either already published as resolved on the hot thread, or was confirmed still live by the sweep itself.
  Nothing the sweep needs to know can still be in transit or unknown.
- `TokensOnlyWhenReady`: a token is issued only while the barrier says Reconciled **and** the stream is connected on the
  generation the barrier swept.
- `TypeOK`; and the reachability probe `NoTokenIssued` (its config must fail) so the two claims are not vacuous.

**The five switches** (`TRUE` = the shipped design)

| Switch | `FALSE` means | Why the design has it |
|---|---|---|
| `TakeBeforeDrain` | `poll_once()` drains the ingress ring, then takes the request | an order sent before the request must be in the ring when the ring is drained |
| `MarkerInBand` | the `SweepDone` marker travels on a channel that is not ordered against the resolutions | FIFO puts the marker behind every resolution the sweep produced; a separate report ring would need a counter |
| `EpochChecked` | a report is honoured for any epoch | the answer to a sweep a later trouble event made obsolete must change nothing |
| `ObserveFirst` | `authorize()` decides from the barrier's last view | the stream can drop between the loop's last look and the decision |
| `DownOnDisconnect` | `observe()` ignores a session that is not connected | design R9: remove "disconnect -> Down" and the invariant must break |

### The configs, and what each one MUST report

| Config | Expected result |
|---|---|
| `reconnect_sweep.cfg` | **No error found** — the shipped design |
| `reconnect_sweep_bypass_fifo_bug.cfg` | **`ReconciledIsSwept` violated** — `MarkerInBand = FALSE` |
| `reconnect_sweep_drain_first_bug.cfg` | **`ReconciledIsSwept` violated** — `TakeBeforeDrain = FALSE` |
| `reconnect_sweep_any_epoch_bug.cfg` | **`ReconciledIsSwept` violated** — `EpochChecked = FALSE` |
| `reconnect_sweep_no_observe_bug.cfg` | **`TokensOnlyWhenReady` violated** — `ObserveFirst = FALSE` |
| `reconnect_sweep_no_down_bug.cfg` | **`TokensOnlyWhenReady` violated** — `DownOnDisconnect = FALSE` |
| `reconnect_sweep_probe.cfg` | **`NoTokenIssued` violated** — reachability probe |

```bash
cd formal
java -cp tools/tla2tools.jar tlc2.TLC -workers auto -config reconnect_sweep.cfg reconnect_sweep.tla
```

TLC exits `0` on success and `12` on an invariant violation, so CI inverts the check for the six expected-to-fail configs (the
"Model: reconnect_sweep" step of `.github/workflows/ci-spec-verification.yml`).

### Recorded results (2026-10-20, TLC 2.19, Java 25, 16 workers)

| Config | States (distinct) | Result |
|---|---|---|
| main | 5,859,744 (depth 41, 22 s) | no error — exhaustive |
| bypass_fifo | 10,233 | `ReconciledIsSwept` violated ✓ (10-state trace) |
| drain_first | 9,196 | `ReconciledIsSwept` violated ✓ (10-state trace) |
| any_epoch | 24,050 | `ReconciledIsSwept` violated ✓ (12-state trace) |
| no_observe | 12,610 | `TokensOnlyWhenReady` violated ✓ (10-state trace) |
| no_down | 11,500 | `TokensOnlyWhenReady` violated ✓ (11-state trace) |
| probe | 9,636 | `NoTokenIssued` violated ✓ (9-state trace) |

Bounds: 2 orders, 2 stream generations, 1 lost event per session, epochs up to 4, rings of 3 (events) and 2 (requests). The
epoch bound is a `CONSTRAINT`. CI runs the bound of 4; a one-off run with 5 was exhaustive too (14,986,498 distinct states,
depth 46, 56 s, no error), so the bound is not what keeps the model quiet. The five bug configs find their violation at depth
12–14 (the traces above), far inside either bound.

### What is deliberately NOT in this model

- Memory orders. Ring operations are sequentially consistent here; the release/acquire edges are what ThreadSanitizer
  (`test_sweep_concurrency` under `tools/wsl_verify.sh thread`) and the arm64 repeat run exercise.
- The escalated-to-operator count and the per-tick query budget (`test_order_tracker_sweep.cpp`): they change what a sweep
  reports and how long it takes, not the ordering the two claims rest on.
- Time. Timeouts and the account snapshot's freshness are nondeterministic; there is no liveness config, because "the barrier is
  eventually Reconciled" rests on exactly those two.

### Files

- `reconnect_sweep.tla` — the model.
- `reconnect_sweep*.cfg` — see the table above.

---

## `notsent_closure.tla` — the final send claim and the NotSent closure (Q23 slice 1, design `docs/NOTSENT_CLOSURE_DESIGN.md`)

The window between the durable `Prepared` frame (Gate 12d) and the first byte of the order request (`submit_port.call()`), which
task 1A.6 fills with a final authorization gate, and the durable `NotSent` frame that closes an order refused in that window (or
before it, for the Intent-only orphans of SAFE-07) **without** treating it as possibly on the wire. It reuses this directory's
conventions on purpose — non-atomic appends, the late fsync, the writer fence, per-order weak fairness — and is a separate module so
that `durable_log_recovery.tla` and its two regression controls stay exactly as they were. It is a model of the protocol; that the code
follows it is shown by the tests of the implementing slices (design §8), not here.

**The one refusal after the claim** (design §4.7, added 2026-12-26): the HTTP 429/418 freeze arrives while the port is still connecting,
and the port refuses before the first byte (`SubmitOutcome::NotSent`, closed with `never_sent::Reason::SendsFrozenAfterClaim`). `frozen` is
the in-memory freeze (`Freeze` and `FreezeExpires` at any time, wiped by a crash). `PortRefuse` takes a claimed order nothing was written
of to `PortRefused`; the order stays `Submitting` and keeps its slot, and `StartNotSent` then writes the closing frame through the same
non-atomic append as every other one. `Send` needs `~frozen`: the port's look at the freeze and the write are one step. `Claim` does
**not** test the freeze, because in the code the final gate's look at it is not atomic with the claim.

**What it checks** (the design config must satisfy all of them)

- `NotSentImpliesNeverCrossed`: a durable `NotSent` frame means the order was never sent. `ClosedNotSentIsTrue` / `ClosedNotSentIsDurable`:
  the same for the in-memory state, including the one recovery produces, and it always has a durable frame behind it.
- `ReleaseNeedsProof`: nothing is released without a durable closing frame (`NotSent` or an exchange `Outcome`).
- `PortRefusalKeepsOrder`: an order the port refused keeps its slot and is `Submitting` (after a restart: not yet recovered, or `Ambiguous`)
  until a closing frame is durable.
- `NoClaimUnderRevoke`, `SendRequiresClaim`, `ClaimRejectExclusive`: no claim while a revocation is latched, the only way to cross is a
  claim, and the decision is exclusive.
- `NoDoubleSend`, `SendImpliesDurablePrepared`: the two properties of `durable_log_recovery.tla`, re-proved with the new frame in play.
- `ReplayLegal`: per order the durable frame kinds are always a sequence replay accepts (a closing frame is last).
- `TerminalIsStable`, `FencedWriterMakesNoNewWrites` and three modeling-sanity invariants; liveness `EventualSettlement`.

**The nine switches** (`TRUE` = the design; **a config that turns one off MUST fail** — that is what keeps the model from proving nothing)

| Switch | `FALSE` means | Why the design has it |
|---|---|---|
| `AtomicClaim` | the revocation test and the claim are two steps | "seven independent loads and then a plain call" is not a proof (blueprint 5.9.2) |
| `ExclusiveDecision` | a plain store can overwrite a decision already taken | once claimed, an order may be on the wire: a revoker must lose, not rewrite |
| `FinalGateAfterPrepared` | a claim can be taken before the `Prepared` ACK | the gate is only worth anything where `Prepared` is already durable |
| `NoCompensationOnFailure` | `Failed` is read as "it did not happen" (revision 13's `AbortedPreSend`) | a `Failed` append may have landed; it fences, nothing else |
| `ReleaseAfterAck` | resources are released when the closing append is issued | release against a durable fact only |
| `SingleAttemptCoid` | a closed order goes back to `Intent` under the same id | a client-order-id is one attempt; a frame after `NotSent` is `Corrupt` |
| `RecoveryNeverClosesPrepared` | recovery reads `Prepared`-and-nothing-after as `NotSent` | only the incarnation that decided *not to send* may write `NotSent` |
| `RecoveryWaitsForWriter` | a successor scans before the predecessor's last write has landed or been lost | design assumption: the exclusive log open (`durable_log_store.hpp`) |
| `PortRefusalOnlyBeforeWrite` | the port can answer `NotSent` after the bytes left (e.g. the 429 that answers this very order is reported as a refusal by the freeze) | after the first byte the order may exist: `Ambiguous`, never `NotSent` |

**A tenth constant, `ReconcileConcludesAbsent`, is an assumption about the environment, not a design decision.** `FALSE` (the tree today):
reconciling an `Ambiguous` order can only ever end in "the exchange has it" — `query_order()` folds every answer that is not a positive
match, an unknown-order error included, into `QueryOutcome::Inconclusive`. The safety claims do not depend on it; progress does: an
order whose `Prepared` frame is the last durable frame and which the exchange never saw stays `Ambiguous` for ever (in the tree: R-10
quarantine, then escalated to the operator and counted as unresolved for the life of the process, blueprint L-46). Each of the two
assumptions (`RecoveryWaitsForWriter`, `ReconcileConcludesAbsent`) has a pair of configs: one that shows what still holds without it,
one that shows what breaks.

### The configs, and what each one MUST report

| Config | Expected result |
|---|---|
| `notsent_closure.cfg` | **No error found** — the design |
| `notsent_closure_liveness.cfg` | **No error found** — `EventualSettlement` holds |
| `notsent_closure_no_lock_safety.cfg` | **No error found** — `RecoveryWaitsForWriter = FALSE`, every invariant but `ReplayLegal` |
| `notsent_closure_no_absent_safety.cfg` | **No error found** — `ReconcileConcludesAbsent = FALSE`, every invariant of the design |
| `notsent_closure_saturation.cfg` | **No error found** — larger budgets, manual only |
| `notsent_closure_stale_claim_bug.cfg` | **`NoClaimUnderRevoke` violated** — `AtomicClaim = FALSE` |
| `notsent_closure_plain_revoke_bug.cfg` | **`NotSentImpliesNeverCrossed` violated** — `ExclusiveDecision = FALSE` |
| `notsent_closure_gate_before_prepared_bug.cfg` | **`SendImpliesDurablePrepared` violated** — `FinalGateAfterPrepared = FALSE` |
| `notsent_closure_failure_compensation_bug.cfg` | **`NoDoubleSend` violated** — `NoCompensationOnFailure = FALSE` |
| `notsent_closure_release_early_bug.cfg` | **`ReleaseNeedsProof` violated** — `ReleaseAfterAck = FALSE` |
| `notsent_closure_coid_reuse_bug.cfg` | **`NotSentImpliesNeverCrossed` violated** — `SingleAttemptCoid = FALSE` |
| `notsent_closure_recovery_closes_bug.cfg` | **`ClosedNotSentIsTrue` violated** — `RecoveryNeverClosesPrepared = FALSE` |
| `notsent_closure_no_lock_bug.cfg` | **`ReplayLegal` violated** — `RecoveryWaitsForWriter = FALSE` |
| `notsent_closure_port_refusal_after_write_bug.cfg` | **`NotSentImpliesNeverCrossed` violated** — `PortRefusalOnlyBeforeWrite = FALSE` |
| `notsent_closure_no_absent_liveness.cfg` | **`Temporal properties were violated`** (`EventualSettlement`, exit 13) — `ReconcileConcludesAbsent = FALSE` |
| `notsent_closure_probe.cfg` | **`NotSentNeverDurable` violated** — a `NotSent` frame can become durable |
| `notsent_closure_probe_late.cfg` | **`LateNotSentNeverLands` violated** — it can land after the caller was told `Failed` or died |
| `notsent_closure_probe_sent_revoked.cfg` | **`SentWhileRevokedNeverHappens` violated** — claim first, revoke second: in flight, no recall |
| `notsent_closure_probe_port_refused.cfg` | **`PortRefusalNeverClosed` violated** — an order refused by the port after its claim can be closed durably |
| `notsent_closure_probe_port_refused_lost.cfg` | **`PortRefusalNeverAmbiguous` violated** — its closing frame can be lost, and it then recovers as `Ambiguous` |

```bash
cd formal
java -cp tools/tla2tools.jar tlc2.TLC -workers auto -config notsent_closure.cfg notsent_closure.tla
```

TLC exits `0` on success and `12` on an invariant violation. `notsent_closure_liveness.cfg` has no `CONSTRAINT` line, deliberately (see the
traps above). CI (`.github/workflows/ci-spec-verification.yml`) runs four configs that must pass — design, liveness, no-lock safety,
no-absent safety — and fifteen that must fail; the no-absent liveness run fails with a temporal violation, exit 13, not an invariant.
Saturation is manual only.

### Recorded results (2026-12-26, TLC 2.19, Java 25, 8 workers)

| Config | States (distinct) | Result |
|---|---|---|
| main | 290,320 (depth 29) | no error — exhaustive |
| liveness | 290,320 (depth 29) | no error |
| no_lock_safety | 675,760 (depth 34) | no error |
| no_absent_safety | 96,896 (depth 28) | no error |
| no_absent_liveness | 44,502 | `EventualSettlement` violated ✓ (trace ending in a stuttering state: order 1 is `Ambiguous` — its `Prepared` landed late — and nothing can close it) |
| saturation | 824,776 (depth 33) | no error |
| stale_claim | 1,222 | `NoClaimUnderRevoke` violated ✓ (7-state trace) |
| plain_revoke | 4,315 | `NotSentImpliesNeverCrossed` violated ✓ (9) |
| gate_before_prepared | 156 | `SendImpliesDurablePrepared` violated ✓ (3) |
| failure_compensation | 79,336 | `NoDoubleSend` violated ✓ (14) |
| release_early | 149 | `ReleaseNeedsProof` violated ✓ (2) |
| coid_reuse | 2,465 | `NotSentImpliesNeverCrossed` violated ✓ (9) |
| recovery_closes | 1,765 | `ClosedNotSentIsTrue` violated ✓ (8: prepare, claim, send, crash, recover) |
| no_lock | 9,761 | `ReplayLegal` violated ✓ (11: a `NotSent` pending, crash, recover as `Ambiguous`, the `NotSent` lands, reconcile) |
| port_refusal_after_write | 6,149 | `NotSentImpliesNeverCrossed` violated ✓ (10: prepare, claim, **send**, freeze, refuse, the `NotSent` lands) |
| probe / probe_late / probe_sent_revoked | 197 / 270 / 765 | each violated ✓ (3 / 4 / 7) |
| probe_port_refused / probe_port_refused_lost | 2,813 / 1,977 | each violated ✓ (9 / 9: … claim, refuse, then the `NotSent` lands / crash, recover) |

The counts of the violating runs vary with worker scheduling (TLC stops at the first hit). Bounds: 2 orders,
2 crashes, 1 append failure, log length ≤ 7; saturation 3 / 2 / 9 grows the state count 2.8× with the violations still at zero.

Action coverage of the design run (`-coverage 1`, distinct : generated): `Freeze` 40,695 : 145,160, `FreezeExpires` 557 : 145,160,
`PortRefuse` 93 : 108, `Send` 90 : 108, `StartNotSent` 314 : 432. Only `ObserveRevoked` and `ClaimStale` are never taken, as they must be
(`AtomicClaim = TRUE`). With `Freeze` disabled the design run has 95,664 states, exactly the count recorded before the freeze was added
(2026-10-25): the freeze adds behavior and changes none.

### Mutation check

One-line mutations of the design actions, each run against the design config on a scratch copy (re-run 2026-12-26). Of the nine original
ones seven are killed, by the invariant that is meant to guard the line: `Claim` without `~revoked` (`NoClaimUnderRevoke`), `Send` without a
claim (`SendRequiresClaim`), `StartNotSent` without its decision guard (`NotSentImpliesNeverCrossed`), a second claim on the same order
(`NoDoubleSend`), no fence after a `Failed` append (`ReplayLegal`), `NetworkDeliver` without the `OutcomeLatched` guard
(`OutcomeMatchesGroundTruth`), recovery reading a durable `NotSent` as `Ambiguous` (`ReplayLegal`). Two survive and are equivalent: `Reject`
without `state = "Submitting"`, and `StartNotSentPre` without `decision = "None"` — in the design the other guard already implies them.

Nine more for the port's refusal. Six are killed: a refusal after `Send`, a refusal that had written after all, and a `Send` after the
refusal (`NotSentImpliesNeverCrossed` each); a refusal that closes the order in memory (`ClosedNotSentIsDurable`) or releases it
(`ReleaseNeedsProof`); a refusal nobody writes the closing frame for (`EventualSettlement`, liveness config). Three survive with the same
290,320 states and are equivalent here: `PortRefuse` without `frozen` and `Send` without `~frozen` (the freeze comes and goes at any time, so
neither guard removes a state — **this model does not prove that a freeze stops a request**, only what a refusal may be used for), and
`PortRefuse` without `state = "Submitting"` (a claim implies it).

### What is deliberately NOT in this model

- The frame layout and the v5 / v6 version rules (design §5): tested when they are implemented.
- The log / anchor / directory layers behind `landed` (one boolean, as in `durable_log_recovery.tla`; F.5's `Acked ⇒ LogCovers ∧
  AnchorCovers` and F.6 belong to PERF-01), more than one process (host fencing, task 6.7), an asynchronous writer with request ids and
  slot generations (PERF-01).
- The `Intent` frame and orphan accounting (SAFE-07): an order with no frame is simply `Intent` in memory.
- Time: one revocation latch stands for every reason the final gate can refuse, except the 429/418 freeze, which has its own variable.
- That a freeze stops requests, how long it lasts, or that it is lost on a restart (it is: `Crash` clears it). It also stops reconciliation
  queries in the code; `StartReconcile` does not wait for it, so `EventualSettlement` says nothing about the wait under a freeze.
- Any other failure after the claim (resolve, connect, TLS, a lost reply): the code records `Ambiguous`; that edge is not modeled.
- An attempt that recovers without any frame is `Dead` and is never resumed (a client-order-id is single-attempt).

### Files

- `notsent_closure.tla` — the model.
- `notsent_closure*.cfg` — see the table above.

---

## `operator_resolution.tla` — the operator's way back for an order nothing else can close (D5, design `docs/OPERATOR_RESOLUTION_DESIGN.md`)

An order has a durable `Prepared` frame and nothing after it; its process is gone; reconciliation can never answer "the exchange does not
have it" (`notsent_closure.tla`'s `ReconcileConcludesAbsent = FALSE`, the tree today); and the log cannot be edited. The design is an
**offline tool** the operator runs on the stopped host: it takes the log's exclusive lock, proves that the exchange has no such order **and
never will**, and appends one closing frame (`OrderOperatorResolved`, SUBMITPORT spec 6.5 item 4). Nothing it models is implemented.

**What makes "never will" provable.** A signed request is accepted only while `serverTime - timestamp <= recvWindow` (checked on arrival and
again before the matching engine). The sending process is dead before the tool holds the lock, so `Window` ticks after the lock (recvWindow
plus the bound on the process's clock offset) no request of that process can still be accepted; and a read of the exchange may trail its
true state by `Lag` ticks, so the evidence must be read `Lag` ticks past that. Time is **relative and saturating** (the age of a request,
of an acceptance, of the tool's lock), so the graph is finite without a time horizon and the liveness runs cannot "run out of time".

**What it checks** (the design config must satisfy all of them)

- `ClosedAbsentIsTrue`: a durable closing frame means the exchange never accepted the request — before the frame **or after it**.
- `ReplayLegal`, `ExclusiveHolds`, and three modeling-sanity invariants (`DeliveredOnlyIfSent`, `SentOnlyIfPrepared`,
  `OutcomeOnlyIfDelivered` — reconciliation closes only what the exchange has).
- Liveness `EventualSettlement`, under exactly these fairness assumptions: time advances; a process sends the order it prepared (or crashes);
  reconciliation matches what it can match; a Degraded process is stopped; the tool, once locked, reads, closes and unlocks; the operator walks away from a run only a bounded number
  of times (`MaxAborts`); and a dead process he is not holding down is restarted (**strong** fairness). The model's first liveness
  counterexample was exactly the missing last two: with an operator who aborts every run just before the closing frame, no design settles.

**The five design switches** (`TRUE` = the design; **a config that turns one off MUST fail**)

| Switch | `FALSE` means | Why the design has it |
|---|---|---|
| `ExclusiveOpen` | the tool can run beside a live process | the process may send after the tool has looked |
| `FenceFromLock` | the fence starts at a crash time the operator claims | the tool measures its own lock, it does not take his word |
| `FenceChecked` | no fence | the dead process's request may still be in flight |
| `LagAllowance` | the evidence read need not be `Lag` past the fence | a lagging read reports "absent" for a request accepted in the last moment of its window |
| `ChecksExchange` | the tool does not read the exchange | the operator's word would be enough to close an order that exists |

**Two assumptions about the environment** (named, a pair of configs each — one shows what still holds without it, one what breaks):

| Assumption | `FALSE` means | Configs |
|---|---|---|
| `OperatorPathExists` (FALSE today) | nothing can close an order the exchange never saw | `no_path_liveness` (must fail: `EventualSettlement`, exit 13) |
| `ReconcileResolvesExisting` | reconciliation cannot match an order the exchange has (a response that fails validation); the tool refuses it too — v1 closes only orders that provably left no position | `no_match_safety` (no error), `no_match_liveness` (must fail: the documented limit of v1) |

### The configs, and what each one MUST report

| Config | Expected result |
|---|---|
| `operator_resolution.cfg` | **No error found** — the design |
| `operator_resolution_liveness.cfg` | **No error found** — `EventualSettlement` holds |
| `operator_resolution_no_match_safety.cfg` | **No error found** — `ReconcileResolvesExisting = FALSE`, every invariant of the design |
| `operator_resolution_saturation.cfg` | **No error found** — wider window, longer lag, more crashes and aborts; manual only |
| `operator_resolution_no_exclusive_bug.cfg` | **`ClosedAbsentIsTrue` violated** — `ExclusiveOpen = FALSE` |
| `operator_resolution_no_fence_bug.cfg` | **`ClosedAbsentIsTrue` violated** — `FenceChecked = FALSE` |
| `operator_resolution_no_lag_bug.cfg` | **`ClosedAbsentIsTrue` violated** — `LagAllowance = FALSE` |
| `operator_resolution_claimed_crash_bug.cfg` | **`ClosedAbsentIsTrue` violated** — `FenceFromLock = FALSE` |
| `operator_resolution_no_check_bug.cfg` | **`ClosedAbsentIsTrue` violated** — `ChecksExchange = FALSE` |
| `operator_resolution_no_path_liveness.cfg` | **`Temporal properties were violated`** (`EventualSettlement`, exit 13) — `OperatorPathExists = FALSE` |
| `operator_resolution_no_match_liveness.cfg` | **`Temporal properties were violated`** (`EventualSettlement`, exit 13) — `ReconcileResolvesExisting = FALSE` |
| `operator_resolution_probe.cfg` | **`OpClosedNeverDurable` violated** — the tool can close an order |
| `operator_resolution_probe_sent.cfg` | **`ClosedSentUndeliveredNeverHappens` violated** — it can close an order whose request left and was never accepted (the case the fence exists for) |
| `operator_resolution_probe_present.cfg` | **`PresentVerdictNeverHappens` violated** — it can face an order the exchange has, and say so |

```bash
cd formal
java -cp tools/tla2tools.jar tlc2.TLC -workers auto -config operator_resolution.cfg operator_resolution.tla
```

TLC exits `0` on success, `12` on an invariant violation and `13` on a temporal one. None of this model's configs has a `CONSTRAINT` line
(time saturates), which is what keeps the liveness runs sound. **Not yet wired into `.github/workflows/ci-spec-verification.yml`** unless
the pull request that introduced this section says it is.

### Recorded results (2026-10-25, TLC 2.19, Java 25, 16 workers)

| Config | States (distinct) | Result |
|---|---|---|
| main | 39,248 (depth 25) | no error — exhaustive |
| liveness | 39,248 (depth 24) | no error (`EventualSettlement` holds) |
| no_match_safety | 23,888 (depth 25) | no error |
| saturation (window 3, lag 2, 2 crashes, 2 aborts) | 244,055 (depth 31) | no error |
| no_exclusive / no_fence / no_lag / claimed_crash / no_check | 42,021 / 2,457 / 8,305 / 9,508 / 8,450 | `ClosedAbsentIsTrue` violated ✓ (9 to 12-state traces) |
| no_path_liveness | 5,554 | `EventualSettlement` violated ✓ (a request that left and was lost: nobody can close it) |
| no_match_liveness | 23,888 | `EventualSettlement` violated ✓ (the tool closes the absent order, refuses the present one, which stays) |
| probe / probe_sent / probe_present | 6,145 / 7,377 / 1,341 | each violated ✓ |

The state counts of violating runs vary with worker scheduling (TLC stops at the first hit). Bounds: 2 orders, window 2, lag 1, 1 crash,
1 abort.

### Mutation check

Twelve one-line mutations of the design actions, each run against the design config on a scratch copy. Ten are killed, by the property that is
meant to guard the line: a stale request still accepted, evidence accepted when stale, the tool locking beside a live process, requests that
never age, an inverted read lag, an order sent that was never prepared, the operator's claimed offset honoured, a "read" that reads nothing, a
reconcile that closes what the exchange does not have (`OutcomeOnlyIfDelivered`, added because this mutant first survived), and a lock that
does not age (killed by the liveness config). Two survive and are equivalent in the design: a process starting while the tool holds the log
(the operator's hold-down already excludes it), and the tool closing an already-closed order (the evidence to do so can only come from a read of
an unresolved order, and the exclusive log keeps it so).

### What is deliberately NOT in this model

- The frame layout, the v6 rules and the reader's accept / refuse table (design §7).
- The non-atomic append and the late fsync (`notsent_closure.tla`): here an append is one step, and a lost closing append just leaves the order
  unresolved for a second run of the tool.
- The point query, the order list and the open-orders query as separate reads: they are one read here, whose only imperfection is its lag.
- Fills (v1 closes only orders that left no position), the order's symbol, a second sender of the same credentials (host fencing, task 6.7), and
  the exchange environment and account the evidence is read from (design §9 R-env: the log does not record them).

### Files

- `operator_resolution.tla` — the model.
- `operator_resolution*.cfg` — see the table above.

---

## `scope_approval.tla` — a signed scope in place of the per-order CONFIRM (R-25, design `docs/SCOPE_APPROVAL_DESIGN.md`)

The stateful part of the contract that would replace the operator's per-order confirmation (`OrderConfirmation`, Gate 11 of
`live_submit_orchestrator.hpp`) once it has passed its own acceptance: a grant the Owner signs on his own machine (serial number, absolute
expiry, a budget), the executor that installs it, charges orders against it and consumes it at the final send gate (task 1A.6,
`notsent_closure.tla`), and everything that can happen to that grant meanwhile — revocation, replacement by a newer grant, expiry, the kill latch,
a crash, a clock fault, the durable store being wiped. It reuses this directory's conventions (boolean switches, one must-fail config per
switch, reachability probes) and is a separate module. **Nothing it models is implemented**, and the per-order CONFIRM gate stays until the new
contract passes its own acceptance.

**What it checks** (the design config must satisfy all of them)

- `BudgetNeverExceeded`: the number of orders that may have crossed under one grant never exceeds its budget — across crashes, recovery,
  replayed grants and a wiped store.
- `NoClaimAfterRevokeAck`, `NoClaimUnderSuperseded`, `NoClaimUnderKilledScope`, `NoClaimWhileKilled`: once the Owner was told "revoked", once a
  newer grant is installed, once a kill latched while the grant was live, or while the kill latch is set, no new order is claimed under it.
- `NoClaimAfterExpiry`: no claim after the expiry instant, by TRUE time — not by what the executor believes.
- `ClosedImpliesNeverCrossed`: a charge is given back only against a proof that the order never crossed. `LiveGrantsAreSigned`: only what the
  Owner signed is ever live.
- Three structural invariants behind the above: `CrossedImpliesDurableCharge`, `MemoryCountsMatchOrders`, `HWMCoversStatuses`.

**The twelve switches** (`TRUE` = the design; **a config that turns one off MUST fail**)

| Switch | `FALSE` means | Why the design has it |
|---|---|---|
| `AtomicScopeClaim` | "is the grant still live?" and the claim are two steps | the same shape as `AtomicClaim` in `notsent_closure.tla`: a stale answer is not a proof |
| `ChargeBeforeClaim` | the charge is appended after the send | the charge rides on the `Prepared` frame: durable before any claim, no extra append |
| `RebuildFromLog` | after a restart the counters start from zero | recovery recomputes the used budget from the durable charges |
| `ChargeHeldUntilResolved` | a "leak guard" refunds an `Ambiguous` order | an order that may have filled must keep its charge until it is closed with proof |
| `ReplayGuard` | any validly signed grant installs | serial strictly above the durable high-water mark; a revocation raises the mark |
| `BindStore` | the grant does not name the store | a wiped store has a new identity and refuses the old grants |
| `LatestWins` | a newer grant does not retire the older | narrowing by re-signing must be effective |
| `RevokeAckAfterDurable` | "revoked" is reported as soon as memory has it | the Owner relies on the acknowledgement: it must be durable |
| `KillInvalidatesScope` | the kill latch only blocks claims | clearing the latch must not bring back a grant signed before the incident |
| `AbsoluteExpiry` | expiry becomes "valid for N", re-armed after a restart | the expiry is the instant the Owner signed |
| `RequireClockToken` | the expiry check uses the local clock when the token is invalid | fail closed on an untrusted clock |
| `PessimisticExpiry` | the raw reading is compared with the expiry | a valid token still allows a clock skew: use the upper bound |

**Environment assumptions, not switches**: A1 the signature scheme is sound; A2 a truncated durable log is detected by the tip anchor (a restore
of an older, internally consistent copy of the whole store is NOT detected — a declared limit, design §9); A3 the durable kill latch exists
(SAFE-04; the tree has an in-memory one); A4 one executor at a time (task 6.7); A5 the D5 tool certifies "never crossed" only for an order that
really never crossed.

### The configs, and what each one MUST report

| Config | Expected result |
|---|---|
| `scope_approval.cfg` | **No error found** — the design |
| `scope_approval_saturation.cfg` | **No error found** — two crashes instead of one, manual only |
| `scope_approval_stale_claim_bug.cfg` | **`NoClaimAfterRevokeAck` violated** — `AtomicScopeClaim = FALSE` |
| `scope_approval_late_charge_bug.cfg` | **`BudgetNeverExceeded` violated** — `ChargeBeforeClaim = FALSE` |
| `scope_approval_memory_counters_bug.cfg` | **`BudgetNeverExceeded` violated** — `RebuildFromLog = FALSE` |
| `scope_approval_leak_release_bug.cfg` | **`ClosedImpliesNeverCrossed` violated** — `ChargeHeldUntilResolved = FALSE` |
| `scope_approval_replay_bug.cfg` | **`NoClaimAfterRevokeAck` violated** — `ReplayGuard = FALSE` |
| `scope_approval_store_wipe_bug.cfg` | **`BudgetNeverExceeded` violated** — `BindStore = FALSE` |
| `scope_approval_old_scopes_bug.cfg` | **`NoClaimUnderSuperseded` violated** — `LatestWins = FALSE` |
| `scope_approval_early_revoke_ack_bug.cfg` | **`NoClaimAfterRevokeAck` violated** — `RevokeAckAfterDurable = FALSE` |
| `scope_approval_kill_resume_bug.cfg` | **`NoClaimUnderKilledScope` violated** — `KillInvalidatesScope = FALSE` |
| `scope_approval_restart_expiry_bug.cfg` | **`NoClaimAfterExpiry` violated** — `AbsoluteExpiry = FALSE` |
| `scope_approval_untrusted_clock_bug.cfg` | **`NoClaimAfterExpiry` violated** — `RequireClockToken = FALSE` |
| `scope_approval_skew_expiry_bug.cfg` | **`NoClaimAfterExpiry` violated** — `PessimisticExpiry = FALSE` |
| `scope_approval_probe.cfg` | **`SentNeverHappens` violated** — an order can be sent under a live grant |
| `scope_approval_probe_second.cfg` | **`SecondGrantSentNeverHappens` violated** — ... under the second grant (the Owner re-signed) |
| `scope_approval_probe_inflight.cfg` | **`SentThenRevokedNeverHappens` violated** — claim first, revoke second: in flight, no recall |
| `scope_approval_probe_refund.cfg` | **`NoRefundNeverHappens` violated** — a charge can be given back |
| `scope_approval_probe_recovered.cfg` | **`NoAmbiguousNeverHappens` violated** — an order can recover as `Ambiguous` and hold its charge |

```bash
cd formal
java -cp tools/tla2tools.jar tlc2.TLC -workers auto -config scope_approval.cfg scope_approval.tla
```

TLC exits `0` on success and `12` on an invariant violation. The model has no liveness config on purpose: a system that refuses everything
satisfies every invariant here, which is what the probes are for. Wired into `.github/workflows/ci-spec-verification.yml` (one run that must
pass, the design; seventeen that must fail; the saturation run is manual).

### Recorded results (2026-11-11, TLC 2.19, Java 25, 16 workers)

| Config | States (distinct) | Result |
|---|---|---|
| main | 4,185,049 (depth 40) | no error — exhaustive, 26 s |
| saturation | 13,057,720 (depth 42) | no error — 90 s |
| stale_claim | 15,520 | `NoClaimAfterRevokeAck` violated ✓ (11-state trace: observe, revoke durably, claim) |
| late_charge | 49,481 | `BudgetNeverExceeded` violated ✓ (11: claim, send, crash, recover, a second order) |
| memory_counters | 64,442 | `BudgetNeverExceeded` violated ✓ (13) |
| leak_release | 20,362 | `ClosedImpliesNeverCrossed` violated ✓ (10: claim, crash, recover as `Ambiguous`, the guard closes it) |
| replay | 35,965 | `NoClaimAfterRevokeAck` violated ✓ (10) |
| store_wipe | 258,469 | `BudgetNeverExceeded` violated ✓ (13: claim, crash, wipe, recover, the old grant installs again; with `NoClaimAfterRevokeAck` as the checked invariant it also reports the revoked grant that comes back) |
| old_scopes | 6,394 | `NoClaimUnderSuperseded` violated ✓ (9) |
| early_revoke_ack | 22,684 | `NoClaimAfterRevokeAck` violated ✓ (9: note in memory, told, crash, recover, claim) |
| kill_resume | 9,950 | `NoClaimUnderKilledScope` violated ✓ (8: kill, operator clears it, claim) |
| restart_expiry | 7,043 | `NoClaimAfterExpiry` violated ✓ (9) |
| untrusted_clock | 6,993 | `NoClaimAfterExpiry` violated ✓ (11) |
| skew_expiry | 5,500 | `NoClaimAfterExpiry` violated ✓ (9) |
| probe / second / inflight / refund / recovered | 4,425 / 8,040 / 20,023 / 2,034 / 5,332 | each violated ✓ (9 / 10 / 10 / 7 / 8) |

The CI step (JDK 21, the same `tla2tools.jar` v1.7.4) passed on PR #248, merged as `9208552` on 2026-11-12; the whole `L3` job (all 13 models) took about
4 min 44 s.

The counts of the violating runs vary with worker scheduling (TLC stops at the first hit). Bounds: 2 orders, 2 grant serials, 1 store wipe, 1 clock
fault, 1 kill, true time 0..3 with a skew of 1, 1 crash (the control configs allow 2, the saturation run 2).

### Mutation check

Twenty-two one-line mutations of the design actions, each run against the design config on a scratch copy. Eighteen are killed, by the invariant
that is meant to guard the line: a claim that ignores the kill latch (`NoClaimWhileKilled`); no budget check at admission, a charge recorded
against the wrong grant (`BudgetNeverExceeded`); recovery that treats revoked grants as live (`NoClaimAfterRevokeAck` or `NoClaimUnderSuperseded`,
whichever TLC reaches first), that forgets a charged order or counts a closed one (`MemoryCountsMatchOrders`); a revocation that does not raise
the high-water mark (`HWMCoversStatuses`); a kill that revokes in memory only (`NoClaimUnderKilledScope`); an install that accepts what the Owner
never signed (`LiveGrantsAreSigned`); an install that retires the higher serials, or only in memory (`NoClaimUnderSuperseded`); a D5 certification
without proof, or a closed client-order-id admitted again (`ClosedImpliesNeverCrossed`); a claim before the `Prepared` frame
(`CrossedImpliesDurableCharge`); no expiry check, or an expiry limit off by one (`NoClaimAfterExpiry` — the boundary is tight); a reservation or a
charge that is never given back (`MemoryCountsMatchOrders`, a leak in the safe direction that the strict counter equality still catches). Four
survive and are equivalent under the model's claims: the in-memory revocation mark no longer checked in `Live` (the Owner is told only after the
durable write, which also removes the grant from the live set, so the mark only shortens the window before the acknowledgement); a refusal at the
final gate that gives the charge back in memory without writing the durable `NotSent` (after a restart the order is `Ambiguous` and keeps its
charge: safe, only conservative); an install of a serial whose revocation is still being made durable (the revocation then finishes the job); a
wipe that keeps the old set of closed orders.

### What is deliberately NOT in this model

- The signature itself (a grant is valid iff the Owner signed it), the grant's static limits (symbol set, per-order cap, price deviation,
  exposure: pure functions of the order, no state), the frame layout, more than one executor (task 6.7).
- The decision word and the `NotSent` protocol (`notsent_closure.tla`): here a refused order is closed in one step. The non-atomic append and the
  late fsync likewise: a charge that lands late can only tighten the budget.
- The unit of the budget (the model counts orders; the code counts notional) and the clock itself (time is a small integer; `Skew` and the readings
  model the clock token, not the clock).
- Restoring an older, internally consistent copy of the whole store: not detectable by the executor, declared in design §9.

### Files

- `scope_approval.tla` — the model.
- `scope_approval*.cfg` — see the table above.

## SAFE-04 persistent kill switch and final submit claim

`kill_switch.tla` represents one persistent switch, one candidate token and one
request at a time. It groups Armed, Triggered and Latched as Restricted. It
distinguishes the publication of a restriction, the durable write and the
acknowledgement of that write. A restart starts a new generation with restricted
authorization, including when the most recent verified record is Normal. A claim
that precedes a restriction can complete as an in-flight request.

| Config | Expected TLC result |
|---|---|
| `kill_switch.cfg` | No error. A claim matches the current Normal publication and revision. Normal requires a durable reset in the current process. |
| `kill_switch_stale_check_bug.cfg` | `ClaimMatchesPublication` violated when a claim accepts an earlier readiness check. |
| `kill_switch_no_revision_bug.cfg` | `ClaimMatchesPublication` violated when a claim accepts a token issued before the revision changed. |
| `kill_switch_early_reset_bug.cfg` | `ResetRequiresDurableWrite` violated when the reset becomes visible before the write. |
| `kill_switch_restore_normal_bug.cfg` | `RestartRequiresNewReset` violated when recovery reopens a persisted Normal record. |
| `kill_switch_probe_reset.cfg` | `ClaimAfterResetIsUnreachable` violated. A reset and a fresh token can lead to a claim. |
| `kill_switch_probe_inflight.cfg` | `SendAfterRestrictionIsUnreachable` violated. A request that already claimed authorization can send after publication. |

TLC explored 1,348 distinct states through two process generations and revision
five. All six controls exited with code 12 and the listed invariant violation.
CI requires those exact results. The model treats an operator reset request as
already authorized, allows it only while restricted with revision capacity, and
assumes the meaning of a successful durable write. The
native CTest `KillSwitchProcessRecovery` exercises the filesystem records across
child-process exits before and after writing a restriction.
