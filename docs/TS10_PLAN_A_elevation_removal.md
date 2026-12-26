# Plan A: remove all UAC/elevation handling (TS10)

Goal: TS10 runs TradeStation/TSDev fully unelevated, so every
elevation/UAC mechanism in this tool is dead weight. Remove it.

## Evidence basis

- TSDev.exe, ORPlat.exe, WHServer.exe (v10.00.12.1507) run at Medium IL,
  elevation_type=limited; all three manifests declare asInvoker.
- User data lives in `Documents\TradeStation 10.0\EasyLanguage\WorkArea`
  (user-writable). Install dir writes are never needed.
- Evidence: docs/evidence/ts10/install_and_paths.md.

## Surface to remove/change

### C++ (src/tsdev_cli.cpp)

- `isElevated()` (~:382-396) -- delete; no caller should gate on it.
- Exit-11 guard (~:11890-11917) -- delete the preflight; every direct
  subcommand runs asInvoker.
- Exit-code map (~:122-153, :758-771) -- mark 11 deprecated/reserved;
  never emit it. (Keep the number reserved so old scripts parsing
  `11 = not elevated` do not silently reinterpret.)
- `serve` named-pipe ACL (~:9356-9450) -- replace the admin ACEs with
  a same-user DACL; the broker no longer runs elevated.
- Worker (:9769-10050) and cmdServe (:10052-10142) -- drop elevation
  checks/bypass paths; keep the broker itself (it amortizes orlib init
  and owns one WHServer m_nLock session, benefits unrelated to
  elevation).
- `--update` elevation handling -- KEEP the runtime-elevation path for
  update only (open decision 2 below, RESOLVED): request elevation at
  update time via UAC when the self-replace target needs it. Update is
  non-TS.
- `src/vss_snapshot.cpp` -- enables SeBackupPrivilege/SeRestorePrivilege
  (:356-357) and calls `Win32_ShadowCopy -EnableAllPrivileges` (:566);
  reached via `src/cache_backup.cpp:213-228` when cache files are
  locked. Its fate follows the cache-dir disposition (Plan B section
  1b): VSS cannot work unelevated, so if the feature survives it is
  file-copy-only with a loud failure on locked files; if dropped, this
  file goes too.

### Python (src/tsdev_automation/client.py, exceptions.py)

- `self._is_elevated = _detect_elevation()` (:1452) + `_detect_elevation`
  (700-758) -- keep ONLY for the update launch decision (open decision
  2); its other consumers disappear: :2750 and :3039
  (`self._is_elevated or self._use_serve` gates -- become
  `self._use_serve`), :2338 (inside `_serve_active`, below). Narrow the
  scope accordingly (e.g. compute it lazily inside the update path).
- `ShellExecute`/`runas` launch (761-804) -- delete; launch the broker
  directly as the same user.
- `_build_serve_parameters` (807-903) -- keep the parameters, drop
  elevation flags.
- `_ServeBroker` (925-1105) -- keep lifecycle, drop elevation logic.
- Serve routing (1326-1463) -- keep.
- `_serve_active` (:2328-2338) -- body becomes
  `return self._use_serve`; `use_serve` becomes a pure performance
  option, never a privilege mechanism. This also removes the "elevated
  shell bypasses the broker" behavior: the broker runs whenever
  `use_serve=True`.
- `ElevationRequiredError` preflights (3332/3551/3654) and
  exceptions.py:173-202 -- delete; never raise it. Remove the
  re-export at `src/tsdev_automation/__init__.py:37,84` too or the
  package import breaks.
- Update-runas block (1965-2245) -- KEEP (open decision 2 RESOLVED):
  this is the one place UAC is still requested, at update runtime only.
- `src/tsdev_automation/tsdev_ui.py:77-78` -- docstring claims the
  script must run elevated; correct it (v10 needs no elevation).
- Docstrings/comments mentioning elevation, exit 11, runas -- update,
  including the module docstring at client.py:5 and stale help/comment
  text wherever it names elevation (e.g. "run as administrator" notes).
  C++ stale-comment sites: whserver_recycle.cpp:636,
  whserver_health.h:9-10, diag_watchdog.cpp:38-42, :583-587.

### Build (CMakeLists.txt:1439-1521)

- `TSDEV_REQUIRE_ADMIN` option -- remove UNCONDITIONALLY (no
  transition OFF state): delete the option and the conditional
  requireAdministrator linker plumbing at CMakeLists.txt:1455-1456,
  :1516-1519. No surviving build path may produce an
  elevation-requesting binary.
- `/MANIFESTUAC requireAdministrator` -- drop the flag entirely
  (linker default is asInvoker) or set `level='asInvoker'` explicitly.
  Apply to both `dist/` and `dist_diag/` assemblies.

### Tests

- `tests/test_elevation_guard.cpp` -- delete (guard removed), including
  its CMake plumbing: `add_executable`/`add_dependencies` block at
  CMakeLists.txt:337-340, its list entry at :1631, and the
  `TSDEV_ADMIN_TARGETS` exclusion comment at :1461.
- `test_tsdev_client.py`: drop elevation-specific coverage
  (TestElevationGuard, TestDetectElevation, runas assertions in
  TestServeBrokerStart/TestServeRouting, runas parts of TestUpdate);
  rewrite serve tests for same-user broker start/routing.
- `test_serve_e2e.py`, `run_serve_e2e.ps1` -- keep the E2E but run it
  unelevated. The run_serve_e2e.ps1 Task Scheduler harness (:3-9)
  exists SOLELY to spawn a non-elevated pytest child -- it becomes
  OBSOLETE once elevation is gone: delete the scheduler mechanism and
  run pytest directly.
- `test_serve_e2e.py:358-359` and `tests/test_batch_e2e.ps1:1474-1476`
  are stale comments describing the exit-11 ordering contract -- the
  actual contract coverage lives in the non-elevated "gate harness"
  path (the scheduler-launched pytest above) and
  `test_elevation_guard.cpp` (both deleted). Update the comments;
  exit-11 assertions disappear with the harness.
- `tests/test_unknown_link_regression.ps1` -- DELETE the
  `Test-IsElevated` function (:755-759) and the hard gate
  `if (-not (Test-IsElevated)) { exit 2 }` (:1084-1088); also doc refs
  at :100-101, :107, :752.
- `tests/test_unknown_link_stress.ps1` -- DELETE `Test-IsElevated`
  (:116-120) and its gate (:359-362).
- `tests/run_e2e_tests.ps1` -- remove the elevated-prerequisite /
  exit-11 doc block (:72-84); the v9.5 MyWork\Bin path at :115-117 is
  covered by Plan B.
- `tests/run_regression.ps1` -- also remove the elevation explanatory
  text at :49-52, :260-262, :689, :724, :734 (in addition to the
  :929-943 gate below).
- Sweep ALL test-file doc headers asserting elevated/TS9.5-only
  prerequisites -- known set: test_verbose_flag.ps1:52-54,
  test_showme_e2e.ps1:40-42, test_get_source.ps1:40-42,
  test_exists_ci.ps1:44-46, test_exists.ps1:27-29,
  test_directory_batch.ps1:58-61, test_batch_upsert.ps1:49-52,
  test_batch_stdin.ps1:45-48, test_batch_mode.ps1:44-47,
  test_pbar.ps1:105-107, test_upsert.ps1:46-48,
  test_unknown_link_stress.ps1:49,68, test_json_output.ps1:33,
  run_regression.ps1:244, test_batch_e2e.ps1 (header :10-11, :21 plus
  mid-file :1062, :1649-1650, :1783 in test_unknown_link_regression).
- `tests/run_regression.ps1:929-943` -- DELETE the `$script:Elevated`
  detection block and the serve-E2E elevation skip-reason entirely (not
  just inventory updates); serve E2E is ungated by elevation.
- `tests/run_unit_tests.ps1` / `run_regression.ps1` -- update the
  test inventories (SSOT counts) after the deletions.
- "UAC prompts must be temporarily disabled" testing note -- obsolete.

### Docs/rules

- AGENTS.md: rewrite "Direct CLI elevation", "Test and broker
  elevation are separate contracts", "Testing UAC elevation" rules;
  update the post-TVS live gate ("elevated direct CLI" -> "direct
  CLI"); update Relevant paths to TS10 locations.
- docs/BUNDLE_README.md -- SHIPS IN RELEASE BUNDLES; ~19 elevation
  references to rewrite: the `## Elevation` section (:19-23 incl. the
  `_serve_active` elevated-bypass gotcha), the exit-11 contract in the
  exit-code table (:142-143), "administrator terminal" phrasing (:88),
  the UAC-prompt paragraph (:103), serve-respawn UAC cost (:69),
  `--version` "evaluated before the elevation check" (:85), Python
  `use_serve` UAC notes (:171, :203, :214), "not elevated" tail of the
  global-flags paragraph (:41), "elevated serve broker" in the
  TSDEV_LOG_FILE note (:43), "runas drops the caller's environment"
  (:174), "non-interactive elevated launch" (:212), and the
  elevated-launch note about `--update-result-file` (:162).
- README.md (repo root, user-facing) -- elevation requirements and
  v9.5 assumptions at :11 (TS 9.5-only requirement), :13 ("Every
  tsdev_cli.exe command must run from an elevated terminal"), :125
  ("requires administrator privileges" table row), :128 ("TradeStation
  9.5 not found"), :135 ("TsDevClient elevates itself automatically"),
  :140 ("auto-elevation on by default").
- docs/UPDATE_DESIGN.md: remove the runas path from the update UX.
- docs/HANDOFF_residuals.md:47-48 (direct CLI requires elevation /
  exit 11) and :946-974 (broker-bypass discussion of behavior Plan A
  removes) -- correct or mark superseded; same for
  docs/HANDOFF_TSDev_UI_parity_investigation.md:615,628 ("run
  elevated" instructions). Historical observation text may stay;
  current operating instructions must not.
- docs/HANDOFF_update.md -- :69-74 instructs per-call runas
  auto-elevation on non-elevated sessions; implementation map :23,
  result-file contract :38, and UAC doc pointer :39 describe the
  removed mechanism -- correct the instructions or mark the doc
  superseded.

## Open decisions recorded for the implementer

1. `serve` keeps one warm orlib20 session and one +7 WHServer m_nLock
   contribution for its whole lifetime. That is still the right shape
   for repeated Python-driven ops; no change to the broker contract
   beyond dropping elevation.
2. `update` self-replaces the running binary -- RESOLVED BY USER:
   keep runtime UAC elevation for the update path ONLY. The user must
   never be required to START the program elevated, but the updater
   may actively request elevation at runtime when the self-replace
   target needs it (non-writable dir -> ShellExecute runas with a UAC
   prompt; user-writable -> plain same-user launch). A declined prompt
   fails the update with a clear error. Everything else -- process
   start, direct CLI, serve broker, tests -- is elevation-free.
   `--update-result-file`/`TSDEV_UPDATE_URL` plumbing is unchanged.

## Validation

- Build produces asInvoker binaries (check with mt/dumpbin manifest).
- Direct CLI ops (exists/list/insert/modify/upsert/delete) succeed from
  a non-elevated shell against the live TS10 warehouse.
- `use_serve=True` broker starts unelevated and round-trips ops.
- Full `-NoTs` regression green; mocked pytest green; serve E2E green
  unelevated.
