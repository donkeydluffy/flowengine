#include "flowengine/log.h"

#include <cstdio>
#include <mutex>
#include <string_view>

#include "flowengine/status.h"

#include "internal/fixed_text.h"
#include "internal/immortal.h"

namespace fe {
namespace {

class StderrLogSink final : public LogSink {
 public:
  void write(const LogRecord& record) noexcept override {
    if (record.level < LogLevel::Warn) {
      return;
    }
    detail::FixedText<2048> line;
    line.append("[flowengine] ").append(log_level_name(record.level)).append(" ");
    line.append(record.component).append(" (").append(status_code_name(record.code));
    line.append("): ").append(record.message).append("\n");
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
