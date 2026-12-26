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
- Not yet live-gated: `get-source`, batch ops, all supported types beyond
  Indicator; serve E2E suite (`tests/run_serve_e2e.ps1`); WHServer
  census/recycle constants pre-computed in Plan B Sec. 5-6 but
  unexercised live.
- v10 workarea resolution: `GetWorkareaPath` export (works bare) with
  `FOLDERID_Documents\TradeStation 10.0\EasyLanguage\WorkArea` fallback.
  WARNING: decoy `MyWork` dir at %LOCALAPPDATA%\...\10.0\MyWork is
  unrelated -- never resolve it.
- orlib20 v10 changes landed: `_OrlibInit@12` (NULL,1,0);
  `closeWarehouse()` is a no-op-true (export removed in v10).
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
