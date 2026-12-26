#pragma once

#include <string>
#include <string_view>

namespace openpico::shell {

struct TrayMenuStrings {
  std::string show_hide;
  std::string status;
  std::string disconnect;
  std::string quit;
};

[[nodiscard]] inline bool IsChineseLocale(std::string_view locale) noexcept {
  return locale.starts_with("zh") || locale.starts_with("ZH");
}

[[nodiscard]] inline TrayMenuStrings FormatTrayMenuStrings(std::string_view locale,
                                                           bool connected,
                                                           bool is_usb,
                                                           std::string_view device_name) {
  TrayMenuStrings out;
  if (IsChineseLocale(locale)) {
    out.show_hide = "显示 / 隐藏 OpenPICOConnect";
    if (connected) {
      out.status = std::string("状态：已连接（") + (is_usb ? "USB" : "Wi-Fi") + "）";
      if (!device_name.empty()) {
        out.status += " - ";
        out.status += device_name;
      }
    } else {
      out.status = "状态：未连接";
    }
    out.disconnect = "断开一体机连接";
    out.quit = "退出";
    return out;
  }

  out.show_hide = "Show / Hide OpenPICOConnect";
  if (connected) {
    out.status = std::string("Status: Connected (") + (is_usb ? "USB" : "Wi-Fi") + ")";
    if (!device_name.empty()) {
      out.status += " - ";
      out.status += device_name;
    }
  } else {
    out.status = "Status: Disconnected";
  }
  out.disconnect = "Disconnect Headset";
  out.quit = "Quit";
  return out;
}

}  // namespace openpico::shell
