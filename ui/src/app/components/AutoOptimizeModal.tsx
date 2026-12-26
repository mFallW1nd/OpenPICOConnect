import { memo, type ReactElement } from 'react';
import { useTranslation } from 'react-i18next';
import type {
  OptimalConfigChange,
  OptimalConfigRecommendation,
  ResolutionPresetId,
  TransportProfileId,
} from '../../bridge/contract';
import { CheckmarkIcon } from '../../components/Icons';
import { PicoModal } from '../../components/ui';
import { getResolutionPreset } from '../../domain/settings';

interface AutoOptimizeModalProps {
  visible: boolean;
  loading: boolean;
  applying: boolean;
  error: string | null;
  recommendation: OptimalConfigRecommendation | null;
  onClose: () => void;
  onApply: () => void;
}

function normalizeResolutionId(raw: string): ResolutionPresetId | null {
  if (raw === 'ultra_plus') {
    return 'uhdplus';
  }
  if (
    raw === 'smooth' ||
    raw === 'sd' ||
    raw === 'hd' ||
    raw === 'ultra' ||
    raw === 'uhd' ||
    raw === 'uhdplus' ||
    raw === 'legend' ||
    raw === 'legendplus'
  ) {
    return raw;
  }
  return null;
}

function formatTransportLabel(profile: TransportProfileId, t: (key: string) => string): string {
  if (profile === 'usb') {
    return t('autoOptimize.transportUsb');
  }
  if (profile === 'wifi_wired_pc') {
    return t('autoOptimize.transportWifiWiredPc');
  }
  return t('autoOptimize.transportWifiWirelessPc');
}

function formatSettingLabel(key: string, t: (key: string) => string): string {
  switch (key) {
    case 'resolution':
      return t('settings.resolution');
    case 'codec':
      return t('settings.codec');
    case 'bitrate':
      return t('settings.bitrate');
    case 'autoBitrate':
      return t('settings.autoBitrate');
    case 'refreshRate':
      return t('settings.refreshRate');
    case 'videoBuffer':
    case 'frameBuffer':
      return t('settings.frameBuffer');
    case 'superResolution':
      return t('settings.superResolution');
    case 'asw':
      return t('settings.asw');
    case 'sharpen':
    case 'sharpenRate':
      return t('settings.sharpenRate');
    case 'desktopSharpen':
      return t('settings.desktopSharpen');
    case 'antiFlicker':
    case 'mipmapBias':
      return t('settings.mipmapBias');
    case 'latency':
      return t('settings.audioLatency');
    case 'micDenoise':
      return t('settings.micDenoise');
    case 'desktopSpatialAudioEnabled':
    case 'desktopSpatialAudio':
      return t('settings.spatialAudio');
    default:
      return key;
  }
}

function formatChangeValue(
  key: string,
  val: string | number | boolean,
  isRecommended: boolean,
  rec: OptimalConfigRecommendation,
  t: (key: string) => string,
): string {
  if (typeof val === 'boolean') {
    return val ? t('connected.abrOn') : t('connected.abrOff');
  }
  if (key === 'resolution' && typeof val === 'string') {
    const id = normalizeResolutionId(val);
    if (id) {
      const label = t(`settings.presets.${id}`);
      const width = isRecommended ? rec.perEyeWidth : getResolutionPreset(id).perEyeWidth;
      return isRecommended ? `${label} (${width}px)` : label;
    }
    return val;
  }
  if (key === 'codec' && typeof val === 'string') {
    if (val === 'avc') {
      return 'AVC';
    }
    if (val === 'hevc') {
      return 'HEVC';
    }
    if (val === 'hevc_10bit' || val === 'hevc10') {
      return 'HEVC 10-bit';
    }
    if (val === 'av1') {
      return 'AV1';
    }
    return val.toUpperCase();
  }
  if (key === 'bitrate') {
    return `${val} Mbps`;
  }
  if (key === 'refreshRate') {
    return `${val} Hz`;
  }
  if (key === 'latency') {
    return `${val} ms`;
  }
  if (key === 'sharpen' || key === 'desktopSharpen' || key === 'sharpenRate') {
    const num = Number(val);
    if (Number.isFinite(num)) {
      const pct = num > 0 && num <= 1 ? Math.round(num * 100) : Math.round(num);
      return `${pct}%`;
    }
  }
  if (key === 'antiFlicker' || key === 'mipmapBias') {
    const num = Number(val);
    if (Number.isFinite(num)) {
      const abs = Math.abs(num);
      return abs <= 1 ? `${Math.round(abs * 100)}%` : String(num);
    }
  }
  return String(val);
}

/**
 * Clean-room 480px Hardware Auto-Optimize preview & apply modal:
 * Borderless frosted surface, tonal hardware summary bar, hairline diff list,
 * and serene already-optimal confirmation state.
 */
export const AutoOptimizeModal = memo(function AutoOptimizeModal({
  visible,
  loading,
  applying,
  error,
  recommendation,
  onClose,
  onApply,
}: AutoOptimizeModalProps): ReactElement | null {
  const { t } = useTranslation();
  const changes: readonly OptimalConfigChange[] = recommendation?.changes ?? [];
  const hasChanges = !loading && !error && recommendation !== null && changes.length > 0;

  return (
    <PicoModal
      visible={visible}
      align="left"
      title={t('autoOptimize.title')}
      titleId="auto-optimize-title"
      onClose={applying ? undefined : onClose}
      footer={
        hasChanges ? (
          <>
            <button type="button" className="btn-secondary" disabled={applying} onClick={onClose}>
              {t('modals.cancel')}
            </button>
            <button
              type="button"
              className="btn-primary"
              data-testid="auto-optimize-apply-btn"
              disabled={applying}
              onClick={onApply}
            >
              {t('autoOptimize.applyBtn')}
            </button>
          </>
        ) : (
          <button
            type="button"
            className="btn-primary"
            data-testid="auto-optimize-close-btn"
            disabled={applying}
            onClick={onClose}
          >
            {t('autoOptimize.closeBtn')}
          </button>
        )
      }
    >
      {loading ? (
        <div className="auto-opt-empty">{t('autoOptimize.analyzing')}</div>
      ) : error || !recommendation ? (
        <div className="auto-opt-empty">{error ?? t('autoOptimize.loadFailed')}</div>
      ) : (
        <>
          <div className="auto-opt-hw-strip" data-testid="auto-optimize-hw-summary">
            <span className="auto-opt-hw-name">{recommendation.hardwareSummary}</span>
            <span className="auto-opt-hw-net">
              {formatTransportLabel(recommendation.transportProfile, t)}
            </span>
          </div>

          {changes.length === 0 ? (
            <div className="auto-opt-empty" data-testid="auto-optimize-already-optimal">
              <span className="auto-opt-ok-icon">
                <CheckmarkIcon size={18} />
              </span>
              <span>{t('autoOptimize.alreadyOptimal')}</span>
            </div>
          ) : (
            <div className="auto-opt-diff-list thin-scroll" data-testid="auto-optimize-diff-list">
              {changes.map((chg) => (
                <div
                  key={`${chg.section}.${chg.key}`}
                  className="auto-opt-row"
                  data-testid={`auto-opt-row-${chg.key}`}
                >
                  <span className="auto-opt-label">{formatSettingLabel(chg.key, t)}</span>
                  <span className="auto-opt-values">
                    <span className="auto-opt-old">
                      {formatChangeValue(chg.key, chg.currentValue, false, recommendation, t)}
                    </span>
                    <span className="auto-opt-arrow" aria-hidden="true">
                      →
                    </span>
                    <span className="auto-opt-new">
                      {formatChangeValue(chg.key, chg.recommendedValue, true, recommendation, t)}
                    </span>
                  </span>
                </div>
              ))}
            </div>
          )}
        </>
      )}
    </PicoModal>
  );
});
