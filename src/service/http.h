// HTTP/1.1 request parser and response writer of fe_service (RFC 9112 subset), and the
// response parser of its engine manager's client.
//
// Requests are read with Content-Length bodies only: Transfer-Encoding is refused (501), so
// there is no chunked decoding to get wrong, and every response closes the connection.
// The parser is incremental (feed() any split of the bytes) and strict: CRLF line ends
// only, token methods and header names, no obsolete line folding, no control characters
// other than HTAB in header values, one Content-Length, a Host header. Every limit is
// checked before bytes are buffered past it.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/status.h"

namespace fe::service::detail {

struct HttpLimits {
  // Request line and headers together, including line ends.
  std::size_t max_header_bytes = std::size_t{16} * 1024;
  std::size_t max_headers = 64;
  std::size_t max_body_bytes = std::size_t{16} * 1024 * 1024;
};

struct HttpRequest {
  std::string method;
  // The request target as sent, split at '?'.
  std::string target;
  std::string path;
  std::string query;
  // Header names lowercased, values without surrounding whitespace, in order.
  std::vector<std::pair<std::string, std::string>> headers;
  std::string body;

  // The first header named `name` (lowercase), nullptr when absent.
  const std::string* header(std::string_view name) const noexcept;
  // The value of query parameter `name` (percent-decoded), empty when absent.
  std::string query_parameter(std::string_view name) const;
};

class RequestParser {
 public:
  enum class State : std::uint8_t {
    // More bytes are needed.
    NeedMore,
    Complete,
    // The request is malformed or over a limit: error_status() / error_message().
    Error,
  };

  explicit RequestParser(HttpLimits limits) : limits_(limits) {}

  // Consumes `data`. Bytes after a complete request are ignored (no pipelining).
  State feed(std::string_view data);
  State state() const noexcept { return state_; }
  // The headers were read and the client waits for "100 Continue" before the body.
  bool expects_continue() const noexcept { return expects_continue_; }
  // The request line and headers were read (request() has them; the body may follow).
  bool headers_complete() const noexcept { return headers_done_; }
  const HttpRequest& request() const noexcept { return request_; }
  int error_status() const noexcept { return error_status_; }
  const std::string& error_message() const noexcept { return error_message_; }

 private:
  State fail(int status, std::string message);
  State parse_headers();
  State parse_request_line(std::string_view line);
  State parse_header_line(std::string_view line);
  State finish_headers();

  HttpLimits limits_;
  State state_ = State::NeedMore;
  bool headers_done_ = false;
  // HTTP/1.0 requests need no Host header.
  bool http10_ = false;
  bool expects_continue_ = false;
  // Header bytes not parsed yet.
  std::string pending_;
  std::size_t header_bytes_ = 0;
  std::size_t content_length_ = 0;
  HttpRequest request_;
  int error_status_ = 0;
  std::string error_message_;
};

// A response of a peer service (the engine manager's client, src/service/engines.cpp).
struct HttpResponse {
  int status = 0;
  // Header names lowercased, values without surrounding whitespace, in order.
  std::vector<std::pair<std::string, std::string>> headers;
  // The Content-Length header's value, when there is one.
  std::optional<std::uint64_t> content_length;
  std::string body;

  // The first header named `name` (lowercase), nullptr when absent.
  const std::string* header(std::string_view name) const noexcept;
};

// Parses a whole response read until the server closed the connection: an HTTP/1.x status
// line, headers, and a body of Content-Length bytes (the rest of `raw` without one).
// InvalidArgument when malformed, chunked, or shorter than its Content-Length.
Result<HttpResponse> parse_response(std::string_view raw);
// The status line and headers of a response: `raw` holds them through their ending blank line
// (what follows is not read). InvalidArgument as parse_response().
Result<HttpResponse> parse_response_head(std::string_view raw);
// The outcome a Control API response reports: Ok for 200, else its error body's code and
// message (Unknown and the HTTP status when it has none).
Status response_status(const HttpResponse& response);

std::string_view reason_phrase(int status) noexcept;
// The HTTP status of a Control API error.
int http_status(StatusCode code) noexcept;
// A complete response that closes the connection; `extra_headers` are "Name: value\r\n"
// lines.
std::string http_response(int status, std::string_view content_type, std::string_view body,
                          std::string_view extra_headers = {});

}  // namespace fe::service::detail
