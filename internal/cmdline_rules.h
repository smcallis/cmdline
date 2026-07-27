#pragma once

#include <cstddef>
#include <functional>
#include <string_view>

#include "cmdline_utils.h"

// Defines parser/runtime-neutral command-spec vocabulary and token predicates
// shared across parsing, spec checking, runtime parsing, and help generation.
//
// This file is limited to source line types, value types, repeat policies,
// built-in spellings, fallback names, and argv token classification.
//
// Syntax parsing, source-located validation, and runtime state/formatting live
// in other layers.

namespace cmd::internal {

// Classifies each source line so help output can preserve spec layout.
enum class LineType {
    kBlank = 0,
    kRawText,
    kHeading,
    kArg,
    kOption,
};

// Indentation added to generated argument and option rows after the last
// section heading.
inline constexpr size_t kUsageItemIndent = 2;

// Classifies the value grammar accepted by an option.
enum class ValueType {
    kNone = 0,
    kString,
    kType,
    kChoice,
};

// Defines how repeated occurrences of the same option are handled.
enum class RepeatPolicy {
    kError = 0,
    kAll,
    kFirst,
    kLast,
};

// Returns whether a switch with these properties accepts the implicit '--no-'
// spelling. A long switch that keeps its first or last use is toggleable, so it
// answers to a negation; a value option or a short-only switch does not.
inline constexpr bool switch_has_negative_form(
    bool has_long_name, bool takes_value, RepeatPolicy repeat) {
    return has_long_name && !takes_value &&
           (repeat == RepeatPolicy::kFirst || repeat == RepeatPolicy::kLast);
}

// Defines the built-in help spellings and generated help text.
inline constexpr std::string_view kHelpLongName   = "help";
inline constexpr std::string_view kHelpShortName  = "h";
inline constexpr std::string_view kHelpLongToken  = "--help";
inline constexpr std::string_view kHelpShortToken = "-h";
inline constexpr std::string_view kHelpDescription =
    "Print this message and exit.";

// Defines the built-in fallback type name for untyped values.
inline constexpr std::string_view kDefaultTypeName = "string";

// Returns true when a long option name is reserved by the runtime parser.
inline constexpr bool is_reserved_long(std::string_view name) {
    return name == kHelpLongName;
}

// Returns true when a token matches one of the built-in help spellings.
inline constexpr bool is_help_token(std::string_view token) {
    return token == kHelpLongToken || token == kHelpShortToken;
}

// Returns true when a dash-prefixed token reads as a negative number. Option
// names never begin with a digit, so a dash followed by one cannot name an
// option and the shape of the token settles the question on its own.
inline constexpr bool is_negative_number(std::string_view token) {
    if (token.size() < 2 || token.front() != '-') {
        return false;
    }

    size_t offset = token[1] == '.' ? 2 : 1;
    return offset < token.size() && is_digit(token[offset]);
}

// Returns true when one character is the built-in short help name.
inline constexpr bool is_help_short_name(char name) {
    return kHelpShortName.size() == 1 && name == kHelpShortName.front();
}

// Returns true when every present option name is a built-in help name.
inline constexpr bool uses_only_help_names(
    std::string_view long_name, std::string_view short_name) {
    bool has_any_name = !long_name.empty() || !short_name.empty();
    bool long_ok      = long_name.empty() || long_name == kHelpLongName;
    bool short_ok     = short_name.empty() || short_name == kHelpShortName;
    return has_any_name && long_ok && short_ok;
}

// Returns true when a code point would move the terminal cursor instead of
// filling one column, which breaks caret alignment if shown literally.
//
// The C1 range U+0080 to U+009F is included because U+009B is CSI and U+009D is
// OSC. This asks about a decoded code point rather than a byte on purpose: a
// terminal in UTF-8 mode acts on U+009B written as the two bytes C2 9B and
// discards the bare byte 0x9B, so a byte-level test escapes the harmless
// spelling and lets the dangerous one through.
inline constexpr bool is_control_code_point(char32_t code) {
    return code < 0x20 || code == 0x7F || (code >= 0x80 && code <= 0x9F);
}

// The characters a description may escape, so a literal bracket can sit in text
// that would otherwise open a tag.
inline constexpr std::string_view kDescriptionEscapes = "[]";

// The characters a quoted default value may escape.
inline constexpr std::string_view kQuotedDefaultEscapes = "\"\\";

// Copies `text` while dropping the backslash ahead of any character in
// `escapable`, handing each resulting character to `emit`. An empty set copies
// the text through untouched.
//
// A default value is checked while the spec compiles and parsed again when argv
// is read, and the two have to see the same string. One definition of the rule
// is what makes that true; a second copy is free to drift.
template <typename Emit>
constexpr void unescape_into(
    std::string_view text, std::string_view escapable, Emit emit) {
    for (size_t index = 0; index < text.size(); ++index) {
        if (text[index] == '\\' && index + 1 < text.size() &&
            escapable.find(text[index + 1]) != std::string_view::npos) {
            emit(text[index + 1]);
            ++index;
            continue;
        }

        emit(text[index]);
    }
}

// Hashes a name by its text so a lookup can pass a view.
//
// Without this, every lookup in a map keyed by std::string builds a string just
// to hash it. Argv token lookup and face lookup both run per token, and one
// runs per byte of a short switch block.
struct TextHash {
    using is_transparent = void;

    size_t operator()(std::string_view text) const {
        return std::hash<std::string_view>{}(text);
    }
};

// Returns true when an argv token should be quoted in diagnostics.
inline constexpr bool needs_cmdline_quote(std::string_view token) {
    if (token.empty()) {
        return true;
    }

    size_t offset = 0;
    while (offset < token.size()) {
        const char32_t code = decode_utf8(token, offset);
        if (code == U'\'' || is_control_code_point(code) ||
            (code < 0x80 && is_horizontal_space(static_cast<char>(code)))) {
            return true;
        }
    }
    return false;
}

}  // namespace cmd::internal
