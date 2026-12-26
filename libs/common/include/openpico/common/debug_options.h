#pragma once

#include <cstdint>
#include <mutex>

namespace openpico::common {

// Debug bitmask constants verified in libps_common StreamingDebugManager::ApplyRegistryConfig
// (0x08e80). Every flag requires kDebugFlagMasterEnable (0x02) to be set!
inline constexpr uint32_t kDebugFlagMasterEnable = 0x0002u;
inline constexpr uint32_t kDebugFlagVideoSave = 0x0004u;
inline constexpr uint32_t kDebugFlagScenePanelAllowed = 0x0008u;
inline constexpr uint32_t kDebugFlagMonitor = 0x0010u;
inline constexpr uint32_t kDebugFlagVrSelfMode = 0x0020u;
inline constexpr uint32_t kDebugFlagTraceBody = 0x0040u;
inline constexpr uint32_t kDebugFlagTraceFace = 0x0080u;
inline constexpr uint32_t kDebugFlagTraceController = 0x0100u;
inline constexpr uint32_t kDebugFlagTracePerFramePerf = 0x0200u;
inline constexpr uint32_t kDebugFlagTraceHand = 0x0400u;

struct StreamingDebugOptions {
  bool vr_self_mode = false;
  bool video_save = false;
  bool scene_panel_allowed = false;
  bool scene_panel_enabled = false;
  bool monitor = false;
  bool trace_body = false;
  bool trace_face = false;
  bool trace_controller = false;
  bool trace_hand = false;
  bool trace_per_frame_performance = false;
  uint64_t trace_config_generation = 0;

  friend bool operator==(const StreamingDebugOptions&,
                         const StreamingDebugOptions&) noexcept = default;
};

class StreamingDebugManager {
 public:
  StreamingDebugManager() = default;

  static StreamingDebugManager& GetInstance();

  // Applies exact upstream bitmask (requires kDebugFlagMasterEnable = 0x02).
  // Resets scene_panel_enabled to false when flags are applied.
  void ApplyConfigFlags(uint32_t flags);

  // Updates remote trace flags and increments trace_config_generation only if any flag changed.
  bool ApplyRemoteTraceOptions(bool body, bool face, bool controller, bool hand,
                               bool per_frame_perf);

  void SetScenePanelEnabled(bool enabled);

  [[nodiscard]] StreamingDebugOptions GetOptions() const;

 private:
  mutable std::mutex mutex_;
  StreamingDebugOptions options_{};
};

}  // namespace openpico::common
