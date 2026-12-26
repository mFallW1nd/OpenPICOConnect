// SPDX-License-Identifier: Apache-2.0
#include "openpico/vr/hand_gesture_engine.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>

#include "openpico/common/proto_cvt.h"

namespace openpico::vr {

namespace {

constexpr float kDefaultFallbackDtSec = 1.0F / 90.0F;

Vec3 FromProtoVec(const ps_rpc::Vector& v) noexcept { return {v.x(), v.y(), v.z()}; }

Quaternion FromProtoQuat(const ps_rpc::Quaternion& q) noexcept {
  return NormalizeOrIdentity({q.x(), q.y(), q.z(), q.w()});
}

Pose FromProtoPose(const ps_rpc::Pose& p) noexcept {
  return {FromProtoQuat(p.orientation()), FromProtoVec(p.position())};
}

bool HasValidJoint(const ps_rpc::HandJointLocations& hand, HandJointIndex idx,
                   Pose* out_pose) noexcept {
  const auto index = static_cast<int>(static_cast<size_t>(idx));
  if (index < 0 || index >= hand.joint_locations_size()) {
    return false;
  }
  const auto& joint = hand.joint_locations(index);
  const bool flags_ok = (joint.location_flags() == 0ULL) ||
                        ((joint.location_flags() & kJointPoseValidMask) == kJointPoseValidMask);
  if (!flags_ok || !joint.has_pose()) {
    return false;
  }
  const Pose p = FromProtoPose(joint.pose());
  if (!IsFinite(p)) {
    return false;
  }
  if (out_pose != nullptr) {
    *out_pose = p;
  }
  return true;
}

float ComputeGeometricPinchStrength(const ps_rpc::HandJointLocations& hand,
                                    const HandGestureConfig& cfg) noexcept {
  Pose thumb_tip{};
  Pose index_tip{};
  if (!HasValidJoint(hand, HandJointIndex::kThumbTip, &thumb_tip) ||
      !HasValidJoint(hand, HandJointIndex::kIndexTip, &index_tip)) {
    return 0.0F;
  }
  const float dist = Length(thumb_tip.position - index_tip.position);
  const float span = std::max(cfg.thumb_index_pinch_open_m - cfg.thumb_index_pinch_close_m, 1e-4F);
  return std::clamp((cfg.thumb_index_pinch_open_m - dist) / span, 0.0F, 1.0F);
}

float ComputeGeometricGripStrength(const ps_rpc::HandJointLocations& hand,
                                   const HandGestureConfig& cfg) noexcept {
  Pose palm{};
  if (!HasValidJoint(hand, HandJointIndex::kPalm, &palm)) {
    return 0.0F;
  }
  constexpr std::array<HandJointIndex, 3> kCurlTips{
      HandJointIndex::kMiddleTip,
      HandJointIndex::kRingTip,
      HandJointIndex::kLittleTip,
  };
  float sum_curl = 0.0F;
  uint32_t valid_tips = 0U;
  const float span = std::max(cfg.fist_tip_palm_open_m - cfg.fist_tip_palm_close_m, 1e-4F);
  for (const HandJointIndex tip_idx : kCurlTips) {
    Pose tip{};
    if (!HasValidJoint(hand, tip_idx, &tip)) {
      continue;
    }
    const float dist = Length(tip.position - palm.position);
    sum_curl += std::clamp((cfg.fist_tip_palm_open_m - dist) / span, 0.0F, 1.0F);
    ++valid_tips;
  }
  if (valid_tips == 0U) {
    return 0.0F;
  }
  return std::clamp(sum_curl / static_cast<float>(valid_tips), 0.0F, 1.0F);
}

float ClampUnitFinite(float v) noexcept {
  if (!std::isfinite(v)) {
    return 0.0F;
  }
  return std::clamp(v, 0.0F, 1.0F);
}

}  // namespace

ActiveHandInputSource ResolveActiveInputSource(bool controller_active,
                                               const HandControllerEmulation& hand) noexcept {
  if (controller_active) {
    return ActiveHandInputSource::kController;
  }
  if (hand.active && hand.valid) {
    return ActiveHandInputSource::kHandTracking;
  }
  return ActiveHandInputSource::kNone;
}

void HandGestureEngine::HandSideState::Reset(common::SideType side,
                                             const HandGestureConfig& cfg) noexcept {
  wrist_filter.SetParams(cfg.wrist_pos_filter, cfg.wrist_rot_filter);
  aim_filter.SetParams(cfg.aim_pos_filter, cfg.aim_rot_filter);
  pinch_filter.SetParams(cfg.pinch_pos_filter, cfg.pinch_rot_filter);
  wrist_filter.Reset();
  aim_filter.Reset();
  pinch_filter.Reset();
  has_timestamp = false;
  last_timestamp_ns = 0;
  click_active = false;
  grip_active = false;
  anchor_locked = false;
  anchor_escaped = false;
  release_hold_remaining_sec = 0.0F;
  anchor_aim_pose = {};
  last_output = {};
  last_output.side = side;
}

HandGestureEngine::HandGestureEngine(const HandGestureConfig& config) noexcept : config_(config) {
  Reset();
}

void HandGestureEngine::SetConfig(const HandGestureConfig& config) noexcept {
  config_ = config;
  left_state_.wrist_filter.SetParams(config_.wrist_pos_filter, config_.wrist_rot_filter);
  left_state_.aim_filter.SetParams(config_.aim_pos_filter, config_.aim_rot_filter);
  left_state_.pinch_filter.SetParams(config_.pinch_pos_filter, config_.pinch_rot_filter);
  right_state_.wrist_filter.SetParams(config_.wrist_pos_filter, config_.wrist_rot_filter);
  right_state_.aim_filter.SetParams(config_.aim_pos_filter, config_.aim_rot_filter);
  right_state_.pinch_filter.SetParams(config_.pinch_pos_filter, config_.pinch_rot_filter);
}

void HandGestureEngine::Reset() noexcept {
  left_state_.Reset(common::SideType::kLeft, config_);
  right_state_.Reset(common::SideType::kRight, config_);
}

void HandGestureEngine::ResetSide(common::SideType side) noexcept {
  if (auto* state = StateForSide(side); state != nullptr) {
    state->Reset(side, config_);
  }
}

HandGestureEngine::HandSideState* HandGestureEngine::StateForSide(common::SideType side) noexcept {
  if (side == common::SideType::kLeft) {
    return &left_state_;
  }
  if (side == common::SideType::kRight) {
    return &right_state_;
  }
  return nullptr;
}

const HandGestureEngine::HandSideState* HandGestureEngine::StateForSide(
    common::SideType side) const noexcept {
  if (side == common::SideType::kLeft) {
    return &left_state_;
  }
  if (side == common::SideType::kRight) {
    return &right_state_;
  }
  return nullptr;
}

const HandControllerEmulation& HandGestureEngine::LastState(common::SideType side) const noexcept {
  if (const auto* state = StateForSide(side); state != nullptr) {
    return state->last_output;
  }
  return empty_state_;
}

HandControllerEmulation HandGestureEngine::ProcessHand(
    const ps_rpc::HandJointLocations& hand) noexcept {
  const common::SideType side = common::cvt::FromProto(hand.side_type());
  HandSideState* state = StateForSide(side);
  if (state == nullptr) {
    HandControllerEmulation invalid{};
    invalid.side = side;
    invalid.timestamp_ns = hand.timestamp_ns();
    return invalid;
  }

  if (!hand.is_active()) {
    state->Reset(side, config_);
    state->last_output.timestamp_ns = hand.timestamp_ns();
    return state->last_output;
  }

  float dt_sec = kDefaultFallbackDtSec;
  if (hand.timestamp_ns() > 0) {
    if (state->has_timestamp && hand.timestamp_ns() > state->last_timestamp_ns) {
      const double delta_ns = static_cast<double>(hand.timestamp_ns() - state->last_timestamp_ns);
      dt_sec = static_cast<float>(delta_ns * 1.0e-9);
    }
    state->last_timestamp_ns = hand.timestamp_ns();
    state->has_timestamp = true;
  }

  HandControllerEmulation out{};
  out.side = side;
  out.timestamp_ns = hand.timestamp_ns();
  out.active = true;

  const int joint_limit =
      std::min(hand.joint_locations_size(),
               static_cast<int>(static_cast<size_t>(HandJointIndex::kPicoJointCount)));
  uint32_t valid_joints = 0U;
  for (int i = 0; i < joint_limit; ++i) {
    const auto& j = hand.joint_locations(i);
    const bool flags_ok = (j.location_flags() == 0ULL) ||
                          ((j.location_flags() & kJointPoseValidMask) == kJointPoseValidMask);
    if (flags_ok && j.has_pose() && IsFinite(FromProtoPose(j.pose()))) {
      ++valid_joints;
    }
  }
  out.valid_joint_count = valid_joints;

  // 1. Wrist pose (preferred joint kWrist, fallback kPalm).
  Pose raw_wrist{};
  bool has_wrist = HasValidJoint(hand, HandJointIndex::kWrist, &raw_wrist);
  if (!has_wrist) {
    has_wrist = HasValidJoint(hand, HandJointIndex::kPalm, &raw_wrist);
  }
  if (has_wrist) {
    out.wrist_pose = state->wrist_filter.Filter(raw_wrist, dt_sec);
    out.wrist_pose_valid = true;
  }

  // 2. Pinch pose (prefer interaction_state.pinch.pose, fallback midpoint of thumb/index tips).
  Pose raw_pinch{};
  bool has_pinch = false;
  if (hand.has_interaction_state() && hand.interaction_state().has_pinch() &&
      hand.interaction_state().pinch().pose_valid() &&
      hand.interaction_state().pinch().has_pose()) {
    raw_pinch = FromProtoPose(hand.interaction_state().pinch().pose());
    has_pinch = IsFinite(raw_pinch);
  }
  if (!has_pinch) {
    Pose thumb_tip{};
    Pose index_tip{};
    if (HasValidJoint(hand, HandJointIndex::kThumbTip, &thumb_tip) &&
        HasValidJoint(hand, HandJointIndex::kIndexTip, &index_tip)) {
      raw_pinch.position = Lerp(thumb_tip.position, index_tip.position, 0.5F);
      raw_pinch.orientation = has_wrist ? raw_wrist.orientation : thumb_tip.orientation;
      has_pinch = true;
    }
  }
  if (has_pinch) {
    out.pinch_pose = state->pinch_filter.Filter(raw_pinch, dt_sec);
    out.pinch_pose_valid = true;
  }

  // 3. Raw aim pose (prefer HandAimState, then interaction_state.aim_activate, then wrist).
  Pose raw_aim{};
  bool has_aim = false;
  if (hand.has_aim_state() && hand.aim_state().has_aim_pose()) {
    const uint64_t st = hand.aim_state().status();
    const bool aim_status_ok =
        (st == 0ULL) || ((st & (kHandAimComputedBit | kHandAimValidBit)) != 0ULL);
    if (aim_status_ok) {
      raw_aim = FromProtoPose(hand.aim_state().aim_pose());
      has_aim = IsFinite(raw_aim);
    }
  }
  if (!has_aim && hand.has_interaction_state() && hand.interaction_state().has_aim_activate() &&
      hand.interaction_state().aim_activate().pose_valid() &&
      hand.interaction_state().aim_activate().has_pose()) {
    raw_aim = FromProtoPose(hand.interaction_state().aim_activate().pose());
    has_aim = IsFinite(raw_aim);
  }
  if (!has_aim && has_wrist) {
    raw_aim = raw_wrist;
    has_aim = true;
  }

  // 4. Pinch strength & steady-pinch hysteresis.
  float pinch_val = 0.0F;
  bool has_explicit_pinch = false;
  if (hand.has_interaction_state() && hand.interaction_state().has_pinch() &&
      (hand.interaction_state().pinch().active() || hand.interaction_state().pinch().ready())) {
    pinch_val = ClampUnitFinite(hand.interaction_state().pinch().value());
    has_explicit_pinch = true;
  }
  if (hand.has_aim_state()) {
    const float aim_pinch = std::max(ClampUnitFinite(hand.aim_state().pinch_strength_index()),
                                     ClampUnitFinite(hand.aim_state().click_strength()));
    if (aim_pinch > 0.0F || hand.aim_state().status() != 0ULL) {
      pinch_val = has_explicit_pinch ? std::max(pinch_val, aim_pinch) : aim_pinch;
      has_explicit_pinch = true;
    }
  }
  if (!has_explicit_pinch) {
    pinch_val = ComputeGeometricPinchStrength(hand, config_);
  }
  out.trigger_value = pinch_val;

  const bool prev_click = state->click_active;
  if (!state->click_active) {
    if (pinch_val >= config_.pinch_enter_threshold) {
      state->click_active = true;
    }
  } else {
    if (pinch_val <= config_.pinch_exit_threshold) {
      state->click_active = false;
      state->release_hold_remaining_sec = config_.pinch_release_hold_sec;
    }
  }
  out.click_active = state->click_active;

  if (state->release_hold_remaining_sec > 0.0F && !state->click_active) {
    state->release_hold_remaining_sec =
        std::max(0.0F, state->release_hold_remaining_sec - std::min(dt_sec, 0.25F));
  }

  // 5. Smooth aim pose + steady-pinch anchor lock to eliminate click/release cursor drift.
  if (has_aim) {
    const Pose smoothed_aim = state->aim_filter.Filter(raw_aim, dt_sec);
    const bool in_pinch_ramp =
        (pinch_val >= config_.pinch_anchor_threshold) || state->click_active ||
        (state->release_hold_remaining_sec > 0.0F);

    if (in_pinch_ramp) {
      if (!state->anchor_locked && !state->anchor_escaped) {
        state->anchor_aim_pose =
            (prev_click || state->last_output.aim_pose_valid) ? state->last_output.aim_pose
                                                              : smoothed_aim;
        state->anchor_locked = true;
      }
      if (state->anchor_locked) {
        const float pos_drift = Length(smoothed_aim.position - state->anchor_aim_pose.position);
        const float rot_drift =
            AngularDistanceRad(smoothed_aim.orientation, state->anchor_aim_pose.orientation);
        if (pos_drift > config_.pinch_anchor_escape_m ||
            rot_drift > config_.pinch_anchor_escape_rad) {
          state->anchor_locked = false;
          state->anchor_escaped = true;
        }
      }
    } else {
      state->anchor_locked = false;
      state->anchor_escaped = false;
    }

    out.anchor_locked = state->anchor_locked;
    out.aim_pose = state->anchor_locked ? state->anchor_aim_pose : smoothed_aim;
    out.aim_pose_valid = true;
  }

  // 6. Grip / fist detection from interaction grasp state or finger curl geometry.
  float grip_val = 0.0F;
  bool has_explicit_grip = false;
  if (hand.has_interaction_state() && hand.interaction_state().has_grasp() &&
      (hand.interaction_state().grasp().active() || hand.interaction_state().grasp().ready())) {
    grip_val = ClampUnitFinite(hand.interaction_state().grasp().value());
    has_explicit_grip = true;
  }
  if (!has_explicit_grip) {
    const float geom_grip = ComputeGeometricGripStrength(hand, config_);
    float aim_curl = 0.0F;
    if (hand.has_aim_state()) {
      aim_curl = (ClampUnitFinite(hand.aim_state().pinch_strength_middle()) +
                  ClampUnitFinite(hand.aim_state().pinch_strength_ring()) +
                  ClampUnitFinite(hand.aim_state().pinch_strength_little())) /
                 3.0F;
    }
    grip_val = std::max(geom_grip, aim_curl);
  }
  out.grip_value = grip_val;

  if (!state->grip_active) {
    if (grip_val >= config_.grip_enter_threshold) {
      state->grip_active = true;
    }
  } else {
    if (grip_val <= config_.grip_exit_threshold) {
      state->grip_active = false;
    }
  }
  out.grip_active = state->grip_active;

  // 7. Palm-up orientation detection (OpenXR palm joint local -Y points out of the palm).
  Pose palm_pose{};
  bool has_palm = HasValidJoint(hand, HandJointIndex::kPalm, &palm_pose);
  if (!has_palm && has_wrist) {
    palm_pose = out.wrist_pose;
    has_palm = true;
  }
  if (has_palm) {
    const Vec3 palm_normal = RotateVec3(palm_pose.orientation, Vec3{0.0F, -1.0F, 0.0F});
    out.palm_up = (palm_normal.y >= config_.palm_up_cos_threshold);
  }

  // Left palm-up + index pinch triggers the system/dashboard menu gesture.
  out.menu_gesture = (side == common::SideType::kLeft) && out.palm_up && out.click_active;
  out.valid = out.aim_pose_valid || out.wrist_pose_valid || (out.valid_joint_count > 0U);

  state->last_output = out;
  return out;
}

HandEmulationPair HandGestureEngine::ProcessEvent(
    const ps_rpc::HandJointLocationsEvent& event) noexcept {
  HandEmulationPair pair{};
  pair.left = left_state_.last_output;
  pair.right = right_state_.last_output;
  for (const auto& hand : event.hand_joints()) {
    const HandControllerEmulation emu = ProcessHand(hand);
    if (emu.side == common::SideType::kLeft) {
      pair.left = emu;
    } else if (emu.side == common::SideType::kRight) {
      pair.right = emu;
    }
  }
  return pair;
}

}  // namespace openpico::vr
