# Plan B: TS10 compatibility / refactoring plan

Goal: make the tool work against TradeStation 10.0 (v10.00.12.1507).
All claims cite docs/evidence/ts10/*.md; probe scripts under
docs/evidence/ts10/probes/.

## Verified compatible AS-IS (no changes)

- COM surface end-to-end: CLSID `{7CEEA90C-...}`, factory IID
  `{7CEEACBC-...}`, control IID `{7CEEA90A-...}`, licensed factory
  create (vtable slot 8, `"268435478,<scrambled tick>"` name),
  WHouseEx, ProgramsCountByType/NextId/ProgramById/Name -- proven live
  with real enumeration (evidence: com_surface.md).
- Install-root discovery: `Installing\RootDirectory` returns the TS10
  root (evidence: install_and_paths.md).
- WorkArea layout: `<workarea>\Bin\elmodule_<expandedWhType>_<id>.ell/.xml`
  and `<workarea>\*.wrk` identical to `<root>\MyWork`; MWRKArea.wrk
  confirmed. The tool never parses .ell blobs or .xml -- existence/hash
  only, so formats are orlib20's problem.
- Named exports used by the resolver: all present (shifted RVAs);
  required ordinals 28/57/66/67/69/70/85 all exist.
- 12/22 existing signatures already match v10 (same code, relinked).
- 32-bit-only constraint still holds (orlib20 v10 is PE32).

## Required changes (ordered)

### 1. Install root fallback (src/ts_install.cpp + tests)

`Installing\RootDirectory` works. Fix only the fallbacks:
`Versions\9.05.00` -> probe `Versions\10.00.00` (or enumerate `Versions\*`
for newest); default `%ProgramFiles(x86)%\TradeStation 9.5` ->
`TradeStation 10.0`. `--ts-path` unchanged.
`tests/TestHelpers.psm1` `Find-TsInstallPath` hardcodes the same
"TradeStation 9.5" default -- update alongside.
Also `src/tsdev_automation/tsdev_ui.py:121` `start_tsdev()` defaults to
`C:\Program Files (x86)\TradeStation 9.5\Program\TSDev.exe` -- resolve
via install-root discovery (`<root>\Program\TSDev.exe`) like the CLI.

### 1b. Cache dir (src/ts_install.cpp:138-139, `--backup-cache`/`--restore-cache`)

`resolveTsCacheDir` assumes `<root>\Program\Cache` -- VERIFIED ABSENT
under the v10 install root. VERIFIED v10 location:
`<Documents>\TradeStation 10.0\CAL\Cache` (same .dat file set +
CAL_cache.clod; evidence: install_and_paths.md). Retarget
`resolveTsCacheDir` to `<docsRoot>\CAL\Cache`, where docsRoot is the
same `Documents\TradeStation 10.0` base the WorkArea lives under --
derive it from GetWorkareaPath (strip `EasyLanguage\WorkArea`) or
resolve it the same way section 2 does. NOT %LOCALAPPDATA% -- the
`TradeStation Technologies\TradeStation\10.0\` tree there holds
TCache (SIM* trading-sim), WebView2, Logs etc., unrelated to this
feature.
DISPOSITION (decision): the VSS locked-file fallback
(src/vss_snapshot.cpp, reached via cache_backup.cpp:213-228) requires
SeBackupPrivilege/SeRestorePrivilege + `-EnableAllPrivileges` -- it
cannot work unelevated and is a privilege mechanism Plan A removes.
So the feature SURVIVES as plain file-copy (the cache exists and is
worth backing up), but DELETE the VSS path -- locked files -> loud
failure with a clear message. Also remove the second
privilege-dependent path: the `FILE_FLAG_BACKUP_SEMANTICS` fallback
(cache_backup.cpp:108-124 + `usedBackupSemantics` at
cache_backup.h:98-99) -- under Medium IL it degrades to open-failure,
so delete it rather than leave dead privilege code.
Also: `src/tsdev_automation/_cli.py:177` `--backup-cache` help text says
`<TS>\Program\Cache` -- update with whatever the v10 resolution becomes;
and `tests/run_e2e_tests.ps1:115-117` hardcodes
`"C:\Program Files (x86)\TradeStation 9.5" + "MyWork\Bin"` for
orphan-.ell verification -- retarget to the resolved workarea path.

### 2. Workarea path resolution (src/tsdev_lib.cpp:1576-1579, :3540-3559)

Replace `m_tsRoot + "\\MyWork"` with a resolved workarea path:
- Preferred: call orlib20's `GetWorkareaPath(buf, size)` export --
  VERIFIED to return
  `C:\Users\freek\Documents\TradeStation 10.0\EasyLanguage\WorkArea`
  from a bare 32-bit process (no OrlibInit needed). Resolution must
  move after LoadLibraryW of orlib20 (init step 5 vs current step 3)
  or happen lazily.
- Fallbacks: `<root>\MyWork` if it exists (v9.5 compat), else
  `<Documents>\TradeStation 10.0\EasyLanguage\WorkArea`.
- Downstream unchanged: `m_myWorkBin = <wa>\Bin`,
  `m_wrkPath = <wa>\MWRKArea.wrk`,
  `resolveMyWorkDirFromBinPath` yields `<wa>` = WHouseEx DirName
  (verified accepted).

### 3. OrlibInit signature (orlib_resolver.h:385, orlib_resolver.cpp:776, tsdev_lib.h:534, tsdev_lib.cpp:739-752, call at tsdev_lib.cpp:1701)

`_OrlibInit@8` -> `_OrlibInit@12`. TSDev.exe v10 calls
`OrlibInit(NULL, 1, 0)` (disassembled call site 0x004A147F -- evidence).
Mechanics:
- `resolveExport` THROWS on a missing export (orlib_resolver.cpp:816-824)
  -- "try @12 then @8" therefore needs a non-throwing probe (add a
  `tryResolveExport`/optional-resolve helper) or a try/catch around the
  probe. Enumerate all three name variants in order:
  `_OrlibInit@12` (v10), `_OrlibInit@8` (v9.5), undecorated `OrlibInit`.
- `OrlibInitFn` typedef (orlib_resolver.h:385) -- v10 param_1 is a
  WIDE dir path (evidence: decompile shows wchar handling in
  orlib20_surface.md), so the v10 typedef is
  `(const wchar_t*, int, int)`. Keep the v9.5 `(const char*, int)`
  typedef separately and dispatch on which export name resolved
  (avoids both the type lie and any __stdcall arg-count mismatch).
- The call-site wrapper sits behind the SEH wrappers at
  tsdev_lib.cpp:739-752 -- update the typedef + wrapper signature
  together; call `OrlibInit(NULL, 1, 0)` on v10.

### 4. closeWarehouse replacement (orlib_resolver.cpp:801 + ALL call sites)

`_CloseWarehouseForCurrentThreadAndPath@4` is REMOVED in v10.
`closeWarehouse()` is consumed at tsdev_cli.cpp:3101, :7350, :10034 and
inside closeSession lambdas at :6150, :7292, :9565; the WHServer
recycle engine maps close failure to `RefuseCloseFailed` (exit-19 gate
reason).
Contract to implement: on v10 (export absent) `closeWarehouse()` is a
successful no-op returning true -- every site proceeds exactly as if
the close succeeded, and the recycle engine never reports
RefuseCloseFailed for a missing export. (Note the existing invariant:
an attached process holds +7 m_nLock for its whole lifetime regardless
-- close was already unable to release it; process exit is the real
teardown. So a no-op close loses nothing on v10.)
Optional refinement (verify arg semantics in Ghidra first): call
`WHouseFlushCache` (v10 ord 712) as an explicit flush inside the
no-op -- TSDev v10 does not import it, so option (b)-as-specified plus
optional flush is the faithful emulation.
Keep the post-delete .ell/.xml explicit file deletion unchanged (v10
UI leaves orphans -- observed, ui_observation.md).

### 5. New signature set (signatures/v10.00.12.1507.json + version_manifest.json)

- Port the 12 PASS sigs at their v10 RVAs.
- Re-derive the 10 FAIL patterns from v10 disassembly (same pipeline as
  v9.5: Ghidra -> tools/sigcodegen.py). Targets verified to exist:
  EndCompilingProcess @0x165780 same structure; thread-check INT3
  bytes still present (ord28 dispatch shows `75 01 CC`).
- CMake globs signatures/*.json -- no build edit. VersionDescriptor
  marks 10.00.12.1507 known once the manifest entry exists.
- v10 orlib20 manifest values (pre-computed, verified against the live
  binary): fileVersion/productVersion `10.00.12.1507`,
  peTimestamp `0x6AFB75E3`, fileSize `5036072`,
  sha256 `E08849B6727947AAB5FC659DF557C57D338D9D97B90336F353307BDFA2E826D8`,
  textRva `0x1000`, textVsize `0x1FEF46`, textRawSize `0x1FF000`,
  imageBase `0x10000000`, exportCount `712`, exportNamedCount `649`,
  exportHighestOrdinal `721`, exportOrdinalBase `10`.

### 6. WHServer census constants (src/whserver_census.h:60-74 + consumers)

v10: kWhServerImageSize=345168, kWhServerTimeStamp=0x6AFB7211,
kWhServerCheckSum=0x0005A141, kWhLockVa=0x00443A58,
kWhActivityVa=0x00443A88 (byte-derived from the v10 lock callback;
verify via Ghidra xref in impl -- evidence: com_surface.md).
Refactor: the constants are `constexpr` consumed by
whserver_recycle.cpp:610 and tsdev_cli.cpp:5700, and
`whServerImageIsKnown()` returns a bare bool. Replace the flat
constexprs with a version->constants table (v9.5 entry + v10 entry);
`whServerImageIsKnown` gains a matched-version out-param (or returns
the table index / an enum) so callers load the right kWhLockVa/
kWhActivityVa pair. `tests/test_whserver_census.cpp:693-732` consumes
the same API -- update it for both entries.

### 7. Support DLL list (src/tsdev_lib.cpp:278)

`tschartxelobjmdl.dll` absent in v10; `chartingelobjmod.dll` present --
swap or append (preload is non-fatal, but keep the list honest).

### 8. Fixtures/tests

- Add a v10 orlib20 fixture (tests/fixtures/) alongside the 9.5
  baseline; sigtool unit tests run per-version.
- `tests/test_sigtool.ps1:41` hardcodes
  `signatures\v9.50.01.3344.json` (also version-string assertions at
  :7, :37, :115, :226, :237) -- parameterize per fixture DLL version
  so the suite runs against both baselines.
- Unknown-link harnesses hardcode executable v9.5 warehouse paths --
  retarget to the resolved workarea path:
  `tests/test_unknown_link_regression.ps1:534` (default
  `TradeStation 9.5` install) and `:539` (`<install>\MyWork\Bin`
  canonical Bin path); `tests/test_unknown_link_stress.ps1:94`/`:96`
  (`<TsPath>\MyWork\Bin` + full v9.5 Bin path), consumed at :264-265,
  :371-374, :483-484.
- Update `tests/run_unit_tests.ps1` inventory (SSOT) for added/removed
  test exes (Plan A deletes test_elevation_guard).
- Live gates: E2E on the real v10 warehouse -- exists/list/
  get-source/insert/modify/upsert/delete + batch; `tsdev_cli list`
  cross-checked against the TSDev Open dialog; census pass when no
  foreign clients; crash-dialog check after every op (AGENTS rule).

### 9. Docs

- KNOWLEDGE_BASE.md: add TS10 section (paths, OrlibInit@12, removed
  export, new VAs, version 10.00.12.1507).
- AGENTS.md: TS10 paths + revised elevation rules (with Plan A).
- docs/WORKING_MEMORY.md: updated with current state.
- docs/BUNDLE_README.md compat claims (ships in bundles; Plan A owns
  its elevation text): :3 ("automates the TradeStation 9.5 ..."),
  :11 ("TradeStation 10.0 is not supported"), :12-13 (v9.5 install +
  MyWork\Bin paths), :41 (`<TS>\Program\Cache`).
- Cosmetic version-string comments now stale: client.py:5 module
  docstring and tsdev_lib.h:528-531 (OrlibInit signature comment) --
  update with the code changes.

## Risks / open checks (verify during implementation)

- ord67 destroy-wrapper codegen changed (member+0x4C traversal) --
  confirm arg/RET shape before first delete E2E.
- ord70 refcount-dec register swap (esi->edi) -- same offsets,
  cosmetic.
- WHouseFlushCache arg semantics unknown (1 stack arg; likely context/
  path selector like env(param)) -- pick option (a) only if it maps to
  the old close semantics; else (b).
- +7 m_nLock-per-client assumption -- confirm live on v10 (attach,
  watch 0x443A58 delta) before relying on census numbers.
- CELBasicCompiler method signatures changed between versions (several
  mangled names differ in the export diff) -- compile output of an
  insert may differ in .ell bytes; functional equivalence verified by
  TSDev UI verify + our E2E, not by blob diffing.
- WHouseEx must still never be invoked with an unresolved/guessed
  DirName (existing guard: refuse attach when workarea unresolved).

## Suggested TVS order

1. Sigset + resolver/init path (init + exists on live warehouse).
2. Workarea path + list (COM enumeration vs UI list).
3. Insert/verify (compile) on a scratch indicator, then delete.
4. Census/recycle constants + serve broker unelevated (Plan A merged).
5. get-source/modify/upsert + batch + all supported types.
