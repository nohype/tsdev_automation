# TS10 evidence: orlib20 export surface + signatures

v9.5 baseline = tests/fixtures/orlib20_baseline.dll (9.50.01.3344,
699 exports / 636 named). v10 = 10.00.12.1507, 712 exports / 649 named,
.text RVA 0x1000 vsize 0x1FEF46. Full diff JSON:
docs\evidence\ts10\probes\compare_exports.py output.

## BREAKING: two tracked exports changed

- `_OrlibInit@8` -> renamed `_OrlibInit@12` (ord 605, RVA 0x119740):
  gained a 3rd parameter. Decompiled: param_1 = wide workdir path
  (EnsureDirectoryExists / DirectoryExists call), param_2 = context
  (passed to _CreateRte), param_3 = mode (0 => get-folder-path +
  EnsureDirectoryExists; !=0 => DirectoryExists check).
- HOW TSDev v10 calls it -- disassembled the ONLY call site in
  TSDev.exe (0x004A147F, IAT 0x56CD84):
    `push 0; push 1; push 0; call [_OrlibInit@12]`
  i.e. `OrlibInit(NULL, 1, 0)` -- same (NULL,1) as our v9.5 call plus
  trailing `0`. Followed by `_DisableELDebugger@4(3)` (unrelated).
  => Our init becomes a 3-arg typedef + `OrlibInit(NULL, 1, 0)` on v10.
- `_CloseWarehouseForCurrentThreadAndPath@4` (v9.5 ord 377): REMOVED
  from v10. Used by deleteEntry as an explicit flush (tsdev_lib.cpp
  :3513, failure => delete fails). Candidates in v10:
  - `WHouseFlushCache` (ord 712, RVA 0x1AFB30): env(param)->FUN_101d28b0;
    returns 0xFFFFFFFF on no env.
  - `_WHouseReleaseAllStorages@0` (ord 713, RVA 0x1AFD00):
    env(0)->FUN_101d4e90. Only ORPlat imports it.
  Persistence is still via OrlibExit + MDVault::SaveModule .ell writes;
  flush is belt-and-suspenders. Decide in impl: call WHouseFlushCache
  or drop the call (deletion persisted on OrlibExit as before).
- `_VerifyInputAgainstType@28` -> @32 (extra arg) -- not resolved by
  the tool; no action.

## Ordinal exports -- stable by number

Required ordinals 28, 57, 66, 67, 69, 70, 85 all exist in v10 at
shifted RVAs. Byte comparison of entry code (ord_bytes.py):
- ord28, 57, 69, 85: byte-identical modulo relocations -- same funcs.
- ord66 (alloc wrapper): same shape (`6A 58` size + SEH prologue);
  kCELCompilerSize 0x58 still holds.
- ord67 (destroy wrapper): CHANGED -- now traverses member+0x4C list
  and deletes sub-objects (`8B 47 4C 8D 77 4C...`); verify arg/RET
  shape in impl.
- ord70 (refcount dec): same logic, register swap esi->edi.
- ord28 dispatch helper still contains `75 01 CC` (JZ+1; INT3)
  thread-check -- NOP patches are still required in v10.

## Named exports the tool resolves -- all present

FindExistPos, _CreateEntryEX@24, _SaveModule_New@20,
_VerifyModule_New@20, _LoadTextFileEX@16, _LoadMasterRecsEX@16,
_GetMasterRecByType@16, GetDependencies, _DeleteDependencyList@4,
_OrlibExit@0 -- all present_shifted (same names/decorations, new RVAs).

New v10 exports of note (not needed but informational):
GetProgramC, ImportAllStudies, InstallTransferExWarning,
ReleaseGlobalCompilerObjects, WHouseFlushCache,
_ImportEldIntoCurrentWorkarea@4, _OrlibInit@12,
_PrintStringToDebugWnd@16, _VerifyInputAgainstType@32,
_WHouseReleaseAllStorages@0, GetWorkareaPath already existed.

## Signature set (sigtool verify --dll <v10 orlib20>)

Existing v9.50.01.3344 set: 12 PASS / 10 FAIL.
- PASS: StartCompilingProcess, InitGlobalLookup, GetWarehouse,
  delete_orchestrator, build_type_array, most thread_check INT3 sites
  (all at shifted RVAs -- same code, relinked).
- FAIL: EndCompilingProcess, DeleteFromTree, celprogwriter_ctor,
  find_item_get_name, bst_search_wrapper, verbatim_name_getter,
  FUN_101c36d0_thread_check_INT3, +3 other INT3 sites.
- Spot check: EndCompilingProcess exists at v10 RVA 0x165780 with the
  same logic (error-array teardown + conditional FUN_10156e90) --
  pattern drift only, targets not gone. New
  `signatures/v10.00.12.1507.json` + `version_manifest.json` entry
  needed (CMake globs signatures/*.json -- no CMake edit).
