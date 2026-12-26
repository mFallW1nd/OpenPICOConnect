// SPDX-License-Identifier: Apache-2.0
#include <cmath>
#include <limits>

#include <gtest/gtest.h>

#include "openpico/vr/eye_tracking_processor.h"
#include "openpico/vr/hand_gesture_engine.h"
#include "openpico/vr/one_euro_filter.h"

namespace openpico::vr {
namespace {

constexpr float kPi = 3.14159265358979323846F;

Quaternion FromAxisAngle(const Vec3& axis, float rad) noexcept {
  const Vec3 n = NormalizeOr(axis, Vec3{0.0F, 1.0F, 0.0F});
  const float half = rad * 0.5F;
  const float s = std::sin(half);
  return NormalizeOrIdentity({n.x * s, n.y * s, n.z * s, std::cos(half)});
}

ps_rpc::HandJointLocations MakeHandSample(ps_rpc::SideType side, int64_t ts_ns, const Vec3& aim_pos,
                                          float pinch, float grip, bool palm_up) {
  ps_rpc::HandJointLocations hand;
  hand.set_side_type(side);
  hand.set_timestamp_ns(ts_ns);
  hand.set_is_active(true);

  const Quaternion palm_rot =
      palm_up ? FromAxisAngle({1.0F, 0.0F, 0.0F}, kPi) : Quaternion::Identity();

  for (size_t i = 0U; i < static_cast<size_t>(HandJointIndex::kPicoJointCount); ++i) {
    auto* j = hand.add_joint_locations();
    j->set_location_flags(kJointPoseValidMask);
    j->mutable_pose()->mutable_position()->set_x(aim_pos.x);
    j->mutable_pose()->mutable_position()->set_y(aim_pos.y);
    j->mutable_pose()->mutable_position()->set_z(aim_pos.z);
    j->mutable_pose()->mutable_orientation()->set_x(palm_rot.x);
    j->mutable_pose()->mutable_orientation()->set_y(palm_rot.y);
    j->mutable_pose()->mutable_orientation()->set_z(palm_rot.z);
    j->mutable_pose()->mutable_orientation()->set_w(palm_rot.w);
    j->set_radius(0.01F);
  }

  auto* aim = hand.mutable_aim_state();
  aim->set_status(kHandAimComputedBit | kHandAimValidBit);
  aim->mutable_aim_pose()->mutable_position()->set_x(aim_pos.x);
  aim->mutable_aim_pose()->mutable_position()->set_y(aim_pos.y);
  aim->mutable_aim_pose()->mutable_position()->set_z(aim_pos.z);
  aim->mutable_aim_pose()->mutable_orientation()->set_w(1.0F);
  aim->set_pinch_strength_index(pinch);
  aim->set_click_strength(pinch);

  auto* grasp = hand.mutable_interaction_state()->mutable_grasp();
  grasp->set_active(true);
  grasp->set_ready(true);
  grasp->set_value(grip);
  return hand;
}

TEST(OneEuroFilterTest, SanitizesInvalidParamsAndResetsCleanly) {
  OneEuroParams bad{};
  bad.min_cutoff = -5.0F;
  bad.beta = std::numeric_limits<float>::quiet_NaN();
  bad.d_cutoff = 0.0F;
  bad.min_dt = -1.0F;
  bad.max_dt = -2.0F;

  OneEuroFilter f(bad);
  EXPECT_GT(f.Params().min_cutoff, 0.0F);
  EXPECT_GE(f.Params().beta, 0.0F);
  EXPECT_GT(f.Params().d_cutoff, 0.0F);
  EXPECT_GT(f.Params().min_dt, 0.0F);
  EXPECT_GE(f.Params().max_dt, f.Params().min_dt);

  EXPECT_FALSE(f.IsInitialized());
  EXPECT_FLOAT_EQ(f.Filter(2.5F, 1.0F / 90.0F), 2.5F);
  EXPECT_TRUE(f.IsInitialized());
  EXPECT_FLOAT_EQ(f.Filter(std::numeric_limits<float>::quiet_NaN(), 1.0F / 90.0F), 2.5F);

  f.Reset();
  EXPECT_FALSE(f.IsInitialized());
  EXPECT_FLOAT_EQ(f.Filter(7.0F, 1.0F / 90.0F), 7.0F);
}

TEST(OneEuroFilterTest, SuppressesJitterWhileTrackingFastMotion) {
  OneEuroFilter slow_filter(OneEuroParams{1.0F, 0.0F, 1.0F});
  OneEuroFilter adaptive_filter(OneEuroParams{1.0F, 5.0F, 1.0F});
  constexpr float kDt = 1.0F / 90.0F;

  // Jitter around 0.0 should be strongly attenuated.
  float max_abs = 0.0F;
  for (int i = 0; i < 60; ++i) {
    const float sample = (i % 2 == 0) ? 0.02F : -0.02F;
    const float y = adaptive_filter.Filter(sample, kDt);
    if (i > 10) {
      max_abs = std::max(max_abs, std::fabs(y));
    }
  }
  EXPECT_LT(max_abs, 0.012F);

  // Fast ramp: beta > 0 should lag significantly less than beta == 0.
  slow_filter.Reset();
  adaptive_filter.Reset();
  float slow_y = 0.0F;
  float fast_y = 0.0F;
  for (int i = 0; i <= 30; ++i) {
    const float target = static_cast<float>(i) * 0.1F;
    slow_y = slow_filter.Filter(target, kDt);
    fast_y = adaptive_filter.Filter(target, kDt);
  }
  EXPECT_GT(fast_y, slow_y + 0.25F);
  EXPECT_NEAR(fast_y, 3.0F, 0.15F);
}

TEST(OneEuroFilterTest, Vec3AndQuaternionAntipodalContinuity) {
  OneEuroFilterVec3 vfilter(OneEuroParams{2.0F, 1.0F, 1.0F});
  const Vec3 v0 = vfilter.Filter({1.0F, 2.0F, 3.0F}, 1.0F / 90.0F);
  EXPECT_EQ(v0, (Vec3{1.0F, 2.0F, 3.0F}));
  const Vec3 v1 = vfilter.Filter({2.0F, 2.0F, 3.0F}, 1.0F / 90.0F);
  EXPECT_GT(v1.x, 1.0F);
  EXPECT_LT(v1.x, 2.0F);

  OneEuroFilterQuaternion qfilter(OneEuroParams{2.0F, 0.5F, 1.0F}, true);
  const Quaternion q_start = FromAxisAngle({0.0F, 1.0F, 0.0F}, 0.2F);
  const Quaternion q_antipodal = Negate(FromAxisAngle({0.0F, 1.0F, 0.0F}, 0.25F));

  const Quaternion q0 = qfilter.Filter(q_start, 1.0F / 90.0F);
  const Quaternion q1 = qfilter.Filter(q_antipodal, 1.0F / 90.0F);
  // Antipodal sign flip must stay within the small 0.05 rad arc rather than wrapping 360 deg.
  EXPECT_LT(AngularDistanceRad(q0, q1), 0.06F);
  EXPECT_NEAR(Dot(q1, q1), 1.0F, 1.0e-5F);

  // Verify NLERP mode as well.
  qfilter.SetUseSlerp(false);
  const Quaternion q2 = qfilter.Filter(q_antipodal, 1.0F / 90.0F);
  EXPECT_LT(AngularDistanceRad(q1, q2), 0.05F);
}

TEST(HandGestureEngineTest, SteadyPinchAnchorStabilizesClickAndAllowsDragEscape) {
  HandGestureEngine engine;
  int64_t ts = 1'000'000'000LL;
  constexpr int64_t kStepNs = 11'111'111LL;

  // Establish steady aim at (0.2, 1.3, -0.5).
  HandControllerEmulation out{};
  for (int i = 0; i < 15; ++i) {
    out = engine.ProcessHand(
        MakeHandSample(ps_rpc::kSideRight, ts, {0.20F, 1.30F, -0.50F}, 0.05F, 0.0F, false));
    ts += kStepNs;
  }
  EXPECT_TRUE(out.valid);
  EXPECT_FALSE(out.click_active);
  EXPECT_FALSE(out.anchor_locked);
  EXPECT_EQ(out.valid_joint_count, 31U);
  const Vec3 pre_pinch_pos = out.aim_pose.position;

  // Begin pinch ramp with subtle finger-induced hand jitter (8mm) -> anchor should lock.
  out = engine.ProcessHand(
      MakeHandSample(ps_rpc::kSideRight, ts, {0.208F, 1.295F, -0.50F}, 0.50F, 0.0F, false));
  ts += kStepNs;
  EXPECT_TRUE(out.anchor_locked);
  EXPECT_FALSE(out.click_active);
  EXPECT_LT(Length(out.aim_pose.position - pre_pinch_pos), 1.0e-4F);

  // Cross click enter threshold (0.78) with jitter -> click activates with zero drift.
  out = engine.ProcessHand(
      MakeHandSample(ps_rpc::kSideRight, ts, {0.212F, 1.292F, -0.50F}, 0.85F, 0.0F, false));
  ts += kStepNs;
  EXPECT_TRUE(out.click_active);
  EXPECT_TRUE(out.anchor_locked);
  EXPECT_LT(Length(out.aim_pose.position - pre_pinch_pos), 1.0e-4F);

  // Hysteresis: drop to 0.60 (> 0.52 exit) -> stays clicked.
  out = engine.ProcessHand(
      MakeHandSample(ps_rpc::kSideRight, ts, {0.210F, 1.295F, -0.50F}, 0.60F, 0.0F, false));
  ts += kStepNs;
  EXPECT_TRUE(out.click_active);

  // Deliberate drag > 35mm escapes anchor lock smoothly.
  for (int i = 0; i < 20; ++i) {
    out = engine.ProcessHand(
        MakeHandSample(ps_rpc::kSideRight, ts, {0.35F, 1.30F, -0.50F}, 0.90F, 0.0F, false));
    ts += kStepNs;
  }
  EXPECT_FALSE(out.anchor_locked);
  EXPECT_GT(out.aim_pose.position.x, 0.25F);

  // Release click below 0.52 -> click deactivates cleanly.
  out = engine.ProcessHand(
      MakeHandSample(ps_rpc::kSideRight, ts, {0.35F, 1.30F, -0.50F}, 0.10F, 0.0F, false));
  EXPECT_FALSE(out.click_active);
}

TEST(HandGestureEngineTest, PalmUpLeftMenuGestureGripAndControllerArbitration) {
  HandGestureEngine engine;
  ps_rpc::HandJointLocationsEvent ev;
  *ev.add_hand_joints() =
      MakeHandSample(ps_rpc::kSideLeft, 1'000'000'000LL, {-0.2F, 1.2F, -0.4F}, 0.90F, 0.85F, true);
  *ev.add_hand_joints() =
      MakeHandSample(ps_rpc::kSideRight, 1'000'000'000LL, {0.2F, 1.2F, -0.4F}, 0.90F, 0.10F, true);

  const HandEmulationPair pair = engine.ProcessEvent(ev);
  EXPECT_TRUE(pair.left.palm_up);
  EXPECT_TRUE(pair.left.click_active);
  EXPECT_TRUE(pair.left.menu_gesture);
  EXPECT_TRUE(pair.left.grip_active);

  // Right palm-up pinch must NOT trigger the left-hand system/dashboard menu gesture.
  EXPECT_TRUE(pair.right.palm_up);
  EXPECT_TRUE(pair.right.click_active);
  EXPECT_FALSE(pair.right.menu_gesture);
  EXPECT_FALSE(pair.right.grip_active);

  EXPECT_EQ(ResolveActiveInputSource(true, pair.left), ActiveHandInputSource::kController);
  EXPECT_EQ(ResolveActiveInputSource(false, pair.left), ActiveHandInputSource::kHandTracking);
  HandControllerEmulation inactive{};
  EXPECT_EQ(ResolveActiveInputSource(false, inactive), ActiveHandInputSource::kNone);
}

TEST(EyeTrackingProcessorTest, ProcessesPicoGazeBlinkHoldAndKhrFallback) {
  EyeTrackingProcessor proc;
  ps_rpc::EyeTrackingDataEvent ev;
  ev.set_timestamp_ns(1'000'000'000LL);
  ev.set_et_pico_available(true);
  auto* pico = ev.mutable_et_pico();
  pico->set_left_eye_pose_status(1);
  pico->set_right_eye_pose_status(1);
  pico->set_combined_eye_pose_status(1);
  pico->mutable_left_eye_gaze_vector()->set_x(0.3F);
  pico->mutable_left_eye_gaze_vector()->set_y(0.2F);
  pico->mutable_left_eye_gaze_vector()->set_z(-1.0F);
  pico->mutable_right_eye_gaze_vector()->set_x(0.3F);
  pico->mutable_right_eye_gaze_vector()->set_y(0.2F);
  pico->mutable_right_eye_gaze_vector()->set_z(-1.0F);
  pico->mutable_combined_eye_gaze_vector()->set_x(0.3F);
  pico->mutable_combined_eye_gaze_vector()->set_y(0.2F);
  pico->mutable_combined_eye_gaze_vector()->set_z(-1.0F);
  pico->set_left_eye_openness(0.95F);
  pico->set_right_eye_openness(0.92F);
  pico->set_left_eye_pupil_dilation(4.2F);
  pico->set_right_eye_pupil_dilation(4.4F);

  const EyeTrackingState s1 = proc.Process(ev);
  EXPECT_TRUE(s1.valid);
  EXPECT_TRUE(s1.left_valid);
  EXPECT_TRUE(s1.right_valid);
  EXPECT_TRUE(s1.combined_valid);
  EXPECT_FALSE(s1.left_blink);
  EXPECT_FALSE(s1.right_blink);
  EXPECT_NEAR(s1.foveation_x, 0.3F, 0.05F);
  EXPECT_NEAR(s1.foveation_y, 0.2F, 0.05F);

  // Trigger a dual-eye blink with downward gaze spike: foveation focus should hold steady.
  for (int i = 1; i <= 15; ++i) {
    ev.set_timestamp_ns(1'000'000'000LL + static_cast<int64_t>(i) * 11'111'111LL);
    pico->set_left_eye_openness(0.05F);
    pico->set_right_eye_openness(0.05F);
    pico->mutable_combined_eye_gaze_vector()->set_x(0.0F);
    pico->mutable_combined_eye_gaze_vector()->set_y(-0.9F);
    pico->mutable_combined_eye_gaze_vector()->set_z(-0.4F);
    const EyeTrackingState sb = proc.Process(ev);
    if (sb.left_blink && sb.right_blink) {
      EXPECT_GT(sb.foveation_y, -0.3F);
    }
  }

  // Verify OpenXR KHR fallback when PICO data is unavailable.
  proc.Reset();
  ps_rpc::EyeTrackingDataEvent khr_ev;
  khr_ev.set_timestamp_ns(2'000'000'000LL);
  khr_ev.set_et_khr_available(true);
  const Quaternion yaw_left = FromAxisAngle({0.0F, 1.0F, 0.0F}, 0.3F);
  khr_ev.mutable_et_khr()->mutable_rotation()->set_x(yaw_left.x);
  khr_ev.mutable_et_khr()->mutable_rotation()->set_y(yaw_left.y);
  khr_ev.mutable_et_khr()->mutable_rotation()->set_z(yaw_left.z);
  khr_ev.mutable_et_khr()->mutable_rotation()->set_w(yaw_left.w);
  const EyeTrackingState sk = proc.Process(khr_ev);
  EXPECT_TRUE(sk.valid);
  EXPECT_TRUE(sk.combined_valid);
  EXPECT_LT(sk.foveation_x, -0.2F);
}

}  // namespace
}  // namespace openpico::vr
