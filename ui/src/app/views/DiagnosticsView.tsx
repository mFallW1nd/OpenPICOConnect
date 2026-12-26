import { memo, useMemo, useState, type ReactElement } from 'react';
import { useTranslation } from 'react-i18next';
import type {
  DetectResultsPayload,
  LinuxCapabilities,
  LinuxDiagnosticsReport,
  ServiceStatePayload,
} from '../../bridge/contract';
import { PicoModal } from '../../components/ui';

interface DiagnosticsViewProps {
  detectResults: DetectResultsPayload | null;
  linuxReport: LinuxDiagnosticsReport | null;
  linuxCapabilities?: LinuxCapabilities | null;
  serviceState: ServiceStatePayload;
  dpvrProbing?: boolean;
  onRecheckAll: () => void;
  onOpenAutoOptimize: () => void;
  onSelectSteamvrPath: (currentPath: string) => void;
  onRestartService: () => void;
  onProbeDpvr?: () => void;
}

/**
 * Calm Diagnostics View (ORIGINAL_UI_DESIGN_SPEC §4.6):
 * - Clean header with circular status indicator + quiet action pills
 * - 622px borderless 2px-gap stacks with circular dots + human-readable status (NO rainbow badges!)
 */
export const DiagnosticsView = memo(function DiagnosticsView(
  props: DiagnosticsViewProps,
): ReactElement {
  const { t } = useTranslation();
  const [specsModalOpen, setSpecsModalOpen] = useState(false);

  const status = props.detectResults?.systemSpecs.detectStatus ?? 'passed';
  const dotClass =
    status === 'error' || status === 'failed' ? 'error' : status === 'warning' ? 'warn' : 'ok';
  const statusText =
    dotClass === 'error'
      ? t('diagnostics.statusError')
      : dotClass === 'warn'
        ? t('diagnostics.statusWarning')
        : t('diagnostics.statusPassed');

  const rawRecommended = t('diagnostics.recommendedList', {
    returnObjects: true,
  });
  const recommendedItems: readonly string[] = Array.isArray(rawRecommended)
    ? rawRecommended.filter((item): item is string => typeof item === 'string')
    : [];

  const serviceOk =
    props.serviceState.serviceStatus === 0 && !props.serviceState.serviceUpdateRequired;

  const hasPrimaryHwEncoder = Boolean(
    props.linuxReport?.encoders.nvenc || props.linuxReport?.encoders.vaapi,
  );

  const encoderRows = useMemo(
    () =>
      props.linuxReport
        ? [
            { id: 'nvenc', label: 'NVENC', ok: props.linuxReport.encoders.nvenc },
            { id: 'vaapi', label: 'VA-API', ok: props.linuxReport.encoders.vaapi },
            { id: 'vulkan', label: 'Vulkan Video', ok: props.linuxReport.encoders.vulkanVideo },
            { id: 'hevc10', label: 'HEVC 10-bit', ok: props.linuxReport.encoders.hevc10 },
            { id: 'av1', label: 'AV1', ok: props.linuxReport.encoders.av1 },
          ]
        : [],
    [props.linuxReport],
  );

  return (
    <div className="diag-shell">
      <div className="diag-header">
        <div>
          <h1 className="diag-title">{t('diagnostics.title')}</h1>
          <div className="diag-status-line">
            <span className={`status-dot ${dotClass}`} aria-hidden="true" />
            <span>
              {statusText} · {t('diagnostics.subtitle')}
            </span>
          </div>
        </div>
        <div className="diag-header-actions">
          <button
            type="button"
            className="btn-secondary sm"
            onClick={() => setSpecsModalOpen(true)}
          >
            {t('diagnostics.recommendedSpecs')}
          </button>
          <button type="button" className="btn-secondary sm" onClick={props.onRecheckAll}>
            {t('diagnostics.recheckAll')}
          </button>
          <button
            type="button"
            className="btn-primary sm"
            data-testid="diag-auto-optimize-btn"
            onClick={props.onOpenAutoOptimize}
          >
            {t('autoOptimize.action')}
          </button>
        </div>
      </div>

      <div className="diag-scroll-body thin-scroll">
        {/* Encoders & Graphics Stack */}
        {props.linuxReport ? (
          <div>
            <div className="diag-section-heading">{t('diagnostics.encodersSection')}</div>
            <div className="diag-encoder-strip">
              {encoderRows.map((enc) => {
                const encDotClass = enc.ok ? 'ok' : hasPrimaryHwEncoder ? 'muted' : 'warn';
                return (
                  <div key={enc.id} className="diag-encoder-cell">
                    <span className="diag-encoder-name">{enc.label}</span>
                    <span className="diag-status-cell" style={{ fontSize: 12 }}>
                      <span className={`status-dot ${encDotClass}`} aria-hidden="true" />
                      <span>
                        {enc.ok ? t('diagnostics.available') : t('diagnostics.unavailable')}
                      </span>
                    </span>
                  </div>
                );
              })}
            </div>
            <div className="settings-group">
              {props.linuxReport.capabilities.map((cap) => (
                <div key={cap.id} className="diag-row">
                  <div className="setting-info">
                    <span className="setting-label" style={{ fontSize: 15 }}>
                      {cap.label}
                    </span>
                    <span className="setting-desc" style={{ fontSize: 12.5 }}>
                      {cap.detail}
                    </span>
                  </div>
                  <span className="diag-status-cell">
                    <span className={`status-dot ${cap.status}`} aria-hidden="true" />
                    <span>
                      {cap.status === 'ok'
                        ? t('diagnostics.ready')
                        : cap.status === 'warn'
                          ? t('diagnostics.warning')
                          : t('diagnostics.failed')}
                    </span>
                  </span>
                </div>
              ))}
            </div>
          </div>
        ) : null}

        {/* Hardware Specifications */}
        {props.detectResults ? (
          <div>
            <div className="diag-section-heading">{t('diagnostics.hardwareSection')}</div>
            <div className="settings-group">
              {props.detectResults.systemSpecs.detectItems.map((item) => {
                const itemDot =
                  item.result === 'unqualified'
                    ? 'error'
                    : item.result === 'unknown'
                      ? 'warn'
                      : 'ok';
                const itemLabel =
                  itemDot === 'error'
                    ? t('diagnostics.failed')
                    : itemDot === 'warn'
                      ? t('diagnostics.warning')
                      : t('diagnostics.ready');
                return (
                  <div key={item.key} className="diag-row">
                    <div className="setting-info">
                      <span className="setting-label" style={{ fontSize: 15 }}>
                        {item.id.toUpperCase()}
                      </span>
                      <span className="setting-desc" style={{ fontSize: 12.5 }}>
                        {item.desc}
                      </span>
                    </div>
                    <span className="diag-status-cell">
                      <span className={`status-dot ${itemDot}`} aria-hidden="true" />
                      <span>{itemLabel}</span>
                    </span>
                  </div>
                );
              })}
            </div>
          </div>
        ) : null}

        {/* SteamVR & Background Service */}
        <div>
          <div className="diag-section-heading">{t('diagnostics.runtimeSection')}</div>
          <div className="settings-group">
            <div className="diag-row">
              <div className="setting-info">
                <span className="setting-label" style={{ fontSize: 15 }}>
                  {t('diagnostics.steamvrLabel')}
                </span>
                <span
                  className="setting-desc setting-path"
                  style={{ fontSize: 12.5 }}
                  title={props.detectResults?.steamvrInfo.path || undefined}
                >
                  {props.detectResults?.steamvrInfo.installed
                    ? props.detectResults.steamvrInfo.path
                    : t('diagnostics.steamvrMissing')}
                </span>
              </div>
              <button
                type="button"
                className="btn-secondary sm"
                onClick={() =>
                  props.onSelectSteamvrPath(props.detectResults?.steamvrInfo.path ?? '')
                }
              >
                {t('diagnostics.selectPath')}
              </button>
            </div>

            <div className="diag-row" data-testid="diag-dpvr-row">
              <div className="setting-info">
                <span className="setting-label" style={{ fontSize: 15 }}>
                  {t('settings.dpvrDirectMode')}
                </span>
                <span className="setting-desc" style={{ fontSize: 12.5 }}>
                  {props.linuxCapabilities?.dpvrDetected && props.linuxCapabilities.dpvrDisplayName
                    ? props.linuxCapabilities.dpvrDisplayName
                    : t('settings.dpvrNotDetected')}
                </span>
              </div>
              <div className="diag-header-actions">
                <span className="diag-status-cell" data-testid="diag-dpvr-status">
                  <span
                    className={`status-dot ${
                      props.linuxCapabilities?.dpvrDetected ? 'ok' : 'muted'
                    }`}
                    aria-hidden="true"
                  />
                  <span>
                    {props.linuxCapabilities?.dpvrDetected
                      ? t('settings.dpvrDetected')
                      : t('settings.dpvrNotDetected')}
                  </span>
                </span>
                <button
                  type="button"
                  className="btn-secondary sm"
                  data-testid="diag-dpvr-probe-btn"
                  disabled={Boolean(props.dpvrProbing)}
                  onClick={() => props.onProbeDpvr?.()}
                >
                  {t('settings.dpvrProbeBtn')}
                </button>
              </div>
            </div>

            <div className="diag-row">
              <div className="setting-info">
                <span className="setting-label" style={{ fontSize: 15 }}>
                  {t('diagnostics.serviceLabel')}
                </span>
                <span className="setting-desc" style={{ fontSize: 12.5 }}>
                  {serviceOk ? t('diagnostics.serviceHealthy') : t('service.notRunning')}
                </span>
              </div>
              <button type="button" className="btn-secondary sm" onClick={props.onRestartService}>
                {t('diagnostics.restartService')}
              </button>
            </div>
          </div>
        </div>
      </div>

      <PicoModal
        visible={specsModalOpen}
        align="left"
        title={t('diagnostics.recommendedTitle')}
        titleId="rec-specs-title"
        onClose={() => setSpecsModalOpen(false)}
        footer={
          <button type="button" className="btn-primary" onClick={() => setSpecsModalOpen(false)}>
            {t('modals.gotIt')}
          </button>
        }
      >
        <ul style={{ margin: 0, paddingLeft: 18, lineHeight: 1.8 }}>
          {recommendedItems.map((line) => (
            <li key={line}>{line}</li>
          ))}
        </ul>
      </PicoModal>
    </div>
  );
});
