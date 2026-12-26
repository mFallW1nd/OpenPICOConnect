import { Switch } from '@douyinfe/semi-ui';
import type { ReactElement } from 'react';
import { useTranslation } from 'react-i18next';
import type {
  DesktopStreamingHmdEvent,
  DesktopStreamingStats,
  PlatformType,
  VirtualDisplayInfo,
} from '../../bridge/contract';
import { ControllerIcon, HeadsetIcon, UsbIcon, WifiIcon } from '../../components/Icons';
import {
  decodeDisplayIdBase64,
  formatBitrateKbps,
  normalizeDeviceName,
} from '../../domain/settings';

interface ConnectedViewProps {
  platform: PlatformType;
  connectType: number;
  deviceName: string;
  battery: {
    headset: number;
    leftController: number;
    rightController: number;
  };
  perfPanelEnabled: boolean;
  stats: DesktopStreamingStats | null;
  hmdEvent: DesktopStreamingHmdEvent | null;
  wiredNetworkFlag: boolean;
  localGpuModel: string;
  localCpuModel: string;
  virtualDisplays: readonly VirtualDisplayInfo[];
  privacyMode: boolean;
  onDisconnect: () => void;
  onTogglePerfPanel: (enabled: boolean) => void;
  onAddVirtualDisplay: () => void;
  onRemoveVirtualDisplay: (displayId: string) => void;
  onArrangeDisplays: () => void;
  onTogglePrivacyMode: (enabled: boolean) => void;
}

function BatteryGauge({
  percentage,
  label,
  icon,
  testId,
}: {
  percentage: number;
  label: string;
  icon: ReactElement;
  testId: string;
}): ReactElement {
  const clamped = Math.min(100, Math.max(0, Math.round(percentage)));
  const fillColor = clamped <= 20 ? '#FF5752' : '#08CB6D';
  return (
    <div className="battery-item" data-testid={testId}>
      {icon}
      <div className="battery-track">
        <div
          className="battery-fill"
          style={{ width: `${clamped}%`, backgroundColor: fillColor }}
        />
      </div>
      <div className="battery-pct">{clamped}%</div>
      <div className="battery-label">{label}</div>
    </div>
  );
}

export function ConnectedView(props: ConnectedViewProps): ReactElement {
  const { t } = useTranslation();
  const isUsb = props.connectType === 3;
  const displayName = normalizeDeviceName(props.deviceName || 'PICO 4 Ultra');
  const showDesktopPerf = props.stats?.content_type === 'kStreamingContentDesktop';
  const showGamePerfToggle = props.platform !== 'darwin';

  const totalBitrateLimitKbps = (props.stats?.video_stream_stats ?? []).reduce((sum, item) => {
    const val = Number(item.bitrate_kbps ?? 0);
    return sum + (Number.isFinite(val) ? val : 0);
  }, 0);

  const processorValue =
    props.platform === 'darwin'
      ? props.localCpuModel || 'N/A'
      : props.stats?.gpu_device_type || props.localGpuModel || 'N/A';

  // Match up to 3 display slots via base64-decoded description (WP-9 §4.4)
  const displaySlots = [0, 1, 2].map((slotIndex) => {
    const name = props.hmdEvent?.display_names?.[slotIndex];
    const id = props.hmdEvent?.display_id?.[slotIndex];
    const matchedStat =
      id !== undefined
        ? (props.stats?.video_stream_stats ?? []).find(
            (stat) => decodeDisplayIdBase64(stat.description) === String(id),
          )
        : undefined;
    return {
      slotIndex,
      name: name ?? t('connected.displayNone'),
      resolution:
        matchedStat && matchedStat.width && matchedStat.height
          ? `${matchedStat.width} × ${matchedStat.height}`
          : '—',
      fps: matchedStat && matchedStat.frame_rate ? `${matchedStat.frame_rate} fps` : '—',
    };
  });

  const canAddVirtual = props.virtualDisplays.length < 3;

  return (
    <div className="pane-scroll">
      {/* Header: Device Name + Transport Pill + Disconnect CTA */}
      <div className="connected-header">
        <div />
        <div className="connected-title-block">
          <h1 className="connected-device-name" data-testid="connected-device-name">
            {displayName}
          </h1>
          <span
            className={`pill-badge ${isUsb ? 'success' : 'blue'}`}
            data-testid="transport-badge"
          >
            {isUsb ? <UsbIcon size={13} /> : <WifiIcon size={13} />}
            {isUsb ? t('connected.usbBadge') : t('connected.wifiBadge')}
          </span>
        </div>
        <div style={{ display: 'flex', justifyContent: 'flex-end' }}>
          <button type="button" className="danger-pill-btn" onClick={props.onDisconnect}>
            {t('connected.disconnect')}
          </button>
        </div>
      </div>

      {/* HMD + Left / Right Controller Battery Showcase */}
      <div className="battery-showcase">
        <BatteryGauge
          percentage={props.battery.leftController}
          label={t('connected.leftController')}
          icon={<ControllerIcon size={40} side="left" />}
          testId="battery-left"
        />
        <BatteryGauge
          percentage={props.battery.headset}
          label={t('connected.headset')}
          icon={<HeadsetIcon size={72} />}
          testId="battery-hmd"
        />
        <BatteryGauge
          percentage={props.battery.rightController}
          label={t('connected.rightController')}
          icon={<ControllerIcon size={40} side="right" />}
          testId="battery-right"
        />
      </div>

      {/* In-HMD Game Performance Panel Toggle (Linux + Win32) */}
      {showGamePerfToggle ? (
        <div
          className="perf-panel-card"
          style={{
            display: 'flex',
            alignItems: 'center',
            justifyContent: 'space-between',
            gap: 14,
          }}
        >
          <div className="setting-info">
            <span className="setting-label">{t('connected.gamePerfPanel')}</span>
            <span className="setting-desc">{t('connected.gamePerfPanelDesc')}</span>
          </div>
          <Switch
            checked={props.perfPanelEnabled}
            aria-label={t('connected.gamePerfPanel')}
            onChange={(checked) => props.onTogglePerfPanel(checked)}
          />
        </div>
      ) : null}

      {/* Live Desktop Streaming Performance Panel (WP-9 §4.4 3-column metrics + 3 display slots) */}
      {showDesktopPerf ? (
        <div className="perf-panel-card" data-testid="desktop-perf-panel">
          <h2 className="perf-section-title">{t('connected.desktopPerfTitle')}</h2>
          <div className="perf-grid-3" style={{ marginBottom: 14 }}>
            <div className="perf-col">
              <div>
                <div className="perf-metric-label">{t('connected.currentBitrate')}</div>
                <div className="perf-metric-value">
                  {formatBitrateKbps(props.stats?.bitrate_kbps)}
                </div>
              </div>
              <div>
                <div className="perf-metric-label">{t('connected.bitrateLimit')}</div>
                <div className="perf-metric-value">
                  {totalBitrateLimitKbps > 0 ? formatBitrateKbps(totalBitrateLimitKbps) : 'N/A'}
                </div>
              </div>
              <div>
                <div className="perf-metric-label">{t('connected.wiredBandwidth')}</div>
                <div className="perf-metric-value">{props.hmdEvent?.usb_speed || 'N/A'}</div>
              </div>
            </div>

            <div className="perf-col">
              <div>
                <div className="perf-metric-label">{t('connected.wirelessChannel')}</div>
                <div className="perf-metric-value">
                  {props.hmdEvent?.wireless_frequency || 'N/A'}
                </div>
              </div>
              <div>
                <div className="perf-metric-label">{t('connected.wirelessBandwidth')}</div>
                <div className="perf-metric-value">{props.hmdEvent?.wireless_speed || 'N/A'}</div>
              </div>
              <div>
                <div className="perf-metric-label">{t('connected.networkStrength')}</div>
                <div className="perf-metric-value">{props.hmdEvent?.wireless_rssi || 'N/A'}</div>
              </div>
            </div>

            <div className="perf-col">
              <div>
                <div className="perf-metric-label">{t('connected.pcNetworkMode')}</div>
                <div className="perf-metric-value">
                  {props.wiredNetworkFlag
                    ? t('connected.wiredNetwork')
                    : t('connected.wirelessNetwork')}
                </div>
              </div>
              <div>
                <div className="perf-metric-label">
                  {props.platform === 'darwin' ? t('connected.cpuModel') : t('connected.gpuModel')}
                </div>
                <div className="perf-metric-value" title={processorValue}>
                  {processorValue}
                </div>
              </div>
              <div>
                <div className="perf-metric-label">{t('connected.abrStatus')}</div>
                <div className="perf-metric-value">
                  {props.stats?.abr_active ? t('connected.abrOn') : t('connected.abrOff')}
                </div>
              </div>
            </div>
          </div>

          {/* Extended Linux live latency / FPS / jitter strip */}
          <div
            style={{
              display: 'grid',
              gridTemplateColumns: 'repeat(3, 1fr)',
              gap: 10,
              padding: '10px 12px',
              borderRadius: 8,
              background: 'var(--subtle-surface)',
              marginBottom: 14,
            }}
          >
            <div>
              <div className="perf-metric-label">{t('connected.fpsLabel')}</div>
              <div className="perf-metric-value">
                {props.stats?.frame_rate !== undefined ? `${props.stats.frame_rate} fps` : '—'}
              </div>
            </div>
            <div>
              <div className="perf-metric-label">{t('connected.latencyBreakdown')}</div>
              <div className="perf-metric-value">
                {props.stats?.encode_latency_ms !== undefined
                  ? `${props.stats.encode_latency_ms} / ${props.stats.network_latency_ms ?? 0} / ${props.stats.decode_latency_ms ?? 0} ms`
                  : '—'}
              </div>
            </div>
            <div>
              <div className="perf-metric-label">{t('connected.jitterLoss')}</div>
              <div className="perf-metric-value">
                {props.stats?.jitter_ms !== undefined
                  ? `${props.stats.jitter_ms} ms · ${props.stats.packet_loss_pct ?? 0}%`
                  : '—'}
              </div>
            </div>
          </div>

          <h3 className="perf-section-title">{t('connected.displayParamsTitle')}</h3>
          <div className="perf-grid-3">
            {displaySlots.map((slot) => (
              <div
                key={slot.slotIndex}
                className="display-slot-card"
                data-testid={`display-slot-${slot.slotIndex}`}
              >
                <div className="perf-metric-label">
                  {t('connected.displaySlot', { index: slot.slotIndex + 1 })}
                </div>
                <div className="perf-metric-value">{slot.name}</div>
                <div className="perf-metric-label">
                  {t('connected.resolutionLabel')}: {slot.resolution}
                </div>
                <div className="perf-metric-label">
                  {t('connected.refreshRateLabel')}: {slot.fps}
                </div>
              </div>
            ))}
          </div>
        </div>
      ) : null}

      {/* Virtual Displays & Privacy Mode Management */}
      <div className="perf-panel-card">
        <div
          style={{
            display: 'flex',
            alignItems: 'center',
            justifyContent: 'space-between',
            gap: 10,
            flexWrap: 'wrap',
          }}
        >
          <h2 className="perf-section-title" style={{ margin: 0 }}>
            {t('connected.virtualDisplaysTitle')}
          </h2>
          <div style={{ display: 'flex', gap: 6 }}>
            <button
              type="button"
              className="secondary-pill-btn"
              style={{ height: 30, fontSize: 12, padding: '0 12px' }}
              onClick={props.onArrangeDisplays}
            >
              {t('connected.arrangeHorizontal')}
            </button>
            <button
              type="button"
              className="primary-pill-btn"
              style={{ height: 30, fontSize: 12, padding: '0 12px' }}
              disabled={!canAddVirtual}
              onClick={props.onAddVirtualDisplay}
            >
              {t('connected.addVirtualDisplay')}
            </button>
          </div>
        </div>

        <div className="virtual-display-list">
          {props.virtualDisplays.map((disp) => (
            <div key={disp.displayId} className="virtual-display-row">
              <div style={{ display: 'flex', alignItems: 'center', gap: 8 }}>
                <span className={`pill-badge ${disp.isVirtual ? 'blue' : 'success'}`}>
                  {disp.isVirtual ? t('connected.virtualTag') : t('connected.physicalTag')}
                </span>
                <strong>{disp.name}</strong>
                <span style={{ color: 'var(--text-secondary)' }}>
                  {disp.width}×{disp.height} @ {disp.frameRate}Hz (x:{disp.positionX})
                </span>
              </div>
              {disp.isVirtual ? (
                <button
                  type="button"
                  className="link-btn"
                  style={{ color: 'var(--status-danger)' }}
                  onClick={() => props.onRemoveVirtualDisplay(disp.displayId)}
                >
                  {t('connected.removeDisplay')}
                </button>
              ) : null}
            </div>
          ))}
        </div>

        <div
          style={{
            marginTop: 12,
            paddingTop: 12,
            borderTop: '1px solid var(--border-subtle)',
            display: 'flex',
            alignItems: 'center',
            justifyContent: 'space-between',
          }}
        >
          <div className="setting-info">
            <span className="setting-label">{t('connected.privacyMode')}</span>
            <span className="setting-desc">{t('connected.privacyModeDesc')}</span>
          </div>
          <Switch
            checked={props.privacyMode}
            aria-label={t('connected.privacyMode')}
            onChange={(checked) => props.onTogglePrivacyMode(checked)}
          />
        </div>
      </div>
    </div>
  );
}
