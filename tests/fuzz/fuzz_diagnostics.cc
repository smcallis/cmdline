#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "fuzz_oracles.h"
#include "internal/cmdline_print.h"

// Fuzzes the diagnostic text pipeline: UTF-8 measurement, context trimming, and
// argv token quoting.
//
// These entry points all take attacker-controlled bytes and turn them into text
// whose column math has to stay consistent, so the checks below assert the
// properties the callers rely on rather than only looking for crashes. A crash
// is the least likely way any of this fails.

namespace {

using namespace cmd;
using namespace cmd::internal;

using namespace cmd_fuzz;

// Checks the properties trim_cmdline_context promises its caller.
void check_trim(std::string line, size_t column) {
    const bool input_was_valid = well_formed_utf8(line);

    // Trimming is only asked to keep a caret aligned, not to repair one the
    // caller placed mid-character. make_cmdline_context always supplies an
    // aligned column, so that is the contract worth holding it to.
    const bool input_was_aligned = is_utf8_boundary(line, column);

    CmdlineContext context;
    context.line   = std::move(line);
    context.column = column;
    context        = trim_cmdline_context(std::move(context));

    // The window exists to bound what reaches a terminal, so exceeding it
    // defeats the whole point of trimming.
    require(context.line.size() <= kContextSize, "trimmed line within budget");

    // The caret is rendered by padding to this offset, so it has to name a
    // position inside the line.
    require(context.column <= context.line.size(), "caret within line");

    // The boundary and preservation checks only mean anything when the input
    // was decodable to begin with. A caret pointing at a stray continuation
    // byte that the caller supplied is not the trimmer's doing.
    if (input_was_valid) {
        require(
            well_formed_utf8(context.line), "trimming preserves valid UTF-8");
        if (input_was_aligned) {
            require(
                is_utf8_boundary(context.line, context.column),
                "caret stays on a character boundary");
        }
    }
}

// Checks that quoting keeps its offset mapping inside the text it produced.
void check_quote(std::string_view token, size_t offset) {
    const QuotedArgvToken quoted = quote_cmdline_token(token, offset);
    require(quoted.offset <= quoted.text.size(), "quoted offset within text");

    // Anything that moves the cursor breaks every column computed downstream.
    // Checked against byte patterns rather than through the library's own
    // decoder, so a decoder that mis-classifies a control cannot make this
    // agree with it.
    require(
        !has_stray_control(quoted.text),
        "quoted text has no control code points");

    // Every byte that decodes to nothing is escaped, so the result is decodable
    // however undecodable the token was.
    require(well_formed_utf8(quoted.text), "quoted text is valid UTF-8");

    // Staying in bounds is not what the offset is for. It exists so a caret
    // lands on the same character the caller pointed at, and the only way to
    // know it still does is to look at that character.
    //
    // Only an aligned offset names a character. Every real caller derives one
    // from an ASCII delimiter such as '=', so an offset pointing into the
    // middle of a sequence is not a position this has to preserve.
    if (offset < token.size() && is_utf8_boundary(token, offset)) {
        size_t next         = offset;
        const char32_t code = decode_utf8(token, next);

        // A character that is escaped or quoted does not survive byte for byte,
        // and the offset names the start of what replaced it. Escaping is what
        // a control code point gets, and also what a byte gets when no valid
        // sequence starts at it.
        const bool escaped =
            is_control_code_point(code) || !sequence_is_valid_at(token, offset);
        if (escaped) {
            require(
                quoted.offset < quoted.text.size(),
                "escaped offset names a character");
            require(
                quoted.text[quoted.offset] == '\\',
                "escaped offset names its escape");
        } else if (code != U'\'') {
            require(
                quoted.offset < quoted.text.size(),
                "quoted offset names a character");
            require(
                quoted.text[quoted.offset] == token[offset],
                "quoted offset names the same character");
        }
    }

    // An offset at or past the end names the end, which is how a caret is
    // placed after the last character of a token.
    if (offset >= token.size()) {
        const size_t closing = needs_cmdline_quote(token) ? 1 : 0;
        require(
            quoted.offset == quoted.text.size() - closing,
            "end offset names the end");
    }
}

// Checks that decoding always advances and never reads past the end.
void check_decode(std::string_view text) {
    size_t offset = 0;
    while (offset < text.size()) {
        const size_t before = offset;
        const char32_t code = decode_utf8(text, offset);
        require(offset > before, "decode advances");
        require(offset <= text.size(), "decode stays in bounds");
        require(code_point_width(code) <= 2, "width is at most two columns");
    }

    // Width is a sum of per-code-point widths, so it cannot exceed two columns
    // per byte no matter how malformed the input is.
    require(display_width(text) <= 2 * text.size(), "width bounded by length");
}

}  // namespace

extern "C" int LLVMFuzzerTestOneInput(const uint8_t* data, size_t size) {
    if (size < 2) {
        return 0;
    }

    // The first byte picks a caret position spread across the input so the
    // trim window opens at every alignment relative to a character boundary.
    //
    // The range runs one past the end on purpose. Scaling into [0, size) never
    // produced an offset at or beyond the end, so the branches that place a
    // caret after the last character were never reached, and those are exactly
    // the ones that report a value the command line stopped short of.
    const size_t selector = data[0];
    std::string_view text(reinterpret_cast<const char*>(data) + 1, size - 1);
    const size_t offset = selector * (text.size() + 1) / 256;

    check_decode(text);
    check_quote(text, offset);
    check_trim(std::string(text), offset);
    return 0;
}
