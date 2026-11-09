// Minimal PLY reader: ASCII and binary little-endian, vertex x/y/z and face index lists.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/status.h"

#include "flowengine_scanner/ground_truth.h"
#include "flowengine_scanner/math.h"
#include "flowengine_scanner/mesh.h"

namespace fe::scanner {
namespace {

enum class ScalarType : std::uint8_t {
  Int8,
  UInt8,
  Int16,
  UInt16,
  Int32,
  UInt32,
  Float32,
  Float64
};

struct Property {
  std::string name;
  ScalarType type = ScalarType::Float32;
  bool is_list = false;
  ScalarType count_type = ScalarType::UInt8;
};

struct Element {
  std::string name;
  std::uint64_t count = 0;
  std::vector<Property> properties;
};

// A sanity cap on the number of list entries of one face.
constexpr double kMaxListLength = 1024;
// Vertex storage reserved per remaining body byte is capped as if a vertex took this many
// bytes (three binary floats); smaller vertices just grow the vector.
constexpr std::size_t kReserveBytesPerVertex = 12;

bool parse_type(std::string_view text, ScalarType& out) {
  struct Name {
    std::string_view name;
    ScalarType type;
  };
  static constexpr std::array<Name, 16> kNames{{
      {"char", ScalarType::Int8},
      {"int8", ScalarType::Int8},
      {"uchar", ScalarType::UInt8},
      {"uint8", ScalarType::UInt8},
      {"short", ScalarType::Int16},
      {"int16", ScalarType::Int16},
      {"ushort", ScalarType::UInt16},
      {"uint16", ScalarType::UInt16},
      {"int", ScalarType::Int32},
      {"int32", ScalarType::Int32},
      {"uint", ScalarType::UInt32},
      {"uint32", ScalarType::UInt32},
      {"float", ScalarType::Float32},
      {"float32", ScalarType::Float32},
      {"double", ScalarType::Float64},
      {"float64", ScalarType::Float64},
  }};
  for (const Name& n : kNames) {
    if (n.name == text) {
      out = n.type;
      return true;
    }
  }
  return false;
}

std::size_t type_size(ScalarType type) noexcept {
  switch (type) {
    case ScalarType::Int8:
    case ScalarType::UInt8:
      return 1;
    case ScalarType::Int16:
    case ScalarType::UInt16:
      return 2;
    case ScalarType::Int32:
    case ScalarType::UInt32:
    case ScalarType::Float32:
      return 4;
    case ScalarType::Float64:
      return 8;
  }
  return 0;
}

std::vector<std::string_view> split_words(std::string_view line) {
  std::vector<std::string_view> words;
  std::size_t i = 0;
  while (i < line.size()) {
    while (i < line.size() && (line[i] == ' ' || line[i] == '\t' || line[i] == '\r')) {
      ++i;
    }
    const std::size_t start = i;
    while (i < line.size() && line[i] != ' ' && line[i] != '\t' && line[i] != '\r') {
      ++i;
    }
    if (i > start) {
      words.push_back(line.substr(start, i - start));
    }
  }
  return words;
}

// Reads scalar values from the body, in ASCII or binary little-endian.
class BodyReader {
 public:
  BodyReader(const std::uint8_t* data, std::size_t size, bool ascii)
      : data_(data), size_(size), ascii_(ascii) {}

  bool read(ScalarType type, double& out) {
    return ascii_ ? read_ascii(type, out) : read_binary(type, out);
  }
  // Bytes not yet consumed (every item of an element with properties consumes at least one).
  std::size_t remaining() const noexcept { return size_ - pos_; }

 private:
  bool read_ascii(ScalarType type, double& out) {
    while (pos_ < size_ && is_space(data_[pos_])) {
      ++pos_;
    }
    const std::size_t start = pos_;
    while (pos_ < size_ && !is_space(data_[pos_])) {
      ++pos_;
    }
    if (pos_ == start) {
      return false;
    }
    token_.assign(reinterpret_cast<const char*>(data_ + start),  // NOLINT(*-reinterpret-cast)
                  pos_ - start);
    char* end = nullptr;
    out = std::strtod(token_.c_str(), &end);
    if (end != token_.c_str() + token_.size() || !std::isfinite(out)) {
      return false;
    }
    if (type != ScalarType::Float32 && type != ScalarType::Float64 && out != std::floor(out)) {
      return false;
    }
    return true;
  }

  bool read_binary(ScalarType type, double& out) {
    const std::size_t n = type_size(type);
    if (n > size_ - pos_) {
      return false;
    }
    std::uint64_t bits = 0;
    for (std::size_t i = 0; i < n; ++i) {
      bits |= static_cast<std::uint64_t>(data_[pos_ + i]) << (8U * i);
    }
    pos_ += n;
    switch (type) {
      case ScalarType::Int8:
        out = static_cast<std::int8_t>(static_cast<std::uint8_t>(bits));
        return true;
      case ScalarType::UInt8:
        out = static_cast<double>(bits);
        return true;
      case ScalarType::Int16:
        out = static_cast<std::int16_t>(static_cast<std::uint16_t>(bits));
        return true;
      case ScalarType::UInt16:
        out = static_cast<double>(bits);
        return true;
      case ScalarType::Int32:
        out = static_cast<std::int32_t>(static_cast<std::uint32_t>(bits));
        return true;
      case ScalarType::UInt32:
        out = static_cast<double>(bits);
        return true;
      case ScalarType::Float32: {
        const auto b32 = static_cast<std::uint32_t>(bits);
        float f = 0;
        std::memcpy(&f, &b32, sizeof f);
        out = f;
        return std::isfinite(out);
      }
      case ScalarType::Float64: {
        std::memcpy(&out, &bits, sizeof out);
        return std::isfinite(out);
      }
    }
    return false;
  }

  static bool is_space(std::uint8_t c) noexcept {
    return c == ' ' || c == '\t' || c == '\r' || c == '\n';
  }

  const std::uint8_t* data_;
  std::size_t size_;
  bool ascii_;
  std::size_t pos_ = 0;
  std::string token_;
};

Status malformed(const std::string& what) {
  return invalid_argument_error("PLY: " + what);
}

struct Header {
  bool ascii = false;
  std::vector<Element> elements;
  // Offset of the body (the byte after "end_header\n").
  std::size_t body = 0;
};

Status parse_element_line(const std::vector<std::string_view>& words, Header& header) {
  const std::string count(words.size() == 3 ? words[2] : std::string_view());
  char* end = nullptr;
  const unsigned long long n = std::strtoull(count.c_str(), &end, 10);
  if (words.size() != 3 || count.empty() || end != count.c_str() + count.size()) {
    return malformed("bad element line");
  }
  header.elements.push_back({std::string(words[1]), n, {}});
  return {};
}

Status parse_property_line(const std::vector<std::string_view>& words, Header& header) {
  if (header.elements.empty()) {
    return malformed("property before any element");
  }
  Property p;
  if (words.size() == 5 && words[1] == "list") {
    p.is_list = true;
    if (!parse_type(words[2], p.count_type) || !parse_type(words[3], p.type) ||
        p.count_type == ScalarType::Float32 || p.count_type == ScalarType::Float64) {
      return malformed("bad list property types");
    }
    p.name = std::string(words[4]);
  } else if (words.size() == 3) {
    if (!parse_type(words[1], p.type)) {
      return malformed("unknown property type '" + std::string(words[1]) + "'");
    }
    p.name = std::string(words[2]);
  } else {
    return malformed("bad property line");
  }
  header.elements.back().properties.push_back(std::move(p));
  return {};
}

struct HeaderState {
  bool have_format = false;
  bool ended = false;
};

// One header line after the signature.
Status parse_header_line(const std::vector<std::string_view>& words, Header& header,
                         HeaderState& state) {
  if (words.empty() || words[0] == "comment" || words[0] == "obj_info") {
    return {};
  }
  if (words[0] == "end_header") {
    state.ended = true;
    return {};
  }
  if (words[0] == "format") {
    if (words.size() != 3 || (words[1] != "ascii" && words[1] != "binary_little_endian")) {
      return malformed("unsupported format line (ascii or binary_little_endian 1.0)");
    }
    header.ascii = words[1] == "ascii";
    state.have_format = true;
    return {};
  }
  if (words[0] == "element") {
    return parse_element_line(words, header);
  }
  if (words[0] == "property") {
    return parse_property_line(words, header);
  }
  return malformed("unknown header keyword '" + std::string(words[0]) + "'");
}

Result<Header> parse_header(std::string_view text) {
  Header header;
  HeaderState state;
  std::size_t pos = 0;
  bool first = true;
  while (!state.ended && pos < text.size()) {
    const std::size_t newline = text.find('\n', pos);
    const std::size_t stop = newline == std::string_view::npos ? text.size() : newline;
    const std::vector<std::string_view> words = split_words(text.substr(pos, stop - pos));
    pos = newline == std::string_view::npos ? text.size() : newline + 1;
    if (first) {
      if (words != std::vector<std::string_view>{"ply"}) {
        return malformed("missing 'ply' signature");
      }
      first = false;
      continue;
    }
    FE_RETURN_IF_ERROR(parse_header_line(words, header, state));
  }
  if (!state.ended || !state.have_format) {
    return malformed("incomplete header");
  }
  header.body = pos;
  return header;
}

// Where an element's useful properties are (-1 when absent).
struct Layout {
  bool is_vertex = false;
  bool is_face = false;
  std::array<int, 3> xyz{-1, -1, -1};
  int indices = -1;
};

Result<Layout> layout_of(const Element& element) {
  Layout layout;
  layout.is_vertex = element.name == "vertex";
  layout.is_face = element.name == "face";
  constexpr std::array<std::string_view, 3> kAxes{"x", "y", "z"};
  for (std::size_t i = 0; i < element.properties.size(); ++i) {
    const Property& p = element.properties[i];
    for (std::size_t axis = 0; axis < 3; ++axis) {
      if (layout.is_vertex && !p.is_list && p.name == kAxes[axis]) {
        layout.xyz[axis] = static_cast<int>(i);
      }
    }
    if (layout.is_face && p.is_list && (p.name == "vertex_indices" || p.name == "vertex_index")) {
      layout.indices = static_cast<int>(i);
    }
  }
  if (layout.is_vertex && (layout.xyz[0] < 0 || layout.xyz[1] < 0 || layout.xyz[2] < 0)) {
    return malformed("vertex element lacks x, y or z");
  }
  if (layout.is_face && layout.indices < 0) {
    return malformed("face element lacks vertex_indices");
  }
  return layout;
}

// Reads one list; when `polygon` is given, appends its entries as vertex indices (checked
// against `vertex_count`).
Status read_list(BodyReader& body, const Property& p, std::size_t vertex_count,
                 std::vector<std::uint32_t>* polygon) {
  double n = 0;
  if (!body.read(p.count_type, n) || n < 0 || n > kMaxListLength) {
    return malformed("bad list length");
  }
  for (int k = 0; k < static_cast<int>(n); ++k) {
    double value = 0;
    if (!body.read(p.type, value)) {
      return malformed("truncated list");
    }
    if (polygon != nullptr) {
      if (value < 0 || value >= static_cast<double>(vertex_count) || value != std::floor(value)) {
        return malformed("face index out of range or not an integer");
      }
      polygon->push_back(static_cast<std::uint32_t>(value));
    }
  }
  return {};
}

// Reads one item of `element` into `mesh` (a vertex, or a face triangulated as a fan).
Status read_item(BodyReader& body, const Element& element, const Layout& layout, TriangleMesh& mesh,
                 std::vector<std::uint32_t>& polygon) {
  Vec3 v;
  polygon.clear();
  for (std::size_t i = 0; i < element.properties.size(); ++i) {
    const Property& p = element.properties[i];
    const auto index = static_cast<int>(i);
    if (p.is_list) {
      FE_RETURN_IF_ERROR(
          read_list(body, p, mesh.vertices.size(), index == layout.indices ? &polygon : nullptr));
      continue;
    }
    double value = 0;
    if (!body.read(p.type, value)) {
      return malformed("truncated or bad value in element '" + element.name + "'");
    }
    for (std::size_t axis = 0; axis < 3; ++axis) {
      if (index == layout.xyz[axis]) {
        v[axis] = value;
      }
    }
  }
  if (layout.is_vertex) {
    mesh.vertices.push_back(v);
  }
  for (std::size_t k = 1; k + 1 < polygon.size(); ++k) {
    mesh.triangles.push_back({polygon[0], polygon[k], polygon[k + 1]});
  }
  return {};
}

}  // namespace

Result<TriangleMesh> parse_ply(const std::uint8_t* data, std::size_t size) {
  // The file's bytes viewed as text.
  const std::string_view text(reinterpret_cast<const char*>(data),  // NOLINT(*-reinterpret-cast)
                              size);
  FE_ASSIGN_OR_RETURN(const Header header, parse_header(text));
  TriangleMesh mesh;
  BodyReader body(data + header.body, size - header.body, header.ascii);
  bool have_vertices = false;
  std::vector<std::uint32_t> polygon;
  for (const Element& element : header.elements) {
    FE_ASSIGN_OR_RETURN(const Layout layout, layout_of(element));
    // Each item reads at least one byte, so a larger count cannot be satisfied (and an element
    // without properties would loop without reading anything).
    if (element.count > 0 && (element.properties.empty() || element.count > body.remaining())) {
      return malformed("element '" + element.name + "' count exceeds the file size");
    }
    if (layout.is_vertex) {
      mesh.vertices.reserve(std::min(static_cast<std::size_t>(element.count),
                                     body.remaining() / kReserveBytesPerVertex));
      have_vertices = true;
    }
    for (std::uint64_t item = 0; item < element.count; ++item) {
      FE_RETURN_IF_ERROR(read_item(body, element, layout, mesh, polygon));
    }
  }
  if (!have_vertices) {
    return malformed("no vertex element");
  }
  return mesh;
}

Result<TriangleMesh> load_ply(const std::string& path) {
  FE_ASSIGN_OR_RETURN(const std::vector<std::uint8_t> bytes, read_file(path));
  Result<TriangleMesh> mesh = parse_ply(bytes.data(), bytes.size());
  if (!mesh.ok()) {
    return Status{mesh.status().code(), path + ": " + mesh.status().message()};
  }
  return mesh;
}

}  // namespace fe::scanner
