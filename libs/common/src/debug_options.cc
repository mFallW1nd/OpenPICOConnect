#include "openpico/common/debug_options.h"

namespace openpico::common {

StreamingDebugManager& StreamingDebugManager::GetInstance() {
  static StreamingDebugManager instance;
  return instance;
}

void StreamingDebugManager::ApplyConfigFlags(uint32_t flags) {
  std::lock_guard lock(mutex_);
  const bool master = (flags & kDebugFlagMasterEnable) != 0u;
  options_.video_save = master && ((flags & kDebugFlagVideoSave) != 0u);
  options_.scene_panel_allowed = master && ((flags & kDebugFlagScenePanelAllowed) != 0u);
  options_.scene_panel_enabled = false;
  options_.monitor = master && ((flags & kDebugFlagMonitor) != 0u);
  options_.vr_self_mode = master && ((flags & kDebugFlagVrSelfMode) != 0u);
  options_.trace_body = master && ((flags & kDebugFlagTraceBody) != 0u);
  options_.trace_face = master && ((flags & kDebugFlagTraceFace) != 0u);
  options_.trace_controller = master && ((flags & kDebugFlagTraceController) != 0u);
  options_.trace_per_frame_performance = master && ((flags & kDebugFlagTracePerFramePerf) != 0u);
  options_.trace_hand = master && ((flags & kDebugFlagTraceHand) != 0u);
}

bool StreamingDebugManager::ApplyRemoteTraceOptions(bool body, bool face, bool controller,
                                                    bool hand, bool per_frame_perf) {
  std::lock_guard lock(mutex_);
  const bool changed = (options_.trace_body != body) || (options_.trace_face != face) ||
                       (options_.trace_controller != controller) || (options_.trace_hand != hand) ||
                       (options_.trace_per_frame_performance != per_frame_perf);
  if (!changed) {
    return false;
  }
  options_.trace_body = body;
  options_.trace_face = face;
  options_.trace_controller = controller;
  options_.trace_hand = hand;
  options_.trace_per_frame_performance = per_frame_perf;
  ++options_.trace_config_generation;
  return true;
}

void StreamingDebugManager::SetScenePanelEnabled(bool enabled) {
  std::lock_guard lock(mutex_);
  options_.scene_panel_enabled = options_.scene_panel_allowed && enabled;
}

StreamingDebugOptions StreamingDebugManager::GetOptions() const {
  std::lock_guard lock(mutex_);
  return options_;
}

}  // namespace openpico::common
