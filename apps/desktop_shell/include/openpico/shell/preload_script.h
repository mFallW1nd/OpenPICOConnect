#pragma once

#include <string>
#include <string_view>

namespace openpico::shell {

struct PreloadConfig {
  std::string region = "cn";
  std::string build_flavor = "main";
  std::string platform = "linux";
  bool has_custom_titlebar = false;
};

// Returns true when the desktop compositor supports frameless custom chrome and
// OPENPICO_NATIVE_DECORATIONS is not set to "1" (preventing double titlebars).
[[nodiscard]] bool ShouldUseCustomTitlebar(bool screen_composited,
                                           const char* native_decorations_env) noexcept;

// Builds the document-start JS preload script injected into WebKitGTK-4.1.
// Exposes:
//   - window.apis (111 upstream properties + ipcRendererSend helper)
//   - window.openpicoLinux (Linux-native extension methods + window chrome helpers)
//   - window.__OPENPICO_LINUX__ ({ hasCustomTitlebar, startWindowDrag })
//   - window.__openpicoResolve(id, ok, jsonPayload)
//   - window.__openpicoEmit(channel, jsonArgs)
//   - window.__openpicoLinuxEmit(eventName, jsonPayload)
[[nodiscard]] std::string BuildPreloadScript(const PreloadConfig& config = {});

}  // namespace openpico::shell
