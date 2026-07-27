#pragma once

#include <array>
#include <cstddef>
#include <string_view>
#include <type_traits>
#include <utility>

// Provides small standalone constexpr helpers shared by the parser, checker,
// diagnostics, and runtime.

namespace cmd {

// Stores a string literal as a structural type for template arguments.
template <size_t kSize>
struct FixedString {
    char value[kSize]{};

    constexpr FixedString() = default;

    constexpr FixedString(const char (&text)[kSize]) {
        // memcpy is not available during constant evaluation. Pointers are used
        // rather than indexing because a constant evaluator charges a step per
        // call, and operator[] with size() is three calls a byte.
        char* out = value;
        for (const char* in = text; in != text + kSize;) {
            *out++ = *in++;
        }
    }

    constexpr std::string_view view() const { return value; }
};

}  // namespace cmd

namespace cmd::internal {

// Owns constexpr text so parsed specs can be structural template arguments.
template <size_t N>
struct StaticText {
    std::array<char, N> value{};

    constexpr StaticText() = default;

    constexpr explicit StaticText(std::string_view text) {
        // Pointers rather than indexing, for the reason FixedString gives.
        const size_t count = text.size() < N ? text.size() : N;
        char* out          = value.data();
        for (const char* in = text.data(), *end = in + count; in != end;) {
            *out++ = *in++;
        }
    }

    constexpr const char* data() const { return value.data(); }
    constexpr size_t size() const { return N; }
    constexpr bool empty() const { return N == 0; }
    constexpr char operator[](size_t index) const { return value[index]; }
    constexpr std::string_view view() const { return {data(), size()}; }

    constexpr operator std::string_view() const { return view(); }
    constexpr bool operator==(const StaticText& other) const = default;
};

// Owns fixed-capacity constexpr text assembled incrementally.
template <size_t N>
struct StaticString {
    std::array<char, N> value{};
    size_t length{};
    bool overflowed{};

    constexpr StaticString() = default;

    template <size_t M>
    constexpr StaticString(const char (&text)[M]) {
        for (size_t index = 0; index + 1 < M; ++index) {
            append(text[index]);
        }
    }

    // Appends one character, recording any overflow instead of only dropping
    // it. Callers size these buffers from a bound, so a silent drop would
    // truncate a diagnostic mid-word with nothing to notice it by.
    constexpr void append(char ch) {
        if (length < N) {
            value[length++] = ch;
            return;
        }
        overflowed = true;
    }

    constexpr void append(std::string_view text) {
        for (char ch : text) {
            append(ch);
        }
    }

    constexpr void append(size_t number) {
        char digits[20]{};
        size_t ndigit = 0;
        do {
            digits[ndigit++] = '0' + (number % 10);
            number /= 10;
        } while (number != 0);

        while (ndigit > 0) {
            append(digits[--ndigit]);
        }
    }

    // Appends several pieces of text in order.
    template <typename First, typename Second, typename... Rest>
    constexpr void append(
        const First& first, const Second& second, const Rest&... rest) {
        append(first);
        append(second);
        (append(rest), ...);
    }

    constexpr const char* data() const { return value.data(); }
    constexpr size_t size() const { return length; }
    constexpr bool empty() const { return length == 0; }
    constexpr std::string_view view() const { return {data(), size()}; }
};

// References a byte range in a source string without copying it. This uses an
// in-band empty state instead of std::optional because parsed specs are used as
// structural template arguments and std::optional is not structural.
struct TextRange {
    static constexpr int kNothing = -1;

    int begin = kNothing;
    int size  = 0;

    // Creates a source-relative range from two pointers into the same source.
    static constexpr TextRange From(
        const char* source, const char* begin, const char* end) {
        return {
            static_cast<int>(begin - source),
            static_cast<int>(end - begin),
        };
    }

    // Creates a source-relative range from a view into source.
    static constexpr TextRange From(
        std::string_view source, std::string_view text) {
        return From(source.data(), text.data(), text.data() + text.size());
    }

    constexpr bool has_value() const { return begin != kNothing; }
    constexpr bool empty() const { return !has_value() || size == 0; }
    constexpr int end() const { return has_value() ? begin + size : kNothing; }
    constexpr explicit operator bool() const { return has_value(); }

    // Returns this range after trimming horizontal whitespace.
    constexpr TextRange trimmed(std::string_view source) const;

    // Returns an actual string view given the source text, optionally starting
    // at an offset within the range.
    constexpr std::string_view view(
        std::string_view source, int offset = 0) const {
        if (!has_value() || offset < 0 || offset > size) {
            return {};
        }
        return source.substr(
            static_cast<size_t>(begin + offset),
            static_cast<size_t>(size - offset));
    }

    // Compares ranges by position and length, not by referenced text.
    constexpr bool operator==(const TextRange& other) const = default;
};

// Stores a small fixed-capacity list of source ranges.
template <size_t kCapacity>
struct TextRangeList {
    std::array<TextRange, kCapacity> values{};
    size_t count = 0;

    constexpr bool operator==(const TextRangeList& other) const = default;
};

// Returns how many pieces a range splits into.
//
// The list holding those pieces is passed as a non-type template argument, so
// its capacity is part of a type and every unused slot is paid for in compile
// time and memory. Sizing from the worst case of every byte being a separator
// made a long default list quadratic.
constexpr size_t split_count(
    std::string_view source, TextRange value, bool split) {
    if (!split) {
        return 1;
    }

    size_t count = 1;
    for (int i = value.begin; i < value.end(); ++i) {
        if (source[static_cast<size_t>(i)] == ',') {
            ++count;
        }
    }
    return count;
}

// Splits a range on commas when requested, preserving empty segments.
template <size_t kCapacity>
constexpr TextRangeList<kCapacity> maybe_split(
    std::string_view source, TextRange value, bool split) {
    TextRangeList<kCapacity> ranges;
    if (!split) {
        ranges.values[ranges.count++] = value;
        return ranges;
    }

    int begin = value.begin;
    int end   = value.end();
    for (int i = begin; i < end; ++i) {
        if (source[static_cast<size_t>(i)] == ',') {
            ranges.values[ranges.count++] = TextRange{begin, i - begin};
            begin                         = i + 1;
        }
    }

    ranges.values[ranges.count++] = TextRange{begin, end - begin};
    return ranges;
}

// Identifies a 1-based line and column within a source string.
struct SourceLocation {
    size_t line   = 1;
    size_t column = 1;
};

// Identifies a contiguous 1-based line range in a source string.
struct SourceLineRange {
    size_t first = 1;
    size_t last  = 0;
};

// Returns true for whitespace that is significant to the spec grammar.
constexpr bool is_horizontal_space(char ch) {
    return ch == ' ' || ch == '\t';
}

// Returns true for ASCII letters accepted in identifiers.
constexpr bool is_alpha(char ch) {
    return ('a' <= ch && ch <= 'z') || ('A' <= ch && ch <= 'Z');
}

constexpr bool is_digit(char ch) {
    return '0' <= ch && ch <= '9';
}

// Returns true for the first character of an argument or option name.
constexpr bool is_identifier_head(char ch) {
    return is_alpha(ch) || is_digit(ch);
}

// Returns true for non-leading characters in argument or option names.
constexpr bool is_identifier_tail(char ch) {
    return is_identifier_head(ch) || ch == '-';
}

// Returns true for the first character in an environment variable name.
constexpr bool is_env_name_head(char ch) {
    return is_alpha(ch) || ch == '_';
}

// Returns true for non-leading characters in environment variable names.
constexpr bool is_env_name_tail(char ch) {
    return is_alpha(ch) || is_digit(ch) || ch == '_';
}

// Returns true when a character is one of a given set.
constexpr bool is_oneof(char c, std::string_view text) {
    return text.find(c) != std::string_view::npos;
}

// Counts spaces and tabs before the first non-space character.
constexpr size_t leading_indent(std::string_view text) {
    const char* begin = text.data();
    const char* pos   = begin;
    const char* end   = begin + text.size();
    while (pos != end && is_horizontal_space(*pos)) {
        ++pos;
    }
    return static_cast<size_t>(pos - begin);
}

// Returns true when a line has no user-visible content.
constexpr bool is_blank(std::string_view text) {
    for (char ch : text) {
        if (!is_horizontal_space(ch)) {
            return false;
        }
    }
    return true;
}

// Finds the end offset for the source line starting at a byte offset.
constexpr size_t line_end_from_offset(std::string_view text, size_t offset) {
    size_t next = text.find('\n', offset);
    return next == std::string_view::npos ? text.size() : next;
}

// Computes the indentation shared by every non-blank line in a block of text.
constexpr size_t common_indent(std::string_view text) {
    bool found    = false;
    size_t best   = text.size();
    size_t offset = 0;
    while (offset <= text.size()) {
        size_t next = line_end_from_offset(text, offset);

        std::string_view line(text.data() + offset, next - offset);

        // A line is blank exactly when its indent runs to its end, so one scan
        // answers both questions.
        const size_t indent = leading_indent(line);
        if (indent != line.size()) {
            found = true;
            if (indent < best) {
                best = indent;
            }
        }

        if (next == text.size()) {
            break;
        }

        offset = next + 1;
    }
    return found ? best : 0;
}

// Removes leading horizontal whitespace.
constexpr std::string_view trim_left(std::string_view text) {
    size_t offset = 0;
    while (offset < text.size() && is_horizontal_space(text[offset])) {
        ++offset;
    }
    return text.substr(offset);
}

// Removes leading and trailing horizontal whitespace.
constexpr std::string_view trim(std::string_view text) {
    text = trim_left(text);
    while (!text.empty() && is_horizontal_space(text.back())) {
        text.remove_suffix(1);
    }
    return text;
}

// Returns this range after trimming horizontal whitespace.
constexpr TextRange TextRange::trimmed(std::string_view source) const {
    return TextRange::From(source, trim(view(source)));
}

// Returns the byte length of the UTF-8 sequence starting at `byte`. A byte that
// cannot start a sequence reports length one so malformed input still advances.
constexpr size_t utf8_sequence_length(unsigned char byte) {
    if (byte < 0x80) {
        return 1;
    }

    if ((byte & 0xE0) == 0xC0) {
        return 2;
    }

    if ((byte & 0xF0) == 0xE0) {
        return 3;
    }

    if ((byte & 0xF8) == 0xF0) {
        return 4;
    }
    return 1;
}

// Returns whether a byte offset begins a UTF-8 sequence. Continuation bytes
// match 10xxxxxx, so trimming can snap to a boundary instead of splitting a
// character into meaningless bytes.
constexpr bool is_utf8_boundary(std::string_view text, size_t offset) {
    if (offset == 0 || offset >= text.size()) {
        return true;
    }
    return (static_cast<unsigned char>(text[offset]) & 0xC0) != 0x80;
}

// Returns the length of the complete UTF-8 sequence starting at `offset`, or
// one when no valid sequence begins there.
//
// A lead byte only begins a sequence when continuation bytes actually follow.
// Taking its length on faith would swallow the printable text after a stray
// high byte, and a file name on this platform is an arbitrary byte string, so a
// Latin-1 name reaches here as routine input. Reporting one for anything else
// lets callers treat that byte as the stray it is.
//
// Overlong forms, surrogates, and values past U+10FFFF are rejected the same
// way. Accepting them would let one code point be spelled two ways, and callers
// here decide whether text is safe to print by what it decodes to.
constexpr size_t utf8_valid_sequence(std::string_view text, size_t offset) {
    const unsigned char lead = static_cast<unsigned char>(text[offset]);
    const size_t length      = utf8_sequence_length(lead);
    if (length == 1 || offset + length > text.size()) {
        return 1;
    }

    for (size_t index = 1; index < length; ++index) {
        if ((static_cast<unsigned char>(text[offset + index]) & 0xC0) != 0x80) {
            return 1;
        }
    }

    constexpr unsigned char kLeadMask[5] = {0, 0, 0x1F, 0x0F, 0x07};
    char32_t code                        = lead & kLeadMask[length];
    for (size_t index = 1; index < length; ++index) {
        code = (code << 6) |
               (static_cast<unsigned char>(text[offset + index]) & 0x3F);
    }

    constexpr char32_t kSmallest[5] = {0, 0, 0x80, 0x800, 0x10000};
    if (code < kSmallest[length] || code > 0x10FFFF ||
        (code >= 0xD800 && code <= 0xDFFF)) {
        return 1;
    }
    return length;
}

// Decodes the UTF-8 sequence at `offset` and advances past it. Malformed bytes
// decode to their own value so no input can stall the caller.
constexpr char32_t decode_utf8(std::string_view text, size_t& offset) {
    const unsigned char lead = static_cast<unsigned char>(text[offset]);
    const size_t length      = utf8_valid_sequence(text, offset);
    if (length == 1) {
        ++offset;
        return lead;
    }

    constexpr unsigned char kLeadMask[5] = {0, 0, 0x1F, 0x0F, 0x07};
    char32_t code                        = lead & kLeadMask[length];
    for (size_t index = 1; index < length; ++index) {
        code = (code << 6) |
               (static_cast<unsigned char>(text[offset + index]) & 0x3F);
    }

    offset += length;
    return code;
}

// One decoded UTF-8 sequence.
//
// `valid` is false for a byte standing outside any well-formed sequence: a
// truncated or overlong form, a stray continuation byte, a surrogate, or a lead
// byte no sequence can start with. Such a byte decodes to its own value so a
// caller can name it, but emitting it as text leaves the result outside UTF-8
// and its printed width unknowable.
struct Utf8Sequence {
    char32_t code = 0;
    size_t length = 1;
    bool valid    = true;
};

// Decodes the UTF-8 sequence at `offset` without advancing it.
constexpr Utf8Sequence next_utf8(std::string_view text, size_t offset) {
    const unsigned char lead = static_cast<unsigned char>(text[offset]);
    size_t next              = offset;
    const char32_t code      = decode_utf8(text, next);
    const size_t length      = next - offset;
    return {code, length, length > 1 || lead < 0x80};
}

// Returns how many terminal columns one code point occupies. Combining marks
// and zero-width joiners take none, East Asian wide ranges and emoji take two,
// and everything else takes one.
//
// The wide ranges are complete enough to agree with wcwidth on every character
// a command line realistically carries. The zero-width ranges are not: marks
// belonging to scripts outside the blocks listed below, Hebrew and Arabic among
// them, are counted as one column. Closing that gap means carrying a copy of
// the Unicode character database, which is a larger dependency than a caret
// nudged one column sideways justifies.
constexpr size_t code_point_width(char32_t code) {
    // Combining marks, variation selectors, and the zero-width joiner. Hangul
    // medial and final jamo belong here too: they compose onto the preceding
    // syllable rather than occupying a column of their own.
    if ((code >= 0x0300 && code <= 0x036F) ||
        (code >= 0x1160 && code <= 0x11FF) ||
        (code >= 0x1AB0 && code <= 0x1AFF) ||
        (code >= 0x1DC0 && code <= 0x1DFF) ||
        (code >= 0x20D0 && code <= 0x20FF) || code == 0x200B ||
        code == 0x200D || (code >= 0xFE00 && code <= 0xFE0F) ||
        (code >= 0xFE20 && code <= 0xFE2F)) {
        return 0;
    }

    // Hangul, CJK, fullwidth forms, and the wide symbol and emoji blocks. The
    // emoji ranges are contiguous from U+1F300 rather than skipping U+1F650 to
    // U+1F8FF, which had dropped Transport and Map Symbols and so measured a
    // rocket or a car as one column.
    if ((code >= 0x1100 && code <= 0x115F) ||
        (code >= 0x2329 && code <= 0x232A) ||
        (code >= 0x231A && code <= 0x231B) ||
        (code >= 0x23E9 && code <= 0x23EC) ||
        (code >= 0x25FD && code <= 0x25FE) ||
        (code >= 0x2614 && code <= 0x2615) ||
        (code >= 0x2648 && code <= 0x2653) ||
        (code >= 0x26AA && code <= 0x26AB) ||
        (code >= 0x2705 && code <= 0x2705) ||
        (code >= 0x274C && code <= 0x274C) ||
        (code >= 0x2E80 && code <= 0x303E) ||
        (code >= 0x3041 && code <= 0x33FF) ||
        (code >= 0x3400 && code <= 0x4DBF) ||
        (code >= 0x4E00 && code <= 0x9FFF) ||
        (code >= 0xA000 && code <= 0xA4CF) ||
        (code >= 0xA960 && code <= 0xA97F) ||
        (code >= 0xAC00 && code <= 0xD7A3) ||
        (code >= 0xF900 && code <= 0xFAFF) ||
        (code >= 0xFE10 && code <= 0xFE19) ||
        (code >= 0xFE30 && code <= 0xFE6F) ||
        (code >= 0xFF00 && code <= 0xFF60) ||
        (code >= 0xFFE0 && code <= 0xFFE6) ||
        (code >= 0x16FE0 && code <= 0x18CD5) ||
        (code >= 0x1B000 && code <= 0x1B2FB) ||
        (code >= 0x1F004 && code <= 0x1F004) ||
        (code >= 0x1F300 && code <= 0x1F9FF) ||
        (code >= 0x1FA70 && code <= 0x1FAFF) ||
        (code >= 0x20000 && code <= 0x3FFFD)) {
        return 2;
    }
    return 1;
}

// Returns how many terminal columns a UTF-8 string occupies. Diagnostics pad
// the caret line with spaces, which are columns rather than bytes, so any
// alignment math has to go through this instead of size().
constexpr size_t display_width(std::string_view text) {
    size_t width  = 0;
    size_t offset = 0;
    while (offset < text.size()) {
        width += code_point_width(decode_utf8(text, offset));
    }
    return width;
}

// Returns the largest byte offset at or before `limit` that begins a UTF-8
// sequence, so slicing never leaves a dangling continuation byte.
constexpr size_t utf8_floor(std::string_view text, size_t limit) {
    if (limit >= text.size()) {
        return text.size();
    }

    while (limit > 0 && !is_utf8_boundary(text, limit)) {
        --limit;
    }
    return limit;
}

// Returns the smallest byte offset at or after `limit` that begins a UTF-8
// sequence. Replacing a run of text needs this rather than utf8_floor, because
// flooring can round down to zero and turn a replacement into an insertion.
constexpr size_t utf8_ceil(std::string_view text, size_t limit) {
    while (limit < text.size() && !is_utf8_boundary(text, limit)) {
        ++limit;
    }
    return limit < text.size() ? limit : text.size();
}

// Returns the trailing component of a program path, ignoring any trailing
// separators. Generated usage and runtime diagnostics both name the program
// this way, so a long invocation path never crowds the output.
constexpr std::string_view program_basename(std::string_view path) {
    const size_t end = path.find_last_not_of("/\\");
    if (end == std::string_view::npos) {
        return {};
    }

    path               = path.substr(0, end + 1);
    const size_t begin = path.find_last_of("/\\");
    if (begin == std::string_view::npos) {
        return path;
    }

    return path.substr(begin + 1);
}

// Removes one leading empty or blank line from a spec string.
constexpr std::string_view trim_source(std::string_view source) {
    size_t offset = 0;
    while (offset < source.size() && source[offset] != '\n') {
        if (!is_horizontal_space(source[offset])) {
            return source;
        }
        ++offset;
    }

    if (offset == source.size()) {
        return {};
    }

    return source.substr(offset + 1);
}

// Returns the size of one spec after normalizing it by stripping its own
// initial blank line and removing common leading indentation.
constexpr size_t normalized_spec_size(std::string_view source) {
    source = trim_source(source);
    if (source.empty()) {
        return 0;
    }

    size_t indent = common_indent(source);
    size_t size   = 0;
    size_t offset = 0;
    while (offset <= source.size()) {
        size_t next = line_end_from_offset(source, offset);

        std::string_view line(source.data() + offset, next - offset);
        if (line.size() >= indent) {
            line.remove_prefix(indent);
        }
        size += line.size();

        if (next == source.size()) {
            break;
        }

        ++size;
        offset = next + 1;
    }
    return size;
}

// Returns whether one normalized spec ends with a newline.
constexpr bool normalized_spec_ends_with_newline(std::string_view source) {
    source = trim_source(source);
    return !source.empty() && source.back() == '\n';
}

// Appends one spec after normalizing it by removing common leading indentation.
template <size_t N>
constexpr void append_normalized_spec(
    FixedString<N>& output, size_t& position, std::string_view source) {
    source = trim_source(source);
    if (source.empty()) {
        return;
    }

    size_t indent = common_indent(source);
    size_t offset = 0;
    while (offset <= source.size()) {
        size_t next = line_end_from_offset(source, offset);

        std::string_view line(source.data() + offset, next - offset);
        if (line.size() >= indent) {
            line.remove_prefix(indent);
        }

        for (char ch : line) {
            output.value[position++] = ch;
        }

        if (next == source.size()) {
            break;
        }

        output.value[position++] = '\n';
        offset                   = next + 1;
    }
}

// Counts source lines, including the trailing empty line after a final newline.
constexpr size_t count_lines(std::string_view source) {
    if (source.empty()) {
        return 0;
    }

    size_t count = 1;
    for (char ch : source) {
        if (ch == '\n') {
            ++count;
        }
    }
    return count;
}

// Converts a byte offset into a source location for diagnostics.
constexpr SourceLocation location_for(std::string_view text, size_t offset) {
    SourceLocation location;
    for (size_t index = 0; index < offset && index < text.size(); ++index) {
        if (text[index] == '\n') {
            ++location.line;
            location.column = 1;
        } else {
            ++location.column;
        }
    }
    return location;
}

// Returns the byte offset where a 1-based source line starts.
constexpr size_t line_begin(std::string_view source, size_t line) {
    if (line <= 1) {
        return 0;
    }

    size_t current = 1;
    for (size_t index = 0; index < source.size(); ++index) {
        if (source[index] == '\n') {
            ++current;
            if (current == line) {
                return index + 1;
            }
        }
    }
    return source.size();
}

// Returns the byte offset one past the last character on a 1-based source line.
constexpr size_t line_end(std::string_view source, size_t line) {
    size_t begin = line_begin(source, line);
    size_t end   = begin;
    while (end < source.size() && source[end] != '\n') {
        ++end;
    }
    return end;
}

// Returns the source lines to show around one diagnostic location.
constexpr SourceLineRange source_line_context(
    size_t line, size_t line_count, size_t max_lines) {
    if (line_count == 0 || max_lines == 0) {
        return {};
    }

    if (line == 0) {
        line = 1;
    }

    if (line > line_count) {
        line = line_count;
    }

    size_t before = max_lines / 2;
    size_t first  = line > before ? line - before : 1;
    if (first + max_lines - 1 > line_count) {
        first = line_count > max_lines ? line_count - max_lines + 1 : 1;
    }

    size_t last = first + max_lines - 1;
    if (last > line_count) {
        last = line_count;
    }

    return {first, last};
}

// Invokes `visit` once per index in [kBegin, kEnd), passing each as an
// integral_constant so the body can use it as a template argument.
//
// The expansion is split in half until a run is small enough to unfold, because
// clang caps a fold expression at 256 terms and a spec can declare more lines
// than that. Halving keeps both the term count per fold and the recursion depth
// far below their limits for any spec anyone will write.
template <size_t kBegin, size_t kEnd, typename Visit>
constexpr void for_each_index(Visit&& visit) {
    constexpr size_t kUnfold = 64;
    constexpr size_t kCount  = kEnd - kBegin;

    if constexpr (kCount == 0) {
        return;
    } else if constexpr (kCount <= kUnfold) {
        [&]<size_t... kOffset>(std::index_sequence<kOffset...>) {
            (visit(std::integral_constant<size_t, kBegin + kOffset>{}), ...);
        }(std::make_index_sequence<kCount>{});
    } else {
        constexpr size_t kMid = kBegin + kCount / 2;
        for_each_index<kBegin, kMid>(visit);
        for_each_index<kMid, kEnd>(visit);
    }
}

}  // namespace cmd::internal

namespace cmd {

// Joins two command specs after normalizing each side independently. Here
// normalizing means stripping the initial blank line and removing leading
// indentation shared by the spec's non-blank lines.
template <FixedString kFirst, FixedString kSecond>
consteval auto join_specs() {
    using namespace internal;

    constexpr size_t kFirstSize  = normalized_spec_size(kFirst.view());
    constexpr size_t kSecondSize = normalized_spec_size(kSecond.view());
    constexpr size_t kSeparator =
        kFirstSize != 0 && kSecondSize != 0 &&
                !normalized_spec_ends_with_newline(kFirst.view())
            ? 1
            : 0;

    FixedString<kFirstSize + kSeparator + kSecondSize + 1> output;
    size_t position = 0;
    append_normalized_spec(output, position, kFirst.view());
    if constexpr (kSeparator != 0) {
        output.value[position++] = '\n';
    }
    append_normalized_spec(output, position, kSecond.view());
    output.value[position] = '\0';
    return output;
}

}  // namespace cmd
