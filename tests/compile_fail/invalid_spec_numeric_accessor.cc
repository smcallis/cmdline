#include <cstdint>

#include "cmdline.h"

// An invalid spec reports itself once. Reading accessors into numeric types
// must not pile cascaded conversion errors on top of that one diagnostic.
int main(int argc, const char* argv[]) {
    auto cmdline = cmd::parse_cmdline<R"(
        _Options
          --format=[json|]  This choice list is intentionally invalid.
    )">(argc, argv);

    uint64_t jobs = cmdline.opt<"--jobs">();
    double rate   = cmdline.opt<"--rate">();
    size_t size   = cmdline.opt<"--size">();
    return static_cast<int>(jobs + rate + size);
}
