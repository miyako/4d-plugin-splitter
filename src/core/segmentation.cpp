#include "segmentation.hpp"

#include <unicode/ubrk.h>
#include <unicode/uchar.h>
#include <unicode/utf16.h>
#include <unicode/utypes.h>

#include <algorithm>
#include <chrono>
#include <limits>
#include <memory>
#include <string>

namespace splitter {
namespace {

using Clock = std::chrono::steady_clock;

void require(bool condition, const char* message) {
    if (!condition) throw Error(message);
}

void check_icu(UErrorCode status, const char* operation) {
    if (U_FAILURE(status)) {
        throw Error(std::string(operation) + ": " + u_errorName(status));
    }
}

void validate(const Limits& limits, std::u16string_view input) {
    const Limits hard;
    require(limits.max_input_units > 0 && limits.max_input_units <= hard.max_input_units,
            "invalid input limit");
    require(limits.max_pattern_units > 0 && limits.max_pattern_units <= hard.max_pattern_units,
            "invalid pattern limit");
    require(limits.max_items > 0 && limits.max_items <= hard.max_items, "invalid item limit");
    require(limits.max_output_units > 0 && limits.max_output_units <= hard.max_output_units,
            "invalid output limit");
    require(limits.regex_steps > 0 && limits.regex_steps <= hard.regex_steps,
            "invalid regex processing limit");
    require(limits.regex_stack_bytes > 0 && limits.regex_stack_bytes <= hard.regex_stack_bytes,
            "invalid regex stack limit");
    require(limits.operation_budget_ms > 0 &&
                limits.operation_budget_ms <= hard.operation_budget_ms,
            "invalid operation budget");
    require(input.size() <= limits.max_input_units, "input limit exceeded");
    require(input.size() <= static_cast<std::size_t>(std::numeric_limits<std::int32_t>::max()),
            "UTF-16 length exceeds ICU index range");
}

class Budget {
public:
    explicit Budget(const Limits& limits)
        : limits_(limits),
          deadline_(Clock::now() + std::chrono::milliseconds(limits.operation_budget_ms)) {}

    void tick() {
        if (++ticks_ == 1024) {
            ticks_ = 0;
            check();
        }
    }

    void check() const {
        require(Clock::now() < deadline_, "operation budget exceeded");
    }

    void emit(Span span) {
        check();
        require(items_ < limits_.max_items, "item limit exceeded");
        require(span.length <= limits_.max_output_units - units_, "output limit exceeded");
        require(span.start <= input_size_ && span.length <= input_size_ - span.start,
                "invalid segment span");
        ++items_;
        units_ += span.length;
    }

    void set_input_size(std::size_t size) { input_size_ = size; }

private:
    const Limits& limits_;
    Clock::time_point deadline_;
    std::size_t ticks_ = 0;
    std::size_t items_ = 0;
    std::size_t units_ = 0;
    std::size_t input_size_ = 0;
};

std::string locale_name(std::u16string_view locale) {
    if (locale.empty()) return "root";
    require(locale.size() <= 64, "locale limit exceeded");
    std::string result;
    result.reserve(locale.size());
    for (auto unit : locale) {
        const bool ok = (unit >= u'a' && unit <= u'z') || (unit >= u'A' && unit <= u'Z') ||
                        (unit >= u'0' && unit <= u'9') || unit == u'-' || unit == u'_';
        require(ok, "invalid locale name");
        result.push_back(static_cast<char>(unit));
    }
    return result;
}

struct UnicodeBuffer {
    explicit UnicodeBuffer(std::u16string_view text)
        : units(std::max<std::size_t>(1, text.size())) {
        std::transform(text.begin(), text.end(), units.begin(),
                       [](char16_t unit) { return static_cast<UChar>(unit); });
    }
    std::vector<UChar> units;
};

SegmentKind word_kind(std::u16string_view input, Span span, std::int32_t status) {
    if (status >= UBRK_WORD_NUMBER && status < UBRK_WORD_NUMBER_LIMIT) {
        return SegmentKind::number;
    }
    if (status >= UBRK_WORD_LETTER && status < UBRK_WORD_LETTER_LIMIT) {
        return SegmentKind::word;
    }
    if (status >= UBRK_WORD_KANA && status < UBRK_WORD_KANA_LIMIT) {
        return SegmentKind::word;
    }
    if (status >= UBRK_WORD_IDEO && status < UBRK_WORD_IDEO_LIMIT) {
        return SegmentKind::word;
    }
    bool all_space = true;
    bool all_punct = true;
    int32_t index = 0;
    const auto length = static_cast<int32_t>(span.length);
    while (index < length) {
        UChar32 code = 0;
        U16_NEXT(input.data() + span.start, index, length, code);
        if (!u_isUWhiteSpace(code)) all_space = false;
        const auto category = u_charType(code);
        const bool punct = category == U_CONNECTOR_PUNCTUATION ||
                           category == U_DASH_PUNCTUATION ||
                           category == U_START_PUNCTUATION ||
                           category == U_END_PUNCTUATION ||
                           category == U_INITIAL_PUNCTUATION ||
                           category == U_FINAL_PUNCTUATION ||
                           category == U_OTHER_PUNCTUATION ||
                           category == U_MATH_SYMBOL || category == U_CURRENCY_SYMBOL ||
                           category == U_MODIFIER_SYMBOL || category == U_OTHER_SYMBOL;
        if (!punct) all_punct = false;
    }
    if (all_space) return SegmentKind::whitespace;
    if (all_punct) return SegmentKind::punctuation;
    return SegmentKind::other;
}

std::vector<Segment> break_segments(std::u16string_view input, std::u16string_view locale,
                                    const Limits& limits, UBreakIteratorType type) {
    validate(limits, input);
    const auto name = locale_name(locale);
    Budget budget(limits);
    budget.set_input_size(input.size());
    std::vector<Segment> result;
    if (input.empty()) return result;
    UnicodeBuffer subject(input);
    budget.check();
    UErrorCode status = U_ZERO_ERROR;
    std::unique_ptr<UBreakIterator, decltype(&ubrk_close)> iterator(
        ubrk_open(type, name.c_str(), subject.units.data(),
                  static_cast<std::int32_t>(input.size()), &status),
        &ubrk_close);
    check_icu(status, "break iterator");
    require(iterator != nullptr, "break iterator returned no iterator");
    std::int32_t start = ubrk_first(iterator.get());
    require(start == 0, "invalid initial break boundary");
    for (;;) {
        budget.check();
        const std::int32_t end = ubrk_next(iterator.get());
        if (end == UBRK_DONE) break;
        require(end > start && static_cast<std::size_t>(end) <= input.size(),
                "invalid break boundary");
        const Span span{static_cast<std::size_t>(start), static_cast<std::size_t>(end - start)};
        const SegmentKind kind = type == UBRK_WORD
            ? word_kind(input, span, ubrk_getRuleStatus(iterator.get()))
            : SegmentKind::sentence;
        budget.emit(span);
        result.push_back({span, kind});
        start = end;
    }
    require(static_cast<std::size_t>(start) == input.size(), "incomplete break boundaries");
    return result;
}

bool is_mark(UChar32 code) {
    const auto category = u_charType(code);
    return category == U_NON_SPACING_MARK || category == U_COMBINING_SPACING_MARK ||
           category == U_ENCLOSING_MARK;
}

bool is_number(UChar32 code) {
    const auto category = u_charType(code);
    return category == U_DECIMAL_DIGIT_NUMBER || category == U_LETTER_NUMBER ||
           category == U_OTHER_NUMBER;
}

bool is_letter(UChar32 code) { return u_isalpha(code) != 0; }

struct CodePoint {
    UChar32 value;
    std::size_t start;
    std::size_t length;
};

std::vector<CodePoint> code_points(std::u16string_view input) {
    std::vector<CodePoint> result;
    int32_t index = 0;
    const auto length = static_cast<int32_t>(input.size());
    while (index < length) {
        const auto start = index;
        UChar32 code = 0;
        U16_NEXT(input.data(), index, length, code);
        result.push_back({code, static_cast<std::size_t>(start),
                          static_cast<std::size_t>(index - start)});
    }
    return result;
}

} // namespace

std::vector<Segment> words(std::u16string_view input, std::u16string_view locale,
                           const Limits& limits) {
    return break_segments(input, locale, limits, UBRK_WORD);
}

std::vector<Segment> sentences(std::u16string_view input, std::u16string_view locale,
                               const Limits& limits) {
    return break_segments(input, locale, limits, UBRK_SENTENCE);
}

std::vector<Span> identifiers(std::u16string_view input, IdentifierOptions options,
                              const Limits& limits) {
    validate(limits, input);
    Budget budget(limits);
    budget.set_input_size(input.size());
    std::vector<Span> result;
    const auto points = code_points(input);
    const auto part = [&](const CodePoint& point) {
        if (is_mark(point.value)) return 1;       // attaches to current token
        if (is_letter(point.value)) return 2;
        if (is_number(point.value)) return 3;
        return 0;                                  // separator
    };
    std::size_t token_start = 0;
    bool in_token = false;
    for (std::size_t index = 0; index < points.size(); ++index) {
        budget.tick();
        const auto& point = points[index];
        const int kind = part(point);
        if (kind == 0) {
            if (in_token) {
                const Span span{token_start, point.start - token_start};
                budget.emit(span);
                result.push_back(span);
                in_token = false;
            }
            continue;
        }
        if (kind == 1) {
            if (!in_token) {
                token_start = point.start;
                in_token = true;
            }
            continue;
        }
        if (!in_token) {
            token_start = point.start;
            in_token = true;
            continue;
        }
        const auto& previous = points[index - 1];
        const int previous_kind = part(previous);
        bool boundary = false;
        if (options.separate_digits) {
            if ((kind == 3) != (previous_kind == 3) && previous_kind != 0 &&
                previous_kind != 1) {
                boundary = true;
            }
        }
        const bool current_upper = u_isupper(point.value) != 0;
        const bool previous_lower = u_islower(previous.value) != 0;
        const bool previous_upper = u_isupper(previous.value) != 0;
        const bool next_lower = index + 1 < points.size() &&
                                u_islower(points[index + 1].value) != 0;
        if (previous_lower && current_upper) boundary = true;
        if (previous_upper && current_upper && next_lower) boundary = true;
        if (previous_kind == 3 && current_upper && next_lower) boundary = true;
        if (boundary) {
            const Span span{token_start, point.start - token_start};
            budget.emit(span);
            result.push_back(span);
            token_start = point.start;
        }
    }
    if (in_token) {
        const Span span{token_start, input.size() - token_start};
        budget.emit(span);
        result.push_back(span);
    }
    return result;
}

} // namespace splitter
