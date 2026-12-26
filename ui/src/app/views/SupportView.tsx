import type { ReactElement } from 'react';
import { useTranslation } from 'react-i18next';

interface SupportViewProps {
  exportingLogs: boolean;
  onOpenHelpCenter: () => void;
  onOpenCommunity: () => void;
  onExportLogs: () => void;
  onOpenFeedbackGroup: () => void;
}

export function SupportView(props: SupportViewProps): ReactElement {
  const { t } = useTranslation();

  return (
    <div className="pane-scroll">
      <div style={{ marginBottom: 16 }}>
        <h1 style={{ margin: 0, fontSize: 20, fontWeight: 700 }}>{t('support.title')}</h1>
        <p style={{ margin: '4px 0 0', fontSize: 12, color: 'var(--text-secondary)' }}>
          {t('support.subtitle')}
        </p>
      </div>

      <div className="support-card-list">
        <div className="support-card">
          <div className="setting-info">
            <span className="setting-label">{t('support.helpCenter')}</span>
            <span className="setting-desc">{t('support.helpCenterDesc')}</span>
          </div>
          <button type="button" className="secondary-pill-btn" onClick={props.onOpenHelpCenter}>
            {t('support.openAction')}
          </button>
        </div>

        <div className="support-card">
          <div className="setting-info">
            <span className="setting-label">{t('support.community')}</span>
            <span className="setting-desc">{t('support.communityDesc')}</span>
          </div>
          <button type="button" className="secondary-pill-btn" onClick={props.onOpenCommunity}>
            {t('support.openAction')}
          </button>
        </div>

        {/* Enabled on Linux, macOS, and Windows (fixing WP-9 Linux platform conditional!) */}
        <div className="support-card">
          <div className="setting-info">
            <span className="setting-label">{t('support.exportLogs')}</span>
            <span className="setting-desc">{t('support.exportLogsDesc')}</span>
          </div>
          <button
            type="button"
            className="primary-pill-btn"
            disabled={props.exportingLogs}
            onClick={props.onExportLogs}
          >
            {props.exportingLogs ? t('support.exporting') : t('support.exportBtn')}
          </button>
        </div>

        <div className="support-card">
          <div className="setting-info">
            <span className="setting-label">{t('support.feedbackGroup')}</span>
            <span className="setting-desc">{t('support.feedbackGroupDesc')}</span>
          </div>
          <button type="button" className="secondary-pill-btn" onClick={props.onOpenFeedbackGroup}>
            {t('support.openAction')}
          </button>
        </div>
      </div>
    </div>
  );
}
