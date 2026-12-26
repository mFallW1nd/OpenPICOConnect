#include <array>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>

#include <gtest/gtest.h>

#include "openpico/common/debug_manager.h"
#include "openpico/common/remote_config.h"

namespace openpico::common::tests {
namespace {

TEST(RemoteConfigStoreTest, RejectsInvalidEnvelopes) {
  RemoteConfigStore store;
  EXPECT_FALSE(store.UpdateFromJsonString("not-json"));
  EXPECT_FALSE(store.UpdateFromJsonString("{}"));
  EXPECT_FALSE(store.UpdateFromJsonString(R"({"data": []})"));
  EXPECT_FALSE(store.UpdateFromJsonString(R"({"data": {"settings": 42}})"));
}

TEST(RemoteConfigStoreTest, FlatteningAndCodeSwitchExtraction) {
  RemoteConfigStore store;
  constexpr std::string_view kSampleJson = R"({
    "code": 0,
    "data": {
      "settings": {
        "abr": {
          "enabled": true,
          "max_bitrate_kbps": 150000,
          "target_ratio": 0.85,
          "mode": "adaptive",
          "tiers": [100, 200]
        },
        "CodeSwitchFlag": {
          "enable_hevc_10bit": true,
          "enable_legacy_aoa": false,
          "non_bool_ignored": 123
        }
      }
    }
  })";

  ASSERT_TRUE(store.UpdateFromJsonString(kSampleJson));

  EXPECT_TRUE(store.GetBool("abr|enabled", false));
  EXPECT_EQ(store.GetInt("abr|max_bitrate_kbps", 0), 150000);
  EXPECT_DOUBLE_EQ(store.GetDouble("abr|target_ratio", 0.0), 0.85);
  EXPECT_EQ(store.GetString("abr|mode", ""), "adaptive");
  EXPECT_EQ(store.GetJsonValue("abr|tiers"), "[100,200]");

  constexpr std::array<std::string_view, 2> kParts{"abr", "mode"};
  EXPECT_EQ(store.GetJsonValue(kParts), "\"adaptive\"");

  // CodeSwitchFlag entries exist in BOTH dedicated boolean map AND flattened path map.
  EXPECT_TRUE(store.IsCodeSwitchEnabled("enable_hevc_10bit", false));
  EXPECT_FALSE(store.IsCodeSwitchEnabled("enable_legacy_aoa", true));
  EXPECT_TRUE(store.IsCodeSwitchEnabled("missing_switch", true));
  EXPECT_FALSE(store.IsCodeSwitchEnabled("non_bool_ignored", false));
  EXPECT_TRUE(store.GetBool("CodeSwitchFlag|enable_hevc_10bit", false));
  EXPECT_FALSE(store.GetBool("CodeSwitchFlag|enable_legacy_aoa", true));

  // Missing keys fall back to defaults cleanly.
  EXPECT_EQ(store.GetInt("missing|key", -7), -7);
  EXPECT_EQ(store.GetString("abr|max_bitrate_kbps", "fallback"), "fallback");
}

TEST(RemoteConfigStoreTest, UpdateFromFile) {
  const auto tmp_path =
      std::filesystem::temp_directory_path() / "openpico_remote_config_store_test.json";
  {
    std::ofstream ofs(tmp_path);
    ofs << R"({"data":{"settings":{"video":{"fps":90}}}})";
  }

  RemoteConfigStore store;
  ASSERT_TRUE(store.UpdateFromFile(tmp_path));
  EXPECT_EQ(store.GetInt("video|fps", 0), 90);

  std::error_code ec;
  std::filesystem::remove(tmp_path, ec);
}

TEST(RemoteConfigStoreTest, ThreadSafeSnapshotAndClear) {
  RemoteConfigStore store;
  ASSERT_TRUE(store.UpdateFromJsonString(
      R"({"data":{"settings":{"CodeSwitchFlag":{"fast_path":true},"net":{"mtu":1400}}}})"));
  const auto snap = store.GetSnapshot();
  EXPECT_EQ(snap.code_switches.at("fast_path"), true);
  EXPECT_EQ(snap.flattened_values.at("net|mtu"), "1400");

  store.Clear();
  EXPECT_FALSE(store.IsCodeSwitchEnabled("fast_path", false));
  EXPECT_EQ(store.GetInt("net|mtu", -1), -1);
}

TEST(RemoteConfigStoreTest, DeeplyNestedJsonRespectsDepthLimitWithoutStackOverflow) {
  constexpr int kNestDepth = 200;
  std::string json_str = R"({"data":{"settings":{"sibling":{"ok":true},"deep_obj":)";
  for (int i = 0; i < kNestDepth; ++i) {
    json_str += R"({"k":)";
  }
  json_str += "42";
  for (int i = 0; i < kNestDepth; ++i) {
    json_str += "}";
  }
  json_str += R"(,"deep_arr":)";
  for (int i = 0; i < kNestDepth; ++i) {
    json_str += "[";
  }
  json_str += "7";
  for (int i = 0; i < kNestDepth; ++i) {
    json_str += "]";
  }
  json_str += "}}}";

  RemoteConfigStore store;
  ASSERT_TRUE(store.UpdateFromJsonString(json_str));

  // Valid shallow sibling values still load cleanly; 200-level deep leaves are safely skipped.
  EXPECT_TRUE(store.GetBool("sibling|ok", false));
  EXPECT_TRUE(store.GetJsonValue("deep_arr").empty());

  std::string deep_path = "deep_obj";
  for (int i = 0; i < kNestDepth; ++i) {
    deep_path += "|k";
  }
  EXPECT_EQ(store.GetInt(deep_path, -99), -99);
}

TEST(RemoteConfigStoreTest, HandlesNonUtf8InputSafelyWithoutThrowing) {
  std::string malformed = R"({"data":{"settings":{"label":")";
  malformed.push_back(static_cast<char>(0xFF));
  malformed.push_back(static_cast<char>(0xFE));
  malformed += R"("}}})";

  RemoteConfigStore store;
  // Must never throw regardless of whether parser discards or accepts invalid UTF-8 bytes.
  EXPECT_NO_THROW((void)store.UpdateFromJsonString(malformed));
}

TEST(StreamingDebugManagerTest, MasterGateBitAndAllBitmaskFlags) {
  StreamingDebugManager mgr;

  // Without master enable bit 0x02, all flags MUST remain disabled!
  mgr.ApplyConfigFlags(0x07FCu);
  const auto disabled = mgr.GetOptions();
  EXPECT_FALSE(disabled.video_save);
  EXPECT_FALSE(disabled.scene_panel_allowed);
  EXPECT_FALSE(disabled.monitor);
  EXPECT_FALSE(disabled.vr_self_mode);
  EXPECT_FALSE(disabled.trace_body);
  EXPECT_FALSE(disabled.trace_face);
  EXPECT_FALSE(disabled.trace_controller);
  EXPECT_FALSE(disabled.trace_per_frame_performance);
  EXPECT_FALSE(disabled.trace_hand);

  // Enable individual flags paired with master bit 0x02 (matching WP-1 §4.4).
  mgr.ApplyConfigFlags(0x0006u);  // video_save
  EXPECT_TRUE(mgr.GetOptions().video_save);
  EXPECT_FALSE(mgr.GetOptions().monitor);

  mgr.ApplyConfigFlags(0x000Au);  // scene_panel_allowed
  EXPECT_TRUE(mgr.GetOptions().scene_panel_allowed);
  EXPECT_FALSE(mgr.GetOptions().scene_panel_enabled);
  mgr.SetScenePanelEnabled(true);
  EXPECT_TRUE(mgr.GetOptions().scene_panel_enabled);

  // Re-applying flags resets scene_panel_enabled to false.
  mgr.ApplyConfigFlags(0x07FEu);
  const auto all_on = mgr.GetOptions();
  EXPECT_TRUE(all_on.video_save);
  EXPECT_TRUE(all_on.scene_panel_allowed);
  EXPECT_FALSE(all_on.scene_panel_enabled);
  EXPECT_TRUE(all_on.monitor);
  EXPECT_TRUE(all_on.vr_self_mode);
  EXPECT_TRUE(all_on.trace_body);
  EXPECT_TRUE(all_on.trace_face);
  EXPECT_TRUE(all_on.trace_controller);
  EXPECT_TRUE(all_on.trace_per_frame_performance);
  EXPECT_TRUE(all_on.trace_hand);
}

TEST(StreamingDebugManagerTest, RemoteTraceOptionsGenerationBump) {
  StreamingDebugManager mgr;
  EXPECT_EQ(mgr.GetOptions().trace_config_generation, 0u);

  // No-op update (all false -> all false) must NOT bump generation.
  EXPECT_FALSE(mgr.ApplyRemoteTraceOptions(false, false, false, false, false));
  EXPECT_EQ(mgr.GetOptions().trace_config_generation, 0u);

  // Enabling body & hand bumps generation to 1.
  EXPECT_TRUE(mgr.ApplyRemoteTraceOptions(true, false, false, true, false));
  const auto after1 = mgr.GetOptions();
  EXPECT_TRUE(after1.trace_body);
  EXPECT_TRUE(after1.trace_hand);
  EXPECT_EQ(after1.trace_config_generation, 1u);

  // Identical repeat call does NOT bump generation.
  EXPECT_FALSE(mgr.ApplyRemoteTraceOptions(true, false, false, true, false));
  EXPECT_EQ(mgr.GetOptions().trace_config_generation, 1u);

  // Turning on per_frame_perf bumps generation to 2.
  EXPECT_TRUE(mgr.ApplyRemoteTraceOptions(true, false, false, true, true));
  EXPECT_EQ(mgr.GetOptions().trace_config_generation, 2u);
}

}  // namespace
}  // namespace openpico::common::tests
