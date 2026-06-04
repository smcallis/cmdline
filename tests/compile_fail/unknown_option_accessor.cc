#include "cmdline.h"

int main() {
    const char* argv[] = {"tool"};
    auto parsed        = cmd::parse_cmdline<R"(
        _Options
          --name=  Name.
    )">(1, argv);

    (void)parsed.opt<"--missing">();
}
