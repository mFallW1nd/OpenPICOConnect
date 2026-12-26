#include "openpico/media/audio/audio_ring_buffer.h"

#include <algorithm>
#include <cmath>
#include <cstring>

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#endif

namespace openpico::media::audio {

namespace {

#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
bool CpuHasAvx2() noexcept {
  static const bool kHasAvx2 = []() noexcept {
    __builtin_cpu_init();
    return __builtin_cpu_supports("avx2") != 0;
  }();
  return kHasAvx2;
}

__attribute__((target("avx2"))) void ConvertF32ToS16Avx2(const float* src, int16_t* dst,
                                                         size_t count, float gain) noexcept {
  const __m256 vneg1 = _mm256_set1_ps(-1.0F);
  const __m256 vpos1 = _mm256_set1_ps(1.0F);
  const __m256 vscale = _mm256_set1_ps(kFloatToS16Scale);
  const __m256 vgain = _mm256_set1_ps(gain);
  const bool unit_gain = (gain == 1.0F);

  size_t i = 0;
  for (; i + 16u <= count; i += 16u) {
    __m256 v0 = _mm256_loadu_ps(src + i);
    __m256 v1 = _mm256_loadu_ps(src + i + 8u);
    if (!unit_gain) {
      v0 = _mm256_mul_ps(v0, vgain);
      v1 = _mm256_mul_ps(v1, vgain);
    }
    const __m256 ord0 = _mm256_cmp_ps(v0, v0, _CMP_ORD_Q);
    const __m256 ord1 = _mm256_cmp_ps(v1, v1, _CMP_ORD_Q);
    v0 = _mm256_min_ps(_mm256_max_ps(v0, vneg1), vpos1);
    v1 = _mm256_min_ps(_mm256_max_ps(v1, vneg1), vpos1);
    v0 = _mm256_and_ps(v0, ord0);
    v1 = _mm256_and_ps(v1, ord1);
    const __m256i i0 = _mm256_cvttps_epi32(_mm256_mul_ps(v0, vscale));
    const __m256i i1 = _mm256_cvttps_epi32(_mm256_mul_ps(v1, vscale));
    const __m256i packed = _mm256_permute4x64_epi64(_mm256_packs_epi32(i0, i1), 0xD8);
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(dst + i), packed);
  }
  for (; i + 8u <= count; i += 8u) {
    __m256 v0 = _mm256_loadu_ps(src + i);
    if (!unit_gain) {
      v0 = _mm256_mul_ps(v0, vgain);
    }
    const __m256 ord0 = _mm256_cmp_ps(v0, v0, _CMP_ORD_Q);
    v0 = _mm256_and_ps(_mm256_min_ps(_mm256_max_ps(v0, vneg1), vpos1), ord0);
    const __m256i i0 = _mm256_cvttps_epi32(_mm256_mul_ps(v0, vscale));
    const __m128i lo = _mm256_castsi256_si128(i0);
    const __m128i hi = _mm256_extracti128_si256(i0, 1);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(dst + i), _mm_packs_epi32(lo, hi));
  }
  for (; i < count; ++i) {
    dst[i] = FloatToS16(src[i] * gain);
  }
}

__attribute__((target("avx2"))) void ConvertS16ToF32Avx2(const int16_t* src, float* dst,
                                                         size_t count, float gain) noexcept {
  const __m256 vneg1 = _mm256_set1_ps(-1.0F);
  const __m256 vpos1 = _mm256_set1_ps(1.0F);
  // kS16ToFloatScale = 2^-15 is an exact power of 2: folding with normal gain has 0 ULP error.
  const bool fold_scale = (std::abs(gain) >= 1e-30F);
  const __m256 v_s16 = _mm256_set1_ps(kS16ToFloatScale);
  const __m256 v_gain = _mm256_set1_ps(gain);
  const __m256 v_comb = _mm256_set1_ps(kS16ToFloatScale * gain);
  const bool need_clamp = (std::abs(gain) > 1.0F);

  size_t i = 0;
  for (; i + 16u <= count; i += 16u) {
    const __m256i raw = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(src + i));
    __m256 f0 = _mm256_cvtepi32_ps(_mm256_cvtepi16_epi32(_mm256_castsi256_si128(raw)));
    __m256 f1 = _mm256_cvtepi32_ps(_mm256_cvtepi16_epi32(_mm256_extracti128_si256(raw, 1)));
    if (fold_scale) {
      f0 = _mm256_mul_ps(f0, v_comb);
      f1 = _mm256_mul_ps(f1, v_comb);
    } else {
      f0 = _mm256_mul_ps(_mm256_mul_ps(f0, v_s16), v_gain);
      f1 = _mm256_mul_ps(_mm256_mul_ps(f1, v_s16), v_gain);
    }
    if (need_clamp) {
      f0 = _mm256_min_ps(_mm256_max_ps(f0, vneg1), vpos1);
      f1 = _mm256_min_ps(_mm256_max_ps(f1, vneg1), vpos1);
    }
    _mm256_storeu_ps(dst + i, f0);
    _mm256_storeu_ps(dst + i + 8u, f1);
  }
  for (; i + 8u <= count; i += 8u) {
    const __m128i raw8 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(src + i));
    __m256 f0 = _mm256_cvtepi32_ps(_mm256_cvtepi16_epi32(raw8));
    f0 = fold_scale ? _mm256_mul_ps(f0, v_comb) : _mm256_mul_ps(_mm256_mul_ps(f0, v_s16), v_gain);
    if (need_clamp) {
      f0 = _mm256_min_ps(_mm256_max_ps(f0, vneg1), vpos1);
    }
    _mm256_storeu_ps(dst + i, f0);
  }
  for (; i < count; ++i) {
    const float scaled = S16ToFloat(src[i]) * gain;
    dst[i] = std::isfinite(scaled) ? std::clamp(scaled, -1.0F, 1.0F) : 0.0F;
  }
}

__attribute__((target("avx2"))) void ApplyGainS16Avx2(int16_t* samples, size_t count,
                                                      float gain) noexcept {
  const __m256 vneg1 = _mm256_set1_ps(-1.0F);
  const __m256 vpos1 = _mm256_set1_ps(1.0F);
  const __m256 v_s16 = _mm256_set1_ps(kS16ToFloatScale);
  const __m256 v_gain = _mm256_set1_ps(gain);
  const __m256 v_comb = _mm256_set1_ps(kS16ToFloatScale * gain);
  const __m256 v_to_s16 = _mm256_set1_ps(kFloatToS16Scale);
  const bool fold_scale = (gain >= 1e-30F);
  const bool need_clamp = (gain > 1.0F);

  size_t i = 0;
  for (; i + 16u <= count; i += 16u) {
    const __m256i raw = _mm256_loadu_si256(reinterpret_cast<const __m256i*>(samples + i));
    __m256 f0 = _mm256_cvtepi32_ps(_mm256_cvtepi16_epi32(_mm256_castsi256_si128(raw)));
    __m256 f1 = _mm256_cvtepi32_ps(_mm256_cvtepi16_epi32(_mm256_extracti128_si256(raw, 1)));
    if (fold_scale) {
      f0 = _mm256_mul_ps(f0, v_comb);
      f1 = _mm256_mul_ps(f1, v_comb);
    } else {
      f0 = _mm256_mul_ps(_mm256_mul_ps(f0, v_s16), v_gain);
      f1 = _mm256_mul_ps(_mm256_mul_ps(f1, v_s16), v_gain);
    }
    if (need_clamp) {
      f0 = _mm256_min_ps(_mm256_max_ps(f0, vneg1), vpos1);
      f1 = _mm256_min_ps(_mm256_max_ps(f1, vneg1), vpos1);
    }
    const __m256i i0 = _mm256_cvttps_epi32(_mm256_mul_ps(f0, v_to_s16));
    const __m256i i1 = _mm256_cvttps_epi32(_mm256_mul_ps(f1, v_to_s16));
    const __m256i packed = _mm256_permute4x64_epi64(_mm256_packs_epi32(i0, i1), 0xD8);
    _mm256_storeu_si256(reinterpret_cast<__m256i*>(samples + i), packed);
  }
  for (; i + 8u <= count; i += 8u) {
    const __m128i raw8 = _mm_loadu_si128(reinterpret_cast<const __m128i*>(samples + i));
    __m256 f0 = _mm256_cvtepi32_ps(_mm256_cvtepi16_epi32(raw8));
    f0 = fold_scale ? _mm256_mul_ps(f0, v_comb) : _mm256_mul_ps(_mm256_mul_ps(f0, v_s16), v_gain);
    if (need_clamp) {
      f0 = _mm256_min_ps(_mm256_max_ps(f0, vneg1), vpos1);
    }
    const __m256i i0 = _mm256_cvttps_epi32(_mm256_mul_ps(f0, v_to_s16));
    const __m128i lo = _mm256_castsi256_si128(i0);
    const __m128i hi = _mm256_extracti128_si256(i0, 1);
    _mm_storeu_si128(reinterpret_cast<__m128i*>(samples + i), _mm_packs_epi32(lo, hi));
  }
  for (; i < count; ++i) {
    samples[i] = FloatToS16(S16ToFloat(samples[i]) * gain);
  }
}
#endif

}  // namespace

int16_t FloatToS16(float sample) noexcept {
  if (!(sample >= -1.0F && sample <= 1.0F)) {
    if (std::isnan(sample)) {
      return 0;
    }
    sample = sample > 1.0F ? 1.0F : -1.0F;
  }
  const auto scaled = static_cast<int64_t>(sample * kFloatToS16Scale);
  return static_cast<int16_t>(std::clamp<int64_t>(scaled, -32768, 32767));
}

float S16ToFloat(int16_t sample) noexcept {
  const float value = static_cast<float>(sample) * kS16ToFloatScale;
  return std::clamp(value, -1.0F, 1.0F);
}

namespace detail {

void ConvertF32ToS16Scalar(std::span<const float> src, std::span<int16_t> dst,
                           float gain) noexcept {
  const size_t count = std::min(src.size(), dst.size());
  if (!std::isfinite(gain) || gain == 0.0F) {
    if (count > 0) {
      std::memset(dst.data(), 0, count * sizeof(int16_t));
    }
    return;
  }
  for (size_t i = 0; i < count; ++i) {
    dst[i] = FloatToS16(src[i] * gain);
  }
}

void ConvertS16ToF32Scalar(std::span<const int16_t> src, std::span<float> dst,
                           float gain) noexcept {
  const size_t count = std::min(src.size(), dst.size());
  if (!std::isfinite(gain) || gain == 0.0F) {
    if (count > 0) {
      std::memset(dst.data(), 0, count * sizeof(float));
    }
    return;
  }
  for (size_t i = 0; i < count; ++i) {
    const float scaled = S16ToFloat(src[i]) * gain;
    dst[i] = std::isfinite(scaled) ? std::clamp(scaled, -1.0F, 1.0F) : 0.0F;
  }
}

void ApplyGainS16Scalar(std::span<int16_t> samples, float gain) noexcept {
  if (!std::isfinite(gain) || gain <= 0.0F) {
    if (!samples.empty()) {
      std::memset(samples.data(), 0, samples.size_bytes());
    }
    return;
  }
  if (gain == 1.0F) {
    return;
  }
  for (int16_t& s : samples) {
    const float scaled = S16ToFloat(s) * gain;
    s = FloatToS16(scaled);
  }
}

}  // namespace detail

void ConvertF32ToS16(std::span<const float> src, std::span<int16_t> dst, float gain) noexcept {
  const size_t count = std::min(src.size(), dst.size());
  if (count == 0) {
    return;
  }
  if (!std::isfinite(gain) || gain == 0.0F) {
    std::memset(dst.data(), 0, count * sizeof(int16_t));
    return;
  }
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
  if (count >= 8u && CpuHasAvx2()) {
    ConvertF32ToS16Avx2(src.data(), dst.data(), count, gain);
    return;
  }
#endif
  detail::ConvertF32ToS16Scalar(src.first(count), dst.first(count), gain);
}

void ConvertS16ToF32(std::span<const int16_t> src, std::span<float> dst, float gain) noexcept {
  const size_t count = std::min(src.size(), dst.size());
  if (count == 0) {
    return;
  }
  if (!std::isfinite(gain) || gain == 0.0F) {
    std::memset(dst.data(), 0, count * sizeof(float));
    return;
  }
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
  if (count >= 8u && CpuHasAvx2()) {
    ConvertS16ToF32Avx2(src.data(), dst.data(), count, gain);
    return;
  }
#endif
  detail::ConvertS16ToF32Scalar(src.first(count), dst.first(count), gain);
}

void ApplyGainS16(std::span<int16_t> samples, float gain) noexcept {
  if (samples.empty()) {
    return;
  }
  if (!std::isfinite(gain) || gain <= 0.0F) {
    std::memset(samples.data(), 0, samples.size_bytes());
    return;
  }
  if (gain == 1.0F) {
    return;
  }
#if defined(__x86_64__) && (defined(__GNUC__) || defined(__clang__))
  if (samples.size() >= 8u && CpuHasAvx2()) {
    ApplyGainS16Avx2(samples.data(), samples.size(), gain);
    return;
  }
#endif
  detail::ApplyGainS16Scalar(samples, gain);
}

size_t LockFreeSpscRingBuffer::NextPowerOfTwo(size_t n) noexcept {
  size_t p = 64u;
  while (p < n && p < (size_t{1} << (sizeof(size_t) * 8u - 1u))) {
    p <<= 1u;
  }
  return p;
}

LockFreeSpscRingBuffer::LockFreeSpscRingBuffer(size_t min_capacity_bytes)
    : capacity_(NextPowerOfTwo(min_capacity_bytes)),
      mask_(capacity_ - 1u),
      buffer_(std::make_unique<std::byte[]>(capacity_)) {}

size_t LockFreeSpscRingBuffer::ReadableBytes() const noexcept {
  // Load read_pos_ before write_pos_ so 3rd-thread observers never suffer w - r underflow.
  const size_t r = read_pos_.load(std::memory_order_acquire);
  const size_t w = write_pos_.load(std::memory_order_acquire);
  return (w >= r) ? std::min<size_t>(w - r, capacity_) : 0u;
}

size_t LockFreeSpscRingBuffer::WritableBytes() const noexcept {
  return capacity_ - ReadableBytes();
}

size_t LockFreeSpscRingBuffer::Write(std::span<const std::byte> data) noexcept {
  if (data.empty()) {
    return 0;
  }
  const size_t w = write_pos_.load(std::memory_order_relaxed);
  const size_t r = read_pos_.load(std::memory_order_acquire);
  const size_t used = (w >= r) ? std::min<size_t>(w - r, capacity_) : capacity_;
  const size_t available = capacity_ - used;
  const size_t to_write = std::min(data.size(), available);
  if (to_write == 0) {
    return 0;
  }

  const size_t offset = w & mask_;
  const size_t first = std::min(to_write, capacity_ - offset);
  std::memcpy(buffer_.get() + offset, data.data(), first);
  if (to_write > first) {
    std::memcpy(buffer_.get(), data.data() + first, to_write - first);
  }

  write_pos_.store(w + to_write, std::memory_order_release);
  return to_write;
}

size_t LockFreeSpscRingBuffer::Read(std::span<std::byte> out) noexcept {
  if (out.empty()) {
    return 0;
  }
  const size_t r = read_pos_.load(std::memory_order_relaxed);
  const size_t w = write_pos_.load(std::memory_order_acquire);
  if (w <= r) {
    return 0;
  }
  const size_t available = std::min<size_t>(w - r, capacity_);
  const size_t to_read = std::min(out.size(), available);
  if (to_read == 0) {
    return 0;
  }

  const size_t offset = r & mask_;
  const size_t first = std::min(to_read, capacity_ - offset);
  std::memcpy(out.data(), buffer_.get() + offset, first);
  if (to_read > first) {
    std::memcpy(out.data() + first, buffer_.get(), to_read - first);
  }

  read_pos_.store(r + to_read, std::memory_order_release);
  return to_read;
}

size_t LockFreeSpscRingBuffer::Discard(size_t max_bytes) noexcept {
  const size_t r = read_pos_.load(std::memory_order_relaxed);
  const size_t w = write_pos_.load(std::memory_order_acquire);
  if (w <= r) {
    return 0;
  }
  const size_t available = std::min<size_t>(w - r, capacity_);
  const size_t to_discard = std::min(max_bytes, available);
  if (to_discard > 0) {
    read_pos_.store(r + to_discard, std::memory_order_release);
  }
  return to_discard;
}

size_t LockFreeSpscRingBuffer::WriteSamples(std::span<const int16_t> samples) noexcept {
  if (samples.empty()) {
    return 0;
  }
  const size_t w = write_pos_.load(std::memory_order_relaxed);
  const size_t r = read_pos_.load(std::memory_order_acquire);
  const size_t used = (w >= r) ? std::min<size_t>(w - r, capacity_) : capacity_;
  const size_t avail_bytes = capacity_ - used;
  const size_t avail_samples = avail_bytes / sizeof(int16_t);
  const size_t count = std::min(samples.size(), avail_samples);
  if (count == 0) {
    return 0;
  }
  const auto byte_span = std::as_bytes(samples.first(count));
  const size_t written = Write(byte_span);
  return written / sizeof(int16_t);
}

size_t LockFreeSpscRingBuffer::ReadSamples(std::span<int16_t> out) noexcept {
  if (out.empty()) {
    return 0;
  }
  const size_t r = read_pos_.load(std::memory_order_relaxed);
  const size_t w = write_pos_.load(std::memory_order_acquire);
  if (w <= r) {
    return 0;
  }
  const size_t avail_samples = std::min<size_t>(w - r, capacity_) / sizeof(int16_t);
  const size_t count = std::min(out.size(), avail_samples);
  if (count == 0) {
    return 0;
  }
  const auto byte_span = std::as_writable_bytes(out.first(count));
  const size_t read = Read(byte_span);
  return read / sizeof(int16_t);
}

void LockFreeSpscRingBuffer::Reset() noexcept {
  // Store write_pos_ before read_pos_ so concurrent observers never pair r=0 with stale w_old.
  write_pos_.store(0, std::memory_order_release);
  read_pos_.store(0, std::memory_order_release);
}

AudioChunkRepacketizer::AudioChunkRepacketizer(size_t chunk_bytes, size_t ring_capacity_bytes)
    : chunk_bytes_(chunk_bytes >= sizeof(int16_t) ? (chunk_bytes & ~size_t{1}) : kChunkBytes10Ms),
      ring_(std::max(ring_capacity_bytes, chunk_bytes_ * 4u)),
      scratch_chunk_(chunk_bytes_ / sizeof(int16_t)),
      convert_scratch_(2048) {}

size_t AudioChunkRepacketizer::PushS16(std::span<const int16_t> samples) noexcept {
  const size_t written = ring_.WriteSamples(samples);
  if (written < samples.size()) {
    overflow_samples_.fetch_add(samples.size() - written, std::memory_order_relaxed);
  }
  return written;
}

size_t AudioChunkRepacketizer::PushS16Bytes(std::span<const std::byte> bytes) noexcept {
  const size_t aligned_bytes = bytes.size() & ~size_t{1};
  if (aligned_bytes == 0) {
    return 0;
  }
  const size_t avail_aligned = ring_.WritableBytes() & ~size_t{1};
  const size_t to_write = std::min(aligned_bytes, avail_aligned);
  const size_t written_bytes =
      (to_write > 0) ? ring_.Write(bytes.first(to_write)) : 0u;
  const size_t input_samples = aligned_bytes / sizeof(int16_t);
  const size_t written_samples = written_bytes / sizeof(int16_t);
  if (written_samples < input_samples) {
    overflow_samples_.fetch_add(input_samples - written_samples, std::memory_order_relaxed);
  }
  return written_samples;
}

size_t AudioChunkRepacketizer::PushF32(std::span<const float> samples, float gain) noexcept {
  size_t total_written = 0;
  size_t offset = 0;
  while (offset < samples.size()) {
    const size_t block = std::min(convert_scratch_.size(), samples.size() - offset);
    ConvertF32ToS16(samples.subspan(offset, block),
                    std::span<int16_t>(convert_scratch_.data(), block), gain);
    const size_t written =
        ring_.WriteSamples(std::span<const int16_t>(convert_scratch_.data(), block));
    total_written += written;
    if (written < block) {
      overflow_samples_.fetch_add(samples.size() - offset - written, std::memory_order_relaxed);
      break;
    }
    offset += block;
  }
  return total_written;
}

bool AudioChunkRepacketizer::PopChunk(std::span<int16_t> out_samples) noexcept {
  const size_t needed_samples = ChunkSamples();
  if (out_samples.size() < needed_samples || ring_.ReadableBytes() < chunk_bytes_) {
    return false;
  }
  const size_t read = ring_.ReadSamples(out_samples.first(needed_samples));
  return read == needed_samples;
}

size_t AudioChunkRepacketizer::DrainChunks(const ChunkCallback& cb) {
  size_t emitted = 0;
  while (PopChunk(scratch_chunk_)) {
    if (cb) {
      cb(std::span<const int16_t>(scratch_chunk_.data(), scratch_chunk_.size()));
    }
    ++emitted;
  }
  return emitted;
}

void AudioChunkRepacketizer::Reset() noexcept {
  ring_.Reset();
  overflow_samples_.store(0, std::memory_order_relaxed);
}

AudioRenderRepacketizer::AudioRenderRepacketizer(size_t chunk_bytes, size_t ring_capacity_bytes)
    : chunk_bytes_(chunk_bytes >= sizeof(int16_t) ? (chunk_bytes & ~size_t{1}) : kChunkBytes10Ms),
      ring_(std::max(ring_capacity_bytes, chunk_bytes_ * 8u)),
      scratch_chunk_(chunk_bytes_ / sizeof(int16_t), 0) {}

size_t AudioRenderRepacketizer::Pull(std::span<int16_t> out_samples,
                                     const PullChunkCallback& pull_chunk) {
  if (out_samples.empty()) {
    return 0;
  }

  size_t chunks_pulled = 0;
  size_t written_out = 0;

  // Serve arbitrary output quanta (even > ring capacity) via fixed 10 ms source pulls.
  while (written_out < out_samples.size()) {
    const size_t remaining_samples = out_samples.size() - written_out;
    const size_t remaining_bytes = remaining_samples * sizeof(int16_t);

    while (ring_.ReadableBytes() < remaining_bytes && ring_.WritableBytes() >= chunk_bytes_) {
      if (pull_chunk) {
        pull_chunk(std::span<int16_t>(scratch_chunk_.data(), scratch_chunk_.size()));
      } else {
        std::memset(scratch_chunk_.data(), 0, scratch_chunk_.size() * sizeof(int16_t));
      }
      (void)ring_.WriteSamples(scratch_chunk_);
      ++chunks_pulled;
    }

    const size_t got = ring_.ReadSamples(out_samples.subspan(written_out, remaining_samples));
    if (got == 0) {
      std::memset(out_samples.data() + written_out, 0, remaining_bytes);
      break;
    }
    written_out += got;
  }

  return chunks_pulled;
}

void AudioRenderRepacketizer::Reset() noexcept {
  ring_.Reset();
  std::fill(scratch_chunk_.begin(), scratch_chunk_.end(), 0);
}

}  // namespace openpico::media::audio
