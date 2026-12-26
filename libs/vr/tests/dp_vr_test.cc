// SPDX-License-Identifier: Apache-2.0
#include <unistd.h>

#include <array>
#include <bit>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <limits>
#include <vector>

#include <gtest/gtest.h>

#include "openpico/vr/dp_vr_display.h"
#include "openpico/vr/dp_vr_packing.h"

namespace openpico::vr {
namespace {

uint8_t ComputeBlockChecksum(std::span<const uint8_t> block127) noexcept {
  uint32_t sum = 0U;
  for (size_t i = 0U; i < 127U; ++i) {
    sum += block127[i];
  }
  return static_cast<uint8_t>((256U - (sum & 0xFFU)) & 0xFFU);
}

std::vector<uint8_t> BuildSyntheticEdid(std::string_view mfg3, uint16_t product_code,
                                        std::string_view monitor_name, bool add_pico_displayid) {
  std::vector<uint8_t> edid(add_pico_displayid ? 256U : 128U, 0U);
  const std::array<uint8_t, 8> hdr{0x00U, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0xFFU, 0x00U};
  std::copy(hdr.begin(), hdr.end(), edid.begin());

  const uint16_t c0 = static_cast<uint16_t>(mfg3[0] - '@') & 0x1FU;
  const uint16_t c1 = static_cast<uint16_t>(mfg3[1] - '@') & 0x1FU;
  const uint16_t c2 = static_cast<uint16_t>(mfg3[2] - '@') & 0x1FU;
  const uint16_t packed_mfg = static_cast<uint16_t>((c0 << 10U) | (c1 << 5U) | c2);
  edid[8] = static_cast<uint8_t>((packed_mfg >> 8U) & 0xFFU);
  edid[9] = static_cast<uint8_t>(packed_mfg & 0xFFU);
  edid[10] = static_cast<uint8_t>(product_code & 0xFFU);
  edid[11] = static_cast<uint8_t>((product_code >> 8U) & 0xFFU);
  edid[16] = 12U;
  edid[17] = 36U;  // 2026
  edid[18] = 1U;
  edid[19] = 4U;

  // Slot 0 DTD: 2560x1440@60Hz (pixel clock 241.50 MHz -> 24150 * 10kHz, h_blank=160, v_blank=41)
  const uint16_t pclk = 24150U;
  edid[54] = static_cast<uint8_t>(pclk & 0xFFU);
  edid[55] = static_cast<uint8_t>((pclk >> 8U) & 0xFFU);
  const uint32_t h_act = 2560U;
  const uint32_t h_blk = 160U;
  const uint32_t v_act = 1440U;
  const uint32_t v_blk = 41U;
  edid[56] = static_cast<uint8_t>(h_act & 0xFFU);
  edid[57] = static_cast<uint8_t>(h_blk & 0xFFU);
  edid[58] = static_cast<uint8_t>(((h_act >> 4U) & 0xF0U) | ((h_blk >> 8U) & 0x0FU));
  edid[59] = static_cast<uint8_t>(v_act & 0xFFU);
  edid[60] = static_cast<uint8_t>(v_blk & 0xFFU);
  edid[61] = static_cast<uint8_t>(((v_act >> 4U) & 0xF0U) | ((v_blk >> 8U) & 0x0FU));

  // Slot 1 Monitor Name descriptor (0xFC).
  edid[72 + 3] = 0xFCU;
  for (size_t i = 0U; i < 13U; ++i) {
    if (i < monitor_name.size()) {
      edid[72 + 5 + i] = static_cast<uint8_t>(monitor_name[i]);
    } else if (i == monitor_name.size()) {
      edid[72 + 5 + i] = 0x0AU;
    } else {
      edid[72 + 5 + i] = 0x20U;
    }
  }

  edid[126] = add_pico_displayid ? 1U : 0U;
  edid[127] = ComputeBlockChecksum(std::span<const uint8_t>(edid.data(), 127U));

  if (add_pico_displayid) {
    // DisplayID 1.3 Extension Block (0x70) with Type I (0x03) 5176x2804@90Hz preferred timing:
    // h_total = 5176 + 160 = 5336, v_total = 2804 + 60 = 2864,
    // pixel_clock = 5336 * 2864 * 90 = 1,375,407,360 Hz -> 137541 * 10kHz.
    uint8_t* ext = edid.data() + 128U;
    ext[0] = 0x70U;
    ext[1] = 0x13U;
    ext[2] = 23U;  // 3-byte header + 20-byte Type I descriptor
    ext[3] = 0x03U;
    ext[4] = 0U;

    ext[5] = 0x03U;  // Type I Timing Block
    ext[6] = 0x00U;
    ext[7] = 20U;

    const uint32_t pclk_10k_m1 = 137541U - 1U;
    ext[8] = static_cast<uint8_t>(pclk_10k_m1 & 0xFFU);
    ext[9] = static_cast<uint8_t>((pclk_10k_m1 >> 8U) & 0xFFU);
    ext[10] = static_cast<uint8_t>((pclk_10k_m1 >> 16U) & 0xFFU);
    ext[11] = 0x80U;  // Preferred timing bit
    const uint16_t ha_m1 = 5176U - 1U;
    const uint16_t hb_m1 = 160U - 1U;
    const uint16_t va_m1 = 2804U - 1U;
    const uint16_t vb_m1 = 60U - 1U;
    ext[12] = static_cast<uint8_t>(ha_m1 & 0xFFU);
    ext[13] = static_cast<uint8_t>((ha_m1 >> 8U) & 0xFFU);
    ext[14] = static_cast<uint8_t>(hb_m1 & 0xFFU);
    ext[15] = static_cast<uint8_t>((hb_m1 >> 8U) & 0xFFU);
    ext[20] = static_cast<uint8_t>(va_m1 & 0xFFU);
    ext[21] = static_cast<uint8_t>((va_m1 >> 8U) & 0xFFU);
    ext[22] = static_cast<uint8_t>(vb_m1 & 0xFFU);
    ext[23] = static_cast<uint8_t>((vb_m1 >> 8U) & 0xFFU);
    ext[127] = ComputeBlockChecksum(std::span<const uint8_t>(ext, 127U));
  }
  return edid;
}

TEST(DpVrDisplayTest, ParsesPicoSpaceProEdidAndRejectsCorruptBlocks) {
  const auto edid_bytes = BuildSyntheticEdid("PIR", 0x3241U, "PICO SpacePro", true);
  const auto parsed = ParseEdidBlock(edid_bytes);
  ASSERT_TRUE(parsed.has_value());
  EXPECT_EQ(parsed->manufacturer_id, "PIR");
  EXPECT_EQ(parsed->product_code, 0x3241U);
  EXPECT_EQ(parsed->monitor_name, "PICO SpacePro");
  EXPECT_EQ(parsed->preferred_timing.width, 5176U);
  EXPECT_EQ(parsed->preferred_timing.height, 2804U);
  EXPECT_NEAR(parsed->preferred_timing.refresh_hz, 90.0F, 0.05F);
  EXPECT_TRUE(IsPicoDpVrEdid(*parsed));

  // Corrupt checksum must fail.
  auto bad = edid_bytes;
  ASSERT_GE(bad.size(), 128U);
  bad.at(127U) ^= 0x01U;
  EXPECT_FALSE(ParseEdidBlock(bad).has_value());

  // Short buffer must fail.
  EXPECT_FALSE(ParseEdidBlock(std::span<const uint8_t>(edid_bytes.data(), 64U)).has_value());

  // Non-PICO monitor EDID must not be flagged as PICO HMD.
  const auto dell = BuildSyntheticEdid("DEL", 0xA012U, "DELL U2723QE", false);
  const auto parsed_dell = ParseEdidBlock(dell);
  ASSERT_TRUE(parsed_dell.has_value());
  EXPECT_EQ(parsed_dell->manufacturer_id, "DEL");
  EXPECT_FALSE(IsPicoDpVrEdid(*parsed_dell));
}

TEST(DpVrDisplayTest, SysfsDiscoveryAndConnectorOverride) {
  const std::filesystem::path tmp_drm =
      std::filesystem::temp_directory_path() /
      ("openpico_drm_test_" + std::to_string(::getpid()));
  std::filesystem::remove_all(tmp_drm);
  std::filesystem::create_directories(tmp_drm / "card0-DP-1");
  std::filesystem::create_directories(tmp_drm / "card1-DP-2");

  {
    std::ofstream(tmp_drm / "card0-DP-1" / "status") << "connected\n";
    const auto dell = BuildSyntheticEdid("DEL", 0x1001U, "OfficeMon", false);
    std::ofstream out(tmp_drm / "card0-DP-1" / "edid", std::ios::binary);
    out.write(reinterpret_cast<const char*>(dell.data()),
              static_cast<std::streamsize>(dell.size()));
  }
  {
    std::ofstream(tmp_drm / "card1-DP-2" / "status") << "connected\n";
    const auto pico = BuildSyntheticEdid("PIR", 0x3241U, "PICO SpacePro", true);
    std::ofstream out(tmp_drm / "card1-DP-2" / "edid", std::ios::binary);
    out.write(reinterpret_cast<const char*>(pico.data()),
              static_cast<std::streamsize>(pico.size()));
  }

  DpVrDiscoveryOptions opts{};
  opts.sysfs_drm_root = tmp_drm;
  opts.allow_env_override = false;

  const auto found = DiscoverDpVrDisplays(opts);
  ASSERT_EQ(found.size(), 2U);
  EXPECT_EQ(found[0].connector_name, "DP-2");
  EXPECT_EQ(found[0].drm_card_path, "/dev/dri/card1");
  EXPECT_TRUE(found[0].is_pico_hmd);
  EXPECT_EQ(found[0].preferred_width, 5176U);
  EXPECT_EQ(found[0].preferred_height, 2804U);

  // Explicit override forces DP-1 to rank first.
  opts.connector_override = "DP-1";
  const auto overridden = DiscoverDpVrDisplays(opts);
  ASSERT_EQ(overridden.size(), 2U);
  EXPECT_EQ(overridden[0].connector_name, "DP-1");
  EXPECT_TRUE(overridden[0].matched_override);
  EXPECT_TRUE(overridden[0].is_pico_hmd);

  std::filesystem::remove_all(tmp_drm);
}

TEST(DpVrDisplayTest, WaylandLeaseAndVulkanProbeHandleUnavailableGracefully) {
  const auto lease_err =
      WaylandDrmLeaseManager::AcquireLease("DP-1", "openpico-nonexistent-wayland-socket-999");
  EXPECT_FALSE(lease_err.has_value());

  const auto vk_probe = ProbeVulkanDirectDisplay();
  EXPECT_FALSE(vk_probe.diagnostic_message.empty());
}

TEST(DpVrPackingTest, ClarityTiersAadtInvertibilitySrgbAndRotations) {
  const auto m1 = GetDpVrTierSpec(DpVrClarityTier::kMode1Linear);
  const auto m2 = GetDpVrTierSpec(DpVrClarityTier::kMode2Aadt);
  const auto m3 = GetDpVrTierSpec(DpVrClarityTier::kMode3EtAadt);

  EXPECT_EQ(m1.render_eye_width, 2800U);
  EXPECT_EQ(m1.render_eye_height, 2588U);
  EXPECT_EQ(m2.render_eye_width, 4200U);
  EXPECT_EQ(m2.render_eye_height, 3882U);
  EXPECT_EQ(m3.render_eye_width, 5600U);
  EXPECT_EQ(m3.render_eye_height, 5176U);
  EXPECT_EQ(m3.output_width, 5176U);
  EXPECT_EQ(m3.output_height, 2804U);
  EXPECT_EQ(m3.refresh_hz, 90U);

  // Mode 1 linear identity, Mode 2 fixed AADT, Mode 3 shifted ET-AADT round-trips.
  const std::array<AadtWarpParams, 3> cases{
      MakeAadtWarpParams(DpVrClarityTier::kMode1Linear, 0.5F, -0.5F),
      MakeAadtWarpParams(DpVrClarityTier::kMode2Aadt, 0.5F, -0.5F),
      MakeAadtWarpParams(DpVrClarityTier::kMode3EtAadt, 0.9F, -0.9F),
  };
  // Extreme gaze in Mode 3 must clamp center within [0.20, 0.80].
  EXPECT_LE(cases[2].gaze_u, 0.80F);
  EXPECT_GE(cases[2].gaze_u, 0.20F);
  EXPECT_LE(cases[2].gaze_v, 0.80F);
  EXPECT_GE(cases[2].gaze_v, 0.20F);

  for (const auto& p : cases) {
    float prev_u = -1.0F;
    for (int i = 0; i <= 20; ++i) {
      const float u = static_cast<float>(i) / 20.0F;
      const UvPoint fwd = AadtForwardUv({u, 1.0F - u}, p);
      EXPECT_GT(fwd.u, prev_u);
      prev_u = fwd.u;
      const UvPoint inv = AadtInverseUv(fwd, p);
      EXPECT_NEAR(inv.u, u, 1.0e-5F);
      EXPECT_NEAR(inv.v, 1.0F - u, 1.0e-5F);
    }
  }

  // Exact Linear <-> sRGB round-trip.
  for (int i = 0; i <= 255; ++i) {
    const auto u8 = static_cast<uint8_t>(i);
    const float lin = SrgbU8ToLinear(u8);
    EXPECT_EQ(LinearToSrgbU8(lin), u8);
  }
  EXPECT_NEAR(SrgbToLinear(LinearToSrgb(0.18F)), 0.18F, 1.0e-5F);

  // 4-way eye rotation exact round-trips.
  const UvPoint sample{0.23F, 0.77F};
  for (const EyeRotation rot :
       {EyeRotation::kDeg0, EyeRotation::kDeg90Cw, EyeRotation::kDeg180, EyeRotation::kDeg270Cw}) {
    const UvPoint back = InverseRotateUv(RotateUv(sample, rot), rot);
    EXPECT_NEAR(back.u, sample.u, 1.0e-6F);
    EXPECT_NEAR(back.v, sample.v, 1.0e-6F);
  }
}

TEST(DpVrPackingTest, BitExact457BitMetadataAndSentinelScanlineRoundTrip) {
  DpVrEyeMetadata left_meta{};
  left_meta.frame_index = 0x1234ABCDU;
  left_meta.fov = {-1.1525F, 1.0475F, 1.095F, -1.105F};
  left_meta.orientation = {0.125F, -0.25F, 0.5F, 0.8196798F};
  left_meta.position = {-0.032F, 1.675F, -0.4125F};
  left_meta.gaze = {0.275F, -0.1875F};

  DpVrEyeMetadata right_meta = left_meta;
  right_meta.position[0] = 0.032F;
  right_meta.gaze = {0.265F, -0.1875F};

  const auto bits = EncodeDpVrMetadataBits(left_meta);
  EXPECT_EQ(bits.size(), 457U);

  const auto decoded_bits = DecodeDpVrMetadataBits(bits);
  ASSERT_TRUE(decoded_bits.has_value());
  EXPECT_EQ(*decoded_bits, left_meta);

  // Single-bit flip must be rejected by odd parity check.
  auto corrupted = bits;
  corrupted[100] ^= 1U;
  EXPECT_FALSE(DecodeDpVrMetadataBits(corrupted).has_value());

  // Full native 5176-wide stereo sentinel scanlines (using 4 rows for fast test execution).
  constexpr uint32_t kW = kDpVrOutputWidth;
  constexpr uint32_t kH = 4U;
  constexpr uint32_t kStride = kW * 4U;
  std::vector<uint8_t> frame(static_cast<size_t>(kStride) * kH, 0x7FU);

  ASSERT_TRUE(WriteMetadataToSentinelRowsBgra(frame, kW, kH, kStride, false, left_meta).ok());
  ASSERT_TRUE(WriteMetadataToSentinelRowsBgra(frame, kW, kH, kStride, true, right_meta).ok());

  // Simulate DSC mild compression noise (+/- 20 luma) on top row and verify resilience.
  for (size_t i = 0U; i < kStride; i += 4U) {
    for (size_t c = 0U; c < 3U; ++c) {
      frame[i + c] = (frame[i + c] == 0xFFU) ? 0xE6U : 0x16U;
    }
  }

  const auto dec_left = ReadMetadataFromSentinelRowsBgra(frame, kW, kH, kStride, false);
  const auto dec_right = ReadMetadataFromSentinelRowsBgra(frame, kW, kH, kStride, true);
  ASSERT_TRUE(dec_left.has_value());
  ASSERT_TRUE(dec_right.has_value());
  EXPECT_EQ(*dec_left, left_meta);
  EXPECT_EQ(*dec_right, right_meta);

  // Destroy top row completely -> must transparently recover from bottom sentinel row!
  std::fill(frame.begin(), frame.begin() + static_cast<std::ptrdiff_t>(kStride), 0x00U);
  const auto fallback_left = ReadMetadataFromSentinelRowsBgra(frame, kW, kH, kStride, false);
  ASSERT_TRUE(fallback_left.has_value());
  EXPECT_EQ(*fallback_left, left_meta);
}

TEST(DpVrDisplayTest, AdversarialEdidDisplayIdAndLiveWaylandLeaseZeroLeak) {
  // 1. Every truncated base block length 0..127 must be rejected cleanly.
  const auto valid_edid = BuildSyntheticEdid("PIR", 0x3241U, "PICO SpacePro", true);
  for (size_t len = 0U; len < 128U; ++len) {
    EXPECT_FALSE(ParseEdidBlock(std::span<const uint8_t>(valid_edid.data(), len)).has_value());
  }

  // 2. Claiming 255 extension blocks when only 128 bytes exist must NOT read out of bounds.
  std::vector<uint8_t> overclaim(valid_edid.begin(), valid_edid.begin() + 128);
  overclaim[126] = 255U;
  overclaim[127] = ComputeBlockChecksum(std::span<const uint8_t>(overclaim.data(), 127U));
  const auto parsed_overclaim = ParseEdidBlock(overclaim);
  ASSERT_TRUE(parsed_overclaim.has_value());
  EXPECT_EQ(parsed_overclaim->manufacturer_id, "PIR");

  // 3. Adversarial DisplayID extensions: zero payload_len, overflowing payload_len, zero-len
  // sub-block, and overflowing sub-block length.
  for (const auto& [payload_len, sub_len] :
       std::array<std::pair<uint8_t, uint8_t>, 4>{{{0U, 0U}, {255U, 20U}, {6U, 0U}, {10U, 250U}}}) {
    std::vector<uint8_t> mal(256U, 0U);
    std::copy_n(valid_edid.begin(), 128U, mal.begin());
    mal[126] = 1U;
    mal[127] = ComputeBlockChecksum(std::span<const uint8_t>(mal.data(), 127U));
    uint8_t* ext = mal.data() + 128U;
    ext[0] = 0x70U;
    ext[1] = 0x20U;
    ext[2] = payload_len;
    ext[5] = 0x22U;
    ext[6] = 0x00U;
    ext[7] = sub_len;
    ext[127] = ComputeBlockChecksum(std::span<const uint8_t>(ext, 127U));
    const auto res = ParseEdidBlock(mal);
    ASSERT_TRUE(res.has_value());
  }

  // 4. Invalid PNP manufacturer ID (all zeros) must be rejected.
  std::vector<uint8_t> bad_pnp(valid_edid.begin(), valid_edid.begin() + 128);
  bad_pnp[8] = 0U;
  bad_pnp[9] = 0U;
  bad_pnp[127] = ComputeBlockChecksum(std::span<const uint8_t>(bad_pnp.data(), 127U));
  EXPECT_FALSE(ParseEdidBlock(bad_pnp).has_value());

  // 5. Exercise live Wayland DRM lease enumeration when a Wayland session is active so ASan+LSan
  // verifies zero wl_proxy / wp_drm_lease_device_v1 leaks on real compositors.
  if (const char* wl = std::getenv("WAYLAND_DISPLAY"); wl != nullptr && wl[0] != '\0') {
    (void)WaylandDrmLeaseManager::EnumerateLeasableConnectors();
  }
}

TEST(DpVrPackingTest, Adversarial457BitNanInfAndInvertedAadtBounds) {
  auto build_raw_bits_with_float = [](size_t float_index, float bad_val) {
    DpVrEyeMetadata meta{};
    meta.frame_index = 7U;
    auto bits = EncodeDpVrMetadataBits(meta);
    const uint32_t raw = std::bit_cast<uint32_t>(bad_val);
    const size_t start = 8U + 32U + float_index * 32U;
    for (size_t i = 0U; i < 32U; ++i) {
      bits[start + i] = static_cast<uint8_t>((raw >> (31U - i)) & 1U);
    }
    uint32_t ones = 0U;
    for (size_t i = 0U; i < 456U; ++i) {
      ones += bits[i];
    }
    bits[456] = ((ones & 1U) == 0U) ? 1U : 0U;
    return bits;
  };

  // Every float slot (fov 0..3, orientation 4..7, position 8..10, gaze 11..12) rejects NaN & Inf.
  for (size_t slot = 0U; slot < 13U; ++slot) {
    EXPECT_FALSE(DecodeDpVrMetadataBits(
                     build_raw_bits_with_float(slot, std::numeric_limits<float>::quiet_NaN()))
                     .has_value());
    EXPECT_FALSE(DecodeDpVrMetadataBits(
                     build_raw_bits_with_float(slot, std::numeric_limits<float>::infinity()))
                     .has_value());
    EXPECT_FALSE(DecodeDpVrMetadataBits(
                     build_raw_bits_with_float(slot, -std::numeric_limits<float>::infinity()))
                     .has_value());
  }

  // Inverted min_center > max_center and non-finite fields in AadtWarpParams must never trigger UB.
  AadtWarpParams bad_params{};
  bad_params.min_center = 0.9F;
  bad_params.max_center = 0.1F;
  bad_params.gaze_u = std::numeric_limits<float>::quiet_NaN();
  bad_params.gaze_v = std::numeric_limits<float>::infinity();
  bad_params.strength_x = std::numeric_limits<float>::quiet_NaN();
  bad_params.strength_y = -5.0F;
  const UvPoint fwd = AadtForwardUv({0.3F, 0.7F}, bad_params);
  const UvPoint inv = AadtInverseUv(fwd, bad_params);
  EXPECT_TRUE(std::isfinite(fwd.u) && fwd.u >= 0.0F && fwd.u <= 1.0F);
  EXPECT_TRUE(std::isfinite(fwd.v) && fwd.v >= 0.0F && fwd.v <= 1.0F);
  EXPECT_TRUE(std::isfinite(inv.u) && inv.u >= 0.0F && inv.u <= 1.0F);
  EXPECT_TRUE(std::isfinite(inv.v) && inv.v >= 0.0F && inv.v <= 1.0F);
}

}  // namespace
}  // namespace openpico::vr
