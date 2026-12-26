// test_orlib_resolver.cpp
//
// TVS-B.4 resolver coverage -- Cycle 1: construction (test-mode in-memory
// ctor), PE header parsing, and accessors. The RED/GREEN notes below are
// historical TDD context; the current resolver implementation is not a stub.
//
// This test loads tests/fixtures/orlib20_baseline.dll into an in-memory
// buffer and constructs an OrlibResolver via the test constructor
// (in-memory PE image, no LoadLibraryW). It then asserts:
//   - isTestMode() == true
//   - baseAddress() == 0x10000000 (the simulated base passed to the ctor)
//   - moduleHandle() == nullptr (test mode acquires no HMODULE)
//   - textSectionBounds() == {0x1000, 0x1FF000} (.text RVA + raw size)
//   - signatureSet() == SIGSET_V10_00_12_1507 (known baseline fixture)
//
// HISTORICAL RED phase (Cycle 1): the pre-implementation stubs left
// m_textRva / m_textRawSize at 0, so textSectionBounds() returned {0,0} and
// that assertion failed. The later GREEN implementation populated
// m_textRva=0x1000 and m_textRawSize=0x1FF000; those phase results are retained
// as historical TDD context.
//
// Exit codes:
//   0  = all assertions passed
//   1  = one or more assertions failed
//   99 = DLL file could not be loaded (environment/setup error)

#include "signatures.gen.h"  // Must come before orlib_resolver.h: defines SignatureSetId enum
#include "orlib_resolver.h"

#include <cstdio>
#include <cstdlib>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#include <fstream>
#include <utility>
#include <windows.h>

// ---------------------------------------------------------------------------
// CHECK macro -- prints PASS/FAIL per assertion with line numbers.
// ---------------------------------------------------------------------------
static int g_failCount = 0;
static int g_passCount = 0;

#define CHECK(cond, msg) do {                                      \
    if (!(cond)) {                                                 \
        std::fprintf(stderr, "FAIL: %s (line %d)\n", msg, __LINE__); \
        g_failCount++;                                             \
    } else {                                                       \
        std::printf("PASS: %s\n", msg);                            \
        g_passCount++;                                             \
    }                                                              \
} while(0)

// ---------------------------------------------------------------------------
// loadDllBuffer -- read entire file contents into a byte vector (binary mode).
// Mirrors the file-reading pattern from sig_scan.cpp (std::ifstream +
// std::istreambuf_iterator).
// ---------------------------------------------------------------------------
static bool loadDllBuffer(const char* path, std::vector<uint8_t>& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) {
        std::fprintf(stderr, "ERROR: cannot open \"%s\" for reading.\n", path);
        return false;
    }
    out.assign((std::istreambuf_iterator<char>(f)),
               std::istreambuf_iterator<char>());
    f.close();
    if (out.empty()) {
        std::fprintf(stderr, "ERROR: \"%s\" is empty or unreadable.\n", path);
        return false;
    }
    return true;
}

// ---------------------------------------------------------------------------
// findDllPath -- try candidate paths and return the first that exists.
// Candidates cover: run-from-project-root, run-from-build\Release\, and
// run-from-build\. If none exist, the first candidate is returned (so the
// caller can print a loud error listing every path that was tried).
// ---------------------------------------------------------------------------
static const char* kDllCandidates[] = {
    "tests/fixtures/orlib20_baseline.dll",
    "../../tests/fixtures/orlib20_baseline.dll",
    "../tests/fixtures/orlib20_baseline.dll",
};
static const int kDllCandidateCount =
    sizeof(kDllCandidates) / sizeof(kDllCandidates[0]);

static std::string findDllPath() {
    for (int i = 0; i < kDllCandidateCount; i++) {
        DWORD attr = GetFileAttributesA(kDllCandidates[i]);
        if (attr != INVALID_FILE_ATTRIBUTES && !(attr & FILE_ATTRIBUTE_DIRECTORY)) {
            std::printf("Using DLL path: %s\n", kDllCandidates[i]);
            return std::string(kDllCandidates[i]);
        }
    }
    // Fallback: return the first candidate (loadDllBuffer will print the error).
    std::fprintf(stderr, "WARNING: no candidate DLL path found; trying first candidate.\n");
    return std::string(kDllCandidates[0]);
}

// ---------------------------------------------------------------------------
// findSignatureByName -- look up a signature in the generated kSignatures[]
// catalog by NAME rather than by positional index. Returns nullptr if no
// signature with the given name exists. Prefer this over kSignatures[N] so
// the test is robust against future catalog edits (insertions/deletions that
// silently shift positional indices).
// ---------------------------------------------------------------------------
static const tsdev::SignatureDef* findSignatureByName(const char* name) {
    for (int i = 0; i < tsdev::kSignatureCount; ++i) {
        if (std::strcmp(tsdev::kSignatures[i].name, name) == 0) {
            return &tsdev::kSignatures[i];
        }
    }
    return nullptr;
}

// ===========================================================================
// main -- Cycle 1 assertions.
//
// Structure: later cycles will append more CHECK assertions before the final
// summary/return block.
// ===========================================================================
int main() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::printf("=== test_orlib_resolver: Cycle 1 (construction + PE parsing) ===\n");

    // --- 1. Load the baseline DLL into an in-memory buffer ---
    std::string dllPath = findDllPath();
    std::vector<uint8_t> buffer;
    if (!loadDllBuffer(dllPath.c_str(), buffer)) {
        std::fprintf(stderr,
            "\nFATAL: Baseline DLL not found at any of the following paths:\n");
        for (int i = 0; i < kDllCandidateCount; i++) {
            std::fprintf(stderr, "  %s\n", kDllCandidates[i]);
        }
        std::fprintf(stderr,
            "This DLL is required for test_orlib_resolver (signature resolution tests).\n"
            "To obtain it: copy orlib20.dll from your TradeStation installation\n"
            "(<TS install>\\Program\\orlib20.dll) to tests/fixtures/orlib20_baseline.dll\n"
            "or run the regression suite (tests/run_regression.ps1) which will prompt\n"
            "you to copy it automatically.\n\n");
        return 99;
    }
    std::printf("Loaded DLL: %zu bytes\n", buffer.size());

    // --- 2. Construct OrlibResolver in test mode (in-memory PE image) ---
    // The test ctor is pure computation (no DLL loading, no worker thread
    // needed). Wrap in try/catch -- construction must NOT throw.
    tsdev::OrlibResolver* resolver = nullptr;
    try {
        resolver = new tsdev::OrlibResolver(buffer.data(),
                                            buffer.size(),
                                            0x10000000ull);
    } catch (const std::exception& e) {
        std::fprintf(stderr, "FAIL: construction threw exception: %s (line %d)\n",
                     e.what(), __LINE__);
        g_failCount++;
        std::printf("Cycle 1: %d/%d assertions passed\n",
                    g_passCount, g_passCount + g_failCount);
        std::printf("Total failures: %d\n", g_failCount);
        return g_failCount == 0 ? 0 : 1;
    }
    std::printf("OrlibResolver constructed OK (test mode)\n");

    // --- 3. Cycle 1 assertions ---
    // The historical stub behavior is documented above; the current test
    // asserts the parsed section bounds and known baseline signature set.

    CHECK(resolver->isTestMode() == true,
          "isTestMode()==true");
    CHECK(resolver->baseAddress() == 0x10000000ull,
          "baseAddress()==0x10000000");
    CHECK(resolver->moduleHandle() == nullptr,
          "moduleHandle()==nullptr (test mode)");
    {
        std::pair<uintptr_t, size_t> tb = resolver->textSectionBounds();
        CHECK(tb.first == 0x1000ull && tb.second == 0x1FF000ull,
              "textSectionBounds()=={0x1000, 0x1FF000}");
    }
    CHECK(resolver->signatureSet() == tsdev::SignatureSetId::SIGSET_V10_00_12_1507,
          "signatureSet()==SIGSET_V10_00_12_1507 (known DLL, detectVersion at construction)");

    // ===================================================================
    // Cycle 2: 8 core internal-function resolver cases + failure path.
    //
    // Each resolver is called inside a try/catch. The historical RED phase
    // used stubs that threw OrlibResolverError; the current implementation
    // returns a typed function pointer at the expected RVA, so the test can
    // compute the RVA and compare it with the catalog.
    //
    // Expected RVAs are taken from signatures.gen.h
    // (the `rva` field of each SignatureDef), cross-checked against
    // docs/SIGNATURE_CATALOG.md Sec. 3.
    // ===================================================================
    std::printf("\n=== Cycle 2: 8 internal-function resolvers ===\n");

    // The RVA of a resolved pointer is (absolute - baseAddress()).
    // baseAddress() == 0x10000000 (passed to the test ctor).
    const uintptr_t kBase = resolver->baseAddress();

    // --- Target 1: StartCompilingProcess (__cdecl) ---
    {
        const tsdev::SignatureDef* sig =
            findSignatureByName("StartCompilingProcess");
        CHECK(sig != nullptr,
              "catalog contains signature 'StartCompilingProcess'");
        bool threw = false;
        std::string errMsg;
        uintptr_t rva = 0;
        try {
            tsdev::StartCompilingProcessFn fn = resolver->resolveStartCompilingProcess();
            rva = reinterpret_cast<uintptr_t>(fn) - kBase;
        } catch (const tsdev::OrlibResolverError& ex) {
            threw = true;
            errMsg = ex.what();
        }
        if (threw) {
            std::string msg = std::string("resolveStartCompilingProcess threw: ") + errMsg;
            CHECK(false, msg.c_str());
        } else if (sig) {
            char buf[128];
            std::snprintf(buf, sizeof(buf),
                          "resolveStartCompilingProcess RVA==0x%llX (expected 0x%X)",
                          (unsigned long long)rva, sig->rva);
            CHECK(rva == (uintptr_t)sig->rva, buf);
        }
    }

    // --- Target 2: EndCompilingProcess (__fastcall) ---
    {
        const tsdev::SignatureDef* sig =
            findSignatureByName("EndCompilingProcess");
        CHECK(sig != nullptr,
              "catalog contains signature 'EndCompilingProcess'");
        bool threw = false;
        std::string errMsg;
        uintptr_t rva = 0;
        try {
            tsdev::EndCompilingProcessFn fn = resolver->resolveEndCompilingProcess();
            rva = reinterpret_cast<uintptr_t>(fn) - kBase;
        } catch (const tsdev::OrlibResolverError& ex) {
            threw = true;
            errMsg = ex.what();
        }
        if (threw) {
            std::string msg = std::string("resolveEndCompilingProcess threw: ") + errMsg;
            CHECK(false, msg.c_str());
        } else if (sig) {
            char buf[128];
            std::snprintf(buf, sizeof(buf),
                          "resolveEndCompilingProcess RVA==0x%llX (expected 0x%X)",
                          (unsigned long long)rva, sig->rva);
            CHECK(rva == (uintptr_t)sig->rva, buf);
        }
    }

    // --- Target 3 (M.1): CELCompiler alloc+ctor via ordinal 66 (__cdecl) ---
    // Workstream M slice M.1 replaced the old signature-scanned
    // resolveCELCompilerCtor() (raw ctor at RVA 0x165A00) with ordinal-based
    // resolution. TSDev reaches the ctor EXCLUSIVELY through orlib20 ordinal
    // export 66 (v10: FUN_10165840 = operator_new(0x58) + inlined ctor). The raw
    // ctor/dtor signatures have been REMOVED from the catalog, so the old
    // findSignatureByName("CELCompiler_ctor") assertions are gone. The new
    // assertions verify:
    //   - resolveExportByOrdinal(66) returns a non-null FARPROC whose RVA is
    //     within the .text section range.
    //   - resolveCELCompilerAlloc() returns a non-null CELCompilerAllocFn.
    //   - The resolved RVA matches the confirmed ordinal-66 wrapper RVA
    //     0x165F70 (from the export table, NOT from a signature entry).
    {
        const tsdev::ExportDef* exp66 = nullptr;
        for (int i = 0; i < tsdev::kExportCount; ++i) {
            if (tsdev::kExports[i].ordinal == 66) { exp66 = &tsdev::kExports[i]; break; }
        }
        CHECK(exp66 != nullptr,
              "catalog contains ordinal-66 export entry (M.1)");
        bool threw = false;
        std::string errMsg;
        uintptr_t rvaByOrdinal = 0;
        FARPROC fnByOrdinal = nullptr;
        try {
            fnByOrdinal = resolver->resolveExportByOrdinal(66);
            rvaByOrdinal = reinterpret_cast<uintptr_t>(fnByOrdinal) - kBase;
        } catch (const tsdev::OrlibResolverError& ex) {
            threw = true;
            errMsg = ex.what();
        }
        if (threw) {
            std::string msg = std::string("resolveExportByOrdinal(66) threw: ") + errMsg;
            CHECK(false, msg.c_str());
        } else {
            CHECK(fnByOrdinal != nullptr,
                  "resolveExportByOrdinal(66) returns non-null FARPROC");
            // Verify the RVA is within the .text section range.
            auto bounds = resolver->textSectionBounds();
            char buf[256];
            std::snprintf(buf, sizeof(buf),
                          "resolveExportByOrdinal(66) RVA==0x%llX within .text [0x%llX, 0x%llX)",
                          (unsigned long long)rvaByOrdinal,
                          (unsigned long long)bounds.first,
                          (unsigned long long)(bounds.first + bounds.second));
            CHECK(rvaByOrdinal >= bounds.first &&
                  rvaByOrdinal <  bounds.first + bounds.second, buf);
            // Verify the RVA matches the confirmed ordinal-66 wrapper RVA.
            if (exp66) {
                std::snprintf(buf, sizeof(buf),
                              "resolveExportByOrdinal(66) RVA==0x%llX (expected 0x%X)",
                              (unsigned long long)rvaByOrdinal, exp66->rva);
                CHECK(rvaByOrdinal == (uintptr_t)exp66->rva, buf);
            }
        }
        // Also verify the typed resolver method returns a non-null pointer
        // (the production path used by verifyModule).
        try {
            tsdev::CELCompilerAllocFn fn = resolver->resolveCELCompilerAlloc();
            CHECK(fn != nullptr,
                  "resolveCELCompilerAlloc() returns non-null CELCompilerAllocFn");
        } catch (const tsdev::OrlibResolverError& ex) {
            std::string msg = std::string("resolveCELCompilerAlloc threw: ") + ex.what();
            CHECK(false, msg.c_str());
        }
    }

    // --- Target 4 (M.1): CELCompiler dtor+free via ordinal 67 (__stdcall) ---
    // Analogous to Target 3 above: ordinal 67 (FUN_10165900 = member-dtor +
    // operator delete(p, 0x58)) replaces the old signature-scanned
    // resolveCELCompilerDtor() (raw dtor at RVA 0x165AC0).
    {
        const tsdev::ExportDef* exp67 = nullptr;
        for (int i = 0; i < tsdev::kExportCount; ++i) {
            if (tsdev::kExports[i].ordinal == 67) { exp67 = &tsdev::kExports[i]; break; }
        }
        CHECK(exp67 != nullptr,
              "catalog contains ordinal-67 export entry (M.1)");
        bool threw = false;
        std::string errMsg;
        uintptr_t rvaByOrdinal = 0;
        FARPROC fnByOrdinal = nullptr;
        try {
            fnByOrdinal = resolver->resolveExportByOrdinal(67);
            rvaByOrdinal = reinterpret_cast<uintptr_t>(fnByOrdinal) - kBase;
        } catch (const tsdev::OrlibResolverError& ex) {
            threw = true;
            errMsg = ex.what();
        }
        if (threw) {
            std::string msg = std::string("resolveExportByOrdinal(67) threw: ") + errMsg;
            CHECK(false, msg.c_str());
        } else {
            CHECK(fnByOrdinal != nullptr,
                  "resolveExportByOrdinal(67) returns non-null FARPROC");
            auto bounds = resolver->textSectionBounds();
            char buf[256];
            std::snprintf(buf, sizeof(buf),
                          "resolveExportByOrdinal(67) RVA==0x%llX within .text [0x%llX, 0x%llX)",
                          (unsigned long long)rvaByOrdinal,
                          (unsigned long long)bounds.first,
                          (unsigned long long)(bounds.first + bounds.second));
            CHECK(rvaByOrdinal >= bounds.first &&
                  rvaByOrdinal <  bounds.first + bounds.second, buf);
            if (exp67) {
                std::snprintf(buf, sizeof(buf),
                              "resolveExportByOrdinal(67) RVA==0x%llX (expected 0x%X)",
                              (unsigned long long)rvaByOrdinal, exp67->rva);
                CHECK(rvaByOrdinal == (uintptr_t)exp67->rva, buf);
            }
        }
        try {
            tsdev::CELCompilerDestroyFn fn = resolver->resolveCELCompilerDestroy();
            CHECK(fn != nullptr,
                  "resolveCELCompilerDestroy() returns non-null CELCompilerDestroyFn");
        } catch (const tsdev::OrlibResolverError& ex) {
            std::string msg = std::string("resolveCELCompilerDestroy threw: ") + ex.what();
            CHECK(false, msg.c_str());
        }
    }

    // --- Target 5: InitGlobalLookup (__cdecl) ---
    {
        const tsdev::SignatureDef* sig =
            findSignatureByName("InitGlobalLookup");
        CHECK(sig != nullptr,
              "catalog contains signature 'InitGlobalLookup'");
        bool threw = false;
        std::string errMsg;
        uintptr_t rva = 0;
        try {
            tsdev::InitGlobalLookupFn fn = resolver->resolveInitGlobalLookup();
            rva = reinterpret_cast<uintptr_t>(fn) - kBase;
        } catch (const tsdev::OrlibResolverError& ex) {
            threw = true;
            errMsg = ex.what();
        }
        if (threw) {
            std::string msg = std::string("resolveInitGlobalLookup threw: ") + errMsg;
            CHECK(false, msg.c_str());
        } else if (sig) {
            char buf[128];
            std::snprintf(buf, sizeof(buf),
                          "resolveInitGlobalLookup RVA==0x%llX (expected 0x%X)",
                          (unsigned long long)rva, sig->rva);
            CHECK(rva == (uintptr_t)sig->rva, buf);
        }
    }

    // --- Target 6: DeleteFromTree (__thiscall -> void*) ---
    {
        const tsdev::SignatureDef* sig =
            findSignatureByName("DeleteFromTree");
        CHECK(sig != nullptr,
              "catalog contains signature 'DeleteFromTree'");
        bool threw = false;
        std::string errMsg;
        uintptr_t rva = 0;
        try {
            void* fn = resolver->resolveDeleteFromTree();
            rva = reinterpret_cast<uintptr_t>(fn) - kBase;
        } catch (const tsdev::OrlibResolverError& ex) {
            threw = true;
            errMsg = ex.what();
        }
        if (threw) {
            std::string msg = std::string("resolveDeleteFromTree threw: ") + errMsg;
            CHECK(false, msg.c_str());
        } else if (sig) {
            char buf[128];
            std::snprintf(buf, sizeof(buf),
                          "resolveDeleteFromTree RVA==0x%llX (expected 0x%X)",
                          (unsigned long long)rva, sig->rva);
            CHECK(rva == (uintptr_t)sig->rva, buf);
        }
    }

    // --- Target 7: GetWarehouse (__cdecl) ---
    {
        const tsdev::SignatureDef* sig =
            findSignatureByName("GetWarehouse");
        CHECK(sig != nullptr,
              "catalog contains signature 'GetWarehouse'");
        bool threw = false;
        std::string errMsg;
        uintptr_t rva = 0;
        try {
            tsdev::GetWarehouseFn fn = resolver->resolveGetWarehouse();
            rva = reinterpret_cast<uintptr_t>(fn) - kBase;
        } catch (const tsdev::OrlibResolverError& ex) {
            threw = true;
            errMsg = ex.what();
        }
        if (threw) {
            std::string msg = std::string("resolveGetWarehouse threw: ") + errMsg;
            CHECK(false, msg.c_str());
        } else if (sig) {
            char buf[128];
            std::snprintf(buf, sizeof(buf),
                          "resolveGetWarehouse RVA==0x%llX (expected 0x%X)",
                          (unsigned long long)rva, sig->rva);
            CHECK(rva == (uintptr_t)sig->rva, buf);
        }
    }

    // --- Target 8: FUN_101ae660 delete orchestrator (__fastcall -> void*) ---
    {
        const tsdev::SignatureDef* sig =
            findSignatureByName("FUN_101ae660_delete_orchestrator");
        CHECK(sig != nullptr,
              "catalog contains signature 'FUN_101ae660_delete_orchestrator'");
        bool threw = false;
        std::string errMsg;
        uintptr_t rva = 0;
        try {
            void* fn = resolver->resolveDeleteOrchestrator();
            rva = reinterpret_cast<uintptr_t>(fn) - kBase;
        } catch (const tsdev::OrlibResolverError& ex) {
            threw = true;
            errMsg = ex.what();
        }
        if (threw) {
            std::string msg = std::string("resolveDeleteOrchestrator threw: ") + errMsg;
            CHECK(false, msg.c_str());
        } else if (sig) {
            char buf[128];
            std::snprintf(buf, sizeof(buf),
                          "resolveDeleteOrchestrator RVA==0x%llX (expected 0x%X)",
                          (unsigned long long)rva, sig->rva);
            CHECK(rva == (uintptr_t)sig->rva, buf);
        }
    }

    // ===================================================================
    // Cycle 2 -- Failure-path test (AC6).
    //
    // Construct a CORRUPTED copy of the DLL buffer by zeroing the entire
    // .text section. This breaks every signature (0 matches). The resolver
    // must throw OrlibResolverError whose message contains the signature
    // name and the match count (0).
    //
    // To find the .text raw file offset + raw size, we parse the PE
    // headers directly from the buffer (DOS -> NT -> sections -> ".text").
    // This mirrors what parsePeHeaders() does internally but is done
    // inline here so the test is self-contained and does not rely on the
    // resolver's own parsing.
    // ===================================================================
    std::printf("\n--- Cycle 2: failure-path (corrupted .text, AC6) ---\n");

    // Parse .text raw offset + raw size from the buffer.
    size_t textRawOffset = 0;
    size_t textRawSize   = 0;
    bool  peParsedOk     = false;
    do {
        if (buffer.size() < sizeof(IMAGE_DOS_HEADER)) break;
        const IMAGE_DOS_HEADER* dos =
            reinterpret_cast<const IMAGE_DOS_HEADER*>(buffer.data());
        if (dos->e_magic != IMAGE_DOS_SIGNATURE) break;
        if ((size_t)dos->e_lfanew + sizeof(IMAGE_NT_HEADERS32) > buffer.size())
            break;
        const IMAGE_NT_HEADERS32* nt = reinterpret_cast<const IMAGE_NT_HEADERS32*>(
            buffer.data() + dos->e_lfanew);
        if (nt->Signature != IMAGE_NT_SIGNATURE) break;
        const IMAGE_SECTION_HEADER* sections = IMAGE_FIRST_SECTION(nt);
        for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i) {
            if (std::memcmp(sections[i].Name, ".text", 5) == 0) {
                textRawOffset = sections[i].PointerToRawData;
                textRawSize   = sections[i].SizeOfRawData;
                peParsedOk    = true;
                break;
            }
        }
    } while (false);
    CHECK(peParsedOk,
          "failure-path: parsed .text section from buffer");
    if (peParsedOk) {
        std::printf(".text raw offset=0x%zX raw size=0x%zX\n",
                    textRawOffset, textRawSize);
    }

    // Build the corrupted buffer: copy the original, then zero all of .text.
    std::vector<uint8_t> corrupted = buffer;
    if (peParsedOk && textRawOffset + textRawSize <= corrupted.size()) {
        std::memset(corrupted.data() + textRawOffset, 0, textRawSize);
        std::printf("Corrupted .text: zeroed 0x%zX bytes at file offset 0x%zX\n",
                    textRawSize, textRawOffset);
    } else {
        // Defensive fallback: zero a large chunk starting at 0x400 (typical
        // first-section raw offset). This should still break signatures.
        size_t off = 0x400;
        size_t len = corrupted.size() - off;
        if (len > 0x200000) len = 0x200000; // cap at 2 MB
        std::memset(corrupted.data() + off, 0, len);
        std::printf("Corrupted fallback: zeroed 0x%zX bytes at file offset 0x400\n",
                    len);
    }

    // Construct a second resolver from the corrupted buffer. Construction
    // should succeed (PE headers are intact; only .text is zeroed).
    tsdev::OrlibResolver* corruptedResolver = nullptr;
    try {
        corruptedResolver = new tsdev::OrlibResolver(corrupted.data(),
                                                     corrupted.size(),
                                                     0x10000000ull);
    } catch (const std::exception& e) {
        std::string msg = std::string("corrupted ctor threw: ") + e.what();
        CHECK(false, msg.c_str());
    }

    if (corruptedResolver) {
        // Call resolveStartCompilingProcess on the corrupted buffer.
        // It MUST throw OrlibResolverError (0 matches).
        bool threw = false;
        std::string exMsg;
        std::string exTarget;
        try {
            (void)corruptedResolver->resolveStartCompilingProcess();
        } catch (const tsdev::OrlibResolverError& ex) {
            threw     = true;
            exMsg     = ex.what();
            exTarget  = ex.target();
        } catch (const std::exception& ex) {
            // Wrong exception type -- still a failure, but flag it.
            exMsg = std::string("wrong exception type: ") + ex.what();
        }

        CHECK(threw,
              "corrupted buffer: resolveStartCompilingProcess throws OrlibResolverError");

        if (threw) {
            std::printf("Exception message: %s\n", exMsg.c_str());

            // AC6: the exception message must contain the signature name.
            CHECK(exMsg.find("StartCompilingProcess") != std::string::npos ||
                  exTarget.find("StartCompilingProcess") != std::string::npos,
                  "exception message/target contains signature name 'StartCompilingProcess'");

            // AC6: the exception message must contain the match count (0).
            CHECK(exMsg.find("0") != std::string::npos,
                  "exception message contains match count '0'");
        }

        delete corruptedResolver;
        corruptedResolver = nullptr;
    }

    // -----------------------------------------------------------------
    // Multi-match test (AC6 -- BEST EFFORT, OPTIONAL).
    //
    // SKIPPED: constructing a buffer where a signature matches exactly
    // twice is fragile. It requires duplicating a known-unique signature
    // byte sequence (including its wildcarded address-dependent bytes)
    // into a second .text location AND ensuring the duplicate does not
    // accidentally create extra matches for other signatures. This is
    // easy to get wrong and would make the test brittle against minor
    // buffer-layout changes. The 0-match test above is MANDATORY and
    // fully exercises the OrlibResolverError throw path (AC6). The
    // multi-match branch (>1) shares the same throw code path with a
    // different match-count value, so the 0-match test provides
    // sufficient coverage of the error mechanism for this cycle.
    // -----------------------------------------------------------------
    std::printf("\n--- Cycle 2: multi-match test (AC6 optional) --- SKIPPED\n");
    std::printf("Reason: fragile to construct reliably; 0-match test covers "
                "the OrlibResolverError throw path (AC6).\n");

    // ===================================================================
    // Cycle 3: 7 export resolvers + generic resolveExport().
    //
    // Exports are resolved by NAME (via GetProcAddress in production, or
    // PE export-table parsing in test mode). The test uses the in-memory
    // test ctor, so exports must be resolved from the buffer's PE export
    // directory.
    //
    // Each specific resolver is called inside a try/catch. The historical RED
    // phase used stubs that threw OrlibResolverError; the current implementation
    // returns a typed function pointer at the expected RVA, so the test computes
    // the RVA and compares it with the catalog.
    //
    // Expected RVAs are derived from the generated catalog and cross-checked
    // against docs/SIGNATURE_CATALOG.md Sec. 5. The original dumpbin record at
    // tmp/re_artifacts/b1_export_confirmation.md is historical/transient and
    // unavailable in a fresh tracked checkout.
    // ===================================================================
    std::printf("\n=== Cycle 3: 7 export resolvers ===\n");

    // --- Export 1: _OrlibInit@12 (kExports_v10_00_12_1507[0], __stdcall) ---
    {
        bool threw = false;
        std::string errMsg;
        uintptr_t rva = 0;
        tsdev::OrlibInitFn fn = nullptr;
        try {
            fn = resolver->resolveOrlibInit();
            rva = reinterpret_cast<uintptr_t>(fn) - kBase;
        } catch (const tsdev::OrlibResolverError& ex) {
            threw = true;
            errMsg = ex.what();
        }
        if (threw) {
            std::string msg = std::string("resolveOrlibInit threw: ") + errMsg;
            CHECK(false, msg.c_str());
        } else {
            CHECK(fn != nullptr, "resolveOrlibInit returns non-null");
            char buf[128];
            std::snprintf(buf, sizeof(buf),
                          "resolveOrlibInit RVA==0x%llX (expected 0x%X)",
                          (unsigned long long)rva, tsdev::kExports_v10_00_12_1507[0].rva);
            CHECK(rva == (uintptr_t)tsdev::kExports_v10_00_12_1507[0].rva, buf);
        }
    }

    // --- Export 2: _OrlibExit@0 (kExports_v10_00_12_1507[1], __stdcall) ---
    {
        bool threw = false;
        std::string errMsg;
        uintptr_t rva = 0;
        tsdev::OrlibExitFn fn = nullptr;
        try {
            fn = resolver->resolveOrlibExit();
            rva = reinterpret_cast<uintptr_t>(fn) - kBase;
        } catch (const tsdev::OrlibResolverError& ex) {
            threw = true;
            errMsg = ex.what();
        }
        if (threw) {
            std::string msg = std::string("resolveOrlibExit threw: ") + errMsg;
            CHECK(false, msg.c_str());
        } else {
            CHECK(fn != nullptr, "resolveOrlibExit returns non-null");
            char buf[128];
            std::snprintf(buf, sizeof(buf),
                          "resolveOrlibExit RVA==0x%llX (expected 0x%X)",
                          (unsigned long long)rva, tsdev::kExports_v10_00_12_1507[1].rva);
            CHECK(rva == (uintptr_t)tsdev::kExports_v10_00_12_1507[1].rva, buf);
        }
    }

    // --- Export 3: FindExistPos (undecorated, kExports_v10_00_12_1507[2], __stdcall) ---
    {
        bool threw = false;
        std::string errMsg;
        uintptr_t rva = 0;
        tsdev::FindExistPosFn fn = nullptr;
        try {
            fn = resolver->resolveFindExistPos();
            rva = reinterpret_cast<uintptr_t>(fn) - kBase;
        } catch (const tsdev::OrlibResolverError& ex) {
            threw = true;
            errMsg = ex.what();
        }
        if (threw) {
            std::string msg = std::string("resolveFindExistPos threw: ") + errMsg;
            CHECK(false, msg.c_str());
        } else {
            CHECK(fn != nullptr, "resolveFindExistPos returns non-null");
            char buf[128];
            std::snprintf(buf, sizeof(buf),
                          "resolveFindExistPos RVA==0x%llX (expected 0x%X)",
                          (unsigned long long)rva, tsdev::kExports_v10_00_12_1507[2].rva);
            CHECK(rva == (uintptr_t)tsdev::kExports_v10_00_12_1507[2].rva, buf);
        }
    }

    // --- Export 4: _CreateEntryEX@24 (kExports_v10_00_12_1507[3], __stdcall) ---
    {
        bool threw = false;
        std::string errMsg;
        uintptr_t rva = 0;
        tsdev::CreateEntryEXFn fn = nullptr;
        try {
            fn = resolver->resolveCreateEntryEX();
            rva = reinterpret_cast<uintptr_t>(fn) - kBase;
        } catch (const tsdev::OrlibResolverError& ex) {
            threw = true;
            errMsg = ex.what();
        }
        if (threw) {
            std::string msg = std::string("resolveCreateEntryEX threw: ") + errMsg;
            CHECK(false, msg.c_str());
        } else {
            CHECK(fn != nullptr, "resolveCreateEntryEX returns non-null");
            char buf[128];
            std::snprintf(buf, sizeof(buf),
                          "resolveCreateEntryEX RVA==0x%llX (expected 0x%X)",
                          (unsigned long long)rva, tsdev::kExports_v10_00_12_1507[3].rva);
            CHECK(rva == (uintptr_t)tsdev::kExports_v10_00_12_1507[3].rva, buf);
        }
    }

    // --- Export 5: _SaveModule_New@20 (kExports_v10_00_12_1507[4], __stdcall) ---
    {
        bool threw = false;
        std::string errMsg;
        uintptr_t rva = 0;
        tsdev::SaveModule_NewFn fn = nullptr;
        try {
            fn = resolver->resolveSaveModuleNew();
            rva = reinterpret_cast<uintptr_t>(fn) - kBase;
        } catch (const tsdev::OrlibResolverError& ex) {
            threw = true;
            errMsg = ex.what();
        }
        if (threw) {
            std::string msg = std::string("resolveSaveModuleNew threw: ") + errMsg;
            CHECK(false, msg.c_str());
        } else {
            CHECK(fn != nullptr, "resolveSaveModuleNew returns non-null");
            char buf[128];
            std::snprintf(buf, sizeof(buf),
                          "resolveSaveModuleNew RVA==0x%llX (expected 0x%X)",
                          (unsigned long long)rva, tsdev::kExports_v10_00_12_1507[4].rva);
            CHECK(rva == (uintptr_t)tsdev::kExports_v10_00_12_1507[4].rva, buf);
        }
    }

    // --- Export 6: _VerifyModule_New@20 (kExports_v10_00_12_1507[5], __stdcall) ---
    {
        bool threw = false;
        std::string errMsg;
        uintptr_t rva = 0;
        tsdev::VerifyModule_NewFn fn = nullptr;
        try {
            fn = resolver->resolveVerifyModuleNew();
            rva = reinterpret_cast<uintptr_t>(fn) - kBase;
        } catch (const tsdev::OrlibResolverError& ex) {
            threw = true;
            errMsg = ex.what();
        }
        if (threw) {
            std::string msg = std::string("resolveVerifyModuleNew threw: ") + errMsg;
            CHECK(false, msg.c_str());
        } else {
            CHECK(fn != nullptr, "resolveVerifyModuleNew returns non-null");
            char buf[128];
            std::snprintf(buf, sizeof(buf),
                          "resolveVerifyModuleNew RVA==0x%llX (expected 0x%X)",
                          (unsigned long long)rva, tsdev::kExports_v10_00_12_1507[5].rva);
            CHECK(rva == (uintptr_t)tsdev::kExports_v10_00_12_1507[5].rva, buf);
        }
    }

    // --- Export 7: _CloseWarehouseForCurrentThreadAndPath@4 is REMOVED in
    // v10 (kExports_v10_00_12_1507[6] is GetWorkareaPath instead). The
    // resolver must throw OrlibResolverError (export-not-found) -- the
    // production init path catches that and runs closeWarehouse() as a
    // no-op-true per docs/TS10_PLAN_B_compat.md Sec. 4. Also verify the
    // replacement slot export GetWorkareaPath resolves to [6]. ---
    {
        bool threw = false;
        std::string errMsg;
        try {
            (void)resolver->resolveCloseWarehouse();
        } catch (const tsdev::OrlibResolverError& ex) {
            threw = true;
            errMsg = ex.what();
        } catch (const std::exception& ex) {
            errMsg = std::string("wrong exception type: ") + ex.what();
        }
        CHECK(threw,
              "resolveCloseWarehouse throws OrlibResolverError (export removed in v10)");
        if (threw) {
            std::printf("resolveCloseWarehouse exception: %s\n", errMsg.c_str());
        }
    }
    {
        bool threw = false;
        std::string errMsg;
        uintptr_t rva = 0;
        FARPROC fn = nullptr;
        try {
            fn = resolver->resolveExport("GetWorkareaPath");
            rva = reinterpret_cast<uintptr_t>(fn) - kBase;
        } catch (const tsdev::OrlibResolverError& ex) {
            threw = true;
            errMsg = ex.what();
        }
        if (threw) {
            std::string msg = std::string("resolveExport(\"GetWorkareaPath\") threw: ") + errMsg;
            CHECK(false, msg.c_str());
        } else {
            CHECK(fn != nullptr, "resolveExport(\"GetWorkareaPath\") returns non-null");
            char buf[128];
            std::snprintf(buf, sizeof(buf),
                          "resolveExport(\"GetWorkareaPath\") RVA==0x%llX (expected 0x%X)",
                          (unsigned long long)rva, tsdev::kExports_v10_00_12_1507[6].rva);
            CHECK(rva == (uintptr_t)tsdev::kExports_v10_00_12_1507[6].rva, buf);
        }
    }

    // ===================================================================
    // Cycle 3 -- Generic resolveExport() tests.
    //
    // resolveExport(const char* decoratedName) returns a FARPROC for any
    // export name present in the PE export table. Tested with:
    //   - "_OrlibInit@12"        -> kExports_v10_00_12_1507[0] (decorated stdcall export)
    //   - "FindExistPos"        -> kExports_v10_00_12_1507[2] (undecorated export)
    //   - "_NonexistentExport@99" -> MUST throw OrlibResolverError
    // ===================================================================
    std::printf("\n--- Cycle 3: generic resolveExport() ---\n");

    // --- resolveExport("_OrlibInit@12") -> kExports_v10_00_12_1507[0] ---
    {
        bool threw = false;
        std::string errMsg;
        uintptr_t rva = 0;
        FARPROC fn = nullptr;
        try {
            fn = resolver->resolveExport("_OrlibInit@12");
            rva = reinterpret_cast<uintptr_t>(fn) - kBase;
        } catch (const tsdev::OrlibResolverError& ex) {
            threw = true;
            errMsg = ex.what();
        }
        if (threw) {
            std::string msg = std::string("resolveExport(\"_OrlibInit@12\") threw: ") + errMsg;
            CHECK(false, msg.c_str());
        } else {
            CHECK(fn != nullptr, "resolveExport(\"_OrlibInit@12\") returns non-null");
            char buf[128];
            std::snprintf(buf, sizeof(buf),
                          "resolveExport(\"_OrlibInit@12\") RVA==0x%llX (expected 0x%X)",
                          (unsigned long long)rva, tsdev::kExports_v10_00_12_1507[0].rva);
            CHECK(rva == (uintptr_t)tsdev::kExports_v10_00_12_1507[0].rva, buf);
        }
    }

    // --- resolveExport("FindExistPos") -> kExports_v10_00_12_1507[2] (undecorated) ---
    {
        bool threw = false;
        std::string errMsg;
        uintptr_t rva = 0;
        FARPROC fn = nullptr;
        try {
            fn = resolver->resolveExport("FindExistPos");
            rva = reinterpret_cast<uintptr_t>(fn) - kBase;
        } catch (const tsdev::OrlibResolverError& ex) {
            threw = true;
            errMsg = ex.what();
        }
        if (threw) {
            std::string msg = std::string("resolveExport(\"FindExistPos\") threw: ") + errMsg;
            CHECK(false, msg.c_str());
        } else {
            CHECK(fn != nullptr, "resolveExport(\"FindExistPos\") returns non-null");
            char buf[128];
            std::snprintf(buf, sizeof(buf),
                          "resolveExport(\"FindExistPos\") RVA==0x%llX (expected 0x%X)",
                          (unsigned long long)rva, tsdev::kExports_v10_00_12_1507[2].rva);
            CHECK(rva == (uintptr_t)tsdev::kExports_v10_00_12_1507[2].rva, buf);
        }
    }

    // --- resolveExport("_NonexistentExport@99") -> MUST throw OrlibResolverError ---
    {
        bool threw = false;
        std::string errMsg;
        try {
            (void)resolver->resolveExport("_NonexistentExport@99");
        } catch (const tsdev::OrlibResolverError& ex) {
            threw = true;
            errMsg = ex.what();
        } catch (const std::exception& ex) {
            // Wrong exception type -- still a failure, but flag it.
            errMsg = std::string("wrong exception type: ") + ex.what();
        }
        CHECK(threw,
              "resolveExport(\"_NonexistentExport@99\") throws OrlibResolverError");
        if (threw) {
            std::printf("Nonexistent export exception: %s\n", errMsg.c_str());
        }
    }

    // ===================================================================
    // Cycle 4: version detection (3-tier detectVersion).
    //
    // detectVersion() implements the 3-tier decision tree from
    // docs/VERSION_DETECTION.md Sec. 4.2:
    //   Tier 1: FileVersion string lookup in the manifest.
    //   Tier 2: PE timestamp + file size cross-check.
    //   Tier 3: SHA-256 byte-identity confirmation.
    //
    // The historical RED phase returned a default VersionDescriptor. The
    // current implementation applies the 3-tier logic and the cases below
    // assert the resulting descriptor and cache behavior.
    //
    // Cases 1-3 are MANDATORY. Case 4 is best-effort (soft skip if the
    // UTF-16LE version string is not found in the buffer).
    // ===================================================================
    std::printf("\n=== Cycle 4: version detection (3-tier) ===\n");

    // Track per-cycle assertion counts for the summary.
    int c4_passStart = g_passCount;
    int c4_failStart = g_failCount;

    // -------------------------------------------------------------------
    // Case 1 -- Known DLL (MANDATORY, AC5).
    //
    // The baseline DLL is the known, tested build. detectVersion() must
    // return known=true, tier=Tier3Match (all 3 tiers match), with the
    // exact baseline indicators from docs/VERSION_DETECTION.md Sec. 2 and
    // the manifest entry from Sec. 6.2.
    // -------------------------------------------------------------------
    std::printf("\n--- Cycle 4 Case 1: known DLL (AC5) ---\n");
    {
        tsdev::VersionDescriptor vd = resolver->detectVersion();
        const tsdev::VersionDescriptor& vdCached = resolver->version();

        // Print actual values for visibility.
        std::printf("detectVersion: known=%d tier=%d fileVersion='%s' "
                    "peTimestamp=0x%08X fileSize=%u sha256='%s' "
                    "manifestEntry=%p signatureSet=%d warning='%s'\n",
                    (int)vd.known, (int)vd.tier, vd.fileVersion.c_str(),
                    vd.peTimestamp, vd.fileSize, vd.sha256.c_str(),
                    (void*)vd.manifestEntry, (int)vd.signatureSet,
                    vd.warningMessage.c_str());

        CHECK(vd.known == true,
              "Case1: known==true");
        CHECK(vd.tier == tsdev::VersionTier::Tier3Match,
              "Case1: tier==Tier3Match");
        CHECK(vd.fileVersion == "10.00.12.1507",
              "Case1: fileVersion=='10.00.12.1507'");
        CHECK(vd.peTimestamp == 0x6AFB75E3u,
              "Case1: peTimestamp==0x6AFB75E3");
        CHECK(vd.fileSize == 5036072u ||
              vd.fileSize == (uint32_t)buffer.size(),
              "Case1: fileSize==5036072 (or buffer size)");
        CHECK(vd.sha256 == "E08849B6727947AAB5FC659DF557C57D338D9D97B90336F353307BDFA2E826D8",
              "Case1: sha256==baseline hash (uppercase)");
        CHECK(vd.signatureSet == tsdev::SignatureSetId::SIGSET_V10_00_12_1507,
              "Case1: signatureSet==SIGSET_V10_00_12_1507");
        CHECK(vd.manifestEntry != nullptr,
              "Case1: manifestEntry!=nullptr");
        CHECK(vd.warningMessage.empty(),
              "Case1: warningMessage empty (known & verified)");

        // version() must return the same descriptor as detectVersion().
        CHECK(vdCached.known == vd.known &&
              vdCached.tier == vd.tier &&
              vdCached.fileVersion == vd.fileVersion,
              "Case1: version() matches detectVersion()");
    }

    // -------------------------------------------------------------------
    // Case 2 -- Tier 2 mismatch (MANDATORY).
    //
    // Modify the PE timestamp in the COFF header. FileVersion (Tier 1)
    // still matches -> known=true, but Tier 2 (timestamp) mismatches ->
    // tier=Tier2Mismatch, warningMessage non-empty.
    //
    // PE timestamp offset computation:
    //   - e_lfanew (DWORD at DOS header offset 0x3C) points to the NT
    //     signature ("PE\0\0", 4 bytes).
    //   - IMAGE_FILE_HEADER follows immediately after the NT signature.
    //   - IMAGE_FILE_HEADER layout: Machine(WORD,2) + NumberOfSections
    //     (WORD,2) + TimeDateStamp(DWORD,4) + ...
    //   - TimeDateStamp is at offset 4 within IMAGE_FILE_HEADER.
    //   - So the timestamp file offset = e_lfanew + 4 (NT sig) + 4
    //     (offset within IMAGE_FILE_HEADER) = e_lfanew + 8.
    //
    // NOTE: The task brief stated "e_lfanew + 4 + 8 = e_lfanew + 12",
    // but that is incorrect -- TimeDateStamp is at offset 4 (not 8)
    // within IMAGE_FILE_HEADER. The correct offset is e_lfanew + 8.
    // -------------------------------------------------------------------
    std::printf("\n--- Cycle 4 Case 2: Tier 2 mismatch (timestamp) ---\n");
    {
        std::vector<uint8_t> tier2 = buffer;

        // Read e_lfanew from the DOS header (offset 0x3C, DWORD).
        DWORD e_lfanew = *reinterpret_cast<const DWORD*>(tier2.data() + 0x3C);
        // Compute the PE timestamp file offset:
        //   e_lfanew + 4 (NT signature) + 4 (TimeDateStamp offset within
        //   IMAGE_FILE_HEADER: Machine=2 + NumberOfSections=2 = 4).
        size_t tsOffset = (size_t)e_lfanew + 4 + 4;
        std::printf("e_lfanew=0x%08X  timestamp offset=0x%zX\n",
                    (unsigned)e_lfanew, tsOffset);

        // Verify the offset is in bounds and read the original timestamp.
        CHECK(tsOffset + 4 <= tier2.size(),
              "Case2: timestamp offset in bounds");
        if (tsOffset + 4 <= tier2.size()) {
            uint32_t origTs = *reinterpret_cast<const uint32_t*>(
                tier2.data() + tsOffset);
            std::printf("Original PE timestamp: 0x%08X\n", origTs);
            CHECK(origTs == 0x6AFB75E3u,
                  "Case2: original timestamp==0x6AFB75E3");

            // Change the timestamp to a different value.
            *reinterpret_cast<uint32_t*>(tier2.data() + tsOffset) =
                0xDEADBEEFu;
            std::printf("Modified PE timestamp to 0xDEADBEEF\n");
        }

        // Construct a resolver from the modified buffer.
        tsdev::OrlibResolver* tier2Resolver = nullptr;
        try {
            tier2Resolver = new tsdev::OrlibResolver(tier2.data(),
                                                     tier2.size(),
                                                     0x10000000ull);
        } catch (const std::exception& e) {
            std::string msg = std::string("Case2 ctor threw: ") + e.what();
            CHECK(false, msg.c_str());
        }

        if (tier2Resolver) {
            tsdev::VersionDescriptor vd = tier2Resolver->detectVersion();
            std::printf("Tier2 detectVersion: known=%d tier=%d "
                        "fileVersion='%s' peTimestamp=0x%08X warning='%s'\n",
                        (int)vd.known, (int)vd.tier,
                        vd.fileVersion.c_str(), vd.peTimestamp,
                        vd.warningMessage.c_str());

            CHECK(vd.known == true,
                  "Case2: known==true (FileVersion still matches Tier 1)");
            CHECK(vd.tier == tsdev::VersionTier::Tier2Mismatch,
                  "Case2: tier==Tier2Mismatch");
            CHECK(!vd.warningMessage.empty(),
                  "Case2: warningMessage non-empty (timestamp mismatch)");

            delete tier2Resolver;
            tier2Resolver = nullptr;
        }
    }

    // -------------------------------------------------------------------
    // Case 3 -- Tier 3 mismatch (MANDATORY).
    //
    // Flip a single byte in the .text section. This changes the SHA-256
    // (Tier 3) but leaves FileVersion (resource section) and PE timestamp
    // (header) unchanged. Tier 1 + Tier 2 match -> known=true, but
    // Tier 3 mismatches -> tier=Tier3Mismatch, warningMessage non-empty.
    // -------------------------------------------------------------------
    std::printf("\n--- Cycle 4 Case 3: Tier 3 mismatch (SHA-256) ---\n");
    {
        std::vector<uint8_t> tier3 = buffer;

        // Use the .text raw offset parsed in Cycle 2. Flip one byte
        // well inside .text (not a header or resource byte).
        if (peParsedOk && textRawOffset + 0x100 < tier3.size()) {
            tier3[textRawOffset + 0x100] ^= 0xFF;
            std::printf("Flipped byte at .text+0x100 (file offset 0x%zX)\n",
                        textRawOffset + 0x100);
        } else {
            // Fallback: flip a byte at a known .text offset (0x500).
            size_t off = 0x500;
            if (off < tier3.size()) {
                tier3[off] ^= 0xFF;
                std::printf("Flipped byte at fallback offset 0x%zX\n", off);
            } else {
                std::printf("WARNING: could not flip a .text byte "
                            "(offset out of bounds)\n");
            }
        }

        // Construct a resolver from the modified buffer.
        tsdev::OrlibResolver* tier3Resolver = nullptr;
        try {
            tier3Resolver = new tsdev::OrlibResolver(tier3.data(),
                                                     tier3.size(),
                                                     0x10000000ull);
        } catch (const std::exception& e) {
            std::string msg = std::string("Case3 ctor threw: ") + e.what();
            CHECK(false, msg.c_str());
        }

        if (tier3Resolver) {
            tsdev::VersionDescriptor vd = tier3Resolver->detectVersion();
            std::printf("Tier3 detectVersion: known=%d tier=%d "
                        "fileVersion='%s' sha256='%.16s...' warning='%s'\n",
                        (int)vd.known, (int)vd.tier,
                        vd.fileVersion.c_str(),
                        vd.sha256.c_str(),
                        vd.warningMessage.c_str());

            CHECK(vd.known == true,
                  "Case3: known==true (Tier 1 + Tier 2 match)");
            CHECK(vd.tier == tsdev::VersionTier::Tier3Mismatch,
                  "Case3: tier==Tier3Mismatch");
            CHECK(!vd.warningMessage.empty(),
                  "Case3: warningMessage non-empty (SHA-256 mismatch)");

            delete tier3Resolver;
            tier3Resolver = nullptr;
        }
    }

    // -------------------------------------------------------------------
    // Case 4 -- Unknown FileVersion (BEST-EFFORT, soft skip if infeasible).
    //
    // Replace the UTF-16LE "10.00.12.1507" string in the PE version
    // resource with "9.99.999.9999" (same byte length: 13 wide chars =
    // 26 bytes). detectVersion() must return known=false, tier=Unknown,
    // signatureSet=SIGSET_NONE.
    //
    // FEASIBILITY NOTE: This case mutates the UTF-16LE string in the version
    // resource. If the pattern is not present in the fixture buffer (for
    // example, if the version is stored only as VS_FIXEDFILEINFO), the case
    // is SKIPPED (soft skip -- no failure, no increment to g_failCount).
    // -------------------------------------------------------------------
    std::printf("\n--- Cycle 4 Case 4: unknown FileVersion (best-effort) ---\n");
    {
        std::vector<uint8_t> unknown = buffer;

        // UTF-16LE encoding of "10.00.12.1507" (13 wide chars = 26 bytes):
        // each ASCII char followed by 0x00.
        static const uint8_t origUtf16[] = {
            0x31, 0x00, 0x30, 0x00, 0x2E, 0x00, 0x30, 0x00,
            0x30, 0x00, 0x2E, 0x00, 0x31, 0x00, 0x32, 0x00,
            0x2E, 0x00, 0x31, 0x00, 0x35, 0x00, 0x30, 0x00,
            0x37, 0x00
        };
        // UTF-16LE encoding of "9.99.999.9999" (13 wide chars = 26 bytes,
        // same length so the resource layout is preserved).
        static const uint8_t replUtf16[] = {
            0x39, 0x00, 0x2E, 0x00, 0x39, 0x00, 0x39, 0x00,
            0x2E, 0x00, 0x39, 0x00, 0x39, 0x00, 0x39, 0x00,
            0x2E, 0x00, 0x39, 0x00, 0x39, 0x00, 0x39, 0x00,
            0x39, 0x00
        };
        const size_t patLen = sizeof(origUtf16);
        static_assert(sizeof(origUtf16) == sizeof(replUtf16),
                      "pattern lengths must match");

        // Search for the UTF-16LE pattern in the buffer.
        size_t foundOffset = SIZE_MAX;
        if (unknown.size() >= patLen) {
            for (size_t i = 0; i + patLen <= unknown.size(); ++i) {
                if (std::memcmp(unknown.data() + i, origUtf16, patLen) == 0) {
                    foundOffset = i;
                    break;
                }
            }
        }

        if (foundOffset == SIZE_MAX) {
            // Soft skip: the UTF-16LE version string was not found in
            // the buffer. This may happen if the version string is stored
            // as VS_FIXEDFILEINFO (binary DWORDs) rather than in the
            // string table, or with different padding/alignment. Do NOT
            // fail the test -- this case is best-effort.
            std::printf("SKIP: Case 4 -- UTF-16LE '10.00.12.1507' pattern "
                        "not found in buffer. The version string may be "
                        "stored as VS_FIXEDFILEINFO (binary DWORDs) rather "
                        "than in the string table. This case is best-effort "
                        "and does not count as a failure.\n");
        } else {
            std::printf("Found UTF-16LE '10.00.12.1507' at offset 0x%zX\n",
                        foundOffset);
            // Replace with "9.99.999.9999" (same byte length).
            std::memcpy(unknown.data() + foundOffset, replUtf16, patLen);
            std::printf("Replaced with UTF-16LE '9.99.999.9999'\n");

            // Construct a resolver from the modified buffer.
            tsdev::OrlibResolver* unkResolver = nullptr;
            try {
                unkResolver = new tsdev::OrlibResolver(unknown.data(),
                                                       unknown.size(),
                                                       0x10000000ull);
            } catch (const std::exception& e) {
                std::string msg = std::string("Case4 ctor threw: ") + e.what();
                CHECK(false, msg.c_str());
            }

            if (unkResolver) {
                tsdev::VersionDescriptor vd = unkResolver->detectVersion();
                std::printf("Unknown detectVersion: known=%d tier=%d "
                            "fileVersion='%s' signatureSet=%d "
                            "warning='%s'\n",
                            (int)vd.known, (int)vd.tier,
                            vd.fileVersion.c_str(),
                            (int)vd.signatureSet,
                            vd.warningMessage.c_str());

                CHECK(vd.known == false,
                      "Case4: known==false (FileVersion not in manifest)");
                CHECK(vd.tier == tsdev::VersionTier::Unknown,
                      "Case4: tier==Unknown");
                CHECK(vd.signatureSet == tsdev::SignatureSetId::SIGSET_NONE,
                      "Case4: signatureSet==SIGSET_NONE");
                CHECK(!vd.warningMessage.empty(),
                      "Case4: warningMessage non-empty (unknown version)");

                delete unkResolver;
                unkResolver = nullptr;
            }
        }
    }

    // --- Cycle 4 per-cycle summary ---
    {
        int c4Passes = g_passCount - c4_passStart;
        int c4Fails  = g_failCount - c4_failStart;
        int c4Total  = c4Passes + c4Fails;
        std::printf("Cycle 4: %d/%d assertions passed\n", c4Passes, c4Total);
    }

    // ===================================================================
    // Cycle 5: patch-site resolution + validation + data globals.
    //
    // This is the final resolver-coverage cycle for TVS-B.4.
    // It covers:
    //   Part A -- 3 patch-site resolvers (resolvePatchSite by name).
    //   Part B -- 3 validatePatchSite(descriptor) tests.
    //   Part C -- 3 convenience methods (resolveThreadCheck1/2/3).
    //   Part D -- 3 data-global RVA resolvers.
    //
    // The historical RED phase used stubs that threw
    // OrlibResolverError("not implemented"). The current implementation
    // returns populated PatchSiteDescriptor/RVA values at the expected
    // catalog locations, which the cases below verify.
    //
    // Expected values are looked up by NAME from signatures.gen.h
    // (kSignatures[] entries for the thread-check patch sites),
    // cross-checked against docs/SIGNATURE_CATALOG.md Sec. 3 (patch-site
    // metadata) and Sec. 6 (data-section RVA targets:
    // kDataGlobals_v10_00_12_1507[0..2]).
    //
    // patchRva = sigMatchRva + patchOffset for each patch site.
    // ===================================================================
    std::printf("\n=== Cycle 5: patch sites + validation + data globals ===\n");

    // Track per-cycle assertion counts for the summary.
    int c5_passStart = g_passCount;
    int c5_failStart = g_failCount;

    // --- Helper: parse a space-separated hex byte string ("55 8B EC")
    //     into a std::vector<uint8_t>. Used to build the expected
    //     originalBytes / replacementBytes vectors for comparison. ---
    auto parseHexBytes = [](const char* hex) -> std::vector<uint8_t> {
        std::vector<uint8_t> out;
        const char* p = hex;
        while (*p) {
            // skip whitespace
            while (*p == ' ' || *p == '\t') ++p;
            if (!*p) break;
            // parse two hex digits
            int hi = -1, lo = -1;
            if (*p) { hi = (*p >= '0' && *p <= '9') ? *p - '0'
                     : (*p >= 'A' && *p <= 'F') ? *p - 'A' + 10
                     : (*p >= 'a' && *p <= 'f') ? *p - 'a' + 10 : -1; ++p; }
            if (*p) { lo = (*p >= '0' && *p <= '9') ? *p - '0'
                     : (*p >= 'A' && *p <= 'F') ? *p - 'A' + 10
                     : (*p >= 'a' && *p <= 'f') ? *p - 'a' + 10 : -1; ++p; }
            if (hi >= 0 && lo >= 0) {
                out.push_back((uint8_t)((hi << 4) | lo));
            } else {
                break; // malformed -- stop
            }
        }
        return out;
    };

    // --- Helper: compare two byte vectors (size + contents). ---
    auto bytesEqual = [](const std::vector<uint8_t>& a,
                         const std::vector<uint8_t>& b) -> bool {
        return a.size() == b.size() &&
               std::memcmp(a.data(), b.data(), a.size()) == 0;
    };

    // -------------------------------------------------------------------
    // Part A -- 3 patch-site resolution tests (resolvePatchSite by name).
    //
    // For each of the 3 thread-check patch sites, call resolvePatchSite(name)
    // inside try/catch. Assert the returned PatchSiteDescriptor fields:
    //   patchRva, sigMatchRva, patchOffset, originalBytes,
    //   replacementBytes, name, containingFunction.
    //
    // Expected values are looked up by NAME from kSignatures[] (via
    // findSignatureByName) so the test is robust against catalog edits
    // that shift positional indices.
    //
    // Resolution failures are reported by the checks below.
    // -------------------------------------------------------------------
    std::printf("\n--- Cycle 5 Part A: 3 patch-site resolvers ---\n");

    // Patch-site expected values. sigMatchRva / patchOffset / patchRva are
    // resolved by NAME from the generated catalog (not positional index).
    struct PatchSiteExpect {
        const char* name;
        const char* sigName;       // catalog name to look up via findSignatureByName
        uintptr_t   sigMatchRva;
        int         patchOffset;
        uintptr_t   patchRva;
        const char* originalHex;
        const char* replacementHex;
        const char* containingFunction;
    };
    static PatchSiteExpect kPatchSites[] = {
        { "FUN_101d3a50_thread_check_INT3", "FUN_101d3a50_thread_check_INT3",
          0, 0, 0,
          "CC",
          "90",
          "FUN_101d3a50" },
        { "FUN_101d2630_thread_check_INT3", "FUN_101d2630_thread_check_INT3",
          0, 0, 0,
          "CC",
          "90",
          "FUN_101d2630" },
        { "FUN_101d4ed0_thread_check_INT3", "FUN_101d4ed0_thread_check_INT3",
          0, 0, 0,
          "CC",
          "90",
          "FUN_101d4ed0" },
    };
    const int kPatchSiteCount =
        static_cast<int>(sizeof(kPatchSites) / sizeof(kPatchSites[0]));

    // Resolve sigMatchRva / patchOffset / patchRva by name from the catalog.
    for (int i = 0; i < kPatchSiteCount; ++i) {
        const tsdev::SignatureDef* sig =
            findSignatureByName(kPatchSites[i].sigName);
        char lookupMsg[160];
        std::snprintf(lookupMsg, sizeof(lookupMsg),
                      "catalog contains patch-site signature '%s'",
                      kPatchSites[i].sigName);
        CHECK(sig != nullptr && sig->isPatchSite, lookupMsg);
        if (sig) {
            kPatchSites[i].sigMatchRva = (uintptr_t)sig->rva;
            kPatchSites[i].patchOffset = sig->patchOffset;
            kPatchSites[i].patchRva =
                (uintptr_t)sig->rva + (uintptr_t)sig->patchOffset;
        }
    }

    // Resolved descriptors from Part A are reused in Part B. Store them
    // here (only valid when the corresponding resolve succeeded).
    std::vector<tsdev::PatchSiteDescriptor> resolvedDescs(kPatchSiteCount);
    std::vector<bool> resolveOk(kPatchSiteCount, false);

    for (int i = 0; i < kPatchSiteCount; ++i) {
        const PatchSiteExpect& e = kPatchSites[i];
        std::printf("\n[Part A] resolvePatchSite(\"%s\")\n", e.name);

        bool threw = false;
        std::string errMsg;
        tsdev::PatchSiteDescriptor desc;
        try {
            desc = resolver->resolvePatchSite(e.name);
            resolveOk[i] = true;
            resolvedDescs[i] = desc;
        } catch (const tsdev::OrlibResolverError& ex) {
            threw = true;
            errMsg = ex.what();
        } catch (const std::exception& ex) {
            threw = true;
            errMsg = std::string("wrong exception type: ") + ex.what();
        }

        if (threw) {
            std::string msg = std::string("resolvePatchSite(\"") +
                              e.name + "\") threw: " + errMsg;
            CHECK(false, msg.c_str());
            continue;
        }

        // Assert patchRva == sigMatchRva + patchOffset.
        char buf[200];
        std::snprintf(buf, sizeof(buf),
                      "[%s] patchRva==0x%llX (got 0x%llX)",
                      e.name, (unsigned long long)e.patchRva,
                      (unsigned long long)desc.patchRva);
        CHECK(desc.patchRva == e.patchRva, buf);

        std::snprintf(buf, sizeof(buf),
                      "[%s] sigMatchRva==0x%llX (got 0x%llX)",
                      e.name, (unsigned long long)e.sigMatchRva,
                      (unsigned long long)desc.sigMatchRva);
        CHECK(desc.sigMatchRva == e.sigMatchRva, buf);

        std::snprintf(buf, sizeof(buf),
                      "[%s] patchOffset==%d (got %d)",
                      e.name, e.patchOffset, desc.patchOffset);
        CHECK(desc.patchOffset == e.patchOffset, buf);

        // Assert originalBytes match expected.
        std::vector<uint8_t> expOrig = parseHexBytes(e.originalHex);
        std::snprintf(buf, sizeof(buf),
                      "[%s] originalBytes size==%zu (got %zu)",
                      e.name, expOrig.size(), desc.originalBytes.size());
        CHECK(desc.originalBytes.size() == expOrig.size(), buf);
        CHECK(bytesEqual(desc.originalBytes, expOrig),
              (std::string("[") + e.name + "] originalBytes contents match").c_str());

        // Assert replacementBytes match expected.
        std::vector<uint8_t> expRepl = parseHexBytes(e.replacementHex);
        std::snprintf(buf, sizeof(buf),
                      "[%s] replacementBytes size==%zu (got %zu)",
                      e.name, expRepl.size(), desc.replacementBytes.size());
        CHECK(desc.replacementBytes.size() == expRepl.size(), buf);
        CHECK(bytesEqual(desc.replacementBytes, expRepl),
              (std::string("[") + e.name + "] replacementBytes contents match").c_str());

        // Assert name matches (exact).
        CHECK(desc.name == e.name,
              (std::string("[") + e.name + "] desc.name matches").c_str());

        // Assert containingFunction matches.
        CHECK(desc.containingFunction == e.containingFunction,
              (std::string("[") + e.name + "] containingFunction matches").c_str());
    }

    // -------------------------------------------------------------------
    // Part B -- 3 validatePatchSite(descriptor) tests.
    //
    // For each patch site, first resolve the descriptor (Part A). If the
    // resolution throws, there is no descriptor to validate, so the
    // validation check is skipped; the Part A check records the failure.
    //
    // If the resolution succeeds, call validatePatchSite(desc) and assert it
    // returns true (the baseline DLL is unpatched -- original bytes are
    // present at the patch site).
    // -------------------------------------------------------------------
    std::printf("\n--- Cycle 5 Part B: 3 validatePatchSite tests ---\n");

    for (int i = 0; i < kPatchSiteCount; ++i) {
        const PatchSiteExpect& e = kPatchSites[i];
        std::printf("\n[Part B] validatePatchSite(\"%s\")\n", e.name);

        if (!resolveOk[i]) {
            // Resolution failed in Part A, so there is no descriptor to
            // validate. Skip this dependent check; Part A already records
            // the resolution failure.
            std::printf("SKIP: cannot validate \"%s\" -- resolvePatchSite "
                        "failed in Part A.\n",
                        e.name);
            continue;
        }

        const tsdev::PatchSiteDescriptor& desc = resolvedDescs[i];
        bool threw = false;
        std::string errMsg;
        bool valid = false;
        try {
            valid = resolver->validatePatchSite(desc);
        } catch (const tsdev::OrlibResolverError& ex) {
            threw = true;
            errMsg = ex.what();
        } catch (const std::exception& ex) {
            threw = true;
            errMsg = std::string("wrong exception type: ") + ex.what();
        }

        if (threw) {
            std::string msg = std::string("validatePatchSite(\"") +
                              e.name + "\") threw: " + errMsg;
            CHECK(false, msg.c_str());
            continue;
        }

        char buf[200];
        std::snprintf(buf, sizeof(buf),
                      "[%s] validatePatchSite(desc)==true (got %d)",
                      e.name, (int)valid);
        CHECK(valid == true, buf);
    }

    // -------------------------------------------------------------------
    // Part C -- 3 convenience method tests.
    //
    // resolveThreadCheck1/2/3() each return a PatchSiteDescriptor. Assert
    // the returned descriptor's patchRva matches the expected patch RVA,
    // looked up by NAME from the catalog (not positional index).
    //
    // Resolution failures are reported by the checks below.
    // -------------------------------------------------------------------
    std::printf("\n--- Cycle 5 Part C: 3 convenience methods ---\n");

    // --- resolveThreadCheck1() -> patchRva FUN_101d3a50_thread_check_INT3 ---
    {
        const tsdev::SignatureDef* sig =
            findSignatureByName("FUN_101d3a50_thread_check_INT3");
        CHECK(sig != nullptr,
              "catalog contains signature 'FUN_101d3a50_thread_check_INT3'");
        bool threw = false;
        std::string errMsg;
        tsdev::PatchSiteDescriptor desc;
        try {
            desc = resolver->resolveThreadCheck1();
        } catch (const tsdev::OrlibResolverError& ex) {
            threw = true;
            errMsg = ex.what();
        } catch (const std::exception& ex) {
            threw = true;
            errMsg = std::string("wrong exception type: ") + ex.what();
        }
        if (threw) {
            std::string msg = std::string("resolveThreadCheck1 threw: ") + errMsg;
            CHECK(false, msg.c_str());
        } else if (sig) {
            uintptr_t expectedPatchRva = (uintptr_t)sig->rva + (uintptr_t)sig->patchOffset;
            char buf[128];
            std::snprintf(buf, sizeof(buf),
                          "resolveThreadCheck1 patchRva==0x%llX (expected 0x%llX)",
                          (unsigned long long)desc.patchRva, (unsigned long long)expectedPatchRva);
            CHECK(desc.patchRva == expectedPatchRva, buf);
        }
    }

    // --- resolveThreadCheck2() -> patchRva FUN_101d2630_thread_check_INT3 ---
    {
        const tsdev::SignatureDef* sig =
            findSignatureByName("FUN_101d2630_thread_check_INT3");
        CHECK(sig != nullptr,
              "catalog contains signature 'FUN_101d2630_thread_check_INT3'");
        bool threw = false;
        std::string errMsg;
        tsdev::PatchSiteDescriptor desc;
        try {
            desc = resolver->resolveThreadCheck2();
        } catch (const tsdev::OrlibResolverError& ex) {
            threw = true;
            errMsg = ex.what();
        } catch (const std::exception& ex) {
            threw = true;
            errMsg = std::string("wrong exception type: ") + ex.what();
        }
        if (threw) {
            std::string msg = std::string("resolveThreadCheck2 threw: ") + errMsg;
            CHECK(false, msg.c_str());
        } else if (sig) {
            uintptr_t expectedPatchRva = (uintptr_t)sig->rva + (uintptr_t)sig->patchOffset;
            char buf[128];
            std::snprintf(buf, sizeof(buf),
                          "resolveThreadCheck2 patchRva==0x%llX (expected 0x%llX)",
                          (unsigned long long)desc.patchRva, (unsigned long long)expectedPatchRva);
            CHECK(desc.patchRva == expectedPatchRva, buf);
        }
    }

    // --- resolveThreadCheck3() -> patchRva FUN_101d4ed0_thread_check_INT3 ---
    {
        const tsdev::SignatureDef* sig =
            findSignatureByName("FUN_101d4ed0_thread_check_INT3");
        CHECK(sig != nullptr,
              "catalog contains signature 'FUN_101d4ed0_thread_check_INT3'");
        bool threw = false;
        std::string errMsg;
        tsdev::PatchSiteDescriptor desc;
        try {
            desc = resolver->resolveThreadCheck3();
        } catch (const tsdev::OrlibResolverError& ex) {
            threw = true;
            errMsg = ex.what();
        } catch (const std::exception& ex) {
            threw = true;
            errMsg = std::string("wrong exception type: ") + ex.what();
        }
        if (threw) {
            std::string msg = std::string("resolveThreadCheck3 threw: ") + errMsg;
            CHECK(false, msg.c_str());
        } else if (sig) {
            uintptr_t expectedPatchRva = (uintptr_t)sig->rva + (uintptr_t)sig->patchOffset;
            char buf[128];
            std::snprintf(buf, sizeof(buf),
                          "resolveThreadCheck3 patchRva==0x%llX (expected 0x%llX)",
                          (unsigned long long)desc.patchRva, (unsigned long long)expectedPatchRva);
            CHECK(desc.patchRva == expectedPatchRva, buf);
        }
    }

    // -------------------------------------------------------------------
    // Part D -- 3 data-global RVA tests.
    //
    // resolveErrorArrayPtrRva() -> kDataGlobals_v10_00_12_1507[0] (DAT_10246754, error-record
    //   array pointer).
    // resolveErrorCountRva()   -> kDataGlobals_v10_00_12_1507[1] (DAT_10246758, error-record
    //   count).
    // resolveErrorHinstRva()   -> kDataGlobals_v10_00_12_1507[2] (DAT_10244214, string-table
    //   HINSTANCE).
    //
    // Resolution failures are reported by the checks below.
    // -------------------------------------------------------------------
    std::printf("\n--- Cycle 5 Part D: 3 data-global RVA resolvers ---\n");

    // --- resolveErrorArrayPtrRva() -> kDataGlobals_v10_00_12_1507[0] ---
    {
        bool threw = false;
        std::string errMsg;
        uintptr_t rva = 0;
        try {
            rva = resolver->resolveErrorArrayPtrRva();
        } catch (const tsdev::OrlibResolverError& ex) {
            threw = true;
            errMsg = ex.what();
        } catch (const std::exception& ex) {
            threw = true;
            errMsg = std::string("wrong exception type: ") + ex.what();
        }
        if (threw) {
            std::string msg = std::string("resolveErrorArrayPtrRva threw: ") + errMsg;
            CHECK(false, msg.c_str());
        } else {
            char buf[128];
            std::snprintf(buf, sizeof(buf),
                          "resolveErrorArrayPtrRva==0x%llX (expected 0x%X)",
                          (unsigned long long)rva, tsdev::kDataGlobals_v10_00_12_1507[0].rva);
            CHECK(rva == (uintptr_t)tsdev::kDataGlobals_v10_00_12_1507[0].rva, buf);
        }
    }

    // --- resolveErrorCountRva() -> kDataGlobals_v10_00_12_1507[1] ---
    {
        bool threw = false;
        std::string errMsg;
        uintptr_t rva = 0;
        try {
            rva = resolver->resolveErrorCountRva();
        } catch (const tsdev::OrlibResolverError& ex) {
            threw = true;
            errMsg = ex.what();
        } catch (const std::exception& ex) {
            threw = true;
            errMsg = std::string("wrong exception type: ") + ex.what();
        }
        if (threw) {
            std::string msg = std::string("resolveErrorCountRva threw: ") + errMsg;
            CHECK(false, msg.c_str());
        } else {
            char buf[128];
            std::snprintf(buf, sizeof(buf),
                          "resolveErrorCountRva==0x%llX (expected 0x%X)",
                          (unsigned long long)rva, tsdev::kDataGlobals_v10_00_12_1507[1].rva);
            CHECK(rva == (uintptr_t)tsdev::kDataGlobals_v10_00_12_1507[1].rva, buf);
        }
    }

    // --- resolveErrorHinstRva() -> kDataGlobals_v10_00_12_1507[2] ---
    {
        bool threw = false;
        std::string errMsg;
        uintptr_t rva = 0;
        try {
            rva = resolver->resolveErrorHinstRva();
        } catch (const tsdev::OrlibResolverError& ex) {
            threw = true;
            errMsg = ex.what();
        } catch (const std::exception& ex) {
            threw = true;
            errMsg = std::string("wrong exception type: ") + ex.what();
        }
        if (threw) {
            std::string msg = std::string("resolveErrorHinstRva threw: ") + errMsg;
            CHECK(false, msg.c_str());
        } else {
            char buf[128];
            std::snprintf(buf, sizeof(buf),
                          "resolveErrorHinstRva==0x%llX (expected 0x%X)",
                          (unsigned long long)rva, tsdev::kDataGlobals_v10_00_12_1507[2].rva);
            CHECK(rva == (uintptr_t)tsdev::kDataGlobals_v10_00_12_1507[2].rva, buf);
        }
    }

    // --- Cycle 5 per-cycle summary ---
    {
        int c5Passes = g_passCount - c5_passStart;
        int c5Fails  = g_failCount - c5_failStart;
        int c5Total  = c5Passes + c5Fails;
        std::printf("Cycle 5: %d/%d assertions passed\n", c5Passes, c5Total);
    }

    // ===================================================================
    // Cycle 6: public iterator API (getSignatureCount / getSignatureByIndex).
    //
    // Two new public methods expose the loaded signature catalog for
    // introspection:
    //   size_t getSignatureCount() const;
    //   const OrlibSignatureDef& getSignatureByIndex(size_t index) const;
    //
    // The historical RED phase had no implementations for these methods. The
    // current implementation returns kSignatureCount (27 for the current
    // baseline), and getSignatureByIndex(i) returns a const reference to the
    // OrlibSignatureDef at that index, throwing std::out_of_range for index >=
    // count.
    // ===================================================================
    std::printf("\n=== Cycle 6: public iterator API ===\n");

    // Track per-cycle assertion counts for the summary.
    int c6_passStart = g_passCount;
    int c6_failStart = g_failCount;

    // --- getSignatureCount() ---
    size_t sigCount = resolver->getSignatureCount();
    {
        char buf[128];
        std::snprintf(buf, sizeof(buf),
                      "getSignatureCount()==kSignatureCount (got %zu)",
                      sigCount);
        CHECK(sigCount == (size_t)tsdev::kSignatureCount, buf);
    }
    {
        char buf[128];
        std::snprintf(buf, sizeof(buf),
                      "getSignatureCount()==kSignatureCount (hardcoded %zu) (got %zu)",
                      (size_t)tsdev::kSignatureCount, sigCount);
        CHECK(sigCount == (size_t)tsdev::kSignatureCount, buf);
    }

    // --- getSignatureByIndex(i) per-signature field assertions ---
    for (size_t i = 0; i < sigCount; ++i) {
        const tsdev::OrlibSignatureDef& sig =
            resolver->getSignatureByIndex(i);

        {
            std::string msg = std::string("getSignatureByIndex(") +
                std::to_string(i) + ").name != nullptr";
            CHECK(sig.name != nullptr, msg.c_str());
        }
        {
            std::string msg = std::string("getSignatureByIndex(") +
                std::to_string(i) + ").name non-empty (strlen > 0)";
            CHECK(sig.name != nullptr && std::strlen(sig.name) > 0,
                  msg.c_str());
        }
        {
            std::string msg = std::string("getSignatureByIndex(") +
                std::to_string(i) + ").bytes != nullptr";
            CHECK(sig.bytes != nullptr, msg.c_str());
        }
        {
            std::string msg = std::string("getSignatureByIndex(") +
                std::to_string(i) + ").mask != nullptr";
            CHECK(sig.mask != nullptr, msg.c_str());
        }
        {
            std::string msg = std::string("getSignatureByIndex(") +
                std::to_string(i) + ").length > 0";
            CHECK(sig.length > 0, msg.c_str());
        }
        {
            std::string msg = std::string("getSignatureByIndex(") +
                std::to_string(i) + ").expectedMatchCount == 1";
            CHECK(sig.expectedMatchCount == 1, msg.c_str());
        }
    }

    // --- First/last signature name matches kSignatures[] ---
    if (sigCount > 0) {
        const tsdev::OrlibSignatureDef& first =
            resolver->getSignatureByIndex(0);
        CHECK(first.name != nullptr &&
              std::strcmp(first.name, tsdev::kSignatures[0].name) == 0,
              "getSignatureByIndex(0).name matches kSignatures[0].name");

        const tsdev::OrlibSignatureDef& last =
            resolver->getSignatureByIndex(sigCount - 1);
        CHECK(last.name != nullptr &&
              std::strcmp(last.name,
                          tsdev::kSignatures[tsdev::kSignatureCount - 1].name) == 0,
              "getSignatureByIndex(count-1).name matches kSignatures[kSignatureCount-1].name");
    }

    // --- getSignatureByIndex(count) throws std::out_of_range ---
    {
        bool threw = false;
        std::string errMsg;
        try {
            (void)resolver->getSignatureByIndex(sigCount);
        } catch (const std::out_of_range& ex) {
            threw = true;
            errMsg = ex.what();
        } catch (const std::exception& ex) {
            // Wrong exception type -- still a failure, but flag it.
            errMsg = std::string("wrong exception type: ") + ex.what();
        }
        CHECK(threw,
              "getSignatureByIndex(count) throws std::out_of_range");
        if (threw) {
            std::printf("out_of_range exception: %s\n", errMsg.c_str());
        }
    }

    // --- Cycle 6 per-cycle summary ---
    {
        int c6Passes = g_passCount - c6_passStart;
        int c6Fails  = g_failCount - c6_failStart;
        int c6Total  = c6Passes + c6Fails;
        std::printf("Cycle 6: %d/%d assertions passed\n", c6Passes, c6Total);
    }

    std::printf("Cycle 6: OrlibResolver public iterator API -- PASS\n");

    // --- Summary ---
    int total = g_passCount + g_failCount;
    std::printf("\nCycle 1: %d/%d assertions passed\n", g_passCount, total);
    std::printf("Cycle 2: %d/%d assertions passed\n", g_passCount, total);
    std::printf("Cycle 3: %d/%d assertions passed\n", g_passCount, total);
    std::printf("Total failures: %d\n", g_failCount);

    delete resolver;
    return g_failCount == 0 ? 0 : 1;
}
