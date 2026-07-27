#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include <fmt/format.h>
#include <unistd.h>

#include "cmdline_error.h"
#include "cmdline_faces.h"
#include "cmdline_model.h"
#include "cmdline_rules.h"

// Renders usage text and runtime diagnostics. This is the only layer that
// knows about terminal color policy, face lookup, and the escaping and column
// arithmetic that untrusted text needs before it reaches a terminal.
//
// The metadata being rendered is owned by cmdline_model.h. Compile-time syntax
// parsing and semantic checks live in cmdline_parse.h and cmdline_check.h.

namespace cmd::internal {

// Returns whether generated output should include terminal styling.
inline bool color_enabled(FILE* file) {
    if (std::getenv("NO_COLOR") != nullptr) {
        return false;
    }

    if (std::getenv("FORCE_COLOR") != nullptr) {
        return true;
    }

    return file != nullptr && isatty(fileno(file)) != 0;
}

// Holds a printable command line and a caret column within it.
struct CmdlineContext {
    std::string line;
    size_t column = 0;
};

inline constexpr size_t kContextSize = 80;

// Holds one argv token escaped for display and a mapped source offset.
struct QuotedArgvToken {
    std::string text;
    size_t offset = 0;
};

// Returns a printable spelling for one control code point. A literal tab or
// newline would shift or break the context line, so each is shown as the escape
// a reader would have typed.
//
// The code point is what is shown, not the bytes that encoded it, so U+009B
// prints as \x9b whether it arrived as one byte or as the two bytes C2 9B.
// Every control code point is below U+0100, so two hex digits always suffice.
inline std::string escape_control_code(char32_t code) {
    switch (code) {
        case U'\t': return "\\t";
        case U'\n': return "\\n";
        case U'\r': return "\\r";
        default:    break;
    }

    constexpr std::string_view kDigits = "0123456789abcdef";
    return std::string("\\x") + kDigits[(code >> 4) & 0x0F] +
           kDigits[code & 0x0F];
}

// Walks `text` one decoded UTF-8 sequence at a time, letting `emit` render each
// into the output, and returns that output with `offset` mapped to where it
// lands in it. `emit` receives the growing output, the decoded sequence, and
// the raw bytes that produced it.
//
// The decision is made on the decoded sequence rather than on a byte. Deciding
// by byte escapes a C1 control written as one byte while passing the same
// control written as two, which is the spelling a terminal in UTF-8 mode acts
// on. Ordinary text is copied whole, so a word of Japanese does not turn into
// hex, while a byte that decodes to nothing is escaped so the result stays
// UTF-8 and stays measurable.
template <typename Emit>
inline QuotedArgvToken map_escaped_text(
    std::string_view text, size_t offset, Emit emit) {
    QuotedArgvToken result;
    bool mapped  = false;
    size_t index = 0;
    while (index < text.size()) {
        if (!mapped && index >= offset) {
            result.offset = result.text.size();
            mapped        = true;
        }

        const Utf8Sequence at = next_utf8(text, index);
        emit(result.text, at, text.substr(index, at.length));
        index += at.length;
    }

    if (!mapped) {
        result.offset = result.text.size();
    }
    return result;
}

// Returns text with control characters replaced by printable escapes, along
// with the offset that `offset` maps to in the result.
//
// Every string a diagnostic prints can carry attacker bytes, whether it came
// from argv or from the environment. Escaping keeps an embedded escape sequence
// from reaching the terminal and keeps the caret column honest, since a raw
// control character occupies no width of its own.
inline QuotedArgvToken escape_control_text(
    std::string_view text, size_t offset) {
    return map_escaped_text(
        text, offset,
        [](std::string& out, const Utf8Sequence& at, std::string_view bytes) {
            if (!at.valid || is_control_code_point(at.code)) {
                out += escape_control_code(at.code);
            } else {
                out += bytes;
            }
        });
}

// Returns text with control characters replaced by printable escapes.
inline std::string escaped(std::string_view text) {
    return escape_control_text(text, text.size()).text;
}

// Takes one argv token plus an offset in the original token and returns the
// printable token text plus the corresponding offset in that printed text.
// Tokens with spaces, tabs, quotes, or empty text are shell-quoted, and
// embedded single quotes are escaped.
inline QuotedArgvToken quote_cmdline_token(
    std::string_view token, size_t offset) {
    offset = std::min(offset, token.size());

    // A token needing no shell quoting can still carry something unprintable,
    // so it goes through escaping rather than straight out.
    if (!needs_cmdline_quote(token)) {
        return escape_control_text(token, offset);
    }

    QuotedArgvToken result = map_escaped_text(
        token, offset,
        [](std::string& out, const Utf8Sequence& at, std::string_view bytes) {
            if (at.code == U'\'' && at.valid) {
                out += "'\\''";
            } else if (!at.valid || is_control_code_point(at.code)) {
                out += escape_control_code(at.code);
            } else {
                out += bytes;
            }
        });

    // Wrap the escaped content in quotes, moving the mapped offset past the
    // opening quote.
    result.text.insert(result.text.begin(), '\'');
    result.text.push_back('\'');
    result.offset += 1;
    return result;
}

// Takes a reconstructed command line and caret column, then trims it to a
// bounded window around the caret. Ellipses are inserted when text is removed
// from either side, and the caret column is remapped into the trimmed string.
inline CmdlineContext trim_cmdline_context(CmdlineContext context) {
    if (context.line.size() <= kContextSize) {
        return context;
    }

    size_t original_size = context.line.size();
    size_t begin         = 0;
    if (context.column > kContextSize / 2) {
        begin = context.column - (kContextSize / 2);
    }

    if (begin + kContextSize > context.line.size()) {
        begin = context.line.size() - kContextSize;
    }

    // Both edges snap to character boundaries so a trimmed window never emits
    // half of a multi-byte sequence.
    begin      = utf8_floor(context.line, begin);
    size_t end = utf8_floor(context.line, begin + kContextSize);

    context.column -= begin;
    context.line = context.line.substr(begin, end - begin);

    // Each ellipsis covers whole characters and is rounded up so it always
    // replaces at least the three bytes it costs. Rounding down would let a
    // wide character turn the replacement into an insertion, growing the line
    // past its budget and sliding the caret off the character it names.
    constexpr size_t kEllipsis = 3;
    if (begin != 0) {
        const size_t head = utf8_ceil(context.line, kEllipsis);
        context.line.replace(0, head, "...");
        context.column = context.column > head
                             ? context.column - head + kEllipsis
                             : kEllipsis;
    }

    if (end < original_size && context.line.size() > kEllipsis) {
        const size_t tail =
            utf8_floor(context.line, context.line.size() - kEllipsis);
        context.line.replace(tail, context.line.size() - tail, "...");
    }

    if (!context.line.empty() && context.column >= context.line.size()) {
        context.column = context.line.size() - 1;
    }

    context.column = utf8_floor(context.line, context.column);
    return context;
}

// Returns one argv token with any inline option value replaced by an ellipsis.
//
// The message for an unknown option deliberately names only the spelling, so
// that a value such as "--dbpass=hunter2" keeps its secret out of the
// diagnostic. The context line sits directly above that message and would
// otherwise reconstruct the whole token and hand the secret back.
inline std::string mask_inline_value(std::string_view token) {
    const size_t equals = token.find('=');
    if (equals == std::string_view::npos) {
        return std::string(token);
    }
    return std::string(token.substr(0, equals + 1)) + "...";
}

// Returns whether a diagnostic for this error should hide an inline value.
//
// Both of these name only the option spelling in their message, precisely
// because a value attached to them has no legitimate home and may be a secret.
// The context line sits directly above that message, so it has to agree.
inline bool masks_inline_value(CmdlineErrorType type) {
    return type == CmdlineErrorType::kUnknownOption ||
           type == CmdlineErrorType::kNoValueAllowed;
}

// Takes an error plus the original argv array and builds the single context
// line used by runtime diagnostics. Values that never appeared on the command
// line, such as environment and default values, carry their own line and use it
// directly instead of reconstructing argv.
inline CmdlineContext make_cmdline_context(
    const CmdlineError& error, int argc, const char* const argv[]) {
    const ValueLocation& location = error.location;
    if (!location.source_line().empty()) {
        // This text reaches here unquoted, so it is escaped the same way an
        // argv token would be and the caret offset is remapped through the
        // escaping. A synthesized line only ever describes an environment
        // variable or a default, neither of which can carry an inline option
        // value, so there is nothing here to mask.
        const QuotedArgvToken line =
            escape_control_text(location.source_line(), location.source_column);
        return trim_cmdline_context(
            CmdlineContext{
                .line   = line.text,
                .column = line.offset,
            });
    }

    // A null argv still reaches here because parsing tolerates one and reports
    // the resulting error, so reconstruction has to yield an empty line rather
    // than read through the pointer.
    if (argv == nullptr) {
        argc = 0;
    }

    const size_t count = static_cast<size_t>(argc);
    const size_t caret = location.has_location
                             ? std::min(location.argument_index, count)
                             : count;

    // Renders one token the way the reconstructed line shows it.
    const auto render = [&](size_t index) {
        if (argv[index] == nullptr) {
            return QuotedArgvToken{};
        }

        // argv[0] is shown by its trailing component so the reconstructed
        // command line names the program the same way generated usage does.
        std::string_view text = argv[index];
        if (index == 0) {
            text = program_basename(text);
        }

        // Only the token the caret names is masked. Every other token on the
        // line was accepted and its value is the user's own context.
        std::string masked;
        if (index == caret && masks_inline_value(error.info.type)) {
            masked = mask_inline_value(text);
            text   = masked;
        }

        return quote_cmdline_token(
            text, index == caret ? location.argument_offset : 0);
    };

    // Only tokens near the caret can survive trimming, so the rest are never
    // escaped or quoted. Collecting a full window on each side leaves trimming
    // the same decision it would reach on the whole line: with anything dropped
    // there is more than a window left, so the ellipsis still appears.
    std::vector<std::string> head;
    size_t head_size = 0;
    for (size_t index = caret; index-- > 0 && head_size <= kContextSize;) {
        std::string text = render(index).text;
        head_size += text.size() + 1;
        head.push_back(std::move(text));
    }

    CmdlineContext context;
    for (size_t index = head.size(); index-- > 0;) {
        context.line += head[index];
        context.line.push_back(' ');
    }

    if (caret < count) {
        const QuotedArgvToken token = render(caret);
        context.column              = context.line.size() + token.offset;
        context.line += token.text;

        for (size_t index = caret + 1;
             index < count &&
             context.line.size() <= context.column + kContextSize;
             ++index) {
            context.line.push_back(' ');
            context.line += render(index).text;
        }
    } else {
        // A caret past the last token names the end of the line, which is how a
        // value the command line stopped short of is reported.
        if (!context.line.empty()) {
            context.line.pop_back();
        }
        context.column = context.line.size();
    }

    if (context.column > context.line.size()) {
        context.column = context.line.size();
    }
    return trim_cmdline_context(std::move(context));
}

// Joins message fragments with a separator for compact diagnostics.
inline std::string join_message_values(
    const std::vector<std::string>& values, std::string_view separator) {
    std::string text;
    for (const std::string& value : values) {
        if (!text.empty()) {
            text += separator;
        }
        text += value;
    }
    return text;
}

// Appends the same floating gutter prefix used by generated usage text.
inline void append_diagnostic_prefix(
    std::string& output, const FaceMap& faces, bool color) {
    output += " ";
    output += styled(find_face(faces, "cmdline-rail"), "│", color);
    output += "  ";
}

// Appends the source context and caret line used by runtime diagnostics.
inline void append_cmdline_context(
    std::string& output, const CmdlineContext& context, const FaceMap& faces,
    std::string_view context_face, std::string_view caret_face, bool color) {
    // With nothing to point at, the caller's message still needs the gutter so
    // it lines up with the label above it.
    if (context.line.empty()) {
        append_diagnostic_prefix(output, faces, color);
        return;
    }

    append_diagnostic_prefix(output, faces, color);
    output += styled(find_face(faces, context_face), context.line, color);
    output += "\n";

    // context.column is a byte offset, but the pad below is terminal columns,
    // so the prefix has to be measured rather than counted.
    append_diagnostic_prefix(output, faces, color);
    output.append(
        display_width(std::string_view(context.line).substr(0, context.column)),
        ' ');
    output += styled(find_face(faces, caret_face), "^-- ", color);
}

}  // namespace cmd::internal

namespace cmd {

// Formats only the message portion of a structured runtime parse error.
inline std::string cmdline_error_message(const CmdlineError& error) {
    // Values, option spellings, and custom-type reasons all reach this message
    // straight from argv or from the environment. Escaping the whole record
    // here, rather than at each interpolation below, means a field added later
    // needs one line added in one place instead of a new escape at every
    // message that happens to use it.
    CmdlineErrorInfo info = error.info;
    info.subject          = internal::escaped(info.subject);
    info.value            = internal::escaped(info.value);
    info.type_name        = internal::escaped(info.type_name);
    info.reason           = internal::escaped(info.reason);
    for (std::string& choice : info.choices) {
        choice = internal::escaped(choice);
    }

    switch (info.type) {
        case CmdlineErrorType::kBadChoice:
            return fmt::format(
                "'{}' is not an allowed value for {} (valid: {})", info.value,
                info.subject, internal::join_message_values(info.choices, "|"));

        case CmdlineErrorType::kInvalidValue: {
            std::string message = fmt::format(
                "'{}' is not a valid {} for {}", info.value, info.type_name,
                info.subject);
            if (!info.reason.empty()) {
                message += fmt::format(": {}", info.reason);
            }
            return message;
        }

        case CmdlineErrorType::kUnexpectedArgument:
            return fmt::format("unexpected argument: {}", info.value);

        case CmdlineErrorType::kUnexpectedPositional:
            return fmt::format(
                "unexpected positional argument: {}", info.value);

        case CmdlineErrorType::kUnknownOption:
            return fmt::format("unknown option: {}", info.subject);

        case CmdlineErrorType::kNoValueAllowed:
            return fmt::format("{} does not take a value", info.subject);

        case CmdlineErrorType::kValueRequired:
            return fmt::format("{} requires a value", info.subject);

        case CmdlineErrorType::kRepeatedOption:
            return fmt::format("{} was specified more than once", info.subject);

        case CmdlineErrorType::kMissingArgument:
            return fmt::format("missing positional argument: {}", info.subject);

        case CmdlineErrorType::kMissingOptionValue:
            return fmt::format("missing option value: {}", info.subject);

        case CmdlineErrorType::kNone: return "command-line parsing failed";
    }
    return "command-line parsing failed";
}

}  // namespace cmd

namespace cmd::internal {

// Formats a runtime parse error, including one blank separator line, a
// color-aware label, command-line context, a caret pointing at the error
// location, and the final parser message.
inline std::string format_cmdline_error(
    const CmdlineError& error, int argc, const char* const argv[],
    const FaceMap& faces, bool color) {
    std::string output;
    output += "\n";
    append_diagnostic_prefix(output, faces, color);
    output += styled(find_face(faces, "cmdline-error-label"), "error:", color);
    output += " command-line parsing failed\n";

    CmdlineContext context = make_cmdline_context(error, argc, argv);
    append_cmdline_context(
        output, context, faces, "cmdline-error-context", "cmdline-error-caret",
        color);

    output += styled(
        find_face(faces, "cmdline-error-message"), cmdline_error_message(error),
        color);
    output += "\n";
    return output;
}

// Formats a non-fatal runtime warning using the same context and caret layout
// as errors. This is currently used for invalid environment fallbacks that are
// ignored instead of aborting the parse.
inline std::string format_cmdline_warning(
    const CmdlineError& warning, const FaceMap& faces, bool color) {
    std::string output;
    output += "\n";
    append_diagnostic_prefix(output, faces, color);
    output +=
        styled(find_face(faces, "cmdline-warning-label"), "warning:", color);
    output += " ignoring invalid environment variable\n";

    CmdlineContext context = make_cmdline_context(warning, 0, nullptr);
    append_cmdline_context(
        output, context, faces, "cmdline-warning-context",
        "cmdline-warning-caret", color);

    output += styled(
        find_face(faces, "cmdline-warning-message"),
        cmdline_error_message(warning), color);
    output += "\n";
    return output;
}

// Appends spaces until `current` reaches `target`.
inline void append_spaces(std::string& output, size_t current, size_t target) {
    if (current < target) {
        output.append(target - current, ' ');
    }
}

// One styled run of a usage token: a face name and the text it styles. A token
// is a list of runs, and both the rendered string and the display width derive
// from it, so a width can no longer disagree with what is drawn.
struct Span {
    std::string_view face;
    std::string text;

    Span(std::string_view span_face, std::string_view span_text)
        : face(span_face), text(span_text) {}
};
using Token = std::vector<Span>;

// Returns the terminal-column width of a token, ignoring its styling.
inline size_t token_width(const Token& token) {
    size_t width = 0;
    for (const Span& span : token) {
        width += display_width(span.text);
    }
    return width;
}

// Returns the built-in help switch token.
inline Token help_token() {
    return {
        {"cmdline-attr-bracket",  "["                         },
        {"cmdline-help",          std::string(kHelpLongToken) },
        {"cmdline-opt-separator", "/"                         },
        {"cmdline-help",          std::string(kHelpShortToken)},
        {"cmdline-attr-bracket",  "]"                         },
    };
}

// Returns the positional argument token used in generated usage text.
inline Token arg_usage_token(const PosArg& arg) {
    Token token{
        {"cmdline-arg-bracket", "<"       },
        {arg.face_name,         arg.name()},
        {"cmdline-arg-bracket", ">"       },
    };
    if (char marker = arg.marker(); marker != '\0') {
        token.push_back({"cmdline-arg-repeat", std::string(1, marker)});
    }
    return token;
}

// Appends the pipe-separated choice list to a token.
inline void append_choices(Token& token, const Option& option) {
    for (size_t index = 0; index < option.choices.size(); ++index) {
        if (index != 0) {
            token.push_back({"cmdline-opt-choice-separator", "|"});
        }
        token.push_back({option.value_face_name, option.choices[index]});
    }
}

// Appends the option value placeholder to a token.
inline void append_value_label(Token& token, const Option& option) {
    if (!option.takes_value()) {
        return;
    }

    if (!option.choices.empty()) {
        token.push_back({"cmdline-opt-choice-bracket", "["});
        append_choices(token, option);
        token.push_back({"cmdline-opt-choice-bracket", "]"});
        return;
    }

    if (option.value_label_name().empty()) {
        return;
    }

    token.push_back({"cmdline-opt-value-bracket", "<"});
    token.push_back({option.value_face_name, option.value_label_name()});
    token.push_back({"cmdline-opt-value-bracket", ">"});
}

// Appends the long option spelling to a token.
inline void append_long_form(Token& token, const Option& option) {
    if (option.has_negative_form()) {
        token.push_back({"cmdline-opt-name", "--"});
        token.push_back({"cmdline-opt-toggle", "[no-]"});
        token.push_back({"cmdline-opt-name", option.long_name()});
        return;
    }
    token.push_back({"cmdline-opt-name", option.long_form()});
}

// Returns the option spelling used in generated usage text.
inline Token option_usage_token(const Option& option) {
    Token token;
    if (!option.long_name().empty()) {
        append_long_form(token, option);
        if (!option.short_name().empty()) {
            token.push_back({"cmdline-opt-separator", "/"});
            token.push_back({"cmdline-opt-name", option.short_form()});
        }
    } else {
        token.push_back({"cmdline-opt-name", option.short_form()});
    }

    if (option.takes_value()) {
        token.push_back({"cmdline-opt-value-separator", "="});
        append_value_label(token, option);
    }
    return token;
}

// Returns the option repeat marker used in generated usage text.
inline Token option_repeat_token(const Option& option) {
    switch (option.repeat()) {
        case RepeatPolicy::kAll:
            return {
                {"cmdline-opt-repeat", "+"}
            };
        case RepeatPolicy::kFirst:
            return {
                {"cmdline-opt-repeat", "<"}
            };
        case RepeatPolicy::kLast:
            return {
                {"cmdline-opt-repeat", ">"}
            };
        case RepeatPolicy::kError: return {};
    }
    return {};
}

// Returns the column where positional descriptions should start.
inline size_t positional_description_column(
    const std::vector<SpecLine>& lines, const std::vector<PosArg>& args) {
    size_t column = 0;
    for (const SpecLine& line : lines) {
        if (line.type == LineType::kArg) {
            column = std::max(
                column, token_width(arg_usage_token(args[line.index])) + 2);
        }
    }
    return column;
}

// Returns the absolute column where option description rails should start.
inline size_t option_description_rail_column(
    const std::vector<SpecLine>& lines, const std::vector<Option>& opts) {
    size_t column = 0;
    for (const SpecLine& line : lines) {
        if (line.type != LineType::kOption) {
            continue;
        }

        const Option& option = opts[line.index];
        if (!option.hidden()) {
            column = std::max(
                column,
                line.indent + token_width(option_usage_token(option)) + 2);
        }
    }
    return column;
}

// Returns the absolute column where option attribute blocks should start.
inline size_t option_attribute_column(
    const std::vector<SpecLine>& lines, const std::vector<Option>& opts,
    size_t rail_col) {
    size_t column = 0;
    for (const SpecLine& line : lines) {
        if (line.type != LineType::kOption) {
            continue;
        }

        const Option& option = opts[line.index];
        if (!option.hidden() && !option.default_value.empty()) {
            column = std::max(
                column, rail_col + 3 + display_width(option.description) + 2);
        }
    }
    return column;
}

// Stores the precomputed alignment columns for usage text.
struct UsageColumns {
    size_t arg{};   // Column where positional descriptions begin.
    size_t opt{};   // Column where option description rails begin.
    size_t attr{};  // Column where option attribute blocks begin.
};

// Writes formatted usage text using shared render state.
struct UsageWriter {
    std::string& output;
    const FaceMap& faces;
    const std::vector<PosArg>& args;
    const std::vector<Option>& opts;
    UsageColumns columns;
    bool color{};
    bool in_option_detail{};
    bool pending_option_spacer{};
    size_t option_detail_indent{};

    // Applies `face` to `text` when this writer emits styled output.
    std::string style(fmt::text_style face, std::string_view text) const {
        return styled(face, text, color);
    }

    // Looks up and applies a named usage face.
    std::string style(std::string_view name, std::string_view text) const {
        return style(find_face(faces, name), text);
    }

    // Concatenates a token's runs into styled output.
    std::string render(const Token& token) const {
        std::string out;
        for (const Span& span : token) {
            out += style(span.face, span.text);
        }
        return out;
    }

    // Appends the global usage gutter.
    void append_line_prefix(size_t indent) {
        output += " ";
        output += style("cmdline-rail", "│") + "  ";
        output.append(indent, ' ');
    }

    // Appends one positional argument help line.
    void append_positional(const PosArg& arg, size_t indent) {
        Token token = arg_usage_token(arg);
        append_line_prefix(indent);
        output += render(token);

        append_spaces(
            output, indent + token_width(token), indent + columns.arg);
        output += arg.description + "\n";
    }

    // Appends one option or switch help line.
    void append_option(const Option& option, size_t indent) {
        if (pending_option_spacer) {
            append_blank_line();
            pending_option_spacer = false;
        }

        Token token = option_usage_token(option);
        append_line_prefix(indent);
        output += render(token);

        size_t column = indent + token_width(token);
        append_spaces(output, column, columns.opt > 0 ? columns.opt - 1 : 0);

        std::string marker = render(option_repeat_token(option));
        if (marker.empty()) {
            output += " ";
        } else {
            output += marker;
        }

        output += style("cmdline-description-rail", "│") + " ";
        column = columns.opt + 2 + display_width(option.description);
        output += option.description;

        if (!option.default_value.empty()) {
            append_spaces(output, column, columns.attr);
            output += style("cmdline-attr-bracket", "[");
            output += style("cmdline-attr-default-label", "default: ");
            output += style("cmdline-attr-default-value", option.default_value);
            output += style("cmdline-attr-bracket", "]");
        }
        output += "\n";

        in_option_detail     = true;
        option_detail_indent = indent + 2;
    }

    // Returns a gutter-only blank line for the global usage rail.
    std::string blank_line() const {
        std::string line = " ";
        line += style("cmdline-rail", "│");
        line += "\n";
        return line;
    }

    // Appends a global gutter line with no trailing content.
    void append_blank_line() { output += blank_line(); }

    // Ends an option detail block without inserting an extra separator.
    void reset_option_detail() {
        in_option_detail      = false;
        pending_option_spacer = false;
    }

    // Replaces the final gutter-only line with a plain blank line.
    void float_bottom_blank_line() {
        std::string line = blank_line();
        if (output.size() < line.size()) {
            return;
        }

        size_t offset = output.size() - line.size();
        if (output.compare(offset, line.size(), line) != 0) {
            return;
        }
        output.replace(offset, line.size(), "\n");
    }

    // Appends one preserved spec line in declaration order.
    void append_line(const SpecLine& line) {
        switch (line.type) {
            case LineType::kBlank:  //
                append_blank_line();
                reset_option_detail();
                break;

            case LineType::kHeading:
                append_line_prefix(line.indent);
                output += style("cmdline-heading", line.text) + "\n";
                reset_option_detail();
                break;

            case LineType::kRawText:
                append_line_prefix(
                    in_option_detail ? option_detail_indent : line.indent);
                output += line.text + "\n";
                if (in_option_detail) {
                    pending_option_spacer = true;
                }
                break;

            case LineType::kArg:
                append_positional(args[line.index], line.indent);
                reset_option_detail();
                break;

            case LineType::kOption:
                if (!opts[line.index].hidden()) {
                    append_option(opts[line.index], line.indent);
                } else {
                    reset_option_detail();
                }
                break;
        }
    }
};

// Formats complete usage text for a parsed runtime spec.
inline std::string usage_string(
    std::string_view program, const std::vector<SpecLine>& lines,
    const std::vector<PosArg>& args, const std::vector<Option>& opts,
    const FaceMap& faces, bool color = false) {

    std::string output;
    const UsageLines usage = lines_with_help(lines, opts);

    size_t opt_col = option_description_rail_column(usage.lines, usage.opts);
    UsageColumns columns{
        positional_description_column(usage.lines, args),
        opt_col,
        option_attribute_column(usage.lines, usage.opts, opt_col),
    };

    UsageWriter writer{output, faces, args, usage.opts, columns, color};

    output += "\n";
    writer.append_line_prefix(0);
    output += writer.style("cmdline-usage", "Usage");
    output += writer.style("cmdline-usage-separator", ":");
    // argv[0] is attacker-controlled through execve, and this is the one path
    // that prints it on a successful run, so it is escaped like any other
    // untrusted text rather than trusted for being the program's own name.
    //
    // A program name is absent when argc is zero or argv[0] is null, and a
    // synopsis then reads "Usage: [--help/-h]" rather than carrying a gap where
    // the name would be.
    const std::string name = escaped(program);
    if (name.empty()) {
        output += fmt::format(" {}", writer.render(help_token()));
    } else {
        output += fmt::format(" {} {}", name, writer.render(help_token()));
    }
    for (const PosArg& arg : args) {
        output += fmt::format(" {}", writer.render(arg_usage_token(arg)));
    }
    output += "\n";
    writer.append_blank_line();

    for (const SpecLine& line : usage.lines) {
        writer.append_line(line);
    }

    writer.float_bottom_blank_line();
    return output;
}

// Prints complete usage text for a parsed runtime spec.
inline void print_usage(
    FILE* file, std::string_view program, const std::vector<SpecLine>& lines,
    const std::vector<PosArg>& args, const std::vector<Option>& opts,
    const FaceMap& faces) {
    const bool color = color_enabled(file);
    fmt::print(
        file, "{}", usage_string(program, lines, args, opts, faces, color));
}

// Prints a final diagnostic and exits with the corresponding error status.
[[noreturn]] inline void exit_with_error(
    const CmdlineError& error, int argc, const char* const argv[],
    std::span<const UsageFace> faces) {
    FaceMap face_map = default_faces(faces);
    fmt::print(
        stderr, "{}",
        format_cmdline_error(
            error, argc, argv, face_map, color_enabled(stderr)));

    std::exit(EXIT_FAILURE);
}

}  // namespace cmd::internal

namespace cmd {

// Formats a full runtime diagnostic: the error label, the reconstructed command
// line, a caret under the offending value, and the message.
//
// Callers that use try_parse_cmdline get an error rather than a printed
// diagnostic, so this is how they render the same output parse_cmdline would
// have. Styling follows `target`, since whether color helps depends on where
// the text is going rather than on the error.
inline std::string format_cmdline_error(
    const CmdlineError& error, int argc, const char* const argv[],
    std::span<const UsageFace> faces = {}, FILE* target = stderr) {
    return internal::format_cmdline_error(
        error, argc, argv, internal::default_faces(faces),
        internal::color_enabled(target));
}

}  // namespace cmd
