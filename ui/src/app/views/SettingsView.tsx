import { Switch } from '@douyinfe/semi-ui';
import { useEffect, useRef, useState, type ReactElement } from 'react';
import { useTranslation } from 'react-i18next';
import type {
  CodecDropdownId,
  ColorMode,
  FaceTrackingDropdownId,
  PlatformType,
  ResolutionPresetId,
  SettingMutationValue,
  Settings,
  SettingsSection,
  SettingsTabId,
  SteamVrStreamingConfigSnapshot,
  VstChromaKeyConfig,
  XrRuntimeType,
} from '../../bridge/contract';
import {
  codecDropdownToStored,
  colorsClose,
  doesSteamVrConfigDiffer,
  evaluateBitrateGuard,
  getAudioOutputOptions,
  getCodecDropdownId,
  getMaxBitrateMbps,
  getResolutionPreset,
  HIGH_BITRATE_WARNING_THRESHOLD_MBPS,
  isExtendedAvcBitrateActive,
  isSettingsDirty,
  MIN_BITRATE_MBPS,
  REFRESH_RATE_OPTIONS,
  RESOLUTION_PRESETS,
  SUPPORTED_LOCALES,
  ULTRA_BITRATE_COUNTDOWN_SECONDS,
  VST_COLOR_PRESETS,
  vstSimilarityToTolerance,
  vstSmoothnessToSmooth,
  vstSmoothToSmoothness,
  vstToleranceToSimilarity,
} from '../../domain/settings';
import { VstColorPickerModal } from '../components/VstColorPickerModal';

export interface SettingsViewProps {
  platform: PlatformType;
  settings: Settings;
  activeTab: SettingsTabId;
  appVersion: string;
  hasUpdate: boolean;
  av1Supported: boolean;
  hevc10Supported: boolean;
  ftEnabled: boolean;
  dpvrVisible: boolean;
  dpvrControlsEnabled: boolean;
  steamvrRunning: boolean;
  steamvrConfig: SteamVrStreamingConfigSnapshot | null;
  onTabChange: (tab: SettingsTabId) => void;
  onMutateSetting: (
    section: SettingsSection,
    keyPath: readonly string[],
    value: SettingMutationValue,
    mode: 'immediate' | 'debounce' | 'throttle',
  ) => void;
  onResetScope: (scope: 'game' | 'audio') => void;
  onRestartSteamVR: () => void;
  onCheckUpdate: () => void;
  onUpdateXrRuntime: (runtime: XrRuntimeType) => Promise<boolean>;
}

export function SettingsView(props: SettingsViewProps): ReactElement {
  const { t } = useTranslation();
  const { settings } = props;

  // Modals
  const [pendingResModal, setPendingResModal] = useState<ResolutionPresetId | null>(null);
  const [bitrateHintVisible, setBitrateHintVisible] = useState(false);
  const [ultraBitrateVisible, setUltraBitrateVisible] = useState(false);
  const [ultraCountdown, setUltraCountdown] = useState(ULTRA_BITRATE_COUNTDOWN_SECONDS);
  const [resetModalScope, setResetModalScope] = useState<'game' | 'audio' | null>(null);
  const [devConfirmVisible, setDevConfirmVisible] = useState(false);
  const [xrFailVisible, setXrFailVisible] = useState(false);
  const [vstPickerOpen, setVstPickerOpen] = useState(false);

  // One-time per-session bitrate guard tracking (WP-9 §3.3)
  const shownHintRef = useRef(false);
  const shownWarningRef = useRef(false);
  const bitrateGuardTimerRef = useRef<number | null>(null);

  useEffect(() => {
    return () => {
      if (bitrateGuardTimerRef.current !== null) {
        window.clearTimeout(bitrateGuardTimerRef.current);
      }
    };
  }, []);

  useEffect(() => {
    if (!ultraBitrateVisible) {
      setUltraCountdown(ULTRA_BITRATE_COUNTDOWN_SECONDS);
      return;
    }
    setUltraCountdown(ULTRA_BITRATE_COUNTDOWN_SECONDS);
    const interval = window.setInterval(() => {
      setUltraCountdown((prev) => {
        if (prev <= 1) {
          window.clearInterval(interval);
          return 0;
        }
        return prev - 1;
      });
    }, 1000);
    return () => {
      window.clearInterval(interval);
    };
  }, [ultraBitrateVisible]);

  // All 5 tabs enabled on Linux & Win32; macOS shows 3 (WP-9 §1.3)
  const visibleTabs: readonly SettingsTabId[] =
    props.platform === 'darwin'
      ? (['desktop', 'audio', 'general'] as const)
      : (['desktop', 'game', 'audio', 'general', 'lab'] as const);

  const currentPreset = getResolutionPreset(settings.game.resolution);
  const currentCodecId = getCodecDropdownId(settings.game.codec, settings.game.bitDepth);
  const currentBitrate = settings.game.bitrate[settings.game.resolution];
  const maxBitrate = getMaxBitrateMbps(settings.game.codec, settings.game.resolution);
  const extendedAvc = isExtendedAvcBitrateActive(settings.game.codec, settings.game.resolution);
  const dpvrLocked = settings.lab.dpvrMode;

  const gameDirty = isSettingsDirty(settings, 'game', props.platform);
  const audioDirty = isSettingsDirty(settings, 'audio', props.platform);
  const showRestartBanner =
    props.steamvrRunning &&
    props.steamvrConfig !== null &&
    doesSteamVrConfigDiffer(settings.game, props.steamvrConfig);

  const faceTrackingValue: FaceTrackingDropdownId =
    settings.lab.faceTrackingMode === 1 && settings.lab.faceTrackingTransferProtocol === 2
      ? 3
      : settings.lab.faceTrackingMode;

  const audioOutputs = getAudioOutputOptions(props.platform);

  const handleResolutionSelect = (nextId: ResolutionPresetId): void => {
    const preset = getResolutionPreset(nextId);
    if (preset.requiresRiskModal) {
      setPendingResModal(nextId);
      return;
    }
    props.onMutateSetting('game', ['resolution'], nextId, 'immediate');
  };

  const handleBitrateChange = (value: number): void => {
    props.onMutateSetting('game', ['bitrate', settings.game.resolution], value, 'debounce');

    if (bitrateGuardTimerRef.current !== null) {
      window.clearTimeout(bitrateGuardTimerRef.current);
    }
    const decision = evaluateBitrateGuard(settings.game.codec, settings.game.resolution, value);
    if (decision === 'warning' && !shownWarningRef.current) {
      shownWarningRef.current = true;
      setUltraBitrateVisible(true);
    } else if (decision === 'hint' && !shownHintRef.current) {
      bitrateGuardTimerRef.current = window.setTimeout(() => {
        shownHintRef.current = true;
        setBitrateHintVisible(true);
      }, 500);
    }
  };

  const handleCodecSelect = (dropdownId: CodecDropdownId): void => {
    const [codec, bitDepth] = codecDropdownToStored(dropdownId);
    props.onMutateSetting('game', ['codec', 'bitDepth'], [codec, bitDepth], 'immediate');
  };

  const handleColorModeChange = (mode: ColorMode): void => {
    // WP-9 §3.4: Selecting "none" also sets game.gamma = 1.11
    if (mode === 'none') {
      props.onMutateSetting('game', ['colorMode', 'gamma'], ['none', 1.11], 'immediate');
    } else {
      props.onMutateSetting('game', ['colorMode'], mode, 'immediate');
    }
  };

  const handleFaceTrackingSelect = (value: FaceTrackingDropdownId): void => {
    const pair: readonly [0 | 1 | 4, 0 | 2] =
      value === 3 ? [1, 2] : value === 4 ? [4, 0] : value === 1 ? [1, 0] : [0, 0];
    props.onMutateSetting(
      'lab',
      ['faceTrackingMode', 'faceTrackingTransferProtocol'],
      pair,
      'debounce',
    );
  };

  const handleVstPatch = (patch: Partial<VstChromaKeyConfig>): void => {
    const next: VstChromaKeyConfig = {
      ...settings.lab.vstChromaKey,
      ...patch,
    };
    props.onMutateSetting('lab', ['vstChromaKey'], next, 'throttle');
  };

  const handleRuntimeSelect = async (runtime: XrRuntimeType): Promise<void> => {
    const ok = await props.onUpdateXrRuntime(runtime);
    if (!ok) {
      setXrFailVisible(true);
    }
  };

  const handleDeveloperToggle = (enabled: boolean): void => {
    if (enabled) {
      setDevConfirmVisible(true);
    } else {
      props.onMutateSetting('lab', ['developerMode'], false, 'immediate');
    }
  };

  return (
    <div className="settings-shell">
      {/* Segmented Top Pill Bar */}
      <div className="settings-tabs-header">
        <div className="settings-pill-track" role="tablist">
          {visibleTabs.map((tab) => (
            <button
              key={tab}
              type="button"
              role="tab"
              aria-selected={props.activeTab === tab}
              className={`settings-tab-btn${props.activeTab === tab ? ' active' : ''}`}
              onClick={() => props.onTabChange(tab)}
            >
              <span>{t(`settings.tabs.${tab}`)}</span>
              {tab === 'general' && props.hasUpdate ? <span className="nav-update-dot" /> : null}
            </button>
          ))}
        </div>
      </div>

      {/* Active Tab Content */}
      <div className="settings-scroll-body">
        {/* ================= DESKTOP TAB ================= */}
        {props.activeTab === 'desktop' ? (
          <div className="settings-group">
            <div className="setting-row setting-row-column">
              <div className="setting-slider-head">
                <div className="setting-info">
                  <label htmlFor="desktop-sharpen-range" className="setting-label">
                    {t('settings.desktopSharpen')}
                  </label>
                  <span className="setting-desc">{t('settings.desktopSharpenDesc')}</span>
                </div>
                <span className="setting-value-pill">{settings.desktop.sharpenRate}%</span>
              </div>
              <input
                id="desktop-sharpen-range"
                type="range"
                min={0}
                max={100}
                step={1}
                value={settings.desktop.sharpenRate}
                className="native-range"
                onChange={(e) =>
                  props.onMutateSetting(
                    'desktop',
                    ['sharpenRate'],
                    Number(e.target.value),
                    'debounce',
                  )
                }
              />
            </div>

            <div className="setting-row setting-row-column">
              <div className="setting-slider-head">
                <div className="setting-info">
                  <label htmlFor="desktop-mipmap-range" className="setting-label">
                    {t('settings.mipmapBias')}
                  </label>
                  <span className="setting-desc">{t('settings.mipmapBiasDesc')}</span>
                </div>
                <span className="setting-value-pill">{settings.desktop.mipmapBias.toFixed(2)}</span>
              </div>
              <input
                id="desktop-mipmap-range"
                type="range"
                min={-1}
                max={0.5}
                step={0.01}
                value={settings.desktop.mipmapBias}
                className="native-range"
                onChange={(e) =>
                  props.onMutateSetting(
                    'desktop',
                    ['mipmapBias'],
                    Number(e.target.value),
                    'debounce',
                  )
                }
              />
              <div className="slider-marks-row">
                <span>-1.00</span>
                <span>{t('settings.recommendedMark', { val: '-0.25' })}</span>
                <span>0.50</span>
              </div>
            </div>

            <div className="setting-row">
              <div className="setting-info">
                <span className="setting-label">{t('settings.clipboardSync')}</span>
                <span className="setting-desc">{t('settings.clipboardSyncDesc')}</span>
              </div>
              <Switch
                checked={settings.desktop.clipboard}
                aria-label={t('settings.clipboardSync')}
                onChange={(checked) =>
                  props.onMutateSetting('desktop', ['clipboard'], checked, 'debounce')
                }
              />
            </div>

            {/* Screen Privacy Mode enabled on Linux! */}
            <div className="setting-row">
              <div className="setting-info">
                <span className="setting-label">{t('connected.privacyMode')}</span>
                <span className="setting-desc">{t('connected.privacyModeDesc')}</span>
              </div>
              <Switch
                checked={settings.desktop.privacyMode}
                aria-label={t('connected.privacyMode')}
                onChange={(checked) =>
                  props.onMutateSetting('desktop', ['privacyMode'], checked, 'debounce')
                }
              />
            </div>
          </div>
        ) : null}

        {/* ================= GAME TAB ================= */}
        {props.activeTab === 'game' ? (
          <>
            {showRestartBanner ? (
              <div className="service-banner offline" style={{ marginBottom: 14 }}>
                <span>{t('settings.restartSteamvrNotice')}</span>
                <button
                  type="button"
                  className="primary-pill-btn"
                  style={{ height: 30, fontSize: 12 }}
                  onClick={props.onRestartSteamVR}
                >
                  {t('settings.restartSteamvrBtn')}
                </button>
              </div>
            ) : null}

            {dpvrLocked ? (
              <div className="service-banner offline" style={{ marginBottom: 14 }}>
                <span>{t('settings.dpvrLockNotice')}</span>
              </div>
            ) : null}

            <div className={`settings-group${dpvrLocked ? ' locked' : ''}`}>
              {/* Resolution Preset (All 8 tiers: smooth 1728 .. legendplus 5184) */}
              <div className="setting-row">
                <div className="setting-info">
                  <label htmlFor="game-resolution-select" className="setting-label">
                    {t('settings.resolution')}
                  </label>
                  <span className="setting-desc">
                    {t('settings.perEyePx', { px: currentPreset.perEyeWidth })} ·{' '}
                    {t('settings.recommendedGpu', { gpu: currentPreset.recommendedGpu })}
                  </span>
                </div>
                <select
                  id="game-resolution-select"
                  className="native-select"
                  disabled={dpvrLocked}
                  value={settings.game.resolution}
                  onChange={(e) => handleResolutionSelect(e.target.value as ResolutionPresetId)}
                >
                  {RESOLUTION_PRESETS.map((preset) => (
                    <option key={preset.id} value={preset.id}>
                      {t(`settings.presets.${preset.id}`)} ({preset.perEyeWidth}px)
                    </option>
                  ))}
                </select>
              </div>

              {/* Codec Selector (AVC / HEVC / HEVC 10-bit / AV1) */}
              <div className="setting-row">
                <div className="setting-info">
                  <label htmlFor="game-codec-select" className="setting-label">
                    {t('settings.codec')}
                  </label>
                  <span className="setting-desc">{t('settings.codecDesc')}</span>
                </div>
                <select
                  id="game-codec-select"
                  className="native-select"
                  disabled={dpvrLocked}
                  value={currentCodecId}
                  onChange={(e) => handleCodecSelect(e.target.value as CodecDropdownId)}
                >
                  <option value="avc">{t('settings.codecOptions.avc')}</option>
                  <option value="hevc">{t('settings.codecOptions.hevc')}</option>
                  <option value="hevc10" disabled={!props.hevc10Supported}>
                    {t('settings.codecOptions.hevc10')}
                    {!props.hevc10Supported ? ` (${t('settings.codecUnsupported')})` : ''}
                  </option>
                  <option value="av1" disabled={!props.av1Supported}>
                    {t('settings.codecOptions.av1')}
                    {!props.av1Supported ? ` (${t('settings.codecUnsupported')})` : ''}
                  </option>
                </select>
              </div>

              {/* Bitrate Slider (20-1000 Mbps AVC HD+ / 20-600 Mbps others) */}
              <div className="setting-row setting-row-column">
                <div className="setting-slider-head">
                  <div className="setting-info">
                    <label htmlFor="game-bitrate-range" className="setting-label">
                      {t('settings.bitrate')}
                    </label>
                    <span className="setting-desc">{t('settings.bitrateDesc')}</span>
                  </div>
                  <span className="setting-value-pill" data-testid="bitrate-value">
                    {currentBitrate} Mbps
                  </span>
                </div>
                <input
                  id="game-bitrate-range"
                  type="range"
                  min={MIN_BITRATE_MBPS}
                  max={maxBitrate}
                  step={1}
                  disabled={dpvrLocked}
                  value={currentBitrate}
                  className="native-range"
                  onChange={(e) => handleBitrateChange(Number(e.target.value))}
                />
                <div className="slider-marks-row">
                  <span>{MIN_BITRATE_MBPS} Mbps</span>
                  <span>
                    {t('settings.recommendedMark', {
                      val: `${currentPreset.recommendedBitrateMbps} Mbps`,
                    })}
                  </span>
                  {extendedAvc ? <span>{HIGH_BITRATE_WARNING_THRESHOLD_MBPS} Mbps</span> : null}
                  <span>{maxBitrate} Mbps</span>
                </div>
              </div>

              {/* Refresh Rate (72 / 90 / 120 Hz) */}
              <div className="setting-row">
                <div className="setting-info">
                  <label htmlFor="game-refresh-select" className="setting-label">
                    {t('settings.refreshRate')}
                  </label>
                  <span className="setting-desc">{t('settings.refreshRateDesc')}</span>
                </div>
                <select
                  id="game-refresh-select"
                  className="native-select"
                  disabled={dpvrLocked}
                  value={settings.game.refreshRate}
                  onChange={(e) =>
                    props.onMutateSetting(
                      'game',
                      ['refreshRate'],
                      Number(e.target.value),
                      'immediate',
                    )
                  }
                >
                  {REFRESH_RATE_OPTIONS.map((hz) => (
                    <option key={hz} value={hz}>
                      {hz} Hz
                    </option>
                  ))}
                </select>
              </div>

              {/* Frame Interpolation (ASW / SSW) */}
              <div className="setting-row">
                <div className="setting-info">
                  <span className="setting-label">{t('settings.asw')}</span>
                  <span className="setting-desc">{t('settings.aswDesc')}</span>
                </div>
                <Switch
                  checked={settings.game.asw}
                  disabled={dpvrLocked}
                  aria-label={t('settings.asw')}
                  onChange={(checked) =>
                    props.onMutateSetting('game', ['asw'], checked, 'immediate')
                  }
                />
              </div>

              {/* Color Enhancement */}
              <div className="setting-row">
                <div className="setting-info">
                  <label htmlFor="game-color-select" className="setting-label">
                    {t('settings.colorMode')}
                  </label>
                  <span className="setting-desc">{t('settings.colorModeDesc')}</span>
                </div>
                <select
                  id="game-color-select"
                  className="native-select"
                  disabled={dpvrLocked}
                  value={settings.game.colorMode}
                  onChange={(e) => handleColorModeChange(e.target.value as ColorMode)}
                >
                  <option value="none">{t('settings.colorModes.none')}</option>
                  <option value="default">{t('settings.colorModes.default')}</option>
                  <option value="rec2020">{t('settings.colorModes.rec2020')}</option>
                  <option value="hsv1_4">{t('settings.colorModes.hsv1_4')}</option>
                </select>
              </div>

              {/* Frame Buffer */}
              <div className="setting-row">
                <div className="setting-info">
                  <span className="setting-label">{t('settings.frameBuffer')}</span>
                  <span className="setting-desc">{t('settings.frameBufferDesc')}</span>
                </div>
                <Switch
                  checked={settings.game.frameBuffer}
                  disabled={dpvrLocked}
                  aria-label={t('settings.frameBuffer')}
                  onChange={(checked) =>
                    props.onMutateSetting('game', ['frameBuffer'], checked, 'immediate')
                  }
                />
              </div>

              {/* Image Sharpening */}
              <div className="setting-row setting-row-column">
                <div className="setting-slider-head">
                  <div className="setting-info">
                    <label htmlFor="game-sharpen-range" className="setting-label">
                      {t('settings.sharpenRate')}
                    </label>
                    <span className="setting-desc">{t('settings.sharpenRateDesc')}</span>
                  </div>
                  <span className="setting-value-pill">{settings.game.sharpenRate}%</span>
                </div>
                <input
                  id="game-sharpen-range"
                  type="range"
                  min={0}
                  max={100}
                  step={1}
                  disabled={dpvrLocked}
                  value={settings.game.sharpenRate}
                  className="native-range"
                  onChange={(e) =>
                    props.onMutateSetting(
                      'game',
                      ['sharpenRate'],
                      Number(e.target.value),
                      'debounce',
                    )
                  }
                />
              </div>

              {/* Super Resolution */}
              <div className="setting-row">
                <div className="setting-info">
                  <span className="setting-label">{t('settings.superResolution')}</span>
                  <span className="setting-desc">{t('settings.superResolutionDesc')}</span>
                </div>
                <Switch
                  checked={settings.game.superResolution}
                  disabled={dpvrLocked}
                  aria-label={t('settings.superResolution')}
                  onChange={(checked) =>
                    props.onMutateSetting('game', ['superResolution'], checked, 'immediate')
                  }
                />
              </div>

              {/* Gamma */}
              <div className="setting-row setting-row-column">
                <div className="setting-slider-head">
                  <div className="setting-info">
                    <label htmlFor="game-gamma-range" className="setting-label">
                      {t('settings.gamma')}
                    </label>
                    <span className="setting-desc">{t('settings.gammaDesc')}</span>
                  </div>
                  <span className="setting-value-pill">{settings.game.gamma.toFixed(2)}</span>
                </div>
                <input
                  id="game-gamma-range"
                  type="range"
                  min={0.5}
                  max={1.5}
                  step={0.01}
                  disabled={dpvrLocked}
                  value={settings.game.gamma}
                  className="native-range"
                  onChange={(e) =>
                    props.onMutateSetting('game', ['gamma'], Number(e.target.value), 'debounce')
                  }
                />
              </div>

              {/* VST Chroma Key Passthrough (WP-9 §3.8) */}
              <div className="setting-row setting-row-column">
                <div
                  style={{ display: 'flex', alignItems: 'center', justifyContent: 'space-between' }}
                >
                  <div className="setting-info">
                    <span className="setting-label">{t('settings.vstTitle')}</span>
                    <span className="setting-desc">{t('settings.vstDesc')}</span>
                  </div>
                  <Switch
                    checked={settings.lab.vstChromaKey.enabled}
                    disabled={dpvrLocked}
                    aria-label={t('settings.vstTitle')}
                    onChange={(checked) => handleVstPatch({ enabled: checked })}
                  />
                </div>
                {settings.lab.vstChromaKey.enabled ? (
                  <div style={{ display: 'flex', flexDirection: 'column', gap: 10, paddingTop: 6 }}>
                    <div
                      style={{
                        display: 'flex',
                        alignItems: 'center',
                        justifyContent: 'space-between',
                        gap: 10,
                      }}
                    >
                      <span style={{ fontSize: 12, color: 'var(--text-secondary)' }}>
                        {t('settings.vstKeyColor')}
                      </span>
                      <div className="vst-swatch-row">
                        {VST_COLOR_PRESETS.map((preset) => (
                          <button
                            key={preset.hex}
                            type="button"
                            aria-label={preset.hex}
                            className={`vst-swatch-btn${
                              colorsClose(settings.lab.vstChromaKey.keyColor, preset.rgb)
                                ? ' selected'
                                : ''
                            }`}
                            style={{ backgroundColor: preset.hex }}
                            onClick={() => handleVstPatch({ keyColor: preset.rgb })}
                          />
                        ))}
                        <button
                          type="button"
                          className="secondary-pill-btn"
                          style={{ height: 28, fontSize: 12, padding: '0 10px' }}
                          onClick={() => setVstPickerOpen(true)}
                        >
                          {t('settings.vstCustomColor')}
                        </button>
                      </div>
                    </div>

                    <label
                      style={{ fontSize: 12, display: 'flex', flexDirection: 'column', gap: 4 }}
                    >
                      <span>
                        {t('settings.vstTolerance')}:{' '}
                        {vstSimilarityToTolerance(settings.lab.vstChromaKey.similarity)}
                      </span>
                      <input
                        type="range"
                        min={0}
                        max={100}
                        step={1}
                        className="native-range"
                        value={vstSimilarityToTolerance(settings.lab.vstChromaKey.similarity)}
                        onChange={(e) =>
                          handleVstPatch({
                            similarity: vstToleranceToSimilarity(Number(e.target.value)),
                          })
                        }
                      />
                    </label>

                    <label
                      style={{ fontSize: 12, display: 'flex', flexDirection: 'column', gap: 4 }}
                    >
                      <span>
                        {t('settings.vstSmoothness')}:{' '}
                        {vstSmoothnessToSmooth(settings.lab.vstChromaKey.smoothness)}
                      </span>
                      <input
                        type="range"
                        min={0}
                        max={100}
                        step={1}
                        className="native-range"
                        value={vstSmoothnessToSmooth(settings.lab.vstChromaKey.smoothness)}
                        onChange={(e) =>
                          handleVstPatch(vstSmoothToSmoothness(Number(e.target.value)))
                        }
                      />
                    </label>
                  </div>
                ) : null}
              </div>
            </div>

            {/* Non-DPVR-locked Game Tracking & Controller Group */}
            <div className="settings-group">
              <div className="setting-row">
                <div className="setting-info">
                  <span className="setting-label">{t('settings.handTracking')}</span>
                  <span className="setting-desc">{t('settings.handTrackingDesc')}</span>
                </div>
                <Switch
                  checked={settings.game.handTracking}
                  aria-label={t('settings.handTracking')}
                  onChange={(checked) =>
                    props.onMutateSetting('game', ['handTracking'], checked, 'immediate')
                  }
                />
              </div>

              <div className={`setting-row${!props.ftEnabled ? ' setting-row-disabled' : ''}`}>
                <div className="setting-info">
                  <label htmlFor="game-ft-select" className="setting-label">
                    {t('settings.faceTracking')}
                  </label>
                  <span className="setting-desc">{t('settings.faceTrackingDesc')}</span>
                </div>
                <select
                  id="game-ft-select"
                  className="native-select"
                  disabled={!props.ftEnabled}
                  value={faceTrackingValue}
                  onChange={(e) =>
                    handleFaceTrackingSelect(Number(e.target.value) as FaceTrackingDropdownId)
                  }
                >
                  <option value={0}>{t('settings.faceTrackingModes.0')}</option>
                  <option value={1}>{t('settings.faceTrackingModes.1')}</option>
                  <option value={4}>{t('settings.faceTrackingModes.4')}</option>
                  <option value={3}>{t('settings.faceTrackingModes.3')}</option>
                </select>
              </div>

              <div className="setting-row setting-row-column">
                <div className="setting-slider-head">
                  <div className="setting-info">
                    <label htmlFor="lab-ctrl-sens-range" className="setting-label">
                      {t('settings.controllerSensitivity')}
                    </label>
                    <span className="setting-desc">{t('settings.controllerSensitivityDesc')}</span>
                  </div>
                  <span className="setting-value-pill">{settings.lab.controllerSensitivity}%</span>
                </div>
                <input
                  id="lab-ctrl-sens-range"
                  type="range"
                  min={0}
                  max={100}
                  step={1}
                  value={settings.lab.controllerSensitivity}
                  className="native-range"
                  onChange={(e) =>
                    props.onMutateSetting(
                      'lab',
                      ['controllerSensitivity'],
                      Number(e.target.value),
                      'debounce',
                    )
                  }
                />
              </div>
            </div>

            <div style={{ display: 'flex', justifyContent: 'flex-end' }}>
              <button
                type="button"
                className="secondary-pill-btn"
                data-testid="reset-game-btn"
                disabled={!gameDirty}
                onClick={() => setResetModalScope('game')}
              >
                {t('settings.resetDefaults')}
              </button>
            </div>
          </>
        ) : null}

        {/* ================= AUDIO TAB ================= */}
        {props.activeTab === 'audio' ? (
          <>
            <div className="settings-group">
              <div className="setting-row setting-row-column">
                <div
                  style={{ display: 'flex', alignItems: 'center', justifyContent: 'space-between' }}
                >
                  <div className="setting-info">
                    <span className="setting-label">{t('settings.micEnable')}</span>
                    <span className="setting-desc">{t('settings.micEnableDesc')}</span>
                  </div>
                  <Switch
                    checked={settings.audio.mic}
                    aria-label={t('settings.micEnable')}
                    onChange={(checked) =>
                      props.onMutateSetting('audio', ['mic'], checked, 'debounce')
                    }
                  />
                </div>
                <div className={!settings.audio.mic ? 'setting-row-disabled' : undefined}>
                  <div className="setting-slider-head" style={{ marginBottom: 4 }}>
                    <label htmlFor="audio-vol-range" className="setting-desc">
                      {t('settings.micVolume')}
                    </label>
                    <span className="setting-value-pill">{settings.audio.volume}%</span>
                  </div>
                  <input
                    id="audio-vol-range"
                    type="range"
                    min={0}
                    max={100}
                    step={1}
                    disabled={!settings.audio.mic}
                    value={settings.audio.volume}
                    className="native-range"
                    onChange={(e) =>
                      props.onMutateSetting('audio', ['volume'], Number(e.target.value), 'debounce')
                    }
                  />
                </div>
              </div>

              <div className={`setting-row${!settings.audio.mic ? ' setting-row-disabled' : ''}`}>
                <div className="setting-info">
                  <span className="setting-label">{t('settings.micDenoise')}</span>
                  <span className="setting-desc">{t('settings.micDenoiseDesc')}</span>
                </div>
                <Switch
                  checked={settings.audio.micDenoise}
                  disabled={!settings.audio.mic}
                  aria-label={t('settings.micDenoise')}
                  onChange={(checked) =>
                    props.onMutateSetting('audio', ['micDenoise'], checked, 'debounce')
                  }
                />
              </div>

              <div className="setting-row">
                <div className="setting-info">
                  <span className="setting-label">{t('settings.changeDefaultMic')}</span>
                  <span className="setting-desc">{t('settings.changeDefaultMicDesc')}</span>
                </div>
                <Switch
                  checked={settings.audio.changeDefaultMic}
                  aria-label={t('settings.changeDefaultMic')}
                  onChange={(checked) =>
                    props.onMutateSetting('audio', ['changeDefaultMic'], checked, 'debounce')
                  }
                />
              </div>

              <div className="setting-row">
                <div className="setting-info">
                  <span className="setting-label">{t('settings.spatialAudio')}</span>
                  <span className="setting-desc">{t('settings.spatialAudioDesc')}</span>
                </div>
                <Switch
                  checked={settings.audio.desktopSpatialAudioEnabled}
                  aria-label={t('settings.spatialAudio')}
                  onChange={(checked) =>
                    props.onMutateSetting(
                      'audio',
                      ['desktopSpatialAudioEnabled'],
                      checked,
                      'debounce',
                    )
                  }
                />
              </div>

              <div className="setting-row">
                <div className="setting-info">
                  <label htmlFor="audio-output-select" className="setting-label">
                    {t('settings.audioOutput')}
                  </label>
                  <span className="setting-desc">{t('settings.audioOutputDesc')}</span>
                </div>
                <select
                  id="audio-output-select"
                  className="native-select"
                  value={settings.audio.output}
                  onChange={(e) =>
                    props.onMutateSetting('audio', ['output'], e.target.value, 'debounce')
                  }
                >
                  {audioOutputs.map((mode) => (
                    <option key={mode} value={mode}>
                      {t(`settings.audioOutputs.${mode}`)}
                    </option>
                  ))}
                </select>
              </div>
            </div>

            <div style={{ display: 'flex', justifyContent: 'flex-end' }}>
              <button
                type="button"
                className="secondary-pill-btn"
                data-testid="reset-audio-btn"
                disabled={!audioDirty}
                onClick={() => setResetModalScope('audio')}
              >
                {t('settings.resetDefaults')}
              </button>
            </div>
          </>
        ) : null}

        {/* ================= GENERAL TAB ================= */}
        {props.activeTab === 'general' ? (
          <div className="settings-group">
            {/* Auto Bitrate (ABR) — rendered first in General tab per WP-9 §3.7 */}
            <div className="setting-row">
              <div className="setting-info">
                <span className="setting-label">{t('settings.autoBitrate')}</span>
                <span className="setting-desc">{t('settings.autoBitrateDesc')}</span>
              </div>
              <Switch
                checked={settings.game.autoBitrate}
                aria-label={t('settings.autoBitrate')}
                onChange={(checked) =>
                  props.onMutateSetting('game', ['autoBitrate'], checked, 'immediate')
                }
              />
            </div>

            <div className="setting-row">
              <div className="setting-info">
                <span className="setting-label">{t('settings.confirmWirelessConnect')}</span>
                <span className="setting-desc">{t('settings.confirmWirelessConnectDesc')}</span>
              </div>
              <Switch
                checked={settings.general.confirmWirelessConnect}
                aria-label={t('settings.confirmWirelessConnect')}
                onChange={(checked) =>
                  props.onMutateSetting('general', ['confirmWirelessConnect'], checked, 'immediate')
                }
              />
            </div>

            <div className="setting-row">
              <div className="setting-info">
                <span className="setting-label">{t('settings.autoKmReverseControl')}</span>
                <span className="setting-desc">{t('settings.autoKmReverseControlDesc')}</span>
              </div>
              <Switch
                checked={settings.general.autoKmReverseControl}
                aria-label={t('settings.autoKmReverseControl')}
                onChange={(checked) =>
                  props.onMutateSetting('general', ['autoKmReverseControl'], checked, 'immediate')
                }
              />
            </div>

            <div className="setting-row">
              <div className="setting-info">
                <span className="setting-label">{t('settings.loginItem')}</span>
                <span className="setting-desc">{t('settings.loginItemDesc')}</span>
              </div>
              <Switch
                checked={settings.general.loginItem}
                aria-label={t('settings.loginItem')}
                onChange={(checked) =>
                  props.onMutateSetting('general', ['loginItem'], checked, 'immediate')
                }
              />
            </div>

            <div className="setting-row">
              <div className="setting-info">
                <span className="setting-label">{t('settings.closeToTray')}</span>
                <span className="setting-desc">{t('settings.closeToTrayDesc')}</span>
              </div>
              <Switch
                checked={settings.general.closeToTray}
                aria-label={t('settings.closeToTray')}
                onChange={(checked) =>
                  props.onMutateSetting('general', ['closeToTray'], checked, 'immediate')
                }
              />
            </div>

            <div className="setting-row">
              <div className="setting-info">
                <label htmlFor="general-lang-select" className="setting-label">
                  {t('settings.language')}
                </label>
                <span className="setting-desc">{t('settings.languageDesc')}</span>
              </div>
              <select
                id="general-lang-select"
                className="native-select"
                value={settings.general.language}
                onChange={(e) =>
                  props.onMutateSetting('general', ['language'], e.target.value, 'immediate')
                }
              >
                {SUPPORTED_LOCALES.map((loc) => (
                  <option key={loc.code} value={loc.code}>
                    {loc.label}
                  </option>
                ))}
              </select>
            </div>

            <div className="setting-row">
              <div className="setting-info">
                <span className="setting-label">{t('settings.softwareVersion')}</span>
                <span className="setting-desc">
                  {t('brand.versionPrefix')}
                  {props.appVersion}
                </span>
              </div>
              <button type="button" className="secondary-pill-btn" onClick={props.onCheckUpdate}>
                {t('settings.checkUpdates')}
                {props.hasUpdate ? <span className="nav-update-dot" /> : null}
              </button>
            </div>
          </div>
        ) : null}

        {/* ================= LAB TAB ================= */}
        {props.activeTab === 'lab' ? (
          <>
            {props.dpvrVisible ? (
              <div className={`settings-group${!props.dpvrControlsEnabled ? ' locked' : ''}`}>
                <div className="setting-row">
                  <div className="setting-info">
                    <span className="setting-label">{t('settings.dpvrMode')}</span>
                    <span className="setting-desc">{t('settings.dpvrModeDesc')}</span>
                  </div>
                  <Switch
                    checked={settings.lab.dpvrMode}
                    disabled={!props.dpvrControlsEnabled}
                    aria-label={t('settings.dpvrMode')}
                    onChange={(checked) =>
                      props.onMutateSetting('lab', ['dpvrMode'], checked, 'immediate')
                    }
                  />
                </div>

                {settings.lab.dpvrMode ? (
                  <>
                    <div className="setting-row">
                      <div className="setting-info">
                        <label htmlFor="lab-dpvr-clarity" className="setting-label">
                          {t('settings.dpvrClarity')}
                        </label>
                      </div>
                      <select
                        id="lab-dpvr-clarity"
                        className="native-select"
                        disabled={!props.dpvrControlsEnabled}
                        value={settings.lab.dpvrClarityMode}
                        onChange={(e) =>
                          props.onMutateSetting(
                            'lab',
                            ['dpvrClarityMode'],
                            Number(e.target.value),
                            'immediate',
                          )
                        }
                      >
                        <option value={1}>{t('settings.dpvrClarity1')}</option>
                        <option value={2}>{t('settings.dpvrClarity2')}</option>
                        <option value={3}>{t('settings.dpvrClarity3')}</option>
                      </select>
                    </div>

                    <div className="setting-row">
                      <div className="setting-info">
                        <label htmlFor="lab-dpvr-color" className="setting-label">
                          {t('settings.dpvrColorMode')}
                        </label>
                      </div>
                      <select
                        id="lab-dpvr-color"
                        className="native-select"
                        disabled={!props.dpvrControlsEnabled}
                        value={settings.lab.dpvrColorMode}
                        onChange={(e) =>
                          props.onMutateSetting(
                            'lab',
                            ['dpvrColorMode'],
                            e.target.value,
                            'immediate',
                          )
                        }
                      >
                        <option value="none">{t('settings.colorModes.none')}</option>
                        <option value="default">{t('settings.colorModes.default')}</option>
                        <option value="rec2020">{t('settings.colorModes.rec2020')}</option>
                        <option value="hsv1_4">{t('settings.colorModes.hsv1_4')}</option>
                      </select>
                    </div>

                    <div className="setting-row setting-row-column">
                      <div className="setting-slider-head">
                        <label htmlFor="lab-dpvr-gamma" className="setting-label">
                          {t('settings.dpvrGamma')}
                        </label>
                        <span className="setting-value-pill">
                          {settings.lab.dpvrGamma.toFixed(2)}
                        </span>
                      </div>
                      <input
                        id="lab-dpvr-gamma"
                        type="range"
                        min={0.5}
                        max={1.5}
                        step={0.01}
                        disabled={!props.dpvrControlsEnabled}
                        value={settings.lab.dpvrGamma}
                        className="native-range"
                        onChange={(e) =>
                          props.onMutateSetting(
                            'lab',
                            ['dpvrGamma'],
                            Number(e.target.value),
                            'debounce',
                          )
                        }
                      />
                    </div>
                  </>
                ) : null}
              </div>
            ) : null}

            <div className="settings-group">
              <div className="setting-row">
                <div className="setting-info">
                  <label htmlFor="lab-runtime-select" className="setting-label">
                    {t('settings.xrRuntime')}
                  </label>
                  <span className="setting-desc">{t('settings.xrRuntimeDesc')}</span>
                </div>
                <select
                  id="lab-runtime-select"
                  className="native-select"
                  value={settings.lab.runtime}
                  onChange={(e) => {
                    void handleRuntimeSelect(e.target.value as XrRuntimeType);
                  }}
                >
                  <option value="steamxr">{t('settings.xrSteam')}</option>
                  <option value="openxr">{t('settings.xrPico')}</option>
                </select>
              </div>

              <div className="setting-row">
                <div className="setting-info">
                  <span className="setting-label">{t('settings.developerMode')}</span>
                  <span className="setting-desc">{t('settings.developerModeDesc')}</span>
                </div>
                <Switch
                  checked={settings.lab.developerMode}
                  aria-label={t('settings.developerMode')}
                  onChange={handleDeveloperToggle}
                />
              </div>

              {settings.lab.developerMode ? (
                <>
                  <div className="setting-row">
                    <div className="setting-info">
                      <span className="setting-label">{t('settings.alphaChannel')}</span>
                      <span className="setting-desc">{t('settings.alphaChannelDesc')}</span>
                    </div>
                    <Switch
                      checked={settings.lab.alpha}
                      aria-label={t('settings.alphaChannel')}
                      onChange={(checked) =>
                        props.onMutateSetting('lab', ['alpha'], checked, 'immediate')
                      }
                    />
                  </div>
                  <div className="setting-row">
                    <div className="setting-info">
                      <span className="setting-label">{t('settings.depthChannel')}</span>
                      <span className="setting-desc">{t('settings.depthChannelDesc')}</span>
                    </div>
                    <Switch
                      checked={settings.lab.depth}
                      aria-label={t('settings.depthChannel')}
                      onChange={(checked) =>
                        props.onMutateSetting('lab', ['depth'], checked, 'immediate')
                      }
                    />
                  </div>
                </>
              ) : null}
            </div>
          </>
        ) : null}
      </div>

      {/* UHD / UHD+ Resolution Risk Modal */}
      {pendingResModal !== null ? (
        <div
          className="modal-backdrop"
          role="dialog"
          aria-modal="true"
          aria-labelledby="uhd-modal-title"
        >
          <div className="modal-card">
            <h2 id="uhd-modal-title" className="modal-title">
              {t('modals.uhdRiskTitle')}
            </h2>
            <p className="modal-desc">
              {pendingResModal === 'uhd' ? t('modals.uhdRiskDesc') : t('modals.uhdPlusRiskDesc')}
            </p>
            <div className="modal-footer">
              <button
                type="button"
                className="secondary-pill-btn"
                onClick={() => setPendingResModal(null)}
              >
                {t('modals.cancel')}
              </button>
              <button
                type="button"
                className="primary-pill-btn"
                onClick={() => {
                  const chosen = pendingResModal;
                  setPendingResModal(null);
                  props.onMutateSetting('game', ['resolution'], chosen, 'immediate');
                }}
              >
                {t('modals.confirm')}
              </button>
            </div>
          </div>
        </div>
      ) : null}

      {/* High Bitrate Hint Modal */}
      {bitrateHintVisible ? (
        <div
          className="modal-backdrop"
          role="dialog"
          aria-modal="true"
          aria-labelledby="hint-bitrate-title"
        >
          <div className="modal-card">
            <h2 id="hint-bitrate-title" className="modal-title">
              {t('modals.highBitrateHintTitle')}
            </h2>
            <p className="modal-desc">{t('modals.highBitrateHintDesc')}</p>
            <div className="modal-footer">
              <button
                type="button"
                className="primary-pill-btn"
                onClick={() => setBitrateHintVisible(false)}
              >
                {t('modals.gotIt')}
              </button>
            </div>
          </div>
        </div>
      ) : null}

      {/* Ultra-High Bitrate Warning (> 600 Mbps) with 3-second mandatory countdown (WP-9 §3.3) */}
      {ultraBitrateVisible ? (
        <div
          className="modal-backdrop"
          role="dialog"
          aria-modal="true"
          aria-labelledby="ultra-bitrate-title"
        >
          <div className="modal-card">
            <h2 id="ultra-bitrate-title" className="modal-title">
              {t('modals.ultraBitrateWarnTitle')}
            </h2>
            <p className="modal-desc">{t('modals.ultraBitrateWarnDesc')}</p>
            <div className="modal-footer">
              <button
                type="button"
                className="primary-pill-btn"
                data-testid="ultra-bitrate-confirm"
                disabled={ultraCountdown > 0}
                onClick={() => setUltraBitrateVisible(false)}
              >
                {ultraCountdown > 0
                  ? t('modals.countdownBtn', { seconds: ultraCountdown })
                  : t('modals.gotIt')}
              </button>
            </div>
          </div>
        </div>
      ) : null}

      {/* Reset Settings Confirm Modal */}
      {resetModalScope !== null ? (
        <div
          className="modal-backdrop"
          role="dialog"
          aria-modal="true"
          aria-labelledby="reset-modal-title"
        >
          <div className="modal-card">
            <h2 id="reset-modal-title" className="modal-title">
              {t('settings.resetConfirmTitle')}
            </h2>
            <p className="modal-desc">{t('settings.resetConfirmDesc')}</p>
            <div className="modal-footer">
              <button
                type="button"
                className="secondary-pill-btn"
                onClick={() => setResetModalScope(null)}
              >
                {t('modals.cancel')}
              </button>
              <button
                type="button"
                className="primary-pill-btn"
                onClick={() => {
                  const scope = resetModalScope;
                  setResetModalScope(null);
                  props.onResetScope(scope);
                }}
              >
                {t('modals.confirm')}
              </button>
            </div>
          </div>
        </div>
      ) : null}

      {/* Developer Mode Confirm Modal */}
      {devConfirmVisible ? (
        <div
          className="modal-backdrop"
          role="dialog"
          aria-modal="true"
          aria-labelledby="dev-modal-title"
        >
          <div className="modal-card">
            <h2 id="dev-modal-title" className="modal-title">
              {t('settings.devConfirmTitle')}
            </h2>
            <p className="modal-desc">{t('settings.devConfirmDesc')}</p>
            <div className="modal-footer">
              <button
                type="button"
                className="secondary-pill-btn"
                onClick={() => setDevConfirmVisible(false)}
              >
                {t('modals.cancel')}
              </button>
              <button
                type="button"
                className="primary-pill-btn"
                onClick={() => {
                  setDevConfirmVisible(false);
                  props.onMutateSetting('lab', ['developerMode'], true, 'immediate');
                }}
              >
                {t('modals.confirm')}
              </button>
            </div>
          </div>
        </div>
      ) : null}

      {/* OpenXR Runtime Switch Failure Modal */}
      {xrFailVisible ? (
        <div
          className="modal-backdrop"
          role="dialog"
          aria-modal="true"
          aria-labelledby="xr-fail-title"
        >
          <div className="modal-card">
            <h2 id="xr-fail-title" className="modal-title">
              {t('settings.xrSwitchFailTitle')}
            </h2>
            <p className="modal-desc">{t('settings.xrSwitchFailDesc')}</p>
            <div className="modal-footer">
              <button
                type="button"
                className="primary-pill-btn"
                onClick={() => setXrFailVisible(false)}
              >
                {t('modals.gotIt')}
              </button>
            </div>
          </div>
        </div>
      ) : null}

      {/* VST Custom Color Picker Modal */}
      <VstColorPickerModal
        visible={vstPickerOpen}
        config={settings.lab.vstChromaKey}
        onCancel={() => setVstPickerOpen(false)}
        onConfirm={(nextVst) => {
          setVstPickerOpen(false);
          props.onMutateSetting('lab', ['vstChromaKey'], nextVst, 'immediate');
        }}
      />
    </div>
  );
}
