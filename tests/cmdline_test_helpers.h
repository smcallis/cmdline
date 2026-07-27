#pragma once

#include <cstddef>
#include <cstdlib>
#include <string>
#include <string_view>

// Provides shared test-only helpers for environment management and usage-text
// assertions.

// Spells `constexpr` on a test value type's parse() only where the return type
// allows it. Below C++23 the expected polyfill is not a literal type, so a
// constexpr function returning one is ill-formed rather than merely never
// constant, and those tests fall back to runtime default checking.
#if defined(CMDLINE_HAS_STD_EXPECTED)
#define CMDLINE_TEST_CONSTEXPR_PARSE constexpr
#else
#define CMDLINE_TEST_CONSTEXPR_PARSE
#endif

namespace cmd_test {

// The spec both test files exercise. One copy keeps the two files asserting
// against the same declarations, which matters because an option count can
// agree across two specs whose options differ.
//
// The environment name is deliberately namespaced. A spec naming something like
// SYNC_CONFIG would let a variable that happens to be set in the developer's
// shell change what the tests measure.
inline constexpr char kCanonicalSpec[] = R"(
    sync files.

    _Arguments
      <source:path>       Source path.
      <destination:path>  Destination path.
      <include:path>+     Extra include paths.

    _Options
      --config/-c=<path>        Config file. [env: CMDLINE_TEST_CONFIG]
      --format/-f=[json|yaml]   Output format. [default: json]
      --profile=<name>          Named profile.
      --tag/-t=<name>+          Repeatable tags.
      --dry-run                 Validate without copying.
      --quiet                   Quiet flag. [hidden]
      --feature>                Toggleable feature flag.
      --cache=<path>>           Last cache path wins.
      --first=<name><           First profile wins.
      --token=                  Access token. [required]
      --verbose/-v+             Increase verbosity.
      --old-token=              Old token.
)";

struct SavedEnv {
    std::string name;
    bool had_value = false;
    std::string saved_value;

    explicit SavedEnv(const char* env_name) : name(env_name) {
        const char* current = std::getenv(name.c_str());
        had_value           = current != nullptr;
        if (had_value) {
            saved_value = current;
        }
    }

    SavedEnv(const SavedEnv&)            = delete;
    SavedEnv& operator=(const SavedEnv&) = delete;
    SavedEnv(SavedEnv&&)                 = delete;
    SavedEnv& operator=(SavedEnv&&)      = delete;

    ~SavedEnv() {
        if (!had_value) {
            unsetenv(name.c_str());
        } else {
            setenv(name.c_str(), saved_value.c_str(), 1);
        }
    }
};

struct SavedColorEnv {
    SavedEnv no_color{"NO_COLOR"};
    SavedEnv force_color{"FORCE_COLOR"};

    void clear() const {
        unsetenv("NO_COLOR");
        unsetenv("FORCE_COLOR");
    }

    void force_color_output() const { setenv("FORCE_COLOR", "1", 1); }
};

// Returns how many spaces precede the "^--" caret marker on its line in a
// rendered diagnostic, which is where a reader sees it line up under the
// offending token. Returns npos when there is no caret.
constexpr size_t caret_pad(std::string_view text) {
    const size_t caret = text.find("^--");
    if (caret == std::string_view::npos) {
        return std::string_view::npos;
    }

    const size_t line = text.rfind('\n', caret);
    return caret - (line == std::string_view::npos ? 0 : line + 1);
}

inline std::string strip_ansi(std::string_view text) {
    std::string output;
    for (size_t i = 0; i < text.size();) {
        if (text[i] == '\x1b' && i + 1 < text.size() && text[i + 1] == '[') {
            i += 2;
            while (i < text.size() && (text[i] < '@' || text[i] > '~')) {
                ++i;
            }
            if (i < text.size()) {
                ++i;
            }
            continue;
        }

        output.push_back(text[i]);
        ++i;
    }
    return output;
}

}  // namespace cmd_test
