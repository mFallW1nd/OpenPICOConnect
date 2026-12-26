import '../../i18n';
import { act, fireEvent, render, screen, waitFor } from '@testing-library/react';
import { Profiler, StrictMode, useCallback, useState, type ReactElement } from 'react';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { installCustomMockBridge, resetBridgeForTests } from '../../bridge/apis';
import { createMockBridge, type MockBridgeController } from '../../bridge/mockApis';
import * as settingsDomain from '../../domain/settings';
import i18n, { applyAppLanguage } from '../../i18n';
import { App } from '../App';
import { AutoOptimizeModal } from '../components/AutoOptimizeModal';
import { GlobalModals } from '../components/GlobalModals';
import { ConnectedView } from '../views/ConnectedView';
import { SettingsView } from '../views/SettingsView';

function selectPicoDropdownOption(comboboxLabel: string, optionName: string | RegExp): void {
  const trigger = screen.getByRole('combobox', { name: comboboxLabel });
  fireEvent.click(trigger);
  const option = screen.getByRole('option', { name: optionName });
  fireEvent.click(option);
}

describe('OpenPICOConnect Main Desktop App', () => {
  let bridge: MockBridgeController;

  beforeEach(async () => {
    delete window.__OPENPICO_LINUX__;
    await applyAppLanguage('en-US');
    bridge = createMockBridge({ platform: 'linux', locale: 'en-US', enableStatsTicker: false });
    installCustomMockBridge(bridge);
  });

  afterEach(() => {
    delete window.__OPENPICO_LINUX__;
    vi.useRealTimers();
    resetBridgeForTests();
  });

  it('enforces double-titlebar immunity and wires window-start-drag only when hasCustomTitlebar is true', async () => {
    const { unmount } = render(<App />);
    expect(await screen.findByTestId('device-card-pico-4-ultra-wifi')).toBeInTheDocument();
    // Default (no native frameless chrome) -> ZERO duplicate window buttons
    expect(screen.queryByRole('button', { name: 'Minimize' })).not.toBeInTheDocument();
    expect(screen.queryByRole('button', { name: 'Close' })).not.toBeInTheDocument();
    // Healthy daemon -> ZERO noisy green service banner on ConnectView
    expect(screen.queryByTestId('service-error-banner')).not.toBeInTheDocument();
    unmount();

    const startDrag = vi.fn();
    window.__OPENPICO_LINUX__ = { hasCustomTitlebar: true, startWindowDrag: startDrag };
    render(<App />);
    expect(await screen.findByRole('button', { name: 'Minimize' })).toBeInTheDocument();
    expect(screen.getByRole('button', { name: 'Close' })).toBeInTheDocument();
    const topbar = document.querySelector('.app-topbar');
    expect(topbar).not.toBeNull();
    if (topbar) {
      fireEvent.pointerDown(topbar, { button: 0 });
    }
    expect(startDrag).toHaveBeenCalledTimes(1);
  });

  it('renders serene home view, confirms wireless pairing with 30s countdown, and displays connected perf panel + virtual displays', async () => {
    render(<App />);

    expect(await screen.findByTestId('device-card-pico-4-ultra-wifi')).toBeInTheDocument();

    // Connect wireless device -> triggers 30s wireless confirm modal
    const wifiCard = screen.getByTestId('device-card-pico-4-ultra-wifi');
    const connectBtn = wifiCard.querySelector('button');
    expect(connectBtn).not.toBeNull();
    if (connectBtn) {
      fireEvent.click(connectBtn);
    }

    expect(await screen.findByTestId('wireless-countdown')).toHaveTextContent('30s');

    // Allow wireless pairing -> transitions to ConnectedView
    fireEvent.click(screen.getByRole('button', { name: 'Allow' }));

    expect(await screen.findByTestId('connected-device-name')).toHaveTextContent(
      'PICO 4 Ultra (Living Room)',
    );
    expect(screen.getByTestId('transport-badge')).toHaveTextContent('Wi-Fi Connection');
    expect(screen.getByTestId('battery-hmd')).toHaveTextContent('78%');
    expect(screen.getByTestId('battery-right')).toHaveTextContent('18%');

    // Desktop streaming perf panel decodes base64 display ID and matches display slot 0
    expect(await screen.findByTestId('desktop-perf-panel')).toBeInTheDocument();
    expect(screen.getByTestId('display-slot-0')).toHaveTextContent('Primary Monitor (DP-1)');
    expect(screen.getByTestId('display-slot-0')).toHaveTextContent('2560 × 1440');

    // Add a virtual display -> slot 1 renders Virtual Display 1
    fireEvent.click(screen.getByRole('button', { name: 'Add Display' }));
    await waitFor(() => {
      expect(screen.getByTestId('display-slot-1')).toHaveTextContent('Virtual Display 1');
    });

    // Remove the virtual display -> returns to single physical display
    fireEvent.click(screen.getByRole('button', { name: 'Remove' }));
    await waitFor(() => {
      expect(screen.getByTestId('display-slot-1')).toHaveTextContent('None');
    });
  });

  it('auto-rejects wireless pairing modal exactly once after 30s countdown under StrictMode', async () => {
    render(
      <StrictMode>
        <App />
      </StrictMode>,
    );
    expect(await screen.findByTestId('device-card-pico-4-ultra-wifi')).toBeInTheDocument();

    vi.useFakeTimers();
    act(() => {
      bridge.emit('wireless-connect-confirm', true, 'PICO 4 Ultra');
    });
    expect(screen.getByTestId('wireless-countdown')).toHaveTextContent('30s');

    act(() => {
      vi.advanceTimersByTime(30_000);
    });

    expect(screen.queryByTestId('wireless-countdown')).not.toBeInTheDocument();
    const confirmResults = bridge
      .getSentLog()
      .filter((entry) => entry.channel === 'wireless-connect-confirm-result');
    expect(confirmResults).toHaveLength(1);
    expect(confirmResults[0]?.args).toEqual([false]);
  });

  it('uses zero raw selects/ranges, shows all 5 Linux settings tabs, fixes reset dirty-check, gates UHD+ modal, and enforces 3s countdown for >600 Mbps AVC bitrate', async () => {
    render(<App />);
    expect(await screen.findByTestId('device-card-pico-4-ultra-usb')).toBeInTheDocument();

    // Open Settings tab
    fireEvent.click(screen.getByRole('button', { name: 'Settings' }));

    // Verify all 5 tabs present on Linux and ZERO raw browser <select> / <input type="range">
    expect(await screen.findByRole('tab', { name: 'Desktop' })).toBeInTheDocument();
    expect(screen.getByRole('tab', { name: 'Game' })).toBeInTheDocument();
    expect(screen.getByRole('tab', { name: 'Audio' })).toBeInTheDocument();
    expect(screen.getByRole('tab', { name: 'General' })).toBeInTheDocument();
    expect(screen.getByRole('tab', { name: 'Lab' })).toBeInTheDocument();
    expect(document.querySelectorAll('select')).toHaveLength(0);
    expect(document.querySelectorAll('input[type="range"]')).toHaveLength(0);

    // Bug #1 fix: Reset button must be disabled on fresh defaults
    expect(screen.getByTestId('reset-game-btn')).toBeDisabled();

    // Selecting UHD triggers confirmation risk modal before updating resolution
    selectPicoDropdownOption('Resolution', /Ultra HD(?!\+)/);
    expect(screen.getByText('High Resolution Notice')).toBeInTheDocument();
    fireEvent.click(screen.getByRole('button', { name: 'Cancel' }));
    expect(screen.getByRole('combobox', { name: 'Resolution' })).toHaveAttribute(
      'data-value',
      'sd',
    );

    // Switch resolution to HD (enables AVC 20-1000 Mbps extended range) and flush SteamVR probe
    fireEvent.click(screen.getByRole('combobox', { name: 'Resolution' }));
    const hdOption = screen.getByRole('option', { name: /High Definition/ });
    await act(async () => {
      fireEvent.click(hdOption);
      await Promise.resolve();
    });
    expect(screen.getByTestId('reset-game-btn')).not.toBeDisabled();

    // Set bitrate above 600 Mbps via inline numeric input -> opens Ultra-High Bitrate Warning with 3s countdown
    vi.useFakeTimers();
    fireEvent.change(screen.getByLabelText('Bitrate value'), { target: { value: '750' } });

    const confirmBtn = screen.getByTestId('ultra-bitrate-confirm');
    expect(confirmBtn).toBeDisabled();
    expect(confirmBtn).toHaveTextContent('3s');

    await act(async () => {
      vi.advanceTimersByTime(3000);
      await Promise.resolve();
    });
    expect(confirmBtn).not.toBeDisabled();
    expect(confirmBtn).toHaveTextContent('Got It');
    fireEvent.click(confirmBtn);

    // Selecting Color Enhancement = "Off" ("none") also sets Gamma = 1.11 (WP-9 §3.4)
    selectPicoDropdownOption('Color Enhancement', 'Off');
    expect(screen.getByLabelText('Gamma value')).toHaveValue('1.11');
  });

  it('preserves independent debounced setting mutations without clobbering and syncs VstColorPickerModal on re-open', async () => {
    render(<App />);
    expect(await screen.findByTestId('device-card-pico-4-ultra-usb')).toBeInTheDocument();

    fireEvent.click(screen.getByRole('button', { name: 'Settings' }));
    expect(await screen.findByLabelText('Image Sharpening value')).toBeInTheDocument();

    vi.useFakeTimers();

    // Edit TWO different debounced settings within the same tick -> neither should clobber the other
    fireEvent.change(screen.getByLabelText('Image Sharpening value'), { target: { value: '88' } });
    fireEvent.change(screen.getByLabelText('Gamma value'), { target: { value: '1.25' } });

    act(() => {
      vi.advanceTimersByTime(500);
    });

    const sentSettings = bridge.getSentLog().filter((entry) => entry.channel === 'update-settings');
    expect(sentSettings).toHaveLength(2);
    expect(sentSettings[0]?.args).toEqual(['game', ['sharpenRate'], 88]);
    expect(sentSettings[1]?.args).toEqual(['game', ['gamma'], 1.25]);
    expect(bridge.getSettings().game.sharpenRate).toBe(88);
    expect(bridge.getSettings().game.gamma).toBe(1.25);

    // Enable VST Passthrough, open picker (sees #FF595E), close, select #29C770, re-open -> synced!
    fireEvent.click(screen.getByRole('switch', { name: 'VST Passthrough' }));
    fireEvent.click(screen.getByRole('button', { name: 'Custom' }));
    expect(screen.getByTestId('vst-picker-hex')).toHaveTextContent('#FF595E');
    expect(document.querySelectorAll('input[type="range"]')).toHaveLength(0);
    fireEvent.click(screen.getByRole('button', { name: 'Cancel' }));

    fireEvent.click(screen.getByRole('button', { name: '#29C770' }));
    fireEvent.click(screen.getByRole('button', { name: 'Custom' }));
    expect(screen.getByTestId('vst-picker-hex')).toHaveTextContent('#29C770');
  });

  it('handles Lab OpenXR runtime rollback failure modal and Developer Mode confirmation', async () => {
    bridge.apis.updateXrRuntime = vi.fn().mockResolvedValue(false);
    render(<App />);
    expect(await screen.findByTestId('device-card-pico-4-ultra-usb')).toBeInTheDocument();

    fireEvent.click(screen.getByRole('button', { name: 'Settings' }));
    fireEvent.click(await screen.findByRole('tab', { name: 'Lab' }));

    // Switching OpenXR runtime when host returns false shows failure modal and keeps steamxr
    selectPicoDropdownOption('OpenXR Runtime', 'PICO XR');
    expect(await screen.findByText('Runtime Switch Failed')).toBeInTheDocument();
    fireEvent.click(screen.getByRole('button', { name: 'Got It' }));
    expect(screen.getByRole('combobox', { name: 'OpenXR Runtime' })).toHaveAttribute(
      'data-value',
      'steamxr',
    );

    // Turning on Developer Mode opens confirmation modal -> exposes Alpha & Depth switches
    fireEvent.click(screen.getByRole('switch', { name: 'Developer Mode' }));
    expect(screen.getByText('Enable Developer Mode')).toBeInTheDocument();
    fireEvent.click(screen.getByRole('button', { name: 'Confirm' }));
    expect(screen.getByRole('switch', { name: 'Alpha Channel' })).toHaveAttribute(
      'aria-checked',
      'true',
    );
    expect(screen.getByRole('switch', { name: 'Depth Channel' })).toHaveAttribute(
      'aria-checked',
      'false',
    );
  });

  it('handles both frequency and upstream typo freqency feedback events, live CN/EN switch via General, Diagnostics, and Export Logs', async () => {
    render(<App />);
    expect(await screen.findByTestId('device-card-pico-4-ultra-usb')).toBeInTheDocument();

    act(() => {
      bridge.emit('feedback-result', { label: 'freqency', countDown: 42 });
    });
    expect(await screen.findByTestId('app-toast')).toHaveTextContent('42s');

    act(() => {
      bridge.emit('feedback-result', { label: 'frequency', countDown: 15 });
    });
    expect(await screen.findByTestId('app-toast')).toHaveTextContent('15s');

    // Open Diagnostics tab
    fireEvent.click(screen.getByRole('button', { name: 'Diagnostics' }));
    expect(await screen.findByText('NVENC Hardware Encoder')).toBeInTheDocument();

    // Open Support tab (zero header) and export logs
    fireEvent.click(screen.getByRole('button', { name: 'Support' }));
    fireEvent.click(screen.getByRole('button', { name: 'Export' }));
    await waitFor(() => {
      expect(screen.getByTestId('app-toast')).toHaveTextContent('Logs saved locally');
    });

    // Switch Language & Appearance cleanly inside Settings -> General
    fireEvent.click(screen.getByRole('button', { name: 'Settings' }));
    fireEvent.click(await screen.findByRole('tab', { name: 'General' }));
    selectPicoDropdownOption('Language', '简体中文');
    await waitFor(() => {
      expect(screen.getByRole('button', { name: '设置' })).toBeInTheDocument();
    });
  });

  it('renders real proto3 MessageToJsonString stats, avoids fake initial battery, resets state on disconnect, and caps only virtual displays at 3', async () => {
    const threePhysical = [
      {
        displayId: '1001',
        name: 'Monitor 1',
        width: 3840,
        height: 2160,
        frameRate: 90,
        positionX: 0,
        positionY: 0,
        isVirtual: false,
        active: true,
      },
      {
        displayId: '1002',
        name: 'Monitor 2',
        width: 2560,
        height: 1440,
        frameRate: 60,
        positionX: 3840,
        positionY: 0,
        isVirtual: false,
        active: true,
      },
      {
        displayId: '1003',
        name: 'Monitor 3',
        width: 1920,
        height: 1080,
        frameRate: 60,
        positionX: 6400,
        positionY: 0,
        isVirtual: false,
        active: true,
      },
    ];
    let currentDisplays = [...threePhysical];
    bridge.linux.getVirtualDisplays = vi
      .fn()
      .mockImplementation(() => Promise.resolve(currentDisplays));
    bridge.linux.addVirtualDisplay = vi
      .fn()
      .mockImplementation((w: number, h: number, fps: number) => {
        const vCount = currentDisplays.filter((d) => d.isVirtual).length;
        if (vCount < 3) {
          currentDisplays = [
            ...currentDisplays,
            {
              displayId: `VIRTUAL-${vCount + 1}`,
              name: `Virtual ${vCount + 1}`,
              width: w,
              height: h,
              frameRate: fps,
              positionX: 8320 + vCount * w,
              positionY: 0,
              isVirtual: true,
              active: true,
            },
          ];
        }
        return Promise.resolve(currentDisplays);
      });

    render(<App />);
    expect(await screen.findByTestId('device-card-pico-4-ultra-usb')).toBeInTheDocument();

    // Direct hmd-connect with NO battery events yet -> MUST show unknown '—'
    act(() => {
      bridge.emit('hmd-connect', 1, 'SPARROW');
    });
    expect(await screen.findByTestId('connected-device-name')).toHaveTextContent('PICO 4 Ultra');
    expect(screen.getByTestId('battery-hmd')).toHaveTextContent('—');
    expect(screen.getByTestId('battery-left')).toHaveTextContent('—');
    expect(screen.getByTestId('battery-right')).toHaveTextContent('—');

    // Feed real C++ MessageToJsonString output (proto3 int64 as strings + raw/base64 display IDs)
    act(() => {
      bridge.emit('update-battery-info', 'kDeviceTypeHead', '', 91);
      bridge.emit('update-desktop-streaming-statistics', {
        bitrate_kbps: '61440',
        frame_rate: '90',
        total_delay: '15',
        game_render_time_cost: '0',
        encode_time_cost: '4',
        decode_time_cost: '5',
        transport_delay: '6',
        content_type: 'kStreamingContentDesktop',
        gpu_device_type: 'NVIDIA GeForce RTX 3060',
        video_stream_stats: [
          {
            description: '1001',
            bitrate_kbps: '61440',
            frame_rate: '90',
            width: '3840',
            height: '2160',
            encode_time_cost: '4',
            transport_delay: '6',
            decode_time_cost: '5',
            total_delay: '15',
          },
          {
            description: btoa('1002\0'),
            bitrate_kbps: '40960',
            frame_rate: '60',
            width: '2560',
            height: '1440',
          },
        ],
      });
      bridge.emit('update-desktop-streaming-hmd-event', {
        wireless_channel: 'Ch 36',
        wireless_frequency: '5 GHz',
        wireless_speed: '1200 Mbps',
        wireless_rssi: '-44 dBm',
        display_names: ['Monitor 1', 'Monitor 2'],
        display_id: ['1001', '1002'],
      });
    });

    expect(screen.getByTestId('battery-hmd')).toHaveTextContent('91%');
    expect(screen.getByTestId('perf-current-bitrate')).toHaveTextContent('60 Mbps');
    expect(screen.getByTestId('perf-bitrate-limit')).toHaveTextContent('100 Mbps');
    expect(screen.getByTestId('perf-fps')).toHaveTextContent('90 fps');
    expect(screen.getByTestId('perf-latency-breakdown')).toHaveTextContent('4/6/5 ms');
    expect(screen.getByTestId('perf-total-latency')).toHaveTextContent('15 ms');
    expect(screen.getByTestId('display-slot-0')).toHaveTextContent('3840 × 2160');
    expect(screen.getByTestId('display-slot-1')).toHaveTextContent('2560 × 1440');

    // Even with 3 physical displays, Add Display MUST stay enabled
    const addBtn = screen.getByRole('button', { name: 'Add Display' });
    expect(addBtn).not.toBeDisabled();

    // Disconnect clears battery, stats, hmdEvent, and wirelessConfirm cleanly
    act(() => {
      bridge.emit('wireless-connect-confirm', true, 'Stale HMD');
      bridge.emit('hmd-disconnect');
    });
    expect(screen.queryByTestId('wireless-countdown')).not.toBeInTheDocument();

    act(() => {
      bridge.emit('hmd-connect', 3, 'swan');
    });
    expect(await screen.findByTestId('connected-device-name')).toHaveTextContent('PICO Space Pro');
    expect(screen.getByTestId('battery-hmd')).toHaveTextContent('—');
    expect(screen.queryByTestId('desktop-perf-panel')).not.toBeInTheDocument();

    // USB session with missing delay telemetry MUST render '—' under Total Latency (never ABR On/Off)
    // and show Auto Bitrate status in place of N/A wireless speed
    act(() => {
      bridge.emit('update-desktop-streaming-statistics', {
        bitrate_kbps: '0',
        frame_rate: '90',
        content_type: 'kStreamingContentDesktop',
        gpu_device_type: 'NVIDIA GeForce RTX 3060',
        video_stream_stats: [{ description: '1001', bitrate_kbps: '61440', frame_rate: '90' }],
      });
    });
    expect(screen.getByTestId('perf-current-bitrate')).toHaveTextContent('0 Kbps');
    expect(screen.getByTestId('perf-bitrate-limit')).toHaveTextContent('60 Mbps');
    expect(screen.getByTestId('perf-total-latency')).toHaveTextContent('—');
    expect(screen.getByTestId('perf-secondary-link')).toHaveTextContent('On');
  });

  it('persists general.theme + syncs native background, closes dismissible PicoModal on backdrop click, shows no-LAN-IP fallback, and re-probes diagnostics on restart', async () => {
    const diagSpy = vi.fn().mockResolvedValue({
      sessionType: 'wayland',
      compositor: 'GNOME Shell',
      gpuName: 'NVIDIA RTX 3060',
      renderNode: '/dev/dri/renderD128',
      encoders: {
        nvenc: true,
        vaapi: false,
        vulkanVideo: false,
        software: true,
        av1: false,
        hevc10: true,
      },
      capabilities: [],
      daemonUnit: 'openpico-server.service',
      pipePath: '/run/user/1000/openpicoconnect/control.sock',
    });
    bridge.linux.getLinuxDiagnostics = diagSpy;

    render(<App />);
    expect(await screen.findByTestId('device-card-pico-4-ultra-usb')).toBeInTheDocument();

    // Clear LAN IPs, open View IP modal -> shows calm muted fallback & closes on backdrop click
    act(() => {
      bridge.emit('update-network-interface', '', []);
    });
    fireEvent.click(screen.getByRole('button', { name: 'View IP' }));
    expect(screen.getByTestId('wifi-no-lan-ip')).toHaveTextContent('No LAN IP detected');
    const backdrop = document.querySelector('.pico-modal-backdrop');
    expect(backdrop).not.toBeNull();
    if (backdrop) {
      fireEvent.click(backdrop);
    }
    expect(screen.queryByTestId('wifi-no-lan-ip')).not.toBeInTheDocument();

    // Switch Appearance -> Dark persists general.theme and emits set-theme-background
    fireEvent.click(screen.getByRole('button', { name: 'Settings' }));
    fireEvent.click(await screen.findByRole('tab', { name: 'General' }));
    selectPicoDropdownOption('Appearance', 'Dark');
    expect(document.documentElement.getAttribute('data-theme')).toBe('dark');
    expect(bridge.getSettings().general.theme).toBe('dark');
    expect(
      bridge
        .getSentLog()
        .some((entry) => entry.channel === 'set-theme-background' && entry.args[0] === 'dark'),
    ).toBe(true);

    // Diagnostics: optional unsupported encoders use calm .muted dot when NVENC is available,
    // and Restart Service shows toast + re-probes getLinuxDiagnostics()
    fireEvent.click(screen.getByRole('button', { name: 'Diagnostics' }));
    expect(await screen.findByText('Vulkan Video')).toBeInTheDocument();
    expect(document.querySelectorAll('.diag-encoder-strip .status-dot.muted').length).toBe(3);
    expect(document.querySelectorAll('.diag-encoder-strip .status-dot.warn').length).toBe(0);

    const callsBeforeRestart = diagSpy.mock.calls.length;
    fireEvent.click(screen.getByRole('button', { name: 'Restart Service' }));
    await waitFor(() => {
      expect(screen.getByTestId('app-toast')).toHaveTextContent('Streaming service restarted');
      expect(diagSpy.mock.calls.length).toBeGreaterThan(callsBeforeRestart);
    });
  });

  it('previews hardware Auto-Optimize diff from Diagnostics, applies optimal settings, and shows already-optimal state from Settings', async () => {
    render(<App />);
    expect(await screen.findByTestId('device-card-pico-4-ultra-usb')).toBeInTheDocument();

    // Open Auto-Optimize from Diagnostics header
    fireEvent.click(screen.getByRole('button', { name: 'Diagnostics' }));
    fireEvent.click(await screen.findByTestId('diag-auto-optimize-btn'));

    expect(await screen.findByTestId('auto-optimize-hw-summary')).toHaveTextContent(
      'NVIDIA GeForce RTX 3060 (12 GB) · NVENC',
    );
    expect(screen.getByTestId('auto-opt-row-resolution')).toHaveTextContent(
      'High Definition (2208px)',
    );
    expect(screen.getByTestId('auto-opt-row-codec')).toHaveTextContent('HEVC 10-bit');
    expect(screen.getByTestId('auto-opt-row-bitrate')).toHaveTextContent('50 Mbps');
    expect(screen.getByTestId('auto-opt-row-refreshRate')).toHaveTextContent('90 Hz');
    expect(screen.getByTestId('auto-opt-row-sharpen')).toHaveTextContent('Image Sharpening');
    for (const label of document.querySelectorAll('.auto-opt-label')) {
      expect(label.textContent).not.toContain('settings.');
    }

    // Apply optimal settings -> updates state, closes modal, shows toast
    fireEvent.click(screen.getByTestId('auto-optimize-apply-btn'));
    await waitFor(() => {
      expect(screen.queryByTestId('auto-optimize-diff-list')).not.toBeInTheDocument();
      expect(screen.getByTestId('app-toast')).toHaveTextContent(
        'Applied optimal settings for your hardware',
      );
    });
    expect(bridge.getSettings().game.resolution).toBe('hd');
    expect(bridge.getSettings().game.codec).toBe('hevc');
    expect(bridge.getSettings().game.bitDepth).toBe(10);
    expect(bridge.getSettings().game.refreshRate).toBe(90);

    // Re-open from Settings -> Game footer -> shows serene already-optimal state with single Close button
    fireEvent.click(screen.getByRole('button', { name: 'Settings' }));
    fireEvent.click(await screen.findByTestId('settings-auto-optimize-btn'));
    expect(await screen.findByTestId('auto-optimize-already-optimal')).toHaveTextContent(
      'Your settings already match the optimal profile for this hardware.',
    );
    expect(screen.queryByTestId('auto-optimize-apply-btn')).not.toBeInTheDocument();
    fireEvent.click(screen.getByTestId('auto-optimize-close-btn'));
    expect(screen.queryByTestId('auto-optimize-already-optimal')).not.toBeInTheDocument();
  });

  it('hides Clear Trusted Devices when empty, shows count after first wireless approval, and clears cleanly', async () => {
    render(<App />);
    expect(await screen.findByTestId('device-card-pico-4-ultra-wifi')).toBeInTheDocument();

    // Initially empty -> Clear Trusted button must NOT be rendered
    fireEvent.click(screen.getByRole('button', { name: 'Settings' }));
    fireEvent.click(await screen.findByRole('tab', { name: 'General' }));
    expect(screen.queryByTestId('clear-trusted-devices-btn')).not.toBeInTheDocument();

    // First wireless connection prompts confirm -> approving trusts the headset
    fireEvent.click(screen.getByRole('button', { name: 'Devices' }));
    const wifiCard = await screen.findByTestId('device-card-pico-4-ultra-wifi');
    const connectBtn = wifiCard.querySelector('button');
    expect(connectBtn).not.toBeNull();
    if (connectBtn) {
      fireEvent.click(connectBtn);
    }
    expect(await screen.findByTestId('wireless-countdown')).toBeInTheDocument();
    fireEvent.click(screen.getByRole('button', { name: 'Allow' }));
    expect(await screen.findByTestId('connected-device-name')).toBeInTheDocument();
    expect(bridge.getSettings().general.trustedDevices).toEqual(['pico-4-ultra-wifi']);

    // Navigate to Settings -> General -> shows Clear Trusted (1), clicking clears to [] + shows toast
    fireEvent.click(screen.getByRole('button', { name: 'Settings' }));
    fireEvent.click(await screen.findByRole('tab', { name: 'General' }));
    const clearBtn = await screen.findByTestId('clear-trusted-devices-btn');
    expect(clearBtn).toHaveTextContent('Clear Trusted (1)');
    fireEvent.click(clearBtn);
    expect(bridge.getSettings().general.trustedDevices).toEqual([]);
    expect(screen.queryByTestId('clear-trusted-devices-btn')).not.toBeInTheDocument();
    expect(screen.getByTestId('app-toast')).toHaveTextContent('Trusted devices cleared');
  });

  it('handles close-with-fiflag without bounce, collapses virtual display list freely, merges partial telemetry without flicker, and survives malformed vstChromaKey', async () => {
    render(<App />);
    expect(await screen.findByTestId('device-card-pico-4-ultra-usb')).toBeInTheDocument();

    // close-with-fiflag opens Close-to-Tray modal directly with zero bounce to close-app-check
    const closeChecksBefore = bridge
      .getSentLog()
      .filter((e) => e.channel === 'close-app-check').length;
    act(() => {
      bridge.emit('close-with-fiflag');
    });
    expect(screen.getByText('Close Window')).toBeInTheDocument();
    expect(bridge.getSentLog().filter((e) => e.channel === 'close-app-check').length).toBe(
      closeChecksBefore,
    );
    fireEvent.click(screen.getByRole('button', { name: 'Minimize to Tray' }));
    expect(screen.queryByText('Close Window')).not.toBeInTheDocument();

    // Malformed vstChromaKey from disk does not crash Settings rendering
    const brokenSettings = structuredClone(bridge.getSettings());
    (brokenSettings.lab as unknown as Record<string, unknown>).vstChromaKey = {
      enabled: true,
      keyColor: 'bad',
      historyColors: null,
    };
    act(() => {
      bridge.emit('set-settings-state', brokenSettings, false, true);
    });

    // Connect USB -> add virtual display -> list auto-expands -> clicking header collapses it cleanly
    const usbCard = screen.getByTestId('device-card-pico-4-ultra-usb');
    const usbBtn = usbCard.querySelector('button');
    if (usbBtn) {
      fireEvent.click(usbBtn);
    }
    expect(await screen.findByTestId('desktop-perf-panel')).toBeInTheDocument();
    fireEvent.click(screen.getByRole('button', { name: 'Add Display' }));
    expect(await screen.findByRole('button', { name: 'Remove' })).toBeInTheDocument();

    const summaryBtn = screen.getByRole('button', { name: /Virtual Displays/ });
    fireEvent.click(summaryBtn);
    expect(screen.queryByRole('button', { name: 'Remove' })).not.toBeInTheDocument();

    // Partial telemetry missing gpu/streams/decode MUST NOT flash '—' or hide panel
    act(() => {
      bridge.emit('update-desktop-streaming-statistics', {
        bitrate_kbps: '51200',
        frame_rate: '90',
        encode_time_cost: '4',
        transport_delay: '5',
        decode_time_cost: '6',
        total_delay: '15',
        content_type: 'kStreamingContentDesktop',
        gpu_device_type: 'NVIDIA GeForce RTX 3060',
        video_stream_stats: [
          {
            description: 'DP-1',
            width: '3840',
            height: '2160',
            frame_rate: '90',
            bitrate_kbps: '51200',
          },
        ],
      });
    });
    act(() => {
      bridge.emit('update-desktop-streaming-statistics', {
        bitrate_kbps: '46080',
        video_stream_stats: [],
      });
    });
    expect(screen.getByTestId('desktop-perf-panel')).toBeInTheDocument();
    expect(screen.getByTestId('perf-current-bitrate')).toHaveTextContent('45 Mbps');
    expect(screen.getByTestId('perf-total-latency')).toHaveTextContent('15 ms');
  });

  it('skips React re-renders on identical telemetry ticks and isolates memoized views from unrelated parent state updates', async () => {
    const appRenders = vi.fn();
    render(
      <Profiler id="app-root" onRender={appRenders}>
        <App />
      </Profiler>,
    );
    await waitFor(() => {
      expect(bridge.getSentLog().some((e) => e.channel === 'start-connecting')).toBe(true);
    });

    const steadyStats = {
      bitrate_kbps: '51200',
      frame_rate: '90',
      encode_time_cost: '4',
      transport_delay: '5',
      decode_time_cost: '6',
      total_delay: '15',
      content_type: 'kStreamingContentDesktop',
      gpu_device_type: 'NVIDIA GeForce RTX 3060',
      video_stream_stats: [
        {
          description: 'DP-1',
          width: '3840',
          height: '2160',
          frame_rate: '90',
          bitrate_kbps: '51200',
        },
      ],
    };
    const steadyHmd = {
      usb_speed: '5 Gbps',
      usb_type: 'USB 3.2',
      display_names: ['Primary Monitor'],
      display_id: ['DP-1'],
    };

    const normalizeSpy = vi.spyOn(settingsDomain, 'normalizeDeviceName');
    const dirtySpy = vi.spyOn(settingsDomain, 'isSettingsDirty');

    act(() => {
      bridge.emit('hmd-connect', 3, 'swan');
      bridge.emit('update-battery-info', 'kDeviceTypeHead', '', 88);
      bridge.emit('update-desktop-streaming-statistics', steadyStats);
      bridge.emit('update-desktop-streaming-hmd-event', steadyHmd);
    });
    expect(await screen.findByTestId('perf-current-bitrate')).toHaveTextContent('50 Mbps');

    const appCountBefore = appRenders.mock.calls.length;
    const connectedCountBefore = normalizeSpy.mock.calls.length;
    for (let i = 0; i < 8; i += 1) {
      act(() => {
        bridge.emit('update-battery-info', 'kDeviceTypeHead', '', 88);
        bridge.emit('update-desktop-streaming-statistics', {
          ...steadyStats,
          bitrate_kbps: 51200,
          video_stream_stats: i % 2 === 0 ? [] : steadyStats.video_stream_stats,
        });
        bridge.emit('update-desktop-streaming-hmd-event', { ...steadyHmd });
      });
    }
    expect(appRenders.mock.calls.length).toBe(appCountBefore);
    expect(normalizeSpy.mock.calls.length).toBe(connectedCountBefore);

    // Changing bitrate actually triggers a render and updates DOM
    act(() => {
      bridge.emit('update-desktop-streaming-statistics', { bitrate_kbps: '61440' });
    });
    expect(appRenders.mock.calls.length).toBeGreaterThan(appCountBefore);
    expect(normalizeSpy.mock.calls.length).toBeGreaterThan(connectedCountBefore);
    expect(screen.getByTestId('perf-current-bitrate')).toHaveTextContent('60 Mbps');

    // Subsequent steady ticks stay at 0 renders, and a follow-up bitrate change renders strictly 1x
    const appAfter60 = appRenders.mock.calls.length;
    const connectedAfter60 = normalizeSpy.mock.calls.length;
    for (let i = 0; i < 4; i += 1) {
      act(() => {
        bridge.emit('update-desktop-streaming-statistics', { bitrate_kbps: 61440 });
      });
    }
    expect(appRenders.mock.calls.length).toBe(appAfter60);
    expect(normalizeSpy.mock.calls.length).toBe(connectedAfter60);

    act(() => {
      bridge.emit('update-desktop-streaming-statistics', { bitrate_kbps: '71680' });
    });
    expect(normalizeSpy.mock.calls.length).toBe(connectedAfter60 + 1);
    expect(screen.getByTestId('perf-current-bitrate')).toHaveTextContent('70 Mbps');

    // Memoized child views & modals must NOT re-render on unrelated parent state churn
    const stableBattery: settingsDomain.BatteryState = {
      headset: 88,
      leftController: 74,
      rightController: 72,
    };
    const stableDisplays = [] as const;
    const stableSettings = settingsDomain.createDefaultSettings('linux', 'en-US');
    const stableWireless = { visible: false, deviceName: 'PICO Space Pro' };
    const stableProgress = { downloadedMB: 0, percentage: 0 };

    function MemoHarness(): ReactElement {
      const [unrelatedTick, setUnrelatedTick] = useState(0);
      const noop = useCallback(() => undefined, []);
      const noopXr = useCallback(() => Promise.resolve(true), []);

      return (
        <div>
          <button
            type="button"
            data-testid="bump-unrelated"
            onClick={() => setUnrelatedTick((n) => n + 1)}
          >
            {unrelatedTick}
          </button>
          <ConnectedView
            platform="linux"
            connectType={3}
            deviceName="swan"
            battery={stableBattery}
            autoBitrate
            perfPanelEnabled={false}
            stats={steadyStats}
            hmdEvent={steadyHmd}
            wiredNetworkFlag
            localGpuModel="RTX 3060"
            localCpuModel="Ryzen"
            virtualDisplays={stableDisplays}
            onDisconnect={noop}
            onTogglePerfPanel={noop}
            onAddVirtualDisplay={noop}
            onRemoveVirtualDisplay={noop}
            onArrangeDisplays={noop}
          />
          <SettingsView
            platform="linux"
            settings={stableSettings}
            activeTab="game"
            theme="light"
            discoveryMode="public"
            appVersion="20.6.7"
            hasUpdate={false}
            av1Supported
            hevc10Supported
            ftEnabled
            dpvrVisible={false}
            dpvrControlsEnabled
            steamvrRunning={false}
            steamvrConfig={null}
            onTabChange={noop}
            onThemeChange={noop}
            onDiscoveryModeChange={noop}
            onMutateSetting={noop}
            onResetScope={noop}
            onOpenAutoOptimize={noop}
            onRestartSteamVR={noop}
            onCheckUpdate={noop}
            onUpdateXrRuntime={noopXr}
          />
          <GlobalModals
            platform="linux"
            appVersion="20.6.7"
            wirelessConfirm={stableWireless}
            onWirelessConfirmResult={noop}
            closeToTrayVisible={false}
            onCloseToTrayResult={noop}
            quitConfirmVisible={false}
            onQuitConfirmCancel={noop}
            onQuitConfirmAgree={noop}
            versionMismatchVisible={false}
            onVersionMismatchClose={noop}
            onVersionMismatchUpdate={noop}
            upgradeModalVisible={false}
            upgradePhase="no-upgrade"
            upgradeProgress={stableProgress}
            upgradeInfo={null}
            grayUpgradeInfo={null}
            onUpgradeClose={noop}
            onDownloadUpdate={noop}
            onInstallUpdate={noop}
            onRedownloadUpdate={noop}
          />
          <AutoOptimizeModal
            visible={false}
            loading={false}
            applying={false}
            error={null}
            recommendation={null}
            onClose={noop}
            onApply={noop}
          />
        </div>
      );
    }

    const tSpy = vi.spyOn(i18n, 't');
    render(<MemoHarness />);
    const normAfterMount = normalizeSpy.mock.calls.length;
    const dirtyAfterMount = dirtySpy.mock.calls.length;
    const tAfterMount = tSpy.mock.calls.length;
    expect(normAfterMount).toBeGreaterThan(connectedCountBefore);
    expect(dirtyAfterMount).toBeGreaterThan(0);
    expect(tAfterMount).toBeGreaterThan(0);

    const bumpBtn = screen.getByTestId('bump-unrelated');
    for (let i = 0; i < 5; i += 1) {
      fireEvent.click(bumpBtn);
    }
    expect(bumpBtn).toHaveTextContent('5');
    expect(normalizeSpy.mock.calls.length).toBe(normAfterMount);
    expect(dirtySpy.mock.calls.length).toBe(dirtyAfterMount);
    expect(tSpy.mock.calls.length).toBe(tAfterMount);

    normalizeSpy.mockRestore();
    dirtySpy.mockRestore();
    tSpy.mockRestore();
  });

  it('supports keyboard accessibility across sidebar aria-current, dropdown Escape/activedescendant, and modal Escape/focus-restore', async () => {
    render(<App />);
    expect(await screen.findByTestId('device-card-pico-4-ultra-usb')).toBeInTheDocument();

    const devicesNav = screen.getByRole('button', { name: 'Devices' });
    const settingsNav = screen.getByRole('button', { name: 'Settings' });
    expect(devicesNav).toHaveAttribute('aria-current', 'page');
    expect(settingsNav).not.toHaveAttribute('aria-current');

    // View IP modal: Escape closes and restores focus to trigger button
    const viewIpBtn = screen.getByRole('button', { name: 'View IP' });
    viewIpBtn.focus();
    fireEvent.click(viewIpBtn);
    expect(screen.getByRole('dialog')).toBeInTheDocument();
    fireEvent.keyDown(document, { key: 'Escape' });
    expect(screen.queryByRole('dialog')).not.toBeInTheDocument();
    expect(document.activeElement).toBe(viewIpBtn);

    // Settings dropdown: ArrowDown opens w/ aria-activedescendant, Escape closes & restores focus
    fireEvent.click(settingsNav);
    expect(settingsNav).toHaveAttribute('aria-current', 'page');
    const codecCombo = await screen.findByRole('combobox', { name: 'Video Codec' });
    codecCombo.focus();
    fireEvent.keyDown(codecCombo, { key: 'ArrowDown' });
    expect(codecCombo).toHaveAttribute('aria-expanded', 'true');
    expect(codecCombo.getAttribute('aria-activedescendant')).toMatch(/-opt-\d+$/);
    fireEvent.keyDown(document, { key: 'Escape' });
    expect(codecCombo).toHaveAttribute('aria-expanded', 'false');
    expect(document.activeElement).toBe(codecCombo);
  });

  it('wires SteamVR driver install/uninstall, VRCFT OSC, HDR10/AV1 capability gating, Wayland PCH edge, DP-VR badge, and ZH/EN i18n', async () => {
    bridge.linux.probeDpvr = vi.fn().mockResolvedValue({
      detected: true,
      displayName: 'PICO Space Pro DP',
      connectorName: 'DP-2',
      drmCardPath: '/dev/dri/card1',
      width: 5176,
      height: 2804,
      refreshHz: 90,
      waylandDrmLeaseCompiled: true,
    });

    render(<App />);
    expect(await screen.findByTestId('device-card-pico-4-ultra-usb')).toBeInTheDocument();

    // Open Settings -> Game tab
    fireEvent.click(screen.getByRole('button', { name: 'Settings' }));
    expect(await screen.findByTestId('setting-row-hdr10')).toBeInTheDocument();
    expect(document.querySelectorAll('select')).toHaveLength(0);
    expect(document.querySelectorAll('input[type="range"]')).toHaveLength(0);

    // HDR10 toggle works when 10-bit HEVC is supported, and disables cleanly when unsupported.
    const hdr10Switch = screen.getByRole('switch', { name: 'HDR10 (10-bit PQ BT.2020)' });
    expect(hdr10Switch).not.toBeDisabled();
    fireEvent.click(hdr10Switch);
    expect(bridge.getSettings().linux.hdr10Enabled).toBe(true);

    act(() => {
      bridge.emit('set-hevc-main10-option-state', false);
      bridge.emit('set-av1-option-state', false);
    });
    expect(hdr10Switch).toBeDisabled();
    expect(screen.getByTestId('setting-row-hdr10')).toHaveTextContent(
      'Requires hardware 10-bit HEVC Main10 GPU support.',
    );

    // AV1 option inside Codec dropdown is disabled when set-av1-option-state(false) fired.
    fireEvent.click(screen.getByRole('combobox', { name: 'Video Codec' }));
    expect(screen.getByRole('option', { name: /AV1/ })).toBeDisabled();
    fireEvent.keyDown(document, { key: 'Escape' });

    // VRCFaceTracking (OSC) displays port 127.0.0.1:9000 and persists linux.vrcftOscEnabled.
    expect(screen.getByTestId('setting-row-vrcft-osc')).toHaveTextContent('127.0.0.1:9000');
    const vrcftSwitch = screen.getByRole('switch', { name: 'VRCFaceTracking (OSC)' });
    fireEvent.click(vrcftSwitch);
    expect(bridge.getSettings().linux.vrcftOscEnabled).toBe(true);

    // SteamVR Linux Driver one-click Install -> Uninstall lifecycle.
    expect(screen.getByTestId('steamvr-driver-status')).toHaveTextContent('Not Registered');
    fireEvent.click(screen.getByTestId('steamvr-driver-action-btn'));
    await waitFor(() => {
      expect(screen.getByTestId('steamvr-driver-status')).toHaveTextContent('Installed');
      expect(screen.getByTestId('steamvr-driver-action-btn')).toHaveTextContent('Uninstall');
    });
    fireEvent.click(screen.getByTestId('steamvr-driver-action-btn'));
    await waitFor(() => {
      expect(screen.getByTestId('steamvr-driver-status')).toHaveTextContent('Not Registered');
      expect(screen.getByTestId('steamvr-driver-action-btn')).toHaveTextContent('Install Driver');
    });

    // DP-VR Direct Mode probe updates badge in Game Settings and Diagnostics.
    expect(screen.getByTestId('game-dpvr-status')).toHaveTextContent('Not Detected');
    fireEvent.click(screen.getByTestId('game-dpvr-probe-btn'));
    await waitFor(() => {
      expect(screen.getByTestId('game-dpvr-status')).toHaveTextContent('Detected');
      expect(screen.getByTestId('setting-row-dpvr-status')).toHaveTextContent('PICO Space Pro DP');
    });

    // General tab -> Wayland PCH Edge selector updates linux.pchEdge.
    fireEvent.click(screen.getByRole('tab', { name: 'General' }));
    expect(await screen.findByTestId('setting-row-pch-edge')).toBeInTheDocument();
    selectPicoDropdownOption('Wayland Edge Control (PCH)', 'Right');
    expect(bridge.getSettings().linux.pchEdge).toBe('right');

    // Diagnostics view shows live DP-VR Direct Mode status.
    fireEvent.click(screen.getByRole('button', { name: 'Diagnostics' }));
    expect(await screen.findByTestId('diag-dpvr-row')).toHaveTextContent('PICO Space Pro DP');
    expect(screen.getByTestId('diag-dpvr-status')).toHaveTextContent('Detected');

    // Switch language to Chinese and verify localized strings render without missing keys.
    await act(async () => {
      await applyAppLanguage('zh-Hans-CN');
    });
    expect(screen.getByTestId('diag-dpvr-row')).toHaveTextContent('DP-VR 直连显示');
    expect(screen.getByTestId('diag-dpvr-status')).toHaveTextContent('已检测到');

    // DP-VR probe failure surfaces an error toast instead of silently swallowing errors.
    bridge.linux.probeDpvr = vi.fn().mockRejectedValue(new Error('DRM probe failed'));
    fireEvent.click(screen.getByTestId('diag-dpvr-probe-btn'));
    await waitFor(() => {
      expect(screen.getByTestId('app-toast')).toHaveTextContent('DP-VR 直连显示检测失败');
    });
  });
});
