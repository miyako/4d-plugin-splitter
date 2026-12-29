#pragma once

#include "split.hpp"

#include <optional>
#include <string>
#include <vector>

namespace splitter {

struct CsvDialect {
    char16_t delimiter = u',';
    char16_t quote = u'"';
    // 0 means RFC-style doubled quotes inside a quoted field. A non-zero
    // escape character escapes quote/escape characters inside quoted fields.
    char16_t escape = 0;
};

struct CsvRecord {
    std::vector<std::u16string> fields;
    Span span;                 // original range of the record, excluding final newline
    std::size_t record = 0;    // zero-based record index
};

struct CsvError {
    std::size_t record = 0;
    std::size_t field = 0;
    std::size_t offset = 0;    // zero-based UTF-16 offset in the complete input
    std::string message;
};

struct CsvFeedResult {
    std::vector<CsvRecord> records;
    std::optional<CsvError> error;
    bool done = false;
};

enum class CsvNewline { lf, crlf, cr };

// Strict RFC-4180-style parse. No whitespace trimming, no type coercion, no
// delimiter guessing. Malformed input returns ok=false with a location.
struct CsvResult {
    bool ok = true;
    std::vector<CsvRecord> records;
    std::optional<CsvError> error;
};

CsvResult csv_parse(std::u16string_view input, const CsvDialect& dialect,
                    const Limits& limits);

// Quotes only where required, doubling quotes. Returns text with a trailing
// newline after every record. Formula protection is opt-in and prefixes an
// apostrophe to text starting with = + - @ tab or CR.
std::u16string csv_write(const std::vector<std::vector<std::u16string>>& rows,
                         const CsvDialect& dialect, CsvNewline newline,
                         bool formula_protection, const Limits& limits);

// Incremental strict reader. Feed arbitrary UTF-16 chunks (including splits
// inside CRLF, quotes and surrogate pairs); completed records are returned.
// Ownership of the consumed input remains with the caller.
class CsvReader {
public:
    CsvReader(CsvDialect dialect, const Limits& limits);
    CsvReader(CsvReader&&) noexcept;
    CsvReader& operator=(CsvReader&&) noexcept;
    CsvReader(const CsvReader&) = delete;
    CsvReader& operator=(const CsvReader&) = delete;
    ~CsvReader();

    CsvFeedResult feed(std::u16string_view chunk);
    CsvFeedResult finish();
    bool failed() const;
    const std::optional<CsvError>& error() const;

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace splitter
