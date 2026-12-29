#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace splitter {

struct Span {
    std::size_t start;
    std::size_t length;
};

// Defaults are also hard ceilings; callers may only lower them.
struct Limits {
    std::size_t max_input_units = 16777216;
    std::size_t max_pattern_units = 65536;
    std::size_t max_items = 100000;
    std::size_t max_output_units = 33554432;
    // ICU processing-time units (uregex_setTimeLimit), not a wall-clock timeout.
    std::int32_t regex_steps = 1000;
    std::int32_t regex_stack_bytes = 8388608;
    std::int32_t operation_budget_ms = 5000;
};

struct RegexFlags {
    bool case_insensitive = false;
    bool multiline = false;
    bool dot_all = false;
    bool comments = false;
    bool unicode_words = false;
    bool unix_lines = false;
    bool grapheme_dots = false;
};

class Error : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

// All offsets address the original UTF-16 input. No normalization, filtering,
// delimiter retention, or capture expansion is performed. Literal modes do not trim.
// max_splits == 0 returns one unsplit field, including for empty input.
// An empty literal separator splits code units; empty input then has no fields.
std::vector<Span> literal(std::u16string_view input,
                          std::u16string_view separator,
                          std::optional<std::size_t> max_splits,
                          const Limits& limits);
// At most 256 nonempty separators, with at most max_pattern_units combined
// UTF-16 units. Earliest match wins, then longest match, then list order.
std::vector<Span> literals(std::u16string_view input,
                           const std::vector<std::u16string>& separators,
                           std::optional<std::size_t> max_splits,
                           const Limits& limits);
// ICU zero-width boundaries, including start/end, produce empty fields.
// In particular, an empty pattern on empty input produces two empty fields.
// grapheme_dots makes wildcard dots consume \X, subject to dot's active
// newline flags; escapes, quoted text and character classes are unchanged.
// Optional trimming uses Unicode White_Space (ICU regex \s) after matching,
// retaining empty spans and checking limits against original untrimmed fields.
std::vector<Span> regex(std::u16string_view input,
                        std::u16string_view pattern,
                        RegexFlags flags,
                        std::optional<std::size_t> max_splits,
                        const Limits& limits, bool trim_spaces = false);
// Optional trimming uses Unicode White_Space (ICU regex \s), retains empty
// spans, and applies resource limits to the original untrimmed clusters.
std::vector<Span> graphemes(std::u16string_view input, const Limits& limits,
                            bool trim_spaces = false);

// --- Lines and literal partition (issue 7) ---------------------------------

struct Line {
    Span span;    // line content, excluding the line ending
    Span ending;  // CRLF, LF, CR, or empty at end of input
};

// Always returns at least one line. CRLF, LF and CR each terminate one line.
// A trailing line ending produces a final empty line. Empty input is one
// empty line. Nothing is trimmed or normalized.
std::vector<Line> lines(std::u16string_view input, const Limits& limits);

struct Partition {
    bool found;
    Span before;
    Span separator;
    Span after;
};

// Empty separator is treated as not found (before == whole input).
// When not found, separator/after are empty at the end of input.
Partition partition(std::u16string_view input, std::u16string_view separator,
                    bool last, const Limits& limits);

// --- Structured tokens and regex matches (issue 3) -------------------------

enum class TokenKind { text, delimiter };

struct Token {
    Span span;
    TokenKind kind;
};

// `retain` controls whether delimiter matches are emitted. Empty text fields
// are retained unless max_splits==0 (the single remainder field is emitted).
std::vector<Token> tokens_literal(std::u16string_view input,
                                  std::u16string_view separator,
                                  std::optional<std::size_t> max_splits,
                                  bool retain, const Limits& limits);
std::vector<Token> tokens_literals(std::u16string_view input,
                                   const std::vector<std::u16string>& separators,
                                   std::optional<std::size_t> max_splits,
                                   bool retain, const Limits& limits);
std::vector<Token> tokens_regex(std::u16string_view input,
                                std::u16string_view pattern,
                                RegexFlags flags,
                                std::optional<std::size_t> max_splits,
                                bool retain, const Limits& limits,
                                bool trim_spaces = false);
std::vector<Token> tokens_graphemes(std::u16string_view input,
                                    const Limits& limits,
                                    bool trim_spaces = false);

struct Capture {
    bool matched;
    Span span;
};

struct Match {
    Span span;
    std::vector<Capture> captures; // capture groups 1..N in pattern order
};

// Matches are reported in source order, including zero-width matches.
// Unmatched capture groups have matched=false and a zero-length span at 0.
// An empty pattern reports ICU zero-width matches (including start/end).
// max_matches bounds leading matches only; no implicit trailing field.
std::vector<Match> regex_matches(std::u16string_view input,
                                 std::u16string_view pattern,
                                 RegexFlags flags,
                                 std::optional<std::size_t> max_matches,
                                 const Limits& limits);

// Reusable, immutable compiled pattern (issue 4). Per-call matching state is
// cloned; a shared pattern may be used from several threads concurrently.
class CompiledRegex {
public:
    CompiledRegex(std::u16string pattern, RegexFlags flags, const Limits& limits);
    ~CompiledRegex();
    CompiledRegex(CompiledRegex&&) noexcept;
    CompiledRegex& operator=(CompiledRegex&&) noexcept;
    CompiledRegex(const CompiledRegex&) = delete;
    CompiledRegex& operator=(const CompiledRegex&) = delete;

    std::vector<Span> split(std::u16string_view input,
                            std::optional<std::size_t> max_splits,
                            const Limits& limits, bool trim_spaces = false) const;
    std::vector<Match> matches(std::u16string_view input,
                               std::optional<std::size_t> max_matches,
                               const Limits& limits) const;
    std::size_t pattern_units() const;
private:
    struct Impl;
    std::shared_ptr<Impl> impl_;
};

} // namespace splitter
