// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstdint>

#include "ps_rpc/streaming/eye_tracking.pb.h"

#include "openpico/vr/one_euro_filter.h"

namespace openpico::vr {

struct EyeTrackingConfig {
  OneEuroParams gaze_dir_filter{3.0F, 1.5F, 1.0F};
  OneEuroParams foveation_filter{2.5F, 1.2F, 1.0F};
  OneEuroParams openness_filter{4.0F, 0.8F, 1.0F};
  OneEuroParams pupil_filter{1.5F, 0.2F, 1.0F};

  // Half-FOV tangents used when projecting 3D gaze vectors onto [-1, 1] x [-1, 1].
  float tan_half_fov_x = 1.0F;
  float tan_half_fov_y = 1.0F;

  // Blink detection hysteresis thresholds on eye openness [0, 1].
  float blink_enter_openness = 0.20F;
  float blink_exit_openness = 0.35F;

  // Hold foveation coordinates steady while both eyes are blinking.
  bool hold_foveation_on_blink = true;
};

struct EyeTrackingState {
  int64_t timestamp_ns = 0;
  bool valid = false;
  bool left_valid = false;
  bool right_valid = false;
  bool combined_valid = false;

  Vec3 left_gaze_origin{};
  Vec3 right_gaze_origin{};
  Vec3 combined_gaze_origin{};

  Vec3 left_gaze_dir{0.0F, 0.0F, -1.0F};
  Vec3 right_gaze_dir{0.0F, 0.0F, -1.0F};
  Vec3 combined_gaze_dir{0.0F, 0.0F, -1.0F};

  // Normalized 2D foveation focus in [-1, 1] x [-1, 1] for ET-AADT / foveated streaming.
  float foveation_x = 0.0F;
  float foveation_y = 0.0F;

  // Per-eye normalized 2D gaze coordinates in [-1, 1] x [-1, 1].
  float left_gaze_2d_x = 0.0F;
  float left_gaze_2d_y = 0.0F;
  float right_gaze_2d_x = 0.0F;
  float right_gaze_2d_y = 0.0F;

  float left_openness = 1.0F;
  float right_openness = 1.0F;
  bool left_blink = false;
  bool right_blink = false;

  float left_pupil_dilation = 0.0F;
  float right_pupil_dilation = 0.0F;
};

// Processes ps_rpc::EyeTrackingDataEvent streams (PICO extended, OpenXR KHR, and 2D gaze)
// into sanitized, One-Euro-smoothed eye gaze, openness, blink, pupil, and foveation focus.
class EyeTrackingProcessor {
 public:
  explicit EyeTrackingProcessor(const EyeTrackingConfig& config = {}) noexcept;

  void SetConfig(const EyeTrackingConfig& config) noexcept;
  [[nodiscard]] const EyeTrackingConfig& Config() const noexcept { return config_; }

  void Reset() noexcept;

  [[nodiscard]] EyeTrackingState Process(const ps_rpc::EyeTrackingDataEvent& event) noexcept;
  [[nodiscard]] const EyeTrackingState& LastState() const noexcept { return last_state_; }

 private:
  EyeTrackingConfig config_{};

  OneEuroFilterVec3 left_dir_filter_;
  OneEuroFilterVec3 right_dir_filter_;
  OneEuroFilterVec3 combined_dir_filter_;
  OneEuroFilter fov_x_filter_;
  OneEuroFilter fov_y_filter_;
  OneEuroFilter left_openness_filter_;
  OneEuroFilter right_openness_filter_;
  OneEuroFilter left_pupil_filter_;
  OneEuroFilter right_pupil_filter_;

  bool has_timestamp_ = false;
  int64_t last_timestamp_ns_ = 0;
  bool left_blink_ = false;
  bool right_blink_ = false;
  float last_valid_fov_x_ = 0.0F;
  float last_valid_fov_y_ = 0.0F;
  EyeTrackingState last_state_{};
};

}  // namespace openpico::vr
