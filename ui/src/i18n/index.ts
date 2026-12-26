import i18n from 'i18next';
import { initReactI18next } from 'react-i18next';
import type { LocaleCode } from '../bridge/contract';
import { enUS } from './en-US';
import { zhHansCN } from './zh-Hans-CN';

export function resolveResourceLocale(locale: string): 'zh-Hans-CN' | 'en-US' {
  if (locale.startsWith('zh')) {
    return 'zh-Hans-CN';
  }
  return 'en-US';
}

if (!i18n.isInitialized) {
  void i18n.use(initReactI18next).init({
    resources: {
      'zh-Hans-CN': { translation: zhHansCN },
      'en-US': { translation: enUS },
    },
    lng: 'zh-Hans-CN',
    fallbackLng: 'en-US',
    interpolation: {
      escapeValue: false,
    },
  });
}

export async function applyAppLanguage(locale: LocaleCode): Promise<void> {
  if (typeof document !== 'undefined') {
    document.documentElement.lang = locale;
  }
  const resolved = resolveResourceLocale(locale);
  if (i18n.language !== resolved) {
    await i18n.changeLanguage(resolved);
  }
}

export default i18n;
