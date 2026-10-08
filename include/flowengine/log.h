// Injectable structured log sink.
#pragma once

#include <cstdint>
#include <string_view>

#include "flowengine/status.h"

namespace fe {

enum class LogLevel : std::uint8_t {
  Trace = 0,
  Debug = 1,
  Info = 2,
  Warn = 3,
  Error = 4,
};

std::string_view log_level_name(LogLevel level) noexcept;

// One log event. The views are only valid for the duration of LogSink::write(); sinks that
// keep records must copy them.
struct LogRecord {
  LogLevel level = LogLevel::Info;
  // Emitting subsystem, e.g. "buffer_pool".
  std::string_view component;
  std::string_view message;
  // Error code associated with the event, Ok when not an error.
  StatusCode code = StatusCode::Ok;
};

// Receives log records. Implementations must be thread-safe and must not throw.
class LogSink {
 public:
  LogSink() = default;
  virtual ~LogSink() = default;
  LogSink(const LogSink&) = delete;
  LogSink& operator=(const LogSink&) = delete;
  LogSink(LogSink&&) = delete;
  LogSink& operator=(LogSink&&) = delete;

  virtual void write(const LogRecord& record) noexcept = 0;
};

// Process-wide default sink: writes Warn and above to stderr. Lives for the whole program.
LogSink& default_log_sink() noexcept;

}  // namespace fe
