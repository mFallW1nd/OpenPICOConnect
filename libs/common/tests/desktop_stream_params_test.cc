#include <gtest/gtest.h>
#include <unistd.h>

#include <cmath>
#include <limits>
#include <string>

#include "openpico/common/desktop_stream_params.h"

namespace openpico::common {
namespace {

TEST(DesktopStreamParamsTest, NormalizeDesktopFpsHandlesHzMillihertzAndClamps) {
  // Default on non-positive inputs.
  EXPECT_EQ(NormalizeDesktopFps(0), 60U);
  EXPECT_EQ(NormalizeDesktopFps(-1), 60U);
  EXPECT_EQ(NormalizeDesktopFps(std::numeric_limits<int32_t>::min()), 60U);

  // Direct Hz values.
  EXPECT_EQ(NormalizeDesktopFps(15), 15U);
  EXPECT_EQ(NormalizeDesktopFps(60), 60U);
  EXPECT_EQ(NormalizeDesktopFps(90), 90U);
  EXPECT_EQ(NormalizeDesktopFps(120), 120U);
  EXPECT_EQ(NormalizeDesktopFps(240), 240U);

  // Lower / upper Hz clamps.
  EXPECT_EQ(NormalizeDesktopFps(1), 15U);
  EXPECT_EQ(NormalizeDesktopFps(14), 15U);
  EXPECT_EQ(NormalizeDesktopFps(241), 240U);
  EXPECT_EQ(NormalizeDesktopFps(1000), 240U);

  // Millihertz (> 1000) conversion with nearest-Hz rounding and clamping.
  EXPECT_EQ(NormalizeDesktopFps(59940), 60U);
  EXPECT_EQ(NormalizeDesktopFps(60000), 60U);
  EXPECT_EQ(NormalizeDesktopFps(90000), 90U);
  EXPECT_EQ(NormalizeDesktopFps(90005), 90U);
  EXPECT_EQ(NormalizeDesktopFps(119880), 120U);
  EXPECT_EQ(NormalizeDesktopFps(23976), 24U);
  EXPECT_EQ(NormalizeDesktopFps(144000), 144U);
  EXPECT_EQ(NormalizeDesktopFps(1001), 15U);
  EXPECT_EQ(NormalizeDesktopFps(300000), 240U);
}

TEST(DesktopStreamParamsTest, NormalizeDisplayRefreshHzMatchesFpsContract) {
  EXPECT_EQ(NormalizeDisplayRefreshHz(0U), 60U);
  EXPECT_EQ(NormalizeDisplayRefreshHz(5U), 15U);
  EXPECT_EQ(NormalizeDisplayRefreshHz(60U), 60U);
  EXPECT_EQ(NormalizeDisplayRefreshHz(90U), 90U);
  EXPECT_EQ(NormalizeDisplayRefreshHz(59940U), 60U);
  EXPECT_EQ(NormalizeDisplayRefreshHz(90000U), 90U);
  EXPECT_EQ(NormalizeDisplayRefreshHz(500U), 240U);
}

TEST(DesktopStreamParamsTest, ClampDesktopResolutionLandscapePortraitAndPhysicalCaps) {
  // Zero request falls back to default 1920x1080 or physical monitor size.
  EXPECT_EQ(ClampDesktopResolution(0U, 0U), (DesktopResolution{1920U, 1080U}));
  EXPECT_EQ(ClampDesktopResolution(0U, 1080U), (DesktopResolution{1920U, 1080U}));
  EXPECT_EQ(ClampDesktopResolution(0U, 0U, 2560U, 1440U), (DesktopResolution{2560U, 1440U}));
  EXPECT_EQ(ClampDesktopResolution(0U, 0U, 5120U, 2880U), (DesktopResolution{3840U, 2160U}));

  // Real PICO 4 Ultra 5400x3037 landscape request clamps cleanly to 3840x2160.
  const auto [lw, lh] = ClampDesktopResolution(5400U, 3037U);
  EXPECT_EQ(lw, 3840U);
  EXPECT_EQ(lh, 2160U);
  EXPECT_EQ(ClampDesktopResolution(5400U, 3037U, 3840U, 2160U), (DesktopResolution{3840U, 2160U}));

  // Portrait orientation cap is 2160x3840 preserving aspect ratio.
  const auto [pw, ph] = ClampDesktopResolution(3037U, 5400U);
  EXPECT_EQ(pw, 2160U);
  EXPECT_EQ(ph, 3840U);

  // Ultrawide aspect ratio preserved under 3840x2160 ceiling.
  EXPECT_EQ(ClampDesktopResolution(5120U, 1440U), (DesktopResolution{3840U, 1080U}));

  // Never upscales past non-zero physical monitor dimensions.
  EXPECT_EQ(ClampDesktopResolution(3840U, 2160U, 1920U, 1080U), (DesktopResolution{1920U, 1080U}));
  EXPECT_EQ(ClampDesktopResolution(1280U, 720U, 3840U, 2160U), (DesktopResolution{1280U, 720U}));

  // Portrait request on landscape physical monitor preserves aspect within physical height.
  const auto portrait_on_landscape = ClampDesktopResolution(1080U, 1920U, 1920U, 1080U);
  EXPECT_EQ(portrait_on_landscape.width % 2U, 0U);
  EXPECT_EQ(portrait_on_landscape.height % 2U, 0U);
  EXPECT_EQ(portrait_on_landscape.width, 608U);
  EXPECT_EQ(portrait_on_landscape.height, 1080U);

  // Odd dimensions are rounded to even, and tiny requests clamp to >= 64 (unless phys < 64).
  const auto odd = ClampDesktopResolution(1921U, 1081U, 1921U, 1081U);
  EXPECT_EQ(odd.width, 1920U);
  EXPECT_EQ(odd.height, 1080U);

  EXPECT_EQ(ClampDesktopResolution(30U, 20U), (DesktopResolution{64U, 64U}));
  EXPECT_EQ(ClampDesktopResolution(128U, 128U, 32U, 32U), (DesktopResolution{32U, 32U}));
}

TEST(DesktopStreamParamsTest, AlignDimension64AndOverflowSafety) {
  static_assert(AlignDimension64(0U) == 0U);
  static_assert(AlignDimension64(1U) == 64U);
  static_assert(AlignDimension64(63U) == 64U);
  static_assert(AlignDimension64(64U) == 64U);
  static_assert(AlignDimension64(65U) == 128U);
  static_assert(AlignDimension64(720U) == 768U);
  static_assert(AlignDimension64(1080U) == 1088U);
  static_assert(AlignDimension64(1440U) == 1472U);
  static_assert(AlignDimension64(2160U) == 2176U);
  static_assert(AlignDimension64(3840U) == 3840U);

  EXPECT_EQ(AlignDimension64(1080U), 1088U);
  EXPECT_EQ(AlignDimension64(2160U), 2176U);
  EXPECT_EQ(AlignDimension64(std::numeric_limits<uint32_t>::max()), 0xFFFFFFC0U);
}

TEST(DesktopStreamParamsTest, AudioMicVolumePercentToGainValidatesBounds) {
  ASSERT_TRUE(AudioMicVolumePercentToGain(0.0f).has_value());
  EXPECT_FLOAT_EQ(*AudioMicVolumePercentToGain(0.0f), 0.0f);
  ASSERT_TRUE(AudioMicVolumePercentToGain(50.0f).has_value());
  EXPECT_FLOAT_EQ(*AudioMicVolumePercentToGain(50.0f), 0.5f);
  ASSERT_TRUE(AudioMicVolumePercentToGain(80.0f).has_value());
  EXPECT_FLOAT_EQ(*AudioMicVolumePercentToGain(80.0f), 0.8f);
  ASSERT_TRUE(AudioMicVolumePercentToGain(100.0f).has_value());
  EXPECT_FLOAT_EQ(*AudioMicVolumePercentToGain(100.0f), 1.0f);

  EXPECT_FALSE(AudioMicVolumePercentToGain(-0.01f).has_value());
  EXPECT_FALSE(AudioMicVolumePercentToGain(-100.0f).has_value());
  EXPECT_FALSE(AudioMicVolumePercentToGain(100.01f).has_value());
  EXPECT_FALSE(AudioMicVolumePercentToGain(std::numeric_limits<float>::quiet_NaN()).has_value());
  EXPECT_FALSE(AudioMicVolumePercentToGain(std::numeric_limits<float>::infinity()).has_value());
  EXPECT_FALSE(AudioMicVolumePercentToGain(-std::numeric_limits<float>::infinity()).has_value());

  ASSERT_TRUE(AudioMicGainToVolumePercent(0.75f).has_value());
  EXPECT_FLOAT_EQ(*AudioMicGainToVolumePercent(0.75f), 75.0f);
  EXPECT_FALSE(AudioMicGainToVolumePercent(-0.1f).has_value());
  EXPECT_FALSE(AudioMicGainToVolumePercent(1.1f).has_value());
  EXPECT_FALSE(AudioMicGainToVolumePercent(std::numeric_limits<float>::quiet_NaN()).has_value());
}

TEST(DesktopStreamParamsTest, ResolveAndDefaultRuntimeDir) {
  EXPECT_EQ(ResolveRuntimeDir("/run/user/1000", 1000U), "/run/user/1000/openpicoconnect");
  EXPECT_EQ(ResolveRuntimeDir("/run/user/1000///", 1000U), "/run/user/1000/openpicoconnect");
  EXPECT_EQ(ResolveRuntimeDir("", 1000U), "/tmp/openpicoconnect_1000");
  EXPECT_EQ(ResolveRuntimeDir("relative/dir", 1042U), "/tmp/openpicoconnect_1042");
  EXPECT_EQ(ResolveRuntimeDir("/", 1042U), "/tmp/openpicoconnect_1042");

  const std::string def_dir = DefaultRuntimeDir();
  EXPECT_FALSE(def_dir.empty());
  const std::string fallback = "/tmp/openpicoconnect_" + std::to_string(::geteuid());
  EXPECT_TRUE(def_dir.ends_with("/openpicoconnect") || def_dir == fallback);
}

}  // namespace
}  // namespace openpico::common
