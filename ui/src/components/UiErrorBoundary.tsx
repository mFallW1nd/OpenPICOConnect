import { Component, type ReactNode } from 'react';

interface UiErrorBoundaryProps {
  children: ReactNode;
}

interface UiErrorBoundaryState {
  hasError: boolean;
}

/** Lightweight top-level React ErrorBoundary preventing white-screen crashes on malformed IPC payloads. */
export class UiErrorBoundary extends Component<UiErrorBoundaryProps, UiErrorBoundaryState> {
  public override state: UiErrorBoundaryState = { hasError: false };

  public static getDerivedStateFromError(): UiErrorBoundaryState {
    return { hasError: true };
  }

  public override render(): ReactNode {
    if (this.state.hasError) {
      return (
        <div
          style={{
            width: '100%',
            height: '100%',
            display: 'flex',
            flexDirection: 'column',
            alignItems: 'center',
            justifyContent: 'center',
            gap: 12,
            background: 'var(--main-bg)',
            color: 'var(--ink-primary)',
          }}
        >
          <div style={{ fontSize: 16, fontWeight: 600 }}>OpenPICOConnect</div>
          <button
            type="button"
            className="btn-primary sm"
            onClick={() => this.setState({ hasError: false })}
          >
            Reload
          </button>
        </div>
      );
    }
    return this.props.children;
  }
}
