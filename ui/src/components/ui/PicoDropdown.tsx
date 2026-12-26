import {
  useEffect,
  useId,
  useLayoutEffect,
  useRef,
  useState,
  type KeyboardEvent,
  type ReactElement,
} from 'react';
import { CheckmarkIcon, ChevronDownIcon } from '../Icons';

export interface PicoDropdownOption<T extends string | number = string> {
  readonly value: T;
  readonly label: string;
  readonly subtitle?: string;
  readonly disabled?: boolean;
}

export interface PicoDropdownProps<T extends string | number = string> {
  id?: string;
  value: T;
  options: readonly PicoDropdownOption<T>[];
  disabled?: boolean;
  'aria-label'?: string;
  'aria-labelledby'?: string;
  defaultOpen?: boolean;
  onChange: (value: T) => void;
}

/**
 * Clean-room PICO Connect borderless `32px` pill trigger + `280px` frosted popover (`radius: 16px`)
 * with optional GPU/codec subtitles, `#529DFF` checkmark, keyboard navigation, and viewport auto-flip.
 */
export function PicoDropdown<T extends string | number = string>({
  id,
  value,
  options,
  disabled = false,
  'aria-label': ariaLabel,
  'aria-labelledby': ariaLabelledBy,
  defaultOpen = false,
  onChange,
}: PicoDropdownProps<T>): ReactElement {
  const [open, setOpen] = useState(defaultOpen);
  const [flipUp, setFlipUp] = useState(false);
  const [activeIndex, setActiveIndex] = useState(-1);
  const rootRef = useRef<HTMLDivElement | null>(null);
  const triggerRef = useRef<HTMLButtonElement | null>(null);
  const menuRef = useRef<HTMLDivElement | null>(null);
  const listboxId = useId();

  const selectedOption = options.find((opt) => opt.value === value) ?? options[0];
  const selectedIndex = options.findIndex((opt) => opt.value === value);

  // Auto-flip upward when near bottom of the 600px viewport
  useLayoutEffect(() => {
    if (!open || !triggerRef.current) {
      return;
    }
    const triggerRect = triggerRef.current.getBoundingClientRect();
    const shell = triggerRef.current.closest('.app-shell');
    const bottomBound = shell ? shell.getBoundingClientRect().bottom : window.innerHeight;
    const estimatedMenuHeight = Math.min(336, options.length * 50 + 16);
    const spaceBelow = bottomBound - triggerRect.bottom - 12;
    const spaceAbove = triggerRect.top - (shell ? shell.getBoundingClientRect().top : 0) - 12;
    setFlipUp(spaceBelow < estimatedMenuHeight && spaceAbove > spaceBelow);
  }, [open, options.length]);

  useEffect(() => {
    if (!open) {
      return;
    }
    setActiveIndex(selectedIndex >= 0 ? selectedIndex : 0);

    const handlePointerDown = (event: MouseEvent): void => {
      if (rootRef.current && !rootRef.current.contains(event.target as Node)) {
        setOpen(false);
      }
    };
    const handleKeyDown = (event: globalThis.KeyboardEvent): void => {
      if (event.key === 'Escape') {
        setOpen(false);
        triggerRef.current?.focus();
      }
    };
    const handleAncestorScroll = (event: Event): void => {
      const target = event.target as Node | null;
      if (menuRef.current && target && menuRef.current.contains(target)) {
        return;
      }
      setOpen(false);
    };
    document.addEventListener('mousedown', handlePointerDown);
    document.addEventListener('keydown', handleKeyDown);
    document.addEventListener('scroll', handleAncestorScroll, true);
    return () => {
      document.removeEventListener('mousedown', handlePointerDown);
      document.removeEventListener('keydown', handleKeyDown);
      document.removeEventListener('scroll', handleAncestorScroll, true);
    };
  }, [open, selectedIndex]);

  const moveFocus = (delta: 1 | -1): void => {
    if (options.length === 0) {
      return;
    }
    let idx = activeIndex < 0 ? 0 : activeIndex;
    for (let step = 0; step < options.length; step += 1) {
      idx = (idx + delta + options.length) % options.length;
      if (!options[idx]?.disabled) {
        setActiveIndex(idx);
        return;
      }
    }
  };

  const handleTriggerKeyDown = (event: KeyboardEvent<HTMLButtonElement>): void => {
    if (disabled) {
      return;
    }
    if (event.key === 'ArrowDown' || event.key === 'ArrowUp') {
      event.preventDefault();
      if (!open) {
        setOpen(true);
      } else {
        moveFocus(event.key === 'ArrowDown' ? 1 : -1);
      }
    } else if (event.key === 'Enter' || event.key === ' ') {
      if (open && activeIndex >= 0) {
        event.preventDefault();
        const chosen = options[activeIndex];
        if (chosen && !chosen.disabled) {
          onChange(chosen.value);
          setOpen(false);
        }
      }
    } else if (event.key === 'Home' && open) {
      event.preventDefault();
      const firstIdx = options.findIndex((o) => !o.disabled);
      if (firstIdx >= 0) {
        setActiveIndex(firstIdx);
      }
    } else if (event.key === 'End' && open) {
      event.preventDefault();
      for (let i = options.length - 1; i >= 0; i -= 1) {
        if (!options[i]?.disabled) {
          setActiveIndex(i);
          break;
        }
      }
    } else if (event.key === 'Tab' && open) {
      setOpen(false);
    } else if (event.key === 'Escape' && open) {
      event.preventDefault();
      setOpen(false);
    }
  };

  const handleSelect = (opt: PicoDropdownOption<T>): void => {
    if (opt.disabled) {
      return;
    }
    onChange(opt.value);
    setOpen(false);
    triggerRef.current?.focus();
  };

  return (
    <div ref={rootRef} className={`pico-dropdown${open ? ' open' : ''}`}>
      <button
        ref={triggerRef}
        id={id}
        type="button"
        role="combobox"
        aria-haspopup="listbox"
        aria-expanded={open}
        aria-controls={listboxId}
        aria-activedescendant={
          open && activeIndex >= 0 ? `${listboxId}-opt-${activeIndex}` : undefined
        }
        aria-label={ariaLabel}
        aria-labelledby={ariaLabelledBy}
        disabled={disabled}
        className="pico-dropdown-trigger"
        data-value={String(value)}
        onClick={() => {
          if (!disabled) {
            setOpen((prev) => !prev);
          }
        }}
        onKeyDown={handleTriggerKeyDown}
      >
        <span className="pico-dropdown-value">{selectedOption?.label ?? ''}</span>
        <ChevronDownIcon size={14} className={`pico-dropdown-chevron${open ? ' rotated' : ''}`} />
      </button>

      {open ? (
        <div
          ref={menuRef}
          id={listboxId}
          role="listbox"
          aria-label={ariaLabel}
          aria-labelledby={ariaLabelledBy}
          className={`pico-dropdown-menu${flipUp ? ' flip-up' : ''}`}
        >
          {options.map((opt, idx) => {
            const isSelected = opt.value === value;
            const isHighlighted = idx === activeIndex;
            return (
              <button
                key={String(opt.value)}
                id={`${listboxId}-opt-${idx}`}
                type="button"
                role="option"
                aria-selected={isSelected}
                disabled={opt.disabled}
                className={`pico-dropdown-item${isSelected ? ' selected' : ''}${
                  isHighlighted ? ' highlighted' : ''
                }${opt.subtitle ? ' has-subtitle' : ''}`}
                onMouseEnter={() => setActiveIndex(idx)}
                onClick={() => handleSelect(opt)}
              >
                <span className="pico-dropdown-item-copy">
                  <span className="pico-dropdown-item-title">{opt.label}</span>
                  {opt.subtitle ? (
                    <span className="pico-dropdown-item-sub">{opt.subtitle}</span>
                  ) : null}
                </span>
                {isSelected ? <CheckmarkIcon size={17} className="pico-dropdown-check" /> : null}
              </button>
            );
          })}
        </div>
      ) : null}
    </div>
  );
}
