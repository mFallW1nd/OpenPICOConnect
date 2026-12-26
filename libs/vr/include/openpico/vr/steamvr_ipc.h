// SPDX-License-Identifier: Apache-2.0
#pragma once

#include <sys/types.h>

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <mutex>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <type_traits>
#include <unordered_map>
#include <vector>

#include "openpico/base/unique_handle.h"
#include "openpico/common/result.h"

namespace openpico::vr {

inline constexpr uint32_t kSteamVrIpcMagic = 0x50535652U;  // "PSVR"
inline constexpr uint16_t kSteamVrIpcVersion = 1U;
inline constexpr uint32_t kSteamVrDriverAbiVersion = 1U;
inline constexpr size_t kMaxSteamVrTrackers = 8U;
inline constexpr uint64_t kMaxSteamVrFrameBytes = 256ULL * 1024ULL * 1024ULL;

// Controller button bitmask shared between openpico-server and driver_openpico_linux.so.
inline constexpr uint32_t kVrButtonSystem = 1U << 0U;
inline constexpr uint32_t kVrButtonMenu = 1U << 1U;
inline constexpr uint32_t kVrButtonAX = 1U << 2U;
inline constexpr uint32_t kVrButtonBY = 1U << 3U;
inline constexpr uint32_t kVrButtonTriggerClick = 1U << 4U;
inline constexpr uint32_t kVrButtonGripClick = 1U << 5U;
inline constexpr uint32_t kVrButtonJoystickClick = 1U << 6U;
inline constexpr uint32_t kVrButtonJoystickTouch = 1U << 7U;

enum class SteamVrIpcMessageType : uint16_t {
  kClientHello = 1U,
  kServerConfig = 2U,
  kTrackingUpdate = 3U,
  kHapticEvent = 4U,
  kSubmitEyeFrame = 5U,
  kFrameAck = 6U,
};

struct SteamVrIpcHeader {
  uint32_t magic = kSteamVrIpcMagic;
  uint16_t version = kSteamVrIpcVersion;
  uint16_t type = 0U;
  uint32_t payload_bytes = 0U;
  uint32_t reserved = 0U;

  [[nodiscard]] constexpr bool IsValid() const noexcept {
    return magic == kSteamVrIpcMagic && version == kSteamVrIpcVersion;
  }
  [[nodiscard]] constexpr SteamVrIpcMessageType MessageType() const noexcept {
    return static_cast<SteamVrIpcMessageType>(type);
  }
};
static_assert(sizeof(SteamVrIpcHeader) == 16U);
static_assert(std::is_trivially_copyable_v<SteamVrIpcHeader>);

struct SteamVrClientHello {
  uint32_t driver_abi_version = kSteamVrDriverAbiVersion;
  uint32_t pid = 0U;
  char driver_version[32]{};
};
static_assert(std::is_trivially_copyable_v<SteamVrClientHello>);

struct SteamVrEyeFov {
  float left = -1.15F;
  float right = 1.05F;
  float top = -1.10F;
  float bottom = 1.10F;
};
static_assert(std::is_trivially_copyable_v<SteamVrEyeFov>);

struct SteamVrDisplayConfig {
  char model_name[64]{"PICO Space Pro"};
  char serial_number[64]{"OPENPICO-SWAN-0001"};
  uint32_t render_eye_width = 2800U;
  uint32_t render_eye_height = 2588U;
  float refresh_rate_hz = 90.0F;
  float ipd_meters = 0.064F;
  float seconds_from_vsync_to_photons = 0.011F;
  SteamVrEyeFov left_fov{-1.15F, 1.05F, -1.10F, 1.10F};
  SteamVrEyeFov right_fov{-1.05F, 1.15F, -1.10F, 1.10F};
};
static_assert(std::is_trivially_copyable_v<SteamVrDisplayConfig>);

struct SteamVrPoseSample {
  float pos[3]{0.0F, 1.6F, 0.0F};
  float rot[4]{0.0F, 0.0F, 0.0F, 1.0F};  // x, y, z, w
  float lin_vel[3]{0.0F, 0.0F, 0.0F};
  float ang_vel[3]{0.0F, 0.0F, 0.0F};
  uint8_t connected = 0U;
  uint8_t pose_valid = 0U;
  uint16_t reserved = 0U;
};
static_assert(std::is_trivially_copyable_v<SteamVrPoseSample>);

struct SteamVrControllerSample {
  SteamVrPoseSample pose{};
  uint32_t buttons_mask = 0U;
  float trigger_value = 0.0F;
  float grip_value = 0.0F;
  float joystick_x = 0.0F;
  float joystick_y = 0.0F;
  uint8_t battery_percent = 100U;
  uint8_t is_hand_emulated = 0U;
  uint16_t reserved = 0U;
};
static_assert(std::is_trivially_copyable_v<SteamVrControllerSample>);

struct SteamVrTrackerSample {
  uint32_t tracker_id = 0U;
  SteamVrPoseSample pose{};
};
static_assert(std::is_trivially_copyable_v<SteamVrTrackerSample>);

struct SteamVrTrackingSnapshot {
  int64_t timestamp_ns = 0;
  uint64_t sequence = 0ULL;
  SteamVrPoseSample hmd{};
  SteamVrControllerSample left_controller{};
  SteamVrControllerSample right_controller{};
  SteamVrControllerSample left_hand_emulation{};
  SteamVrControllerSample right_hand_emulation{};
  float eye_gaze_x = 0.0F;
  float eye_gaze_y = 0.0F;
  uint8_t eye_gaze_valid = 0U;
  uint8_t tracker_count = 0U;
  uint16_t reserved = 0U;
  SteamVrTrackerSample trackers[kMaxSteamVrTrackers]{};
};
static_assert(std::is_trivially_copyable_v<SteamVrTrackingSnapshot>);

struct SteamVrHapticEvent {
  uint8_t side = 0U;  // 0 = left, 1 = right
  uint8_t reserved[3]{0U, 0U, 0U};
  float amplitude = 0.0F;
  float duration_sec = 0.0F;
  float frequency_hz = 160.0F;
};
static_assert(std::is_trivially_copyable_v<SteamVrHapticEvent>);

struct SteamVrTextureBounds {
  float u_min = 0.0F;
  float v_min = 0.0F;
  float u_max = 1.0F;
  float v_max = 1.0F;
};
static_assert(std::is_trivially_copyable_v<SteamVrTextureBounds>);

struct SteamVrSubmittedFrameDesc {
  uint32_t frame_index = 0U;
  uint32_t eye = 2U;  // 0 = left, 1 = right, 2 = stereo
  uint32_t width = 0U;
  uint32_t height = 0U;
  uint32_t stride = 0U;
  uint32_t format = 0U;
  uint64_t drm_modifier = 0ULL;
  uint64_t size_bytes = 0ULL;
  int64_t timestamp_ns = 0;
  SteamVrPoseSample pose{};
  SteamVrTextureBounds bounds[2]{};
  float eye_gaze_x = 0.0F;
  float eye_gaze_y = 0.0F;
  uint8_t is_dmabuf = 0U;
  uint8_t eye_gaze_valid = 0U;
  uint16_t reserved = 0U;
};
static_assert(std::is_trivially_copyable_v<SteamVrSubmittedFrameDesc>);

struct SteamVrFrameAck {
  uint32_t frame_index = 0U;
  uint32_t status = 0U;
  int64_t predicted_display_time_ns = 0;
};
static_assert(std::is_trivially_copyable_v<SteamVrFrameAck>);

struct ReceivedSteamVrEyeFrame {
  SteamVrSubmittedFrameDesc desc{};
  base::UniqueFd fd;
  std::vector<uint8_t> cpu_pixels;  // Populated for sealed memfd CPU frames when verified
};

// Returns "<DefaultRuntimeDir()>/steamvr.sock" (fallback "/tmp/pico_connect_steamvr_<euid>.sock").
[[nodiscard]] std::string DefaultSteamVrSocketPath();

// Allocates a sealed memfd (F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL) populated with data.
[[nodiscard]] base::UniqueFd CreateSealedSteamVrMemfd(std::string_view name,
                                                      std::span<const uint8_t> data);

// -----------------------------------------------------------------------------
// Server-Side IPC Endpoint (hosted by openpico-server)
// -----------------------------------------------------------------------------

class SteamVrIpcServer {
 public:
  using ClientHelloCallback = std::function<void(const SteamVrClientHello&)>;
  using HapticCallback = std::function<void(const SteamVrHapticEvent&)>;
  using EyeFrameCallback = std::function<void(ReceivedSteamVrEyeFrame&&)>;

  explicit SteamVrIpcServer(std::string socket_path = {});
  ~SteamVrIpcServer();

  SteamVrIpcServer(const SteamVrIpcServer&) = delete;
  SteamVrIpcServer& operator=(const SteamVrIpcServer&) = delete;

  [[nodiscard]] const std::string& SocketPath() const noexcept { return socket_path_; }
  [[nodiscard]] bool IsRunning() const noexcept {
    return running_.load(std::memory_order_acquire);
  }
  [[nodiscard]] size_t ConnectedClientCount() const noexcept {
    return connected_clients_.load(std::memory_order_acquire);
  }
  [[nodiscard]] uint64_t RejectedPeers() const noexcept {
    return rejected_peers_.load(std::memory_order_acquire);
  }

  void SetExpectedPeerUidForTesting(uid_t uid) noexcept {
    expected_peer_uid_.store(uid, std::memory_order_release);
  }

  void SetClientHelloCallback(ClientHelloCallback cb);
  void SetHapticCallback(HapticCallback cb);
  void SetEyeFrameCallback(EyeFrameCallback cb);

  [[nodiscard]] common::Result Start();
  void Stop();

  // Broadcasts configuration, tracking poses, or frame acks to all connected driver peers.
  [[nodiscard]] size_t BroadcastConfig(const SteamVrDisplayConfig& config);
  [[nodiscard]] size_t BroadcastTracking(const SteamVrTrackingSnapshot& tracking);
  [[nodiscard]] size_t BroadcastFrameAck(const SteamVrFrameAck& ack);

 private:
  void WorkerLoop();
  void AcceptPendingClients();
  bool HandleClientReadable(int client_fd);
  size_t BroadcastPacket(SteamVrIpcMessageType type, std::span<const uint8_t> payload);
  void WakeWorker() noexcept;

  std::string socket_path_;
  std::mutex lifecycle_mutex_;
  std::mutex callback_mutex_;
  std::mutex clients_mutex_;

  ClientHelloCallback hello_cb_;
  HapticCallback haptic_cb_;
  EyeFrameCallback frame_cb_;

  base::UniqueFd listen_fd_;
  base::UniqueFd wakeup_fd_;
  bool bound_socket_ = false;
  std::unordered_map<int, base::UniqueFd> clients_;

  std::atomic<uid_t> expected_peer_uid_;
  std::atomic<bool> running_{false};
  std::atomic<bool> stop_requested_{false};
  std::atomic<size_t> connected_clients_{0U};
  std::atomic<uint64_t> rejected_peers_{0U};
  std::jthread worker_;
};

// -----------------------------------------------------------------------------
// Client-Side IPC Endpoint (used by driver_openpico_linux.so)
// -----------------------------------------------------------------------------

class SteamVrIpcClient {
 public:
  explicit SteamVrIpcClient(std::string socket_path = {});
  ~SteamVrIpcClient();

  SteamVrIpcClient(const SteamVrIpcClient&) = delete;
  SteamVrIpcClient& operator=(const SteamVrIpcClient&) = delete;

  [[nodiscard]] const std::string& SocketPath() const noexcept { return socket_path_; }
  [[nodiscard]] bool IsConnected() const noexcept;

  [[nodiscard]] bool Connect();
  void Disconnect();

  [[nodiscard]] bool SendHello(const SteamVrClientHello& hello);
  [[nodiscard]] bool SendHaptic(const SteamVrHapticEvent& haptic);
  [[nodiscard]] bool SubmitEyeFrame(const SteamVrSubmittedFrameDesc& desc, int optional_fd = -1);
  [[nodiscard]] bool SubmitCpuEyeFrame(const SteamVrSubmittedFrameDesc& desc,
                                       std::span<const uint8_t> pixels);

  // Drains pending server -> driver messages without blocking (timeout_ms == 0).
  // Returns number of messages processed, or -1 on disconnect/error.
  [[nodiscard]] int PollIncoming(int timeout_ms = 0);

  [[nodiscard]] bool HasConfig() const noexcept;
  [[nodiscard]] SteamVrDisplayConfig LatestConfig() const noexcept;
  [[nodiscard]] bool HasTracking() const noexcept;
  [[nodiscard]] SteamVrTrackingSnapshot LatestTracking() const noexcept;
  [[nodiscard]] SteamVrFrameAck LatestFrameAck() const noexcept;

 private:
  bool SendPacketLocked(SteamVrIpcMessageType type, std::span<const uint8_t> payload,
                        int optional_fd);

  std::string socket_path_;
  mutable std::mutex mutex_;
  base::UniqueFd sock_fd_;

  bool has_config_ = false;
  SteamVrDisplayConfig latest_config_{};
  bool has_tracking_ = false;
  SteamVrTrackingSnapshot latest_tracking_{};
  SteamVrFrameAck latest_ack_{};
};

}  // namespace openpico::vr
