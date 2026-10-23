// Payload copy accounting (FR-DATA-004, FR-DATA-023, FR-OBS-004).
#pragma once

#include <atomic>
#include <cstdint>

namespace fe {

// Why a payload was copied.
enum class CopyReason : std::uint8_t {
  // A write was requested on a shared buffer and the caller chose copy-on-write.
  CopyOnWrite = 0,
  // The caller asked for a copy explicitly (fe::copy_payload).
  Explicit = 1,
  // A payload spilled to disk by a SpillToDisk edge was restored into a new buffer.
  Spill = 2,
  // A payload crossed a process boundary by copy (process plugins, FR-IPC-002): written to
  // or read from the IPC channel of a plugin host process.
  Ipc = 3,
  // A payload was converted into another memory domain by an fe.transfer node
  // (FR-DATA-011, flowengine/memory_transfer.h).
  Transfer = 4,
};

struct CopyStatsSnapshot {
  std::uint64_t copies = 0;
  std::uint64_t bytes_copied = 0;
  std::uint64_t cow_copies = 0;
  std::uint64_t explicit_copies = 0;
  std::uint64_t spill_copies = 0;
  std::uint64_t ipc_copies = 0;
  // Memory domain conversions (CopyReason::Transfer) and their bytes, also counted in
  // `copies` and `bytes_copied`.
  std::uint64_t transfer_copies = 0;
  std::uint64_t transfer_bytes = 0;
};

// Thread-safe counter of payload copies. Every engine code path that copies payload bytes
// records into the CopyStats configured for the owning pool (RuntimeHooks::copy_stats),
// which defaults to global_copy_stats().
class CopyStats {
 public:
  CopyStats() = default;
  CopyStats(const CopyStats&) = delete;
  CopyStats& operator=(const CopyStats&) = delete;
  CopyStats(CopyStats&&) = delete;
  CopyStats& operator=(CopyStats&&) = delete;
  ~CopyStats() = default;

  void record(CopyReason reason, std::uint64_t bytes) noexcept;
  CopyStatsSnapshot snapshot() const noexcept;
  void reset() noexcept;

 private:
  std::atomic<std::uint64_t> copies_{0};
  std::atomic<std::uint64_t> bytes_copied_{0};
  std::atomic<std::uint64_t> cow_copies_{0};
  std::atomic<std::uint64_t> explicit_copies_{0};
  std::atomic<std::uint64_t> spill_copies_{0};
  std::atomic<std::uint64_t> ipc_copies_{0};
  std::atomic<std::uint64_t> transfer_copies_{0};
  std::atomic<std::uint64_t> transfer_bytes_{0};
};

// Process-wide default counter.
CopyStats& global_copy_stats() noexcept;

}  // namespace fe
