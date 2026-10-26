#include "process_plugin/transport_stats.h"

#include <algorithm>

#include "internal/clock.h"

namespace fe::process_plugin {

void TransportCounters::new_link(std::int64_t now_ns) noexcept {
  const std::scoped_lock lock(mutex_);
  ping_open_ = false;
  rtt_samples_ = 0;
  ring_count_ = 0;
  ring_next_ = 0;
  sample_locked(now_ns);
}

std::uint64_t TransportCounters::ping_begin(std::int64_t now_ns) noexcept {
  const std::scoped_lock lock(mutex_);
  ping_sequence_ += 1;
  ping_sent_ns_ = now_ns;
  ping_open_ = true;
  return ping_sequence_;
}

void TransportCounters::ping_aborted(std::uint64_t sequence) noexcept {
  const std::scoped_lock lock(mutex_);
  if (ping_open_ && ping_sequence_ == sequence) {
    ping_open_ = false;
  }
}

void TransportCounters::pong(std::uint64_t call, std::int64_t now_ns) noexcept {
  const std::scoped_lock lock(mutex_);
  if (!ping_open_ || call != ping_sequence_ || now_ns < ping_sent_ns_) {
    return;
  }
  ping_open_ = false;
  rtt_[rtt_samples_ % kRttWindow] = now_ns - ping_sent_ns_;
  rtt_samples_ += 1;
}

void TransportCounters::sample(std::int64_t now_ns) noexcept {
  const std::scoped_lock lock(mutex_);
  const std::size_t last = (ring_next_ + kSamples - 1) % kSamples;
  if (ring_count_ == 0 || now_ns - ring_[last].at_ns >= kSampleSpacingNs) {
    sample_locked(now_ns);
  }
}

void TransportCounters::sample_locked(std::int64_t now_ns) noexcept {
  ring_[ring_next_] = Sample{now_ns, sent_bytes_.load(kRelaxed), received_bytes_.load(kRelaxed)};
  ring_next_ = (ring_next_ + 1) % kSamples;
  ring_count_ = std::min(ring_count_ + 1, kSamples);
}

TransportChannelMetrics TransportCounters::snapshot(std::int64_t now_ns) const noexcept {
  TransportChannelMetrics out;
  // Under the lock, so that a sample the heartbeat takes meanwhile is never newer than the
  // totals it is subtracted from.
  const std::scoped_lock lock(mutex_);
  out.bytes_sent = sent_bytes_.load(kRelaxed);
  out.bytes_received = received_bytes_.load(kRelaxed);
  out.frames_sent = sent_frames_.load(kRelaxed);
  out.frames_received = received_frames_.load(kRelaxed);
  out.serialize_ns = serialize_ns_.load(kRelaxed);
  out.deserialize_ns = deserialize_ns_.load(kRelaxed);

  if (rtt_samples_ > 0) {
    const std::size_t n =
        static_cast<std::size_t>(std::min<std::uint64_t>(rtt_samples_, kRttWindow));
    std::int64_t sum = 0;
    out.rtt.min_ns = rtt_[0];
    out.rtt.max_ns = rtt_[0];
    for (std::size_t i = 0; i < n; ++i) {
      sum += rtt_[i];
      out.rtt.min_ns = std::min(out.rtt.min_ns, rtt_[i]);
      out.rtt.max_ns = std::max(out.rtt.max_ns, rtt_[i]);
    }
    out.rtt.known = true;
    out.rtt.samples = rtt_samples_;
    out.rtt.last_ns = rtt_[(rtt_samples_ - 1) % kRttWindow];
    out.rtt.avg_ns = sum / static_cast<std::int64_t>(n);
  }
  if (ring_count_ > 0) {
    // The oldest sample no older than the window; when every sample is older (a heartbeat
    // slower than the window), the newest one.
    const Sample* base = nullptr;
    for (std::size_t i = 0; i < ring_count_; ++i) {
      const Sample& sample = ring_[(ring_next_ + kSamples - ring_count_ + i) % kSamples];
      base = &sample;
      if (now_ns - sample.at_ns <= kBandwidthWindowNs) {
        break;
      }
    }
    const std::int64_t span = now_ns - base->at_ns;
    if (span > 0) {
      const auto seconds = static_cast<double>(span) / 1e9;
      out.bandwidth_window_ns = span;
      out.send_bytes_per_s = static_cast<double>(out.bytes_sent - base->sent) / seconds;
      out.receive_bytes_per_s = static_cast<double>(out.bytes_received - base->received) / seconds;
    }
  }
  return out;
}

ScopedTransportTimer::ScopedTransportTimer(TransportCounters* counters, Kind kind) noexcept
    : counters_(counters),
      kind_(kind),
      start_ns_(counters != nullptr ? detail::monotonic_ns() : 0) {}

ScopedTransportTimer::~ScopedTransportTimer() {
  stop();
}

void ScopedTransportTimer::stop() noexcept {
  if (counters_ == nullptr || start_ns_ == 0) {
    return;
  }
  const std::int64_t elapsed = detail::monotonic_ns() - start_ns_;
  start_ns_ = 0;
  if (kind_ == Kind::Serialize) {
    counters_->add_serialize(elapsed);
  } else {
    counters_->add_deserialize(elapsed);
  }
}

void ScopedTransportTimer::restart() noexcept {
  if (counters_ != nullptr) {
    start_ns_ = detail::monotonic_ns();
  }
}

}  // namespace fe::process_plugin
