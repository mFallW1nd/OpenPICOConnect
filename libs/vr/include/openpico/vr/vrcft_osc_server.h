// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <variant>
#include <vector>

#include "ps_rpc/streaming/face_tracking.pb.h"

#include "openpico/base/unique_handle.h"
#include "openpico/common/result.h"
#include "openpico/vr/eye_tracking_processor.h"

namespace openpico::vr {

// -----------------------------------------------------------------------------
// Clean-Room OSC 1.0 Binary Wire Codec (Messages + #bundle)
// -----------------------------------------------------------------------------

using OscValue = std::variant<int32_t, float, bool, std::string>;

struct OscMessage {
  std::string address;
  std::vector<OscValue> arguments;

  friend bool operator==(const OscMessage&, const OscMessage&) = default;
};

struct OscBundle {
  // OSC 1.0 timetag 1ULL represents "immediately".
  uint64_t timetag = 1ULL;
  std::vector<OscMessage> messages;

  friend bool operator==(const OscBundle&, const OscBundle&) = default;
};

[[nodiscard]] common::StatusOr<std::vector<uint8_t>> EncodeOscMessage(const OscMessage& msg);
[[nodiscard]] common::StatusOr<OscMessage> DecodeOscMessage(std::span<const uint8_t> data);

[[nodiscard]] common::StatusOr<std::vector<uint8_t>> EncodeOscBundle(const OscBundle& bundle);
[[nodiscard]] common::StatusOr<OscBundle> DecodeOscBundle(std::span<const uint8_t> data);

// Decodes either a single OSC message or an OSC #bundle into a flat list of messages.
[[nodiscard]] common::StatusOr<std::vector<OscMessage>> DecodeOscPacket(
    std::span<const uint8_t> data);

// -----------------------------------------------------------------------------
// PICO 52-Blendshape + 20-Viseme -> VRCFaceTracking (Unified Expressions v2)
// -----------------------------------------------------------------------------

enum class PicoFaceBlendShape : size_t {
  kEyeLookDownLeft = 0,
  kNoseSneerLeft = 1,
  kEyeLookInLeft = 2,
  kBrowInnerUp = 3,
  kBrowDownRight = 4,
  kMouthClose = 5,
  kMouthLowerDownRight = 6,
  kJawOpen = 7,
  kMouthUpperUpRight = 8,
  kMouthShrugUpper = 9,
  kMouthFunnel = 10,
  kEyeLookInRight = 11,
  kEyeLookDownRight = 12,
  kNoseSneerRight = 13,
  kMouthRollUpper = 14,
  kJawRight = 15,
  kBrowDownLeft = 16,
  kMouthShrugLower = 17,
  kMouthRollLower = 18,
  kMouthSmileLeft = 19,
  kMouthPressLeft = 20,
  kMouthSmileRight = 21,
  kMouthPressRight = 22,
  kMouthDimpleRight = 23,
  kMouthLeft = 24,
  kJawForward = 25,
  kEyeSquintLeft = 26,
  kMouthFrownLeft = 27,
  kEyeBlinkLeft = 28,
  kCheekSquintLeft = 29,
  kBrowOuterUpLeft = 30,
  kEyeLookUpLeft = 31,
  kJawLeft = 32,
  kMouthStretchLeft = 33,
  kMouthPucker = 34,
  kEyeLookUpRight = 35,
  kBrowOuterUpRight = 36,
  kCheekSquintRight = 37,
  kEyeBlinkRight = 38,
  kMouthUpperUpLeft = 39,
  kMouthFrownRight = 40,
  kEyeSquintRight = 41,
  kMouthStretchRight = 42,
  kCheekPuff = 43,
  kEyeLookOutLeft = 44,
  kEyeLookOutRight = 45,
  kEyeWideLeft = 46,
  kEyeWideRight = 47,
  kMouthRight = 48,
  kMouthDimpleLeft = 49,
  kMouthLowerDownLeft = 50,
  kTongueOut = 51,
  kCount = 52,
};

inline constexpr size_t kPicoVisemeCount = 20U;

enum class VrcftParamId : size_t {
  kEyeLeftX = 0,
  kEyeRightX,
  kEyeY,
  kEyeLidLeft,
  kEyeLidRight,
  kEyeSquintLeft,
  kEyeSquintRight,
  kEyeDilation,
  kBrowInnerUp,
  kBrowDownLeft,
  kBrowDownRight,
  kBrowOuterUpLeft,
  kBrowOuterUpRight,
  kCheekPuff,
  kCheekPuffLeft,
  kCheekPuffRight,
  kCheekSquintLeft,
  kCheekSquintRight,
  kNoseSneerLeft,
  kNoseSneerRight,
  kJawOpen,
  kJawX,
  kJawForward,
  kMouthClosed,
  kMouthSmileLeft,
  kMouthSmileRight,
  kMouthFrownLeft,
  kMouthFrownRight,
  kMouthDimpleLeft,
  kMouthDimpleRight,
  kMouthStretchLeft,
  kMouthStretchRight,
  kMouthUpperUpLeft,
  kMouthUpperUpRight,
  kMouthLowerDownLeft,
  kMouthLowerDownRight,
  kMouthPressLeft,
  kMouthPressRight,
  kMouthShrugUpper,
  kMouthShrugLower,
  kMouthFunnel,
  kMouthPucker,
  kMouthRollUpper,
  kMouthRollLower,
  kMouthX,
  kTongueOut,
  kCount,
};

inline constexpr size_t kVrcftParamCount = static_cast<size_t>(VrcftParamId::kCount);

struct VrcftParamSpec {
  VrcftParamId id;
  std::string_view address;
  std::string_view name;
  std::string_view description;
  float min_value;
  float max_value;
};

[[nodiscard]] std::span<const VrcftParamSpec> VrcftParamCatalog() noexcept;

struct VrcftParameterFrame {
  std::array<float, kVrcftParamCount> values{};
  std::array<bool, kVrcftParamCount> valid{};
};

// Maps PICO facial simulation (52 ARKit blendshapes + 20 visemes) and eye tracking state into
// Unified Expressions v2 / VRChat OSC avatar parameters.
[[nodiscard]] VrcftParameterFrame MapPicoToVrcftParameters(
    const ps_rpc::FacialSimulationDataEvent* face, const EyeTrackingState* eye) noexcept;

// -----------------------------------------------------------------------------
// Built-In VRCFT Non-Blocking UDP OSC Sender + Loopback OSCQuery HTTP Responder
// -----------------------------------------------------------------------------

struct VrcftOscConfig {
  std::string target_host = "127.0.0.1";
  uint16_t target_port = 9000U;
  std::string oscquery_bind_host = "127.0.0.1";
  uint16_t oscquery_http_port = 0U;  // 0 -> kernel-assigned ephemeral port
  uint16_t local_osc_port = 9001U;   // Advertised in OSCQuery HOST_INFO
  std::string service_name = "OpenPICOConnect-VRCFT";
  float delta_epsilon = 0.005F;
  uint32_t max_send_hz = 60U;
  bool use_bundles = true;
  bool enable_oscquery_http = true;
};

struct VrcftOscStats {
  uint64_t packets_sent = 0U;
  uint64_t parameters_sent = 0U;
  uint64_t throttled_updates = 0U;
  uint64_t deduped_updates = 0U;
  uint64_t send_errors = 0U;
  uint64_t oscquery_requests = 0U;
};

class VrcftOscServer {
 public:
  explicit VrcftOscServer(VrcftOscConfig config = {});
  ~VrcftOscServer();

  VrcftOscServer(const VrcftOscServer&) = delete;
  VrcftOscServer& operator=(const VrcftOscServer&) = delete;

  [[nodiscard]] common::Result Start();
  void Stop();

  [[nodiscard]] bool IsRunning() const noexcept {
    return running_.load(std::memory_order_acquire);
  }
  [[nodiscard]] uint16_t OscQueryPort() const noexcept {
    return oscquery_actual_port_.load(std::memory_order_acquire);
  }
  [[nodiscard]] const VrcftOscConfig& Config() const noexcept { return config_; }
  [[nodiscard]] VrcftOscStats Stats() const noexcept;

  // Evaluates face/eye inputs, updates OSCQuery value snapshots, deduplicates unchanged values,
  // enforces max_send_hz throttling, and sends non-blocking UDP OSC packets/bundles.
  // Returns the number of parameters transmitted on this call.
  [[nodiscard]] size_t Update(
      const ps_rpc::FacialSimulationDataEvent* face, const EyeTrackingState* eye,
      std::chrono::steady_clock::time_point now = std::chrono::steady_clock::now(),
      bool force_flush = false);

  // Sends an arbitrary OSC message immediately over the non-blocking UDP socket.
  [[nodiscard]] common::Result SendRawMessage(const OscMessage& msg);

  // Builds OSCQuery JSON responses (used by loopback HTTP server and tests).
  [[nodiscard]] std::string BuildHostInfoJson() const;
  [[nodiscard]] std::string BuildNodeTreeJson(std::string_view path) const;

 private:
  void HttpWorkerLoop();
  void HandleHttpClient(int client_fd);
  void WakeHttpWorker() noexcept;
  bool SendUdpBytes(std::span<const uint8_t> bytes);

  VrcftOscConfig config_{};

  mutable std::mutex lifecycle_mutex_;
  mutable std::mutex state_mutex_;
  base::UniqueFd udp_fd_;
  std::array<uint8_t, 128> target_sockaddr_{};
  uint32_t target_sockaddr_len_ = 0U;

  VrcftParameterFrame latest_values_{};
  std::array<float, kVrcftParamCount> last_sent_values_{};
  std::array<bool, kVrcftParamCount> has_sent_param_{};
  bool has_last_send_time_ = false;
  std::chrono::steady_clock::time_point last_send_time_{};

  base::UniqueFd http_listen_fd_;
  base::UniqueFd http_wakeup_fd_;
  std::atomic<uint16_t> oscquery_actual_port_{0U};
  std::atomic<bool> running_{false};
  std::atomic<bool> stop_requested_{false};
  std::jthread http_worker_;

  std::atomic<uint64_t> packets_sent_{0U};
  std::atomic<uint64_t> parameters_sent_{0U};
  std::atomic<uint64_t> throttled_updates_{0U};
  std::atomic<uint64_t> deduped_updates_{0U};
  std::atomic<uint64_t> send_errors_{0U};
  std::atomic<uint64_t> oscquery_requests_{0U};
};

}  // namespace openpico::vr
