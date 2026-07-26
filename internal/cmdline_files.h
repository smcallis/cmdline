#pragma once

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdio>
#include <memory>
#include <optional>
#include <ranges>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include "cmdline_error.h"

// Defines runtime file helpers used by argv parsing. Response file expansion
// follows GCC semantics: an argv token starting with '@' is replaced by tokens
// read from that file, nested response files are expanded recursively, and an
// unreadable file leaves the original token unchanged.

namespace cmd::internal {

// Stores one argv token after response-file expansion.
struct ResponseToken {
    std::string value      = {};
    ValueLocation location = {};
};

// Tracks the current source position while tokenizing a response file.
struct ResponseCursor {
    std::string_view source;
    std::string_view name;
    size_t offset                                  = 0;
    size_t line                                    = 1;
    size_t column                                  = 0;
    size_t start                                   = 0;
    std::shared_ptr<const std::string> cached_line = {};

    // Returns whether all source text has been consumed.
    bool done() const { return offset >= source.size(); }

    // Returns the current source character, or '\0' at end of file.
    char peek() const {
        if (done()) {
            return '\0';
        }
        return source[offset];
    }

    // Returns the current line, shared across every token on it. Building it
    // once per line rather than once per token is what keeps a file holding
    // thousands of tokens on one line from costing quadratic time and memory.
    std::shared_ptr<const std::string> shared_line() {
        if (cached_line == nullptr) {
            size_t end = source.find('\n', start);
            if (end == std::string_view::npos) {
                end = source.size();
            }

            if (end > start && source[end - 1] == '\r') {
                --end;
            }
            cached_line = std::make_shared<const std::string>(
                source.substr(start, end - start));
        }
        return cached_line;
    }

    // Advances the cursor by one character while tracking line and column.
    char take() {
        char ch = peek();
        if (done()) {
            return '\0';
        }

        ++offset;
        if (ch == '\n') {
            ++line;
            column      = 0;
            start       = offset;
            cached_line = nullptr;
        } else {
            ++column;
        }
        return ch;
    }
};

// Returns true when a response file character separates tokens.
inline bool is_response_space(char ch) {
    return ch == ' ' || ch == '\t' || ch == '\n' || ch == '\r' || ch == '\v' ||
           ch == '\f';
}

// Reports one response-file read. `consumed` counts the bytes taken from the
// file even when `text` is empty, so a caller can charge work that produced
// nothing.
struct ResponseRead {
    std::optional<std::string> text = {};
    size_t consumed                 = 0;
};

// Reads a response file, or returns empty when it is unreadable, is not a
// regular file, or runs past `budget` bytes.
//
// The path is attacker-controlled in any program that accepts untrusted
// arguments, so the descriptor is opened without blocking and its type is
// checked before a single byte is read. A FIFO would otherwise wait forever for
// a writer, and a character device such as /dev/zero would never reach an end.
inline ResponseRead read_response_file(std::string_view path, size_t budget) {
    ResponseRead result;
    const std::string filename(path);
    const int descriptor =
        ::open(filename.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    if (descriptor < 0) {
        return result;
    }

    struct stat info = {};
    if (::fstat(descriptor, &info) != 0 || !S_ISREG(info.st_mode)) {
        ::close(descriptor);
        return result;
    }

    // One byte past the budget is read so that a file which does not fit can be
    // told apart from one that exactly fills it. An over-budget file is
    // reported as unreadable, which leaves the token in place for the parser to
    // complain about rather than dropping part of a value on the floor.
    std::string text;
    std::array<char, 4096> buffer{};
    bool ok = true;
    while (text.size() <= budget) {
        const size_t want   = std::min(buffer.size(), budget + 1 - text.size());
        const ssize_t count = ::read(descriptor, buffer.data(), want);
        if (count < 0) {
            ok = errno == EINTR;
            if (!ok) {
                break;
            }
            continue;
        }

        if (count == 0) {
            break;
        }
        text.append(buffer.data(), static_cast<size_t>(count));
    }

    ::close(descriptor);

    // Consumption is reported even when the read is rejected. A rejected read
    // still cost the time to perform, so leaving it uncharged would let a
    // caller repeat it until some other limit happened to bite.
    result.consumed = text.size();
    if (ok && text.size() <= budget) {
        result.text = std::move(text);
    }
    return result;
}

// Skips whitespace between response file tokens.
inline void skip_response_space(ResponseCursor& cursor) {
    while (!cursor.done() && is_response_space(cursor.peek())) {
        cursor.take();
    }
}

// Parses one response-file token using GCC-style quote and backslash rules.
inline std::optional<ResponseToken> parse_response_token(
    ResponseCursor& cursor) {
    skip_response_space(cursor);
    if (cursor.done()) {
        return {};
    }

    ResponseToken token{
        .location = ValueLocation::response_file(
            cursor.name, cursor.line, cursor.shared_line(), cursor.column),
    };
    while (!cursor.done()) {
        char ch = cursor.peek();
        if (is_response_space(ch)) {
            break;
        }

        if (ch == '\'' || ch == '"') {
            char quote = cursor.take();
            while (!cursor.done()) {
                ch = cursor.take();
                if (ch == quote) {
                    break;
                }

                if (ch == '\\' && !cursor.done()) {
                    ch = cursor.take();
                }
                token.value.push_back(ch);
            }
            continue;
        }

        ch = cursor.take();
        if (ch == '\\' && !cursor.done()) {
            ch = cursor.take();
        }
        token.value.push_back(ch);
    }
    return token;
}

inline constexpr int kMaxResponseDepth = 32;

// Bounds expansion along the three axes it can grow on. Each one is needed:
// depth alone does not stop a file that includes two others that each include
// two more, the token count does not stop a tree whose leaves are empty files
// and so emit nothing, and neither one stops a single unbounded read.
inline constexpr size_t kMaxResponseTokens = 1u << 16;
inline constexpr size_t kMaxResponseFiles  = 1u << 12;
inline constexpr size_t kMaxResponseBytes  = 1u << 24;

// Carries expansion state so recursion can see what is already open. Files on
// the current include chain are tracked by the path as written, which catches
// the self-reference and mutual-recursion cases that would otherwise never
// terminate.
struct ResponseExpansion {
    std::vector<ResponseToken> output;
    std::vector<std::string> open;
    size_t files    = 0;
    size_t bytes    = 0;
    bool terminated = false;

    // Returns whether a path is already being expanded further up the chain.
    bool is_open(std::string_view path) const {
        return std::ranges::find(open, path) != open.end();
    }

    // Returns whether expansion may continue. Counting files as well as tokens
    // is what bounds the work rather than only the result, since an expansion
    // that produces nothing still costs a read.
    bool has_room() const {
        return output.size() < kMaxResponseTokens &&
               files < kMaxResponseFiles && bytes < kMaxResponseBytes;
    }

    // Returns how many more bytes may be read.
    // Saturates rather than wrapping, because a rejected read is charged its
    // full size and can push the total one byte past the cap.
    size_t byte_budget() const {
        return bytes < kMaxResponseBytes ? kMaxResponseBytes - bytes : 0;
    }
};

// Expands one token, recursing into response files when the token starts '@'.
inline void append_expanded_response_token(
    ResponseExpansion& state, ResponseToken token, int depth);

// Tokenizes and expands a response file's contents.
inline void append_response_file_tokens(
    ResponseExpansion& state, std::string_view name, std::string_view text,
    int depth) {
    ResponseCursor cursor{
        .source = text,
        .name   = name,
    };

    // Room is rechecked per token rather than per file so the budget caps the
    // total instead of being overshot by whatever the last file contained.
    while (state.has_room()) {
        std::optional<ResponseToken> token = parse_response_token(cursor);
        if (!token) {
            break;
        }

        append_expanded_response_token(state, std::move(*token), depth + 1);
    }
}

// Expands one token, recursing into response files when the token starts '@'.
// A token that cannot be expanded, whether the file is missing, already open,
// or past a limit, is kept verbatim so the parser reports it instead of the
// expansion failing silently.
inline void append_expanded_response_token(
    ResponseExpansion& state, ResponseToken token, int depth) {
    // Everything after "--" is a positional value, so a token that looks like a
    // response file past that point is left alone. This is also the only way to
    // pass a literal '@name' argument when a file of that name exists.
    if (token.value == "--") {
        state.terminated = true;
    }

    if (!state.terminated && depth <= kMaxResponseDepth && state.has_room() &&
        token.value.starts_with('@')) {
        std::string_view path(token.value);
        path.remove_prefix(1);
        if (!state.is_open(path)) {
            // The read is charged to the budget whether or not it yields any
            // tokens, so a tree of empty files cannot expand for free.
            ++state.files;
            ResponseRead read = read_response_file(path, state.byte_budget());
            state.bytes += read.consumed;
            if (read.text) {
                state.open.emplace_back(path);
                append_response_file_tokens(state, path, *read.text, depth);
                state.open.pop_back();
                return;
            }
        }
    }

    state.output.push_back(std::move(token));
}

// Expands an argv array into owned tokens, preserving argv[0] as the program.
inline std::vector<ResponseToken> expand_response_files(
    int argc, const char* const argv[]) {
    ResponseExpansion state;
    if (argc <= 0 || argv == nullptr) {
        return std::move(state.output);
    }

    state.output.reserve(static_cast<size_t>(argc));
    for (int index = 0; index < argc; ++index) {
        // Slot zero always yields a token, even when it is null, because the
        // matcher identifies user arguments by starting past it. Dropping it
        // would shift every later token down and silently discard the first
        // real argument, and execve permits a null argv[0].
        if (argv[index] == nullptr && index != 0) {
            continue;
        }

        ResponseToken token{
            .value    = argv[index] == nullptr ? "" : argv[index],
            .location = ValueLocation::argv(static_cast<size_t>(index)),
        };

        if (index == 0) {
            state.output.push_back(std::move(token));
        } else {
            append_expanded_response_token(state, std::move(token), 0);
        }
    }
    return std::move(state.output);
}

}  // namespace cmd::internal
