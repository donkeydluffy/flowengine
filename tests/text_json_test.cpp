// fe_text JSON reader/writer: RFC 8259 conformance, limits and round trips.
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include "flowengine/status.h"
#include "flowengine/text/json.h"

#include "doctest/doctest.h"

namespace {

using fe::text::JsonType;
using fe::text::JsonValue;

JsonValue parse(const std::string& text) {
  fe::Result<JsonValue> value = fe::text::parse_json(text);
  INFO(text);
  INFO(value.status().to_string());
  REQUIRE(value.ok());
  return *value;
}

fe::text::JsonError parse_error(const std::string& text,
                                const fe::text::JsonParseOptions& options = {}) {
  fe::text::JsonError error;
  fe::Result<JsonValue> value = fe::text::parse_json(text, options, &error);
  INFO(text);
  REQUIRE_FALSE(value.ok());
  CHECK(value.status().code() == fe::StatusCode::InvalidArgument);
  CHECK(value.status().message().find(error.message) != std::string::npos);
  return error;
}

}  // namespace

TEST_CASE("valid documents parse into the expected values") {
  CHECK(parse("null").is_null());
  CHECK(parse(" true ").as_bool());
  CHECK_FALSE(parse("false").as_bool());
  CHECK(parse("\"\"").as_string().empty());
  CHECK(parse("[]").size() == 0);
  CHECK(parse("{}").is_object());
  CHECK(parse("\t\r\n [ 1 , 2 ]\n").size() == 2);

  const JsonValue doc = parse(R"({"a": [1, 2.5, "x", true, null], "b": {"c": {}}})");
  REQUIRE(doc.find("a") != nullptr);
  const JsonValue& a = *doc.find("a");
  CHECK(a.items()[0].type() == JsonType::Int);
  CHECK(a.items()[1].type() == JsonType::Double);
  CHECK(a.items()[1].as_double() == 2.5);
  CHECK(a.items()[2].as_string() == "x");
  CHECK(a.items()[4].is_null());
  CHECK(doc.find("b")->find("c")->is_object());
  CHECK(doc.find("missing") == nullptr);
  // Member order is kept.
  CHECK(doc.members()[0].first == "a");
  CHECK(doc.members()[1].first == "b");
}

TEST_CASE("string escapes and unicode") {
  CHECK(parse(R"("\"\\\/\b\f\n\r\t")").as_string() == "\"\\/\b\f\n\r\t");
  CHECK(parse(R"("é")").as_string() == "\xC3\xA9");
  CHECK(parse(R"("€")").as_string() == "\xE2\x82\xAC");
  // Surrogate pair -> U+1F600.
  CHECK(parse(R"("😀")").as_string() == "\xF0\x9F\x98\x80");
  CHECK(parse(R"("\u0000")").as_string() == std::string(1, '\0'));
  // Raw UTF-8 is kept as is.
  CHECK(parse("\"caf\xC3\xA9 \xF0\x9F\x98\x80\"").as_string() == "caf\xC3\xA9 \xF0\x9F\x98\x80");
  // A leading byte order mark is ignored.
  CHECK(parse("\xEF\xBB\xBF[1]").size() == 1);

  CHECK(parse_error(R"("\ud800")").message.find("high surrogate") != std::string::npos);
  CHECK(parse_error(R"("\ud800A")").message.find("high surrogate") != std::string::npos);
  CHECK(parse_error(R"("\udc00")").message.find("lone low surrogate") != std::string::npos);
  CHECK(parse_error(R"("\u12")").message.find("\\u") != std::string::npos);
  CHECK(parse_error(R"("\x41")").message.find("invalid escape") != std::string::npos);
  CHECK(parse_error("\"a\x01\"").message.find("control character") != std::string::npos);
  // Overlong, surrogate, out-of-range and truncated UTF-8.
  CHECK(parse_error("\"\xC0\x80\"").message.find("UTF-8") != std::string::npos);
  CHECK(parse_error("\"\xE0\x80\x80\"").message.find("UTF-8") != std::string::npos);
  CHECK(parse_error("\"\xED\xA0\x80\"").message.find("UTF-8") != std::string::npos);
  CHECK(parse_error("\"\xF4\x90\x80\x80\"").message.find("UTF-8") != std::string::npos);
  CHECK(parse_error("\"\xF5\x80\x80\x80\"").message.find("UTF-8") != std::string::npos);
  CHECK(parse_error("\"\xE2\x82\"").message.find("UTF-8") != std::string::npos);
  CHECK(parse_error("\"abc").message.find("unterminated") != std::string::npos);
}

TEST_CASE("numbers are exact integers within int64/uint64 or finite doubles") {
  constexpr std::int64_t kMin = std::numeric_limits<std::int64_t>::min();
  constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
  CHECK(parse("0").as_int() == 0);
  CHECK(parse("-0").as_int() == 0);
  CHECK(parse("9223372036854775807").type() == JsonType::Int);
  CHECK(parse("9223372036854775807").as_int() == kMax);
  CHECK(parse("-9223372036854775808").type() == JsonType::Int);
  CHECK(parse("-9223372036854775808").as_int() == kMin);
  CHECK(parse("9223372036854775808").type() == JsonType::UInt);
  CHECK(parse("9223372036854775808").as_uint() == 9223372036854775808ULL);
  CHECK(parse("18446744073709551615").as_uint() == std::numeric_limits<std::uint64_t>::max());
  CHECK(parse_error("18446744073709551616").message == "integer out of range");
  CHECK(parse_error("-9223372036854775809").message == "integer out of range");

  CHECK(parse("1.5").type() == JsonType::Double);
  CHECK(parse("-2.5e3").as_double() == -2500.0);
  CHECK(parse("1E2").as_double() == 100.0);
  CHECK(parse("1e-2").as_double() == 0.01);
  CHECK(parse("1.0").type() == JsonType::Double);
  CHECK(parse("1e-400").as_double() == 0.0);
  CHECK(parse_error("1e400").message == "number out of range");

  for (const char* bad : {"01", "-", "+1", "1.", ".5", "1e", "1e+", "0x10", "NaN", "Infinity",
                          "-Infinity", "1.5.2"}) {
    INFO(bad);
    parse_error(bad);
  }
}

TEST_CASE("syntax errors report line and column") {
  fe::text::JsonError error = parse_error("{\n  \"a\": tru\n}");
  CHECK(error.line == 2);
  CHECK(error.column == 8);
  CHECK(error.message.find("literal") != std::string::npos);

  error = parse_error("[1,\n 2,\n]");
  CHECK(error.line == 3);
  CHECK(error.column == 1);

  error = parse_error(R"({"a": 1, "a": 2})");
  CHECK(error.message.find("duplicate key \"a\"") != std::string::npos);
  CHECK(error.column == 10);

  CHECK(parse_error("").message.find("unexpected end") != std::string::npos);
  CHECK(parse_error("1 2").message.find("after the document") != std::string::npos);
  CHECK(parse_error("// c\n1").line == 1);
  CHECK(parse_error("{'a': 1}").column == 2);
  CHECK(parse_error("{\"a\" 1}").message.find("':'") != std::string::npos);
  CHECK(parse_error("[1 2]").message.find("','") != std::string::npos);
  CHECK(parse_error("{\"a\": 1,}").message.find("string key") != std::string::npos);
}

TEST_CASE("depth and size limits") {
  fe::text::JsonParseOptions options;
  options.max_depth = 3;
  CHECK(fe::text::parse_json("[[[1]]]", options).ok());
  CHECK(parse_error("[[[[1]]]]", options).message.find("nesting deeper than 3") !=
        std::string::npos);
  CHECK(parse_error(R"({"a": {"b": {"c": {}}}})", options).message.find("nesting") !=
        std::string::npos);

  // The default depth limit stops runaway nesting with an error, not a stack overflow.
  const std::string deep(100000, '[');
  CHECK(parse_error(deep).message.find("nesting deeper than 128") != std::string::npos);
  CHECK(fe::text::parse_json(std::string(128, '[') + std::string(128, ']')).ok());

  options = {};
  options.max_bytes = 4;
  CHECK(fe::text::parse_json("[1]", options).ok());
  CHECK(parse_error("[1, 2]", options).message.find("larger than 4 bytes") != std::string::npos);
}

TEST_CASE("the writer is deterministic and round-trips") {
  const std::string text =
      R"({"name": "g", "list": [1, -2, 3.25, "a\n\"b\"", true, null], "nested": {"x": {"y": []}, "e": {}}, "big": 18446744073709551615, "neg": -9223372036854775808, "u": "é\u0001"})";
  const JsonValue value = parse(text);
  const std::string pretty = fe::text::write_json(value);
  const std::string compact = fe::text::write_json(value, {0});
  CHECK(parse(pretty) == value);
  CHECK(parse(compact) == value);
  CHECK(fe::text::write_json(parse(pretty)) == pretty);
  CHECK(fe::text::write_json(parse(compact), {0}) == compact);
  CHECK(compact.find('\n') == std::string::npos);
  CHECK(pretty.back() == '\n');
  CHECK(pretty.find("\"list\": [1, -2, 3.25, \"a\\n\\\"b\\\"\", true, null]") != std::string::npos);
  CHECK(compact.find("\\u0001") != std::string::npos);
  CHECK(compact.find("\xC3\xA9") != std::string::npos);

  const std::string expected =
      "{\n  \"a\": [\n    {\n      \"b\": 1\n    }\n  ],\n  \"c\": {}\n}\n";
  CHECK(fe::text::write_json(parse(R"({"a":[{"b":1}],"c":{}})")) == expected);
}

TEST_CASE("doubles are written in the shortest exact form") {
  CHECK(fe::text::format_double(0.1) == "0.1");
  CHECK(fe::text::format_double(1.0) == "1.0");
  CHECK(fe::text::format_double(-0.0) == "-0.0");
  CHECK(fe::text::format_double(2.5e-7) == "2.5e-07");
  CHECK(fe::text::format_double(1e300) == "1e+300");
  CHECK(fe::text::format_double(123456789.0) == "123456789.0");
  CHECK(fe::text::write_json(JsonValue::number(std::nan(""))) == "null\n");
  CHECK(fe::text::write_json(JsonValue::number(std::numeric_limits<double>::infinity()), {0}) ==
        "null");

  std::vector<double> samples = {std::numeric_limits<double>::min(),
                                 std::numeric_limits<double>::max(),
                                 std::numeric_limits<double>::denorm_min(),
                                 1.0 / 3.0,
                                 -2.0 / 7.0,
                                 6.02214076e23};
  double x = 0.7;
  for (int i = 0; i < 200; ++i) {
    x = (x * 3.9) * (1.0 - x);  // logistic map: deterministic, varied mantissas
    samples.push_back(x * std::pow(10.0, (i % 40) - 20));
  }
  for (const double sample : samples) {
    const std::string text = fe::text::format_double(sample);
    INFO(text);
    const JsonValue back = parse(text);
    CHECK(back.type() == JsonType::Double);
    CHECK(back.as_double() == sample);
  }
}

TEST_CASE("value construction and equality") {
  JsonValue object;
  object.set("b", JsonValue::integer(1));
  object.set("a", JsonValue::string("x"));
  object.set("b", JsonValue::integer(2));
  REQUIRE(object.size() == 2);
  CHECK(object.members()[0].first == "b");
  CHECK(object.find("b")->as_int() == 2);

  JsonValue reordered = JsonValue::object();
  reordered.set("a", JsonValue::string("x"));
  reordered.set("b", JsonValue::integer(2));
  CHECK(object == reordered);
  reordered.set("c", JsonValue::null());
  CHECK(object != reordered);

  JsonValue array;
  array.push_back(JsonValue::integer(1));
  CHECK(array.is_array());
  CHECK(JsonValue::integer(1) != JsonValue::number(1.0));
  CHECK(JsonValue::unsigned_integer(5).type() == JsonType::Int);
  CHECK(JsonValue::unsigned_integer(std::numeric_limits<std::uint64_t>::max()).type() ==
        JsonType::UInt);
  CHECK(JsonValue::string("x").as_int() == 0);
  CHECK(fe::text::json_type_name(JsonType::Object) == "object");
}
