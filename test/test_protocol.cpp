#include "protocol.hpp"

#include <cassert>
#include <cmath>
#include <cstdio>
#include <iostream>
#include <locale>
#include <fstream>
#include <sstream>
#include <string>

using namespace crossfeed::protocol;

static void test_escapes() {
    const std::string raw = "a\"b\\c\nd\te\f\fg\rh" + std::string(1, '\x01') + "end";
    Json value = Json::make_string(raw);
    const std::string encoded = dump(value);
    Json decoded;
    assert(parse(encoded, decoded));
    assert(decoded.type == Json::Type::String && decoded.string == raw);
    assert(escape("plain-UTF8 \xC3\xA9 stays") == "plain-UTF8 \xC3\xA9 stays");
    assert(escape("quote:\" slash:/ back:\\") == "quote:\\\" slash:/ back:\\\\");
}

static void test_parse_and_roundtrip() {
    Json doc;
    const std::string input =
        "{\"status\":\"running\",\"enabled\":true,\"level_db\":-10,\"freq_hz\":700,"
        "\"ratio\":0.5,\"limiting\":-1.25,\"tags\":[\"a\",1,null,false],"
        "\"nested\":{\"deep\":[{\"x\":-0}]},\"empty_obj\":{},\"empty_arr\":[]}";
    assert(parse(input, doc));
    assert(doc.type == Json::Type::Object);
    assert(doc.text("status") == "running");
    assert(doc.flag("enabled"));
    assert(doc.numeric("level_db") == -10);
    assert(doc.numeric("freq_hz") == 700);
    assert(doc.numeric("ratio") == 0.5);
    assert(doc.numeric("limiting") == -1.25);
    assert(doc.find("tags") && doc.find("tags")->array.size() == 4);
    assert(doc.find("tags")->array[3].type == Json::Type::Bool && !doc.find("tags")->array[3].boolean);
    assert(doc.find("nested")->find("deep")->array[0].numeric("x") == 0);
    assert(doc.find("empty_obj")->object.empty());
    assert(doc.find("empty_arr")->array.empty());
    assert(doc.text("missing", "fallback") == "fallback");
    assert(doc.numeric("missing", -3.5) == -3.5);
    assert(doc.flag("missing", true));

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
        "",            " ",           "{",           "}",           "{\"a\"",
        "{\"a\":}",    "{\"a\":1,}",  "{\"a\":1} trailing", "{\"a\":1}}",
        "[1,2",        "[1,,2]",      "[1 2]",       "tru",         "truex",
        "nul",         "'strings'",   "\"unterminated", "\"bad\\xescape\"",
        "\"raw\nnewline\"", "01",     "-",           "1.",          "1e",
        ".5",          "+1",          "1 2",         "{\"a\" 1}",   "[}]", "{]",
        "NaN",         "Infinity",   "-Infinity",   "\"\\u12\"",
        "1.0e500",     "-1.0e500",   "1e500",
    };
    for (const char* text : bad) {
        assert(!parse(text, doc));
    }
}

static void test_surrogate_pair() {
    Json doc;
    // U+1F60E (sunglasses) as a surrogate pair decodes to four UTF-8 bytes.
    assert(parse("\"\\uD83D\\uDE0E\"", doc));
    assert(doc.type == Json::Type::String);
    assert(doc.string == "\xF0\x9F\x98\x8E");
    // Lone surrogates degrade to U+FFFD instead of failing.
    assert(parse("\"\\uD83D\"", doc));
    assert(doc.string == "\xEF\xBF\xBD");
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

static void test_depth_and_large_numbers() {
    Json doc;
    const std::string ok_deep = std::string(32, '[') + "1" + std::string(32, ']');
    assert(parse(ok_deep, doc));

    const std::string too_deep = std::string(200, '[') + "1" + std::string(200, ']');
    assert(!parse(too_deep, doc));

    const std::string huge_deep = std::string(100000, '[');
    assert(!parse(huge_deep, doc));

    for (double big : {1e30, -1e300}) {
        const std::string encoded = dump(Json::make_number(big));
        Json parsed;
        assert(parse(encoded, parsed) && parsed.type == Json::Type::Number);
        assert(std::isfinite(parsed.number) && parsed.number == big);
    }
}

int main() {
    test_escapes();
    test_parse_and_roundtrip();
    test_malformed();
    test_surrogate_pair();
    test_golden_status();
    test_comma_locale_independence();
    test_depth_and_large_numbers();
    std::cout << "PASS: strict JSON codec round-trips, escapes, nesting, malformed input, locale safety, and the golden STATUS fixture.\n";
    return 0;
}
