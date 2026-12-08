#pragma once

#include <string>
#include <utility>
#include <vector>

namespace crossfeed::protocol {

// Minimal JSON value used by control-side code only (never the audio path).
// Objects keep insertion order so output stays deterministic.
class Json {
public:
    enum class Type { Null, Bool, Number, String, Array, Object };

    Type type = Type::Null;
    bool boolean = false;
    double number = 0;
    std::string string;
    std::vector<Json> array;
    std::vector<std::pair<std::string, Json>> object;

    bool is(Type wanted) const { return type == wanted; }

    // First value stored under `key`, or nullptr when absent.
    const Json* find(const std::string& key) const {
        if (type != Type::Object) return nullptr;
        for (const auto& entry : object)
            if (entry.first == key) return &entry.second;
        return nullptr;
    }

    // Convenience lookups with fallbacks for optional or wrong-typed fields.
    std::string text(const std::string& key, const std::string& fallback = "") const;
    double numeric(const std::string& key, double fallback = 0) const;
    bool flag(const std::string& key, bool fallback = false) const;

    static Json make_string(std::string value) {
        Json json;
        json.type = Type::String;
        json.string = std::move(value);
        return json;
    }
    static Json make_number(double value) {
        Json json;
        json.type = Type::Number;
        json.number = value;
        return json;
    }
    static Json make_bool(bool value) {
        Json json;
        json.type = Type::Bool;
        json.boolean = value;
        return json;
    }
    static Json object_entry(std::string key, Json value) {
        Json json;
        json.type = Type::Object;
        json.object.emplace_back(std::move(key), std::move(value));
        return json;
    }
};

// Strict parse: the entire input must be exactly one JSON value (objects,
// arrays, strings, numbers, booleans, null). Returns false on trailing
// garbage, unterminated strings, invalid escapes, or malformed numbers.
bool parse(const std::string& text, Json& out);

// Compact, deterministic serialization. Numbers use the shortest form that
// round-trips through the parser; strings pass through escape().
std::string dump(const Json& value);

// JSON string escaping: quotes, backslash, and control characters. UTF-8
// bytes pass through unchanged.
std::string escape(const std::string& text);

} // namespace crossfeed::protocol
