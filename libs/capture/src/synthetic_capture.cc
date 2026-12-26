#include "openpico/capture/capture_backend.h"

#include <algorithm>
#include <cmath>
#include <cstdlib>
#include <utility>

#include "openpico/base/time_util.h"
#include "openpico/common/enums.h"

namespace openpico::capture {

// -----------------------------------------------------------------------------
// SyntheticTestCapture (deterministic BGRA / VulkanMemoryFd CI backend)
// -----------------------------------------------------------------------------

SyntheticTestCapture::SyntheticTestCapture(bool use_vulkan_fd_mode)
    : use_vulkan_fd_mode_(use_vulkan_fd_mode) {
  DisplayInfo primary{};
  primary.type = DisplayType::kPhysical;
  primary.primary = true;
  primary.dead = false;
  primary.id = MakeCaptureObjectId(1u, DisplayType::kPhysical);
  primary.coord_x = 0.0;
  primary.coord_y = 0.0;
  primary.current_resolution_index = 0;
  primary.supported_resolutions = {
      DisplayModeInfo{1920.0, 1080.0, true, 1.0},
      DisplayModeInfo{2560.0, 1440.0, false, 1.0},
  };
  primary.name = "Synthetic Display 1";
  primary.rotate_deg = 0;
  primary.refresh_rate = 60;
  displays_.push_back(std::move(primary));
}

SyntheticTestCapture::~SyntheticTestCapture() {
  StopAll();
}

std::vector<DisplayInfo> SyntheticTestCapture::EnumerateDisplays() {
  std::lock_guard<std::mutex> lock(mutex_);
  return displays_;
}

bool SyntheticTestCapture::StartCapture(uint64_t object_id, double width, double height,
                                        int32_t fps, FrameCallback on_frame,
                                        ErrorStoppedCallback on_error_stopped,
                                        SizeChangeCallback on_size_change) {
  if (!std::isfinite(width) || !std::isfinite(height) || width <= 0.0 || height <= 0.0 ||
      width > 16384.0 || height > 16384.0 || fps <= 0) {
    return false;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  ActiveStream stream{};
  stream.object_id = object_id;
  stream.width = static_cast<uint32_t>(std::lround(width));
  stream.height = static_cast<uint32_t>(std::lround(height));
  // WP-7 §4.2: +5 FPS headroom over requested capture rate.
  stream.effective_fps = fps + kCaptureFpsHeadroom;
  stream.ring_index = 0;
  stream.frame_counter = 0;
  stream.on_frame = std::move(on_frame);
  stream.on_error_stopped = std::move(on_error_stopped);
  stream.on_size_change = std::move(on_size_change);
  active_streams_[object_id] = std::move(stream);
  return true;
}

void SyntheticTestCapture::StopCapture(uint64_t object_id) {
  std::lock_guard<std::mutex> lock(mutex_);
  active_streams_.erase(object_id);
}

void SyntheticTestCapture::StopAll() {
  std::lock_guard<std::mutex> lock(mutex_);
  active_streams_.clear();
}

void SyntheticTestCapture::SetShowCursor(bool show) {
  std::lock_guard<std::mutex> lock(mutex_);
  show_cursor_ = show;
}

void SyntheticTestCapture::RequestPermission(bool reset) {
  std::lock_guard<std::mutex> lock(mutex_);
  ++permission_requests_;
  last_permission_reset_ = reset;
}

void SyntheticTestCapture::SetDisplays(std::vector<DisplayInfo> displays) {
  std::lock_guard<std::mutex> lock(mutex_);
  displays_ = std::move(displays);
}

void SyntheticTestCapture::SetCursorStyle(MouseCursorStyle style) {
  std::lock_guard<std::mutex> lock(mutex_);
  cursor_style_ = style;
}

bool SyntheticTestCapture::EmitOneFrame(uint64_t object_id, int64_t timestamp_ms) {
  CapturedFrame frame{};
  FrameCallback cb;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = active_streams_.find(object_id);
    if (it == active_streams_.end()) return false;
    auto& st = it->second;
    const uint32_t slot = st.ring_index;
    st.ring_index = (st.ring_index + 1u) % kCaptureFrameRingSlots;
    const uint64_t seq = ++st.frame_counter;

    frame.object_id = object_id;
    frame.timestamp_ms = timestamp_ms > 0 ? timestamp_ms : base::TimestampMs();
    frame.frame_index = static_cast<uint32_t>(seq);
    frame.width = st.width;
    frame.height = st.height;
    frame.stride = st.width * 4u;
    frame.ring_slot = slot;
    frame.drm_fourcc = kDrmFormatArgb8888;
    frame.drm_modifier = 0;
    frame.cursor_style = cursor_style_;

    if (use_vulkan_fd_mode_) {
      frame.image.type = common::GraphicsImageType::kVulkanMemoryFd;
      frame.image.handle = 1000u + static_cast<uint64_t>(slot);
    } else {
      // CPU-only BGRA buffer: keep GraphicsImageType::kInvalid (avoid STDIN_FILENO handle=0).
      frame.image.type = common::GraphicsImageType::kInvalid;
      frame.image.handle = 0;
      const size_t total_bytes = static_cast<size_t>(frame.stride) * frame.height;
      frame.bgra_pixels.resize(total_bytes);
      const auto seed = static_cast<uint8_t>(seq & 0xFFu);
      for (uint32_t y = 0; y < frame.height; ++y) {
        uint8_t* row = frame.bgra_pixels.data() + static_cast<size_t>(y) * frame.stride;
        for (uint32_t x = 0; x < frame.width; ++x) {
          row[x * 4u + 0u] = static_cast<uint8_t>((x + seed) & 0xFFu);  // B
          row[x * 4u + 1u] = static_cast<uint8_t>((y + seed) & 0xFFu);  // G
          row[x * 4u + 2u] = seed;                                      // R
          row[x * 4u + 3u] = 0xFFu;                                     // A
        }
      }
    }
    cb = st.on_frame;
  }
  if (cb) cb(frame);
  return true;
}

void SyntheticTestCapture::SimulateErrorStop(uint64_t object_id) {
  ErrorStoppedCallback cb;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = active_streams_.find(object_id);
    if (it == active_streams_.end()) return;
    cb = std::move(it->second.on_error_stopped);
    active_streams_.erase(it);
  }
  if (cb) cb(object_id);
}

void SyntheticTestCapture::SimulateSourceSizeChange(uint64_t object_id, double width,
                                                    double height) {
  SizeChangeCallback cb;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    auto it = active_streams_.find(object_id);
    if (it == active_streams_.end()) return;
    cb = it->second.on_size_change;
  }
  if (cb) cb(width, height, object_id);
}

bool SyntheticTestCapture::IsCapturing(uint64_t object_id) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return active_streams_.contains(object_id);
}

bool SyntheticTestCapture::ShowCursor() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return show_cursor_;
}

uint32_t SyntheticTestCapture::PermissionRequestCount() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return permission_requests_;
}

bool SyntheticTestCapture::LastPermissionResetFlag() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return last_permission_reset_;
}

std::unique_ptr<ICaptureBackend> CreateBestCaptureBackend() {
  if (std::getenv("WAYLAND_DISPLAY") != nullptr) {
    if (auto b = CreatePortalPipeWireCapture(); b != nullptr) return b;
  }
  if (std::getenv("DISPLAY") != nullptr) {
    if (auto b = CreateX11ShmCapture(); b != nullptr) return b;
  }
  return std::make_unique<SyntheticTestCapture>();
}

// -----------------------------------------------------------------------------
// CaptureSessionController (WP-7 §4.5 debounce, wake deferral & jitter filter)
// -----------------------------------------------------------------------------

CaptureSessionController::CaptureSessionController(ICaptureBackend* backend) : backend_(backend) {}

CaptureSessionController::CaptureSessionController(std::shared_ptr<ICaptureBackend> backend)
    : owned_backend_(std::move(backend)), backend_(owned_backend_.get()) {}

CaptureSessionController::~CaptureSessionController() {
  Shutdown();
}

void CaptureSessionController::SetCallbacks(ICaptureBackend::FrameCallback on_frame,
                                            ICaptureBackend::ErrorStoppedCallback on_error_stopped,
                                            ICaptureBackend::SizeChangeCallback on_size_change) {
  std::lock_guard<std::mutex> lock(mutex_);
  on_frame_ = std::move(on_frame);
  on_error_stopped_ = std::move(on_error_stopped);
  on_size_change_ = std::move(on_size_change);
}

void CaptureSessionController::MarkDisplayAvailable(uint64_t object_id, double scale) {
  std::lock_guard<std::mutex> lock(mutex_);
  available_display_scale_[object_id] = scale > 0.0 ? scale : 1.0;
}

void CaptureSessionController::MarkDisplayUnavailable(uint64_t object_id) {
  std::lock_guard<std::mutex> lock(mutex_);
  available_display_scale_.erase(object_id);
}

void CaptureSessionController::NotifyResizeCooldown(uint64_t object_id, int64_t now_ms) {
  std::lock_guard<std::mutex> lock(mutex_);
  resize_cooldown_until_ms_[object_id] = now_ms + kResizeCooldownMs;
}

bool CaptureSessionController::Start(uint64_t object_id, double width, double height, int32_t fps,
                                     int64_t now_ms) {
  if (!std::isfinite(width) || !std::isfinite(height) || width <= 0.0 || height <= 0.0 ||
      width > 16384.0 || height > 16384.0 || fps <= 0) {
    return false;
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (destroying_) return false;

    // 1. If in 500 ms resize cooldown, merge into pending_restarts with 220 ms delay (WP-7 §4.5).
    if (const auto cd = resize_cooldown_until_ms_.find(object_id);
        cd != resize_cooldown_until_ms_.end() && now_ms < cd->second) {
      pending_restarts_[object_id] = StreamRequest{
          .width = width,
          .height = height,
          .fps = fps,
          .is_stop = false,
          .ready_at_ms = now_ms + kPendingRestartDelayMs,
      };
      return true;
    }

    // 2. If display is currently unavailable (e.g. asleep), park in pending_starts & return true.
    if (!available_display_scale_.contains(object_id)) {
      pending_starts_[object_id] = StreamRequest{
          .width = width,
          .height = height,
          .fps = fps,
          .is_stop = false,
          .ready_at_ms = now_ms,
      };
      return true;
    }

    pending_restarts_.erase(object_id);
    pending_starts_.erase(object_id);
  }
  return StartImmediate(object_id, width, height, fps);
}

void CaptureSessionController::Stop(uint64_t object_id, int64_t now_ms) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (const auto cd = resize_cooldown_until_ms_.find(object_id);
        cd != resize_cooldown_until_ms_.end() && now_ms < cd->second) {
      pending_restarts_[object_id] = StreamRequest{
          .is_stop = true,
          .ready_at_ms = now_ms + kPendingRestartDelayMs,
      };
      return;
    }
    ++per_id_stop_epoch_[object_id];
    pending_restarts_.erase(object_id);
    pending_starts_.erase(object_id);
    active_configs_.erase(object_id);
  }
  if (backend_ != nullptr) {
    backend_->StopCapture(object_id);
  }
}

void CaptureSessionController::StopAll() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    ++stop_all_epoch_;
    pending_restarts_.clear();
    pending_starts_.clear();
    active_configs_.clear();
  }
  if (backend_ != nullptr) {
    backend_->StopAll();
  }
}

void CaptureSessionController::Shutdown() {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    destroying_ = true;
    ++stop_all_epoch_;
    pending_restarts_.clear();
    pending_starts_.clear();
    active_configs_.clear();
  }
  if (backend_ != nullptr) {
    // Cancel any blocking StartCapture (e.g. 60 s portal consent wait) immediately without
    // holding any controller lock!
    backend_->StopAll();
  }
  {
    std::unique_lock<std::mutex> lock(mutex_);
    in_flight_cv_.wait(lock, [this]() { return in_flight_starts_ == 0u; });
  }
  if (backend_ != nullptr) {
    backend_->StopAll();
  }
}

void CaptureSessionController::FlushPendingRestarts(int64_t now_ms) {
  std::vector<uint64_t> stop_ids;
  std::vector<std::pair<uint64_t, StreamRequest>> start_reqs;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (destroying_ || pending_restarts_.empty()) return;
    std::vector<uint64_t> ready_ids;
    for (const auto& [id, req] : pending_restarts_) {
      if (now_ms >= req.ready_at_ms) {
        ready_ids.push_back(id);
      }
    }
    for (const uint64_t id : ready_ids) {
      const auto req = pending_restarts_[id];
      pending_restarts_.erase(id);
      if (req.is_stop) {
        ++per_id_stop_epoch_[id];
        active_configs_.erase(id);
        stop_ids.push_back(id);
      } else if (available_display_scale_.contains(id)) {
        start_reqs.emplace_back(id, req);
      } else {
        pending_starts_[id] = req;
      }
    }
  }
  for (const uint64_t id : stop_ids) {
    if (backend_ != nullptr) backend_->StopCapture(id);
  }
  for (const auto& [id, req] : start_reqs) {
    (void)StartImmediate(id, req.width, req.height, req.fps);
  }
}

void CaptureSessionController::OnSystemWake(int64_t /*now_ms*/) {
  std::vector<std::pair<uint64_t, StreamRequest>> wake_reqs;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (destroying_ || pending_starts_.empty()) return;
    std::vector<uint64_t> wake_ids;
    for (const auto& [id, req] : pending_starts_) {
      if (available_display_scale_.contains(id)) {
        wake_ids.push_back(id);
      }
    }
    for (const uint64_t id : wake_ids) {
      wake_reqs.emplace_back(id, pending_starts_[id]);
      pending_starts_.erase(id);
    }
  }
  for (const auto& [id, req] : wake_reqs) {
    (void)StartImmediate(id, req.width, req.height, req.fps);
  }
}

void CaptureSessionController::HandleReportedSizeChange(uint64_t object_id, double reported_w,
                                                        double reported_h) {
  ICaptureBackend::SizeChangeCallback cb;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto cfg_it = active_configs_.find(object_id);
    if (cfg_it != active_configs_.end()) {
      const double scale = available_display_scale_.contains(object_id)
                               ? available_display_scale_[object_id]
                               : 1.0;
      const double scaled_w = reported_w * scale;
      const double scaled_h = reported_h * scale;
      // WP-7 §4.5: suppress notifications when |reported * scale - configured| < 0.5 px.
      if (std::abs(scaled_w - cfg_it->second.width) < kSizeChangeSuppressionEpsilon &&
          std::abs(scaled_h - cfg_it->second.height) < kSizeChangeSuppressionEpsilon) {
        return;
      }
    }
    cb = on_size_change_;
  }
  if (cb) cb(reported_w, reported_h, object_id);
}

bool CaptureSessionController::HasPendingRestart(uint64_t object_id) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return pending_restarts_.contains(object_id);
}

bool CaptureSessionController::HasPendingStart(uint64_t object_id) const {
  std::lock_guard<std::mutex> lock(mutex_);
  return pending_starts_.contains(object_id);
}

size_t CaptureSessionController::ActiveWorkerCount() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return active_configs_.size();
}

bool CaptureSessionController::StartImmediate(uint64_t object_id, double width, double height,
                                              int32_t fps) {
  if (backend_ == nullptr) return false;
  ICaptureBackend::FrameCallback frame_cb;
  ICaptureBackend::ErrorStoppedCallback err_cb;
  uint64_t generation = 0;
  uint64_t my_stop_all_epoch = 0;
  uint64_t my_id_epoch = 0;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (destroying_) return false;
    my_stop_all_epoch = stop_all_epoch_;
    my_id_epoch = per_id_stop_epoch_[object_id];
    generation = ++next_stream_generation_;
    active_configs_[object_id] = ConfiguredStream{width, height, fps, generation};
    frame_cb = on_frame_;
    err_cb = on_error_stopped_;
    ++in_flight_starts_;
  }

  struct InFlightGuard {
    CaptureSessionController* self = nullptr;
    ~InFlightGuard() {
      std::lock_guard<std::mutex> lock(self->mutex_);
      if (--self->in_flight_starts_ == 0u) {
        self->in_flight_cv_.notify_all();
      }
    }
  } guard{this};

  const bool ok = backend_->StartCapture(
      object_id, width, height, fps, std::move(frame_cb),
      [this, generation, err_cb = std::move(err_cb)](uint64_t stopped_id) {
        {
          std::lock_guard<std::mutex> l(mutex_);
          if (const auto it = active_configs_.find(stopped_id);
              it != active_configs_.end() && it->second.generation == generation) {
            active_configs_.erase(it);
          }
        }
        if (err_cb) err_cb(stopped_id);
      },
      [this](double w, double h, uint64_t id) { HandleReportedSizeChange(id, w, h); });

  bool stop_stale_stream = false;
  bool return_ok = ok;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = active_configs_.find(object_id);
    const bool still_mine = (it != active_configs_.end() && it->second.generation == generation);
    const bool superseded_by_newer =
        (it != active_configs_.end() && it->second.generation != generation);
    const bool stopped_while_starting = destroying_ || (stop_all_epoch_ != my_stop_all_epoch) ||
                                        (per_id_stop_epoch_[object_id] != my_id_epoch);
    if (!ok) {
      if (still_mine) active_configs_.erase(it);
    } else if (stopped_while_starting || superseded_by_newer) {
      if (still_mine) active_configs_.erase(it);
      // Only stop backend stream if no newer Start has taken ownership of object_id.
      stop_stale_stream = !superseded_by_newer;
      return_ok = false;
    }
  }
  if (stop_stale_stream) {
    backend_->StopCapture(object_id);
  }
  return return_ok;
}

}  // namespace openpico::capture
