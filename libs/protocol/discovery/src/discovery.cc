#include "openpico/protocol/discovery.h"

#include <arpa/inet.h>
#include <netinet/in.h>

#include <array>
#include <cstdint>
#include <fstream>
#include <random>
#include <string>

namespace openpico::protocol {
namespace {

constexpr std::string_view kAlnumCharset =
    "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";

}  // namespace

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
