import '../../i18n';
import { act, fireEvent, render, screen, waitFor } from '@testing-library/react';
import { StrictMode } from 'react';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { installCustomMockBridge, resetBridgeForTests } from '../../bridge/apis';
import { createMockBridge, type MockBridgeController } from '../../bridge/mockApis';
import { applyAppLanguage } from '../../i18n';
import { App } from '../App';

describe('OpenPICOConnect Main Desktop App', () => {
  let bridge: MockBridgeController;

  beforeEach(async () => {
    await applyAppLanguage('en-US');
    bridge = createMockBridge({ platform: 'linux', locale: 'en-US', enableStatsTicker: false });
    installCustomMockBridge(bridge);
  });

  afterEach(() => {
    vi.useRealTimers();
    resetBridgeForTests();
  });

  it('renders Linux offline-first home view, confirms wireless pairing with 30s countdown, and displays connected perf panel + virtual displays', async () => {
    render(<App />);

    expect(await screen.findByTestId('service-banner')).toHaveTextContent(
      'openpico-server daemon running',
    );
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
    fireEvent.click(screen.getByRole('button', { name: 'Add Virtual Display (2560×1440)' }));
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

  it('shows all 5 Linux settings tabs, fixes reset dirty-check, gates UHD+ modal, and enforces 3-second countdown for >600 Mbps AVC bitrate', async () => {
    render(<App />);
    expect(await screen.findByTestId('device-card-pico-4-ultra-usb')).toBeInTheDocument();

    // Open Settings tab
    fireEvent.click(screen.getByRole('button', { name: 'Settings' }));

    // Verify all 5 tabs present on Linux
    expect(await screen.findByRole('tab', { name: 'Desktop' })).toBeInTheDocument();
    expect(screen.getByRole('tab', { name: 'Game' })).toBeInTheDocument();
    expect(screen.getByRole('tab', { name: 'Audio' })).toBeInTheDocument();
    expect(screen.getByRole('tab', { name: 'General' })).toBeInTheDocument();
    expect(screen.getByRole('tab', { name: 'Lab' })).toBeInTheDocument();

    // Bug #1 fix: Reset button must be disabled on fresh defaults
    expect(screen.getByTestId('reset-game-btn')).toBeDisabled();

    // Selecting UHD triggers confirmation risk modal before updating resolution
    fireEvent.change(screen.getByLabelText('Video Resolution'), { target: { value: 'uhd' } });
    expect(screen.getByText('High Resolution Warning')).toBeInTheDocument();
    fireEvent.click(screen.getByRole('button', { name: 'Cancel' }));
    expect(screen.getByLabelText('Video Resolution')).toHaveValue('sd');

    // Switch resolution to HD (enables AVC 20-1000 Mbps extended range) and flush SteamVR probe
    await act(async () => {
      fireEvent.change(screen.getByLabelText('Video Resolution'), { target: { value: 'hd' } });
      await Promise.resolve();
    });
    expect(screen.getByTestId('reset-game-btn')).not.toBeDisabled();

    // Slide bitrate above 600 Mbps -> opens Ultra-High Bitrate Warning with 3s mandatory countdown
    vi.useFakeTimers();
    fireEvent.change(screen.getByLabelText('Bitrate Cap'), { target: { value: '750' } });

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

    // Selecting Color Mode = "none" also sets Gamma = 1.11 (WP-9 §3.4)
    fireEvent.change(screen.getByLabelText('Color Enhancement'), { target: { value: 'none' } });
    expect(screen.getByLabelText('Gamma')).toHaveValue('1.11');
  });

  it('preserves independent debounced setting mutations without clobbering and syncs VstColorPickerModal on re-open', async () => {
    render(<App />);
    expect(await screen.findByTestId('device-card-pico-4-ultra-usb')).toBeInTheDocument();

    fireEvent.click(screen.getByRole('button', { name: 'Settings' }));
    expect(await screen.findByLabelText('Image Sharpening')).toBeInTheDocument();

    vi.useFakeTimers();

    // Edit TWO different debounced settings within the same tick -> neither should clobber the other
    fireEvent.change(screen.getByLabelText('Image Sharpening'), { target: { value: '88' } });
    fireEvent.change(screen.getByLabelText('Gamma'), { target: { value: '1.25' } });

    act(() => {
      vi.advanceTimersByTime(500);
    });

    const sentSettings = bridge.getSentLog().filter((entry) => entry.channel === 'update-settings');
    expect(sentSettings).toHaveLength(2);
    expect(sentSettings[0]?.args).toEqual(['game', ['sharpenRate'], 88]);
    expect(sentSettings[1]?.args).toEqual(['game', ['gamma'], 1.25]);
    expect(bridge.getSettings().game.sharpenRate).toBe(88);
    expect(bridge.getSettings().game.gamma).toBe(1.25);

    // Enable VST Chroma Key, open picker (sees default #FF595E), close, select #29C770 green swatch, re-open picker -> synced!
    fireEvent.click(
      screen.getByRole('switch', { name: 'VST Environment Passthrough (Chroma Key)' }),
    );
    fireEvent.click(screen.getByRole('button', { name: 'Custom Picker' }));
    expect(screen.getByText('#FF595E')).toBeInTheDocument();
    fireEvent.click(screen.getByRole('button', { name: 'Cancel' }));

    // Pick green preset swatch (#29C770) externally and re-open picker
    fireEvent.click(screen.getByRole('button', { name: '#29C770' }));
    fireEvent.click(screen.getByRole('button', { name: 'Custom Picker' }));
    expect(screen.getByText('#29C770')).toBeInTheDocument();
  });

  it('handles Lab OpenXR runtime rollback failure modal and Developer Mode confirmation', async () => {
    bridge.apis.updateXrRuntime = vi.fn().mockResolvedValue(false);
    render(<App />);
    expect(await screen.findByTestId('device-card-pico-4-ultra-usb')).toBeInTheDocument();

    fireEvent.click(screen.getByRole('button', { name: 'Settings' }));
    fireEvent.click(await screen.findByRole('tab', { name: 'Lab' }));

    // Switching OpenXR runtime when host returns false shows failure modal and keeps steamxr
    fireEvent.change(screen.getByLabelText('OpenXR Runtime'), { target: { value: 'openxr' } });
    expect(await screen.findByText('Failed to Switch Runtime')).toBeInTheDocument();
    fireEvent.click(screen.getByRole('button', { name: 'Got It' }));
    expect(screen.getByLabelText('OpenXR Runtime')).toHaveValue('steamxr');

    // Turning on Developer Mode opens confirmation modal -> exposes Alpha & Depth switches
    fireEvent.click(screen.getByRole('switch', { name: 'PICOXR Developer Mode' }));
    expect(screen.getByText('Enable Developer Mode')).toBeInTheDocument();
    fireEvent.click(screen.getByRole('button', { name: 'Confirm' }));
    expect(screen.getByRole('switch', { name: 'Alpha Channel Extension' })).toBeChecked();
    expect(screen.getByRole('switch', { name: 'Depth Channel Extension' })).not.toBeChecked();
  });

  it('handles both frequency and upstream typo freqency feedback events, live CN/EN toggle, Linux Diagnostics, and Export Logs', async () => {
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

    // Open Support tab and export logs
    fireEvent.click(screen.getByRole('button', { name: 'Support' }));
    fireEvent.click(screen.getByRole('button', { name: 'Export Logs' }));
    await waitFor(() => {
      expect(screen.getByTestId('app-toast')).toHaveTextContent('Diagnostic logs exported locally');
    });

    // Quick CN/EN toggle switches live UI text to Simplified Chinese
    fireEvent.click(screen.getByRole('button', { name: 'Switch Language' }));
    await waitFor(() => {
      expect(screen.getByRole('button', { name: '设置' })).toBeInTheDocument();
    });
  });

  it('renders real proto3 MessageToJsonString stats, avoids fake initial battery, resets state on disconnect, and caps only virtual displays at 3', async () => {
    // Provide 3 physical displays initially so P1-6 canAddVirtual must STILL allow 3 virtual displays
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
    expect(await screen.findByTestId('service-banner')).toBeInTheDocument();

    // Direct hmd-connect with NO battery events yet -> MUST show unknown '—' (never fake 75%/25%)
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
    expect(screen.getByTestId('perf-latency-breakdown')).toHaveTextContent('4 / 6 / 5 ms');
    expect(screen.getByTestId('perf-total-latency')).toHaveTextContent('15 ms');
    expect(screen.getByTestId('display-slot-0')).toHaveTextContent('3840 × 2160');
    expect(screen.getByTestId('display-slot-1')).toHaveTextContent('2560 × 1440');

    // Even with 3 physical displays, Add Virtual Display MUST stay enabled!
    const addBtn = screen.getByRole('button', { name: 'Add Virtual Display (2560×1440)' });
    expect(addBtn).not.toBeDisabled();

    // Disconnect clears battery, stats, hmdEvent, and wirelessConfirm cleanly; reconnect starts fresh!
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
  });
});
