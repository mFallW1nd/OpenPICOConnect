import type { ReactElement } from 'react';

export interface PicoSwitchProps {
  checked: boolean;
  disabled?: boolean;
  size?: 'default' | 'small';
  'aria-label'?: string;
  id?: string;
  onChange: (checked: boolean) => void;
}

/**
 * Clean-room PICO Connect toggle switch (`44×24`, `#3D8BFF` on, `rgba(0,0,0,0.08)` off).
 * Accessible `role="switch"` button with zero external UI library dependencies.
 */
export function PicoSwitch({
  checked,
  disabled = false,
  size = 'default',
  'aria-label': ariaLabel,
  id,
  onChange,
}: PicoSwitchProps): ReactElement {
  return (
    <button
      id={id}
      type="button"
      role="switch"
      aria-checked={checked}
      aria-label={ariaLabel}
      disabled={disabled}
      className={`pico-switch${checked ? ' checked' : ''}${size === 'small' ? ' small' : ''}`}
      onClick={() => {
        if (!disabled) {
          onChange(!checked);
        }
      }}
    >
      <span className="pico-switch-thumb" aria-hidden="true" />
    </button>
  );
}
