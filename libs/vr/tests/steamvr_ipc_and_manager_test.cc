// SPDX-License-Identifier: Apache-2.0
#include <fcntl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <future>
#include <limits>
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

TEST(SteamVrIpcTest, RejectsUnsealedMemfdOverflowDimsAndUnexpectedFds) {
  const std::string sock_path = MakeTempSocketPath("adv");
  SteamVrIpcServer server(sock_path);
  std::atomic<uint32_t> frames_seen{0U};
  std::atomic<uint32_t> haptics_seen{0U};
  std::atomic<uint32_t> hellos_seen{0U};
  server.SetClientHelloCallback([&](const SteamVrClientHello&) { hellos_seen.fetch_add(1U); });
  server.SetHapticCallback([&](const SteamVrHapticEvent&) { haptics_seen.fetch_add(1U); });
  server.SetEyeFrameCallback(
      [&](ReceivedSteamVrEyeFrame&&) { frames_seen.fetch_add(1U); });
  ASSERT_TRUE(server.Start().ok());

  auto connect_raw = [&]() -> base::UniqueFd {
    base::UniqueFd fd(::socket(AF_UNIX, SOCK_SEQPACKET | SOCK_CLOEXEC, 0));
    sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    std::strncpy(addr.sun_path, sock_path.c_str(), sizeof(addr.sun_path) - 1U);
    if (::connect(fd.Get(), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
      return {};
    }
    return fd;
  };

  auto send_raw = [](int sock, SteamVrIpcHeader hdr, const void* payload, size_t len,
                     std::span<const int> fds) -> bool {
    std::array<struct iovec, 2> iov{};
    iov[0].iov_base = &hdr;
    iov[0].iov_len = sizeof(hdr);
    iov[1].iov_base = const_cast<void*>(payload);
    iov[1].iov_len = len;
    struct msghdr msg {};
    msg.msg_iov = iov.data();
    msg.msg_iovlen = (len > 0U) ? 2U : 1U;
    std::vector<uint8_t> cbuf;
    if (!fds.empty()) {
      cbuf.assign(CMSG_SPACE(sizeof(int) * fds.size()), 0U);
      msg.msg_control = cbuf.data();
      msg.msg_controllen = cbuf.size();
      struct cmsghdr* cmsg = CMSG_FIRSTHDR(&msg);
      cmsg->cmsg_level = SOL_SOCKET;
      cmsg->cmsg_type = SCM_RIGHTS;
      cmsg->cmsg_len = CMSG_LEN(sizeof(int) * fds.size());
      std::memcpy(CMSG_DATA(cmsg), fds.data(), sizeof(int) * fds.size());
    }
    return ::sendmsg(sock, &msg, MSG_NOSIGNAL) > 0;
  };

  base::UniqueFd raw = connect_raw();
  ASSERT_TRUE(raw.Valid());

  // 1. Unsealed memfd (and partially sealed F_SEAL_SHRINK-only memfd) must be rejected.
  base::UniqueFd partial_memfd(::memfd_create("partial", MFD_CLOEXEC | MFD_ALLOW_SEALING));
  ASSERT_TRUE(partial_memfd.Valid());
  ASSERT_EQ(::ftruncate(partial_memfd.Get(), 64), 0);
  ASSERT_EQ(::fcntl(partial_memfd.Get(), F_ADD_SEALS, F_SEAL_SHRINK), 0);

  SteamVrSubmittedFrameDesc desc{};
  desc.width = 4U;
  desc.height = 4U;
  desc.stride = 16U;
  desc.size_bytes = 64ULL;
  desc.is_dmabuf = 0U;
  SteamVrIpcHeader hdr{};
  hdr.type = static_cast<uint16_t>(SteamVrIpcMessageType::kSubmitEyeFrame);
  hdr.payload_bytes = sizeof(desc);
  const int one_fd[1]{partial_memfd.Get()};
  ASSERT_TRUE(send_raw(raw.Get(), hdr, &desc, sizeof(desc), one_fd));

  // 2. Undersized stride / overflow dimension frame must be rejected even with fully sealed memfd.
  std::vector<uint8_t> px(64U, 0xABU);
  base::UniqueFd sealed_fd = CreateSealedSteamVrMemfd("sealed", px);
  ASSERT_TRUE(sealed_fd.Valid());
  SteamVrSubmittedFrameDesc bad_desc = desc;
  bad_desc.width = 30000U;
  bad_desc.stride = 8U;
  const int sealed_arr[1]{sealed_fd.Get()};
  ASSERT_TRUE(send_raw(raw.Get(), hdr, &bad_desc, sizeof(bad_desc), sealed_arr));

  // 3. Unexpected SCM_RIGHTS FD on ClientHello and NaN haptic event must be rejected.
  SteamVrClientHello hello{};
  SteamVrIpcHeader h_hdr{};
  h_hdr.type = static_cast<uint16_t>(SteamVrIpcMessageType::kClientHello);
  h_hdr.payload_bytes = sizeof(hello);
  ASSERT_TRUE(send_raw(raw.Get(), h_hdr, &hello, sizeof(hello), sealed_arr));

  SteamVrHapticEvent bad_hap{};
  bad_hap.side = 0U;
  bad_hap.amplitude = std::numeric_limits<float>::quiet_NaN();
  SteamVrIpcHeader hap_hdr{};
  hap_hdr.type = static_cast<uint16_t>(SteamVrIpcMessageType::kHapticEvent);
  hap_hdr.payload_bytes = sizeof(bad_hap);
  ASSERT_TRUE(send_raw(raw.Get(), hap_hdr, &bad_hap, sizeof(bad_hap), {}));

  // 4. Multi-FD SCM_RIGHTS flood must close all FDs and disconnect peer cleanly.
  const int two_fds[2]{sealed_fd.Get(), partial_memfd.Get()};
  ASSERT_TRUE(send_raw(raw.Get(), hdr, &desc, sizeof(desc), two_fds));

  std::this_thread::sleep_for(std::chrono::milliseconds(60));
  EXPECT_EQ(frames_seen.load(), 0U);
  EXPECT_EQ(hellos_seen.load(), 0U);
  EXPECT_EQ(haptics_seen.load(), 0U);

  raw.Reset();
  server.Stop();
}

TEST(SteamVrManagerTest, RejectsSymlinksOversizedVrPathAndEnforces0600Perms) {
  const std::filesystem::path root =
      std::filesystem::temp_directory_path() /
      ("openpico_svrmgr_adv_" + std::to_string(::getpid()));
  std::filesystem::remove_all(root);
  std::filesystem::create_directories(root);

  const std::filesystem::path victim = root / "victim.json";
  {
    std::ofstream(victim) << "{\"external_drivers\":[\"/keep\"],\"version\":1}\n";
  }
  const std::filesystem::path symlink_vrpath = root / "openvrpaths.vrpath";
  std::filesystem::create_symlink(victim, symlink_vrpath);

  SteamVrDiscoveryOptions opts{};
  opts.openvrpaths_override = symlink_vrpath;
  opts.allow_env_overrides = false;

  EXPECT_FALSE(SteamVrManager::ListRegisteredDrivers(symlink_vrpath).has_value());
  EXPECT_FALSE(SteamVrManager::RegisterDriver(root / "drv", "2.0.0", opts).ok());
  EXPECT_FALSE(SteamVrManager::UnregisterDriver(root / "drv", opts).ok());
  EXPECT_FALSE(SteamVrManager::AtomicWriteFile(symlink_vrpath, "{}\n").ok());

  // Victim file must remain completely untouched.
  {
    std::ifstream in(victim);
    const auto parsed = nlohmann::json::parse(in);
    ASSERT_EQ(parsed["external_drivers"].size(), 1U);
    EXPECT_EQ(parsed["external_drivers"][0].get<std::string>(), "/keep");
  }

  // Oversized (> 4 MiB) openvrpaths.vrpath must be rejected without loading into JSON parser.
  const std::filesystem::path huge_vrpath = root / "huge.vrpath";
  {
    std::ofstream out(huge_vrpath, std::ios::binary);
    const std::string chunk(65536U, ' ');
    for (int i = 0; i < 65; ++i) {  // 4.16 MiB
      out.write(chunk.data(), static_cast<std::streamsize>(chunk.size()));
    }
  }
  opts.openvrpaths_override = huge_vrpath;
  EXPECT_FALSE(SteamVrManager::ListRegisteredDrivers(huge_vrpath).has_value());
  EXPECT_FALSE(SteamVrManager::RegisterDriver(root / "drv", "2.0.0", opts).ok());

  // AtomicWriteFile must produce strictly 0600 permissions.
  const std::filesystem::path secure_file = root / "secure.vrpath";
  ASSERT_TRUE(SteamVrManager::AtomicWriteFile(secure_file, "{\"version\":1}\n").ok());
  struct stat st {};
  ASSERT_EQ(::lstat(secure_file.c_str(), &st), 0);
  EXPECT_EQ(st.st_mode & 0777U, 0600U);

  std::filesystem::remove_all(root);
}

}  // namespace
}  // namespace openpico::vr
