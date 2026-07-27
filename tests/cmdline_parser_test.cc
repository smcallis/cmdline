#include <gtest/gtest.h>

#include "cmdline_test_helpers.h"
#include "internal/cmdline_check.h"

namespace cmd {

// Tests reach past the public surface on purpose, so the internal
// namespace is opened once here rather than qualified at every use.
using namespace internal;

namespace {

using cmd_test::kCanonicalSpec;

// Parses and checks a spec while preserving expected-style errors for tests.
template <FixedString kSpecText>
constexpr ParseStatus parse_and_check_spec() {
    constexpr auto parsed = parse_spec<kSpecText>();
    if constexpr (!parsed.has_value()) {
        return Unexpected(parsed.error());
    } else {
        return check_spec(*parsed);
    }
}

constexpr auto kParsed = parse_spec<kCanonicalSpec>();
static_assert(kParsed.has_value());

constexpr auto kSpec = *kParsed;

// Looks up a declaration by name rather than by position, so an assertion says
// which declaration it means. An index re-points when a line is added above it
// and the assertion stays green while measuring something else. A name matching
// nothing yields a default entry, which fails the assertion rather than
// matching a neighbour.
//
// Both helpers return one past the last declaration for a miss. A spec needs
// its
// `_Arguments` or `_Options` header line to declare anything, so the count is
// always below the array bound.
static_assert(kSpec.nopt < kSpec.opts.size());
static_assert(kSpec.narg < kSpec.args.size());

constexpr const OptSpec& opt_named(std::string_view name) {
    for (size_t i = 0; i < kSpec.nopt; ++i) {
        if (kSpec.opts[i].long_name.view(kSpec.source) == name) {
            return kSpec.opts[i];
        }
    }
    return kSpec.opts[kSpec.nopt];
}

constexpr const ArgSpec& arg_named(std::string_view name) {
    for (size_t i = 0; i < kSpec.narg; ++i) {
        if (kSpec.args[i].name.view(kSpec.source) == name) {
            return kSpec.args[i];
        }
    }
    return kSpec.args[kSpec.narg];
}

static_assert(kSpec.narg == 3);
static_assert(kSpec.nopt == 12);
static_assert(kSpec.lines[2].type == LineType::kHeading);
static_assert(arg_named("include").variadic);
static_assert(opt_named("tag").repeat == RepeatPolicy::kAll);
static_assert(opt_named("quiet").hidden);
static_assert(opt_named("feature").repeat == RepeatPolicy::kLast);
static_assert(opt_named("cache").repeat == RepeatPolicy::kLast);
static_assert(opt_named("first").repeat == RepeatPolicy::kFirst);
static_assert(opt_named("token").takes_value);
static_assert(opt_named("token").value_type == ValueType::kString);
static_assert(opt_named("token").required);
static_assert(opt_named("verbose").counting);

// A name the spec does not declare must not match anything.
static_assert(!opt_named("nonesuch").takes_value);
static_assert(opt_named("nonesuch").long_name.empty());

// The longest message is what the diagnostic buffer bound is derived from, so
// pin that the scan actually finds it.
static_assert(
    ParseError::longest_message() ==
    ParseError::error_message(ParseError::kInvalidEnvName).size());

#if CMDLINE_HAS_STATIC_ASSERT_MESSAGE
// Returns how many spaces precede the caret marker in a generated diagnostic.
constexpr size_t caret_pad(std::string_view message) {
    const size_t caret = message.find("^--");
    if (caret == std::string_view::npos) {
        return std::string_view::npos;
    }

    const size_t line = message.rfind('\n', caret);
    return caret - (line == std::string_view::npos ? 0 : line + 1);
}

// The worst case pairs the longest message with a spec line wide enough to push
// the caret far to the right. An undersized buffer truncates it mid-word.
static_assert(!make_static_assert_message<
                   FixedString("\n--config=  Config [env: 9bad]\n"), 1, 25,
                   ParseError::kInvalidEnvName>()
                   .overflowed);

// The caret pad is terminal columns, so a non-ASCII description must not push
// it right by one per extra byte. The message is still generated at compile
// time; only the padding is measured at runtime, since a constexpr string_view
// search over it is rejected by some standard libraries.
TEST(CmdlineParserTest, CaretPadIsMeasuredInTerminalColumns) {
    constexpr auto message = make_static_assert_message<
        FixedString("\n--o=<v>  descripción [bad: x]\n"), 1, 23,
        ParseError::kUnknownOptionTag>();
    // Two accented characters sit before the tag.
    EXPECT_EQ(caret_pad(message.view()), 21u);
}
#endif

// A stray lead byte must not swallow the printable text after it, since a file
// name on this platform can be any byte string.
static_assert(
    display_width(
        "\xE0"
        "AB") == 3);
static_assert(
    display_width(
        "\xC2"
        "A") == 2);
static_assert(
    display_width(
        "\xF0"
        "ABC") == 4);

// Wide characters the earlier ranges missed, including the whole transport and
// map block that starts at U+1F680.
static_assert(code_point_width(U'\U0001F680') == 2);
static_assert(code_point_width(U'\U0001F6C5') == 2);
static_assert(code_point_width(U'⌚') == 2);
static_assert(code_point_width(U'✅') == 2);
static_assert(code_point_width(U'ꥠ') == 2);
static_assert(code_point_width(U'\U0001F004') == 2);

// Hangul medial jamo composes onto the preceding syllable.
static_assert(code_point_width(U'ᅠ') == 0);
static_assert(code_point_width(U'́') == 0);

static_assert(display_width("plain") == 5);
static_assert(display_width("éééé") == 4);
static_assert(display_width("日本語") == 6);
static_assert(display_width("é") == 1);
static_assert(display_width("") == 0);
static_assert(utf8_floor("éééé", 3) == 2);
static_assert(utf8_floor("éééé", 4) == 4);
static_assert(utf8_floor("abc", 2) == 2);

// The runtime treats every dash-digit token as a value without consulting the
// option table, which is only sound while no option can be spelled that way.
// That is a parser guarantee, so it is checked here rather than assumed.
static_assert(!parse_spec<"--2fast">().has_value());
static_assert(!parse_spec<"--level/-5">().has_value());
static_assert(!parse_spec<"-5">().has_value());
static_assert(parse_spec<"--sha256/-s">().has_value());
static_assert(
    parse_spec<"-5">().error().type == ParseError::kOptionNameStartsWithDigit);

static_assert(is_negative_number("-5"));
static_assert(is_negative_number("-55"));
static_assert(is_negative_number("-.5"));
static_assert(is_negative_number("-0day"));
static_assert(is_negative_number("-5=hello"));
static_assert(!is_negative_number("-abc"));
static_assert(!is_negative_number("-"));
static_assert(!is_negative_number("--"));
static_assert(!is_negative_number("-."));

static_assert(program_basename("sync") == "sync");
static_assert(program_basename("./build/sync") == "sync");
static_assert(program_basename(R"(C:\tools\sync.exe)") == "sync.exe");
static_assert(program_basename("/usr/bin/sync///") == "sync");
static_assert(program_basename("///").empty());
static_assert(program_basename("").empty());

TEST(CmdlineParserTest, ParsesCompileTimeSpecMetadata) {
    EXPECT_EQ(kSpec.narg, 3);
    EXPECT_EQ(kSpec.nopt, 12);
    EXPECT_EQ(kSpec.lines[2].text.view(kSpec.source), "Arguments");
    EXPECT_EQ(arg_named("source").type.view(kSpec.source), "path");
    EXPECT_TRUE(arg_named("include").variadic);
    EXPECT_EQ(opt_named("tag").repeat, RepeatPolicy::kAll);
    EXPECT_EQ(opt_named("feature").repeat, RepeatPolicy::kLast);
    EXPECT_TRUE(opt_named("verbose").counting);

    // Declaration order is part of the contract, so it is checked directly
    // rather than assumed by indexing into the arrays.
    EXPECT_EQ(kSpec.args[0].name.view(kSpec.source), "source");
    EXPECT_EQ(kSpec.args[1].name.view(kSpec.source), "destination");
    EXPECT_EQ(kSpec.args[2].name.view(kSpec.source), "include");
}

TEST(CmdlineParserTest, IgnoresInitialBlankLine) {
    constexpr auto spec = parse_spec<R"(
        _Arguments
          <input>
)">();

    ASSERT_TRUE(spec.has_value());
    EXPECT_EQ(spec->nline, 3);
    EXPECT_EQ(spec->lines[0].type, LineType::kHeading);
    EXPECT_EQ(spec->lines[0].text.view(spec->source), "Arguments");
}

TEST(CmdlineParserTest, IgnoresInitialWhitespaceOnlyLineForLocations) {
    constexpr auto bad = parse_spec<"    \n<bad_name>">();

    ASSERT_FALSE(bad.has_value());
    EXPECT_EQ(bad.error().location.line, 1);
    EXPECT_EQ(bad.error().location.column, 5);
}

TEST(CmdlineParserTest, JoinSpecsNormalizesEachSpecBeforeConcatenating) {
    constexpr auto joined = join_specs<
        "\n        _Options\n          --config=\n",
        "\n            _Arguments\n              <input>\n">();

    constexpr auto spec = parse_spec<joined>();

    ASSERT_TRUE(spec.has_value());
    EXPECT_EQ(joined.view(), "_Options\n  --config=\n_Arguments\n  <input>\n");
    EXPECT_EQ(spec->narg, 1);
    EXPECT_EQ(spec->nopt, 1);
    EXPECT_EQ(spec->lines[0].type, LineType::kHeading);
    EXPECT_EQ(spec->lines[0].text.view(spec->source), "Options");
    EXPECT_EQ(spec->lines[1].type, LineType::kOption);
    EXPECT_EQ(spec->opts[0].long_name.view(spec->source), "config");
    EXPECT_EQ(spec->lines[2].type, LineType::kHeading);
    EXPECT_EQ(spec->lines[2].text.view(spec->source), "Arguments");
    EXPECT_EQ(spec->args[0].name.view(spec->source), "input");
}

TEST(CmdlineParserTest, ItemLinesUseOwnedIndentAndContinuationsShift) {
    constexpr auto spec = parse_spec<R"(_Top
  _Second
    --flag
        Flag details
    <input>
        Input details)">();

    ASSERT_TRUE(spec.has_value());
    ASSERT_EQ(spec->nline, 6);
    EXPECT_EQ(spec->lines[0].text.view(spec->source), "Top");
    EXPECT_EQ(spec->lines[0].indent, 0);
    EXPECT_EQ(spec->lines[1].text.view(spec->source), "Second");
    EXPECT_EQ(spec->lines[1].indent, 2);
    EXPECT_EQ(spec->lines[2].type, LineType::kOption);
    EXPECT_EQ(spec->lines[2].indent, 4);
    EXPECT_EQ(spec->lines[3].text.view(spec->source), "Flag details");
    EXPECT_EQ(spec->lines[3].indent, 8);
    EXPECT_EQ(spec->lines[4].type, LineType::kArg);
    EXPECT_EQ(spec->lines[4].indent, 4);
    EXPECT_EQ(spec->lines[5].text.view(spec->source), "Input details");
    EXPECT_EQ(spec->lines[5].indent, 8);
}

TEST(CmdlineParserTest, RejectsTextGluedToAnOptionDeclaration) {
    constexpr auto missing_equals = parse_and_check_spec<R"(
        _Options
          --config<path>  Config file.
    )">();
    ASSERT_FALSE(missing_equals.has_value());
    EXPECT_EQ(
        missing_equals.error().error_message(),
        "unexpected text after declaration");

    // '*' is a positional marker, so on an option it is text glued to the
    // declaration rather than a repeat policy.
    constexpr auto bad_marker = parse_and_check_spec<R"(
        _Options
          --tag=<name>*  Attach tags.
    )">();
    ASSERT_FALSE(bad_marker.has_value());
    EXPECT_EQ(
        bad_marker.error().error_message(),
        "unexpected text after declaration");

    constexpr auto after_choices = parse_and_check_spec<R"(
        _Options
          --format=[json|yaml]junk  Output format.
    )">();
    ASSERT_FALSE(after_choices.has_value());
    EXPECT_EQ(
        after_choices.error().error_message(),
        "unexpected text after declaration");

    constexpr auto after_repeat = parse_and_check_spec<R"(
        _Options
          --cache=<path>>*  Cache path.
    )">();
    ASSERT_FALSE(after_repeat.has_value());
    EXPECT_EQ(
        after_repeat.error().error_message(),
        "unexpected text after declaration");
}

TEST(CmdlineParserTest, RejectsTagsGluedToAnOptionDeclaration) {
    // A '[' directly after '=' could open either a choice list or a tag.
    // Requiring the space is what leaves exactly one reading, so the rule
    // applies to every tag rather than only the ambiguous position.
    constexpr auto required = parse_and_check_spec<R"(
        _Options
          --tag=<name>+[required]
    )">();
    ASSERT_FALSE(required.has_value());
    EXPECT_EQ(
        required.error().error_message(), "option tag must follow a space");

    constexpr auto env = parse_and_check_spec<R"(
        _Options
          --config=<path>[env: CFG]
    )">();
    ASSERT_FALSE(env.has_value());
    EXPECT_EQ(env.error().error_message(), "option tag must follow a space");

    constexpr auto after_choices = parse_and_check_spec<R"(
        _Options
          --mode=[a|b][hidden]
    )">();
    ASSERT_FALSE(after_choices.has_value());
    EXPECT_EQ(
        after_choices.error().error_message(),
        "option tag must follow a space");

    // Glued to description text a tag reads as part of that text, so it is
    // rejected in that position too rather than only after a declaration.
    constexpr auto after_text = parse_and_check_spec<R"(
        _Options
          --config=  Config file.[required]
    )">();
    ASSERT_FALSE(after_text.has_value());
    EXPECT_EQ(
        after_text.error().error_message(), "option tag must follow a space");

    // Adjacent tags need the space for the same reason.
    constexpr auto adjacent = parse_and_check_spec<R"(
        _Options
          --config=  Config file. [env: CFG][required]
    )">();
    ASSERT_FALSE(adjacent.has_value());
    EXPECT_EQ(
        adjacent.error().error_message(), "option tag must follow a space");

    // With the space each of these is unambiguous.
    constexpr auto spaced = parse_and_check_spec<R"(
        _Options
          --tag=<name>+ [required]
          --config=<path> [env: CFG]
          --mode=[a|b] [hidden]
    )">();
    EXPECT_TRUE(spaced.has_value());
}

TEST(CmdlineParserTest, BracketAfterEqualsIsAlwaysAChoiceList) {
    // Tags need a space, so a glued bracket is a one-value choice list and
    // nothing else. Worth pinning because it still reads like a tag.
    constexpr auto spec = parse_spec<R"(
        _Options
          --token=[required]  API token.
    )">();

    ASSERT_TRUE(spec.has_value());
    EXPECT_EQ(spec->opts[0].value_type, ValueType::kChoice);
    EXPECT_EQ(spec->opts[0].choices.view(spec->source), "required");
    EXPECT_FALSE(spec->opts[0].required);
}

TEST(CmdlineParserTest, RejectsTextGluedToAnArgumentDeclaration) {
    constexpr auto bad = parse_and_check_spec<R"(
        _Arguments
          <paths>...  Extra paths.
    )">();

    ASSERT_FALSE(bad.has_value());
    EXPECT_EQ(bad.error().error_message(), "unexpected text after declaration");
}

TEST(CmdlineParserTest, RejectsTagsOnPositionalArguments) {
    // Tags are option-only. Kept as description text they render in help as
    // though they work, so a spec that writes one is a mistake worth naming.
    constexpr auto defaulted = parse_and_check_spec<R"(
        _Arguments
          <config>?  Config file [default: cfg.toml]
    )">();
    ASSERT_FALSE(defaulted.has_value());
    EXPECT_EQ(
        defaulted.error().error_message(),
        "tags are not supported on positional arguments");

    constexpr auto unknown = parse_and_check_spec<R"(
        _Arguments
          <input>  Input [bogus-tag]
    )">();
    ASSERT_FALSE(unknown.has_value());
    EXPECT_EQ(
        unknown.error().error_message(),
        "tags are not supported on positional arguments");

    // Escaped brackets stay ordinary description text.
    constexpr auto escaped = parse_and_check_spec<R"(
        _Arguments
          <input>  Uses \[brackets\] literally
    )">();
    EXPECT_TRUE(escaped.has_value());
}

TEST(CmdlineParserTest, KeepsAcceptingWellFormedDeclarations) {
    constexpr auto good = parse_and_check_spec<R"(
        _Arguments
          <source:path>  Source path.
          <paths>*       Extra paths.

        _Options
          --config/-c=<path>       Config file.
          --format=[json|yaml]     Output format.
          --tag=<name>+            Repeatable tags.
          --cache=<path>>          Last cache wins.
          --first=<name><          First profile wins.
          --verbose/-v+            Increase verbosity.
          --feature>               Toggleable feature.
          --dry-run                Validate only.
    )">();

    EXPECT_TRUE(good.has_value());
}

TEST(CmdlineParserTest, AllowsDeclarationsWithNoDescription) {
    constexpr auto option = parse_and_check_spec<R"(
        _Options
          --dry-run
    )">();
    EXPECT_TRUE(option.has_value());

    constexpr auto argument = parse_and_check_spec<R"(
        _Arguments
          <paths>+
    )">();
    EXPECT_TRUE(argument.has_value());
}

TEST(CmdlineCheckTest, ReportsCompileTimeValidationErrors) {
    constexpr auto bad = parse_and_check_spec<R"(
        _Arguments
          <paths:path>+
          <extra>
    )">();

    ASSERT_FALSE(bad.has_value());
    EXPECT_EQ(bad.error().error_message(), "variadic argument must be last");
}

TEST(CmdlineCheckTest, ReportsVariadicArgumentWhenNextArgIsParsed) {
    constexpr auto bad = parse_and_check_spec<R"(
        _Arguments
          <first>+
          <second>
          <third>
    )">();

    ASSERT_FALSE(bad.has_value());
    EXPECT_EQ(bad.error().error_message(), "variadic argument must be last");
}

TEST(CmdlineCheckTest, AllowsStarVariadicArgumentOnlyAtEnd) {
    constexpr auto good = parse_and_check_spec<R"(
        _Arguments
          <files>*
    )">();

    ASSERT_TRUE(good.has_value());

    constexpr auto parsed = parse_spec<R"(
        _Arguments
          <files>*
    )">();

    ASSERT_TRUE(parsed.has_value());
    EXPECT_TRUE(parsed->args[0].variadic);
    EXPECT_FALSE(parsed->args[0].required);

    constexpr auto bad = parse_and_check_spec<R"(
        _Arguments
          <files>*
          <extra>
    )">();

    ASSERT_FALSE(bad.has_value());
    EXPECT_EQ(bad.error().error_message(), "variadic argument must be last");
}

TEST(CmdlineParserTest, ParsesOptionalPositionalArgument) {
    constexpr auto spec = parse_spec<R"(
        _Arguments
          <config>?
    )">();

    ASSERT_TRUE(spec.has_value());
    ASSERT_EQ(spec->narg, 1);
    EXPECT_EQ(spec->args[0].name.view(spec->source), "config");
    EXPECT_FALSE(spec->args[0].variadic);
    EXPECT_FALSE(spec->args[0].required);
    EXPECT_TRUE(spec->args[0].optional());
}

TEST(CmdlineCheckTest, OptionalPositionalArgumentMustBeLast) {
    constexpr auto bad = parse_and_check_spec<R"(
        _Arguments
          <config>?
          <input>
    )">();

    ASSERT_FALSE(bad.has_value());
    EXPECT_EQ(bad.error().error_message(), "optional argument must be last");
}

TEST(CmdlineCheckTest, AllowsCustomHelpOptionLine) {
    constexpr auto long_help = parse_and_check_spec<R"(
        _Options
          --help  Show help.
    )">();

    ASSERT_TRUE(long_help.has_value());

    constexpr auto long_short_help = parse_and_check_spec<R"(
        _Options
          --help/-h  Show help.
    )">();

    ASSERT_TRUE(long_short_help.has_value());

    constexpr auto short_help = parse_and_check_spec<R"(
        _Options
          -h  Show help.
    )">();

    ASSERT_TRUE(short_help.has_value());
}

TEST(CmdlineCheckTest, RejectsInvalidCustomHelpForms) {
    constexpr auto wrong_long = parse_and_check_spec<R"(
        _Options
          --host/-h  Host.
    )">();

    ASSERT_FALSE(wrong_long.has_value());
    EXPECT_EQ(wrong_long.error().error_message(), "reserved option name");

    constexpr auto wrong_short = parse_and_check_spec<R"(
        _Options
          --help/-x  Show help.
    )">();

    ASSERT_FALSE(wrong_short.has_value());
    EXPECT_EQ(wrong_short.error().error_message(), "reserved option name");

    constexpr auto value_help = parse_and_check_spec<R"(
        _Options
          --help=  Show help.
    )">();

    ASSERT_FALSE(value_help.has_value());
    EXPECT_EQ(value_help.error().error_message(), "reserved option name");

    constexpr auto repeat_help = parse_and_check_spec<R"(
        _Options
          --help+  Show help.
    )">();

    ASSERT_FALSE(repeat_help.has_value());
    EXPECT_EQ(repeat_help.error().error_message(), "reserved option name");

    constexpr auto hidden_help = parse_and_check_spec<R"(
        _Options
          --help  Show help. [hidden]
    )">();

    ASSERT_FALSE(hidden_help.has_value());
    EXPECT_EQ(hidden_help.error().error_message(), "reserved option name");
}

TEST(CmdlineCheckTest, RejectsDuplicateCustomHelpLines) {
    constexpr auto duplicate = parse_and_check_spec<R"(
        _Options
          --help  Show long help.
          -h  Show short help.
    )">();

    ASSERT_FALSE(duplicate.has_value());
    EXPECT_EQ(duplicate.error().error_message(), "duplicate option name");
}

TEST(CmdlineCheckTest, RejectsValueTagsOnSwitches) {
    constexpr auto with_default = parse_and_check_spec<R"(
        _Options
          --dry-run  Validate only. [default: true]
    )">();

    ASSERT_FALSE(with_default.has_value());
    EXPECT_EQ(
        with_default.error().error_message(),
        "default tag requires a value-taking option");

    constexpr auto with_env = parse_and_check_spec<R"(
        _Options
          --dry-run  Validate only. [env: DRY_RUN]
    )">();

    ASSERT_FALSE(with_env.has_value());
    EXPECT_EQ(
        with_env.error().error_message(),
        "env tag requires a value-taking option");

    constexpr auto required = parse_and_check_spec<R"(
        _Options
          --dry-run  Validate only. [required]
    )">();

    ASSERT_FALSE(required.has_value());
    EXPECT_EQ(
        required.error().error_message(),
        "required tag requires a value-taking option");
}

TEST(CmdlineParserTest, RejectsAliasTags) {
    constexpr auto alias = parse_spec<R"(
        _Options
          --output  Output path. [alias: --out]
    )">();

    ASSERT_FALSE(alias.has_value());
    EXPECT_EQ(
        alias.error().error_message(), "option aliases are not supported");
}

TEST(CmdlineParserTest, RejectsUnknownOptionTags) {
    constexpr auto value = parse_spec<R"(
        _Options
          --output=  Output path. [unknown: value]
    )">();

    ASSERT_FALSE(value.has_value());
    EXPECT_EQ(value.error().error_message(), "unknown option tag");
    EXPECT_EQ(value.error().location.line, 2);
    EXPECT_EQ(value.error().location.column, 36);

    constexpr auto flag = parse_spec<R"(
        _Options
          --quiet  Quiet mode. [unknown]
    )">();

    ASSERT_FALSE(flag.has_value());
    EXPECT_EQ(flag.error().error_message(), "unknown option tag");
}

TEST(CmdlineParserTest, RejectsDuplicateOptionTags) {
    constexpr auto duplicate_default = parse_spec<R"(
        _Options
          --output=  Output path. [default: one] [default: two]
    )">();

    ASSERT_FALSE(duplicate_default.has_value());
    EXPECT_EQ(
        duplicate_default.error().error_message(), "duplicate option tag");
    EXPECT_EQ(duplicate_default.error().location.line, 2);
    EXPECT_EQ(duplicate_default.error().location.column, 51);

    constexpr auto duplicate_flag = parse_spec<R"(
        _Options
          --quiet  Quiet mode. [hidden] [hidden]
    )">();

    ASSERT_FALSE(duplicate_flag.has_value());
    EXPECT_EQ(duplicate_flag.error().error_message(), "duplicate option tag");
}

TEST(CmdlineParserTest, IdentifierNamesAreAlphanumericWithDashes) {
    // Argument and type names may still start with a digit. Only option names
    // carry the restriction, because only they are confusable with a number.
    constexpr auto spec = parse_spec<R"(
        _Arguments
          <1input:string>  Numeric start.
    )">();

    ASSERT_TRUE(spec.has_value());
    EXPECT_EQ(spec->narg, 1);

    constexpr auto bad_arg = parse_spec<R"(
        _Arguments
          <bad_name>  Underscore is invalid.
    )">();
    ASSERT_FALSE(bad_arg.has_value());
    EXPECT_EQ(bad_arg.error().error_message(), "expected '>'");

    constexpr auto bad_option = parse_spec<R"(
        _Options
          --bad_name  Underscore is invalid.
    )">();
    ASSERT_FALSE(bad_option.has_value());
    EXPECT_EQ(bad_option.error().error_message(), "expected option delimiter");
}

TEST(CmdlineParserTest, RejectsOptionNamesStartingWithADigit) {
    // A dash followed by a digit has to mean a negative number and nothing
    // else, which only holds while no option can be spelled that way.
    constexpr auto short_digit = parse_spec<R"(
        _Options
          --level/-5  Digit short name.
    )">();

    ASSERT_FALSE(short_digit.has_value());
    EXPECT_EQ(
        short_digit.error().error_message(),
        "option name cannot start with a digit");
    EXPECT_EQ(short_digit.error().location.line, 2);
    EXPECT_EQ(short_digit.error().location.column, 20);

    constexpr auto short_only = parse_spec<R"(
        _Options
          -3  Digit short name.
    )">();

    ASSERT_FALSE(short_only.has_value());
    EXPECT_EQ(
        short_only.error().error_message(),
        "option name cannot start with a digit");

    constexpr auto long_digit = parse_spec<R"(
        _Options
          --2fast  Digit long name.
    )">();

    ASSERT_FALSE(long_digit.has_value());
    EXPECT_EQ(
        long_digit.error().error_message(),
        "option name cannot start with a digit");

    // A digit inside the name is still fine, since only the first character
    // could be mistaken for a number.
    constexpr auto interior_digit = parse_spec<R"(
        _Options
          --sha256/-s  Interior digits.
    )">();

    ASSERT_TRUE(interior_digit.has_value());
}

TEST(CmdlineParserTest, RejectsInvalidOptionNames) {
    constexpr auto short_long = parse_spec<R"(
        _Options
          --x  Too short.
    )">();

    ASSERT_FALSE(short_long.has_value());
    EXPECT_EQ(
        short_long.error().error_message(),
        "long option name must have at least two characters");

    constexpr auto trailing_dash = parse_spec<R"(
        _Options
          --output-  Trailing dash.
    )">();

    ASSERT_FALSE(trailing_dash.has_value());
    EXPECT_EQ(
        trailing_dash.error().error_message(), "name cannot end with '-'");

    constexpr auto consecutive_dash = parse_spec<R"(
        _Options
          --bad--name  Consecutive dash.
    )">();

    ASSERT_FALSE(consecutive_dash.has_value());
    EXPECT_EQ(
        consecutive_dash.error().error_message(),
        "name cannot contain consecutive '-'");
}

TEST(CmdlineParserTest, ReportsIdentifierErrorsAtInvalidCharacter) {
    constexpr auto bad_arg = parse_spec<"<bad_name>">();

    ASSERT_FALSE(bad_arg.has_value());
    EXPECT_EQ(bad_arg.error().error_message(), "expected '>'");
    EXPECT_EQ(bad_arg.error().location.line, 1);
    EXPECT_EQ(bad_arg.error().location.column, 5);

    constexpr auto bad_option = parse_spec<"--bad_name">();

    ASSERT_FALSE(bad_option.has_value());
    EXPECT_EQ(bad_option.error().error_message(), "expected option delimiter");
    EXPECT_EQ(bad_option.error().location.line, 1);
    EXPECT_EQ(bad_option.error().location.column, 6);
}

TEST(CmdlineParserTest, AcceptsPlusRepeatOnSwitchesAsCountSwitches) {
    constexpr auto spec = parse_spec<R"(
        _Options
          --verbose/-v+
    )">();

    ASSERT_TRUE(spec.has_value());
    EXPECT_TRUE(spec->opts[0].counting);
}

TEST(CmdlineParserTest, RejectsAdjacentRepeatMarkers) {
    constexpr auto positional = parse_spec<R"(
        _Arguments
          <files>+*
    )">();

    ASSERT_FALSE(positional.has_value());
    EXPECT_EQ(positional.error().error_message(), "duplicate repeat marker");

    constexpr auto optional = parse_spec<R"(
        _Arguments
          <config>?+
    )">();

    ASSERT_FALSE(optional.has_value());
    EXPECT_EQ(optional.error().error_message(), "duplicate repeat marker");

    constexpr auto plus = parse_spec<R"(
        _Options
          --verbose++
    )">();

    ASSERT_FALSE(plus.has_value());
    EXPECT_EQ(plus.error().error_message(), "duplicate repeat marker");

    constexpr auto last_first = parse_spec<R"(
        _Options
          --cache=<path>><
    )">();

    ASSERT_FALSE(last_first.has_value());
    EXPECT_EQ(last_first.error().error_message(), "duplicate repeat marker");
}

TEST(CmdlineParserTest, AcceptsRepeatMarkerInDescriptionAfterWhitespace) {
    constexpr auto spec = parse_spec<R"(
        _Options
          --verbose+ + increases logging.
    )">();

    ASSERT_TRUE(spec.has_value());
    EXPECT_EQ(spec->opts[0].repeat, RepeatPolicy::kAll);
    EXPECT_EQ(
        spec->opts[0].description.view(spec->source), "+ increases logging.");
}

TEST(CmdlineParserTest, AcceptsRepeatMarkerOnBareEqualsValue) {
    constexpr auto collect = parse_spec<R"(
        _Options
          --tag=+  Tags.
    )">();

    ASSERT_TRUE(collect.has_value());
    EXPECT_TRUE(collect->opts[0].takes_value);
    EXPECT_EQ(collect->opts[0].value_type, ValueType::kString);
    EXPECT_EQ(collect->opts[0].repeat, RepeatPolicy::kAll);

    constexpr auto last = parse_spec<R"(
        _Options
          --tag=>  Tag.
    )">();

    ASSERT_TRUE(last.has_value());
    EXPECT_EQ(last->opts[0].value_type, ValueType::kString);
    EXPECT_EQ(last->opts[0].repeat, RepeatPolicy::kLast);

    constexpr auto first = parse_spec<R"(
        _Options
          --tag=<  Tag.
    )">();

    ASSERT_TRUE(first.has_value());
    EXPECT_EQ(first->opts[0].value_type, ValueType::kString);
    EXPECT_EQ(first->opts[0].repeat, RepeatPolicy::kFirst);
}

TEST(CmdlineParserTest, RejectsNonMarkerTextAfterBareEquals) {
    // Only a repeat marker may follow a bare '='. Other text is still a missing
    // type or choice list.
    constexpr auto garbage = parse_spec<R"(
        _Options
          --tag=x  Tag.
    )">();

    ASSERT_FALSE(garbage.has_value());
    EXPECT_EQ(
        garbage.error().error_message(), "expected '<type>' or '[choices]'");

    // A '<' with an identifier after it opens a type placeholder, so this one
    // is an unclosed type rather than a keep-first marker.
    constexpr auto type_open = parse_spec<R"(
        _Options
          --tag=<name  Tag.
    )">();

    ASSERT_FALSE(type_open.has_value());
    EXPECT_EQ(type_open.error().error_message(), "expected '>'");
}

TEST(CmdlineParserTest, AcceptsShortOnlyOption) {
    constexpr auto spec = parse_spec<R"(
        _Options
          -q  Quiet mode.
    )">();

    ASSERT_TRUE(spec.has_value());
    EXPECT_TRUE(spec->opts[0].long_name.empty());
    EXPECT_EQ(spec->opts[0].short_name.view(spec->source), "q");
}

TEST(CmdlineParserTest, AcceptsFirstAndLastShortOnlySwitches) {
    constexpr auto spec = parse_spec<R"(
        _Options
          -q<  First quiet wins.
          -v>  Last verbose wins.
    )">();

    ASSERT_TRUE(spec.has_value());
    EXPECT_EQ(spec->opts[0].repeat, RepeatPolicy::kFirst);
    EXPECT_EQ(spec->opts[1].repeat, RepeatPolicy::kLast);
}

TEST(CmdlineParserTest, RejectsShortLongOptionPair) {
    constexpr auto bad = parse_spec<R"(
        _Options
          -q/--quiet  Quiet mode.
    )">();

    ASSERT_FALSE(bad.has_value());
    EXPECT_EQ(bad.error().error_message(), "expected option delimiter");
}

TEST(CmdlineParserTest, RejectsSecondLongOptionName) {
    constexpr auto bad = parse_spec<R"(
        _Options
          --quiet/--silent  Quiet mode.
    )">();

    ASSERT_FALSE(bad.has_value());
    EXPECT_EQ(bad.error().error_message(), "expected short option");
}

TEST(CmdlineParserTest, RequiresValueGrammarImmediatelyAfterEquals) {
    constexpr auto bare_space = parse_spec<R"(
        _Options
          --switch <path>  Description.
    )">();

    ASSERT_TRUE(bare_space.has_value());
    EXPECT_FALSE(bare_space->opts[0].takes_value);
    EXPECT_EQ(
        bare_space->opts[0].description.view(bare_space->source),
        "<path>  Description.");

    constexpr auto spaced_type = parse_spec<R"(
        _Options
          --output= <path>  Output path.
    )">();

    ASSERT_TRUE(spaced_type.has_value());
    EXPECT_TRUE(spaced_type->opts[0].takes_value);
    EXPECT_EQ(spaced_type->opts[0].value_type, ValueType::kString);
    EXPECT_FALSE(spaced_type->opts[0].value_name);
    EXPECT_EQ(
        spaced_type->opts[0].description.view(spaced_type->source),
        "<path>  Output path.");

    constexpr auto escaped_choice_text = parse_spec<R"(
        _Options
          --channel= \[dev|prod\]  Release channel.
    )">();

    ASSERT_TRUE(escaped_choice_text.has_value());
    EXPECT_TRUE(escaped_choice_text->opts[0].takes_value);
    EXPECT_EQ(escaped_choice_text->opts[0].value_type, ValueType::kString);
    EXPECT_FALSE(escaped_choice_text->opts[0].choices);
    EXPECT_EQ(
        escaped_choice_text->opts[0].description.view(
            escaped_choice_text->source),
        R"(\[dev|prod\]  Release channel.)");

    constexpr auto unescaped_choice_text = parse_spec<R"(
        _Options
          --channel= [dev|prod]  Release channel.
    )">();

    ASSERT_FALSE(unescaped_choice_text.has_value());
    EXPECT_EQ(
        unescaped_choice_text.error().error_message(), "unknown option tag");
}

TEST(CmdlineParserTest, RejectsEmptyChoiceValues) {
    constexpr auto empty = parse_spec<R"(
        _Options
          --channel=[]  Empty choice list.
    )">();

    ASSERT_FALSE(empty.has_value());
    EXPECT_EQ(empty.error().error_message(), "choice value cannot be empty");

    constexpr auto double_bar = parse_spec<R"(
        _Options
          --channel=[dev||prod]  Empty middle choice.
    )">();

    ASSERT_FALSE(double_bar.has_value());
    EXPECT_EQ(
        double_bar.error().error_message(), "choice value cannot be empty");

    constexpr auto trailing_bar = parse_spec<R"(
        _Options
          --channel=[dev|]  Empty trailing choice.
    )">();

    ASSERT_FALSE(trailing_bar.has_value());
    EXPECT_EQ(
        trailing_bar.error().error_message(), "choice value cannot be empty");
}

TEST(CmdlineParserTest, RejectsNonIdentifierChoiceValues) {
    constexpr auto spaces = parse_spec<R"(
        _Options
          --channel=[dev |prod]  Spaced choice.
    )">();

    ASSERT_FALSE(spaces.has_value());
    EXPECT_EQ(
        spaces.error().error_message(), "choice value must be an identifier");

    constexpr auto escape = parse_spec<R"(
        _Options
          --channel=[dev\|prod]  Escaped separator.
    )">();

    ASSERT_FALSE(escape.has_value());
    EXPECT_EQ(
        escape.error().error_message(), "choice value must be an identifier");
}

TEST(CmdlineParserTest, ChoiceValuesFollowTheIdentifierDashRules) {
    // A choice value is an identifier, so a dash may sit between letters but
    // not doubled or at the end, exactly as an argument or option name.
    constexpr auto trailing = parse_spec<R"(
        _Options
          --mode=[fast-|slow]  Trailing dash.
    )">();
    ASSERT_FALSE(trailing.has_value());
    EXPECT_EQ(
        trailing.error().error_message(), "choice value must be an identifier");

    constexpr auto consecutive = parse_spec<R"(
        _Options
          --mode=[a--b|slow]  Consecutive dash.
    )">();
    ASSERT_FALSE(consecutive.has_value());
    EXPECT_EQ(
        consecutive.error().error_message(),
        "choice value must be an identifier");

    // An interior dash is a normal part of an identifier and stays valid.
    constexpr auto interior = parse_spec<R"(
        _Options
          --format=[json|json-lines]  Interior dash.
    )">();
    ASSERT_TRUE(interior.has_value());
    EXPECT_EQ(check_spec(*interior).has_value(), true);
}

TEST(CmdlineParserTest, RejectsEmptyValueTags) {
    constexpr auto empty_default = parse_spec<R"(
        _Options
          --output=  Output path. [default:]
    )">();

    ASSERT_FALSE(empty_default.has_value());
    EXPECT_EQ(
        empty_default.error().error_message(),
        "default tag value cannot be empty");

    constexpr auto empty_env = parse_spec<R"(
        _Options
          --output=  Output path. [env:   ]
    )">();

    ASSERT_FALSE(empty_env.has_value());
    EXPECT_EQ(
        empty_env.error().error_message(), "env tag value cannot be empty");
}

TEST(CmdlineParserTest, ValidatesEnvironmentVariableNames) {
    constexpr auto spec = parse_spec<R"(
        _Options
          --output=  Output path. [env: _OUTPUT_PATH_1]
    )">();

    ASSERT_TRUE(spec.has_value());
    EXPECT_EQ(spec->opts[0].env_name.view(spec->source), "_OUTPUT_PATH_1");

    constexpr auto space = parse_spec<R"(
        _Options
          --output=  Output path. [env: OUTPUT PATH]
    )">();

    ASSERT_FALSE(space.has_value());
    EXPECT_EQ(
        space.error().error_message(),
        "environment variable name must start with alpha or '_' and contain "
        "only alphanumeric characters or '_'");
    EXPECT_EQ(space.error().location.line, 2);
    EXPECT_EQ(space.error().location.column, 47);

    constexpr auto dash = parse_spec<R"(
        _Options
          --output=  Output path. [env: OUTPUT-PATH]
    )">();

    ASSERT_FALSE(dash.has_value());
    EXPECT_EQ(
        dash.error().error_message(),
        "environment variable name must start with alpha or '_' and contain "
        "only alphanumeric characters or '_'");

    constexpr auto digit = parse_spec<R"(
        _Options
          --output=  Output path. [env: 1_OUTPUT_PATH]
    )">();

    ASSERT_FALSE(digit.has_value());
    EXPECT_EQ(
        digit.error().error_message(),
        "environment variable name must start with alpha or '_' and contain "
        "only alphanumeric characters or '_'");
}

TEST(CmdlineParserTest, EnvNameTrimsSurroundingSpaceLikeDefault) {
    // An alignment space before the closing bracket is trimmed, the same as a
    // default value, so the tag names the variable and not the whitespace.
    constexpr auto spaced = parse_spec<R"(
        _Options
          --output=  Output path. [env: OUTPUT_PATH ]
    )">();

    ASSERT_TRUE(spaced.has_value());
    EXPECT_EQ(spaced->opts[0].env_name.view(spaced->source), "OUTPUT_PATH");

    // A space inside the name is still a name that cannot exist.
    constexpr auto interior = parse_spec<R"(
        _Options
          --output=  Output path. [env: OUT PUT]
    )">();

    ASSERT_FALSE(interior.has_value());
    EXPECT_EQ(
        interior.error().error_message(),
        "environment variable name must start with alpha or '_' and contain "
        "only alphanumeric characters or '_'");
}

TEST(CmdlineParserTest, RequiresQuotesForDefaultWhitespace) {
    constexpr auto quoted = parse_spec<R"(
        _Options
          --output=  Output path. [default: "two words"]
    )">();

    ASSERT_TRUE(quoted.has_value());
    EXPECT_EQ(quoted->opts[0].default_value.view(quoted->source), "two words");

    constexpr auto unquoted = parse_spec<R"(
        _Options
          --output=  Output path. [default: two words]
    )">();

    ASSERT_FALSE(unquoted.has_value());
    EXPECT_EQ(unquoted.error().error_message(), "misquoted default value");
    EXPECT_EQ(unquoted.error().location.line, 2);
    EXPECT_EQ(unquoted.error().location.column, 48);
}

TEST(CmdlineParserTest, QuotedDefaultsCanEscapeQuotes) {
    constexpr auto quoted = parse_spec<R"(
        _Options
          --name=  Name. [default: "say \"hello\""]
    )">();

    ASSERT_TRUE(quoted.has_value());
    EXPECT_EQ(
        quoted->opts[0].default_value.view(quoted->source), R"(say \"hello\")");
}

TEST(CmdlineParserTest, QuotedDefaultsCanEscapeBackslashes) {
    constexpr auto quoted = parse_spec<R"(
        _Options
          --path=  Path. [default: "C:\\Temp"]
    )">();

    ASSERT_TRUE(quoted.has_value());
    EXPECT_TRUE(quoted->opts[0].default_quoted);
    EXPECT_EQ(
        quoted->opts[0].default_value.view(quoted->source), R"(C:\\Temp)");

    constexpr auto bad_escape = parse_spec<R"(
        _Options
          --path=  Path. [default: "C:\Temp"]
    )">();

    ASSERT_FALSE(bad_escape.has_value());
    EXPECT_EQ(bad_escape.error().error_message(), "misquoted default value");
}

TEST(CmdlineParserTest, QuotedDefaultsDoNotEscapeClosingBracket) {
    constexpr auto quoted = parse_spec<R"(
        _Options
          --name=  Name. [default: "say ] hello"]
    )">();

    ASSERT_FALSE(quoted.has_value());
    EXPECT_EQ(quoted.error().error_message(), "misquoted default value");
}

TEST(CmdlineParserTest, RequiresTagsAtEndOfDescription) {
    constexpr auto spec = parse_spec<R"(
        _Options
          --output=  Output path. [env: OUTPUT] [default: file]
    )">();

    ASSERT_TRUE(spec.has_value());
    EXPECT_EQ(spec->opts[0].description.view(spec->source), "Output path.");

    constexpr auto trailing_text = parse_spec<R"(
        _Options
          --output=  Output path. [env: OUTPUT] trailing text.
    )">();

    ASSERT_FALSE(trailing_text.has_value());
    EXPECT_EQ(
        trailing_text.error().error_message(),
        "option tags must come after description");
}

TEST(CmdlineParserTest, EscapedDescriptionBracketsDoNotStartTags) {
    constexpr auto spec = parse_spec<R"(
        _Options
          --output=  Write \[file\] path. [env: OUTPUT]
    )">();

    ASSERT_TRUE(spec.has_value());
    EXPECT_EQ(
        spec->opts[0].description.view(spec->source),
        R"(Write \[file\] path.)");
    EXPECT_EQ(spec->opts[0].env_name.view(spec->source), "OUTPUT");
}

TEST(CmdlineCheckTest, RejectsChoiceDefaultsOutsideChoices) {
    constexpr auto scalar = parse_and_check_spec<R"(
        _Options
          --channel=[dev|prod]  Release channel. [default: stage]
    )">();

    ASSERT_FALSE(scalar.has_value());
    EXPECT_EQ(scalar.error().error_message(), "invalid default value");

    constexpr auto repeat = parse_and_check_spec<R"(
        _Options
          --channel=[dev|prod]+  Release channel. [default: dev,bad]
    )">();

    ASSERT_FALSE(repeat.has_value());
    EXPECT_EQ(repeat.error().error_message(), "invalid default value");

    constexpr auto comma_scalar = parse_and_check_spec<R"(
        _Options
          --channel=[dev|prod]  Release channel. [default: dev,prod]
    )">();

    ASSERT_FALSE(comma_scalar.has_value());
    EXPECT_EQ(comma_scalar.error().error_message(), "invalid default value");
}

TEST(CmdlineCheckTest, RejectsImplicitNoOptionNameDuplicates) {
    constexpr auto explicit_no = parse_and_check_spec<R"(
        _Options
          --feature>     Toggleable feature.
          --no-feature   Explicit negative form.
    )">();

    ASSERT_FALSE(explicit_no.has_value());
    EXPECT_EQ(explicit_no.error().error_message(), "duplicate option name");

    constexpr auto implicit_no = parse_and_check_spec<R"(
        _Options
          --no-feature   Explicit negative form.
          --feature>     Toggleable feature.
    )">();

    ASSERT_FALSE(implicit_no.has_value());
    EXPECT_EQ(implicit_no.error().error_message(), "duplicate option name");
}

TEST(CmdlineCheckTest, RejectsDuplicateArgumentNames) {
    // This one matters more than the other uncovered error types: two
    // positionals sharing a name means arg<"input">() binds to whichever the
    // lookup reaches first, so the program reads the wrong value.
    constexpr auto duplicate = parse_and_check_spec<R"(
        _Arguments
          <input>  First.
          <input>  Second.
    )">();

    ASSERT_FALSE(duplicate.has_value());
    EXPECT_EQ(duplicate.error().error_message(), "duplicate argument name");

    // A positional and an option may share a name, since the accessors for the
    // two are spelled differently and cannot collide.
    constexpr auto across_kinds = parse_and_check_spec<R"(
        _Arguments
          <config>  A path.

        _Options
          --config=  A path.
    )">();
    EXPECT_TRUE(across_kinds.has_value());
}

TEST(CmdlineParserTest, ReportsMalformedDeclarationsByKind) {
    // Each of these error types had no test, so any of them could have been
    // reporting a different failure than its name claims.
    constexpr auto no_arg_name = parse_spec<"<>">();
    ASSERT_FALSE(no_arg_name.has_value());
    EXPECT_EQ(no_arg_name.error().error_message(), "expected argument name");

    constexpr auto no_arg_close = parse_spec<"<input">();
    ASSERT_FALSE(no_arg_close.has_value());
    EXPECT_EQ(no_arg_close.error().error_message(), "expected '>'");

    constexpr auto no_arg_type = parse_spec<"<input:>">();
    ASSERT_FALSE(no_arg_type.has_value());
    EXPECT_EQ(no_arg_type.error().error_message(), "expected type name");

    constexpr auto no_opt_name = parse_spec<"--=value">();
    ASSERT_FALSE(no_opt_name.has_value());
    EXPECT_EQ(no_opt_name.error().error_message(), "expected option name");

    constexpr auto no_value_close = parse_spec<"--out=<path">();
    ASSERT_FALSE(no_value_close.has_value());
    EXPECT_EQ(no_value_close.error().error_message(), "expected '>'");

    constexpr auto no_choice_close = parse_spec<"--mode=[a|b">();
    ASSERT_FALSE(no_choice_close.has_value());
    EXPECT_EQ(no_choice_close.error().error_message(), "expected ']'");

    constexpr auto bad_value_spec = parse_spec<"--out=(path)">();
    ASSERT_FALSE(bad_value_spec.has_value());
    EXPECT_EQ(
        bad_value_spec.error().error_message(),
        "expected '<type>' or '[choices]'");

    constexpr auto no_option = parse_spec<"-">();
    ASSERT_FALSE(no_option.has_value());
    EXPECT_EQ(no_option.error().error_message(), "expected short option");
}

TEST(CmdlineParserTest, KeepsStringOptionDescriptionAfterEquals) {
    constexpr auto spec = parse_spec<R"(
        _Options
          --token=  Access token.
    )">();

    ASSERT_TRUE(spec.has_value());
    EXPECT_TRUE(spec->opts[0].takes_value);
    EXPECT_EQ(spec->opts[0].value_type, ValueType::kString);
    EXPECT_EQ(spec->opts[0].description.view(spec->source), "Access token.");
}

// Duplicate detection walks the long names in fingerprint order, and an option
// with no long name has no fingerprint to sort by. Leaving such an option in
// that order would end the walk early, hiding every duplicate declared after
// it.
TEST(CmdlineParserTest, FindsDuplicatesPastAShortOnlyOption) {
    constexpr auto after_short = parse_and_check_spec<R"(
        _Options
          -a=          Short only, so no long name.
          -b=          Short only as well.
          --repeated=  One.
          --repeated=  The same again.
    )">();
    ASSERT_FALSE(after_short.has_value());
    EXPECT_EQ(after_short.error().error_message(), "duplicate option name");

    // The same for a negative form, which is searched for among long names.
    constexpr auto negated = parse_and_check_spec<R"(
        _Options
          -c=           Short only.
          -d=           Short only as well.
          --feature>    Toggleable.
          --no-feature  Declared negative form.
    )">();
    ASSERT_FALSE(negated.has_value());
    EXPECT_EQ(negated.error().error_message(), "duplicate option name");

    // A short-only option among unique long names is still accepted.
    constexpr auto fine = parse_and_check_spec<R"(
        _Options
          -e=        Short only.
          -f=        Short only as well.
          --first=   One.
          --second=  Another.
    )">();
    EXPECT_TRUE(fine.has_value());
}

// Option names are compared through an integer fingerprint of their length and
// their first and last byte, so text is only compared for a pair that
// fingerprint alike. Names that fingerprint alike without being equal are the
// case that would turn into a false duplicate.
TEST(CmdlineParserTest, DistinguishesNamesThatFingerprintAlike) {
    // Same length, same first byte, same last byte, different in the middle.
    constexpr auto twins = parse_and_check_spec<R"(
        _Options
          --axb=  One.
          --ayb=  Another.
          --azb=  A third.
    )">();
    EXPECT_TRUE(twins.has_value());

    // Single-character short names that differ only in case.
    constexpr auto cased = parse_and_check_spec<R"(
        _Options
          -a=  Lower.
          -A=  Upper.
    )">();
    EXPECT_TRUE(cased.has_value());

    // A real duplicate among names that all fingerprint alike is still caught.
    constexpr auto repeated = parse_and_check_spec<R"(
        _Options
          --axb=  One.
          --ayb=  Another.
          --axb=  Repeated.
    )">();
    ASSERT_FALSE(repeated.has_value());
    EXPECT_EQ(repeated.error().error_message(), "duplicate option name");

    // A negative form is fingerprinted from the name it negates, so a collision
    // with a declared long name has to survive the same prefilter.
    constexpr auto negated = parse_and_check_spec<R"(
        _Options
          --watch>    Watch files.
          --no-watch  Explicitly declared.
    )">();
    ASSERT_FALSE(negated.has_value());
    EXPECT_EQ(negated.error().error_message(), "duplicate option name");
}

// A written `<type>` is the only syntax that sets an option's value name, which
// is what lets usage style an option's value under its type name. Every option
// shape appears here, since one that set a value name without a `<type>`, or a
// typed one that left it empty, would break that.
TEST(CmdlineParserTest, ValueNamesAppearExactlyOnTypedOptions) {
    constexpr auto spec = parse_spec<R"(
        _Options
          --typed=<int>        A written type.
          --plain=             An untyped value.
          --mode=[fast|slow]   A choice list.
          --repeat=<name>+     A repeated typed value.
          --first=<id><        A first-only typed value.
          --last=<path>>       A last-only typed value.
          --toggle/-t          A switch with no value.
          --verbose/-v+        A counting switch.
          --watch>             A toggleable switch.
    )">();

    static_assert(parse_spec<R"(
        _Options
          --typed=<int>       A written type.
          --plain=            An untyped value.
          --mode=[fast|slow]  A choice list.
          --toggle/-t         A switch with no value.
    )">()
                      ->value_names_agree_with_types());

    ASSERT_TRUE(spec.has_value());
    EXPECT_TRUE(spec->value_names_agree_with_types());
    // A written type reads back, and every shape without one reports the
    // default, whatever its repeat marker.
    EXPECT_EQ(spec->opt_type_name(0), "int");             // --typed=<int>
    EXPECT_EQ(spec->opt_type_name(3), "name");            // --repeat=<name>+
    EXPECT_EQ(spec->opt_type_name(5), "path");            // --last=<path>>
    EXPECT_EQ(spec->opt_type_name(1), kDefaultTypeName);  // --plain=
    EXPECT_EQ(spec->opt_type_name(2), kDefaultTypeName);  // --mode=[fast|slow]
    EXPECT_EQ(spec->opt_type_name(6), kDefaultTypeName);  // --toggle/-t
    EXPECT_EQ(spec->opt_type_name(8), kDefaultTypeName);  // --watch>
}

}  // namespace

}  // namespace cmd
