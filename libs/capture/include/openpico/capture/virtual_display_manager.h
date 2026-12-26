#pragma once

#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "openpico/capture/capture_types.h"
#include "openpico/capture/pico_connect_core_c_api.h"

namespace openpico::capture {

// Exact 4 HiDPI 2x modes from WP-7 §5.1 CGVirtualDisplaySettings.
inline constexpr std::array<DisplayModeInfo, 4> kVirtualDisplayHiDpiModes = {{
    {1280.0, 720.0, true, 2.0},    // 2560 x 1440 backing
    {1440.0, 810.0, false, 2.0},   // 2880 x 1620 backing
    {1600.0, 900.0, false, 2.0},   // 3200 x 1800 backing
    {1920.0, 1080.0, false, 2.0},  // 3840 x 2160 backing
}};

inline constexpr std::array<int64_t, 3> kVirtualDisplayProbeDelaysMs = {50, 100, 200};
inline constexpr int64_t kVirtualDisplayReadyTimeoutMs = 10000;
inline constexpr uint32_t kVirtualDisplayVendorId = 0x91C0u;
inline constexpr uint32_t kVirtualDisplayProductId = 0x5723u;
inline constexpr uint32_t kVirtualDisplaySerialBase = 0x47u;  // 71, 72, 73

// Pure abstract OS backend for applying virtual monitors, geometry, resolutions, and privacy.
class IVirtualDisplayBackend {
 public:
  virtual ~IVirtualDisplayBackend() = default;

  [[nodiscard]] virtual std::string_view Name() const noexcept = 0;
  virtual bool CreateVirtualDisplay(uint32_t slot_index, std::string_view name, uint32_t fps,
                                    uint32_t* out_raw_id) = 0;
  virtual bool DestroyVirtualDisplay(uint32_t raw_id) = 0;
  virtual bool ApplyResolution(uint64_t display_id, double width, double height, double scale) = 0;
  virtual bool ApplyOrigins(const std::vector<DisplayOrigin>& origins) = 0;
  virtual bool ApplyPrivacy(uint64_t display_id, PrivacyState state) = 0;
  virtual void RestoreAllPrivacy() = 0;
};

[[nodiscard]] std::unique_ptr<IVirtualDisplayBackend> CreateHeadlessVirtualDisplayBackend();
[[nodiscard]] std::unique_ptr<IVirtualDisplayBackend> CreateX11VirtualDisplayBackend();
[[nodiscard]] std::unique_ptr<IVirtualDisplayBackend> CreateBestVirtualDisplayBackend();

// Pure-geometry multi-monitor layout normalizer matching psdc::NormalizeDisplays (WP-7 §5.2).
// Anchors primary display at (0,0) and iteratively attaches remaining displays along non-overlapping
// tolerance edges minimizing w1 * (|x - tx| + |y - ty|) - w2 * shared_edge_length.
bool NormalizeDisplays(const std::vector<DisplayOrigin>& current,
                       std::vector<DisplayOrigin>* target, double w1 = 1.0, double w2 = 1.0);

// Contiguous display arranger matching psdc::ArrangeDisplaysHorizontally (WP-7 §5.2).
// Accepts 1 <= count <= 4, infers dominant axis from centers, arranges without overlap.
bool ArrangeDisplaysHorizontallyGeometry(DisplayOrigin* origins, size_t count);

// Ensures active (width, height, scale) exists in candidates within 0.001 epsilon (WP-7 §4.6).
size_t EnsureActiveResolution(std::vector<DisplayModeInfo>& modes, double active_w,
                              double active_h, double active_scale);

// Manages physical + up to 3 PICO virtual displays, layout geometry, resolution selection,
// privacy screen state, and C ABI CaptureObject conversion.
class VirtualDisplayManager {
 public:
  using AddedCallback = std::function<void(uint64_t internal_id, uint64_t display_id)>;
  using RemovedCallback = std::function<void(bool ok, uint64_t display_id)>;
  using ListChangedCallback = std::function<void()>;

  explicit VirtualDisplayManager(std::unique_ptr<IVirtualDisplayBackend> backend);
  ~VirtualDisplayManager();

  void SetCallbacks(AddedCallback on_added, RemovedCallback on_removed,
                    ListChangedCallback on_list_changed);

  void UpdatePhysicalDisplays(std::vector<DisplayInfo> physical_displays);

  // Max 3 concurrent virtual displays ("PICO Streaming Display 0..2").
  // Returns allocated display_id on success or kInvalidDisplayId on limit/backend failure.
  uint64_t AddVirtualDisplay(uint32_t fps, uint64_t internal_id);
  bool RemoveVirtualDisplay(uint64_t display_id);
  void RemoveAllVirtualDisplays();

  bool SetResolutionForDisplay(uint64_t display_id, uint64_t res_index);
  bool SetOriginForDisplay(const DisplayOrigin* origins, uint64_t count);
  bool ArrangeDisplaysHorizontally(DisplayOrigin* origins, uint64_t count);
  bool SetPrivacyForDisplay(uint64_t display_id, PrivacyState state);
  void RestoreAllPrivacy();

  [[nodiscard]] std::vector<DisplayInfo> GetAllDisplays() const;
  [[nodiscard]] std::vector<CaptureObject> BuildCaptureObjects() const;
  [[nodiscard]] size_t VirtualDisplayCount() const;
  [[nodiscard]] PrivacyState GetPrivacyState(uint64_t display_id) const;

 private:
  struct VirtualDisplaySlot {
    uint32_t slot_index = 0;
    uint32_t raw_id = 0;
    uint64_t object_id = 0;
    uint64_t internal_id = 0;
    DisplayInfo info{};
  };

  DisplayInfo* FindDisplayLocked(uint64_t display_id);
  const DisplayInfo* FindDisplayLocked(uint64_t display_id) const;
  std::vector<DisplayOrigin> CurrentOriginsLocked() const;
  static CaptureObject ToCaptureObject(const DisplayInfo& info);

  mutable std::mutex mutex_;
  std::unique_ptr<IVirtualDisplayBackend> backend_;
  AddedCallback on_added_;
  RemovedCallback on_removed_;
  ListChangedCallback on_list_changed_;

  std::vector<DisplayInfo> physical_displays_;
  std::vector<VirtualDisplaySlot> virtual_displays_;
  std::unordered_map<uint64_t, PrivacyState> privacy_states_;
};

}  // namespace openpico::capture
