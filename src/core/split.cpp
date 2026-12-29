#include "split.hpp"

#include <unicode/ubrk.h>
#include <unicode/uchar.h>
#include <unicode/uregex.h>
#include <unicode/utypes.h>

#include <algorithm>
#include <chrono>
#include <limits>
#include <memory>
#include <mutex>
#include <type_traits>
#include <utility>

namespace splitter {
namespace {

using Clock = std::chrono::steady_clock;

void require(bool condition, const char* message) {
    if (!condition) {
        throw Error(message);
    }
}

void check_icu(UErrorCode status, const char* operation) {
    if (U_FAILURE(status)) {
        throw Error(std::string(operation) + ": " + u_errorName(status));
    }
}

std::int32_t icu_length(std::size_t length) {
    require(length <= static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max()),
            "UTF-16 length exceeds ICU index range");
    return static_cast<std::int32_t>(length);
}

void validate(const Limits& limits, std::u16string_view input) {
    const Limits hard;
    require(limits.max_input_units > 0 && limits.max_input_units <= hard.max_input_units,
            "invalid input limit");
    require(limits.max_pattern_units > 0 && limits.max_pattern_units <= hard.max_pattern_units,
            "invalid pattern limit");
    require(limits.max_items > 0 && limits.max_items <= hard.max_items,
            "invalid item limit");
    require(limits.max_output_units > 0 && limits.max_output_units <= hard.max_output_units,
            "invalid output limit");
    require(limits.regex_steps > 0 && limits.regex_steps <= hard.regex_steps,
            "invalid regex processing limit");
    require(limits.regex_stack_bytes > 0 &&
                limits.regex_stack_bytes <= hard.regex_stack_bytes,
            "invalid regex stack limit");
    require(limits.operation_budget_ms > 0 &&
                limits.operation_budget_ms <= hard.operation_budget_ms,
            "invalid operation budget");
    require(input.size() <= limits.max_input_units, "input limit exceeded");
    (void)icu_length(input.size());
}

void validate_pattern(std::size_t length, const Limits& limits) {
    require(length <= limits.max_pattern_units, "pattern limit exceeded");
    (void)icu_length(length);
}

class Operation {
public:
    explicit Operation(const Limits& limits)
        : limits_(limits),
          deadline_(Clock::now() + std::chrono::milliseconds(limits.operation_budget_ms)) {}

    bool expired() const noexcept { return Clock::now() >= deadline_; }

    void check() const {
        require(!expired(), "operation budget exceeded");
    }

    void tick() {
        if (++ticks_ == 1024) {
            ticks_ = 0;
            check();
        }
    }

    void candidate() {
        check();
        require(candidates_ < limits_.max_items, "match candidate limit exceeded");
        ++candidates_;
    }

    void reserve_item() {
        check();
        require(items_ < limits_.max_items, "item limit exceeded");
        ++items_;
    }

    void reserve_output(std::size_t length) {
        check();
        require(length <= limits_.max_output_units - output_units_, "output limit exceeded");
        output_units_ += length;
    }

    void emit(std::size_t start, std::size_t length) {
        reserve_item();
        reserve_output(length);
        spans.push_back({start, length});
    }

    std::vector<Span> spans;

private:
    const Limits& limits_;
    Clock::time_point deadline_;
    std::size_t ticks_ = 0;
    std::size_t candidates_ = 0;
    std::size_t items_ = 0;
    std::size_t output_units_ = 0;
};

void trim_unicode_spaces(std::u16string_view input, Span& span, Operation& operation) {
    while (span.length != 0 && u_isUWhiteSpace(input[span.start])) {
        operation.tick();
        ++span.start;
        --span.length;
    }
    while (span.length != 0 && u_isUWhiteSpace(input[span.start + span.length - 1])) {
        operation.tick();
        --span.length;
    }
}

// Conversion, rather than pointer punning, also works when ICU configures
// UChar as a distinct 16-bit integer type.
struct UnicodeBuffer {
    explicit UnicodeBuffer(std::u16string_view text) : units(std::max<std::size_t>(1, text.size())) {
        static_assert(sizeof(UChar) == sizeof(char16_t), "ICU must use 16-bit UChar");
        static_assert(std::is_integral<UChar>::value, "ICU UChar must be integral");
        std::transform(text.begin(), text.end(), units.begin(),
                       [](char16_t unit) { return static_cast<UChar>(unit); });
    }
    std::vector<UChar> units;
};

bool matches_at(std::u16string_view input, std::size_t position,
                std::u16string_view separator, Operation& operation) {
    if (separator.size() > input.size() - position) {
        return false;
    }
    for (std::size_t i = 0; i < separator.size(); ++i) {
        operation.tick();
        if (input[position + i] != separator[i]) {
            return false;
        }
    }
    return true;
}

template <typename Separators>
std::vector<Span> split_literals(std::u16string_view input,
                                 const Separators& separators,
                                 std::optional<std::size_t> max_splits,
                                 Operation& operation) {
    std::size_t cursor = 0;
    std::size_t position = 0;
    std::size_t consumed = 0;
    while (position < input.size() && (!max_splits || consumed < *max_splits)) {
        operation.tick();
        std::size_t longest = 0;
        for (const auto& separator : separators) {
            operation.tick();
            if (separator.size() > longest && matches_at(input, position, separator, operation)) {
                longest = separator.size();
            }
        }
        if (longest == 0) {
            ++position;
            continue;
        }
        operation.candidate();
        operation.emit(cursor, position - cursor);
        position += longest;
        cursor = position;
        ++consumed;
    }
    operation.emit(cursor, input.size() - cursor);
    return std::move(operation.spans);
}

UBool U_CALLCONV match_callback(const void* context, std::int32_t) {
    return !static_cast<const Operation*>(context)->expired();
}

UBool U_CALLCONV find_callback(const void* context, std::int64_t) {
    return !static_cast<const Operation*>(context)->expired();
}

bool comment_end(char16_t unit) {
    return unit == u'\r' || unit == u'\n' || unit == u'\u0085' || unit == u'\u2028';
}

std::u16string grapheme_pattern(std::u16string_view pattern, bool comments,
                                Operation& operation) {
    std::u16string result;
    std::vector<bool> scopes;
    std::vector<unsigned> classes;
    bool quoted = false;
    std::size_t position = 0;
    const auto append_until = [&](std::size_t end) {
        result.append(pattern.substr(position, end - position));
        position = end;
    };
    const auto significant = [&](std::size_t index, bool eol_comments = true) {
        while (comments && index < pattern.size()) {
            operation.tick();
            if (u_hasBinaryProperty(pattern[index], UCHAR_PATTERN_WHITE_SPACE)) {
                ++index;
            } else if (eol_comments && pattern[index] == u'#') {
                do {
                    operation.tick();
                    ++index;
                } while (index < pattern.size() && !comment_end(pattern[index]));
            } else break;
        }
        return index;
    };
    while (position < pattern.size()) {
        operation.tick();
        const auto unit = pattern[position];
        if (quoted) {
            if (pattern.substr(position, 2) == u"\\E") {
                quoted = false;
                append_until(position + 2);
            } else {
                append_until(position + 1);
            }
            continue;
        }
        if (comments && unit == u'#') {
            auto end = position + 1;
            while (end < pattern.size() && !comment_end(pattern[end])) {
                operation.tick();
                ++end;
            }
            append_until(end);
            continue;
        }
        if (comments && u_hasBinaryProperty(unit, UCHAR_PATTERN_WHITE_SPACE)) {
            append_until(position + 1);
            continue;
        }
        if (unit == u'\\') {
            auto end = std::min(position + 2, pattern.size());
            if (end == position + 2) {
                const auto escape = pattern[position + 1];
                quoted = escape == u'Q';
                if (escape == u'c') end = std::min(end + 1, pattern.size());
                if ((escape == u'p' || escape == u'P' || escape == u'N' ||
                     escape == u'x') && end < pattern.size() && pattern[end] == u'{') {
                    do {
                        operation.tick();
                        ++end;
                    } while (end < pattern.size() && pattern[end] != u'}');
                    if (end < pattern.size()) ++end;
                }
            }
            if (!classes.empty()) classes.back() = 2;
            append_until(end);
            continue;
        }
        if (unit == u'[') {
            if (!classes.empty()) classes.back() = 2;
            classes.push_back(0);
        } else if (!classes.empty()) {
            if (unit == u']' && classes.back() == 2) classes.pop_back();
            else if (unit == u'^' && classes.back() == 0) classes.back() = 1;
            else classes.back() = 2;
        } else if (unit == u'(') {
            const auto question = significant(position + 1);
            auto end = significant(std::min(question + 1, pattern.size()), false);
            const bool special_group = question < pattern.size() && pattern[question] == u'?';
            if (special_group && end < pattern.size() && pattern[end] == u'#') {
                while (end < pattern.size() && pattern[end] != u')') {
                    operation.tick();
                    ++end;
                }
                if (end < pattern.size()) ++end;
                append_until(end);
                continue;
            }
            bool next_comments = comments;
            bool enable = true;
            bool flag_group = special_group;
            bool has_flag = false;
            while (flag_group && end < pattern.size()) {
                operation.tick();
                const auto flag = pattern[end];
                if (flag == u'-') enable = false;
                else if (flag == u'x') { next_comments = enable; has_flag = true; }
                else if (flag == u'i' || flag == u'm' || flag == u's' ||
                         flag == u'd' || flag == u'u' || flag == u'w') has_flag = true;
                else break;
                end = significant(end + 1);
            }
            flag_group = flag_group && has_flag && end < pattern.size() &&
                         (pattern[end] == u':' || pattern[end] == u')');
            if (flag_group) {
                if (pattern[end] == u':') scopes.push_back(comments);
                comments = next_comments;
                append_until(end + 1);
                continue;
            }
            scopes.push_back(comments);
        } else if (unit == u')' && !scopes.empty()) {
            comments = scopes.back();
            scopes.pop_back();
        } else if (unit == u'.') {
            // Dot assertions inherit scoped s/d flags. The second assertion
            // also excludes a CRLF cluster when Unix-line dot rejects its LF.
            result.append(u"(?:(?=.)(?!\\r(?!.)\\n)\\X)");
            ++position;
            continue;
        }
        append_until(position + 1);
    }
    operation.check();
    return result;
}

} // namespace

std::vector<Span> literal(std::u16string_view input, std::u16string_view separator,
                          std::optional<std::size_t> max_splits, const Limits& limits) {
    validate(limits, input);
    validate_pattern(separator.size(), limits);
    Operation operation(limits);
    if (max_splits && *max_splits == 0) {
        operation.emit(0, input.size());
        return std::move(operation.spans);
    }
    if (separator.empty()) {
        std::size_t cursor = 0;
        std::size_t consumed = 0;
        while (cursor < input.size()) {
            if (max_splits && consumed == *max_splits) {
                operation.emit(cursor, input.size() - cursor);
                break;
            }
            operation.emit(cursor++, 1);
            ++consumed;
        }
        return std::move(operation.spans);
    }
    const std::u16string_view separators[] = {separator};
    return split_literals(input, separators, max_splits, operation);
}

std::vector<Span> literals(std::u16string_view input,
                           const std::vector<std::u16string>& separators,
                           std::optional<std::size_t> max_splits, const Limits& limits) {
    validate(limits, input);
    require(separators.size() <= 256, "separator count limit exceeded");
    std::size_t total = 0;
    for (const auto& separator : separators) {
        require(!separator.empty(), "empty list separator");
        require(separator.size() <= limits.max_pattern_units - total, "pattern limit exceeded");
        total += separator.size();
        (void)icu_length(separator.size());
    }
    Operation operation(limits);
    if (separators.empty()) {
        operation.emit(0, input.size());
        return std::move(operation.spans);
    }
    return split_literals(input, separators, max_splits, operation);
}

std::vector<Span> regex(std::u16string_view input, std::u16string_view pattern,
                        RegexFlags flags, std::optional<std::size_t> max_splits,
                        const Limits& limits, bool trim_spaces) {
    validate(limits, input);
    validate_pattern(pattern.size(), limits);
    Operation operation(limits);
    UnicodeBuffer subject(input);
    UnicodeBuffer expression(pattern);
    operation.check();
    std::uint32_t options = 0;
    if (flags.case_insensitive) options |= UREGEX_CASE_INSENSITIVE;
    if (flags.multiline) options |= UREGEX_MULTILINE;
    if (flags.dot_all) options |= UREGEX_DOTALL;
    if (flags.comments) options |= UREGEX_COMMENTS;
    if (flags.unicode_words) options |= UREGEX_UWORD;
    if (flags.unix_lines) options |= UREGEX_UNIX_LINES;
    UErrorCode status = U_ZERO_ERROR;
    UParseError parse_error{};
    // ICU rejects an explicit zero length. Only the empty pattern uses its
    // owned single-NUL buffer with -1; nonempty patterns remain length-based.
    const std::int32_t pattern_length = pattern.empty() ? -1 : icu_length(pattern.size());
    std::unique_ptr<URegularExpression, decltype(&uregex_close)> matcher(
        uregex_open(expression.units.data(), pattern_length, options,
                    &parse_error, &status), &uregex_close);
    check_icu(status, "regex compilation");
    require(matcher != nullptr, "regex compilation returned no matcher");
    if (flags.grapheme_dots) {
        const auto expanded = grapheme_pattern(pattern, flags.comments, operation);
        if (expanded != pattern) {
            UnicodeBuffer grapheme_expression(expanded);
            matcher.reset(uregex_open(grapheme_expression.units.data(), icu_length(expanded.size()),
                                     options, &parse_error, &status));
            check_icu(status, "grapheme regex compilation");
            require(matcher != nullptr, "grapheme regex compilation returned no matcher");
        }
    }
    operation.check();
    uregex_setTimeLimit(matcher.get(), limits.regex_steps, &status);
    uregex_setStackLimit(matcher.get(), limits.regex_stack_bytes, &status);
    uregex_setMatchCallback(matcher.get(), match_callback, &operation, &status);
    uregex_setFindProgressCallback(matcher.get(), find_callback, &operation, &status);
    uregex_setText(matcher.get(), subject.units.data(), icu_length(input.size()), &status);
    check_icu(status, "regex configuration");
    std::size_t cursor = 0;
    std::size_t consumed = 0;
    while (!max_splits || consumed < *max_splits) {
        operation.check();
        const UBool found = uregex_findNext(matcher.get(), &status);
        operation.check();
        check_icu(status, "regex matching");
        if (!found) break;
        operation.candidate();
        const std::int32_t start = uregex_start(matcher.get(), 0, &status);
        const std::int32_t end = uregex_end(matcher.get(), 0, &status);
        check_icu(status, "regex boundaries");
        require(start >= 0 && end >= start &&
                    static_cast<std::size_t>(start) >= cursor &&
                    static_cast<std::size_t>(end) <= input.size(),
                "invalid regex boundaries");
        operation.emit(cursor, static_cast<std::size_t>(start) - cursor);
        cursor = static_cast<std::size_t>(end);
        ++consumed;
    }
    operation.emit(cursor, input.size() - cursor);
    if (trim_spaces) {
        for (auto& span : operation.spans) {
            operation.check();
            trim_unicode_spaces(input, span, operation);
        }
    }
    return std::move(operation.spans);
}

std::vector<Span> graphemes(std::u16string_view input, const Limits& limits, bool trim_spaces) {
    validate(limits, input);
    Operation operation(limits);
    if (input.empty()) return {};
    UnicodeBuffer subject(input);
    operation.check();
    UErrorCode status = U_ZERO_ERROR;
    std::unique_ptr<UBreakIterator, decltype(&ubrk_close)> iterator(
        ubrk_open(UBRK_CHARACTER, "root", subject.units.data(), icu_length(input.size()), &status),
        &ubrk_close);
    check_icu(status, "grapheme iterator");
    require(iterator != nullptr, "grapheme iterator returned no iterator");
    std::int32_t start = ubrk_first(iterator.get());
    require(start == 0, "invalid initial grapheme boundary");
    for (;;) {
        operation.check();
        const std::int32_t end = ubrk_next(iterator.get());
        if (end == UBRK_DONE) break;
        require(end > start && static_cast<std::size_t>(end) <= input.size(),
                "invalid grapheme boundary");
        operation.candidate();
        operation.emit(static_cast<std::size_t>(start), static_cast<std::size_t>(end - start));
        if (trim_spaces) {
            trim_unicode_spaces(input, operation.spans.back(), operation);
        }
        start = end;
    }
    require(static_cast<std::size_t>(start) == input.size(), "incomplete grapheme boundaries");
    return std::move(operation.spans);
}

std::vector<Line> lines(std::u16string_view input, const Limits& limits) {
    validate(limits, input);
    Operation operation(limits);
    std::vector<Line> result;
    std::size_t start = 0;
    std::size_t position = 0;
    while (position < input.size()) {
        operation.tick();
        const auto unit = input[position];
        if (unit == u'\r' || unit == u'\n') {
            const std::size_t end = position;
            std::size_t ending_start = position;
            if (unit == u'\r' && position + 1 < input.size() && input[position + 1] == u'\n') {
                position += 2;
            } else {
                ++position;
            }
            operation.reserve_item();
            operation.reserve_output(end - start);
            result.push_back({{start, end - start}, {ending_start, position - ending_start}});
            start = position;
        } else {
            ++position;
        }
    }
    operation.reserve_item();
    operation.reserve_output(input.size() - start);
    result.push_back({{start, input.size() - start}, {input.size(), 0}});
    return result;
}

Partition partition(std::u16string_view input, std::u16string_view separator,
                    bool last, const Limits& limits) {
    validate(limits, input);
    validate_pattern(separator.size(), limits);
    Operation operation(limits);
    operation.reserve_output(input.size());
    const auto missing = [&]() {
        return Partition{false, {0, input.size()}, {input.size(), 0}, {input.size(), 0}};
    };
    if (separator.empty()) return missing();
    std::size_t found = std::u16string_view::npos;
    std::size_t position = 0;
    while (position + separator.size() <= input.size()) {
        operation.check();
        operation.tick();
        if (matches_at(input, position, separator, operation)) {
            found = position;
            if (!last) break;
            position += separator.size();
        } else {
            ++position;
        }
    }
    if (found == std::u16string_view::npos) return missing();
    return Partition{true,
                     {0, found},
                     {found, separator.size()},
                     {found + separator.size(), input.size() - found - separator.size()}};
}

namespace {

Token text_token(Span span) { return Token{span, TokenKind::text}; }
Token delimiter_token(Span span) { return Token{span, TokenKind::delimiter}; }

void emit_token(std::vector<Token>& output, Operation& operation,
                Span span, TokenKind kind) {
    operation.reserve_item();
    operation.reserve_output(span.length);
    output.push_back(Token{span, kind});
}

} // namespace

std::vector<Token> tokens_literal(std::u16string_view input,
                                  std::u16string_view separator,
                                  std::optional<std::size_t> max_splits,
                                  bool retain, const Limits& limits) {
    validate(limits, input);
    validate_pattern(separator.size(), limits);
    Operation operation(limits);
    std::vector<Token> result;
    if (max_splits && *max_splits == 0) {
        emit_token(result, operation, {0, input.size()}, TokenKind::text);
        return result;
    }
    if (separator.empty()) {
        std::size_t cursor = 0;
        std::size_t consumed = 0;
        while (cursor < input.size()) {
            if (max_splits && consumed == *max_splits) {
                emit_token(result, operation, {cursor, input.size() - cursor}, TokenKind::text);
                return result;
            }
            emit_token(result, operation, {cursor, 1}, TokenKind::text);
            ++cursor;
            ++consumed;
        }
        if (input.empty()) {
            emit_token(result, operation, {0, 0}, TokenKind::text);
        }
        return result;
    }
    std::size_t cursor = 0;
    std::size_t position = 0;
    std::size_t consumed = 0;
    while (position < input.size() && (!max_splits || consumed < *max_splits)) {
        operation.tick();
        if (separator.size() <= input.size() - position &&
            matches_at(input, position, separator, operation)) {
            operation.candidate();
            emit_token(result, operation, {cursor, position - cursor}, TokenKind::text);
            if (retain) {
                emit_token(result, operation, {position, separator.size()},
                           TokenKind::delimiter);
            }
            position += separator.size();
            cursor = position;
            ++consumed;
        } else {
            ++position;
        }
    }
    emit_token(result, operation, {cursor, input.size() - cursor}, TokenKind::text);
    return result;
}

std::vector<Token> tokens_literals(std::u16string_view input,
                                   const std::vector<std::u16string>& separators,
                                   std::optional<std::size_t> max_splits,
                                   bool retain, const Limits& limits) {
    validate(limits, input);
    require(separators.size() <= 256, "separator count limit exceeded");
    std::size_t total = 0;
    for (const auto& separator : separators) {
        require(!separator.empty(), "empty list separator");
        require(separator.size() <= limits.max_pattern_units - total, "pattern limit exceeded");
        total += separator.size();
        (void)icu_length(separator.size());
    }
    Operation operation(limits);
    std::vector<Token> result;
    if (max_splits && *max_splits == 0) {
        emit_token(result, operation, {0, input.size()}, TokenKind::text);
        return result;
    }
    if (separators.empty()) {
        emit_token(result, operation, {0, input.size()}, TokenKind::text);
        return result;
    }
    std::size_t cursor = 0;
    std::size_t position = 0;
    std::size_t consumed = 0;
    while (position < input.size() && (!max_splits || consumed < *max_splits)) {
        operation.tick();
        std::size_t longest = 0;
        for (const auto& separator : separators) {
            operation.tick();
            if (separator.size() > longest &&
                matches_at(input, position, separator, operation)) {
                longest = separator.size();
            }
        }
        if (longest == 0) {
            ++position;
            continue;
        }
        operation.candidate();
        emit_token(result, operation, {cursor, position - cursor}, TokenKind::text);
        if (retain) {
            emit_token(result, operation, {position, longest}, TokenKind::delimiter);
        }
        position += longest;
        cursor = position;
        ++consumed;
    }
    emit_token(result, operation, {cursor, input.size() - cursor}, TokenKind::text);
    return result;
}

namespace {

void configure_regex(URegularExpression* matcher, const Limits& limits,
                     Operation& operation, UErrorCode& status) {
    uregex_setTimeLimit(matcher, limits.regex_steps, &status);
    uregex_setStackLimit(matcher, limits.regex_stack_bytes, &status);
    uregex_setMatchCallback(matcher, match_callback, &operation, &status);
    uregex_setFindProgressCallback(matcher, find_callback, &operation, &status);
}

std::unique_ptr<URegularExpression, decltype(&uregex_close)>
open_regex(std::u16string_view pattern, RegexFlags flags, const Limits& limits,
           Operation& operation) {
    UnicodeBuffer expression(pattern);
    std::uint32_t options = 0;
    if (flags.case_insensitive) options |= UREGEX_CASE_INSENSITIVE;
    if (flags.multiline) options |= UREGEX_MULTILINE;
    if (flags.dot_all) options |= UREGEX_DOTALL;
    if (flags.comments) options |= UREGEX_COMMENTS;
    if (flags.unicode_words) options |= UREGEX_UWORD;
    if (flags.unix_lines) options |= UREGEX_UNIX_LINES;
    UErrorCode status = U_ZERO_ERROR;
    UParseError parse_error{};
    const std::int32_t pattern_length = pattern.empty() ? -1 : icu_length(pattern.size());
    std::unique_ptr<URegularExpression, decltype(&uregex_close)> matcher(
        uregex_open(expression.units.data(), pattern_length, options,
                    &parse_error, &status), &uregex_close);
    check_icu(status, "regex compilation");
    require(matcher != nullptr, "regex compilation returned no matcher");
    std::u16string expanded_storage;
    if (flags.grapheme_dots) {
        expanded_storage = grapheme_pattern(pattern, flags.comments, operation);
        if (expanded_storage != pattern) {
            UnicodeBuffer grapheme_expression(expanded_storage);
            status = U_ZERO_ERROR;
            matcher.reset(uregex_open(grapheme_expression.units.data(),
                                      icu_length(expanded_storage.size()), options,
                                      &parse_error, &status));
            check_icu(status, "grapheme regex compilation");
            require(matcher != nullptr, "grapheme regex compilation returned no matcher");
        }
    }
    return matcher;
}

std::vector<Token> tokens_regex_impl(URegularExpression* matcher,
                                     std::u16string_view input,
                                     std::optional<std::size_t> max_splits,
                                     bool retain, const Limits& limits, bool trim) {
    Operation operation(limits);
    std::vector<Token> result;
    UnicodeBuffer subject(input);
    UErrorCode status = U_ZERO_ERROR;
    configure_regex(matcher, limits, operation, status);
    check_icu(status, "regex configuration");
    uregex_setText(matcher, subject.units.data(), icu_length(input.size()), &status);
    check_icu(status, "regex configuration");
    std::size_t cursor = 0;
    std::size_t consumed = 0;
    while (!max_splits || consumed < *max_splits) {
        operation.check();
        const UBool found = uregex_findNext(matcher, &status);
        operation.check();
        check_icu(status, "regex matching");
        if (!found) break;
        operation.candidate();
        const std::int32_t start = uregex_start(matcher, 0, &status);
        const std::int32_t end = uregex_end(matcher, 0, &status);
        check_icu(status, "regex boundaries");
        require(start >= 0 && end >= start &&
                    static_cast<std::size_t>(start) >= cursor &&
                    static_cast<std::size_t>(end) <= input.size(),
                "invalid regex boundaries");
        emit_token(result, operation, {cursor, static_cast<std::size_t>(start) - cursor},
                   TokenKind::text);
        if (retain) {
            emit_token(result, operation, {static_cast<std::size_t>(start),
                                           static_cast<std::size_t>(end - start)},
                       TokenKind::delimiter);
        }
        cursor = static_cast<std::size_t>(end);
        ++consumed;
    }
    emit_token(result, operation, {cursor, input.size() - cursor}, TokenKind::text);
    if (trim) {
        for (auto& token : result) {
            if (token.kind != TokenKind::text) continue;
            operation.check();
            trim_unicode_spaces(input, token.span, operation);
        }
    }
    return result;
}

std::vector<Match> matches_impl(URegularExpression* matcher,
                                std::u16string_view input,
                                std::optional<std::size_t> max_matches,
                                const Limits& limits) {
    Operation operation(limits);
    std::vector<Match> result;
    UnicodeBuffer subject(input);
    UErrorCode status = U_ZERO_ERROR;
    configure_regex(matcher, limits, operation, status);
    check_icu(status, "regex configuration");
    uregex_setText(matcher, subject.units.data(), icu_length(input.size()), &status);
    check_icu(status, "regex configuration");
    const int32_t group_count = uregex_groupCount(matcher, &status);
    check_icu(status, "regex capture count");
    while (!max_matches || result.size() < *max_matches) {
        operation.check();
        const UBool found = uregex_findNext(matcher, &status);
        operation.check();
        check_icu(status, "regex matching");
        if (!found) break;
        operation.candidate();
        const std::int32_t start = uregex_start(matcher, 0, &status);
        const std::int32_t end = uregex_end(matcher, 0, &status);
        check_icu(status, "regex boundaries");
        require(start >= 0 && end >= start &&
                    static_cast<std::size_t>(end) <= input.size(),
                "invalid regex boundaries");
        Match match;
        match.span = {static_cast<std::size_t>(start),
                      static_cast<std::size_t>(end - start)};
        operation.reserve_item();
        operation.reserve_output(match.span.length);
        for (int32_t group = 1; group <= group_count; ++group) {
            const std::int32_t group_start = uregex_start(matcher, group, &status);
            const std::int32_t group_end = uregex_end(matcher, group, &status);
            if (status == U_REGEX_INVALID_STATE) {
                status = U_ZERO_ERROR;
                match.captures.push_back({false, {0, 0}});
                operation.reserve_item();
                continue;
            }
            check_icu(status, "regex capture boundaries");
            if (group_start < 0 || group_end < group_start ||
                static_cast<std::size_t>(group_end) > input.size()) {
                match.captures.push_back({false, {0, 0}});
                operation.reserve_item();
                continue;
            }
            operation.reserve_item();
            operation.reserve_output(static_cast<std::size_t>(group_end - group_start));
            match.captures.push_back({true, {static_cast<std::size_t>(group_start),
                                             static_cast<std::size_t>(group_end - group_start)}});
        }
        result.push_back(std::move(match));
    }
    return result;
}

} // namespace

std::vector<Token> tokens_regex(std::u16string_view input,
                                std::u16string_view pattern,
                                RegexFlags flags,
                                std::optional<std::size_t> max_splits,
                                bool retain, const Limits& limits,
                                bool trim_spaces) {
    validate(limits, input);
    validate_pattern(pattern.size(), limits);
    Operation operation(limits);
    operation.check();
    auto matcher = open_regex(pattern, flags, limits, operation);
    return tokens_regex_impl(matcher.get(), input, max_splits, retain, limits, trim_spaces);
}

std::vector<Token> tokens_graphemes(std::u16string_view input,
                                    const Limits& limits, bool trim_spaces) {
    const auto spans = graphemes(input, limits, trim_spaces);
    Operation operation(limits);
    std::vector<Token> result;
    result.reserve(spans.size());
    for (const auto& span : spans) {
        emit_token(result, operation, span, TokenKind::text);
    }
    return result;
}

std::vector<Match> regex_matches(std::u16string_view input,
                                 std::u16string_view pattern,
                                 RegexFlags flags,
                                 std::optional<std::size_t> max_matches,
                                 const Limits& limits) {
    validate(limits, input);
    validate_pattern(pattern.size(), limits);
    Operation operation(limits);
    operation.check();
    auto matcher = open_regex(pattern, flags, limits, operation);
    return matches_impl(matcher.get(), input, max_matches, limits);
}

struct CompiledRegex::Impl {
    std::u16string expanded;
    std::uint32_t options = 0;
    std::unique_ptr<URegularExpression, decltype(&uregex_close)> master{nullptr, &uregex_close};
    mutable std::mutex mutex;

    Impl(std::u16string pattern, RegexFlags flags, const Limits& limits) {
        if (flags.case_insensitive) options |= UREGEX_CASE_INSENSITIVE;
        if (flags.multiline) options |= UREGEX_MULTILINE;
        if (flags.dot_all) options |= UREGEX_DOTALL;
        if (flags.comments) options |= UREGEX_COMMENTS;
        if (flags.unicode_words) options |= UREGEX_UWORD;
        if (flags.unix_lines) options |= UREGEX_UNIX_LINES;
        Operation operation(limits);
        if (flags.grapheme_dots) {
            expanded = grapheme_pattern(pattern, flags.comments, operation);
        } else {
            expanded = std::move(pattern);
        }
        UnicodeBuffer expression(expanded);
        UErrorCode status = U_ZERO_ERROR;
        UParseError parse_error{};
        const std::int32_t length = expanded.empty() ? -1 : icu_length(expanded.size());
        master.reset(uregex_open(expression.units.data(), length, options,
                                 &parse_error, &status));
        check_icu(status, "regex compilation");
        require(master != nullptr, "regex compilation returned no matcher");
        // Compile the expanded expression once; each call clones this master.
    }
};

CompiledRegex::CompiledRegex(std::u16string pattern, RegexFlags flags, const Limits& limits) {
    const Limits hard;
    require(limits.max_pattern_units > 0 && limits.max_pattern_units <= hard.max_pattern_units,
            "invalid pattern limit");
    require(pattern.size() <= limits.max_pattern_units, "pattern limit exceeded");
    (void)icu_length(pattern.size());
    impl_ = std::make_shared<Impl>(std::move(pattern), flags, limits);
}

CompiledRegex::~CompiledRegex() = default;
CompiledRegex::CompiledRegex(CompiledRegex&&) noexcept = default;
CompiledRegex& CompiledRegex::operator=(CompiledRegex&&) noexcept = default;

std::size_t CompiledRegex::pattern_units() const {
    return impl_ ? impl_->expanded.size() : 0;
}

std::vector<Span> CompiledRegex::split(std::u16string_view input,
                                       std::optional<std::size_t> max_splits,
                                       const Limits& limits, bool trim_spaces) const {
    validate(limits, input);
    require(impl_ != nullptr, "empty compiled pattern");
    Operation operation(limits);
    operation.check();
    std::unique_ptr<URegularExpression, decltype(&uregex_close)> matcher(nullptr, &uregex_close);
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        UErrorCode status = U_ZERO_ERROR;
        matcher.reset(uregex_clone(impl_->master.get(), &status));
        check_icu(status, "regex clone");
        require(matcher != nullptr, "regex clone returned no matcher");
    }
    UnicodeBuffer subject(input);
    UErrorCode status = U_ZERO_ERROR;
    configure_regex(matcher.get(), limits, operation, status);
    check_icu(status, "regex configuration");
    uregex_setText(matcher.get(), subject.units.data(), icu_length(input.size()), &status);
    check_icu(status, "regex configuration");
    std::size_t cursor = 0;
    std::size_t consumed = 0;
    while (!max_splits || consumed < *max_splits) {
        operation.check();
        const UBool found = uregex_findNext(matcher.get(), &status);
        operation.check();
        check_icu(status, "regex matching");
        if (!found) break;
        operation.candidate();
        const std::int32_t start = uregex_start(matcher.get(), 0, &status);
        const std::int32_t end = uregex_end(matcher.get(), 0, &status);
        check_icu(status, "regex boundaries");
        require(start >= 0 && end >= start &&
                    static_cast<std::size_t>(start) >= cursor &&
                    static_cast<std::size_t>(end) <= input.size(),
                "invalid regex boundaries");
        operation.emit(cursor, static_cast<std::size_t>(start) - cursor);
        cursor = static_cast<std::size_t>(end);
        ++consumed;
    }
    operation.emit(cursor, input.size() - cursor);
    if (trim_spaces) {
        for (auto& span : operation.spans) {
            operation.check();
            trim_unicode_spaces(input, span, operation);
        }
    }
    return std::move(operation.spans);
}

std::vector<Match> CompiledRegex::matches(std::u16string_view input,
                                          std::optional<std::size_t> max_matches,
                                          const Limits& limits) const {
    validate(limits, input);
    require(impl_ != nullptr, "empty compiled pattern");
    Operation operation(limits);
    operation.check();
    std::unique_ptr<URegularExpression, decltype(&uregex_close)> matcher(nullptr, &uregex_close);
    {
        std::lock_guard<std::mutex> lock(impl_->mutex);
        UErrorCode status = U_ZERO_ERROR;
        matcher.reset(uregex_clone(impl_->master.get(), &status));
        check_icu(status, "regex clone");
        require(matcher != nullptr, "regex clone returned no matcher");
    }
    return matches_impl(matcher.get(), input, max_matches, limits);
}

} // namespace splitter
