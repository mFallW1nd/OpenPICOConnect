// SPDX-License-Identifier: Apache-2.0
#include "openpico/steamvr/openvr_driver_abi.h"

#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "openpico/base/unique_handle.h"
#include "openpico/vr/steamvr_ipc.h"

namespace openpico::steamvr {

namespace {

namespace abi = openpico::steamvr::abi;

constexpr const char* kDriverVersion = "2.0.0";
constexpr uint32_t kMaxSwapchainDim = 16384U;
constexpr size_t kMaxActiveSwapchains = 64U;
constexpr auto kReconnectBackoff = std::chrono::milliseconds(50);

float SanitizeFinite(float v, float fallback = 0.0F) noexcept {
  return std::isfinite(v) ? v : fallback;
}

float SanitizeClamp(float v, float lo, float hi, float fallback = 0.0F) noexcept {
  const float safe = std::isfinite(v) ? v : fallback;
  return std::clamp(safe, lo, hi);
}
constexpr const char* kInterfaceVersions[] = {
    abi::kIServerTrackedDeviceProviderVersion,
    abi::kITrackedDeviceServerDriverVersion,
    abi::kIVRDisplayComponentVersion,
    abi::kIVRDriverDirectModeComponentVersion,
    abi::kIVRDriverInputVersion,
    abi::kIVRPropertiesVersion,
    nullptr,
};

abi::DriverPose_t MakeDefaultPose(bool connected, bool valid) noexcept {
  abi::DriverPose_t pose{};
  pose.poseTimeOffset = 0.0;
  pose.qWorldFromDriverRotation = {1.0, 0.0, 0.0, 0.0};
  pose.qDriverFromHeadRotation = {1.0, 0.0, 0.0, 0.0};
  pose.qRotation = {1.0, 0.0, 0.0, 0.0};
  pose.vecPosition[0] = 0.0;
  pose.vecPosition[1] = 1.6;
  pose.vecPosition[2] = 0.0;
  pose.result = valid ? abi::TrackingResult_Running_OK : abi::TrackingResult_Uninitialized;
  pose.poseIsValid = valid;
  pose.willDriftInYaw = false;
  pose.shouldApplyHeadModel = false;
  pose.deviceIsConnected = connected;
  return pose;
}

abi::DriverPose_t ConvertPoseSample(const vr::SteamVrPoseSample& sample) noexcept {
  abi::DriverPose_t pose = MakeDefaultPose(sample.connected != 0U, sample.pose_valid != 0U);
  pose.vecPosition[0] = static_cast<double>(SanitizeFinite(sample.pos[0]));
  pose.vecPosition[1] = static_cast<double>(SanitizeFinite(sample.pos[1], 1.6F));
  pose.vecPosition[2] = static_cast<double>(SanitizeFinite(sample.pos[2]));

  const double qx = static_cast<double>(SanitizeFinite(sample.rot[0]));
  const double qy = static_cast<double>(SanitizeFinite(sample.rot[1]));
  const double qz = static_cast<double>(SanitizeFinite(sample.rot[2]));
  const double qw = static_cast<double>(SanitizeFinite(sample.rot[3], 1.0F));
  const double norm = std::sqrt(qx * qx + qy * qy + qz * qz + qw * qw);
  if (std::isfinite(norm) && norm > 1.0e-6) {
    pose.qRotation = {qw / norm, qx / norm, qy / norm, qz / norm};
  }

  pose.vecVelocity[0] = static_cast<double>(SanitizeFinite(sample.lin_vel[0]));
  pose.vecVelocity[1] = static_cast<double>(SanitizeFinite(sample.lin_vel[1]));
  pose.vecVelocity[2] = static_cast<double>(SanitizeFinite(sample.lin_vel[2]));
  pose.vecAngularVelocity[0] = static_cast<double>(SanitizeFinite(sample.ang_vel[0]));
  pose.vecAngularVelocity[1] = static_cast<double>(SanitizeFinite(sample.ang_vel[1]));
  pose.vecAngularVelocity[2] = static_cast<double>(SanitizeFinite(sample.ang_vel[2]));
  return pose;
}

abi::HmdMatrix34_t MakeEyeToHeadMatrix(float x_offset_meters) noexcept {
  abi::HmdMatrix34_t m{};
  m.m[0][0] = 1.0F;
  m.m[0][3] = x_offset_meters;
  m.m[1][1] = 1.0F;
  m.m[2][2] = 1.0F;
  return m;
}

std::string ResolveSocketPath() {
  if (const char* env_sock = std::getenv("OPENPICO_STEAMVR_SOCKET");
      env_sock != nullptr && env_sock[0] != '\0') {
    return std::string(env_sock);
  }
  return vr::DefaultSteamVrSocketPath();
}

// -----------------------------------------------------------------------------
// HMD Tracked Device + IVRDisplayComponent_002 + IVRDriverDirectModeComponent_009
// -----------------------------------------------------------------------------

class OpenPicoHmdDevice final : public abi::ITrackedDeviceServerDriver,
                                public abi::IVRDisplayComponent,
                                public abi::IVRDriverDirectModeComponent {
 public:
  OpenPicoHmdDevice(abi::IVRServerDriverHost* host, abi::IVRProperties* props,
                    vr::SteamVrIpcClient* ipc)
      : host_(host), props_(props), ipc_(ipc) {}

  ~OpenPicoHmdDevice() = default;

  abi::EVRInitError Activate(uint32_t unObjectId) override {
    std::lock_guard<std::mutex> lock(mutex_);
    object_id_ = unObjectId;
    if (props_ != nullptr) {
      container_ = props_->TrackedDeviceToPropertyContainer(unObjectId);
      ApplyConfigPropertiesLocked();
    }
    return abi::VRInitError_None;
  }

  void Deactivate() override {
    std::lock_guard<std::mutex> lock(mutex_);
    swapchains_.clear();
    handle_to_set_.clear();
    object_id_ = abi::kUnTrackedDeviceIndexInvalid;
    container_ = abi::kUlInvalidPropertyContainer;
  }

  void EnterStandby() override {}

  void* GetComponent(const char* pchComponentNameAndVersion) override {
    if (pchComponentNameAndVersion == nullptr) {
      return nullptr;
    }
    if (std::strcmp(pchComponentNameAndVersion, abi::kIVRDisplayComponentVersion) == 0) {
      return static_cast<abi::IVRDisplayComponent*>(this);
    }
    if (std::strcmp(pchComponentNameAndVersion, abi::kIVRDriverDirectModeComponentVersion) == 0) {
      return static_cast<abi::IVRDriverDirectModeComponent*>(this);
    }
    return nullptr;
  }

  void DebugRequest(const char*, char* pchResponseBuffer, uint32_t unResponseBufferSize) override {
    if (pchResponseBuffer != nullptr && unResponseBufferSize > 0U) {
      pchResponseBuffer[0] = '\0';
    }
  }

  abi::DriverPose_t GetPose() override {
    std::lock_guard<std::mutex> lock(mutex_);
    return current_pose_;
  }

  // IVRDisplayComponent_002
  void GetWindowBounds(int32_t* pnX, int32_t* pnY, uint32_t* pnWidth, uint32_t* pnHeight) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (pnX != nullptr) *pnX = 0;
    if (pnY != nullptr) *pnY = 0;
    if (pnWidth != nullptr) *pnWidth = config_.render_eye_width * 2U;
    if (pnHeight != nullptr) *pnHeight = config_.render_eye_height;
  }

  bool IsDisplayOnDesktop() override { return false; }
  bool IsDisplayRealDisplay() override { return false; }

  void GetRecommendedRenderTargetSize(uint32_t* pnWidth, uint32_t* pnHeight) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (pnWidth != nullptr) *pnWidth = config_.render_eye_width;
    if (pnHeight != nullptr) *pnHeight = config_.render_eye_height;
  }

  void GetEyeOutputViewport(abi::EVREye eEye, uint32_t* pnX, uint32_t* pnY, uint32_t* pnWidth,
                            uint32_t* pnHeight) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (pnX != nullptr) *pnX = (eEye == abi::Eye_Left) ? 0U : config_.render_eye_width;
    if (pnY != nullptr) *pnY = 0U;
    if (pnWidth != nullptr) *pnWidth = config_.render_eye_width;
    if (pnHeight != nullptr) *pnHeight = config_.render_eye_height;
  }

  void GetProjectionRaw(abi::EVREye eEye, float* pfLeft, float* pfRight, float* pfTop,
                        float* pfBottom) override {
    std::lock_guard<std::mutex> lock(mutex_);
    const vr::SteamVrEyeFov& fov = (eEye == abi::Eye_Left) ? config_.left_fov : config_.right_fov;
    if (pfLeft != nullptr) *pfLeft = fov.left;
    if (pfRight != nullptr) *pfRight = fov.right;
    if (pfTop != nullptr) *pfTop = fov.top;
    if (pfBottom != nullptr) *pfBottom = fov.bottom;
  }

  abi::DistortionCoordinates_t ComputeDistortion(abi::EVREye, float fU, float fV) override {
    abi::DistortionCoordinates_t coords{};
    coords.rfRed[0] = fU;
    coords.rfRed[1] = fV;
    coords.rfGreen[0] = fU;
    coords.rfGreen[1] = fV;
    coords.rfBlue[0] = fU;
    coords.rfBlue[1] = fV;
    return coords;
  }

  bool ComputeInverseDistortion(abi::HmdVector2_t* pResult, abi::EVREye, uint32_t, float fU,
                                float fV) override {
    if (pResult == nullptr) {
      return false;
    }
    pResult->v[0] = fU;
    pResult->v[1] = fV;
    return true;
  }

  // IVRDriverDirectModeComponent_009
  void CreateSwapTextureSet(uint32_t unPid, const abi::SwapTextureSetDesc_t* pDesc,
                            abi::SwapTextureSet_t* pOutSet) override {
    if (pDesc == nullptr || pOutSet == nullptr) {
      return;
    }
    *pOutSet = abi::SwapTextureSet_t{};
    if (pDesc->nWidth == 0U || pDesc->nHeight == 0U || pDesc->nWidth > kMaxSwapchainDim ||
        pDesc->nHeight > kMaxSwapchainDim) {
      return;
    }
    const uint64_t stride = static_cast<uint64_t>(pDesc->nWidth) * 4ULL;
    const uint64_t bytes = stride * static_cast<uint64_t>(pDesc->nHeight);
    if (bytes == 0ULL || bytes > vr::kMaxSteamVrFrameBytes) {
      return;
    }

    auto set = std::make_shared<SwapTextureSetRecord>();
    set->pid = unPid;
    set->width = pDesc->nWidth;
    set->height = pDesc->nHeight;
    set->stride = static_cast<uint32_t>(stride);
    set->format = pDesc->nFormat;
    set->size_bytes = bytes;

    for (size_t i = 0U; i < 3U; ++i) {
      base::UniqueFd memfd(::memfd_create("openpico-swapchain", MFD_CLOEXEC | MFD_ALLOW_SEALING));
      if (!memfd || ::ftruncate(memfd.Get(), static_cast<off_t>(bytes)) != 0 ||
          ::fcntl(memfd.Get(), F_ADD_SEALS, F_SEAL_SHRINK | F_SEAL_GROW | F_SEAL_SEAL) != 0) {
        return;
      }
      set->fds[i] = std::move(memfd);
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (swapchains_.size() >= kMaxActiveSwapchains) {
      return;
    }
    const uint64_t set_id = next_set_id_++;
    for (size_t i = 0U; i < 3U; ++i) {
      const abi::SharedTextureHandle_t handle = next_handle_++;
      set->handles[i] = handle;
      pOutSet->rSharedTextureHandles[i] = handle;
      handle_to_set_[handle] = {set_id, i};
    }
    pOutSet->unTextureFlags = 0U;
    swapchains_.emplace(set_id, std::move(set));
  }

  void DestroySwapTextureSet(abi::SharedTextureHandle_t sharedTextureHandle) override {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = handle_to_set_.find(sharedTextureHandle);
    if (it == handle_to_set_.end()) {
      return;
    }
    const uint64_t set_id = it->second.first;
    const auto set_it = swapchains_.find(set_id);
    if (set_it != swapchains_.end()) {
      for (const auto h : set_it->second->handles) {
        handle_to_set_.erase(h);
      }
      swapchains_.erase(set_it);
    }
  }

  void DestroyAllSwapTextureSets(uint32_t unPid) override {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<uint64_t> to_remove;
    for (const auto& [set_id, rec] : swapchains_) {
      if (rec->pid == unPid) {
        to_remove.push_back(set_id);
      }
    }
    for (const uint64_t set_id : to_remove) {
      const auto set_it = swapchains_.find(set_id);
      if (set_it != swapchains_.end()) {
        for (const auto h : set_it->second->handles) {
          handle_to_set_.erase(h);
        }
        swapchains_.erase(set_it);
      }
    }
  }

  void GetNextSwapTextureSetIndex(abi::SharedTextureHandle_t sharedTextureHandles[2],
                                  uint32_t (*pIndices)[2]) override {
    if (pIndices == nullptr) {
      return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    for (size_t eye = 0U; eye < 2U; ++eye) {
      const abi::SharedTextureHandle_t h =
          (sharedTextureHandles != nullptr) ? sharedTextureHandles[eye] : 0ULL;
      const auto it = handle_to_set_.find(h);
      if (it != handle_to_set_.end()) {
        auto& rec = swapchains_.at(it->second.first);
        (*pIndices)[eye] = rec->next_index;
        rec->next_index = (rec->next_index + 1U) % 3U;
      } else {
        (*pIndices)[eye] = 0U;
      }
    }
  }

  void SubmitLayer(const abi::SubmitLayerPerEye_t (&perEye)[2]) override {
    std::lock_guard<std::mutex> lock(mutex_);
    pending_layers_[0] = perEye[0];
    pending_layers_[1] = perEye[1];
    has_pending_layer_ = true;
  }

  void Present(abi::SharedTextureHandle_t) override {
    vr::SteamVrSubmittedFrameDesc desc[2]{};
    std::shared_ptr<SwapTextureSetRecord> pinned[2];
    int fds[2]{-1, -1};
    bool send_eye[2]{false, false};
    uint32_t submitted_count = 0U;

    {
      std::lock_guard<std::mutex> lock(mutex_);
      ++frame_index_;
      if (!has_pending_layer_) {
        ++dropped_frames_;
        return;
      }

      const int64_t now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                                 std::chrono::steady_clock::now().time_since_epoch())
                                 .count();
      for (size_t eye = 0U; eye < 2U; ++eye) {
        const auto h = pending_layers_[eye].hTexture;
        const auto it = handle_to_set_.find(h);
        if (it == handle_to_set_.end()) {
          continue;
        }
        const auto set_it = swapchains_.find(it->second.first);
        if (set_it == swapchains_.end() || !set_it->second) {
          continue;
        }
        const auto& rec = set_it->second;
        const size_t slot = it->second.second;
        if (slot >= rec->fds.size() || !rec->fds[slot].Valid()) {
          continue;
        }

        desc[eye].frame_index = frame_index_;
        desc[eye].eye = static_cast<uint32_t>(eye);
        desc[eye].width = rec->width;
        desc[eye].height = rec->height;
        desc[eye].stride = rec->stride;
        desc[eye].format = rec->format;
        desc[eye].size_bytes = rec->size_bytes;
        desc[eye].timestamp_ns = now_ns;
        desc[eye].pose = latest_hmd_sample_;
        desc[eye].bounds[0] = {pending_layers_[0].sBounds.uMin, pending_layers_[0].sBounds.vMin,
                               pending_layers_[0].sBounds.uMax, pending_layers_[0].sBounds.vMax};
        desc[eye].bounds[1] = {pending_layers_[1].sBounds.uMin, pending_layers_[1].sBounds.vMin,
                               pending_layers_[1].sBounds.uMax, pending_layers_[1].sBounds.vMax};
        desc[eye].eye_gaze_x = latest_eye_gaze_x_;
        desc[eye].eye_gaze_y = latest_eye_gaze_y_;
        desc[eye].eye_gaze_valid = latest_eye_gaze_valid_;
        desc[eye].is_dmabuf = 0U;
        pinned[eye] = rec;
        fds[eye] = rec->fds[slot].Get();
        send_eye[eye] = true;
      }
      has_pending_layer_ = false;
    }

    if (ipc_ != nullptr && ipc_->IsConnected()) {
      for (size_t eye = 0U; eye < 2U; ++eye) {
        if (send_eye[eye] && ipc_->SubmitEyeFrame(desc[eye], fds[eye])) {
          ++submitted_count;
        }
      }
    }

    std::lock_guard<std::mutex> lock(mutex_);
    if (submitted_count > 0U) {
      ++presented_frames_;
    } else {
      ++mis_presented_frames_;
    }
  }

  void PostPresent() override {}

  void GetFrameTiming(abi::DriverDirectMode_FrameTiming* pFrameTiming) override {
    if (pFrameTiming == nullptr) {
      return;
    }
    std::lock_guard<std::mutex> lock(mutex_);
    pFrameTiming->m_nNumFramePresents = presented_frames_;
    pFrameTiming->m_nNumMisPresented = mis_presented_frames_;
    pFrameTiming->m_nNumDroppedFrames = dropped_frames_;
    pFrameTiming->m_nReprojectionFlags = 0U;
  }

  void ApplyServerConfig(const vr::SteamVrDisplayConfig& raw_cfg) {
    vr::SteamVrDisplayConfig cfg = raw_cfg;
    cfg.render_eye_width = std::clamp(cfg.render_eye_width, 64U, kMaxSwapchainDim);
    cfg.render_eye_height = std::clamp(cfg.render_eye_height, 64U, kMaxSwapchainDim);
    cfg.refresh_rate_hz = SanitizeClamp(cfg.refresh_rate_hz, 30.0F, 240.0F, 90.0F);
    cfg.ipd_meters = SanitizeClamp(cfg.ipd_meters, 0.045F, 0.085F, 0.063F);
    cfg.seconds_from_vsync_to_photons =
        SanitizeClamp(cfg.seconds_from_vsync_to_photons, 0.0F, 0.1F, 0.011F);
    cfg.left_fov.left = SanitizeFinite(cfg.left_fov.left, -1.0F);
    cfg.left_fov.right = SanitizeFinite(cfg.left_fov.right, 1.0F);
    cfg.left_fov.top = SanitizeFinite(cfg.left_fov.top, 1.0F);
    cfg.left_fov.bottom = SanitizeFinite(cfg.left_fov.bottom, -1.0F);
    cfg.right_fov.left = SanitizeFinite(cfg.right_fov.left, -1.0F);
    cfg.right_fov.right = SanitizeFinite(cfg.right_fov.right, 1.0F);
    cfg.right_fov.top = SanitizeFinite(cfg.right_fov.top, 1.0F);
    cfg.right_fov.bottom = SanitizeFinite(cfg.right_fov.bottom, -1.0F);

    uint32_t obj_id = abi::kUnTrackedDeviceIndexInvalid;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      config_ = cfg;
      ApplyConfigPropertiesLocked();
      obj_id = object_id_;
    }
    if (host_ != nullptr && obj_id != abi::kUnTrackedDeviceIndexInvalid) {
      const float half_ipd = cfg.ipd_meters * 0.5F;
      host_->SetDisplayEyeToHead(obj_id, MakeEyeToHeadMatrix(-half_ipd),
                                 MakeEyeToHeadMatrix(half_ipd));
      const abi::HmdRect2_t left_rect{{cfg.left_fov.left, cfg.left_fov.top},
                                      {cfg.left_fov.right, cfg.left_fov.bottom}};
      const abi::HmdRect2_t right_rect{{cfg.right_fov.left, cfg.right_fov.top},
                                       {cfg.right_fov.right, cfg.right_fov.bottom}};
      host_->SetDisplayProjectionRaw(obj_id, left_rect, right_rect);
      host_->SetRecommendedRenderTargetSize(obj_id, cfg.render_eye_width, cfg.render_eye_height);
    }
  }

  void SetDisconnected() {
    abi::DriverPose_t pose = MakeDefaultPose(false, false);
    uint32_t obj_id = abi::kUnTrackedDeviceIndexInvalid;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      current_pose_ = pose;
      latest_hmd_sample_ = {};
      latest_eye_gaze_valid_ = 0U;
      obj_id = object_id_;
    }
    if (host_ != nullptr && obj_id != abi::kUnTrackedDeviceIndexInvalid) {
      host_->TrackedDevicePoseUpdated(obj_id, pose,
                                      static_cast<uint32_t>(sizeof(abi::DriverPose_t)));
    }
  }

  void UpdateTracking(const vr::SteamVrTrackingSnapshot& snap) {
    abi::DriverPose_t pose{};
    uint32_t obj_id = abi::kUnTrackedDeviceIndexInvalid;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      latest_hmd_sample_ = snap.hmd;
      latest_eye_gaze_x_ = SanitizeClamp(snap.eye_gaze_x, -1.0F, 1.0F);
      latest_eye_gaze_y_ = SanitizeClamp(snap.eye_gaze_y, -1.0F, 1.0F);
      latest_eye_gaze_valid_ = snap.eye_gaze_valid;
      current_pose_ = ConvertPoseSample(snap.hmd);
      pose = current_pose_;
      obj_id = object_id_;
    }
    if (host_ != nullptr && obj_id != abi::kUnTrackedDeviceIndexInvalid) {
      host_->TrackedDevicePoseUpdated(obj_id, pose,
                                      static_cast<uint32_t>(sizeof(abi::DriverPose_t)));
    }
  }

 private:
  struct SwapTextureSetRecord {
    uint32_t pid = 0U;
    uint32_t width = 0U;
    uint32_t height = 0U;
    uint32_t stride = 0U;
    uint32_t format = 0U;
    uint64_t size_bytes = 0ULL;
    uint32_t next_index = 0U;
    std::array<abi::SharedTextureHandle_t, 3> handles{};
    std::array<base::UniqueFd, 3> fds{};
  };

  void ApplyConfigPropertiesLocked() {
    if (props_ == nullptr || container_ == abi::kUlInvalidPropertyContainer) {
      return;
    }
    const abi::PropertyHelper ph(props_);
    (void)ph.SetString(container_, abi::Prop_TrackingSystemName_String, "openpico");
    (void)ph.SetString(container_, abi::Prop_ManufacturerName_String, "PICO");
    (void)ph.SetString(container_, abi::Prop_ModelNumber_String, config_.model_name);
    (void)ph.SetString(container_, abi::Prop_SerialNumber_String, config_.serial_number);
    (void)ph.SetFloat(container_, abi::Prop_DisplayFrequency_Float, config_.refresh_rate_hz);
    (void)ph.SetFloat(container_, abi::Prop_UserIpdMeters_Float, config_.ipd_meters);
    (void)ph.SetFloat(container_, abi::Prop_SecondsFromVsyncToPhotons_Float,
                      config_.seconds_from_vsync_to_photons);
    (void)ph.SetUint64(container_, abi::Prop_CurrentUniverseId_Uint64, 2ULL);
    (void)ph.SetBool(container_, abi::Prop_IsOnDesktop_Bool, false);
    (void)ph.SetBool(container_, abi::Prop_DriverDirectModeSendsVsyncEvents_Bool, true);
    (void)ph.SetBool(container_, abi::Prop_DisplaySupportsRuntimeFramerateAdjust_Bool, true);
  }

  abi::IVRServerDriverHost* host_ = nullptr;
  abi::IVRProperties* props_ = nullptr;
  vr::SteamVrIpcClient* ipc_ = nullptr;

  std::mutex mutex_;
  uint32_t object_id_ = abi::kUnTrackedDeviceIndexInvalid;
  abi::PropertyContainerHandle_t container_ = abi::kUlInvalidPropertyContainer;
  vr::SteamVrDisplayConfig config_{};
  vr::SteamVrPoseSample latest_hmd_sample_{};
  float latest_eye_gaze_x_ = 0.0F;
  float latest_eye_gaze_y_ = 0.0F;
  uint8_t latest_eye_gaze_valid_ = 0U;
  abi::DriverPose_t current_pose_ = MakeDefaultPose(true, false);

  uint64_t next_set_id_ = 1ULL;
  abi::SharedTextureHandle_t next_handle_ = 100ULL;
  std::unordered_map<uint64_t, std::shared_ptr<SwapTextureSetRecord>> swapchains_;
  std::unordered_map<abi::SharedTextureHandle_t, std::pair<uint64_t, size_t>> handle_to_set_;

  std::array<abi::SubmitLayerPerEye_t, 2> pending_layers_{};
  bool has_pending_layer_ = false;
  uint32_t frame_index_ = 0U;
  uint32_t presented_frames_ = 0U;
  uint32_t mis_presented_frames_ = 0U;
  uint32_t dropped_frames_ = 0U;
};

// -----------------------------------------------------------------------------
// 6DoF Controller Device + Seamless Bare-Hand Emulation Fallback + Haptics
// -----------------------------------------------------------------------------

class OpenPicoControllerDevice final : public abi::ITrackedDeviceServerDriver {
 public:
  OpenPicoControllerDevice(bool is_left, abi::IVRServerDriverHost* host, abi::IVRProperties* props,
                           abi::IVRDriverInput* input)
      : is_left_(is_left), host_(host), props_(props), input_(input) {}

  ~OpenPicoControllerDevice() = default;

  abi::EVRInitError Activate(uint32_t unObjectId) override {
    std::lock_guard<std::mutex> lock(mutex_);
    object_id_ = unObjectId;
    if (props_ != nullptr) {
      container_ = props_->TrackedDeviceToPropertyContainer(unObjectId);
      const abi::PropertyHelper ph(props_);
      (void)ph.SetString(container_, abi::Prop_TrackingSystemName_String, "openpico");
      (void)ph.SetString(container_, abi::Prop_ManufacturerName_String, "PICO");
      (void)ph.SetString(container_, abi::Prop_ModelNumber_String,
                         is_left_ ? "PICO Controller Left" : "PICO Controller Right");
      (void)ph.SetString(container_, abi::Prop_SerialNumber_String,
                         is_left_ ? "OPENPICO-CTRL-L" : "OPENPICO-CTRL-R");
      (void)ph.SetString(container_, abi::Prop_InputProfilePath_String,
                         "{openpico}/input/pico_controller_profile.json");
      (void)ph.SetString(container_, abi::Prop_ControllerType_String, "pico_controller");
      (void)ph.SetInt32(container_, abi::Prop_ControllerRoleHint_Int32,
                        is_left_ ? static_cast<int32_t>(abi::TrackedControllerRole_LeftHand)
                                 : static_cast<int32_t>(abi::TrackedControllerRole_RightHand));
      (void)ph.SetBool(container_, abi::Prop_DeviceProvidesBatteryStatus_Bool, true);
      (void)ph.SetFloat(container_, abi::Prop_DeviceBatteryPercentage_Float, 1.0F);
    }

    if (input_ != nullptr && container_ != abi::kUlInvalidPropertyContainer) {
      (void)input_->CreateBooleanComponent(container_, "/input/system/click", &comp_system_);
      (void)input_->CreateBooleanComponent(container_, "/input/application_menu/click",
                                           &comp_menu_);
      (void)input_->CreateBooleanComponent(
          container_, is_left_ ? "/input/x/click" : "/input/a/click", &comp_ax_);
      (void)input_->CreateBooleanComponent(
          container_, is_left_ ? "/input/y/click" : "/input/b/click", &comp_by_);
      (void)input_->CreateBooleanComponent(container_, "/input/trigger/click",
                                           &comp_trigger_click_);
      (void)input_->CreateScalarComponent(container_, "/input/trigger/value", &comp_trigger_value_,
                                          abi::VRScalarType_Absolute,
                                          abi::VRScalarUnits_NormalizedOneSided);
      (void)input_->CreateBooleanComponent(container_, "/input/grip/click", &comp_grip_click_);
      (void)input_->CreateScalarComponent(container_, "/input/grip/value", &comp_grip_value_,
                                          abi::VRScalarType_Absolute,
                                          abi::VRScalarUnits_NormalizedOneSided);
      (void)input_->CreateBooleanComponent(container_, "/input/joystick/click",
                                           &comp_joy_click_);
      (void)input_->CreateBooleanComponent(container_, "/input/joystick/touch",
                                           &comp_joy_touch_);
      (void)input_->CreateScalarComponent(container_, "/input/joystick/x", &comp_joy_x_,
                                          abi::VRScalarType_Absolute,
                                          abi::VRScalarUnits_NormalizedTwoSided);
      (void)input_->CreateScalarComponent(container_, "/input/joystick/y", &comp_joy_y_,
                                          abi::VRScalarType_Absolute,
                                          abi::VRScalarUnits_NormalizedTwoSided);
      (void)input_->CreateHapticComponent(container_, "/output/haptic", &comp_haptic_);
    }

    return abi::VRInitError_None;
  }

  void Deactivate() override {
    std::lock_guard<std::mutex> lock(mutex_);
    object_id_ = abi::kUnTrackedDeviceIndexInvalid;
    container_ = abi::kUlInvalidPropertyContainer;
    comp_system_ = abi::kUlInvalidInputComponentHandle;
    comp_menu_ = abi::kUlInvalidInputComponentHandle;
    comp_ax_ = abi::kUlInvalidInputComponentHandle;
    comp_by_ = abi::kUlInvalidInputComponentHandle;
    comp_trigger_click_ = abi::kUlInvalidInputComponentHandle;
    comp_trigger_value_ = abi::kUlInvalidInputComponentHandle;
    comp_grip_click_ = abi::kUlInvalidInputComponentHandle;
    comp_grip_value_ = abi::kUlInvalidInputComponentHandle;
    comp_joy_click_ = abi::kUlInvalidInputComponentHandle;
    comp_joy_touch_ = abi::kUlInvalidInputComponentHandle;
    comp_joy_x_ = abi::kUlInvalidInputComponentHandle;
    comp_joy_y_ = abi::kUlInvalidInputComponentHandle;
    comp_haptic_ = abi::kUlInvalidInputComponentHandle;
  }

  void EnterStandby() override {}
  void* GetComponent(const char*) override { return nullptr; }

  void DebugRequest(const char*, char* pchResponseBuffer, uint32_t unResponseBufferSize) override {
    if (pchResponseBuffer != nullptr && unResponseBufferSize > 0U) {
      pchResponseBuffer[0] = '\0';
    }
  }

  abi::DriverPose_t GetPose() override {
    std::lock_guard<std::mutex> lock(mutex_);
    return current_pose_;
  }

  [[nodiscard]] bool MatchesHapticTarget(uint64_t container_handle,
                                         uint64_t component_handle) const noexcept {
    std::lock_guard<std::mutex> lock(mutex_);
    if (component_handle != 0ULL && component_handle == comp_haptic_) {
      return true;
    }
    return container_handle != 0ULL && container_handle == container_;
  }

  void SetDisconnected() {
    const abi::DriverPose_t pose = MakeDefaultPose(false, false);
    uint32_t obj_id = abi::kUnTrackedDeviceIndexInvalid;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      current_pose_ = pose;
      obj_id = object_id_;
    }
    if (host_ != nullptr && obj_id != abi::kUnTrackedDeviceIndexInvalid) {
      host_->TrackedDevicePoseUpdated(obj_id, pose,
                                      static_cast<uint32_t>(sizeof(abi::DriverPose_t)));
    }
  }

  void UpdateFromTracking(const vr::SteamVrControllerSample& controller,
                          const vr::SteamVrControllerSample& hand_fallback) {
    // Seamless physical controller <-> bare-hand gesture fallback.
    const vr::SteamVrControllerSample& active =
        (controller.pose.connected != 0U) ? controller : hand_fallback;

    const abi::DriverPose_t pose = ConvertPoseSample(active.pose);
    uint32_t obj_id = abi::kUnTrackedDeviceIndexInvalid;
    abi::PropertyContainerHandle_t container = abi::kUlInvalidPropertyContainer;
    abi::VRInputComponentHandle_t c_system = abi::kUlInvalidInputComponentHandle;
    abi::VRInputComponentHandle_t c_menu = abi::kUlInvalidInputComponentHandle;
    abi::VRInputComponentHandle_t c_ax = abi::kUlInvalidInputComponentHandle;
    abi::VRInputComponentHandle_t c_by = abi::kUlInvalidInputComponentHandle;
    abi::VRInputComponentHandle_t c_trig_click = abi::kUlInvalidInputComponentHandle;
    abi::VRInputComponentHandle_t c_trig_val = abi::kUlInvalidInputComponentHandle;
    abi::VRInputComponentHandle_t c_grip_click = abi::kUlInvalidInputComponentHandle;
    abi::VRInputComponentHandle_t c_grip_val = abi::kUlInvalidInputComponentHandle;
    abi::VRInputComponentHandle_t c_joy_click = abi::kUlInvalidInputComponentHandle;
    abi::VRInputComponentHandle_t c_joy_touch = abi::kUlInvalidInputComponentHandle;
    abi::VRInputComponentHandle_t c_joy_x = abi::kUlInvalidInputComponentHandle;
    abi::VRInputComponentHandle_t c_joy_y = abi::kUlInvalidInputComponentHandle;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      current_pose_ = pose;
      obj_id = object_id_;
      container = container_;
      c_system = comp_system_;
      c_menu = comp_menu_;
      c_ax = comp_ax_;
      c_by = comp_by_;
      c_trig_click = comp_trigger_click_;
      c_trig_val = comp_trigger_value_;
      c_grip_click = comp_grip_click_;
      c_grip_val = comp_grip_value_;
      c_joy_click = comp_joy_click_;
      c_joy_touch = comp_joy_touch_;
      c_joy_x = comp_joy_x_;
      c_joy_y = comp_joy_y_;
    }

    if (host_ != nullptr && obj_id != abi::kUnTrackedDeviceIndexInvalid) {
      host_->TrackedDevicePoseUpdated(obj_id, pose,
                                      static_cast<uint32_t>(sizeof(abi::DriverPose_t)));
    }

    if (props_ != nullptr && container != abi::kUlInvalidPropertyContainer) {
      const float batt =
          std::clamp(static_cast<float>(active.battery_percent) / 100.0F, 0.0F, 1.0F);
      const abi::PropertyHelper ph(props_);
      (void)ph.SetFloat(container, abi::Prop_DeviceBatteryPercentage_Float, batt);
    }

    if (input_ != nullptr && container != abi::kUlInvalidPropertyContainer) {
      const uint32_t m = active.buttons_mask;
      (void)input_->UpdateBooleanComponent(c_system, (m & vr::kVrButtonSystem) != 0U, 0.0);
      (void)input_->UpdateBooleanComponent(c_menu, (m & vr::kVrButtonMenu) != 0U, 0.0);
      (void)input_->UpdateBooleanComponent(c_ax, (m & vr::kVrButtonAX) != 0U, 0.0);
      (void)input_->UpdateBooleanComponent(c_by, (m & vr::kVrButtonBY) != 0U, 0.0);
      (void)input_->UpdateBooleanComponent(c_trig_click, (m & vr::kVrButtonTriggerClick) != 0U,
                                           0.0);
      (void)input_->UpdateScalarComponent(c_trig_val, SanitizeClamp(active.trigger_value, 0.0F,
                                                                    1.0F),
                                          0.0);
      (void)input_->UpdateBooleanComponent(c_grip_click, (m & vr::kVrButtonGripClick) != 0U, 0.0);
      (void)input_->UpdateScalarComponent(c_grip_val, SanitizeClamp(active.grip_value, 0.0F, 1.0F),
                                          0.0);
      (void)input_->UpdateBooleanComponent(c_joy_click, (m & vr::kVrButtonJoystickClick) != 0U,
                                           0.0);
      (void)input_->UpdateBooleanComponent(c_joy_touch, (m & vr::kVrButtonJoystickTouch) != 0U,
                                           0.0);
      (void)input_->UpdateScalarComponent(c_joy_x, SanitizeClamp(active.joystick_x, -1.0F, 1.0F),
                                          0.0);
      (void)input_->UpdateScalarComponent(c_joy_y, SanitizeClamp(active.joystick_y, -1.0F, 1.0F),
                                          0.0);
    }
  }

 private:
  bool is_left_ = true;
  abi::IVRServerDriverHost* host_ = nullptr;
  abi::IVRProperties* props_ = nullptr;
  abi::IVRDriverInput* input_ = nullptr;

  mutable std::mutex mutex_;
  uint32_t object_id_ = abi::kUnTrackedDeviceIndexInvalid;
  abi::PropertyContainerHandle_t container_ = abi::kUlInvalidPropertyContainer;
  abi::DriverPose_t current_pose_ = MakeDefaultPose(false, false);

  abi::VRInputComponentHandle_t comp_system_ = abi::kUlInvalidInputComponentHandle;
  abi::VRInputComponentHandle_t comp_menu_ = abi::kUlInvalidInputComponentHandle;
  abi::VRInputComponentHandle_t comp_ax_ = abi::kUlInvalidInputComponentHandle;
  abi::VRInputComponentHandle_t comp_by_ = abi::kUlInvalidInputComponentHandle;
  abi::VRInputComponentHandle_t comp_trigger_click_ = abi::kUlInvalidInputComponentHandle;
  abi::VRInputComponentHandle_t comp_trigger_value_ = abi::kUlInvalidInputComponentHandle;
  abi::VRInputComponentHandle_t comp_grip_click_ = abi::kUlInvalidInputComponentHandle;
  abi::VRInputComponentHandle_t comp_grip_value_ = abi::kUlInvalidInputComponentHandle;
  abi::VRInputComponentHandle_t comp_joy_click_ = abi::kUlInvalidInputComponentHandle;
  abi::VRInputComponentHandle_t comp_joy_touch_ = abi::kUlInvalidInputComponentHandle;
  abi::VRInputComponentHandle_t comp_joy_x_ = abi::kUlInvalidInputComponentHandle;
  abi::VRInputComponentHandle_t comp_joy_y_ = abi::kUlInvalidInputComponentHandle;
  abi::VRInputComponentHandle_t comp_haptic_ = abi::kUlInvalidInputComponentHandle;
};

// -----------------------------------------------------------------------------
// IServerTrackedDeviceProvider_004 Implementation
// -----------------------------------------------------------------------------

class OpenPicoServerProvider final : public abi::IServerTrackedDeviceProvider {
 public:
  OpenPicoServerProvider() = default;
  ~OpenPicoServerProvider() { Cleanup(); }

  abi::EVRInitError Init(abi::IVRDriverContext* pDriverContext) override {
    std::lock_guard<std::mutex> lock(provider_mutex_);
    CleanupLocked();
    if (pDriverContext == nullptr) {
      return abi::VRInitError_Driver_Failed;
    }

    abi::EVRInitError err = abi::VRInitError_None;
    host_ = static_cast<abi::IVRServerDriverHost*>(
        pDriverContext->GetGenericInterface(abi::kIVRServerDriverHostVersion, &err));
    if (host_ == nullptr) {
      return (err != abi::VRInitError_None) ? err : abi::VRInitError_Init_InterfaceNotFound;
    }

    props_ = static_cast<abi::IVRProperties*>(
        pDriverContext->GetGenericInterface(abi::kIVRPropertiesVersion, nullptr));
    input_ = static_cast<abi::IVRDriverInput*>(
        pDriverContext->GetGenericInterface(abi::kIVRDriverInputVersion, nullptr));
    log_ = static_cast<abi::IVRDriverLog*>(
        pDriverContext->GetGenericInterface(abi::kIVRDriverLogVersion, nullptr));

    ipc_ = std::make_unique<vr::SteamVrIpcClient>(ResolveSocketPath());
    TryConnectAndGreetLocked(/*bypass_backoff=*/true);

    hmd_ = std::make_unique<OpenPicoHmdDevice>(host_, props_, ipc_.get());
    left_ctrl_ = std::make_unique<OpenPicoControllerDevice>(true, host_, props_, input_);
    right_ctrl_ = std::make_unique<OpenPicoControllerDevice>(false, host_, props_, input_);

    if (!host_->TrackedDeviceAdded("OPENPICO-SWAN-0001", abi::TrackedDeviceClass_HMD, hmd_.get())) {
      LogMessage("OpenPICOConnect: TrackedDeviceAdded failed for HMD");
      CleanupLocked();
      return abi::VRInitError_Driver_Failed;
    }
    (void)host_->TrackedDeviceAdded("OPENPICO-CTRL-L", abi::TrackedDeviceClass_Controller,
                                    left_ctrl_.get());
    (void)host_->TrackedDeviceAdded("OPENPICO-CTRL-R", abi::TrackedDeviceClass_Controller,
                                    right_ctrl_.get());

    applied_config_ = false;
    last_tracking_seq_ = 0ULL;
    LogMessage("OpenPICOConnect SteamVR Linux Direct-Mode driver initialized");
    return abi::VRInitError_None;
  }

  void Cleanup() override {
    std::lock_guard<std::mutex> lock(provider_mutex_);
    CleanupLocked();
  }

  const char* const* GetInterfaceVersions() override { return kInterfaceVersions; }

  void RunFrame() override {
    std::lock_guard<std::mutex> lock(provider_mutex_);
    if (ipc_ != nullptr) {
      if (!ipc_->IsConnected()) {
        if (was_connected_) {
          HandleDaemonDisconnectLocked();
        }
        TryConnectAndGreetLocked(/*bypass_backoff=*/false);
      }
      if (ipc_->IsConnected()) {
        (void)ipc_->PollIncoming(0);
        if (!ipc_->IsConnected()) {
          HandleDaemonDisconnectLocked();
        } else {
          if (ipc_->HasConfig()) {
            const vr::SteamVrDisplayConfig cfg = ipc_->LatestConfig();
            if (!applied_config_ || std::memcmp(&cfg, &last_config_, sizeof(cfg)) != 0) {
              last_config_ = cfg;
              applied_config_ = true;
              if (hmd_ != nullptr) {
                hmd_->ApplyServerConfig(cfg);
              }
            }
          }
          if (ipc_->HasTracking()) {
            const vr::SteamVrTrackingSnapshot snap = ipc_->LatestTracking();
            if (snap.sequence != last_tracking_seq_ || snap.sequence == 0ULL) {
              last_tracking_seq_ = snap.sequence;
              if (hmd_ != nullptr) {
                hmd_->UpdateTracking(snap);
              }
              if (left_ctrl_ != nullptr) {
                left_ctrl_->UpdateFromTracking(snap.left_controller, snap.left_hand_emulation);
              }
              if (right_ctrl_ != nullptr) {
                right_ctrl_->UpdateFromTracking(snap.right_controller, snap.right_hand_emulation);
              }
            }
          }
        }
      }
    }

    // Drain SteamVR host events and relay controller haptic vibration events to openpico-server.
    if (host_ != nullptr) {
      abi::VREvent_t ev{};
      while (host_->PollNextEvent(&ev, static_cast<uint32_t>(sizeof(ev)))) {
        if (ev.eventType == abi::VREvent_Input_HapticVibration && ipc_ != nullptr &&
            ipc_->IsConnected()) {
          const auto& vib = ev.data.hapticVibration;
          vr::SteamVrHapticEvent out{};
          bool matched = false;
          if (left_ctrl_ != nullptr &&
              left_ctrl_->MatchesHapticTarget(vib.containerHandle, vib.componentHandle)) {
            out.side = 0U;
            matched = true;
          } else if (right_ctrl_ != nullptr &&
                     right_ctrl_->MatchesHapticTarget(vib.containerHandle, vib.componentHandle)) {
            out.side = 1U;
            matched = true;
          }
          if (matched) {
            out.amplitude = SanitizeClamp(vib.fAmplitude, 0.0F, 1.0F);
            out.duration_sec = SanitizeClamp(vib.fDurationSeconds, 0.0F, 10.0F);
            out.frequency_hz = SanitizeClamp(vib.fFrequency, 0.0F, 2000.0F);
            if (!ipc_->SendHaptic(out) && !ipc_->IsConnected()) {
              HandleDaemonDisconnectLocked();
            }
          }
        }
      }
    }
  }

  bool ShouldBlockStandbyMode() override { return false; }
  void EnterStandby() override {}
  void LeaveStandby() override {}

 private:
  void CleanupLocked() {
    if (ipc_ != nullptr) {
      ipc_->Disconnect();
    }
    if (right_ctrl_ != nullptr) {
      right_ctrl_->Deactivate();
    }
    if (left_ctrl_ != nullptr) {
      left_ctrl_->Deactivate();
    }
    if (hmd_ != nullptr) {
      hmd_->Deactivate();
    }
    right_ctrl_.reset();
    left_ctrl_.reset();
    hmd_.reset();
    ipc_.reset();
    host_ = nullptr;
    props_ = nullptr;
    input_ = nullptr;
    log_ = nullptr;
    applied_config_ = false;
    was_connected_ = false;
    has_connect_attempt_ = false;
    last_tracking_seq_ = 0ULL;
  }

  void HandleDaemonDisconnectLocked() {
    was_connected_ = false;
    applied_config_ = false;
    last_tracking_seq_ = 0ULL;
    if (hmd_ != nullptr) {
      hmd_->SetDisconnected();
    }
    if (left_ctrl_ != nullptr) {
      left_ctrl_->SetDisconnected();
    }
    if (right_ctrl_ != nullptr) {
      right_ctrl_->SetDisconnected();
    }
    LogMessage("OpenPICOConnect: daemon IPC disconnected; awaiting reconnect");
  }

  void TryConnectAndGreetLocked(bool bypass_backoff) {
    if (ipc_ == nullptr) {
      return;
    }
    const auto now = std::chrono::steady_clock::now();
    if (!bypass_backoff && has_connect_attempt_ &&
        (now - last_connect_attempt_) < kReconnectBackoff) {
      return;
    }
    has_connect_attempt_ = true;
    last_connect_attempt_ = now;
    if (!ipc_->Connect()) {
      return;
    }
    was_connected_ = true;
    vr::SteamVrClientHello hello{};
    hello.driver_abi_version = vr::kSteamVrDriverAbiVersion;
    hello.pid = static_cast<uint32_t>(::getpid());
    std::strncpy(hello.driver_version, kDriverVersion, sizeof(hello.driver_version) - 1U);
    (void)ipc_->SendHello(hello);
  }

  void LogMessage(const char* msg) {
    if (log_ != nullptr && msg != nullptr) {
      log_->Log(msg);
    }
  }

  std::mutex provider_mutex_;
  abi::IVRServerDriverHost* host_ = nullptr;
  abi::IVRProperties* props_ = nullptr;
  abi::IVRDriverInput* input_ = nullptr;
  abi::IVRDriverLog* log_ = nullptr;

  std::unique_ptr<vr::SteamVrIpcClient> ipc_;
  std::unique_ptr<OpenPicoHmdDevice> hmd_;
  std::unique_ptr<OpenPicoControllerDevice> left_ctrl_;
  std::unique_ptr<OpenPicoControllerDevice> right_ctrl_;

  bool applied_config_ = false;
  bool was_connected_ = false;
  bool has_connect_attempt_ = false;
  std::chrono::steady_clock::time_point last_connect_attempt_{};
  vr::SteamVrDisplayConfig last_config_{};
  uint64_t last_tracking_seq_ = 0ULL;
};

OpenPicoServerProvider& GetProviderSingleton() {
  static OpenPicoServerProvider provider;
  return provider;
}

}  // namespace

}  // namespace openpico::steamvr

extern "C" {

OPENPICO_STEAMVR_EXPORT void* HmdDriverFactory(const char* pInterfaceName, int* pReturnCode) {
  namespace abi = openpico::steamvr::abi;
  if (pInterfaceName != nullptr &&
      std::strcmp(pInterfaceName, abi::kIServerTrackedDeviceProviderVersion) == 0) {
    if (pReturnCode != nullptr) {
      *pReturnCode = static_cast<int>(abi::VRInitError_None);
    }
    return static_cast<abi::IServerTrackedDeviceProvider*>(
        &openpico::steamvr::GetProviderSingleton());
  }
  if (pReturnCode != nullptr) {
    *pReturnCode = static_cast<int>(abi::VRInitError_Init_InterfaceNotFound);
  }
  return nullptr;
}

}  // extern "C"
