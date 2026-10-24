// HTTP/1.1 request parser and response writer.
#include "service/http.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

#include "flowengine/status.h"
#include "flowengine/text/json.h"

namespace fe::service::detail {

namespace {

constexpr std::size_t kMaxMethod = 16;
constexpr std::size_t kMaxContentLengthDigits = 19;

// RFC 9110 tchar.
bool is_tchar(char c) noexcept {
  const auto u = static_cast<unsigned char>(c);
  if (std::isalnum(u) != 0) {
    return true;
  }
  constexpr std::string_view kSpecials = "!#$%&'*+-.^_`|~";
  return kSpecials.find(c) != std::string_view::npos;
}

// Header value bytes: HTAB, visible ASCII, space and obs-text.
bool is_value_char(char c) noexcept {
  const auto u = static_cast<unsigned char>(c);
  return u == '\t' || (u >= 0x20 && u != 0x7F);
}

bool is_target_char(char c) noexcept {
  const auto u = static_cast<unsigned char>(c);
  return u > 0x20 && u < 0x7F;
}

std::string lowercase(std::string_view text) {
  std::string out(text);
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

std::string_view trim(std::string_view text) noexcept {
  while (!text.empty() && (text.front() == ' ' || text.front() == '\t')) {
    text.remove_prefix(1);
  }
  while (!text.empty() && (text.back() == ' ' || text.back() == '\t')) {
    text.remove_suffix(1);
  }
  return text;
}

int hex_digit(char c) noexcept {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'a' && c <= 'f') {
    return c - 'a' + 10;
  }
  if (c >= 'A' && c <= 'F') {
    return c - 'A' + 10;
  }
  return -1;
}

std::string percent_decode(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (std::size_t i = 0; i < text.size(); ++i) {
    const char c = text[i];
    if (c == '+') {
      out.push_back(' ');
    } else if (c == '%' && i + 2 < text.size() && hex_digit(text[i + 1]) >= 0 &&
               hex_digit(text[i + 2]) >= 0) {
      out.push_back(static_cast<char>((hex_digit(text[i + 1]) * 16) + hex_digit(text[i + 2])));
      i += 2;
    } else {
      out.push_back(c);
    }
  }
  return out;
}

}  // namespace

const std::string* HttpRequest::header(std::string_view name) const noexcept {
  for (const auto& [key, value] : headers) {
    if (key == name) {
      return &value;
    }
  }
  return nullptr;
}

std::string HttpRequest::query_parameter(std::string_view name) const {
  std::string_view rest = query;
  while (!rest.empty()) {
    const std::size_t end = rest.find('&');
    const std::string_view pair = rest.substr(0, end);
    rest = end == std::string_view::npos ? std::string_view() : rest.substr(end + 1);
    const std::size_t equals = pair.find('=');
    if (percent_decode(pair.substr(0, equals)) == name) {
      return equals == std::string_view::npos ? std::string()
                                              : percent_decode(pair.substr(equals + 1));
    }
  }
  return {};
}

RequestParser::State RequestParser::fail(int status, std::string message) {
  state_ = State::Error;
  error_status_ = status;
  error_message_ = std::move(message);
  return state_;
}

RequestParser::State RequestParser::feed(std::string_view data) {
  if (state_ != State::NeedMore) {
    return state_;
  }
  if (!headers_done_) {
    // Never buffer more header bytes than the limit allows (plus one to detect it).
    const std::size_t used = header_bytes_ + pending_.size();
    const std::size_t room =
        used > limits_.max_header_bytes ? 0 : limits_.max_header_bytes + 1 - used;
    const std::size_t take = std::min(room, data.size());
    pending_.append(data.substr(0, take));
    data.remove_prefix(take);
    const State state = parse_headers();
    if (state != State::NeedMore) {
      return state;
    }
    if (!headers_done_) {
      return header_bytes_ + pending_.size() > limits_.max_header_bytes
                 ? fail(431, "request headers too large")
                 : state_;
    }
  }
  const std::size_t missing = content_length_ - request_.body.size();
  request_.body.append(data.substr(0, std::min(missing, data.size())));
  if (request_.body.size() == content_length_) {
    state_ = State::Complete;
  }
  return state_;
}

RequestParser::State RequestParser::parse_headers() {
  std::size_t start = 0;
  for (;;) {
    const std::size_t end = pending_.find('\n', start);
    if (end == std::string::npos) {
      break;
    }
    header_bytes_ += end - start + 1;
    if (header_bytes_ > limits_.max_header_bytes) {
      return fail(431, "request headers too large");
    }
    if (end == start || pending_[end - 1] != '\r') {
      return fail(400, "line not terminated by CRLF");
    }
    const std::string_view line(pending_.data() + start, end - 1 - start);
    start = end + 1;
    State state = State::NeedMore;
    if (request_.method.empty()) {
      state = parse_request_line(line);
    } else if (line.empty()) {
      pending_.erase(0, start);
      headers_done_ = true;
      state = finish_headers();
      if (state == State::NeedMore) {
        // Body bytes that arrived with the headers.
        request_.body = pending_.substr(0, content_length_);
        pending_.clear();
        if (request_.body.size() == content_length_) {
          state_ = State::Complete;
        }
      }
      return state_;
    } else {
      state = parse_header_line(line);
    }
    if (state != State::NeedMore) {
      return state;
    }
  }
  pending_.erase(0, start);
  return state_;
}

RequestParser::State RequestParser::parse_request_line(std::string_view line) {
  const std::size_t first = line.find(' ');
  const std::size_t second = first == std::string_view::npos ? first : line.find(' ', first + 1);
  if (second == std::string_view::npos || line.find(' ', second + 1) != std::string_view::npos) {
    return fail(400, "malformed request line");
  }
  const std::string_view method = line.substr(0, first);
  const std::string_view target = line.substr(first + 1, second - first - 1);
  const std::string_view version = line.substr(second + 1);
  if (method.empty() || method.size() > kMaxMethod ||
      !std::all_of(method.begin(), method.end(), [](char c) { return c >= 'A' && c <= 'Z'; })) {
    return fail(400, "malformed method");
  }
  if (target.empty() || target.front() != '/' ||
      !std::all_of(target.begin(), target.end(), is_target_char)) {
    return fail(400, "malformed request target");
  }
  if (version != "HTTP/1.1" && version != "HTTP/1.0") {
    return version.substr(0, 5) == "HTTP/" ? fail(505, "HTTP version not supported")
                                           : fail(400, "malformed HTTP version");
  }
  request_.method = std::string(method);
  request_.target = std::string(target);
  const std::size_t question = target.find('?');
  request_.path = std::string(target.substr(0, question));
  request_.query =
      question == std::string_view::npos ? std::string() : std::string(target.substr(question + 1));
  http10_ = version == "HTTP/1.0";
  return state_;
}

RequestParser::State RequestParser::parse_header_line(std::string_view line) {
  if (line.front() == ' ' || line.front() == '\t') {
    return fail(400, "obsolete header line folding");
  }
  const std::size_t colon = line.find(':');
  if (colon == std::string_view::npos || colon == 0) {
    return fail(400, "malformed header line");
  }
  const std::string_view name = line.substr(0, colon);
  if (!std::all_of(name.begin(), name.end(), is_tchar)) {
    return fail(400, "malformed header name");
  }
  const std::string_view value = trim(line.substr(colon + 1));
  if (!std::all_of(value.begin(), value.end(), is_value_char)) {
    return fail(400, "control character in header value");
  }
  if (request_.headers.size() >= limits_.max_headers) {
    return fail(431, "too many request headers");
  }
  request_.headers.emplace_back(lowercase(name), std::string(value));
  return state_;
}

RequestParser::State RequestParser::finish_headers() {
  if (!http10_ && request_.header("host") == nullptr) {
    return fail(400, "missing Host header");
  }
  if (request_.header("transfer-encoding") != nullptr) {
    return fail(501, "Transfer-Encoding is not supported; send a Content-Length");
  }
  const std::string* length = nullptr;
  for (const auto& [name, value] : request_.headers) {
    if (name != "content-length") {
      continue;
    }
    if (length != nullptr && *length != value) {
      return fail(400, "conflicting Content-Length headers");
    }
    length = &value;
  }
  if (length != nullptr) {
    if (length->empty() || length->size() > kMaxContentLengthDigits ||
        !std::all_of(length->begin(), length->end(),
                     [](unsigned char c) { return std::isdigit(c) != 0; })) {
      return fail(400, "malformed Content-Length");
    }
    std::uint64_t value = 0;
    for (const char c : *length) {
      value = (value * 10) + static_cast<std::uint64_t>(c - '0');
    }
    if (value > limits_.max_body_bytes) {
      return fail(413, "request body too large");
    }
    content_length_ = static_cast<std::size_t>(value);
  }
  if (const std::string* expect = request_.header("expect")) {
    if (lowercase(*expect) != "100-continue") {
      return fail(417, "unsupported Expect header");
    }
    expects_continue_ = content_length_ > 0;
  }
  return state_;
}

const std::string* HttpResponse::header(std::string_view name) const noexcept {
  for (const auto& [key, value] : headers) {
    if (key == name) {
      return &value;
    }
  }
  return nullptr;
}

Result<HttpResponse> parse_response_head(std::string_view raw) {
  const std::size_t head_end = raw.find("\r\n\r\n");
  if (head_end == std::string_view::npos) {
    return invalid_argument_error("incomplete response head");
  }
  std::string_view head = raw.substr(0, head_end + 2);
  const std::size_t line_end = head.find("\r\n");
  const std::string_view line = head.substr(0, line_end);
  // "HTTP/1.x NNN reason"
  constexpr std::size_t kStatusAt = 9;
  constexpr std::size_t kStatusDigits = 3;
  if (line.size() < kStatusAt + kStatusDigits || line.substr(0, 7) != "HTTP/1." || line[8] != ' ' ||
      !std::all_of(line.begin() + kStatusAt, line.begin() + kStatusAt + kStatusDigits,
                   [](unsigned char c) { return std::isdigit(c) != 0; })) {
    return invalid_argument_error("malformed status line");
  }
  HttpResponse response;
  response.status = ((line[kStatusAt] - '0') * 100) + ((line[kStatusAt + 1] - '0') * 10) +
                    (line[kStatusAt + 2] - '0');
  head.remove_prefix(line_end + 2);
  while (!head.empty()) {
    const std::size_t end = head.find("\r\n");
    const std::string_view header = head.substr(0, end);
    head.remove_prefix(end + 2);
    const std::size_t colon = header.find(':');
    if (colon == std::string_view::npos || colon == 0) {
      return invalid_argument_error("malformed header line");
    }
    const std::string_view value = trim(header.substr(colon + 1));
    if (!std::all_of(value.begin(), value.end(), is_value_char) ||
        !std::all_of(header.begin(), header.begin() + colon, is_tchar)) {
      return invalid_argument_error("control character in a header");
    }
    response.headers.emplace_back(lowercase(header.substr(0, colon)), std::string(value));
  }
  if (response.header("transfer-encoding") != nullptr) {
    return invalid_argument_error("chunked responses are not supported");
  }
  if (const std::string* length = response.header("content-length")) {
    std::uint64_t value = 0;
    const auto [end, code] =
        std::from_chars(length->data(), length->data() + length->size(), value);
    if (code != std::errc() || end != length->data() + length->size()) {
      return invalid_argument_error("malformed Content-Length");
    }
    response.content_length = value;
  }
  return response;
}

Result<HttpResponse> parse_response(std::string_view raw) {
  FE_ASSIGN_OR_RETURN(HttpResponse response, parse_response_head(raw));
  std::string_view body = raw.substr(raw.find("\r\n\r\n") + 4);
  if (response.content_length.has_value()) {
    if (body.size() < *response.content_length) {
      return invalid_argument_error("response shorter than its Content-Length");
    }
    body = body.substr(0, static_cast<std::size_t>(*response.content_length));
  }
  response.body = std::string(body);
  return response;
}

Status response_status(const HttpResponse& response) {
  if (response.status == 200) {
    return {};
  }
  const Result<text::JsonValue> body = text::parse_json(response.body);
  const text::JsonValue* error = body.ok() ? body->find("error") : nullptr;
  const text::JsonValue* code = error != nullptr ? error->find("code") : nullptr;
  const text::JsonValue* message = error != nullptr ? error->find("message") : nullptr;
  StatusCode status = StatusCode::Unknown;
  constexpr auto kLastCode = static_cast<std::uint32_t>(StatusCode::RequiresNewGraphRevision);
  for (std::uint32_t c = 1; c <= kLastCode && code != nullptr && code->is_string(); ++c) {
    if (status_code_name(static_cast<StatusCode>(c)) == code->as_string()) {
      status = static_cast<StatusCode>(c);
    }
  }
  return {status, message != nullptr && message->is_string()
                      ? message->as_string()
                      : "HTTP status " + std::to_string(response.status)};
}

std::string_view reason_phrase(int status) noexcept {
  switch (status) {
    case 100:
      return "Continue";
    case 200:
      return "OK";
    case 400:
      return "Bad Request";
    case 401:
      return "Unauthorized";
    case 403:
      return "Forbidden";
    case 404:
      return "Not Found";
    case 405:
      return "Method Not Allowed";
    case 408:
      return "Request Timeout";
    case 409:
      return "Conflict";
    case 413:
      return "Content Too Large";
    case 417:
      return "Expectation Failed";
    case 429:
      return "Too Many Requests";
    case 431:
      return "Request Header Fields Too Large";
    case 501:
      return "Not Implemented";
    case 502:
      return "Bad Gateway";
    case 503:
      return "Service Unavailable";
    case 504:
      return "Gateway Timeout";
    case 505:
      return "HTTP Version Not Supported";
    default:
      return "Internal Server Error";
  }
}

int http_status(StatusCode code) noexcept {
  switch (code) {
    case StatusCode::Ok:
      return 200;
    case StatusCode::InvalidArgument:
    case StatusCode::OutOfRange:
      return 400;
    case StatusCode::PermissionDenied:
      return 403;
    case StatusCode::NotFound:
      return 404;
    case StatusCode::AlreadyExists:
    case StatusCode::FailedPrecondition:
    case StatusCode::Aborted:
    case StatusCode::Cancelled:
    case StatusCode::EpochConflict:
    case StatusCode::RequiresNewGraphRevision:
      return 409;
    case StatusCode::ResourceExhausted:
      return 429;
    case StatusCode::Unimplemented:
      return 501;
    case StatusCode::Unavailable:
      return 503;
    case StatusCode::DeadlineExceeded:
      return 504;
    default:
      return 500;
  }
}

std::string http_response(int status, std::string_view content_type, std::string_view body,
                          std::string_view extra_headers) {
  std::string out = "HTTP/1.1 " + std::to_string(status) + " " +
                    std::string(reason_phrase(status)) +
                    "\r\nContent-Type: " + std::string(content_type) +
                    "\r\nContent-Length: " + std::to_string(body.size()) +
                    "\r\nCache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\n"
                    "Connection: close\r\n";
  out += extra_headers;
  out += "\r\n";
  out += body;
  return out;
}

}  // namespace fe::service::detail
