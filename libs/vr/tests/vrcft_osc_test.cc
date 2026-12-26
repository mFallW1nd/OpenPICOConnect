// SPDX-License-Identifier: Apache-2.0
#include <arpa/inet.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

#include <array>
#include <chrono>
#include <cstring>
#include <string>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "openpico/base/unique_handle.h"
#include "openpico/vr/vrcft_osc_server.h"

namespace openpico::vr {
namespace {

std::string HttpGetLoopback(uint16_t port, std::string_view target,
                            std::string_view method = "GET") {
  base::UniqueFd fd(::socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0));
  if (!fd) {
    return {};
  }
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  ::inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
  if (::connect(fd.Get(), reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0) {
    return {};
  }
  const std::string req = std::string(method) + " " + std::string(target) +
                          " HTTP/1.1\r\nHost: 127.0.0.1\r\nConnection: close\r\n\r\n";
  const ssize_t sent = ::send(fd.Get(), req.data(), req.size(), 0);
  if (sent != static_cast<ssize_t>(req.size())) {
    return {};
  }
  std::string response;
  std::array<char, 2048> buf{};
  for (;;) {
    const ssize_t n = ::recv(fd.Get(), buf.data(), buf.size(), 0);
    if (n <= 0) {
      break;
    }
    response.append(buf.data(), static_cast<size_t>(n));
  }
  return response;
}

TEST(VrcftOscCodecTest, MessageAndBundleBinaryRoundTrip) {
  OscMessage msg{};
  msg.address = "/avatar/parameters/FT/v2/JawOpen";
  msg.arguments.emplace_back(0.625F);
  msg.arguments.emplace_back(int32_t{-42});
  msg.arguments.emplace_back(true);
  msg.arguments.emplace_back(false);
  msg.arguments.emplace_back(std::string("PICO"));

  const auto encoded = EncodeOscMessage(msg);
  ASSERT_TRUE(encoded.has_value());
  EXPECT_EQ(encoded->size() % 4U, 0U);

  const auto decoded = DecodeOscMessage(*encoded);
  ASSERT_TRUE(decoded.has_value());
  EXPECT_EQ(*decoded, msg);

  OscBundle bundle{};
  bundle.timetag = 0x0102030405060708ULL;
  bundle.messages.push_back(msg);
  bundle.messages.push_back({"/avatar/parameters/FT/v2/TongueOut", {0.75F}});

  const auto enc_bundle = EncodeOscBundle(bundle);
  ASSERT_TRUE(enc_bundle.has_value());
  EXPECT_EQ(std::memcmp(enc_bundle->data(), "#bundle\0", 8U), 0);

  const auto dec_bundle = DecodeOscBundle(*enc_bundle);
  ASSERT_TRUE(dec_bundle.has_value());
  EXPECT_EQ(*dec_bundle, bundle);

  // Reject malformed packets.
  const std::array<uint8_t, 3> bad_len{0x2FU, 0x61U, 0x00U};
  EXPECT_FALSE(DecodeOscMessage(bad_len).has_value());
  const std::array<uint8_t, 8> bad_addr{'a', 'b', 0U, 0U, ',', 0U, 0U, 0U};
  EXPECT_FALSE(DecodeOscMessage(bad_addr).has_value());
}

TEST(VrcftOscMappingTest, Maps52BlendshapesVisemesAndEyeTracking) {
  ps_rpc::FacialSimulationDataEvent face;
  face.set_is_active(true);
  face.set_upper_face_data_valid(true);
  face.set_lower_face_data_valid(true);
  for (size_t i = 0U; i < static_cast<size_t>(PicoFaceBlendShape::kCount); ++i) {
    face.add_face_expression_weight(0.0F);
  }
  face.set_face_expression_weight(static_cast<int>(PicoFaceBlendShape::kJawOpen), 0.72F);
  face.set_face_expression_weight(static_cast<int>(PicoFaceBlendShape::kMouthSmileLeft), 0.81F);
  face.set_face_expression_weight(static_cast<int>(PicoFaceBlendShape::kMouthSmileRight), 0.79F);
  face.set_face_expression_weight(static_cast<int>(PicoFaceBlendShape::kCheekPuff), 0.55F);
  face.set_face_expression_weight(static_cast<int>(PicoFaceBlendShape::kBrowInnerUp), 0.64F);
  face.set_face_expression_weight(static_cast<int>(PicoFaceBlendShape::kTongueOut), 0.90F);

  EyeTrackingState eye{};
  eye.valid = true;
  eye.left_valid = true;
  eye.right_valid = true;
  eye.combined_valid = true;
  eye.left_gaze_2d_x = -0.35F;
  eye.right_gaze_2d_x = -0.30F;
  eye.foveation_y = 0.25F;
  eye.left_openness = 0.80F;
  eye.right_openness = 0.80F;

  const VrcftParameterFrame mapped = MapPicoToVrcftParameters(&face, &eye);
  EXPECT_NEAR(mapped.values[static_cast<size_t>(VrcftParamId::kEyeLeftX)], -0.35F, 1.0e-5F);
  EXPECT_NEAR(mapped.values[static_cast<size_t>(VrcftParamId::kEyeRightX)], -0.30F, 1.0e-5F);
  EXPECT_NEAR(mapped.values[static_cast<size_t>(VrcftParamId::kEyeY)], 0.25F, 1.0e-5F);
  EXPECT_NEAR(mapped.values[static_cast<size_t>(VrcftParamId::kJawOpen)], 0.72F, 1.0e-5F);
  EXPECT_NEAR(mapped.values[static_cast<size_t>(VrcftParamId::kMouthSmileLeft)], 0.81F, 1.0e-5F);
  EXPECT_NEAR(mapped.values[static_cast<size_t>(VrcftParamId::kCheekPuff)], 0.55F, 1.0e-5F);
  EXPECT_NEAR(mapped.values[static_cast<size_t>(VrcftParamId::kBrowInnerUp)], 0.64F, 1.0e-5F);
  EXPECT_NEAR(mapped.values[static_cast<size_t>(VrcftParamId::kTongueOut)], 0.90F, 1.0e-5F);

  // Verify viseme-only fallback when 52 blendshapes are empty.
  ps_rpc::FacialSimulationDataEvent viseme_only;
  viseme_only.set_is_active(true);
  viseme_only.set_lower_face_data_valid(true);
  for (size_t i = 0U; i < kPicoVisemeCount; ++i) {
    viseme_only.add_lip_expression_data(0.0F);
  }
  viseme_only.set_lip_expression_data(8, 0.85F);  // "aa"
  const VrcftParameterFrame vis_frame = MapPicoToVrcftParameters(&viseme_only, nullptr);
  EXPECT_NEAR(vis_frame.values[static_cast<size_t>(VrcftParamId::kJawOpen)], 0.85F, 1.0e-5F);
}

TEST(VrcftOscServerTest, LoopbackUdpDeltaDedupThrottleAndOscQueryHttp) {
  // Bind an ephemeral loopback UDP receiver to capture OSC datagrams.
  base::UniqueFd rx_udp(::socket(AF_INET, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
  ASSERT_TRUE(rx_udp.Valid());
  sockaddr_in rx_addr{};
  rx_addr.sin_family = AF_INET;
  rx_addr.sin_port = 0;
  ::inet_pton(AF_INET, "127.0.0.1", &rx_addr.sin_addr);
  ASSERT_EQ(::bind(rx_udp.Get(), reinterpret_cast<const sockaddr*>(&rx_addr), sizeof(rx_addr)), 0);
  socklen_t rx_len = sizeof(rx_addr);
  ASSERT_EQ(::getsockname(rx_udp.Get(), reinterpret_cast<sockaddr*>(&rx_addr), &rx_len), 0);
  const uint16_t rx_port = ntohs(rx_addr.sin_port);

  VrcftOscConfig cfg{};
  cfg.target_host = "127.0.0.1";
  cfg.target_port = rx_port;
  cfg.oscquery_http_port = 0U;
  cfg.local_osc_port = 9001U;
  cfg.delta_epsilon = 0.01F;
  cfg.max_send_hz = 50U;  // 20ms interval
  cfg.use_bundles = true;

  VrcftOscServer server(cfg);
  ASSERT_TRUE(server.Start().ok());
  ASSERT_GT(server.OscQueryPort(), 0U);

  ps_rpc::FacialSimulationDataEvent face;
  face.set_is_active(true);
  face.set_upper_face_data_valid(true);
  face.set_lower_face_data_valid(true);
  for (size_t i = 0U; i < static_cast<size_t>(PicoFaceBlendShape::kCount); ++i) {
    face.add_face_expression_weight(0.0F);
  }
  face.set_face_expression_weight(static_cast<int>(PicoFaceBlendShape::kJawOpen), 0.65F);

  const auto t0 = std::chrono::steady_clock::now();
  const size_t sent1 = server.Update(&face, nullptr, t0);
  EXPECT_GT(sent1, 0U);

  // Within throttle window (5ms < 20ms) -> throttled.
  const size_t sent_throttled = server.Update(&face, nullptr, t0 + std::chrono::milliseconds(5));
  EXPECT_EQ(sent_throttled, 0U);

  // Past throttle window (30ms) with identical weights -> delta deduplicated.
  const size_t sent_deduped = server.Update(&face, nullptr, t0 + std::chrono::milliseconds(30));
  EXPECT_EQ(sent_deduped, 0U);

  // Drain received UDP bundle(s) and verify decoded JawOpen == 0.65.
  bool found_jaw_open = false;
  std::array<uint8_t, 2048> pkt{};
  struct pollfd pfd {};
  pfd.fd = rx_udp.Get();
  pfd.events = POLLIN;
  while (::poll(&pfd, 1U, 100) > 0) {
    const ssize_t n = ::recv(rx_udp.Get(), pkt.data(), pkt.size(), 0);
    if (n <= 0) {
      break;
    }
    const auto msgs = DecodeOscPacket(std::span<const uint8_t>(pkt.data(), static_cast<size_t>(n)));
    ASSERT_TRUE(msgs.has_value());
    for (const auto& m : *msgs) {
      if (m.address == "/avatar/parameters/FT/v2/JawOpen" && !m.arguments.empty()) {
        if (const auto* fv = std::get_if<float>(&m.arguments[0])) {
          EXPECT_NEAR(*fv, 0.65F, 1.0e-5F);
          found_jaw_open = true;
        }
      }
    }
  }
  EXPECT_TRUE(found_jaw_open);

  // Verify OSCQuery loopback HTTP endpoints.
  const std::string host_info_http = HttpGetLoopback(server.OscQueryPort(), "/?HOST_INFO");
  ASSERT_NE(host_info_http.find("200 OK"), std::string::npos);
  const size_t body_pos = host_info_http.find("\r\n\r\n");
  ASSERT_NE(body_pos, std::string::npos);
  const auto host_json = nlohmann::json::parse(host_info_http.substr(body_pos + 4U));
  EXPECT_EQ(host_json["OSC_PORT"].get<int>(), 9001);
  EXPECT_EQ(host_json["OSC_TRANSPORT"].get<std::string>(), "UDP");

  const std::string tree_http = HttpGetLoopback(server.OscQueryPort(), "/");
  ASSERT_NE(tree_http.find("200 OK"), std::string::npos);
  const size_t tree_body_pos = tree_http.find("\r\n\r\n");
  const auto tree_json = nlohmann::json::parse(tree_http.substr(tree_body_pos + 4U));
  const auto& jaw_node =
      tree_json["CONTENTS"]["avatar"]["CONTENTS"]["parameters"]["CONTENTS"]["FT"]["CONTENTS"]["v2"]
               ["CONTENTS"]["JawOpen"];
  EXPECT_EQ(jaw_node["FULL_PATH"].get<std::string>(), "/avatar/parameters/FT/v2/JawOpen");
  EXPECT_NEAR(jaw_node["VALUE"][0].get<double>(), 0.65, 1.0e-4);

  const std::string not_found = HttpGetLoopback(server.OscQueryPort(), "/does/not/exist");
  EXPECT_NE(not_found.find("404 Not Found"), std::string::npos);

  const std::string bad_method = HttpGetLoopback(server.OscQueryPort(), "/", "POST");
  EXPECT_NE(bad_method.find("405 Method Not Allowed"), std::string::npos);

  server.Stop();
  EXPECT_FALSE(server.IsRunning());
}

}  // namespace
}  // namespace openpico::vr
