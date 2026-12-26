import {
  useCallback,
  useEffect,
  useRef,
  useState,
  type KeyboardEvent,
  type PointerEvent as ReactPointerEvent,
  type ReactElement,
} from 'react';

export interface PicoSliderMark {
  readonly value: number;
  readonly label: string;
}

export interface PicoSliderProps {
  id?: string;
  value: number;
  min: number;
  max: number;
  step?: number;
  unit?: string;
  decimals?: number;
  disabled?: boolean;
  marks?: readonly PicoSliderMark[];
  showInlineInput?: boolean;
  variant?: 'default' | 'overlay';
  'aria-label'?: string;
  'aria-labelledby'?: string;
  valueTestId?: string;
  onChange: (value: number) => void;
}

function snapAndClamp(
  raw: number,
  min: number,
  max: number,
  step: number,
  decimals: number,
): number {
  const clamped = Math.min(max, Math.max(min, raw));
  const steps = Math.round((clamped - min) / step);
  const snapped = Math.min(max, Math.max(min, min + steps * step));
  return Number(snapped.toFixed(decimals));
}

/**
 * Clean-room PICO Connect slider (`8px` pill rail, `#529DFF` fill, `18px` thumb w/ hover halo,
 * tick marks, and borderless inline tabular-nums editable readout — ZERO raw `<input type="range">`).
 */
export function PicoSlider({
  id,
  value,
  min,
  max,
  step = 1,
  unit = '',
  decimals,
  disabled = false,
  marks,
  showInlineInput = true,
  variant = 'default',
  'aria-label': ariaLabel,
  'aria-labelledby': ariaLabelledBy,
  valueTestId,
  onChange,
}: PicoSliderProps): ReactElement {
  const resolvedDecimals = decimals ?? (step < 1 ? (step <= 0.01 ? 2 : 1) : 0);
  const [draftText, setDraftText] = useState(value.toFixed(resolvedDecimals));
  const [editing, setEditing] = useState(false);
  const [dragging, setDragging] = useState(false);
  const trackRef = useRef<HTMLDivElement | null>(null);

  useEffect(() => {
    if (!editing) {
      setDraftText(value.toFixed(resolvedDecimals));
    }
  }, [value, resolvedDecimals, editing]);

  const range = Math.max(1e-9, max - min);
  const pct = Math.min(100, Math.max(0, ((value - min) / range) * 100));

  const updateFromClientX = useCallback(
    (clientX: number) => {
      const el = trackRef.current;
      if (!el || disabled) {
        return;
      }
      const rect = el.getBoundingClientRect();
      if (rect.width <= 0) {
        return;
      }
      const ratio = Math.min(1, Math.max(0, (clientX - rect.left) / rect.width));
      const next = snapAndClamp(min + ratio * range, min, max, step, resolvedDecimals);
      onChange(next);
    },
    [disabled, min, max, range, step, resolvedDecimals, onChange],
  );

  const handlePointerDown = (event: ReactPointerEvent<HTMLDivElement>): void => {
    if (disabled) {
      return;
    }
    event.preventDefault();
    setDragging(true);
    if (typeof event.currentTarget.setPointerCapture === 'function') {
      event.currentTarget.setPointerCapture(event.pointerId);
    }
    updateFromClientX(event.clientX);
  };

  const handlePointerMove = (event: ReactPointerEvent<HTMLDivElement>): void => {
    if (!dragging || disabled) {
      return;
    }
    updateFromClientX(event.clientX);
  };

  const handlePointerUp = (event: ReactPointerEvent<HTMLDivElement>): void => {
    if (!dragging) {
      return;
    }
    setDragging(false);
    const el = event.currentTarget;
    if (
      typeof el.releasePointerCapture === 'function' &&
      (typeof el.hasPointerCapture !== 'function' || el.hasPointerCapture(event.pointerId))
    ) {
      el.releasePointerCapture(event.pointerId);
    }
  };

  const handleSliderKeyDown = (event: KeyboardEvent<HTMLDivElement>): void => {
    if (disabled) {
      return;
    }
    let next: number | null = null;
    if (event.key === 'ArrowRight' || event.key === 'ArrowUp') {
      next = snapAndClamp(value + step, min, max, step, resolvedDecimals);
    } else if (event.key === 'ArrowLeft' || event.key === 'ArrowDown') {
      next = snapAndClamp(value - step, min, max, step, resolvedDecimals);
    } else if (event.key === 'PageUp') {
      next = snapAndClamp(value + step * 10, min, max, step, resolvedDecimals);
    } else if (event.key === 'PageDown') {
      next = snapAndClamp(value - step * 10, min, max, step, resolvedDecimals);
    } else if (event.key === 'Home') {
      next = min;
    } else if (event.key === 'End') {
      next = max;
    }
    if (next !== null) {
      event.preventDefault();
      onChange(next);
    }
  };

  const commitDraft = (): void => {
    setEditing(false);
    const parsed = Number.parseFloat(draftText);
    if (Number.isFinite(parsed)) {
      const snapped = snapAndClamp(parsed, min, max, step, resolvedDecimals);
      onChange(snapped);
      setDraftText(snapped.toFixed(resolvedDecimals));
    } else {
      setDraftText(value.toFixed(resolvedDecimals));
    }
  };

  return (
    <div
      className={`pico-slider-wrap${variant === 'overlay' ? ' overlay' : ''}${
        disabled ? ' disabled' : ''
      }`}
    >
      <div className="pico-slider-main">
        <div className="pico-slider-track-col">
          <div
            ref={trackRef}
            id={id}
            role="slider"
            tabIndex={disabled ? -1 : 0}
            aria-label={ariaLabel}
            aria-labelledby={ariaLabelledBy}
            aria-valuemin={min}
            aria-valuemax={max}
            aria-valuenow={value}
            aria-valuetext={unit ? `${value.toFixed(resolvedDecimals)} ${unit}` : undefined}
            aria-disabled={disabled}
            className={`pico-slider-hit${dragging ? ' dragging' : ''}`}
            onPointerDown={handlePointerDown}
            onPointerMove={handlePointerMove}
            onPointerUp={handlePointerUp}
            onPointerCancel={handlePointerUp}
            onKeyDown={handleSliderKeyDown}
          >
            <div className="pico-slider-rail">
              <div className="pico-slider-fill" style={{ width: `${pct}%` }} />
            </div>
            <div
              className="pico-slider-thumb"
              style={{ left: `calc(9px + (100% - 18px) * ${pct / 100})` }}
            />
          </div>

          {marks && marks.length > 0 ? (
            <div className="pico-slider-marks" aria-hidden="true">
              {(() => {
                const positioned = marks.map((mark) => ({
                  mark,
                  pct: Math.min(100, Math.max(0, ((mark.value - min) / range) * 100)),
                }));
                const interior = positioned.filter((item) => item.pct > 0 && item.pct < 100);
                const visibleMarks = positioned.filter((item) => {
                  if (item.pct <= 0.5 && interior.some((mid) => mid.pct < 15)) {
                    return false;
                  }
                  if (item.pct >= 99.5 && interior.some((mid) => mid.pct > 85)) {
                    return false;
                  }
                  return true;
                });
                return visibleMarks.map(({ mark, pct: markPct }) => {
                  const alignClass = markPct <= 10 ? 'start' : markPct >= 90 ? 'end' : 'center';
                  return (
                    <span
                      key={`${mark.value}-${mark.label}`}
                      className={`pico-slider-mark ${alignClass}`}
                      style={{ left: `${markPct}%` }}
                    >
                      {mark.label}
                    </span>
                  );
                });
              })()}
            </div>
          ) : null}
        </div>

        {showInlineInput ? (
          <div className="pico-slider-readout" data-testid={valueTestId}>
            <input
              type="text"
              inputMode="decimal"
              aria-label={ariaLabel ? `${ariaLabel} value` : undefined}
              disabled={disabled}
              className="pico-slider-input"
              value={draftText}
              onFocus={() => setEditing(true)}
              onChange={(e) => {
                setEditing(true);
                setDraftText(e.target.value);
                const parsed = Number.parseFloat(e.target.value);
                if (Number.isFinite(parsed) && parsed >= min && parsed <= max) {
                  onChange(snapAndClamp(parsed, min, max, step, resolvedDecimals));
                }
              }}
              onBlur={commitDraft}
              onKeyDown={(e) => {
                if (e.key === 'Enter') {
                  commitDraft();
                } else if (e.key === 'Escape') {
                  setEditing(false);
                  setDraftText(value.toFixed(resolvedDecimals));
                }
              }}
            />
            {unit ? <span className="pico-slider-unit">{unit}</span> : null}
          </div>
        ) : null}
      </div>
    </div>
  );
}
