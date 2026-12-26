// SPDX-License-Identifier: Apache-2.0
#include "openpico/vr/vrcft_osc_server.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <algorithm>
#include <bit>
#include <cerrno>
#include <cmath>
#include <cstring>
#include <format>
#include <limits>
#include <sstream>
#include <utility>

#include "openpico/base/log.h"
#include "openpico/common/error_codes.h"

namespace openpico::vr {

namespace {

constexpr size_t kMaxBundlePayloadBytes = 1200U;
constexpr size_t kMaxHttpRequestBytes = 4096U;
constexpr int kHttpSocketTimeoutMs = 250;
constexpr int kHttpClientTotalDeadlineMs = 350;
constexpr std::string_view kBundleTag = "#bundle";

void AppendBe32(std::vector<uint8_t>& out, uint32_t v) {
  out.push_back(static_cast<uint8_t>((v >> 24U) & 0xFFU));
  out.push_back(static_cast<uint8_t>((v >> 16U) & 0xFFU));
  out.push_back(static_cast<uint8_t>((v >> 8U) & 0xFFU));
  out.push_back(static_cast<uint8_t>(v & 0xFFU));
}

void AppendBe64(std::vector<uint8_t>& out, uint64_t v) {
  AppendBe32(out, static_cast<uint32_t>(v >> 32U));
  AppendBe32(out, static_cast<uint32_t>(v & 0xFFFFFFFFULL));
}

uint32_t ReadBe32(const uint8_t* p) noexcept {
  return (static_cast<uint32_t>(p[0]) << 24U) | (static_cast<uint32_t>(p[1]) << 16U) |
         (static_cast<uint32_t>(p[2]) << 8U) | static_cast<uint32_t>(p[3]);
}

uint64_t ReadBe64(const uint8_t* p) noexcept {
  return (static_cast<uint64_t>(ReadBe32(p)) << 32U) | static_cast<uint64_t>(ReadBe32(p + 4));
}

void AppendOscString(std::vector<uint8_t>& out, std::string_view s) {
  out.insert(out.end(), s.begin(), s.end());
  out.push_back(0U);
  while ((out.size() % 4U) != 0U) {
    out.push_back(0U);
  }
}

common::StatusOr<std::string> ReadOscString(std::span<const uint8_t> data, size_t& offset) {
  if (offset >= data.size()) {
    return std::unexpected(
        common::Result(common::kDomainEngine, 0x03EEU, "OSC string out of bounds"));
  }
  size_t nul_pos = offset;
  while (nul_pos < data.size() && data[nul_pos] != 0U) {
    ++nul_pos;
  }
  if (nul_pos >= data.size()) {
    return std::unexpected(
        common::Result(common::kDomainEngine, 0x03EEU, "OSC string missing NUL terminator"));
  }
  std::string result(reinterpret_cast<const char*>(data.data() + offset), nul_pos - offset);
  const size_t next_offset = ((nul_pos + 4U) / 4U) * 4U;
  if (next_offset > data.size()) {
    return std::unexpected(
        common::Result(common::kDomainEngine, 0x03EEU, "OSC string padding truncated"));
  }
  for (size_t i = nul_pos; i < next_offset; ++i) {
    if (data[i] != 0U) {
      return std::unexpected(
          common::Result(common::kDomainEngine, 0x03EEU, "OSC string padding non-zero"));
    }
  }
  offset = next_offset;
  return result;
}

float ClampUnit(float v) noexcept {
  if (!std::isfinite(v)) {
    return 0.0F;
  }
  return std::clamp(v, 0.0F, 1.0F);
}

float ClampSignedUnit(float v) noexcept {
  if (!std::isfinite(v)) {
    return 0.0F;
  }
  return std::clamp(v, -1.0F, 1.0F);
}

float BlendWeight(const ps_rpc::FacialSimulationDataEvent& face, PicoFaceBlendShape idx) noexcept {
  const auto pos = static_cast<int>(static_cast<size_t>(idx));
  if (pos < 0 || pos >= face.face_expression_weight_size()) {
    return 0.0F;
  }
  return ClampUnit(face.face_expression_weight(pos));
}

float VisemeWeight(const ps_rpc::FacialSimulationDataEvent& face, size_t idx) noexcept {
  const auto pos = static_cast<int>(idx);
  if (pos < 0 || pos >= face.lip_expression_data_size()) {
    return 0.0F;
  }
  return ClampUnit(face.lip_expression_data(pos));
}

void SetParam(VrcftParameterFrame& frame, VrcftParamId id, float val, float min_v,
              float max_v) noexcept {
  const auto idx = static_cast<size_t>(id);
  if (idx >= kVrcftParamCount || !std::isfinite(val)) {
    return;
  }
  frame.values[idx] = std::clamp(val, min_v, max_v);
  frame.valid[idx] = true;
}

std::string JsonEscape(std::string_view s) {
  std::string out;
  out.reserve(s.size() + 8U);
  for (const char ch : s) {
    const auto u = static_cast<unsigned char>(ch);
    switch (ch) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\b':
        out += "\\b";
        break;
      case '\f':
        out += "\\f";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (u < 0x20U) {
          out += std::format("\\u{:04x}", static_cast<unsigned>(u));
        } else {
          out.push_back(ch);
        }
        break;
    }
  }
  return out;
}

std::string FormatJsonFloat(float v) {
  if (!std::isfinite(v)) {
    return "0.0";
  }
  return std::format("{:.5f}", static_cast<double>(v));
}

constexpr std::array<VrcftParamSpec, kVrcftParamCount> kVrcftCatalog{{
    {VrcftParamId::kEyeLeftX, "/avatar/parameters/FT/v2/EyeLeftX", "EyeLeftX",
     "Left eye horizontal gaze [-1, 1]", -1.0F, 1.0F},
    {VrcftParamId::kEyeRightX, "/avatar/parameters/FT/v2/EyeRightX", "EyeRightX",
     "Right eye horizontal gaze [-1, 1]", -1.0F, 1.0F},
    {VrcftParamId::kEyeY, "/avatar/parameters/FT/v2/EyeY", "EyeY", "Combined eye vertical gaze",
     -1.0F, 1.0F},
    {VrcftParamId::kEyeLidLeft, "/avatar/parameters/FT/v2/EyeLidLeft", "EyeLidLeft",
     "Left eyelid openness [0, 1]", 0.0F, 1.0F},
    {VrcftParamId::kEyeLidRight, "/avatar/parameters/FT/v2/EyeLidRight", "EyeLidRight",
     "Right eyelid openness [0, 1]", 0.0F, 1.0F},
    {VrcftParamId::kEyeSquintLeft, "/avatar/parameters/FT/v2/EyeSquintLeft", "EyeSquintLeft",
     "Left eye squint [0, 1]", 0.0F, 1.0F},
    {VrcftParamId::kEyeSquintRight, "/avatar/parameters/FT/v2/EyeSquintRight", "EyeSquintRight",
     "Right eye squint [0, 1]", 0.0F, 1.0F},
    {VrcftParamId::kEyeDilation, "/avatar/parameters/FT/v2/EyeDilation", "EyeDilation",
     "Normalized pupil dilation [0, 1]", 0.0F, 1.0F},
    {VrcftParamId::kBrowInnerUp, "/avatar/parameters/FT/v2/BrowInnerUp", "BrowInnerUp",
     "Inner brow raise [0, 1]", 0.0F, 1.0F},
    {VrcftParamId::kBrowDownLeft, "/avatar/parameters/FT/v2/BrowDownLeft", "BrowDownLeft",
     "Left brow lower [0, 1]", 0.0F, 1.0F},
    {VrcftParamId::kBrowDownRight, "/avatar/parameters/FT/v2/BrowDownRight", "BrowDownRight",
     "Right brow lower [0, 1]", 0.0F, 1.0F},
    {VrcftParamId::kBrowOuterUpLeft, "/avatar/parameters/FT/v2/BrowOuterUpLeft", "BrowOuterUpLeft",
     "Left outer brow raise [0, 1]", 0.0F, 1.0F},
    {VrcftParamId::kBrowOuterUpRight, "/avatar/parameters/FT/v2/BrowOuterUpRight",
     "BrowOuterUpRight", "Right outer brow raise [0, 1]", 0.0F, 1.0F},
    {VrcftParamId::kCheekPuff, "/avatar/parameters/FT/v2/CheekPuff", "CheekPuff",
     "Combined cheek puff [0, 1]", 0.0F, 1.0F},
    {VrcftParamId::kCheekPuffLeft, "/avatar/parameters/FT/v2/CheekPuffLeft", "CheekPuffLeft",
     "Left cheek puff [0, 1]", 0.0F, 1.0F},
    {VrcftParamId::kCheekPuffRight, "/avatar/parameters/FT/v2/CheekPuffRight", "CheekPuffRight",
     "Right cheek puff [0, 1]", 0.0F, 1.0F},
    {VrcftParamId::kCheekSquintLeft, "/avatar/parameters/FT/v2/CheekSquintLeft", "CheekSquintLeft",
     "Left cheek squint [0, 1]", 0.0F, 1.0F},
    {VrcftParamId::kCheekSquintRight, "/avatar/parameters/FT/v2/CheekSquintRight",
     "CheekSquintRight", "Right cheek squint [0, 1]", 0.0F, 1.0F},
    {VrcftParamId::kNoseSneerLeft, "/avatar/parameters/FT/v2/NoseSneerLeft", "NoseSneerLeft",
     "Left nose sneer [0, 1]", 0.0F, 1.0F},
    {VrcftParamId::kNoseSneerRight, "/avatar/parameters/FT/v2/NoseSneerRight", "NoseSneerRight",
     "Right nose sneer [0, 1]", 0.0F, 1.0F},
    {VrcftParamId::kJawOpen, "/avatar/parameters/FT/v2/JawOpen", "JawOpen", "Jaw open [0, 1]",
     0.0F, 1.0F},
    {VrcftParamId::kJawX, "/avatar/parameters/FT/v2/JawX", "JawX", "Jaw lateral shift [-1, 1]",
     -1.0F, 1.0F},
    {VrcftParamId::kJawForward, "/avatar/parameters/FT/v2/JawForward", "JawForward",
     "Jaw protrusion [0, 1]", 0.0F, 1.0F},
    {VrcftParamId::kMouthClosed, "/avatar/parameters/FT/v2/MouthClosed", "MouthClosed",
     "Lips closed over open jaw [0, 1]", 0.0F, 1.0F},
    {VrcftParamId::kMouthSmileLeft, "/avatar/parameters/FT/v2/MouthSmileLeft", "MouthSmileLeft",
     "Left mouth smile [0, 1]", 0.0F, 1.0F},
    {VrcftParamId::kMouthSmileRight, "/avatar/parameters/FT/v2/MouthSmileRight", "MouthSmileRight",
     "Right mouth smile [0, 1]", 0.0F, 1.0F},
    {VrcftParamId::kMouthFrownLeft, "/avatar/parameters/FT/v2/MouthFrownLeft", "MouthFrownLeft",
     "Left mouth frown [0, 1]", 0.0F, 1.0F},
    {VrcftParamId::kMouthFrownRight, "/avatar/parameters/FT/v2/MouthFrownRight", "MouthFrownRight",
     "Right mouth frown [0, 1]", 0.0F, 1.0F},
    {VrcftParamId::kMouthDimpleLeft, "/avatar/parameters/FT/v2/MouthDimpleLeft", "MouthDimpleLeft",
     "Left mouth dimple [0, 1]", 0.0F, 1.0F},
    {VrcftParamId::kMouthDimpleRight, "/avatar/parameters/FT/v2/MouthDimpleRight",
     "MouthDimpleRight", "Right mouth dimple [0, 1]", 0.0F, 1.0F},
    {VrcftParamId::kMouthStretchLeft, "/avatar/parameters/FT/v2/MouthStretchLeft",
     "MouthStretchLeft", "Left mouth stretch [0, 1]", 0.0F, 1.0F},
    {VrcftParamId::kMouthStretchRight, "/avatar/parameters/FT/v2/MouthStretchRight",
     "MouthStretchRight", "Right mouth stretch [0, 1]", 0.0F, 1.0F},
    {VrcftParamId::kMouthUpperUpLeft, "/avatar/parameters/FT/v2/MouthUpperUpLeft",
     "MouthUpperUpLeft", "Left upper lip raise [0, 1]", 0.0F, 1.0F},
    {VrcftParamId::kMouthUpperUpRight, "/avatar/parameters/FT/v2/MouthUpperUpRight",
     "MouthUpperUpRight", "Right upper lip raise [0, 1]", 0.0F, 1.0F},
    {VrcftParamId::kMouthLowerDownLeft, "/avatar/parameters/FT/v2/MouthLowerDownLeft",
     "MouthLowerDownLeft", "Left lower lip depress [0, 1]", 0.0F, 1.0F},
    {VrcftParamId::kMouthLowerDownRight, "/avatar/parameters/FT/v2/MouthLowerDownRight",
     "MouthLowerDownRight", "Right lower lip depress [0, 1]", 0.0F, 1.0F},
    {VrcftParamId::kMouthPressLeft, "/avatar/parameters/FT/v2/MouthPressLeft", "MouthPressLeft",
     "Left lip press [0, 1]", 0.0F, 1.0F},
    {VrcftParamId::kMouthPressRight, "/avatar/parameters/FT/v2/MouthPressRight", "MouthPressRight",
     "Right lip press [0, 1]", 0.0F, 1.0F},
    {VrcftParamId::kMouthShrugUpper, "/avatar/parameters/FT/v2/MouthShrugUpper", "MouthShrugUpper",
     "Upper lip shrug [0, 1]", 0.0F, 1.0F},
    {VrcftParamId::kMouthShrugLower, "/avatar/parameters/FT/v2/MouthShrugLower", "MouthShrugLower",
     "Lower lip shrug [0, 1]", 0.0F, 1.0F},
    {VrcftParamId::kMouthFunnel, "/avatar/parameters/FT/v2/MouthFunnel", "MouthFunnel",
     "Mouth funnel [0, 1]", 0.0F, 1.0F},
    {VrcftParamId::kMouthPucker, "/avatar/parameters/FT/v2/MouthPucker", "MouthPucker",
     "Mouth pucker [0, 1]", 0.0F, 1.0F},
    {VrcftParamId::kMouthRollUpper, "/avatar/parameters/FT/v2/MouthRollUpper", "MouthRollUpper",
     "Upper lip roll inward [0, 1]", 0.0F, 1.0F},
    {VrcftParamId::kMouthRollLower, "/avatar/parameters/FT/v2/MouthRollLower", "MouthRollLower",
     "Lower lip roll inward [0, 1]", 0.0F, 1.0F},
    {VrcftParamId::kMouthX, "/avatar/parameters/FT/v2/MouthX", "MouthX",
     "Mouth lateral shift [-1, 1]", -1.0F, 1.0F},
    {VrcftParamId::kTongueOut, "/avatar/parameters/FT/v2/TongueOut", "TongueOut",
     "Tongue protrusion [0, 1]", 0.0F, 1.0F},
}};

std::string BuildLeafNodeJson(const VrcftParamSpec& spec, float value) {
  return std::format(
      "{{\"FULL_PATH\":\"{}\",\"TYPE\":\"f\",\"ACCESS\":3,\"DESCRIPTION\":\"{}\","
      "\"RANGE\":[{{\"MIN\":{},\"MAX\":{}}}],\"VALUE\":[{}]}}",
      JsonEscape(spec.address), JsonEscape(spec.description), FormatJsonFloat(spec.min_value),
      FormatJsonFloat(spec.max_value), FormatJsonFloat(value));
}

bool WriteAll(int fd, std::string_view payload, const std::atomic<bool>& stop_requested,
              std::chrono::steady_clock::time_point deadline) noexcept {
  size_t written = 0U;
  while (written < payload.size()) {
    if (stop_requested.load(std::memory_order_acquire)) {
      return false;
    }
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
      return false;
    }
    const ssize_t n =
        ::send(fd, payload.data() + written, payload.size() - written, MSG_NOSIGNAL | MSG_DONTWAIT);
    if (n > 0) {
      written += static_cast<size_t>(n);
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      const auto remain_ms =
          std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
      if (remain_ms <= 0) {
        return false;
      }
      struct pollfd pfd {};
      pfd.fd = fd;
      pfd.events = POLLOUT;
      if (::poll(&pfd, 1U, static_cast<int>(std::min<int64_t>(remain_ms, 50))) <= 0) {
        return false;
      }
      continue;
    }
    return false;
  }
  return true;
}

}  // namespace

// -----------------------------------------------------------------------------
// OSC 1.0 Codec Implementation
// -----------------------------------------------------------------------------

common::StatusOr<std::vector<uint8_t>> EncodeOscMessage(const OscMessage& msg) {
  if (msg.address.empty() || msg.address.front() != '/' ||
      msg.address.find('\0') != std::string::npos) {
    return std::unexpected(
        common::Result(common::kDomainEngine, 0x03EEU, "Invalid OSC address pattern"));
  }

  std::vector<uint8_t> out;
  out.reserve(msg.address.size() + 16U + msg.arguments.size() * 8U);
  AppendOscString(out, msg.address);

  std::string type_tags;
  type_tags.reserve(1U + msg.arguments.size());
  type_tags.push_back(',');
  for (const auto& arg : msg.arguments) {
    if (std::holds_alternative<int32_t>(arg)) {
      type_tags.push_back('i');
    } else if (std::holds_alternative<float>(arg)) {
      type_tags.push_back('f');
    } else if (std::holds_alternative<bool>(arg)) {
      type_tags.push_back(std::get<bool>(arg) ? 'T' : 'F');
    } else if (std::holds_alternative<std::string>(arg)) {
      type_tags.push_back('s');
    }
  }
  AppendOscString(out, type_tags);

  for (const auto& arg : msg.arguments) {
    if (const auto* iv = std::get_if<int32_t>(&arg)) {
      AppendBe32(out, static_cast<uint32_t>(*iv));
    } else if (const auto* fv = std::get_if<float>(&arg)) {
      const float safe = std::isfinite(*fv) ? *fv : 0.0F;
      AppendBe32(out, std::bit_cast<uint32_t>(safe));
    } else if (const auto* sv = std::get_if<std::string>(&arg)) {
      if (sv->find('\0') != std::string::npos) {
        return std::unexpected(
            common::Result(common::kDomainEngine, 0x03EEU, "OSC string arg contains NUL"));
      }
      AppendOscString(out, *sv);
    }
    // OSC 1.0 booleans ('T'/'F') carry zero argument payload bytes.
  }

  return out;
}

common::StatusOr<OscMessage> DecodeOscMessage(std::span<const uint8_t> data) {
  if (data.size() < 8U || (data.size() % 4U) != 0U) {
    return std::unexpected(
        common::Result(common::kDomainEngine, 0x03EEU, "OSC message length invalid or unaligned"));
  }

  size_t offset = 0U;
  auto addr = ReadOscString(data, offset);
  if (!addr) {
    return std::unexpected(addr.error());
  }
  if (addr->empty() || addr->front() != '/') {
    return std::unexpected(
        common::Result(common::kDomainEngine, 0x03EEU, "OSC message address must start with '/'"));
  }

  auto tags = ReadOscString(data, offset);
  if (!tags) {
    return std::unexpected(tags.error());
  }
  if (tags->empty() || tags->front() != ',') {
    return std::unexpected(
        common::Result(common::kDomainEngine, 0x03EEU, "OSC type tag string must start with ','"));
  }

  OscMessage msg{};
  msg.address = std::move(*addr);
  msg.arguments.reserve(tags->size() - 1U);

  for (size_t i = 1U; i < tags->size(); ++i) {
    const char tag = (*tags)[i];
    switch (tag) {
      case 'i': {
        if (offset + 4U > data.size()) {
          return std::unexpected(
              common::Result(common::kDomainEngine, 0x03EEU, "OSC int32 truncated"));
        }
        msg.arguments.emplace_back(static_cast<int32_t>(ReadBe32(data.data() + offset)));
        offset += 4U;
        break;
      }
      case 'f': {
        if (offset + 4U > data.size()) {
          return std::unexpected(
              common::Result(common::kDomainEngine, 0x03EEU, "OSC float32 truncated"));
        }
        const float raw = std::bit_cast<float>(ReadBe32(data.data() + offset));
        msg.arguments.emplace_back(std::isfinite(raw) ? raw : 0.0F);
        offset += 4U;
        break;
      }
      case 'T':
        msg.arguments.emplace_back(true);
        break;
      case 'F':
        msg.arguments.emplace_back(false);
        break;
      case 's': {
        auto s = ReadOscString(data, offset);
        if (!s) {
          return std::unexpected(s.error());
        }
        msg.arguments.emplace_back(std::move(*s));
        break;
      }
      default:
        return std::unexpected(
            common::Result(common::kDomainEngine, 0x03EDU, "Unsupported OSC type tag"));
    }
  }

  if (offset != data.size()) {
    return std::unexpected(
        common::Result(common::kDomainEngine, 0x03EEU, "OSC message has trailing unread bytes"));
  }
  return msg;
}

common::StatusOr<std::vector<uint8_t>> EncodeOscBundle(const OscBundle& bundle) {
  std::vector<uint8_t> out;
  out.reserve(16U + bundle.messages.size() * 48U);
  AppendOscString(out, kBundleTag);  // "#bundle\0" -> exactly 8 bytes
  AppendBe64(out, bundle.timetag);

  for (const auto& msg : bundle.messages) {
    auto encoded = EncodeOscMessage(msg);
    if (!encoded) {
      return std::unexpected(encoded.error());
    }
    if (encoded->size() > static_cast<size_t>(std::numeric_limits<int32_t>::max())) {
      return std::unexpected(
          common::Result(common::kDomainEngine, 0x03EEU, "OSC bundle element exceeds int32 max"));
    }
    AppendBe32(out, static_cast<uint32_t>(encoded->size()));
    out.insert(out.end(), encoded->begin(), encoded->end());
  }
  return out;
}

common::StatusOr<OscBundle> DecodeOscBundle(std::span<const uint8_t> data) {
  if (data.size() < 16U || (data.size() % 4U) != 0U) {
    return std::unexpected(
        common::Result(common::kDomainEngine, 0x03EEU, "OSC bundle too small or unaligned"));
  }
  if (std::memcmp(data.data(), "#bundle\0", 8U) != 0) {
    return std::unexpected(
        common::Result(common::kDomainEngine, 0x03EEU, "OSC bundle missing '#bundle' header"));
  }

  OscBundle bundle{};
  bundle.timetag = ReadBe64(data.data() + 8U);

  size_t offset = 16U;
  while (offset < data.size()) {
    if (offset + 4U > data.size()) {
      return std::unexpected(
          common::Result(common::kDomainEngine, 0x03EEU, "OSC bundle element size truncated"));
    }
    const auto elem_len_i32 = static_cast<int32_t>(ReadBe32(data.data() + offset));
    offset += 4U;
    if (elem_len_i32 <= 0 || (elem_len_i32 % 4) != 0) {
      return std::unexpected(
          common::Result(common::kDomainEngine, 0x03EEU, "OSC bundle element size invalid"));
    }
    const auto elem_len = static_cast<size_t>(elem_len_i32);
    if (elem_len > data.size() - offset) {
      return std::unexpected(
          common::Result(common::kDomainEngine, 0x03EEU, "OSC bundle element exceeds packet size"));
    }
    auto msg = DecodeOscMessage(data.subspan(offset, elem_len));
    if (!msg) {
      return std::unexpected(msg.error());
    }
    bundle.messages.push_back(std::move(*msg));
    offset += elem_len;
  }

  return bundle;
}

common::StatusOr<std::vector<OscMessage>> DecodeOscPacket(std::span<const uint8_t> data) {
  if (data.size() >= 8U && std::memcmp(data.data(), "#bundle\0", 8U) == 0) {
    auto bundle = DecodeOscBundle(data);
    if (!bundle) {
      return std::unexpected(bundle.error());
    }
    return std::move(bundle->messages);
  }
  auto msg = DecodeOscMessage(data);
  if (!msg) {
    return std::unexpected(msg.error());
  }
  std::vector<OscMessage> list;
  list.push_back(std::move(*msg));
  return list;
}

// -----------------------------------------------------------------------------
// PICO Face + Eye -> Unified Expressions v2 Mapping
// -----------------------------------------------------------------------------

std::span<const VrcftParamSpec> VrcftParamCatalog() noexcept { return kVrcftCatalog; }

VrcftParameterFrame MapPicoToVrcftParameters(const ps_rpc::FacialSimulationDataEvent* face,
                                             const EyeTrackingState* eye) noexcept {
  VrcftParameterFrame out{};

  const bool face_active = (face != nullptr) && face->is_active();
  const bool has_bs = face_active && (face->face_expression_weight_size() > 0);
  const bool upper_ok = has_bs && face->upper_face_data_valid();
  const bool lower_ok = has_bs && face->lower_face_data_valid();
  const bool visemes_ok =
      face_active && face->lower_face_data_valid() && (face->lip_expression_data_size() > 0);

  // 1. Eye tracking (prefer dedicated eye tracking sensor, fallback to ARKit eye blendshapes).
  if (eye != nullptr && eye->valid) {
    const float fov_x = ClampSignedUnit(eye->foveation_x);
    const float fov_y = ClampSignedUnit(eye->foveation_y);
    const float lx = eye->left_valid ? ClampSignedUnit(eye->left_gaze_2d_x) : fov_x;
    const float rx = eye->right_valid ? ClampSignedUnit(eye->right_gaze_2d_x) : fov_x;
    const float ly = ClampSignedUnit(eye->left_gaze_2d_y);
    const float ry = ClampSignedUnit(eye->right_gaze_2d_y);
    const float ey = eye->combined_valid ? fov_y : 0.5F * (ly + ry);
    SetParam(out, VrcftParamId::kEyeLeftX, lx, -1.0F, 1.0F);
    SetParam(out, VrcftParamId::kEyeRightX, rx, -1.0F, 1.0F);
    SetParam(out, VrcftParamId::kEyeY, ey, -1.0F, 1.0F);

    const float wide_l = upper_ok ? BlendWeight(*face, PicoFaceBlendShape::kEyeWideLeft) : 0.0F;
    const float wide_r = upper_ok ? BlendWeight(*face, PicoFaceBlendShape::kEyeWideRight) : 0.0F;
    const float open_l = ClampUnit(eye->left_openness);
    const float open_r = ClampUnit(eye->right_openness);
    const float lid_l = eye->left_blink ? 0.0F : ClampUnit(open_l * 0.75F + wide_l * 0.25F);
    const float lid_r = eye->right_blink ? 0.0F : ClampUnit(open_r * 0.75F + wide_r * 0.25F);
    SetParam(out, VrcftParamId::kEyeLidLeft, lid_l, 0.0F, 1.0F);
    SetParam(out, VrcftParamId::kEyeLidRight, lid_r, 0.0F, 1.0F);

    const float pl =
        (std::isfinite(eye->left_pupil_dilation) && eye->left_pupil_dilation > 0.0F)
            ? std::min(eye->left_pupil_dilation, 20.0F)
            : 0.0F;
    const float pr =
        (std::isfinite(eye->right_pupil_dilation) && eye->right_pupil_dilation > 0.0F)
            ? std::min(eye->right_pupil_dilation, 20.0F)
            : 0.0F;
    float avg_pupil = 0.5F * (pl + pr);
    if (avg_pupil > 1.0F) {
      // Normalize millimeter pupil diameter [2mm..8mm] into [0, 1].
      avg_pupil = ClampUnit((avg_pupil - 2.0F) / 6.0F);
    }
    SetParam(out, VrcftParamId::kEyeDilation, avg_pupil, 0.0F, 1.0F);
  } else if (upper_ok) {
    const float lx = ClampSignedUnit(BlendWeight(*face, PicoFaceBlendShape::kEyeLookInLeft) -
                                     BlendWeight(*face, PicoFaceBlendShape::kEyeLookOutLeft));
    const float rx = ClampSignedUnit(BlendWeight(*face, PicoFaceBlendShape::kEyeLookOutRight) -
                                     BlendWeight(*face, PicoFaceBlendShape::kEyeLookInRight));
    const float ly = ClampSignedUnit(BlendWeight(*face, PicoFaceBlendShape::kEyeLookUpLeft) -
                                     BlendWeight(*face, PicoFaceBlendShape::kEyeLookDownLeft));
    const float ry = ClampSignedUnit(BlendWeight(*face, PicoFaceBlendShape::kEyeLookUpRight) -
                                     BlendWeight(*face, PicoFaceBlendShape::kEyeLookDownRight));
    SetParam(out, VrcftParamId::kEyeLeftX, lx, -1.0F, 1.0F);
    SetParam(out, VrcftParamId::kEyeRightX, rx, -1.0F, 1.0F);
    SetParam(out, VrcftParamId::kEyeY, 0.5F * (ly + ry), -1.0F, 1.0F);

    const float blink_l = BlendWeight(*face, PicoFaceBlendShape::kEyeBlinkLeft);
    const float blink_r = BlendWeight(*face, PicoFaceBlendShape::kEyeBlinkRight);
    const float wide_l = BlendWeight(*face, PicoFaceBlendShape::kEyeWideLeft);
    const float wide_r = BlendWeight(*face, PicoFaceBlendShape::kEyeWideRight);
    SetParam(out, VrcftParamId::kEyeLidLeft, (1.0F - blink_l) * 0.75F + wide_l * 0.25F, 0.0F, 1.0F);
    SetParam(out, VrcftParamId::kEyeLidRight, (1.0F - blink_r) * 0.75F + wide_r * 0.25F, 0.0F,
             1.0F);
  }

  // 2. Upper face blendshapes (brows, squint).
  if (upper_ok) {
    SetParam(out, VrcftParamId::kEyeSquintLeft,
             BlendWeight(*face, PicoFaceBlendShape::kEyeSquintLeft), 0.0F, 1.0F);
    SetParam(out, VrcftParamId::kEyeSquintRight,
             BlendWeight(*face, PicoFaceBlendShape::kEyeSquintRight), 0.0F, 1.0F);
    SetParam(out, VrcftParamId::kBrowInnerUp, BlendWeight(*face, PicoFaceBlendShape::kBrowInnerUp),
             0.0F, 1.0F);
    SetParam(out, VrcftParamId::kBrowDownLeft,
             BlendWeight(*face, PicoFaceBlendShape::kBrowDownLeft), 0.0F, 1.0F);
    SetParam(out, VrcftParamId::kBrowDownRight,
             BlendWeight(*face, PicoFaceBlendShape::kBrowDownRight), 0.0F, 1.0F);
    SetParam(out, VrcftParamId::kBrowOuterUpLeft,
             BlendWeight(*face, PicoFaceBlendShape::kBrowOuterUpLeft), 0.0F, 1.0F);
    SetParam(out, VrcftParamId::kBrowOuterUpRight,
             BlendWeight(*face, PicoFaceBlendShape::kBrowOuterUpRight), 0.0F, 1.0F);
  }

  // 3. Lower face blendshapes (cheeks, nose, jaw, mouth, tongue).
  if (lower_ok) {
    const float puff = BlendWeight(*face, PicoFaceBlendShape::kCheekPuff);
    SetParam(out, VrcftParamId::kCheekPuff, puff, 0.0F, 1.0F);
    SetParam(out, VrcftParamId::kCheekPuffLeft, puff, 0.0F, 1.0F);
    SetParam(out, VrcftParamId::kCheekPuffRight, puff, 0.0F, 1.0F);
    SetParam(out, VrcftParamId::kCheekSquintLeft,
             BlendWeight(*face, PicoFaceBlendShape::kCheekSquintLeft), 0.0F, 1.0F);
    SetParam(out, VrcftParamId::kCheekSquintRight,
             BlendWeight(*face, PicoFaceBlendShape::kCheekSquintRight), 0.0F, 1.0F);
    SetParam(out, VrcftParamId::kNoseSneerLeft,
             BlendWeight(*face, PicoFaceBlendShape::kNoseSneerLeft), 0.0F, 1.0F);
    SetParam(out, VrcftParamId::kNoseSneerRight,
             BlendWeight(*face, PicoFaceBlendShape::kNoseSneerRight), 0.0F, 1.0F);

    SetParam(out, VrcftParamId::kJawOpen, BlendWeight(*face, PicoFaceBlendShape::kJawOpen), 0.0F,
             1.0F);
    SetParam(out, VrcftParamId::kJawX,
             BlendWeight(*face, PicoFaceBlendShape::kJawRight) -
                 BlendWeight(*face, PicoFaceBlendShape::kJawLeft),
             -1.0F, 1.0F);
    SetParam(out, VrcftParamId::kJawForward, BlendWeight(*face, PicoFaceBlendShape::kJawForward),
             0.0F, 1.0F);
    SetParam(out, VrcftParamId::kMouthClosed, BlendWeight(*face, PicoFaceBlendShape::kMouthClose),
             0.0F, 1.0F);
    SetParam(out, VrcftParamId::kMouthSmileLeft,
             BlendWeight(*face, PicoFaceBlendShape::kMouthSmileLeft), 0.0F, 1.0F);
    SetParam(out, VrcftParamId::kMouthSmileRight,
             BlendWeight(*face, PicoFaceBlendShape::kMouthSmileRight), 0.0F, 1.0F);
    SetParam(out, VrcftParamId::kMouthFrownLeft,
             BlendWeight(*face, PicoFaceBlendShape::kMouthFrownLeft), 0.0F, 1.0F);
    SetParam(out, VrcftParamId::kMouthFrownRight,
             BlendWeight(*face, PicoFaceBlendShape::kMouthFrownRight), 0.0F, 1.0F);
    SetParam(out, VrcftParamId::kMouthDimpleLeft,
             BlendWeight(*face, PicoFaceBlendShape::kMouthDimpleLeft), 0.0F, 1.0F);
    SetParam(out, VrcftParamId::kMouthDimpleRight,
             BlendWeight(*face, PicoFaceBlendShape::kMouthDimpleRight), 0.0F, 1.0F);
    SetParam(out, VrcftParamId::kMouthStretchLeft,
             BlendWeight(*face, PicoFaceBlendShape::kMouthStretchLeft), 0.0F, 1.0F);
    SetParam(out, VrcftParamId::kMouthStretchRight,
             BlendWeight(*face, PicoFaceBlendShape::kMouthStretchRight), 0.0F, 1.0F);
    SetParam(out, VrcftParamId::kMouthUpperUpLeft,
             BlendWeight(*face, PicoFaceBlendShape::kMouthUpperUpLeft), 0.0F, 1.0F);
    SetParam(out, VrcftParamId::kMouthUpperUpRight,
             BlendWeight(*face, PicoFaceBlendShape::kMouthUpperUpRight), 0.0F, 1.0F);
    SetParam(out, VrcftParamId::kMouthLowerDownLeft,
             BlendWeight(*face, PicoFaceBlendShape::kMouthLowerDownLeft), 0.0F, 1.0F);
    SetParam(out, VrcftParamId::kMouthLowerDownRight,
             BlendWeight(*face, PicoFaceBlendShape::kMouthLowerDownRight), 0.0F, 1.0F);
    SetParam(out, VrcftParamId::kMouthPressLeft,
             BlendWeight(*face, PicoFaceBlendShape::kMouthPressLeft), 0.0F, 1.0F);
    SetParam(out, VrcftParamId::kMouthPressRight,
             BlendWeight(*face, PicoFaceBlendShape::kMouthPressRight), 0.0F, 1.0F);
    SetParam(out, VrcftParamId::kMouthShrugUpper,
             BlendWeight(*face, PicoFaceBlendShape::kMouthShrugUpper), 0.0F, 1.0F);
    SetParam(out, VrcftParamId::kMouthShrugLower,
             BlendWeight(*face, PicoFaceBlendShape::kMouthShrugLower), 0.0F, 1.0F);
    SetParam(out, VrcftParamId::kMouthFunnel, BlendWeight(*face, PicoFaceBlendShape::kMouthFunnel),
             0.0F, 1.0F);
    SetParam(out, VrcftParamId::kMouthPucker, BlendWeight(*face, PicoFaceBlendShape::kMouthPucker),
             0.0F, 1.0F);
    SetParam(out, VrcftParamId::kMouthRollUpper,
             BlendWeight(*face, PicoFaceBlendShape::kMouthRollUpper), 0.0F, 1.0F);
    SetParam(out, VrcftParamId::kMouthRollLower,
             BlendWeight(*face, PicoFaceBlendShape::kMouthRollLower), 0.0F, 1.0F);
    SetParam(out, VrcftParamId::kMouthX,
             BlendWeight(*face, PicoFaceBlendShape::kMouthRight) -
                 BlendWeight(*face, PicoFaceBlendShape::kMouthLeft),
             -1.0F, 1.0F);
    SetParam(out, VrcftParamId::kTongueOut, BlendWeight(*face, PicoFaceBlendShape::kTongueOut),
             0.0F, 1.0F);
  } else if (visemes_ok) {
    // Viseme-only fallback (PICO 20-viseme lip sync mode: PP=0, o=2, O=3, u=5, aa=8, FF=10, U=11).
    const float vis_jaw = std::max(
        {VisemeWeight(*face, 8U), VisemeWeight(*face, 3U) * 0.85F, VisemeWeight(*face, 2U) * 0.6F});
    const float vis_funnel = std::max(VisemeWeight(*face, 2U), VisemeWeight(*face, 3U));
    const float vis_pucker = std::max(VisemeWeight(*face, 5U), VisemeWeight(*face, 11U));
    const float vis_closed = std::max(VisemeWeight(*face, 0U), VisemeWeight(*face, 10U));
    SetParam(out, VrcftParamId::kJawOpen, vis_jaw, 0.0F, 1.0F);
    SetParam(out, VrcftParamId::kMouthFunnel, vis_funnel, 0.0F, 1.0F);
    SetParam(out, VrcftParamId::kMouthPucker, vis_pucker, 0.0F, 1.0F);
    SetParam(out, VrcftParamId::kMouthClosed, vis_closed, 0.0F, 1.0F);
  }

  return out;
}

// -----------------------------------------------------------------------------
// VrcftOscServer Implementation
// -----------------------------------------------------------------------------

VrcftOscServer::VrcftOscServer(VrcftOscConfig config) : config_(std::move(config)) {
  if (!std::isfinite(config_.delta_epsilon) || config_.delta_epsilon < 0.0F) {
    config_.delta_epsilon = 0.005F;
  }
  if (config_.max_send_hz == 0U) {
    config_.max_send_hz = 60U;
  }
  config_.max_send_hz = std::min(config_.max_send_hz, 240U);
}

VrcftOscServer::~VrcftOscServer() { Stop(); }

common::Result VrcftOscServer::Start() {
  std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
  if (running_.load(std::memory_order_acquire)) {
    return common::Result::Ok();
  }

  // 1. Resolve UDP destination address (IPv4 or IPv6).
  int udp_family = AF_INET;
  std::array<uint8_t, 128> resolved_addr{};
  uint32_t resolved_len = 0U;
  sockaddr_in addr4{};
  sockaddr_in6 addr6{};
  if (::inet_pton(AF_INET, config_.target_host.c_str(), &addr4.sin_addr) == 1) {
    addr4.sin_family = AF_INET;
    addr4.sin_port = htons(config_.target_port);
    std::memcpy(resolved_addr.data(), &addr4, sizeof(addr4));
    resolved_len = static_cast<uint32_t>(sizeof(addr4));
    udp_family = AF_INET;
  } else if (::inet_pton(AF_INET6, config_.target_host.c_str(), &addr6.sin6_addr) == 1) {
    addr6.sin6_family = AF_INET6;
    addr6.sin6_port = htons(config_.target_port);
    std::memcpy(resolved_addr.data(), &addr6, sizeof(addr6));
    resolved_len = static_cast<uint32_t>(sizeof(addr6));
    udp_family = AF_INET6;
  } else {
    OPENPICO_LOG_ERROR("VrcftOscServer invalid target_host '{}'", config_.target_host);
    return common::Result(common::kDomainEngine, 0x03EEU, "Invalid VRCFT OSC target host");
  }

  base::UniqueFd udp_sock(::socket(udp_family, SOCK_DGRAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
  if (!udp_sock) {
    OPENPICO_LOG_ERROR("VrcftOscServer failed to create UDP socket: {}", std::strerror(errno));
    return common::Result(common::kDomainEngine, 0x03EEU, "Failed to create VRCFT UDP socket");
  }

  // 2. Optionally bind loopback OSCQuery HTTP responder.
  base::UniqueFd http_sock;
  base::UniqueFd wakeup_fd;
  uint16_t bound_port = 0U;

  if (config_.enable_oscquery_http) {
    sockaddr_in bind_addr{};
    bind_addr.sin_family = AF_INET;
    bind_addr.sin_port = htons(config_.oscquery_http_port);
    if (::inet_pton(AF_INET, config_.oscquery_bind_host.c_str(), &bind_addr.sin_addr) != 1) {
      OPENPICO_LOG_ERROR("VrcftOscServer invalid oscquery_bind_host '{}'",
                         config_.oscquery_bind_host);
      return common::Result(common::kDomainEngine, 0x03EEU, "Invalid OSCQuery bind host");
    }

    http_sock.Reset(::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
    if (!http_sock) {
      return common::Result(common::kDomainEngine, 0x03EEU, "Failed to create OSCQuery TCP socket");
    }
    const int reuse = 1;
    (void)::setsockopt(http_sock.Get(), SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse));
    if (::bind(http_sock.Get(), reinterpret_cast<const sockaddr*>(&bind_addr), sizeof(bind_addr)) !=
        0) {
      OPENPICO_LOG_ERROR("VrcftOscServer failed to bind OSCQuery {}:{}: {}",
                         config_.oscquery_bind_host, config_.oscquery_http_port,
                         std::strerror(errno));
      return common::Result(common::kDomainEngine, 0x03EEU, "Failed to bind OSCQuery HTTP socket");
    }
    if (::listen(http_sock.Get(), 8) != 0) {
      return common::Result(common::kDomainEngine, 0x03EEU, "Failed to listen on OSCQuery socket");
    }

    sockaddr_in actual{};
    socklen_t actual_len = sizeof(actual);
    if (::getsockname(http_sock.Get(), reinterpret_cast<sockaddr*>(&actual), &actual_len) == 0) {
      bound_port = ntohs(actual.sin_port);
    }

    wakeup_fd.Reset(::eventfd(0U, EFD_NONBLOCK | EFD_CLOEXEC));
    if (!wakeup_fd) {
      return common::Result(common::kDomainEngine, 0x03EEU, "Failed to create OSCQuery eventfd");
    }
  }

  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    target_sockaddr_ = resolved_addr;
    target_sockaddr_len_ = resolved_len;
    udp_fd_ = std::move(udp_sock);
    http_listen_fd_ = std::move(http_sock);
    http_wakeup_fd_ = std::move(wakeup_fd);
    has_sent_param_.fill(false);
    last_sent_values_.fill(0.0F);
    has_last_send_time_ = false;
  }

  oscquery_actual_port_.store(bound_port, std::memory_order_release);
  stop_requested_.store(false, std::memory_order_release);
  if (config_.enable_oscquery_http) {
    http_worker_ = std::jthread([this](std::stop_token) { HttpWorkerLoop(); });
  }
  running_.store(true, std::memory_order_release);

  OPENPICO_LOG_INFO("VrcftOscServer started (UDP {}:{}, OSCQuery HTTP {}:{})", config_.target_host,
                    config_.target_port, config_.oscquery_bind_host, bound_port);
  return common::Result::Ok();
}

void VrcftOscServer::Stop() {
  std::lock_guard<std::mutex> lifecycle_lock(lifecycle_mutex_);
  if (!running_.exchange(false, std::memory_order_acq_rel)) {
    return;
  }
  stop_requested_.store(true, std::memory_order_release);
  WakeHttpWorker();
  if (http_worker_.joinable()) {
    http_worker_.join();
  }
  std::lock_guard<std::mutex> lock(state_mutex_);
  http_listen_fd_.Reset();
  http_wakeup_fd_.Reset();
  udp_fd_.Reset();
  oscquery_actual_port_.store(0U, std::memory_order_release);
}

VrcftOscStats VrcftOscServer::Stats() const noexcept {
  return {
      packets_sent_.load(std::memory_order_relaxed),
      parameters_sent_.load(std::memory_order_relaxed),
      throttled_updates_.load(std::memory_order_relaxed),
      deduped_updates_.load(std::memory_order_relaxed),
      send_errors_.load(std::memory_order_relaxed),
      oscquery_requests_.load(std::memory_order_relaxed),
  };
}

bool VrcftOscServer::SendUdpBytes(std::span<const uint8_t> bytes) {
  if (!udp_fd_ || bytes.empty()) {
    return false;
  }
  const ssize_t sent =
      ::sendto(udp_fd_.Get(), bytes.data(), bytes.size(), MSG_DONTWAIT,
               reinterpret_cast<const sockaddr*>(target_sockaddr_.data()), target_sockaddr_len_);
  if (sent < 0 || static_cast<size_t>(sent) != bytes.size()) {
    send_errors_.fetch_add(1U, std::memory_order_relaxed);
    return false;
  }
  packets_sent_.fetch_add(1U, std::memory_order_relaxed);
  return true;
}

common::Result VrcftOscServer::SendRawMessage(const OscMessage& msg) {
  auto encoded = EncodeOscMessage(msg);
  if (!encoded) {
    return encoded.error();
  }
  std::lock_guard<std::mutex> lock(state_mutex_);
  if (!running_.load(std::memory_order_acquire) || !udp_fd_) {
    return common::Result(common::kDomainEngine, 0x03EEU, "VrcftOscServer is not running");
  }
  if (!SendUdpBytes(*encoded)) {
    return common::Result(common::kDomainEngine, 0x03EEU, "Failed to send UDP OSC message");
  }
  parameters_sent_.fetch_add(1U, std::memory_order_relaxed);
  return common::Result::Ok();
}

size_t VrcftOscServer::Update(const ps_rpc::FacialSimulationDataEvent* face,
                              const EyeTrackingState* eye,
                              std::chrono::steady_clock::time_point now, bool force_flush) {
  const VrcftParameterFrame mapped = MapPicoToVrcftParameters(face, eye);

  std::vector<OscMessage> pending_messages;
  std::vector<std::vector<uint8_t>> datagrams;

  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    for (size_t i = 0U; i < kVrcftParamCount; ++i) {
      if (mapped.valid[i]) {
        latest_values_.values[i] = mapped.values[i];
        latest_values_.valid[i] = true;
      }
    }

    if (!running_.load(std::memory_order_acquire) || !udp_fd_) {
      return 0U;
    }

    const auto min_interval = std::chrono::microseconds(1000000ULL / config_.max_send_hz);
    if (!force_flush && has_last_send_time_ && (now - last_send_time_) < min_interval) {
      throttled_updates_.fetch_add(1U, std::memory_order_relaxed);
      return 0U;
    }

    pending_messages.reserve(kVrcftParamCount);
    for (size_t i = 0U; i < kVrcftParamCount; ++i) {
      if (!mapped.valid[i]) {
        continue;
      }
      const float val = mapped.values[i];
      if (!force_flush && has_sent_param_[i] &&
          std::fabs(val - last_sent_values_[i]) < config_.delta_epsilon) {
        continue;
      }
      OscMessage msg{};
      msg.address = std::string(kVrcftCatalog[i].address);
      msg.arguments.emplace_back(val);
      pending_messages.push_back(std::move(msg));
      last_sent_values_[i] = val;
      has_sent_param_[i] = true;
    }

    if (pending_messages.empty()) {
      deduped_updates_.fetch_add(1U, std::memory_order_relaxed);
      return 0U;
    }

    last_send_time_ = now;
    has_last_send_time_ = true;

    if (config_.use_bundles) {
      OscBundle chunk{};
      size_t approx_bytes = 16U;
      for (auto& msg : pending_messages) {
        const size_t est = ((msg.address.size() + 4U) & ~size_t{3U}) + 12U;
        if (!chunk.messages.empty() && approx_bytes + est > kMaxBundlePayloadBytes) {
          if (auto enc = EncodeOscBundle(chunk); enc) {
            datagrams.push_back(std::move(*enc));
          }
          chunk.messages.clear();
          approx_bytes = 16U;
        }
        chunk.messages.push_back(std::move(msg));
        approx_bytes += est;
      }
      if (!chunk.messages.empty()) {
        if (auto enc = EncodeOscBundle(chunk); enc) {
          datagrams.push_back(std::move(*enc));
        }
      }
    } else {
      for (const auto& msg : pending_messages) {
        if (auto enc = EncodeOscMessage(msg); enc) {
          datagrams.push_back(std::move(*enc));
        }
      }
    }

    size_t sent_ok = 0U;
    for (const auto& dg : datagrams) {
      if (SendUdpBytes(dg)) {
        ++sent_ok;
      }
    }
    if (sent_ok > 0U) {
      parameters_sent_.fetch_add(pending_messages.size(), std::memory_order_relaxed);
    }
    return sent_ok > 0U ? pending_messages.size() : 0U;
  }
}

std::string VrcftOscServer::BuildHostInfoJson() const {
  return std::format(
      "{{\"NAME\":\"{}\",\"OSC_IP\":\"{}\",\"OSC_PORT\":{},\"OSC_TRANSPORT\":\"UDP\","
      "\"EXTENSIONS\":{{\"ACCESS\":true,\"VALUE\":true,\"RANGE\":true,\"DESCRIPTION\":true}}}}",
      JsonEscape(config_.service_name), JsonEscape(config_.oscquery_bind_host),
      config_.local_osc_port);
}

std::string VrcftOscServer::BuildNodeTreeJson(std::string_view path) const {
  VrcftParameterFrame snapshot{};
  {
    std::lock_guard<std::mutex> lock(state_mutex_);
    snapshot = latest_values_;
  }

  for (size_t i = 0U; i < kVrcftParamCount; ++i) {
    if (path == kVrcftCatalog[i].address) {
      return BuildLeafNodeJson(kVrcftCatalog[i], snapshot.values[i]);
    }
  }

  auto build_v2_node = [&]() -> std::string {
    std::string out =
        "{\"FULL_PATH\":\"/avatar/parameters/FT/v2\",\"DESCRIPTION\":"
        "\"OpenPICOConnect VRCFaceTracking Unified Expressions v2\",\"CONTENTS\":{";
    for (size_t i = 0U; i < kVrcftParamCount; ++i) {
      if (i > 0U) {
        out.push_back(',');
      }
      out += std::format("\"{}\":{}", JsonEscape(kVrcftCatalog[i].name),
                         BuildLeafNodeJson(kVrcftCatalog[i], snapshot.values[i]));
    }
    out += "}}";
    return out;
  };

  if (path == "/avatar/parameters/FT/v2") {
    return build_v2_node();
  }
  if (path == "/avatar/parameters/FT") {
    return std::format("{{\"FULL_PATH\":\"/avatar/parameters/FT\",\"CONTENTS\":{{\"v2\":{}}}}}",
                       build_v2_node());
  }
  if (path == "/avatar/parameters") {
    return std::format(
        "{{\"FULL_PATH\":\"/avatar/parameters\",\"CONTENTS\":{{\"FT\":{{\"FULL_PATH\":"
        "\"/avatar/parameters/FT\",\"CONTENTS\":{{\"v2\":{}}}}}}}}}",
        build_v2_node());
  }
  if (path == "/avatar") {
    return std::format(
        "{{\"FULL_PATH\":\"/avatar\",\"CONTENTS\":{{\"parameters\":{{\"FULL_PATH\":"
        "\"/avatar/parameters\",\"CONTENTS\":{{\"FT\":{{\"FULL_PATH\":"
        "\"/avatar/parameters/FT\",\"CONTENTS\":{{\"v2\":{}}}}}}}}}}}}}",
        build_v2_node());
  }
  if (path == "/" || path.empty()) {
    return std::format(
        "{{\"FULL_PATH\":\"/\",\"DESCRIPTION\":\"OpenPICOConnect OSCQuery Root\",\"CONTENTS\":"
        "{{\"avatar\":{{\"FULL_PATH\":\"/avatar\",\"CONTENTS\":{{\"parameters\":{{\"FULL_PATH\":"
        "\"/avatar/parameters\",\"CONTENTS\":{{\"FT\":{{\"FULL_PATH\":\"/avatar/parameters/FT\","
        "\"CONTENTS\":{{\"v2\":{}}}}}}}}}}}}}}}}}",
        build_v2_node());
  }
  return {};
}

void VrcftOscServer::WakeHttpWorker() noexcept {
  const int fd = http_wakeup_fd_.Get();
  if (fd >= 0) {
    const uint64_t one = 1ULL;
    const ssize_t ignored = ::write(fd, &one, sizeof(one));
    (void)ignored;
  }
}

void VrcftOscServer::HttpWorkerLoop() {
  while (!stop_requested_.load(std::memory_order_acquire)) {
    struct pollfd pfds[2]{};
    pfds[0].fd = http_wakeup_fd_.Get();
    pfds[0].events = POLLIN;
    pfds[1].fd = http_listen_fd_.Get();
    pfds[1].events = POLLIN;

    const int rc = ::poll(pfds, 2U, 200);
    if (rc < 0) {
      if (errno == EINTR) {
        continue;
      }
      break;
    }
    if ((pfds[0].revents & POLLIN) != 0) {
      uint64_t drained = 0ULL;
      const ssize_t ignored = ::read(http_wakeup_fd_.Get(), &drained, sizeof(drained));
      (void)ignored;
      if (stop_requested_.load(std::memory_order_acquire)) {
        break;
      }
    }
    if ((pfds[1].revents & POLLIN) != 0) {
      while (!stop_requested_.load(std::memory_order_acquire)) {
        base::UniqueFd client(::accept4(http_listen_fd_.Get(), nullptr, nullptr,
                                        SOCK_NONBLOCK | SOCK_CLOEXEC));
        if (!client) {
          if (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR) {
            break;
          }
          break;
        }
        HandleHttpClient(client.Get());
      }
    }
  }
}

void VrcftOscServer::HandleHttpClient(int client_fd) {
  struct timeval tv {};
  tv.tv_sec = 0;
  tv.tv_usec = kHttpSocketTimeoutMs * 1000;
  (void)::setsockopt(client_fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
  (void)::setsockopt(client_fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));

  const auto deadline =
      std::chrono::steady_clock::now() + std::chrono::milliseconds(kHttpClientTotalDeadlineMs);

  std::string request;
  request.reserve(512U);
  std::array<char, 1024> buf{};
  bool header_complete = false;
  bool payload_too_large = false;

  while (!stop_requested_.load(std::memory_order_acquire)) {
    const auto now = std::chrono::steady_clock::now();
    if (now >= deadline) {
      break;
    }
    const auto remain_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count();
    struct pollfd pfd {};
    pfd.fd = client_fd;
    pfd.events = POLLIN;
    const int rc = ::poll(&pfd, 1U, static_cast<int>(std::min<int64_t>(remain_ms, 50)));
    if (rc < 0) {
      if (errno == EINTR) {
        continue;
      }
      break;
    }
    if (rc == 0) {
      continue;
    }
    const size_t max_read = std::min(buf.size(), (kMaxHttpRequestBytes + 1U) - request.size());
    if (max_read == 0U) {
      payload_too_large = true;
      break;
    }
    const ssize_t n = ::recv(client_fd, buf.data(), max_read, 0);
    if (n < 0) {
      if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK) {
        continue;
      }
      break;
    }
    if (n == 0) {
      break;
    }
    request.append(buf.data(), static_cast<size_t>(n));
    if (request.find("\r\n\r\n") != std::string::npos) {
      header_complete = true;
      break;
    }
    if (request.size() > kMaxHttpRequestBytes) {
      payload_too_large = true;
      break;
    }
  }

  if (payload_too_large) {
    const std::string body = "{\"error\":\"request_too_large\"}";
    const std::string resp = std::format(
        "HTTP/1.1 413 Payload Too Large\r\n"
        "Content-Type: application/json\r\n"
        "Content-Length: {}\r\n"
        "Connection: close\r\n"
        "\r\n{}",
        body.size(), body);
    (void)WriteAll(client_fd, resp, stop_requested_, deadline);
    return;
  }
  if (!header_complete) {
    return;
  }

  const size_t line_end = request.find("\r\n");
  if (line_end == std::string::npos) {
    return;
  }
  const std::string_view req_line(request.data(), line_end);
  const size_t sp1 = req_line.find(' ');
  if (sp1 == std::string_view::npos) {
    return;
  }
  const size_t sp2 = req_line.find(' ', sp1 + 1U);
  if (sp2 == std::string_view::npos) {
    return;
  }

  const std::string_view method = req_line.substr(0U, sp1);
  const std::string_view target = req_line.substr(sp1 + 1U, sp2 - sp1 - 1U);
  oscquery_requests_.fetch_add(1U, std::memory_order_relaxed);

  std::string status = "200 OK";
  std::string body;
  if (method != "GET") {
    status = "405 Method Not Allowed";
    body = "{\"error\":\"method_not_allowed\"}";
  } else {
    const size_t qpos = target.find('?');
    const std::string_view path =
        (qpos == std::string_view::npos) ? target : target.substr(0U, qpos);
    const std::string_view query =
        (qpos == std::string_view::npos) ? std::string_view{} : target.substr(qpos + 1U);

    if (query.find("HOST_INFO") != std::string_view::npos) {
      body = BuildHostInfoJson();
    } else {
      body = BuildNodeTreeJson(path);
      if (body.empty()) {
        status = "404 Not Found";
        body = "{\"error\":\"not_found\"}";
      }
    }
  }

  const std::string response = std::format(
      "HTTP/1.1 {}\r\n"
      "Content-Type: application/json\r\n"
      "Content-Length: {}\r\n"
      "Connection: close\r\n"
      "\r\n{}",
      status, body.size(), body);
  (void)WriteAll(client_fd, response, stop_requested_, deadline);
}

}  // namespace openpico::vr
