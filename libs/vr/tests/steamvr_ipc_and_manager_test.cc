// SPDX-License-Identifier: Apache-2.0
#include <sys/stat.h>
#include <unistd.h>

#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "openpico/vr/steamvr_ipc.h"
#include "openpico/vr/steamvr_manager.h"

namespace openpico::vr {
namespace {

std::string MakeTempSocketPath(std::string_view tag) {
  return "/tmp/openpico_svr_test_" + std::string(tag) + "_" + std::to_string(::getpid()) + ".sock";
}

TEST(SteamVrIpcTest, FullBidirectionalRoundTripAndSecurityChecks) {
  const std::string sock_path = MakeTempSocketPath("rt");
  SteamVrIpcServer server(sock_path);

  std::promise<SteamVrClientHello> hello_promise;
  std::promise<SteamVrHapticEvent> haptic_promise;
  std::promise<ReceivedSteamVrEyeFrame> frame_promise;

  server.SetClientHelloCallback([&](const SteamVrClientHello& h) { hello_promise.set_value(h); });
  server.SetHapticCallback([&](const SteamVrHapticEvent& ev) { haptic_promise.set_value(ev); });
  server.SetEyeFrameCallback(
      [&](ReceivedSteamVrEyeFrame&& f) { frame_promise.set_value(std::move(f)); });

  ASSERT_TRUE(server.Start().ok());

  // Verify socket permissions are strictly 0600.
  struct stat st {};
  ASSERT_EQ(::lstat(sock_path.c_str(), &st), 0);
  EXPECT_TRUE(S_ISSOCK(st.st_mode));
  EXPECT_EQ(st.st_mode & 0777U, 0600U);

  SteamVrIpcClient client(sock_path);
  ASSERT_TRUE(client.Connect());

  // Wait briefly for accept loop.
  for (int i = 0; i < 50 && server.ConnectedClientCount() == 0U; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  EXPECT_EQ(server.ConnectedClientCount(), 1U);

  SteamVrClientHello hello{};
  hello.pid = static_cast<uint32_t>(::getpid());
  std::strncpy(hello.driver_version, "2.0.0", sizeof(hello.driver_version) - 1U);
  ASSERT_TRUE(client.SendHello(hello));

  auto hello_fut = hello_promise.get_future();
  ASSERT_EQ(hello_fut.wait_for(std::chrono::seconds(2)), std::future_status::ready);
  const SteamVrClientHello got_hello = hello_fut.get();
  EXPECT_STREQ(got_hello.driver_version, "2.0.0");

  // Server -> Client: DisplayConfig + TrackingSnapshot + FrameAck.
  SteamVrDisplayConfig cfg{};
  std::strncpy(cfg.model_name, "PICO Space Pro", sizeof(cfg.model_name) - 1U);
  cfg.render_eye_width = 4200U;
  cfg.render_eye_height = 3882U;
  cfg.ipd_meters = 0.065F;
  EXPECT_EQ(server.BroadcastConfig(cfg), 1U);

  SteamVrTrackingSnapshot snap{};
  snap.sequence = 42ULL;
  snap.hmd.connected = 1U;
  snap.hmd.pose_valid = 1U;
  snap.hmd.pos[0] = 0.12F;
  snap.hmd.pos[1] = 1.72F;
  snap.hmd.pos[2] = -0.34F;
  snap.eye_gaze_valid = 1U;
  snap.eye_gaze_x = 0.25F;
  snap.eye_gaze_y = -0.15F;
  EXPECT_EQ(server.BroadcastTracking(snap), 1U);

  SteamVrFrameAck ack{};
  ack.frame_index = 7U;
  ack.predicted_display_time_ns = 123456789LL;
  EXPECT_EQ(server.BroadcastFrameAck(ack), 1U);

  int total_polled = 0;
  for (int i = 0; i < 20 && total_polled < 3; ++i) {
    const int n = client.PollIncoming(50);
    ASSERT_GE(n, 0);
    total_polled += n;
  }
  EXPECT_TRUE(client.HasConfig());
  EXPECT_EQ(client.LatestConfig().render_eye_width, 4200U);
  EXPECT_NEAR(client.LatestConfig().ipd_meters, 0.065F, 1.0e-5F);
  EXPECT_TRUE(client.HasTracking());
  EXPECT_EQ(client.LatestTracking().sequence, 42ULL);
  EXPECT_NEAR(client.LatestTracking().hmd.pos[1], 1.72F, 1.0e-5F);
  EXPECT_EQ(client.LatestFrameAck().frame_index, 7U);

  // Client -> Server: HapticEvent.
  SteamVrHapticEvent vib{};
  vib.side = 1U;
  vib.amplitude = 0.8F;
  vib.duration_sec = 0.05F;
  vib.frequency_hz = 180.0F;
  ASSERT_TRUE(client.SendHaptic(vib));

  auto haptic_fut = haptic_promise.get_future();
  ASSERT_EQ(haptic_fut.wait_for(std::chrono::seconds(2)), std::future_status::ready);
  const SteamVrHapticEvent got_vib = haptic_fut.get();
  EXPECT_EQ(got_vib.side, 1U);
  EXPECT_NEAR(got_vib.amplitude, 0.8F, 1.0e-5F);

  // Client -> Server: Sealed memfd CPU eye frame via SCM_RIGHTS.
  std::vector<uint8_t> pixels(16U * 8U * 4U, 0x5AU);
  pixels[0] = 0x11U;
  pixels.back() = 0xEEU;
  SteamVrSubmittedFrameDesc desc{};
  desc.frame_index = 99U;
  desc.eye = 0U;
  desc.width = 16U;
  desc.height = 8U;
  desc.stride = 64U;
  desc.pose = snap.hmd;
  ASSERT_TRUE(client.SubmitCpuEyeFrame(desc, pixels));

  auto frame_fut = frame_promise.get_future();
  ASSERT_EQ(frame_fut.wait_for(std::chrono::seconds(2)), std::future_status::ready);
  const ReceivedSteamVrEyeFrame got_frame = frame_fut.get();
  EXPECT_EQ(got_frame.desc.frame_index, 99U);
  EXPECT_EQ(got_frame.desc.width, 16U);
  EXPECT_TRUE(got_frame.fd.Valid());
  ASSERT_EQ(got_frame.cpu_pixels.size(), pixels.size());
  EXPECT_EQ(got_frame.cpu_pixels.front(), 0x11U);
  EXPECT_EQ(got_frame.cpu_pixels.back(), 0xEEU);

  client.Disconnect();
  server.Stop();
}

TEST(SteamVrIpcTest, RejectsMismatchedPeerUid) {
  const std::string sock_path = MakeTempSocketPath("uid");
  SteamVrIpcServer server(sock_path);
  server.SetExpectedPeerUidForTesting(::geteuid() + 1U);
  ASSERT_TRUE(server.Start().ok());

  SteamVrIpcClient client(sock_path);
  ASSERT_TRUE(client.Connect());

  for (int i = 0; i < 50 && server.RejectedPeers() == 0U; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  EXPECT_GE(server.RejectedPeers(), 1U);
  EXPECT_EQ(server.ConnectedClientCount(), 0U);
  server.Stop();
}

TEST(SteamVrManagerTest, DiscoversNativeFlatpakAndUpdatesVrPathAtomically) {
  const std::filesystem::path root =
      std::filesystem::temp_directory_path() /
      ("openpico_svrmgr_test_" + std::to_string(::getpid()));
  std::filesystem::remove_all(root);

  const std::filesystem::path home = root / "home";
  const std::filesystem::path flatpak_svr =
      home / ".var" / "app" / "com.valvesoftware.Steam" / ".local" / "share" / "Steam" /
      "steamapps" / "common" / "SteamVR";
  std::filesystem::create_directories(flatpak_svr / "bin");
  std::ofstream(flatpak_svr / "bin" / "vrstartup.sh") << "#!/bin/sh\n";

  SteamVrDiscoveryOptions opts{};
  opts.home_dir = home;
  opts.allow_env_overrides = false;

  const auto fp_install = SteamVrManager::DiscoverInstallation(opts);
  EXPECT_TRUE(fp_install.found);
  EXPECT_EQ(fp_install.kind, SteamVrInstallKind::kFlatpakSteam);
  EXPECT_EQ(fp_install.steamvr_root, flatpak_svr);

  // Add native SteamVR installation and confirm it takes priority over Flatpak.
  const std::filesystem::path native_svr =
      home / ".local" / "share" / "Steam" / "steamapps" / "common" / "SteamVR";
  std::filesystem::create_directories(native_svr / "drivers");
  const auto nat_install = SteamVrManager::DiscoverInstallation(opts);
  EXPECT_TRUE(nat_install.found);
  EXPECT_EQ(nat_install.kind, SteamVrInstallKind::kNativeSteam);
  EXPECT_EQ(nat_install.steamvr_root, native_svr);

  // Pre-seed openvrpaths.vrpath with another external driver + custom metadata.
  const std::filesystem::path vrpath = root / "config" / "openvr" / "openvrpaths.vrpath";
  std::filesystem::create_directories(vrpath.parent_path());
  {
    nlohmann::json seed{
        {"config", {"/home/user/.local/share/Steam/config"}},
        {"external_drivers", {"/opt/other_vr_driver", "/opt/legacy/driver_openpico_linux"}},
        {"jsonid", "vrpathreg"},
        {"custom_preserve_key", 12345},
        {"version", 1},
    };
    std::ofstream(vrpath) << seed.dump(2) << "\n";
  }

  opts.openvrpaths_override = vrpath;
  const std::filesystem::path src_driver = root / "src_driver";
  const std::filesystem::path dst_driver = root / "installed" / "openpico";
  std::filesystem::create_directories(src_driver / "bin" / "linux64");
  std::ofstream(src_driver / "driver.vrdrivermanifest") << "{\"name\":\"openpico\"}\n";
  std::ofstream(src_driver / "bin" / "linux64" / "driver_openpico_linux.so") << "v2.0.0";

  // First install refreshes files and registers cleanly while preserving /opt/other_vr_driver.
  const auto res1 = SteamVrManager::InstallOrRefreshDriver(src_driver, dst_driver, "2.0.0", opts);
  ASSERT_TRUE(res1.has_value());
  EXPECT_TRUE(res1->refreshed_files);
  EXPECT_TRUE(SteamVrManager::IsDriverVersionCurrent(dst_driver, "2.0.0"));

  const auto listed1 = SteamVrManager::ListRegisteredDrivers(vrpath);
  ASSERT_TRUE(listed1.has_value());
  ASSERT_EQ(listed1->size(), 2U);
  EXPECT_EQ((*listed1)[0], "/opt/other_vr_driver");
  EXPECT_EQ(std::filesystem::path((*listed1)[1]).filename(), "openpico");

  // Second call with matching version does not re-copy driver files.
  const auto res2 = SteamVrManager::InstallOrRefreshDriver(src_driver, dst_driver, "2.0.0", opts);
  ASSERT_TRUE(res2.has_value());
  EXPECT_FALSE(res2->refreshed_files);

  // Version bump triggers automatic refresh!
  const auto res3 = SteamVrManager::InstallOrRefreshDriver(src_driver, dst_driver, "2.0.1", opts);
  ASSERT_TRUE(res3.has_value());
  EXPECT_TRUE(res3->refreshed_files);
  EXPECT_TRUE(SteamVrManager::IsDriverVersionCurrent(dst_driver, "2.0.1"));

  // Unregister removes only OpenPICO and preserves other drivers + custom JSON keys.
  ASSERT_TRUE(SteamVrManager::UnregisterDriver(dst_driver, opts).ok());
  const auto listed2 = SteamVrManager::ListRegisteredDrivers(vrpath);
  ASSERT_TRUE(listed2.has_value());
  ASSERT_EQ(listed2->size(), 1U);
  EXPECT_EQ((*listed2)[0], "/opt/other_vr_driver");

  std::ifstream in(vrpath);
  const auto final_json = nlohmann::json::parse(in);
  EXPECT_EQ(final_json["custom_preserve_key"].get<int>(), 12345);

  std::filesystem::remove_all(root);
}

}  // namespace
}  // namespace openpico::vr
