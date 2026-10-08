// JSON values, a strict RFC 8259 parser and a deterministic writer (optional module fe_text,
// CMake option FE_WITH_TEXT; fe_core never depends on it). Self-contained: no third-party
// code.
//
// Parsing is strict: no comments, trailing commas, single quotes, NaN/Infinity, leading
// zeros or unescaped control characters; strings must be valid UTF-8 (\u escapes, including
// surrogate pairs, are decoded to UTF-8, lone surrogates are rejected); duplicate object
// keys are rejected. A leading UTF-8 byte order mark is ignored (RFC 8259 §8.1). Integers
// (no fraction or exponent) are kept exactly: Int for the int64 range, UInt above it up to
// 2^64-1; larger integers are rejected rather than rounded. Other numbers are doubles and
// must be finite. Documents are bounded by JsonParseOptions (size and nesting depth).
//
// Writing is deterministic: object members keep their order, doubles are written in the
// shortest form that reads back to the same value and always carry a '.' or an exponent (so
// they read back as doubles), and non-ASCII text is written as is. write_json(parse_json(
// write_json(v))) == write_json(v) for every value whose strings are valid UTF-8 and whose
// numbers are finite (as every parsed value is).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/status.h"

namespace fe::text {

enum class JsonType : std::uint8_t {
  Null = 0,
  Bool = 1,
  // Integer in the int64 range.
  Int = 2,
  // Integer above the int64 range (up to 2^64-1).
  UInt = 3,
  Double = 4,
  String = 5,
  Array = 6,
  Object = 7,
};

std::string_view json_type_name(JsonType type) noexcept;

// Values are trees whose operations recurse over their nesting; parsed values are bounded by
// JsonParseOptions::max_depth.
// NOLINTBEGIN(misc-no-recursion)
class JsonValue {
 public:
  using Array = std::vector<JsonValue>;
  using Member = std::pair<std::string, JsonValue>;
  // Members in document order; keys are unique.
  using Object = std::vector<Member>;

  // Null.
  JsonValue() noexcept = default;

  static JsonValue null() { return {}; }
  static JsonValue boolean(bool value);
  static JsonValue integer(std::int64_t value);
  // Int when `value` fits int64, else UInt.
  static JsonValue unsigned_integer(std::uint64_t value);
  static JsonValue number(double value);
  static JsonValue string(std::string value);
  static JsonValue array(Array items = {});
  static JsonValue object(Object members = {});

  JsonType type() const noexcept { return type_; }
  bool is_null() const noexcept { return type_ == JsonType::Null; }
  bool is_bool() const noexcept { return type_ == JsonType::Bool; }
  // Int or UInt.
  bool is_integer() const noexcept { return type_ == JsonType::Int || type_ == JsonType::UInt; }
  // Int, UInt or Double.
  bool is_number() const noexcept { return is_integer() || type_ == JsonType::Double; }
  bool is_string() const noexcept { return type_ == JsonType::String; }
  bool is_array() const noexcept { return type_ == JsonType::Array; }
  bool is_object() const noexcept { return type_ == JsonType::Object; }

  // Accessors return a neutral value (false, 0, empty) for another type.
  bool as_bool() const noexcept { return type_ == JsonType::Bool && bool_; }
  // Int only.
  std::int64_t as_int() const noexcept { return type_ == JsonType::Int ? int_ : 0; }
  // UInt, or a non-negative Int.
  std::uint64_t as_uint() const noexcept;
  // Any number (integers converted).
  double as_double() const noexcept;
  const std::string& as_string() const noexcept { return string_; }
  const Array& items() const noexcept { return items_; }
  const Object& members() const noexcept { return members_; }

  // Arrays and objects: number of items / members; 0 otherwise.
  std::size_t size() const noexcept;
  // Objects: the member `key`, nullptr if absent (or not an object).
  const JsonValue* find(std::string_view key) const noexcept;
  // Objects (a null value becomes an empty object): sets or replaces member `key`, keeping
  // the position of a replaced member. Returns the stored value.
  JsonValue& set(std::string key, JsonValue value);
  // Arrays (a null value becomes an empty array): appends `value`.
  JsonValue& push_back(JsonValue value);

  // Structural equality: same type and value; objects compare as sets of members (order
  // does not matter), arrays element by element. Int and UInt never equal Double.
  friend bool operator==(const JsonValue& a, const JsonValue& b) noexcept;
  friend bool operator!=(const JsonValue& a, const JsonValue& b) noexcept { return !(a == b); }

 private:
  JsonType type_ = JsonType::Null;
  bool bool_ = false;
  std::int64_t int_ = 0;
  std::uint64_t uint_ = 0;
  double double_ = 0.0;
  std::string string_;
  Array items_;
  Object members_;
};
// NOLINTEND(misc-no-recursion)

struct JsonParseOptions {
  // Maximum nesting depth of arrays and objects (the top-level value is depth 1).
  std::size_t max_depth = 128;
  // Maximum document size in bytes.
  std::size_t max_bytes = std::size_t{64} << 20U;  // 64 MiB
};

// Where parsing failed: 1-based line and column (in bytes) and what was wrong.
struct JsonError {
  std::size_t line = 0;
  std::size_t column = 0;
  std::string message;
};

// Parses one JSON document. InvalidArgument "line L, column C: <message>" on a syntax error
// or an exceeded limit; `error`, if given, receives the position and message.
Result<JsonValue> parse_json(std::string_view text, const JsonParseOptions& options = {},
                             JsonError* error = nullptr);

struct JsonWriteOptions {
  // Spaces per nesting level; 0 writes everything on one line. With indentation, arrays
  // whose items are all scalars stay on one line.
  int indent = 2;
};

// Serializes `value` (with a trailing newline when indenting). Non-finite doubles, which
// JSON cannot represent, are written as null.
std::string write_json(const JsonValue& value, const JsonWriteOptions& options = {});

// `text` with control characters (C0 below 0x20, DEL and UTF-8 encoded C1 U+0080..U+009F)
// escaped as in JSON strings ("\n", "\u001b", "\u009b"), so text taken from a document
// cannot inject lines or terminal escape sequences into plain-text output.
std::string printable(std::string_view text);

// Shortest decimal text of `value` that reads back to the same double, always with a '.'
// or an exponent ("1.0", "0.1", "1e+300"). Locale-independent.
std::string format_double(double value);

}  // namespace fe::text
