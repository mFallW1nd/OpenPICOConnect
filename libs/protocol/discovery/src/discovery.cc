#include "openpico/protocol/discovery.h"

#include <arpa/inet.h>
#include <netinet/in.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cstdint>
#include <fstream>
#include <limits>
#include <random>
#include <string>

namespace openpico::protocol {
namespace {

constexpr std::string_view kAlnumCharset =
    "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";

[[nodiscard]] std::string_view TrimAscii(std::string_view text) noexcept {
  while (!text.empty() && std::isspace(static_cast<unsigned char>(text.front())) != 0) {
    text.remove_prefix(1U);
  }
  while (!text.empty() && std::isspace(static_cast<unsigned char>(text.back())) != 0) {
    text.remove_suffix(1U);
  }
  return text;
}

struct ParsedMajorMinor {
  uint32_t major = 0U;
  uint32_t minor = 0U;
  bool has_major = false;
  bool has_minor = false;
};

[[nodiscard]] bool ParseUintComponent(std::string_view text, size_t& pos, uint32_t& out) noexcept {
  if (pos >= text.size() || std::isdigit(static_cast<unsigned char>(text[pos])) == 0) {
    return false;
  }
  uint64_t value = 0U;
  constexpr uint64_t kMaxVal = std::numeric_limits<uint32_t>::max();
  while (pos < text.size() && std::isdigit(static_cast<unsigned char>(text[pos])) != 0) {
    const uint64_t digit = static_cast<uint64_t>(text[pos] - '0');
    if (value > (kMaxVal - digit) / 10U) {
      return false;
    }
    value = value * 10U + digit;
    ++pos;
  }
  out = static_cast<uint32_t>(value);
  return true;
}

[[nodiscard]] ParsedMajorMinor ParseMajorMinorVersion(std::string_view raw) noexcept {
  ParsedMajorMinor parsed{};
  std::string_view ver = TrimAscii(raw);
  if (ver.empty()) {
    return parsed;
  }
  if (ver.front() == 'v' || ver.front() == 'V') {
    ver.remove_prefix(1U);
  }

  size_t pos = 0U;
  if (!ParseUintComponent(ver, pos, parsed.major)) {
    return parsed;
  }
  parsed.has_major = true;

  if (pos < ver.size()) {
    if (ver[pos] == '.') {
      ++pos;
      if (!ParseUintComponent(ver, pos, parsed.minor)) {
        // Reject malformed minor components like "10." or "10.abc".
        return ParsedMajorMinor{};
      }
      parsed.has_minor = true;
      if (pos < ver.size() && ver[pos] != '.' && ver[pos] != '-' && ver[pos] != '+') {
        // Reject garbage suffixes like "2.5garbage".
        return ParsedMajorMinor{};
      }
    } else if (ver[pos] != '-' && ver[pos] != '+') {
      // Reject garbage suffixes like "10abc".
      return ParsedMajorMinor{};
    }
  }
  return parsed;
}

[[nodiscard]] bool ContainsAsciiCaseInsensitive(std::string_view haystack,
                                                std::string_view needle) noexcept {
  if (needle.empty() || haystack.size() < needle.size()) {
    return false;
  }
  const auto match = std::search(
      haystack.begin(), haystack.end(), needle.begin(), needle.end(), [](char lhs, char rhs) {
        return std::tolower(static_cast<unsigned char>(lhs)) ==
               std::tolower(static_cast<unsigned char>(rhs));
      });
  return match != haystack.end();
}

}  // namespace

std::string_view ToString(HeadsetProtocolGeneration generation) noexcept {
  switch (generation) {
    case HeadsetProtocolGeneration::kAuto:
      return "auto";
    case HeadsetProtocolGeneration::kV20_6:
      return "v20.6";
    case HeadsetProtocolGeneration::kV10_6:
      return "v10.6";
  }
  return "auto";
}

HeadsetProtocolGeneration DetectHeadsetProtocolGeneration(std::string_view service_version,
                                                          std::string_view device_model) noexcept {
  const ParsedMajorMinor ver = ParseMajorMinorVersion(service_version);
  if (ver.has_major) {
    if (ver.major >= 20U || (ver.major == 2U && ver.has_minor && ver.minor >= 5U)) {
      return HeadsetProtocolGeneration::kV20_6;
    }
    if (ver.major == 10U || ver.major == 1U) {
      return HeadsetProtocolGeneration::kV10_6;
    }
  }

  const std::string_view model = TrimAscii(device_model);
  if (model.empty()) {
    return HeadsetProtocolGeneration::kAuto;
  }

  if (ContainsAsciiCaseInsensitive(model, "swan") ||
      ContainsAsciiCaseInsensitive(model, "space pro") ||
      ContainsAsciiCaseInsensitive(model, "space_pro") ||
      ContainsAsciiCaseInsensitive(model, "spacepro")) {
    return HeadsetProtocolGeneration::kV20_6;
  }

  if (ContainsAsciiCaseInsensitive(model, "pico 4") ||
      ContainsAsciiCaseInsensitive(model, "pico4") ||
      ContainsAsciiCaseInsensitive(model, "neo 3") ||
      ContainsAsciiCaseInsensitive(model, "neo3") ||
      ContainsAsciiCaseInsensitive(model, "a8110") ||
      ContainsAsciiCaseInsensitive(model, "a8150") ||
      ContainsAsciiCaseInsensitive(model, "a9210")) {
    return HeadsetProtocolGeneration::kV10_6;
  }

  return HeadsetProtocolGeneration::kAuto;
}

std::string GenerateRandomAlnum(size_t length) {
  std::string out;
  out.resize(length);
  if (length == 0U) {
    return out;
  }

  std::vector<uint8_t> raw(length, 0U);
  bool filled = false;
  std::ifstream urandom("/dev/urandom", std::ios::binary);
  if (urandom.is_open()) {
    urandom.read(reinterpret_cast<char*>(raw.data()), static_cast<std::streamsize>(raw.size()));
    filled = (urandom.gcount() == static_cast<std::streamsize>(raw.size()));
  }

  if (!filled) {
    std::random_device rd;
    for (uint8_t& byte : raw) {
      byte = static_cast<uint8_t>(rd() & 0xFFU);
    }
  }

  for (size_t i = 0; i < length; ++i) {
    out[i] = kAlnumCharset[raw[i] % kAlnumCharset.size()];
  }
  return out;
}

std::string GenerateServiceId(common::StreamingServiceType service_type) {
  const std::string_view prefix = (service_type == common::StreamingServiceType::kMr)
                                      ? kHmdServiceIdPrefix
                                      : kExternalServiceIdPrefix;
  std::string id;
  id.reserve(prefix.size() + kServiceIdRandomSuffixLength);
  id.append(prefix);
  id.append(GenerateRandomAlnum(kServiceIdRandomSuffixLength));
  return id;
}

bool IsValidIpv4Address(std::string_view text) noexcept {
  if (text.empty() || text.size() > 15U) {
    return false;
  }
  std::array<char, 16> buf{};
  for (size_t i = 0; i < text.size(); ++i) {
    buf[i] = text[i];
  }
  buf[text.size()] = '\0';
  struct in_addr addr{};
  return inet_pton(AF_INET, buf.data(), &addr) == 1;
}

}  // namespace openpico::protocol
