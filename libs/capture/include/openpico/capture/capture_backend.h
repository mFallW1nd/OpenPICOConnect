#pragma once

#include <sys/types.h>

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "openpico/capture/capture_types.h"
#include "openpico/common/result.h"

namespace openpico::capture {

// Pure abstract desktop capture backend (Portal/PipeWire, X11 XShm, SyntheticTestCapture).
class ICaptureBackend {
 public:
  using FrameCallback = std::function<void(const CapturedFrame& frame)>;
  using ErrorStoppedCallback = std::function<void(uint64_t object_id)>;
  using SizeChangeCallback =
      std::function<void(double width, double height, uint64_t object_id)>;

  virtual ~ICaptureBackend() = default;

  [[nodiscard]] virtual std::string_view Name() const noexcept = 0;
  [[nodiscard]] virtual std::vector<DisplayInfo> EnumerateDisplays() = 0;

  virtual bool StartCapture(uint64_t object_id, double width, double height, int32_t fps,
                            FrameCallback on_frame, ErrorStoppedCallback on_error_stopped,
                            SizeChangeCallback on_size_change) = 0;
  virtual void StopCapture(uint64_t object_id) = 0;
  virtual void StopAll() = 0;
  virtual void SetShowCursor(bool show) = 0;
  virtual void RequestPermission(bool reset) = 0;
};

// Packed 32-bit capture pixel formats produced by Wayland PipeWire / X11 backends.
enum class PixelFormat32 : uint32_t {
  kBgra = 0,       // B, G, R, A (8:8:8:8)
  kBgrx = 1,       // B, G, R, X (8:8:8:8, alpha forced to 0xFF)
  kRgba = 2,       // R, G, B, A (8:8:8:8, R <-> B swapped)
  kRgbx = 3,       // R, G, B, X (8:8:8:8, R <-> B swapped, alpha forced to 0xFF)
  kAbgr210Le = 4,  // [31:0] A:B:G:R 2:10:10:10 little-endian (DRM_FORMAT_ABGR2101010)
  kXbgr210Le = 5,  // [31:0] x:B:G:R 2:10:10:10 little-endian (DRM_FORMAT_XBGR2101010)
  kArgb210Le = 6,  // [31:0] A:R:G:B 2:10:10:10 little-endian (DRM_FORMAT_ARGB2101010)
  kXrgb210Le = 7,  // [31:0] x:R:G:B 2:10:10:10 little-endian (DRM_FORMAT_XRGB2101010)
};

// Standard DRM little-endian FourCCs for 8-bit BGRA and 10-bit 2:10:10:10 HDR formats.
inline constexpr uint32_t kDrmFormatArgb8888 = 0x34325241u;     // 'AR24'
inline constexpr uint32_t kDrmFormatAbgr2101010 = 0x30334241u;  // 'AB30'
inline constexpr uint32_t kDrmFormatXbgr2101010 = 0x30334258u;  // 'XB30'
inline constexpr uint32_t kDrmFormatArgb2101010 = 0x30335241u;  // 'AR30'
inline constexpr uint32_t kDrmFormatXrgb2101010 = 0x30335258u;  // 'XR30'

[[nodiscard]] constexpr bool IsHdr10BitFormat(PixelFormat32 fmt) noexcept {
  return fmt == PixelFormat32::kAbgr210Le || fmt == PixelFormat32::kXbgr210Le ||
         fmt == PixelFormat32::kArgb210Le || fmt == PixelFormat32::kXrgb210Le;
}

[[nodiscard]] constexpr uint32_t PixelFormat32ToDrmFourcc(PixelFormat32 fmt) noexcept {
  switch (fmt) {
    case PixelFormat32::kAbgr210Le:
      return kDrmFormatAbgr2101010;
    case PixelFormat32::kXbgr210Le:
      return kDrmFormatXbgr2101010;
    case PixelFormat32::kArgb210Le:
      return kDrmFormatArgb2101010;
    case PixelFormat32::kXrgb210Le:
      return kDrmFormatXrgb2101010;
    case PixelFormat32::kBgra:
    case PixelFormat32::kBgrx:
    case PixelFormat32::kRgba:
    case PixelFormat32::kRgbx:
    default:
      return kDrmFormatArgb8888;
  }
}

// Reusable fixed-point LUT & sliding-row scratch space for zero-allocation steady-state resizes.
struct BgraResizeScratch {
  struct AxisSample {
    uint32_t i0 = 0;
    uint32_t i1 = 0;
    uint32_t frac = 0;  // Fixed-point [0..256]
  };
  uint32_t cached_src_width = 0;
  uint32_t cached_dst_width = 0;
  uint32_t cached_src_height = 0;
  uint32_t cached_dst_height = 0;
  uint32_t simd_x_limit = 0;
  std::vector<AxisSample> x_lut;
  std::vector<AxisSample> y_lut;
  std::vector<uint16_t> x_fx_u16;
  std::vector<uint16_t> x_ifx_u16;
  std::vector<uint16_t> row_buf_a;
  std::vector<uint16_t> row_buf_b;
};

// Converts strided 32-bit pixels directly into a caller-provided BGRA buffer (zero temp vector).
// When dst_stride == 0, writes tightly-packed rows of width * 4 bytes.
[[nodiscard]] bool NormalizeRowMajorToBgraInto(const uint8_t* src, uint32_t width, uint32_t height,
                                               uint32_t src_stride, PixelFormat32 src_format,
                                               uint8_t* dst, uint32_t dst_stride = 0u);

// Converts strided 32-bit pixels into tightly-packed BGRA (stride == width * 4).
[[nodiscard]] bool NormalizeRowMajorToBgra(const uint8_t* src, uint32_t width, uint32_t height,
                                           uint32_t src_stride, PixelFormat32 src_format,
                                           std::vector<uint8_t>* out_bgra);

// Single-pass format conversion (BGRA/BGRx/RGBA/RGBx -> BGRA) and fixed-point bilinear resize
// directly into a caller-provided BGRA buffer (zero temp vector; dst_stride==0 -> dst_width*4).
[[nodiscard]] bool ConvertAndResizeToBgraInto(const uint8_t* src, uint32_t src_width,
                                              uint32_t src_height, uint32_t src_stride,
                                              PixelFormat32 src_format, uint32_t dst_width,
                                              uint32_t dst_height, uint8_t* dst,
                                              BgraResizeScratch* scratch = nullptr,
                                              uint32_t dst_stride = 0u);

// Single-pass format conversion (BGRA/BGRx/RGBA/RGBx -> BGRA) and fixed-point bilinear resize
// to tightly-packed dst_width x dst_height BGRA (exact 2x2 box average on 2x downscales).
// Pass a persistent BgraResizeScratch to eliminate per-frame LUT allocations.
[[nodiscard]] bool ConvertAndResizeToBgra(const uint8_t* src, uint32_t src_width,
                                          uint32_t src_height, uint32_t src_stride,
                                          PixelFormat32 src_format, uint32_t dst_width,
                                          uint32_t dst_height, std::vector<uint8_t>* out_bgra,
                                          BgraResizeScratch* scratch = nullptr);

// Fast 10-bit HDR10 PQ (ST.2084) -> SDR BGRA8 preview tone-mapper using a precomputed LUT.
// Supports kAbgr210Le / kXbgr210Le / kArgb210Le / kXrgb210Le; dst_stride == 0 -> width * 4.
[[nodiscard]] bool ToneMapHdr10PqToBgraInto(const uint8_t* src, uint32_t width, uint32_t height,
                                            uint32_t src_stride, PixelFormat32 src_format,
                                            uint8_t* dst, uint32_t dst_stride = 0u);

namespace detail {

struct PipeWireSpaFormatSpec {
  std::string_view name;
  uint32_t spa_format_id = 0;
  PixelFormat32 pixel_format = PixelFormat32::kBgrx;
  bool is_hdr = false;
};

// Returns all PipeWire SPA video formats negotiated in SPA_PARAM_EnumFormat (8-bit + 10-bit HDR).
[[nodiscard]] std::vector<PipeWireSpaFormatSpec> GetNegotiatedPipeWireSpaFormats();
[[nodiscard]] PixelFormat32 MapPipeWireSpaVideoFormat(uint32_t spa_fmt) noexcept;

// Internal scalar-reference entry points for bit-exact / <= 1 LSB SIMD parity testing.
[[nodiscard]] bool NormalizeRowMajorToBgraScalarInto(const uint8_t* src, uint32_t width,
                                                     uint32_t height, uint32_t src_stride,
                                                     PixelFormat32 src_format, uint8_t* dst,
                                                     uint32_t dst_stride = 0u);
[[nodiscard]] bool ConvertAndResizeToBgraScalarInto(const uint8_t* src, uint32_t src_width,
                                                    uint32_t src_height, uint32_t src_stride,
                                                    PixelFormat32 src_format, uint32_t dst_width,
                                                    uint32_t dst_height, uint8_t* dst,
                                                    BgraResizeScratch* scratch = nullptr,
                                                    uint32_t dst_stride = 0u);
[[nodiscard]] bool HasCaptureAvx2Runtime() noexcept;

}  // namespace detail

// Validates SPA_META_Cursor bitmap offsets, stride, and bounds against meta_size (prevents OOB).
[[nodiscard]] bool ValidateCursorBitmapMetaBounds(size_t meta_size, size_t cursor_struct_size,
                                                  uint32_t bitmap_offset,
                                                  size_t bitmap_struct_size,
                                                  uint32_t bitmap_data_offset, uint32_t width,
                                                  uint32_t height, int32_t stride,
                                                  size_t* out_copy_bytes = nullptr) noexcept;

// Alpha-composites a 32-bit cursor bitmap onto a caller-provided BGRA buffer (dst_stride==0 ->
// dst_w * 4) scaled from src_w x src_h into dst_w x dst_h.
[[nodiscard]] bool CompositeCursorBitmapToBgraRaw(
    const uint8_t* cursor_pixels, uint32_t cursor_w, uint32_t cursor_h, uint32_t cursor_stride,
    PixelFormat32 cursor_format, int32_t cursor_x, int32_t cursor_y, int32_t hotspot_x,
    int32_t hotspot_y, uint32_t src_w, uint32_t src_h, uint32_t dst_w, uint32_t dst_h,
    uint8_t* dst_bgra, uint32_t dst_stride = 0u);

// Alpha-composites a 32-bit cursor bitmap onto a tightly-packed BGRA frame (scaled from
// src_w x src_h into dst_w x dst_h) when a compositor uses metadata-only cursor mode.
[[nodiscard]] bool CompositeCursorBitmapToBgra(const uint8_t* cursor_pixels, uint32_t cursor_w,
                                               uint32_t cursor_h, uint32_t cursor_stride,
                                               PixelFormat32 cursor_format, int32_t cursor_x,
                                               int32_t cursor_y, int32_t hotspot_x,
                                               int32_t hotspot_y, uint32_t src_w, uint32_t src_h,
                                               uint32_t dst_w, uint32_t dst_h,
                                               std::vector<uint8_t>* dst_bgra);

// Selects XDG ScreenCast portal cursor_mode from AvailableCursorModes bitmask
// (prefers Metadata=4 > Embedded=2 > Hidden=1 so SetShowCursor dynamically hides the OS cursor
// during HMD control to eliminate double-cursor ghosting, while rendering it on mouse-lost).
[[nodiscard]] uint32_t SelectPortalCursorMode(uint32_t available_modes) noexcept;

// XDG ScreenCast portal restore token persistence helpers (atomic JSON write with fsync,
// keyed by portal app_id scope "<app_id>::<kind>_<object_id>" with backwards-compatible fallback
// to unscoped "<kind>_<object_id>" / "<kind>" / legacy key).
[[nodiscard]] std::string ParsePortalAppIdFromCgroup(std::string_view cgroup_content);
[[nodiscard]] std::filesystem::path ResolvePortalTokenFilePath(
    std::string_view xdg_state_home, std::string_view home, uid_t effective_uid,
    const std::filesystem::path& tmp_root = "/tmp");
[[nodiscard]] std::filesystem::path DefaultPortalTokenFilePath();
[[nodiscard]] std::string MakePortalTokenKey(bool is_virtual, uint64_t object_id);
[[nodiscard]] std::string MakeScopedPortalTokenKey(std::string_view portal_app_id, bool is_virtual,
                                                   uint64_t object_id);
[[nodiscard]] std::string LoadPortalRestoreToken(const std::filesystem::path& path,
                                                 std::string_view key);
[[nodiscard]] std::string LoadPortalRestoreTokenForDisplay(const std::filesystem::path& path,
                                                           bool is_virtual, uint64_t object_id);
[[nodiscard]] std::string LoadPortalRestoreTokenForContext(const std::filesystem::path& path,
                                                           std::string_view portal_app_id,
                                                           bool is_virtual, uint64_t object_id);
[[nodiscard]] bool SavePortalRestoreToken(const std::filesystem::path& path, std::string_view key,
                                          std::string_view token);
void ClearPortalRestoreToken(const std::filesystem::path& path, std::string_view key);
void ClearAllPortalRestoreTokens(const std::filesystem::path& path);

// Concrete Linux capture backend factories.
[[nodiscard]] std::unique_ptr<ICaptureBackend> CreatePortalPipeWireCapture();
[[nodiscard]] std::unique_ptr<ICaptureBackend> CreateX11ShmCapture();
[[nodiscard]] std::unique_ptr<ICaptureBackend> CreateBestCaptureBackend();

// Deterministic synthetic BGRA / VulkanMemoryFd frame generator for CI and unit tests.
class SyntheticTestCapture final : public ICaptureBackend {
 public:
  explicit SyntheticTestCapture(bool use_vulkan_fd_mode = false);
  ~SyntheticTestCapture() override;

  [[nodiscard]] std::string_view Name() const noexcept override { return "synthetic"; }
  [[nodiscard]] std::vector<DisplayInfo> EnumerateDisplays() override;

  bool StartCapture(uint64_t object_id, double width, double height, int32_t fps,
                    FrameCallback on_frame, ErrorStoppedCallback on_error_stopped,
                    SizeChangeCallback on_size_change) override;
  void StopCapture(uint64_t object_id) override;
  void StopAll() override;
  void SetShowCursor(bool show) override;
  void RequestPermission(bool reset) override;

  // Test controls.
  void SetDisplays(std::vector<DisplayInfo> displays);
  void SetCursorStyle(MouseCursorStyle style);
  bool EmitOneFrame(uint64_t object_id, int64_t timestamp_ms = 0);
  void SimulateErrorStop(uint64_t object_id);
  void SimulateSourceSizeChange(uint64_t object_id, double width, double height);
  [[nodiscard]] bool IsCapturing(uint64_t object_id) const;
  [[nodiscard]] bool ShowCursor() const;
  [[nodiscard]] uint32_t PermissionRequestCount() const;
  [[nodiscard]] bool LastPermissionResetFlag() const;

 private:
  struct ActiveStream {
    uint64_t object_id = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    int32_t effective_fps = 65;
    uint32_t ring_index = 0;
    uint64_t frame_counter = 0;
    FrameCallback on_frame;
    ErrorStoppedCallback on_error_stopped;
    SizeChangeCallback on_size_change;
  };

  mutable std::mutex mutex_;
  bool use_vulkan_fd_mode_ = false;
  bool show_cursor_ = false;
  uint32_t permission_requests_ = 0;
  bool last_permission_reset_ = false;
  MouseCursorStyle cursor_style_ = MouseCursorStyle::kArrow;
  std::vector<DisplayInfo> displays_;
  std::unordered_map<uint64_t, ActiveStream> active_streams_;
};

// Manages WP-7 §4.5 capture orchestration invariants on top of any ICaptureBackend:
// - 500 ms resize cooldown per display + 220 ms restart coalescing
// - Wake deferral (pending_starts when display temporarily unavailable)
// - < 0.5 px scale-aware size-change suppression
// - fps + 5 headroom calculation
class CaptureSessionController {
 public:
  static constexpr int64_t kResizeCooldownMs = 500;
  static constexpr int64_t kPendingRestartDelayMs = 220;
  static constexpr double kSizeChangeSuppressionEpsilon = 0.5;

  explicit CaptureSessionController(ICaptureBackend* backend);
  explicit CaptureSessionController(std::shared_ptr<ICaptureBackend> backend);
  ~CaptureSessionController();

  CaptureSessionController(const CaptureSessionController&) = delete;
  CaptureSessionController& operator=(const CaptureSessionController&) = delete;

  void SetCallbacks(ICaptureBackend::FrameCallback on_frame,
                    ICaptureBackend::ErrorStoppedCallback on_error_stopped,
                    ICaptureBackend::SizeChangeCallback on_size_change);

  void MarkDisplayAvailable(uint64_t object_id, double scale = 1.0);
  void MarkDisplayUnavailable(uint64_t object_id);
  void NotifyResizeCooldown(uint64_t object_id, int64_t now_ms);

  bool Start(uint64_t object_id, double width, double height, int32_t fps, int64_t now_ms);
  void Stop(uint64_t object_id, int64_t now_ms);
  void StopAll();
  // Permanently shuts down the controller, cancels in-flight starts, and waits for them to unwind.
  void Shutdown();

  void FlushPendingRestarts(int64_t now_ms);
  void OnSystemWake(int64_t now_ms);
  void HandleReportedSizeChange(uint64_t object_id, double reported_w, double reported_h);

  [[nodiscard]] bool HasPendingRestart(uint64_t object_id) const;
  [[nodiscard]] bool HasPendingStart(uint64_t object_id) const;
  [[nodiscard]] size_t ActiveWorkerCount() const;

 private:
  struct StreamRequest {
    double width = 0.0;
    double height = 0.0;
    int32_t fps = 60;
    bool is_stop = false;
    int64_t ready_at_ms = 0;
  };

  struct ConfiguredStream {
    double width = 0.0;
    double height = 0.0;
    int32_t fps = 60;
    uint64_t generation = 0;
  };

  // Invokes backend_->StartCapture without holding any controller lock across blocking waits.
  bool StartImmediate(uint64_t object_id, double width, double height, int32_t fps);

  // Leaf lock protecting controller state and callbacks; never held across backend calls.
  mutable std::mutex mutex_;
  std::condition_variable in_flight_cv_;
  std::shared_ptr<ICaptureBackend> owned_backend_;
  ICaptureBackend* backend_ = nullptr;
  uint64_t next_stream_generation_ = 0;
  uint64_t stop_all_epoch_ = 0;
  std::unordered_map<uint64_t, uint64_t> per_id_stop_epoch_;
  bool destroying_ = false;
  uint32_t in_flight_starts_ = 0;
  ICaptureBackend::FrameCallback on_frame_;
  ICaptureBackend::ErrorStoppedCallback on_error_stopped_;
  ICaptureBackend::SizeChangeCallback on_size_change_;

  std::unordered_map<uint64_t, double> available_display_scale_;
  std::unordered_map<uint64_t, int64_t> resize_cooldown_until_ms_;
  std::unordered_map<uint64_t, StreamRequest> pending_restarts_;
  std::unordered_map<uint64_t, StreamRequest> pending_starts_;
  std::unordered_map<uint64_t, ConfiguredStream> active_configs_;
};

}  // namespace openpico::capture
