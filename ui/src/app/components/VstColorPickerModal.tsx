import { useEffect, useState, type ReactElement } from 'react';
import { useTranslation } from 'react-i18next';
import type { RgbNormalized, VstChromaKeyConfig } from '../../bridge/contract';
import {
  bytesToNormalizedRgb,
  colorsClose,
  hsvToRgbNormalized,
  normalizedRgbToBytes,
  normalizedRgbToHex,
  prependVstHistoryColor,
  rgbNormalizedToHsv,
  VST_COLOR_PRESETS,
} from '../../domain/settings';

interface VstColorPickerModalProps {
  visible: boolean;
  config: VstChromaKeyConfig;
  onCancel: () => void;
  onConfirm: (nextConfig: VstChromaKeyConfig) => void;
}

export function VstColorPickerModal({
  visible,
  config,
  onCancel,
  onConfirm,
}: VstColorPickerModalProps): ReactElement | null {
  const { t } = useTranslation();
  const [currentRgb, setCurrentRgb] = useState<RgbNormalized>(config.keyColor);
  const [transparencyPct, setTransparencyPct] = useState(Math.round(config.transparency * 100));

  useEffect(() => {
    if (!visible) {
      return;
    }
    setCurrentRgb(config.keyColor);
    setTransparencyPct(Math.round(config.transparency * 100));
  }, [visible, config.keyColor, config.transparency]);

  if (!visible) {
    return null;
  }

  const hsv = rgbNormalizedToHsv(currentRgb);
  const satPct = Math.round(hsv.s * 100);
  const valPct = Math.round(hsv.v * 100);
  const [rByte, gByte, bByte] = normalizedRgbToBytes(currentRgb);
  const currentHex = normalizedRgbToHex(currentRgb);

  const handleByteInput = (channel: 0 | 1 | 2, raw: string): void => {
    const parsed = Number.parseInt(raw, 10);
    const clamped = Number.isNaN(parsed) ? 0 : Math.min(255, Math.max(0, parsed));
    const nextR = channel === 0 ? clamped : rByte;
    const nextG = channel === 1 ? clamped : gByte;
    const nextB = channel === 2 ? clamped : bByte;
    setCurrentRgb(bytesToNormalizedRgb(nextR, nextG, nextB));
  };

  const handleConfirm = (): void => {
    onConfirm({
      ...config,
      keyColor: currentRgb,
      transparency: Number((transparencyPct / 100).toFixed(2)),
      historyColors: prependVstHistoryColor(config.historyColors, currentRgb),
    });
  };

  return (
    <div
      className="modal-backdrop"
      role="dialog"
      aria-modal="true"
      aria-labelledby="vst-picker-title"
    >
      <div className="modal-card compact">
        <h2 id="vst-picker-title" className="modal-title">
          {t('modals.vstPickerTitle')}
        </h2>

        <div
          style={{
            height: 68,
            borderRadius: 10,
            marginBottom: 14,
            border: '1px solid var(--border-subtle)',
            background: currentHex,
            opacity: Math.max(0.15, transparencyPct / 100),
            display: 'flex',
            alignItems: 'flex-end',
            justifyContent: 'space-between',
            padding: '8px 12px',
            color: '#ffffff',
            textShadow: '0 1px 3px rgba(0,0,0,0.6)',
            fontFamily: 'var(--font-mono)',
            fontSize: 12,
            fontWeight: 700,
          }}
        >
          <span data-testid="vst-picker-hex">{currentHex}</span>
          <span>T {transparencyPct}%</span>
        </div>

        <div style={{ display: 'flex', flexDirection: 'column', gap: 10, marginBottom: 14 }}>
          <label style={{ fontSize: 12, display: 'flex', flexDirection: 'column', gap: 4 }}>
            <span>Hue ({hsv.h}°)</span>
            <input
              type="range"
              min={0}
              max={359}
              value={hsv.h}
              className="native-range"
              onChange={(e) =>
                setCurrentRgb(hsvToRgbNormalized(Number(e.target.value), hsv.s, hsv.v))
              }
            />
          </label>
          <label style={{ fontSize: 12, display: 'flex', flexDirection: 'column', gap: 4 }}>
            <span>Saturation ({satPct}%)</span>
            <input
              type="range"
              min={0}
              max={100}
              value={satPct}
              className="native-range"
              onChange={(e) =>
                setCurrentRgb(hsvToRgbNormalized(hsv.h, Number(e.target.value) / 100, hsv.v))
              }
            />
          </label>
          <label style={{ fontSize: 12, display: 'flex', flexDirection: 'column', gap: 4 }}>
            <span>Brightness ({valPct}%)</span>
            <input
              type="range"
              min={0}
              max={100}
              value={valPct}
              className="native-range"
              onChange={(e) =>
                setCurrentRgb(hsvToRgbNormalized(hsv.h, hsv.s, Number(e.target.value) / 100))
              }
            />
          </label>
          <label style={{ fontSize: 12, display: 'flex', flexDirection: 'column', gap: 4 }}>
            <span>
              {t('settings.vstTransparency')} ({transparencyPct}%)
            </span>
            <input
              type="range"
              min={0}
              max={100}
              value={transparencyPct}
              className="native-range"
              onChange={(e) => setTransparencyPct(Number(e.target.value))}
            />
          </label>
        </div>

        <div
          style={{
            display: 'grid',
            gridTemplateColumns: 'repeat(4, 1fr)',
            gap: 6,
            marginBottom: 14,
          }}
        >
          <label style={{ fontSize: 11, color: 'var(--text-muted)' }}>
            R
            <input
              type="number"
              min={0}
              max={255}
              value={rByte}
              className="text-input"
              style={{ width: '100%', marginTop: 2 }}
              onChange={(e) => handleByteInput(0, e.target.value)}
            />
          </label>
          <label style={{ fontSize: 11, color: 'var(--text-muted)' }}>
            G
            <input
              type="number"
              min={0}
              max={255}
              value={gByte}
              className="text-input"
              style={{ width: '100%', marginTop: 2 }}
              onChange={(e) => handleByteInput(1, e.target.value)}
            />
          </label>
          <label style={{ fontSize: 11, color: 'var(--text-muted)' }}>
            B
            <input
              type="number"
              min={0}
              max={255}
              value={bByte}
              className="text-input"
              style={{ width: '100%', marginTop: 2 }}
              onChange={(e) => handleByteInput(2, e.target.value)}
            />
          </label>
          <label style={{ fontSize: 11, color: 'var(--text-muted)' }}>
            T%
            <input
              type="number"
              min={0}
              max={100}
              value={transparencyPct}
              className="text-input"
              style={{ width: '100%', marginTop: 2 }}
              onChange={(e) =>
                setTransparencyPct(Math.min(100, Math.max(0, Number(e.target.value) || 0)))
              }
            />
          </label>
        </div>

        <div style={{ marginBottom: 12 }}>
          <div style={{ fontSize: 11, color: 'var(--text-muted)', marginBottom: 6 }}>
            {t('modals.vstPresetsLabel')}
          </div>
          <div className="vst-swatch-row">
            {VST_COLOR_PRESETS.map((preset) => (
              <button
                key={preset.hex}
                type="button"
                aria-label={preset.hex}
                className={`vst-swatch-btn${colorsClose(currentRgb, preset.rgb) ? ' selected' : ''}`}
                style={{ backgroundColor: preset.hex }}
                onClick={() => setCurrentRgb(preset.rgb)}
              />
            ))}
          </div>
        </div>

        {config.historyColors.length > 0 ? (
          <div style={{ marginBottom: 14 }}>
            <div style={{ fontSize: 11, color: 'var(--text-muted)', marginBottom: 6 }}>
              {t('modals.vstHistoryLabel')}
            </div>
            <div className="vst-swatch-row">
              {config.historyColors.map((histColor, idx) => {
                const hex = normalizedRgbToHex(histColor);
                return (
                  <button
                    key={`${hex}-${idx}`}
                    type="button"
                    aria-label={hex}
                    className={`vst-swatch-btn${colorsClose(currentRgb, histColor) ? ' selected' : ''}`}
                    style={{ backgroundColor: hex }}
                    onClick={() => setCurrentRgb(histColor)}
                  />
                );
              })}
            </div>
          </div>
        ) : null}

        <div className="modal-footer">
          <button type="button" className="secondary-pill-btn" onClick={onCancel}>
            {t('modals.cancel')}
          </button>
          <button type="button" className="primary-pill-btn" onClick={handleConfirm}>
            {t('modals.confirm')}
          </button>
        </div>
      </div>
    </div>
  );
}
