// Error handling without exceptions: fe::Status and fe::Result<T>.
#pragma once

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>

namespace fe {

// Stable error codes. Values are part of the public contract (logged, serialized by later
// modules); append new codes, never renumber. 32-bit to keep that wire/ABI width fixed.
enum class StatusCode : std::uint32_t {  // NOLINT(performance-enum-size)
  Ok = 0,
  Cancelled = 1,
  Unknown = 2,
  InvalidArgument = 3,
  DeadlineExceeded = 4,
  NotFound = 5,
  AlreadyExists = 6,
  PermissionDenied = 7,
  ResourceExhausted = 8,
  FailedPrecondition = 9,
  Aborted = 10,
  OutOfRange = 11,
  Unimplemented = 12,
  Internal = 13,
  Unavailable = 14,
  DataLoss = 15,
  // A config transaction's expected Config Epoch is not the current one (FR-CONFIG-021).
  EpochConflict = 16,
  // A change that needs a new Graph Revision (a Cold parameter, FR-CONFIG-012).
  RequiresNewGraphRevision = 17,
};

// Returns a stable, human-readable name such as "ResourceExhausted".
std::string_view status_code_name(StatusCode code) noexcept;

// Outcome of an operation: a code plus an optional message. An OK status carries no
// message and never allocates.
class [[nodiscard]] Status {
 public:
  Status() noexcept = default;
  Status(StatusCode code, std::string message);

  static Status ok_status() noexcept { return {}; }

  bool ok() const noexcept { return code_ == StatusCode::Ok; }
  StatusCode code() const noexcept { return code_; }
  const std::string& message() const noexcept { return message_; }

  // "Code: message" (or "Ok").
  std::string to_string() const;

  friend bool operator==(const Status& a, const Status& b) noexcept {
    return a.code_ == b.code_ && a.message_ == b.message_;
  }
  friend bool operator!=(const Status& a, const Status& b) noexcept { return !(a == b); }

 private:
  StatusCode code_ = StatusCode::Ok;
  std::string message_;
};

Status invalid_argument_error(std::string message);
Status failed_precondition_error(std::string message);
Status resource_exhausted_error(std::string message);
Status out_of_range_error(std::string message);
Status not_found_error(std::string message);
Status internal_error(std::string message);

namespace detail {
// Terminates the process after reporting `what` through the default log sink. Used for
// contract violations such as reading the value of a failed Result.
[[noreturn]] void fail_fast(const char* what) noexcept;
}  // namespace detail

// Either a value of type T or a non-OK Status.
template <typename T>
class [[nodiscard]] Result {
  static_assert(!std::is_same_v<std::decay_t<T>, Status>, "Result<Status> is not allowed");
  static_assert(!std::is_reference_v<T>, "Result<T&> is not supported");

 public:
  // Implicit on purpose: keeps `return value;` and `return status;` terse.
  Result(T value) : value_(std::move(value)) {}
  Result(Status status) : status_(std::move(status)) {
    if (status_.ok()) {
      status_ = internal_error("Result constructed from an OK status without a value");
    }
  }

  bool ok() const noexcept { return value_.has_value(); }
  const Status& status() const noexcept { return status_; }

  T& value() & {
    if (!value_.has_value()) {
      fail();
    }
    return *value_;
  }
  const T& value() const& {
    if (!value_.has_value()) {
      fail();
    }
    return *value_;
  }
  T&& value() && {
    if (!value_.has_value()) {
      fail();
    }
    return std::move(*value_);
  }

  T& operator*() & { return value(); }
  const T& operator*() const& { return value(); }
  T&& operator*() && { return std::move(*this).value(); }
  T* operator->() { return &value(); }
  const T* operator->() const { return &value(); }

  template <typename U>
  T value_or(U&& fallback) const& {
    return value_.has_value() ? *value_ : static_cast<T>(std::forward<U>(fallback));
  }

 private:
  [[noreturn]] static void fail() noexcept {
    detail::fail_fast("fe::Result::value() called on an error result");
  }

  Status status_;
  std::optional<T> value_;
};

}  // namespace fe

// Evaluates `expr` (a Status) and returns it from the enclosing function if not OK.
#define FE_RETURN_IF_ERROR(expr)          \
  do {                                    \
    ::fe::Status fe_status_tmp_ = (expr); \
    if (!fe_status_tmp_.ok()) {           \
      return fe_status_tmp_;              \
    }                                     \
  } while (false)

#define FE_DETAIL_CONCAT_INNER(a, b) a##b
#define FE_DETAIL_CONCAT(a, b) FE_DETAIL_CONCAT_INNER(a, b)

// Evaluates `expr` (a Result<T>); on error returns its Status, otherwise move-assigns the
// value to `lhs` (which may be a declaration such as `auto x`). Expands to several
// statements: use it only at block scope (not as the body of an unbraced if/else) and at
// most once per source line.
#define FE_ASSIGN_OR_RETURN(lhs, expr) \
  FE_DETAIL_ASSIGN_OR_RETURN(FE_DETAIL_CONCAT(fe_result_tmp_, __LINE__), lhs, expr)

// `tmp` is an identifier and `lhs` may be a declaration, so neither can be parenthesized.
// NOLINTBEGIN(bugprone-macro-parentheses)
#define FE_DETAIL_ASSIGN_OR_RETURN(tmp, lhs, expr) \
  auto tmp = (expr);                               \
  if (!tmp.ok()) {                                 \
    return tmp.status();                           \
  }                                                \
  lhs = std::move(tmp).value()
// NOLINTEND(bugprone-macro-parentheses)
