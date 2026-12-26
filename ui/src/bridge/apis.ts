import type {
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
