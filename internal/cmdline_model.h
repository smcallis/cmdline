#pragma once

#include <cstddef>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "cmdline_rules.h"

// Defines the runtime command-spec model shared by argv parsing, typed
// materialization, and usage generation.
//
// This file stores owned strings and vectors for positional arguments, options,
// and preserved spec lines.
//
// Compile-time syntax parsing and source-located validation live in
// cmdline_parse.h and cmdline_check.h, respectively.

namespace cmd::internal {

// Describes one positional argument declared by a command-line spec.
//
// `type_name` and `face_name` look alike and are not. The first is the C++ type
// resolved for this argument, which callers read through args() and nothing in
// the library displays. The second is what usage styles and prints: the written
// `:type` when there is one, the argument's own name otherwise. They match for
// a typed argument and differ for an untyped one, whose type is a string while
// its name carries the face.
struct PosArg {
    std::string name;
    std::string type_name{kDefaultTypeName};
    std::string face_name{kDefaultTypeName};
    std::string description;
    bool accepts_many = false;
    bool required     = true;

    // Returns the cardinality marker used in generated usage text.
    char marker() const {
        if (accepts_many) {
            return required ? '+' : '*';
        }

        if (!required) {
            return '?';
        }
        return '\0';
    }

    // Returns the display width of the positional usage token. Widths feed
    // column alignment, so a name is measured in terminal columns rather than
    // bytes and a non-ASCII one lines up with the rest.
    size_t usage_width() const {
        return display_width(name) + 2 + (marker() != '\0');
    }
};

// Describes one option or switch declared by a command-line spec. `type_name`
// is the resolved C++ type for callers reading opts(), while value_face_name
// and value_label_name are what usage styles and prints.
struct Option {
    std::string long_name;
    std::string short_name;
    std::string description;
    std::string type_name{kDefaultTypeName};
    std::string value_label_name;
    std::string value_face_name{kDefaultTypeName};
    std::string default_value;
    std::string env_name;
    std::vector<std::string> choices;
    RepeatPolicy repeat    = RepeatPolicy::kError;
    bool takes_value       = false;
    bool count_occurrences = false;
    bool required          = false;
    bool hidden            = false;

    // Returns the canonical long option spelling.
    std::string long_form() const {
        return long_name.empty() ? "" : "--" + long_name;
    }

    // Returns the canonical short option spelling.
    std::string short_form() const {
        return short_name.empty() ? "" : "-" + short_name;
    }

    // Returns the implicit negating spelling, or empty when the switch has
    // none. A declared name that merely begins with "no-" is not a negation, so
    // callers must compare against this rather than test the token for a
    // "--no-" prefix.
    std::string negative_form() const {
        return has_negative_form() ? "--no-" + long_name : "";
    }

    // Returns the combined user-facing option spelling.
    std::string full_name() const {
        if (!long_name.empty() && !short_name.empty()) {
            std::string name = long_form();
            name += "/";
            name += short_form();
            return name;
        }

        if (!long_name.empty()) {
            return long_form();
        }

        return short_form();
    }

    // Returns the display width of the option value placeholder.
    size_t value_label_width() const {
        if (!takes_value) {
            return 0;
        }

        if (!choices.empty()) {
            size_t width = 2;
            for (size_t index = 0; index < choices.size(); ++index) {
                width += display_width(choices[index]);
                if (index != 0) {
                    ++width;
                }
            }
            return width;
        }

        if (value_label_name.empty()) {
            return 0;
        }
        return display_width(value_label_name) + 2;
    }

    // Returns the display width of the option usage token.
    size_t usage_width() const {
        size_t width = long_name.empty() ? display_width(short_form())
                                         : long_usage_width();
        if (!long_name.empty() && !short_name.empty()) {
            width += 1 + display_width(short_form());
        }

        if (takes_value) {
            width += 1 + value_label_width();
        }
        return width;
    }

    // Returns whether this switch accepts the implicit '--no-' spelling.
    bool has_negative_form() const {
        return !long_name.empty() && !takes_value &&
               (repeat == RepeatPolicy::kFirst ||
                repeat == RepeatPolicy::kLast);
    }

    // Returns the display width of the long option usage form.
    size_t long_usage_width() const {
        return has_negative_form() ? display_width(long_name) + 7
                                   : display_width(long_form());
    }
};

// Preserves one parsed spec line for generated usage text.
struct SpecLine {
    LineType type = LineType::kBlank;
    PosArg pos_arg;
    Option option;
    std::string text;
    size_t indent = 0;

    // Returns a blank preserved spec line.
    static SpecLine make_blank() { return {}; }

    // Returns a preserved heading line.
    static SpecLine make_heading(std::string text, size_t line_indent) {
        SpecLine line;
        line.type   = LineType::kHeading;
        line.text   = std::move(text);
        line.indent = line_indent;
        return line;
    }

    // Returns a preserved raw-text help line.
    static SpecLine make_raw_text(std::string text, size_t line_indent) {
        SpecLine line;
        line.type   = LineType::kRawText;
        line.text   = std::move(text);
        line.indent = line_indent;
        return line;
    }

    // Returns a preserved positional-argument line.
    static SpecLine make_pos_arg(PosArg arg, size_t line_indent) {
        SpecLine line;
        line.type    = LineType::kArg;
        line.pos_arg = std::move(arg);
        line.indent  = line_indent;
        return line;
    }

    // Returns a preserved option line.
    static SpecLine make_option(Option option, size_t line_indent = 0) {
        SpecLine line;
        line.type   = LineType::kOption;
        line.option = std::move(option);
        line.indent = line_indent;
        return line;
    }
};

// Returns the built-in help switch metadata for generated usage.
inline Option help_option() {
    Option option;
    option.long_name   = std::string(kHelpLongName);
    option.short_name  = std::string(kHelpShortName);
    option.description = std::string(kHelpDescription);
    return option;
}

// Returns whether an option is the built-in help switch customization point.
inline bool is_help_option(const Option& option) {
    return uses_only_help_names(option.long_name, option.short_name);
}

// Appends the built-in help switch when no user help line was declared.
inline std::vector<SpecLine> lines_with_help(
    const std::vector<SpecLine>& lines) {
    for (const SpecLine& line : lines) {
        if (line.type == LineType::kOption && is_help_option(line.option)) {
            return lines;
        }
    }

    // The help line goes ahead of the first option a reader will see, since the
    // separator under it needs something visible below it. With every option
    // hidden there is no such place, so it follows the last option line, which
    // keeps it inside the option section rather than after whatever trails it.
    size_t insert_at = lines.size();
    size_t indent    = kUsageItemIndent;
    bool separated   = false;
    for (size_t index = 0; index < lines.size(); ++index) {
        const SpecLine& line = lines[index];
        if (line.type != LineType::kOption) {
            continue;
        }

        if (!line.option.hidden) {
            insert_at = index;
            indent    = line.indent;
            separated = true;
            break;
        }

        insert_at = index + 1;
        indent    = line.indent;
    }

    std::vector<SpecLine> result;
    result.reserve(lines.size() + 2);
    for (size_t index = 0; index < lines.size(); ++index) {
        if (index == insert_at) {
            result.push_back(SpecLine::make_option(help_option(), indent));
            if (separated) {
                result.push_back(SpecLine::make_blank());
            }
        }
        result.push_back(lines[index]);
    }

    if (insert_at >= lines.size()) {
        result.push_back(SpecLine::make_option(help_option(), indent));
    }
    return result;
}

}  // namespace cmd::internal
