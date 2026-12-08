// test_source_roundtrip.cpp
//
// TS-dependent integration test for the source-text encoding boundary
// (src/source_codec.h) end to end through the real orlib20 save/load path.
// Requires TradeStation + administrator (constructs a real TsDevLib).
//
// THE regression being pinned (the AD-30M-B1-R9db-4648-42 incident):
//   The pre-fix CP_ACP conversion in setSourceText double-encoded non-ASCII
//   UTF-8 sequences, silently inflating the stored payload. For the incident
//   file (65,533 bytes with one C2 B4 pair) the inflation landed EXACTLY on
//   65,535 bytes -- the orlib20 encryption/decryption round-trip defect --
//   and the stored source came back as binary garbage that failed compile.
//
// Cases (all on ONE shared TsDevLib on a 64 MiB worker thread, matching the
// operational invariant of every integration test in this codebase):
//   1. Non-ASCII insert round trip: a strategy whose comment carries the
//      incident C2 B4 sequence compiles clean and getSource returns the
//      source BYTE-EXACT (not substring+tolerance -- byte fidelity is the
//      entire point of the fix).
//   2. Modify round trip: modifyEntry with different non-ASCII content,
//      getSource byte-exact again.
//   3. Incident-shaped boundary regression: a synthesized valid strategy of
//      EXACTLY 65,533 bytes containing exactly one C2 B4 pair -- the shape
//      that hit the defect -- compiles clean and round-trips byte-exact.
//      (Under the pre-fix code this payload inflated to 65,535 bytes and
//      was stored undecryptable.)
//   4. saveSource refusal: exactly-65,535-byte valid source returns false
//      (the fail-fast guard) -- and invalid UTF-8 (lone 0xB4) likewise.
//      The probe entry is created and cleaned up; the assertion is on the
//      saveSource verdicts.
//
// Self-cleaning: every probe is deleted at the end (and pre-deleted for
// re-run safety). Exit code 0 only if all assertions pass.

#include "../src/tsdev_lib.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <windows.h>

using namespace tsdev;

namespace {

int g_failCount = 0;
int g_passCount = 0;

#define CHECK(cond, msg) do {                                        \
    if (!(cond)) {                                                   \
        std::fprintf(stderr, "FAIL: %s (line %d)\n", msg, __LINE__); \
        g_failCount++;                                               \
    } else {                                                         \
        std::printf("PASS: %s\n", msg);                              \
        g_passCount++;                                               \
    }                                                                \
} while(0)

int fail(const char* msg, int code) {
    std::fprintf(stderr, "\n[FAIL] %s\n", msg);
    return code;
}

const char* kNameA = "zzz_test_src_rt_a";
const char* kNameB = "zzz_test_src_rt_b";

// Case-1 source: the incident C2 B4 sequence inside a comment. Written as
// explicit bytes so the fixture is encoding-independent of this file's own
// encoding.
std::string sourceWithAcute(const char* name) {
    std::string s = "{ ";
    s += name;
    s += " author\xC2\xB4s regression }\r\n"
         "Buy (\"EnterLong\") next bar at Market;\r\n";
    return s;
}

// Case-2 modify source: different non-ASCII content (euro sign, 3-byte).
std::string modifySourceWithEuro(const char* name) {
    std::string s = "{ ";
    s += name;
    s += " modified \xE2\x82\xAC" "100 }\r\n"
         "Sell (\"EnterShort\") next bar at Market;\r\n";
    return s;
}

// Case-3 fixture: EXACTLY 65,533 bytes -- a huge comment padding plus the
// single C2 B4 pair, closed by the trivial strategy body. Mirrors the
// incident file's size class and expansion math (pre-fix double-encoding
// would inflate it by exactly 2 bytes onto the broken 65,535 boundary).
std::string incidentShapedSource() {
    const std::string head = "{ incident-shaped padding author\xC2\xB4s\r\n";
    const std::string tail = "}\r\nBuy (\"EnterLong\") next bar at Market;\r\n";
    const size_t target = 65533;
    std::string s = head;
    // Pad inside the comment with deterministic ASCII lines.
    while (s.size() + tail.size() + 66 < target) {
        s += "0123456789abcdef0123456789abcdef0123456789abcdef0123456789ab\r\n";
    }
    // Close out to the exact target with spaces (still inside the comment).
    while (s.size() + tail.size() < target) {
        s.push_back(' ');
    }
    s += tail;
    return s;  // caller asserts size() == 65533
}

struct TestState {
    int exitCode = 0;
};

void preClean(TsDevLib& lib, const char* name) {
    if (lib.findExistPos(name, ComponentType::Strategy) > 0) {
        lib.deleteEntry(ComponentType::Strategy, name, /*flush=*/false);
    }
}

DWORD WINAPI runTest(LPVOID param) {
    TestState* st = static_cast<TestState*>(param);

    std::printf("\n[1] Constructing TsDevLib...\n");
    TsDevLib* lib = nullptr;
    try {
        lib = new TsDevLib();
    } catch (const std::exception& e) {
        st->exitCode = fail(e.what(), 10);
        return 0;
    }

    preClean(*lib, kNameA);
    preClean(*lib, kNameB);

    // --- Case 1 + 2: non-ASCII insert + modify, byte-exact round trips ---
    std::printf("\n[2] Case 1/2: non-ASCII insert+modify round trips...\n");
    {
        const std::string srcA = sourceWithAcute(kNameA);
        int errCode = 0;
        int progId = lib->createEntry(ComponentType::Strategy, kNameA, errCode);
        if (progId <= 0) {
            st->exitCode = fail("case1: createEntry failed", 20);
            delete lib;
            return 0;
        }
        bool saved = lib->saveSource(ComponentType::Strategy, progId, srcA);
        CHECK(saved, "case1: saveSource accepted valid non-ASCII UTF-8");
        std::string errors = lib->verifyModule(ComponentType::Strategy, progId);
        CHECK(errors.empty(),
              "case1: non-ASCII source compiles clean (no corruption)");
        if (!errors.empty()) {
            std::fprintf(stderr, "  compile errors:\n%s\n", errors.c_str());
        }
        std::string got = lib->getSource(ComponentType::Strategy, kNameA);
        CHECK(got == srcA,
              "case1: getSource BYTE-EXACT round trip (C2B4 non-ASCII)");
        if (got != srcA) {
            std::fprintf(stderr,
                         "  round-trip mismatch: src=%zu bytes got=%zu bytes\n",
                         srcA.size(), got.size());
            size_t n = srcA.size() < got.size() ? srcA.size() : got.size();
            size_t i = 0;
            while (i < n && srcA[i] == got[i]) ++i;
            std::fprintf(stderr,
                         "  first diff at byte %zu: src=0x%02X got=0x%02X\n", i,
                         i < srcA.size() ? (unsigned)(unsigned char)srcA[i] : 0u,
                         i < got.size() ? (unsigned)(unsigned char)got[i] : 0u);
        }

        // Case 2: modify with different non-ASCII content.
        const std::string srcB = modifySourceWithEuro(kNameA);
        Result modRes = lib->modifyEntry(ComponentType::Strategy, kNameA, srcB);
        CHECK(modRes.success, "case2: modifyEntry with non-ASCII succeeded");
        if (!modRes.success) {
            std::fprintf(stderr, "  modify error: %s\n", modRes.message.c_str());
        }
        std::string got2 = lib->getSource(ComponentType::Strategy, kNameA);
        CHECK(got2 == srcB,
              "case2: modify getSource BYTE-EXACT round trip (euro)");
        lib->deleteEntry(ComponentType::Strategy, kNameA, /*flush=*/false);
    }

    // --- Case 3: incident-shaped 65,533-byte boundary regression ---------
    std::printf("\n[3] Case 3: incident-shaped 65533-byte regression...\n");
    {
        const std::string big = incidentShapedSource();
        CHECK(big.size() == 65533, "case3: fixture is exactly 65533 bytes");
        int errCode = 0;
        int progId = lib->createEntry(ComponentType::Strategy, kNameB, errCode);
        if (progId <= 0) {
            st->exitCode = fail("case3: createEntry failed", 30);
            lib->deleteEntry(ComponentType::Strategy, kNameA, /*flush=*/false);
            delete lib;
            return 0;
        }
        bool saved = lib->saveSource(ComponentType::Strategy, progId, big);
        CHECK(saved, "case3: saveSource accepted 65533-byte source");
        std::string errors = lib->verifyModule(ComponentType::Strategy, progId);
        CHECK(errors.empty(),
              "case3: incident-shaped source compiles clean (THE regression)");
        if (!errors.empty()) {
            std::fprintf(stderr, "  compile errors:\n%.400s\n", errors.c_str());
        }
        std::string got = lib->getSource(ComponentType::Strategy, kNameB);
        CHECK(got == big,
              "case3: incident-shaped getSource BYTE-EXACT round trip");
        if (got != big) {
            std::fprintf(stderr,
                         "  round-trip mismatch: src=%zu bytes got=%zu bytes\n",
                         big.size(), got.size());
        }
        lib->deleteEntry(ComponentType::Strategy, kNameB, /*flush=*/false);
    }

    // --- Case 4: saveSource refusal verdicts ------------------------------
    std::printf("\n[4] Case 4: saveSource refusal verdicts...\n");
    {
        int errCode = 0;
        int progId = lib->createEntry(ComponentType::Strategy, kNameA, errCode);
        if (progId <= 0) {
            st->exitCode = fail("case4: createEntry failed", 40);
            delete lib;
            return 0;
        }
        // Exactly 65,535 bytes of valid ASCII -- the broken payload length.
        const std::string broken(65535, 'a');
        bool savedBroken = lib->saveSource(ComponentType::Strategy, progId, broken);
        CHECK(!savedBroken,
              "case4: exactly-65535-byte source REFUSED (fail-fast guard)");
        // Invalid UTF-8 (lone legacy-ANSI 0xB4).
        std::string invalid = "{ author\xB4" "s }\r\n";
        bool savedInvalid = lib->saveSource(ComponentType::Strategy, progId, invalid);
        CHECK(!savedInvalid, "case4: invalid UTF-8 source REFUSED");
        // 65,534 bytes -- one below the broken length -- still accepted.
        const std::string fine(65534, 'a');
        bool savedFine = lib->saveSource(ComponentType::Strategy, progId, fine);
        CHECK(savedFine, "case4: 65534-byte source accepted");
        lib->deleteEntry(ComponentType::Strategy, kNameA, /*flush=*/false);
    }

    lib->closeWarehouse();
    delete lib;
    return 0;
}

}  // namespace

int main() {
    std::printf("=== test_source_roundtrip ===\n");
    TestState st;
    HANDLE hThread = CreateThread(nullptr, 64 * 1024 * 1024,
                                  runTest, &st, 0, nullptr);
    if (!hThread) {
        std::fprintf(stderr, "CreateThread failed: %lu\n", GetLastError());
        return 2;
    }
    WaitForSingleObject(hThread, INFINITE);
    CloseHandle(hThread);
    if (st.exitCode != 0) return st.exitCode;
    std::printf("\n=== %d passed, %d failed ===\n", g_passCount, g_failCount);
    return g_failCount == 0 ? 0 : 1;
}
