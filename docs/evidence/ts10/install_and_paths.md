# TS10 evidence: install root, user-data layout, support DLLs

Collected 2026-12-26 on branch `ts10-compat`. TS10 = TradeStation 10.0,
binaries version 10.00.12.1507 (all x86/PE32, Authenticode Valid).

## Install root

- Install dir: `C:\Program Files (x86)\TradeStation 10.0\Program\`
  (TSDev.exe, ORPlat.exe, WHServer.exe, orlib20.dll, tselc.dll, TSCOMI.dll,
  ORELUI20.dll all 10.00.12.1507).
- Registry `HKLM\SOFTWARE\WOW6432Node\TradeStation Technologies\TradeStation\Installing\RootDirectory`
  = `C:\Program Files (x86)\TradeStation 10.0\` -- the SAME key the TS9.5
  resolver reads; returns the TS10 root unchanged.
- `...\TradeStation\Versions\` now contains subkey `10.00.00` (was
  `9.05.00` under TS9.5) with its own `RootDirectory` value.
- TS9.5 is fully uninstalled (`C:\Program Files (x86)\TradeStation 9.5`
  absent). The TS9.5 orlib20 baseline survives as
  `tests/fixtures/orlib20_baseline.dll`.

## User data root (was <root>\MyWork)

- The v9.5 `<root>\MyWork` CONTENT -- Bin\ + *.wrk warehouse files --
  moved to `Documents\TradeStation 10.0\EasyLanguage\WorkArea\`.
- NAME COLLISION caution: the `MyWork` name itself survives at
  `%LOCALAPPDATA%\TradeStation Technologies\TradeStation\10.0\MyWork`
  but holds DIFFERENT, unrelated content: editor schemes (.edt),
  Alerts\, Data\ (Ticker.dat, exchange2.dat, Routes.rlst),
  StrategyReport\, EasyLanguage\ (ToolBarSettings.xml, Images, Temp).
  No .wrk files, no Bin\elmodule_*. Nothing the tool manages lives
  there -- never resolve "MyWork" by name on v10.
- `Documents\TradeStation 10.0\EasyLanguage\` siblings: Bookmarks\,
  WorkArea\ only.
- Observed root: `C:\Users\freek\Documents\TradeStation 10.0\EasyLanguage\WorkArea\`
- Subdirs/files: `Bin\elmodule_<expandedWhType>_<id>.ell/.xml` pairs,
  `tss*.xml`, `*.wrk` (CWRKArea, MWRKArea [confirmed present], RWRKArea,
  PWRKArea, SWRKArea, DWRKArea, MCATArea, MBIFuncs).
- No registry value points at it. Discovery API: orlib20 export
  `GetWorkareaPath` (present in BOTH v9.5 ord 535 and v10 ord 544).
  Decompiled in both versions: `GetWorkareaPath(buf, bufsize)` -> copies
  the path into the caller buffer via strcpy_s; reads it from the env
  singleton `FUN_101af830(0)+0xce`.
- Live call from a bare 32-bit process (no OrlibInit) returned:
  `C:\Users\freek\Documents\TradeStation 10.0\EasyLanguage\WorkArea`
  (probe `docs\evidence\ts10\probes\WaPath.cs` / WaPath.exe).
- ORPlat warning string: "User profile documents not installed
  (Documents\TradeStation 10.0, AppData\Local)" -- confirms the
  `Documents\TradeStation 10.0` base is the documented location.
- Related orlib20 strings/exports: `CheckWorkAreaVersion`,
  `GetLastWorkareaUpdateDateTime`, `SetLastWorkareaUpdateDateTime`,
  `SetWorkAreaVersion`, `_ImportEldIntoCurrentWorkarea@4`,
  `GetKnownFolderMyDocuments@CTsEnvironment`, `WorkArea\`.

## elmodule artifacts

- Probe indicator TS10DEVPROBE_20261226 (created/saved/verified via
  TSDev UI, 0 errors 0 warnings) produced `Bin\elmodule_2_24.ell` +
  `elmodule_2_24.xml` -- same `elmodule_<whType>_<id>` naming, whType=2
  for Indicator as in v9.5.
- `.ell` begins with `RNAM` magic (record container); the tool never
  parses .ell contents (existence/hash only), so blob internals are
  orlib20's concern.
- `.xml` schema unchanged in shape: `<symbols file=... version=...>`
  with `EntryPoint/methodref` + `method`/`statement`/`locals` elements.
- OBSERVED v10 quirk: removing the probe via UI (Open dialog > Remove)
  deleted the warehouse record but left `elmodule_2_24.ell/.xml`
  orphaned on disk. Other orphans exist too (e.g. elmodule_2_10.ell
  without .xml). Delete-file cleanup remains the tool's job.

## Support DLL preload list (src/tsdev_lib.cpp:278)

- Present in v10 Program: ECL.dll, ORELUI20.dll, orUI20.dll,
  elobjmod.dll, elwinforms.dll, ELDebugger.dll.
- MISSING: `tschartxelobjmdl.dll` -- likely renamed `chartingelobjmod.dll`
  (present in v10). Preload failure is non-fatal but the list should be
  updated.

## Cache dir (RESOLVED: Documents, not AppData)

- `C:\Program Files (x86)\TradeStation 10.0\Program\Cache` does NOT
  exist -- the v9.5 `<root>\Program\Cache` assumption behind
  `resolveTsCacheDir` (ts_install.cpp:138-139) is broken on v10.
- VERIFIED cache location: `C:\Users\freek\Documents\TradeStation 10.0\CAL\Cache`
  -- contains the same file set the feature backs up:
  `CAL_cache.clod` (~2 GB), `Quotes.dat`, `Exchanges.dat`,
  `Sessions.dat`, `Currencies.dat`, `Holidays.dat`,
  `Futures_Options.dat`, `FundInfo.dat`, `ConversionRules.dat`,
  `LocaleIdData.dat`, `PartnerData.dat`, `PartnerHolidays.dat`,
  `QuoteTypes.dat`, `ExchangeNames.dat`. Sibling `CAL\` files:
  `Fields.txt`, `finfo.txt`, `LOCALE.TXT`, `misc.dat`.
- Derivation: `Documents\TradeStation 10.0` is the same user-data root
  the WorkArea lives under (`<docsRoot>\EasyLanguage\WorkArea`), so
  the cache dir = `<docsRoot>\CAL\Cache` -- strip two components off
  GetWorkareaPath's result, or resolve docsRoot independently.
- Also present (NOT the cache): per-user TS tree at
  `%LOCALAPPDATA%\TradeStation Technologies\TradeStation\10.0\` with
  subdirs: Internet, Logs, Macros, MyWork, OSPro, PortFolioMaestro,
  Program, TCache, TempWork, Tests, ThirdParty, TradingAppStore,
  WebView2, WFO. `TCache` holds `SIM*` dirs (simulated-trading
  account cache); `Program` holds Database/Keyboard/Plugins.
  Unrelated to --backup-cache/--restore-cache.

## Elevation

- TSDev (pid 3392), ORPlat (15764), WHServer (16304): elevated=0,
  elevation_type=limited, integrity Medium (S-1-16-8192).
- All three EXE manifests: requestedExecutionLevel level="asInvoker".
- Documents\\TradeStation 10.0 is user-writable; no admin needed.
