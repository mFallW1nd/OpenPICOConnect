import {
  useCallback,
  useEffect,
  useLayoutEffect,
  useRef,
  useState,
  type PointerEvent as ReactPointerEvent,
  type ReactElement,
} from 'react';
import { useTranslation } from 'react-i18next';
import {
  APP_LISTENER_CHANNELS,
  getApis,
  getLinuxExtensions,
  hasCustomTitlebar,
  isMockBridge,
  setNativeThemeBackground,
  startWindowDrag,
  type AccountInfo,
  type AppTheme,
  type DesktopStreamingHmdEvent,
  type DesktopStreamingStats,
  type DetectResultsPayload,
  type DeviceFrameState,
  type DiscoveredDevice,
  type DiscoveryMode,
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
  const previewParams = readMockPreviewParams(mockMode);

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
  const [exportingLogs, setExportingLogs] = useState(false);
  const [toast, setToast] = useState<ToastState | null>(null);

  // Global modal states
  const [closeToTrayVisible, setCloseToTrayVisible] = useState(false);
  const [quitConfirmVisible, setQuitConfirmVisible] = useState(false);
  const [versionMismatchVisible, setVersionMismatchVisible] = useState(false);
  const [wirelessConfirm, setWirelessConfirm] = useState({
    visible: false,
    deviceName: 'PICO Space Pro',
  });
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
  const debounceTimersRef = useRef<Map<string, number>>(new Map());
  const lastThrottleMapRef = useRef<Map<string, number>>(new Map());
  const toastTimerRef = useRef<number | null>(null);
  const autoOptimizeReqIdRef = useRef(0);
  const quitConfirmVisibleRef = useRef(false);
  const upgradeAvailableRef = useRef(false);
  const settingsRef = useRef(settings);
  const tRef = useRef(t);

  quitConfirmVisibleRef.current = quitConfirmVisible;
  upgradeAvailableRef.current = Boolean(upgradeInfo?.needUpdate || grayUpgradeInfo?.needUpdate);
  settingsRef.current = settings;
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
      setWirelessConfirm({
        visible,
        deviceName: deviceName ?? 'PICO Space Pro',
      });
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
      setServiceState(state);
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
      setStreamingStats((prev) => mergeDesktopStreamingStats(prev, stats));
    });
    bridge.ipcRendererOn('update-desktop-streaming-hmd-event', (evt) => {
      bridge.logRendererStreamingPayload('desktop-streaming-hmd-event', evt);
      setHmdEvent(evt);
    });
    bridge.ipcRendererOn('update-battery-info', (deviceType, side, percentage) => {
      setBattery((prev) => {
        if (deviceType === 'kDeviceTypeHead') {
          return { ...prev, headset: percentage };
        }
        if (side === 'kSideLeft') {
          return { ...prev, leftController: percentage };
        }
        if (side === 'kSideRight') {
          return { ...prev, rightController: percentage };
        }
        return { ...prev, leftController: percentage, rightController: percentage };
      });
    });
    bridge.ipcRendererOn('update-network-interface', (iface, ips) => {
      setNetworkInterface(iface);
      setIpAddresses(ips);
    });
    bridge.ipcRendererOn('update-dp-state', (connected) => {
      setDpConnected(connected);
    });
    bridge.ipcRendererOn('hmd-connect', (type, deviceName) => {
      setConnectType(type);
      setConnectedDeviceName(deviceName);
      setConnectingDeviceId(null);
      setWirelessConfirm({ visible: false, deviceName: 'PICO Space Pro' });
      setBattery(EMPTY_BATTERY);
      setStreamingStats(null);
      setHmdEvent(null);
      setDeviceFrame('connected');
      setNavTab('device');
      bridge.setCurrentPage(type === 3 ? 'USB_stream_success' : 'wireless_stream_success');
    });
    bridge.ipcRendererOn('hmd-disconnect', () => {
      setStreamingStats(null);
      setHmdEvent(null);
      setBattery(EMPTY_BATTERY);
      setConnectedDeviceName('');
      setConnectingDeviceId(null);
      setWirelessConfirm({ visible: false, deviceName: 'PICO Space Pro' });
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
          const [devices, displays, report] = await Promise.all([
            ext.getDiscoveredDevices(),
            ext.getVirtualDisplays(),
            ext.getLinuxDiagnostics(),
          ]);
          if (mountState.active) {
            setDiscoveredDevices(preview.preview === 'connect-idle' ? [] : devices);
            setVirtualDisplays(displays);
            setLinuxReport(report);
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

  const handleTopbarPointerDown = (event: ReactPointerEvent<HTMLElement>): void => {
    if (event.button > 0) {
      return;
    }
    const target = event.target as HTMLElement | null;
    if (target?.closest('button, a, input, [role="button"], [role="combobox"]')) {
      return;
    }
    startWindowDrag();
  };

  const handleNavSelect = (next: SidebarNavId): void => {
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
  };

  const handleMutateSetting = (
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
  };

  const handleResetScope = (scope: 'game' | 'audio'): void => {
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
  };

  const handleWirelessConfirmResult = useCallback(
    (allow: boolean) => {
      setWirelessConfirm((prev) => ({ ...prev, visible: false }));
      apis.sendWirelessConnectConfirmResult(allow);
    },
    [apis],
  );

  const handleExportLogs = async (): Promise<void> => {
    setExportingLogs(true);
    try {
      const res = await apis.exportPcLogs(t('support.exportLogs'));
      if (res.status === 'success') {
        showToast('success', t('support.exportSuccess'), 4000);
      } else if (res.status !== 'cancelled') {
        showToast('error', t('support.exportFailed'), 4000);
      }
    } catch {
      showToast('error', t('support.exportFailed'), 4000);
    } finally {
      setExportingLogs(false);
    }
  };

  const handleOpenAutoOptimize = (): void => {
    autoOptimizeReqIdRef.current += 1;
    const reqId = autoOptimizeReqIdRef.current;
    setAutoOptimizeOpen(true);
    setAutoOptimizeLoading(true);
    setAutoOptimizeError(null);
    setAutoOptimizeRec(null);
    if (!linuxExt?.getOptimalConfig) {
      setAutoOptimizeLoading(false);
      setAutoOptimizeError(t('autoOptimize.loadFailed'));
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
  };

  const handleApplyAutoOptimize = (): void => {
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
  };

  const connectionPhase: ConnectionPhase =
    deviceFrame === 'connected'
      ? 'connected'
      : wirelessConfirm.visible
        ? 'confirming'
        : connectingDeviceId !== null
          ? 'connecting'
          : discoveredDevices.length > 0
            ? 'discovering'
            : 'disconnected';

  const hasUpdate = Boolean(upgradeInfo?.needUpdate || grayUpgradeInfo?.needUpdate);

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
              onDisconnect={() => apis.stopConnecting()}
              onTogglePerfPanel={(enabled) => {
                setPerfPanelEnabled(enabled);
                apis.updatePerfPanelState(enabled);
              }}
              onAddVirtualDisplay={() => {
                void Promise.resolve(linuxExt?.addVirtualDisplay(2560, 1440, 90)).catch(
                  () => undefined,
                );
              }}
              onRemoveVirtualDisplay={(id) => {
                void Promise.resolve(linuxExt?.removeVirtualDisplay(id)).catch(() => undefined);
              }}
              onArrangeDisplays={() => {
                void Promise.resolve(linuxExt?.arrangeDisplaysHorizontally()).catch(
                  () => undefined,
                );
              }}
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
              onConnectDevice={(id) => {
                setConnectingDeviceId(id);
                void Promise.resolve(linuxExt?.connectDevice(id))
                  .catch(() => undefined)
                  .finally(() => {
                    setConnectingDeviceId((prev) => (prev === id ? null : prev));
                  });
              }}
              onConnectManualIp={(ip) => {
                const token = `manual:${ip}`;
                setConnectingDeviceId(token);
                void Promise.resolve(linuxExt?.connectManualIp(ip))
                  .catch(() => undefined)
                  .finally(() => {
                    setConnectingDeviceId((prev) => (prev === token ? null : prev));
                  });
              }}
              onRecheckService={() => apis.startSoftwareDetect()}
              onReinstallService={() => apis.reinstallService()}
              onOpenTroubleshoot={() =>
                apis.openExternalLink('https://github.com/mFallW1nd/OpenPICOConnect')
              }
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
              previewOpenDropdown={
                previewParams.preview === 'settings-dropdown' ? 'resolution' : undefined
              }
              previewOpenVstModal={previewParams.preview === 'vst-modal'}
              onTabChange={(nextTab) => {
                apis.trackLeaveSettingsTabEvent(settingsTab);
                setSettingsTab(nextTab);
                apis.trackEnterSettingsTabEvent(nextTab);
                if (nextTab === 'game') {
                  apis.getSettingsState();
                }
              }}
              onThemeChange={(nextTheme: AppTheme) => {
                setTheme(nextTheme);
                handleMutateSetting('general', ['theme'], nextTheme, 'immediate');
              }}
              onDiscoveryModeChange={(mode) => {
                setDiscoveryMode(mode);
                apis.saveDiscoveryMode(mode);
              }}
              onMutateSetting={handleMutateSetting}
              onResetScope={handleResetScope}
              onOpenAutoOptimize={handleOpenAutoOptimize}
              onClearTrustedDevices={() =>
                showToast('success', t('settings.trustedDevicesCleared'), 2500)
              }
              onRestartSteamVR={() => apis.restartSteamVR()}
              onCheckUpdate={() => {
                void Promise.resolve(apis.checkAppUpdate()).catch(() => undefined);
                void Promise.resolve(apis.showUpgradeModal(false)).catch(() => undefined);
              }}
              onUpdateXrRuntime={async (runtime: XrRuntimeType) => {
                const ok = await apis.updateXrRuntime(runtime);
                if (ok) {
                  const next = applySettingsMutation(
                    settingsRef.current,
                    'lab',
                    ['runtime'],
                    runtime,
                  );
                  settingsRef.current = next;
                  setSettings(next);
                }
                return ok;
              }}
            />
          ) : null}

          {navTab === 'diagnostics' ? (
            <DiagnosticsView
              detectResults={detectResults}
              linuxReport={linuxReport}
              serviceState={serviceState}
              onRecheckAll={() => {
                apis.startHardwareDetect();
                apis.startSteamvrDetect();
                void Promise.resolve(linuxExt?.getLinuxDiagnostics())
                  .then((report) => {
                    if (report) {
                      setLinuxReport(report);
                    }
                  })
                  .catch(() => undefined);
              }}
              onOpenAutoOptimize={handleOpenAutoOptimize}
              onSelectSteamvrPath={(path) => apis.selectSteamvrPath(path)}
              onRestartService={() => {
                void (async () => {
                  if (!linuxExt) {
                    apis.startSoftwareDetect();
                    return;
                  }
                  try {
                    const nextState = await linuxExt.restartDaemon();
                    setServiceState(nextState);
                    const healthy =
                      nextState.serviceStatus === 0 && !nextState.serviceUpdateRequired;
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
              }}
            />
          ) : null}

          {navTab === 'support' ? (
            <SupportView
              exportingLogs={exportingLogs}
              onOpenHelpCenter={() =>
                apis.openExternalLink('https://github.com/mFallW1nd/OpenPICOConnect#readme')
              }
              onOpenCommunity={() =>
                apis.openExternalLink('https://github.com/mFallW1nd/OpenPICOConnect/issues')
              }
              onExportLogs={() => {
                void handleExportLogs();
              }}
              onOpenFeedbackGroup={() => {
                void apis
                  .getFeedbackGroupLink()
                  .then((url) => {
                    apis.openExternalLink(
                      url.trim() || 'https://github.com/mFallW1nd/OpenPICOConnect',
                    );
                  })
                  .catch(() => {
                    apis.openExternalLink('https://github.com/mFallW1nd/OpenPICOConnect');
                  });
              }}
            />
          ) : null}
        </main>

        <GlobalModals
          platform={platform}
          appVersion={appVersion}
          wirelessConfirm={wirelessConfirm}
          onWirelessConfirmResult={handleWirelessConfirmResult}
          closeToTrayVisible={closeToTrayVisible}
          onCloseToTrayResult={(minimize) => {
            setCloseToTrayVisible(false);
            apis.closeAppToTray(minimize);
          }}
          quitConfirmVisible={quitConfirmVisible}
          onQuitConfirmCancel={() => {
            setQuitConfirmVisible(false);
            apis.trackCloseConfirmPopupEvent('cancel');
          }}
          onQuitConfirmAgree={() => {
            setQuitConfirmVisible(false);
            apis.trackCloseConfirmPopupEvent('agree');
            apis.closeApp();
          }}
          versionMismatchVisible={versionMismatchVisible}
          onVersionMismatchClose={() => setVersionMismatchVisible(false)}
          onVersionMismatchUpdate={() => {
            setVersionMismatchVisible(false);
            void apis.showUpgradeModal(true);
          }}
          upgradeModalVisible={upgradeModalVisible}
          upgradePhase={upgradePhase}
          upgradeProgress={upgradeProgress}
          upgradeInfo={upgradeInfo}
          grayUpgradeInfo={grayUpgradeInfo}
          onUpgradeClose={() => setUpgradeModalVisible(false)}
          onDownloadUpdate={() => {
            setUpgradePhase('upgrading');
            apis.downloadLatestRelease();
          }}
          onInstallUpdate={() => {
            setUpgradeModalVisible(false);
            apis.installLatestRelease();
          }}
          onRedownloadUpdate={() => {
            setUpgradePhase('upgrading');
            apis.redownloadLatestRelease();
          }}
        />

        <AutoOptimizeModal
          visible={autoOptimizeOpen}
          loading={autoOptimizeLoading}
          applying={autoOptimizeApplying}
          error={autoOptimizeError}
          recommendation={autoOptimizeRec}
          onClose={() => {
            autoOptimizeReqIdRef.current += 1;
            setAutoOptimizeOpen(false);
            setAutoOptimizeLoading(false);
          }}
          onApply={handleApplyAutoOptimize}
        />

        {toast ? (
          <div className={`toast-banner ${toast.kind}`} role="status" data-testid="app-toast">
            {toast.text}
          </div>
        ) : null}
      </div>
    </div>
  );
}
