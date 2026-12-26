import {
  useEffect,
  useRef,
  useState,
  type PointerEvent as ReactPointerEvent,
  type ReactElement,
} from 'react';
import { useTranslation } from 'react-i18next';
import type { RgbNormalized, VstChromaKeyConfig } from '../../bridge/contract';
import { PicoModal } from '../../components/ui';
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

/**
 * Clean-room 360px VST Chroma Key color picker (ORIGINAL_UI_DESIGN_SPEC §4.7):
 * Interactive 2D SV gradient canvas + rainbow Hue strip + checkerboard Transparency strip
 * + borderless R/G/B/T% pill inputs + 24px circular swatches. ZERO raw `<input type="range">`.
 */
export function VstColorPickerModal({
  visible,
  config,
  onCancel,
  onConfirm,
}: VstColorPickerModalProps): ReactElement | null {
  const { t } = useTranslation();
  const [currentRgb, setCurrentRgb] = useState<RgbNormalized>(config.keyColor);
  const [transparencyPct, setTransparencyPct] = useState(Math.round(config.transparency * 100));
  const [dragTarget, setDragTarget] = useState<'sv' | 'hue' | 'alpha' | null>(null);
  const svRef = useRef<HTMLDivElement | null>(null);
  const hueRef = useRef<HTMLDivElement | null>(null);
  const alphaRef = useRef<HTMLDivElement | null>(null);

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
  const [rByte, gByte, bByte] = normalizedRgbToBytes(currentRgb);
  const currentHex = normalizedRgbToHex(currentRgb);
  const pureHueHex = normalizedRgbToHex(hsvToRgbNormalized(hsv.h, 1, 1));

  const updateSv = (clientX: number, clientY: number): void => {
    const el = svRef.current;
    if (!el) {
      return;
    }
    const rect = el.getBoundingClientRect();
    if (rect.width <= 0 || rect.height <= 0) {
      return;
    }
    const s = Math.min(1, Math.max(0, (clientX - rect.left) / rect.width));
    const v = Math.min(1, Math.max(0, 1 - (clientY - rect.top) / rect.height));
    setCurrentRgb(hsvToRgbNormalized(hsv.h, s, v));
  };

  const updateHue = (clientX: number): void => {
    const el = hueRef.current;
    if (!el) {
      return;
    }
    const rect = el.getBoundingClientRect();
    if (rect.width <= 0) {
      return;
    }
    const ratio = Math.min(1, Math.max(0, (clientX - rect.left) / rect.width));
    setCurrentRgb(hsvToRgbNormalized(Math.round(ratio * 359), hsv.s, hsv.v));
  };

  const updateAlpha = (clientX: number): void => {
    const el = alphaRef.current;
    if (!el) {
      return;
    }
    const rect = el.getBoundingClientRect();
    if (rect.width <= 0) {
      return;
    }
    const ratio = Math.min(1, Math.max(0, (clientX - rect.left) / rect.width));
    setTransparencyPct(Math.round(ratio * 100));
  };

  const handleSvPointerDown = (e: ReactPointerEvent<HTMLDivElement>): void => {
    e.preventDefault();
    setDragTarget('sv');
    if (typeof e.currentTarget.setPointerCapture === 'function') {
      e.currentTarget.setPointerCapture(e.pointerId);
    }
    updateSv(e.clientX, e.clientY);
  };

  const handleHuePointerDown = (e: ReactPointerEvent<HTMLDivElement>): void => {
    e.preventDefault();
    setDragTarget('hue');
    if (typeof e.currentTarget.setPointerCapture === 'function') {
      e.currentTarget.setPointerCapture(e.pointerId);
    }
    updateHue(e.clientX);
  };

  const handleAlphaPointerDown = (e: ReactPointerEvent<HTMLDivElement>): void => {
    e.preventDefault();
    setDragTarget('alpha');
    if (typeof e.currentTarget.setPointerCapture === 'function') {
      e.currentTarget.setPointerCapture(e.pointerId);
    }
    updateAlpha(e.clientX);
  };

  const handlePointerRelease = (e: ReactPointerEvent<HTMLDivElement>): void => {
    setDragTarget(null);
    const el = e.currentTarget;
    if (
      typeof el.releasePointerCapture === 'function' &&
      (typeof el.hasPointerCapture !== 'function' || el.hasPointerCapture(e.pointerId))
    ) {
      el.releasePointerCapture(e.pointerId);
    }
  };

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
    <PicoModal
      visible={visible}
      compact
      align="left"
      title={t('modals.vstPickerTitle')}
      titleId="vst-picker-title"
      onClose={onCancel}
      footer={
        <>
          <button type="button" className="btn-secondary" onClick={onCancel}>
            {t('modals.cancel')}
          </button>
          <button type="button" className="btn-primary" onClick={handleConfirm}>
            {t('modals.confirm')}
          </button>
        </>
      }
    >
      {/* 2D Saturation / Value Gradient Canvas */}
      <div
        ref={svRef}
        className="vst-sv-canvas"
        onPointerDown={handleSvPointerDown}
        onPointerMove={(e) => {
          if (dragTarget === 'sv') {
            updateSv(e.clientX, e.clientY);
          }
        }}
        onPointerUp={handlePointerRelease}
        onPointerCancel={handlePointerRelease}
      >
        <div className="vst-sv-clip" style={{ backgroundColor: pureHueHex }}>
          <div className="vst-sv-white" />
          <div className="vst-sv-black" />
        </div>
        <div
          className="vst-sv-cursor"
          style={{
            left: `${Math.round(hsv.s * 100)}%`,
            top: `${Math.round((1 - hsv.v) * 100)}%`,
            backgroundColor: currentHex,
          }}
        />
      </div>

      {/* Rainbow Hue Strip */}
      <div
        ref={hueRef}
        role="slider"
        tabIndex={0}
        aria-label="Hue"
        aria-valuemin={0}
        aria-valuemax={359}
        aria-valuenow={hsv.h}
        className="vst-strip-hit"
        onPointerDown={handleHuePointerDown}
        onPointerMove={(e) => {
          if (dragTarget === 'hue') {
            updateHue(e.clientX);
          }
        }}
        onPointerUp={handlePointerRelease}
        onPointerCancel={handlePointerRelease}
        onKeyDown={(e) => {
          if (e.key === 'ArrowRight') {
            setCurrentRgb(hsvToRgbNormalized((hsv.h + 5) % 360, hsv.s, hsv.v));
          } else if (e.key === 'ArrowLeft') {
            setCurrentRgb(hsvToRgbNormalized((hsv.h + 355) % 360, hsv.s, hsv.v));
          }
        }}
      >
        <div className="vst-hue-track" />
        <div
          className="vst-strip-thumb"
          style={{ left: `calc(8px + (100% - 16px) * ${hsv.h / 359})` }}
        />
      </div>

      {/* Transparency Checkerboard Strip */}
      <div
        ref={alphaRef}
        role="slider"
        tabIndex={0}
        aria-label={t('settings.vstTransparency')}
        aria-valuemin={0}
        aria-valuemax={100}
        aria-valuenow={transparencyPct}
        className="vst-strip-hit"
        style={{ marginBottom: 10 }}
        onPointerDown={handleAlphaPointerDown}
        onPointerMove={(e) => {
          if (dragTarget === 'alpha') {
            updateAlpha(e.clientX);
          }
        }}
        onPointerUp={handlePointerRelease}
        onPointerCancel={handlePointerRelease}
        onKeyDown={(e) => {
          if (e.key === 'ArrowRight') {
            setTransparencyPct((p) => Math.min(100, p + 5));
          } else if (e.key === 'ArrowLeft') {
            setTransparencyPct((p) => Math.max(0, p - 5));
          }
        }}
      >
        <div className="vst-alpha-track">
          <div
            className="vst-alpha-fill"
            style={{ background: `linear-gradient(90deg, transparent, ${currentHex})` }}
          />
        </div>
        <div
          className="vst-strip-thumb"
          style={{ left: `calc(8px + (100% - 16px) * ${transparencyPct / 100})` }}
        />
      </div>

      {/* Color Hex readout + 4-column Borderless R/G/B/T% Pill Inputs */}
      <div
        style={{
          display: 'flex',
          alignItems: 'center',
          justifyContent: 'space-between',
          marginBottom: 10,
          fontSize: 12,
          color: 'var(--ink-secondary)',
        }}
      >
        <span style={{ display: 'inline-flex', alignItems: 'center', gap: 8 }}>
          <span
            style={{
              width: 16,
              height: 16,
              borderRadius: '50%',
              background: currentHex,
              opacity: Math.max(0.15, transparencyPct / 100),
            }}
          />
          <strong
            style={{ fontFamily: 'var(--font-mono)', color: 'var(--ink-primary)' }}
            data-testid="vst-picker-hex"
          >
            {currentHex}
          </strong>
        </span>
        <span>{transparencyPct}%</span>
      </div>

      <div className="vst-rgba-grid">
        <label className="vst-rgba-cell">
          <input
            type="text"
            inputMode="numeric"
            aria-label="R"
            value={rByte}
            className="vst-rgba-input"
            onChange={(e) => handleByteInput(0, e.target.value)}
          />
          <span>R</span>
        </label>
        <label className="vst-rgba-cell">
          <input
            type="text"
            inputMode="numeric"
            aria-label="G"
            value={gByte}
            className="vst-rgba-input"
            onChange={(e) => handleByteInput(1, e.target.value)}
          />
          <span>G</span>
        </label>
        <label className="vst-rgba-cell">
          <input
            type="text"
            inputMode="numeric"
            aria-label="B"
            value={bByte}
            className="vst-rgba-input"
            onChange={(e) => handleByteInput(2, e.target.value)}
          />
          <span>B</span>
        </label>
        <label className="vst-rgba-cell">
          <input
            type="text"
            inputMode="numeric"
            aria-label="T%"
            value={transparencyPct}
            className="vst-rgba-input"
            onChange={(e) =>
              setTransparencyPct(
                Math.min(100, Math.max(0, Number.parseInt(e.target.value, 10) || 0)),
              )
            }
          />
          <span>T%</span>
        </label>
      </div>

      {/* 7 Default Preset Swatches */}
      <div style={{ marginBottom: config.historyColors.length > 0 ? 12 : 0 }}>
        <div style={{ fontSize: 12, color: 'var(--ink-muted)', marginBottom: 8 }}>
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
        <div>
          <div style={{ fontSize: 12, color: 'var(--ink-muted)', marginBottom: 8 }}>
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
    </PicoModal>
  );
}
