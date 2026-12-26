#include "openpico/capture/keymap.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <string>

#include "openpico/common/enums.h"

namespace openpico::capture {
namespace {

constexpr std::array<uint16_t, kMacVkTableSize> BuildMacVkToEvdevTable() noexcept {
  std::array<uint16_t, kMacVkTableSize> t{};
  // All 119 non-zero entries of psdc::InitializeUInputCode (WP-7 §6.5 Table A).
  t[0x00] = 30;   // A
  t[0x01] = 31;   // S
  t[0x02] = 32;   // D
  t[0x03] = 33;   // F
  t[0x04] = 35;   // H
  t[0x05] = 34;   // G
  t[0x06] = 44;   // Z
  t[0x07] = 45;   // X
  t[0x08] = 46;   // C
  t[0x09] = 47;   // V
  t[0x0A] = 86;   // 102nd
  t[0x0B] = 48;   // B
  t[0x0C] = 16;   // Q
  t[0x0D] = 17;   // W
  t[0x0E] = 18;   // E
  t[0x0F] = 19;   // R
  t[0x10] = 21;   // Y
  t[0x11] = 20;   // T
  t[0x12] = 2;    // 1
  t[0x13] = 3;    // 2
  t[0x14] = 4;    // 3
  t[0x15] = 5;    // 4
  t[0x16] = 7;    // 6
  t[0x17] = 6;    // 5
  t[0x18] = 13;   // =
  t[0x19] = 10;   // 9
  t[0x1A] = 8;    // 7
  t[0x1B] = 12;   // -
  t[0x1C] = 9;    // 8
  t[0x1D] = 11;   // 0
  t[0x1E] = 27;   // ]
  t[0x1F] = 24;   // O
  t[0x20] = 22;   // U
  t[0x21] = 26;   // [
  t[0x22] = 23;   // I
  t[0x23] = 25;   // P
  t[0x24] = 28;   // Enter
  t[0x25] = 38;   // L
  t[0x26] = 36;   // J
  t[0x27] = 40;   // '
  t[0x28] = 37;   // K
  t[0x29] = 39;   // ;
  t[0x2A] = 43;   // backslash
  t[0x2B] = 51;   // ,
  t[0x2C] = 53;   // /
  t[0x2D] = 49;   // N
  t[0x2E] = 50;   // M
  t[0x2F] = 52;   // .
  t[0x30] = 15;   // Tab
  t[0x31] = 57;   // Space
  t[0x32] = 41;   // Grave
  t[0x33] = 14;   // Backspace
  t[0x35] = 1;    // Esc
  t[0x36] = 126;  // RightMeta
  t[0x37] = 125;  // LeftMeta
  t[0x38] = 42;   // LeftShift
  t[0x39] = 58;   // CapsLock
  t[0x3A] = 56;   // LeftAlt
  t[0x3B] = 29;   // LeftCtrl
  t[0x3C] = 54;   // RightShift
  t[0x3D] = 100;  // RightAlt
  t[0x3E] = 97;   // RightCtrl
  t[0x3F] = 464;  // Fn
  t[0x40] = 187;  // F17
  t[0x41] = 83;   // KP.
  t[0x43] = 55;   // KP*
  t[0x45] = 78;   // KP+
  t[0x47] = 69;   // NumLock
  t[0x48] = 115;  // VolUp
  t[0x49] = 114;  // VolDown
  t[0x4A] = 113;  // Mute
  t[0x4B] = 98;   // KP/
  t[0x4C] = 96;   // KPEnter
  t[0x4E] = 74;   // KP-
  t[0x4F] = 188;  // F18
  t[0x50] = 189;  // F19
  t[0x51] = 117;  // KP=
  t[0x52] = 82;   // KP0
  t[0x53] = 79;   // KP1
  t[0x54] = 80;   // KP2
  t[0x55] = 81;   // KP3
  t[0x56] = 75;   // KP4
  t[0x57] = 76;   // KP5
  t[0x58] = 77;   // KP6
  t[0x59] = 71;   // KP7
  t[0x5A] = 190;  // F20
  t[0x5B] = 72;   // KP8
  t[0x5C] = 73;   // KP9
  t[0x5D] = 124;  // Yen
  t[0x5E] = 89;   // Ro
  t[0x5F] = 95;   // KPJPComma
  t[0x60] = 63;   // F5
  t[0x61] = 64;   // F6
  t[0x62] = 65;   // F7
  t[0x63] = 61;   // F3
  t[0x64] = 66;   // F8
  t[0x65] = 67;   // F9
  t[0x66] = 94;   // Muhenkan
  t[0x67] = 87;   // F11
  t[0x68] = 93;   // KatakanaHiragana
  t[0x69] = 183;  // F13
  t[0x6A] = 186;  // F16
  t[0x6B] = 184;  // F14
  t[0x6D] = 68;   // F10
  t[0x6F] = 88;   // F12
  t[0x71] = 185;  // F15
  t[0x72] = 138;  // Help
  t[0x73] = 102;  // Home
  t[0x74] = 104;  // PageUp
  t[0x75] = 111;  // Delete
  t[0x76] = 62;   // F4
  t[0x77] = 107;  // End
  t[0x78] = 60;   // F2
  t[0x79] = 109;  // PageDown
  t[0x7A] = 59;   // F1
  t[0x7B] = 105;  // Left
  t[0x7C] = 106;  // Right
  t[0x7D] = 108;  // Down
  t[0x7E] = 103;  // Up
  return t;
}

constexpr std::array<uint16_t, kAndroidKeyTableSize> BuildAndroidToMacVkTable() noexcept {
  std::array<uint16_t, kAndroidKeyTableSize> t{};
  t.fill(kUnmappedMacVk);
  // All 144 entries of Keyboard::MapFromAndroid / InitializeKeymap (WP-7 §6.5 Table B).
  t[7] = 0x1D;
  t[8] = 0x12;
  t[9] = 0x13;
  t[10] = 0x14;
  t[11] = 0x15;
  t[12] = 0x17;
  t[13] = 0x16;
  t[14] = 0x1A;
  t[15] = 0x1C;
  t[16] = 0x19;
  t[17] = 0x43;
  t[18] = 0x2A;
  t[19] = 0x7E;
  t[20] = 0x7D;
  t[21] = 0x7B;
  t[22] = 0x7C;
  t[24] = 0x6F;
  t[25] = 0x67;
  t[29] = 0x00;
  t[30] = 0x0B;
  t[31] = 0x08;
  t[32] = 0x02;
  t[33] = 0x0E;
  t[34] = 0x03;
  t[35] = 0x05;
  t[36] = 0x04;
  t[37] = 0x22;
  t[38] = 0x26;
  t[39] = 0x28;
  t[40] = 0x25;
  t[41] = 0x2E;
  t[42] = 0x2D;
  t[43] = 0x1F;
  t[44] = 0x23;
  t[45] = 0x0C;
  t[46] = 0x0F;
  t[47] = 0x01;
  t[48] = 0x11;
  t[49] = 0x20;
  t[50] = 0x09;
  t[51] = 0x0D;
  t[52] = 0x07;
  t[53] = 0x10;
  t[54] = 0x06;
  t[55] = 0x2B;
  t[56] = 0x2F;
  t[57] = 0x3A;
  t[58] = 0x3D;
  t[59] = 0x38;
  t[60] = 0x3C;
  t[61] = 0x30;
  t[62] = 0x31;
  t[66] = 0x24;
  t[67] = 0x33;
  t[68] = 0x32;
  t[69] = 0x1B;
  t[70] = 0x18;
  t[71] = 0x21;
  t[72] = 0x1E;
  t[73] = 0x2A;
  t[74] = 0x29;
  t[75] = 0x27;
  t[76] = 0x2C;
  t[77] = 0x21;
  t[81] = 0x18;
  t[83] = 0x61;
  t[84] = 0x76;
  t[85] = 0x64;
  t[87] = 0x65;
  t[88] = 0x62;
  t[89] = 0x62;
  t[90] = 0x65;
  t[91] = 0x4A;
  t[92] = 0x74;
  t[93] = 0x79;
  t[95] = 0x68;
  t[111] = 0x35;
  t[112] = 0x75;
  t[113] = 0x3B;
  t[114] = 0x3E;
  t[115] = 0x39;
  t[116] = 0x6B;
  t[117] = 0x37;
  t[118] = 0x36;
  t[119] = 0x3F;
  t[121] = 0x71;
  t[122] = 0x73;
  t[123] = 0x77;
  t[124] = 0x72;
  t[126] = 0x64;
  t[127] = 0x64;
  t[131] = 0x7A;
  t[132] = 0x78;
  t[133] = 0x63;
  t[134] = 0x76;
  t[135] = 0x60;
  t[136] = 0x61;
  t[137] = 0x62;
  t[138] = 0x64;
  t[139] = 0x65;
  t[140] = 0x6D;
  t[141] = 0x67;
  t[142] = 0x6F;
  t[143] = 0x47;
  t[144] = 0x52;
  t[145] = 0x53;
  t[146] = 0x54;
  t[147] = 0x55;
  t[148] = 0x56;
  t[149] = 0x57;
  t[150] = 0x58;
  t[151] = 0x59;
  t[152] = 0x5B;
  t[153] = 0x5C;
  t[154] = 0x4B;
  t[155] = 0x43;
  t[156] = 0x4E;
  t[157] = 0x45;
  t[158] = 0x41;
  t[159] = 0x5F;
  t[160] = 0x4C;
  t[161] = 0x51;
  t[164] = 0x6D;
  t[204] = 0x66;
  t[211] = 0x66;
  t[212] = 0x66;
  t[213] = 0x66;
  t[214] = 0x68;
  t[215] = 0x68;
  t[216] = 0x5D;
  t[217] = 0x5E;
  t[218] = 0x68;
  t[220] = 0x7A;
  t[221] = 0x78;
  t[259] = 0x72;
  t[318] = 0x69;
  t[326] = 0x69;
  t[327] = 0x6B;
  t[328] = 0x71;
  t[329] = 0x6A;
  t[330] = 0x40;
  t[331] = 0x4F;
  t[332] = 0x50;
  t[333] = 0x5A;
  return t;
}

constexpr std::array<uint16_t, kMacVkTableSize> kMacVkToEvdev = BuildMacVkToEvdevTable();
constexpr std::array<uint16_t, kAndroidKeyTableSize> kAndroidToMacVk = BuildAndroidToMacVkTable();

constexpr std::array<uint16_t, kAndroidKeyTableSize> BuildAndroidToEvdevTable() noexcept {
  std::array<uint16_t, kAndroidKeyTableSize> t{};
  for (size_t i = 0; i < kAndroidKeyTableSize; ++i) {
    const uint16_t mac_vk = kAndroidToMacVk[i];
    if (mac_vk != kUnmappedMacVk && mac_vk < kMacVkTableSize) {
      t[i] = kMacVkToEvdev[mac_vk];
    }
  }
  return t;
}

constexpr std::array<uint16_t, kAndroidKeyTableSize> kAndroidToEvdev = BuildAndroidToEvdevTable();

// Compile-time verification of exact WP-7 counts.
consteval size_t CountNonZeroMacVk() noexcept {
  size_t c = 0;
  for (const uint16_t v : kMacVkToEvdev) {
    if (v != 0u) ++c;
  }
  return c;
}

consteval size_t CountMappedAndroidMacVk() noexcept {
  size_t c = 0;
  for (const uint16_t v : kAndroidToMacVk) {
    if (v != kUnmappedMacVk) ++c;
  }
  return c;
}

consteval size_t CountMappedAndroidEvdev() noexcept {
  size_t c = 0;
  for (const uint16_t v : kAndroidToEvdev) {
    if (v != 0u) ++c;
  }
  return c;
}

static_assert(CountNonZeroMacVk() == kMacVkToEvdevEntryCount,
              "MacVK->evdev table must have exactly 119 non-zero entries");
static_assert(CountMappedAndroidMacVk() == kAndroidToMacVkEntryCount,
              "Android->MacVK table must have exactly 144 entries");
static_assert(CountMappedAndroidEvdev() == kAndroidToMacVkEntryCount,
              "Composed Android->evdev table must map all 144 entries");

template <size_t N>
std::optional<uint16_t> LookupOverride(const std::array<KeyPair, N>& table,
                                       int32_t android_keycode) noexcept {
  for (const auto& entry : table) {
    if (static_cast<int32_t>(entry.from) == android_keycode) {
      return entry.to;
    }
  }
  return std::nullopt;
}

}  // namespace

const std::array<uint16_t, kMacVkTableSize>& MacVkToEvdevTable() noexcept {
  return kMacVkToEvdev;
}

const std::array<uint16_t, kAndroidKeyTableSize>& AndroidToMacVkTable() noexcept {
  return kAndroidToMacVk;
}

const std::array<uint16_t, kAndroidKeyTableSize>& AndroidToEvdevTable() noexcept {
  return kAndroidToEvdev;
}

uint16_t MacVkToEvdev(uint16_t mac_vk) noexcept {
  if (mac_vk >= kMacVkTableSize) return kUnmappedEvdev;
  return kMacVkToEvdev[mac_vk];
}

std::optional<uint16_t> AndroidKeyToMacVk(int32_t android_keycode,
                                          KeyboardLayoutKind layout) noexcept {
  if (android_keycode < 0) return std::nullopt;
  if (layout == KeyboardLayoutKind::kJapanese) {
    if (const auto ov = LookupOverride(kJapaneseAndroidOverrides, android_keycode);
        ov.has_value()) {
      return ov;
    }
  } else if (layout == KeyboardLayoutKind::kGerman) {
    if (const auto ov = LookupOverride(kGermanAndroidOverrides, android_keycode); ov.has_value()) {
      return ov;
    }
  } else if (layout == KeyboardLayoutKind::kBritish) {
    if (const auto ov = LookupOverride(kBritishAndroidOverrides, android_keycode); ov.has_value()) {
      return ov;
    }
  }
  const auto idx = static_cast<size_t>(android_keycode);
  if (idx >= kAndroidKeyTableSize) return std::nullopt;
  const uint16_t vk = kAndroidToMacVk[idx];
  if (vk == kUnmappedMacVk) return std::nullopt;
  return vk;
}

uint16_t AndroidKeyToEvdev(int32_t android_keycode, KeyboardLayoutKind layout) noexcept {
  if (android_keycode < 0) return kUnmappedEvdev;
  // Direct Linux evdev overrides fixing macOS-VK intermediary mismatches (Insert/ScrollLock/
  // Break/SysRq/Menu).
  switch (android_keycode) {
    case 82:   // AKEYCODE_MENU -> KEY_COMPOSE
      return 127;
    case 116:  // AKEYCODE_SCROLL_LOCK -> KEY_SCROLLLOCK
      return 70;
    case 120:  // AKEYCODE_SYSRQ -> KEY_SYSRQ
      return 99;
    case 121:  // AKEYCODE_BREAK -> KEY_PAUSE
      return 119;
    case 124:  // AKEYCODE_INSERT -> KEY_INSERT
      return 110;
    default:
      break;
  }
  if (layout == KeyboardLayoutKind::kDefault) {
    const auto idx = static_cast<size_t>(android_keycode);
    return idx < kAndroidKeyTableSize ? kAndroidToEvdev[idx] : kUnmappedEvdev;
  }
  const auto mac_vk = AndroidKeyToMacVk(android_keycode, layout);
  if (!mac_vk.has_value()) return kUnmappedEvdev;
  return MacVkToEvdev(*mac_vk);
}

EvdevKeyAction AndroidKeyToLinuxEvdevAction(int32_t android_keycode,
                                            KeyboardLayoutKind layout) noexcept {
  if (android_keycode < 0) return {};
  // Shifted ASCII punctuation synthesis on US default layout (avoids macOS JIS quirks where
  // AKEYCODE_AT/POUND/PLUS mapped to '[', '\', '=').
  if (layout == KeyboardLayoutKind::kDefault) {
    switch (android_keycode) {
      case 77:  // AKEYCODE_AT ('@') -> Shift + KEY_2 (3)
        return EvdevKeyAction{3u, true};
      case 18:  // AKEYCODE_POUND ('#') -> Shift + KEY_3 (4)
        return EvdevKeyAction{4u, true};
      case 81:  // AKEYCODE_PLUS ('+') -> Shift + KEY_EQUAL (13)
        return EvdevKeyAction{13u, true};
      default:
        break;
    }
  }
  return EvdevKeyAction{AndroidKeyToEvdev(android_keycode, layout), false};
}

bool IsAndroidMediaKey(int32_t android_keycode) noexcept {
  return std::ranges::find(kAndroidMediaKeys, android_keycode) != kAndroidMediaKeys.end();
}

uint16_t AndroidMediaKeyToEvdev(int32_t android_keycode) noexcept {
  // Standard Linux <linux/input-event-codes.h> media keys.
  switch (android_keycode) {
    case 24:
      return 115;  // KEY_VOLUMEUP
    case 25:
      return 114;  // KEY_VOLUMEDOWN
    case 83:
      return 204;  // KEY_DASHBOARD / Launchpad
    case 84:
      return 217;  // KEY_SEARCH / Spotlight
    case 85:
      return 164;  // KEY_PLAYPAUSE
    case 87:
      return 163;  // KEY_NEXTSONG
    case 88:
      return 165;  // KEY_PREVIOUSSONG
    case 89:
      return 168;  // KEY_REWIND
    case 90:
      return 208;  // KEY_FASTFORWARD
    case 126:
      return 207;  // KEY_PLAY
    case 127:
      return 201;  // KEY_PAUSECD
    case 164:
      return 113;  // KEY_MUTE
    case 220:
      return 224;  // KEY_BRIGHTNESSDOWN
    case 221:
      return 225;  // KEY_BRIGHTNESSUP
    default:
      return kUnmappedEvdev;
  }
}

uint16_t ApplyFnTranslationEvdev(uint16_t evdev_code) noexcept {
  switch (evdev_code) {
    case 14:   // KEY_BACKSPACE -> KEY_DELETE
      return 111;
    case 103:  // KEY_UP -> KEY_PAGEUP
      return 104;
    case 108:  // KEY_DOWN -> KEY_PAGEDOWN
      return 109;
    case 105:  // KEY_LEFT -> KEY_HOME
      return 102;
    case 106:  // KEY_RIGHT -> KEY_END
      return 107;
    case 28:   // KEY_ENTER -> KEY_KPENTER
      return 96;
    default:
      return evdev_code;
  }
}

KeyboardLayoutKind DetectKeyboardLayout(std::string_view layout_name) noexcept {
  if (layout_name.find("apan") != std::string_view::npos ||
      layout_name.find("Kotoeri") != std::string_view::npos || layout_name == "jp" ||
      layout_name.starts_with("jp+") || layout_name.starts_with("jp(")) {
    return KeyboardLayoutKind::kJapanese;
  }
  if (layout_name.find("keylayout.German") != std::string_view::npos ||
      layout_name.find("German") != std::string_view::npos || layout_name == "de" ||
      layout_name.starts_with("de+") || layout_name.starts_with("de(")) {
    return KeyboardLayoutKind::kGerman;
  }
  if (layout_name.find("keylayout.British") != std::string_view::npos ||
      layout_name.find("British") != std::string_view::npos || layout_name == "gb" ||
      layout_name.starts_with("gb+") || layout_name.starts_with("gb(")) {
    return KeyboardLayoutKind::kBritish;
  }
  return KeyboardLayoutKind::kDefault;
}

void NormalizeOutgoingKeyboardEvent(common::InputDeviceEvent& event) noexcept {
  if (event.DeviceTypeEnum() != common::InputDeviceType::kKeyboardUInput) {
    return;
  }
  if (event.keycode >= static_cast<int32_t>(kNumpadNormalizeStartEvdev) &&
      event.keycode <= static_cast<int32_t>(kNumpadNormalizeEndEvdev)) {
    const auto idx = static_cast<size_t>(event.keycode) - kNumpadNormalizeStartEvdev;
    event.keycode = static_cast<int32_t>(kNumpadNormalizeTable[idx]);
  }
}

}  // namespace openpico::capture
