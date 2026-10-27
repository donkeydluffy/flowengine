// Debug sessions (flowengine/debug.h, internal/debug.h): breakpoint conditions, the session
// state shared with the attached instances, inspection views and the public session API.
#include "flowengine/debug.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/buffer_view.h"
#include "flowengine/engine.h"
#include "flowengine/event.h"
#include "flowengine/graph.h"
#include "flowengine/log.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

#include "internal/clock.h"
#include "internal/debug.h"
#include "internal/edge_queue.h"
#include "internal/event_bus.h"
#include "internal/instance.h"

namespace fe {

// ---- Names ----

std::string_view breakpoint_kind_name(BreakpointKind kind) noexcept {
  switch (kind) {
    case BreakpointKind::BeforeActivation:
      return "BeforeActivation";
    case BreakpointKind::AfterActivation:
      return "AfterActivation";
    case BreakpointKind::Edge:
      return "Edge";
    case BreakpointKind::PacketId:
      return "PacketId";
    case BreakpointKind::Phase:
      return "Phase";
  }
  return "Unknown";
}

Result<BreakpointKind> parse_breakpoint_kind(std::string_view name) {
  for (std::size_t i = 0; i < kBreakpointKindCount; ++i) {
    const auto kind = static_cast<BreakpointKind>(i);
    if (breakpoint_kind_name(kind) == name) {
      return kind;
    }
  }
  return invalid_argument_error("unknown breakpoint kind '" + std::string(name) +
                                "' (BeforeActivation, AfterActivation, Edge, PacketId, Phase)");
}

std::string_view step_kind_name(StepKind kind) noexcept {
  switch (kind) {
    case StepKind::Packet:
      return "Packet";
    case StepKind::Bundle:
      return "Bundle";
    case StepKind::Activation:
      return "Activation";
    case StepKind::Phase:
      return "Phase";
  }
  return "Unknown";
}

Result<StepKind> parse_step_kind(std::string_view name) {
  for (std::size_t i = 0; i < kStepKindCount; ++i) {
    const auto kind = static_cast<StepKind>(i);
    if (step_kind_name(kind) == name) {
      return kind;
    }
  }
  return invalid_argument_error("unknown step kind '" + std::string(name) +
                                "' (Packet, Bundle, Activation, Phase)");
}

std::string_view stop_point_name(StopPoint point) noexcept {
  switch (point) {
    case StopPoint::BeforeActivation:
      return "BeforeActivation";
    case StopPoint::AfterActivation:
      return "AfterActivation";
    case StopPoint::EdgePush:
      return "EdgePush";
    case StopPoint::PacketEmitted:
      return "PacketEmitted";
    case StopPoint::PhaseStart:
      return "PhaseStart";
  }
  return "Unknown";
}

std::string_view debug_action_name(DebugAction action) noexcept {
  switch (action) {
    case DebugAction::SessionOpened:
      return "SessionOpened";
    case DebugAction::SessionClosed:
      return "SessionClosed";
    case DebugAction::BreakpointAdded:
      return "BreakpointAdded";
    case DebugAction::BreakpointRemoved:
      return "BreakpointRemoved";
    case DebugAction::Stopped:
      return "Stopped";
    case DebugAction::Resumed:
      return "Resumed";
    case DebugAction::Tainted:
      return "Tainted";
    case DebugAction::Injected:
      return "Injected";
    case DebugAction::Replaced:
      return "Replaced";
    case DebugAction::Dropped:
      return "Dropped";
    case DebugAction::Duplicated:
      return "Duplicated";
  }
  return "Unknown";
}

#ifdef FE_HAVE_DEBUG

namespace detail {

// ---- Conditions ----

namespace {

constexpr std::size_t kMaxConditionNodes = 128;
constexpr std::size_t kMaxConditionDepth = 32;

struct FieldName {
  std::string_view name;
  DebugCondition::Field field;
};

constexpr std::array<FieldName, 16> kFields = {{
    {"packet_id", DebugCondition::Field::PacketId},
    {"run_id", DebugCondition::Field::RunId},
    {"graph_revision", DebugCondition::Field::GraphRevision},
    {"phase_id", DebugCondition::Field::PhaseId},
    {"config_epoch", DebugCondition::Field::ConfigEpoch},
    {"membership_epoch", DebugCondition::Field::MembershipEpoch},
    {"stream_key", DebugCondition::Field::StreamKey},
    {"sequence", DebugCondition::Field::Sequence},
    {"frame", DebugCondition::Field::Sequence},
    {"event_time_ns", DebugCondition::Field::EventTime},
    {"ingest_time_ns", DebugCondition::Field::IngestTime},
    {"schema_id", DebugCondition::Field::SchemaId},
    {"schema_version", DebugCondition::Field::SchemaVersion},
    {"flags", DebugCondition::Field::Flags},
    {"payload_count", DebugCondition::Field::PayloadCount},
    {"payload_bytes", DebugCondition::Field::PayloadBytes},
}};

bool ident_start(char c) noexcept {
  return std::isalpha(static_cast<unsigned char>(c)) != 0 || c == '_';
}

bool ident_char(char c) noexcept {
  return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '.' || c == '-' ||
         c == ':' || c == '/';
}

bool digit(char c) noexcept {
  return std::isdigit(static_cast<unsigned char>(c)) != 0;
}

}  // namespace

class ConditionParser {
 public:
  explicit ConditionParser(std::string_view text) : text_(text) {}

  Result<DebugCondition> parse() {
    DebugCondition condition;
    skip_space();
    if (pos_ == text_.size()) {
      return condition;  // empty: always matches
    }
    FE_ASSIGN_OR_RETURN(const std::size_t root, parse_or(condition, 0));
    skip_space();
    if (pos_ != text_.size()) {
      return error("unexpected '" + std::string(1, text_[pos_]) + "'");
    }
    condition.root_ = root;
    return condition;
  }

 private:
  Status error(const std::string& what) const {
    return invalid_argument_error("condition: " + what + " at offset " + std::to_string(pos_));
  }

  void skip_space() {
    while (pos_ < text_.size() && std::isspace(static_cast<unsigned char>(text_[pos_])) != 0) {
      ++pos_;
    }
  }

  // Consumes `token` (a symbol, or a keyword not followed by an identifier character).
  bool accept(std::string_view token) {
    skip_space();
    if (text_.substr(pos_, token.size()) != token) {
      return false;
    }
    const std::size_t end = pos_ + token.size();
    if (ident_start(token.front()) && end < text_.size() && ident_char(text_[end])) {
      return false;
    }
    pos_ = end;
    return true;
  }

  Result<std::size_t> add(DebugCondition& condition, DebugCondition::Node node) {
    if (condition.nodes_.size() >= kMaxConditionNodes) {
      return error("too many terms (at most " + std::to_string(kMaxConditionNodes) + ")");
    }
    condition.nodes_.push_back(std::move(node));
    return condition.nodes_.size() - 1;
  }

  // NOLINTNEXTLINE(misc-no-recursion): bounded by kMaxConditionDepth.
  Result<std::size_t> parse_or(DebugCondition& condition, std::size_t depth) {
    FE_ASSIGN_OR_RETURN(std::size_t left, parse_and(condition, depth));
    while (accept("||") || accept("or")) {
      FE_ASSIGN_OR_RETURN(const std::size_t right, parse_and(condition, depth));
      DebugCondition::Node node;
      node.kind = DebugCondition::NodeKind::Or;
      node.left = left;
      node.right = right;
      FE_ASSIGN_OR_RETURN(left, add(condition, std::move(node)));
    }
    return left;
  }

  // NOLINTNEXTLINE(misc-no-recursion): bounded by kMaxConditionDepth.
  Result<std::size_t> parse_and(DebugCondition& condition, std::size_t depth) {
    FE_ASSIGN_OR_RETURN(std::size_t left, parse_not(condition, depth));
    while (accept("&&") || accept("and")) {
      FE_ASSIGN_OR_RETURN(const std::size_t right, parse_not(condition, depth));
      DebugCondition::Node node;
      node.kind = DebugCondition::NodeKind::And;
      node.left = left;
      node.right = right;
      FE_ASSIGN_OR_RETURN(left, add(condition, std::move(node)));
    }
    return left;
  }

  // NOLINTNEXTLINE(misc-no-recursion): bounded by kMaxConditionDepth.
  Result<std::size_t> parse_not(DebugCondition& condition, std::size_t depth) {
    if (depth >= kMaxConditionDepth) {
      return error("nested too deeply (at most " + std::to_string(kMaxConditionDepth) + ")");
    }
    if (accept("!=")) {
      return error("expected a field");
    }
    if (accept("!") || accept("not")) {
      FE_ASSIGN_OR_RETURN(const std::size_t operand, parse_not(condition, depth + 1));
      DebugCondition::Node node;
      node.kind = DebugCondition::NodeKind::Not;
      node.left = operand;
      return add(condition, std::move(node));
    }
    if (accept("(")) {
      FE_ASSIGN_OR_RETURN(const std::size_t inner, parse_or(condition, depth + 1));
      if (!accept(")")) {
        return error("expected ')'");
      }
      return inner;
    }
    return parse_compare(condition);
  }

  Result<std::size_t> parse_compare(DebugCondition& condition) {
    DebugCondition::Node node;
    FE_RETURN_IF_ERROR(parse_field(node));
    FE_RETURN_IF_ERROR(parse_op(node));
    FE_RETURN_IF_ERROR(parse_literal(node.literal));
    const DebugCondition::LiteralKind kind = node.literal.kind;
    if (node.field != DebugCondition::Field::Metadata &&
        (kind == DebugCondition::LiteralKind::String ||
         kind == DebugCondition::LiteralKind::Bool)) {
      return error("a header field compares with a number");
    }
    if (kind == DebugCondition::LiteralKind::Bool && node.op != DebugCondition::Op::Eq &&
        node.op != DebugCondition::Op::Ne) {
      return error("true and false compare with == and != only");
    }
    return add(condition, std::move(node));
  }

  Status parse_field(DebugCondition::Node& node) {
    skip_space();
    if (pos_ == text_.size() || !ident_start(text_[pos_])) {
      return error("expected a field");
    }
    const std::size_t start = pos_;
    while (pos_ < text_.size() && ident_char(text_[pos_])) {
      ++pos_;
    }
    const std::string_view name = text_.substr(start, pos_ - start);
    constexpr std::string_view kMeta = "meta.";
    if (name.substr(0, kMeta.size()) == kMeta) {
      if (name.size() == kMeta.size()) {
        return error("expected a metadata key after 'meta.'");
      }
      node.field = DebugCondition::Field::Metadata;
      node.key = std::string(name.substr(kMeta.size()));
      return {};
    }
    for (const FieldName& field : kFields) {
      if (field.name == name) {
        node.field = field.field;
        return {};
      }
    }
    pos_ = start;
    return error("unknown field '" + std::string(name) + "'");
  }

  Status parse_op(DebugCondition::Node& node) {
    struct OpName {
      std::string_view text;
      DebugCondition::Op op;
    };
    // Two-character operators first.
    constexpr std::array<OpName, 6> kOps = {{
        {"==", DebugCondition::Op::Eq},
        {"!=", DebugCondition::Op::Ne},
        {"<=", DebugCondition::Op::Le},
        {">=", DebugCondition::Op::Ge},
        {"<", DebugCondition::Op::Lt},
        {">", DebugCondition::Op::Gt},
    }};
    for (const OpName& op : kOps) {
      if (accept(op.text)) {
        node.op = op.op;
        return {};
      }
    }
    return error("expected ==, !=, <, <=, > or >=");
  }

  Status parse_literal(DebugCondition::Literal& literal) {
    skip_space();
    if (pos_ == text_.size()) {
      return error("expected a value");
    }
    if (text_[pos_] == '"') {
      return parse_string(literal);
    }
    if (accept("true") || accept("false")) {
      literal.kind = DebugCondition::LiteralKind::Bool;
      literal.boolean = text_[pos_ - 1] == 'e' && text_[pos_ - 2] == 'u';  // "true", not "false"
      return {};
    }
    return parse_number(literal);
  }

  // Whether text_[pos_] continues a number literal.
  bool number_char() const {
    const char c = text_[pos_];
    if (digit(c) || c == '.' || c == 'e' || c == 'E') {
      return true;
    }
    return (c == '+' || c == '-') && (text_[pos_ - 1] == 'e' || text_[pos_ - 1] == 'E');
  }

  Status parse_number(DebugCondition::Literal& literal) {
    const std::size_t start = pos_;
    if (text_[pos_] == '-') {
      literal.negative = true;
      ++pos_;
    }
    if (pos_ == text_.size() || !digit(text_[pos_])) {
      pos_ = start;
      return error(R"(expected a number, a "string", true or false)");
    }
    bool integer = true;
    while (pos_ < text_.size() && number_char()) {
      integer = integer && digit(text_[pos_]);
      ++pos_;
    }
    const std::string number(text_.substr(start, pos_ - start));
    if (integer) {
      return parse_integer(literal, number, start);
    }
    char* end = nullptr;
    literal.kind = DebugCondition::LiteralKind::Number;
    literal.number = std::strtod(number.c_str(), &end);
    if (end != number.c_str() + number.size()) {
      pos_ = start;
      return error("malformed number");
    }
    return {};
  }

  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): literal, text, offset.
  Status parse_integer(DebugCondition::Literal& literal, const std::string& number,
                       std::size_t start) {
    literal.kind = DebugCondition::LiteralKind::Integer;
    std::uint64_t value = 0;
    for (std::size_t i = literal.negative ? 1 : 0; i < number.size(); ++i) {
      const auto d = static_cast<std::uint64_t>(number[i] - '0');
      if (value > (std::numeric_limits<std::uint64_t>::max() - d) / 10) {
        pos_ = start;
        return error("integer out of range");
      }
      value = (value * 10) + d;
    }
    if (literal.negative && value > std::uint64_t{1} << 63U) {
      pos_ = start;
      return error("integer out of range");
    }
    literal.magnitude = value;
    literal.number = literal.negative ? -static_cast<double>(value) : static_cast<double>(value);
    return {};
  }

  Status parse_string(DebugCondition::Literal& literal) {
    ++pos_;  // opening quote
    literal.kind = DebugCondition::LiteralKind::String;
    while (pos_ < text_.size() && text_[pos_] != '"') {
      if (text_[pos_] == '\\') {
        ++pos_;
        if (pos_ == text_.size() || (text_[pos_] != '"' && text_[pos_] != '\\')) {
          return error(R"(only \" and \\ escapes are allowed in a string)");
        }
      }
      literal.text.push_back(text_[pos_]);
      ++pos_;
    }
    if (pos_ == text_.size()) {
      return error("unterminated string");
    }
    ++pos_;  // closing quote
    return {};
  }

  std::string_view text_;
  std::size_t pos_ = 0;
};

Result<DebugCondition> DebugCondition::parse(std::string_view text) {
  if (text.size() > kMaxConditionLength) {
    return invalid_argument_error("condition: longer than " + std::to_string(kMaxConditionLength) +
                                  " characters");
  }
  return ConditionParser(text).parse();
}

namespace {

// -1, 0 or 1.
template <typename T>
int order(const T& a, const T& b) noexcept {
  if (a < b) {
    return -1;
  }
  return b < a ? 1 : 0;
}

bool apply(DebugCondition::Op op, int cmp) noexcept {
  switch (op) {
    case DebugCondition::Op::Eq:
      return cmp == 0;
    case DebugCondition::Op::Ne:
      return cmp != 0;
    case DebugCondition::Op::Lt:
      return cmp < 0;
    case DebugCondition::Op::Le:
      return cmp <= 0;
    case DebugCondition::Op::Gt:
      return cmp > 0;
    case DebugCondition::Op::Ge:
      return cmp >= 0;
  }
  return false;
}

// Order of an unsigned value against an integer literal.
int order_unsigned(std::uint64_t value, const DebugCondition::Literal& literal) noexcept {
  if (literal.negative && literal.magnitude != 0) {
    return 1;
  }
  return order(value, literal.magnitude);
}

// Order of a signed value against an integer literal.
int order_signed(std::int64_t value, const DebugCondition::Literal& literal) noexcept {
  if (literal.negative) {
    if (value >= 0) {
      return literal.magnitude == 0 ? order(value, std::int64_t{0}) : 1;
    }
    // Both negative: compare magnitudes reversed.
    const std::uint64_t magnitude = static_cast<std::uint64_t>(-(value + 1)) + 1;
    return order(literal.magnitude, magnitude);
  }
  if (value < 0) {
    return -1;
  }
  return order(static_cast<std::uint64_t>(value), literal.magnitude);
}

bool compare_number(double value, DebugCondition::Op op,
                    const DebugCondition::Literal& literal) noexcept {
  return apply(op, order(value, literal.number));
}

}  // namespace

bool DebugCondition::matches(const Packet& packet) const {
  return nodes_.empty() || eval(root_, packet);
}

namespace {

using Field = DebugCondition::Field;
using LiteralKind = DebugCondition::LiteralKind;

bool compare_metadata(const DebugCondition::Node& node, const MetadataValue& value) {
  const DebugCondition::Literal& literal = node.literal;
  const bool number = literal.kind == LiteralKind::Number;
  if (const auto* i = std::get_if<std::int64_t>(&value)) {
    if (literal.kind == LiteralKind::Integer) {
      return apply(node.op, order_signed(*i, literal));
    }
    return number && compare_number(static_cast<double>(*i), node.op, literal);
  }
  if (const auto* d = std::get_if<double>(&value)) {
    return (number || literal.kind == LiteralKind::Integer) && compare_number(*d, node.op, literal);
  }
  if (const auto* text = std::get_if<std::string>(&value)) {
    return literal.kind == LiteralKind::String &&
           apply(node.op, order(std::string_view(*text), std::string_view(literal.text)));
  }
  const bool flag = std::get<bool>(value);
  return literal.kind == LiteralKind::Bool && apply(node.op, flag == literal.boolean ? 0 : 1);
}

// An unsigned header field (every field but the times and metadata).
std::uint64_t unsigned_field(Field field, const Packet& packet) noexcept {
  const PacketHeader& h = packet.header();
  switch (field) {
    case Field::PacketId:
      return h.packet_id;
    case Field::RunId:
      return h.run_id;
    case Field::GraphRevision:
      return h.graph_revision;
    case Field::PhaseId:
      return h.phase_id;
    case Field::ConfigEpoch:
      return h.config_epoch;
    case Field::MembershipEpoch:
      return h.membership_epoch;
    case Field::StreamKey:
      return h.stream_key;
    case Field::Sequence:
      return h.sequence;
    case Field::SchemaId:
      return h.schema_id;
    case Field::SchemaVersion:
      return h.schema_version;
    case Field::Flags:
      return static_cast<std::uint32_t>(h.flags);
    case Field::PayloadCount:
      return packet.payload_count();
    case Field::PayloadBytes:
      return payload_bytes(packet);
    case Field::EventTime:
    case Field::IngestTime:
    case Field::Metadata:
      break;
  }
  return 0;
}

bool compare(const DebugCondition::Node& node, const Packet& packet) {
  const DebugCondition::Literal& literal = node.literal;
  const bool number = literal.kind == LiteralKind::Number;
  if (node.field == Field::Metadata) {
    const MetadataValue* value = packet.metadata().find(node.key);
    return value != nullptr && compare_metadata(node, *value);
  }
  if (node.field == Field::EventTime || node.field == Field::IngestTime) {
    const std::int64_t value = node.field == Field::EventTime ? packet.header().event_time_ns
                                                              : packet.header().ingest_time_ns;
    return number ? compare_number(static_cast<double>(value), node.op, literal)
                  : apply(node.op, order_signed(value, literal));
  }
  const std::uint64_t value = unsigned_field(node.field, packet);
  return number ? compare_number(static_cast<double>(value), node.op, literal)
                : apply(node.op, order_unsigned(value, literal));
}

}  // namespace

// NOLINTNEXTLINE(misc-no-recursion): bounded by the parser's depth limit.
bool DebugCondition::eval(std::size_t node, const Packet& packet) const {
  const Node& current = nodes_[node];
  switch (current.kind) {
    case NodeKind::And:
      return eval(current.left, packet) && eval(current.right, packet);
    case NodeKind::Or:
      return eval(current.left, packet) || eval(current.right, packet);
    case NodeKind::Not:
      return !eval(current.left, packet);
    case NodeKind::Compare:
      break;
  }
  return compare(current, packet);
}

// ---- Inspection views ----

Status check_preview_options(const PreviewOptions& options) {
  if (options.max_packets > kMaxInspectPackets) {
    return invalid_argument_error("inspect: max_packets must be at most " +
                                  std::to_string(kMaxInspectPackets));
  }
  if (options.max_bytes > kMaxPreviewBytes) {
    return invalid_argument_error("inspect: max_bytes must be at most " +
                                  std::to_string(kMaxPreviewBytes));
  }
  return {};
}

void debug_graph_ids(const GraphRevision& graph, std::set<std::string>& nodes,
                     std::set<std::string>& edges) {
  for (const GraphNode& node : graph.nodes()) {
    nodes.insert(node.id);
  }
  for (const GraphEdge& edge : graph.edges()) {
    edges.insert(edge.id);
  }
  for (const GraphPortBinding& binding : graph.inputs()) {
    nodes.insert("input:" + binding.name);
    edges.insert("input:" + binding.name + "->" + binding.node + "." + binding.port);
  }
  for (const GraphPortBinding& binding : graph.outputs()) {
    nodes.insert("output:" + binding.name);
    edges.insert(binding.node + "." + binding.port + "->output:" + binding.name);
  }
}

namespace {

bool redacted_key(std::string_view key, const DebugPolicy& policy) {
  std::string lower(key);
  std::transform(lower.begin(), lower.end(), lower.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  for (const std::string& pattern : policy.redact_metadata_keys) {
    std::string needle(pattern);
    std::transform(needle.begin(), needle.end(), needle.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    if (!needle.empty() && lower.find(needle) != std::string::npos) {
      return true;
    }
  }
  return false;
}

PayloadPreview preview(const BufferView& view, std::size_t index, const PreviewOptions& options) {
  PayloadPreview out;
  out.index = index;
  out.length = view.length();
  out.domain = view.memory_domain();
  out.numa_node = view.numa_node();
  out.plane = view.plane();
  out.element_size = view.layout().element_size;
  const ViewLayout& layout = view.layout();
  for (std::uint32_t axis = 0; axis < layout.rank && axis < kMaxViewRank; ++axis) {
    out.shape.push_back(layout.dims[axis]);
  }
  const std::byte* data = view.data();
  // Device payloads are never read here (no device copy on the debug path).
  out.readable = data != nullptr && host_accessible(out.domain);
  if (!out.readable || options.max_bytes == 0 || out.length == 0) {
    return out;
  }
  const std::size_t shown = std::min(options.max_bytes, out.length);
  out.stride = options.sample && out.length > shown ? out.length / shown : 1;
  out.bytes.reserve(shown);
  for (std::size_t i = 0; i < shown; ++i) {
    out.bytes.push_back(static_cast<char>(data[i * out.stride]));
  }
  return out;
}

}  // namespace

}  // namespace detail

PacketView inspect_packet(const Packet& packet, const PreviewOptions& options,
                          const DebugPolicy& policy) {
  PacketView view;
  view.header = packet.header();
  view.control = control_kind(packet);
  for (const auto& [key, value] : packet.metadata().entries()) {
    if (detail::redacted_key(key, policy)) {
      view.metadata.emplace_back(key, MetadataValue(std::string("[REDACTED]")));
    } else {
      view.metadata.emplace_back(key, value);
    }
  }
  for (std::size_t i = 0; i < packet.payload_count(); ++i) {
    view.payload_bytes += packet.payload(i).length();
    view.payloads.push_back(detail::preview(packet.payload(i), i, options));
  }
  return view;
}

Status check_debug_condition(std::string_view condition) {
  return detail::DebugCondition::parse(condition).status();
}

namespace detail {

// ---- DebugCore ----

namespace {

constexpr std::size_t kMaxBreakpoints = 256;

Status closed_error() {
  return failed_precondition_error("the debug session is closed");
}

Status safe_mode_error(std::string_view what) {
  return failed_precondition_error(
      std::string(what) +
      " refused: production safe mode disables intrusive debugging (FR-DEBUG-006, FR-SEC-010)");
}

bool any_matches(const DebugCondition& condition,
                 const std::vector<std::vector<PacketRef>>* inputs) {
  if (condition.empty()) {
    return true;
  }
  if (inputs == nullptr) {
    return false;
  }
  for (const std::vector<PacketRef>& port : *inputs) {
    for (const PacketRef& packet : port) {
      if (packet != nullptr && condition.matches(*packet)) {
        return true;
      }
    }
  }
  return false;
}

std::vector<PacketView> views(const std::vector<PacketRef>& packets, const PreviewOptions& options,
                              const DebugPolicy& policy, std::size_t& truncated) {
  std::vector<PacketView> out;
  for (const PacketRef& packet : packets) {
    if (packet == nullptr) {
      continue;
    }
    if (out.size() < options.max_packets) {
      out.push_back(inspect_packet(*packet, options, policy));
    } else {
      ++truncated;
    }
  }
  return out;
}

}  // namespace

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): flags and IDs are distinct.
DebugCore::DebugCore(DebugPolicy policy, std::shared_ptr<EventBus> events, bool run_session,
                     std::uint64_t plan_run_id, std::string graph, std::set<std::string> nodes,
                     std::set<std::string> edges)
    : policy_(std::move(policy)),
      events_(std::move(events)),
      run_session_(run_session),
      plan_run_id_(plan_run_id),
      graph_(std::move(graph)),
      nodes_(std::move(nodes)),
      edges_(std::move(edges)) {}

bool DebugCore::closed() const {
  const std::scoped_lock lock(mutex_);
  return closed_;
}

void DebugCore::publish(Event event) const {
  if (events_ == nullptr || !events_->wants(EventKind::Debug)) {
    return;
  }
  event.kind = EventKind::Debug;
  event.component = "debug";
  if (event.graph.empty()) {
    event.graph = graph_;
  }
  if (event.plan_run_id == 0) {
    event.plan_run_id = plan_run_id_;
  }
  events_->publish(std::move(event));
}

void DebugCore::publish_opened() const {
  Event event;
  event.message = std::string("debug session opened on ") +
                  (run_session_ ? "run " + std::to_string(plan_run_id_) + " (plan '" + graph_ + "')"
                                : "graph '" + graph_ + "'") +
                  (policy_.safe_mode ? " in safe mode (read-only)" : "");
  event.debug = DebugEvent{DebugAction::SessionOpened, 0, 0, StopPoint::BeforeActivation, {}, {}};
  publish(std::move(event));
}

Status DebugCore::check_name(bool node, const std::string& name) const {
  const std::set<std::string>& names = node ? nodes_ : edges_;
  if (name.empty() || names.count(name) != 0) {
    return {};
  }
  return not_found_error(std::string(node ? "no node '" : "no edge '") + name + "' in '" + graph_ +
                         "'");
}

Status DebugCore::check_spec(const BreakpointSpec& spec) const {
  const std::string kind(breakpoint_kind_name(spec.kind));
  const bool has_node = !spec.node.empty();
  const bool has_edge = !spec.edge.empty();
  const bool has_packet = spec.packet_id != 0;
  const bool has_phase = spec.phase.has_value();
  std::string problem;
  switch (spec.kind) {
    case BreakpointKind::BeforeActivation:
    case BreakpointKind::AfterActivation:
      if (!has_node || has_edge || has_packet || has_phase) {
        problem = "needs a node (and no edge, packet ID or phase)";
      }
      break;
    case BreakpointKind::Edge:
      if (!has_edge || has_node || has_packet || has_phase) {
        problem = "needs an edge (and no node, packet ID or phase)";
      }
      break;
    case BreakpointKind::PacketId:
      if (!has_packet || has_phase) {
        problem = "needs a non-zero packet ID (and no phase)";
      }
      break;
    case BreakpointKind::Phase:
      if (!run_session_) {
        problem = "applies to Run sessions only";
      } else if (has_node || has_edge || has_packet || !spec.condition.empty()) {
        problem = "takes a phase only";
      }
      break;
  }
  if (!problem.empty()) {
    return invalid_argument_error(kind + " breakpoint: " + problem);
  }
  FE_RETURN_IF_ERROR(check_name(true, spec.node));
  return check_name(false, spec.edge);
}

Result<std::uint64_t> DebugCore::add_breakpoint(const BreakpointSpec& spec) {
  if (!intrusive_allowed()) {
    return safe_mode_error("breakpoint");
  }
  FE_RETURN_IF_ERROR(check_spec(spec));
  FE_ASSIGN_OR_RETURN(DebugCondition condition, DebugCondition::parse(spec.condition));
  std::uint64_t id = 0;
  {
    const std::scoped_lock lock(mutex_);
    if (closed_) {
      return closed_error();
    }
    if (breakpoints_.size() >= kMaxBreakpoints) {
      return resource_exhausted_error("at most " + std::to_string(kMaxBreakpoints) +
                                      " breakpoints per session");
    }
    id = next_breakpoint_++;
    Breakpoint& breakpoint = breakpoints_[id];
    breakpoint.info.id = id;
    breakpoint.info.spec = spec;
    breakpoint.condition = std::move(condition);
  }
  Event event;
  event.node = spec.node;
  event.message =
      "breakpoint " + std::to_string(id) +
      " added: " + std::string(breakpoint_kind_name(spec.kind)) +
      (spec.node.empty() ? "" : " node '" + spec.node + "'") +
      (spec.edge.empty() ? "" : " edge '" + spec.edge + "'") +
      (spec.packet_id == 0 ? "" : " packet " + std::to_string(spec.packet_id)) +
      (spec.phase.has_value() ? " phase " + std::string(phase_kind_name(*spec.phase)) : "") +
      (spec.condition.empty() ? "" : " if " + spec.condition);
  event.debug =
      DebugEvent{DebugAction::BreakpointAdded, 0, id, StopPoint::BeforeActivation, {}, spec.edge};
  publish(std::move(event));
  return id;
}

Status DebugCore::remove_breakpoint(std::uint64_t id) {
  {
    const std::scoped_lock lock(mutex_);
    if (closed_) {
      return closed_error();
    }
    if (breakpoints_.erase(id) == 0) {
      return not_found_error("no breakpoint " + std::to_string(id));
    }
  }
  Event event;
  event.message = "breakpoint " + std::to_string(id) + " removed";
  event.debug =
      DebugEvent{DebugAction::BreakpointRemoved, 0, id, StopPoint::BeforeActivation, {}, {}};
  publish(std::move(event));
  return {};
}

std::vector<BreakpointInfo> DebugCore::breakpoints() const {
  const std::scoped_lock lock(mutex_);
  std::vector<BreakpointInfo> out;
  out.reserve(breakpoints_.size());
  for (const auto& entry : breakpoints_) {
    out.push_back(entry.second.info);
  }
  return out;
}

std::vector<DebugStop> DebugCore::stops() const {
  const std::scoped_lock lock(mutex_);
  std::vector<DebugStop> out;
  out.reserve(stops_.size());
  for (const auto& entry : stops_) {
    out.push_back(entry.second.stop);
  }
  return out;
}

Result<DebugStop> DebugCore::wait_stop(std::int64_t timeout_ns) {
  std::unique_lock lock(mutex_);
  const auto ready = [this] { return !stops_.empty() || closed_; };
  if (timeout_ns < 0) {
    cv_.wait(lock, ready);
  } else if (timeout_ns > 0) {
    cv_.wait_for(lock, std::chrono::nanoseconds(timeout_ns), ready);
  }
  if (!stops_.empty()) {
    return stops_.begin()->second.stop;
  }
  if (closed_) {
    return closed_error();
  }
  return Status(StatusCode::DeadlineExceeded, "no debug stop within the timeout");
}

bool DebugCore::find_stop_locked(std::uint64_t id, StopEntry& out) const {
  const auto it = id == 0 ? stops_.begin() : stops_.find(id);
  if (it == stops_.end()) {
    return false;
  }
  out = it->second;
  return true;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): stop, step, then the label.
Result<std::vector<DebugCore::StopEntry>> DebugCore::take_targets(std::uint64_t stop,
                                                                  std::optional<StepKind> step,
                                                                  const std::string& what) {
  const std::scoped_lock lock(mutex_);
  if (closed_) {
    return closed_error();
  }
  const bool phase = step == StepKind::Phase;
  if (phase && !run_session_) {
    return failed_precondition_error("Phase steps apply to Run sessions only");
  }
  std::vector<StopEntry> targets;
  if (phase || (stop == 0 && !step.has_value())) {
    targets.reserve(stops_.size());
    for (const auto& entry : stops_) {
      targets.push_back(entry.second);
    }
    phase_step_ = phase_step_ || phase;
  } else {
    StopEntry entry;
    if (!find_stop_locked(stop, entry)) {
      if (stop == 0) {
        return failed_precondition_error(what + ": no debug stop is open");
      }
      return not_found_error("no open debug stop " + std::to_string(stop));
    }
    if (step.has_value() && entry.stop.point == StopPoint::PhaseStart) {
      return failed_precondition_error(what + ": a phase stop steps by Phase or resumes only");
    }
    targets.push_back(std::move(entry));
  }
  // Phase stops end here; their driver wakes and reports the resume.
  for (const StopEntry& entry : targets) {
    if (entry.stop.point == StopPoint::PhaseStart) {
      stops_.erase(entry.stop.id);
    }
  }
  cv_.notify_all();
  return targets;
}

Status DebugCore::resume(std::uint64_t stop, std::optional<StepKind> step) {
  const std::string what =
      step.has_value() ? std::string(step_kind_name(*step)) + " step" : std::string("resume");
  if (!intrusive_allowed()) {
    return safe_mode_error(what);
  }
  FE_ASSIGN_OR_RETURN(const std::vector<StopEntry> targets, take_targets(stop, step, what));
  // Resuming every stop tolerates stops that ended meanwhile; one named stop does not.
  const bool every = step == StepKind::Phase || (stop == 0 && !step.has_value());
  const std::optional<StepKind> node_step = step == StepKind::Phase ? std::nullopt : step;
  Status result;
  for (const StopEntry& entry : targets) {
    if (entry.stop.point == StopPoint::PhaseStart) {
      continue;
    }
    const std::shared_ptr<InstanceCore> instance = entry.instance.lock();
    Status status =
        instance != nullptr
            ? instance->debug_resume(this, entry.stop.id, entry.stop.point, node_step)
            : not_found_error("debug stop " + std::to_string(entry.stop.id) + " has ended");
    if (!every) {
      result = std::move(status);
    }
  }
  return result;
}

Result<Inspection> DebugCore::build(const StopEntry* entry, const NodeSnapshot& snapshot,
                                    const PreviewOptions& options) const {
  Inspection out;
  out.node = snapshot.node;
  out.truncated = snapshot.truncated;
  const bool after = entry != nullptr && entry->stop.point == StopPoint::AfterActivation;
  if (entry != nullptr) {
    out.stop = entry->stop;
    if (entry->capture.packet != nullptr) {
      out.packet = inspect_packet(*entry->capture.packet, options, policy_);
    }
    out.outputs = views(entry->capture.outputs, options, policy_, out.truncated);
  }
  const std::vector<std::vector<PacketRef>>& bundle =
      after ? entry->capture.inputs : snapshot.bundle;
  for (const std::vector<PacketRef>& port : bundle) {
    out.bundle.push_back(views(port, options, policy_, out.truncated));
  }
  out.bundle_group = after ? entry->capture.group : snapshot.bundle_group;
  out.bundle_reason = after ? entry->capture.reason : snapshot.bundle_reason;
  out.bundle_key = after ? entry->capture.key : snapshot.bundle_key;
  for (const NodeSnapshot::Candidate& candidate : snapshot.candidates) {
    if (candidate.packet == nullptr) {
      continue;
    }
    out.candidates.push_back({candidate.group, candidate.port, candidate.used,
                              inspect_packet(*candidate.packet, options, policy_)});
  }
  for (const NodeSnapshot::Input& input : snapshot.inputs) {
    EdgeInspection edge;
    edge.edge = input.edge;
    edge.depth = input.depth;
    edge.bytes = input.bytes;
    edge.staged = input.staged;
    edge.head = views(input.head, options, policy_, out.truncated);
    out.inputs.push_back(std::move(edge));
  }
  return out;
}

Result<Inspection> DebugCore::inspect(std::uint64_t stop, const PreviewOptions& options) {
  FE_RETURN_IF_ERROR(check_preview_options(options));
  StopEntry entry;
  {
    const std::scoped_lock lock(mutex_);
    if (closed_) {
      return closed_error();
    }
    if (!find_stop_locked(stop, entry)) {
      return stop == 0 ? failed_precondition_error("inspect: no debug stop is open")
                       : not_found_error("no open debug stop " + std::to_string(stop));
    }
  }
  if (entry.stop.point == StopPoint::PhaseStart) {
    Inspection out;
    out.stop = entry.stop;
    return out;
  }
  const std::shared_ptr<InstanceCore> instance = entry.instance.lock();
  if (instance == nullptr) {
    return failed_precondition_error("inspect: the graph instance of debug stop " +
                                     std::to_string(entry.stop.id) + " is gone");
  }
  FE_ASSIGN_OR_RETURN(const NodeSnapshot snapshot,
                      instance->debug_snapshot(entry.stop.node, options.max_packets));
  return build(&entry, snapshot, options);
}

Result<Inspection> DebugCore::inspect_node(std::string_view node, const PreviewOptions& options) {
  FE_RETURN_IF_ERROR(check_preview_options(options));
  if (policy_.safe_mode && !policy_.inspect_in_safe_mode) {
    return safe_mode_error("inspection");
  }
  std::shared_ptr<InstanceCore> instance;
  {
    const std::scoped_lock lock(mutex_);
    if (closed_) {
      return closed_error();
    }
    const std::vector<std::shared_ptr<InstanceCore>> live = live_instances_locked();
    if (!live.empty()) {
      instance = live.back();
    }
  }
  if (instance == nullptr) {
    return failed_precondition_error(
        "inspect: no graph instance is attached (the Run is "
        "between phases or has ended)");
  }
  FE_ASSIGN_OR_RETURN(const NodeSnapshot snapshot,
                      instance->debug_snapshot(node, options.max_packets));
  return build(nullptr, snapshot, options);
}

std::string_view intervention_name(Intervention kind) noexcept {
  switch (kind) {
    case Intervention::Inject:
      return "inject";
    case Intervention::Replace:
      return "replace";
    case Intervention::Drop:
      return "drop";
    case Intervention::Duplicate:
      return "duplicate";
  }
  return "intervention";
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): kind, stop, then its arguments.
Status DebugCore::intervene(Intervention kind, std::uint64_t stop, std::string_view edge,
                            Packet* packet) {
  const std::string what(intervention_name(kind));
  if (!intrusive_allowed()) {
    return safe_mode_error(what);
  }
  StopEntry entry;
  {
    const std::scoped_lock lock(mutex_);
    if (closed_) {
      return closed_error();
    }
    if (!find_stop_locked(stop, entry)) {
      return stop == 0 ? failed_precondition_error(what + ": no debug stop is open")
                       : not_found_error("no open debug stop " + std::to_string(stop));
    }
  }
  const std::string at = what + " at debug stop " + std::to_string(entry.stop.id) + " (" +
                         std::string(stop_point_name(entry.stop.point)) + ")";
  if (entry.stop.point == StopPoint::PhaseStart) {
    return failed_precondition_error(at + ": a phase stop holds no node");
  }
  if (kind != Intervention::Inject && entry.stop.point != StopPoint::EdgePush) {
    return failed_precondition_error(
        at + ": only a stop of an Edge or PacketId breakpoint holds a packet in an edge");
  }
  if (kind != Intervention::Inject && entry.capture.packet == nullptr) {
    return failed_precondition_error(at + ": the held packet was dropped");
  }
  const std::shared_ptr<InstanceCore> instance = entry.instance.lock();
  if (instance == nullptr) {
    return failed_precondition_error(at + ": the graph instance is gone");
  }
  Result<PacketRef> held =
      instance->debug_intervene(this, entry.stop, entry.capture.packet, kind, edge, packet);
  if (!held.ok()) {
    return {held.status().code(), at + ": " + held.status().message()};
  }
  if (kind == Intervention::Replace || kind == Intervention::Drop) {
    const std::scoped_lock lock(mutex_);
    const auto it = stops_.find(entry.stop.id);
    if (it != stops_.end()) {
      it->second.capture.packet = std::move(held).value();
    }
  }
  return {};
}

bool DebugCore::tainted() const {
  const std::scoped_lock lock(mutex_);
  return tainted_;
}

std::vector<std::shared_ptr<InstanceCore>> DebugCore::live_instances_locked() {
  std::vector<std::shared_ptr<InstanceCore>> live;
  std::vector<std::weak_ptr<InstanceCore>> kept;
  for (const std::weak_ptr<InstanceCore>& weak : instances_) {
    if (std::shared_ptr<InstanceCore> instance = weak.lock()) {
      live.push_back(std::move(instance));
      kept.push_back(weak);
    }
  }
  instances_ = std::move(kept);
  return live;
}

void DebugCore::add_instance(const std::shared_ptr<InstanceCore>& instance) {
  const std::scoped_lock lock(mutex_);
  (void)live_instances_locked();  // prunes the instances that are gone
  instances_.push_back(instance);
}

void DebugCore::close() {
  std::vector<std::shared_ptr<InstanceCore>> instances;
  {
    const std::scoped_lock lock(mutex_);
    if (closed_) {
      return;
    }
    closed_ = true;
    breakpoints_.clear();
    for (auto it = stops_.begin(); it != stops_.end();) {
      it = it->second.stop.point == StopPoint::PhaseStart ? stops_.erase(it) : std::next(it);
    }
    instances = live_instances_locked();
    cv_.notify_all();
  }
  for (const std::shared_ptr<InstanceCore>& instance : instances) {
    instance->detach_debug(this);
  }
  Event event;
  event.message = "debug session closed";
  event.debug = DebugEvent{DebugAction::SessionClosed, 0, 0, StopPoint::BeforeActivation, {}, {}};
  publish(std::move(event));
}

// ---- Instance side ----

std::uint64_t DebugCore::match_node(BreakpointKind kind, std::string_view node,
                                    const std::vector<std::vector<PacketRef>>* inputs) {
  const std::scoped_lock lock(mutex_);
  std::uint64_t first = 0;
  for (auto& [id, breakpoint] : breakpoints_) {
    const BreakpointSpec& spec = breakpoint.info.spec;
    if (spec.kind == kind && spec.node == node && any_matches(breakpoint.condition, inputs)) {
      ++breakpoint.info.hits;
      first = first == 0 ? id : first;
    }
  }
  return first;
}

std::uint64_t DebugCore::match_push(std::string_view edge, std::string_view consumer,
                                    const Packet& packet) {
  const std::scoped_lock lock(mutex_);
  std::uint64_t first = 0;
  for (auto& [id, breakpoint] : breakpoints_) {
    const BreakpointSpec& spec = breakpoint.info.spec;
    bool hit = false;
    if (spec.kind == BreakpointKind::Edge) {
      hit = spec.edge == edge;
    } else if (spec.kind == BreakpointKind::PacketId) {
      hit = packet.header().packet_id == spec.packet_id &&
            (spec.edge.empty() || spec.edge == edge) &&
            (spec.node.empty() || spec.node == consumer);
    }
    if (hit && breakpoint.condition.matches(packet)) {
      ++breakpoint.info.hits;
      first = first == 0 ? id : first;
    }
  }
  return first;
}

bool DebugCore::wants_after(std::string_view node) const {
  const std::scoped_lock lock(mutex_);
  return std::any_of(breakpoints_.begin(), breakpoints_.end(), [node](const auto& entry) {
    return entry.second.info.spec.kind == BreakpointKind::AfterActivation &&
           entry.second.info.spec.node == node;
  });
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): stop, instance, node, capture.
std::uint64_t DebugCore::open_stop(DebugStop stop, std::weak_ptr<InstanceCore> instance,
                                   std::size_t node, StopCapture capture) {
  const std::scoped_lock lock(mutex_);
  if (closed_) {
    return 0;
  }
  const std::uint64_t id = next_stop_++;
  stop.id = id;
  stops_[id] = StopEntry{std::move(stop), std::move(instance), node, std::move(capture)};
  // Tainted before wait_stop() can return the stop (the instance's note_tainted() comes
  // after it published the Stopped event).
  tainted_ = true;
  cv_.notify_all();
  return id;
}

void DebugCore::publish_resumed(const StopEntry& entry) const {
  Event event;
  event.run_id = entry.stop.run_id;
  event.plan_run_id = entry.stop.plan_run_id;
  event.phase = entry.stop.phase;
  event.graph = entry.stop.graph;
  event.node = entry.stop.node;
  event.message = "debug stop " + std::to_string(entry.stop.id) + " resumed";
  event.debug = DebugEvent{DebugAction::Resumed, entry.stop.id,   entry.stop.breakpoint,
                           entry.stop.point,     entry.stop.step, entry.stop.edge};
  publish(std::move(event));
}

void DebugCore::close_stop(std::uint64_t id) {
  StopEntry entry;
  {
    const std::scoped_lock lock(mutex_);
    const auto it = stops_.find(id);
    if (it == stops_.end()) {
      return;
    }
    entry = std::move(it->second);
    stops_.erase(it);
  }
  publish_resumed(entry);
}

void DebugCore::note_tainted() {
  const std::scoped_lock lock(mutex_);
  tainted_ = true;
}

// ---- Run side ----

void DebugCore::phase_gate(PhaseKind phase, const Event& context,
                           const std::function<bool()>& stopping) {
  std::unique_lock lock(mutex_);
  if (closed_ || interrupted_ || !intrusive_allowed()) {
    return;
  }
  std::uint64_t breakpoint = 0;
  for (auto& [id, entry] : breakpoints_) {
    const BreakpointSpec& spec = entry.info.spec;
    if (spec.kind == BreakpointKind::Phase && (!spec.phase.has_value() || *spec.phase == phase)) {
      ++entry.info.hits;
      breakpoint = breakpoint == 0 ? id : breakpoint;
    }
  }
  const bool step = phase_step_;
  if (!step && breakpoint == 0) {
    return;
  }
  phase_step_ = false;
  StopEntry entry;
  entry.stop.id = next_stop_++;
  entry.stop.point = StopPoint::PhaseStart;
  entry.stop.breakpoint = breakpoint;
  if (step) {
    entry.stop.step = StepKind::Phase;
  }
  entry.stop.graph = context.graph;
  entry.stop.plan_run_id = context.plan_run_id;
  entry.stop.phase = phase;
  entry.stop.time_ns = monotonic_ns();
  const std::uint64_t id = entry.stop.id;
  const bool first_taint = !tainted_;
  tainted_ = true;
  stops_[id] = entry;
  cv_.notify_all();
  lock.unlock();
  Event stopped = context;
  stopped.message = "debug stop " + std::to_string(id) + " at PhaseStart of phase " +
                    std::string(phase_kind_name(phase));
  stopped.debug =
      DebugEvent{DebugAction::Stopped, id, breakpoint, StopPoint::PhaseStart, entry.stop.step, {}};
  publish(std::move(stopped));
  if (first_taint) {
    Event tainted = context;
    tainted.severity = LogLevel::Warn;
    tainted.message = "run " + std::to_string(context.plan_run_id) +
                      " is debug-tainted: a breakpoint or step changed its live behaviour";
    tainted.debug = DebugEvent{DebugAction::Tainted, 0, 0, StopPoint::PhaseStart, {}, {}};
    publish(std::move(tainted));
  }
  // A stop_phase() that came before the stop opened released nothing: end it now. One that
  // comes after this check finds the stop and releases it (release_phase_stops()).
  const bool stop_requested = stopping();
  lock.lock();
  if (stop_requested) {
    stops_.erase(id);
  }
  cv_.wait(lock, [this, id] { return stops_.count(id) == 0 || closed_ || interrupted_; });
  stops_.erase(id);
  lock.unlock();
  publish_resumed(entry);
}

void DebugCore::interrupt() {
  const std::scoped_lock lock(mutex_);
  interrupted_ = true;
  cv_.notify_all();
}

void DebugCore::release_phase_stops() {
  const std::scoped_lock lock(mutex_);
  for (auto it = stops_.begin(); it != stops_.end();) {
    it = it->second.stop.point == StopPoint::PhaseStart ? stops_.erase(it) : std::next(it);
  }
  cv_.notify_all();
}

}  // namespace detail

// ---- DebugSession ----

DebugSession::DebugSession(std::shared_ptr<detail::DebugCore> core) noexcept
    : core_(std::move(core)) {}

// NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
DebugSession::~DebugSession() {
  core_->close();
}

bool DebugSession::intrusive_allowed() const noexcept {
  return core_->intrusive_allowed();
}

const DebugPolicy& DebugSession::policy() const noexcept {
  return core_->policy();
}

Result<std::uint64_t> DebugSession::add_breakpoint(const BreakpointSpec& spec) {
  return core_->add_breakpoint(spec);
}

Status DebugSession::remove_breakpoint(std::uint64_t id) {
  return core_->remove_breakpoint(id);
}

std::vector<BreakpointInfo> DebugSession::breakpoints() const {
  return core_->breakpoints();
}

std::vector<DebugStop> DebugSession::stops() const {
  return core_->stops();
}

Result<DebugStop> DebugSession::wait_stop(std::int64_t timeout_ns) {
  return core_->wait_stop(timeout_ns);
}

Status DebugSession::resume(std::uint64_t stop) {
  return core_->resume(stop, std::nullopt);
}

Status DebugSession::step(StepKind kind, std::uint64_t stop) {
  return core_->resume(stop, kind);
}

Result<Inspection> DebugSession::inspect(std::uint64_t stop, const PreviewOptions& options) {
  return core_->inspect(stop, options);
}

Result<Inspection> DebugSession::inspect_node(std::string_view node,
                                              const PreviewOptions& options) {
  return core_->inspect_node(node, options);
}

Status DebugSession::inject(std::uint64_t stop, std::string_view edge, Packet packet) {
  return core_->intervene(detail::Intervention::Inject, stop, edge, &packet);
}

Status DebugSession::replace(std::uint64_t stop, Packet packet) {
  return core_->intervene(detail::Intervention::Replace, stop, {}, &packet);
}

Status DebugSession::drop(std::uint64_t stop) {
  return core_->intervene(detail::Intervention::Drop, stop, {}, nullptr);
}

Status DebugSession::duplicate(std::uint64_t stop) {
  return core_->intervene(detail::Intervention::Duplicate, stop, {}, nullptr);
}

bool DebugSession::tainted() const {
  return core_->tainted();
}

void DebugSession::close() {
  core_->close();
}

// ---- GraphInstance ----

Result<std::unique_ptr<DebugSession>> GraphInstance::open_debug_session() {
  const detail::EngineEnvironment& environment = core_->environment();
  if (!environment.debug.enabled) {
    return failed_precondition_error("graph '" + core_->revision().name() +
                                     "': debugging is disabled (EngineOptions::debug.enabled)");
  }
  std::set<std::string> nodes;
  std::set<std::string> edges;
  detail::debug_graph_ids(core_->revision(), nodes, edges);
  auto core = std::make_shared<detail::DebugCore>(environment.debug, environment.events, false, 0,
                                                  core_->revision().name(), std::move(nodes),
                                                  std::move(edges));
  FE_RETURN_IF_ERROR(core_->attach_debug(core));
  core->publish_opened();
  return std::unique_ptr<DebugSession>(new DebugSession(std::move(core)));
}

#else  // !FE_HAVE_DEBUG

// FE_WITH_DEBUG=OFF: the debugger is not built. The public entry points stay (the headers are
// the same in both modes) and report Unimplemented; no session can be created, so the
// DebugSession members are never reached.

namespace {

Status not_built() {
  return {StatusCode::Unimplemented, "this build has no debug support (FE_WITH_DEBUG=OFF)"};
}

}  // namespace

PacketView inspect_packet(const Packet& packet, const PreviewOptions& options,
                          const DebugPolicy& policy) {
  (void)options, (void)policy;
  PacketView view;
  view.header = packet.header();
  view.control = control_kind(packet);
  return view;  // no metadata or payload preview without the debugger
}

Status check_debug_condition(std::string_view condition) {
  (void)condition;
  return not_built();
}

// NOLINTBEGIN(readability-convert-member-functions-to-static): the same members, without a session.
DebugSession::DebugSession(std::shared_ptr<detail::DebugCore> core) noexcept
    : core_(std::move(core)) {}

DebugSession::~DebugSession() = default;

bool DebugSession::intrusive_allowed() const noexcept {
  return false;
}

const DebugPolicy& DebugSession::policy() const noexcept {
  static const DebugPolicy kNone{false, true, false, {}};
  return kNone;
}

Result<std::uint64_t> DebugSession::add_breakpoint(const BreakpointSpec& spec) {
  (void)spec;
  return not_built();
}

Status DebugSession::remove_breakpoint(std::uint64_t id) {
  (void)id;
  return not_built();
}

std::vector<BreakpointInfo> DebugSession::breakpoints() const {
  return {};
}

std::vector<DebugStop> DebugSession::stops() const {
  return {};
}

Result<DebugStop> DebugSession::wait_stop(std::int64_t timeout_ns) {
  (void)timeout_ns;
  return not_built();
}

Status DebugSession::resume(std::uint64_t stop) {
  (void)stop;
  return not_built();
}

Status DebugSession::step(StepKind kind, std::uint64_t stop) {
  (void)kind, (void)stop;
  return not_built();
}

Result<Inspection> DebugSession::inspect(std::uint64_t stop, const PreviewOptions& options) {
  (void)stop, (void)options;
  return not_built();
}

Result<Inspection> DebugSession::inspect_node(std::string_view node,
                                              const PreviewOptions& options) {
  (void)node, (void)options;
  return not_built();
}

// NOLINTNEXTLINE(performance-unnecessary-value-param): the signature of the public API.
Status DebugSession::inject(std::uint64_t stop, std::string_view edge, Packet packet) {
  (void)stop, (void)edge, (void)packet;
  return not_built();
}

// NOLINTNEXTLINE(performance-unnecessary-value-param): the signature of the public API.
Status DebugSession::replace(std::uint64_t stop, Packet packet) {
  (void)stop, (void)packet;
  return not_built();
}

Status DebugSession::drop(std::uint64_t stop) {
  (void)stop;
  return not_built();
}

Status DebugSession::duplicate(std::uint64_t stop) {
  (void)stop;
  return not_built();
}

bool DebugSession::tainted() const {
  return false;
}

void DebugSession::close() {}

Result<std::unique_ptr<DebugSession>> GraphInstance::open_debug_session() {
  return not_built();
}
// NOLINTEND(readability-convert-member-functions-to-static)

#endif  // FE_HAVE_DEBUG

}  // namespace fe
