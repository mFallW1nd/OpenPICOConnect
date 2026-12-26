#include <gtest/gtest.h>

#include <algorithm>
#include <string>
#include <vector>

#include "openpico/common/hardware_auto_tune.h"

namespace openpico::common {
namespace {

bool HasReason(const std::vector<std::string>& reasons, std::string_view code) {
  return std::find(reasons.begin(), reasons.end(), code) != reasons.end();
}

TEST(HardwareAutoTuneTest, Rtx3060DesktopOnWifiPcMatchesExpectedDevboxProfile) {
  HardwareProfileInput profile{};
  profile.gpu_name = "NVIDIA GeForce RTX 3060";
  profile.gpu_vram_mib = 12288U;
  profile.cpu_cores = 16U;
  profile.ram_mib = 32768U;
  profile.has_nvenc = true;
  profile.has_hevc_10bit = true;
  profile.has_av1 = false;
  profile.pc_wired_ethernet = false;
  profile.hmd_usb_connected = false;
  profile.hmd_model = "PICO 4 Ultra";

  const OptimalStreamingRecommendation rec = ComputeOptimalStreamingConfig(profile);
  EXPECT_EQ(rec.gpu_tier, HardwareGpuTier::kHigh);
  EXPECT_EQ(rec.tier_id, "high");
  EXPECT_EQ(rec.resolution_preset, "hd");
  EXPECT_EQ(rec.per_eye_width, 2208U);
  EXPECT_EQ(rec.codec_id, "hevc_10bit");
  EXPECT_EQ(rec.bitrate_mbps, 50);
  EXPECT_TRUE(rec.auto_bitrate);
  EXPECT_EQ(rec.refresh_rate_hz, 90);
  EXPECT_TRUE(rec.video_buffer);
  EXPECT_FALSE(rec.super_resolution);
  EXPECT_FALSE(rec.asw);
  EXPECT_DOUBLE_EQ(rec.sharpen, 0.5);
  EXPECT_DOUBLE_EQ(rec.desktop_sharpen, 0.25);
  EXPECT_DOUBLE_EQ(rec.anti_flicker, 0.2);
  EXPECT_EQ(rec.audio_latency_ms, 30);
  EXPECT_TRUE(rec.mic_denoise);
  EXPECT_TRUE(rec.desktop_spatial_audio);
  EXPECT_EQ(rec.transport_profile, "wifi_wireless_pc");
  EXPECT_EQ(rec.hardware_summary, "NVIDIA GeForce RTX 3060 (12 GB) \xC2\xB7 NVENC");
  EXPECT_TRUE(HasReason(rec.reason_codes, "gpu_tier_high"));
  EXPECT_TRUE(HasReason(rec.reason_codes, "codec_hevc_10bit"));
  EXPECT_TRUE(HasReason(rec.reason_codes, "wifi_pc_wireless_cap"));
  EXPECT_FALSE(HasReason(rec.reason_codes, "vram_guardrail"));

  // Wired Ethernet PC on the same RTX 3060 unlocks 100 Mbps Wi-Fi ceiling.
  HardwareProfileInput wired = profile;
  wired.pc_wired_ethernet = true;
  const OptimalStreamingRecommendation wired_rec = ComputeOptimalStreamingConfig(wired);
  EXPECT_EQ(wired_rec.transport_profile, "wifi_wired_pc");
  EXPECT_EQ(wired_rec.bitrate_mbps, 100);

  // AVC fallback on wireless PC gets +15 Mbps headroom (50 + 15 = 65 Mbps).
  HardwareProfileInput avc_wireless = profile;
  avc_wireless.has_nvenc = false;
  avc_wireless.has_vaapi = false;
  avc_wireless.has_hevc_10bit = false;
  const OptimalStreamingRecommendation avc_rec = ComputeOptimalStreamingConfig(avc_wireless);
  EXPECT_EQ(avc_rec.codec_id, "avc");
  EXPECT_EQ(avc_rec.bitrate_mbps, 65);
}

TEST(HardwareAutoTuneTest, Rtx4090UsbSelectsFlagshipAv1LowLatency) {
  HardwareProfileInput profile{};
  profile.gpu_name = "NVIDIA GeForce RTX 4090";
  profile.gpu_vram_mib = 24576U;
  profile.cpu_cores = 24U;
  profile.ram_mib = 65536U;
  profile.has_nvenc = true;
  profile.has_hevc_10bit = true;
  profile.has_av1 = true;
  profile.pc_wired_ethernet = true;
  profile.hmd_usb_connected = true;
  profile.hmd_model = "PICO 4 Ultra";

  const OptimalStreamingRecommendation rec = ComputeOptimalStreamingConfig(profile);
  EXPECT_EQ(rec.gpu_tier, HardwareGpuTier::kFlagship);
  EXPECT_EQ(rec.tier_id, "flagship");
  EXPECT_EQ(rec.resolution_preset, "ultra_plus");
  EXPECT_EQ(rec.per_eye_width, 3480U);
  EXPECT_EQ(rec.codec_id, "av1");
  EXPECT_EQ(rec.bitrate_mbps, 250);
  EXPECT_FALSE(rec.auto_bitrate);
  EXPECT_EQ(rec.refresh_rate_hz, 90);
  EXPECT_FALSE(rec.video_buffer);
  EXPECT_TRUE(rec.super_resolution);
  EXPECT_FALSE(rec.asw);
  EXPECT_EQ(rec.transport_profile, "usb");
  EXPECT_EQ(rec.hardware_summary, "NVIDIA GeForce RTX 4090 (24 GB) \xC2\xB7 NVENC");
  EXPECT_TRUE(HasReason(rec.reason_codes, "gpu_tier_flagship"));
  EXPECT_TRUE(HasReason(rec.reason_codes, "codec_av1"));
  EXPECT_TRUE(HasReason(rec.reason_codes, "usb_low_latency"));
}

TEST(HardwareAutoTuneTest, Pico4NonUltraSkipsAv1AndFallsBackToHevc10Bit) {
  HardwareProfileInput profile{};
  profile.gpu_name = "NVIDIA GeForce RTX 4080 SUPER";
  profile.gpu_vram_mib = 16384U;
  profile.ram_mib = 32768U;
  profile.has_nvenc = true;
  profile.has_hevc_10bit = true;
  profile.has_av1 = true;
  profile.pc_wired_ethernet = true;
  profile.hmd_usb_connected = false;
  profile.hmd_model = "PICO 4";

  const OptimalStreamingRecommendation rec = ComputeOptimalStreamingConfig(profile);
  EXPECT_EQ(rec.gpu_tier, HardwareGpuTier::kExtreme);
  EXPECT_EQ(rec.resolution_preset, "ultra");
  EXPECT_EQ(rec.per_eye_width, 3120U);
  EXPECT_EQ(rec.codec_id, "hevc_10bit");
  EXPECT_EQ(rec.bitrate_mbps, 150);
  EXPECT_EQ(rec.transport_profile, "wifi_wired_pc");
  EXPECT_TRUE(rec.super_resolution);
  EXPECT_TRUE(HasReason(rec.reason_codes, "hmd_av1_unsupported"));
  EXPECT_TRUE(HasReason(rec.reason_codes, "codec_hevc_10bit"));
  EXPECT_TRUE(HasReason(rec.reason_codes, "wifi_pc_wired_ethernet"));

  // Swan / Space Pro / 4U / empty HMD model allow AV1 when GPU supports it.
  profile.hmd_model = "PICO Space Pro";
  EXPECT_EQ(ComputeOptimalStreamingConfig(profile).codec_id, "av1");
  profile.hmd_model = "space";
  EXPECT_EQ(ComputeOptimalStreamingConfig(profile).codec_id, "av1");
  profile.hmd_model = "swan";
  EXPECT_EQ(ComputeOptimalStreamingConfig(profile).codec_id, "av1");
  profile.hmd_model = "PICO 4U";
  EXPECT_EQ(ComputeOptimalStreamingConfig(profile).codec_id, "av1");
  profile.hmd_model.clear();
  EXPECT_EQ(ComputeOptimalStreamingConfig(profile).codec_id, "av1");
}

TEST(HardwareAutoTuneTest, LaptopMobileTierAdjustmentAndVendorClassification) {
  // RTX 3060 Laptop steps down from kHigh -> kStandard.
  EXPECT_EQ(ClassifyGpuTier("NVIDIA GeForce RTX 3060 Laptop GPU", 6144U, 16384U),
            HardwareGpuTier::kStandard);
  {
    HardwareProfileInput laptop{};
    laptop.gpu_name = "NVIDIA GeForce RTX 3060 Laptop GPU";
    laptop.gpu_vram_mib = 6144U;
    laptop.ram_mib = 16384U;
    laptop.has_nvenc = true;
    laptop.has_hevc_10bit = true;
    laptop.pc_wired_ethernet = true;
    const auto rec = ComputeOptimalStreamingConfig(laptop);
    EXPECT_EQ(rec.gpu_tier, HardwareGpuTier::kStandard);
    EXPECT_EQ(rec.resolution_preset, "sd");
    EXPECT_EQ(rec.per_eye_width, 1920U);
    EXPECT_EQ(rec.refresh_rate_hz, 72);
    EXPECT_EQ(rec.bitrate_mbps, 80);
    EXPECT_TRUE(HasReason(rec.reason_codes, "gpu_mobile_tier_adjust"));

    laptop.pc_wired_ethernet = false;
    EXPECT_EQ(ComputeOptimalStreamingConfig(laptop).bitrate_mbps, 45);
  }

  // NVIDIA families & boundary ordering (Ti / Super / 50-series / GTX).
  EXPECT_EQ(ClassifyGpuTier("NVIDIA GeForce RTX 5090", 32768U), HardwareGpuTier::kFlagship);
  EXPECT_EQ(ClassifyGpuTier("NVIDIA GeForce RTX 5080", 16384U), HardwareGpuTier::kFlagship);
  EXPECT_EQ(ClassifyGpuTier("NVIDIA GeForce RTX 5070 Ti", 16384U), HardwareGpuTier::kExtreme);
  EXPECT_EQ(ClassifyGpuTier("NVIDIA GeForce RTX 5070", 12288U), HardwareGpuTier::kUltra);
  EXPECT_EQ(ClassifyGpuTier("NVIDIA GeForce RTX 4070 Ti SUPER", 16384U), HardwareGpuTier::kUltra);
  EXPECT_EQ(ClassifyGpuTier("NVIDIA GeForce RTX 3080 Ti", 12288U), HardwareGpuTier::kUltra);
  EXPECT_EQ(ClassifyGpuTier("NVIDIA GeForce RTX 3070 Ti", 8192U), HardwareGpuTier::kHigh);
  EXPECT_EQ(ClassifyGpuTier("NVIDIA GeForce RTX 3070", 8192U), HardwareGpuTier::kHigh);
  EXPECT_EQ(ClassifyGpuTier("NVIDIA GeForce RTX 3050", 8192U), HardwareGpuTier::kStandard);
  EXPECT_EQ(ClassifyGpuTier("NVIDIA GeForce GTX 1070", 8192U), HardwareGpuTier::kStandard);
  EXPECT_EQ(ClassifyGpuTier("NVIDIA GeForce GTX 1660 SUPER", 6144U), HardwareGpuTier::kStandard);
  EXPECT_EQ(ClassifyGpuTier("NVIDIA GeForce GTX 1060 6GB", 6144U), HardwareGpuTier::kEntry);

  // AMD Radeon RX families (never misclassified as iGPU).
  EXPECT_EQ(ClassifyGpuTier("AMD Radeon RX 7900 XTX", 24576U), HardwareGpuTier::kExtreme);
  EXPECT_EQ(ClassifyGpuTier("AMD Radeon RX 7900 XT", 20480U), HardwareGpuTier::kExtreme);
  EXPECT_EQ(ClassifyGpuTier("AMD Radeon RX 7800 XT", 16384U), HardwareGpuTier::kUltra);
  EXPECT_EQ(ClassifyGpuTier("AMD Radeon RX 6800 XT", 16384U), HardwareGpuTier::kUltra);
  EXPECT_EQ(ClassifyGpuTier("AMD Radeon RX 6700 XT", 12288U), HardwareGpuTier::kHigh);
  EXPECT_EQ(ClassifyGpuTier("AMD Radeon RX 6600", 8192U), HardwareGpuTier::kStandard);
  EXPECT_EQ(ClassifyGpuTier("AMD Radeon RX 5600 XT", 6144U), HardwareGpuTier::kStandard);

  // Intel Arc discrete GPUs.
  EXPECT_EQ(ClassifyGpuTier("Intel(R) Arc(TM) A770 Graphics", 16384U), HardwareGpuTier::kHigh);
  EXPECT_EQ(ClassifyGpuTier("Intel Arc B580", 12288U), HardwareGpuTier::kHigh);
  EXPECT_EQ(ClassifyGpuTier("Intel(R) Arc(TM) A580 Graphics", 8192U), HardwareGpuTier::kStandard);
}

TEST(HardwareAutoTuneTest, IntegratedGpusResolveToEntryWithAsw) {
  EXPECT_EQ(ClassifyGpuTier("AMD Radeon(TM) Graphics", 2048U), HardwareGpuTier::kEntry);
  EXPECT_EQ(ClassifyGpuTier("AMD Radeon 780M Graphics", 0U), HardwareGpuTier::kEntry);
  EXPECT_EQ(ClassifyGpuTier("AMD Radeon 890M Graphics", 0U), HardwareGpuTier::kEntry);
  EXPECT_EQ(ClassifyGpuTier("Intel(R) UHD Graphics 770", 0U), HardwareGpuTier::kEntry);
  EXPECT_EQ(ClassifyGpuTier("Intel(R) Iris(R) Xe Graphics", 0U), HardwareGpuTier::kEntry);
  EXPECT_EQ(ClassifyGpuTier("AMD Radeon Vega 8 Graphics", 0U), HardwareGpuTier::kEntry);

  HardwareProfileInput igpu{};
  igpu.gpu_name = "AMD Radeon(TM) Graphics";
  igpu.gpu_vram_mib = 2048U;
  igpu.has_vaapi = true;
  igpu.pc_wired_ethernet = false;
  const auto rec = ComputeOptimalStreamingConfig(igpu);
  EXPECT_EQ(rec.gpu_tier, HardwareGpuTier::kEntry);
  EXPECT_EQ(rec.resolution_preset, "smooth");
  EXPECT_EQ(rec.per_eye_width, 1728U);
  EXPECT_EQ(rec.refresh_rate_hz, 72);
  EXPECT_EQ(rec.codec_id, "hevc");
  EXPECT_EQ(rec.bitrate_mbps, 40);
  EXPECT_TRUE(rec.asw);
  EXPECT_FALSE(rec.super_resolution);
  EXPECT_EQ(rec.hardware_summary, "AMD Radeon(TM) Graphics (2 GB) \xC2\xB7 VA-API");
  EXPECT_TRUE(HasReason(rec.reason_codes, "gpu_integrated"));
}

TEST(HardwareAutoTuneTest, VramAndRamGuardrailsAndUnknownFallback) {
  // VRAM guardrail caps high-end GPU names when VRAM is tight.
  EXPECT_EQ(ClassifyGpuTier("NVIDIA GeForce RTX 4090", 12288U), HardwareGpuTier::kUltra);
  EXPECT_EQ(ClassifyGpuTier("NVIDIA GeForce RTX 4080", 8192U), HardwareGpuTier::kHigh);
  EXPECT_EQ(ClassifyGpuTier("NVIDIA GeForce RTX 3060", 6144U), HardwareGpuTier::kStandard);
  EXPECT_EQ(ClassifyGpuTier("NVIDIA GeForce RTX 3060", 4096U), HardwareGpuTier::kEntry);

  HardwareProfileInput vram_limited{};
  vram_limited.gpu_name = "NVIDIA GeForce RTX 4080";
  vram_limited.gpu_vram_mib = 8192U;
  vram_limited.ram_mib = 32768U;
  vram_limited.has_nvenc = true;
  vram_limited.has_hevc_10bit = true;
  const auto vram_rec = ComputeOptimalStreamingConfig(vram_limited);
  EXPECT_EQ(vram_rec.gpu_tier, HardwareGpuTier::kHigh);
  EXPECT_TRUE(HasReason(vram_rec.reason_codes, "vram_guardrail"));

  // System RAM guardrail (< 12 GiB) caps at kStandard.
  HardwareProfileInput ram_limited{};
  ram_limited.gpu_name = "NVIDIA GeForce RTX 3080";
  ram_limited.gpu_vram_mib = 10240U;
  ram_limited.ram_mib = 8192U;
  ram_limited.has_nvenc = true;
  const auto ram_rec = ComputeOptimalStreamingConfig(ram_limited);
  EXPECT_EQ(ram_rec.gpu_tier, HardwareGpuTier::kStandard);
  EXPECT_TRUE(HasReason(ram_rec.reason_codes, "ram_guardrail"));

  // Unknown GPU without HW encoders falls back safely to kStandard + AVC (+100 Mbps bonus on USB).
  HardwareProfileInput unknown{};
  unknown.gpu_name = "Custom PCIe Display Adapter";
  unknown.gpu_vram_mib = 0U;
  unknown.hmd_usb_connected = true;
  const auto unk_rec = ComputeOptimalStreamingConfig(unknown);
  EXPECT_EQ(unk_rec.gpu_tier, HardwareGpuTier::kStandard);
  EXPECT_EQ(unk_rec.resolution_preset, "sd");
  EXPECT_EQ(unk_rec.codec_id, "avc");
  EXPECT_EQ(unk_rec.bitrate_mbps, 250);  // 150 base + 100 AVC USB bonus
  EXPECT_FALSE(unk_rec.auto_bitrate);
  EXPECT_FALSE(unk_rec.video_buffer);
  EXPECT_TRUE(HasReason(unk_rec.reason_codes, "gpu_unknown_fallback"));
  EXPECT_TRUE(HasReason(unk_rec.reason_codes, "codec_avc_fallback"));
}

}  // namespace
}  // namespace openpico::common
