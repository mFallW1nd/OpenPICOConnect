import { memo, useEffect, useState, type FormEvent, type ReactElement } from 'react';
import { useTranslation } from 'react-i18next';
import type { DiscoveredDevice, ServiceStatePayload } from '../../bridge/contract';
import {
  DisplayPortIcon,
  HeadsetOutlineIcon,
  PcMonitorOutlineIcon,
  UsbIcon,
  WifiIcon,
} from '../../components/Icons';
import { PicoModal } from '../../components/ui';

export type ConnectionPhase =
  'disconnected' | 'discovering' | 'confirming' | 'connecting' | 'connected';

interface ConnectViewProps {
  connectionPhase: ConnectionPhase;
  connectingDeviceId?: string | null;
  serviceState: ServiceStatePayload;
  networkInterface: string;
  ipAddresses: readonly string[];
  dpConnected: boolean;
  discoveredDevices: readonly DiscoveredDevice[];
  onConnectDevice: (deviceId: string) => void;
  onConnectManualIp: (ip: string) => void;
  onRecheckService: () => void;
  onReinstallService: () => void;
  onOpenTroubleshoot: () => void;
}

/**
 * Serene PICO Connect Waiting Screen (718 × 600, ZERO scrollbar in idle state per §4.2):
 * - Service healthy -> hidden completely (alert strip appears ONLY when serviceStatus !== 0).
 * - Monochrome PC ··· 3 tiny 4px dots ··· HMD hero.
 * - Discovered devices shown progressively ONLY when discoveredDevices.length > 0.
 * - Bottom 3 exact 200 × 150 borderless guide cards (Wi-Fi w/ IP & Manual IP modal, DP, USB).
 */
export const ConnectView = memo(function ConnectView(props: ConnectViewProps): ReactElement {
  const { t } = useTranslation();
  const [activeDot, setActiveDot] = useState(0);
  const [wifiModalMode, setWifiModalMode] = useState<'closed' | 'ips' | 'manual'>('closed');
  const [manualIp, setManualIp] = useState('');

  const dotIntervalMs = props.connectionPhase === 'connecting' ? 420 : 1000;

  useEffect(() => {
    const timer = window.setInterval(() => {
      setActiveDot((prev) => (prev + 1) % 3);
    }, dotIntervalMs);
    return () => {
      window.clearInterval(timer);
    };
  }, [dotIntervalMs]);

  const effectiveServiceCode =
    props.serviceState.serviceStatus === 1
      ? 1
      : props.serviceState.serviceUpdateRequired
        ? 2
        : props.serviceState.serviceStatus;
  const serviceHealthy = effectiveServiceCode === 0;

  const serviceErrorText =
    effectiveServiceCode === 1
      ? t('service.notInstalled')
      : effectiveServiceCode === 2
        ? t('service.updateRequired')
        : t('service.notRunning');

  const activeDevice = props.discoveredDevices.find((d) => d.id === props.connectingDeviceId);
  const heroSubtitle =
    props.connectionPhase === 'connecting'
      ? activeDevice
        ? t('connect.connectingTo', { device: activeDevice.name })
        : t('connect.connectingDefault')
      : t('connect.waitingSubtitle');

  const handleManualSubmit = (e: FormEvent): void => {
    e.preventDefault();
    const cleaned = manualIp.trim();
    if (!cleaned) {
      return;
    }
    props.onConnectManualIp(cleaned);
    setManualIp('');
    setWifiModalMode('closed');
  };

  return (
    <div className="connect-canvas">
      {/* Service Error Strip — HIDDEN when serviceStatus === 0 (never noisy green banner!) */}
      {!serviceHealthy ? (
        <div className="connect-alert-strip" data-testid="service-error-banner">
          <div className="connect-alert-left">
            <span className="status-dot warn" />
            <span>{serviceErrorText}</span>
          </div>
          <div style={{ display: 'flex', gap: 8 }}>
            <button type="button" className="btn-secondary sm" onClick={props.onRecheckService}>
              {t('service.recheck')}
            </button>
            {effectiveServiceCode === 1 || effectiveServiceCode === 2 ? (
              <button type="button" className="btn-primary sm" onClick={props.onReinstallService}>
                {t('service.install')}
              </button>
            ) : (
              <button type="button" className="btn-primary sm" onClick={props.onOpenTroubleshoot}>
                {t('service.troubleshoot')}
              </button>
            )}
          </div>
        </div>
      ) : null}

      {/* Upper Serene Monochrome Hero */}
      <div className="connect-hero">
        <div className="connect-hero-graphic">
          <span className="connect-hero-art">
            <PcMonitorOutlineIcon size={72} />
          </span>
          <div className="connect-dots" aria-hidden="true">
            {[0, 1, 2].map((idx) => (
              <span key={idx} className={`connect-dot${activeDot === idx ? ' active' : ''}`} />
            ))}
          </div>
          <span className="connect-hero-art">
            <HeadsetOutlineIcon size={72} />
          </span>
        </div>

        <h1 className="connect-hero-title">{t('connect.waitingTitle')}</h1>
        <p className="connect-hero-sub" data-testid="connect-hero-subtitle">
          {heroSubtitle}
        </p>

        {/* Progressive Disclosure: Device rows render ONLY when discoveredDevices.length > 0 */}
        {props.discoveredDevices.length > 0 ? (
          <div className="connect-devices-strip thin-scroll" data-testid="discovered-devices-strip">
            {props.discoveredDevices.map((device) => (
              <div
                key={device.id}
                className="connect-device-row"
                data-testid={`device-card-${device.id}`}
              >
                <div className="connect-device-left">
                  <span className="connect-device-icon">
                    {device.transport === 'usb' ? <UsbIcon size={16} /> : <WifiIcon size={16} />}
                  </span>
                  <div style={{ minWidth: 0 }}>
                    <div className="connect-device-name">{device.name}</div>
                    <div className="connect-device-meta">
                      {device.address} · V{device.appVersion}
                    </div>
                  </div>
                </div>
                <button
                  type="button"
                  className="btn-primary sm"
                  disabled={props.connectingDeviceId === device.id}
                  onClick={() => props.onConnectDevice(device.id)}
                >
                  {props.connectingDeviceId === device.id
                    ? t('connect.connectingDefault')
                    : t('connect.connectNow')}
                </button>
              </div>
            ))}
          </div>
        ) : null}
      </div>

      {/* Bottom 3 Exact 200 × 150 Borderless Guide Cards */}
      <div className="connect-guides-section">
        <div className="connect-guides-label">{t('connect.methodsTitle')}</div>
        <div className="guide-cards-grid">
          <div className="guide-card">
            <div className="guide-card-top">
              <div className="guide-card-title">
                <WifiIcon size={16} />
                <span>{t('connect.guideWifiTitle')}</span>
              </div>
              <div className="guide-card-desc">{t('connect.guideWifiDesc')}</div>
            </div>
            <div className="guide-card-footer">
              <button
                type="button"
                className="btn-text-link"
                onClick={() => setWifiModalMode('ips')}
              >
                {t('connect.viewIp')}
              </button>
              <span className="guide-card-dot-sep">·</span>
              <button
                type="button"
                className="btn-text-link"
                onClick={() => setWifiModalMode('manual')}
              >
                {t('connect.manualConnect')}
              </button>
            </div>
          </div>

          <div className="guide-card">
            <div className="guide-card-top">
              <div className="guide-card-title">
                <DisplayPortIcon size={16} />
                <span>{t('connect.guideDpTitle')}</span>
              </div>
              <div className="guide-card-desc">{t('connect.guideDpDesc')}</div>
            </div>
            <div className="guide-card-footer">
              <span>
                {props.dpConnected ? t('connect.dpConnected') : t('connect.dpDisconnected')}
              </span>
            </div>
          </div>

          <div className="guide-card">
            <div className="guide-card-top">
              <div className="guide-card-title">
                <UsbIcon size={16} />
                <span>{t('connect.guideUsbTitle')}</span>
              </div>
              <div className="guide-card-desc">{t('connect.guideUsbDesc')}</div>
            </div>
            <div className="guide-card-footer" />
          </div>
        </div>
      </div>

      {/* Combined Wi-Fi IP Addresses & Manual Connect Modal */}
      <PicoModal
        visible={wifiModalMode !== 'closed'}
        align="left"
        title={t('connect.wifiModalTitle')}
        titleId="wifi-modal-title"
        onClose={() => setWifiModalMode('closed')}
        footer={
          wifiModalMode === 'manual' ? (
            <>
              <button
                type="button"
                className="btn-secondary"
                onClick={() => setWifiModalMode('closed')}
              >
                {t('modals.cancel')}
              </button>
              <button
                type="submit"
                form="manual-ip-form"
                className="btn-primary"
                disabled={!manualIp.trim()}
              >
                {t('connect.manualIpAction')}
              </button>
            </>
          ) : (
            <button
              type="button"
              className="btn-primary"
              onClick={() => setWifiModalMode('closed')}
            >
              {t('modals.gotIt')}
            </button>
          )
        }
      >
        <div style={{ marginBottom: 16 }}>
          <div style={{ fontSize: 12.5, color: 'var(--ink-secondary)', marginBottom: 8 }}>
            {t('connect.ipListLabel')}
            {props.networkInterface ? ` (${props.networkInterface})` : ''}
          </div>
          {props.ipAddresses.length > 0 ? (
            <div className="ip-list-stack">
              {props.ipAddresses.map((ip) => (
                <div key={ip} className="ip-list-item">
                  {ip}
                </div>
              ))}
            </div>
          ) : (
            <div className="ip-list-item ip-list-empty" data-testid="wifi-no-lan-ip">
              {t('connect.noLanIp')}
            </div>
          )}
        </div>

        <form id="manual-ip-form" onSubmit={handleManualSubmit}>
          <label
            htmlFor="manual-ip-input"
            style={{
              display: 'block',
              fontSize: 12.5,
              color: 'var(--ink-secondary)',
              marginBottom: 8,
            }}
          >
            {t('connect.manualIpLabel')}
          </label>
          <input
            id="manual-ip-input"
            type="text"
            className="pico-input"
            placeholder={t('connect.manualIpPlaceholder')}
            value={manualIp}
            onFocus={() => setWifiModalMode('manual')}
            onChange={(e) => {
              setManualIp(e.target.value);
              if (wifiModalMode !== 'manual') {
                setWifiModalMode('manual');
              }
            }}
          />
        </form>
      </PicoModal>
    </div>
  );
});
