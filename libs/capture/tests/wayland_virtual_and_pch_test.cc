#include <array>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "openpico/capture/capture_backend.h"
#include "openpico/capture/input_capture_portal.h"
#include "openpico/capture/service_bridge.h"
#include "openpico/capture/virtual_display_manager.h"
#include "openpico/common/enums.h"

namespace openpico::capture {
namespace {

uint32_t PackAbgr210Le(uint32_t r10, uint32_t g10, uint32_t b10, uint32_t a2) noexcept {
  return (r10 & 0x3FFu) | ((g10 & 0x3FFu) << 10u) | ((b10 & 0x3FFu) << 20u) |
         ((a2 & 0x3u) << 30u);
}

uint32_t PackArgb210Le(uint32_t r10, uint32_t g10, uint32_t b10, uint32_t a2) noexcept {
  return (b10 & 0x3FFu) | ((g10 & 0x3FFu) << 10u) | ((r10 & 0x3FFu) << 20u) |
         ((a2 & 0x3u) << 30u);
}

void WriteU32Le(uint8_t* dst, uint32_t word) noexcept {
  std::memcpy(dst, &word, sizeof(word));
}

// =============================================================================
// 1. Multi-Compositor Wayland Virtual Display Backend Tests
// =============================================================================

TEST(WaylandVirtualDisplayTest, CompositorSelectionPriorityAndNames) {
  VirtualDisplayEnvironment env{};
  env.has_wayland = true;
  env.has_hyprland_sig = true;
  env.has_hyprctl = true;
  env.has_swaysock = true;
  env.has_swaymsg = true;
  env.portal_available_source_types = 7u;
  EXPECT_EQ(SelectVirtualDisplayBackendKind(env), VirtualDisplayBackendKind::kHyprlandHeadless);
  EXPECT_EQ(VirtualDisplayBackendName(VirtualDisplayBackendKind::kHyprlandHeadless),
            "hyprland-headless");

  // Without hyprctl binary, fall through cleanly to Sway.
  env.has_hyprctl = false;
  EXPECT_EQ(SelectVirtualDisplayBackendKind(env), VirtualDisplayBackendKind::kSwayHeadless);
  EXPECT_EQ(VirtualDisplayBackendName(VirtualDisplayBackendKind::kSwayHeadless), "sway-headless");

  // Without Hyprland/Sway, GNOME 47+ / KDE Plasma 6 ScreenCast Virtual (bit 4) wins.
  env.has_swaysock = false;
  env.has_swaymsg = false;
  EXPECT_EQ(SelectVirtualDisplayBackendKind(env),
            VirtualDisplayBackendKind::kWaylandVirtualPortal);
  EXPECT_EQ(VirtualDisplayBackendName(VirtualDisplayBackendKind::kWaylandVirtualPortal),
            "wayland-virtual-portal");

  // Wayland portal without Virtual bit (only Monitor=1 | Window=2) -> headless fallback.
  env.portal_available_source_types = 3u;
  EXPECT_EQ(SelectVirtualDisplayBackendKind(env), VirtualDisplayBackendKind::kHeadless);

  // Pure X11 session selects x11-xrandr when X11 support is compiled in.
  VirtualDisplayEnvironment x11_env{};
  x11_env.has_wayland = false;
  x11_env.has_x11 = true;
  x11_env.has_x11_support = true;
  EXPECT_EQ(SelectVirtualDisplayBackendKind(x11_env), VirtualDisplayBackendKind::kX11XRandr);
  EXPECT_EQ(VirtualDisplayBackendName(VirtualDisplayBackendKind::kX11XRandr), "x11-xrandr");

  x11_env.has_x11_support = false;
  EXPECT_EQ(SelectVirtualDisplayBackendKind(x11_env), VirtualDisplayBackendKind::kHeadless);
}

TEST(WaylandVirtualDisplayTest, HyprlandCommandBuildersLifecycleRollbackAndDestructorCleanup) {
  EXPECT_EQ(MakeHyprlandVirtualOutputName(0u), "PICO-VIRTUAL-0");
  EXPECT_EQ(
      BuildHyprctlCreateOutputArgs("PICO-VIRTUAL-1"),
      (std::vector<std::string>{"hyprctl", "output", "create", "headless", "PICO-VIRTUAL-1"}));
  EXPECT_EQ(BuildHyprctlMonitorRuleArgs("PICO-VIRTUAL-0", 2560u, 1440u, 120u, 2.0),
            (std::vector<std::string>{"hyprctl", "keyword", "monitor",
                                      "PICO-VIRTUAL-0,2560x1440@120,auto,2"}));
  EXPECT_EQ(BuildHyprctlMonitorRuleArgs("PICO-VIRTUAL-0", 3840u, 2160u, 90u, 1.5,
                                        std::pair<int32_t, int32_t>{1920, 0}),
            (std::vector<std::string>{"hyprctl", "keyword", "monitor",
                                      "PICO-VIRTUAL-0,3840x2160@90,1920x0,1.5"}));
  EXPECT_EQ(BuildHyprctlRemoveOutputArgs("PICO-VIRTUAL-0"),
            (std::vector<std::string>{"hyprctl", "output", "remove", "PICO-VIRTUAL-0"}));

  std::vector<std::vector<std::string>> recorded;
  bool fail_monitor_keyword = false;
  auto runner = [&](const std::vector<std::string>& argv, int /*timeout_ms*/,
                    std::string* out) -> bool {
    recorded.push_back(argv);
    if (out != nullptr) out->clear();
    if (fail_monitor_keyword && argv.size() >= 3u && argv[1] == "keyword" && argv[2] == "monitor") {
      return false;
    }
    return true;
  };

  {
    auto backend =
        CreateWaylandVirtualDisplayBackend(VirtualDisplayBackendKind::kHyprlandHeadless, runner);
    ASSERT_NE(backend, nullptr);
    EXPECT_EQ(backend->Name(), "hyprland-headless");
    EXPECT_TRUE(backend->ApplyPrivacy(1u, PrivacyState::kOff));
    EXPECT_FALSE(backend->ApplyPrivacy(1u, PrivacyState::kBlank));

    uint32_t raw0 = 0u;
    ASSERT_TRUE(backend->CreateVirtualDisplay(0u, "PICO Streaming Display 0", 120u, &raw0));
    const uint64_t id0 = MakeCaptureObjectId(raw0, DisplayType::kVirtual);
    ASSERT_EQ(recorded.size(), 2u);
    EXPECT_EQ(recorded[0], BuildHyprctlCreateOutputArgs("PICO-VIRTUAL-0"));
    EXPECT_EQ(recorded[1], BuildHyprctlMonitorRuleArgs("PICO-VIRTUAL-0", 2560u, 1440u, 120u, 2.0));

    // Duplicate slot rejected cleanly.
    uint32_t dup = 0u;
    EXPECT_FALSE(backend->CreateVirtualDisplay(0u, "PICO Streaming Display 0", 120u, &dup));

    // ApplyResolution (1920x1080 @ 2x -> 3840x2160 backing) & ApplyOrigins.
    ASSERT_TRUE(backend->ApplyResolution(id0, 1920.0, 1080.0, 2.0));
    EXPECT_EQ(recorded.back(),
              BuildHyprctlMonitorRuleArgs("PICO-VIRTUAL-0", 3840u, 2160u, 120u, 2.0));
    ASSERT_TRUE(backend->ApplyOrigins({DisplayOrigin{id0, 1920.0, 0.0, 1920.0, 1080.0}}));
    EXPECT_EQ(recorded.back(),
              BuildHyprctlMonitorRuleArgs("PICO-VIRTUAL-0", 3840u, 2160u, 120u, 2.0,
                                          std::pair<int32_t, int32_t>{1920, 0}));

    // Rollback on monitor-rule failure removes the newly created headless output immediately.
    fail_monitor_keyword = true;
    uint32_t raw1 = 0u;
    EXPECT_FALSE(backend->CreateVirtualDisplay(1u, "PICO Streaming Display 1", 90u, &raw1));
    EXPECT_EQ(recorded.back(), BuildHyprctlRemoveOutputArgs("PICO-VIRTUAL-1"));
    fail_monitor_keyword = false;

    // Create slot 1 successfully; leave BOTH slot 0 and slot 1 active to test destructor cleanup!
    ASSERT_TRUE(backend->CreateVirtualDisplay(1u, "PICO Streaming Display 1", 90u, &raw1));
    recorded.clear();
  }

  // Destructor MUST clean up every active virtual output!
  ASSERT_EQ(recorded.size(), 2u);
  bool saw_remove_0 = false;
  bool saw_remove_1 = false;
  for (const auto& cmd : recorded) {
    if (cmd == BuildHyprctlRemoveOutputArgs("PICO-VIRTUAL-0")) saw_remove_0 = true;
    if (cmd == BuildHyprctlRemoveOutputArgs("PICO-VIRTUAL-1")) saw_remove_1 = true;
  }
  EXPECT_TRUE(saw_remove_0);
  EXPECT_TRUE(saw_remove_1);
}

TEST(WaylandVirtualDisplayTest, SwayOutputDiffParserLifecycleRollbackAndDestructorCleanup) {
  const std::string before_json = R"([
    {"name": "DP-1", "active": true},
    {"name": "HEADLESS-1", "active": true}
  ])";
  const std::string after_json = R"([
    {"name": "DP-1", "active": true},
    {"name": "HEADLESS-1", "active": true},
    {"name": "HEADLESS-2", "active": true}
  ])";
  const auto before_names = ExtractSwayHeadlessOutputNames(before_json);
  const auto after_names = ExtractSwayHeadlessOutputNames(after_json);
  ASSERT_EQ(before_names, (std::vector<std::string>{"HEADLESS-1"}));
  ASSERT_EQ(after_names, (std::vector<std::string>{"HEADLESS-1", "HEADLESS-2"}));
  EXPECT_EQ(FindNewlyCreatedSwayHeadlessOutput(before_names, after_names), "HEADLESS-2");
  EXPECT_EQ(FindNewlyCreatedSwayHeadlessOutput(after_names, after_names), std::nullopt);
  EXPECT_TRUE(ExtractSwayHeadlessOutputNames("{bad-json").empty());

  EXPECT_EQ(BuildSwayCreateOutputArgs(), (std::vector<std::string>{"swaymsg", "create_output"}));
  EXPECT_EQ(BuildSwayResolutionArgs("HEADLESS-2", 2560u, 1440u, 90u),
            (std::vector<std::string>{"swaymsg", "output", "HEADLESS-2", "resolution",
                                      "2560x1440@90Hz"}));
  EXPECT_EQ(BuildSwayScaleArgs("HEADLESS-2", 2.0),
            (std::vector<std::string>{"swaymsg", "output", "HEADLESS-2", "scale", "2"}));
  EXPECT_EQ(BuildSwayPositionArgs("HEADLESS-2", 1920, 0),
            (std::vector<std::string>{"swaymsg", "output", "HEADLESS-2", "position", "1920", "0"}));
  EXPECT_EQ(BuildSwayUnplugArgs("HEADLESS-2"),
            (std::vector<std::string>{"swaymsg", "output", "HEADLESS-2", "unplug"}));

  int next_headless_num = 1;
  std::vector<std::string> live_outputs;
  std::vector<std::vector<std::string>> recorded;
  bool fail_resolution = false;

  auto runner = [&](const std::vector<std::string>& argv, int /*timeout_ms*/,
                    std::string* out) -> bool {
    recorded.push_back(argv);
    if (argv == BuildSwayGetOutputsArgs()) {
      std::string j = R"([{"name":"DP-1"})";
      for (const auto& name : live_outputs) {
        j += R"(,{"name":")" + name + R"("})";
      }
      j += "]";
      if (out != nullptr) *out = std::move(j);
      return true;
    }
    if (argv == BuildSwayCreateOutputArgs()) {
      live_outputs.push_back("HEADLESS-" + std::to_string(next_headless_num++));
      return true;
    }
    if (fail_resolution && argv.size() >= 4u && argv[3] == "resolution") {
      return false;
    }
    if (argv.size() == 4u && argv[1] == "output" && argv[3] == "unplug") {
      std::erase(live_outputs, argv[2]);
      return true;
    }
    return true;
  };

  {
    auto backend =
        CreateWaylandVirtualDisplayBackend(VirtualDisplayBackendKind::kSwayHeadless, runner);
    ASSERT_NE(backend, nullptr);
    EXPECT_EQ(backend->Name(), "sway-headless");

    uint32_t raw0 = 0u;
    ASSERT_TRUE(backend->CreateVirtualDisplay(0u, "PICO Streaming Display 0", 90u, &raw0));
    const uint64_t id0 = MakeCaptureObjectId(raw0, DisplayType::kVirtual);
    EXPECT_EQ(live_outputs, (std::vector<std::string>{"HEADLESS-1"}));

    ASSERT_TRUE(backend->ApplyResolution(id0, 1600.0, 900.0, 2.0));
    ASSERT_TRUE(backend->ApplyOrigins({DisplayOrigin{id0, 2560.0, 0.0, 1600.0, 900.0}}));
    EXPECT_EQ(recorded.back(), BuildSwayPositionArgs("HEADLESS-1", 2560, 0));

    // Rollback unplug when resolution fails on slot 1.
    fail_resolution = true;
    uint32_t raw1 = 0u;
    EXPECT_FALSE(backend->CreateVirtualDisplay(1u, "PICO Streaming Display 1", 60u, &raw1));
    EXPECT_EQ(recorded.back(), BuildSwayUnplugArgs("HEADLESS-2"));
    EXPECT_EQ(live_outputs, (std::vector<std::string>{"HEADLESS-1"}));
    fail_resolution = false;

    // Create slot 1 cleanly, destroy slot 0 explicitly, let destructor unplug slot 1.
    ASSERT_TRUE(backend->CreateVirtualDisplay(1u, "PICO Streaming Display 1", 60u, &raw1));
    EXPECT_EQ(live_outputs, (std::vector<std::string>{"HEADLESS-1", "HEADLESS-3"}));
    EXPECT_TRUE(backend->DestroyVirtualDisplay(raw0));
    EXPECT_FALSE(backend->DestroyVirtualDisplay(raw0));  // Already removed
    EXPECT_EQ(live_outputs, (std::vector<std::string>{"HEADLESS-3"}));
  }

  // Destructor unplugged remaining HEADLESS-3 cleanly.
  EXPECT_TRUE(live_outputs.empty());
}

TEST(WaylandVirtualDisplayTest, WaylandVirtualPortalSlotLifecycle) {
  auto backend = CreateWaylandVirtualDisplayBackend(
      VirtualDisplayBackendKind::kWaylandVirtualPortal);
  ASSERT_NE(backend, nullptr);
  EXPECT_EQ(backend->Name(), "wayland-virtual-portal");

  VirtualDisplayManager mgr(std::move(backend));
  const uint64_t v0 = mgr.AddVirtualDisplay(90u, 100u);
  const uint64_t v1 = mgr.AddVirtualDisplay(120u, 101u);
  const uint64_t v2 = mgr.AddVirtualDisplay(60u, 102u);
  const uint64_t v3 = mgr.AddVirtualDisplay(60u, 103u);
  EXPECT_NE(v0, kInvalidDisplayId);
  EXPECT_NE(v1, kInvalidDisplayId);
  EXPECT_NE(v2, kInvalidDisplayId);
  EXPECT_EQ(v3, kInvalidDisplayId);
  EXPECT_EQ(ExtractDisplayType(v0), DisplayType::kVirtual);
  EXPECT_TRUE(mgr.SetResolutionForDisplay(v0, 3u));
  EXPECT_TRUE(mgr.RemoveVirtualDisplay(v1));
  EXPECT_EQ(mgr.VirtualDisplayCount(), 2u);
  EXPECT_NE(mgr.AddVirtualDisplay(90u, 104u), kInvalidDisplayId);
  EXPECT_EQ(mgr.VirtualDisplayCount(), 3u);
  mgr.RemoveAllVirtualDisplays();
  EXPECT_EQ(mgr.VirtualDisplayCount(), 0u);
}

// =============================================================================
// 2. Wayland InputCapture Portal PCH Edge Barriers & Escape State Machine Tests
// =============================================================================

TEST(InputCapturePortalTest, ComputeEdgePointerBarriersAcrossMultiMonitorLayouts) {
  // 1. Single 1920x1080 monitor at (0, 0).
  const std::vector<InputCaptureZone> single = {{1920u, 1080u, 0, 0}};
  const auto right_single = ComputeEdgePointerBarriers(single, EdgePreference::kRight);
  ASSERT_EQ(right_single.size(), 1u);
  EXPECT_EQ(right_single[0], (PointerBarrier{1u, 1920, 0, 1920, 1079}));
  EXPECT_TRUE(IsValidPointerBarrier(right_single[0]));

  const auto left_single = ComputeEdgePointerBarriers(single, EdgePreference::kLeft);
  ASSERT_EQ(left_single.size(), 1u);
  EXPECT_EQ(left_single[0], (PointerBarrier{1u, 0, 0, 0, 1079}));

  const auto top_single = ComputeEdgePointerBarriers(single, EdgePreference::kTop);
  ASSERT_EQ(top_single.size(), 1u);
  EXPECT_EQ(top_single[0], (PointerBarrier{1u, 0, 0, 1919, 0}));

  const auto bottom_single = ComputeEdgePointerBarriers(single, EdgePreference::kBottom);
  ASSERT_EQ(bottom_single.size(), 1u);
  EXPECT_EQ(bottom_single[0], (PointerBarrier{1u, 0, 1080, 1919, 1080}));

  const auto all_single = ComputeEdgePointerBarriers(single, EdgePreference::kAll);
  ASSERT_EQ(all_single.size(), 4u);
  for (size_t i = 0; i < all_single.size(); ++i) {
    EXPECT_EQ(all_single[i].barrier_id, static_cast<uint32_t>(i + 1u));
    EXPECT_TRUE(IsValidPointerBarrier(all_single[i]));
  }

  // 2. Dual horizontal equal monitors: internal edge at x=1920 MUST NOT produce a barrier!
  const std::vector<InputCaptureZone> dual_h = {
      {1920u, 1080u, 0, 0},
      {1920u, 1080u, 1920, 0},
  };
  const auto dual_h_right = ComputeEdgePointerBarriers(dual_h, EdgePreference::kRight);
  ASSERT_EQ(dual_h_right.size(), 1u);
  EXPECT_EQ(dual_h_right[0], (PointerBarrier{1u, 3840, 0, 3840, 1079}));

  const auto dual_h_left = ComputeEdgePointerBarriers(dual_h, EdgePreference::kLeft);
  ASSERT_EQ(dual_h_left.size(), 1u);
  EXPECT_EQ(dual_h_left[0], (PointerBarrier{1u, 0, 0, 0, 1079}));

  // 3. Uneven L-shaped horizontal layout (1440p left + 1080p right):
  // Left monitor has an exposed lower-right outer stub [1080..1439] at x=1920!
  const std::vector<InputCaptureZone> uneven = {
      {1920u, 1440u, 0, 0},
      {2560u, 1080u, 1920, 0},
  };
  const auto uneven_right = ComputeEdgePointerBarriers(uneven, EdgePreference::kRight);
  ASSERT_EQ(uneven_right.size(), 2u);
  EXPECT_EQ(uneven_right[0], (PointerBarrier{1u, 1920, 1080, 1920, 1439}));
  EXPECT_EQ(uneven_right[1], (PointerBarrier{2u, 4480, 0, 4480, 1079}));

  // 4. Dual vertical stacked monitors: internal edge at y=1080 excluded for top/bottom!
  const std::vector<InputCaptureZone> dual_v = {
      {1920u, 1080u, 0, 0},
      {1920u, 1080u, 0, 1080},
  };
  const auto dual_v_top = ComputeEdgePointerBarriers(dual_v, EdgePreference::kTop);
  ASSERT_EQ(dual_v_top.size(), 1u);
  EXPECT_EQ(dual_v_top[0], (PointerBarrier{1u, 0, 0, 1919, 0}));

  const auto dual_v_bottom = ComputeEdgePointerBarriers(dual_v, EdgePreference::kBottom);
  ASSERT_EQ(dual_v_bottom.size(), 1u);
  EXPECT_EQ(dual_v_bottom[0], (PointerBarrier{1u, 0, 2160, 1919, 2160}));

  const auto dual_v_right = ComputeEdgePointerBarriers(dual_v, EdgePreference::kRight);
  ASSERT_EQ(dual_v_right.size(), 2u);
  EXPECT_EQ(dual_v_right[0], (PointerBarrier{1u, 1920, 0, 1920, 1079}));
  EXPECT_EQ(dual_v_right[1], (PointerBarrier{2u, 1920, 1080, 1920, 2159}));

  // 5. Negative coordinates (left secondary monitor at x=-1920) & empty/degenerate zones.
  const std::vector<InputCaptureZone> neg_x = {
      {1920u, 1080u, -1920, 0},
      {2560u, 1440u, 0, 0},
  };
  const auto neg_left = ComputeEdgePointerBarriers(neg_x, EdgePreference::kLeft);
  ASSERT_EQ(neg_left.size(), 2u);
  EXPECT_EQ(neg_left[0], (PointerBarrier{1u, -1920, 0, -1920, 1079}));
  EXPECT_EQ(neg_left[1], (PointerBarrier{2u, 0, 1080, 0, 1439}));

  EXPECT_TRUE(ComputeEdgePointerBarriers({}, EdgePreference::kRight).empty());
  const std::vector<InputCaptureZone> degenerate = {{0u, 1080u, 0, 0}, {1920u, 0u, 0, 0}};
  EXPECT_TRUE(ComputeEdgePointerBarriers(degenerate, EdgePreference::kRight).empty());

  // Diagonal or zero-ID barriers are invalid.
  EXPECT_FALSE(IsValidPointerBarrier(PointerBarrier{0u, 0, 0, 0, 100}));
  EXPECT_FALSE(IsValidPointerBarrier(PointerBarrier{1u, 0, 0, 10, 10}));
}

TEST(InputCapturePortalTest, ZoneAndBarrierParsingAndGVariantRoundTrip) {
  EXPECT_EQ(ParseEdgePreference("LEFT"), EdgePreference::kLeft);
  EXPECT_EQ(ParseEdgePreference("right"), EdgePreference::kRight);
  EXPECT_EQ(ParseEdgePreference("Top"), EdgePreference::kTop);
  EXPECT_EQ(ParseEdgePreference("bottom"), EdgePreference::kBottom);
  EXPECT_EQ(ParseEdgePreference("all"), EdgePreference::kAll);
  EXPECT_EQ(ParseEdgePreference("unknown"), EdgePreference::kRight);

  InputCaptureZoneSet zset{};
  const std::vector<std::array<int64_t, 4>> raw = {
      {1920, 1080, 0, 0},
      {0, 1080, 1920, 0},       // degenerate width -> skipped
      {2560, 1440, 1920, -100},
  };
  ASSERT_TRUE(detail::ParseInputCaptureZoneTuples(raw, 7u, &zset));
  EXPECT_EQ(zset.zone_set, 7u);
  ASSERT_EQ(zset.zones.size(), 2u);
  EXPECT_EQ(zset.zones[0], (InputCaptureZone{1920u, 1080u, 0, 0}));
  EXPECT_EQ(zset.zones[1], (InputCaptureZone{2560u, 1440u, 1920, -100}));

  const auto barriers = ComputeEdgePointerBarriers(zset.zones, EdgePreference::kRight);
  ASSERT_FALSE(barriers.empty());

  if (InputCapturePortalBackend::IsCompiledWithSupport()) {
    InputCaptureZoneSet rt_zones{};
    std::vector<PointerBarrier> rt_barriers;
    ASSERT_TRUE(detail::RoundTripInputCaptureGVariantForTest(zset, barriers, &rt_zones,
                                                             &rt_barriers));
    EXPECT_EQ(rt_zones, zset);
    EXPECT_EQ(rt_barriers, barriers);
  }
}

TEST(InputCapturePortalTest, EscapeComboStateMachineHeldKeyFlushAndWireConversion) {
  InputCaptureStateMachine sm;
  EXPECT_FALSE(sm.IsCaptured());
  // Events while inactive are ignored cleanly.
  EXPECT_FALSE(sm.OnPointerMotion(5.0, -3.0).has_value());

  sm.OnActivated(42u, 1920.0, 540.0);
  EXPECT_TRUE(sm.IsCaptured());
  EXPECT_EQ(sm.ActivationId(), 42u);

  // Relative pointer motion -> outgoing mouse move wire event (keycode=100).
  const auto motion = sm.OnPointerMotion(12.5, -4.0);
  ASSERT_TRUE(motion.has_value());
  const auto wire_motion = ToInputDeviceEvent(*motion);
  ASSERT_TRUE(wire_motion.has_value());
  EXPECT_EQ(wire_motion->DeviceTypeEnum(), common::InputDeviceType::kMouse);
  EXPECT_EQ(wire_motion->keycode, 100);
  EXPECT_FLOAT_EQ(wire_motion->rel_x, 12.5F);
  EXPECT_FLOAT_EQ(wire_motion->rel_y, -4.0F);
  EXPECT_FLOAT_EQ(wire_motion->abs_x, 1932.5F);
  EXPECT_FLOAT_EQ(wire_motion->abs_y, 536.0F);

  // Pointer buttons: BTN_LEFT/RIGHT/MIDDLE/SIDE/EXTRA -> masks 1, 2, 4, 8, 16.
  EXPECT_EQ(EvdevButtonToPicoButtonMask(0x110u), 1u);
  EXPECT_EQ(EvdevButtonToPicoButtonMask(0x111u), 2u);
  EXPECT_EQ(EvdevButtonToPicoButtonMask(0x112u), 4u);
  EXPECT_EQ(EvdevButtonToPicoButtonMask(0x113u), 8u);
  EXPECT_EQ(EvdevButtonToPicoButtonMask(0x114u), 16u);
  EXPECT_EQ(EvdevButtonToPicoButtonMask(0x199u), 0u);

  const auto btn = sm.OnPointerButton(0x111u, true);
  ASSERT_TRUE(btn.has_value());
  const auto wire_btn = ToInputDeviceEvent(*btn);
  ASSERT_TRUE(wire_btn.has_value());
  EXPECT_EQ(wire_btn->keycode, 2);
  EXPECT_TRUE(wire_btn->IsDown());

  // Discrete scroll (libei +120 = down -> PICO -1.0; -240 = up -> +2.0).
  const auto wheel = sm.OnScrollDiscrete(120, -240);
  ASSERT_TRUE(wheel.has_value());
  const auto wire_wheel = ToInputDeviceEvent(*wheel);
  ASSERT_TRUE(wire_wheel.has_value());
  EXPECT_EQ(wire_wheel->keycode, 101);
  EXPECT_FLOAT_EQ(wire_wheel->rel_x, 2.0F);
  EXPECT_FLOAT_EQ(wire_wheel->rel_y, 1.0F);
  EXPECT_FLOAT_EQ(wire_wheel->rel_z, 0.0F);

  // Smooth scroll delta & stop.
  const auto smooth = sm.OnScrollDelta(3.0, -8.0);
  ASSERT_TRUE(smooth.has_value());
  const auto wire_smooth = ToInputDeviceEvent(*smooth);
  ASSERT_TRUE(wire_smooth.has_value());
  EXPECT_EQ(wire_smooth->keycode, 102);
  EXPECT_FLOAT_EQ(wire_smooth->rel_x, 8.0F);
  EXPECT_FLOAT_EQ(wire_smooth->rel_y, 3.0F);
  EXPECT_FLOAT_EQ(wire_smooth->rel_z, 1.0F);

  const auto stop_scroll = sm.OnScrollStop();
  ASSERT_TRUE(stop_scroll.has_value());
  const auto wire_stop = ToInputDeviceEvent(*stop_scroll);
  ASSERT_TRUE(wire_stop.has_value());
  EXPECT_EQ(wire_stop->keycode, 102);
  EXPECT_FALSE(wire_stop->IsDown());

  // Numpad KP7 (0x47) normalizes to 8 through ToInputDeviceEvent.
  const auto kp7 = sm.OnKeyboardKey(0x47u, true);
  ASSERT_EQ(kp7.events_to_emit.size(), 1u);
  const auto wire_kp7 = ToInputDeviceEvent(kp7.events_to_emit[0]);
  ASSERT_TRUE(wire_kp7.has_value());
  EXPECT_EQ(wire_kp7->DeviceTypeEnum(), common::InputDeviceType::kKeyboardUInput);
  EXPECT_EQ(wire_kp7->keycode, 8);
  (void)sm.OnKeyboardKey(0x47u, false);

  // Ctrl+Esc without Alt must NOT trigger escape.
  EXPECT_FALSE(sm.OnKeyboardKey(29u, true).triggered_escape);
  EXPECT_FALSE(sm.OnKeyboardKey(1u, true).triggered_escape);
  EXPECT_FALSE(sm.OnKeyboardKey(1u, false).triggered_escape);
  EXPECT_TRUE(sm.IsCaptured());

  // Ctrl+Super+K triggers global shortcut without dropping capture.
  (void)sm.OnKeyboardKey(125u, true);  // LeftMeta
  const auto sc = sm.OnKeyboardKey(37u, true);  // K
  EXPECT_TRUE(sc.triggered_shortcut);
  EXPECT_EQ(sc.shortcut_name, "Control+Command+K");
  EXPECT_FALSE(sc.triggered_escape);
  (void)sm.OnKeyboardKey(37u, false);
  (void)sm.OnKeyboardKey(125u, false);

  // Hold 'A' (30) + LeftCtrl (already held) + LeftAlt (56), then press Esc (1) -> ESCAPE!
  (void)sm.OnKeyboardKey(30u, true);
  (void)sm.OnKeyboardKey(56u, true);
  EXPECT_EQ(sm.HeldKeyCount(), 3u);

  const auto esc = sm.OnKeyboardKey(1u, true);
  EXPECT_TRUE(esc.triggered_escape);
  EXPECT_FALSE(sm.IsCaptured());
  EXPECT_EQ(sm.HeldKeyCount(), 0u);
  EXPECT_EQ(sm.HeldButtonCount(), 0u);
  // 3 key-up events (29, 30, 56) + 1 kResetKeyboard + 1 held BTN_RIGHT release!
  ASSERT_EQ(esc.events_to_emit.size(), 5u);
  for (size_t i = 0; i < 3u; ++i) {
    EXPECT_EQ(esc.events_to_emit[i].kind, CapturedInputKind::kKeyboardKey);
    EXPECT_FALSE(esc.events_to_emit[i].down);
  }
  EXPECT_EQ(esc.events_to_emit[3].kind, CapturedInputKind::kResetKeyboard);
  const auto wire_reset = ToInputDeviceEvent(esc.events_to_emit[3]);
  ASSERT_TRUE(wire_reset.has_value());
  EXPECT_EQ(wire_reset->DeviceTypeEnum(), common::InputDeviceType::kNone);
  EXPECT_EQ(esc.events_to_emit[4].kind, CapturedInputKind::kPointerButton);
  EXPECT_EQ(esc.events_to_emit[4].code, 0x111u);
  EXPECT_FALSE(esc.events_to_emit[4].down);

  // Re-activate and verify RightCtrl (97) + RightAlt (100) + Esc also triggers escape,
  // and OnDeactivated releases multiple held mouse buttons cleanly.
  sm.OnActivated(99u, 0.0, 0.0);
  ASSERT_TRUE(sm.OnPointerButton(0x110u, true).has_value());
  ASSERT_TRUE(sm.OnPointerButton(0x112u, true).has_value());
  EXPECT_EQ(sm.HeldButtonCount(), 2u);
  const auto deact_flush = sm.OnDeactivated();
  EXPECT_EQ(sm.HeldButtonCount(), 0u);
  ASSERT_EQ(deact_flush.size(), 2u);
  EXPECT_EQ(deact_flush[0].kind, CapturedInputKind::kPointerButton);
  EXPECT_FALSE(deact_flush[0].down);
  EXPECT_EQ(deact_flush[1].kind, CapturedInputKind::kPointerButton);
  EXPECT_FALSE(deact_flush[1].down);

  sm.OnActivated(100u, 0.0, 0.0);
  (void)sm.OnKeyboardKey(97u, true);
  (void)sm.OnKeyboardKey(100u, true);
  const auto esc_r = sm.OnKeyboardKey(1u, true);
  EXPECT_TRUE(esc_r.triggered_escape);
  EXPECT_FALSE(sm.IsCaptured());
}

// =============================================================================
// 3. 10-bit HDR PipeWire Capture Support Tests
// =============================================================================

TEST(Hdr10PipeWireCaptureTest, SpaFormatMappingAndFourccClassification) {
  EXPECT_FALSE(IsHdr10BitFormat(PixelFormat32::kBgra));
  EXPECT_FALSE(IsHdr10BitFormat(PixelFormat32::kBgrx));
  EXPECT_FALSE(IsHdr10BitFormat(PixelFormat32::kRgba));
  EXPECT_FALSE(IsHdr10BitFormat(PixelFormat32::kRgbx));

  EXPECT_TRUE(IsHdr10BitFormat(PixelFormat32::kAbgr210Le));
  EXPECT_TRUE(IsHdr10BitFormat(PixelFormat32::kXbgr210Le));
  EXPECT_TRUE(IsHdr10BitFormat(PixelFormat32::kArgb210Le));
  EXPECT_TRUE(IsHdr10BitFormat(PixelFormat32::kXrgb210Le));

  EXPECT_EQ(PixelFormat32ToDrmFourcc(PixelFormat32::kBgrx), kDrmFormatArgb8888);
  EXPECT_EQ(PixelFormat32ToDrmFourcc(PixelFormat32::kAbgr210Le), kDrmFormatAbgr2101010);
  EXPECT_EQ(PixelFormat32ToDrmFourcc(PixelFormat32::kXbgr210Le), kDrmFormatXbgr2101010);
  EXPECT_EQ(PixelFormat32ToDrmFourcc(PixelFormat32::kArgb210Le), kDrmFormatArgb2101010);
  EXPECT_EQ(PixelFormat32ToDrmFourcc(PixelFormat32::kXrgb210Le), kDrmFormatXrgb2101010);

  const auto specs = detail::GetNegotiatedPipeWireSpaFormats();
  if (!specs.empty()) {
    ASSERT_EQ(specs.size(), 8u);
    int hdr_count = 0;
    bool saw_abgr210 = false;
    bool saw_xbgr210 = false;
    bool saw_argb210 = false;
    bool saw_xrgb210 = false;
    for (const auto& s : specs) {
      EXPECT_EQ(detail::MapPipeWireSpaVideoFormat(s.spa_format_id), s.pixel_format);
      EXPECT_EQ(IsHdr10BitFormat(s.pixel_format), s.is_hdr);
      if (s.is_hdr) ++hdr_count;
      if (s.name == "ABGR_210LE") saw_abgr210 = true;
      if (s.name == "xBGR_210LE") saw_xbgr210 = true;
      if (s.name == "ARGB_210LE") saw_argb210 = true;
      if (s.name == "xRGB_210LE") saw_xrgb210 = true;
    }
    EXPECT_EQ(hdr_count, 4);
    EXPECT_TRUE(saw_abgr210);
    EXPECT_TRUE(saw_xbgr210);
    EXPECT_TRUE(saw_argb210);
    EXPECT_TRUE(saw_xrgb210);
  }
}

TEST(Hdr10PipeWireCaptureTest, TenBit210LeToBgra8AccuracyResizeToneMapAndPassthrough) {
  // 4 test pixels: Black (0,0,0,a=0), Mid-Gray (512,512,512,a=1), White (1023,1023,1023,a=3),
  // Vivid Color (R=1023, G=512, B=256, a=2 -> BGRA=(64,128,255,170 or 255)).
  struct TestRgb10 {
    uint32_t r;
    uint32_t g;
    uint32_t b;
    uint32_t a;
    uint8_t exp_b;
    uint8_t exp_g;
    uint8_t exp_r;
    uint8_t exp_a_keep;
  };
  constexpr std::array<TestRgb10, 4> kPixels = {{
      {0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u},
      {512u, 512u, 512u, 1u, 128u, 128u, 128u, 85u},
      {1023u, 1023u, 1023u, 3u, 255u, 255u, 255u, 255u},
      {1023u, 512u, 256u, 2u, 64u, 128u, 255u, 170u},
  }};

  const std::array<PixelFormat32, 4> kHdrFormats = {
      PixelFormat32::kAbgr210Le,
      PixelFormat32::kXbgr210Le,
      PixelFormat32::kArgb210Le,
      PixelFormat32::kXrgb210Le,
  };

  for (const PixelFormat32 fmt : kHdrFormats) {
    const bool is_bgr_order =
        (fmt == PixelFormat32::kAbgr210Le || fmt == PixelFormat32::kXbgr210Le);
    const bool force_opaque =
        (fmt == PixelFormat32::kXbgr210Le || fmt == PixelFormat32::kXrgb210Le);

    // 4x1 row with 8 bytes trailing stride padding.
    constexpr uint32_t kSrcStride = 4u * 4u + 8u;
    std::vector<uint8_t> src(kSrcStride, 0xCCu);
    for (size_t i = 0; i < kPixels.size(); ++i) {
      const uint32_t word = is_bgr_order
                                ? PackAbgr210Le(kPixels[i].r, kPixels[i].g, kPixels[i].b,
                                                kPixels[i].a)
                                : PackArgb210Le(kPixels[i].r, kPixels[i].g, kPixels[i].b,
                                                kPixels[i].a);
      WriteU32Le(src.data() + i * 4u, word);
    }

    std::vector<uint8_t> bgra;
    ASSERT_TRUE(NormalizeRowMajorToBgra(src.data(), 4u, 1u, kSrcStride, fmt, &bgra));
    ASSERT_EQ(bgra.size(), 16u);
    for (size_t i = 0; i < kPixels.size(); ++i) {
      EXPECT_EQ(bgra[i * 4u + 0u], kPixels[i].exp_b);
      EXPECT_EQ(bgra[i * 4u + 1u], kPixels[i].exp_g);
      EXPECT_EQ(bgra[i * 4u + 2u], kPixels[i].exp_r);
      EXPECT_EQ(bgra[i * 4u + 3u], force_opaque ? 0xFFu : kPixels[i].exp_a_keep);
    }

    // Scalar reference parity.
    std::vector<uint8_t> ref(16u, 0u);
    ASSERT_TRUE(detail::NormalizeRowMajorToBgraScalarInto(src.data(), 4u, 1u, kSrcStride, fmt,
                                                          ref.data()));
    EXPECT_EQ(bgra, ref);

    // 4x4 -> 2x2 bilinear resize accuracy on 10-bit quadrants.
    std::vector<uint8_t> quad_src(4u * 4u * 4u, 0u);
    for (uint32_t y = 0; y < 4u; ++y) {
      for (uint32_t x = 0; x < 4u; ++x) {
        const uint32_t r = (x < 2u) ? 1023u : 0u;
        const uint32_t g = (y < 2u) ? 512u : 1023u;
        const uint32_t b = (x >= 2u && y >= 2u) ? 1023u : 256u;
        const uint32_t word = is_bgr_order ? PackAbgr210Le(r, g, b, 3u)
                                           : PackArgb210Le(r, g, b, 3u);
        WriteU32Le(quad_src.data() + (y * 4u + x) * 4u, word);
      }
    }
    std::vector<uint8_t> resized;
    BgraResizeScratch scratch{};
    ASSERT_TRUE(ConvertAndResizeToBgra(quad_src.data(), 4u, 4u, 16u, fmt, 2u, 2u, &resized,
                                       &scratch));
    ASSERT_EQ(resized.size(), 2u * 2u * 4u);
    // Top-left (0,0): R=1023->255, G=512->128, B=256->64
    EXPECT_EQ(resized[0], 64u);
    EXPECT_EQ(resized[1], 128u);
    EXPECT_EQ(resized[2], 255u);
    EXPECT_EQ(resized[3], 255u);
    // Bottom-right (1,1): R=0->0, G=1023->255, B=1023->255
    const size_t br = (1u * 2u + 1u) * 4u;
    EXPECT_EQ(resized[br + 0u], 255u);
    EXPECT_EQ(resized[br + 1u], 255u);
    EXPECT_EQ(resized[br + 2u], 0u);
    EXPECT_EQ(resized[br + 3u], 255u);

    // PQ HDR10-to-SDR preview tone-mapping monotonicity & endpoints.
    std::vector<uint8_t> ramp_src(1024u * 4u, 0u);
    for (uint32_t i = 0; i < 1024u; ++i) {
      const uint32_t word = is_bgr_order ? PackAbgr210Le(i, i, i, 3u)
                                         : PackArgb210Le(i, i, i, 3u);
      WriteU32Le(ramp_src.data() + i * 4u, word);
    }
    std::vector<uint8_t> sdr_ramp(1024u * 4u, 0u);
    ASSERT_TRUE(ToneMapHdr10PqToBgraInto(ramp_src.data(), 1024u, 1u, 1024u * 4u, fmt,
                                         sdr_ramp.data()));
    EXPECT_EQ(sdr_ramp[0], 0u);
    EXPECT_EQ(sdr_ramp[1023u * 4u + 2u], 255u);
    for (uint32_t i = 1u; i < 1024u; ++i) {
      EXPECT_GE(sdr_ramp[i * 4u + 0u], sdr_ramp[(i - 1u) * 4u + 0u]);
      EXPECT_EQ(sdr_ramp[i * 4u + 0u], sdr_ramp[i * 4u + 1u]);
      EXPECT_EQ(sdr_ramp[i * 4u + 1u], sdr_ramp[i * 4u + 2u]);
      EXPECT_EQ(sdr_ramp[i * 4u + 3u], 255u);
    }
  }

  // ToneMapHdr10PqToBgraInto rejects 8-bit formats cleanly.
  std::vector<uint8_t> dummy(16u, 0u);
  EXPECT_FALSE(ToneMapHdr10PqToBgraInto(dummy.data(), 2u, 2u, 8u, PixelFormat32::kBgra,
                                        dummy.data()));

  // Dual-path CapturedFrame metadata (is_hdr + borrowed_src_format + bgra_pixels fallback).
  LoopbackServiceBridge bridge("hdr10-test");
  std::vector<uint8_t> raw10(8u * 4u * 4u, 0u);
  CapturedFrame hdr_frame{};
  hdr_frame.object_id = MakeCaptureObjectId(1u, DisplayType::kPhysical);
  hdr_frame.width = 8u;
  hdr_frame.height = 4u;
  hdr_frame.stride = 8u * 4u;
  hdr_frame.drm_fourcc = kDrmFormatArgb8888;
  hdr_frame.is_hdr = true;
  hdr_frame.borrowed_src_pixels = raw10.data();
  hdr_frame.borrowed_src_width = 8u;
  hdr_frame.borrowed_src_height = 4u;
  hdr_frame.borrowed_src_stride = 8u * 4u;
  hdr_frame.borrowed_src_format = static_cast<uint32_t>(PixelFormat32::kAbgr210Le);
  ASSERT_TRUE(NormalizeRowMajorToBgra(raw10.data(), 8u, 4u, 8u * 4u, PixelFormat32::kAbgr210Le,
                                      &hdr_frame.bgra_pixels));
  EXPECT_TRUE(IsHdr10BitFormat(static_cast<PixelFormat32>(hdr_frame.borrowed_src_format)));
  ASSERT_TRUE(bridge.SubmitCapturedFrame(hdr_frame));
  ASSERT_EQ(bridge.SubmittedFrames().size(), 1u);
  EXPECT_EQ(bridge.SubmittedFrames()[0].bgra_bytes, 8u * 4u * 4u);
}

TEST(WaylandVirtualDisplayTest, RejectsCommandInjectionOutputNamesAndNanGeometry) {
  // Sway output JSON with embedded compositor IPC command injection must be filtered out.
  const std::string malicious_json = R"([
    {"name": "HEADLESS-1; exec id"},
    {"name": "HEADLESS-2,scale,1"},
    {"name": "HEADLESS-3\nexec pwn"},
    {"name": "HEADLESS-"},
    {"name": "HEADLESS-4"}
  ])";
  const auto names = ExtractSwayHeadlessOutputNames(malicious_json);
  ASSERT_EQ(names.size(), 1u);
  EXPECT_EQ(names[0], "HEADLESS-4");

  // Command builders must reject unsafe names (empty argv -> never executed).
  EXPECT_TRUE(BuildHyprctlCreateOutputArgs("PICO-VIRTUAL-0;exec").empty());
  EXPECT_TRUE(BuildHyprctlMonitorRuleArgs("PICO-0,bad", 1920u, 1080u, 60u, 1.0).empty());
  EXPECT_TRUE(BuildSwayResolutionArgs("HEADLESS-1; exec sh", 1920u, 1080u, 60u).empty());
  EXPECT_TRUE(BuildSwayUnplugArgs("HEADLESS-1 $(id)").empty());

  // NaN coordinates/dimensions must be rejected in geometry normalization & horizontal layout.
  const double qnan = std::numeric_limits<double>::quiet_NaN();
  std::vector<DisplayOrigin> bad_origins = {{1u, qnan, 0.0, 1920.0, 1080.0}};
  EXPECT_FALSE(NormalizeDisplays({}, &bad_origins, 1.0, 1.0));
  DisplayOrigin arr[2] = {{1u, 0.0, 0.0, qnan, 1080.0}, {2u, 1920.0, 0.0, 1920.0, 1080.0}};
  EXPECT_FALSE(ArrangeDisplaysHorizontallyGeometry(arr, 2u));

  // Invalid PixelFormat32 enum cast and overflowing 10-bit dims/strides must fail cleanly.
  std::vector<uint8_t> small_buf(64u, 0u);
  std::vector<uint8_t> out_buf;
  const auto invalid_fmt = static_cast<PixelFormat32>(999u);
  EXPECT_FALSE(NormalizeRowMajorToBgra(small_buf.data(), 2u, 2u, 8u, invalid_fmt, &out_buf));
  EXPECT_FALSE(ConvertAndResizeToBgra(small_buf.data(), 2u, 2u, 8u, invalid_fmt, 4u, 4u, &out_buf));
  EXPECT_FALSE(NormalizeRowMajorToBgraInto(small_buf.data(), 20000u, 2u, 4u,
                                           PixelFormat32::kAbgr210Le, small_buf.data()));
}

}  // namespace
}  // namespace openpico::capture
