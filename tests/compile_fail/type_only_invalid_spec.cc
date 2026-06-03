#include "cmdline.h"

using BadSpec = cmd::Cmdline<R"(
    _Options
      --bad?  This option name is intentionally invalid.
)">;
