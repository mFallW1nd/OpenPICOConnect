#include <cstdint>
#include <string>
#include <unordered_map>

#include <gtest/gtest.h>

#include "openpico/common/error_codes.h"
#include "openpico/common/result.h"

namespace openpico::common::tests {
namespace {

TEST(ResultTest, PackingAndAccessors) {
  const Result ok = Result::Ok();
  EXPECT_TRUE(ok.ok());
  EXPECT_TRUE(ok.IsOk());
  EXPECT_TRUE(static_cast<bool>(ok));
  EXPECT_EQ(ok.code(), 0u);
  EXPECT_EQ(ok.Domain(), 0x00u);
  EXPECT_EQ(ok.LocalCode(), 0u);
  EXPECT_EQ(ok.Description(), "Success");

  const Result err(kDomainService, 0x0428u, "Access Denied To Find Device");
  EXPECT_FALSE(err.ok());
  EXPECT_FALSE(err.IsOk());
  EXPECT_FALSE(static_cast<bool>(err));
  EXPECT_EQ(err.code(), 0x10000428u);
  EXPECT_EQ(err.Code(), 0x10000428u);
  EXPECT_EQ(err.domain(), 0x10u);
  EXPECT_EQ(err.local_code(), 0x0428u);
  EXPECT_EQ(err.description(), "Access Denied To Find Device");
  EXPECT_EQ(err, errors::service::kAccessDenied);
  EXPECT_NE(err.ToString().find("0x10000428"), std::string::npos);

  // Upper 8 bits of local_code are masked out by Pack().
  EXPECT_EQ(Result::Pack(0x21u, 0xFF0003e9u), 0x210003e9u);
}

TEST(ResultTest, DescriptionClampedAt127Bytes) {
  const std::string long_desc(256, 'x');
  const Result r(kDomainClient, 4u, long_desc);
  EXPECT_EQ(r.description().size(), kMaxResultDescriptionBytes);
  EXPECT_EQ(r.description(), std::string(127, 'x'));
}

TEST(ResultTest, StatusOrErgonomics) {
  auto make_ok = []() -> StatusOr<int> { return 42; };
  auto make_err = []() -> StatusOr<int> { return std::unexpected(errors::client::kNetworkError); };

  const auto ok_res = make_ok();
  ASSERT_TRUE(ok_res.has_value());
  EXPECT_EQ(*ok_res, 42);

  const auto err_res = make_err();
  ASSERT_FALSE(err_res.has_value());
  EXPECT_EQ(err_res.error(), errors::client::kNetworkError);
  EXPECT_EQ(err_res.error().code(), 0x20000005u);
}

TEST(ErrorCodesTest, Complete138RegistryAndDomainCounts) {
  const auto all = AllErrorDefs();
  ASSERT_EQ(all.size(), 138u);

  std::unordered_map<uint8_t, size_t> domain_counts;
  for (const auto& def : all) {
    ++domain_counts[def.domain];
    EXPECT_FALSE(def.name.empty());
    EXPECT_FALSE(def.description.empty());
    EXPECT_LE(def.description.size(), kMaxResultDescriptionBytes);

    const Result r = def;
    EXPECT_EQ(r.code(), def.Packed());
    EXPECT_EQ(r.domain(), def.domain);
    EXPECT_EQ(r.local_code(), def.local_code);
    EXPECT_EQ(r.description(), def.description);
  }

  EXPECT_EQ(domain_counts[kDomainCommon], 1u);
  EXPECT_EQ(domain_counts[kDomainEngine], 29u);
  EXPECT_EQ(domain_counts[kDomainService], 95u);
  EXPECT_EQ(domain_counts[kDomainClient], 7u);
  EXPECT_EQ(domain_counts[kDomainPicoConnect], 6u);

  // Spot-check key verified codes and preserved upstream duplicate 0x1000042a (PIT-WIRE-01).
  EXPECT_EQ(errors::kOk.Packed(), 0x00000000u);
  EXPECT_EQ(errors::engine::kEncoderNotExited.Packed(), 0x010003e9u);
  EXPECT_EQ(errors::engine::kAudioDeviceAAudioNotSupported.Packed(), 0x010005e8u);
  EXPECT_EQ(errors::service::kConnectToOldVersionDevice.Packed(), 0x1000042au);
  EXPECT_EQ(errors::service::kAudioDeviceModuleNotInited.Packed(), 0x1000042au);
  EXPECT_NE(errors::service::kConnectToOldVersionDevice.description,
            errors::service::kAudioDeviceModuleNotInited.description);
  EXPECT_EQ(errors::service::kUsbSessionOffline.Packed(), 0x1000046cu);
  EXPECT_EQ(errors::client::kNetworkDisconnect.Packed(), 0x20000007u);
  EXPECT_EQ(errors::pico_connect::kParseJsonToMessageFailed.Packed(), 0x210003e9u);
}

TEST(ErrorCodesTest, TransportErrorCodeToResultMapping) {
  EXPECT_EQ(TransportErrorCodeToResult(0), errors::service::kDisconnectByPeer);

  EXPECT_EQ(TransportErrorCodeToResult(0x044d), errors::service::kUsbDeviceOpenFailed);
  EXPECT_EQ(TransportErrorCodeToResult(0x044e), errors::service::kUsbDeviceNoPermission);
  EXPECT_EQ(TransportErrorCodeToResult(0x044f), errors::service::kUsbDeviceDescriptorFailed);
  EXPECT_EQ(TransportErrorCodeToResult(0x0450), errors::service::kUsbDeviceConfigFailed);
  EXPECT_EQ(TransportErrorCodeToResult(0x0456), errors::service::kUsbInterfaceClaimFailed);
  EXPECT_EQ(TransportErrorCodeToResult(0x0458), errors::service::kUsbEndpointNotFound);
  EXPECT_EQ(TransportErrorCodeToResult(0x0459), errors::service::kUsbInterfaceNotSupported);
  EXPECT_EQ(TransportErrorCodeToResult(0x0460), errors::service::kUsbTransferSubmitFailed);
  EXPECT_EQ(TransportErrorCodeToResult(0x0461), errors::service::kUsbTransferIOError);
  EXPECT_EQ(TransportErrorCodeToResult(0x0462), errors::service::kUsbTransferTimeout);
  EXPECT_EQ(TransportErrorCodeToResult(0x0463), errors::service::kUsbTransferOverflow);
  EXPECT_EQ(TransportErrorCodeToResult(0x0464), errors::service::kUsbTransferPipeError);
  EXPECT_EQ(TransportErrorCodeToResult(0x0465), errors::service::kUsbTransferCancelled);
  EXPECT_EQ(TransportErrorCodeToResult(0x0466), errors::service::kUsbTransferNotComplete);
  EXPECT_EQ(TransportErrorCodeToResult(0x046a), errors::service::kUsbSessionNotActivated);
  EXPECT_EQ(TransportErrorCodeToResult(0x046c), errors::service::kUsbSessionOffline);
  EXPECT_EQ(TransportErrorCodeToResult(0x046d), errors::service::kUsbSessionSendQueueFull);
  EXPECT_EQ(TransportErrorCodeToResult(0x046e), errors::service::kUsbSessionStoppedByUser);
  EXPECT_EQ(TransportErrorCodeToResult(0x0474), errors::service::kUsbContextInitFailed);
  EXPECT_EQ(TransportErrorCodeToResult(0x0475), errors::service::kUsbEventLoopFailed);

  // Unmapped code inside USB range 1100..1199 -> "USB Transport Error"
  const Result generic_usb = TransportErrorCodeToResult(1150);
  EXPECT_EQ(generic_usb.domain(), kDomainService);
  EXPECT_EQ(generic_usb.local_code(), 1150u);
  EXPECT_EQ(generic_usb.description(), "USB Transport Error");

  // Code outside USB range -> "Transport Error"
  const Result generic_net = TransportErrorCodeToResult(123);
  EXPECT_EQ(generic_net.domain(), kDomainService);
  EXPECT_EQ(generic_net.local_code(), 123u);
  EXPECT_EQ(generic_net.description(), "Transport Error");
}

}  // namespace
}  // namespace openpico::common::tests
