import type { ReactElement } from 'react';
import { useTranslation } from 'react-i18next';
import type { ControllerPose } from '../bridge/contract';
import { PicoSlider } from '../components/ui';
import {
  areControllerPosesEqual,
  CONTROLLER_POSE_PRESETS,
  isControllerPoseZero,
  ZERO_CONTROLLER_POSE,
} from '../domain/settings';

interface AxisConfig {
  readonly key: keyof ControllerPose;
  readonly i18nKey: string;
  readonly min: number;
  readonly max: number;
  readonly step: number;
  readonly unit: string;
  readonly decimals: number;
}

const POSITION_AXES: readonly AxisConfig[] = [
  { key: 'x', i18nKey: 'overlay.axisX', min: -10, max: 10, step: 0.1, unit: 'cm', decimals: 1 },
  { key: 'y', i18nKey: 'overlay.axisY', min: -10, max: 10, step: 0.1, unit: 'cm', decimals: 1 },
  { key: 'z', i18nKey: 'overlay.axisZ', min: -10, max: 10, step: 0.1, unit: 'cm', decimals: 1 },
];

const ROTATION_AXES: readonly AxisConfig[] = [
  {
    key: 'pitch',
    i18nKey: 'overlay.axisPitch',
    min: -180,
    max: 180,
    step: 1,
    unit: '°',
    decimals: 0,
  },
  {
    key: 'yaw',
    i18nKey: 'overlay.axisYaw',
    min: -180,
    max: 180,
    step: 1,
    unit: '°',
    decimals: 0,
  },
  {
    key: 'roll',
    i18nKey: 'overlay.axisRoll',
    min: -180,
    max: 180,
    step: 1,
    unit: '°',
    decimals: 0,
  },
];

interface ControllerPoseViewProps {
  pose: ControllerPose;
  onChangePose: (
    next: ControllerPose,
    axis?: keyof ControllerPose,
    source?: 'click_button' | 'position_bar',
  ) => void;
  onResetPose: () => void;
}

export function ControllerPoseView({
  pose,
  onChangePose,
  onResetPose,
}: ControllerPoseViewProps): ReactElement {
  const { t } = useTranslation();
  const isZero = isControllerPoseZero(pose);

  const clampAxis = (axis: AxisConfig, raw: number): number => {
    const clamped = Math.min(axis.max, Math.max(axis.min, raw));
    return Number(clamped.toFixed(axis.decimals));
  };

  const renderAxisRow = (axis: AxisConfig): ReactElement => {
    const value = pose[axis.key];
    return (
      <div key={axis.key} className="pose-axis-row">
        <span className="pose-axis-label">{t(axis.i18nKey)}</span>
        <button
          type="button"
          className="pose-step-btn"
          aria-label={`Decrease ${axis.key}`}
          onClick={() =>
            onChangePose(
              { ...pose, [axis.key]: clampAxis(axis, value - axis.step) },
              axis.key,
              'click_button',
            )
          }
        >
          −
        </button>
        <PicoSlider
          variant="overlay"
          showInlineInput={false}
          aria-label={t(axis.i18nKey)}
          min={axis.min}
          max={axis.max}
          step={axis.step}
          decimals={axis.decimals}
          value={value}
          onChange={(nextVal) =>
            onChangePose(
              { ...pose, [axis.key]: clampAxis(axis, nextVal) },
              axis.key,
              'position_bar',
            )
          }
        />
        <button
          type="button"
          className="pose-step-btn"
          aria-label={`Increase ${axis.key}`}
          onClick={() =>
            onChangePose(
              { ...pose, [axis.key]: clampAxis(axis, value + axis.step) },
              axis.key,
              'click_button',
            )
          }
        >
          +
        </button>
        <span className="pose-value-badge" data-testid={`pose-val-${axis.key}`}>
          {value.toFixed(axis.decimals)} {axis.unit}
        </span>
      </div>
    );
  };

  return (
    <>
      <header className="overlay-header">
        <h1 className="overlay-header-title">{t('overlay.controllerTitle')}</h1>
        <p className="overlay-header-sub">{t('overlay.controllerHint')}</p>
      </header>

      <div className="overlay-body-scroll">
        <div style={{ marginBottom: 6, fontSize: 12, color: 'hsla(0,0%,100%,0.6)' }}>
          {t('overlay.presetsTitle')}
        </div>
        <div className="preset-chip-row">
          {CONTROLLER_POSE_PRESETS.map((preset) => {
            const active = areControllerPosesEqual(pose, preset.pose);
            return (
              <button
                key={preset.id}
                type="button"
                className={`preset-chip-btn${active ? ' active' : ''}`}
                aria-pressed={active}
                data-testid={`pose-preset-${preset.id}`}
                onClick={() => onChangePose({ ...preset.pose })}
              >
                {t(preset.i18nKey)}
              </button>
            );
          })}
        </div>

        <h2 className="pose-section-title">{t('overlay.positionSection')}</h2>
        <div className="pose-slider-card">{POSITION_AXES.map(renderAxisRow)}</div>

        <h2 className="pose-section-title">{t('overlay.rotationSection')}</h2>
        <div className="pose-slider-card">{ROTATION_AXES.map(renderAxisRow)}</div>

        <button
          type="button"
          className="overlay-reset-btn"
          data-testid="overlay-reset-pose-btn"
          disabled={isZero}
          onClick={() => {
            onResetPose();
            onChangePose({ ...ZERO_CONTROLLER_POSE });
          }}
        >
          {t('overlay.resetPose')}
        </button>
      </div>
    </>
  );
}
