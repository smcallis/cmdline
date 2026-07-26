#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <vector>

#include "cmdline.h"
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

// Aborts when a claimed invariant does not hold. Assert is not used because the
// fuzzer should fail identically in optimized builds.
void require(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "invariant failed: %s\n", what);
        __builtin_trap();
    }
}

// Returns whether text decodes as UTF-8 with no truncated or stray sequences.
bool well_formed_utf8(std::string_view text) {
    size_t offset = 0;
    while (offset < text.size()) {
        if ((static_cast<unsigned char>(text[offset]) & 0xC0) == 0x80) {
            return false;
        }

        const size_t length = utf8_valid_sequence(text, offset);
        if (length == 1 && utf8_sequence_length(
                               static_cast<unsigned char>(text[offset])) != 1) {
            return false;
        }
        offset += length;
    }
    return true;
}

// Returns whether text carries anything a terminal would act on.
//
// The patterns are matched directly rather than by calling the library's
// decoder, so this cannot agree with a bug in it. A byte below 0x20 or 0x7F is
// always standalone, since UTF-8 continuation bytes start at 0x80. A C1 control
// written as its two-byte encoding is matched as that pair, which is the
// spelling a terminal in UTF-8 mode actually acts on.
bool has_stray_control(std::string_view text) {
    for (size_t index = 0; index < text.size(); ++index) {
        const unsigned char byte = static_cast<unsigned char>(text[index]);
        if (byte == '\n') {
            continue;
        }

        if (byte < 0x20 || byte == 0x7F) {
            return true;
        }

        if (byte == 0xC2 && index + 1 < text.size()) {
            const unsigned char next =
                static_cast<unsigned char>(text[index + 1]);
            if (next >= 0x80 && next <= 0x9F) {
                return true;
            }
        }
    }
    return false;
}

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

    // Alignment only means anything when the tokens decoded to begin with. A
    // caret pointing at a stray continuation byte the caller passed is naming
    // the byte that is actually there, which is the best answer available.
    if (well_formed_utf8(context.line)) {
        require(
            is_utf8_boundary(context.line, context.column),
            "caret on a character boundary");
    }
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
