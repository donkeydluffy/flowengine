#include "flowengine/log.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <string_view>

#include "flowengine/status.h"

#include "internal/fixed_text.h"
#include "internal/immortal.h"

namespace fe {
namespace {

// Appends " name=value" for the context fields that are set.
template <std::size_t Capacity>
void append_context(detail::FixedText<Capacity>& line, const LogRecord& record) noexcept {
  const auto text = [&line](std::string_view name, std::string_view value) {
    if (!value.empty()) {
      line.append(" ").append(name).append("=").append(value);
    }
  };
  const auto number = [&line](std::string_view name, std::uint64_t value) {
    if (value != 0) {
      line.append(" ").append(name).append("=").append(value);
    }
  };
  text("graph", record.graph);
  text("node", record.node);
  number("run", record.run_id);
  number("plan_run", record.plan_run_id);
  text("phase", record.phase);
  number("epoch", record.config_epoch);
  if (record.has_packet) {
    line.append(" packet=").append(record.packet_id).append(" seq=").append(record.packet_sequence);
  }
}

class StderrLogSink final : public LogSink {
 public:
  void write(const LogRecord& record) noexcept override {
    if (record.level < LogLevel::Warn) {
      return;
    }
    detail::FixedText<2048> line;
    line.append("[flowengine] ").append(log_level_name(record.level)).append(" ");
    line.append(record.component).append(" (").append(status_code_name(record.code)).append(")");
    append_context(line, record);
    line.append(": ").append(record.message).append("\n");
    const std::string_view text = line.view();
    const std::scoped_lock lock(mutex_);
    std::fwrite(text.data(), 1, text.size(), stderr);
  }

 private:
  std::mutex mutex_;
};

}  // namespace

std::string_view log_level_name(LogLevel level) noexcept {
  switch (level) {
    case LogLevel::Trace:
      return "TRACE";
    case LogLevel::Debug:
      return "DEBUG";
    case LogLevel::Info:
      return "INFO";
    case LogLevel::Warn:
      return "WARN";
    case LogLevel::Error:
      return "ERROR";
  }
  return "UNKNOWN";
}

LogSink& default_log_sink() noexcept {
  // Never destroyed, so logging stays valid during static destruction.
  static detail::Immortal<StderrLogSink> instance;
  return instance.get();
}

}  // namespace fe
