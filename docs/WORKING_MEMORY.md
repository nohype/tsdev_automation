# Working memory

## Current state (2026-12-26) -- TS10 compatibility planning branch

- Branch `ts10-compat` from `main` at v0.1.8. Deliverables drafted:
  `docs/TS10_PLAN_A_elevation_removal.md` and `docs/TS10_PLAN_B_compat.md`,
  evidence under `docs/evidence/ts10/` (probe scripts in `probes/`).
- TS10 facts verified: all binaries 10.00.12.1507 x86/PE32, run asInvoker/
  Medium IL. Install root via same `Installing\RootDirectory` registry key;
  `Versions\10.00.00` replaces `9.05.00`. WorkArea =
  `C:\Users\freek\Documents\TradeStation 10.0\EasyLanguage\WorkArea`,
  returned by orlib20's `GetWorkareaPath` export (works bare, no OrlibInit).
- COM path verified live end-to-end (licensed factory + WHouseEx +
  enumeration) via x86 C# probe -- no changes needed beyond the DirName
  arg = WorkArea path.
- orlib20 breaking changes: `_OrlibInit@8` -> `_OrlibInit@12` (TSDev calls
  `OrlibInit(NULL,1,0)`, call site 0x4A147F verified); `_CloseWarehouseForCurrentThreadAndPath@4`
  removed (replacement candidates WHouseFlushCache ord712 /
  _WHouseReleaseAllStorages@0 ord713).
- v10 census constants derived: image 345168/0x6AFB7211/0x5A141;
  kWhLockVa=0x00443A58, kWhActivityVa=0x00443A88.
- v9.5 sigset on v10: 12 PASS / 10 FAIL; targets exist (codegen drift);
  new `signatures/v10.00.12.1507.json` needed.
- Support DLL `tschartxelobjmdl.dll` gone (renamed chartingelobjmod.dll).
- `<root>\Program\Cache` ABSENT on v10; VERIFIED cache now at
  `Documents\TradeStation 10.0\CAL\Cache` (same .dat set +
  CAL_cache.clod). The `%LOCALAPPDATA%\TradeStation Technologies\...`
  tree is unrelated (SIM*/WebView2). Cache-backup feature survives as
  plain file-copy; VSS + BACKUP_SEMANTICS paths deleted (need admin).
- Probe indicator TS10DEVPROBE_20261226 deleted via TSDev UI; v10 Remove
  leaves orphaned `elmodule_2_24.ell/.xml` on disk (observed v10
  semantics -- tool deletes files itself anyway).
- Ghidra project `tsdev` now contains TS10 imports as `orlib20.dll.0` and
  `WHServer.exe.0` (the `.0` suffixes = the v10 binaries; the unsuffixed
  ones are the v9.5 imports). MCP connected on http://127.0.0.1:8089.
- Both plans APPROVED after 5 adversarial review rounds (all blockers
  resolved; cosmetic notes absorbed into the plans). Awaiting user
  sign-off before any implementation. Notable recorded decision: Plan A
  deletes update-runas unconditionally (non-writable self-update ->
  permission error, no prompt); user may override at sign-off.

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
