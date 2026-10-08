#include "flowengine/status.h"

#include <cstdlib>
#include <string>
#include <string_view>
#include <utility>

#include "flowengine/log.h"

namespace fe {

std::string_view status_code_name(StatusCode code) noexcept {
  switch (code) {
    case StatusCode::Ok:
      return "Ok";
    case StatusCode::Cancelled:
      return "Cancelled";
    case StatusCode::Unknown:
      return "Unknown";
    case StatusCode::InvalidArgument:
      return "InvalidArgument";
    case StatusCode::DeadlineExceeded:
      return "DeadlineExceeded";
    case StatusCode::NotFound:
      return "NotFound";
    case StatusCode::AlreadyExists:
      return "AlreadyExists";
    case StatusCode::PermissionDenied:
      return "PermissionDenied";
    case StatusCode::ResourceExhausted:
      return "ResourceExhausted";
    case StatusCode::FailedPrecondition:
      return "FailedPrecondition";
    case StatusCode::Aborted:
      return "Aborted";
    case StatusCode::OutOfRange:
      return "OutOfRange";
    case StatusCode::Unimplemented:
      return "Unimplemented";
    case StatusCode::Internal:
      return "Internal";
    case StatusCode::Unavailable:
      return "Unavailable";
    case StatusCode::DataLoss:
      return "DataLoss";
    case StatusCode::EpochConflict:
      return "EpochConflict";
    case StatusCode::RequiresNewGraphRevision:
      return "RequiresNewGraphRevision";
  }
  return "Unknown";
}

Status::Status(StatusCode code, std::string message)
    : code_(code), message_(code == StatusCode::Ok ? std::string() : std::move(message)) {}

std::string Status::to_string() const {
  std::string text(status_code_name(code_));
  if (!message_.empty()) {
    text += ": ";
    text += message_;
  }
  return text;
}

Status invalid_argument_error(std::string message) {
  return {StatusCode::InvalidArgument, std::move(message)};
}
Status failed_precondition_error(std::string message) {
  return {StatusCode::FailedPrecondition, std::move(message)};
}
Status resource_exhausted_error(std::string message) {
  return {StatusCode::ResourceExhausted, std::move(message)};
}
Status out_of_range_error(std::string message) {
  return {StatusCode::OutOfRange, std::move(message)};
}
Status not_found_error(std::string message) {
  return {StatusCode::NotFound, std::move(message)};
}
Status internal_error(std::string message) {
  return {StatusCode::Internal, std::move(message)};
}

namespace detail {

void fail_fast(const char* what) noexcept {
  LogRecord record;
  record.level = LogLevel::Error;
  record.component = "fe";
  record.message = what;
  record.code = StatusCode::Internal;
  default_log_sink().write(record);
  std::abort();
}

}  // namespace detail
}  // namespace fe
