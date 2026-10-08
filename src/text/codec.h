// Decoding/encoding helpers shared by the fe_text documents, validation and diff: JSON
// paths, a first-error decoder, strict object readers and enum name tables.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <set>
#include <string>
#include <string_view>
#include <utility>

#include "flowengine/status.h"
#include "flowengine/text/json.h"

namespace fe::text::detail {

// "$.key" or "$[\"odd key\"]" (keys that are not plain identifiers are quoted).
std::string member_path(const std::string& base, std::string_view key);
// "$[3]".
std::string index_path(const std::string& base, std::size_t index);

// Keeps the first decode failure of a pass, as "<path>: <message>".
class Decoder {
 public:
  bool ok() const noexcept { return status_.ok(); }
  const Status& status() const noexcept { return status_; }
  // The JSON path of the first failure.
  const std::string& error_path() const noexcept { return path_; }
  // The first failure's message without its path.
  const std::string& error_message() const noexcept { return message_; }

  void fail(const std::string& path, const std::string& message,
            StatusCode code = StatusCode::InvalidArgument);
  // As fail(), for the document header ("schemaVersion" / "kind" values).
  void fail_header(const std::string& path, const std::string& message,
                   StatusCode code = StatusCode::InvalidArgument);
  // Whether the first failure concerns the document header.
  bool header_failure() const noexcept { return header_; }

 private:
  bool header_ = false;
  Status status_;
  std::string path_;
  std::string message_;
};

template <typename E>
struct EnumName {
  E value;
  std::string_view name;
};

template <typename E, std::size_t N>
using EnumTable = std::array<EnumName<E>, N>;

template <typename E, std::size_t N>
std::string_view enum_name(const EnumTable<E, N>& table, E value) noexcept {
  for (const EnumName<E>& entry : table) {
    if (entry.value == value) {
      return entry.name;
    }
  }
  return "Unknown";
}

// Sets `out` to the value named `name`; false when there is none. (Not std::optional: GCC's
// -O2 -Wmaybe-uninitialized misfires on std::optional of small enums.)
template <typename E, std::size_t N>
bool enum_value(const EnumTable<E, N>& table, std::string_view name, E& out) noexcept {
  for (const EnumName<E>& entry : table) {
    if (entry.name == name) {
      out = entry.value;
      return true;
    }
  }
  return false;
}

template <typename E, std::size_t N>
std::string enum_choices(const EnumTable<E, N>& table) {
  std::string out;
  for (const EnumName<E>& entry : table) {
    out += (out.empty() ? "" : ", ") + std::string(entry.name);
  }
  return out;
}

// Reads one JSON object strictly: every member must be consumed by a getter before
// finish(), which reports the first unknown member. Getters record type errors in the
// decoder and return the fallback.
class ObjectReader {
 public:
  // `value` null (absent) is treated as an empty object; another non-object fails.
  ObjectReader(Decoder& decoder, const JsonValue* value, std::string path);

  const std::string& path() const noexcept { return path_; }
  std::string path_of(std::string_view key) const { return member_path(path_, key); }
  Decoder& decoder() noexcept { return *decoder_; }
  bool present() const noexcept { return value_ != nullptr && value_->is_object(); }

  // Marks `key` as known; nullptr when absent.
  const JsonValue* get(std::string_view key);
  // As get(), failing when absent.
  const JsonValue* require(std::string_view key);

  std::string string(std::string_view key, std::string fallback = {});
  std::string required_string(std::string_view key);
  bool boolean(std::string_view key, bool fallback);
  std::int64_t int64(std::string_view key, std::int64_t fallback,
                     std::int64_t min = std::numeric_limits<std::int64_t>::min(),
                     std::int64_t max = std::numeric_limits<std::int64_t>::max());
  std::uint64_t uint64(std::string_view key, std::uint64_t fallback,
                       std::uint64_t max = std::numeric_limits<std::uint64_t>::max());
  template <typename T>
  T unsigned_value(std::string_view key, T fallback) {
    return static_cast<T>(uint64(key, static_cast<std::uint64_t>(fallback),
                                 static_cast<std::uint64_t>(std::numeric_limits<T>::max())));
  }

  template <typename E, std::size_t N>
  E enumeration(std::string_view key, E fallback, const EnumTable<E, N>& table) {
    const JsonValue* value = get(key);
    if (value == nullptr) {
      return fallback;
    }
    E parsed = fallback;
    if (value->is_string() && enum_value(table, value->as_string(), parsed)) {
      return parsed;
    }
    decoder_->fail(path_of(key), "expected one of " + enum_choices(table));
    return fallback;
  }

  // Fails on the first member no getter asked for.
  void finish();

 private:
  Decoder* decoder_;
  const JsonValue* value_;
  std::string path_;
  std::set<std::string, std::less<>> known_;
};

// Builds a JSON object member by member; put_if() skips values equal to their default
// unless every member is wanted (canonical form for diffs).
class ObjectWriter {
 public:
  explicit ObjectWriter(bool all = false) : all_(all), value_(JsonValue::object()) {}

  void put(std::string key, JsonValue value) { value_.set(std::move(key), std::move(value)); }
  void put_if(std::string key, JsonValue value, bool differs) {
    if (all_ || differs) {
      put(std::move(key), std::move(value));
    }
  }
  bool all() const noexcept { return all_; }
  JsonValue take() { return std::move(value_); }

 private:
  bool all_;
  JsonValue value_;
};

// Type description for messages: "a string", "an integer", ...
std::string describe(const JsonValue& value);

// Length of the UTF-8 sequence starting at text[pos] (1 for ASCII), 0 when it is invalid
// (overlong form, surrogate, code point above U+10FFFF, truncated). Defined in json.cpp.
std::size_t utf8_sequence(std::string_view text, std::size_t pos) noexcept;
// Whether `text` is valid UTF-8, as the parser requires.
bool valid_utf8(std::string_view text) noexcept;

// Records in `errors` the first value the parser would not read back the same: a
// non-finite number (written as null) or a string or key that is not valid UTF-8.
void check_representable(const JsonValue& value, const std::string& path, Decoder& errors);

}  // namespace fe::text::detail
