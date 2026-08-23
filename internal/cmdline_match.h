#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <tuple>
#include <unordered_map>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include "cmdline_error.h"
#include "cmdline_faces.h"
#include "cmdline_model.h"
#include "cmdline_parse.h"
#include "cmdline_print.h"
#include "cmdline_rules.h"
#include "cmdline_typed.h"

// Bridges a type-resolved compile-time spec to one runtime argv invocation.
// TypedSpec has already parsed the spec, checked it, selected C++ value types,
// and defined the accessor result types. This file turns that static metadata
// into owned runtime strings, matches argv tokens, keeps source locations for
// diagnostics, then converts retained values into the typed accessor storage.
//
// Matching is intentionally split into two phases:
//
//   1. process() walks argv and records raw strings plus ValueLocation data.
//   2. materialize() converts raw strings using the resolved Type parsers.
//
// Keeping those phases separate lets --help skip required argument checks, lets
// ignored repeat values remain unparsed, and gives runtime errors enough
// context to point at argv, environment variables, or defaults.

namespace cmd::internal {

// Splits text on a delimiter without trimming or unescaping the parts.
inline std::vector<std::string> split_text(
    std::string_view text, char delimiter) {
    std::vector<std::string> values;
    size_t offset = 0;
    while (offset <= text.size()) {
        size_t next = text.find(delimiter, offset);
        if (next == std::string_view::npos) {
            next = text.size();
        }

        std::string_view value = text.substr(offset, next - offset);
        values.emplace_back(value);
        if (next == text.size()) {
            break;
        }

        offset = next + 1;
    }
    return values;
}

// Splits a pipe-separated option choice list.
inline std::vector<std::string> split_choices(std::string_view text) {
    return split_text(text, '|');
}

// Takes one fallback string from an environment variable or default tag and
// returns the value list to apply to an option. Repeat-all value options split
// on commas, while scalar options preserve the whole string.
inline std::vector<std::string> fallback_values(
    const Option& option, std::string_view text) {
    if (option.takes_value() && option.repeat() == RepeatPolicy::kAll) {
        return split_text(text, ',');
    }
    return {std::string(text)};
}

// Holds one argv token together with the position it occupied.
//
// The position is carried rather than inferred, because a null entry is dropped
// and a token's place in the list is then not its argv index. Diagnostics point
// at the command line by index, so they need the original.
struct ArgvToken {
    std::string text;
    size_t index = 0;
};

// Copies argv into owned tokens.
//
// Slot zero is kept even when null, because the matcher starts past it and
// dropping it would shift every later token down and silently discard the first
// real argument. execve permits a null argv[0], so this is reachable.
inline std::vector<ArgvToken> argv_tokens(int argc, const char* const argv[]) {
    std::vector<ArgvToken> tokens;
    if (argc <= 0 || argv == nullptr) {
        return tokens;
    }

    tokens.reserve(static_cast<size_t>(argc));
    for (int index = 0; index < argc; ++index) {
        if (argv[index] == nullptr && index != 0) {
            continue;
        }

        tokens.push_back(
            {argv[index] == nullptr ? "" : argv[index],
             static_cast<size_t>(index)});
    }
    return tokens;
}

// Returns the user-facing source name for one option value.
inline std::string option_value_context(
    const Option& option, const ValueLocation& location) {
    if (location.origin == ValueOrigin::kEnvironment &&
        !option.env_name().empty()) {
        std::string context = "environment variable ";
        context += option.env_name();
        return context;
    }

    if (location.origin == ValueOrigin::kDefault) {
        std::string context = "default for ";
        context += option.full_name();
        return context;
    }
    return option.full_name();
}

// Checks one retained option value against its explicit choice list. Options
// without choices always pass. Failures preserve the value location so runtime
// diagnostics can point at argv, defaults, or environment context.
inline Expected<void, CmdlineError> check_option_choice(
    const Option& option, std::string_view value,
    const ValueLocation& location) {
    if (option.choices.empty() ||
        std::ranges::find(option.choices, value) != option.choices.end()) {
        return {};
    }

    return Unexpected(
        CmdlineError{
            .code = ErrorCode::kBadArgument,
            .info = choice_info(
                option_value_context(option, location), value, option.choices),
            .location = location,
        });
}

// Builds the argv spelling for one short option name.
inline std::string short_option_token(char name) {
    return {'-', name};
}

// Returns whether a value option selects its default rather than consuming the
// next token. A lone dash and negative numbers remain values. Callers handle
// inline values before asking this question.
inline bool selects_default_value(
    const Option& option, bool has_next, std::string_view next) {
    return !option.default_value.empty() &&
           (!has_next || (next.size() > 1 && next.front() == '-' &&
                          !is_negative_number(next)));
}

// Caps how many occurrences of a switch are counted. A single argv token holds
// as many short switches as it has bytes, so the count is driven by the length
// of the input rather than by anything the spec bounds. Linux caps one argv
// string at 128 KiB, so counting past that says nothing a user could mean.
inline constexpr int kMaxOccurrences = 128 * 1024;

// Describes the result of trying one argv parser rule. Rules report how many
// tokens they consumed, while accept() applies cursor movement centrally.
struct Step {
    int consumed = 0;

    // Returns a no-match parser step.
    static Step no_match() { return {}; }

    // Returns a parser step that consumed argv tokens.
    static Step consumed_tokens(int count) { return {count}; }

    // Returns whether the rule matched the current token.
    bool matched() const { return consumed != 0; }
};

// Stores one recorded value together with where it came from. Keeping the two
// in one object is what makes them impossible to get out of step; they were
// once parallel vectors whose equal length several call sites re-checked.
struct RawValue {
    std::string text;
    ValueLocation location;
};

// Stores raw values captured for one positional argument. These remain
// unconverted until materialize() so structural matching and type parsing stay
// separate.
struct RawArg {
    std::vector<RawValue> values;
};

// Stores raw values and occurrence state for one option. `is_set` is the
// effective option state after repeat policy is applied, while `specified`
// tracks whether the command line mentioned the option even if an ignored
// repeat value was not retained.
struct RawOpt {
    bool is_set    = false;
    bool specified = false;
    int count      = 0;
    std::vector<RawValue> values;
};

// Stores the complete argv match result before typed materialization. This is
// the boundary between token matching and value conversion.
struct RawCmdline {
    bool help_requested = false;
    std::vector<RawArg> args;
    std::vector<RawOpt> opts;
    std::vector<CmdlineError> warnings;
};

// Stores one parsed invocation. Runtime metadata comes from Spec, raw state is
// filled by process(), and typed data slots are filled by materialize().
template <typename Spec>
class Invocation {
 public:
    using ArgDataTuple = typename Spec::ArgDataTuple;
    using OptDataTuple = typename Spec::OptDataTuple;

    template <size_t kIndex>
    using ArgData = typename Spec::template ArgData<kIndex>;

    template <size_t kIndex>
    using OptData = typename Spec::template OptData<kIndex>;

    // Builds a command line whose only parsed state is help requested, without
    // looking at argv beyond its program name. Tests use it to inspect the
    // runtime model a spec produces without having to satisfy that spec.
    static Invocation help(
        int argc, const char* const argv[],
        std::span<const UsageFace> faces = {}) {
        Invocation cmdline(program_name(argc, argv), faces);
        cmdline._raw.help_requested = true;
        return cmdline;
    }

    // Parses `argv` using a type-resolved spec checked at compile time. The
    // result owns both the printable spec model and the typed accessor values.
    static Expected<Invocation, CmdlineError> parse(
        int argc, const char* const argv[],
        std::span<const UsageFace> faces = {}) {
        Invocation cmdline(program_name(argc, argv), faces);
        cmdline._argc   = argc;
        cmdline._tokens = argv_tokens(argc, argv);

        // Help outranks any parse error, so it is looked for before matching
        // starts. The scan consults the option table so that a token standing
        // in value position is never mistaken for the help switch.
        if (cmdline.tokens_request_help()) {
            cmdline._raw.help_requested = true;
            return cmdline;
        }

        Expected<void, CmdlineError> result = cmdline.process();
        if (!result) {
            return Unexpected(result.error());
        }

        if (!cmdline.help_requested()) {
            result = cmdline.materialize();
            if (!result) {
                return Unexpected(result.error());
            }
        }
        return cmdline;
    }

    // Returns whether a built-in help spelling was present.
    bool help_requested() const { return _raw.help_requested; }

    // Prints generated usage text to `file`.
    void usage(FILE* file = stdout) const {
        print_usage(file, _program, _lines, _args, _opts, _faces);
    }

    // Returns non-fatal warnings encountered while parsing values.
    const std::vector<CmdlineError>& warnings() const { return _raw.warnings; }

    // Prints all non-fatal runtime warnings to `file`.
    void print_warnings(FILE* file = stderr) const {
        for (const CmdlineError& warning : _raw.warnings) {
            fmt::print(
                file, "{}",
                format_cmdline_warning(warning, _faces, color_enabled(file)));
        }
    }

    // Returns the declared positional arguments.
    const std::vector<PosArg>& args() const { return _args; }

    // Returns the declared options and switches.
    const std::vector<Option>& opts() const { return _opts; }

    // Returns the runtime face map used for generated diagnostics.
    const FaceMap& faces() const { return _faces; }

    // Returns a typed positional result for one argument accessor.
    template <FixedString kName>
    decltype(auto) arg() const;

    // Returns a typed option value, switch state, or count.
    template <FixedString kName>
    decltype(auto) opt() const;

    // Returns whether an option spelling was present on argv.
    template <FixedString kName>
    bool set() const;

 private:
    // Records a non-fatal runtime warning.
    void warn(CmdlineError warning) {
        _raw.warnings.push_back(std::move(warning));
    }

    // Builds the error for a positional argument that received no value. The
    // caret sits one past the last argv token, since what is wrong with the
    // command line is the place where something should have been and is not.
    CmdlineError missing_argument_error(const PosArg& arg) const {
        return make_error(
            ErrorCode::kUnderflow,
            subject_info(CmdlineErrorType::kMissingArgument, arg.name()),
            static_cast<size_t>(_argc));
    }

    // Builds runtime metadata and stores the originating program name. This
    // copies the compile-time spec into owned strings, then indexes option
    // spellings for runtime matching.
    Invocation(std::string program, std::span<const UsageFace> faces)
        : _program(std::move(program)), _faces(default_faces(faces)) {
        add_lines();
        index_options();
        _raw.args.resize(_args.size());
        _raw.opts.resize(_opts.size());
    }

    // Parses the recorded values for one option using the resolved value type.
    template <SpecType Type>
    Expected<std::vector<typename Type::type>, CmdlineError>
    parse_option_values(const Option& option, const RawOpt& raw);

    // Materializes one positional argument data value from raw argv values.
    template <size_t kIndex>
    Expected<ArgData<kIndex>, CmdlineError> parse_arg_data() const;

    // Materializes one option data value from raw argv values and fallbacks.
    template <size_t kIndex>
    Expected<OptData<kIndex>, CmdlineError> parse_opt_data();

    // Materializes every positional argument into data slots.
    template <size_t kIndex = 0, typename... Values>
    Expected<ArgDataTuple, CmdlineError> parse_arg_data_all(
        Values&&... values) const;

    // Materializes every option into data slots.
    template <size_t kIndex = 0, typename... Values>
    Expected<OptDataTuple, CmdlineError> parse_opt_data_all(Values&&... values);

    // Walks the argv tokens while preserving source locations for
    // diagnostics. The position is a plain index rather than a cursor object
    // holding a span, because such a span would point into whichever object it
    // was copied from and this type is copyable.

    // Returns whether no user tokens remain.
    bool argv_done() const { return _cursor >= _tokens.size(); }

    // Returns whether a token exists at the cursor plus `offset`.
    bool argv_has(int offset = 0) const {
        if (offset < 0) {
            return false;
        }
        return _cursor + static_cast<size_t>(offset) < _tokens.size();
    }

    // Returns the token at the cursor plus `offset`, or empty text if absent.
    std::string_view argv_peek(int offset = 0) const {
        if (!argv_has(offset)) {
            return {};
        }
        return _tokens[_cursor + static_cast<size_t>(offset)].text;
    }

    // Returns the source location for the cursor plus `offset`.
    ValueLocation argv_location(int offset = 0) const {
        if (!argv_has(offset)) {
            return {};
        }
        return ValueLocation::argv(
            _tokens[_cursor + static_cast<size_t>(offset)].index);
    }

    // Returns the source location for the current token plus a caret offset.
    ValueLocation argv_location_at(size_t offset) const {
        return argv_location().with_offset(offset);
    }

    // Advances the cursor by `count` tokens.
    void argv_drop(int count = 1) { _cursor += static_cast<size_t>(count); }

    // Returns the originating program name from argv.
    static std::string program_name(int argc, const char* const argv[]) {
        if (argc > 0 && argv != nullptr && argv[0] != nullptr) {
            return std::string(program_basename(argv[0]));
        }
        return "";
    }

    // Finds the declared option index matched by one argv token.
    std::optional<size_t> find_option_index(std::string_view token) const {
        auto found = _option_index.find(token);
        if (found == _option_index.end()) {
            return {};
        }
        return found->second;
    }

    // Adds every argv spelling one option answers to. One option record serves
    // --long, -s, and --no-long, so each spelling names the same index.
    void index_option(size_t index) {
        const Option& option = _opts[index];
        if (!option.long_name().empty()) {
            _option_index.insert_or_assign(option.long_form(), index);
        }

        if (!option.short_name().empty()) {
            _option_index.insert_or_assign(option.short_form(), index);
        }

        if (option.has_negative_form()) {
            _option_index.insert_or_assign(option.negative_form(), index);
        }
    }

    // Builds the token lookup after all options have been materialized, so the
    // matcher does one hash lookup per token rather than scanning every option.
    void index_options() {
        _option_index.clear();
        _option_index.reserve(_opts.size() * 3);

        for (size_t index = 0; index < _opts.size(); ++index) {
            index_option(index);
        }
    }

    // Copies a compile-time range into a runtime string.
    static std::string to_string(TextRange range) {
        return std::string(range.view(Spec::raw.source));
    }

    // Copies a range while dropping the backslash ahead of any escapable
    // character.
    static std::string unescaped(TextRange range, std::string_view escapable) {
        std::string_view text = range.view(Spec::raw.source);
        std::string output;
        output.reserve(text.size());
        unescape_into(
            text, escapable, [&output](char ch) { output.push_back(ch); });
        return output;
    }

    // Copies a description range, where a bracket may be escaped.
    static std::string to_description(TextRange range) {
        return unescaped(range, kDescriptionEscapes);
    }

    // Copies a default value range, where only a quoted default escapes.
    static std::string to_default_value(TextRange range, bool unescape) {
        return unescaped(range, unescape ? kQuotedDefaultEscapes : "");
    }

    // Converts one compile-time positional argument into runtime metadata. The
    // selected Type gives the C++ type name; the face comes from the written
    // `:type`, or from the argument's own name when the spec wrote none.
    template <size_t kIndex>
    static PosArg make_arg() {
        using Type = typename Spec::template ArgType<kIndex>;

        PosArg arg;
        arg.spec        = Spec::arg_spec(kIndex);
        arg.source      = Spec::raw.source.view();
        arg.type_name   = Type::name;
        arg.face_name   = Spec::raw.arg_face_name(kIndex);
        arg.description = to_description(arg.spec.description);
        return arg;
    }

    // Converts one compile-time option into runtime metadata. A choice option
    // has no written type, so it resolves to the string type on its own; the
    // resolved metadata needs no override.
    template <size_t kIndex>
    static Option make_option() {
        using Type = typename Spec::template OptType<kIndex>;

        Option option;
        option.spec            = Spec::opt_spec(kIndex);
        option.source          = Spec::raw.source.view();
        option.type_name       = Type::name;
        option.value_face_name = Spec::raw.opt_type_name(kIndex);
        option.description     = to_description(option.spec.description);
        option.default_value   = to_default_value(
            option.spec.default_value, option.spec.default_quoted);
        if (option.spec.choices) {
            option.choices = split_choices(
                std::string(option.spec.choices.view(option.source)));
        }
        return option;
    }

    // Builds the runtime representation of every declared line.
    //
    // Only argument and option lines need their index at compile time, to reach
    // the type resolved for them, so those two are expanded per declaration and
    // the lines themselves are walked at runtime. A spec is mostly prose, and
    // prose costs no instantiations this way.
    void add_lines() {
        _args.resize(Spec::narg);
        _opts.resize(Spec::nopt);

        for_each_index<0, Spec::narg>(
            [this](auto index) { _args[index] = make_arg<index>(); });
        for_each_index<0, Spec::nopt>(
            [this](auto index) { _opts[index] = make_option<index>(); });

        // Lines keep declaration order because usage output follows the spec.
        for (size_t index = 0; index < Spec::nline; ++index) {
            const LineSpec& line = Spec::raw.lines[index];
            switch (line.type) {
                case LineType::kBlank:
                    _lines.push_back(SpecLine::make_blank());
                    break;

                case LineType::kHeading:
                    _lines.push_back(
                        SpecLine::make_heading(
                            to_string(line.text), line.indent));
                    break;

                case LineType::kRawText:
                    _lines.push_back(
                        SpecLine::make_raw_text(
                            to_string(line.text), line.indent));
                    break;

                case LineType::kArg:
                    _lines.push_back(
                        SpecLine::make_pos_arg(line.index, line.indent));
                    break;

                case LineType::kOption:
                    _lines.push_back(
                        SpecLine::make_option(line.index, line.indent));
                    break;
            }
        }
    }

    // Builds a runtime error that points at an argv token or the line end.
    static CmdlineError make_error(
        ErrorCode code, CmdlineErrorInfo info, size_t argument_index,
        size_t argument_offset = 0) {
        return CmdlineError{
            .code     = code,
            .info     = std::move(info),
            .location = ValueLocation::argv(argument_index, argument_offset),
        };
    }

    // Builds a runtime error from a recorded value source.
    static CmdlineError make_error(
        ErrorCode code, CmdlineErrorInfo info, const ValueLocation& location) {
        return CmdlineError{
            .code     = code,
            .info     = std::move(info),
            .location = location,
        };
    }

    // Accepts a rule result and advances argv when the rule matched. Rules
    // describe what happened, while this helper owns cursor movement.
    Expected<bool, CmdlineError> accept(Expected<Step, CmdlineError> step) {
        if (!step) {
            return Unexpected(step.error());
        }

        if (!step->matched()) {
            return false;
        }

        argv_drop(step->consumed);
        return true;
    }

    // Expects a rule result to match and advances argv after success. This is
    // used for the fallback positional path where failure means the token was
    // not recognized by any rule.
    Expected<void, CmdlineError> expect(Expected<Step, CmdlineError> step) {
        Expected<bool, CmdlineError> matched = accept(std::move(step));
        if (!matched) {
            return Unexpected(matched.error());
        }

        if (!*matched) {
            return Unexpected(make_error(
                ErrorCode::kBadArgument,
                value_info(CmdlineErrorType::kUnexpectedArgument, argv_peek()),
                argv_location()));
        }
        return {};
    }

    // Matches the `--` option terminator.
    Expected<Step, CmdlineError> stop_token() {
        if (!_positional_only && argv_peek() == "--") {
            _positional_only = true;
            return Step::consumed_tokens(1);
        }
        return Step::no_match();
    }

    // Matches an option or short-switch block at the current token. A bare "-"
    // is positional and "--" is handled by stop_token() before this rule.
    Expected<Step, CmdlineError> option_token() {
        std::string_view token = argv_peek();
        if (_positional_only || token == "-" || !token.starts_with("-")) {
            return Step::no_match();
        }

        // No option name may begin with a digit, so a dash followed by one can
        // only be a value. Testing this before the switch-block rule is what
        // keeps a run such as "-55" from decomposing into repeated switches.
        if (is_negative_number(token)) {
            return Step::no_match();
        }

        if (is_short_switch_block(token)) {
            return consume_short_switch_block(token);
        }
        return consume_option(token);
    }

    // Matches a positional argument at the current token.
    Expected<Step, CmdlineError> argument_token() {
        Expected<void, CmdlineError> result = consume_positional(argv_peek());
        if (!result) {
            return Unexpected(result.error());
        }
        return Step::consumed_tokens(1);
    }

    // Returns whether one token is a block of single-letter switches. Blocks
    // are accepted only when every character names a valueless switch.
    bool is_short_switch_block(std::string_view token) const {
        if (token.size() <= 2 || token.front() != '-' || token[1] == '-') {
            return false;
        }

        for (size_t pos = 1; pos < token.size(); ++pos) {
            if (is_help_short_name(token[pos])) {
                continue;
            }

            std::string short_token     = short_option_token(token[pos]);
            std::optional<size_t> index = find_option_index(short_token);
            if (!index || _opts[*index].takes_value()) {
                return false;
            }
        }
        return true;
    }

    // Consumes one token as a block of single-letter switches.
    Expected<Step, CmdlineError> consume_short_switch_block(
        std::string_view token) {
        for (size_t pos = 1; pos < token.size(); ++pos) {
            if (is_help_short_name(token[pos])) {
                _raw.help_requested = true;
                continue;
            }

            std::string short_token     = short_option_token(token[pos]);
            std::optional<size_t> index = find_option_index(short_token);
            if (!index) {
                return Unexpected(  //
                    make_error(
                        ErrorCode::kUnknown,
                        subject_info(
                            CmdlineErrorType::kUnknownOption, short_token),
                        argv_location_at(pos)));
            }

            const Option& option = _opts[*index];
            RawOpt& raw          = _raw.opts[*index];
            Expected<void, CmdlineError> result =
                set_switch(option, raw, true, argv_location_at(pos));
            if (!result) {
                return Unexpected(result.error());
            }
        }
        return Step::consumed_tokens(1);
    }

    // Consumes one option token and any required following value. Long and
    // short value options support both a following token and the explicit
    // "=value" form, while attached short values such as -ovalue are rejected
    // elsewhere.
    Expected<Step, CmdlineError> consume_option(std::string_view token) {
        std::string option_token(token);
        std::optional<std::string> inline_value;
        size_t equals = option_token.find('=');
        if (equals != std::string::npos) {
            inline_value = option_token.substr(equals + 1);
            option_token.erase(equals);
        }

        std::optional<size_t> index = find_option_index(option_token);
        if (!index && is_help_token(option_token)) {
            if (inline_value) {
                return Unexpected(make_error(
                    ErrorCode::kBadArgument,
                    subject_info(
                        CmdlineErrorType::kNoValueAllowed, option_token),
                    argv_location_at(equals)));
            }
            _raw.help_requested = true;
            return Step::consumed_tokens(1);
        }

        if (!index) {
            // Naming the spelling rather than the whole token keeps an inline
            // value, which may be a secret, out of the diagnostic.
            return Unexpected(make_error(
                ErrorCode::kUnknown,
                subject_info(CmdlineErrorType::kUnknownOption, option_token),
                argv_location()));
        }

        const Option& option = _opts[*index];
        RawOpt& raw          = _raw.opts[*index];
        if (!option.takes_value()) {
            return consume_switch_option(
                option, raw, option_token, inline_value);
        }
        return consume_value_option(
            option, raw, option_token, inline_value, equals);
    }

    // Consumes one option token that does not take a value.
    Expected<Step, CmdlineError> consume_switch_option(
        const Option& option, RawOpt& raw, std::string_view option_token,
        const std::optional<std::string>& inline_value) {
        if (inline_value) {
            return Unexpected(make_error(
                ErrorCode::kBadArgument,
                subject_info(CmdlineErrorType::kNoValueAllowed, option_token),
                argv_location_at(option_token.size())));
        }

        const std::string negative = option.negative_form();
        bool enabled = negative.empty() || option_token != negative;
        Expected<void, CmdlineError> result =
            set_switch(option, raw, enabled, argv_location());
        if (!result) {
            return Unexpected(result.error());
        }
        return Step::consumed_tokens(1);
    }

    // Consumes one option token that takes a value. If no inline value is
    // present the next argv token is consumed greedily. An option with a
    // declared default selects it when no token follows or the next token is
    // option-shaped. An option-shaped override uses the inline =value form.
    Expected<Step, CmdlineError> consume_value_option(
        const Option& option, RawOpt& raw, std::string_view option_token,
        const std::optional<std::string>& inline_value, size_t equals) {
        std::string value;
        ValueLocation value_location;
        ValueLocation repeat_location = argv_location();
        int skip                      = 1;
        if (inline_value) {
            value           = *inline_value;
            value_location  = argv_location_at(equals + 1);
            repeat_location = value_location;

        } else if (selects_default_value(option, argv_has(1), argv_peek(1))) {
            value          = option.default_value;
            value_location = ValueLocation::default_value(value);

        } else {
            if (!argv_has(1)) {
                return Unexpected(make_error(
                    ErrorCode::kIncomplete,
                    subject_info(
                        CmdlineErrorType::kValueRequired, option_token),
                    argv_location()));
            }

            value_location  = argv_location(1);
            repeat_location = value_location;
            value           = argv_peek(1);
            skip            = 2;
        }

        Expected<void, CmdlineError> result =
            set_value(option, raw, value, value_location, repeat_location);
        if (!result) {
            return Unexpected(result.error());
        }
        return Step::consumed_tokens(skip);
    }

    // Consumes one positional argument token. Scalar positionals advance the
    // current argument index, while a final variadic positional keeps accepting
    // remaining values.
    Expected<void, CmdlineError> consume_positional(std::string_view token) {
        // The index only advances past an argument that takes one value, so
        // reaching the end means the last argument was not variadic and every
        // declared argument is filled. A variadic one keeps its own index and
        // collects the rest below.
        const std::vector<PosArg>& args = _args;
        if (_arg_index >= args.size()) {
            return Unexpected(make_error(
                ErrorCode::kOverflow,
                value_info(CmdlineErrorType::kUnexpectedPositional, token),
                argv_location()));
        }

        const PosArg& arg = args[_arg_index];
        RawArg& raw       = _raw.args[_arg_index];
        raw.values.push_back({std::string(token), argv_location()});
        if (!arg.accepts_many()) {
            ++_arg_index;
        }
        return {};
    }

    // Records a switch occurrence. Count switches accumulate, first/last
    // switches apply repeat policy, and ordinary switches reject repeats.
    Expected<void, CmdlineError> set_switch(
        const Option& option, RawOpt& raw, bool enabled,
        const ValueLocation& location) {
        if (option.count_occurrences()) {
            raw.is_set    = true;
            raw.specified = true;
            raw.count     = std::min(raw.count + 1, kMaxOccurrences);
            return {};
        }

        if (option.repeat() == RepeatPolicy::kError && raw.count != 0) {
            return Unexpected(make_error(
                ErrorCode::kAlreadySet,
                subject_info(
                    CmdlineErrorType::kRepeatedOption, option.full_name()),
                location));
        }

        if (option.repeat() == RepeatPolicy::kFirst && raw.count != 0) {
            raw.specified = true;
            return {};
        }

        raw.is_set    = enabled;
        raw.specified = true;
        raw.count     = std::min(raw.count + 1, kMaxOccurrences);
        return {};
    }

    // Records one value-option occurrence. A selected default uses the usual
    // fallback splitting rule before storage.
    // Only retained values are type-checked later, so ignored first/last
    // repeats can safely contain values invalid for the type.
    Expected<void, CmdlineError> set_value(
        const Option& option, RawOpt& raw, std::string value,
        ValueLocation value_location, const ValueLocation& repeat_location) {
        if (option.repeat() == RepeatPolicy::kError && raw.is_set) {
            return Unexpected(make_error(
                ErrorCode::kAlreadySet,
                subject_info(
                    CmdlineErrorType::kRepeatedOption, option.full_name()),
                repeat_location));
        }

        if (option.repeat() == RepeatPolicy::kFirst && raw.is_set) {
            raw.specified = true;
            raw.count     = std::min(raw.count + 1, kMaxOccurrences);
            return {};
        }

        if (option.repeat() == RepeatPolicy::kLast && raw.is_set) {
            raw.values.clear();
        }

        raw.is_set    = true;
        raw.specified = true;
        raw.count     = std::min(raw.count + 1, kMaxOccurrences);
        if (value_location.origin == ValueOrigin::kDefault) {
            size_t offset = 0;
            for (std::string& item : fallback_values(option, value)) {
                const size_t size = item.size();
                raw.values.push_back(
                    {std::move(item), value_location.with_offset(offset)});
                offset += size + 1;
            }
        } else {
            raw.values.push_back({std::move(value), std::move(value_location)});
        }
        return {};
    }

    // Checks retained option values against explicit choice lists before
    // materialization. Unselected environment and default fallbacks are
    // checked later if materialization needs them.
    Expected<void, CmdlineError> validate_choices() const {
        for (size_t opt = 0; opt < _opts.size(); ++opt) {
            const Option& option = _opts[opt];
            const RawOpt& raw    = _raw.opts[opt];
            for (const RawValue& value : raw.values) {
                Expected<void, CmdlineError> choice =
                    check_option_choice(option, value.text, value.location);
                if (!choice) {
                    return Unexpected(choice.error());
                }
            }
        }
        return {};
    }

    // Checks final retained argv parse state before typed materialization. Help
    // is an escape hatch, so missing required values do not block usage output.
    //
    // Missing positionals are deliberately not checked here. They are reported
    // during materialization instead, so that a value the user actually typed
    // is diagnosed before they are told about one they left out.
    Expected<void, CmdlineError> finish() { return validate_choices(); }

    // Returns whether one option token draws its value from the token after
    // it. Tokens carrying an inline value, tokens that name no declared option,
    // and bare defaulted options followed by an option-shaped token consume
    // nothing.
    bool takes_next_token(
        std::string_view token, bool has_next, std::string_view next) const {
        if (token.size() < 2 || token.front() != '-' ||
            token.find('=') != std::string_view::npos) {
            return false;
        }

        std::optional<size_t> index = find_option_index(token);
        return has_next && index && _opts[*index].takes_value() &&
               !selects_default_value(_opts[*index], has_next, next);
    }

    // Returns whether a short-switch block asks for help. Every other letter
    // has to name a declared valueless switch, so a token that merely happens
    // to contain an 'h' is left for the parser to reject.
    bool block_requests_help(std::string_view token) const {
        if (!is_short_switch_block(token)) {
            return false;
        }

        for (size_t pos = 1; pos < token.size(); ++pos) {
            if (is_help_short_name(token[pos])) {
                return true;
            }
        }
        return false;
    }

    // Returns whether the tokens ask for help before any '--'. Values
    // are stepped over so that a value such as '-hello' does not read as the
    // help switch.
    bool tokens_request_help() const {
        for (size_t index = 1; index < _tokens.size(); ++index) {
            std::string_view token(_tokens[index].text);
            if (token == "--") {
                return false;
            }

            if (is_help_token(token) || block_requests_help(token)) {
                return true;
            }

            const bool has_next = index + 1 < _tokens.size();
            const std::string_view next =
                has_next ? _tokens[index + 1].text : std::string_view{};
            if (takes_next_token(token, has_next, next)) {
                ++index;
            }
        }
        return false;
    }

    // Consumes argv tokens and records matched argument and option values. The
    // rule order is "--" terminator, option token, then positional token.
    Expected<void, CmdlineError> process() {
        _cursor = 1;
        while (!argv_done()) {
            Expected<bool, CmdlineError> stopped = accept(stop_token());
            if (!stopped) {
                return Unexpected(stopped.error());
            }

            if (*stopped) {
                continue;
            }

            Expected<bool, CmdlineError> optioned = accept(option_token());
            if (!optioned) {
                return Unexpected(optioned.error());
            }

            if (*optioned) {
                continue;
            }

            Expected<void, CmdlineError> argued = expect(argument_token());
            if (!argued) {
                return Unexpected(argued.error());
            }
        }
        return finish();
    }

    // Materializes raw argv state into typed accessor data. This is called only
    // after token matching succeeds and help was not requested.
    Expected<void, CmdlineError> materialize();

    // Runtime copy of the checked spec, stored as owned strings for usage and
    // diagnostics.
    std::string _program;
    std::vector<SpecLine> _lines;
    std::vector<PosArg> _args;
    std::vector<Option> _opts;

    // Lookup indexes used while matching argv option tokens.
    // Every accepted spelling to the index of the option it names. Indices come
    // from a loop over _opts, so one found here is always in range.
    std::unordered_map<std::string, size_t, TextHash, std::equal_to<>>
        _option_index;

    // Runtime formatting policy and raw parse state.
    FaceMap _faces;
    RawCmdline _raw;
    std::vector<ArgvToken> _tokens;

    // Position within _tokens, starting past the program name. Storing an index
    // rather than a span keeps a copy of this object pointing at its own
    // tokens instead of at the tokens of whatever it was copied from.
    size_t _cursor = 1;

    // Typed accessor storage, present once raw matching and conversion succeed.
    // One optional holds each whole tuple rather than one per element, so a
    // value type needs no default constructor to be stored here.
    std::optional<ArgDataTuple> _arg_data;
    std::optional<OptDataTuple> _opt_data;

    // Cursor state used only while process() is walking argv.
    size_t _arg_index     = 0;
    bool _positional_only = false;

    // Original argv length, kept so a missing value can point one past the end
    // of the command line the user typed.
    int _argc = 0;
};

// Reports reading a typed value from a command line that has none, and does not
// return. Conversion is skipped for a help request, so an accessor read while
// help_requested() holds is a program error rather than a value.
[[noreturn]] inline void read_without_values() {
    std::fputs(
        "cmdline: read a typed value from a command line that requested help\n",
        stderr);
    std::abort();
}

// Returns one converted value out of a data tuple.
//
// A help request converts nothing, so there is no value to return. A type that
// can be default-constructed yields one, which is the same inert answer such an
// accessor has always given. A type that cannot has no such answer available,
// and reporting that beats returning something invented.
template <size_t kIndex, typename Tuple>
const std::tuple_element_t<kIndex, Tuple>& value_at(
    const std::optional<Tuple>& values) {
    using Value = std::tuple_element_t<kIndex, Tuple>;
    if (values) {
        return std::get<kIndex>(*values);
    }

    if constexpr (std::is_default_constructible_v<Value>) {
        static const Value empty{};
        return empty;
    } else {
        read_without_values();
    }
}

// Builds a runtime typed-parse error for one parsed value.
inline CmdlineError make_typed_value_error(
    std::string_view name, std::string_view type_name, std::string_view value,
    const ValueLocation& location, std::string_view reason) {
    return CmdlineError{
        .code     = ErrorCode::kBadArgument,
        .info     = typed_value_info(name, type_name, value, reason),
        .location = location,
    };
}

// Borrows recorded values and their source locations for typed parsing.
using OptionValueView = std::span<const RawValue>;

// Owns fallback option values long enough to expose a borrowed value view.
struct OwnedOptionValues {
    std::vector<RawValue> values;

    // Returns a view over the owned fallback values.
    OptionValueView view() const { return values; }
};

// Builds owned fallback values and source locations using one location policy.
//
// Splitting applies to the values alone. Every location names the whole string
// the user actually set, with the caret moved onto the piece it came from,
// because a diagnostic quoting "TAGS=two" for an environment holding
// "TAGS=1,two,3" shows a line nobody ever wrote and hides where the trouble is.
template <typename MakeLocation>
inline OwnedOptionValues fallback_option_values(
    const Option& option, std::string_view text, MakeLocation location_for) {
    OwnedOptionValues raw;
    const ValueLocation whole = location_for(text);

    size_t offset = 0;
    for (const std::string& item : fallback_values(option, text)) {
        raw.values.push_back({item, whole.with_offset(offset)});

        // Values were split on commas, so the next one starts past this one
        // and the separator that ended it.
        offset += item.size() + 1;
    }
    return raw;
}

// Builds default option values for typed parsing after an env fallback fails.
inline OwnedOptionValues default_values(const Option& option) {
    return fallback_option_values(
        option, option.default_value, [](std::string_view whole) {
            return ValueLocation::default_value(whole);
        });
}

// Builds environment option values as typed parsing candidates.
inline OwnedOptionValues environment_values(
    const Option& option, std::string_view value) {
    return fallback_option_values(
        option, value, [&option](std::string_view whole) {
            return ValueLocation::environment(option.env_name(), whole);
        });
}

// Parses one typed value and converts parser failures to CmdlineError.
template <SpecType Type>
Expected<typename Type::type, CmdlineError> parse_typed_value(
    std::string_view name, std::string_view value,
    const ValueLocation& location) {
    auto parsed = Type::parse(value);
    if (!parsed) {
        return Unexpected(make_typed_value_error(
            name, Type::name, value, location, parsed.error().error_message()));
    }
    return std::move(*parsed);
}

// Parses positional values with one selected command-line type.
template <SpecType Type>
Expected<std::vector<typename Type::type>, CmdlineError> parse_arg_values(
    const PosArg& arg, const RawArg& raw) {
    std::vector<typename Type::type> result;
    result.reserve(raw.values.size());
    for (const RawValue& raw_value : raw.values) {
        Expected<typename Type::type, CmdlineError> value =
            parse_typed_value<Type>(
                arg.name(), raw_value.text, raw_value.location);
        if (!value) {
            return Unexpected(value.error());
        }

        result.push_back(std::move(*value));
    }
    return result;
}

// Parses option values with one selected command-line type.
template <SpecType Type>
Expected<std::vector<typename Type::type>, CmdlineError>
parse_option_value_view(const Option& option, OptionValueView raw) {
    std::vector<typename Type::type> result;
    result.reserve(raw.size());
    for (const RawValue& raw_value : raw) {
        const ValueLocation& location = raw_value.location;
        if (location.origin != ValueOrigin::kArgv) {
            Expected<void, CmdlineError> choice =
                check_option_choice(option, raw_value.text, location);
            if (!choice) {
                return Unexpected(choice.error());
            }
        }

        std::string context = option_value_context(option, location);
        Expected<typename Type::type, CmdlineError> value =
            parse_typed_value<Type>(context, raw_value.text, location);
        if (!value) {
            return Unexpected(value.error());
        }

        result.push_back(std::move(*value));
    }
    return result;
}

// Parses option values, resolving argv, environment, and default in that order.
//
// An invalid environment value is a warning rather than an error while another
// source can still satisfy the option, since a stale variable should not fail a
// program that has a default. When no default is set and the option is
// required, the invalid value is the reason the option cannot be satisfied, so
// its parse error is reported rather than a bare missing value.
template <typename Spec>
template <SpecType Type>
Expected<std::vector<typename Type::type>, CmdlineError>
Invocation<Spec>::parse_option_values(
    const Option& option, const RawOpt& option_values) {
    if (option_values.is_set) {
        return parse_option_value_view<Type>(option, option_values.values);
    }

    if (!option.env_name().empty()) {
        if (const char* value =
                std::getenv(std::string(option.env_name()).c_str())) {
            OwnedOptionValues env = environment_values(option, value);
            Expected<std::vector<typename Type::type>, CmdlineError> parsed =
                parse_option_value_view<Type>(option, env.view());
            if (parsed) {
                return parsed;
            }

            if (option.default_value.empty() && option.required()) {
                return Unexpected(parsed.error());
            }

            warn(parsed.error());
        }
    }

    if (!option.default_value.empty()) {
        OwnedOptionValues defaults = default_values(option);
        return parse_option_value_view<Type>(option, defaults.view());
    }

    return std::vector<typename Type::type>{};
}

// Parses one positional argument's typed data value.
template <typename Spec>
template <size_t kIndex>
Expected<typename Invocation<Spec>::template ArgData<kIndex>, CmdlineError>
Invocation<Spec>::parse_arg_data() const {
    using Type = typename Spec::template ArgType<kIndex>;

    const PosArg& arg = _args[kIndex];
    const RawArg& raw = _raw.args[kIndex];
    if constexpr (Spec::arg_spec(kIndex).variadic) {
        if constexpr (Spec::arg_spec(kIndex).required) {
            if (raw.values.empty()) {
                return Unexpected(missing_argument_error(arg));
            }
        }
        return parse_arg_values<Type>(arg, raw);
    } else {
        if (raw.values.empty()) {
            if constexpr (Spec::arg_spec(kIndex).required) {
                return Unexpected(missing_argument_error(arg));
            } else {
                return std::optional<typename Type::type>{};
            }
        }

        auto value = parse_typed_value<Type>(
            arg.name(), raw.values.front().text, raw.values.front().location);
        if (!value) {
            return Unexpected(value.error());
        }

        if constexpr (Spec::arg_spec(kIndex).required) {
            return std::move(*value);
        } else {
            return std::optional<typename Type::type>{std::move(*value)};
        }
    }
}

// Parses one option or switch's typed data value.
template <typename Spec>
template <size_t kIndex>
Expected<typename Invocation<Spec>::template OptData<kIndex>, CmdlineError>
Invocation<Spec>::parse_opt_data() {
    const Option& option   = _opts[kIndex];
    const RawOpt& raw      = _raw.opts[kIndex];
    constexpr OptSpec spec = Spec::opt_spec(kIndex);
    if constexpr (!spec.takes_value) {
        if constexpr (spec.counting) {
            return raw.count;
        } else {
            return raw.is_set;
        }
    } else {
        using Type  = typename Spec::template OptType<kIndex>;
        using Value = typename Spec::template OptValueType<kIndex>;

        Expected<std::vector<Value>, CmdlineError> values =
            this->template parse_option_values<Type>(option, raw);
        if (!values) {
            return Unexpected(values.error());
        }

        // Reports an option that must hold a value but received none from
        // argv, the environment, or a default.
        const auto missing_value = [&option]() -> CmdlineError {
            return CmdlineError{
                .code = ErrorCode::kIncomplete,
                .info = subject_info(
                    CmdlineErrorType::kMissingOptionValue, option.full_name()),
            };
        };

        if constexpr (spec.keeps_all()) {
            // Repeat-all options collect into a vector, so an empty one is the
            // only way a required option can go unsatisfied.
            if constexpr (spec.required) {
                if (values->empty()) {
                    return Unexpected(missing_value());
                }
            }

            return std::move(*values);
        } else if (values->empty()) {
            if constexpr (spec.is_optional_value()) {
                return std::optional<Value>{};
            } else {
                return Unexpected(missing_value());
            }
        } else {
            size_t selected = values->size() - 1;
            if constexpr (spec.repeat == RepeatPolicy::kFirst) {
                selected = 0;
            }

            if constexpr (spec.is_optional_value()) {
                return std::optional<Value>(std::move((*values)[selected]));
            } else {
                return std::move((*values)[selected]);
            }
        }
    }
}

// Recursively parses args without requiring value types to be
// default-constructible.
template <typename Spec>
template <size_t kIndex, typename... Values>
Expected<typename Invocation<Spec>::ArgDataTuple, CmdlineError>
Invocation<Spec>::parse_arg_data_all(Values&&... values) const {
    if constexpr (kIndex == Spec::narg) {
        return ArgDataTuple(std::forward<Values>(values)...);
    } else {
        Expected<ArgData<kIndex>, CmdlineError> parsed =
            this->template parse_arg_data<kIndex>();
        if (!parsed) {
            return Unexpected(parsed.error());
        }

        return this->template parse_arg_data_all<kIndex + 1>(
            std::forward<Values>(values)..., std::move(*parsed));
    }
}

// Recursively parses options without requiring value types to be
// default-constructible.
template <typename Spec>
template <size_t kIndex, typename... Values>
Expected<typename Invocation<Spec>::OptDataTuple, CmdlineError>
Invocation<Spec>::parse_opt_data_all(Values&&... values) {
    if constexpr (kIndex == Spec::nopt) {
        return OptDataTuple(std::forward<Values>(values)...);
    } else {
        Expected<OptData<kIndex>, CmdlineError> parsed =
            this->template parse_opt_data<kIndex>();
        if (!parsed) {
            return Unexpected(parsed.error());
        }

        return this->template parse_opt_data_all<kIndex + 1>(
            std::forward<Values>(values)..., std::move(*parsed));
    }
}

// Returns a typed positional result for one argument accessor.
template <typename Spec>
template <FixedString kName>
decltype(auto) Invocation<Spec>::arg() const {
    constexpr size_t index = Spec::find_arg_index(kName.view());
    if constexpr (index == kNotFound) {
        fail_accessor<AccessorErrorKind::kArgument, kName>();
        return (_raw.help_requested);
    } else {
        return (value_at<index>(_arg_data));
    }
}

// Returns a typed option value, switch state, or count.
template <typename Spec>
template <FixedString kName>
decltype(auto) Invocation<Spec>::opt() const {
    if constexpr (Spec::is_help_name(kName.view())) {
        return (_raw.help_requested);
    } else {
        constexpr size_t index = Spec::find_opt_index(kName.view());
        if constexpr (index == kNotFound) {
            fail_accessor<AccessorErrorKind::kOption, kName>();
            return (_raw.help_requested);
        } else {
            return (value_at<index>(_opt_data));
        }
    }
}

// Returns whether an option spelling was present on argv.
template <typename Spec>
template <FixedString kName>
bool Invocation<Spec>::set() const {
    if constexpr (Spec::is_help_name(kName.view())) {
        return _raw.help_requested;
    } else {
        constexpr size_t index = Spec::find_opt_index(kName.view());
        if constexpr (index == kNotFound) {
            fail_accessor<AccessorErrorKind::kOption, kName>();
            return false;
        } else {
            return _raw.opts[index].specified;
        }
    }
}

// Converts runtime parse state into typed accessor data.
//
// Conversion reports the first failure in a fixed order: options in declaration
// order, then positional arguments in declaration order. This is what lets a
// bad option value be reported ahead of a positional the user omitted, which is
// the ordering this pass was built to give.
//
// It is not a general "typed before omitted" rule. Because options come first,
// a required option with no value from any source is reported before a bad
// positional value the user actually typed. Only one error is reported per
// parse, and which of several bad or missing values gets named follows this
// fixed order rather than where they sit on the command line.
template <typename Spec>
Expected<void, CmdlineError> Invocation<Spec>::materialize() {
    Expected<OptDataTuple, CmdlineError> options = parse_opt_data_all();
    if (!options) {
        return Unexpected(options.error());
    }

    Expected<ArgDataTuple, CmdlineError> args = parse_arg_data_all();
    if (!args) {
        return Unexpected(args.error());
    }

    _arg_data = std::move(*args);
    _opt_data = std::move(*options);
    return {};
}

}  // namespace cmd::internal
