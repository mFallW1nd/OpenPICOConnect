import { memo, type ReactElement } from 'react';
import { useTranslation } from 'react-i18next';
import { ChevronRightIcon } from '../../components/Icons';

interface SupportViewProps {
  exportingLogs: boolean;
  onOpenHelpCenter: () => void;
  onOpenCommunity: () => void;
  onExportLogs: () => void;
  onOpenFeedbackGroup: () => void;
}

/**
 * Serene Support View (ORIGINAL_UI_DESIGN_SPEC §4.5):
 * ZERO page header, ZERO scrollbar — starts directly with 622×72 borderless rows.
 */
export const SupportView = memo(function SupportView(props: SupportViewProps): ReactElement {
  const { t } = useTranslation();

  return (
    <div className="support-canvas">
      <button type="button" className="support-row" onClick={props.onOpenHelpCenter}>
        <span className="support-row-title">{t('support.helpCenter')}</span>
        <ChevronRightIcon size={20} />
      </button>

      <button type="button" className="support-row" onClick={props.onOpenCommunity}>
        <span className="support-row-title">{t('support.community')}</span>
        <ChevronRightIcon size={20} />
      </button>

      <div className="support-row tall">
        <div>
          <div className="support-row-title">{t('support.exportLogs')}</div>
          <div className="support-row-desc">{t('support.exportLogsDesc')}</div>
        </div>
        <button
          type="button"
          className="support-action-btn"
          disabled={props.exportingLogs}
          onClick={props.onExportLogs}
        >
          {props.exportingLogs ? t('support.exporting') : t('support.exportBtn')}
        </button>
      </div>

      <div className="support-row">
        <span className="support-row-title">{t('support.feedbackGroup')}</span>
        <button type="button" className="support-action-btn" onClick={props.onOpenFeedbackGroup}>
          {t('support.openAction')}
        </button>
      </div>
    </div>
  );
});
