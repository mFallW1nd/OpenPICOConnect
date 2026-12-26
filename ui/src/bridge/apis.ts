import type {
  AppTheme,
  IpcListenerCallback,
  IpcListenerChannel,
  OpenPicoLinuxExtensions,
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
