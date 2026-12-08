#include "protocol.hpp"

#include <clocale>
#include <cmath>
#include <cstdlib>
#include <iomanip>
#include <locale>
#include <sstream>

namespace crossfeed::protocol {

namespace {

locale_t classic_c_locale() {
    struct ClassicLocale {
        locale_t loc = newlocale(LC_NUMERIC_MASK, "C", nullptr);
        ~ClassicLocale() {
            if (loc) freelocale(loc);
        }
    };
    static const ClassicLocale instance;
    return instance.loc;
}

double parse_classic_double(const char* text) {
    if (locale_t loc = classic_c_locale()) {
        return strtod_l(text, nullptr, loc);
    }
    std::istringstream iss(text);
    iss.imbue(std::locale::classic());
    double v = 0.0;
    iss >> v;
    return v;
}

struct Cursor {
    const char* p;
    const char* end;
};

void skip_ws(Cursor& c) {
    while (c.p < c.end && (*c.p == ' ' || *c.p == '\t' || *c.p == '\n' || *c.p == '\r')) ++c.p;
}

bool parse_value(Cursor& c, Json& out, int depth = 0);

void append_utf8(std::string& target, unsigned codepoint) {
    if (codepoint > 0x10FFFF) codepoint = 0xFFFD;
    if (codepoint < 0x80) {
        target += static_cast<char>(codepoint);
    } else if (codepoint < 0x800) {
        target += static_cast<char>(0xC0 | (codepoint >> 6));
        target += static_cast<char>(0x80 | (codepoint & 0x3F));
    } else if (codepoint < 0x10000) {
        target += static_cast<char>(0xE0 | (codepoint >> 12));
        target += static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F));
        target += static_cast<char>(0x80 | (codepoint & 0x3F));
    } else {
        target += static_cast<char>(0xF0 | (codepoint >> 18));
        target += static_cast<char>(0x80 | ((codepoint >> 12) & 0x3F));
        target += static_cast<char>(0x80 | ((codepoint >> 6) & 0x3F));
        target += static_cast<char>(0x80 | (codepoint & 0x3F));
    }
}

bool parse_hex4(Cursor& c, unsigned& value) {
    if (c.end - c.p < 4) return false;
    value = 0;
    for (int i = 0; i < 4; ++i) {
        const char digit = *c.p++;
        value <<= 4;
        if (digit >= '0' && digit <= '9') value += static_cast<unsigned>(digit - '0');
        else if (digit >= 'a' && digit <= 'f') value += static_cast<unsigned>(digit - 'a' + 10);
        else if (digit >= 'A' && digit <= 'F') value += static_cast<unsigned>(digit - 'A' + 10);
        else return false;
    }
    return true;
}

bool parse_string(Cursor& c, std::string& out) {
    if (c.p >= c.end || *c.p != '"') return false;
    ++c.p;
    out.clear();
    while (c.p < c.end) {
        const char ch = *c.p++;
        if (ch == '"') return true;
        if (static_cast<unsigned char>(ch) < 0x20) return false; // Raw control character.
        if (ch != '\\') {
            out += ch;
            continue;
        }
        if (c.p >= c.end) return false;
        const char escape = *c.p++;
        switch (escape) {
            case '"': out += '"'; break;
            case '\\': out += '\\'; break;
            case '/': out += '/'; break;
            case 'b': out += '\b'; break;
            case 'f': out += '\f'; break;
            case 'n': out += '\n'; break;
            case 'r': out += '\r'; break;
            case 't': out += '\t'; break;
            case 'u': {
                unsigned code = 0;
                if (!parse_hex4(c, code)) return false;
                if (code >= 0xD800 && code <= 0xDBFF && c.end - c.p >= 6 &&
                    c.p[0] == '\\' && c.p[1] == 'u') {
                    Cursor lookahead = {c.p + 2, c.end};
                    unsigned low = 0;
                    if (parse_hex4(lookahead, low) && low >= 0xDC00 && low <= 0xDFFF) {
                        code = 0x10000 + ((code - 0xD800) << 10) + (low - 0xDC00);
                        c = lookahead;
                    } else {
                        code = 0xFFFD; // Lone high surrogate.
                    }
                } else if (code >= 0xD800 && code <= 0xDFFF) {
                    code = 0xFFFD;
                }
                append_utf8(out, code);
                break;
            }
            default: return false;
        }
    }
    return false; // Unterminated string.
}

bool parse_number(Cursor& c, double& out) {
    const char* start = c.p;
    if (c.p < c.end && *c.p == '-') ++c.p;
    if (c.p >= c.end) return false;
    if (*c.p == '0') {
        ++c.p;
    } else if (*c.p >= '1' && *c.p <= '9') {
        while (c.p < c.end && *c.p >= '0' && *c.p <= '9') ++c.p;
    } else {
        return false;
    }
    if (c.p < c.end && *c.p == '.') {
        ++c.p;
        if (c.p >= c.end || *c.p < '0' || *c.p > '9') return false;
        while (c.p < c.end && *c.p >= '0' && *c.p <= '9') ++c.p;
    }
    if (c.p < c.end && (*c.p == 'e' || *c.p == 'E')) {
        ++c.p;
        if (c.p < c.end && (*c.p == '+' || *c.p == '-')) ++c.p;
        if (c.p >= c.end || *c.p < '0' || *c.p > '9') return false;
        while (c.p < c.end && *c.p >= '0' && *c.p <= '9') ++c.p;
    }
    const std::string text(start, c.p);
    out = parse_classic_double(text.c_str());
    if (!std::isfinite(out)) return false;
    return true;
}

bool parse_value(Cursor& c, Json& out, int depth) {
    constexpr int kMaxDepth = 64;
    if (depth > kMaxDepth) return false;
    skip_ws(c);
    if (c.p >= c.end) return false;
    const char ch = *c.p;
    if (ch == '{') {
        ++c.p;
        out = Json{};
        out.type = Json::Type::Object;
        skip_ws(c);
        if (c.p < c.end && *c.p == '}') {
            ++c.p;
            return true;
        }
        while (true) {
            skip_ws(c);
            std::string key;
            if (!parse_string(c, key)) return false;
            skip_ws(c);
            if (c.p >= c.end || *c.p != ':') return false;
            ++c.p;
            Json value;
            if (!parse_value(c, value, depth + 1)) return false;
            out.object.emplace_back(std::move(key), std::move(value));
            skip_ws(c);
            if (c.p >= c.end) return false;
            if (*c.p == ',') {
                ++c.p;
                continue;
            }
            if (*c.p == '}') {
                ++c.p;
                return true;
            }
            return false;
        }
    }
    if (ch == '[') {
        ++c.p;
        out = Json{};
        out.type = Json::Type::Array;
        skip_ws(c);
        if (c.p < c.end && *c.p == ']') {
            ++c.p;
            return true;
        }
        while (true) {
            Json value;
            if (!parse_value(c, value, depth + 1)) return false;
            out.array.push_back(std::move(value));
            skip_ws(c);
            if (c.p >= c.end) return false;
            if (*c.p == ',') {
                ++c.p;
                continue;
            }
            if (*c.p == ']') {
                ++c.p;
                return true;
            }
            return false;
        }
    }
    if (ch == '"') {
        out = Json{};
        out.type = Json::Type::String;
        return parse_string(c, out.string);
    }
    if (ch == 't' && c.end - c.p >= 4) {
        if (std::string(c.p, c.p + 4) != "true") return false;
        c.p += 4;
        out = Json::make_bool(true);
        return true;
    }
    if (ch == 'f' && c.end - c.p >= 5) {
        if (std::string(c.p, c.p + 5) != "false") return false;
        c.p += 5;
        out = Json::make_bool(false);
        return true;
    }
    if (ch == 'n' && c.end - c.p >= 4) {
        if (std::string(c.p, c.p + 4) != "null") return false;
        c.p += 4;
        out = Json{};
        return true;
    }
    double number = 0;
    if (!parse_number(c, number)) return false;
    out = Json::make_number(number);
    return true;
}

void dump_string(const std::string& text, std::string& out) {
    out += '"';
    out += escape(text);
    out += '"';
}

void dump_number(double value, std::string& out) {
    if (!std::isfinite(value)) {
        out += "null"; // JSON cannot carry NaN or infinities.
        return;
    }
    const double abs_val = std::fabs(value);
    std::ostringstream ss;
    ss.imbue(std::locale::classic());
    // Prefer plain decimal notation: integral values without a fraction,
    // then fixed precision for normal magnitudes until the value round-trips.
    if (abs_val < 1e15 && value == static_cast<double>(static_cast<long long>(value))) {
        ss << static_cast<long long>(value);
        out += ss.str();
        return;
    }
    std::string formatted;
    if (abs_val >= 1e-6 && abs_val < 1e15) {
        ss << std::fixed;
        for (int precision = 1; precision <= 22; ++precision) {
            ss.str("");
            ss.clear();
            ss << std::setprecision(precision) << value;
            formatted = ss.str();
            if (parse_classic_double(formatted.c_str()) == value) {
                out += formatted;
                return;
            }
        }
    }
    // Extreme magnitudes or deep sub-decimal fractions: use general notation.
    std::ostringstream gs;
    gs.imbue(std::locale::classic());
    for (int precision = 1; precision <= 17; ++precision) {
        gs.str("");
        gs.clear();
        gs << std::setprecision(precision) << value;
        formatted = gs.str();
        if (parse_classic_double(formatted.c_str()) == value) break;
    }
    out += formatted;
}

void dump_value(const Json& value, std::string& out) {
    switch (value.type) {
        case Json::Type::Null: out += "null"; break;
        case Json::Type::Bool: out += value.boolean ? "true" : "false"; break;
        case Json::Type::Number: dump_number(value.number, out); break;
        case Json::Type::String: dump_string(value.string, out); break;
        case Json::Type::Array:
            out += '[';
            for (size_t i = 0; i < value.array.size(); ++i) {
                if (i) out += ',';
                dump_value(value.array[i], out);
            }
            out += ']';
            break;
        case Json::Type::Object:
            out += '{';
            for (size_t i = 0; i < value.object.size(); ++i) {
                if (i) out += ',';
                dump_string(value.object[i].first, out);
                out += ':';
                dump_value(value.object[i].second, out);
            }
            out += '}';
            break;
    }
}

} // namespace

std::string Json::text(const std::string& key, const std::string& fallback) const {
    const Json* found = find(key);
    return found && found->type == Type::String ? found->string : fallback;
}

double Json::numeric(const std::string& key, double fallback) const {
    const Json* found = find(key);
    return found && found->type == Type::Number && std::isfinite(found->number) ? found->number : fallback;
}

bool Json::flag(const std::string& key, bool fallback) const {
    const Json* found = find(key);
    return found && found->type == Type::Bool ? found->boolean : fallback;
}

bool parse(const std::string& text, Json& out) {
    Cursor cursor{text.data(), text.data() + text.size()};
    if (!parse_value(cursor, out)) return false;
    skip_ws(cursor);
    return cursor.p == cursor.end;
}

std::string dump(const Json& value) {
    std::string out;
    dump_value(value, out);
    return out;
}

std::string escape(const std::string& text) {
    static const char hex[] = "0123456789abcdef";
    std::string out;
    out.reserve(text.size());
    for (char raw : text) {
        const unsigned char ch = static_cast<unsigned char>(raw);
        switch (ch) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\b': out += "\\b"; break;
            case '\f': out += "\\f"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (ch < 0x20) {
                    out += "\\u00";
                    out += hex[ch >> 4];
                    out += hex[ch & 0xF];
                } else {
                    out += raw;
                }
        }
    }
    return out;
}

} // namespace crossfeed::protocol
