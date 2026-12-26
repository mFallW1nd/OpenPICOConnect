import { useEffect, useState, type ReactElement } from 'react';
import { useTranslation } from 'react-i18next';
import type { PlatformType, UpgradeInfoPayload } from '../../bridge/contract';
import { WIRELESS_CONFIRM_TIMEOUT_SECONDS } from '../../domain/settings';

export type UpgradeModalPhase =
  'no-upgrade' | 'wait-upgrade' | 'upgrading' | 'upgrade-finished' | 'upgrade-error';

export interface GlobalModalsProps {
  platform: PlatformType;
  appVersion: string;
  wirelessConfirm: { visible: boolean; deviceName: string };
  onWirelessConfirmResult: (allow: boolean) => void;
  closeToTrayVisible: boolean;
  onCloseToTrayResult: (minimize: boolean) => void;
  quitConfirmVisible: boolean;
  onQuitConfirmCancel: () => void;
  onQuitConfirmAgree: () => void;
  versionMismatchVisible: boolean;
  onVersionMismatchClose: () => void;
  onVersionMismatchUpdate: () => void;
  upgradeModalVisible: boolean;
  upgradePhase: UpgradeModalPhase;
  upgradeProgress: { downloadedMB: number; percentage: number };
  upgradeInfo: UpgradeInfoPayload | null;
  grayUpgradeInfo: { needUpdate: boolean; version: string } | null;
  onUpgradeClose: () => void;
  onDownloadUpdate: () => void;
  onInstallUpdate: () => void;
  onRedownloadUpdate: () => void;
}

export function GlobalModals(props: GlobalModalsProps): ReactElement {
  const { t } = useTranslation();
  const [wirelessSecondsLeft, setWirelessSecondsLeft] = useState(WIRELESS_CONFIRM_TIMEOUT_SECONDS);
  const { wirelessConfirm, onWirelessConfirmResult } = props;

  useEffect(() => {
    if (!wirelessConfirm.visible) {
      setWirelessSecondsLeft(WIRELESS_CONFIRM_TIMEOUT_SECONDS);
      return;
    }
    let remaining = WIRELESS_CONFIRM_TIMEOUT_SECONDS;
    setWirelessSecondsLeft(remaining);
    const interval = window.setInterval(() => {
      remaining -= 1;
      setWirelessSecondsLeft(Math.max(0, remaining));
      if (remaining <= 0) {
        window.clearInterval(interval);
        onWirelessConfirmResult(false);
      }
    }, 1000);
    return () => {
      window.clearInterval(interval);
    };
  }, [wirelessConfirm.visible, onWirelessConfirmResult]);

  const latestVersion = props.grayUpgradeInfo?.needUpdate
    ? props.grayUpgradeInfo.version
    : (props.upgradeInfo?.manifest[props.platform]?.version ?? props.appVersion);
  const hasUpdate = Boolean(props.upgradeInfo?.needUpdate || props.grayUpgradeInfo?.needUpdate);

  return (
    <>
      {wirelessConfirm.visible ? (
        <div
          className="modal-backdrop"
          role="dialog"
          aria-modal="true"
          aria-labelledby="wireless-modal-title"
        >
          <div className="modal-card">
            <h2 id="wireless-modal-title" className="modal-title">
              {t('modals.wirelessConfirmTitle')}
            </h2>
            <p className="modal-desc">
              {t('modals.wirelessConfirmDesc', {
                device: wirelessConfirm.deviceName || 'PICO Space Pro',
              })}
            </p>
            <div style={{ marginBottom: 18 }}>
              <span className="pill-badge warn" data-testid="wireless-countdown">
                {t('modals.wirelessCountdown', { seconds: wirelessSecondsLeft })}
              </span>
            </div>
            <div className="modal-footer">
              <button
                type="button"
                className="secondary-pill-btn"
                onClick={() => onWirelessConfirmResult(false)}
              >
                {t('modals.reject')}
              </button>
              <button
                type="button"
                className="primary-pill-btn"
                onClick={() => onWirelessConfirmResult(true)}
              >
                {t('modals.allow')}
              </button>
            </div>
          </div>
        </div>
      ) : null}

      {props.closeToTrayVisible ? (
        <div
          className="modal-backdrop"
          role="dialog"
          aria-modal="true"
          aria-labelledby="tray-modal-title"
        >
          <div className="modal-card">
            <h2 id="tray-modal-title" className="modal-title">
              {t('modals.closeToTrayTitle')}
            </h2>
            <p className="modal-desc">{t('modals.closeToTrayDesc')}</p>
            <div className="modal-footer">
              <button
                type="button"
                className="secondary-pill-btn"
                onClick={() => props.onCloseToTrayResult(false)}
              >
                {t('modals.exitDirectly')}
              </button>
              <button
                type="button"
                className="primary-pill-btn"
                onClick={() => props.onCloseToTrayResult(true)}
              >
                {t('modals.minimizeToTray')}
              </button>
            </div>
          </div>
        </div>
      ) : null}

      {props.quitConfirmVisible ? (
        <div
          className="modal-backdrop"
          role="dialog"
          aria-modal="true"
          aria-labelledby="quit-modal-title"
        >
          <div className="modal-card">
            <h2 id="quit-modal-title" className="modal-title">
              {t('modals.quitStreamingTitle')}
            </h2>
            <p className="modal-desc">{t('modals.quitStreamingDesc')}</p>
            <div className="modal-footer">
              <button
                type="button"
                className="secondary-pill-btn"
                onClick={props.onQuitConfirmCancel}
              >
                {t('modals.cancel')}
              </button>
              <button type="button" className="danger-pill-btn" onClick={props.onQuitConfirmAgree}>
                {t('modals.quit')}
              </button>
            </div>
          </div>
        </div>
      ) : null}

      {props.versionMismatchVisible ? (
        <div
          className="modal-backdrop"
          role="dialog"
          aria-modal="true"
          aria-labelledby="mismatch-modal-title"
        >
          <div className="modal-card">
            <h2 id="mismatch-modal-title" className="modal-title">
              {t('modals.versionMismatchTitle')}
            </h2>
            <p className="modal-desc">{t('modals.versionMismatchDesc')}</p>
            <div className="modal-footer">
              <button
                type="button"
                className="secondary-pill-btn"
                onClick={props.onVersionMismatchClose}
              >
                {hasUpdate ? t('modals.cancel') : t('modals.gotIt')}
              </button>
              {hasUpdate ? (
                <button
                  type="button"
                  className="primary-pill-btn"
                  onClick={props.onVersionMismatchUpdate}
                >
                  {t('modals.updateNow')}
                </button>
              ) : null}
            </div>
          </div>
        </div>
      ) : null}

      {props.upgradeModalVisible ? (
        <div
          className="modal-backdrop"
          role="dialog"
          aria-modal="true"
          aria-labelledby="upgrade-modal-title"
        >
          <div className="modal-card">
            <h2 id="upgrade-modal-title" className="modal-title">
              {t('modals.upgradeTitle')}
            </h2>
            {props.upgradePhase === 'no-upgrade' ? (
              <>
                <p className="modal-desc">
                  {t('modals.upgradeNoUpdate', { version: props.appVersion })}
                </p>
                <div className="modal-footer">
                  <button type="button" className="primary-pill-btn" onClick={props.onUpgradeClose}>
                    {t('modals.gotIt')}
                  </button>
                </div>
              </>
            ) : null}
            {props.upgradePhase === 'wait-upgrade' ? (
              <>
                <p className="modal-desc">
                  {t('modals.upgradeAvailable', { version: latestVersion })}
                </p>
                <div className="modal-footer">
                  <button
                    type="button"
                    className="secondary-pill-btn"
                    onClick={props.onUpgradeClose}
                  >
                    {t('modals.later')}
                  </button>
                  <button
                    type="button"
                    className="primary-pill-btn"
                    onClick={props.onDownloadUpdate}
                  >
                    {t('modals.updateNow')}
                  </button>
                </div>
              </>
            ) : null}
            {props.upgradePhase === 'upgrading' ? (
              <>
                <p className="modal-desc">
                  {t('modals.upgradeDownloading', {
                    mb: props.upgradeProgress.downloadedMB.toFixed(1),
                    pct: Math.round(props.upgradeProgress.percentage),
                  })}
                </p>
                <div className="progress-track">
                  <div
                    className="progress-fill"
                    style={{
                      width: `${Math.min(100, Math.max(0, props.upgradeProgress.percentage))}%`,
                    }}
                  />
                </div>
              </>
            ) : null}
            {props.upgradePhase === 'upgrade-finished' ? (
              <>
                <p className="modal-desc">{t('modals.upgradeFinished')}</p>
                <div className="modal-footer">
                  <button
                    type="button"
                    className="primary-pill-btn"
                    onClick={props.onInstallUpdate}
                  >
                    {t('modals.gotIt')}
                  </button>
                </div>
              </>
            ) : null}
            {props.upgradePhase === 'upgrade-error' ? (
              <>
                <p className="modal-desc">{t('modals.upgradeError')}</p>
                <div className="modal-footer">
                  <button
                    type="button"
                    className="secondary-pill-btn"
                    onClick={props.onUpgradeClose}
                  >
                    {t('modals.later')}
                  </button>
                  <button
                    type="button"
                    className="primary-pill-btn"
                    onClick={props.onRedownloadUpdate}
                  >
                    {t('modals.retry')}
                  </button>
                </div>
              </>
            ) : null}
          </div>
        </div>
      ) : null}
    </>
  );
}
