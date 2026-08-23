#include "cmdline.h"

#include <array>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include <gtest/gtest.h>
#include <unistd.h>

#include "cmdline_test_helpers.h"

namespace cmd {

// Tests reach past the public surface on purpose, so the internal
// namespace is opened once here rather than qualified at every use.
using namespace internal;

namespace {

using cmd_test::kCanonicalSpec;

// The canonical spec lives in the shared header so both test files assert
// against the same declarations. A per-file copy can drift while every index
// assertion stays green, since an option count can match across specs whose
// options differ.
constexpr auto& kSpec = kCanonicalSpec;

constexpr char kOverrideSpec[] = R"(
    _Arguments
      <input>

    _Options
      --name=<widget>
)";

// Custom type used to prove earlier non-default types can be overridden.
struct FirstWidgetType {
    using type = std::string;

    static constexpr std::string_view name = "widget";

    // Prefixes parsed text with the first widget type marker.
    static Expected<type, TypeConversionError> parse(std::string_view text) {
        return "first-widget:" + std::string(text);
    }
};

// Custom type expected to override the earlier widget type.
struct LastWidgetType {
    using type = std::string;

    static constexpr std::string_view name = "widget";

    // Prefixes parsed text with the last widget type marker.
    static Expected<type, TypeConversionError> parse(std::string_view text) {
        return "last-widget:" + std::string(text);
    }
};

// Custom type expected to override the built-in string type.
struct OverrideStringType {
    using type = std::string;

    static constexpr std::string_view name = "string";

    // Prefixes parsed text to prove the built-in string type was not selected.
    static Expected<type, TypeConversionError> parse(std::string_view text) {
        return "custom-string:" + std::string(text);
    }
};

// Custom type whose parser can be used for compile-time default parsing.
// Custom type with no default constructor. The type contract asks for `type`,
// `name`, and `parse`, so a type built only from a parsed value has to work.
struct StrictPortType {
    int value;

    explicit StrictPortType(int port) : value(port) {}

    using type = StrictPortType;

    static constexpr std::string_view name = "strict-port";

    // Parses one of the two ports this type accepts.
    static Expected<type, TypeConversionError> parse(std::string_view text) {
        if (text == "80") {
            return StrictPortType(80);
        }

        if (text == "443") {
            return StrictPortType(443);
        }
        return Unexpected(TypeConversionError("not a known port"));
    }
};

static_assert(!std::is_default_constructible_v<StrictPortType>);

struct PortType {
    using type = int;

    static constexpr std::string_view name = "port";

    // Parses a decimal port number.
    static CMDLINE_TEST_CONSTEXPR_PARSE Expected<type, TypeConversionError>
    parse(std::string_view text) {
        if (text.empty()) {
            return Unexpected(TypeConversionError("empty port"));
        }

        type value = 0;
        for (char ch : text) {
            if (ch < '0' || ch > '9') {
                return Unexpected(TypeConversionError("invalid port"));
            }
            value = value * 10 + (ch - '0');
        }
        return value;
    }
};

// Custom type that validates at runtime but not during spec compilation.
struct RuntimePortType {
    using type = int;

    static constexpr std::string_view name = "runtime-port";

    // Parses a decimal port number.
    static Expected<type, TypeConversionError> parse(std::string_view text) {
        return PortType::parse(text);
    }
};

// Custom type whose failure reason is formatted into a temporary, which is the
// natural way to write one and the case an unowned message would dangle on.
struct FormattedPortType {
    using type = int;

    static constexpr std::string_view name = "formatted-port";

    // Parses a decimal port number, naming the offending text on failure.
    static Expected<type, TypeConversionError> parse(std::string_view text) {
        Expected<int, TypeConversionError> port = PortType::parse(text);
        if (!port) {
            return Unexpected(
                TypeConversionError(fmt::format("'{}' is out of range", text)));
        }
        return *port;
    }
};

// Returns a value the compiler cannot compute. Declared here and defined below
// so that the type using it is constexpr-callable for some inputs and not
// others, which SpecType permits and compile-time default checking must not
// turn into a hard error.
int runtime_hint();

// Custom type whose parse is constexpr for accepted values but whose failure
// path is not. This is legal: parse only has to work in a constant expression
// for the values it is actually handed.
struct PartiallyConstexprType {
    using type = int;

    static constexpr std::string_view name = "partial";

    // Parses the one accepted value, reporting anything else at runtime.
    static CMDLINE_TEST_CONSTEXPR_PARSE Expected<type, TypeConversionError>
    parse(std::string_view text) {
        if (text == "1") {
            return 1;
        }
        return Unexpected(
            TypeConversionError("bad " + std::to_string(runtime_hint())));
    }
};

int runtime_hint() {
    return 7;
}

// Custom type that only accepts one comma-containing scalar value.
struct CommaType {
    using type = int;

    static constexpr std::string_view name = "comma";

    // Parses exactly "a,b" to prove scalar defaults are not comma-split.
    static CMDLINE_TEST_CONSTEXPR_PARSE Expected<type, TypeConversionError>
    parse(std::string_view text) {
        if (text != "a,b") {
            return Unexpected(TypeConversionError("invalid comma value"));
        }
        return 1;
    }
};

// Custom type that accepts a quote-containing default at compile time.
struct QuoteDefaultType {
    using type = bool;

    static constexpr std::string_view name = "quote-default";

    // Parses one value that includes an embedded quote.
    static CMDLINE_TEST_CONSTEXPR_PARSE Expected<type, TypeConversionError>
    parse(std::string_view text) {
        if (text != R"(say "hello")") {
            return Unexpected(TypeConversionError("invalid quote value"));
        }
        return true;
    }
};

using cmd_test::caret_pad;
using cmd_test::SavedColorEnv;
using cmd_test::SavedEnv;
using cmd_test::strip_ansi;

template <typename Parsed>
std::string capture_usage(const Parsed& parsed) {
    FILE* file = std::tmpfile();
    EXPECT_NE(file, nullptr);
    if (file == nullptr) {
        return {};
    }

    parsed.usage(file);
    std::fflush(file);
    std::fseek(file, 0, SEEK_SET);

    std::string output;
    std::array<char, 4096> buffer{};
    while (size_t count = std::fread(buffer.data(), 1, buffer.size(), file)) {
        output.append(buffer.data(), count);
    }

    std::fclose(file);
    return output;
}

template <FixedString kSpecText, SpecTypeList... Lists>
std::string rendered_usage(
    std::string_view program, std::span<const UsageFace> faces = {}) {
    std::string program_text(program);
    const char* argv[] = {program_text.c_str(), "--help"};

    auto parsed = try_parse_cmdline<kSpecText, Lists...>(2, argv, faces);
    EXPECT_TRUE(parsed) << cmdline_error_message(parsed.error());
    if (!parsed) {
        return {};
    }

    return capture_usage(*parsed);
}

template <FixedString kSpecText, SpecTypeList... Lists>
auto runtime_cmdline(std::span<const UsageFace> faces = {}) {
    const char* argv[] = {"tool"};
    return Cmdline<kSpecText, Lists...>::help(1, argv, faces);
}

// Returns the terminal column where `marker` starts on the line holding
// `token`, measured in display width so multi-byte text is counted correctly.
size_t marker_column(
    std::string_view output, std::string_view token, std::string_view marker) {
    size_t token_at = output.find(token);
    EXPECT_NE(token_at, std::string_view::npos) << token;
    if (token_at == std::string_view::npos) {
        return std::string_view::npos;
    }

    size_t line_begin = output.rfind('\n', token_at);
    line_begin = line_begin == std::string_view::npos ? 0 : line_begin + 1;

    size_t marker_at = output.find(marker, token_at);
    EXPECT_NE(marker_at, std::string_view::npos) << marker;
    if (marker_at == std::string_view::npos) {
        return std::string_view::npos;
    }

    return display_width(output.substr(line_begin, marker_at - line_begin));
}

size_t final_rail_column(std::string_view output, std::string_view token) {
    size_t line_begin = output.find(token);
    EXPECT_NE(line_begin, std::string_view::npos) << token;
    if (line_begin == std::string_view::npos) {
        return std::string_view::npos;
    }

    size_t line_end = output.find('\n', line_begin + 1);
    if (line_end == std::string_view::npos) {
        line_end = output.size();
    }

    std::string_view line = output.substr(line_begin, line_end - line_begin);
    size_t column         = line.rfind("│");
    EXPECT_NE(column, std::string_view::npos) << line;
    return column;
}

// Returns the declared option with the given long name, so an assertion says
// which option it means. An index shifts whenever a line is added above it and
// the assertion stays green while measuring something else. A missing name
// yields a default Option, which fails the assertion.
const Option& option_named(
    const std::vector<Option>& options, std::string_view long_name) {
    for (const Option& option : options) {
        if (option.long_name() == long_name) {
            return option;
        }
    }

    static const Option kMissing;
    return kMissing;
}

// Returns whether rendered output carries anything that would move the cursor
// rather than fill a column.
//
// This decodes UTF-8 itself rather than calling the library's own predicate. An
// oracle built from the code under test cannot fail when that code is wrong, so
// a C1 control written as two bytes and passed through unescaped is something
// this can see and a shared-rule oracle cannot.
//
// A control here means a code point in [0x00,0x1F], 0x7F, or [0x80,0x9F],
// however it was encoded. Overlong forms and surrogates count too, since a
// terminal may decode what this refuses to.
bool has_control_bytes(std::string_view text) {
    size_t offset = 0;
    while (offset < text.size()) {
        const unsigned char lead = static_cast<unsigned char>(text[offset]);

        size_t length = 1;
        char32_t code = lead;
        if (lead >= 0xF0) {
            length = 4;
            code   = lead & 0x07;
        } else if (lead >= 0xE0) {
            length = 3;
            code   = lead & 0x0F;
        } else if (lead >= 0xC0) {
            length = 2;
            code   = lead & 0x1F;
        }

        if (length > 1 && offset + length <= text.size()) {
            bool complete = true;
            for (size_t index = 1; index < length; ++index) {
                const unsigned char byte =
                    static_cast<unsigned char>(text[offset + index]);
                if ((byte & 0xC0) != 0x80) {
                    complete = false;
                    break;
                }
                code = (code << 6) | (byte & 0x3F);
            }

            if (!complete) {
                length = 1;
                code   = lead;
            }
        } else if (length > 1) {
            length = 1;
            code   = lead;
        }

        if (code != U'\n' && code < 0xA0 &&
            (code < 0x20 || code == 0x7F || code >= 0x80)) {
            return true;
        }
        offset += length;
    }
    return false;
}

TEST(CmdlineTest, ParserAcceptsCanonicalSpec) {
    auto parsed      = runtime_cmdline<kSpec>();
    std::string help = strip_ansi(rendered_usage<kSpec>("sync"));

    EXPECT_EQ(parsed.args().size(), 3);
    EXPECT_EQ(parsed.opts().size(), 12);
    EXPECT_NE(help.find("Arguments\n"), std::string::npos);
    EXPECT_EQ(help.find("_Arguments"), std::string::npos);
    EXPECT_NE(help.find("[--help/-h]"), std::string::npos);
    EXPECT_EQ(parsed.args()[0].name(), "source");
    EXPECT_EQ(parsed.args()[0].type_name, "string");
    EXPECT_EQ(parsed.args()[0].face_name, "path");
    EXPECT_TRUE(parsed.args()[2].accepts_many());

    // Looked up by name rather than by position, so adding a line to the spec
    // cannot silently re-point these at a neighbouring option.
    EXPECT_TRUE(option_named(parsed.opts(), "quiet").hidden());
    EXPECT_TRUE(option_named(parsed.opts(), "token").required());
    EXPECT_TRUE(option_named(parsed.opts(), "verbose").count_occurrences());
    EXPECT_FALSE(option_named(parsed.opts(), "dry-run").takes_value());
}

TEST(CmdlineTest, JoinedSpecsWorkThroughPublicEntryPoint) {
    constexpr auto joined = join_specs<
        "\n    _Options\n      --token=\n",
        "\n        _Arguments\n          <input>\n">();

    const char* argv[] = {"tool", "--token", "secret", "file"};
    auto parsed        = try_parse_cmdline<joined>(4, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    EXPECT_EQ(parsed->arg<"input">(), "file");
    ASSERT_TRUE(parsed->opt<"--token">());
    EXPECT_EQ(*parsed->opt<"--token">(), "secret");
}

TEST(CmdlineTest, MaskingCoversOptionsThatTakeNoValue) {
    // "--flag does not take a value" names only the spelling for the same
    // reason the unknown-option message does, so the context line has to agree.
    const char* argv[] = {"tool", "--flag=hunter2", "in"};

    auto parsed = try_parse_cmdline<R"(
        _Arguments
          <first>  First.

        _Options
          --flag  A switch.
    )">(3, argv);

    ASSERT_FALSE(parsed);
    EXPECT_EQ(
        cmdline_error_message(parsed.error()), "--flag does not take a value");

    std::string error = format_cmdline_error(
        parsed.error(), 3, argv, default_syntax_faces(), false);
    EXPECT_EQ(error.find("hunter2"), std::string::npos) << error;
    EXPECT_NE(error.find("--flag=..."), std::string::npos) << error;
}

TEST(CmdlineTest, UsageFormatsExpectedText) {
    std::string plain = strip_ansi(rendered_usage<kSpec>("sync"));

    EXPECT_NE(plain.find("--config/-c=<path>"), std::string::npos);
    EXPECT_NE(plain.find("--tag/-t=<name>"), std::string::npos);
    EXPECT_EQ(plain.find("--tag/-t=<name>+"), std::string::npos);
    EXPECT_NE(plain.find("--token="), std::string::npos);
    EXPECT_NE(plain.find("--help/-h"), std::string::npos);
    EXPECT_NE(plain.find("Print this message and exit."), std::string::npos);
    EXPECT_EQ(plain.find("<source:path>"), std::string::npos);
    EXPECT_NE(plain.find("--[no-]feature"), std::string::npos);
    EXPECT_EQ(plain.find("--feature  "), std::string::npos);
    EXPECT_EQ(plain.find("--feature>"), std::string::npos);
    EXPECT_TRUE(plain.starts_with("\n │  Usage: sync"));
    EXPECT_TRUE(plain.ends_with("\n"));
    EXPECT_FALSE(plain.ends_with(" │\n"));
    EXPECT_NE(plain.find(" │  Usage: sync"), std::string::npos);
    EXPECT_EQ(plain.find("+│  --tag/-t=<name>"), std::string::npos);
    EXPECT_EQ(plain.find(">│  --[no-]feature"), std::string::npos);
    EXPECT_NE(plain.find("+│ Repeatable tags."), std::string::npos);
    EXPECT_NE(plain.find(">│ Toggleable feature flag."), std::string::npos);
    EXPECT_NE(plain.find("│ Output format."), std::string::npos);

    size_t help_row   = plain.find("\n │    --help/-h");
    size_t config_row = plain.find("\n │    --config/-c=");
    ASSERT_NE(help_row, std::string::npos);
    ASSERT_NE(config_row, std::string::npos);
    EXPECT_LT(help_row, config_row);

    size_t help_end = plain.find('\n', help_row + 1);
    ASSERT_NE(help_end, std::string::npos);
    EXPECT_EQ(plain.find("\n │\n", help_end), help_end);

    size_t option_rail = final_rail_column(plain, "\n │    --config/-c=");
    EXPECT_EQ(
        final_rail_column(plain, "\n │    --format/-f=[json|yaml]"),
        option_rail);
    EXPECT_EQ(final_rail_column(plain, "\n │    --tag/-t="), option_rail);
    EXPECT_EQ(final_rail_column(plain, "\n │    --help/-h"), option_rail);
}

TEST(CmdlineTest, UsageAlignsAttributesAcrossMultiByteDescriptions) {
    std::string plain = strip_ansi(rendered_usage<R"(
        _Options
          --aa=  Naïve café rate. [default: 1]
          --bb=  Plain ascii text. [default: 2]
    )">("tool"));

    EXPECT_EQ(
        marker_column(plain, "--aa=", "[default: 1]"),
        marker_column(plain, "--bb=", "[default: 2]"));
}

TEST(CmdlineTest, UsageDisplaysBasenameForUnixProgramPath) {
    std::string plain = strip_ansi(rendered_usage<kSpec>("./build/sync"));

    EXPECT_NE(plain.find(" │  Usage: sync"), std::string::npos);
    EXPECT_EQ(plain.find("./build/sync"), std::string::npos);
}

TEST(CmdlineTest, UsageDisplaysBasenameForWindowsProgramPath) {
    std::string plain =
        strip_ansi(rendered_usage<kSpec>(R"(C:\tools\sync.exe)"));

    EXPECT_NE(plain.find(" │  Usage: sync.exe"), std::string::npos);
    EXPECT_EQ(plain.find(R"(C:\tools\sync.exe)"), std::string::npos);
}

TEST(CmdlineTest, UsageShowsDefaultsButNotEnvOrRequired) {
    // A default value is part of what a reader chooses between, so it is shown.
    // An env-variable name and the bare fact that an option is required are
    // not.
    constexpr char kAttrSpec[] = R"(
        _Options
          --token=  Access token. [env: SECRET_TOKEN] [required]
          --config=  Config path. [default: cfg.toml]
    )";

    std::string plain = strip_ansi(rendered_usage<kAttrSpec>("tool"));

    EXPECT_NE(plain.find("[default: cfg.toml]"), std::string::npos) << plain;
    EXPECT_EQ(plain.find("SECRET_TOKEN"), std::string::npos) << plain;
    EXPECT_EQ(plain.find("[env:"), std::string::npos) << plain;
    EXPECT_EQ(plain.find("[required]"), std::string::npos) << plain;
}

TEST(CmdlineTest, EmptyAndProseOnlySpecsParse) {
    const char* argv[] = {"tool", "--help"};

    // A spec with no declarations still parses and honors the built-in help.
    auto empty = try_parse_cmdline<"">(2, argv);
    ASSERT_TRUE(empty) << cmdline_error_message(empty.error());
    EXPECT_TRUE(empty->args().empty());
    EXPECT_TRUE(empty->opts().empty());
    EXPECT_TRUE(empty->help_requested());

    // A spec that is only prose declares nothing but keeps its text in usage.
    auto prose = try_parse_cmdline<R"(
        A tool that does a thing, described in prose and nothing else.
    )">(2, argv);
    ASSERT_TRUE(prose) << cmdline_error_message(prose.error());
    EXPECT_TRUE(prose->args().empty());
    EXPECT_TRUE(prose->opts().empty());

    const char* plain_argv[] = {"tool"};
    auto rendered            = try_parse_cmdline<R"(
        A tool that does a thing, described in prose and nothing else.
    )">(1, plain_argv);
    ASSERT_TRUE(rendered) << cmdline_error_message(rendered.error());
    EXPECT_NE(
        strip_ansi(capture_usage(*rendered)).find("described in prose"),
        std::string::npos);
}

TEST(CmdlineTest, UsageWithoutAProgramNameLeavesNoGap) {
    // execve permits an argc of zero, and argv[0] may be null at any argc, so a
    // synopsis has to read without a name rather than around a missing one.
    constexpr char kNamelessSpec[] = R"(
        _Options
          --flag  A switch.
    )";

    auto parsed = try_parse_cmdline<kNamelessSpec>(0, nullptr);
    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());

    const std::string help = strip_ansi(capture_usage(*parsed));
    EXPECT_NE(help.find("Usage: [--help/-h]"), std::string::npos) << help;
    EXPECT_EQ(help.find("Usage:  "), std::string::npos) << help;
}

TEST(CmdlineTest, UsageOmitsTheHelpSeparatorWhenEveryOptionIsHidden) {
    // The blank line under the help switch separates it from the options below.
    // With all of them hidden there is nothing below, so the separator would
    // print as an empty gutter row.
    const char* argv[] = {"tool", "--help"};

    auto parsed = try_parse_cmdline<R"(
        _Options
          --secret=  A hidden option. [hidden]
    )">(2, argv);
    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());

    const std::string help = strip_ansi(capture_usage(*parsed));
    EXPECT_NE(help.find("--help/-h"), std::string::npos) << help;
    EXPECT_EQ(help.find("--secret"), std::string::npos) << help;

    // The help row follows the heading directly, with no separator row between
    // them and none after it.
    std::vector<std::string> rows;
    for (size_t begin = 0; begin <= help.size();) {
        const size_t end = help.find('\n', begin);
        rows.push_back(help.substr(
            begin,
            end == std::string::npos ? help.size() - begin : end - begin));
        if (end == std::string::npos) {
            break;
        }
        begin = end + 1;
    }

    // A row carrying nothing but the gutter is what an empty separator looks
    // like, so count how many of those trail the help row.
    size_t heading_row = rows.size();
    size_t help_row    = rows.size();
    for (size_t index = 0; index < rows.size(); ++index) {
        if (rows[index].find("Options") != std::string::npos) {
            heading_row = index;
        }

        if (rows[index].find("--help/-h") != std::string::npos) {
            help_row = index;
        }
    }

    ASSERT_LT(heading_row, rows.size());
    ASSERT_LT(help_row, rows.size());
    EXPECT_EQ(help_row, heading_row + 1) << help;
    for (size_t index = help_row + 1; index < rows.size(); ++index) {
        EXPECT_TRUE(rows[index].empty())
            << "row " << index << " is " << rows[index];
    }
}

TEST(CmdlineTest, UsageEscapesTheProgramName) {
    // execve lets a caller set argv[0] freely, and usage is the one path that
    // prints it on a successful run.
    constexpr char kEscape = '\x1b';
    const std::string attack =
        std::string("sync") + kEscape + "]0;PWNED\a" + kEscape + "[31m";

    std::string plain = strip_ansi(rendered_usage<R"(
        _Arguments
          <input>  Input.
    )">(attack));

    EXPECT_FALSE(has_control_bytes(plain));
    EXPECT_NE(plain.find("\\x1b"), std::string::npos);
    EXPECT_EQ(plain.find("PWNED\a"), std::string::npos);
}

TEST(CmdlineTest, UsageUsesCustomHelpLineWhenDeclared) {
    std::string long_plain = strip_ansi(rendered_usage<R"(
        _Options
          --help  Show custom help.
          --dry-run  Validate only.
    )">("tool"));

    EXPECT_NE(long_plain.find("--help"), std::string::npos);
    EXPECT_NE(long_plain.find("Show custom help."), std::string::npos);
    EXPECT_EQ(long_plain.find("\n │\n │    --dry-run"), std::string::npos);
    EXPECT_EQ(
        long_plain.find("Print this message and exit."), std::string::npos);

    std::string long_short_plain = strip_ansi(rendered_usage<R"(
        _Options
          --help/-h  Show custom help.
          --dry-run  Validate only.
    )">("tool"));

    EXPECT_NE(long_short_plain.find("--help/-h"), std::string::npos);
    EXPECT_NE(long_short_plain.find("Show custom help."), std::string::npos);
    EXPECT_EQ(
        long_short_plain.find("Print this message and exit."),
        std::string::npos);

    std::string short_plain = strip_ansi(rendered_usage<R"(
        _Options
          -h  Show custom help.
          --dry-run  Validate only.
    )">("tool"));

    EXPECT_NE(short_plain.find("-h"), std::string::npos);
    EXPECT_NE(short_plain.find("Show custom help."), std::string::npos);
    EXPECT_EQ(
        short_plain.find("Print this message and exit."), std::string::npos);
}

TEST(CmdlineTest, UsageOwnsItemIndentAndShiftsContinuations) {
    std::string plain = strip_ansi(rendered_usage<R"(
        _Top
          _Second
            <input>  Input.
                     Continued input text.
            --flag  Flag.
                    Continued flag text.
        _Back
        --root  Root.
                Continued root text.
    )">("tool"));
    EXPECT_NE(plain.find("\n │  Top\n"), std::string::npos);
    EXPECT_NE(plain.find("\n │    Second\n"), std::string::npos);
    EXPECT_NE(plain.find("\n │      <input>"), std::string::npos);
    EXPECT_EQ(plain.find("\n │    <input>"), std::string::npos);
    EXPECT_NE(plain.find("Continued input text."), std::string::npos);
    EXPECT_NE(plain.find("\n │      --flag"), std::string::npos);
    EXPECT_NE(
        plain.find("\n │        Continued flag text."), std::string::npos);
    EXPECT_NE(plain.find("\n │  Back\n"), std::string::npos);
    EXPECT_NE(plain.find("\n │    --root"), std::string::npos);
    EXPECT_NE(plain.find("\n │      Continued root text."), std::string::npos);
}

TEST(CmdlineTest, UsageSeparatesOptionBlocksWithContinuations) {
    std::string plain = strip_ansi(rendered_usage<R"(
        _Options
          --first  First.
            Continued first text.
          --second  Second.
    )">("tool"));

    size_t first        = plain.find("\n │    --first");
    size_t continuation = plain.find("\n │      Continued first text.");
    size_t separator    = plain.find("\n │\n", continuation);
    size_t second       = plain.find("\n │    --second", continuation);
    ASSERT_NE(first, std::string::npos);
    ASSERT_NE(continuation, std::string::npos);
    ASSERT_NE(separator, std::string::npos);
    ASSERT_NE(second, std::string::npos);
    EXPECT_LT(first, continuation);
    EXPECT_LT(continuation, separator);
    EXPECT_LT(separator, second);
}

TEST(CmdlineTest, UsageUnescapesDescriptionBrackets) {
    std::string plain = strip_ansi(rendered_usage<R"(
        _Options
          --output=  Write \[file\] path. [env: OUTPUT]
    )">("tool"));
    EXPECT_NE(plain.find("Write [file] path."), std::string::npos);
    EXPECT_EQ(plain.find(R"(\[file\])"), std::string::npos);
}

TEST(CmdlineTest, UsagePreservesOptionOrder) {
    std::string plain = strip_ansi(rendered_usage<R"(
        _First
          --zulu  Zulu.
          --alpha  Alpha.

        _Second
          --beta  Beta.
          --aardvark  Aardvark.
    )">("tool"));
    size_t alpha      = plain.find("--alpha");
    size_t zulu       = plain.find("--zulu");
    size_t second     = plain.find("Second");
    size_t aardvark   = plain.find("--aardvark");
    size_t beta       = plain.find("--beta");
    ASSERT_NE(alpha, std::string::npos);
    ASSERT_NE(zulu, std::string::npos);
    ASSERT_NE(second, std::string::npos);
    ASSERT_NE(aardvark, std::string::npos);
    ASSERT_NE(beta, std::string::npos);
    EXPECT_LT(zulu, alpha);
    EXPECT_LT(zulu, second);
    EXPECT_LT(beta, aardvark);
}

TEST(CmdlineTest, ColorPolicyHonorsEnvironment) {
    FILE* file = std::tmpfile();
    ASSERT_NE(file, nullptr);

    SavedColorEnv env;
    env.clear();
    EXPECT_FALSE(color_enabled(file));

    env.force_color_output();
    EXPECT_TRUE(color_enabled(file));

    setenv("NO_COLOR", "1", 1);
    EXPECT_FALSE(color_enabled(file));

    std::fclose(file);
}

TEST(CmdlineTest, ParserStripsCommonLeadingWhitespace) {
    auto parsed = runtime_cmdline<R"(
        _Arguments
          <input:path>  Input.

        _Options
          --dry-run     Validate only.
    )">();

    ASSERT_EQ(parsed.args().size(), 1);
    EXPECT_EQ(parsed.args()[0].name(), "input");
    ASSERT_EQ(parsed.opts().size(), 1);
    EXPECT_EQ(parsed.opts()[0].long_name(), "dry-run");
}

TEST(CmdlineTest, MatchesShortSwitchBlocksAndRepeatOptions) {
    const char* argv[] = {"sync", "--token=secret", "--quiet", "-vvv", "--tag",
                          "one",  "--tag=two",      "src",     "dst",  "inc1",
                          "inc2"};

    auto parsed = try_parse_cmdline<kSpec>(11, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    EXPECT_TRUE(parsed->opt<"--quiet">());
    static_assert(std::is_same_v<decltype(parsed->opt<"-v">()), const int&>);
    EXPECT_EQ(parsed->opt<"-v">(), 3);
    std::optional<std::string> token = parsed->opt<"--token">();
    ASSERT_TRUE(token);
    EXPECT_EQ(*token, "secret");
    EXPECT_EQ(parsed->opt<"--tag">(), (std::vector<std::string>{"one", "two"}));
    EXPECT_EQ(parsed->opt<"-t">(), (std::vector<std::string>{"one", "two"}));
    EXPECT_EQ(parsed->arg<"source">(), "src");
    EXPECT_EQ(parsed->arg<"destination">(), "dst");
    EXPECT_EQ(
        parsed->arg<"include">(), (std::vector<std::string>{"inc1", "inc2"}));
}

TEST(CmdlineTest, BareEqualsCollectMarkerGathersStrings) {
    // `--tag=+` is shorthand for `--tag=<string>+`: an unconstrained string
    // value that collects every occurrence into a vector.
    const char* argv[] = {"tool", "--tag=a", "--tag", "b", "--tag=c"};

    auto parsed = try_parse_cmdline<R"(
        _Options
          --tag=+  Tags.
    )">(5, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    static_assert(std::is_same_v<
                  std::remove_cvref_t<decltype(parsed->opt<"--tag">())>,
                  std::vector<std::string>>);
    EXPECT_EQ(
        parsed->opt<"--tag">(), (std::vector<std::string>{"a", "b", "c"}));
}

TEST(CmdlineTest, BareEqualsKeepLastMarkerKeepsFinalString) {
    // `--tag=>` takes an unconstrained string and keeps the last occurrence.
    const char* argv[] = {"tool", "--tag=a", "--tag=b"};

    auto parsed = try_parse_cmdline<R"(
        _Options
          --tag=>  Tag.
    )">(3, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    std::optional<std::string> tag = parsed->opt<"--tag">();
    ASSERT_TRUE(tag);
    EXPECT_EQ(*tag, "b");
}

TEST(CmdlineTest, BareEqualsKeepFirstMarkerKeepsInitialString) {
    // `--tag=<` takes an unconstrained string and keeps the first occurrence.
    // The lone '<' is the marker rather than a type placeholder opener.
    const char* argv[] = {"tool", "--tag=a", "--tag=b"};

    auto parsed = try_parse_cmdline<R"(
        _Options
          --tag=<  Tag.
    )">(3, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    std::optional<std::string> tag = parsed->opt<"--tag">();
    ASSERT_TRUE(tag);
    EXPECT_EQ(*tag, "a");
}

TEST(CmdlineTest, BareEqualsCollectMarkerRendersInUsageRail) {
    // A string value option carries no placeholder after its '=', and its
    // repeat marker sits in the rail beside the description, the same as any
    // typed repeatable option.
    std::string plain = strip_ansi(rendered_usage<R"(
        _Options
          --tag=+  Tags.
    )">("tool"));

    EXPECT_NE(plain.find("--tag="), std::string::npos) << plain;
    EXPECT_EQ(plain.find("--tag=+"), std::string::npos) << plain;
    EXPECT_NE(plain.find("+│ Tags."), std::string::npos) << plain;
}

TEST(CmdlineTest, RejectsShortBlocksWithValueOptions) {
    const char* argv[] = {"tool", "-vo", "file"};

    auto parsed = try_parse_cmdline<R"(
        _Options
          -v   Verbose.
          -o=  Output.
    )">(3, argv);

    ASSERT_FALSE(parsed);
    EXPECT_EQ(parsed.error().code, ErrorCode::kUnknown);
    EXPECT_EQ(cmdline_error_message(parsed.error()), "unknown option: -vo");
}

TEST(CmdlineTest, GroupedShortSwitchesEachSet) {
    // A block of distinct short switches sets every one it names, which is the
    // reason grouping exists. A declared switch left out of the block stays
    // unset.
    const char* argv[] = {"tool", "-ab"};

    auto parsed = try_parse_cmdline<R"(
        _Options
          --alpha/-a  Alpha.
          --beta/-b   Beta.
          --gamma/-g  Gamma.
    )">(2, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    EXPECT_TRUE(parsed->opt<"--alpha">());
    EXPECT_TRUE(parsed->opt<"--beta">());
    EXPECT_FALSE(parsed->opt<"--gamma">());
}

TEST(CmdlineTest, AccessorPrefixesSelectOnlyMatchingNameType) {
    const char* argv[] = {"tool", "-vv"};

    using Spec = TypedSpec<kSpec>;
    static_assert(Spec::is_help_name("--help"));
    static_assert(Spec::is_help_name("-h"));
    static_assert(!Spec::is_help_name("help"));
    static_assert(!Spec::is_help_name("h"));

    auto parsed = try_parse_cmdline<R"(
        _Options
          -v+  Verbose.
    )">(2, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    EXPECT_EQ(parsed->opt<"-v">(), 2);
}

TEST(CmdlineTest, AppliesDefaultsAndChoices) {
    const char* argv[] = {"sync", "--token", "secret", "src", "dst", "inc"};

    auto parsed = try_parse_cmdline<kSpec>(6, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    EXPECT_EQ(parsed->opt<"--format">(), "json");
}

TEST(CmdlineTest, ScalarDefaultsKeepCommas) {
    const char* argv[] = {"tool"};

    auto parsed = try_parse_cmdline<R"(
        _Options
          --name=  Name. [default: a,b]
    )">(1, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    EXPECT_EQ(parsed->opt<"--name">(), "a,b");
}

TEST(CmdlineTest, ScalarStringAccessorsDistinguishMissingFromEmpty) {
    const char* argv[] = {"tool", "--name="};

    auto parsed = try_parse_cmdline<R"(
        _Options
          --name=  Name.
    )">(2, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    std::optional<std::string> value = parsed->opt<"--name">();
    ASSERT_TRUE(value);
    EXPECT_TRUE(value->empty());

    const char* empty_argv[] = {"tool"};
    auto missing             = try_parse_cmdline<R"(
        _Options
          --name=  Name.
    )">(1, empty_argv);

    ASSERT_TRUE(missing) << cmdline_error_message(missing.error());
    EXPECT_FALSE(missing->opt<"--name">());
}

TEST(CmdlineTest, EmptyEnvironmentValueIsPresent) {
    SavedEnv saved("CMDLINE_EMPTY_NAME");
    setenv("CMDLINE_EMPTY_NAME", "", 1);

    const char* argv[] = {"tool"};

    auto parsed = try_parse_cmdline<R"(
        _Options
          --name=  Name. [env: CMDLINE_EMPTY_NAME]
    )">(1, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    std::optional<std::string> value = parsed->opt<"--name">();
    ASSERT_TRUE(value);
    EXPECT_TRUE(value->empty());
}

TEST(CmdlineTest, ScalarTypedDefaultsKeepCommas) {
    const char* argv[] = {"tool"};

    using Types = TypeList<CommaType>;

    auto parsed = try_parse_cmdline<
        R"(
        _Options
          --pair=<comma>  Pair. [default: a,b]
    )",
        Types>(1, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    EXPECT_EQ(parsed->opt<"--pair">(), 1);
}

TEST(CmdlineTest, RepeatDefaultsSplitCommas) {
    const char* argv[] = {"tool"};

    auto parsed = try_parse_cmdline<R"(
        _Options
          --tag=<name>+  Tags. [default: a,b,c\path,d\\path]
    )">(1, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    EXPECT_EQ(
        parsed->opt<"--tag">(),
        (std::vector<std::string>{"a", "b", R"(c\path)", R"(d\\path)"}));
}

TEST(CmdlineTest, RepeatEnvValuesSplitCommas) {
    SavedEnv saved("CMDLINE_TAGS");
    setenv("CMDLINE_TAGS", "a,b,c", 1);

    const char* argv[] = {"tool"};

    auto parsed = try_parse_cmdline<R"(
        _Options
          --tag=<name>+  Tags. [env: CMDLINE_TAGS]
    )">(1, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    EXPECT_EQ(
        parsed->opt<"--tag">(), (std::vector<std::string>{"a", "b", "c"}));
}

TEST(CmdlineTest, TypedDefaultsCanBeValidatedAtCompileTime) {
    const char* argv[] = {"server"};

    using Types = TypeList<PortType>;

    auto parsed = try_parse_cmdline<
        R"(
        _Options
          --port=<port>  Listen port. [default: 443]
    )",
        Types>(1, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    EXPECT_EQ(parsed->opt<"--port">(), 443);

    auto repeat = try_parse_cmdline<
        R"(
        _Options
          --port=<port>+  Listen ports. [default: 80,443]
    )",
        Types>(1, argv);

    ASSERT_TRUE(repeat) << cmdline_error_message(repeat.error());
    EXPECT_EQ(repeat->opt<"--port">(), (std::vector<int>{80, 443}));
}

TEST(CmdlineTest, BuiltInNumericTypesParseValuesAndDefaults) {
    const char* argv[] = {"tool", "--count", "-42", "--ratio", "0.25"};

    auto parsed = try_parse_cmdline<R"(
        _Options
          --count=<int>       Signed value to use.
          --limit=<uint>      Unsigned limit. [default: 1024]
          --ratio=<float>     Ratio to use.
          --scale=<double>    Scale factor. [default: 1.5]
          --offsets=<int>+    Signed offsets. [default: -1,0,42]
          --sizes=<uint>+     Unsigned sizes. [default: 8,16]
    )">(5, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    const std::optional<int64_t>& count = parsed->opt<"--count">();
    ASSERT_TRUE(count);
    EXPECT_EQ(*count, -42);
    EXPECT_EQ(parsed->opt<"--limit">(), 1024);

    const std::optional<float>& ratio = parsed->opt<"--ratio">();
    ASSERT_TRUE(ratio);
    EXPECT_FLOAT_EQ(*ratio, 0.25f);
    EXPECT_DOUBLE_EQ(parsed->opt<"--scale">(), 1.5);

    EXPECT_EQ(parsed->opt<"--offsets">(), (std::vector<int64_t>{-1, 0, 42}));
    EXPECT_EQ(parsed->opt<"--sizes">(), (std::vector<uint64_t>{8, 16}));
}

TEST(CmdlineTest, BuiltInFloatingTypesRejectInvalidValues) {
    const char* argv[] = {"tool", "--ratio", "bad"};

    auto parsed = try_parse_cmdline<R"(
        _Options
          --ratio=<double>  Ratio to use.
    )">(3, argv);

    ASSERT_FALSE(parsed);
    EXPECT_EQ(
        cmdline_error_message(parsed.error()),
        "'bad' is not a valid double for --ratio: invalid double");
}

TEST(CmdlineTest, BuiltInNumericTypesRejectInvalidValues) {
    const char* int_argv[] = {"tool", "--count", "bad"};

    auto invalid_int = try_parse_cmdline<R"(
        _Options
          --count=<int>  Signed value to use.
    )">(3, int_argv);

    ASSERT_FALSE(invalid_int);
    EXPECT_EQ(
        cmdline_error_message(invalid_int.error()),
        "'bad' is not a valid int for --count: invalid int");

    const char* uint_argv[] = {"tool", "--limit", "-1"};

    auto invalid_uint = try_parse_cmdline<R"(
        _Options
          --limit=<uint>  Unsigned value to use.
    )">(3, uint_argv);

    ASSERT_FALSE(invalid_uint);
    EXPECT_EQ(
        cmdline_error_message(invalid_uint.error()),
        "'-1' is not a valid uint for --limit: invalid uint");

    const char* float_argv[] = {"tool", "--ratio", "bad"};

    auto invalid_float = try_parse_cmdline<R"(
        _Options
          --ratio=<float>  Ratio to use.
    )">(3, float_argv);

    ASSERT_FALSE(invalid_float);
    EXPECT_EQ(
        cmdline_error_message(invalid_float.error()),
        "'bad' is not a valid float for --ratio: invalid float");
}

TEST(CmdlineTest, BuiltInNumericTypesRejectTrailingGarbageAndOverflow) {
    // A value has to be consumed whole, not just at its start, so a numeric
    // prefix followed by other text is rejected rather than truncated to the
    // prefix. A value too large for the type is rejected the same way.
    const auto reject = [](std::string_view value) {
        const char* argv[] = {"tool", "--count", value.data()};
        return try_parse_cmdline<R"(
            _Options
              --count=<int>  Signed value.
        )">(3, argv);
    };

    for (std::string_view value :
         {"12x", "0x10", "1 ", "99999999999999999999"}) {
        auto parsed = reject(value);
        ASSERT_FALSE(parsed) << value;
        EXPECT_EQ(parsed.error().code, ErrorCode::kBadArgument) << value;
    }

    // A trailing non-digit on a float is rejected the same way.
    const char* float_argv[] = {"tool", "--ratio", "1.5q"};
    auto bad_float           = try_parse_cmdline<R"(
        _Options
          --ratio=<double>  Ratio.
    )">(3, float_argv);
    ASSERT_FALSE(bad_float);
    EXPECT_EQ(
        cmdline_error_message(bad_float.error()),
        "'1.5q' is not a valid double for --ratio: invalid double");
}

TEST(CmdlineTest, TryParseCmdlineRejectsInvalidTypedValues) {
    const char* argv[] = {"server", "--port", "bad"};

    using Types = TypeList<PortType>;

    auto parsed = try_parse_cmdline<
        R"(
        _Options
          --port=<port>  Listen port.
    )",
        Types>(3, argv);

    ASSERT_FALSE(parsed);
    EXPECT_EQ(parsed.error().code, ErrorCode::kBadArgument);
    EXPECT_EQ(
        cmdline_error_message(parsed.error()),
        "'bad' is not a valid port for --port: invalid port");
    EXPECT_TRUE(parsed.error().location.has_location);
    EXPECT_EQ(parsed.error().location.argument_index, 2);

    const char* positional_argv[] = {"server", "bad"};

    auto positional = try_parse_cmdline<
        R"(
        _Arguments
          <port:port>  Listen port.
    )",
        Types>(2, positional_argv);

    ASSERT_FALSE(positional);
    EXPECT_EQ(positional.error().code, ErrorCode::kBadArgument);
    EXPECT_EQ(
        cmdline_error_message(positional.error()),
        "'bad' is not a valid port for port: invalid port");
    EXPECT_TRUE(positional.error().location.has_location);
    EXPECT_EQ(positional.error().location.argument_index, 1);
}

TEST(CmdlineTest, TryParseCmdlineRejectsInvalidTypedVariadicPositionals) {
    const char* argv[] = {"server", "80", "bad"};

    using Types = TypeList<PortType>;

    auto parsed = try_parse_cmdline<
        R"(
        _Arguments
          <ports:port>+  Listen ports.
    )",
        Types>(3, argv);

    ASSERT_FALSE(parsed);
    EXPECT_EQ(parsed.error().code, ErrorCode::kBadArgument);
    EXPECT_EQ(
        cmdline_error_message(parsed.error()),
        "'bad' is not a valid port for ports: invalid port");
    EXPECT_TRUE(parsed.error().location.has_location);
    EXPECT_EQ(parsed.error().location.argument_index, 2);
}

TEST(CmdlineTest, TryParseCmdlineReportsEnvAndDefaultTypedValueContext) {
    SavedEnv saved("CMDLINE_PORT");
    setenv("CMDLINE_PORT", "bad", 1);

    const char* argv[] = {"server"};

    using EnvTypes = TypeList<PortType>;

    auto env = try_parse_cmdline<
        R"(
        _Options
          --port=<port>  Listen port. [env: CMDLINE_PORT]
    )",
        EnvTypes>(1, argv);

    ASSERT_TRUE(env) << cmdline_error_message(env.error());
    std::optional<int> port = env->opt<"--port">();
    EXPECT_FALSE(port);
    ASSERT_EQ(env->warnings().size(), 1);

    // The same invalid value on a required option with no default is the reason
    // the option cannot be satisfied, so it is the error rather than a warning
    // that a bare missing-value message would then hide.
    auto required = try_parse_cmdline<
        R"(
        _Options
          --port=<port>  Listen port. [env: CMDLINE_PORT] [required]
    )",
        EnvTypes>(1, argv);

    ASSERT_FALSE(required);
    EXPECT_EQ(required.error().code, ErrorCode::kBadArgument);
    EXPECT_EQ(
        cmdline_error_message(required.error()),
        "'bad' is not a valid port for environment variable CMDLINE_PORT: "
        "invalid port");

    EXPECT_EQ(
        cmdline_error_message(env->warnings()[0]),
        "'bad' is not a valid port for environment variable CMDLINE_PORT: "
        "invalid port");
    EXPECT_FALSE(env->warnings()[0].location.has_location);
    std::string env_diagnostic = format_cmdline_warning(
        env->warnings()[0], default_syntax_faces(), false);
    EXPECT_NE(
        env_diagnostic.find("warning: ignoring invalid environment variable"),
        std::string::npos);
    EXPECT_NE(env_diagnostic.find("CMDLINE_PORT=bad"), std::string::npos);
    EXPECT_NE(
        env_diagnostic.find("^-- 'bad' is not a valid port"),
        std::string::npos);

    auto env_with_default = try_parse_cmdline<
        R"(
        _Options
          --port=<port>  Listen port. [env: CMDLINE_PORT] [default: 443]
    )",
        EnvTypes>(1, argv);

    ASSERT_TRUE(env_with_default)
        << cmdline_error_message(env_with_default.error());
    EXPECT_EQ(env_with_default->opt<"--port">(), 443);
    ASSERT_EQ(env_with_default->warnings().size(), 1);

    SavedEnv channel_saved("CMDLINE_CHANNEL");
    setenv("CMDLINE_CHANNEL", "bad", 1);

    auto choice_env = try_parse_cmdline<R"(
        _Options
          --channel=[dev|prod]  Release channel. [env: CMDLINE_CHANNEL] [default: prod]
    )">(1, argv);

    ASSERT_TRUE(choice_env) << cmdline_error_message(choice_env.error());
    EXPECT_EQ(choice_env->opt<"--channel">(), "prod");
    ASSERT_EQ(choice_env->warnings().size(), 1);
    EXPECT_NE(
        cmdline_error_message(choice_env->warnings()[0])
            .find(
                "'bad' is not an allowed value for environment variable "
                "CMDLINE_CHANNEL"),
        std::string::npos);

    using DefaultTypes = TypeList<RuntimePortType>;

    auto fallback = try_parse_cmdline<
        R"(
        _Options
          --port=<runtime-port>  Listen port. [default: bad]
    )",
        DefaultTypes>(1, argv);

    ASSERT_FALSE(fallback);
    EXPECT_EQ(fallback.error().code, ErrorCode::kBadArgument);
    EXPECT_EQ(
        cmdline_error_message(fallback.error()),
        "'bad' is not a valid runtime-port for default for --port: "
        "invalid port");
    EXPECT_FALSE(fallback.error().location.has_location);
    std::string fallback_diagnostic = format_cmdline_error(
        fallback.error(), 1, argv, default_syntax_faces(), false);
    EXPECT_NE(fallback_diagnostic.find("[default: bad]"), std::string::npos);
    EXPECT_NE(
        fallback_diagnostic.find("^-- 'bad' is not a valid runtime-port"),
        std::string::npos);
}

TEST(CmdlineTest, ValueSourcePrecedenceIsArgvThenEnvThenDefault) {
    // A value can come from three places at once, and the order between them is
    // fixed: an argv value wins over the environment, which wins over the
    // default. Only the fallback cases were covered before, so a silent
    // inversion of the priority would not have shown.
    SavedEnv saved("CMDLINE_PRECEDENCE_NAME");
    constexpr char kSpec[] = R"(
        _Options
          --name=  Name. [env: CMDLINE_PRECEDENCE_NAME] [default: from-default]
    )";

    setenv("CMDLINE_PRECEDENCE_NAME", "from-env", 1);
    const char* argv_value[] = {"tool", "--name", "from-argv"};
    auto argv_wins           = try_parse_cmdline<kSpec>(3, argv_value);
    ASSERT_TRUE(argv_wins) << cmdline_error_message(argv_wins.error());
    EXPECT_EQ(argv_wins->opt<"--name">(), "from-argv");

    // With no argv value, a present environment value wins over the default.
    const char* no_argv[] = {"tool"};
    auto env_wins         = try_parse_cmdline<kSpec>(1, no_argv);
    ASSERT_TRUE(env_wins) << cmdline_error_message(env_wins.error());
    EXPECT_EQ(env_wins->opt<"--name">(), "from-env");

    // With neither, the default is used.
    unsetenv("CMDLINE_PRECEDENCE_NAME");
    auto default_wins = try_parse_cmdline<kSpec>(1, no_argv);
    ASSERT_TRUE(default_wins) << cmdline_error_message(default_wins.error());
    EXPECT_EQ(default_wins->opt<"--name">(), "from-default");
}

TEST(CmdlineTest, RequiredOptionIsSatisfiedByEnvironmentValue) {
    // A required option needs a value from some source, and the environment is
    // one of them, so a present environment value satisfies the requirement
    // rather than leaving it to report as missing.
    SavedEnv saved("CMDLINE_REQUIRED_TOKEN");
    setenv("CMDLINE_REQUIRED_TOKEN", "from-env", 1);

    const char* argv[] = {"tool"};
    auto parsed        = try_parse_cmdline<R"(
        _Options
          --token=  Access token. [env: CMDLINE_REQUIRED_TOKEN] [required]
    )">(1, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    EXPECT_EQ(parsed->opt<"--token">(), "from-env");
}

TEST(CmdlineTest, ParseCmdlinePrintsInvalidEnvironmentWarnings) {
    SavedEnv saved("CMDLINE_PORT");
    setenv("CMDLINE_PORT", "bad", 1);

    const char* argv[] = {"server"};

    testing::internal::CaptureStderr();
    auto parsed = parse_cmdline<
        R"(
        _Options
          --port=<port>  Listen port. [env: CMDLINE_PORT]
    )",
        TypeList<PortType>>(1, argv);
    std::string warning = testing::internal::GetCapturedStderr();

    std::optional<int> port = parsed.opt<"--port">();
    EXPECT_FALSE(port);
    EXPECT_NE(
        warning.find("warning: ignoring invalid environment variable"),
        std::string::npos);
    EXPECT_NE(warning.find("CMDLINE_PORT=bad"), std::string::npos);
}

TEST(CmdlineTest, TryParseCmdlineIgnoresUnselectedRepeatValues) {
    const char* argv[] = {"server", "--port", "80", "--port", "bad"};

    using Types = TypeList<PortType>;

    auto parsed = try_parse_cmdline<
        R"(
        _Options
          --port=<port><  First port wins.
    )",
        Types>(5, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    std::optional<int> port = parsed->opt<"--port">();
    ASSERT_TRUE(port);
    EXPECT_EQ(*port, 80);

    const char* last_argv[] = {"server", "--port", "bad", "--port", "443"};

    auto last = try_parse_cmdline<
        R"(
        _Options
          --port=<port>>  Last port wins.
    )",
        Types>(5, last_argv);

    ASSERT_TRUE(last) << cmdline_error_message(last.error());
    std::optional<int> last_port = last->opt<"--port">();
    ASSERT_TRUE(last_port);
    EXPECT_EQ(*last_port, 443);

    const char* choice_argv[] = {
        "server", "--channel", "bad", "--channel", "prod"};

    auto choice = try_parse_cmdline<R"(
        _Options
          --channel=[dev|prod]>  Last channel wins.
    )">(5, choice_argv);

    ASSERT_TRUE(choice) << cmdline_error_message(choice.error());
    std::optional<std::string> channel = choice->opt<"--channel">();
    ASSERT_TRUE(channel);
    EXPECT_EQ(*channel, "prod");
}

TEST(CmdlineTest, RejectsInvalidChoices) {
    const char* argv[] = {"sync", "--token", "secret", "--format",
                          "xml",  "src",     "dst",    "inc"};

    auto parsed = try_parse_cmdline<kSpec>(8, argv);

    ASSERT_FALSE(parsed);
    EXPECT_EQ(parsed.error().code, ErrorCode::kBadArgument);
}

TEST(CmdlineTest, RuntimeErrorContextPointsAtBadArgument) {
    const char* argv[] = {"sync", "--token", "secret", "--format",
                          "xml",  "src",     "dst",    "inc"};

    auto parsed = try_parse_cmdline<kSpec>(8, argv);

    ASSERT_FALSE(parsed);
    std::string error = format_cmdline_error(
        parsed.error(), 8, argv, default_syntax_faces(), false);
    EXPECT_TRUE(
        error.starts_with("\n │  error: command-line parsing failed\n"));
    EXPECT_NE(
        error.find("\n │  sync --token secret --format xml src dst inc"),
        std::string::npos);
    EXPECT_NE(
        error.find(
            "^-- 'xml' is not an allowed value for --format/-f "
            "(valid: json|yaml)"),
        std::string::npos);
}

TEST(CmdlineTest, TypeConversionErrorOutlivesATemporaryReason) {
    const char* argv[] = {"server", "bad"};

    auto parsed = try_parse_cmdline<
        R"(
        _Arguments
          <port:formatted-port>
    )",
        TypeList<FormattedPortType>>(2, argv);

    ASSERT_FALSE(parsed);
    EXPECT_EQ(
        cmdline_error_message(parsed.error()),
        "'bad' is not a valid formatted-port for port: 'bad' is out of range");
}

TEST(CmdlineTest, RuntimeErrorContextQuotesArgumentsWithSpaces) {
    const char* argv[] = {"server", "bad value"};

    auto parsed = try_parse_cmdline<
        R"(
        _Arguments
          <port:port>
    )",
        TypeList<PortType>>(2, argv);

    ASSERT_FALSE(parsed);
    std::string error = format_cmdline_error(
        parsed.error(), 2, argv, default_syntax_faces(), false);
    EXPECT_NE(error.find("server 'bad value'"), std::string::npos);
    EXPECT_NE(
        error.find("      ^-- 'bad value' is not a valid port"),
        std::string::npos);
}

TEST(CmdlineTest, RuntimeErrorContextUsesUsageGutterForMissingArguments) {
    const char* argv[] = {"sync"};

    auto parsed = try_parse_cmdline<R"(
        _Arguments
          <input>  Input path.
    )">(1, argv);

    ASSERT_FALSE(parsed);
    std::string error = format_cmdline_error(
        parsed.error(), 1, argv, default_syntax_faces(), false);

    EXPECT_TRUE(
        error.starts_with("\n │  error: command-line parsing failed\n"));
    EXPECT_NE(error.find("\n │  sync\n"), std::string::npos);
    EXPECT_NE(
        error.find("^-- missing positional argument: input"),
        std::string::npos);
}

TEST(CmdlineTest, RuntimeErrorContextDisplaysBasenameForUnixProgramPath) {
    const char* argv[] = {"./build/sync", "--format", "xml"};

    auto parsed = try_parse_cmdline<kSpec>(3, argv);

    ASSERT_FALSE(parsed);
    std::string error = format_cmdline_error(
        parsed.error(), 3, argv, default_syntax_faces(), false);

    EXPECT_NE(error.find("\n │  sync --format xml\n"), std::string::npos);
    EXPECT_EQ(error.find("./build/sync"), std::string::npos);
}

TEST(CmdlineTest, RuntimeErrorContextDisplaysBasenameForWindowsProgramPath) {
    const char* argv[] = {R"(C:\tools\sync.exe)", "--format", "xml"};

    auto parsed = try_parse_cmdline<kSpec>(3, argv);

    ASSERT_FALSE(parsed);
    std::string error = format_cmdline_error(
        parsed.error(), 3, argv, default_syntax_faces(), false);

    EXPECT_NE(error.find("\n │  sync.exe --format xml\n"), std::string::npos);
    EXPECT_EQ(error.find(R"(C:\tools\sync.exe)"), std::string::npos);
}

TEST(CmdlineTest, RuntimeErrorCaretFollowsTruncatedProgramName) {
    const char* argv[] = {"/opt/a/very/long/path/sync", "--bogus"};
    CmdlineError error{
        .code     = ErrorCode::kUnknown,
        .info     = subject_info(CmdlineErrorType::kUnknownOption, "--bogus"),
        .location = ValueLocation::argv(1),
    };

    CmdlineContext context = make_cmdline_context(error, 2, argv);

    EXPECT_EQ(context.line, "sync --bogus");
    EXPECT_EQ(context.column, context.line.find("--bogus"));
}

TEST(CmdlineTest, NullProgramNameDoesNotShiftArguments) {
    // execve allows a null argv[0], so a caller can reach this. Dropping the
    // slot would shift every later token down and silently discard the first
    // real argument, which is how a security-relevant switch disappears.
    constexpr char kShiftSpec[] = R"(
        _Arguments
          <files>*  Files.

        _Options
          --unsafe       A switch.
          --verbose/-v+  Verbosity.
          --out=         Output.
    )";

    const char* switch_argv[] = {nullptr, "--unsafe", "a"};
    auto with_switch          = try_parse_cmdline<kShiftSpec>(3, switch_argv);
    ASSERT_TRUE(with_switch) << cmdline_error_message(with_switch.error());
    EXPECT_TRUE(with_switch->opt<"--unsafe">());
    EXPECT_EQ(with_switch->arg<"files">(), (std::vector<std::string>{"a"}));

    const char* count_argv[] = {nullptr, "-v", "-v", "a"};
    auto counted             = try_parse_cmdline<kShiftSpec>(4, count_argv);
    ASSERT_TRUE(counted) << cmdline_error_message(counted.error());
    EXPECT_EQ(counted->opt<"-v">(), 2);

    const char* value_argv[] = {nullptr, "--out", "x", "a"};
    auto valued              = try_parse_cmdline<kShiftSpec>(4, value_argv);
    ASSERT_TRUE(valued) << cmdline_error_message(valued.error());
    EXPECT_EQ(valued->opt<"--out">(), "x");
    EXPECT_EQ(valued->arg<"files">(), (std::vector<std::string>{"a"}));

    // The help escape hatch has to survive it too.
    const char* help_argv[] = {nullptr, "--help"};
    auto helped             = try_parse_cmdline<kShiftSpec>(2, help_argv);
    ASSERT_TRUE(helped) << cmdline_error_message(helped.error());
    EXPECT_TRUE(helped->help_requested());
}

TEST(CmdlineTest, RuntimeErrorContextToleratesNullArgv) {
    auto parsed = try_parse_cmdline<R"(
        _Arguments
          <input>  Input path.
    )">(3, nullptr);

    ASSERT_FALSE(parsed);
    CmdlineContext context = make_cmdline_context(parsed.error(), 3, nullptr);
    EXPECT_TRUE(context.line.empty());
    EXPECT_EQ(context.column, 0);

    std::string error = format_cmdline_error(
        parsed.error(), 3, nullptr, default_syntax_faces(), false);
    EXPECT_EQ(
        error,
        "\n │  error: command-line parsing failed\n"
        " │  missing positional argument: input\n");
}

TEST(CmdlineTest, RejectsExtraPositionalArguments) {
    const char* argv[] = {"tool", "input", "extra"};

    auto parsed = try_parse_cmdline<R"(
        _Arguments
          <input>  Input path.
    )">(3, argv);

    ASSERT_FALSE(parsed);
    EXPECT_EQ(parsed.error().code, ErrorCode::kOverflow);
    EXPECT_EQ(
        cmdline_error_message(parsed.error()),
        "unexpected positional argument: extra");
    EXPECT_TRUE(parsed.error().location.has_location);
    EXPECT_EQ(parsed.error().location.argument_index, 2);
}

TEST(CmdlineTest, CaretAlignsUnderMultiByteText) {
    const char* argv[] = {"prog", "éééé", "bad"};
    CmdlineError error{
        .code     = ErrorCode::kUnknown,
        .info     = subject_info(CmdlineErrorType::kUnknownOption, "bad"),
        .location = ValueLocation::argv(2),
    };

    std::string rendered =
        format_cmdline_error(error, 3, argv, default_syntax_faces(), false);

    // "prog éééé " is ten columns even though it is fourteen bytes.
    EXPECT_EQ(caret_pad(rendered), std::string(" │  ").size() + 10);
}

TEST(CmdlineTest, CaretAlignsUnderWideCharacters) {
    const char* argv[] = {"prog", "日本語", "bad"};
    CmdlineError error{
        .code     = ErrorCode::kUnknown,
        .info     = subject_info(CmdlineErrorType::kUnknownOption, "bad"),
        .location = ValueLocation::argv(2),
    };

    std::string rendered =
        format_cmdline_error(error, 3, argv, default_syntax_faces(), false);

    // Each ideograph occupies two terminal columns, so "prog 日本語 " is
    // twelve.
    EXPECT_EQ(caret_pad(rendered), std::string(" │  ").size() + 12);
}

TEST(CmdlineTest, UnknownOptionContextMasksTheInlineValue) {
    // The message names only the spelling so an inline secret stays out of it.
    // The context line sits directly above that message, so it has to withhold
    // the value too.
    const char* argv[] = {"tool", "--dbpass=SUPERSECRET", "realinput"};

    auto parsed = try_parse_cmdline<R"(
        _Arguments
          <input>  Input.
    )">(3, argv);

    ASSERT_FALSE(parsed);
    std::string error = format_cmdline_error(
        parsed.error(), 3, argv, default_syntax_faces(), false);

    EXPECT_EQ(error.find("SUPERSECRET"), std::string::npos) << error;
    EXPECT_NE(error.find("--dbpass=..."), std::string::npos) << error;

    // Tokens that were accepted are the user's own context and stay intact.
    EXPECT_NE(error.find("realinput"), std::string::npos) << error;
}

TEST(CmdlineTest, BytesThatDecodeToNothingAreEscaped) {
    // A byte outside any well-formed sequence has no width a terminal agrees
    // on: one following Unicode guidance shows a single replacement character
    // for a truncated sequence, so passing the bytes through would leave the
    // caret ahead of where it belongs. Escaping them keeps the output
    // decodable, which is what makes a column count mean something.
    const std::string attack =
        "x\xe0\xa0"   // three-byte lead with its third byte missing
        "y\xbf"       // continuation byte with no lead
        "z\xf8"       // lead byte no sequence may start with
        "w\xc0\xaf";  // overlong encoding of '/'

    const char* argv[] = {"tool", attack.c_str(), "notanint"};

    auto parsed = try_parse_cmdline<R"(
        _Arguments
          <a>      Anything.
          <b:int>  A number.
    )">(3, argv);

    ASSERT_FALSE(parsed);
    const std::string rendered = format_cmdline_error(
        parsed.error(), 3, argv, default_syntax_faces(), false);

    // Nothing undecodable survives, and the escapes name the bytes that were
    // there so a reader can see what was passed.
    EXPECT_FALSE(has_control_bytes(rendered));
    for (std::string_view escape :
         {"\\xe0", "\\xa0", "\\xbf", "\\xf8", "\\xc0", "\\xaf"}) {
        EXPECT_NE(rendered.find(escape), std::string::npos) << escape;
    }

    // The ordinary letters around them are untouched.
    EXPECT_NE(rendered.find("x\\xe0\\xa0y"), std::string::npos);

    // Valid multi-byte text on the same path still goes out as itself.
    const std::string japanese = "\xe6\x97\xa5\xe6\x9c\xac";
    const char* utf8_argv[]    = {"tool", japanese.c_str(), "notanint"};

    auto utf8_parsed = try_parse_cmdline<R"(
        _Arguments
          <a>      Anything.
          <b:int>  A number.
    )">(3, utf8_argv);

    ASSERT_FALSE(utf8_parsed);
    const std::string utf8_rendered = format_cmdline_error(
        utf8_parsed.error(), 3, utf8_argv, default_syntax_faces(), false);
    EXPECT_NE(utf8_rendered.find(japanese), std::string::npos);
}

TEST(CmdlineTest, C1ControlBytesAreEscapedWithoutBreakingUtf8) {
    // U+009B is CSI and U+009D is OSC. Both spellings appear below on purpose.
    // A terminal in UTF-8 mode acts on the encoded pair C2 9B and discards the
    // bare byte 0x9B, so a byte-level rule escapes the harmless spelling and
    // lets the dangerous one through. The C1 range is also where UTF-8
    // continuation bytes live, so the rule cannot simply reject the range
    // either without destroying ordinary text.
    const std::string attack =
        "--z\x9b"
        "1m\x9d"
        "0;x\xc2\x9b"
        "31m\xc2\x85"
        "y";
    const char* argv[] = {"tool", attack.c_str()};

    auto parsed = try_parse_cmdline<R"(
        _Options
          --known  A switch.
    )">(2, argv);

    ASSERT_FALSE(parsed);
    std::string error = format_cmdline_error(
        parsed.error(), 2, argv, default_syntax_faces(), false);

    EXPECT_FALSE(has_control_bytes(error)) << error;
    EXPECT_EQ(error.find('\x9b'), std::string::npos);
    EXPECT_EQ(error.find('\x9d'), std::string::npos);
    EXPECT_NE(error.find("\\x9b"), std::string::npos) << error;

    // The encoded spellings have to be gone as sequences, not merely as bytes.
    EXPECT_EQ(error.find("\xc2\x9b"), std::string::npos) << error;
    EXPECT_EQ(error.find("\xc2\x85"), std::string::npos) << error;

    // Overlong forms and surrogates decode to nothing legitimate, so they are
    // escaped rather than forwarded for a terminal to interpret its own way.
    const std::string malformed  = "--z\xc0\x80\xe0\x82\x9b\xed\xa0\x80";
    const char* malformed_argv[] = {"tool", malformed.c_str()};

    auto from_malformed = try_parse_cmdline<R"(
        _Options
          --known  A switch.
    )">(2, malformed_argv);
    ASSERT_FALSE(from_malformed);
    EXPECT_FALSE(has_control_bytes(format_cmdline_error(
        from_malformed.error(), 2, malformed_argv, default_syntax_faces(),
        false)));

    // The same bytes appearing inside valid sequences are text. Without the
    // distinction this would render as hex, and the diagnostic's own gutter
    // would too, since U+2502 is 0xE2 0x94 0x82.
    const char* utf8_argv[] = {"prog", "日本語", "bad"};
    CmdlineError utf8_error{
        .code     = ErrorCode::kUnknown,
        .info     = subject_info(CmdlineErrorType::kUnknownOption, "bad"),
        .location = ValueLocation::argv(2),
    };

    std::string rendered = format_cmdline_error(
        utf8_error, 3, utf8_argv, default_syntax_faces(), false);
    EXPECT_NE(rendered.find("日本語"), std::string::npos) << rendered;
    EXPECT_NE(rendered.find("│"), std::string::npos) << rendered;
    EXPECT_FALSE(has_control_bytes(rendered));
}

TEST(CmdlineTest, DiagnosticsEscapeControlBytesFromEveryOrigin) {
    constexpr char kEscape = '\x1b';
    const std::string attack =
        std::string(1, kEscape) + "]0;pwned\a" + kEscape + "[31m";

    // argv: the token is quoted, but the message repeats the same bytes.
    const std::string argv_token = "--z" + attack;
    const char* argv[]           = {"tool", argv_token.c_str()};

    auto from_argv = try_parse_cmdline<R"(
        _Options
          --known  A switch.
    )">(2, argv);
    ASSERT_FALSE(from_argv);
    EXPECT_FALSE(has_control_bytes(cmdline_error_message(from_argv.error())));
    EXPECT_FALSE(has_control_bytes(format_cmdline_error(
        from_argv.error(), 2, argv, default_syntax_faces(), false)));

    // Environment: this one renders on an otherwise successful run, and it is
    // the remaining origin whose text reaches a diagnostic unquoted.
    SavedEnv saved("CMDLINE_ESCAPE_PORT");
    setenv("CMDLINE_ESCAPE_PORT", ("9" + attack).c_str(), 1);

    const char* env_argv[] = {"tool"};
    auto from_env          = try_parse_cmdline<
                 R"(
        _Options
          --port=<port>  Port. [env: CMDLINE_ESCAPE_PORT]
    )",
                 TypeList<PortType>>(1, env_argv);

    ASSERT_TRUE(from_env) << cmdline_error_message(from_env.error());
    ASSERT_FALSE(from_env->warnings().empty());
    for (const CmdlineError& warning : from_env->warnings()) {
        EXPECT_FALSE(has_control_bytes(
            format_cmdline_warning(warning, default_syntax_faces(), false)));
    }
}

TEST(CmdlineTest, EscapingPreservesMultiByteTextOnEveryPath) {
    // Escaping decides per code point, so text that merely contains a byte in
    // the C1 range must survive. The obvious cases do not exercise that: a bare
    // multi-byte token needs no quoting and takes the early return, so the
    // quoting loop only sees such text when something else forces quoting.

    // argv, quoted because of the space, so the loop runs over the sequences.
    const char* argv[] = {"tool", "日本 語", "--bogus"};
    CmdlineError error{
        .code     = ErrorCode::kUnknown,
        .info     = subject_info(CmdlineErrorType::kUnknownOption, "--bogus"),
        .location = ValueLocation::argv(2),
    };

    std::string rendered =
        format_cmdline_error(error, 3, argv, default_syntax_faces(), false);
    EXPECT_NE(rendered.find("日本 語"), std::string::npos) << rendered;
    EXPECT_FALSE(has_control_bytes(rendered));

    // The program name goes through escaped() rather than the quoting path.
    std::string usage = strip_ansi(rendered_usage<R"(
        _Arguments
          <input>  Input.
    )">("日本語"));
    EXPECT_NE(usage.find("日本語"), std::string::npos) << usage;

    // An environment value reaches a warning through escape_control_text.
    SavedEnv saved("CMDLINE_UTF8_PORT");
    setenv("CMDLINE_UTF8_PORT", "ポート", 1);

    const char* env_argv[] = {"tool"};
    auto parsed            = try_parse_cmdline<
                   R"(
        _Options
          --port=<port>  Port. [env: CMDLINE_UTF8_PORT]
    )",
                   TypeList<PortType>>(1, env_argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    ASSERT_EQ(parsed->warnings().size(), 1u);

    std::string warning = format_cmdline_warning(
        parsed->warnings()[0], default_syntax_faces(), false);
    EXPECT_NE(warning.find("ポート"), std::string::npos) << warning;
    EXPECT_FALSE(has_control_bytes(warning));
}

TEST(CmdlineTest, ControlCharactersInTokensAreEscaped) {
    const char* tab_argv[] = {"prog", "a\tb", "bad"};
    CmdlineError error{
        .code     = ErrorCode::kUnknown,
        .info     = subject_info(CmdlineErrorType::kUnknownOption, "bad"),
        .location = ValueLocation::argv(2),
    };

    CmdlineContext tab = make_cmdline_context(error, 3, tab_argv);
    EXPECT_EQ(tab.line, "prog 'a\\tb' bad");
    EXPECT_EQ(tab.line.find('\t'), std::string::npos);

    const char* newline_argv[] = {"prog", "x\ny", "bad"};

    CmdlineContext newline = make_cmdline_context(error, 3, newline_argv);
    EXPECT_EQ(newline.line, "prog 'x\\ny' bad");
    EXPECT_EQ(newline.line.find('\n'), std::string::npos);
}

TEST(CmdlineTest, TrimmedContextStaysValidUtf8) {
    std::string wide;
    for (int index = 0; index < 60; ++index) {
        wide += "é";
    }

    const char* argv[] = {"prog", wide.c_str(), "bad"};
    CmdlineError error{
        .code     = ErrorCode::kUnknown,
        .info     = subject_info(CmdlineErrorType::kUnknownOption, "bad"),
        .location = ValueLocation::argv(2),
    };

    CmdlineContext context = make_cmdline_context(error, 3, argv);

    ASSERT_NE(context.line.find("..."), std::string::npos);
    for (size_t offset = 0; offset < context.line.size();) {
        size_t length = utf8_sequence_length(
            static_cast<unsigned char>(context.line[offset]));
        ASSERT_LE(offset + length, context.line.size());
        for (size_t index = 1; index < length; ++index) {
            EXPECT_FALSE(is_utf8_boundary(context.line, offset + index));
        }
        offset += length;
    }
}

// Sweeps trimming across every alignment of a multi-byte line against the
// window edge. Example-based tests only cover the shapes their author pictured,
// which is how a trimming bug survives a green suite.
TEST(CmdlineTest, TrimmedContextHoldsItsInvariantsAcrossAlignments) {
    for (size_t chars = 1; chars <= 60; ++chars) {
        for (int width = 2; width <= 4; ++width) {
            std::string glyph = width == 2   ? "é"
                                : width == 3 ? "日"
                                             : "\U0001F680";
            std::string line;
            for (size_t index = 0; index < chars; ++index) {
                line += glyph;
            }

            for (size_t column = 0; column <= line.size(); ++column) {
                if (!is_utf8_boundary(line, column)) {
                    continue;
                }

                CmdlineContext context;
                context.line   = line;
                context.column = column;
                context        = trim_cmdline_context(std::move(context));

                EXPECT_LE(context.column, context.line.size())
                    << "chars=" << chars << " width=" << width;
                EXPECT_TRUE(is_utf8_boundary(context.line, context.column))
                    << "chars=" << chars << " width=" << width;
            }
        }
    }
}

TEST(CmdlineTest, TrimmedContextKeepsTheCaretOnItsToken) {
    // Twenty four-byte characters push the window edge into the middle of a
    // sequence, which is the alignment that turned the leading ellipsis into an
    // insertion rather than a replacement.
    std::string wide;
    for (int index = 0; index < 20; ++index) {
        wide += "\U0001F680";
    }

    const char* argv[] = {"prog", wide.c_str(), "bad", "tail"};
    CmdlineError error{
        .code     = ErrorCode::kUnknown,
        .info     = subject_info(CmdlineErrorType::kUnknownOption, "bad"),
        .location = ValueLocation::argv(2),
    };

    CmdlineContext context = make_cmdline_context(error, 4, argv);

    EXPECT_LE(context.line.size(), kContextSize);
    ASSERT_LT(context.column, context.line.size());
    EXPECT_EQ(context.line.compare(context.column, 3, "bad"), 0)
        << "line=" << context.line << " column=" << context.column;
}

TEST(CmdlineTest, DisplayWidthIsBoundedByLength) {
    // Width is summed per code point, so no input can report more than two
    // columns per byte however malformed it is.
    const std::string samples[] = {
        "",
        "plain",
        "éé",
        "日本",
        "\U0001F680",
        std::string("\xff\xfe\x80\x80", 4),
        std::string("\xe0", 1),
        std::string("\xf0\x9f", 2),
    };

    for (const std::string& sample : samples) {
        EXPECT_LE(display_width(sample), 2 * sample.size()) << sample.size();
    }
}

TEST(CmdlineTest, RuntimeErrorContextIsTrimmedAroundBadArgument) {
    std::string left(70, 'a');
    std::string right(70, 'b');
    const char* argv[] = {"tool", left.c_str(), right.c_str(), "--bad", "tail"};
    CmdlineError error{
        .code     = ErrorCode::kUnknown,
        .info     = subject_info(CmdlineErrorType::kUnknownOption, "--bad"),
        .location = ValueLocation::argv(3),
    };

    CmdlineContext context = make_cmdline_context(error, 5, argv);

    EXPECT_EQ(context.line.size(), kContextSize);
    EXPECT_NE(context.line.find("..."), std::string::npos);
    EXPECT_NE(context.line.find("--bad"), std::string::npos);
    EXPECT_EQ(context.line.find("tool "), std::string::npos);
}

TEST(CmdlineTest, RuntimeErrorContextKeepsEndOfLineCaretVisible) {
    std::string left(70, 'a');
    std::string right(70, 'b');
    const char* argv[] = {"tool", left.c_str(), right.c_str()};
    CmdlineError error{
        .code     = ErrorCode::kUnderflow,
        .info     = subject_info(CmdlineErrorType::kMissingArgument, "input"),
        .location = ValueLocation::argv(3),
    };

    CmdlineContext context = make_cmdline_context(error, 3, argv);

    EXPECT_EQ(context.line.size(), kContextSize);
    EXPECT_LT(context.column, context.line.size());
    EXPECT_NE(context.line.find("..."), std::string::npos);
}

TEST(CmdlineTest, FallbackWarningsShowTheValueTheUserActuallySet) {
    // A repeat-all option splits its environment value on commas, but the
    // warning has to quote the whole variable. A single piece is a line nobody
    // ever set, and it hides where in the real value the trouble is.
    SavedEnv saved("CMDLINE_SPLIT_TAGS");
    setenv("CMDLINE_SPLIT_TAGS", "1,two,3", 1);

    const char* argv[] = {"tool"};

    auto parsed = try_parse_cmdline<R"(
        _Options
          --tag=<int>+  Tags. [env: CMDLINE_SPLIT_TAGS]
    )">(1, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    ASSERT_EQ(parsed->warnings().size(), 1u);

    std::string warning = format_cmdline_warning(
        parsed->warnings()[0], default_syntax_faces(), false);

    EXPECT_NE(warning.find("CMDLINE_SPLIT_TAGS=1,two,3"), std::string::npos)
        << warning;
    EXPECT_EQ(warning.find("CMDLINE_SPLIT_TAGS=two"), std::string::npos)
        << warning;

    // The caret names the offending piece inside the real value. "1," precedes
    // it, so it sits two columns past where the value starts.
    EXPECT_EQ(
        parsed->warnings()[0].location.source_column,
        std::string("CMDLINE_SPLIT_TAGS=").size() + 2);

    // One bad element discards the whole environment value rather than keeping
    // the elements that did parse, so an optional option is left empty.
    EXPECT_TRUE(parsed->opt<"--tag">().empty());

    // With a default in place, the discarded environment value falls back to it
    // rather than to a partial list.
    auto with_default = try_parse_cmdline<R"(
        _Options
          --tag=<int>+  Tags. [env: CMDLINE_SPLIT_TAGS] [default: 9]
    )">(1, argv);

    ASSERT_TRUE(with_default) << cmdline_error_message(with_default.error());
    ASSERT_EQ(with_default->warnings().size(), 1u);
    ASSERT_EQ(with_default->opt<"--tag">().size(), 1u);
    EXPECT_EQ(with_default->opt<"--tag">().front(), 9);
}

TEST(CmdlineTest, TypedValueErrorsAreNotMaskedByMissingPositionals) {
    // A bad option value has to be reported even when a positional is also
    // missing. Choice errors were never masked this way, so converting before
    // the arity check is what makes the two agree.
    constexpr char kSpec[] = R"(
        _Arguments
          <a>  A value.

        _Options
          --num=<int>           A number.
          --mode=[safe|unsafe]  A mode.
    )";

    const char* typed_argv[] = {"tool", "--num", "xyz"};
    auto typed               = try_parse_cmdline<kSpec>(3, typed_argv);
    ASSERT_FALSE(typed);
    EXPECT_EQ(
        cmdline_error_message(typed.error()),
        "'xyz' is not a valid int for --num: invalid int");

    // The choice path already behaved this way and has to keep doing so.
    const char* choice_argv[] = {"tool", "--mode", "bogus"};
    auto choice               = try_parse_cmdline<kSpec>(3, choice_argv);
    ASSERT_FALSE(choice);
    EXPECT_NE(
        cmdline_error_message(choice.error()).find("is not an allowed value"),
        std::string::npos);

    // A bad positional value is still reported ahead of a later missing one,
    // because positionals fill left to right.
    const char* order_argv[] = {"tool", "nope"};
    auto order               = try_parse_cmdline<R"(
        _Arguments
          <first:int>  A number.
          <second>     Another value.
    )">(2, order_argv);
    ASSERT_FALSE(order);
    EXPECT_EQ(
        cmdline_error_message(order.error()),
        "'nope' is not a valid int for first: invalid int");

    // With nothing wrong to report, the missing argument is still named, and
    // it still carries a location so the caret has somewhere to sit.
    const char* missing_argv[] = {"tool"};
    auto missing               = try_parse_cmdline<kSpec>(1, missing_argv);
    ASSERT_FALSE(missing);
    EXPECT_EQ(missing.error().code, ErrorCode::kUnderflow);
    EXPECT_EQ(
        cmdline_error_message(missing.error()),
        "missing positional argument: a");
    EXPECT_TRUE(missing.error().location.has_location);
    EXPECT_EQ(missing.error().location.argument_index, 1u);
}

TEST(CmdlineTest, ChoiceErrorsStopBeforeMissingPositionals) {
    const char* argv[] = {"publish", "project", "--channel", "bad"};

    auto parsed = try_parse_cmdline<R"(
        _Arguments
          <project>
          <asset>+

        _Options
          --channel=[dev|stage|prod]  Release channel.
    )">(4, argv);

    ASSERT_FALSE(parsed);
    EXPECT_EQ(parsed.error().code, ErrorCode::kBadArgument);
    EXPECT_TRUE(parsed.error().location.has_location);
    EXPECT_EQ(parsed.error().location.argument_index, 3);
    EXPECT_NE(
        cmdline_error_message(parsed.error())
            .find(
                "'bad' is not an allowed value for --channel "
                "(valid: dev|stage|prod)"),
        std::string::npos);
}

TEST(CmdlineTest, DashPrefixedArgumentsAreUnknownOptions) {
    const char* argv[] = {"tool", "project", "-asset"};

    auto parsed = try_parse_cmdline<R"(
        _Arguments
          <project>
          <asset>
    )">(3, argv);

    ASSERT_FALSE(parsed);
    EXPECT_EQ(parsed.error().code, ErrorCode::kUnknown);
    EXPECT_TRUE(parsed.error().location.has_location);
    EXPECT_EQ(parsed.error().location.argument_index, 2);
    EXPECT_NE(
        cmdline_error_message(parsed.error()).find("unknown option: -asset"),
        std::string::npos);
}

TEST(CmdlineTest, NegativeNumbersArePositionalArguments) {
    const char* argv[] = {"tool", "-5"};

    auto parsed = try_parse_cmdline<R"(
        _Arguments
          <offset:int>  Signed offset.
    )">(2, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    EXPECT_EQ(parsed->arg<"offset">(), -5);
}

TEST(CmdlineTest, NegativeFractionsArePositionalArguments) {
    const char* argv[] = {"tool", "-0.25", "-.5"};

    auto parsed = try_parse_cmdline<R"(
        _Arguments
          <first:double>   First value.
          <second:double>  Second value.
    )">(3, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    EXPECT_DOUBLE_EQ(parsed->arg<"first">(), -0.25);
    EXPECT_DOUBLE_EQ(parsed->arg<"second">(), -0.5);
}

TEST(CmdlineTest, NegativeNumbersDoNotShadowShortOptions) {
    const char* argv[] = {"tool", "-v", "-5"};

    auto parsed = try_parse_cmdline<R"(
        _Arguments
          <offset:int>  Signed offset.

        _Options
          --verbose/-v+  Increase verbosity.
    )">(3, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    EXPECT_EQ(parsed->opt<"-v">(), 1);
    EXPECT_EQ(parsed->arg<"offset">(), -5);
}

TEST(CmdlineTest, NegativeNumbersAreOptionValuesInEveryForm) {
    constexpr char kValueSpec[] = R"(
        _Arguments
          <rest:int>*  Trailing values.

        _Options
          --offset/-o=<int>  Signed offset. [default: 4]
          --tag=<int>+       Repeatable signed tags.
    )";

    const char* separate_argv[] = {"tool", "--offset", "-5"};
    auto separate = try_parse_cmdline<kValueSpec>(3, separate_argv);
    ASSERT_TRUE(separate) << cmdline_error_message(separate.error());
    EXPECT_EQ(separate->opt<"--offset">(), -5);

    const char* inline_argv[] = {"tool", "-o=-5"};
    auto inline_value         = try_parse_cmdline<kValueSpec>(2, inline_argv);
    ASSERT_TRUE(inline_value) << cmdline_error_message(inline_value.error());
    EXPECT_EQ(inline_value->opt<"--offset">(), -5);

    const char* repeat_argv[] = {"tool", "--tag", "-1", "--tag", "-2"};
    auto repeated             = try_parse_cmdline<kValueSpec>(5, repeat_argv);
    ASSERT_TRUE(repeated) << cmdline_error_message(repeated.error());
    EXPECT_EQ(repeated->opt<"--tag">(), (std::vector<int64_t>{-1, -2}));

    // The first negative feeds the option, the rest fall through to
    // positionals.
    const char* mixed_argv[] = {"tool", "--offset", "-5", "-7", "-9"};
    auto mixed               = try_parse_cmdline<kValueSpec>(5, mixed_argv);
    ASSERT_TRUE(mixed) << cmdline_error_message(mixed.error());
    EXPECT_EQ(mixed->opt<"--offset">(), -5);
    EXPECT_EQ(mixed->arg<"rest">(), (std::vector<int64_t>{-7, -9}));
}

TEST(CmdlineTest, DashDigitRunsStayPositional) {
    // No option name may begin with a digit, so "-55" is unambiguously numeric
    // rather than a repeated "-5" switch when the spec declares one.
    constexpr char kDigitSpec[] = R"(
        _Arguments
          <values:int>*  Values.

        _Options
          --quiet/-q+  Quiet.
    )";

    const char* run_argv[] = {"tool", "-55"};
    auto run               = try_parse_cmdline<kDigitSpec>(2, run_argv);
    ASSERT_TRUE(run) << cmdline_error_message(run.error());
    EXPECT_EQ(run->opt<"-q">(), 0);
    EXPECT_EQ(run->arg<"values">(), (std::vector<int64_t>{-55}));

    // A run of digits and a run whose digits are not all the same take the
    // same path.
    const char* mixed_argv[] = {"tool", "-51", "-55"};
    auto mixed               = try_parse_cmdline<kDigitSpec>(3, mixed_argv);
    ASSERT_TRUE(mixed) << cmdline_error_message(mixed.error());
    EXPECT_EQ(mixed->arg<"values">(), (std::vector<int64_t>{-51, -55}));
}

TEST(CmdlineTest, UndeclaredNegativeNumbersRemainPositional) {
    const char* argv[] = {"tool", "-7", "-8"};

    auto parsed = try_parse_cmdline<R"(
        _Arguments
          <values:int>*  Values.

        _Options
          --level/-l+  Level.
    )">(3, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    EXPECT_EQ(parsed->opt<"-l">(), 0);
    EXPECT_EQ(parsed->arg<"values">(), (std::vector<int64_t>{-7, -8}));
}

TEST(CmdlineTest, NegativeNumbersDoNotTriggerHelpEscapeHatch) {
    const char* argv[] = {"tool", "-5h"};

    auto parsed = try_parse_cmdline<R"(
        _Arguments
          <label>  Any label.
    )">(2, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    EXPECT_FALSE(parsed->opt<"--help">());
    EXPECT_EQ(parsed->arg<"label">(), "-5h");
}

TEST(CmdlineTest, DashLetterTokensRemainOptions) {
    const char* argv[] = {"tool", "-5", "-x"};

    auto parsed = try_parse_cmdline<R"(
        _Arguments
          <offset:int>  Signed offset.
    )">(3, argv);

    ASSERT_FALSE(parsed);
    EXPECT_EQ(parsed.error().code, ErrorCode::kUnknown);
    EXPECT_EQ(cmdline_error_message(parsed.error()), "unknown option: -x");
}

TEST(CmdlineTest, BareDashIsPositionalArgument) {
    const char* argv[] = {"copy", "-", "-"};

    auto parsed = try_parse_cmdline<R"(
        _Arguments
          <input:path>   Input path.
          <output:path>  Output path.
    )">(3, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    EXPECT_EQ(parsed->arg<"input">(), "-");
    EXPECT_EQ(parsed->arg<"output">(), "-");
}

TEST(CmdlineTest, OptionValuesMayStartWithDash) {
    const char* argv[] = {"tool", "--offset", "-1", "--name", "--dry-run"};

    auto parsed = try_parse_cmdline<R"(
        _Options
          --offset=  Offset.
          --name=    Name.
          --dry-run  Validate only.
    )">(5, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    std::optional<std::string> offset = parsed->opt<"--offset">();
    ASSERT_TRUE(offset);
    EXPECT_EQ(*offset, "-1");
    std::optional<std::string> name = parsed->opt<"--name">();
    ASSERT_TRUE(name);
    EXPECT_EQ(*name, "--dry-run");
    EXPECT_FALSE(parsed->opt<"--dry-run">());
}

TEST(CmdlineTest, ShortOptionsAcceptEqualsInlineValues) {
    const char* argv[] = {"tool", "-o=value"};

    auto parsed = try_parse_cmdline<R"(
        _Options
          -o=  Output.
    )">(2, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    std::optional<std::string> output = parsed->opt<"-o">();
    ASSERT_TRUE(output);
    EXPECT_EQ(*output, "value");
    EXPECT_TRUE(parsed->set<"-o">());
}

TEST(CmdlineTest, ShortOptionsRejectAttachedValuesWithoutEquals) {
    const char* argv[] = {"tool", "-ovalue"};

    auto parsed = try_parse_cmdline<R"(
        _Options
          -o=  Output.
    )">(2, argv);

    ASSERT_FALSE(parsed);
    EXPECT_EQ(parsed.error().code, ErrorCode::kUnknown);
    EXPECT_EQ(cmdline_error_message(parsed.error()), "unknown option: -ovalue");
}

TEST(CmdlineTest, UnknownOptionErrorsOmitTheInlineValue) {
    const char* argv[] = {"tool", "--tokn=hunter2"};

    auto parsed = try_parse_cmdline<R"(
        _Options
          --token=  Access token.
    )">(2, argv);

    ASSERT_FALSE(parsed);
    EXPECT_EQ(parsed.error().code, ErrorCode::kUnknown);
    EXPECT_EQ(cmdline_error_message(parsed.error()), "unknown option: --tokn");

    std::string error = format_cmdline_error(
        parsed.error(), 2, argv, default_syntax_faces(), false);
    EXPECT_EQ(error.find("hunter2", error.find("^--")), std::string::npos);
}

TEST(CmdlineTest, RejectsMissingOptionValueAfterOptionToken) {
    const char* argv[] = {"tool", "--name"};

    auto parsed = try_parse_cmdline<R"(
        _Options
          --name=  Name.
    )">(2, argv);

    ASSERT_FALSE(parsed);
    EXPECT_EQ(parsed.error().code, ErrorCode::kIncomplete);
    EXPECT_EQ(cmdline_error_message(parsed.error()), "--name requires a value");
    EXPECT_TRUE(parsed.error().location.has_location);
    EXPECT_EQ(parsed.error().location.argument_index, 1);
}

TEST(CmdlineTest, BareDefaultedValueOptionsUseTheirDefaults) {
    SavedEnv saved("CMDLINE_BARE_OUTPUT");
    setenv("CMDLINE_BARE_OUTPUT", "from-env.log", 1);

    constexpr char kOutputSpec[] = R"(
        _Options
          --output/-o=<file>  Log output. [env: CMDLINE_BARE_OUTPUT] [default: tool.log]
    )";

    const char* long_argv[] = {"tool", "--output"};
    auto long_output        = try_parse_cmdline<kOutputSpec>(2, long_argv);

    ASSERT_TRUE(long_output) << cmdline_error_message(long_output.error());
    EXPECT_EQ(long_output->opt<"--output">(), "tool.log");
    EXPECT_TRUE(long_output->set<"--output">());

    const char* short_argv[] = {"tool", "-o"};
    auto short_output        = try_parse_cmdline<kOutputSpec>(2, short_argv);

    ASSERT_TRUE(short_output) << cmdline_error_message(short_output.error());
    EXPECT_EQ(short_output->opt<"-o">(), "tool.log");
    EXPECT_TRUE(short_output->set<"-o">());
}

TEST(CmdlineTest, BareDefaultedTypedOptionsConvertTheirDefaults) {
    constexpr char kJobsSpec[] = R"(
        _Options
          --jobs=<int>  Parallel jobs. [default: 4]
    )";

    const char* argv[] = {"tool", "--jobs"};
    auto parsed        = try_parse_cmdline<kJobsSpec>(2, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    EXPECT_EQ(parsed->opt<"--jobs">(), 4);
}

TEST(CmdlineTest, BareDefaultedValueOptionsDoNotConsumeFollowingOptions) {
    constexpr char kOutputSpec[] = R"(
        _Options
          --output=<file>  Log output. [default: tool.log]
          --verbose        Log verbosely.
    )";

    const char* argv[] = {"tool", "--output", "--verbose"};
    auto parsed        = try_parse_cmdline<kOutputSpec>(3, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    EXPECT_EQ(parsed->opt<"--output">(), "tool.log");
    EXPECT_TRUE(parsed->opt<"--verbose">());

    const char* unknown_argv[] = {"tool", "--output", "--verbse"};
    auto unknown = try_parse_cmdline<kOutputSpec>(3, unknown_argv);

    ASSERT_FALSE(unknown);
    EXPECT_EQ(unknown.error().code, ErrorCode::kUnknown);
    EXPECT_EQ(
        cmdline_error_message(unknown.error()), "unknown option: --verbse");
}

TEST(CmdlineTest, BareDefaultedValueOptionsLeaveDoubleDashAsTerminator) {
    const char* argv[] = {"tool", "--output", "--", "input.txt"};

    auto parsed = try_parse_cmdline<R"(
        _Arguments
          <input>  Input file.

        _Options
          --output=<file>  Log output. [default: tool.log]
    )">(4, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    EXPECT_EQ(parsed->opt<"--output">(), "tool.log");
    EXPECT_EQ(parsed->arg<"input">(), "input.txt");
}

TEST(CmdlineTest, BareDefaultedValueOptionsLeaveHelpVisible) {
    const char* argv[] = {"tool", "--output", "--help"};

    auto parsed = try_parse_cmdline<R"(
        _Options
          --output=<file>  Log output. [default: tool.log]
    )">(3, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    EXPECT_TRUE(parsed->help_requested());
    EXPECT_TRUE(parsed->opt<"--help">());
}

TEST(CmdlineTest, DefaultedValueOptionsStillAcceptOverrides) {
    constexpr char kOutputSpec[] = R"(
        _Options
          --output=<file>  Log output. [default: tool.log]
    )";

    const char* separate_argv[] = {"tool", "--output", "custom.log"};
    auto separate = try_parse_cmdline<kOutputSpec>(3, separate_argv);

    ASSERT_TRUE(separate) << cmdline_error_message(separate.error());
    EXPECT_EQ(separate->opt<"--output">(), "custom.log");

    const char* inline_argv[] = {"tool", "--output=other.log"};
    auto inlined              = try_parse_cmdline<kOutputSpec>(2, inline_argv);

    ASSERT_TRUE(inlined) << cmdline_error_message(inlined.error());
    EXPECT_EQ(inlined->opt<"--output">(), "other.log");

    const char* dash_argv[] = {"tool", "--output=--verbose"};
    auto dash_value         = try_parse_cmdline<kOutputSpec>(2, dash_argv);

    ASSERT_TRUE(dash_value) << cmdline_error_message(dash_value.error());
    EXPECT_EQ(dash_value->opt<"--output">(), "--verbose");
}

TEST(CmdlineTest, BareDefaultedValueOptionsHonorRepeatPolicies) {
    const char* argv[] = {"tool",    "--first", "initial", "--first",  "--last",
                          "initial", "--last",  "--tag",   "explicit", "--tag"};

    auto parsed = try_parse_cmdline<R"(
        _Options
          --first=<name><  First value. [default: first-default]
          --last=<name>>   Last value. [default: last-default]
          --tag=<name>+    Tags. [default: default-a,default-b]
    )">(10, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    EXPECT_EQ(parsed->opt<"--first">(), "initial");
    EXPECT_EQ(parsed->opt<"--last">(), "last-default");
    EXPECT_EQ(
        parsed->opt<"--tag">(),
        (std::vector<std::string>{"explicit", "default-a", "default-b"}));
}

TEST(CmdlineTest, ValueOptionsConsumeDoubleDashAsValue) {
    const char* argv[] = {"tool", "--marker", "--", "asset"};

    auto parsed = try_parse_cmdline<R"(
        _Arguments
          <asset>  Asset.

        _Options
          --marker=  Marker.
    )">(4, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    std::optional<std::string> marker = parsed->opt<"--marker">();
    ASSERT_TRUE(marker);
    EXPECT_EQ(*marker, "--");
    EXPECT_EQ(parsed->arg<"asset">(), "asset");
}

TEST(CmdlineTest, DoubleDashDisablesSwitchMatching) {
    const char* argv[] = {"tool", "--", "-asset"};

    auto parsed = try_parse_cmdline<R"(
        _Arguments
          <asset>
    )">(3, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    EXPECT_EQ(parsed->arg<"asset">(), "-asset");
}

TEST(CmdlineTest, StarPositionalAcceptsZeroOrMoreValues) {
    const char* empty_argv[] = {"tool"};

    auto empty = try_parse_cmdline<R"(
        _Arguments
          <files>*  Files.
    )">(1, empty_argv);

    ASSERT_TRUE(empty) << cmdline_error_message(empty.error());
    EXPECT_TRUE(empty->arg<"files">().empty());

    const char* value_argv[] = {"tool", "one", "two"};

    auto values = try_parse_cmdline<R"(
        _Arguments
          <files>*  Files.
    )">(3, value_argv);

    ASSERT_TRUE(values) << cmdline_error_message(values.error());
    EXPECT_EQ(values->arg<"files">(), (std::vector<std::string>{"one", "two"}));

    std::string plain = strip_ansi(rendered_usage<R"(
        _Arguments
          <files>*  Files.
    )">("tool"));
    EXPECT_NE(plain.find("<files>*"), std::string::npos);
}

TEST(CmdlineTest, QuestionPositionalAcceptsZeroOrOneValue) {
    const char* empty_argv[] = {"tool"};

    auto empty = try_parse_cmdline<R"(
        _Arguments
          <config>?  Optional config.
    )">(1, empty_argv);

    ASSERT_TRUE(empty) << cmdline_error_message(empty.error());
    const std::optional<std::string>& missing = empty->arg<"config">();
    EXPECT_FALSE(missing);

    const char* value_argv[] = {"tool", "config.toml"};

    auto value = try_parse_cmdline<R"(
        _Arguments
          <config>?  Optional config.
    )">(2, value_argv);

    ASSERT_TRUE(value) << cmdline_error_message(value.error());
    const std::optional<std::string>& config = value->arg<"config">();
    ASSERT_TRUE(config);
    EXPECT_EQ(*config, "config.toml");

    const char* overflow_argv[] = {"tool", "one", "two"};

    auto overflow = try_parse_cmdline<R"(
        _Arguments
          <config>?  Optional config.
    )">(3, overflow_argv);

    ASSERT_FALSE(overflow);
    EXPECT_EQ(overflow.error().code, ErrorCode::kOverflow);

    std::string plain = strip_ansi(rendered_usage<R"(
        _Arguments
          <config>?  Optional config.
    )">("tool"));
    EXPECT_NE(plain.find("<config>?"), std::string::npos);
}

TEST(CmdlineTest, RequiredVariadicPositionalRejectsZeroValues) {
    // A '+' positional means one or more, so no values at all is an error that
    // names the argument, the same as a missing scalar. Only the '*' zero case
    // and missing scalars were covered before.
    const char* argv[] = {"tool"};

    auto parsed = try_parse_cmdline<R"(
        _Arguments
          <files>+  One or more files.
    )">(1, argv);

    ASSERT_FALSE(parsed);
    EXPECT_EQ(parsed.error().code, ErrorCode::kUnderflow);
    EXPECT_EQ(
        cmdline_error_message(parsed.error()),
        "missing positional argument: files");
    EXPECT_TRUE(parsed.error().location.has_location);
}

TEST(CmdlineTest, ToggleableSwitchesUseLastInstance) {
    const char* argv[] = {"sync",         "--token", "secret", "--feature",
                          "--no-feature", "src",     "dst",    "inc"};

    auto parsed = try_parse_cmdline<kSpec>(8, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    EXPECT_FALSE(parsed->opt<"--feature">());
}

TEST(CmdlineTest, SwitchesNamedNoSomethingAreNotNegations) {
    const char* argv[] = {"tool", "--no-color"};

    auto parsed = try_parse_cmdline<R"(
        _Options
          --no-color  Disable color output.
    )">(2, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    EXPECT_TRUE(parsed->opt<"--no-color">());
    EXPECT_TRUE(parsed->set<"--no-color">());
}

TEST(CmdlineTest, ToggleableSwitchNamedNoSomethingNegatesItsOwnSpelling) {
    const char* enabled_argv[]  = {"tool", "--no-color"};
    const char* disabled_argv[] = {"tool", "--no-no-color"};

    constexpr char kToggle[] = R"(
        _Options
          --no-color>  Disable color output.
    )";

    auto enabled = try_parse_cmdline<kToggle>(2, enabled_argv);
    ASSERT_TRUE(enabled) << cmdline_error_message(enabled.error());
    EXPECT_TRUE(enabled->opt<"--no-color">());

    auto disabled = try_parse_cmdline<kToggle>(2, disabled_argv);
    ASSERT_TRUE(disabled) << cmdline_error_message(disabled.error());
    EXPECT_FALSE(disabled->opt<"--no-color">());
}

TEST(CmdlineTest, SetReportsWhetherOptionAppearedOnArgv) {
    const char* disabled_argv[] = {"tool", "--no-feature"};

    auto disabled = try_parse_cmdline<R"(
        _Options
          --feature>  Feature.
          --name=     Name. [default: default-name]
    )">(2, disabled_argv);

    ASSERT_TRUE(disabled) << cmdline_error_message(disabled.error());
    EXPECT_FALSE(disabled->opt<"--feature">());
    EXPECT_TRUE(disabled->set<"--feature">());
    EXPECT_EQ(disabled->opt<"--name">(), "default-name");
    EXPECT_FALSE(disabled->set<"--name">());

    const char* named_argv[] = {"tool", "--name", "custom"};

    auto named = try_parse_cmdline<R"(
        _Options
          --feature>  Feature.
          --name=     Name. [default: default-name]
    )">(3, named_argv);

    ASSERT_TRUE(named) << cmdline_error_message(named.error());
    EXPECT_EQ(named->opt<"--name">(), "custom");
    EXPECT_TRUE(named->set<"--name">());
    EXPECT_FALSE(named->set<"--feature">());
}

TEST(CmdlineTest, FirstAndLastRepeatPoliciesSelectExpectedValue) {
    const char* argv[] = {"sync",    "--cache", "one",     "--cache", "two",
                          "--first", "alpha",   "--first", "beta",    "--token",
                          "secret",  "src",     "dst",     "inc"};

    auto parsed = try_parse_cmdline<kSpec>(14, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    std::optional<std::string> cache = parsed->opt<"--cache">();
    ASSERT_TRUE(cache);
    EXPECT_EQ(*cache, "two");
    std::optional<std::string> first = parsed->opt<"--first">();
    ASSERT_TRUE(first);
    EXPECT_EQ(*first, "alpha");
}

TEST(CmdlineTest, RequiresRequiredOptions) {
    const char* argv[] = {"sync", "src", "dst", "inc"};

    auto parsed = try_parse_cmdline<kSpec>(4, argv);

    ASSERT_FALSE(parsed);
    EXPECT_EQ(parsed.error().code, ErrorCode::kIncomplete);
}

TEST(CmdlineTest, RequiredValueOptionsReportMissingOptionValue) {
    const char* argv[] = {"tool"};

    auto parsed = try_parse_cmdline<R"(
        _Options
          --token=  Access token. [required]
    )">(1, argv);

    ASSERT_FALSE(parsed);
    EXPECT_EQ(parsed.error().code, ErrorCode::kIncomplete);
    EXPECT_EQ(
        cmdline_error_message(parsed.error()), "missing option value: --token");
}

TEST(CmdlineTest, RequiredRepeatAllOptionsMustBeProvided) {
    constexpr char kTagSpec[] = R"(
        _Options
          --tag=<tag>+  Attach tags. [required]
    )";

    const char* missing_argv[] = {"tool"};

    auto missing = try_parse_cmdline<kTagSpec>(1, missing_argv);
    ASSERT_FALSE(missing);
    EXPECT_EQ(missing.error().code, ErrorCode::kIncomplete);
    EXPECT_EQ(
        cmdline_error_message(missing.error()), "missing option value: --tag");

    const char* provided_argv[] = {"tool", "--tag", "one", "--tag", "two"};

    auto provided = try_parse_cmdline<kTagSpec>(5, provided_argv);
    ASSERT_TRUE(provided) << cmdline_error_message(provided.error());
    EXPECT_EQ(
        provided->opt<"--tag">(), (std::vector<std::string>{"one", "two"}));
}

TEST(CmdlineTest, RepeatAllOptionsStayOptionalWithoutRequired) {
    const char* argv[] = {"tool"};

    auto parsed = try_parse_cmdline<R"(
        _Options
          --tag=<tag>+  Attach tags.
    )">(1, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    EXPECT_TRUE(parsed->opt<"--tag">().empty());
}

TEST(CmdlineTest, RequiredRepeatAllOptionsAcceptADefault) {
    const char* argv[] = {"tool"};

    auto parsed = try_parse_cmdline<R"(
        _Options
          --tag=<tag>+  Attach tags. [required] [default: nightly]
    )">(1, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    EXPECT_EQ(parsed->opt<"--tag">(), (std::vector<std::string>{"nightly"}));
}

TEST(CmdlineTest, RejectsRepeatedNonRepeatableOptions) {
    const char* switch_argv[] = {"tool", "--dry-run", "--dry-run"};

    auto repeated_switch = try_parse_cmdline<R"(
        _Options
          --dry-run  Validate only.
    )">(3, switch_argv);

    ASSERT_FALSE(repeated_switch);
    EXPECT_EQ(repeated_switch.error().code, ErrorCode::kAlreadySet);
    EXPECT_EQ(
        cmdline_error_message(repeated_switch.error()),
        "--dry-run was specified more than once");
    EXPECT_TRUE(repeated_switch.error().location.has_location);
    EXPECT_EQ(repeated_switch.error().location.argument_index, 2);

    const char* value_argv[] = {"tool", "--name", "one", "--name", "two"};

    auto repeated_value = try_parse_cmdline<R"(
        _Options
          --name=  Name.
    )">(5, value_argv);

    ASSERT_FALSE(repeated_value);
    EXPECT_EQ(repeated_value.error().code, ErrorCode::kAlreadySet);
    EXPECT_EQ(
        cmdline_error_message(repeated_value.error()),
        "--name was specified more than once");
    EXPECT_TRUE(repeated_value.error().location.has_location);
    EXPECT_EQ(repeated_value.error().location.argument_index, 4);

    const char* bare_argv[] = {"tool", "--name", "one", "--name"};

    auto repeated_bare = try_parse_cmdline<R"(
        _Options
          --name=  Name. [default: anonymous]
    )">(4, bare_argv);

    ASSERT_FALSE(repeated_bare);
    EXPECT_EQ(repeated_bare.error().code, ErrorCode::kAlreadySet);
    EXPECT_TRUE(repeated_bare.error().location.has_location);
    EXPECT_EQ(repeated_bare.error().location.argument_index, 3);
}

TEST(CmdlineTest, TryParseCmdlineTreatsHelpAsEscapeHatch) {
    const char* long_argv[] = {
        "sync", "--bad", "--format", "xml", "--help",
    };

    auto long_help = try_parse_cmdline<kSpec>(5, long_argv);

    ASSERT_TRUE(long_help) << cmdline_error_message(long_help.error());
    EXPECT_TRUE(long_help->opt<"--help">());
    EXPECT_TRUE(long_help->opt<"-h">());

    const char* short_argv[] = {
        "sync", "--bad", "--format", "xml", "-h",
    };

    auto short_help = try_parse_cmdline<kSpec>(5, short_argv);

    ASSERT_TRUE(short_help) << cmdline_error_message(short_help.error());
    EXPECT_TRUE(short_help->opt<"--help">());
    EXPECT_TRUE(short_help->opt<"-h">());

    const char* grouped_argv[] = {
        "sync", "--bad", "--format", "xml", "-vh",
    };

    auto grouped_help = try_parse_cmdline<kSpec>(5, grouped_argv);

    ASSERT_TRUE(grouped_help) << cmdline_error_message(grouped_help.error());
    EXPECT_TRUE(grouped_help->opt<"--help">());
    EXPECT_TRUE(grouped_help->set<"--help">());
}

TEST(CmdlineTest, CustomHelpLineKeepsHelpEscapeHatch) {
    const char* long_argv[] = {"tool", "--help"};

    auto long_help = try_parse_cmdline<R"(
        _Options
          --help  Show custom help.
    )">(2, long_argv);

    ASSERT_TRUE(long_help) << cmdline_error_message(long_help.error());
    EXPECT_TRUE(long_help->opt<"--help">());
    EXPECT_TRUE(long_help->opt<"-h">());

    const char* short_argv[] = {"tool", "-h"};

    auto short_help = try_parse_cmdline<R"(
        _Options
          --help  Show custom help.
    )">(2, short_argv);

    ASSERT_TRUE(short_help) << cmdline_error_message(short_help.error());
    EXPECT_TRUE(short_help->opt<"--help">());
    EXPECT_TRUE(short_help->opt<"-h">());

    auto short_only_help = try_parse_cmdline<R"(
        _Options
          -h  Show custom help.
    )">(2, short_argv);

    ASSERT_TRUE(short_only_help)
        << cmdline_error_message(short_only_help.error());
    EXPECT_TRUE(short_only_help->opt<"--help">());
    EXPECT_TRUE(short_only_help->opt<"-h">());
}

TEST(CmdlineTest, DoubleDashStopsHelpEscapeHatch) {
    const char* argv[] = {"tool", "--", "--help"};

    auto parsed = try_parse_cmdline<R"(
        _Arguments
          <input>  Input.
    )">(3, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    EXPECT_FALSE(parsed->opt<"--help">());
    EXPECT_FALSE(parsed->opt<"-h">());
    EXPECT_EQ(parsed->arg<"input">(), "--help");
}

TEST(CmdlineTest, HelpEscapeHatchSkipsOptionValues) {
    constexpr char kValueSpec[] = R"(
        _Options
          --message/-m=  Message to send.
    )";

    const char* short_block_argv[] = {"tool", "--message", "-hello"};

    auto short_block = try_parse_cmdline<kValueSpec>(3, short_block_argv);
    ASSERT_TRUE(short_block) << cmdline_error_message(short_block.error());
    EXPECT_FALSE(short_block->opt<"--help">());
    EXPECT_EQ(short_block->opt<"--message">(), "-hello");

    const char* long_argv[] = {"tool", "--message", "--help"};

    auto long_value = try_parse_cmdline<kValueSpec>(3, long_argv);
    ASSERT_TRUE(long_value) << cmdline_error_message(long_value.error());
    EXPECT_FALSE(long_value->opt<"--help">());
    EXPECT_EQ(long_value->opt<"--message">(), "--help");

    const char* short_form_argv[] = {"tool", "-m", "-h"};

    auto short_form = try_parse_cmdline<kValueSpec>(3, short_form_argv);
    ASSERT_TRUE(short_form) << cmdline_error_message(short_form.error());
    EXPECT_FALSE(short_form->opt<"--help">());
    EXPECT_EQ(short_form->opt<"--message">(), "-h");
}

TEST(CmdlineTest, HelpEscapeHatchRejectsBlocksWithUndeclaredLetters) {
    constexpr char kBlockSpec[] = R"(
        _Options
          --alpha/-a     Alpha.
          --message/-m=  Message.
    )";

    // A block only asks for help when every other letter names a declared
    // valueless switch. Without that check a typo containing 'h' turns a hard
    // error into a success a calling script cannot detect.
    for (const char* token : {"-Zh", "-hz", "-mh"}) {
        std::string spelling = token;
        const char* argv[]   = {"tool", spelling.c_str()};

        // Reaching an error at all is the point: a block with an undeclared
        // letter must not be read as a help request.
        auto parsed = try_parse_cmdline<kBlockSpec>(2, argv);
        ASSERT_FALSE(parsed) << token;
        EXPECT_EQ(
            cmdline_error_message(parsed.error()),
            "unknown option: " + spelling);
    }

    // A block made only of declared switches plus the help letter still works.
    const char* valid_argv[] = {"tool", "-ah"};
    auto valid               = try_parse_cmdline<kBlockSpec>(2, valid_argv);
    ASSERT_TRUE(valid) << cmdline_error_message(valid.error());
    EXPECT_TRUE(valid->help_requested());
}

TEST(CmdlineTest, DashDigitTokensNeverReachTheOptionTable) {
    // These are positional because no option can be spelled this way, not
    // because anything inspects their digits. So the help pre-scan and the
    // switch-block rule both have to leave them alone.
    constexpr char kSpec[] = R"(
        _Arguments
          <values>*  Values.

        _Options
          --alpha/-a  Alpha.
    )";

    for (const char* token : {"-5abc", "-0day", "-5=hello", "-5h", "-5a"}) {
        std::string spelling = token;
        const char* argv[]   = {"tool", spelling.c_str()};

        auto parsed = try_parse_cmdline<kSpec>(2, argv);
        ASSERT_TRUE(parsed)
            << token << ": " << cmdline_error_message(parsed.error());
        EXPECT_FALSE(parsed->help_requested()) << token;
        EXPECT_EQ(parsed->opt<"-a">(), false) << token;
        EXPECT_EQ(parsed->arg<"values">(), (std::vector<std::string>{spelling}))
            << token;
    }
}

TEST(CmdlineTest, HelpEscapeHatchStillWinsAfterAnOptionValue) {
    const char* argv[] = {"tool", "--message", "-hello", "--help"};

    auto parsed = try_parse_cmdline<R"(
        _Options
          --message=  Message to send.
    )">(4, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    EXPECT_TRUE(parsed->opt<"--help">());
}

TEST(CmdlineTest, HelpSwitchRejectsInlineValues) {
    const char* long_argv[] = {"sync", "--help=true"};

    auto long_help = try_parse_cmdline<kSpec>(2, long_argv);

    ASSERT_FALSE(long_help);
    EXPECT_EQ(long_help.error().code, ErrorCode::kBadArgument);
    EXPECT_EQ(
        cmdline_error_message(long_help.error()),
        "--help does not take a value");

    const char* short_argv[] = {"sync", "-h=true"};

    auto short_help = try_parse_cmdline<kSpec>(2, short_argv);

    ASSERT_FALSE(short_help);
    EXPECT_EQ(short_help.error().code, ErrorCode::kBadArgument);
    EXPECT_EQ(
        cmdline_error_message(short_help.error()), "-h does not take a value");

    const char* grouped_argv[] = {"sync", "-vh=true"};

    auto grouped_help = try_parse_cmdline<kSpec>(2, grouped_argv);

    ASSERT_FALSE(grouped_help);
    EXPECT_EQ(grouped_help.error().code, ErrorCode::kUnknown);
    EXPECT_EQ(
        cmdline_error_message(grouped_help.error()), "unknown option: -vh");
}

TEST(CmdlineTest, ParseCmdlinePrintsHelpAndExits) {
    const char* long_argv[] = {"sync", "--help"};

    EXPECT_EXIT(
        { (void)parse_cmdline<kSpec>(2, long_argv); },
        ::testing::ExitedWithCode(EXIT_SUCCESS), "");

    const char* short_argv[] = {"sync", "-h"};

    EXPECT_EXIT(
        { (void)parse_cmdline<kSpec>(2, short_argv); },
        ::testing::ExitedWithCode(EXIT_SUCCESS), "");

    const char* bad_argv[] = {"sync", "--bad", "--format", "xml", "--help"};

    EXPECT_EXIT(
        { (void)parse_cmdline<kSpec>(5, bad_argv); },
        ::testing::ExitedWithCode(EXIT_SUCCESS), "");
}

TEST(CmdlineTest, ParseCmdlinePrintsErrorsAndExits) {
    const char* argv[] = {"sync", "src"};

    EXPECT_EXIT(
        {
            (void)parse_cmdline<R"(
                _Arguments
                  <source>  Source path.
                  <dest>    Destination path.
            )">(2, argv);
        },
        ::testing::ExitedWithCode(EXIT_FAILURE),
        "missing positional argument: dest");
}

TEST(CmdlineTest, ParseCmdlineUsesOneExitCodeForEveryError) {
    const char* choice_argv[] = {"tool", "--format", "xml"};

    EXPECT_EXIT(
        {
            (void)parse_cmdline<R"(
                _Options
                  --format=[json|yaml]  Output format.
            )">(3, choice_argv);
        },
        ::testing::ExitedWithCode(EXIT_FAILURE), "is not an allowed value");

    const char* unknown_argv[] = {"tool", "--bogus"};

    EXPECT_EXIT(
        {
            (void)parse_cmdline<R"(
                _Options
                  --format=[json|yaml]  Output format.
            )">(2, unknown_argv);
        },
        ::testing::ExitedWithCode(EXIT_FAILURE), "unknown option");

    const char* repeated_argv[] = {"tool", "--dry-run", "--dry-run"};

    EXPECT_EXIT(
        {
            (void)parse_cmdline<R"(
                _Options
                  --dry-run  Validate only.
            )">(3, repeated_argv);
        },
        ::testing::ExitedWithCode(EXIT_FAILURE), "specified more than once");
}

TEST(CmdlineTest, HidesHiddenOptionsFromHelp) {
    std::string help = strip_ansi(rendered_usage<kSpec>("sync"));
    EXPECT_EQ(help.find("--quiet"), std::string::npos);
    EXPECT_NE(help.find("--dry-run"), std::string::npos);
}

TEST(CmdlineTest, CommentExampleFacadeCompilesAndQueriesValues) {
    const char* argv[] = {"sync", "--dry-run", "input", "output", "one",
                          "two",  "--tag",     "alpha", "--tag",  "beta"};

    auto parsed = try_parse_cmdline<R"(
        _Arguments
          <input>   Source directory to scan
          <output>  Remote target path
          <paths>+  File or directory paths to transfer

        _Options
          --tag/-t=<name>+  Attach one or more tags
          --dry-run        Validate without writing remote changes
    )">(10, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    EXPECT_EQ(parsed->arg<"input">(), "input");
    EXPECT_EQ(parsed->arg<"output">(), "output");
    EXPECT_EQ(parsed->arg<"paths">(), (std::vector<std::string>{"one", "two"}));
    EXPECT_EQ(
        parsed->opt<"--tag">(), (std::vector<std::string>{"alpha", "beta"}));
    EXPECT_TRUE(parsed->opt<"--dry-run">());
}

TEST(CmdlineTest, PositionalTypesComeOnlyFromAnExplicitType) {
    // A name never contributes a type, so <int> is a string named int and only
    // <n:int> asks for the integer. Options read the same way, where --int=
    // takes a string.
    const char* argv[] = {"tool", "-42", "7", "plain"};

    auto parsed = try_parse_cmdline<R"(
        _Arguments
          <int>     A name that happens to match a type.
          <n:int>   Explicitly typed.
          <string>  A name that matches the default type.

        _Options
          --int=    An option value stays a string.
    )">(4, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());

    static_assert(
        std::is_same_v<
            std::remove_cvref_t<decltype(parsed->arg<"int">())>, std::string>);
    static_assert(std::is_same_v<
                  std::remove_cvref_t<decltype(parsed->arg<"n">())>, int64_t>);
    static_assert(std::is_same_v<
                  std::remove_cvref_t<decltype(parsed->arg<"string">())>,
                  std::string>);
    static_assert(std::is_same_v<
                  std::remove_cvref_t<decltype(*parsed->opt<"--int">())>,
                  std::string>);

    EXPECT_EQ(parsed->arg<"int">(), "-42");
    EXPECT_EQ(parsed->arg<"n">(), 7);
    EXPECT_EQ(parsed->arg<"string">(), "plain");

    // A placeholder carries a face under its own name even when its type is a
    // string.
    const auto face_of = [&](std::string_view name) {
        for (const auto& arg : parsed->args()) {
            if (arg.name() == name) {
                return std::string(arg.face_name);
            }
        }
        return std::string("<missing>");
    };

    EXPECT_EQ(face_of("int"), "int");
    EXPECT_EQ(face_of("n"), "int");
    EXPECT_EQ(face_of("string"), "string");
}

TEST(CmdlineTest, ValueTypesNeedNoDefaultConstructor) {
    // Values are stored as one optional per tuple rather than one per element,
    // so nothing along the way has to construct a value out of nothing.
    constexpr char kStrictSpec[] = R"(
        _Arguments
          <listen:strict-port>   A port.

        _Options
          --peer=<strict-port>   Another port.
          --extra=<strict-port>+ Ports kept in a vector.
    )";

    const char* argv[] = {
        "tool", "80", "--peer=443", "--extra=80", "--extra=443"};

    auto parsed =
        try_parse_cmdline<kStrictSpec, TypeList<StrictPortType>>(5, argv);
    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());

    EXPECT_EQ(parsed->arg<"listen">().value, 80);
    ASSERT_TRUE(parsed->opt<"--peer">().has_value());
    EXPECT_EQ(parsed->opt<"--peer">()->value, 443);
    ASSERT_EQ(parsed->opt<"--extra">().size(), 2u);
    EXPECT_EQ(parsed->opt<"--extra">()[1].value, 443);

    // A rejected value still reports through the same path.
    const char* bad_argv[] = {"tool", "22"};
    auto rejected =
        try_parse_cmdline<kStrictSpec, TypeList<StrictPortType>>(2, bad_argv);
    ASSERT_FALSE(rejected);
    EXPECT_EQ(
        cmdline_error_message(rejected.error()),
        "'22' is not a valid strict-port for listen: not a known port");

    // Help skips conversion entirely, which such a type must also survive.
    const char* help_argv[] = {"tool", "--help"};
    auto helped =
        try_parse_cmdline<kStrictSpec, TypeList<StrictPortType>>(2, help_argv);
    ASSERT_TRUE(helped) << cmdline_error_message(helped.error());
    EXPECT_TRUE(helped->help_requested());
}

TEST(CmdlineTest, RegisteredTypeNamesDoNotLeakIntoPositionalNames) {
    // A user-registered type is reached the same way a built-in one is, so
    // naming an argument after it must not type the argument either.
    const char* argv[] = {"tool", "not-a-port", "8080", "9090"};

    auto parsed = try_parse_cmdline<
        R"(
        _Arguments
          <port>          A name that matches a registered type.
          <listen:port>   Explicitly typed.
          <spare:port>?   Optional and explicitly typed.
    )",
        TypeList<PortType>>(4, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());

    static_assert(
        std::is_same_v<
            std::remove_cvref_t<decltype(parsed->arg<"port">())>, std::string>);
    static_assert(std::is_same_v<
                  std::remove_cvref_t<decltype(parsed->arg<"listen">())>, int>);
    static_assert(std::is_same_v<
                  std::remove_cvref_t<decltype(parsed->arg<"spare">())>,
                  std::optional<int>>);

    EXPECT_EQ(parsed->arg<"port">(), "not-a-port");
    EXPECT_EQ(parsed->arg<"listen">(), 8080);
    ASSERT_TRUE(parsed->arg<"spare">().has_value());
    EXPECT_EQ(*parsed->arg<"spare">(), 9090);
}

TEST(CmdlineTest, UsageStylesAPlaceholderUnderItsFaceName) {
    // Faces show up only in colored output, which every other usage assertion
    // strips, so this one forces color on.
    const char* argv[] = {"tool", "in.txt", "out.txt", "7"};

    auto parsed = try_parse_cmdline<R"(
        _Arguments
          <input>       Untyped, styled by its own name.
          <output>      Untyped, styled by its own name.
          <count:int>   Typed, styled by its type.
    )">(4, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());

    const std::string colored = usage_string(
        "tool", {}, parsed->args(), parsed->opts(), parsed->faces(), true);
    const std::string plain = usage_string(
        "tool", {}, parsed->args(), parsed->opts(), parsed->faces(), false);

    // The two semantic faces are distinct colors, and neither is the default
    // face, so a placeholder losing its face would drop the escape entirely.
    const auto under_face = [&](std::string_view face, std::string_view text) {
        return styled(find_face(parsed->faces(), face), text, true);
    };

    EXPECT_NE(colored.find(under_face("input", "input")), std::string::npos);
    EXPECT_NE(colored.find(under_face("output", "output")), std::string::npos);
    EXPECT_NE(colored.find(under_face("int", "count")), std::string::npos);
    EXPECT_EQ(strip_ansi(colored), plain);
}

TEST(CmdlineTest, UsageStylesChoiceValuesUnderTheStringFace) {
    // Choice values are strings, so they take the same face as any string value
    // placeholder. Overriding that face has to reach them, which it cannot if a
    // choice value carries no face name of its own.
    const char* argv[] = {"tool", "--fmt=json"};

    const std::array<UsageFace, 1> faces = {
        UsageFace{kDefaultTypeName, fmt::fg(fmt::rgb(1, 2, 3))}
    };

    auto parsed = try_parse_cmdline<R"(
        _Options
          --fmt=[json|yaml]  Output format.
    )">(2, argv, faces);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());

    const std::vector<SpecLine> lines = {SpecLine::make_option(0)};
    const std::string colored         = usage_string(
        "tool", lines, parsed->args(), parsed->opts(), parsed->faces(), true);

    const auto under_face = [&](std::string_view text) {
        return styled(find_face(parsed->faces(), kDefaultTypeName), text, true);
    };

    EXPECT_NE(colored.find(under_face("json")), std::string::npos) << colored;
    EXPECT_NE(colored.find(under_face("yaml")), std::string::npos) << colored;
}

TEST(CmdlineTest, UnknownTypeNamesFallbackToStrings) {
    const char* argv[] = {
        "copy", "--output", "out/file.txt", "--dry-run", "in/file.txt"};

    auto parsed = try_parse_cmdline<R"(
        _Arguments
          <input:path>  Input path.

        _Options
          --output=<path>  Output path.
          --dry-run        Validate only.
    )">(5, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    EXPECT_EQ(parsed->arg<"input">(), "in/file.txt");
    std::optional<std::string> output = parsed->opt<"--output">();
    ASSERT_TRUE(output);
    EXPECT_EQ(*output, "out/file.txt");
    EXPECT_TRUE(parsed->opt<"--dry-run">());
}

TEST(CmdlineTest, CmdLineParsesScalarVectorAndCountValues) {
    const char* argv[] = {"sync",   "--tag", "one", "--tag", "two",  "--token",
                          "secret", "-vv",   "src", "dst",   "inc1", "inc2"};

    auto parsed = try_parse_cmdline<R"(
        _Arguments
          <source:path>       Source path.
          <destination:path>  Destination path.
          <include:path>+     Extra include paths.

        _Options
          --tag/-t=<name>+    Repeatable tags.
          --token=            Access token.
          --verbose/-v+       Increase verbosity.
    )">(12, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    EXPECT_EQ(parsed->arg<"source">(), "src");
    EXPECT_EQ(parsed->arg<"destination">(), "dst");
    EXPECT_EQ(
        parsed->arg<"include">(), (std::vector<std::string>{"inc1", "inc2"}));
    EXPECT_EQ(parsed->opt<"--tag">(), (std::vector<std::string>{"one", "two"}));
    std::optional<std::string> token = parsed->opt<"--token">();
    ASSERT_TRUE(token);
    EXPECT_EQ(*token, "secret");
    EXPECT_EQ(parsed->opt<"-v">(), 2);
}

TEST(CmdlineTest, OptionalTypedValuesReturnOptional) {
    constexpr char kOptionalSpec[] = R"(
        _Options
          --port=<port>  Optional port.
    )";

    const char* empty_argv[] = {"tool"};
    auto empty =
        try_parse_cmdline<kOptionalSpec, TypeList<PortType>>(1, empty_argv);

    ASSERT_TRUE(empty) << cmdline_error_message(empty.error());
    std::optional<int> missing = empty->opt<"--port">();
    EXPECT_FALSE(missing);

    const char* value_argv[] = {"tool", "--port", "443"};
    auto value =
        try_parse_cmdline<kOptionalSpec, TypeList<PortType>>(3, value_argv);

    ASSERT_TRUE(value) << cmdline_error_message(value.error());
    std::optional<int> port = value->opt<"--port">();
    ASSERT_TRUE(port);
    EXPECT_EQ(*port, 443);
}

TEST(CmdlineTest, EnvOnlyTypedValuesReturnOptional) {
    constexpr char kOptionalSpec[] = R"(
        _Options
          --port=<port>  Optional port. [env: CMDLINE_OPTIONAL_PORT]
    )";

    SavedEnv saved("CMDLINE_OPTIONAL_PORT");
    unsetenv("CMDLINE_OPTIONAL_PORT");

    const char* empty_argv[] = {"tool"};
    auto empty =
        try_parse_cmdline<kOptionalSpec, TypeList<PortType>>(1, empty_argv);

    ASSERT_TRUE(empty) << cmdline_error_message(empty.error());
    std::optional<int> missing = empty->opt<"--port">();
    EXPECT_FALSE(missing);

    setenv("CMDLINE_OPTIONAL_PORT", "443", 1);
    auto value =
        try_parse_cmdline<kOptionalSpec, TypeList<PortType>>(1, empty_argv);

    ASSERT_TRUE(value) << cmdline_error_message(value.error());
    std::optional<int> port = value->opt<"--port">();
    ASSERT_TRUE(port);
    EXPECT_EQ(*port, 443);
}

TEST(CmdlineTest, DefaultedTypedValuesReturnValue) {
    const char* argv[] = {"tool"};

    auto parsed = try_parse_cmdline<
        R"(
        _Options
          --port=<port>  Defaulted port. [default: 443]
    )",
        TypeList<PortType>>(1, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    int port = parsed->opt<"--port">();
    EXPECT_EQ(port, 443);
}

TEST(CmdlineTest, QuotedStringDefaultsCanContainWhitespace) {
    const char* argv[] = {"tool"};

    auto parsed = try_parse_cmdline<R"(
        _Options
          --name=  Name. [default: "two words"]
    )">(1, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    EXPECT_EQ(parsed->opt<"--name">(), "two words");
}

TEST(CmdlineTest, QuotedStringDefaultsCanEscapeQuotes) {
    const char* argv[] = {"tool"};

    auto parsed = try_parse_cmdline<R"(
        _Options
          --name=  Name. [default: "say \"hello\""]
    )">(1, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    EXPECT_EQ(parsed->opt<"--name">(), R"(say "hello")");
}

TEST(CmdlineTest, QuotedStringDefaultsCanEscapeBackslashes) {
    const char* argv[] = {"tool"};

    auto parsed = try_parse_cmdline<R"(
        _Options
          --path=  Path. [default: "C:\\Temp"]
    )">(1, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    EXPECT_EQ(parsed->opt<"--path">(), R"(C:\Temp)");
}

TEST(CmdlineTest, QuotedDefaultsUnescapeBeforeCompileTimeValidation) {
    const char* argv[] = {"tool"};

    auto parsed = try_parse_cmdline<
        R"(
        _Options
          --name=<quote-default>  Name. [default: "say \"hello\""]
    )",
        TypeList<QuoteDefaultType>>(1, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    EXPECT_TRUE(parsed->opt<"--name">());
}

TEST(CmdlineTest, LaterTypeListsOverrideEarlierTypes) {
    const char* argv[] = {"tool", "--name", "option", "arg"};

    using EarlierTypes = TypeList<FirstWidgetType>;
    using LaterTypes   = TypeList<LastWidgetType>;

    std::string help = strip_ansi(
        rendered_usage<kOverrideSpec, EarlierTypes, LaterTypes>("tool"));
    EXPECT_NE(help.find("<input>"), std::string::npos);
    EXPECT_NE(help.find("<widget>"), std::string::npos);
    EXPECT_EQ(help.find("<last-widget:widget>"), std::string::npos);

    auto parsed =
        try_parse_cmdline<kOverrideSpec, EarlierTypes, LaterTypes>(4, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    EXPECT_EQ(parsed->arg<"input">(), "arg");
    std::optional<std::string> name = parsed->opt<"--name">();
    ASSERT_TRUE(name);
    EXPECT_EQ(*name, "last-widget:option");
}

TEST(CmdlineTest, CustomTypesOverrideBuiltInTypes) {
    const char* argv[] = {"tool", "--name", "input.txt"};

    auto parsed = try_parse_cmdline<
        R"(
        _Options
          --name=  Name.
    )",
        TypeList<OverrideStringType>>(3, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    std::optional<std::string> name = parsed->opt<"--name">();
    ASSERT_TRUE(name);
    EXPECT_EQ(*name, "custom-string:input.txt");
}

TEST(CmdlineTest, LaterTypesInSameListOverrideEarlierTypes) {
    const char* argv[] = {"tool", "--name", "option", "arg"};

    using Types = TypeList<FirstWidgetType, LastWidgetType>;

    std::string help = strip_ansi(rendered_usage<kOverrideSpec, Types>("tool"));
    EXPECT_NE(help.find("<widget>"), std::string::npos);
    EXPECT_EQ(help.find("<last-widget:widget>"), std::string::npos);

    auto parsed = try_parse_cmdline<kOverrideSpec, Types>(4, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    std::optional<std::string> name = parsed->opt<"--name">();
    ASSERT_TRUE(name);
    EXPECT_EQ(*name, "last-widget:option");
}

TEST(CmdlineTest, PartiallyConstexprTypesDeferDefaultCheckingToRuntime) {
    // Compile-time default validation asks whether the scan as a whole is
    // constexpr-callable, not whether each value is. Asking per value and then
    // calling parse directly turns a legal user type into a hard compile error
    // naming an unrelated function, because SpecType only requires parse to
    // work in a constant expression for the values it is given.
    //
    // Reaching this test at all is most of the point: it has to compile.
    const char* argv[] = {"tool"};

    auto parsed = try_parse_cmdline<
        R"(
        _Options
          --num=<partial>+  Numbers. [default: 1,bad]
    )",
        TypeList<PartiallyConstexprType>>(1, argv);

    ASSERT_FALSE(parsed);
    EXPECT_EQ(
        cmdline_error_message(parsed.error()),
        "'bad' is not a valid partial for default for --num: bad 7");

    // A default the type does accept still works.
    auto good = try_parse_cmdline<
        R"(
        _Options
          --num=<partial>+  Numbers. [default: 1,1]
    )",
        TypeList<PartiallyConstexprType>>(1, argv);

    ASSERT_TRUE(good) << cmdline_error_message(good.error());
    EXPECT_EQ(good->opt<"--num">(), (std::vector<int>{1, 1}));
}

// Builds a spec of `kCount` prose lines by doubling a one-line block.
template <FixedString kBlock, size_t kCount>
consteval auto repeated_lines() {
    if constexpr (kCount == 1) {
        return kBlock;
    } else {
        constexpr auto half = repeated_lines<kBlock, kCount / 2>();
        constexpr auto both = join_specs<half, half>();
        if constexpr (kCount % 2 == 0) {
            return both;
        } else {
            return join_specs<both, kBlock>();
        }
    }
}

TEST(CmdlineTest, LongSpecsCompileAndParse) {
    // Expanding one term per line capped a spec at what clang accepts in a fold
    // expression, which is 256. Prose is most of a long spec, so 300 lines of
    // it is the case to hold: only the declarations below need a term each.
    //
    // The count cannot go much higher here. join_specs doubles the text to
    // build it, so the spec costs more to assemble than to parse, and that
    // assembly is what the budget runs out on rather than anything being
    // measured.
    constexpr auto kLongSpec = join_specs<
        repeated_lines<"      A note about what this tool does.\n", 300>(),
        R"(
        _Arguments
          <input>  A value.

        _Options
          --tag=<int>+  Tags.
    )">();

    const char* argv[] = {"tool", "in.txt", "--tag=7"};

    auto parsed = try_parse_cmdline<kLongSpec>(3, argv);
    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    EXPECT_EQ(parsed->arg<"input">(), "in.txt");
    ASSERT_EQ(parsed->opt<"--tag">().size(), 1u);
    EXPECT_EQ(parsed->opt<"--tag">().front(), 7);

    // The prose survives into usage output, all 300 lines of it.
    const std::string help = strip_ansi(rendered_usage<kLongSpec>("tool"));
    size_t notes           = 0;
    for (size_t at = help.find("A note about"); at != std::string::npos;
         at        = help.find("A note about", at + 1)) {
        ++notes;
    }
    EXPECT_EQ(notes, 300u);
}

TEST(CmdlineTest, LongDefaultListsCompileAndParse) {
    // Sizing the split list from the worst case of every byte being a comma is
    // quadratic, and checking each value through a fold expands one term per
    // value, which clang refuses past 256. 300 values is the smallest round
    // number past that limit.
    const char* argv[] = {"tool"};

    auto parsed = try_parse_cmdline<R"(
        _Options
          --num=<int>+  Numbers. [default: 1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1,1]
    )">(1, argv);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    EXPECT_EQ(parsed->opt<"--num">().size(), 300u);
    EXPECT_EQ(parsed->opt<"--num">().front(), 1);
}

TEST(CmdlineTest, SwitchCountsStopAtTheCap) {
    // One argv token drives the count by its own length, so the counter is
    // bounded by input rather than by anything in the spec.
    constexpr char kCountSpec[] = R"(
        _Options
          --verbose/-v+  Verbosity.
    )";

    std::string ordinary  = "-" + std::string(5000, 'v');
    const char* small_v[] = {"tool", ordinary.c_str()};

    auto counted = try_parse_cmdline<kCountSpec>(2, small_v);
    ASSERT_TRUE(counted) << cmdline_error_message(counted.error());
    EXPECT_EQ(counted->opt<"-v">(), 5000);

    std::string huge      = "-" + std::string(kMaxOccurrences + 10, 'v');
    const char* large_v[] = {"tool", huge.c_str()};

    auto capped = try_parse_cmdline<kCountSpec>(2, large_v);
    ASSERT_TRUE(capped) << cmdline_error_message(capped.error());
    EXPECT_EQ(capped->opt<"-v">(), kMaxOccurrences);
}

TEST(CmdlineTest, ParsedResultsAreSelfContainedWhenCopied) {
    // No public accessor reads the argv cursor once parsing is done, so a
    // cursor pointing back into the object it came from is not observable from
    // outside. The guarantee comes from the cursor being a plain index. This
    // only pins that a copy outlives its original, which is the part a future
    // change could break.
    constexpr char kCopySpec[] = R"(
        _Arguments
          <input>  Input.

        _Options
          --tag=<name>+  Tags.
    )";

    const char* argv[] = {"tool", "--tag", "one", "value"};

    std::unique_ptr<Cmdline<kCopySpec>> copy;
    {
        auto source = try_parse_cmdline<kCopySpec>(4, argv);
        ASSERT_TRUE(source) << cmdline_error_message(source.error());
        copy = std::make_unique<Cmdline<kCopySpec>>(*source);
    }

    EXPECT_EQ(copy->arg<"input">(), "value");
    EXPECT_EQ(copy->opt<"--tag">(), (std::vector<std::string>{"one"}));
    EXPECT_TRUE(copy->set<"--tag">());
    EXPECT_FALSE(capture_usage(*copy).empty());
}

TEST(CmdlineTest, RuntimeFacesStyleWithoutChangingParsedType) {
    const char* argv[] = {"tool", "--name", "option", "arg"};

    using Types                    = TypeList<LastWidgetType>;
    std::array<UsageFace, 1> faces = {
        UsageFace{"widget", fmt::fg(fmt::rgb(1, 2, 3))}
    };

    auto spec = runtime_cmdline<kOverrideSpec, Types>(faces);
    std::string help =
        strip_ansi(rendered_usage<kOverrideSpec, Types>("tool", faces));
    EXPECT_NE(help.find("<widget>"), std::string::npos);
    EXPECT_EQ(
        styled(find_face(spec.faces(), "widget"), "x", true),
        styled(fmt::fg(fmt::rgb(1, 2, 3)), "x", true));

    auto parsed = try_parse_cmdline<kOverrideSpec, Types>(4, argv, faces);

    ASSERT_TRUE(parsed) << cmdline_error_message(parsed.error());
    std::optional<std::string> name = parsed->opt<"--name">();
    ASSERT_TRUE(name);
    EXPECT_EQ(*name, "last-widget:option");
}

TEST(CmdlineTest, RuntimeFacesOverrideBuiltInFaces) {
    std::array<UsageFace, 1> faces = {
        UsageFace{"input", fmt::fg(fmt::rgb(4, 5, 6))}
    };

    auto spec = runtime_cmdline<kOverrideSpec>(faces);

    EXPECT_EQ(
        styled(find_face(spec.faces(), "input"), "x", true),
        styled(fmt::fg(fmt::rgb(4, 5, 6)), "x", true));
}

TEST(CmdlineTest, RuntimeFacesOverrideSyntaxFaces) {
    std::array<UsageFace, 1> faces = {
        UsageFace{"cmdline-usage", fmt::fg(fmt::rgb(7, 8, 9))}
    };

    auto spec = runtime_cmdline<kOverrideSpec>(faces);

    EXPECT_EQ(
        styled(find_face(spec.faces(), "cmdline-usage"), "x", true),
        styled(fmt::fg(fmt::rgb(7, 8, 9)), "x", true));
}

}  // namespace

}  // namespace cmd
