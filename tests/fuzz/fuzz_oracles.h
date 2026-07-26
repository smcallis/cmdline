#pragma once

#include <cstddef>
#include <cstdio>
#include <string_view>

// Provides the checks both fuzz targets hold the library to.
//
// Every rule here is spelled out from the UTF-8 and control-code definitions
// rather than by calling the library, because an oracle sharing its rule with
// the code under test cannot fail when that rule is wrong. That has happened:
// an earlier version asked the library whether a byte was a control, and so
// could not see a C1 control written as two bytes passing through unescaped.
//
// One copy serves both targets so they cannot drift into disagreeing about what
// well-formed means.

namespace cmd_fuzz {

// Aborts when a claimed invariant does not hold. Assert is not used because a
// fuzzer should fail the same way in an optimized build.
inline void require(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "invariant failed: %s\n", what);
        __builtin_trap();
    }
}

// Returns the length a lead byte announces, or zero when no sequence may start
// with that byte, which covers both continuation bytes and the lead values
// UTF-8 leaves unused.
inline size_t announced_length(unsigned char lead) {
    if (lead < 0x80) {
        return 1;
    }

    if ((lead & 0xE0) == 0xC0) {
        return 2;
    }

    if ((lead & 0xF0) == 0xE0) {
        return 3;
    }

    if ((lead & 0xF8) == 0xF0) {
        return 4;
    }
    return 0;
}

// Returns the length of the well-formed sequence starting at `offset`, or zero
// when none does.
//
// A sequence is well-formed when its lead announces a length, that many bytes
// remain, each byte after the lead is a continuation, and the code point is
// spelled as briefly as it can be. Overlong forms, surrogates, and values past
// U+10FFFF are rejected because a terminal may render what they decode to.
inline size_t valid_sequence_length(std::string_view text, size_t offset) {
    const auto lead     = static_cast<unsigned char>(text[offset]);
    const size_t length = announced_length(lead);
    if (length == 0 || offset + length > text.size()) {
        return 0;
    }

    constexpr unsigned char kLeadMask[5] = {0, 0x7F, 0x1F, 0x0F, 0x07};
    char32_t code                        = lead & kLeadMask[length];
    for (size_t index = 1; index < length; ++index) {
        const auto byte = static_cast<unsigned char>(text[offset + index]);
        if ((byte & 0xC0) != 0x80) {
            return 0;
        }
        code = (code << 6) | (byte & 0x3F);
    }

    constexpr char32_t kSmallest[5] = {0, 0, 0x80, 0x800, 0x10000};
    if (code < kSmallest[length] || code > 0x10FFFF) {
        return 0;
    }

    if (code >= 0xD800 && code <= 0xDFFF) {
        return 0;
    }
    return length;
}

// Returns whether a well-formed sequence starts at `offset`.
inline bool sequence_is_valid_at(std::string_view text, size_t offset) {
    return valid_sequence_length(text, offset) != 0;
}

// Returns whether text is well-formed UTF-8 from end to end.
inline bool well_formed_utf8(std::string_view text) {
    size_t offset = 0;
    while (offset < text.size()) {
        const size_t length = valid_sequence_length(text, offset);
        if (length == 0) {
            return false;
        }
        offset += length;
    }
    return true;
}

// Returns whether text carries anything a terminal would act on.
//
// A byte below 0x20 or 0x7F always stands alone, since continuation bytes start
// at 0x80. A C1 control is matched as the two-byte pair that encodes it, which
// is the spelling a terminal in UTF-8 mode acts on rather than the bare byte it
// discards. A newline is the one control the diagnostics emit on purpose.
inline bool has_stray_control(std::string_view text) {
    for (size_t index = 0; index < text.size(); ++index) {
        const auto byte = static_cast<unsigned char>(text[index]);
        if (byte == '\n') {
            continue;
        }

        if (byte < 0x20 || byte == 0x7F) {
            return true;
        }

        if (byte == 0xC2 && index + 1 < text.size()) {
            const auto next = static_cast<unsigned char>(text[index + 1]);
            if (next >= 0x80 && next <= 0x9F) {
                return true;
            }
        }
    }
    return false;
}

}  // namespace cmd_fuzz
