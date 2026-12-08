#include "protocol.hpp"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <limits>
#include <locale>
#include <sstream>
#include <string>
#include <vector>

using namespace crossfeed::protocol;

static void test_escapes_and_all_control_chars() {
    // Build a string containing every control byte 0x00..0x1F (including NUL),
    // ASCII punctuation, quotes, backslashes, slashes, and multi-byte UTF-8.
    std::string raw;
    for (int c = 0; c < 0x20; ++c) {
        raw.push_back(static_cast<char>(c));
    }
    raw += "a\"b\\c/d plain-UTF8 \xC3\xA9 \xE6\x97\xA5\xE6\x9C\xAC \xF0\x9F\x8E\xA7 end";

    Json value = Json::make_string(raw);
    const std::string encoded = dump(value);
    // Encoded JSON must never contain raw control bytes (< 0x20).
    for (unsigned char ch : encoded) {
        assert(ch >= 0x20);
    }

    Json decoded;
    assert(parse(encoded, decoded));
    assert(decoded.is(Json::Type::String) && decoded.string == raw);
    assert(decoded.string.size() == raw.size());

    // Slash escape \/ is valid on input even though dump() emits unescaped /.
    assert(parse("\"a\\/b\\u0041\\u006a\\u006A\"", decoded));
    assert(decoded.string == "a/bAjj");

    assert(escape("plain-UTF8 \xC3\xA9 stays") == "plain-UTF8 \xC3\xA9 stays");
    assert(escape("quote:\" slash:/ back:\\") == "quote:\\\" slash:/ back:\\\\");
    assert(escape(std::string("\0\x1f", 2)) == "\\u0000\\u001f");
}

static void test_parse_and_roundtrip() {
    Json doc;
    const std::string input =
        " \t\r\n{\"status\":\"running\",\"enabled\":true,\"level_db\":-10,\"freq_hz\":700,"
        "\"ratio\":0.5,\"limiting\":-1.25,\"tags\":[\"a\",1,null,false],"
        "\"nested\":{\"deep\":[{\"x\":-0}]},\"empty_obj\":{},\"empty_arr\":[]} \r\n\t ";
    assert(parse(input, doc));
    assert(doc.is(Json::Type::Object));
    assert(doc.text("status") == "running");
    assert(doc.flag("enabled"));
    assert(doc.numeric("level_db") == -10);
    assert(doc.numeric("freq_hz") == 700);
    assert(doc.numeric("ratio") == 0.5);
    assert(doc.numeric("limiting") == -1.25);
    assert(doc.find("tags") && doc.find("tags")->array.size() == 4);
    assert(doc.find("tags")->array[2].is(Json::Type::Null));
    assert(doc.find("tags")->array[3].is(Json::Type::Bool) && !doc.find("tags")->array[3].boolean);
    assert(doc.find("nested")->find("deep")->array[0].numeric("x") == 0);
    assert(doc.find("empty_obj")->object.empty());
    assert(doc.find("empty_arr")->array.empty());

    // Missing and wrong-typed field lookups return fallbacks safely.
    assert(doc.text("missing", "fallback") == "fallback");
    assert(doc.numeric("missing", -3.5) == -3.5);
    assert(doc.flag("missing", true));
    assert(doc.text("level_db", "not_str") == "not_str");
    assert(doc.numeric("status", 42.0) == 42.0);
    assert(doc.flag("status", true));
    assert(!doc.flag("level_db", false));

    // Non-Object Json::find always returns nullptr, even if `object` vector was touched.
    Json arr;
    arr.type = Json::Type::Array;
    arr.object.emplace_back("ghost", Json::make_number(1));
    assert(arr.find("ghost") == nullptr);
    assert(arr.text("ghost", "fb") == "fb");

    const Json single = Json::object_entry("key", Json::make_bool(true));
    assert(single.is(Json::Type::Object) && single.flag("key"));

    // Dump/parse is a fixpoint and preserves every value.
    const std::string once = dump(doc);
    Json second;
    assert(parse(once, second));
    assert(dump(second) == once);
    assert(second.text("status") == "running" && second.numeric("ratio") == 0.5);
}

static void test_malformed() {
    Json doc;
    const char* bad[] = {
        "",            " ",           "\t\r\n",      "{",           "}",
        "{\"a\"",      "{\"a\":}",    "{\"a\":1,}",  "{\"a\":1} trailing",
        "{\"a\":1}}",  "{1:2}",       "{,\"a\":1}",  "{\"a\":1 \"b\":2}",
        "{\"a\" 1}",   "[1,2",        "[1,,2]",      "[1,2,]",      "[,1]",
        "[1 2]",       "[}]",         "{]",          "]",           "[[[",
        "t",           "tr",          "tru",         "truex",       "true1",
        "f",           "fa",          "fal",         "fals",        "falsehood",
        "n",           "nu",          "nul",         "nullify",
        "'strings'",   "\"unterminated", "\"unterminated\\",
        "\"bad\\xescape\"", "\"bad\\a\"", "\"bad\\0\"",
        "\"raw\nnewline\"", "\"raw\tab\"", "\"raw\rcr\"",
        "01",          "00",          "-01",         "-",           "-.",
        "1.",          "1.e5",        "1e",          "1E",          "1e+",
        "1e-",         "1e+a",        ".5",          "-.5",         "+1",
        "+0",          "1 2",         "NaN",         "Infinity",    "-Infinity",
        "\"\\u\"",     "\"\\u1\"",    "\"\\u12\"",   "\"\\u123\"",  "\"\\u123G\"",
        "1.0e500",     "-1.0e500",    "1e500",       "-1e309",
    };
    for (const char* text : bad) {
        assert(!parse(text, doc));
    }

    // Embedded NUL bytes inside strings or trailing after valid JSON must fail.
    assert(!parse(std::string("\"abc\0def\"", 9), doc));
    assert(!parse(std::string("{}\0", 3), doc));
    assert(!parse(std::string("\0{}", 3), doc));
}

static void test_surrogate_pairs_and_boundaries() {
    Json doc;
    // U+1F60E (sunglasses) as a surrogate pair decodes to four UTF-8 bytes.
    assert(parse("\"\\uD83D\\uDE0E\"", doc));
    assert(doc.is(Json::Type::String));
    assert(doc.string == "\xF0\x9F\x98\x8E");

    // Boundary supplementary planes: U+10000 and U+10FFFF.
    assert(parse("\"\\uD800\\uDC00\"", doc));
    assert(doc.string == "\xF0\x90\x80\x80");
    assert(parse("\"\\uDBFF\\uDFFF\"", doc));
    assert(doc.string == "\xF4\x8F\xBF\xBF");

    // Lone high surrogate at end, before ASCII, or before regular escape -> U+FFFD.
    assert(parse("\"\\uD83D\"", doc) && doc.string == "\xEF\xBF\xBD");
    assert(parse("\"\\uD800A\"", doc) && doc.string == "\xEF\xBF\xBD" "A");
    assert(parse("\"\\uD800\\n\"", doc) && doc.string == "\xEF\xBF\xBD\n");
    assert(parse("\"\\uD800\\u0041\"", doc) && doc.string == "\xEF\xBF\xBD" "A");

    // Lone low surrogate -> U+FFFD.
    assert(parse("\"\\uDC00\"", doc) && doc.string == "\xEF\xBF\xBD");
    assert(parse("\"\\uDFFFx\"", doc) && doc.string == "\xEF\xBF\xBDx");

    // Lone high surrogate immediately followed by a valid surrogate pair:
    // lookahead must not consume the second high surrogate.
    assert(parse("\"\\uD83D\\uD83D\\uDE0E\"", doc));
    assert(doc.string == "\xEF\xBF\xBD\xF0\x9F\x98\x8E");

    // High surrogate followed by malformed \u escape must still fail the parse.
    assert(!parse("\"\\uD83D\\u12\"", doc));
    assert(!parse("\"\\uD83D\\uZZZZ\"", doc));
    assert(!parse("\"\\uD83D\\\"", doc));
}

static void test_golden_status() {
    std::ifstream file("test/fixtures/status.json");
    assert(file.is_open());
    std::stringstream buffer;
    buffer << file.rdbuf();
    std::string fixture = buffer.str();
    while (!fixture.empty() && (fixture.back() == '\n' || fixture.back() == '\r')) fixture.pop_back();
    Json doc;
    assert(parse(fixture, doc));
    // The fixture is stored in canonical dump form: re-emitting matches.
    assert(dump(doc) == fixture);
    // Spot-check fields the GUI and CLI rely on.
    assert(doc.text("status") == "running");
    assert(doc.flag("limiter"));
    assert(doc.numeric("sample_rate") == 48000);
    assert(doc.find("slot_a_level_db") != nullptr);
    assert(doc.find("slot_a_limiter") != nullptr);
}

struct CommaDecimalFacet : std::numpunct<char> {
    char do_decimal_point() const override { return ','; }
};

static void test_comma_locale_independence() {
    const std::locale prev = std::locale::global(std::locale(std::locale::classic(), new CommaDecimalFacet()));
    Json doc;
    doc.type = Json::Type::Object;
    doc.object.emplace_back("level_db", Json::make_number(-9.5));
    doc.object.emplace_back("freq_hz", Json::make_number(650.25));
    doc.object.emplace_back("delay_us", Json::make_number(0.0));
    const std::string encoded = dump(doc);
    assert(encoded == "{\"level_db\":-9.5,\"freq_hz\":650.25,\"delay_us\":0}");
    Json parsed;
    assert(parse(encoded, parsed));
    assert(parsed.numeric("level_db") == -9.5);
    assert(parsed.numeric("freq_hz") == 650.25);
    std::locale::global(prev);
}

static void test_depth_and_number_extremes() {
    Json doc;
    // Exact depth boundary: kMaxDepth is 64 (0..64 inclusive => 64 nested containers + leaf at 64).
    const std::string ok_boundary = std::string(64, '[') + "1" + std::string(64, ']');
    assert(parse(ok_boundary, doc));

    const std::string over_boundary = std::string(65, '[') + "1" + std::string(65, ']');
    assert(!parse(over_boundary, doc));

    const std::string ok_obj_boundary = [&]() {
        std::string s;
        for (int i = 0; i < 64; ++i) s += "{\"k\":";
        s += "1";
        s.append(64, '}');
        return s;
    }();
    assert(parse(ok_obj_boundary, doc));

    const std::string over_obj_boundary = "{\"k\":" + ok_obj_boundary + "}";
    assert(!parse(over_obj_boundary, doc));

    const std::string huge_deep = std::string(100000, '[');
    assert(!parse(huge_deep, doc));

    // Extreme numbers: 0, -0, tiny subnormals, mid decimals, large integers, DBL_MAX.
    const double test_numbers[] = {
        0.0,
        -0.0,
        1.0,
        -1.0,
        -9.5,
        0.123456789,
        1e-6,
        9.999999e-7,
        1e-40,
        -1e-200,
        std::numeric_limits<double>::min(),
        std::numeric_limits<double>::denorm_min(),
        999999999999999.0,
        1e15,
        1e30,
        -1e300,
        std::numeric_limits<double>::max(),
        -std::numeric_limits<double>::max(),
    };
    for (double val : test_numbers) {
        const std::string encoded = dump(Json::make_number(val));
        Json parsed;
        assert(parse(encoded, parsed) && parsed.is(Json::Type::Number));
        assert(std::isfinite(parsed.number) && parsed.number == val);
    }

    // Non-finite numbers serialize safely as JSON null and numeric() falls back.
    for (double bad_num : {std::numeric_limits<double>::quiet_NaN(),
                           std::numeric_limits<double>::infinity(),
                           -std::numeric_limits<double>::infinity()}) {
        assert(dump(Json::make_number(bad_num)) == "null");
        Json obj = Json::object_entry("bad", Json::make_number(bad_num));
        assert(obj.numeric("bad", -7.0) == -7.0);
    }
}

int main() {
    test_escapes_and_all_control_chars();
    test_parse_and_roundtrip();
    test_malformed();
    test_surrogate_pairs_and_boundaries();
    test_golden_status();
    test_comma_locale_independence();
    test_depth_and_number_extremes();
    std::cout << "PASS: strict JSON codec round-trips, all control/UTF-8/surrogate escapes, exact depth boundaries, number extremes, locale safety, and golden STATUS fixture.\n";
    return 0;
}
