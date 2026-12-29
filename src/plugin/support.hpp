#pragma once

#include "4DPluginAPI.h"
#include "split.hpp"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstring>
#include <initializer_list>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace splitter_plugin {

using Clock = std::chrono::steady_clock;

struct Variable {
    PA_Variable value;
    bool owned = true;
    explicit Variable(PA_Variable input) : value(input) {}
    Variable(const Variable&) = delete;
    Variable& operator=(const Variable&) = delete;
    ~Variable() {
        if (owned) PA_ClearVariable(&value);
    }
};

struct String {
    PA_Unistring value{};
    explicit String(std::u16string_view text) {
        std::vector<PA_Unichar> buffer;
        buffer.reserve(text.size() + 1);
        for (auto unit : text) buffer.push_back(static_cast<PA_Unichar>(unit));
        buffer.push_back(0);
        value = PA_CreateUnistring(buffer.data());
        if (PA_GetLastError() != eER_NoErr) {
            throw splitter::Error("Host string allocation failed");
        }
    }
    String(const String&) = delete;
    String& operator=(const String&) = delete;
    ~String() { PA_DisposeUnistring(&value); }
};

inline void check_sdk() {
    if (PA_GetLastError() != eER_NoErr) throw splitter::Error("Host SDK operation failed");
}

inline PA_Variable execute(PA_long32 command, PA_Variable* arguments, short count) {
    PA_Variable result = PA_ExecuteCommandByID(command, arguments, count);
    check_sdk();
    return result;
}

inline PA_Variable host_text_variable(std::u16string_view text) {
    String source(text);
    PA_Variable arguments[3]{};
    PA_SetStringVariable(&arguments[0], &source.value);
    PA_SetLongintVariable(&arguments[1], 1);
    PA_SetLongintVariable(&arguments[2], static_cast<PA_long32>(text.size()));
    Variable result(execute(12, arguments, 3)); // Substring, 1-based UTF-16 positions
    if (PA_GetVariableKind(result.value) != eVK_Unistring) {
        throw splitter::Error("Host text allocation failed");
    }
    result.owned = false;
    return result.value;
}

inline std::u16string copy_text(PA_Unistring text, std::size_t ceiling = 16777216) {
    static_assert(sizeof(PA_Unichar) == sizeof(char16_t));
    const auto length = PA_GetUnistringLength(&text);
    if (length < 0 || static_cast<std::size_t>(length) > ceiling) {
        throw splitter::Error("Text limit exceeded");
    }
    std::u16string result(static_cast<std::size_t>(length), u'\0');
    if (length != 0) {
        if (PA_GetUnistring(&text) == nullptr) throw splitter::Error("Invalid host string");
        std::memcpy(result.data(), PA_GetUnistring(&text), result.size() * sizeof(char16_t));
    }
    return result;
}

inline PA_Unistring string_value(PA_Variable value) {
    auto text = PA_GetStringVariable(value);
    check_sdk();
    return text;
}

inline PA_Variable property(PA_ObjectRef object, std::u16string_view name) {
    String key(name);
    PA_Variable result = PA_GetObjectProperty(object, &key.value);
    check_sdk();
    return result;
}

inline void allowed_keys(PA_ObjectRef object, std::initializer_list<std::u16string_view> allowed) {
    PA_Variable arguments[2]{};
    PA_SetObjectVariable(&arguments[0], object);
    arguments[1] = PA_CreateVariable(eVK_ArrayUnicode);
    check_sdk();
    struct ArrayGuard {
        PA_Variable* value;
        ~ArrayGuard() { PA_ClearVariable(value); }
    } guard{&arguments[1]};
    PA_ExecuteCommandByID(1232, arguments, 2);
    check_sdk();
    const auto count = PA_GetArrayNbElements(arguments[1]);
    check_sdk();
    if (count < 0 || static_cast<std::size_t>(count) > allowed.size()) {
        throw splitter::Error("Unknown options");
    }
    for (PA_long32 index = 1; index <= count; ++index) {
        auto text = PA_GetStringInArray(arguments[1], index);
        check_sdk();
        const auto key = copy_text(text, 64);
        if (std::find(allowed.begin(), allowed.end(), key) == allowed.end()) {
            throw splitter::Error("Unknown option");
        }
    }
}

inline bool absent(const PA_Variable& value) {
    return PA_GetVariableKind(value) == eVK_Undefined;
}

inline std::size_t integer(const PA_Variable& value, std::size_t ceiling, bool allow_zero) {
    double number;
    const auto kind = PA_GetVariableKind(value);
    if (kind == eVK_Longint) {
        number = PA_GetLongintVariable(value);
    } else if (kind == eVK_Real) {
        number = PA_GetRealVariable(value);
    } else {
        throw splitter::Error("Expected an integer");
    }
    if (!std::isfinite(number) || std::floor(number) != number ||
        number < (allow_zero ? 0 : 1) || number > static_cast<double>(ceiling)) {
        throw splitter::Error("Integer option outside supported range");
    }
    return static_cast<std::size_t>(number);
}

inline void size_option(PA_ObjectRef object, std::u16string_view name, std::size_t& setting) {
    Variable value(property(object, name));
    if (!absent(value.value)) setting = integer(value.value, setting, false);
}

inline void int_option(PA_ObjectRef object, std::u16string_view name, std::int32_t& setting) {
    Variable value(property(object, name));
    if (!absent(value.value)) {
        setting = static_cast<std::int32_t>(integer(value.value, setting, false));
    }
}

inline void boolean_option(PA_ObjectRef object, std::u16string_view name, bool& setting) {
    Variable value(property(object, name));
    if (!absent(value.value)) {
        if (PA_GetVariableKind(value.value) != eVK_Boolean) {
            throw splitter::Error("Expected a Boolean flag");
        }
        setting = PA_GetBooleanVariable(value.value) != 0;
    }
}

inline void text_option(PA_ObjectRef object, std::u16string_view name, std::u16string& setting,
                        std::size_t ceiling = 65536) {
    Variable value(property(object, name));
    if (!absent(value.value)) {
        if (PA_GetVariableKind(value.value) != eVK_Unistring) {
            throw splitter::Error("Expected a Text option");
        }
        setting = copy_text(string_value(value.value), ceiling);
    }
}

inline PA_long32 long_option(PA_ObjectRef object, std::u16string_view name,
                             PA_long32 ceiling, bool allow_zero = true) {
    Variable value(property(object, name));
    if (absent(value.value)) return 0;
    return static_cast<PA_long32>(integer(value.value, ceiling, allow_zero));
}

inline void parse_limits(PA_ObjectRef options, splitter::Limits& limits) {
    if (options == nullptr) return;
    Variable value(property(options, u"limits"));
    if (absent(value.value)) return;
    if (PA_GetVariableKind(value.value) != eVK_Object ||
        PA_GetObjectVariable(value.value) == nullptr) {
        throw splitter::Error("Expected limits Object");
    }
    const auto settings = PA_GetObjectVariable(value.value);
    allowed_keys(settings, {u"maxInputUnits", u"maxPatternUnits", u"maxItems",
        u"maxOutputUnits", u"regexSteps", u"regexStackBytes", u"operationBudgetMs"});
    size_option(settings, u"maxInputUnits", limits.max_input_units);
    size_option(settings, u"maxPatternUnits", limits.max_pattern_units);
    size_option(settings, u"maxItems", limits.max_items);
    size_option(settings, u"maxOutputUnits", limits.max_output_units);
    int_option(settings, u"regexSteps", limits.regex_steps);
    int_option(settings, u"regexStackBytes", limits.regex_stack_bytes);
    int_option(settings, u"operationBudgetMs", limits.operation_budget_ms);
}

inline void parse_regex_flags(PA_ObjectRef flags_object, splitter::RegexFlags& flags) {
    allowed_keys(flags_object, {u"caseInsensitive", u"multiline", u"dotAll", u"comments",
                                u"unicodeWords", u"unixLines"});
    boolean_option(flags_object, u"caseInsensitive", flags.case_insensitive);
    boolean_option(flags_object, u"multiline", flags.multiline);
    boolean_option(flags_object, u"dotAll", flags.dot_all);
    boolean_option(flags_object, u"comments", flags.comments);
    boolean_option(flags_object, u"unicodeWords", flags.unicode_words);
    boolean_option(flags_object, u"unixLines", flags.unix_lines);
}

inline void parse_regex_flags_option(PA_ObjectRef options, splitter::RegexFlags& flags) {
    if (options == nullptr) return;
    Variable value(property(options, u"regexFlags"));
    if (absent(value.value)) return;
    if (PA_GetVariableKind(value.value) != eVK_Object ||
        PA_GetObjectVariable(value.value) == nullptr) {
        throw splitter::Error("Expected regexFlags Object");
    }
    parse_regex_flags(PA_GetObjectVariable(value.value), flags);
}

inline void set_property_text(PA_ObjectRef object, std::u16string_view name,
                              std::u16string_view text) {
    String key(name);
    Variable value(host_text_variable(text));
    PA_SetObjectProperty(object, &key.value, value.value);
    check_sdk();
}

inline void set_property_long(PA_ObjectRef object, std::u16string_view name, PA_long32 value) {
    String key(name);
    PA_Variable variable{};
    PA_SetLongintVariable(&variable, value);
    PA_SetObjectProperty(object, &key.value, variable);
    check_sdk();
    PA_ClearVariable(&variable);
}

inline void set_property_bool(PA_ObjectRef object, std::u16string_view name, bool value) {
    String key(name);
    PA_Variable variable{};
    PA_SetBooleanVariable(&variable, value);
    PA_SetObjectProperty(object, &key.value, variable);
    check_sdk();
    PA_ClearVariable(&variable);
}

inline void set_property_variable(PA_ObjectRef object, std::u16string_view name,
                                  PA_Variable variable) {
    String key(name);
    PA_SetObjectProperty(object, &key.value, variable);
    check_sdk();
}

inline void set_property_null(PA_ObjectRef object, std::u16string_view name) {
    String key(name);
    PA_Variable variable{};
    variable.fType = eVK_Null;
    PA_SetObjectProperty(object, &key.value, variable);
    check_sdk();
}

inline void set_property_object(PA_ObjectRef object, std::u16string_view name,
                                PA_ObjectRef value) {
    String key(name);
    PA_Variable variable{};
    PA_SetObjectVariable(&variable, value);
    PA_SetObjectProperty(object, &key.value, variable);
    check_sdk();
    PA_ClearVariable(&variable);
}

inline void set_property_collection(PA_ObjectRef object, std::u16string_view name,
                                    PA_CollectionRef value) {
    String key(name);
    PA_Variable variable{};
    PA_SetCollectionVariable(&variable, value);
    PA_SetObjectProperty(object, &key.value, variable);
    check_sdk();
    PA_ClearVariable(&variable);
}

inline bool push_text(PA_CollectionRef collection, std::u16string_view text) {
    Variable value(host_text_variable(text));
    PA_SetCollectionElement(collection, PA_GetCollectionLength(collection), value.value);
    return PA_GetLastError() == eER_NoErr;
}

inline bool push_null(PA_CollectionRef collection) {
    PA_Variable variable{};
    variable.fType = eVK_Null;
    PA_SetCollectionElement(collection, PA_GetCollectionLength(collection), variable);
    return PA_GetLastError() == eER_NoErr;
}

inline bool push_variable(PA_CollectionRef collection, PA_Variable variable) {
    PA_SetCollectionElement(collection, PA_GetCollectionLength(collection), variable);
    return PA_GetLastError() == eER_NoErr;
}

inline void return_null(PA_PluginParameters params) {
    PA_ReturnCollection(params, nullptr);
}

inline void return_object_null(PA_PluginParameters params) {
    PA_ReturnObject(params, nullptr);
}

inline void return_text(PA_PluginParameters params, std::u16string_view text) {
    if (text.find(u'\0') != std::u16string_view::npos) {
        // PA_ReturnString is NUL-terminated; reject rather than silently truncate.
        PA_ReturnString(params, nullptr);
        return;
    }
    std::vector<PA_Unichar> buffer;
    buffer.reserve(text.size() + 1);
    for (auto unit : text) buffer.push_back(static_cast<PA_Unichar>(unit));
    buffer.push_back(0);
    PA_ReturnString(params, buffer.data());
}

template <typename T>
class HandleRegistry {
public:
    static constexpr std::size_t max_handles = 256;
    PA_long32 add(std::shared_ptr<T> value) {
        std::lock_guard<std::mutex> lock(mutex_);
        if (items_.size() >= max_handles) throw splitter::Error("Handle limit exceeded");
        const auto id = next_++;
        items_.emplace(id, std::move(value));
        return id;
    }
    std::shared_ptr<T> get(PA_long32 id) const {
        if (id <= 0) return nullptr;
        std::lock_guard<std::mutex> lock(mutex_);
        const auto found = items_.find(id);
        return found == items_.end() ? nullptr : found->second;
    }
    bool remove(PA_long32 id) {
        if (id <= 0) return false;
        std::lock_guard<std::mutex> lock(mutex_);
        return items_.erase(id) != 0;
    }
    void clear() {
        std::lock_guard<std::mutex> lock(mutex_);
        items_.clear();
    }
private:
    mutable std::mutex mutex_;
    std::unordered_map<PA_long32, std::shared_ptr<T>> items_;
    PA_long32 next_ = 1;
};

inline std::u16string option_text(PA_ObjectRef object, std::u16string_view name,
                                  std::u16string_view fallback = {}) {
    if (object == nullptr) return std::u16string(fallback);
    Variable value(property(object, name));
    if (absent(value.value)) return std::u16string(fallback);
    if (PA_GetVariableKind(value.value) != eVK_Unistring) {
        throw splitter::Error("Expected a Text option");
    }
    return copy_text(string_value(value.value), 1024);
}

} // namespace splitter_plugin
