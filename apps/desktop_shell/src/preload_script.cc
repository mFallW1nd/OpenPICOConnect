#include "openpico/shell/preload_script.h"

#include <nlohmann/json.hpp>
#include <sstream>

#include "openpico/shell/ipc_channels.h"

namespace openpico::shell {

bool ShouldUseCustomTitlebar(bool screen_composited,
                             const char* native_decorations_env) noexcept {
  if (!screen_composited) {
    return false;
  }
  if (native_decorations_env != nullptr &&
      std::string_view(native_decorations_env) == "1") {
    return false;
  }
  return true;
}

std::string BuildPreloadScript(const PreloadConfig& config) {
  std::ostringstream js;
  js << "(() => {\n"
     << "  'use strict';\n"
     << "  if (window.apis && window.__openpicoResolve) { return; }\n"
     << "  const REGION = " << nlohmann::json(config.region).dump() << ";\n"
     << "  const BUILD_FLAVOR = " << nlohmann::json(config.build_flavor).dump() << ";\n"
     << "  const PLATFORM = " << nlohmann::json(config.platform).dump() << ";\n"
     << "  const HAS_CUSTOM_TITLEBAR = " << (config.has_custom_titlebar ? "true" : "false")
     << ";\n"
     << "  const HANDLER_NAME = " << nlohmann::json(kScriptMessageHandlerName).dump() << ";\n"
     << "  const pending = new Map();\n"
     << "  const listeners = new Map();\n"
     << "  const linuxListeners = new Map();\n"
     << "  let nextReqId = 1;\n\n"
     << "  function postNative(payload) {\n"
     << "    const wk = window.webkit && window.webkit.messageHandlers;\n"
     << "    if (!wk || !wk[HANDLER_NAME]) {\n"
     << "      throw new Error('OpenPICOConnect native IPC bridge unavailable');\n"
     << "    }\n"
     << "    wk[HANDLER_NAME].postMessage(payload);\n"
     << "  }\n\n"
     << "  function invokeNative(kind, channel, args) {\n"
     << "    return new Promise((resolve, reject) => {\n"
     << "      const id = nextReqId++;\n"
     << "      pending.set(id, { resolve, reject });\n"
     << "      try {\n"
     << "        postNative({ kind, id, channel, args: Array.from(args) });\n"
     << "      } catch (err) {\n"
     << "        pending.delete(id);\n"
     << "        reject(err);\n"
     << "      }\n"
     << "    });\n"
     << "  }\n\n"
     << "  function sendNative(channel, args) {\n"
     << "    try {\n"
     << "      postNative({ kind: 'send', id: 0, channel, args: Array.from(args) });\n"
     << "    } catch (err) {\n"
     << "      console.error('[openpico-ipc] send failed:', channel, err);\n"
     << "    }\n"
     << "  }\n\n"
     << "  window.__openpicoResolve = (id, ok, jsonPayload) => {\n"
     << "    const entry = pending.get(id);\n"
     << "    if (!entry) { return; }\n"
     << "    pending.delete(id);\n"
     << "    let parsed;\n"
     << "    try {\n"
     << "      parsed = (jsonPayload === '' || jsonPayload === 'undefined')\n"
     << "        ? undefined\n"
     << "        : JSON.parse(jsonPayload);\n"
     << "    } catch (_e) {\n"
     << "      parsed = jsonPayload;\n"
     << "    }\n"
     << "    if (ok) {\n"
     << "      entry.resolve(parsed);\n"
     << "    } else {\n"
     << "      entry.reject(new Error(typeof parsed === 'string' ? parsed : 'IPC invoke error'));\n"
     << "    }\n"
     << "  };\n\n"
     << "  window.__openpicoEmit = (channel, jsonArgs) => {\n"
     << "    const set = listeners.get(channel);\n"
     << "    if (!set || set.size === 0) { return; }\n"
     << "    let args = [];\n"
     << "    try {\n"
     << "      const decoded = JSON.parse(jsonArgs);\n"
     << "      args = Array.isArray(decoded) ? decoded : [decoded];\n"
     << "    } catch (_e) {\n"
     << "      args = [jsonArgs];\n"
     << "    }\n"
     << "    for (const cb of Array.from(set)) {\n"
     << "      try { cb(...args); } catch (err) {\n"
     << "        console.error('[openpico-ipc] listener:', err);\n"
     << "      }\n"
     << "    }\n"
     << "  };\n\n"
     << "  window.__openpicoLinuxEmit = (eventName, jsonPayload) => {\n"
     << "    const set = linuxListeners.get(eventName);\n"
     << "    if (!set || set.size === 0) { return; }\n"
     << "    let payload;\n"
     << "    try { payload = JSON.parse(jsonPayload); } catch (_e) { payload = jsonPayload; }\n"
     << "    for (const cb of Array.from(set)) {\n"
     << "      try { cb(payload); } catch (err) { console.error('[openpico-linux]:', err); }\n"
     << "    }\n"
     << "  };\n\n"
     << "  function subscribeLinux(eventName, cb) {\n"
     << "    let set = linuxListeners.get(eventName);\n"
     << "    if (!set) { set = new Set(); linuxListeners.set(eventName, set); }\n"
     << "    set.add(cb);\n"
     << "    return () => { set.delete(cb); };\n"
     << "  }\n\n"
     << "  const apis = {\n"
     << "    region: () => REGION,\n"
     << "    buildFlavor: () => BUILD_FLAVOR,\n"
     << "    platform: () => PLATFORM,\n"
     << "    setTimeoutTimers: (cb, ms) => { window.setTimeout(cb, ms); },\n"
     << "    removeIpcListeners: (channel) => { listeners.delete(channel); },\n"
     << "    ipcRendererOn: (channel, cb) => {\n"
     << "      let set = listeners.get(channel);\n"
     << "      if (!set) { set = new Set(); listeners.set(channel, set); }\n"
     << "      set.add(cb);\n"
     << "    },\n";

  // 20 invoke RPCs.
  for (const auto& entry : kInvokeChannels) {
    js << "    " << entry.js_method << ": (...args) => invokeNative('invoke', "
       << nlohmann::json(entry.ipc_channel).dump() << ", args),\n";
  }

  // 47 functional send channels (showUpgradeModal preserves async wrapper per WP-9).
  for (const auto& entry : kFunctionalSendChannels) {
    if (entry.js_method == "showUpgradeModal") {
      js << "    showUpgradeModal: async (...args) => { sendNative('show-upgrade-modal', args); }"
         << ",\n";
    } else {
      js << "    " << entry.js_method << ": (...args) => { sendNative("
         << nlohmann::json(entry.ipc_channel).dump() << ", args); },\n";
    }
  }

  // 38 telemetry send channels: zero-roundtrip no-ops for open-source Linux privacy.
  for (const auto& entry : kTelemetrySendChannels) {
    js << "    " << entry.js_method << ": () => {},\n";
  }

  js << "  };\n\n"
     << "  const openpicoLinux = {\n";
  for (const auto& entry : kLinuxExtensionInvokeChannels) {
    js << "    " << entry.js_method << ": (...args) => invokeNative('linuxInvoke', "
       << nlohmann::json(entry.ipc_channel).dump() << ", args),\n";
  }
  js << "    hasCustomTitlebar: HAS_CUSTOM_TITLEBAR,\n"
     << "    startWindowDrag: () => { sendNative('window-start-drag', []); },\n"
     << "    setThemeBackground: (theme) => { sendNative('set-theme-background', [theme]); },\n"
     << "    ipcRendererSend: (channel, ...args) => { sendNative(channel, args); },\n"
     << "    onDevicesUpdated: (cb) => subscribeLinux('devices-updated', cb),\n"
     << "    onDisplaysUpdated: (cb) => subscribeLinux('displays-updated', cb),\n"
     << "  };\n\n"
     << "  const linuxWindowBridge = {\n"
     << "    hasCustomTitlebar: HAS_CUSTOM_TITLEBAR,\n"
     << "    startWindowDrag: () => { sendNative('window-start-drag', []); },\n"
     << "    setThemeBackground: (theme) => { sendNative('set-theme-background', [theme]); },\n"
     << "    getOptimalConfig: () => invokeNative('linuxInvoke', 'linux:get-optimal-config', []),\n"
     << "    applyOptimalConfig: () => "
     << "invokeNative('linuxInvoke', 'linux:apply-optimal-config', []),\n"
     << "    getLinuxCapabilities: () => "
     << "invokeNative('linuxInvoke', 'linux:get-capabilities', []),\n"
     << "    installSteamvrDriver: () => "
     << "invokeNative('linuxInvoke', 'linux:install-steamvr-driver', []),\n"
     << "    uninstallSteamvrDriver: () => "
     << "invokeNative('linuxInvoke', 'linux:uninstall-steamvr-driver', []),\n"
     << "    probeDpvr: () => invokeNative('linuxInvoke', 'linux:probe-dpvr', []),\n"
     << "  };\n\n"
     << "  Object.defineProperty(window, 'apis', {\n"
     << "    value: Object.freeze(apis),\n"
     << "    writable: false,\n"
     << "    configurable: false,\n"
     << "  });\n"
     << "  Object.defineProperty(window, 'openpicoLinux', {\n"
     << "    value: Object.freeze(openpicoLinux),\n"
     << "    writable: false,\n"
     << "    configurable: false,\n"
     << "  });\n"
     << "  Object.defineProperty(window, '__OPENPICO_LINUX__', {\n"
     << "    value: Object.freeze(linuxWindowBridge),\n"
     << "    writable: false,\n"
     << "    configurable: false,\n"
     << "  });\n"
     << "})();\n";

  return js.str();
}

}  // namespace openpico::shell
