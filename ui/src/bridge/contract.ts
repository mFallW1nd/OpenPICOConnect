/**
 * OpenPICOConnect Frontend <-> Native Host IPC Contract
 *
 * 100% aligned with WP-9 (PICO Connect v20.6.7.8) & ADR-0004:
 * - 6 runtime helpers
 * - 20 invoke RPC channels
 * - 85 send channels (47 functional + 38 telemetry no-ops)
 * - 111 total properties exposed on `window.apis`
 * - 46 ipcRendererOn listener registrations (40 app + 6 offscreen = 45 unique channels)
 *
 * Optional Linux-native extensions (device discovery cards, manual IP connect,
 * virtual display management, Linux media/portal/udev probes) live on `window.openpicoLinux`
 * so `window.apis` stays strictly 111 properties matching upstream preload/index.js.
 */

export type PlatformType = 'linux' | 'darwin' | 'win32';
export type RegionType = 'cn' | 'global';
export type BuildFlavorType = 'main' | 'ttp';

export type LocaleCode =
  | 'zh-Hans-CN'
  | 'en-US'
  | 'de-DE'
  | 'es-ES'
  | 'fr-FR'
  | 'it-IT'
  | 'ja-JP'
  | 'ko-KR'
  | 'pt-BR'
  | 'ru-RU'
  | 'th-TH'
  | 'zh-Hant-HK'
  | 'zh-Hant-TW';

export type ResolutionPresetId =
  'smooth' | 'sd' | 'hd' | 'ultra' | 'uhd' | 'uhdplus' | 'legend' | 'legendplus';

export type CodecType = 'avc' | 'hevc' | 'av1';
export type CodecDropdownId = 'avc' | 'hevc' | 'hevc10' | 'av1';
export type CodecId = 'avc' | 'hevc' | 'hevc_10bit' | 'hevc10' | 'av1';
export type HardwareGpuTierId = 'entry' | 'standard' | 'high' | 'ultra' | 'extreme' | 'flagship';
export type TransportProfileId = 'usb' | 'wifi_wired_pc' | 'wifi_wireless_pc';
export type BitDepth = 8 | 10;
export type ColorMode = 'none' | 'default' | 'rec2020' | 'hsv1_4';
export type AudioOutputMode = 'hmd' | 'pc' | 'both';
export type AppTheme = 'light' | 'dark';
export type XrRuntimeType = 'steamxr' | 'openxr';
export type DiscoveryMode = 'public' | 'private';
export type FaceTrackingMode = 0 | 1 | 4;
export type FaceTrackingProtocol = 0 | 2;
export type FaceTrackingDropdownId = 0 | 1 | 3 | 4;
export type DpvrClarityMode = 1 | 2 | 3;
export type RefreshRateHz = 72 | 90 | 120;
export type PchEdge = 'disabled' | 'left' | 'right' | 'top' | 'bottom';

export type SettingsSection = 'game' | 'desktop' | 'audio' | 'general' | 'lab' | 'linux';
export type SettingsTabId = 'desktop' | 'game' | 'audio' | 'general' | 'lab';
export type MainPageId = 'device' | 'library' | 'settings' | 'support' | 'feedback' | 'account';
export type DeviceFrameState = 'detection' | 'connecting' | 'connected';
export type OverlayTabId = 'controller' | 'swift';
export type CurrentPageTelemetry =
  | 'computer_configuration_detection'
  | 'service_permission_check'
  | 'USB_stream_success'
  | 'wireless_stream_success'
  | 'settings'
  | 'help'
  | 'feedback'
  | 'log_in';

export type RgbNormalized = readonly [number, number, number];

export interface VstChromaKeyConfig {
  enabled: boolean;
  algorithm: number;
  applyStage: number;
  keyColor: RgbNormalized;
  similarity: number;
  smoothness: number;
  spill: number;
  saturationGuard: number;
  svWeight: number;
  transparency: number;
  debugView: number;
  historyColors: RgbNormalized[];
  edgeSmoothing: boolean;
}

export type BitratePerResolution = Record<ResolutionPresetId, number>;

export interface GameSettings {
  resolution: ResolutionPresetId;
  bitrate: BitratePerResolution;
  autoBitrate: boolean;
  refreshRate: RefreshRateHz;
  frameBuffer: boolean;
  codec: CodecType;
  bitDepth: BitDepth;
  asw: boolean;
  sharpenRate: number;
  superResolution: boolean;
  gamma: number;
  colorMode: ColorMode;
  handTracking: boolean;
  performancePanel?: boolean;
}

export interface DesktopSettings {
  sharpenRate: number;
  mipmapBias: number;
  clipboard: boolean;
  privacyMode: boolean;
}

export interface LegacyVideoSettings {
  resolution: ResolutionPresetId;
  bitrate: BitratePerResolution;
  autoBitrate: boolean;
  refreshRate90Hz: boolean;
  frameBuffer: boolean;
  codec: CodecType;
  asw: boolean;
  sharpenRate: number;
}

export interface AudioSettings {
  mic: boolean;
  volume: number;
  output: AudioOutputMode;
  latency: number;
  changeDefaultMic: boolean;
  micDenoise: boolean;
  desktopSpatialAudioEnabled: boolean;
}

export interface GeneralSettings {
  autoConnect: boolean;
  language: LocaleCode;
  theme?: AppTheme;
  loginItem: boolean;
  closeToTray: boolean;
  confirmWirelessConnect: boolean;
  trustedDevices?: string[];
  autoKmReverseControl: boolean;
}

export interface LabSettings {
  quic: boolean;
  faceTrackingMode: FaceTrackingMode;
  faceTrackingTransferProtocol: FaceTrackingProtocol;
  bodyTracking: boolean;
  controllerSensitivity: number;
  superResolution: boolean;
  gamma: number;
  runtime: XrRuntimeType;
  developerMode: boolean;
  alpha: boolean;
  depth: boolean;
  dpvrMode: boolean;
  dpvrClarityMode: DpvrClarityMode;
  dpvrColorMode: ColorMode;
  dpvrGamma: number;
  vstChromaKey: VstChromaKeyConfig;
}

export interface LinuxSettings {
  vrcftOscEnabled: boolean;
  vrcftOscPort: number;
  hdr10Enabled: boolean;
  pchEdge: PchEdge;
}

export interface Settings {
  game: GameSettings;
  desktop: DesktopSettings;
  video: LegacyVideoSettings;
  audio: AudioSettings;
  general: GeneralSettings;
  lab: LabSettings;
  linux: LinuxSettings;
}

export interface AccountInfo {
  name: string;
  avatar_url: string;
}

export interface LoginStatusResult {
  accountLoginInfo: {
    loginFlag: boolean;
  };
  guestMode?: boolean;
}

export interface ExportLogsResult {
  status: 'success' | 'cancelled' | 'error';
  path?: string;
  message?: string;
}

export type DetectItemId = 'gpu' | 'gpu_driver' | 'cpu' | 'memory' | 'os' | 'os_release';
export type DetectItemResult = 'qualified' | 'ultra-qualified' | 'unknown' | 'unqualified';

export interface HardwareDetectItem {
  key: string;
  id: DetectItemId;
  desc: string;
  result: DetectItemResult;
  handle_text?: string;
}

export interface HardwareDetectResult {
  detectStatus: 'passed' | 'warning' | 'failed' | 'error' | 'not-detected';
  detectItems: HardwareDetectItem[];
}

export interface SteamVrDetectResult {
  installed: boolean;
  path: string;
  driverRegistered?: boolean;
  installKind?: string;
}

export interface DetectResultsPayload {
  systemSpecs: HardwareDetectResult;
  steamvrInfo: SteamVrDetectResult;
}

export interface SteamVrStreamingConfigSnapshot {
  resolution: ResolutionPresetId;
  bitrate: number;
  codec: CodecType;
  bitDepth: BitDepth;
}

export interface SteamVrProcessResult {
  processExists: boolean;
  defaultStreamingConfig: SteamVrStreamingConfigSnapshot;
}

export interface ServiceStatePayload {
  serviceStatus: 0 | 1 | 2 | 3;
  serviceUpdateRequired?: boolean;
}

export interface PermissionStatePayload {
  screenCapture: boolean;
  accessibility: boolean;
  serviceMicrophone: boolean;
}

/** Proto3 int64 fields serialize as JSON strings via MessageToJsonString or numbers via JSON emitters. */
export type ProtoInt64 = number | string;

/** Exact proto3 JSON shape of `ps_rpc.pico_connect.VideoStreamStatisticData` */
export interface VideoStreamStat {
  description?: string;
  bitrate_kbps?: ProtoInt64;
  frame_rate?: ProtoInt64;
  total_delay?: ProtoInt64;
  game_render_time_cost?: ProtoInt64;
  encode_time_cost?: ProtoInt64;
  decode_time_cost?: ProtoInt64;
  transport_delay?: ProtoInt64;
  width?: ProtoInt64;
  height?: ProtoInt64;
  video_codec_type?: string | number;
  gpu_render_time_cost?: ProtoInt64;
}

/** Exact proto3 JSON shape of `ps_rpc.pico_connect.UpdateDesktopStreamingStatisticsEvent` */
export interface DesktopStreamingStats {
  bitrate_kbps?: ProtoInt64;
  frame_rate?: ProtoInt64;
  total_delay?: ProtoInt64;
  game_render_time_cost?: ProtoInt64;
  encode_time_cost?: ProtoInt64;
  decode_time_cost?: ProtoInt64;
  transport_delay?: ProtoInt64;
  video_stream_stats?: VideoStreamStat[];
  content_type?: string | number;
  gpu_device_type?: string;
}

/** Exact proto3 JSON shape of `ps_rpc.pico_connect.DesktopStreamingHmdEvent` */
export interface DesktopStreamingHmdEvent {
  wireless_channel?: string;
  wireless_rssi?: string;
  wireless_speed?: string;
  wireless_frequency?: string;
  usb_type?: string;
  usb_speed?: string;
  display_names?: string[];
  display_id?: Array<string | number>;
}

export interface UpgradeManifestEntry {
  version: string;
}

export interface UpgradeInfoPayload {
  needUpdate: boolean;
  manifest: Partial<Record<PlatformType, UpgradeManifestEntry>>;
}

export interface FeedbackPayload {
  hmd_model: 'pico_4' | 'pico_4_pro' | 'pico_neo_3' | 'pico_4_ultra';
  fb_type_id: 5280 | 5281 | 5282 | 5283 | 5284 | 5285 | 5286 | 5287 | 5288;
  content: string;
  device_type: 'desktop' | 'laptop';
  pc_network_type: 'wire' | 'wireless';
  router: string;
  hmd_app_version: string;
  connection_type:
    '24gwifi' | '5gwifi' | 'dualwifi' | 'pchotspot' | 'hotspot' | 'usb20' | 'usb3x' | 'other';
  accept_follow_up: 'notsure' | 'yes' | 'no';
  email: string;
  upload_logs: boolean;
}

export interface FeedbackResultPayload {
  label: 'login-needed' | 'success' | 'internal-error' | 'invalid-input' | 'freqency' | 'frequency';
  countDown?: number;
}

export interface ControllerPose {
  x: number;
  y: number;
  z: number;
  pitch: number;
  yaw: number;
  roll: number;
}

export type BoneKey =
  | 'Waist'
  | 'LeftHip'
  | 'RightHip'
  | 'LeftKnee'
  | 'RightKnee'
  | 'Chest'
  | 'LeftFoot'
  | 'RightFoot'
  | 'LeftShoulder'
  | 'RightShoulder'
  | 'LeftElbow'
  | 'RightElbow'
  | 'LeftWrist'
  | 'RightWrist';

export type BoneSettingsState = Record<BoneKey, 0 | 1>;

export type SettingMutationValue =
  | boolean
  | number
  | string
  | readonly string[]
  | VstChromaKeyConfig
  | readonly [string | number | boolean, string | number | boolean];

/** Exact 6 helper method keys on window.apis */
export const HELPER_METHODS = [
  'region',
  'buildFlavor',
  'platform',
  'setTimeoutTimers',
  'removeIpcListeners',
  'ipcRendererOn',
] as const;

/** Exact 20 ipcRenderer.invoke RPCs (method -> IPC channel) */
export const INVOKE_CHANNEL_MAP = {
  getLanguage: 'get-language',
  getAppVersion: 'get-app-version',
  getFeedbackGroupLink: 'get-feedback-group-link',
  getFirstInstallFlag: 'get-first-install-flag',
  getIfOpenBySystem: 'get-if-open-by-system',
  checkSiteStatus: 'check-site-status',
  getLoginStatus: 'get-login-status',
  applyDpvrCloudSetting: 'apply-dpvr-cloud-setting',
  exportPcLogs: 'export-pc-logs',
  getDetectResults: 'get-detect-results',
  getLocalGpuModel: 'get-local-gpu-model',
  getLocalCpuModel: 'get-local-cpu-model',
  getCurrentWiredNetworkFlag: 'get-current-wired-network-flag',
  getPerfPanelState: 'get-perf-panel-state',
  getDiscoveryMode: 'get-discovery-mode',
  updateXrRuntime: 'update-xr-runtime',
  checkFtStatus: 'check-ft-status',
  checkStreamingStatus: 'check-streaming-status',
  detectSteamvrProcess: 'detect-steamvr-process',
  checkAppUpdate: 'desktop-artifact-update-check',
} as const;

/** Exact 47 functional ipcRenderer.send channels (method -> IPC channel) */
export const FUNCTIONAL_SEND_CHANNEL_MAP = {
  // A. App Lifecycle, Window & Navigation (11)
  openExternalLink: 'open-external-link',
  notifyRendererReady: 'renderer-ready',
  closeAppCheck: 'close-app-check',
  closeAppToTray: 'close-app-to-tray',
  closeApp: 'close-app',
  appMinimize: 'app-minimize',
  saveRateInfo: 'save-rate-info',
  setCurrentPage: 'set-current-page',
  onPageScroll: 'on-page-scroll',
  setCurrentOverlayPage: 'set-current-overlay-page',
  updateGameEnvState: 'update-game-env-state',
  // B. Account, Login & Guest Mode (4)
  login: 'login',
  updateGuestMode: 'update-guest-mode',
  checkAccountInfo: 'check-account-info',
  accountLogout: 'account-logout',
  // C. Environment Diagnostics, Service & Permissions (10)
  saveDetectResults: 'save-detect-results',
  startHardwareDetect: 'start-hardware-detect',
  startSteamvrDetect: 'start-steamvr-detect',
  startSoftwareDetect: 'start-software-detect',
  startPermissionDetect: 'start-permission-detect',
  reinstallService: 'reinstall-service',
  askForScreenPermission: 'ask-for-screen-permission',
  askForAccessibilityPermission: 'ask-for-accessibility-permission',
  askForMicrophonePermission: 'ask-for-microphone-permission',
  selectSteamvrPath: 'select-steamvr-path',
  // D. Connection, Discovery & Streaming Runtime (7)
  startConnecting: 'start-connecting',
  stopConnecting: 'stop-connecting',
  sendWirelessConnectConfirmResult: 'wireless-connect-confirm-result',
  saveDiscoveryMode: 'save-discovery-mode',
  showDiscoveryModeModel: 'show-discovery-mode-modal',
  updatePerfPanelState: 'update-perf-panel-state',
  logRendererStreamingPayload: 'log-renderer-streaming-payload',
  // E. Settings Persistence & SteamVR Control (7)
  getSettingsState: 'get-settings-state',
  updateSettings: 'update-settings',
  updateMultiSettings: 'update-multi-settings',
  updateAutoConnectSetting: 'update-auto-connect-setting',
  changeLanguage: 'change-language',
  updateLoginItemSettings: 'update-login-item-settings',
  restartSteamVR: 'restart-steamvr',
  // F. Auto-Update & Support Feedback (5)
  showUpgradeModal: 'show-upgrade-modal',
  downloadLatestRelease: 'download-latest-release',
  installLatestRelease: 'install-latest-release',
  redownloadLatestRelease: 'redownload-latest-release',
  submitFeedback: 'submit-feedback',
  // G. Offscreen VR Overlay (3)
  updateDevicePose: 'update-device-pose',
  getBoneSettingsState: 'get-bone-settings-state',
  updateBoneSettings: 'update-bone-settings',
} as const;

/** Exact 38 telemetry ipcRenderer.send channels (no-op in OpenPICOConnect Linux) */
export const TELEMETRY_SEND_CHANNEL_MAP = {
  trackEnterSettingsEvent: 'track-enter-settings-event',
  trackLeaveSettingsEvent: 'track-leave-settings-event',
  trackEnterSupportEvent: 'track-enter-support-event',
  trackEnterFeedbackEvent: 'track-enter-feedback-event',
  trackEnterRateEvent: 'track-enter-rate-event',
  trackSubmitRateEvent: 'track-submit-rate-event',
  trackShowCloseMethodPopupEvent: 'track-show-close-method-popup-event',
  trackClickCloseMethodPopupEvent: 'track-click-close-method-popup-event',
  trackCloseConfirmPopupEvent: 'track-close-confirm-popup-event',
  trackClickSupportEvent: 'track-click-support-event',
  trackSubmitFeedbackEvent: 'track-submit-feedback-event',
  trackEnterDetectionEvent: 'track-enter-detection-event',
  trackDetectOperationEvent: 'track-detect-operation-event',
  trackClickStartLinkEvent: 'track-click-start-link-event',
  trackEnterConnectingEvent: 'track-enter-connecting-event',
  trackLeaveConnectingEvent: 'track-leave-connecting-event',
  trackStartConnectingEvent: 'track-start-connecting-event',
  trackStopConnectingEvent: 'track-stop-connecting-event',
  trackCompleteDetectionEvent: 'track-complete-detection-event',
  trackClickSteamLinkEvent: 'track-click-steam-link-event',
  trackShowDiscoveryModePopupEvent: 'track-show-discovery-mode-popup-event',
  trackStayDiscoveryModePopupEvent: 'track-stay-discovery-mode-popup-event',
  trackModifySettingsEvent: 'track-modify-settings-event',
  trackEnterSettingsTabEvent: 'track-enter-settings-tab-event',
  trackLeaveSettingsTabEvent: 'track-leave-settings-tab-event',
  trackUpgradeEvent: 'track-upgrade-event',
  trackEnterControllerSettingsEvent: 'track-enter-controller-settings-event',
  trackLeaveControllerSettingsEvent: 'track-leave-controller-settings-event',
  trackChangeControllerSettingsEvent: 'track-change-controller-settings-event',
  trackResetControllerSettingsEvent: 'track-reset-controller-settings-event',
  trackEnterTrackerSettingsEvent: 'track-enter-tracker-settings-event',
  trackLeaveTrackerSettingsEvent: 'track-leave-tracker-settings-event',
  trackChangeTrackerSettingsEvent: 'track-change-tracker-settings-event',
  trackClickUpdateLinkEvent: 'track-click-update-link-event',
  trackShowLoginPopupEvent: 'track-show-login-popup-event',
  trackClickLoginPopupEvent: 'track-click-login-popup-event',
  trackShowVisitorPopupEvent: 'track-show-visitor-popup-event',
  trackClickVisitorPopupEvent: 'track-click-visitor-popup-event',
} as const;

export const ALL_SEND_CHANNEL_MAP = {
  ...FUNCTIONAL_SEND_CHANNEL_MAP,
  ...TELEMETRY_SEND_CHANNEL_MAP,
} as const;

/** Exact 40 Main App ipcRendererOn listener channels */
export const APP_LISTENER_CHANNELS = [
  'set-close-type-modal-state',
  'close-with-fiflag',
  'close-app-confirm',
  'app-version-mismatch',
  'show-upgrade-modal',
  'upgrade-download-progress',
  'upgrade-download-finished',
  'upgrade-download-error',
  'wireless-connect-confirm',
  'update-account-info',
  'hardware-detect-finished',
  'steamvr-detect-finished',
  'steamvr-path-selected',
  'set-login-reminder-state',
  'set-service-state',
  'set-permission-state',
  'set-perf-panel-state',
  'update-desktop-streaming-statistics',
  'update-desktop-streaming-hmd-event',
  'update-battery-info',
  'update-network-interface',
  'update-dp-state',
  'hmd-connect',
  'hmd-disconnect',
  'set-device-frame-state',
  'set-av1-option-state',
  'set-hevc-main10-option-state',
  'set-restart-button-state',
  'enable-ft-settings',
  'set-dpvr-settings-enabled',
  'set-settings-state',
  'feedback-result',
  'set-main-page',
  'show-login-frame',
  'account-login-complete',
  'account-logout-complete',
  'update-upgrade-info',
  'update-gray-upgrade-info',
  'already-login',
  'change-language',
] as const;

/** Exact 6 Offscreen VR Overlay ipcRendererOn listener channels */
export const OFFSCREEN_LISTENER_CHANNELS = [
  'update-controller-pose',
  'set-controller-pose-state',
  'set-bone-settings-state',
  'set-device-name-state',
  'set-swift-tab-state',
  'change-language',
] as const;

/** Exact 45 unique ipcRendererOn listener channels across app + offscreen */
export const UNIQUE_LISTENER_CHANNELS = [
  ...APP_LISTENER_CHANNELS,
  'update-controller-pose',
  'set-controller-pose-state',
  'set-bone-settings-state',
  'set-device-name-state',
  'set-swift-tab-state',
] as const;

export type AppListenerChannel = (typeof APP_LISTENER_CHANNELS)[number];
export type OffscreenListenerChannel = (typeof OFFSCREEN_LISTENER_CHANNELS)[number];
export type IpcListenerChannel = (typeof UNIQUE_LISTENER_CHANNELS)[number];

/** Strongly typed event payload tuples for all 45 unique ipcRendererOn channels */
export interface IpcEventMap {
  'set-close-type-modal-state': [showCloseToTrayPrompt: boolean];
  'close-with-fiflag': [];
  'close-app-confirm': [];
  'app-version-mismatch': [];
  'show-upgrade-modal': [autoDownload: boolean];
  'upgrade-download-progress': [downloadedSizeMB: number, percentage: number];
  'upgrade-download-finished': [];
  'upgrade-download-error': [];
  'wireless-connect-confirm': [visible: boolean, deviceName?: string];
  'update-account-info': [loggedIn: boolean, accountInfo: AccountInfo | null, guestMode: boolean];
  'hardware-detect-finished': [result: HardwareDetectResult];
  'steamvr-detect-finished': [result: SteamVrDetectResult];
  'steamvr-path-selected': [path: string];
  'set-login-reminder-state': [isLoggedIn: boolean, isGuestMode: boolean];
  'set-service-state': [state: ServiceStatePayload];
  'set-permission-state': [perm: PermissionStatePayload];
  'set-perf-panel-state': [enabled: boolean];
  'update-desktop-streaming-statistics': [stats: DesktopStreamingStats];
  'update-desktop-streaming-hmd-event': [evt: DesktopStreamingHmdEvent];
  'update-battery-info': [deviceType: string, side: string, percentage: number];
  'update-network-interface': [interfaceOrSsid: string, ipAddresses: string[]];
  'update-dp-state': [connected: boolean];
  'hmd-connect': [connectType: number, deviceName: string];
  'hmd-disconnect': [];
  'set-device-frame-state': [frame: DeviceFrameState];
  'set-av1-option-state': [supported: boolean];
  'set-hevc-main10-option-state': [supported: boolean];
  'set-restart-button-state': [steamvrRunning: boolean, activeCfg: SteamVrStreamingConfigSnapshot];
  'enable-ft-settings': [enabled: boolean];
  'set-dpvr-settings-enabled': [enabled: boolean];
  'set-settings-state': [settings: Settings, loginStatus: boolean, guestMode: boolean];
  'feedback-result': [result: FeedbackResultPayload];
  'set-main-page': [tab: MainPageId];
  'show-login-frame': [reason?: string];
  'account-login-complete': [];
  'account-logout-complete': [];
  'update-upgrade-info': [info: UpgradeInfoPayload];
  'update-gray-upgrade-info': [needUpdate: boolean, version: string];
  'already-login': [];
  'change-language': [locale: LocaleCode];
  'update-controller-pose': [mainPose: ControllerPose];
  'set-controller-pose-state': [pose: ControllerPose];
  'set-bone-settings-state': [bones: BoneSettingsState];
  'set-device-name-state': [deviceName: string];
  'set-swift-tab-state': [enabled: boolean];
}

export type IpcListenerCallback<C extends IpcListenerChannel> = (...args: IpcEventMap[C]) => void;

/** Exact 111-property `window.apis` contract matching preload/index.js & ADR-0004 */
export interface WindowApis {
  // 6 Runtime Helpers
  region(): RegionType;
  buildFlavor(): BuildFlavorType;
  platform(): PlatformType;
  setTimeoutTimers(cb: () => void, ms: number): void;
  removeIpcListeners(channel: string): void;
  ipcRendererOn<C extends IpcListenerChannel>(channel: C, cb: IpcListenerCallback<C>): void;

  // 20 invoke RPCs
  getLanguage(): Promise<LocaleCode>;
  getAppVersion(): Promise<string>;
  getFeedbackGroupLink(): Promise<string>;
  getFirstInstallFlag(): Promise<boolean>;
  getIfOpenBySystem(): Promise<boolean>;
  checkSiteStatus(url: string): Promise<boolean>;
  getLoginStatus(): Promise<LoginStatusResult>;
  applyDpvrCloudSetting(): Promise<boolean>;
  exportPcLogs(title: string): Promise<ExportLogsResult>;
  getDetectResults(): Promise<DetectResultsPayload>;
  getLocalGpuModel(): Promise<string>;
  getLocalCpuModel(): Promise<string>;
  getCurrentWiredNetworkFlag(): Promise<boolean>;
  getPerfPanelState(): Promise<boolean>;
  getDiscoveryMode(): Promise<DiscoveryMode>;
  updateXrRuntime(runtime: XrRuntimeType): Promise<boolean>;
  checkFtStatus(): Promise<boolean>;
  checkStreamingStatus(): Promise<boolean>;
  detectSteamvrProcess(): Promise<SteamVrProcessResult>;
  checkAppUpdate(): Promise<void>;

  // 47 Functional send channels
  openExternalLink(url: string): void;
  notifyRendererReady(): void;
  closeAppCheck(): void;
  closeAppToTray(minimize: boolean): void;
  closeApp(): void;
  appMinimize(): void;
  saveRateInfo(info: Record<string, unknown>): void;
  setCurrentPage(page: CurrentPageTelemetry): void;
  onPageScroll(): void;
  setCurrentOverlayPage(tab: OverlayTabId): void;
  updateGameEnvState(): void;
  login(): void;
  updateGuestMode(enabled: boolean, noRemind: boolean): void;
  checkAccountInfo(force: boolean, reason: string): void;
  accountLogout(): void;
  saveDetectResults(results: DetectResultsPayload): void;
  startHardwareDetect(): void;
  startSteamvrDetect(): void;
  startSoftwareDetect(): void;
  startPermissionDetect(): void;
  reinstallService(): void;
  askForScreenPermission(): void;
  askForAccessibilityPermission(): void;
  askForMicrophonePermission(): void;
  selectSteamvrPath(currentPath: string): void;
  startConnecting(isOnline: boolean): void;
  stopConnecting(): void;
  sendWirelessConnectConfirmResult(allow: boolean): void;
  saveDiscoveryMode(mode: DiscoveryMode): void;
  showDiscoveryModeModel(show: boolean): void;
  updatePerfPanelState(enabled: boolean): void;
  logRendererStreamingPayload(
    tag: 'desktop-streaming-statistics' | 'desktop-streaming-hmd-event',
    payload: DesktopStreamingStats | DesktopStreamingHmdEvent,
  ): void;
  getSettingsState(): void;
  updateSettings(
    fullSettings: Settings,
    section: SettingsSection,
    keyPath: readonly string[],
    value: SettingMutationValue,
  ): void;
  updateMultiSettings(fullSettings: Settings): void;
  updateAutoConnectSetting(enabled: boolean): void;
  changeLanguage(locale: LocaleCode): void;
  updateLoginItemSettings(enabled: boolean): void;
  restartSteamVR(): void;
  showUpgradeModal(autoDownload: boolean): Promise<void> | void;
  downloadLatestRelease(): void;
  installLatestRelease(): void;
  redownloadLatestRelease(): void;
  submitFeedback(payload: FeedbackPayload): void;
  updateDevicePose(pose: ControllerPose): void;
  getBoneSettingsState(): void;
  updateBoneSettings(bones: readonly BoneKey[], enabled: boolean): void;

  // 38 Telemetry send channels (no-op in OpenPICOConnect Linux)
  trackEnterSettingsEvent(): void;
  trackLeaveSettingsEvent(): void;
  trackEnterSupportEvent(): void;
  trackEnterFeedbackEvent(): void;
  trackEnterRateEvent(): void;
  trackSubmitRateEvent(a?: unknown, b?: unknown, c?: unknown, d?: unknown): void;
  trackShowCloseMethodPopupEvent(): void;
  trackClickCloseMethodPopupEvent(toTray: boolean): void;
  trackCloseConfirmPopupEvent(action: 'cancel' | 'agree'): void;
  trackClickSupportEvent(item: 'using-help' | 'forum' | 'feedback'): void;
  trackSubmitFeedbackEvent(): void;
  trackEnterDetectionEvent(): void;
  trackDetectOperationEvent(op: 'recommend' | 'click_detection_again' | 'next'): void;
  trackClickStartLinkEvent(): void;
  trackEnterConnectingEvent(): void;
  trackLeaveConnectingEvent(): void;
  trackStartConnectingEvent(): void;
  trackStopConnectingEvent(): void;
  trackCompleteDetectionEvent(res?: unknown): void;
  trackClickSteamLinkEvent(): void;
  trackShowDiscoveryModePopupEvent(a?: unknown, b?: unknown): void;
  trackStayDiscoveryModePopupEvent(a?: unknown, b?: unknown): void;
  trackModifySettingsEvent(
    oldSettings: Settings,
    newSettings: Settings,
    changedKeys: readonly string[],
    isMulti: boolean,
    isReset: boolean,
  ): void;
  trackEnterSettingsTabEvent(tab: SettingsTabId): void;
  trackLeaveSettingsTabEvent(tab: SettingsTabId): void;
  trackUpgradeEvent(): void;
  trackEnterControllerSettingsEvent(): void;
  trackLeaveControllerSettingsEvent(): void;
  trackChangeControllerSettingsEvent(
    axis: keyof ControllerPose,
    newVal: number,
    prevVal: number,
    source: 'click_button' | 'position_bar',
  ): void;
  trackResetControllerSettingsEvent(): void;
  trackEnterTrackerSettingsEvent(): void;
  trackLeaveTrackerSettingsEvent(): void;
  trackChangeTrackerSettingsEvent(
    bones: readonly BoneKey[],
    newBool: boolean,
    prevNum: 0 | 1,
  ): void;
  trackClickUpdateLinkEvent(target: 'graphics_card' | 'operate_system'): void;
  trackShowLoginPopupEvent(): void;
  trackClickLoginPopupEvent(choice: 'visitor' | 'login'): void;
  trackShowVisitorPopupEvent(): void;
  trackClickVisitorPopupEvent(choice: 'agree', noRemind: boolean): void;
}

/** Optional Linux-native capabilities exposed on `window.openpicoLinux` */
export interface DiscoveredDevice {
  id: string;
  name: string;
  model: string;
  transport: 'usb' | 'wifi';
  address: string;
  usbSpeed?: string;
  rssiDbm?: number;
  band?: string;
  appVersion: string;
  batteryPct?: number;
  paired: boolean;
}

export interface VirtualDisplayInfo {
  displayId: string;
  name: string;
  width: number;
  height: number;
  frameRate: number;
  positionX: number;
  positionY: number;
  isVirtual: boolean;
  active: boolean;
}

export interface LinuxCapabilityItem {
  id: string;
  label: string;
  detail: string;
  status: 'ok' | 'warn' | 'error';
  category: 'encoder' | 'display' | 'audio' | 'usb';
}

export interface LinuxDiagnosticsReport {
  sessionType: 'wayland' | 'x11';
  compositor: string;
  gpuName: string;
  renderNode: string;
  encoders: {
    nvenc: boolean;
    vaapi: boolean;
    vulkanVideo: boolean;
    software: boolean;
    av1: boolean;
    hevc10: boolean;
  };
  capabilities: LinuxCapabilityItem[];
  daemonUnit: string;
  pipePath: string;
}

export interface OptimalConfigChange {
  section: 'game' | 'desktop' | 'audio';
  key: string;
  currentValue: string | number | boolean;
  recommendedValue: string | number | boolean;
}

export interface OptimalConfigRecommendation {
  gpuTier: HardwareGpuTierId;
  resolutionPreset: ResolutionPresetId | 'ultra_plus';
  perEyeWidth: number;
  codecId: CodecId;
  bitrateMbps: number;
  autoBitrate: boolean;
  refreshRateHz: number;
  videoBuffer: boolean;
  superResolution: boolean;
  asw: boolean;
  sharpen: number;
  desktopSharpen: number;
  antiFlicker: number;
  audioLatencyMs: number;
  micDenoise: boolean;
  desktopSpatialAudio: boolean;
  transportProfile: TransportProfileId;
  hardwareSummary: string;
  gpuName: string;
  gpuVramMib: number;
  cpuCores: number;
  ramMib: number;
  reasonCodes: string[];
  changes: OptimalConfigChange[];
}

export interface ApplyOptimalConfigResult {
  applied: boolean;
  changedCount: number;
  recommendation: OptimalConfigRecommendation;
}

export interface LinuxCapabilities {
  steamvrInstalled: boolean;
  steamvrDriverRegistered: boolean;
  steamvrPath: string;
  vrcftOscEnabled: boolean;
  vrcftOscPort: number;
  dpvrDetected: boolean;
  dpvrDisplayName: string;
  hdr10Supported: boolean;
  av1Supported: boolean;
  waylandVirtualDisplaySupported: boolean;
  waylandPchSupported: boolean;
  pchEdge: PchEdge;
}

export interface SteamvrDriverActionResult {
  ok: boolean;
  message: string;
  registered: boolean;
}

export interface DpvrProbeResult {
  detected: boolean;
  displayName: string;
  connectorName: string;
  drmCardPath: string;
  width: number;
  height: number;
  refreshHz: number;
  waylandDrmLeaseCompiled: boolean;
}

export interface OpenPicoLinuxExtensions {
  hasCustomTitlebar?: boolean;
  startWindowDrag?(): void;
  setThemeBackground?(theme: AppTheme): void;
  getDiscoveredDevices(): Promise<DiscoveredDevice[]>;
  connectDevice(deviceId: string): Promise<void>;
  connectManualIp(ipAddress: string): Promise<void>;
  restartDaemon(): Promise<ServiceStatePayload>;
  getVirtualDisplays(): Promise<VirtualDisplayInfo[]>;
  addVirtualDisplay(
    width: number,
    height: number,
    frameRate: number,
  ): Promise<VirtualDisplayInfo[]>;
  removeVirtualDisplay(displayId: string): Promise<VirtualDisplayInfo[]>;
  arrangeDisplaysHorizontally(): Promise<VirtualDisplayInfo[]>;
  setPrivacyScreen(enabled: boolean): Promise<boolean>;
  getLinuxDiagnostics(): Promise<LinuxDiagnosticsReport>;
  getOptimalConfig?(): Promise<OptimalConfigRecommendation>;
  applyOptimalConfig?(): Promise<ApplyOptimalConfigResult>;
  getLinuxCapabilities?(): Promise<LinuxCapabilities>;
  installSteamvrDriver?(): Promise<SteamvrDriverActionResult>;
  uninstallSteamvrDriver?(): Promise<SteamvrDriverActionResult>;
  probeDpvr?(): Promise<DpvrProbeResult>;
  onDevicesUpdated?(cb: (devices: DiscoveredDevice[]) => void): () => void;
  onDisplaysUpdated?(cb: (displays: VirtualDisplayInfo[]) => void): () => void;
}

export interface NativeShellChromeBridge {
  hasCustomTitlebar?: boolean;
  startWindowDrag?(): void;
  setThemeBackground?(theme: AppTheme): void;
  getOptimalConfig?(): Promise<OptimalConfigRecommendation>;
  applyOptimalConfig?(): Promise<ApplyOptimalConfigResult>;
  getLinuxCapabilities?(): Promise<LinuxCapabilities>;
  installSteamvrDriver?(): Promise<SteamvrDriverActionResult>;
  uninstallSteamvrDriver?(): Promise<SteamvrDriverActionResult>;
  probeDpvr?(): Promise<DpvrProbeResult>;
}

declare global {
  interface Window {
    apis?: WindowApis;
    openpicoLinux?: OpenPicoLinuxExtensions;
    __OPENPICO_LINUX__?: NativeShellChromeBridge;
    webkit?: {
      messageHandlers?: {
        openpicoIpc?: {
          postMessage(payload: unknown): void;
        };
      };
    };
    __openpicoResolve?: (id: number, ok: boolean, jsonPayload: string) => void;
    __openpicoEmit?: (channel: string, jsonArgs: string) => void;
  }
}
