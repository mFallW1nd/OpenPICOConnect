#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <vector>

namespace openpico::media::audio {

// Verified wire & PipeWire PCM constants (WP-6 §2.3, §3.1, §4.2, §5.2).
inline constexpr uint32_t kDefaultSampleRateHz = 48000;
inline constexpr uint32_t kDefaultChannels = 2;
inline constexpr uint32_t kDefaultSampleDepthBits = 16;
inline constexpr size_t kBytesPerSampleS16 = sizeof(int16_t);
inline constexpr size_t kBytesPerFrameStereoS16 = kDefaultChannels * kBytesPerSampleS16;
inline constexpr uint32_t kChunkFrames10Ms = 480;   // 10.00 ms @ 48 kHz
inline constexpr size_t kChunkSamples10Ms = kChunkFrames10Ms * kDefaultChannels;
inline constexpr size_t kChunkBytes10Ms = kChunkSamples10Ms * kBytesPerSampleS16;  // 1,920 B

// Exact Int16 <-> Float32 scaling constants verified in ps_engine::audio_process (WP-6 §4.5).
inline constexpr float kS16ToFloatScale = 1.0F / 32768.0F;  // 0x38000000 (2^-15)
inline constexpr float kFloatToS16Scale = 32767.0F;         // 0x46fffe00

// NaN-safe conversion matching ps_engine::audio_process without float-cast-overflow UB.
[[nodiscard]] int16_t FloatToS16(float sample) noexcept;
[[nodiscard]] float S16ToFloat(int16_t sample) noexcept;

void ConvertF32ToS16(std::span<const float> src, std::span<int16_t> dst,
                     float gain = 1.0F) noexcept;
void ConvertS16ToF32(std::span<const int16_t> src, std::span<float> dst,
                     float gain = 1.0F) noexcept;
void ApplyGainS16(std::span<int16_t> samples, float gain) noexcept;

namespace detail {
// Exact scalar reference implementations exposed for AVX2 bit-exact parity unit tests.
void ConvertF32ToS16Scalar(std::span<const float> src, std::span<int16_t> dst,
                           float gain = 1.0F) noexcept;
void ConvertS16ToF32Scalar(std::span<const int16_t> src, std::span<float> dst,
                           float gain = 1.0F) noexcept;
void ApplyGainS16Scalar(std::span<int16_t> samples, float gain) noexcept;
}  // namespace detail

// Strictly lock-free, wait-free Single-Producer Single-Consumer (SPSC) byte ring buffer.
// Zero mutexes and zero heap allocations on Read/Write paths (safe for RT PipeWire threads).
class LockFreeSpscRingBuffer {
 public:
  // Rounds capacity up to the next power of two (minimum 64 bytes).
  explicit LockFreeSpscRingBuffer(size_t min_capacity_bytes);

  LockFreeSpscRingBuffer(const LockFreeSpscRingBuffer&) = delete;
  LockFreeSpscRingBuffer& operator=(const LockFreeSpscRingBuffer&) = delete;
  LockFreeSpscRingBuffer(LockFreeSpscRingBuffer&&) = delete;
  LockFreeSpscRingBuffer& operator=(LockFreeSpscRingBuffer&&) = delete;
  ~LockFreeSpscRingBuffer() = default;

  [[nodiscard]] size_t Capacity() const noexcept { return capacity_; }
  [[nodiscard]] size_t ReadableBytes() const noexcept;
  [[nodiscard]] size_t WritableBytes() const noexcept;
  [[nodiscard]] bool Empty() const noexcept { return ReadableBytes() == 0; }

  // Producer thread only: returns actual bytes written (<= data.size()).
  [[nodiscard]] size_t Write(std::span<const std::byte> data) noexcept;
  // Consumer thread only: returns actual bytes read (<= out.size()).
  [[nodiscard]] size_t Read(std::span<std::byte> out) noexcept;
  // Consumer thread only: discards up to max_bytes, returning actual bytes discarded.
  [[nodiscard]] size_t Discard(size_t max_bytes) noexcept;

  // Convenience typed S16LE helpers (preserve whole-sample boundaries).
  [[nodiscard]] size_t WriteSamples(std::span<const int16_t> samples) noexcept;
  [[nodiscard]] size_t ReadSamples(std::span<int16_t> out) noexcept;

  // Control-plane reset (call only when producer and consumer are quiescent).
  void Reset() noexcept;

 private:
  static size_t NextPowerOfTwo(size_t n) noexcept;

  size_t capacity_ = 0;
  size_t mask_ = 0;
  std::unique_ptr<std::byte[]> buffer_;

  alignas(64) std::atomic<size_t> write_pos_{0};
  alignas(64) std::atomic<size_t> read_pos_{0};
};

// Lock-free repacketizer bridging arbitrary PipeWire graph quanta (e.g., 256/512/1024 frames)
// to exact fixed-size wire PCM chunks (1,920 bytes = 480 stereo S16LE frames = 10.00 ms).
class AudioChunkRepacketizer {
 public:
  using ChunkCallback = std::function<void(std::span<const int16_t> chunk_samples)>;

  explicit AudioChunkRepacketizer(size_t chunk_bytes = kChunkBytes10Ms,
                                  size_t ring_capacity_bytes = 65536);

  // Producer side: accepts interleaved S16LE (typed or byte span) or F32LE audio.
  // PushS16Bytes avoids unaligned casts and rounds down to whole sample boundaries.
  [[nodiscard]] size_t PushS16(std::span<const int16_t> samples) noexcept;
  [[nodiscard]] size_t PushS16Bytes(std::span<const std::byte> bytes) noexcept;
  [[nodiscard]] size_t PushF32(std::span<const float> samples, float gain = 1.0F) noexcept;

  // Consumer side: pops one complete chunk into out (must be chunk_bytes / 2 samples).
  [[nodiscard]] bool PopChunk(std::span<int16_t> out_samples) noexcept;

  // Consumer side: drains all complete chunks and invokes cb for each without heap allocations.
  size_t DrainChunks(const ChunkCallback& cb);

  [[nodiscard]] size_t ChunkBytes() const noexcept { return chunk_bytes_; }
  [[nodiscard]] size_t ChunkSamples() const noexcept { return chunk_bytes_ / sizeof(int16_t); }
  [[nodiscard]] size_t QueuedBytes() const noexcept { return ring_.ReadableBytes(); }
  [[nodiscard]] size_t OverflowSampleCount() const noexcept {
    return overflow_samples_.load(std::memory_order_relaxed);
  }

  void Reset() noexcept;

 private:
  size_t chunk_bytes_ = kChunkBytes10Ms;
  LockFreeSpscRingBuffer ring_;
  std::vector<int16_t> scratch_chunk_;
  std::vector<int16_t> convert_scratch_;
  std::atomic<size_t> overflow_samples_{0};
};

// Lock-free render repacketizer bridging exact 10 ms (480-frame / 960-sample / 1,920 B) source
// pulls to arbitrary PipeWire render quanta (e.g., 256, 480, 512, 1024, 2048 frames) with zero
// heap allocations on the RT audio thread.
class AudioRenderRepacketizer {
 public:
  using PullChunkCallback = std::function<void(std::span<int16_t> out_chunk_samples)>;

  explicit AudioRenderRepacketizer(size_t chunk_bytes = kChunkBytes10Ms,
                                   size_t ring_capacity_bytes = 65536);

  // Pulls exact ChunkSamples()-sized chunks from pull_chunk until out_samples can be satisfied.
  // Returns number of 10 ms chunks pulled from pull_chunk during this call.
  size_t Pull(std::span<int16_t> out_samples, const PullChunkCallback& pull_chunk);

  [[nodiscard]] size_t ChunkBytes() const noexcept { return chunk_bytes_; }
  [[nodiscard]] size_t ChunkSamples() const noexcept { return chunk_bytes_ / sizeof(int16_t); }
  [[nodiscard]] size_t BufferedBytes() const noexcept { return ring_.ReadableBytes(); }

  void Reset() noexcept;

 private:
  size_t chunk_bytes_ = kChunkBytes10Ms;
  LockFreeSpscRingBuffer ring_;
  std::vector<int16_t> scratch_chunk_;
};

}  // namespace openpico::media::audio
