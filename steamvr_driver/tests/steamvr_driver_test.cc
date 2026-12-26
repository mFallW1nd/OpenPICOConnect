// SPDX-License-Identifier: Apache-2.0
#include <unistd.h>

#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <limits>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "openpico/base/unique_handle.h"
#include "openpico/steamvr/openvr_driver_abi.h"
#include "openpico/vr/steamvr_ipc.h"

namespace openpico::steamvr {
namespace {

namespace abi = openpico::steamvr::abi;

using HmdDriverFactoryFn = void* (*)(const char*, int*);

class MockDriverLog final : public abi::IVRDriverLog {
 public:
  ~MockDriverLog() = default;
  void Log(const char* msg) override {
    if (msg != nullptr) {
      messages.emplace_back(msg);
    }
  }
  std::vector<std::string> messages;
};

class MockProperties final : public abi::IVRProperties {
 public:
  ~MockProperties() = default;

  abi::ETrackedPropertyError ReadPropertyBatch(abi::PropertyContainerHandle_t, abi::PropertyRead_t*,
                                               uint32_t) override {
    return abi::TrackedProp_Success;
  }

  abi::ETrackedPropertyError WritePropertyBatch(abi::PropertyContainerHandle_t container,
                                                abi::PropertyWrite_t* batch,
                                                uint32_t count) override {
    for (uint32_t i = 0U; i < count; ++i) {
      const auto& w = batch[i];
      if (w.unTag == abi::kUnStringPropertyTag && w.pvBuffer != nullptr) {
        string_props[container][w.prop] = static_cast<const char*>(w.pvBuffer);
      } else if (w.unTag == abi::kUnFloatPropertyTag && w.pvBuffer != nullptr) {
        float val = 0.0F;
        std::memcpy(&val, w.pvBuffer, sizeof(val));
        float_props[container][w.prop] = val;
      } else if (w.unTag == abi::kUnInt32PropertyTag && w.pvBuffer != nullptr) {
        int32_t val = 0;
        std::memcpy(&val, w.pvBuffer, sizeof(val));
        int_props[container][w.prop] = val;
      } else if (w.unTag == abi::kUnBoolPropertyTag && w.pvBuffer != nullptr) {
        bool val = false;
        std::memcpy(&val, w.pvBuffer, sizeof(val));
        bool_props[container][w.prop] = val;
      }
      batch[i].eError = abi::TrackedProp_Success;
    }
    return abi::TrackedProp_Success;
  }

  const char* GetPropErrorNameFromEnum(abi::ETrackedPropertyError) override { return "Success"; }

  abi::PropertyContainerHandle_t TrackedDeviceToPropertyContainer(
      abi::TrackedDeviceIndex_t nDevice) override {
    return 1000ULL + static_cast<uint64_t>(nDevice);
  }

  std::unordered_map<abi::PropertyContainerHandle_t,
                     std::unordered_map<abi::ETrackedDeviceProperty, std::string>>
      string_props;
  std::unordered_map<abi::PropertyContainerHandle_t,
                     std::unordered_map<abi::ETrackedDeviceProperty, float>>
      float_props;
  std::unordered_map<abi::PropertyContainerHandle_t,
                     std::unordered_map<abi::ETrackedDeviceProperty, int32_t>>
      int_props;
  std::unordered_map<abi::PropertyContainerHandle_t,
                     std::unordered_map<abi::ETrackedDeviceProperty, bool>>
      bool_props;
};

class MockDriverInput final : public abi::IVRDriverInput {
 public:
  ~MockDriverInput() = default;

  abi::EVRInputError CreateBooleanComponent(abi::PropertyContainerHandle_t container,
                                            const char* name,
                                            abi::VRInputComponentHandle_t* handle) override {
    const abi::VRInputComponentHandle_t h = next_handle_++;
    if (handle != nullptr) *handle = h;
    names[h] = std::to_string(container) + ":" + (name != nullptr ? name : "");
    return abi::VRInputError_None;
  }

  abi::EVRInputError UpdateBooleanComponent(abi::VRInputComponentHandle_t handle, bool val,
                                            double) override {
    bool_values[names[handle]] = val;
    return abi::VRInputError_None;
  }

  abi::EVRInputError CreateScalarComponent(abi::PropertyContainerHandle_t container,
                                           const char* name, abi::VRInputComponentHandle_t* handle,
                                           abi::EVRScalarType, abi::EVRScalarUnits) override {
    const abi::VRInputComponentHandle_t h = next_handle_++;
    if (handle != nullptr) *handle = h;
    names[h] = std::to_string(container) + ":" + (name != nullptr ? name : "");
    return abi::VRInputError_None;
  }

  abi::EVRInputError UpdateScalarComponent(abi::VRInputComponentHandle_t handle, float val,
                                           double) override {
    scalar_values[names[handle]] = val;
    return abi::VRInputError_None;
  }

  abi::EVRInputError CreateHapticComponent(abi::PropertyContainerHandle_t container,
                                           const char* name,
                                           abi::VRInputComponentHandle_t* handle) override {
    const abi::VRInputComponentHandle_t h = next_handle_++;
    if (handle != nullptr) *handle = h;
    names[h] = std::to_string(container) + ":" + (name != nullptr ? name : "");
    haptic_handles[container] = h;
    return abi::VRInputError_None;
  }

  abi::EVRInputError CreateSkeletonComponent(abi::PropertyContainerHandle_t, const char*,
                                             const char*, const char*,
                                             abi::EVRSkeletalTrackingLevel,
                                             const abi::VRBoneTransform_t*, uint32_t,
                                             abi::VRInputComponentHandle_t*) override {
    return abi::VRInputError_None;
  }

  abi::EVRInputError UpdateSkeletonComponent(abi::VRInputComponentHandle_t,
                                             abi::EVRSkeletalMotionRange,
                                             const abi::VRBoneTransform_t*, uint32_t) override {
    return abi::VRInputError_None;
  }

  abi::VRInputComponentHandle_t next_handle_ = 500ULL;
  std::unordered_map<abi::VRInputComponentHandle_t, std::string> names;
  std::unordered_map<std::string, bool> bool_values;
  std::unordered_map<std::string, float> scalar_values;
  std::unordered_map<abi::PropertyContainerHandle_t, abi::VRInputComponentHandle_t> haptic_handles;
};

class MockServerDriverHost final : public abi::IVRServerDriverHost {
 public:
  ~MockServerDriverHost() = default;

  bool TrackedDeviceAdded(const char* serial, abi::ETrackedDeviceClass cls,
                          abi::ITrackedDeviceServerDriver* driver) override {
    const uint32_t id = static_cast<uint32_t>(devices.size());
    devices.push_back({id, serial != nullptr ? serial : "", cls, driver});
    return driver->Activate(id) == abi::VRInitError_None;
  }

  void TrackedDevicePoseUpdated(uint32_t which, const abi::DriverPose_t& pose, uint32_t) override {
    latest_poses[which] = pose;
  }

  void VsyncEvent(double) override {}
  void VendorSpecificEvent(uint32_t, abi::EVREventType, const abi::VREvent_Data_t&,
                           double) override {}
  bool IsExiting() override { return false; }

  bool PollNextEvent(abi::VREvent_t* ev, uint32_t) override {
    if (queued_events.empty() || ev == nullptr) {
      return false;
    }
    *ev = queued_events.front();
    queued_events.erase(queued_events.begin());
    return true;
  }

  void GetRawTrackedDevicePoses(float, abi::TrackedDevicePose_t*, uint32_t) override {}
  void RequestRestart(const char*, const char*, const char*, const char*) override {}
  uint32_t GetFrameTimings(abi::Compositor_FrameTiming*, uint32_t) override { return 0U; }

  void SetDisplayEyeToHead(uint32_t, const abi::HmdMatrix34_t&,
                           const abi::HmdMatrix34_t&) override {
    ++eye_to_head_updates;
  }
  void SetDisplayProjectionRaw(uint32_t, const abi::HmdRect2_t&, const abi::HmdRect2_t&) override {
    ++projection_updates;
  }
  void SetRecommendedRenderTargetSize(uint32_t, uint32_t w, uint32_t h) override {
    recommended_w = w;
    recommended_h = h;
  }

  struct AddedDevice {
    uint32_t id;
    std::string serial;
    abi::ETrackedDeviceClass cls;
    abi::ITrackedDeviceServerDriver* driver;
  };

  std::vector<AddedDevice> devices;
  std::unordered_map<uint32_t, abi::DriverPose_t> latest_poses;
  std::vector<abi::VREvent_t> queued_events;
  uint32_t eye_to_head_updates = 0U;
  uint32_t projection_updates = 0U;
  uint32_t recommended_w = 0U;
  uint32_t recommended_h = 0U;
};

class MockDriverContext final : public abi::IVRDriverContext {
 public:
  MockDriverContext(MockServerDriverHost* h, MockProperties* p, MockDriverInput* i,
                    MockDriverLog* l)
      : host(h), props(p), input(i), log(l) {}
  ~MockDriverContext() = default;

  void* GetGenericInterface(const char* version, abi::EVRInitError* err) override {
    if (err != nullptr) *err = abi::VRInitError_None;
    if (version == nullptr) return nullptr;
    if (std::strcmp(version, abi::kIVRServerDriverHostVersion) == 0) return host;
    if (std::strcmp(version, abi::kIVRPropertiesVersion) == 0) return props;
    if (std::strcmp(version, abi::kIVRDriverInputVersion) == 0) return input;
    if (std::strcmp(version, abi::kIVRDriverLogVersion) == 0) return log;
    if (err != nullptr) *err = abi::VRInitError_Init_InterfaceNotFound;
    return nullptr;
  }

  abi::DriverHandle_t GetDriverHandle() override { return 1ULL; }

  MockServerDriverHost* host;
  MockProperties* props;
  MockDriverInput* input;
  MockDriverLog* log;
};

TEST(SteamVrDriverTest, ManifestAndControllerProfileAreValidJson) {
  const std::filesystem::path res_dir(OPENPICO_STEAMVR_RESOURCES_DIR);
  {
    std::ifstream in(res_dir / "driver.vrdrivermanifest");
    ASSERT_TRUE(in.is_open());
    const auto manifest = nlohmann::json::parse(in);
    EXPECT_EQ(manifest["name"].get<std::string>(), "openpico");
    EXPECT_EQ(manifest["linux64"].get<std::string>(), "bin/linux64/driver_openpico_linux.so");
  }
  {
    std::ifstream in(res_dir / "input" / "pico_controller_profile.json");
    ASSERT_TRUE(in.is_open());
    const auto profile = nlohmann::json::parse(in);
    EXPECT_EQ(profile["controller_type"].get<std::string>(), "pico_controller");
    EXPECT_TRUE(profile["input_source"].contains("/input/trigger"));
    EXPECT_TRUE(profile["input_source"].contains("/output/haptic"));
  }
}

TEST(SteamVrDriverTest, LoadsSharedLibraryAndRunsDirectModeTrackingHandFallbackAndHaptics) {
  base::UniqueDlHandle lib = base::UniqueDlHandle::Open(OPENPICO_STEAMVR_DRIVER_SO);
  ASSERT_TRUE(lib.Valid());

  const auto factory = lib.LoadSymbol<HmdDriverFactoryFn>("HmdDriverFactory");
  ASSERT_NE(factory, nullptr);

  int rc = 0;
  EXPECT_EQ(factory("UnknownInterface_999", &rc), nullptr);
  EXPECT_EQ(rc, static_cast<int>(abi::VRInitError_Init_InterfaceNotFound));

  auto* provider = static_cast<abi::IServerTrackedDeviceProvider*>(
      factory(abi::kIServerTrackedDeviceProviderVersion, &rc));
  ASSERT_NE(provider, nullptr);
  EXPECT_EQ(rc, static_cast<int>(abi::VRInitError_None));

  const std::string sock_path =
      "/tmp/openpico_driver_e2e_" + std::to_string(::getpid()) + ".sock";
  vr::SteamVrIpcServer ipc_server(sock_path);

  std::promise<vr::SteamVrHapticEvent> haptic_promise;
  std::atomic<uint32_t> received_eye_frames{0U};
  ipc_server.SetHapticCallback(
      [&](const vr::SteamVrHapticEvent& ev) { haptic_promise.set_value(ev); });
  ipc_server.SetEyeFrameCallback([&](vr::ReceivedSteamVrEyeFrame&& frame) {
    if (frame.fd.Valid() && frame.desc.width == 32U && frame.desc.height == 32U) {
      received_eye_frames.fetch_add(1U, std::memory_order_relaxed);
    }
  });
  ASSERT_TRUE(ipc_server.Start().ok());

  ::setenv("OPENPICO_STEAMVR_SOCKET", sock_path.c_str(), 1);

  MockServerDriverHost host;
  MockProperties props;
  MockDriverInput input;
  MockDriverLog log;
  MockDriverContext ctx(&host, &props, &input, &log);

  ASSERT_EQ(provider->Init(&ctx), abi::VRInitError_None);
  ASSERT_EQ(host.devices.size(), 3U);
  EXPECT_EQ(host.devices[0].cls, abi::TrackedDeviceClass_HMD);
  EXPECT_EQ(host.devices[1].cls, abi::TrackedDeviceClass_Controller);
  EXPECT_EQ(host.devices[2].cls, abi::TrackedDeviceClass_Controller);

  // Verify HMD properties & components.
  const auto hmd_container = props.TrackedDeviceToPropertyContainer(host.devices[0].id);
  EXPECT_EQ(props.string_props[hmd_container][abi::Prop_ManufacturerName_String], "PICO");
  EXPECT_FALSE(props.bool_props[hmd_container][abi::Prop_IsOnDesktop_Bool]);

  auto* disp = static_cast<abi::IVRDisplayComponent*>(
      host.devices[0].driver->GetComponent(abi::kIVRDisplayComponentVersion));
  auto* dm = static_cast<abi::IVRDriverDirectModeComponent*>(
      host.devices[0].driver->GetComponent(abi::kIVRDriverDirectModeComponentVersion));
  ASSERT_NE(disp, nullptr);
  ASSERT_NE(dm, nullptr);

  // Wait for server accept, then broadcast config & tracking (with left bare-hand fallback).
  for (int i = 0; i < 50 && ipc_server.ConnectedClientCount() == 0U; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  ASSERT_EQ(ipc_server.ConnectedClientCount(), 1U);

  vr::SteamVrDisplayConfig cfg{};
  std::strncpy(cfg.model_name, "PICO Space Pro", sizeof(cfg.model_name) - 1U);
  cfg.render_eye_width = 4200U;
  cfg.render_eye_height = 3882U;
  cfg.refresh_rate_hz = 90.0F;
  cfg.ipd_meters = 0.066F;
  EXPECT_EQ(ipc_server.BroadcastConfig(cfg), 1U);

  vr::SteamVrTrackingSnapshot snap{};
  snap.sequence = 10ULL;
  snap.hmd.connected = 1U;
  snap.hmd.pose_valid = 1U;
  snap.hmd.pos[1] = 1.75F;
  // Left physical controller disconnected; bare-hand gesture fallback active with palm-up menu!
  snap.left_controller.pose.connected = 0U;
  snap.left_hand_emulation.pose.connected = 1U;
  snap.left_hand_emulation.pose.pose_valid = 1U;
  snap.left_hand_emulation.pose.pos[0] = -0.25F;
  snap.left_hand_emulation.trigger_value = 0.92F;
  snap.left_hand_emulation.buttons_mask = vr::kVrButtonSystem | vr::kVrButtonTriggerClick;
  snap.left_hand_emulation.is_hand_emulated = 1U;
  // Right physical controller active.
  snap.right_controller.pose.connected = 1U;
  snap.right_controller.pose.pose_valid = 1U;
  snap.right_controller.pose.pos[0] = 0.25F;
  snap.right_controller.trigger_value = 0.55F;
  EXPECT_EQ(ipc_server.BroadcastTracking(snap), 1U);

  for (int i = 0; i < 20 && host.recommended_w == 0U; ++i) {
    provider->RunFrame();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }

  EXPECT_EQ(host.recommended_w, 4200U);
  EXPECT_EQ(host.recommended_h, 3882U);
  EXPECT_GT(host.eye_to_head_updates, 0U);
  EXPECT_GT(host.projection_updates, 0U);
  EXPECT_NEAR(host.latest_poses[0].vecPosition[1], 1.75, 1.0e-4);

  const auto left_container = props.TrackedDeviceToPropertyContainer(host.devices[1].id);
  EXPECT_TRUE(input.bool_values[std::to_string(left_container) + ":/input/system/click"]);
  EXPECT_NEAR(input.scalar_values[std::to_string(left_container) + ":/input/trigger/value"], 0.92F,
              1.0e-4F);

  // Exercise Direct Mode swapchain: create -> next index -> SubmitLayer -> Present -> timing.
  abi::SwapTextureSetDesc_t desc{32U, 32U, 0x34325241U, 1U};
  abi::SwapTextureSet_t left_set{};
  abi::SwapTextureSet_t right_set{};
  dm->CreateSwapTextureSet(1234U, &desc, &left_set);
  dm->CreateSwapTextureSet(1234U, &desc, &right_set);
  ASSERT_NE(left_set.rSharedTextureHandles[0], 0ULL);
  ASSERT_NE(right_set.rSharedTextureHandles[0], 0ULL);

  abi::SharedTextureHandle_t base_handles[2]{left_set.rSharedTextureHandles[0],
                                             right_set.rSharedTextureHandles[0]};
  uint32_t next_indices[2]{99U, 99U};
  dm->GetNextSwapTextureSetIndex(base_handles, &next_indices);
  EXPECT_EQ(next_indices[0], 0U);
  EXPECT_EQ(next_indices[1], 0U);

  abi::SubmitLayerPerEye_t layers[2]{
      {left_set.rSharedTextureHandles[0], {0.0F, 0.0F, 1.0F, 1.0F}},
      {right_set.rSharedTextureHandles[0], {0.0F, 0.0F, 1.0F, 1.0F}},
  };
  dm->SubmitLayer(layers);
  dm->Present(0ULL);
  dm->PostPresent();

  abi::DriverDirectMode_FrameTiming timing{};
  timing.m_nSize = static_cast<uint32_t>(sizeof(timing));
  dm->GetFrameTiming(&timing);
  EXPECT_EQ(timing.m_nNumFramePresents, 1U);

  for (int i = 0; i < 50 && received_eye_frames.load() < 2U; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  EXPECT_EQ(received_eye_frames.load(), 2U);

  // Inject SteamVR haptic vibration event for right controller -> verify IPC relay.
  const auto right_container = props.TrackedDeviceToPropertyContainer(host.devices[2].id);
  abi::VREvent_t vib_ev{};
  vib_ev.eventType = abi::VREvent_Input_HapticVibration;
  vib_ev.data.hapticVibration.containerHandle = right_container;
  vib_ev.data.hapticVibration.componentHandle = input.haptic_handles[right_container];
  vib_ev.data.hapticVibration.fAmplitude = 0.75F;
  vib_ev.data.hapticVibration.fDurationSeconds = 0.04F;
  vib_ev.data.hapticVibration.fFrequency = 200.0F;
  host.queued_events.push_back(vib_ev);
  provider->RunFrame();

  auto haptic_fut = haptic_promise.get_future();
  ASSERT_EQ(haptic_fut.wait_for(std::chrono::seconds(2)), std::future_status::ready);
  const vr::SteamVrHapticEvent got_vib = haptic_fut.get();
  EXPECT_EQ(got_vib.side, 1U);
  EXPECT_NEAR(got_vib.amplitude, 0.75F, 1.0e-5F);

  dm->DestroyAllSwapTextureSets(1234U);
  provider->Cleanup();
  ipc_server.Stop();
  ::unsetenv("OPENPICO_STEAMVR_SOCKET");
}

TEST(SteamVrDriverTest, HandlesDaemonDisconnectReconnectAndAdversarialPayloads) {
  base::UniqueDlHandle lib = base::UniqueDlHandle::Open(OPENPICO_STEAMVR_DRIVER_SO);
  ASSERT_TRUE(lib.Valid());
  const auto factory = lib.LoadSymbol<HmdDriverFactoryFn>("HmdDriverFactory");
  ASSERT_NE(factory, nullptr);
  int rc = 0;
  auto* provider = static_cast<abi::IServerTrackedDeviceProvider*>(
      factory(abi::kIServerTrackedDeviceProviderVersion, &rc));
  ASSERT_NE(provider, nullptr);

  const std::string sock_path =
      "/tmp/openpico_driver_reconn_" + std::to_string(::getpid()) + ".sock";
  ::setenv("OPENPICO_STEAMVR_SOCKET", sock_path.c_str(), 1);

  MockServerDriverHost host;
  MockProperties props;
  MockDriverInput input;
  MockDriverLog log;
  MockDriverContext ctx(&host, &props, &input, &log);

  {
    vr::SteamVrIpcServer srv1(sock_path);
    ASSERT_TRUE(srv1.Start().ok());
    ASSERT_EQ(provider->Init(&ctx), abi::VRInitError_None);
    for (int i = 0; i < 50 && srv1.ConnectedClientCount() == 0U; ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_EQ(srv1.ConnectedClientCount(), 1U);

    // Feed adversarial NaN/Inf pose & controller scalars -> verify sanitized finite pose/scalars.
    vr::SteamVrTrackingSnapshot snap{};
    snap.sequence = 1ULL;
    snap.hmd.connected = 1U;
    snap.hmd.pose_valid = 1U;
    snap.hmd.pos[0] = std::numeric_limits<float>::quiet_NaN();
    snap.hmd.pos[1] = 1.65F;
    snap.hmd.rot[0] = std::numeric_limits<float>::infinity();
    snap.right_controller.pose.connected = 1U;
    snap.right_controller.pose.pose_valid = 1U;
    snap.right_controller.trigger_value = std::numeric_limits<float>::quiet_NaN();
    snap.right_controller.joystick_x = std::numeric_limits<float>::infinity();
    EXPECT_EQ(srv1.BroadcastTracking(snap), 1U);

    for (int i = 0; i < 20 && !host.latest_poses.contains(0U); ++i) {
      provider->RunFrame();
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    ASSERT_TRUE(host.latest_poses.contains(0U));
    EXPECT_TRUE(host.latest_poses[0U].deviceIsConnected);
    EXPECT_TRUE(std::isfinite(host.latest_poses[0U].vecPosition[0]));
    EXPECT_TRUE(std::isfinite(host.latest_poses[0U].qRotation.w));

    // Oversized swapchain request must be rejected cleanly with zeroed handles.
    auto* dm = static_cast<abi::IVRDriverDirectModeComponent*>(
        host.devices[0].driver->GetComponent(abi::kIVRDriverDirectModeComponentVersion));
    ASSERT_NE(dm, nullptr);
    abi::SwapTextureSetDesc_t huge_desc{30000U, 30000U, 0x34325241U, 1U};
    abi::SwapTextureSet_t bad_set{{1ULL, 2ULL, 3ULL}, 99U};
    dm->CreateSwapTextureSet(42U, &huge_desc, &bad_set);
    EXPECT_EQ(bad_set.rSharedTextureHandles[0], 0ULL);

    // Stop daemon 1 -> driver must detect disconnect and mark HMD disconnected.
    srv1.Stop();
  }

  for (int i = 0; i < 10 && host.latest_poses[0U].deviceIsConnected; ++i) {
    provider->RunFrame();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  EXPECT_FALSE(host.latest_poses[0U].deviceIsConnected);
  EXPECT_FALSE(host.latest_poses[0U].poseIsValid);

  // Start daemon 2 on same socket -> driver must reconnect after backoff & re-apply config.
  vr::SteamVrIpcServer srv2(sock_path);
  std::atomic<uint32_t> hello_count{0U};
  srv2.SetClientHelloCallback([&](const vr::SteamVrClientHello&) { hello_count.fetch_add(1U); });
  ASSERT_TRUE(srv2.Start().ok());

  for (int i = 0; i < 40 && srv2.ConnectedClientCount() == 0U; ++i) {
    provider->RunFrame();
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  ASSERT_EQ(srv2.ConnectedClientCount(), 1U);
  for (int i = 0; i < 20 && hello_count.load() == 0U; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  EXPECT_GE(hello_count.load(), 1U);

  vr::SteamVrDisplayConfig cfg2{};
  cfg2.render_eye_width = 2800U;
  cfg2.render_eye_height = 2588U;
  cfg2.refresh_rate_hz = 90.0F;
  cfg2.ipd_meters = 0.064F;
  EXPECT_EQ(srv2.BroadcastConfig(cfg2), 1U);
  for (int i = 0; i < 20 && host.recommended_w != 2800U; ++i) {
    provider->RunFrame();
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  EXPECT_EQ(host.recommended_w, 2800U);

  provider->Cleanup();
  srv2.Stop();
  ::unsetenv("OPENPICO_STEAMVR_SOCKET");
}

}  // namespace
}  // namespace openpico::steamvr
