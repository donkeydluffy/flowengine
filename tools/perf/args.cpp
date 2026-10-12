#include "args.h"

#include <cmath>
#include <cstdint>
#include <locale>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>

#include "flowengine/status.h"

namespace fe::perf {

Result<Args> Args::parse(int argc, char** argv, const std::set<std::string, std::less<>>& options,
                         const std::set<std::string, std::less<>>& flags) {
  Args args;
  for (int i = 1; i < argc; ++i) {
    const std::string arg = argv[i];  // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    if (flags.count(arg) != 0) {
      args.flags_.insert(arg);
    } else if (options.count(arg) != 0) {
      if (i + 1 >= argc) {
        return invalid_argument_error(arg + " needs a value");
      }
      args.values_[arg] = argv[++i];  // NOLINT(cppcoreguidelines-pro-bounds-pointer-arithmetic)
    } else if (arg.rfind("--", 0) == 0) {
      return invalid_argument_error("unknown option " + arg);
    } else {
      return invalid_argument_error("unexpected argument '" + arg + "'");
    }
  }
  return args;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): name, then its fallback
std::string Args::text(std::string_view name, std::string_view fallback) const {
  const auto it = values_.find(name);
  return it != values_.end() ? it->second : std::string(fallback);
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): see the declaration
Result<double> Args::number(std::string_view name, double fallback, double min, double max) const {
  const auto it = values_.find(name);
  if (it == values_.end()) {
    return fallback;
  }
  std::istringstream in(it->second);
  in.imbue(std::locale::classic());
  double value = 0.0;
  in >> value;
  if (in.fail() || !in.eof() || !std::isfinite(value) || value < min || value > max) {
    std::ostringstream message;
    message.imbue(std::locale::classic());
    message << it->first << " must be a number in [" << min << ", " << max << "]";
    return invalid_argument_error(message.str());
  }
  return value;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): see the declaration
Result<std::uint64_t> Args::count(std::string_view name, std::uint64_t fallback, std::uint64_t min,
                                  std::uint64_t max) const {
  const auto it = values_.find(name);
  if (it == values_.end()) {
    return fallback;
  }
  std::uint64_t value = 0;
  bool ok = !it->second.empty() && it->second.size() <= 19;
  for (const char c : it->second) {
    ok = ok && c >= '0' && c <= '9';
    if (ok) {
      value = (value * 10) + static_cast<std::uint64_t>(c - '0');
    }
  }
  if (!ok || value < min || value > max) {
    return invalid_argument_error(it->first + " must be an integer in [" + std::to_string(min) +
                                  ", " + std::to_string(max) + "]");
  }
  return value;
}

}  // namespace fe::perf
