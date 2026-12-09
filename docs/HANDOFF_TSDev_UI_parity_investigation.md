# Handoff -- TSDev UI parity investigation for WHServer VAS exhaustion

State at time of writing: 2026-12-08 repository worktree. This is an
investigation handoff, not an implementation plan and not authorization to
touch a live TradeStation machine. Its purpose is to determine whether genuine
TSDev UI-driven insertion has a materially smaller WHServer memory footprint
than `tsdev_cli`, and if so why.

Citations name stable sections and symbols rather than relying on line
numbers. The direct-batch baseline described below is the current
supervisor/hidden-worker implementation in `src/tsdev_cli.cpp`; verify the
checked-out code at execution time and record its hash/topology before the
first measured run.

Evidence labels used here:

- **PROVEN** -- directly measured or statically verified in the cited local
  source. The citation may still be scoped to the tested conditions.
- **INFERRED** -- interpretation of proven facts; not directly isolated.
- **OPEN** -- missing measurement or unresolved mechanism.
- **USER-REPORTED** -- field report; useful evidence, but not an instrumented
  measurement.

## 1. Problem statement and strategic objective

`WHServer.exe` is the shared out-of-process COM warehouse server used by
orlib20 clients including `tsdev_cli`, `TSDev.exe`, desktop/chart processes,
and other TradeStation components. It is a 32-bit non-LARGEADDRESSAWARE
process with a hard 2 GB user virtual-address-space (VAS) ceiling. The proven
fatal failure is `std::bad_alloc` near the ceiling; one field crash had
2047 MB used and 10 MB free. Once VAS is nearly exhausted, any later
server-side allocation can be the one that fails, so the crash site is not
necessarily the causal workload. See `docs/KNOWLEDGE_BASE.md` Sec. 15,
especially lines 413-420, and `docs/HANDOFF_WHServer_VAS_recovery.md` Sec.
1-2.2.

The shipped guard/recycle work is recovery, not prevention:

- Recycling resets VAS only by replacing the server process. It does not
  reduce the rate at which any client accumulates committed memory,
  reservations, or fragmentation. The only real VAS reset found was server
  death followed by SCM respawn (`docs/HANDOFF_WHServer_VAS_recovery.md`
  Sec. 2.4; `docs/KNOWLEDGE_BASE.md` Sec. 18 lines 454-463).
- Recycling cannot cleanly reset the server while foreign clients hold
  `m_nLock`. An attached client contributes process-lifetime lock references;
  the census therefore refuses when other clients are attached
  (`docs/KNOWLEDGE_BASE.md` Sec. 20-21). For desktop-simultaneous robustness,
  prevention/footprint reduction or a non-parity operational mitigation is
  still required.

The central question is:

> Does genuine `TSDev.exe` UI-driven insertion produce a materially smaller
> WHServer-side memory slope than `tsdev_cli` for the same item stream, or is
> the apparent difference explained by pacing, session shape, commit timing,
> server pre-aging, ambient clients, or measurement artifacts?

Strategic objective:

1. Measure first. Do not implement missing ordinals or broad "UI parity"
   before measurement.
2. If UI behavior is reproducibly better, isolate the smallest causal
   mechanism and then decide whether targeted emulation is justified.
3. If UI and CLI degrade comparably, do not fund broad ordinal parity;
   prioritize recovery, operational controls, and ambient-aging mitigation.
4. If pacing alone explains the difference, investigate pacing/backlog
   hygiene, while remembering that field servers often arrive pre-aged; pacing
   does not solve that baseline.

## 2. Current shipped baseline

### 2.1 Guard and thresholds

The batch and serve paths measure WHServer free user VAS with
`VirtualQueryEx` and track both total free bytes and the largest contiguous
free block. The implementation contract is `tsdev::measureVasFree()` in
`src/whserver_health.cpp`.

There are two threshold pairs (`docs/HANDOFF_WHServer_VAS_recovery.md` Sec.
8.3; `VasGuardConfig` in `src/tsdev_cli.cpp`):

- recycle trigger: default 256 MB total free or 64 MB largest free block;
- hard abort floor: default 64 MB total free or 32 MB largest free block.

The trigger is not a proven danger level. The observed death zone is around
10 MB free. Between trigger and floor a run can continue in-process when a
recycle is impossible or unauthorized. Below the floor the default RescueOnly
mode attempts the recycle boundary; explicit Off mode hard-aborts with exit
14. Do not weaken or bypass this guard in the investigation.

Guard coverage matters experimentally: batch operations are checked
pre-flight and between items; serve mutating requests are checked before
dispatch. Single-operation CLI subcommands are not equivalent long-running
guarded batch sessions. Sequential single-op stress therefore needs external
memory observation and conservative stopping rules (`runBatch`'s
`vasGuardCheck` and the `--whserver-*` usage text in `src/tsdev_cli.cpp`).

### 2.2 Recycle modes and engine

The recycle authorization is tri-state (`docs/HANDOFF_WHServer_VAS_recovery.md`
Sec. 8.4; `resolveRecycleMode()` in `src/tsdev_cli.cpp`):

- `RescueOnly` is the default: only a below-floor breach attempts the
  boundary; trigger-band breaches continue.
- `Full` is explicit `--recycle-whserver`: trigger-band and floor breaches
  may attempt the boundary.
- `Off` is explicit `--no-recycle-whserver`: no recycle rescue; below-floor
  hard abort.

Every mode is still census-gated. The engine sequence is quiesce, zombie
pre-check, optional bounded close, census, per-PID attach plus `ForceShutDown`,
full-death verification, then SCM respawn on the next activation. It never
uses `TerminateProcess` on WHServer (`docs/HANDOFF_WHServer_VAS_recovery.md`
Sec. 8.1; `tsdev::runWhserverRecycle()` in `src/whserver_recycle.cpp`).

### 2.3 Exit-18/19 boundary contract and current process topology

For a batch/serve boundary (`docs/HANDOFF_WHServer_VAS_recovery.md` Sec. 8.2;
`runBatch`, `runWhserverRecycleCli()`, `recycleDeferredResult()`, and
`runBatchSupervisor()` in `src/tsdev_cli.cpp`):

- exit 18 is the resume boundary. It can mean either a real recycle or a
  granted own-session defer. It is accompanied by boundary results and, for
  direct batch, a resume manifest path in the recycle event.
- exit 19 means the recycle/defer was refused and the batch aborts.
- exit 18/19 may be hidden inside a successful raw-CLI run: the authoritative
  evidence is the stderr event stream (`batch_aborted`,
  `whserver_recycled`, `whserver_recycle_refused`) plus WHServer PID
  continuity, not merely the final process exit code.
- A forwarded worker `whserver_recycled` event can name an intermediate
  manifest that the supervisor later supersedes and deletes. For manual
  continuation after a terminal exit-18, use the manifest named by the
  supervisor's final "to continue the remaining items" hint (equivalently,
  the manifest in the last recycle event for that invocation), not an earlier
  forwarded event.

Current raw direct-CLI batch topology is supervisor/hidden-worker:

1. The user-facing process performs validation/cache work and parses the
   manifest or directory once, but does not attach to the warehouse.
2. It launches sequential hidden same-binary workers on byte-exact canonical
   input segments (`runBatchSupervisor()`).
3. A worker performs the guarded batch. A worker exit-18 boundary is consumed
   by the supervisor, which starts the next worker at the first not-run
   marker while preserving logical item indexes and total.
4. The supervisor allows up to 3 internal continuations per direct
   invocation (`kMaxBatchRecycleContinuations`) and merges the segment
   results into one logical output array.
5. If that internal bound is exhausted, the supervisor still returns exit 18,
   emits the retained terminal manifest/manual hint, and preserves the
   pre-existing external resume contract. Python `_run_batch()` may then make
   additional manifest resubmissions up to its own `_MAX_RECYCLES` bound, so
   an operator/API caller should not describe the total continuation bound
   as simply "3". Each new invocation is again a supervised worker sequence.

`--batch-progress-control` remains on the legacy in-process direct path and
is not part of the supervisor topology or this experiment's CLI arms.

The Python client still owns the broker path:

- direct subprocess batches normally see the supervisor's merged logical
  result and final exit code; only a bounded-out direct supervisor returns
  exit 18 for `_run_batch()` to resume;
- serve broker batches continue to use the existing broker respawn/resubmit
  path on an exit-18 response; exit 19 aborts without respawn
  (`TsDevClient._run_batch()` and `_batch_serve()` in
  `src/tsdev_automation/client.py`).

One nuance: at the never-attached batch pre-flight site, a successful recycle
continues in-process because item 0's lazy attach will be a first activation
on the fresh server. There is no process boundary in that specific case, but
it is still a server replacement for measurement purposes.

### 2.4 Own-session defer versus foreign-client census refusal

These are different events and must not be conflated.

| Case | Meaning | Evidence/action |
|---|---|---|
| Attached own-session defer | The batch/serve worker has already attached a warehouse session. Its own process-lifetime `m_nLock` contribution makes a meaningful in-process zero-client census impossible. The boundary does **not** run the recycle engine. It first performs the bounded close, then exits gracefully with exit 18 and `reason=recycle_deferred_own_session`; the next never-attached worker can run the engine. | `recycleDeferredResult()` and `runBatch`'s between-items recycle branch in `src/tsdev_cli.cpp`; `docs/HANDOFF_WHServer_VAS_recovery.md` Sec. 8.1; `docs/KNOWLEDGE_BASE.md` Sec. 21. |
| Foreign-client census refusal | At a never-attached site the engine runs but cannot prove the required zero-client census. `census_lock` is positive evidence that a client-held object count remains. Above the hard floor, a `census_lock` refusal is converted into in-process continuation because memory is still survivable; below the floor it remains fail-closed and exits 19. Do not generalize this conversion to every refusal class. | `docs/HANDOFF_WHServer_VAS_recovery.md` Sec. 8.3; `vasRefuseAllowsContinue()` in `src/tsdev_cli.cpp`. |
| Close-stage refusal | A defer whose bounded close fails or times out is not a foreign-client finding. It means our own session may still be open; the result is exit 19 and terminate-self rather than graceful teardown. | `recycleDeferredResult()` and `runBatch`'s `recycleExit` path in `src/tsdev_cli.cpp`. |

A close-stage terminate-self can orphan the worker's process-lifetime `+7`
`m_nLock` contribution on WHServer for at least the observed 5.6-minute
rundown window. Do not respond by killing WHServer or by immediately starting
another mutation worker. Preserve evidence, close only controlled clients
gracefully, observe `m_nLock`/PID until clean release or natural reaping, and
escalate if foreign locks remain (`docs/KNOWLEDGE_BASE.md` Sec. 21).

### 2.5 Operation shapes relevant to the experiment

The CLI does not have one uniform mutation shape:

- `doUpsert()` first calls `findExistPos()`, then delegates to insert or
  modify (`src/tsdev_cli.cpp`).
- In batch and serve, insert/upsert pass `flushPerItem=false`; the warehouse
  remains open for the session lifetime (`runBatch`'s dispatch loop and the
  serve request path).
- In a single-item insert, `flushPerItem=true` and `closeWarehouse()` is
  called after post-verify validation (`doInsert()` in `src/tsdev_cli.cpp`).
- A single CLI process then exits. Under the current direct-batch topology,
  each hidden worker process remains attached for its assigned segment only;
  the never-attached supervisor itself does not attach to WHServer. A serve
  broker can remain attached for many operations.

These differences are not incidental. Prior tracing found different commit
behavior for single-op creates versus batch/modify operations (Sec. 3.2
below), so op shape is a required experimental control.

## 3. Evidence assessment

### 3.1 Evidence making TSDev UI parity a serious hypothesis

1. **PROVEN: the CLI modify/save path is not a complete ordinal-level copy of
   the TSDev UI save path.** Static and runtime analysis of the TSDev
   function-edit-save path found UI calls missing from the CLI path,
   including (`docs/KNOWLEDGE_BASE.md` Sec. 12):

   - `Ordinal_25` and `Ordinal_17`, which add/remove entries in a pending-save
     queue in `SHARE_WO`;
   - `Ordinal_56`, which resets an orlib20 private flag;
   - `Ordinal_10` and `Ordinal_71` in the category-gated post-verify block;
   - `Ordinal_68`, the targeted dependent-list/count query;
   - `FUN_004531A0`, an internal TSDev property/cache persistence step.

   This is evidence of behavioral non-parity. It is **not** proof that any of
   these calls reduce WHServer memory.

2. **PROVEN/SCOPED: the UI dependent-recalc shape differs from the CLI's
   legacy scan.** TSDev uses `Ordinal_68` and recursive per-dependent handling;
   the CLI's legacy reverse-dependent implementation scanned linked records
   across the library. That scan was identified as the dominant WHServer VAS
   consumer for strategy roots while being vacuous for category-0 strategies.
   Current production skips the scan for category-0 roots by default
   (`docs/KNOWLEDGE_BASE.md` Sec. 13; the traversal gate in
   `src/tsdev_lib.h`). Therefore current strategy batches may no longer pay
   the old scan
   cost. The scan hypothesis remains relevant to function roots and to any
   explicitly re-enabled legacy traversal, not as an assumed explanation of
   current strategy-batch behavior.

3. **USER-REPORTED, UNMEASURED: UI automation volume.** The user reports that
   TSDev UI automation inserted 500-1000+ strategies per session without VAS
   failures (`docs/HANDOFF_WHServer_VAS_recovery.md` Sec. 2.5;
   `docs/KNOWLEDGE_BASE.md` Sec. 18). This makes volume alone a weak
   explanation and justifies measuring UI behavior. It does not prove the UI
   is memory-neutral: the report is absence-of-visible-failure evidence, not a
   memory trace.

### 3.2 Evidence against assuming parity is the answer

1. **OPEN: TSDev UI per-op server cost has never been measured.** The prior
   handoff explicitly marks this as untested (`docs/HANDOFF_WHServer_VAS_recovery.md`
   Sec. 2.5 and Sec. 6 item 6).

2. **PROVEN but easy to overread: single-op CLI cost was near zero at coarse
   resolution.** Single exists/insert/verify/delete operations showed about
   zero measurable free-VAS delta at 0.01 MB resolution, plus about 30 MB
   one-time first-contact reservation on a fresh server
   (`docs/KNOWLEDGE_BASE.md` Sec. 18). A 100-op slope experiment saw about
   0 MB/item within +/-1.25 MB noise (`docs/HANDOFF_WHServer_VAS_recovery.md`
   Sec. 2.5). These measurements do not rule out smaller cumulative heap
   retention, fragmentation, or deferred commit bursts. A separate bookend
   observed roughly +0.085 MB/item committed ratchet, which is below easy
   per-op visual detection but large over hundreds of items
   (`docs/HANDOFF_WHServer_VAS_recovery.md` Sec. 2.5).

3. **INFERRED/OPEN: multi-day fill is unattributed.** Field aborts occurred on
   servers already carrying large multi-day, multi-client memory fill. The
   available evidence does not attribute that fill to tsdev_cli, TSDev,
   orchart, desktop, or another client (`docs/HANDOFF_WHServer_VAS_recovery.md`
   Sec. 1 and Sec. 2.5; `docs/KNOWLEDGE_BASE.md` Sec. 15).

4. **PROVEN/OPEN: deferred commit bursts are guard-invisible and their gating
   is unresolved.** Batch operations can leave dirty records that commit later
   in a burst outside the guarded client call. `FlushCache` was falsified as
   a reliable drain lever. Single-op creates, batch operations, modifies, and
   deletes do not have one commit schedule; cross-run variance is unexplained
   (`docs/KNOWLEDGE_BASE.md` Sec. 19;
   `docs/HANDOFF_WHServer_VAS_recovery.md` Sec. 7.1). A guard measurement
   taken immediately after an item can miss memory cost that arrives tens of
   seconds later.

5. **PROVEN observation, INFERRED driver and consequence:** an unidentified
   server-side enumeration loop of roughly 2,000-3,000 implementation calls/s
   (about 2,300/s in the KB summary) has been observed. It includes
   `get_ProgramById` walks, `ProgramsCountByType`, and QI churn. It appears
   with and without a backlog, stops at drain, and its driver, conditioning,
   and memory consequence are undiscriminated (`docs/KNOWLEDGE_BASE.md` Sec.
   19; `docs/HANDOFF_WHServer_VAS_recovery.md` Sec. 7.2). This may be
   independent of CLI/UI client shape.

6. **PROVEN measurement hazard: instrumentation distorts memory.** Frida
   buffering created hundreds of MB of phantom usage in WHServer during prior
   tracing. Instrumented absolute memory values are not server truth;
   post-detach values are more credible (`docs/KNOWLEDGE_BASE.md` Sec. 19;
   `docs/HANDOFF_WHServer_VAS_recovery.md` Sec. 4).

7. **PROVEN observation, INFERRED constraint: COM event count alone is not a
   memory model.** In one comparison a TSDev UI save fired more WHServer COM
   events than the then-current CLI modify (about 468 versus 141), mainly
   because of the post-verify block (`docs/KNOWLEDGE_BASE.md` Sec. 13). If
   the UI is indeed safer, it is not simply because it makes fewer COM calls.

## 4. Prioritized investigation program

### Priority 0 -- hard tooling prerequisites

Do not start the memory comparison until these exist. These are investigation
tools, not production feature work.

1. **External WHServer memory sampler -- missing, must be rebuilt.**
   Required measurements at each sample:

   - total free user-VAS bytes below `0x80000000`;
   - largest contiguous free block;
   - committed bytes in user VAS (sum of `MEM_COMMIT` regions, not only the
     working set);
   - private bytes (for example process private-byte performance data or
     `GetProcessMemoryInfo` private usage);
   - WHServer PID, process creation time, UTC timestamp, and a monotonic
     timestamp;
   - optional `m_nLock` at fixed VA `0x43f8a8` for the probed WHServer build,
     identity-gated before use (`docs/KNOWLEDGE_BASE.md` Sec. 20).

   The total-free/largest-free logic already has a production contract in
   `tsdev::measureVasFree()` (`src/whserver_health.cpp`). The sampler should
   be external and read-only. Suggested output is CSV or NDJSON with columns
   such as:

   ```text
   timestamp_utc,monotonic_ms,pid,process_start_utc,total_free_bytes,largest_free_bytes,committed_bytes,private_bytes,m_nlock,phase,item_index
   ```

   CSV mode must write the header exactly once and append each completed
   sample as one newline-terminated row. Do not emit partial rows on probe
   failure; write an explicit error row or omit the sample and record a gap in
   the run notes. `phase` and `item_index` may be blank when no marker is
   active. Equivalent NDJSON records are acceptable if they carry the same
   fields and append atomically at record granularity.

   The sampler harness must expose these protocol functions to every
   copy-paste runner:

   - `Assert-LatestVasSampleSafe -Label <context>` reads the latest complete
     sample and throws when the sample is missing/stale, exactly one WHServer
     PID is not present, or the measured server is at/below the conservative
     stop (total free <= 256 MB or largest free block <= 64 MB). Treat a
     sample as stale when it is older than the run's sampler-gap budget
     (initially 5 seconds), the same bound used by the run-validity rule
     below.
   - `Assert-FreshWhserverPid -Label <context> -NotPid <previousPid>` reads
     the latest complete sample and throws unless exactly one live WHServer
     PID is present, it differs from the supplied previous PID, and its
     process creation time is after the recorded prior-PID death/activation
     boundary. On success it returns the verified PID for assignment to the
     caller's epoch variable. Record the old process exit evidence
     separately; PID difference alone is necessary but not sufficient proof.

   Until these functions exist, the protocol commands below fail fast rather
   than silently skipping the safety/freshness gates.

   `tmp\whs_vas.ps1` and related prior harnesses are referenced in the old
   artifact index but are not present at time of writing. Do not assume they
   can be recovered.

2. **Passive server pin -- missing, must be rebuilt.** At time of writing
   `tmp\wh_hold.exe` and `tmp\wh_hold2.exe` do not exist. The contract is in
   `docs/HANDOFF_WHServer_VAS_recovery.md`: Sec. 2.6 gives the activation
   chain and COM IDs; Sec. 7.1 identifies the old tools as passive session
   pins; `docs/KNOWLEDGE_BASE.md` Sec. 17 gives the proven activation
   details. A pin must:

   - activate/bind an IWHouse reference through the same factory/WHouseEx
     chain;
   - issue no mutations and preferably no repeated warehouse queries;
   - hold the reference until told to exit;
   - exit gracefully so its lock references are released;
   - print enough state to prove it is attached.

   A passive WHouseEx hold was measured as +9 `m_nLock` at quiescence
   (`docs/KNOWLEDGE_BASE.md` Sec. 20). Treat that as instrumentation
   cost and keep it constant across arms.

   The pin bring-up must also measure what memory state the pin establishes.
   On a verified fresh WHServer PID, record memory before pin activation,
   after pin stabilization, after one fixed nonmutating orlib20 `exists`
   probe, and after one `list strategy` probe. This calibration reconciles
   two different prior observations that are easy to conflate: a fresh server
   had about 1899 MB free while a broker-warmed server settled near 1105 MB
   (orlib20 eager-commits about 1 GB at attach), yet single-operation probing
   also saw only about 30 MB of one-time first-contact reservation
   (`docs/KNOWLEDGE_BASE.md` Sec. 18 lines 455 and 460). These are not proven
   to be the same memory state. Do not assume the passive pin performs the
   full orlib20 client warmup. If the fixed probe does not remove the large
   first-mutation intercept, rebuild the primer as a dedicated nonmutating
   orlib20 open-warehouse probe before any decision-grade run.

3. **Genuine TSDev UI driver -- missing, must be obtained or rebuilt.** No
   checked-in tool currently performs genuine TSDev UI insertion. If the
   user's original UI automation harness is available, prefer it because it
   represents the reported field shape. Otherwise build a throwaway driver
   that launches/attaches to real `TSDev.exe`, drives real UI controls,
   menus, keyboard input, or UI Automation, waits for compile/save completion,
   detects dialogs, and records timestamps. It must not call orlib20,
   WHServer, or `tsdev_cli` to perform the mutation.

4. **Dialog/process audit tooling exists.** `tests/check_ts_state.ps1` records
   TS-related processes, `TSCrashReport.exe`, visible top-level windows, and
   error-like titles (`tests/check_ts_state.ps1`). Use it before
   and after every TS-touching phase. A human must read and handle the popup
   text; the script is an audit aid, not automatic popup handling.

### Priority 1 -- controlled memory-only A/B experiment

This is the first decisive experiment. It compares memory slopes without
Frida and without attempting root-cause implementation.

#### Runtime budget and go/no-go

Use a staged budget rather than attempting the full matrix blindly:

1. **Tooling gate:** build/self-test the sampler, passive pin, and UI driver;
   complete the P1/P2 preparation epochs and priming gate. No measured arm
   starts before this passes.
2. **Smoke cycle:** one N=20 fresh-primed run for each of A, B, C, D, plus
   the required Z0/ZC controls if the harness can produce them in the same
   authorized window. Set `$N = 20` in the Step-2 fixture block for this
   cycle (or generate a separate smoke `$work` directory); do not silently
   mix smoke and decision manifests. This validates naming, cadence capture,
   cleanup, sampler continuity, and UI completion detection. Smoke data is
   exploratory, not slope evidence.
3. **Decision cycle:** only after a clean smoke cycle, run the N=100
   fresh-primed paired repeats described below, at least 3 per arm. Keep one
   paired repeat (mutation plus its controls) atomic within a working window
   where possible.
4. **Warmed-primed branch:** run only if fresh-primed results are clean and
   either show a material difference or are statistically ambiguous because
   baseline warmth plausibly explains ordering. Do not run warmed repeats in
   parallel with unresolved tooling/validity problems.
5. **Stop conditions:** stop the investigation after two failed preparation
   gates, two UI-driver runs that cannot reliably complete/detect item state,
   or one authorized TS-touching session's agreed time cap (record the cap in
   the run authorization; do not invent one mid-run). Stop earlier if the
   conservative memory stop, dialogs, or environment contamination occurs.
   Preserve partial data and report a concrete blocker rather than repeating
   indefinitely.

#### Arms

| Arm | Operation shape | Purpose |
|---|---|---|
| A. CLI batch-upsert | One elevated direct `tsdev_cli --json batch-upsert <manifest>` invocation using the pinned binary and the verified then-current direct-batch process topology (`flushPerItem=false` in the batch worker). | Measure the field-relevant CLI batch path. |
| B. Sequential single-op CLI | One elevated pinned-binary `tsdev_cli --json upsert <type> <name> <source>` process per item, no intentional delay. | Isolate batch/session shape from per-process single-op shape. |
| C. Genuine TSDev UI insertion | Real TSDev UI creates and compiles the same unique strategy items. No orlib20/tsdev_cli mutation path. | Measure the hypothesized reference behavior. |
| D. UI-cadence-matched CLI operations | Same as B, but after each operation inject `max(0, target_ui_start_to_start - observed_cli_duration)` so the achieved start-to-start cadence replays the measured UI cadence distribution. | Isolate pacing while holding CLI op shape and process shape close to B. |
| Z0. TSDev-closed zero-mutation control | Same fresh/primed server preparation, pin, sampler, and matched wall-clock duration, with TSDev closed and no warehouse mutations. | Measure autonomous server/pin/time drift. |
| ZC. TSDev-open zero-mutation control | Same preparation and duration as arm C, with TSDev open in the same warehouse-attached idle state but no item mutations. | Separate TSDev ambient/startup churn from UI insertion cost. |

Controls and interpretations:

- Use unique names so the upsert existence probe branches to insert. The CLI
  arms still pay the upsert `findExistPos()` branch; the UI arm is insertion,
  not upsert. This mismatch is deliberate in the production comparison but
  must be remembered in interpretation. If a slope difference appears, run
  the op-shape follow-up in Sec. 6 before assigning cause.
- Use strategy items with no dependencies. This intentionally avoids the
  legacy reverse-dependent scan because category-0 traversal is skipped by
  default. Therefore the experiment measures current production behavior, not
  the historical scan defect.
- Use the same byte length and equivalent valid source body for every item.
  Keep each source below the exact-65535-byte orlib20 boundary; strict UTF-8
  is enforced (`docs/KNOWLEDGE_BASE.md` Sec. 26).
- Initial screening size: N=100 items per run. Because near-zero per-op slopes
  can hide below noise, any negative or borderline result needs an N=300
  confirmation run before broad conclusions.
- Repeats: at least 3 independent repeats per arm per server-baseline class
  because commit/drain behavior varies across runs
  (`docs/HANDOFF_WHServer_VAS_recovery.md` Sec. 7.1 lines 386-388). Randomize
  or rotate arm order and record it.
- Decision-grade server epochs:
  - Every decision-grade repeat, including warmed/aged repeats and both
    zero-mutation controls, starts from a verified fresh WHServer PID reached
    through graceful client release and natural self-reap. "Verified" means
    the previous preparation/experiment PID is fully dead before the next
    activation and the new activation has a different PID. If this cannot be
    obtained because ambient or orphaned clients keep a server alive, mark a
    fresh decision-grade run unavailable/invalid. Do not reuse a server that
    carries prior experiment history, and do not force-kill WHServer to
    manufacture freshness.
  - **Fresh-primed:** verified fresh PID -> passive pin -> fixed nonmutating
    warehouse primer -> stabilization -> arm-specific setup -> `pre`. This is
    the only decision-grade "fresh" baseline. A truly unprimed fresh-server
    run is exploratory intercept evidence only and is non-decision-grade for
    the A/B slope comparison.
  - **Warmed-primed:** the same verified fresh-PID start and primer, followed
    by the fixed warm-up stream, delete, and pinned idle aging window
    (initially 10 minutes after the last warm-up operation). Initial fixed
    warm-up shape: 100 same-size strategies with a unique generated first-use
    stream prefix for that repeat, inserted by one batch-upsert and removed by
    one batch-delete. This is not
    multi-day field aging and is deliberately CLI-shaped unless a better
    neutral warmer is found. It tests sensitivity to non-fresh server state;
    it does not solve attribution.
- Standard priming and intercept handling:
  - The default primer is one fixed absent-name, nonmutating
    `tsdev_cli exists strategy <probe-name>` invocation using the pinned CLI,
    followed by graceful process exit. It is identical in every arm/repeat.
    The probe name must not collide with a real item.
  - Priority-0/prep calibration must establish what the passive pin alone
    changes and what the primer changes. Record pin-only, primer, and
    arm-specific setup deltas as intercept/state covariates. Never divide a
    first-contact or startup intercept into the per-item slope. If a large
    first-mutation step remains after this primer, either rebuild a dedicated
    nonmutating open-warehouse primer or model/exclude the first mutation as
    an intercept; in either case the run is not decision-grade until the
    priming contract is validated.
  - Do not treat the approximately 30 MB first-contact reservation and the
    roughly 1899 MB-fresh versus 1105 MB broker-warmed observations as one
    already-understood quantity. They are prior evidence of distinct or
    incompletely separated states (`docs/KNOWLEDGE_BASE.md` Sec. 18 lines
    455 and 460) and must be measured in the current harness.
- Arm-C `pre` means warehouse-attached TSDev idle, not merely `TSDev.exe`
  process start. Operationally: after the standard primer, start TSDev and
  drive only the nonmutating navigation needed to reach the same library /
  new-strategy insertion readiness used by the UI driver; no item is created,
  saved, or compiled. The state is valid only when the main UI is ready, no
  modal/progress/error/crash surface is present, memory is stable within
  sampler noise for 30 seconds, and there is positive evidence of warehouse
  attachment (for example a stable incremental lock/connection state under
  the controlled process topology or an equivalent driver-observable library
  state). Record the post-primer-to-TSDev-idle memory delta separately. If
  warehouse attachment cannot be evidenced, mark the run non-decision-grade.
- TSDev startup is part of arm C's environment but not part of the insertion
  stream. Do not compare absolute `pre` VAS across arms as if startup shape
  were controlled; compare incremental post-baseline, control-adjusted
  slopes.
- Zero-mutation time controls are mandatory because server churn is
  autonomous. Pair every mutation repeat with an interleaved Z0 control on
  the same baseline class and matched wall-clock duration. Pair every arm-C
  repeat additionally with an interleaved ZC control. Randomize whether the
  mutation or control member of a pair comes first when duration calibration
  permits; otherwise alternate pair order and record the achieved duration
  mismatch. A result is not decision-grade if control drift is large enough
  to materially alter the sign or ordering of the raw mutation-arm slopes.
- Server pinning: keep the passive pin attached for the entire run and the
  post-run idle window in all mutation and control arms. This is necessary
  because WHServer self-reaps about 6 seconds after sustained `m_nLock==0`
  (`docs/KNOWLEDGE_BASE.md` Sec. 20 lines 483-485), while batch drains can be
  delayed around 60 seconds or longer and pulse cadence has ranged from
  19.7 to 116.1 seconds (`docs/KNOWLEDGE_BASE.md` Sec. 19 lines 469-473).
  The pin is a controlled foreign client and may affect behavior; it is
  constant across arms, but absolute field translation requires a later
  unpinned confirmation. It will also look like a foreign client to the
  guard/census. That is acceptable for a memory-only experiment because it
  prevents an unnoticed server replacement, but a below-floor boundary is
  expected to stop rather than recycle; treat it as end-of-run data. If a
  shorter pin is ever used, it must at minimum be attached before the final
  mutation finishes or inside the approximately 6-second self-reap window,
  and the attachment itself must be treated as a contamination event.
- Do not recycle WHServer between operations within a measured run. If the
  PID changes or an exit-18/19/14 boundary occurs, stop that run, preserve
  data, and mark it incomplete for slope comparison.
- Preparation and arms B/D use sequential single-op CLI operations that do
  not have the long-running batch guard. Use a conservative measurement stop
  for that unguarded work: before each further single-op mutation, stop if
  measured total free is at or below 256 MB or largest free block is at or
  below 64 MB. This is the recycle-trigger pair used as a safety stop, not a
  proven danger threshold. Do not weaken or bypass the production guard.

#### Primary measurements

Compute per run:

- immediate post-run and post-idle raw net total-free-VAS loss:
  `pre_total_free - post_total_free` (not yet divided by N);
- raw largest-contiguous-free-block loss;
- raw committed-byte growth;
- raw private-byte growth;
- the same four raw quantities for the matched zero-mutation control, with
  control active duration recorded and no division by item count;
- control-adjusted mutation excess, for example:
  `excess_free_loss = mutation_free_loss - matched_control_free_loss`;
  divide the excess by N only after confirming the mutation and control
  durations are matched closely enough for the comparison;
- priming/setup intercepts: pin-only delta, primer delta, TSDev-idle delta,
  and warm-up/aging delta. Report them separately; never allocate them to
  per-item slope;
- peak transient memory use and time of peak;
- item cadence: wall-clock items/minute, per-item duration,
  completion-to-next-start idle gaps, and start-to-start intervals;
- for arm D, the distribution overlap between achieved CLI start-to-start
  intervals and measured UI start-to-start intervals;
- post-idle deltas at 0, 60, 120, and 240 seconds after the final mutation
  or after the matched control duration;
- whether a deferred burst occurred in the idle window (initially inferred
  from memory step changes and later correlated with counters if needed);
- server PID continuity, verified fresh-start evidence, primer validation
  status, and pin health.

Report individual runs, not only averages. Cross-run variance is part of the
phenomenon. Label any unprimed, unpinned, non-fresh-start, or
no-control result exploratory rather than decision-grade.

### 4.1 First-experiment protocol

The protocol is copy-paste actionable for fixture generation and the CLI arms.
The memory sampler, passive pin, and genuine UI driver are absent at time of
writing, so the full experiment is blocked until they are rebuilt/obtained as
specified in Priority 0. Do not substitute ad-hoc unmeasured observation and
call it the A/B experiment.

Steps 2-9 share PowerShell variables and the `New-VasStreamManifests` function.
Run them in one elevated PowerShell session for a series. If that session is
lost, do not guess stream-counter state or reuse partially generated names;
start a new `$runId`/work directory or explicitly reconstruct and revalidate
the saved state before continuing.

#### Step 1 -- environment, authorization, build, and topology record

1. Obtain explicit user authorization for live TS-touching investigation, or
   use a non-live/test machine. The live-verification freeze is in
   `docs/HANDOFF_WHServer_VAS_recovery.md` Sec. 4 lines 262-273 and Sec. 7.3.
2. Prefer a controlled window with the TradeStation desktop/chart clients
   closed. For arms C and ZC, `TSDev.exe` itself must of course be open, but
   desktop chart/orchart clients should remain closed where possible.
3. Use an elevated PowerShell for direct `tsdev_cli` operations.
4. Build the current production CLI so `dist\tsdev_cli.exe` is current:

   ```powershell
   cmake --build build --config Release --target tsdev_cli
   ```

   If `cmake` is not on PATH in the shell, use the machine's Visual Studio
   Build Tools CMake path rather than inventing a different build system.
5. Record repository state without modifying it:

   ```powershell
   git rev-parse HEAD
   git status --short
   ```

6. Before defining arm A, inspect the checked-out `src/tsdev_cli.cpp` batch
   implementation and record the exact direct-batch process topology in the
   run notes: whether the batch runs in-process or through the current
   `runBatchSupervisor()`/hidden-worker arrangement, how many client
   processes may attach to WHServer, and whether raw direct CLI
   automatically continues an exit-18 boundary or merely emits a resume
   manifest/command. Do not rely on the older statement that raw direct CLI
   never continues. If the topology cannot be established, arm A is
   exploratory rather than decision-grade.
7. Do not run any command that can activate or touch WHServer yet. Fixture
   generation, hashing, `--version`, source inspection, and process/window
   enumeration are preparation; `list`, `exists`, insert/upsert/delete, batch
   operations, and launching TSDev are TS-touching for this protocol.

#### Step 2 -- generate fixtures and pin the CLI binary (no TS contact)

Run from the repository root. This creates equivalent ASCII item streams and
sources of roughly 40 KB. The executable strategy body is the minimal body
already used by `tests/test_stress_batch.cpp`; comment padding
only controls size and carries no metadata meaning.

Use fresh, same-length names for each arm/repeat rather than re-inserting the
same names after deletion. Reusing names would turn later arms into
second-create operations with unknown server/cache history. The source bytes
remain matched; only the warehouse names differ by fixed-width stream tokens.
If exact-name reuse is itself in question, treat it as a separate controlled
branch, not as the first A/B result.

```powershell
$ErrorActionPreference = 'Stop'
$repo = 'D:\tsdev_automation'
Set-Location $repo

$N = 100
$runId = Get-Date -Format 'yyyyMMddHHmmss'
$prefix = "TsVasP$runId"
$work = Join-Path $repo "tmp\vas_parity_$runId"
$srcDir = Join-Path $work 'src'
New-Item -ItemType Directory -Force $srcDir | Out-Null

$templateUpsert = Join-Path $work 'upsert.template.manifest'
$templateDelete = Join-Path $work 'delete.template.manifest'
$utf8NoBom = New-Object -TypeName System.Text.UTF8Encoding -ArgumentList $false
$asciiEncoding = New-Object -TypeName System.Text.ASCIIEncoding

# PowerShell 5.1's native `>`/`2>` file redirection can write UTF-16. Capture
# streams in memory and write them explicitly as ASCII so the same snippets
# produce the same artifact encoding under powershell.exe 5.1 and pwsh 7.
function Write-AsciiLines {
    param(
        [Parameter(Mandatory=$true)][string]$Path,
        [AllowNull()][object[]]$Lines
    )
    [System.IO.File]::WriteAllLines($Path, [string[]]@($Lines | ForEach-Object { "$_" }), $asciiEncoding)
}

function Add-AsciiLines {
    param(
        [Parameter(Mandatory=$true)][string]$Path,
        [AllowNull()][object[]]$Lines
    )
    [System.IO.File]::AppendAllLines($Path, [string[]]@($Lines | ForEach-Object { "$_" }), $asciiEncoding)
}

function Invoke-NativeLogged {
    param(
        [Parameter(Mandatory=$true)][string]$FilePath,
        [Parameter(Mandatory=$true,ValueFromRemainingArguments=$true)][object[]]$Arguments
    )
    # PowerShell 5.1 turns merged native stderr lines into ErrorRecords. Keep
    # the session-level EAP='Stop', but scope native stderr merging to Continue
    # so an ordinary diagnostic line does not abort the protocol.
    $oldEap = $ErrorActionPreference
    try {
        $ErrorActionPreference = 'Continue'
        $native = @(& $FilePath @Arguments 2>&1)
        $rc = $LASTEXITCODE
    } finally {
        $ErrorActionPreference = $oldEap
    }
    $stdout = @($native | Where-Object { -not ($_ -is [System.Management.Automation.ErrorRecord]) })
    $stderr = @($native | Where-Object { $_ -is [System.Management.Automation.ErrorRecord] } | ForEach-Object {
        $message = if ($null -ne $_.Exception) { $_.Exception.Message } else { "$_" }
        $message -replace '^RemoteException:\s*', ''
    })
    [pscustomobject]@{ ExitCode = $rc; Stdout = $stdout; Stderr = $stderr }
}

$padLine = '{ ' + ('x' * 72) + ' }'
$padding = ($padLine + "`r`n") * 500

for ($i = 1; $i -le $N; $i++) {
    $name = '{0}_{1:D4}' -f $prefix, $i
    $indexComment = '{ item ' + ('{0:D4}' -f $i) + ' }'
    $source = "Inputs: Length(10);`r`n" +
              "If Close > Average(Close, Length) Then Buy next bar at Market;`r`n" +
              $indexComment + "`r`n" + $padding
    $path = Join-Path $srcDir ($name + '.el')
    [System.IO.File]::WriteAllText($path, $source, $utf8NoBom)
    $len = (Get-Item $path).Length
    if ($len -ge 65535) { throw "source too large for experiment: $path length=$len" }
    Add-Content -Encoding Ascii $templateUpsert "strategy $name $path"
    Add-Content -Encoding Ascii $templateDelete "strategy $name"
}

# Create first-use warehouse names on demand for every arm/repeat/baseline and
# every warm-up. Warehouse deletion does not make a later create with the same
# name a first-use create in the persistent store, so do not reuse names across
# repeats even though every measured server process starts fresh. S00001-style
# tokens are fixed width, keeping all generated stream names the same length.
$script:streamCounter = 0
function New-VasStreamManifests {
    param([Parameter(Mandatory=$true)][string]$Kind)
    $script:streamCounter += 1
    $token = 'S{0:D5}' -f $script:streamCounter
    $streamPrefix = 'TsVas' + $token + $runId
    $upsert = Join-Path $work ("upsert." + $Kind + ".manifest")
    $delete = Join-Path $work ("delete." + $Kind + ".manifest")
    if ((Test-Path $upsert) -or (Test-Path $delete)) {
        throw "stream kind is not unique: $Kind"
    }
    foreach ($line in Get-Content -Encoding Ascii $templateUpsert) {
        $parts = $line -split '\s+',3
        $streamName = $parts[1].Replace($prefix, $streamPrefix)
        Add-Content -Encoding Ascii $upsert ($parts[0] + ' ' + $streamName + ' ' + $parts[2])
    }
    foreach ($line in Get-Content -Encoding Ascii $templateDelete) {
        $parts = $line -split '\s+',2
        $streamName = $parts[1].Replace($prefix, $streamPrefix)
        Add-Content -Encoding Ascii $delete ($parts[0] + ' ' + $streamName)
    }
    return @{ Upsert = $upsert; Delete = $delete; Prefix = $streamPrefix; Token = $token }
}
$primerName = 'TsVasX' + $runId + '_PRIME'

# Pin the exact CLI binary used by every CLI arm and preparation step. Copying
# it into the run directory prevents a concurrent build from changing the
# binary mid-experiment. The current dist layout has a self-contained
# tsdev_cli.exe; if a future build adds required runtime dependencies, copy
# those too and record the layout before proceeding.
$builtCli = Join-Path $repo 'dist\tsdev_cli.exe'
$pinDir = Join-Path $work 'pinned_cli'
New-Item -ItemType Directory -Force $pinDir | Out-Null
Copy-Item $builtCli (Join-Path $pinDir 'tsdev_cli.exe') -Force
$cli = Join-Path $pinDir 'tsdev_cli.exe'
$builtHash = (Get-FileHash $builtCli -Algorithm SHA256).Hash
$cliHash = (Get-FileHash $cli -Algorithm SHA256).Hash
if ($builtHash -ne $cliHash) { throw 'pinned CLI hash does not match build output' }
Set-Content -Encoding Ascii (Join-Path $work 'cli_hash.txt') "sha256=$cliHash"
$versionResult = Invoke-NativeLogged -FilePath $cli --version
Write-AsciiLines (Join-Path $work 'cli_version.txt') $versionResult.Stdout
Write-AsciiLines (Join-Path $work 'cli_version.err.txt') $versionResult.Stderr
```

The same pinned `$cli` and `$cliHash` must be used for arms A, B, and D, the
primer, the pilot, warm-up, and cleanup. If the hash or path changes, the
experiment series is not one controlled series.

#### Step 3 -- start observation, collision/pilot preparation, and go/no-go

The memory sampler, passive pin, and genuine UI driver are absent at time of
writing, so commands depending on their interfaces are intentionally stated as
required operations rather than invented syntax. The first command that can
activate WHServer must not run until the sampler is already writing samples.

1. Verify that the sampler, passive pin, and (for arms C/ZC) UI driver exist
   and pass their non-TS self-checks.
2. Start the external memory sampler at 1 Hz or faster, writing to the run
   directory. Keep it running continuously through collision checks, priming
   validation, pilot, preparation-server rundown, every measured run, and
   cleanup. If it stops, all overlapping TS-touching work is exploratory only.
3. Snapshot initial state and handle any pre-existing dialogs/crash reporters
   before proceeding:

   ```powershell
   powershell -ExecutionPolicy Bypass -File tests\check_ts_state.ps1 -Label preflight
   ```

Use two throwaway preparation epochs. Epoch P1 performs pin/primer/list memory
calibration and the only library-wide collision scan before any mutation.
Epoch P2 then starts on a new fresh PID and validates the exact measured
one-primer sequence with two pilot inserts. Both epochs are discarded. This
costs one extra server restart, but it avoids hiding scan/priming effects in
the pilot while still checking collisions before insertion.

4. Start epoch P1 by attaching the passive pin in preparation mode. Record
   whether it activates WHServer or attaches to an existing server, the PID,
   initial `m_nLock`, and memory before/after pin stabilization. This is part
   of the required pin-state validation. For decision-grade preparation, P1
   must activate a new WHServer PID rather than attach to an existing server
   with unknown history; call `Assert-FreshWhserverPid` against the PID seen
   before attachment (or `0` when no WHServer was present) and assign its
   return value to `$p1WhPid`. If it attaches to an existing server, record
   any result as exploratory calibration only, stop the decision-grade
   preparation, and resolve the environment before restarting.
5. After the P1 pin stabilizes, run the fixed nonmutating primer once against
   `$primerName`. This also checks that the primer name itself is absent:

   ```powershell
   $prepPrimerResult = Invoke-NativeLogged -FilePath $cli --json exists strategy $primerName
   $prepPrimerRc = $prepPrimerResult.ExitCode
   Write-AsciiLines (Join-Path $work 'prep-primer.out.json') $prepPrimerResult.Stdout
   Write-AsciiLines (Join-Path $work 'prep-primer.err.txt') $prepPrimerResult.Stderr
   if ($prepPrimerRc -ne 0) { throw "prep primer exists failed rc=$prepPrimerRc" }
   $prepPrimer = (($prepPrimerResult.Stdout | Select-Object -Last 1) | ConvertFrom-Json)
   if ($prepPrimer.exists) { throw "primer name collision: $primerName" }
   ```

   Record post-primer memory. This P1 probe is calibration for the exact
   measured-run primer; because P1 is discarded, its extra warmup cannot
   contaminate a measured epoch.
6. Run exactly one captured `list strategy` invocation and use that single
   output to check every current and future reserved name for this run. Do
   not run separate list operations per arm. Record post-list memory before
   releasing the pin:

   ```powershell
   $listOut = Join-Path $work 'strategy-list.once.txt'
   # Capture in memory first so PowerShell 5.1 redirection encoding cannot
   # corrupt the ASCII collision scan; then write the audit copy as ASCII.
   $listResult = Invoke-NativeLogged -FilePath $cli list strategy
   $listRc = $listResult.ExitCode
   if ($listRc -ne 0) { throw "list strategy failed with exit $listRc" }
   Write-AsciiLines $listOut $listResult.Stdout
   Write-AsciiLines (Join-Path $work 'strategy-list.once.err.txt') $listResult.Stderr
   $allStrategies = @($listResult.Stdout | Where-Object { $_ -and $_.Trim().Length -gt 0 })
   # One captured scan covers pilot P names, primer X name, generated
   # S00001-style stream names, and warm-up names: all contain the run id.
   $hits = @($allStrategies | Where-Object { $_ -like 'TsVas*' -and $_ -like "*$runId*" })
   if ($hits.Count -gt 0) { throw "name collision for run id $runId; choose a new run id" }
   ```

   If this check hits, no pilot or measured item has been inserted. Discard
   the preparation work and restart fixture generation with a new run id.
7. Release the P1 pin gracefully. Do not terminate it. Keep the sampler
   running, wait for the P1 WHServer PID to self-reap, and verify full death.
   Do not force-kill it. If ambient/orphaned clients prevent reaping, a
   verified fresh priming-validation epoch is unavailable in that environment.
8. Start epoch P2 by attaching the passive pin again. It must activate a new
   WHServer PID different from P1:

   ```powershell
   $p2WhPid = Assert-FreshWhserverPid -Label 'P2-fresh-server' -NotPid $p1WhPid
   ```

   If the assertion fails, stop and resolve the environment rather than
   treating P2 as fresh. Record pre-pin/post-pin memory, the new PID as
   `$p2WhPid`, and initial `m_nLock`.
9. Run the same fixed primer once against `$primerName`, parse that it is
   absent, and wait at least 30 seconds for primer/activation noise to settle.
   This is now the exact one-probe sequence used before every measured run:

   ```powershell
   $pilotPrimerResult = Invoke-NativeLogged -FilePath $cli --json exists strategy $primerName
   $pilotPrimerRc = $pilotPrimerResult.ExitCode
   Write-AsciiLines (Join-Path $work 'pilot-primer.out.json') $pilotPrimerResult.Stdout
   Write-AsciiLines (Join-Path $work 'pilot-primer.err.txt') $pilotPrimerResult.Stderr
   if ($pilotPrimerRc -ne 0) { throw "pilot primer exists failed rc=$pilotPrimerRc" }
   $pilotPrimer = (($pilotPrimerResult.Stdout | Select-Object -Last 1) | ConvertFrom-Json)
   if ($pilotPrimer.exists) { throw "primer name collision in P2: $primerName" }
   Start-Sleep -Seconds 30
   ```

10. Before the first pilot mutation, inspect the latest sampler sample. Stop
    before any further unguarded single-op mutation if total free is at or
    below 256 MB or largest free block is at or below 64 MB. This is a
    conservative stop using the trigger pair, not a claim that memory is
    dangerous only at that point.

    ```powershell
    Assert-LatestVasSampleSafe -Label 'pilot-before-first-insert'
    ```
11. Validate two dedicated pilot items and clean them up while the sampler
    and P2 pin remain active. Use the first generated source file as the
    byte-for-byte body for both items but pilot-only names, so no measured
    arm item becomes a second-create outlier. The broad collision check in
    step 6 has already cleared both names because they contain `$runId`:

    ```powershell
    $firstSource = Get-ChildItem $srcDir -Filter '*.el' | Sort-Object Name | Select-Object -First 1
    if (-not $firstSource) { throw 'no generated source files found' }
    $pilotNames = @($prefix + '_PILOT1', $prefix + '_PILOT2')
    $pilotIndex = 0
    foreach ($pilotName in $pilotNames) {
        $pilotIndex++
        $tag = 'pilot' + $pilotIndex
        $pilotResult = Invoke-NativeLogged -FilePath $cli --json upsert strategy $pilotName $firstSource.FullName
        Write-AsciiLines (Join-Path $work ($tag + '.out.json')) $pilotResult.Stdout
        Write-AsciiLines (Join-Path $work ($tag + '.err.txt')) $pilotResult.Stderr
        $pilotRc = $pilotResult.ExitCode
        powershell -ExecutionPolicy Bypass -File tests\check_ts_state.ps1 -Label ($tag + '-after-insert')
        if ($pilotRc -ne 0) { throw "$tag upsert failed rc=$pilotRc; inspect outputs and dialogs" }
        if ($pilotIndex -lt $pilotNames.Count) {
            Start-Sleep -Seconds 60
            Assert-LatestVasSampleSafe -Label ($tag + '-before-next-pilot')
        }
    }
    foreach ($pilotName in $pilotNames) {
        $tag = 'pilot-delete-' + $pilotName
        $deleteResult = Invoke-NativeLogged -FilePath $cli --json delete strategy $pilotName
        Write-AsciiLines (Join-Path $work ($tag + '.out.json')) $deleteResult.Stdout
        Write-AsciiLines (Join-Path $work ($tag + '.err.txt')) $deleteResult.Stderr
        $delRc = $deleteResult.ExitCode
        powershell -ExecutionPolicy Bypass -File tests\check_ts_state.ps1 -Label ($tag + '-post')
        if ($delRc -ne 0) { throw "$tag failed rc=$delRc; inspect outputs and dialogs" }
    }
    ```

    The 60-second separation is not a cadence control. It gives the sampler
    matched 0/30/60-second post-operation points for the first and second
    insert so first-contact intercept validation does not depend on one
    immediate sample. If any pilot operation fails, stop the validation; after
    diagnosis, remove every pilot name proven inserted under the same
    guard-respecting cleanup rules as Step 9 before restarting preparation.

12. Use the P2 memory curve as the priming gate. Estimate the total-free
    noise envelope from the quiet post-primer stabilization window. Compare
    first-insert and second-insert net total-free loss at matched 0/30/60-second
    post-operation offsets. Initial gate: the first-insert excess over the
    second insert must be no greater than `max(8 MB, 2x the quiet-window
    peak-to-peak noise)` at each matched offset. The 8 MB floor is a
    provisional screening threshold chosen to detect the prior roughly 30 MB
    first-contact reservation; revise it only from measured sampler noise.
    Report largest-block deltas as diagnostics because fragmentation can be
    stepwise. If the first insert still has a materially larger discrete step,
    the primer has not isolated the intercept. Stop and improve/model priming
    before treating any fresh-primed A/B result as decision-grade.
13. Release the P2 pin gracefully. Do not terminate it. Wait for the P2
    WHServer PID to self-reap and verify that it is fully gone. Do not
    force-kill it. If ambient/orphaned clients prevent reaping, a verified
    fresh measured epoch is unavailable in that environment. Record the dead
    P2 PID as `$previousWhPid` for the first measured run's freshness check.

Preparation go/no-go gate: proceed to measured runs only when the sampler has
no material gaps, exactly one `list strategy` scan was captured and had no
run-id hits, P1 and P2 each activated a verified fresh WHServer PID, both
pilot inserts and both pilot deletes exited 0, no error/crash dialog or
`TSCrashReport.exe` surface is present, both preparation pins released
cleanly, both preparation servers fully reaped before measured activation,
the conservative memory stop was not hit, and the priming gate above is
satisfied. Otherwise label all subsequent results exploratory.

#### Step 4 -- establish one verified fresh/primed measured epoch

A measured run is one arm x one server-baseline class x one repeat. Do not
execute Steps 5-8 back-to-back. Before starting Step 4, choose a unique
`$runTag` identifying that combination (for example `A.r01.fresh` or
`C.r02.warmed`) and use it consistently in warmup, arm, control, output, and
cleanup artifacts. For each measured run: establish the required server state
here, execute exactly one mutation arm from Steps 5-8 or one zero-mutation
control from Step 8.1, then complete the post-idle observation and cleanup in
Step 9 before preparing the next run.

Every decision-grade repeat, including warmed/aged and control repeats, must
start from a verified fresh WHServer PID. If the previous pin/client release
does not lead to natural self-reap, or the pin attaches to an already-running
server with prior experiment history, the run is invalid/unavailable for
decision-grade comparison. Do not force-kill WHServer or attached clients to
manufacture freshness.

Detailed commands depend on the rebuilt sampler/pin interfaces and therefore
are not faked here. The required sequence is:

1. Ensure the desktop/chart clients are closed. Do not force-kill attached
   clients. If WHServer remains alive because of orphaned or legitimate
   locks, stop and resolve the environment rather than killing processes.
2. Confirm the sampler is still running and writing to the current run
   directory.
3. Start the passive pin. It must either activate a new WHServer PID or the
   run is not a verified fresh epoch. Record PID, activation evidence, memory
   before/after pin stabilization, and initial `m_nLock`:

   ```powershell
   $whPid = Assert-FreshWhserverPid -Label ($runTag + '-fresh-server') -NotPid $previousWhPid
   ```

   `$previousWhPid` is the fully dead prior preparation/experiment PID for
   this series (or `0` when the sampler proved none existed). A pin attaching
   to the old PID, or to a different PID whose creation time precedes the
   recorded death boundary, is invalid even if its lock counts look plausible.
4. Run the same fixed nonmutating primer once:

   ```powershell
   $primeResultRaw = Invoke-NativeLogged -FilePath $cli --json exists strategy $primerName
   $primeRc = $primeResultRaw.ExitCode
   Write-AsciiLines (Join-Path $work ($runTag + '.run-primer.out.json')) $primeResultRaw.Stdout
   Write-AsciiLines (Join-Path $work ($runTag + '.run-primer.err.txt')) $primeResultRaw.Stderr
   if ($primeRc -ne 0) { throw "run primer exists failed rc=$primeRc" }
   $primeResult = (($primeResultRaw.Stdout | Select-Object -Last 1) | ConvertFrom-Json)
   if ($primeResult.exists) { throw "primer name collision: $primerName" }
   ```

   Wait at least 30 seconds for primer/activation noise to settle. Record the
   post-primer stabilized memory state. This priming intercept is metadata,
   not part of per-item slope.
5. For a warmed/aged run only, manufacture the warm-up on this same verified
   fresh/primed PID. Generate a unique first-use warm-up stream for this
   repeat, insert it, delete it, and age the pinned server for the specified
   10-minute window after the delete completes. Warm-up data is preparation,
   not experiment data:

   ```powershell
   $warmStream = New-VasStreamManifests -Kind ($runTag + '.warmup')
   Assert-LatestVasSampleSafe -Label ($runTag + '-before-warmup')
   $warmUpResult = Invoke-NativeLogged -FilePath $cli --json batch-upsert $warmStream.Upsert
   Write-AsciiLines (Join-Path $work ($runTag + '.warmup-upsert.out.json')) $warmUpResult.Stdout
   Write-AsciiLines (Join-Path $work ($runTag + '.warmup-upsert.err.txt')) $warmUpResult.Stderr
   $warmUpRc = $warmUpResult.ExitCode
   powershell -ExecutionPolicy Bypass -File tests\check_ts_state.ps1 -Label ($runTag + '-warmup-post')
   if ($warmUpRc -ne 0) { throw "warm-up upsert failed rc=$warmUpRc; run is invalid" }
   Assert-LatestVasSampleSafe -Label ($runTag + '-before-warmup-delete')
   $warmDelResult = Invoke-NativeLogged -FilePath $cli --json batch-delete $warmStream.Delete
   Write-AsciiLines (Join-Path $work ($runTag + '.warmup-delete.out.json')) $warmDelResult.Stdout
   Write-AsciiLines (Join-Path $work ($runTag + '.warmup-delete.err.txt')) $warmDelResult.Stderr
   $warmDelRc = $warmDelResult.ExitCode
   powershell -ExecutionPolicy Bypass -File tests\check_ts_state.ps1 -Label ($runTag + '-warmup-delete-post')
   if ($warmDelRc -ne 0) { throw "warm-up delete failed rc=$warmDelRc; run is invalid" }
   ```

   Do not reuse warm-up names across repeats. If either warm-up batch hits a
   guard boundary, the run is invalid rather than something to force through.
6. Perform arm-specific setup before `pre`:
   - arms A, B, D, and Z0: no TSDev startup;
   - arms C and ZC: start TSDev and reach the exact warehouse-attached idle
     state defined above, with no mutation;
   - record all setup deltas separately.
7. Mark `pre` only after the required setup has been stable within sampler
   noise for 30 seconds, no dialog/crash surface exists, the pin is healthy,
   PID continuity is proven, and current memory is above the conservative
   unguarded-work stop. If any condition fails, do not start mutations.

   ```powershell
   Assert-LatestVasSampleSafe -Label ($runTag + '-pre')
   ```

#### Step 5 -- run arm A: CLI batch-upsert

```powershell
$runTag = 'A.r01.fresh'  # REQUIRED: unique arm/repeat/baseline tag for this run
$stream = New-VasStreamManifests -Kind $runTag
$upsertManifest = $stream.Upsert
$deleteManifest = $stream.Delete
$armOut = Join-Path $work ($runTag + '.batch-upsert.out.json')
$armErr = Join-Path $work ($runTag + '.batch-upsert.err.ndjson')
$sw = [System.Diagnostics.Stopwatch]::StartNew()
$armResult = Invoke-NativeLogged -FilePath $cli --json batch-upsert $upsertManifest
$rcA = $armResult.ExitCode
$sw.Stop()
Write-AsciiLines $armOut $armResult.Stdout
Write-AsciiLines $armErr $armResult.Stderr
Add-Content -Encoding Ascii (Join-Path $work ($runTag + '.summary.txt')) "rc=$rcA elapsed_ms=$([int]$sw.ElapsedMilliseconds)"
powershell -ExecutionPolicy Bypass -File tests\check_ts_state.ps1 -Label ($runTag + '-postrun')
```

Before the first arm-A run, copy the Step-1 topology finding into the run
manifest: exact pinned binary hash, whether the direct batch is in-process or
supervisor/hidden-worker based, and whether raw CLI exit-18 continuation is
automatic. Arm A is defined as whatever that verified pinned production
topology does; do not mix topologies within a series.

Record exit code, child/worker process topology, WHServer PID continuity, and
any `whserver_vas_continue`, `whserver_recycled`, `whserver_recycle_refused`,
or abort events in stderr. Do not externally/manually continue an exit-18
boundary inside the measured run. If the verified pinned binary performs its
own automatic continuation, record the first boundary as the end of valid
same-server measurement and mark any post-boundary data as a new server/session
epoch rather than part of the slope.

#### Step 6 -- run arm B: sequential single-op CLI

```powershell
$runTag = 'B.r01.fresh'  # REQUIRED: unique arm/repeat/baseline tag for this run
$stream = New-VasStreamManifests -Kind $runTag
$upsertManifest = $stream.Upsert
$deleteManifest = $stream.Delete
$oneOut = Join-Path $work ($runTag + '.single.results.ndjson')
$oneErr = Join-Path $work ($runTag + '.single.stderr.txt')
$cadenceCsv = Join-Path $work ($runTag + '.cadence.csv')
Add-Content -Encoding Ascii $cadenceCsv 'name,start_utc,elapsed_ms,exit_code'

foreach ($line in Get-Content -Encoding Ascii $upsertManifest) {
    if ($line -match '^\s*$' -or $line.TrimStart().StartsWith('#')) { continue }
    $parts = $line -split '\s+',3
    Assert-LatestVasSampleSafe -Label ($runTag + '-before-' + $parts[1])
    $start = (Get-Date).ToUniversalTime().ToString('o')
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    $itemResult = Invoke-NativeLogged -FilePath $cli --json upsert $parts[0] $parts[1] $parts[2]
    $rc = $itemResult.ExitCode
    $sw.Stop()
    Add-AsciiLines $oneOut $itemResult.Stdout
    Add-AsciiLines $oneErr $itemResult.Stderr
    Add-Content -Encoding Ascii $cadenceCsv ("{0},{1},{2},{3}" -f $parts[1],$start,[int]$sw.ElapsedMilliseconds,$rc)
    if ($rc -ne 0) { break }
}
powershell -ExecutionPolicy Bypass -File tests\check_ts_state.ps1 -Label ($runTag + '-postrun')
```

If any item fails, stop the arm. Do not retry blindly. Read the stderr and
dialog state first. The in-loop `Assert-LatestVasSampleSafe` call enforces the
conservative 256 MB total-free / 64 MB largest-free stop before each further
unguarded single-op mutation.

#### Step 7 -- run arm C: genuine TSDev UI insertion

No copy-paste command is provided because no genuine UI driver exists in the
repository at time of writing. When a driver is available, it must produce at
minimum the same cadence CSV columns as arm B plus UI-specific state:
save-start, compile-complete, dialog-visible-time, and item completion. It
must detect and capture error/warning/crash dialogs after every item. A popup
means the expected operation did not complete cleanly; read its text, dismiss
it appropriately, correct course, and mark/restart the run rather than
blindly continuing.

Before the run, choose a unique tag such as `C.r01.fresh`, generate
`$stream = New-VasStreamManifests -Kind $runTag`, pass `$stream.Upsert` and
its matched source files to the UI driver, and set
`$deleteManifest = $stream.Delete` for later cleanup. The item names are
unique to this arm/repeat/baseline but the source stream is equivalent.
Validate during driver bring-up that a stored item compiled and can be
deleted. Do not count a driver as "genuine UI" if it mutates the warehouse
through orlib20, CLI, or COM behind the UI.

Keep TSDev open through the standard post-run idle window unless the run is
specifically testing close behavior. Closing TSDev is itself a session/lifetime
event and belongs in Sec. 6.4, not in the baseline insertion comparison.

Derive and record for every item interval:

- completion-to-next-start idle gap;
- start-to-start interval;
- UI operation duration;
- distribution outliers.

The UI driver must write a calibration file named `ui_pacing_calibration.csv`
with at least `interval_index,start_to_start_ms,idle_after_completion_ms` for
intervals 1 through N-1. Use a separate UI-driver bring-up/calibration epoch
to produce this file before measured runs so arm ordering can still be
randomized. Give that epoch its own first-use stream (for example,
`$cal = New-VasStreamManifests -Kind 'C.cal'`) and clean it up with
`$cal.Delete` before any measured run. Measured-stream names must never appear
in calibration; deletion does not restore first-use semantics. The measured
arm-C run validates whether the calibration distribution remains
representative. If arm D instead depends on the first measured arm-C run, the
C-before-D ordering is a confound and must be recorded; rotate the order in
later repeats once pacing calibration exists. Do not guess a pacing value.

#### Step 8 -- run arm D: UI-cadence-matched sequential CLI

Arm D must reproduce UI start-to-start cadence, not merely insert a fixed
completion-to-next-start idle gap. For each item, the required injected delay
after the CLI operation is:

`max(0, target_ui_start_to_start_ms - observed_cli_duration_ms)`

Replay the measured distribution interval-by-interval. If the CLI operation
is already slower than the target interval, the injected delay is zero and
that interval cannot match UI cadence; record it rather than pretending the
arm is matched. An idle-gap-only variant may be run later as a separate
sensitivity factor, but it is not the decisive UI-cadence arm unless the
achieved start-to-start distributions overlap.

```powershell
$runTag = 'D.r01.fresh'  # REQUIRED: unique arm/repeat/baseline tag for this run
$stream = New-VasStreamManifests -Kind $runTag
$upsertManifest = $stream.Upsert
$deleteManifest = $stream.Delete
$pacingPath = Join-Path $work 'ui_pacing_calibration.csv'
if (-not (Test-Path $pacingPath)) { throw 'arm D requires ui_pacing_calibration.csv' }
$pacingRows = @(Import-Csv $pacingPath | Sort-Object { [int]$_.interval_index })
$targets = @($pacingRows | ForEach-Object { [int]$_.start_to_start_ms })
if ($targets.Count -lt ($N - 1)) { throw "need at least $($N - 1) UI start-to-start intervals" }
if (@($targets | Where-Object { $_ -le 0 }).Count -gt 0) { throw 'UI pacing targets must be positive' }

$oneOut = Join-Path $work ($runTag + '.paced.results.ndjson')
$oneErr = Join-Path $work ($runTag + '.paced.stderr.txt')
$cadenceCsv = Join-Path $work ($runTag + '.cadence.csv')
Add-Content -Encoding Ascii $cadenceCsv 'name,start_utc,elapsed_ms,exit_code,next_target_start_to_start_ms,injected_after_completion_ms,achieved_start_to_start_ms'

$itemIndex = 0
$lastStartTick = 0
$freq = [double][System.Diagnostics.Stopwatch]::Frequency
foreach ($line in Get-Content -Encoding Ascii $upsertManifest) {
    if ($line -match '^\s*$' -or $line.TrimStart().StartsWith('#')) { continue }
    $itemIndex++
    $parts = $line -split '\s+',3

    $startTick = [System.Diagnostics.Stopwatch]::GetTimestamp()
    $achievedMs = ''
    if ($lastStartTick -ne 0) {
        $achievedMs = [int](($startTick - $lastStartTick) * 1000.0 / $freq)
    }
    $lastStartTick = $startTick

    Assert-LatestVasSampleSafe -Label ($runTag + '-before-' + $parts[1])
    $start = (Get-Date).ToUniversalTime().ToString('o')
    $sw = [System.Diagnostics.Stopwatch]::StartNew()
    $itemResult = Invoke-NativeLogged -FilePath $cli --json upsert $parts[0] $parts[1] $parts[2]
    $rc = $itemResult.ExitCode
    $sw.Stop()
    Add-AsciiLines $oneOut $itemResult.Stdout
    Add-AsciiLines $oneErr $itemResult.Stderr

    $targetMs = 0
    $injectedMs = 0
    if ($itemIndex -lt $N) {
        $targetMs = $targets[$itemIndex - 1]
        $injectedMs = [Math]::Max(0, $targetMs - [int]$sw.ElapsedMilliseconds)
    }
    Add-Content -Encoding Ascii $cadenceCsv ("{0},{1},{2},{3},{4},{5},{6}" -f $parts[1],$start,[int]$sw.ElapsedMilliseconds,$rc,$targetMs,$injectedMs,$achievedMs)
    if ($rc -ne 0) { break }
    if ($injectedMs -gt 0) { Start-Sleep -Milliseconds $injectedMs }
}
powershell -ExecutionPolicy Bypass -File tests\check_ts_state.ps1 -Label ($runTag + '-postrun')
```

After the run, compare achieved start-to-start intervals with the UI
calibration distribution. If they do not substantially overlap because CLI
operations are slower than UI intervals or because scheduling granularity is
too coarse, arm D is not a decisive pacing control; label it a floor-limited
approximation. The same conservative sampler stop required for arm B applies
before every next mutation.

#### Step 8.1 -- run zero-mutation time controls

Zero-mutation controls are measured runs, not optional annotations. They use
the same verified fresh/primed epoch procedure, passive pin, sampler cadence,
baseline class, and post-run idle observation as the paired mutation arm.
The only difference is that no test item is inserted, modified, or deleted
during the control active window. Warm-up mutations used to manufacture a
warmed baseline are preparation data, not control active-window operations;
match the paired mutation run in count, operation shape, source bytes, and
timing, while still using unique first-use names for each warm-up stream.

- **Z0:** TSDev remains closed. Pair with every mutation repeat.
- **ZC:** TSDev is opened to the same warehouse-attached idle state as arm C
  but no mutation is driven. Pair with every arm-C repeat. ZC is required
  before attributing an arm-C slope to insertion rather than TSDev ambient
  activity.

Duration matching:

1. Define mutation active duration as first mutation start to final mutation
   completion/process exit, excluding the 240-second post-idle window.
2. For the first repeat of an arm, run the mutation member first if no duration
   estimate exists, then run the adjacent control for that measured duration.
   Thereafter use the most recent same-arm duration as the control target and
   randomize or alternate whether mutation or control comes first.
3. Record target and achieved control duration. A mismatch greater than 10%
   or 30 seconds, whichever is larger, makes the pair exploratory until
   time-normalized sensitivity analysis shows the mismatch does not change
   the ordering.
4. During the control active window, perform no warehouse mutation and no
   library scan. For ZC, ordinary TSDev idle behavior is allowed because it
   is the controlled ambient factor; any dialog/crash still invalidates the
   run.
5. There is no item cleanup for Z0/ZC, but the same post-idle observation,
   graceful client/pin release, and fresh-PID verification rules in Step 9
   apply before the next repeat.

#### Step 9 -- post-run idle observation, controlled release, and cleanup

For every mutation arm and zero-mutation control:

1. Keep the passive pin attached for the entire measurement window.
2. Observe idle memory for at least 240 seconds after the final mutation or
   after the matched control active duration. Mark samples at 0, 60, 120,
   and 240 seconds. This is the minimum window because observed commit pulses
   are irregular and often around or beyond 60 seconds; it is not proof that
   longer aging is irrelevant.
3. Run `tests\check_ts_state.ps1` immediately post-run and at the end of the
   idle window. Read and handle any dialog/crash surface before continuing.
4. Mark the measurement window complete in the sampler/run notes. Cleanup is
   operational recovery, not experiment data. For Z0/ZC there are no test
   items; skip the delete command but still follow the controlled release and
   fresh-PID verification steps below.
5. For arms C/ZC, close TSDev gracefully only after the measurement window is
   complete. Record and handle any close-time dialog. Do not force-kill it.
6. Release the passive pin gracefully. Do not terminate it. Keep the sampler
   running. Wait for the measured WHServer PID to self-reap naturally and
   verify full death before cleanup when test items exist. Lock rundown can
   lag; use a bounded operator-observed wait (initially 60 seconds) and then
   investigate rather than assuming the process is stuck.
7. Cleanup boundary policy:
   - Preferred path: once the measured server is fully dead, run cleanup so
     the delete activates a fresh WHServer. This avoids deleting on a
     low-memory measured server and avoids a foreign-client pin blocking the
     cleanup guard/census.
   - If natural reaping does not occur because a controlled client is still
     open, close that client gracefully and wait again. If legitimate or
     orphaned foreign clients keep the server alive, do not force-kill them
     or WHServer. Either use a separately authorized desktop-closed,
     census-gated recycle window before cleanup, or stop and escalate with a
     list of remaining test items. Do not clean up with the pin still attached.
   - Never use `--no-whserver-vas-guard`, altered thresholds,
     `TerminateProcess`, or taskkill as a cleanup convenience.
8. Run cleanup with the pinned CLI only after the server-state decision
   above:

   ```powershell
   $cleanupResult = Invoke-NativeLogged -FilePath $cli --json batch-delete $deleteManifest
   Write-AsciiLines (Join-Path $work ($runTag + '.cleanup-delete.out.json')) $cleanupResult.Stdout
   Write-AsciiLines (Join-Path $work ($runTag + '.cleanup-delete.err.txt')) $cleanupResult.Stderr
   $cleanupRc = $cleanupResult.ExitCode
   powershell -ExecutionPolicy Bypass -File tests\check_ts_state.ps1 -Label ($runTag + '-cleanup-post')
   ```

   The full delete manifest is correct after a fully successful insertion
   run. After a partial/failed run it may contain names that were never
   inserted; construct the cleanup manifest from the names proven inserted
   instead, or expect absent-name failures and use the result output to
   distinguish them from real cleanup failures. Do not treat that expected
   partial-run nonzero exit as proof that deletion of existing items failed.

9. Handle cleanup exit boundaries explicitly:
   - **exit 18:** a recycle/defer boundary occurred. Cleanup is no longer a
     measured run, so continuation is allowed, but only through the pinned
     production topology. If the binary auto-continues, record that it did.
     If it emits a manifest/command, use only the supervisor's final
     manual-continuation hint (or the last recycle event's retained manifest)
     after confirming the boundary server was recycled or fully reaped; ignore
     superseded manifest paths in earlier forwarded events. Do not weaken the
     guard or manually edit away failed items.
   - **exit 19:** recycle/defer was refused or close-stage safety failed.
     Stop cleanup retries. Inspect the reason, confirm the pin is released,
     close only controlled clients gracefully, and resolve foreign-client
     state with user authorization. Retry remaining deletes only after a
     natural fresh server or a separately authorized desktop-closed recycle
     window. Do not force the census.
   - **exit 14:** hard abort below the floor. Do not issue further mutations
     against that server. Preserve evidence, then cleanup only after natural
     full death/respawn or a separately authorized recycle window.
   - **other nonzero exits:** inspect per-item results. Absent-name failures
     for items never inserted are expected in partial runs; compile/runtime/
     permission/dialog failures are not.
10. If cleanup partially fails, use the result output to identify remaining
    items and delete them under the same guard-respecting rules. Never leave
    test items behind without explicit user-visible escalation and a list of
    exact remaining names.
11. After cleanup/control release, verify whether the cleanup server self-reaps
    after graceful client release. Record the fully dead PID as
    `$previousWhPid` for the next repeat's `Assert-FreshWhserverPid` call.
    The next decision-grade repeat still requires independent verification
    that it starts on a new fresh WHServer PID.

#### Run validity rules

Mark a run invalid for slope comparison, or at best exploratory rather than
decision-grade, if any of the following occurs:

- the run did not start on a verified fresh WHServer PID, including
  warmed/aged and control repeats;
- the standard primer was omitted, failed, or the preparation gate showed an
  unresolved first-contact/startup intercept;
- WHServer PID changes during the measurement window;
- a recycle succeeds or a boundary continuation is manually/automatically
  resumed. The raw process exit code alone is not sufficient evidence:
  inspect the run's stderr/result event stream for `batch_aborted`,
  `whserver_recycled`, `whserver_recycle_refused`, or equivalent boundary
  records;
- a TS error/crash dialog or `TSCrashReport.exe` appears;
- an item fails compile/insert/delete;
- the pin detaches or overlaps only part of the run;
- the pinned CLI binary hash/path changes or direct-batch topology was not
  recorded for arm A;
- the matched zero-mutation control is missing, malformed, or too duration
  mismatched to interpret autonomous drift;
- arm D's achieved start-to-start cadence distribution does not materially
  overlap the UI calibration distribution;
- another uncontrolled TS workload runs in the window;
- memory sampler gaps exceed 5 seconds during the run or post-idle window.

An invalid run can still be useful failure evidence; label it rather than
deleting it.

### Priority 2 -- op-shape decomposition

Run this before attributing any A/B/C/D difference to UI parity. Keep N small
initially (20-50 items per shape) because the goal is mechanism isolation,
not slope significance.

Compare at least:

1. batch-insert of unique items under the current supervisor/hidden-worker
   topology;
2. batch-upsert of unique items (the arm-A shape);
3. batch-modify of pre-created items;
4. sequential single-op insert;
5. sequential single-op upsert of unique items;
6. sequential single-op modify of pre-created items;
7. serve-broker single-item requests if broker/session lifetime is implicated.

Measure the same memory endpoints and record whether commits occur in-session,
post-exit, or in a later pulse. This matrix directly addresses the proven
commit-shape confound: single-op creates often commit early, while batch and
modify operations can gate at around 60 seconds or longer, with unresolved
cross-run variance (`docs/KNOWLEDGE_BASE.md` Sec. 19 lines 469-475).

### Priority 3 -- instrumentation escalation

Use the least distorting instrumentation that can answer the current question.

1. **Tier 0 -- no Frida:** external memory sampler, lock sampler, process and
   window audit, CLI/UI timestamps. This is sufficient for the first slope
   comparison.
2. **Tier 1 -- low-overhead aggregated counters:** if slopes differ or commit
   timing is ambiguous, instrument WHServer with per-function/per-thread
   counters aggregated in memory and emitted rarely. Do not stream every call.
   Treat memory measurements while Frida is attached as contaminated; use
   counters for call-shape attribution, then detach and re-measure memory.
3. **Tier 2 -- one-item full trace:** only if aggregated counters cannot
   discriminate the mechanism, trace exactly one representative CLI operation
   and one genuine UI operation. Compare sequences and commit timing. Do not
   extrapolate absolute memory from the attached window.

The historical `wh_impl_trace.js` and related drivers are cited in
`docs/HANDOFF_WHServer_VAS_recovery.md` Sec. 5 lines 313-316 but are not
present at time of writing. Rebuild only the minimum needed for the current
question.

## 5. Analysis plan and decision matrix

### 5.1 Metrics and comparison

For each run calculate raw post-idle net memory change, not just immediate
post-operation state. Raw slopes are diagnostics only because autonomous
server churn and first-contact/setup intercepts can dominate them:

- `raw_free_loss_mb = pre_total_free_mb - postidle_total_free_mb`
- `raw_largest_loss_mb = pre_largest_free_mb - postidle_largest_free_mb`
- `raw_commit_growth_mb = postidle_committed_mb - pre_committed_mb`
- `raw_private_growth_mb = postidle_private_mb - pre_private_mb`

Calculate the same four raw quantities for the matched zero-mutation control.
For arms A/B/D use Z0 as the primary time control. For arm C use ZC as the
primary control because it includes TSDev-open ambient behavior; use ZC-Z0
to describe TSDev ambient/startup drift itself. When durations are matched,
form excesses directly, for example:

- `excess_free_loss_mb = arm_raw_free_loss_mb - control_raw_free_loss_mb`
- `excess_free_loss_mb_per_item = excess_free_loss_mb / N`

and analogously for largest-block loss, committed growth, and private growth.
If duration matching is imperfect, report both direct pair subtraction and a
time-normalized sensitivity analysis. Do not use a time-normalized value
alone if the memory phenomenon is backlog/event-driven rather than strictly
time-driven.

Priming and startup intercepts are separate covariates, not slopes. Report
pin-only, fixed-primer, TSDev-idle, warm-up, and aging deltas as memory-state
metadata. A run that leaves those intercepts inside the first mutation and
then divides them by N is not decision-grade.

Also report transient peaks and fragmentation separately. Total free can look
stable while the largest contiguous block degrades, and private bytes need
not equal total committed VAS because shared memory and reservations behave
differently.

Provisional materiality rule: treat a UI advantage as material only if it is
present in control-adjusted excess slopes, visible in at least 3 of 3 repeats,
the repeat distributions do not overlap materially, and the median difference
is at least 0.05 MB/item (5 MB per 100 items) or an equivalent clearly
separated largest-block effect. For arm-D pacing evidence, the achieved CLI
and UI start-to-start cadence distributions must also materially overlap.
Adjust the numeric threshold only after measuring sampler noise; do not use a
statistically insignificant one-run difference as a root-cause result.

### 5.2 Decision matrix

| Observed result | Decision |
|---|---|
| Control-adjusted UI excess slope is materially smaller and reproducible across fresh-primed and warmed-primed baselines. | Fund targeted root-cause isolation. Use op-shape decomposition and low-overhead counters to discriminate pending-save bracketing, targeted dependent enumeration, session lifetime, pacing, and commit scheduling. Implement only the narrow mechanism proven causal; no broad ordinal parity by default. |
| Control-adjusted UI and CLI excess slopes degrade comparably. | Do not fund broad ordinal parity. Treat the user report as absence-of-visible-crash rather than memory neutrality. Prioritize recovery/operations, ambient-aging attribution, backlog hygiene, and possibly vendor-level mitigation. |
| UI-cadence-matched CLI matches UI, while unpaced CLI is worse, and achieved cadence distributions overlap. | Investigate pacing and deferred-backlog hygiene. Consider operational pacing or bounded post-batch drain observation, but remember that pre-aged field servers remain a limitation: pacing only reduces incremental contribution and does not reset inherited memory/fragmentation. |
| Zero-mutation controls show drift large enough to reorder raw arm results. | Do not interpret raw slopes as client cost. First improve duration matching, baseline control, and autonomous-churn attribution; only control-adjusted excesses can feed decisions. |
| Arm D cannot reproduce UI start-to-start cadence because CLI operation duration floor is too slow or scheduling is too coarse. | Do not use arm D as decisive pacing evidence. Treat pacing as unresolved and use smaller N, a different op-shape control, or direct commit/backlog instrumentation rather than inferring UI parity. |
| Sequential single-op CLI differs from long-lived batch CLI independent of pacing. | Investigate session lifetime/process attach shape before ordinals. A broker/long-lived-session operational mitigation may be cheaper and more robust than binary-level parity. |
| Batch-upsert differs from batch-insert or modify-shaped controls. | Investigate the exact op shape: existence lookup, insert-vs-modify commit scheduling, and per-session close/flush behavior. Do not call it UI parity until matched op shapes still differ. |
| Memory steps correlate with enumeration churn rather than mutation commits. | Split two hypotheses: (a) CLI-triggered reverse-dependent/name enumeration and (b) the unidentified server-side loop. Measure drivers separately. If the loop is server-internal or ambient-client-driven, UI parity is unlikely to be the root fix. |
| Fresh-primed differences vanish but warmed-primed differences remain. | Focus on fragmentation/cache state/deferred backlog interaction rather than static ordinal presence. Multi-day ambient aging attribution becomes the primary branch. |
| UI is not better but merely slower. | Do not emulate UI ordinals for memory reasons. Treat pacing as an operational lever only. |

## 6. Follow-up investigation branches

Each branch is independent. Do not start all of them; use the Priority-1
result to select the smallest decisive branch.

### 6.1 Dependent enumeration / Ordinal_68 versus whole-library scan

- **Question:** Does TSDev's targeted `Ordinal_68` dependent query produce
  materially less WHServer allocation/fragmentation than the CLI's legacy
  reverse-dependent scan where that scan is applicable?
- **Evidence already known:** UI uses `Ordinal_68`; CLI historically scanned
  linked dependency lists. The scan was dominant for category-0 roots but was
  vacuous there and is now skipped by default (`docs/KNOWLEDGE_BASE.md` Sec.
  12 and Sec. 13; the traversal gate in `src/tsdev_lib.h`).
- **Missing measurement:** memory and server-call cost for matched function
  dependency fan-out, and for legacy traversal explicitly enabled, under
  controlled library sizes.
- **Smallest experiment:** create a controlled function -> indicator fan-out,
  then compare one CLI function modify, one UI function modify, and a CLI run
  with legacy strategy traversal enabled only if strategy behavior is still
  in question. Use external memory plus Tier-1 aggregated call counts.
- **Decision value:** if targeted enumeration is the dominant memory saver, a
  narrow dependent-query implementation may be justified. If not, close this
  branch and avoid ordinal work.

### 6.2 Pending-save bracketing and save-path ordinals 25/17/56/10/71

- **Question:** Do the missing pending-save queue bracket (`Ordinal_25` /
  `Ordinal_17`), `Ordinal_56` flag reset, or `Ordinal_10`/`Ordinal_71` session
  calls alter cache dirty lifetime, compile behavior, or memory retention?
- **Evidence already known:** these calls are present in the TSDev UI save
  path and missing in the CLI path. `Ordinal_25`/`17` maintain a shared
  pending-save queue; there is no evidence orchart polls it, and it may serve
  compile-time name resolution (`docs/KNOWLEDGE_BASE.md` Sec. 12 lines
  321-356).
- **Missing measurement:** whether their presence changes `WriteRecord`/
  commit timing, server-side allocation, or fragmentation for a single item.
- **Smallest experiment:** use Tier-2 one-item full traces of a genuine UI
  save and a matched CLI insert/modify to establish exact ordering and commit
  timing. Only then decide whether a controlled ordinal probe is warranted.
  Do not implement these ordinals speculatively.
- **Decision value:** discriminates real save-path causality from a mere
  static call-list difference.

### 6.3 `FUN_004531A0` property/cache persistence

- **Question:** Does the UI-only internal `FUN_004531A0` step affect cache or
  deferred-commit behavior enough to change memory slope?
- **Evidence already known:** the step exists in the UI save path and is
  missing in CLI (`docs/KNOWLEDGE_BASE.md` Sec. 12 line 335). Its memory
  effect is unknown.
- **Missing measurement:** whether this call is always executed for strategy
  insertion or is specific to edit/save/property state, and whether its
  omission correlates with commit bursts.
- **Smallest experiment:** one-item UI trace with breakpoints/counters on the
  call and subsequent server `WriteRecord`/housekeeping behavior, compared to
  CLI. Keep this subordinate to the broader pending-save branch.
- **Decision value:** prevents over-funding a large parity surface when only
  one narrow persistence step, if any, matters.

### 6.4 Session lifetime and process attach pattern

- **Question:** Is memory accumulation driven by process/session lifetime --
  repeated CLI process activation/teardown or close/open behavior -- rather
  than UI-specific ordinals?
- **Evidence already known:** activation is per thread/path and proxies are
  apartment-bound (`docs/KNOWLEDGE_BASE.md` Sec. 17 lines 434-448). Batch and
  serve keep the warehouse open (`flushPerItem=false` in `runBatch`'s
  dispatch loop and the serve request path); single insert closes the
  warehouse (`doInsert()`). An attached
  process contributes lock references for its whole lifetime and only graceful
  exit releases them (`docs/KNOWLEDGE_BASE.md` Sec. 21 lines 495-498).
- **Missing measurement:** slopes for identical operations in a supervised
  batch worker, repeated process-per-op CLI, long-lived serve broker, and
  genuine UI under matched pacing.
- **Smallest experiment:** reuse Priority-1 arms B/D plus a serve-broker arm
  in the op-shape matrix. Hold item stream and cadence fixed.
- **Decision value:** if session shape dominates, an operational long-lived
  broker/session design may be preferable to ordinal parity.

### 6.5 Pacing and deferred commit scheduling

- **Question:** Does UI pacing merely give housekeeping pulses time to drain
  dirty records between operations, reducing transient peaks/fragmentation?
- **Evidence already known:** commits are deferred and autonomous;
  gating is unresolved; pulse cadence varies widely; `FlushCache` is falsified;
  a held session is not required in the single post-release observation
  (`docs/KNOWLEDGE_BASE.md` Sec. 19 lines 469-477).
- **Missing measurement:** per-item start-to-start and completion-to-next-start
  distributions aligned with memory steps and, if needed, aggregated commit
  counters.
- **Smallest experiment:** compare identical sequential CLI operations at
  zero intentional delay, replayed UI start-to-start cadence, and a fixed
  longer start-to-start cadence beyond the usual drain window (for example
  90 seconds for a small N pilot). Do not use long fixed cadences for full N
  until a pilot justifies the time cost.
- **Decision value:** determines whether operational pacing/backlog hygiene
  is sufficient to reduce incremental contribution. It does not address
  inherited pre-aged server state.

### 6.6 Unidentified server-side enumeration loop

- **Question:** What starts and stops the roughly 2,300 implementation-calls/s
  server-side enumeration loop, who drives it, and does it cause heap churn or
  fragmentation?
- **Evidence already known:** the loop exists, appears with and without a
  backlog, stops at drain, and its conditioning/driver are undiscriminated
  (`docs/KNOWLEDGE_BASE.md` Sec. 19 line 471).
- **Missing measurement:** thread attribution, client correlation, start/stop
  conditions, and memory delta during loop-active versus loop-inactive
  windows.
- **Smallest experiment:** with no mutations in flight, collect low-overhead
  aggregated per-function/per-thread counts in four windows: pinned idle,
  unpinned idle, post-batch backlog, and post-drain. Compare memory slope in
  loop-active/inactive windows after detaching instrumentation.
- **Decision value:** if this server-side loop dominates memory growth, CLI/UI
  ordinal parity is unlikely to be the primary fix.

### 6.7 Desktop/orchart/TSDev ambient-client attribution

- **Question:** Which clients and workloads account for multi-day memory fill
  in real environments?
- **Evidence already known:** WHServer exhaustion is cumulative across all
  attached clients and unattributed; module-loaded does not imply COM-attached
  (`docs/KNOWLEDGE_BASE.md` Sec. 15 line 417 and Sec. 18 lines 458-461).
- **Missing measurement:** longitudinal memory/lock/process/workload data on
  a representative machine, without Frida distortion.
- **Smallest experiment:** run a read-only sampler at roughly one sample per
  minute for multiple days on a non-live or explicitly authorized machine.
  Record WHServer memory, PID, `m_nLock` when safe, process start/stop times
  for TSDev/orchart/desktop clients, and coarse user workload phases. Do not
  instrument inside WHServer.
- **Decision value:** even perfect UI parity may not solve field exhaustion if
  ambient clients dominate. This branch establishes the operational ceiling
  and whether prevention efforts should target tsdev_cli at all.

## 7. Safety and environmental constraints

1. **Live verification freeze:** no live verification on this machine without
   explicit user authorization. Prefer a non-live/test machine or a controlled
   desktop-closed window (`docs/HANDOFF_WHServer_VAS_recovery.md` Sec. 4 lines
   262-273 and Sec. 7.3 lines 427-440).
2. **Desktop-closed means desktop/chart clients closed.** Arms C and ZC
   require `TSDev.exe` itself; that is part of the experiment. Keep orchart
   and the trading desktop closed where possible.
3. **Do not weaken the VAS guard and do not bypass census.** Do not use
   `--no-whserver-vas-guard` for these experiments. Do not alter thresholds to
   force completion. If a guard/boundary fires, that is data and the measured
   run stops; only the explicitly separated cleanup procedure may continue
   under the production boundary contract.
4. **Never force-kill attached CLI/worker/pin processes.** Graceful exit is
   required because `TerminateProcess` can orphan process-lifetime `m_nLock`
   references for minutes and corrupt subsequent census results
   (`docs/KNOWLEDGE_BASE.md` Sec. 21 lines 495-498). This applies to test
   harnesses and pins, not only production CLI.
5. **Do not taskkill WHServer as a measurement convenience.** Server reset
   destroys the measurement baseline and has a real client blast radius. Use
   natural self-reap after graceful client release, or a separately authorized
   census-gated recycle outside the measurement window.
6. **Instrumentation distorts memory.** Frida has produced hundreds of MB of
   phantom usage. Prefer external read-only sampling; treat attached memory
   values as artifacts and re-measure after detachment.
7. **Dialogs are failure surfaces.** After every TS-touching action check for
   error/warning/crash dialogs and `TSCrashReport.exe`. Read the text, record
   it, dismiss correctly, and change course. Do not retry blindly.
   `tests/check_ts_state.ps1` is the existing audit aid.
8. **Use collision-resistant names and clean up.** Timestamped unique prefixes
   are required. Check collisions before insertion. Delete every test item
   after post-run memory observation. If cleanup fails, finish it manually
   before closure.
9. **Do not contaminate runs.** No simultaneous TSDev UI work, CLI batches,
   chart activity, or unrelated warehouse clients during a measured window
   unless that client is an explicitly controlled arm/constant.
10. **ASCII logs.** Keep scripts, logs, and reports ASCII-only. Terminal
    codepages have mangled non-ASCII output in this project.
11. **No unobserved TS-touching preparation.** The external memory sampler
    must be running before the first `list`, `exists`, mutation, batch, pin,
    or TSDev launch that can activate WHServer. Collision/pilot work is part
    of the observed preparation record.
12. **Unguarded single-op work uses the conservative stop.** For sequential
    CLI operations outside the batch guard, stop before further mutations at
    256 MB total free or 64 MB largest free block, unless an already stricter
    authorized stop applies. This is a measurement safety rule, not a change
    to production guard semantics.

## 8. Open questions and explicit non-goals

Open questions:

- What exact server memory states do passive pin activation, a nonmutating
  orlib20 open/exists probe, TSDev startup, and the first production mutation
  establish, and which parts are one-time intercepts versus repeatable slope?
- Does genuine UI insertion have a non-zero but smaller post-idle memory slope
  than CLI, or is it also cumulative over enough items?
- Is the user-reported UI robustness a memory effect, a pacing effect, a
  session-lifetime effect, or simply absence of visible crashes?
- Which deferred-commit scheduling rule actually governs batch/modify/create
  shapes, and how much cross-run variance is server warmth versus client
  shape?
- What drives the unidentified server-side enumeration loop?
- How much of field memory pressure is inherited ambient aging before any
  experiment or batch begins?

Explicit non-goals:

- No speculative implementation of `Ordinal_25`, `Ordinal_17`, `Ordinal_56`,
  `Ordinal_10`, `Ordinal_71`, `Ordinal_68`, `FUN_004531A0`, or broad ordinal
  parity before measurement.
- No assumption that TSDev UI is memory-neutral merely because users do not
  see crashes or modal failures.
- No weakening, removal, or bypass of the VAS guard, census gate, zombie
  checks, or graceful-teardown rules.
- No production UX redesign in this investigation. Pacing, broker lifetime,
  and bounded drain waits are measured as hypotheses first.
- No use of source comments as metadata. Item identity remains type/name plus
  warehouse-derived ProgId where needed.

## 9. Minimum useful outcome

The minimum useful result is not a proof that one side is "clean". It is a
reproducible, scoped statement such as one of the following:

- UI and CLI have indistinguishable control-adjusted post-idle slopes under
  matched primed strategy insertion; investigate ambient aging and scheduling
  instead.
- UI is materially better only because its start-to-start pacing allows
  drains; quantify the pacing threshold and its cost.
- Long-lived sessions are better/worse than process-per-op independent of UI;
  investigate session design.
- A specific UI-only save/enumeration step is correlated with a reproducible
  reduction in deferred memory cost; isolate that one mechanism.

That result determines whether any implementation work is justified. Until
then, implementation of missing UI ordinals is speculative.
