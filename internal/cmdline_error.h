#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

#include "cmdline_utils.h"

// Defines the expected/unexpected surface used throughout cmdline. By default
// this uses C++23 std::expected. Define CMDLINE_USE_TL_EXPECTED to force the
// TartanLlama polyfill, or rely on the automatic fallback when <expected> is
// unavailable.

#if !defined(CMDLINE_USE_TL_EXPECTED)
#if __has_include(<expected>)
#include <expected>
#endif
#endif

#if !defined(CMDLINE_USE_TL_EXPECTED) && defined(__cpp_lib_expected) && \
    __cpp_lib_expected >= 202202L
#define CMDLINE_HAS_STD_EXPECTED 1
#else
#define CMDLINE_HAS_TL_EXPECTED 1
// The 'tl/' spellings name the polyfill unambiguously, so they are searched
// first. A bare 'expected.hpp' is a common enough file name that an unrelated
// header could sit next to cmdline.h, and preferring it would shadow a
// correctly installed polyfill.
#if __has_include("../tl/expected.hpp")
#include "../tl/expected.hpp"
#elif __has_include(<tl/expected.hpp>)
#include <tl/expected.hpp>
#elif __has_include("../expected.hpp")
#include "../expected.hpp"
#else
#error \
    "cmdline needs <expected> or the TartanLlama polyfill as tl/expected.hpp or expected.hpp next to cmdline.h"
#endif

#ifndef TL_EXPECTED_HPP
#error \
    "cmdline found an expected.hpp next to cmdline.h that is not the TartanLlama polyfill"
#endif
#endif

// Defines both error models, which share this file because they share their
// location and transport vocabulary: ParseError for compile-time spec errors,
// and CmdlineError with ValueLocation for runtime command-line errors. Neither
// is formatted here; that happens at the edge in cmdline_print.h.
//
// C++26 allows compile-time strings in static_asserts allowing for much nicer
// user generated compile-time messages. Prior to that we have to live with
// forcing a parsing error and getting identifiers printed to the screen by the
// compiler. Suboptimal but them's the breaks.

// This stays defined for includers, since several need the same question
// answered and re-deriving the feature test means spelling the condition out in
// each one.
#if __cplusplus > 202302L && defined(__cpp_static_assert) && \
    __cpp_static_assert >= 202306L
#define CMDLINE_HAS_STATIC_ASSERT_MESSAGE 1
#else
#define CMDLINE_HAS_STATIC_ASSERT_MESSAGE 0
#endif

namespace cmd {

#if defined(CMDLINE_HAS_STD_EXPECTED)

template <typename Value, typename Error>
using Expected = std::expected<Value, Error>;

template <typename Error>
constexpr auto Unexpected(Error&& error) {
    return std::unexpected<std::decay_t<Error>>(std::forward<Error>(error));
}

#else

template <typename Value, typename Error>
using Expected = tl::expected<Value, Error>;

template <typename Error>
constexpr auto Unexpected(Error&& error) {
    return tl::unexpected<std::decay_t<Error>>(std::forward<Error>(error));
}

#endif

// Carries the first parse or check error found in a command spec.
struct ParseError {
    // Classifies parser errors for diagnostics and message formatting.
    // NOTE: Pre-C++26 these are really the only diagnostic text we can print
    // at compile time, so they're more verbose than they might otherwise be.
    enum Type {
        kUnknown = 0,
        kDefaultRequiresValue,
        kMisquotedDefaultValue,
        kDuplicateArg,
        kDuplicateOpt,
        kDuplicateRepeatMarker,
        kDuplicateTag,
        kEmptyChoiceValue,
        kEmptyDefaultValue,
        kEmptyEnvName,
        kEnvRequiresValue,
        kExpectedArgumentName,
        kExpectedChoiceClose,
        kExpectedLess,
        kExpectedOption,
        kExpectedOptionDelimiter,
        kExpectedOptionName,
        kExpectedShortOption,
        kExpectedTypeName,
        kExpectedTypeOrChoices,
        kExpectedValueClose,
        kInvalidChoiceValue,
        kInvalidDefaultValue,
        kInvalidEnvName,
        kNameContainsConsecutiveDash,
        kNameEndsWithDash,
        kLongOptionNameTooShort,
        kOptionNameStartsWithDigit,
        kRequiredRequiresValue,
        kReservedOptionName,
        kTextAfterOptionTag,
        kTextAfterDeclaration,
        kTagOnArgument,
        kTagRequiresSpace,
        kTooManyArguments,
        kTooManyLines,
        kTooManyOptions,
        kUnknownOptionTag,
        kOptionalArgNotLast,
        kUnsupportedAlias,
        kVariadicArgNotLast,
    };

    internal::SourceLocation location = {};
    Type type                         = kUnknown;

    constexpr ParseError() = default;

    // Builds a command-spec parser error at a source location.
    constexpr ParseError(
        internal::SourceLocation source_location, Type error_type)
        : location(source_location), type(error_type) {}

    // Returns the user-facing message for one parser error type.
    static constexpr std::string_view error_message(Type type) {
        // clang-format off
        switch (type) {
          case kDefaultRequiresValue:    return "default tag requires a value-taking option";
          case kDuplicateArg:            return "duplicate argument name";
          case kDuplicateOpt:            return "duplicate option name";
          case kDuplicateRepeatMarker:   return "duplicate repeat marker";
          case kDuplicateTag:            return "duplicate option tag";
          case kEmptyChoiceValue:        return "choice value cannot be empty";
          case kEmptyDefaultValue:       return "default tag value cannot be empty";
          case kEmptyEnvName:            return "env tag value cannot be empty";
          case kEnvRequiresValue:        return "env tag requires a value-taking option";
          case kExpectedArgumentName:    return "expected argument name";
          case kExpectedChoiceClose:     return "expected ']'";
          case kExpectedLess:            return "expected '<'";
          case kExpectedOption:          return "expected option";
          case kExpectedOptionDelimiter: return "expected option delimiter";
          case kExpectedOptionName:      return "expected option name";
          case kExpectedShortOption:     return "expected short option";
          case kExpectedTypeName:        return "expected type name";
          case kExpectedTypeOrChoices:   return "expected '<type>' or '[choices]'";
          case kExpectedValueClose:      return "expected '>'";
          case kInvalidChoiceValue:      return "choice value must be an identifier";
          case kInvalidDefaultValue:     return "invalid default value";
          case kInvalidEnvName:          return "environment variable name must start with alpha or '_' and contain only alphanumeric characters or '_'";
          case kNameContainsConsecutiveDash: return "name cannot contain consecutive '-'";
          case kNameEndsWithDash:        return "name cannot end with '-'";
          case kLongOptionNameTooShort:  return "long option name must have at least two characters";
          case kOptionNameStartsWithDigit: return "option name cannot start with a digit";
          case kMisquotedDefaultValue:   return "misquoted default value";
          case kRequiredRequiresValue:   return "required tag requires a value-taking option";
          case kReservedOptionName:      return "reserved option name";
          case kTextAfterOptionTag:      return "option tags must come after description";
          case kTextAfterDeclaration:    return "unexpected text after declaration";
          case kTagOnArgument:           return "tags are not supported on positional arguments";
          case kTagRequiresSpace:        return "option tag must follow a space";
          case kTooManyArguments:        return "too many arguments";
          case kTooManyLines:            return "too many lines";
          case kTooManyOptions:          return "too many options";
          case kUnknownOptionTag:        return "unknown option tag";
          case kOptionalArgNotLast:      return "optional argument must be last";
          case kUnsupportedAlias:        return "option aliases are not supported";
          case kVariadicArgNotLast:      return "variadic argument must be last";
          case kUnknown:
              return "unknown command-line spec parse error";
        }
        // clang-format on
        return "unknown command-line spec parse error";
    }

    // Returns the user-facing message for this parse error.
    constexpr std::string_view error_message() const {
        return error_message(type);
    }

    // Names the final enumerator so message sizing can scan every type. Adding
    // a type after this one requires updating it.
    static constexpr Type kLastType = kVariadicArgNotLast;

    // Returns the longest message any type can produce. Diagnostic buffers are
    // sized from this so a wordy message cannot truncate the text around it.
    static constexpr size_t longest_message() {
        size_t longest = 0;
        for (size_t type = 0; type <= static_cast<size_t>(kLastType); ++type) {
            const size_t size = error_message(static_cast<Type>(type)).size();
            longest           = size > longest ? size : longest;
        }
        return longest;
    }
};

// Carries a value parser failure message. The text is owned rather than viewed
// because a custom type's parse() normally formats the reason into a temporary,
// and the message is not read until diagnostics render, long after any such
// temporary would be gone.
struct TypeConversionError {
    std::string message;

    constexpr TypeConversionError() = default;

    // Builds a type conversion error with caller-provided message text.
    constexpr explicit TypeConversionError(std::string_view text)
        : message(text) {}

    // Returns the user-facing message for this conversion failure.
    constexpr std::string_view error_message() const { return message; }
};

// Identifies where an option or argument value came from.
enum class ValueOrigin {
    kUnknown = 0,
    kArgv,         // Originated in the argv string.
    kEnvironment,  // Originated in an environment variable.
    kDefault,      // Originated from a default tag.
};

// Records value provenance and caret placement for runtime diagnostics. Values
// from argv point back at the token they came from. Environment values and
// default values never appeared on the command line, so they carry a
// synthesized source line that can be printed directly.
struct ValueLocation {
    ValueOrigin origin     = ValueOrigin::kUnknown;
    bool has_location      = false;
    size_t argument_index  = 0;
    size_t argument_offset = 0;
    size_t source_column   = 0;

    // A synthesized line for a value that never appeared on the command line,
    // such as "NAME=value" for an environment variable. It is shared rather
    // than copied because one variable can supply several values, each of which
    // carries a location naming the same line.
    std::shared_ptr<const std::string> source_text = {};

    // Returns the source line, which is empty for values that came from argv.
    std::string_view source_line() const {
        return source_text ? std::string_view(*source_text)
                           : std::string_view();
    }

    // Builds a source location for one argv value.
    static ValueLocation argv(size_t index, size_t offset = 0) {
        return {
            .origin          = ValueOrigin::kArgv,
            .has_location    = true,
            .argument_index  = index,
            .argument_offset = offset,
        };
    }

    // Returns this location moved `offset` bytes into the value it points at.
    ValueLocation with_offset(size_t offset) const {
        ValueLocation copy = *this;
        if (!copy.source_line().empty()) {
            copy.source_column += offset;
        } else {
            copy.argument_offset += offset;
        }
        return copy;
    }

    // Builds a source location for one environment value.
    static ValueLocation environment(
        std::string_view name, std::string_view value) {
        std::string line(name);
        line += "=";
        size_t column = line.size();
        line += value;
        return {
            .origin        = ValueOrigin::kEnvironment,
            .source_column = column,
            .source_text = std::make_shared<const std::string>(std::move(line)),
        };
    }

    // Builds a source location for one defaulted value.
    static ValueLocation default_value(std::string_view value) {
        std::string line("[default: ");
        size_t column = line.size();
        line += value;
        line += "]";
        return {
            .origin        = ValueOrigin::kDefault,
            .source_column = column,
            .source_text = std::make_shared<const std::string>(std::move(line)),
        };
    }
};

// Identifies the category of a command-line parse failure.
//
// This is the coarse classification a caller switches on. `CmdlineErrorInfo`
// carries the detail behind it, and the two are not redundant: several detail
// types share a code, and the code is what a program should branch on when it
// wants to react rather than to print. The mapping is:
//
//   kUnknown      an option spelling the spec does not declare
//   kOverflow     more input than the spec accepts
//   kUnderflow    a required positional argument with no value
//   kIncomplete   an option that needs a value and has none from any source
//   kBadArgument  a value that is present but not acceptable
//   kAlreadySet   a repeat of an option whose policy forbids repeating
//   kNothing      no error, the value a default-constructed error carries
enum class ErrorCode {
    kNothing     = -1,
    kUnknown     = 0,
    kOverflow    = 1,
    kUnderflow   = 2,
    kIncomplete  = 3,
    kBadArgument = 4,
    kAlreadySet  = 5,
};

// Classifies runtime command-line error details for final formatting.
enum class CmdlineErrorType {
    kNone = 0,
    kBadChoice,
    kInvalidValue,
    kUnexpectedArgument,
    kUnexpectedPositional,
    kUnknownOption,
    kNoValueAllowed,
    kValueRequired,
    kRepeatedOption,
    kMissingArgument,
    kMissingOptionValue,
};

// Stores structured runtime error details until the print layer formats them.
struct CmdlineErrorInfo {
    CmdlineErrorType type            = CmdlineErrorType::kNone;
    std::string subject              = {};
    std::string value                = {};
    std::string type_name            = {};
    std::string reason               = {};
    std::vector<std::string> choices = {};
};

// Describes a command-line parse or validation failure.
struct CmdlineError {
    ErrorCode code         = ErrorCode::kNothing;
    CmdlineErrorInfo info  = {};
    ValueLocation location = {};
};

// There's no great way to generate compile time error information in C++. The
// best we get is static_assert in C++26 which can use constexpr functions as
// the source of the error string. Prior to that feature we have to hack our way
// around it.
//
// For pre-C++26 we'll use a type called ErrorMessage which is an empty struct
// templated on a ParseError::Type. We'll instantiate it in a context that
// causes the error and prints the type information, giving some hint where the
// error was in the cmdline spec.

// Wraps the line, column, and ErrorMessage into a type.
template <size_t kLine, size_t kColumn, ParseError::Type Error>
struct SpecErrorAt {};

// Classifies compile-time accessor diagnostics.
enum class AccessorErrorKind {
    kArgument,
    kOption,
};

// Wraps an invalid accessor spelling into a type for pre-C++26 diagnostics.
template <AccessorErrorKind kKind, auto kName>
struct AccessorError {};

}  // namespace cmd

namespace cmd::internal {

// Builders for the detail record above. A caller reads CmdlineErrorInfo but
// never constructs one, so these live here rather than on the public surface.

// Builds error details for failures centered on a subject like an option name.
inline CmdlineErrorInfo subject_info(
    CmdlineErrorType type, std::string_view subject) {
    return {
        .type    = type,
        .subject = std::string(subject),
    };
}

// Builds error details for failures centered on a bad argv value.
inline CmdlineErrorInfo value_info(
    CmdlineErrorType type, std::string_view value) {
    return {
        .type  = type,
        .value = std::string(value),
    };
}

// Builds error details for explicit choice-list validation failures.
inline CmdlineErrorInfo choice_info(
    std::string_view subject, std::string_view value,
    std::vector<std::string> choices) {
    return {
        .type    = CmdlineErrorType::kBadChoice,
        .subject = std::string(subject),
        .value   = std::string(value),
        .choices = std::move(choices),
    };
}

// Builds error details for type conversion failures.
inline CmdlineErrorInfo typed_value_info(
    std::string_view name, std::string_view type_name, std::string_view value,
    std::string_view reason) {
    return {
        .type      = CmdlineErrorType::kInvalidValue,
        .subject   = std::string(name),
        .value     = std::string(value),
        .type_name = std::string(type_name),
        .reason    = std::string(reason),
    };
}

// Provides a dependent false value for delayed static assertions.
template <typename>
inline constexpr bool kAlwaysFalse = false;

#if CMDLINE_HAS_STATIC_ASSERT_MESSAGE
// Reports a diagnostic that did not fit its buffer. Not constexpr on purpose,
// so calling it during constant evaluation fails the compile.
inline void diagnostic_message_overflowed() {}

// Builds source context around the parse location for C++26 diagnostics.
template <
    auto kSourceText, size_t kLine, size_t kColumn, ParseError::Type kType>
consteval auto make_static_assert_message_from_source() {
    constexpr std::string_view source  = kSourceText.view();
    constexpr size_t kContextLineCount = 4;
    constexpr auto context =
        source_line_context(kLine, count_lines(source), kContextLineCount);

    // The spec text is counted twice because context lines are echoed and the
    // caret is padded across the widest one, and the error message twice
    // because it heads the diagnostic and repeats after the caret.
    constexpr size_t kCapacity =
        source.size() * 2 + 2 * ParseError::longest_message() + 128;

    StaticString<kCapacity> message{
        "\nInvalid command-line specification:\n"  //
    };

    message.append(
        "line ", kLine, ", column ", kColumn, ": ",
        ParseError::error_message(kType), "\n\n");

    for (size_t line = context.first; line <= context.last; ++line) {
        const size_t begin = line_begin(source, line);
        const size_t end   = line_end(source, line);

        const std::string_view text = source.substr(begin, end - begin);
        message.append(text, '\n');
        if (line == kLine) {
            // kColumn is a byte column but the padding below is terminal
            // columns, so the text before the caret has to be measured. A
            // non-ASCII description would otherwise push the caret right by one
            // per extra byte.
            const size_t prefix = kColumn > 0 ? kColumn - 1 : 0;
            const size_t pad    = display_width(
                text.substr(0, prefix < text.size() ? prefix : text.size()));
            for (size_t column = 0; column < pad; ++column) {
                message.append(' ');
            }
            message.append("^-- ", ParseError::error_message(kType), '\n');
        }
    }

    // The capacity above comes from a bound rather than a measurement, so an
    // overflow means the bound is wrong. Truncating would cut the text that
    // explains the error, so fail the compile instead.
    if (message.overflowed) {
        diagnostic_message_overflowed();
    }
    return message;
}

// Builds source context around a FixedString spec parse location.
template <auto kSpecText, size_t kLine, size_t kColumn, ParseError::Type kType>
consteval auto make_static_assert_message() {
    constexpr std::string_view source = trim_source(kSpecText.view());
    return make_static_assert_message_from_source<
        StaticText<source.size()>(source), kLine, kColumn, kType>();
}
#endif

#if CMDLINE_HAS_STATIC_ASSERT_MESSAGE
// Builds a focused diagnostic for an invalid typed accessor.
template <AccessorErrorKind kKind, auto kName>
consteval auto make_accessor_static_assert_message() {
    constexpr std::string_view name = kName.view();
    StaticString<name.size() + 256> message{
        "\nInvalid command-line accessor:\n"  //
    };

    if constexpr (kKind == AccessorErrorKind::kArgument) {
        message.append("unknown argument accessor: ");
    } else {
        message.append("unknown option accessor: ");
    }
    message.append(name, "\n\n");

    if constexpr (kKind == AccessorErrorKind::kArgument) {
        message.append(
            "Use arg<\"name\"> with a positional argument declared in the "
            "command-line specification.\n");
    } else {
        message.append(
            "Use opt<\"--long\"> or opt<\"-s\"> with an option declared in "
            "the command-line specification.\n");
    }
    return message;
}

// Emits a compile-time diagnostic for an invalid typed accessor.
template <AccessorErrorKind kKind, auto kName>
consteval void fail_accessor() {
    using Diagnostic = AccessorError<kKind, kName>;
    static_assert(
        kAlwaysFalse<Diagnostic>,
        make_accessor_static_assert_message<kKind, kName>());
}
#else
// Emits a terse compile-time diagnostic for an invalid typed accessor.
template <AccessorErrorKind kKind, auto kName>
consteval void fail_accessor() {
    using Diagnostic = AccessorError<kKind, kName>;
    if constexpr (kKind == AccessorErrorKind::kArgument) {
        static_assert(kAlwaysFalse<Diagnostic>, "unknown argument accessor");
    } else {
        static_assert(kAlwaysFalse<Diagnostic>, "unknown option accessor");
    }
}
#endif

#if CMDLINE_HAS_STATIC_ASSERT_MESSAGE
// Emits a source-context compile-time diagnostic for one spec error.
template <auto kSpecText, ParseError kError>
consteval void fail() {
    using Diagnostic =
        SpecErrorAt<kError.location.line, kError.location.column, kError.type>;
    static_assert(
        kAlwaysFalse<Diagnostic>, make_static_assert_message<
                                      kSpecText, kError.location.line,
                                      kError.location.column, kError.type>());
}
#else
// Emits a line/column compile-time diagnostic for one spec error.
template <auto, ParseError kError>
consteval void fail() {
    using Diagnostic =
        SpecErrorAt<kError.location.line, kError.location.column, kError.type>;
    static_assert(
        kAlwaysFalse<Diagnostic>, "invalid command-line specification");
}
#endif

#if CMDLINE_HAS_STATIC_ASSERT_MESSAGE
// Emits a source-context diagnostic for an error in an already parsed spec.
template <auto kSource, ParseError kError>
consteval void fail_parsed() {
    using Diagnostic =
        SpecErrorAt<kError.location.line, kError.location.column, kError.type>;
    static_assert(
        kAlwaysFalse<Diagnostic>, make_static_assert_message_from_source<
                                      kSource, kError.location.line,
                                      kError.location.column, kError.type>());
}
#else
// Emits a line/column diagnostic for an error in an already parsed spec.
template <auto, ParseError kError>
consteval void fail_parsed() {
    using Diagnostic =
        SpecErrorAt<kError.location.line, kError.location.column, kError.type>;
    static_assert(
        kAlwaysFalse<Diagnostic>, "invalid command-line specification");
}
#endif

}  // namespace cmd::internal
