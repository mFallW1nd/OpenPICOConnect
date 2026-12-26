// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <cstddef>
#include <cstdint>

#include "ps_rpc/streaming/hand_tracking.pb.h"

#include "openpico/common/enums.h"
#include "openpico/vr/one_euro_filter.h"

namespace openpico::vr {

// OpenXR XR_EXT_hand_tracking 26 canonical joints + 5 PICO extended skeleton joints = 31 bones.
enum class HandJointIndex : size_t {
  kPalm = 0,
  kWrist = 1,
  kThumbMetacarpal = 2,
  kThumbProximal = 3,
  kThumbDistal = 4,
  kThumbTip = 5,
  kIndexMetacarpal = 6,
  kIndexProximal = 7,
  kIndexIntermediate = 8,
  kIndexDistal = 9,
  kIndexTip = 10,
  kMiddleMetacarpal = 11,
  kMiddleProximal = 12,
  kMiddleIntermediate = 13,
  kMiddleDistal = 14,
  kMiddleTip = 15,
  kRingMetacarpal = 16,
  kRingProximal = 17,
  kRingIntermediate = 18,
  kRingDistal = 19,
  kRingTip = 20,
  kLittleMetacarpal = 21,
  kLittleProximal = 22,
  kLittleIntermediate = 23,
  kLittleDistal = 24,
  kLittleTip = 25,
  kOpenXrJointCount = 26,
  kPicoJointCount = 31,
};

// Standard OpenXR XrSpaceLocationFlags bits present in HandJointLocation::location_flags.
inline constexpr uint64_t kJointOrientationValidBit = 0x01ULL;
inline constexpr uint64_t kJointPositionValidBit = 0x02ULL;
inline constexpr uint64_t kJointPoseValidMask = kJointOrientationValidBit | kJointPositionValidBit;

// HandAimState::status bits (XR_FB_hand_tracking_aim / PICO HandAimState).
inline constexpr uint64_t kHandAimComputedBit = 0x01ULL;
inline constexpr uint64_t kHandAimValidBit = 0x02ULL;

struct HandGestureConfig {
  OneEuroParams wrist_pos_filter{2.2F, 0.6F, 1.0F};
  OneEuroParams wrist_rot_filter{2.2F, 0.5F, 1.0F};
  OneEuroParams aim_pos_filter{1.6F, 0.45F, 1.0F};
  OneEuroParams aim_rot_filter{1.6F, 0.4F, 1.0F};
  OneEuroParams pinch_pos_filter{2.0F, 0.5F, 1.0F};
  OneEuroParams pinch_rot_filter{2.0F, 0.4F, 1.0F};

  // Steady-pinch click hysteresis and pre-pinch/release anchor lock to prevent click drift.
  float pinch_enter_threshold = 0.78F;
  float pinch_exit_threshold = 0.52F;
  float pinch_anchor_threshold = 0.35F;
  float pinch_anchor_escape_m = 0.035F;
  float pinch_anchor_escape_rad = 0.14F;
  float pinch_release_hold_sec = 0.08F;

  // Geometric fallback thumb-index distance (meters) when aim/interaction pinch value is absent.
  float thumb_index_pinch_close_m = 0.016F;
  float thumb_index_pinch_open_m = 0.068F;

  // Grip / fist curl hysteresis and geometric fallback distances (meters from palm).
  float grip_enter_threshold = 0.72F;
  float grip_exit_threshold = 0.45F;
  float fist_tip_palm_close_m = 0.048F;
  float fist_tip_palm_open_m = 0.115F;

  // Cosine threshold for palm-up orientation detection (palm normal dot world +Y).
  float palm_up_cos_threshold = 0.65F;
};

struct HandControllerEmulation {
  common::SideType side = common::SideType::kUndefined;
  int64_t timestamp_ns = 0;
  bool active = false;
  bool valid = false;
  bool aim_pose_valid = false;
  bool wrist_pose_valid = false;
  bool pinch_pose_valid = false;

  Pose wrist_pose{};
  Pose aim_pose{};
  Pose pinch_pose{};

  float trigger_value = 0.0F;
  bool click_active = false;
  bool anchor_locked = false;

  float grip_value = 0.0F;
  bool grip_active = false;

  bool palm_up = false;
  bool menu_gesture = false;
  uint32_t valid_joint_count = 0U;
};

struct HandEmulationPair {
  HandControllerEmulation left{};
  HandControllerEmulation right{};
};

enum class ActiveHandInputSource : uint8_t {
  kNone = 0,
  kController = 1,
  kHandTracking = 2,
};

// Arbitrates seamless controller <-> bare-hand input switching per hand.
[[nodiscard]] ActiveHandInputSource ResolveActiveInputSource(
    bool controller_active, const HandControllerEmulation& hand) noexcept;

// Processes 31-bone OpenXR/PICO HandJointLocations streams into smoothed, drift-stabilized
// virtual controller emulation states for left and right hands.
class HandGestureEngine {
 public:
  explicit HandGestureEngine(const HandGestureConfig& config = {}) noexcept;

  void SetConfig(const HandGestureConfig& config) noexcept;
  [[nodiscard]] const HandGestureConfig& Config() const noexcept { return config_; }

  void Reset() noexcept;
  void ResetSide(common::SideType side) noexcept;

  [[nodiscard]] HandControllerEmulation ProcessHand(
      const ps_rpc::HandJointLocations& hand) noexcept;
  [[nodiscard]] HandEmulationPair ProcessEvent(
      const ps_rpc::HandJointLocationsEvent& event) noexcept;

  [[nodiscard]] const HandControllerEmulation& LastState(common::SideType side) const noexcept;

 private:
  struct HandSideState {
    OneEuroFilterPose wrist_filter;
    OneEuroFilterPose aim_filter;
    OneEuroFilterPose pinch_filter;

    bool has_timestamp = false;
    int64_t last_timestamp_ns = 0;

    bool click_active = false;
    bool grip_active = false;

    bool anchor_locked = false;
    bool anchor_escaped = false;
    float release_hold_remaining_sec = 0.0F;
    Pose anchor_aim_pose{};

    HandControllerEmulation last_output{};

    void Reset(common::SideType side, const HandGestureConfig& cfg) noexcept;
  };

  HandSideState* StateForSide(common::SideType side) noexcept;
  const HandSideState* StateForSide(common::SideType side) const noexcept;

  HandGestureConfig config_{};
  HandSideState left_state_{};
  HandSideState right_state_{};
  HandControllerEmulation empty_state_{};
};

}  // namespace openpico::vr
