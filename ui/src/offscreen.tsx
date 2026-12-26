import '@douyinfe/semi-ui/dist/css/semi.min.css';
import './styles/tokens.css';
import './styles/offscreen.css';
import './i18n';

import { StrictMode } from 'react';
import { createRoot } from 'react-dom/client';
import { OffscreenApp } from './offscreen/OffscreenApp';

const rootEl = document.getElementById('root');
if (rootEl) {
  createRoot(rootEl).render(
    <StrictMode>
      <OffscreenApp />
    </StrictMode>,
  );
}
