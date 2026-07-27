#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string_view>

#include "cmdline_parse.h"
#include "cmdline_rules.h"

// Handles semantic verification after parsing a spec into a ParsedSpec. Rules
// like "no duplicate option names" and "choice defaults must be valid" are
// checked in here. The main entry point is `check_spec`.

namespace cmd::internal {

// Compares two parsed-spec ranges by the text they reference.
template <size_t N, size_t M>
constexpr bool same_text(
    const ParsedSpec<N, M>& spec, TextRange left, TextRange right) {
    return left.view(spec.source) == right.view(spec.source);
}

// Compares a parsed-spec range with literal or caller-provided text.
template <size_t N, size_t M>
constexpr bool same_text(
    const ParsedSpec<N, M>& spec, TextRange left, std::string_view right) {
    return left.view(spec.source) == right;
}

// Checks whether every present option name is a built-in help name.
template <size_t N, size_t M>
constexpr bool option_uses_only_help_names(
    const ParsedSpec<N, M>& spec, const OptSpec& option) {
    std::string_view long_name =
        option.long_name ? option.long_name.view(spec.source) : "";
    std::string_view short_name =
        option.short_name ? option.short_name.view(spec.source) : "";
    return uses_only_help_names(long_name, short_name);
}

// Checks that the default value for a choice option is valid.
template <size_t N, size_t M>
constexpr ParseStatus check_choice_default(
    const ParsedSpec<N, M>& spec, const OptSpec& option) {
    if (!option.default_value || option.value_type != ValueType::kChoice) {
        return {};
    }

    // Returns an OK status if the given value is a valid default value.
    const auto is_valid_default = [&](TextRange value) -> ParseStatus {
        if (!option.choice_allows_value(spec.source, value)) {
            return Unexpected(
                make_error(spec, value, ParseError::kInvalidDefaultValue));
        }
        return {};
    };

    if (option.repeat != RepeatPolicy::kAll) {
        return is_valid_default(option.default_value);
    }

    // Sized assuming every byte is a comma, since we can't count them in a
    // constexpr way. The list is local so the extra space just costs stack and
    // nothing else.
    auto values = maybe_split<M + 1>(spec.source, option.default_value, true);
    for (size_t i = 0; i < values.count; ++i) {
        if (auto check = is_valid_default(values.values[i]); !check) {
            return check;
        }
    }
    return {};
}

// Checks whether variadic positional arguments appear only at the end.
template <size_t N, size_t M>
constexpr ParseStatus check_variadic_is_last(const ParsedSpec<N, M>& spec) {
    for (size_t i = 1; i < spec.narg; ++i) {
        if (spec.args[i - 1].variadic) {
            return Unexpected(make_error(
                spec, spec.args[i - 1].name, ParseError::kVariadicArgNotLast));
        }
    }
    return {};
}

// Checks whether optional positional arguments appear only at the end.
template <size_t N, size_t M>
constexpr ParseStatus check_optional_is_last(const ParsedSpec<N, M>& spec) {
    for (size_t i = 1; i < spec.narg; ++i) {
        if (spec.args[i - 1].optional()) {
            return Unexpected(make_error(
                spec, spec.args[i - 1].name, ParseError::kOptionalArgNotLast));
        }
    }
    return {};
}

// Checks for duplicate argument names.
template <size_t N, size_t M>
constexpr ParseStatus check_duplicate_arguments(const ParsedSpec<N, M>& spec) {
    for (size_t i = 0; i < spec.narg; ++i) {
        for (size_t j = i + 1; j < spec.narg; ++j) {
            if (same_text(spec, spec.args[i].name, spec.args[j].name)) {
                return Unexpected(make_error(
                    spec, spec.args[j].name, ParseError::kDuplicateArg));
            }
        }
    }
    return {};
}

// Hashes a name so that names differing anywhere get different keys.
//
// Sorting by this key puts equal names together, and text is compared only
// within a run sharing a key. A key built from length with the first and last
// byte is cheaper but too coarse: `--opt0000` through `--opt0399` would share
// ten keys between four hundred names, leaving runs long enough to be quadratic
// again. Zero marks an absent name, so a present one never hashes to it.
//
// FNV-1a, seeded so that a prefix can be hashed before the name it precedes.
constexpr uint32_t name_hash(
    std::string_view name, uint32_t seed = 0x811C9DC5u) {
    uint32_t hash = seed;
    for (const char *pos = name.data(), *end = pos + name.size(); pos != end;
         ++pos) {
        hash ^= static_cast<unsigned char>(*pos);
        hash *= 0x01000193u;
    }
    return hash != 0 ? hash : 1;
}

// One option's spellings as hashes, so text is compared only for names that
// could actually be equal.
struct OptionNames {
    uint32_t long_name     = 0;
    uint32_t negative_form = 0;
    bool only_help_names   = false;
};

// Hashes the spellings one option answers to.
template <size_t N, size_t M>
constexpr OptionNames option_names(
    const ParsedSpec<N, M>& spec, const OptSpec& option) {
    OptionNames names;
    names.only_help_names = option_uses_only_help_names(spec, option);
    if (!option.long_name) {
        return names;
    }

    const std::string_view long_name = option.long_name.view(spec.source);
    names.long_name                  = name_hash(long_name);
    if (option.has_negative_form()) {
        // The implicit spelling is "no-" ahead of the long name, so hashing the
        // prefix first gives the same key the whole spelling would.
        names.negative_form = name_hash(long_name, name_hash("no-"));
    }
    return names;
}

// Collects the options that have a long name into `order`, sorted by that
// name's hash so equal names sit beside each other, and returns how many there
// are. An option with no long name is left out rather than sorted to an end.
//
// The sort has to be O(n log n), since an insertion sort on keys that arrive
// out of order costs as much as comparing every pair, which is what this
// avoids.
template <size_t N>
constexpr size_t order_by_long_name(
    std::array<size_t, N>& order, const std::array<OptionNames, N>& names,
    size_t count) {
    size_t total = 0;
    for (size_t index = 0; index < count; ++index) {
        if (names[index].long_name != 0) {
            order[total++] = index;
        }
    }

    std::sort(
        order.begin(), order.begin() + static_cast<std::ptrdiff_t>(total),
        [&names](size_t left, size_t right) {
            return names[left].long_name < names[right].long_name;
        });
    return total;
}

// Returns the first position in `order` whose long name hashes to `hash`, or
// `total` when none does.
template <size_t N>
constexpr size_t lower_bound_by_hash(
    const std::array<size_t, N>& order, const std::array<OptionNames, N>& names,
    size_t total, uint32_t hash) {
    size_t low  = 0;
    size_t high = total;
    while (low < high) {
        const size_t mid = low + (high - low) / 2;
        if (names[order[mid]].long_name < hash) {
            low = mid + 1;
        } else {
            high = mid;
        }
    }
    return low;
}

// Checks that value-related tags are only attached to value options.
template <size_t N, size_t M>
constexpr ParseStatus check_value_tags(
    const ParsedSpec<N, M>& spec, const OptSpec& option) {
    if (option.takes_value) {
        return {};
    }

    if (option.default_value) {
        return Unexpected(make_error(
            spec, option.default_value, ParseError::kDefaultRequiresValue));
    }

    if (option.env_name) {
        return Unexpected(
            make_error(spec, option.env_name, ParseError::kEnvRequiresValue));
    }

    if (option.required) {
        TextRange name =
            option.long_name ? option.long_name : option.short_name;
        return Unexpected(
            make_error(spec, name, ParseError::kRequiredRequiresValue));
    }
    return {};
}

// Checks that reserved help names are only used as --help, -h, or --help/-h.
template <size_t N, size_t M>
constexpr ParseStatus check_reserved_help_names(
    const ParsedSpec<N, M>& spec, const OptSpec& option) {
    bool short_help =
        option.short_name && same_text(spec, option.short_name, kHelpShortName);
    if (option_uses_only_help_names(spec, option)) {
        if (option.takes_value || option.repeat != RepeatPolicy::kError ||
            option.default_value || option.env_name || option.required ||
            option.hidden) {
            TextRange name =
                option.long_name ? option.long_name : option.short_name;
            return Unexpected(
                make_error(spec, name, ParseError::kReservedOptionName));
        }
        return {};
    }

    if (short_help) {
        return Unexpected(make_error(
            spec, option.short_name, ParseError::kReservedOptionName));
    }

    if (option.long_name &&
        is_reserved_long(option.long_name.view(spec.source))) {
        return Unexpected(make_error(
            spec, option.long_name, ParseError::kReservedOptionName));
    }
    return {};
}

// Checks one option for reserved names, tag semantics, and choice defaults.
template <size_t N, size_t M>
constexpr ParseStatus check_option(
    const ParsedSpec<N, M>& spec, const OptSpec& option) {
    ParseStatus reserved = check_reserved_help_names(spec, option);
    if (!reserved) {
        return Unexpected(reserved.error());
    }

    ParseStatus value_tags = check_value_tags(spec, option);
    if (!value_tags) {
        return Unexpected(value_tags.error());
    }

    return check_choice_default(spec, option);
}

// Checks options for reserved names, invalid defaults, and duplicate names.
//
// Every spelling is answered by a lookup rather than by comparing each option
// against every other. Comparing pairs was the only quadratic step in checking
// a spec, and with enough options it was most of the work a compiler did.
template <size_t N, size_t M>
constexpr ParseStatus check_options(const ParsedSpec<N, M>& spec) {
    std::array<OptionNames, N> names{};
    bool saw_help_names = false;
    for (size_t i = 0; i < spec.nopt; ++i) {
        names[i] = option_names(spec, spec.opts[i]);

        ParseStatus status = check_option(spec, spec.opts[i]);
        if (!status) {
            return Unexpected(status.error());
        }

        // Two options answering to nothing but help spellings are duplicates of
        // each other, so the second one is the error.
        if (names[i].only_help_names) {
            if (saw_help_names) {
                const OptSpec& option = spec.opts[i];
                TextRange name =
                    option.long_name ? option.long_name : option.short_name;
                return Unexpected(
                    make_error(spec, name, ParseError::kDuplicateOpt));
            }
            saw_help_names = true;
        }
    }

    // A short name is one letter, so its own byte indexes the table that finds
    // a repeat of it.
    std::array<bool, 256> short_taken{};
    for (size_t i = 0; i < spec.nopt; ++i) {
        const OptSpec& option = spec.opts[i];
        if (!option.short_name) {
            continue;
        }

        const auto letter = static_cast<unsigned char>(
            option.short_name.view(spec.source).front());
        if (short_taken[letter]) {
            return Unexpected(
                make_error(spec, option.short_name, ParseError::kDuplicateOpt));
        }
        short_taken[letter] = true;
    }

    std::array<size_t, N> order{};
    const size_t total = order_by_long_name(order, names, spec.nopt);

    // Only a run sharing a fingerprint is compared as text.
    for (size_t at = 1; at < total; ++at) {
        const size_t index = order[at];
        for (size_t back = at; back-- > 0;) {
            const size_t other = order[back];
            if (names[other].long_name != names[index].long_name) {
                break;
            }

            if (same_text(
                    spec, spec.opts[other].long_name,
                    spec.opts[index].long_name)) {
                const size_t later = index > other ? index : other;
                return Unexpected(make_error(
                    spec, spec.opts[later].long_name,
                    ParseError::kDuplicateOpt));
            }
        }
    }

    // An implicit `no-` spelling collides with a declared long name, so each
    // one is searched for among those names instead of compared against each
    // option.
    for (size_t i = 0; i < spec.nopt; ++i) {
        if (names[i].negative_form == 0) {
            continue;
        }

        for (size_t at = lower_bound_by_hash(
                 order, names, total, names[i].negative_form);
             at < total && names[order[at]].long_name == names[i].negative_form;
             ++at) {
            const size_t other = order[at];
            if (spec.opts[i].negative_form_matches(
                    spec.source, spec.opts[other].long_name)) {
                const size_t later = i > other ? i : other;
                return Unexpected(make_error(
                    spec, spec.opts[later].long_name,
                    ParseError::kDuplicateOpt));
            }
        }
    }
    return {};
}

// Checks semantic constraints that require the complete parsed spec.
template <size_t N, size_t M>
constexpr ParseStatus check_spec(const ParsedSpec<N, M>& spec) {
    ParseStatus variadic = check_variadic_is_last(spec);
    if (!variadic) {
        return Unexpected(variadic.error());
    }

    ParseStatus optional = check_optional_is_last(spec);
    if (!optional) {
        return Unexpected(optional.error());
    }

    ParseStatus args = check_duplicate_arguments(spec);
    if (!args) {
        return Unexpected(args.error());
    }

    return check_options(spec);
}

}  // namespace cmd::internal
