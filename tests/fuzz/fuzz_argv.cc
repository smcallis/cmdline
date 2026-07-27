#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

#include "cmdline.h"
#include "fuzz_oracles.h"
#include "internal/cmdline_print.h"

// Fuzzes a full parse against a spec exercising every option shape, using the
// public entry point that returns errors instead of exiting.
//
// The fuzzer input is split on NUL into argv tokens, which lets libFuzzer reach
// token sequences no hand-written test would think to try. Accessors are read
// on success so that materialization runs too, not just token matching.
//
// The error path matters as much as the success path: rendering a diagnostic is
// where attacker bytes are turned back into terminal text and where the caret
// arithmetic runs, so what that produces is checked rather than discarded.

namespace {

using namespace cmd::internal;

using namespace cmd_fuzz;

// Checks what a rendered diagnostic promises whoever prints it.
void check_diagnostic(
    const cmd::CmdlineError& error, int argc, const char* const argv[]) {
    // Nothing reaching a terminal may carry an escape sequence, whichever
    // token it came from.
    const std::string message = cmd::cmdline_error_message(error);
    require(!has_stray_control(message), "message escapes control bytes");

    const std::string rendered =
        cmd::format_cmdline_error(error, argc, argv, {}, nullptr);
    require(!has_stray_control(rendered), "diagnostic escapes control bytes");

    // The caret is drawn by padding to a column, so a context line that does
    // not contain its own caret column would put it somewhere arbitrary.
    const CmdlineContext context = make_cmdline_context(error, argc, argv);
    require(context.column <= context.line.size(), "caret within context");
    require(context.line.size() <= kContextSize, "context within budget");

    // Escaping replaces every byte standing outside a UTF-8 sequence, so the
    // rendered line decodes whatever the caller passed, and a caret in it
    // always names a whole character rather than the middle of one.
    require(well_formed_utf8(context.line), "context line is valid UTF-8");
    require(
        is_utf8_boundary(context.line, context.column),
        "caret on a character boundary");
}

constexpr char kSpec[] = R"(
    _Arguments
      <first>          First value.
      <rest:int>*      Trailing numbers.

    _Options
      --config/-c=     Config path.
      --mode=[a|b|c]   Mode. [default: a]
      --tag=<name>+    Repeatable tags.
      --count=<int>    A number. [env: FUZZ_COUNT]
      --cache=<name>>  Last wins.
      --first=<name><  First wins.
      --dry-run        A switch.
      --watch>         Toggleable switch.
      --verbose/-v+    Counting switch.
)";

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    // Very long inputs only slow the fuzzer down without reaching new states.
    if (size > 4096) {
        return 0;
    }

    // The spec declares an environment fallback, which stays unexercised while
    // the variable is unset. A value the parser rejects is the interesting one,
    // since it reaches the warning path rather than the accepting one.
    static const int env = setenv("FUZZ_COUNT", "not-a-number", 1);
    (void)env;

    std::vector<std::string> owned{"fuzz"};
    std::string current;
    for (size_t index = 0; index < size; ++index) {
        if (data[index] == '\0') {
            owned.push_back(std::move(current));
            current.clear();
        } else {
            current.push_back(static_cast<char>(data[index]));
        }
    }
    owned.push_back(std::move(current));

    std::vector<const char*> argv;
    argv.reserve(owned.size());
    for (const std::string& token : owned) {
        argv.push_back(token.c_str());
    }

    const int argc = static_cast<int>(argv.size());
    auto parsed    = cmd::try_parse_cmdline<kSpec>(argc, argv.data());
    if (!parsed) {
        check_diagnostic(parsed.error(), argc, argv.data());
        return 0;
    }

    // Help is an escape hatch that skips materialization, so the accessors
    // below are outside its contract.
    if (parsed->help_requested()) {
        return 0;
    }

    // Reading every accessor forces materialization rather than only token
    // matching, and the results have to agree with what was matched.
    (void)parsed->arg<"first">();
    (void)parsed->arg<"rest">();
    (void)parsed->opt<"--config">();
    (void)parsed->opt<"--tag">();
    (void)parsed->opt<"--count">();
    (void)parsed->opt<"--cache">();
    (void)parsed->opt<"--first">();
    (void)parsed->opt<"--dry-run">();
    (void)parsed->opt<"--watch">();

    // A choice option can only hold a value the spec listed. Reaching this
    // point with anything else means validation was skipped on some path.
    const std::string& mode = parsed->opt<"--mode">();
    require(
        mode == "a" || mode == "b" || mode == "c", "choice value was declared");

    // A counting switch cannot go backwards, and the two spellings of one
    // option name the same stored value.
    require(parsed->opt<"-v">() >= 0, "counts are not negative");
    require(
        parsed->opt<"-v">() == parsed->opt<"--verbose">(),
        "both spellings share one value");
    require(
        parsed->set<"--config">() == parsed->set<"-c">(),
        "both spellings share one set state");

    // Warnings are for values that were ignored, so a successful parse must
    // still be able to render each one.
    for (const cmd::CmdlineError& warning : parsed->warnings()) {
        require(
            !has_stray_control(cmd::cmdline_error_message(warning)),
            "warning escapes control bytes");
    }
    return 0;
}
