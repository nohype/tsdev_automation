// source_codec.cpp -- see source_codec.h for the encoding-boundary contract.

#include "source_codec.h"

#include <windows.h>

namespace tsdev {

namespace {

// RFC-3629 strict UTF-8 validation. Returns the offset of the first byte
// that cannot be part of a well-formed sequence, or `size` when the whole
// input is valid. Rules enforced (no leniency beyond the standard):
//   - 0xC0/0xC1 never valid (overlong 2-byte forms)
//   - 0xE0 continuations restricted to 0xA0-0xBF (overlong 3-byte forms)
//   - 0xED continuations restricted to 0x80-0x9F (UTF-16 surrogates
//     U+D800-DFFF are not valid Unicode scalar values)
//   - 0xF0 continuations restricted to 0x90-0xBF (overlong 4-byte forms)
//   - 0xF4 continuations restricted to 0x80-0x8F (ceiling U+10FFFF)
//   - 0xF5-0xFF and stray continuation bytes (0x80-0xBF) never valid
//   - a truncated sequence at end-of-input is invalid at the offset of
//     the first missing continuation byte
size_t firstInvalidUtf8Offset(const std::string& s) {
    const size_t n = s.size();
    size_t i = 0;
    while (i < n) {
        const unsigned char c = static_cast<unsigned char>(s[i]);
        if (c <= 0x7F) { ++i; continue; }

        // Determine sequence length and the valid range for the FIRST
        // continuation byte (which carries the overlong/surrogate/range
        // restrictions). Remaining continuations are always 0x80-0xBF.
        size_t len = 0;
        unsigned char contLo = 0x80, contHi = 0xBF;
        if (c >= 0xC2 && c <= 0xDF) {
            len = 2;
        } else if (c == 0xE0) {
            len = 3; contLo = 0xA0;
        } else if ((c >= 0xE1 && c <= 0xEC) || c == 0xEE || c == 0xEF) {
            len = 3;
        } else if (c == 0xED) {
            len = 3; contHi = 0x9F;
        } else if (c == 0xF0) {
            len = 4; contLo = 0x90;
        } else if (c >= 0xF1 && c <= 0xF3) {
            len = 4;
        } else if (c == 0xF4) {
            len = 4; contHi = 0x8F;
        } else {
            return i;  // 0x80-0xC1 or 0xF5-0xFF can never start a sequence
        }

        for (size_t k = 1; k < len; ++k) {
            // Truncated at end of input: report the lead byte of the
            // incomplete sequence (the missing continuation has no
            // offset; returning end-of-input would be indistinguishable
            // from a fully valid string).
            if (i + k >= n) return i;
            const unsigned char cc = static_cast<unsigned char>(s[i + k]);
            const unsigned char lo = (k == 1) ? contLo : 0x80;
            const unsigned char hi = (k == 1) ? contHi : 0xBF;
            // Report the LEAD byte of the malformed sequence, not the
            // offending continuation: Python's strict decoder (the other
            // rejection layer) reports the lead byte too, so both layers
            // locate the same offset for the same file, and the lead byte
            // is the byte the user must fix (the continuation may be a
            // perfectly valid byte in the wrong position).
            if (cc < lo || cc > hi) return i;
        }
        i += len;
    }
    return n;
}

}  // namespace

SourceValidation validateSourceBytes(const std::string& source) {
    SourceValidation out;

    const size_t badAt = firstInvalidUtf8Offset(source);
    if (badAt != source.size()) {
        out.error = SourceValidationError::InvalidUtf8;
        out.byteOffset = badAt;
        out.message = "source is not valid UTF-8 (first invalid byte at "
                      "offset " + std::to_string(badAt) + "); EasyLanguage "
                      "source files must be UTF-8 encoded -- convert the "
                      "file to UTF-8 and retry";
        return out;
    }

    // NUL bytes are valid UTF-8 (U+0000) but cannot round-trip: the EDIT
    // control is populated with the NUL-terminated SetWindowTextW, so a
    // source with an embedded NUL would be silently truncated at the
    // first NUL -- the same class of silent content corruption this
    // module exists to eliminate. Reject it loudly at its offset.
    const size_t nulAt = source.find('\0');
    if (nulAt != std::string::npos) {
        out.error = SourceValidationError::EmbeddedNul;
        out.byteOffset = nulAt;
        out.message = "source contains a NUL byte at offset " +
                      std::to_string(nulAt) + "; NUL bytes cannot be "
                      "stored in EasyLanguage source (the editor control "
                      "is NUL-terminated) -- remove them and retry";
        return out;
    }
    // Length guard, exact-equality by design: the vendor defect triggers
    // only at 0xFFFF (probe-verified at 65534/65536/65537 round-tripping
    // fine). Because invalid UTF-8 was rejected above, strict
    // UTF-8 -> UTF-16 -> UTF-8 is byte-exact and the EDIT control stores
    // text verbatim (both probe-verified), so the input byte length IS
    // the payload length orlib20 will encrypt.
    if (source.size() == kOrlibBrokenPayloadLength) {
        out.error = SourceValidationError::UnsupportedPayloadLength;
        out.byteOffset = source.size();
        out.message = "source is exactly 65535 bytes; orlib20 cannot store "
                      "a source of exactly this length without corrupting "
                      "it (vendor encryption round-trip defect at 0xFFFF) "
                      "-- add or remove content to change the byte length "
                      "and retry";
        return out;
    }

    return out;
}

bool utf8ToWideStrict(const std::string& utf8, std::wstring& outWide) {
    if (utf8.empty()) {
        outWide.clear();
        return true;
    }
    const int inLen = static_cast<int>(utf8.size());
    int wideLen = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                      utf8.data(), inLen, nullptr, 0);
    if (wideLen <= 0) return false;
    std::wstring tmp(static_cast<size_t>(wideLen), L'\0');
    int written = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS,
                                      utf8.data(), inLen, &tmp[0], wideLen);
    if (written != wideLen) return false;
    outWide = std::move(tmp);
    return true;
}

}  // namespace tsdev
