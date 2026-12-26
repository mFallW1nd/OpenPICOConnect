import {
  useCallback,
  useEffect,
  useLayoutEffect,
  useMemo,
  useRef,
  useState,
  type PointerEvent as ReactPointerEvent,
  type ReactElement,
} from 'react';
import { useTranslation } from 'react-i18next';
import {
  APP_LISTENER_CHANNELS,
  getApis,
  getLinuxCapabilities,
  getLinuxExtensions,
  hasCustomTitlebar,
  installSteamvrDriver,
  isMockBridge,
  probeDpvr,
  setNativeThemeBackground,
  startWindowDrag,
  uninstallSteamvrDriver,
  type AccountInfo,
  type AppTheme,
  type DesktopStreamingHmdEvent,
  type DesktopStreamingStats,
  type DetectResultsPayload,
  type DeviceFrameState,
  type DiscoveredDevice,
  type DiscoveryMode,
  type LinuxCapabilities,
  type LinuxDiagnosticsReport,
  type LocaleCode,
  type MainPageId,
  type OptimalConfigRecommendation,
  type ServiceStatePayload,
  type SettingMutationValue,
  type Settings,
  type SettingsSection,
  type SettingsTabId,
  type SteamVrStreamingConfigSnapshot,
  type UpgradeInfoPayload,
  type VirtualDisplayInfo,
  type XrRuntimeType,
} from '../bridge/apis';
import {
  BrandLogoIcon,
  DeviceNavIcon,
  DiagnosticsNavIcon,
  SettingsNavIcon,
  SupportNavIcon,
  UserAvatarIcon,
  WindowCloseIcon,
  WindowMinimizeIcon,
} from '../components/Icons';
import {
  applySettingsMutation,
  areBatteryStatesEqual,
  areDesktopStreamingStatsEqual,
  areHmdEventsEqual,
  createAudioResetSettings,
  createDefaultSettings,
  createGameResetSettings,
  mergeDesktopStreamingStats,
  sanitizeIncomingSettings,
} from '../domain/settings';
import { applyAppLanguage } from '../i18n';
import { AutoOptimizeModal } from './components/AutoOptimizeModal';
import { GlobalModals, type UpgradeModalPhase } from './components/GlobalModals';
import { ConnectedView, type BatteryState } from './views/ConnectedView';
import { ConnectView, type ConnectionPhase } from './views/ConnectView';
import { DiagnosticsView } from './views/DiagnosticsView';
import { SettingsView } from './views/SettingsView';
import { SupportView } from './views/SupportView';

type SidebarNavId = 'device' | 'settings' | 'diagnostics' | 'support';

interface ToastState {
  kind: 'success' | 'error' | 'info';
  text: string;
}

interface MockPreviewParams {
  preview: string | null;
  theme: 'light' | 'dark' | null;
  lang: LocaleCode | null;
}

const EMPTY_BATTERY: BatteryState = {
  headset: null,
  leftController: null,
  rightController: null,
};

const CLOSED_WIRELESS_CONFIRM = {
  visible: false,
  deviceName: 'PICO Space Pro',
} as const;

function sameStringArray(a: readonly string[], b: readonly string[]): boolean {
  if (a === b) {
    return true;
  }
  if (a.length !== b.length) {
    return false;
  }
  for (let i = 0; i < a.length; i += 1) {
    if (a[i] !== b[i]) {
      return false;
    }
  }
  return true;
}

function readMockPreviewParams(mockMode: boolean): MockPreviewParams {
  if (!mockMode || typeof window === 'undefined') {
    return { preview: null, theme: null, lang: null };
  }
  const params = new URLSearchParams(window.location.search);
  const preview = params.get('preview');
  const rawTheme = params.get('theme');
  const rawLang = params.get('lang');
  return {
    preview,
    theme: rawTheme === 'dark' ? 'dark' : rawTheme === 'light' ? 'light' : null,
    lang:
      rawLang === 'en' || rawLang === 'en-US'
        ? 'en-US'
        : rawLang === 'zh' || rawLang === 'zh-Hans-CN'
          ? 'zh-Hans-CN'
          : null,
  };
}

export function App(): ReactElement {
  const { t } = useTranslation();
  const apis = getApis();
  const linuxExt = getLinuxExtensions();
  const platform = apis.platform();
  const mockMode = isMockBridge();
  const customTitlebar = hasCustomTitlebar();
  const previewParams = useMemo(() => readMockPreviewParams(mockMode), [mockMode]);

  const [theme, setTheme] = useState<'light' | 'dark'>(previewParams.theme ?? 'light');
  const [navTab, setNavTab] = useState<SidebarNavId>(() => {
    if (
      previewParams.preview === 'settings-desktop' ||
      previewParams.preview === 'settings-game' ||
      previewParams.preview === 'settings-dropdown' ||
      previewParams.preview === 'settings-audio' ||
      previewParams.preview === 'settings-general' ||
      previewParams.preview === 'vst-modal'
    ) {
      return 'settings';
    }
    if (previewParams.preview === 'support') {
      return 'support';
    }
    if (
      previewParams.preview === 'diagnostics' ||
      previewParams.preview === 'auto-optimize-modal'
    ) {
      return 'diagnostics';
    }
    return 'device';
  });
  const [deviceFrame, setDeviceFrame] = useState<DeviceFrameState>('connecting');
  const [settingsTab, setSettingsTab] = useState<SettingsTabId>(() => {
    if (previewParams.preview === 'settings-desktop') {
      return 'desktop';
    }
    if (previewParams.preview === 'settings-audio') {
      return 'audio';
    }
    if (previewParams.preview === 'settings-general') {
      return 'general';
    }
    return platform === 'darwin' ? 'desktop' : 'game';
  });

  // Core application state hydrated by IPC
  const [appVersion, setAppVersion] = useState('20.6.7');
  const [settings, setSettings] = useState<Settings>(() => createDefaultSettings(platform));
  const [accountInfo, setAccountInfo] = useState<AccountInfo | null>(null);
  const [serviceState, setServiceState] = useState<ServiceStatePayload>({
    serviceStatus: 0,
    serviceUpdateRequired: false,
  });
  const [discoveryMode, setDiscoveryMode] = useState<DiscoveryMode>('public');
  const [networkInterface, setNetworkInterface] = useState('');
  const [ipAddresses, setIpAddresses] = useState<string[]>([]);
  const [dpConnected, setDpConnected] = useState(false);
  const [discoveredDevices, setDiscoveredDevices] = useState<DiscoveredDevice[]>([]);

  // Connected & streaming telemetry state
  const [connectType, setConnectType] = useState(3);
  const [connectedDeviceName, setConnectedDeviceName] = useState('');
  const [connectingDeviceId, setConnectingDeviceId] = useState<string | null>(null);
  const [battery, setBattery] = useState<BatteryState>(EMPTY_BATTERY);
  const [perfPanelEnabled, setPerfPanelEnabled] = useState(false);
  const [streamingStats, setStreamingStats] = useState<DesktopStreamingStats | null>(null);
  const [hmdEvent, setHmdEvent] = useState<DesktopStreamingHmdEvent | null>(null);
  const [wiredNetworkFlag, setWiredNetworkFlag] = useState(true);
  const [localGpuModel, setLocalGpuModel] = useState('');
  const [localCpuModel, setLocalCpuModel] = useState('');
  const [virtualDisplays, setVirtualDisplays] = useState<VirtualDisplayInfo[]>([]);

  // Settings hardware gates & SteamVR restart check
  const [av1Supported, setAv1Supported] = useState(true);
  const [hevc10Supported, setHevc10Supported] = useState(false);
  const [ftEnabled, setFtEnabled] = useState(true);
  const [dpvrVisible, setDpvrVisible] = useState(false);
  const [dpvrControlsEnabled, setDpvrControlsEnabled] = useState(true);
  const [steamvrRunning, setSteamvrRunning] = useState(false);
  const [steamvrConfig, setSteamvrConfig] = useState<SteamVrStreamingConfigSnapshot | null>(null);

  // Diagnostics & Support state
  const [detectResults, setDetectResults] = useState<DetectResultsPayload | null>(null);
  const [linuxReport, setLinuxReport] = useState<LinuxDiagnosticsReport | null>(null);
  const [linuxCapabilities, setLinuxCapabilities] = useState<LinuxCapabilities | null>(null);
  const [steamvrDriverBusy, setSteamvrDriverBusy] = useState(false);
  const [dpvrProbing, setDpvrProbing] = useState(false);
  const [exportingLogs, setExportingLogs] = useState(false);
  const [toast, setToast] = useState<ToastState | null>(null);

  // Global modal states
  const [closeToTrayVisible, setCloseToTrayVisible] = useState(false);
  const [quitConfirmVisible, setQuitConfirmVisible] = useState(false);
  const [versionMismatchVisible, setVersionMismatchVisible] = useState(false);
  const [wirelessConfirm, setWirelessConfirm] = useState<{
    visible: boolean;
    deviceName: string;
  }>(CLOSED_WIRELESS_CONFIRM);
  const [upgradeInfo, setUpgradeInfo] = useState<UpgradeInfoPayload | null>(null);
  const [grayUpgradeInfo, setGrayUpgradeInfo] = useState<{
    needUpdate: boolean;
    version: string;
  } | null>(null);
  const [upgradeModalVisible, setUpgradeModalVisible] = useState(false);
  const [upgradePhase, setUpgradePhase] = useState<UpgradeModalPhase>('no-upgrade');
  const [upgradeProgress, setUpgradeProgress] = useState({ downloadedMB: 0, percentage: 0 });
  const [autoOptimizeOpen, setAutoOptimizeOpen] = useState(false);
  const [autoOptimizeLoading, setAutoOptimizeLoading] = useState(false);
  const [autoOptimizeApplying, setAutoOptimizeApplying] = useState(false);
  const [autoOptimizeError, setAutoOptimizeError] = useState<string | null>(null);
  const [autoOptimizeRec, setAutoOptimizeRec] = useState<OptimalConfigRecommendation | null>(null);

  // Refs for per-key debounced/throttled settings updates and live closures
  const mountedRef = useRef(true);
  const debounceTimersRef = useRef<Map<string, number>>(new Map());
  const lastThrottleMapRef = useRef<Map<string, number>>(new Map());
  const toastTimerRef = useRef<number | null>(null);
  const autoOptimizeReqIdRef = useRef(0);
  const quitConfirmVisibleRef = useRef(false);
  const upgradeAvailableRef = useRef(false);
  const settingsRef = useRef(settings);
  const settingsTabRef = useRef(settingsTab);
  const streamingStatsRef = useRef<DesktopStreamingStats | null>(null);
  const hmdEventRef = useRef<DesktopStreamingHmdEvent | null>(null);
  const batteryRef = useRef<BatteryState>(EMPTY_BATTERY);
  const tRef = useRef(t);

  quitConfirmVisibleRef.current = quitConfirmVisible;
  upgradeAvailableRef.current = Boolean(upgradeInfo?.needUpdate || grayUpgradeInfo?.needUpdate);
  settingsRef.current = settings;
  settingsTabRef.current = settingsTab;
  tRef.current = t;

  const showToast = useCallback((kind: ToastState['kind'], text: string, durationMs = 4000) => {
    setToast({ kind, text });
    if (toastTimerRef.current !== null) {
      window.clearTimeout(toastTimerRef.current);
    }
    toastTimerRef.current = window.setTimeout(() => {
      setToast(null);
    }, durationMs);
  }, []);

  // Synchronous layout effect prevents 140ms light->dark flash on dark launch
  useLayoutEffect(() => {
    document.documentElement.setAttribute('data-theme', theme);
    setNativeThemeBackground(theme);
  }, [theme]);

  // Subscribe to ALL 40 Main App ipcRendererOn channels cleanly (WP-9 §2.4A)
  useEffect(() => {
    mountedRef.current = true;
    const mountState = { active: true };
    const bridge = getApis();
    const ext = getLinuxExtensions();
    const timers = debounceTimersRef.current;
    const preview = readMockPreviewParams(isMockBridge());

    bridge.ipcRendererOn('set-close-type-modal-state', () => {
      // Retained for 40-channel parity; host `close-with-fiflag` is authoritative.
    });
    bridge.ipcRendererOn('close-with-fiflag', () => {
      setCloseToTrayVisible(true);
    });
    bridge.ipcRendererOn('close-app-confirm', () => {
      if (quitConfirmVisibleRef.current) {
        bridge.closeApp();
      } else {
        setQuitConfirmVisible(true);
      }
    });
    bridge.ipcRendererOn('app-version-mismatch', () => {
      setVersionMismatchVisible(true);
    });
    bridge.ipcRendererOn('show-upgrade-modal', (autoDownload) => {
      setUpgradeModalVisible(true);
      if (autoDownload) {
        setUpgradePhase('upgrading');
        bridge.downloadLatestRelease();
      } else {
        setUpgradePhase(upgradeAvailableRef.current ? 'wait-upgrade' : 'no-upgrade');
      }
    });
    bridge.ipcRendererOn('upgrade-download-progress', (downloadedMB, percentage) => {
      setUpgradePhase('upgrading');
      setUpgradeProgress({ downloadedMB, percentage });
    });
    bridge.ipcRendererOn('upgrade-download-finished', () => {
      setUpgradePhase('upgrade-finished');
    });
    bridge.ipcRendererOn('upgrade-download-error', () => {
      setUpgradePhase('upgrade-error');
    });
    bridge.ipcRendererOn('wireless-connect-confirm', (visible, deviceName) => {
      if (visible) {
        setConnectingDeviceId(null);
      }
      const resolvedName = deviceName ?? 'PICO Space Pro';
      setWirelessConfirm((prev) =>
        prev.visible === visible && prev.deviceName === resolvedName
          ? prev
          : visible
            ? { visible: true, deviceName: resolvedName }
            : CLOSED_WIRELESS_CONFIRM,
      );
    });
    bridge.ipcRendererOn('update-account-info', (_loggedIn, info) => {
      setAccountInfo(info);
    });
    bridge.ipcRendererOn('hardware-detect-finished', (specs) => {
      setDetectResults((prev) => ({
        systemSpecs: specs,
        steamvrInfo: prev?.steamvrInfo ?? { installed: false, path: '' },
      }));
    });
    bridge.ipcRendererOn('steamvr-detect-finished', (steamvr) => {
      setDetectResults((prev) => ({
        systemSpecs: prev?.systemSpecs ?? { detectStatus: 'not-detected', detectItems: [] },
        steamvrInfo: steamvr,
      }));
      setLinuxCapabilities((prev) => {
        if (!prev) {
          return prev;
        }
        const nextRegistered = steamvr.driverRegistered ?? prev.steamvrDriverRegistered;
        if (
          prev.steamvrInstalled === steamvr.installed &&
          prev.steamvrPath === steamvr.path &&
          prev.steamvrDriverRegistered === nextRegistered
        ) {
          return prev;
        }
        return {
          ...prev,
          steamvrInstalled: steamvr.installed,
          steamvrPath: steamvr.path,
          steamvrDriverRegistered: nextRegistered,
        };
      });
    });
    bridge.ipcRendererOn('steamvr-path-selected', (path) => {
      setDetectResults((prev) => ({
        systemSpecs: prev?.systemSpecs ?? { detectStatus: 'passed', detectItems: [] },
        steamvrInfo: { installed: Boolean(path), path },
      }));
    });
    bridge.ipcRendererOn('set-login-reminder-state', (isLoggedIn, isGuest) => {
      if (isLoggedIn || isGuest) {
        bridge.startSoftwareDetect();
      }
    });
    bridge.ipcRendererOn('set-service-state', (state) => {
      setServiceState((prev) =>
        prev.serviceStatus === state.serviceStatus &&
        prev.serviceUpdateRequired === state.serviceUpdateRequired
          ? prev
          : state,
      );
      if (bridge.platform() === 'darwin') {
        bridge.startPermissionDetect();
      }
    });
    bridge.ipcRendererOn('set-permission-state', () => {
      // Handled on macOS; Linux uses PipeWire / XDG Portals / udev diagnostics
    });
    bridge.ipcRendererOn('set-perf-panel-state', (enabled) => {
      setPerfPanelEnabled(enabled);
    });
    bridge.ipcRendererOn('update-desktop-streaming-statistics', (stats) => {
      bridge.logRendererStreamingPayload('desktop-streaming-statistics', stats);
      const merged = mergeDesktopStreamingStats(streamingStatsRef.current, stats);
      if (!areDesktopStreamingStatsEqual(streamingStatsRef.current, merged)) {
        streamingStatsRef.current = merged;
        setStreamingStats(merged);
      }
    });
    bridge.ipcRendererOn('update-desktop-streaming-hmd-event', (evt) => {
      bridge.logRendererStreamingPayload('desktop-streaming-hmd-event', evt);
      if (!areHmdEventsEqual(hmdEventRef.current, evt)) {
        hmdEventRef.current = evt;
        setHmdEvent(evt);
      }
    });
    bridge.ipcRendererOn('update-battery-info', (deviceType, side, percentage) => {
      const prev = batteryRef.current;
      const next: BatteryState =
        deviceType === 'kDeviceTypeHead'
          ? { ...prev, headset: percentage }
          : side === 'kSideLeft'
            ? { ...prev, leftController: percentage }
            : side === 'kSideRight'
              ? { ...prev, rightController: percentage }
              : { ...prev, leftController: percentage, rightController: percentage };
      if (!areBatteryStatesEqual(prev, next)) {
        batteryRef.current = next;
        setBattery(next);
      }
    });
    bridge.ipcRendererOn('update-network-interface', (iface, ips) => {
      setNetworkInterface(iface);
      setIpAddresses((prev) => (sameStringArray(prev, ips) ? prev : ips));
    });
    bridge.ipcRendererOn('update-dp-state', (connected) => {
      setDpConnected(connected);
    });
    bridge.ipcRendererOn('hmd-connect', (type, deviceName) => {
      setConnectType(type);
      setConnectedDeviceName(deviceName);
      setConnectingDeviceId(null);
      setWirelessConfirm(CLOSED_WIRELESS_CONFIRM);
      batteryRef.current = EMPTY_BATTERY;
      streamingStatsRef.current = null;
      hmdEventRef.current = null;
      setBattery(EMPTY_BATTERY);
      setStreamingStats(null);
      setHmdEvent(null);
      setDeviceFrame('connected');
      setNavTab('device');
      bridge.setCurrentPage(type === 3 ? 'USB_stream_success' : 'wireless_stream_success');
    });
    bridge.ipcRendererOn('hmd-disconnect', () => {
      streamingStatsRef.current = null;
      hmdEventRef.current = null;
      batteryRef.current = EMPTY_BATTERY;
      setStreamingStats(null);
      setHmdEvent(null);
      setBattery(EMPTY_BATTERY);
      setConnectedDeviceName('');
      setConnectingDeviceId(null);
      setWirelessConfirm(CLOSED_WIRELESS_CONFIRM);
      setDeviceFrame('connecting');
    });
    bridge.ipcRendererOn('set-device-frame-state', (frame) => {
      setDeviceFrame(frame);
    });
    bridge.ipcRendererOn('set-av1-option-state', (supported) => {
      setAv1Supported(supported);
    });
    bridge.ipcRendererOn('set-hevc-main10-option-state', (supported) => {
      setHevc10Supported(supported);
    });
    bridge.ipcRendererOn('set-restart-button-state', (running, activeCfg) => {
      setSteamvrRunning(running);
      setSteamvrConfig(activeCfg);
    });
    bridge.ipcRendererOn('enable-ft-settings', (enabled) => {
      setFtEnabled(enabled);
    });
    bridge.ipcRendererOn('set-dpvr-settings-enabled', (enabled) => {
      setDpvrControlsEnabled(enabled);
    });
    bridge.ipcRendererOn('set-settings-state', (incoming) => {
      const safe = sanitizeIncomingSettings(incoming);
      setSettings(safe);
      if (!preview.theme && (safe.general.theme === 'light' || safe.general.theme === 'dark')) {
        setTheme(safe.general.theme);
      }
    });
    bridge.ipcRendererOn('feedback-result', (res) => {
      if (res.label === 'frequency' || res.label === 'freqency') {
        showToast(
          'error',
          tRef.current('support.feedbackFreqError', { seconds: res.countDown ?? 60 }),
          2500,
        );
      } else if (res.label === 'success') {
        showToast('success', 'OK', 2000);
      } else {
        showToast('error', res.label, 2500);
      }
    });
    bridge.ipcRendererOn('set-main-page', (page: MainPageId) => {
      if (page === 'settings') {
        setNavTab('settings');
      } else if (page === 'support') {
        setNavTab('support');
      } else {
        setNavTab('device');
      }
    });
    bridge.ipcRendererOn('show-login-frame', () => {
      setNavTab('device');
    });
    bridge.ipcRendererOn('account-login-complete', () => {
      setNavTab('device');
    });
    bridge.ipcRendererOn('account-logout-complete', () => {
      setNavTab('device');
    });
    bridge.ipcRendererOn('update-upgrade-info', (info) => {
      setUpgradeInfo(info);
    });
    bridge.ipcRendererOn('update-gray-upgrade-info', (needUpdate, version) => {
      setGrayUpgradeInfo({ needUpdate, version });
    });
    bridge.ipcRendererOn('already-login', () => {
      showToast('info', tRef.current('nav.guestAccount'), 2000);
    });
    bridge.ipcRendererOn('change-language', (locale) => {
      void applyAppLanguage(locale);
    });

    const unsubDevices = ext?.onDevicesUpdated?.((devices) => {
      if (mountState.active) {
        setDiscoveredDevices(devices);
      }
    });
    const unsubDisplays = ext?.onDisplaysUpdated?.((displays) => {
      if (mountState.active) {
        setVirtualDisplays(displays);
      }
    });

    void (async () => {
      try {
        const [
          lang,
          ver,
          dpvrFlag,
          wiredFlag,
          gpu,
          cpu,
          perfFlag,
          discMode,
          ftStatus,
          isStreaming,
          detect,
          steamvrProc,
        ] = await Promise.all([
          bridge.getLanguage(),
          bridge.getAppVersion(),
          bridge.applyDpvrCloudSetting(),
          bridge.getCurrentWiredNetworkFlag(),
          bridge.getLocalGpuModel(),
          bridge.getLocalCpuModel(),
          bridge.getPerfPanelState(),
          bridge.getDiscoveryMode(),
          bridge.checkFtStatus(),
          bridge.checkStreamingStatus(),
          bridge.getDetectResults(),
          bridge.detectSteamvrProcess(),
        ]);
        if (!mountState.active) {
          return;
        }
        const effectiveLang = preview.lang ?? lang;
        await applyAppLanguage(effectiveLang);
        setAppVersion(ver);
        setDpvrVisible(dpvrFlag);
        setWiredNetworkFlag(wiredFlag);
        setLocalGpuModel(gpu);
        setLocalCpuModel(cpu);
        setPerfPanelEnabled(perfFlag);
        setDiscoveryMode(discMode);
        setFtEnabled(ftStatus);
        setDpvrControlsEnabled(!isStreaming);
        setDetectResults(detect);
        setSteamvrRunning(steamvrProc.processExists);
        setSteamvrConfig(steamvrProc.defaultStreamingConfig);
      } catch {
        // Fallback defaults remain active cleanly
      }

      if (ext) {
        try {
          const [devices, displays, report, caps] = await Promise.all([
            ext.getDiscoveredDevices(),
            ext.getVirtualDisplays(),
            ext.getLinuxDiagnostics(),
            getLinuxCapabilities(),
          ]);
          if (mountState.active) {
            setDiscoveredDevices(preview.preview === 'connect-idle' ? [] : devices);
            setVirtualDisplays(displays);
            setLinuxReport(report);
            setLinuxCapabilities(caps);
            setAv1Supported(caps.av1Supported);
            setHevc10Supported(caps.hdr10Supported);
            setDpConnected(caps.dpvrDetected);
          }
        } catch {
          // Optional Linux extensions may be partially implemented
        }
      }

      if (!mountState.active) {
        return;
      }
      bridge.notifyRendererReady();
      bridge.checkAccountInfo(false, 'initing sidebar components');
      bridge.startConnecting(typeof navigator !== 'undefined' ? navigator.onLine : true);

      // Standalone mock preview auto-scenario (zero effect in native shell)
      if (preview.preview === 'connected' && ext) {
        await ext.connectDevice('pico-4-ultra-usb');
      } else if (preview.preview === 'vst-modal') {
        setSettings((prev) =>
          applySettingsMutation(prev, 'lab', ['vstChromaKey'], {
            ...prev.lab.vstChromaKey,
            enabled: true,
          }),
        );
      } else if (preview.preview === 'auto-optimize-modal' && ext?.getOptimalConfig) {
        const isMounted = (): boolean => mountState.active;
        setAutoOptimizeOpen(true);
        setAutoOptimizeLoading(true);
        try {
          const rec = await ext.getOptimalConfig();
          if (isMounted()) {
            setAutoOptimizeRec(rec);
            setAutoOptimizeError(null);
          }
        } catch {
          if (isMounted()) {
            setAutoOptimizeError(tRef.current('autoOptimize.loadFailed'));
          }
        } finally {
          if (isMounted()) {
            setAutoOptimizeLoading(false);
          }
        }
      }
    })();

    return () => {
      mountedRef.current = false;
      mountState.active = false;
      unsubDevices?.();
      unsubDisplays?.();
      for (const timerId of timers.values()) {
        window.clearTimeout(timerId);
      }
      timers.clear();
      if (toastTimerRef.current !== null) {
        window.clearTimeout(toastTimerRef.current);
      }
      for (const ch of APP_LISTENER_CHANNELS) {
        bridge.removeIpcListeners(ch);
      }
    };
  }, [showToast]);

  const handleTopbarPointerDown = useCallback((event: ReactPointerEvent<HTMLElement>): void => {
    if (event.button > 0) {
      return;
    }
    const target = event.target as HTMLElement | null;
    if (target?.closest('button, a, input, [role="button"], [role="combobox"]')) {
      return;
    }
    startWindowDrag();
  }, []);

  const handleNavSelect = useCallback(
    (next: SidebarNavId): void => {
      setNavTab(next);
      if (next === 'settings') {
        apis.getSettingsState();
        apis.setCurrentPage('settings');
        apis.trackEnterSettingsEvent();
      } else if (next === 'support') {
        apis.setCurrentPage('help');
        apis.trackEnterSupportEvent();
      } else if (next === 'diagnostics') {
        apis.setCurrentPage('computer_configuration_detection');
        apis.startHardwareDetect();
        apis.startSteamvrDetect();
      }
    },
    [apis],
  );

  const handleMutateSetting = useCallback(
    (
      section: SettingsSection,
      keyPath: readonly string[],
      value: SettingMutationValue,
      mode: 'immediate' | 'debounce' | 'throttle',
    ): void => {
      const prev = settingsRef.current;
      const next = applySettingsMutation(prev, section, keyPath, value);
      settingsRef.current = next;
      setSettings(next);

      const timerKey = `${section}.${keyPath.join('.')}`;
      const existingTimer = debounceTimersRef.current.get(timerKey);
      if (existingTimer !== undefined) {
        window.clearTimeout(existingTimer);
        debounceTimersRef.current.delete(timerKey);
      }

      const flush = (): void => {
        debounceTimersRef.current.delete(timerKey);
        apis.updateSettings(settingsRef.current, section, keyPath, value);
        if (keyPath[0] === 'autoConnect' && typeof value === 'boolean') {
          apis.updateAutoConnectSetting(value);
        } else if (keyPath[0] === 'language' && typeof value === 'string') {
          apis.changeLanguage(value as LocaleCode);
        } else if (keyPath[0] === 'loginItem' && typeof value === 'boolean') {
          apis.updateLoginItemSettings(value);
        }
        if (
          section === 'game' &&
          (keyPath[0] === 'resolution' ||
            keyPath[0] === 'bitrate' ||
            keyPath[0] === 'codec' ||
            keyPath[0] === 'asw')
        ) {
          void apis
            .detectSteamvrProcess()
            .then((res) => {
              setSteamvrRunning(res.processExists);
              setSteamvrConfig(res.defaultStreamingConfig);
            })
            .catch(() => undefined);
        }
      };

      if (mode === 'immediate') {
        flush();
      } else if (mode === 'throttle') {
        const now = Date.now();
        const last = lastThrottleMapRef.current.get(timerKey) ?? 0;
        if (now - last >= 100) {
          lastThrottleMapRef.current.set(timerKey, now);
          flush();
        } else {
          const timerId = window.setTimeout(() => {
            lastThrottleMapRef.current.set(timerKey, Date.now());
            flush();
          }, 100);
          debounceTimersRef.current.set(timerKey, timerId);
        }
      } else {
        const timerId = window.setTimeout(flush, 500);
        debounceTimersRef.current.set(timerKey, timerId);
      }
    },
    [apis],
  );

  const handleResetScope = useCallback(
    (scope: 'game' | 'audio'): void => {
      for (const [key, timerId] of debounceTimersRef.current.entries()) {
        if (
          (scope === 'audio' && key.startsWith('audio.')) ||
          (scope === 'game' && (key.startsWith('game.') || key.startsWith('lab.')))
        ) {
          window.clearTimeout(timerId);
          debounceTimersRef.current.delete(key);
        }
      }
      const next =
        scope === 'game'
          ? createGameResetSettings(settingsRef.current)
          : createAudioResetSettings(settingsRef.current, platform);
      settingsRef.current = next;
      setSettings(next);
      apis.updateMultiSettings(next);
      if (scope === 'game') {
        void apis
          .detectSteamvrProcess()
          .then((res) => {
            setSteamvrRunning(res.processExists);
            setSteamvrConfig(res.defaultStreamingConfig);
          })
          .catch(() => undefined);
      }
    },
    [apis, platform],
  );

  const handleWirelessConfirmResult = useCallback(
    (allow: boolean) => {
      setWirelessConfirm((prev) => (prev.visible ? CLOSED_WIRELESS_CONFIRM : prev));
      apis.sendWirelessConnectConfirmResult(allow);
    },
    [apis],
  );

  const handleExportLogs = useCallback((): void => {
    void (async () => {
      setExportingLogs(true);
      try {
        const res = await apis.exportPcLogs(tRef.current('support.exportLogs'));
        if (res.status === 'success') {
          showToast('success', tRef.current('support.exportSuccess'), 4000);
        } else if (res.status !== 'cancelled') {
          showToast('error', tRef.current('support.exportFailed'), 4000);
        }
      } catch {
        showToast('error', tRef.current('support.exportFailed'), 4000);
      } finally {
        setExportingLogs(false);
      }
    })();
  }, [apis, showToast]);

  const handleOpenAutoOptimize = useCallback((): void => {
    autoOptimizeReqIdRef.current += 1;
    const reqId = autoOptimizeReqIdRef.current;
    setAutoOptimizeOpen(true);
    setAutoOptimizeLoading(true);
    setAutoOptimizeError(null);
    setAutoOptimizeRec(null);
    if (!linuxExt?.getOptimalConfig) {
      setAutoOptimizeLoading(false);
      setAutoOptimizeError(tRef.current('autoOptimize.loadFailed'));
      return;
    }
    void linuxExt
      .getOptimalConfig()
      .then((rec) => {
        if (autoOptimizeReqIdRef.current === reqId) {
          setAutoOptimizeRec(rec);
        }
      })
      .catch(() => {
        if (autoOptimizeReqIdRef.current === reqId) {
          setAutoOptimizeError(tRef.current('autoOptimize.loadFailed'));
        }
      })
      .finally(() => {
        if (autoOptimizeReqIdRef.current === reqId) {
          setAutoOptimizeLoading(false);
        }
      });
  }, [linuxExt]);

  const handleCloseAutoOptimize = useCallback((): void => {
    autoOptimizeReqIdRef.current += 1;
    setAutoOptimizeOpen(false);
    setAutoOptimizeLoading(false);
  }, []);

  const handleApplyAutoOptimize = useCallback((): void => {
    if (!linuxExt?.applyOptimalConfig) {
      return;
    }
    setAutoOptimizeApplying(true);
    void linuxExt
      .applyOptimalConfig()
      .then((res) => {
        setAutoOptimizeRec(res.recommendation);
        apis.getSettingsState();
        setAutoOptimizeOpen(false);
        showToast(
          res.applied ? 'success' : 'error',
          res.applied
            ? tRef.current('autoOptimize.appliedToast')
            : tRef.current('autoOptimize.applyFailedToast'),
          3500,
        );
      })
      .catch(() => {
        showToast('error', tRef.current('autoOptimize.applyFailedToast'), 3500);
      })
      .finally(() => {
        setAutoOptimizeApplying(false);
      });
  }, [apis, linuxExt, showToast]);

  // Stabilized ConnectedView callbacks
  const handleDisconnect = useCallback(() => {
    apis.stopConnecting();
  }, [apis]);

  const handleTogglePerfPanel = useCallback(
    (enabled: boolean) => {
      setPerfPanelEnabled(enabled);
      apis.updatePerfPanelState(enabled);
    },
    [apis],
  );

  const handleAddVirtualDisplay = useCallback(() => {
    void Promise.resolve(linuxExt?.addVirtualDisplay(2560, 1440, 90)).catch(() => undefined);
  }, [linuxExt]);

  const handleRemoveVirtualDisplay = useCallback(
    (id: string) => {
      void Promise.resolve(linuxExt?.removeVirtualDisplay(id)).catch(() => undefined);
    },
    [linuxExt],
  );

  const handleArrangeDisplays = useCallback(() => {
    void Promise.resolve(linuxExt?.arrangeDisplaysHorizontally()).catch(() => undefined);
  }, [linuxExt]);

  // Stabilized ConnectView callbacks
  const handleConnectDevice = useCallback(
    (id: string) => {
      setConnectingDeviceId(id);
      void Promise.resolve(linuxExt?.connectDevice(id))
        .catch(() => undefined)
        .finally(() => {
          setConnectingDeviceId((prev) => (prev === id ? null : prev));
        });
    },
    [linuxExt],
  );

  const handleConnectManualIp = useCallback(
    (ip: string) => {
      const token = `manual:${ip}`;
      setConnectingDeviceId(token);
      void Promise.resolve(linuxExt?.connectManualIp(ip))
        .catch(() => undefined)
        .finally(() => {
          setConnectingDeviceId((prev) => (prev === token ? null : prev));
        });
    },
    [linuxExt],
  );

  const handleRecheckService = useCallback(() => {
    apis.startSoftwareDetect();
  }, [apis]);

  const handleReinstallService = useCallback(() => {
    apis.reinstallService();
  }, [apis]);

  const handleOpenTroubleshoot = useCallback(() => {
    apis.openExternalLink('https://github.com/mFallW1nd/OpenPICOConnect');
  }, [apis]);

  // Stabilized SettingsView callbacks
  const handleSettingsTabChange = useCallback(
    (nextTab: SettingsTabId) => {
      apis.trackLeaveSettingsTabEvent(settingsTabRef.current);
      setSettingsTab(nextTab);
      apis.trackEnterSettingsTabEvent(nextTab);
      if (nextTab === 'game') {
        apis.getSettingsState();
      }
    },
    [apis],
  );

  const handleThemeChange = useCallback(
    (nextTheme: AppTheme) => {
      setTheme(nextTheme);
      handleMutateSetting('general', ['theme'], nextTheme, 'immediate');
    },
    [handleMutateSetting],
  );

  const handleDiscoveryModeChange = useCallback(
    (mode: DiscoveryMode) => {
      setDiscoveryMode(mode);
      apis.saveDiscoveryMode(mode);
    },
    [apis],
  );

  const handleClearTrustedDevices = useCallback(() => {
    showToast('success', tRef.current('settings.trustedDevicesCleared'), 2500);
  }, [showToast]);

  const handleRestartSteamVR = useCallback(() => {
    apis.restartSteamVR();
  }, [apis]);

  const handleCheckUpdate = useCallback(() => {
    void Promise.resolve(apis.checkAppUpdate()).catch(() => undefined);
    void Promise.resolve(apis.showUpgradeModal(false)).catch(() => undefined);
  }, [apis]);

  const handleUpdateXrRuntime = useCallback(
    async (runtime: XrRuntimeType): Promise<boolean> => {
      const ok = await apis.updateXrRuntime(runtime);
      if (ok) {
        const next = applySettingsMutation(settingsRef.current, 'lab', ['runtime'], runtime);
        settingsRef.current = next;
        setSettings(next);
      }
      return ok;
    },
    [apis],
  );

  const handleInstallSteamvrDriver = useCallback(() => {
    const isMounted = (): boolean => mountedRef.current;
    void (async () => {
      setSteamvrDriverBusy(true);
      try {
        const res = await installSteamvrDriver();
        if (!isMounted()) {
          return;
        }
        try {
          const caps = await getLinuxCapabilities();
          if (isMounted()) {
            setLinuxCapabilities(caps);
          }
        } catch {
          if (isMounted()) {
            setLinuxCapabilities((prev) =>
              prev && prev.steamvrDriverRegistered !== res.registered
                ? { ...prev, steamvrDriverRegistered: res.registered }
                : prev,
            );
          }
        }
        if (isMounted()) {
          showToast(
            res.ok ? 'success' : 'error',
            res.ok
              ? tRef.current('settings.steamvrDriverInstalledToast')
              : res.message || tRef.current('settings.steamvrDriverActionFailed'),
            3500,
          );
        }
      } catch {
        if (isMounted()) {
          showToast('error', tRef.current('settings.steamvrDriverActionFailed'), 3500);
        }
      } finally {
        if (isMounted()) {
          setSteamvrDriverBusy(false);
        }
      }
    })();
  }, [showToast]);

  const handleUninstallSteamvrDriver = useCallback(() => {
    const isMounted = (): boolean => mountedRef.current;
    void (async () => {
      setSteamvrDriverBusy(true);
      try {
        const res = await uninstallSteamvrDriver();
        if (!isMounted()) {
          return;
        }
        try {
          const caps = await getLinuxCapabilities();
          if (isMounted()) {
            setLinuxCapabilities(caps);
          }
        } catch {
          if (isMounted()) {
            setLinuxCapabilities((prev) =>
              prev && prev.steamvrDriverRegistered !== res.registered
                ? { ...prev, steamvrDriverRegistered: res.registered }
                : prev,
            );
          }
        }
        if (isMounted()) {
          showToast(
            res.ok ? 'success' : 'error',
            res.ok
              ? tRef.current('settings.steamvrDriverUninstalledToast')
              : res.message || tRef.current('settings.steamvrDriverActionFailed'),
            3500,
          );
        }
      } catch {
        if (isMounted()) {
          showToast('error', tRef.current('settings.steamvrDriverActionFailed'), 3500);
        }
      } finally {
        if (isMounted()) {
          setSteamvrDriverBusy(false);
        }
      }
    })();
  }, [showToast]);

  const handleProbeDpvr = useCallback(() => {
    const isMounted = (): boolean => mountedRef.current;
    void (async () => {
      setDpvrProbing(true);
      try {
        const res = await probeDpvr();
        if (!isMounted()) {
          return;
        }
        setDpConnected(res.detected);
        setLinuxCapabilities((prev) => {
          if (!prev) {
            return prev;
          }
          if (prev.dpvrDetected === res.detected && prev.dpvrDisplayName === res.displayName) {
            return prev;
          }
          return {
            ...prev,
            dpvrDetected: res.detected,
            dpvrDisplayName: res.displayName,
          };
        });
      } catch {
        if (isMounted()) {
          showToast('error', tRef.current('settings.dpvrProbeFailed'), 3500);
        }
      } finally {
        if (isMounted()) {
          setDpvrProbing(false);
        }
      }
    })();
  }, [showToast]);

  // Stabilized DiagnosticsView callbacks
  const handleRecheckAll = useCallback(() => {
    apis.startHardwareDetect();
    apis.startSteamvrDetect();
    void Promise.resolve(linuxExt?.getLinuxDiagnostics())
      .then((report) => {
        if (report) {
          setLinuxReport(report);
        }
      })
      .catch(() => undefined);
    void getLinuxCapabilities()
      .then((caps) => {
        setLinuxCapabilities(caps);
      })
      .catch(() => undefined);
  }, [apis, linuxExt]);

  const handleSelectSteamvrPath = useCallback(
    (path: string) => {
      apis.selectSteamvrPath(path);
    },
    [apis],
  );

  const handleRestartService = useCallback(() => {
    void (async () => {
      if (!linuxExt) {
        apis.startSoftwareDetect();
        return;
      }
      try {
        const nextState = await linuxExt.restartDaemon();
        setServiceState(nextState);
        const healthy = nextState.serviceStatus === 0 && !nextState.serviceUpdateRequired;
        showToast(
          healthy ? 'success' : 'error',
          healthy
            ? tRef.current('diagnostics.serviceRestarted')
            : tRef.current('diagnostics.serviceRestartFailed'),
          3000,
        );
        const report = await linuxExt.getLinuxDiagnostics();
        setLinuxReport(report);
      } catch {
        showToast('error', tRef.current('diagnostics.serviceRestartFailed'), 3000);
      }
    })();
  }, [apis, linuxExt, showToast]);

  // Stabilized SupportView callbacks
  const handleOpenHelpCenter = useCallback(() => {
    apis.openExternalLink('https://github.com/mFallW1nd/OpenPICOConnect#readme');
  }, [apis]);

  const handleOpenCommunity = useCallback(() => {
    apis.openExternalLink('https://github.com/mFallW1nd/OpenPICOConnect/issues');
  }, [apis]);

  const handleOpenFeedbackGroup = useCallback(() => {
    void apis
      .getFeedbackGroupLink()
      .then((url) => {
        apis.openExternalLink(url.trim() || 'https://github.com/mFallW1nd/OpenPICOConnect');
      })
      .catch(() => {
        apis.openExternalLink('https://github.com/mFallW1nd/OpenPICOConnect');
      });
  }, [apis]);

  // Stabilized GlobalModals callbacks
  const handleCloseToTrayResult = useCallback(
    (minimize: boolean) => {
      setCloseToTrayVisible(false);
      apis.closeAppToTray(minimize);
    },
    [apis],
  );

  const handleQuitConfirmCancel = useCallback(() => {
    setQuitConfirmVisible(false);
    apis.trackCloseConfirmPopupEvent('cancel');
  }, [apis]);

  const handleQuitConfirmAgree = useCallback(() => {
    setQuitConfirmVisible(false);
    apis.trackCloseConfirmPopupEvent('agree');
    apis.closeApp();
  }, [apis]);

  const handleVersionMismatchClose = useCallback(() => {
    setVersionMismatchVisible(false);
  }, []);

  const handleVersionMismatchUpdate = useCallback(() => {
    setVersionMismatchVisible(false);
    void Promise.resolve(apis.showUpgradeModal(true)).catch(() => undefined);
  }, [apis]);

  const handleUpgradeClose = useCallback(() => {
    setUpgradeModalVisible(false);
  }, []);

  const handleDownloadUpdate = useCallback(() => {
    setUpgradePhase('upgrading');
    apis.downloadLatestRelease();
  }, [apis]);

  const handleInstallUpdate = useCallback(() => {
    setUpgradeModalVisible(false);
    apis.installLatestRelease();
  }, [apis]);

  const handleRedownloadUpdate = useCallback(() => {
    setUpgradePhase('upgrading');
    apis.redownloadLatestRelease();
  }, [apis]);

  const connectionPhase: ConnectionPhase = useMemo(
    () =>
      deviceFrame === 'connected'
        ? 'connected'
        : wirelessConfirm.visible
          ? 'confirming'
          : connectingDeviceId !== null
            ? 'connecting'
            : discoveredDevices.length > 0
              ? 'discovering'
              : 'disconnected',
    [deviceFrame, wirelessConfirm.visible, connectingDeviceId, discoveredDevices.length],
  );

  const hasUpdate = Boolean(upgradeInfo?.needUpdate || grayUpgradeInfo?.needUpdate);
  const previewOpenDropdown =
    previewParams.preview === 'settings-dropdown' ? 'resolution' : undefined;
  const previewOpenVstModal = previewParams.preview === 'vst-modal';

  return (
    <div className="app-viewport">
      <div className={`app-shell${customTitlebar ? ' frameless-edge' : ''}`}>
        {/* TopBar Drag Strip — Custom SVG Minimize/Close buttons ONLY when hasCustomTitlebar === true */}
        {customTitlebar ? (
          <header className="app-topbar" onPointerDown={handleTopbarPointerDown}>
            <div className="app-topbar-actions">
              <button
                type="button"
                className="window-ctrl-btn"
                aria-label="Minimize"
                onClick={() => apis.appMinimize()}
              >
                <WindowMinimizeIcon size={12} />
              </button>
              <button
                type="button"
                className="window-ctrl-btn danger"
                aria-label="Close"
                onClick={() => apis.closeAppCheck()}
              >
                <WindowCloseIcon size={12} />
              </button>
            </div>
          </header>
        ) : null}

        {/* Calm Borderless Left Sidebar (272 × 600 px) */}
        <aside className="app-sidebar">
          <div className="sidebar-brand">
            <BrandLogoIcon size={28} />
            <div className="sidebar-brand-copy">
              <span className="sidebar-brand-title">{t('brand.title')}</span>
              <span className="sidebar-brand-ver">
                {t('brand.versionPrefix')}
                {appVersion}
              </span>
            </div>
          </div>

          <nav className="sidebar-nav" aria-label="Main navigation">
            <button
              type="button"
              className={`sidebar-nav-item${navTab === 'device' ? ' active' : ''}`}
              aria-current={navTab === 'device' ? 'page' : undefined}
              onClick={() => handleNavSelect('device')}
            >
              <span className="sidebar-nav-icon">
                <DeviceNavIcon size={16} />
              </span>
              <span>{t('nav.devices')}</span>
            </button>
            <button
              type="button"
              className={`sidebar-nav-item${navTab === 'settings' ? ' active' : ''}`}
              aria-current={navTab === 'settings' ? 'page' : undefined}
              onClick={() => handleNavSelect('settings')}
            >
              <span className="sidebar-nav-icon">
                <SettingsNavIcon size={16} />
              </span>
              <span>{t('nav.settings')}</span>
              {hasUpdate ? <span className="nav-update-dot" /> : null}
            </button>
            <button
              type="button"
              className={`sidebar-nav-item${navTab === 'diagnostics' ? ' active' : ''}`}
              aria-current={navTab === 'diagnostics' ? 'page' : undefined}
              onClick={() => handleNavSelect('diagnostics')}
            >
              <span className="sidebar-nav-icon">
                <DiagnosticsNavIcon size={16} />
              </span>
              <span>{t('nav.diagnostics')}</span>
            </button>
            <button
              type="button"
              className={`sidebar-nav-item${navTab === 'support' ? ' active' : ''}`}
              aria-current={navTab === 'support' ? 'page' : undefined}
              onClick={() => handleNavSelect('support')}
            >
              <span className="sidebar-nav-icon">
                <SupportNavIcon size={16} />
              </span>
              <span>{t('nav.support')}</span>
            </button>
          </nav>

          <div className="sidebar-account-row">
            <span className="sidebar-account-avatar">
              <UserAvatarIcon size={14} />
            </span>
            <span className="sidebar-account-label">
              {accountInfo?.name || t('nav.guestAccount')}
            </span>
          </div>
        </aside>

        {/* Right Main Content Pane (718 × 600 px) */}
        <main className="app-main">
          {navTab === 'device' && deviceFrame === 'connected' ? (
            <ConnectedView
              platform={platform}
              connectType={connectType}
              deviceName={connectedDeviceName}
              battery={battery}
              autoBitrate={settings.game.autoBitrate}
              perfPanelEnabled={perfPanelEnabled}
              stats={streamingStats}
              hmdEvent={hmdEvent}
              wiredNetworkFlag={wiredNetworkFlag}
              localGpuModel={localGpuModel}
              localCpuModel={localCpuModel}
              virtualDisplays={virtualDisplays}
              onDisconnect={handleDisconnect}
              onTogglePerfPanel={handleTogglePerfPanel}
              onAddVirtualDisplay={handleAddVirtualDisplay}
              onRemoveVirtualDisplay={handleRemoveVirtualDisplay}
              onArrangeDisplays={handleArrangeDisplays}
            />
          ) : null}

          {navTab === 'device' && deviceFrame !== 'connected' ? (
            <ConnectView
              connectionPhase={connectionPhase}
              connectingDeviceId={connectingDeviceId}
              serviceState={serviceState}
              networkInterface={networkInterface}
              ipAddresses={ipAddresses}
              dpConnected={dpConnected}
              discoveredDevices={discoveredDevices}
              onConnectDevice={handleConnectDevice}
              onConnectManualIp={handleConnectManualIp}
              onRecheckService={handleRecheckService}
              onReinstallService={handleReinstallService}
              onOpenTroubleshoot={handleOpenTroubleshoot}
            />
          ) : null}

          {navTab === 'settings' ? (
            <SettingsView
              platform={platform}
              settings={settings}
              activeTab={settingsTab}
              theme={theme}
              discoveryMode={discoveryMode}
              appVersion={appVersion}
              hasUpdate={hasUpdate}
              av1Supported={av1Supported}
              hevc10Supported={hevc10Supported}
              ftEnabled={ftEnabled}
              dpvrVisible={dpvrVisible}
              dpvrControlsEnabled={dpvrControlsEnabled}
              steamvrRunning={steamvrRunning}
              steamvrConfig={steamvrConfig}
              linuxCapabilities={linuxCapabilities}
              steamvrDriverBusy={steamvrDriverBusy}
              dpvrProbing={dpvrProbing}
              previewOpenDropdown={previewOpenDropdown}
              previewOpenVstModal={previewOpenVstModal}
              onTabChange={handleSettingsTabChange}
              onThemeChange={handleThemeChange}
              onDiscoveryModeChange={handleDiscoveryModeChange}
              onMutateSetting={handleMutateSetting}
              onResetScope={handleResetScope}
              onOpenAutoOptimize={handleOpenAutoOptimize}
              onClearTrustedDevices={handleClearTrustedDevices}
              onRestartSteamVR={handleRestartSteamVR}
              onCheckUpdate={handleCheckUpdate}
              onUpdateXrRuntime={handleUpdateXrRuntime}
              onInstallSteamvrDriver={handleInstallSteamvrDriver}
              onUninstallSteamvrDriver={handleUninstallSteamvrDriver}
              onProbeDpvr={handleProbeDpvr}
            />
          ) : null}

          {navTab === 'diagnostics' ? (
            <DiagnosticsView
              detectResults={detectResults}
              linuxReport={linuxReport}
              linuxCapabilities={linuxCapabilities}
              serviceState={serviceState}
              dpvrProbing={dpvrProbing}
              onRecheckAll={handleRecheckAll}
              onOpenAutoOptimize={handleOpenAutoOptimize}
              onSelectSteamvrPath={handleSelectSteamvrPath}
              onRestartService={handleRestartService}
              onProbeDpvr={handleProbeDpvr}
            />
          ) : null}

          {navTab === 'support' ? (
            <SupportView
              exportingLogs={exportingLogs}
              onOpenHelpCenter={handleOpenHelpCenter}
              onOpenCommunity={handleOpenCommunity}
              onExportLogs={handleExportLogs}
              onOpenFeedbackGroup={handleOpenFeedbackGroup}
            />
          ) : null}
        </main>

        <GlobalModals
          platform={platform}
          appVersion={appVersion}
          wirelessConfirm={wirelessConfirm}
          onWirelessConfirmResult={handleWirelessConfirmResult}
          closeToTrayVisible={closeToTrayVisible}
          onCloseToTrayResult={handleCloseToTrayResult}
          quitConfirmVisible={quitConfirmVisible}
          onQuitConfirmCancel={handleQuitConfirmCancel}
          onQuitConfirmAgree={handleQuitConfirmAgree}
          versionMismatchVisible={versionMismatchVisible}
          onVersionMismatchClose={handleVersionMismatchClose}
          onVersionMismatchUpdate={handleVersionMismatchUpdate}
          upgradeModalVisible={upgradeModalVisible}
          upgradePhase={upgradePhase}
          upgradeProgress={upgradeProgress}
          upgradeInfo={upgradeInfo}
          grayUpgradeInfo={grayUpgradeInfo}
          onUpgradeClose={handleUpgradeClose}
          onDownloadUpdate={handleDownloadUpdate}
          onInstallUpdate={handleInstallUpdate}
          onRedownloadUpdate={handleRedownloadUpdate}
        />

        <AutoOptimizeModal
          visible={autoOptimizeOpen}
          loading={autoOptimizeLoading}
          applying={autoOptimizeApplying}
          error={autoOptimizeError}
          recommendation={autoOptimizeRec}
          onClose={handleCloseAutoOptimize}
          onApply={handleApplyAutoOptimize}
        />

        {toast ? (
          <div
            className={`toast-banner ${toast.kind}`}
            role="status"
            aria-live="polite"
            data-testid="app-toast"
          >
            {toast.text}
          </div>
        ) : null}
      </div>
    </div>
  );
}
