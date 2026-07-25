#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

#include "internal/cmdline_files.h"

// Fuzzes response-file tokenizing, which reads whole files of attacker-supplied
// bytes under GCC quoting and backslash rules.
//
// Expansion itself needs a real directory tree, so its bounds are covered by
// targeted tests instead. What is fuzzed here is the byte-level cursor, whose
// line and column tracking feeds every diagnostic that points into a response
// file.

namespace {

using namespace cmd::internal;

// Aborts when a claimed invariant does not hold.
void require(bool ok, const char* what) {
    if (!ok) {
        std::fprintf(stderr, "invariant failed: %s\n", what);
        __builtin_trap();
    }
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size > 65536) {
        return 0;
    }

    std::string_view text(reinterpret_cast<const char*>(data), size);
    ResponseCursor cursor{.source = text, .name = "fuzz.rsp"};

    size_t produced = 0;
    while (std::optional<ResponseToken> token = parse_response_token(cursor)) {
        ++produced;

        // A token can never claim more bytes than the file holds, and the
        // location it carries is what diagnostics later index into.
        require(cursor.offset <= text.size(), "cursor stays in bounds");
        require(token->location.source_row >= 1, "rows are one-based");
        require(
            token->location.source_column <= text.size(),
            "column within source");

        // Escaping and quoting only ever remove characters.
        require(
            token->value.size() <= text.size(), "token no larger than input");

        // Tokens are whitespace-separated, so no more can exist than bytes.
        require(produced <= text.size() + 1, "token count bounded by input");
    }

    require(cursor.done(), "tokenizing consumes the whole source");
    return 0;
}
