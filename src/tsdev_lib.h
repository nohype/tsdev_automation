// tsdev_lib.h
//
// Shared wrapper module for orlib20.dll -- the "engine" for the tsdev_automation
// CLI. Encapsulates the confirmed orlib20 operation set (init, name lookup,
// entry creation, source save, compile/verify, warehouse close) behind a clean,
// RAII C++ API.
//
// The historical findings are preserved in the feasibility report and current
// catalog; the original raw record is gitignored and unavailable in a fresh
// checkout. See docs/FEASIBILITY.md Sec. 5.1 and archive/elevated_test20.cpp.
//
// This module is 32-bit only (orlib20.dll is a 32-bit PE).

#ifndef TSDEV_LIB_H
#define TSDEV_LIB_H

#include <string>
#include <memory>
#include <vector>
#include <set>
#include <windows.h>

#include "create_path_cleanup.h"  // CreatePathFailureStage (TVS-L.10 verifyModule out-param)

class ComApartmentGuard;   // forward declaration (global namespace, matches com_apartment_guard.h)

// TVS-L.13 test-only construction seam (GREEN -- implemented).
//
// TsDevLibTestConfig is an OPAQUE, forward-declared struct from the point of
// view of this PUBLIC header. Its definition lives ONLY in the internal/test-
// only header src/tsdev_lib_test_hooks.h, which is NOT included here and is
// NOT part of the public user API. The definition carries the injected COM
// API (ComApi) and a flag that simulates a later-constructor exception
// immediately after a successful COM init -- but NONE of those COM details
// appear in this public header, so no COM configuration (ComApi,
// CoInitializeEx function-pointer types, <objbase.h>) leaks into the public
// user API. Users see only an opaque struct name and a PRIVATE constructor
// they cannot call.
struct TsDevLibTestConfig;  // defined in src/tsdev_lib_test_hooks.h (test-only)

namespace tsdev {

class OrlibResolver;       // forward declaration (defined in orlib_resolver.h)

// --- Runtime log levels (TVS: CLI log levels + repeatable -v/--verbose) -----
//
// The library's stderr diagnostics are gated at RUNTIME by a process-global
// level (replacing the former compile-time TSDEV_DEBUG define). Levels are
// strictly ordered: Error=0 < Warning=1 < Info=2 < Debug=3. A message is
// emitted only when its level is <= the current level. The DEFAULT level is
// Warning, so default output is user-facing only (results + warnings +
// errors); development diagnostics stay available at higher verbosity via
// the CLI's repeatable -v/--verbose flag (1 occurrence -> Info, >=2 ->
// Debug, clamped).
enum class TsDevLogLevel : int {
    Error   = 0,
    Warning = 1,
    Info    = 2,
    Debug   = 3
};

// Set/get the process-global log level. The CLI calls tsdev_log_set_level()
// ONCE in main() right after the global flag pre-scan, BEFORE subcommand
// dispatch (and therefore before any TsDevLib construction or worker-thread
// spawn); batch worker threads and the serve broker are spawned after it is
// set, so a plain global is sufficient. Set-once at startup; not per-request.
void tsdev_log_set_level(TsDevLogLevel level);
TsDevLogLevel tsdev_log_get_level();

// Emit a log message to stderr if `level` is <= the current global level.
// `fmt` uses printf formatting (forwarded to vfprintf); output is flushed.
// ALL log output goes to stderr only -- stdout stays byte-pure for results
// and JSON. Message text is passed through verbatim (no prefixes added).
void tsdev_log_message(TsDevLogLevel level, const char* fmt, ...);

// Process-global log sink hook (set-once, like the level). When set, gated
// messages are formatted and passed to the sink INSTEAD of stderr;
// nullptr restores the default stderr write. The sink receives the complete
// formatted message (which may contain embedded newlines).
typedef void (*TsDevLogSink)(const char* formattedUtf8);
void tsdev_log_set_sink(TsDevLogSink sink);

// Debug log-file sink (CLI: --log-file <path>, env mirror TSDEV_LOG_FILE).
// When a file is open, EVERY message through tsdev_log_message() is
// appended to it as a single-line record -- at EVERY level, independent of
// the console level gate (the file always records the full diagnostic
// stream even while the console stays at the default Warning level) and
// independent of tsdev_log_set_sink() (the --pbar console sink swaps and
// clears that hook mid-run; the file must not follow it). Each record is a
// single WriteFile under a mutex on a FILE_FLAG_WRITE_THROUGH handle, so
// records stay atomic across writer threads and survive process death.
// The file is opened for APPEND, so sequential CLI invocations and a
// respawned serve broker accumulate into one stream instead of truncating
// each other. OFF by default: nothing is written unless a path is
// configured. Set-once at startup, like the level.
//   tsdev_log_open_file: open the file at `path` for append (a previously
//     open file is closed first -- test re-init support). Returns false
//     when the file cannot be opened (GetLastError() is preserved for the
//     caller's warning); the sink then stays disabled -- a logging
//     failure is never fatal.
//   tsdev_log_close_file: close the file if open (idempotent; tests).
bool tsdev_log_open_file(const wchar_t* path);
void tsdev_log_close_file();

// Process-global switch (set-once at startup, like tsdev_log_set_level)
// controlling whether verifyModule() runs the reverse-dependent traversal
// (and its master-record contract-check) for STRATEGY (category-0) roots.
// Default false = skip. A strategy cannot be a dependency target: dep-list
// entries (0xFA3/0xFA4) record FUNCTION references only, and TSDev's own
// dependent query returns empty for strategy roots -- the per-item
// whole-library scan was the dominant driver of WHServer VAS exhaustion
// while being provably vacuous for cat-0. Set true to restore the legacy
// traversal (CLI: --traverse-strategy-dependents /
// TSDEV_TRAVERSE_STRATEGY_DEPENDENTS). Categories 1/4 always traverse.
void tsdev_set_traverse_strategy_dependents(bool enabled);
bool tsdev_get_traverse_strategy_dependents();

// Confirmed warehouse types (see docs/TS_COMPONENT_TYPES.md Sec. Mapping to
// orlib20 warehouse types and Sec. Encoding formula). The enum value is the
// EXPANDED whType (= (subType << 8) | category). For types with sub-type 0
// (Strategy, Indicator, Function), expanded whType == category.
// For TradingApp, expanded whType (5122) != category (2).
enum class ComponentType : int {
    Strategy    = 0,
    Indicator   = 2,
    Function    = 1,
    TradingApp  = 5122,  // 0x1402 = (subType 0x14 << 8) | category 2
    ShowMe      = 1282   // 0x0502 = (subType 0x05 << 8) | category 2
};

// Decompose an expanded whType (the enum value) into its category and
// sub-type components. The orlib20 API functions take the CATEGORY whType
// (low 8 bits), while the .ell filename uses the full expanded whType.
// For Strategy/Indicator/Function (sub-type 0), category == expanded whType.
// For TradingApp (sub-type 0x14), category (2) != expanded whType (5122).
inline int getCategory(ComponentType type) {
    return static_cast<int>(type) & 0xFF;
}
inline int getSubType(ComponentType type) {
    return static_cast<int>(type) >> 8;
}

// Generic operation result. For compile/verify, prefer verifyModule()'s
// returned error string as the authoritative success indicator.
struct Result {
    bool        success = false;
    std::string message;
    int         progId  = 0;  // valid when success is true (where applicable)
};

// Result of a name-index existence query (enumerateRecords).
//
// The warehouse name index is the ONLY authority for name existence: the
// 0x10A-byte master record family carries NO stored name (its +0x17 field is
// a DESCRIPTION/summary text), so a match against record text is never proof
// of existence. See docs/KNOWLEDGE_BASE.md Sec. 22/23.
struct EnumerateResult {
    bool        exists = false;
    std::string storedName;  // verbatim stored name (empty if not found)
    int         progId  = 0; // ProgId (0 if not found)
    // Tri-state contract handling: false means the name-index lookup
    // machinery is missing or SEH-failing (a BROKEN lookup system). That
    // state is a FAILURE to be surfaced as an error (init-failure
    // semantics), NEVER a silent "not found"; exists/storedName/progId then
    // carry no lookup answer at all. A clean answer (exists true or false)
    // always has lookupOk == true.
    bool        lookupOk = true;
};

// RAII wrapper for an orlib20 session.
//
// Constructor:  loads orlib20.dll, pre-loads support DLLs, applies the
//               thread-check INT3 patches, resolves exports, calls
//               OrlibInit(NULL, 1), creates a hidden EDIT control.
//               Throws std::runtime_error on fatal failure.
// Destructor:   calls OrlibExit(), destroys the EDIT control.
//
// Not copyable, not movable (owns DLL handles and live window objects).
//
// Same-thread contract (HARD, TVS-L.2):
//   TsDevLib must be constructed, used, and destroyed on a single thread.
//   The COM guard (m_comGuard) initializes STA COM on the owning thread via
//   CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED) as the very first
//   effective action of the constructor -- BEFORE any SetDllDirectoryW,
//   LoadLibraryW, OrlibResolver construction, support-DLL load, patch
//   application, or OrlibInit -- and balances it with CoUninitialize as the
//   last effective action of the destructor -- AFTER OrlibExit, hidden-window
//   destruction, and patch restoration. CoInitializeEx / CoUninitialize are
//   thread-affine: balancing COM on a different thread from the one that
//   entered the apartment is undefined behavior. The owning TsDevLib is
//   non-movable and lives on a single 64 MiB worker thread; the guard shares
//   that lifetime. If COM initialization fails (any HRESULT other than S_OK
//   or S_FALSE, including RPC_E_CHANGED_MODE), the constructor throws with
//   the HRESULT in the message and performs NO orlib loading, NO window
//   creation, NO entry creation, and NO ELL/XML mutation.
class TsDevLib {
public:
    explicit TsDevLib(const wchar_t* tsPathOverride = nullptr);
    ~TsDevLib();

    TsDevLib(const TsDevLib&)            = delete;
    TsDevLib& operator=(const TsDevLib&) = delete;
    TsDevLib(TsDevLib&&)                 = delete;
    TsDevLib& operator=(TsDevLib&&)      = delete;

    // --- TVS-L.13 test-only construction seam (GREEN -- implemented) ---
    // PRIVATE constructor + friend factory. This is NOT part of the public
    // user API: it is private, and the only caller intended is the test-only
    // free function tsdev::makeTsDevLibForTest(...) declared in the INTERNAL
    // header src/tsdev_lib_test_hooks.h (NOT a public header). The parameter
    // type TsDevLibTestConfig is forward-declared above and defined in the
    // internal header, so this declaration does NOT pull ComApi / COM headers
    // into the public API.
    //
    // Contract (IMPLEMENTED in src/tsdev_lib.cpp; enforced by
    // tests/test_tsdev_com_init_seam.cpp):
    //   - Constructs the COM apartment guard with the injected ComApi
    //     (config.comApi) instead of the default real CoInitializeEx.
    //   - If the injected CoInitializeEx returns anything other than S_OK /
    //     S_FALSE (e.g. RPC_E_CHANGED_MODE, E_FAIL), throws std::runtime_error
    //     with the HRESULT in the message and performs NO SetDllDirectoryW,
    //     NO orlib20 load, NO patch application, NO OrlibInit, and NO warehouse
    //     access -- COM failure is a hard stop before every later step.
    //   - If config.throwAfterCom is true AND COM init succeeded, throws
    //     std::runtime_error immediately after the COM guard is constructed
    //     (simulating a later-constructor exception). The COM guard's
    //     destructor runs during stack unwinding and balances COM exactly
    //     once (calls the injected CoUninitialize once). No orlib20 / patch /
    //     warehouse side effect runs.
    //   - Otherwise (COM success, throwAfterCom == false) proceeds with the
    //     normal constructor body (SetDllDirectoryW, OrlibResolver, support
    //     DLLs, patches, OrlibInit, hidden EDIT control) -- identical to the
    //     public constructor above.
    explicit TsDevLib(const wchar_t* tsPathOverride,
                      const TsDevLibTestConfig& config);

    // Friend the test-only factory so it can reach the private constructor.
    // The factory is declared in src/tsdev_lib_test_hooks.h and is the SOLE
    // intended caller of the private ctor. Users have no path to it.
    friend std::unique_ptr<TsDevLib> makeTsDevLibForTest(
        const wchar_t* tsPathOverride,
        const TsDevLibTestConfig& config);

    // Look up an existing component by name.
    // Returns ProgId (>0) if found, 0 if not found.
    // sehFailed (optional): set to true only when the underlying
    // _FindExistPos call raised an SEH exception (a broken lookup system --
    // NOT the same as "not found"); false otherwise. Default nullptr keeps
    // every existing caller's contract unchanged.
    int findExistPos(const std::string& name, ComponentType type,
                     bool* sehFailed = nullptr);

    // Create a new entry in the warehouse.
    // Returns ProgId on success, 0 on failure (inspect errCode for detail).
    int createEntry(ComponentType type, const std::string& name, int& errCode);

    // Save source text into an entry (does NOT persist to disk).
    // Sets the source into the hidden EDIT control and calls SaveModule_New.
    // isVerified: true when re-saving an already-verified item (modify path);
    //   false for new items (insert path). Controls flags bit 4 (is_verified)
    //   per TSDev FUN_00452290. See docs/RE/RE_M2_SAVEMODULE_NEW.md.
    //
    // ENCODING CONTRACT: `source` must be valid UTF-8 and must not be
    // exactly 65535 bytes when encoded (the orlib20 round-trip defect);
    // see src/source_codec.h. Input violating the contract is refused
    // BEFORE any mutation (EDIT control untouched, SaveModule_New never
    // invoked) and returns false.
    // Returns true on success.
    bool saveSource(ComponentType type, int progId, const std::string& source,
                    bool isVerified = false);

    // Retrieves EasyLanguage source text for an existing item by name + type.
    // Internally encrypted items are decrypted automatically, matching TSDev.
    // Returns the source text as a string. Returns empty string on failure
    // (not found or internal error).
    std::string getSource(ComponentType type, const std::string& name);

    // Name-index existence query. The warehouse name index (KB Sec. 22/23)
    // is the ONLY authority for name existence -- master records carry NO
    // stored name (record +0x17 is a DESCRIPTION/summary field), so record
    // text is never matched against the query. The lookup is the name-index
    // path: FUN_101d37d0 (BST search wrapper, __thiscall:
    //     ECX=warehouse, stack=(typeFilter, name, *outNode); RET 0xC) +
    //     FUN_101c8380 (verbatim name getter, __fastcall: ECX=node pointer,
    //     no stack args; RET -- returns char* from the warehouse node at
    //     offset +0x1D). FUN_101d37d0 finds the BST node for the item name;
    //     FUN_101c8380 reads the verbatim stored name directly from that
    //     node. (FUN_101aa720 was the original candidate but was found to
    //     return the ProgId -- not the verbatim name -- in non-server mode,
    //     so it cannot be used to get the verbatim name; it is retained as
    //     m_pFindItemGetName for reference only.) The stored name comes
    //     from the WAREHOUSE, not from source text (HARD RULE 0).
    //     ProgId is obtained separately via FindExistPos.
    // Degraded mode fails loudly (EnumerateResult::lookupOk == false) when
    // the name-index machinery is missing or SEH-failing: a broken lookup
    // system is an error, never a silent "not found".
    EnumerateResult enumerateRecords(ComponentType type,
                                     const std::string& searchName);

    // List the verbatim stored names of ALL items of a given type, from the
    // WHServer IWHouse name index (src/whserver_names.h -- the proven
    // ProgramsCountByType/NextId/ProgramById walk; the 0x10A-byte master
    // record carries NO stored name, so the name index is the only
    // authoritative name source). Runs on the owning thread (same-thread
    // contract above): the COM provider binds on that STA and never marshals
    // a QI across apartments. `outNames` is filled (previous contents
    // discarded) with the names in name-index walk order - NO sorting, NO
    // deduplication. An empty type is SUCCESS with zero names. The returned
    // vector length is the AUTHORITATIVE element count: when it disagrees
    // with the server-side count the walk wins and a Warning is logged.
    // Returns false only on real failure (COM activation failure, RPC/Invoke
    // errors, SEH in a COM call, thread failure); on failure `outNames` is
    // left EMPTY (any partial names are discarded). The orchestration itself
    // is the pure, unit-tested collectTypeNames() over an IWhNameSource
    // seam (tests/test_list_items.cpp drives it with a fake provider).
    bool listItems(ComponentType type, std::vector<std::string>& outNames);

    // Compile and verify an entry. Persists the .ell file on success.
    // Creates a CELCompiler object, sets its fields, calls
    // StartCompilingProcess + VerifyModule_New + EndCompilingProcess, then
    // destroys the compiler object.
    // Returns the compilation error string (empty string == success).
    // Uses the internal hidden EDIT control (m_editorHwnd) -- the same
    // control saveSource uses -- for both VerifyModule_New and the
    // CELCompiler +0x18 field.
    //
    // TVS-L.10: verifyModule no longer owns create-path partial-entry
    // cleanup (that was the TD-001 incidental !errors.empty() branch keyed
    // off the process-global g_lastCreated, which is now removed). The
    // SINGLE create-path cleanup owner is doInsert in the CLI, which calls
    // requiresCreatePathCleanup() after every post-createEntry failure.
    // To let doInsert report WHICH verify-internal path failed (and to make
    // coverage of every failure mode explicit), verifyModule optionally
    // writes the failure stage to `*outStage`:
    //   * nullptr (default) -- stage not reported (used by modifyEntry, which
    //     operates on an existing entry and must never trigger create-path
    //     cleanup).
    //   * non-null  -- set to the matching CreatePathFailureStage enumerator
    //     on every non-empty (failure) return path: OOM, SEH in ctor /
    //     StartCompiling / VerifyModule_New, and compile errors. Left
    //     untouched on the success (empty-string) return.
    std::string verifyModule(ComponentType type, int progId,
                             CreatePathFailureStage* outStage = nullptr);

    // M.4b.1: Link a module after verification to populate the dep-list
    // cache with 0xFA3 (function-call) dependency entries. TSDev calls
    // orlib20 Ordinal_69 (FUN_101a3e00) before AND after _VerifyModule_New.
    // For newly created items the pre-verify link fails (no object code
    // yet); this post-verify call reads the now-compiled object code and
    // caches the linked record at module+0x23d so subsequent Ordinal_85
    // (linker) calls return a record with 0xFA3 entries. Emulates TSDev
    // FUN_004d8fb0 (post-verify Ordinal_28 + Ordinal_69 + Ordinal_70).
    // Returns true on success (linked record created and cached), false
    // on failure or if exports are not resolved. SEH-protected.
    bool linkModule(ComponentType type, int progId);

    // Refresh the warehouse cache so that the cached _LoadMasterRecsEX@16
    // enumeration sees items created/modified/deleted in the same process.
    // If [warehouse+0x5E] (COM interface) is NULL, dispatches cmd 0x0F to
    // initialize it. Then sets [warehouse+0x12] = 0xC and dispatches
    // cmd 0x4E via FUN_101d2630.
    // Defensive: skips silently on any failure. SEH-protected. Should be
    // called before enumerateRecords().
    void refreshCache();

    // Close/flush the warehouse for the current thread. Safe to call once at
    // the end of a batch of operations; the destructor does NOT call this.
    // Returns false when the underlying close call raises an SEH exception;
    // callers must not report a successful operation/session after that
    // failure. A true result means the close call completed; it is not a
    // separate persistence guarantee.
    // NOTE: When called with NULL (0), the warehouse may not actually be
    // closed due to an internal path-mismatch in orlib20. This is acceptable
    // for the delete flow -- the deletion is persisted via OrlibExit (in the
    // destructor) and the in-memory BST is updated via DeleteFromTree.
    bool closeWarehouse();

    // Delete an existing component. Returns true if deleted, false if not
    // found, if the explicit warehouse close raises SEH, OR if a delete-path
    // disk-cleanup failure occurred (TVS-L.12). The
    // flow (confirmed via Frida trace of live TSDev.exe):
    //   FindExistPos(name, whType) ->
    //   FUN_101ae660 (delete orchestrator: __fastcall ECX=whType, EDX=progId)
    //     -- loads program, marks deleted, runs CELProgramWriter cleanup,
    //       sends command 0x4E (cache reset) and command 0x17 (save/commit) ->
    //   InitGlobalLookup -> DeleteFromTree(globalLookup, whType, progId, 3) ->
    //   closeWarehouse (explicit flush; failure returns false) ->
    //   OrlibExit (in destructor, persists the deletion) ->
    //   delete .ell/.xml files via Windows API.
    //
    // TVS-L.12: step 5 (delete .ell/.xml) consults
    // deleteDiskCleanupErrorFailsResult() for EACH DeleteFileA call. A real
    // removal failure (e.g. ERROR_ACCESS_DENIED -- artifact present but could
    // not be removed) now makes deleteEntry return false instead of
    // unconditionally returning true. ERROR_SUCCESS and ERROR_FILE_NOT_FOUND
    // remain non-failures (idempotent absence is not a failure). When false is
    // returned due to a disk-cleanup failure, the orchestrator has ALREADY run
    // (the warehouse entry was removed); only the on-disk artifact(s) remain.
    //
    // `diskCleanupErrorOut` (optional, may be nullptr): when provided and
    // deleteEntry returns false due to a disk-cleanup failure, it is populated
    // with a human-readable description of the residual artifact(s) -- the path
    // and the Windows error code for each DeleteFileA that failed the
    // decision. It is left untouched for non-cleanup failures (not found /
    // orchestrator SEH) so a caller can distinguish "warehouse entry removed,
    // disk cleanup failed" (non-empty) from an earlier failure (empty). This
    // mirrors the existing createEntry(..., int& errCode) out-parameter
    // pattern; it is a diagnostic channel only and does not introduce a new
    // error code or hierarchy.
    bool deleteEntry(ComponentType type, const std::string& name,
                     bool flush = true,
                     std::string* diskCleanupErrorOut = nullptr);

    // Modify an existing component's EasyLanguage source and recompile/re-verify.
    // Flow (reuses the existing INSERT primitives directly -- no new orlib20
    // calls, no new RVAs):
    //   findExistPos(name, type) -> lookup existing ProgId
    //     - if not found (progId <= 0): return Result{success=false,
    //       message="component not found"}
    //   saveSource(type, progId, newSource) -> replace source in the existing
    //     entry (the ProgId does NOT change -- no createEntry)
    //   verifyModule(type, progId) -> recompile + reverify + persist .ell
    //     - if verifyModule returns a non-empty error string (compilation
    //       failed): return Result{success=false, message=<error>,
    //       progId=progId} -- fail loudly with the error
    //     - if verifyModule returns an empty string (success): return
    //       Result{success=true, message="", progId=progId}
    // The .ell file is updated on disk via verifyModule's existing
    // persistence path (the real finalization path runs end-to-end).
    Result modifyEntry(ComponentType type, const std::string& name,
                       const std::string& newSource);

    // Check whether the .ell file for a given entry exists on disk.
    bool ellFileExists(ComponentType type, int progId);

    // Check whether the .xml (debug symbols) file for a given entry exists on disk.
    bool xmlFileExists(ComponentType type, int progId);

    // Return the full path of the .ell file for a given entry.
    std::string getEllPath(ComponentType type, int progId);

    // Return the full path of the .xml (debug symbols) file for a given entry.
    std::string getXmlPath(ComponentType type, int progId);

    // Return the discovered MyWork\Bin path (narrow, for .ell/.xml file paths).
    // The returned pointer is borrowed: it is valid only until the next
    // ensureWorkareaResolved() first-success reassigns the member (i.e.
    // dereference it immediately, never cache it across other calls).
    const char* getMyWorkBinPath() const;

    // Return the discovered MWRKArea.wrk path (narrow, for debug logging / tests).
    // Same borrowed-pointer contract as getMyWorkBinPath().
    const char* getWrkPath() const;

    // The workarea root dir derived WITHOUT touching orlib (no env bind).
    // The recycle engine's MyWork resolver must use this: GetWorkareaPath
    // binds the process-global default env -- the same env item ops use --
    // so calling it pre-ForceShutDown corpse-binds that env after the kill
    // (live-proven: every later lookup silently reports "not found").
    std::wstring getMyWorkDirPathNoAttach() const;

    // The normalized TradeStation install root selected at init (registry
    // auto-discovery or --ts-path override), e.g.
    // C:\Program Files (x86)\TradeStation 10.0 -- no trailing separator.
    const std::wstring& getTsInstallRoot() const { return m_tsRoot; }

    // M.4b.1: Warehouse-level reverse-dependent (Callers) enumeration
    // primitive. Drives the orlib20 warehouse worker-thread command protocol
    // (cmd 0x0D -> cmd 0x3B) -- the SAME mechanism TSDev.exe uses
    // (FUN_004cad90 / FUN_004D91E0; see
    // docs/RE/RE_M4_REVERSE_DEPENDENT_REVALIDATION.md Sec. 9). Read-only: does
    // NOT compile, verify, or modify any item.
    //
    // Flow:
    //   1. Resolve the root item's ProgId via findExistPos.
    //   2. Get the warehouse singleton (callGetWarehouse).
    //   3. Set warehouse+0x12 = category, warehouse+0x16 = ProgId.
    //   4. Dispatch cmd 0x0D (ProgramById) via callCmdDispatcher -- stores the
    //      root CELProgram record at warehouse+0x5e.
    //   5. Dispatch cmd 0x3B (IProgram::Callers) via callCmdDispatcher --
    //      populates the reverse-dependent SafeArray at warehouse+0x26.
    //   6. Guard: warehouse+0x4e == 0 (status/error).
    //   7. Read the SafeArray from warehouse+0x26, parse entries per Sec. 9.7.
    //   8. Return a vector of CallerInfo.
    //
    // All orlib20 calls are SEH-protected. Returns an empty vector on any
    // failure (not found, warehouse unavailable, SEH, status error). The
    // SafeArray is destroyed after parsing (matching TSDev's
    // FUN_004cad90 behavior).
    struct CallerInfo {
        std::string name;      // verbatim stored name from the SafeArray entry
        int category;          // 2-byte type/category field from the entry
        int progId;            // 4-byte ID-like field from the entry (ProgId)
    };
    std::vector<CallerInfo> enumerateCallers(ComponentType type,
                                             const std::string& name);
    // ProgId-based overload: the warehouse cmd 0x0D takes a ProgId directly,
    // so callers that already have the ProgId can bypass the name lookup
    // (findExistPos), which can fail for existing items when the BST is not
    // initialized or has different name casing.
    std::vector<CallerInfo> enumerateCallersByProgId(ComponentType type,
                                                     int progId);

private:
    // --- COM apartment guard (TVS-L.2) ---
    // Declared FIRST among the members that participate in the init/teardown
    // sequence so it is constructed first (CoInitializeEx runs before any
    // SetDllDirectoryW / LoadLibraryW / OrlibResolver / patch / OrlibInit)
    // and destructed LAST (CoUninitialize runs after the destructor body's
    // OrlibExit + hidden-window destruction + patch restoration, and after
    // every other member's destructor -- members are destructed in reverse
    // declaration order). PIMPL via unique_ptr so the ComApartmentGuard
    // definition (com_apartment_guard.h) is not required in this header.
    // The default ComApi binds the real CoInitializeEx / CoUninitialize.
    std::unique_ptr<ComApartmentGuard> m_comGuard;

    // --- OrlibResolver (TVS-B.5) ---
    std::unique_ptr<OrlibResolver> m_resolver;  // owns the DLL load + all resolution
    void*      m_pDeleteOrchestrator = nullptr;  // Target 8, resolved by signature scan
    uintptr_t  m_errArrayPtrRva      = 0;        // data global, resolved by instruction extraction
    uintptr_t  m_errCountRva         = 0;        // data global, resolved by instruction extraction
    uintptr_t  m_errHinstRva         = 0;        // data global, resolved by instruction extraction
    uintptr_t  m_threadCheckRvas[16] = {};       // RVAs of the 16 thread-check patch sites,
                                                 // cached BEFORE patching for restoration.
    unsigned char m_threadCheckOriginalBytes[16] = {};  // original byte (0xCC) at each
                                                       // thread-check site, saved BEFORE
                                                       // patching for restoration.
    bool       m_patchesApplied = false;         // true once at least one patch has
                                                 // been applied; set after EACH
                                                 // successful patch (TD-002) so the
                                                 // destructor restores whatever was
                                                 // actually applied. Each restoration
                                                 // is guarded by its cached RVA.
    bool       m_orlibInitialized = false;       // true once OrlibInit succeeds; gates
                                                 // OrlibExit in the destructor so a
                                                 // partially-constructed instance does not
                                                 // call OrlibExit without a prior init.

    HWND       m_editorHwnd   = nullptr;  // hidden EDIT control for source text
    HWND       m_editorParent = nullptr;  // STATIC parent of the EDIT control
    std::string m_lastSource;             // source saved by saveSource (for error line/col computation)

    // --- TS install path (TVS-B.7) ---
    std::wstring m_tsRoot;       // normalized install root, e.g. C:\...\TradeStation 10.0
    std::wstring m_tsProgramDir; // <root>\Program (wide, for SetDllDirectoryW)
    // Resolved LAZILY (v10): GetWorkareaPath attaches ~6 refs to WHServer's
    // m_nLock at call time -- resolving at construction would attach before
    // the first warehouse dispatch and break the recycle engine's
    // never-attached-site precondition (own contribution must be 0).
    // Callers must use ensureWorkareaResolved()/the getters; the fields stay
    // empty until first use.
    mutable std::string  m_myWorkBin;    // <workarea>\Bin (narrow, for .ell/.xml paths)
    mutable std::string  m_wrkPath;      // <workarea>\MWRKArea.wrk (narrow, for debug logging)
    // Lazily resolve m_myWorkBin/m_wrkPath via the GetWorkareaPath export
    // (FOLDERID_Documents fallback). Attaches the process to WHServer on the
    // orlib call -- safe only where a warehouse attach is imminent anyway.
    // Returns false with fields left empty when resolution fails.
    // UNSYNCHRONIZED by design: every caller must be on the owning STA
    // thread (the watchdog/monitor threads never call into TsDevLib).
    bool ensureWorkareaResolved() const;

    // --- Resolved orlib20 exports (all __stdcall, decorated) ---
    // v10: _OrlibInit@12 -- (const wchar_t* workDirPath, int contextId,
    // int mode); TSDev.exe v10 calls OrlibInit(NULL, 1, 0).
    typedef BOOL (__stdcall *OrlibInit_t)(const wchar_t* workDirPath,
                                          int contextId, int mode);
    typedef BOOL (__stdcall *OrlibExit_t)(void);
    typedef int  (__stdcall *FindExistPos_t)(const char* name, int warehouseType);
    typedef int  (__stdcall *CreateEntryEX_t)(int whType, int secondary,
                                              const char* name, int param4,
                                              char param5, int* errCode);
    typedef int  (__stdcall *SaveModule_New_t)(int warehouseType, int progId,
                                               void* arg3, HWND editorHwnd,
                                               void* arg5);
    typedef int  (__stdcall *VerifyModule_New_t)(HWND hwnd, int warehouseType,
                                                 int progId, int flag,
                                                 void* compilerObj);
    typedef void (__stdcall *CloseWarehouse_t)(int param);
    typedef HGLOBAL (__stdcall *LoadTextFileExFn)(void* unused, int whType,
                                                  int progId, void* password);
    typedef int (__stdcall *LoadMasterRecsExFn)(int category, HGLOBAL* outBuf,
                                                const char* path, int filterMode);
    // _GetMasterRecByType@16 -- __stdcall, 4 params (category, subtype,
    // index=ProgId, outBuf). Returns 1 on success (record found and copied
    // to outBuf), 0 on failure (not found or warehouse unavailable).
    // The record is 0x10A bytes with the stored name at offset 0x17.
    // Dispatches cmd 0x0D via FUN_101d2a50 (local mode) -- requires the
    // FUN_101d2a50_thread_check_INT3 patch.
    typedef int (__stdcall *GetMasterRecByTypeFn)(int category, int subType,
                                                  int index, void* outBuf);
    // Historical M.4 diagnostics: GetDependencies (orlib20 ordinal 487,
    // RVA 0x153F00) is a forward-dependency export (__stdcall, 4 args,
    // RET 0x10). The M.4 evidence found its 0xFA4 type-code check does not
    // match the 0xFA3 entries written by the compiler, so the production
    // reverse-dependent path does not use it. These typedefs remain only for
    // the resolver/diagnostic surface; enumerateReverseDependents uses the
    // linker and linked per-element dep-lists below.
    typedef HGLOBAL (__stdcall *GetDependenciesFn)(int whType, int progId,
                                                    int elementIndex,
                                                    int* outDepCount);
    // Historical diagnostic cleanup export: _DeleteDependencyList@4 (orlib20
    // ordinal 397, RVA 0x1A9150), __stdcall, 1 arg, RET 0x4.
    typedef void (__stdcall *DeleteDependencyListFn)(void* list);
    // Workstream M slice M.4: linker-based reverse-dependency helpers.
    // Ordinal_28 (RVA 0x1A6340): __stdcall, 4 args (category, progId,
    // flag, outBuf). Returns 1 on success; writes a 0x10A-byte partial record.
    // Ordinal_70 (RVA 0x15E390): __stdcall, 2 args (rec, flag). Releases a
    // refcounted record returned by the linker.
    // Ordinal_69 (RVA 0x1A9FB0): __cdecl (RET C3, caller cleans up 12
    // bytes), 3 args (category, progId, partialBuf). Links a module:
    // reads object code from the .ell file, resolves forward dependencies
    // (populating 0xFA3 dep-list entries), and caches the linked record
    // at module+0x23d. TSDev calls this BEFORE _VerifyModule_New
    // (pre-verify link) and AFTER verify succeeds for categories 0/1/4
    // (post-verify re-link in FUN_004d8fb0). For newly created items the
    // pre-verify link fails (no object code yet); calling Ordinal_69
    // after verify populates the dep-list cache so subsequent Ordinal_85
    // (linker) calls return a record with 0xFA3 entries. Returns a linked
    // record pointer (refcounted -- release via Ordinal_70) or 0 on failure.
    typedef void* (__cdecl *Ordinal69Fn)(int category, int progId,
                                         void* partialBuf);
    typedef unsigned int (__stdcall *Ordinal28Fn)(int category, int progId,
                                                  int flag, void* outBuf);
    typedef int (__stdcall *Ordinal70Fn)(void* rec, int flag);

    OrlibInit_t          m_pOrlibInit       = nullptr;
    OrlibExit_t          m_pOrlibExit       = nullptr;
    FindExistPos_t       m_pFindExistPos    = nullptr;
    CreateEntryEX_t      m_pCreateEntry     = nullptr;
    SaveModule_New_t     m_pSaveModuleNew   = nullptr;
    VerifyModule_New_t   m_pVerifyModule    = nullptr;
    CloseWarehouse_t     m_pCloseWarehouse  = nullptr;
    LoadTextFileExFn     m_loadTextFileEx   = nullptr;
    LoadMasterRecsExFn   m_loadMasterRecsEx = nullptr;
    GetMasterRecByTypeFn m_getMasterRecByType = nullptr;
    GetDependenciesFn    m_getDependencies    = nullptr;
    DeleteDependencyListFn m_deleteDependencyList = nullptr;
    // Workstream M slice M.4: linker-based reverse-dependency state.
    Ordinal28Fn          m_ord28            = nullptr;  // partial-record copy
    Ordinal69Fn          m_ord69            = nullptr;  // link module (populate deps)
    Ordinal70Fn          m_ord70            = nullptr;  // release linked record
    void*                m_linkerRaw        = nullptr;  // ordinal 85, inline-asm call

    // --- Resolved internal functions (by RVA from orlib20 base) ---
    // RVAs are resolved at runtime via signature scan; see
    // signatures/v10.00.12.1507.json for the per-target RVAs.
    // StartCompilingProcess: __cdecl, no args
    typedef void (__cdecl *StartCompilingProcess_t)(void);
    // EndCompilingProcess: __fastcall, 1 arg
    typedef void (__fastcall *EndCompilingProcess_t)(int param);
    // Workstream M slice M.1: CELCompiler alloc+ctor and dtor+free are now
    // resolved by orlib20 ORDINAL (66 / 67), not by signature scan of the
    // raw ctor/dtor. The typedefs are declared locally here (structurally
    // identical to tsdev::CELCompilerAllocFn / tsdev::CELCompilerDestroyFn
    // in orlib_resolver.h -- function pointer types with the same signature
    // convert implicitly). See docs/M1_HANDOFF.md Sec. R-M.1.1; the underlying raw
    // Ghidra note is historical/transient and unavailable in a fresh checkout.
    //   Ordinal 66: __cdecl, no args, returns void* (alloc + construct).
    //   Ordinal 67: __stdcall, one arg (void* p), returns void (dtor + free).
    typedef void* (__cdecl *CELCompilerAlloc_t)(void);
    typedef void  (__stdcall *CELCompilerDestroy_t)(void*);
    // Workstream M slice M.3: 0x40A library-change notification sender
    // resolved by orlib20 ORDINAL 57 (FUN_101526f0). __stdcall, RET 8
    // (2 dword args): (unsigned short category, unsigned short progId).
    // Internally packs lParam=(category<<16)|(progId&0xFFFF), wParam=0,
    // msg=0x40A, calls tslib!PosMessageToClients. Always returns 1 (the
    // return value is NOT a delivery guarantee -- see
    // docs/RE/RE_M3_0x40A_NOTIFICATION.md Sec. 3.1). The typedef is declared
    // locally here (structurally identical to tsdev::NotifyLibChangedFn in
    // orlib_resolver.h). See docs/RE/RE_M3_0x40A_NOTIFICATION.md Sec. 1.2.
    typedef void (__stdcall *NotifyLibChanged_t)(unsigned short category,
                                                 unsigned short progId);
    // InitGlobalLookup: __cdecl, no args
    // Returns pointer to the global lookup object (used as `this` for
    // DeleteFromTree). Confirmed via Frida trace.
    typedef void* (__cdecl *InitGlobalLookup_t)(void);
    // DeleteFromTree: __thiscall (ecx=globalLookup, stack: whType, progId,
    // flag). Internally calls RemoveMetaDataModules when
    // flag != 0. MSVC C++ has no direct __thiscall function-pointer type, so
    // this is stored as void* and invoked via inline asm in a POD-only helper.
    // (See callDeleteFromTree in the .cpp.)
    // GetWarehouse: __cdecl, 1 arg (path, 0=default).
    // Returns pointer to the per-thread warehouse object.
    // Used by FindExistPos and _GetMasterRecByName internally.
    typedef void* (__cdecl *GetWarehouse_t)(int pathParam);

    StartCompilingProcess_t m_pStartCompiling = nullptr;
    EndCompilingProcess_t   m_pEndCompiling   = nullptr;
    // Workstream M slice M.1: CELCompiler alloc/destroy resolved by ordinal
    // (66/67) instead of signature scan. Stored as the local typedefs
    // (CELCompilerAlloc_t / CELCompilerDestroy_t), which are structurally
    // identical to tsdev::CELCompilerAllocFn / tsdev::CELCompilerDestroyFn.
    CELCompilerAlloc_t      m_pCELCompilerAlloc   = nullptr;
    CELCompilerDestroy_t    m_pCELCompilerDestroy = nullptr;
    // Workstream M slice M.3: 0x40A notification sender resolved by ordinal
    // (57). Stored as the local typedef (NotifyLibChanged_t), which is
    // structurally identical to tsdev::NotifyLibChangedFn. nullptr in
    // production if ordinal 57 resolution failed (notification silently
    // skipped -- see docs/RE/RE_M3_0x40A_NOTIFICATION.md Sec. 3.1).
    NotifyLibChanged_t      m_pNotifyLibChanged   = nullptr;
    InitGlobalLookup_t      m_pInitGlobalLookup = nullptr;
    void*                   m_pDeleteFromTree   = nullptr;
    GetWarehouse_t          m_pGetWarehouse     = nullptr;
    // FUN_101d2630 -- the generic command dispatcher (__thiscall:
    // ECX=warehouse, stack=commandId). Already INT3-patched at offset 36.
    // Stored as void* and invoked via inline asm in a POD-only helper
    // (callCmdDispatcher) because MSVC has no direct __thiscall function-
    // pointer type. Used by refreshCache() to dispatch cmd 0x4E.
    void*                   m_pCmdDispatcher    = nullptr;
    // FUN_101d3a50 -- the cmd 0x0F dispatch helper (__thiscall:
    // ECX=warehouse, stack=typeArray, progId, &outParam). Already INT3-patched
    // (FUN_101d3a50_thread_check_INT3). Stored as void* and invoked via
    // inline asm in callCmd0FDispatcher. Used by refreshCache() to set
    // [warehouse+0x5E] (COM interface) before dispatching cmd 0x4E.
    void*                   m_pCmd0FDispatcher   = nullptr;
    // FUN_101d7fa0 -- the type-array builder (__stdcall: 2 stack args --
    // category, outArray). Stored as void* and invoked via inline asm in
    // callBuildTypeArray. Used by refreshCache() to build the type array
    // needed by the cmd 0x0F dispatch.
    void*                   m_pBuildTypeArray    = nullptr;
    // FUN_1000ff80 -- the CELProgramWriter constructor (__fastcall:
    // ECX=buffer). Stored as void* and invoked via inline asm in
    // callCelProgramWriterCtor. Used by refreshCache() to initialize the
    // output buffer before calling FUN_101d3a50 (cmd 0x0F dispatch).
    void*                   m_pCelProgWriterCtor = nullptr;
    // FUN_101d2990 -- the cmd 0x0D dispatch helper (__thiscall:
    // ECX=warehouse, stack=type, param). Already INT3-patched
    // (FUN_101d2990_thread_check_INT3). Stored as void* and invoked via
    // inline asm in callCmd0DDispatcher. Used by refreshCache() to obtain
    // the correct COM interface (from the server-side cache) at
    // [warehouse+0x5E], which cmd 0x08 (type select, used by
    // _LoadMasterRecsEX@16) reads to enumerate records. The cmd 0x0F
    // interface is stale after create/modify; cmd 0x0D gets a fresh one.
    void*                   m_pCmd0DDispatcher   = nullptr;
    // FUN_101aa720 -- find item by name + get verbatim stored name
    // (__fastcall: ECX=searchName, EDX=componentType, stack=warehouse,
    // outVerbatimName; RET 0x8). Stored as void* and invoked via inline asm
    // in callFindItemGetName. SUPERSEDED / DEAD CODE (retained for
    // reference only): was the original lookup candidate but was found to
    // return the ProgId (not the verbatim name) in non-server mode, so it
    // cannot be used to get the verbatim name. enumerateRecords()'s
    // name-index lookup uses FUN_101d37d0 (m_pBstSearchWrapper) +
    // FUN_101c8380 (m_pVerbatimNameGetter) instead.
    void*                   m_pFindItemGetName   = nullptr;
    // FUN_101d37d0 -- BST search wrapper (non-server mode)
    // (__thiscall: ECX=warehouse, stack=(typeFilter, name, *outNode);
    // RET 0xC). Stored as void* and invoked via inline asm in
    // callBstSearchWrapper. Used by enumerateRecords()'s name-index lookup
    // to find the BST node for a given item name.
    void*                   m_pBstSearchWrapper   = nullptr;
    // FUN_101c8380 -- verbatim name getter (__fastcall: ECX=node pointer,
    // no stack args; RET). Stored as void* and invoked via inline asm in
    // callVerbatimNameGetter. Used by enumerateRecords()'s name-index
    // lookup to get the verbatim stored name from the BST node found by
    // FUN_101d37d0.
    void*                   m_pVerbatimNameGetter = nullptr;

    // --- Workstream M slice M.1: test-only compiler-ready hook ---
    // Optional callback populated from TsDevLibTestConfig::onCompilerReady
    // during construction via makeTsDevLibForTest (the private test-only
    // ctor). When non-null, verifyModule() invokes it immediately BEFORE the
    // _VerifyModule_New call (after StartCompilingProcess and after the
    // +0x00/+0x04 result-field pre-zeroing), giving a test live read access
    // to the 0x58-byte CELCompiler object state. Stored as a plain
    // function pointer (NOT a TsDevLibTestConfig member) so the public
    // header does not need to include tsdev_lib_test_hooks.h or know the
    // struct definition. Always nullptr for the public ctor (production).
    //
    // Signature: void(*)(void* compilerMem, int componentType, int progId)
    //   compilerMem    -- pointer to the live CELCompiler object
    //   componentType  -- static_cast<int>(type) being verified
    //   progId         -- the ProgId passed to verifyModule
    void (*m_onCompilerReady)(void* compilerMem, int componentType,
                              int progId) = nullptr;

    // --- Workstream M slice M.2: test-only save-module-ready hook ---
    // Optional callback populated from
    // TsDevLibTestConfig::onSaveModuleNewReady during construction via
    // makeTsDevLibForTest (the private test-only ctor). When non-null,
    // saveSource() invokes it immediately BEFORE the _SaveModule_New@20
    // call, capturing the flags word (arg3) and password buffer (arg5) so a
    // test can assert the TSDev-parity values. Stored as a plain function
    // pointer (NOT a TsDevLibTestConfig member) so the public header does
    // not need to include tsdev_lib_test_hooks.h or know the struct
    // definition. Always nullptr for the public ctor (production).
    //
    // Signature:
    //   void(*)(const unsigned int* flags, const char* passwordBuf,
    //           int passwordBufSize, int componentType, int progId)
    //   flags          -- pointer to the non-NULL flags word passed as arg3 by
    //                    current production saveSource(): category bits plus
    //                    0x60, with 0x10 added when re-saving a verified item.
    //   passwordBuf    -- pointer to the non-NULL 64-byte buffer passed as arg5;
    //                    it is zero-initialized first, then the 10-byte
    //                    internal default string is copied into its leading
    //                    bytes, leaving only the unused tail zero.
    //   passwordBufSize-- buffer size (64 in current production).
    //   componentType  -- static_cast<int>(type) being saved.
    //   progId         -- the ProgId passed to saveSource.
    void (*m_onSaveModuleNewReady)(const unsigned int*, const char*,
                                   int, int, int) = nullptr;

    // --- Workstream M slice M.3: test-only notify-ready hook ---
    // Optional callback populated from TsDevLibTestConfig::onNotifyReady
    // during construction via makeTsDevLibForTest (the private test-only
    // ctor). When non-null, verifyModule() (on the success path) and
    // deleteEntry() (on the success path, gated category != 4 -- read-only
    // Function (cat 4) only; editable Function (cat 1) deletes DO send) invoke it
    // immediately BEFORE the 0x40A notification would be sent via orlib20
    // Ordinal_57, capturing the (msg, wParam, lParam) tuple plus the
    // affected componentType and progId so a test can assert the
    // TSDev-parity packing (msg=0x40A, wParam=0,
    // lParam=(category<<16)|(ProgId&0xFFFF)). Stored as a plain function
    // pointer (NOT a TsDevLibTestConfig member) so the public header does
    // not need to include tsdev_lib_test_hooks.h or know the struct
    // definition. Always nullptr for the public ctor (production).
    //
    // Signature:
    //   void(*)(UINT msg, WPARAM wParam, LPARAM lParam,
    //           int componentType, int progId)
    //   msg           -- 0x040A (the message ID about to be posted).
    //   wParam        -- 0.
    //   lParam        -- (category << 16) | (ProgId & 0xFFFF).
    //   componentType -- static_cast<int>(type) of the affected module.
    //   progId        -- the ProgId of the affected module.
    void (*m_onNotifyReady)(UINT, WPARAM, LPARAM, int, int) = nullptr;

    // Optional callback populated from
    // TsDevLibTestConfig::onReverseDependentRevalidationReady during
    // construction via the private test-only ctor. nullptr in production
    // (public ctor leaves it unset). Invoked by verifyModule() during the
    // linker-based reverse-dependent revalidation path (M.4). CLI-created
    // object-code version=0 can block dependency discovery; see M.3b.
    void (*m_onReverseDependentRevalidationReady)(
        int, int, int, int, int, int, int, int, int) = nullptr;

    // M.4: Old master record capture for contract-change detection.
    // Intended contract: capture the old record before saveSource() and compare
    // it with the new record after verifyModule(). The capture is currently
    // missing from saveSource() and is an escalated M.4 blocker; verifyModule()
    // only consumes m_oldMasterRec when m_hasOldMasterRec is true.
    bool m_hasOldMasterRec = false;
    unsigned char m_oldMasterRec[0x10A] = {};

    // --- Helpers ---
    HWND createHiddenEditControl();
    // Decode source as strict UTF-8 and place it into the hidden EDIT
    // control. Returns false (control untouched) when the bytes are not
    // valid UTF-8 -- defense-in-depth at the encoding boundary; callers
    // validate through source_codec first, so a false here means the
    // caller skipped validation. See src/source_codec.h for the contract.
    bool setSourceText(HWND hwnd, const std::string& source);
    void applyThreadCheckPatches();
    std::string readErrorsFromArray(const std::string* source);

    // TVS-L.13: shared post-COM initialization body. Called by BOTH the
    // public ctor and the private test-only ctor AFTER the COM apartment guard
    // has been constructed and verified initialized (S_OK / S_FALSE). This
    // avoids duplicating the ~110-line init sequence (SetDllDirectoryW,
    // OrlibResolver, support DLLs, patches, OrlibInit, hidden EDIT control)
    // across the two constructors. It is a private implementation detail --
    // not part of the public API -- and exists solely to keep the two
    // construction paths behaviorally identical past the COM-init step.
    void initAfterCom(const wchar_t* tsPathOverride);

    // M.4: Enumerate reverse dependents of a root module by scanning linked
    // per-element dependency lists. Returns a list of (progId, category,
    // subtype) for each warehouse record whose linked dep-list includes
    // rootProgId. Uses the linker (ordinal 85) + Ordinal_28/70 +
    // _LoadMasterRecsEX@16. SEH-protected. Does NOT modify warehouse state.
    struct ReverseDependent {
        int progId;
        int category;
        int subtype;
    };
    std::vector<ReverseDependent> enumerateReverseDependents(
        int rootProgId, int rootCategory);

    // M.4: Reverse-dependent revalidation traversal. Recursively revalidates
    // all reverse dependents of the root module, matching TSDev FUN_004D91E0.
    // Uses an explicit visited-set, but cycle termination is not established
    // when contractChanged=true; cycle safety remains an M.4 blocker.
    void traverseReverseDependents(
        ComponentType rootType, int rootProgId,
        void* compilerMem,
        bool contractChanged,
        std::set<int>& visited,
        int traversalDepth);

    // M.4 READ-ONLY diagnostic access (test-only seam). Grants the
    // diag_m4_reverse_enum diagnostic name access to the private
    // enumerateReverseDependents method and the private ReverseDependent
    // nested struct so the diagnostic can call the ACTUAL production
    // implementation directly without going through verifyModule (which
    // would compile/modify items). This declaration changes NO production
    // behavior -- it only grants name access to a test accessor struct
    // defined in tests/diag_m4_reverse_enum.cpp.
    friend struct DiagM4ReverseEnumAccess;
};

} // namespace tsdev

#endif // TSDEV_LIB_H
