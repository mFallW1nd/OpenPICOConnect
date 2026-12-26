import { useCallback, useEffect, useRef, useState, type ReactElement } from 'react';
import { useTranslation } from 'react-i18next';
import {
  APP_LISTENER_CHANNELS,
  getApis,
  getLinuxExtensions,
  isMockBridge,
  type AccountInfo,
  type DesktopStreamingHmdEvent,
  type DesktopStreamingStats,
  type DetectResultsPayload,
  type DeviceFrameState,
  type DiscoveredDevice,
  type DiscoveryMode,
  type LinuxDiagnosticsReport,
  type LocaleCode,
  type MainPageId,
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
} from '../components/Icons';
import {
  applySettingsMutation,
  createAudioResetSettings,
  createDefaultSettings,
  createGameResetSettings,
} from '../domain/settings';
import { applyAppLanguage } from '../i18n';
import { GlobalModals, type UpgradeModalPhase } from './components/GlobalModals';
import { ConnectedView, type BatteryState } from './views/ConnectedView';
import { ConnectView, type ConnectionPhase } from './views/ConnectView';
import { DiagnosticsView } from './views/DiagnosticsView';
import { SettingsView } from './views/SettingsView';
import { SupportView } from './views/SupportView';

const EMPTY_BATTERY: BatteryState = {
  headset: null,
  leftController: null,
  rightController: null,
};

type SidebarNavId = 'device' | 'settings' | 'diagnostics' | 'support';

interface ToastState {
  kind: 'success' | 'error' | 'info';
  text: string;
}

export function App(): ReactElement {
  const { t, i18n } = useTranslation();
  const apis = getApis();
  const linuxExt = getLinuxExtensions();
  const platform = apis.platform();
  const mockMode = isMockBridge();

  const [theme, setTheme] = useState<'light' | 'dark'>('light');
  const [navTab, setNavTab] = useState<SidebarNavId>('device');
  const [deviceFrame, setDeviceFrame] = useState<DeviceFrameState>('connecting');
  const [settingsTab, setSettingsTab] = useState<SettingsTabId>(
    platform === 'darwin' ? 'desktop' : 'game',
  );

  // Core application state hydrated by IPC
  const [appVersion, setAppVersion] = useState('20.6.7');
  const [settings, setSettings] = useState<Settings>(() => createDefaultSettings(platform));
  const [accountInfo, setAccountInfo] = useState<AccountInfo | null>(null);
  const [guestMode, setGuestMode] = useState(true);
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
  const [showCloseToTrayEligible, setShowCloseToTrayEligible] = useState(false);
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

  // Refs for per-key debounced/throttled settings updates and live closures
  const debounceTimersRef = useRef<Map<string, number>>(new Map());
  const lastThrottleMapRef = useRef<Map<string, number>>(new Map());
  const toastTimerRef = useRef<number | null>(null);
  const closeToTrayEligibleRef = useRef(false);
  const quitConfirmVisibleRef = useRef(false);
  const upgradeAvailableRef = useRef(false);
  const settingsRef = useRef(settings);
  const tRef = useRef(t);

  closeToTrayEligibleRef.current = showCloseToTrayEligible;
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

  // Apply light/dark data-theme attribute
  useEffect(() => {
    document.documentElement.setAttribute('data-theme', theme);
  }, [theme]);

  // Subscribe to ALL 40 Main App ipcRendererOn channels cleanly (WP-9 §2.4A)
  useEffect(() => {
    const mountState = { active: true };
    const bridge = getApis();
    const ext = getLinuxExtensions();
    const timers = debounceTimersRef.current;

    bridge.ipcRendererOn('set-close-type-modal-state', (eligible) => {
      setShowCloseToTrayEligible(eligible);
    });
    bridge.ipcRendererOn('close-with-fiflag', () => {
      if (closeToTrayEligibleRef.current) {
        setCloseToTrayVisible(true);
      } else {
        bridge.closeAppCheck();
      }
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
    bridge.ipcRendererOn('update-account-info', (_loggedIn, info, isGuest) => {
      setAccountInfo(info);
      setGuestMode(isGuest);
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
      setGuestMode(isGuest);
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
      setStreamingStats(stats);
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
    bridge.ipcRendererOn('set-settings-state', (incoming, _isLoggedIn, isGuest) => {
      setSettings(incoming);
      setGuestMode(isGuest);
    });
    // WP-9 Bug #4 fix: accept BOTH "frequency" and upstream typo "freqency"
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
      // Offline-first Linux: remain on device view in guest mode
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

    // Boot sequence matching WP-9 §2.5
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
        await applyAppLanguage(lang);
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
            setDiscoveredDevices(devices);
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
        void apis.detectSteamvrProcess().then((res) => {
          setSteamvrRunning(res.processExists);
          setSteamvrConfig(res.defaultStreamingConfig);
        });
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
      void apis.detectSteamvrProcess().then((res) => {
        setSteamvrRunning(res.processExists);
        setSteamvrConfig(res.defaultStreamingConfig);
      });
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

  const handleQuickLangToggle = (): void => {
    const nextLocale: LocaleCode = i18n.language.startsWith('zh') ? 'en-US' : 'zh-Hans-CN';
    handleMutateSetting('general', ['language'], nextLocale, 'immediate');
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
      <div className="app-shell">
        {/* TopBar drag region + non-macOS Min/Close buttons */}
        <header className="app-topbar">
          {platform !== 'darwin' ? (
            <div className="app-topbar-actions">
              <button
                type="button"
                className="window-ctrl-btn"
                aria-label="Minimize"
                onClick={() => apis.appMinimize()}
              >
                —
              </button>
              <button
                type="button"
                className="window-ctrl-btn danger"
                aria-label="Close"
                onClick={() => apis.closeAppCheck()}
              >
                ×
              </button>
            </div>
          ) : null}
        </header>

        {/* Left Sidebar (272px) */}
        <aside className="app-sidebar">
          <div className="sidebar-brand">
            <BrandLogoIcon size={34} />
            <div className="sidebar-brand-text">
              <span className="sidebar-brand-title">{t('brand.title')}</span>
              <div className="sidebar-badges">
                <span className="pill-badge success">{t('brand.linuxNative')}</span>
                <span className="pill-badge blue">
                  {mockMode ? t('brand.mockPreview') : t('brand.offlineGuest')}
                </span>
              </div>
            </div>
          </div>

          <nav className="sidebar-nav" aria-label="Main navigation">
            <button
              type="button"
              className={`sidebar-nav-item${navTab === 'device' ? ' active' : ''}`}
              onClick={() => handleNavSelect('device')}
            >
              <DeviceNavIcon />
              <span>{t('nav.devices')}</span>
            </button>
            <button
              type="button"
              className={`sidebar-nav-item${navTab === 'settings' ? ' active' : ''}`}
              onClick={() => handleNavSelect('settings')}
            >
              <SettingsNavIcon />
              <span>{t('nav.settings')}</span>
              {hasUpdate ? <span className="nav-update-dot" /> : null}
            </button>
            <button
              type="button"
              className={`sidebar-nav-item${navTab === 'diagnostics' ? ' active' : ''}`}
              onClick={() => handleNavSelect('diagnostics')}
            >
              <DiagnosticsNavIcon />
              <span>{t('nav.diagnostics')}</span>
            </button>
            <button
              type="button"
              className={`sidebar-nav-item${navTab === 'support' ? ' active' : ''}`}
              onClick={() => handleNavSelect('support')}
            >
              <SupportNavIcon />
              <span>{t('nav.support')}</span>
            </button>
          </nav>

          <div className="sidebar-footer">
            <div className="sidebar-quick-controls">
              <button
                type="button"
                className="sidebar-mini-btn"
                onClick={handleQuickLangToggle}
                aria-label={t('nav.toggleLanguage')}
              >
                {i18n.language.startsWith('zh') ? 'EN / 中' : '中 / EN'}
              </button>
              <button
                type="button"
                className="sidebar-mini-btn"
                onClick={() => setTheme((prev) => (prev === 'light' ? 'dark' : 'light'))}
              >
                {theme === 'light' ? t('nav.themeDark') : t('nav.themeLight')}
              </button>
            </div>

            <div className="sidebar-account-card" title={t('nav.guestHint')}>
              <div className="sidebar-avatar">
                {accountInfo?.name ? accountInfo.name.slice(0, 1).toUpperCase() : 'G'}
              </div>
              <div className="sidebar-account-meta">
                <span className="sidebar-account-name">
                  {accountInfo?.name ??
                    (guestMode ? t('nav.guestAccount') : t('brand.offlineGuest'))}
                </span>
                <span className="sidebar-account-ver">
                  {t('brand.versionPrefix')}
                  {appVersion} · {t('brand.offlineGuest')}
                </span>
              </div>
            </div>
          </div>
        </aside>

        {/* Right Main Content Pane (718px) */}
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
              privacyMode={settings.desktop.privacyMode}
              onDisconnect={() => apis.stopConnecting()}
              onTogglePerfPanel={(enabled) => {
                setPerfPanelEnabled(enabled);
                apis.updatePerfPanelState(enabled);
              }}
              onAddVirtualDisplay={() => {
                void linuxExt?.addVirtualDisplay(2560, 1440, 90);
              }}
              onRemoveVirtualDisplay={(id) => {
                void linuxExt?.removeVirtualDisplay(id);
              }}
              onArrangeDisplays={() => {
                void linuxExt?.arrangeDisplaysHorizontally();
              }}
              onTogglePrivacyMode={(enabled) => {
                handleMutateSetting('desktop', ['privacyMode'], enabled, 'immediate');
                void linuxExt?.setPrivacyScreen(enabled);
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
              autoConnect={settings.general.autoConnect}
              discoveryMode={discoveryMode}
              onConnectDevice={(id) => {
                setConnectingDeviceId(id);
                void Promise.resolve(linuxExt?.connectDevice(id)).finally(() => {
                  setConnectingDeviceId((prev) => (prev === id ? null : prev));
                });
              }}
              onConnectManualIp={(ip) => {
                const token = `manual:${ip}`;
                setConnectingDeviceId(token);
                void Promise.resolve(linuxExt?.connectManualIp(ip)).finally(() => {
                  setConnectingDeviceId((prev) => (prev === token ? null : prev));
                });
              }}
              onToggleAutoConnect={(enabled) =>
                handleMutateSetting('general', ['autoConnect'], enabled, 'immediate')
              }
              onChangeDiscoveryMode={(mode) => {
                setDiscoveryMode(mode);
                apis.saveDiscoveryMode(mode);
              }}
              onRestartService={() => {
                void linuxExt?.restartDaemon();
              }}
              onRecheckService={() => apis.startSoftwareDetect()}
              onReinstallService={() => apis.reinstallService()}
              onOpenTroubleshoot={() =>
                apis.openExternalLink('https://github.com/OpenPICOConnect/OpenPICOConnect')
              }
            />
          ) : null}

          {navTab === 'settings' ? (
            <SettingsView
              platform={platform}
              settings={settings}
              activeTab={settingsTab}
              appVersion={appVersion}
              hasUpdate={hasUpdate}
              av1Supported={av1Supported}
              hevc10Supported={hevc10Supported}
              ftEnabled={ftEnabled}
              dpvrVisible={dpvrVisible}
              dpvrControlsEnabled={dpvrControlsEnabled}
              steamvrRunning={steamvrRunning}
              steamvrConfig={steamvrConfig}
              onTabChange={(nextTab) => {
                apis.trackLeaveSettingsTabEvent(settingsTab);
                setSettingsTab(nextTab);
                apis.trackEnterSettingsTabEvent(nextTab);
                if (nextTab === 'game') {
                  apis.getSettingsState();
                }
              }}
              onMutateSetting={handleMutateSetting}
              onResetScope={handleResetScope}
              onRestartSteamVR={() => apis.restartSteamVR()}
              onCheckUpdate={() => {
                void apis.checkAppUpdate();
                void apis.showUpgradeModal(false);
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
              onRecheckAll={() => {
                apis.startHardwareDetect();
                apis.startSteamvrDetect();
                void linuxExt?.getLinuxDiagnostics().then(setLinuxReport);
              }}
              onSelectSteamvrPath={(path) => apis.selectSteamvrPath(path)}
              onExportLogs={() => {
                void handleExportLogs();
              }}
            />
          ) : null}

          {navTab === 'support' ? (
            <SupportView
              exportingLogs={exportingLogs}
              onOpenHelpCenter={() =>
                apis.openExternalLink('https://github.com/OpenPICOConnect/OpenPICOConnect#readme')
              }
              onOpenCommunity={() =>
                apis.openExternalLink('https://github.com/OpenPICOConnect/OpenPICOConnect/issues')
              }
              onExportLogs={() => {
                void handleExportLogs();
              }}
              onOpenFeedbackGroup={() => {
                void apis.getFeedbackGroupLink().then((url) => {
                  apis.openExternalLink(
                    url.trim() || 'https://github.com/OpenPICOConnect/OpenPICOConnect',
                  );
                });
              }}
            />
          ) : null}
        </main>

        {/* Global Modals (30s Wireless Confirm, Close-to-Tray, Streaming Quit, Version Mismatch, Upgrade) */}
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

        {toast ? (
          <div className={`toast-banner ${toast.kind}`} role="status" data-testid="app-toast">
            {toast.text}
          </div>
        ) : null}
      </div>
    </div>
  );
}
