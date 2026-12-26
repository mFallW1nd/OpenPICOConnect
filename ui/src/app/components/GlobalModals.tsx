import { memo, useEffect, useState, type ReactElement } from 'react';
import { useTranslation } from 'react-i18next';
import type { PlatformType, UpgradeInfoPayload } from '../../bridge/contract';
import { PicoModal } from '../../components/ui';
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

export const GlobalModals = memo(function GlobalModals(props: GlobalModalsProps): ReactElement {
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
      <PicoModal
        visible={wirelessConfirm.visible}
        title={t('modals.wirelessConfirmTitle')}
        titleId="wireless-modal-title"
        footer={
          <>
            <button
              type="button"
              className="btn-secondary"
              onClick={() => onWirelessConfirmResult(false)}
            >
              {t('modals.reject')}
            </button>
            <button
              type="button"
              className="btn-primary"
              onClick={() => onWirelessConfirmResult(true)}
            >
              {t('modals.allow')}
            </button>
          </>
        }
      >
        <p style={{ margin: '0 0 10px' }}>
          {t('modals.wirelessConfirmDesc', {
            device: wirelessConfirm.deviceName || 'PICO Space Pro',
          })}
        </p>
        <div
          style={{ fontSize: 12.5, fontWeight: 600, color: 'var(--ink-muted)' }}
          data-testid="wireless-countdown"
        >
          {t('modals.wirelessCountdown', { seconds: wirelessSecondsLeft })}
        </div>
      </PicoModal>

      <PicoModal
        visible={props.closeToTrayVisible}
        title={t('modals.closeToTrayTitle')}
        titleId="tray-modal-title"
        footer={
          <>
            <button
              type="button"
              className="btn-secondary"
              onClick={() => props.onCloseToTrayResult(false)}
            >
              {t('modals.exitDirectly')}
            </button>
            <button
              type="button"
              className="btn-primary"
              onClick={() => props.onCloseToTrayResult(true)}
            >
              {t('modals.minimizeToTray')}
            </button>
          </>
        }
      >
        <p style={{ margin: 0 }}>{t('modals.closeToTrayDesc')}</p>
      </PicoModal>

      <PicoModal
        visible={props.quitConfirmVisible}
        title={t('modals.quitStreamingTitle')}
        titleId="quit-modal-title"
        footer={
          <>
            <button type="button" className="btn-secondary" onClick={props.onQuitConfirmCancel}>
              {t('modals.cancel')}
            </button>
            <button
              type="button"
              className="btn-ghost-danger"
              style={{ height: 48 }}
              onClick={props.onQuitConfirmAgree}
            >
              {t('modals.quit')}
            </button>
          </>
        }
      >
        <p style={{ margin: 0 }}>{t('modals.quitStreamingDesc')}</p>
      </PicoModal>

      <PicoModal
        visible={props.versionMismatchVisible}
        title={t('modals.versionMismatchTitle')}
        titleId="mismatch-modal-title"
        onClose={props.onVersionMismatchClose}
        footer={
          <>
            <button
              type="button"
              className={hasUpdate ? 'btn-secondary' : 'btn-primary'}
              onClick={props.onVersionMismatchClose}
            >
              {hasUpdate ? t('modals.cancel') : t('modals.gotIt')}
            </button>
            {hasUpdate ? (
              <button type="button" className="btn-primary" onClick={props.onVersionMismatchUpdate}>
                {t('modals.updateNow')}
              </button>
            ) : null}
          </>
        }
      >
        <p style={{ margin: 0 }}>{t('modals.versionMismatchDesc')}</p>
      </PicoModal>

      <PicoModal
        visible={props.upgradeModalVisible}
        title={t('modals.upgradeTitle')}
        titleId="upgrade-modal-title"
        onClose={props.upgradePhase === 'upgrading' ? undefined : props.onUpgradeClose}
        footer={
          props.upgradePhase === 'no-upgrade' ? (
            <button type="button" className="btn-primary" onClick={props.onUpgradeClose}>
              {t('modals.gotIt')}
            </button>
          ) : props.upgradePhase === 'wait-upgrade' ? (
            <>
              <button type="button" className="btn-secondary" onClick={props.onUpgradeClose}>
                {t('modals.later')}
              </button>
              <button type="button" className="btn-primary" onClick={props.onDownloadUpdate}>
                {t('modals.updateNow')}
              </button>
            </>
          ) : props.upgradePhase === 'upgrade-finished' ? (
            <button type="button" className="btn-primary" onClick={props.onInstallUpdate}>
              {t('modals.gotIt')}
            </button>
          ) : props.upgradePhase === 'upgrade-error' ? (
            <>
              <button type="button" className="btn-secondary" onClick={props.onUpgradeClose}>
                {t('modals.later')}
              </button>
              <button type="button" className="btn-primary" onClick={props.onRedownloadUpdate}>
                {t('modals.retry')}
              </button>
            </>
          ) : undefined
        }
      >
        {props.upgradePhase === 'no-upgrade' ? (
          <p style={{ margin: 0 }}>{t('modals.upgradeNoUpdate', { version: props.appVersion })}</p>
        ) : null}
        {props.upgradePhase === 'wait-upgrade' ? (
          <p style={{ margin: 0 }}>{t('modals.upgradeAvailable', { version: latestVersion })}</p>
        ) : null}
        {props.upgradePhase === 'upgrading' ? (
          <>
            <p style={{ margin: 0 }}>
              {t('modals.upgradeDownloading', {
                mb: props.upgradeProgress.downloadedMB.toFixed(1),
                pct: Math.round(props.upgradeProgress.percentage),
              })}
            </p>
            <div
              className="progress-track"
              role="progressbar"
              aria-label={t('modals.upgradeTitle')}
              aria-valuemin={0}
              aria-valuemax={100}
              aria-valuenow={Math.min(
                100,
                Math.max(0, Math.round(props.upgradeProgress.percentage)),
              )}
            >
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
          <p style={{ margin: 0 }}>{t('modals.upgradeFinished')}</p>
        ) : null}
        {props.upgradePhase === 'upgrade-error' ? (
          <p style={{ margin: 0 }}>{t('modals.upgradeError')}</p>
        ) : null}
      </PicoModal>
    </>
  );
});
