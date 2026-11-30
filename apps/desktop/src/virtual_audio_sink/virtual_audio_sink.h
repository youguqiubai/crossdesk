/*
 * Copyright (c) 2026 by DI JUNKUN, All Rights Reserved.
 */

#ifndef _VIRTUAL_AUDIO_SINK_H_
#define _VIRTUAL_AUDIO_SINK_H_

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

namespace crossdesk {

// Snapshot for the settings UI and for diagnostics. Copied by value, so the
// caller never holds a lock while rendering.
struct VirtualAudioSinkStatus {
  // A render endpoint that looks like one half of a virtual cable was found.
  bool available = false;
  bool running = false;
  // Friendly name of the endpoint in use; empty when none was found.
  std::string device_name;
  // True when the cable is also the system default playback device. Installing
  // a cable makes its installer choose it as default, and every system sound
  // then lands in the cable instead of the speakers. Callers should surface
  // this, because it looks like "the computer lost its sound".
  bool cable_is_default_output = false;
  uint32_t sample_rate = 0;
  uint16_t channels = 0;
  // Bytes handed to the cable, and bytes discarded because it fell behind.
  uint64_t written_bytes = 0;
  uint64_t dropped_bytes = 0;
};

// Writes the controller's microphone into a virtual audio cable, so the host's
// own applications see it as a microphone.
//
// The sink deliberately does not create an endpoint: it reuses a cable the
// user already installed (VB-CABLE and friends). Shipping an audio endpoint
// requires a kernel driver signed by Microsoft, which is a product decision
// rather than a code one. With no cable present the sink stays unavailable and
// callers keep their previous behaviour.
class VirtualAudioSink {
 public:
  virtual ~VirtualAudioSink() {}

  // Locates the cable. Does not start streaming.
  virtual int Init() = 0;
  virtual int Destroy() = 0;
  // Opens the endpoint and starts the feeder thread.
  virtual int Start() = 0;
  virtual int Stop() = 0;
  // Enqueues 48 kHz, stereo, signed 16-bit PCM. Never blocks on the device:
  // audio arrives from the network and must not stall the transport thread.
  virtual int Write(const unsigned char* data, size_t size) = 0;
  virtual VirtualAudioSinkStatus Status() const = 0;
};

// Bounded byte ring shared by the network thread and the feeder thread.
//
// Voice audio is worthless once it is late, so an overrun drops the oldest
// bytes instead of growing the queue: the listener hears a small gap rather
// than an ever-increasing delay.
class ByteRing {
 public:
  void Reset(size_t capacity) {
    std::lock_guard<std::mutex> lock(mutex_);
    buffer_.assign(capacity, 0);
    head_ = 0;
    tail_ = 0;
    size_ = 0;
  }

  // Returns the number of bytes accepted; anything that did not fit is counted
  // as dropped. `dropped` may be null.
  size_t Write(const uint8_t* src, size_t count, uint64_t* dropped) {
    if (src == nullptr || count == 0) return 0;
    std::lock_guard<std::mutex> lock(mutex_);
    if (buffer_.empty()) return 0;
    size_t dropped_here = 0;
    if (count >= buffer_.size()) {
      // One write larger than the ring: keep only its tail.
      dropped_here = count - buffer_.size();
      src += dropped_here;
      count = buffer_.size();
      head_ = 0;
      tail_ = 0;
      size_ = 0;
    }
    const size_t free_space = buffer_.size() - size_;
    if (count > free_space) {
      const size_t overflow = count - free_space;
      tail_ = (tail_ + overflow) % buffer_.size();
      size_ -= overflow;
      dropped_here += overflow;
    }
    for (size_t index = 0; index < count; ++index) {
      buffer_[(head_ + index) % buffer_.size()] = src[index];
    }
    head_ = (head_ + count) % buffer_.size();
    size_ += count;
    if (dropped != nullptr) *dropped += dropped_here;
    return count;
  }

  // Copies up to `count` bytes and returns how many were available.
  size_t Read(uint8_t* dst, size_t count) {
    std::lock_guard<std::mutex> lock(mutex_);
    const size_t taken = std::min(count, size_);
    for (size_t index = 0; index < taken; ++index) {
      dst[index] = buffer_[(tail_ + index) % buffer_.size()];
    }
    tail_ = (tail_ + taken) % buffer_.size();
    size_ -= taken;
    return taken;
  }

  size_t Size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return size_;
  }

  size_t Capacity() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return buffer_.size();
  }

 private:
  std::vector<uint8_t> buffer_;
  size_t head_ = 0;
  size_t tail_ = 0;
  size_t size_ = 0;
  mutable std::mutex mutex_;
};

}  // namespace crossdesk

#endif
