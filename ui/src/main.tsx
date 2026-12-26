import './styles/tokens.css';
import './styles/app.css';
import './i18n';

import { StrictMode } from 'react';
import { createRoot } from 'react-dom/client';
import { App } from './app/App';
import { UiErrorBoundary } from './components/UiErrorBoundary';

// Apply initial theme synchronously before first paint (zero light->dark flash!)
if (typeof window !== 'undefined' && !window.apis) {
  const rawTheme = new URLSearchParams(window.location.search).get('theme');
  if (rawTheme === 'dark' || rawTheme === 'light') {
    document.documentElement.setAttribute('data-theme', rawTheme);
  }
}

const rootEl = document.getElementById('root');
if (rootEl) {
  createRoot(rootEl).render(
    <StrictMode>
      <UiErrorBoundary>
        <App />
      </UiErrorBoundary>
    </StrictMode>,
  );
}
