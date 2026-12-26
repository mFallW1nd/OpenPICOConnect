import { memo, useMemo, useState, type ReactElement } from 'react';
import { useTranslation } from 'react-i18next';
import type {
  DesktopStreamingHmdEvent,
  DesktopStreamingStats,
  PlatformType,
  VirtualDisplayInfo,
} from '../../bridge/contract';
import {
  ChevronDownIcon,
  ControllerIndustrialRender,
  HeadsetIndustrialRender,
  UsbIcon,
  WifiIcon,
} from '../../components/Icons';
import { PicoSwitch } from '../../components/ui';
import {
  decodeDisplayIdBase64,
  extractDesktopTelemetrySummary,
  formatBitrateKbps,
  isDesktopStreamingContentType,
  matchVideoStreamStatForDisplay,
  normalizeDeviceName,
  parseProtoInt64,
  type BatteryState,
} from '../../domain/settings';

export type { BatteryState };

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
  onDisconnect: () => void;
  onTogglePerfPanel: (enabled: boolean) => void;
  onAddVirtualDisplay: () => void;
  onRemoveVirtualDisplay: (displayId: string) => void;
  onArrangeDisplays: () => void;
}

function BatteryGauge({
  percentage,
  label,
  figure,
  testId,
}: {
  percentage: number | null;
  label: string;
  figure: ReactElement;
  testId: string;
}): ReactElement {
  const known = percentage !== null && Number.isFinite(percentage);
  const clamped = known ? Math.min(100, Math.max(0, Math.round(percentage))) : 0;
  const fillColor = !known ? 'transparent' : clamped <= 20 ? '#FF5752' : '#08CB6D';
  return (
    <div className="battery-item" data-testid={testId}>
      <div className="hardware-figure">{figure}</div>
      <div
        className="battery-track"
        role="progressbar"
        aria-label={label}
        aria-valuemin={0}
        aria-valuemax={100}
        aria-valuenow={known ? clamped : undefined}
      >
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

/**
 * Connected Dashboard (718 × 600, ORIGINAL_UI_DESIGN_SPEC §4.3):
 * - Calm 24px device title + muted inline transport label + borderless ghost #FF4D4D Disconnect pill
 * - Floating unboxed industrial hardware showcase + battery gauges
 * - Unified frosted Performance Panel with 3-col horizontal label...value rows + 1px col hairlines
 * - Compact 54px collapsible Virtual Displays row below
 */
export const ConnectedView = memo(function ConnectedView(props: ConnectedViewProps): ReactElement {
  const { t } = useTranslation();
  const [displaysExpanded, setDisplaysExpanded] = useState(false);

  const isUsb = props.connectType === 3;
  const displayName = normalizeDeviceName(props.deviceName || 'PICO 4 Ultra');
  const showDesktopPerf = isDesktopStreamingContentType(props.stats?.content_type);
  const showGamePerfToggle = props.platform !== 'darwin';
  const telemetry = useMemo(() => extractDesktopTelemetrySummary(props.stats), [props.stats]);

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

  const displaySlots = useMemo(() => {
    const videoStreamStats = props.stats?.video_stream_stats ?? [];
    return [0, 1, 2].map((slotIndex) => {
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
  }, [props.stats?.video_stream_stats, props.hmdEvent, props.virtualDisplays, t]);

  const virtualDisplayCount = props.virtualDisplays.filter((d) => d.isVirtual).length;
  const canAddVirtual = virtualDisplayCount < 3;
  const showDisplayList = displaysExpanded;

  const hasLatencyBreakdown =
    telemetry.encodeTimeMs !== null ||
    telemetry.transportDelayMs !== null ||
    telemetry.decodeTimeMs !== null;

  return (
    <div className="connected-canvas thin-scroll">
      {/* Header: 3-column centered title + muted inline transport + ghost Disconnect pill */}
      <div className="connected-header">
        <div />
        <div className="connected-title-block">
          <h1 className="connected-device-name" data-testid="connected-device-name">
            {displayName}
          </h1>
          <div className="connected-transport-inline" data-testid="transport-badge">
            {isUsb ? <UsbIcon size={14} /> : <WifiIcon size={14} />}
            <span>{isUsb ? t('connected.usbBadge') : t('connected.wifiBadge')}</span>
          </div>
        </div>
        <div style={{ display: 'flex', justifyContent: 'flex-end' }}>
          <button type="button" className="btn-ghost-danger" onClick={props.onDisconnect}>
            {t('connected.disconnect')}
          </button>
        </div>
      </div>

      {/* Floating Unboxed Industrial Hardware & Battery Showcase */}
      <div className="battery-showcase">
        <BatteryGauge
          percentage={props.battery.leftController}
          label={t('connected.leftController')}
          figure={<ControllerIndustrialRender side="left" height={60} />}
          testId="battery-left"
        />
        <BatteryGauge
          percentage={props.battery.headset}
          label={t('connected.headset')}
          figure={<HeadsetIndustrialRender height={72} />}
          testId="battery-hmd"
        />
        <BatteryGauge
          percentage={props.battery.rightController}
          label={t('connected.rightController')}
          figure={<ControllerIndustrialRender side="right" height={60} />}
          testId="battery-right"
        />
      </div>

      {/* Unified Frosted Performance Panel (Game Overlay Switch + 3-Col Horizontal Table) */}
      {showGamePerfToggle || showDesktopPerf ? (
        <div className="perf-panel-card">
          {showGamePerfToggle ? (
            <div className="perf-panel-toggle-row">
              <div style={{ display: 'flex', alignItems: 'baseline', gap: 10, minWidth: 0 }}>
                <span className="setting-label" style={{ fontSize: 15 }}>
                  {t('connected.gamePerfPanel')}
                </span>
                <span className="setting-desc" style={{ fontSize: 12.5 }}>
                  {t('connected.gamePerfPanelDesc')}
                </span>
              </div>
              <PicoSwitch
                checked={props.perfPanelEnabled}
                aria-label={t('connected.gamePerfPanel')}
                onChange={props.onTogglePerfPanel}
              />
            </div>
          ) : null}

          {showGamePerfToggle && showDesktopPerf ? <div className="perf-panel-divider" /> : null}

          {showDesktopPerf ? (
            <div className="perf-panel-body" data-testid="desktop-perf-panel">
              <h2 className="perf-section-title">{t('connected.desktopPerfTitle')}</h2>
              <div className="perf-table-3col">
                <div className="perf-table-col">
                  <div className="perf-kv-row">
                    <span className="perf-kv-label">{t('connected.currentBitrate')}</span>
                    <span className="perf-kv-value" data-testid="perf-current-bitrate">
                      {formatBitrateKbps(telemetry.bitrateKbps ?? undefined)}
                    </span>
                  </div>
                  <div className="perf-kv-row">
                    <span className="perf-kv-label">{t('connected.bitrateLimit')}</span>
                    <span className="perf-kv-value" data-testid="perf-bitrate-limit">
                      {telemetry.bitrateLimitKbps !== null
                        ? formatBitrateKbps(telemetry.bitrateLimitKbps)
                        : 'N/A'}
                    </span>
                  </div>
                  <div className="perf-kv-row">
                    <span className="perf-kv-label">{t('connected.fpsLabel')}</span>
                    <span className="perf-kv-value" data-testid="perf-fps">
                      {telemetry.frameRate !== null && telemetry.frameRate > 0
                        ? `${telemetry.frameRate} fps`
                        : '—'}
                    </span>
                  </div>
                </div>

                <div className="perf-table-col">
                  <div className="perf-kv-row">
                    <span className="perf-kv-label">
                      {isUsb ? t('connected.wiredBandwidth') : t('connected.wirelessChannel')}
                    </span>
                    <span className="perf-kv-value">
                      {isUsb ? wiredSpeedDisplay : wirelessBandDisplay}
                    </span>
                  </div>
                  <div className="perf-kv-row">
                    <span className="perf-kv-label">
                      {isUsb ? t('connected.abrStatus') : t('connected.wirelessBandwidth')}
                    </span>
                    <span className="perf-kv-value" data-testid="perf-secondary-link">
                      {isUsb
                        ? props.autoBitrate
                          ? t('connected.abrOn')
                          : t('connected.abrOff')
                        : props.hmdEvent?.wireless_speed || 'N/A'}
                    </span>
                  </div>
                  <div className="perf-kv-row">
                    <span className="perf-kv-label">{t('connected.latencyBreakdown')}</span>
                    <span className="perf-kv-value" data-testid="perf-latency-breakdown">
                      {hasLatencyBreakdown
                        ? `${telemetry.encodeTimeMs ?? 0}/${telemetry.transportDelayMs ?? 0}/${telemetry.decodeTimeMs ?? 0} ms`
                        : '—'}
                    </span>
                  </div>
                </div>

                <div className="perf-table-col">
                  <div className="perf-kv-row">
                    <span className="perf-kv-label">{t('connected.pcNetworkMode')}</span>
                    <span className="perf-kv-value">
                      {props.wiredNetworkFlag
                        ? t('connected.wiredNetwork')
                        : t('connected.wirelessNetwork')}
                    </span>
                  </div>
                  <div className="perf-kv-row">
                    <span className="perf-kv-label">
                      {props.platform === 'darwin'
                        ? t('connected.cpuModel')
                        : t('connected.gpuModel')}
                    </span>
                    <span className="perf-kv-value" title={processorValue}>
                      {processorValue}
                    </span>
                  </div>
                  <div className="perf-kv-row">
                    <span className="perf-kv-label">{t('connected.totalLatency')}</span>
                    <span className="perf-kv-value" data-testid="perf-total-latency">
                      {telemetry.totalDelayMs !== null ? `${telemetry.totalDelayMs} ms` : '—'}
                    </span>
                  </div>
                </div>
              </div>

              <div className="perf-panel-divider" style={{ margin: '8px 0' }} />

              <h3 className="perf-section-title">{t('connected.displayParamsTitle')}</h3>
              <div className="perf-displays-grid">
                {displaySlots.map((slot) => (
                  <div
                    key={slot.slotIndex}
                    className="perf-display-col"
                    data-testid={`display-slot-${slot.slotIndex}`}
                  >
                    <div className="perf-kv-row" style={{ height: 22 }}>
                      <span className="perf-kv-label">
                        {t('connected.displaySlot', { index: slot.slotIndex + 1 })}
                      </span>
                      <span className="perf-kv-value" title={slot.name}>
                        {slot.name}
                      </span>
                    </div>
                    <div className="perf-kv-row" style={{ height: 21 }}>
                      <span className="perf-kv-label">{t('connected.resolutionLabel')}</span>
                      <span className="perf-kv-value">{slot.resolution}</span>
                    </div>
                    <div className="perf-kv-row" style={{ height: 21 }}>
                      <span className="perf-kv-label">{t('connected.refreshRateLabel')}</span>
                      <span className="perf-kv-value">{slot.fps}</span>
                    </div>
                  </div>
                ))}
              </div>
            </div>
          ) : null}
        </div>
      ) : null}

      {/* Compact 54px Collapsible Virtual Displays Row */}
      <div className="vdisplay-card">
        <div className="vdisplay-header">
          <button
            type="button"
            className="vdisplay-summary-btn"
            aria-expanded={showDisplayList}
            aria-controls="vdisplay-list-panel"
            onClick={() => setDisplaysExpanded((prev) => !prev)}
          >
            <span>
              {t('connected.virtualDisplaysTitle')} ({props.virtualDisplays.length})
            </span>
            <ChevronDownIcon
              size={14}
              className={`pico-dropdown-chevron${showDisplayList ? ' rotated' : ''}`}
            />
          </button>

          <div className="vdisplay-actions">
            <button type="button" className="btn-secondary sm" onClick={props.onArrangeDisplays}>
              {t('connected.arrangeHorizontal')}
            </button>
            <button
              type="button"
              className="btn-secondary sm"
              disabled={!canAddVirtual}
              onClick={() => {
                setDisplaysExpanded(true);
                props.onAddVirtualDisplay();
              }}
            >
              {t('connected.addVirtualDisplay')}
            </button>
          </div>
        </div>

        {showDisplayList && props.virtualDisplays.length > 0 ? (
          <div id="vdisplay-list-panel" className="vdisplay-list">
            {props.virtualDisplays.map((disp) => (
              <div key={disp.displayId} className="vdisplay-row">
                <div style={{ display: 'flex', alignItems: 'center', gap: 10, minWidth: 0 }}>
                  <span style={{ fontWeight: 600, color: 'var(--ink-primary)' }}>{disp.name}</span>
                  <span style={{ fontSize: 12, color: 'var(--ink-muted)' }}>
                    {disp.isVirtual ? t('connected.virtualTag') : t('connected.physicalTag')} ·{' '}
                    {disp.width}×{disp.height} · {disp.frameRate} Hz
                  </span>
                </div>
                {disp.isVirtual ? (
                  <button
                    type="button"
                    className="btn-text-link"
                    style={{ color: 'var(--status-danger)' }}
                    onClick={() => props.onRemoveVirtualDisplay(disp.displayId)}
                  >
                    {t('connected.removeDisplay')}
                  </button>
                ) : null}
              </div>
            ))}
          </div>
        ) : null}
      </div>
    </div>
  );
});
