import { Switch } from '@douyinfe/semi-ui';
import { useEffect, useState, type FormEvent, type ReactElement } from 'react';
import { useTranslation } from 'react-i18next';
import type { DiscoveredDevice, DiscoveryMode, ServiceStatePayload } from '../../bridge/contract';
import {
  DisplayPortIcon,
  HeadsetIcon,
  PcMonitorIcon,
  UsbIcon,
  WifiIcon,
} from '../../components/Icons';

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
  autoConnect: boolean;
  discoveryMode: DiscoveryMode;
  onConnectDevice: (deviceId: string) => void;
  onConnectManualIp: (ip: string) => void;
  onToggleAutoConnect: (enabled: boolean) => void;
  onChangeDiscoveryMode: (mode: DiscoveryMode) => void;
  onRestartService: () => void;
  onRecheckService: () => void;
  onReinstallService: () => void;
  onOpenTroubleshoot: () => void;
}

export function ConnectView(props: ConnectViewProps): ReactElement {
  const { t } = useTranslation();
  const [activeDot, setActiveDot] = useState(0);
  const [manualIp, setManualIp] = useState('');
  const [ipModalOpen, setIpModalOpen] = useState(false);

  useEffect(() => {
    const timer = window.setInterval(() => {
      setActiveDot((prev) => (prev + 1) % 3);
    }, 1000);
    return () => {
      window.clearInterval(timer);
    };
  }, []);

  const effectiveServiceCode =
    props.serviceState.serviceStatus === 1
      ? 1
      : props.serviceState.serviceUpdateRequired
        ? 2
        : props.serviceState.serviceStatus;
  const serviceHealthy = effectiveServiceCode === 0;

  const serviceStatusText =
    effectiveServiceCode === 0
      ? t('service.online')
      : effectiveServiceCode === 1
        ? t('service.notInstalled')
        : effectiveServiceCode === 2
          ? t('service.updateRequired')
          : t('service.notRunning');

  const phaseLabel =
    props.connectionPhase === 'confirming'
      ? t('connect.stateConfirming')
      : props.connectionPhase === 'connecting'
        ? t('connect.stateConnecting')
        : props.connectionPhase === 'connected'
          ? t('connect.stateConnected')
          : props.connectionPhase === 'discovering'
            ? t('connect.stateDiscovering')
            : t('connect.stateDisconnected');

  const handleManualSubmit = (e: FormEvent): void => {
    e.preventDefault();
    const cleaned = manualIp.trim();
    if (!cleaned) {
      return;
    }
    props.onConnectManualIp(cleaned);
    setManualIp('');
  };

  return (
    <div className="pane-scroll">
      {/* openpico-server Service Health Banner */}
      <div
        className={`service-banner ${serviceHealthy ? 'online' : 'offline'}`}
        data-testid="service-banner"
      >
        <div className="service-banner-left">
          <span className={`status-dot${serviceHealthy ? '' : ' warn'}`} />
          <span>{serviceStatusText}</span>
        </div>
        <div style={{ display: 'flex', gap: 6 }}>
          {serviceHealthy ? (
            <button
              type="button"
              className="secondary-pill-btn"
              style={{ height: 28, fontSize: 12, padding: '0 12px' }}
              onClick={props.onRestartService}
            >
              {t('service.restart')}
            </button>
          ) : (
            <>
              <button
                type="button"
                className="secondary-pill-btn"
                style={{ height: 28, fontSize: 12, padding: '0 12px' }}
                onClick={props.onRecheckService}
              >
                {t('service.recheck')}
              </button>
              {effectiveServiceCode === 1 || effectiveServiceCode === 2 ? (
                <button
                  type="button"
                  className="primary-pill-btn"
                  style={{ height: 28, fontSize: 12, padding: '0 12px' }}
                  onClick={props.onReinstallService}
                >
                  {t('service.install')}
                </button>
              ) : (
                <button
                  type="button"
                  className="primary-pill-btn"
                  style={{ height: 28, fontSize: 12, padding: '0 12px' }}
                  onClick={props.onOpenTroubleshoot}
                >
                  {t('service.troubleshoot')}
                </button>
              )}
            </>
          )}
        </div>
      </div>

      {/* Animated PC <-> HMD Hero */}
      <div className="connect-hero">
        <div className="connect-hero-graphic">
          <PcMonitorIcon size={58} />
          <div className="connect-dots" aria-hidden="true">
            {[0, 1, 2].map((idx) => (
              <span key={idx} className={`connect-dot${activeDot === idx ? ' active' : ''}`} />
            ))}
          </div>
          <HeadsetIcon size={64} />
        </div>
        <h1 className="connect-hero-title">{t('connect.waitingTitle')}</h1>
        <p className="connect-hero-sub">{t('connect.waitingSubtitle')}</p>
      </div>

      {/* State Machine Status + Discovery Mode & Auto-Connect */}
      <div className="connect-state-strip">
        <div style={{ display: 'flex', alignItems: 'center', gap: 8 }}>
          <span className="pill-badge blue" data-testid="connection-phase-badge">
            {phaseLabel}
          </span>
        </div>

        <div style={{ display: 'flex', alignItems: 'center', gap: 12 }}>
          <label style={{ display: 'inline-flex', alignItems: 'center', gap: 6, fontSize: 12 }}>
            <span style={{ color: 'var(--text-secondary)' }}>{t('connect.discoveryMode')}</span>
            <select
              aria-label={t('connect.discoveryMode')}
              className="native-select"
              style={{ height: 28, minWidth: 132, fontSize: 12 }}
              value={props.discoveryMode}
              onChange={(e) => props.onChangeDiscoveryMode(e.target.value as DiscoveryMode)}
            >
              <option value="public">{t('connect.discoveryPublic')}</option>
              <option value="private">{t('connect.discoveryPrivate')}</option>
            </select>
          </label>
          <label style={{ display: 'inline-flex', alignItems: 'center', gap: 6, fontSize: 12 }}>
            <span style={{ color: 'var(--text-secondary)' }}>{t('connect.autoConnect')}</span>
            <Switch
              size="small"
              checked={props.autoConnect}
              aria-label={t('connect.autoConnect')}
              onChange={(checked) => props.onToggleAutoConnect(checked)}
            />
          </label>
        </div>
      </div>

      {/* USB & Wi-Fi Discovered Headsets */}
      <div style={{ marginBottom: 8, fontSize: 13, fontWeight: 700, color: 'var(--text-primary)' }}>
        {t('connect.discoveredDevices')}
      </div>
      {props.discoveredDevices.length === 0 ? (
        <div
          className="surface-card"
          style={{ marginBottom: 14, fontSize: 13, color: 'var(--text-secondary)' }}
        >
          {t('connect.noDevices')}
        </div>
      ) : (
        <div className="device-list-grid">
          {props.discoveredDevices.map((device) => (
            <div key={device.id} className="device-card" data-testid={`device-card-${device.id}`}>
              <div className="device-card-head">
                <span className="device-card-name">{device.name}</span>
                <span className={`pill-badge ${device.transport === 'usb' ? 'success' : 'blue'}`}>
                  {device.transport === 'usb' ? <UsbIcon size={12} /> : <WifiIcon size={12} />}
                  {device.transport === 'usb'
                    ? t('connect.usbTransport')
                    : t('connect.wifiTransport')}
                </span>
              </div>
              <div className="device-card-meta">
                <span>{device.address}</span>
                <span>
                  V{device.appVersion}
                  {device.band ? ` · ${device.band}` : ''}
                  {device.usbSpeed ? ` · ${device.usbSpeed}` : ''}
                  {device.batteryPct !== undefined ? ` · ${device.batteryPct}%` : ''}
                </span>
              </div>
              <div style={{ display: 'flex', justifyContent: 'flex-end', marginTop: 2 }}>
                <button
                  type="button"
                  className="primary-pill-btn"
                  style={{ height: 30, fontSize: 12, padding: '0 14px' }}
                  disabled={props.connectingDeviceId === device.id}
                  onClick={() => props.onConnectDevice(device.id)}
                >
                  {props.connectingDeviceId === device.id
                    ? t('connect.stateConnecting')
                    : t('connect.connectNow')}
                </button>
              </div>
            </div>
          ))}
        </div>
      )}

      {/* Manual IP Connect Input */}
      <form className="manual-connect-bar" onSubmit={handleManualSubmit}>
        <span
          style={{
            fontSize: 12,
            fontWeight: 600,
            color: 'var(--text-secondary)',
            whiteSpace: 'nowrap',
          }}
        >
          {t('connect.manualIpTitle')}
        </span>
        <input
          type="text"
          className="text-input"
          aria-label={t('connect.manualIpTitle')}
          placeholder={t('connect.manualIpPlaceholder')}
          value={manualIp}
          onChange={(e) => setManualIp(e.target.value)}
        />
        <button type="submit" className="secondary-pill-btn" style={{ height: 34 }}>
          {t('connect.manualIpAction')}
        </button>
      </form>

      {/* Bottom 3 Connection Guide Cards (Wi-Fi / DisplayPort / USB 3.0 per WP-9 §4.3) */}
      <div className="guide-cards-grid">
        <div className="guide-card">
          <div className="guide-card-title">
            <WifiIcon size={15} />
            <span>{t('connect.guideWifiTitle')}</span>
          </div>
          <div className="guide-card-desc">{t('connect.guideWifiDesc')}</div>
          <div className="guide-card-footer">
            <span>
              {t('connect.networkLabel')}: {props.networkInterface || 'N/A'}
            </span>
            {props.ipAddresses.length > 1 ? (
              <button type="button" className="link-btn" onClick={() => setIpModalOpen(true)}>
                {t('connect.viewAllIps')} ({props.ipAddresses.length})
              </button>
            ) : (
              <span>{props.ipAddresses[0] ?? '127.0.0.1'}</span>
            )}
          </div>
        </div>

        <div className="guide-card">
          <div className="guide-card-title">
            <DisplayPortIcon size={15} />
            <span>{t('connect.guideDpTitle')}</span>
          </div>
          <div className="guide-card-desc">{t('connect.guideDpDesc')}</div>
          <div className="guide-card-footer">
            <span>
              {props.dpConnected ? t('connect.dpConnected') : t('connect.dpDisconnected')}
            </span>
          </div>
        </div>

        <div className="guide-card">
          <div className="guide-card-title">
            <UsbIcon size={15} />
            <span>{t('connect.guideUsbTitle')}</span>
          </div>
          <div className="guide-card-desc">{t('connect.guideUsbDesc')}</div>
        </div>
      </div>

      {/* Multi-IP Modal (WP-9 §4.3 `gV`) */}
      {ipModalOpen ? (
        <div
          className="modal-backdrop"
          role="dialog"
          aria-modal="true"
          aria-labelledby="ip-modal-title"
        >
          <div className="modal-card compact">
            <h2 id="ip-modal-title" className="modal-title">
              {t('connect.ipModalTitle')}
            </h2>
            <p className="modal-desc">{t('connect.ipModalDesc')}</p>
            <div style={{ display: 'flex', flexDirection: 'column', gap: 6, marginBottom: 18 }}>
              {props.ipAddresses.map((ip) => (
                <div
                  key={ip}
                  style={{
                    padding: '8px 12px',
                    borderRadius: 8,
                    background: 'var(--subtle-surface)',
                    fontFamily: 'var(--font-mono)',
                    fontSize: 13,
                    fontWeight: 600,
                  }}
                >
                  {ip}
                </div>
              ))}
            </div>
            <div className="modal-footer">
              <button
                type="button"
                className="primary-pill-btn"
                onClick={() => setIpModalOpen(false)}
              >
                {t('modals.gotIt')}
              </button>
            </div>
          </div>
        </div>
      ) : null}
    </div>
  );
}
