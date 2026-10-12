// Machine-readable report of flowengine-soak and flowengine-bench: entries under dotted
// paths ("metrics.rss.growth"), written as nested JSON through fe_text when the tools are
// built with it (FE_WITH_TEXT), else as "path,value" CSV lines (docs/benchmarking.md).
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "flowengine/status.h"

namespace fe::perf {

using ReportValue =
    std::variant<bool, std::int64_t, std::uint64_t, double, std::string, std::vector<std::string>>;

class Report {
 public:
  // Sets the value at `path` (segments separated by '.'), keeping first-insertion order.
  void set(std::string_view path, ReportValue value);
  // Appends `item` to the string list at `path`.
  void append(std::string_view path, std::string item);

  // True when to_text() writes JSON (built with fe_text), false for CSV.
  static bool json() noexcept;
  // The report as JSON or CSV (see json()).
  std::string to_text() const;
  // Writes to_text() to `path`; Unavailable when the file cannot be written.
  Status write(const std::string& path) const;

  struct Entry {
    std::string path;
    ReportValue value;
  };
  const std::vector<Entry>& entries() const noexcept { return entries_; }

 private:
  std::vector<Entry> entries_;
};

}  // namespace fe::perf
