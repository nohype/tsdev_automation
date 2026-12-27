# Working memory

## Current state -- TS10 port landed, pre-merge

- Branch `ts10-compat` = TS10-EXCLUSIVE (no v9.5 support anywhere).
  Implemented per `docs/TS10_PLAN_A_elevation_removal.md` +
  `docs/TS10_PLAN_B_compat.md`; evidence under `docs/evidence/ts10/`.
- LANDED + live-verified unelevated on the real v10 warehouse:
  - `signatures/v10.00.12.1507.json`: 27 sigs (11 mirrors + 5 newly-required
    dispatch helpers), sigtool verify 27/27.
  - `exists` (both modes), `list`, `insert`+compile, `modify`, `delete`
    all pass direct unelevated CLI; serve broker works via same-user
    `subprocess.Popen` (no UAC). Zero crash dialogs observed.
  - Plan A: `isElevated()`/exit-11 guard deleted, manifest now asInvoker,
    `ElevationRequiredError` removed; `update` keeps runtime runas only.
  - VSS + FILE_FLAG_BACKUP_SEMANTICS removed; cache backup = plain
    file-copy. Cache dir resolves to `Documents\TradeStation 10.0\CAL\Cache`
    (`--ts-path` sandboxes still use `<root>\Program\Cache`).
  - v9.5 sigset/manifest entry/baseline fixture deleted; baseline fixture
    is now a v10 orlib20 copy.
- Live-gated since: batch insert/modify/upsert/delete (manifest + stdin)
  all clean; serve E2E 16/1 skip (`tests/run_serve_e2e.ps1`);
  `get-source`, showme, tradingapp insert+delete all pass. All five
  supported types now live-gated.
- WHServer census + recycle engine LIVE-VERIFIED on v10 (uncommitted):
  v10 census constants landed (`whserver_census.h`); +6-per-client lock
  delta; census pass -> ForceShutDown -> whserver_recycled, foreign-client
  latch -> vas_continue, attached-site defer -> exit 18 -> supervisor
  resume -> in-process recycle -> continue -- all exercised live.
- v10 orlib attach model (disasm-proven): orlib env objects are
  per-path, process-global, cached forever in array 0x102483a8. Item ops
  AND GetWorkareaPath share env[0] (both call env-getter(0)). An env
  binds its COM session lazily on first use; a session bound to a
  server that then dies is permanently blind (every lookup returns
  "not found" -- no rebind path exists; closeWarehouse no-op).
- Consequence: TWO orlib-call timing rules now enforced --
  (1) workarea resolution is LAZY (ensureWorkareaResolved at first use)
    because GetWorkareaPath's env-bind attaches ~6 refs that would poison
    the never-attached census;
  (2) the recycle engine's MyWork resolver must NEVER call
    GetWorkareaPath: it runs inside attachAndForceShutDown
    pre-ForceShutDown, so it corpse-bound env[0] to the server it was
    about to kill -> deterministic blind session for every later op in
    that process (the "resumed worker sees nothing" anomaly). Fixed:
    resolver uses TsDevLib::getMyWorkDirPathNoAttach() (pure
    FOLDERID_Documents derivation); 3-item defer repro now deletes 3/3.
- v10 workarea resolution: `GetWorkareaPath` export (works bare) with
  `FOLDERID_Documents\TradeStation 10.0\EasyLanguage\WorkArea` fallback.
  WARNING: decoy `MyWork` dir at %LOCALAPPDATA%\...\10.0\MyWork is
  unrelated -- never resolve it.
- Built-in EL functions (Average/AverageFC/MACD/ADX/...) resolve through
  `WorkArea\MBIFuncs.wrk` (a second warehouse file WHServer merges into
  env[0]; the compiler's CheckStandardFunc queries it with selector 4).
  A never-seeded profile carries a ~32KB EMPTY stub -> every builtin =
  "unknown identifier" at compile, in tsdev_cli AND TSDev.exe alike.
  TsDevLib auto-seeds at ctor (seedBuiltinStoreIfEmpty): stub/missing
  MBIFuncs.wrk + richer ProgramData template
  `...\TradeStation\10.0\Start\Profiles\Docs\10.0\EasyLanguage\WorkArea\MBIFuncs.wrk`
  -> DeleteFile+CopyFile, exactly orlib's InstallTransferBIFuncs
  mechanism, pure Win32, pre-attach. Live-verified: 32KB stub -> auto-
  seeded -> `x = Average(Close,14)` compiles. Stub backup at
  tmp\MBIFuncs_stub_backup.wrk. NOTE: `exists`/`list` do NOT see builtin
  records (different record family than the user name-index) --
  `exists function Average` returns 0 even though Average compiles.
- orlib20 v10 changes landed: `_OrlibInit@12` (NULL,1,0);
  `closeWarehouse()` is a no-op-true (export removed in v10).
- v10 orlib20 is SINGLE-INIT-PER-PROCESS (clean-room probe-verified):
  `OrlibInit -> OrlibExit -> OrlibInit` raises 0xC0000005 on the second
  init even bare (OrlibExit destructs .data singletons OrlibInit never
  reconstructs). Exactly ONE TsDevLib per process; multi-construction
  unit-test cases self-spawn children (test_path_discovery,
  test_finalization_lifecycle). Any future multi-instance design must
  use one process per instance.
- Destructor restores all 16 thread-check patch sites (the v10 apply
  count; the v9.5-era 11-site restore bound silently leaked 5 patches
  into second construction).
- Ghidra project `tsdev`: v10 = `orlib20.dll.0` / `WHServer.exe.0`
  (`.0` suffix); unsuffixed = v9.5. MCP on http://127.0.0.1:8089.
- Unverified comment debt: a few stale v9.5 FUN names remain in source
  comments (`FUN_10159ae0`, `FUN_10159dd0`, `FUN_101e8620`,
  `FUN_101a0f90`, `FUN_101c50b0`, partial `FUN_101a8360`/`FUN_101ae660`)
  -- deferred; they are comments only, not call sites.

## Operational facts retained

- Use PowerShell on this machine. Do not use bash heredocs for commits;
  write commit messages to a temporary file and use `git commit -F`.
- Check for TSDev/TS error dialogs, warning dialogs, and crash-report
  processes/windows after every live action; read and record popup text,
  dismiss it, and correct course.
- Do not frida-spawn tsdev_cli because of TSCrashReport risk;
  frida-attach or in-process temporary diagnostics only.
- Live warehouse mutations can have persistent side effects. Use unique
  probe names, inspect before acting, and clean up after verifying.
- `cmake` may not be on PATH in subagent shells; use the Visual Studio
  Build Tools full path when needed.
- Background subagents cannot get shell/MCP/computer-use approvals in
  this session; do main-agent work directly, use subagents only for
  read-only review/research.
