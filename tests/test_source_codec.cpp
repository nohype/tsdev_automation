// test_source_codec.cpp
//
// Unit test for src/source_codec.{h,cpp} -- the EasyLanguage source-text
// encoding boundary. Pure Win32 + standard C++; NO TradeStation / orlib20
// dependency (RequiresTs = false).
//
// Coverage:
//   A. validateSourceBytes -- UTF-8 strictness
//      1. pure ASCII valid (empty included -- the "empty file" contract
//         lives in the CLI input layer, not the codec)
//      2. the incident sequence C2 B4 (U+00B4 acute accent) valid
//      3. valid 3-byte and 4-byte sequences
//      4. lone continuation byte 0xB4 (the legacy Windows-1252 acute
//         accent encoding) invalid at the right offset
//      5. stray continuation 0x80 at offset 0
//      6. 0xC0/0xC1 overlong lead bytes invalid
//      7. overlong 3-byte (E0 80 ..) invalid
//      8. surrogate encoding (ED A0 80) invalid
//      9. out-of-range 4-byte (F4 90 .. > U+10FFFF) invalid
//     10. 0xF5-0xFF invalid
//     11. truncated multibyte sequence at end of input invalid, reported
//         at the lead byte (never confused with the end-of-input valid
//         sentinel -- the regression this ordering fixes)
//     12. truncated sequence at exact end-of-input length (C2 as final
//         byte) -- the exact ambiguity case
//     13. invalid byte deep in a valid prefix reports the exact offset
//   B. validateSourceBytes -- the 65535 (0xFFFF) orlib20 round-trip guard
//     14. 65534 ASCII bytes valid
//     15. exactly 65535 ASCII bytes rejected with
//         UnsupportedPayloadLength
//     16. 65536 ASCII bytes valid
//     17. exactly-65535 input that is ALSO invalid UTF-8 reports
//         InvalidUtf8 (validity is decided first -- the length rule only
//         has meaning for text that can be represented at all)
//     18. multibyte content length check is BYTES not characters:
//         65533 ASCII + one C2 B4 (2 bytes, 1 char) == 65535 bytes total
//         rejected
//   C. utf8ToWideStrict -- the save-path decode
//     19. C2 B4 decodes to ONE wchar (U+00B4), not the two chars the
//         former CP_ACP conversion produced -- the core regression pin
//     20. ASCII round-trips
//     21. 4-byte sequence decodes to a surrogate PAIR (2 wchars)
//     22. invalid input returns false and leaves outWide untouched
//     23. empty input valid, empty output
//     24. full round-trip byte-exactness: for a mixed valid input,
//         decode to wide then re-encode to UTF-8 reproduces the input
//         bytes exactly (the exactness premise of the length guard)
//   D. EDIT-control fidelity assumptions (the platform facts the codec
//      design relies on -- probe-verified during the incident analysis,
//      pinned here against platform regression)
//     25. CRLF / lone-LF / lone-CR / control chars round-trip verbatim
//         through SetWindowTextW + WM_GETTEXT on a multiline EDIT
//     26. a 65,533-char text round-trips verbatim (the default
//         EM_LIMITTEXT default (32767 chars) does NOT truncate SetWindowTextW)
//
// Exit code: 0 on success, nonzero on failure.

#include "../src/source_codec.h"

#include <cstdio>
#include <string>
#include <windows.h>

using namespace tsdev;

namespace {

int g_failCount = 0;
int g_passCount = 0;

#define CHECK(cond, msg) do {                                      \
    if (!(cond)) {                                                 \
        std::fprintf(stderr, "FAIL: %s (line %d)\n", msg, __LINE__); \
        g_failCount++;                                             \
    } else {                                                       \
        std::printf("PASS: %s\n", msg);                            \
        g_passCount++;                                             \
    }                                                              \
} while(0)

// Re-encode wide text to UTF-8 the same way orlib20 does on save
// (WideCharToMultiByte CP_UTF8) -- used by the round-trip exactness check.
std::string wideToUtf8(const std::wstring& w) {
    if (w.empty()) return std::string();
    int len = WideCharToMultiByte(CP_UTF8, 0, w.c_str(),
                                  static_cast<int>(w.size()),
                                  nullptr, 0, nullptr, nullptr);
    std::string out(len, '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.c_str(), static_cast<int>(w.size()),
                        &out[0], len, nullptr, nullptr);
    return out;
}

// Set `input` into a fresh hidden multiline EDIT control and read it back
// with WM_GETTEXT -- mirroring what orlib20's save path sees. Returns true
// when the read-back text is identical to the input.
bool editRoundTripsVerbatim(const std::wstring& input) {
    HWND hParent = CreateWindowW(L"STATIC", L"", WS_POPUP,
                                 0, 0, 100, 100, HWND_MESSAGE,
                                 nullptr, nullptr, nullptr);
    HWND hEdit = CreateWindowW(L"EDIT", L"",
                               WS_CHILD | ES_MULTILINE | ES_AUTOVSCROLL,
                               0, 0, 100, 100, hParent,
                               nullptr, nullptr, nullptr);
    if (!hEdit) {
        if (hParent) DestroyWindow(hParent);
        return false;
    }
    SetWindowTextW(hEdit, input.c_str());
    int wideLen = static_cast<int>(SendMessageW(hEdit, WM_GETTEXTLENGTH, 0, 0));
    std::wstring back(static_cast<size_t>(wideLen) + 1, L'\0');
    int got = static_cast<int>(SendMessageW(
        hEdit, WM_GETTEXT, wideLen + 1, reinterpret_cast<LPARAM>(&back[0])));
    back.resize(static_cast<size_t>(got));
    const bool exact = (back == input);
    DestroyWindow(hEdit);
    if (hParent) DestroyWindow(hParent);
    return exact;
}

}  // namespace

int main() {
    std::printf("=== test_source_codec ===\n");

    // --- A. UTF-8 strictness -------------------------------------------
    {
        SourceValidation v = validateSourceBytes("");
        CHECK(v.valid(), "A1: empty input is valid UTF-8 (codec-level)");
    }
    {
        SourceValidation v = validateSourceBytes(
            "Buy next bar at Market;\r\n");
        CHECK(v.valid(), "A1b: pure ASCII valid");
    }
    {
        // The incident sequence: UTF-8 C2 B4 == U+00B4 (acute accent).
        const std::string s = "{ author\xC2\xB4s x }\r\n";
        SourceValidation v = validateSourceBytes(s);
        CHECK(v.valid(), "A2: C2 B4 (U+00B4) valid");
    }
    {
        // Valid 3-byte (U+20AC euro) + 4-byte (U+1F600) sequences.
        const std::string s = "a\xE2\x82\xAC" "b\xF0\x9F\x98\x80" "c";
        SourceValidation v = validateSourceBytes(s);
        CHECK(v.valid(), "A3: valid 3-byte + 4-byte sequences valid");
    }
    {
        // Embedded NUL: valid UTF-8 (U+0000) but cannot round-trip through
        // the NUL-terminated EDIT control -- rejected at its offset.
        const std::string s = std::string("ab\0cd", 5);
        SourceValidation v = validateSourceBytes(s);
        CHECK(!v.valid(), "N1: embedded NUL rejected");
        CHECK(v.error == SourceValidationError::EmbeddedNul,
              "N1b: NUL verdict is EmbeddedNul");
        CHECK(v.byteOffset == 2, "N1c: NUL offset reported exactly");
        CHECK(v.message.find("NUL") != std::string::npos,
              "N1d: NUL message names the cause");
    }
    {
        const std::string s = std::string("\0ab", 3);
        SourceValidation v = validateSourceBytes(s);
        CHECK(!v.valid() && v.byteOffset == 0,
              "N2: leading NUL rejected at offset 0");
    }
    {
        // Invalid UTF-8 takes precedence over NUL when it comes first.
        const std::string s = std::string("\xB4" "a\0b", 4);
        SourceValidation v = validateSourceBytes(s);
        CHECK(v.error == SourceValidationError::InvalidUtf8,
              "N3: invalid UTF-8 precedes NUL verdict when earlier");
    }
    {
        // Legacy Windows-1252 acute accent: single byte 0xB4 is NOT valid
        // UTF-8. This is the loud-rejection case for legacy ANSI files.
        // Layout: '{ '=0-1, "author"=2-7, 0xB4=8, so the offset is 8.
        const std::string s = "{ author\xB4" "s x }\r\n";
        SourceValidation v = validateSourceBytes(s);
        CHECK(!v.valid() &&
              v.error == SourceValidationError::InvalidUtf8,
              "A4: lone 0xB4 rejected as InvalidUtf8");
        CHECK(v.byteOffset == 8, "A4b: lone 0xB4 offset is 8");
    }
    {
        const std::string s(1, '\x80');
        SourceValidation v = validateSourceBytes(s);
        CHECK(!v.valid() && v.byteOffset == 0,
              "A5: stray continuation 0x80 at offset 0");
    }
    {
        for (unsigned char lead : {(unsigned char)0xC0, (unsigned char)0xC1}) {
            std::string s;
            s.push_back(static_cast<char>(lead));
            s.push_back('\x80');
            SourceValidation v = validateSourceBytes(s);
            CHECK(!v.valid() && v.byteOffset == 0,
                  lead == 0xC0 ? "A6: 0xC0 overlong lead invalid"
                               : "A6b: 0xC1 overlong lead invalid");
        }
    }
    {
        // E0 80 80 is an overlong 3-byte encoding -- invalid.
        const std::string s = "\xE0\x80\x80";
        SourceValidation v = validateSourceBytes(s);
        CHECK(!v.valid() && v.byteOffset == 0,
              "A7: E0 80 overlong-3 invalid at the lead offset 0");
    }
    {
        // ED A0 80 encodes surrogate U+D800 -- invalid.
        const std::string s = "\xED\xA0\x80";
        SourceValidation v = validateSourceBytes(s);
        CHECK(!v.valid() && v.byteOffset == 0,
              "A8: ED A0 surrogate invalid at the lead offset 0");
    }
    {
        // ED 9F BF is U+D7FF -- the last valid codepoint before the
        // surrogate range. Must be ACCEPTED (boundary precision).
        const std::string s = "\xED\x9F\xBF";
        SourceValidation v = validateSourceBytes(s);
        CHECK(v.valid(), "A8b: ED 9F BF (U+D7FF) valid");
    }
    {
        // EE 80 80 is U+E000 -- first valid codepoint after surrogates.
        const std::string s = "\xEE\x80\x80";
        SourceValidation v = validateSourceBytes(s);
        CHECK(v.valid(), "A8c: EE 80 80 (U+E000) valid");
    }
    {
        // F4 90 80 80 would be U+110000 -- out of range.
        const std::string s = "\xF4\x90\x80\x80";
        SourceValidation v = validateSourceBytes(s);
        CHECK(!v.valid() && v.byteOffset == 0,
              "A9: F4 90 out-of-range invalid at the lead offset 0");
    }
    {
        // F4 8F BF BF is U+10FFFF -- the valid ceiling. Must be ACCEPTED.
        const std::string s = "\xF0\x9F\x98\x80";  // sanity baseline
        CHECK(validateSourceBytes(s).valid(), "A9b: U+1F600 valid");
        const std::string ceil = "\xF4\x8F\xBF\xBF";
        CHECK(validateSourceBytes(ceil).valid(), "A9c: U+10FFFF valid");
    }
    {
        const std::string s = "\xF5\x80\x80\x80";
        SourceValidation v = validateSourceBytes(s);
        CHECK(!v.valid() && v.byteOffset == 0, "A10: 0xF5 invalid");
    }
    {
        // Truncated 3-byte sequence mid-string: lead E2 then one
        // continuation then end.
        const std::string s = std::string("ab\xE2\x82", 4);
        SourceValidation v = validateSourceBytes(s);
        CHECK(!v.valid() && v.error == SourceValidationError::InvalidUtf8,
              "A11: truncated 3-byte sequence invalid");
        // The lead byte of the incomplete sequence is at offset 2.
        CHECK(v.byteOffset == 2,
              "A11b: truncation reported at the lead byte offset");
    }
    {
        // THE ambiguity regression: input whose final byte is a 2-byte
        // lead. The truncated sequence's missing continuation would sit
        // at exactly size(), which must NOT be reported (that value is the
        // all-valid sentinel).
        const std::string s = std::string("ab\xC2", 3);
        SourceValidation v = validateSourceBytes(s);
        CHECK(!v.valid(), "A12: trailing bare lead byte invalid");
        CHECK(v.byteOffset == 2,
              "A12b: trailing bare lead reported at offset 2 (not size())");
    }
    {
        // Invalid byte deep in a valid prefix: offset must be exact.
        std::string s = "0123456789";
        s += "\xE2\x82\xAC";   // valid euro at 10..12
        s += "zz";
        s.push_back('\xFF');   // invalid at offset 15
        s += "tail";
        SourceValidation v = validateSourceBytes(s);
        CHECK(!v.valid() && v.byteOffset == 15,
              "A13: exact offset deep in a valid prefix");
    }

    // --- B. the 65535 orlib20 round-trip guard --------------------------
    {
        const std::string s(65534, 'a');
        CHECK(validateSourceBytes(s).valid(), "B14: 65534 bytes valid");
    }
    {
        const std::string s(65535, 'a');
        SourceValidation v = validateSourceBytes(s);
        CHECK(!v.valid() &&
              v.error == SourceValidationError::UnsupportedPayloadLength,
              "B15: exactly 65535 bytes rejected");
        CHECK(v.message.find("65535") != std::string::npos,
              "B15b: rejection message names the length");
    }
    {
        const std::string s(65536, 'a');
        CHECK(validateSourceBytes(s).valid(), "B16: 65536 bytes valid");
    }
    {
        // Exactly 65535 bytes that are ALSO invalid UTF-8: the encoding
        // verdict wins because the length rule is meaningless for text
        // that cannot be represented in the EDIT control at all.
        std::string s(65534, 'a');
        s.push_back('\xFF');
        SourceValidation v = validateSourceBytes(s);
        CHECK(!v.valid() &&
              v.error == SourceValidationError::InvalidUtf8,
              "B17: 65535 invalid-UTF-8 bytes report InvalidUtf8 first");
    }
    {
        // Length measured in BYTES, not characters: 65533 ASCII + one
        // C2 B4 pair == 65535 bytes (1 extra Unicode char). This is the
        // exact incident-file shape mirrored around the boundary.
        std::string s(65533, 'a');
        s += "\xC2\xB4";
        SourceValidation v = validateSourceBytes(s);
        CHECK(!v.valid() &&
              v.error == SourceValidationError::UnsupportedPayloadLength,
              "B18: 65533 ASCII + C2B4 == 65535 bytes rejected");
        // And the same content one byte shorter is fine.
        std::string s2(65532, 'a');
        s2 += "\xC2\xB4";
        CHECK(validateSourceBytes(s2).valid(),
              "B18b: 65534 bytes with C2B4 valid");
    }

    // --- C. utf8ToWideStrict --------------------------------------------
    {
        // THE core regression pin: UTF-8 C2 B4 must decode to exactly ONE
        // wchar (U+00B4). The former CP_ACP conversion produced TWO wchars
        // (U+00C2, U+00B4) -- the double-encoding that inflated the
        // incident file to the broken 65535-byte payload length.
        const std::string s = "\xC2\xB4";
        std::wstring w;
        CHECK(utf8ToWideStrict(s, w), "C19: C2 B4 decodes");
        CHECK(w.size() == 1 && w[0] == 0x00B4,
              "C19b: C2 B4 decodes to ONE wchar U+00B4");
    }
    {
        const std::string s = "abc\r\n";
        std::wstring w;
        CHECK(utf8ToWideStrict(s, w) && w == L"abc\r\n",
              "C20: ASCII round-trips");
    }
    {
        // U+1F600 -> surrogate pair (2 wchars).
        const std::string s = "\xF0\x9F\x98\x80";
        std::wstring w;
        CHECK(utf8ToWideStrict(s, w), "C21: 4-byte decodes");
        CHECK(w.size() == 2 && w[0] == 0xD83D && w[1] == 0xDE00,
              "C21b: U+1F600 decodes to a surrogate pair");
    }
    {
        std::wstring w = L"untouched";
        const std::string s = "\xFF";
        CHECK(!utf8ToWideStrict(s, w), "C22: invalid input returns false");
        CHECK(w == L"untouched", "C22b: outWide untouched on failure");
    }
    {
        std::wstring w = L"x";
        CHECK(utf8ToWideStrict("", w) && w.empty(), "C23: empty valid");
    }
    {
        // Byte-exactness premise of the length guard: mixed valid input
        // decoded to wide and re-encoded through the same CP_UTF8 path
        // orlib20 uses must reproduce the input bytes exactly.
        std::string s;
        s += "ascii\r\n";
        s += "\xC2\xB4";          // U+00B4 (2 bytes)
        s += "\xE2\x82\xAC";      // euro (3 bytes)
        s += "\xF0\x9F\x98\x80";  // U+1F600 (4 bytes)
        s += "lone\nlf\r";
        s += "\x01\x0B\x0C";      // control chars
        std::wstring w;
        CHECK(utf8ToWideStrict(s, w), "C24: mixed input decodes");
        const std::string back = wideToUtf8(w);
        CHECK(back == s,
              "C24b: UTF-8 -> UTF-16 -> UTF-8 is byte-exact");
    }

    // --- D. EDIT-control fidelity assumptions ---------------------------
    {
        CHECK(editRoundTripsVerbatim(L"line1\r\nline2\r\n"),
              "D25: CRLF round-trips verbatim");
        CHECK(editRoundTripsVerbatim(L"line1\nline2\n"),
              "D25b: lone LF round-trips verbatim");
        CHECK(editRoundTripsVerbatim(L"line1\rline2\r"),
              "D25c: lone CR round-trips verbatim");
        CHECK(editRoundTripsVerbatim(L"a\tb" L"\x01" L"c\r\n"),
              "D25d: tab + control chars round-trip verbatim");
        CHECK(editRoundTripsVerbatim(L"{ author\x00B4" L"s x }\r\n"),
              "D25e: non-ASCII U+00B4 round-trips verbatim");
    }
    {
        // 65,533 chars -- the incident file's length class. The default
        // EM_LIMITTEXT default (32767 chars) must NOT truncate SetWindowTextW content.
        std::wstring big;
        while (big.size() < 65533) {
            big += L"0123456789abcdef0123456789abcdef0123456789abcdef0123456\r\n";
        }
        big.resize(65533);
        CHECK(editRoundTripsVerbatim(big),
              "D26: 65533-char text round-trips verbatim");
    }

    std::printf("\n=== %d passed, %d failed ===\n", g_passCount, g_failCount);
    return g_failCount == 0 ? 0 : 1;
}
