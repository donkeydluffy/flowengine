// fe_scan_viewer: a minimal macOS viewer of the live preview (design §4). It embeds the
// engine, runs the Main graph (main_graph.h) on frames pre-rendered by fe_scan_sim
// (scan.frame_replay), receives the "preview" output through RunOptions::on_output, and draws
// the voxels as Metal point sprites shaded by their normals. Deltas are queued by the output
// callback and applied on the render thread: one vertex buffer per block, replaced when the
// block changes.
//
//   fe_scan_viewer --dir DIR [--fps F] [--workers W] [--loops N] [--frames N]
//                  [--min-frames K] [--size WxH] [--quit-after SECONDS]
//   fe_scan_viewer --dir DIR --snapshot OUT.png --after-frames N [--size WxH] ...
//
// Window mode replays the frames (`loops` times) while the window shows the cloud growing;
// drag to orbit, scroll to zoom. Snapshot mode needs no window: it replays the first N frames,
// waits for the run to end, renders one frame offscreen and writes it as PNG.
#import <Cocoa/Cocoa.h>
#import <ImageIO/ImageIO.h>
#import <Metal/Metal.h>
#import <MetalKit/MetalKit.h>
#include <simd/simd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node_registry.h"
#include "flowengine/operation.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

#include "flowengine_scanner/main_graph.h"
#include "flowengine_scanner/nodes.h"
#include "flowengine_scanner/preview.h"

namespace {

struct Options {
  std::string dir;
  double fps = 120;
  long long workers = 2;
  long long loops = 1;
  long long frames = 0;
  long long min_frames = 1;
  int width = 1280;
  int height = 960;
  double quit_after_s = 0;
  std::string snapshot;
  long long after_frames = 0;
};

void usage() {
  std::fprintf(stderr,
               "usage: fe_scan_viewer --dir DIR [--fps F] [--workers W] [--loops N] [--frames N]\n"
               "                      [--min-frames K] [--size WxH] [--quit-after SECONDS]\n"
               "       fe_scan_viewer --dir DIR --snapshot OUT.png --after-frames N [...]\n");
}

bool parse_number(const char* text, double min, double max, double& out) {
  char* end = nullptr;
  const double v = std::strtod(text, &end);
  if (end == text || *end != '\0' || !(v >= min) || !(v <= max)) {
    return false;
  }
  out = v;
  return true;
}

bool parse_args(int argc, char** argv, Options& o) {
  for (int i = 1; i + 1 < argc; i += 2) {
    const std::string_view flag = argv[i];
    const char* value = argv[i + 1];
    double v = 0;
    bool ok = true;
    if (flag == "--dir") {
      o.dir = value;
    } else if (flag == "--snapshot") {
      o.snapshot = value;
    } else if (flag == "--size") {
      ok = std::sscanf(value, "%dx%d", &o.width, &o.height) == 2 && o.width >= 16 &&
           o.height >= 16 && o.width <= 8192 && o.height <= 8192;
    } else if ((ok = parse_number(value, 0, 1e9, v))) {
      if (flag == "--fps" && v > 0) {
        o.fps = v;
      } else if (flag == "--workers" && v <= 64) {
        o.workers = static_cast<long long>(v);
      } else if (flag == "--loops" && v >= 1) {
        o.loops = static_cast<long long>(v);
      } else if (flag == "--frames") {
        o.frames = static_cast<long long>(v);
      } else if (flag == "--min-frames" && v >= 1) {
        o.min_frames = static_cast<long long>(v);
      } else if (flag == "--quit-after") {
        o.quit_after_s = v;
      } else if (flag == "--after-frames" && v >= 1) {
        o.after_frames = static_cast<long long>(v);
      } else {
        ok = false;
      }
    }
    if (!ok) {
      std::fprintf(stderr, "fe_scan_viewer: bad option %s %s\n", argv[i], value);
      return false;
    }
  }
  if (argc % 2 == 0 || o.dir.empty()) {
    return false;
  }
  return o.snapshot.empty() || o.after_frames > 0;
}

// ---- Deltas from the engine to the render thread ----

// Filled by the output callback (an engine worker), drained by the render thread.
class DeltaQueue {
 public:
  void push(fe::scanner::PreviewDelta delta) {
    const std::scoped_lock lock(mutex_);
    pending_.push_back(std::move(delta));
  }
  std::deque<fe::scanner::PreviewDelta> take() {
    const std::scoped_lock lock(mutex_);
    std::deque<fe::scanner::PreviewDelta> out;
    out.swap(pending_);
    return out;
  }

 private:
  std::mutex mutex_;
  std::deque<fe::scanner::PreviewDelta> pending_;
};

// What the engine thread reports.
struct RunState {
  std::atomic<bool> finished{false};
  std::atomic<bool> failed{false};
  std::atomic<std::uint64_t> deltas{0};
  std::atomic<std::uint64_t> gaps{0};
  std::atomic<std::uint64_t> last_frame{0};
  std::mutex mutex;
  std::string message;
  // The producer's state at the end of the run (preview_fusion.export_snapshot).
  std::int64_t snapshot_voxels = -1;
  std::uint64_t snapshot_digest = 0;
  // The received deltas rebuild the producer's state exactly.
  bool exact = false;
};

// Runs the Main graph to the end on this thread.
void run_engine(const Options& o, DeltaQueue* queue, RunState* state) {
  const auto fail = [state](const fe::Status& status) {
    const std::scoped_lock lock(state->mutex);
    state->message = status.to_string();
    state->failed = true;
    state->finished = true;
  };
  fe::NodeRegistry registry;
  fe::Status status = fe::scanner::register_all(registry);
  if (!status.ok()) {
    return fail(status);
  }
  fe::scanner::MainGraphOptions options;
  options.source_config.set("directory", o.dir);
  options.source_config.set("fps", o.fps);
  options.source_config.set("loops", static_cast<std::int64_t>(o.snapshot.empty() ? o.loops : 1));
  options.source_config.set(
      "frames", static_cast<std::int64_t>(o.snapshot.empty() ? o.frames : o.after_frames));
  options.workers = o.workers;
  options.calibration_path = o.dir + "/calibration.bin";
  fe::Result<fe::GraphRevision> graph = fe::scanner::build_main_graph(registry, options);
  if (!graph.ok()) {
    return fail(graph.status());
  }
  fe::Result<std::unique_ptr<fe::Engine>> engine = fe::Engine::create();
  if (!engine.ok()) {
    return fail(engine.status());
  }
  fe::Result<std::unique_ptr<fe::GraphInstance>> instance = (*engine)->instantiate(*graph);
  if (!instance.ok()) {
    return fail(instance.status());
  }
  fe::scanner::PreviewMirror mirror;  // checks the delta numbering
  fe::RunOptions run;
  run.mode = fe::RunMode::FiniteBatch;
  run.on_output = [queue, state, &mirror](std::string_view output, const fe::PacketRef& packet) {
    if (output != fe::scanner::kPreviewOutput || packet->payload_count() != 1) {
      return;
    }
    const auto* data = reinterpret_cast<const std::uint8_t*>(packet->payload(0).data());
    fe::Result<fe::scanner::PreviewDelta> delta =
        fe::scanner::decode_preview_delta(data, packet->payload(0).length());
    if (!delta.ok()) {
      return;
    }
    if (!mirror.apply(*delta).ok()) {
      ++state->gaps;
    }
    ++state->deltas;
    state->last_frame = delta->frame;
    queue->push(std::move(delta).value());
  };
  fe::Result<fe::RunResult> result = (*instance)->run_finite_batch(std::move(run));
  if (!result.ok()) {
    return fail(result.status());
  }
  if (!result->status.ok()) {
    return fail(result->status);
  }
  fe::OperationRequest request;
  request.node = std::string(fe::scanner::kMainPreviewFusionNode);
  request.operation = std::string(fe::scanner::kExportSnapshotOperation);
  request.caller = "fe_scan_viewer";
  fe::Result<fe::OperationRecord> snapshot = (*instance)->invoke_operation(request);
  {
    const std::scoped_lock lock(state->mutex);
    if (snapshot.ok() && snapshot->state == fe::OperationState::Succeeded) {
      const auto* voxels = snapshot->result.get<std::int64_t>("voxels");
      const auto* digest = snapshot->result.get<std::int64_t>("digest");
      state->snapshot_voxels = voxels != nullptr ? *voxels : -1;
      state->snapshot_digest = digest != nullptr ? static_cast<std::uint64_t>(*digest) : 0;
    }
    state->exact = mirror.digest() == state->snapshot_digest &&
                   static_cast<std::int64_t>(mirror.voxel_count()) == state->snapshot_voxels;
    state->message = state->exact ? "the received deltas rebuild the producer's state exactly"
                                  : "the received deltas DIFFER from the producer's state";
  }
  state->finished = true;
}

// ---- Rendering ----

constexpr const char* kShaders = R"(
#include <metal_stdlib>
using namespace metal;

struct Vertex {
  packed_float3 position;
  packed_float3 normal;
};

struct Uniforms {
  float4x4 view_projection;
  float3 eye;
  float point_scale;
};

struct Fragment {
  float4 position [[position]];
  float point_size [[point_size]];
  float3 normal;
  float3 to_eye;
};

vertex Fragment point_vertex(const device Vertex* vertices [[buffer(0)]],
                             constant Uniforms& u [[buffer(1)]], uint id [[vertex_id]]) {
  Fragment f;
  const float3 p = float3(vertices[id].position);
  f.position = u.view_projection * float4(p, 1.0);
  f.point_size = clamp(u.point_scale / max(f.position.w, 1e-3), 1.0, 64.0);
  f.normal = float3(vertices[id].normal);
  f.to_eye = u.eye - p;
  return f;
}

fragment float4 point_fragment(Fragment f [[stage_in]], float2 pc [[point_coord]]) {
  const float2 d = pc * 2.0 - 1.0;
  if (dot(d, d) > 1.0) {
    discard_fragment();
  }
  const float len = length(f.normal);
  if (len < 0.5) {
    return float4(0.55, 0.55, 0.58, 1.0);  // no normal yet
  }
  const float3 n = f.normal / len;
  const float diffuse = abs(dot(n, normalize(f.to_eye)));
  const float3 tint = n * 0.5 + 0.5;
  return float4(tint * (0.25 + 0.75 * diffuse), 1.0);
}
)";

struct Uniforms {
  simd_float4x4 view_projection;
  simd_float3 eye;
  float point_scale;
};

struct GpuVertex {
  float position[3];
  float normal[3];
};

simd_float4x4 look_at(simd_float3 eye, simd_float3 target, simd_float3 up) {
  const simd_float3 z = simd_normalize(eye - target);  // camera looks along -z
  const simd_float3 x = simd_normalize(simd_cross(up, z));
  const simd_float3 y = simd_cross(z, x);
  return simd_matrix(simd_make_float4(x.x, y.x, z.x, 0), simd_make_float4(x.y, y.y, z.y, 0),
                     simd_make_float4(x.z, y.z, z.z, 0),
                     simd_make_float4(-simd_dot(x, eye), -simd_dot(y, eye), -simd_dot(z, eye), 1));
}

simd_float4x4 perspective(float fov_y, float aspect, float near_z, float far_z) {
  const float f = 1.0F / std::tan(fov_y / 2);
  const float range = far_z / (near_z - far_z);
  return simd_matrix(simd_make_float4(f / aspect, 0, 0, 0), simd_make_float4(0, f, 0, 0),
                     simd_make_float4(0, 0, range, -1),
                     simd_make_float4(0, 0, range * near_z, 0));
}

}  // namespace

// Owns the GPU state: the pipeline and one vertex buffer per block.
@interface PreviewRenderer : NSObject <MTKViewDelegate>
@property(nonatomic, readonly) id<MTLDevice> device;
@property(nonatomic) float yaw;
@property(nonatomic) float pitch;
@property(nonatomic) float zoom;
- (instancetype)initWithDevice:(id<MTLDevice>)device
                         queue:(DeltaQueue*)queue
                     minFrames:(long long)minFrames;
- (void)applyPendingDeltas;
- (void)encodeTo:(id<MTLCommandBuffer>)commands
            pass:(MTLRenderPassDescriptor*)pass
           width:(float)width
          height:(float)height;
- (std::size_t)voxelCount;
- (std::size_t)blockCount;
@end

@implementation PreviewRenderer {
  DeltaQueue* _queue;
  long long _minFrames;
  id<MTLCommandQueue> _commandQueue;
  id<MTLRenderPipelineState> _pipeline;
  id<MTLDepthStencilState> _depth;
  struct BlockBuffer {
    id<MTLBuffer> buffer;
    NSUInteger count;
  };
  std::unordered_map<std::uint64_t, BlockBuffer> _blocks;
  std::size_t _voxels;
  double _voxelMm;
  simd_float3 _lo;
  simd_float3 _hi;
  bool _hasBounds;
}

- (instancetype)initWithDevice:(id<MTLDevice>)device
                         queue:(DeltaQueue*)queue
                     minFrames:(long long)minFrames {
  if ((self = [super init]) == nil) {
    return nil;
  }
  _device = device;
  _queue = queue;
  _minFrames = minFrames;
  _voxels = 0;
  _voxelMm = fe::scanner::kMinPreviewVoxelMm;
  _hasBounds = false;
  _zoom = 1.0F;
  _commandQueue = [device newCommandQueue];
  NSError* error = nil;
  id<MTLLibrary> library = [device newLibraryWithSource:@(kShaders) options:nil error:&error];
  if (library == nil) {
    std::fprintf(stderr, "fe_scan_viewer: shader error: %s\n",
                 error.localizedDescription.UTF8String);
    return nil;
  }
  MTLRenderPipelineDescriptor* pd = [[MTLRenderPipelineDescriptor alloc] init];
  pd.vertexFunction = [library newFunctionWithName:@"point_vertex"];
  pd.fragmentFunction = [library newFunctionWithName:@"point_fragment"];
  pd.colorAttachments[0].pixelFormat = MTLPixelFormatBGRA8Unorm;
  pd.depthAttachmentPixelFormat = MTLPixelFormatDepth32Float;
  _pipeline = [device newRenderPipelineStateWithDescriptor:pd error:&error];
  if (_pipeline == nil) {
    std::fprintf(stderr, "fe_scan_viewer: pipeline error: %s\n",
                 error.localizedDescription.UTF8String);
    return nil;
  }
  MTLDepthStencilDescriptor* dd = [[MTLDepthStencilDescriptor alloc] init];
  dd.depthCompareFunction = MTLCompareFunctionLess;
  dd.depthWriteEnabled = YES;
  _depth = [device newDepthStencilStateWithDescriptor:dd];
  return self;
}

- (id<MTLCommandQueue>)commandQueue {
  return _commandQueue;
}

- (std::size_t)voxelCount {
  return _voxels;
}

- (std::size_t)blockCount {
  return _blocks.size();
}

// Render thread: replaces the vertex buffer of every block the queued deltas carry.
- (void)applyPendingDeltas {
  std::vector<GpuVertex> vertices;
  for (const fe::scanner::PreviewDelta& delta : _queue->take()) {
    if (delta.reset) {
      _blocks.clear();
      _voxels = 0;
      _hasBounds = false;
    }
    _voxelMm = delta.voxel_mm;
    for (const fe::scanner::PreviewBlock& block : delta.blocks) {
      const std::uint64_t key = fe::scanner::preview_block_key(block.coord);
      vertices.clear();
      for (const fe::scanner::PreviewVoxel& v : block.voxels) {
        if (v.frames < _minFrames) {
          continue;
        }
        GpuVertex g{};
        std::copy(v.position.begin(), v.position.end(), g.position);
        std::copy(v.normal.begin(), v.normal.end(), g.normal);
        vertices.push_back(g);
        const simd_float3 p = simd_make_float3(v.position[0], v.position[1], v.position[2]);
        _lo = _hasBounds ? simd_min(_lo, p) : p;
        _hi = _hasBounds ? simd_max(_hi, p) : p;
        _hasBounds = true;
      }
      const auto found = _blocks.find(key);
      if (found != _blocks.end()) {
        _voxels -= found->second.count;
        _blocks.erase(found);
      }
      if (vertices.empty()) {
        continue;
      }
      id<MTLBuffer> buffer = [_device newBufferWithBytes:vertices.data()
                                                  length:vertices.size() * sizeof(GpuVertex)
                                                 options:MTLResourceStorageModeShared];
      _blocks[key] = BlockBuffer{buffer, vertices.size()};
      _voxels += vertices.size();
    }
  }
}

- (void)encodeTo:(id<MTLCommandBuffer>)commands
            pass:(MTLRenderPassDescriptor*)pass
           width:(float)width
          height:(float)height {
  pass.colorAttachments[0].clearColor = MTLClearColorMake(0.08, 0.09, 0.11, 1.0);
  pass.colorAttachments[0].loadAction = MTLLoadActionClear;
  pass.depthAttachment.clearDepth = 1.0;
  pass.depthAttachment.loadAction = MTLLoadActionClear;
  pass.depthAttachment.storeAction = MTLStoreActionDontCare;
  id<MTLRenderCommandEncoder> encoder = [commands renderCommandEncoderWithDescriptor:pass];
  if (_hasBounds && !_blocks.empty()) {
    // World frame = the first posed frame's left camera (x right, y down, z forward): orbit
    // around the cloud's centre, starting from that camera's side.
    const simd_float3 centre = (_lo + _hi) * 0.5F;
    const float radius = std::max(simd_length(_hi - _lo) * 0.5F, 1.0F);
    const float distance = radius * 2.2F / std::max(_zoom, 0.05F);
    const simd_float3 direction =
        simd_make_float3(std::sin(_yaw) * std::cos(_pitch), -std::sin(_pitch),
                         -std::cos(_yaw) * std::cos(_pitch));
    const simd_float3 eye = centre + direction * distance;
    const float fov = 45.0F * static_cast<float>(M_PI) / 180.0F;
    Uniforms u{};
    u.view_projection =
        simd_mul(perspective(fov, width / height, std::max(distance - radius * 2, 0.1F),
                             distance + radius * 2),
                 look_at(eye, centre, simd_make_float3(0, -1, 0)));
    u.eye = eye;
    // Sprite diameter: 1.5 voxels in pixels at the sprite's depth.
    u.point_scale = static_cast<float>(_voxelMm) * 1.5F * height / (2.0F * std::tan(fov / 2));
    [encoder setRenderPipelineState:_pipeline];
    [encoder setDepthStencilState:_depth];
    [encoder setVertexBytes:&u length:sizeof u atIndex:1];
    for (const auto& [key, block] : _blocks) {
      [encoder setVertexBuffer:block.buffer offset:0 atIndex:0];
      [encoder drawPrimitives:MTLPrimitiveTypePoint vertexStart:0 vertexCount:block.count];
    }
  }
  [encoder endEncoding];
}

- (void)mtkView:(MTKView*)view drawableSizeWillChange:(CGSize)size {
}

- (void)drawInMTKView:(MTKView*)view {
  [self applyPendingDeltas];
  MTLRenderPassDescriptor* pass = view.currentRenderPassDescriptor;
  id<CAMetalDrawable> drawable = view.currentDrawable;
  if (pass == nil || drawable == nil) {
    return;
  }
  id<MTLCommandBuffer> commands = [_commandQueue commandBuffer];
  [self encodeTo:commands
            pass:pass
           width:static_cast<float>(view.drawableSize.width)
          height:static_cast<float>(view.drawableSize.height)];
  [commands presentDrawable:drawable];
  [commands commit];
}
@end

// Orbit with the mouse, zoom with the wheel.
@interface PreviewView : MTKView
@property(nonatomic, weak) PreviewRenderer* renderer;
@end

@implementation PreviewView
- (BOOL)acceptsFirstResponder {
  return YES;
}
- (void)mouseDragged:(NSEvent*)event {
  self.renderer.yaw += static_cast<float>(event.deltaX) * 0.01F;
  self.renderer.pitch = std::clamp(self.renderer.pitch + static_cast<float>(event.deltaY) * 0.01F,
                                   -1.5F, 1.5F);
}
- (void)scrollWheel:(NSEvent*)event {
  self.renderer.zoom =
      std::clamp(self.renderer.zoom * std::exp(static_cast<float>(event.scrollingDeltaY) * 0.01F),
                 0.05F, 50.0F);
}
@end

namespace {

// Renders one frame offscreen and writes it as PNG.
bool write_snapshot(PreviewRenderer* renderer, const Options& o) {
  id<MTLDevice> device = renderer.device;
  MTLTextureDescriptor* cd =
      [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                         width:static_cast<NSUInteger>(o.width)
                                                        height:static_cast<NSUInteger>(o.height)
                                                     mipmapped:NO];
  cd.usage = MTLTextureUsageRenderTarget;
  cd.storageMode = MTLStorageModeManaged;
  id<MTLTexture> color = [device newTextureWithDescriptor:cd];
  MTLTextureDescriptor* dd =
      [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatDepth32Float
                                                         width:static_cast<NSUInteger>(o.width)
                                                        height:static_cast<NSUInteger>(o.height)
                                                     mipmapped:NO];
  dd.usage = MTLTextureUsageRenderTarget;
  dd.storageMode = MTLStorageModePrivate;
  id<MTLTexture> depth = [device newTextureWithDescriptor:dd];
  MTLRenderPassDescriptor* pass = [MTLRenderPassDescriptor renderPassDescriptor];
  pass.colorAttachments[0].texture = color;
  pass.colorAttachments[0].storeAction = MTLStoreActionStore;
  pass.depthAttachment.texture = depth;
  [renderer applyPendingDeltas];
  id<MTLCommandBuffer> commands = [[renderer commandQueue] commandBuffer];
  [renderer encodeTo:commands
                pass:pass
               width:static_cast<float>(o.width)
              height:static_cast<float>(o.height)];
  id<MTLBlitCommandEncoder> blit = [commands blitCommandEncoder];
  [blit synchronizeResource:color];
  [blit endEncoding];
  [commands commit];
  [commands waitUntilCompleted];
  const std::size_t row = static_cast<std::size_t>(o.width) * 4;
  std::vector<std::uint8_t> pixels(row * static_cast<std::size_t>(o.height));
  [color getBytes:pixels.data()
      bytesPerRow:row
       fromRegion:MTLRegionMake2D(0, 0, static_cast<NSUInteger>(o.width),
                                  static_cast<NSUInteger>(o.height))
      mipmapLevel:0];
  CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
  CGContextRef context = CGBitmapContextCreate(
      pixels.data(), static_cast<std::size_t>(o.width), static_cast<std::size_t>(o.height), 8,
      row, space, kCGImageAlphaPremultipliedFirst | kCGBitmapByteOrder32Little);
  CGImageRef image = CGBitmapContextCreateImage(context);
  NSURL* url = [NSURL fileURLWithPath:@(o.snapshot.c_str())];
  CGImageDestinationRef destination =
      CGImageDestinationCreateWithURL((__bridge CFURLRef)url, CFSTR("public.png"), 1, nullptr);
  bool ok = destination != nullptr;
  if (ok) {
    CGImageDestinationAddImage(destination, image, nullptr);
    ok = CGImageDestinationFinalize(destination);
    CFRelease(destination);
  }
  CGImageRelease(image);
  CGContextRelease(context);
  CGColorSpaceRelease(space);
  return ok;
}

// Ends the process at once (the detached engine thread may still be running).
[[noreturn]] void quit() {
  std::fflush(stdout);
  std::_Exit(0);
}

void report(RunState& state, PreviewRenderer* renderer) {
  const std::scoped_lock lock(state.mutex);
  std::printf("deltas %llu (gaps %llu), newest frame %llu; drawing %zu voxels in %zu blocks; %s\n",
              static_cast<unsigned long long>(state.deltas.load()),
              static_cast<unsigned long long>(state.gaps.load()),
              static_cast<unsigned long long>(state.last_frame.load()), [renderer voxelCount],
              [renderer blockCount], state.message.c_str());
}

}  // namespace

int main(int argc, char** argv) {
  @autoreleasepool {
    Options o;
    if (!parse_args(argc, argv, o)) {
      usage();
      return 2;
    }
    id<MTLDevice> device = MTLCreateSystemDefaultDevice();
    if (device == nil) {
      std::fprintf(stderr, "fe_scan_viewer: no Metal device\n");
      return 1;
    }
    DeltaQueue queue;
    RunState state;
    PreviewRenderer* renderer = [[PreviewRenderer alloc] initWithDevice:device
                                                                  queue:&queue
                                                              minFrames:o.min_frames];
    if (renderer == nil) {
      return 1;
    }
    std::thread engine([&o, &queue, &state] { run_engine(o, &queue, &state); });

    if (!o.snapshot.empty()) {
      engine.join();
      if (state.failed) {
        std::fprintf(stderr, "fe_scan_viewer: %s\n", state.message.c_str());
        return 1;
      }
      const bool written = write_snapshot(renderer, o);
      report(state, renderer);
      if (!written) {
        std::fprintf(stderr, "fe_scan_viewer: cannot write %s\n", o.snapshot.c_str());
        return 1;
      }
      std::printf("wrote %s (%dx%d)\n", o.snapshot.c_str(), o.width, o.height);
      // Fails when deltas were lost or the drawn state is not the producer's.
      return state.gaps == 0 && state.exact ? 0 : 1;
    }

    NSApplication* app = [NSApplication sharedApplication];
    [app setActivationPolicy:NSApplicationActivationPolicyRegular];
    const NSRect frame = NSMakeRect(0, 0, o.width / 2.0, o.height / 2.0);
    NSWindow* window =
        [[NSWindow alloc] initWithContentRect:frame
                                    styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
                                              NSWindowStyleMaskResizable |
                                              NSWindowStyleMaskMiniaturizable
                                      backing:NSBackingStoreBuffered
                                        defer:NO];
    window.title = @"FlowEngine scan preview";
    PreviewView* view = [[PreviewView alloc] initWithFrame:frame device:device];
    view.colorPixelFormat = MTLPixelFormatBGRA8Unorm;
    view.depthStencilPixelFormat = MTLPixelFormatDepth32Float;
    view.preferredFramesPerSecond = 60;
    view.delegate = renderer;
    view.renderer = renderer;
    window.contentView = view;
    [window center];
    [window makeKeyAndOrderFront:nil];
    [app activateIgnoringOtherApps:YES];
    // Status line once a second; quit after --quit-after seconds (0: run until closed).
    const auto started = std::chrono::steady_clock::now();
    __block bool reported_end = false;
    RunState* status = &state;
    const double quit_after_s = o.quit_after_s;
    [NSTimer scheduledTimerWithTimeInterval:1.0
                                    repeats:YES
                                      block:^(NSTimer* /*timer*/) {
                                        if (!reported_end) {
                                          report(*status, renderer);
                                          reported_end = status->finished.load();
                                        }
                                        const double elapsed =
                                            std::chrono::duration<double>(
                                                std::chrono::steady_clock::now() - started)
                                                .count();
                                        if (quit_after_s > 0 && elapsed >= quit_after_s) {
                                          quit();
                                        }
                                      }];
    [[NSNotificationCenter defaultCenter] addObserverForName:NSWindowWillCloseNotification
                                                      object:window
                                                       queue:nil
                                                  usingBlock:^(NSNotification* /*note*/) {
                                                    quit();
                                                  }];
    // quit() ends the process without unwinding: the engine thread may still be replaying.
    engine.detach();
    [app run];
  }
  return 0;
}
