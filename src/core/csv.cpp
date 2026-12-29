#include "csv.hpp"

#include <algorithm>
#include <chrono>
#include <limits>
#include <memory>

namespace splitter {
namespace {

using Clock = std::chrono::steady_clock;

void require(bool condition, const char* message) {
    if (!condition) throw Error(message);
}

void validate_limits(const Limits& limits) {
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
}

void validate_dialect(const CsvDialect& dialect) {
    require(dialect.delimiter != 0 && dialect.quote != 0, "CSV delimiter and quote are required");
    require(dialect.delimiter != dialect.quote, "CSV delimiter and quote must differ");
    require(dialect.escape == 0 || (dialect.escape != dialect.delimiter &&
                                    dialect.escape != u'\r' && dialect.escape != u'\n'),
            "invalid CSV escape character");
    if (dialect.delimiter > 0x7f || dialect.quote > 0x7f ||
        (dialect.escape != 0 && dialect.escape > 0x7f)) {
        require(false, "CSV delimiter, quote and escape must be single ASCII code units");
    }
}

bool is_break(char16_t unit) { return unit == u'\r' || unit == u'\n'; }

struct Budget {
    Limits limits;
    Clock::time_point deadline;
    std::size_t tick_count = 0;
    std::size_t fields = 0;
    std::size_t units = 0;

    explicit Budget(const Limits& input)
        : limits(input),
          deadline(Clock::now() + std::chrono::milliseconds(input.operation_budget_ms)) {}

    void tick() {
        if (++tick_count == 1024) {
            tick_count = 0;
            check();
        }
    }
    void check() const { require(Clock::now() < deadline, "operation budget exceeded"); }
    void field(std::size_t length) {
        check();
        require(fields < limits.max_items, "item limit exceeded");
        require(length <= limits.max_output_units - units, "output limit exceeded");
        ++fields;
        units += length;
    }
};

} // namespace

struct CsvReader::Impl {
    CsvDialect dialect;
    Limits limits;
    Budget budget;
    std::size_t total_input = 0;
    std::size_t offset = 0;
    std::size_t record_index = 0;
    std::size_t field_index = 0;
    std::size_t record_start = 0;
    std::size_t field_start = 0;
    std::vector<std::u16string> fields;
    std::u16string field;
    enum class State { field_start, unquoted, quoted, quote_seen, escaped_quoted };
    State state = State::field_start;
    bool pending_cr = false;
    std::size_t pending_cr_offset = 0;
    bool record_pending = false;
    bool just_ended = false;
    bool done = false;
    std::optional<CsvError> error;

    Impl(CsvDialect input, const Limits& input_limits)
        : dialect(input), limits(input_limits), budget(input_limits) {
        validate_limits(limits);
        validate_dialect(dialect);
    }

    void fail(const char* message, std::size_t error_offset) {
        if (!error) {
            error = CsvError{record_index, field_index, error_offset, message};
        }
        done = true;
    }

    void append(char16_t unit) {
        require(field.size() + 1 <= limits.max_output_units, "output limit exceeded");
        field.push_back(unit);
        record_pending = true;
    }

    void end_field() {
        budget.field(field.size());
        fields.push_back(std::move(field));
        field.clear();
        field_index = fields.size();
        field_start = offset;
    }

    void end_record(std::size_t content_end, std::size_t next_start) {
        end_field();
        CsvRecord record;
        record.fields = std::move(fields);
        fields.clear();
        record.span = {record_start, content_end - record_start};
        record.record = record_index;
        ++record_index;
        field_index = 0;
        pending_records.push_back(std::move(record));
        record_start = next_start;
        record_pending = false;
        state = State::field_start;
        just_ended = true;
    }

    CsvFeedResult process(std::u16string_view chunk, bool final) {
        CsvFeedResult out;
        if (done) {
            out.error = error;
            out.done = true;
            return out;
        }
        if (total_input > limits.max_input_units - chunk.size()) {
            fail("input limit exceeded", offset);
            out.error = error;
            out.done = true;
            return out;
        }
        total_input += chunk.size();
        std::size_t index = 0;
        while (index < chunk.size() || (final && (pending_cr || index == chunk.size()))) {
            if (done) break;
            if (pending_cr) {
                // Finish a CR boundary. If the next character is LF, consume it.
                pending_cr = false;
                std::size_t next_start = offset;
                if (index < chunk.size() && chunk[index] == u'\n') {
                    ++index;
                    ++offset;
                    next_start = offset;
                }
                end_record(pending_cr_offset, next_start);
                append_records(out);
                continue;
            }
            if (index >= chunk.size()) {
                if (final) break;
                continue;
            }
            budget.tick();
            const auto unit = chunk[index];
            const auto at = offset;
            switch (state) {
            case State::field_start:
                record_pending = true;
                if (unit == dialect.delimiter) {
                    end_field();
                    ++index;
                    ++offset;
                    just_ended = false;
                } else if (unit == dialect.quote) {
                    state = State::quoted;
                    ++index;
                    ++offset;
                    just_ended = false;
                } else if (is_break(unit)) {
                    ++index;
                    ++offset;
                    if (unit == u'\r') {
                        pending_cr = true;
                        pending_cr_offset = at;
                    } else {
                        end_record(at, offset);
                        append_records(out);
                    }
                } else {
                    state = State::unquoted;
                    append(unit);
                    ++index;
                    ++offset;
                    just_ended = false;
                }
                break;
            case State::unquoted:
                if (unit == dialect.delimiter) {
                    end_field();
                    state = State::field_start;
                    ++index;
                    ++offset;
                } else if (is_break(unit)) {
                    ++index;
                    ++offset;
                    if (unit == u'\r') {
                        pending_cr = true;
                        pending_cr_offset = at;
                    } else {
                        end_record(at, offset);
                        append_records(out);
                    }
                } else if (unit == dialect.quote) {
                    fail("quote inside unquoted field", at);
                } else {
                    append(unit);
                    ++index;
                    ++offset;
                }
                break;
            case State::quoted:
                if (dialect.escape != 0 && unit == dialect.escape) {
                    state = State::escaped_quoted;
                    ++index;
                    ++offset;
                } else if (unit == dialect.quote) {
                    state = State::quote_seen;
                    ++index;
                    ++offset;
                } else {
                    append(unit);
                    ++index;
                    ++offset;
                }
                break;
            case State::escaped_quoted:
                if (unit == dialect.quote || unit == dialect.escape) {
                    append(unit);
                    state = State::quoted;
                    ++index;
                    ++offset;
                } else {
                    fail("invalid escape sequence in quoted field", at);
                }
                break;
            case State::quote_seen:
                if (unit == dialect.quote) {
                    append(unit);
                    state = State::quoted;
                    ++index;
                    ++offset;
                } else if (unit == dialect.delimiter) {
                    end_field();
                    state = State::field_start;
                    ++index;
                    ++offset;
                } else if (is_break(unit)) {
                    ++index;
                    ++offset;
                    if (unit == u'\r') {
                        pending_cr = true;
                        pending_cr_offset = at;
                    } else {
                        end_record(at, offset);
                        append_records(out);
                    }
                } else {
                    fail("unexpected character after closing quote", at);
                }
                break;
            }
            append_records(out);
        }
        if (final && !done) {
            if (state == State::quoted || state == State::escaped_quoted) {
                fail("unterminated quoted field", offset);
            } else if (state == State::quote_seen || state == State::unquoted ||
                       state == State::field_start) {
                if (record_pending || !fields.empty()) {
                    end_record(offset, offset);
                }
            }
            out.records = std::move(pending_records);
            pending_records.clear();
            out.error = error;
            out.done = true;
            done = true;
            return out;
        }
        out.error = error;
        out.done = done;
        return out;
    }

    void append_records(CsvFeedResult& out) {
        out.records.insert(out.records.end(),
                           std::make_move_iterator(pending_records.begin()),
                           std::make_move_iterator(pending_records.end()));
        pending_records.clear();
    }

    std::vector<CsvRecord> pending_records;

    CsvFeedResult feed(std::u16string_view chunk) { return process(chunk, false); }
    CsvFeedResult finish() { return process({}, true); }
};

CsvReader::CsvReader(CsvDialect dialect, const Limits& limits)
    : impl_(std::make_unique<Impl>(dialect, limits)) {}
CsvReader::CsvReader(CsvReader&&) noexcept = default;
CsvReader& CsvReader::operator=(CsvReader&&) noexcept = default;
CsvReader::~CsvReader() = default;

CsvFeedResult CsvReader::feed(std::u16string_view chunk) { return impl_->feed(chunk); }
CsvFeedResult CsvReader::finish() { return impl_->finish(); }
bool CsvReader::failed() const { return impl_ && impl_->error.has_value(); }
const std::optional<CsvError>& CsvReader::error() const { return impl_->error; }

CsvResult csv_parse(std::u16string_view input, const CsvDialect& dialect,
                    const Limits& limits) {
    CsvReader reader(dialect, limits);
    auto result = reader.feed(input);
    if (!result.error) {
        auto final = reader.finish();
        result.records.insert(result.records.end(),
                              std::make_move_iterator(final.records.begin()),
                              std::make_move_iterator(final.records.end()));
        result.error = final.error;
    }
    CsvResult parsed;
    if (result.error) {
        parsed.ok = false;
        parsed.error = result.error;
    }
    parsed.records = std::move(result.records);
    return parsed;
}

std::u16string csv_write(const std::vector<std::vector<std::u16string>>& rows,
                         const CsvDialect& dialect, CsvNewline newline,
                         bool formula_protection, const Limits& limits) {
    validate_limits(limits);
    validate_dialect(dialect);
    const Limits hard;
    require(limits.max_output_units <= hard.max_output_units, "output limit exceeded");
    Budget budget(limits);
    std::u16string output;
    const auto append = [&](std::u16string_view text) {
        require(text.size() <= limits.max_output_units - output.size(), "output limit exceeded");
        output.append(text);
    };
    const std::u16string ending = newline == CsvNewline::lf ? u"\n"
        : newline == CsvNewline::crlf ? u"\r\n" : u"\r";
    for (const auto& row : rows) {
        budget.check();
        for (std::size_t index = 0; index < row.size(); ++index) {
            budget.tick();
            std::u16string value = row[index];
            if (formula_protection && !value.empty()) {
                const auto first = value[0];
                if (first == u'=' || first == u'+' || first == u'-' || first == u'@' ||
                    first == u'\t' || first == u'\r') {
                    value.insert(value.begin(), u'\'');
                }
            }
            bool needs_quote = false;
            for (auto unit : value) {
                if (unit == dialect.delimiter || unit == dialect.quote ||
                    unit == u'\r' || unit == u'\n') {
                    needs_quote = true;
                    break;
                }
            }
            if (needs_quote) append(u"\"");
            std::u16string escaped;
            if (needs_quote) {
                for (auto unit : value) {
                    if (unit == dialect.quote) escaped.push_back(dialect.quote);
                    escaped.push_back(unit);
                }
            } else {
                escaped = std::move(value);
            }
            append(escaped);
            if (needs_quote) append(u"\"");
            if (index + 1 < row.size()) append(std::u16string_view(&dialect.delimiter, 1));
        }
        append(ending);
    }
    return output;
}

} // namespace splitter
