// test_delete_diag.cpp -- deterministic DELETE diagnostic test harness
//
// Verifies the DELETE flow end-to-end with post-run checks:
//   SETUP: Ensure test component (zzz_cli_delete_test, Strategy) exists;
//          INSERT it (createEntry + saveSource + verifyModule) if absent.
//   RUN:   Capture MWRKArea.wrk state, deleteEntry, destroy TsDevLib
//          (OrlibExit persists the deletion).
//   VERIFY:
//          - MWRKArea.wrk timestamp or size changed.
//          - Fresh FindExistPos returns <= 0 (entry gone).
//          - No .ell file remains on disk.
//   POST:  Check for WerFault/crash processes.
//   EXIT:  0 only if ALL checks pass; nonzero on any failure.
//
// Runs on a 64 MB-stack worker thread (the EasyLanguage compiler and the
// thread-affine hidden EDIT control require it), matching the pattern of
// test_insert.cpp and test_delete.cpp. An SEH wrapper around the worker
// thread body catches any unhandled structured exception (e.g., from the
// inline-asm calls inside deleteEntry) and converts it to a nonzero exit
// code instead of crashing the process.

#include "tsdev_lib.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <windows.h>
#include <tlhelp32.h>

using namespace tsdev;

namespace {

// ---------------------------------------------------------------------------
// Test fixture constants
// ---------------------------------------------------------------------------

const char* kTestName = "zzz_cli_delete_test";

// Minimal valid EasyLanguage strategy source. The brace text is arbitrary
// fixture source content only, not a metadata convention or lookup mechanism;
// the item name and warehouse metadata come from the test/API inputs. The body
// issues a simple market buy order.
const char* kTestSource =
    "{ zzz_cli_delete_test }\r\n"
    "Buy (\"EnterLong\") next bar at Market;\r\n";

// ---------------------------------------------------------------------------
// Process scanning
// ---------------------------------------------------------------------------

// Scan running processes for the given names. Reports findings to stderr.
// If excludeSelf is true, skips the current process.
// Returns the number of matching processes found (0 = none), or -1 on error.
int scanProcesses(const char* when, const char* const* names, int nameCount,
                  bool excludeSelf) {
    std::fprintf(stderr, "=== Process scan [%s] ===\n", when);
    HANDLE snap = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
    if (snap == INVALID_HANDLE_VALUE) {
        std::fprintf(stderr, "  CreateToolhelp32Snapshot failed (err=%lu)\n",
                     GetLastError());
        return -1;
    }
    PROCESSENTRY32 pe;
    pe.dwSize = sizeof(pe);
    DWORD selfPid = GetCurrentProcessId();
    int found = 0;
    if (Process32First(snap, &pe)) {
        do {
            if (excludeSelf && pe.th32ProcessID == selfPid)
                continue;
            for (int i = 0; i < nameCount; i++) {
                if (_stricmp(pe.szExeFile, names[i]) == 0) {
                    std::fprintf(stderr, "  FOUND %-22s PID=%lu\n",
                                 names[i], pe.th32ProcessID);
                    ++found;
                    break;
                }
            }
        } while (Process32Next(snap, &pe));
    }
    CloseHandle(snap);
    if (found == 0) {
        std::fprintf(stderr, "  (none of the target processes found)\n");
    }
    return found;
}

// Post-run: check for WerFault and stale test processes.
// Returns true if no crash/stale processes found.
bool postRunCrashCheck() {
    const char* names[] = {
        "WerFault.exe",
        "test_delete_diag.exe"  // stale instances of ourselves
    };
    int found = scanProcesses("post-run", names, 2, true);
    if (found > 0) {
        std::fprintf(stderr,
                     "  FAIL: Crash or stale processes detected after run!\n");
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// File helpers
// ---------------------------------------------------------------------------

bool getFileState(const char* path, WIN32_FILE_ATTRIBUTE_DATA* data) {
    return GetFileAttributesExA(path, GetFileExInfoStandard, data) != 0;
}

bool fileExists(const char* path) {
    return GetFileAttributesA(path) != INVALID_FILE_ATTRIBUTES;
}

bool cleanFile(const std::string& path) {
    if (!fileExists(path.c_str())) return true;
    return DeleteFileA(path.c_str()) != 0;
}

// Print a failure banner and return the given code.
int fail(const char* msg, int code) {
    std::fprintf(stderr, "\n[FAIL] %s (code=%d)\n", msg, code);
    return code;
}

// ---------------------------------------------------------------------------
// Test state (shared between main and the worker thread)
// ---------------------------------------------------------------------------

struct TestState {
    int exitCode = 0;
    bool childMode = false;  // self-spawned `verify` child
};

// Fold a wide string to narrow for process args: ASCII preserved,
// non-ASCII becomes '?' (never silently truncates wchar_t->char).
std::string narrowFoldW(const std::wstring& w) {
    std::string out;
    out.reserve(w.size());
    for (wchar_t wc : w)
        out.push_back(wc <= 0x7F ? static_cast<char>(wc) : '?');
    return out;
}

// Spawn `<this exe> verify` and wait for it. Returns the child's exit
// code, or -1 on spawn failure.
int spawnVerifyChild() {
    wchar_t exePath[MAX_PATH] = {0};
    GetModuleFileNameW(nullptr, exePath, MAX_PATH);
    std::string cmd = "\"" + narrowFoldW(exePath) + "\" verify";
    STARTUPINFOA si; memset(&si, 0, sizeof(si)); si.cb = sizeof(si);
    PROCESS_INFORMATION pi; memset(&pi, 0, sizeof(pi));
    std::fflush(stdout);
    if (!CreateProcessA(nullptr, const_cast<char*>(cmd.c_str()),
                        nullptr, nullptr, TRUE, 0, nullptr, nullptr,
                        &si, &pi))
        return -1;
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD rc = 1;
    GetExitCodeProcess(pi.hProcess, &rc);
    CloseHandle(pi.hProcess);
    CloseHandle(pi.hThread);
    return static_cast<int>(rc);
}

// ---------------------------------------------------------------------------
// Main test logic (runs on a 64 MB-stack worker thread)
//
// TsDevLib is constructed AND destructed inside this thread so the
// thread-affine hidden EDIT control lives and dies on the same thread.
// ---------------------------------------------------------------------------
DWORD WINAPI runTest(LPVOID param) {
    TestState* st = static_cast<TestState*>(param);
    int& ec = st->exitCode;

    // ================================================================
    // PHASE 1: Construct TsDevLib
    // ================================================================
    std::fprintf(stdout, "\n--- Phase 1: Construct TsDevLib ---\n");
    TsDevLib* lib = nullptr;
    try {
        lib = new TsDevLib();
    } catch (const std::exception& e) {
        ec = fail(e.what(), 10);
        return 0;
    }
    std::fprintf(stdout, "    TsDevLib constructed OK\n");

    // Capture the MWRKArea.wrk path from the discovered install root into a
    // local std::string. This must be done BEFORE `lib` is destroyed (Phase 5),
    // since the path is needed again in Phase 6 (after the first TsDevLib
    // instance is deleted and before the fresh one is constructed).
    std::string wrkPath = lib->getWrkPath();

    // ================================================================
    // PHASE 2: Ensure test component exists (INSERT if needed)
    // ================================================================
    std::fprintf(stdout, "\n--- Phase 2: Ensure component exists ---\n");
    int progId = lib->findExistPos(kTestName, ComponentType::Strategy);
    std::fprintf(stdout, "    findExistPos(\"%s\") = %d\n", kTestName, progId);

    if (progId <= 0) {
        std::fprintf(stdout, "    Component not found -- inserting...\n");

        // createEntry
        int errCode = 0;
        progId = lib->createEntry(ComponentType::Strategy, kTestName, errCode);
        std::fprintf(stdout, "    createEntry = %d, errCode = 0x%X\n",
                     progId, errCode);
        if (progId <= 0) {
            ec = fail("createEntry returned ProgId <= 0", 20);
            delete lib;
            return 0;
        }

        // saveSource
        bool saved = lib->saveSource(ComponentType::Strategy, progId,
                                     kTestSource);
        std::fprintf(stdout, "    saveSource = %s\n",
                     saved ? "true" : "false");
        if (!saved) {
            ec = fail("saveSource returned false", 30);
            delete lib;
            return 0;
        }

        // verifyModule (compile + persist .ell)
        std::string errors = lib->verifyModule(
            ComponentType::Strategy, progId);
        if (!errors.empty()) {
            std::fprintf(stderr, "    verifyModule errors:\n%s\n",
                         errors.c_str());
            ec = fail("verifyModule returned compilation errors", 40);
            delete lib;
            return 0;
        }
        std::fprintf(stdout, "    verifyModule: no errors (compilation OK)\n");

        // Re-check FindExistPos to confirm insertion persisted
        int recheck = lib->findExistPos(kTestName, ComponentType::Strategy);
        std::fprintf(stdout, "    post-insert findExistPos = %d\n", recheck);
        if (recheck <= 0) {
            ec = fail("component not found after insert", 45);
            delete lib;
            return 0;
        }
        progId = recheck;
    } else {
        std::fprintf(stdout, "    Component already exists (ProgId=%d)\n",
                     progId);
    }

    // ================================================================
    // PHASE 3: Capture pre-delete state
    // ================================================================
    std::fprintf(stdout, "\n--- Phase 3: Capture pre-delete state ---\n");

    // MWRKArea.wrk before
    WIN32_FILE_ATTRIBUTE_DATA wrkBefore;
    bool wrkBeforeOk = getFileState(wrkPath.c_str(), &wrkBefore);
    std::fprintf(stdout,
                 "    MWRKArea.wrk before: ok=%d size=%lu "
                 "mtime=0x%08X%08X\n",
                 (int)wrkBeforeOk,
                 wrkBeforeOk ? wrkBefore.nFileSizeLow : 0,
                 wrkBeforeOk ? wrkBefore.ftLastWriteTime.dwHighDateTime : 0,
                 wrkBeforeOk ? wrkBefore.ftLastWriteTime.dwLowDateTime : 0);

    // .ell file path and existence before delete
    std::string ellPath = lib->getEllPath(ComponentType::Strategy, progId);
    bool ellBefore = fileExists(ellPath.c_str());
    std::fprintf(stdout, "    .ell before: %s (%s)\n",
                 ellBefore ? "EXISTS" : "NOT FOUND", ellPath.c_str());

    // .xml path captured here too -- getXmlPath needs a live instance and
    // Phase 8 checks the file AFTER `lib` is destroyed.
    std::string xmlPath = lib->getXmlPath(ComponentType::Strategy, progId);

    // ================================================================
    // PHASE 4: Delete
    // ================================================================
    std::fprintf(stdout, "\n--- Phase 4: deleteEntry ---\n");
    std::fprintf(stdout, "    deleteEntry(Strategy, \"%s\")...\n", kTestName);
    bool deleted = lib->deleteEntry(ComponentType::Strategy, kTestName);
    std::fprintf(stdout, "    deleteEntry = %s\n",
                 deleted ? "true" : "false");
    if (!deleted) {
        ec = fail("deleteEntry returned false", 50);
        delete lib;
        return 0;
    }

    // ================================================================
    // PHASE 5: Destroy TsDevLib (OrlibExit persists the deletion)
    // ================================================================
    std::fprintf(stdout,
                 "\n--- Phase 5: Destroy TsDevLib (OrlibExit) ---\n");
    delete lib;
    lib = nullptr;
    std::fprintf(stdout, "    TsDevLib destroyed OK\n");

    // ================================================================
    // PHASE 6: Verify -- MWRKArea.wrk timestamp or size changed
    // ================================================================
    std::fprintf(stdout,
                 "\n--- Phase 6: Verify MWRKArea.wrk changed ---\n");
    WIN32_FILE_ATTRIBUTE_DATA wrkAfter;
    bool wrkAfterOk = getFileState(wrkPath.c_str(), &wrkAfter);
    std::fprintf(stdout,
                 "    MWRKArea.wrk after: ok=%d size=%lu "
                 "mtime=0x%08X%08X\n",
                 (int)wrkAfterOk,
                 wrkAfterOk ? wrkAfter.nFileSizeLow : 0,
                 wrkAfterOk ? wrkAfter.ftLastWriteTime.dwHighDateTime : 0,
                 wrkAfterOk ? wrkAfter.ftLastWriteTime.dwLowDateTime : 0);

    bool wrkChanged = false;
    if (wrkBeforeOk && wrkAfterOk) {
        if (wrkAfter.ftLastWriteTime.dwLowDateTime
                != wrkBefore.ftLastWriteTime.dwLowDateTime ||
            wrkAfter.ftLastWriteTime.dwHighDateTime
                != wrkBefore.ftLastWriteTime.dwHighDateTime ||
            wrkAfter.nFileSizeLow != wrkBefore.nFileSizeLow) {
            wrkChanged = true;
        }
    }
    if (wrkChanged) {
        std::fprintf(stdout,
                     "    PASS: MWRKArea.wrk timestamp or size changed\n");
    } else {
        std::fprintf(stdout, "    FAIL: MWRKArea.wrk unchanged\n");
        if (ec == 0) ec = fail("MWRKArea.wrk did not change", 60);
    }

    // ================================================================
    // PHASE 7: Verify -- Fresh FindExistPos returns <= 0 (child process)
    // ================================================================
    // On v10 a second in-process OrlibInit raises 0xC0000005 (orlib20 is
    // single-init-per-process), so the fresh-instance check runs in a
    // self-spawned child with a pristine orlib20 image.
    std::fprintf(stdout,
                 "\n--- Phase 7: Fresh FindExistPos (child process) ---\n");
    {
        int childRc = spawnVerifyChild();
        if (childRc == 0) {
            std::fprintf(stdout,
                         "    PASS: Entry gone (findExistPos <= 0)\n");
        } else {
            std::fprintf(stderr,
                         "    FAIL: verify child failed (rc=%d)\n",
                         childRc);
            if (ec == 0)
                ec = fail(childRc < 0 ? "verify child spawn failed"
                                      : "entry still exists after delete",
                          childRc < 0 ? 70 : childRc);
        }
    }

    // ================================================================
    // PHASE 8: Verify -- No .ell file remains on disk (and check .xml)
    // ================================================================
    std::fprintf(stdout, "\n--- Phase 8: Verify .ell file gone ---\n");
    bool ellAfter = fileExists(ellPath.c_str());
    if (!ellAfter) {
        std::fprintf(stdout, "    PASS: .ell file not found (%s)\n",
                     ellPath.c_str());
    } else {
        std::fprintf(stderr, "    FAIL: .ell file still exists (%s)\n",
                     ellPath.c_str());
        cleanFile(ellPath);
        if (ec == 0) ec = fail(".ell file not deleted from disk", 90);
    }

    // Also check the .xml (debug symbols) file. Standalone mode does not
    // always produce .xml, so "not found" is PASS and "found" is a
    // non-fatal warning (does not fail the test).
    bool xmlAfter = fileExists(xmlPath.c_str());
    if (!xmlAfter) {
        std::fprintf(stdout, "    PASS: .xml file not found (%s)\n",
                     xmlPath.c_str());
    } else {
        std::fprintf(stdout,
                     "    WARNING: .xml file still exists (%s) -- "
                     "non-fatal (standalone mode may not produce .xml)\n",
                     xmlPath.c_str());
        cleanFile(xmlPath);
    }

    // ================================================================
    // SUMMARY
    // ================================================================
    if (ec == 0) {
        std::fprintf(stdout,
                     "\n=== ALL CHECKS PASSED ===\n"
                     "  - Component existed before delete\n"
                     "  - deleteEntry returned true\n"
                     "  - MWRKArea.wrk timestamp/size changed\n"
                     "  - Fresh FindExistPos <= 0 (entry gone)\n"
                     "  - No .ell file remains on disk\n"
                     "  - .xml file checked (non-fatal if present)\n");
    } else {
        std::fprintf(stderr,
                     "\n=== CHECKS FAILED (exit code %d) ===\n", ec);
    }

    return 0;
}

// ---------------------------------------------------------------------------
// Child-mode runner (`verify`): exactly ONE TsDevLib construction in this
// process. Asserts the test item is gone (deletion persisted).
// ---------------------------------------------------------------------------
DWORD WINAPI runVerify(LPVOID param) {
    TestState* st = static_cast<TestState*>(param);
    TsDevLib* lib = nullptr;
    try {
        lib = new TsDevLib();
    } catch (const std::exception& e) {
        st->exitCode = fail(e.what(), 70);
        return 0;
    }
    std::fprintf(stdout, "    Fresh TsDevLib constructed OK (child)\n");

    int finalCheck = lib->findExistPos(kTestName, ComponentType::Strategy);
    std::fprintf(stdout, "    fresh findExistPos = %d\n", finalCheck);
    if (finalCheck > 0) {
        std::fprintf(stderr,
                     "    FAIL: Entry still exists (ProgId=%d)\n",
                     finalCheck);
        st->exitCode = fail("entry still exists after delete", 80);
        std::string p =
            lib->getEllPath(ComponentType::Strategy, finalCheck);
        cleanFile(p);
        delete lib;
        return 0;
    }

    delete lib;
    return 0;
}

// ---------------------------------------------------------------------------
// SEH wrapper -- POD-only (no C++ objects with destructors) so __try is
// legal. Catches any unhandled structured exception from runTest (e.g.,
// access violation in the delete orchestrator, InitGlobalLookup, or
// OrlibExit) and converts it to a nonzero exit code instead of letting
// the process crash with an indeterminate exit code.
// ---------------------------------------------------------------------------
DWORD WINAPI threadProc(LPVOID param) {
    TestState* st = static_cast<TestState*>(param);
    __try {
        if (st->childMode) {
            runVerify(param);
        } else {
            runTest(param);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        std::fprintf(stderr,
                     "\n[FATAL] Unhandled SEH exception 0x%08X\n",
                     GetExceptionCode());
        st->exitCode = 99;
    }
    return 0;
}

} // namespace

int main(int argc, char** argv) {
    std::setvbuf(stdout, nullptr, _IONBF, 0);

    TestState st;
    // Child mode: `test_delete_diag verify` -- the Phase-7 fresh-instance
    // check (single TsDevLib construction; v10 orlib20 is
    // single-init-per-process).
    if (argc >= 2 && std::strcmp(argv[1], "verify") == 0) {
        st.childMode = true;
        HANDLE hThread = CreateThread(nullptr, 64 * 1024 * 1024,
                                      threadProc, &st, 0, nullptr);
        if (!hThread) return 11;
        WaitForSingleObject(hThread, INFINITE);
        CloseHandle(hThread);
        return st.exitCode;
    }

    std::fprintf(stdout,
                 "=== test_delete_diag: DELETE flow diagnostic ===\n");
    std::fprintf(stdout, "Strategy name: %s\n", kTestName);

    // --- Run the test on a 64 MB-stack worker thread ---
    // The EasyLanguage compiler (invoked via the delete orchestrator) needs
    // far more than the default 1 MB stack, and the hidden EDIT control is
    // thread-affine so TsDevLib must live on this thread.
    HANDLE hThread = CreateThread(nullptr, 64 * 1024 * 1024,
                                  threadProc, &st, 0, nullptr);
    if (!hThread) {
        std::fprintf(stderr, "FATAL: CreateThread failed: %lu\n",
                     GetLastError());
        return 11;
    }
    WaitForSingleObject(hThread, INFINITE);
    CloseHandle(hThread);

    // --- Post-run: check for WerFault/crash processes ---
    bool noCrashes = postRunCrashCheck();

    // --- Determine final exit code ---
    int exitCode = st.exitCode;
    if (!noCrashes && exitCode == 0) {
        // Crashes detected even though the test logic thought it passed.
        exitCode = 98;
    }

    std::fprintf(stdout,
                 "\n=== test_delete_diag complete (exit %d) ===\n",
                 exitCode);
    if (exitCode == 0) {
        std::fprintf(stdout, "RESULT: ALL CHECKS PASSED\n");
    } else {
        std::fprintf(stdout, "RESULT: CHECKS FAILED\n");
    }
    return exitCode;
}
