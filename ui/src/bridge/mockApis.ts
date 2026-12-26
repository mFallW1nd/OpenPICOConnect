import {
  applySettingsMutation,
  createDefaultBoneSettings,
  createDefaultSettings,
  ZERO_CONTROLLER_POSE,
} from '../domain/settings';
import type {
  ApplyOptimalConfigResult,
  BoneKey,
  BoneSettingsState,
  CodecId,
  ControllerPose,
  DesktopStreamingHmdEvent,
  DesktopStreamingStats,
  DetectResultsPayload,
  DiscoveredDevice,
  DiscoveryMode,
  DpvrProbeResult,
  ExportLogsResult,
  IpcEventMap,
  IpcListenerChannel,
  LinuxCapabilities,
  LinuxDiagnosticsReport,
  LocaleCode,
  LoginStatusResult,
  OpenPicoLinuxExtensions,
  OptimalConfigChange,
  OptimalConfigRecommendation,
  PlatformType,
  ServiceStatePayload,
  SettingMutationValue,
  Settings,
  SettingsSection,
  SteamvrDriverActionResult,
  SteamVrProcessResult,
  VirtualDisplayInfo,
  WindowApis,
  XrRuntimeType,
} from './contract';

type AnyListener = (...args: unknown[]) => void;

export interface MockBridgeController {
  readonly apis: WindowApis;
  readonly linux: OpenPicoLinuxExtensions;
  emit<C extends IpcListenerChannel>(channel: C, ...args: IpcEventMap[C]): void;
  getSettings(): Settings;
  getSentLog(): ReadonlyArray<{ readonly channel: string; readonly args: readonly unknown[] }>;
  dispose(): void;
}

export interface CreateMockBridgeOptions {
  platform?: PlatformType;
  locale?: LocaleCode;
  enableStatsTicker?: boolean;
}

function encodeBase64(text: string): string {
  return btoa(text);
}

/**
 * Creates a complete, interactive in-memory Mock Bridge implementing all 111
 * `window.apis` properties + optional `window.openpicoLinux` extensions.
 * Automatically installed in browser dev mode (`pnpm dev`) and Vitest tests.
 */
export function createMockBridge(options: CreateMockBridgeOptions = {}): MockBridgeController {
  const platform: PlatformType = options.platform ?? 'linux';
  const initialLocale: LocaleCode = options.locale ?? 'zh-Hans-CN';
  const enableStatsTicker = options.enableStatsTicker ?? true;

  const listeners = new Map<string, Set<AnyListener>>();
  const deviceListeners = new Set<(devices: DiscoveredDevice[]) => void>();
  const displayListeners = new Set<(displays: VirtualDisplayInfo[]) => void>();
  const sentLog: Array<{ readonly channel: string; readonly args: readonly unknown[] }> = [];

  let settings: Settings = createDefaultSettings(platform, initialLocale);
  let guestMode = true;
  let loggedIn = false;
  let discoveryMode: DiscoveryMode = 'public';
  let perfPanelEnabled = false;
  let streamingActive = false;
  let connectedDevice: DiscoveredDevice | null = null;
  let pendingWirelessDevice: DiscoveredDevice | null = null;
  let steamvrPath = '/home/user/.local/share/Steam/steamapps/common/SteamVR';
  let steamvrDriverRegistered = false;
  let controllerPose: ControllerPose = { ...ZERO_CONTROLLER_POSE };
  let boneSettings: BoneSettingsState = createDefaultBoneSettings();
  let serviceState: ServiceStatePayload = { serviceStatus: 0, serviceUpdateRequired: false };
  let statsTimer: number | null = null;
  let tickCount = 0;

  let discoveredDevices: DiscoveredDevice[] = [
    {
      id: 'pico-4-ultra-usb',
      name: 'PICO 4 Ultra',
      model: 'SPARROW',
      transport: 'usb',
      address: 'USB 3.2 Gen 1 (0x2d40:0x00cd)',
      usbSpeed: '5 Gbps',
      appVersion: '20.6.7',
      batteryPct: 86,
      paired: true,
    },
    {
      id: 'pico-4-ultra-wifi',
      name: 'PICO 4 Ultra (Living Room)',
      model: 'SPARROW',
      transport: 'wifi',
      address: '192.168.50.142',
      band: '5 GHz (160 MHz)',
      rssiDbm: -46,
      appVersion: '20.6.7',
      batteryPct: 78,
      paired: false,
    },
  ];

  let virtualDisplays: VirtualDisplayInfo[] = [
    {
      displayId: 'DP-1',
      name: 'Primary Monitor (DP-1)',
      width: 2560,
      height: 1440,
      frameRate: 144,
      positionX: 0,
      positionY: 0,
      isVirtual: false,
      active: true,
    },
  ];

  function recordSend(channel: string, args: readonly unknown[]): void {
    sentLog.push({ channel, args });
  }

  function emit<C extends IpcListenerChannel>(channel: C, ...args: IpcEventMap[C]): void {
    const set = listeners.get(channel);
    if (!set) {
      return;
    }
    for (const fn of set) {
      fn(...args);
    }
  }

  function notifyDevices(): void {
    const snapshot = discoveredDevices.map((d) => ({ ...d }));
    for (const cb of deviceListeners) {
      cb(snapshot);
    }
  }

  function notifyDisplays(): void {
    const snapshot = virtualDisplays.map((d) => ({ ...d }));
    for (const cb of displayListeners) {
      cb(snapshot);
    }
  }

  function emitLiveTelemetry(): void {
    if (!connectedDevice) {
      return;
    }
    tickCount += 1;
    const presetBitrateMbps = settings.game.bitrate[settings.game.resolution];
    const jitterBitrate = Math.max(
      12,
      Math.round(presetBitrateMbps * (0.88 + 0.1 * Math.sin(tickCount * 0.7))),
    );
    const activeDisplays = virtualDisplays.slice(0, 3);
    const encodeCost = 4;
    const transportDelay = connectedDevice.transport === 'usb' ? 2 : 6;
    const decodeCost = 5;
    const totalDelay = encodeCost + transportDelay + decodeCost;
    const perDisplayKbps = Math.round(
      (presetBitrateMbps * 1024) / Math.max(1, activeDisplays.length),
    );
    // Exact proto3 JSON shape (int64 serialized as string via MessageToJsonString)
    const stats: DesktopStreamingStats = {
      bitrate_kbps: String(jitterBitrate * 1024),
      frame_rate: '90',
      total_delay: String(totalDelay),
      game_render_time_cost: '0',
      encode_time_cost: String(encodeCost),
      decode_time_cost: String(decodeCost),
      transport_delay: String(transportDelay),
      content_type: 'kStreamingContentDesktop',
      gpu_device_type: 'NVIDIA GeForce RTX 4080 (NVENC)',
      video_stream_stats: activeDisplays.map((d) => ({
        description: encodeBase64(d.displayId),
        bitrate_kbps: String(perDisplayKbps),
        frame_rate: String(Math.min(d.frameRate, 90)),
        total_delay: String(totalDelay),
        game_render_time_cost: '0',
        encode_time_cost: String(encodeCost),
        decode_time_cost: String(decodeCost),
        transport_delay: String(transportDelay),
        width: String(d.width),
        height: String(d.height),
        video_codec_type: 'kVideoCodecHevc',
        gpu_render_time_cost: '1',
      })),
    };

    const hmdEvent: DesktopStreamingHmdEvent = {
      wireless_channel: connectedDevice.transport === 'wifi' ? 'Ch 36' : '',
      wireless_frequency:
        connectedDevice.transport === 'wifi' ? (connectedDevice.band ?? '5 GHz') : 'N/A',
      wireless_speed: connectedDevice.transport === 'wifi' ? '1200 Mbps' : 'N/A',
      wireless_rssi:
        connectedDevice.transport === 'wifi' ? `${connectedDevice.rssiDbm ?? -48} dBm` : 'N/A',
      usb_type: connectedDevice.transport === 'usb' ? 'USB 3.2' : '',
      usb_speed:
        connectedDevice.transport === 'usb' ? (connectedDevice.usbSpeed ?? '5 Gbps') : 'N/A',
      display_names: activeDisplays.map((d) => d.name),
      display_id: activeDisplays.map((d) => d.displayId),
    };

    emit('update-desktop-streaming-statistics', stats);
    emit('update-desktop-streaming-hmd-event', hmdEvent);
  }

  function startStatsTicker(): void {
    if (statsTimer !== null) {
      window.clearInterval(statsTimer);
      statsTimer = null;
    }
    emitLiveTelemetry();
    if (enableStatsTicker) {
      statsTimer = window.setInterval(emitLiveTelemetry, 1500);
    }
  }

  function stopStatsTicker(): void {
    if (statsTimer !== null) {
      window.clearInterval(statsTimer);
      statsTimer = null;
    }
  }

  function completeConnection(device: DiscoveredDevice): void {
    connectedDevice = device;
    streamingActive = true;
    const connectType = device.transport === 'usb' ? 3 : 1;
    emit('hmd-connect', connectType, device.name);
    emit('update-battery-info', 'kDeviceTypeHead', '', device.batteryPct ?? 82);
    emit('update-battery-info', 'kDeviceTypeController', 'kSideLeft', 74);
    emit('update-battery-info', 'kDeviceTypeController', 'kSideRight', 18);
    emit('enable-ft-settings', device.model === 'SPARROW');
    emit('set-dpvr-settings-enabled', false);
    startStatsTicker();
  }

  function buildDetectResults(): DetectResultsPayload {
    return {
      systemSpecs: {
        detectStatus: 'passed',
        detectItems: [
          {
            key: 'gpu',
            id: 'gpu',
            desc: 'NVIDIA GeForce RTX 4080 (NVENC + Vulkan Video)',
            result: 'ultra-qualified',
          },
          {
            key: 'gpu_driver',
            id: 'gpu_driver',
            desc: 'NVIDIA 570.124 / Mesa 25.0 VA-API',
            result: 'qualified',
          },
          {
            key: 'cpu',
            id: 'cpu',
            desc: 'AMD Ryzen 9 7950X 16-Core Processor',
            result: 'ultra-qualified',
          },
          {
            key: 'memory',
            id: 'memory',
            desc: '32.0 GB DDR5',
            result: 'ultra-qualified',
          },
          {
            key: 'os',
            id: 'os',
            desc: 'Ubuntu 24.04 LTS (Linux 6.11, GNOME Wayland)',
            result: 'qualified',
          },
        ],
      },
      steamvrInfo: {
        installed: true,
        path: steamvrPath,
        driverRegistered: steamvrDriverRegistered,
        installKind: 'native',
      },
    };
  }

  function buildOptimalConfig(): OptimalConfigRecommendation {
    const targetRes = 'hd' as const;
    const targetCodec: CodecId = 'hevc_10bit';
    const targetBitrate = 50;
    const targetAutoBitrate = true;
    const targetRefresh = 90;
    const targetVideoBuffer = true;
    const targetSuperRes = false;
    const targetAsw = false;
    const targetSharpen = 0.5;
    const targetDesktopSharpen = 0.25;
    const targetAntiFlicker = 0.2;
    const targetLatency = 30;
    const targetMicDenoise = true;
    const targetSpatial = true;

    const currentCodec: CodecId =
      settings.game.codec === 'hevc' && settings.game.bitDepth === 10
        ? 'hevc_10bit'
        : settings.game.codec;
    const currentBitrate = settings.game.bitrate[settings.game.resolution];
    const currentSharpen = Number((settings.game.sharpenRate / 100).toFixed(2));
    const currentDesktopSharpen = Number((settings.desktop.sharpenRate / 100).toFixed(2));
    const currentAntiFlicker = Number(Math.abs(settings.desktop.mipmapBias).toFixed(2));

    const changes: OptimalConfigChange[] = [];
    if (settings.game.resolution !== targetRes) {
      changes.push({
        section: 'game',
        key: 'resolution',
        currentValue: settings.game.resolution,
        recommendedValue: targetRes,
      });
    }
    if (currentCodec !== targetCodec) {
      changes.push({
        section: 'game',
        key: 'codec',
        currentValue: currentCodec,
        recommendedValue: targetCodec,
      });
    }
    if (currentBitrate !== targetBitrate) {
      changes.push({
        section: 'game',
        key: 'bitrate',
        currentValue: currentBitrate,
        recommendedValue: targetBitrate,
      });
    }
    if (settings.game.autoBitrate !== targetAutoBitrate) {
      changes.push({
        section: 'game',
        key: 'autoBitrate',
        currentValue: settings.game.autoBitrate,
        recommendedValue: targetAutoBitrate,
      });
    }
    if (settings.game.refreshRate !== targetRefresh) {
      changes.push({
        section: 'game',
        key: 'refreshRate',
        currentValue: settings.game.refreshRate,
        recommendedValue: targetRefresh,
      });
    }
    if (settings.game.frameBuffer !== targetVideoBuffer) {
      changes.push({
        section: 'game',
        key: 'videoBuffer',
        currentValue: settings.game.frameBuffer,
        recommendedValue: targetVideoBuffer,
      });
    }
    if (settings.game.superResolution !== targetSuperRes) {
      changes.push({
        section: 'game',
        key: 'superResolution',
        currentValue: settings.game.superResolution,
        recommendedValue: targetSuperRes,
      });
    }
    if (settings.game.asw !== targetAsw) {
      changes.push({
        section: 'game',
        key: 'asw',
        currentValue: settings.game.asw,
        recommendedValue: targetAsw,
      });
    }
    if (Math.abs(currentSharpen - targetSharpen) > 0.01) {
      changes.push({
        section: 'game',
        key: 'sharpen',
        currentValue: currentSharpen,
        recommendedValue: targetSharpen,
      });
    }
    if (Math.abs(currentDesktopSharpen - targetDesktopSharpen) > 0.01) {
      changes.push({
        section: 'desktop',
        key: 'desktopSharpen',
        currentValue: currentDesktopSharpen,
        recommendedValue: targetDesktopSharpen,
      });
    }
    if (Math.abs(currentAntiFlicker - targetAntiFlicker) > 0.01) {
      changes.push({
        section: 'desktop',
        key: 'antiFlicker',
        currentValue: currentAntiFlicker,
        recommendedValue: targetAntiFlicker,
      });
    }
    if (settings.audio.latency !== targetLatency) {
      changes.push({
        section: 'audio',
        key: 'latency',
        currentValue: settings.audio.latency,
        recommendedValue: targetLatency,
      });
    }
    if (settings.audio.micDenoise !== targetMicDenoise) {
      changes.push({
        section: 'audio',
        key: 'micDenoise',
        currentValue: settings.audio.micDenoise,
        recommendedValue: targetMicDenoise,
      });
    }
    if (settings.audio.desktopSpatialAudioEnabled !== targetSpatial) {
      changes.push({
        section: 'audio',
        key: 'desktopSpatialAudioEnabled',
        currentValue: settings.audio.desktopSpatialAudioEnabled,
        recommendedValue: targetSpatial,
      });
    }

    return {
      gpuTier: 'high',
      resolutionPreset: targetRes,
      perEyeWidth: 2208,
      codecId: targetCodec,
      bitrateMbps: targetBitrate,
      autoBitrate: targetAutoBitrate,
      refreshRateHz: targetRefresh,
      videoBuffer: targetVideoBuffer,
      superResolution: targetSuperRes,
      asw: targetAsw,
      sharpen: targetSharpen,
      desktopSharpen: targetDesktopSharpen,
      antiFlicker: targetAntiFlicker,
      audioLatencyMs: targetLatency,
      micDenoise: targetMicDenoise,
      desktopSpatialAudio: targetSpatial,
      transportProfile: 'wifi_wireless_pc',
      hardwareSummary: 'NVIDIA GeForce RTX 3060 (12 GB) · NVENC',
      gpuName: 'NVIDIA GeForce RTX 3060',
      gpuVramMib: 12288,
      cpuCores: 16,
      ramMib: 32768,
      reasonCodes: ['gpu_tier_high', 'codec_hevc_10bit', 'wifi_pc_wireless_cap'],
      changes,
    };
  }

  function buildLinuxDiagnostics(): LinuxDiagnosticsReport {
    return {
      sessionType: 'wayland',
      compositor: 'GNOME Mutter (Wayland)',
      gpuName: 'NVIDIA GeForce RTX 4080',
      renderNode: '/dev/dri/renderD128',
      encoders: {
        nvenc: true,
        vaapi: true,
        vulkanVideo: true,
        software: true,
        av1: true,
        hevc10: true,
      },
      capabilities: [
        {
          id: 'nvenc',
          label: 'NVENC Hardware Encoder',
          detail: 'H.264 / HEVC 10-bit / AV1 (CUDA 12.8)',
          status: 'ok',
          category: 'encoder',
        },
        {
          id: 'vaapi',
          label: 'VA-API / Vulkan Video',
          detail: '/dev/dri/renderD128 available (DMA-BUF zero-copy)',
          status: 'ok',
          category: 'encoder',
        },
        {
          id: 'pipewire',
          label: 'PipeWire + XDG Desktop Portal',
          detail: 'pipewire 1.2.7 + xdg-desktop-portal-gnome active',
          status: 'ok',
          category: 'display',
        },
        {
          id: 'audio',
          label: 'PipeWire Virtual Audio Sink/Source',
          detail: 'OpenPICO Virtual Speaker & Mic ready (48 kHz)',
          status: 'ok',
          category: 'audio',
        },
        {
          id: 'udev',
          label: 'udev Rules & libusb-1.0',
          detail: '99-pico-vr.rules loaded (30 VID:PID entries, uaccess)',
          status: 'ok',
          category: 'usb',
        },
        {
          id: 'uinput',
          label: 'Remote Input (/dev/uinput / Portal)',
          detail: 'RemoteDesktop Portal ready for mouse & keyboard',
          status: 'ok',
          category: 'display',
        },
      ],
      daemonUnit: 'openpico-server.service (user)',
      pipePath: '/tmp/pico_connect_pipe',
    };
  }

  const apis: WindowApis = {
    // 6 Runtime Helpers
    region: () => 'cn',
    buildFlavor: () => 'main',
    platform: () => platform,
    setTimeoutTimers: (cb, ms) => {
      window.setTimeout(cb, ms);
    },
    removeIpcListeners: (channel) => {
      listeners.delete(channel);
    },
    ipcRendererOn: (channel, cb) => {
      let set = listeners.get(channel);
      if (!set) {
        set = new Set<AnyListener>();
        listeners.set(channel, set);
      }
      set.add(cb as AnyListener);
    },

    // 20 invoke RPCs
    getLanguage: () => Promise.resolve(settings.general.language),
    getAppVersion: () => Promise.resolve('20.6.7'),
    getFeedbackGroupLink: () =>
      Promise.resolve('https://github.com/OpenPICOConnect/OpenPICOConnect'),
    getFirstInstallFlag: () => Promise.resolve(false),
    getIfOpenBySystem: () => Promise.resolve(false),
    checkSiteStatus: () => Promise.resolve(false),
    getLoginStatus: (): Promise<LoginStatusResult> =>
      Promise.resolve({
        accountLoginInfo: { loginFlag: loggedIn },
        guestMode,
      }),
    applyDpvrCloudSetting: () => Promise.resolve(true),
    exportPcLogs: (title: string): Promise<ExportLogsResult> => {
      recordSend('export-pc-logs', [title]);
      return Promise.resolve({
        status: 'success',
        path: '/home/user/Desktop/OpenPICOConnect_logs_20261226.tar.gz',
      });
    },
    getDetectResults: () => Promise.resolve(buildDetectResults()),
    getLocalGpuModel: () => Promise.resolve('NVIDIA GeForce RTX 4080'),
    getLocalCpuModel: () => Promise.resolve('AMD Ryzen 9 7950X'),
    getCurrentWiredNetworkFlag: () => Promise.resolve(true),
    getPerfPanelState: () => Promise.resolve(perfPanelEnabled),
    getDiscoveryMode: () => Promise.resolve(discoveryMode),
    updateXrRuntime: (runtime: XrRuntimeType) => {
      recordSend('update-xr-runtime', [runtime]);
      settings = applySettingsMutation(settings, 'lab', ['runtime'], runtime);
      return Promise.resolve(true);
    },
    checkFtStatus: () => Promise.resolve(true),
    checkStreamingStatus: () => Promise.resolve(streamingActive),
    detectSteamvrProcess: (): Promise<SteamVrProcessResult> =>
      Promise.resolve({
        processExists: streamingActive,
        defaultStreamingConfig: {
          resolution: 'sd',
          bitrate: 60,
          codec: 'avc',
          bitDepth: 8,
        },
      }),
    checkAppUpdate: () => {
      emit('update-upgrade-info', {
        needUpdate: false,
        manifest: { linux: { version: '20.6.7' } },
      });
      return Promise.resolve();
    },

    // 47 Functional send channels
    openExternalLink: (url) => recordSend('open-external-link', [url]),
    notifyRendererReady: () => {
      recordSend('renderer-ready', []);
      emit('set-close-type-modal-state', false);
      emit('update-account-info', loggedIn, null, guestMode);
      emit('set-login-reminder-state', loggedIn, guestMode);
      emit('set-service-state', serviceState);
      emit('set-av1-option-state', true);
      emit('set-hevc-main10-option-state', true);
      emit('set-settings-state', settings, loggedIn, guestMode);
      emit('set-controller-pose-state', controllerPose);
      emit('set-bone-settings-state', boneSettings);
      emit('set-device-name-state', 'PICO 4 ULTRA');
      emit('set-swift-tab-state', true);
    },
    closeAppCheck: () => {
      recordSend('close-app-check', []);
      if (streamingActive) {
        emit('close-app-confirm');
      }
    },
    closeAppToTray: (minimize) => {
      recordSend('close-app-to-tray', [minimize]);
      settings = applySettingsMutation(settings, 'general', ['closeToTray'], minimize);
      emit('set-settings-state', settings, loggedIn, guestMode);
    },
    closeApp: () => recordSend('close-app', []),
    appMinimize: () => recordSend('app-minimize', []),
    saveRateInfo: (info) => recordSend('save-rate-info', [info]),
    setCurrentPage: (page) => recordSend('set-current-page', [page]),
    onPageScroll: () => recordSend('on-page-scroll', []),
    setCurrentOverlayPage: (tab) => recordSend('set-current-overlay-page', [tab]),
    updateGameEnvState: () => recordSend('update-game-env-state', []),
    login: () => {
      recordSend('login', []);
      emit('show-login-frame', 'manual');
    },
    updateGuestMode: (enabled, noRemind) => {
      recordSend('update-guest-mode', [enabled, noRemind]);
      guestMode = enabled;
      if (enabled) {
        loggedIn = false;
      }
      emit('update-account-info', loggedIn, null, guestMode);
      emit('set-login-reminder-state', loggedIn, guestMode);
    },
    checkAccountInfo: (force, reason) => {
      recordSend('check-account-info', [force, reason]);
      emit('update-account-info', loggedIn, null, guestMode);
      emit('set-login-reminder-state', loggedIn, guestMode);
    },
    accountLogout: () => {
      recordSend('account-logout', []);
      loggedIn = false;
      guestMode = true;
      emit('update-account-info', false, null, true);
      emit('account-logout-complete');
    },
    saveDetectResults: (results) => recordSend('save-detect-results', [results]),
    startHardwareDetect: () => {
      recordSend('start-hardware-detect', []);
      emit('hardware-detect-finished', buildDetectResults().systemSpecs);
    },
    startSteamvrDetect: () => {
      recordSend('start-steamvr-detect', []);
      emit('steamvr-detect-finished', buildDetectResults().steamvrInfo);
    },
    startSoftwareDetect: () => {
      recordSend('start-software-detect', []);
      emit('set-service-state', serviceState);
    },
    startPermissionDetect: () => {
      recordSend('start-permission-detect', []);
      emit('set-permission-state', {
        screenCapture: true,
        accessibility: true,
        serviceMicrophone: true,
      });
    },
    reinstallService: () => {
      recordSend('reinstall-service', []);
      serviceState = { serviceStatus: 0, serviceUpdateRequired: false };
      emit('set-service-state', serviceState);
    },
    askForScreenPermission: () => recordSend('ask-for-screen-permission', []),
    askForAccessibilityPermission: () => recordSend('ask-for-accessibility-permission', []),
    askForMicrophonePermission: () => recordSend('ask-for-microphone-permission', []),
    selectSteamvrPath: (currentPath) => {
      recordSend('select-steamvr-path', [currentPath]);
      steamvrPath = currentPath || steamvrPath;
      emit('steamvr-path-selected', steamvrPath);
    },
    startConnecting: (isOnline) => {
      recordSend('start-connecting', [isOnline]);
      emit('update-network-interface', 'OpenPICO-5GHz (eno1)', ['192.168.50.10', '10.0.0.12']);
      emit('update-dp-state', false);
    },
    stopConnecting: () => {
      recordSend('stop-connecting', []);
      stopStatsTicker();
      connectedDevice = null;
      streamingActive = false;
      emit('enable-ft-settings', false);
      emit('set-dpvr-settings-enabled', true);
      emit('hmd-disconnect');
    },
    sendWirelessConnectConfirmResult: (allow) => {
      recordSend('wireless-connect-confirm-result', [allow]);
      emit('wireless-connect-confirm', false);
      const pending = pendingWirelessDevice;
      pendingWirelessDevice = null;
      if (allow && pending) {
        const existing = settings.general.trustedDevices ?? [];
        if (!existing.includes(pending.id)) {
          settings = applySettingsMutation(
            settings,
            'general',
            ['trustedDevices'],
            [...existing, pending.id],
          );
          emit('set-settings-state', settings, loggedIn, guestMode);
        }
        completeConnection(pending);
      }
    },
    saveDiscoveryMode: (mode) => {
      recordSend('save-discovery-mode', [mode]);
      discoveryMode = mode;
    },
    showDiscoveryModeModel: (show) => recordSend('show-discovery-mode-modal', [show]),
    updatePerfPanelState: (enabled) => {
      recordSend('update-perf-panel-state', [enabled]);
      perfPanelEnabled = enabled;
      emit('set-perf-panel-state', enabled);
    },
    logRendererStreamingPayload: (tag, payload) =>
      recordSend('log-renderer-streaming-payload', [tag, payload]),
    getSettingsState: () => {
      recordSend('get-settings-state', []);
      emit('set-av1-option-state', true);
      emit('set-hevc-main10-option-state', true);
      emit('set-settings-state', settings, loggedIn, guestMode);
    },
    updateSettings: (
      fullSettings: Settings,
      section: SettingsSection,
      keyPath: readonly string[],
      value: SettingMutationValue,
    ) => {
      recordSend('update-settings', [section, keyPath, value]);
      settings = fullSettings;
    },
    updateMultiSettings: (fullSettings) => {
      recordSend('update-multi-settings', [fullSettings]);
      settings = fullSettings;
    },
    updateAutoConnectSetting: (enabled) => recordSend('update-auto-connect-setting', [enabled]),
    changeLanguage: (locale) => {
      recordSend('change-language', [locale]);
      settings = applySettingsMutation(settings, 'general', ['language'], locale);
      emit('change-language', locale);
    },
    updateLoginItemSettings: (enabled) => recordSend('update-login-item-settings', [enabled]),
    restartSteamVR: () => {
      recordSend('restart-steamvr', []);
      emit('set-restart-button-state', true, {
        resolution: settings.game.resolution,
        bitrate: settings.game.bitrate[settings.game.resolution],
        codec: settings.game.codec,
        bitDepth: settings.game.bitDepth,
      });
    },
    showUpgradeModal: (autoDownload) => {
      recordSend('show-upgrade-modal', [autoDownload]);
      emit('show-upgrade-modal', autoDownload);
    },
    downloadLatestRelease: () => {
      recordSend('download-latest-release', []);
      emit('upgrade-download-progress', 24.5, 50);
      emit('upgrade-download-finished');
    },
    installLatestRelease: () => recordSend('install-latest-release', []),
    redownloadLatestRelease: () => {
      recordSend('redownload-latest-release', []);
      emit('upgrade-download-progress', 49.0, 100);
      emit('upgrade-download-finished');
    },
    submitFeedback: (payload) => {
      recordSend('submit-feedback', [payload]);
      emit('feedback-result', { label: 'success' });
    },
    updateDevicePose: (pose) => {
      recordSend('update-device-pose', [pose]);
      controllerPose = { ...pose };
    },
    getBoneSettingsState: () => {
      recordSend('get-bone-settings-state', []);
      emit('set-bone-settings-state', { ...boneSettings });
      emit('set-device-name-state', connectedDevice?.model ?? 'PICO 4 ULTRA');
    },
    updateBoneSettings: (bones: readonly BoneKey[], enabled: boolean) => {
      recordSend('update-bone-settings', [bones, enabled]);
      const next = { ...boneSettings };
      for (const bone of bones) {
        next[bone] = enabled ? 1 : 0;
      }
      boneSettings = next;
    },

    // 38 Telemetry no-ops
    trackEnterSettingsEvent: () => undefined,
    trackLeaveSettingsEvent: () => undefined,
    trackEnterSupportEvent: () => undefined,
    trackEnterFeedbackEvent: () => undefined,
    trackEnterRateEvent: () => undefined,
    trackSubmitRateEvent: () => undefined,
    trackShowCloseMethodPopupEvent: () => undefined,
    trackClickCloseMethodPopupEvent: () => undefined,
    trackCloseConfirmPopupEvent: () => undefined,
    trackClickSupportEvent: () => undefined,
    trackSubmitFeedbackEvent: () => undefined,
    trackEnterDetectionEvent: () => undefined,
    trackDetectOperationEvent: () => undefined,
    trackClickStartLinkEvent: () => undefined,
    trackEnterConnectingEvent: () => undefined,
    trackLeaveConnectingEvent: () => undefined,
    trackStartConnectingEvent: () => undefined,
    trackStopConnectingEvent: () => undefined,
    trackCompleteDetectionEvent: () => undefined,
    trackClickSteamLinkEvent: () => undefined,
    trackShowDiscoveryModePopupEvent: () => undefined,
    trackStayDiscoveryModePopupEvent: () => undefined,
    trackModifySettingsEvent: () => undefined,
    trackEnterSettingsTabEvent: () => undefined,
    trackLeaveSettingsTabEvent: () => undefined,
    trackUpgradeEvent: () => undefined,
    trackEnterControllerSettingsEvent: () => undefined,
    trackLeaveControllerSettingsEvent: () => undefined,
    trackChangeControllerSettingsEvent: () => undefined,
    trackResetControllerSettingsEvent: () => undefined,
    trackEnterTrackerSettingsEvent: () => undefined,
    trackLeaveTrackerSettingsEvent: () => undefined,
    trackChangeTrackerSettingsEvent: () => undefined,
    trackClickUpdateLinkEvent: () => undefined,
    trackShowLoginPopupEvent: () => undefined,
    trackClickLoginPopupEvent: () => undefined,
    trackShowVisitorPopupEvent: () => undefined,
    trackClickVisitorPopupEvent: () => undefined,
  };

  const linux: OpenPicoLinuxExtensions = {
    getDiscoveredDevices: () => Promise.resolve(discoveredDevices.map((d) => ({ ...d }))),
    connectDevice: (deviceId: string) => {
      const target = discoveredDevices.find((d) => d.id === deviceId);
      if (!target) {
        return Promise.resolve();
      }
      const isTrusted = (settings.general.trustedDevices ?? []).includes(target.id);
      if (
        target.transport === 'wifi' &&
        guestMode &&
        settings.general.confirmWirelessConnect &&
        !isTrusted
      ) {
        pendingWirelessDevice = target;
        emit('wireless-connect-confirm', true, target.name);
        return Promise.resolve();
      }
      completeConnection(target);
      return Promise.resolve();
    },
    connectManualIp: (ipAddress: string) => {
      const cleaned = ipAddress.trim();
      if (!cleaned) {
        return Promise.resolve();
      }
      const manualDevice: DiscoveredDevice = {
        id: `manual-${cleaned}`,
        name: `PICO Headset (${cleaned})`,
        model: 'SPARROW',
        transport: 'wifi',
        address: cleaned,
        band: '5 GHz LAN',
        rssiDbm: -45,
        appVersion: '20.6.7',
        batteryPct: 84,
        paired: false,
      };
      if (!discoveredDevices.some((d) => d.address === cleaned)) {
        discoveredDevices = [...discoveredDevices, manualDevice];
        notifyDevices();
      }
      const isTrusted = (settings.general.trustedDevices ?? []).includes(manualDevice.id);
      if (guestMode && settings.general.confirmWirelessConnect && !isTrusted) {
        pendingWirelessDevice = manualDevice;
        emit('wireless-connect-confirm', true, manualDevice.name);
      } else {
        completeConnection(manualDevice);
      }
      return Promise.resolve();
    },
    restartDaemon: () => {
      serviceState = { serviceStatus: 0, serviceUpdateRequired: false };
      emit('set-service-state', serviceState);
      return Promise.resolve(serviceState);
    },
    getVirtualDisplays: () => Promise.resolve(virtualDisplays.map((d) => ({ ...d }))),
    addVirtualDisplay: (width: number, height: number, frameRate: number) => {
      const existingVirtualCount = virtualDisplays.filter((d) => d.isVirtual).length;
      if (existingVirtualCount >= 3) {
        return Promise.resolve(virtualDisplays.map((d) => ({ ...d })));
      }
      const index = existingVirtualCount + 1;
      const rightEdge = virtualDisplays.reduce((max, d) => Math.max(max, d.positionX + d.width), 0);
      const created: VirtualDisplayInfo = {
        displayId: `VIRTUAL-${index}`,
        name: `Virtual Display ${index}`,
        width,
        height,
        frameRate,
        positionX: rightEdge,
        positionY: 0,
        isVirtual: true,
        active: true,
      };
      virtualDisplays = [...virtualDisplays, created];
      notifyDisplays();
      emitLiveTelemetry();
      return Promise.resolve(virtualDisplays.map((d) => ({ ...d })));
    },
    removeVirtualDisplay: (displayId: string) => {
      virtualDisplays = virtualDisplays.filter((d) => !d.isVirtual || d.displayId !== displayId);
      notifyDisplays();
      emitLiveTelemetry();
      return Promise.resolve(virtualDisplays.map((d) => ({ ...d })));
    },
    arrangeDisplaysHorizontally: () => {
      let cursorX = 0;
      virtualDisplays = virtualDisplays.map((d) => {
        const updated = { ...d, positionX: cursorX, positionY: 0 };
        cursorX += d.width;
        return updated;
      });
      notifyDisplays();
      return Promise.resolve(virtualDisplays.map((d) => ({ ...d })));
    },
    setPrivacyScreen: (enabled: boolean) => {
      settings = applySettingsMutation(settings, 'desktop', ['privacyMode'], enabled);
      emit('set-settings-state', settings, loggedIn, guestMode);
      return Promise.resolve(enabled);
    },
    getLinuxDiagnostics: () => Promise.resolve(buildLinuxDiagnostics()),
    getOptimalConfig: () => Promise.resolve(buildOptimalConfig()),
    applyOptimalConfig: () => {
      const before = buildOptimalConfig();
      const changedCount = before.changes.length;
      if (changedCount > 0) {
        let next = settings;
        next = applySettingsMutation(next, 'game', ['resolution'], 'hd');
        next = applySettingsMutation(next, 'game', ['codec', 'bitDepth'], ['hevc', 10]);
        next = applySettingsMutation(next, 'game', ['bitrate', 'hd'], before.bitrateMbps);
        next = applySettingsMutation(next, 'game', ['autoBitrate'], before.autoBitrate);
        next = applySettingsMutation(next, 'game', ['refreshRate'], before.refreshRateHz);
        next = applySettingsMutation(next, 'game', ['frameBuffer'], before.videoBuffer);
        next = applySettingsMutation(next, 'game', ['superResolution'], before.superResolution);
        next = applySettingsMutation(next, 'game', ['asw'], before.asw);
        next = applySettingsMutation(
          next,
          'game',
          ['sharpenRate'],
          Math.round(before.sharpen * 100),
        );
        next = applySettingsMutation(
          next,
          'desktop',
          ['sharpenRate'],
          Math.round(before.desktopSharpen * 100),
        );
        next = applySettingsMutation(next, 'desktop', ['mipmapBias'], -before.antiFlicker);
        next = applySettingsMutation(next, 'audio', ['latency'], before.audioLatencyMs);
        next = applySettingsMutation(next, 'audio', ['micDenoise'], before.micDenoise);
        next = applySettingsMutation(
          next,
          'audio',
          ['desktopSpatialAudioEnabled'],
          before.desktopSpatialAudio,
        );
        settings = next;
        emit('set-settings-state', settings, loggedIn, guestMode);
      }
      const result: ApplyOptimalConfigResult = {
        applied: true,
        changedCount,
        recommendation: buildOptimalConfig(),
      };
      return Promise.resolve(result);
    },
    getLinuxCapabilities: (): Promise<LinuxCapabilities> =>
      Promise.resolve({
        steamvrInstalled: true,
        steamvrDriverRegistered,
        steamvrPath,
        vrcftOscEnabled: settings.linux.vrcftOscEnabled,
        vrcftOscPort: settings.linux.vrcftOscPort,
        dpvrDetected: false,
        dpvrDisplayName: '',
        hdr10Supported: true,
        av1Supported: true,
        waylandVirtualDisplaySupported: true,
        waylandPchSupported: true,
        pchEdge: settings.linux.pchEdge,
      }),
    installSteamvrDriver: (): Promise<SteamvrDriverActionResult> => {
      steamvrDriverRegistered = true;
      recordSend('linux:install-steamvr-driver', []);
      emit('steamvr-detect-finished', buildDetectResults().steamvrInfo);
      return Promise.resolve({
        ok: true,
        message: 'SteamVR Linux driver registered',
        registered: true,
      });
    },
    uninstallSteamvrDriver: (): Promise<SteamvrDriverActionResult> => {
      steamvrDriverRegistered = false;
      recordSend('linux:uninstall-steamvr-driver', []);
      emit('steamvr-detect-finished', buildDetectResults().steamvrInfo);
      return Promise.resolve({
        ok: true,
        message: 'SteamVR Linux driver removed',
        registered: false,
      });
    },
    probeDpvr: (): Promise<DpvrProbeResult> => {
      recordSend('linux:probe-dpvr', []);
      emit('update-dp-state', false);
      return Promise.resolve({
        detected: false,
        displayName: '',
        connectorName: '',
        drmCardPath: '',
        width: 0,
        height: 0,
        refreshHz: 0,
        waylandDrmLeaseCompiled: true,
      });
    },
    setThemeBackground: (theme) => recordSend('set-theme-background', [theme]),
    onDevicesUpdated: (cb) => {
      deviceListeners.add(cb);
      return () => {
        deviceListeners.delete(cb);
      };
    },
    onDisplaysUpdated: (cb) => {
      displayListeners.add(cb);
      return () => {
        displayListeners.delete(cb);
      };
    },
  };

  return {
    apis,
    linux,
    emit,
    getSettings: () => settings,
    getSentLog: () => sentLog,
    dispose: () => {
      stopStatsTicker();
      listeners.clear();
      deviceListeners.clear();
      displayListeners.clear();
    },
  };
}
