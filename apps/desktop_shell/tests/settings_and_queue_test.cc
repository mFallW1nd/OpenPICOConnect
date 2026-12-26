#include <gtest/gtest.h>
#include <unistd.h>

#ifdef OPENPICO_HAS_ZLIB
#include <zlib.h>
#endif

#include <atomic>
#include <filesystem>
#include <fstream>
#include <nlohmann/json.hpp>
#include <string>
#include <vector>

#include "openpico/shell/asset_resolver.h"
#include "openpico/shell/cli_args.h"
#include "openpico/shell/ipc_channels.h"
#include "openpico/shell/preload_script.h"
#include "openpico/shell/service_supervisor.h"
#include "openpico/shell/settings_store.h"
#include "openpico/shell/tray_strings.h"
#include "openpico/shell/virtual_display_queue.h"

namespace openpico::shell {
namespace {

using nlohmann::json;

class ScopedTempDir {
 public:
  ScopedTempDir() {
    static std::atomic<uint64_t> counter{0};
    const uint64_t id = counter.fetch_add(1, std::memory_order_relaxed);
    path_ = std::filesystem::temp_directory_path() /
            ("openpico_shell_test_" + std::to_string(static_cast<long long>(::getpid())) + "_" +
             std::to_string(id));
    std::filesystem::create_directories(path_);
  }
  ~ScopedTempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path_, ec);
  }
  [[nodiscard]] const std::filesystem::path& Path() const { return path_; }

 private:
  std::filesystem::path path_;
};

TEST(SettingsStoreTest, DefaultsAndAtomicRoundTrip) {
  ScopedTempDir tmp;
  SettingsStore store(tmp.Path());

  const json defaults = store.LoadSettings();
  ASSERT_TRUE(defaults.is_object());
  EXPECT_EQ(defaults["audio"]["volume"], 80);
  EXPECT_EQ(defaults["audio"]["output"], "both");
  EXPECT_EQ(defaults["general"]["closeToTray"], true);
  EXPECT_EQ(defaults["general"]["confirmWirelessConnect"], true);
  EXPECT_EQ(defaults["general"]["language"], "zh-Hans-CN");
  EXPECT_EQ(defaults["game"]["resolution"], "sd");
  EXPECT_EQ(defaults["game"]["codec"], "avc");
  EXPECT_EQ(defaults["game"]["refreshRate"], 72);
  EXPECT_EQ(defaults["game"]["bitDepth"], 8);

  json modified = SettingsStore::ApplyMutation(defaults, "game", {"resolution"}, "legendplus");
  modified = SettingsStore::ApplyMutation(modified, "game", {"codec", "bitDepth"},
                                          json::array({"hevc", 10}));
  modified = SettingsStore::ApplyMutation(modified, "game", {"bitrate", "legendplus"}, 450);
  modified = SettingsStore::ApplyMutation(modified, "desktop", {"privacyMode"}, true);
  ASSERT_TRUE(store.SaveSettings(modified));

  const json reloaded = store.LoadSettings();
  EXPECT_EQ(reloaded["game"]["resolution"], "legendplus");
  EXPECT_EQ(reloaded["game"]["codec"], "hevc");
  EXPECT_EQ(reloaded["game"]["bitDepth"], 10);
  EXPECT_EQ(reloaded["game"]["bitrate"]["legendplus"], 450);
  EXPECT_EQ(reloaded["desktop"]["privacyMode"], true);
}

TEST(SettingsStoreTest, ValidationClampsAndMigratesLegacyVideo) {
  json raw = {
      {"game",
       {{"resolution", "bogus_tier"},
        {"codec", "vp9"},
        {"bitDepth", 12},
        {"refreshRate", 240},
        {"sharpenRate", 250},
        {"gamma", 9.9},
        {"bitrate", {{"ultra", 5000}}}}},
      {"desktop", {{"sharpenRate", -10}, {"mipmapBias", 99}}},
      {"audio", {{"volume", 500}, {"output", "invalid"}}},
      {"lab", {{"controllerSensitivity", -5}, {"dpvrClarityMode", 9}}},
  };
  const json normalized = SettingsStore::ValidateAndNormalizeSettings(raw);
  EXPECT_EQ(normalized["game"]["resolution"], "sd");
  EXPECT_EQ(normalized["game"]["codec"], "avc");
  EXPECT_EQ(normalized["game"]["bitDepth"], 8);
  EXPECT_EQ(normalized["game"]["refreshRate"], 72);
  EXPECT_LE(normalized["game"]["sharpenRate"].get<double>(), 100.0);
  EXPECT_LE(normalized["game"]["gamma"].get<double>(), 2.0);
  EXPECT_LE(normalized["game"]["bitrate"]["ultra"].get<int32_t>(), 1000);
  EXPECT_GE(normalized["desktop"]["sharpenRate"].get<double>(), 0.0);
  EXPECT_EQ(normalized["audio"]["output"], "both");
  EXPECT_LE(normalized["audio"]["volume"].get<int32_t>(), 100);
  EXPECT_GE(normalized["lab"]["controllerSensitivity"].get<int32_t>(), 0);
  EXPECT_EQ(normalized["lab"]["dpvrClarityMode"], 3);
}

TEST(SettingsStoreTest, ExactWp8WireTransforms) {
  // SharpenRate cap at 0.95 for both game and desktop (WP-8 §8.3).
  EXPECT_NEAR(SettingsStore::NormalizeSharpenRateForWire(0.0), 0.0, 1e-6);
  EXPECT_NEAR(SettingsStore::NormalizeSharpenRateForWire(80.0), 0.80, 1e-6);
  EXPECT_NEAR(SettingsStore::NormalizeSharpenRateForWire(94.0), 0.94, 1e-6);
  EXPECT_NEAR(SettingsStore::NormalizeSharpenRateForWire(95.0), 0.95, 1e-6);
  EXPECT_NEAR(SettingsStore::NormalizeSharpenRateForWire(100.0), 0.95, 1e-6);

  // Max bitrate per codec/resolution.
  EXPECT_EQ(SettingsStore::MaxBitrateMbps("avc", "ultra"), 1000);
  EXPECT_EQ(SettingsStore::MaxBitrateMbps("avc", "smooth"), 600);
  EXPECT_EQ(SettingsStore::MaxBitrateMbps("avc", "sd"), 600);
  EXPECT_EQ(SettingsStore::MaxBitrateMbps("hevc", "ultra"), 600);
  EXPECT_EQ(SettingsStore::MaxBitrateMbps("av1", "legendplus"), 600);

  // All 8 resolution tiers.
  EXPECT_EQ(SettingsStore::ResolutionToPerEyePixels("smooth"), 1728);
  EXPECT_EQ(SettingsStore::ResolutionToPerEyePixels("sd"), 1920);
  EXPECT_EQ(SettingsStore::ResolutionToPerEyePixels("hd"), 2208);
  EXPECT_EQ(SettingsStore::ResolutionToPerEyePixels("ultra"), 2592);
  EXPECT_EQ(SettingsStore::ResolutionToPerEyePixels("uhd"), 3120);
  EXPECT_EQ(SettingsStore::ResolutionToPerEyePixels("uhdplus"), 3480);
  EXPECT_EQ(SettingsStore::ResolutionToPerEyePixels("legend"), 4320);
  EXPECT_EQ(SettingsStore::ResolutionToPerEyePixels("legendplus"), 5184);

  // All 3 DPVR clarity modes.
  EXPECT_EQ(SettingsStore::DpvrClarityToDimensions(1), std::make_pair(2800, 2588));
  EXPECT_EQ(SettingsStore::DpvrClarityToDimensions(2), std::make_pair(4200, 3882));
  EXPECT_EQ(SettingsStore::DpvrClarityToDimensions(3), std::make_pair(5600, 5176));

  // Controller sensitivity round(0.5 * val).
  EXPECT_EQ(SettingsStore::NormalizeControllerSensitivityForWire(50.0), 25);
  EXPECT_EQ(SettingsStore::NormalizeControllerSensitivityForWire(75.0), 38);
  EXPECT_EQ(SettingsStore::NormalizeControllerSensitivityForWire(100.0), 50);

  // Non-DPVR gamma scales by 0.9; DPVR sends raw dpvrGamma.
  json s = SettingsStore::DefaultSettings();
  s["game"]["sharpenRate"] = 100;
  s["desktop"]["sharpenRate"] = 98;
  s["game"]["gamma"] = 1.0;
  s["lab"]["dpvrMode"] = false;
  s["lab"]["dpvrGamma"] = 1.3;
  s["lab"]["controllerSensitivity"] = 75;
  EXPECT_NEAR(SettingsStore::NormalizeGammaForWire(s), 0.9, 1e-6);

  const json game_wire = SettingsStore::BuildGameConfigWire(s, true);
  EXPECT_NEAR(game_wire["sharpenRate"].get<double>(), 0.95, 1e-6);
  EXPECT_NEAR(game_wire["gamma"].get<double>(), 0.9, 1e-6);
  EXPECT_EQ(game_wire["controllerSensitivity"], 38);
  EXPECT_EQ(game_wire["performancePanel"], true);

  const json desk_wire = SettingsStore::BuildDesktopConfigWire(s);
  EXPECT_NEAR(desk_wire["sharpenRate"].get<double>(), 0.95, 1e-6);

  s["lab"]["dpvrMode"] = true;
  EXPECT_NEAR(SettingsStore::NormalizeGammaForWire(s), 1.3, 1e-6);

  // Audio volume -> micVolume.
  const json audio_wire = SettingsStore::BuildAudioConfigWire(s);
  EXPECT_EQ(audio_wire["micVolume"], 80);

  // Flat connect config (WP-8 §6.1 `lc()`): guest mode strips token; verified keeps token.
  const json conn_guest = SettingsStore::BuildConnectConfigWire(s, true, "tok123");
  EXPECT_EQ(conn_guest["verification"], false);
  EXPECT_EQ(conn_guest["token"], "");

  const json conn_verified = SettingsStore::BuildConnectConfigWire(s, false, "tok123");
  EXPECT_EQ(conn_verified["verification"], true);
  EXPECT_EQ(conn_verified["token"], "tok123");
}

TEST(SettingsStoreTest, AuxiliaryFilesAndSwiftIniAndPosePresets) {
  ScopedTempDir tmp;
  SettingsStore store(tmp.Path());

  EXPECT_EQ(store.LoadDiscoveryMode(), "public");
  ASSERT_TRUE(store.SaveDiscoveryMode("private"));
  EXPECT_EQ(store.LoadDiscoveryMode(), "private");

  EXPECT_TRUE(store.LoadGuestMode());
  ASSERT_TRUE(store.SaveGuestMode(false));
  EXPECT_FALSE(store.LoadGuestMode());

  EXPECT_EQ(store.LoadVersion(), "");
  ASSERT_TRUE(store.SaveVersion("20.6.7"));
  EXPECT_EQ(store.LoadVersion(), "20.6.7");

  // 14-joint swift.ini round-trip & bodyTracker wire serialization.
  json bones = store.LoadBoneSettings();
  EXPECT_EQ(bones.size(), 14U);
  EXPECT_EQ(bones["Waist"], 1);
  EXPECT_EQ(bones["LeftHip"], 0);
  bones["LeftHip"] = 1;
  bones["Chest"] = 0;
  ASSERT_TRUE(store.SaveBoneSettings(bones));
  const json reloaded_bones = store.LoadBoneSettings();
  EXPECT_EQ(reloaded_bones["LeftHip"], 1);
  EXPECT_EQ(reloaded_bones["Chest"], 0);

  const json wire = SettingsStore::BuildBodyTrackerWire(reloaded_bones);
  ASSERT_TRUE(wire.is_array());
  ASSERT_EQ(wire.size(), 14U);
  EXPECT_EQ(wire[0]["jointType"], 0);
  EXPECT_EQ(wire[0]["enableFlag"], true);
  EXPECT_EQ(wire[1]["jointType"], 1);
  EXPECT_EQ(wire[1]["enableFlag"], true);
  EXPECT_EQ(wire[5]["jointType"], 9);
  EXPECT_EQ(wire[5]["enableFlag"], false);
  EXPECT_EQ(wire[13]["jointType"], 21);

  // Virtual display cache.
  VirtualDisplayCacheEntry vd{};
  vd.display_id = "2001";
  vd.width = 2560;
  vd.height = 1440;
  vd.frame_rate = 90;
  ASSERT_TRUE(store.UpsertVirtualDisplay("0", vd));
  auto loaded_vds = store.LoadVirtualDisplays("0");
  ASSERT_EQ(loaded_vds.size(), 1U);
  EXPECT_EQ(loaded_vds[0].display_id, "2001");
  EXPECT_EQ(loaded_vds[0].frame_rate, 90);
  ASSERT_TRUE(store.RemoveVirtualDisplay("0", "2001"));
  EXPECT_TRUE(store.LoadVirtualDisplays("0").empty());

  // Controller pose presets & save/load.
  for (const std::string_view preset : {"tr", "rr", "nr", "ir", "sr"}) {
    const auto pair = SettingsStore::BuiltinPosePreset(preset, "pico4");
    EXPECT_TRUE(std::isfinite(pair.left.x));
    EXPECT_TRUE(std::isfinite(pair.right.yaw));
  }
  ControllerPosePair custom{};
  custom.left.x = 12.5;
  custom.left.yaw = -4.25;
  custom.right.z = 3.0;
  ASSERT_TRUE(store.SaveControllerPose("game123", custom));
  const auto loaded_pose = store.LoadControllerPose("game123", "pico4");
  EXPECT_NEAR(loaded_pose.left.x, 12.5, 1e-6);
  EXPECT_NEAR(loaded_pose.left.yaw, -4.25, 1e-6);
  EXPECT_NEAR(loaded_pose.right.z, 3.0, 1e-6);
}

TEST(VirtualDisplayQueueTest, SerializationCompactionAndNvGpuDeferredFlush) {
  VirtualDisplayQueue q;

  // Enqueue 2 items: first dispatches immediately, second waits.
  VirtualDisplayRequestItem r1{"req-1", 60, 101, false};
  VirtualDisplayRequestItem r2{"req-2", 90, 102, true};
  const auto d1 = q.Enqueue(r1);
  ASSERT_TRUE(d1.has_value());
  EXPECT_EQ(d1->internal_id, 101U);
  EXPECT_TRUE(q.IsBuffering());

  const auto d2 = q.Enqueue(r2);
  EXPECT_FALSE(d2.has_value());
  EXPECT_EQ(q.QueueSize(), 1U);

  // Buffer WP-8 canonical nested display_info events: canceling add->remove for display 50,
  // remove->add for display 60, stale layout/connected-state for removed display 50,
  // and surviving layout for display 60.
  EXPECT_FALSE(q.InterceptEvent("UpdateDisplayLayoutEvent",
                                R"({"display_info":{"display_id":"50","origin_x":100}})")
                   .has_value());
  EXPECT_FALSE(q.InterceptEvent("UpdateDisplayEvent",
                                R"({"add_flag":true,"display_info":{"display_id":"50"}})")
                   .has_value());
  EXPECT_FALSE(q.InterceptEvent("UpdateDisplayEvent",
                                R"({"add_flag":false,"display_info":{"display_id":"50"}})")
                   .has_value());
  EXPECT_FALSE(q.InterceptEvent("UpdateDisplayEvent",
                                R"({"add_flag":false,"display_info":{"display_id":"60"}})")
                   .has_value());
  EXPECT_FALSE(q.InterceptEvent("UpdateDisplayEvent",
                                R"({"add_flag":true,"display_info":{"display_id":"60"}})")
                   .has_value());
  EXPECT_FALSE(q.InterceptEvent("UpdateMainDisplayEvent",
                                R"({"display_info":[{"display_id":"1","display_name":"Main"}]})")
                   .has_value());
  EXPECT_FALSE(
      q.InterceptEvent("UpdateDisplayConnectedStateEvent",
                       R"({"display_info":{"display_id":"50","connected":true}})")
          .has_value());
  EXPECT_FALSE(q.InterceptEvent("UpdateDisplayLayoutEvent",
                                R"({"display_info":{"display_id":"60","origin_x":1920}})")
                   .has_value());

  // Complete r1 (non-NV): flushes immediately and dispatches r2.
  const auto batch1 = q.OnAddCompleted(R"({"request_id":"req-1","result":"kResultSuccess"})",
                                       true, 1000);
  ASSERT_TRUE(batch1.has_value());
  ASSERT_TRUE(batch1->response_event.has_value());
  EXPECT_EQ(batch1->response_event->type, "AddVirtualDisplayResponse");
  ASSERT_TRUE(batch1->next_dispatch.has_value());
  EXPECT_EQ(batch1->next_dispatch->internal_id, 102U);

  // Surviving ordered events: display 60 add -> display 60 layout -> main display.
  ASSERT_EQ(batch1->ordered_events.size(), 3U);
  EXPECT_EQ(batch1->ordered_events[0].type, "UpdateDisplayEvent");
  EXPECT_NE(batch1->ordered_events[0].contents.find("\"60\""), std::string::npos);
  EXPECT_EQ(batch1->ordered_events[1].type, "UpdateDisplayLayoutEvent");
  EXPECT_NE(batch1->ordered_events[1].contents.find("\"60\""), std::string::npos);
  EXPECT_EQ(batch1->ordered_events[2].type, "UpdateMainDisplayEvent");

  // Complete r2 (nv_gpu_only=true): defers flush for 10,000 ms!
  const auto batch2_imm = q.OnAddCompleted(R"({"request_id":"req-2","result":"kResultSuccess"})",
                                           true, 2000);
  EXPECT_FALSE(batch2_imm.has_value());
  EXPECT_FALSE(q.Tick(11999).has_value());

  // Tick at 12,000 ms fires the deferred flush!
  const auto batch2_late = q.Tick(12000);
  ASSERT_TRUE(batch2_late.has_value());
  ASSERT_TRUE(batch2_late->response_event.has_value());
  EXPECT_FALSE(q.IsBuffering());

  // Verify early flush trigger when "Internal Display" is restored on NV-GPU-only.
  VirtualDisplayRequestItem r3{"req-3", 60, 103, true};
  ASSERT_TRUE(q.Enqueue(r3).has_value());
  EXPECT_FALSE(q.OnAddCompleted(R"({"request_id":"req-3","result":"kResultSuccess"})",
                                true, 20000)
                   .has_value());
  const auto early = q.InterceptEvent(
      "UpdateMainDisplayEvent",
      R"({"display_info":[{"display_id":"1","display_name":"Internal Display"}]})");
  ASSERT_TRUE(early.has_value());
  EXPECT_FALSE(q.IsBuffering());
}

TEST(AssetResolverTest, ValidAssetsAndStrictSecurityRejections) {
  ScopedTempDir tmp;
  const auto ui_root = tmp.Path() / "dist";
  const auto outside = tmp.Path() / "secret.txt";
  std::filesystem::create_directories(ui_root / "assets");

  {
    std::ofstream f(ui_root / "index.html");
    f << "<!doctype html><html><body>ok</body></html>";
  }
  {
    std::ofstream f(ui_root / "assets" / "main.js");
    f << "console.log('ok');";
  }
  {
    std::ofstream f(outside);
    f << "TOP_SECRET";
  }
  std::filesystem::create_symlink(outside, ui_root / "assets" / "escape.js");

  AssetResolver resolver(ui_root);
  EXPECT_TRUE(resolver.HasIndexHtml());

  const auto idx = resolver.LoadUri("openpico://app/index.html");
  ASSERT_TRUE(idx.has_value());
  EXPECT_EQ(idx->mime_type, "text/html; charset=utf-8");
  EXPECT_GT(idx->bytes.size(), 10U);

  const auto root_default = resolver.LoadUri("openpico://app/");
  ASSERT_TRUE(root_default.has_value());
  EXPECT_EQ(root_default->file_path, idx->file_path);

  const auto js = resolver.LoadUri("openpico://app/assets/main.js?v=1#hash");
  ASSERT_TRUE(js.has_value());
  EXPECT_EQ(js->mime_type, "application/javascript; charset=utf-8");

  // Strict security rejections:
  EXPECT_FALSE(resolver.ResolveUriPath("http://app/index.html").has_value());
  EXPECT_FALSE(resolver.ResolveUriPath("openpico://evil/index.html").has_value());
  EXPECT_FALSE(resolver.ResolveUriPath("openpico://app/../secret.txt").has_value());
  EXPECT_FALSE(resolver.ResolveUriPath("openpico://app/%2e%2e/secret.txt").has_value());
  EXPECT_FALSE(resolver.ResolveUriPath("openpico://app/assets\\main.js").has_value());
  EXPECT_FALSE(resolver.ResolveUriPath("openpico://app/index.html%00.js").has_value());
  EXPECT_FALSE(resolver.ResolveUriPath("openpico://app/assets/escape.js").has_value());
}

TEST(PreloadScriptTest, ExposesExact111WindowApisAnd12LinuxExtensions) {
  const std::string js = BuildPreloadScript({"cn", "main", "linux"});
  EXPECT_NE(js.find("Object.defineProperty(window, 'apis'"), std::string::npos);
  EXPECT_NE(js.find("Object.defineProperty(window, 'openpicoLinux'"), std::string::npos);
  EXPECT_NE(js.find("window.__openpicoResolve"), std::string::npos);
  EXPECT_NE(js.find("window.__openpicoEmit"), std::string::npos);
  EXPECT_NE(js.find("window.__openpicoLinuxEmit"), std::string::npos);

  for (const auto method : kHelperMethods) {
    EXPECT_NE(js.find(std::string(method) + ":"), std::string::npos) << method;
  }
  for (const auto& entry : kInvokeChannels) {
    EXPECT_NE(js.find(std::string(entry.js_method) + ":"), std::string::npos) << entry.js_method;
  }
  for (const auto& entry : kFunctionalSendChannels) {
    EXPECT_NE(js.find(std::string(entry.js_method) + ":"), std::string::npos) << entry.js_method;
  }
  for (const auto& entry : kTelemetrySendChannels) {
    EXPECT_NE(js.find(std::string(entry.js_method) + ":"), std::string::npos) << entry.js_method;
  }
  for (const auto& entry : kLinuxExtensionInvokeChannels) {
    EXPECT_NE(js.find(std::string(entry.js_method) + ":"), std::string::npos) << entry.js_method;
  }
}

TEST(PreloadScriptTest, CustomTitlebarPolicyAndWindowDragBridge) {
  EXPECT_EQ(kMainWindowWidth, 990);
  EXPECT_EQ(kMainWindowHeight, 600);
  EXPECT_EQ(kOffscreenWindowWidth, 880);
  EXPECT_EQ(kOffscreenWindowHeight, 600);

  EXPECT_TRUE(ShouldUseCustomTitlebar(true, nullptr));
  EXPECT_TRUE(ShouldUseCustomTitlebar(true, ""));
  EXPECT_TRUE(ShouldUseCustomTitlebar(true, "0"));
  EXPECT_FALSE(ShouldUseCustomTitlebar(true, "1"));
  EXPECT_FALSE(ShouldUseCustomTitlebar(false, nullptr));
  EXPECT_FALSE(ShouldUseCustomTitlebar(false, "0"));
  EXPECT_FALSE(ShouldUseCustomTitlebar(false, "1"));

  PreloadConfig frameless_cfg{};
  frameless_cfg.has_custom_titlebar = true;
  const std::string js_custom = BuildPreloadScript(frameless_cfg);
  EXPECT_NE(js_custom.find("const HAS_CUSTOM_TITLEBAR = true;"), std::string::npos);
  EXPECT_NE(js_custom.find("Object.defineProperty(window, '__OPENPICO_LINUX__'"),
            std::string::npos);
  EXPECT_NE(js_custom.find("hasCustomTitlebar: HAS_CUSTOM_TITLEBAR"), std::string::npos);
  EXPECT_NE(js_custom.find("startWindowDrag: () => { sendNative('window-start-drag', []); }"),
            std::string::npos);
  EXPECT_NE(
      js_custom.find(
          "setThemeBackground: (theme) => { sendNative('set-theme-background', [theme]); }"),
      std::string::npos);
  EXPECT_NE(js_custom.find("linux:get-optimal-config"), std::string::npos);
  EXPECT_NE(js_custom.find("linux:apply-optimal-config"), std::string::npos);
  EXPECT_NE(js_custom.find("getOptimalConfig: () => invokeNative('linuxInvoke', "
                           "'linux:get-optimal-config', [])"),
            std::string::npos);
  EXPECT_NE(js_custom.find("applyOptimalConfig: () => invokeNative('linuxInvoke', "
                           "'linux:apply-optimal-config', [])"),
            std::string::npos);
  EXPECT_NE(js_custom.find("ipcRendererSend: (channel, ...args) => { sendNative(channel, args); }"),
            std::string::npos);

  PreloadConfig native_cfg{};
  native_cfg.has_custom_titlebar = false;
  const std::string js_native = BuildPreloadScript(native_cfg);
  EXPECT_NE(js_native.find("const HAS_CUSTOM_TITLEBAR = false;"), std::string::npos);
}

TEST(ServiceSupervisorTest, WritesValidTarGzArchive) {
  ScopedTempDir tmp;
  const auto archive_path = tmp.Path() / "export.tar.gz";
  const std::vector<std::pair<std::string, std::string>> entries = {
      {"manifest.json", R"({"app":"OpenPICOConnect"})"},
      {"logs/core.log", "line1\nline2\n"},
  };
  ASSERT_TRUE(LinuxServiceSupervisor::WriteTarGzArchive(archive_path, entries));
  ASSERT_TRUE(std::filesystem::exists(archive_path));

  std::ifstream in(archive_path, std::ios::binary);
  unsigned char header[2] = {0, 0};
  in.read(reinterpret_cast<char*>(header), 2);
  ASSERT_EQ(in.gcount(), 2);
#ifdef OPENPICO_HAS_ZLIB
  EXPECT_EQ(header[0], 0x1FU);
  EXPECT_EQ(header[1], 0x8BU);
#endif
}

TEST(CliArgsTest, AcceptsDeepLinkUrisAndEmptyPercentUAndRejectsUnknownFlags) {
  {
    const char* argv[] = {"openpico-connect", "picoconnectpcswan://open?from=desktop"};
    ShellCliParseResult res{};
    ASSERT_TRUE(ParseShellCliArgs(2, argv, &res));
    EXPECT_EQ(res.exit_code, 0);
    EXPECT_EQ(res.options.launch_uri, "picoconnectpcswan://open?from=desktop");
  }
  {
    const char* argv[] = {"openpico-connect", "--open-as-hidden", "",
                          "PICO-CONNECT-SW://connect?ip=192.168.1.50"};
    ShellCliParseResult res{};
    ASSERT_TRUE(ParseShellCliArgs(4, argv, &res));
    EXPECT_TRUE(res.options.open_as_hidden);
    EXPECT_EQ(res.options.launch_uri, "PICO-CONNECT-SW://connect?ip=192.168.1.50");
  }
  {
    const char* argv[] = {"openpico-connect", "--pipe-path", "/tmp/p.sock",
                          "--frame-socket-path", "/tmp/f.sock", "--smoke-test"};
    ShellCliParseResult res{};
    ASSERT_TRUE(ParseShellCliArgs(6, argv, &res));
    EXPECT_TRUE(res.smoke_test);
    EXPECT_EQ(res.options.pipe_path, "/tmp/p.sock");
    EXPECT_EQ(res.options.frame_socket_path, "/tmp/f.sock");
  }
  {
    const char* argv[] = {"openpico-connect", "--unknown-option"};
    ShellCliParseResult res{};
    EXPECT_FALSE(ParseShellCliArgs(2, argv, &res));
    EXPECT_EQ(res.exit_code, 2);
  }
  {
    const char* argv[] = {"openpico-connect", "--ui-dir"};
    ShellCliParseResult res{};
    EXPECT_FALSE(ParseShellCliArgs(2, argv, &res));
    EXPECT_EQ(res.exit_code, 2);
  }
  {
    const char* argv[] = {"openpico-connect", "https://not-a-pico-scheme.example"};
    ShellCliParseResult res{};
    EXPECT_FALSE(ParseShellCliArgs(2, argv, &res));
    EXPECT_EQ(res.exit_code, 2);
  }
}

TEST(ServiceSupervisorTest, FiltersVirtualAndFakeIpsAndEvaluatesEncodersHonestly) {
  const std::vector<base::LocalInterfaceInfo> ifaces = {
      {"Meta", "198.18.0.1", "", false, true},
      {"eth_ll", "169.254.12.34", "", false, false},
      {"wlan0", "192.168.1.55", "192.168.1.255", true, false},
      {"enp3s0", "192.168.1.10", "192.168.1.255", false, true},
  };
  const LocalNetworkSnapshot net = LinuxServiceSupervisor::SelectBestLocalNetwork(ifaces);
  EXPECT_EQ(net.interface_or_ssid, "enp3s0");
  EXPECT_TRUE(net.wired);
  ASSERT_EQ(net.ipv4_addresses.size(), 2U);
  EXPECT_EQ(net.ipv4_addresses[0], "192.168.1.10");
  EXPECT_EQ(net.ipv4_addresses[1], "192.168.1.55");

  // RTX 3060 NVIDIA-only host: vaapi must stay false even when /dev/dri/renderD128 exists.
  const capture::CodecSupportReport rtx_rep{
      true, true, false, "nvenc=yes vaapi=no avc=1 hevc=1 av1=0"};
  const auto rtx_enc = LinuxServiceSupervisor::EvaluateEncoderCapabilities(
      rtx_rep, "NVIDIA GeForce RTX 3060", /*render_node_exists=*/true);
  EXPECT_TRUE(rtx_enc.nvenc);
  EXPECT_FALSE(rtx_enc.vaapi);
  EXPECT_TRUE(rtx_enc.hevc10);
  EXPECT_FALSE(rtx_enc.av1);

  // Legacy Maxwell GTX 970: 8-bit HEVC only, NOT HEVC Main10.
  const auto maxwell_enc = LinuxServiceSupervisor::EvaluateEncoderCapabilities(
      rtx_rep, "NVIDIA GeForce GTX 970", /*render_node_exists=*/true);
  EXPECT_TRUE(maxwell_enc.nvenc);
  EXPECT_FALSE(maxwell_enc.vaapi);
  EXPECT_FALSE(maxwell_enc.hevc10);

  // AMD RDNA3 VA-API host: vaapi=true, nvenc=false, hevc10=true, av1=true.
  const capture::CodecSupportReport amd_rep{
      true, true, true, "nvenc=no vaapi=yes avc=1 hevc=1 av1=1"};
  const auto amd_enc = LinuxServiceSupervisor::EvaluateEncoderCapabilities(
      amd_rep, "AMD Radeon RX 7900 XTX", /*render_node_exists=*/true);
  EXPECT_FALSE(amd_enc.nvenc);
  EXPECT_TRUE(amd_enc.vaapi);
  EXPECT_TRUE(amd_enc.hevc10);
  EXPECT_TRUE(amd_enc.av1);
}

TEST(SettingsStoreTest, ThemePersistenceAndCompleteWireConfigs) {
  ScopedTempDir tmp;
  SettingsStore store(tmp.Path());

  const json defaults = store.LoadSettings();
  EXPECT_EQ(defaults["general"]["theme"], "light");
  ASSERT_TRUE(defaults["general"]["trustedDevices"].is_array());
  EXPECT_TRUE(defaults["general"]["trustedDevices"].empty());

  // trustedDevices deduplicates, strips empty/"pico-hmd", caps at 32 entries, and clears cleanly.
  json raw_trusted = json::array({"", "  ", "pico-hmd", "DEV-A", " DEV-A ", "DEV-B"});
  for (int i = 0; i < 40; ++i) {
    raw_trusted.push_back("DEV-" + std::to_string(i));
  }
  const json with_trusted =
      SettingsStore::ApplyMutation(defaults, "general", {"trustedDevices"}, raw_trusted);
  ASSERT_TRUE(with_trusted["general"]["trustedDevices"].is_array());
  EXPECT_EQ(with_trusted["general"]["trustedDevices"].size(), 32U);
  EXPECT_EQ(with_trusted["general"]["trustedDevices"][0], "DEV-A");
  EXPECT_EQ(with_trusted["general"]["trustedDevices"][1], "DEV-B");
  const json cleared_trusted =
      SettingsStore::ApplyMutation(with_trusted, "general", {"trustedDevices"}, json::array());
  EXPECT_TRUE(cleared_trusted["general"]["trustedDevices"].empty());

  json updated = SettingsStore::ApplyMutation(defaults, "general", {"theme"}, "dark");
  updated = SettingsStore::ApplyMutation(updated, "audio", {"latency"}, 45);
  updated = SettingsStore::ApplyMutation(updated, "game", {"refreshRate"}, 90);
  updated = SettingsStore::ApplyMutation(updated, "game", {"performancePanel"}, true);
  updated = SettingsStore::ApplyMutation(updated, "lab", {"quic"}, true);
  updated = SettingsStore::ApplyMutation(updated, "lab", {"bodyTracking"}, true);
  updated = SettingsStore::ApplyMutation(updated, "lab", {"runtime"}, "openxr");
  ASSERT_TRUE(store.SaveSettings(updated));

  const json reloaded = store.LoadSettings();
  EXPECT_EQ(reloaded["general"]["theme"], "dark");
  EXPECT_EQ(reloaded["game"]["performancePanel"], true);

  // Invalid theme normalizes cleanly back to "light".
  const json bogus = SettingsStore::ApplyMutation(reloaded, "general", {"theme"}, "neon");
  EXPECT_EQ(bogus["general"]["theme"], "light");

  // Complete wire configs include all required fields.
  const json audio_wire = SettingsStore::BuildAudioConfigWire(reloaded);
  EXPECT_EQ(audio_wire["latency"], 45);

  const json game_wire = SettingsStore::BuildGameConfigWire(reloaded, true);
  EXPECT_EQ(game_wire["refreshRate"], 90);
  EXPECT_EQ(game_wire["quic"], true);
  EXPECT_EQ(game_wire["bodyTracking"], true);
  EXPECT_EQ(game_wire["runtime"], "openxr");
  EXPECT_EQ(game_wire["performancePanel"], true);

  const json conn_pub = SettingsStore::BuildConnectConfigWire(reloaded, true, "", "public");
  EXPECT_EQ(conn_pub["discoveryMode"], "public");
  const json conn_priv = SettingsStore::BuildConnectConfigWire(reloaded, true, "", "private");
  EXPECT_EQ(conn_priv["discoveryMode"], "private");

  const json init_evt = SettingsStore::BuildInitializeInfoEvent(
      reloaded, SettingsStore::DefaultBoneSettings(), {}, true, "", "Linux", "CPU", 32, "GPU",
      "private");
  const json cfg = json::parse(init_evt["config_json_string"].get<std::string>());
  EXPECT_EQ(cfg["connect"]["discoveryMode"], "private");
  EXPECT_EQ(cfg["audio"]["latency"], 45);
  EXPECT_EQ(cfg["game"]["refreshRate"], 90);
  EXPECT_EQ(cfg["game"]["quic"], true);
  EXPECT_EQ(cfg["game"]["bodyTracking"], true);
  EXPECT_EQ(cfg["game"]["runtime"], "openxr");
}

TEST(ServiceSupervisorTest, RedactsSensitiveConfigAndExportsArchive) {
  const json sensitive_cfg = {
      {"guestMode", false},
      {"token", "super-secret-token-value"},
      {"access_token", "acc-999"},
      {"verify_code", "123456"},
      {"nested",
       {{"password", "hunter2"},
        {"clientSecret", "shhh"},
        {"Authorization", "Bearer top-secret"},
        {"sessionCookie", "sid=abcd"},
        {"safeFlag", true}}},
  };
  const std::string redacted_json_str = LinuxServiceSupervisor::RedactSensitiveConfigContent(
      "security.json", sensitive_cfg.dump(2));
  const json redacted_json = json::parse(redacted_json_str);
  EXPECT_EQ(redacted_json["guestMode"], false);
  EXPECT_EQ(redacted_json["token"], "[REDACTED]");
  EXPECT_EQ(redacted_json["access_token"], "[REDACTED]");
  EXPECT_EQ(redacted_json["verify_code"], "[REDACTED]");
  EXPECT_EQ(redacted_json["nested"]["password"], "[REDACTED]");
  EXPECT_EQ(redacted_json["nested"]["clientSecret"], "[REDACTED]");
  EXPECT_EQ(redacted_json["nested"]["Authorization"], "[REDACTED]");
  EXPECT_EQ(redacted_json["nested"]["sessionCookie"], "[REDACTED]");
  EXPECT_EQ(redacted_json["nested"]["safeFlag"], true);

  const std::string kv_raw =
      "[auth]\n"
      "token=raw_tok_123\n"
      "Authorization: Bearer abcdef\n"
      "verify_code=8888\n"
      "Waist=1\n";
  const std::string kv_redacted =
      LinuxServiceSupervisor::RedactSensitiveConfigContent("auth.ini", kv_raw);
  EXPECT_EQ(kv_redacted.find("raw_tok_123"), std::string::npos);
  EXPECT_EQ(kv_redacted.find("abcdef"), std::string::npos);
  EXPECT_EQ(kv_redacted.find("8888"), std::string::npos);
  EXPECT_NE(kv_redacted.find("[REDACTED]"), std::string::npos);
  EXPECT_NE(kv_redacted.find("Waist=1"), std::string::npos);

  // End-to-end ExportLogsArchive writes a valid archive with redacted config files.
  ScopedTempDir tmp;
  const auto cfg_dir = tmp.Path() / "cfg";
  const auto log_dir = tmp.Path() / "logs";
  std::filesystem::create_directories(cfg_dir);
  std::filesystem::create_directories(log_dir);
  ASSERT_TRUE(SettingsStore::WriteFileAtomic(cfg_dir / "security.json", sensitive_cfg.dump(2)));
  ASSERT_TRUE(SettingsStore::WriteFileAtomic(log_dir / "app.log", "sample-log-line\n"));

  LinuxServiceSupervisor supervisor("/tmp/nonexistent-openpico-test.sock",
                                    "openpico-server.service");
  const auto archive_path = tmp.Path() / "export.tar.gz";
#if defined(__SANITIZE_THREAD__)
  // Avoid dlopen'ing uninstrumented system Mesa radeonsi_drv_video.so under TSan.
  const LogExportResult res = supervisor.ExportLogsArchiveWithDiagnostics(
      archive_path, cfg_dir, log_dir, json{{"sessionType", "wayland"}, {"gpuName", "Test GPU"}});
#else
  const LogExportResult res = supervisor.ExportLogsArchive(archive_path, cfg_dir, log_dir);
#endif
  EXPECT_EQ(res.status, "success");
  ASSERT_TRUE(std::filesystem::exists(archive_path));

  std::string raw_tar;
#ifdef OPENPICO_HAS_ZLIB
  gzFile gz = ::gzopen(archive_path.c_str(), "rb");
  ASSERT_NE(gz, nullptr);
  char buf[4096];
  int n = 0;
  while ((n = ::gzread(gz, buf, sizeof(buf))) > 0) {
    raw_tar.append(buf, static_cast<size_t>(n));
  }
  EXPECT_EQ(::gzclose(gz), Z_OK);
#else
  std::ifstream ifs(archive_path, std::ios::binary);
  raw_tar.assign(std::istreambuf_iterator<char>(ifs), std::istreambuf_iterator<char>());
#endif
  EXPECT_NE(raw_tar.find("PICO_Connect_logs/manifest.json"), std::string::npos);
  EXPECT_NE(raw_tar.find("PICO_Connect_logs/config/security.json"), std::string::npos);
  EXPECT_NE(raw_tar.find("PICO_Connect_logs/logs/app.log"), std::string::npos);
  EXPECT_NE(raw_tar.find("[REDACTED]"), std::string::npos);
  EXPECT_EQ(raw_tar.find("super-secret-token-value"), std::string::npos);
  EXPECT_EQ(raw_tar.find("hunter2"), std::string::npos);
}

TEST(TrayStringsTest, LocalizesChineseAndEnglishLabels) {
  const auto zh_idle = FormatTrayMenuStrings("zh-Hans-CN", false, false, "");
  EXPECT_EQ(zh_idle.show_hide, "显示 / 隐藏 OpenPICOConnect");
  EXPECT_EQ(zh_idle.status, "状态：未连接");
  EXPECT_EQ(zh_idle.disconnect, "断开一体机连接");
  EXPECT_EQ(zh_idle.quit, "退出");

  const auto zh_usb = FormatTrayMenuStrings("zh-Hans-CN", true, true, "PICO 4 Ultra");
  EXPECT_EQ(zh_usb.status, "状态：已连接（USB） - PICO 4 Ultra");

  const auto en_idle = FormatTrayMenuStrings("en-US", false, false, "");
  EXPECT_EQ(en_idle.show_hide, "Show / Hide OpenPICOConnect");
  EXPECT_EQ(en_idle.status, "Status: Disconnected");
  EXPECT_EQ(en_idle.disconnect, "Disconnect Headset");
  EXPECT_EQ(en_idle.quit, "Quit");

  const auto en_wifi = FormatTrayMenuStrings("en-US", true, false, "PICO 4");
  EXPECT_EQ(en_wifi.status, "Status: Connected (Wi-Fi) - PICO 4");
}

TEST(ServiceSupervisorTest, ParsesNvidiaSmiAndPrefersDiscreteGpu) {
  const auto single =
      LinuxServiceSupervisor::ParseNvidiaSmiNameAndVram("NVIDIA GeForce RTX 3060, 12288\n");
  EXPECT_EQ(single.first, "NVIDIA GeForce RTX 3060");
  EXPECT_EQ(single.second, 12288U);

  const auto multi = LinuxServiceSupervisor::ParseNvidiaSmiNameAndVram(
      "NVIDIA GeForce GTX 1060, 6144\nNVIDIA GeForce RTX 4090, 24576\n");
  EXPECT_EQ(multi.first, "NVIDIA GeForce RTX 4090");
  EXPECT_EQ(multi.second, 24576U);

  EXPECT_EQ(LinuxServiceSupervisor::SelectPreferredGpuName(
                {"AMD Radeon(TM) Graphics", "NVIDIA GeForce RTX 3060"}, true),
            "NVIDIA GeForce RTX 3060");
  EXPECT_EQ(LinuxServiceSupervisor::SelectPreferredGpuName(
                {"AMD Radeon(TM) Graphics", "AMD Radeon RX 7900 XTX"}, false),
            "AMD Radeon RX 7900 XTX");
}

}  // namespace
}  // namespace openpico::shell
