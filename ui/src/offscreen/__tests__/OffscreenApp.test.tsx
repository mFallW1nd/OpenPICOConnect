import '../../i18n';
import { act, fireEvent, render, screen } from '@testing-library/react';
import { afterEach, beforeEach, describe, expect, it, vi } from 'vitest';
import { installCustomMockBridge, resetBridgeForTests } from '../../bridge/apis';
import { createMockBridge, type MockBridgeController } from '../../bridge/mockApis';
import { applyAppLanguage } from '../../i18n';
import { OffscreenApp } from '../OffscreenApp';

describe('Offscreen VR Overlay (880x600 Dark VR Theme)', () => {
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

  it('supports 6-DoF presets, reset button gating, and update-controller-pose diff sync', async () => {
    render(<OffscreenApp />);
    await act(async () => {
      await Promise.resolve();
    });

    const resetBtn = screen.getByTestId('overlay-reset-pose-btn');
    expect(resetBtn).toBeDisabled();
    expect(document.querySelectorAll('input[type="range"]')).toHaveLength(0);

    // Apply Beat Saber / Rhythm preset (nr) -> marks chip active
    const nrPreset = screen.getByTestId('pose-preset-nr');
    fireEvent.click(nrPreset);
    expect(nrPreset).toHaveAttribute('aria-pressed', 'true');
    expect(screen.getByTestId('pose-val-x')).toHaveTextContent('3.9 cm');
    expect(screen.getByTestId('pose-val-z')).toHaveTextContent('-6.8 cm');
    expect(screen.getByTestId('pose-val-pitch')).toHaveTextContent('13 °');
    expect(resetBtn).not.toBeDisabled();

    // Re-ordered C++ nlohmann::json alphabetical keys with equal values MUST NOT re-send (zero fsync loop!)
    const beforeEchoCount = bridge
      .getSentLog()
      .filter((entry) => entry.channel === 'update-device-pose').length;
    act(() => {
      bridge.emit('update-controller-pose', {
        pitch: 13,
        roll: 0,
        x: 3.9,
        y: 0,
        yaw: 0,
        z: -6.8,
      });
    });
    expect(
      bridge.getSentLog().filter((entry) => entry.channel === 'update-device-pose').length,
    ).toBe(beforeEchoCount);

    // Sync protocol: main sends genuinely stale pose -> renderer pushes back current localPose
    act(() => {
      bridge.emit('update-controller-pose', { x: 0, y: 0, z: 0, pitch: 0, yaw: 0, roll: 0 });
    });
    expect(
      bridge.getSentLog().filter((entry) => entry.channel === 'update-device-pose').length,
    ).toBe(beforeEchoCount + 1);

    // Reset returns pose to zero and disables Reset CTA
    fireEvent.click(resetBtn);
    expect(screen.getByTestId('pose-val-x')).toHaveTextContent('0.0 cm');
    expect(resetBtn).toBeDisabled();
  });

  it('renders 14-bone / 8-toggle Swift skeleton panel with per-card non-clobbering 500ms debounce and swift tab gating', async () => {
    render(<OffscreenApp />);
    await act(async () => {
      await Promise.resolve();
    });

    vi.useFakeTimers();

    const swiftTab = screen.getByRole('button', { name: 'Motion Trackers' });
    fireEvent.click(swiftTab);

    expect(screen.getByTestId('bone-card-chest')).toBeInTheDocument();
    expect(screen.getByTestId('bone-card-hip')).toBeInTheDocument();
    expect(screen.getByTestId('bones-active-count')).toHaveTextContent('8 / 14');

    // Toggle TWO different bone cards within 500ms -> BOTH updateBoneSettings calls must fire!
    fireEvent.click(screen.getByRole('switch', { name: 'Hips' }));
    fireEvent.click(screen.getByRole('switch', { name: 'Shoulders' }));
    expect(screen.getByTestId('bones-active-count')).toHaveTextContent('12 / 14');

    act(() => {
      vi.advanceTimersByTime(500);
    });
    const boneUpdates = bridge
      .getSentLog()
      .filter((entry) => entry.channel === 'update-bone-settings');
    expect(boneUpdates).toHaveLength(2);
    expect(boneUpdates[0]?.args).toEqual([['LeftHip', 'RightHip'], true]);
    expect(boneUpdates[1]?.args).toEqual([['LeftShoulder', 'RightShoulder'], true]);

    // Disabling swift tab falls back to controller tab
    act(() => {
      bridge.emit('set-swift-tab-state', false);
    });
    expect(swiftTab).toBeDisabled();
    expect(screen.getByTestId('overlay-reset-pose-btn')).toBeInTheDocument();
  });
});
