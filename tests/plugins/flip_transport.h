// A byte-stream transport that damages the stream on purpose (process plugin tests): once
// armed, it flips one bit of the next write of at least 1 KiB, which is the payload chunk of
// the frame sent next (handshake and header writes are smaller).
#pragma once

#include <atomic>
#include <cstddef>
#include <memory>
#include <string>
#include <utility>

#include "flowengine/status.h"

#include "platform/transport.h"

namespace fe_test {

class FlippingTransport final : public fe::platform::Transport {
 public:
  explicit FlippingTransport(std::unique_ptr<fe::platform::Transport> inner) noexcept
      : inner_(std::move(inner)) {}

  void arm() noexcept { armed_.store(true); }
  fe::platform::TransportKind kind() const noexcept override { return inner_->kind(); }
  fe::Status write_all(const void* data, std::size_t size) const override {
    if (size >= 1024 && armed_.exchange(false)) {
      std::string flipped(static_cast<const char*>(data), size);
      flipped[size / 2] = static_cast<char>(flipped[size / 2] ^ 0x01);
      return inner_->write_all(flipped.data(), size);
    }
    return inner_->write_all(data, size);
  }
  fe::Status read_exact(void* data, std::size_t size) const override {
    return inner_->read_exact(data, size);
  }
  void shutdown() noexcept override { inner_->shutdown(); }

 private:
  std::unique_ptr<fe::platform::Transport> inner_;
  mutable std::atomic<bool> armed_{false};
};

}  // namespace fe_test
