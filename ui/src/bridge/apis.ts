import type {
  AppTheme,
  DpvrProbeResult,
  IpcListenerCallback,
  IpcListenerChannel,
  LinuxCapabilities,
  OpenPicoLinuxExtensions,
  SteamvrDriverActionResult,
  WindowApis,
} from './contract';
import { createMockBridge, type MockBridgeController } from './mockApis';

let mockController: MockBridgeController | null = null;
let usingMockBridge = false;

/**
 * Ensures `window.apis` is available.
 * - Inside `apps/desktop_shell` (GTK3 + WebKitGTK-4.1), the native host injects
 *   `window.apis` at `DOCUMENT_START` before React boots.
 * - Inside a browser (`pnpm dev`) or Vitest (`pnpm test`), this installs our
 *   complete interactive `MockBridge` automatically so the entire UI runs standalone.
 */
export function ensureApis(): WindowApis {
  if (typeof window !== 'undefined' && window.apis) {
    return window.apis;
  }
  if (!mockController) {
    mockController = createMockBridge({
      enableStatsTicker: typeof window !== 'undefined' && !('__VITEST__' in globalThis),
    });
    usingMockBridge = true;
    if (typeof window !== 'undefined') {
      window.apis = mockController.apis;
      window.openpicoLinux = mockController.linux;
    }
  }
  return mockController.apis;
}

export function getApis(): WindowApis {
  return ensureApis();
}

export function getLinuxExtensions(): OpenPicoLinuxExtensions | undefined {
  ensureApis();
  return typeof window !== 'undefined' ? window.openpicoLinux : mockController?.linux;
}

const FALLBACK_LINUX_CAPABILITIES: LinuxCapabilities = {
  steamvrInstalled: false,
  steamvrDriverRegistered: false,
  steamvrPath: '',
  vrcftOscEnabled: false,
  vrcftOscPort: 9000,
  dpvrDetected: false,
  dpvrDisplayName: '',
  hdr10Supported: false,
  av1Supported: false,
  waylandVirtualDisplaySupported: false,
  waylandPchSupported: false,
  pchEdge: 'disabled',
};

const FALLBACK_DPVR_PROBE: DpvrProbeResult = {
  detected: false,
  displayName: '',
  connectorName: '',
  drmCardPath: '',
  width: 0,
  height: 0,
  refreshHz: 0,
  waylandDrmLeaseCompiled: false,
};

/** Queries Linux capabilities via `window.__OPENPICO_LINUX__` with safe browser fallback. */
export async function getLinuxCapabilities(): Promise<LinuxCapabilities> {
  if (
    typeof window !== 'undefined' &&
    typeof window.__OPENPICO_LINUX__?.getLinuxCapabilities === 'function'
  ) {
    return window.__OPENPICO_LINUX__.getLinuxCapabilities();
  }
  const ext = getLinuxExtensions();
  if (typeof ext?.getLinuxCapabilities === 'function') {
    return ext.getLinuxCapabilities();
  }
  return { ...FALLBACK_LINUX_CAPABILITIES };
}

/** Registers the OpenPICO Linux SteamVR driver via `window.__OPENPICO_LINUX__`. */
export async function installSteamvrDriver(): Promise<SteamvrDriverActionResult> {
  if (
    typeof window !== 'undefined' &&
    typeof window.__OPENPICO_LINUX__?.installSteamvrDriver === 'function'
  ) {
    return window.__OPENPICO_LINUX__.installSteamvrDriver();
  }
  const ext = getLinuxExtensions();
  if (typeof ext?.installSteamvrDriver === 'function') {
    return ext.installSteamvrDriver();
  }
  return { ok: false, message: 'Linux native bridge unavailable', registered: false };
}

/** Unregisters the OpenPICO Linux SteamVR driver via `window.__OPENPICO_LINUX__`. */
export async function uninstallSteamvrDriver(): Promise<SteamvrDriverActionResult> {
  if (
    typeof window !== 'undefined' &&
    typeof window.__OPENPICO_LINUX__?.uninstallSteamvrDriver === 'function'
  ) {
    return window.__OPENPICO_LINUX__.uninstallSteamvrDriver();
  }
  const ext = getLinuxExtensions();
  if (typeof ext?.uninstallSteamvrDriver === 'function') {
    return ext.uninstallSteamvrDriver();
  }
  return { ok: false, message: 'Linux native bridge unavailable', registered: false };
}

/** Probes connected PICO DP-VR displays via `window.__OPENPICO_LINUX__`. */
export async function probeDpvr(): Promise<DpvrProbeResult> {
  if (typeof window !== 'undefined' && typeof window.__OPENPICO_LINUX__?.probeDpvr === 'function') {
    return window.__OPENPICO_LINUX__.probeDpvr();
  }
  const ext = getLinuxExtensions();
  if (typeof ext?.probeDpvr === 'function') {
    return ext.probeDpvr();
  }
  return { ...FALLBACK_DPVR_PROBE };
}

export function isMockBridge(): boolean {
  ensureApis();
  return usingMockBridge;
}

/**
 * Returns true ONLY when the native GTK3 shell explicitly declares frameless custom chrome
 * (or when `?chrome=custom` is passed in standalone browser mock preview).
 * Guarantees double titlebars are structurally impossible!
 */
export function hasCustomTitlebar(): boolean {
  if (typeof window === 'undefined') {
    return false;
  }
  if (typeof window.__OPENPICO_LINUX__?.hasCustomTitlebar === 'boolean') {
    return window.__OPENPICO_LINUX__.hasCustomTitlebar;
  }
  if (typeof window.openpicoLinux?.hasCustomTitlebar === 'boolean') {
    return window.openpicoLinux.hasCustomTitlebar;
  }
  if (isMockBridge()) {
    const params = new URLSearchParams(window.location.search);
    return params.get('chrome') === 'custom';
  }
  return false;
}

/** Initiates native GTK3 window drag from the transparent `.app-topbar` drag strip. */
export function startWindowDrag(): void {
  if (typeof window === 'undefined') {
    return;
  }
  if (typeof window.__OPENPICO_LINUX__?.startWindowDrag === 'function') {
    window.__OPENPICO_LINUX__.startWindowDrag();
    return;
  }
  if (typeof window.openpicoLinux?.startWindowDrag === 'function') {
    window.openpicoLinux.startWindowDrag();
    return;
  }
  window.webkit?.messageHandlers?.openpicoIpc?.postMessage({
    kind: 'send',
    channel: 'window-start-drag',
    args: [],
  });
}

/** Syncs the native WebKitGTK canvas background color immediately on theme switch. */
export function setNativeThemeBackground(theme: AppTheme): void {
  if (typeof window === 'undefined') {
    return;
  }
  if (typeof window.__OPENPICO_LINUX__?.setThemeBackground === 'function') {
    window.__OPENPICO_LINUX__.setThemeBackground(theme);
    return;
  }
  if (typeof window.openpicoLinux?.setThemeBackground === 'function') {
    window.openpicoLinux.setThemeBackground(theme);
    return;
  }
  window.webkit?.messageHandlers?.openpicoIpc?.postMessage({
    kind: 'send',
    channel: 'set-theme-background',
    args: [theme],
  });
}

/**
 * Subscribes to a typed `ipcRendererOn` channel and returns an unsubscribe cleanup function.
 */
export function subscribeIpc<C extends IpcListenerChannel>(
  channel: C,
  cb: IpcListenerCallback<C>,
): () => void {
  const apis = getApis();
  apis.ipcRendererOn(channel, cb);
  return () => {
    apis.removeIpcListeners(channel);
  };
}

/** Used by unit tests to inject a fresh isolated mock bridge between test cases. */
export function installCustomMockBridge(controller: MockBridgeController): void {
  if (mockController && mockController !== controller) {
    mockController.dispose();
  }
  mockController = controller;
  usingMockBridge = true;
  if (typeof window !== 'undefined') {
    window.apis = controller.apis;
    window.openpicoLinux = controller.linux;
  }
}

export function resetBridgeForTests(): void {
  if (mockController) {
    mockController.dispose();
    mockController = null;
  }
  usingMockBridge = false;
  if (typeof window !== 'undefined') {
    delete window.apis;
    delete window.openpicoLinux;
  }
}

export * from './contract';
