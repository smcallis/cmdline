#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "cmdline_parse.h"
#include "cmdline_rules.h"

// Defines the runtime command-spec model shared by argv parsing, typed
// materialization, and usage generation.
//
// A positional argument or option holds the compile-time declaration it came
// from, together with the spec source, so its verbatim fields are views into
// that source rather than copies. Only what the source does not carry directly,
// the resolved type name and face and the unescaped description, default, and
// split choices, is stored. The compile-time declaration and its checks live in
// cmdline_parse.h and cmdline_check.h.

namespace cmd::internal {

// Describes one positional argument declared by a command-line spec.
//
// `type_name` and `face_name` look alike and are not. The first is the C++ type
// resolved for this argument, which callers read through args() and nothing in
// the library displays. The second is what usage styles and prints: the written
// `:type` when there is one, the argument's own name otherwise. They match for a
// typed argument and differ for an untyped one, whose type is a string while its
// name carries the face.
struct PosArg {
    ArgSpec spec;
    std::string_view source;
    std::string_view type_name;
    std::string_view face_name;
    std::string description;

    // Gets the argument name written in the spec.
    std::string_view name() const { return spec.name.view(source); }

    // Gets whether the argument accepts more than one value.
    bool accepts_many() const { return spec.variadic; }

    // Gets whether at least one value is required.
    bool required() const { return spec.required; }

    // Returns the cardinality marker used in generated usage text.
    char marker() const {
        if (accepts_many()) {
            return required() ? '+' : '*';
        }

        if (!required()) {
            return '?';
        }
        return '\0';
    }
};

// Describes one option or switch declared by a command-line spec. `type_name` is
// the resolved C++ type for callers reading opts(), while value_face_name and
// value_label_name are what usage styles and prints.
struct Option {
    OptSpec spec;
    std::string_view source;
    std::string_view type_name;
    std::string_view value_face_name;
    std::string description;
    std::string default_value;
    std::vector<std::string> choices;

    // Gets the long option name without its leading dashes.
    std::string_view long_name() const { return spec.long_name.view(source); }

    // Gets the short option name without its leading dash.
    std::string_view short_name() const { return spec.short_name.view(source); }

    // Gets the environment variable name a value falls back to.
    std::string_view env_name() const { return spec.env_name.view(source); }

    // Gets the value placeholder written in the spec.
    std::string_view value_label_name() const {
        return spec.value_name.view(source);
    }

    // Gets how repeated occurrences of the option are handled.
    RepeatPolicy repeat() const { return spec.repeat; }

    // Gets whether the option consumes a value.
    bool takes_value() const { return spec.takes_value; }

    // Gets whether the switch counts its uses rather than holding a flag.
    bool count_occurrences() const { return spec.counting; }

    // Gets whether the option must receive a value from some source.
    bool required() const { return spec.required; }

    // Gets whether the option is omitted from generated usage text.
    bool hidden() const { return spec.hidden; }

    // Returns the canonical long option spelling.
    std::string long_form() const {
        return long_name().empty() ? "" : "--" + std::string(long_name());
    }

    // Returns the canonical short option spelling.
    std::string short_form() const {
        return short_name().empty() ? "" : "-" + std::string(short_name());
    }

    // Returns the implicit negating spelling, or empty when the switch has none.
    // A declared name that merely begins with "no-" is not a negation, so
    // callers must compare against this rather than test the token for a "--no-"
    // prefix.
    std::string negative_form() const {
        return has_negative_form() ? "--no-" + std::string(long_name()) : "";
    }

    // Returns the combined user-facing option spelling.
    std::string full_name() const {
        if (!long_name().empty() && !short_name().empty()) {
            return long_form() + "/" + short_form();
        }

        if (!long_name().empty()) {
            return long_form();
        }
        return short_form();
    }

    // Returns whether this switch accepts the implicit '--no-' spelling.
    bool has_negative_form() const { return spec.has_negative_form(); }
};

// Preserves one parsed spec line for generated usage text.
//
// An argument or option line names its declaration by index rather than holding
// a copy, so a line and the declaration it renders cannot disagree, and a line
// of prose costs nothing but its text.
struct SpecLine {
    LineType type = LineType::kBlank;
    size_t index  = 0;
    std::string text;
    size_t indent = 0;

    // Returns a blank preserved spec line.
    static SpecLine make_blank() { return {}; }

    // Returns a preserved heading line.
    static SpecLine make_heading(std::string text, size_t line_indent) {
        return {LineType::kHeading, 0, std::move(text), line_indent};
    }

    // Returns a preserved raw-text help line.
    static SpecLine make_raw_text(std::string text, size_t line_indent) {
        return {LineType::kRawText, 0, std::move(text), line_indent};
    }

    // Returns a preserved positional-argument line.
    static SpecLine make_pos_arg(size_t arg_index, size_t line_indent) {
        return {LineType::kArg, arg_index, {}, line_indent};
    }

    // Returns a preserved option line.
    static SpecLine make_option(size_t opt_index, size_t line_indent = 0) {
        return {LineType::kOption, opt_index, {}, line_indent};
    }
};

// Returns the built-in help switch as an option.
//
// The switch is not a spec declaration, so its names are sliced from a static
// blob of their own rather than from any spec source, which lets it share the
// same view-based model as a declared option.
inline Option help_option() {
    static constexpr std::string_view kSource = "help\nh";
    Option option;
    option.spec.long_name  = TextRange{0, 4};
    option.spec.short_name = TextRange{5, 1};
    option.source          = kSource;
    option.type_name       = kDefaultTypeName;
    option.value_face_name = kDefaultTypeName;
    option.description      = std::string(kHelpDescription);
    return option;
}

// Returns whether an option is the built-in help switch customization point.
inline bool is_help_option(const Option& option) {
    return uses_only_help_names(option.long_name(), option.short_name());
}

// The lines to render together with the options they index into.
struct UsageLines {
    std::vector<SpecLine> lines;
    std::vector<Option> opts;
};

// Adds the built-in help switch unless the spec declared one itself.
//
// The switch is not a declaration, so making room for it means extending both
// the lines and the options they name. It goes ahead of the first option a
// reader will see, since the blank line under it separates it from what follows.
// A spec whose every option is hidden has no such place, so it follows the last
// option line, which keeps it inside the option section rather than after
// whatever trails it.
inline UsageLines lines_with_help(
    const std::vector<SpecLine>& lines, const std::vector<Option>& opts) {
    for (const SpecLine& line : lines) {
        if (line.type == LineType::kOption &&
            is_help_option(opts[line.index])) {
            return {lines, opts};
        }
    }

    size_t insert_at = lines.size();
    size_t indent    = kUsageItemIndent;
    bool separated   = false;
    for (size_t index = 0; index < lines.size(); ++index) {
        const SpecLine& line = lines[index];
        if (line.type != LineType::kOption) {
            continue;
        }

        if (!opts[line.index].hidden()) {
            insert_at = index;
            indent    = line.indent;
            separated = true;
            break;
        }

        insert_at = index + 1;
        indent    = line.indent;
    }

    UsageLines result;
    result.opts = opts;
    result.opts.push_back(help_option());
    const size_t help_index = result.opts.size() - 1;

    result.lines.reserve(lines.size() + 2);
    for (size_t index = 0; index < lines.size(); ++index) {
        if (index == insert_at) {
            result.lines.push_back(SpecLine::make_option(help_index, indent));
            if (separated) {
                result.lines.push_back(SpecLine::make_blank());
            }
        }
        result.lines.push_back(lines[index]);
    }

    if (insert_at >= lines.size()) {
        result.lines.push_back(SpecLine::make_option(help_index, indent));
    }
    return result;
}

}  // namespace cmd::internal
