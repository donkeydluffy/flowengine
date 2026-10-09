// Source positions (FR-MAIN-003): how a source resumes, the position it reports and the
// position recorded where a barrier passed it (the checkpointable Source Offset / Frame
// Range). Used by nodes (flowengine/node.h), checkpoints (flowengine/engine.h) and
// Finalize freeze points (flowengine/artifact.h).
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

namespace fe {

// Whether a source can resume from a recorded position (FR-MAIN-003).
enum class SourceRecovery : std::uint8_t {
  // The source cannot reposition (e.g. a live camera): a restored or retried run continues
  // from wherever the device is, so data between the recorded position and the restart is
  // lost, and data may be duplicated downstream. Reported positions are informational.
  NotRecoverable = 0,
  // The source can seek to a reported SourcePosition::offset (records or bytes consumed).
  Offset = 1,
  // The source can re-read a reported frame range [range_begin, range_end).
  FrameRange = 2,
};

std::string_view source_recovery_name(SourceRecovery recovery) noexcept;

// Position of a source in its dataset, reported with ProcessContext::report_position().
// The engine records the latest report per source for progress, run results and barriers
// (where it becomes the checkpointable Source Offset / Frame Range).
struct SourcePosition {
  // Offset sources: the position to resume from (records or bytes consumed so far).
  std::uint64_t offset = 0;
  // FrameRange sources: frames emitted so far, [range_begin, range_end).
  std::uint64_t range_begin = 0;
  std::uint64_t range_end = 0;
  // Size of the dataset in the unit of `offset` (or frames), 0 when unknown. Used for
  // progress: offset (or range_end - range_begin) / total.
  std::uint64_t total = 0;
};

// Position of a source when a barrier was inserted after its output (the checkpointable
// Source Offset / Frame Range, FR-MAIN-003), stored with checkpoints (FR-STATE-003).
struct SourceCheckpoint {
  std::string node;
  SourceRecovery recovery = SourceRecovery::NotRecoverable;
  bool has_position = false;
  SourcePosition position;
};

}  // namespace fe
