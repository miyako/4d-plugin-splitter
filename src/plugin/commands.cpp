#include "support.hpp"
#include "csv.hpp"
#include "icu_runtime.hpp"
#include "segmentation.hpp"

#include <filesystem>
#include <optional>

#ifdef _WIN32
#include <windows.h>
#else
#include <dlfcn.h>
#endif

namespace splitter_plugin {

namespace {

std::filesystem::path data_path() {
#ifdef _WIN32
    HMODULE module = nullptr;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
            GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
            reinterpret_cast<LPCWSTR>(&data_path), &module)) {
        throw splitter::Error("Cannot locate plug-in module");
    }
    wchar_t buffer[32768]{};
    const auto length = GetModuleFileNameW(module, buffer, static_cast<DWORD>(32768));
    if (length == 0 || length >= 32768) throw splitter::Error("Cannot locate plug-in path");
    std::filesystem::path path(std::wstring(buffer, length));
#else
    Dl_info information{};
    if (dladdr(reinterpret_cast<const void*>(&data_path), &information) == 0 ||
        information.dli_fname == nullptr) {
        throw splitter::Error("Cannot locate plug-in path");
    }
    std::filesystem::path path(information.dli_fname);
#endif
    return path.parent_path().parent_path() / "Resources" / "icudt79l.dat";
}

void ensure_icu() { splitter::initialize_icu(data_path()); }

std::u16string text_parameter(PA_PluginParameters params, short index,
                              std::size_t ceiling = 16777216) {
    PA_Unistring* value = PA_GetStringParameter(params, index);
    if (!value) throw splitter::Error("Missing Text parameter");
    return copy_text(*value, ceiling);
}

PA_ObjectRef options_parameter(PA_PluginParameters params, short index) {
    return PA_GetObjectParameter(params, index);
}

PA_long32 long_parameter(PA_PluginParameters params, short index) {
    return PA_GetLongParameter(params, index);
}

} // namespace

enum class ReturnKind { collection, object, text, longint };

ReturnKind return_kind(PA_long32 selector) {
    switch (selector) {
    case 2: case 4: case 5: case 6: case 7: case 8: case 9:
    case 18: case 19: case 20:
        return ReturnKind::collection;
    case 3: case 10: case 13: case 14:
        return ReturnKind::object;
    case 11:
        return ReturnKind::text;
    case 12: case 15: case 16: case 17:
        return ReturnKind::longint;
    default:
        return ReturnKind::collection;
    }
}

void return_failure(PA_long32 selector, PA_PluginParameters params) {
    switch (return_kind(selector)) {
    case ReturnKind::collection: PA_ReturnCollection(params, nullptr); break;
    case ReturnKind::object: PA_ReturnObject(params, nullptr); break;
    case ReturnKind::text: PA_ReturnString(params, nullptr); break;
    case ReturnKind::longint: PA_ReturnLong(params, 0); break;
    }
}

} // namespace splitter_plugin

void run_splitter_extension(PA_long32 selector, PA_PluginParameters params);


namespace splitter_plugin {
namespace {

PA_CollectionRef new_collection() {
    auto collection = PA_CreateCollection();
    check_sdk();
    if (collection == nullptr) throw splitter::Error("Collection allocation failed");
    return collection;
}

PA_ObjectRef new_object() {
    auto object = PA_CreateObject();
    check_sdk();
    if (object == nullptr) throw splitter::Error("Object allocation failed");
    return object;
}

PA_Variable collection_variable(PA_CollectionRef collection) {
    PA_Variable variable{};
    PA_SetCollectionVariable(&variable, collection);
    return variable;
}

PA_Variable object_variable(PA_ObjectRef object) {
    PA_Variable variable{};
    PA_SetObjectVariable(&variable, object);
    return variable;
}

std::u16string substring(std::u16string_view input, splitter::Span span) {
    if (span.start > input.size() || span.length > input.size() - span.start) {
        throw splitter::Error("Invalid result span");
    }
    return std::u16string(input.substr(span.start, span.length));
}

void set_span(PA_ObjectRef object, splitter::Span span) {
    set_property_long(object, u"start", static_cast<PA_long32>(span.start));
    set_property_long(object, u"length", static_cast<PA_long32>(span.length));
}

void set_error(PA_ObjectRef object, const splitter::CsvError& error) {
    auto detail = new_object();
    set_property_long(detail, u"record", static_cast<PA_long32>(error.record));
    set_property_long(detail, u"field", static_cast<PA_long32>(error.field));
    set_property_long(detail, u"offset", static_cast<PA_long32>(error.offset));
    set_property_text(detail, u"message", std::u16string(error.message.begin(), error.message.end()));
    set_property_object(object, u"error", detail);
}

PA_CollectionRef record_collection(std::u16string_view input,
                                   const std::vector<splitter::CsvRecord>& records) {
    auto collection = new_collection();
    for (const auto& record : records) {
        auto row = new_collection();
        for (const auto& field : record.fields) {
            if (!push_text(row, field)) throw splitter::Error("Host collection write failed");
        }
        auto object = new_object();
        set_property_collection(object, u"fields", row);
        set_property_long(object, u"start", static_cast<PA_long32>(record.span.start));
        set_property_long(object, u"length", static_cast<PA_long32>(record.span.length));
        set_property_long(object, u"record", static_cast<PA_long32>(record.record));
        auto variable = object_variable(object);
        if (!push_variable(collection, variable)) {
            PA_ClearVariable(&variable);
            throw splitter::Error("Host collection write failed");
        }
        PA_ClearVariable(&variable);
    }
    return collection;
}

void command_lines(PA_PluginParameters params) {
    const auto text = text_parameter(params, 1);
    auto options = options_parameter(params, 2);
    splitter::Limits limits;
    bool structured = false;
    if (options != nullptr) {
        allowed_keys(options, {u"limits", u"structured"});
        parse_limits(options, limits);
        boolean_option(options, u"structured", structured);
    }
    const auto result = splitter::lines(text, limits);
    auto collection = new_collection();
    for (const auto& line : result) {
        if (structured) {
            auto object = new_object();
            set_property_text(object, u"text", substring(text, line.span));
            set_span(object, line.span);
            set_property_long(object, u"endingStart", static_cast<PA_long32>(line.ending.start));
            set_property_long(object, u"endingLength", static_cast<PA_long32>(line.ending.length));
            set_property_text(object, u"ending", substring(text, line.ending));
            auto variable = object_variable(object);
            if (!push_variable(collection, variable)) {
                PA_ClearVariable(&variable);
                throw splitter::Error("Host collection write failed");
            }
            PA_ClearVariable(&variable);
        } else if (!push_text(collection, substring(text, line.span))) {
            throw splitter::Error("Host collection write failed");
        }
    }
    PA_ReturnCollection(params, collection);
}

void command_partition(PA_PluginParameters params) {
    const auto text = text_parameter(params, 1);
    const auto separator = text_parameter(params, 2);
    const auto flags = long_parameter(params, 3);
    if ((flags & ~1) != 0) throw splitter::Error("Unknown partition flag");
    auto options = options_parameter(params, 4);
    splitter::Limits limits;
    if (options != nullptr) {
        allowed_keys(options, {u"limits"});
        parse_limits(options, limits);
    }
    const auto result = splitter::partition(text, separator, flags == 1, limits);
    auto object = new_object();
    set_property_bool(object, u"found", result.found);
    set_property_text(object, u"before", substring(text, result.before));
    set_property_text(object, u"separator", substring(text, result.separator));
    set_property_text(object, u"after", substring(text, result.after));
    set_property_long(object, u"beforeStart", static_cast<PA_long32>(result.before.start));
    set_property_long(object, u"beforeLength", static_cast<PA_long32>(result.before.length));
    set_property_long(object, u"separatorStart", static_cast<PA_long32>(result.separator.start));
    set_property_long(object, u"separatorLength", static_cast<PA_long32>(result.separator.length));
    set_property_long(object, u"afterStart", static_cast<PA_long32>(result.after.start));
    set_property_long(object, u"afterLength", static_cast<PA_long32>(result.after.length));
    PA_ReturnObject(params, object);
}

} // namespace
} // namespace splitter_plugin

namespace splitter_plugin {
namespace {

enum class TokenMode { literal, literals, regex, graphemes };

constexpr PA_long32 token_mode_regex = 4;
constexpr PA_long32 token_mode_graphemes = 8;
constexpr PA_long32 token_mode_mask = token_mode_regex | token_mode_graphemes;

struct TokenOptions {
    TokenMode mode = TokenMode::literal;
    splitter::Limits limits;
    splitter::RegexFlags regex_flags;
    std::vector<std::u16string> separators;
    std::optional<std::size_t> max_splits;
    bool regex_flags_present = false;
    bool separators_present = false;
    bool retain_separators = false;
};

TokenOptions parse_token_options(PA_ObjectRef object, PA_long32 all_flags) {
    TokenOptions result;
    if ((all_flags & ~token_mode_mask) != 0) {
        throw splitter::Error("Unknown token mode flags");
    }
    const auto modes = all_flags & token_mode_mask;
    if ((modes & token_mode_regex) != 0) result.mode = TokenMode::regex;
    else if ((modes & token_mode_graphemes) != 0) result.mode = TokenMode::graphemes;
    const auto selected_mode = result.mode;
    result.regex_flags.grapheme_dots = modes == token_mode_mask;
    if (object == nullptr) return result;
    allowed_keys(object, {u"mode", u"separators", u"maxSplits", u"regexFlags",
                          u"limits", u"retainSeparators"});
    Variable mode(property(object, u"mode"));
    const bool explicit_mode = !absent(mode.value);
    if (explicit_mode) {
        if (PA_GetVariableKind(mode.value) != eVK_Unistring) {
            throw splitter::Error("Expected mode Text");
        }
        const auto name = copy_text(string_value(mode.value), 32);
        if (name == u"literal") result.mode = TokenMode::literal;
        else if (name == u"literals") result.mode = TokenMode::literals;
        else if (name == u"regex") result.mode = TokenMode::regex;
        else if (name == u"graphemes") result.mode = TokenMode::graphemes;
        else throw splitter::Error("Unknown mode");
        if (modes != 0 && result.mode != selected_mode) {
            throw splitter::Error("Mode flags conflict with options mode");
        }
    }
    parse_limits(object, result.limits);
    Variable maximum(property(object, u"maxSplits"));
    if (!absent(maximum.value)) {
        result.max_splits = integer(maximum.value, std::numeric_limits<std::int32_t>::max(), true);
    }
    Variable separators(property(object, u"separators"));
    if (!absent(separators.value)) {
        result.separators_present = true;
        if (PA_GetVariableKind(separators.value) != eVK_Collection) {
            throw splitter::Error("Expected separators Collection");
        }
        const auto collection = PA_GetCollectionVariable(separators.value);
        if (collection == nullptr) throw splitter::Error("Null separators Collection");
        const auto count = PA_GetCollectionLength(collection);
        check_sdk();
        if (count < 0 || count > 256) throw splitter::Error("Separator count limit exceeded");
        std::size_t units = 0;
        for (PA_long32 index = 0; index < count; ++index) {
            Variable value(PA_GetCollectionElement(collection, index));
            check_sdk();
            if (PA_GetVariableKind(value.value) != eVK_Unistring) {
                throw splitter::Error("Expected Text separator");
            }
            auto text = copy_text(string_value(value.value), 65536);
            if (text.empty() || text.size() > 65536 - units) {
                throw splitter::Error("Invalid separator list");
            }
            units += text.size();
            result.separators.push_back(std::move(text));
        }
        if (!explicit_mode && modes == 0) result.mode = TokenMode::literals;
    }
    Variable regex_flags(property(object, u"regexFlags"));
    if (!absent(regex_flags.value)) {
        result.regex_flags_present = true;
        if (PA_GetVariableKind(regex_flags.value) != eVK_Object ||
            PA_GetObjectVariable(regex_flags.value) == nullptr) {
            throw splitter::Error("Expected regexFlags Object");
        }
        parse_regex_flags(PA_GetObjectVariable(regex_flags.value), result.regex_flags);
    }
    boolean_option(object, u"retainSeparators", result.retain_separators);
    if ((result.separators_present != (result.mode == TokenMode::literals)) ||
        (result.regex_flags_present && result.mode != TokenMode::regex) ||
        (result.mode == TokenMode::graphemes && result.max_splits)) {
        throw splitter::Error("Options conflict with selected mode");
    }
    return result;
}

void command_tokens(PA_PluginParameters params) {
    const auto text = text_parameter(params, 1);
    const auto separator = text_parameter(params, 2);
    const auto flags = long_parameter(params, 3);
    const auto options = parse_token_options(options_parameter(params, 4), flags);
    std::vector<splitter::Token> tokens;
    switch (options.mode) {
    case TokenMode::literal:
        tokens = splitter::tokens_literal(text, separator, options.max_splits,
                                          options.retain_separators, options.limits);
        break;
    case TokenMode::literals:
        tokens = splitter::tokens_literals(text, options.separators, options.max_splits,
                                           options.retain_separators, options.limits);
        break;
    case TokenMode::regex:
        ensure_icu();
        tokens = splitter::tokens_regex(text, separator, options.regex_flags,
                                        options.max_splits, options.retain_separators,
                                        options.limits, false);
        break;
    case TokenMode::graphemes:
        ensure_icu();
        tokens = splitter::tokens_graphemes(text, options.limits, false);
        break;
    }
    auto collection = new_collection();
    for (const auto& token : tokens) {
        auto object = new_object();
        set_property_text(object, u"kind",
                          token.kind == splitter::TokenKind::text ? u"text" : u"delimiter");
        set_property_text(object, u"text", substring(text, token.span));
        set_span(object, token.span);
        auto variable = object_variable(object);
        if (!push_variable(collection, variable)) {
            PA_ClearVariable(&variable);
            throw splitter::Error("Host collection write failed");
        }
        PA_ClearVariable(&variable);
    }
    PA_ReturnCollection(params, collection);
}

} // namespace
} // namespace splitter_plugin

namespace splitter_plugin {
namespace {

PA_ObjectRef match_object(std::u16string_view input, const splitter::Match& match) {
    auto object = new_object();
    set_property_text(object, u"text", substring(input, match.span));
    set_span(object, match.span);
    auto groups = new_collection();
    for (const auto& capture : match.captures) {
        auto group = new_object();
        set_property_bool(group, u"matched", capture.matched);
        set_property_text(group, u"text", substring(input, capture.span));
        set_span(group, capture.span);
        auto variable = object_variable(group);
        if (!push_variable(groups, variable)) {
            PA_ClearVariable(&variable);
            throw splitter::Error("Host collection write failed");
        }
        PA_ClearVariable(&variable);
    }
    set_property_collection(object, u"groups", groups);
    return object;
}

std::optional<std::size_t> max_matches_option(PA_ObjectRef options) {
    Variable value(property(options, u"maxMatches"));
    if (absent(value.value)) return std::nullopt;
    return integer(value.value, std::numeric_limits<std::int32_t>::max(), true);
}

void command_regex_scan(PA_PluginParameters params) {
    const auto text = text_parameter(params, 1);
    const auto pattern = text_parameter(params, 2);
    auto options = options_parameter(params, 3);
    splitter::Limits limits;
    splitter::RegexFlags flags;
    std::optional<std::size_t> maximum;
    if (options != nullptr) {
        allowed_keys(options, {u"regexFlags", u"limits", u"maxMatches"});
        parse_regex_flags_option(options, flags);
        parse_limits(options, limits);
        maximum = max_matches_option(options);
    }
    ensure_icu();
    const auto matches = splitter::regex_matches(text, pattern, flags, maximum, limits);
    auto collection = new_collection();
    for (const auto& match : matches) {
        auto object = match_object(text, match);
        auto variable = object_variable(object);
        if (!push_variable(collection, variable)) {
            PA_ClearVariable(&variable);
            throw splitter::Error("Host collection write failed");
        }
        PA_ClearVariable(&variable);
    }
    PA_ReturnCollection(params, collection);
}

void command_regex_extract(PA_PluginParameters params) {
    const auto text = text_parameter(params, 1);
    const auto pattern = text_parameter(params, 2);
    auto options = options_parameter(params, 3);
    splitter::Limits limits;
    splitter::RegexFlags flags;
    std::optional<std::size_t> maximum;
    std::size_t group = 0;
    if (options != nullptr) {
        allowed_keys(options, {u"regexFlags", u"limits", u"maxMatches", u"group"});
        parse_regex_flags_option(options, flags);
        parse_limits(options, limits);
        maximum = max_matches_option(options);
        group = long_option(options, u"group", std::numeric_limits<std::int32_t>::max(), true);
    }
    ensure_icu();
    const auto matches = splitter::regex_matches(text, pattern, flags, maximum, limits);
    auto collection = new_collection();
    for (const auto& match : matches) {
        std::u16string value;
        if (group == 0) {
            value = substring(text, match.span);
        } else {
            if (group > match.captures.size()) {
                throw splitter::Error("Capture group does not exist");
            }
            const auto& capture = match.captures[group - 1];
            value = capture.matched ? substring(text, capture.span) : std::u16string();
        }
        if (!push_text(collection, value)) {
            throw splitter::Error("Host collection write failed");
        }
    }
    PA_ReturnCollection(params, collection);
}

const char16_t* segment_kind_name(splitter::SegmentKind kind) {
    switch (kind) {
    case splitter::SegmentKind::word: return u"word";
    case splitter::SegmentKind::number: return u"number";
    case splitter::SegmentKind::punctuation: return u"punctuation";
    case splitter::SegmentKind::whitespace: return u"whitespace";
    case splitter::SegmentKind::sentence: return u"sentence";
    default: return u"other";
    }
}

PA_CollectionRef segment_collection(std::u16string_view input,
                                    const std::vector<splitter::Segment>& segments,
                                    bool structured) {
    auto collection = new_collection();
    for (const auto& segment : segments) {
        if (!structured) {
            if (!push_text(collection, substring(input, segment.span))) {
                throw splitter::Error("Host collection write failed");
            }
            continue;
        }
        auto object = new_object();
        set_property_text(object, u"text", substring(input, segment.span));
        set_span(object, segment.span);
        set_property_text(object, u"kind", segment_kind_name(segment.kind));
        auto variable = object_variable(object);
        if (!push_variable(collection, variable)) {
            PA_ClearVariable(&variable);
            throw splitter::Error("Host collection write failed");
        }
        PA_ClearVariable(&variable);
    }
    return collection;
}

void command_words(PA_PluginParameters params) {
    const auto text = text_parameter(params, 1);
    const auto locale = text_parameter(params, 2);
    auto options = options_parameter(params, 3);
    splitter::Limits limits;
    bool structured = false;
    if (options != nullptr) {
        allowed_keys(options, {u"limits", u"structured"});
        parse_limits(options, limits);
        boolean_option(options, u"structured", structured);
    }
    ensure_icu();
    const auto segments = splitter::words(text, locale, limits);
    PA_ReturnCollection(params, segment_collection(text, segments, structured));
}

void command_sentences(PA_PluginParameters params) {
    const auto text = text_parameter(params, 1);
    const auto locale = text_parameter(params, 2);
    auto options = options_parameter(params, 3);
    splitter::Limits limits;
    bool structured = false;
    if (options != nullptr) {
        allowed_keys(options, {u"limits", u"structured"});
        parse_limits(options, limits);
        boolean_option(options, u"structured", structured);
    }
    ensure_icu();
    const auto segments = splitter::sentences(text, locale, limits);
    PA_ReturnCollection(params, segment_collection(text, segments, structured));
}

void command_identifiers(PA_PluginParameters params) {
    const auto text = text_parameter(params, 1);
    auto options = options_parameter(params, 2);
    splitter::Limits limits;
    splitter::IdentifierOptions settings;
    bool structured = false;
    if (options != nullptr) {
        allowed_keys(options, {u"limits", u"separateDigits", u"structured"});
        parse_limits(options, limits);
        boolean_option(options, u"separateDigits", settings.separate_digits);
        boolean_option(options, u"structured", structured);
    }
    const auto spans = splitter::identifiers(text, settings, limits);
    auto collection = new_collection();
    for (const auto& span : spans) {
        if (!structured) {
            if (!push_text(collection, substring(text, span))) {
                throw splitter::Error("Host collection write failed");
            }
            continue;
        }
        auto object = new_object();
        set_property_text(object, u"text", substring(text, span));
        set_span(object, span);
        auto variable = object_variable(object);
        if (!push_variable(collection, variable)) {
            PA_ClearVariable(&variable);
            throw splitter::Error("Host collection write failed");
        }
        PA_ClearVariable(&variable);
    }
    PA_ReturnCollection(params, collection);
}

} // namespace
} // namespace splitter_plugin

namespace splitter_plugin {
namespace {

HandleRegistry<splitter::CsvReader> csv_readers;
HandleRegistry<splitter::CompiledRegex> compiled_patterns;

splitter::CsvDialect csv_dialect(PA_ObjectRef options) {
    splitter::CsvDialect dialect;
    if (options == nullptr) return dialect;
    const auto delimiter = option_text(options, u"delimiter", u",");
    const auto quote = option_text(options, u"quote", u"\"");
    const auto escape = option_text(options, u"escape", u"");
    if (delimiter.size() != 1) throw splitter::Error("CSV delimiter must be one ASCII character");
    if (quote.size() != 1) throw splitter::Error("CSV quote must be one ASCII character");
    if (escape.size() > 1) throw splitter::Error("CSV escape must be one ASCII character");
    dialect.delimiter = delimiter[0];
    dialect.quote = quote[0];
    dialect.escape = escape.empty() ? 0 : escape[0];
    return dialect;
}

PA_CollectionRef rows_collection(const std::vector<splitter::CsvRecord>& records,
                                 std::size_t begin) {
    auto collection = new_collection();
    for (std::size_t index = begin; index < records.size(); ++index) {
        auto row = new_collection();
        for (const auto& field : records[index].fields) {
            if (!push_text(row, field)) throw splitter::Error("Host collection write failed");
        }
        auto variable = collection_variable(row);
        if (!push_variable(collection, variable)) {
            PA_ClearVariable(&variable);
            throw splitter::Error("Host collection write failed");
        }
        PA_ClearVariable(&variable);
    }
    return collection;
}

PA_ObjectRef feed_object(std::u16string_view input, const splitter::CsvFeedResult& result) {
    auto object = new_object();
    set_property_collection(object, u"records", record_collection(input, result.records));
    set_property_bool(object, u"done", result.done);
    if (result.error) set_error(object, *result.error);
    else set_property_null(object, u"error");
    return object;
}

void command_csv_parse(PA_PluginParameters params) {
    const auto text = text_parameter(params, 1);
    auto options = options_parameter(params, 2);
    splitter::Limits limits;
    bool header = false;
    if (options != nullptr) {
        allowed_keys(options, {u"delimiter", u"quote", u"escape", u"header", u"limits"});
        parse_limits(options, limits);
        boolean_option(options, u"header", header);
    }
    const auto dialect = csv_dialect(options);
    const auto result = splitter::csv_parse(text, dialect, limits);
    auto object = new_object();
    set_property_bool(object, u"ok", result.ok);
    set_property_collection(object, u"records", record_collection(text, result.records));
    set_property_collection(object, u"rows", rows_collection(result.records, header ? 1 : 0));
    if (header && !result.records.empty()) {
        auto just_header = new_collection();
        for (const auto& field : result.records[0].fields) {
            if (!push_text(just_header, field)) throw splitter::Error("Host collection write failed");
        }
        set_property_collection(object, u"header", just_header);
    } else {
        set_property_null(object, u"header");
    }
    if (result.error) set_error(object, *result.error);
    else set_property_null(object, u"error");
    PA_ReturnObject(params, object);
}

void command_csv_write(PA_PluginParameters params) {
    const auto collection = PA_GetCollectionParameter(params, 1);
    if (collection == nullptr) throw splitter::Error("Expected rows Collection");
    auto options = options_parameter(params, 2);
    splitter::Limits limits;
    bool formula_protection = false;
    auto newline_name = option_text(options, u"newline", u"crlf");
    if (options != nullptr) {
        allowed_keys(options, {u"delimiter", u"quote", u"escape", u"newline",
                               u"formulaProtection", u"limits"});
        parse_limits(options, limits);
        boolean_option(options, u"formulaProtection", formula_protection);
    }
    const auto dialect = csv_dialect(options);
    splitter::CsvNewline newline = splitter::CsvNewline::crlf;
    if (newline_name == u"lf") newline = splitter::CsvNewline::lf;
    else if (newline_name == u"crlf") newline = splitter::CsvNewline::crlf;
    else if (newline_name == u"cr") newline = splitter::CsvNewline::cr;
    else throw splitter::Error("Unknown CSV newline");
    std::vector<std::vector<std::u16string>> rows;
    const auto count = PA_GetCollectionLength(collection);
    check_sdk();
    for (PA_long32 row_index = 0; row_index < count; ++row_index) {
        Variable row_value(PA_GetCollectionElement(collection, row_index));
        check_sdk();
        if (PA_GetVariableKind(row_value.value) != eVK_Collection) {
            throw splitter::Error("Expected Collection row");
        }
        const auto row = PA_GetCollectionVariable(row_value.value);
        if (row == nullptr) throw splitter::Error("Null Collection row");
        const auto field_count = PA_GetCollectionLength(row);
        check_sdk();
        std::vector<std::u16string> fields;
        for (PA_long32 field_index = 0; field_index < field_count; ++field_index) {
            Variable field(PA_GetCollectionElement(row, field_index));
            check_sdk();
            if (PA_GetVariableKind(field.value) != eVK_Unistring) {
                throw splitter::Error("Expected Text field");
            }
            fields.push_back(copy_text(string_value(field.value), limits.max_input_units));
        }
        rows.push_back(std::move(fields));
    }
    const auto output = splitter::csv_write(rows, dialect, newline, formula_protection, limits);
    return_text(params, output);
}

void command_csv_reader_open(PA_PluginParameters params) {
    auto options = options_parameter(params, 1);
    splitter::Limits limits;
    if (options != nullptr) {
        allowed_keys(options, {u"delimiter", u"quote", u"escape", u"limits"});
        parse_limits(options, limits);
    }
    const auto dialect = csv_dialect(options);
    auto reader = std::make_shared<splitter::CsvReader>(dialect, limits);
    PA_ReturnLong(params, csv_readers.add(std::move(reader)));
}

std::shared_ptr<splitter::CsvReader> csv_reader(PA_PluginParameters params) {
    const auto id = long_parameter(params, 1);
    auto reader = csv_readers.get(id);
    if (!reader) throw splitter::Error("Invalid CSV reader handle");
    return reader;
}

void command_csv_reader_feed(PA_PluginParameters params) {
    auto reader = csv_reader(params);
    const auto chunk = text_parameter(params, 2);
    const auto result = reader->feed(chunk);
    PA_ReturnObject(params, feed_object(chunk, result));
}

void command_csv_reader_finish(PA_PluginParameters params) {
    auto reader = csv_reader(params);
    const auto result = reader->finish();
    PA_ReturnObject(params, feed_object(u"", result));
}

void command_csv_reader_dispose(PA_PluginParameters params) {
    const auto id = long_parameter(params, 1);
    PA_ReturnLong(params, csv_readers.remove(id) ? 1 : 0);
}

void command_pattern_compile(PA_PluginParameters params) {
    const auto pattern = text_parameter(params, 1);
    auto options = options_parameter(params, 2);
    splitter::Limits limits;
    splitter::RegexFlags flags;
    if (options != nullptr) {
        allowed_keys(options, {u"regexFlags", u"limits", u"graphemeDots"});
        parse_regex_flags_option(options, flags);
        parse_limits(options, limits);
        boolean_option(options, u"graphemeDots", flags.grapheme_dots);
    }
    ensure_icu();
    auto pattern_object = std::make_shared<splitter::CompiledRegex>(pattern, flags, limits);
    PA_ReturnLong(params, compiled_patterns.add(std::move(pattern_object)));
}

std::shared_ptr<splitter::CompiledRegex> compiled_pattern(PA_PluginParameters params) {
    const auto id = long_parameter(params, 1);
    auto pattern = compiled_patterns.get(id);
    if (!pattern) throw splitter::Error("Invalid compiled pattern handle");
    return pattern;
}

void command_pattern_dispose(PA_PluginParameters params) {
    const auto id = long_parameter(params, 1);
    PA_ReturnLong(params, compiled_patterns.remove(id) ? 1 : 0);
}

void command_pattern_split(PA_PluginParameters params) {
    auto pattern = compiled_pattern(params);
    const auto text = text_parameter(params, 2);
    auto options = options_parameter(params, 3);
    splitter::Limits limits;
    std::optional<std::size_t> maximum;
    bool trim = false;
    if (options != nullptr) {
        allowed_keys(options, {u"limits", u"maxSplits", u"trimSpaces"});
        parse_limits(options, limits);
        Variable value(property(options, u"maxSplits"));
        if (!absent(value.value)) {
            maximum = integer(value.value, std::numeric_limits<std::int32_t>::max(), true);
        }
        boolean_option(options, u"trimSpaces", trim);
    }
    const auto spans = pattern->split(text, maximum, limits, trim);
    auto collection = new_collection();
    for (const auto& span : spans) {
        if (!push_text(collection, substring(text, span))) {
            throw splitter::Error("Host collection write failed");
        }
    }
    PA_ReturnCollection(params, collection);
}

void command_pattern_scan(PA_PluginParameters params) {
    auto pattern = compiled_pattern(params);
    const auto text = text_parameter(params, 2);
    auto options = options_parameter(params, 3);
    splitter::Limits limits;
    std::optional<std::size_t> maximum;
    if (options != nullptr) {
        allowed_keys(options, {u"limits", u"maxMatches"});
        parse_limits(options, limits);
        maximum = max_matches_option(options);
    }
    const auto matches = pattern->matches(text, maximum, limits);
    auto collection = new_collection();
    for (const auto& match : matches) {
        auto object = match_object(text, match);
        auto variable = object_variable(object);
        if (!push_variable(collection, variable)) {
            PA_ClearVariable(&variable);
            throw splitter::Error("Host collection write failed");
        }
        PA_ClearVariable(&variable);
    }
    PA_ReturnCollection(params, collection);
}

void command_batch(PA_PluginParameters params) {
    const auto inputs_ref = PA_GetCollectionParameter(params, 1);
    if (inputs_ref == nullptr) throw splitter::Error("Expected inputs Collection");
    const auto pattern_text = text_parameter(params, 2);
    // Third argument is reserved for mode flags; only regex mode is accepted.
    const auto flags = long_parameter(params, 3);
    if ((flags & ~token_mode_mask) != 0) throw splitter::Error("Unknown batch flags");
    if ((flags & token_mode_graphemes) != 0) throw splitter::Error("Batch supports regex mode only");
    auto options = options_parameter(params, 4);
    splitter::Limits limits;
    splitter::RegexFlags regex_flags;
    std::optional<std::size_t> maximum;
    bool trim = false;
    if (options != nullptr) {
        allowed_keys(options, {u"regexFlags", u"limits", u"maxSplits", u"trimSpaces"});
        parse_regex_flags_option(options, regex_flags);
        parse_limits(options, limits);
        Variable value(property(options, u"maxSplits"));
        if (!absent(value.value)) {
            maximum = integer(value.value, std::numeric_limits<std::int32_t>::max(), true);
        }
        boolean_option(options, u"trimSpaces", trim);
    }
    if ((flags & token_mode_regex) != 0) {
        // Explicit regex mode is accepted; it is also the only supported mode.
    }
    ensure_icu();
    const splitter::CompiledRegex pattern(pattern_text, regex_flags, limits);
    const auto start = Clock::now();
    std::size_t total_items = 0;
    std::size_t total_units = 0;
    auto result = new_collection();
    const auto count = PA_GetCollectionLength(inputs_ref);
    check_sdk();
    for (PA_long32 index = 0; index < count; ++index) {
        if (Clock::now() - start > std::chrono::milliseconds(limits.operation_budget_ms)) {
            throw splitter::Error("Operation budget exceeded");
        }
        Variable item(PA_GetCollectionElement(inputs_ref, index));
        check_sdk();
        if (PA_GetVariableKind(item.value) != eVK_Unistring) {
            if (!push_null(result)) throw splitter::Error("Host collection write failed");
            continue;
        }
        std::optional<std::u16string> text;
        std::vector<splitter::Span> spans;
        try {
            text.emplace(copy_text(string_value(item.value), limits.max_input_units));
            spans = pattern.split(*text, maximum, limits, trim);
        } catch (const splitter::Error&) {
            // Per-item input/pattern failures are represented by Null.
            if (!push_null(result)) throw splitter::Error("Host collection write failed");
            continue;
        }
        auto row = new_collection();
        for (const auto& span : spans) {
            if (++total_items > limits.max_items) {
                throw splitter::Error("Aggregate item limit exceeded");
            }
            if (span.length > limits.max_output_units - total_units) {
                throw splitter::Error("Aggregate output limit exceeded");
            }
            total_units += span.length;
            if (!push_text(row, substring(*text, span))) {
                throw splitter::Error("Host collection write failed");
            }
        }
        auto variable = collection_variable(row);
        if (!push_variable(result, variable)) {
            PA_ClearVariable(&variable);
            throw splitter::Error("Host collection write failed");
        }
        PA_ClearVariable(&variable);
    }
    PA_ReturnCollection(params, result);
}

} // namespace
} // namespace splitter_plugin

namespace splitter_plugin {
namespace {

void dispatch_extension(PA_long32 selector, PA_PluginParameters params) {
    switch (selector) {
    case 2: command_lines(params); break;
    case 3: command_partition(params); break;
    case 4: command_tokens(params); break;
    case 5: command_regex_scan(params); break;
    case 6: command_regex_extract(params); break;
    case 7: command_words(params); break;
    case 8: command_sentences(params); break;
    case 9: command_identifiers(params); break;
    case 10: command_csv_parse(params); break;
    case 11: command_csv_write(params); break;
    case 12: command_csv_reader_open(params); break;
    case 13: command_csv_reader_feed(params); break;
    case 14: command_csv_reader_finish(params); break;
    case 15: command_csv_reader_dispose(params); break;
    case 16: command_pattern_compile(params); break;
    case 17: command_pattern_dispose(params); break;
    case 18: command_pattern_split(params); break;
    case 19: command_pattern_scan(params); break;
    case 20: command_batch(params); break;
    default: return;
    }
}

} // namespace
} // namespace splitter_plugin

void run_splitter_extension(PA_long32 selector, PA_PluginParameters params) {
    try {
        splitter_plugin::dispatch_extension(selector, params);
    } catch (const splitter::Error&) {
        splitter_plugin::return_failure(selector, params);
    } catch (const std::exception&) {
        std::fputs("Splitter: native operation failed.\n", stderr);
        splitter_plugin::return_failure(selector, params);
    } catch (...) {
        std::fputs("Splitter: unexpected native exception contained.\n", stderr);
        splitter_plugin::return_failure(selector, params);
    }
}
