#include <gtest/gtest.h>

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <set>
#include <string>
#include <vector>

#include <nlohmann/json.hpp>

#include "openpico/common/error_codes.h"
#include "openpico/common/remote_config_store.h"
#include "openpico/protocol/clock_sync_estimator.h"
#include "openpico/protocol/remote_config_manager.h"
#include "openpico/protocol/usb_fault_telemetry.h"

namespace openpico::protocol {
namespace {

std::vector<std::byte> ToBytes(std::string_view text) {
  std::vector<std::byte> out(text.size());
  if (!text.empty()) {
    std::memcpy(out.data(), text.data(), text.size());
  }
  return out;
}

TEST(ClockSyncEstimatorTest, ExactNtpFormulasAndNegativeOddTruncation) {
  bool valid = false;
  const ClockSyncSample s1 =
      ClockSyncEstimator::ComputeSample(1U, 1000, 5100, 5200, 1500, &valid);
  EXPECT_TRUE(valid);
  EXPECT_EQ(s1.rtt_us, 400);
  EXPECT_EQ(s1.offset_us, 3900);

  // Negative RTT must be rejected (*out_valid = false).
  valid = true;
  const ClockSyncSample neg_rtt =
      ClockSyncEstimator::ComputeSample(2U, 5000, 4999, 5000, 5000, &valid);
  EXPECT_FALSE(valid);
  EXPECT_LT(neg_rtt.rtt_us, 0);

  // Signed division truncates toward zero (-3 / 2 == -1, not -2).
  valid = false;
  const ClockSyncSample neg_odd =
      ClockSyncEstimator::ComputeSample(3U, 5000, 4999, 5001, 5003, &valid);
  EXPECT_TRUE(valid);
  EXPECT_EQ(neg_odd.rtt_us, 1);
  EXPECT_EQ(neg_odd.offset_us, -1);

  // Missing responder timestamps yield rtt_us = 0, offset_us = 0.
  valid = false;
  const ClockSyncSample zero_t =
      ClockSyncEstimator::ComputeSample(4U, 1000, 0, 2000, 1100, &valid);
  EXPECT_TRUE(valid);
  EXPECT_EQ(zero_t.rtt_us, 0);
  EXPECT_EQ(zero_t.offset_us, 0);
}

TEST(ClockSyncEstimatorTest, RingBufferBestSampleAndToRemoteTime) {
  ClockSyncEstimator estimator;
  EXPECT_EQ(estimator.ToRemoteTimeUs(123456), 123456);
  EXPECT_EQ(estimator.NextSequence(), 1U);
  EXPECT_EQ(estimator.NextSequence(), 2U);

  ps_rpc::ClockSyncReq req;
  req.set_sequence(7U);
  req.set_t1_us(10000);
  ps_rpc::ClockSyncResp resp;
  ClockSyncEstimator::BuildClockSyncResponse(req, &resp, 20200, 20300);
  EXPECT_EQ(resp.sequence(), 7U);
  EXPECT_EQ(resp.t1_us(), 10000);
  EXPECT_EQ(resp.t2_us(), 20200);
  EXPECT_EQ(resp.t3_us(), 20300);

  // Rejects RPC error and sequence mismatch.
  EXPECT_FALSE(estimator.RecordResponse(7U, 10000, 10500, -1, resp));
  EXPECT_FALSE(estimator.RecordResponse(8U, 10000, 10500, 0, resp));
  EXPECT_TRUE(estimator.RecordResponse(7U, 10000, 10500, 0, resp));

  // Add a zero-RTT sample and 40 wrapping samples to verify 32-slot ring and best_sample logic.
  ClockSyncSample zero_rtt_sample{};
  zero_rtt_sample.sequence = 8U;
  zero_rtt_sample.rtt_us = 0;
  zero_rtt_sample.offset_us = 9999;
  estimator.AddSample(zero_rtt_sample);
  // best_sample must ignore rtt_us == 0 and keep seq 7 (rtt=400).
  EXPECT_EQ(estimator.GetStats().best_sample.sequence, 7U);

  for (uint32_t seq = 1U; seq <= 40U; ++seq) {
    ClockSyncSample sample{};
    sample.sequence = seq;
    sample.rtt_us = (seq == 19U) ? 120 : (500 + static_cast<int64_t>(seq));
    sample.offset_us = static_cast<int64_t>(seq) * 100;
    estimator.AddSample(sample);
  }

  const ClockSyncStats stats = estimator.GetStats();
  EXPECT_TRUE(stats.has_sample);
  EXPECT_TRUE(stats.has_best_sample);
  EXPECT_EQ(stats.sample_count, 42U);
  EXPECT_EQ(stats.latest_sample.sequence, 40U);
  EXPECT_EQ(stats.best_sample.sequence, 19U);
  EXPECT_EQ(stats.best_sample.rtt_us, 120);

  // ToRemoteTimeUs uses RAW latest_sample_.offset_us (4000), not best_sample_.
  EXPECT_EQ(estimator.ToRemoteTimeUs(50000), 54000);

  // Ring slot (33 % 32 == 1) holds sequence 33 (overwriting sequence 1).
  const auto ring = estimator.RingSnapshot();
  EXPECT_EQ(ring[1].sequence, 33U);
  EXPECT_EQ(ring[8].sequence, 40U);

  estimator.Reset();
  EXPECT_FALSE(estimator.GetStats().has_sample);
  EXPECT_EQ(estimator.NextSequence(), 1U);
}

TEST(RemoteConfigManagerTest, RegionalUrlsValidationAndQueryEncoding) {
  EXPECT_EQ(GetRemoteConfigBaseUrl("CN"), kRemoteConfigBaseUrlCn);
  EXPECT_EQ(GetRemoteConfigBaseUrl("cn"), kRemoteConfigBaseUrlCn);
  EXPECT_EQ(GetRemoteConfigBaseUrl("TTP"), kRemoteConfigBaseUrlTtp);
  EXPECT_EQ(GetRemoteConfigBaseUrl("ttp"), kRemoteConfigBaseUrlTtp);
  EXPECT_EQ(GetRemoteConfigBaseUrl("OVERSEA"), kRemoteConfigBaseUrlGlobal);
  EXPECT_EQ(GetRemoteConfigBaseUrl("UNKNOWN"), kRemoteConfigBaseUrlGlobal);
  EXPECT_EQ(GetRemoteConfigBaseUrl(""), kRemoteConfigBaseUrlGlobal);

  EXPECT_FALSE(IsValidRemoteConfigIdentity(""));
  EXPECT_FALSE(IsValidRemoteConfigIdentity("0"));
  EXPECT_FALSE(IsValidRemoteConfigIdentity("invalid"));
  EXPECT_TRUE(IsValidRemoteConfigIdentity("dev_abc123"));

  EXPECT_EQ(ValidatePublishVersion("2.5.6.7"), "2.5.6.7");
  EXPECT_EQ(ValidatePublishVersion("10.0.123.4"), "10.0.123.4");
  EXPECT_EQ(ValidatePublishVersion("2.5.6"), "0.0.0.0");
  EXPECT_EQ(ValidatePublishVersion("2.5.6.7.8"), "0.0.0.0");
  EXPECT_EQ(ValidatePublishVersion("2..6.7"), "0.0.0.0");
  EXPECT_EQ(ValidatePublishVersion(".2.5.6"), "0.0.0.0");
  EXPECT_EQ(ValidatePublishVersion("v2.5.6.7"), "0.0.0.0");
  EXPECT_EQ(ValidatePublishVersion(""), "0.0.0.0");

  EXPECT_EQ(EncodeQueryValue("abc-1_2.3~Z"), "abc-1_2.3~Z");
  EXPECT_EQ(EncodeQueryValue("a b+c/d&e"), "a%20b%2Bc%2Fd%26e");

  const std::string url =
      BuildRemoteConfigRequestUrl("CN", "hmd 1", "user+2", "2.5.6.7", "pc_9", "mac");
  EXPECT_EQ(url,
            "https://pico-setting-cn.picovr.com/service/settings/v3/?aid=329406"
            "&device_id=hmd%201&user_id=user%2B2&publish_version=2.5.6.7"
            "&platform=mac&pc_device_id=pc_9");
}

TEST(RemoteConfigManagerTest, OfflineFirstAtomicPersistAndOptInFetch) {
  const std::filesystem::path temp_dir =
      std::filesystem::temp_directory_path() / "openpico_discovery_remote_cfg_test";
  std::error_code ec;
  std::filesystem::remove_all(temp_dir, ec);
  const std::filesystem::path cache_file = temp_dir / "remote_config.json";

  common::RemoteConfigStore store;
  RemoteConfigManagerConfig cfg{};
  cfg.cache_file_path = cache_file;
  cfg.region = "OVERSEA";
  cfg.pc_device_id = "pc_linux_01";
  cfg.publish_version = "2.5.6.7";
  cfg.opt_in_network_fetch = false;  // Default offline-first policy.

  RemoteConfigManager manager(cfg, &store);
  std::atomic<int> http_calls{0};
  manager.SetHttpFetcher([&](const common::HttpRequest&) {
    ++http_calls;
    common::HttpResponse resp{};
    resp.status_code = 200;
    return resp;
  });

  // Missing cache succeeds offline; opt-out network fetch performs zero HTTP calls.
  EXPECT_TRUE(manager.Initialize().ok());
  EXPECT_TRUE(manager.FetchRemoteConfig(true, 1000).ok());
  EXPECT_EQ(http_calls.load(), 0);

  // Reject invalid JSON envelope.
  EXPECT_FALSE(manager.ApplyAndPersistJson("{\"data\":{}}").ok());

  // Persist valid envelope atomically and verify callback + store hydration.
  std::filesystem::path notified_path;
  manager.SetUpdatedCallback([&](const std::filesystem::path& p) { notified_path = p; });
  const std::string valid_json = R"({
    "data": {
      "settings": {
        "CodeSwitchFlag": {
          "enable_udp_probe": true
        },
        "abr": {
          "max_bitrate_kbps": 150000
        }
      }
    }
  })";
  EXPECT_TRUE(manager.ApplyAndPersistJson(valid_json).ok());
  EXPECT_EQ(notified_path, cache_file);
  EXPECT_TRUE(std::filesystem::exists(cache_file));
  EXPECT_FALSE(std::filesystem::exists(cache_file.string() + ".tmp"));
  EXPECT_TRUE(store.IsCodeSwitchEnabled("enable_udp_probe", false));
  EXPECT_EQ(store.GetInt("abr|max_bitrate_kbps", 0), 150000);

  // Second instance hydrates a brand-new RemoteConfigStore strictly offline from disk.
  common::RemoteConfigStore store2;
  RemoteConfigManager manager2(cfg, &store2);
  EXPECT_TRUE(manager2.Initialize().ok());
  EXPECT_TRUE(store2.IsCodeSwitchEnabled("enable_udp_probe", false));
  EXPECT_EQ(store2.GetInt("abr|max_bitrate_kbps", 0), 150000);

  // Opt-in fetch tests retry on 503 + bad JSON, cooldown, and non-retryable 404.
  RemoteConfigManagerConfig opt_cfg = cfg;
  opt_cfg.opt_in_network_fetch = true;
  opt_cfg.max_attempts = 3U;
  opt_cfg.cooldown_ms = 5000;
  RemoteConfigManager opt_mgr(opt_cfg, &store2);

  int attempt = 0;
  opt_mgr.SetHttpFetcher([&](const common::HttpRequest& req) {
    ++attempt;
    EXPECT_NE(req.url.find("publish_version=2.5.6.7"), std::string::npos);
    if (attempt == 1) {
      common::HttpResponse resp{};
      resp.status_code = 503;
      return resp;
    }
    if (attempt == 2) {
      common::HttpResponse resp{};
      resp.status_code = 200;
      resp.body = ToBytes("not-json");
      return resp;
    }
    common::HttpResponse resp{};
    resp.status_code = 200;
    resp.body = ToBytes(valid_json);
    return resp;
  });
  EXPECT_TRUE(opt_mgr.FetchRemoteConfig(false, 10000).ok());
  EXPECT_EQ(attempt, 3);

  // Within 5000 ms cooldown, non-forced fetch does not hit fetcher.
  EXPECT_TRUE(opt_mgr.FetchRemoteConfig(false, 14999).ok());
  EXPECT_EQ(attempt, 3);

  // Non-retryable 404 stops after 1 attempt.
  int calls_404 = 0;
  opt_mgr.SetHttpFetcher([&](const common::HttpRequest&) {
    ++calls_404;
    common::HttpResponse resp{};
    resp.status_code = 404;
    return resp;
  });
  EXPECT_FALSE(opt_mgr.FetchRemoteConfig(true, 15000).ok());
  EXPECT_EQ(calls_404, 1);

  std::filesystem::remove_all(temp_dir, ec);
}

TEST(UsbFaultTelemetryTest, EnumsClassificationAndExact25KeySchema) {
  EXPECT_EQ(ToString(UsbFaultLayer::kSystem), "system");
  EXPECT_EQ(ToString(UsbFaultLayer::kTransport), "transport");
  EXPECT_EQ(ToString(UsbFaultLayer::kRpc), "rpc");
  EXPECT_EQ(ToString(UsbFaultLayer::kSession), "session");
  EXPECT_EQ(ToString(UsbFaultLayer::kMedia), "media");
  EXPECT_EQ(ToString(UsbFaultLayer::kApplication), "application");
  EXPECT_EQ(ToString(static_cast<UsbFaultLayer>(99U)), "unknown");

  EXPECT_EQ(ToString(UsbFaultPhase::kDiscovery), "discovery");
  EXPECT_EQ(ToString(UsbFaultPhase::kHandshake), "handshake");
  EXPECT_EQ(ToString(UsbFaultPhase::kStreaming), "streaming");
  EXPECT_EQ(ToString(UsbFaultPhase::kTeardown), "teardown");
  EXPECT_EQ(ToString(static_cast<UsbFaultPhase>(99U)), "discovery");

  EXPECT_EQ(ClassifyUsbTransportFaultCode(kUsbSessionOfflineSubcode), "usb_session_offline");
  EXPECT_EQ(ClassifyUsbTransportFaultCode(0x461), "usb_transport_error");

  std::vector<std::string> emitted;
  UsbFaultTelemetry telemetry("pc", [&](const std::string& json) { emitted.push_back(json); });
  EXPECT_EQ(telemetry.TraceId().size(), kUsbFaultIdLength);
  EXPECT_EQ(telemetry.ReportSide(), "pc");

  telemetry.RecordLayerSuccess(UsbFaultLayer::kTransport, 1000);
  telemetry.RecordLayerSuccess(UsbFaultLayer::kRpc, 1200);

  UsbFaultDescriptor fault{};
  fault.root_layer = UsbFaultLayer::kTransport;
  fault.phase = UsbFaultPhase::kStreaming;
  fault.correlation_scope = "cross_side";
  fault.fault_code = std::string(ClassifyUsbTransportFaultCode(kUsbSessionOfflineSubcode));
  fault.normalized_code = "0x1000046c";
  fault.native_domain = "libusb";
  fault.native_code = kUsbSessionOfflineSubcode;
  fault.operation = "bulk_transfer";
  fault.stop_origin = "peer_disconnect";
  fault.stream_content = "vr";
  fault.elapsed_ms = 2500;
  fault.no_data_ms = 800;

  ASSERT_TRUE(telemetry.ReportFault(fault, 1500));
  ASSERT_EQ(emitted.size(), 1U);

  const nlohmann::json parsed = nlohmann::json::parse(emitted[0], nullptr, false);
  ASSERT_FALSE(parsed.is_discarded());
  ASSERT_TRUE(parsed.is_object());
  EXPECT_EQ(parsed.size(), 25U);

  const std::set<std::string> expected_keys = {
      "schema_version",
      "action",
      "report_side",
      "trace_id",
      "fault_id",
      "correlation_scope",
      "root_layer",
      "phase",
      "fault_code",
      "normalized_code",
      "native_domain",
      "native_code",
      "operation",
      "stop_origin",
      "stream_content",
      "kernel_evidence",
      "gadget_evidence",
      "driver_evidence",
      "outcome",
      "elapsed_ms",
      "no_data_ms",
      "transport_last_success_age_ms",
      "rpc_last_success_age_ms",
      "session_last_success_age_ms",
      "media_last_success_age_ms",
  };
  for (const std::string& key : expected_keys) {
    EXPECT_TRUE(parsed.contains(key)) << "Missing JSON key: " << key;
  }

  EXPECT_EQ(parsed["schema_version"], 1);
  EXPECT_EQ(parsed["action"], "fault_detected");
  EXPECT_EQ(parsed["report_side"], "pc");
  EXPECT_EQ(parsed["trace_id"].get<std::string>(), telemetry.TraceId());
  EXPECT_EQ(parsed["fault_id"].get<std::string>().size(), 24U);
  EXPECT_EQ(parsed["root_layer"], "transport");
  EXPECT_EQ(parsed["phase"], "streaming");
  EXPECT_EQ(parsed["fault_code"], "usb_session_offline");
  EXPECT_EQ(parsed["transport_last_success_age_ms"], 500);
  EXPECT_EQ(parsed["rpc_last_success_age_ms"], 300);
  EXPECT_EQ(parsed["session_last_success_age_ms"], -1);
  EXPECT_EQ(parsed["media_last_success_age_ms"], -1);
}

TEST(UsbFaultTelemetryTest, DedupeWindowAndStreamOutcomeReset) {
  std::vector<std::string> emitted;
  UsbFaultTelemetry telemetry("hmd", [&](const std::string& json) { emitted.push_back(json); });

  UsbFaultDescriptor fault{};
  fault.fault_code = "usb_transport_error";

  EXPECT_TRUE(telemetry.ReportFault(fault, 1000));
  EXPECT_TRUE(telemetry.HasActiveFault());
  // Suppressed while elapsed <= 10000 ms (< 10001 ms).
  EXPECT_FALSE(telemetry.ReportFault(fault, 11000));
  // Allowed at elapsed == 10001 ms.
  EXPECT_TRUE(telemetry.ReportFault(fault, 11001));
  ASSERT_EQ(emitted.size(), 2U);

  const nlohmann::json second_fault = nlohmann::json::parse(emitted[1], nullptr, false);
  const std::string active_fault_id = second_fault["fault_id"].get<std::string>();

  // Stream outcome shares active fault_id and clears active dedupe state.
  EXPECT_TRUE(telemetry.ReportStreamOutcome("recovered", 3200, 150, 12000, "grace_recovery", "vr"));
  EXPECT_FALSE(telemetry.HasActiveFault());
  ASSERT_EQ(emitted.size(), 3U);

  const nlohmann::json outcome = nlohmann::json::parse(emitted[2], nullptr, false);
  EXPECT_EQ(outcome.size(), 25U);
  EXPECT_EQ(outcome["action"], "stream_outcome");
  EXPECT_EQ(outcome["fault_id"].get<std::string>(), active_fault_id);
  EXPECT_EQ(outcome["outcome"], "recovered");

  // Immediate follow-up fault is NOT suppressed once outcome cleared active fault.
  EXPECT_TRUE(telemetry.ReportFault(fault, 12001));
  EXPECT_EQ(emitted.size(), 4U);
}

}  // namespace
}  // namespace openpico::protocol
