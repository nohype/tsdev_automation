// test_path_discovery.cpp -- TVS-B.7 test for TS install path discovery
//
// Verifies:
//   1. Auto-discovery (registry or conventional default) returns a valid path
//      where <root>\Program\orlib20.dll exists.
//   1b. Registry discovery cross-check -- directly reads the registry key (with
//       KEY_WOW64_32KEY and the correct non-WOW6432Node path) to verify the key
//       exists and contains a valid path. This would catch a silent fallthrough
//       to the conventional default (e.g. the C1 double-WOW6432Node bug).
//   2. --ts-path override is respected (construction with the explicit
//      install root succeeds and the workarea getters resolve -- on v10 the
//      workarea is <Documents>\TradeStation 10.0\EasyLanguage\WorkArea via
//      the GetWorkareaPath export, independent of the install root).
//   3. Path normalization (trailing backslash stripped).
//   4. Invalid path (nonexistent orlib20.dll) -> constructor throws.
//
// The test does NOT hardcode "TradeStation 10.0" for the install root -- the
// registry cross-check reads RootDirectory and validates
// <root>\Program\orlib20.dll exists.
//
// TsDevLib(const wchar_t*) and getMyWorkBinPath()/getWrkPath() are implemented
// in src/tsdev_lib.cpp. This test exercises those current APIs and their path
// discovery, override, normalization, and invalid-path behavior.
//
// Runs on a 64 MB-stack worker thread (the EasyLanguage compiler and the
// thread-affine hidden EDIT control require it), matching test_insert.cpp,
// test_delete_diag.cpp, and test_modify.cpp. An SEH wrapper around the worker
// thread body catches any unhandled structured exception and converts it to a
// nonzero exit code.
//
// Exit code: 0 only if ALL checks pass; distinct nonzero codes per failure.

#include "tsdev_lib.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <windows.h>

using namespace tsdev;

namespace {

// ---------------------------------------------------------------------------
// File helpers
// ---------------------------------------------------------------------------

// Check if a file exists (wide path).
bool fileExistsW(const std::wstring& path) {
    return GetFileAttributesW(path.c_str()) != INVALID_FILE_ATTRIBUTES;
}

// Fold a wide string to narrow for printing: ASCII preserved, non-ASCII
// becomes '?' (never silently truncates wchar_t->char).
std::string narrowFoldW(const std::wstring& w) {
    std::string out;
    out.reserve(w.size());
    for (wchar_t wc : w)
        out.push_back(wc <= 0x7F ? static_cast<char>(wc) : '?');
    return out;
}

int fail(const char* msg, int code) {
    std::fprintf(stderr, "\n[FAIL] %s (code=%d)\n", msg, code);
    return code;
}

// ---------------------------------------------------------------------------
// Test state (shared between main and the worker thread)
// ---------------------------------------------------------------------------

struct TestState {
    int exitCode = 0;
    // Child-scenario inputs (orlib20 is single-init-per-process on v10:
    // OrlibExit destructs globals OrlibInit does not reconstruct, so a
    // second OrlibInit SEHs -- probe-verified. Every additional TsDevLib
    // construction therefore runs in a self-spawned child process).
    int childScenario = 0;   // 0 = orchestrator in-process Test 1
    std::wstring childRoot;  // install root arg for scenarios 2/3
    std::string  childBin;   // expected MyWorkBin path from Test 1
};

// ---------------------------------------------------------------------------
// Main test logic (runs on a 64 MB-stack worker thread)
// ---------------------------------------------------------------------------

DWORD WINAPI runTest(LPVOID param) {
    TestState* st = static_cast<TestState*>(param);
    int& ec = st->exitCode;

    std::fprintf(stdout,
                 "=== test_path_discovery: TS install path discovery ===\n");

    // ---- Test 1: Auto-discovery (registry or default) ----
    // Construct TsDevLib with nullptr (auto-discover). The constructor prints
    // to stderr which mechanism was used. We verify the discovered path is
    // valid by checking that <root>\Program\orlib20.dll exists -- NOT by
    // comparing to a hardcoded string.
    std::fprintf(stdout, "\n--- Test 1: Auto-discovery ---\n");
    TsDevLib* lib = nullptr;
    try {
        lib = new TsDevLib();  // auto-discover
    } catch (const std::exception& e) {
        std::fprintf(stderr, "    Auto-discovery failed: %s\n", e.what());
        ec = fail("Auto-discovery constructor threw", 10);
        return 0;
    }
    std::fprintf(stdout, "    TsDevLib constructed OK (auto-discovery)\n");

    // Verify getMyWorkBinPath returns a non-empty path.
    const char* myWorkBin = lib->getMyWorkBinPath();
    if (myWorkBin == nullptr || myWorkBin[0] == '\0') {
        delete lib;
        ec = fail("getMyWorkBinPath returned empty", 20);
        return 0;
    }
    std::fprintf(stdout, "    getMyWorkBinPath = %s\n", myWorkBin);

    // Verify getWrkPath returns a non-empty path.
    const char* wrkPath = lib->getWrkPath();
    if (wrkPath == nullptr || wrkPath[0] == '\0') {
        delete lib;
        ec = fail("getWrkPath returned empty", 30);
        return 0;
    }
    std::fprintf(stdout, "    getWrkPath = %s\n", wrkPath);

    // CRITICAL: Capture the paths as std::string copies BEFORE deleting lib.
    // The raw const char* pointers are dangling after `delete lib`. All later
    // tests (1b, 2, 3) use these independent copies.
    std::string binStr(myWorkBin);
    std::string wrkStr(wrkPath);
    // The install root the lib ACTUALLY selected -- the oracle Tests 1b/2/3
    // verify selection against (workarea paths cannot prove it: the v10
    // workarea is install-root-independent).
    const std::wstring selectedRootW = lib->getTsInstallRoot();

    // Verify the workarea Bin path contains "WorkArea\\Bin" (v10 layout:
    // <Documents>\TradeStation 10.0\EasyLanguage\WorkArea\Bin).
    if (binStr.find("WorkArea\\Bin") == std::string::npos) {
        delete lib;
        ec = fail("getMyWorkBinPath does not contain WorkArea\\Bin", 40);
        return 0;
    }

    // Verify the wrk path ends with "WorkArea\\MWRKArea.wrk".
    if (wrkStr.find("WorkArea\\MWRKArea.wrk") == std::string::npos) {
        delete lib;
        ec = fail("getWrkPath does not end with WorkArea\\MWRKArea.wrk", 55);
        return 0;
    }

    // CRITICAL: Verify the resolved workarea exists on disk -- the Bin dir
    // must be present (the constructor already proved orlib20.dll was found
    // at the install root by not throwing; on v10 the install root is NOT
    // derivable from the workarea path, so Test 1b validates the root via
    // the registry instead).
    std::wstring binW(binStr.begin(), binStr.end());
    if (!fileExistsW(binW)) {
        delete lib;
        ec = fail("resolved workarea Bin dir does not exist "
                  "(workarea path invalid)", 57);
        return 0;
    }
    std::fprintf(stdout, "    PASS: workarea Bin dir exists\n");

    delete lib;
    lib = nullptr;
    std::fprintf(stdout, "    PASS: Auto-discovery valid\n");

    // ---- Test 1b: Registry discovery cross-check ----
    // Independently verify that the registry key exists and contains a valid
    // path, using the CORRECT path (no WOW6432Node in the subkey --
    // KEY_WOW64_32KEY handles the 32-bit view redirection). This cross-checks
    // that the production code's registry discovery is actually working (not
    // silently falling through to the conventional default). This test would
    // have caught the C1 double-WOW6432Node bug.
    std::fprintf(stdout, "\n--- Test 1b: Registry discovery cross-check ---\n");
    std::wstring installRootW;  // captured for Test 2's explicit-root override
    {
        HKEY hKey = nullptr;
        LONG rc = RegOpenKeyExW(HKEY_LOCAL_MACHINE,
            L"SOFTWARE\\TradeStation Technologies\\TradeStation\\Installing",
            0, KEY_READ | KEY_WOW64_32KEY, &hKey);
        wchar_t regBuf[MAX_PATH] = {0};
        DWORD regBufSize = sizeof(regBuf);
        DWORD regType = 0;
        if (rc == ERROR_SUCCESS) {
            rc = RegQueryValueExW(hKey, L"RootDirectory", nullptr,
                                  &regType, reinterpret_cast<LPBYTE>(regBuf),
                                  &regBufSize);
            RegCloseKey(hKey);
        }
        if (rc != ERROR_SUCCESS || regType != REG_SZ) {
            // If the Installing key is not found, try the Versions fallback.
            rc = RegOpenKeyExW(HKEY_LOCAL_MACHINE,
                L"SOFTWARE\\TradeStation Technologies\\TradeStation\\Versions\\10.00.00",
                0, KEY_READ | KEY_WOW64_32KEY, &hKey);
            if (rc == ERROR_SUCCESS) {
                rc = RegQueryValueExW(hKey, L"RootDirectory", nullptr,
                                      &regType, reinterpret_cast<LPBYTE>(regBuf),
                                      &regBufSize);
                RegCloseKey(hKey);
            }
        }

        if (rc == ERROR_SUCCESS && regType == REG_SZ) {
            std::wstring regRootW(regBuf);
            // Strip trailing backslash for comparison.
            if (regRootW.size() > 1 && regRootW.back() == L'\\' &&
                regRootW[regRootW.size()-2] != L':') {
                regRootW.pop_back();
            }
            // Explicit narrow (no iterator-range construction): the
            // registry root is ASCII in practice; fold any non-ASCII
            // wchar out to '?' rather than silently truncating wchar->char.
            std::string regRoot;
            regRoot.reserve(regRootW.size());
            for (wchar_t wc : regRootW)
                regRoot.push_back(wc <= 0x7F ? static_cast<char>(wc) : '?');
            std::fprintf(stdout, "    Registry RootDirectory: %s\n",
                         regRoot.c_str());

            // Verify orlib20.dll exists at <regRoot>\Program\orlib20.dll.
            std::wstring orlibPath = regRootW + L"\\Program\\orlib20.dll";
            if (!fileExistsW(orlibPath)) {
                ec = fail("Registry root path invalid "
                          "(orlib20.dll not found)", 56);
                return 0;
            }
            installRootW = regRootW;
            std::fprintf(stdout,
                         "    PASS: Registry key exists and path is valid\n");
            std::fprintf(stdout, "    Install root: %s\n", regRoot.c_str());
            // Oracle check: the root the lib actually selected must BE the
            // registry root -- a silent fallthrough to the conventional
            // default (e.g. the C1 double-WOW6432Node bug) fails here.
            if (_wcsicmp(selectedRootW.c_str(), regRootW.c_str()) != 0) {
                std::string selStr = narrowFoldW(selectedRootW);
                std::fprintf(stderr, "    Selected root: %s\n    "
                             "Registry root: %s\n",
                             selStr.c_str(), regRoot.c_str());
                ec = fail("auto-discovery did not select the registry root",
                          58);
                return 0;
            }
            std::fprintf(stdout,
                         "    PASS: lib selected the registry root\n");
        } else {
            std::fprintf(stdout,
                         "    NOTE: Registry key not found (rc=%ld). "
                         "Auto-discovery must have used the conventional "
                         "default. Check stderr for 'resolved via "
                         "conventional default'.\n", rc);
            // This is not a failure -- the registry key may legitimately not
            // exist on some machines. But if stderr shows "resolved via
            // registry" while this direct read fails, that indicates a bug
            // in the production registry code (e.g. the C1 double-WOW6432Node
            // bug). The test prints both for manual cross-check.
        }
    }

    // ---- Tests 2/3/4: run as self-spawned child processes ----
    // orlib20 is SINGLE-INIT-PER-PROCESS on v10: OrlibExit destructs .data
    // globals that OrlibInit does not reconstruct, so a second OrlibInit
    // raises 0xC0000005 (clean-room probe-verified). Every scenario needing
    // a further TsDevLib construction therefore runs in a child process.
    if (installRootW.empty()) {
        installRootW = L"C:\\Program Files (x86)\\TradeStation 10.0";
        std::fprintf(stdout, "    Registry root unavailable; using "
                             "conventional default\n");
    }
    {
        wchar_t exePath[MAX_PATH] = {0};
        GetModuleFileNameW(nullptr, exePath, MAX_PATH);
        std::string rootN = narrowFoldW(installRootW);
        const char* scenarios[] = {"2", "3", "4"};
        for (const char* sc : scenarios) {
            std::string cmd = "\"" + narrowFoldW(exePath) + "\" child " + sc
                + " \"" + rootN + "\" \"" + binStr + "\"";
            std::fprintf(stdout, "\n--- child scenario %s ---\n", sc);
            std::fflush(stdout);
            STARTUPINFOA si; memset(&si, 0, sizeof(si)); si.cb = sizeof(si);
            PROCESS_INFORMATION pi; memset(&pi, 0, sizeof(pi));
            if (!CreateProcessA(nullptr, const_cast<char*>(cmd.c_str()),
                                nullptr, nullptr, TRUE, 0, nullptr,
                                nullptr, &si, &pi)) {
                ec = fail("child spawn failed", 65);
                return 0;
            }
            WaitForSingleObject(pi.hProcess, INFINITE);
            DWORD childRc = 1;
            GetExitCodeProcess(pi.hProcess, &childRc);
            CloseHandle(pi.hProcess);
            CloseHandle(pi.hThread);
            if (childRc != 0) {
                ec = fail("child scenario failed", static_cast<int>(childRc));
                return 0;
            }
        }
    }

    // ---- Summary ----
    std::fprintf(stdout, "\n=== ALL CHECKS PASSED ===\n");
    return 0;
}

// ---------------------------------------------------------------------------
// Child-scenario runner: exactly ONE TsDevLib construction per process.
// ---------------------------------------------------------------------------

DWORD WINAPI runChildScenario(LPVOID param) {
    TestState* st = static_cast<TestState*>(param);
    int& ec = st->exitCode;
    TsDevLib* lib = nullptr;

    if (st->childScenario == 4) {
        // ---- Test 4: Invalid path -> constructor throws ----
        std::fprintf(stdout, "--- Test 4: Invalid path ---\n");
        const wchar_t* badPath = L"C:\\Nonexistent\\TradeStation\\Path";
        bool threw = false;
        try {
            lib = new TsDevLib(badPath);
        } catch (const std::exception& e) {
            std::fprintf(stdout, "    Constructor threw as expected: %s\n",
                         e.what());
            threw = true;
        }
        if (!threw) {
            delete lib;
            ec = fail("Constructor did not throw for invalid path", 120);
            return 0;
        }
        std::fprintf(stdout, "    PASS: Invalid path rejected\n");
        return 0;
    }

    const std::wstring& rootWide = st->childRoot;
    const std::string& binPath = st->childBin;
    std::string rootStr = narrowFoldW(rootWide);

    if (st->childScenario == 2) {
        // ---- Test 2: --ts-path override ----
        std::fprintf(stdout, "--- Test 2: --ts-path override ---\n");
        std::fprintf(stdout, "    Override root: %s\n", rootStr.c_str());
        try {
            lib = new TsDevLib(rootWide.c_str());
        } catch (const std::exception& e) {
            std::fprintf(stderr, "    Override construction failed: %s\n",
                         e.what());
            ec = fail("Override constructor threw", 70);
            return 0;
        }
        // Oracle check: the lib must report the OVERRIDE root as its
        // selected install root -- workarea equality alone cannot prove
        // override selection (the v10 workarea is install-root-independent).
        if (_wcsicmp(lib->getTsInstallRoot().c_str(), rootWide.c_str()) != 0) {
            std::string gotRoot = narrowFoldW(lib->getTsInstallRoot());
            std::fprintf(stderr,
                         "    Expected root: %s\n    Got:           %s\n",
                         rootStr.c_str(), gotRoot.c_str());
            delete lib;
            ec = fail("Override path not selected", 80);
            return 0;
        }
        const char* overrideBin = lib->getMyWorkBinPath();
        if (std::string(overrideBin) != binPath) {
            std::fprintf(stderr, "    Expected: %s\n    Got:      %s\n",
                         binPath.c_str(), overrideBin);
            delete lib;
            ec = fail("Override workarea mismatch", 85);
            return 0;
        }
        std::fprintf(stdout, "    PASS: Override path selected\n");
        delete lib;
        return 0;
    }

    if (st->childScenario == 3) {
        // ---- Test 3: Path normalization (trailing backslash) ----
        std::fprintf(stdout, "--- Test 3: Path normalization ---\n");
        std::wstring rootWithBackslash = rootWide + L"\\";
        try {
            lib = new TsDevLib(rootWithBackslash.c_str());
        } catch (const std::exception& e) {
            std::fprintf(stderr, "    Normalized construction failed: %s\n",
                         e.what());
            ec = fail("Normalized constructor threw", 90);
            return 0;
        }
        // Oracle check: the selected install root must equal the
        // un-suffixed root -- the trailing backslash was stripped at the
        // ROOT level, not merely tolerated by the filesystem.
        if (_wcsicmp(lib->getTsInstallRoot().c_str(), rootWide.c_str()) != 0) {
            std::string gotRoot = narrowFoldW(lib->getTsInstallRoot());
            std::fprintf(stderr,
                         "    Expected root: %s\n    Got:           %s\n",
                         rootStr.c_str(), gotRoot.c_str());
            delete lib;
            ec = fail("Trailing backslash not stripped from install root",
                      100);
            return 0;
        }
        const char* normalizedBin = lib->getMyWorkBinPath();
        if (std::string(normalizedBin) != binPath) {
            std::fprintf(stderr, "    Expected: %s\n    Got:      %s\n",
                         binPath.c_str(), normalizedBin);
            delete lib;
            ec = fail("Normalized workarea does not match expected", 110);
            return 0;
        }
        std::fprintf(stdout, "    PASS: Trailing backslash stripped\n");
        delete lib;
        return 0;
    }

    ec = fail("unknown child scenario", 130);
    return 0;
}

// ---------------------------------------------------------------------------
// SEH wrapper -- POD-only (no C++ objects with destructors) so __try is legal.
// ---------------------------------------------------------------------------

DWORD WINAPI threadProc(LPVOID param) {
    TestState* st = static_cast<TestState*>(param);
    __try {
        runTest(param);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        std::fprintf(stderr,
                     "\n[FATAL] Unhandled SEH exception 0x%08X\n",
                     GetExceptionCode());
        st->exitCode = 99;
    }
    return 0;
}

DWORD WINAPI childThreadProc(LPVOID param) {
    TestState* st = static_cast<TestState*>(param);
    __try {
        runChildScenario(param);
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
    // Child mode: `test_path_discovery child <scenario> <root> <bin>` --
    // exactly one TsDevLib construction in this process (orlib20 is
    // single-init-per-process on v10).
    if (argc >= 2 && std::strcmp(argv[1], "child") == 0) {
        st.childScenario = argc >= 3 ? std::atoi(argv[2]) : 0;
        if (argc >= 4) {
            const char* a = argv[3];
            while (*a) st.childRoot.push_back(
                static_cast<wchar_t>(static_cast<unsigned char>(*a++)));
        }
        if (argc >= 5) st.childBin = argv[4];
        HANDLE hThread = CreateThread(nullptr, 64 * 1024 * 1024,
                                      childThreadProc, &st, 0, nullptr);
        if (!hThread) return 11;
        WaitForSingleObject(hThread, INFINITE);
        CloseHandle(hThread);
        return st.exitCode;
    }

    std::fprintf(stdout,
                 "=== test_path_discovery: TS install path discovery ===\n");

    // --- Run the test on a 64 MB-stack worker thread ---
    HANDLE hThread = CreateThread(nullptr, 64 * 1024 * 1024,
                                  threadProc, &st, 0, nullptr);
    if (!hThread) {
        std::fprintf(stderr, "FATAL: CreateThread failed: %lu\n",
                     GetLastError());
        return 11;
    }
    WaitForSingleObject(hThread, INFINITE);
    CloseHandle(hThread);

    int exitCode = st.exitCode;
    std::fprintf(stdout,
                 "\n=== test_path_discovery complete (exit %d) ===\n",
                 exitCode);
    if (exitCode == 0) {
        std::fprintf(stdout, "RESULT: ALL CHECKS PASSED\n");
    } else {
        std::fprintf(stdout, "RESULT: CHECKS FAILED\n");
    }
    return exitCode;
}
