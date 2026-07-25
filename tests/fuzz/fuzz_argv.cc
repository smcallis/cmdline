#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "cmdline.h"

// Fuzzes a full parse against a spec exercising every option shape, using the
// public entry point that returns errors instead of exiting.
//
// The fuzzer input is split on NUL into argv tokens, which lets libFuzzer reach
// token sequences no hand-written test would think to try. Accessors are read
// on success so that materialization runs too, not just token matching.

namespace {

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

    auto parsed = cmd::try_parse_cmdline<kSpec>(
        static_cast<int>(argv.size()), argv.data());
    if (!parsed) {
        // Formatting runs on the error path and is where attacker bytes are
        // turned back into text, so it needs to be exercised too.
        (void)cmd::cmdline_error_message(parsed.error());
        return 0;
    }

    (void)parsed->arg<"first">();
    (void)parsed->arg<"rest">();
    (void)parsed->opt<"--config">();
    (void)parsed->opt<"--mode">();
    (void)parsed->opt<"--tag">();
    (void)parsed->opt<"--count">();
    (void)parsed->opt<"--cache">();
    (void)parsed->opt<"--first">();
    (void)parsed->opt<"--dry-run">();
    (void)parsed->opt<"--watch">();
    (void)parsed->opt<"-v">();
    (void)parsed->set<"--config">();
    return 0;
}
