#include "flowengine/status.h"

#include <memory>
#include <string>
#include <utility>

#include "flowengine/flowengine.h"

#include "doctest/doctest.h"

namespace {

fe::Result<int> parse_positive(int value) {
  if (value <= 0) {
    return fe::invalid_argument_error("not positive");
  }
  return value;
}

fe::Status add_one(int value, int& out) {
  FE_ASSIGN_OR_RETURN(const int parsed, parse_positive(value));
  out = parsed + 1;
  return {};
}

fe::Status forward(int value) {
  int ignored = 0;
  FE_RETURN_IF_ERROR(add_one(value, ignored));
  return {};
}

}  // namespace

TEST_CASE("Status defaults to OK and carries code and message") {
  const fe::Status ok;
  CHECK(ok.ok());
  CHECK(ok.code() == fe::StatusCode::Ok);
  CHECK(ok.to_string() == "Ok");

  const fe::Status error = fe::resource_exhausted_error("pool empty");
  CHECK_FALSE(error.ok());
  CHECK(error.code() == fe::StatusCode::ResourceExhausted);
  CHECK(error.to_string() == "ResourceExhausted: pool empty");
  CHECK(fe::status_code_name(fe::StatusCode::FailedPrecondition) == "FailedPrecondition");

  // An OK status never keeps a message.
  const fe::Status ok_with_text(fe::StatusCode::Ok, "ignored");
  CHECK(ok_with_text.message().empty());
}

TEST_CASE("Result holds a value or an error") {
  fe::Result<int> good = parse_positive(3);
  REQUIRE(good.ok());
  CHECK(*good == 3);
  CHECK(good.value_or(7) == 3);

  const fe::Result<int> bad = parse_positive(-1);
  CHECK_FALSE(bad.ok());
  CHECK(bad.status().code() == fe::StatusCode::InvalidArgument);
  CHECK(bad.value_or(7) == 7);

  // A Result built from an OK status is a programming error and is reported as Internal.
  const fe::Result<int> misuse{fe::Status{}};
  CHECK(misuse.status().code() == fe::StatusCode::Internal);
}

TEST_CASE("Result supports move-only values") {
  fe::Result<std::unique_ptr<int>> result = std::make_unique<int>(5);
  REQUIRE(result.ok());
  const std::unique_ptr<int> owned = std::move(result).value();
  CHECK(*owned == 5);
}

TEST_CASE("FE_RETURN_IF_ERROR and FE_ASSIGN_OR_RETURN propagate errors") {
  int out = 0;
  CHECK(add_one(4, out).ok());
  CHECK(out == 5);
  CHECK(forward(0).code() == fe::StatusCode::InvalidArgument);
  CHECK(forward(2).ok());
}
