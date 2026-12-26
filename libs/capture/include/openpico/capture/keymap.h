#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

#include "openpico/common/models.h"

namespace openpico::capture {

// Magic anti-echo tag used on injected input events and virtual display vendorID (WP-7 §6.1).
inline constexpr uint32_t kAntiEchoTag = 0x91C0u;

// Keyboard layout override families matching Keyboard::RefreshJapaneseLayout (WP-7 §6.5 Table C).
enum class KeyboardLayoutKind : uint8_t {
  kDefault = 0,
  kJapanese = 1,
  kGerman = 2,
  kBritish = 3,
};

inline constexpr size_t kMacVkTableSize = 128;
inline constexpr size_t kAndroidKeyTableSize = 400;
inline constexpr uint16_t kUnmappedMacVk = 0xFFFFu;
inline constexpr uint16_t kUnmappedEvdev = 0u;

// Exact counts verified in WP-7 §6.5 (re-verified #47/#49) + Linux media key expansion.
inline constexpr size_t kMacVkToEvdevEntryCount = 119;
inline constexpr size_t kAndroidToMacVkEntryCount = 144;
inline constexpr size_t kAndroidMediaKeyCount = 14;
inline constexpr size_t kJapaneseOverrideCount = 14;
inline constexpr size_t kGermanOverrideCount = 6;
inline constexpr size_t kBritishOverrideCount = 1;
inline constexpr size_t kNumpadNormalizeStartEvdev = 0x47;  // 71 = KEY_KP7
inline constexpr size_t kNumpadNormalizeEndEvdev = 0x52;    // 82 = KEY_KP0

// All 119 non-zero entries of psdc::InitializeUInputCode (macVK -> Linux evdev).
[[nodiscard]] const std::array<uint16_t, kMacVkTableSize>& MacVkToEvdevTable() noexcept;

// All 144 entries of Keyboard::MapFromAndroid / InitializeKeymap (AKEYCODE -> macVK, 0xFFFF=none).
[[nodiscard]] const std::array<uint16_t, kAndroidKeyTableSize>& AndroidToMacVkTable() noexcept;

// All 144 composed direct AKEYCODE -> Linux evdev mappings (0 = unmapped).
[[nodiscard]] const std::array<uint16_t, kAndroidKeyTableSize>& AndroidToEvdevTable() noexcept;

// Android media keys mapped to Linux media evdev codes (10 WP-7 + Rewind/FF/Play/Pause).
inline constexpr std::array<int32_t, kAndroidMediaKeyCount> kAndroidMediaKeys = {
    24, 25, 83, 84, 85, 87, 88, 89, 90, 126, 127, 164, 220, 221,
};

// Outgoing numpad normalization g_6e088 for evdev 0x47..0x52 (71..82).
inline constexpr std::array<uint16_t, 12> kNumpadNormalizeTable = {
    8, 9, 10, 74, 5, 6, 7, 78, 2, 3, 4, 11,
};

// All 12 F1..F12 macOS virtual keycodes (kFunctionKeys).
inline constexpr std::array<uint16_t, 12> kFunctionMacVkKeys = {
    0x7A, 0x78, 0x63, 0x76, 0x60, 0x61, 0x62, 0x64, 0x65, 0x6D, 0x67, 0x6F,
};

// 6 Fn+key translation pairs (kFnTransKey: macVK -> macVK).
struct KeyPair {
  uint16_t from;
  uint16_t to;
};

inline constexpr std::array<KeyPair, 6> kFnTransMacVkPairs = {{
    {0x33, 0x75},  // Backspace -> Forward Delete
    {0x7E, 0x74},  // Up -> PageUp
    {0x7D, 0x79},  // Down -> PageDown
    {0x7B, 0x73},  // Left -> Home
    {0x7C, 0x77},  // Right -> End
    {0x24, 0x4C},  // Return -> KP_Enter
}};

// Layout-specific Android override pairs (AKEYCODE -> macVK, WP-7 §6.5 Table C).
inline constexpr std::array<KeyPair, kJapaneseOverrideCount> kJapaneseAndroidOverrides = {{
    {53, 0x10},
    {54, 0x06},
    {68, 0x32},
    {69, 0x1B},
    {70, 0x18},
    {71, 0x21},
    {72, 0x1E},
    {73, 0x2A},
    {74, 0x29},
    {75, 0x27},
    {76, 0x2C},
    {216, 0x5D},
    {217, 0x5E},
    {279, 0x5E},
}};

inline constexpr std::array<KeyPair, kGermanOverrideCount> kGermanAndroidOverrides = {{
    {53, 0x06},  // Y -> Z
    {54, 0x10},  // Z -> Y
    {68, 0x0A},
    {69, 0x2C},
    {76, 0x1B},
    {81, 0x32},
}};

inline constexpr std::array<KeyPair, kBritishOverrideCount> kBritishAndroidOverrides = {{
    {81, 0x0A},
}};

// Lookup helpers.
struct EvdevKeyAction {
  uint16_t evdev_code = kUnmappedEvdev;
  bool needs_shift = false;

  friend bool operator==(const EvdevKeyAction&, const EvdevKeyAction&) noexcept = default;
};

[[nodiscard]] uint16_t MacVkToEvdev(uint16_t mac_vk) noexcept;
[[nodiscard]] std::optional<uint16_t> AndroidKeyToMacVk(
    int32_t android_keycode, KeyboardLayoutKind layout = KeyboardLayoutKind::kDefault) noexcept;
[[nodiscard]] uint16_t AndroidKeyToEvdev(
    int32_t android_keycode, KeyboardLayoutKind layout = KeyboardLayoutKind::kDefault) noexcept;
[[nodiscard]] EvdevKeyAction AndroidKeyToLinuxEvdevAction(
    int32_t android_keycode, KeyboardLayoutKind layout = KeyboardLayoutKind::kDefault) noexcept;
[[nodiscard]] bool IsAndroidMediaKey(int32_t android_keycode) noexcept;
[[nodiscard]] uint16_t AndroidMediaKeyToEvdev(int32_t android_keycode) noexcept;
[[nodiscard]] uint16_t ApplyFnTranslationEvdev(uint16_t evdev_code) noexcept;

// Detects layout family from XKB / TIS layout identifier string.
[[nodiscard]] KeyboardLayoutKind DetectKeyboardLayout(std::string_view layout_name) noexcept;

// Normalizes outgoing PC->HMD keyboard events (type==kKeyboardUInput, evdev 0x47..0x52 -> g_6e088).
void NormalizeOutgoingKeyboardEvent(common::InputDeviceEvent& event) noexcept;

}  // namespace openpico::capture
