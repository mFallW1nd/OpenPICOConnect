import { useState, type ReactElement } from 'react';
import { useTranslation } from 'react-i18next';
import type { DetectResultsPayload, LinuxDiagnosticsReport } from '../../bridge/contract';

interface DiagnosticsViewProps {
  detectResults: DetectResultsPayload | null;
  linuxReport: LinuxDiagnosticsReport | null;
  onRecheckAll: () => void;
  onSelectSteamvrPath: (currentPath: string) => void;
  onExportLogs: () => void;
}

export function DiagnosticsView(props: DiagnosticsViewProps): ReactElement {
  const { t } = useTranslation();
  const [specsModalOpen, setSpecsModalOpen] = useState(false);

  const status = props.detectResults?.systemSpecs.detectStatus ?? 'passed';
  const bannerClass =
    status === 'error' || status === 'failed'
      ? 'error'
      : status === 'warning'
        ? 'warning'
        : 'passed';
  const bannerText =
    bannerClass === 'error'
      ? t('diagnostics.statusError')
      : bannerClass === 'warning'
        ? t('diagnostics.statusWarning')
        : t('diagnostics.statusPassed');

  const recommendedItems = t('diagnostics.recommendedList', {
    returnObjects: true,
  }) as readonly string[];

  return (
    <div className="pane-scroll">
      <div
        style={{
          display: 'flex',
          alignItems: 'flex-start',
          justifyContent: 'space-between',
          gap: 12,
          marginBottom: 14,
        }}
      >
        <div>
          <h1 style={{ margin: 0, fontSize: 20, fontWeight: 700 }}>{t('diagnostics.title')}</h1>
          <p style={{ margin: '4px 0 0', fontSize: 12, color: 'var(--text-secondary)' }}>
            {t('diagnostics.subtitle')}
          </p>
        </div>
        <div style={{ display: 'flex', gap: 6, flexShrink: 0 }}>
          <button
            type="button"
            className="secondary-pill-btn"
            onClick={() => setSpecsModalOpen(true)}
          >
            {t('diagnostics.recommendedSpecs')}
          </button>
          <button type="button" className="primary-pill-btn" onClick={props.onRecheckAll}>
            {t('diagnostics.recheckAll')}
          </button>
        </div>
      </div>

      <div className={`diag-banner ${bannerClass}`}>{bannerText}</div>

      {/* Linux Hardware Encoder & Subsystem Matrix */}
      {props.linuxReport ? (
        <div className="surface-card" style={{ marginBottom: 14 }}>
          <div
            style={{
              display: 'flex',
              alignItems: 'center',
              justifyContent: 'space-between',
              marginBottom: 10,
            }}
          >
            <strong>{t('diagnostics.linuxStackCard')}</strong>
            <span className="pill-badge blue">
              {props.linuxReport.sessionType.toUpperCase()} · {props.linuxReport.renderNode}
            </span>
          </div>

          <div style={{ fontSize: 12, color: 'var(--text-secondary)', marginBottom: 8 }}>
            {t('diagnostics.sessionLabel')}: {props.linuxReport.compositor} ·{' '}
            {t('diagnostics.daemonUnitLabel')}: {props.linuxReport.daemonUnit} (
            {props.linuxReport.pipePath})
          </div>

          <div style={{ fontSize: 12, fontWeight: 600, marginBottom: 4 }}>
            {t('diagnostics.encodersTitle')}
          </div>
          <div className="encoder-chip-grid" style={{ marginBottom: 12 }}>
            <span className={`pill-badge ${props.linuxReport.encoders.nvenc ? 'success' : 'warn'}`}>
              NVENC {props.linuxReport.encoders.nvenc ? '✓' : '—'}
            </span>
            <span className={`pill-badge ${props.linuxReport.encoders.vaapi ? 'success' : 'warn'}`}>
              VA-API {props.linuxReport.encoders.vaapi ? '✓' : '—'}
            </span>
            <span
              className={`pill-badge ${props.linuxReport.encoders.vulkanVideo ? 'success' : 'warn'}`}
            >
              Vulkan Video {props.linuxReport.encoders.vulkanVideo ? '✓' : '—'}
            </span>
            <span
              className={`pill-badge ${props.linuxReport.encoders.hevc10 ? 'success' : 'warn'}`}
            >
              HEVC 10-bit {props.linuxReport.encoders.hevc10 ? '✓' : '—'}
            </span>
            <span className={`pill-badge ${props.linuxReport.encoders.av1 ? 'success' : 'warn'}`}>
              AV1 {props.linuxReport.encoders.av1 ? '✓' : '—'}
            </span>
          </div>

          {props.linuxReport.capabilities.map((cap) => (
            <div key={cap.id} className="diag-item-row">
              <div>
                <div style={{ fontWeight: 600 }}>{cap.label}</div>
                <div style={{ fontSize: 12, color: 'var(--text-secondary)' }}>{cap.detail}</div>
              </div>
              <span
                className={`pill-badge ${
                  cap.status === 'ok' ? 'success' : cap.status === 'warn' ? 'warn' : 'danger'
                }`}
              >
                {cap.status.toUpperCase()}
              </span>
            </div>
          ))}
        </div>
      ) : null}

      {/* Hardware Spec Items */}
      {props.detectResults ? (
        <div className="surface-card" style={{ marginBottom: 14 }}>
          <strong style={{ display: 'block', marginBottom: 8 }}>
            {t('diagnostics.hardwareCard')}
          </strong>
          {props.detectResults.systemSpecs.detectItems.map((item) => (
            <div key={item.key} className="diag-item-row">
              <div>
                <div style={{ fontWeight: 600 }}>{item.id.toUpperCase()}</div>
                <div style={{ fontSize: 12, color: 'var(--text-secondary)' }}>{item.desc}</div>
              </div>
              <span
                className={`pill-badge ${
                  item.result === 'unqualified'
                    ? 'danger'
                    : item.result === 'unknown'
                      ? 'warn'
                      : 'success'
                }`}
              >
                {item.result}
              </span>
            </div>
          ))}
        </div>
      ) : null}

      {/* SteamVR Environment Card */}
      <div
        className="surface-card"
        style={{ display: 'flex', alignItems: 'center', justifyContent: 'space-between', gap: 12 }}
      >
        <div>
          <strong style={{ display: 'block', marginBottom: 4 }}>
            {t('diagnostics.steamvrCard')}
          </strong>
          <div style={{ fontSize: 12, color: 'var(--text-secondary)' }}>
            {props.detectResults?.steamvrInfo.installed
              ? `${t('diagnostics.steamvrInstalled')}: ${props.detectResults.steamvrInfo.path}`
              : t('diagnostics.steamvrMissing')}
          </div>
        </div>
        <div style={{ display: 'flex', gap: 6, flexShrink: 0 }}>
          <button
            type="button"
            className="secondary-pill-btn"
            onClick={() => props.onSelectSteamvrPath(props.detectResults?.steamvrInfo.path ?? '')}
          >
            {t('diagnostics.selectPath')}
          </button>
          <button type="button" className="secondary-pill-btn" onClick={props.onExportLogs}>
            {t('diagnostics.exportLogs')}
          </button>
        </div>
      </div>

      {specsModalOpen ? (
        <div
          className="modal-backdrop"
          role="dialog"
          aria-modal="true"
          aria-labelledby="rec-specs-title"
        >
          <div className="modal-card">
            <h2 id="rec-specs-title" className="modal-title">
              {t('diagnostics.recommendedTitle')}
            </h2>
            <ul
              style={{
                margin: '0 0 18px',
                paddingLeft: 18,
                fontSize: 13,
                lineHeight: 1.7,
                color: 'var(--text-secondary)',
              }}
            >
              {recommendedItems.map((line) => (
                <li key={line}>{line}</li>
              ))}
            </ul>
            <div className="modal-footer">
              <button
                type="button"
                className="primary-pill-btn"
                onClick={() => setSpecsModalOpen(false)}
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
