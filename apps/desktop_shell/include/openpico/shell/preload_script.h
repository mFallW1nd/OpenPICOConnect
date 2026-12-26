#pragma once

#include <string>
#include <string_view>

namespace openpico::shell {

struct PreloadConfig {
  std::string region = "cn";
  std::string build_flavor = "main";
  std::string platform = "linux";
};

// Builds the document-start JS preload script injected into WebKitGTK-4.1.
// Exposes:
//   - window.apis (exact 111 properties: 6 helpers, 20 invoke, 47 send, 38 track-* no-ops)
//   - window.openpicoLinux (12 optional Linux-native extension methods)
//   - window.__openpicoResolve(id, ok, jsonPayload)
//   - window.__openpicoEmit(channel, jsonArgs)
//   - window.__openpicoLinuxEmit(eventName, jsonPayload)
[[nodiscard]] std::string BuildPreloadScript(const PreloadConfig& config = {});

}  // namespace openpico::shell
