#include "cmdline.h"

// An accessor that is nothing but dashes leaves an empty name once the prefix
// is stripped. That used to compare equal to every option lacking that spelling
// and bind to an unrelated one, so it has to be rejected like any other
// misspelling.
int main(int argc, const char* argv[]) {
    auto cmdline = cmd::parse_cmdline<R"(
        _Options
          -q      Short-only switch.
          --loud  Long-only switch.
    )">(argc, argv);

    return cmdline.opt<"--">() ? 1 : 0;
}
