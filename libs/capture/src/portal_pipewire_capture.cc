#include "openpico/capture/capture_backend.h"

#include <fcntl.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <limits>
#include <memory>
#include <mutex>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <nlohmann/json.hpp>

#include "openpico/base/log.h"
#include "openpico/base/time_util.h"
#include "openpico/capture/wayland_display_probe.h"
#include "openpico/common/enums.h"

#if !defined(OPENPICO_FORCE_NO_AVX2) && defined(__x86_64__) && \
    (defined(__GNUC__) || defined(__clang__))
#include <immintrin.h>
#define OPENPICO_HAS_X86_AVX2_DISPATCH 1
#else
#define OPENPICO_HAS_X86_AVX2_DISPATCH 0
#endif

#if defined(OPENPICO_HAS_GIO) && defined(OPENPICO_HAS_PIPEWIRE)
#include <gio/gio.h>
#include <gio/gunixfdlist.h>
#include <sys/mman.h>

#if defined(__clang__)
#define OPENPICO_PW_DIAG_PUSH                                                  \
  _Pragma("clang diagnostic push")                                             \
      _Pragma("clang diagnostic ignored \"-Wpedantic\"")                       \
      _Pragma("clang diagnostic ignored \"-Wconversion\"")                     \
      _Pragma("clang diagnostic ignored \"-Wsign-conversion\"")                \
      _Pragma("clang diagnostic ignored \"-Wshadow\"")                         \
      _Pragma("clang diagnostic ignored \"-Wmissing-field-initializers\"")     \
      _Pragma("clang diagnostic ignored \"-Wgnu-statement-expression\"")       \
      _Pragma("clang diagnostic ignored \"-Wc99-extensions\"")                 \
      _Pragma("clang diagnostic ignored \"-Wzero-length-array\"")              \
      _Pragma("clang diagnostic ignored \"-Wnested-anon-types\"")
#define OPENPICO_PW_DIAG_POP _Pragma("clang diagnostic pop")
#else
#define OPENPICO_PW_DIAG_PUSH                                                  \
  _Pragma("GCC diagnostic push")                                               \
      _Pragma("GCC diagnostic ignored \"-Wpedantic\"")                         \
      _Pragma("GCC diagnostic ignored \"-Wconversion\"")                       \
      _Pragma("GCC diagnostic ignored \"-Wsign-conversion\"")                  \
      _Pragma("GCC diagnostic ignored \"-Wshadow\"")                           \
      _Pragma("GCC diagnostic ignored \"-Wmissing-field-initializers\"")
#define OPENPICO_PW_DIAG_POP _Pragma("GCC diagnostic pop")
#endif

OPENPICO_PW_DIAG_PUSH
#include <pipewire/pipewire.h>
#include <spa/buffer/meta.h>
#include <spa/param/buffers.h>
#include <spa/param/video/format-utils.h>
OPENPICO_PW_DIAG_POP
#endif

namespace openpico::capture {
namespace {

constexpr uint32_t kMaxSupportedDim = 16384u;
constexpr uint32_t kPortalSourceMonitor = 1u;
constexpr uint32_t kPortalSourceVirtual = 4u;
constexpr uint32_t kPortalCursorHidden = 1u;
constexpr uint32_t kPortalCursorEmbedded = 2u;
constexpr uint32_t kPortalCursorMetadata = 4u;
constexpr uint32_t kPortalPersistRevoked = 2u;
constexpr uint32_t kPortalFastTimeoutMs = 5000u;
constexpr uint32_t kPortalInteractiveTimeoutMs = 60000u;
constexpr const char* kPortalDesktopAppId = "openpico-connect";

std::string UnescapeSystemdUnitName(std::string_view escaped) {
  std::string out;
  out.reserve(escaped.size());
  auto hex_nibble = [](char c) -> int {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
  };
  for (size_t i = 0; i < escaped.size(); ++i) {
    if (escaped[i] == '\\' && i + 3u < escaped.size() && escaped[i + 1u] == 'x') {
      const int hi = hex_nibble(escaped[i + 2u]);
      const int lo = hex_nibble(escaped[i + 3u]);
      if (hi >= 0 && lo >= 0) {
        out.push_back(static_cast<char>((hi << 4) | lo));
        i += 3u;
        continue;
      }
    }
    out.push_back(escaped[i]);
  }
  return out;
}

std::mutex& TokenFileMutex() {
  static std::mutex m;
  return m;
}

std::atomic<uint64_t> g_atomic_write_seq{1};

std::string GenerateRandomHex64() {
  uint64_t val = 0;
  if (::getrandom(&val, sizeof(val), 0) != static_cast<ssize_t>(sizeof(val))) {
    std::random_device rd;
    val = (static_cast<uint64_t>(rd()) << 32u) ^ static_cast<uint64_t>(rd());
  }
  char buf[17] = {};
  std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(val));
  return std::string(buf);
}

bool EnsurePrivateDir0700(const std::filesystem::path& dir, uid_t expected_uid) {
  if (dir.empty()) return false;
  if (::mkdir(dir.c_str(), 0700) != 0 && errno != EEXIST) {
    return false;
  }
  struct stat st{};
  if (::lstat(dir.c_str(), &st) != 0) return false;
  if (!S_ISDIR(st.st_mode) || st.st_uid != expected_uid) return false;
  if ((st.st_mode & 0077) != 0) {
    if (::chmod(dir.c_str(), 0700) != 0) return false;
    if (::lstat(dir.c_str(), &st) != 0) return false;
    if (!S_ISDIR(st.st_mode) || st.st_uid != expected_uid || (st.st_mode & 0077) != 0) {
      return false;
    }
  }
  return true;
}

bool ReadJsonFileNoFollow(const std::filesystem::path& path, nlohmann::json* out,
                          bool* out_rejected_non_regular = nullptr) {
  if (out_rejected_non_regular != nullptr) *out_rejected_non_regular = false;
  if (path.empty() || out == nullptr) return false;
  const int fd = ::open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) {
    if (errno == ELOOP && out_rejected_non_regular != nullptr) {
      *out_rejected_non_regular = true;
    }
    return false;
  }
  struct stat st{};
  if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
      st.st_size > 1024 * 1024) {
    ::close(fd);
    if (out_rejected_non_regular != nullptr) *out_rejected_non_regular = true;
    return false;
  }
  std::string text;
  text.reserve(static_cast<size_t>(st.st_size));
  char buf[4096];
  while (true) {
    const ssize_t n = ::read(fd, buf, sizeof(buf));
    if (n > 0) {
      if (text.size() + static_cast<size_t>(n) > 1024u * 1024u) {
        ::close(fd);
        return false;
      }
      text.append(buf, static_cast<size_t>(n));
    } else if (n == 0) {
      break;
    } else if (errno != EINTR) {
      ::close(fd);
      return false;
    }
  }
  ::close(fd);
  try {
    auto parsed = nlohmann::json::parse(text);
    if (!parsed.is_object()) return false;
    *out = std::move(parsed);
    return true;
  } catch (...) {
    return false;
  }
}

bool WriteJsonAtomically(const std::filesystem::path& path, const nlohmann::json& j) {
  if (path.empty()) return false;
  // Never overwrite a pre-existing symlink, directory, or special file.
  struct stat dst_st{};
  if (::lstat(path.c_str(), &dst_st) == 0 && !S_ISREG(dst_st.st_mode)) {
    return false;
  }
  std::error_code ec;
  if (path.has_parent_path()) {
    std::filesystem::create_directories(path.parent_path(), ec);
    if (ec) return false;
  }
  const std::string text = j.dump(2, ' ', false, nlohmann::json::error_handler_t::replace) + "\n";

  int fd = -1;
  std::filesystem::path tmp_path;
  for (int attempt = 0; attempt < 16; ++attempt) {
    const uint64_t seq = g_atomic_write_seq.fetch_add(1u, std::memory_order_relaxed);
    tmp_path = path.string() + ".tmp." + std::to_string(static_cast<int64_t>(::getpid())) + "." +
               std::to_string(seq) + "." + GenerateRandomHex64();
    fd = ::open(tmp_path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (fd >= 0) break;
    if (errno != EEXIST) return false;
  }
  if (fd < 0) return false;

  size_t written = 0;
  while (written < text.size()) {
    const ssize_t n = ::write(fd, text.data() + written, text.size() - written);
    if (n < 0) {
      if (errno == EINTR) continue;
      ::close(fd);
      (void)::unlink(tmp_path.c_str());
      return false;
    }
    written += static_cast<size_t>(n);
  }
  const int sync_rc = ::fsync(fd);
  const int close_rc = ::close(fd);
  if (sync_rc != 0 || close_rc != 0) {
    (void)::unlink(tmp_path.c_str());
    return false;
  }
  if (::lstat(path.c_str(), &dst_st) == 0 && !S_ISREG(dst_st.st_mode)) {
    (void)::unlink(tmp_path.c_str());
    return false;
  }
  if (::rename(tmp_path.c_str(), path.c_str()) != 0) {
    (void)::unlink(tmp_path.c_str());
    return false;
  }
  return true;
}

bool HasAvx2Runtime() noexcept {
#if OPENPICO_HAS_X86_AVX2_DISPATCH
  static const bool kSupported = []() noexcept {
    __builtin_cpu_init();
    return __builtin_cpu_supports("avx2") != 0;
  }();
  return kSupported;
#else
  return false;
#endif
}

// Exact rounded 10-bit [0..1023] -> 8-bit [0..255] lookup table: round(v * 255 / 1023).
constexpr std::array<uint8_t, 1024> kLut10To8 = []() noexcept {
  std::array<uint8_t, 1024> lut{};
  for (uint32_t i = 0; i < 1024u; ++i) {
    lut[i] = static_cast<uint8_t>((i * 255u + 511u) / 1023u);
  }
  return lut;
}();

const std::array<uint8_t, 1024>& GetHdr10PqToSdrLut() noexcept {
  static const std::array<uint8_t, 1024> kLut = []() noexcept {
    constexpr double kM1 = 2610.0 / 16384.0;
    constexpr double kM2 = (2523.0 / 4096.0) * 128.0;
    constexpr double kC1 = 3424.0 / 4096.0;
    constexpr double kC2 = (2413.0 / 4096.0) * 32.0;
    constexpr double kC3 = (2392.0 / 4096.0) * 32.0;
    constexpr double kSdrRefWhiteNits = 203.0;
    constexpr double kMaxPeakNits = 10000.0;
    constexpr double kLMax = kMaxPeakNits / kSdrRefWhiteNits;

    std::array<uint8_t, 1024> lut{};
    lut[0] = 0u;
    for (uint32_t i = 1u; i < 1024u; ++i) {
      const double v = static_cast<double>(i) / 1023.0;
      const double p = std::pow(v, 1.0 / kM2);
      const double num = std::max(p - kC1, 0.0);
      const double den = std::max(kC2 - kC3 * p, 1e-12);
      const double linear_nits = kMaxPeakNits * std::pow(num / den, 1.0 / kM1);
      const double l = linear_nits / kSdrRefWhiteNits;
      const double sdr_lin =
          std::clamp((l * (1.0 + l / (kLMax * kLMax))) / (1.0 + l), 0.0, 1.0);
      const double srgb = (sdr_lin <= 0.0031308)
                              ? (12.92 * sdr_lin)
                              : (1.055 * std::pow(sdr_lin, 1.0 / 2.4) - 0.055);
      lut[i] = static_cast<uint8_t>(std::clamp(std::lround(srgb * 255.0), 0L, 255L));
    }
    return lut;
  }();
  return kLut;
}

template <bool kIsBgrOrder, bool kForceOpaque>
inline void Unpack10BitPixelRaw(const uint8_t* src_px, uint32_t* out_b10, uint32_t* out_g10,
                                uint32_t* out_r10, uint8_t* out_a8) noexcept {
  uint32_t word = 0u;
  std::memcpy(&word, src_px, sizeof(word));
  if constexpr (kIsBgrOrder) {
    // [31:30] A/x | [29:20] B | [19:10] G | [9:0] R
    *out_r10 = word & 0x3FFu;
    *out_g10 = (word >> 10u) & 0x3FFu;
    *out_b10 = (word >> 20u) & 0x3FFu;
  } else {
    // [31:30] A/x | [29:20] R | [19:10] G | [9:0] B
    *out_b10 = word & 0x3FFu;
    *out_g10 = (word >> 10u) & 0x3FFu;
    *out_r10 = (word >> 20u) & 0x3FFu;
  }
  if constexpr (kForceOpaque) {
    *out_a8 = 0xFFu;
  } else {
    *out_a8 = static_cast<uint8_t>(((word >> 30u) & 0x3u) * 85u);
  }
}

template <bool kIsBgrOrder, bool kForceOpaque>
void ConvertRow10BitWithLut(const uint8_t* s_row, uint8_t* d_row, size_t pixels,
                            const std::array<uint8_t, 1024>& lut) noexcept {
  for (size_t x = 0; x < pixels; ++x) {
    uint32_t b10 = 0u;
    uint32_t g10 = 0u;
    uint32_t r10 = 0u;
    uint8_t a8 = 0xFFu;
    Unpack10BitPixelRaw<kIsBgrOrder, kForceOpaque>(s_row + x * 4u, &b10, &g10, &r10, &a8);
    const size_t off = x * 4u;
    d_row[off + 0u] = lut[b10];
    d_row[off + 1u] = lut[g10];
    d_row[off + 2u] = lut[r10];
    d_row[off + 3u] = a8;
  }
}

void NormalizeRowScalar(const uint8_t* s_row, uint8_t* d_row, size_t pixels,
                        PixelFormat32 src_format) noexcept {
  switch (src_format) {
    case PixelFormat32::kBgra:
      std::memcpy(d_row, s_row, pixels * 4u);
      return;
    case PixelFormat32::kBgrx:
      for (size_t x = 0; x < pixels; ++x) {
        const size_t off = x * 4u;
        d_row[off + 0u] = s_row[off + 0u];
        d_row[off + 1u] = s_row[off + 1u];
        d_row[off + 2u] = s_row[off + 2u];
        d_row[off + 3u] = 0xFFu;
      }
      return;
    case PixelFormat32::kRgba:
      for (size_t x = 0; x < pixels; ++x) {
        const size_t off = x * 4u;
        d_row[off + 0u] = s_row[off + 2u];
        d_row[off + 1u] = s_row[off + 1u];
        d_row[off + 2u] = s_row[off + 0u];
        d_row[off + 3u] = s_row[off + 3u];
      }
      return;
    case PixelFormat32::kRgbx:
      for (size_t x = 0; x < pixels; ++x) {
        const size_t off = x * 4u;
        d_row[off + 0u] = s_row[off + 2u];
        d_row[off + 1u] = s_row[off + 1u];
        d_row[off + 2u] = s_row[off + 0u];
        d_row[off + 3u] = 0xFFu;
      }
      return;
    case PixelFormat32::kAbgr210Le:
      ConvertRow10BitWithLut<true, false>(s_row, d_row, pixels, kLut10To8);
      return;
    case PixelFormat32::kXbgr210Le:
      ConvertRow10BitWithLut<true, true>(s_row, d_row, pixels, kLut10To8);
      return;
    case PixelFormat32::kArgb210Le:
      ConvertRow10BitWithLut<false, false>(s_row, d_row, pixels, kLut10To8);
      return;
    case PixelFormat32::kXrgb210Le:
      ConvertRow10BitWithLut<false, true>(s_row, d_row, pixels, kLut10To8);
      return;
  }
}

#if OPENPICO_HAS_X86_AVX2_DISPATCH

__attribute__((target("avx2"))) void NormalizeRowBgrxAvx2(const uint8_t* src, uint8_t* dst,
                                                          size_t pixels) noexcept {
  const __m256i alpha = _mm256_set1_epi32(static_cast<int>(0xFF000000u));
  size_t i = 0;
  // For large contiguous frames (>= 16 MiB, e.g. 4K), bypass write-allocate RFO via aligned
  // non-temporal stores so DRAM traffic drops from 3x (read src + RFO dst + write dst) to 2x.
  if (pixels >= 4000000u && (reinterpret_cast<uintptr_t>(dst) & 3u) == 0u) {
    while (i < pixels && (reinterpret_cast<uintptr_t>(dst + i * 4u) & 31u) != 0u) {
      const size_t off = i * 4u;
      dst[off + 0u] = src[off + 0u];
      dst[off + 1u] = src[off + 1u];
      dst[off + 2u] = src[off + 2u];
      dst[off + 3u] = 0xFFu;
      ++i;
    }
    for (; i + 32u <= pixels; i += 32u) {
      const uint8_t* sp = src + i * 4u;
      uint8_t* dp = dst + i * 4u;
      const __m256i v0 =
          _mm256_or_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(sp + 0u)), alpha);
      const __m256i v1 =
          _mm256_or_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(sp + 32u)), alpha);
      const __m256i v2 =
          _mm256_or_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(sp + 64u)), alpha);
      const __m256i v3 =
          _mm256_or_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(sp + 96u)), alpha);
      _mm256_stream_si256(reinterpret_cast<__m256i*>(dp + 0u), v0);
      _mm256_stream_si256(reinterpret_cast<__m256i*>(dp + 32u), v1);
      _mm256_stream_si256(reinterpret_cast<__m256i*>(dp + 64u), v2);
      _mm256_stream_si256(reinterpret_cast<__m256i*>(dp + 96u), v3);
    }
    _mm_sfence();
  } else {
    for (; i + 32u <= pixels; i += 32u) {
      const uint8_t* sp = src + i * 4u;
      uint8_t* dp = dst + i * 4u;
      const __m256i v0 =
          _mm256_or_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(sp + 0u)), alpha);
      const __m256i v1 =
          _mm256_or_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(sp + 32u)), alpha);
      const __m256i v2 =
          _mm256_or_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(sp + 64u)), alpha);
      const __m256i v3 =
          _mm256_or_si256(_mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(sp + 96u)), alpha);
      _mm256_storeu_si256(reinterpret_cast<__m256i_u*>(dp + 0u), v0);
      _mm256_storeu_si256(reinterpret_cast<__m256i_u*>(dp + 32u), v1);
      _mm256_storeu_si256(reinterpret_cast<__m256i_u*>(dp + 64u), v2);
      _mm256_storeu_si256(reinterpret_cast<__m256i_u*>(dp + 96u), v3);
    }
  }
  for (; i + 8u <= pixels; i += 8u) {
    const __m256i v = _mm256_or_si256(
        _mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(src + i * 4u)), alpha);
    _mm256_storeu_si256(reinterpret_cast<__m256i_u*>(dst + i * 4u), v);
  }
  if (i < pixels) {
    NormalizeRowScalar(src + i * 4u, dst + i * 4u, pixels - i, PixelFormat32::kBgrx);
  }
}

template <bool kForceOpaque>
__attribute__((target("avx2"))) void NormalizeRowRgbaAvx2(const uint8_t* src, uint8_t* dst,
                                                          size_t pixels) noexcept {
  const __m256i shuf = _mm256_setr_epi8(2, 1, 0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15, 2, 1,
                                        0, 3, 6, 5, 4, 7, 10, 9, 8, 11, 14, 13, 12, 15);
  const __m256i alpha = _mm256_set1_epi32(static_cast<int>(0xFF000000u));

  size_t i = 0;
  if (pixels >= 4000000u && (reinterpret_cast<uintptr_t>(dst) & 3u) == 0u) {
    while (i < pixels && (reinterpret_cast<uintptr_t>(dst + i * 4u) & 31u) != 0u) {
      NormalizeRowScalar(src + i * 4u, dst + i * 4u, 1u,
                         kForceOpaque ? PixelFormat32::kRgbx : PixelFormat32::kRgba);
      ++i;
    }
    for (; i + 32u <= pixels; i += 32u) {
      const uint8_t* sp = src + i * 4u;
      uint8_t* dp = dst + i * 4u;
      __m256i v0 =
          _mm256_shuffle_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(sp + 0u)),
                              shuf);
      __m256i v1 =
          _mm256_shuffle_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(sp + 32u)),
                              shuf);
      __m256i v2 =
          _mm256_shuffle_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(sp + 64u)),
                              shuf);
      __m256i v3 =
          _mm256_shuffle_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(sp + 96u)),
                              shuf);
      if constexpr (kForceOpaque) {
        v0 = _mm256_or_si256(v0, alpha);
        v1 = _mm256_or_si256(v1, alpha);
        v2 = _mm256_or_si256(v2, alpha);
        v3 = _mm256_or_si256(v3, alpha);
      }
      _mm256_stream_si256(reinterpret_cast<__m256i*>(dp + 0u), v0);
      _mm256_stream_si256(reinterpret_cast<__m256i*>(dp + 32u), v1);
      _mm256_stream_si256(reinterpret_cast<__m256i*>(dp + 64u), v2);
      _mm256_stream_si256(reinterpret_cast<__m256i*>(dp + 96u), v3);
    }
    _mm_sfence();
  } else {
    for (; i + 32u <= pixels; i += 32u) {
      const uint8_t* sp = src + i * 4u;
      uint8_t* dp = dst + i * 4u;
      __m256i v0 =
          _mm256_shuffle_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(sp + 0u)),
                              shuf);
      __m256i v1 =
          _mm256_shuffle_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(sp + 32u)),
                              shuf);
      __m256i v2 =
          _mm256_shuffle_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(sp + 64u)),
                              shuf);
      __m256i v3 =
          _mm256_shuffle_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(sp + 96u)),
                              shuf);
      if constexpr (kForceOpaque) {
        v0 = _mm256_or_si256(v0, alpha);
        v1 = _mm256_or_si256(v1, alpha);
        v2 = _mm256_or_si256(v2, alpha);
        v3 = _mm256_or_si256(v3, alpha);
      }
      _mm256_storeu_si256(reinterpret_cast<__m256i_u*>(dp + 0u), v0);
      _mm256_storeu_si256(reinterpret_cast<__m256i_u*>(dp + 32u), v1);
      _mm256_storeu_si256(reinterpret_cast<__m256i_u*>(dp + 64u), v2);
      _mm256_storeu_si256(reinterpret_cast<__m256i_u*>(dp + 96u), v3);
    }
  }
  for (; i + 8u <= pixels; i += 8u) {
    __m256i v =
        _mm256_shuffle_epi8(_mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(src + i * 4u)),
                            shuf);
    if constexpr (kForceOpaque) {
      v = _mm256_or_si256(v, alpha);
    }
    _mm256_storeu_si256(reinterpret_cast<__m256i_u*>(dst + i * 4u), v);
  }
  if (i < pixels) {
    NormalizeRowScalar(src + i * 4u, dst + i * 4u, pixels - i,
                       kForceOpaque ? PixelFormat32::kRgbx : PixelFormat32::kRgba);
  }
}

#endif

void PrepareResizeScratch(BgraResizeScratch* s, uint32_t src_width, uint32_t src_height,
                          uint32_t dst_width, uint32_t dst_height) {
  if (s->cached_src_width != src_width || s->cached_dst_width != dst_width ||
      s->x_lut.size() != dst_width) {
    s->x_lut.resize(dst_width);
    const size_t lanes = static_cast<size_t>(dst_width) * 4u;
    s->x_fx_u16.resize(lanes);
    s->x_ifx_u16.resize(lanes);
    s->row_buf_a.resize(lanes);
    s->row_buf_b.resize(lanes);

    const double scale_x = static_cast<double>(src_width) / static_cast<double>(dst_width);
    const double max_x = static_cast<double>(src_width - 1u);
    uint32_t simd_limit = 0;
    bool prefix_safe = true;
    for (uint32_t dx = 0; dx < dst_width; ++dx) {
      const double pos = (static_cast<double>(dx) + 0.5) * scale_x - 0.5;
      const double clamped = std::clamp(pos, 0.0, max_x);
      const auto i0 = static_cast<uint32_t>(clamped);
      const uint32_t i1 = std::min(i0 + 1u, src_width - 1u);
      const uint32_t fx = std::min(
          static_cast<uint32_t>(std::lround((clamped - static_cast<double>(i0)) * 256.0)), 256u);
      s->x_lut[dx] = BgraResizeScratch::AxisSample{i0 * 4u, i1 * 4u, fx};
      const auto fx16 = static_cast<uint16_t>(fx);
      const auto ifx16 = static_cast<uint16_t>(256u - fx);
      const size_t base = static_cast<size_t>(dx) * 4u;
      s->x_fx_u16[base + 0u] = fx16;
      s->x_fx_u16[base + 1u] = fx16;
      s->x_fx_u16[base + 2u] = fx16;
      s->x_fx_u16[base + 3u] = fx16;
      s->x_ifx_u16[base + 0u] = ifx16;
      s->x_ifx_u16[base + 1u] = ifx16;
      s->x_ifx_u16[base + 2u] = ifx16;
      s->x_ifx_u16[base + 3u] = ifx16;
      if (prefix_safe && i0 + 1u < src_width) {
        simd_limit = dx + 1u;
      } else {
        prefix_safe = false;
      }
    }
    s->simd_x_limit = simd_limit;
    s->cached_src_width = src_width;
    s->cached_dst_width = dst_width;
  }

  if (s->cached_src_height != src_height || s->cached_dst_height != dst_height ||
      s->y_lut.size() != dst_height) {
    s->y_lut.resize(dst_height);
    const double scale_y = static_cast<double>(src_height) / static_cast<double>(dst_height);
    const double max_y = static_cast<double>(src_height - 1u);
    for (uint32_t dy = 0; dy < dst_height; ++dy) {
      const double pos_y = (static_cast<double>(dy) + 0.5) * scale_y - 0.5;
      const double clamped_y = std::clamp(pos_y, 0.0, max_y);
      const auto y0 = static_cast<uint32_t>(clamped_y);
      const uint32_t y1 = std::min(y0 + 1u, src_height - 1u);
      const uint32_t fy = std::min(
          static_cast<uint32_t>(std::lround((clamped_y - static_cast<double>(y0)) * 256.0)), 256u);
      s->y_lut[dy] = BgraResizeScratch::AxisSample{y0, y1, fy};
    }
    s->cached_src_height = src_height;
    s->cached_dst_height = dst_height;
  }
}

template <bool kSwapRb, bool kForceOpaque>
void BilinearResizeScalarImpl(const uint8_t* src, uint32_t src_width, uint32_t src_height,
                              uint32_t src_stride, uint32_t dst_width, uint32_t dst_height,
                              uint8_t* dst, uint32_t dst_stride, BgraResizeScratch* scratch) {
  constexpr size_t kIdxB = kSwapRb ? 2u : 0u;
  constexpr size_t kIdxG = 1u;
  constexpr size_t kIdxR = kSwapRb ? 0u : 2u;
  constexpr size_t kIdxA = 3u;

  BgraResizeScratch local_scratch;
  BgraResizeScratch* s = scratch != nullptr ? scratch : &local_scratch;
  PrepareResizeScratch(s, src_width, src_height, dst_width, dst_height);
  const auto& x_lut = s->x_lut;
  const auto& y_lut = s->y_lut;

  for (uint32_t dy = 0; dy < dst_height; ++dy) {
    const auto& sy = y_lut[dy];
    const uint32_t fy = sy.frac;
    const uint32_t inv_fy = 256u - fy;

    const uint8_t* row0 = src + static_cast<size_t>(sy.i0) * static_cast<size_t>(src_stride);
    const uint8_t* row1 = src + static_cast<size_t>(sy.i1) * static_cast<size_t>(src_stride);
    uint8_t* out_row = dst + static_cast<size_t>(dy) * static_cast<size_t>(dst_stride);

    for (uint32_t dx = 0; dx < dst_width; ++dx) {
      const auto& sx = x_lut[dx];
      const uint32_t inv_fx = 256u - sx.frac;
      const uint32_t w00 = inv_fx * inv_fy;
      const uint32_t w10 = sx.frac * inv_fy;
      const uint32_t w01 = inv_fx * fy;
      const uint32_t w11 = sx.frac * fy;

      const uint8_t* p00 = row0 + sx.i0;
      const uint8_t* p10 = row0 + sx.i1;
      const uint8_t* p01 = row1 + sx.i0;
      const uint8_t* p11 = row1 + sx.i1;

      uint8_t* out_px = out_row + static_cast<size_t>(dx) * 4u;
      out_px[0] = static_cast<uint8_t>(
          (static_cast<uint32_t>(p00[kIdxB]) * w00 + static_cast<uint32_t>(p10[kIdxB]) * w10 +
           static_cast<uint32_t>(p01[kIdxB]) * w01 + static_cast<uint32_t>(p11[kIdxB]) * w11 +
           32768u) >>
          16u);
      out_px[1] = static_cast<uint8_t>(
          (static_cast<uint32_t>(p00[kIdxG]) * w00 + static_cast<uint32_t>(p10[kIdxG]) * w10 +
           static_cast<uint32_t>(p01[kIdxG]) * w01 + static_cast<uint32_t>(p11[kIdxG]) * w11 +
           32768u) >>
          16u);
      out_px[2] = static_cast<uint8_t>(
          (static_cast<uint32_t>(p00[kIdxR]) * w00 + static_cast<uint32_t>(p10[kIdxR]) * w10 +
           static_cast<uint32_t>(p01[kIdxR]) * w01 + static_cast<uint32_t>(p11[kIdxR]) * w11 +
           32768u) >>
          16u);
      if constexpr (kForceOpaque) {
        out_px[3] = 0xFFu;
      } else {
        out_px[3] = static_cast<uint8_t>(
            (static_cast<uint32_t>(p00[kIdxA]) * w00 + static_cast<uint32_t>(p10[kIdxA]) * w10 +
             static_cast<uint32_t>(p01[kIdxA]) * w01 + static_cast<uint32_t>(p11[kIdxA]) * w11 +
             32768u) >>
            16u);
      }
    }
  }
}

#if OPENPICO_HAS_X86_AVX2_DISPATCH

template <bool kSwapRb>
__attribute__((target("avx2"))) __m256i MakePairExtractMask0() noexcept {
  constexpr char kZ = static_cast<char>(-1);
  if constexpr (kSwapRb) {
    return _mm256_setr_epi8(2, kZ, 1, kZ, 0, kZ, 3, kZ, 10, kZ, 9, kZ, 8, kZ, 11, kZ, 2, kZ, 1, kZ,
                            0, kZ, 3, kZ, 10, kZ, 9, kZ, 8, kZ, 11, kZ);
  } else {
    return _mm256_setr_epi8(0, kZ, 1, kZ, 2, kZ, 3, kZ, 8, kZ, 9, kZ, 10, kZ, 11, kZ, 0, kZ, 1, kZ,
                            2, kZ, 3, kZ, 8, kZ, 9, kZ, 10, kZ, 11, kZ);
  }
}

template <bool kSwapRb>
__attribute__((target("avx2"))) __m256i MakePairExtractMask1() noexcept {
  constexpr char kZ = static_cast<char>(-1);
  if constexpr (kSwapRb) {
    return _mm256_setr_epi8(6, kZ, 5, kZ, 4, kZ, 7, kZ, 14, kZ, 13, kZ, 12, kZ, 15, kZ, 6, kZ, 5,
                            kZ, 4, kZ, 7, kZ, 14, kZ, 13, kZ, 12, kZ, 15, kZ);
  } else {
    return _mm256_setr_epi8(4, kZ, 5, kZ, 6, kZ, 7, kZ, 12, kZ, 13, kZ, 14, kZ, 15, kZ, 4, kZ, 5,
                            kZ, 6, kZ, 7, kZ, 12, kZ, 13, kZ, 14, kZ, 15, kZ);
  }
}

template <bool kSwapRb, bool kForceOpaque>
__attribute__((target("avx2"))) void Box2x2DownscaleAvx2(const uint8_t* src, uint32_t src_stride,
                                                         uint32_t dst_width, uint32_t dst_height,
                                                         uint8_t* dst,
                                                         uint32_t dst_stride) noexcept {
  constexpr size_t kIdxB = kSwapRb ? 2u : 0u;
  constexpr size_t kIdxG = 1u;
  constexpr size_t kIdxR = kSwapRb ? 0u : 2u;
  constexpr size_t kIdxA = 3u;

  const __m256i mask0 = MakePairExtractMask0<kSwapRb>();
  const __m256i mask1 = MakePairExtractMask1<kSwapRb>();
  const __m256i two = _mm256_set1_epi16(2);
  const __m256i alpha = _mm256_set1_epi32(static_cast<int>(0xFF000000u));
  const bool use_stream = (static_cast<size_t>(dst_width) * static_cast<size_t>(dst_height) >=
                           2000000u);
  bool did_stream = false;

  for (uint32_t dy = 0; dy < dst_height; ++dy) {
    const uint8_t* row0 = src + static_cast<size_t>(dy * 2u) * static_cast<size_t>(src_stride);
    const uint8_t* row1 = row0 + src_stride;
    uint8_t* out_row = dst + static_cast<size_t>(dy) * static_cast<size_t>(dst_stride);
    const bool row_stream = use_stream && ((reinterpret_cast<uintptr_t>(out_row) & 31u) == 0u);

    uint32_t dx = 0;
    for (; dx + 8u <= dst_width; dx += 8u) {
      const size_t soff = static_cast<size_t>(dx) * 8u;
      const __m256i r0a = _mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(row0 + soff));
      const __m256i r1a = _mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(row1 + soff));
      const __m256i r0b =
          _mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(row0 + soff + 32u));
      const __m256i r1b =
          _mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(row1 + soff + 32u));

      const __m256i s0a =
          _mm256_add_epi16(_mm256_shuffle_epi8(r0a, mask0), _mm256_shuffle_epi8(r0a, mask1));
      const __m256i s1a =
          _mm256_add_epi16(_mm256_shuffle_epi8(r1a, mask0), _mm256_shuffle_epi8(r1a, mask1));
      const __m256i avga = _mm256_srli_epi16(_mm256_add_epi16(_mm256_add_epi16(s0a, s1a), two), 2);

      const __m256i s0b =
          _mm256_add_epi16(_mm256_shuffle_epi8(r0b, mask0), _mm256_shuffle_epi8(r0b, mask1));
      const __m256i s1b =
          _mm256_add_epi16(_mm256_shuffle_epi8(r1b, mask0), _mm256_shuffle_epi8(r1b, mask1));
      const __m256i avgb = _mm256_srli_epi16(_mm256_add_epi16(_mm256_add_epi16(s0b, s1b), two), 2);

      __m256i packed = _mm256_permute4x64_epi64(_mm256_packus_epi16(avga, avgb), 0xD8);
      if constexpr (kForceOpaque) {
        packed = _mm256_or_si256(packed, alpha);
      }
      uint8_t* dst_ptr = out_row + static_cast<size_t>(dx) * 4u;
      if (row_stream) {
        _mm256_stream_si256(reinterpret_cast<__m256i*>(dst_ptr), packed);
        did_stream = true;
      } else {
        _mm256_storeu_si256(reinterpret_cast<__m256i_u*>(dst_ptr), packed);
      }
    }
    for (; dx < dst_width; ++dx) {
      const uint8_t* p00 = row0 + static_cast<size_t>(dx) * 8u;
      const uint8_t* p10 = p00 + 4u;
      const uint8_t* p01 = row1 + static_cast<size_t>(dx) * 8u;
      const uint8_t* p11 = p01 + 4u;
      uint8_t* out_px = out_row + static_cast<size_t>(dx) * 4u;
      out_px[0] = static_cast<uint8_t>((static_cast<uint32_t>(p00[kIdxB]) + p10[kIdxB] +
                                        p01[kIdxB] + p11[kIdxB] + 2u) >>
                                       2u);
      out_px[1] = static_cast<uint8_t>((static_cast<uint32_t>(p00[kIdxG]) + p10[kIdxG] +
                                        p01[kIdxG] + p11[kIdxG] + 2u) >>
                                       2u);
      out_px[2] = static_cast<uint8_t>((static_cast<uint32_t>(p00[kIdxR]) + p10[kIdxR] +
                                        p01[kIdxR] + p11[kIdxR] + 2u) >>
                                       2u);
      out_px[3] = kForceOpaque
                      ? 0xFFu
                      : static_cast<uint8_t>((static_cast<uint32_t>(p00[kIdxA]) + p10[kIdxA] +
                                              p01[kIdxA] + p11[kIdxA] + 2u) >>
                                             2u);
    }
  }
  if (did_stream) {
    _mm_sfence();
  }
}

template <bool kSwapRb>
__attribute__((target("avx2"))) __m256i MakeTripletMajorMask() noexcept {
  constexpr char kZ = static_cast<char>(-1);
  if constexpr (kSwapRb) {
    return _mm256_setr_epi8(2, kZ, 1, kZ, 0, kZ, 3, kZ, 10, kZ, 9, kZ, 8, kZ, 11, kZ, 2, kZ, 1, kZ,
                            0, kZ, 3, kZ, 10, kZ, 9, kZ, 8, kZ, 11, kZ);
  } else {
    return _mm256_setr_epi8(0, kZ, 1, kZ, 2, kZ, 3, kZ, 8, kZ, 9, kZ, 10, kZ, 11, kZ, 0, kZ, 1, kZ,
                            2, kZ, 3, kZ, 8, kZ, 9, kZ, 10, kZ, 11, kZ);
  }
}

template <bool kSwapRb>
__attribute__((target("avx2"))) __m256i MakeTripletMidMask() noexcept {
  constexpr char kZ = static_cast<char>(-1);
  if constexpr (kSwapRb) {
    return _mm256_setr_epi8(6, kZ, 5, kZ, 4, kZ, 7, kZ, 6, kZ, 5, kZ, 4, kZ, 7, kZ, 6, kZ, 5, kZ,
                            4, kZ, 7, kZ, 6, kZ, 5, kZ, 4, kZ, 7, kZ);
  } else {
    return _mm256_setr_epi8(4, kZ, 5, kZ, 6, kZ, 7, kZ, 4, kZ, 5, kZ, 6, kZ, 7, kZ, 4, kZ, 5, kZ,
                            6, kZ, 7, kZ, 4, kZ, 5, kZ, 6, kZ, 7, kZ);
  }
}

// Fused 3:2 bilinear downscale (e.g. 4K 3840x2160 -> 1440p 2560x1440, 1080p -> 720p).
// Processes 3 source rows -> 2 dst rows and 12 source px -> 8 dst px directly in registers with
// zero LUT reads, zero intermediate row buffers, and 0-LSB bit-exact fixed-point bilinear parity.
template <bool kSwapRb, bool kForceOpaque>
__attribute__((target("avx2"))) void Box3x2DownscaleAvx2(const uint8_t* src, uint32_t src_stride,
                                                         uint32_t dst_width, uint32_t dst_height,
                                                         uint8_t* dst,
                                                         uint32_t dst_stride) noexcept {
  constexpr size_t kIdxB = kSwapRb ? 2u : 0u;
  constexpr size_t kIdxG = 1u;
  constexpr size_t kIdxR = kSwapRb ? 0u : 2u;
  constexpr size_t kIdxA = 3u;

  const __m256i m_major = MakeTripletMajorMask<kSwapRb>();
  const __m256i m_mid = MakeTripletMidMask<kSwapRb>();
  const __m256i eight = _mm256_set1_epi16(8);
  const __m256i alpha = _mm256_set1_epi32(static_cast<int>(0xFF000000u));
  const bool use_stream = (static_cast<size_t>(dst_width) * static_cast<size_t>(dst_height) >=
                           3000000u);
  bool did_stream = false;

  for (uint32_t dy = 0; dy < dst_height; dy += 2u) {
    const size_t sy = static_cast<size_t>(dy / 2u) * 3u;
    const uint8_t* row0 = src + sy * static_cast<size_t>(src_stride);
    const uint8_t* row1 = row0 + src_stride;
    const uint8_t* row2 = row1 + src_stride;
    uint8_t* out0 = dst + static_cast<size_t>(dy) * static_cast<size_t>(dst_stride);
    uint8_t* out1 = out0 + dst_stride;
    const bool row_stream =
        use_stream &&
        (((reinterpret_cast<uintptr_t>(out0) | reinterpret_cast<uintptr_t>(out1)) & 31u) == 0u);

    uint32_t dx = 0;
    // dx + 10 <= dst_width guarantees (dx/2)*12 + 52 <= src_width*4 (zero OOB 16-byte loads).
    for (; dx + 10u <= dst_width; dx += 8u) {
      const size_t sx = static_cast<size_t>(dx / 2u) * 12u;

      // Group A: 6 source px (row[sx..sx+27]) -> 4 horizontal sums [dx+0..dx+3].
      const __m256i r0a = _mm256_set_m128i(
          _mm_loadu_si128(reinterpret_cast<const __m128i_u*>(row0 + sx + 12u)),
          _mm_loadu_si128(reinterpret_cast<const __m128i_u*>(row0 + sx)));
      const __m256i r1a = _mm256_set_m128i(
          _mm_loadu_si128(reinterpret_cast<const __m128i_u*>(row1 + sx + 12u)),
          _mm_loadu_si128(reinterpret_cast<const __m128i_u*>(row1 + sx)));
      const __m256i r2a = _mm256_set_m128i(
          _mm_loadu_si128(reinterpret_cast<const __m128i_u*>(row2 + sx + 12u)),
          _mm_loadu_si128(reinterpret_cast<const __m128i_u*>(row2 + sx)));

      const __m256i ac0a = _mm256_shuffle_epi8(r0a, m_major);
      const __m256i h0a = _mm256_add_epi16(
          _mm256_add_epi16(ac0a, _mm256_slli_epi16(ac0a, 1)), _mm256_shuffle_epi8(r0a, m_mid));
      const __m256i ac1a = _mm256_shuffle_epi8(r1a, m_major);
      const __m256i h1a = _mm256_add_epi16(
          _mm256_add_epi16(ac1a, _mm256_slli_epi16(ac1a, 1)), _mm256_shuffle_epi8(r1a, m_mid));
      const __m256i ac2a = _mm256_shuffle_epi8(r2a, m_major);
      const __m256i h2a = _mm256_add_epi16(
          _mm256_add_epi16(ac2a, _mm256_slli_epi16(ac2a, 1)), _mm256_shuffle_epi8(r2a, m_mid));

      const __m256i y0a = _mm256_srli_epi16(
          _mm256_add_epi16(
              _mm256_add_epi16(_mm256_add_epi16(h0a, _mm256_slli_epi16(h0a, 1)), h1a), eight),
          4);
      const __m256i y1a = _mm256_srli_epi16(
          _mm256_add_epi16(
              _mm256_add_epi16(_mm256_add_epi16(h2a, _mm256_slli_epi16(h2a, 1)), h1a), eight),
          4);

      // Group B: next 6 source px (row[sx+24..sx+51]) -> 4 horizontal sums [dx+4..dx+7].
      const __m256i r0b = _mm256_set_m128i(
          _mm_loadu_si128(reinterpret_cast<const __m128i_u*>(row0 + sx + 36u)),
          _mm_loadu_si128(reinterpret_cast<const __m128i_u*>(row0 + sx + 24u)));
      const __m256i r1b = _mm256_set_m128i(
          _mm_loadu_si128(reinterpret_cast<const __m128i_u*>(row1 + sx + 36u)),
          _mm_loadu_si128(reinterpret_cast<const __m128i_u*>(row1 + sx + 24u)));
      const __m256i r2b = _mm256_set_m128i(
          _mm_loadu_si128(reinterpret_cast<const __m128i_u*>(row2 + sx + 36u)),
          _mm_loadu_si128(reinterpret_cast<const __m128i_u*>(row2 + sx + 24u)));

      const __m256i ac0b = _mm256_shuffle_epi8(r0b, m_major);
      const __m256i h0b = _mm256_add_epi16(
          _mm256_add_epi16(ac0b, _mm256_slli_epi16(ac0b, 1)), _mm256_shuffle_epi8(r0b, m_mid));
      const __m256i ac1b = _mm256_shuffle_epi8(r1b, m_major);
      const __m256i h1b = _mm256_add_epi16(
          _mm256_add_epi16(ac1b, _mm256_slli_epi16(ac1b, 1)), _mm256_shuffle_epi8(r1b, m_mid));
      const __m256i ac2b = _mm256_shuffle_epi8(r2b, m_major);
      const __m256i h2b = _mm256_add_epi16(
          _mm256_add_epi16(ac2b, _mm256_slli_epi16(ac2b, 1)), _mm256_shuffle_epi8(r2b, m_mid));

      const __m256i y0b = _mm256_srli_epi16(
          _mm256_add_epi16(
              _mm256_add_epi16(_mm256_add_epi16(h0b, _mm256_slli_epi16(h0b, 1)), h1b), eight),
          4);
      const __m256i y1b = _mm256_srli_epi16(
          _mm256_add_epi16(
              _mm256_add_epi16(_mm256_add_epi16(h2b, _mm256_slli_epi16(h2b, 1)), h1b), eight),
          4);

      __m256i p0 = _mm256_permute4x64_epi64(_mm256_packus_epi16(y0a, y0b), 0xD8);
      __m256i p1 = _mm256_permute4x64_epi64(_mm256_packus_epi16(y1a, y1b), 0xD8);
      if constexpr (kForceOpaque) {
        p0 = _mm256_or_si256(p0, alpha);
        p1 = _mm256_or_si256(p1, alpha);
      }
      const size_t doff = static_cast<size_t>(dx) * 4u;
      if (row_stream) {
        _mm256_stream_si256(reinterpret_cast<__m256i*>(out0 + doff), p0);
        _mm256_stream_si256(reinterpret_cast<__m256i*>(out1 + doff), p1);
        did_stream = true;
      } else {
        _mm256_storeu_si256(reinterpret_cast<__m256i_u*>(out0 + doff), p0);
        _mm256_storeu_si256(reinterpret_cast<__m256i_u*>(out1 + doff), p1);
      }
    }

    // Exact scalar tail for final <= 8 pixels (2 dst px per 3 src px).
    for (; dx < dst_width; dx += 2u) {
      const size_t sx = static_cast<size_t>(dx / 2u) * 12u;
      const uint8_t* a0 = row0 + sx;
      const uint8_t* b0 = a0 + 4u;
      const uint8_t* c0 = a0 + 8u;
      const uint8_t* a1 = row1 + sx;
      const uint8_t* b1 = a1 + 4u;
      const uint8_t* c1 = a1 + 8u;
      const uint8_t* a2 = row2 + sx;
      const uint8_t* b2 = a2 + 4u;
      const uint8_t* c2 = a2 + 8u;

      uint8_t* d0_e = out0 + static_cast<size_t>(dx) * 4u;
      uint8_t* d0_o = d0_e + 4u;
      uint8_t* d1_e = out1 + static_cast<size_t>(dx) * 4u;
      uint8_t* d1_o = d1_e + 4u;

      const size_t idx[4] = {kIdxB, kIdxG, kIdxR, kIdxA};
      for (size_t ch = 0; ch < 4u; ++ch) {
        if constexpr (kForceOpaque) {
          if (ch == 3u) {
            d0_e[3] = 0xFFu;
            d0_o[3] = 0xFFu;
            d1_e[3] = 0xFFu;
            d1_o[3] = 0xFFu;
            continue;
          }
        }
        const size_t sc = idx[ch];
        const uint32_t h0e = static_cast<uint32_t>(a0[sc]) * 3u + b0[sc];
        const uint32_t h1e = static_cast<uint32_t>(a1[sc]) * 3u + b1[sc];
        const uint32_t h2e = static_cast<uint32_t>(a2[sc]) * 3u + b2[sc];
        d0_e[ch] = static_cast<uint8_t>((h0e * 3u + h1e + 8u) >> 4u);
        d1_e[ch] = static_cast<uint8_t>((h1e + h2e * 3u + 8u) >> 4u);

        const uint32_t h0o = static_cast<uint32_t>(b0[sc]) + static_cast<uint32_t>(c0[sc]) * 3u;
        const uint32_t h1o = static_cast<uint32_t>(b1[sc]) + static_cast<uint32_t>(c1[sc]) * 3u;
        const uint32_t h2o = static_cast<uint32_t>(b2[sc]) + static_cast<uint32_t>(c2[sc]) * 3u;
        d0_o[ch] = static_cast<uint8_t>((h0o * 3u + h1o + 8u) >> 4u);
        d1_o[ch] = static_cast<uint8_t>((h1o + h2o * 3u + 8u) >> 4u);
      }
    }
  }
  if (did_stream) {
    _mm_sfence();
  }
}

template <bool kSwapRb>
__attribute__((target("avx2"))) void HorizontalBlendRowAvx2(
    const uint8_t* src_row, uint32_t dst_width, uint32_t simd_x_limit,
    const BgraResizeScratch::AxisSample* x_lut, const uint16_t* x_fx_u16,
    uint16_t* out_u16) noexcept {
  constexpr size_t kIdxB = kSwapRb ? 2u : 0u;
  constexpr size_t kIdxG = 1u;
  constexpr size_t kIdxR = kSwapRb ? 0u : 2u;
  constexpr size_t kIdxA = 3u;

  const __m256i mask0 = MakePairExtractMask0<kSwapRb>();
  const __m256i mask1 = MakePairExtractMask1<kSwapRb>();
  const __m256i c256 = _mm256_set1_epi16(256);

  uint32_t dx = 0;
  for (; dx + 4u <= simd_x_limit; dx += 4u) {
    long long q0 = 0;
    long long q1 = 0;
    long long q2 = 0;
    long long q3 = 0;
    std::memcpy(&q0, src_row + x_lut[dx + 0u].i0, 8u);
    std::memcpy(&q1, src_row + x_lut[dx + 1u].i0, 8u);
    std::memcpy(&q2, src_row + x_lut[dx + 2u].i0, 8u);
    std::memcpy(&q3, src_row + x_lut[dx + 3u].i0, 8u);
    const __m128i lo = _mm_set_epi64x(q1, q0);
    const __m128i hi = _mm_set_epi64x(q3, q2);
    const __m256i pairs = _mm256_inserti128_si256(_mm256_castsi128_si256(lo), hi, 1);

    const __m256i p00 = _mm256_shuffle_epi8(pairs, mask0);
    const __m256i p10 = _mm256_shuffle_epi8(pairs, mask1);
    const size_t base = static_cast<size_t>(dx) * 4u;
    const __m256i fx = _mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(x_fx_u16 + base));
    const __m256i ifx = _mm256_sub_epi16(c256, fx);
    const __m256i h =
        _mm256_add_epi16(_mm256_mullo_epi16(p00, ifx), _mm256_mullo_epi16(p10, fx));
    _mm256_storeu_si256(reinterpret_cast<__m256i_u*>(out_u16 + base), h);
  }
  for (; dx < dst_width; ++dx) {
    const auto& sx = x_lut[dx];
    const uint32_t fx = sx.frac;
    const uint32_t ifx = 256u - fx;
    const uint8_t* p0 = src_row + sx.i0;
    const uint8_t* p1 = src_row + sx.i1;
    uint16_t* dst_px = out_u16 + static_cast<size_t>(dx) * 4u;
    dst_px[0] = static_cast<uint16_t>(p0[kIdxB] * ifx + p1[kIdxB] * fx);
    dst_px[1] = static_cast<uint16_t>(p0[kIdxG] * ifx + p1[kIdxG] * fx);
    dst_px[2] = static_cast<uint16_t>(p0[kIdxR] * ifx + p1[kIdxR] * fx);
    dst_px[3] = static_cast<uint16_t>(p0[kIdxA] * ifx + p1[kIdxA] * fx);
  }
}

template <bool kForceOpaque>
__attribute__((target("avx2"))) void VerticalBlendRowAvx2(const uint16_t* hb0, const uint16_t* hb1,
                                                          uint32_t dst_width, uint32_t fy,
                                                          uint8_t* dst_row) noexcept {
  const __m256i alpha = _mm256_set1_epi32(static_cast<int>(0xFF000000u));
  uint32_t dx = 0;

  if (fy == 0u || fy == 256u) {
    const uint16_t* hb = (fy == 0u) ? hb0 : hb1;
    const __m256i half = _mm256_set1_epi16(128);
    for (; dx + 8u <= dst_width; dx += 8u) {
      const size_t base = static_cast<size_t>(dx) * 4u;
      const __m256i v0 = _mm256_srli_epi16(
          _mm256_add_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(hb + base)), half),
          8);
      const __m256i v1 = _mm256_srli_epi16(
          _mm256_add_epi16(_mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(hb + base + 16u)),
                           half),
          8);
      __m256i packed = _mm256_permute4x64_epi64(_mm256_packus_epi16(v0, v1), 0xD8);
      if constexpr (kForceOpaque) {
        packed = _mm256_or_si256(packed, alpha);
      }
      _mm256_storeu_si256(reinterpret_cast<__m256i_u*>(dst_row + base), packed);
    }
    for (; dx < dst_width; ++dx) {
      const size_t base = static_cast<size_t>(dx) * 4u;
      dst_row[base + 0u] = static_cast<uint8_t>((hb[base + 0u] + 128u) >> 8u);
      dst_row[base + 1u] = static_cast<uint8_t>((hb[base + 1u] + 128u) >> 8u);
      dst_row[base + 2u] = static_cast<uint8_t>((hb[base + 2u] + 128u) >> 8u);
      dst_row[base + 3u] =
          kForceOpaque ? 0xFFu : static_cast<uint8_t>((hb[base + 3u] + 128u) >> 8u);
    }
    return;
  }

  const __m256i v_fy = _mm256_set1_epi16(static_cast<short>(fy << 8u));
  const __m256i v_ify = _mm256_set1_epi16(static_cast<short>((256u - fy) << 8u));
  const __m256i v_round = _mm256_set1_epi16(129);
  for (; dx + 8u <= dst_width; dx += 8u) {
    const size_t base = static_cast<size_t>(dx) * 4u;
    const __m256i h0a = _mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(hb0 + base));
    const __m256i h1a = _mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(hb1 + base));
    const __m256i h0b = _mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(hb0 + base + 16u));
    const __m256i h1b = _mm256_loadu_si256(reinterpret_cast<const __m256i_u*>(hb1 + base + 16u));

    const __m256i t0a = _mm256_mulhi_epu16(h0a, v_ify);
    const __m256i t1a = _mm256_mulhi_epu16(h1a, v_fy);
    const __m256i va = _mm256_srli_epi16(_mm256_add_epi16(_mm256_add_epi16(t0a, t1a), v_round), 8);

    const __m256i t0b = _mm256_mulhi_epu16(h0b, v_ify);
    const __m256i t1b = _mm256_mulhi_epu16(h1b, v_fy);
    const __m256i vb = _mm256_srli_epi16(_mm256_add_epi16(_mm256_add_epi16(t0b, t1b), v_round), 8);

    __m256i packed = _mm256_permute4x64_epi64(_mm256_packus_epi16(va, vb), 0xD8);
    if constexpr (kForceOpaque) {
      packed = _mm256_or_si256(packed, alpha);
    }
    _mm256_storeu_si256(reinterpret_cast<__m256i_u*>(dst_row + base), packed);
  }
  const uint32_t ify = 256u - fy;
  for (; dx < dst_width; ++dx) {
    const size_t base = static_cast<size_t>(dx) * 4u;
    dst_row[base + 0u] = static_cast<uint8_t>(
        (static_cast<uint32_t>(hb0[base + 0u]) * ify + hb1[base + 0u] * fy + 32768u) >> 16u);
    dst_row[base + 1u] = static_cast<uint8_t>(
        (static_cast<uint32_t>(hb0[base + 1u]) * ify + hb1[base + 1u] * fy + 32768u) >> 16u);
    dst_row[base + 2u] = static_cast<uint8_t>(
        (static_cast<uint32_t>(hb0[base + 2u]) * ify + hb1[base + 2u] * fy + 32768u) >> 16u);
    dst_row[base + 3u] =
        kForceOpaque
            ? 0xFFu
            : static_cast<uint8_t>(
                  (static_cast<uint32_t>(hb0[base + 3u]) * ify + hb1[base + 3u] * fy + 32768u) >>
                  16u);
  }
}

template <bool kSwapRb, bool kForceOpaque>
void BilinearResizeAvx2Impl(const uint8_t* src, uint32_t src_width, uint32_t src_height,
                            uint32_t src_stride, uint32_t dst_width, uint32_t dst_height,
                            uint8_t* dst, uint32_t dst_stride, BgraResizeScratch* scratch) {
  BgraResizeScratch local_scratch;
  BgraResizeScratch* s = scratch != nullptr ? scratch : &local_scratch;
  PrepareResizeScratch(s, src_width, src_height, dst_width, dst_height);

  // Fast exact 2x2 box downscale path (e.g. 4K -> 1080p, 1440p -> 720p): 100% contiguous loads.
  if (src_width == dst_width * 2u && src_height == dst_height * 2u) {
    Box2x2DownscaleAvx2<kSwapRb, kForceOpaque>(src, src_stride, dst_width, dst_height, dst,
                                               dst_stride);
    return;
  }

  // Fast exact 3:2 bilinear downscale path (e.g. 4K -> 1440p, 1080p -> 720p): register-fused.
  if (src_width * 2u == dst_width * 3u && src_height * 2u == dst_height * 3u &&
      (dst_width & 1u) == 0u && (dst_height & 1u) == 0u) {
    Box3x2DownscaleAvx2<kSwapRb, kForceOpaque>(src, src_stride, dst_width, dst_height, dst,
                                               dst_stride);
    return;
  }

  const auto* x_lut = s->x_lut.data();
  const auto* x_fx = s->x_fx_u16.data();
  const uint32_t simd_limit = s->simd_x_limit;
  const auto& y_lut = s->y_lut;

  uint16_t* buf_a = s->row_buf_a.data();
  uint16_t* buf_b = s->row_buf_b.data();
  uint32_t cached_a = std::numeric_limits<uint32_t>::max();
  uint32_t cached_b = std::numeric_limits<uint32_t>::max();

  auto ensure_row = [&](uint32_t y, uint16_t* target_buf, uint32_t* target_tag) noexcept {
    if (*target_tag == y) return;
    const uint8_t* srow = src + static_cast<size_t>(y) * static_cast<size_t>(src_stride);
    HorizontalBlendRowAvx2<kSwapRb>(srow, dst_width, simd_limit, x_lut, x_fx, target_buf);
    *target_tag = y;
  };

  for (uint32_t dy = 0; dy < dst_height; ++dy) {
    const auto& sy = y_lut[dy];
    uint8_t* out_row = dst + static_cast<size_t>(dy) * static_cast<size_t>(dst_stride);

    if (sy.frac == 0u || sy.i0 == sy.i1) {
      if (cached_b == sy.i0) {
        std::swap(buf_a, buf_b);
        std::swap(cached_a, cached_b);
      }
      ensure_row(sy.i0, buf_a, &cached_a);
      VerticalBlendRowAvx2<kForceOpaque>(buf_a, buf_a, dst_width, 0u, out_row);
    } else if (sy.frac == 256u) {
      if (cached_b == sy.i1) {
        std::swap(buf_a, buf_b);
        std::swap(cached_a, cached_b);
      }
      ensure_row(sy.i1, buf_a, &cached_a);
      VerticalBlendRowAvx2<kForceOpaque>(buf_a, buf_a, dst_width, 0u, out_row);
    } else {
      if (cached_b == sy.i0) {
        std::swap(buf_a, buf_b);
        std::swap(cached_a, cached_b);
      }
      ensure_row(sy.i0, buf_a, &cached_a);
      ensure_row(sy.i1, buf_b, &cached_b);
      VerticalBlendRowAvx2<kForceOpaque>(buf_a, buf_b, dst_width, sy.frac, out_row);
    }
  }
}

#endif

template <bool kIsBgrOrder, bool kForceOpaque>
void BilinearResize10BitScalarImpl(const uint8_t* src, uint32_t src_width, uint32_t src_height,
                                   uint32_t src_stride, uint32_t dst_width, uint32_t dst_height,
                                   uint8_t* dst, uint32_t dst_stride, BgraResizeScratch* scratch) {
  BgraResizeScratch local_scratch;
  BgraResizeScratch* s = scratch != nullptr ? scratch : &local_scratch;
  PrepareResizeScratch(s, src_width, src_height, dst_width, dst_height);
  const auto& x_lut = s->x_lut;
  const auto& y_lut = s->y_lut;

  for (uint32_t dy = 0; dy < dst_height; ++dy) {
    const auto& sy = y_lut[dy];
    const uint32_t fy = sy.frac;
    const uint32_t inv_fy = 256u - fy;

    const uint8_t* row0 = src + static_cast<size_t>(sy.i0) * static_cast<size_t>(src_stride);
    const uint8_t* row1 = src + static_cast<size_t>(sy.i1) * static_cast<size_t>(src_stride);
    uint8_t* out_row = dst + static_cast<size_t>(dy) * static_cast<size_t>(dst_stride);

    for (uint32_t dx = 0; dx < dst_width; ++dx) {
      const auto& sx = x_lut[dx];
      const uint32_t inv_fx = 256u - sx.frac;
      const uint32_t w00 = inv_fx * inv_fy;
      const uint32_t w10 = sx.frac * inv_fy;
      const uint32_t w01 = inv_fx * fy;
      const uint32_t w11 = sx.frac * fy;

      uint32_t b00 = 0u;
      uint32_t g00 = 0u;
      uint32_t r00 = 0u;
      uint8_t a00 = 0xFFu;
      uint32_t b10 = 0u;
      uint32_t g10 = 0u;
      uint32_t r10 = 0u;
      uint8_t a10 = 0xFFu;
      uint32_t b01 = 0u;
      uint32_t g01 = 0u;
      uint32_t r01 = 0u;
      uint8_t a01 = 0xFFu;
      uint32_t b11 = 0u;
      uint32_t g11 = 0u;
      uint32_t r11 = 0u;
      uint8_t a11 = 0xFFu;

      Unpack10BitPixelRaw<kIsBgrOrder, kForceOpaque>(row0 + sx.i0, &b00, &g00, &r00, &a00);
      Unpack10BitPixelRaw<kIsBgrOrder, kForceOpaque>(row0 + sx.i1, &b10, &g10, &r10, &a10);
      Unpack10BitPixelRaw<kIsBgrOrder, kForceOpaque>(row1 + sx.i0, &b01, &g01, &r01, &a01);
      Unpack10BitPixelRaw<kIsBgrOrder, kForceOpaque>(row1 + sx.i1, &b11, &g11, &r11, &a11);

      // Interpolate in full 10-bit precision before exact rounded 10->8 quantization.
      const uint32_t b10_avg = std::min<uint32_t>(
          (b00 * w00 + b10 * w10 + b01 * w01 + b11 * w11 + 32768u) >> 16u, 1023u);
      const uint32_t g10_avg = std::min<uint32_t>(
          (g00 * w00 + g10 * w10 + g01 * w01 + g11 * w11 + 32768u) >> 16u, 1023u);
      const uint32_t r10_avg = std::min<uint32_t>(
          (r00 * w00 + r10 * w10 + r01 * w01 + r11 * w11 + 32768u) >> 16u, 1023u);

      uint8_t* out_px = out_row + static_cast<size_t>(dx) * 4u;
      out_px[0] = kLut10To8[b10_avg];
      out_px[1] = kLut10To8[g10_avg];
      out_px[2] = kLut10To8[r10_avg];
      if constexpr (kForceOpaque) {
        out_px[3] = 0xFFu;
      } else {
        out_px[3] = static_cast<uint8_t>(
            (static_cast<uint32_t>(a00) * w00 + static_cast<uint32_t>(a10) * w10 +
             static_cast<uint32_t>(a01) * w01 + static_cast<uint32_t>(a11) * w11 + 32768u) >>
            16u);
      }
    }
  }
}

template <bool kSwapRb, bool kForceOpaque>
void BilinearResizeImpl(const uint8_t* src, uint32_t src_width, uint32_t src_height,
                        uint32_t src_stride, uint32_t dst_width, uint32_t dst_height,
                        uint8_t* dst, uint32_t dst_stride, BgraResizeScratch* scratch) {
#if OPENPICO_HAS_X86_AVX2_DISPATCH
  if (HasAvx2Runtime()) {
    BilinearResizeAvx2Impl<kSwapRb, kForceOpaque>(src, src_width, src_height, src_stride,
                                                  dst_width, dst_height, dst, dst_stride, scratch);
    return;
  }
#endif
  BilinearResizeScalarImpl<kSwapRb, kForceOpaque>(src, src_width, src_height, src_stride,
                                                  dst_width, dst_height, dst, dst_stride, scratch);
}

#if defined(OPENPICO_HAS_GIO) && defined(OPENPICO_HAS_PIPEWIRE)

std::atomic<uint64_t> g_portal_token_seq{1};

std::string MakeUniquePortalToken(std::string_view prefix) {
  const uint64_t seq = g_portal_token_seq.fetch_add(1u, std::memory_order_relaxed);
  return std::string(prefix) + "_" + std::to_string(static_cast<int64_t>(::getpid())) + "_" +
         std::to_string(seq);
}

std::string SanitizeSenderForObjectPath(const char* unique_name) {
  if (unique_name == nullptr) return {};
  std::string out(unique_name);
  if (!out.empty() && out.front() == ':') {
    out.erase(out.begin());
  }
  for (char& ch : out) {
    if (ch == '.') ch = '_';
  }
  return out;
}

PixelFormat32 MapSpaVideoFormat(uint32_t spa_fmt) noexcept {
  switch (spa_fmt) {
    case SPA_VIDEO_FORMAT_BGRA:
      return PixelFormat32::kBgra;
    case SPA_VIDEO_FORMAT_BGRx:
      return PixelFormat32::kBgrx;
    case SPA_VIDEO_FORMAT_RGBA:
      return PixelFormat32::kRgba;
    case SPA_VIDEO_FORMAT_RGBx:
      return PixelFormat32::kRgbx;
    case SPA_VIDEO_FORMAT_ABGR_210LE:
      return PixelFormat32::kAbgr210Le;
    case SPA_VIDEO_FORMAT_xBGR_210LE:
      return PixelFormat32::kXbgr210Le;
    case SPA_VIDEO_FORMAT_ARGB_210LE:
      return PixelFormat32::kArgb210Le;
    case SPA_VIDEO_FORMAT_xRGB_210LE:
      return PixelFormat32::kXrgb210Le;
    default:
      return PixelFormat32::kBgrx;
  }
}

struct PortalWaitCancelHandle {
  std::mutex mutex;
  bool cancelled = false;
  GMainContext* context = nullptr;
  GMainLoop* loop = nullptr;
  GCancellable* cancellable = nullptr;

  static gboolean QuitLoopIdleCallback(gpointer user_data) {
    auto* loop_ptr = static_cast<GMainLoop*>(user_data);
    if (loop_ptr != nullptr) {
      g_main_loop_quit(loop_ptr);
    }
    return G_SOURCE_REMOVE;
  }

  static void UnrefMainLoop(gpointer user_data) {
    if (user_data != nullptr) {
      g_main_loop_unref(static_cast<GMainLoop*>(user_data));
    }
  }

  void Cancel() {
    std::lock_guard<std::mutex> lock(mutex);
    cancelled = true;
    if (cancellable != nullptr) {
      g_cancellable_cancel(cancellable);
    }
    if (context != nullptr && loop != nullptr) {
      // Attach a high-priority idle GSource onto main_ctx so even if Cancel() fires before
      // g_main_loop_run(loop) sets is_running=TRUE, quit executes inside g_main_loop_run()
      // (eliminating the GLib lost-wakeup race).
      GSource* idle = g_idle_source_new();
      g_source_set_priority(idle, G_PRIORITY_HIGH);
      g_source_set_callback(idle, &QuitLoopIdleCallback, g_main_loop_ref(loop), &UnrefMainLoop);
      g_source_attach(idle, context);
      g_source_unref(idle);
      g_main_context_wakeup(context);
    }
  }
};

struct PortalRequestState {
  GMainLoop* loop = nullptr;
  bool got_response = false;
  bool timed_out = false;
  uint32_t response_code = 2u;
  GVariant* results = nullptr;

  ~PortalRequestState() {
    if (results != nullptr) {
      g_variant_unref(results);
      results = nullptr;
    }
  }
};

void OnPortalRequestResponse(GDBusConnection* /*conn*/, const gchar* /*sender_name*/,
                             const gchar* /*object_path*/, const gchar* /*interface_name*/,
                             const gchar* /*signal_name*/, GVariant* parameters,
                             gpointer user_data) {
  auto* st = static_cast<PortalRequestState*>(user_data);
  if (st == nullptr || st->got_response || parameters == nullptr) return;
  if (!g_variant_is_of_type(parameters, G_VARIANT_TYPE("(ua{sv})"))) return;
  guint32 code = 2u;
  GVariant* dict = nullptr;
  g_variant_get(parameters, "(u@a{sv})", &code, &dict);
  st->response_code = static_cast<uint32_t>(code);
  st->results = dict;  // Takes ownership from g_variant_get "@a{sv}"
  st->got_response = true;
  if (st->loop != nullptr) {
    g_main_loop_quit(st->loop);
  }
}

gboolean OnPortalRequestTimeout(gpointer user_data) {
  auto* st = static_cast<PortalRequestState*>(user_data);
  if (st != nullptr) {
    st->timed_out = true;
    if (st->loop != nullptr) {
      g_main_loop_quit(st->loop);
    }
  }
  return G_SOURCE_REMOVE;
}

uint32_t QueryPortalUint32Property(GDBusConnection* bus, const char* prop_name,
                                   uint32_t fallback) {
  GError* err = nullptr;
  GVariant* reply = g_dbus_connection_call_sync(
      bus, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
      "org.freedesktop.DBus.Properties", "Get",
      g_variant_new("(ss)", "org.freedesktop.portal.ScreenCast", prop_name),
      G_VARIANT_TYPE("(v)"), G_DBUS_CALL_FLAGS_NONE, 2000, nullptr, &err);
  if (err != nullptr) {
    g_error_free(err);
    return fallback;
  }
  if (reply == nullptr) return fallback;
  GVariant* inner = nullptr;
  g_variant_get(reply, "(v)", &inner);
  uint32_t value = fallback;
  if (inner != nullptr) {
    if (g_variant_is_of_type(inner, G_VARIANT_TYPE_UINT32)) {
      value = static_cast<uint32_t>(g_variant_get_uint32(inner));
    }
    g_variant_unref(inner);
  }
  g_variant_unref(reply);
  return value;
}

std::string DetectPortalAppIdFromSelfCgroup() {
  std::ifstream in("/proc/self/cgroup");
  if (!in.is_open()) return {};
  std::ostringstream oss;
  oss << in.rdbuf();
  return ParsePortalAppIdFromCgroup(oss.str());
}

struct PortalBusHolder {
  GDBusConnection* bus = nullptr;
  bool is_private = false;
  std::string effective_app_id;

  ~PortalBusHolder() {
    if (bus != nullptr) {
      if (is_private && !g_dbus_connection_is_closed(bus)) {
        GError* err = nullptr;
        (void)g_dbus_connection_close_sync(bus, nullptr, &err);
        if (err != nullptr) g_error_free(err);
      }
      g_object_unref(bus);
      bus = nullptr;
    }
  }
};

void ClosePortalSession(GDBusConnection* bus, const std::string& session_handle) {
  if (session_handle.empty()) return;
  GDBusConnection* target_bus = bus;
  bool unref_bus = false;
  if (target_bus == nullptr || g_dbus_connection_is_closed(target_bus)) {
    GError* err = nullptr;
    target_bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
    if (err != nullptr) {
      g_error_free(err);
      return;
    }
    if (target_bus == nullptr) return;
    unref_bus = true;
  }
  GError* err = nullptr;
  GVariant* reply = g_dbus_connection_call_sync(
      target_bus, "org.freedesktop.portal.Desktop", session_handle.c_str(),
      "org.freedesktop.portal.Session", "Close", nullptr, nullptr, G_DBUS_CALL_FLAGS_NONE, 1000,
      nullptr, &err);
  if (err != nullptr) {
    g_error_free(err);
  }
  if (reply != nullptr) {
    g_variant_unref(reply);
  }
  if (unref_bus) {
    g_object_unref(target_bus);
  }
}

class PortalPipeWireCapture final : public ICaptureBackend {
 public:
  PortalPipeWireCapture() { pw_init(nullptr, nullptr); }

  ~PortalPipeWireCapture() override {
    StopAll();
    std::lock_guard<std::mutex> lock(portal_bus_mutex_);
    portal_bus_.reset();
  }

  [[nodiscard]] std::string_view Name() const noexcept override { return "portal-pipewire"; }

  std::vector<DisplayInfo> EnumerateDisplays() override {
    std::vector<DisplayInfo> displays;
    // Query GNOME Mutter DisplayConfig over session D-Bus if available (non-blocking, no modal).
    GError* err = nullptr;
    GDBusConnection* bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
    if (err != nullptr) {
      g_error_free(err);
      err = nullptr;
    }
    if (bus != nullptr) {
      GVariant* res = g_dbus_connection_call_sync(
          bus, "org.gnome.Mutter.DisplayConfig", "/org/gnome/Mutter/DisplayConfig",
          "org.gnome.Mutter.DisplayConfig", "GetCurrentState", nullptr, nullptr,
          G_DBUS_CALL_FLAGS_NONE, 1000, nullptr, &err);
      if (err != nullptr) {
        g_error_free(err);
        err = nullptr;
      }
      if (res != nullptr) {
        // Parse logical_monitors (child 2) for accurate primary, origin, scale, and rotation.
        struct LogicalMonitorGeometry {
          double x = 0.0;
          double y = 0.0;
          double scale = 1.0;
          uint32_t rotate_deg = 0;
          bool primary = false;
        };
        std::unordered_map<std::string, LogicalMonitorGeometry> logical_by_connector;
        const gsize res_children = g_variant_is_container(res) ? g_variant_n_children(res) : 0;
        if (res_children >= 3) {
          GVariant* logicals = g_variant_get_child_value(res, 2);
          if (logicals != nullptr && g_variant_is_container(logicals)) {
            const gsize nl = g_variant_n_children(logicals);
            for (gsize li = 0; li < nl; ++li) {
              GVariant* lm = g_variant_get_child_value(logicals, li);
              if (lm == nullptr) continue;
              if (!g_variant_is_of_type(lm, G_VARIANT_TYPE("(iiduba(ssss)a{sv})"))) {
                g_variant_unref(lm);
                continue;
              }
              gint32 lx = 0;
              gint32 ly = 0;
              gdouble lscale = 1.0;
              guint32 transform = 0;
              gboolean is_primary = FALSE;
              GVariant* lm_mons = nullptr;
              GVariant* lm_props = nullptr;
              g_variant_get(lm, "(iidub@a(ssss)@a{sv})", &lx, &ly, &lscale, &transform,
                            &is_primary, &lm_mons, &lm_props);
              uint32_t rot = 0;
              switch (transform & 3u) {
                case 1u:
                  rot = 90u;
                  break;
                case 2u:
                  rot = 180u;
                  break;
                case 3u:
                  rot = 270u;
                  break;
                default:
                  rot = 0u;
                  break;
              }
              const LogicalMonitorGeometry geom{
                  .x = static_cast<double>(lx),
                  .y = static_cast<double>(ly),
                  .scale = (std::isfinite(lscale) && lscale > 0.0) ? static_cast<double>(lscale)
                                                                   : 1.0,
                  .rotate_deg = rot,
                  .primary = (is_primary != FALSE),
              };
              if (lm_mons != nullptr && g_variant_is_container(lm_mons)) {
                const gsize nmons = g_variant_n_children(lm_mons);
                for (gsize mi = 0; mi < nmons; ++mi) {
                  GVariant* ms = g_variant_get_child_value(lm_mons, mi);
                  if (ms == nullptr) continue;
                  if (g_variant_is_of_type(ms, G_VARIANT_TYPE("(ssss)"))) {
                    const gchar* c_conn = nullptr;
                    const gchar* c_vend = nullptr;
                    const gchar* c_prod = nullptr;
                    const gchar* c_ser = nullptr;
                    g_variant_get(ms, "(&s&s&s&s)", &c_conn, &c_vend, &c_prod, &c_ser);
                    if (c_conn != nullptr && *c_conn != '\0') {
                      logical_by_connector[std::string(c_conn)] = geom;
                    }
                  }
                  g_variant_unref(ms);
                }
              }
              if (lm_mons != nullptr) g_variant_unref(lm_mons);
              if (lm_props != nullptr) g_variant_unref(lm_props);
              g_variant_unref(lm);
            }
          }
          if (logicals != nullptr) g_variant_unref(logicals);
        }

        // Parse monitors tuple (serial, monitors, logical_monitors, properties).
        if (res_children >= 2) {
          GVariant* monitors = g_variant_get_child_value(res, 1);
          if (monitors != nullptr && g_variant_is_container(monitors)) {
            const gsize n = g_variant_n_children(monitors);
            bool any_primary = false;
            for (gsize i = 0; i < n; ++i) {
              GVariant* mon = g_variant_get_child_value(monitors, i);
              if (mon == nullptr) continue;
              if (!g_variant_is_container(mon) || g_variant_n_children(mon) < 2) {
                g_variant_unref(mon);
                continue;
              }
              GVariant* spec = g_variant_get_child_value(mon, 0);
              if (spec == nullptr || !g_variant_is_of_type(spec, G_VARIANT_TYPE("(ssss)"))) {
                if (spec != nullptr) g_variant_unref(spec);
                g_variant_unref(mon);
                continue;
              }
              const gchar* connector = nullptr;
              const gchar* vendor = nullptr;
              const gchar* product = nullptr;
              const gchar* serial = nullptr;
              g_variant_get(spec, "(&s&s&s&s)", &connector, &vendor, &product, &serial);

              DisplayInfo d{};
              d.name = (product != nullptr && *product != '\0')
                           ? std::string(product)
                           : (connector != nullptr
                                  ? std::string(connector)
                                  : ("Wayland Display " + std::to_string(i + 1)));
              if (IsPicoVirtualDisplayName(d.name)) {
                d.type = DisplayType::kVirtual;
              } else if (IsPicoPhysicalDisplayName(d.name)) {
                d.type = DisplayType::kPicoPhysical;
              } else {
                d.type = DisplayType::kPhysical;
              }
              d.primary = false;
              d.id = MakeCaptureObjectId(static_cast<uint32_t>(i + 1), d.type);

              GVariant* modes = g_variant_get_child_value(mon, 1);
              if (modes != nullptr && g_variant_is_container(modes)) {
                const gsize nm = g_variant_n_children(modes);
                for (gsize m = 0; m < nm; ++m) {
                  GVariant* mode = g_variant_get_child_value(modes, m);
                  if (mode == nullptr) continue;
                  if (!g_variant_is_of_type(mode, G_VARIANT_TYPE("(siiddada{sv})"))) {
                    g_variant_unref(mode);
                    continue;
                  }
                  const gchar* mode_id = nullptr;
                  gint32 w = 0;
                  gint32 h = 0;
                  gdouble hz = 60.0;
                  gdouble pref_scale = 1.0;
                  GVariant* supported_scales = nullptr;
                  GVariant* props = nullptr;
                  g_variant_get(mode, "(&siidd@ad@a{sv})", &mode_id, &w, &h, &hz, &pref_scale,
                                &supported_scales, &props);
                  bool is_current = false;
                  bool is_preferred = false;
                  if (props != nullptr) {
                    gboolean flag = FALSE;
                    if (g_variant_lookup(props, "is-current", "b", &flag) && flag) {
                      is_current = true;
                    }
                    if (g_variant_lookup(props, "is-preferred", "b", &flag) && flag) {
                      is_preferred = true;
                    }
                    g_variant_unref(props);
                  }
                  if (supported_scales != nullptr) g_variant_unref(supported_scales);
                  if (w > 0 && h > 0 && static_cast<uint32_t>(w) <= kMaxSupportedDim &&
                      static_cast<uint32_t>(h) <= kMaxSupportedDim) {
                    const double safe_hz = (std::isfinite(hz) && hz >= 1.0 && hz <= 1000.0)
                                               ? static_cast<double>(hz)
                                               : 60.0;
                    const double safe_scale =
                        (std::isfinite(pref_scale) && pref_scale > 0.0 && pref_scale <= 16.0)
                            ? static_cast<double>(pref_scale)
                            : 1.0;
                    if (is_current) {
                      d.current_resolution_index =
                          static_cast<uint64_t>(d.supported_resolutions.size());
                      d.refresh_rate = static_cast<uint32_t>(std::lround(safe_hz));
                    }
                    d.supported_resolutions.push_back(DisplayModeInfo{
                        static_cast<double>(w), static_cast<double>(h), is_preferred, safe_scale});
                  }
                  g_variant_unref(mode);
                }
              }
              if (modes != nullptr) g_variant_unref(modes);
              if (d.supported_resolutions.empty()) {
                d.supported_resolutions.push_back(DisplayModeInfo{1920.0, 1080.0, true, 1.0});
              }
              if (connector != nullptr) {
                if (const auto lit = logical_by_connector.find(std::string(connector));
                    lit != logical_by_connector.end()) {
                  d.coord_x = lit->second.x;
                  d.coord_y = lit->second.y;
                  d.rotate_deg = lit->second.rotate_deg;
                  d.primary = lit->second.primary;
                  if (d.current_resolution_index < d.supported_resolutions.size()) {
                    d.supported_resolutions[d.current_resolution_index].scale = lit->second.scale;
                  }
                }
              }
              if (d.primary) any_primary = true;
              g_variant_unref(spec);
              g_variant_unref(mon);
              displays.push_back(std::move(d));
            }
            if (!displays.empty() && !any_primary) {
              displays[0].primary = true;
            }
          }
          if (monitors != nullptr) g_variant_unref(monitors);
        }
        g_variant_unref(res);
      }
      g_object_unref(bus);
    }

    // Multi-compositor Wayland fallback chain: Hyprland -> Sway -> KDE Plasma -> wlroots -> DRM.
    if (displays.empty()) {
      displays = ProbeWaylandCompositorDisplays();
    }

    if (displays.empty()) {
      DisplayInfo fallback{};
      fallback.type = DisplayType::kPhysical;
      fallback.primary = true;
      fallback.id = MakeCaptureObjectId(1u, DisplayType::kPhysical);
      fallback.name = "Wayland ScreenCast Display";
      fallback.supported_resolutions.push_back(DisplayModeInfo{1920.0, 1080.0, true, 1.0});
      fallback.refresh_rate = 60;
      displays.push_back(std::move(fallback));
    }
    return displays;
  }

  bool StartCapture(uint64_t object_id, double width, double height, int32_t fps,
                    FrameCallback on_frame, ErrorStoppedCallback on_error_stopped,
                    SizeChangeCallback on_size_change) override {
    if (!std::isfinite(width) || !std::isfinite(height) || width <= 0.0 || height <= 0.0 ||
        width > static_cast<double>(kMaxSupportedDim) ||
        height > static_cast<double>(kMaxSupportedDim) || fps <= 0) {
      return false;
    }
    StopCapture(object_id);

    uint64_t start_stop_all_epoch = 0;
    uint64_t start_id_epoch = 0;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      start_stop_all_epoch = stop_all_epoch_;
      start_id_epoch = per_id_stop_epoch_[object_id];
    }

    auto ctx = std::make_unique<StreamContext>();
    ctx->object_id = object_id;
    ctx->target_width = static_cast<uint32_t>(std::lround(width));
    ctx->target_height = static_cast<uint32_t>(std::lround(height));
    ctx->target_fps = fps + kCaptureFpsHeadroom;
    ctx->on_frame = std::move(on_frame);
    ctx->on_error_stopped = std::move(on_error_stopped);
    ctx->on_size_change = std::move(on_size_change);

    // Negotiate xdg-desktop-portal ScreenCast v5 session with persist_mode = 2 (ADR-0003 §4.3).
    uint32_t pw_node_id = 0;
    int pw_fd = -1;
    std::string session_handle;
    std::shared_ptr<PortalBusHolder> portal_bus;
    uint32_t negotiated_cursor_mode = kPortalCursorEmbedded;
    if (!OpenPortalStream(object_id, start_stop_all_epoch, start_id_epoch, &pw_fd, &pw_node_id,
                          &session_handle, &portal_bus, &negotiated_cursor_mode)) {
      OPENPICO_LOG_WARN("PortalPipeWireCapture: ScreenCast portal unavailable or cancelled");
      return false;
    }

    ctx->portal_bus = std::move(portal_bus);
    ctx->portal_session_handle = std::move(session_handle);
    ctx->cursor_mode = negotiated_cursor_mode;
    ctx->show_cursor = show_cursor_;
    ctx->pw_fd = pw_fd;

    if (IsStartAborted(object_id, start_stop_all_epoch, start_id_epoch)) {
      DestroyStream(std::move(ctx));
      return false;
    }

    ctx->loop = pw_thread_loop_new("openpico-pw-capture", nullptr);
    if (ctx->loop == nullptr) {
      DestroyStream(std::move(ctx));
      return false;
    }

    ctx->context = pw_context_new(pw_thread_loop_get_loop(ctx->loop), nullptr, 0);
    if (ctx->context == nullptr) {
      DestroyStream(std::move(ctx));
      return false;
    }

    ctx->core = pw_context_connect_fd(ctx->context, pw_fd, nullptr, 0);
    if (ctx->core == nullptr) {
      DestroyStream(std::move(ctx));
      return false;
    }
    ctx->pw_fd = -1;  // Owned by pw_core now.

    static const pw_stream_events kStreamEvents = []() noexcept {
      pw_stream_events ev{};
      ev.version = PW_VERSION_STREAM_EVENTS;
      ev.state_changed = &PortalPipeWireCapture::OnStreamStateChanged;
      ev.param_changed = &PortalPipeWireCapture::OnStreamParamChanged;
      ev.process = &PortalPipeWireCapture::OnStreamProcess;
      return ev;
    }();

    pw_properties* props = pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Video", PW_KEY_MEDIA_CATEGORY, "Capture", PW_KEY_MEDIA_ROLE, "Screen",
        nullptr);
    ctx->stream = pw_stream_new(ctx->core, "openpico-screencast", props);
    if (ctx->stream == nullptr) {
      DestroyStream(std::move(ctx));
      return false;
    }
    OPENPICO_PW_DIAG_PUSH
    pw_stream_add_listener(ctx->stream, &ctx->stream_listener, &kStreamEvents, ctx.get());

    uint8_t pod_buf[1024];
    spa_pod_builder b = SPA_POD_BUILDER_INIT(pod_buf, sizeof(pod_buf));
    const spa_rectangle def_size = SPA_RECTANGLE(ctx->target_width, ctx->target_height);
    const spa_rectangle min_size = SPA_RECTANGLE(1, 1);
    // Allow portrait 4K (2160x3840) and landscape 5K (5760x3240) without height clipping.
    const spa_rectangle max_size = SPA_RECTANGLE(kCaptureMaxDimension, kCaptureMaxDimension);
    const spa_fraction def_fps = SPA_FRACTION(static_cast<uint32_t>(ctx->target_fps), 1);
    const spa_fraction min_fps = SPA_FRACTION(0, 1);
    const spa_fraction max_fps = SPA_FRACTION(240, 1);

    // Omit SPA_FORMAT_VIDEO_modifier so GNOME Mutter negotiates CPU-accessible linear MemFd
    // buffers on NVIDIA/AMD GPUs instead of vendor-tiled DMA-BUF modifiers. Advertise both
    // 8-bit SDR formats and 10-bit 2:10:10:10 HDR formats (ABGR/xBGR/ARGB/xRGB_210LE).
    const spa_pod* params[1];
    params[0] = static_cast<const spa_pod*>(spa_pod_builder_add_object(
        &b, SPA_TYPE_OBJECT_Format, SPA_PARAM_EnumFormat, SPA_FORMAT_mediaType,
        SPA_POD_Id(SPA_MEDIA_TYPE_video), SPA_FORMAT_mediaSubtype,
        SPA_POD_Id(SPA_MEDIA_SUBTYPE_raw), SPA_FORMAT_VIDEO_format,
        SPA_POD_CHOICE_ENUM_Id(9, SPA_VIDEO_FORMAT_BGRx, SPA_VIDEO_FORMAT_BGRx,
                               SPA_VIDEO_FORMAT_BGRA, SPA_VIDEO_FORMAT_RGBx,
                               SPA_VIDEO_FORMAT_RGBA, SPA_VIDEO_FORMAT_ABGR_210LE,
                               SPA_VIDEO_FORMAT_xBGR_210LE, SPA_VIDEO_FORMAT_ARGB_210LE,
                               SPA_VIDEO_FORMAT_xRGB_210LE),
        SPA_FORMAT_VIDEO_size, SPA_POD_CHOICE_RANGE_Rectangle(&def_size, &min_size, &max_size),
        SPA_FORMAT_VIDEO_framerate, SPA_POD_CHOICE_RANGE_Fraction(&def_fps, &min_fps, &max_fps)));
    OPENPICO_PW_DIAG_POP

    if (IsStartAborted(object_id, start_stop_all_epoch, start_id_epoch)) {
      DestroyStream(std::move(ctx));
      return false;
    }

    const int conn_res = pw_stream_connect(
        ctx->stream, PW_DIRECTION_INPUT, pw_node_id,
        static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT | PW_STREAM_FLAG_MAP_BUFFERS),
        params, 1);
    if (conn_res < 0 || pw_thread_loop_start(ctx->loop) < 0) {
      OPENPICO_LOG_WARN("PortalPipeWireCapture: pw_stream_connect/start failed (rc={})", conn_res);
      DestroyStream(std::move(ctx));
      return false;
    }

    const uint32_t started_w = ctx->target_width;
    const uint32_t started_h = ctx->target_height;
    const int32_t started_fps = ctx->target_fps;
    const uint32_t started_cursor = ctx->cursor_mode;

    std::unique_ptr<StreamContext> replaced;
    bool aborted = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stop_all_epoch_ != start_stop_all_epoch ||
          per_id_stop_epoch_[object_id] != start_id_epoch) {
        aborted = true;
      } else {
        if (auto it = streams_.find(object_id); it != streams_.end()) {
          replaced = std::move(it->second);
          streams_.erase(it);
        }
        streams_[object_id] = std::move(ctx);
      }
    }
    if (replaced != nullptr) {
      DestroyStream(std::move(replaced));
    }
    if (aborted) {
      DestroyStream(std::move(ctx));
      return false;
    }

    OPENPICO_LOG_INFO(
        "PortalPipeWireCapture: started stream object_id={} node={} target={}x{}@{}fps cursor={}",
        object_id, pw_node_id, started_w, started_h, started_fps, started_cursor);
    return true;
  }

  void StopCapture(uint64_t object_id) override {
    std::vector<std::shared_ptr<PortalWaitCancelHandle>> waiters;
    std::unique_ptr<StreamContext> ctx;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      ++per_id_stop_epoch_[object_id];
      for (const auto& [wid, entry] : active_waiters_) {
        (void)wid;
        if (entry.first == object_id && entry.second != nullptr) {
          waiters.push_back(entry.second);
        }
      }
      if (const auto it = streams_.find(object_id); it != streams_.end()) {
        ctx = std::move(it->second);
        streams_.erase(it);
      }
    }
    for (const auto& waiter : waiters) {
      waiter->Cancel();
    }
    DestroyStream(std::move(ctx));
  }

  void StopAll() override {
    std::vector<std::shared_ptr<PortalWaitCancelHandle>> waiters;
    std::unordered_map<uint64_t, std::unique_ptr<StreamContext>> all;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      ++stop_all_epoch_;
      waiters.reserve(active_waiters_.size());
      for (const auto& [wid, entry] : active_waiters_) {
        (void)wid;
        if (entry.second != nullptr) waiters.push_back(entry.second);
      }
      all.swap(streams_);
    }
    for (const auto& w : waiters) {
      w->Cancel();
    }
    for (auto& [id, ctx] : all) {
      (void)id;
      DestroyStream(std::move(ctx));
    }
  }

  void SetShowCursor(bool show) override {
    show_cursor_->store(show, std::memory_order_release);
  }

  void RequestPermission(bool reset) override {
    if (reset) {
      ClearAllPortalRestoreTokens(DefaultPortalTokenFilePath());
    }
  }

 private:
  struct StreamContext {
    uint64_t object_id = 0;
    uint32_t target_width = 1920;
    uint32_t target_height = 1080;
    int32_t target_fps = 65;
    uint32_t cursor_mode = kPortalCursorEmbedded;
    uint32_t ring_index = 0;
    uint32_t frame_counter = 0;
    int64_t last_emit_us = 0;
    uint64_t unmapped_drop_count = 0;
    bool was_streaming = false;
    bool error_notified = false;
    std::atomic<bool> stopping{false};
    std::shared_ptr<std::atomic<bool>> show_cursor;
    std::shared_ptr<PortalBusHolder> portal_bus;
    std::string portal_session_handle;
    int pw_fd = -1;
    pw_thread_loop* loop = nullptr;
    pw_context* context = nullptr;
    pw_core* core = nullptr;
    pw_stream* stream = nullptr;
    spa_hook stream_listener{};
    spa_video_info_raw video_info{};
    CapturedFrame reusable_frame{};
    BgraResizeScratch resize_scratch{};
    uint32_t cached_cursor_id = 0;
    uint32_t cached_cursor_w = 0;
    uint32_t cached_cursor_h = 0;
    uint32_t cached_cursor_stride = 0;
    PixelFormat32 cached_cursor_fmt = PixelFormat32::kBgra;
    std::vector<uint8_t> cached_cursor_pixels;
    FrameCallback on_frame;
    ErrorStoppedCallback on_error_stopped;
    SizeChangeCallback on_size_change;

    void CleanupResources() {
      stopping.store(true, std::memory_order_release);
      if (loop != nullptr) {
        if (pw_thread_loop_in_thread(loop)) {
          // Safety guard: never self-lock/self-join pw_thread_loop from inside its own thread.
          OPENPICO_LOG_WARN(
              "PortalPipeWireCapture: StreamContext destroyed directly on PipeWire loop thread");
          return;
        }
        if (stream != nullptr) {
          pw_thread_loop_lock(loop);
          (void)pw_stream_disconnect(stream);
          pw_thread_loop_unlock(loop);
        }
        pw_thread_loop_stop(loop);
      }
      if (stream != nullptr) {
        pw_stream_destroy(stream);
        stream = nullptr;
      }
      if (core != nullptr) {
        pw_core_disconnect(core);
        core = nullptr;
      }
      if (context != nullptr) {
        pw_context_destroy(context);
        context = nullptr;
      }
      if (loop != nullptr) {
        pw_thread_loop_destroy(loop);
        loop = nullptr;
      }
      if (pw_fd >= 0) {
        ::close(pw_fd);
        pw_fd = -1;
      }
      if (!portal_session_handle.empty()) {
        const std::string handle = std::move(portal_session_handle);
        portal_session_handle.clear();
        ClosePortalSession(portal_bus != nullptr ? portal_bus->bus : nullptr, handle);
      }
      portal_bus.reset();
    }

    ~StreamContext() { CleanupResources(); }
  };

  bool IsStartAborted(uint64_t object_id, uint64_t start_stop_all_epoch,
                      uint64_t start_id_epoch) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (stop_all_epoch_ != start_stop_all_epoch) return true;
    const auto it = per_id_stop_epoch_.find(object_id);
    const uint64_t cur_id_epoch = it != per_id_stop_epoch_.end() ? it->second : 0u;
    return cur_id_epoch != start_id_epoch;
  }

  static void DestroyStream(std::unique_ptr<StreamContext> ctx) {
    if (ctx == nullptr) return;
    ctx->stopping.store(true, std::memory_order_release);
    if (ctx->loop != nullptr && pw_thread_loop_in_thread(ctx->loop)) {
      // Self-join guard: if a callback synchronously invokes StopCapture() from inside the
      // PipeWire thread loop, defer lock+stop+destroy to a short reaper thread so the loop
      // exits its callback cleanly without deadlocking or self-joining.
      auto holder = std::make_shared<std::unique_ptr<StreamContext>>(std::move(ctx));
      std::thread([holder]() { DestroyStream(std::move(*holder)); }).detach();
      return;
    }
    ctx->CleanupResources();
  }

  static void OnStreamStateChanged(void* userdata, pw_stream_state /*old_state*/,
                                   pw_stream_state state, const char* error) {
    auto* ctx = static_cast<StreamContext*>(userdata);
    if (ctx == nullptr || ctx->stopping.load(std::memory_order_acquire)) return;
    if (state == PW_STREAM_STATE_STREAMING) {
      ctx->was_streaming = true;
      return;
    }
    const bool unexpected_disconnect =
        (state == PW_STREAM_STATE_UNCONNECTED && ctx->was_streaming);
    if ((state == PW_STREAM_STATE_ERROR || unexpected_disconnect) && !ctx->error_notified) {
      ctx->error_notified = true;
      OPENPICO_LOG_WARN("PortalPipeWireCapture: stream {} stopped ({}: {})", ctx->object_id,
                        state == PW_STREAM_STATE_ERROR ? "error" : "portal-disconnected",
                        error != nullptr ? error : "none");
      if (ctx->on_error_stopped) {
        ctx->on_error_stopped(ctx->object_id);
      }
    }
  }

  static void OnStreamParamChanged(void* userdata, uint32_t id, const spa_pod* param) {
    if (param == nullptr || id != SPA_PARAM_Format) return;
    auto* ctx = static_cast<StreamContext*>(userdata);
    if (ctx == nullptr || ctx->stopping.load(std::memory_order_acquire)) return;

    if (spa_format_video_raw_parse(param, &ctx->video_info) < 0) return;

    const uint32_t w = ctx->video_info.size.width;
    const uint32_t h = ctx->video_info.size.height;
    if (w == 0 || h == 0 || w > kMaxSupportedDim || h > kMaxSupportedDim) {
      OPENPICO_LOG_WARN("PortalPipeWireCapture: rejecting out-of-range stream size {}x{}", w, h);
      return;
    }

    const uint64_t stride64 = static_cast<uint64_t>(w) * 4ULL;
    const uint64_t size64 = stride64 * static_cast<uint64_t>(h);
    if (stride64 > static_cast<uint64_t>(std::numeric_limits<int32_t>::max()) ||
        size64 > static_cast<uint64_t>(std::numeric_limits<int32_t>::max())) {
      OPENPICO_LOG_WARN("PortalPipeWireCapture: rejecting overflowing stream buffer {}x{}", w, h);
      return;
    }

    OPENPICO_LOG_INFO("PortalPipeWireCapture: negotiated {}x{} fmt={} modifier={:#x}", w, h,
                      static_cast<uint32_t>(ctx->video_info.format), ctx->video_info.modifier);

    // Respond with SPA_PARAM_Buffers preferring CPU-accessible linear MemFd / MemPtr
    // so both NVENC (CPU BGRA upload) and VA-API receive crisp linear BGRA frames without
    // tiled GPU modifier issues.
    const int32_t stride = static_cast<int32_t>(stride64);
    const int32_t size = static_cast<int32_t>(size64);
    const int32_t data_types = (1 << SPA_DATA_MemFd) | (1 << SPA_DATA_MemPtr);

    uint8_t pod_buf[1024];
    OPENPICO_PW_DIAG_PUSH
    spa_pod_builder b = SPA_POD_BUILDER_INIT(pod_buf, sizeof(pod_buf));
    const spa_pod* update_params[2];
    update_params[0] = static_cast<const spa_pod*>(spa_pod_builder_add_object(
        &b, SPA_TYPE_OBJECT_ParamBuffers, SPA_PARAM_Buffers, SPA_PARAM_BUFFERS_buffers,
        SPA_POD_CHOICE_RANGE_Int(4, 2, 8), SPA_PARAM_BUFFERS_blocks, SPA_POD_Int(1),
        SPA_PARAM_BUFFERS_size, SPA_POD_Int(size), SPA_PARAM_BUFFERS_stride, SPA_POD_Int(stride),
        SPA_PARAM_BUFFERS_align, SPA_POD_Int(16), SPA_PARAM_BUFFERS_dataType,
        SPA_POD_Int(data_types)));
    const int32_t cursor_min = static_cast<int32_t>(sizeof(spa_meta_cursor));
    const int32_t cursor_def = static_cast<int32_t>(sizeof(spa_meta_cursor) +
                                                    sizeof(spa_meta_bitmap) + 128u * 128u * 4u);
    const int32_t cursor_max = static_cast<int32_t>(sizeof(spa_meta_cursor) +
                                                    sizeof(spa_meta_bitmap) + 256u * 256u * 4u);
    update_params[1] = static_cast<const spa_pod*>(spa_pod_builder_add_object(
        &b, SPA_TYPE_OBJECT_ParamMeta, SPA_PARAM_Meta, SPA_PARAM_META_type,
        SPA_POD_Id(SPA_META_Cursor), SPA_PARAM_META_size,
        SPA_POD_CHOICE_RANGE_Int(cursor_def, cursor_min, cursor_max)));
    OPENPICO_PW_DIAG_POP
    (void)pw_stream_update_params(ctx->stream, update_params, 2);

    if (ctx->on_size_change) {
      ctx->on_size_change(static_cast<double>(w), static_cast<double>(h), ctx->object_id);
    }
  }

  static void OnStreamProcess(void* userdata) {
    auto* ctx = static_cast<StreamContext*>(userdata);
    if (ctx == nullptr) return;

    // Drain any queued older buffers so we always encode the freshest frame (minimal latency).
    pw_buffer* pw_buf = nullptr;
    while (true) {
      pw_buffer* next = pw_stream_dequeue_buffer(ctx->stream);
      if (next == nullptr) break;
      if (pw_buf != nullptr) {
        pw_stream_queue_buffer(ctx->stream, pw_buf);
      }
      pw_buf = next;
    }
    if (pw_buf == nullptr) return;

    if (ctx->stopping.load(std::memory_order_acquire) || !ctx->on_frame) {
      pw_stream_queue_buffer(ctx->stream, pw_buf);
      return;
    }

    // Monotonic frame pacing: avoid burning CPU/IPC above target_fps on 120/160/240 Hz monitors.
    const int64_t now_us = base::TimestampUs();
    const int64_t min_interval_us = static_cast<int64_t>(
        (1000000.0 / static_cast<double>(std::max<int32_t>(1, ctx->target_fps))) * 0.85);
    if (ctx->last_emit_us > 0 && (now_us - ctx->last_emit_us) < min_interval_us) {
      pw_stream_queue_buffer(ctx->stream, pw_buf);
      return;
    }

    spa_buffer* spa_buf = pw_buf->buffer;
    if (spa_buf != nullptr && spa_buf->n_datas > 0) {
      const spa_data& d = spa_buf->datas[0];
      if (d.chunk != nullptr &&
          (static_cast<uint32_t>(d.chunk->flags) & SPA_CHUNK_FLAG_CORRUPTED) != 0u) {
        pw_stream_queue_buffer(ctx->stream, pw_buf);
        return;
      }

      const uint32_t src_w =
          ctx->video_info.size.width > 0 ? ctx->video_info.size.width : ctx->target_width;
      const uint32_t src_h =
          ctx->video_info.size.height > 0 ? ctx->video_info.size.height : ctx->target_height;
      const uint32_t out_w = ctx->target_width > 0 ? ctx->target_width : src_w;
      const uint32_t out_h = ctx->target_height > 0 ? ctx->target_height : src_h;
      const bool dims_valid = src_w > 0u && src_h > 0u && out_w > 0u && out_h > 0u &&
                              src_w <= kMaxSupportedDim && src_h <= kMaxSupportedDim &&
                              out_w <= kMaxSupportedDim && out_h <= kMaxSupportedDim;
      const uint64_t min_src_stride = static_cast<uint64_t>(src_w) * 4ULL;
      const uint32_t src_stride = (d.chunk != nullptr && d.chunk->stride > 0)
                                      ? static_cast<uint32_t>(d.chunk->stride)
                                      : (dims_valid ? static_cast<uint32_t>(min_src_stride) : 0u);
      const PixelFormat32 pix_fmt = MapSpaVideoFormat(ctx->video_info.format);
      const bool is_hdr = IsHdr10BitFormat(pix_fmt);

      // Reuse persistent StreamContext frame & LUT buffers for zero per-frame heap allocation.
      CapturedFrame& frame = ctx->reusable_frame;
      frame.object_id = ctx->object_id;
      frame.timestamp_ms = now_us / 1000;
      frame.drm_fourcc = kDrmFormatArgb8888;
      frame.drm_modifier = 0;
      frame.is_hdr = is_hdr;
      frame.borrowed_src_pixels = nullptr;
      frame.borrowed_src_width = 0u;
      frame.borrowed_src_height = 0u;
      frame.borrowed_src_stride = 0u;
      frame.borrowed_src_format = 0u;
      frame.cursor_style.reset();

      // Extract SPA_META_Cursor metadata first (with full meta->size bounds checking) so we know
      // whether OS cursor compositing is needed before touching the pixel payload.
      bool need_cursor_composite = false;
      int32_t cursor_pos_x = 0;
      int32_t cursor_pos_y = 0;
      int32_t cursor_hot_x = 0;
      int32_t cursor_hot_y = 0;
      if (spa_meta* cursor_meta = spa_buffer_find_meta(spa_buf, SPA_META_Cursor);
          cursor_meta != nullptr && cursor_meta->data != nullptr &&
          cursor_meta->size >= sizeof(spa_meta_cursor)) {
        const auto* cursor = static_cast<const spa_meta_cursor*>(cursor_meta->data);
        if (spa_meta_cursor_is_valid(cursor)) {
          frame.cursor_style = MouseCursorStyle::kArrow;
          if (cursor->bitmap_offset >= sizeof(spa_meta_cursor) &&
              cursor->bitmap_offset <= cursor_meta->size &&
              (cursor_meta->size - cursor->bitmap_offset) >= sizeof(spa_meta_bitmap)) {
            const auto* bmp = SPA_MEMBER(cursor, cursor->bitmap_offset, const spa_meta_bitmap);
            size_t bbytes = 0;
            if (bmp != nullptr && (bmp->size.width == 0u || bmp->size.height == 0u)) {
              ctx->cached_cursor_pixels.clear();
              ctx->cached_cursor_id = 0u;
            } else if (bmp != nullptr && spa_meta_bitmap_is_valid(bmp) &&
                       ValidateCursorBitmapMetaBounds(cursor_meta->size, sizeof(spa_meta_cursor),
                                                      cursor->bitmap_offset,
                                                      sizeof(spa_meta_bitmap), bmp->offset,
                                                      bmp->size.width, bmp->size.height,
                                                      bmp->stride, &bbytes)) {
              const auto* bdata = SPA_MEMBER(bmp, bmp->offset, const uint8_t);
              ctx->cached_cursor_id = cursor->id;
              ctx->cached_cursor_w = bmp->size.width;
              ctx->cached_cursor_h = bmp->size.height;
              ctx->cached_cursor_stride = static_cast<uint32_t>(bmp->stride);
              ctx->cached_cursor_fmt = MapSpaVideoFormat(bmp->format);
              ctx->cached_cursor_pixels.assign(bdata, bdata + bbytes);
            }
          }
          const bool want_cursor =
              ctx->show_cursor == nullptr || ctx->show_cursor->load(std::memory_order_acquire);
          if (ctx->cursor_mode == kPortalCursorMetadata && want_cursor &&
              !ctx->cached_cursor_pixels.empty() && cursor->id == ctx->cached_cursor_id) {
            need_cursor_composite = true;
            cursor_pos_x = cursor->position.x;
            cursor_pos_y = cursor->position.y;
            cursor_hot_x = cursor->hotspot.x;
            cursor_hot_y = cursor->hotspot.y;
          }
        }
      }

      bool have_frame_data = false;
      if (dims_valid && d.data != nullptr && d.chunk != nullptr && d.chunk->size > 0 &&
          d.chunk->offset <= d.maxsize && d.chunk->size <= (d.maxsize - d.chunk->offset)) {
        const uint64_t needed = static_cast<uint64_t>(src_stride) * static_cast<uint64_t>(src_h);
        if (static_cast<uint64_t>(src_stride) >= min_src_stride &&
            needed <= static_cast<uint64_t>(d.chunk->size)) {
          const auto* base_ptr = static_cast<const uint8_t*>(d.data) + d.chunk->offset;
          if (!need_cursor_composite && !is_hdr) {
            // Single-pass zero-intermediate-copy path (100% of active HMD control on 8-bit):
            // expose the mapped PipeWire buffer directly so bridges convert/resize into SHM.
            frame.bgra_pixels.clear();
            frame.width = out_w;
            frame.height = out_h;
            frame.stride = out_w * 4u;
            frame.image.type = common::GraphicsImageType::kInvalid;
            frame.image.handle = 0;
            frame.borrowed_src_pixels = base_ptr;
            frame.borrowed_src_width = src_w;
            frame.borrowed_src_height = src_h;
            frame.borrowed_src_stride = src_stride;
            frame.borrowed_src_format = static_cast<uint32_t>(pix_fmt);
            have_frame_data = true;
          } else if (ConvertAndResizeToBgra(base_ptr, src_w, src_h, src_stride, pix_fmt, out_w,
                                            out_h, &frame.bgra_pixels, &ctx->resize_scratch)) {
            frame.width = out_w;
            frame.height = out_h;
            frame.stride = out_w * 4u;
            frame.image.type = common::GraphicsImageType::kInvalid;
            frame.image.handle = 0;
            if (need_cursor_composite) {
              (void)CompositeCursorBitmapToBgra(
                  ctx->cached_cursor_pixels.data(), ctx->cached_cursor_w, ctx->cached_cursor_h,
                  ctx->cached_cursor_stride, ctx->cached_cursor_fmt, cursor_pos_x, cursor_pos_y,
                  cursor_hot_x, cursor_hot_y, src_w, src_h, frame.width, frame.height,
                  &frame.bgra_pixels);
            } else if (is_hdr) {
              // Dual-path 10-bit HDR handoff: 8-bit consumers use bgra_pixels (BGRA8888 fallback)
              // while 10-bit HDR10 NVENC/VA-API pipelines consume raw 2:10:10:10 pixels directly.
              frame.borrowed_src_pixels = base_ptr;
              frame.borrowed_src_width = src_w;
              frame.borrowed_src_height = src_h;
              frame.borrowed_src_stride = src_stride;
              frame.borrowed_src_format = static_cast<uint32_t>(pix_fmt);
            }
            have_frame_data = true;
          }
        }
      } else if (dims_valid && d.type == SPA_DATA_DmaBuf && d.fd >= 0 &&
                 ctx->video_info.modifier == 0u && src_w == out_w && src_h == out_h &&
                 static_cast<uint64_t>(src_stride) >= min_src_stride &&
                 (pix_fmt == PixelFormat32::kBgra || pix_fmt == PixelFormat32::kBgrx || is_hdr)) {
        frame.bgra_pixels.clear();
        frame.width = src_w;
        frame.height = src_h;
        frame.stride = src_stride;
        frame.drm_fourcc = PixelFormat32ToDrmFourcc(pix_fmt);
        frame.is_hdr = is_hdr;
        frame.image.type = common::GraphicsImageType::kVulkanMemoryFd;
        frame.image.handle = static_cast<uint64_t>(d.fd);
        have_frame_data = true;
      }

      if (have_frame_data) {
        ctx->last_emit_us = now_us;
        frame.frame_index = ++ctx->frame_counter;
        frame.ring_slot = ctx->ring_index;
        ctx->ring_index = (ctx->ring_index + 1u) % kCaptureFrameRingSlots;
        ctx->on_frame(frame);
        // Never retain a borrowed pointer past pw_stream_queue_buffer().
        frame.borrowed_src_pixels = nullptr;
        frame.borrowed_src_width = 0u;
        frame.borrowed_src_height = 0u;
        frame.borrowed_src_stride = 0u;
        frame.borrowed_src_format = 0u;
      } else {
        const uint64_t drops = ++ctx->unmapped_drop_count;
        if (drops <= 5u || (drops % 60u) == 0u) {
          OPENPICO_LOG_WARN(
              "PortalPipeWireCapture: dropped unmappable frame #{} (type={} fd={} data={} "
              "modifier={:#x} src={}x{} dst={}x{})",
              drops, static_cast<uint32_t>(d.type), d.fd, d.data != nullptr ? "yes" : "null",
              ctx->video_info.modifier, src_w, src_h, out_w, out_h);
        }
      }
    }
    pw_stream_queue_buffer(ctx->stream, pw_buf);
  }

  bool CallPortalRequest(GDBusConnection* bus, uint64_t object_id, uint64_t start_stop_all_epoch,
                         uint64_t start_id_epoch, const char* method_name, GVariant* params,
                         const std::string& expected_req_path, uint32_t timeout_ms,
                         uint32_t* out_response_code, GVariant** out_results,
                         bool* out_cancelled = nullptr) {
    if (out_cancelled != nullptr) *out_cancelled = false;
    GMainContext* main_ctx = g_main_context_new();
    GMainLoop* loop = g_main_loop_new(main_ctx, FALSE);
    GCancellable* cancellable = g_cancellable_new();
    g_main_context_push_thread_default(main_ctx);

    auto cancel_handle = std::make_shared<PortalWaitCancelHandle>();
    {
      std::lock_guard<std::mutex> lock(cancel_handle->mutex);
      cancel_handle->context = main_ctx;
      cancel_handle->loop = loop;
      cancel_handle->cancellable = cancellable;
    }

    uint64_t waiter_id = 0;
    bool aborted_before_wait = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (stop_all_epoch_ != start_stop_all_epoch ||
          per_id_stop_epoch_[object_id] != start_id_epoch) {
        aborted_before_wait = true;
      } else {
        waiter_id = ++next_waiter_id_;
        active_waiters_[waiter_id] = {object_id, cancel_handle};
      }
    }
    if (aborted_before_wait) {
      if (params != nullptr && g_variant_is_floating(params)) {
        g_variant_unref(g_variant_ref_sink(params));
      }
      if (out_cancelled != nullptr) *out_cancelled = true;
      {
        std::lock_guard<std::mutex> lock(cancel_handle->mutex);
        cancel_handle->context = nullptr;
        cancel_handle->loop = nullptr;
        cancel_handle->cancellable = nullptr;
      }
      g_main_context_pop_thread_default(main_ctx);
      g_object_unref(cancellable);
      g_main_loop_unref(loop);
      g_main_context_unref(main_ctx);
      return false;
    }

    PortalRequestState state{};
    state.loop = loop;

    // Subscribe BEFORE issuing the D-Bus call to avoid missing fast cached Response signals.
    guint sub_id = g_dbus_connection_signal_subscribe(
        bus, "org.freedesktop.portal.Desktop", "org.freedesktop.portal.Request", "Response",
        expected_req_path.c_str(), nullptr, G_DBUS_SIGNAL_FLAGS_NONE, &OnPortalRequestResponse,
        &state, nullptr);

    GError* err = nullptr;
    GVariant* reply = g_dbus_connection_call_sync(
        bus, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
        "org.freedesktop.portal.ScreenCast", method_name, params, G_VARIANT_TYPE("(o)"),
        G_DBUS_CALL_FLAGS_NONE, static_cast<gint>(kPortalFastTimeoutMs), cancellable, &err);

    bool ok = false;
    bool was_cancelled = false;
    if (err != nullptr || reply == nullptr) {
      if (err != nullptr) {
        was_cancelled = g_error_matches(err, G_IO_ERROR, G_IO_ERROR_CANCELLED) != FALSE;
        if (!was_cancelled) {
          OPENPICO_LOG_WARN("PortalPipeWireCapture: {} failed: {}", method_name, err->message);
        }
        g_error_free(err);
      }
    } else {
      const gchar* actual_path = nullptr;
      g_variant_get(reply, "(&o)", &actual_path);
      if (actual_path != nullptr && expected_req_path != actual_path && !state.got_response) {
        g_dbus_connection_signal_unsubscribe(bus, sub_id);
        sub_id = g_dbus_connection_signal_subscribe(
            bus, "org.freedesktop.portal.Desktop", "org.freedesktop.portal.Request", "Response",
            actual_path, nullptr, G_DBUS_SIGNAL_FLAGS_NONE, &OnPortalRequestResponse, &state,
            nullptr);
      }
      g_variant_unref(reply);

      bool already_cancelled = false;
      {
        std::lock_guard<std::mutex> lock(cancel_handle->mutex);
        already_cancelled = cancel_handle->cancelled;
      }
      if (!state.got_response && !already_cancelled) {
        GSource* timeout_src = g_timeout_source_new(timeout_ms);
        g_source_set_callback(timeout_src, &OnPortalRequestTimeout, &state, nullptr);
        g_source_attach(timeout_src, main_ctx);
        g_main_loop_run(loop);
        g_source_destroy(timeout_src);
        g_source_unref(timeout_src);
      }

      {
        std::lock_guard<std::mutex> lock(cancel_handle->mutex);
        was_cancelled = cancel_handle->cancelled;
      }

      if (state.got_response && !was_cancelled) {
        if (out_response_code != nullptr) *out_response_code = state.response_code;
        if (out_results != nullptr) {
          *out_results = state.results;
          state.results = nullptr;  // Transfer ownership to caller
        }
        ok = true;
      } else if (state.timed_out) {
        OPENPICO_LOG_WARN("PortalPipeWireCapture: {} timed out after {} ms", method_name,
                          timeout_ms);
      }
    }

    if (out_cancelled != nullptr) {
      *out_cancelled = was_cancelled || IsStartAborted(object_id, start_stop_all_epoch,
                                                       start_id_epoch);
    }

    if (sub_id != 0u) {
      g_dbus_connection_signal_unsubscribe(bus, sub_id);
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      active_waiters_.erase(waiter_id);
    }
    {
      std::lock_guard<std::mutex> lock(cancel_handle->mutex);
      cancel_handle->context = nullptr;
      cancel_handle->loop = nullptr;
      cancel_handle->cancellable = nullptr;
    }
    g_main_context_pop_thread_default(main_ctx);
    g_object_unref(cancellable);
    g_main_loop_unref(loop);
    g_main_context_unref(main_ctx);
    return ok;
  }

  bool OpenPortalStreamAttempt(GDBusConnection* bus, const std::string& sender, uint64_t object_id,
                               uint64_t start_stop_all_epoch, uint64_t start_id_epoch,
                               uint32_t source_types, uint32_t cursor_mode,
                               const std::filesystem::path& token_path,
                               const std::string& token_key, const std::string& generic_token_key,
                               const std::string& restore_token, int* out_fd, uint32_t* out_node_id,
                               std::string* out_session_handle, bool* out_cancelled) {
    if (out_cancelled != nullptr) *out_cancelled = false;

    // 1. CreateSession
    const std::string create_tok = MakeUniquePortalToken("openpico_create");
    const std::string sess_tok = MakeUniquePortalToken("openpico_sess");
    const std::string create_req_path =
        "/org/freedesktop/portal/desktop/request/" + sender + "/" + create_tok;

    GVariantBuilder create_opts;
    g_variant_builder_init(&create_opts, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&create_opts, "{sv}", "handle_token",
                          g_variant_new_string(create_tok.c_str()));
    g_variant_builder_add(&create_opts, "{sv}", "session_handle_token",
                          g_variant_new_string(sess_tok.c_str()));

    uint32_t resp_code = 2u;
    GVariant* results = nullptr;
    bool req_cancelled = false;
    if (!CallPortalRequest(bus, object_id, start_stop_all_epoch, start_id_epoch, "CreateSession",
                           g_variant_new("(a{sv})", &create_opts), create_req_path,
                           kPortalFastTimeoutMs, &resp_code, &results, &req_cancelled) ||
        resp_code != 0u || results == nullptr) {
      if (results != nullptr) g_variant_unref(results);
      if (out_cancelled != nullptr && req_cancelled) *out_cancelled = true;
      return false;
    }

    std::string session_handle;
    if (GVariant* sh = g_variant_lookup_value(results, "session_handle", nullptr); sh != nullptr) {
      if (g_variant_is_of_type(sh, G_VARIANT_TYPE_STRING) ||
          g_variant_is_of_type(sh, G_VARIANT_TYPE_OBJECT_PATH)) {
        session_handle = g_variant_get_string(sh, nullptr);
      }
      g_variant_unref(sh);
    }
    g_variant_unref(results);
    results = nullptr;
    if (session_handle.empty()) return false;

    // 2. SelectSources (passes saved restore_token for silent re-authorization)
    const std::string select_tok = MakeUniquePortalToken("openpico_select");
    const std::string select_req_path =
        "/org/freedesktop/portal/desktop/request/" + sender + "/" + select_tok;

    GVariantBuilder select_opts;
    g_variant_builder_init(&select_opts, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&select_opts, "{sv}", "handle_token",
                          g_variant_new_string(select_tok.c_str()));
    g_variant_builder_add(&select_opts, "{sv}", "types", g_variant_new_uint32(source_types));
    g_variant_builder_add(&select_opts, "{sv}", "multiple", g_variant_new_boolean(FALSE));
    g_variant_builder_add(&select_opts, "{sv}", "cursor_mode", g_variant_new_uint32(cursor_mode));
    g_variant_builder_add(&select_opts, "{sv}", "persist_mode",
                          g_variant_new_uint32(kPortalPersistRevoked));
    if (!restore_token.empty()) {
      g_variant_builder_add(&select_opts, "{sv}", "restore_token",
                            g_variant_new_string(restore_token.c_str()));
    }

    resp_code = 2u;
    req_cancelled = false;
    if (!CallPortalRequest(bus, object_id, start_stop_all_epoch, start_id_epoch, "SelectSources",
                           g_variant_new("(oa{sv})", session_handle.c_str(), &select_opts),
                           select_req_path, kPortalFastTimeoutMs, &resp_code, &results,
                           &req_cancelled) ||
        resp_code != 0u) {
      if (results != nullptr) g_variant_unref(results);
      if (out_cancelled != nullptr && req_cancelled) *out_cancelled = true;
      ClosePortalSession(bus, session_handle);
      return false;
    }
    if (results != nullptr) {
      g_variant_unref(results);
      results = nullptr;
    }

    // 3. Start (silent if valid restore_token; otherwise prompts desktop consent dialog)
    const std::string start_tok = MakeUniquePortalToken("openpico_start");
    const std::string start_req_path =
        "/org/freedesktop/portal/desktop/request/" + sender + "/" + start_tok;

    GVariantBuilder start_opts;
    g_variant_builder_init(&start_opts, G_VARIANT_TYPE_VARDICT);
    g_variant_builder_add(&start_opts, "{sv}", "handle_token",
                          g_variant_new_string(start_tok.c_str()));

    resp_code = 2u;
    req_cancelled = false;
    const bool start_replied = CallPortalRequest(
        bus, object_id, start_stop_all_epoch, start_id_epoch, "Start",
        g_variant_new("(osa{sv})", session_handle.c_str(), "", &start_opts), start_req_path,
        kPortalInteractiveTimeoutMs, &resp_code, &results, &req_cancelled);
    if (!start_replied || resp_code != 0u || results == nullptr) {
      if (results != nullptr) g_variant_unref(results);
      if (out_cancelled != nullptr && (req_cancelled || !start_replied || resp_code == 1u)) {
        *out_cancelled =
            req_cancelled || !start_replied || (restore_token.empty() && resp_code == 1u);
      }
      ClosePortalSession(bus, session_handle);
      return false;
    }

    // Persist updated restore_token atomically per-context & per-display for zero-prompt reuse.
    if (const gchar* new_token = nullptr;
        g_variant_lookup(results, "restore_token", "&s", &new_token) && new_token != nullptr &&
        *new_token != '\0') {
      (void)SavePortalRestoreToken(token_path, token_key, new_token);
      if (!generic_token_key.empty() && generic_token_key != token_key) {
        (void)SavePortalRestoreToken(token_path, generic_token_key, new_token);
      }
    }

    uint32_t node_id = 0;
    if (GVariant* streams = g_variant_lookup_value(results, "streams", G_VARIANT_TYPE("a(ua{sv})"));
        streams != nullptr) {
      if (g_variant_n_children(streams) > 0) {
        GVariant* first = g_variant_get_child_value(streams, 0);
        guint32 nid = 0;
        g_variant_get_child(first, 0, "u", &nid);
        node_id = static_cast<uint32_t>(nid);
        g_variant_unref(first);
      }
      g_variant_unref(streams);
    }
    g_variant_unref(results);
    results = nullptr;

    if (node_id == 0u || IsStartAborted(object_id, start_stop_all_epoch, start_id_epoch)) {
      if (out_cancelled != nullptr &&
          IsStartAborted(object_id, start_stop_all_epoch, start_id_epoch)) {
        *out_cancelled = true;
      }
      ClosePortalSession(bus, session_handle);
      return false;
    }

    // 4. OpenPipeWireRemote -> acquire PipeWire remote FD via GUnixFDList
    GVariantBuilder open_opts;
    g_variant_builder_init(&open_opts, G_VARIANT_TYPE_VARDICT);
    GUnixFDList* fd_list = nullptr;
    GError* err = nullptr;
    GVariant* open_reply = g_dbus_connection_call_with_unix_fd_list_sync(
        bus, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
        "org.freedesktop.portal.ScreenCast", "OpenPipeWireRemote",
        g_variant_new("(oa{sv})", session_handle.c_str(), &open_opts), G_VARIANT_TYPE("(h)"),
        G_DBUS_CALL_FLAGS_NONE, static_cast<gint>(kPortalFastTimeoutMs), nullptr, &fd_list, nullptr,
        &err);
    if (err != nullptr || open_reply == nullptr || fd_list == nullptr) {
      if (err != nullptr) {
        OPENPICO_LOG_WARN("PortalPipeWireCapture: OpenPipeWireRemote failed: {}", err->message);
        g_error_free(err);
      }
      if (open_reply != nullptr) g_variant_unref(open_reply);
      if (fd_list != nullptr) g_object_unref(fd_list);
      ClosePortalSession(bus, session_handle);
      return false;
    }

    gint32 fd_index = -1;
    g_variant_get(open_reply, "(h)", &fd_index);
    const int pw_fd = g_unix_fd_list_get(fd_list, fd_index, &err);
    g_variant_unref(open_reply);
    g_object_unref(fd_list);

    if (err != nullptr || pw_fd < 0) {
      if (err != nullptr) g_error_free(err);
      if (pw_fd >= 0) ::close(pw_fd);
      ClosePortalSession(bus, session_handle);
      return false;
    }

    (void)::fcntl(pw_fd, F_SETFD, FD_CLOEXEC);
    *out_fd = pw_fd;
    *out_node_id = node_id;
    *out_session_handle = std::move(session_handle);
    return true;
  }

  std::shared_ptr<PortalBusHolder> GetOrCreatePortalBus() {
    std::lock_guard<std::mutex> lock(portal_bus_mutex_);
    if (portal_bus_ != nullptr && portal_bus_->bus != nullptr &&
        !g_dbus_connection_is_closed(portal_bus_->bus)) {
      return portal_bus_;
    }

    auto holder = std::make_shared<PortalBusHolder>();
    GError* err = nullptr;
    gchar* addr = g_dbus_address_get_for_bus_sync(G_BUS_TYPE_SESSION, nullptr, &err);
    if (err != nullptr) {
      g_error_free(err);
      err = nullptr;
    }
    if (addr != nullptr) {
      const GDBusConnectionFlags flags = static_cast<GDBusConnectionFlags>(
          G_DBUS_CONNECTION_FLAGS_AUTHENTICATION_CLIENT |
          G_DBUS_CONNECTION_FLAGS_MESSAGE_BUS_CONNECTION);
      holder->bus = g_dbus_connection_new_for_address_sync(addr, flags, nullptr, nullptr, &err);
      g_free(addr);
      if (err != nullptr) {
        g_error_free(err);
        err = nullptr;
      }
      if (holder->bus != nullptr) {
        holder->is_private = true;
      }
    }
    if (holder->bus == nullptr) {
      holder->bus = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &err);
      if (err != nullptr) {
        g_error_free(err);
        err = nullptr;
      }
      if (holder->bus == nullptr) return nullptr;
    }

    // Bind this fresh portal D-Bus connection to "openpico-connect" via xdg-desktop-portal's
    // host Registry (1.18+) BEFORE any ScreenCast call so desktop-icon, autostart, systemd, and
    // terminal launches all share the exact same portal app_id and restore_token (PIT-IMPL-28).
    std::string cgroup_app_id = DetectPortalAppIdFromSelfCgroup();
    bool registered_host_app = false;
    GVariantBuilder reg_opts;
    g_variant_builder_init(&reg_opts, G_VARIANT_TYPE_VARDICT);
    GVariant* reg_reply = g_dbus_connection_call_sync(
        holder->bus, "org.freedesktop.portal.Desktop", "/org/freedesktop/portal/desktop",
        "org.freedesktop.host.portal.Registry", "Register",
        g_variant_new("(sa{sv})", kPortalDesktopAppId, &reg_opts), nullptr, G_DBUS_CALL_FLAGS_NONE,
        2000, nullptr, &err);
    if (err == nullptr) {
      registered_host_app = true;
      holder->effective_app_id = kPortalDesktopAppId;
      OPENPICO_LOG_INFO(
          "PortalPipeWireCapture: registered portal host app_id='{}' (unified restore_token)",
          holder->effective_app_id);
    } else {
      holder->effective_app_id = cgroup_app_id;
      OPENPICO_LOG_INFO(
          "PortalPipeWireCapture: portal host Registry skipped ({}); using cgroup app_id='{}'",
          err->message, holder->effective_app_id);
      g_error_free(err);
    }
    if (reg_reply != nullptr) {
      g_variant_unref(reg_reply);
    }
    (void)registered_host_app;

    portal_bus_ = holder;
    return holder;
  }

  bool OpenPortalStream(uint64_t object_id, uint64_t start_stop_all_epoch, uint64_t start_id_epoch,
                        int* out_fd, uint32_t* out_node_id, std::string* out_session_handle,
                        std::shared_ptr<PortalBusHolder>* out_portal_bus,
                        uint32_t* out_cursor_mode) {
    if (out_fd == nullptr || out_node_id == nullptr || out_session_handle == nullptr) return false;
    if (IsStartAborted(object_id, start_stop_all_epoch, start_id_epoch)) return false;

    std::shared_ptr<PortalBusHolder> portal_bus = GetOrCreatePortalBus();
    if (portal_bus == nullptr || portal_bus->bus == nullptr) return false;
    GDBusConnection* bus = portal_bus->bus;

    const std::string sender = SanitizeSenderForObjectPath(g_dbus_connection_get_unique_name(bus));
    if (sender.empty()) return false;

    const uint32_t avail_sources =
        QueryPortalUint32Property(bus, "AvailableSourceTypes", kPortalSourceMonitor);
    const uint32_t avail_cursors =
        QueryPortalUint32Property(bus, "AvailableCursorModes", kPortalCursorEmbedded);

    const bool is_virtual = (ExtractDisplayType(object_id) == DisplayType::kVirtual);
    const std::string& portal_app_id = portal_bus->effective_app_id;
    const std::string token_key = MakeScopedPortalTokenKey(portal_app_id, is_virtual, object_id);
    const std::string generic_token_key = MakeScopedPortalTokenKey(portal_app_id, is_virtual, 0u);
    const std::string legacy_specific_key = MakePortalTokenKey(is_virtual, object_id);
    const std::string legacy_generic_key = is_virtual ? "virtual" : "monitor";
    const uint32_t source_types =
        (is_virtual && (avail_sources & kPortalSourceVirtual) != 0u) ? kPortalSourceVirtual
                                                                     : kPortalSourceMonitor;
    const uint32_t cursor_mode = SelectPortalCursorMode(avail_cursors);
    if (out_cursor_mode != nullptr) *out_cursor_mode = cursor_mode;

    const std::filesystem::path token_path = DefaultPortalTokenFilePath();
    const std::string scoped_saved = LoadPortalRestoreToken(token_path, token_key);
    const std::string saved_token =
        LoadPortalRestoreTokenForContext(token_path, portal_app_id, is_virtual, object_id);
    const bool used_legacy_fallback = scoped_saved.empty() && !saved_token.empty();

    bool cancelled = false;
    bool ok = OpenPortalStreamAttempt(bus, sender, object_id, start_stop_all_epoch, start_id_epoch,
                                      source_types, cursor_mode, token_path, token_key,
                                      generic_token_key, saved_token, out_fd, out_node_id,
                                      out_session_handle, &cancelled);
    if (!ok && !saved_token.empty() && !cancelled &&
        !IsStartAborted(object_id, start_stop_all_epoch, start_id_epoch)) {
      OPENPICO_LOG_WARN(
          "PortalPipeWireCapture: saved restore_token for '{}' failed; clearing and retrying "
          "interactively",
          token_key);
      ClearPortalRestoreToken(token_path, token_key);
      ClearPortalRestoreToken(token_path, generic_token_key);
      if (used_legacy_fallback) {
        ClearPortalRestoreToken(token_path, legacy_specific_key);
        ClearPortalRestoreToken(token_path, legacy_generic_key);
      }
      ok = OpenPortalStreamAttempt(bus, sender, object_id, start_stop_all_epoch, start_id_epoch,
                                   source_types, cursor_mode, token_path, token_key,
                                   generic_token_key, "", out_fd, out_node_id, out_session_handle,
                                   &cancelled);
    }

    if (ok && out_portal_bus != nullptr) {
      *out_portal_bus = std::move(portal_bus);
    }
    return ok;
  }

  mutable std::mutex mutex_;
  std::mutex portal_bus_mutex_;
  std::shared_ptr<PortalBusHolder> portal_bus_;
  std::shared_ptr<std::atomic<bool>> show_cursor_ = std::make_shared<std::atomic<bool>>(true);
  uint64_t stop_all_epoch_ = 0;
  std::unordered_map<uint64_t, uint64_t> per_id_stop_epoch_;
  uint64_t next_waiter_id_ = 0;
  std::unordered_map<uint64_t, std::pair<uint64_t, std::shared_ptr<PortalWaitCancelHandle>>>
      active_waiters_;
  std::unordered_map<uint64_t, std::unique_ptr<StreamContext>> streams_;
};

#endif

bool IsValidPixelFormat32(PixelFormat32 fmt) noexcept {
  switch (fmt) {
    case PixelFormat32::kBgra:
    case PixelFormat32::kBgrx:
    case PixelFormat32::kRgba:
    case PixelFormat32::kRgbx:
    case PixelFormat32::kAbgr210Le:
    case PixelFormat32::kXbgr210Le:
    case PixelFormat32::kArgb210Le:
    case PixelFormat32::kXrgb210Le:
      return true;
  }
  return false;
}

}  // namespace

bool NormalizeRowMajorToBgraInto(const uint8_t* src, uint32_t width, uint32_t height,
                                 uint32_t src_stride, PixelFormat32 src_format, uint8_t* dst,
                                 uint32_t dst_stride) {
  if (src == nullptr || dst == nullptr || width == 0 || height == 0 ||
      width > kMaxSupportedDim || height > kMaxSupportedDim || !IsValidPixelFormat32(src_format)) {
    return false;
  }
  const uint64_t row_bytes64 = static_cast<uint64_t>(width) * 4ULL;
  const uint32_t eff_dst_stride =
      dst_stride == 0u ? static_cast<uint32_t>(row_bytes64) : dst_stride;
  if (static_cast<uint64_t>(src_stride) < row_bytes64 ||
      static_cast<uint64_t>(eff_dst_stride) < row_bytes64) {
    return false;
  }

  const size_t row_bytes = static_cast<size_t>(row_bytes64);
  const bool contiguous = (src_stride == row_bytes && eff_dst_stride == row_bytes);
  if (src_format == PixelFormat32::kBgra) {
    if (contiguous) {
      std::memcpy(dst, src, row_bytes * static_cast<size_t>(height));
    } else {
      for (uint32_t y = 0; y < height; ++y) {
        std::memcpy(dst + static_cast<size_t>(y) * static_cast<size_t>(eff_dst_stride),
                    src + static_cast<size_t>(y) * static_cast<size_t>(src_stride), row_bytes);
      }
    }
    return true;
  }

  auto dispatch_span = [&](const uint8_t* s_ptr, uint8_t* d_ptr, size_t pixels) noexcept {
#if OPENPICO_HAS_X86_AVX2_DISPATCH
    if (HasAvx2Runtime()) {
      switch (src_format) {
        case PixelFormat32::kBgrx:
          NormalizeRowBgrxAvx2(s_ptr, d_ptr, pixels);
          return;
        case PixelFormat32::kRgba:
          NormalizeRowRgbaAvx2<false>(s_ptr, d_ptr, pixels);
          return;
        case PixelFormat32::kRgbx:
          NormalizeRowRgbaAvx2<true>(s_ptr, d_ptr, pixels);
          return;
        case PixelFormat32::kBgra:
          std::memcpy(d_ptr, s_ptr, pixels * 4u);
          return;
        case PixelFormat32::kAbgr210Le:
        case PixelFormat32::kXbgr210Le:
        case PixelFormat32::kArgb210Le:
        case PixelFormat32::kXrgb210Le:
          break;
      }
    }
#endif
    NormalizeRowScalar(s_ptr, d_ptr, pixels, src_format);
  };

  if (contiguous) {
    dispatch_span(src, dst, static_cast<size_t>(width) * static_cast<size_t>(height));
    return true;
  }

  for (uint32_t y = 0; y < height; ++y) {
    const uint8_t* s_row = src + static_cast<size_t>(y) * static_cast<size_t>(src_stride);
    uint8_t* d_row = dst + static_cast<size_t>(y) * static_cast<size_t>(eff_dst_stride);
    dispatch_span(s_row, d_row, static_cast<size_t>(width));
  }
  return true;
}

bool NormalizeRowMajorToBgra(const uint8_t* src, uint32_t width, uint32_t height,
                             uint32_t src_stride, PixelFormat32 src_format,
                             std::vector<uint8_t>* out_bgra) {
  if (src == nullptr || out_bgra == nullptr || width == 0 || height == 0 ||
      width > kMaxSupportedDim || height > kMaxSupportedDim || !IsValidPixelFormat32(src_format)) {
    return false;
  }
  const uint64_t row_bytes64 = static_cast<uint64_t>(width) * 4ULL;
  if (static_cast<uint64_t>(src_stride) < row_bytes64) {
    return false;
  }
  const size_t total_bytes = static_cast<size_t>(row_bytes64) * static_cast<size_t>(height);
  out_bgra->resize(total_bytes);
  return NormalizeRowMajorToBgraInto(src, width, height, src_stride, src_format, out_bgra->data(),
                                     static_cast<uint32_t>(row_bytes64));
}

bool ConvertAndResizeToBgraInto(const uint8_t* src, uint32_t src_width, uint32_t src_height,
                                uint32_t src_stride, PixelFormat32 src_format, uint32_t dst_width,
                                uint32_t dst_height, uint8_t* dst, BgraResizeScratch* scratch,
                                uint32_t dst_stride) {
  if (src == nullptr || dst == nullptr || src_width == 0 || src_height == 0 || dst_width == 0 ||
      dst_height == 0 || src_width > kMaxSupportedDim || src_height > kMaxSupportedDim ||
      dst_width > kMaxSupportedDim || dst_height > kMaxSupportedDim) {
    return false;
  }
  const uint64_t min_dst_stride = static_cast<uint64_t>(dst_width) * 4ULL;
  const uint32_t eff_dst_stride =
      dst_stride == 0u ? static_cast<uint32_t>(min_dst_stride) : dst_stride;
  if (static_cast<uint64_t>(src_stride) < static_cast<uint64_t>(src_width) * 4ULL ||
      static_cast<uint64_t>(eff_dst_stride) < min_dst_stride) {
    return false;
  }
  if (src_width == dst_width && src_height == dst_height) {
    return NormalizeRowMajorToBgraInto(src, src_width, src_height, src_stride, src_format, dst,
                                       eff_dst_stride);
  }

  switch (src_format) {
    case PixelFormat32::kBgra:
      BilinearResizeImpl<false, false>(src, src_width, src_height, src_stride, dst_width,
                                       dst_height, dst, eff_dst_stride, scratch);
      return true;
    case PixelFormat32::kBgrx:
      BilinearResizeImpl<false, true>(src, src_width, src_height, src_stride, dst_width,
                                      dst_height, dst, eff_dst_stride, scratch);
      return true;
    case PixelFormat32::kRgba:
      BilinearResizeImpl<true, false>(src, src_width, src_height, src_stride, dst_width,
                                      dst_height, dst, eff_dst_stride, scratch);
      return true;
    case PixelFormat32::kRgbx:
      BilinearResizeImpl<true, true>(src, src_width, src_height, src_stride, dst_width, dst_height,
                                     dst, eff_dst_stride, scratch);
      return true;
    case PixelFormat32::kAbgr210Le:
      BilinearResize10BitScalarImpl<true, false>(src, src_width, src_height, src_stride, dst_width,
                                                 dst_height, dst, eff_dst_stride, scratch);
      return true;
    case PixelFormat32::kXbgr210Le:
      BilinearResize10BitScalarImpl<true, true>(src, src_width, src_height, src_stride, dst_width,
                                                dst_height, dst, eff_dst_stride, scratch);
      return true;
    case PixelFormat32::kArgb210Le:
      BilinearResize10BitScalarImpl<false, false>(src, src_width, src_height, src_stride, dst_width,
                                                  dst_height, dst, eff_dst_stride, scratch);
      return true;
    case PixelFormat32::kXrgb210Le:
      BilinearResize10BitScalarImpl<false, true>(src, src_width, src_height, src_stride, dst_width,
                                                 dst_height, dst, eff_dst_stride, scratch);
      return true;
  }
  return false;
}

bool ConvertAndResizeToBgra(const uint8_t* src, uint32_t src_width, uint32_t src_height,
                            uint32_t src_stride, PixelFormat32 src_format, uint32_t dst_width,
                            uint32_t dst_height, std::vector<uint8_t>* out_bgra,
                            BgraResizeScratch* scratch) {
  if (src == nullptr || out_bgra == nullptr || src_width == 0 || src_height == 0 ||
      dst_width == 0 || dst_height == 0 || src_width > kMaxSupportedDim ||
      src_height > kMaxSupportedDim || dst_width > kMaxSupportedDim ||
      dst_height > kMaxSupportedDim || !IsValidPixelFormat32(src_format)) {
    return false;
  }
  if (static_cast<uint64_t>(src_stride) < static_cast<uint64_t>(src_width) * 4ULL) {
    return false;
  }
  const uint32_t dst_stride = dst_width * 4u;
  const size_t total_bytes = static_cast<size_t>(dst_stride) * static_cast<size_t>(dst_height);
  out_bgra->resize(total_bytes);
  return ConvertAndResizeToBgraInto(src, src_width, src_height, src_stride, src_format, dst_width,
                                    dst_height, out_bgra->data(), scratch, dst_stride);
}

bool ToneMapHdr10PqToBgraInto(const uint8_t* src, uint32_t width, uint32_t height,
                              uint32_t src_stride, PixelFormat32 src_format, uint8_t* dst,
                              uint32_t dst_stride) {
  if (src == nullptr || dst == nullptr || width == 0 || height == 0 ||
      width > kMaxSupportedDim || height > kMaxSupportedDim || !IsHdr10BitFormat(src_format)) {
    return false;
  }
  const uint64_t row_bytes64 = static_cast<uint64_t>(width) * 4ULL;
  const uint32_t eff_dst_stride =
      dst_stride == 0u ? static_cast<uint32_t>(row_bytes64) : dst_stride;
  if (static_cast<uint64_t>(src_stride) < row_bytes64 ||
      static_cast<uint64_t>(eff_dst_stride) < row_bytes64) {
    return false;
  }
  const auto& pq_lut = GetHdr10PqToSdrLut();
  for (uint32_t y = 0; y < height; ++y) {
    const uint8_t* s_row = src + static_cast<size_t>(y) * static_cast<size_t>(src_stride);
    uint8_t* d_row = dst + static_cast<size_t>(y) * static_cast<size_t>(eff_dst_stride);
    switch (src_format) {
      case PixelFormat32::kAbgr210Le:
        ConvertRow10BitWithLut<true, false>(s_row, d_row, static_cast<size_t>(width), pq_lut);
        break;
      case PixelFormat32::kXbgr210Le:
        ConvertRow10BitWithLut<true, true>(s_row, d_row, static_cast<size_t>(width), pq_lut);
        break;
      case PixelFormat32::kArgb210Le:
        ConvertRow10BitWithLut<false, false>(s_row, d_row, static_cast<size_t>(width), pq_lut);
        break;
      case PixelFormat32::kXrgb210Le:
        ConvertRow10BitWithLut<false, true>(s_row, d_row, static_cast<size_t>(width), pq_lut);
        break;
      case PixelFormat32::kBgra:
      case PixelFormat32::kBgrx:
      case PixelFormat32::kRgba:
      case PixelFormat32::kRgbx:
      default:
        return false;
    }
  }
  return true;
}

namespace detail {

std::vector<PipeWireSpaFormatSpec> GetNegotiatedPipeWireSpaFormats() {
#if defined(OPENPICO_HAS_GIO) && defined(OPENPICO_HAS_PIPEWIRE)
  return {
      {"BGRx", static_cast<uint32_t>(SPA_VIDEO_FORMAT_BGRx), PixelFormat32::kBgrx, false},
      {"BGRA", static_cast<uint32_t>(SPA_VIDEO_FORMAT_BGRA), PixelFormat32::kBgra, false},
      {"RGBx", static_cast<uint32_t>(SPA_VIDEO_FORMAT_RGBx), PixelFormat32::kRgbx, false},
      {"RGBA", static_cast<uint32_t>(SPA_VIDEO_FORMAT_RGBA), PixelFormat32::kRgba, false},
      {"ABGR_210LE", static_cast<uint32_t>(SPA_VIDEO_FORMAT_ABGR_210LE),
       PixelFormat32::kAbgr210Le, true},
      {"xBGR_210LE", static_cast<uint32_t>(SPA_VIDEO_FORMAT_xBGR_210LE),
       PixelFormat32::kXbgr210Le, true},
      {"ARGB_210LE", static_cast<uint32_t>(SPA_VIDEO_FORMAT_ARGB_210LE),
       PixelFormat32::kArgb210Le, true},
      {"xRGB_210LE", static_cast<uint32_t>(SPA_VIDEO_FORMAT_xRGB_210LE),
       PixelFormat32::kXrgb210Le, true},
  };
#else
  return {};
#endif
}

PixelFormat32 MapPipeWireSpaVideoFormat(uint32_t spa_fmt) noexcept {
#if defined(OPENPICO_HAS_GIO) && defined(OPENPICO_HAS_PIPEWIRE)
  return MapSpaVideoFormat(spa_fmt);
#else
  (void)spa_fmt;
  return PixelFormat32::kBgrx;
#endif
}

bool NormalizeRowMajorToBgraScalarInto(const uint8_t* src, uint32_t width, uint32_t height,
                                       uint32_t src_stride, PixelFormat32 src_format, uint8_t* dst,
                                       uint32_t dst_stride) {
  if (src == nullptr || dst == nullptr || width == 0 || height == 0 ||
      width > kMaxSupportedDim || height > kMaxSupportedDim || !IsValidPixelFormat32(src_format)) {
    return false;
  }
  const uint64_t row_bytes64 = static_cast<uint64_t>(width) * 4ULL;
  const uint32_t eff_dst_stride =
      dst_stride == 0u ? static_cast<uint32_t>(row_bytes64) : dst_stride;
  if (static_cast<uint64_t>(src_stride) < row_bytes64 ||
      static_cast<uint64_t>(eff_dst_stride) < row_bytes64) {
    return false;
  }
  for (uint32_t y = 0; y < height; ++y) {
    NormalizeRowScalar(src + static_cast<size_t>(y) * static_cast<size_t>(src_stride),
                       dst + static_cast<size_t>(y) * static_cast<size_t>(eff_dst_stride),
                       static_cast<size_t>(width), src_format);
  }
  return true;
}

bool ConvertAndResizeToBgraScalarInto(const uint8_t* src, uint32_t src_width, uint32_t src_height,
                                      uint32_t src_stride, PixelFormat32 src_format,
                                      uint32_t dst_width, uint32_t dst_height, uint8_t* dst,
                                      BgraResizeScratch* scratch, uint32_t dst_stride) {
  if (src == nullptr || dst == nullptr || src_width == 0 || src_height == 0 || dst_width == 0 ||
      dst_height == 0 || src_width > kMaxSupportedDim || src_height > kMaxSupportedDim ||
      dst_width > kMaxSupportedDim || dst_height > kMaxSupportedDim) {
    return false;
  }
  const uint64_t min_dst_stride = static_cast<uint64_t>(dst_width) * 4ULL;
  const uint32_t eff_dst_stride =
      dst_stride == 0u ? static_cast<uint32_t>(min_dst_stride) : dst_stride;
  if (static_cast<uint64_t>(src_stride) < static_cast<uint64_t>(src_width) * 4ULL ||
      static_cast<uint64_t>(eff_dst_stride) < min_dst_stride) {
    return false;
  }
  if (src_width == dst_width && src_height == dst_height) {
    return NormalizeRowMajorToBgraScalarInto(src, src_width, src_height, src_stride, src_format,
                                             dst, eff_dst_stride);
  }
  switch (src_format) {
    case PixelFormat32::kBgra:
      BilinearResizeScalarImpl<false, false>(src, src_width, src_height, src_stride, dst_width,
                                             dst_height, dst, eff_dst_stride, scratch);
      return true;
    case PixelFormat32::kBgrx:
      BilinearResizeScalarImpl<false, true>(src, src_width, src_height, src_stride, dst_width,
                                            dst_height, dst, eff_dst_stride, scratch);
      return true;
    case PixelFormat32::kRgba:
      BilinearResizeScalarImpl<true, false>(src, src_width, src_height, src_stride, dst_width,
                                            dst_height, dst, eff_dst_stride, scratch);
      return true;
    case PixelFormat32::kRgbx:
      BilinearResizeScalarImpl<true, true>(src, src_width, src_height, src_stride, dst_width,
                                           dst_height, dst, eff_dst_stride, scratch);
      return true;
    case PixelFormat32::kAbgr210Le:
      BilinearResize10BitScalarImpl<true, false>(src, src_width, src_height, src_stride, dst_width,
                                                 dst_height, dst, eff_dst_stride, scratch);
      return true;
    case PixelFormat32::kXbgr210Le:
      BilinearResize10BitScalarImpl<true, true>(src, src_width, src_height, src_stride, dst_width,
                                                dst_height, dst, eff_dst_stride, scratch);
      return true;
    case PixelFormat32::kArgb210Le:
      BilinearResize10BitScalarImpl<false, false>(src, src_width, src_height, src_stride, dst_width,
                                                  dst_height, dst, eff_dst_stride, scratch);
      return true;
    case PixelFormat32::kXrgb210Le:
      BilinearResize10BitScalarImpl<false, true>(src, src_width, src_height, src_stride, dst_width,
                                                 dst_height, dst, eff_dst_stride, scratch);
      return true;
  }
  return false;
}

bool HasCaptureAvx2Runtime() noexcept {
  return HasAvx2Runtime();
}

}  // namespace detail

bool ValidateCursorBitmapMetaBounds(size_t meta_size, size_t cursor_struct_size,
                                    uint32_t bitmap_offset, size_t bitmap_struct_size,
                                    uint32_t bitmap_data_offset, uint32_t width, uint32_t height,
                                    int32_t stride, size_t* out_copy_bytes) noexcept {
  if (meta_size < cursor_struct_size || bitmap_offset < cursor_struct_size ||
      bitmap_offset > meta_size || (meta_size - bitmap_offset) < bitmap_struct_size) {
    return false;
  }
  if (width == 0u || height == 0u || width > 256u || height > 256u || stride <= 0) {
    return false;
  }
  const uint64_t min_stride = static_cast<uint64_t>(width) * 4ULL;
  const auto stride64 = static_cast<uint64_t>(stride);
  if (stride64 < min_stride || bitmap_data_offset < bitmap_struct_size) {
    return false;
  }
  const uint64_t pixel_bytes = stride64 * static_cast<uint64_t>(height);
  if (pixel_bytes > 256ULL * 256ULL * 4ULL) {
    return false;
  }
  const uint64_t data_start =
      static_cast<uint64_t>(bitmap_offset) + static_cast<uint64_t>(bitmap_data_offset);
  if (data_start > static_cast<uint64_t>(meta_size) ||
      pixel_bytes > (static_cast<uint64_t>(meta_size) - data_start)) {
    return false;
  }
  if (out_copy_bytes != nullptr) {
    *out_copy_bytes = static_cast<size_t>(pixel_bytes);
  }
  return true;
}

bool CompositeCursorBitmapToBgraRaw(const uint8_t* cursor_pixels, uint32_t cursor_w,
                                    uint32_t cursor_h, uint32_t cursor_stride,
                                    PixelFormat32 cursor_format, int32_t cursor_x,
                                    int32_t cursor_y, int32_t hotspot_x, int32_t hotspot_y,
                                    uint32_t src_w, uint32_t src_h, uint32_t dst_w, uint32_t dst_h,
                                    uint8_t* dst_bgra, uint32_t dst_stride) {
  if (cursor_pixels == nullptr || dst_bgra == nullptr || cursor_w == 0 || cursor_h == 0 ||
      src_w == 0 || src_h == 0 || dst_w == 0 || dst_h == 0 || cursor_w > kMaxSupportedDim ||
      cursor_h > kMaxSupportedDim || src_w > kMaxSupportedDim || src_h > kMaxSupportedDim ||
      dst_w > kMaxSupportedDim || dst_h > kMaxSupportedDim ||
      !IsValidPixelFormat32(cursor_format) ||
      static_cast<uint64_t>(cursor_stride) < static_cast<uint64_t>(cursor_w) * 4ULL) {
    return false;
  }
  const uint64_t min_dst_stride = static_cast<uint64_t>(dst_w) * 4ULL;
  const uint32_t eff_dst_stride =
      dst_stride == 0u ? static_cast<uint32_t>(min_dst_stride) : dst_stride;
  if (static_cast<uint64_t>(eff_dst_stride) < min_dst_stride) return false;

  const double scale_x = static_cast<double>(dst_w) / static_cast<double>(src_w);
  const double scale_y = static_cast<double>(dst_h) / static_cast<double>(src_h);
  const int64_t raw_x = static_cast<int64_t>(cursor_x) - static_cast<int64_t>(hotspot_x);
  const int64_t raw_y = static_cast<int64_t>(cursor_y) - static_cast<int64_t>(hotspot_y);
  constexpr double kCoordLimit = 1e15;
  constexpr double kMaxScaledDim =
      static_cast<double>(kMaxSupportedDim) * static_cast<double>(kMaxSupportedDim);
  const int64_t top_left_x = static_cast<int64_t>(
      std::llround(std::clamp(static_cast<double>(raw_x) * scale_x, -kCoordLimit, kCoordLimit)));
  const int64_t top_left_y = static_cast<int64_t>(
      std::llround(std::clamp(static_cast<double>(raw_y) * scale_y, -kCoordLimit, kCoordLimit)));
  const int64_t scaled_w = std::max<int64_t>(
      1, static_cast<int64_t>(std::llround(
             std::clamp(static_cast<double>(cursor_w) * scale_x, 1.0, kMaxScaledDim))));
  const int64_t scaled_h = std::max<int64_t>(
      1, static_cast<int64_t>(std::llround(
             std::clamp(static_cast<double>(cursor_h) * scale_y, 1.0, kMaxScaledDim))));

  const int64_t x_start = std::max<int64_t>(0, top_left_x);
  const int64_t y_start = std::max<int64_t>(0, top_left_y);
  const int64_t x_end = std::min<int64_t>(static_cast<int64_t>(dst_w), top_left_x + scaled_w);
  const int64_t y_end = std::min<int64_t>(static_cast<int64_t>(dst_h), top_left_y + scaled_h);
  if (x_start >= x_end || y_start >= y_end) return true;

  const bool is_hdr_cursor = IsHdr10BitFormat(cursor_format);
  const bool swap_rb =
      (cursor_format == PixelFormat32::kRgba || cursor_format == PixelFormat32::kRgbx);
  const bool force_opaque =
      (cursor_format == PixelFormat32::kBgrx || cursor_format == PixelFormat32::kRgbx ||
       cursor_format == PixelFormat32::kXbgr210Le || cursor_format == PixelFormat32::kXrgb210Le);
  const size_t idx_b = swap_rb ? 2u : 0u;
  const size_t idx_r = swap_rb ? 0u : 2u;

  for (int64_t dy = y_start; dy < y_end; ++dy) {
    const uint64_t rel_y = static_cast<uint64_t>(dy - top_left_y);
    const uint32_t cy = std::min<uint32_t>(
        cursor_h - 1u, static_cast<uint32_t>((rel_y * static_cast<uint64_t>(cursor_h)) /
                                             static_cast<uint64_t>(scaled_h)));
    const uint8_t* crow = cursor_pixels + static_cast<size_t>(cy) * cursor_stride;
    uint8_t* drow = dst_bgra + static_cast<size_t>(dy) * static_cast<size_t>(eff_dst_stride);
    for (int64_t dx = x_start; dx < x_end; ++dx) {
      const uint64_t rel_x = static_cast<uint64_t>(dx - top_left_x);
      const uint32_t cx = std::min<uint32_t>(
          cursor_w - 1u, static_cast<uint32_t>((rel_x * static_cast<uint64_t>(cursor_w)) /
                                               static_cast<uint64_t>(scaled_w)));
      const uint8_t* spx = crow + static_cast<size_t>(cx) * 4u;
      uint8_t sb = 0u;
      uint8_t sg = 0u;
      uint8_t sr = 0u;
      uint32_t a = 255u;
      if (is_hdr_cursor) {
        uint32_t b10 = 0u;
        uint32_t g10 = 0u;
        uint32_t r10 = 0u;
        uint8_t a8 = 0xFFu;
        if (cursor_format == PixelFormat32::kAbgr210Le) {
          Unpack10BitPixelRaw<true, false>(spx, &b10, &g10, &r10, &a8);
        } else if (cursor_format == PixelFormat32::kXbgr210Le) {
          Unpack10BitPixelRaw<true, true>(spx, &b10, &g10, &r10, &a8);
        } else if (cursor_format == PixelFormat32::kArgb210Le) {
          Unpack10BitPixelRaw<false, false>(spx, &b10, &g10, &r10, &a8);
        } else {
          Unpack10BitPixelRaw<false, true>(spx, &b10, &g10, &r10, &a8);
        }
        sb = kLut10To8[b10];
        sg = kLut10To8[g10];
        sr = kLut10To8[r10];
        a = static_cast<uint32_t>(a8);
      } else {
        sb = spx[idx_b];
        sg = spx[1];
        sr = spx[idx_r];
        a = force_opaque ? 255u : static_cast<uint32_t>(spx[3]);
      }
      if (a == 0u) continue;
      uint8_t* dpx = drow + static_cast<size_t>(dx) * 4u;
      if (a == 255u) {
        dpx[0] = sb;
        dpx[1] = sg;
        dpx[2] = sr;
        dpx[3] = 0xFFu;
      } else {
        const uint32_t inv_a = 255u - a;
        dpx[0] = static_cast<uint8_t>(
            (static_cast<uint32_t>(sb) * a + static_cast<uint32_t>(dpx[0]) * inv_a + 127u) / 255u);
        dpx[1] = static_cast<uint8_t>(
            (static_cast<uint32_t>(sg) * a + static_cast<uint32_t>(dpx[1]) * inv_a + 127u) / 255u);
        dpx[2] = static_cast<uint8_t>(
            (static_cast<uint32_t>(sr) * a + static_cast<uint32_t>(dpx[2]) * inv_a + 127u) / 255u);
        dpx[3] = 0xFFu;
      }
    }
  }
  return true;
}

bool CompositeCursorBitmapToBgra(const uint8_t* cursor_pixels, uint32_t cursor_w,
                                 uint32_t cursor_h, uint32_t cursor_stride,
                                 PixelFormat32 cursor_format, int32_t cursor_x, int32_t cursor_y,
                                 int32_t hotspot_x, int32_t hotspot_y, uint32_t src_w,
                                 uint32_t src_h, uint32_t dst_w, uint32_t dst_h,
                                 std::vector<uint8_t>* dst_bgra) {
  if (dst_bgra == nullptr || dst_w == 0 || dst_h == 0 || dst_w > kMaxSupportedDim ||
      dst_h > kMaxSupportedDim) {
    return false;
  }
  const size_t expected_dst = static_cast<size_t>(dst_w) * static_cast<size_t>(dst_h) * 4u;
  if (dst_bgra->size() < expected_dst) return false;
  return CompositeCursorBitmapToBgraRaw(cursor_pixels, cursor_w, cursor_h, cursor_stride,
                                        cursor_format, cursor_x, cursor_y, hotspot_x, hotspot_y,
                                        src_w, src_h, dst_w, dst_h, dst_bgra->data(), dst_w * 4u);
}

uint32_t SelectPortalCursorMode(uint32_t available_modes) noexcept {
  if ((available_modes & kPortalCursorMetadata) != 0u) {
    return kPortalCursorMetadata;
  }
  if ((available_modes & kPortalCursorEmbedded) != 0u) {
    return kPortalCursorEmbedded;
  }
  return kPortalCursorHidden;
}

std::string ParsePortalAppIdFromCgroup(std::string_view cgroup_content) {
  size_t pos = 0;
  while (pos < cgroup_content.size()) {
    size_t nl = cgroup_content.find('\n', pos);
    if (nl == std::string_view::npos) nl = cgroup_content.size();
    std::string_view line = cgroup_content.substr(pos, nl - pos);
    pos = nl + 1u;
    if (!line.empty() && line.back() == '\r') line.remove_suffix(1u);

    const size_t c1 = line.find(':');
    if (c1 == std::string_view::npos) continue;
    const size_t c2 = line.find(':', c1 + 1u);
    if (c2 == std::string_view::npos) continue;
    const std::string_view controllers = line.substr(c1 + 1u, c2 - c1 - 1u);
    if (!controllers.empty() && controllers != "name=systemd") continue;

    std::string_view path = line.substr(c2 + 1u);
    while (!path.empty() && path.back() == '/') path.remove_suffix(1u);
    const size_t slash = path.rfind('/');
    const std::string_view unit =
        (slash == std::string_view::npos) ? path : path.substr(slash + 1u);
    if (!unit.starts_with("app-")) continue;

    std::string_view stem;
    bool is_scope = false;
    if (unit.ends_with(".scope")) {
      stem = unit.substr(4u, unit.size() - 4u - 6u);
      is_scope = true;
    } else if (unit.ends_with(".service")) {
      stem = unit.substr(4u, unit.size() - 4u - 8u);
    } else {
      continue;
    }
    if (stem.empty()) continue;

    if (is_scope) {
      // Systemd desktop scope naming: app-<launcher>-<app_id>-<rand>.scope
      const size_t last_dash = stem.rfind('-');
      if (last_dash == std::string_view::npos || last_dash == 0u) continue;
      stem = stem.substr(0u, last_dash);
    } else if (const size_t at = stem.find('@'); at != std::string_view::npos) {
      // Service template: app-<launcher>-<app_id>@<instance>.service
      stem = stem.substr(0u, at);
    }
    if (stem.empty()) continue;

    // Strip optional launcher prefix (e.g. "gnome-", "KDE-", "flatpak-") before the app ID.
    const size_t dash = stem.find('-');
    if (dash != std::string_view::npos && dash + 1u < stem.size()) {
      const std::string_view candidate_app = stem.substr(dash + 1u);
      // Only strip prefix when the segment before '-' has no dot (launchers like gnome/kde/xfce).
      if (stem.substr(0u, dash).find('.') == std::string_view::npos) {
        stem = candidate_app;
      }
    }
    std::string unescaped = UnescapeSystemdUnitName(stem);
    if (!unescaped.empty()) return unescaped;
  }
  return {};
}

std::string MakePortalTokenKey(bool is_virtual, uint64_t object_id) {
  const std::string prefix = is_virtual ? "virtual" : "monitor";
  if (object_id == 0u) return prefix;
  return prefix + "_" + std::to_string(object_id);
}

std::string MakeScopedPortalTokenKey(std::string_view portal_app_id, bool is_virtual,
                                     uint64_t object_id) {
  const std::string_view scope = portal_app_id.empty() ? std::string_view("host") : portal_app_id;
  return std::string(scope) + "::" + MakePortalTokenKey(is_virtual, object_id);
}

std::string LoadPortalRestoreTokenForDisplay(const std::filesystem::path& path, bool is_virtual,
                                             uint64_t object_id) {
  const std::string specific_key = MakePortalTokenKey(is_virtual, object_id);
  if (std::string tok = LoadPortalRestoreToken(path, specific_key); !tok.empty()) {
    return tok;
  }
  return LoadPortalRestoreToken(path, is_virtual ? "virtual" : "monitor");
}

std::string LoadPortalRestoreTokenForContext(const std::filesystem::path& path,
                                             std::string_view portal_app_id, bool is_virtual,
                                             uint64_t object_id) {
  const std::string scoped_specific =
      MakeScopedPortalTokenKey(portal_app_id, is_virtual, object_id);
  if (std::string tok = LoadPortalRestoreToken(path, scoped_specific); !tok.empty()) {
    return tok;
  }
  const std::string scoped_generic = MakeScopedPortalTokenKey(portal_app_id, is_virtual, 0u);
  if (std::string tok = LoadPortalRestoreToken(path, scoped_generic); !tok.empty()) {
    return tok;
  }
  return LoadPortalRestoreTokenForDisplay(path, is_virtual, object_id);
}

std::filesystem::path ResolvePortalTokenFilePath(std::string_view xdg_state_home,
                                                 std::string_view home, uid_t effective_uid,
                                                 const std::filesystem::path& tmp_root) {
  if (!xdg_state_home.empty() && xdg_state_home.front() == '/') {
    return std::filesystem::path(xdg_state_home) / "openpicoconnect" / "portal_tokens.json";
  }
  if (!home.empty() && home.front() == '/') {
    return std::filesystem::path(home) / ".local" / "state" / "openpicoconnect" /
           "portal_tokens.json";
  }
  const auto private_dir =
      tmp_root / ("openpicoconnect_" + std::to_string(static_cast<uint64_t>(effective_uid)));
  if (!EnsurePrivateDir0700(private_dir, effective_uid)) {
    return {};
  }
  return private_dir / "portal_tokens.json";
}

std::filesystem::path DefaultPortalTokenFilePath() {
  const char* xdg = std::getenv("XDG_STATE_HOME");
  const char* home = std::getenv("HOME");
  return ResolvePortalTokenFilePath(xdg != nullptr ? std::string_view(xdg) : "",
                                    home != nullptr ? std::string_view(home) : "", ::geteuid());
}

std::string LoadPortalRestoreToken(const std::filesystem::path& path, std::string_view key) {
  if (path.empty() || key.empty()) return {};
  std::lock_guard<std::mutex> lock(TokenFileMutex());
  nlohmann::json j;
  if (!ReadJsonFileNoFollow(path, &j)) return {};
  const std::string k(key);
  if (j.contains(k) && j[k].is_string()) {
    return j[k].get<std::string>();
  }
  if (key == "monitor" && j.contains("screencast_restore_token") &&
      j["screencast_restore_token"].is_string()) {
    return j["screencast_restore_token"].get<std::string>();
  }
  return {};
}

bool SavePortalRestoreToken(const std::filesystem::path& path, std::string_view key,
                            std::string_view token) {
  if (path.empty() || key.empty() || token.empty()) return false;
  std::lock_guard<std::mutex> lock(TokenFileMutex());
  nlohmann::json j = nlohmann::json::object();
  bool rejected_non_regular = false;
  (void)ReadJsonFileNoFollow(path, &j, &rejected_non_regular);
  if (rejected_non_regular) return false;
  j[std::string(key)] = std::string(token);
  return WriteJsonAtomically(path, j);
}

void ClearPortalRestoreToken(const std::filesystem::path& path, std::string_view key) {
  if (path.empty() || key.empty()) return;
  std::lock_guard<std::mutex> lock(TokenFileMutex());
  nlohmann::json j = nlohmann::json::object();
  bool rejected_non_regular = false;
  if (!ReadJsonFileNoFollow(path, &j, &rejected_non_regular) || rejected_non_regular) return;
  j.erase(std::string(key));
  if (key == "monitor") {
    j.erase("screencast_restore_token");
  }
  if (j.empty()) {
    std::error_code ec;
    std::filesystem::remove(path, ec);
  } else {
    (void)WriteJsonAtomically(path, j);
  }
}

void ClearAllPortalRestoreTokens(const std::filesystem::path& path) {
  if (path.empty()) return;
  std::lock_guard<std::mutex> lock(TokenFileMutex());
  std::error_code ec;
  std::filesystem::remove(path, ec);
}

std::unique_ptr<ICaptureBackend> CreatePortalPipeWireCapture() {
#if defined(OPENPICO_HAS_GIO) && defined(OPENPICO_HAS_PIPEWIRE)
  return std::make_unique<PortalPipeWireCapture>();
#else
  return nullptr;
#endif
}

}  // namespace openpico::capture
