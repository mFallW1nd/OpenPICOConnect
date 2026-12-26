#include <unistd.h>

#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include <gtest/gtest.h>

#include "openpico/capture/input_backend.h"
#include "openpico/capture/keymap.h"
#include "openpico/common/enums.h"
#include "openpico/common/models.h"

namespace openpico::capture {
namespace {

TEST(KeymapTest, Exact119MacVkToEvdevTableAndUnmappedSlots) {
  const auto& tbl = MacVkToEvdevTable();
  size_t non_zero = 0;
  for (const uint16_t v : tbl) {
    if (v != 0u) ++non_zero;
  }
  EXPECT_EQ(non_zero, 119u);

  // Verify key verified anchors (including #4 fix 0x32 -> 41 Grave, 0x3F -> 464 Fn).
  EXPECT_EQ(MacVkToEvdev(0x00), 30u);   // A
  EXPECT_EQ(MacVkToEvdev(0x0C), 16u);   // Q
  EXPECT_EQ(MacVkToEvdev(0x32), 41u);   // Grave
  EXPECT_EQ(MacVkToEvdev(0x35), 1u);    // Esc
  EXPECT_EQ(MacVkToEvdev(0x37), 125u);  // LeftMeta
  EXPECT_EQ(MacVkToEvdev(0x3F), 464u);  // Fn
  EXPECT_EQ(MacVkToEvdev(0x7E), 103u);  // Up
  EXPECT_EQ(MacVkToEvdev(0xFF), 0u);    // Out of range

  // All 9 unmapped slots in 0..127 must be 0.
  const std::array<uint16_t, 9> unmapped = {0x34, 0x42, 0x44, 0x46, 0x4D, 0x6C, 0x6E, 0x70, 0x7F};
  for (const uint16_t vk : unmapped) {
    EXPECT_EQ(MacVkToEvdev(vk), 0u) << "Expected unmapped macVK 0x" << std::hex << vk;
  }
}

TEST(KeymapTest, Exact144AndroidToMacVkAndComposedAndroidToEvdev) {
  const auto& a2m = AndroidToMacVkTable();
  const auto& a2e = AndroidToEvdevTable();

  size_t mapped_mac = 0;
  size_t mapped_evdev = 0;
  for (size_t i = 0; i < kAndroidKeyTableSize; ++i) {
    if (a2m[i] != kUnmappedMacVk) {
      ++mapped_mac;
      EXPECT_EQ(a2e[i], MacVkToEvdev(a2m[i])) << "Mismatch at AKEYCODE " << i;
      EXPECT_NE(a2e[i], 0u) << "Zero evdev at AKEYCODE " << i;
    } else {
      EXPECT_EQ(a2e[i], 0u) << "Unexpected evdev at unmapped AKEYCODE " << i;
    }
    if (a2e[i] != 0u) ++mapped_evdev;
  }
  EXPECT_EQ(mapped_mac, 144u);
  EXPECT_EQ(mapped_evdev, 144u);

  // Spot check representative Android keys.
  EXPECT_EQ(AndroidKeyToEvdev(29), 30u);   // AKEYCODE_A -> KEY_A
  EXPECT_EQ(AndroidKeyToEvdev(53), 21u);   // AKEYCODE_Y -> KEY_Y
  EXPECT_EQ(AndroidKeyToEvdev(54), 44u);   // AKEYCODE_Z -> KEY_Z
  EXPECT_EQ(AndroidKeyToEvdev(66), 28u);   // AKEYCODE_ENTER -> KEY_ENTER
  EXPECT_EQ(AndroidKeyToEvdev(111), 1u);   // AKEYCODE_ESCAPE -> KEY_ESC
  EXPECT_EQ(AndroidKeyToEvdev(119), 464u); // AKEYCODE_FUNCTION -> KEY_FN
  EXPECT_EQ(AndroidKeyToEvdev(333), 190u); // AKEYCODE_F20 -> KEY_F20
}

TEST(KeymapTest, Exact14AndroidMediaKeys) {
  size_t count = 0;
  for (int32_t k = 0; k < 400; ++k) {
    if (IsAndroidMediaKey(k)) {
      ++count;
      EXPECT_NE(AndroidMediaKeyToEvdev(k), 0u) << "Missing evdev media mapping for AKEYCODE " << k;
    }
  }
  EXPECT_EQ(count, 14u);
  EXPECT_TRUE(IsAndroidMediaKey(24));   // VOLUME_UP
  EXPECT_TRUE(IsAndroidMediaKey(25));   // VOLUME_DOWN
  EXPECT_TRUE(IsAndroidMediaKey(83));   // NOTIFICATION
  EXPECT_TRUE(IsAndroidMediaKey(84));   // SEARCH
  EXPECT_TRUE(IsAndroidMediaKey(85));   // MEDIA_PLAY_PAUSE
  EXPECT_TRUE(IsAndroidMediaKey(87));   // MEDIA_NEXT
  EXPECT_TRUE(IsAndroidMediaKey(88));   // MEDIA_PREVIOUS
  EXPECT_TRUE(IsAndroidMediaKey(89));   // MEDIA_REWIND -> KEY_REWIND (168)
  EXPECT_TRUE(IsAndroidMediaKey(90));   // MEDIA_FAST_FORWARD -> KEY_FASTFORWARD (208)
  EXPECT_TRUE(IsAndroidMediaKey(126));  // MEDIA_PLAY -> KEY_PLAY (207)
  EXPECT_TRUE(IsAndroidMediaKey(127));  // MEDIA_PAUSE -> KEY_PAUSECD (201)
  EXPECT_TRUE(IsAndroidMediaKey(164));  // VOLUME_MUTE
  EXPECT_TRUE(IsAndroidMediaKey(220));  // BRIGHTNESS_DOWN
  EXPECT_TRUE(IsAndroidMediaKey(221));  // BRIGHTNESS_UP
  EXPECT_EQ(AndroidMediaKeyToEvdev(89), 168u);
  EXPECT_EQ(AndroidMediaKeyToEvdev(90), 208u);
  EXPECT_EQ(AndroidMediaKeyToEvdev(126), 207u);
  EXPECT_EQ(AndroidMediaKeyToEvdev(127), 201u);
}

TEST(KeymapTest, AndroidLinuxDirectOverridesAndShiftedPunctuation) {
  EXPECT_EQ(AndroidKeyToEvdev(124), 110u);  // AKEYCODE_INSERT -> KEY_INSERT
  EXPECT_EQ(AndroidKeyToEvdev(116), 70u);   // AKEYCODE_SCROLL_LOCK -> KEY_SCROLLLOCK
  EXPECT_EQ(AndroidKeyToEvdev(121), 119u);  // AKEYCODE_BREAK -> KEY_PAUSE
  EXPECT_EQ(AndroidKeyToEvdev(120), 99u);   // AKEYCODE_SYSRQ -> KEY_SYSRQ
  EXPECT_EQ(AndroidKeyToEvdev(82), 127u);   // AKEYCODE_MENU -> KEY_COMPOSE

  EXPECT_EQ(AndroidKeyToLinuxEvdevAction(77), (EvdevKeyAction{3u, true}));   // '@' -> Shift+2
  EXPECT_EQ(AndroidKeyToLinuxEvdevAction(18), (EvdevKeyAction{4u, true}));   // '#' -> Shift+3
  EXPECT_EQ(AndroidKeyToLinuxEvdevAction(81), (EvdevKeyAction{13u, true}));  // '+' -> Shift+=
  // German/British layout overrides for keycode 81 still take precedence over default synthesis.
  EXPECT_FALSE(AndroidKeyToLinuxEvdevAction(81, KeyboardLayoutKind::kGerman).needs_shift);
  EXPECT_FALSE(AndroidKeyToLinuxEvdevAction(81, KeyboardLayoutKind::kBritish).needs_shift);
}

TEST(KeymapTest, AllJapanese14German6British1LayoutOverrides) {
  // Japanese (14 overrides, including verified 53 -> 0x10).
  ASSERT_EQ(kJapaneseAndroidOverrides.size(), 14u);
  for (const auto& kv : kJapaneseAndroidOverrides) {
    const auto vk = AndroidKeyToMacVk(kv.from, KeyboardLayoutKind::kJapanese);
    ASSERT_TRUE(vk.has_value());
    EXPECT_EQ(*vk, kv.to) << "JP override mismatch for AKEYCODE " << kv.from;
    EXPECT_EQ(AndroidKeyToEvdev(kv.from, KeyboardLayoutKind::kJapanese), MacVkToEvdev(kv.to));
  }
  EXPECT_EQ(AndroidKeyToEvdev(53, KeyboardLayoutKind::kJapanese), 21u);   // Y -> 0x10 -> 21
  EXPECT_EQ(AndroidKeyToEvdev(279, KeyboardLayoutKind::kJapanese), 89u);  // 0x5E -> Ro(89)

  // German (6 overrides, explicitly verifying BOTH halves of QWERTZ Y<->Z swap: 53->Z, 54->Y).
  ASSERT_EQ(kGermanAndroidOverrides.size(), 6u);
  for (const auto& kv : kGermanAndroidOverrides) {
    const auto vk = AndroidKeyToMacVk(kv.from, KeyboardLayoutKind::kGerman);
    ASSERT_TRUE(vk.has_value());
    EXPECT_EQ(*vk, kv.to) << "DE override mismatch for AKEYCODE " << kv.from;
  }
  EXPECT_EQ(AndroidKeyToEvdev(53, KeyboardLayoutKind::kGerman), 44u);  // AKEYCODE_Y -> KEY_Z (44)
  EXPECT_EQ(AndroidKeyToEvdev(54, KeyboardLayoutKind::kGerman), 21u);  // AKEYCODE_Z -> KEY_Y (21)

  // British (1 override: 81 -> 0x0A -> 86).
  ASSERT_EQ(kBritishAndroidOverrides.size(), 1u);
  EXPECT_EQ(AndroidKeyToMacVk(81, KeyboardLayoutKind::kBritish), 0x0Au);
  EXPECT_EQ(AndroidKeyToEvdev(81, KeyboardLayoutKind::kBritish), 86u);

  EXPECT_EQ(DetectKeyboardLayout("com.apple.inputmethod.Kotoeri.RomajiTyping"),
            KeyboardLayoutKind::kJapanese);
  EXPECT_EQ(DetectKeyboardLayout("com.apple.keylayout.German"), KeyboardLayoutKind::kGerman);
  EXPECT_EQ(DetectKeyboardLayout("com.apple.keylayout.British"), KeyboardLayoutKind::kBritish);
  EXPECT_EQ(DetectKeyboardLayout("us"), KeyboardLayoutKind::kDefault);
}

TEST(KeymapTest, OutgoingNumpadNormalizationG6e088) {
  const std::array<int32_t, 12> expected = {8, 9, 10, 74, 5, 6, 7, 78, 2, 3, 4, 11};
  for (size_t i = 0; i < expected.size(); ++i) {
    common::InputDeviceEvent ev{};
    ev.SetDeviceTypeEnum(common::InputDeviceType::kKeyboardUInput);
    ev.keycode = static_cast<int32_t>(0x47 + i);
    ev.SetDown(true);
    NormalizeOutgoingKeyboardEvent(ev);
    EXPECT_EQ(ev.keycode, expected[i]) << "Failed numpad normalize at offset " << i;
  }

  // Non-uinput events and non-numpad keycodes remain unchanged.
  common::InputDeviceEvent mouse_ev{};
  mouse_ev.SetDeviceTypeEnum(common::InputDeviceType::kMouse);
  mouse_ev.keycode = 0x47;
  NormalizeOutgoingKeyboardEvent(mouse_ev);
  EXPECT_EQ(mouse_ev.keycode, 0x47);
}

TEST(InputProcessorTest, IncomingInjectionAntiEchoCmdQAutoRepeatAndScroll) {
  MockInputBackend backend;
  ASSERT_TRUE(backend.Initialize().ok());
  InputProcessor proc(&backend);
  proc.SetActiveDisplayGeometry(0.0, 0.0, 1920.0, 1080.0);

  // Cmd/Super+Q suppression drops both keydown and paired keyup.
  common::InputDeviceEvent meta_down{};
  meta_down.SetDeviceTypeEnum(common::InputDeviceType::kKeyboardAndroid);
  meta_down.keycode = 117;  // META_LEFT -> 125
  meta_down.SetDown(true);
  proc.ProcessInputDeviceEvent(meta_down, 100);

  common::InputDeviceEvent q_down{};
  q_down.SetDeviceTypeEnum(common::InputDeviceType::kKeyboardAndroid);
  q_down.keycode = 45;  // Q -> 16
  q_down.SetDown(true);
  proc.ProcessInputDeviceEvent(q_down, 110);

  common::InputDeviceEvent q_up = q_down;
  q_up.SetDown(false);
  proc.ProcessInputDeviceEvent(q_up, 120);

  // Only Meta down should be injected (Q down & Q up suppressed!).
  ASSERT_EQ(backend.Keys().size(), 1u);
  EXPECT_EQ(backend.Keys()[0].evdev_code, 125u);
  EXPECT_EQ(backend.Keys()[0].echo_tag, kAntiEchoTag);

  // Release Meta, press 'A' (29 -> 30) and verify 500ms/100ms key-hold auto-repeat.
  meta_down.SetDown(false);
  proc.ProcessInputDeviceEvent(meta_down, 130);
  backend.Clear();

  common::InputDeviceEvent a_down{};
  a_down.SetDeviceTypeEnum(common::InputDeviceType::kKeyboardAndroid);
  a_down.keycode = 29;
  a_down.SetDown(true);
  proc.ProcessInputDeviceEvent(a_down, 1000);
  proc.TickKeyHoldRepeat(1400);  // < 500 ms -> no repeat yet
  EXPECT_EQ(backend.Keys().size(), 1u);
  proc.TickKeyHoldRepeat(1500);  // >= 500 ms -> repeat #1
  ASSERT_EQ(backend.Keys().size(), 2u);
  EXPECT_TRUE(backend.Keys()[1].is_repeat);
  proc.TickKeyHoldRepeat(1550);  // < 100 ms since last repeat
  EXPECT_EQ(backend.Keys().size(), 2u);
  proc.TickKeyHoldRepeat(1600);  // >= 100 ms -> repeat #2
  EXPECT_EQ(backend.Keys().size(), 3u);

  // Multi-click within 500 ms + click-echo dedup + discrete scroll 32.0f scale.
  backend.Clear();
  common::InputDeviceEvent lmb{};
  lmb.SetDeviceTypeEnum(common::InputDeviceType::kMouse);
  lmb.keycode = 1;
  lmb.SetDown(true);
  proc.ProcessInputDeviceEvent(lmb, 2000);
  proc.ProcessInputDeviceEvent(lmb, 2010);  // Deduped!
  lmb.SetDown(false);
  proc.ProcessInputDeviceEvent(lmb, 2050);
  lmb.SetDown(true);
  proc.ProcessInputDeviceEvent(lmb, 2200);  // Second click within 500ms -> click_count == 2
  ASSERT_EQ(backend.Buttons().size(), 3u);
  EXPECT_EQ(backend.Buttons()[0].click_count, 1u);
  EXPECT_EQ(backend.Buttons()[2].click_count, 2u);
  EXPECT_EQ(backend.Buttons()[0].echo_tag, kAntiEchoTag);

  common::InputDeviceEvent scroll{};
  scroll.SetDeviceTypeEnum(common::InputDeviceType::kMouse);
  scroll.keycode = 0;
  scroll.rel_z = 0.0F;  // discrete wheel detents
  scroll.abs_x = 1.0F;
  scroll.abs_y = -2.0F;
  proc.ProcessInputDeviceEvent(scroll, 2300);
  ASSERT_EQ(backend.Scrolls().size(), 1u);
  EXPECT_DOUBLE_EQ(backend.Scrolls()[0].dx, 1.0);
  EXPECT_DOUBLE_EQ(backend.Scrolls()[0].dy, -2.0);
  EXPECT_EQ(backend.Scrolls()[0].echo_tag, kAntiEchoTag);
}

TEST(InputProcessorTest, OutgoingAntiEchoCoalescingDebounceKbdFixAndCursor) {
  MockInputBackend backend;
  ASSERT_TRUE(backend.Initialize().ok());
  InputProcessor proc(&backend);

  std::vector<common::InputDeviceEvent> outgoing;
  std::vector<std::string> shortcuts;
  std::vector<MouseCursorStyle> cursors;
  std::vector<bool> show_cursor_events;

  proc.SetCallbacks([&](const common::InputDeviceEvent& ev) { outgoing.push_back(ev); },
                    [&](std::string_view sc) { shortcuts.emplace_back(sc); },
                    [&](MouseCursorStyle st) { cursors.push_back(st); },
                    [&](bool show) { show_cursor_events.push_back(show); });

  // Activate with LeftShift (42) already held locally.
  const std::array<uint16_t, 1> local_held = {42u};
  proc.ActivateHmdControl(local_held);

  // Events tagged with kAntiEchoTag (0x91C0) must NEVER be swallowed or echoed!
  EXPECT_FALSE(proc.OnHostMouseDelta(10.0, 10.0, 100.0, 100.0, 1000, kAntiEchoTag));
  EXPECT_FALSE(proc.OnHostKey(30u, true, kAntiEchoTag));
  EXPECT_TRUE(outgoing.empty());

  // Mouse delta coalescing: first flush immediately, tiny delta < 3px within 8ms buffered,
  // flushes when >= 3px or > 8ms.
  EXPECT_TRUE(proc.OnHostMouseDelta(1.0, 0.0, 10.0, 10.0, 1000));
  ASSERT_EQ(outgoing.size(), 1u);
  EXPECT_TRUE(proc.OnHostMouseDelta(1.0, 0.0, 11.0, 10.0, 1003));  // Buffered (<3px, <=8ms)
  EXPECT_EQ(outgoing.size(), 1u);
  EXPECT_TRUE(proc.OnHostMouseDelta(2.0, 0.0, 13.0, 10.0, 1005));  // |dx|=3 >= 3px -> flush!
  ASSERT_EQ(outgoing.size(), 2u);
  EXPECT_FLOAT_EQ(outgoing[1].rel_x, 3.0F);
  EXPECT_EQ(outgoing[1].keycode, 100);

  // 60 ms wheel coalescing.
  outgoing.clear();
  EXPECT_TRUE(proc.OnHostScroll(1.0, 0.0, false, 0, false, 2000));
  ASSERT_EQ(outgoing.size(), 1u);
  EXPECT_EQ(outgoing[0].keycode, 101);
  EXPECT_TRUE(proc.OnHostScroll(2.0, 0.0, false, 0, false, 2020));  // Buffered (< 60ms)
  EXPECT_EQ(outgoing.size(), 1u);
  proc.TickOutgoingTimers(2065);  // >= 60ms -> flush!
  ASSERT_EQ(outgoing.size(), 2u);
  EXPECT_FLOAT_EQ(outgoing[1].rel_x, 2.0F);

  // 350 ms touchpad stop debounce.
  outgoing.clear();
  EXPECT_TRUE(proc.OnHostScroll(5.0, 0.0, true, 1, false, 3000));
  ASSERT_EQ(outgoing.size(), 1u);
  EXPECT_EQ(outgoing[0].keycode, 102);
  EXPECT_TRUE(outgoing[0].IsDown());
  EXPECT_TRUE(proc.OnHostScroll(0.0, 0.0, true, 8 /*Ended*/, false, 3050));
  proc.TickOutgoingTimers(3399);
  EXPECT_EQ(outgoing.size(), 1u);  // Not yet 350 ms
  proc.TickOutgoingTimers(3400);   // 3050 + 350 -> emits down=0 stop!
  ASSERT_EQ(outgoing.size(), 2u);
  EXPECT_EQ(outgoing[1].keycode, 102);
  EXPECT_FALSE(outgoing[1].IsDown());

  // KBD_FIX: local held key (42) release passes through to host (returns false);
  // forwarded key (KP7=71) normalized via g_6e088 to 8 and flushed on Deactivate!
  outgoing.clear();
  EXPECT_FALSE(proc.OnHostKey(42u, false));
  EXPECT_TRUE(outgoing.empty());
  EXPECT_TRUE(proc.OnHostKey(71u, true));  // KP7 -> 8
  ASSERT_EQ(outgoing.size(), 1u);
  EXPECT_EQ(outgoing[0].keycode, 8);
  EXPECT_TRUE(outgoing[0].IsDown());

  // Global shortcut Ctrl(29) + Meta(125) + K(37) emits "Control+Command+K".
  (void)proc.OnHostKey(29u, true);
  (void)proc.OnHostKey(125u, true);
  (void)proc.OnHostKey(37u, true);
  ASSERT_EQ(shortcuts.size(), 1u);
  EXPECT_EQ(shortcuts[0], "Control+Command+K");

  // Deactivate flushes all forwarded keys down + emits ResetKeyboard (type == 0).
  outgoing.clear();
  proc.DeactivateHmdControl();
  ASSERT_GE(outgoing.size(), 2u);
  EXPECT_EQ(outgoing.back().DeviceTypeEnum(), common::InputDeviceType::kNone);

  // Cursor style polling (0..11) + 1000 ms DetectMouseLost restore.
  proc.SetInDisplayRegion(true);
  backend.SetCursorStyleForTest(MouseCursorStyle::kIBeam);
  proc.TickCursorPoll(4000);
  ASSERT_EQ(cursors.size(), 1u);
  EXPECT_EQ(cursors[0], MouseCursorStyle::kIBeam);

  MotionInputEvent motion{};
  motion.x_ratio = 0.5F;
  motion.y_ratio = 0.5F;
  proc.ProcessMotionEvent(motion, 5000);
  proc.TickMouseLostCheck(5900);
  EXPECT_FALSE(proc.IsCursorVisible());
  proc.TickMouseLostCheck(6001);  // > 1000 ms -> restores cursor visibility!
  EXPECT_TRUE(proc.IsCursorVisible());
  ASSERT_FALSE(show_cursor_events.empty());
  EXPECT_TRUE(show_cursor_events.back());
}

TEST(InputProcessorTest, RemoteAndHostModifierStateAreIsolated) {
  MockInputBackend backend;
  ASSERT_TRUE(backend.Initialize().ok());
  InputProcessor proc(&backend);

  std::vector<std::string> shortcuts;
  proc.SetCallbacks(nullptr, [&](std::string_view sc) { shortcuts.emplace_back(sc); }, nullptr,
                    nullptr);
  proc.ActivateHmdControl();

  // 1. Remote HMD Meta + Host Ctrl+K must NOT trigger the host Control+Command+K shortcut.
  common::InputDeviceEvent remote_meta{};
  remote_meta.SetDeviceTypeEnum(common::InputDeviceType::kKeyboardAndroid);
  remote_meta.keycode = 117;  // AKEYCODE_META_LEFT -> evdev 125
  remote_meta.SetDown(true);
  proc.ProcessInputDeviceEvent(remote_meta, 100);

  (void)proc.OnHostKey(29u, true);  // Host LeftCtrl down
  (void)proc.OnHostKey(37u, true);  // Host K down (no host Meta held)
  EXPECT_TRUE(shortcuts.empty());

  (void)proc.OnHostKey(37u, false);
  (void)proc.OnHostKey(29u, false);
  remote_meta.SetDown(false);
  proc.ProcessInputDeviceEvent(remote_meta, 120);

  // 2. Host Ctrl+Meta survives incoming ResetKeyboard() and still triggers Control+Command+K.
  (void)proc.OnHostKey(29u, true);   // Host LeftCtrl down
  (void)proc.OnHostKey(125u, true);  // Host LeftMeta down
  common::InputDeviceEvent reset_ev{};
  reset_ev.SetDeviceTypeEnum(common::InputDeviceType::kNone);
  proc.ProcessInputDeviceEvent(reset_ev, 200);
  proc.ResetKeyboard();

  (void)proc.OnHostKey(37u, true);  // Host K down
  ASSERT_EQ(shortcuts.size(), 1u);
  EXPECT_EQ(shortcuts[0], "Control+Command+K");

  // 3. Host Meta alone must NOT suppress incoming remote HMD 'Q' as Cmd+Q!
  backend.Clear();
  common::InputDeviceEvent remote_q{};
  remote_q.SetDeviceTypeEnum(common::InputDeviceType::kKeyboardAndroid);
  remote_q.keycode = 45;  // AKEYCODE_Q -> evdev 16
  remote_q.SetDown(true);
  proc.ProcessInputDeviceEvent(remote_q, 300);
  remote_q.SetDown(false);
  proc.ProcessInputDeviceEvent(remote_q, 310);

  ASSERT_EQ(backend.Keys().size(), 2u);
  EXPECT_EQ(backend.Keys()[0].evdev_code, 16u);
  EXPECT_TRUE(backend.Keys()[0].down);
  EXPECT_EQ(backend.Keys()[1].evdev_code, 16u);
  EXPECT_FALSE(backend.Keys()[1].down);
}

TEST(InputProcessorTest, WaylandBackendSelectionNeverPicksXTest) {
  const auto wayland_default =
      SelectInputBackendOrder(/*has_wayland=*/true, /*has_x11=*/true, /*has_libei_socket=*/false);
  ASSERT_EQ(wayland_default.size(), 1u);
  EXPECT_EQ(wayland_default[0], "uinput");

  const auto wayland_with_eis =
      SelectInputBackendOrder(/*has_wayland=*/true, /*has_x11=*/true, /*has_libei_socket=*/true);
  ASSERT_EQ(wayland_with_eis.size(), 2u);
  EXPECT_EQ(wayland_with_eis[0], "libei");
  EXPECT_EQ(wayland_with_eis[1], "uinput");

  const auto x11_only =
      SelectInputBackendOrder(/*has_wayland=*/false, /*has_x11=*/true, /*has_libei_socket=*/false);
  ASSERT_EQ(x11_only.size(), 2u);
  EXPECT_EQ(x11_only[0], "xtest");
  EXPECT_EQ(x11_only[1], "uinput");
}

TEST(InputProcessorTest, MultiMonitor4KDisplayIdMappingAndIncomingUInputKeyboard) {
  MockInputBackend backend;
  ASSERT_TRUE(backend.Initialize().ok());
  InputProcessor proc(&backend);

  const uint64_t d1_id = MakeCaptureObjectId(1u, DisplayType::kPhysical);
  const uint64_t d2_id = MakeCaptureObjectId(2u, DisplayType::kPhysical);
  proc.SetDisplayGeometries({
      DisplayGeometry{d1_id, 0.0, 0.0, 1920.0, 1080.0, true},
      DisplayGeometry{d2_id, 1920.0, 0.0, 2560.0, 1440.0, false},
  });

  // Full 64-bit display_id on Monitor 2 center -> (1920 + 1280, 720) in 4480x1440 desktop stage.
  MotionInputEvent m2{};
  m2.display_id = d2_id;
  m2.x_ratio = 0.5F;
  m2.y_ratio = 0.5F;
  proc.ProcessMotionEvent(m2, 100);

  // Raw 32-bit fallback display_id for Monitor 1 bottom-right -> (1920, 1080) in 4480x1440 stage.
  MotionInputEvent m1{};
  m1.display_id = 1u;
  m1.x_ratio = 1.0F;
  m1.y_ratio = 1.0F;
  proc.ProcessMotionEvent(m1, 110);

  const auto moves = backend.PointerMoves();
  ASSERT_EQ(moves.size(), 2u);
  EXPECT_DOUBLE_EQ(moves[0].x, 3200.0);
  EXPECT_DOUBLE_EQ(moves[0].y, 720.0);
  EXPECT_DOUBLE_EQ(moves[0].display_w, 4480.0);
  EXPECT_DOUBLE_EQ(moves[0].display_h, 1440.0);
  EXPECT_DOUBLE_EQ(moves[1].x, 1920.0);
  EXPECT_DOUBLE_EQ(moves[1].y, 1080.0);
  EXPECT_DOUBLE_EQ(moves[1].display_w, 4480.0);
  EXPECT_DOUBLE_EQ(moves[1].display_h, 1440.0);

  // Single 4K display (3840x2160) maps 0.75, 0.5 -> (2880, 1080).
  backend.Clear();
  proc.SetActiveDisplayGeometry(0.0, 0.0, 3840.0, 2160.0);
  MotionInputEvent m4k{};
  m4k.x_ratio = 0.75F;
  m4k.y_ratio = 0.5F;
  proc.ProcessMotionEvent(m4k, 120);
  ASSERT_EQ(backend.PointerMoves().size(), 1u);
  EXPECT_DOUBLE_EQ(backend.PointerMoves()[0].x, 2880.0);
  EXPECT_DOUBLE_EQ(backend.PointerMoves()[0].y, 1080.0);
  EXPECT_DOUBLE_EQ(backend.PointerMoves()[0].display_w, 3840.0);
  EXPECT_DOUBLE_EQ(backend.PointerMoves()[0].display_h, 2160.0);

  // Incoming kKeyboardUInput (evdev) passthrough + Cmd+Q suppression still enforced.
  common::InputDeviceEvent ev_a{};
  ev_a.SetDeviceTypeEnum(common::InputDeviceType::kKeyboardUInput);
  ev_a.keycode = 30;  // KEY_A
  ev_a.SetDown(true);
  proc.ProcessInputDeviceEvent(ev_a, 200);
  ev_a.SetDown(false);
  proc.ProcessInputDeviceEvent(ev_a, 210);
  ASSERT_EQ(backend.Keys().size(), 2u);
  EXPECT_EQ(backend.Keys()[0].evdev_code, 30u);
  EXPECT_TRUE(backend.Keys()[0].down);
  EXPECT_EQ(backend.Keys()[1].evdev_code, 30u);
  EXPECT_FALSE(backend.Keys()[1].down);
}

TEST(InputProcessorTest, LiveUinputBackendCreatesSeparateDevicesAndInjectsEvents) {
  if (::access("/dev/uinput", R_OK | W_OK) != 0) {
    GTEST_SKIP() << "/dev/uinput not writable in this environment";
  }
  auto backend = CreateUinputInputBackend();
  ASSERT_NE(backend, nullptr);
  ASSERT_TRUE(backend->Initialize().ok());
  EXPECT_EQ(backend->Name(), "uinput");
  EXPECT_TRUE(backend->InjectPointerAbsolute(1920.0, 1080.0, 3840.0, 2160.0, false, 0.0, 0.0));
  EXPECT_TRUE(backend->InjectPointerButton(1u, true, 1u));
  EXPECT_TRUE(backend->InjectPointerButton(1u, false, 1u));
  EXPECT_TRUE(backend->InjectScroll(0.0, -32.0, false, 0));
  EXPECT_TRUE(backend->InjectScroll(0.5, 0.5, true, 2));
  EXPECT_TRUE(backend->InjectScroll(0.0, 0.0, true, 4));
  EXPECT_TRUE(backend->InjectKey(30u, true, false));
  EXPECT_TRUE(backend->InjectKey(30u, false, false));
  EXPECT_FALSE(backend->InjectKey(0u, true, false));
  backend->Shutdown();
}

TEST(InputProcessorTest, ReleaseAllRemoteInputsPreventsStuckKeysModifiersAndButtons) {
  MockInputBackend backend;
  ASSERT_TRUE(backend.Initialize().ok());
  InputProcessor proc(&backend);

  // Press Shift(59->42), Ctrl(113->29), 'A'(29->30), plus Left/Right/Middle mouse buttons.
  auto send_android = [&](int32_t code, bool down, int64_t ts) {
    common::InputDeviceEvent ev{};
    ev.SetDeviceTypeEnum(common::InputDeviceType::kKeyboardAndroid);
    ev.keycode = code;
    ev.SetDown(down);
    proc.ProcessInputDeviceEvent(ev, ts);
  };
  send_android(59, true, 100);   // LeftShift -> 42
  send_android(113, true, 110);  // LeftCtrl -> 29
  send_android(29, true, 120);   // A -> 30

  common::InputDeviceEvent lmb{};
  lmb.SetDeviceTypeEnum(common::InputDeviceType::kMouse);
  lmb.keycode = 1;
  lmb.SetDown(true);
  proc.ProcessInputDeviceEvent(lmb, 130);
  lmb.keycode = 2;
  proc.ProcessInputDeviceEvent(lmb, 140);
  lmb.keycode = 4;
  proc.ProcessInputDeviceEvent(lmb, 150);

  backend.Clear();
  // SetPeerDisconnecting(true) must synthesize key-up and button-up for EVERY held remote input!
  proc.SetPeerDisconnecting(true);
  const auto keys = backend.Keys();
  ASSERT_EQ(keys.size(), 3u);
  for (const auto& k : keys) {
    EXPECT_FALSE(k.down);
  }
  const auto btns = backend.Buttons();
  ASSERT_EQ(btns.size(), 3u);
  for (const auto& b : btns) {
    EXPECT_FALSE(b.down);
  }

  // Shifted '@' synthesis (AKEYCODE_AT=77) wraps KEY_2(3) in synthetic KEY_LEFTSHIFT(42).
  proc.SetPeerDisconnecting(false);
  backend.Clear();
  send_android(77, true, 300);
  send_android(77, false, 320);
  ASSERT_EQ(backend.Keys().size(), 4u);
  EXPECT_EQ(backend.Keys()[0].evdev_code, 42u);
  EXPECT_TRUE(backend.Keys()[0].down);
  EXPECT_EQ(backend.Keys()[1].evdev_code, 3u);
  EXPECT_TRUE(backend.Keys()[1].down);
  EXPECT_EQ(backend.Keys()[2].evdev_code, 3u);
  EXPECT_FALSE(backend.Keys()[2].down);
  EXPECT_EQ(backend.Keys()[3].evdev_code, 42u);
  EXPECT_FALSE(backend.Keys()[3].down);

  // Dropped '@' key-up still cleans up synthetic Shift on ResetKeyboard().
  backend.Clear();
  send_android(77, true, 400);
  backend.Clear();
  proc.ResetKeyboard();
  ASSERT_EQ(backend.Keys().size(), 2u);
  EXPECT_FALSE(backend.Keys()[0].down);
  EXPECT_FALSE(backend.Keys()[1].down);
}

TEST(InputProcessorTest, ScrollDetentParityAutoRepeatFixesAndLeftStickDebounce) {
  MockInputBackend backend;
  ASSERT_TRUE(backend.Initialize().ok());
  InputProcessor proc(&backend);

  // 1. Auto-repeat: LeftCtrl(29) & LeftShift(42) must NOT repeat; Up(103) & Delete(111) MUST.
  auto send_uinput = [&](int32_t code, bool down, int64_t ts) {
    common::InputDeviceEvent ev{};
    ev.SetDeviceTypeEnum(common::InputDeviceType::kKeyboardUInput);
    ev.keycode = code;
    ev.SetDown(down);
    proc.ProcessInputDeviceEvent(ev, ts);
  };
  send_uinput(29, true, 1000);
  proc.TickKeyHoldRepeat(1600);
  EXPECT_EQ(backend.Keys().size(), 1u);
  send_uinput(29, false, 1650);

  backend.Clear();
  send_uinput(42, true, 2000);
  proc.TickKeyHoldRepeat(2600);
  EXPECT_EQ(backend.Keys().size(), 1u);
  send_uinput(42, false, 2650);

  backend.Clear();
  send_uinput(103, true, 3000);  // KEY_UP
  proc.TickKeyHoldRepeat(3500);
  ASSERT_EQ(backend.Keys().size(), 2u);
  EXPECT_EQ(backend.Keys()[1].evdev_code, 103u);
  EXPECT_TRUE(backend.Keys()[1].is_repeat);
  send_uinput(103, false, 3550);

  backend.Clear();
  send_uinput(111, true, 4000);  // KEY_DELETE
  proc.TickKeyHoldRepeat(4500);
  ASSERT_EQ(backend.Keys().size(), 2u);
  EXPECT_EQ(backend.Keys()[1].evdev_code, 111u);
  EXPECT_TRUE(backend.Keys()[1].is_repeat);
  send_uinput(111, false, 4550);

  // 2. Scroll detent parity across MotionEvent scroll & right-controller thumbstick.
  backend.Clear();
  MotionInputEvent mscroll{};
  mscroll.subtype = 8u;
  mscroll.scroll_v = -1.0F;
  proc.ProcessMotionEvent(mscroll, 5000);
  common::ControllerButton rctrl{};
  rctrl.active = true;
  rctrl.side_type = common::SideType::kRight;
  rctrl.joystick_y = 1.0F;
  proc.ProcessControllerButtonEvent(rctrl, 5010);
  ASSERT_EQ(backend.Scrolls().size(), 2u);
  EXPECT_DOUBLE_EQ(backend.Scrolls()[0].dy, -1.0);
  EXPECT_DOUBLE_EQ(backend.Scrolls()[1].dy, InputProcessor::kControllerScrollDetentScale);

  // 3. Left-stick navigation debounced (edge-triggered, no 90 Hz Ctrl+Arrow spam).
  backend.Clear();
  proc.SetInDisplayRegion(true);
  common::ControllerButton lctrl{};
  lctrl.active = true;
  lctrl.side_type = common::SideType::kLeft;
  lctrl.joystick_x = 0.95F;
  for (int i = 0; i < 5; ++i) {
    proc.ProcessControllerButtonEvent(lctrl, 6000 + i * 11);
  }
  ASSERT_EQ(backend.Keys().size(), 2u);  // Single KEY_RIGHT press + release (no Ctrl, no spam!)
  EXPECT_EQ(backend.Keys()[0].evdev_code, 106u);
  EXPECT_TRUE(backend.Keys()[0].down);
  EXPECT_EQ(backend.Keys()[1].evdev_code, 106u);
  EXPECT_FALSE(backend.Keys()[1].down);

  // Releasing stick back to neutral (< 0.4) re-arms next edge.
  lctrl.joystick_x = 0.0F;
  proc.ProcessControllerButtonEvent(lctrl, 6100);
  lctrl.joystick_y = 0.95F;
  proc.ProcessControllerButtonEvent(lctrl, 6120);
  ASSERT_EQ(backend.Keys().size(), 4u);
  EXPECT_EQ(backend.Keys()[2].evdev_code, 103u);  // KEY_UP
}

TEST(InputProcessorTest, HmdMotionHidesOsCursorImmediatelyAndMouseLostPreservesHeldKeys) {
  MockInputBackend backend;
  ASSERT_TRUE(backend.Initialize().ok());
  InputProcessor proc(&backend);

  std::vector<bool> show_cursor_events;
  proc.SetCallbacks(nullptr, nullptr, nullptr,
                    [&](bool show) { show_cursor_events.push_back(show); });

  // First HMD MotionEvent hides OS cursor immediately (no double-cursor ghosting from frame #1).
  MotionInputEvent m{};
  m.x_ratio = 0.5F;
  m.y_ratio = 0.5F;
  proc.ProcessMotionEvent(m, 1000);
  ASSERT_EQ(show_cursor_events.size(), 1u);
  EXPECT_FALSE(show_cursor_events[0]);

  // Subsequent motion does not spam redundant SetShowCursor(false) calls.
  proc.ProcessMotionEvent(m, 1020);
  EXPECT_EQ(show_cursor_events.size(), 1u);

  // Hold a Smart Type key while pointer stays idle > 1 s: TickMouseLostCheck restores OS cursor
  // visibility WITHOUT unexpectedly releasing the user's held key!
  common::InputDeviceEvent key_a{};
  key_a.SetDeviceTypeEnum(common::InputDeviceType::kKeyboardAndroid);
  key_a.keycode = 29;  // AKEYCODE_A -> evdev 30
  key_a.SetDown(true);
  proc.ProcessInputDeviceEvent(key_a, 1500);
  backend.Clear();

  proc.TickMouseLostCheck(2100);
  ASSERT_EQ(show_cursor_events.size(), 2u);
  EXPECT_TRUE(show_cursor_events[1]);
  EXPECT_TRUE(backend.Keys().empty());

  // Resuming HMD pointer hides OS cursor again.
  proc.ProcessMotionEvent(m, 2200);
  ASSERT_EQ(show_cursor_events.size(), 3u);
  EXPECT_FALSE(show_cursor_events[2]);
}

TEST(InputProcessorTest, NonFiniteAndExtremeFloatInputsGuardedWithoutUbOrPoisoning) {
  MockInputBackend backend;
  ASSERT_TRUE(backend.Initialize().ok());
  InputProcessor proc(&backend);

  const float kNaN = std::numeric_limits<float>::quiet_NaN();
  const float kInf = std::numeric_limits<float>::infinity();
  const double kDNaN = std::numeric_limits<double>::quiet_NaN();
  const double kDInf = std::numeric_limits<double>::infinity();

  // Display geometry guards non-finite dimensions safely.
  proc.SetActiveDisplayGeometry(kDNaN, kDInf, kDNaN, -10.0);
  proc.SetDisplayGeometries({
      DisplayGeometry{1u, kDNaN, 0.0, 1920.0, 1080.0, true},
      DisplayGeometry{2u, 0.0, 0.0, 1920.0, 1080.0, true},
  });

  // 1. Incoming MotionEvent with NaN / +Inf / -Inf must be dropped cleanly.
  MotionInputEvent bad_pos{};
  bad_pos.x_ratio = kNaN;
  bad_pos.y_ratio = 0.5F;
  proc.ProcessMotionEvent(bad_pos, 100);
  bad_pos.x_ratio = kInf;
  bad_pos.y_ratio = -kInf;
  proc.ProcessMotionEvent(bad_pos, 110);
  EXPECT_TRUE(backend.PointerMoves().empty());

  MotionInputEvent bad_scroll{};
  bad_scroll.subtype = 8u;
  bad_scroll.scroll_v = kNaN;
  proc.ProcessMotionEvent(bad_scroll, 120);
  bad_scroll.scroll_v = kInf;
  proc.ProcessMotionEvent(bad_scroll, 130);
  EXPECT_TRUE(backend.Scrolls().empty());

  // 2. Incoming InputDeviceEvent mouse scroll with NaN / Inf / 1e20f phase must not UB or inject.
  common::InputDeviceEvent bad_mouse_scroll{};
  bad_mouse_scroll.SetDeviceTypeEnum(common::InputDeviceType::kMouse);
  bad_mouse_scroll.keycode = 0;
  bad_mouse_scroll.abs_x = kNaN;
  bad_mouse_scroll.abs_y = 1.0F;
  proc.ProcessInputDeviceEvent(bad_mouse_scroll, 140);
  bad_mouse_scroll.abs_x = 1.0F;
  bad_mouse_scroll.abs_y = -kInf;
  bad_mouse_scroll.rel_z = kInf;
  bad_mouse_scroll.abs_z = 1e20F;
  proc.ProcessInputDeviceEvent(bad_mouse_scroll, 150);
  EXPECT_TRUE(backend.Scrolls().empty());

  // Extreme finite scroll (1e8) is clamped cleanly before reaching backends.
  bad_mouse_scroll.abs_x = 1e8F;
  bad_mouse_scroll.abs_y = -1e8F;
  bad_mouse_scroll.rel_z = 0.0F;
  bad_mouse_scroll.abs_z = 0.0F;
  proc.ProcessInputDeviceEvent(bad_mouse_scroll, 160);
  ASSERT_EQ(backend.Scrolls().size(), 1u);
  EXPECT_LE(std::abs(backend.Scrolls()[0].dx), 10000.0);
  EXPECT_LE(std::abs(backend.Scrolls()[0].dy), 10000.0);

  // 3. Controller joystick NaN / Inf / 1e8 must not inject unbounded scrolls or arrow spam.
  backend.Clear();
  proc.SetInDisplayRegion(true);
  common::ControllerButton bad_ctrl{};
  bad_ctrl.active = true;
  bad_ctrl.side_type = common::SideType::kRight;
  bad_ctrl.joystick_x = kNaN;
  bad_ctrl.joystick_y = kInf;
  proc.ProcessControllerButtonEvent(bad_ctrl, 170);
  EXPECT_TRUE(backend.Scrolls().empty());

  bad_ctrl.joystick_x = 1e8F;
  bad_ctrl.joystick_y = -1e8F;
  proc.ProcessControllerButtonEvent(bad_ctrl, 180);
  ASSERT_EQ(backend.Scrolls().size(), 1u);
  EXPECT_DOUBLE_EQ(backend.Scrolls()[0].dx, InputProcessor::kControllerScrollDetentScale);
  EXPECT_DOUBLE_EQ(backend.Scrolls()[0].dy, -InputProcessor::kControllerScrollDetentScale);

  // 4. Outgoing host mouse/scroll with NaN / Inf must be rejected without poisoning accumulators.
  std::vector<common::InputDeviceEvent> outgoing;
  proc.SetCallbacks([&](const common::InputDeviceEvent& ev) { outgoing.push_back(ev); }, nullptr,
                    nullptr, nullptr);
  proc.ActivateHmdControl();
  EXPECT_FALSE(proc.OnHostMouseDelta(kDNaN, 1.0, 10.0, 10.0, 200));
  EXPECT_FALSE(proc.OnHostScroll(kDInf, 0.0, false, 0, false, 210));
  EXPECT_TRUE(outgoing.empty());
  // Valid subsequent events still work cleanly!
  EXPECT_TRUE(proc.OnHostMouseDelta(5.0, 0.0, 15.0, 10.0, 220));
  ASSERT_EQ(outgoing.size(), 1u);
  EXPECT_FLOAT_EQ(outgoing[0].rel_x, 5.0F);

  // 5. Scroll step clamping helper defends against NaN, Inf, 1e8, -1e12, INT_MIN, and poisoning.
  double acc = kDNaN;
  EXPECT_EQ(detail::ConsumeClampedScrollSteps(&acc, kDNaN, 64), 0);
  EXPECT_DOUBLE_EQ(acc, 0.0);
  EXPECT_EQ(detail::ConsumeClampedScrollSteps(&acc, kDInf, 64), 0);
  EXPECT_DOUBLE_EQ(acc, 0.0);
  EXPECT_EQ(detail::ConsumeClampedScrollSteps(&acc, 1e8, 64), 64);
  EXPECT_EQ(detail::ConsumeClampedScrollSteps(&acc, -1e12, 64), -64);
  EXPECT_EQ(
      detail::ConsumeClampedScrollSteps(&acc, static_cast<double>(std::numeric_limits<int>::min()),
                                        64),
      -64);
  // Subsequent normal fractional scroll works unpoisoned!
  EXPECT_EQ(detail::ConsumeClampedScrollSteps(&acc, 1.5, 64), 1);
  EXPECT_NEAR(acc, 0.5, 1e-9);
  EXPECT_EQ(detail::ConsumeClampedScrollSteps(&acc, 0.5, 64), 1);
  EXPECT_NEAR(acc, 0.0, 1e-9);
}

}  // namespace
}  // namespace openpico::capture
