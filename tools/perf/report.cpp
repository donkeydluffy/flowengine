#include "report.h"

#include <cmath>
#include <cstdint>
#include <fstream>
#include <locale>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "flowengine/status.h"

#ifdef FE_PERF_WITH_TEXT
#include "flowengine/text/json.h"
#endif

namespace fe::perf {
namespace {

#ifdef FE_PERF_WITH_TEXT
std::vector<std::string> split_path(std::string_view path) {
  std::vector<std::string> segments;
  std::size_t start = 0;
  while (start <= path.size()) {
    const std::size_t dot = path.find('.', start);
    const std::size_t end = dot == std::string_view::npos ? path.size() : dot;
    segments.emplace_back(path.substr(start, end - start));
    if (dot == std::string_view::npos) {
      break;
    }
    start = dot + 1;
  }
  return segments;
}
#endif

#ifndef FE_PERF_WITH_TEXT
std::string scalar_text(const ReportValue& value) {
  std::ostringstream out;
  out.imbue(std::locale::classic());
  if (const auto* b = std::get_if<bool>(&value)) {
    out << (*b ? "true" : "false");
  } else if (const auto* i = std::get_if<std::int64_t>(&value)) {
    out << *i;
  } else if (const auto* u = std::get_if<std::uint64_t>(&value)) {
    out << *u;
  } else if (const auto* d = std::get_if<double>(&value)) {
    out.precision(17);
    out << *d;
  } else if (const auto* s = std::get_if<std::string>(&value)) {
    out << *s;
  } else {
    const auto& list = std::get<std::vector<std::string>>(value);
    for (std::size_t k = 0; k < list.size(); ++k) {
      out << (k == 0 ? "" : "; ") << list[k];
    }
  }
  return out.str();
}

std::string csv_field(const std::string& text) {
  if (text.find_first_of(",\"\n\r") == std::string::npos) {
    return text;
  }
  std::string quoted = "\"";
  for (const char c : text) {
    quoted += c;
    if (c == '"') {
      quoted += '"';
    }
  }
  return quoted + "\"";
}
#endif

#ifdef FE_PERF_WITH_TEXT
namespace text = fe::text;

text::JsonValue json_value(const ReportValue& value) {
  if (const auto* b = std::get_if<bool>(&value)) {
    return text::JsonValue::boolean(*b);
  }
  if (const auto* i = std::get_if<std::int64_t>(&value)) {
    return text::JsonValue::integer(*i);
  }
  if (const auto* u = std::get_if<std::uint64_t>(&value)) {
    return text::JsonValue::unsigned_integer(*u);
  }
  if (const auto* d = std::get_if<double>(&value)) {
    // Non-finite values (an undefined ratio) are written as null.
    return std::isfinite(*d) ? text::JsonValue::number(*d) : text::JsonValue::null();
  }
  if (const auto* s = std::get_if<std::string>(&value)) {
    return text::JsonValue::string(*s);
  }
  text::JsonValue list = text::JsonValue::array();
  for (const std::string& item : std::get<std::vector<std::string>>(value)) {
    list.push_back(text::JsonValue::string(item));
  }
  return list;
}

// Sets `value` at segments[index..] below `object`, creating intermediate objects.
// NOLINTNEXTLINE(misc-no-recursion): bounded by the path depth
void insert(text::JsonValue& object, const std::vector<std::string>& segments, std::size_t index,
            const ReportValue& value) {
  if (index + 1 == segments.size()) {
    object.set(segments[index], json_value(value));
    return;
  }
  const text::JsonValue* existing = object.find(segments[index]);
  text::JsonValue child =
      existing != nullptr && existing->is_object() ? *existing : text::JsonValue::object();
  insert(child, segments, index + 1, value);
  object.set(segments[index], std::move(child));
}
#endif

}  // namespace

void Report::set(std::string_view path, ReportValue value) {
  for (Entry& entry : entries_) {
    if (entry.path == path) {
      entry.value = std::move(value);
      return;
    }
  }
  entries_.push_back({std::string(path), std::move(value)});
}

void Report::append(std::string_view path, std::string item) {
  for (Entry& entry : entries_) {
    if (entry.path == path) {
      if (auto* list = std::get_if<std::vector<std::string>>(&entry.value)) {
        list->push_back(std::move(item));
        return;
      }
      entry.value = std::vector<std::string>{std::move(item)};
      return;
    }
  }
  entries_.push_back({std::string(path), std::vector<std::string>{std::move(item)}});
}

bool Report::json() noexcept {
#ifdef FE_PERF_WITH_TEXT
  return true;
#else
  return false;
#endif
}

std::string Report::to_text() const {
#ifdef FE_PERF_WITH_TEXT
  text::JsonValue root = text::JsonValue::object();
  for (const Entry& entry : entries_) {
    insert(root, split_path(entry.path), 0, entry.value);
  }
  return text::write_json(root);
#else
  std::string out = "path,value\n";
  for (const Entry& entry : entries_) {
    out += csv_field(entry.path) + "," + csv_field(scalar_text(entry.value)) + "\n";
  }
  return out;
#endif
}

Status Report::write(const std::string& path) const {
  std::ofstream file(path, std::ios::binary | std::ios::trunc);
  const std::string content = to_text();
  file.write(content.data(), static_cast<std::streamsize>(content.size()));
  file.close();
  if (!file) {
    return {StatusCode::Unavailable, "cannot write the report to '" + path + "'"};
  }
  return {};
}

}  // namespace fe::perf
