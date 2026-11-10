// Streamed binary PLY files of the final cloud and mesh (flowengine_scanner/finalize.h) and
// of the preview cloud (flowengine_scanner/preview.h).
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include "flowengine/status.h"

#include "../io/file_stream.h"
#include "flowengine_scanner/finalize.h"
#include "flowengine_scanner/math.h"
#include "flowengine_scanner/mesh.h"
#include "flowengine_scanner/preview.h"

namespace fe::scanner {
namespace {

using detail::OutFile;

constexpr std::size_t kCloudPointBytes = (7 * sizeof(float)) + sizeof(std::uint16_t);
constexpr std::size_t kMeshVertexBytes = 3 * sizeof(float);
constexpr std::size_t kMeshFaceBytes = 1 + (3 * sizeof(std::uint32_t));
constexpr std::size_t kFlushBytes = std::size_t{1} << 20U;

std::string cloud_header(std::uint64_t points) {
  return "ply\nformat binary_little_endian 1.0\ncomment FlowEngine scan.preview_fusion\n"
         "element vertex " +
         std::to_string(points) +
         "\nproperty float x\nproperty float y\nproperty float z\nproperty float nx\n"
         "property float ny\nproperty float nz\nproperty float weight\nproperty ushort frames\n"
         "end_header\n";
}

std::string mesh_header(std::uint64_t vertices, std::uint64_t faces) {
  return "ply\nformat binary_little_endian 1.0\ncomment FlowEngine scan.mesher\n"
         "element vertex " +
         std::to_string(vertices) +
         "\nproperty float x\nproperty float y\nproperty float z\n"
         "element face " +
         std::to_string(faces) + "\nproperty list uchar int vertex_indices\nend_header\n";
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): the value, then its byte count.
void put(std::vector<std::uint8_t>& bytes, std::uint32_t bits, unsigned size) {
  for (unsigned i = 0; i < size; ++i) {
    bytes.push_back(static_cast<std::uint8_t>((bits >> (8U * i)) & 0xFFU));
  }
}

void put_float(std::vector<std::uint8_t>& bytes, float f) {
  std::uint32_t bits = 0;
  std::memcpy(&bits, &f, sizeof bits);
  put(bytes, bits, 4);
}

}  // namespace

// ---- CloudPlyWriter ----

struct CloudPlyWriter::Files {
  std::vector<std::unique_ptr<OutFile>> outs;
  std::vector<std::uint8_t> bytes;
};

CloudPlyWriter::CloudPlyWriter() : files_(std::make_unique<Files>()) {}
CloudPlyWriter::~CloudPlyWriter() = default;

Status CloudPlyWriter::open(const std::vector<std::string>& targets, std::uint64_t points) {
  files_->outs.clear();
  points_ = points;
  added_ = 0;
  const std::string header = cloud_header(points);
  bytes_ = header.size() + (points * kCloudPointBytes);
  for (const std::string& target : targets) {
    FE_RETURN_IF_ERROR(detail::check_free_disk(target, bytes_, "the cloud PLY"));
    files_->outs.push_back(std::make_unique<OutFile>());
    FE_RETURN_IF_ERROR(files_->outs.back()->open(target));
    files_->outs.back()->write(header.data(), header.size());
  }
  return {};
}

Status CloudPlyWriter::add_block(const PreviewBlock& block) {
  added_ += block.voxels.size();
  if (files_->outs.empty()) {
    return {};
  }
  std::vector<std::uint8_t>& bytes = files_->bytes;
  bytes.clear();
  for (const PreviewVoxel& v : block.voxels) {
    for (const float f : v.position) {
      put_float(bytes, f);
    }
    for (const float f : v.normal) {
      put_float(bytes, f);
    }
    put_float(bytes, v.weight);
    put(bytes, v.frames, 2);
  }
  for (const auto& out : files_->outs) {
    out->write(bytes.data(), bytes.size());
    FE_RETURN_IF_ERROR(out->status());
  }
  return {};
}

Status CloudPlyWriter::finish() {
  Status status;
  for (const auto& out : files_->outs) {
    const Status closed = out->close();
    if (status.ok()) {
      status = closed;
    }
  }
  files_->outs.clear();
  FE_RETURN_IF_ERROR(status);
  if (added_ != points_) {
    return failed_precondition_error("cloud PLY: " + std::to_string(added_) + " points for " +
                                     std::to_string(points_) + " announced");
  }
  return {};
}

Status write_preview_ply(const std::string& path, const std::vector<PreviewBlock>& blocks) {
  std::uint64_t count = 0;
  for (const PreviewBlock& b : blocks) {
    count += b.voxels.size();
  }
  CloudPlyWriter writer;
  FE_RETURN_IF_ERROR(writer.open({path}, count));
  for (const PreviewBlock& b : blocks) {
    FE_RETURN_IF_ERROR(writer.add_block(b));
  }
  return writer.finish();
}

// ---- MeshPlyWriter ----

struct MeshPlyWriter::Files {
  std::vector<std::string> targets;
  std::string vertex_path;
  std::string face_path;
  OutFile vertex_file;
  OutFile face_file;
  std::vector<std::uint8_t> vertex_bytes;
  std::vector<std::uint8_t> face_bytes;

  void remove_scratch() {
    if (vertex_file.is_open()) {
      (void)vertex_file.close();
    }
    if (face_file.is_open()) {
      (void)face_file.close();
    }
    detail::remove_quietly(vertex_path);
    detail::remove_quietly(face_path);
    vertex_path.clear();
    face_path.clear();
  }
};

MeshPlyWriter::MeshPlyWriter() : files_(std::make_unique<Files>()) {}

MeshPlyWriter::~MeshPlyWriter() {
  files_->remove_scratch();
}

Status MeshPlyWriter::open(const std::vector<std::string>& targets,
                           const std::string& scratch_prefix) {
  files_->remove_scratch();
  files_->targets = targets;
  vertices_ = 0;
  triangles_ = 0;
  if (targets.empty()) {
    return {};
  }
  files_->vertex_path = scratch_prefix + "-vertices.tmp";
  files_->face_path = scratch_prefix + "-faces.tmp";
  FE_RETURN_IF_ERROR(files_->vertex_file.open(files_->vertex_path));
  return files_->face_file.open(files_->face_path);
}

Status MeshPlyWriter::vertex(const Vec3& v) {
  ++vertices_;
  if (files_->targets.empty()) {
    return {};
  }
  std::vector<std::uint8_t>& bytes = files_->vertex_bytes;
  for (const double c : {v.x, v.y, v.z}) {
    put_float(bytes, static_cast<float>(c));
  }
  if (bytes.size() >= kFlushBytes) {
    files_->vertex_file.write(bytes.data(), bytes.size());
    bytes.clear();
  }
  return files_->vertex_file.status();
}

Status MeshPlyWriter::triangle(const std::array<std::uint32_t, 3>& t) {
  ++triangles_;
  if (files_->targets.empty()) {
    return {};
  }
  std::vector<std::uint8_t>& bytes = files_->face_bytes;
  bytes.push_back(3);
  for (const std::uint32_t i : t) {
    put(bytes, i, 4);
  }
  if (bytes.size() >= kFlushBytes) {
    files_->face_file.write(bytes.data(), bytes.size());
    bytes.clear();
  }
  return files_->face_file.status();
}

std::uint64_t MeshPlyWriter::bytes() const noexcept {
  return mesh_header(vertices_, triangles_).size() + (vertices_ * kMeshVertexBytes) +
         (triangles_ * kMeshFaceBytes);
}

std::uint64_t MeshPlyWriter::scratch_bytes() const noexcept {
  return files_->targets.empty() ? 0
                                 : (vertices_ * kMeshVertexBytes) + (triangles_ * kMeshFaceBytes);
}

Status MeshPlyWriter::finish() {
  Files& f = *files_;
  if (f.targets.empty()) {
    return {};
  }
  f.vertex_file.write(f.vertex_bytes.data(), f.vertex_bytes.size());
  f.face_file.write(f.face_bytes.data(), f.face_bytes.size());
  f.vertex_bytes = {};
  f.face_bytes = {};
  Status status = f.vertex_file.close();
  const Status faces = f.face_file.close();
  if (status.ok()) {
    status = faces;
  }
  const std::string header = mesh_header(vertices_, triangles_);
  for (const std::string& target : f.targets) {
    if (!status.ok()) {
      break;
    }
    status = detail::check_free_disk(target, bytes(), "the mesh PLY");
    if (!status.ok()) {
      break;
    }
    OutFile out;
    status = out.open(target);
    if (status.ok()) {
      out.write(header.data(), header.size());
      out.append_file(f.vertex_path);
      out.append_file(f.face_path);
      status = out.close();
    }
  }
  f.remove_scratch();
  return status;
}

Status write_mesh_ply(const std::string& path, const TriangleMesh& mesh) {
  MeshPlyWriter writer;
  FE_RETURN_IF_ERROR(writer.open({path}, path));
  for (const Vec3& v : mesh.vertices) {
    FE_RETURN_IF_ERROR(writer.vertex(v));
  }
  for (const auto& t : mesh.triangles) {
    FE_RETURN_IF_ERROR(writer.triangle(t));
  }
  return writer.finish();
}

}  // namespace fe::scanner
