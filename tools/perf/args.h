// Command-line options of the perf tools: "--name value" options and "--flag" switches.
#pragma once

#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <string_view>

#include "flowengine/status.h"

namespace fe::perf {

class Args {
 public:
  // InvalidArgument for an unknown option, a missing value or a positional argument.
  static Result<Args> parse(int argc, char** argv,
                            const std::set<std::string, std::less<>>& options,
                            const std::set<std::string, std::less<>>& flags);

  bool flag(std::string_view name) const { return flags_.count(name) != 0; }
  bool has(std::string_view name) const { return values_.count(name) != 0; }
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): name, then its fallback
  std::string text(std::string_view name, std::string_view fallback = {}) const;
  // The option as a number in [min, max] (`fallback` when absent); InvalidArgument names the
  // option otherwise.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): fallback, then the range, in order
  Result<double> number(std::string_view name, double fallback, double min, double max) const;
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): fallback, then the range, in order
  Result<std::uint64_t> count(std::string_view name, std::uint64_t fallback, std::uint64_t min,
                              std::uint64_t max) const;

 private:
  std::map<std::string, std::string, std::less<>> values_;
  std::set<std::string, std::less<>> flags_;
};

}  // namespace fe::perf
