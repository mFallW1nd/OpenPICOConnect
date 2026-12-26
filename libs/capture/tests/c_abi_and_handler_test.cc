#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>

#include "openpico/capture/capture_backend.h"
#include "openpico/capture/clipboard_backend.h"
#include "openpico/capture/core_handler.h"
#include "openpico/capture/gpu_monitor.h"
#include "openpico/capture/input_backend.h"
#include "openpico/capture/module_info.h"
#include "openpico/capture/pico_connect_core_c_abi.h"
#include "openpico/capture/pico_connect_core_c_api.h"
#include "openpico/capture/service_bridge.h"
#include "openpico/capture/virtual_display_manager.h"
#include "openpico/common/remote_config_store.h"

namespace openpico::capture {
namespace {

struct CallbackRecorder {
  std::mutex mu;
  int connect_calls = 0;
  int32_t last_connect_err = -999;
  std::string last_client_id;
  int disconnect_calls = 0;
  std::vector<std::pair<std::string, std::string>> json_events;
  std::vector<std::pair<uint64_t, uint64_t>> vd_added;
  std::vector<std::pair<bool, uint64_t>> vd_removed;
  std::vector<uint64_t> error_stopped;
  int size_change_calls = 0;
  int gpu_util_calls = 0;
  std::vector<std::string> clipboard_mimes;
  int user_activity_calls = 0;
};

CallbackRecorder* g_rec = nullptr;

void OnConnect(int32_t err, const char* cid) {
  std::lock_guard<std::mutex> l(g_rec->mu);
  ++g_rec->connect_calls;
  g_rec->last_connect_err = err;
  g_rec->last_client_id = cid != nullptr ? cid : "";
}

void OnDisconnect(int32_t /*err*/) {
  std::lock_guard<std::mutex> l(g_rec->mu);
  ++g_rec->disconnect_calls;
}

void OnJson(const char* type, const char* json) {
  std::lock_guard<std::mutex> l(g_rec->mu);
  g_rec->json_events.emplace_back(type != nullptr ? type : "", json != nullptr ? json : "");
}

void OnVdAdded(uint64_t internal_id, uint64_t display_id) {
  std::lock_guard<std::mutex> l(g_rec->mu);
  g_rec->vd_added.emplace_back(internal_id, display_id);
}

void OnVdRemoved(bool ok, uint64_t display_id) {
  std::lock_guard<std::mutex> l(g_rec->mu);
  g_rec->vd_removed.emplace_back(ok, display_id);
}

void OnSizeChange(double /*w*/, double /*h*/, uint64_t /*id*/) {
  std::lock_guard<std::mutex> l(g_rec->mu);
  ++g_rec->size_change_calls;
}

void OnErrStopped(uint64_t id) {
  std::lock_guard<std::mutex> l(g_rec->mu);
  g_rec->error_stopped.push_back(id);
}

void OnGpuUtil(const GPUUtilization* /*util*/) {
  std::lock_guard<std::mutex> l(g_rec->mu);
  ++g_rec->gpu_util_calls;
}

void OnClipboard(const char* mime, const char* /*tag*/, const uint8_t* /*data*/, size_t /*len*/) {
  std::lock_guard<std::mutex> l(g_rec->mu);
  g_rec->clipboard_mimes.emplace_back(mime != nullptr ? mime : "");
}

void OnUserActivity(const char* /*s0*/, const char* /*s1*/, uint64_t /*u2*/, int64_t /*i3*/) {
  std::lock_guard<std::mutex> l(g_rec->mu);
  ++g_rec->user_activity_calls;
}

void ClearAllGlobalCallbacks() {
  ::SetConnectToServiceCallback(nullptr);
  ::SetDisconnectFromServiceCallback(nullptr);
  ::SetReceiveJsonEventCallback(nullptr);
  ::SetVirtualDisplayAddedCallback(nullptr);
  ::SetVirtualDisplayRemovedCallback(nullptr);
  ::SetCaptureSourceSizeChangeCallback(nullptr);
  ::SetCaptureErrorStoppedCallback(nullptr);
  ::SetUpdateGPUUtilizationCallback(nullptr);
  ::SetUpdateClipboardCallback(nullptr);
  ::SetPcUserActivityChangedCallback(nullptr);
}

void RegisterRequiredSevenCallbacks() {
  ::SetConnectToServiceCallback(&OnConnect);
  ::SetDisconnectFromServiceCallback(&OnDisconnect);
  ::SetReceiveJsonEventCallback(&OnJson);
  ::SetCaptureSourceSizeChangeCallback(&OnSizeChange);
  ::SetCaptureErrorStoppedCallback(&OnErrStopped);
  ::SetUpdateGPUUtilizationCallback(&OnGpuUtil);
  ::SetUpdateClipboardCallback(&OnClipboard);
}

class CoreCApiTest : public ::testing::Test {
 protected:
  void SetUp() override {
    rec_ = std::make_unique<CallbackRecorder>();
    g_rec = rec_.get();
    (void)::Finalize();
    ClearAllGlobalCallbacks();
    common::RemoteConfigStore::GetInstance().Clear();
  }

  void TearDown() override {
    (void)::Finalize();
    ClearAllGlobalCallbacks();
    g_rec = nullptr;
  }

  void InjectTestDeps(LoopbackServiceBridge** out_bridge = nullptr,
                      SyntheticTestCapture** out_cap = nullptr,
                      MockInputBackend** out_input = nullptr) {
    auto bridge = std::make_unique<LoopbackServiceBridge>("testcid1");
    auto cap = std::make_unique<SyntheticTestCapture>();
    auto input = std::make_unique<MockInputBackend>();
    if (out_bridge != nullptr) *out_bridge = bridge.get();
    if (out_cap != nullptr) *out_cap = cap.get();
    if (out_input != nullptr) *out_input = input.get();

    CoreHandlerDependencies deps{};
    deps.service_bridge = std::move(bridge);
    deps.capture_backend = std::move(cap);
    deps.virtual_display_backend = CreateHeadlessVirtualDisplayBackend();
    deps.input_backend = std::move(input);
    deps.clipboard_backend = std::make_unique<MockClipboardBackend>();
    deps.gpu_monitor_backend = std::make_unique<MockGpuMonitorBackend>(GpuMetricsSample{
        .valid = true,
        .gpu_name = "Mock RTX 3060",
        .driver_version = "580.00",
        .percent_3d = 42.0,
        .percent_encode = 17.0,
        .percent_memory = 55.5,
    });
    deps.codec_probe_override = [](CodecType c) {
      return c == CodecType::kAvc || c == CodecType::kHevc;
    };
    deps.gpu_poll_interval_ms = 20;
    GlobalCoreHandler().ConfigureDependencies(std::move(deps));
  }

  std::unique_ptr<CallbackRecorder> rec_;
};

TEST_F(CoreCApiTest, ModuleInfoAndStructLayouts) {
  EXPECT_EQ(ModuleName(), "openpico_capture_core");
  EXPECT_EQ(sizeof(Resolution), 0x20u);
  EXPECT_EQ(sizeof(CaptureObject), 0xB30u);
  EXPECT_EQ(offsetof(CaptureObject, supportedResolutions), 0x28u);
  EXPECT_EQ(offsetof(CaptureObject, name), 0x828u);
  EXPECT_EQ(offsetof(CaptureObject, rotateDeg), 0xB28u);
  EXPECT_EQ(offsetof(CaptureObject, refreshRate), 0xB2Cu);
  EXPECT_EQ(sizeof(DisplayOrigin), 0x28u);
  EXPECT_EQ(sizeof(GPUUtilization), 0x18u);
  EXPECT_EQ(sizeof(GPUInfo), 0x220u);
  EXPECT_EQ(offsetof(GPUInfo, name), 1u);
  EXPECT_EQ(offsetof(GPUInfo, utilization), 0x208u);
}

TEST_F(CoreCApiTest, InitializeEnforcesAllSevenRequiredCallbacks) {
  // Missing all callbacks -> -2.
  EXPECT_EQ(::Initialize(), -2);

  // Drop each of the 7 required callbacks individually -> must return -2 every time.
  for (int omit = 0; omit < 7; ++omit) {
    RegisterRequiredSevenCallbacks();
    switch (omit) {
      case 0:
        ::SetConnectToServiceCallback(nullptr);
        break;
      case 1:
        ::SetDisconnectFromServiceCallback(nullptr);
        break;
      case 2:
        ::SetReceiveJsonEventCallback(nullptr);
        break;
      case 3:
        ::SetCaptureSourceSizeChangeCallback(nullptr);
        break;
      case 4:
        ::SetCaptureErrorStoppedCallback(nullptr);
        break;
      case 5:
        ::SetUpdateGPUUtilizationCallback(nullptr);
        break;
      case 6:
        ::SetUpdateClipboardCallback(nullptr);
        break;
    }
    EXPECT_EQ(::Initialize(), -2) << "Failed enforcement when omitting required callback #" << omit;
  }

  // All 7 required set (3 optional left null) -> returns 0; second call returns -1.
  RegisterRequiredSevenCallbacks();
  InjectTestDeps();
  EXPECT_EQ(::Initialize(), 0);
  EXPECT_EQ(::Initialize(), -1);
  EXPECT_EQ(::Finalize(), 0);
}

TEST_F(CoreCApiTest, All44CApiExportsEndToEndAndRemoteConfig) {
  RegisterRequiredSevenCallbacks();
  ::SetVirtualDisplayAddedCallback(&OnVdAdded);
  ::SetVirtualDisplayRemovedCallback(&OnVdRemoved);
  ::SetPcUserActivityChangedCallback(&OnUserActivity);

  LoopbackServiceBridge* bridge = nullptr;
  SyntheticTestCapture* cap = nullptr;
  InjectTestDeps(&bridge, &cap);

  // Prepare temporary remote_config.json next to log prefix parent.
  const auto tmp_root =
      std::filesystem::temp_directory_path() / "openpico_capture_capi_test_cfg";
  std::filesystem::create_directories(tmp_root / "remote_config");
  const auto cfg_file = tmp_root / "remote_config" / "remote_config.json";
  {
    std::ofstream out(cfg_file);
    out << R"({
      "data": {
        "settings": {
          "video": { "max_fps": 90, "big_num": 5000000000, "gamma": 1.25, "label": "hello_world" },
          "CodeSwitchFlag": { "enable_fast_path": true }
        }
      }
    })";
  }

  const std::string log_prefix = (tmp_root / "capture.log").string();
  ::SetLogPrefix(log_prefix.c_str());
  ::SetLogLevel(2);
  ASSERT_EQ(::Initialize(), 0);

  // Verify all 6 RemoteConfig getters + empty-segment rejection.
  EXPECT_EQ(::GetRemoteConfigIntValue("video|max_fps", 60), 90);
  EXPECT_EQ(::GetRemoteConfigIntValue("|video|max_fps", 60), 60);
  EXPECT_EQ(::GetRemoteConfigIntValue("video||max_fps", 60), 60);
  EXPECT_EQ(::GetRemoteConfigIntValue("video|max_fps|", 60), 60);
  EXPECT_EQ(::GetRemoteConfigInt64Value("video|big_num", 1), 5000000000LL);
  EXPECT_NEAR(::GetRemoteConfigFloatValue("video|gamma", 1.0F), 1.25F, 1e-5F);
  EXPECT_NEAR(::GetRemoteConfigDoubleValue("video|gamma", 1.0), 1.25, 1e-6);
  EXPECT_TRUE(::IsRemoteConfigCodeSwitchEnabled("enable_fast_path", false));
  EXPECT_FALSE(::IsRemoteConfigCodeSwitchEnabled("", false));

  // String getter returns required size (len + 1) and truncates cleanly.
  char small_buf[6] = {};
  const size_t req =
      ::GetRemoteConfigStringValue("video|label", "def", small_buf, sizeof(small_buf));
  EXPECT_EQ(req, std::string("hello_world").size() + 1);
  EXPECT_STREQ(small_buf, "hello");
  std::vector<char> full_buf(req, '\0');
  EXPECT_EQ(::GetRemoteConfigStringValue("video|label", "def", full_buf.data(), full_buf.size()),
            req);
  EXPECT_STREQ(full_buf.data(), "hello_world");

  // Service connect auto-sends RemoteConfigUpdateRequest.
  EXPECT_EQ(::ConnectToService(), 0);
  GlobalCoreHandler().WaitForPendingTasks();
  EXPECT_STREQ(::GetClientId(), "testcid1");
  {
    std::lock_guard<std::mutex> l(rec_->mu);
    EXPECT_EQ(rec_->connect_calls, 1);
    EXPECT_EQ(rec_->last_connect_err, 0);
  }
  const auto sent = bridge->SentJsonEvents();
  ASSERT_FALSE(sent.empty());
  EXPECT_EQ(sent.front().type, "RemoteConfigUpdateRequest");
  EXPECT_EQ(sent.front().json, "{}");

  // Permissions, SteamVR stubs, user activity, codec probe, clipboard, GPU monitor.
  ::RequestScreenCapturePermission(true);
  EXPECT_EQ(cap->PermissionRequestCount(), 1u);
  EXPECT_TRUE(cap->LastPermissionResetFlag());

  ::NotifyPcUserActivityChanged("active", "desktop", 42u, -7);
  EXPECT_EQ(rec_->user_activity_calls, 1);

  EXPECT_EQ(::StartSteamVRAppCheck(), 0);
  ::StopSteamVRAppCheck();

  EXPECT_TRUE(::CheckIfSupportSuchCodecType(1));
  EXPECT_TRUE(::CheckIfSupportSuchCodecType(2));
  EXPECT_FALSE(::CheckIfSupportSuchCodecType(3));

  EXPECT_EQ(::GetClipboardChangeCount(), 0);
  const uint8_t clip_bytes[] = {'h', 'i'};
  ::SendClipboardUpdate("text/plain", "tag1", clip_bytes, sizeof(clip_bytes));
  ::SendClipboardUpdate(nullptr, "tag1", clip_bytes, sizeof(clip_bytes));  // Must not crash
  ASSERT_EQ(bridge->SentClipboardUpdates().size(), 1u);
  EXPECT_EQ(bridge->SentClipboardUpdates()[0].mime, "text/plain");

  GPUInfo gpu_info{};
  ::StartGPUMonitor(&gpu_info);
  EXPECT_EQ(gpu_info.valid, 1u);
  EXPECT_STREQ(gpu_info.name, "Mock RTX 3060");
  EXPECT_DOUBLE_EQ(gpu_info.utilization.percent3d, 42.0);
  ::StopGPUMonitor();

  // Capture enumeration + start/stop + virtual display + layout C API.
  ::RefreshCaptureObjectList();
  CaptureObject objs[16] = {};
  uint64_t count = 16;
  ::GetCaptureObjectList(objs, &count);
  ASSERT_EQ(count, 1u);
  EXPECT_TRUE(::StartCapture(objs[0].id, 1920.0, 1080.0, 60));
  ASSERT_TRUE(cap->EmitOneFrame(objs[0].id, 12345));
  {
    const auto frames = bridge->SubmittedFrames();
    ASSERT_EQ(frames.size(), 1u);
    EXPECT_EQ(frames[0].display_id, std::to_string(objs[0].id));
    EXPECT_EQ(frames[0].width, 1920u);
    EXPECT_EQ(frames[0].height, 1080u);
    EXPECT_EQ(frames[0].stride, 1920u * 4u);
    EXPECT_EQ(frames[0].bgra_bytes, 1920u * 1080u * 4u);
    EXPECT_EQ(frames[0].frame_index, 1u);
  }
  ::StopCapture(objs[0].id);
  ::StopCaptureAll();

  ::AddVirtualDisplay(90, 777);
  ASSERT_EQ(rec_->vd_added.size(), 1u);
  const uint64_t vd_id = rec_->vd_added[0].second;
  EXPECT_NE(vd_id, kInvalidDisplayId);
  EXPECT_TRUE(::SetResolutionForDisplay(vd_id, 2));
  // Headless/Wayland virtual display backend honestly reports screen privacy unsupported (false).
  EXPECT_FALSE(::SetPrivacyForDisplay(vd_id, 1));
  EXPECT_TRUE(::SetPrivacyForDisplay(vd_id, 0));

  DisplayOrigin layout[2] = {
      {objs[0].id, 0.0, 0.0, 1920.0, 1080.0},
      {vd_id, 1920.0, 0.0, 1600.0, 900.0},
  };
  EXPECT_TRUE(::SetOriginForDisplay(layout, 2));
  EXPECT_TRUE(::ArrangeDisplaysHorizontally(layout, 2));
  ::RemoveVirtualDisplay(vd_id);
  ASSERT_EQ(rec_->vd_removed.size(), 1u);
  EXPECT_TRUE(rec_->vd_removed[0].first);

  EXPECT_EQ(::DisconnectFromService(), 0);
  GlobalCoreHandler().WaitForPendingTasks();
  EXPECT_EQ(::Finalize(), 0);
  std::filesystem::remove_all(tmp_root);
}

TEST_F(CoreCApiTest, JsonEventInterceptionAndHmdControlStateMachine) {
  RegisterRequiredSevenCallbacks();
  LoopbackServiceBridge* bridge = nullptr;
  MockInputBackend* input = nullptr;
  InjectTestDeps(&bridge, nullptr, &input);
  ASSERT_EQ(::Initialize(), 0);
  ASSERT_EQ(::ConnectToService(), 0);
  GlobalCoreHandler().WaitForPendingTasks();

  // 1. ConnectToExternalDeviceResponse with auto_enter_desktop_streaming: false -> does NOT load
  // HMD control.
  const std::string resp_false = R"({"result":"Success","auto_enter_desktop_streaming":false})";
  ::SendJsonEvent("ConnectToExternalDeviceResponse", 31, resp_false.c_str(), resp_false.size());
  GlobalCoreHandler().WaitForPendingTasks();
  auto st = GlobalCoreHandler().HmdControlState();
  EXPECT_TRUE(st.hmd_wearing);
  EXPECT_FALSE(st.auto_enter_desktop_streaming);
  EXPECT_FALSE(st.hmd_control_loaded);

  // 2. ConnectToExternalDeviceResponse with Success (default auto_enter=true) -> loads HMD control!
  const std::string resp_true = R"({"result":"Success"})";
  ::SendJsonEvent("ConnectToExternalDeviceResponse", 31, resp_true.c_str(), resp_true.size());
  GlobalCoreHandler().WaitForPendingTasks();
  st = GlobalCoreHandler().HmdControlState();
  EXPECT_TRUE(st.hmd_wearing);
  EXPECT_TRUE(st.auto_enter_desktop_streaming);
  EXPECT_TRUE(st.hmd_control_loaded);
  EXPECT_TRUE(input->CaptureActive());

  // 3. StartSteamVRStreamingRequest unloads HMD control; UpdateSteamVRStateEvent non-Streaming
  // reloads it.
  bridge->SimulateReceiveJsonEvent("StartSteamVRStreamingRequest", "{}");
  GlobalCoreHandler().WaitForPendingTasks();
  st = GlobalCoreHandler().HmdControlState();
  EXPECT_TRUE(st.steamvr_streaming);
  EXPECT_FALSE(st.hmd_control_loaded);

  bridge->SimulateReceiveJsonEvent("UpdateSteamVRStateEvent", R"({"state":"Idle"})");
  GlobalCoreHandler().WaitForPendingTasks();
  st = GlobalCoreHandler().HmdControlState();
  EXPECT_FALSE(st.steamvr_streaming);
  EXPECT_TRUE(st.hmd_control_loaded);

  // 4. RemoteConfigChangedEvent is consumed internally (never forwarded to JS) & reloads file.
  const auto tmp_cfg =
      std::filesystem::temp_directory_path() / "openpico_dynamic_remote_config.json";
  {
    std::ofstream out(tmp_cfg);
    out << R"({"data":{"settings":{"dynamic":{"flag":123}}}})";
  }
  const size_t before_json_count = rec_->json_events.size();
  bridge->SimulateReceiveJsonEvent("RemoteConfigChangedEvent",
                                   std::string(R"({"file_path":")") + tmp_cfg.string() + R"("})");
  GlobalCoreHandler().WaitForPendingTasks();
  EXPECT_EQ(rec_->json_events.size(), before_json_count);
  EXPECT_EQ(::GetRemoteConfigIntValue("dynamic|flag", 0), 123);
  std::filesystem::remove(tmp_cfg);

  // 5. DynamicCommandEvent nested pc_peer_disconnecting is consumed internally!
  const std::string peer_disc = R"({"command":"{\"command\":\"pc_peer_disconnecting\"}"})";
  bridge->SimulateReceiveJsonEvent("DynamicCommandEvent", peer_disc);
  GlobalCoreHandler().WaitForPendingTasks();
  EXPECT_EQ(rec_->json_events.size(), before_json_count);
  EXPECT_TRUE(GlobalCoreHandler().HmdControlState().peer_disconnecting);

  // 6. DynamicCommandEvent wearoff / wearon / kbd_forward_off / kbd_forward_on forwarded + applied.
  bridge->SimulateReceiveJsonEvent("DynamicCommandEvent", R"({"command":"wearoff"})");
  GlobalCoreHandler().WaitForPendingTasks();
  EXPECT_EQ(rec_->json_events.size(), before_json_count + 1);
  EXPECT_FALSE(GlobalCoreHandler().HmdControlState().hmd_wearing);
  EXPECT_FALSE(GlobalCoreHandler().HmdControlState().hmd_control_loaded);

  bridge->SimulateReceiveJsonEvent("DynamicCommandEvent",
                                   R"({"command":"wearon kbd_forward_off"})");
  GlobalCoreHandler().WaitForPendingTasks();
  EXPECT_TRUE(GlobalCoreHandler().HmdControlState().hmd_wearing);
  EXPECT_TRUE(GlobalCoreHandler().HmdControlState().hmd_control_loaded);
  EXPECT_FALSE(GlobalCoreHandler().HmdControlState().keyboard_forward_enabled);

  // 7. Synthetic shortcut emits UnConnectJsonCommandEvent("Control+Command+K").
  bridge->ClearRecorded();
  GlobalCoreHandler().OnShortcutTriggered("Control+Command+K");
  GlobalCoreHandler().WaitForPendingTasks();
  const auto shortcut_events = bridge->SentJsonEvents();
  ASSERT_EQ(shortcut_events.size(), 1u);
  EXPECT_EQ(shortcut_events[0].type, "UnConnectJsonCommandEvent");
  EXPECT_EQ(shortcut_events[0].json, "Control+Command+K");

  // 8. DisconnectFromPeerDeviceResponse resets state and unloads HMD control.
  bridge->SimulateReceiveJsonEvent("DisconnectFromPeerDeviceResponse", "{}");
  GlobalCoreHandler().WaitForPendingTasks();
  st = GlobalCoreHandler().HmdControlState();
  EXPECT_FALSE(st.hmd_wearing);
  EXPECT_FALSE(st.steamvr_streaming);
  EXPECT_FALSE(st.hmd_control_loaded);
}

class SharedBridgeAdapter final : public ICoreServiceBridge {
 public:
  explicit SharedBridgeAdapter(std::shared_ptr<LoopbackServiceBridge> inner)
      : inner_(std::move(inner)) {}
  void SetObserver(ICoreServiceBridgeObserver* observer) override { inner_->SetObserver(observer); }
  int32_t Connect() override { return inner_->Connect(); }
  int32_t Disconnect() override { return inner_->Disconnect(); }
  [[nodiscard]] std::string GetClientId() const override { return inner_->GetClientId(); }
  int32_t SendJsonEvent(std::string_view type, std::string_view json) override {
    return inner_->SendJsonEvent(type, json);
  }
  bool SubmitVideoFrame(int64_t timestamp_ms, std::string_view display_id,
                        const common::GraphicsImage& image) override {
    return inner_->SubmitVideoFrame(timestamp_ms, display_id, image);
  }
  bool SubmitCapturedFrame(const CapturedFrame& frame) override {
    return inner_->SubmitCapturedFrame(frame);
  }
  bool SendInputDeviceEvent(const common::InputDeviceEvent& event) override {
    return inner_->SendInputDeviceEvent(event);
  }
  bool SendMouseCursorStyle(MouseCursorStyle style) override {
    return inner_->SendMouseCursorStyle(style);
  }
  bool SendClipboardUpdate(std::string_view mime, std::string_view tag,
                           std::span<const uint8_t> data) override {
    return inner_->SendClipboardUpdate(mime, tag, data);
  }
  bool SendPchRequest(uint64_t display_id, double x, double y, bool edge_triggered) override {
    return inner_->SendPchRequest(display_id, x, y, edge_triggered);
  }
  bool SendPchActive(bool active) override { return inner_->SendPchActive(active); }

 private:
  std::shared_ptr<LoopbackServiceBridge> inner_;
};

class SharedCaptureAdapter final : public ICaptureBackend {
 public:
  explicit SharedCaptureAdapter(std::shared_ptr<SyntheticTestCapture> inner)
      : inner_(std::move(inner)) {}
  [[nodiscard]] std::string_view Name() const noexcept override { return inner_->Name(); }
  std::vector<DisplayInfo> EnumerateDisplays() override { return inner_->EnumerateDisplays(); }
  bool StartCapture(uint64_t object_id, double width, double height, int32_t fps,
                    FrameCallback on_frame, ErrorStoppedCallback on_error_stopped,
                    SizeChangeCallback on_size_change) override {
    return inner_->StartCapture(object_id, width, height, fps, std::move(on_frame),
                                std::move(on_error_stopped), std::move(on_size_change));
  }
  void StopCapture(uint64_t object_id) override { inner_->StopCapture(object_id); }
  void StopAll() override { inner_->StopAll(); }
  void SetShowCursor(bool show) override { inner_->SetShowCursor(show); }
  void RequestPermission(bool reset) override { inner_->RequestPermission(reset); }

 private:
  std::shared_ptr<SyntheticTestCapture> inner_;
};

TEST_F(CoreCApiTest, ConcurrentFinalizeAndCallbacksUnderStress) {
  RegisterRequiredSevenCallbacks();
  ::SetVirtualDisplayAddedCallback(&OnVdAdded);
  ::SetVirtualDisplayRemovedCallback(&OnVdRemoved);
  ::SetPcUserActivityChangedCallback(&OnUserActivity);

  for (int cycle = 0; cycle < 4; ++cycle) {
    auto shared_bridge = std::make_shared<LoopbackServiceBridge>("stress01");
    auto shared_cap = std::make_shared<SyntheticTestCapture>(/*use_vulkan_fd_mode=*/true);

    CoreHandlerDependencies deps{};
    deps.service_bridge = std::make_unique<SharedBridgeAdapter>(shared_bridge);
    deps.capture_backend = std::make_unique<SharedCaptureAdapter>(shared_cap);
    deps.virtual_display_backend = CreateHeadlessVirtualDisplayBackend();
    deps.input_backend = std::make_unique<MockInputBackend>();
    deps.clipboard_backend = std::make_unique<MockClipboardBackend>();
    deps.gpu_monitor_backend = std::make_unique<MockGpuMonitorBackend>(GpuMetricsSample{
        .valid = true,
        .gpu_name = "Stress GPU",
        .driver_version = "580.00",
        .percent_3d = 10.0,
        .percent_encode = 5.0,
        .percent_memory = 20.0,
    });
    deps.gpu_poll_interval_ms = 5;
    GlobalCoreHandler().ConfigureDependencies(std::move(deps));

    ASSERT_EQ(::Initialize(), 0);
    ASSERT_EQ(::ConnectToService(), 0);
    ::RefreshCaptureObjectList();
    const uint64_t did = shared_cap->EnumerateDisplays()[0].id;
    ASSERT_TRUE(::StartCapture(did, 640.0, 360.0, 60));

    GPUInfo gpu_info{};
    ::StartGPUMonitor(&gpu_info);

    std::atomic<bool> stop_workers{false};

    std::thread t_json([&]() {
      const std::string ok_resp = R"({"result":"Success"})";
      while (!stop_workers.load(std::memory_order_relaxed)) {
        (void)::SendJsonEvent("ConnectToExternalDeviceResponse", 31, ok_resp.c_str(),
                              ok_resp.size());
        (void)::SendJsonEvent("DisconnectFromPeerDeviceRequest", 31, "{}", 2);
        const char* cid = ::GetClientId();
        EXPECT_NE(cid, nullptr);
        const std::string copy(cid);
        (void)copy.size();
      }
    });

    std::thread t_bridge([&]() {
      common::InputDeviceEvent key_ev{};
      key_ev.SetDeviceTypeEnum(common::InputDeviceType::kKeyboardAndroid);
      key_ev.keycode = 29;
      key_ev.SetDown(true);
      const std::vector<uint8_t> clip = {'o', 'k'};
      while (!stop_workers.load(std::memory_order_relaxed)) {
        shared_bridge->SimulateReceiveJsonEvent("DynamicCommandEvent",
                                                R"({"command":"wearon kbd_forward_on"})");
        shared_bridge->SimulateReceiveJsonEvent("StartSteamVRStreamingRequest", "{}");
        shared_bridge->SimulateReceiveJsonEvent("UpdateSteamVRStateEvent", R"({"state":"Idle"})");
        shared_bridge->SimulatePchActiveEvent(true, 0);
        shared_bridge->SimulateInputDeviceEvent(key_ev);
        shared_bridge->SimulateClipboardUpdate("text/plain", "t", clip);
        shared_bridge->SimulatePchActiveEvent(false, 0);
      }
    });

    std::thread t_capture([&]() {
      CaptureObject objs[8] = {};
      int iter = 0;
      while (!stop_workers.load(std::memory_order_relaxed)) {
        (void)shared_cap->EmitOneFrame(did);
        shared_cap->SimulateSourceSizeChange(did, 640.0 + ((iter % 2) * 80.0), 360.0);
        if ((++iter % 8) == 0) {
          shared_cap->SimulateErrorStop(did);
        }
        ::RefreshCaptureObjectList();
        uint64_t cnt = 8;
        ::GetCaptureObjectList(objs, &cnt);
      }
    });

    std::thread t_ctrl([&]() {
      const uint8_t bytes[] = {'a', 'b'};
      GPUInfo local_gpu{};
      while (!stop_workers.load(std::memory_order_relaxed)) {
        (void)::StartCapture(did, 640.0, 360.0, 60);
        ::StartGPUMonitor(&local_gpu);
        ::SendClipboardUpdate("text/plain", "tag", bytes, sizeof(bytes));
        const char* cid = ::GetClientId();
        EXPECT_NE(cid, nullptr);
        ::StopGPUMonitor();
        ::StopCapture(did);
      }
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    EXPECT_EQ(::Finalize(), 0);
    EXPECT_FALSE(GlobalCoreHandler().IsInitialized());
    std::this_thread::sleep_for(std::chrono::milliseconds(5));

    stop_workers.store(true, std::memory_order_relaxed);
    t_json.join();
    t_bridge.join();
    t_capture.join();
    t_ctrl.join();
  }
}

TEST_F(CoreCApiTest, MaintenanceTimerAutoFlushesResizeCooldownDisplaySyncAndKeyRepeat) {
  RegisterRequiredSevenCallbacks();
  LoopbackServiceBridge* bridge = nullptr;
  SyntheticTestCapture* cap = nullptr;
  MockInputBackend* input = nullptr;

  auto bridge_u = std::make_unique<LoopbackServiceBridge>("maint01");
  auto cap_u = std::make_unique<SyntheticTestCapture>();
  auto input_u = std::make_unique<MockInputBackend>();
  bridge = bridge_u.get();
  cap = cap_u.get();
  input = input_u.get();

  CoreHandlerDependencies deps{};
  deps.service_bridge = std::move(bridge_u);
  deps.capture_backend = std::move(cap_u);
  deps.virtual_display_backend = CreateHeadlessVirtualDisplayBackend();
  deps.input_backend = std::move(input_u);
  deps.clipboard_backend = std::make_unique<MockClipboardBackend>();
  deps.gpu_monitor_backend = std::make_unique<MockGpuMonitorBackend>(GpuMetricsSample{});
  deps.enable_maintenance_timer = true;
  deps.maintenance_tick_interval_ms = 20;
  GlobalCoreHandler().ConfigureDependencies(std::move(deps));

  ASSERT_EQ(::Initialize(), 0);
  ASSERT_EQ(::ConnectToService(), 0);

  // 1. Resize cooldown + immediate StartCapture -> maintenance thread auto-flushes within 700 ms!
  const uint64_t did = cap->EnumerateDisplays()[0].id;
  ASSERT_TRUE(::SetResolutionForDisplay(did, 1));  // 2560x1440 mode on SyntheticTestCapture
  ASSERT_TRUE(::StartCapture(did, 2560.0, 1440.0, 60));
  EXPECT_FALSE(cap->IsCapturing(did));  // Parked in pending_restarts_ during 220 ms delay.

  bool started = false;
  for (int i = 0; i < 35; ++i) {
    if (cap->IsCapturing(did)) {
      started = true;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  ASSERT_TRUE(started) << "Maintenance timer failed to auto-flush resize-cooldown StartCapture";
  ASSERT_TRUE(cap->EmitOneFrame(did, 99999));
  EXPECT_EQ(bridge->SubmittedFrames().size(), 1u);

  // 2. Display geometry automatically synced after SetResolutionForDisplay(2560x1440).
  MotionInputEvent motion{};
  motion.display_id = did;
  motion.x_ratio = 0.5F;
  motion.y_ratio = 0.5F;
  bridge->SimulateMotionEvent(motion);
  const auto moves = input->PointerMoves();
  ASSERT_EQ(moves.size(), 1u);
  EXPECT_DOUBLE_EQ(moves[0].x, 1280.0);
  EXPECT_DOUBLE_EQ(moves[0].y, 720.0);
  EXPECT_DOUBLE_EQ(moves[0].display_w, 2560.0);
  EXPECT_DOUBLE_EQ(moves[0].display_h, 1440.0);

  // 3. Key-hold auto-repeat fires automatically via maintenance thread (> 500 ms hold).
  common::InputDeviceEvent key_down{};
  key_down.SetDeviceTypeEnum(common::InputDeviceType::kKeyboardAndroid);
  key_down.keycode = 29;  // AKEYCODE_A -> evdev 30
  key_down.SetDown(true);
  bridge->SimulateInputDeviceEvent(key_down);

  bool saw_repeat = false;
  for (int i = 0; i < 40; ++i) {
    for (const auto& k : input->Keys()) {
      if (k.evdev_code == 30u && k.is_repeat) {
        saw_repeat = true;
        break;
      }
    }
    if (saw_repeat) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  EXPECT_TRUE(saw_repeat) << "Maintenance timer failed to auto-fire key-hold repeat";

  key_down.SetDown(false);
  bridge->SimulateInputDeviceEvent(key_down);
  EXPECT_EQ(::Finalize(), 0);
}

TEST_F(CoreCApiTest, ClipboardSyncPrivacyDefaultAndChangeConfigGating) {
  RegisterRequiredSevenCallbacks();
  LoopbackServiceBridge* bridge = nullptr;
  InjectTestDeps(&bridge);
  ASSERT_EQ(::Initialize(), 0);
  ASSERT_EQ(::ConnectToService(), 0);

  // Privacy-safe default: clipboard sync is OFF until enabled.
  EXPECT_FALSE(GlobalCoreHandler().IsClipboardSyncEnabled());
  const std::vector<uint8_t> secret = {'s', 'e', 'c', 'r', 'e', 't'};
  bridge->SimulateClipboardUpdate("text/plain", "hmd", secret);
  {
    std::lock_guard<std::mutex> l(rec_->mu);
    EXPECT_TRUE(rec_->clipboard_mimes.empty());
  }

  // Enabling via ChangeConfigEvent({"contents":"{\"clipboard\":true}"}) activates remote sync!
  const std::string enable_ev = R"({"contents":"{\"clipboard\":true}"})";
  (void)::SendJsonEvent("ChangeConfigEvent", 17, enable_ev.c_str(), enable_ev.size());
  EXPECT_TRUE(GlobalCoreHandler().IsClipboardSyncEnabled());
  bridge->SimulateClipboardUpdate("text/plain", "hmd", secret);
  {
    std::lock_guard<std::mutex> l(rec_->mu);
    ASSERT_EQ(rec_->clipboard_mimes.size(), 1u);
    EXPECT_EQ(rec_->clipboard_mimes[0], "text/plain");
  }

  // Disabling via nested desktop.clipboard=false stops sync immediately!
  const std::string disable_ev = R"({"contents":"{\"desktop\":{\"clipboard\":false}}"})";
  bridge->SimulateReceiveJsonEvent("ChangeConfigEvent", disable_ev);
  GlobalCoreHandler().WaitForPendingTasks();
  EXPECT_FALSE(GlobalCoreHandler().IsClipboardSyncEnabled());
  bridge->SimulateClipboardUpdate("text/plain", "hmd", secret);
  {
    std::lock_guard<std::mutex> l(rec_->mu);
    EXPECT_EQ(rec_->clipboard_mimes.size(), 1u);
  }
  EXPECT_EQ(::Finalize(), 0);
}

class ReentrantErrorStopBackend final : public ICaptureBackend {
 public:
  ~ReentrantErrorStopBackend() override { StopAll(); }

  [[nodiscard]] std::string_view Name() const noexcept override { return "reentrant-err-test"; }

  std::vector<DisplayInfo> EnumerateDisplays() override {
    DisplayInfo d{};
    d.type = DisplayType::kPhysical;
    d.primary = true;
    d.id = MakeCaptureObjectId(1u, DisplayType::kPhysical);
    d.name = "Reentrant Test Display";
    d.supported_resolutions.push_back(DisplayModeInfo{1920.0, 1080.0, true, 1.0});
    d.refresh_rate = 60;
    return {d};
  }

  bool StartCapture(uint64_t object_id, double, double, int32_t, FrameCallback,
                    ErrorStoppedCallback on_error_stopped, SizeChangeCallback) override {
    StopAll();
    std::lock_guard<std::mutex> lock(mutex_);
    active_ = true;
    {
      std::lock_guard<std::mutex> wl(wait_mu_);
      trigger_error_ = false;
      stop_requested_ = false;
    }
    worker_ = std::thread([this, object_id, cb = std::move(on_error_stopped)]() {
      worker_tid_.store(std::hash<std::thread::id>{}(std::this_thread::get_id()),
                        std::memory_order_release);
      {
        std::unique_lock<std::mutex> l(wait_mu_);
        wait_cv_.wait(l, [this]() { return trigger_error_ || stop_requested_; });
        if (stop_requested_) return;
      }
      if (cb) cb(object_id);
      std::unique_lock<std::mutex> l(wait_mu_);
      wait_cv_.wait(l, [this]() { return stop_requested_; });
    });
    return true;
  }

  void TriggerAsyncError() {
    {
      std::lock_guard<std::mutex> wl(wait_mu_);
      trigger_error_ = true;
    }
    wait_cv_.notify_all();
  }

  void StopCapture(uint64_t) override { StopAll(); }

  void StopAll() override {
    std::thread to_join;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!active_) return;
      active_ = false;
      {
        std::lock_guard<std::mutex> wl(wait_mu_);
        stop_requested_ = true;
      }
      wait_cv_.notify_all();
      to_join = std::move(worker_);
    }
    if (to_join.joinable()) {
      // If called synchronously from worker_ itself, join() throws EDEADLK -> std::terminate!
      to_join.join();
    }
  }

  void SetShowCursor(bool) override {}
  void RequestPermission(bool) override {}

  [[nodiscard]] size_t WorkerTidHash() const noexcept {
    return worker_tid_.load(std::memory_order_acquire);
  }

 private:
  std::mutex mutex_;
  std::mutex wait_mu_;
  std::condition_variable wait_cv_;
  bool active_ = false;
  bool trigger_error_ = false;
  bool stop_requested_ = false;
  std::thread worker_;
  std::atomic<size_t> worker_tid_{0};
};

struct ReentrantStopState {
  std::mutex mu;
  std::condition_variable cv;
  bool done = false;
  uint64_t stopped_id = 0;
  size_t cb_tid_hash = 0;
};

ReentrantStopState* g_reentrant_state = nullptr;

void OnErrStoppedReentrant(uint64_t object_id) {
  const size_t tid = std::hash<std::thread::id>{}(std::this_thread::get_id());
  // Reentrantly call StopCapture + StopCaptureAll from inside the error-stopped callback!
  ::StopCapture(object_id);
  ::StopCaptureAll();
  if (g_reentrant_state != nullptr) {
    {
      std::lock_guard<std::mutex> l(g_reentrant_state->mu);
      g_reentrant_state->stopped_id = object_id;
      g_reentrant_state->cb_tid_hash = tid;
      g_reentrant_state->done = true;
    }
    g_reentrant_state->cv.notify_all();
  }
}

TEST_F(CoreCApiTest, AsyncCaptureErrorStoppedAllowsReentrantStopWithoutDeadlock) {
  RegisterRequiredSevenCallbacks();
  ::SetCaptureErrorStoppedCallback(&OnErrStoppedReentrant);

  ReentrantStopState st{};
  g_reentrant_state = &st;
  struct ScopeReset {
    ~ScopeReset() {
      (void)::Finalize();
      g_reentrant_state = nullptr;
    }
  } scope_reset;

  auto cap = std::make_unique<ReentrantErrorStopBackend>();
  ReentrantErrorStopBackend* raw_cap = cap.get();
  CoreHandlerDependencies deps{};
  deps.service_bridge = std::make_unique<LoopbackServiceBridge>("reent01");
  deps.capture_backend = std::move(cap);
  deps.virtual_display_backend = CreateHeadlessVirtualDisplayBackend();
  deps.input_backend = std::make_unique<MockInputBackend>();
  deps.clipboard_backend = std::make_unique<MockClipboardBackend>();
  deps.gpu_monitor_backend = std::make_unique<MockGpuMonitorBackend>(GpuMetricsSample{});
  GlobalCoreHandler().ConfigureDependencies(std::move(deps));

  ASSERT_EQ(::Initialize(), 0);
  const uint64_t did = raw_cap->EnumerateDisplays()[0].id;
  ASSERT_TRUE(::StartCapture(did, 1920.0, 1080.0, 60));
  raw_cap->TriggerAsyncError();

  {
    std::unique_lock<std::mutex> l(st.mu);
    ASSERT_TRUE(st.cv.wait_for(l, std::chrono::seconds(2), [&]() { return st.done; }));
  }
  EXPECT_EQ(st.stopped_id, did);
  EXPECT_NE(st.cb_tid_hash, 0u);
  EXPECT_NE(st.cb_tid_hash, raw_cap->WorkerTidHash());

  EXPECT_EQ(::Finalize(), 0);
  g_reentrant_state = nullptr;
}

class BlockingStartCaptureBackend final : public ICaptureBackend {
 public:
  ~BlockingStartCaptureBackend() override { StopAll(); }

  [[nodiscard]] std::string_view Name() const noexcept override { return "blocking-portal-sim"; }

  std::vector<DisplayInfo> EnumerateDisplays() override {
    DisplayInfo d{};
    d.type = DisplayType::kPhysical;
    d.primary = true;
    d.id = MakeCaptureObjectId(1u, DisplayType::kPhysical);
    d.name = "Portal Sim Display";
    d.supported_resolutions.push_back(DisplayModeInfo{1920.0, 1080.0, true, 1.0});
    d.refresh_rate = 60;
    return {d};
  }

  bool StartCapture(uint64_t, double, double, int32_t, FrameCallback, ErrorStoppedCallback,
                    SizeChangeCallback) override {
    std::unique_lock<std::mutex> lock(mu_);
    entered_start_ = true;
    cv_.notify_all();
    // Simulate a 10 s blocking GNOME portal consent wait interrupted immediately by StopAll().
    (void)cv_.wait_for(lock, std::chrono::seconds(10), [this]() { return cancelled_; });
    return !cancelled_;
  }

  void StopCapture(uint64_t) override { StopAll(); }

  void StopAll() override {
    {
      std::lock_guard<std::mutex> lock(mu_);
      cancelled_ = true;
    }
    cv_.notify_all();
  }

  void SetShowCursor(bool) override {}
  void RequestPermission(bool) override {}

  bool WaitUntilEnteredStart() {
    std::unique_lock<std::mutex> lock(mu_);
    return cv_.wait_for(lock, std::chrono::seconds(2), [this]() { return entered_start_; });
  }

 private:
  std::mutex mu_;
  std::condition_variable cv_;
  bool entered_start_ = false;
  bool cancelled_ = false;
};

TEST_F(CoreCApiTest, BlockingStartInterruptedImmediatelyByFinalizeWithoutHanging) {
  RegisterRequiredSevenCallbacks();
  auto cap = std::make_unique<BlockingStartCaptureBackend>();
  BlockingStartCaptureBackend* raw_cap = cap.get();

  CoreHandlerDependencies deps{};
  deps.service_bridge = std::make_unique<LoopbackServiceBridge>("block01");
  deps.capture_backend = std::move(cap);
  deps.virtual_display_backend = CreateHeadlessVirtualDisplayBackend();
  deps.input_backend = std::make_unique<MockInputBackend>();
  deps.clipboard_backend = std::make_unique<MockClipboardBackend>();
  deps.gpu_monitor_backend = std::make_unique<MockGpuMonitorBackend>(GpuMetricsSample{});
  deps.enable_maintenance_timer = true;
  deps.maintenance_tick_interval_ms = 10;
  GlobalCoreHandler().ConfigureDependencies(std::move(deps));

  ASSERT_EQ(::Initialize(), 0);
  const uint64_t did = raw_cap->EnumerateDisplays()[0].id;

  std::atomic<bool> start_result{true};
  std::thread start_thread([&]() {
    start_result.store(::StartCapture(did, 1920.0, 1080.0, 60), std::memory_order_release);
  });

  ASSERT_TRUE(raw_cap->WaitUntilEnteredStart());
  // Allow MaintenanceLoop to tick while StartCapture is blocked inside portal wait.
  std::this_thread::sleep_for(std::chrono::milliseconds(30));

  const auto t0 = std::chrono::steady_clock::now();
  EXPECT_EQ(::Finalize(), 0);
  start_thread.join();
  const auto elapsed_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
          .count();

  EXPECT_FALSE(start_result.load(std::memory_order_acquire));
  EXPECT_LT(elapsed_ms, 1500) << "Finalize hung waiting on blocked StartCapture (" << elapsed_ms
                              << " ms)";
}

TEST_F(CoreCApiTest, WaitForPendingTasksAfterStopAndMonitorLifecycleFinalizeRace) {
  // 1. WaitForPendingTasks after Finalize must return immediately with zero hang.
  RegisterRequiredSevenCallbacks();
  InjectTestDeps();
  ASSERT_EQ(::Initialize(), 0);
  EXPECT_EQ(::Finalize(), 0);
  const auto t0 = std::chrono::steady_clock::now();
  GlobalCoreHandler().WaitForPendingTasks();
  const auto elapsed_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - t0)
          .count();
  EXPECT_LT(elapsed_ms, 500);

  // 2. Concurrent WaitForPendingTasks + StartGPUMonitor + SetClipboardSyncEnabled racing with
  // Finalize() and CoreHandler destruction must never deadlock or UAF under ASan/TSan.
  for (int cycle = 0; cycle < 4; ++cycle) {
    auto handler = std::make_unique<CoreHandler>();
    handler->SetConnectToServiceCallback(&OnConnect);
    handler->SetDisconnectFromServiceCallback(&OnDisconnect);
    handler->SetReceiveJsonEventCallback(&OnJson);
    handler->SetCaptureSourceSizeChangeCallback(&OnSizeChange);
    handler->SetCaptureErrorStoppedCallback(&OnErrStopped);
    handler->SetUpdateGPUUtilizationCallback(&OnGpuUtil);
    handler->SetUpdateClipboardCallback(&OnClipboard);

    CoreHandlerDependencies deps{};
    deps.service_bridge = std::make_unique<LoopbackServiceBridge>("life01");
    deps.capture_backend = std::make_unique<SyntheticTestCapture>();
    deps.virtual_display_backend = CreateHeadlessVirtualDisplayBackend();
    deps.input_backend = std::make_unique<MockInputBackend>();
    deps.clipboard_backend = std::make_unique<MockClipboardBackend>();
    deps.gpu_monitor_backend = std::make_unique<MockGpuMonitorBackend>(GpuMetricsSample{
        .valid = true,
        .gpu_name = "Race GPU",
        .driver_version = "580.00",
        .percent_3d = 15.0,
        .percent_encode = 5.0,
        .percent_memory = 25.0,
    });
    deps.gpu_poll_interval_ms = 5;
    handler->ConfigureDependencies(std::move(deps));
    ASSERT_EQ(handler->Initialize(), 0);

    std::atomic<bool> stop{false};
    std::thread t_wait([&]() {
      while (!stop.load(std::memory_order_relaxed)) {
        handler->WaitForPendingTasks();
      }
    });
    std::thread t_monitors([&]() {
      GPUInfo info{};
      bool clip_on = true;
      while (!stop.load(std::memory_order_relaxed)) {
        handler->StartGPUMonitor(&info);
        handler->SetClipboardSyncEnabled(clip_on);
        clip_on = !clip_on;
        handler->StopGPUMonitor();
      }
    });

    std::this_thread::sleep_for(std::chrono::milliseconds(15));
    EXPECT_EQ(handler->Finalize(), 0);
    stop.store(true, std::memory_order_relaxed);
    t_wait.join();
    t_monitors.join();
    // Immediately destroy CoreHandler right after Finalize: zero zombie threads referencing `this`!
    handler.reset();
  }
}

}  // namespace
}  // namespace openpico::capture
