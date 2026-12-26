import { useEffect, type ReactElement, type ReactNode } from 'react';

export interface PicoModalProps {
  visible: boolean;
  title?: string;
  titleId?: string;
  compact?: boolean;
  align?: 'center' | 'left';
  children: ReactNode;
  footer?: ReactNode | undefined;
  onClose?: (() => void) | undefined;
}

/**
 * Clean-room PICO Connect `480px`/`360px` frosted borderless modal (`radius: 16px`,
 * `#282828` matte charcoal `48px` primary pill CTA, `rgba(0,0,0,0.04)` secondary pill CTA).
 */
export function PicoModal({
  visible,
  title,
  titleId,
  compact = false,
  align = 'center',
  children,
  footer,
  onClose,
}: PicoModalProps): ReactElement | null {
  useEffect(() => {
    if (!visible || !onClose) {
      return;
    }
    const handleKey = (event: KeyboardEvent): void => {
      if (event.key === 'Escape') {
        onClose();
      }
    };
    document.addEventListener('keydown', handleKey);
    return () => {
      document.removeEventListener('keydown', handleKey);
    };
  }, [visible, onClose]);

  if (!visible) {
    return null;
  }

  return (
    <div className="pico-modal-backdrop" role="dialog" aria-modal="true" aria-labelledby={titleId}>
      <div className={`pico-modal-card${compact ? ' compact' : ''}`}>
        {title ? (
          <h2 id={titleId} className={`pico-modal-title ${align}`}>
            {title}
          </h2>
        ) : null}
        <div className={`pico-modal-body ${align}`}>{children}</div>
        {footer ? <div className="pico-modal-footer">{footer}</div> : null}
      </div>
    </div>
  );
}
