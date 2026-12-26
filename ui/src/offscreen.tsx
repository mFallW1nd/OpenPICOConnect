import './styles/tokens.css';
import './styles/app.css';
import './styles/offscreen.css';
import './i18n';

import { StrictMode } from 'react';
import { createRoot } from 'react-dom/client';
import { UiErrorBoundary } from './components/UiErrorBoundary';
import { OffscreenApp } from './offscreen/OffscreenApp';

document.documentElement.setAttribute('data-theme', 'dark');

const rootEl = document.getElementById('root');
if (rootEl) {
  createRoot(rootEl).render(
    <StrictMode>
      <UiErrorBoundary>
        <OffscreenApp />
      </UiErrorBoundary>
    </StrictMode>,
  );
}
