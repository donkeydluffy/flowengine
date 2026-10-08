#include "text/codec.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

#include "flowengine/status.h"
#include "flowengine/text/json.h"

namespace fe::text::detail {
namespace {

bool plain_key(std::string_view key) noexcept {
  return !key.empty() && std::all_of(key.begin(), key.end(), [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' ||
           c == '-';
  });
}

}  // namespace

std::string member_path(const std::string& base, std::string_view key) {
  if (plain_key(key)) {
    return base + "." + std::string(key);
  }
  std::string quoted;
  for (const char c : key) {
    if (c == '"' || c == '\\') {
      quoted += '\\';
    }
    quoted += c;
  }
  return base + "[\"" + quoted + "\"]";
}

std::string index_path(const std::string& base, std::size_t index) {
  return base + "[" + std::to_string(index) + "]";
}

void Decoder::fail_header(const std::string& path, const std::string& message, StatusCode code) {
  if (status_.ok()) {
    header_ = true;
  }
  fail(path, message, code);
}

void Decoder::fail(const std::string& path, const std::string& message, StatusCode code) {
  if (!status_.ok()) {
    return;
  }
  path_ = path;
  message_ = message;
  status_ = Status(code, path + ": " + message);
}

std::string describe(const JsonValue& value) {
  switch (value.type()) {
    case JsonType::Null:
      return "null";
    case JsonType::Bool:
      return "a boolean";
    case JsonType::Int:
    case JsonType::UInt:
      return "an integer";
    case JsonType::Double:
      return "a number";
    case JsonType::String:
      return "a string";
    case JsonType::Array:
      return "an array";
    case JsonType::Object:
      return "an object";
  }
  return "a value";
}

bool valid_utf8(std::string_view text) noexcept {
  for (std::size_t i = 0; i < text.size();) {
    const std::size_t length = utf8_sequence(text, i);
    if (length == 0) {
      return false;
    }
    i += length;
  }
  return true;
}

// NOLINTNEXTLINE(misc-no-recursion): recurses over the value's nesting.
void check_representable(const JsonValue& value, const std::string& path, Decoder& errors) {
  switch (value.type()) {
    case JsonType::Double:
      if (!std::isfinite(value.as_double())) {
        errors.fail(path, "a non-finite number cannot be represented in JSON");
      }
      return;
    case JsonType::String:
      if (!valid_utf8(value.as_string())) {
        errors.fail(path, "text that is not valid UTF-8 cannot be represented in JSON");
      }
      return;
    case JsonType::Array:
      for (std::size_t i = 0; i < value.size() && errors.ok(); ++i) {
        check_representable(value.items()[i], index_path(path, i), errors);
      }
      return;
    case JsonType::Object:
      for (const JsonValue::Member& member : value.members()) {
        if (!errors.ok()) {
          return;
        }
        if (!valid_utf8(member.first)) {
          errors.fail(path, "a key that is not valid UTF-8 cannot be represented in JSON");
          return;
        }
        check_representable(member.second, member_path(path, member.first), errors);
      }
      return;
    default:
      return;
  }
}

ObjectReader::ObjectReader(Decoder& decoder, const JsonValue* value, std::string path)
    : decoder_(&decoder), value_(value), path_(std::move(path)) {
  if (value_ != nullptr && !value_->is_object()) {
    decoder_->fail(path_, "expected an object, found " + describe(*value_));
  }
}

const JsonValue* ObjectReader::get(std::string_view key) {
  known_.emplace(key);
  return present() ? value_->find(key) : nullptr;
}

const JsonValue* ObjectReader::require(std::string_view key) {
  const JsonValue* value = get(key);
  if (value == nullptr && (value_ == nullptr || value_->is_object())) {
    decoder_->fail(path_, "missing required field \"" + std::string(key) + "\"");
  }
  return value;
}

std::string ObjectReader::string(std::string_view key, std::string fallback) {
  const JsonValue* value = get(key);
  if (value == nullptr) {
    return fallback;
  }
  if (!value->is_string()) {
    decoder_->fail(path_of(key), "expected a string, found " + describe(*value));
    return fallback;
  }
  return value->as_string();
}

std::string ObjectReader::required_string(std::string_view key) {
  const JsonValue* value = require(key);
  if (value == nullptr) {
    return {};
  }
  if (!value->is_string()) {
    decoder_->fail(path_of(key), "expected a string, found " + describe(*value));
    return {};
  }
  return value->as_string();
}

bool ObjectReader::boolean(std::string_view key, bool fallback) {
  const JsonValue* value = get(key);
  if (value == nullptr) {
    return fallback;
  }
  if (!value->is_bool()) {
    decoder_->fail(path_of(key), "expected a boolean, found " + describe(*value));
    return fallback;
  }
  return value->as_bool();
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): fallback, then the range.
std::int64_t ObjectReader::int64(std::string_view key, std::int64_t fallback, std::int64_t min,
                                 std::int64_t max) {
  const JsonValue* value = get(key);
  if (value == nullptr) {
    return fallback;
  }
  if (value->type() != JsonType::Int) {
    decoder_->fail(path_of(key), value->type() == JsonType::UInt
                                     ? "integer out of range"
                                     : "expected an integer, found " + describe(*value));
    return fallback;
  }
  if (value->as_int() < min || value->as_int() > max) {
    decoder_->fail(path_of(key), "value " + std::to_string(value->as_int()) + " is outside [" +
                                     std::to_string(min) + ", " + std::to_string(max) + "]");
    return fallback;
  }
  return value->as_int();
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): fallback, then the bound.
std::uint64_t ObjectReader::uint64(std::string_view key, std::uint64_t fallback,
                                   std::uint64_t max) {
  const JsonValue* value = get(key);
  if (value == nullptr) {
    return fallback;
  }
  if (!value->is_integer() || (value->type() == JsonType::Int && value->as_int() < 0)) {
    decoder_->fail(path_of(key),
                   "expected a non-negative integer, found " +
                       (value->is_integer() ? std::to_string(value->as_int()) : describe(*value)));
    return fallback;
  }
  if (value->as_uint() > max) {
    decoder_->fail(path_of(key), "value " + std::to_string(value->as_uint()) + " is larger than " +
                                     std::to_string(max));
    return fallback;
  }
  return value->as_uint();
}

void ObjectReader::finish() {
  if (!present()) {
    return;
  }
  for (const JsonValue::Member& member : value_->members()) {
    if (known_.count(member.first) == 0) {
      decoder_->fail(path_of(member.first), "unknown field \"" + member.first + "\"");
      return;
    }
  }
}

}  // namespace fe::text::detail
