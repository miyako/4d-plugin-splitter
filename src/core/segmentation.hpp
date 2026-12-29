#pragma once

#include "split.hpp"

#include <string>
#include <vector>

namespace splitter {

enum class SegmentKind { word, number, punctuation, whitespace, other, sentence };

struct Segment {
    Span span;
    SegmentKind kind;
};

// Locale is a BCP-47/ICU locale name; empty selects the deterministic "root"
// locale. Invalid or non-ASCII locale names are rejected. Ranges cover the
// complete input, in source order; punctuation and whitespace are included.
std::vector<Segment> words(std::u16string_view input, std::u16string_view locale,
                           const Limits& limits);
std::vector<Segment> sentences(std::u16string_view input, std::u16string_view locale,
                               const Limits& limits);

struct IdentifierOptions {
    // false: digit runs attach to the preceding token ("Server2").
    // true: digit runs become their own tokens.
    bool separate_digits = false;
};

// Splits identifiers on runs of characters that are not letters, numbers or
// combining marks. Boundaries: lower->upper; acronym run before Upper+lower;
// optional digit transitions. Uncased scripts do not create case boundaries.
std::vector<Span> identifiers(std::u16string_view input, IdentifierOptions options,
                              const Limits& limits);

} // namespace splitter
