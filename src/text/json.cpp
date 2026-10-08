#include "flowengine/text/json.h"

#include <algorithm>
#include <clocale>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <limits>
#include <locale>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>

#include "flowengine/status.h"

#include "text/codec.h"

namespace fe::text {
namespace detail {

std::size_t utf8_sequence(std::string_view text, std::size_t pos) noexcept {
  const auto lead = static_cast<unsigned char>(text[pos]);
  if (lead < 0x80) {
    return 1;
  }
  std::size_t length = 0;
  unsigned char low = 0x80;
  unsigned char high = 0xBF;
  if (lead >= 0xC2 && lead <= 0xDF) {
    length = 2;
  } else if (lead >= 0xE0 && lead <= 0xEF) {
    length = 3;
    low = lead == 0xE0 ? 0xA0 : 0x80;   // no overlong forms
    high = lead == 0xED ? 0x9F : 0xBF;  // no UTF-16 surrogates
  } else if (lead >= 0xF0 && lead <= 0xF4) {
    length = 4;
    low = lead == 0xF0 ? 0x90 : 0x80;
    high = lead == 0xF4 ? 0x8F : 0xBF;  // at most U+10FFFF
  } else {
    return 0;
  }
  if (pos + length > text.size()) {
    return 0;
  }
  for (std::size_t i = 1; i < length; ++i) {
    const auto c = static_cast<unsigned char>(text[pos + i]);
    const unsigned char min = i == 1 ? low : 0x80;
    const unsigned char max = i == 1 ? high : 0xBF;
    if (c < min || c > max) {
      return 0;
    }
  }
  return length;
}

}  // namespace detail

namespace {

constexpr std::uint64_t kInt64Max =
    static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max());

// strtod with '.' as the decimal point whatever the C locale says. nullopt-like: returns
// false when `text` is not entirely a number or the value overflows.
bool parse_double(std::string_view text, double& out) {
  std::string buffer(text);
  const char* point = std::localeconv()->decimal_point;
  if (point != nullptr && point[0] != '\0' && point[0] != '.') {
    for (char& c : buffer) {
      if (c == '.') {
        c = point[0];
      }
    }
  }
  char* end = nullptr;
  const double value = std::strtod(buffer.c_str(), &end);
  if (end != buffer.c_str() + buffer.size() || !std::isfinite(value)) {
    return false;
  }
  out = value;
  return true;
}

bool is_hex(char c) noexcept {
  return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

unsigned hex_value(char c) noexcept {
  if (c >= '0' && c <= '9') {
    return static_cast<unsigned>(c - '0');
  }
  if (c >= 'a' && c <= 'f') {
    return static_cast<unsigned>(c - 'a' + 10);
  }
  return static_cast<unsigned>(c - 'A' + 10);
}

void append_utf8(std::string& out, std::uint32_t code_point) {
  if (code_point < 0x80U) {
    out += static_cast<char>(code_point);
  } else if (code_point < 0x800U) {
    out += static_cast<char>(0xC0U | (code_point >> 6U));
    out += static_cast<char>(0x80U | (code_point & 0x3FU));
  } else if (code_point < 0x10000U) {
    out += static_cast<char>(0xE0U | (code_point >> 12U));
    out += static_cast<char>(0x80U | ((code_point >> 6U) & 0x3FU));
    out += static_cast<char>(0x80U | (code_point & 0x3FU));
  } else {
    out += static_cast<char>(0xF0U | (code_point >> 18U));
    out += static_cast<char>(0x80U | ((code_point >> 12U) & 0x3FU));
    out += static_cast<char>(0x80U | ((code_point >> 6U) & 0x3FU));
    out += static_cast<char>(0x80U | (code_point & 0x3FU));
  }
}

// Recursive descent; the depth is bounded by JsonParseOptions::max_depth.
// NOLINTBEGIN(misc-no-recursion)
class Parser {
 public:
  Parser(std::string_view text, const JsonParseOptions& options) : text_(text), options_(options) {}

  Result<JsonValue> parse(JsonError* error) {
    JsonValue value;
    bool ok = true;
    if (text_.size() > options_.max_bytes) {
      ok = fail("document is larger than " + std::to_string(options_.max_bytes) + " bytes");
    } else {
      if (text_.substr(0, 3) == "\xEF\xBB\xBF") {
        pos_ = 3;
      }
      skip_whitespace();
      ok = parse_value(value, 1);
      if (ok) {
        skip_whitespace();
        if (pos_ != text_.size()) {
          ok = fail("unexpected content after the document");
        }
      }
    }
    if (!ok) {
      if (error != nullptr) {
        *error = error_;
      }
      return invalid_argument_error("line " + std::to_string(error_.line) + ", column " +
                                    std::to_string(error_.column) + ": " + error_.message);
    }
    return value;
  }

 private:
  bool fail(std::string message) {
    std::size_t line = 1;
    std::size_t column = 1;
    for (std::size_t i = 0; i < pos_ && i < text_.size(); ++i) {
      if (text_[i] == '\n') {
        ++line;
        column = 1;
      } else {
        ++column;
      }
    }
    error_ = JsonError{line, column, std::move(message)};
    return false;
  }

  bool at_end() const noexcept { return pos_ >= text_.size(); }
  char peek() const noexcept { return at_end() ? '\0' : text_[pos_]; }

  void skip_whitespace() noexcept {
    while (!at_end()) {
      const char c = text_[pos_];
      if (c != ' ' && c != '\t' && c != '\n' && c != '\r') {
        return;
      }
      ++pos_;
    }
  }

  bool parse_value(JsonValue& out, std::size_t depth) {
    if (at_end()) {
      return fail("unexpected end of document, expected a value");
    }
    switch (peek()) {
      case '{':
        return parse_object(out, depth);
      case '[':
        return parse_array(out, depth);
      case '"': {
        std::string text;
        if (!parse_string(text)) {
          return false;
        }
        out = JsonValue::string(std::move(text));
        return true;
      }
      case 't':
        return parse_literal("true", JsonValue::boolean(true), out);
      case 'f':
        return parse_literal("false", JsonValue::boolean(false), out);
      case 'n':
        return parse_literal("null", JsonValue::null(), out);
      default:
        if (peek() == '-' || (peek() >= '0' && peek() <= '9')) {
          return parse_number(out);
        }
        return fail(std::string("unexpected character '") + peek() + "'");
    }
  }

  bool parse_literal(std::string_view literal, JsonValue value, JsonValue& out) {
    if (text_.substr(pos_, literal.size()) != literal) {
      return fail("invalid literal, expected '" + std::string(literal) + "'");
    }
    pos_ += literal.size();
    out = std::move(value);
    return true;
  }

  bool enter(std::size_t depth) {
    if (depth > options_.max_depth) {
      return fail("nesting deeper than " + std::to_string(options_.max_depth) + " levels");
    }
    return true;
  }

  bool parse_object(JsonValue& out, std::size_t depth) {
    if (!enter(depth)) {
      return false;
    }
    ++pos_;  // '{'
    out = JsonValue::object();
    skip_whitespace();
    if (peek() == '}') {
      ++pos_;
      return true;
    }
    // Keys are proven unique here, so members are appended directly (JsonValue::set would
    // rescan them: quadratic for large objects).
    std::set<std::string, std::less<>> keys;
    JsonValue::Object members;
    while (true) {
      skip_whitespace();
      if (peek() != '"') {
        return fail("expected a string key");
      }
      const std::size_t key_pos = pos_;
      std::string key;
      if (!parse_string(key)) {
        return false;
      }
      if (!keys.insert(key).second) {
        pos_ = key_pos;
        return fail("duplicate key \"" + key + "\"");
      }
      skip_whitespace();
      if (peek() != ':') {
        return fail("expected ':' after an object key");
      }
      ++pos_;
      skip_whitespace();
      JsonValue value;
      if (!parse_value(value, depth + 1)) {
        return false;
      }
      members.emplace_back(std::move(key), std::move(value));
      skip_whitespace();
      if (peek() == ',') {
        ++pos_;
        continue;
      }
      if (peek() == '}') {
        ++pos_;
        out = JsonValue::object(std::move(members));
        return true;
      }
      return fail("expected ',' or '}' in an object");
    }
  }

  bool parse_array(JsonValue& out, std::size_t depth) {
    if (!enter(depth)) {
      return false;
    }
    ++pos_;  // '['
    out = JsonValue::array();
    skip_whitespace();
    if (peek() == ']') {
      ++pos_;
      return true;
    }
    while (true) {
      skip_whitespace();
      JsonValue value;
      if (!parse_value(value, depth + 1)) {
        return false;
      }
      out.push_back(std::move(value));
      skip_whitespace();
      if (peek() == ',') {
        ++pos_;
        continue;
      }
      if (peek() == ']') {
        ++pos_;
        return true;
      }
      return fail("expected ',' or ']' in an array");
    }
  }

  // Four hex digits after "\u".
  bool parse_hex4(std::uint32_t& out) {
    if (pos_ + 4 > text_.size()) {
      return fail("incomplete \\u escape");
    }
    out = 0;
    for (std::size_t i = 0; i < 4; ++i) {
      const char c = text_[pos_ + i];
      if (!is_hex(c)) {
        return fail("invalid hex digit in a \\u escape");
      }
      out = (out << 4U) | hex_value(c);
    }
    pos_ += 4;
    return true;
  }

  bool parse_escape(std::string& out) {
    ++pos_;  // '\'
    if (at_end()) {
      return fail("unterminated string");
    }
    const char c = text_[pos_++];
    switch (c) {
      case '"':
      case '\\':
      case '/':
        out += c;
        return true;
      case 'b':
        out += '\b';
        return true;
      case 'f':
        out += '\f';
        return true;
      case 'n':
        out += '\n';
        return true;
      case 'r':
        out += '\r';
        return true;
      case 't':
        out += '\t';
        return true;
      case 'u':
        return parse_unicode_escape(out);
      default:
        --pos_;
        return fail(std::string("invalid escape '\\") + c + "'");
    }
  }

  bool parse_unicode_escape(std::string& out) {
    std::uint32_t unit = 0;
    if (!parse_hex4(unit)) {
      return false;
    }
    if (unit >= 0xDC00U && unit <= 0xDFFFU) {
      return fail("lone low surrogate in a \\u escape");
    }
    if (unit >= 0xD800U && unit <= 0xDBFFU) {
      if (text_.substr(pos_, 2) != "\\u") {
        return fail("high surrogate not followed by a low surrogate");
      }
      pos_ += 2;
      std::uint32_t low = 0;
      if (!parse_hex4(low)) {
        return false;
      }
      if (low < 0xDC00U || low > 0xDFFFU) {
        return fail("high surrogate not followed by a low surrogate");
      }
      unit = 0x10000U + ((unit - 0xD800U) << 10U) + (low - 0xDC00U);
    }
    append_utf8(out, unit);
    return true;
  }

  // One raw (unescaped) UTF-8 sequence starting with a byte >= 0x80.
  bool parse_utf8(std::string& out) {
    const std::size_t length = detail::utf8_sequence(text_, pos_);
    if (length == 0) {
      return fail("invalid UTF-8 sequence in a string");
    }
    out.append(text_.substr(pos_, length));
    pos_ += length;
    return true;
  }

  bool parse_string(std::string& out) {
    ++pos_;  // '"'
    while (true) {
      if (at_end()) {
        return fail("unterminated string");
      }
      const char c = text_[pos_];
      if (c == '"') {
        ++pos_;
        return true;
      }
      if (c == '\\') {
        if (!parse_escape(out)) {
          return false;
        }
        continue;
      }
      const auto byte = static_cast<unsigned char>(c);
      if (byte < 0x20U) {
        return fail("unescaped control character in a string");
      }
      if (byte >= 0x80U) {
        if (!parse_utf8(out)) {
          return false;
        }
        continue;
      }
      out += c;
      ++pos_;
    }
  }

  std::size_t digits() noexcept {
    const std::size_t start = pos_;
    while (!at_end() && text_[pos_] >= '0' && text_[pos_] <= '9') {
      ++pos_;
    }
    return pos_ - start;
  }

  bool parse_number(JsonValue& out) {
    const std::size_t start = pos_;
    const bool negative = peek() == '-';
    if (negative) {
      ++pos_;
    }
    const std::size_t int_start = pos_;
    const std::size_t int_digits = digits();
    if (int_digits == 0) {
      return fail("expected a digit");
    }
    if (int_digits > 1 && text_[int_start] == '0') {
      pos_ = int_start;
      return fail("leading zeros are not allowed");
    }
    bool integral = true;
    if (peek() == '.') {
      ++pos_;
      integral = false;
      if (digits() == 0) {
        return fail("expected a digit after '.'");
      }
    }
    if (peek() == 'e' || peek() == 'E') {
      ++pos_;
      integral = false;
      if (peek() == '+' || peek() == '-') {
        ++pos_;
      }
      if (digits() == 0) {
        return fail("expected a digit in the exponent");
      }
    }
    const std::string_view token = text_.substr(start, pos_ - start);
    if (integral) {
      return integer(token.substr(negative ? 1 : 0), negative, start, out);
    }
    double value = 0.0;
    if (!parse_double(token, value)) {
      pos_ = start;
      return fail("number out of range");
    }
    out = JsonValue::number(value);
    return true;
  }

  bool integer(std::string_view magnitude_text, bool negative, std::size_t start, JsonValue& out) {
    std::uint64_t magnitude = 0;
    for (const char c : magnitude_text) {
      const auto digit = static_cast<std::uint64_t>(c - '0');
      if (magnitude > (std::numeric_limits<std::uint64_t>::max() - digit) / 10U) {
        pos_ = start;
        return fail("integer out of range");
      }
      magnitude = (magnitude * 10U) + digit;
    }
    if (negative) {
      if (magnitude > kInt64Max + 1U) {
        pos_ = start;
        return fail("integer out of range");
      }
      out = magnitude == kInt64Max + 1U
                ? JsonValue::integer(std::numeric_limits<std::int64_t>::min())
                : JsonValue::integer(-static_cast<std::int64_t>(magnitude));
      return true;
    }
    out = JsonValue::unsigned_integer(magnitude);
    return true;
  }

  std::string_view text_;
  JsonParseOptions options_;
  std::size_t pos_ = 0;
  JsonError error_;
};
// NOLINTEND(misc-no-recursion)

// Escapes `"`, `\` and control characters (and DEL when `del` is set) of `text`.
void append_escaped_text(std::string& out, std::string_view text, bool del) {
  constexpr std::string_view kHex = "0123456789abcdef";
  for (const char c : text) {
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\b':
        out += "\\b";
        break;
      case '\f':
        out += "\\f";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default: {
        const auto byte = static_cast<unsigned char>(c);
        if (byte < 0x20U || (del && byte == 0x7FU)) {
          out += "\\u00";
          out += kHex[byte >> 4U];
          out += kHex[byte & 0xFU];
        } else {
          out += c;
        }
      }
    }
  }
}

void append_escaped(std::string& out, std::string_view text) {
  out += '"';
  append_escaped_text(out, text, false);
  out += '"';
}

bool is_scalar(const JsonValue& value) noexcept {
  return !value.is_array() && !value.is_object();
}

// Recurses over the value's nesting.
// NOLINTBEGIN(misc-no-recursion)
class Writer {
 public:
  explicit Writer(int indent) : indent_(indent > 0 ? static_cast<std::size_t>(indent) : 0) {}

  std::string finish(const JsonValue& value) {
    write(value, 0);
    if (indent_ > 0) {
      out_ += '\n';
    }
    return std::move(out_);
  }

 private:
  void newline(std::size_t depth) {
    out_ += '\n';
    out_.append(depth * indent_, ' ');
  }

  void write(const JsonValue& value, std::size_t depth) {
    switch (value.type()) {
      case JsonType::Null:
        out_ += "null";
        return;
      case JsonType::Bool:
        out_ += value.as_bool() ? "true" : "false";
        return;
      case JsonType::Int:
        out_ += std::to_string(value.as_int());
        return;
      case JsonType::UInt:
        out_ += std::to_string(value.as_uint());
        return;
      case JsonType::Double:
        out_ += std::isfinite(value.as_double()) ? format_double(value.as_double()) : "null";
        return;
      case JsonType::String:
        append_escaped(out_, value.as_string());
        return;
      case JsonType::Array:
        write_array(value, depth);
        return;
      case JsonType::Object:
        write_object(value, depth);
        return;
    }
  }

  void write_array(const JsonValue& value, std::size_t depth) {
    const JsonValue::Array& items = value.items();
    bool inline_items = indent_ == 0 || items.empty();
    if (!inline_items) {
      inline_items = true;
      for (const JsonValue& item : items) {
        inline_items = inline_items && is_scalar(item);
      }
    }
    out_ += '[';
    for (std::size_t i = 0; i < items.size(); ++i) {
      if (i > 0) {
        out_ += ',';
        if (inline_items && indent_ > 0) {
          out_ += ' ';
        }
      }
      if (!inline_items) {
        newline(depth + 1);
      }
      write(items[i], depth + 1);
    }
    if (!inline_items) {
      newline(depth);
    }
    out_ += ']';
  }

  void write_object(const JsonValue& value, std::size_t depth) {
    const JsonValue::Object& members = value.members();
    out_ += '{';
    for (std::size_t i = 0; i < members.size(); ++i) {
      if (i > 0) {
        out_ += ',';
      }
      if (indent_ > 0) {
        newline(depth + 1);
      }
      append_escaped(out_, members[i].first);
      out_ += indent_ > 0 ? ": " : ":";
      write(members[i].second, depth + 1);
    }
    if (indent_ > 0 && !members.empty()) {
      newline(depth);
    }
    out_ += '}';
  }

  std::size_t indent_;
  std::string out_;
};
// NOLINTEND(misc-no-recursion)

}  // namespace

std::string_view json_type_name(JsonType type) noexcept {
  switch (type) {
    case JsonType::Null:
      return "null";
    case JsonType::Bool:
      return "boolean";
    case JsonType::Int:
    case JsonType::UInt:
      return "integer";
    case JsonType::Double:
      return "number";
    case JsonType::String:
      return "string";
    case JsonType::Array:
      return "array";
    case JsonType::Object:
      return "object";
  }
  return "unknown";
}

JsonValue JsonValue::boolean(bool value) {
  JsonValue v;
  v.type_ = JsonType::Bool;
  v.bool_ = value;
  return v;
}

JsonValue JsonValue::integer(std::int64_t value) {
  JsonValue v;
  v.type_ = JsonType::Int;
  v.int_ = value;
  return v;
}

JsonValue JsonValue::unsigned_integer(std::uint64_t value) {
  if (value <= kInt64Max) {
    return integer(static_cast<std::int64_t>(value));
  }
  JsonValue v;
  v.type_ = JsonType::UInt;
  v.uint_ = value;
  return v;
}

JsonValue JsonValue::number(double value) {
  JsonValue v;
  v.type_ = JsonType::Double;
  v.double_ = value;
  return v;
}

JsonValue JsonValue::string(std::string value) {
  JsonValue v;
  v.type_ = JsonType::String;
  v.string_ = std::move(value);
  return v;
}

JsonValue JsonValue::array(Array items) {
  JsonValue v;
  v.type_ = JsonType::Array;
  v.items_ = std::move(items);
  return v;
}

JsonValue JsonValue::object(Object members) {
  JsonValue v;
  v.type_ = JsonType::Object;
  v.members_ = std::move(members);
  return v;
}

std::uint64_t JsonValue::as_uint() const noexcept {
  if (type_ == JsonType::UInt) {
    return uint_;
  }
  return type_ == JsonType::Int && int_ >= 0 ? static_cast<std::uint64_t>(int_) : 0;
}

double JsonValue::as_double() const noexcept {
  switch (type_) {
    case JsonType::Int:
      return static_cast<double>(int_);
    case JsonType::UInt:
      return static_cast<double>(uint_);
    case JsonType::Double:
      return double_;
    default:
      return 0.0;
  }
}

std::size_t JsonValue::size() const noexcept {
  if (type_ == JsonType::Array) {
    return items_.size();
  }
  return type_ == JsonType::Object ? members_.size() : 0;
}

const JsonValue* JsonValue::find(std::string_view key) const noexcept {
  if (type_ != JsonType::Object) {
    return nullptr;
  }
  for (const Member& member : members_) {
    if (member.first == key) {
      return &member.second;
    }
  }
  return nullptr;
}

JsonValue& JsonValue::set(std::string key, JsonValue value) {
  if (type_ != JsonType::Object) {
    *this = object();
  }
  for (Member& member : members_) {
    if (member.first == key) {
      member.second = std::move(value);
      return member.second;
    }
  }
  members_.emplace_back(std::move(key), std::move(value));
  return members_.back().second;
}

JsonValue& JsonValue::push_back(JsonValue value) {
  if (type_ != JsonType::Array) {
    *this = array();
  }
  items_.push_back(std::move(value));
  return items_.back();
}

// Recurses over the values' nesting.
// NOLINTBEGIN(misc-no-recursion)
bool operator==(const JsonValue& a, const JsonValue& b) noexcept {
  if (a.type_ != b.type_) {
    return false;
  }
  switch (a.type_) {
    case JsonType::Null:
      return true;
    case JsonType::Bool:
      return a.bool_ == b.bool_;
    case JsonType::Int:
      return a.int_ == b.int_;
    case JsonType::UInt:
      return a.uint_ == b.uint_;
    case JsonType::Double:
      // Bitwise-equal values compare equal, including NaN with itself.
      return a.double_ == b.double_ || (std::isnan(a.double_) && std::isnan(b.double_));
    case JsonType::String:
      return a.string_ == b.string_;
    case JsonType::Array:
      return a.items_ == b.items_;
    case JsonType::Object:
      return a.members_.size() == b.members_.size() &&
             std::all_of(a.members_.begin(), a.members_.end(),
                         [&b](const JsonValue::Member& member) {
                           const JsonValue* other = b.find(member.first);
                           return other != nullptr && *other == member.second;
                         });
  }
  return false;
}
// NOLINTEND(misc-no-recursion)

Result<JsonValue> parse_json(std::string_view text, const JsonParseOptions& options,
                             JsonError* error) {
  return Parser(text, options).parse(error);
}

std::string write_json(const JsonValue& value, const JsonWriteOptions& options) {
  return Writer(options.indent).finish(value);
}

std::string printable(std::string_view text) {
  constexpr std::string_view kHex = "0123456789abcdef";
  std::string out;
  out.reserve(text.size());
  for (std::size_t i = 0; i < text.size(); ++i) {
    const char c = text[i];
    const auto byte = static_cast<unsigned char>(c);
    const auto next = i + 1 < text.size() ? static_cast<unsigned char>(text[i + 1]) : 0U;
    if (byte < 0x20U || byte == 0x7FU) {
      append_escaped_text(out, std::string_view(&c, 1), true);
    } else if (byte == 0xC2U && next >= 0x80U && next <= 0x9FU) {
      // C1 control (U+0080..U+009F, e.g. the 8-bit CSI), UTF-8 encoded.
      out += "\\u00";
      out += kHex[next >> 4U];
      out += kHex[next & 0xFU];
      ++i;
    } else {
      out += c;
    }
  }
  return out;
}

std::string format_double(double value) {
  if (!std::isfinite(value)) {
    return "null";
  }
  std::string text;
  for (int precision = 1; precision <= std::numeric_limits<double>::max_digits10; ++precision) {
    std::ostringstream out;
    out.imbue(std::locale::classic());
    out.precision(precision);
    out << value;
    text = out.str();
    double back = 0.0;
    if (parse_double(text, back) && back == value) {
      break;
    }
  }
  if (text.find_first_of(".eE") == std::string::npos) {
    text += ".0";
  }
  return text;
}

}  // namespace fe::text
