// Shared helpers for FlowEngine unit tests.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/allocator.h"
#include "flowengine/buffer.h"
#include "flowengine/copy_stats.h"
#include "flowengine/cpu.h"
#include "flowengine/engine.h"
#include "flowengine/log.h"

#include "doctest/doctest.h"

namespace fe_test {

// Pool with a single size class, recording copies into `stats`.
inline fe::BufferPool make_pool(std::size_t block_size, std::uint32_t max_blocks,
                                fe::CopyStats* stats = nullptr, fe::Allocator* allocator = nullptr,
                                fe::LogSink* log_sink = nullptr) {
  fe::BufferPoolOptions options;
  options.name = "test_pool";
  options.size_classes.push_back({block_size, max_blocks, 0});
  options.hooks.copy_stats = stats;
  options.hooks.allocator = allocator;
  options.hooks.log_sink = log_sink;
  fe::Result<fe::BufferPool> pool = fe::BufferPool::create(std::move(options));
  REQUIRE(pool.ok());
  return std::move(pool).value();
}

// Publishes a buffer of `size` bytes where byte i == i % 251.
inline fe::BufferHandle make_filled(const fe::BufferPool& pool, std::size_t size) {
  fe::Result<fe::WritableLease> lease = pool.acquire(size);
  REQUIRE(lease.ok());
  std::byte* data = lease->data();
  for (std::size_t i = 0; i < size; ++i) {
    data[i] = static_cast<std::byte>(i % 251);
  }
  return std::move(lease).value().publish();
}

// Allocator that counts calls and can be told to fail.
class CountingAllocator final : public fe::Allocator {
 public:
  void* allocate(std::size_t size, std::size_t alignment) noexcept override {
    if (fail_.load()) {
      return nullptr;
    }
    allocations_.fetch_add(1);
    return fe::default_allocator().allocate(size, alignment);
  }
  void deallocate(void* ptr, std::size_t size, std::size_t alignment) noexcept override {
    deallocations_.fetch_add(1);
    fe::default_allocator().deallocate(ptr, size, alignment);
  }

  void set_fail(bool fail) { fail_.store(fail); }
  int allocations() const { return allocations_.load(); }
  int deallocations() const { return deallocations_.load(); }

 private:
  std::atomic<bool> fail_{false};
  std::atomic<int> allocations_{0};
  std::atomic<int> deallocations_{0};
};

// Log sink that keeps messages for inspection.
class CapturingLogSink final : public fe::LogSink {
 public:
  void write(const fe::LogRecord& record) noexcept override {
    const std::scoped_lock lock(mutex_);
    messages_.emplace_back(record.message);
  }
  std::vector<std::string> messages() const {
    const std::scoped_lock lock(mutex_);
    return messages_;
  }

 private:
  mutable std::mutex mutex_;
  std::vector<std::string> messages_;
};

// An execution domain from its A-era fields (placement selector and QoS left default).
inline fe::ExecutionDomainOptions domain_spec(std::string name, std::uint32_t workers,
                                              bool low_latency, std::uint32_t max_inflight,
                                              fe::PlacementMode placement) {
  fe::ExecutionDomainOptions options;
  options.name = std::move(name);
  options.workers = workers;
  options.low_latency = low_latency;
  options.max_inflight_per_node = max_inflight;
  options.placement = placement;
  return options;
}

}  // namespace fe_test
