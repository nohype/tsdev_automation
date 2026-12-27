// tsdev_lib.cpp
//
// Implementation of the shared orlib20 wrapper. See tsdev_lib.h for the API
// contract and docs/FEASIBILITY.md Sec. 5.1 for the tracked summary of the
// historical reverse-engineering findings this is built on; the original raw
// record under tmp/ is gitignored and unavailable in a fresh checkout.
//
// The historical reference probe (archive/elevated_test20.cpp) records the
// pre-L.3 flow; its patch-based persistence result is not current acceptance
// evidence. This module contains the current reusable API implementation.

#include "tsdev_lib.h"
#include "orlib_resolver.h"
#include "com_apartment_guard.h"
#include "source_codec.h"       // strict UTF-8 save-path boundary + 65535 guard
#include "delete_disk_cleanup.h"
#include "diag_log.h"        // Sec. 7.1 diagnostic build (no-op without TSDEV_DIAG)
#include "diag_watchdog.h"   // Sec. 7.1 diagnostic build (no-op without TSDEV_DIAG)
#include "dispatch_watchdog.h"  // TVS-3: production in-flight dispatch marker + watchdog
#include "ts_install.h"         // install-root resolution (extracted, was anonymous-namespace)
#include "whserver_names.h"     // WHServer name-index enumeration (listItems)
#include "whserver_recycle.h"   // resolveMyWorkDirFromBinPath (shared MyWork path helper)

// TVS-L.13: the test-only construction seam (private ctor
// TsDevLib::TsDevLib(const wchar_t*, const TsDevLibTestConfig&) and the
// test-only factory tsdev::makeTsDevLibForTest) is defined below. The private
// ctor constructs the COM apartment guard with the injected ComApi
// (config.comApi) instead of the default real CoInitializeEx, then -- on COM
// success and config.throwAfterCom == false -- delegates to the shared
// initAfterCom() body so the post-COM init sequence is identical to the
// public ctor (no duplication). On COM failure it throws with the HRESULT
// and does NOTHING else (no SetDllDirectory, no orlib, no patch, no
// warehouse). On COM success + throwAfterCom it throws immediately so the
// guard's destructor balances CoUninitialize once during unwinding.
// tsdev_lib_test_hooks.h is the INTERNAL/test-only header that defines
// TsDevLibTestConfig and declares the factory; it is NOT a public header and
// is not included by src/tsdev_lib.h, so no COM configuration leaks into the
// public user API.
#include "tsdev_lib_test_hooks.h"

#include <shlobj.h>           // SHGetKnownFolderPath (workarea fallback)

#include <stdexcept>
#include <cstring>
#include <cstdarg>
#include <cstdio>
#include <string>
#include <sstream>
#include <oleauto.h>        // M.4b.1: SafeArray APIs for cmd 0x3B result parsing

// Runtime-gated debug logging (TVS: CLI log levels + repeatable -v/--verbose).
// TSDEV_DBG emits at Debug level through the exported tsdev_log_message()
// runtime gate, so all former compile-time-gated (TSDEV_DEBUG) diagnostics
// are now runtime-gated: suppressed at the default (Warning) level, visible
// at -vv (Debug). All call sites keep their exact message text (zero
// call-site churn, no new prefixes). The process-global level defaults to
// Warning; the CLI sets it once in main() from the -v/--verbose pre-scan
// (see tsdev_lib.h for the level contract).
#define TSDEV_DBG(...) \
    do { ::tsdev::tsdev_log_message(::tsdev::TsDevLogLevel::Debug, __VA_ARGS__); } while(0)

namespace tsdev {

// --- Runtime log level (TVS: CLI log levels) ---------------------------------
// Process-global level, defaulting to Warning so default output is
// user-facing only (results + warnings + errors). Set once by the CLI in
// main() right after the -v/--verbose pre-scan, before dispatch; batch
// worker threads and the serve broker are spawned after it is set, so a
// plain global is sufficient (set-once at startup, not per-request).
namespace {
TsDevLogLevel g_logLevel = TsDevLogLevel::Warning;
TsDevLogSink  g_logSink  = nullptr;  // when set, gated messages go here
// Whether verifyModule() traverses reverse dependents for strategy (cat-0)
// roots. Default false = skip (see tsdev_lib.h).
bool g_traverseStrategyDependents = false;
} // namespace

void tsdev_set_traverse_strategy_dependents(bool enabled) {
    g_traverseStrategyDependents = enabled;
}

bool tsdev_get_traverse_strategy_dependents() {
    return g_traverseStrategyDependents;
}

void tsdev_log_set_level(TsDevLogLevel level) {
    g_logLevel = level;
}

TsDevLogLevel tsdev_log_get_level() {
    return g_logLevel;
}

void tsdev_log_set_sink(TsDevLogSink sink) {
    g_logSink = sink;
}

namespace {

// --- Debug log-file sink (CLI: --log-file, env TSDEV_LOG_FILE) --------------
// Process-global file sink INSIDE tsdev_log_message(), deliberately NOT
// routed through tsdev_log_set_sink: the --pbar console sink installs,
// swaps, and clears that hook mid-run (tsdev_cli.cpp), so a file sink
// hanging off it would lose records and corrupt the bar. The file sink is
// also independent of g_logLevel: it records the FULL message stream at
// every level, so the console can stay user-facing while the file keeps
// the complete diagnostics.
//
// Conventions follow the sec-7.1 diagnostic sink (src/diag_log.cpp): one
// line per record, QPC elapsed-seconds timestamps, writers serialized
// under a CRITICAL_SECTION, and a single WriteFile per record on a
// FILE_FLAG_WRITE_THROUGH handle so records survive process death. The
// file is opened for APPEND, so sequential CLI invocations and a respawned
// serve broker accumulate into one stream instead of truncating each
// other. OFF by default -- the CLI opens it only when --log-file /
// TSDEV_LOG_FILE names a path.
HANDLE           g_logFile         = INVALID_HANDLE_VALUE;
CRITICAL_SECTION g_logFileLock;     // serializes file writers (record atomicity)
bool             g_logFileLockInit = false;
LARGE_INTEGER    g_logFileQpcStart = {};
LARGE_INTEGER    g_logFileFreq     = {};

// Format `fmt`/`args` into a std::string WITHOUT consuming the caller's
// va_list: two-pass vsnprintf on va_copy's (probe the required size, then
// render into an exactly sized buffer). Shared by the console sink branch
// and the file-record writer.
std::string formatLogString(const char* fmt, va_list args) {
    va_list probe;
    va_copy(probe, args);
    const int needed = std::vsnprintf(nullptr, 0, fmt, probe);
    va_end(probe);
    std::string buf;
    if (needed > 0) {
        buf.resize(static_cast<size_t>(needed) + 1);
        va_list render;
        va_copy(render, args);
        std::vsnprintf(&buf[0], buf.size(), fmt, render);
        va_end(render);
        buf.resize(static_cast<size_t>(needed));
    }
    return buf;
}

// Write one already-formatted message to the log file as a single-line
// record: "[<secs>] tid=<id> <TAG> | <message>\n". The message's own
// trailing CR/LF is dropped (the record terminator supplies the newline)
// and embedded line breaks are escaped, so every record is exactly one
// line and the file stays trivially greppable. A failing WriteFile
// silently drops the record -- the sink must never crash or fail the CLI
// because its own logging failed (same convention as diag_log.cpp).
void writeLogFileRecord(TsDevLogLevel level, const std::string& msg) {
    static const char* const kTag[] = { "ERR", "WRN", "INF", "DBG" };
    const int li = static_cast<int>(level);
    const char* tag = (li >= 0 && li <= 3) ? kTag[li] : "???";

    std::string body = msg;
    while (!body.empty() && (body.back() == '\n' || body.back() == '\r')) {
        body.pop_back();
    }
    std::string clean;
    clean.reserve(body.size() + 8);
    for (char c : body) {
        if (c == '\n')      clean += "\\n";
        else if (c == '\r') clean += "\\r";
        else                clean += c;
    }

    // The lock is initialized inside tsdev_log_open_file() before the
    // handle is published; a caller that observed a stale handle without
    // the init store must not take an uninitialized lock.
    if (!g_logFileLockInit) return;
    EnterCriticalSection(&g_logFileLock);
    // Re-check under the lock: the caller's fast-path test may have raced
    // a tsdev_log_close_file().
    if (g_logFile != INVALID_HANDLE_VALUE) {
        LARGE_INTEGER now;
        QueryPerformanceCounter(&now);
        const double secs =
            static_cast<double>(now.QuadPart - g_logFileQpcStart.QuadPart) /
            static_cast<double>(g_logFileFreq.QuadPart);
        char head[96];
        const int hn = std::snprintf(
            head, sizeof(head), "[%12.6f] tid=%lu %s | ", secs,
            static_cast<unsigned long>(GetCurrentThreadId()), tag);
        std::string line;
        line.reserve(clean.size() + sizeof(head) + 1);
        if (hn > 0) line.append(head, static_cast<size_t>(hn));
        line += clean;
        line += '\n';
        DWORD written = 0;
        WriteFile(g_logFile, line.data(),
                  static_cast<DWORD>(line.size()), &written, nullptr);
    }
    LeaveCriticalSection(&g_logFileLock);
}

} // namespace

// Open the debug log file at `path` for append (see tsdev_lib.h for the
// contract). OPEN_ALWAYS + FILE_APPEND_DATA: the file is created when
// missing and every WriteFile lands at the true end of file, so a second
// process appending concurrently (share-write is granted) cannot overwrite
// existing records. The lock is initialized before the handle is
// published, so any thread that observes a non-null handle can take it.
bool tsdev_log_open_file(const wchar_t* path) {
    if (path == nullptr || path[0] == L'\0') {
        SetLastError(ERROR_INVALID_PARAMETER);
        return false;
    }
    if (!g_logFileLockInit) {
        InitializeCriticalSectionAndSpinCount(&g_logFileLock, 0x0400);
        g_logFileLockInit = true;
    }
    EnterCriticalSection(&g_logFileLock);
    // Re-open support (tests): close a previously opened file first.
    if (g_logFile != INVALID_HANDLE_VALUE) {
        CloseHandle(g_logFile);
        g_logFile = INVALID_HANDLE_VALUE;
    }
    HANDLE h = CreateFileW(path, FILE_APPEND_DATA,
                           FILE_SHARE_READ | FILE_SHARE_WRITE |
                               FILE_SHARE_DELETE,
                           nullptr, OPEN_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL | FILE_FLAG_WRITE_THROUGH,
                           nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        const DWORD err = GetLastError();
        LeaveCriticalSection(&g_logFileLock);
        SetLastError(err);  // preserved for the caller's warning text
        return false;
    }
    QueryPerformanceFrequency(&g_logFileFreq);
    QueryPerformanceCounter(&g_logFileQpcStart);
    g_logFile = h;
    LeaveCriticalSection(&g_logFileLock);
    return true;
}

void tsdev_log_close_file() {
    if (!g_logFileLockInit) return;
    EnterCriticalSection(&g_logFileLock);
    if (g_logFile != INVALID_HANDLE_VALUE) {
        CloseHandle(g_logFile);
        g_logFile = INVALID_HANDLE_VALUE;
    }
    LeaveCriticalSection(&g_logFileLock);
}

void tsdev_log_message(TsDevLogLevel level, const char* fmt, ...) {
    va_list args;
    va_start(args, fmt);
    // File sink first: it is independent of the console level gate below
    // AND of the installed TsDevLogSink (--pbar swaps/clears that hook
    // mid-run). An open log file records EVERY message at EVERY level --
    // the complete diagnostic stream even while the console stays quiet.
    if (g_logFile != INVALID_HANDLE_VALUE) {
        writeLogFileRecord(level, formatLogString(fmt, args));
    }
    if (static_cast<int>(level) > static_cast<int>(g_logLevel)) {
        va_end(args);
        return;  // gated: message is more verbose than the current level
    }
    if (g_logSink) {
        // Sink installed: format into a std::string and hand the complete
        // message to the sink INSTEAD of stderr (formatLogString renders on
        // va_copy's; the caller's va_list is not consumed, and this branch
        // returns before the stderr write anyway).
        g_logSink(formatLogString(fmt, args).c_str());
        va_end(args);
        return;
    }
    std::vfprintf(stderr, fmt, args);
    va_end(args);
    std::fflush(stderr);
}

namespace {

// Support DLLs that must be pre-loaded before OrlibInit (Sec. 13).
const wchar_t* kSupportDlls[] = {
    L"ECL.dll",
    L"ORELUI20.dll",
    L"orUI20.dll",
    L"elobjmod.dll",
    L"elwinforms.dll",
    L"chartingelobjmod.dll",
    L"ELDebugger.dll"
};

// CELCompiler object size -- confirmed 0x58 (88 bytes) by Ghidra static
// analysis of the ordinal-66 alloc wrapper (FUN_10165840 calls
// operator_new(0x58)). Workstream M slice M.1: no longer used for allocation
// (ordinal 66 allocates internally), retained as a documented constant for
// the confirmed object size. See docs/M1_HANDOFF.md Sec. R-M.1.1; the underlying
// raw Ghidra note is historical/transient and unavailable in a fresh checkout.
const size_t kCELCompilerSize = 0x58; // 88 bytes

// Thread-check bypass patches: NOP the INT3 (0xCC -> 0x90) in sixteen
// dispatch helpers so they can be called from any thread, not just the
// worker thread. Each patch is a single byte.
//
// Patch-site resolution is handled by OrlibResolver::applyPatch
// (TVS-B.5) using signature names:
//   FUN_101d3a50_thread_check_INT3 (command 0x0F -- load program)
//   FUN_101d2630_thread_check_INT3 (general dispatch helper)
//   FUN_101d4ed0_thread_check_INT3 (command 0x17 -- save/commit)
//   FUN_101d3f00_thread_check_INT3 (command 0x11 -- source-text load)
//   FUN_101d3d30_thread_check_INT3 (command 0x08 -- type select, _LoadMasterRecsEX@16)
//   FUN_101d46c0_thread_check_INT3 (command 0x09 -- item retrieval, _LoadMasterRecsEX@16)
//   FUN_101d3e90_thread_check_INT3 (command 0x07 -- count by types, _LoadMasterRecsEX@16)
//   FUN_101d2990_thread_check_INT3 (command 0x0D -- COM interface get)
//   FUN_101d45c0_thread_check_INT3 (command 0x0D -- local-search fallback)
//   FUN_101d2a50_thread_check_INT3 (command 0x0D -- _GetMasterRecByType@16)
//   FUN_101d34a0_thread_check_INT3 (command 0x0D -- server-mode dispatch)
//   FUN_101d3820_thread_check_INT3 (command 0x0D -- general record query)
//   FUN_101d33b0_thread_check_INT3 (command 0x19 -- _CreateEntryEX@24)
//   FUN_101d3c00_thread_check_INT3 (command 0x10 -- BST search alt)
//   FUN_101d48c0_thread_check_INT3 (command 0x10 -- BST search non-server mode)
//   FUN_101c8380_thread_check_INT3 (verbatim name getter, non-server mode)
// The patch metadata (offsets, original/replacement bytes) is encoded
// in signatures/v10.00.12.1507.json and loaded by the resolver's signature catalog.

// Convert a std::wstring to an ANSI (CP_ACP) std::string. Used ONLY for
// filesystem paths handed to orlib20's ANSI-era APIs -- NEVER for source
// text. Source text is UTF-8 at the orlib20 storage boundary and MUST go
// through source_codec (utf8ToWideStrict) instead; the former shared
// CP_ACP toWide() helper was removed because misapplying it to UTF-8
// source bytes double-encoded every non-ASCII sequence (the
// AD-30M-B1-R9db-4648-42 corruption incident; see source_codec.h).
std::string toNarrow(const std::wstring& s) {
    if (s.empty()) return std::string();
    int len = WideCharToMultiByte(CP_ACP, 0, s.c_str(),
                                  static_cast<int>(s.size()),
                                  nullptr, 0, nullptr, nullptr);
    std::string out(len, '\0');
    WideCharToMultiByte(CP_ACP, 0, s.c_str(),
                        static_cast<int>(s.size()),
                        &out[0], len, nullptr, nullptr);
    return out;
}

// --- SEH-protected call wrappers ------------------------------------------
// MSVC forbids __try in functions that own C++ objects with destructors
// (C2712). These helpers contain only POD and raw pointers, so they can use
// __try/__except safely. Each returns a success flag / out-parameter.
//
// The typedefs mirror the private nested typedefs in TsDevLib; function
// pointer types are structurally identical so the members convert implicitly.

// The inline-asm SEH shims below keep the pre-existing scoped C4731
// suppression (historical/precautionary for SEH + inline-asm shims).
// The suppression is scoped to those shims only via push/disable/pop,
// and this pair carries the justification once so the nine call sites
// stay identical and greppable.
#define TSDEV_SEH_ASM_BEGIN __pragma(warning(push)) __pragma(warning(disable:4731))
#define TSDEV_SEH_ASM_END __pragma(warning(pop))

// CELCompilerAllocFn and CELCompilerDestroyFn come from orlib_resolver.h
// (namespace tsdev). Workstream M slice M.1 replaced the old
// signature-scanned CELCompilerCtorFn / CELCompilerDtorFn (raw ctor/dtor)
// with ordinal-based alloc/destroy wrappers (orlib20 ordinals 66/67).
//   callAlloc: invokes ordinal 66 (__cdecl, no args, returns void*).
//   callDestroy: invokes ordinal 67 (__stdcall, one arg void* p).
//
// TVS-3 (dispatch watchdog): every helper below is split into a `callXImpl`
// body (unchanged SEH logic) and a thin `callX` wrapper that brackets the
// call with the production in-flight dispatch marker
// (dispatchEnter/dispatchLeave, dispatch_watchdog.h). The wrapper uses
// __try/__finally -- NOT the RAII DispatchInFlightGuard -- because MSVC C2712
// forbids objects with destructors in functions that also contain __try,
// and __finally guarantees leave() on SEH and C++ unwind paths alike.
typedef void  (__cdecl    *StartCompilingFn)(void);
typedef void  (__fastcall *EndCompilingFn)(int param);
typedef int   (__stdcall  *VerifyModuleFn)(HWND, int, int, int, void*);

struct VerifySehResult {
    int   verifyResult;    // -1 if VerifyModule_New raised
};

// Workstream M slice M.1: SEH-protected call to ordinal 66 (alloc+ctor).
// __cdecl, no args, returns void* (the constructed object, or NULL on alloc
// failure). On SEH exception returns false and sets *outPtr=nullptr. POD-only
// (no C++ objects with destructors) so __try is legal.
bool callAllocImpl(CELCompilerAllocFn fn, void** outPtr) {
    *outPtr = nullptr;
    __try {
        *outPtr = fn();
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *outPtr = nullptr;
        return false;
    }
}
bool callAlloc(CELCompilerAllocFn fn, void** outPtr) {
    dispatchEnter("CELCompilerAlloc", 0);
    bool ok = false;
    __try { ok = callAllocImpl(fn, outPtr); }
    __finally { dispatchLeave(); }
    return ok;
}

bool callStartCompilingImpl(StartCompilingFn fn) {
    __try {
        fn();
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
bool callStartCompiling(StartCompilingFn fn) {
    dispatchEnter("StartCompiling", 0);
    bool ok = false;
    __try { ok = callStartCompilingImpl(fn); }
    __finally { dispatchLeave(); }
    return ok;
}

// --- Direct error array access (TVS-A.4) -----------------------------------
// _GetCompilingErrors@4 uses a std::vector ABI that is impractical to match
// across DLL boundaries. Instead, we read the global error array directly.
// The 3 data-global RVAs (error array pointer, count, HINSTANCE) are now
// resolved at construction time by OrlibResolver and stored as member
// variables (m_errArrayPtrRva, m_errCountRva, m_errHinstRva).
// The struct-layout constants below are NOT RVAs and are retained.
static constexpr size_t    kErrRecordStride = 0x129;     // 297 bytes per error record
static constexpr size_t    kErrTextOffset   = 0x29;      // null-terminated error text
static constexpr size_t    kErrResIdOffset  = 0x12;      // short: string-table resource ID
static constexpr size_t    kErrCharOffset   = 0x0A;      // int: character offset of error start in source

bool callVerifyImpl(VerifyModuleFn verifyFn,
                HWND hwnd, int whType, int progId,
                void* compilerMem, VerifySehResult* out) {
    out->verifyResult = -1;
    __try {
        out->verifyResult = verifyFn(hwnd, whType, progId, 1, compilerMem);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return true;
}
bool callVerify(VerifyModuleFn verifyFn,
                HWND hwnd, int whType, int progId,
                void* compilerMem, VerifySehResult* out) {
    dispatchEnter("VerifyModule_New", static_cast<uint32_t>(progId));
    bool ok = false;
    __try { ok = callVerifyImpl(verifyFn, hwnd, whType, progId, compilerMem, out); }
    __finally { dispatchLeave(); }
    return ok;
}

bool callEndCompilingImpl(EndCompilingFn fn, int param) {
    __try {
        fn(param);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
bool callEndCompiling(EndCompilingFn fn, int param) {
    dispatchEnter("EndCompiling", static_cast<uint32_t>(param));
    bool ok = false;
    __try { ok = callEndCompilingImpl(fn, param); }
    __finally { dispatchLeave(); }
    return ok;
}

// Workstream M slice M.1: SEH-protected call to ordinal 67 (dtor+free).
// __stdcall, one arg (void* p), returns void. The wrapper destructs AND frees
// the object (operator delete(p, 0x58)) -- the caller must NOT std::free the
// pointer afterwards (that would double-free). POD-only (no C++ objects with
// destructors) so __try is legal.
bool callDestroyImpl(CELCompilerDestroyFn fn, void* mem) {
    __try {
        fn(mem);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
bool callDestroy(CELCompilerDestroyFn fn, void* mem) {
    dispatchEnter("CELCompilerDestroy", 0);
    bool ok = false;
    __try { ok = callDestroyImpl(fn, mem); }
    __finally { dispatchLeave(); }
    return ok;
}

// SEH-protected __fastcall call to DeleteFromTree (FUN_101e8f00).
// FUN_101e8f00 is __thiscall: ECX=globalLookup, [ESP+0]=whType,
// [ESP+4]=progId, [ESP+8]=flag. RET 12 (3 stack args).
// We use __fastcall with 5 args: ECX=globalLookup, EDX=unused,
// [ESP+0]=whType, [ESP+4]=progId, [ESP+8]=flag. RET 12 matches.
typedef void (__fastcall *DeleteFromTreeFn)(
    void*, int*, int, int, int);
bool callDeleteFromTreeImpl(void* fnPtr, void* globalLookup,
                            int whType, int progId, int flag) {
    DeleteFromTreeFn fn = reinterpret_cast<DeleteFromTreeFn>(fnPtr);
    __try {
        fn(globalLookup, nullptr, whType, progId, flag);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
bool callDeleteFromTree(void* fnPtr, void* globalLookup,
                        int whType, int progId, int flag) {
    dispatchEnter("DeleteFromTree", static_cast<uint32_t>(progId));
    bool ok = false;
    __try { ok = callDeleteFromTreeImpl(fnPtr, globalLookup, whType, progId, flag); }
    __finally { dispatchLeave(); }
    return ok;
}

// SEH-protected call to InitGlobalLookup (__cdecl, no args).
// InitGlobalLookupFn comes from orlib_resolver.h (namespace tsdev).
bool callInitGlobalLookupImpl(InitGlobalLookupFn fn, void** outPtr) {
    *outPtr = nullptr;
    __try {
        *outPtr = fn();
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
bool callInitGlobalLookup(InitGlobalLookupFn fn, void** outPtr) {
    dispatchEnter("InitGlobalLookup", 0);
    bool ok = false;
    __try { ok = callInitGlobalLookupImpl(fn, outPtr); }
    __finally { dispatchLeave(); }
    return ok;
}

// SEH-protected call to GetWarehouse (__cdecl, 1 arg).
// GetWarehouseFn comes from orlib_resolver.h (namespace tsdev).
bool callGetWarehouseImpl(GetWarehouseFn fn, int pathParam, void** out) {
    *out = nullptr;
    __try {
        *out = fn(pathParam);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
bool callGetWarehouse(GetWarehouseFn fn, int pathParam, void** out) {
    dispatchEnter("GetWarehouse", static_cast<uint32_t>(pathParam));
    bool ok = false;
    __try { ok = callGetWarehouseImpl(fn, pathParam, out); }
    __finally { dispatchLeave(); }
    return ok;
}

// SEH-protected __fastcall call to FUN_101ae660 (delete orchestrator).
// __fastcall: ECX=whType, EDX=progId, no stack args, returns void.
// POD-only (no C++ objects with destructors) so __try is legal.
TSDEV_SEH_ASM_BEGIN
bool callDeleteOrchestratorImpl(void* fnPtr, int whType, int progId) {
    __try {
        __asm {
            mov ecx, whType
            mov edx, progId
            call fnPtr
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
TSDEV_SEH_ASM_END
bool callDeleteOrchestrator(void* fnPtr, int whType, int progId) {
    dispatchEnter("DeleteOrchestrator", static_cast<uint32_t>(progId));
    bool ok = false;
    __try { ok = callDeleteOrchestratorImpl(fnPtr, whType, progId); }
    __finally { dispatchLeave(); }
    return ok;
}

// SEH-protected __thiscall call to FUN_101d2630 (command dispatcher).
// __thiscall: ECX=warehouse (this), stack=commandId (1 arg, callee cleanup
// RET 4). POD-only (no C++ objects with destructors) so __try is legal.
TSDEV_SEH_ASM_BEGIN
bool callCmdDispatcherImpl(void* fnPtr, void* warehouse, int cmdId) {
    __try {
        __asm {
            push cmdId
            mov ecx, warehouse
            call fnPtr
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
TSDEV_SEH_ASM_END
// Marker aux = cmdId (0x0D / 0x3B / 0x4E / ... dispatched through FUN_101d2630).
bool callCmdDispatcher(void* fnPtr, void* warehouse, int cmdId) {
    dispatchEnter("CmdDispatcher", static_cast<uint32_t>(cmdId));
    bool ok = false;
    __try { ok = callCmdDispatcherImpl(fnPtr, warehouse, cmdId); }
    __finally { dispatchLeave(); }
    return ok;
}

// SEH-protected call to _CloseWarehouseForCurrentThreadAndPath@4.
// __stdcall, 1 int arg (the production call passes 0). POD-only.
// The boolean reports only whether the underlying call completed without an
// SEH exception; the close export has no native return status.
// NOTE: the export is REMOVED in orlib20 v10 -- this wrapper is dead code on
// the pinned v10 DLL (m_pCloseWarehouse stays nullptr and closeWarehouse()
// short-circuits to no-op-true before reaching it).
bool callCloseWarehouseHelperImpl(CloseWarehouseFn fn, int param) {
    __try {
        fn(param);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
bool callCloseWarehouseHelper(CloseWarehouseFn fn, int param) {
    dispatchEnter("CloseWarehouse", static_cast<uint32_t>(param));
    bool ok = false;
    __try { ok = callCloseWarehouseHelperImpl(fn, param); }
    __finally { dispatchLeave(); }
    return ok;
}

// SEH-protected call to GetWorkareaPath (named export, __stdcall, 2 args).
// Writes the ANSI workarea path into buf (capped at bufsize). POD-only.
bool callGetWorkareaPathImpl(GetWorkareaPathFn fn, char* buf, int bufsize) {
    __try {
        fn(buf, bufsize);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
bool callGetWorkareaPath(GetWorkareaPathFn fn, char* buf, int bufsize) {
    dispatchEnter("GetWorkareaPath", static_cast<uint32_t>(bufsize));
    bool ok = false;
    __try { ok = callGetWorkareaPathImpl(fn, buf, bufsize); }
    __finally { dispatchLeave(); }
    return ok;
}

// SEH-protected __thiscall call to FUN_101d3a50 (cmd 0x0F dispatch helper).
// __thiscall: ECX=warehouse (this), stack=typeArray, progId, outParam
// (3 args, callee cleanup RET 0xC). The outParam must point to a buffer of
// at least 0x280 bytes (the helper writes to outParam+0x26d on success).
// POD-only (no C++ objects with destructors) so __try is legal.
TSDEV_SEH_ASM_BEGIN
bool callCmd0FDispatcherImpl(void* fnPtr, void* warehouse, void* typeArray,
                             int progId, void* outParam) {
    __try {
        __asm {
            push outParam
            push progId
            push typeArray
            mov ecx, warehouse
            call fnPtr
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
TSDEV_SEH_ASM_END
bool callCmd0FDispatcher(void* fnPtr, void* warehouse, void* typeArray,
                         int progId, void* outParam) {
    dispatchEnter("cmd0x0F", static_cast<uint32_t>(progId));
    bool ok = false;
    __try { ok = callCmd0FDispatcherImpl(fnPtr, warehouse, typeArray, progId, outParam); }
    __finally { dispatchLeave(); }
    return ok;
}

// SEH-protected __stdcall call to FUN_101d7fa0 (type-array builder).
// __stdcall: stack=category, outArray (2 args, callee cleanup RET 0x8).
// POD-only (no C++ objects with destructors) so __try is legal.
TSDEV_SEH_ASM_BEGIN
bool callBuildTypeArrayImpl(void* fnPtr, int category, int* outArray) {
    __try {
        __asm {
            push outArray
            push category
            call fnPtr
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
TSDEV_SEH_ASM_END
bool callBuildTypeArray(void* fnPtr, int category, int* outArray) {
    dispatchEnter("BuildTypeArray", static_cast<uint32_t>(category));
    bool ok = false;
    __try { ok = callBuildTypeArrayImpl(fnPtr, category, outArray); }
    __finally { dispatchLeave(); }
    return ok;
}

// SEH-protected __fastcall call to FUN_1000ff80 (CELProgramWriter constructor).
// __fastcall: ECX=buffer (this), no stack args. POD-only (no C++ objects with
// destructors) so __try is legal.
TSDEV_SEH_ASM_BEGIN
bool callCelProgramWriterCtorImpl(void* fnPtr, void* buffer) {
    __try {
        __asm {
            mov ecx, buffer
            call fnPtr
        }
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
TSDEV_SEH_ASM_END
bool callCelProgramWriterCtor(void* fnPtr, void* buffer) {
    dispatchEnter("CelProgramWriterCtor", 0);
    bool ok = false;
    __try { ok = callCelProgramWriterCtorImpl(fnPtr, buffer); }
    __finally { dispatchLeave(); }
    return ok;
}

// SEH-protected __thiscall call to FUN_101d2990 (cmd 0x0D dispatch helper).
// __thiscall: ECX=warehouse (this), stack=type, param (2 args, callee cleanup
// RET 8). Returns the COM interface in EAX (or NULL on failure). The caller
// must store the returned interface back into [warehouse+0x5E] because
// FUN_101d2990 clears [warehouse+0x5E] before returning. POD-only (no C++
// objects with destructors) so __try is legal.
TSDEV_SEH_ASM_BEGIN
bool callCmd0DDispatcherImpl(void* fnPtr, void* warehouse, int typeVal,
                             int param, void** outInterface) {
    void* result = nullptr;
    __try {
        __asm {
            push param
            push typeVal
            mov ecx, warehouse
            call fnPtr
            mov result, eax
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        *outInterface = nullptr;
        return false;
    }
    *outInterface = result;
    return true;
}
TSDEV_SEH_ASM_END
bool callCmd0DDispatcher(void* fnPtr, void* warehouse, int typeVal,
                         int param, void** outInterface) {
    dispatchEnter("cmd0x0D", static_cast<uint32_t>(param));
    bool ok = false;
    __try { ok = callCmd0DDispatcherImpl(fnPtr, warehouse, typeVal, param, outInterface); }
    __finally { dispatchLeave(); }
    return ok;
}

// --- SEH-protected wrappers for OrlibInit, OrlibExit, FindExistPos (TVS-B.5 AC3) ---
// These three call sites were previously unprotected. Each wrapper is
// POD-only (no C++ objects with destructors) so __try/__except is legal
// under MSVC (no C2712). The typedefs (OrlibInitFn, OrlibExitFn,
// FindExistPosFn) come from orlib_resolver.h and are structurally identical
// to the TsDevLib member typedefs.

// SEH-protected call to OrlibInit (__stdcall, 3 args on v10).
bool callOrlibInitImpl(OrlibInitFn fn, const wchar_t* workDir,
                       int contextId, int mode) {
    __try {
        return fn(workDir, contextId, mode) != FALSE;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
bool callOrlibInit(OrlibInitFn fn, const wchar_t* workDir,
                   int contextId, int mode) {
    dispatchEnter("OrlibInit", static_cast<uint32_t>(contextId));
    bool ok = false;
    __try { ok = callOrlibInitImpl(fn, workDir, contextId, mode); }
    __finally { dispatchLeave(); }
    return ok;
}

// SEH-protected call to OrlibExit (__stdcall, no args).
bool callOrlibExitImpl(OrlibExitFn fn) {
    __try {
        return fn() != FALSE;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
bool callOrlibExit(OrlibExitFn fn) {
    dispatchEnter("OrlibExit", 0);
    bool ok = false;
    __try { ok = callOrlibExitImpl(fn); }
    __finally { dispatchLeave(); }
    return ok;
}

// SEH-protected call to FindExistPos (__stdcall, 2 args).
struct FindExistPosSehResult {
    int result;   // -1 if FindExistPos raised
};
bool callFindExistPosImpl(FindExistPosFn fn, const char* name,
                          int warehouseType, FindExistPosSehResult* out) {
    out->result = -1;
    __try {
        out->result = fn(name, warehouseType);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return true;
}
bool callFindExistPos(FindExistPosFn fn, const char* name,
                      int warehouseType, FindExistPosSehResult* out) {
    dispatchEnter("FindExistPos", static_cast<uint32_t>(warehouseType));
    bool ok = false;
    __try { ok = callFindExistPosImpl(fn, name, warehouseType, out); }
    __finally { dispatchLeave(); }
    return ok;
}

// SEH-protected call to _LoadTextFileEX@16 (__stdcall, 4 args).
// File-scope typedef matching the TsDevLib private member typedef
// (structurally identical: HGLOBAL (__stdcall*)(void*, int, int, void*)),
// so this free helper can take a typed function pointer without accessing
// the class's private members. POD-only (no C++ objects with destructors)
// so __try/__except is legal under MSVC (no C2712).
typedef HGLOBAL (__stdcall *LoadTextFileExFn)(void* unused, int whType,
                                              int progId, void* password);
struct LoadTextFileExSehResult {
    HGLOBAL result;   // NULL if _LoadTextFileEX raised
};
bool callLoadTextFileExImpl(LoadTextFileExFn fn, void* unused, int whType,
                            int progId, void* password,
                            LoadTextFileExSehResult* out) {
    out->result = NULL;
    __try {
        out->result = fn(unused, whType, progId, password);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return true;
}
bool callLoadTextFileEx(LoadTextFileExFn fn, void* unused, int whType,
                        int progId, void* password,
                        LoadTextFileExSehResult* out) {
    dispatchEnter("LoadTextFileEx", static_cast<uint32_t>(progId));
    bool ok = false;
    __try { ok = callLoadTextFileExImpl(fn, unused, whType, progId, password, out); }
    __finally { dispatchLeave(); }
    return ok;
}

// SEH-protected call to _LoadMasterRecsEX@16 (__stdcall, 4 args).
// File-scope typedef matching the TsDevLib private member typedef
// (structurally identical: int (__stdcall*)(int, HGLOBAL*, const char*, int)),
// so this free helper can take a typed function pointer without accessing
// the class's private members. POD-only (no C++ objects with destructors)
// so __try/__except is legal under MSVC (no C2712).
typedef int (__stdcall *LoadMasterRecsExFn)(int category, HGLOBAL* outBuf,
                                            const char* path, int filterMode);
struct LoadMasterRecsExSehResult {
    int result;  // -1 if _LoadMasterRecsEX raised
};
bool callLoadMasterRecsExImpl(LoadMasterRecsExFn fn, int category,
                              HGLOBAL* outBuf, const char* path,
                              int filterMode,
                              LoadMasterRecsExSehResult* out) {
    out->result = -1;
    __try {
        out->result = fn(category, outBuf, path, filterMode);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        // RC-13: the callee may have allocated *outBuf before raising. The
        // buffer is GlobalAlloc-owned by callee contract, so take ownership
        // here (free it and NULL the slot) -- otherwise the single call
        // site (enumerateReverseDependents) leaks it on its SEH branch.
        if (outBuf && *outBuf) {
            GlobalFree(*outBuf);
            *outBuf = NULL;
        }
        return false;
    }
    return true;
}
bool callLoadMasterRecsEx(LoadMasterRecsExFn fn, int category, HGLOBAL* outBuf,
                          const char* path, int filterMode,
                          LoadMasterRecsExSehResult* out) {
    dispatchEnter("LoadMasterRecsEX", static_cast<uint32_t>(category));
    bool ok = false;
    __try { ok = callLoadMasterRecsExImpl(fn, category, outBuf, path, filterMode, out); }
    __finally { dispatchLeave(); }
    return ok;
}

// RC-13: Win32 GlobalUnlock contract for HGLOBALs this TU locks exactly
// once before GlobalFree. GlobalUnlock returns FALSE both when the lock
// count drops to zero (benign: GetLastError() == NO_ERROR -- the normal
// single-lock outcome at every call site below) and on a real failure
// (GetLastError() != NO_ERROR, diagnosed here). The buffer is always
// freed by the caller afterwards either way. TRUE (still locked) cannot
// happen at these single-lock sites; it is diagnosed as a lock imbalance.
static void unlockHGlobalBeforeFree(HGLOBAL hMem, const char* where) {
    if (!hMem) return;
    if (GlobalUnlock(hMem)) {
        TSDEV_DBG("unlockHGlobalBeforeFree: %s still locked\n", where);
        return;
    }
    if (GetLastError() != NO_ERROR) {
        TSDEV_DBG("unlockHGlobalBeforeFree: %s unlock failed\n", where);
    }
    // FALSE + NO_ERROR: our single lock was released -- the normal case.
}

// SEH-protected call to _GetMasterRecByType@16 (__stdcall, 4 args).
// File-scope typedef matching the TsDevLib private member typedef
// (structurally identical: int (__stdcall*)(int, int, int, void*)),
// so this free helper can take a typed function pointer without accessing
// the class's private members. POD-only (no C++ objects with destructors)
// so __try/__except is legal under MSVC (no C2712).
typedef int (__stdcall *GetMasterRecByTypeFn)(int category, int subType,
                                              int index, void* outBuf);
struct GetMasterRecByTypeSehResult {
    int result;  // -1 if _GetMasterRecByType raised
};
bool callGetMasterRecByTypeImpl(GetMasterRecByTypeFn fn, int category,
                                int subType, int index, void* outBuf,
                                GetMasterRecByTypeSehResult* out) {
    out->result = -1;
    __try {
        out->result = fn(category, subType, index, outBuf);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return true;
}
bool callGetMasterRecByType(GetMasterRecByTypeFn fn, int category, int subType,
                            int index, void* outBuf,
                            GetMasterRecByTypeSehResult* out) {
    dispatchEnter("GetMasterRecByType", static_cast<uint32_t>(index));
    bool ok = false;
    __try { ok = callGetMasterRecByTypeImpl(fn, category, subType, index, outBuf, out); }
    __finally { dispatchLeave(); }
    return ok;
}

// SEH-protected call to NotifyLibChanged (orlib20 ordinal 57, __stdcall,
// 2 args: unsigned short category, unsigned short progId, returns void).
// Workstream M slice M.3: the 0x40A library-change notification sender.
// Fire-and-forget semantics -- the caller preserves current behavior by
// ignoring the return value (a notification SEH exception must NOT crash
// the caller or fail the insert/modify/delete operation). POD-only (no C++
// objects with destructors) so __try/__except is legal under MSVC (no
// C2712). NotifyLibChangedFn comes from orlib_resolver.h (namespace tsdev)
// and is structurally identical to the TsDevLib member typedef
// NotifyLibChanged_t. The orlib20 boundary requires every orlib20 call to
// be SEH-protected; the previous raw m_pNotifyLibChanged(...) calls at the
// M.3 insert/modify (verifyModule success) and delete (deleteEntry success)
// paths were not wrapped.
bool callNotifyLibChangedImpl(NotifyLibChangedFn fn,
                              unsigned short category, unsigned short progId) {
    __try {
        fn(category, progId);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}
bool callNotifyLibChanged(NotifyLibChangedFn fn,
                          unsigned short category, unsigned short progId) {
    dispatchEnter("NotifyLibChanged", static_cast<uint32_t>(progId));
    bool ok = false;
    __try { ok = callNotifyLibChangedImpl(fn, category, progId); }
    __finally { dispatchLeave(); }
    return ok;
}

// SEH-protected contract-change comparison (M.4).
// Replicates TSDev.exe FUN_004d9040: compares two warehouse master records
// field-by-field. Returns 1 = no change, 0 = changed.
// SEH-protected because record pointers come from orlib20 and may be invalid.
// POD-only (no C++ objects) for __try/__except legality.
int compareMasterRecsContractSeh(const char* oldRec, const char* newRec) {
    // Null check
    if (!oldRec || !newRec) return 0;

    int result = 0;  // default: changed
    __try {
        // 1. +0xd6: pointer equality (NOT dereferenced)
        if (*(int*)(oldRec + 0xd6) != *(int*)(newRec + 0xd6)) return 0;

        // 2. +0x15: low byte, mask 0x7E (bits 1-6)
        unsigned char old15 = *(unsigned char*)(oldRec + 0x15);
        unsigned char new15 = *(unsigned char*)(newRec + 0x15);
        if (((old15 ^ new15) & 0x7E) != 0) return 0;

        // 3. +0x7f: ushort, mask 0xB007 (bits 0,1,2,12,13,15)
        unsigned short old7f = *(unsigned short*)(oldRec + 0x7f);
        unsigned short new7f = *(unsigned short*)(newRec + 0x7f);
        if (((old7f ^ new7f) & 0xB007) != 0) return 0;

        // 4. +0x81: ushort, mask 0xF900 (bits 8,11,12,13,14,15)
        unsigned short old81 = *(unsigned short*)(oldRec + 0x81);
        unsigned short new81 = *(unsigned short*)(newRec + 0x81);
        if (((old81 ^ new81) & 0xF900) != 0) return 0;

        // 5. +0x29: int element count, full equality
        int count = *(int*)(oldRec + 0x29);
        if (count != *(int*)(newRec + 0x29)) return 0;

        // 6. +0x4f: dereference both, compare array contents at stride 0xb5
        int* oldArr = *(int**)(oldRec + 0x4f);
        int* newArr = *(int**)(newRec + 0x4f);
        if (!oldArr || !newArr) return 0;  // null array = changed

        for (int i = 0; i < count; i++) {
            const char* oldElem = (const char*)oldArr + (i * 0xb5);
            const char* newElem = (const char*)newArr + (i * 0xb5);
            // elem+0xd: int* pointer equality
            if (*(int*)(oldElem + 0xd) != *(int*)(newElem + 0xd)) return 0;
            // elem+0x11: int* pointer equality
            if (*(int*)(oldElem + 0x11) != *(int*)(newElem + 0x11)) return 0;
            // elem+0x15: int* pointer equality
            if (*(int*)(oldElem + 0x15) != *(int*)(newElem + 0x15)) return 0;
            // elem+0x83: uint, bit 2 only (mask 0x4)
            unsigned int old83 = *(unsigned int*)(oldElem + 0x83);
            unsigned int new83 = *(unsigned int*)(newElem + 0x83);
            if (((old83 ^ new83) & 4) != 0) return 0;
            // elem+0x87: short, full equality
            if (*(short*)(oldElem + 0x87) != *(short*)(newElem + 0x87)) return 0;
            // elem+0xb1: int* pointer equality
            if (*(int*)(oldElem + 0xb1) != *(int*)(newElem + 0xb1)) return 0;
        }

        result = 1;  // all fields match = no change
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;  // SEH = treat as changed
    }
    return result;
}

// Historical diagnostic helper for GetDependencies (M.4); the production
// reverse-dependent path uses the linker below. POD-only.
// File-scope typedef matching the TsDevLib private member typedef
// (structurally identical: HGLOBAL (__stdcall*)(int, int, int, int*)),
// so this free helper can take a typed function pointer without accessing
// the class's private members.
typedef HGLOBAL (__stdcall *GetDependenciesFn)(int whType, int progId,
                                                int elementIndex,
                                                int* outDepCount);
struct GetDependenciesSehResult {
    HGLOBAL handle;  // NULL if no deps or SEH
    int depCount;    // number of dependency ProgIds in the handle
};
bool callGetDependenciesImpl(GetDependenciesFn fn, int whType, int progId,
                             int elementIndex,
                             GetDependenciesSehResult* out) {
    out->handle = NULL;
    out->depCount = 0;
    __try {
        out->handle = fn(whType, progId, elementIndex, &out->depCount);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return true;
}
bool callGetDependencies(GetDependenciesFn fn, int whType, int progId,
                         int elementIndex,
                         GetDependenciesSehResult* out) {
    dispatchEnter("GetDependencies", static_cast<uint32_t>(progId));
    bool ok = false;
    __try { ok = callGetDependenciesImpl(fn, whType, progId, elementIndex, out); }
    __finally { dispatchLeave(); }
    return ok;
}

// ============================================================================
// Workstream M slice M.4: linker-based reverse-dependency helpers.
// ============================================================================

// SEH-protected call to Ordinal_28 (partial-record copy, RVA 0x1A6340).
// __stdcall, 4 args (category, progId, flag, outBuf). Returns 1 on success
// and writes a 0x10A-byte partial record into outBuf. POD-only.
typedef unsigned int (__stdcall *Ordinal28Fn)(int category, int progId,
                                              int flag, void* outBuf);
struct Ord28SehResult { unsigned int result; };
bool callOrd28Impl(Ordinal28Fn fn, int category, int progId, int flag,
                   void* outBuf, Ord28SehResult* out) {
    out->result = 0xFFFFFFFFu;
    __try { out->result = fn(category, progId, flag, outBuf); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    return true;
}
bool callOrd28(Ordinal28Fn fn, int category, int progId, int flag,
               void* outBuf, Ord28SehResult* out) {
    dispatchEnter("Ord28", static_cast<uint32_t>(progId));
    bool ok = false;
    __try { ok = callOrd28Impl(fn, category, progId, flag, outBuf, out); }
    __finally { dispatchLeave(); }
    return ok;
}

// SEH-protected call to Ordinal_70 (release refcounted record, RVA 0x15E390).
// __stdcall, 2 args (rec, flag). POD-only.
typedef int (__stdcall *Ordinal70Fn)(void* rec, int flag);
struct Ord70SehResult { int result; };
bool callOrd70Impl(Ordinal70Fn fn, void* rec, int flag, Ord70SehResult* out) {
    out->result = -1;
    __try { out->result = fn(rec, flag); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    return true;
}
bool callOrd70(Ordinal70Fn fn, void* rec, int flag, Ord70SehResult* out) {
    dispatchEnter("Ord70", static_cast<uint32_t>(flag));
    bool ok = false;
    __try { ok = callOrd70Impl(fn, rec, flag, out); }
    __finally { dispatchLeave(); }
    return ok;
}

// SEH-protected call to Ordinal_69 (link module, RVA 0x1A9FB0).
// __cdecl (RET C3, NOT RET 0xC -- caller cleans up 12 bytes), 3 args
// (category, progId, partialBuf). Returns a linked record pointer
// (refcounted -- release via Ordinal_70) or 0 on failure.
typedef void* (__cdecl *Ordinal69Fn)(int category, int progId, void* partialBuf);
struct Ord69SehResult { void* result; };
bool callOrd69Impl(Ordinal69Fn fn, int category, int progId, void* partialBuf,
                   Ord69SehResult* out) {
    out->result = nullptr;
    __try { out->result = fn(category, progId, partialBuf); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    return true;
}
bool callOrd69(Ordinal69Fn fn, int category, int progId, void* partialBuf,
               Ord69SehResult* out) {
    dispatchEnter("Ord69", static_cast<uint32_t>(progId));
    bool ok = false;
    __try { ok = callOrd69Impl(fn, category, progId, partialBuf, out); }
    __finally { dispatchLeave(); }
    return ok;
}

// callLinkerManual -- calls the linker with ALL 4 args on the stack
// (as __stdcall would) AND loads ECX=type, EDX=id (as __fastcall would),
// using inline assembly so we can manually restore ESP regardless of whether
// the callee did RET 0x10 (stdcall, popped 16) or RET 0x8 (fastcall, popped
// 8). This makes the call robust to calling-convention mismatch.
//
// NOTE: This function is NOT itself SEH-protected (inline asm + SEH in the
// same function is rejected by MSVC C2712/C2181). The caller wraps it.
//
// COPIED EXACTLY from tests/diag_m4_deplist_dump.cpp.
void* callLinkerManual(void* fn, int whType, int whId, int whErrFlag,
                       void* whPartialBuf) {
    void* retVal = nullptr;
    __asm {
        mov  esi, esp
        push whPartialBuf
        push whErrFlag
        push whId
        push whType
        mov  ecx, whType
        mov  edx, whId
        call fn
        mov  retVal, eax
        mov  esp, esi
    }
    return retVal;
}

struct LinkerSehResult { void* ptr; bool seh; };
bool callLinkerSafeImpl(void* fn, int type, int id, int errorFlag,
                        void* partialBuf, LinkerSehResult* out) {
    out->ptr = nullptr;
    out->seh = false;
    __try {
        out->ptr = callLinkerManual(fn, type, id, errorFlag, partialBuf);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out->seh = true;
        return false;
    }
    return true;
}
bool callLinkerSafe(void* fn, int type, int id, int errorFlag,
                    void* partialBuf, LinkerSehResult* out) {
    dispatchEnter("Linker", static_cast<uint32_t>(id));
    bool ok = false;
    __try { ok = callLinkerSafeImpl(fn, type, id, errorFlag, partialBuf, out); }
    __finally { dispatchLeave(); }
    return ok;
}

// SEH-protected raw readers. POD-only so __try/__except is legal.
bool sehReadInt(const void* p, int* out) {
    *out = 0;
    __try { *out = *(const int*)p; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    return true;
}
bool sehReadShort(const void* p, short* out) {
    *out = 0;
    __try { *out = *(const short*)p; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    return true;
}
bool sehReadByte(const void* p, unsigned char* out) {
    *out = 0;
    __try { *out = *(const unsigned char*)p; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    return true;
}
bool sehReadPtr(const void* p, void** out) {
    *out = nullptr;
    __try { *out = *(void* const*)p; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    return true;
}
bool sehReadUInt(const void* p, unsigned int* out) {
    *out = 0;
    __try { *out = *(const unsigned int*)p; }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    return true;
}
bool sehMemcpy(const void* src, void* dst, size_t n) {
    __try { std::memcpy(dst, src, n); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    return true;
}

// M.4b.1: SEH-protected SafeArray access + raw byte copy for
// enumerateCallers. POD-only (no C++ objects with destructors) so
// __try/__except is legal under MSVC C2712.
//
// Accesses the SafeArray (GetDim/LBound/UBound/AccessData), copies the
// raw data into a malloc'd buffer (*outBuf), unaccesses, and destroys the
// SafeArray (matching TSDev's FUN_004cad90 behavior per Sec. 9.0). The caller
// parses the copy outside any SEH boundary and must std::free(*outBuf).
//
// Returns true on success (with *outBuf and *outSize set; *outBuf may be
// NULL with *outSize == 0 for an empty SafeArray). Returns false on SEH,
// access failure, or OOM (in which case the SafeArray is still unaccessed
// and destroyed if possible).
//
// The SafeArray is 1-dimensional and packs variable-length entries into a
// single contiguous blob. The total byte count is elemCount * cbElements.
bool callersCopySafeArray(SAFEARRAY* psa, unsigned char** outBuf,
                          size_t* outSize) {
    *outBuf = nullptr;
    *outSize = 0;

    unsigned short dims = 0;
    long lb = 0, ub = 0;
    long elemCount = 0;
    unsigned short cbElements = 0;
    void* pData = nullptr;
    HRESULT accessHr = S_OK;
    bool accessOk = false;

    __try {
        dims = SafeArrayGetDim(psa);
        if (dims == 0) {
            TSDEV_DBG("callersCopySA: dims=0\n");
            accessOk = false;
        } else if (SafeArrayGetLBound(psa, 1, &lb) != S_OK) {
            TSDEV_DBG("callersCopySA: LBound failed\n");
            accessOk = false;
        } else if (SafeArrayGetUBound(psa, 1, &ub) != S_OK) {
            TSDEV_DBG("callersCopySA: UBound failed\n");
            accessOk = false;
        } else {
            elemCount = (ub >= lb) ? (ub - lb + 1) : 0;
            TSDEV_DBG("callersCopySA: dims=%d lb=%ld ub=%ld elemCount=%ld cbElements=%u\n",
                      dims, lb, ub, elemCount, psa->cbElements);
            if (elemCount <= 0) {
                // Empty SafeArray (zero callers) -- valid state, not an error.
                // Destroy and return true with *outBuf=NULL, *outSize=0.
                SafeArrayDestroy(psa);
                return true;
            } else {
                cbElements = psa->cbElements;
                accessHr = SafeArrayAccessData(psa, &pData);
                if (SUCCEEDED(accessHr) && pData) {
                    accessOk = true;
                }
            }
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        accessOk = false;
    }

    if (!accessOk) {
        // Try to destroy the SafeArray even on failure (it may be in a
        // partially valid state). SafeArrayDestroy is safe to call without
        // prior AccessData.
        __try { SafeArrayDestroy(psa); }
        __except (EXCEPTION_EXECUTE_HANDLER) {}
        return false;
    }

    size_t totalBytes = (size_t)elemCount * (size_t)cbElements;
    if (totalBytes == 0) {
        __try {
            SafeArrayUnaccessData(psa);
            SafeArrayDestroy(psa);
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
        return true;  // empty SafeArray -- *outBuf remains NULL
    }

    unsigned char* rawBuf =
        static_cast<unsigned char*>(std::malloc(totalBytes));
    if (!rawBuf) {
        // OOM -- unaccess and destroy.
        __try {
            SafeArrayUnaccessData(psa);
            SafeArrayDestroy(psa);
        } __except (EXCEPTION_EXECUTE_HANDLER) {}
        return false;
    }

    bool copyOk = false;
    __try {
        std::memcpy(rawBuf, pData, totalBytes);
        copyOk = true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        copyOk = false;
    }

    __try {
        SafeArrayUnaccessData(psa);
        SafeArrayDestroy(psa);
    } __except (EXCEPTION_EXECUTE_HANDLER) {}

    if (!copyOk) {
        std::free(rawBuf);
        return false;
    }

    *outBuf = rawBuf;
    *outSize = totalBytes;
    return true;
}

// Dep-list entry. The layout is:
//   +0x00: type   (dword)
//   +0x04: length (byte) -- total entry length including this header
//   +0x05: sourceLine (int)
//   +0x09: sourceCol  (int)
//   +0x0d: payload; for type 0xfa3 / 0xfa4 the first 4 bytes are the
//          function reference (ProgId).
struct DepListEntry {
    unsigned int type;
    unsigned char length;
    int funcRef;
};

// Parse a dep-list buffer. Stops on zero-length entries or truncated entries.
// The buffer is assumed to be a local copy (already SEH-protected during copy).
std::vector<DepListEntry> parseDepList(const unsigned char* buf, size_t bufLen) {
    std::vector<DepListEntry> entries;
    size_t off = 0;
    while (off + 5 <= bufLen) {
        DepListEntry e;
        e.type   = *(const unsigned int*)(buf + off + 0);
        e.length = *(const unsigned char*)(buf + off + 4);
        if (e.length == 0) {
            break;
        }
        if (off + e.length > bufLen) {
            break;
        }
        if (e.length >= 13 && off + 13 + sizeof(int) <= bufLen) {
            e.funcRef = *(const int*)(buf + off + 13);
        } else {
            e.funcRef = 0;
        }
        entries.push_back(e);
        off += e.length;
    }
    return entries;
}

// DEAD CODE -- retained for reference. Superseded by callBstSearchWrapper +
// callVerbatimNameGetter. FUN_101aa720 returns the ProgId (not the name) in
// non-server mode (DAT_1024405f == 0, which is our case). The name-index
// lookup calls FUN_101d37d0 + FUN_101c8380 directly instead.
//
// SEH-protected __fastcall call to FUN_101aa720 (find item + get verbatim name).
// __fastcall: ECX=searchName (char*), EDX=componentType (int).
// Stack args (pushed right-to-left): outVerbatimName (char**), warehouse (void*).
// Callee cleans 2 stack DWORDs (RET 0x8). Returns 0xFFFFFFFF if not found.
//
// Two return conventions depending on the global DAT_1024405f (server-mode flag):
//   Server mode (DAT_1024405f == 1): return value = warehouse pointer (success);
//       the verbatim name is written to *outVerbatimName. The search is by
//       *warehouse (an ID), NOT by name -- the name is only used for a final
//       confirmation comparison. This path is NOT suitable for name-based lookup.
//   Non-server mode (DAT_1024405f != 1): return value = char* to the verbatim
//       stored name (success); *outVerbatimName is NOT written. The search is
//       by name via FUN_101d37d0 (BST + file-based fallback).
//
// We use the non-server path (do NOT force DAT_1024405f) so the search is by
// name. The caller must check both result and verbatimName: if verbatimName is
// null, the return value itself is the name pointer (non-server path).
// POD-only (no C++ objects with destructors) so __try is legal under MSVC.
struct FindItemGetNameSehResult {
    int result;         // return value of FUN_101aa720
    char* verbatimName; // output name pointer (server mode only; null in non-server)
};
TSDEV_SEH_ASM_BEGIN
bool callFindItemGetNameImpl(void* fnPtr, const char* searchName,
                             int componentType, void* warehouse,
                             FindItemGetNameSehResult* out) {
    int retVal = (int)0xFFFFFFFF;
    char* outName = nullptr;
    __try {
        __asm {
            lea eax, outName           // address of local outName (char**)
            push eax                   // [ESP+4] = &outName (outVerbatimName)
            push warehouse             // [ESP+0] = warehouse
            mov ecx, searchName        // ECX = searchName (fastcall arg 1)
            mov edx, componentType     // EDX = componentType (fastcall arg 2)
            call fnPtr                 // callee cleans 8 bytes via RET 0x8
            mov retVal, eax            // capture return value
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        out->result = (int)0xFFFFFFFF;
        out->verbatimName = nullptr;
        return false;
    }
    out->result = retVal;
    out->verbatimName = outName;
    return true;
}
TSDEV_SEH_ASM_END
bool callFindItemGetName(void* fnPtr, const char* searchName, int componentType,
                         void* warehouse, FindItemGetNameSehResult* out) {
    dispatchEnter("FindProgram", static_cast<uint32_t>(componentType));
    bool ok = false;
    __try { ok = callFindItemGetNameImpl(fnPtr, searchName, componentType, warehouse, out); }
    __finally { dispatchLeave(); }
    return ok;
}

// SEH-protected __thiscall call to FUN_101d37d0 (BST search wrapper).
// __thiscall: ECX=warehouse, stack=(typeFilter, name, *outNode), RET 0xC.
// Returns bool (1=found, 0=not found). Stores node pointer in *outNode.
// POD-only (no C++ objects with destructors) so __try is legal under MSVC.
TSDEV_SEH_ASM_BEGIN
bool callBstSearchWrapperImpl(void* fnPtr, void* warehouse, int* typeFilter,
                              const char* name, void** outNode,
                              int* outResult) {
    *outNode = nullptr;
    *outResult = 0;
    int retVal = 0;
    __try {
        __asm {
            mov eax, outNode          ; eax = pointer to void* (where node ptr stored)
            push eax                  ; arg3: *outNode
            push name                 ; arg2: name (char*)
            push typeFilter           ; arg1: typeFilter (int* -- type array ptr)
            mov ecx, warehouse        ; thiscall: ECX = warehouse
            call fnPtr                ; callee cleans 12 bytes (RET 0xC)
            mov retVal, eax           ; capture bool return value in local
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    *outResult = retVal;  // write through pointer outside asm
    return true;
}
TSDEV_SEH_ASM_END
bool callBstSearchWrapper(void* fnPtr, void* warehouse, int* typeFilter,
                          const char* name, void** outNode, int* outResult) {
    dispatchEnter("BstSearch", typeFilter ? static_cast<uint32_t>(*typeFilter) : 0u);
    bool ok = false;
    __try { ok = callBstSearchWrapperImpl(fnPtr, warehouse, typeFilter, name, outNode, outResult); }
    __finally { dispatchLeave(); }
    return ok;
}

// SEH-protected __fastcall call to FUN_101c8380 (verbatim name getter).
// __fastcall: ECX=node pointer, no stack args, RET. Returns char* to the
// verbatim stored name at node+0x1D.
// POD-only (no C++ objects with destructors) so __try is legal under MSVC.
TSDEV_SEH_ASM_BEGIN
bool callVerbatimNameGetterImpl(void* fnPtr, void* nodePtr,
                                const char** outName) {
    *outName = nullptr;
    void* retVal = nullptr;
    __try {
        __asm {
            mov ecx, nodePtr          ; fastcall: ECX = node pointer
            call fnPtr                ; no stack args, RET (no cleanup)
            mov retVal, eax           ; capture char* return value
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    *outName = reinterpret_cast<const char*>(retVal);
    return true;
}
TSDEV_SEH_ASM_END
bool callVerbatimNameGetter(void* fnPtr, void* nodePtr, const char** outName) {
    dispatchEnter("VerbatimNameGetter", 0);
    bool ok = false;
    __try { ok = callVerbatimNameGetterImpl(fnPtr, nodePtr, outName); }
    __finally { dispatchLeave(); }
    return ok;
}

// Restore `len` original bytes at an executable address. Used by the
// TsDevLib destructor to undo the thread-check patches so a
// subsequent TsDevLib instance in the same process can re-scan the (now
// original) bytes successfully. POD-only (no C++ objects with destructors)
// so __try would be legal, but no SEH guard is needed here -- VirtualProtect
// + memcpy are safe; on failure we simply skip the write.
static void restoreBytes(void* addr, const unsigned char* bytes, size_t len) {
    DWORD oldProtect = 0;
    if (VirtualProtect(addr, len, PAGE_EXECUTE_READWRITE, &oldProtect)) {
        std::memcpy(addr, bytes, len);
        VirtualProtect(addr, len, oldProtect, &oldProtect);
    }
}

// --- TS install path discovery (TVS-B.7) -----------------------------------
// normalizeTrailingBackslash / readRegistryRootDir / getConventionalDefaultRoot
// / validateTsInstall / resolveTsInstallRoot now live in
// src/ts_install.h/.cpp (namespace tsdev) so the cache-backup feature can
// reuse the same resolution without duplicating it. Behavior unchanged.

} // namespace

// ============================================================================
// Constructor / Destructor
// ============================================================================

// Defined near the workarea getters below; declared here for the ctor.
static std::wstring workareaDirFromDocuments();
static void seedBuiltinStoreIfEmpty(const std::wstring& workareaDir);

TsDevLib::TsDevLib(const wchar_t* tsPathOverride)
    // The COM guard is constructed FIRST, in the member-initialization list,
    // so CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED) runs before any
    // effective action in the constructor body (SetDllDirectoryW,
    // LoadLibraryW, OrlibResolver, support-DLL loads, patch application,
    // OrlibInit). The default ComApi binds the real CoInitializeEx /
    // CoUninitialize from ole32.dll. If COM init fails (any HRESULT other
    // than S_OK / S_FALSE), the body below throws before touching orlib20.
    : m_comGuard(std::make_unique<ComApartmentGuard>()) {
    // 0. STA COM must be entered on this thread before any orlib20 load or
    //    init. A failed CoInitializeEx (including RPC_E_CHANGED_MODE, which
    //    indicates the thread is already in an incompatible apartment) is a
    //    hard initialization failure: do NOT proceed with orlib loading,
    //    window creation, entry creation, or ELL/XML mutation. The guard's
    //    destructor is a no-op when not initialized, so no CoUninitialize is
    //    issued on this failure path. Include the hexadecimal HRESULT for
    //    diagnostics.
    if (!m_comGuard->initialized()) {
        std::stringstream ss;
        ss << "tsdev: COM initialization failed: HRESULT 0x"
           << std::hex << std::uppercase
           << static_cast<unsigned long>(m_comGuard->initResult());
        tsdev_log_message(TsDevLogLevel::Error, "%s\n", ss.str().c_str());
        throw std::runtime_error(ss.str());
    }

    // Steps 1-13 (SetDllDirectoryW -> OrlibResolver -> support DLLs -> patches ->
    // OrlibInit -> hidden EDIT control) are shared with the private test-only
    // ctor via initAfterCom() so the two construction paths are behaviorally
    // identical past the COM-init step (TVS-L.13).
    initAfterCom(tsPathOverride);
}

// TVS-L.13: shared post-COM initialization body. Called by BOTH constructors
// AFTER the COM apartment guard has been constructed and verified initialized
// (S_OK / S_FALSE). Extracted from the public ctor so the private test-only
// ctor can reuse the exact same sequence without duplicating ~110 lines.
//
// If any step here throws (e.g. orlib20.dll missing, OrlibInit returned FALSE,
// patch application failed), the exception propagates out of the calling
// constructor. NOTE: when a constructor throws, the destructor BODY
// (~TsDevLib) does NOT run -- only the destructors of FULLY-CONSTRUCTED
// members run, in reverse declaration order, during stack unwinding. The
// destructor body runs only when the constructor completes normally (the
// object's lifetime began). So a throw from this body is balanced solely by
// the member destructors: because m_comGuard is a fully-constructed member
// (constructed first in the member-init list), its destructor runs during
// stack unwinding and balances COM exactly once -- the same unwind behavior
// the public ctor already relied on. The ~TsDevLib body's gating by
// m_orlibInitialized / m_editorHwnd / m_patchesApplied matters only for the
// NORMAL-destruction case (object fully constructed, destructor body runs);
// it does NOT participate in the constructor-throw unwind path.
void TsDevLib::initAfterCom(const wchar_t* tsPathOverride) {
    // 1. Resolve the TS install root (override -> registry -> conventional
    //    default). This also reports which mechanism was used via an
    //    Info-level log message.
    m_tsRoot = resolveTsInstallRoot(tsPathOverride);

    // 2. Validate that <root>\Program\orlib20.dll exists. A bad --ts-path
    //    override or a missing install is caught here with a clear error.
    if (!validateTsInstall(m_tsRoot)) {
        tsdev_log_message(TsDevLogLevel::Error,
                     "tsdev: ERROR -- orlib20.dll not found at %ls\\Program\\orlib20.dll.\n"
                     "tsdev: TS install path may be incorrect. Use --ts-path to specify the correct path.\n",
                     m_tsRoot.c_str());
        throw std::runtime_error(
            "tsdev: orlib20.dll not found at <root>\\Program\\orlib20.dll");
    }

    // 3. Derive the Program dir from the resolved root. The workarea paths
    //    (m_myWorkBin / m_wrkPath) are resolved LAZILY at first use -- v10
    //    moved the TSDev library out of the install tree to <Documents>\
    //    TradeStation 10.0\EasyLanguage\WorkArea, and the GetWorkareaPath
    //    export that resolves it attaches to WHServer (see step 8b).
    m_tsProgramDir = m_tsRoot + L"\\Program";

    // 4. Point the loader at the TS Program directory so orlib20.dll and its
    //    dependencies resolve.
    //    Sec. 7.1 diag: enter/leave records around the init steps (the
    //    init-hang window; a hang here leaves the enter record as the last
    //    log line).
    TSDEV_DIAG_LOG("init.SetDllDirectory.enter", "dir=%ls",
                   m_tsProgramDir.c_str());
    if (!SetDllDirectoryW(m_tsProgramDir.c_str())) {
        TSDEV_DIAG_LOG("init.SetDllDirectory.leave", "ok=0 err=%lu",
                       GetLastError());
        throw std::runtime_error(
            "tsdev: SetDllDirectoryW failed for TS Program dir");
    }
    TSDEV_DIAG_LOG("init.SetDllDirectory.leave", "ok=1");

    // 5. Construct OrlibResolver -- loads orlib20.dll via LoadLibraryW,
    //    parses PE headers, builds signature catalog, detects version.
    //    Throws OrlibResolverError on load/PE failure (propagates as
    //    std::runtime_error -- AC6).
    TSDEV_DIAG_LOG("init.LoadLibrary.orlib20.enter", "dll=orlib20.dll");
    m_resolver = std::make_unique<OrlibResolver>(L"orlib20.dll");
    TSDEV_DIAG_LOG("init.LoadLibrary.orlib20.leave", "ok=1");

    // 6. Version check -- warn but do NOT abort if unknown (AC4).
    //    detectVersion() never throws; it is already cached in the resolver.
    const VersionDescriptor& vd = m_resolver->version();
    if (!vd.known || !vd.warningMessage.empty()) {
        tsdev_log_message(TsDevLogLevel::Warning, "tsdev: WARNING -- %s\n",
                     vd.warningMessage.c_str());
    }

    // 7. Pre-load support DLLs (Sec. 13). Failures are non-fatal -- log via
    //    stderr and continue; OrlibInit will fail outright if a truly
    //    required dependency is missing.
    for (const wchar_t* dll : kSupportDlls) {
        TSDEV_DIAG_LOG("init.LoadLibrary.support.enter", "dll=%ls", dll);
        HMODULE h = LoadLibraryW(dll);
        if (!h) {
            TSDEV_DIAG_LOG("init.LoadLibrary.support.leave",
                           "dll=%ls ok=0 err=%lu", dll, GetLastError());
            tsdev_log_message(TsDevLogLevel::Warning,
                         "tsdev: WARNING -- pre-load of %ls failed (err=%lu)\n",
                         dll, GetLastError());
        } else {
            TSDEV_DIAG_LOG("init.LoadLibrary.support.leave", "dll=%ls ok=1",
                           dll);
        }
    }

    // 8. Resolve the 7 core named exports via resolver (the additional
    //    tracked/ad-hoc exports are resolved below as needed).
    m_pOrlibInit      = m_resolver->resolveOrlibInit();
    m_pOrlibExit      = m_resolver->resolveOrlibExit();
    m_pFindExistPos   = m_resolver->resolveFindExistPos();
    m_pCreateEntry    = m_resolver->resolveCreateEntryEX();
    m_pSaveModuleNew  = m_resolver->resolveSaveModuleNew();
    m_pVerifyModule   = m_resolver->resolveVerifyModuleNew();
    // _CloseWarehouseForCurrentThreadAndPath@4 is REMOVED in v10 -- per
    // docs/TS10_PLAN_B_compat.md Sec. 4, closeWarehouse() is then a
    // successful no-op (process exit is the real teardown; an attached
    // client holds +7 m_nLock for its lifetime regardless, so the close
    // could never release it anyway). nullptr -> no-op-true.
    try {
        m_pCloseWarehouse = m_resolver->resolveCloseWarehouse();
    } catch (const OrlibResolverError&) {
        m_pCloseWarehouse = nullptr;
    }
    m_loadTextFileEx  = (LoadTextFileExFn)m_resolver->resolveExport("_LoadTextFileEX@16");
    m_loadMasterRecsEx = (LoadMasterRecsExFn)m_resolver->resolveExport("_LoadMasterRecsEX@16");
    m_getMasterRecByType = (GetMasterRecByTypeFn)m_resolver->resolveExport("_GetMasterRecByType@16");

    // Historical M.4 diagnostics only: these forward-dependency exports are
    // retained in the resolver surface but are not used by the production
    // reverse-dependent traversal (the M.4 path uses the linker below).
    m_getDependencies = (GetDependenciesFn)m_resolver->resolveExport("GetDependencies");
    m_deleteDependencyList = (DeleteDependencyListFn)m_resolver->resolveExport("_DeleteDependencyList@4");

    // Workstream M slice M.4: linker-based reverse-dependency enumeration.
    // Ordinal_28 (RVA 0x1A6340), Ordinal_70 (RVA 0x15E390), and ordinal 85
    // (the linker, FUN_101a9290). The linker is a __fastcall/__stdcall hybrid
    // and is invoked via an inline-asm wrapper.
    m_ord28 = reinterpret_cast<Ordinal28Fn>(m_resolver->resolveExportByOrdinal(28));
    m_ord69 = reinterpret_cast<Ordinal69Fn>(m_resolver->resolveExportByOrdinal(69));
    m_ord70 = reinterpret_cast<Ordinal70Fn>(m_resolver->resolveExportByOrdinal(70));
    m_linkerRaw = (void*)m_resolver->resolveExportByOrdinal(85);

    // 8b. Workarea path resolution is LAZY (v10). The TSDev library moved out
    //     of the install tree in v10: <Documents>\TradeStation 10.0\
    //     EasyLanguage\WorkArea (Bin\ + *.wrk; docs/evidence/ts10/
    //     install_and_paths.md). Resolution goes through orlib20's
    //     GetWorkareaPath export -- which ATTACHES this process to WHServer
    //     (~6 m_nLock refs, live-measured) -- so it must NOT run here: the
    //     recycle engine's never-attached-site census requires our own
    //     contribution to be 0 until the first warehouse dispatch. See
    //     ensureWorkareaResolved().
    //     One eager piece stays here: if the workarea's MBIFuncs.wrk is an
    //     unpopulated stub, seed it from the ProgramData profile template
    //     (orlib InstallTransferBIFuncs semantics) -- built-in EL functions
    //     cannot compile against an empty store. Pure Win32, no attach.
    seedBuiltinStoreIfEmpty(workareaDirFromDocuments());

    // 9. Resolve the signature-based internal functions via resolver
    //    (replaces old base-address + RVA arithmetic).
    //    Workstream M slice M.1: CELCompiler alloc/destroy are now resolved
    //    by orlib20 ORDINAL (66/67), not by signature scan of the raw
    //    ctor/dtor. See docs/M1_HANDOFF.md Sec. R-M.1.1; the underlying raw Ghidra
    //    note is historical/transient and unavailable in a fresh checkout.
    m_pStartCompiling     = m_resolver->resolveStartCompilingProcess();
    m_pEndCompiling       = m_resolver->resolveEndCompilingProcess();
    m_pCELCompilerAlloc   = m_resolver->resolveCELCompilerAlloc();
    m_pCELCompilerDestroy = m_resolver->resolveCELCompilerDestroy();
    // Workstream M slice M.3: resolve the 0x40A notification sender
    // (orlib20 ordinal 57 = FUN_10151de0). Used by verifyModule() (success
    // path) and deleteEntry() (success path, category != 4) to post the
    // library-change notification, matching TSDev's Frida-confirmed
    // ordering. The category != 4 gate is specifically the read-only Function
    // (category 4) exclusion; editable user-created Function (category 1)
    // deletes DO send 0x40A. See docs/RE/RE_M3_0x40A_NOTIFICATION.md
    // Sec. 1.2 / Sec. 2.5.
    m_pNotifyLibChanged   = m_resolver->resolveNotifyLibChanged();
    m_pInitGlobalLookup   = m_resolver->resolveInitGlobalLookup();
    m_pDeleteFromTree     = m_resolver->resolveDeleteFromTree();
    m_pGetWarehouse       = m_resolver->resolveGetWarehouse();
    m_pDeleteOrchestrator = m_resolver->resolveDeleteOrchestrator();
    m_pBuildTypeArray     = m_resolver->resolveBuildTypeArray();
    m_pCelProgWriterCtor  = m_resolver->resolveCelProgramWriterCtor();
    m_pFindItemGetName    = m_resolver->resolveFindItemGetName();
    m_pBstSearchWrapper   = m_resolver->resolveBstSearchWrapper();
    m_pVerbatimNameGetter = m_resolver->resolveVerbatimNameGetter();

    // 10. Resolve 3 data-global RVAs via resolver (replaces hardcoded
    //    error-array/count/HINSTANCE RVA constants).
    m_errArrayPtrRva = m_resolver->resolveErrorArrayPtrRva();
    m_errCountRva    = m_resolver->resolveErrorCountRva();
    m_errHinstRva    = m_resolver->resolveErrorHinstRva();

    // 11. Apply the thread-check INT3 patches via the existing private method
    //     (which delegates to m_resolver->applyPatch). OrlibResolverError
    //     propagates out of the constructor on validation or VirtualProtect
    //     failure (AC6). The original FUN_10011230 finalization path is left
    //     unpatched so the real symbol/finalization flow runs end-to-end.
    applyThreadCheckPatches();

    // 12. Initialize orlib20 (SEH-protected -- AC3).
    TSDEV_DIAG_LOG("init.OrlibInit.enter", "args=(NULL,1,0)");
    if (!callOrlibInit(m_pOrlibInit, NULL, 1, 0)) {
        TSDEV_DIAG_LOG("init.OrlibInit.leave", "ok=0");
        throw std::runtime_error(
            "tsdev: OrlibInit(NULL, 1, 0) raised SEH exception or returned FALSE");
    }
    m_orlibInitialized = true;
    TSDEV_DIAG_LOG("init.OrlibInit.leave", "ok=1");

#ifdef TSDEV_DIAG
    // Sec. 7.1 diag: register the warehouse singleton pointer with the watchdog
    // so it can read the protocol state ([wh+0x04]/[wh+0x6A]/[wh+0x6E]/
    // [wh+0x72]/[wh+0x76], docs/KNOWLEDGE_BASE.md Sec. 2) at hang time. The
    // pointer is obtained through the resolved GetWarehouse export (existing
    // project knowledge) -- not by hacking orlib20 internals. The watchdog
    // itself only performs plain SEH-protected memory reads of that pointer.
    //
    // Review F2: the WHOLE block (including the callGetWarehouse call) is
    // compiled out of the production build. TSDEV_DIAG_SET_WAREHOUSE expands
    // to a no-op there, but the callGetWarehouse(...) orlib20 call would
    // still execute -- production must perform no new orlib20 call on the
    // init path (behavior-identical invariant, diag_log.h header claim).
    {
        void* whDiag = nullptr;
        if (callGetWarehouse(
                reinterpret_cast<GetWarehouseFn>(m_pGetWarehouse), 0,
                &whDiag) && whDiag) {
            TSDEV_DIAG_SET_WAREHOUSE(whDiag);
        }
    }
#endif

    // 13. Create the hidden EDIT control used to hold source text.
    m_editorHwnd = createHiddenEditControl();
    if (!m_editorHwnd) {
        callOrlibExit(m_pOrlibExit);
        throw std::runtime_error("tsdev: failed to create hidden EDIT control");
    }
}

// ============================================================================
// TVS-L.13: PRIVATE test-only construction seam.
//
// This ctor is PRIVATE (declared in src/tsdev_lib.h) and the ONLY intended
// caller is the test-only free function tsdev::makeTsDevLibForTest(...)
// (declared in the INTERNAL header src/tsdev_lib_test_hooks.h, which is NOT
// part of the public user API). End users cannot call this ctor: the
// parameter type TsDevLibTestConfig is forward-declared (opaque) in the
// public header and defined only in the internal/test-only header.
//
// Contract (enforced by tests/test_tsdev_com_init_seam.cpp):
//   - Constructs the COM apartment guard with the INJECTED ComApi
//     (config.comApi) instead of the default real CoInitializeEx. This lets a
//     pure unit test drive COM init with mock function pointers and never
//     touch the test process's real COM apartment state.
//   - On COM init FAILURE (any HRESULT other than S_OK / S_FALSE, including
//     RPC_E_CHANGED_MODE and a generic E_FAIL): throws std::runtime_error
//     naming the exact hexadecimal HRESULT (uppercase, 0x%08X form, matching
//     the public ctor's diagnostic format) and does NOTHING else -- no
//     SetDllDirectoryW, no orlib20 / support-DLL load, no patch application,
//     no OrlibInit, no warehouse access. The guard's destructor is a no-op
//     (m_initialized == false), so the injected CoUninitialize is NOT called.
//     COM failure is a HARD stop before every later step.
//   - On COM init SUCCESS (S_OK or S_FALSE) with config.throwAfterCom == true:
//     throws std::runtime_error IMMEDIATELY after the COM guard is
//     constructed, simulating a later-constructor exception. The guard's
//     destructor runs during stack unwinding and calls the injected
//     CoUninitialize EXACTLY once. No orlib20 / patch / warehouse side effect
//     runs (the throw happens before initAfterCom is reached).
//   - On COM init SUCCESS with config.throwAfterCom == false: proceeds with
//     the normal constructor body via initAfterCom() -- identical to the
//     public ctor. This path requires a real TradeStation install and is NOT
//     exercised by the pure unit test.
// ============================================================================
TsDevLib::TsDevLib(const wchar_t* tsPathOverride,
                   const TsDevLibTestConfig& config)
    // Construct the COM guard with the INJECTED ComApi so the test controls
    // CoInitializeEx / CoUninitialize. The guard is constructed FIRST (member-
    // init list) so COM is entered before any later step, exactly as in the
    // public ctor.
    : m_comGuard(std::make_unique<ComApartmentGuard>(config.comApi)) {
    // COM-init hard-failure check. Identical diagnostic format to the public
    // ctor: "tsdev: COM initialization failed: HRESULT 0x%08X" (uppercase
    // hex). On failure the guard is NOT initialized, so its destructor is a
    // no-op -- the injected CoUninitialize is never called, and NO later step
    // (SetDllDirectory / orlib / patch / warehouse) runs because we throw
    // here, before initAfterCom.
    if (!m_comGuard->initialized()) {
        std::stringstream ss;
        ss << "tsdev: COM initialization failed: HRESULT 0x"
           << std::hex << std::uppercase
           << static_cast<unsigned long>(m_comGuard->initResult());
        tsdev_log_message(TsDevLogLevel::Error, "%s\n", ss.str().c_str());
        throw std::runtime_error(ss.str());
    }

    // COM succeeded (S_OK or S_FALSE). If the test requested a simulated
    // later-constructor exception, throw NOW -- before any orlib20 / patch /
    // warehouse side effect. The COM guard is a fully-constructed member, so
    // its destructor runs during stack unwinding and calls the injected
    // CoUninitialize EXACTLY once, balancing the successful CoInitializeEx on
    // this thread. This is the "later-constructor exception after COM
    // success" unwind path (TVS-L.13 acceptance criterion 5).
    if (config.throwAfterCom) {
        throw std::runtime_error(
            "tsdev: injected post-COM constructor exception (TVS-L.13 test seam)");
    }

    // COM succeeded and no simulated throw: proceed with the normal
    // constructor body, shared with the public ctor via initAfterCom() so the
    // two paths are behaviorally identical past the COM-init step. This path
    // requires a real TradeStation install (orlib20.dll) and is NOT exercised
    // by the pure unit test.
    //
    // Workstream M slice M.1: copy the optional onCompilerReady test hook
    // from the config BEFORE initAfterCom() so it is in place by the time
    // any verifyModule() call runs. The public ctor leaves m_onCompilerReady
    // as nullptr (its default), so production code is unaffected.
    m_onCompilerReady = config.onCompilerReady;
    // Workstream M slice M.2: copy the optional onSaveModuleNewReady test
    // hook from the config BEFORE initAfterCom() so it is in place by the
    // time any saveSource() call runs. The public ctor leaves
    // m_onSaveModuleNewReady as nullptr (its default), so production code is
    // unaffected.
    m_onSaveModuleNewReady = config.onSaveModuleNewReady;
    // Workstream M slice M.3: copy the optional onNotifyReady test hook
    // from the config BEFORE initAfterCom() so it is in place by the time
    // any verifyModule() or deleteEntry() call runs. The public ctor leaves
    // m_onNotifyReady as nullptr (its default), so production code is
    // unaffected. The current M.3 implementation invokes this hook at the
    // would-be 0x40A send point on the configured post-success paths.
    m_onNotifyReady = config.onNotifyReady;
    m_onReverseDependentRevalidationReady = config.onReverseDependentRevalidationReady;
    initAfterCom(tsPathOverride);
}

// Test-only wrapper for the SEH-protected _LoadMasterRecsEX call (RC-13).
// Declared only in src/tsdev_lib_test_hooks.h; delegates to the exact
// helper used by TsDevLib::enumerateReverseDependents(). No TsDevLib
// instance or orlib20 state is needed, so the seam remains a pure
// unit-test boundary (no dispatchEnter/dispatchLeave side effects: the
// Impl helper owns only the __try/__except block).
bool invokeLoadMasterRecsExForTest(LoadMasterRecsExTestFn fn, int category,
                                   HGLOBAL* outBuf, const char* path,
                                   int filterMode, int* outResult) {
    LoadMasterRecsExSehResult seh;
    bool ok = callLoadMasterRecsExImpl(
        reinterpret_cast<LoadMasterRecsExFn>(fn), category, outBuf, path,
        filterMode, &seh);
    if (outResult) *outResult = seh.result;
    return ok;
}

// Test-only wrapper for the SEH-protected close call. It is declared only in
// src/tsdev_lib_test_hooks.h and delegates to the exact helper used by the
// production TsDevLib::closeWarehouse() implementation. No TsDevLib instance
// or orlib20 state is needed, so the seam remains a pure unit-test boundary.
bool invokeCloseWarehouseForTest(CloseWarehouseTestFn fn) {
    return callCloseWarehouseHelper(
        reinterpret_cast<CloseWarehouseFn>(fn), 0);
}

// ============================================================================
// TVS-L.13: test-only factory. Thin wrapper around the private ctor above.
// Returns a std::unique_ptr<TsDevLib> so the caller's ownership is explicit
// and the public ~TsDevLib() balances COM + OrlibExit on the same thread.
// Declared in the INTERNAL header src/tsdev_lib_test_hooks.h (NOT a public
// header); the public tsdev_lib.h only friend-declares it so it can reach the
// private ctor. End users never see or call this function.
//
// Defined directly here (NOT in a re-opened namespace tsdev {} block) because
// this entire TU is already inside `namespace tsdev` (opened at the top of the
// file). Re-opening it would create a nested tsdev::tsdev namespace and the
// symbol would not match the declaration in tsdev_lib_test_hooks.h.
// ============================================================================
std::unique_ptr<TsDevLib> makeTsDevLibForTest(
    const wchar_t* tsPathOverride,
    const TsDevLibTestConfig& config) {
    // Construct via the private test-only ctor and hand ownership to the
    // caller. If the ctor throws (COM failure or throwAfterCom), no object is
    // produced and the unique_ptr is never set -- the COM guard's destructor
    // has already balanced COM during the ctor's stack unwinding.
    return std::unique_ptr<TsDevLib>(
        new TsDevLib(tsPathOverride, config));
}

TsDevLib::~TsDevLib() {
    if (m_editorHwnd && IsWindow(m_editorHwnd)) {
        DestroyWindow(m_editorHwnd);
        m_editorHwnd = nullptr;
    }
    // Destroy the STATIC parent AFTER the EDIT child so that destroying
    // the parent does not prematurely take the child with it.
    if (m_editorParent && IsWindow(m_editorParent)) {
        DestroyWindow(m_editorParent);
        m_editorParent = nullptr;
    }
    // Only call OrlibExit if OrlibInit actually succeeded. If the constructor
    // threw before OrlibInit (e.g. during patch application), calling
    // OrlibExit without a prior init is unsafe.
    if (m_orlibInitialized && m_pOrlibExit) {
        callOrlibExit(m_pOrlibExit);
    }
    // Restore all patch sites to their original bytes AFTER OrlibExit but
    // BEFORE m_resolver (unique_ptr) is destroyed -- the resolver still owns
    // the loaded orlib20.dll and its base address, so baseAddress() is valid
    // here. This returns the in-memory DLL to its original state so that a
    // subsequent TsDevLib instance in the same process can re-scan the
    // original-byte signatures (the thread-check signatures scan for 0xCC).
    // Without this restoration the second instance's scan finds the patched
    // bytes (0x90) and throws OrlibResolverError. The patch-site count is
    // authoritative in docs/SIGNATURE_CATALOG.md.
    if (m_patchesApplied) {
        uintptr_t base = m_resolver->baseAddress();
        // Thread-check patches: restore 1 original byte (0xCC) each. Only
        // restore sites whose RVA was actually cached before a possible
        // throw; for a site where applyPatch threw after the RVA was cached,
        // writing the original byte back is a harmless no-op (the patch was
        // never written).
        for (size_t i = 0;
             i < sizeof(m_threadCheckRvas) / sizeof(m_threadCheckRvas[0]);
             i++) {
            if (m_threadCheckRvas[i] != 0) {
                restoreBytes(reinterpret_cast<void*>(base + m_threadCheckRvas[i]),
                             &m_threadCheckOriginalBytes[i], 1);
            }
        }
        m_patchesApplied = false;
    }
    // DLLs are released automatically at process exit; do not FreeLibrary
    // orlib20.dll here because internal threads/state may still reference it.
    // The resolver (m_resolver) owns the HMODULE and does not FreeLibrary
    // it either (matching the existing behavior).
}

// ============================================================================
// Public API
// ============================================================================

int TsDevLib::findExistPos(const std::string& name, ComponentType type,
                           bool* sehFailed) {
    if (sehFailed) *sehFailed = false;
    // Sec. 7.1 diag (review F5b): bracket the _FindExistPos crossing -- every
    // op path (insert/modify/delete/exists/get-source/enumerate) starts
    // here, and a hang here previously ended the log unnamed (only the
    // CLI-level post-call batch phase existed).
    TSDEV_DIAG_LOG("dispatch.FindExistPos.enter",
                   "cat=%d name=%s", getCategory(type), name.c_str());
    FindExistPosSehResult seh;
    if (!callFindExistPos(m_pFindExistPos, name.c_str(),
                          getCategory(type), &seh)) {
        // SEH exception -- treat as "not found"
        if (sehFailed) *sehFailed = true;
        TSDEV_DIAG_LOG("dispatch.FindExistPos.leave",
                       "cat=%d name=%s ok=0 seh=1 result=0",
                       getCategory(type), name.c_str());
        return 0;
    }
    TSDEV_DIAG_LOG("dispatch.FindExistPos.leave",
                   "cat=%d name=%s result=%d", getCategory(type),
                   name.c_str(), seh.result);
    return seh.result;
}

int TsDevLib::createEntry(ComponentType type, const std::string& name,
                          int& errCode) {
    errCode = 0;
    int progId = 0;
    // Sec. 7.1 diag: enter/leave around the _CreateEntryEX dispatch call site.
    TSDEV_DIAG_LOG("dispatch.CreateEntryEX.enter", "cat=%d sub=%d name=%s",
                   getCategory(type), getSubType(type), name.c_str());
    // TVS-3: in-flight marker around the raw _CreateEntryEX dispatch (this
    // direct call bypasses the call* helper layer; dispatchLeave is called
    // on BOTH the normal and the SEH path below).
    dispatchEnter("CreateEntryEX", static_cast<uint32_t>(getCategory(type)));
    __try {
        progId = m_pCreateEntry(getCategory(type), getSubType(type),
                                name.c_str(), 0, 0, &errCode);
        dispatchLeave();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        dispatchLeave();
        // CreateEntryEX can raise SEH on certain malformed states; treat as
        // a hard failure (ProgId 0).
        TSDEV_DIAG_LOG("dispatch.CreateEntryEX.leave",
                       "cat=%d name=%s ok=0 seh=1", getCategory(type),
                       name.c_str());
        return 0;
    }
    TSDEV_DIAG_LOG("dispatch.CreateEntryEX.leave",
                   "cat=%d name=%s progId=%d errCode=%d", getCategory(type),
                   name.c_str(), progId, errCode);
    // TVS-L.10: createEntry no longer records the created entry in a
    // process-global (g_lastCreated is removed). The SINGLE create-path
    // cleanup owner is doInsert in the CLI, which already has the (type,
    // name, progId) triple in local scope and calls
    // requiresCreatePathCleanup() + deleteEntry(flush=false) on every
    // post-createEntry failure. This eliminates the shared mutable state
    // that previously coupled createEntry, verifyModule, and modifyEntry.
    return progId;
}

// saveSource input-validation helper, extracted because saveSource uses
// __try/__except for the _SaveModule_New crossing and MSVC C2712 forbids
// objects with destructors (SourceValidation carries a std::string) in
// such functions. Returns true when the source satisfies the
// src/source_codec.h contract; otherwise logs the user-facing codec
// message at Error level and returns false.
static bool sourceValidForSave(int progId, const std::string& source) {
    const SourceValidation validation = validateSourceBytes(source);
    if (!validation.valid()) {
        tsdev_log_message(TsDevLogLevel::Error,
                          "tsdev: saveSource refused for progId=%d: %s\n",
                          progId, validation.message.c_str());
        return false;
    }
    return true;
}

bool TsDevLib::saveSource(ComponentType type, int progId,
                          const std::string& source, bool isVerified) {
    // Encoding-boundary enforcement (src/source_codec.h): refuse input
    // that cannot survive the save path. This is the single funnel every
    // insert/modify/upsert flows through, so it is enforced here even
    // though the CLI also validates at input time and in doInsert/doModify
    // (those produce the user-facing diagnostics; this is defense-in-depth
    // for direct library consumers). On refusal NOTHING is mutated: the
    // EDIT control keeps its previous content and _SaveModule_New is never
    // invoked, so a mismatched source can never be written into the entry.
    if (!sourceValidForSave(progId, source)) {
        return false;
    }
    m_lastSource = source;
    if (!setSourceText(m_editorHwnd, source)) {
        // Unreachable after a successful validation (the decode is
        // deterministic given valid UTF-8); defense-in-depth only.
        tsdev_log_message(TsDevLogLevel::Error,
                          "tsdev: saveSource UTF-8 decode failed for progId=%d "
                          "after validation passed (internal inconsistency)\n",
                          progId);
        return false;
    }
    // --- Workstream M slice M.2: invoke the optional test-only
    // save-module-ready hook immediately BEFORE the _SaveModule_New@20 call,
    // capturing the flags word (arg3) and password buffer (arg5) so a test
    // can assert the TSDev-parity values. m_onSaveModuleNewReady is nullptr
    // in production (public ctor), so this is a pure test seam with no
    // production side effect. ---
    // TSDev parity: FUN_00452290 forces IsProtected+IsProtectedPlus (bits 5+6)
    // for all items, using internal default password "!p$Kn@aSus" (0x00567b40).
    // Category bits 0-2 from type_word & 0x7. Bit 4 (is_verified) set when
    // re-saving an already-verified item (modify path). See docs/RE/RE_M2_SAVEMODULE_NEW.md.
    static const char kInternalDefaultPassword[] = "!p$Kn@aSus";  // TSDev internal default at 0x00567b40, NOT a user secret
    unsigned int saveFlags = (getCategory(type) & 0x7) | 0x60;
    if (isVerified) {
        saveFlags |= 0x10;  // bit 4 = is_verified (FUN_0044f720 returns 1 for re-saves)
    }
    char savePasswordBuf[64] = {};
    // Zero the full buffer first; copy the 10-byte default into its leading
    // bytes, so only the unused tail remains zero at the call.
    memcpy(savePasswordBuf, kInternalDefaultPassword, sizeof(kInternalDefaultPassword) - 1);
    if (m_onSaveModuleNewReady) {
        m_onSaveModuleNewReady(&saveFlags, savePasswordBuf, 64,
                               static_cast<int>(type), progId);
    }
    int result = 0;
    // Sec. 7.1 diag (review F5b): bracket the _SaveModule_New@20 crossing -- the
    // warehouse write window (RCA Sec. 3 batch path; previously only a post-call
    // marker existed, so a hang inside the call ended the log unnamed).
    TSDEV_DIAG_LOG("dispatch.SaveModule_New.enter",
                   "cat=%d progId=%d flags=0x%X verified=%d srcBytes=%zu",
                   getCategory(type), progId, saveFlags,
                   isVerified ? 1 : 0, source.size());
    // TVS-3: in-flight marker around the raw _SaveModule_New@20 dispatch
    // (direct call, bypasses the call* helper layer; dispatchLeave on BOTH
    // the normal and the SEH path).
    dispatchEnter("SaveModule_New", static_cast<uint32_t>(progId));
    __try {
        result = m_pSaveModuleNew(getCategory(type), progId,
                                  &saveFlags, m_editorHwnd, savePasswordBuf);
        dispatchLeave();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        dispatchLeave();
        TSDEV_DIAG_LOG("dispatch.SaveModule_New.leave",
                       "cat=%d progId=%d ok=0 seh=1", getCategory(type),
                       progId);
        return false;
    }
    TSDEV_DIAG_LOG("dispatch.SaveModule_New.leave",
                   "cat=%d progId=%d result=%d ok=%d", getCategory(type),
                   progId, result, (result == 1) ? 1 : 0);
    return (result == 1);
}

std::string TsDevLib::getSource(ComponentType type, const std::string& name) {
    // 1. Find the progId via findExistPos (SEH-protected internally).
    int progId = findExistPos(name, type);
    if (progId <= 0) return "";  // not found

    // 1b. Check the internal-encryption flag BEFORE calling _LoadTextFileEX.
    //     _GetMasterRecByType@16 retrieves the 266-byte (0x10A) master record
    //     for this item. Bit 10 (mask 0x400) of the USHORT at byte offset
    //     0x7B indicates "internally encrypted on disk" (this is NOT a
    //     password-protection feature). When this bit is set, _LoadTextFileEX
    //     requires a non-NULL password buffer to trigger the internal
    //     decryption path (Branch C in FUN_101a0f90). The get-side buffer is
    //     a separate 64-byte buffer that is zero-initialized before the call;
    //     the loader then populates it from the embedded password. Any
    //     non-NULL pointer works for this decryption path.
    //     If _GetMasterRecByType fails (SEH exception or returns 0), we
    //     gracefully fall back to _LoadTextFileEX with NULL (the plain-text
    //     path) as before.
    unsigned char masterRec[0x10A] = {};
    GetMasterRecByTypeSehResult mrSeh;
    // Sec. 7.1 diag: _GetMasterRecByType@16 dispatches worker cmd 0x0D
    // (FUN_101d2a50) internally -- bracket the call (get-source path).
    TSDEV_DIAG_LOG("dispatch.GetMasterRecByType.enter",
                   "cat=%d progId=%d when=get-source", getCategory(type),
                   progId);
    if (callGetMasterRecByType(m_getMasterRecByType, getCategory(type),
                               getSubType(type), progId, masterRec,
                               &mrSeh)) {
        TSDEV_DIAG_LOG("dispatch.GetMasterRecByType.leave",
                       "cat=%d progId=%d when=get-source ok=%d",
                       getCategory(type), progId, mrSeh.result ? 1 : 0);
        if (mrSeh.result) {
            unsigned short flags = *(unsigned short*)(masterRec + 0x7B);
            if (flags & 0x400) {
                // Source is internally encrypted on disk. Passing a non-NULL
                // password buffer triggers Branch C in FUN_101a0f90, which
                // extracts the embedded password from the data header and
                // decrypts the source body. This separate get-side buffer is
                // zero-initialized before the call and then populated by the
                // loader; its prior contents do not matter -- any non-NULL
                // pointer triggers the decrypt path.
                char decryptBuffer[64] = {};
                LoadTextFileExSehResult decryptSeh;
                if (!callLoadTextFileEx(m_loadTextFileEx, nullptr,
                                        getCategory(type), progId,
                                        decryptBuffer, &decryptSeh)) {
                    return "";  // SEH exception in orlib20
                }
                HGLOBAL decryptHMem = decryptSeh.result;
                if (decryptHMem == NULL) return "";  // failure (encrypted or error)

                char* decryptText = (char*)GlobalLock(decryptHMem);
                std::string decryptResult;
                if (decryptText) {
                    decryptResult = std::string(decryptText);
                    // RC-13: Win32-correct unlock (FALSE + NO_ERROR is the
                    // benign single-lock release); freed below either way.
                    unlockHGlobalBeforeFree(decryptHMem, "decryptHMem");
                }
                GlobalFree(decryptHMem);
                return decryptResult;
            }
        }
    }

    // 2. Call _LoadTextFileEX@16 with NULL password (plain text items),
    //    SEH-protected via the POD-only callLoadTextFileEx helper. getSource
    //    itself holds std::string objects (with destructors), so __try cannot
    //    appear directly in this function (MSVC C2712); the helper contains
    //    only POD types and owns the __try/__except block.
    LoadTextFileExSehResult seh;
    if (!callLoadTextFileEx(m_loadTextFileEx, nullptr, getCategory(type),
                            progId, nullptr, &seh)) {
        return "";  // SEH exception in orlib20
    }
    HGLOBAL hMem = seh.result;
    if (hMem == NULL) return "";  // failure (not found or error)

    // 3. Lock, copy, free. GlobalLock returns a pointer to the ANSI source
    //    text; GlobalFree releases the HGLOBAL allocated by orlib20.
    char* text = (char*)GlobalLock(hMem);
    std::string result;
    if (text) {
        result = std::string(text);
        // RC-13: Win32-correct unlock (FALSE + NO_ERROR is the benign
        // single-lock release); freed below either way.
        unlockHGlobalBeforeFree(hMem, "hMem");
    }
    GlobalFree(hMem);
    return result;
}

// --- Master-record layout (no orlib20 / TS dependency) -----------------------
// Layout of one master record in the buffer returned by _LoadMasterRecsEX@16
// (and _GetMasterRecByType@16), per the proven layout in
// docs/KNOWLEDGE_BASE.md Sec. 22: 0x10A (266) bytes per record, short ProgId
// at 0x00, DESCRIPTION/summary text (char[0x3D]) at 0x17, category/sub-type
// byte at 0xE9. Records carry NO stored name anywhere -- item names live in
// the warehouse name index (KB Sec. 23), which is therefore the ONLY
// authority for name existence. The 0x17 field (a historical "name offset"
// misnomer) is a description/summary field and must NEVER be matched against
// a name query. The enumerateReverseDependents record walk keeps its own
// copies of the offsets.
namespace {

// Pure tri-state contract handling for a name-index lookup result
// (docs/KNOWLEDGE_BASE.md Sec. 22/23). Two states MUST stay distinct:
//   - a MISSING item  -> lookupOk == true, exists == false (clean answer)
//   - a BROKEN lookup -> lookupOk == false (FAILURE: the caller must
//     surface an error -- init-failure semantics -- NEVER a silent
//     "not found"; exists/storedName/progId carry no answer at all)
// Unit-tested via the test-only seam tsdev::makeNameIndexOutcomeForTest.
// mechanismOk is false when the name-index machinery is missing, SEH-failing
// at the mechanism level, or answered with a contradictory BST result/node
// pair (see TsDevLib::enumerateRecords()); found/verbatimName/progId are the
// healthy-path lookup facts (progId is the raw FindExistPos result).
EnumerateResult makeNameIndexOutcome(bool mechanismOk, bool found,
                                     const std::string& verbatimName,
                                     int progId) {
    EnumerateResult result;
    if (!mechanismOk) {
        result.lookupOk = false;
        return result;
    }
    if (found) {
        result.exists = true;
        result.storedName = verbatimName;
        // A found name with a non-positive FindExistPos result keeps the
        // established contract (exists=1, progId=0): the lookup answered,
        // only the ProgId channel is unavailable.
        result.progId = progId > 0 ? progId : 0;
    }
    return result;
}
} // namespace

// Test-only wrapper for the pure name-index outcome classifier above. It is
// declared only in src/tsdev_lib_test_hooks.h and delegates to the exact
// helper used by the production TsDevLib::enumerateRecords() result
// contract. No TsDevLib instance, orlib20, or TradeStation is needed, so the
// seam remains a pure unit-test boundary.
//
// Defined directly here (NOT in a re-opened namespace tsdev {} block) because
// this entire TU is already inside `namespace tsdev` (opened at the top of the
// file). Re-opening it would create a nested tsdev::tsdev namespace and the
// symbol would not match the declaration in tsdev_lib_test_hooks.h.
EnumerateResult makeNameIndexOutcomeForTest(bool mechanismOk, bool found,
                                            const std::string& verbatimName,
                                            int progId) {
    return makeNameIndexOutcome(mechanismOk, found, verbatimName, progId);
}

EnumerateResult TsDevLib::enumerateRecords(ComponentType type,
                                           const std::string& searchName) {
    int category = getCategory(type);

    // --- Name-index lookup: the ONLY authority for name existence ---
    // Master records carry NO stored name (record +0x17 is a
    // DESCRIPTION/summary field -- docs/KNOWLEDGE_BASE.md Sec. 22/23), so
    // record text is NEVER matched against the query: a description string
    // is not proof of existence. The lookup is the warehouse name-index
    // path:
    //
    // FUN_101aa720 returns the ProgId (not the name) in non-server mode
    // (DAT_1024405f == 0, which is our case), so we call FUN_101d37d0
    // (BST search) + FUN_101c8380 (name getter) directly. This is the same
    // path FUN_101aa720 takes in server mode, but we bypass the
    // server/non-server branch since FUN_101c8380 works in both modes.
    // The stored name comes from the WAREHOUSE, not from source text
    // (HARD RULE 0).
    //
    // Degraded mode fails LOUDLY: missing machinery or any SEH failure at
    // the mechanism level yields EnumerateResult::lookupOk == false (an
    // error to surface -- init-failure semantics), never a silent
    // "not found". A missing item is a clean exists == false with
    // lookupOk == true.
    bool mechanismOk =
        m_pGetWarehouse && m_pBuildTypeArray && m_pBstSearchWrapper &&
        m_pVerbatimNameGetter && m_pFindExistPos;
    bool found = false;
    std::string verbatimName;
    int progId = 0;

    if (mechanismOk) {
        void* warehouse = nullptr;
        if (!callGetWarehouse(
                reinterpret_cast<GetWarehouseFn>(m_pGetWarehouse),
                0, &warehouse) || !warehouse) {
            // SEH in GetWarehouse, or no warehouse singleton: the name
            // index cannot be searched at all.
            mechanismOk = false;
        } else {
            // Build the type filter array via FUN_101d7fa0 (same as
            // FUN_101aa720 does internally). FUN_101d7fa0 is __stdcall:
            // arg1=category, arg2=*outBuf, RET 0x8. Returns outBuf pointer.
            int typeFilterBuf[16] = {};
            if (!callBuildTypeArray(m_pBuildTypeArray, category,
                                    typeFilterBuf)) {
                mechanismOk = false;  // SEH in the type-filter build
            } else {
                // Call FUN_101d37d0 (BST search wrapper).
                // __thiscall: ECX=warehouse, stack=(typeFilter, name, *outNode),
                // RET 0xC. Returns bool (1=found, 0=not found). Stores BST node
                // pointer in *outNode.
                void* nodePtr = nullptr;
                int bstResult = 0;
                if (!callBstSearchWrapper(
                        m_pBstSearchWrapper, warehouse, typeFilterBuf,
                        searchName.c_str(), &nodePtr, &bstResult)) {
                    mechanismOk = false;  // SEH in the BST name search
                } else if ((bstResult != 0) != (nodePtr != nullptr)) {
                    // Contradictory-but-SEH-free answer: the search says
                    // "found" but stored no node, or says "not found" yet
                    // stored a node. A mechanism answering inconsistently
                    // is BROKEN machinery -- never a silent "not found".
                    // (The only clean missing-item answer is "not found"
                    // with NO node, which falls through below.)
                    mechanismOk = false;
                } else if (bstResult != 0 && nodePtr) {
                    // Call FUN_101c8380 (verbatim name getter).
                    // __fastcall: ECX=node pointer, no stack args, RET.
                    // Returns char* to the verbatim stored name at node+0x1D.
                    const char* verbatim = nullptr;
                    if (!callVerbatimNameGetter(
                            m_pVerbatimNameGetter, nodePtr, &verbatim) ||
                        !verbatim) {
                        mechanismOk = false;  // SEH / no name on the node
                    } else {
                        found = true;
                        verbatimName = std::string(verbatim);
                        // Get ProgId separately via FindExistPos (BST).
                        bool sehFailed = false;
                        progId = findExistPos(searchName, type, &sehFailed);
                        if (sehFailed) {
                            // SEH in the authoritative ProgId lookup: the
                            // lookup system is broken, not the name absent.
                            mechanismOk = false;
                        }
                    }
                }
            }
        }
    }

    return makeNameIndexOutcome(mechanismOk, found, verbatimName, progId);
}

bool TsDevLib::listItems(ComponentType type,
                         std::vector<std::string>& outNames) {
    outNames.clear();

    // WHServer name-index enumeration (src/whserver_names.h): the master
    // record family carries NO stored name, so the IWHouse name index
    // (ProgramsCountByType / NextId / ProgramById -> Name) is the only
    // authoritative source. The pure walk lives in collectTypeNames() over
    // the IWhNameSource seam (unit-tested with a fake provider); the real
    // COM provider binds the proven activation chain (KB Sec. 17) on THIS
    // thread -- the owning STA the COM apartment guard initialized (see the
    // same-thread contract in tsdev_lib.h).
    ensureWorkareaResolved();
    const std::wstring myWorkDir =
        resolveMyWorkDirFromBinPath(m_myWorkBin.c_str());
    if (myWorkDir.empty()) {
        tsdev_log_message(TsDevLogLevel::Warning,
                          "tsdev: listItems: %s\n", "mywork_unresolved");
        return false;  // workarea dir unresolved: WHouseEx Create=1 must never
                       // run against an unresolved/guessed path
    }
    try {
        WhComNameSource source(myWorkDir);
        return collectTypeNames(source, type, outNames);
    } catch (const std::exception& e) {
        // COM activation/bind failure (the ctor throws with the failing
        // stage + HRESULT). Documented state: outNames stays EMPTY.
        tsdev_log_message(TsDevLogLevel::Warning, "tsdev: listItems: %s\n",
                          e.what());
        outNames.clear();
        return false;
    } catch (...) {
        tsdev_log_message(TsDevLogLevel::Warning,
                          "tsdev: listItems: %s\n", "unknown exception");
        outNames.clear();
        return false;
    }
}

std::string TsDevLib::verifyModule(ComponentType type, int progId,
                                    CreatePathFailureStage* outStage) {
    // Workstream M slice M.1 -- TSDev-parity CELCompiler lifecycle.
    //
    // TSDev (FUN_00451800 / FUN_004D9480) allocates+constructs the
    // 0x58-byte CELCompiler via orlib20 ordinal export 66 (FUN_10165840 =
    // operator_new(0x58) + inlined ctor body) and destructs+frees via
    // ordinal 67 (FUN_10165900 = member-dtor helper calls + operator
    // delete(p, 0x58)). The CLI MUST NOT separately malloc/memset the
    // object (ordinal 66 does both) and MUST NOT std::free the pointer
    // after ordinal 67 (that would double-free).
    //
    // Field layout written by TSDev (FUN_00451800 at 0x00451ac4-0x00451af9),
    // from warehouse type mapping (NOT source-text parsing):
    //   +0x08 = category (whType low 8 bits)  = getCategory(type)
    //   +0x0C = subtype                      = getSubType(type)
    //   +0x10 = ProgId                        = progId
    //   +0x18 = notification HWND             = m_editorHwnd
    //   +0x28 = NOT WRITTEN by TSDev (left as uninitialized heap; ctor does NOT zero it).
    // After StartCompilingProcess, before _VerifyModule_New, FUN_004D9480
    // zeroes +0x00 and +0x04 (the result fields). See
    // docs/M1_HANDOFF.md Sec. R-M.1.2-Sec. R-M.1.5; the underlying raw Ghidra note is
    // historical/transient and unavailable in a fresh checkout.

    // --- 1. Allocate + construct via ordinal 66 (no malloc, no memset) ---
    void* compilerMem = nullptr;
    if (!callAlloc(reinterpret_cast<CELCompilerAllocFn>(m_pCELCompilerAlloc),
                   &compilerMem)) {
        // SEH inside the alloc+ctor wrapper. No object was produced (the
        // wrapper allocates internally; on SEH we treat it as a ctor
        // failure). Nothing to free -- ordinal 66 owns its own allocation.
        if (outStage) *outStage = CreatePathFailureStage::VerifyModule_SehCtor;
        return "tsdev: CELCompiler alloc+ctor (ordinal 66) raised an exception";
    }
    if (!compilerMem) {
        // Ordinal 66 returned NULL -- operator_new(0x58) failed inside the
        // wrapper. Preserve the OOM stage/error behavior.
        if (outStage) *outStage = CreatePathFailureStage::VerifyModule_Oom;
        return "tsdev: out of memory allocating CELCompiler object";
    }

    std::string errors;

    // --- 2. Write the TSDev-parity fields (warehouse type mapping) ---
    //   +0x08 = category, +0x0C = subtype, +0x10 = ProgId, +0x18 = HWND.
    //   +0x28 is NOT written (TSDev does not write it; ctor does NOT zero it -- uninitialized heap).
    char* base = static_cast<char*>(compilerMem);
    *(reinterpret_cast<int*>(base + 0x08)) = getCategory(type);
    *(reinterpret_cast<int*>(base + 0x0C)) = getSubType(type);
    *(reinterpret_cast<int*>(base + 0x10)) = progId;
    *(reinterpret_cast<HWND*>(base + 0x18)) = m_editorHwnd;

    // --- 3. StartCompilingProcess (cdecl, no args) ---
    if (!callStartCompiling(
            reinterpret_cast<StartCompilingFn>(m_pStartCompiling))) {
        // Destroy via ordinal 67 (dtor + free). NO std::free -- ordinal 67
        // already calls operator delete(p, 0x58).
        callDestroy(reinterpret_cast<CELCompilerDestroyFn>(m_pCELCompilerDestroy),
                    compilerMem);
        if (outStage) *outStage = CreatePathFailureStage::VerifyModule_SehStartCompiling;
        return "tsdev: StartCompilingProcess raised an exception";
    }

    // --- 4. Zero the result fields (+0x00, +0x04) AFTER StartCompilingProcess
    //     and BEFORE _VerifyModule_New, matching FUN_004D9480. These are the
    //     cumulative compile-result fields that VerifyModule_New populates;
    //     TSDev zeroes them here so stale state from a prior compile does not
    //     leak into this one. ---
    *(reinterpret_cast<int*>(base + 0x00)) = 0;
    *(reinterpret_cast<int*>(base + 0x04)) = 0;

    // --- 5. Invoke the optional test-only compiler-ready hook immediately
    //     BEFORE _VerifyModule_New. In TSDev this is the point where
    //     FUN_004D9480 has just zeroed +0x00/+0x04 and is about to call
    //     FUN_004D91E0 -> _VerifyModule_New. The hook receives the live
    //     compiler object so a test can assert the TSDev-parity field
    //     layout. m_onCompilerReady is nullptr in production (public ctor),
    //     so this is a pure test seam with no production side effect. ---
    if (m_onCompilerReady) {
        m_onCompilerReady(compilerMem, static_cast<int>(type), progId);
    }

    // --- 5b. M.4b.1: Pre-verify link (TSDev FUN_004d91e0 parity).
    //     TSDev calls Ordinal_28 + Ordinal_69 BEFORE _VerifyModule_New.
    //     The pre-verify link populates the module cache (module+0x23d)
    //     and makes function names resolvable during compilation. Without
    //     this, the compiler cannot resolve called function names to
    //     ProgIds, and no 0xFA3 function-call dependency entries are
    //     written. For newly created modules the .ell file may not exist
    //     yet, so the link may fail -- that is non-fatal (the module can
    //     still be verified if it has no unresolved function calls). ---
    //     Sec. 7.1 diag: "link" batch-phase marker (Ordinal_28/69 calls).
    TSDEV_DIAG_LOG("phase.link.enter", "cat=%d progId=%d when=pre-verify",
                   getCategory(type), progId);
    linkModule(type, progId);
    TSDEV_DIAG_LOG("phase.link.leave", "cat=%d progId=%d when=pre-verify",
                   getCategory(type), progId);

    // --- 6. VerifyModule_New, SEH-guarded. Error text is read directly from
    //     the global error array after this call (see readErrorsFromArray).
    //     Args unchanged: HWND=m_editorHwnd, category=getCategory(type),
    //     ProgId=progId, flag=1, compiler=compilerMem. ---

    // M.4b.1 DEBUG: Trace warehouse state around _VerifyModule_New.
    // cmd 0x13 (dispatched inside _VerifyModule_New via FUN_101a9a90)
    // uses warehouse+0x5E (IProgram) and checks warehouse+0xB2.
    // M.4b.1 DEBUG (DB-population probe): FUN_101d3a50 (cmd 0x0F dispatcher)
    // checks warehouse+0xAE != 0 before dispatching cmd 0x0F, which writes
    // the dependency DB used by cmd 0x3B (Callers). If 0xAE is NULL here,
    // cmd 0x0F is skipped and the DB stays empty (zero callers for all).
    {
        void* wh = nullptr;
        if (callGetWarehouse(reinterpret_cast<GetWarehouseFn>(m_pGetWarehouse), 0, &wh) && wh) {
            char* whp = reinterpret_cast<char*>(wh);
            void* iface5E = *reinterpret_cast<void**>(whp + 0x5E);
            int b2 = *reinterpret_cast<int*>(whp + 0xB2);
            void* ifaceAE = *reinterpret_cast<void**>(whp + 0xAE);
            TSDEV_DBG("verifyModule: BEFORE VerifyModule_New cat=%d progId=%d 0x5E=%p 0xB2=%d 0xAE=%p\n",
                      getCategory(type), progId, iface5E, b2, ifaceAE);
        }
    }

    VerifySehResult seh;
    // Sec. 7.1 diag: enter/leave around the ROOT _VerifyModule_New dispatch call
    // site (the compile/verify window).
    TSDEV_DIAG_LOG("dispatch.VerifyModule_New.enter",
                   "cat=%d progId=%d role=root", getCategory(type), progId);
    if (!callVerify(
            reinterpret_cast<VerifyModuleFn>(m_pVerifyModule),
            m_editorHwnd, getCategory(type), progId, compilerMem, &seh)) {
        TSDEV_DIAG_LOG("dispatch.VerifyModule_New.leave",
                       "cat=%d progId=%d role=root ok=0 seh=1",
                       getCategory(type), progId);
        callEndCompiling(reinterpret_cast<EndCompilingFn>(m_pEndCompiling), 0);
        // Destroy via ordinal 67 (dtor + free). NO std::free.
        callDestroy(reinterpret_cast<CELCompilerDestroyFn>(m_pCELCompilerDestroy),
                    compilerMem);
        if (outStage) *outStage = CreatePathFailureStage::VerifyModule_SehVerify;
        return "tsdev: VerifyModule_New raised an exception";
    }
    TSDEV_DIAG_LOG("dispatch.VerifyModule_New.leave",
                   "cat=%d progId=%d role=root verifyResult=%d",
                   getCategory(type), progId, seh.verifyResult);

    // M.4b.1 DEBUG: Trace warehouse state after _VerifyModule_New.
    // Also re-read warehouse+0xAE to see whether verify (which calls
    // FUN_101d3a50 -> cmd 0x0F inside CompileText) sets it.
    {
        void* wh = nullptr;
        if (callGetWarehouse(reinterpret_cast<GetWarehouseFn>(m_pGetWarehouse), 0, &wh) && wh) {
            char* whp = reinterpret_cast<char*>(wh);
            void* iface5E = *reinterpret_cast<void**>(whp + 0x5E);
            int b2 = *reinterpret_cast<int*>(whp + 0xB2);
            void* ifaceAE = *reinterpret_cast<void**>(whp + 0xAE);
            TSDEV_DBG("verifyModule: AFTER VerifyModule_New cat=%d progId=%d result=%d 0x5E=%p 0xB2=%d 0xAE=%p\n",
                      getCategory(type), progId, seh.verifyResult, iface5E, b2, ifaceAE);
        }
    }

    // --- 7. Build the error string from the global error array ---
    if (seh.verifyResult != 1) {
        // Compile failure -- read error records directly from orlib20.dll globals.
        errors = readErrorsFromArray(&m_lastSource);
        if (errors.empty()) {
            // No error text in the array (or array empty). Fall back to synthesized message.
            errors = "tsdev: VerifyModule_New returned "
                     + std::to_string(seh.verifyResult)
                     + " with no error text";
        }
        if (outStage) *outStage = CreatePathFailureStage::VerifyModule_CompileErrors;
    }

    // --- 7b. M.4: Reverse-dependent revalidation (TSDev FUN_004D91E0 parity).
    //     Only on verify success AND category in 0/1/4 (matching TSDev's gate
    //     at 0x004d92b2-0x004d92bd). The traversal revalidates all reverse
    //     dependents (callers) of the just-verified module. EndCompilingProcess
    //     is deferred until AFTER the traversal (matching TSDev's
    //     FUN_004D9480 which calls EndCompilingProcess after FUN_004D91E0
    //     returns). The compiler object stays alive during the traversal. ---
    if (seh.verifyResult == 1) {
        // M.4b.1: Post-verify link. TSDev calls Ordinal_69 (FUN_101a3e00)
        // after _VerifyModule_New succeeds to link the module and populate
        // the dep-list cache (module+0x23d) with 0xFA3 function-call
        // dependency entries. TSDev FUN_004d8fb0 does this for categories
        // 0/1/4; we do it for ALL categories because our automation needs
        // the dep-list populated on the first verification (TSDev relies on
        // the pre-verify link during subsequent re-verifications for other
        // categories). Without this, enumerateReverseDependents finds no
        // 0xFA3 entries for newly created items. SEH-protected; failure is
        // non-fatal (the module is still verified, just not linked).
        // Sec. 7.1 diag: "link" batch-phase marker (post-verify).
        TSDEV_DIAG_LOG("phase.link.enter", "cat=%d progId=%d when=post-verify",
                       getCategory(type), progId);
        linkModule(type, progId);
        TSDEV_DIAG_LOG("phase.link.leave", "cat=%d progId=%d when=post-verify",
                       getCategory(type), progId);

        int rootCategory = getCategory(type);
        if (rootCategory == 0 || rootCategory == 1 || rootCategory == 4) {

            // --- 7b.1: Worker cmd 0x0D (FindProgram) dispatch (TSDev FUN_004d75b0 parity).
            //     TSDev's post-verify block (FUN_004D91E0 / FUN_004d75b0) sends
            //     worker thread command 0x0D for categories 0/1/4 (Strategy/
            //     Function-subtype/Function) immediately after _VerifyModule_New
            //     succeeds and the module is linked. It sets warehouse+0x12 =
            //     category and warehouse+0x16 = ProgId, then dispatches cmd 0x0D
            //     through FUN_101d2630. The worker loads the program record and
            //     fires WHServer.exe COM events that cause orchart.exe to
            //     recalculate applied dependent indicators. Without this,
            //     modifying a function does not immediately trigger chart
            //     recalc (KB Sec. 12, Sec. 13).
            //     Non-fatal: a NULL warehouse, warehouse+0xAE == 0, or dispatcher
            //     SEH all skip the dispatch; the verify/modify still succeeds.
            if (m_pGetWarehouse && m_pCmdDispatcher) {
                void* wh = nullptr;
                if (callGetWarehouse(reinterpret_cast<GetWarehouseFn>(m_pGetWarehouse), 0, &wh) && wh) {
                    char* whp = reinterpret_cast<char*>(wh);
                    void* programsIface = *reinterpret_cast<void**>(whp + 0xAE);
                    if (!programsIface) {
                        TSDEV_DBG("verifyModule: post-verify cmd 0x0D skipped, warehouse+0xAE is NULL (cat=%d progId=%d)\n",
                                  rootCategory, progId);
                    } else {
                        *reinterpret_cast<int*>(whp + 0x12) = rootCategory;
                        *reinterpret_cast<int*>(whp + 0x16) = progId;
                        TSDEV_DBG("verifyModule: dispatching post-verify cmd 0x0D cat=%d progId=%d wh=%p 0xAE=%p\n",
                                  rootCategory, progId, wh, programsIface);
                        // Sec. 7.1 diag: enter/leave around the post-verify
                        // worker cmd 0x0D (FindProgram) dispatch call site.
                        TSDEV_DIAG_LOG("dispatch.cmd0x0D.enter",
                                       "cat=%d progId=%d when=post-verify",
                                       rootCategory, progId);
                        if (!callCmdDispatcher(m_pCmdDispatcher, wh, 0x0D)) {
                            TSDEV_DIAG_LOG("dispatch.cmd0x0D.leave",
                                           "cat=%d progId=%d when=post-verify ok=0 seh=1",
                                           rootCategory, progId);
                            TSDEV_DBG("verifyModule: post-verify cmd 0x0D SEH (cat=%d progId=%d)\n",
                                      rootCategory, progId);
                        } else {
                            void* iProgramResult = *reinterpret_cast<void**>(whp + 0x5E);
                            TSDEV_DIAG_LOG("dispatch.cmd0x0D.leave",
                                           "cat=%d progId=%d when=post-verify ok=1 iProgram=%p",
                                           rootCategory, progId, iProgramResult);
                            TSDEV_DBG("verifyModule: post-verify cmd 0x0D OK, 0x5E=%p (cat=%d progId=%d)\n",
                                      iProgramResult, rootCategory, progId);
                        }
                    }
                } else {
                    TSDEV_DBG("verifyModule: post-verify cmd 0x0D skipped, warehouse unavailable (cat=%d progId=%d)\n",
                              rootCategory, progId);
                }
            } else {
                TSDEV_DBG("verifyModule: post-verify cmd 0x0D skipped, dispatcher/GetWarehouse unresolved (cat=%d progId=%d)\n",
                          rootCategory, progId);
            }

            // Strategy (cat-0) roots skip the contract-check AND the
            // reverse-dependent traversal below unless the legacy behavior
            // is explicitly re-enabled. A strategy cannot be a dependency
            // target: dep-list entries (0xFA3/0xFA4) record FUNCTION
            // references only, TSDev's own dependent query returns empty
            // for strategy roots, and the scan was the dominant WHServer
            // VAS consumer. Categories 1/4 keep the full path.
            // The gate applies only at this verifyModule entry (root)
            // level: the recursive dependent descent inside
            // traverseReverseDependents still accepts dep.category == 0
            // (defensive parity -- in practice dep-lists never reference
            // strategies).
            if (rootCategory == 0 &&
                !tsdev_get_traverse_strategy_dependents()) {
                TSDEV_DIAG_LOG("traverse.skipped",
                               "rootCat=%d rootProgId=%d reason=strategy-root",
                               rootCategory, progId);
                // Production-visible counterpart of the diag record: a
                // strategy root skips the reverse-dependent traversal by
                // design; emit at Info (-v) so non-diag builds surface it.
                tsdev_log_message(TsDevLogLevel::Info,
                                  "verifyModule: strategy root skipped "
                                  "reverse-dependent traversal (cat=%d "
                                  "progId=%d)\n",
                                  rootCategory, progId);
            } else {
                // Contract-change check: compare old vs new master record.
                // Intended old-record capture before saveSource() is currently
                // missing and is an escalated M.4 blocker. Until it is populated,
                // m_hasOldMasterRec remains false and this defaults to changed.
                bool contractChanged = true;  // default: assume changed
                if (m_hasOldMasterRec) {
                    // Read the new master record.
                    char newRec[0x10A] = {};
                    GetMasterRecByTypeSehResult gmSeh;
                    // Sec. 7.1 diag: _GetMasterRecByType@16 dispatches worker cmd
                    // 0x0D (FUN_101d2a50) internally -- bracket the call.
                    TSDEV_DIAG_LOG("dispatch.GetMasterRecByType.enter",
                                   "cat=%d progId=%d when=contract-check",
                                   rootCategory, progId);
                    if (callGetMasterRecByType(m_getMasterRecByType,
                            rootCategory, getSubType(type), progId, newRec, &gmSeh)
                        && gmSeh.result == 1) {
                        TSDEV_DIAG_LOG("dispatch.GetMasterRecByType.leave",
                                       "cat=%d progId=%d when=contract-check ok=1",
                                       rootCategory, progId);
                        int cmpResult = compareMasterRecsContractSeh(
                            (const char*)m_oldMasterRec, (const char*)newRec);
                        contractChanged = (cmpResult == 0);  // 0 = changed
                    }
                    m_hasOldMasterRec = false;  // reset for next operation
                }

                // Traverse reverse dependents with an explicit visited-set; cycle termination is not established when contractChanged=true (M.4 blocker).
                // Sec. 7.1 diag: "traverse" batch-phase marker (the currently silent
                // reverse-dependent revalidation region).
                std::set<int> visited;
                visited.insert(progId);  // root is already visited
                TSDEV_DIAG_LOG("phase.traverse.enter",
                               "rootCat=%d rootProgId=%d", rootCategory, progId);
                traverseReverseDependents(type, progId, compilerMem,
                                          contractChanged, visited, 0);
                TSDEV_DIAG_LOG("phase.traverse.leave",
                               "rootCat=%d rootProgId=%d", rootCategory, progId);
            }  // strategy-root traversal skip
        }
    }

    // --- 8. EndCompilingProcess (fastcall, 1 arg = 0) ---
    callEndCompiling(reinterpret_cast<EndCompilingFn>(m_pEndCompiling), 0);

    // --- 8b. M.3: Post-success 0x40A library-change notification
    //     (TSDev parity). TSDev's FUN_00453f70 calls orlib20 Ordinal_57
    //     AFTER EndCompilingProcess on verify success (Frida-confirmed
    //     ordering: verify success -> EndCompilingProcess ->
    //     ShowRecalculationWarning -> 0x40A send -> compiler destruction).
    //     The send is GATED on verify success (seh.verifyResult == 1) --
    //     failed compile/verify does NOT send 0x40A (R-M.3.2). The hook
    //     fires immediately BEFORE the actual 0x40A post (the same point
    //     at which TSDev calls Ordinal_57), capturing the (msg, wParam,
    //     lParam) tuple plus the affected componentType and progId so a
    //     test can assert the TSDev-parity packing. If Ordinal_57 failed
    //     to resolve (m_pNotifyLibChanged == nullptr), the notification is
    //     silently skipped (R-M.3.3 error semantics -- no crash, no
    //     failure), but the hook still fires (it captures the intent to
    //     send). See docs/RE/RE_M3_0x40A_NOTIFICATION.md Sec. 2.5 / Sec. 3.1. ---
    if (seh.verifyResult == 1) {
        unsigned short category = static_cast<unsigned short>(getCategory(type));
        unsigned short progIdWord = static_cast<unsigned short>(progId & 0xFFFF);
        LPARAM lParam = (static_cast<LPARAM>(category) << 16) | progIdWord;
        if (m_onNotifyReady) {
            m_onNotifyReady(0x40A, 0, lParam, static_cast<int>(type), progId);
        }
        if (m_pNotifyLibChanged) {
            // SEH-protected (orlib20 boundary). Fire-and-forget: a
            // notification exception is ignored and must not fail the
            // insert/modify operation (R-M.3.3 error semantics).
            // Sec. 7.1 diag (review F5b): bracket the 0x40A notification send
            // (verify-success path). callNotifyLibChanged returns whether
            // the call completed without SEH -- log that as the leave status.
            TSDEV_DIAG_LOG("dispatch.NotifyLibChanged.enter",
                           "cat=%d progId=%d when=verify-success",
                           category, progIdWord);
            bool notified = callNotifyLibChanged(
                reinterpret_cast<NotifyLibChangedFn>(m_pNotifyLibChanged),
                category, progIdWord);
            TSDEV_DIAG_LOG("dispatch.NotifyLibChanged.leave",
                           "cat=%d progId=%d when=verify-success ok=%d",
                           category, progIdWord, notified ? 1 : 0);
        }
    }

    // --- 9. Destroy + free via ordinal 67. NO std::free -- ordinal 67 already
    //     calls operator delete(p, 0x58). Calling std::free here would
    //     double-free. ---
    callDestroy(reinterpret_cast<CELCompilerDestroyFn>(m_pCELCompilerDestroy),
                compilerMem);

    // TVS-L.10: create-path partial-entry cleanup is NO LONGER owned here.
    // The previous TD-001 branch keyed cleanup off the process-global
    // g_lastCreated (set by createEntry) and only fired when !errors.empty()
    // -- i.e. it covered compile errors but only INCIDENTALLY covered the
    // OOM / SEH-ctor / SEH-StartCompiling / SEH-Verify early returns (they
    // happen to return a non-empty string), and it did NOT cover the
    // saveSource failure at all (that exit happens before verifyModule is
    // reached). The SINGLE authoritative owner is now doInsert in the CLI,
    // which calls requiresCreatePathCleanup(progId, stage) on EVERY
    // post-createEntry failure (saveSource fail + every verifyModule
    // failure mode) and routes them through one deleteEntry(flush=false)
    // call. The stage is reported back via `outStage` so doInsert can
    // record WHICH path failed. On the success (empty errors) return,
    // outStage is left untouched (the caller initializes it to a sentinel).
    return errors;
}

bool TsDevLib::linkModule(ComponentType type, int progId) {
    if (!m_ord28 || !m_ord69 || !m_ord70) {
        TSDEV_DBG("linkModule: exports not resolved (ord28=%p ord69=%p ord70=%p)\n",
                  m_ord28, m_ord69, m_ord70);
        return false;
    }

    const int kRecordSize = 0x10A;
    const int cat = getCategory(type);

    // Step 1: get the partial record via Ordinal_28.
    unsigned char partialBuf[kRecordSize] = {};
    Ord28SehResult ord28r;
    if (!callOrd28(m_ord28, cat, progId, /*flag=*/0, partialBuf, &ord28r)) {
        TSDEV_DBG("linkModule: cat=%d pid=%d ord28 SEH\n", cat, progId);
        return false;
    }
    if (ord28r.result != 1) {
        TSDEV_DBG("linkModule: cat=%d pid=%d ord28 result=%d\n",
                  cat, progId, ord28r.result);
        return false;
    }

    // Step 2: link the module via Ordinal_69. This reads the object code
    // from the .ell file, resolves forward dependencies (populating 0xFA3
    // dep-list entries), and caches the linked record at module+0x23d.
    Ord69SehResult ord69r;
    if (!callOrd69(m_ord69, cat, progId, partialBuf, &ord69r)) {
        TSDEV_DBG("linkModule: cat=%d pid=%d ord69 SEH\n", cat, progId);
        return false;
    }
    void* linkedRec = ord69r.result;
    if (!linkedRec) {
        TSDEV_DBG("linkModule: cat=%d pid=%d ord69 returned NULL\n", cat, progId);
        return false;
    }

    TSDEV_DBG("linkModule: cat=%d pid=%d ord69 OK linkedRec=%p\n",
              cat, progId, linkedRec);

    // Step 3: release the caller's reference. The cache at module+0x23d
    // holds its own reference, so the linked record stays alive.
    // Sec. 7.1 diag (review F5b): bracket the Ordinal_70 release (part of the
    // link phase the RCA lists on the batch path).
    Ord70SehResult r70;
    TSDEV_DIAG_LOG("dispatch.Ord70.enter",
                   "cat=%d progId=%d when=linkModule reason=release", cat,
                   progId);
    callOrd70(m_ord70, linkedRec, 0, &r70);
    TSDEV_DIAG_LOG("dispatch.Ord70.leave",
                   "cat=%d progId=%d when=linkModule ok=%d result=%d", cat,
                   progId, r70.result >= 0 ? 1 : 0, r70.result);

    return true;
}

void TsDevLib::refreshCache() {
    if (!m_pGetWarehouse || !m_pCmdDispatcher) {
        return;
    }

    // TSDev-style cache refresh, emulating FUN_101c09f0 / FUN_101c51b0:
    //
    // Step 1: Get the warehouse. If [warehouse+0x5E] (IWHouse interface)
    //         is null, dispatch cmd 0x0F to initialize it.
    // Step 2: Set [warehouse+0x12] = 0xC and dispatch cmd 0x4E
    //         (FUN_101d2630) to notify the worker thread.
    //
    // Note: This refreshes the IWHouse interface at [warehouse+0x5E] but
    // does NOT refresh the COM server enumeration cache at [warehouse+0xAE]
    // used by _LoadMasterRecsEX@16. Newly created records are visible to
    // FindExistPos (which uses the in-memory BST) but not to
    // _LoadMasterRecsEX@16's get-all-records method. Name lookup
    // (enumerateRecords) handles this by searching the in-memory BST name
    // index (FUN_101d37d0 + FUN_101c8380) with the ProgId from FindExistPos
    // -- never through the record buffer, which carries no stored name
    // (docs/KNOWLEDGE_BASE.md Sec. 22/23).

    // Step 1: Get the warehouse.
    void* warehouse = nullptr;
    if (!callGetWarehouse(
            reinterpret_cast<GetWarehouseFn>(m_pGetWarehouse), 0, &warehouse)) {
        return;
    }
    if (!warehouse) {
        return;
    }

    char* wh = reinterpret_cast<char*>(warehouse);
    void* iface5E = *reinterpret_cast<void**>(wh + 0x5E);
    void* ifaceAE_entry = *reinterpret_cast<void**>(wh + 0xAE);
    TSDEV_DBG("refreshCache: ENTRY 0x5E=%p 0xAE=%p\n", iface5E, ifaceAE_entry);

    // Step 1a: If [warehouse+0x5E] is null, dispatch cmd 0x0F to initialize.
    if (!iface5E && m_pCmd0FDispatcher && m_pBuildTypeArray &&
        m_pCelProgWriterCtor) {
        int typeArray[16] = {};
        if (callBuildTypeArray(m_pBuildTypeArray, 0, typeArray)) {
            // CELProgramWriter buffer (0x280 bytes, zero-initialized).
            unsigned char writerBuf[0x280] = {};
            callCelProgramWriterCtor(m_pCelProgWriterCtor, writerBuf);
            // Sec. 7.1 diag: enter/leave around the cmd 0x0F dispatch call site
            // (refreshCache re-initialization path).
            TSDEV_DIAG_LOG("dispatch.cmd0x0F.enter", "when=refreshCache");
            callCmd0FDispatcher(m_pCmd0FDispatcher, warehouse,
                                typeArray, 0, writerBuf);
            // Re-read [warehouse+0x5E] after cmd 0x0F.
            iface5E = *reinterpret_cast<void**>(wh + 0x5E);
            TSDEV_DIAG_LOG("dispatch.cmd0x0F.leave",
                           "when=refreshCache iface5E=%p", iface5E);
            void* ifaceAE_after0F = *reinterpret_cast<void**>(wh + 0xAE);
            TSDEV_DBG("refreshCache: AFTER cmd 0x0F 0x5E=%p 0xAE=%p\n",
                      iface5E, ifaceAE_after0F);
        }
    }

    // If [warehouse+0x5E] is still NULL after the cmd 0x0F re-initialization
    // attempt, we cannot safely dispatch cmd 0x4E (it dereferences the
    // IWHouse interface at [warehouse+0x5E], causing ACCESS_VIOLATION on
    // NULL). This happens in serve mode after a delete operation corrupts
    // the warehouse interface. Skip the refresh -- name lookup
    // (enumerateRecords) searches the in-memory BST name index and does not
    // need the IWHouse interface.
    if (!iface5E) {
        TSDEV_DBG("tsdev: refreshCache -- [warehouse+0x5E] is NULL after cmd 0x0F, "
                  "skipping cmd 0x4E (interface cannot be re-initialized)\n");
        return;
    }

    // Step 2: Set [warehouse+0x12] = 0xC and dispatch cmd 0x4E.
    // (The previous Step 2 -- dispatching cmd 0x0D via FUN_101d2990 to
    // obtain a fresh COM interface -- has been removed. In our CLI context
    // the COM server cannot provide a fresh interface, so cmd 0x0D
    // returns null and clears [warehouse+0x5E], making it useless.
    // _GetMasterRecByType@16 dispatches cmd 0x0D via a DIFFERENT path
    // (FUN_101d2a50) and returns a single warehouse record by ProgId.)
    *reinterpret_cast<int*>(wh + 0x12) = 0xC;
    // Sec. 7.1 diag: enter/leave around the cmd 0x4E (cache refresh) dispatch
    // call site. [wh+0x4E] is the worker HRESULT (docs/KNOWLEDGE_BASE.md Sec. 2)
    // -- read after the (completed) dispatch for the result record.
    TSDEV_DIAG_LOG("dispatch.cmd0x4E.enter", "when=refreshCache");
    callCmdDispatcher(m_pCmdDispatcher, warehouse, 0x4E);
    TSDEV_DIAG_LOG("dispatch.cmd0x4E.leave",
                   "when=refreshCache hresult=0x%08X",
                   *reinterpret_cast<unsigned int*>(wh + 0x4E));
}

std::vector<TsDevLib::ReverseDependent> TsDevLib::enumerateReverseDependents(
    int rootProgId, int rootCategory) {
    std::vector<ReverseDependent> result;
    (void)rootCategory;  // rootCategory is unused; we scan all categories.

    if (!m_linkerRaw || !m_ord28 || !m_ord70 || !m_loadMasterRecsEx) {
        return result;  // exports not resolved -- no deps
    }

    // Refresh cache so newly created records are visible.
    refreshCache();

    // Enumerate all categories (0-7). For each candidate, get the linked
    // record via the linker (ordinal 85) and scan each element's dep-list
    // for a forward reference to rootProgId (type 0xfa3 or 0xfa4).
    const int kRecordSize = 0x10A;
    const int kProgIdOffset = 0x00;   // short ProgId
    const int kSubTypeOffset = 0xE9;  // byte subtype
    const size_t kElemSize = 0xb5;
    const size_t kMaxDepListCopy = 8192;

    for (int cat = 0; cat <= 7; cat++) {
        HGLOBAL buf = NULL;
        LoadMasterRecsExSehResult lmrSeh;
        // Sec. 7.1 diag: _LoadMasterRecsEX@16 triggers worker cmds
        // 0x07/0x08/0x09 -- bracket the dispatch call site (per category).
        TSDEV_DIAG_LOG("dispatch.LoadMasterRecsEX.enter",
                       "cat=%d when=reverse-enum", cat);
        if (!callLoadMasterRecsEx(m_loadMasterRecsEx, cat, &buf,
                                  (const char*)NULL, 1, &lmrSeh)) {
            TSDEV_DIAG_LOG("dispatch.LoadMasterRecsEX.leave",
                           "cat=%d when=reverse-enum ok=0 seh=1", cat);
            // RC-13: callLoadMasterRecsExImpl takes ownership of any
            // partially allocated buffer on the raise path (frees *outBuf
            // and NULLs it), so buf is NULL here; the guard is
            // defense-in-depth only.
            if (buf) GlobalFree(buf);
            continue;  // SEH -- skip this category
        }
        TSDEV_DIAG_LOG("dispatch.LoadMasterRecsEX.leave",
                       "cat=%d when=reverse-enum count=%d", cat,
                       lmrSeh.result);
        int count = lmrSeh.result;
        if (count <= 0 || buf == NULL) {
            if (buf) GlobalFree(buf);
            continue;
        }

        char* records = (char*)GlobalLock(buf);
        if (!records) {
            GlobalFree(buf);
            continue;
        }

        for (int i = 0; i < count; i++) {
            char* rec = records + (size_t)i * kRecordSize;

            short candidateProgId = 0;
            unsigned char candidateSubType = 0;
            if (!sehReadShort(rec + kProgIdOffset, &candidateProgId) ||
                !sehReadByte(rec + kSubTypeOffset, &candidateSubType)) {
                continue;
            }
            if (candidateProgId <= 0) continue;
            if ((int)candidateProgId == rootProgId) continue;  // skip root

            // Step 1: get the partial record via Ordinal_28.
            unsigned char partialBuf[kRecordSize] = {};
            Ord28SehResult ord28r;
            if (!callOrd28(m_ord28, cat, (int)candidateProgId, /*flag=*/0,
                           partialBuf, &ord28r)) {
                continue;
            }
            if (ord28r.result != 1) continue;

            // Step 2: call the linker (ordinal 85) to get the linked record.
            // Sec. 7.1 diag (review F5b): this per-record linker call sits in
            // the RCA's "silent region" between elem blocks -- bracket it so
            // a hang here names the blocked call and the record being
            // processed.
            LinkerSehResult linkr;
            TSDEV_DIAG_LOG("dispatch.Linker.enter",
                           "cat=%d progId=%d when=reverse-enum", cat,
                           (int)candidateProgId);
            if (!callLinkerSafe(m_linkerRaw, cat, (int)candidateProgId,
                                /*errorFlag=*/0, partialBuf, &linkr)) {
                TSDEV_DIAG_LOG("dispatch.Linker.leave",
                               "cat=%d progId=%d when=reverse-enum ok=0 "
                               "seh=1", cat, (int)candidateProgId);
                continue;
            }
            TSDEV_DIAG_LOG("dispatch.Linker.leave",
                           "cat=%d progId=%d when=reverse-enum ok=1 ptr=%p",
                           cat, (int)candidateProgId, linkr.ptr);
            void* linkedRec = linkr.ptr;
            if (!linkedRec) {
                TSDEV_DBG("  enumerateReverseDependents: cat=%d pid=%d linker returned NULL\n",
                          cat, (int)candidateProgId);
                continue;
            }

            // Step 3: walk the element array and scan dep-lists.
            bool isReverseDep = false;
            int elemCount = 0;
            void* elemArray = nullptr;
            if (!sehReadInt((const char*)linkedRec + 0x29, &elemCount) ||
                !sehReadPtr((const char*)linkedRec + 0x4f, &elemArray)) {
                // Release the record even if the read failed.
                // Sec. 7.1 diag (review F5b): Ordinal_70 release in the
                // previously-silent per-record region.
                Ord70SehResult r70;
                TSDEV_DIAG_LOG("dispatch.Ord70.enter",
                               "cat=%d progId=%d when=reverse-enum "
                               "reason=release-after-read-failure", cat,
                               (int)candidateProgId);
                callOrd70(m_ord70, linkedRec, 0, &r70);
                TSDEV_DIAG_LOG("dispatch.Ord70.leave",
                               "cat=%d progId=%d when=reverse-enum ok=%d "
                               "result=%d", cat, (int)candidateProgId,
                               r70.result >= 0 ? 1 : 0, r70.result);
                continue;
            }

            TSDEV_DBG("  enumerateReverseDependents: cat=%d pid=%d elemCount=%d elemArray=%p\n",
                      cat, (int)candidateProgId, elemCount, elemArray);

            unsigned char depBuf[kMaxDepListCopy] = {};
            if (elemCount > 0 && elemArray) {
                for (int ei = 0; ei < elemCount && !isReverseDep; ei++) {
                    const unsigned char* elem =
                        (const unsigned char*)elemArray + (size_t)ei * kElemSize;

                    unsigned int depListSize = 0;
                    void* depListPtr = nullptr;
                    if (!sehReadUInt(elem + 0x73, &depListSize) ||
                        !sehReadPtr(elem + 0x7b, &depListPtr)) {
                        continue;  // skip this element on SEH
                    }

                    if (!depListPtr || depListSize == 0) {
                        TSDEV_DBG("    elem[%d]: depList empty (size=%u ptr=%p)\n",
                                  ei, depListSize, depListPtr);
                        continue;
                    }

                    size_t copySize = depListSize < kMaxDepListCopy
                                          ? depListSize
                                          : kMaxDepListCopy;
                    if (!sehMemcpy(depListPtr, depBuf, copySize)) {
                        continue;  // skip this element on SEH during copy
                    }

                    std::vector<DepListEntry> entries =
                        parseDepList(depBuf, copySize);
                    TSDEV_DBG("    elem[%d]: depListSize=%u entries=%zu",
                              ei, depListSize, entries.size());
                    for (size_t ei2 = 0; ei2 < entries.size() && ei2 < 8; ei2++) {
                        TSDEV_DBG(" [%zu]type=0x%X ref=%d", ei2,
                                  entries[ei2].type, entries[ei2].funcRef);
                    }
                    TSDEV_DBG("\n");
                    for (const auto& e : entries) {
                        if (e.type == 0xFA3 || e.type == 0xFA4) {
                            if (e.funcRef == rootProgId) {
                                isReverseDep = true;
                                break;
                            }
                        }
                    }
                }
            }

            // Step 4: release the linked record via Ordinal_70.
            // Sec. 7.1 diag (review F5b): Ordinal_70 release in the
            // previously-silent per-record region.
            Ord70SehResult r70;
            TSDEV_DIAG_LOG("dispatch.Ord70.enter",
                           "cat=%d progId=%d when=reverse-enum reason=release",
                           cat, (int)candidateProgId);
            callOrd70(m_ord70, linkedRec, 0, &r70);
            TSDEV_DIAG_LOG("dispatch.Ord70.leave",
                           "cat=%d progId=%d when=reverse-enum ok=%d "
                           "result=%d", cat, (int)candidateProgId,
                           r70.result >= 0 ? 1 : 0, r70.result);

            if (isReverseDep) {
                result.push_back({(int)candidateProgId, cat,
                                  (int)candidateSubType});
            }
        }

        // RC-13: Win32-correct unlock (FALSE + NO_ERROR is the benign
        // single-lock release); freed below either way.
        unlockHGlobalBeforeFree(buf, "buf");
        GlobalFree(buf);
    }

    return result;
}

// M.4b.1: Warehouse-level reverse-dependent (Callers) enumeration.
//
// Drives the orlib20 warehouse worker-thread command protocol (cmd 0x0D ->
// cmd 0x3B) -- the SAME mechanism TSDev.exe uses (FUN_004cad90 /
// FUN_004D91E0; see docs/RE/RE_M4_REVERSE_DEPENDENT_REVALIDATION.md Sec. 9).
// Read-only: does NOT compile, verify, or modify any item.
//
// The cmd 0x0D path is the RAW cmd 0x0D via callCmdDispatcher
// (FUN_101d2630), NOT the _GetMasterRecByType@16 side-effect. This most
// closely matches TSDev's FUN_004d7040 (Sec. 9.1), which sets warehouse+0x12 =
// type and warehouse+0x16 = ProgId, then dispatches cmd 0x0D. The raw path
// leaves the root CELProgram record pointer at warehouse+0x5e, which cmd
// 0x3B (IProgram::Callers) reads as the "current record" context.
//
// SafeArray entry format (Sec. 9.7): variable-length entries, parsing starts at
// byte offset 4 of the accessed data, stride = 8 + nameLength + 0x16.
// Entry layout:
//   +0x00: 2 bytes -- type/category
//   +0x02: 4 bytes -- ID (ProgId)
//   +0x06: 2 bytes -- string length (nameLength)
//   +0x08: nameLength bytes -- name string
//   +0x08+nameLength: 0x16 (22) bytes -- metadata block
std::vector<TsDevLib::CallerInfo> TsDevLib::enumerateCallers(
    ComponentType type, const std::string& name) {

    TSDEV_DBG("enumCallers: ENTER name=\"%s\" type=%d\n", name.c_str(), (int)type);

    // Prerequisites: warehouse singleton + cmd dispatcher must be resolved.
    if (!m_pGetWarehouse || !m_pCmdDispatcher) {
        TSDEV_DBG("enumCallers: prerequisites missing (wh=%p cmd=%p)\n",
                  m_pGetWarehouse, m_pCmdDispatcher);
        return {};
    }

    // Step 1: Resolve the root item's ProgId via findExistPos (SEH-protected
    // internally). Returns 0 if not found.
    int progId = findExistPos(name, type);
    TSDEV_DBG("enumCallers: findExistPos(\"%s\", %d) = %d\n",
              name.c_str(), (int)type, progId);
    if (progId <= 0) {
        return {};  // root item not found
    }

    return enumerateCallersByProgId(type, progId);
}

std::vector<TsDevLib::CallerInfo> TsDevLib::enumerateCallersByProgId(
    ComponentType type, int progId) {

    std::vector<CallerInfo> result;

    TSDEV_DBG("enumCallersByProgId: ENTER progId=%d type=%d\n", progId, (int)type);

    if (!m_pGetWarehouse || !m_pCmdDispatcher) {
        TSDEV_DBG("enumCallersByProgId: prerequisites missing\n");
        return result;
    }
    if (progId <= 0) {
        return result;
    }

    int category = getCategory(type);

    // Step 2: Get the warehouse singleton.
    void* warehouse = nullptr;
    if (!callGetWarehouse(
            reinterpret_cast<GetWarehouseFn>(m_pGetWarehouse), 0,
            &warehouse)) {
        return result;  // SEH in GetWarehouse
    }
    if (!warehouse) {
        return result;
    }

    char* wh = reinterpret_cast<char*>(warehouse);

    // Refresh the warehouse cache before querying callers. The COM server
    // (WHServer.exe) maintains its own dependency database; refreshCache()
    // re-initializes the IWHouse interface (cmd 0x0F + cmd 0x4E) which may
    // cause the COM server to re-read its data, including newly created
    // items and their dependency relationships.
    refreshCache();

    // Step 3: Dispatch cmd 0x0F (LoadProgram) via callCmd0FDispatcher
    // (FUN_101d3a50) to load the program binary and establish a fully-loaded
    // IProgram at warehouse+0x5E.
    //
    // ROOT CAUSE (M.4b.1, confirmed via Ghidra + dynamic test 2026-08-28):
    // cmd 0x0D (FindProgram) returns a record-reference IProgram whose
    // caller/dependency tables are empty -- IProgram::Callers (cmd 0x3B,
    // vtable +0x38) returns an empty SafeArray. cmd 0x0F (LoadProgram)
    // returns a fully-loaded IProgram whose Callers returns a populated
    // SafeArray. The UI path (FUN_101a84e0) dispatches cmd 0x0F before
    // cmd 0x3B; the CLI was dispatching cmd 0x0D instead.
    //
    // cmd 0x0F must be dispatched via the specialized FUN_101d3a50 (not the
    // generic FUN_101d2630), because FUN_101d3a50 creates the SafeArray
    // payload via FUN_101d1010(ProgId) and sets warehouse+0x1E=0x2000 before
    // signaling the worker. The generic dispatcher skips this setup and
    // returns E_INVALIDARG (confirmed by dynamic test: status=0x80070057).
    //
    // +0x5E survival: FUN_101d3a50 does NOT clear warehouse+0x5E -- it only
    // reads it (to copy into the prog_writer via FUN_101c4ab0). The cleanup
    // that clears +0x5E (FUN_101c0fd0 -> FUN_101c0ca0 -> FUN_101c69b0) is the
    // caller's responsibility. We do NOT call that cleanup here, so +0x5E
    // remains valid for the subsequent cmd 0x3B dispatch.
    // See docs/RE/RE_F5_warehouse_com_interface.md Sec. 7.A/Sec. 8.
    TSDEV_DBG("enumCallers: cat=%d progId=%d wh=%p\n", category, progId, warehouse);

    if (!m_pCmd0FDispatcher || !m_pBuildTypeArray || !m_pCelProgWriterCtor) {
        TSDEV_DBG("enumCallers: cmd 0x0F prerequisites missing\n");
        return result;
    }

    int typeArray[16] = {};
    if (!callBuildTypeArray(m_pBuildTypeArray, category, typeArray)) {
        TSDEV_DBG("enumCallers: callBuildTypeArray failed\n");
        return result;
    }

    unsigned char writerBuf[0x280] = {};
    callCelProgramWriterCtor(m_pCelProgWriterCtor, writerBuf);

    // Sec. 7.1 diag (review F5b): bracket the cmd 0x0F (LoadProgram) dispatch on
    // the enumerateCallers path (previously unbracketed here).
    TSDEV_DIAG_LOG("dispatch.cmd0x0F.enter",
                   "cat=%d progId=%d when=enumerateCallers", category,
                   progId);
    if (!callCmd0FDispatcher(m_pCmd0FDispatcher, warehouse,
                             typeArray, progId, writerBuf)) {
        TSDEV_DIAG_LOG("dispatch.cmd0x0F.leave",
                       "cat=%d progId=%d when=enumerateCallers ok=0 seh=1",
                       category, progId);
        TSDEV_DBG("enumCallers: cmd 0x0F SEH!\n");
        return result;  // SEH in cmd 0x0F dispatch
    }
    TSDEV_DIAG_LOG("dispatch.cmd0x0F.leave",
                   "cat=%d progId=%d when=enumerateCallers ok=1", category,
                   progId);

    // Verify the loaded IProgram was set at warehouse+0x5e.
    void* rootRecord = *reinterpret_cast<void**>(wh + 0x5e);
    TSDEV_DBG("enumCallers: cmd 0x0F done, rootRecord=%p\n", rootRecord);
    if (!rootRecord) {
        TSDEV_DBG("enumCallers: rootRecord NULL after cmd 0x0F, aborting\n");
        return result;  // cmd 0x0F failed (worker set +0x5E to 0 on failure)
    }

    // Clear warehouse+0x26 before cmd 0x3B so the new SafeArray is
    // distinguishable from any stale SafeArray left by a previous operation
    // (e.g. cmd 0x4E from refreshCache). DYNAMIC FINDING: without this
    // clear, warehouse+0x26 retains the stale SafeArray from verifyModule's
    // refreshCache call, and cmd 0x3B appears to not change it.
    *reinterpret_cast<void**>(wh + 0x26) = nullptr;

    // Step 5: Dispatch cmd 0x3B (IProgram::Callers) via callCmdDispatcher.
    // This operates on the current record (rootRecord at warehouse+0x5e) and
    // populates the reverse-dependent SafeArray at warehouse+0x26.
    //
    // Sec. 7.1 diag (review F5b): bracket the cmd 0x3B dispatch (previously
    // unbracketed). The leave record carries the worker status at
    // [wh+0x4e] (the existing Step 6 guard reads it right after the call).
    TSDEV_DIAG_LOG("dispatch.cmd0x3B.enter",
                   "cat=%d progId=%d when=enumerateCallers", category,
                   progId);
    if (!callCmdDispatcher(m_pCmdDispatcher, warehouse, 0x3B)) {
        TSDEV_DIAG_LOG("dispatch.cmd0x3B.leave",
                       "cat=%d progId=%d when=enumerateCallers ok=0 seh=1",
                       category, progId);
        TSDEV_DBG("enumCallers: cmd 0x3B SEH!\n");
        return result;  // SEH in cmd 0x3B dispatch
    }

    // Step 6: Guard -- check warehouse+0x4e == 0 (status/error).
    int status = 0;
    if (!sehReadInt(wh + 0x4e, &status) || status != 0) {
        TSDEV_DIAG_LOG("dispatch.cmd0x3B.leave",
                       "cat=%d progId=%d when=enumerateCallers ok=0 status=%d",
                       category, progId, status);
        TSDEV_DBG("enumCallers: status=%d (non-zero or SEH)\n", status);
        return result;  // SEH or status error
    }
    TSDEV_DIAG_LOG("dispatch.cmd0x3B.leave",
                   "cat=%d progId=%d when=enumerateCallers ok=1 status=0",
                   category, progId);

    // Step 7: Read the SafeArray from warehouse+0x26.
    void* saPtr = nullptr;
    if (!sehReadPtr(wh + 0x26, &saPtr) || !saPtr) {
        TSDEV_DBG("enumCallers: saPtr=%p (NULL or SEH)\n", saPtr);
        return result;  // no SafeArray or SEH
    }
    TSDEV_DBG("enumCallers: saPtr=%p\n", saPtr);

    // Clear warehouse+0x26 immediately -- ownership of the SafeArray
    // transfers to callersCopySafeArray, which destroys it in all paths
    // (success, failure, SEH, OOM). Leaving the stale pointer would
    // create a dangling reference to freed memory.
    *reinterpret_cast<void**>(wh + 0x26) = nullptr;

    SAFEARRAY* psa = reinterpret_cast<SAFEARRAY*>(saPtr);

    // SEH-protected SafeArray access. The __try block must be in a SEPARATE
    // POD-only function (MSVC C2712: cannot use __try in functions that
    // require object unwinding -- enumerateCallers has std::vector<CallerInfo>
    // result in scope). callersCopySafeArray is a POD-only helper that
    // accesses the SafeArray, copies the raw bytes into a malloc'd buffer,
    // unaccesses, and destroys the SafeArray. The caller parses the copy
    // outside any SEH boundary.
    unsigned char* rawBuf = nullptr;
    size_t totalBytes = 0;
    if (!callersCopySafeArray(psa, &rawBuf, &totalBytes)) {
        TSDEV_DBG("enumCallers: callersCopySafeArray failed (SEH)\n");
        return result;  // SEH or inaccessible SafeArray
    }

    TSDEV_DBG("enumCallers: rawBuf=%p totalBytes=%zu\n", rawBuf, totalBytes);
    if (!rawBuf || totalBytes == 0) {
        TSDEV_DBG("enumCallers: empty SafeArray (no callers)\n");
        return result;  // empty SafeArray (no callers)
    }

    // Print first 16 bytes (or fewer) for debugging
    TSDEV_DBG("enumCallers: first bytes:");
    for (size_t i = 0; i < totalBytes && i < 16; i++) {
        TSDEV_DBG(" %02x", rawBuf[i]);
    }
    TSDEV_DBG("\n");
    if (totalBytes >= 4) {
        int countField = *(const int*)(rawBuf);
        TSDEV_DBG("enumCallers: countField(4 bytes)=%d\n", countField);
    }

    // Parse entries per Sec. 9.7. Parsing starts at byte offset 4 of the
    // accessed data. Each entry has variable stride:
    //   8 + nameLength + 0x16 (= 0x1e + nameLength).
    //
    // Entry layout:
    //   +0x00: 2 bytes -- type/category
    //   +0x02: 4 bytes -- ID (ProgId)
    //   +0x06: 2 bytes -- string length (nameLength)
    //   +0x08: nameLength bytes -- name string
    //   +0x08+nameLength: 0x16 (22) bytes -- metadata block
    //
    // This parsing runs on our local copy (no SEH risk from orlib20/COM).
    const unsigned char* base = rawBuf;
    size_t offset = 4;
    while (offset + 8 <= totalBytes) {
        // +0x00: 2 bytes type/category (unsigned short, widened to int).
        int entryCategory =
            (int)*(const unsigned short*)(base + offset + 0x00);
        // +0x02: 4 bytes ID (ProgId).
        int entryProgId = *(const int*)(base + offset + 0x02);
        // +0x06: 2 bytes string length.
        short nameLength = *(const short*)(base + offset + 0x06);

        if (nameLength < 0) {
            break;  // defensive: malformed entry
        }

        size_t entryStride = (size_t)8 + (size_t)nameLength + 0x16;
        if (offset + entryStride > totalBytes) {
            break;  // defensive: entry would exceed the buffer
        }

        // +0x08: nameLength bytes -- name string (not null-terminated in the
        // SafeArray; copy into a std::string).
        std::string entryName(
            reinterpret_cast<const char*>(base + offset + 0x08),
            (size_t)nameLength);

        CallerInfo ci;
        ci.name = entryName;
        ci.category = entryCategory;
        ci.progId = entryProgId;
        result.push_back(ci);

        offset += entryStride;
    }

    std::free(rawBuf);
    return result;
}

void TsDevLib::traverseReverseDependents(
    ComponentType rootType, int rootProgId,
    void* compilerMem,
    bool contractChanged,
    std::set<int>& visited,
    int traversalDepth) {

    int rootCategory = getCategory(rootType);
    int rootComponentType = static_cast<int>(rootType);

    // Sec. 7.1 diag: the currently silent traverse region -- enter record with
    // recursion depth (the recursive call below re-enters here).
    TSDEV_DIAG_LOG("traverse.enter",
                   "rootCat=%d rootProgId=%d depth=%d", rootCategory,
                   rootProgId, traversalDepth);

    // Fire traversal-started sentinel ONLY at depth 0.
    if (traversalDepth == 0 && m_onReverseDependentRevalidationReady) {
        m_onReverseDependentRevalidationReady(
            rootComponentType, rootProgId, rootCategory,
            0, 0, 0,  // dependent fields = 0 for sentinel
            -1,  // revalidationTriggered = -1 (sentinel)
            -1,  // revalidationResult = -1
            -1); // traversalDepth = -1
    }

    // If exports not resolved, cannot enumerate.
    if (!m_linkerRaw || !m_ord28 || !m_ord70 || !m_loadMasterRecsEx) {
        return;
    }

    // Enumerate reverse dependents.
    auto dependents = enumerateReverseDependents(rootProgId, rootCategory);

    char* compilerBase = static_cast<char*>(compilerMem);

    for (const auto& dep : dependents) {
        // Check visited-set; cycle safety is not established when contractChanged=true (M.4 blocker).
        if (visited.count(dep.progId)) {
            if (!contractChanged) {
                // Already visited AND contract did NOT change -> skip.
                if (m_onReverseDependentRevalidationReady) {
                    m_onReverseDependentRevalidationReady(
                        rootComponentType, rootProgId, rootCategory,
                        dep.category, dep.progId, dep.category,
                        0,   // revalidationTriggered = 0 (skipped)
                        -1,  // revalidationResult = -1 (not run)
                        traversalDepth);
                }
                continue;
            }
            // Contract changed -> reverify even if visited.
        }

        // Mark as visited BEFORE reverifying; this does not establish cycle termination when contractChanged=true (M.4 blocker).
        visited.insert(dep.progId);

        // Intended contract: reverify via _VerifyModule_New@20 with flag=0 (non-primary); callVerify() currently hardcodes flag=1, an escalated M.4 blocker.
        // The compiler object's +0x08/+0x0C/+0x10 stay as the root's values.
        // The dependent's (category, progId) are passed as args.
        // Sec. 7.1 diag: enter/leave around the PER-DEPENDENT _VerifyModule_New
        // dispatch call site (previously completely unlogged).
        TSDEV_DIAG_LOG("dispatch.VerifyModule_New.enter",
                       "cat=%d progId=%d role=dependent depth=%d",
                       dep.category, dep.progId, traversalDepth);
        VerifySehResult vSeh;
        bool ok = callVerify(
            reinterpret_cast<VerifyModuleFn>(m_pVerifyModule),
            m_editorHwnd, dep.category, dep.progId,
            compilerMem, &vSeh);
        TSDEV_DIAG_LOG("dispatch.VerifyModule_New.leave",
                       "cat=%d progId=%d role=dependent depth=%d ok=%d "
                       "verifyResult=%d",
                       dep.category, dep.progId, traversalDepth,
                       ok ? 1 : 0, ok ? vSeh.verifyResult : -1);

        int revalidationTriggered = 1;
        int revalidationResult = -1;
        if (!ok) {
            // SEH exception during verify -- treat as failure.
            revalidationResult = 0;
        } else {
            revalidationResult = (vSeh.verifyResult == 1) ? 1 : 0;
        }

        // AND the dependent result into compiler+0x04 (aggregate).
        // Intended contract: compiler+0x00 (root result) is not touched by flag=0; callVerify() currently passes flag=1, an escalated M.4 blocker.
        int currentAggregate = *(reinterpret_cast<int*>(compilerBase + 0x04));
        *(reinterpret_cast<int*>(compilerBase + 0x04)) =
            currentAggregate & revalidationResult;

        // Fire per-dependent hook event.
        if (m_onReverseDependentRevalidationReady) {
            m_onReverseDependentRevalidationReady(
                rootComponentType, rootProgId, rootCategory,
                dep.category, dep.progId, dep.category,
                revalidationTriggered,
                revalidationResult,
                traversalDepth);
        }

        // Recurse into the dependent (find its reverse dependents).
        // Only recurse for categories 0/1/4 (matching TSDev's gate).
        if (dep.category == 0 || dep.category == 1 || dep.category == 4) {
            ComponentType depType = ComponentType::Function;  // default
            if (dep.category == 0) depType = ComponentType::Strategy;
            else if (dep.category == 4) depType = ComponentType::Function;
            // category 1 is also Function subtype
            traverseReverseDependents(depType, dep.progId, compilerMem,
                                      contractChanged, visited,
                                      traversalDepth + 1);
        }
    }
}

bool TsDevLib::closeWarehouse() {
    // v10: _CloseWarehouseForCurrentThreadAndPath@4 was removed from orlib20.
    // With no export to call, close is a successful no-op per
    // docs/TS10_PLAN_B_compat.md Sec. 4 -- callers (post-delete flush,
    // recycle-engine gate) proceed exactly as on a successful close.
    if (!m_pCloseWarehouse) {
        TSDEV_DIAG_LOG("dispatch.CloseWarehouse.skip", "reason=no-export");
        return true;
    }
    // Sec. 7.1 diag (review F5b): bracket the CloseWarehouse crossing -- the RCA
    // (Sec. 7.3d) names closeWarehouse as a crash/hang window, and a hang here
    // previously ended the log unnamed.
    TSDEV_DIAG_LOG("dispatch.CloseWarehouse.enter", "args=(0)");
    if (!callCloseWarehouseHelper(m_pCloseWarehouse, 0)) {
        TSDEV_DIAG_LOG("dispatch.CloseWarehouse.leave", "ok=0 seh=1");
        tsdev_log_message(TsDevLogLevel::Warning,
            "tsdev: WARNING -- closeWarehouse raised SEH exception\n");
        return false;
    }
    TSDEV_DIAG_LOG("dispatch.CloseWarehouse.leave", "ok=1");
    return true;
}

bool TsDevLib::ellFileExists(ComponentType type, int progId) {
    std::string path = getEllPath(type, progId);
    DWORD attr = GetFileAttributesA(path.c_str());
    return (attr != INVALID_FILE_ATTRIBUTES);
}

bool TsDevLib::xmlFileExists(ComponentType type, int progId) {
    std::string path = getXmlPath(type, progId);
    DWORD attr = GetFileAttributesA(path.c_str());
    return (attr != INVALID_FILE_ATTRIBUTES);
}

// Pure-Win32 derivation of the v10 workarea root
// (<Documents>\TradeStation 10.0\EasyLanguage\WorkArea). Touches no orlib
// state -- safe to call where an orlib attach would be harmful (the
// recycle engine's MyWork resolver).
static std::wstring workareaDirFromDocuments() {
    PWSTR docs = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_Documents, 0, nullptr, &docs))) {
        return L"";
    }
    std::wstring w(docs);
    CoTaskMemFree(docs);
    return w + L"\\TradeStation 10.0\\EasyLanguage\\WorkArea";
}

// The MyWork dir the recycle engine's attach resolver needs, resolved
// WITHOUT calling GetWorkareaPath. That export binds the process-global
// default env (env[0] -- the same env item ops use) to WHServer at call
// time; calling it pre-ForceShutDown leaves that env corpse-bound after
// the kill, which live-proven makes every later lookup in this process
// silently "not found".
std::wstring TsDevLib::getMyWorkDirPathNoAttach() const {
    std::wstring w = workareaDirFromDocuments();
    while (!w.empty() && w.back() == L'\\') w.pop_back();
    return w;
}

// Built-in EL functions (Average/AverageFC/MACD/...) are served to the
// compiler out of <workarea>\MBIFuncs.wrk -- a second warehouse file
// WHServer merges into env[0] (the compiler's CheckStandardFunc queries
// it with selector 4). A profile that was never seeded carries a ~32KB
// empty stub and EVERY builtin then fails compile as "unknown
// identifier" (in tsdev_cli and TSDev.exe alike). orlib's own
// InstallTransferBIFuncs export performs the seed as
// CopyFile(template -> <workarea>\MBIFuncs.wrk); this replicates that
// exact mechanism with pure Win32 calls -- no env bind -- and runs
// before the first attach so our session cannot hold the file open.
// An MBIFuncs.wrk carrying the shipped built-in function records is ~19MB;
// an unpopulated stub is ~32KB. 1MB separates the two by ~600x.
static const unsigned __int64 kMinPopulatedMBIFuncsSize = 1ull << 20;

static void seedBuiltinStoreIfEmpty(const std::wstring& workareaDir) {
    if (workareaDir.empty()) return;
    // A nonexistent workarea dir is a normal state (profile not yet
    // created) -- nothing to seed into, no warning.
    if (GetFileAttributesW(workareaDir.c_str()) == INVALID_FILE_ATTRIBUTES) {
        return;
    }
    std::wstring dst = workareaDir + L"\\MBIFuncs.wrk";
    WIN32_FILE_ATTRIBUTE_DATA dstInfo;
    unsigned __int64 dstSize = 0;
    bool dstExists = GetFileAttributesExW(dst.c_str(), GetFileExInfoStandard,
                                          &dstInfo) != FALSE;
    if (dstExists) {
        dstSize = (static_cast<unsigned __int64>(dstInfo.nFileSizeHigh) << 32)
                  | dstInfo.nFileSizeLow;
        if (dstSize >= kMinPopulatedMBIFuncsSize) return;  // populated -- done
    }
    PWSTR progData = nullptr;
    if (FAILED(SHGetKnownFolderPath(FOLDERID_ProgramData, 0, nullptr,
                                    &progData))) {
        return;
    }
    std::wstring src = std::wstring(progData)
        + L"\\TradeStation Technologies\\TradeStation\\10.0\\Start\\Profiles"
          L"\\Docs\\10.0\\EasyLanguage\\WorkArea\\MBIFuncs.wrk";
    CoTaskMemFree(progData);
    WIN32_FILE_ATTRIBUTE_DATA srcInfo;
    if (!GetFileAttributesExW(src.c_str(), GetFileExInfoStandard, &srcInfo)) {
        // A confirmed stub with no template to seed from: say so, or the
        // "unknown identifier" compile failures that follow have no
        // diagnostic pointing at MBIFuncs.wrk.
        if (dstExists) {
            tsdev_log_message(TsDevLogLevel::Warning,
                "tsdev: MBIFuncs.wrk is an unpopulated stub and no profile "
                "template was found -- built-in EasyLanguage functions will "
                "not resolve at compile\n");
        }
        return;
    }
    unsigned __int64 srcSize =
        (static_cast<unsigned __int64>(srcInfo.nFileSizeHigh) << 32)
        | srcInfo.nFileSizeLow;
    if (srcSize <= dstSize) return;  // template not richer -- nothing to gain
    // Copy to a sibling temp then replace atomically: unlike
    // InstallTransferBIFuncs' DeleteFile+CopyFile this can never leave the
    // workarea with NO MBIFuncs.wrk when the destination is held open.
    std::wstring tmp = dst + L".tmpseed";
    DeleteFileW(tmp.c_str());
    if (!CopyFileW(src.c_str(), tmp.c_str(), FALSE)) {
        tsdev_log_message(TsDevLogLevel::Warning,
            "tsdev: MBIFuncs.wrk is an unpopulated stub and the template "
            "copy failed (err=%lu) -- built-in EasyLanguage functions will "
            "not resolve at compile\n", GetLastError());
        return;
    }
    if (MoveFileExW(tmp.c_str(), dst.c_str(),
                    MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH)) {
        tsdev_log_message(TsDevLogLevel::Info,
            "tsdev: seeded built-in function store MBIFuncs.wrk from the "
            "profile template (%llu bytes)\n", srcSize);
    } else {
        tsdev_log_message(TsDevLogLevel::Warning,
            "tsdev: MBIFuncs.wrk is an unpopulated stub and replacing it "
            "failed (err=%lu) -- built-in EasyLanguage functions will not "
            "resolve at compile\n", GetLastError());
        DeleteFileW(tmp.c_str());
    }
}

// Lazily resolve the v10 workarea paths on first use (ctor step 8b keeps
// the fields empty on purpose). The GetWorkareaPath export attaches ~6
// refs to WHServer's m_nLock at call time (live-measured), so this must
// only run inside an operation -- resolving at construction would attach
// before the first dispatch and poison the recycle engine's
// never-attached-site census (our own contribution must read 0).
// Returns false with the fields left empty; the empty fields are the
// unresolved signal the callers' existing guards refuse on.
bool TsDevLib::ensureWorkareaResolved() const {
    if (!m_myWorkBin.empty()) return true;
    std::wstring workarea;
    try {
        GetWorkareaPathFn waFn = reinterpret_cast<GetWorkareaPathFn>(
            m_resolver->resolveExport("GetWorkareaPath"));
        char buf[MAX_PATH * 2] = {0};
        TSDEV_DIAG_LOG("init.GetWorkareaPath.enter", "bufsize=%d",
                       static_cast<int>(sizeof(buf)));
        if (callGetWorkareaPath(waFn, buf, static_cast<int>(sizeof(buf)))
                && buf[0] != '\0') {
            int wlen = MultiByteToWideChar(CP_ACP, 0, buf, -1, nullptr, 0);
            if (wlen > 1) {
                std::wstring w(static_cast<size_t>(wlen - 1), L'\0');
                MultiByteToWideChar(CP_ACP, 0, buf, -1, &w[0], wlen - 1);
                workarea = w;
            }
        }
        TSDEV_DIAG_LOG("init.GetWorkareaPath.leave", "buf='%s'", buf);
    } catch (const OrlibResolverError&) {
        TSDEV_DIAG_LOG("init.GetWorkareaPath.leave", "ok=0 resolve");
    }
    if (workarea.empty()) {
        workarea = workareaDirFromDocuments();
    }
    if (workarea.empty()) return false;
    while (!workarea.empty() && workarea.back() == L'\\') {
        workarea.pop_back();
    }
    m_myWorkBin = toNarrow(workarea + L"\\Bin");
    m_wrkPath   = toNarrow(workarea + L"\\MWRKArea.wrk");
    return true;
}

std::string TsDevLib::getEllPath(ComponentType type, int progId) {
    if (!ensureWorkareaResolved()) return "";  // refuse on unresolved: a
                                             // root-relative "\elmodule_"
                                             // path is never valid
    char buf[512];
    std::snprintf(buf, sizeof(buf), "%s\\elmodule_%d_%d.ell",
                  m_myWorkBin.c_str(), static_cast<int>(type), progId);
    return std::string(buf);
}

std::string TsDevLib::getXmlPath(ComponentType type, int progId) {
    if (!ensureWorkareaResolved()) return "";
    char buf[512];
    std::snprintf(buf, sizeof(buf), "%s\\elmodule_%d_%d.xml",
                  m_myWorkBin.c_str(), static_cast<int>(type), progId);
    return std::string(buf);
}

const char* TsDevLib::getMyWorkBinPath() const {
    ensureWorkareaResolved();
    return m_myWorkBin.c_str();
}

const char* TsDevLib::getWrkPath() const {
    ensureWorkareaResolved();
    return m_wrkPath.c_str();
}

bool TsDevLib::deleteEntry(ComponentType type, const std::string& name,
                           bool flush, std::string* diskCleanupErrorOut) {
    int category = getCategory(type);
    int expandedWhType = static_cast<int>(type);
    if (!ensureWorkareaResolved()) {
        tsdev_log_message(TsDevLogLevel::Warning,
                          "tsdev: deleteEntry: %s\n", "workarea_unresolved");
        return false;  // without the workarea dir the .ell/.xml cleanup
                       // paths cannot be built -- refuse rather than guess
    }

    // ---- MWRKArea.wrk timestamp (before) ----
    std::string wrkPath = m_wrkPath;
    WIN32_FILE_ATTRIBUTE_DATA wrkBefore;
    BOOL wrkBeforeOk = GetFileAttributesExA(wrkPath.c_str(), GetFileExInfoStandard, &wrkBefore);
    TSDEV_DBG("tsdev: deleteEntry -- MWRKArea.wrk BEFORE: ok=%d size=%lu mtime=%lu\n",
              (int)wrkBeforeOk,
              wrkBeforeOk ? wrkBefore.nFileSizeLow : 0,
              wrkBeforeOk ? wrkBefore.ftLastWriteTime.dwLowDateTime : 0);

    // 1. FindExistPos to get progId (exported, works in our process).
    //    Routed through the SEH-protected findExistPos() wrapper (AC3):
    //    direct m_pFindExistPos calls can raise SEH and must not be bypassed.
    int progId = findExistPos(name, type);
    TSDEV_DBG("tsdev: deleteEntry -- FindExistPos(\"%s\", %d) = %d\n",
              name.c_str(), category, progId);
    if (progId <= 0) {
        return false;
    }

    // ------------------------------------------------------------------
    // 2. Call FUN_101ae660 -- the TSDev UI delete orchestrator.
    //    __fastcall: ECX=whType, EDX=progId, no stack args.
    //
    //    This function replicates the exact UI delete path:
    //      a. GetWarehouse + PrepareWhType + FUN_101d3a50 (command 0x0F)
    //         to load the program from the warehouse.
    //      b. FUN_101c26d0 to set up the program context.
    //      c. Loop through items: FUN_101c4990 (command 0x32 = get progId),
    //         FUN_101c2e90 (command 0x33 = get name), FUN_101a4f90.
    //      d. FUN_101a84e0(whType, progId, 1) -- the actual delete:
    //         - FUN_101d3a50 (command 0x0F) to load the program.
    //         - FUN_101c8110 to mark the program as deleted (flag bit 0 = 0).
    //         - FUN_101c28d0 for recursive child traversal.
    //         - For each child: FUN_101c8110 + CELProgramWriter cleanup.
    //         - CELProgramWriter cleanup on the main program.
    //      e. FUN_101c09f0(0xb) and FUN_101c09f0(0xc) for strategy types --
    //         sends command 0x4E to reset caches.
    //      f. FUN_101c2e90 + FUN_101c4990 to get current state.
    //      g. FUN_101d4ed0 -- sends command 0x17 (SAVE/COMMIT).
    //      h. CELProgramWriter final cleanup.
    //
    //    The thread-check INT3 instructions in FUN_101d3a50, FUN_101d2630,
    //    and FUN_101d4ed0 have been patched to NOPs (see constructor step 4b),
    //    so these functions can be called from our thread.
    // ------------------------------------------------------------------
    void* deleteOrchestrator = m_pDeleteOrchestrator;

    TSDEV_DBG("tsdev: deleteEntry -- calling FUN_101ae660"
              " (deleteOrchestrator=%p, whType=%d, progId=%d)\n",
              deleteOrchestrator, category, progId);

    // Sec. 7.1 diag (review F5b): bracket the delete-orchestrator crossing
    // (FUN_101ae660 internally dispatches cmd 0x0F / 0x17 etc. -- the RCA's
    // delete path; previously unbracketed).
    TSDEV_DIAG_LOG("dispatch.DeleteOrchestrator.enter",
                   "cat=%d progId=%d", category, progId);
    bool ok = callDeleteOrchestrator(deleteOrchestrator, category, progId);
    TSDEV_DIAG_LOG("dispatch.DeleteOrchestrator.leave",
                   "cat=%d progId=%d ok=%d", category, progId, ok ? 1 : 0);

    TSDEV_DBG("tsdev: deleteEntry -- FUN_101ae660 returned %s\n",
              ok ? "true" : "false (SEH exception)");

    if (!ok) {
        TSDEV_DBG("tsdev: deleteEntry -- delete orchestrator"
                  " raised SEH exception, aborting\n");
        return false;
    }

    // ---- MWRKArea.wrk timestamp (after orchestrator) ----
    WIN32_FILE_ATTRIBUTE_DATA wrkAfter;
    BOOL wrkAfterOk = GetFileAttributesExA(wrkPath.c_str(), GetFileExInfoStandard, &wrkAfter);
    TSDEV_DBG("tsdev: deleteEntry -- MWRKArea.wrk AFTER orchestrator: ok=%d size=%lu mtime=%lu\n",
              (int)wrkAfterOk,
              wrkAfterOk ? wrkAfter.nFileSizeLow : 0,
              wrkAfterOk ? wrkAfter.ftLastWriteTime.dwLowDateTime : 0);
    if (wrkBeforeOk && wrkAfterOk) {
        if (wrkAfter.ftLastWriteTime.dwLowDateTime != wrkBefore.ftLastWriteTime.dwLowDateTime ||
            wrkAfter.ftLastWriteTime.dwHighDateTime != wrkBefore.ftLastWriteTime.dwHighDateTime) {
            TSDEV_DBG("tsdev: deleteEntry -- *** MWRKArea.wrk TIMESTAMP CHANGED ***\n");
        } else {
            TSDEV_DBG("tsdev: deleteEntry -- WARNING: MWRKArea.wrk timestamp UNCHANGED\n");
        }
    }

    // ------------------------------------------------------------------
    // 3. InitGlobalLookup -> DeleteFromTree (update in-memory BST).
    //    These run AFTER the orchestrator so the warehouse save (command
    //    0x17) happens first. Both calls are SEH-protected via the
    //    existing callInitGlobalLookup and callDeleteFromTree wrappers.
    // ------------------------------------------------------------------
    void* globalLookup = nullptr;
    if (!callInitGlobalLookup(
            reinterpret_cast<InitGlobalLookupFn>(m_pInitGlobalLookup),
            &globalLookup)) {
        TSDEV_DBG("tsdev: deleteEntry -- InitGlobalLookup raised SEH exception\n");
    } else if (!globalLookup) {
        TSDEV_DBG("tsdev: deleteEntry -- InitGlobalLookup returned NULL\n");
    } else {
        TSDEV_DBG("tsdev: deleteEntry -- globalLookup=%p\n", globalLookup);

        TSDEV_DBG("tsdev: deleteEntry -- calling DeleteFromTree(%d, %d, 3)\n", category, progId);
        if (!callDeleteFromTree(m_pDeleteFromTree, globalLookup,
                                category, progId, 3)) {
            TSDEV_DBG("tsdev: deleteEntry -- DeleteFromTree raised SEH exception\n");
        } else {
            TSDEV_DBG("tsdev: deleteEntry -- DeleteFromTree done\n");
        }
    }

    // 4. CloseWarehouse (explicit flush).
    //    Skipped when flush=false (serve/batch mode) because closing the
    //    warehouse frees the IWHouse interface ([warehouse+0x5E]), which
    //    causes subsequent enumerateRecords/refreshCache calls to crash with
    //    NULL pointer dereference in orlib20's cmd 0x4E handler. In serve/batch
    //    mode, the warehouse stays open for the session lifetime and is closed
    //    once at the end by runServe/runBatch.
    if (flush) {
        TSDEV_DBG("tsdev: deleteEntry -- calling closeWarehouse()\n");
        if (!closeWarehouse()) {
            TSDEV_DBG("tsdev: deleteEntry -- closeWarehouse() failed\n");
            return false;
        }
        TSDEV_DBG("tsdev: deleteEntry -- closeWarehouse() done\n");
    } else {
        TSDEV_DBG("tsdev: deleteEntry -- skipping closeWarehouse (flush=false)\n");
    }

    // 5. Delete the .ell and .xml files from disk.
    //
    // TVS-L.12: each DeleteFileA is now classified by the SINGLE decision
    // deleteDiskCleanupErrorFailsResult(). ERROR_SUCCESS and
    // ERROR_FILE_NOT_FOUND are benign (artifact gone / already absent --
    // idempotent). Any OTHER nonzero error (e.g. ERROR_ACCESS_DENIED: the
    // artifact is present but could not be removed) is a REAL cleanup failure:
    // the orchestrator has ALREADY removed the warehouse entry, but a stale
    // .ell/.xml is left on disk. In that case deleteEntry now returns false
    // (instead of unconditionally returning true) so the caller does not treat
    // a stale-artifact state as success. The residual path + Windows error are
    // surfaced via `diskCleanupErrorOut` (when provided) and via the existing
    // stderr WARNING (the "logged message" already carries path + error).
    char ellPath[512];
    char xmlPath[512];
    std::snprintf(ellPath, sizeof(ellPath), "%s\\elmodule_%d_%d.ell",
                  m_myWorkBin.c_str(), expandedWhType, progId);
    std::snprintf(xmlPath, sizeof(xmlPath), "%s\\elmodule_%d_%d.xml",
                  m_myWorkBin.c_str(), expandedWhType, progId);
    TSDEV_DBG("tsdev: deleteEntry -- deleting %s and %s\n", ellPath, xmlPath);

    bool cleanupFailed = false;
    if (diskCleanupErrorOut != nullptr) diskCleanupErrorOut->clear();

    if (!DeleteFileA(ellPath)) {
        DWORD err = GetLastError();
        if (tsdev::deleteDiskCleanupErrorFailsResult(
                err, tsdev::DeleteDiskArtifactKind::Ell)) {
            // Real removal failure (e.g. ERROR_ACCESS_DENIED): the artifact is
            // present but could not be removed. Surface it as a WARNING (the
            // "logged message" carries path + Windows error) and record it for
            // the caller's Result/CliResult message via diskCleanupErrorOut.
            cleanupFailed = true;
            tsdev_log_message(TsDevLogLevel::Warning,
                "tsdev: WARNING -- failed to delete %s (error=%lu)\n",
                ellPath, err);
            if (diskCleanupErrorOut != nullptr) {
                if (!diskCleanupErrorOut->empty()) *diskCleanupErrorOut += "; ";
                *diskCleanupErrorOut += std::string("failed to delete ")
                    + ellPath + " (Windows error=" + std::to_string(err) + ")";
            }
        }
        // else: the decision classified this as benign (ERROR_FILE_NOT_FOUND --
        // artifact already absent, idempotent). No WARNING, no failure. This
        // preserves the ONE case today's code already handled correctly.
    }
    if (!DeleteFileA(xmlPath)) {
        DWORD err = GetLastError();
        if (tsdev::deleteDiskCleanupErrorFailsResult(
                err, tsdev::DeleteDiskArtifactKind::Xml)) {
            cleanupFailed = true;
            tsdev_log_message(TsDevLogLevel::Warning,
                "tsdev: WARNING -- failed to delete %s (error=%lu)\n",
                xmlPath, err);
            if (diskCleanupErrorOut != nullptr) {
                if (!diskCleanupErrorOut->empty()) *diskCleanupErrorOut += "; ";
                *diskCleanupErrorOut += std::string("failed to delete ")
                    + xmlPath + " (Windows error=" + std::to_string(err) + ")";
            }
        }
    }

    if (cleanupFailed) {
        TSDEV_DBG("tsdev: deleteEntry -- disk cleanup failed, returning false\n");
        return false;
    }

    // ------------------------------------------------------------------
    // 6. M.3: Post-delete 0x40A library-change notification (TSDev parity).
    //    TSDev's FUN_10159ae0 sends 0x40A after a successful delete, GATED
    //    on category != 4 (read-only Function (category 4) deletes do NOT
    //    send 0x40A; editable user-created Function (category 1) deletes DO
    //    send 0x40A -- see docs/RE/RE_M3_0x40A_NOTIFICATION.md Sec. 2.4). The hook
    //    fires
    //    immediately BEFORE the actual 0x40A post, capturing the
    //    (msg, wParam, lParam) tuple plus the affected componentType and
    //    progId so a test can assert the TSDev-parity packing. If
    //    Ordinal_57 failed to resolve (m_pNotifyLibChanged == nullptr),
    //    the notification is silently skipped (R-M.3.3 error semantics),
    //    but the hook still fires (it captures the intent to send).
    //
    //    NOTE: this deleteEntry() implementation calls FUN_101ae660 (the
    //    TSDev UI delete orchestrator), NOT FUN_10159dd0 / FUN_10159ae0
    //    (the orlib20 delete export that internally sends 0x40A). The
    //    orchestrator path does NOT emit 0x40A on its own, so an explicit
    //    send is required here for TSDev parity. This is NOT a duplicate
    //    send -- no orlib20 function called below emits 0x40A.
    // ------------------------------------------------------------------
    if (category != 4) {  // Read-only Function (cat 4) deletes do NOT send 0x40A; editable Function (cat 1) does
        unsigned short categoryWord = static_cast<unsigned short>(category);
        unsigned short progIdWord = static_cast<unsigned short>(progId & 0xFFFF);
        LPARAM lParam = (static_cast<LPARAM>(categoryWord) << 16) | progIdWord;
        if (m_onNotifyReady) {
            m_onNotifyReady(0x40A, 0, lParam, static_cast<int>(type), progId);
        }
        if (m_pNotifyLibChanged) {
            // SEH-protected (orlib20 boundary). Fire-and-forget: a
            // notification exception is ignored and must not fail the
            // delete operation (R-M.3.3 error semantics).
            // Sec. 7.1 diag (review F5b): bracket the 0x40A notification send
            // (delete path). callNotifyLibChanged returns whether the call
            // completed without SEH -- log that as the leave status.
            TSDEV_DIAG_LOG("dispatch.NotifyLibChanged.enter",
                           "cat=%d progId=%d when=delete", categoryWord,
                           progIdWord);
            bool notified = callNotifyLibChanged(
                reinterpret_cast<NotifyLibChangedFn>(m_pNotifyLibChanged),
                categoryWord, progIdWord);
            TSDEV_DIAG_LOG("dispatch.NotifyLibChanged.leave",
                           "cat=%d progId=%d when=delete ok=%d", categoryWord,
                           progIdWord, notified ? 1 : 0);
        }
    }

    TSDEV_DBG("tsdev: deleteEntry -- returning true\n");
    return true;
}

// ============================================================================
// modifyEntry -- replace an existing component's source and recompile/re-verify.
// Composes the existing INSERT primitives (findExistPos, saveSource,
// verifyModule). No new orlib20 calls or RVAs.
// ============================================================================
Result TsDevLib::modifyEntry(ComponentType type, const std::string& name,
                             const std::string& newSource) {
    // TVS-L.10: the g_lastCreated reset that lived here is gone with the
    // global itself. modifyEntry operates on an EXISTING entry (no
    // createEntry), so it must never trigger create-path cleanup. It calls
    // verifyModule with outStage=nullptr, so no stage is recorded and the
    // create-path cleanup owner (doInsert) is never involved.
    // Failure persistence is stage-dependent (Ghidra evidence in
    // docs/RE/RE_VERIFYMODULE_FINALIZATION_TRUNCATION.md and
    // docs/RE/RE_L8_STALE_WRITE_FAULT_A.md), not a universal ELL guarantee:
    // compile failure before finalization/write, and finalization failure when
    // FUN_10011230 returns false, can leave a pre-existing .ell unchanged
    // because MDVault::SaveModule is skipped. SymWriter::Save may still rewrite
    // .xml on the latter path.
    // Fault A is different: post-compile code generation/finalization succeeds,
    // MDVault::SaveModule attempts the .ell write, the OS write fails, and
    // ELMDCore suppresses that failure. XML and warehouse source may change
    // while the stale .ell remains. The current post-verify persistence-
    // integrity validator in tsdev_cli detects and reports that condition.
    // It is detect-and-fail only; no rollback, retry, or restore is attempted.
    // 0. Encoding-boundary validation (src/source_codec.h) BEFORE any
    //    warehouse interaction: invalid input is invalid regardless of
    //    whether the item exists, and the existing entry's stored source
    //    must never be replaced by a source that cannot survive the save
    //    path. The CLI validates earlier still (in doModify, before the
    //    pre-op snapshot), so this exact path is defense-in-depth for
    //    direct library consumers; the message is the codec's user-facing
    //    text so a direct consumer gets the actionable detail rather than
    //    a bare "saveSource failed".
    const SourceValidation validation = validateSourceBytes(newSource);
    if (!validation.valid()) {
        return Result{false, validation.message, 0};
    }

    // 1. Look up the existing component by name + type.
    int progId = findExistPos(name, type);
    TSDEV_DBG("tsdev: modifyEntry -- findExistPos(\"%s\", %d) = %d\n",
              name.c_str(), getCategory(type), progId);
    if (progId <= 0) {
        return Result{false, "component not found", 0};
    }

    // 2. Replace the source in the existing entry (ProgId does NOT change).
    // M.2: pass isVerified=true -- modify operates on a previously-verified
    // item, so flags bit 4 (is_verified) must be set per TSDev FUN_00452290.
    bool saved = saveSource(type, progId, newSource, true);
    TSDEV_DBG("tsdev: modifyEntry -- saveSource = %s\n",
              saved ? "true" : "false");
    if (!saved) {
        return Result{false, "saveSource failed", progId};
    }

    // 3. Recompile + reverify + persist .ell via the existing flow.
    std::string errors = verifyModule(type, progId);
    if (!errors.empty()) {
        // Compilation failed -- fail loudly with the error string.
        TSDEV_DBG("tsdev: modifyEntry -- verifyModule errors:\n%s\n",
                  errors.c_str());
        return Result{false, errors, progId};
    }

    // 4. Success -- component modified, recompiled, and persisted.
    TSDEV_DBG("tsdev: modifyEntry -- success (progId=%d)\n", progId);
    return Result{true, "", progId};
}

// ============================================================================
// Helpers
// ============================================================================

HWND TsDevLib::createHiddenEditControl() {
    // A message-only parent keeps the EDIT off the desktop; the EDIT itself
    // is a child and not WS_VISIBLE.
    HWND hParent = CreateWindowW(L"STATIC", L"", WS_POPUP,
                                 0, 0, 100, 100, HWND_MESSAGE,
                                 nullptr, nullptr, nullptr);
    HWND hEdit = CreateWindowW(L"EDIT", L"",
                               WS_CHILD | ES_MULTILINE | ES_AUTOVSCROLL,
                               0, 0, 100, 100, hParent,
                               nullptr, nullptr, nullptr);
    if (!hEdit) {
        // Retry without a parent (matches the probe's fallback).
        hEdit = CreateWindowW(L"EDIT", L"",
                              ES_MULTILINE | ES_AUTOVSCROLL,
                              0, 0, 100, 100, nullptr,
                              nullptr, nullptr, nullptr);
    }
    // Store the parent so the destructor can destroy it AFTER the EDIT
    // child. If the fallback created an orphan EDIT (no parent), hParent
    // may still be a valid window -- keep it so it gets cleaned up.
    m_editorParent = hParent;
    return hEdit;
}

bool TsDevLib::setSourceText(HWND hwnd, const std::string& source) {
    // Strict UTF-8 boundary (src/source_codec.h): orlib20 re-encodes the
    // EDIT text to UTF-8 on save, and strict UTF-8 -> UTF-16 -> UTF-8 is
    // byte-exact, so decoding strictly here preserves the user's bytes
    // exactly. The former CP_ACP conversion double-encoded every non-ASCII
    // sequence. The EDIT control stores text verbatim for every content
    // class probed (CRLF, lone LF/CR, control chars, 65k+ chars).
    std::wstring wide;
    if (!utf8ToWideStrict(source, wide)) {
        return false;
    }
    SetWindowTextW(hwnd, wide.c_str());
    return true;
}

void TsDevLib::applyThreadCheckPatches() {
    // Delegates to the resolver's applyPatch for each thread-check site.
    // The resolver handles: resolvePatchSite -> validatePatchSite (throw
    // on mismatch) -> idempotency check -> VirtualProtect -> memcpy -> restore.
    // OrlibResolverError propagates to the constructor (AC6 diagnostics).
    //
    // For each site we FIRST resolve the patch-site descriptor (which scans
    // the ORIGINAL 0xCC byte) to cache the RVA and save the original byte,
    // THEN applyPatch overwrites it with 0x90. The destructor writes the
    // saved original bytes back so a second TsDevLib instance can re-scan.
    PatchSiteDescriptor tc1 = m_resolver->resolveThreadCheck1();
    m_threadCheckRvas[0] = tc1.patchRva;
    m_threadCheckOriginalBytes[0] = *reinterpret_cast<const unsigned char*>(
        m_resolver->baseAddress() + m_threadCheckRvas[0]);
    m_resolver->applyPatch("FUN_101d3a50_thread_check_INT3");
    m_patchesApplied = true;
    // Cache FUN_101d3a50's entry point (base + sigMatchRva) for use by
    // refreshCache(). sigMatchRva is the containing function entry RVA.
    m_pCmd0FDispatcher = reinterpret_cast<void*>(
        m_resolver->baseAddress() + tc1.sigMatchRva);

    PatchSiteDescriptor tc2 = m_resolver->resolveThreadCheck2();
    m_threadCheckRvas[1] = tc2.patchRva;
    m_threadCheckOriginalBytes[1] = *reinterpret_cast<const unsigned char*>(
        m_resolver->baseAddress() + m_threadCheckRvas[1]);
    m_resolver->applyPatch("FUN_101d2630_thread_check_INT3");
    m_patchesApplied = true;
    // Cache FUN_101d2630's entry point (base + sigMatchRva) for use by
    // refreshCache(). sigMatchRva is the containing function entry RVA.
    m_pCmdDispatcher = reinterpret_cast<void*>(
        m_resolver->baseAddress() + tc2.sigMatchRva);

    PatchSiteDescriptor tc3 = m_resolver->resolveThreadCheck3();
    m_threadCheckRvas[2] = tc3.patchRva;
    m_threadCheckOriginalBytes[2] = *reinterpret_cast<const unsigned char*>(
        m_resolver->baseAddress() + m_threadCheckRvas[2]);
    m_resolver->applyPatch("FUN_101d4ed0_thread_check_INT3");
    m_patchesApplied = true;

    // Thread-check 4: command 0x11 (source-text load, reached from
    // _LoadTextFileEX@16). No dedicated resolveThreadCheck4() convenience
    // method exists yet, so resolve the patch site directly via the public
    // resolvePatchSite() API (same underlying mechanism as the wrappers above).
    PatchSiteDescriptor tc4 = m_resolver->resolvePatchSite("FUN_101d3f00_thread_check_INT3");
    m_threadCheckRvas[3] = tc4.patchRva;
    m_threadCheckOriginalBytes[3] = *reinterpret_cast<const unsigned char*>(
        m_resolver->baseAddress() + m_threadCheckRvas[3]);
    m_resolver->applyPatch("FUN_101d3f00_thread_check_INT3");
    m_patchesApplied = true;

    // Thread-check 5: command 0x08 (type select, used by _LoadMasterRecsEX@16).
    PatchSiteDescriptor tc5 = m_resolver->resolvePatchSite("FUN_101d3d30_thread_check_INT3");
    m_threadCheckRvas[4] = tc5.patchRva;
    m_threadCheckOriginalBytes[4] = *reinterpret_cast<const unsigned char*>(
        m_resolver->baseAddress() + m_threadCheckRvas[4]);
    m_resolver->applyPatch("FUN_101d3d30_thread_check_INT3");
    m_patchesApplied = true;

    // Thread-check 6: command 0x09 (item retrieval, conditionally used by
    // _LoadMasterRecsEX@16 in headless/local mode). Applied defensively.
    PatchSiteDescriptor tc6 = m_resolver->resolvePatchSite("FUN_101d46c0_thread_check_INT3");
    m_threadCheckRvas[5] = tc6.patchRva;
    m_threadCheckOriginalBytes[5] = *reinterpret_cast<const unsigned char*>(
        m_resolver->baseAddress() + m_threadCheckRvas[5]);
    m_resolver->applyPatch("FUN_101d46c0_thread_check_INT3");
    m_patchesApplied = true;

    // Thread-check 7: command 0x07 (count by types, used by _LoadMasterRecsEX@16
    // when filterMode != 0). enumerateRecords uses filterMode=1 to include all
    // records without the filterMode=0 flag filter that excludes newly created
    // entries.
    PatchSiteDescriptor tc7 = m_resolver->resolvePatchSite("FUN_101d3e90_thread_check_INT3");
    m_threadCheckRvas[6] = tc7.patchRva;
    m_threadCheckOriginalBytes[6] = *reinterpret_cast<const unsigned char*>(
        m_resolver->baseAddress() + m_threadCheckRvas[6]);
    m_resolver->applyPatch("FUN_101d3e90_thread_check_INT3");
    m_patchesApplied = true;

    // Thread-check 8: command 0x0D (COM interface get, used by refreshCache
    // to obtain the correct [warehouse+0x5E] interface that sees newly
    // created records). The UI flow (FUN_101ae660 -> FUN_101c50b0) uses
    // cmd 0x0D to get this interface; cmd 0x0F gets a different (stale)
    // interface that does not reflect in-session creates.
    PatchSiteDescriptor tc8 = m_resolver->resolvePatchSite("FUN_101d2990_thread_check_INT3");
    m_threadCheckRvas[7] = tc8.patchRva;
    m_threadCheckOriginalBytes[7] = *reinterpret_cast<const unsigned char*>(
        m_resolver->baseAddress() + m_threadCheckRvas[7]);
    m_resolver->applyPatch("FUN_101d2990_thread_check_INT3");
    m_patchesApplied = true;
    // Cache FUN_101d2990's entry point for use by refreshCache().
    m_pCmd0DDispatcher = reinterpret_cast<void*>(
        m_resolver->baseAddress() + tc8.sigMatchRva);

    // Thread-check 9: command 0x0D local-search-fallback dispatcher
    // (FUN_101d45c0) -- reached via FUN_101e8620's BST-miss fallback in
    // local mode. Both it and FUN_101d2990 (thread-check 8) dispatch cmd
    // 0x0D but through different code paths. The INT3 is at offset 84.
    PatchSiteDescriptor tc9 = m_resolver->resolvePatchSite("FUN_101d45c0_thread_check_INT3");
    m_threadCheckRvas[8] = tc9.patchRva;
    m_threadCheckOriginalBytes[8] = *reinterpret_cast<const unsigned char*>(
        m_resolver->baseAddress() + m_threadCheckRvas[8]);
    m_resolver->applyPatch("FUN_101d45c0_thread_check_INT3");
    m_patchesApplied = true;

    // Thread-check 10: command 0x10 BST search non-server mode dispatcher
    // (FUN_101d48c0), called by FUN_101d37d0 (bst_search_wrapper) in
    // non-server mode at 0x101d380a. The signature anchors mid-function on
    // the INT3 site itself (the pattern matches at 0x1D4A45, the 74 01 JZ
    // before the INT3); the patch offset is 2 from the match.
    PatchSiteDescriptor tc10 = m_resolver->resolvePatchSite("FUN_101d48c0_thread_check_INT3");
    m_threadCheckRvas[9] = tc10.patchRva;
    m_threadCheckOriginalBytes[9] = *reinterpret_cast<const unsigned char*>(
        m_resolver->baseAddress() + m_threadCheckRvas[9]);
    m_resolver->applyPatch("FUN_101d48c0_thread_check_INT3");
    m_patchesApplied = true;

    // Thread-check 11: verbatim name getter (FUN_101c8380) thread-check INT3.
    // The INT3 fires when FUN_101d2990 returns 0 (failed to get ProgId).
    // Required for the direct FUN_101d37d0 + FUN_101c8380 call path used by
    // enumerateRecords()'s name-index lookup. The INT3 is at match+4
    // (the pattern anchors on the 85 C9 75 04 sequence at 0x1C83E9).
    PatchSiteDescriptor tc11 = m_resolver->resolvePatchSite("FUN_101c8380_thread_check_INT3");
    m_threadCheckRvas[10] = tc11.patchRva;
    m_threadCheckOriginalBytes[10] = *reinterpret_cast<const unsigned char*>(
        m_resolver->baseAddress() + m_threadCheckRvas[10]);
    m_resolver->applyPatch("FUN_101c8380_thread_check_INT3");
    m_patchesApplied = true;

    // Thread-check 12 (v10): command 0x0D dispatcher FUN_101d2a50, called
    // directly by _GetMasterRecByType@16 at 0x101a63dc. The INT3 is at
    // offset 112 (0x70).
    PatchSiteDescriptor tc12 = m_resolver->resolvePatchSite("FUN_101d2a50_thread_check_INT3");
    m_threadCheckRvas[11] = tc12.patchRva;
    m_threadCheckOriginalBytes[11] = *reinterpret_cast<const unsigned char*>(
        m_resolver->baseAddress() + m_threadCheckRvas[11]);
    m_resolver->applyPatch("FUN_101d2a50_thread_check_INT3");
    m_patchesApplied = true;

    // Thread-check 13 (v10): command 0x0D server-mode dispatcher
    // FUN_101d34a0 (~51 callers incl. GetDependencies at 0x153b95 and
    // find_item_get_name's server branch at 0x1aa77b). The INT3 is at
    // offset 118 (0x76).
    PatchSiteDescriptor tc13 = m_resolver->resolvePatchSite("FUN_101d34a0_thread_check_INT3");
    m_threadCheckRvas[12] = tc13.patchRva;
    m_threadCheckOriginalBytes[12] = *reinterpret_cast<const unsigned char*>(
        m_resolver->baseAddress() + m_threadCheckRvas[12]);
    m_resolver->applyPatch("FUN_101d34a0_thread_check_INT3");
    m_patchesApplied = true;

    // Thread-check 14 (v10): command 0x0D general-record-query dispatcher
    // FUN_101d3820 (11 callers incl. _CreateEntryEX@24 at 0x159cbb and
    // _GetMasterRecByName@12 at 0x1a659b). The INT3 is at offset 51 (0x33).
    PatchSiteDescriptor tc14 = m_resolver->resolvePatchSite("FUN_101d3820_thread_check_INT3");
    m_threadCheckRvas[13] = tc14.patchRva;
    m_threadCheckOriginalBytes[13] = *reinterpret_cast<const unsigned char*>(
        m_resolver->baseAddress() + m_threadCheckRvas[13]);
    m_resolver->applyPatch("FUN_101d3820_thread_check_INT3");
    m_patchesApplied = true;

    // Thread-check 15 (v10): command 0x19 dispatcher FUN_101d33b0, called
    // by _CreateEntryEX@24 at 0x159bb9 (insert path). The INT3 is at
    // offset 34 (0x22).
    PatchSiteDescriptor tc15 = m_resolver->resolvePatchSite("FUN_101d33b0_thread_check_INT3");
    m_threadCheckRvas[14] = tc15.patchRva;
    m_threadCheckOriginalBytes[14] = *reinterpret_cast<const unsigned char*>(
        m_resolver->baseAddress() + m_threadCheckRvas[14]);
    m_resolver->applyPatch("FUN_101d33b0_thread_check_INT3");
    m_patchesApplied = true;

    // Thread-check 16 (v10): second command 0x10 dispatcher FUN_101d3c00
    // (caller at 0x1aae0b in the FindExistPos-adjacent warehouse search
    // path). The INT3 is at offset 184 (0xB8).
    PatchSiteDescriptor tc16 = m_resolver->resolvePatchSite("FUN_101d3c00_thread_check_INT3");
    m_threadCheckRvas[15] = tc16.patchRva;
    m_threadCheckOriginalBytes[15] = *reinterpret_cast<const unsigned char*>(
        m_resolver->baseAddress() + m_threadCheckRvas[15]);
    m_resolver->applyPatch("FUN_101d3c00_thread_check_INT3");
    m_patchesApplied = true;
}

// --- readErrorsFromArray (moved from anonymous namespace, TVS-B.5) --------
// Reads error text directly from orlib20.dll's global error array.
// Must be called AFTER VerifyModule_New returns and BEFORE EndCompilingProcess.
// The 3 data-global RVAs are resolved at construction time by the resolver
// and stored as member variables. The base address comes from the resolver.
std::string TsDevLib::readErrorsFromArray(const std::string* source) {
    uintptr_t base = m_resolver->baseAddress();

    // Read error count
    uint32_t count = *reinterpret_cast<uint32_t*>(base + m_errCountRva);
    if (count == 0 || count > 1000) return "";  // sanity bound

    // Read error array pointer
    uint8_t* array = *reinterpret_cast<uint8_t**>(base + m_errArrayPtrRva);
    if (array == nullptr) return "";

    std::string result;
    for (uint32_t i = 0; i < count; i++) {
        uint8_t* record = array + static_cast<size_t>(i) * kErrRecordStride;
        const char* text = reinterpret_cast<const char*>(record + kErrTextOffset);
        // Compute line/column from character offset (if source available)
        int charOffset = *reinterpret_cast<int*>(record + kErrCharOffset);
        std::string location;
        if (source != nullptr && charOffset > 0 &&
            static_cast<size_t>(charOffset) <= source->length()) {
            int line = 1;
            int lineStart = 0;
            for (int j = 0; j < charOffset && j < static_cast<int>(source->length()); j++) {
                if ((*source)[j] == '\n') {
                    line++;
                    lineStart = j + 1;
                }
            }
            int col = charOffset - lineStart + 1;
            location = "Line " + std::to_string(line) + ", Col " + std::to_string(col) + ": ";
        }
        if (text[0] != '\0') {
            if (!result.empty()) result += "\n";
            result += location + text;
        } else {
            // Fallback: load from string table via LoadStringA
            short resId = *reinterpret_cast<short*>(record + kErrResIdOffset);
            if (resId != 0) {
                HINSTANCE hInst = *reinterpret_cast<HINSTANCE*>(base + m_errHinstRva);
                char buf[1024];
                int len = LoadStringA(hInst, resId, buf, sizeof(buf));
                if (len > 0) {
                    if (!result.empty()) result += "\n";
                    result += location + buf;
                }
            }
        }
    }
    return result;
}

} // namespace tsdev
