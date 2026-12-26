import { afterEach, describe, expect, it, vi } from 'vitest';
import {
  ALL_SEND_CHANNEL_MAP,
  APP_LISTENER_CHANNELS,
  FUNCTIONAL_SEND_CHANNEL_MAP,
  getApis,
  getLinuxExtensions,
  HELPER_METHODS,
  INVOKE_CHANNEL_MAP,
  isMockBridge,
  OFFSCREEN_LISTENER_CHANNELS,
  resetBridgeForTests,
  TELEMETRY_SEND_CHANNEL_MAP,
  UNIQUE_LISTENER_CHANNELS,
} from '../apis';
import { createMockBridge } from '../mockApis';

describe('WP-9 window.apis IPC contract', () => {
  afterEach(() => {
    resetBridgeForTests();
  });

  it('defines exact channel counts matching WP-9 preload/index.js (6 + 20 + 85 = 111)', () => {
    expect(HELPER_METHODS).toHaveLength(6);
    expect(Object.keys(INVOKE_CHANNEL_MAP)).toHaveLength(20);
    expect(Object.keys(FUNCTIONAL_SEND_CHANNEL_MAP)).toHaveLength(47);
    expect(Object.keys(TELEMETRY_SEND_CHANNEL_MAP)).toHaveLength(38);
    expect(Object.keys(ALL_SEND_CHANNEL_MAP)).toHaveLength(85);
    expect(APP_LISTENER_CHANNELS).toHaveLength(40);
    expect(OFFSCREEN_LISTENER_CHANNELS).toHaveLength(6);
    expect(UNIQUE_LISTENER_CHANNELS).toHaveLength(45);
    expect(new Set(UNIQUE_LISTENER_CHANNELS).size).toBe(45);
  });

  it('exposes exact 111 properties on mock window.apis with zero drift', () => {
    const mock = createMockBridge({ enableStatsTicker: false });
    const expectedKeys = new Set<string>([
      ...HELPER_METHODS,
      ...Object.keys(INVOKE_CHANNEL_MAP),
      ...Object.keys(ALL_SEND_CHANNEL_MAP),
    ]);
    const actualKeys = Object.keys(mock.apis);
    expect(actualKeys).toHaveLength(111);
    expect(new Set(actualKeys)).toEqual(expectedKeys);
    mock.dispose();
  });

  it('auto-installs mock bridge when window.apis is absent and preserves native host bridge when present', () => {
    const autoApis = getApis();
    expect(isMockBridge()).toBe(true);
    expect(autoApis.platform()).toBe('linux');
    expect(getLinuxExtensions()).toBeDefined();

    resetBridgeForTests();
    const nativeMock = createMockBridge({ platform: 'linux', enableStatsTicker: false });
    window.apis = nativeMock.apis;
    expect(getApis()).toBe(nativeMock.apis);
    expect(isMockBridge()).toBe(false);
    nativeMock.dispose();
  });

  it('supports offline-first guest mode, wireless confirm gating, and virtual displays in mock bridge', async () => {
    const mock = createMockBridge({ enableStatsTicker: false });
    const loginStatus = await mock.apis.getLoginStatus();
    expect(loginStatus.accountLoginInfo.loginFlag).toBe(false);
    expect(loginStatus.guestMode).toBe(true);

    const confirmSpy = vi.fn();
    const connectSpy = vi.fn();
    mock.apis.ipcRendererOn('wireless-connect-confirm', confirmSpy);
    mock.apis.ipcRendererOn('hmd-connect', connectSpy);

    const devices = await mock.linux.getDiscoveredDevices();
    const wifiDevice = devices.find((d) => d.transport === 'wifi');
    expect(wifiDevice).toBeDefined();

    await mock.linux.connectDevice(wifiDevice?.id ?? '');
    expect(confirmSpy).toHaveBeenCalledWith(true, wifiDevice?.name);
    expect(connectSpy).not.toHaveBeenCalled();

    mock.apis.sendWirelessConnectConfirmResult(true);
    expect(connectSpy).toHaveBeenCalledWith(1, wifiDevice?.name);

    const afterAdd = await mock.linux.addVirtualDisplay(2560, 1440, 90);
    expect(afterAdd).toHaveLength(2);
    const virtual = afterAdd.find((d) => d.isVirtual);
    expect(virtual).toBeDefined();

    const afterRemove = await mock.linux.removeVirtualDisplay(virtual?.displayId ?? '');
    expect(afterRemove).toHaveLength(1);

    mock.dispose();
  });
});
