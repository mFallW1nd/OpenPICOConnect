import { useEffect, useRef, type ReactElement, type ReactNode } from 'react';

export interface PicoModalProps {
  visible: boolean;
  title?: string;
  titleId?: string;
  compact?: boolean;
  align?: 'center' | 'left';
  dismissible?: boolean;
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
  dismissible = true,
  children,
  footer,
  onClose,
}: PicoModalProps): ReactElement | null {
  const backdropRef = useRef<HTMLDivElement | null>(null);
  const cardRef = useRef<HTMLDivElement | null>(null);
  const previousFocusRef = useRef<HTMLElement | null>(null);

  useEffect(() => {
    if (!visible) {
      return;
    }
    previousFocusRef.current =
      document.activeElement instanceof HTMLElement ? document.activeElement : null;
    cardRef.current?.focus({ preventScroll: true });

    return () => {
      previousFocusRef.current?.focus();
      previousFocusRef.current = null;
    };
  }, [visible]);

  useEffect(() => {
    if (!visible) {
      return;
    }
    const handleKey = (event: KeyboardEvent): void => {
      if (event.key === 'Escape' && dismissible && onClose) {
        event.preventDefault();
        onClose();
        return;
      }
      if (event.key === 'Tab') {
        const cardEl = cardRef.current;
        if (!cardEl) {
          return;
        }
        const focusable = Array.from(
          cardEl.querySelectorAll<HTMLElement>(
            'button:not(:disabled), input:not(:disabled), [tabindex]:not([tabindex="-1"])',
          ),
        );
        if (focusable.length === 0) {
          event.preventDefault();
          cardEl.focus({ preventScroll: true });
          return;
        }
        const first = focusable[0];
        const last = focusable[focusable.length - 1];
        if (!first || !last) {
          return;
        }
        const active = document.activeElement;
        if (event.shiftKey) {
          if (active === first || active === cardEl || !cardEl.contains(active)) {
            event.preventDefault();
            last.focus();
          }
        } else if (active === last || !cardEl.contains(active)) {
          event.preventDefault();
          first.focus();
        }
      }
    };
    const backdropEl = backdropRef.current;
    const handleBackdropClick = (event: MouseEvent): void => {
      if (dismissible && onClose && event.target === backdropEl) {
        onClose();
      }
    };
    document.addEventListener('keydown', handleKey);
    backdropEl?.addEventListener('click', handleBackdropClick);
    return () => {
      document.removeEventListener('keydown', handleKey);
      backdropEl?.removeEventListener('click', handleBackdropClick);
    };
  }, [visible, dismissible, onClose]);

  if (!visible) {
    return null;
  }

  return (
    <div
      ref={backdropRef}
      className="pico-modal-backdrop"
      role="dialog"
      aria-modal="true"
      aria-labelledby={title ? titleId : undefined}
    >
      <div ref={cardRef} tabIndex={-1} className={`pico-modal-card${compact ? ' compact' : ''}`}>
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
