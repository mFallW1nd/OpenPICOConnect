#pragma once

#include <array>
#include <cstdint>
#include <string_view>

namespace openpico::shell {

inline constexpr std::string_view kAppVersion = "20.6.7";
inline constexpr std::string_view kProjectVersion = "1.0.0";
inline constexpr int32_t kAppVersionCode = 10;

inline constexpr std::string_view kProtocolScheme = "openpico";
inline constexpr std::string_view kProtocolHost = "app";
inline constexpr std::string_view kGtkAppId = "org.openpicoconnect.App";
inline constexpr std::string_view kScriptMessageHandlerName = "openpicoIpc";

inline constexpr int kMainWindowWidth = 990;
inline constexpr int kMainWindowHeight = 600;
inline constexpr int kOffscreenWindowWidth = 880;
inline constexpr int kOffscreenWindowHeight = 600;

struct ChannelBinding {
  std::string_view js_method;
  std::string_view ipc_channel;
};

// Exact 6 runtime helper properties on window.apis (WP-9 / contract.ts).
inline constexpr std::array<std::string_view, 6> kHelperMethods = {
    "region",
    "buildFlavor",
    "platform",
    "setTimeoutTimers",
    "removeIpcListeners",
    "ipcRendererOn",
};

// Exact 20 ipcRenderer.invoke RPC bindings on window.apis.
inline constexpr std::array<ChannelBinding, 20> kInvokeChannels = {{
    {"getLanguage", "get-language"},
    {"getAppVersion", "get-app-version"},
    {"getFeedbackGroupLink", "get-feedback-group-link"},
    {"getFirstInstallFlag", "get-first-install-flag"},
    {"getIfOpenBySystem", "get-if-open-by-system"},
    {"checkSiteStatus", "check-site-status"},
    {"getLoginStatus", "get-login-status"},
    {"applyDpvrCloudSetting", "apply-dpvr-cloud-setting"},
    {"exportPcLogs", "export-pc-logs"},
    {"getDetectResults", "get-detect-results"},
    {"getLocalGpuModel", "get-local-gpu-model"},
    {"getLocalCpuModel", "get-local-cpu-model"},
    {"getCurrentWiredNetworkFlag", "get-current-wired-network-flag"},
    {"getPerfPanelState", "get-perf-panel-state"},
    {"getDiscoveryMode", "get-discovery-mode"},
    {"updateXrRuntime", "update-xr-runtime"},
    {"checkFtStatus", "check-ft-status"},
    {"checkStreamingStatus", "check-streaming-status"},
    {"detectSteamvrProcess", "detect-steamvr-process"},
    {"checkAppUpdate", "desktop-artifact-update-check"},
}};

// Exact 47 functional ipcRenderer.send bindings on window.apis.
inline constexpr std::array<ChannelBinding, 47> kFunctionalSendChannels = {{
    // A. App Lifecycle, Window & Navigation (11)
    {"openExternalLink", "open-external-link"},
    {"notifyRendererReady", "renderer-ready"},
    {"closeAppCheck", "close-app-check"},
    {"closeAppToTray", "close-app-to-tray"},
    {"closeApp", "close-app"},
    {"appMinimize", "app-minimize"},
    {"saveRateInfo", "save-rate-info"},
    {"setCurrentPage", "set-current-page"},
    {"onPageScroll", "on-page-scroll"},
    {"setCurrentOverlayPage", "set-current-overlay-page"},
    {"updateGameEnvState", "update-game-env-state"},
    // B. Account, Login & Guest Mode (4)
    {"login", "login"},
    {"updateGuestMode", "update-guest-mode"},
    {"checkAccountInfo", "check-account-info"},
    {"accountLogout", "account-logout"},
    // C. Environment Diagnostics, Service & Permissions (10)
    {"saveDetectResults", "save-detect-results"},
    {"startHardwareDetect", "start-hardware-detect"},
    {"startSteamvrDetect", "start-steamvr-detect"},
    {"startSoftwareDetect", "start-software-detect"},
    {"startPermissionDetect", "start-permission-detect"},
    {"reinstallService", "reinstall-service"},
    {"askForScreenPermission", "ask-for-screen-permission"},
    {"askForAccessibilityPermission", "ask-for-accessibility-permission"},
    {"askForMicrophonePermission", "ask-for-microphone-permission"},
    {"selectSteamvrPath", "select-steamvr-path"},
    // D. Connection, Discovery & Streaming Runtime (7)
    {"startConnecting", "start-connecting"},
    {"stopConnecting", "stop-connecting"},
    {"sendWirelessConnectConfirmResult", "wireless-connect-confirm-result"},
    {"saveDiscoveryMode", "save-discovery-mode"},
    {"showDiscoveryModeModel", "show-discovery-mode-modal"},
    {"updatePerfPanelState", "update-perf-panel-state"},
    {"logRendererStreamingPayload", "log-renderer-streaming-payload"},
    // E. Settings Persistence & SteamVR Control (7)
    {"getSettingsState", "get-settings-state"},
    {"updateSettings", "update-settings"},
    {"updateMultiSettings", "update-multi-settings"},
    {"updateAutoConnectSetting", "update-auto-connect-setting"},
    {"changeLanguage", "change-language"},
    {"updateLoginItemSettings", "update-login-item-settings"},
    {"restartSteamVR", "restart-steamvr"},
    // F. Auto-Update & Support Feedback (5)
    {"showUpgradeModal", "show-upgrade-modal"},
    {"downloadLatestRelease", "download-latest-release"},
    {"installLatestRelease", "install-latest-release"},
    {"redownloadLatestRelease", "redownload-latest-release"},
    {"submitFeedback", "submit-feedback"},
    // G. Offscreen VR Overlay (3)
    {"updateDevicePose", "update-device-pose"},
    {"getBoneSettingsState", "get-bone-settings-state"},
    {"updateBoneSettings", "update-bone-settings"},
}};

// Exact 38 telemetry ipcRenderer.send bindings (no-op in OpenPICOConnect Linux).
inline constexpr std::array<ChannelBinding, 38> kTelemetrySendChannels = {{
    {"trackEnterSettingsEvent", "track-enter-settings-event"},
    {"trackLeaveSettingsEvent", "track-leave-settings-event"},
    {"trackEnterSupportEvent", "track-enter-support-event"},
    {"trackEnterFeedbackEvent", "track-enter-feedback-event"},
    {"trackEnterRateEvent", "track-enter-rate-event"},
    {"trackSubmitRateEvent", "track-submit-rate-event"},
    {"trackShowCloseMethodPopupEvent", "track-show-close-method-popup-event"},
    {"trackClickCloseMethodPopupEvent", "track-click-close-method-popup-event"},
    {"trackCloseConfirmPopupEvent", "track-close-confirm-popup-event"},
    {"trackClickSupportEvent", "track-click-support-event"},
    {"trackSubmitFeedbackEvent", "track-submit-feedback-event"},
    {"trackEnterDetectionEvent", "track-enter-detection-event"},
    {"trackDetectOperationEvent", "track-detect-operation-event"},
    {"trackClickStartLinkEvent", "track-click-start-link-event"},
    {"trackEnterConnectingEvent", "track-enter-connecting-event"},
    {"trackLeaveConnectingEvent", "track-leave-connecting-event"},
    {"trackStartConnectingEvent", "track-start-connecting-event"},
    {"trackStopConnectingEvent", "track-stop-connecting-event"},
    {"trackCompleteDetectionEvent", "track-complete-detection-event"},
    {"trackClickSteamLinkEvent", "track-click-steam-link-event"},
    {"trackShowDiscoveryModePopupEvent", "track-show-discovery-mode-popup-event"},
    {"trackStayDiscoveryModePopupEvent", "track-stay-discovery-mode-popup-event"},
    {"trackModifySettingsEvent", "track-modify-settings-event"},
    {"trackEnterSettingsTabEvent", "track-enter-settings-tab-event"},
    {"trackLeaveSettingsTabEvent", "track-leave-settings-tab-event"},
    {"trackUpgradeEvent", "track-upgrade-event"},
    {"trackEnterControllerSettingsEvent", "track-enter-controller-settings-event"},
    {"trackLeaveControllerSettingsEvent", "track-leave-controller-settings-event"},
    {"trackChangeControllerSettingsEvent", "track-change-controller-settings-event"},
    {"trackResetControllerSettingsEvent", "track-reset-controller-settings-event"},
    {"trackEnterTrackerSettingsEvent", "track-enter-tracker-settings-event"},
    {"trackLeaveTrackerSettingsEvent", "track-leave-tracker-settings-event"},
    {"trackChangeTrackerSettingsEvent", "track-change-tracker-settings-event"},
    {"trackClickUpdateLinkEvent", "track-click-update-link-event"},
    {"trackShowLoginPopupEvent", "track-show-login-popup-event"},
    {"trackClickLoginPopupEvent", "track-click-login-popup-event"},
    {"trackShowVisitorPopupEvent", "track-show-visitor-popup-event"},
    {"trackClickVisitorPopupEvent", "track-click-visitor-popup-event"},
}};

// Exact 45 unique main->renderer ipcRendererOn channels (40 app + 5 offscreen-only).
inline constexpr std::array<std::string_view, 45> kUniqueListenerChannels = {
    "set-close-type-modal-state",
    "close-with-fiflag",
    "close-app-confirm",
    "app-version-mismatch",
    "show-upgrade-modal",
    "upgrade-download-progress",
    "upgrade-download-finished",
    "upgrade-download-error",
    "wireless-connect-confirm",
    "update-account-info",
    "hardware-detect-finished",
    "steamvr-detect-finished",
    "steamvr-path-selected",
    "set-login-reminder-state",
    "set-service-state",
    "set-permission-state",
    "set-perf-panel-state",
    "update-desktop-streaming-statistics",
    "update-desktop-streaming-hmd-event",
    "update-battery-info",
    "update-network-interface",
    "update-dp-state",
    "hmd-connect",
    "hmd-disconnect",
    "set-device-frame-state",
    "set-av1-option-state",
    "set-hevc-main10-option-state",
    "set-restart-button-state",
    "enable-ft-settings",
    "set-dpvr-settings-enabled",
    "set-settings-state",
    "feedback-result",
    "set-main-page",
    "show-login-frame",
    "account-login-complete",
    "account-logout-complete",
    "update-upgrade-info",
    "update-gray-upgrade-info",
    "already-login",
    "change-language",
    "update-controller-pose",
    "set-controller-pose-state",
    "set-bone-settings-state",
    "set-device-name-state",
    "set-swift-tab-state",
};

// Optional Linux-native extension invoke channels on window.openpicoLinux &
// window.__OPENPICO_LINUX__.
inline constexpr std::array<ChannelBinding, 16> kLinuxExtensionInvokeChannels = {{
    {"getDiscoveredDevices", "linux:get-discovered-devices"},
    {"connectDevice", "linux:connect-device"},
    {"connectManualIp", "linux:connect-manual-ip"},
    {"restartDaemon", "linux:restart-daemon"},
    {"getVirtualDisplays", "linux:get-virtual-displays"},
    {"addVirtualDisplay", "linux:add-virtual-display"},
    {"removeVirtualDisplay", "linux:remove-virtual-display"},
    {"arrangeDisplaysHorizontally", "linux:arrange-displays-horizontally"},
    {"setPrivacyScreen", "linux:set-privacy-screen"},
    {"getLinuxDiagnostics", "linux:get-diagnostics"},
    {"getOptimalConfig", "linux:get-optimal-config"},
    {"applyOptimalConfig", "linux:apply-optimal-config"},
    {"getLinuxCapabilities", "linux:get-capabilities"},
    {"installSteamvrDriver", "linux:install-steamvr-driver"},
    {"uninstallSteamvrDriver", "linux:uninstall-steamvr-driver"},
    {"probeDpvr", "linux:probe-dpvr"},
}};

static_assert(kHelperMethods.size() + kInvokeChannels.size() + kFunctionalSendChannels.size() +
                  kTelemetrySendChannels.size() ==
              111,
              "window.apis must expose exactly 111 properties per WP-9/ADR-0004");

[[nodiscard]] inline bool IsTelemetryChannel(std::string_view channel) noexcept {
  for (const auto& entry : kTelemetrySendChannels) {
    if (entry.ipc_channel == channel) {
      return true;
    }
  }
  return false;
}

}  // namespace openpico::shell
