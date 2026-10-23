#include "flowengine/copy_stats.h"

#include <atomic>
#include <cstdint>

namespace fe {

void CopyStats::record(CopyReason reason, std::uint64_t bytes) noexcept {
  copies_.fetch_add(1, std::memory_order_relaxed);
  bytes_copied_.fetch_add(bytes, std::memory_order_relaxed);
  switch (reason) {
    case CopyReason::CopyOnWrite:
      cow_copies_.fetch_add(1, std::memory_order_relaxed);
      break;
    case CopyReason::Explicit:
      explicit_copies_.fetch_add(1, std::memory_order_relaxed);
      break;
    case CopyReason::Spill:
      spill_copies_.fetch_add(1, std::memory_order_relaxed);
      break;
    case CopyReason::Ipc:
      ipc_copies_.fetch_add(1, std::memory_order_relaxed);
      break;
    case CopyReason::Transfer:
      transfer_copies_.fetch_add(1, std::memory_order_relaxed);
      transfer_bytes_.fetch_add(bytes, std::memory_order_relaxed);
      break;
  }
}

CopyStatsSnapshot CopyStats::snapshot() const noexcept {
  CopyStatsSnapshot snap;
  snap.copies = copies_.load(std::memory_order_relaxed);
  snap.bytes_copied = bytes_copied_.load(std::memory_order_relaxed);
  snap.cow_copies = cow_copies_.load(std::memory_order_relaxed);
  snap.explicit_copies = explicit_copies_.load(std::memory_order_relaxed);
  snap.spill_copies = spill_copies_.load(std::memory_order_relaxed);
  snap.ipc_copies = ipc_copies_.load(std::memory_order_relaxed);
  snap.transfer_copies = transfer_copies_.load(std::memory_order_relaxed);
  snap.transfer_bytes = transfer_bytes_.load(std::memory_order_relaxed);
  return snap;
}

void CopyStats::reset() noexcept {
  copies_.store(0, std::memory_order_relaxed);
  bytes_copied_.store(0, std::memory_order_relaxed);
  cow_copies_.store(0, std::memory_order_relaxed);
  explicit_copies_.store(0, std::memory_order_relaxed);
  spill_copies_.store(0, std::memory_order_relaxed);
  ipc_copies_.store(0, std::memory_order_relaxed);
  transfer_copies_.store(0, std::memory_order_relaxed);
  transfer_bytes_.store(0, std::memory_order_relaxed);
}

CopyStats& global_copy_stats() noexcept {
  static CopyStats instance;
  return instance;
}

}  // namespace fe
