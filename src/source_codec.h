// source_codec.h
//
// EasyLanguage source-text encoding boundary for the save path.
//
// THE CONTRACT (hard evidence; see docs/KNOWLEDGE_BASE.md):
//
//   orlib20 stores source text as UTF-8. On save it reads the hidden
//   Unicode EDIT control and converts UTF-16 -> UTF-8 with
//   WideCharToMultiByte(CP_UTF8) (0xFDE9) in FUN_101081c0. The CLI's input
//   source files are therefore UTF-8 (pure ASCII is a subset and needs no
//   action). Before this module existed, setSourceText() decoded those
//   UTF-8 bytes with MultiByteToWideChar(CP_ACP), double-encoding every
//   non-ASCII sequence (e.g. the UTF-8 bytes C2 B4 for U+00B4 became the
//   TWO characters U+00C2 U+00B4 under Windows-1252, re-encoding to four
//   UTF-8 bytes instead of two).
//
//   Round-trip exactness (probe-verified, tests pin it): a multiline EDIT
//   control round-trips SetWindowTextW/WM_GETTEXT content verbatim for
//   CRLF, lone LF, lone CR, control characters, and texts of 65k+ chars.
//   Strict UTF-8 -> UTF-16 -> UTF-8 is byte-exact for any well-formed
//   input, so the byte length orlib20 encrypts equals the input byte
//   length. Validation can therefore decide everything from the input
//   bytes alone.
//
//   orlib20 length-65535 vendor defect: _DoEncryption2@16 encrypts a
//   65535-byte (0xFFFF) payload with the normal type-2/3 algorithm, but
//   _DoDecryption2@16 special-cases length 0xFFFF (CMP EDX,0xFFFF /
//   JZ at 0x100fe731-0x100fe737) and diverts to a legacy rotation path
//   that does NOT invert the encryption. A source whose final UTF-8
//   payload is exactly 65535 bytes is stored undecryptable: get-source
//   and the compiler receive binary garbage. Lengths 65534/65536/65537
//   round-trip exactly (probe-verified against the production DLL).
//   There is no clean fix from outside the vendor DLL, so the save path
//   must REJECT exactly-65535-byte payloads loudly instead of writing
//   source that can never be read back.
//
// This module is pure conversion/validation logic: no orlib20, no
// warehouse, no filesystem. It is compiled into tsdev_lib so the library
// (saveSource funnel) and the CLI (input-time validation) share the exact
// same rules -- single source of truth.
//
// ASCII-only output contract: every produced message is plain ASCII so it
// survives every console code page (AGENTS.md mandatory rule).

#ifndef TSDEV_SOURCE_CODEC_H
#define TSDEV_SOURCE_CODEC_H

#include <cstddef>
#include <string>

namespace tsdev {

// The exact payload byte length that orlib20 cannot encrypt/decrypt
// round-trip (0xFFFF; see the header comment). Rejected loud and early.
constexpr size_t kOrlibBrokenPayloadLength = 65535;

enum class SourceValidationError {
    None,                     // source is acceptable for the save path
    InvalidUtf8,              // bytes are not RFC-3629 UTF-8
    EmbeddedNul,              // NUL byte: cannot round-trip through the
                              // NUL-terminated EDIT control (SetWindowTextW)
    UnsupportedPayloadLength  // exactly kOrlibBrokenPayloadLength bytes
};

struct SourceValidation {
    SourceValidationError error = SourceValidationError::None;
    size_t byteOffset = 0;  // InvalidUtf8 only: offset of the first byte
                            // that cannot start/continue a valid sequence
    std::string message;    // user-facing ASCII detail; empty when valid

    bool valid() const { return error == SourceValidationError::None; }
};

// Validate source bytes for the save path. Pure; no side effects.
//
// Order matters: UTF-8 validity is decided first because the payload
// length rule only has a well-defined meaning for text that can be
// represented in the EDIT control at all. Empty input is valid UTF-8 of
// length 0 and passes THIS check -- the separate "source file is empty"
// input contract lives in the CLI input paths, not here.
SourceValidation validateSourceBytes(const std::string& source);

// Strict UTF-8 -> UTF-16 conversion for the hidden EDIT control.
// Returns false without touching outWide when the input is not valid
// UTF-8 (MultiByteToWideChar CP_UTF8 + MB_ERR_INVALID_CHARS). Callers
// that ran validateSourceBytes() first can never see a failure here;
// the check is defense-in-depth at the encoding boundary itself.
bool utf8ToWideStrict(const std::string& utf8, std::wstring& outWide);

}  // namespace tsdev

#endif  // TSDEV_SOURCE_CODEC_H
