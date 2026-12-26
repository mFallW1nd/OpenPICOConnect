#include "openpico/server/streaming_service_daemon.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <spawn.h>
#include <sys/file.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <limits>
#include <sstream>
#include <utility>

#include <nlohmann/json.hpp>
#include <google/protobuf/unknown_field_set.h>

#include "openpico/base/log.h"
#include "openpico/base/time_util.h"
#include "openpico/common/error_codes.h"
#include "openpico/common/proto_cvt.h"
#include "openpico/protocol/broadcast_server.h"
#include "openpico/protocol/rpc_framing.h"
#include "ps_rpc/client.pb.h"
#include "ps_rpc/openxr_runtime/openxr_runtime.pb.h"
#include "ps_rpc/pico_connect/desktop.pb.h"
#include "ps_rpc/pico_connect/steamvr.pb.h"
#include "ps_rpc/service.pb.h"
#include "ps_rpc/session.pb.h"
#include "ps_rpc/streaming/body_tracking.pb.h"
#include "ps_rpc/streaming/common.pb.h"
#include "ps_rpc/streaming/eye_tracking.pb.h"
#include "ps_rpc/streaming/face_tracking.pb.h"
#include "ps_rpc/streaming/hand_tracking.pb.h"
#include "ps_rpc/streaming/motion_tracking.pb.h"
#include "ps_rpc/streaming/streaming.pb.h"

namespace openpico::server {

namespace {

constexpr size_t kDefaultServiceSuffixLen = 8U;
constexpr size_t kDefaultSessionIdLen = 8U;
constexpr uint32_t kLocalIpcBufBytes = 1U * 1024U * 1024U;
constexpr auto kDisconnectClientTimeout = std::chrono::milliseconds{120};
constexpr auto kDisconnectClientWaitLimit = std::chrono::milliseconds{200};

constexpr int kMaxHandJointsPerHand = 31;
constexpr int kMaxHandsPerEvent = 4;
constexpr int kMaxFaceBlendshapes = 128;
constexpr int kMaxFaceVisemes = 128;
constexpr int kMaxPosesPerEvent = 64;
constexpr int kMaxControllerStatesPerEvent = 16;
constexpr int kMaxFovInfosPerEvent = 8;
constexpr int kMaxTrackerLocationsPerEvent = 64;
constexpr size_t kMaxPoseAdjustments = 32U;
constexpr size_t kMaxTrackerAdjustments = 64U;
constexpr size_t kMaxBodyTrackerEntries = 64U;
constexpr size_t kMaxSteamVrRequestIdLen = 128U;
constexpr float kMaxPoseCoordMeters = 10000.0F;
constexpr float kMaxVelValue = 1000.0F;
constexpr float kMaxFovMagnitude = 10.0F;
constexpr float kMaxGazeCoordMagnitude = 10000.0F;
constexpr double kMaxAdjustmentMeters = 10.0;
constexpr double kMaxAdjustmentRadians = 6.283185307179586;

void WarmUpProtoDescriptorsOnce() {
  // Materialize protobuf DescriptorPool entries on the caller thread before worker threads start,
  // eliminating first-RPC reflection latency and uninstrumented libprotobuf.a lazy-init TSan noise.
  static std::once_flag once;
  std::call_once(once, []() {
    (void)ps_rpc::pico_connect::InitializePICOConnectInfoEvent::descriptor();
    (void)ps_rpc::pico_connect::DisplayInfo::descriptor();
    (void)ps_rpc::pico_connect::InitializeSteamVRDriverRequest::descriptor();
    (void)ps_rpc::SubmitVideoFramesEvent::descriptor();
    (void)ps_rpc::BodyJointLocationsEvent::descriptor();
    (void)ps_rpc::LocateMotionTrackerData::descriptor();
    (void)ps_rpc::EyeTrackingDataEvent::descriptor();
    (void)ps_rpc::FacialSimulationDataEvent::descriptor();
    (void)ps_rpc::HandJointLocationsEvent::descriptor();
    (void)ps_rpc::SessionParam::descriptor();
    (void)ps_rpc::DeviceInfo::descriptor();
    (void)ps_rpc::EventMessage::descriptor();
    (void)ps_rpc::ConnectToServiceReq::descriptor();
    (void)ps_rpc::ConnectPeerServiceReq::descriptor();
    (void)ps_rpc::openxr_runtime::StartOpenXRStreaming::descriptor();
  });
}

std::string DetectHostname() {
  char buf[256]{};
  if (::gethostname(buf, sizeof(buf) - 1U) == 0 && buf[0] != '\0') {
    buf[sizeof(buf) - 1U] = '\0';
    return std::string(buf);
  }
  return "openpico-linux";
}

// Mirrors upstream ps_server _main (0x100022564) deriving a stable machine UUID
// via gethostuuid() + uuid_unparse(), using Linux machine-id / DMI / kernel boot_id
// with a deterministic hostname-derived UUID fallback for minimal containers.
std::string DetectMachineDeviceId() {
  static constexpr const char* kMachineIdPaths[] = {
      "/etc/machine-id",
      "/var/lib/dbus/machine-id",
      "/sys/class/dmi/id/product_uuid",
      "/proc/sys/kernel/random/boot_id",
  };
  for (const char* path : kMachineIdPaths) {
    std::ifstream in(path);
    if (!in.is_open()) {
      continue;
    }
    std::string raw;
    if (!std::getline(in, raw)) {
      continue;
    }
    std::string hex;
    hex.reserve(32U);
    for (char ch : raw) {
      const auto uch = static_cast<unsigned char>(ch);
      if (std::isxdigit(uch) != 0) {
        hex.push_back(static_cast<char>(std::tolower(uch)));
      }
    }
    if (hex.size() == 32U) {
      return hex.substr(0, 8) + "-" + hex.substr(8, 4) + "-" + hex.substr(12, 4) + "-" +
             hex.substr(16, 4) + "-" + hex.substr(20, 12);
    }
  }
  const std::string host = DetectHostname();
  uint64_t h1 = 14695981039346656037ULL;
  uint64_t h2 = 1099511628211ULL ^ 0x9E3779B97F4A7C15ULL;
  for (char ch : host) {
    const uint64_t b = static_cast<unsigned char>(ch);
    h1 = (h1 ^ b) * 1099511628211ULL;
    h2 = (h2 ^ (b + 0x5AU)) * 1099511628211ULL;
  }
  static constexpr char kHex[] = "0123456789abcdef";
  std::string hex;
  hex.reserve(32U);
  for (int i = 15; i >= 0; --i) {
    hex.push_back(kHex[(h1 >> static_cast<unsigned>(i * 4)) & 0x0FULL]);
  }
  for (int i = 15; i >= 0; --i) {
    hex.push_back(kHex[(h2 >> static_cast<unsigned>(i * 4)) & 0x0FULL]);
  }
  return hex.substr(0, 8) + "-" + hex.substr(8, 4) + "-" + hex.substr(12, 4) + "-" +
         hex.substr(16, 4) + "-" + hex.substr(20, 12);
}

std::vector<std::byte> StringToBytes(const std::string& str) {
  std::vector<std::byte> out(str.size());
  if (!str.empty()) {
    std::memcpy(out.data(), str.data(), str.size());
  }
  return out;
}

void ReplyProto(const protocol::RpcReplyFn& reply, const google::protobuf::MessageLite& msg) {
  if (!reply) {
    return;
  }
  std::string wire;
  if (!msg.SerializeToString(&wire)) {
    reply(static_cast<int32_t>(protocol::RpcError::kParseResponseFailed), {});
    return;
  }
  reply(0, StringToBytes(wire));
}

void ReplyResultEvent(const protocol::RpcReplyFn& reply, const common::Result& res) {
  if (!reply) {
    return;
  }
  ps_rpc::Result proto_res;
  common::cvt::ToProto(res, &proto_res);
  // Upstream ProcessAllocateSwitchChannelReq (0x1000723fc) & ProcessReleaseSwitchChannelReq
  // (0x100073130) reply with EventMessage { event_type: "", contents: Result.SerializeAsString() }.
  std::string res_wire;
  if (!proto_res.SerializeToString(&res_wire)) {
    reply(static_cast<int32_t>(protocol::RpcError::kParseResponseFailed), {});
    return;
  }
  ps_rpc::EventMessage ev;
  ev.set_contents(std::move(res_wire));
  ReplyProto(reply, ev);
}

std::filesystem::path ResolveLockFilePath() {
  const char* xdg_runtime = std::getenv("XDG_RUNTIME_DIR");
  if (xdg_runtime != nullptr && xdg_runtime[0] != '\0') {
    std::filesystem::path dir = std::filesystem::path(xdg_runtime) / "openpicoconnect";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    if (!ec) {
      return dir / "server.lock";
    }
  }
  return std::filesystem::path("/tmp") /
         ("openpico-server-" + std::to_string(::getuid()) + ".lock");
}

std::string ExtractSubObjectJson(std::string_view full_json, std::string_view key,
                                 std::string_view fallback) {
  if (full_json.empty()) {
    return std::string(fallback);
  }
  const auto parsed = nlohmann::json::parse(full_json, nullptr, false);
  if (parsed.is_discarded() || !parsed.is_object()) {
    return std::string(fallback);
  }
  const auto it = parsed.find(std::string(key));
  if (it != parsed.end() && it->is_object()) {
    return it->dump();
  }
  return std::string(fallback);
}

std::string ToLowerAscii(std::string_view raw) {
  std::string out(raw);
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

std::string_view ConnectStateToString(ps_rpc::pico_connect::PICOConnectStateType st) noexcept {
  switch (st) {
    case ps_rpc::pico_connect::kPICOConnectStateIdle:
      return "idle";
    case ps_rpc::pico_connect::kPICOConnectStateConnecting:
      return "connecting";
    case ps_rpc::pico_connect::kPICOConnectStateConnected:
      return "connected";
    default:
      return "undef";
  }
}

std::string_view SteamVrStateToString(ps_rpc::pico_connect::SteamVRState st) noexcept {
  switch (st) {
    case ps_rpc::pico_connect::kSteamVRStateInstalled:
      return "installed";
    case ps_rpc::pico_connect::kSteamVRStateConnected:
      return "connected";
    case ps_rpc::pico_connect::kSteamVRStateStreaming:
      return "streaming";
    default:
      return "undef";
  }
}

template <size_t N>
void CopyCStringTruncated(char (&dst)[N], std::string_view src) noexcept {
  static_assert(N > 0U);
  const size_t copy_len = std::min(src.size(), N - 1U);
  if (copy_len > 0U) {
    std::memcpy(dst, src.data(), copy_len);
  }
  dst[copy_len] = '\0';
}

float SanitizeFiniteFloat(float v, float fallback = 0.0F) noexcept {
  return std::isfinite(v) ? v : fallback;
}

float SanitizeUnitFloat(float v, float fallback = 0.0F) noexcept {
  if (!std::isfinite(v)) {
    return fallback;
  }
  return std::clamp(v, 0.0F, 1.0F);
}

float SanitizeClampedFloat(float v, float min_v, float max_v, float fallback = 0.0F) noexcept {
  if (!std::isfinite(v)) {
    return fallback;
  }
  return std::clamp(v, min_v, max_v);
}

double SanitizeClampedDouble(double v, double min_v, double max_v, double fallback = 0.0) noexcept {
  if (!std::isfinite(v)) {
    return fallback;
  }
  return std::clamp(v, min_v, max_v);
}

bool IsValidPoseVec3(float x, float y, float z) noexcept {
  return std::isfinite(x) && std::isfinite(y) && std::isfinite(z) &&
         std::fabs(x) <= kMaxPoseCoordMeters && std::fabs(y) <= kMaxPoseCoordMeters &&
         std::fabs(z) <= kMaxPoseCoordMeters;
}

bool IsValidQuat(float x, float y, float z, float w) noexcept {
  if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z) || !std::isfinite(w)) {
    return false;
  }
  if (std::fabs(x) > 1.0e6F || std::fabs(y) > 1.0e6F || std::fabs(z) > 1.0e6F ||
      std::fabs(w) > 1.0e6F) {
    return false;
  }
  const float norm_sq = x * x + y * y + z * z + w * w;
  return std::isfinite(norm_sq) && norm_sq > 1.0e-12F;
}

int64_t SafeMsToNs(int64_t ts_ms) noexcept {
  constexpr int64_t kMaxSafeMs = std::numeric_limits<int64_t>::max() / 1'000'000LL;
  if (ts_ms > 0 && ts_ms <= kMaxSafeMs) {
    return ts_ms * 1'000'000LL;
  }
  return base::TimestampMs() * 1'000'000LL;
}

int64_t SafeUintMsToNs(uint64_t ts_ms) noexcept {
  constexpr uint64_t kMaxSafeMs =
      static_cast<uint64_t>(std::numeric_limits<int64_t>::max() / 1'000'000LL);
  if (ts_ms > 0U && ts_ms <= kMaxSafeMs) {
    return static_cast<int64_t>(ts_ms) * 1'000'000LL;
  }
  return base::TimestampMs() * 1'000'000LL;
}

std::string SanitizeRequestId(std::string_view raw) {
  const size_t limit = std::min(raw.size(), kMaxSteamVrRequestIdLen);
  std::string out;
  out.reserve(limit);
  for (size_t i = 0U; i < limit; ++i) {
    const auto ch = static_cast<unsigned char>(raw[i]);
    if (ch >= 0x20U && ch != 0x7FU) {
      out.push_back(static_cast<char>(ch));
    }
  }
  return out;
}

int SafeFloatDimensionForLog(float v) noexcept {
  if (!std::isfinite(v)) {
    return 0;
  }
  return static_cast<int>(std::clamp(v, -1000000.0F, 1000000.0F));
}

bool TryCopySanitizedPose(const ps_rpc::Pose& src, ps_rpc::Pose* dst) noexcept {
  if (!src.has_position() && !src.has_orientation()) {
    return false;
  }
  const float px = src.position().x();
  const float py = src.position().y();
  const float pz = src.position().z();
  const float qx = src.orientation().x();
  const float qy = src.orientation().y();
  const float qz = src.orientation().z();
  const float qw = src.orientation().w();
  if (!IsValidPoseVec3(px, py, pz) || !IsValidQuat(qx, qy, qz, qw)) {
    return false;
  }
  const vr::Quaternion q = vr::NormalizeOrIdentity({qx, qy, qz, qw});
  dst->mutable_position()->set_x(px);
  dst->mutable_position()->set_y(py);
  dst->mutable_position()->set_z(pz);
  dst->mutable_orientation()->set_x(q.x);
  dst->mutable_orientation()->set_y(q.y);
  dst->mutable_orientation()->set_z(q.z);
  dst->mutable_orientation()->set_w(q.w);
  return true;
}

void CopySanitizedHandInput(const ps_rpc::HandInteractionInputState& src,
                            ps_rpc::HandInteractionInputState* dst) {
  dst->set_active(src.active());
  dst->set_ready(src.ready());
  dst->set_value(SanitizeUnitFloat(src.value()));
  if (src.pose_valid() && src.has_pose() &&
      TryCopySanitizedPose(src.pose(), dst->mutable_pose())) {
    dst->set_pose_valid(true);
  } else {
    dst->clear_pose();
    dst->set_pose_valid(false);
  }
}

ps_rpc::HandJointLocationsEvent SanitizeHandJointLocationsEvent(
    const ps_rpc::HandJointLocationsEvent& raw) {
  ps_rpc::HandJointLocationsEvent out;
  const int hand_count = std::min(raw.hand_joints_size(), kMaxHandsPerEvent);
  for (int h_idx = 0; h_idx < hand_count; ++h_idx) {
    const auto& src = raw.hand_joints(h_idx);
    const common::SideType side = common::cvt::FromProto(src.side_type());
    if (side != common::SideType::kLeft && side != common::SideType::kRight) {
      continue;
    }
    auto* dst = out.add_hand_joints();
    dst->set_side_type(src.side_type());
    dst->set_timestamp_ns(src.timestamp_ns() > 0 ? src.timestamp_ns() : 0);
    dst->set_is_active(src.is_active());

    const int joint_count = std::min(src.joint_locations_size(), kMaxHandJointsPerHand);
    for (int j_idx = 0; j_idx < joint_count; ++j_idx) {
      const auto& sj = src.joint_locations(j_idx);
      auto* dj = dst->add_joint_locations();
      dj->set_radius(SanitizeClampedFloat(sj.radius(), 0.0F, 1.0F));
      if (sj.has_pose() && TryCopySanitizedPose(sj.pose(), dj->mutable_pose())) {
        dj->set_location_flags(sj.location_flags());
      } else {
        dj->clear_pose();
        dj->set_location_flags(1ULL);  // Invalid pose bitmask (< kJointPoseValidMask)
      }
    }

    if (src.has_aim_state()) {
      const auto& sa = src.aim_state();
      auto* da = dst->mutable_aim_state();
      da->set_status(sa.status());
      if (sa.has_aim_pose() && !TryCopySanitizedPose(sa.aim_pose(), da->mutable_aim_pose())) {
        da->clear_aim_pose();
      }
      da->set_pinch_strength_index(SanitizeUnitFloat(sa.pinch_strength_index()));
      da->set_pinch_strength_middle(SanitizeUnitFloat(sa.pinch_strength_middle()));
      da->set_pinch_strength_ring(SanitizeUnitFloat(sa.pinch_strength_ring()));
      da->set_pinch_strength_little(SanitizeUnitFloat(sa.pinch_strength_little()));
      da->set_click_strength(SanitizeUnitFloat(sa.click_strength()));
    }

    if (src.has_interaction_state()) {
      const auto& si = src.interaction_state();
      auto* di = dst->mutable_interaction_state();
      if (si.has_pinch()) CopySanitizedHandInput(si.pinch(), di->mutable_pinch());
      if (si.has_poke()) CopySanitizedHandInput(si.poke(), di->mutable_poke());
      if (si.has_aim_activate()) {
        CopySanitizedHandInput(si.aim_activate(), di->mutable_aim_activate());
      }
      if (si.has_grasp()) CopySanitizedHandInput(si.grasp(), di->mutable_grasp());
    }
  }
  return out;
}

bool TryCopySanitizedGazeDir(const ps_rpc::Vector& src, ps_rpc::Vector* dst) noexcept {
  const float x = src.x();
  const float y = src.y();
  const float z = src.z();
  if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z) ||
      std::fabs(x) > kMaxGazeCoordMagnitude || std::fabs(y) > kMaxGazeCoordMagnitude ||
      std::fabs(z) > kMaxGazeCoordMagnitude) {
    return false;
  }
  const float len_sq = x * x + y * y + z * z;
  if (!std::isfinite(len_sq) || len_sq <= 1.0e-8F) {
    return false;
  }
  dst->set_x(x);
  dst->set_y(y);
  dst->set_z(z);
  return true;
}

bool TryCopySanitizedGazePos(const ps_rpc::Vector& src, ps_rpc::Vector* dst) noexcept {
  if (!IsValidPoseVec3(src.x(), src.y(), src.z())) {
    return false;
  }
  dst->set_x(src.x());
  dst->set_y(src.y());
  dst->set_z(src.z());
  return true;
}

ps_rpc::EyeTrackingDataEvent SanitizeEyeTrackingDataEvent(
    const ps_rpc::EyeTrackingDataEvent& raw) {
  ps_rpc::EyeTrackingDataEvent out;
  out.set_timestamp_ns(raw.timestamp_ns() > 0 ? raw.timestamp_ns() : 0);

  if (raw.et_pico_available() && raw.has_et_pico()) {
    const auto& sp = raw.et_pico();
    auto* dp = out.mutable_et_pico();
    out.set_et_pico_available(true);

    if (sp.left_eye_pose_status() != 0 && sp.has_left_eye_gaze_vector() &&
        TryCopySanitizedGazeDir(sp.left_eye_gaze_vector(), dp->mutable_left_eye_gaze_vector())) {
      dp->set_left_eye_pose_status(sp.left_eye_pose_status());
      if (sp.has_left_eye_gaze_position() &&
          !TryCopySanitizedGazePos(sp.left_eye_gaze_position(),
                                   dp->mutable_left_eye_gaze_position())) {
        dp->clear_left_eye_gaze_position();
      }
    } else {
      dp->clear_left_eye_gaze_vector();
    }

    if (sp.right_eye_pose_status() != 0 && sp.has_right_eye_gaze_vector() &&
        TryCopySanitizedGazeDir(sp.right_eye_gaze_vector(), dp->mutable_right_eye_gaze_vector())) {
      dp->set_right_eye_pose_status(sp.right_eye_pose_status());
      if (sp.has_right_eye_gaze_position() &&
          !TryCopySanitizedGazePos(sp.right_eye_gaze_position(),
                                   dp->mutable_right_eye_gaze_position())) {
        dp->clear_right_eye_gaze_position();
      }
    } else {
      dp->clear_right_eye_gaze_vector();
    }

    if (sp.combined_eye_pose_status() != 0 && sp.has_combined_eye_gaze_vector() &&
        TryCopySanitizedGazeDir(sp.combined_eye_gaze_vector(),
                                dp->mutable_combined_eye_gaze_vector())) {
      dp->set_combined_eye_pose_status(sp.combined_eye_pose_status());
      if (sp.has_combined_eye_gaze_position() &&
          !TryCopySanitizedGazePos(sp.combined_eye_gaze_position(),
                                   dp->mutable_combined_eye_gaze_position())) {
        dp->clear_combined_eye_gaze_position();
      }
    } else {
      dp->clear_combined_eye_gaze_vector();
    }

    if (sp.foveated_gaze_tracking_state() > 0 && sp.has_foveated_gaze_direction() &&
        TryCopySanitizedGazeDir(sp.foveated_gaze_direction(),
                                dp->mutable_foveated_gaze_direction())) {
      dp->set_foveated_gaze_tracking_state(sp.foveated_gaze_tracking_state());
    } else {
      dp->clear_foveated_gaze_direction();
    }

    dp->set_left_eye_openness(SanitizeUnitFloat(sp.left_eye_openness(), 1.0F));
    dp->set_right_eye_openness(SanitizeUnitFloat(sp.right_eye_openness(), 1.0F));
    dp->set_left_eye_pupil_dilation(
        SanitizeClampedFloat(sp.left_eye_pupil_dilation(), 0.0F, 12.0F));
    dp->set_right_eye_pupil_dilation(
        SanitizeClampedFloat(sp.right_eye_pupil_dilation(), 0.0F, 12.0F));
  }

  if (raw.et_khr_available() && raw.has_et_khr()) {
    const auto& sk = raw.et_khr();
    const bool rot_ok =
        sk.has_rotation() &&
        IsValidQuat(sk.rotation().x(), sk.rotation().y(), sk.rotation().z(), sk.rotation().w());
    if (rot_ok) {
      out.set_et_khr_available(true);
      auto* dk = out.mutable_et_khr();
      const vr::Quaternion q = vr::NormalizeOrIdentity(
          {sk.rotation().x(), sk.rotation().y(), sk.rotation().z(), sk.rotation().w()});
      dk->mutable_rotation()->set_x(q.x);
      dk->mutable_rotation()->set_y(q.y);
      dk->mutable_rotation()->set_z(q.z);
      dk->mutable_rotation()->set_w(q.w);
      if (sk.has_position() &&
          !TryCopySanitizedGazePos(sk.position(), dk->mutable_position())) {
        dk->clear_position();
      }
    }
  }

  if (raw.has_gaze_data()) {
    const auto& g = raw.gaze_data();
    if (std::isfinite(g.left_eye_gaze_x()) && std::isfinite(g.left_eye_gaze_y()) &&
        std::isfinite(g.right_eye_gaze_x()) && std::isfinite(g.right_eye_gaze_y())) {
      auto* dg = out.mutable_gaze_data();
      dg->set_left_eye_gaze_x(std::clamp(g.left_eye_gaze_x(), -1.0F, 1.0F));
      dg->set_left_eye_gaze_y(std::clamp(g.left_eye_gaze_y(), -1.0F, 1.0F));
      dg->set_right_eye_gaze_x(std::clamp(g.right_eye_gaze_x(), -1.0F, 1.0F));
      dg->set_right_eye_gaze_y(std::clamp(g.right_eye_gaze_y(), -1.0F, 1.0F));
    }
  }
  return out;
}

ps_rpc::FacialSimulationDataEvent SanitizeFacialSimulationDataEvent(
    const ps_rpc::FacialSimulationDataEvent& raw) {
  ps_rpc::FacialSimulationDataEvent out;
  out.set_timestamp_ns(raw.timestamp_ns() > 0 ? raw.timestamp_ns() : 0);
  out.set_is_active(raw.is_active());
  out.set_upper_face_data_valid(raw.upper_face_data_valid());
  out.set_lower_face_data_valid(raw.lower_face_data_valid());

  const int bs_count = std::min(raw.face_expression_weight_size(), kMaxFaceBlendshapes);
  out.mutable_face_expression_weight()->Reserve(bs_count);
  for (int i = 0; i < bs_count; ++i) {
    out.add_face_expression_weight(SanitizeUnitFloat(raw.face_expression_weight(i)));
  }

  const int lip_count = std::min(raw.lip_expression_data_size(), kMaxFaceVisemes);
  out.mutable_lip_expression_data()->Reserve(lip_count);
  for (int i = 0; i < lip_count; ++i) {
    out.add_lip_expression_data(SanitizeUnitFloat(raw.lip_expression_data(i)));
  }
  return out;
}

vr::Quaternion EulerPitchYawRollToQuat(double pitch, double yaw, double roll) noexcept {
  if (!std::isfinite(pitch)) pitch = 0.0;
  if (!std::isfinite(yaw)) yaw = 0.0;
  if (!std::isfinite(roll)) roll = 0.0;
  const double cy = std::cos(yaw * 0.5);
  const double sy = std::sin(yaw * 0.5);
  const double cp = std::cos(pitch * 0.5);
  const double sp = std::sin(pitch * 0.5);
  const double cr = std::cos(roll * 0.5);
  const double sr = std::sin(roll * 0.5);
  vr::Quaternion q{};
  q.w = static_cast<float>(cy * cp * cr + sy * sp * sr);
  q.x = static_cast<float>(cy * sp * cr + sy * cp * sr);
  q.y = static_cast<float>(sy * cp * cr - cy * sp * sr);
  q.z = static_cast<float>(cy * cp * sr - sy * sp * cr);
  return vr::NormalizeOrIdentity(q);
}

vr::Quaternion MultiplyQuat(const vr::Quaternion& a, const vr::Quaternion& b) noexcept {
  return vr::NormalizeOrIdentity({
      a.w * b.x + a.x * b.w + a.y * b.z - a.z * b.y,
      a.w * b.y - a.x * b.z + a.y * b.w + a.z * b.x,
      a.w * b.z + a.x * b.y - a.y * b.x + a.z * b.w,
      a.w * b.w - a.x * b.x - a.y * b.y - a.z * b.z,
  });
}

vr::Vec3 RotateVecByQuat(const vr::Quaternion& q, const vr::Vec3& v) noexcept {
  const vr::Vec3 u{q.x, q.y, q.z};
  const vr::Vec3 t{
      2.0F * (u.y * v.z - u.z * v.y),
      2.0F * (u.z * v.x - u.x * v.z),
      2.0F * (u.x * v.y - u.y * v.x),
  };
  return {
      v.x + q.w * t.x + (u.y * t.z - u.z * t.y),
      v.y + q.w * t.y + (u.z * t.x - u.x * t.z),
      v.z + q.w * t.z + (u.x * t.y - u.y * t.x),
  };
}

vr::SteamVrControllerSample HandEmulationToControllerSample(
    const vr::HandControllerEmulation& hand) noexcept {
  vr::SteamVrControllerSample out{};
  out.is_hand_emulated = 1U;
  out.battery_percent = 100U;
  out.pose.connected = hand.active ? 1U : 0U;
  out.pose.pose_valid = hand.valid ? 1U : 0U;
  const vr::Pose& p =
      hand.aim_pose_valid ? hand.aim_pose
                          : (hand.wrist_pose_valid ? hand.wrist_pose : hand.pinch_pose);
  out.pose.pos[0] = SanitizeFiniteFloat(p.position.x);
  out.pose.pos[1] = SanitizeFiniteFloat(p.position.y);
  out.pose.pos[2] = SanitizeFiniteFloat(p.position.z);
  const vr::Quaternion q = vr::NormalizeOrIdentity(p.orientation);
  out.pose.rot[0] = q.x;
  out.pose.rot[1] = q.y;
  out.pose.rot[2] = q.z;
  out.pose.rot[3] = q.w;
  out.trigger_value = std::clamp(SanitizeFiniteFloat(hand.trigger_value), 0.0F, 1.0F);
  out.grip_value = std::clamp(SanitizeFiniteFloat(hand.grip_value), 0.0F, 1.0F);
  uint32_t mask = 0U;
  if (hand.click_active) {
    mask |= vr::kVrButtonTriggerClick;
  }
  if (hand.grip_active) {
    mask |= vr::kVrButtonGripClick;
  }
  if (hand.menu_gesture) {
    mask |= vr::kVrButtonMenu;
  }
  out.buttons_mask = mask;
  return out;
}

media::video::RawVideoSurface::Storage ResolveSurfaceStorageFromFourcc(
    uint32_t fourcc, uint64_t* out_bpp, const char** out_name) noexcept {
  if (fourcc == common::kFrameFourccAbgr2101010 || fourcc == common::kFrameFourccXbgr2101010 ||
      fourcc == common::kFrameFourccArgb2101010 || fourcc == common::kFrameFourccXrgb2101010) {
    if (out_bpp != nullptr) *out_bpp = 4ULL;
    if (out_name != nullptr) *out_name = "ABGR2101010";
    return media::video::RawVideoSurface::Storage::kCpuAbgr2101010;
  }
  if (fourcc == common::kFrameFourccAbgr16161616F || fourcc == common::kFrameFourccXbgr16161616F) {
    if (out_bpp != nullptr) *out_bpp = 8ULL;
    if (out_name != nullptr) *out_name = "RGBA16F";
    return media::video::RawVideoSurface::Storage::kCpuRgba16F;
  }
  if (fourcc == common::kFrameFourccP010) {
    if (out_bpp != nullptr) *out_bpp = 2ULL;
    if (out_name != nullptr) *out_name = "P010";
    return media::video::RawVideoSurface::Storage::kCpuP010;
  }
  if (out_bpp != nullptr) *out_bpp = 4ULL;
  if (out_name != nullptr) *out_name = "BGRA";
  return media::video::RawVideoSurface::Storage::kCpuBgra;
}

common::Result LaunchSteamVrScriptDetached(const std::filesystem::path& script_path) {
  std::error_code ec;
  if (!std::filesystem::exists(script_path, ec)) {
    return common::errors::service::kInitDriverClientFailed.ToResult();
  }
  std::string path_str = script_path.string();
  std::string cmd = "\"$1\" >/dev/null 2>&1 &";
  char sh_arg0[] = "/bin/sh";
  char sh_arg1[] = "-c";
  char sh_arg3[] = "sh";
  char* argv[] = {sh_arg0, sh_arg1, cmd.data(), sh_arg3, path_str.data(), nullptr};
  pid_t pid = -1;
  const int rc = ::posix_spawn(&pid, "/bin/sh", nullptr, nullptr, argv, ::environ);
  if (rc != 0) {
    OPENPICO_LOG_WARN("Failed to launch SteamVR script '{}': errno={}", path_str, rc);
    return common::errors::service::kInitDriverClientFailed.ToResult();
  }
  int status = 0;
  while (::waitpid(pid, &status, 0) < 0 && errno == EINTR) {
  }
  return common::Result::Ok();
}

bool IsHmdInputEventType(std::string_view type) noexcept {
  return type == "MotionEvent" || type == "MultiMotionEvent" || type == "MultipleTouchEvent" ||
         type == "InputDeviceEvent" || type == "XRShellInputButtonEvent" ||
         type == "ControllerButtonEvent" || type == "ToggleVirtualKeyboardEvent" ||
         type == "PCHEnableEvent" || type == "PCHActiveEvent";
}

void PopulateExternalDeviceListItem(
    const std::shared_ptr<protocol::PeerServiceConnection>& conn,
    ps_rpc::pico_connect::ListOperationType op,
    ps_rpc::pico_connect::PICOConnectStateType state_type,
    ps_rpc::pico_connect::ExternalDeviceInfoListItem* out) {
  out->set_operation_type(op);
  common::cvt::ToProto(conn->RemoteDeviceInfo(), out->mutable_device_info());
  out->set_connection_type(common::cvt::ToProto(conn->ConnectionType()));
  out->set_state_type(state_type);
  out->set_access_permission(true);
  if (conn->ConnectionType() == common::ConnectionType::kUsb) {
    out->set_connection_detail("USB");
  } else {
    out->set_connection_detail(conn->RemoteEndpoint().host);
  }
}

std::pair<std::string, uint16_t> SplitHostAndOptionalPort(std::string_view raw,
                                                          uint16_t fallback_port) {
  std::string host(raw);
  uint16_t port = fallback_port;
  const size_t colon = host.rfind(':');
  if (colon != std::string::npos && host.find(':') == colon) {
    const std::string port_str = host.substr(colon + 1U);
    if (!port_str.empty()) {
      char* end = nullptr;
      const long parsed = std::strtol(port_str.c_str(), &end, 10);
      if (end != nullptr && *end == '\0' && parsed > 0 && parsed <= 65535) {
        port = static_cast<uint16_t>(parsed);
        host.resize(colon);
      }
    }
  }
  return {host, port};
}

void ResolveCodecFromConfigJson(std::string_view config_json, common::VideoCodecType* out_codec,
                                common::VideoBitDepth* out_bit_depth) {
  *out_codec = common::VideoCodecType::kH264;
  *out_bit_depth = common::VideoBitDepth::k8Bit;
  if (config_json.empty()) {
    return;
  }
  const auto parsed = nlohmann::json::parse(config_json, nullptr, false);
  if (parsed.is_discarded() || !parsed.is_object()) {
    return;
  }

  const nlohmann::json* codec_section = nullptr;
  if (auto it = parsed.find("desktop");
      it != parsed.end() && it->is_object() && it->contains("codec")) {
    codec_section = &(*it);
  } else if (auto it_g = parsed.find("game");
             it_g != parsed.end() && it_g->is_object() && it_g->contains("codec")) {
    codec_section = &(*it_g);
  } else if (parsed.contains("codec")) {
    codec_section = &parsed;
  }
  if (codec_section == nullptr) {
    return;
  }

  auto codec_it = codec_section->find("codec");
  if (codec_it == codec_section->end() || !codec_it->is_string()) {
    return;
  }
  const std::string codec_str = ToLowerAscii(codec_it->get<std::string>());
  int32_t bit_depth_num = 8;
  if (auto bd_it = codec_section->find("bitDepth");
      bd_it != codec_section->end() && bd_it->is_number_integer()) {
    bit_depth_num = bd_it->get<int32_t>();
  }

  if (codec_str == "hevc10" || codec_str == "h265_10bit") {
    *out_codec = common::VideoCodecType::kH265;
    *out_bit_depth = common::VideoBitDepth::k10Bit;
  } else if (codec_str == "hevc" || codec_str == "h265" || codec_str == "h.265") {
    *out_codec = common::VideoCodecType::kH265;
    *out_bit_depth =
        (bit_depth_num == 10) ? common::VideoBitDepth::k10Bit : common::VideoBitDepth::k8Bit;
  } else if (codec_str == "av1") {
    *out_codec = common::VideoCodecType::kAv1;
    *out_bit_depth =
        (bit_depth_num == 10) ? common::VideoBitDepth::k10Bit : common::VideoBitDepth::k8Bit;
  } else if (codec_str == "avc" || codec_str == "h264" || codec_str == "h.264") {
    *out_codec = common::VideoCodecType::kH264;
    *out_bit_depth = common::VideoBitDepth::k8Bit;
  }
}

std::string FormatDisplayParamsForLog(
    const google::protobuf::RepeatedPtrField<ps_rpc::pico_connect::DisplayStreamingParam>& params) {
  std::ostringstream oss;
  oss << "[";
  for (int i = 0; i < params.size(); ++i) {
    if (i > 0) oss << ", ";
    const auto& p = params.Get(i);
    oss << "{id=" << p.display_id();
    if (p.has_resolution()) {
      oss << " res=" << SafeFloatDimensionForLog(p.resolution().width()) << "x"
          << SafeFloatDimensionForLog(p.resolution().height());
    }
    if (p.has_capture_resolution()) {
      oss << " cap=" << SafeFloatDimensionForLog(p.capture_resolution().width()) << "x"
          << SafeFloatDimensionForLog(p.capture_resolution().height());
    }
    oss << " fps=" << p.frame_rate() << " kbps=" << p.bitrate_kbps();
    if (p.has_reason()) {
      oss << " reason=" << p.reason().result_code();
    }
    oss << "}";
  }
  oss << "]";
  return oss.str();
}

uint32_t SafeFloatDimensionToU32(float v) noexcept {
  if (!std::isfinite(v) || v < 64.0F) {
    return 0U;
  }
  const float clamped = std::min(v, 65536.0F);
  return static_cast<uint32_t>(std::lround(clamped));
}

std::vector<VideoDisplayRequest> BuildDisplayRequests(
    const google::protobuf::RepeatedPtrField<ps_rpc::pico_connect::DisplayStreamingParam>& params,
    std::string_view config_json, bool allow_default_if_empty) {
  common::VideoCodecType codec = common::VideoCodecType::kH264;
  common::VideoBitDepth bit_depth = common::VideoBitDepth::k8Bit;
  ResolveCodecFromConfigJson(config_json, &codec, &bit_depth);
  const ParsedVideoColorConfig color_cfg = ParseVideoColorConfigJson(config_json);
  media::video::VideoColorSpace color_space = media::video::VideoColorSpace::kSdrBt709;
  if (color_cfg.color_space == media::video::VideoColorSpace::kHdr10PqBt2020 &&
      (codec == common::VideoCodecType::kH265 || codec == common::VideoCodecType::kAv1)) {
    bit_depth = common::VideoBitDepth::k10Bit;
    color_space = media::video::VideoColorSpace::kHdr10PqBt2020;
  }

  std::vector<VideoDisplayRequest> displays;
  displays.reserve(static_cast<size_t>(params.size()));
  for (const auto& p : params) {
    // Upstream AddDisplayVideoStream (0x10013c2a8): only add displays with OK reason.
    if (p.has_reason() && p.reason().result_code() != 0) {
      continue;
    }
    VideoDisplayRequest req{};
    req.display_id = p.display_id().empty() ? "display_0" : p.display_id();
    req.codec = codec;
    req.bit_depth = bit_depth;
    req.package_type = common::PackageType::kDynamic;
    req.color_space = color_space;
    req.hdr_metadata = color_cfg.hdr_metadata;
    req.full_range = color_cfg.full_range;

    uint32_t res_w = 0U;
    uint32_t res_h = 0U;
    if (p.has_resolution()) {
      const uint32_t w = SafeFloatDimensionToU32(p.resolution().width());
      const uint32_t h = SafeFloatDimensionToU32(p.resolution().height());
      if (w >= 64U && h >= 64U) {
        res_w = w;
        res_h = h;
      }
    }
    uint32_t cap_w = 0U;
    uint32_t cap_h = 0U;
    if (p.has_capture_resolution()) {
      const uint32_t w = SafeFloatDimensionToU32(p.capture_resolution().width());
      const uint32_t h = SafeFloatDimensionToU32(p.capture_resolution().height());
      if (w >= 64U && h >= 64U) {
        cap_w = w;
        cap_h = h;
      }
    }

    // Prefer capture_resolution when resolution is absent or larger than capture_resolution
    // so the encoder matches the real captured frame size and never upscales past physical dims.
    uint32_t raw_w = res_w;
    uint32_t raw_h = res_h;
    if (cap_w > 0U && cap_h > 0U &&
        (raw_w == 0U || raw_h == 0U || cap_w < raw_w || cap_h < raw_h)) {
      raw_w = cap_w;
      raw_h = cap_h;
    }
    if (raw_w == 0U || raw_h == 0U) {
      raw_w = 1280U;
      raw_h = 720U;
    }
    const auto [clamped_w, clamped_h] = ClampDesktopResolution(raw_w, raw_h);
    req.width = clamped_w;
    req.height = clamped_h;
    req.fps = NormalizeDesktopFps(p.frame_rate());
    if (clamped_w != raw_w || clamped_h != raw_h ||
        (p.frame_rate() > 0 && static_cast<int32_t>(req.fps) != p.frame_rate())) {
      OPENPICO_LOG_WARN(
          "BuildDisplayRequests normalized display='{}' from {}x{}@{}fps to {}x{}@{}fps",
          req.display_id, raw_w, raw_h, p.frame_rate(), clamped_w, clamped_h, req.fps);
    }
    if (p.bitrate_kbps() > 0) {
      req.bitrate_kbps = static_cast<uint32_t>(p.bitrate_kbps());
    }
    displays.push_back(std::move(req));
  }
  if (displays.empty() && params.empty() && allow_default_if_empty) {
    VideoDisplayRequest def{};
    def.display_id = "display_0";
    def.codec = codec;
    def.bit_depth = bit_depth;
    def.package_type = common::PackageType::kDynamic;
    def.color_space = color_space;
    def.hdr_metadata = color_cfg.hdr_metadata;
    def.full_range = color_cfg.full_range;
    displays.push_back(std::move(def));
  }
  return displays;
}

bool TryExtractDynamicCommand(const ps_rpc::EventMessage& event, std::string* out_cmd_name,
                              nlohmann::json* out_json) {
  if (event.event_type() != protocol::switch_types::kEventDynamicCommand) {
    return false;
  }
  ps_rpc::pico_connect::DynamicCommandEvent dyn;
  if (!dyn.ParseFromString(event.contents())) {
    return false;
  }
  nlohmann::json parsed = nlohmann::json::parse(dyn.command(), nullptr, false);
  if (parsed.is_discarded() || !parsed.is_object()) {
    return false;
  }
  auto it = parsed.find("command");
  if (it == parsed.end() || !it->is_string()) {
    return false;
  }
  if (out_cmd_name != nullptr) {
    *out_cmd_name = it->get<std::string>();
  }
  if (out_json != nullptr) {
    *out_json = std::move(parsed);
  }
  return true;
}

constexpr int kMaxJsonMergeDepth = 32;

void MergeJsonObjects(nlohmann::json& dst, const nlohmann::json& patch, int depth = 0) {
  if (!patch.is_object() || depth >= kMaxJsonMergeDepth) {
    return;
  }
  if (!dst.is_object()) {
    dst = nlohmann::json::object();
  }
  for (auto it = patch.begin(); it != patch.end(); ++it) {
    if (it.value().is_object()) {
      if (depth + 1 < kMaxJsonMergeDepth) {
        MergeJsonObjects(dst[it.key()], it.value(), depth + 1);
      }
    } else {
      dst[it.key()] = it.value();
    }
  }
}

std::string MergeConfigJsonString(std::string_view base_json, std::string_view patch_json) {
  nlohmann::json base = nlohmann::json::parse(base_json, nullptr, false);
  if (base.is_discarded() || !base.is_object()) {
    base = nlohmann::json::object();
  }
  const nlohmann::json patch = nlohmann::json::parse(patch_json, nullptr, false);
  if (patch.is_discarded() || !patch.is_object()) {
    return base.empty()
               ? std::string(patch_json)
               : base.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
  }
  // When a desktop patch updates bitrate via one unit key, clear stale alias keys so the
  // newly patched unit takes effect immediately (e.g. bitrateMbps overrides prior bitrateKbps).
  if (auto p_it = patch.find("desktop"); p_it != patch.end() && p_it->is_object()) {
    if (auto b_it = base.find("desktop"); b_it != base.end() && b_it->is_object()) {
      const bool has_alias = p_it->contains("maxBitrateKbps") || p_it->contains("bitrateKbps") ||
                             p_it->contains("bitrateMbps");
      if (has_alias) {
        b_it->erase("maxBitrateKbps");
        b_it->erase("bitrateKbps");
        b_it->erase("bitrateMbps");
      }
    }
  }
  MergeJsonObjects(base, patch);
  return base.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

class LocalSessionObserverBridge final : public base::ITransportSessionObserver {
 public:
  LocalSessionObserverBridge(std::shared_ptr<base::TaskQueue> queue,
                             std::shared_ptr<protocol::ChannelMultiplexer> mux)
      : queue_(std::move(queue)), mux_(std::move(mux)) {}

  void OnReceiveData(uint8_t channel_id, std::vector<std::byte> payload,
                     const base::NetworkEndpoint& /*peer*/) override {
    auto mux = mux_;
    queue_->Post([mux = std::move(mux), channel_id, payload = std::move(payload)]() mutable {
      mux->DispatchIncomingFrame(channel_id, std::move(payload));
    });
  }

  void OnClosed(int32_t error_code, std::string_view reason) override {
    auto mux = mux_;
    std::string reason_copy(reason);
    queue_->Post([mux = std::move(mux), error_code, reason = std::move(reason_copy)]() {
      mux->NotifyTransportClosed(error_code, reason);
    });
  }

 private:
  std::shared_ptr<base::TaskQueue> queue_;
  std::shared_ptr<protocol::ChannelMultiplexer> mux_;
};

}  // namespace

// -----------------------------------------------------------------------------
// Observer Adapters
// -----------------------------------------------------------------------------

class StreamingServiceDaemon::LocalAcceptObserver final : public base::ITransportServerObserver {
 public:
  explicit LocalAcceptObserver(StreamingServiceDaemon* owner,
                               std::weak_ptr<SharedState> weak_state)
      : owner_(owner), weak_state_(std::move(weak_state)) {}

  void OnSessionAccepted(std::shared_ptr<base::ITransportSession> session) override {
    auto st = weak_state_.lock();
    bool should_close = !st;
    if (st) {
      std::lock_guard<std::mutex> lock(st->mutex);
      should_close = st->stopping;
    }
    if (should_close) {
      if (session) {
        session->Close();
      }
      return;
    }
    owner_->HandleAcceptedLocalTransport(std::move(session));
  }

  void OnServerError(int32_t error_code, std::string_view reason) override {
    OPENPICO_LOG_WARN("Local IPC server error {}: {}", error_code, reason);
  }

 private:
  StreamingServiceDaemon* owner_ = nullptr;
  std::weak_ptr<SharedState> weak_state_;
};

class StreamingServiceDaemon::PeerObserverAdapter final
    : public protocol::IPeerServiceManagerObserver {
 public:
  explicit PeerObserverAdapter(StreamingServiceDaemon* owner,
                               std::weak_ptr<SharedState> weak_state)
      : owner_(owner), weak_state_(std::move(weak_state)) {}

  void OnPeerConnected(
      const std::shared_ptr<protocol::PeerServiceConnection>& connection) override {
    if (!IsAlive()) return;
    owner_->HandlePeerConnected(connection);
  }

  void OnPeerDisconnected(const std::shared_ptr<protocol::PeerServiceConnection>& connection,
                          const common::Result& reason) override {
    if (!IsAlive()) return;
    owner_->HandlePeerDisconnected(connection, reason);
  }

  void OnUsbFaultEventJson(const std::string& json_payload) override {
    if (!IsAlive()) return;
    owner_->HandleUsbFaultJson(json_payload);
  }

  void OnWirelessConnectConfirmRequested(
      const std::string& connection_id,
      const ps_rpc::pico_connect::ConnectToExternalDeviceRequest& request) override {
    if (!IsAlive()) return;
    owner_->HandleWirelessConfirmRequested(connection_id, request);
  }

  void OnWirelessConnectConfirmCancelled(
      const std::string& connection_id,
      const ps_rpc::pico_connect::CancelWifiConnectConfirmRequest& request) override {
    if (!IsAlive()) return;
    owner_->HandleWirelessConfirmCancelled(connection_id, request);
  }

  void OnPeerDisconnectRequested(
      const std::string& connection_id,
      const ps_rpc::pico_connect::DisconnectFromPeerDeviceRequest& request) override {
    if (!IsAlive()) return;
    owner_->HandlePeerDisconnectRequested(connection_id, request);
  }

  void OnServiceDiscoveryTrack(const protocol::ServiceDiscoveryTrackEvent& track) override {
    if (!IsAlive()) return;
    owner_->HandleServiceDiscoveryTrack(track);
  }

 private:
  bool IsAlive() const {
    auto st = weak_state_.lock();
    if (!st) {
      return false;
    }
    std::lock_guard<std::mutex> lock(st->mutex);
    return !st->stopping;
  }

  StreamingServiceDaemon* owner_ = nullptr;
  std::weak_ptr<SharedState> weak_state_;
};

// -----------------------------------------------------------------------------
// Config & Lifecycle
// -----------------------------------------------------------------------------

StreamingServiceDaemonConfig StreamingServiceDaemonConfig::FromCliOptions(
    const ServerCliOptions& opts) {
  StreamingServiceDaemonConfig cfg{};
  cfg.pipe_path = opts.pipe_path;
  cfg.tcp_ipc_port = opts.tcp_ipc_port;
  cfg.enable_tcp_ipc = (opts.tcp_ipc_port != 0U);
  cfg.tcp_ipc_host = std::string(protocol::ipc_constants::kLocalTcpHost);
  cfg.control_shim_path = opts.control_shim_path;
  cfg.frame_socket_path = opts.frame_socket_path;
  const std::string norm_region = NormalizeRegion(opts.region);
  cfg.region = norm_region.empty() ? "CN" : norm_region;

  cfg.peer_config.detector_config.enable_usb_server = opts.enable_usb;
  cfg.peer_config.detector_config.enable_mdns = opts.enable_mdns;
  cfg.peer_config.detector_config.enable_broadcast = opts.enable_broadcast;
  cfg.peer_config.detector_config.enable_manual = opts.enable_manual;

  cfg.remote_config.region = cfg.region;
  cfg.remote_config.opt_in_network_fetch = false;

  cfg.session_config.enable_pipewire = opts.enable_pipewire;
  cfg.session_config.allow_software_fallback = opts.allow_software_fallback;

  cfg.vr_config.enable_steamvr_ipc = opts.enable_steamvr_ipc;
  cfg.vr_config.steamvr_socket_path = opts.steamvr_socket_path;
  cfg.vr_config.enable_vrcft_osc = opts.enable_vrcft_osc;
  cfg.vr_config.vrcft_osc_config.target_port = opts.vrcft_osc_port;
  cfg.vr_config.dpvr_direct_mode = opts.dpvr_direct_mode;
  return cfg;
}

StreamingServiceDaemon::StreamingServiceDaemon(StreamingServiceDaemonConfig config)
    : config_(std::move(config)),
      state_(std::make_shared<SharedState>()),
      vr_state_(std::make_shared<VrState>()) {
  if (config_.peer_config.local_service_info.service_id.empty()) {
    config_.peer_config.local_service_info.service_id =
        "xre_" + protocol::GenerateRandomId(kDefaultServiceSuffixLen);
  }
  config_.peer_config.local_service_info.service_type = common::StreamingServiceType::kMrExternal;
  const std::string hostname = DetectHostname();
  if (config_.peer_config.local_service_info.service_name.empty()) {
    // Upstream ps_server _main (0x100022564) sets both service_name and device_name to hostname.
    config_.peer_config.local_service_info.service_name = hostname;
  }
  if (config_.peer_config.local_service_info.service_version.empty()) {
    config_.peer_config.local_service_info.service_version =
        std::string(protocol::ipc_constants::kServiceVersion);
  }
  config_.peer_config.detector_config.local_service_id =
      config_.peer_config.local_service_info.service_id;

  if (config_.peer_config.local_device_info.device_id.empty()) {
    config_.peer_config.local_device_info.device_id = DetectMachineDeviceId();
  }
  if (config_.peer_config.local_device_info.device_name.empty()) {
    config_.peer_config.local_device_info.device_name = hostname;
  }
  if (config_.peer_config.local_device_info.device_os_type.empty()) {
    config_.peer_config.local_device_info.device_os_type = "Linux";
  }
  if (config_.peer_config.local_device_info.device_version.empty()) {
    // Upstream ps_server _main (0x100022564) populates DeviceInfo.device_version = "n/a".
    config_.peer_config.local_device_info.device_version = "n/a";
  }
  if (config_.remote_config.pc_device_id.empty()) {
    config_.remote_config.pc_device_id = config_.peer_config.local_device_info.device_id;
  }

  task_queue_ = std::make_shared<base::TaskQueue>("server-main");
  remote_config_manager_ =
      std::make_shared<protocol::RemoteConfigManager>(config_.remote_config);
  peer_manager_ = std::make_shared<protocol::PeerServiceManager>(
      config_.peer_config, task_queue_, remote_config_manager_.get());
  session_runtime_ =
      std::make_shared<StreamingSessionRuntime>(config_.session_config, task_queue_);

  vr_state_->hand_gesture_engine.SetConfig(config_.vr_config.hand_gesture_config);
  vr_state_->eye_tracking_processor.SetConfig(config_.vr_config.eye_tracking_config);
  vr_state_->dpvr_direct_mode = config_.vr_config.dpvr_direct_mode;
}

StreamingServiceDaemon::~StreamingServiceDaemon() {
  Stop();
}

void StreamingServiceDaemon::AddDiscoveryBackend(
    std::shared_ptr<protocol::IDiscoveryBackend> backend) {
  if (peer_manager_) {
    peer_manager_->AddDiscoveryBackend(std::move(backend));
  }
}

common::Result StreamingServiceDaemon::AcquireInstanceLock() {
  if (!config_.acquire_instance_lock) {
    return common::Result::Ok();
  }
  const std::filesystem::path lock_path = ResolveLockFilePath();
  const int fd = ::open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600);
  if (fd < 0) {
    OPENPICO_LOG_ERROR("Failed to open instance lock '{}': errno={}", lock_path.string(), errno);
    return common::errors::service::kServiceManagerError.ToResult();
  }
  if (::flock(fd, LOCK_EX | LOCK_NB) != 0) {
    const int err = errno;
    ::close(fd);
    OPENPICO_LOG_ERROR("Another openpico-server instance holds lock '{}' (errno={})",
                       lock_path.string(), err);
    return common::errors::service::kServiceManagerError.ToResult();
  }
  lock_fd_.Reset(fd);
  return common::Result::Ok();
}

void StreamingServiceDaemon::ReleaseInstanceLock() {
  if (lock_fd_.Valid()) {
    (void)::flock(lock_fd_.Get(), LOCK_UN);
    lock_fd_.Reset();
  }
}

common::Result StreamingServiceDaemon::Start() {
  WarmUpProtoDescriptorsOnce();
  std::lock_guard<std::mutex> life_lock(lifecycle_mutex_);
  if (running_.load(std::memory_order_acquire)) {
    return common::Result::Ok();
  }

  if (const auto lock_res = AcquireInstanceLock(); !lock_res.ok()) {
    return lock_res;
  }

  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->stopping = false;
    state_->active_target_conn_id.clear();
  }

  if (!task_queue_->IsRunning()) {
    task_queue_->Start();
  }

  if (const auto rc_res = remote_config_manager_->Initialize(); !rc_res.ok()) {
    OPENPICO_LOG_WARN("RemoteConfigManager init returned {}; continuing offline",
                      rc_res.ToString());
  }
  std::weak_ptr<SharedState> weak_state = state_;
  remote_config_manager_->SetUpdatedCallback([this, weak_state](const std::filesystem::path& path) {
    auto st = weak_state.lock();
    if (!st) return;
    {
      std::lock_guard<std::mutex> lock(st->mutex);
      if (st->stopping) return;
    }
    ps_rpc::pico_connect::RemoteConfigChangedEvent ev;
    ev.set_file_path(path.string());
    SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, ev);
  });

  if (const auto rt_res = session_runtime_->Init(); !rt_res.ok()) {
    OPENPICO_LOG_ERROR("StreamingSessionRuntime Init failed: {}", rt_res.ToString());
    StopLocked();
    return rt_res;
  }
  session_runtime_->SetEventStreamNotifyCallback(
      [this, weak_state](const ps_rpc::EventMessage& event) {
        auto st = weak_state.lock();
        if (!st) return;
        {
          std::lock_guard<std::mutex> lock(st->mutex);
          if (st->stopping) return;
        }
        HandleEventStreamNotifyFromHmd(event);
      });

  if (!config_.frame_socket_path.empty()) {
    frame_ipc_server_ =
        std::make_unique<common::DesktopFrameIpcServer>(config_.frame_socket_path);
    const bool frame_started =
        frame_ipc_server_->Start([this, weak_state](const common::ReceivedDesktopFrame& frame) {
          auto st = weak_state.lock();
          if (!st) return;
          {
            std::lock_guard<std::mutex> lock(st->mutex);
            if (st->stopping) return;
          }
          HandleIncomingDesktopFrame(frame);
        });
    if (!frame_started) {
      OPENPICO_LOG_ERROR("Failed to start DesktopFrameIpcServer on '{}'",
                         config_.frame_socket_path);
      frame_ipc_server_.reset();
      StopLocked();
      return common::errors::service::kTransportError.ToResult();
    }
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->resolved_frame_socket_path = frame_ipc_server_->SocketPath();
  }

  peer_observer_adapter_ = std::make_shared<PeerObserverAdapter>(this, state_);
  peer_manager_->SetObserver(peer_observer_adapter_);
  WireSwitchHandlers();

  local_accept_observer_ = std::make_shared<LocalAcceptObserver>(this, state_);

  if (!config_.pipe_path.empty()) {
    base::TransportServerConfig srv_cfg{};
    srv_cfg.type = base::TransportType::kLocalStream;
    srv_cfg.session_framing = base::FramingMode{.enable_packet = true, .enable_channel = true};
    srv_cfg.local_addr = base::NetworkEndpoint{.host = config_.pipe_path, .port = 0U};
    srv_cfg.session_send_buffer_bytes = kLocalIpcBufBytes;
    srv_cfg.session_recv_buffer_bytes = kLocalIpcBufBytes;

    local_stream_server_ = std::make_shared<base::TransportServerLocalStream>(srv_cfg, task_queue_);
    if (!local_stream_server_->Start(local_accept_observer_)) {
      OPENPICO_LOG_ERROR("Failed to start LocalStream IPC server on '{}'", config_.pipe_path);
      StopLocked();
      return common::errors::service::kTransportError.ToResult();
    }
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->resolved_pipe_path = local_stream_server_->BoundEndpoint().host;
  }

  if (config_.enable_tcp_ipc || config_.tcp_ipc_port != 0U) {
    base::TransportServerConfig tcp_cfg{};
    tcp_cfg.type = base::TransportType::kTcp;
    tcp_cfg.session_framing = base::FramingMode{.enable_packet = true, .enable_channel = true};
    tcp_cfg.local_addr = base::NetworkEndpoint{
        .host = config_.tcp_ipc_host.empty() ? std::string(protocol::ipc_constants::kLocalTcpHost)
                                             : config_.tcp_ipc_host,
        .port = config_.tcp_ipc_port,
    };
    tcp_cfg.session_send_buffer_bytes = kLocalIpcBufBytes;
    tcp_cfg.session_recv_buffer_bytes = kLocalIpcBufBytes;

    base::Tcp3TimingConfig timing{};
    timing.recovery_window_ms = 0U;
    tcp_ipc_server_ = std::make_shared<base::TransportServerTcp3>(tcp_cfg, task_queue_, timing);
    if (!tcp_ipc_server_->Start(local_accept_observer_)) {
      OPENPICO_LOG_ERROR("Failed to start TCP IPC server on {}:{}", tcp_cfg.local_addr.host,
                         tcp_cfg.local_addr.port);
      StopLocked();
      return common::errors::service::kTransportError.ToResult();
    }
    bound_tcp_ipc_port_.store(tcp_ipc_server_->BoundEndpoint().port, std::memory_order_release);
  }

  // Probe SteamVR installation and PICO Space Pro DP-VR connector (opt-in/configurable for tests).
  vr_dpvr_skipped_frames_.store(0U, std::memory_order_relaxed);
  vr_eye_frame_rx_count_.store(0U, std::memory_order_relaxed);
  {
    bool steamvr_found = false;
    if (config_.vr_config.probe_steamvr_on_start) {
      const auto install =
          vr::SteamVrManager::DiscoverInstallation(config_.vr_config.steamvr_discovery_options);
      steamvr_found = install.found;
    }
    bool dpvr_found = false;
    std::string dpvr_conn;
    if (config_.vr_config.probe_dpvr_on_start) {
      const auto connectors = vr::DiscoverDpVrDisplays(config_.vr_config.dpvr_discovery_options);
      for (const auto& c : connectors) {
        if (c.connected && (c.is_pico_hmd || c.matched_override)) {
          dpvr_found = true;
          dpvr_conn = c.connector_name;
          break;
        }
      }
    }
    std::lock_guard<std::mutex> vlock(vr_state_->mutex);
    vr_state_->stopping = false;
    vr_state_->steamvr_installed = steamvr_found;
    vr_state_->steamvr_state = steamvr_found ? ps_rpc::pico_connect::kSteamVRStateInstalled
                                             : ps_rpc::pico_connect::kSteamVRStateUndef;
    vr_state_->dpvr_detected = dpvr_found;
    vr_state_->dpvr_direct_mode = config_.vr_config.dpvr_direct_mode;
    vr_state_->dpvr_connector_name = std::move(dpvr_conn);
    vr_state_->hand_gesture_engine.Reset();
    vr_state_->eye_tracking_processor.Reset();
    vr_state_->has_latest_eye = false;
    vr_state_->has_latest_face = false;
    vr_state_->tracking_snapshot = {};
  }

  if (config_.vr_config.enable_steamvr_ipc && !config_.vr_config.steamvr_socket_path.empty()) {
    const auto ipc_res = EnsureSteamVrIpcStarted();
    if (!ipc_res.ok()) {
      OPENPICO_LOG_WARN("SteamVrIpcServer failed on '{}': {}; continuing without SteamVR IPC",
                        config_.vr_config.steamvr_socket_path, ipc_res.ToString());
    }
  }

  if (config_.vr_config.enable_vrcft_osc) {
    auto osc = std::make_shared<vr::VrcftOscServer>(config_.vr_config.vrcft_osc_config);
    const auto osc_res = osc->Start();
    if (osc_res.ok()) {
      std::lock_guard<std::mutex> vlock(vr_state_->mutex);
      vr_state_->vrcft_osc = std::move(osc);
    } else {
      OPENPICO_LOG_WARN("VrcftOscServer failed to start: {}; continuing without VRCFT OSC",
                        osc_res.ToString());
    }
  }

  // Publish running_ BEFORE binding ControlShimServer so the first status query after socket
  // creation always observes running=true and populated VR/IPC readiness.
  running_.store(true, std::memory_order_release);

  if (!config_.control_shim_path.empty()) {
    control_shim_ = std::make_shared<ControlShimServer>(
        config_.control_shim_path, task_queue_, [this, weak_state]() -> std::string {
          auto st = weak_state.lock();
          if (!st) return "{}";
          {
            std::lock_guard<std::mutex> lock(st->mutex);
            if (st->stopping) return "{}";
          }
          return StatusJson();
        });
    if (!control_shim_->Start()) {
      OPENPICO_LOG_WARN("ControlShimServer failed on '{}'; continuing without shim",
                        config_.control_shim_path);
      control_shim_.reset();
    }
  }

  return common::Result::Ok();
}

void StreamingServiceDaemon::Stop() {
  std::lock_guard<std::mutex> life_lock(lifecycle_mutex_);
  StopLocked();
}

void StreamingServiceDaemon::StopLocked() {
  const bool was_running = running_.exchange(false, std::memory_order_acq_rel);
  bound_tcp_ipc_port_.store(0U, std::memory_order_release);

  struct ClientStopSnapshot {
    std::shared_ptr<LocalClientSession> client;
    bool registered = false;
    std::string client_id;
  };
  std::vector<ClientStopSnapshot> active_clients;
  std::string pipe_to_unlink;
  std::shared_ptr<vr::SteamVrIpcServer> steamvr_ipc_to_stop;
  std::shared_ptr<vr::VrcftOscServer> vrcft_osc_to_stop;
  {
    std::lock_guard<std::mutex> vlock(vr_state_->mutex);
    vr_state_->stopping = true;
    steamvr_ipc_to_stop = std::move(vr_state_->steamvr_ipc);
    vrcft_osc_to_stop = std::move(vr_state_->vrcft_osc);
  }
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->stopping && !was_running && state_->clients.empty() && !local_stream_server_ &&
        !tcp_ipc_server_ && !control_shim_ && !frame_ipc_server_ && !steamvr_ipc_to_stop &&
        !vrcft_osc_to_stop) {
      ReleaseInstanceLock();
      return;
    }
    state_->stopping = true;
    state_->desktop_stats_timer.Cancel();
    state_->desktop_stats_running = false;
    state_->active_target_conn_id.clear();
    pipe_to_unlink = std::move(state_->resolved_pipe_path);
    state_->resolved_pipe_path.clear();
    state_->resolved_frame_socket_path.clear();
    active_clients.reserve(state_->clients.size());
    for (auto& [id, cli] : state_->clients) {
      (void)id;
      if (cli) {
        active_clients.push_back(ClientStopSnapshot{
            .client = cli,
            .registered = cli->registered,
            .client_id = cli->client_id,
        });
        cli->registered = false;
      }
    }
    state_->clients.clear();
  }

  // Send graceful DisconnectClient (cmd_id = 0xBB9) to every registered local IPC client.
  std::vector<ClientStopSnapshot> to_notify;
  for (const auto& snap : active_clients) {
    if (snap.client && snap.registered && snap.client->rpc && snap.client->rpc->IsRunning()) {
      to_notify.push_back(snap);
    }
  }
  if (!to_notify.empty() && task_queue_ && !task_queue_->IsCurrentThread()) {
    auto remaining = std::make_shared<std::atomic<size_t>>(to_notify.size());
    auto prom = std::make_shared<std::promise<void>>();
    auto fut = prom->get_future();
    const std::string svc_id = LocalServiceId();
    for (const auto& snap : to_notify) {
      ps_rpc::DisconnectClientReq req;
      req.set_reason("service_shutdown");
      req.set_service_id(svc_id);
      req.set_client_id(snap.client_id);
      snap.client->rpc->SendRequest(
          protocol::streaming_client_cmd::kDisconnectClient, req, kDisconnectClientTimeout,
          [remaining, prom](protocol::RpcError /*err*/, std::span<const std::byte> /*body*/) {
            if (remaining->fetch_sub(1U, std::memory_order_acq_rel) == 1U) {
              prom->set_value();
            }
          });
    }
    (void)fut.wait_for(kDisconnectClientWaitLimit);
  }

  if (steamvr_ipc_to_stop) {
    steamvr_ipc_to_stop->SetClientHelloCallback(nullptr);
    steamvr_ipc_to_stop->SetHapticCallback(nullptr);
    steamvr_ipc_to_stop->SetEyeFrameCallback(nullptr);
    steamvr_ipc_to_stop->Stop();
  }
  if (frame_ipc_server_) {
    frame_ipc_server_->Stop();
    frame_ipc_server_.reset();
  }
  if (control_shim_) {
    control_shim_->Stop();
    control_shim_.reset();
  }
  if (local_stream_server_) {
    local_stream_server_->Stop();
    local_stream_server_.reset();
  }
  if (tcp_ipc_server_) {
    tcp_ipc_server_->Stop();
    tcp_ipc_server_.reset();
  }
  local_accept_observer_.reset();

  for (auto& snap : active_clients) {
    auto& cli = snap.client;
    if (!cli) continue;
    if (snap.registered && !snap.client_id.empty()) {
      if (peer_manager_) {
        peer_manager_->PicoConnectSwitch()->UnregisterLocalClient(snap.client_id);
        peer_manager_->PdcSwitch()->UnregisterLocalClient(snap.client_id);
        peer_manager_->NotifyLocalClientDisconnected(snap.client_id);
      }
    }
    if (cli->rpc) {
      cli->rpc->Stop();
    }
    if (cli->mux) {
      cli->mux->SetControlReceiveCallback(nullptr);
      cli->mux->SetClosedCallback(nullptr);
      cli->mux->DetachSession();
    }
    if (cli->transport) {
      cli->transport->SetObserver({});
      cli->transport->Close();
    }
    cli->transport_observer.reset();
  }
  active_clients.clear();

  if (remote_config_manager_) {
    remote_config_manager_->SetUpdatedCallback(nullptr);
  }

  // Stop peer_manager_ (USB2/TCP3 threads) and task_queue_ BEFORE session_runtime_->Shutdown()
  // so no in-flight HMD or local IPC callbacks can resurrect a session after Shutdown().
  if (peer_manager_) {
    peer_manager_->SetObserver({});
    peer_manager_->PicoConnectSwitch()->SetPeerEventCallback(nullptr);
    peer_manager_->PicoConnectSwitch()->SetLocalClientEventCallback(nullptr);
    peer_manager_->PicoConnectSwitch()->SetDynamicCommandHandlers({});
    peer_manager_->PdcSwitch()->SetPeerEventCallback(nullptr);
    peer_manager_->PdcSwitch()->SetLocalClientEventCallback(nullptr);
    peer_manager_->Stop();
  }
  peer_observer_adapter_.reset();

  if (task_queue_ && !task_queue_->IsCurrentThread()) {
    task_queue_->Stop();
  }

  if (vrcft_osc_to_stop) {
    vrcft_osc_to_stop->Stop();
  }
  {
    std::lock_guard<std::mutex> vlock(vr_state_->mutex);
    vr_state_->steamvr_ipc.reset();
    vr_state_->vrcft_osc.reset();
    vr_state_->resolved_steamvr_socket_path.clear();
    vr_state_->steamvr_state = ps_rpc::pico_connect::kSteamVRStateUndef;
    vr_state_->hand_gesture_engine.Reset();
    vr_state_->eye_tracking_processor.Reset();
    vr_state_->has_latest_eye = false;
    vr_state_->has_latest_face = false;
  }

  if (session_runtime_) {
    session_runtime_->SetEventStreamNotifyCallback(nullptr);
    session_runtime_->Shutdown();
  }

  if (!pipe_to_unlink.empty()) {
    (void)common::SafeUnlinkSocketIfStale(pipe_to_unlink);
  }
  ReleaseInstanceLock();
}

// -----------------------------------------------------------------------------
// Diagnostics & Accessors
// -----------------------------------------------------------------------------

std::string StreamingServiceDaemon::ResolvedPipePath() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->resolved_pipe_path;
}

std::string StreamingServiceDaemon::ResolvedFrameSocketPath() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  return state_->resolved_frame_socket_path;
}

std::string StreamingServiceDaemon::ResolvedSteamVrSocketPath() const {
  std::lock_guard<std::mutex> vlock(vr_state_->mutex);
  return vr_state_->resolved_steamvr_socket_path;
}

ps_rpc::pico_connect::SteamVRState StreamingServiceDaemon::CurrentSteamVrState() const noexcept {
  std::lock_guard<std::mutex> vlock(vr_state_->mutex);
  return vr_state_->steamvr_state;
}

uint16_t StreamingServiceDaemon::BoundVrcftOscQueryPort() const noexcept {
  std::shared_ptr<vr::VrcftOscServer> osc;
  {
    std::lock_guard<std::mutex> vlock(vr_state_->mutex);
    osc = vr_state_->vrcft_osc;
  }
  return osc ? osc->OscQueryPort() : 0U;
}

bool StreamingServiceDaemon::IsDpVrDetected() const noexcept {
  std::lock_guard<std::mutex> vlock(vr_state_->mutex);
  return vr_state_->dpvr_detected;
}

uint64_t StreamingServiceDaemon::DpVrSkippedEncodeFrames() const noexcept {
  return vr_dpvr_skipped_frames_.load(std::memory_order_acquire);
}

vr::VrcftOscStats StreamingServiceDaemon::VrcftStats() const noexcept {
  std::shared_ptr<vr::VrcftOscServer> osc;
  {
    std::lock_guard<std::mutex> vlock(vr_state_->mutex);
    osc = vr_state_->vrcft_osc;
  }
  return osc ? osc->Stats() : vr::VrcftOscStats{};
}

std::shared_ptr<vr::SteamVrIpcServer> StreamingServiceDaemon::SteamVrIpc() const {
  std::lock_guard<std::mutex> vlock(vr_state_->mutex);
  return vr_state_->steamvr_ipc;
}

uint16_t StreamingServiceDaemon::BoundTcpIpcPort() const noexcept {
  return bound_tcp_ipc_port_.load(std::memory_order_acquire);
}

uint16_t StreamingServiceDaemon::MajorServicePort() const noexcept {
  return peer_manager_ ? peer_manager_->GetMajorServicePort() : 0U;
}

uint16_t StreamingServiceDaemon::ManualDetectPort() const noexcept {
  return peer_manager_ ? peer_manager_->GetManualDetectPort() : 0U;
}

std::string StreamingServiceDaemon::LocalServiceId() const {
  return peer_manager_ ? peer_manager_->LocalServiceId() : "";
}

size_t StreamingServiceDaemon::ConnectedLocalClientCount() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  size_t count = 0U;
  for (const auto& [id, cli] : state_->clients) {
    (void)id;
    if (cli && cli->registered) {
      ++count;
    }
  }
  return count;
}

std::string StreamingServiceDaemon::StatusJson() const {
  nlohmann::json j;
  j["service_version"] = std::string(protocol::ipc_constants::kServiceVersion);
  j["server_version"] = std::string(kServerVersion);
  j["region"] = config_.region;
  j["service_id"] = LocalServiceId();
  j["pipe_path"] = ResolvedPipePath();
  j["frame_socket_path"] = ResolvedFrameSocketPath();
  j["tcp_ipc_port"] = BoundTcpIpcPort();
  j["major_service_port"] = MajorServicePort();
  j["manual_detect_port"] = ManualDetectPort();
  j["running"] = IsRunning();
  j["local_clients"] = ConnectedLocalClientCount();
  j["primary_client_attached"] = HasPrimaryLocalClient();
  j["connect_state"] =
      peer_manager_ ? std::string(ConnectStateToString(peer_manager_->ConnectState())) : "undef";
  j["session_active"] = session_runtime_ && session_runtime_->IsActive();
  j["encoder_device"] = session_runtime_ ? session_runtime_->ActiveEncoderDeviceName() : "";
  j["encoder_backend"] = session_runtime_ ? session_runtime_->ActiveEncoderBackendName() : "";
  j["abr_enabled"] = session_runtime_ && session_runtime_->IsAbrEnabled();
  j["abr_target_kbps"] = session_runtime_ ? session_runtime_->AbrTargetKbps() : 0;
  j["frame_ipc_rx_frames"] = frame_ipc_rx_count_.load(std::memory_order_relaxed);

  nlohmann::json peers_arr = nlohmann::json::array();
  protocol::HeadsetProtocolGeneration active_proto_gen =
      protocol::HeadsetProtocolGeneration::kAuto;
  if (peer_manager_) {
    const std::string target_id = peer_manager_->ActiveTargetConnectionId();
    if (!target_id.empty()) {
      active_proto_gen = peer_manager_->PeerProtocolGeneration(target_id);
    }
    const auto peers = peer_manager_->ConnectedPeers();
    for (const auto& conn : peers) {
      if (!conn) {
        continue;
      }
      if (active_proto_gen == protocol::HeadsetProtocolGeneration::kAuto) {
        active_proto_gen = conn->ProtocolGeneration();
      }
      const auto dev = conn->RemoteDeviceInfo();
      const auto svc = conn->RemoteServiceInfo();
      const auto ep = conn->RemoteEndpoint();
      peers_arr.push_back({
          {"connection_id", conn->ConnectionId()},
          {"service_id", svc.service_id},
          {"device_id", dev.device_id},
          {"device_name", dev.device_name},
          {"device_os_type", dev.device_os_type},
          {"connection_type", static_cast<int>(conn->ConnectionType())},
          {"remote_ip", ep.host},
          {"keepalive_rtt_ms", conn->LatestKeepAliveRttMs()},
          {"protocol_generation", std::string(protocol::ToString(conn->ProtocolGeneration()))},
      });
    }
  }
  j["connected_peers"] = peers_arr.size();
  j["peers"] = std::move(peers_arr);

  // Strictly additive VR runtime telemetry object (Wave 2A).
  std::shared_ptr<vr::SteamVrIpcServer> steamvr_ipc;
  std::shared_ptr<vr::VrcftOscServer> vrcft_osc;
  ps_rpc::pico_connect::SteamVRState steamvr_state = ps_rpc::pico_connect::kSteamVRStateUndef;
  std::string steamvr_socket_path;
  bool dpvr_detected = false;
  bool dpvr_direct_mode = false;
  {
    std::lock_guard<std::mutex> vlock(vr_state_->mutex);
    steamvr_ipc = vr_state_->steamvr_ipc;
    vrcft_osc = vr_state_->vrcft_osc;
    steamvr_state = vr_state_->steamvr_state;
    steamvr_socket_path = vr_state_->resolved_steamvr_socket_path;
    dpvr_detected = vr_state_->dpvr_detected;
    dpvr_direct_mode = vr_state_->dpvr_direct_mode;
  }
  const bool vrcft_running = vrcft_osc && vrcft_osc->IsRunning();
  const uint16_t vrcft_port =
      vrcft_osc ? vrcft_osc->Config().target_port : config_.vr_config.vrcft_osc_config.target_port;
  j["vr"] = {
      {"steamvr_state", std::string(SteamVrStateToString(steamvr_state))},
      {"steamvr_ipc_connected", steamvr_ipc && steamvr_ipc->ConnectedClientCount() > 0U},
      {"steamvr_socket_path", steamvr_socket_path},
      {"vrcft_osc_enabled", vrcft_running},
      {"vrcft_osc_port", vrcft_port},
      {"vrcft_oscquery_port", vrcft_osc ? vrcft_osc->OscQueryPort() : 0U},
      {"dpvr_detected", dpvr_detected},
      {"dpvr_direct_mode", dpvr_direct_mode},
      {"hdr10_active", session_runtime_ && session_runtime_->IsHdr10Active()},
      {"protocol_generation", std::string(protocol::ToString(active_proto_gen))},
  };
  return j.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace);
}

bool StreamingServiceDaemon::HasPrimaryLocalClient() const {
  std::lock_guard<std::mutex> lock(state_->mutex);
  for (const auto& [id, cli] : state_->clients) {
    (void)id;
    if (cli && cli->registered && cli->role == protocol::ClientRole::kPicoConnectExternal) {
      return true;
    }
  }
  return false;
}

void StreamingServiceDaemon::StartDesktopStatsTimer() {
  if (!task_queue_ || !task_queue_->IsRunning() || config_.desktop_stats_interval_ms == 0U) {
    return;
  }
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->stopping || state_->desktop_stats_running) {
      return;
    }
    state_->desktop_stats_running = true;
  }
  ScheduleDesktopStatsTick();
}

void StreamingServiceDaemon::StopDesktopStatsTimer() {
  std::lock_guard<std::mutex> lock(state_->mutex);
  state_->desktop_stats_timer.Cancel();
  state_->desktop_stats_running = false;
}

void StreamingServiceDaemon::ScheduleDesktopStatsTick() {
  if (!task_queue_ || !task_queue_->IsRunning() || config_.desktop_stats_interval_ms == 0U) {
    return;
  }
  std::weak_ptr<SharedState> weak_state = state_;
  std::lock_guard<std::mutex> lock(state_->mutex);
  if (state_->stopping || !state_->desktop_stats_running) {
    return;
  }
  state_->desktop_stats_timer = task_queue_->PostDelayed(
      std::chrono::milliseconds(config_.desktop_stats_interval_ms), [this, weak_state]() {
        auto st = weak_state.lock();
        if (!st) {
          return;
        }
        {
          std::lock_guard<std::mutex> inner_lock(st->mutex);
          if (st->stopping || !st->desktop_stats_running) {
            return;
          }
        }
        if (!session_runtime_ || !session_runtime_->IsActive()) {
          StopDesktopStatsTimer();
          return;
        }
        if (session_runtime_->IsMediaReady()) {
          if (auto stats = session_runtime_->BuildDesktopStreamingStatsProto();
              stats.has_value()) {
            SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, *stats);
          }
        }
        ScheduleDesktopStatsTick();
      });
}

void StreamingServiceDaemon::SendStopAllToPrimaryLocalClient() {
  ps_rpc::pico_connect::StopDisplayStreamingRequest stop_req;
  stop_req.set_request_id(protocol::GenerateRandomId(kDefaultSessionIdLen));
  stop_req.set_stop_all_flag(true);
  SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, stop_req);
}

void StreamingServiceDaemon::EmitExternalDeviceListItem(
    const std::shared_ptr<protocol::PeerServiceConnection>& conn,
    ps_rpc::pico_connect::ListOperationType op) {
  if (!conn) {
    return;
  }
  std::string active_id;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    active_id = state_->active_target_conn_id;
  }
  const auto st =
      (op != ps_rpc::pico_connect::kListOperationRemove && conn->ConnectionId() == active_id)
          ? ps_rpc::pico_connect::kPICOConnectStateConnected
          : ps_rpc::pico_connect::kPICOConnectStateIdle;
  ps_rpc::pico_connect::UpdateExternalDeviceListEvent ev;
  PopulateExternalDeviceListItem(conn, op, st, ev.add_device_list());
  SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, ev);
}

void StreamingServiceDaemon::SendConnectedPeersSnapshot(
    const std::shared_ptr<LocalClientSession>& client) {
  if (!client || !peer_manager_) {
    return;
  }
  const auto peers = peer_manager_->ConnectedPeers();
  if (peers.empty()) {
    return;
  }
  std::string active_id;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    active_id = state_->active_target_conn_id;
  }
  ps_rpc::pico_connect::UpdateExternalDeviceListEvent ev;
  for (const auto& conn : peers) {
    if (!conn) {
      continue;
    }
    const auto st = (conn->ConnectionId() == active_id)
                        ? ps_rpc::pico_connect::kPICOConnectStateConnected
                        : ps_rpc::pico_connect::kPICOConnectStateIdle;
    PopulateExternalDeviceListItem(conn, ps_rpc::pico_connect::kListOperationAdd, st,
                                   ev.add_device_list());
  }
  if (ev.device_list_size() > 0) {
    if (auto msg = protocol::MakeEventMessage(ev)) {
      SendEventToLocalSession(client, protocol::switch_types::kPicoConnect, *msg);
    }
  }
}

void StreamingServiceDaemon::SendUnicastDiscoveryProbe(std::string_view target_ip) const {
  const uint16_t major_port = MajorServicePort();
  const std::string sid = LocalServiceId();
  if (major_port == 0U || sid.empty() || target_ip.empty()) {
    return;
  }
  const auto payload = protocol::EncodeBroadcastMessage(sid, major_port);
  if (payload.empty()) {
    return;
  }
  sockaddr_in dst{};
  dst.sin_family = AF_INET;
  dst.sin_port = htons(protocol::kDefaultBroadcastPort);
  if (::inet_pton(AF_INET, std::string(target_ip).c_str(), &dst.sin_addr) != 1) {
    return;
  }
  base::UniqueFd fd(::socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0));
  if (!fd.Valid()) {
    return;
  }
  const ssize_t sent = ::sendto(fd.Get(), payload.data(), payload.size(), MSG_NOSIGNAL,
                                reinterpret_cast<const sockaddr*>(&dst), sizeof(dst));
  if (sent == static_cast<ssize_t>(payload.size())) {
    OPENPICO_LOG_INFO("Sent unicast discovery probe to {}:{} (service_id={}, tcp_port={})",
                      target_ip, protocol::kDefaultBroadcastPort, sid, major_port);
  }
}

bool StreamingServiceDaemon::HandleLocalDynamicCommandAction(const ps_rpc::EventMessage& event) {
  if (event.event_type() != protocol::switch_types::kEventDynamicCommand) {
    return false;
  }
  auto parsed_ev = protocol::ParseEventMessage<ps_rpc::pico_connect::DynamicCommandEvent>(event);
  if (!parsed_ev.has_value()) {
    return false;
  }
  const auto j = nlohmann::json::parse(parsed_ev->command(), nullptr, false);
  if (j.is_discarded() || !j.is_object()) {
    return false;
  }
  const auto action_it = j.find("action");
  if (action_it == j.end() || !action_it->is_string()) {
    return false;
  }
  const std::string action = action_it->get<std::string>();

  if (action == "connect_device") {
    std::string device_id;
    if (auto it = j.find("device_id"); it != j.end() && it->is_string()) {
      device_id = it->get<std::string>();
    }
    if (device_id.empty() || !peer_manager_) {
      return true;
    }
    std::shared_ptr<protocol::PeerServiceConnection> match;
    for (const auto& conn : peer_manager_->ConnectedPeers()) {
      if (!conn) {
        continue;
      }
      if (conn->RemoteDeviceInfo().device_id == device_id || conn->ConnectionId() == device_id ||
          conn->RemoteServiceInfo().service_id == device_id) {
        match = conn;
        break;
      }
    }
    if (!match) {
      OPENPICO_LOG_WARN("DynamicCommand connect_device: peer '{}' not currently connected",
                        device_id);
      return true;
    }
    const std::string conn_id = match->ConnectionId();
    (void)peer_manager_->PicoConnectSwitch()->SetActivePeer(conn_id);
    OPENPICO_LOG_INFO("DynamicCommand connect_device: selected peer conn_id={} device_id={}",
                      conn_id, match->RemoteDeviceInfo().device_id);

    if (peer_manager_->ConnectState() == ps_rpc::pico_connect::kPICOConnectStateConnected &&
        peer_manager_->ActiveTargetConnectionId() == conn_id) {
      ps_rpc::pico_connect::UpdateDeviceStateEvent state_ev;
      common::cvt::ToProto(match->RemoteDeviceInfo(), state_ev.mutable_hmd_device_info());
      common::cvt::ToProto(config_.peer_config.local_device_info,
                           state_ev.mutable_external_device_info());
      state_ev.set_connection_type(common::cvt::ToProto(match->ConnectionType()));
      state_ev.set_state_type(ps_rpc::pico_connect::kPICOConnectStateConnected);
      SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, state_ev);
    } else {
      EmitExternalDeviceListItem(match, ps_rpc::pico_connect::kListOperationUpdate);
    }
    return true;
  }

  if (action == "connect_manual_ip") {
    std::string raw_ip;
    if (auto it = j.find("ip"); it != j.end() && it->is_string()) {
      raw_ip = it->get<std::string>();
    }
    int64_t raw_port = 0;
    if (auto it = j.find("port"); it != j.end() && it->is_number_integer()) {
      raw_port = it->get<int64_t>();
    }
    const uint16_t json_port = static_cast<uint16_t>(std::clamp<int64_t>(raw_port, 0, 65535));
    if (raw_ip.empty() || !peer_manager_) {
      return true;
    }
    const auto [host, port] = SplitHostAndOptionalPort(raw_ip, json_port);
    if (host.empty()) {
      return true;
    }

    for (const auto& conn : peer_manager_->ConnectedPeers()) {
      if (conn && conn->RemoteEndpoint().host == host) {
        OPENPICO_LOG_INFO("DynamicCommand connect_manual_ip: reusing existing peer {} ({})",
                          conn->ConnectionId(), host);
        (void)peer_manager_->PicoConnectSwitch()->SetActivePeer(conn->ConnectionId());
        EmitExternalDeviceListItem(conn, ps_rpc::pico_connect::kListOperationUpdate);
        return true;
      }
    }

    const uint16_t local_manual_port = ManualDetectPort();
    if (port != 0U && port != local_manual_port) {
      base::TransportClientConfig tcfg{};
      tcfg.type = base::TransportType::kTcp;
      tcfg.framing = base::FramingMode{.enable_packet = true, .enable_channel = true};
      tcfg.remote_addr = base::NetworkEndpoint{.host = host, .port = port};
      auto cli = std::make_shared<base::TransportClientTcp3>(
          tcfg, task_queue_, config_.peer_config.detector_config.tcp3_timing);
      auto attached = peer_manager_->AttachTransportSession(cli, /*outbound=*/true,
                                                            "manual_" + host);
      if (attached) {
        OPENPICO_LOG_INFO("DynamicCommand connect_manual_ip: initiated outbound TCP3 to {}:{}",
                          host, port);
      } else {
        cli->Close();
        OPENPICO_LOG_WARN("DynamicCommand connect_manual_ip: failed to attach TCP3 to {}:{}",
                          host, port);
      }
    } else {
      SendUnicastDiscoveryProbe(host);
    }
    return true;
  }

  return false;
}

// -----------------------------------------------------------------------------
// Switch Wiring & Local Client Routing Helpers
// -----------------------------------------------------------------------------

void StreamingServiceDaemon::WireSwitchHandlers() {
  if (!peer_manager_) {
    return;
  }
  auto pico_sw = peer_manager_->PicoConnectSwitch();
  auto pdc_sw = peer_manager_->PdcSwitch();
  std::weak_ptr<SharedState> weak_state = state_;

  pico_sw->SetAutoRoutingEnabled(false);
  pico_sw->SetPeerEventCallback(
      [this, weak_state](const std::string& conn_id, const ps_rpc::EventMessage& event) {
        auto st = weak_state.lock();
        if (!st) return;
        {
          std::lock_guard<std::mutex> lock(st->mutex);
          if (st->stopping) return;
        }
        HandleHmdPicoConnectEvent(conn_id, event);
      });
  pico_sw->SetLocalClientEventCallback([this, weak_state](const std::string& client_id,
                                                          protocol::ClientRole role,
                                                          const ps_rpc::EventMessage& event) {
    auto st = weak_state.lock();
    if (!st) return;
    {
      std::lock_guard<std::mutex> lock(st->mutex);
      if (st->stopping) return;
    }
    HandleLocalPicoConnectEvent(client_id, role, event);
  });

  protocol::DynamicCommandHandlers dyn_handlers{};
  dyn_handlers.on_qos_sample = [this, weak_state](std::string_view raw_json) {
    auto st = weak_state.lock();
    if (!st) return;
    {
      std::lock_guard<std::mutex> lock(st->mutex);
      if (st->stopping) return;
    }
    if (session_runtime_) {
      session_runtime_->ProcessStreamingQosSample(raw_json);
    }
  };
  dyn_handlers.on_hmd_screen_state = [this, weak_state](bool screen_on,
                                                        std::string_view /*raw_json*/) {
    auto st = weak_state.lock();
    if (!st) return;
    {
      std::lock_guard<std::mutex> lock(st->mutex);
      if (st->stopping) return;
    }
    if (session_runtime_) {
      session_runtime_->HandleHmdScreenState(screen_on);
    }
  };
  pico_sw->SetDynamicCommandHandlers(std::move(dyn_handlers));

  pdc_sw->SetAutoRoutingEnabled(true);
}

void StreamingServiceDaemon::SendEventToLocalSession(
    const std::shared_ptr<LocalClientSession>& client, std::string_view switch_type,
    const ps_rpc::EventMessage& event) {
  if (!client) {
    return;
  }
  uint8_t remote_ch = protocol::kInvalidChannelId;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->stopping || !client->registered) {
      return;
    }
    auto it = client->remote_switch_channels.find(std::string(switch_type));
    if (it != client->remote_switch_channels.end()) {
      remote_ch = it->second;
    }
  }
  if (protocol::IsDynamicChannelId(remote_ch) && client->mux) {
    std::string wire;
    if (event.SerializeToString(&wire)) {
      (void)client->mux->SendOnChannel(remote_ch, StringToBytes(wire));
      return;
    }
  }
  if (client->rpc) {
    (void)client->rpc->SendNotify(protocol::streaming_client_cmd::kProcessNotifyEvent, event);
  }
}

void StreamingServiceDaemon::SendEventToPrimaryLocalClient(std::string_view switch_type,
                                                           const ps_rpc::EventMessage& event) {
  const protocol::ClientRole primary_role =
      (switch_type == protocol::switch_types::kPdc) ? protocol::ClientRole::kStreamingControl
                                                    : protocol::ClientRole::kPicoConnectExternal;
  std::shared_ptr<LocalClientSession> target;
  uint64_t best_id = 0U;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    for (const auto& [id, cli] : state_->clients) {
      if (cli && cli->registered && cli->role == primary_role && id >= best_id) {
        best_id = id;
        target = cli;
      }
    }
  }
  if (target) {
    SendEventToLocalSession(target, switch_type, event);
  }
}

void StreamingServiceDaemon::SendProtoToPrimaryLocalClient(std::string_view switch_type,
                                                           const google::protobuf::Message& msg) {
  auto ev = protocol::MakeEventMessage(msg);
  if (!ev) {
    return;
  }
  SendEventToPrimaryLocalClient(switch_type, *ev);
}

// -----------------------------------------------------------------------------
// Local IPC Client Handling
// -----------------------------------------------------------------------------

void StreamingServiceDaemon::HandleAcceptedLocalTransport(
    std::shared_ptr<base::ITransportSession> session) {
  if (!session) {
    return;
  }

  uint64_t internal_id = 0U;
  bool stopping = false;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    stopping = state_->stopping;
    if (!stopping) {
      internal_id = state_->next_internal_id++;
    }
  }
  if (stopping) {
    session->Close();
    return;
  }

  // Fully initialize LocalClientSession BEFORE publishing into state_->clients.
  auto client = std::make_shared<LocalClientSession>();
  client->internal_id = internal_id;
  client->transport = session;
  client->mux = std::make_shared<protocol::ChannelMultiplexer>();

  std::weak_ptr<protocol::ChannelMultiplexer> weak_mux = client->mux;
  client->rpc = std::make_shared<protocol::RpcEndpoint>(
      task_queue_->Executor(), [weak_mux](std::vector<std::byte> bytes) {
        auto mux = weak_mux.lock();
        return mux && mux->SendOnChannel(protocol::kChannelRpcControl, std::move(bytes));
      });

  std::weak_ptr<protocol::RpcEndpoint> weak_rpc = client->rpc;
  client->mux->SetControlReceiveCallback([weak_rpc](uint8_t ch, std::vector<std::byte> payload) {
    if (auto rpc = weak_rpc.lock()) {
      rpc->OnReceiveChannelPayload(ch, payload);
    }
  });

  std::weak_ptr<SharedState> weak_state = state_;
  client->mux->SetClosedCallback(
      [this, weak_state, internal_id](int32_t error_code, std::string_view reason) {
        auto st = weak_state.lock();
        if (!st) return;
        {
          std::lock_guard<std::mutex> lock(st->mutex);
          if (st->stopping) return;
        }
        HandleLocalClientClosed(internal_id, error_code, reason);
      });

  SetupLocalClientRpcHandlers(client);

  const common::ConnectionType conn_type =
      (session->Type() == base::TransportType::kTcp) ? common::ConnectionType::kTcp
                                                     : common::ConnectionType::kUndefined;
  client->mux->AttachSession(session, conn_type);
  client->transport_observer =
      std::make_shared<LocalSessionObserverBridge>(task_queue_, client->mux);
  session->SetObserver(client->transport_observer);
  client->rpc->Start();

  bool published = false;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!state_->stopping) {
      state_->clients[internal_id] = client;
      published = true;
    }
  }
  if (!published) {
    client->rpc->Stop();
    client->mux->SetControlReceiveCallback(nullptr);
    client->mux->SetClosedCallback(nullptr);
    client->mux->DetachSession();
    session->SetObserver({});
    session->Close();
    client->transport_observer.reset();
    return;
  }

  if (!session->Start()) {
    OPENPICO_LOG_WARN("Failed to start accepted local client session {}", internal_id);
    HandleLocalClientClosed(internal_id, -1, "start_failed");
    return;
  }
}

void StreamingServiceDaemon::SetupLocalClientRpcHandlers(
    const std::shared_ptr<LocalClientSession>& client) {
  std::weak_ptr<SharedState> weak_state = state_;
  std::weak_ptr<LocalClientSession> weak_client = client;

  client->rpc->RegisterRequestHandler(
      protocol::streaming_client_cmd::kConnectToService,
      [this, weak_state, weak_client](uint32_t /*cmd_id*/, std::span<const std::byte> body,
                                      protocol::RpcReplyFn reply) {
        auto st = weak_state.lock();
        auto cli = weak_client.lock();
        if (!st || !cli) return;
        {
          std::lock_guard<std::mutex> lock(st->mutex);
          if (st->stopping) return;
        }
        HandleLocalClientConnect(cli, body, std::move(reply));
      });

  client->rpc->RegisterRequestHandler(
      protocol::streaming_client_cmd::kDisconnectFromService,
      [this, weak_state, weak_client](uint32_t /*cmd_id*/, std::span<const std::byte> body,
                                      protocol::RpcReplyFn reply) {
        auto st = weak_state.lock();
        auto cli = weak_client.lock();
        if (!st || !cli) return;
        {
          std::lock_guard<std::mutex> lock(st->mutex);
          if (st->stopping) return;
        }
        HandleLocalClientDisconnect(cli, body, std::move(reply));
      });

  client->rpc->RegisterRequestHandler(
      protocol::streaming_server_cmd::kProcessServiceRequest,
      [this, weak_state, weak_client](uint32_t /*cmd_id*/, std::span<const std::byte> body,
                                      protocol::RpcReplyFn reply) {
        auto st = weak_state.lock();
        auto cli = weak_client.lock();
        if (!st || !cli) return;
        {
          std::lock_guard<std::mutex> lock(st->mutex);
          if (st->stopping) return;
        }
        HandleLocalClientServiceRequest(cli, body, std::move(reply));
      });

  client->rpc->RegisterRequestHandler(
      protocol::streaming_server_cmd::kCompatibleCreateSession,
      [this, weak_state, weak_client](uint32_t /*cmd_id*/, std::span<const std::byte> body,
                                      protocol::RpcReplyFn reply) {
        auto st = weak_state.lock();
        auto cli = weak_client.lock();
        if (!st || !cli) return;
        {
          std::lock_guard<std::mutex> lock(st->mutex);
          if (st->stopping) return;
        }
        HandleLocalCreateSession(cli, body, std::move(reply));
      });

  client->rpc->RegisterRequestHandler(
      protocol::streaming_server_cmd::kCompatibleUpdateSessionState,
      [this, weak_state, weak_client](uint32_t /*cmd_id*/, std::span<const std::byte> body,
                                      protocol::RpcReplyFn reply) {
        auto st = weak_state.lock();
        auto cli = weak_client.lock();
        if (!st || !cli) return;
        {
          std::lock_guard<std::mutex> lock(st->mutex);
          if (st->stopping) return;
        }
        HandleLocalUpdateSessionState(cli, body, std::move(reply));
      });
}

void StreamingServiceDaemon::HandleLocalClientConnect(
    const std::shared_ptr<LocalClientSession>& client, std::span<const std::byte> body,
    protocol::RpcReplyFn reply) {
  ps_rpc::ConnectToServiceReq req;
  if (body.size() > static_cast<size_t>(std::numeric_limits<int>::max()) ||
      !req.ParseFromArray(body.data(), static_cast<int>(body.size()))) {
    ps_rpc::ConnectToServiceResp resp;
    common::cvt::ToProto(common::errors::service::kInvalidRpcMsg.ToResult(), resp.mutable_result());
    ReplyProto(reply, resp);
    return;
  }

  const auto role = protocol::ParseClientRole(req.client_description());
  ps_rpc::ConnectToServiceResp resp;
  resp.set_service_id(LocalServiceId());
  resp.set_service_version(std::string(protocol::ipc_constants::kServiceVersion));

  if (!role.has_value()) {
    OPENPICO_LOG_WARN("Rejected local IPC client with unknown role '{}'", req.client_description());
    common::cvt::ToProto(common::errors::service::kInvalidClientType.ToResult(),
                         resp.mutable_result());
    ReplyProto(reply, resp);
    return;
  }

  std::string cid = req.client_id().empty() ? protocol::GenerateRandomId(8U) : req.client_id();
  bool duplicate_client = false;
  bool stopping = false;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->stopping) {
      stopping = true;
    } else {
      for (const auto& [id, existing] : state_->clients) {
        if (id != client->internal_id && existing && existing->registered &&
            existing->client_id == cid) {
          duplicate_client = true;
          break;
        }
      }
      if (!duplicate_client) {
        client->client_id = cid;
        client->client_name = req.client_name().empty() ? cid : req.client_name();
        client->client_version = req.client_version();
        client->role = *role;
        client->registered = true;
      }
    }
  }
  if (stopping) {
    common::cvt::ToProto(common::errors::service::kServiceManagerError.ToResult(),
                         resp.mutable_result());
    ReplyProto(reply, resp);
    return;
  }
  if (duplicate_client) {
    common::cvt::ToProto(common::errors::service::kClientExisted.ToResult(),
                         resp.mutable_result());
    ReplyProto(reply, resp);
    return;
  }

  if (peer_manager_) {
    const bool was_running = peer_manager_->IsRunning();
    const bool started_ok = peer_manager_->NotifyLocalClientConnected(cid);
    if (!started_ok || !peer_manager_->IsRunning()) {
      {
        std::lock_guard<std::mutex> lock(state_->mutex);
        client->registered = false;
        client->role.reset();
      }
      peer_manager_->NotifyLocalClientDisconnected(cid);
      OPENPICO_LOG_ERROR("PeerServiceManager failed to start for client {}", cid);
      common::cvt::ToProto(common::errors::service::kServiceManagerError.ToResult(),
                           resp.mutable_result());
      ReplyProto(reply, resp);
      return;
    }
    if (!was_running) {
      WireSwitchHandlers();
    }

    const std::string_view sw_type = protocol::SwitchTypeForRole(*role);
    auto sw = (sw_type == protocol::switch_types::kPdc) ? peer_manager_->PdcSwitch()
                                                        : peer_manager_->PicoConnectSwitch();
    const auto reg_res = sw->RegisterLocalClient(protocol::SwitchLocalClient{
        .client_id = cid,
        .role = *role,
        .rpc = client->rpc,
    });
    if (!reg_res.ok()) {
      {
        std::lock_guard<std::mutex> lock(state_->mutex);
        client->registered = false;
        client->role.reset();
      }
      peer_manager_->NotifyLocalClientDisconnected(cid);
      common::cvt::ToProto(reg_res, resp.mutable_result());
      ReplyProto(reply, resp);
      return;
    }
  }

  resp.set_client_id(cid);
  common::cvt::ToProto(common::Result::Ok(), resp.mutable_result());
  ReplyProto(reply, resp);

  OPENPICO_LOG_INFO("Local IPC client connected: id={} role={}", cid, protocol::ToString(*role));

  if (*role == protocol::ClientRole::kPicoConnectExternal) {
    const uint16_t manual_port = ManualDetectPort();
    if (manual_port != 0U) {
      ps_rpc::pico_connect::ManualDetectInfoEvent info;
      info.set_host(std::string(protocol::ipc_constants::kLocalTcpHost));
      info.set_port(manual_port);
      if (auto ev = protocol::MakeEventMessage(info)) {
        SendEventToLocalSession(client, protocol::switch_types::kPicoConnect, *ev);
      }
    }
    std::error_code fs_ec;
    if (remote_config_manager_ && !remote_config_manager_->CacheFilePath().empty() &&
        std::filesystem::exists(remote_config_manager_->CacheFilePath(), fs_ec) && !fs_ec) {
      ps_rpc::pico_connect::RemoteConfigChangedEvent rc_ev;
      rc_ev.set_file_path(remote_config_manager_->CacheFilePath().string());
      if (auto ev = protocol::MakeEventMessage(rc_ev)) {
        SendEventToLocalSession(client, protocol::switch_types::kPicoConnect, *ev);
      }
    }
    SendConnectedPeersSnapshot(client);
  }
}

void StreamingServiceDaemon::HandleLocalClientDisconnect(
    const std::shared_ptr<LocalClientSession>& client, std::span<const std::byte> body,
    protocol::RpcReplyFn reply) {
  ps_rpc::DisconnectFromServiceReq req;
  if (body.size() <= static_cast<size_t>(std::numeric_limits<int>::max())) {
    (void)req.ParseFromArray(body.data(), static_cast<int>(body.size()));
  }

  std::string cid;
  std::optional<protocol::ClientRole> role;
  bool another_primary_exists = false;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    cid = client->client_id;
    role = client->role;
    client->registered = false;
    for (const auto& [other_id, other] : state_->clients) {
      (void)other_id;
      if (other && other->registered && other->role == protocol::ClientRole::kPicoConnectExternal) {
        another_primary_exists = true;
        break;
      }
    }
    if (role == protocol::ClientRole::kPicoConnectExternal && !another_primary_exists) {
      state_->active_target_conn_id.clear();
      state_->cached_connect_config_json.clear();
    }
  }

  ps_rpc::DisconnectFromServiceResp resp;
  common::cvt::ToProto(common::Result::Ok(), resp.mutable_result());
  resp.set_client_id(cid.empty() ? req.client_id() : cid);
  ReplyProto(reply, resp);

  if (role == protocol::ClientRole::kPicoConnectExternal && !another_primary_exists) {
    StopDesktopStatsTimer();
    if (session_runtime_) {
      session_runtime_->Reset();
    }
    if (peer_manager_) {
      const auto st = peer_manager_->ConnectState();
      if (st != ps_rpc::pico_connect::kPICOConnectStateIdle &&
          st != ps_rpc::pico_connect::kPICOConnectStateUndef) {
        (void)peer_manager_->DisconnectActivePeerByLocalUser(
            common::errors::service::kDisconnectByPeer.ToResult());
      }
      peer_manager_->ResetConnectClient();
    }
  }
  if (peer_manager_ && !cid.empty()) {
    peer_manager_->PicoConnectSwitch()->UnregisterLocalClient(cid);
    peer_manager_->PdcSwitch()->UnregisterLocalClient(cid);
    peer_manager_->NotifyLocalClientDisconnected(cid);
  }
}

void StreamingServiceDaemon::HandleLocalClientSwitchPayload(uint64_t internal_id,
                                                            std::string_view switch_type,
                                                            uint8_t channel_id,
                                                            std::vector<std::byte> payload) {
  std::string client_id;
  std::optional<protocol::ClientRole> role;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->stopping) return;
    auto it = state_->clients.find(internal_id);
    if (it == state_->clients.end() || !it->second || !it->second->registered) {
      return;
    }
    auto ch_it = it->second->local_switch_channels.find(std::string(switch_type));
    if (ch_it == it->second->local_switch_channels.end() || ch_it->second != channel_id) {
      return;
    }
    client_id = it->second->client_id;
    role = it->second->role;
  }

  if (payload.size() > static_cast<size_t>(std::numeric_limits<int>::max())) {
    return;
  }
  ps_rpc::EventMessage event;
  if (!event.ParseFromArray(payload.data(), static_cast<int>(payload.size())) ||
      !protocol::IsUnqualifiedEventTypeName(event.event_type())) {
    return;
  }

  if (switch_type == protocol::switch_types::kPicoConnect && role.has_value()) {
    HandleLocalPicoConnectEvent(client_id, *role, event);
  } else if (switch_type == protocol::switch_types::kPdc && peer_manager_) {
    const std::string active_peer = peer_manager_->PdcSwitch()->ActivePeerId();
    if (!active_peer.empty()) {
      (void)peer_manager_->PdcSwitch()->SendEventToPeer(active_peer, event);
    }
  }
}

void StreamingServiceDaemon::HandleLocalClientServiceRequest(
    const std::shared_ptr<LocalClientSession>& client, std::span<const std::byte> body,
    protocol::RpcReplyFn reply) {
  ps_rpc::EventMessage req_event;
  if (body.size() > static_cast<size_t>(std::numeric_limits<int>::max()) ||
      !req_event.ParseFromArray(body.data(), static_cast<int>(body.size()))) {
    ReplyResultEvent(reply, common::errors::service::kInvalidRpcMsg.ToResult());
    return;
  }

  if (req_event.event_type() == protocol::switch_types::kEventAllocateSwitchChannel) {
    auto parsed = protocol::ParseEventMessage<ps_rpc::AllocateSwitchChannelEvent>(req_event);
    if (!parsed) {
      ReplyResultEvent(reply, parsed.error());
      return;
    }
    const std::string sw_type = parsed->switch_type();
    if (sw_type != protocol::switch_types::kPicoConnect &&
        sw_type != protocol::switch_types::kPdc) {
      ReplyResultEvent(reply, common::errors::service::kInvalidSwitchType.ToResult());
      return;
    }
    const int32_t remote_ch = parsed->channel_id();
    if (remote_ch < static_cast<int32_t>(protocol::kMinDynamicChannel) ||
        remote_ch > static_cast<int32_t>(protocol::kMaxDynamicChannel)) {
      ReplyResultEvent(reply, common::errors::service::kInvalidChannelId.ToResult());
      return;
    }

    uint8_t local_ch = protocol::kInvalidChannelId;
    bool need_send_alloc = false;
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      client->remote_switch_channels[sw_type] = static_cast<uint8_t>(remote_ch);
      auto it = client->local_switch_channels.find(sw_type);
      if (it != client->local_switch_channels.end()) {
        local_ch = it->second;
      }
    }

    if (!protocol::IsDynamicChannelId(local_ch) && client->mux) {
      std::weak_ptr<SharedState> weak_state = state_;
      const uint64_t internal_id = client->internal_id;
      auto alloc = client->mux->AllocateChannel(
          [this, weak_state, internal_id, sw_type](uint8_t ch, std::vector<std::byte> payload) {
            auto st = weak_state.lock();
            if (!st) return;
            HandleLocalClientSwitchPayload(internal_id, sw_type, ch, std::move(payload));
          });
      if (!alloc) {
        ReplyResultEvent(reply, alloc.error());
        return;
      }
      const uint8_t allocated_ch = *alloc;
      bool release_allocated = false;
      bool aborted_stopping = false;
      {
        std::lock_guard<std::mutex> lock(state_->mutex);
        if (state_->stopping || !client->registered) {
          release_allocated = true;
          aborted_stopping = true;
        } else if (auto it = client->local_switch_channels.find(sw_type);
                   it != client->local_switch_channels.end()) {
          local_ch = it->second;
          release_allocated = true;
        } else {
          client->local_switch_channels[sw_type] = allocated_ch;
          local_ch = allocated_ch;
          need_send_alloc = true;
        }
      }
      if (release_allocated) {
        (void)client->mux->ReleaseChannel(allocated_ch);
      }
      if (aborted_stopping) {
        ReplyResultEvent(reply, common::errors::service::kServiceManagerError.ToResult());
        return;
      }
    }

    ReplyResultEvent(reply, common::Result::Ok());

    if (need_send_alloc && client->rpc) {
      ps_rpc::AllocateSwitchChannelEvent back_alloc;
      back_alloc.set_switch_type(sw_type);
      back_alloc.set_channel_id(static_cast<int32_t>(local_ch));
      if (auto ev = protocol::MakeEventMessage(back_alloc)) {
        client->rpc->SendRequest(
            protocol::streaming_server_cmd::kProcessServiceRequest, *ev,
            protocol::rpc_timeouts::kProcessServiceRequest,
            [](protocol::RpcError /*err*/, std::span<const std::byte> /*resp*/) {});
      }
    }
    return;
  }

  if (req_event.event_type() == protocol::switch_types::kEventReleaseSwitchChannel) {
    auto parsed = protocol::ParseEventMessage<ps_rpc::ReleaseSwitchChannelEvent>(req_event);
    if (!parsed) {
      ReplyResultEvent(reply, parsed.error());
      return;
    }
    uint8_t local_ch = protocol::kInvalidChannelId;
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      client->remote_switch_channels.erase(parsed->switch_type());
      auto it = client->local_switch_channels.find(parsed->switch_type());
      if (it != client->local_switch_channels.end()) {
        local_ch = it->second;
        client->local_switch_channels.erase(it);
      }
    }
    if (protocol::IsDynamicChannelId(local_ch) && client->mux) {
      (void)client->mux->ReleaseChannel(local_ch);
    }
    ReplyResultEvent(reply, common::Result::Ok());
    return;
  }

  ReplyResultEvent(reply, common::errors::service::kNotSupported.ToResult());
}

void StreamingServiceDaemon::HandleLocalCreateSession(
    const std::shared_ptr<LocalClientSession>& client, std::span<const std::byte> body,
    protocol::RpcReplyFn reply) {
  ps_rpc::CreateSessionReq req;
  ps_rpc::CreateSessionResp resp;
  if (body.size() > static_cast<size_t>(std::numeric_limits<int>::max()) ||
      !req.ParseFromArray(body.data(), static_cast<int>(body.size())) ||
      (!body.empty() && (!req.has_session_param() ||
                         !req.GetReflection()->GetUnknownFields(req).empty()))) {
    common::cvt::ToProto(common::errors::service::kInvalidRpcMsg.ToResult(), resp.mutable_result());
    ReplyProto(reply, resp);
    return;
  }

  common::SessionParam param = common::cvt::FromProto(req.session_param());
  if (param.session_id.empty()) {
    param.session_id = protocol::GenerateRandomId(kDefaultSessionIdLen);
  }
  common::Result status = common::Result::Ok();
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!client->registered) {
      status = common::errors::service::kInvalidClientId.ToResult();
    } else {
      client->managed_sessions[param.session_id] = param;
    }
  }
  if (status.ok()) {
    resp.set_session_id(param.session_id);
  }
  common::cvt::ToProto(status, resp.mutable_result());
  ReplyProto(reply, resp);
}

void StreamingServiceDaemon::HandleLocalUpdateSessionState(
    const std::shared_ptr<LocalClientSession>& client, std::span<const std::byte> body,
    protocol::RpcReplyFn reply) {
  ps_rpc::UpdateSessionStateReq req;
  ps_rpc::UpdateSessionStateResp resp;
  if (body.size() > static_cast<size_t>(std::numeric_limits<int>::max()) ||
      !req.ParseFromArray(body.data(), static_cast<int>(body.size()))) {
    common::cvt::ToProto(common::errors::service::kInvalidRpcMsg.ToResult(), resp.mutable_result());
    ReplyProto(reply, resp);
    return;
  }

  const common::SessionStateType st = common::cvt::FromProto(req.session_state());
  common::SessionParam param = common::cvt::FromProto(req.session_param());
  resp.set_session_id(param.session_id);

  common::Result status = common::Result::Ok();
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (!client->registered) {
      status = common::errors::service::kInvalidClientId.ToResult();
    } else {
      auto it = client->managed_sessions.find(param.session_id);
      if (it == client->managed_sessions.end()) {
        status = common::errors::service::kInvalidStreamingSession.ToResult();
      } else if (st == common::SessionStateType::kFinished ||
                 st == common::SessionStateType::kError) {
        client->managed_sessions.erase(it);
      } else {
        it->second = std::move(param);
      }
    }
  }
  common::cvt::ToProto(status, resp.mutable_result());
  ReplyProto(reply, resp);
}

void StreamingServiceDaemon::HandleLocalClientClosed(uint64_t internal_id, int32_t error_code,
                                                     std::string_view reason) {
  std::shared_ptr<LocalClientSession> removed;
  std::string cid;
  std::optional<protocol::ClientRole> role;
  bool was_registered = false;
  bool another_primary_exists = false;

  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    auto it = state_->clients.find(internal_id);
    if (it == state_->clients.end()) {
      return;
    }
    removed = std::move(it->second);
    state_->clients.erase(it);
    if (removed) {
      cid = removed->client_id;
      role = removed->role;
      was_registered = removed->registered;
      removed->registered = false;
    }
    for (const auto& [other_id, other] : state_->clients) {
      (void)other_id;
      if (other && other->registered && other->role == protocol::ClientRole::kPicoConnectExternal) {
        another_primary_exists = true;
        break;
      }
    }
    if (role == protocol::ClientRole::kPicoConnectExternal && !another_primary_exists) {
      state_->active_target_conn_id.clear();
      state_->cached_connect_config_json.clear();
    }
  }

  OPENPICO_LOG_INFO("Local IPC client {} closed (err={}, reason='{}')",
                    cid.empty() ? std::to_string(internal_id) : cid, error_code, reason);

  if (removed) {
    if (removed->rpc) {
      removed->rpc->Stop();
    }
    if (removed->mux) {
      removed->mux->SetControlReceiveCallback(nullptr);
      removed->mux->SetClosedCallback(nullptr);
      removed->mux->DetachSession();
    }
    if (removed->transport) {
      removed->transport->SetObserver({});
      removed->transport->Close();
    }
    removed->transport_observer.reset();
  }

  if (role == protocol::ClientRole::kPicoConnectExternal && !another_primary_exists) {
    StopDesktopStatsTimer();
    if (session_runtime_) {
      session_runtime_->Reset();
    }
    if (peer_manager_) {
      const auto st = peer_manager_->ConnectState();
      if (st != ps_rpc::pico_connect::kPICOConnectStateIdle &&
          st != ps_rpc::pico_connect::kPICOConnectStateUndef) {
        (void)peer_manager_->DisconnectActivePeerByLocalUser(
            common::errors::service::kDisconnectByPeer.ToResult());
      }
      peer_manager_->ResetConnectClient();
    }
  }
  if (was_registered && !cid.empty() && peer_manager_) {
    peer_manager_->PicoConnectSwitch()->UnregisterLocalClient(cid);
    peer_manager_->PdcSwitch()->UnregisterLocalClient(cid);
    peer_manager_->NotifyLocalClientDisconnected(cid);
  }
}

// -----------------------------------------------------------------------------
// HMD <-> Daemon <-> Local App PICOConnect Event Dispatch
// -----------------------------------------------------------------------------

void StreamingServiceDaemon::HandleHmdPicoConnectEvent(const std::string& connection_id,
                                                       const ps_rpc::EventMessage& event) {
  const std::string_view type = event.event_type();

  // 1. Pairing & lifecycle events delegated to PeerServiceManager.
  if (type == "ApplyConnectPermissionRequest") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::ApplyConnectPermissionRequest>(event);
    if (parsed.has_value()) {
      const auto resp = peer_manager_->HandleApplyConnectPermissionRequest(connection_id, *parsed);
      (void)peer_manager_->PicoConnectSwitch()->SendProtoToPeer(connection_id, resp);
    }
    return;
  }
  if (type == "ConnectToExternalDeviceRequest") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::ConnectToExternalDeviceRequest>(event);
    if (parsed.has_value()) {
      const common::Result res =
          peer_manager_->HandleConnectToExternalDeviceRequest(connection_id, *parsed);
      if (!res.ok()) {
        ps_rpc::pico_connect::ConnectToExternalDeviceResponse err_resp;
        common::cvt::ToProto(res, err_resp.mutable_result());
        err_resp.set_state_type(peer_manager_->ConnectState());
        (void)peer_manager_->PicoConnectSwitch()->SendProtoToPeer(connection_id, err_resp);
      }
    }
    return;
  }
  if (type == "CancelWifiConnectConfirmRequest") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::CancelWifiConnectConfirmRequest>(event);
    if (parsed.has_value()) {
      (void)peer_manager_->HandleCancelWifiConnectConfirmRequest(connection_id, *parsed);
    }
    return;
  }
  if (type == "DisconnectFromPeerDeviceRequest") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::DisconnectFromPeerDeviceRequest>(event);
    if (parsed.has_value()) {
      (void)peer_manager_->HandlePeerDisconnectRequest(connection_id, *parsed);
    }
    return;
  }

  // 2. Streaming session parameter response from HMD.
  if (type == "SetStreamingSessionParamResponse") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::SetStreamingSessionParamResponse>(event);
    if (parsed.has_value()) {
      const common::Result res = parsed->has_result() ? common::cvt::FromProto(parsed->result())
                                                      : common::Result::Ok();
      if (res.ok() && parsed->has_session_param() && session_runtime_ &&
          session_runtime_->IsActive()) {
        const common::SessionParam remote_param = common::cvt::FromProto(parsed->session_param());
        const auto apply_res = session_runtime_->ApplyRemoteSessionParam(remote_param);
        if (apply_res.ok()) {
          peer_manager_->SetConnectionStreaming(connection_id, true);
          StartDesktopStatsTimer();
          OPENPICO_LOG_INFO(
              "HMD SetStreamingSessionParamResponse applied (conn_id={}, video_streams={}, "
              "audio_streams={}, media_ready=true)",
              connection_id, remote_param.video_streams.size(), remote_param.audio_streams.size());
        } else {
          OPENPICO_LOG_WARN("ApplyRemoteSessionParam failed: {}", apply_res.ToString());
        }
      }
    }
    SendEventToPrimaryLocalClient(protocol::switch_types::kPicoConnect, event);
    return;
  }

  // 3. HMD requests stopping desktop streaming (upstream ProcessPeerStopDisplayStreamingRequest
  //    0x1000c35dc: stop stream(s) -> send updated/empty SetStreamingSessionParamRequest to HMD
  //    -> forward StopDisplayStreamingRequest to desktop app -> reply StopDisplayStreamingResponse).
  if (type == "StopDisplayStreamingRequest") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::StopDisplayStreamingRequest>(event);
    if (parsed.has_value()) {
      std::vector<std::string> display_ids(parsed->display_ids().begin(),
                                           parsed->display_ids().end());
      if (session_runtime_ && session_runtime_->ActiveConnectionId() == connection_id) {
        auto updated_param =
            session_runtime_->StopDisplayStreams(parsed->stop_all_flag(), display_ids);
        if (!session_runtime_->IsActive()) {
          StopDesktopStatsTimer();
          peer_manager_->SetConnectionStreaming(connection_id, false);
        }
        if (updated_param.has_value()) {
          std::string cached_cfg;
          {
            std::lock_guard<std::mutex> lock(state_->mutex);
            cached_cfg = state_->cached_connect_config_json;
          }
          const auto set_req = BuildDesktopSessionParamRequest(*updated_param, cached_cfg);
          (void)peer_manager_->PicoConnectSwitch()->SendProtoToPeer(connection_id, set_req);
        }
      } else {
        peer_manager_->SetConnectionStreaming(connection_id, false);
      }

      SendEventToPrimaryLocalClient(protocol::switch_types::kPicoConnect, event);

      ps_rpc::pico_connect::StopDisplayStreamingResponse resp;
      resp.set_request_id(parsed->request_id());
      common::cvt::ToProto(common::Result::Ok(), resp.mutable_result());
      (void)peer_manager_->PicoConnectSwitch()->SendProtoToPeer(connection_id, resp);
    } else {
      SendEventToPrimaryLocalClient(protocol::switch_types::kPicoConnect, event);
    }
    return;
  }

  if (type == "ChangeAudioPauseStateEvent") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::ChangeAudioPauseStateEvent>(event);
    if (parsed.has_value() && session_runtime_) {
      session_runtime_->HandleHmdScreenState(!parsed->pause_flag());
    }
    SendEventToPrimaryLocalClient(protocol::switch_types::kPicoConnect, event);
    return;
  }

  if (type == "StartDisplayStreamingRequest") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::StartDisplayStreamingRequest>(event);
    if (parsed.has_value()) {
      OPENPICO_LOG_INFO("HMD StartDisplayStreamingRequest (conn_id={}, req_id={}, params={})",
                        connection_id, parsed->request_id(),
                        FormatDisplayParamsForLog(parsed->streaming_params()));
    }
    SendEventToPrimaryLocalClient(protocol::switch_types::kPicoConnect, event);
    return;
  }

  if (type == "UpdateDesktopStreamingStatisticsEvent") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::UpdateDesktopStreamingStatisticsEvent>(
            event);
    if (parsed.has_value() && session_runtime_) {
      session_runtime_->RecordHmdDesktopStreamingStats(*parsed);
      if (session_runtime_->IsActive() && config_.desktop_stats_interval_ms > 0U) {
        // Active desktop session: let the single steady 1 Hz BuildDesktopStreamingStatsProto()
        // timer emit ONE authoritative, merged, flicker-free UpdateDesktopStreamingStatisticsEvent
        // instead of racing competing raw HMD and PC snapshots.
        return;
      }
      session_runtime_->EnrichHmdDesktopStreamingStats(&(*parsed));
      SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, *parsed);
      return;
    }
    SendEventToPrimaryLocalClient(protocol::switch_types::kPicoConnect, event);
    return;
  }

  if (type == "UpdateStreamingStatisticsEvent") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::UpdateStreamingStatisticsEvent>(event);
    if (parsed.has_value() && parsed->gpu_device_type().empty() && session_runtime_) {
      const std::string gpu = session_runtime_->ActiveEncoderDeviceName();
      if (!gpu.empty()) {
        parsed->set_gpu_device_type(gpu);
        SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, *parsed);
        return;
      }
    }
    SendEventToPrimaryLocalClient(protocol::switch_types::kPicoConnect, event);
    return;
  }

  // 3b. SteamVR driver & control RPC/events on "PICOConnect" Switch.
  if (HandleSteamVrControlEvent(connection_id, /*from_hmd=*/true, event)) {
    return;
  }

  // 3c. Incoming HMD VR tracking events (poses, hands, eyes, face, FOV, IPD, controller buttons).
  bool forward_vr_to_local = false;
  if (HandleHmdVrTrackingEvent(event, &forward_vr_to_local) && !forward_vr_to_local) {
    return;
  }

  if (IsHmdInputEventType(type)) {
    const bool has_primary = HasPrimaryLocalClient();
    const uint64_t n = input_switch_rx_count_.fetch_add(1U, std::memory_order_relaxed);
    if (n < 5U) {
      OPENPICO_LOG_INFO(
          "HMD input RX #{} (Switch): type={} bytes={} conn_id={} primary_attached={}", n + 1U,
          type, event.contents().size(), connection_id, has_primary);
    }
    if (!has_primary) {
      const uint64_t w = input_no_client_warn_count_.fetch_add(1U, std::memory_order_relaxed);
      if (w < 3U || (w % 100U) == 0U) {
        OPENPICO_LOG_WARN("Dropped HMD Switch input '{}' (count={}): no primary client attached",
                          type, w + 1U);
      }
    }
  }

  // 4. Forward all other HMD events (InputDeviceEvent, ClipboardUpdateEvent, MotionEvent,
  //    XRShellInputButtonEvent, etc.) to local app.
  SendEventToPrimaryLocalClient(protocol::switch_types::kPicoConnect, event);
}

void StreamingServiceDaemon::HandleLocalPicoConnectEvent(const std::string& /*client_id*/,
                                                         protocol::ClientRole /*role*/,
                                                         const ps_rpc::EventMessage& event) {
  const std::string_view type = event.event_type();

  if (type == "InitializePICOConnectInfoEvent") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::InitializePICOConnectInfoEvent>(event);
    if (parsed.has_value()) {
      (void)peer_manager_->InitializeConnectClient(parsed->app_info(),
                                                   parsed->config_json_string());
      {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->cached_connect_config_json = parsed->config_json_string();
      }
      if (session_runtime_ && !parsed->config_json_string().empty()) {
        (void)session_runtime_->ApplyAudioConfigJson(parsed->config_json_string());
      }
      if (!parsed->config_json_string().empty()) {
        ApplyVrConfigFromJson(parsed->config_json_string());
      }
    }
    return;
  }

  if (type == "ChangeConfigEvent") {
    auto parsed = protocol::ParseEventMessage<ps_rpc::pico_connect::ChangeConfigEvent>(event);
    if (parsed.has_value()) {
      std::string merged_json;
      {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->cached_connect_config_json =
            MergeConfigJsonString(state_->cached_connect_config_json, parsed->contents());
        merged_json = state_->cached_connect_config_json;
      }
      (void)peer_manager_->UpdateConnectConfig(merged_json);
      if (session_runtime_) {
        (void)session_runtime_->ApplyAudioConfigJson(parsed->contents());
        session_runtime_->UpdateLiveVideoConfig(merged_json);
      }
      ApplyVrConfigFromJson(parsed->contents());
      const std::string active_peer = peer_manager_->ActiveTargetConnectionId();
      if (!active_peer.empty()) {
        (void)peer_manager_->PicoConnectSwitch()->SendEventToPeer(active_peer, event);
      }
    }
    return;
  }

  if (type == "ConnectToExternalDeviceResponse") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::ConnectToExternalDeviceResponse>(event);
    if (parsed.has_value()) {
      const std::string target_id = peer_manager_->ActiveTargetConnectionId();
      if (!target_id.empty()) {
        const common::Result decision = parsed->has_result()
                                            ? common::cvt::FromProto(parsed->result())
                                            : common::Result::Ok();
        const auto resp = peer_manager_->RespondConnectToExternalDevice(target_id, decision,
                                                                        parsed->state_type());
        {
          std::lock_guard<std::mutex> lock(state_->mutex);
          if (resp.state_type() == ps_rpc::pico_connect::kPICOConnectStateConnected) {
            state_->active_target_conn_id = target_id;
          } else if (state_->active_target_conn_id == target_id) {
            state_->active_target_conn_id.clear();
          }
        }
        // Mirror updated device state to local PICOConnectExternal so on_peer_connected fires.
        ps_rpc::pico_connect::UpdateDeviceStateEvent state_ev;
        *state_ev.mutable_hmd_device_info() = resp.hmd_device_info();
        *state_ev.mutable_external_device_info() = resp.external_device_info();
        state_ev.set_connection_type(resp.connection_type());
        state_ev.set_state_type(resp.state_type());
        state_ev.set_config_json_string(resp.config_json_str());
        SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, state_ev);
      }
    }
    return;
  }

  if (type == "DisconnectFromPeerDeviceRequest") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::DisconnectFromPeerDeviceRequest>(event);
    if (parsed.has_value()) {
      {
        std::lock_guard<std::mutex> lock(state_->mutex);
        state_->active_target_conn_id.clear();
      }
      StopDesktopStatsTimer();
      if (session_runtime_) {
        session_runtime_->Reset();
      }
      const common::Result reason =
          parsed->has_reason() ? common::cvt::FromProto(parsed->reason())
                               : common::errors::service::kDisconnectByPeer.ToResult();
      (void)peer_manager_->DisconnectActivePeerByLocalUser(reason);

      ps_rpc::pico_connect::UpdateDeviceStateEvent state_ev;
      *state_ev.mutable_hmd_device_info() = parsed->hmd_device_info();
      *state_ev.mutable_external_device_info() = parsed->external_device_info();
      state_ev.set_connection_type(parsed->connection_type());
      state_ev.set_state_type(ps_rpc::pico_connect::kPICOConnectStateIdle);
      SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, state_ev);
    }
    return;
  }

  // Upstream ProcessClientStartDisplayStreamingResponse (0x1000943c4):
  // Start session FIRST, send SetStreamingSessionParamRequest FIRST, then send
  // StartDisplayStreamingResponse SECOND; on failure reset session, return
  // kInvalidStreamingContentParam to HMD, and send StopDisplayStreamingRequest(stop_all=true)
  // back to the desktop app so capture stops cleanly.
  if (type == "StartDisplayStreamingResponse") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::StartDisplayStreamingResponse>(event);
    if (!parsed.has_value()) {
      return;
    }

    std::string active_peer = peer_manager_->ActiveTargetConnectionId();
    if (active_peer.empty()) {
      active_peer = peer_manager_->PicoConnectSwitch()->ActivePeerId();
    }
    const common::Result res = parsed->has_result() ? common::cvt::FromProto(parsed->result())
                                                    : common::Result::Ok();
    OPENPICO_LOG_INFO("App StartDisplayStreamingResponse (req_id={}, result={}, params={})",
                      parsed->request_id(), res.ToString(),
                      FormatDisplayParamsForLog(parsed->streaming_params()));
    if (!res.ok()) {
      if (!active_peer.empty()) {
        (void)peer_manager_->PicoConnectSwitch()->SendEventToPeer(active_peer, event);
      }
      return;
    }

    std::string cached_cfg;
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      cached_cfg = state_->cached_connect_config_json;
      state_->pending_start_request_id = parsed->request_id();
    }
    if (session_runtime_ && !cached_cfg.empty()) {
      (void)session_runtime_->ApplyAudioConfigJson(cached_cfg);
    }

    auto displays = BuildDisplayRequests(parsed->streaming_params(), cached_cfg,
                                         /*allow_default_if_empty=*/false);
    auto conn = active_peer.empty() ? nullptr : peer_manager_->FindConnection(active_peer);

    std::expected<common::SessionParam, common::Result> local_param =
        std::unexpected(common::errors::service::kInvalidStreamingContentParam.ToResult());
    if (!displays.empty() && conn && session_runtime_) {
      SessionStartOptions start_opts{};
      start_opts.description = "desktop";
      start_opts.displays = std::move(displays);
      start_opts.config_json = cached_cfg;
      frame_ipc_rx_count_.store(0U, std::memory_order_relaxed);
      frame_ipc_not_ready_count_.store(0U, std::memory_order_relaxed);
      frame_ipc_err_count_.store(0U, std::memory_order_relaxed);
      local_param = session_runtime_->StartSession(conn, start_opts);
    }

    if (!local_param.has_value()) {
      OPENPICO_LOG_ERROR("StartSession for StartDisplayStreamingResponse failed: {}",
                         local_param.error().ToString());
      StopDesktopStatsTimer();
      if (session_runtime_) {
        session_runtime_->Reset();
      }
      ps_rpc::pico_connect::StartDisplayStreamingResponse err_resp = *parsed;
      common::cvt::ToProto(common::errors::service::kInvalidStreamingContentParam.ToResult(),
                           err_resp.mutable_result());
      if (!active_peer.empty()) {
        (void)peer_manager_->PicoConnectSwitch()->SendProtoToPeer(active_peer, err_resp);
      }
      SendStopAllToPrimaryLocalClient();
      return;
    }

    const auto set_req = BuildDesktopSessionParamRequest(*local_param, cached_cfg);
    const auto set_send_res =
        peer_manager_->PicoConnectSwitch()->SendProtoToPeer(active_peer, set_req);
    if (!set_send_res.ok()) {
      OPENPICO_LOG_ERROR("Failed to send SetStreamingSessionParamRequest to HMD: {}",
                         set_send_res.ToString());
      StopDesktopStatsTimer();
      session_runtime_->Reset();
      SendStopAllToPrimaryLocalClient();
      return;
    }

    const auto resp_send_res =
        peer_manager_->PicoConnectSwitch()->SendEventToPeer(active_peer, event);
    if (!resp_send_res.ok()) {
      OPENPICO_LOG_ERROR("Failed to send StartDisplayStreamingResponse to HMD: {}",
                         resp_send_res.ToString());
      StopDesktopStatsTimer();
      session_runtime_->Reset();
      SendStopAllToPrimaryLocalClient();
    }
    return;
  }

  // App/CLI-initiated StartDisplayStreamingRequest: start session & send
  // SetStreamingSessionParamRequest before forwarding the request to HMD.
  if (type == "StartDisplayStreamingRequest") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::StartDisplayStreamingRequest>(event);
    if (!parsed.has_value()) {
      return;
    }
    std::string active_peer = peer_manager_->ActiveTargetConnectionId();
    if (active_peer.empty()) {
      active_peer = peer_manager_->PicoConnectSwitch()->ActivePeerId();
    }
    auto conn = active_peer.empty() ? nullptr : peer_manager_->FindConnection(active_peer);

    std::string cached_cfg;
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      cached_cfg = state_->cached_connect_config_json;
      state_->pending_start_request_id = parsed->request_id();
    }
    if (conn && session_runtime_) {
      if (!cached_cfg.empty()) {
        (void)session_runtime_->ApplyAudioConfigJson(cached_cfg);
      }
      SessionStartOptions start_opts{};
      start_opts.description = "desktop";
      start_opts.displays = BuildDisplayRequests(parsed->streaming_params(), cached_cfg,
                                                 /*allow_default_if_empty=*/true);
      start_opts.config_json = cached_cfg;
      auto local_param = session_runtime_->StartSession(conn, start_opts);
      if (local_param.has_value()) {
        const auto set_req = BuildDesktopSessionParamRequest(*local_param, cached_cfg);
        (void)peer_manager_->PicoConnectSwitch()->SendProtoToPeer(active_peer, set_req);
      } else {
        OPENPICO_LOG_ERROR("StartSession failed: {}", local_param.error().ToString());
      }
    }
    if (!active_peer.empty()) {
      (void)peer_manager_->PicoConnectSwitch()->SendEventToPeer(active_peer, event);
    }
    return;
  }

  // Upstream ProcessClientChangeDisplayStreamingParamResponse (0x100096e38):
  // Reconfigure active desktop streams, send updated SetStreamingSessionParamRequest FIRST,
  // then forward ChangeDisplayStreamingParamResponse SECOND; on failure reset & stop both ends.
  if (type == "ChangeDisplayStreamingParamResponse") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::ChangeDisplayStreamingParamResponse>(
            event);
    if (!parsed.has_value()) {
      return;
    }
    std::string active_peer = peer_manager_->ActiveTargetConnectionId();
    if (active_peer.empty()) {
      active_peer = peer_manager_->PicoConnectSwitch()->ActivePeerId();
    }
    const common::Result res = parsed->has_result() ? common::cvt::FromProto(parsed->result())
                                                    : common::Result::Ok();
    OPENPICO_LOG_INFO("App ChangeDisplayStreamingParamResponse (req_id={}, result={}, params={})",
                      parsed->request_id(), res.ToString(),
                      FormatDisplayParamsForLog(parsed->streaming_params()));
    if (!res.ok()) {
      if (!active_peer.empty()) {
        (void)peer_manager_->PicoConnectSwitch()->SendEventToPeer(active_peer, event);
      }
      return;
    }

    std::string cached_cfg;
    {
      std::lock_guard<std::mutex> lock(state_->mutex);
      cached_cfg = state_->cached_connect_config_json;
    }
    auto displays = BuildDisplayRequests(parsed->streaming_params(), cached_cfg,
                                         /*allow_default_if_empty=*/false);
    auto conn = active_peer.empty() ? nullptr : peer_manager_->FindConnection(active_peer);

    std::expected<common::SessionParam, common::Result> local_param =
        std::unexpected(common::errors::service::kInvalidStreamingContentParam.ToResult());
    if (!displays.empty() && conn && session_runtime_) {
      frame_ipc_rx_count_.store(0U, std::memory_order_relaxed);
      frame_ipc_not_ready_count_.store(0U, std::memory_order_relaxed);
      frame_ipc_err_count_.store(0U, std::memory_order_relaxed);
      if (session_runtime_->IsActive() && session_runtime_->ActiveConnectionId() == active_peer) {
        local_param = session_runtime_->ReconfigureVideoStreams(displays, cached_cfg);
      } else {
        SessionStartOptions start_opts{};
        start_opts.description = "desktop";
        start_opts.displays = std::move(displays);
        start_opts.config_json = cached_cfg;
        local_param = session_runtime_->StartSession(conn, start_opts);
      }
    }

    if (!local_param.has_value()) {
      OPENPICO_LOG_ERROR("Reconfigure session for ChangeDisplayStreamingParamResponse failed: {}",
                         local_param.error().ToString());
      StopDesktopStatsTimer();
      if (session_runtime_) {
        session_runtime_->Reset();
      }
      ps_rpc::pico_connect::ChangeDisplayStreamingParamResponse err_resp = *parsed;
      common::cvt::ToProto(common::errors::service::kInvalidStreamingContentParam.ToResult(),
                           err_resp.mutable_result());
      if (!active_peer.empty()) {
        (void)peer_manager_->PicoConnectSwitch()->SendProtoToPeer(active_peer, err_resp);
      }
      ps_rpc::pico_connect::StopDisplayStreamingRequest stop_req;
      stop_req.set_request_id(protocol::GenerateRandomId(kDefaultSessionIdLen));
      stop_req.set_stop_all_flag(true);
      SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, stop_req);
      if (!active_peer.empty()) {
        (void)peer_manager_->PicoConnectSwitch()->SendProtoToPeer(active_peer, stop_req);
      }
      return;
    }

    const auto set_req = BuildDesktopSessionParamRequest(*local_param, cached_cfg);
    const auto set_send_res =
        peer_manager_->PicoConnectSwitch()->SendProtoToPeer(active_peer, set_req);
    if (!set_send_res.ok()) {
      OPENPICO_LOG_ERROR("Failed to send reconfigured SetStreamingSessionParamRequest: {}",
                         set_send_res.ToString());
      StopDesktopStatsTimer();
      session_runtime_->Reset();
      SendStopAllToPrimaryLocalClient();
      return;
    }

    const auto resp_send_res =
        peer_manager_->PicoConnectSwitch()->SendEventToPeer(active_peer, event);
    if (!resp_send_res.ok()) {
      OPENPICO_LOG_ERROR("Failed to send ChangeDisplayStreamingParamResponse to HMD: {}",
                         resp_send_res.ToString());
      StopDesktopStatsTimer();
      session_runtime_->Reset();
      SendStopAllToPrimaryLocalClient();
    }
    return;
  }

  if (type == "StopDisplayStreamingRequest") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::StopDisplayStreamingRequest>(event);
    std::string active_peer = peer_manager_->ActiveTargetConnectionId();
    if (active_peer.empty()) {
      active_peer = peer_manager_->PicoConnectSwitch()->ActivePeerId();
    }
    const bool stop_all = parsed.has_value() ? parsed->stop_all_flag() : true;
    std::vector<std::string> display_ids;
    if (parsed.has_value()) {
      display_ids.assign(parsed->display_ids().begin(), parsed->display_ids().end());
    }

    std::optional<common::SessionParam> updated_param;
    if (session_runtime_) {
      updated_param = session_runtime_->StopDisplayStreams(stop_all, display_ids);
    }
    if (!active_peer.empty()) {
      if (!session_runtime_ || !session_runtime_->IsActive()) {
        StopDesktopStatsTimer();
        peer_manager_->SetConnectionStreaming(active_peer, false);
      }
      if (updated_param.has_value()) {
        std::string cached_cfg;
        {
          std::lock_guard<std::mutex> lock(state_->mutex);
          cached_cfg = state_->cached_connect_config_json;
        }
        const auto set_req = BuildDesktopSessionParamRequest(*updated_param, cached_cfg);
        (void)peer_manager_->PicoConnectSwitch()->SendProtoToPeer(active_peer, set_req);
      }
      (void)peer_manager_->PicoConnectSwitch()->SendEventToPeer(active_peer, event);
    }
    if (parsed.has_value()) {
      ps_rpc::pico_connect::StopDisplayStreamingResponse resp;
      resp.set_request_id(parsed->request_id());
      common::cvt::ToProto(common::Result::Ok(), resp.mutable_result());
      SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, resp);
    }
    return;
  }

  if (type == "RemoteConfigUserIdUpdateRequest") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::RemoteConfigUserIdUpdateRequest>(event);
    if (parsed.has_value() && remote_config_manager_) {
      remote_config_manager_->UpdateUserId(parsed->user_id());
    }
    return;
  }
  if (type == "RemoteConfigDeviceIdUpdateRequest") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::RemoteConfigDeviceIdUpdateRequest>(event);
    if (parsed.has_value() && remote_config_manager_) {
      remote_config_manager_->UpdateHmdDeviceId(parsed->device_id());
    }
    return;
  }
  if (type == "RemoteConfigPublishVersionUpdateRequest") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::RemoteConfigPublishVersionUpdateRequest>(
            event);
    if (parsed.has_value() && remote_config_manager_) {
      remote_config_manager_->UpdatePublishVersion(parsed->publish_version());
    }
    return;
  }
  if (type == "RemoteConfigUpdateRequest") {
    if (remote_config_manager_) {
      (void)remote_config_manager_->FetchRemoteConfig(false, base::TimestampMs());
    }
    return;
  }

  if (type == "SubmitVideoFramesEvent") {
    // Local-only video frame ingress (never forwarded verbatim over the HMD Switch channel).
    return;
  }

  if (type == "ControllerVibrationEvent" && session_runtime_ && session_runtime_->IsActive()) {
    (void)session_runtime_->SendEventStreamNotify(event);
    return;
  }

  if (type == protocol::switch_types::kEventDynamicCommand &&
      HandleLocalDynamicCommandAction(event)) {
    return;
  }

  if (HandleSteamVrControlEvent("", /*from_hmd=*/false, event)) {
    return;
  }

  // Upstream SendUnConnectJsonCommandEvent broadcasts to ALL prepared peers, even while idle.
  if (type == "UnConnectJsonCommandEvent" && peer_manager_) {
    const auto prepared = peer_manager_->PicoConnectSwitch()->PreparedPeers();
    for (const auto& peer : prepared) {
      if (!peer.peer_id.empty()) {
        (void)peer_manager_->PicoConnectSwitch()->SendEventToPeer(peer.peer_id, event);
      }
    }
    return;
  }

  // Forward all other events (InputDeviceEvent, ClipboardUpdateEvent, MouseCursorStyleEvent,
  // PCHRequestEvent, PCHActiveEvent, etc.) to active HMD peer.
  std::string target_peer = peer_manager_->ActiveTargetConnectionId();
  if (target_peer.empty()) {
    target_peer = peer_manager_->PicoConnectSwitch()->ActivePeerId();
  }
  if (!target_peer.empty()) {
    (void)peer_manager_->PicoConnectSwitch()->SendEventToPeer(target_peer, event);
  }
}

void StreamingServiceDaemon::HandleEventStreamNotifyFromHmd(const ps_rpc::EventMessage& event) {
  std::string cmd_name;
  nlohmann::json dyn_json;
  if (TryExtractDynamicCommand(event, &cmd_name, &dyn_json)) {
    if (cmd_name == protocol::dynamic_commands::kStreamingQosSample && session_runtime_) {
      session_runtime_->ProcessStreamingQosSample(
          dyn_json.dump(-1, ' ', false, nlohmann::json::error_handler_t::replace));
      return;
    }
    if (cmd_name == protocol::dynamic_commands::kHmdScreenState && session_runtime_) {
      bool screen_on = false;
      if (auto it = dyn_json.find("screen_on"); it != dyn_json.end() && it->is_boolean()) {
        screen_on = it->get<bool>();
      }
      session_runtime_->HandleHmdScreenState(screen_on);
      return;
    }
  }
  const std::string_view type = event.event_type();
  bool forward_vr_to_local = false;
  if (HandleHmdVrTrackingEvent(event, &forward_vr_to_local) && !forward_vr_to_local) {
    return;
  }
  if (IsHmdInputEventType(type)) {
    const bool has_primary = HasPrimaryLocalClient();
    const uint64_t n = input_eventstream_rx_count_.fetch_add(1U, std::memory_order_relaxed);
    if (n < 5U) {
      OPENPICO_LOG_INFO(
          "HMD input RX #{} (EventStream): type={} bytes={} primary_attached={}", n + 1U, type,
          event.contents().size(), has_primary);
    }
    if (!has_primary) {
      const uint64_t w = input_no_client_warn_count_.fetch_add(1U, std::memory_order_relaxed);
      if (w < 3U || (w % 100U) == 0U) {
        OPENPICO_LOG_WARN(
            "Dropped HMD EventStream input '{}' (count={}): no primary client attached", type,
            w + 1U);
      }
    }
  }
  SendEventToPrimaryLocalClient(protocol::switch_types::kPicoConnect, event);
}

ps_rpc::pico_connect::SetStreamingSessionParamRequest
StreamingServiceDaemon::BuildDesktopSessionParamRequest(
    const common::SessionParam& local_param, std::string_view cached_config_json) const {
  ps_rpc::pico_connect::SetStreamingSessionParamRequest set_req;
  set_req.set_request_id(protocol::GenerateRandomId(kDefaultSessionIdLen));
  set_req.set_content_type(ps_rpc::pico_connect::kStreamingContentDesktop);
  common::cvt::ToProto(local_param, set_req.mutable_session_param());
  set_req.set_config_json(ExtractSubObjectJson(cached_config_json, "desktop", "{}"));
  const std::string audio_cfg = ExtractSubObjectJson(cached_config_json, "audio", "");
  if (!audio_cfg.empty()) {
    set_req.set_audio_config(audio_cfg);
  }
  return set_req;
}

void StreamingServiceDaemon::HandleIncomingDesktopFrame(
    const common::ReceivedDesktopFrame& frame) {
  if (!session_runtime_ || !session_runtime_->IsMediaReady()) {
    const uint64_t nr = frame_ipc_not_ready_count_.fetch_add(1U, std::memory_order_relaxed);
    if (nr == 0U || (nr % 120U) == 0U) {
      OPENPICO_LOG_INFO(
          "DesktopFrameIpc RX ignored before media_ready (count={}, display={}, {}x{}, frame={})",
          nr + 1U, frame.display_id, frame.width, frame.height, frame.frame_index);
    }
    return;
  }
  if (frame.width == 0U || frame.height == 0U) {
    return;
  }

  media::video::RawVideoSurface surface{};
  const char* storage_name = "BGRA";
  if (!frame.bgra_view.empty()) {
    uint64_t bpp = 4ULL;
    surface.storage = ResolveSurfaceStorageFromFourcc(frame.fourcc, &bpp, &storage_name);
    uint32_t effective_stride = frame.stride;
    if (effective_stride == 0U) {
      const uint64_t def_stride = static_cast<uint64_t>(frame.width) * bpp;
      if (def_stride > std::numeric_limits<uint32_t>::max()) {
        return;
      }
      effective_stride = static_cast<uint32_t>(def_stride);
    }
    uint64_t required_bytes = 0U;
    if (!common::ComputeDesktopFrameLayout(frame.width, frame.height, effective_stride,
                                           frame.fourcc, nullptr, &required_bytes) ||
        frame.bgra_view.size() < required_bytes) {
      const uint64_t err_n = frame_ipc_err_count_.fetch_add(1U, std::memory_order_relaxed);
      if (err_n < 3U || (err_n % 60U) == 0U) {
        OPENPICO_LOG_WARN(
            "DesktopFrameIpc rejected invalid CPU frame bounds #{}: {}x{} stride={} fourcc=0x{:x} "
            "bytes={} required={}",
            err_n + 1U, frame.width, frame.height, effective_stride, frame.fourcc,
            frame.bgra_view.size(), required_bytes);
      }
      return;
    }
    surface.plane_data[0] = frame.bgra_view.data();
    surface.stride[0] = effective_stride;
    if (surface.storage == media::video::RawVideoSurface::Storage::kCpuP010) {
      const size_t y_bytes = static_cast<size_t>(effective_stride) * frame.height;
      surface.plane_data[1] = frame.bgra_view.data() + y_bytes;
      surface.stride[1] = effective_stride;
    }
  } else if (frame.IsDmaBuf()) {
    uint64_t required_bytes = 0U;
    if (!common::ComputeDesktopFrameLayout(frame.width, frame.height, frame.stride, frame.fourcc,
                                           nullptr, &required_bytes) ||
        frame.size_bytes < required_bytes || frame.size_bytes > common::kMaxShmPoolBytes) {
      const uint64_t err_n = frame_ipc_err_count_.fetch_add(1U, std::memory_order_relaxed);
      if (err_n < 3U || (err_n % 60U) == 0U) {
        OPENPICO_LOG_WARN(
            "DesktopFrameIpc rejected invalid DMA-BUF frame bounds #{}: {}x{} stride={} "
            "fourcc=0x{:x} bytes={} required={}",
            err_n + 1U, frame.width, frame.height, frame.stride, frame.fourcc, frame.size_bytes,
            required_bytes);
      }
      return;
    }
    storage_name = "DMABUF";
    surface.storage = media::video::RawVideoSurface::Storage::kDmaBufFd;
    surface.dma_buf_fd = frame.dmabuf_fd;  // Borrowed FD valid during SubmitVideoFrame
    surface.stride[0] = frame.stride;
  } else {
    return;
  }

  const uint64_t rx_n = frame_ipc_rx_count_.fetch_add(1U, std::memory_order_relaxed);
  if (rx_n < 3U) {
    OPENPICO_LOG_INFO(
        "DesktopFrameIpc RX #{}: display={} {}x{} stride={} frame={} storage={} bytes={}",
        rx_n + 1U, frame.display_id, frame.width, frame.height, surface.stride[0],
        frame.frame_index, storage_name,
        !frame.bgra_view.empty() ? frame.bgra_view.size() : frame.size_bytes);
  }

  surface.drm_fourcc = frame.fourcc;
  surface.drm_modifier = frame.drm_modifier;
  surface.width = frame.width;
  surface.height = frame.height;

  const int64_t ts_ns = SafeUintMsToNs(frame.timestamp_ms);
  surface.timestamp_ns = ts_ns;
  surface.frame_index = static_cast<uint32_t>(frame.frame_index);

  // Reuse thread-local extension objects & display ID buffer to avoid per-frame heap allocations.
  struct DesktopHotScratch {
    common::VideoFrameExtensionList extensions;
    common::VideoFrameExtensionDisplayInfo* disp_ext = nullptr;
    common::VideoFrameExtensionTimeStatics* time_ext = nullptr;

    DesktopHotScratch() {
      auto d = std::make_unique<common::VideoFrameExtensionDisplayInfo>();
      d->display_id.reserve(24U);
      disp_ext = d.get();
      extensions.Set(std::move(d));
      auto t = std::make_unique<common::VideoFrameExtensionTimeStatics>();
      time_ext = t.get();
      extensions.Set(std::move(t));
    }
  };
  thread_local DesktopHotScratch scratch;

  char id_buf[24];
  const auto id_res = std::to_chars(id_buf, id_buf + sizeof(id_buf), frame.display_id);
  const std::string_view display_id_view(
      id_buf, (id_res.ec == std::errc{}) ? static_cast<size_t>(id_res.ptr - id_buf) : 0U);
  scratch.disp_ext->display_id.assign(display_id_view.data(), display_id_view.size());
  scratch.time_ext->capture_start_timestamp_ns = ts_ns;
  scratch.time_ext->pose_generated_timestamp_ns = ts_ns;

  const auto res =
      session_runtime_->SubmitVideoFrame(display_id_view, surface, scratch.extensions);
  if (!res.ok()) {
    const uint64_t err_n = frame_ipc_err_count_.fetch_add(1U, std::memory_order_relaxed);
    if (err_n < 3U || (err_n % 60U) == 0U) {
      OPENPICO_LOG_WARN(
          "DesktopFrameIpc SubmitVideoFrame error #{}: display={} {}x{} frame={} err={}",
          err_n + 1U, display_id_view, frame.width, frame.height, frame.frame_index,
          res.ToString());
    }
  }
}

// -----------------------------------------------------------------------------
// PeerServiceManager Observer Callbacks
// -----------------------------------------------------------------------------

void StreamingServiceDaemon::HandlePeerConnected(
    const std::shared_ptr<protocol::PeerServiceConnection>& conn) {
  if (!conn) {
    return;
  }
  OPENPICO_LOG_INFO("Peer connected: conn_id={} service_id={} type={}", conn->ConnectionId(),
                    conn->RemoteServiceInfo().service_id,
                    static_cast<int>(conn->ConnectionType()));
  EmitExternalDeviceListItem(conn, ps_rpc::pico_connect::kListOperationAdd);
}

void StreamingServiceDaemon::HandlePeerDisconnected(
    const std::shared_ptr<protocol::PeerServiceConnection>& conn, const common::Result& reason) {
  if (!conn) {
    return;
  }
  const std::string conn_id = conn->ConnectionId();
  OPENPICO_LOG_INFO("Peer disconnected: conn_id={} reason={}", conn_id, reason.ToString());
  EmitExternalDeviceListItem(conn, ps_rpc::pico_connect::kListOperationRemove);

  const bool was_streaming_peer =
      session_runtime_ && session_runtime_->ActiveConnectionId() == conn_id;
  bool was_target_peer = false;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->active_target_conn_id == conn_id) {
      was_target_peer = true;
      state_->active_target_conn_id.clear();
    }
  }
  if (was_streaming_peer) {
    StopDesktopStatsTimer();
    session_runtime_->Reset();
  }
  if (was_target_peer || was_streaming_peer) {
    ps_rpc::pico_connect::SteamVRState next_vr_state = ps_rpc::pico_connect::kSteamVRStateUndef;
    bool emit_vr_reset = false;
    {
      std::lock_guard<std::mutex> vlock(vr_state_->mutex);
      if (vr_state_->steamvr_state == ps_rpc::pico_connect::kSteamVRStateStreaming) {
        const bool ipc_connected =
            vr_state_->steamvr_ipc && vr_state_->steamvr_ipc->ConnectedClientCount() > 0U;
        next_vr_state = ipc_connected
                            ? ps_rpc::pico_connect::kSteamVRStateConnected
                            : (vr_state_->steamvr_installed
                                   ? ps_rpc::pico_connect::kSteamVRStateInstalled
                                   : ps_rpc::pico_connect::kSteamVRStateUndef);
        vr_state_->steamvr_state = next_vr_state;
        vr_state_->hand_gesture_engine.Reset();
        vr_state_->eye_tracking_processor.Reset();
        emit_vr_reset = true;
      }
    }
    if (emit_vr_reset) {
      EmitSteamVrStateEvent(next_vr_state);
    }
  }
  if (!was_target_peer && !was_streaming_peer) {
    return;
  }

  ps_rpc::pico_connect::DisconnectFromPeerDeviceRequest notify;
  common::cvt::ToProto(conn->RemoteDeviceInfo(), notify.mutable_hmd_device_info());
  common::cvt::ToProto(config_.peer_config.local_device_info,
                       notify.mutable_external_device_info());
  notify.set_connection_type(common::cvt::ToProto(conn->ConnectionType()));
  common::cvt::ToProto(reason, notify.mutable_reason());
  SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, notify);
}

void StreamingServiceDaemon::HandleWirelessConfirmRequested(
    const std::string& connection_id,
    const ps_rpc::pico_connect::ConnectToExternalDeviceRequest& req) {
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    state_->active_target_conn_id = connection_id;
  }
  SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, req);
}

void StreamingServiceDaemon::HandleWirelessConfirmCancelled(
    const std::string& connection_id,
    const ps_rpc::pico_connect::CancelWifiConnectConfirmRequest& req) {
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->active_target_conn_id == connection_id) {
      state_->active_target_conn_id.clear();
    }
  }
  SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, req);
}

void StreamingServiceDaemon::HandlePeerDisconnectRequested(
    const std::string& connection_id,
    const ps_rpc::pico_connect::DisconnectFromPeerDeviceRequest& req) {
  const bool was_streaming_peer =
      session_runtime_ && session_runtime_->ActiveConnectionId() == connection_id;
  bool was_target_peer = false;
  {
    std::lock_guard<std::mutex> lock(state_->mutex);
    if (state_->active_target_conn_id == connection_id) {
      was_target_peer = true;
      state_->active_target_conn_id.clear();
    }
  }
  if (was_streaming_peer) {
    StopDesktopStatsTimer();
    session_runtime_->Reset();
  }
  if (was_target_peer || was_streaming_peer) {
    SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, req);
  }
}

void StreamingServiceDaemon::HandleServiceDiscoveryTrack(
    const protocol::ServiceDiscoveryTrackEvent& track) {
  ps_rpc::pico_connect::ServiceDiscoveryTrack proto;
  proto.set_method(track.method);
  proto.set_local_service_id(track.local_service_id);
  proto.set_remote_service_id(track.remote_service_id);
  proto.set_remote_ip(track.remote_ip);
  SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, proto);
}

void StreamingServiceDaemon::HandleUsbFaultJson(const std::string& json_payload) {
  ps_rpc::pico_connect::UsbFaultEvent ev;
  ev.set_payload(json_payload);
  SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, ev);
}

// -----------------------------------------------------------------------------
// VR / SteamVR / Tracking / VRCFT OSC / DP-VR Runtime Integration (Wave 2A)
// -----------------------------------------------------------------------------

common::Result StreamingServiceDaemon::EnsureSteamVrIpcStarted() {
  if (!config_.vr_config.enable_steamvr_ipc || config_.vr_config.steamvr_socket_path.empty()) {
    return common::Result::Ok();
  }
  std::shared_ptr<vr::SteamVrIpcServer> ipc;
  {
    std::lock_guard<std::mutex> vlock(vr_state_->mutex);
    if (vr_state_->stopping) {
      return common::errors::service::kInitDriverClientFailed.ToResult();
    }
    if (vr_state_->steamvr_ipc && vr_state_->steamvr_ipc->IsRunning()) {
      return common::Result::Ok();
    }
    ipc = std::make_shared<vr::SteamVrIpcServer>(config_.vr_config.steamvr_socket_path);
  }
  WireSteamVrIpcCallbacks(ipc);
  const auto start_res = ipc->Start();
  if (!start_res.ok()) {
    ipc->SetClientHelloCallback(nullptr);
    ipc->SetHapticCallback(nullptr);
    ipc->SetEyeFrameCallback(nullptr);
    return start_res;
  }
  std::shared_ptr<vr::SteamVrIpcServer> redundant_ipc;
  bool was_stopping = false;
  std::string resolved_path;
  {
    std::lock_guard<std::mutex> vlock(vr_state_->mutex);
    if (vr_state_->stopping) {
      was_stopping = true;
      redundant_ipc = std::move(ipc);
    } else if (vr_state_->steamvr_ipc && vr_state_->steamvr_ipc->IsRunning()) {
      // Another caller raced and started first; stop our loser outside vr_state_->mutex to
      // guarantee zero AB-BA deadlock with SteamVrIpcServer::WorkerLoop callbacks.
      redundant_ipc = std::move(ipc);
    } else {
      resolved_path = ipc->SocketPath();
      vr_state_->resolved_steamvr_socket_path = resolved_path;
      vr_state_->steamvr_ipc = std::move(ipc);
    }
  }
  if (redundant_ipc) {
    redundant_ipc->SetClientHelloCallback(nullptr);
    redundant_ipc->SetHapticCallback(nullptr);
    redundant_ipc->SetEyeFrameCallback(nullptr);
    redundant_ipc->Stop();
    return was_stopping ? common::errors::service::kInitDriverClientFailed.ToResult()
                        : common::Result::Ok();
  }
  OPENPICO_LOG_INFO("SteamVrIpcServer listening on '{}'", resolved_path);
  return common::Result::Ok();
}

void StreamingServiceDaemon::WireSteamVrIpcCallbacks(
    const std::shared_ptr<vr::SteamVrIpcServer>& ipc) {
  if (!ipc) {
    return;
  }
  std::weak_ptr<SharedState> weak_state = state_;
  ipc->SetClientHelloCallback([this, weak_state](const vr::SteamVrClientHello& hello) {
    auto st = weak_state.lock();
    if (!st) return;
    {
      std::lock_guard<std::mutex> lock(st->mutex);
      if (st->stopping) return;
    }
    HandleSteamVrClientHello(hello);
  });
  ipc->SetHapticCallback([this, weak_state](const vr::SteamVrHapticEvent& haptic) {
    auto st = weak_state.lock();
    if (!st) return;
    {
      std::lock_guard<std::mutex> lock(st->mutex);
      if (st->stopping) return;
    }
    HandleSteamVrHaptic(haptic);
  });
  ipc->SetEyeFrameCallback([this, weak_state](vr::ReceivedSteamVrEyeFrame&& frame) {
    auto st = weak_state.lock();
    if (!st) return;
    {
      std::lock_guard<std::mutex> lock(st->mutex);
      if (st->stopping) return;
    }
    HandleSteamVrEyeFrame(std::move(frame));
  });
}

void StreamingServiceDaemon::EmitSteamVrStateEvent(ps_rpc::pico_connect::SteamVRState state,
                                                   std::string_view peer_conn_id) {
  ps_rpc::pico_connect::UpdateSteamVRStateEvent ev;
  ev.set_steamvr_state(state);
  SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, ev);
  if (peer_manager_) {
    std::string target_peer(peer_conn_id);
    if (target_peer.empty()) {
      target_peer = peer_manager_->ActiveTargetConnectionId();
    }
    if (target_peer.empty()) {
      target_peer = peer_manager_->PicoConnectSwitch()->ActivePeerId();
    }
    if (!target_peer.empty()) {
      (void)peer_manager_->PicoConnectSwitch()->SendProtoToPeer(target_peer, ev);
    }
  }
}

void StreamingServiceDaemon::ApplyVrConfigFromJson(std::string_view config_json) {
  if (config_json.empty()) {
    return;
  }
  const auto parsed = nlohmann::json::parse(config_json, nullptr, false);
  if (parsed.is_discarded() || !parsed.is_object()) {
    return;
  }
  std::optional<bool> want_vrcft;
  std::optional<uint16_t> want_vrcft_port;
  std::optional<bool> want_dpvr_direct;

  auto scan_obj = [&](const nlohmann::json& obj) {
    if (auto it = obj.find("vrcftOsc"); it != obj.end() && it->is_boolean()) {
      want_vrcft = it->get<bool>();
    }
    if (auto it = obj.find("vrcft_osc"); it != obj.end() && it->is_boolean()) {
      want_vrcft = it->get<bool>();
    }
    for (const char* pkey : {"vrcftOscPort", "vrcft_osc_port"}) {
      if (auto it = obj.find(pkey); it != obj.end() && it->is_number_integer()) {
        const int64_t p = it->get<int64_t>();
        if (p > 0 && p <= 65535) {
          want_vrcft_port = static_cast<uint16_t>(p);
        }
      }
    }
    for (const char* dkey : {"dpvrDirectMode", "dpvr_direct_mode"}) {
      if (auto it = obj.find(dkey); it != obj.end() && it->is_boolean()) {
        want_dpvr_direct = it->get<bool>();
      }
    }
  };

  scan_obj(parsed);
  if (auto it = parsed.find("vr"); it != parsed.end() && it->is_object()) {
    scan_obj(*it);
  }
  if (auto it = parsed.find("game"); it != parsed.end() && it->is_object()) {
    scan_obj(*it);
  }

  if (want_dpvr_direct.has_value()) {
    std::lock_guard<std::mutex> vlock(vr_state_->mutex);
    vr_state_->dpvr_direct_mode = *want_dpvr_direct;
  }

  if (!want_vrcft.has_value() && !want_vrcft_port.has_value()) {
    return;
  }

  std::shared_ptr<vr::VrcftOscServer> old_osc;
  std::shared_ptr<vr::VrcftOscServer> new_osc;
  bool should_start_new = false;
  vr::VrcftOscConfig next_cfg = config_.vr_config.vrcft_osc_config;
  {
    std::lock_guard<std::mutex> vlock(vr_state_->mutex);
    if (vr_state_->stopping) {
      return;
    }
    const bool currently_running = vr_state_->vrcft_osc && vr_state_->vrcft_osc->IsRunning();
    const bool target_enabled = want_vrcft.value_or(currently_running);
    if (vr_state_->vrcft_osc) {
      next_cfg = vr_state_->vrcft_osc->Config();
    }
    if (want_vrcft_port.has_value()) {
      next_cfg.target_port = *want_vrcft_port;
    }
    if (!target_enabled) {
      old_osc = std::move(vr_state_->vrcft_osc);
    } else if (!currently_running ||
               (want_vrcft_port.has_value() &&
                vr_state_->vrcft_osc->Config().target_port != next_cfg.target_port)) {
      old_osc = std::move(vr_state_->vrcft_osc);
      should_start_new = true;
    }
  }
  if (old_osc) {
    old_osc->Stop();
  }
  if (should_start_new) {
    new_osc = std::make_shared<vr::VrcftOscServer>(next_cfg);
    if (new_osc->Start().ok()) {
      std::shared_ptr<vr::VrcftOscServer> displaced_osc;
      {
        std::lock_guard<std::mutex> vlock(vr_state_->mutex);
        if (vr_state_->stopping) {
          displaced_osc = std::move(new_osc);
        } else {
          displaced_osc = std::move(vr_state_->vrcft_osc);
          vr_state_->vrcft_osc = std::move(new_osc);
        }
      }
      if (displaced_osc) {
        displaced_osc->Stop();
      }
    } else {
      OPENPICO_LOG_WARN("Failed to reconfigure VrcftOscServer on port {}", next_cfg.target_port);
    }
  }
}

bool StreamingServiceDaemon::HandleSteamVrControlEvent(const std::string& source_peer_id,
                                                       bool from_hmd,
                                                       const ps_rpc::EventMessage& event) {
  const std::string_view type = event.event_type();

  auto send_reply = [&](const google::protobuf::Message& msg) {
    if (from_hmd) {
      if (peer_manager_ && !source_peer_id.empty()) {
        (void)peer_manager_->PicoConnectSwitch()->SendProtoToPeer(source_peer_id, msg);
      }
    } else {
      SendProtoToPrimaryLocalClient(protocol::switch_types::kPicoConnect, msg);
    }
  };

  auto forward_if_from_local = [&]() {
    if (!from_hmd && peer_manager_) {
      std::string target = peer_manager_->ActiveTargetConnectionId();
      if (target.empty()) {
        target = peer_manager_->PicoConnectSwitch()->ActivePeerId();
      }
      if (!target.empty()) {
        (void)peer_manager_->PicoConnectSwitch()->SendEventToPeer(target, event);
      }
    }
  };

  if (type == "GetSteamVRStateRequest") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::GetSteamVRStateRequest>(event);
    ps_rpc::pico_connect::GetSteamVRStateResponse resp;
    if (parsed.has_value()) {
      resp.set_request_id(SanitizeRequestId(parsed->request_id()));
    }
    common::cvt::ToProto(common::Result::Ok(), resp.mutable_result());
    resp.set_state(CurrentSteamVrState());
    send_reply(resp);
    return true;
  }

  if (type == "InitializeSteamVRDriverRequest") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::InitializeSteamVRDriverRequest>(event);
    if (!parsed.has_value()) {
      return true;
    }
    const std::string safe_req_id = SanitizeRequestId(parsed->request_id());
    if (parsed->width() < 0 || parsed->height() < 0 || parsed->frame_rate() < 0) {
      vr::SteamVrDisplayConfig cur_cfg{};
      {
        std::lock_guard<std::mutex> vlock(vr_state_->mutex);
        cur_cfg = vr_state_->display_config;
      }
      ps_rpc::pico_connect::InitializeSteamVRDriverResponse resp;
      resp.set_request_id(safe_req_id);
      common::cvt::ToProto(common::errors::service::kInvalidParam.ToResult(),
                           resp.mutable_result());
      resp.set_width(static_cast<int32_t>(cur_cfg.render_eye_width));
      resp.set_height(static_cast<int32_t>(cur_cfg.render_eye_height));
      resp.set_frame_rate(static_cast<int32_t>(std::lround(cur_cfg.refresh_rate_hz)));
      resp.set_half_frame_rate_flag(false);
      send_reply(resp);
      return true;
    }
    const common::Result ipc_res = EnsureSteamVrIpcStarted();
    vr::SteamVrDisplayConfig cfg_to_send{};
    std::shared_ptr<vr::SteamVrIpcServer> ipc;
    ps_rpc::pico_connect::SteamVRState new_state = ps_rpc::pico_connect::kSteamVRStateUndef;
    bool state_changed = false;
    bool ok_to_apply = ipc_res.ok();
    {
      std::lock_guard<std::mutex> vlock(vr_state_->mutex);
      if (vr_state_->stopping) {
        ok_to_apply = false;
      } else {
        if (parsed->width() > 0) {
          vr_state_->display_config.render_eye_width =
              std::clamp<uint32_t>(static_cast<uint32_t>(parsed->width()), 64U, 8192U);
        }
        if (parsed->height() > 0) {
          vr_state_->display_config.render_eye_height =
              std::clamp<uint32_t>(static_cast<uint32_t>(parsed->height()), 64U, 8192U);
        }
        if (parsed->frame_rate() > 0) {
          vr_state_->base_frame_rate_hz =
              static_cast<float>(NormalizeDesktopFps(parsed->frame_rate()));
        }
        vr_state_->half_frame_rate_flag = parsed->half_frame_rate_flag();
        vr_state_->display_config.refresh_rate_hz = vr_state_->half_frame_rate_flag
                                                        ? (vr_state_->base_frame_rate_hz * 0.5F)
                                                        : vr_state_->base_frame_rate_hz;
        if (parsed->has_hmd_device_info()) {
          if (!parsed->hmd_device_info().device_name().empty()) {
            CopyCStringTruncated(vr_state_->display_config.model_name,
                                 parsed->hmd_device_info().device_name());
          }
          if (!parsed->hmd_device_info().device_id().empty()) {
            CopyCStringTruncated(vr_state_->display_config.serial_number,
                                 parsed->hmd_device_info().device_id());
          }
        }
        if (ok_to_apply &&
            (vr_state_->steamvr_state == ps_rpc::pico_connect::kSteamVRStateUndef ||
             vr_state_->steamvr_state == ps_rpc::pico_connect::kSteamVRStateInstalled)) {
          vr_state_->steamvr_state = ps_rpc::pico_connect::kSteamVRStateConnected;
          state_changed = true;
        }
        ipc = vr_state_->steamvr_ipc;
      }
      new_state = vr_state_->steamvr_state;
      cfg_to_send = vr_state_->display_config;
    }
    if (ok_to_apply && ipc) {
      (void)ipc->BroadcastConfig(cfg_to_send);
    }

    ps_rpc::pico_connect::InitializeSteamVRDriverResponse resp;
    resp.set_request_id(safe_req_id);
    common::cvt::ToProto(ok_to_apply ? common::Result::Ok()
                                     : common::errors::service::kInitDriverClientFailed.ToResult(),
                         resp.mutable_result());
    resp.set_width(static_cast<int32_t>(cfg_to_send.render_eye_width));
    resp.set_height(static_cast<int32_t>(cfg_to_send.render_eye_height));
    resp.set_frame_rate(static_cast<int32_t>(std::lround(cfg_to_send.refresh_rate_hz)));
    resp.set_half_frame_rate_flag(parsed->half_frame_rate_flag());
    send_reply(resp);
    if (state_changed) {
      EmitSteamVrStateEvent(new_state, source_peer_id);
    }
    return true;
  }

  if (type == "StartSteamVRDriverRequest") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::StartSteamVRDriverRequest>(event);
    if (!parsed.has_value()) {
      return true;
    }
    const common::Result ipc_res = EnsureSteamVrIpcStarted();
    vr::SteamVrDisplayConfig cfg_to_send{};
    std::shared_ptr<vr::SteamVrIpcServer> ipc;
    bool ok_to_start = ipc_res.ok();
    {
      std::lock_guard<std::mutex> vlock(vr_state_->mutex);
      if (vr_state_->stopping) {
        ok_to_start = false;
      } else {
        if (parsed->has_hmd_device_info()) {
          if (!parsed->hmd_device_info().device_name().empty()) {
            CopyCStringTruncated(vr_state_->display_config.model_name,
                                 parsed->hmd_device_info().device_name());
          }
          if (!parsed->hmd_device_info().device_id().empty()) {
            CopyCStringTruncated(vr_state_->display_config.serial_number,
                                 parsed->hmd_device_info().device_id());
          }
        }
        if (ok_to_start) {
          vr_state_->steamvr_state = ps_rpc::pico_connect::kSteamVRStateStreaming;
        }
        cfg_to_send = vr_state_->display_config;
        ipc = vr_state_->steamvr_ipc;
      }
    }
    if (ok_to_start && ipc) {
      (void)ipc->BroadcastConfig(cfg_to_send);
    }

    ps_rpc::pico_connect::StartSteamVRDriverResponse resp;
    resp.set_request_id(SanitizeRequestId(parsed->request_id()));
    common::cvt::ToProto(ok_to_start ? common::Result::Ok()
                                     : common::errors::service::kInitDriverClientFailed.ToResult(),
                         resp.mutable_result());
    send_reply(resp);
    if (ok_to_start) {
      EmitSteamVrStateEvent(ps_rpc::pico_connect::kSteamVRStateStreaming, source_peer_id);
    }
    return true;
  }

  if (type == "StopSteamVRDriverRequest") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::StopSteamVRDriverRequest>(event);
    if (!parsed.has_value()) {
      return true;
    }
    ps_rpc::pico_connect::SteamVRState next_state = ps_rpc::pico_connect::kSteamVRStateUndef;
    {
      std::lock_guard<std::mutex> vlock(vr_state_->mutex);
      const bool ipc_connected =
          vr_state_->steamvr_ipc && vr_state_->steamvr_ipc->ConnectedClientCount() > 0U;
      next_state = ipc_connected
                       ? ps_rpc::pico_connect::kSteamVRStateConnected
                       : (vr_state_->steamvr_installed
                              ? ps_rpc::pico_connect::kSteamVRStateInstalled
                              : ps_rpc::pico_connect::kSteamVRStateUndef);
      vr_state_->steamvr_state = next_state;
      vr_state_->hand_gesture_engine.Reset();
      vr_state_->eye_tracking_processor.Reset();
    }
    if (session_runtime_ && session_runtime_->IsActive() &&
        session_runtime_->LocalSessionParam().description == "steamvr") {
      session_runtime_->Reset();
    }

    ps_rpc::pico_connect::StopSteamVRDriverResponse resp;
    resp.set_request_id(SanitizeRequestId(parsed->request_id()));
    common::cvt::ToProto(common::Result::Ok(), resp.mutable_result());
    send_reply(resp);
    EmitSteamVrStateEvent(next_state, source_peer_id);
    return true;
  }

  if (type == "StartSteamVRStreamingRequest") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::StartSteamVRStreamingRequest>(event);
    if (!parsed.has_value()) {
      return true;
    }
    const common::Result ipc_res = EnsureSteamVrIpcStarted();
    bool ok_to_start = ipc_res.ok();
    if (ok_to_start) {
      std::lock_guard<std::mutex> vlock(vr_state_->mutex);
      if (vr_state_->stopping) {
        ok_to_start = false;
      } else {
        vr_state_->steamvr_state = ps_rpc::pico_connect::kSteamVRStateStreaming;
      }
    }
    ps_rpc::pico_connect::StartSteamVRStreamingResponse resp;
    resp.set_request_id(SanitizeRequestId(parsed->request_id()));
    common::cvt::ToProto(ok_to_start ? common::Result::Ok()
                                     : common::errors::service::kInitDriverClientFailed.ToResult(),
                         resp.mutable_result());
    send_reply(resp);
    if (ok_to_start) {
      EmitSteamVrStateEvent(ps_rpc::pico_connect::kSteamVRStateStreaming, source_peer_id);
    }
    return true;
  }

  if (type == "StopSteamVRStreamingRequest") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::StopSteamVRStreamingRequest>(event);
    if (!parsed.has_value()) {
      return true;
    }
    ps_rpc::pico_connect::SteamVRState next_state = ps_rpc::pico_connect::kSteamVRStateUndef;
    {
      std::lock_guard<std::mutex> vlock(vr_state_->mutex);
      const bool ipc_connected =
          vr_state_->steamvr_ipc && vr_state_->steamvr_ipc->ConnectedClientCount() > 0U;
      next_state = ipc_connected
                       ? ps_rpc::pico_connect::kSteamVRStateConnected
                       : (vr_state_->steamvr_installed
                              ? ps_rpc::pico_connect::kSteamVRStateInstalled
                              : ps_rpc::pico_connect::kSteamVRStateUndef);
      vr_state_->steamvr_state = next_state;
    }
    ps_rpc::pico_connect::StopSteamVRStreamingResponse resp;
    resp.set_request_id(SanitizeRequestId(parsed->request_id()));
    common::cvt::ToProto(common::Result::Ok(), resp.mutable_result());
    send_reply(resp);
    EmitSteamVrStateEvent(next_state, source_peer_id);
    return true;
  }

  if (type == "LaunchSteamVRRequest") {
    auto parsed = protocol::ParseEventMessage<ps_rpc::pico_connect::LaunchSteamVRRequest>(event);
    if (!parsed.has_value()) {
      return true;
    }
    const auto install =
        vr::SteamVrManager::DiscoverInstallation(config_.vr_config.steamvr_discovery_options);
    common::Result launch_res = common::Result::Ok();
    if (config_.vr_config.custom_steamvr_launcher) {
      launch_res = config_.vr_config.custom_steamvr_launcher(install);
    } else if (!install.found) {
      launch_res = common::errors::service::kInitDriverClientFailed.ToResult();
    } else if (config_.vr_config.allow_steamvr_launch) {
      const std::filesystem::path script = install.steamvr_root / "bin" / "vrstartup.sh";
      std::error_code ec;
      if (std::filesystem::exists(script, ec)) {
        launch_res = LaunchSteamVrScriptDetached(script);
      }
    }

    ps_rpc::pico_connect::SteamVRState next_state = ps_rpc::pico_connect::kSteamVRStateUndef;
    bool state_changed = false;
    {
      std::lock_guard<std::mutex> vlock(vr_state_->mutex);
      if (!vr_state_->stopping && install.found) {
        vr_state_->steamvr_installed = true;
        if (vr_state_->steamvr_state == ps_rpc::pico_connect::kSteamVRStateUndef) {
          vr_state_->steamvr_state = ps_rpc::pico_connect::kSteamVRStateInstalled;
          state_changed = true;
        }
      }
      next_state = vr_state_->steamvr_state;
    }

    ps_rpc::pico_connect::LaunchSteamVRResponse resp;
    resp.set_request_id(SanitizeRequestId(parsed->request_id()));
    common::cvt::ToProto(launch_res, resp.mutable_result());
    send_reply(resp);
    if (state_changed) {
      EmitSteamVrStateEvent(next_state, source_peer_id);
    }
    return true;
  }

  if (type == "ChangeFrameRateEvent" || type == "ChangeDriverFrameRateEvent") {
    int32_t raw_fps = 0;
    if (type == "ChangeFrameRateEvent") {
      auto parsed = protocol::ParseEventMessage<ps_rpc::pico_connect::ChangeFrameRateEvent>(event);
      if (!parsed.has_value()) return true;
      raw_fps = parsed->frame_rate();
    } else {
      auto parsed =
          protocol::ParseEventMessage<ps_rpc::pico_connect::ChangeDriverFrameRateEvent>(event);
      if (!parsed.has_value()) return true;
      raw_fps = parsed->frame_rate();
    }
    if (raw_fps <= 0) {
      return true;
    }
    const float norm_fps = static_cast<float>(NormalizeDesktopFps(raw_fps));
    vr::SteamVrDisplayConfig cfg_to_send{};
    std::shared_ptr<vr::SteamVrIpcServer> ipc;
    {
      std::lock_guard<std::mutex> vlock(vr_state_->mutex);
      vr_state_->base_frame_rate_hz = norm_fps;
      vr_state_->display_config.refresh_rate_hz =
          vr_state_->half_frame_rate_flag ? (norm_fps * 0.5F) : norm_fps;
      cfg_to_send = vr_state_->display_config;
      ipc = vr_state_->steamvr_ipc;
    }
    if (ipc) {
      (void)ipc->BroadcastConfig(cfg_to_send);
    }
    forward_if_from_local();
    return true;
  }

  if (type == "ChangeHalfFrameRateFlagEvent") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::ChangeHalfFrameRateFlagEvent>(event);
    if (!parsed.has_value()) {
      return true;
    }
    vr::SteamVrDisplayConfig cfg_to_send{};
    std::shared_ptr<vr::SteamVrIpcServer> ipc;
    {
      std::lock_guard<std::mutex> vlock(vr_state_->mutex);
      vr_state_->half_frame_rate_flag = parsed->half_frame_rate_flag();
      vr_state_->display_config.refresh_rate_hz = vr_state_->half_frame_rate_flag
                                                      ? (vr_state_->base_frame_rate_hz * 0.5F)
                                                      : vr_state_->base_frame_rate_hz;
      cfg_to_send = vr_state_->display_config;
      ipc = vr_state_->steamvr_ipc;
    }
    if (ipc) {
      (void)ipc->BroadcastConfig(cfg_to_send);
    }
    forward_if_from_local();
    return true;
  }

  if (type == "ChangeHandInteractiveFlagEvent") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::ChangeHandInteractiveFlagEvent>(event);
    if (!parsed.has_value()) {
      return true;
    }
    vr::SteamVrTrackingSnapshot snap{};
    std::shared_ptr<vr::SteamVrIpcServer> ipc;
    bool publish_clear = false;
    {
      std::lock_guard<std::mutex> vlock(vr_state_->mutex);
      vr_state_->hand_interactive_enabled = parsed->enable_flag();
      if (!vr_state_->hand_interactive_enabled) {
        vr_state_->hand_gesture_engine.Reset();
        vr_state_->tracking_snapshot.left_hand_emulation = {};
        vr_state_->tracking_snapshot.right_hand_emulation = {};
        vr_state_->tracking_snapshot.left_hand_emulation.is_hand_emulated = 1U;
        vr_state_->tracking_snapshot.right_hand_emulation.is_hand_emulated = 1U;
        ++vr_state_->tracking_snapshot.sequence;
        snap = vr_state_->tracking_snapshot;
        ipc = vr_state_->steamvr_ipc;
        publish_clear = true;
      }
    }
    if (publish_clear && ipc) {
      (void)ipc->BroadcastTracking(snap);
    }
    forward_if_from_local();
    return true;
  }

  if (type == "DevicePoseAdjustmentEvent") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::DevicePoseAdjustmentEvent>(event);
    if (!parsed.has_value()) {
      return true;
    }
    {
      std::lock_guard<std::mutex> vlock(vr_state_->mutex);
      const int limit = std::min(parsed->data_arr_size(), static_cast<int>(kMaxPoseAdjustments));
      for (int i = 0; i < limit; ++i) {
        const auto& adj = parsed->data_arr(i);
        const PoseAdjustmentKey key{
            .device_type = common::cvt::FromProto(adj.device_type()),
            .side_type = adj.has_hand_side() ? common::cvt::FromProto(adj.hand_side())
                                             : common::SideType::kUndefined,
        };
        const PoseAdjustmentOffset offset{
            .x = SanitizeClampedDouble(adj.x(), -kMaxAdjustmentMeters, kMaxAdjustmentMeters),
            .y = SanitizeClampedDouble(adj.y(), -kMaxAdjustmentMeters, kMaxAdjustmentMeters),
            .z = SanitizeClampedDouble(adj.z(), -kMaxAdjustmentMeters, kMaxAdjustmentMeters),
            .pitch =
                SanitizeClampedDouble(adj.pitch(), -kMaxAdjustmentRadians, kMaxAdjustmentRadians),
            .yaw = SanitizeClampedDouble(adj.yaw(), -kMaxAdjustmentRadians, kMaxAdjustmentRadians),
            .roll =
                SanitizeClampedDouble(adj.roll(), -kMaxAdjustmentRadians, kMaxAdjustmentRadians),
        };
        auto it = std::find_if(vr_state_->pose_adjustments.begin(),
                               vr_state_->pose_adjustments.end(),
                               [&](const auto& entry) { return entry.first == key; });
        if (it != vr_state_->pose_adjustments.end()) {
          it->second = offset;
        } else if (vr_state_->pose_adjustments.size() < kMaxPoseAdjustments) {
          vr_state_->pose_adjustments.emplace_back(key, offset);
        }
      }
    }
    forward_if_from_local();
    return true;
  }

  if (type == "MotionTrackerAdjustmentEvent") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::MotionTrackerAdjustmentEvent>(event);
    if (!parsed.has_value()) {
      return true;
    }
    {
      std::lock_guard<std::mutex> vlock(vr_state_->mutex);
      const int limit = std::min(parsed->data_arr_size(), static_cast<int>(kMaxTrackerAdjustments));
      for (int i = 0; i < limit; ++i) {
        const auto& adj = parsed->data_arr(i);
        auto it = vr_state_->tracker_adjustments.find(adj.tracker_id());
        if (it == vr_state_->tracker_adjustments.end() &&
            vr_state_->tracker_adjustments.size() >= kMaxTrackerAdjustments) {
          continue;
        }
        vr_state_->tracker_adjustments[adj.tracker_id()] = PoseAdjustmentOffset{
            .x = SanitizeClampedDouble(adj.x(), -kMaxAdjustmentMeters, kMaxAdjustmentMeters),
            .y = SanitizeClampedDouble(adj.y(), -kMaxAdjustmentMeters, kMaxAdjustmentMeters),
            .z = SanitizeClampedDouble(adj.z(), -kMaxAdjustmentMeters, kMaxAdjustmentMeters),
            .pitch =
                SanitizeClampedDouble(adj.pitch(), -kMaxAdjustmentRadians, kMaxAdjustmentRadians),
            .yaw = SanitizeClampedDouble(adj.yaw(), -kMaxAdjustmentRadians, kMaxAdjustmentRadians),
            .roll =
                SanitizeClampedDouble(adj.roll(), -kMaxAdjustmentRadians, kMaxAdjustmentRadians),
        };
      }
    }
    forward_if_from_local();
    return true;
  }

  if (type == "ChangeBodyTrackerConfigEvent") {
    auto parsed =
        protocol::ParseEventMessage<ps_rpc::pico_connect::ChangeBodyTrackerConfigEvent>(event);
    if (!parsed.has_value()) {
      return true;
    }
    {
      std::lock_guard<std::mutex> vlock(vr_state_->mutex);
      const int limit = std::min(parsed->config_size(), static_cast<int>(kMaxBodyTrackerEntries));
      for (int i = 0; i < limit; ++i) {
        const auto& entry = parsed->config(i);
        auto it = vr_state_->body_tracker_config.find(entry.joint_type());
        if (it == vr_state_->body_tracker_config.end() &&
            vr_state_->body_tracker_config.size() >= kMaxBodyTrackerEntries) {
          continue;
        }
        vr_state_->body_tracker_config[entry.joint_type()] = entry.enable_flag();
      }
    }
    forward_if_from_local();
    return true;
  }

  return false;
}

bool StreamingServiceDaemon::HandleHmdVrTrackingEvent(const ps_rpc::EventMessage& event,
                                                      bool* out_forward_to_local) {
  if (out_forward_to_local != nullptr) {
    *out_forward_to_local = false;
  }
  const std::string_view type = event.event_type();

  auto find_adjustment_locked = [&](common::DeviceType dev,
                                    common::SideType side) -> const PoseAdjustmentOffset* {
    const PoseAdjustmentKey exact{.device_type = dev, .side_type = side};
    for (const auto& entry : vr_state_->pose_adjustments) {
      if (entry.first == exact) {
        return &entry.second;
      }
    }
    if (side != common::SideType::kUndefined) {
      const PoseAdjustmentKey fallback{.device_type = dev,
                                       .side_type = common::SideType::kUndefined};
      for (const auto& entry : vr_state_->pose_adjustments) {
        if (entry.first == fallback) {
          return &entry.second;
        }
      }
    }
    return nullptr;
  };

  auto convert_device_pose = [](const ps_rpc::DevicePose& p,
                                const PoseAdjustmentOffset* adj) -> vr::SteamVrPoseSample {
    vr::SteamVrPoseSample out{};
    out.connected = p.active() ? 1U : 0U;
    const bool flags_ok = (p.location_flags() == 0ULL) ||
                          ((p.location_flags() & vr::kJointPoseValidMask) ==
                           vr::kJointPoseValidMask);
    const float raw_px = p.position().x();
    const float raw_py = p.position().y();
    const float raw_pz = p.position().z();
    const float raw_qx = p.rotation().x();
    const float raw_qy = p.rotation().y();
    const float raw_qz = p.rotation().z();
    const float raw_qw = p.rotation().w();
    const bool raw_pos_ok = IsValidPoseVec3(raw_px, raw_py, raw_pz);
    const bool raw_rot_ok =
        !p.has_rotation() || IsValidQuat(raw_qx, raw_qy, raw_qz, raw_qw);

    vr::Vec3 pos = raw_pos_ok ? vr::Vec3{raw_px, raw_py, raw_pz} : vr::Vec3{0.0F, 0.0F, 0.0F};
    vr::Quaternion rot =
        (p.has_rotation() && raw_rot_ok)
            ? vr::NormalizeOrIdentity({raw_qx, raw_qy, raw_qz, raw_qw})
            : vr::Quaternion{0.0F, 0.0F, 0.0F, 1.0F};
    if (raw_pos_ok && raw_rot_ok && adj != nullptr) {
      const vr::Vec3 delta = RotateVecByQuat(
          rot, {static_cast<float>(adj->x), static_cast<float>(adj->y),
                static_cast<float>(adj->z)});
      pos = pos + delta;
      rot = MultiplyQuat(rot, EulerPitchYawRollToQuat(adj->pitch, adj->yaw, adj->roll));
    }
    const bool final_ok = IsValidPoseVec3(pos.x, pos.y, pos.z) &&
                          IsValidQuat(rot.x, rot.y, rot.z, rot.w);
    if (final_ok) {
      out.pos[0] = pos.x;
      out.pos[1] = pos.y;
      out.pos[2] = pos.z;
      out.rot[0] = rot.x;
      out.rot[1] = rot.y;
      out.rot[2] = rot.z;
      out.rot[3] = rot.w;
    } else {
      out.pos[0] = 0.0F;
      out.pos[1] = 0.0F;
      out.pos[2] = 0.0F;
      out.rot[0] = 0.0F;
      out.rot[1] = 0.0F;
      out.rot[2] = 0.0F;
      out.rot[3] = 1.0F;
    }
    if (p.has_linear() && p.linear().has_velocity()) {
      out.lin_vel[0] = SanitizeClampedFloat(p.linear().velocity().x(), -kMaxVelValue, kMaxVelValue);
      out.lin_vel[1] = SanitizeClampedFloat(p.linear().velocity().y(), -kMaxVelValue, kMaxVelValue);
      out.lin_vel[2] = SanitizeClampedFloat(p.linear().velocity().z(), -kMaxVelValue, kMaxVelValue);
    }
    if (p.has_angular() && p.angular().has_velocity()) {
      out.ang_vel[0] =
          SanitizeClampedFloat(p.angular().velocity().x(), -kMaxVelValue, kMaxVelValue);
      out.ang_vel[1] =
          SanitizeClampedFloat(p.angular().velocity().y(), -kMaxVelValue, kMaxVelValue);
      out.ang_vel[2] =
          SanitizeClampedFloat(p.angular().velocity().z(), -kMaxVelValue, kMaxVelValue);
    }
    out.pose_valid = (p.active() && flags_ok && raw_pos_ok && raw_rot_ok && final_ok) ? 1U : 0U;
    return out;
  };

  if (type == "DevicePoseEvent" || type == "ViewLocationsEvent") {
    auto apply_poses = [&](const google::protobuf::RepeatedPtrField<ps_rpc::DevicePose>& poses,
                           int64_t ts_ns) {
      vr::SteamVrTrackingSnapshot snap{};
      std::shared_ptr<vr::SteamVrIpcServer> ipc;
      bool updated = false;
      {
        std::lock_guard<std::mutex> vlock(vr_state_->mutex);
        bool saw_head = false;
        bool saw_left_view = false;
        bool saw_right_view = false;
        vr::SteamVrPoseSample left_view{};
        vr::SteamVrPoseSample right_view{};
        const int pose_limit = std::min(poses.size(), kMaxPosesPerEvent);
        for (int i = 0; i < pose_limit; ++i) {
          const auto& p = poses.Get(i);
          const common::DeviceType dev = common::cvt::FromProto(p.device_type());
          const common::SideType side = p.has_hand_side() ? common::cvt::FromProto(p.hand_side())
                                                          : common::SideType::kUndefined;
          const PoseAdjustmentOffset* adj = find_adjustment_locked(dev, side);
          const vr::SteamVrPoseSample sample = convert_device_pose(p, adj);
          if (ts_ns <= 0 && p.timestamp_ns() > 0) {
            ts_ns = p.timestamp_ns();
          }
          if (dev == common::DeviceType::kHead || dev == common::DeviceType::kHeadBackup) {
            vr_state_->tracking_snapshot.hmd = sample;
            saw_head = true;
            updated = true;
          } else if (dev == common::DeviceType::kHandController) {
            if (side == common::SideType::kLeft) {
              vr_state_->tracking_snapshot.left_controller.pose = sample;
              vr_state_->tracking_snapshot.left_controller.is_hand_emulated = 0U;
              updated = true;
            } else if (side == common::SideType::kRight) {
              vr_state_->tracking_snapshot.right_controller.pose = sample;
              vr_state_->tracking_snapshot.right_controller.is_hand_emulated = 0U;
              updated = true;
            }
          } else if (dev == common::DeviceType::kView) {
            if (side == common::SideType::kLeft) {
              left_view = sample;
              saw_left_view = true;
            } else if (side == common::SideType::kRight) {
              right_view = sample;
              saw_right_view = true;
            } else if (!saw_head) {
              vr_state_->tracking_snapshot.hmd = sample;
              updated = true;
            }
          }
        }
        if (!saw_head && (saw_left_view || saw_right_view)) {
          if (saw_left_view && saw_right_view) {
            if (left_view.pose_valid != 0U && right_view.pose_valid != 0U) {
              vr::SteamVrPoseSample mid = left_view;
              mid.pos[0] = 0.5F * (left_view.pos[0] + right_view.pos[0]);
              mid.pos[1] = 0.5F * (left_view.pos[1] + right_view.pos[1]);
              mid.pos[2] = 0.5F * (left_view.pos[2] + right_view.pos[2]);
              mid.connected = 1U;
              mid.pose_valid = 1U;
              vr_state_->tracking_snapshot.hmd = mid;
            } else if (left_view.pose_valid != 0U) {
              vr_state_->tracking_snapshot.hmd = left_view;
            } else if (right_view.pose_valid != 0U) {
              vr_state_->tracking_snapshot.hmd = right_view;
            } else {
              vr::SteamVrPoseSample invalid_mid{};
              invalid_mid.connected =
                  (left_view.connected != 0U || right_view.connected != 0U) ? 1U : 0U;
              invalid_mid.pose_valid = 0U;
              vr_state_->tracking_snapshot.hmd = invalid_mid;
            }
          } else {
            vr_state_->tracking_snapshot.hmd = saw_left_view ? left_view : right_view;
          }
          updated = true;
        }
        if (updated) {
          vr_state_->tracking_snapshot.timestamp_ns =
              (ts_ns > 0) ? ts_ns : (base::TimestampMs() * 1'000'000LL);
          ++vr_state_->tracking_snapshot.sequence;
          snap = vr_state_->tracking_snapshot;
          ipc = vr_state_->steamvr_ipc;
        }
      }
      if (updated && ipc) {
        (void)ipc->BroadcastTracking(snap);
      }
    };

    if (type == "DevicePoseEvent") {
      auto parsed = protocol::ParseEventMessage<ps_rpc::DevicePoseEvent>(event);
      if (parsed.has_value()) {
        apply_poses(parsed->pose_arr(), parsed->timestamp_ns());
      }
    } else {
      auto parsed = protocol::ParseEventMessage<ps_rpc::ViewLocationsEvent>(event);
      if (parsed.has_value()) {
        apply_poses(parsed->pose_arr(), parsed->timestamp_ns());
      }
    }
    return true;
  }

  if (type == "ControllerButtonEvent") {
    if (out_forward_to_local != nullptr) {
      // Preserve desktop ray/controller forwarding to PICOConnectExternal.
      *out_forward_to_local = true;
    }
    auto parsed = protocol::ParseEventMessage<ps_rpc::ControllerButtonEvent>(event);
    if (!parsed.has_value()) {
      return true;
    }
    const common::SideType side = common::cvt::FromProto(parsed->hand_side());
    if (side != common::SideType::kLeft && side != common::SideType::kRight) {
      return true;
    }
    vr::SteamVrTrackingSnapshot snap{};
    std::shared_ptr<vr::SteamVrIpcServer> ipc;
    {
      std::lock_guard<std::mutex> vlock(vr_state_->mutex);
      vr::SteamVrControllerSample& ctrl = (side == common::SideType::kLeft)
                                              ? vr_state_->tracking_snapshot.left_controller
                                              : vr_state_->tracking_snapshot.right_controller;
      ctrl.pose.connected = parsed->active() ? 1U : 0U;
      ctrl.buttons_mask = parsed->state();
      ctrl.trigger_value = SanitizeUnitFloat(parsed->trigger_value());
      ctrl.grip_value = SanitizeUnitFloat(parsed->grip_value());
      ctrl.joystick_x = SanitizeClampedFloat(parsed->joystick_x(), -1.0F, 1.0F);
      ctrl.joystick_y = SanitizeClampedFloat(parsed->joystick_y(), -1.0F, 1.0F);
      ctrl.is_hand_emulated = 0U;
      vr_state_->tracking_snapshot.timestamp_ns = SafeMsToNs(parsed->timestamp_ms());
      ++vr_state_->tracking_snapshot.sequence;
      snap = vr_state_->tracking_snapshot;
      ipc = vr_state_->steamvr_ipc;
    }
    if (ipc) {
      (void)ipc->BroadcastTracking(snap);
    }
    return true;
  }

  if (type == "ControllerStateEvent") {
    auto parsed = protocol::ParseEventMessage<ps_rpc::ControllerStateEvent>(event);
    if (!parsed.has_value()) {
      return true;
    }
    vr::SteamVrTrackingSnapshot snap{};
    std::shared_ptr<vr::SteamVrIpcServer> ipc;
    bool updated = false;
    {
      std::lock_guard<std::mutex> vlock(vr_state_->mutex);
      const int limit = std::min(parsed->states_size(), kMaxControllerStatesPerEvent);
      for (int i = 0; i < limit; ++i) {
        const auto& cs = parsed->states(i);
        const common::SideType side = common::cvt::FromProto(cs.side_type());
        if (side == common::SideType::kLeft || side == common::SideType::kRight) {
          vr::SteamVrControllerSample& ctrl = (side == common::SideType::kLeft)
                                                  ? vr_state_->tracking_snapshot.left_controller
                                                  : vr_state_->tracking_snapshot.right_controller;
          ctrl.pose.connected = cs.active() ? 1U : 0U;
          ctrl.battery_percent =
              static_cast<uint8_t>(std::clamp(cs.battery_percent(), 0, 100));
          updated = true;
        }
      }
      if (updated) {
        ++vr_state_->tracking_snapshot.sequence;
        snap = vr_state_->tracking_snapshot;
        ipc = vr_state_->steamvr_ipc;
      }
    }
    if (updated && ipc) {
      (void)ipc->BroadcastTracking(snap);
    }
    return true;
  }

  if (type == "HandJointLocationsEvent") {
    auto parsed = protocol::ParseEventMessage<ps_rpc::HandJointLocationsEvent>(event);
    if (!parsed.has_value()) {
      return true;
    }
    const ps_rpc::HandJointLocationsEvent sanitized = SanitizeHandJointLocationsEvent(*parsed);
    if (sanitized.hand_joints_size() == 0) {
      return true;
    }
    vr::SteamVrTrackingSnapshot snap{};
    std::shared_ptr<vr::SteamVrIpcServer> ipc;
    bool publish = false;
    {
      std::lock_guard<std::mutex> vlock(vr_state_->mutex);
      if (vr_state_->hand_interactive_enabled) {
        const vr::HandEmulationPair pair = vr_state_->hand_gesture_engine.ProcessEvent(sanitized);
        bool saw_left = false;
        bool saw_right = false;
        int64_t ts_ns = 0;
        for (const auto& h : sanitized.hand_joints()) {
          const common::SideType s = common::cvt::FromProto(h.side_type());
          if (s == common::SideType::kLeft) saw_left = true;
          if (s == common::SideType::kRight) saw_right = true;
          if (h.timestamp_ns() > ts_ns) ts_ns = h.timestamp_ns();
        }
        if (saw_left) {
          vr_state_->tracking_snapshot.left_hand_emulation =
              HandEmulationToControllerSample(pair.left);
        }
        if (saw_right) {
          vr_state_->tracking_snapshot.right_hand_emulation =
              HandEmulationToControllerSample(pair.right);
        }
        if (saw_left || saw_right) {
          vr_state_->tracking_snapshot.timestamp_ns =
              (ts_ns > 0) ? ts_ns : (base::TimestampMs() * 1'000'000LL);
          ++vr_state_->tracking_snapshot.sequence;
          snap = vr_state_->tracking_snapshot;
          ipc = vr_state_->steamvr_ipc;
          publish = true;
        }
      }
    }
    if (publish && ipc) {
      (void)ipc->BroadcastTracking(snap);
    }
    return true;
  }

  if (type == "EyeTrackingDataEvent") {
    auto parsed = protocol::ParseEventMessage<ps_rpc::EyeTrackingDataEvent>(event);
    if (!parsed.has_value()) {
      return true;
    }
    const ps_rpc::EyeTrackingDataEvent sanitized = SanitizeEyeTrackingDataEvent(*parsed);
    vr::SteamVrTrackingSnapshot snap{};
    std::shared_ptr<vr::SteamVrIpcServer> ipc;
    std::shared_ptr<vr::VrcftOscServer> osc;
    vr::EyeTrackingState eye_state{};
    ps_rpc::FacialSimulationDataEvent face_copy{};
    bool has_face = false;
    bool first_eye = false;
    {
      std::lock_guard<std::mutex> vlock(vr_state_->mutex);
      first_eye = !vr_state_->has_latest_eye;
      eye_state = vr_state_->eye_tracking_processor.Process(sanitized);
      vr_state_->latest_eye_state = eye_state;
      vr_state_->has_latest_eye = eye_state.valid;
      vr_state_->tracking_snapshot.eye_gaze_valid = eye_state.valid ? 1U : 0U;
      vr_state_->tracking_snapshot.eye_gaze_x =
          SanitizeClampedFloat(eye_state.foveation_x, -1.0F, 1.0F);
      vr_state_->tracking_snapshot.eye_gaze_y =
          SanitizeClampedFloat(eye_state.foveation_y, -1.0F, 1.0F);
      vr_state_->tracking_snapshot.timestamp_ns =
          (eye_state.timestamp_ns > 0) ? eye_state.timestamp_ns
                                       : (base::TimestampMs() * 1'000'000LL);
      ++vr_state_->tracking_snapshot.sequence;
      snap = vr_state_->tracking_snapshot;
      ipc = vr_state_->steamvr_ipc;
      osc = vr_state_->vrcft_osc;
      has_face = vr_state_->has_latest_face;
      if (has_face) {
        face_copy = vr_state_->latest_face_event;
      }
    }
    if (ipc) {
      (void)ipc->BroadcastTracking(snap);
    }
    if (osc && osc->IsRunning()) {
      (void)osc->Update(has_face ? &face_copy : nullptr, &eye_state,
                        std::chrono::steady_clock::now(), /*force_flush=*/first_eye);
    }
    return true;
  }

  if (type == "FacialSimulationDataEvent") {
    auto parsed = protocol::ParseEventMessage<ps_rpc::FacialSimulationDataEvent>(event);
    if (!parsed.has_value()) {
      return true;
    }
    const ps_rpc::FacialSimulationDataEvent sanitized = SanitizeFacialSimulationDataEvent(*parsed);
    std::shared_ptr<vr::VrcftOscServer> osc;
    vr::EyeTrackingState eye_copy{};
    bool has_eye = false;
    bool first_face = false;
    {
      std::lock_guard<std::mutex> vlock(vr_state_->mutex);
      first_face = !vr_state_->has_latest_face;
      vr_state_->latest_face_event = sanitized;
      vr_state_->has_latest_face = true;
      osc = vr_state_->vrcft_osc;
      has_eye = vr_state_->has_latest_eye;
      if (has_eye) {
        eye_copy = vr_state_->latest_eye_state;
      }
    }
    if (osc && osc->IsRunning()) {
      (void)osc->Update(&sanitized, has_eye ? &eye_copy : nullptr,
                        std::chrono::steady_clock::now(), /*force_flush=*/first_face);
    }
    return true;
  }

  if (type == "FovChangedEvent") {
    if (out_forward_to_local != nullptr) {
      *out_forward_to_local = true;
    }
    auto parsed = protocol::ParseEventMessage<ps_rpc::FovChangedEvent>(event);
    if (!parsed.has_value()) {
      return true;
    }
    vr::SteamVrDisplayConfig cfg_to_send{};
    std::shared_ptr<vr::SteamVrIpcServer> ipc;
    bool updated = false;
    {
      std::lock_guard<std::mutex> vlock(vr_state_->mutex);
      const int limit = std::min(parsed->fov_infos_size(), kMaxFovInfosPerEvent);
      for (int i = 0; i < limit; ++i) {
        const auto& fi = parsed->fov_infos(i);
        if (!std::isfinite(fi.left()) || !std::isfinite(fi.right()) || !std::isfinite(fi.up()) ||
            !std::isfinite(fi.down()) || std::fabs(fi.left()) > kMaxFovMagnitude ||
            std::fabs(fi.right()) > kMaxFovMagnitude || std::fabs(fi.up()) > kMaxFovMagnitude ||
            std::fabs(fi.down()) > kMaxFovMagnitude) {
          continue;
        }
        const vr::SteamVrEyeFov fov{fi.left(), fi.right(), fi.up(), fi.down()};
        const common::SideType side = common::cvt::FromProto(fi.eye_side());
        if (side == common::SideType::kLeft || side == common::SideType::kBoth) {
          vr_state_->display_config.left_fov = fov;
          updated = true;
        }
        if (side == common::SideType::kRight || side == common::SideType::kBoth) {
          vr_state_->display_config.right_fov = fov;
          updated = true;
        }
      }
      if (updated) {
        cfg_to_send = vr_state_->display_config;
        ipc = vr_state_->steamvr_ipc;
      }
    }
    if (updated && ipc) {
      (void)ipc->BroadcastConfig(cfg_to_send);
    }
    return true;
  }

  if (type == "IpdChangedEvent") {
    if (out_forward_to_local != nullptr) {
      *out_forward_to_local = true;
    }
    auto parsed = protocol::ParseEventMessage<ps_rpc::IpdChangedEvent>(event);
    if (!parsed.has_value()) {
      return true;
    }
    float ipd_m = parsed->ipd();
    if (!std::isfinite(ipd_m) || ipd_m <= 0.0F) {
      return true;
    }
    if (ipd_m > 1.0F && ipd_m <= 120.0F) {
      ipd_m *= 0.001F;
    }
    if (ipd_m < 0.04F || ipd_m > 0.12F) {
      return true;
    }
    vr::SteamVrDisplayConfig cfg_to_send{};
    std::shared_ptr<vr::SteamVrIpcServer> ipc;
    {
      std::lock_guard<std::mutex> vlock(vr_state_->mutex);
      vr_state_->display_config.ipd_meters = ipd_m;
      cfg_to_send = vr_state_->display_config;
      ipc = vr_state_->steamvr_ipc;
    }
    if (ipc) {
      (void)ipc->BroadcastConfig(cfg_to_send);
    }
    return true;
  }

  if (type == "LocateMotionTrackerData") {
    auto parsed = protocol::ParseEventMessage<ps_rpc::LocateMotionTrackerData>(event);
    if (!parsed.has_value()) {
      return true;
    }
    vr::SteamVrTrackingSnapshot snap{};
    std::shared_ptr<vr::SteamVrIpcServer> ipc;
    {
      std::lock_guard<std::mutex> vlock(vr_state_->mutex);
      uint8_t count = 0U;
      const int limit =
          std::min(parsed->tracker_locations_size(), kMaxTrackerLocationsPerEvent);
      for (int i = 0; i < limit; ++i) {
        if (count >= vr::kMaxSteamVrTrackers) {
          break;
        }
        const auto& loc = parsed->tracker_locations(i);
        auto cfg_it = vr_state_->body_tracker_config.find(static_cast<int32_t>(loc.tracker_id()));
        if (cfg_it != vr_state_->body_tracker_config.end() && !cfg_it->second) {
          continue;
        }
        auto& dst = vr_state_->tracking_snapshot.trackers[count];
        dst.tracker_id = loc.tracker_id();
        dst.pose = {};
        dst.pose.connected = 1U;
        const bool flags_ok = (loc.location_flags() == 0ULL) ||
                              ((loc.location_flags() & vr::kJointPoseValidMask) ==
                               vr::kJointPoseValidMask);
        const float raw_px = loc.pose().position().x();
        const float raw_py = loc.pose().position().y();
        const float raw_pz = loc.pose().position().z();
        const float raw_qx = loc.pose().orientation().x();
        const float raw_qy = loc.pose().orientation().y();
        const float raw_qz = loc.pose().orientation().z();
        const float raw_qw = loc.pose().orientation().w();
        const bool raw_pos_ok = IsValidPoseVec3(raw_px, raw_py, raw_pz);
        const bool raw_rot_ok =
            !loc.pose().has_orientation() || IsValidQuat(raw_qx, raw_qy, raw_qz, raw_qw);

        vr::Vec3 pos = raw_pos_ok ? vr::Vec3{raw_px, raw_py, raw_pz} : vr::Vec3{0.0F, 0.0F, 0.0F};
        vr::Quaternion rot =
            (loc.pose().has_orientation() && raw_rot_ok)
                ? vr::NormalizeOrIdentity({raw_qx, raw_qy, raw_qz, raw_qw})
                : vr::Quaternion{0.0F, 0.0F, 0.0F, 1.0F};
        if (raw_pos_ok && raw_rot_ok) {
          if (auto adj_it = vr_state_->tracker_adjustments.find(loc.tracker_id());
              adj_it != vr_state_->tracker_adjustments.end()) {
            const auto& adj = adj_it->second;
            pos = pos + RotateVecByQuat(rot, {static_cast<float>(adj.x), static_cast<float>(adj.y),
                                              static_cast<float>(adj.z)});
            rot = MultiplyQuat(rot, EulerPitchYawRollToQuat(adj.pitch, adj.yaw, adj.roll));
          }
        }
        const bool final_ok = IsValidPoseVec3(pos.x, pos.y, pos.z) &&
                              IsValidQuat(rot.x, rot.y, rot.z, rot.w);
        dst.pose.pose_valid = (flags_ok && raw_pos_ok && raw_rot_ok && final_ok) ? 1U : 0U;
        if (final_ok) {
          dst.pose.pos[0] = pos.x;
          dst.pose.pos[1] = pos.y;
          dst.pose.pos[2] = pos.z;
          dst.pose.rot[0] = rot.x;
          dst.pose.rot[1] = rot.y;
          dst.pose.rot[2] = rot.z;
          dst.pose.rot[3] = rot.w;
        } else {
          dst.pose.pos[0] = 0.0F;
          dst.pose.pos[1] = 0.0F;
          dst.pose.pos[2] = 0.0F;
          dst.pose.rot[0] = 0.0F;
          dst.pose.rot[1] = 0.0F;
          dst.pose.rot[2] = 0.0F;
          dst.pose.rot[3] = 1.0F;
        }
        ++count;
      }
      vr_state_->tracking_snapshot.tracker_count = count;
      vr_state_->tracking_snapshot.timestamp_ns =
          (parsed->timestamp_ns() > 0) ? parsed->timestamp_ns()
                                       : (base::TimestampMs() * 1'000'000LL);
      ++vr_state_->tracking_snapshot.sequence;
      snap = vr_state_->tracking_snapshot;
      ipc = vr_state_->steamvr_ipc;
    }
    if (ipc) {
      (void)ipc->BroadcastTracking(snap);
    }
    return true;
  }

  return false;
}

void StreamingServiceDaemon::HandleSteamVrClientHello(const vr::SteamVrClientHello& hello) {
  OPENPICO_LOG_INFO("SteamVR driver connected (pid={}, abi={}, version='{}')", hello.pid,
                    hello.driver_abi_version, hello.driver_version);
  vr::SteamVrDisplayConfig cfg_to_send{};
  std::shared_ptr<vr::SteamVrIpcServer> ipc;
  ps_rpc::pico_connect::SteamVRState new_state = ps_rpc::pico_connect::kSteamVRStateConnected;
  bool state_changed = false;
  {
    std::lock_guard<std::mutex> vlock(vr_state_->mutex);
    if (vr_state_->steamvr_state == ps_rpc::pico_connect::kSteamVRStateUndef ||
        vr_state_->steamvr_state == ps_rpc::pico_connect::kSteamVRStateInstalled) {
      vr_state_->steamvr_state = ps_rpc::pico_connect::kSteamVRStateConnected;
      state_changed = true;
    }
    new_state = vr_state_->steamvr_state;
    cfg_to_send = vr_state_->display_config;
    ipc = vr_state_->steamvr_ipc;
  }
  if (ipc) {
    (void)ipc->BroadcastConfig(cfg_to_send);
  }
  if (state_changed && task_queue_ && task_queue_->IsRunning()) {
    std::weak_ptr<SharedState> weak_state = state_;
    task_queue_->Post([this, weak_state, new_state]() {
      auto st = weak_state.lock();
      if (!st) return;
      {
        std::lock_guard<std::mutex> lock(st->mutex);
        if (st->stopping) return;
      }
      EmitSteamVrStateEvent(new_state);
    });
  }
}

void StreamingServiceDaemon::HandleSteamVrHaptic(const vr::SteamVrHapticEvent& haptic) {
  if (!session_runtime_ || !session_runtime_->IsActive()) {
    return;
  }
  ps_rpc::ControllerVibrationEvent vib;
  vib.set_side_type(common::cvt::ToProto(haptic.side == 0U ? common::SideType::kLeft
                                                           : common::SideType::kRight));
  vib.set_amplitude(std::clamp(SanitizeFiniteFloat(haptic.amplitude), 0.0F, 1.0F));
  vib.set_duration(std::max(SanitizeFiniteFloat(haptic.duration_sec), 0.0F));
  vib.set_frequency(std::max(SanitizeFiniteFloat(haptic.frequency_hz), 0.0F));
  const auto res = session_runtime_->SendEventStreamProto(vib);
  if (!res.ok()) {
    OPENPICO_LOG_DEBUG("Failed to relay SteamVR haptic to HMD EventStream: {}", res.ToString());
  }
}

void StreamingServiceDaemon::HandleSteamVrEyeFrame(vr::ReceivedSteamVrEyeFrame&& frame) {
  std::shared_ptr<vr::SteamVrIpcServer> ipc;
  bool dpvr_direct_mode = false;
  {
    std::lock_guard<std::mutex> vlock(vr_state_->mutex);
    ipc = vr_state_->steamvr_ipc;
    dpvr_direct_mode = vr_state_->dpvr_direct_mode;
  }

  vr::SteamVrFrameAck ack{};
  ack.frame_index = frame.desc.frame_index;
  ack.predicted_display_time_ns =
      (frame.desc.timestamp_ns > 0) ? frame.desc.timestamp_ns : (base::TimestampMs() * 1'000'000LL);

  // In DP-VR direct-display mode, eye frames are presented directly over DisplayPort DSC
  // without NVENC/VA-API video encoding; acknowledge immediately so the driver never stalls.
  if (dpvr_direct_mode) {
    vr_dpvr_skipped_frames_.fetch_add(1U, std::memory_order_relaxed);
    ack.status = 0U;
    if (ipc) {
      (void)ipc->BroadcastFrameAck(ack);
    }
    return;
  }

  if (!session_runtime_ || !session_runtime_->IsMediaReady()) {
    ack.status = common::errors::service::kInvalidStreamingSession.Code();
    if (ipc) {
      (void)ipc->BroadcastFrameAck(ack);
    }
    return;
  }

  if (frame.desc.width == 0U || frame.desc.height == 0U) {
    ack.status = common::errors::service::kInvalidParam.Code();
    if (ipc) {
      (void)ipc->BroadcastFrameAck(ack);
    }
    return;
  }

  media::video::RawVideoSurface surface{};
  const char* storage_name = "BGRA";
  if (frame.desc.is_dmabuf != 0U && frame.fd.Valid()) {
    uint64_t required_bytes = 0U;
    if (!common::ComputeDesktopFrameLayout(frame.desc.width, frame.desc.height, frame.desc.stride,
                                           frame.desc.format, nullptr, &required_bytes) ||
        frame.desc.size_bytes < required_bytes ||
        frame.desc.size_bytes > common::kMaxShmPoolBytes) {
      ack.status = common::errors::service::kInvalidParam.Code();
      if (ipc) {
        (void)ipc->BroadcastFrameAck(ack);
      }
      return;
    }
    storage_name = "DMABUF";
    surface.storage = media::video::RawVideoSurface::Storage::kDmaBufFd;
    surface.dma_buf_fd = frame.fd.Get();
    surface.drm_modifier = frame.desc.drm_modifier;
    surface.drm_fourcc = frame.desc.format;
    surface.stride[0] = frame.desc.stride;
  } else if (!frame.cpu_pixels.empty()) {
    uint64_t bpp = 4ULL;
    surface.storage = ResolveSurfaceStorageFromFourcc(frame.desc.format, &bpp, &storage_name);
    uint32_t effective_stride = frame.desc.stride;
    if (effective_stride == 0U) {
      const uint64_t def_stride = static_cast<uint64_t>(frame.desc.width) * bpp;
      if (def_stride > std::numeric_limits<uint32_t>::max()) {
        ack.status = common::errors::service::kInvalidParam.Code();
        if (ipc) {
          (void)ipc->BroadcastFrameAck(ack);
        }
        return;
      }
      effective_stride = static_cast<uint32_t>(def_stride);
    }
    uint64_t required_bytes = 0U;
    if (!common::ComputeDesktopFrameLayout(frame.desc.width, frame.desc.height, effective_stride,
                                           frame.desc.format, nullptr, &required_bytes) ||
        frame.cpu_pixels.size() < required_bytes) {
      ack.status = common::errors::service::kInvalidParam.Code();
      if (ipc) {
        (void)ipc->BroadcastFrameAck(ack);
      }
      return;
    }
    surface.plane_data[0] = frame.cpu_pixels.data();
    surface.stride[0] = effective_stride;
    surface.drm_fourcc = frame.desc.format;
    if (surface.storage == media::video::RawVideoSurface::Storage::kCpuP010) {
      const size_t y_bytes = static_cast<size_t>(effective_stride) * frame.desc.height;
      surface.plane_data[1] = frame.cpu_pixels.data() + y_bytes;
      surface.stride[1] = effective_stride;
    }
  } else {
    ack.status = common::errors::service::kInvalidParam.Code();
    if (ipc) {
      (void)ipc->BroadcastFrameAck(ack);
    }
    return;
  }

  surface.width = frame.desc.width;
  surface.height = frame.desc.height;
  surface.timestamp_ns = ack.predicted_display_time_ns;
  surface.frame_index = frame.desc.frame_index;

  // Pre-allocated thread-local extension bundles avoid per-eye heap allocations at 180 Hz stereo.
  struct SteamVrHotScratch {
    common::VideoFrameExtensionList ext_no_gaze;
    common::VideoFrameExtensionLayerInfo* layer_no_gaze = nullptr;
    common::VideoFrameExtensionTimeStatics* time_no_gaze = nullptr;

    common::VideoFrameExtensionList ext_with_gaze;
    common::VideoFrameExtensionLayerInfo* layer_with_gaze = nullptr;
    common::VideoFrameExtensionTimeStatics* time_with_gaze = nullptr;
    common::VideoFrameExtensionGazePoint2D* gaze_ext = nullptr;

    SteamVrHotScratch() {
      auto l0 = std::make_unique<common::VideoFrameExtensionLayerInfo>();
      layer_no_gaze = l0.get();
      ext_no_gaze.Set(std::move(l0));
      auto t0 = std::make_unique<common::VideoFrameExtensionTimeStatics>();
      time_no_gaze = t0.get();
      ext_no_gaze.Set(std::move(t0));

      auto l1 = std::make_unique<common::VideoFrameExtensionLayerInfo>();
      layer_with_gaze = l1.get();
      ext_with_gaze.Set(std::move(l1));
      auto t1 = std::make_unique<common::VideoFrameExtensionTimeStatics>();
      time_with_gaze = t1.get();
      ext_with_gaze.Set(std::move(t1));
      auto g1 = std::make_unique<common::VideoFrameExtensionGazePoint2D>();
      gaze_ext = g1.get();
      ext_with_gaze.Set(std::move(g1));
    }
  };
  thread_local SteamVrHotScratch scratch;

  const bool has_gaze = (frame.desc.eye_gaze_valid != 0U);
  auto* layer_ext = has_gaze ? scratch.layer_with_gaze : scratch.layer_no_gaze;
  auto* time_ext = has_gaze ? scratch.time_with_gaze : scratch.time_no_gaze;

  layer_ext->layer_index = (frame.desc.eye == 1U) ? 1 : 0;
  layer_ext->pose.position = {
      SanitizeClampedFloat(frame.desc.pose.pos[0], -kMaxPoseCoordMeters, kMaxPoseCoordMeters),
      SanitizeClampedFloat(frame.desc.pose.pos[1], -kMaxPoseCoordMeters, kMaxPoseCoordMeters),
      SanitizeClampedFloat(frame.desc.pose.pos[2], -kMaxPoseCoordMeters, kMaxPoseCoordMeters),
  };
  const vr::Quaternion safe_rot = vr::NormalizeOrIdentity(
      {SanitizeFiniteFloat(frame.desc.pose.rot[0]), SanitizeFiniteFloat(frame.desc.pose.rot[1]),
       SanitizeFiniteFloat(frame.desc.pose.rot[2]),
       SanitizeFiniteFloat(frame.desc.pose.rot[3], 1.0F)});
  layer_ext->pose.orientation = {safe_rot.x, safe_rot.y, safe_rot.z, safe_rot.w};
  const auto& b = frame.desc.bounds[(frame.desc.eye == 1U) ? 1U : 0U];
  layer_ext->bounds = {
      .u_min = SanitizeUnitFloat(b.u_min, 0.0F),
      .u_max = SanitizeUnitFloat(b.u_max, 1.0F),
      .v_min = SanitizeUnitFloat(b.v_min, 0.0F),
      .v_max = SanitizeUnitFloat(b.v_max, 1.0F),
  };
  time_ext->pose_generated_timestamp_ns = ack.predicted_display_time_ns;
  time_ext->capture_start_timestamp_ns = ack.predicted_display_time_ns;
  if (has_gaze) {
    scratch.gaze_ext->x = SanitizeClampedFloat(frame.desc.eye_gaze_x, -1.0F, 1.0F);
    scratch.gaze_ext->y = SanitizeClampedFloat(frame.desc.eye_gaze_y, -1.0F, 1.0F);
  }

  const uint64_t rx_n = vr_eye_frame_rx_count_.fetch_add(1U, std::memory_order_relaxed);
  if (rx_n < 3U) {
    OPENPICO_LOG_INFO("SteamVR eye frame RX #{}: eye={} {}x{} frame={} storage={}", rx_n + 1U,
                      frame.desc.eye, frame.desc.width, frame.desc.height, frame.desc.frame_index,
                      storage_name);
  }

  std::string_view stream_target = "stereo_eye";
  if (frame.desc.eye == 0U) {
    stream_target = "left_eye";
  } else if (frame.desc.eye == 1U) {
    stream_target = "right_eye";
  }
  const common::Result sub_res = session_runtime_->SubmitVideoFrame(
      stream_target, surface, has_gaze ? scratch.ext_with_gaze : scratch.ext_no_gaze);
  ack.status = sub_res.ok() ? 0U : sub_res.code();
  if (ipc) {
    (void)ipc->BroadcastFrameAck(ack);
  }
}

}  // namespace openpico::server
