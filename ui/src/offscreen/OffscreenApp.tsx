import { useEffect, useRef, useState, type ReactElement } from 'react';
import { useTranslation } from 'react-i18next';
import {
  getApis,
  OFFSCREEN_LISTENER_CHANNELS,
  type BoneKey,
  type BoneSettingsState,
  type ControllerPose,
  type OverlayTabId,
} from '../bridge/apis';
import { BrandLogoIcon } from '../components/Icons';
import {
  areControllerPosesEqual,
  createDefaultBoneSettings,
  ZERO_CONTROLLER_POSE,
} from '../domain/settings';
import { applyAppLanguage } from '../i18n';
import { BoneSettingsView } from './BoneSettingsView';
import { ControllerPoseView } from './ControllerPoseView';

export function OffscreenApp(): ReactElement {
  const { t } = useTranslation();
  const apis = getApis();

  const [activeTab, setActiveTab] = useState<OverlayTabId>('controller');
  const [swiftEnabled, setSwiftEnabled] = useState(true);
  const [deviceName, setDeviceName] = useState('PICO 4 ULTRA');
  const [pose, setPose] = useState<ControllerPose>({ ...ZERO_CONTROLLER_POSE });
  const [bones, setBones] = useState<BoneSettingsState>(() => createDefaultBoneSettings());

  const poseRef = useRef(pose);
  const boneDebounceTimersRef = useRef<Map<string, number>>(new Map());
  poseRef.current = pose;

  // Subscribe to ALL 6 Offscreen VR Overlay listeners (WP-9 §2.4B)
  useEffect(() => {
    let mounted = true;
    const bridge = getApis();
    const boneTimers = boneDebounceTimersRef.current;

    bridge.ipcRendererOn('update-controller-pose', (mainPose) => {
      // WP-9 §4.8 sync protocol: compare 6 numeric axes (key-order independent!)
      if (!areControllerPosesEqual(mainPose, poseRef.current)) {
        bridge.updateDevicePose(poseRef.current);
      }
    });
    bridge.ipcRendererOn('set-controller-pose-state', (incomingPose) => {
      poseRef.current = incomingPose;
      setPose(incomingPose);
    });
    bridge.ipcRendererOn('set-bone-settings-state', (incomingBones) => {
      setBones(incomingBones);
    });
    bridge.ipcRendererOn('set-device-name-state', (name) => {
      setDeviceName(name);
    });
    bridge.ipcRendererOn('set-swift-tab-state', (enabled) => {
      setSwiftEnabled(enabled);
      if (!enabled) {
        setActiveTab('controller');
      }
    });
    bridge.ipcRendererOn('change-language', (locale) => {
      void applyAppLanguage(locale);
    });

    void bridge
      .getLanguage()
      .then((locale) => {
        if (mounted) {
          void applyAppLanguage(locale);
        }
      })
      .catch(() => undefined);
    bridge.getBoneSettingsState();

    return () => {
      mounted = false;
      for (const timerId of boneTimers.values()) {
        window.clearTimeout(timerId);
      }
      boneTimers.clear();
      for (const ch of OFFSCREEN_LISTENER_CHANNELS) {
        bridge.removeIpcListeners(ch);
      }
    };
  }, []);

  const handleTabSwitch = (next: OverlayTabId): void => {
    if (next === activeTab) {
      return;
    }
    if (activeTab === 'controller') {
      apis.trackLeaveControllerSettingsEvent();
    } else {
      apis.trackLeaveTrackerSettingsEvent();
    }
    setActiveTab(next);
    apis.setCurrentOverlayPage(next);
    if (next === 'swift') {
      apis.getBoneSettingsState();
      apis.trackEnterTrackerSettingsEvent();
    } else {
      apis.trackEnterControllerSettingsEvent();
    }
  };

  const handleChangePose = (
    nextPose: ControllerPose,
    axis?: keyof ControllerPose,
    source?: 'click_button' | 'position_bar',
  ): void => {
    const prev = poseRef.current;
    poseRef.current = nextPose;
    setPose(nextPose);
    apis.updateDevicePose(nextPose);
    if (axis && source) {
      apis.trackChangeControllerSettingsEvent(axis, nextPose[axis], prev[axis], source);
    }
  };

  const handleToggleBones = (keys: readonly BoneKey[], enabled: boolean): void => {
    setBones((prev) => {
      const updated = { ...prev };
      for (const k of keys) {
        updated[k] = enabled ? 1 : 0;
      }
      return updated;
    });
    // WP-9 §4.8: per-card debounced 500ms updateBoneSettings (never clobbers sibling bone cards)
    const timerKey = keys.join(',');
    const existing = boneDebounceTimersRef.current.get(timerKey);
    if (existing !== undefined) {
      window.clearTimeout(existing);
    }
    const timerId = window.setTimeout(() => {
      boneDebounceTimersRef.current.delete(timerKey);
      apis.updateBoneSettings(keys, enabled);
    }, 500);
    boneDebounceTimersRef.current.set(timerKey, timerId);
  };

  return (
    <div className="overlay-shell">
      <aside className="overlay-sidebar">
        <div className="overlay-brand">
          <BrandLogoIcon size={26} />
          <span>{t('overlay.brandTitle')}</span>
        </div>

        <button
          type="button"
          className={`overlay-tab-btn${activeTab === 'controller' ? ' active' : ''}`}
          onClick={() => handleTabSwitch('controller')}
        >
          <span>{t('overlay.tabController')}</span>
        </button>

        <button
          type="button"
          className={`overlay-tab-btn${activeTab === 'swift' ? ' active' : ''}`}
          disabled={!swiftEnabled}
          onClick={() => handleTabSwitch('swift')}
        >
          <span>{t('overlay.tabSwift')}</span>
        </button>
      </aside>

      <main className="overlay-content">
        {activeTab === 'controller' ? (
          <ControllerPoseView
            pose={pose}
            onChangePose={handleChangePose}
            onResetPose={() => apis.trackResetControllerSettingsEvent()}
          />
        ) : (
          <BoneSettingsView
            bones={bones}
            deviceName={deviceName}
            onToggleBones={handleToggleBones}
          />
        )}
      </main>
    </div>
  );
}
