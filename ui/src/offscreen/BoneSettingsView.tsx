import { useState, type ReactElement } from 'react';
import { useTranslation } from 'react-i18next';
import type { BoneKey, BoneSettingsState } from '../bridge/contract';
import { BodySilhouetteSvg } from '../components/Icons';
import { PicoSwitch } from '../components/ui';
import { BONE_TOGGLE_DEFS, isUltraSilhouetteDevice } from '../domain/settings';

interface BoneSettingsViewProps {
  bones: BoneSettingsState;
  deviceName: string;
  onToggleBones: (keys: readonly BoneKey[], enabled: boolean) => void;
}

export function BoneSettingsView({
  bones,
  deviceName,
  onToggleBones,
}: BoneSettingsViewProps): ReactElement {
  const { t } = useTranslation();
  const [hoveredId, setHoveredId] = useState<string | null>(null);

  const isUltra = isUltraSilhouetteDevice(deviceName);
  const allKeys = Object.keys(bones) as BoneKey[];
  const activeCount = allKeys.filter((k) => bones[k] === 1).length;

  return (
    <>
      <header className="overlay-header">
        <h1 className="overlay-header-title">{t('overlay.bonesTitle')}</h1>
        <p className="overlay-header-sub">{t('overlay.bonesSubtitle')}</p>
      </header>

      <div className="bones-stage">
        <BodySilhouetteSvg bones={bones} hoveredId={hoveredId} isUltra={isUltra} />

        {BONE_TOGGLE_DEFS.map((def) => {
          const checked = def.bones.every((k) => bones[k] === 1);
          return (
            <div
              key={def.id}
              className={`bone-toggle-card${hoveredId === def.id ? ' hovered' : ''}`}
              style={{ left: def.cardLeft, top: def.cardTop }}
              data-testid={`bone-card-${def.id}`}
              onMouseEnter={() => setHoveredId(def.id)}
              onMouseLeave={() => setHoveredId((prev) => (prev === def.id ? null : prev))}
            >
              <span className="bone-toggle-title">{t(def.i18nKey)}</span>
              <div className="bone-toggle-footer">
                <span className={`bone-status-dot${checked ? ' active' : ''}`} />
                <PicoSwitch
                  size="small"
                  checked={checked}
                  aria-label={t(def.i18nKey)}
                  onChange={(nextChecked) => onToggleBones(def.bones, nextChecked)}
                />
              </div>
            </div>
          );
        })}

        <div className="bones-footer-bar">
          <span>
            {isUltra ? t('overlay.deviceSilhouetteUltra') : t('overlay.deviceSilhouetteStandard')}
          </span>
          <span>·</span>
          <span data-testid="bones-active-count">
            {t('overlay.enabledCount', { active: activeCount, total: allKeys.length })}
          </span>
        </div>
      </div>
    </>
  );
}
