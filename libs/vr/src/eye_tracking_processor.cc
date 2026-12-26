// SPDX-License-Identifier: Apache-2.0
#include "openpico/vr/eye_tracking_processor.h"

#include <algorithm>
#include <cmath>

namespace openpico::vr {

namespace {

constexpr float kDefaultEyeDtSec = 1.0F / 90.0F;
constexpr Vec3 kForwardGaze{0.0F, 0.0F, -1.0F};

Vec3 FromProtoVec(const ps_rpc::Vector& v) noexcept { return {v.x(), v.y(), v.z()}; }

bool TryNormalizeGaze(const ps_rpc::Vector& v, Vec3* out_dir) noexcept {
  const Vec3 raw = FromProtoVec(v);
  if (!IsFinite(raw) || LengthSquared(raw) <= 1.0e-8F) {
    return false;
  }
  *out_dir = NormalizeOr(raw, kForwardGaze);
  return true;
}

void ProjectGazeTo2D(const Vec3& dir, float tan_half_fov_x, float tan_half_fov_y, float* out_x,
                     float* out_y) noexcept {
  const float denom_z = std::max(std::fabs(dir.z), 1.0e-3F);
  const float safe_tx = std::max(tan_half_fov_x, 0.1F);
  const float safe_ty = std::max(tan_half_fov_y, 0.1F);
  *out_x = std::clamp(dir.x / (denom_z * safe_tx), -1.0F, 1.0F);
  *out_y = std::clamp(dir.y / (denom_z * safe_ty), -1.0F, 1.0F);
}

float SanitizeUnit(float v, float fallback) noexcept {
  if (!std::isfinite(v)) {
    return fallback;
  }
  return std::clamp(v, 0.0F, 1.0F);
}

float SanitizeSignedUnit(float v, float fallback) noexcept {
  if (!std::isfinite(v)) {
    return fallback;
  }
  return std::clamp(v, -1.0F, 1.0F);
}

float SanitizePupil(float v) noexcept {
  if (!std::isfinite(v) || v < 0.0F) {
    return 0.0F;
  }
  // Accept normalized [0, 1] or raw millimeter pupil diameter [0, 12] safely without exploding.
  return std::min(v, 12.0F);
}

}  // namespace

EyeTrackingProcessor::EyeTrackingProcessor(const EyeTrackingConfig& config) noexcept
    : config_(config) {
  SetConfig(config);
  Reset();
}

void EyeTrackingProcessor::SetConfig(const EyeTrackingConfig& config) noexcept {
  config_ = config;
  left_dir_filter_.SetParams(config_.gaze_dir_filter);
  right_dir_filter_.SetParams(config_.gaze_dir_filter);
  combined_dir_filter_.SetParams(config_.gaze_dir_filter);
  fov_x_filter_.SetParams(config_.foveation_filter);
  fov_y_filter_.SetParams(config_.foveation_filter);
  left_openness_filter_.SetParams(config_.openness_filter);
  right_openness_filter_.SetParams(config_.openness_filter);
  left_pupil_filter_.SetParams(config_.pupil_filter);
  right_pupil_filter_.SetParams(config_.pupil_filter);
}

void EyeTrackingProcessor::Reset() noexcept {
  left_dir_filter_.Reset();
  right_dir_filter_.Reset();
  combined_dir_filter_.Reset();
  fov_x_filter_.Reset();
  fov_y_filter_.Reset();
  left_openness_filter_.Reset();
  right_openness_filter_.Reset();
  left_pupil_filter_.Reset();
  right_pupil_filter_.Reset();
  has_timestamp_ = false;
  last_timestamp_ns_ = 0;
  left_blink_ = false;
  right_blink_ = false;
  last_valid_fov_x_ = 0.0F;
  last_valid_fov_y_ = 0.0F;
  last_state_ = {};
}

EyeTrackingState EyeTrackingProcessor::Process(const ps_rpc::EyeTrackingDataEvent& event) noexcept {
  float dt_sec = kDefaultEyeDtSec;
  if (event.timestamp_ns() > 0) {
    if (has_timestamp_ && event.timestamp_ns() > last_timestamp_ns_) {
      const double delta_ns = static_cast<double>(event.timestamp_ns() - last_timestamp_ns_);
      dt_sec = static_cast<float>(delta_ns * 1.0e-9);
    }
    last_timestamp_ns_ = event.timestamp_ns();
    has_timestamp_ = true;
  }

  EyeTrackingState state{};
  state.timestamp_ns = event.timestamp_ns();

  Vec3 raw_left_dir = kForwardGaze;
  Vec3 raw_right_dir = kForwardGaze;
  Vec3 raw_combined_dir = kForwardGaze;
  bool has_left_dir = false;
  bool has_right_dir = false;
  bool has_combined_dir = false;
  bool has_foveated_3d = false;
  Vec3 raw_foveated_dir = kForwardGaze;

  float raw_left_open = last_state_.valid ? last_state_.left_openness : 1.0F;
  float raw_right_open = last_state_.valid ? last_state_.right_openness : 1.0F;
  float raw_left_pupil = last_state_.valid ? last_state_.left_pupil_dilation : 0.0F;
  float raw_right_pupil = last_state_.valid ? last_state_.right_pupil_dilation : 0.0F;

  if (event.et_pico_available() && event.has_et_pico()) {
    const auto& pico = event.et_pico();

    if (pico.left_eye_pose_status() != 0 && pico.has_left_eye_gaze_vector() &&
        TryNormalizeGaze(pico.left_eye_gaze_vector(), &raw_left_dir)) {
      has_left_dir = true;
      if (pico.has_left_eye_gaze_position()) {
        const Vec3 origin = FromProtoVec(pico.left_eye_gaze_position());
        if (IsFinite(origin)) {
          state.left_gaze_origin = origin;
        }
      }
    }

    if (pico.right_eye_pose_status() != 0 && pico.has_right_eye_gaze_vector() &&
        TryNormalizeGaze(pico.right_eye_gaze_vector(), &raw_right_dir)) {
      has_right_dir = true;
      if (pico.has_right_eye_gaze_position()) {
        const Vec3 origin = FromProtoVec(pico.right_eye_gaze_position());
        if (IsFinite(origin)) {
          state.right_gaze_origin = origin;
        }
      }
    }

    if (pico.combined_eye_pose_status() != 0 && pico.has_combined_eye_gaze_vector() &&
        TryNormalizeGaze(pico.combined_eye_gaze_vector(), &raw_combined_dir)) {
      has_combined_dir = true;
      if (pico.has_combined_eye_gaze_position()) {
        const Vec3 origin = FromProtoVec(pico.combined_eye_gaze_position());
        if (IsFinite(origin)) {
          state.combined_gaze_origin = origin;
        }
      }
    }

    if (pico.foveated_gaze_tracking_state() > 0 && pico.has_foveated_gaze_direction() &&
        TryNormalizeGaze(pico.foveated_gaze_direction(), &raw_foveated_dir)) {
      has_foveated_3d = true;
    }

    raw_left_open = SanitizeUnit(pico.left_eye_openness(), raw_left_open);
    raw_right_open = SanitizeUnit(pico.right_eye_openness(), raw_right_open);
    raw_left_pupil = SanitizePupil(pico.left_eye_pupil_dilation());
    raw_right_pupil = SanitizePupil(pico.right_eye_pupil_dilation());
  }

  // Fallback to OpenXR KHR gaze pose if PICO combined gaze is unavailable.
  if (!has_combined_dir && event.et_khr_available() && event.has_et_khr()) {
    const auto& khr = event.et_khr();
    if (khr.has_rotation()) {
      const Quaternion rot{khr.rotation().x(), khr.rotation().y(), khr.rotation().z(),
                           khr.rotation().w()};
      if (IsFinite(rot) && Dot(rot, rot) > 1.0e-12F) {
        raw_combined_dir = NormalizeOr(RotateVec3(rot, kForwardGaze), kForwardGaze);
        has_combined_dir = true;
      }
    }
    if (khr.has_position()) {
      const Vec3 origin = FromProtoVec(khr.position());
      if (IsFinite(origin)) {
        state.combined_gaze_origin = origin;
      }
    }
  }

  // Synthesize combined gaze from individual eyes if needed.
  if (!has_combined_dir && (has_left_dir || has_right_dir)) {
    if (has_left_dir && has_right_dir) {
      raw_combined_dir = NormalizeOr(raw_left_dir + raw_right_dir, kForwardGaze);
    } else {
      raw_combined_dir = has_left_dir ? raw_left_dir : raw_right_dir;
    }
    has_combined_dir = true;
  }

  // Apply One Euro smoothing to gaze directions.
  if (has_left_dir) {
    state.left_gaze_dir =
        NormalizeOr(left_dir_filter_.Filter(raw_left_dir, dt_sec), kForwardGaze);
    state.left_valid = true;
  }
  if (has_right_dir) {
    state.right_gaze_dir =
        NormalizeOr(right_dir_filter_.Filter(raw_right_dir, dt_sec), kForwardGaze);
    state.right_valid = true;
  }
  if (has_combined_dir) {
    state.combined_gaze_dir =
        NormalizeOr(combined_dir_filter_.Filter(raw_combined_dir, dt_sec), kForwardGaze);
    state.combined_valid = true;
  }

  // Smooth openness & pupil dilation and evaluate blink hysteresis.
  state.left_openness =
      std::clamp(left_openness_filter_.Filter(raw_left_open, dt_sec), 0.0F, 1.0F);
  state.right_openness =
      std::clamp(right_openness_filter_.Filter(raw_right_open, dt_sec), 0.0F, 1.0F);
  state.left_pupil_dilation =
      std::max(0.0F, left_pupil_filter_.Filter(raw_left_pupil, dt_sec));
  state.right_pupil_dilation =
      std::max(0.0F, right_pupil_filter_.Filter(raw_right_pupil, dt_sec));

  if (!left_blink_ && std::min(raw_left_open, state.left_openness) < config_.blink_enter_openness) {
    left_blink_ = true;
  } else if (left_blink_ && raw_left_open > config_.blink_exit_openness &&
             state.left_openness > config_.blink_exit_openness) {
    left_blink_ = false;
  }
  if (!right_blink_ &&
      std::min(raw_right_open, state.right_openness) < config_.blink_enter_openness) {
    right_blink_ = true;
  } else if (right_blink_ && raw_right_open > config_.blink_exit_openness &&
             state.right_openness > config_.blink_exit_openness) {
    right_blink_ = false;
  }
  state.left_blink = left_blink_;
  state.right_blink = right_blink_;

  // Compute per-eye 2D gaze coordinates & foveation focus in [-1, 1] x [-1, 1].
  bool has_2d_sample = false;
  float raw_fov_x = 0.0F;
  float raw_fov_y = 0.0F;

  if (state.left_valid) {
    ProjectGazeTo2D(state.left_gaze_dir, config_.tan_half_fov_x, config_.tan_half_fov_y,
                    &state.left_gaze_2d_x, &state.left_gaze_2d_y);
  }
  if (state.right_valid) {
    ProjectGazeTo2D(state.right_gaze_dir, config_.tan_half_fov_x, config_.tan_half_fov_y,
                    &state.right_gaze_2d_x, &state.right_gaze_2d_y);
  }

  const bool has_explicit_2d =
      event.has_gaze_data() && std::isfinite(event.gaze_data().left_eye_gaze_x()) &&
      std::isfinite(event.gaze_data().left_eye_gaze_y()) &&
      std::isfinite(event.gaze_data().right_eye_gaze_x()) &&
      std::isfinite(event.gaze_data().right_eye_gaze_y());

  if (has_explicit_2d && !state.left_valid && !state.right_valid) {
    state.left_gaze_2d_x = SanitizeSignedUnit(event.gaze_data().left_eye_gaze_x(), 0.0F);
    state.left_gaze_2d_y = SanitizeSignedUnit(event.gaze_data().left_eye_gaze_y(), 0.0F);
    state.right_gaze_2d_x = SanitizeSignedUnit(event.gaze_data().right_eye_gaze_x(), 0.0F);
    state.right_gaze_2d_y = SanitizeSignedUnit(event.gaze_data().right_eye_gaze_y(), 0.0F);
    raw_fov_x = 0.5F * (state.left_gaze_2d_x + state.right_gaze_2d_x);
    raw_fov_y = 0.5F * (state.left_gaze_2d_y + state.right_gaze_2d_y);
    has_2d_sample = true;
  } else if (has_foveated_3d) {
    ProjectGazeTo2D(raw_foveated_dir, config_.tan_half_fov_x, config_.tan_half_fov_y, &raw_fov_x,
                    &raw_fov_y);
    has_2d_sample = true;
  } else if (state.combined_valid) {
    ProjectGazeTo2D(state.combined_gaze_dir, config_.tan_half_fov_x, config_.tan_half_fov_y,
                    &raw_fov_x, &raw_fov_y);
    if (!state.left_valid) {
      state.left_gaze_2d_x = raw_fov_x;
      state.left_gaze_2d_y = raw_fov_y;
    }
    if (!state.right_valid) {
      state.right_gaze_2d_x = raw_fov_x;
      state.right_gaze_2d_y = raw_fov_y;
    }
    has_2d_sample = true;
  }

  const bool both_blinking = state.left_blink && state.right_blink;
  if (has_2d_sample) {
    if (both_blinking && config_.hold_foveation_on_blink) {
      state.foveation_x = last_valid_fov_x_;
      state.foveation_y = last_valid_fov_y_;
    } else {
      state.foveation_x = std::clamp(fov_x_filter_.Filter(raw_fov_x, dt_sec), -1.0F, 1.0F);
      state.foveation_y = std::clamp(fov_y_filter_.Filter(raw_fov_y, dt_sec), -1.0F, 1.0F);
      last_valid_fov_x_ = state.foveation_x;
      last_valid_fov_y_ = state.foveation_y;
    }
  } else {
    state.foveation_x = last_valid_fov_x_;
    state.foveation_y = last_valid_fov_y_;
  }

  state.valid = state.left_valid || state.right_valid || state.combined_valid || has_2d_sample;
  last_state_ = state;
  return state;
}

}  // namespace openpico::vr
