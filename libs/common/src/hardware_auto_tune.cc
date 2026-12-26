#include "openpico/common/hardware_auto_tune.h"

#include <algorithm>
#include <cctype>
#include <optional>
#include <string>
#include <string_view>

namespace openpico::common {

namespace {

std::string NormalizeTokens(std::string_view raw) {
  // Strip parenthesized trademark markers like "(TM)", "(R)", "(C)" before tokenizing so
  // strings such as "AMD Radeon(TM) Graphics" normalize cleanly to " amd radeon graphics ".
  std::string cleaned;
  cleaned.reserve(raw.size());
  for (size_t i = 0U; i < raw.size();) {
    if (raw[i] == '(') {
      const size_t close = raw.find(')', i + 1U);
      if (close != std::string_view::npos && (close - i) <= 4U) {
        std::string inner;
        for (size_t j = i + 1U; j < close; ++j) {
          inner.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(raw[j]))));
        }
        if (inner == "r" || inner == "tm" || inner == "c") {
          cleaned.push_back(' ');
          i = close + 1U;
          continue;
        }
      }
    }
    cleaned.push_back(raw[i]);
    ++i;
  }

  std::string out;
  out.reserve(cleaned.size() + 2U);
  out.push_back(' ');
  bool prev_space = true;
  for (char raw_ch : cleaned) {
    const unsigned char ch = static_cast<unsigned char>(raw_ch);
    if (std::isalnum(ch) != 0) {
      out.push_back(static_cast<char>(std::tolower(ch)));
      prev_space = false;
    } else if (!prev_space) {
      out.push_back(' ');
      prev_space = true;
    }
  }
  if (out.back() != ' ') {
    out.push_back(' ');
  }
  return out;
}

std::string TrimWhitespace(std::string_view raw) {
  size_t begin = 0U;
  size_t end = raw.size();
  while (begin < end && std::isspace(static_cast<unsigned char>(raw[begin])) != 0) {
    ++begin;
  }
  while (end > begin && std::isspace(static_cast<unsigned char>(raw[end - 1U])) != 0) {
    --end;
  }
  return std::string(raw.substr(begin, end - begin));
}

bool HasTokenPhrase(std::string_view padded_norm, std::string_view phrase) {
  std::string needle;
  needle.reserve(phrase.size() + 2U);
  needle.push_back(' ');
  needle.append(phrase);
  needle.push_back(' ');
  return padded_norm.find(needle) != std::string_view::npos;
}

bool HasAnyPhrase(std::string_view padded_norm, std::initializer_list<std::string_view> phrases) {
  for (std::string_view phrase : phrases) {
    if (HasTokenPhrase(padded_norm, phrase)) {
      return true;
    }
  }
  return false;
}

bool IsMobileDiscreteGpu(std::string_view padded_norm) {
  if (HasAnyPhrase(padded_norm, {"laptop", "mobile", "max q", "maxq"})) {
    return true;
  }
  // Common mobile suffix tokens like "3060m", "6600m", "6700m", "6800m", "7600m", "7700s".
  return HasAnyPhrase(padded_norm,
                      {"3050m", "3060m", "3070m", "3080m", "4050m", "4060m", "4070m", "4080m",
                       "4090m", "6600m", "6700m", "6800m", "7600m", "7600s", "7700s"});
}

HardwareGpuTier StepDownTier(HardwareGpuTier tier) noexcept {
  const uint8_t raw = static_cast<uint8_t>(tier);
  return raw == 0U ? HardwareGpuTier::kEntry : static_cast<HardwareGpuTier>(raw - 1U);
}

HardwareGpuTier ClampTier(HardwareGpuTier tier, HardwareGpuTier cap) noexcept {
  return static_cast<uint8_t>(tier) > static_cast<uint8_t>(cap) ? cap : tier;
}

struct ModelMatch {
  HardwareGpuTier base_tier = HardwareGpuTier::kStandard;
  bool is_discrete = false;
  bool matched = false;
};

std::optional<ModelMatch> MatchNvidiaDiscrete(std::string_view norm) {
  const bool is_nvidia =
      HasAnyPhrase(norm, {"nvidia", "geforce", "rtx", "gtx", "quadro", "tesla"});
  if (!is_nvidia) {
    return std::nullopt;
  }

  // Flagship
  if (HasAnyPhrase(norm, {"5090", "5080", "4090", "4090d", "4090m", "6000 ada", "5000 ada"})) {
    return ModelMatch{HardwareGpuTier::kFlagship, true, true};
  }
  // Extreme
  if (HasAnyPhrase(norm, {"5070 ti", "4080 super", "4080", "4080m", "3090 ti", "3090",
                          "4500 ada", "a6000", "a5500", "a5000"})) {
    return ModelMatch{HardwareGpuTier::kExtreme, true, true};
  }
  // Ultra
  if (HasAnyPhrase(norm, {"5070", "4070 ti super", "4070 ti", "4070 super", "4070", "4070m",
                          "3080 ti", "3080", "3080m", "3070 ti", "4000 ada", "a4500", "a4000"})) {
    return ModelMatch{HardwareGpuTier::kUltra, true, true};
  }
  // High
  if (HasAnyPhrase(norm, {"5060 ti", "5060", "4060 ti", "4060", "4060m", "3070", "3070m",
                          "3060 ti", "3060", "3060m", "2080 ti", "2080 super", "2080",
                          "2070 super", "2070", "a3000", "a2000", "2000 ada"})) {
    return ModelMatch{HardwareGpuTier::kHigh, true, true};
  }
  // Standard
  if (HasAnyPhrase(norm, {"5050", "4050", "4050m", "3050 ti", "3050", "3050m", "2060 super",
                          "2060", "1660 ti", "1660 super", "1660", "1080 ti", "1080", "1070 ti",
                          "1070"})) {
    return ModelMatch{HardwareGpuTier::kStandard, true, true};
  }
  // Entry (< GTX 1070)
  if (HasAnyPhrase(norm, {"1060", "1650", "1050 ti", "1050", "1030", "980", "970", "960", "950",
                          "750", "mx550", "mx450", "mx350", "mx250", "mx150"})) {
    return ModelMatch{HardwareGpuTier::kEntry, true, true};
  }
  return std::nullopt;
}

std::optional<ModelMatch> MatchAmdDiscrete(std::string_view norm) {
  const bool has_rx = HasAnyPhrase(norm, {"rx", "radeon pro", "w7900", "w7800", "w6800"});
  if (!has_rx) {
    return std::nullopt;
  }

  // Extreme
  if (HasAnyPhrase(norm, {"9070 xt", "7900 xtx", "7900 xt", "w7900"})) {
    return ModelMatch{HardwareGpuTier::kExtreme, true, true};
  }
  // Ultra
  if (HasAnyPhrase(norm, {"9070", "7900 gre", "7800 xt", "6950 xt", "6900 xt", "6800 xt",
                          "w7800", "w6800"})) {
    return ModelMatch{HardwareGpuTier::kUltra, true, true};
  }
  // High
  if (HasAnyPhrase(norm, {"9060 xt", "9060", "7700 xt", "7700s", "7600 xt", "6800", "6800m",
                          "6750 xt", "6750 gre", "6700 xt", "6700", "6700m"})) {
    return ModelMatch{HardwareGpuTier::kHigh, true, true};
  }
  // Standard
  if (HasAnyPhrase(norm, {"7600", "7600m", "7600s", "6650 xt", "6600 xt", "6600", "6600m",
                          "5700 xt", "5700", "5600 xt", "5600"})) {
    return ModelMatch{HardwareGpuTier::kStandard, true, true};
  }
  // Entry
  if (HasAnyPhrase(norm, {"6500 xt", "6500", "6400", "5500 xt", "5500", "590", "580", "570",
                          "560", "550"})) {
    return ModelMatch{HardwareGpuTier::kEntry, true, true};
  }
  return std::nullopt;
}

std::optional<ModelMatch> MatchIntelDiscrete(std::string_view norm) {
  if (!HasTokenPhrase(norm, "arc")) {
    return std::nullopt;
  }
  if (HasAnyPhrase(norm, {"b580", "a770", "a750", "a770m", "a730m"})) {
    return ModelMatch{HardwareGpuTier::kHigh, true, true};
  }
  if (HasAnyPhrase(norm, {"b570", "a580", "a550m"})) {
    return ModelMatch{HardwareGpuTier::kStandard, true, true};
  }
  if (HasAnyPhrase(norm, {"a380", "a310", "a370m", "a350m"})) {
    return ModelMatch{HardwareGpuTier::kEntry, true, true};
  }
  return std::nullopt;
}

bool IsIntegratedOrSoftwareGpu(std::string_view norm) {
  if (HasAnyPhrase(norm, {"uhd", "iris", "hd graphics", "radeon graphics", "vega", "780m", "760m",
                          "890m", "880m", "680m", "660m", "renoir", "cezanne", "rembrandt",
                          "phoenix", "raphael", "granite ridge", "strix", "llvmpipe", "virgl",
                          "swrast", "apple m1", "apple m2", "apple m3", "apple m4"})) {
    return true;
  }
  // Intel integrated Arc Graphics (no discrete A/B model token matched above).
  if (HasTokenPhrase(norm, "intel") && HasTokenPhrase(norm, "arc")) {
    return true;
  }
  return false;
}

struct ClassifiedGpuResult {
  HardwareGpuTier tier = HardwareGpuTier::kStandard;
  bool mobile_adjusted = false;
  bool vram_capped = false;
  bool ram_capped = false;
  bool unknown_fallback = false;
  bool integrated = false;
};

ClassifiedGpuResult ClassifyGpuDetailed(std::string_view gpu_name, uint32_t gpu_vram_mib,
                                        uint32_t ram_mib) {
  ClassifiedGpuResult res;
  const std::string norm = NormalizeTokens(gpu_name);

  std::optional<ModelMatch> match = MatchNvidiaDiscrete(norm);
  if (!match.has_value()) {
    match = MatchAmdDiscrete(norm);
  }
  if (!match.has_value()) {
    match = MatchIntelDiscrete(norm);
  }

  if (match.has_value()) {
    res.tier = match->base_tier;
    if (match->is_discrete && IsMobileDiscreteGpu(norm)) {
      const HardwareGpuTier lowered = StepDownTier(res.tier);
      if (lowered != res.tier) {
        res.tier = lowered;
        res.mobile_adjusted = true;
      }
    }
  } else if (IsIntegratedOrSoftwareGpu(norm)) {
    res.tier = HardwareGpuTier::kEntry;
    res.integrated = true;
  } else {
    res.unknown_fallback = true;
    if (gpu_vram_mib == 0U) {
      res.tier = HardwareGpuTier::kStandard;
    } else if (gpu_vram_mib < 6144U) {
      res.tier = HardwareGpuTier::kEntry;
    } else if (gpu_vram_mib < 10240U) {
      res.tier = HardwareGpuTier::kStandard;
    } else {
      res.tier = HardwareGpuTier::kHigh;
    }
  }

  // Apply VRAM guardrails.
  if (gpu_vram_mib > 0U) {
    HardwareGpuTier vram_cap = HardwareGpuTier::kFlagship;
    if (gpu_vram_mib < 6144U) {
      vram_cap = HardwareGpuTier::kEntry;
    } else if (gpu_vram_mib < 8192U) {
      vram_cap = HardwareGpuTier::kStandard;
    } else if (gpu_vram_mib < 10240U) {
      vram_cap = HardwareGpuTier::kHigh;
    } else if (gpu_vram_mib < 14336U) {
      vram_cap = HardwareGpuTier::kUltra;
    }
    const HardwareGpuTier capped = ClampTier(res.tier, vram_cap);
    if (capped != res.tier) {
      res.tier = capped;
      res.vram_capped = true;
    }
  }

  // Apply system RAM guardrail.
  if (ram_mib > 0U && ram_mib < 12288U) {
    const HardwareGpuTier capped = ClampTier(res.tier, HardwareGpuTier::kStandard);
    if (capped != res.tier) {
      res.tier = capped;
      res.ram_capped = true;
    }
  }

  return res;
}

bool HmdSupportsAv1(std::string_view hmd_model) {
  const std::string trimmed = TrimWhitespace(hmd_model);
  if (trimmed.empty()) {
    return true;
  }
  const std::string norm = NormalizeTokens(trimmed);
  return norm.find("ultra") != std::string::npos || norm.find("swan") != std::string::npos ||
         norm.find("space") != std::string::npos || HasTokenPhrase(norm, "4u");
}

std::string FormatHardwareSummary(const HardwareProfileInput& profile) {
  std::string summary = TrimWhitespace(profile.gpu_name);
  if (summary.empty()) {
    summary = "Unknown GPU";
  }
  if (profile.gpu_vram_mib > 0U) {
    if (profile.gpu_vram_mib >= 1024U) {
      const uint32_t gb = (profile.gpu_vram_mib + 512U) / 1024U;
      summary += " (" + std::to_string(gb) + " GB)";
    } else {
      summary += " (" + std::to_string(profile.gpu_vram_mib) + " MB)";
    }
  }
  if (profile.has_nvenc) {
    summary += " \xC2\xB7 NVENC";
  } else if (profile.has_vaapi) {
    summary += " \xC2\xB7 VA-API";
  } else {
    summary += " \xC2\xB7 Software";
  }
  return summary;
}

}  // namespace

HardwareGpuTier ClassifyGpuTier(std::string_view gpu_name, uint32_t gpu_vram_mib,
                                uint32_t ram_mib) {
  return ClassifyGpuDetailed(gpu_name, gpu_vram_mib, ram_mib).tier;
}

OptimalStreamingRecommendation ComputeOptimalStreamingConfig(const HardwareProfileInput& profile) {
  OptimalStreamingRecommendation rec;
  const ClassifiedGpuResult gpu =
      ClassifyGpuDetailed(profile.gpu_name, profile.gpu_vram_mib, profile.ram_mib);
  rec.gpu_tier = gpu.tier;

  switch (gpu.tier) {
    case HardwareGpuTier::kEntry:
      rec.tier_id = "entry";
      rec.resolution_preset = "smooth";
      rec.per_eye_width = 1728U;
      rec.refresh_rate_hz = 72;
      break;
    case HardwareGpuTier::kStandard:
      rec.tier_id = "standard";
      rec.resolution_preset = "sd";
      rec.per_eye_width = 1920U;
      rec.refresh_rate_hz = 72;
      break;
    case HardwareGpuTier::kHigh:
      rec.tier_id = "high";
      rec.resolution_preset = "hd";
      rec.per_eye_width = 2208U;
      rec.refresh_rate_hz = 90;
      break;
    case HardwareGpuTier::kUltra:
      rec.tier_id = "ultra";
      rec.resolution_preset = "uhd";
      rec.per_eye_width = 2592U;
      rec.refresh_rate_hz = 90;
      break;
    case HardwareGpuTier::kExtreme:
      rec.tier_id = "extreme";
      rec.resolution_preset = "ultra";
      rec.per_eye_width = 3120U;
      rec.refresh_rate_hz = 90;
      break;
    case HardwareGpuTier::kFlagship:
      rec.tier_id = "flagship";
      rec.resolution_preset = "ultra_plus";
      rec.per_eye_width = 3480U;
      rec.refresh_rate_hz = 90;
      break;
  }

  rec.reason_codes.push_back("gpu_tier_" + rec.tier_id);
  if (gpu.integrated) {
    rec.reason_codes.push_back("gpu_integrated");
  }
  if (gpu.unknown_fallback) {
    rec.reason_codes.push_back("gpu_unknown_fallback");
  }
  if (gpu.mobile_adjusted) {
    rec.reason_codes.push_back("gpu_mobile_tier_adjust");
  }
  if (gpu.vram_capped) {
    rec.reason_codes.push_back("vram_guardrail");
  }
  if (gpu.ram_capped) {
    rec.reason_codes.push_back("ram_guardrail");
  }

  // Codec selection strictly grounded in probed hardware capabilities + HMD support.
  const bool av1_allowed = HmdSupportsAv1(profile.hmd_model);
  if (profile.has_av1 && av1_allowed) {
    rec.codec_id = "av1";
    rec.reason_codes.push_back("codec_av1");
  } else {
    if (profile.has_av1 && !av1_allowed) {
      rec.reason_codes.push_back("hmd_av1_unsupported");
    }
    if (profile.has_hevc_10bit) {
      rec.codec_id = "hevc_10bit";
      rec.reason_codes.push_back("codec_hevc_10bit");
    } else if (profile.has_nvenc || profile.has_vaapi) {
      rec.codec_id = "hevc";
      rec.reason_codes.push_back("codec_hevc");
    } else {
      rec.codec_id = "avc";
      rec.reason_codes.push_back("codec_avc_fallback");
    }
  }

  // Transport and bitrate tuning.
  if (profile.hmd_usb_connected) {
    rec.transport_profile = "usb";
    rec.auto_bitrate = false;
    rec.video_buffer = false;
    switch (gpu.tier) {
      case HardwareGpuTier::kEntry:
      case HardwareGpuTier::kStandard:
        rec.bitrate_mbps = 150;
        break;
      case HardwareGpuTier::kHigh:
      case HardwareGpuTier::kUltra:
        rec.bitrate_mbps = 200;
        break;
      case HardwareGpuTier::kExtreme:
      case HardwareGpuTier::kFlagship:
        rec.bitrate_mbps = 250;
        break;
    }
    if (rec.codec_id == "avc") {
      rec.bitrate_mbps += 100;
    }
    rec.reason_codes.push_back("usb_low_latency");
  } else if (profile.pc_wired_ethernet) {
    rec.transport_profile = "wifi_wired_pc";
    rec.auto_bitrate = true;
    rec.video_buffer = true;
    switch (gpu.tier) {
      case HardwareGpuTier::kEntry:
        rec.bitrate_mbps = 60;
        break;
      case HardwareGpuTier::kStandard:
        rec.bitrate_mbps = 80;
        break;
      case HardwareGpuTier::kHigh:
        rec.bitrate_mbps = 100;
        break;
      case HardwareGpuTier::kUltra:
        rec.bitrate_mbps = 120;
        break;
      case HardwareGpuTier::kExtreme:
      case HardwareGpuTier::kFlagship:
        rec.bitrate_mbps = 150;
        break;
    }
    rec.reason_codes.push_back("wifi_pc_wired_ethernet");
  } else {
    rec.transport_profile = "wifi_wireless_pc";
    rec.auto_bitrate = true;
    rec.video_buffer = true;
    switch (gpu.tier) {
      case HardwareGpuTier::kEntry:
        rec.bitrate_mbps = 40;
        break;
      case HardwareGpuTier::kStandard:
        rec.bitrate_mbps = 45;
        break;
      case HardwareGpuTier::kHigh:
      case HardwareGpuTier::kUltra:
      case HardwareGpuTier::kExtreme:
      case HardwareGpuTier::kFlagship:
        rec.bitrate_mbps = 50;
        break;
    }
    if (rec.codec_id == "avc") {
      rec.bitrate_mbps += 15;
    }
    rec.reason_codes.push_back("wifi_pc_wireless_cap");
  }

  rec.super_resolution = (static_cast<uint8_t>(gpu.tier) >=
                          static_cast<uint8_t>(HardwareGpuTier::kExtreme));
  rec.asw = (gpu.tier == HardwareGpuTier::kEntry);
  rec.sharpen = 0.5;
  rec.desktop_sharpen = 0.25;
  rec.anti_flicker = 0.2;
  rec.audio_latency_ms = 30;
  rec.mic_denoise = true;
  rec.desktop_spatial_audio = true;
  rec.hardware_summary = FormatHardwareSummary(profile);

  return rec;
}

}  // namespace openpico::common
