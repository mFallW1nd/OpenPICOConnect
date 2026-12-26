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
  extractDesktopTelemetrySummary,
  formatBitrateKbps,
  isDesktopStreamingContentType,
  matchVideoStreamStatForDisplay,
  normalizeDeviceName,
  parseProtoInt64,
} from '../../domain/settings';

export interface BatteryState {
  headset: number | null;
  leftController: number | null;
  rightController: number | null;
}

interface ConnectedViewProps {
  platform: PlatformType;
  connectType: number;
  deviceName: string;
  battery: BatteryState;
  autoBitrate: boolean;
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
  percentage: number | null;
  label: string;
  icon: ReactElement;
  testId: string;
}): ReactElement {
  const known = percentage !== null && Number.isFinite(percentage);
  const clamped = known ? Math.min(100, Math.max(0, Math.round(percentage))) : 0;
  const fillColor = !known ? 'transparent' : clamped <= 20 ? '#FF5752' : '#08CB6D';
  return (
    <div className="battery-item" data-testid={testId}>
      {icon}
      <div className="battery-track">
        <div
          className="battery-fill"
          style={{ width: `${clamped}%`, backgroundColor: fillColor }}
        />
      </div>
      <div className="battery-pct">{known ? `${clamped}%` : '—'}</div>
      <div className="battery-label">{label}</div>
    </div>
  );
}

export function ConnectedView(props: ConnectedViewProps): ReactElement {
  const { t } = useTranslation();
  const isUsb = props.connectType === 3;
  const displayName = normalizeDeviceName(props.deviceName || 'PICO 4 Ultra');
  const showDesktopPerf = isDesktopStreamingContentType(props.stats?.content_type);
  const showGamePerfToggle = props.platform !== 'darwin';
  const telemetry = extractDesktopTelemetrySummary(props.stats);

  const processorValue =
    props.platform === 'darwin'
      ? props.localCpuModel || 'N/A'
      : props.stats?.gpu_device_type || props.localGpuModel || 'N/A';

  const wirelessBandDisplay =
    props.hmdEvent?.wireless_frequency && props.hmdEvent.wireless_channel
      ? `${props.hmdEvent.wireless_frequency} (${props.hmdEvent.wireless_channel})`
      : props.hmdEvent?.wireless_frequency || props.hmdEvent?.wireless_channel || 'N/A';

  const wiredSpeedDisplay =
    props.hmdEvent?.usb_speed && props.hmdEvent.usb_type
      ? `${props.hmdEvent.usb_speed} (${props.hmdEvent.usb_type})`
      : props.hmdEvent?.usb_speed || props.hmdEvent?.usb_type || 'N/A';

  // Match up to 3 display slots via raw 64-bit ID or base64-decoded description (P0-5)
  const videoStreamStats = props.stats?.video_stream_stats ?? [];
  const displaySlots = [0, 1, 2].map((slotIndex) => {
    const hmdName = props.hmdEvent?.display_names?.[slotIndex];
    const hmdId = props.hmdEvent?.display_id?.[slotIndex];
    const matchedStat =
      hmdId !== undefined
        ? matchVideoStreamStatForDisplay(videoStreamStats, hmdId)
        : hmdName === undefined
          ? videoStreamStats[slotIndex]
          : undefined;
    const fallbackId = matchedStat ? decodeDisplayIdBase64(matchedStat.description) : '';
    const matchedDisplayInfo = fallbackId
      ? props.virtualDisplays.find((d) => d.displayId === fallbackId)
      : undefined;
    const resolvedName =
      hmdName ?? matchedDisplayInfo?.name ?? (fallbackId || t('connected.displayNone'));
    const widthVal = parseProtoInt64(matchedStat?.width);
    const heightVal = parseProtoInt64(matchedStat?.height);
    const fpsVal = parseProtoInt64(matchedStat?.frame_rate);
    return {
      slotIndex,
      name: resolvedName,
      resolution:
        widthVal !== null && widthVal > 0 && heightVal !== null && heightVal > 0
          ? `${widthVal} × ${heightVal}`
          : '—',
      fps: fpsVal !== null && fpsVal > 0 ? `${fpsVal} fps` : '—',
    };
  });

  // P1-6: Only count virtual displays against the max-3 virtual display limit
  const virtualDisplayCount = props.virtualDisplays.filter((d) => d.isVirtual).length;
  const canAddVirtual = virtualDisplayCount < 3;

  const hasLatencyBreakdown =
    telemetry.encodeTimeMs !== null ||
    telemetry.transportDelayMs !== null ||
    telemetry.decodeTimeMs !== null;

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

      {/* Live Desktop Streaming Performance Panel (exact proto3 UpdateDesktopStreamingStatisticsEvent) */}
      {showDesktopPerf ? (
        <div className="perf-panel-card" data-testid="desktop-perf-panel">
          <h2 className="perf-section-title">{t('connected.desktopPerfTitle')}</h2>
          <div className="perf-grid-3" style={{ marginBottom: 14 }}>
            <div className="perf-col">
              <div>
                <div className="perf-metric-label">{t('connected.currentBitrate')}</div>
                <div className="perf-metric-value" data-testid="perf-current-bitrate">
                  {formatBitrateKbps(telemetry.bitrateKbps ?? undefined)}
                </div>
              </div>
              <div>
                <div className="perf-metric-label">{t('connected.bitrateLimit')}</div>
                <div className="perf-metric-value" data-testid="perf-bitrate-limit">
                  {telemetry.bitrateLimitKbps !== null
                    ? formatBitrateKbps(telemetry.bitrateLimitKbps)
                    : 'N/A'}
                </div>
              </div>
              <div>
                <div className="perf-metric-label">{t('connected.wiredBandwidth')}</div>
                <div className="perf-metric-value">{wiredSpeedDisplay}</div>
              </div>
            </div>

            <div className="perf-col">
              <div>
                <div className="perf-metric-label">{t('connected.wirelessChannel')}</div>
                <div className="perf-metric-value">{wirelessBandDisplay}</div>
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
                  {props.autoBitrate ? t('connected.abrOn') : t('connected.abrOff')}
                </div>
              </div>
            </div>
          </div>

          {/* Proto3 live FPS + Encode / Transport / Decode + Total Latency strip */}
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
              <div className="perf-metric-value" data-testid="perf-fps">
                {telemetry.frameRate !== null && telemetry.frameRate > 0
                  ? `${telemetry.frameRate} fps`
                  : '—'}
              </div>
            </div>
            <div>
              <div className="perf-metric-label">{t('connected.latencyBreakdown')}</div>
              <div className="perf-metric-value" data-testid="perf-latency-breakdown">
                {hasLatencyBreakdown
                  ? `${telemetry.encodeTimeMs ?? 0} / ${telemetry.transportDelayMs ?? 0} / ${telemetry.decodeTimeMs ?? 0} ms`
                  : '—'}
              </div>
            </div>
            <div>
              <div className="perf-metric-label">{t('connected.totalLatency')}</div>
              <div className="perf-metric-value" data-testid="perf-total-latency">
                {telemetry.totalDelayMs !== null ? `${telemetry.totalDelayMs} ms` : '—'}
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
