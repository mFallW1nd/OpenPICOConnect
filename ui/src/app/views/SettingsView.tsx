import { memo, useEffect, useMemo, useRef, useState, type ReactElement } from 'react';
import { useTranslation } from 'react-i18next';
import type {
  AudioOutputMode,
  CodecDropdownId,
  ColorMode,
  DiscoveryMode,
  DpvrClarityMode,
  FaceTrackingDropdownId,
  LinuxCapabilities,
  LocaleCode,
  PchEdge,
  PlatformType,
  RefreshRateHz,
  ResolutionPresetId,
  SettingMutationValue,
  Settings,
  SettingsSection,
  SettingsTabId,
  SteamVrStreamingConfigSnapshot,
  VstChromaKeyConfig,
  XrRuntimeType,
} from '../../bridge/contract';
import { ChevronRightIcon, ResetIcon } from '../../components/Icons';
import {
  PicoDropdown,
  PicoModal,
  PicoSlider,
  PicoSwitch,
  type PicoDropdownOption,
} from '../../components/ui';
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
  PCH_EDGE_OPTIONS,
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
  theme: 'light' | 'dark';
  discoveryMode: DiscoveryMode;
  appVersion: string;
  hasUpdate: boolean;
  av1Supported: boolean;
  hevc10Supported: boolean;
  ftEnabled: boolean;
  dpvrVisible: boolean;
  dpvrControlsEnabled: boolean;
  steamvrRunning: boolean;
  steamvrConfig: SteamVrStreamingConfigSnapshot | null;
  linuxCapabilities?: LinuxCapabilities | null;
  steamvrDriverBusy?: boolean;
  dpvrProbing?: boolean;
  previewOpenDropdown?: 'resolution' | 'codec' | undefined;
  previewOpenVstModal?: boolean | undefined;
  onTabChange: (tab: SettingsTabId) => void;
  onThemeChange: (theme: 'light' | 'dark') => void;
  onDiscoveryModeChange: (mode: DiscoveryMode) => void;
  onMutateSetting: (
    section: SettingsSection,
    keyPath: readonly string[],
    value: SettingMutationValue,
    mode: 'immediate' | 'debounce' | 'throttle',
  ) => void;
  onResetScope: (scope: 'game' | 'audio') => void;
  onOpenAutoOptimize: () => void;
  onClearTrustedDevices?: () => void;
  onRestartSteamVR: () => void;
  onCheckUpdate: () => void;
  onUpdateXrRuntime: (runtime: XrRuntimeType) => Promise<boolean>;
  onInstallSteamvrDriver?: () => void;
  onUninstallSteamvrDriver?: () => void;
  onProbeDpvr?: () => void;
}

/**
 * Full 5-Tab Settings View (ORIGINAL_UI_DESIGN_SPEC §4.4):
 * - Centered 48px borderless segmented pill track
 * - 622px grouped 2px-gap frosted stacks + aggregated parent/sub-row cards (1px inset divider)
 * - ZERO raw <select> or <input type="range"> anywhere in DOM!
 */
export const SettingsView = memo(function SettingsView(props: SettingsViewProps): ReactElement {
  const { t } = useTranslation();
  const { settings } = props;

  const [pendingResModal, setPendingResModal] = useState<ResolutionPresetId | null>(null);
  const [bitrateHintVisible, setBitrateHintVisible] = useState(false);
  const [ultraBitrateVisible, setUltraBitrateVisible] = useState(false);
  const [ultraCountdown, setUltraCountdown] = useState(ULTRA_BITRATE_COUNTDOWN_SECONDS);
  const [resetModalScope, setResetModalScope] = useState<'game' | 'audio' | null>(null);
  const [devConfirmVisible, setDevConfirmVisible] = useState(false);
  const [xrFailVisible, setXrFailVisible] = useState(false);
  const [vstPickerOpen, setVstPickerOpen] = useState(Boolean(props.previewOpenVstModal));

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
    let remaining = ULTRA_BITRATE_COUNTDOWN_SECONDS;
    setUltraCountdown(remaining);
    const interval = window.setInterval(() => {
      remaining -= 1;
      setUltraCountdown(Math.max(0, remaining));
      if (remaining <= 0) {
        window.clearInterval(interval);
      }
    }, 1000);
    return () => {
      window.clearInterval(interval);
    };
  }, [ultraBitrateVisible]);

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

  const resolutionOptions = useMemo<readonly PicoDropdownOption<ResolutionPresetId>[]>(
    () =>
      RESOLUTION_PRESETS.map((preset) => ({
        value: preset.id,
        label: t(`settings.presets.${preset.id}`),
        subtitle: `${preset.recommendedGpu} · ${preset.perEyeWidth}px`,
      })),
    [t],
  );

  const codecOptions = useMemo<readonly PicoDropdownOption<CodecDropdownId>[]>(
    () => [
      {
        value: 'avc',
        label: t('settings.codecOptions.avc'),
        subtitle: t('settings.codecSubtitles.avc'),
      },
      {
        value: 'hevc',
        label: t('settings.codecOptions.hevc'),
        subtitle: t('settings.codecSubtitles.hevc'),
      },
      {
        value: 'hevc10',
        label: t('settings.codecOptions.hevc10'),
        subtitle: props.hevc10Supported
          ? t('settings.codecSubtitles.hevc10')
          : t('settings.codecUnsupported'),
        disabled: !props.hevc10Supported,
      },
      {
        value: 'av1',
        label: t('settings.codecOptions.av1'),
        subtitle: props.av1Supported
          ? t('settings.codecSubtitles.av1')
          : t('settings.codecUnsupported'),
        disabled: !props.av1Supported,
      },
    ],
    [props.av1Supported, props.hevc10Supported, t],
  );

  const refreshRateOptions = useMemo<readonly PicoDropdownOption<RefreshRateHz>[]>(
    () =>
      REFRESH_RATE_OPTIONS.map((hz) => ({
        value: hz,
        label: `${hz} Hz`,
      })),
    [],
  );

  const colorModeOptions = useMemo<readonly PicoDropdownOption<ColorMode>[]>(
    () => [
      { value: 'none', label: t('settings.colorModes.none') },
      { value: 'default', label: t('settings.colorModes.default') },
      { value: 'rec2020', label: t('settings.colorModes.rec2020') },
      { value: 'hsv1_4', label: t('settings.colorModes.hsv1_4') },
    ],
    [t],
  );

  const faceTrackingOptions = useMemo<readonly PicoDropdownOption<FaceTrackingDropdownId>[]>(
    () => [
      { value: 0, label: t('settings.faceTrackingModes.0') },
      { value: 1, label: t('settings.faceTrackingModes.1') },
      { value: 4, label: t('settings.faceTrackingModes.4') },
      { value: 3, label: t('settings.faceTrackingModes.3') },
    ],
    [t],
  );

  const audioOutputOptions = useMemo<readonly PicoDropdownOption<AudioOutputMode>[]>(
    () =>
      getAudioOutputOptions(props.platform).map((mode) => ({
        value: mode,
        label: t(`settings.audioOutputs.${mode}`),
      })),
    [props.platform, t],
  );

  const discoveryModeOptions = useMemo<readonly PicoDropdownOption<DiscoveryMode>[]>(
    () => [
      { value: 'public', label: t('settings.discoveryPublic') },
      { value: 'private', label: t('settings.discoveryPrivate') },
    ],
    [t],
  );

  const localeOptions = useMemo<readonly PicoDropdownOption<LocaleCode>[]>(
    () =>
      SUPPORTED_LOCALES.map((loc) => ({
        value: loc.code,
        label: loc.label,
      })),
    [],
  );

  const themeOptions = useMemo<readonly PicoDropdownOption<'light' | 'dark'>[]>(
    () => [
      { value: 'light', label: t('settings.themeLight') },
      { value: 'dark', label: t('settings.themeDark') },
    ],
    [t],
  );

  const xrRuntimeOptions = useMemo<readonly PicoDropdownOption<XrRuntimeType>[]>(
    () => [
      { value: 'steamxr', label: t('settings.xrSteam') },
      { value: 'openxr', label: t('settings.xrPico') },
    ],
    [t],
  );

  const dpvrClarityOptions = useMemo<readonly PicoDropdownOption<DpvrClarityMode>[]>(
    () => [
      { value: 1, label: t('settings.dpvrClarity1'), subtitle: '2800 × 2588' },
      { value: 2, label: t('settings.dpvrClarity2'), subtitle: '4200 × 3882' },
      { value: 3, label: t('settings.dpvrClarity3'), subtitle: '5600 × 5176' },
    ],
    [t],
  );

  const pchEdgeOptions = useMemo<readonly PicoDropdownOption<PchEdge>[]>(
    () =>
      PCH_EDGE_OPTIONS.map((edge) => ({
        value: edge,
        label: t(`settings.pchEdges.${edge}`),
      })),
    [t],
  );

  const linuxCaps = props.linuxCapabilities;
  const steamvrInstalled = linuxCaps?.steamvrInstalled ?? false;
  const steamvrDriverRegistered = linuxCaps?.steamvrDriverRegistered ?? false;
  const steamvrDriverDotClass = steamvrDriverRegistered
    ? 'ok'
    : steamvrInstalled
      ? 'warn'
      : 'muted';
  const steamvrDriverStatusText = steamvrDriverRegistered
    ? t('settings.steamvrDriverInstalled')
    : steamvrInstalled
      ? t('settings.steamvrDriverNotRegistered')
      : t('settings.steamvrDriverNotFound');
  const dpvrDetected = linuxCaps?.dpvrDetected ?? false;
  const dpvrDisplayName = linuxCaps?.dpvrDisplayName ?? '';

  const mipmapBiasMarks = useMemo(
    () => [
      { value: -1, label: '-1.00' },
      { value: -0.25, label: t('settings.recommendedMark', { val: '-0.25' }) },
      { value: 0.5, label: '0.50' },
    ],
    [t],
  );

  const bitrateMarks = useMemo(
    () =>
      extendedAvc
        ? [
            { value: MIN_BITRATE_MBPS, label: `${MIN_BITRATE_MBPS}` },
            {
              value: currentPreset.recommendedBitrateMbps,
              label: t('settings.recommendedMark', {
                val: `${currentPreset.recommendedBitrateMbps}`,
              }),
            },
            {
              value: HIGH_BITRATE_WARNING_THRESHOLD_MBPS,
              label: `${HIGH_BITRATE_WARNING_THRESHOLD_MBPS}`,
            },
            { value: maxBitrate, label: `${maxBitrate}` },
          ]
        : [
            { value: MIN_BITRATE_MBPS, label: `${MIN_BITRATE_MBPS}` },
            {
              value: currentPreset.recommendedBitrateMbps,
              label: t('settings.recommendedMark', {
                val: `${currentPreset.recommendedBitrateMbps}`,
              }),
            },
            { value: maxBitrate, label: `${maxBitrate}` },
          ],
    [extendedAvc, currentPreset.recommendedBitrateMbps, maxBitrate, t],
  );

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
    try {
      const ok = await props.onUpdateXrRuntime(runtime);
      if (!ok) {
        setXrFailVisible(true);
      }
    } catch {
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
      {/* Top Borderless Segmented Pill Track */}
      <div className="settings-tabs-header">
        <div className="settings-pill-track" role="tablist" aria-label={t('nav.settings')}>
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
              {tab === 'general' && props.hasUpdate ? (
                <span className="nav-update-dot" aria-hidden="true" />
              ) : null}
            </button>
          ))}
        </div>
      </div>

      {/* Scrollable 622px Grouped Borderless Stacks */}
      <div className="settings-scroll-body thin-scroll">
        {/* ================= DESKTOP TAB ================= */}
        {props.activeTab === 'desktop' ? (
          <>
            <div className="settings-group">
              <div className="setting-row setting-row-column">
                <div className="setting-info">
                  <span className="setting-label">{t('settings.desktopSharpen')}</span>
                  <span className="setting-desc">{t('settings.desktopSharpenDesc')}</span>
                </div>
                <PicoSlider
                  aria-label={t('settings.desktopSharpen')}
                  min={0}
                  max={100}
                  step={1}
                  unit="%"
                  value={settings.desktop.sharpenRate}
                  onChange={(val) =>
                    props.onMutateSetting('desktop', ['sharpenRate'], val, 'debounce')
                  }
                />
              </div>

              <div className="setting-row setting-row-column">
                <div className="setting-info">
                  <span className="setting-label">{t('settings.mipmapBias')}</span>
                  <span className="setting-desc">{t('settings.mipmapBiasDesc')}</span>
                </div>
                <PicoSlider
                  aria-label={t('settings.mipmapBias')}
                  min={-1}
                  max={0.5}
                  step={0.01}
                  decimals={2}
                  value={settings.desktop.mipmapBias}
                  marks={mipmapBiasMarks}
                  onChange={(val) =>
                    props.onMutateSetting('desktop', ['mipmapBias'], val, 'debounce')
                  }
                />
              </div>
            </div>

            <div className="settings-group">
              <div className="setting-row">
                <div className="setting-info">
                  <span className="setting-label">{t('settings.clipboardSync')}</span>
                  <span className="setting-desc">{t('settings.clipboardSyncDesc')}</span>
                </div>
                <PicoSwitch
                  checked={settings.desktop.clipboard}
                  aria-label={t('settings.clipboardSync')}
                  onChange={(checked) =>
                    props.onMutateSetting('desktop', ['clipboard'], checked, 'debounce')
                  }
                />
              </div>

              <div className="setting-row">
                <div className="setting-info">
                  <span className="setting-label">{t('settings.privacyMode')}</span>
                  <span className="setting-desc">{t('settings.privacyModeDesc')}</span>
                </div>
                <PicoSwitch
                  checked={settings.desktop.privacyMode}
                  aria-label={t('settings.privacyMode')}
                  onChange={(checked) =>
                    props.onMutateSetting('desktop', ['privacyMode'], checked, 'debounce')
                  }
                />
              </div>
            </div>
          </>
        ) : null}

        {/* ================= GAME TAB ================= */}
        {props.activeTab === 'game' ? (
          <>
            {showRestartBanner ? (
              <div className="settings-notice-row">
                <span>{t('settings.restartSteamvrNotice')}</span>
                <button type="button" className="btn-primary sm" onClick={props.onRestartSteamVR}>
                  {t('settings.restartSteamvrBtn')}
                </button>
              </div>
            ) : null}

            {dpvrLocked ? (
              <div className="settings-notice-row">
                <span>{t('settings.dpvrLockNotice')}</span>
              </div>
            ) : null}

            {/* Group 1: Stream Quality */}
            <div className={`settings-group${dpvrLocked ? ' locked' : ''}`}>
              <div className="setting-row">
                <div className="setting-info">
                  <span className="setting-label">{t('settings.resolution')}</span>
                  <span className="setting-desc">
                    {t('settings.recommendedGpu', { gpu: currentPreset.recommendedGpu })}
                  </span>
                </div>
                <PicoDropdown
                  aria-label={t('settings.resolution')}
                  value={settings.game.resolution}
                  options={resolutionOptions}
                  disabled={dpvrLocked}
                  defaultOpen={props.previewOpenDropdown === 'resolution'}
                  onChange={handleResolutionSelect}
                />
              </div>

              <div className="setting-row">
                <div className="setting-info">
                  <span className="setting-label">{t('settings.codec')}</span>
                  <span className="setting-desc">{t('settings.codecDesc')}</span>
                </div>
                <PicoDropdown
                  aria-label={t('settings.codec')}
                  value={currentCodecId}
                  options={codecOptions}
                  disabled={dpvrLocked}
                  defaultOpen={props.previewOpenDropdown === 'codec'}
                  onChange={handleCodecSelect}
                />
              </div>

              {props.platform === 'linux' ? (
                <div
                  className="setting-row"
                  data-testid="setting-row-hdr10"
                  title={!props.hevc10Supported ? t('settings.hdr10Unsupported') : undefined}
                >
                  <div className="setting-info">
                    <span className="setting-label">{t('settings.hdr10')}</span>
                    <span className="setting-desc">
                      {props.hevc10Supported
                        ? t('settings.hdr10Desc')
                        : t('settings.hdr10Unsupported')}
                    </span>
                  </div>
                  <PicoSwitch
                    checked={props.hevc10Supported && settings.linux.hdr10Enabled}
                    disabled={dpvrLocked || !props.hevc10Supported}
                    aria-label={t('settings.hdr10')}
                    onChange={(checked) =>
                      props.onMutateSetting('linux', ['hdr10Enabled'], checked, 'immediate')
                    }
                  />
                </div>
              ) : null}

              <div className="setting-aggregate">
                <div className="setting-aggregate-row column">
                  <div className="setting-info">
                    <span className="setting-label">{t('settings.bitrate')}</span>
                    <span className="setting-desc">{t('settings.bitrateDesc')}</span>
                  </div>
                  <PicoSlider
                    aria-label={t('settings.bitrate')}
                    valueTestId="bitrate-value"
                    min={MIN_BITRATE_MBPS}
                    max={maxBitrate}
                    step={1}
                    unit="Mbps"
                    disabled={dpvrLocked}
                    value={currentBitrate}
                    marks={bitrateMarks}
                    onChange={handleBitrateChange}
                  />
                </div>
                <div className="setting-inset-divider" />
                <div className="setting-aggregate-row">
                  <div className="setting-info">
                    <span className="setting-label">{t('settings.autoBitrate')}</span>
                    <span className="setting-desc">{t('settings.autoBitrateDesc')}</span>
                  </div>
                  <PicoSwitch
                    checked={settings.game.autoBitrate}
                    disabled={dpvrLocked}
                    aria-label={t('settings.autoBitrate')}
                    onChange={(checked) =>
                      props.onMutateSetting('game', ['autoBitrate'], checked, 'immediate')
                    }
                  />
                </div>
              </div>

              <div className="setting-row">
                <div className="setting-info">
                  <span className="setting-label">{t('settings.refreshRate')}</span>
                  <span className="setting-desc">{t('settings.refreshRateDesc')}</span>
                </div>
                <PicoDropdown
                  aria-label={t('settings.refreshRate')}
                  value={settings.game.refreshRate}
                  options={refreshRateOptions}
                  disabled={dpvrLocked}
                  onChange={(hz) => props.onMutateSetting('game', ['refreshRate'], hz, 'immediate')}
                />
              </div>

              <div className="setting-row">
                <div className="setting-info">
                  <span className="setting-label">{t('settings.asw')}</span>
                  <span className="setting-desc">{t('settings.aswDesc')}</span>
                </div>
                <PicoSwitch
                  checked={settings.game.asw}
                  disabled={dpvrLocked}
                  aria-label={t('settings.asw')}
                  onChange={(checked) =>
                    props.onMutateSetting('game', ['asw'], checked, 'immediate')
                  }
                />
              </div>
            </div>

            {/* Group 2: Visual Enhancement */}
            <div className={`settings-group${dpvrLocked ? ' locked' : ''}`}>
              <div className="setting-row">
                <div className="setting-info">
                  <span className="setting-label">{t('settings.colorMode')}</span>
                  <span className="setting-desc">{t('settings.colorModeDesc')}</span>
                </div>
                <PicoDropdown
                  aria-label={t('settings.colorMode')}
                  value={settings.game.colorMode}
                  options={colorModeOptions}
                  disabled={dpvrLocked}
                  onChange={handleColorModeChange}
                />
              </div>

              <div className="setting-row">
                <div className="setting-info">
                  <span className="setting-label">{t('settings.frameBuffer')}</span>
                  <span className="setting-desc">{t('settings.frameBufferDesc')}</span>
                </div>
                <PicoSwitch
                  checked={settings.game.frameBuffer}
                  disabled={dpvrLocked}
                  aria-label={t('settings.frameBuffer')}
                  onChange={(checked) =>
                    props.onMutateSetting('game', ['frameBuffer'], checked, 'immediate')
                  }
                />
              </div>

              <div className="setting-row setting-row-column">
                <div className="setting-info">
                  <span className="setting-label">{t('settings.sharpenRate')}</span>
                  <span className="setting-desc">{t('settings.sharpenRateDesc')}</span>
                </div>
                <PicoSlider
                  aria-label={t('settings.sharpenRate')}
                  min={0}
                  max={100}
                  step={1}
                  unit="%"
                  disabled={dpvrLocked}
                  value={settings.game.sharpenRate}
                  onChange={(val) =>
                    props.onMutateSetting('game', ['sharpenRate'], val, 'debounce')
                  }
                />
              </div>

              <div className="setting-row">
                <div className="setting-info">
                  <span className="setting-label">{t('settings.superResolution')}</span>
                  <span className="setting-desc">{t('settings.superResolutionDesc')}</span>
                </div>
                <PicoSwitch
                  checked={settings.game.superResolution}
                  disabled={dpvrLocked}
                  aria-label={t('settings.superResolution')}
                  onChange={(checked) =>
                    props.onMutateSetting('game', ['superResolution'], checked, 'immediate')
                  }
                />
              </div>

              <div className="setting-row setting-row-column">
                <div className="setting-info">
                  <span className="setting-label">{t('settings.gamma')}</span>
                  <span className="setting-desc">{t('settings.gammaDesc')}</span>
                </div>
                <PicoSlider
                  aria-label={t('settings.gamma')}
                  min={0.5}
                  max={1.5}
                  step={0.01}
                  decimals={2}
                  disabled={dpvrLocked}
                  value={settings.game.gamma}
                  onChange={(val) => props.onMutateSetting('game', ['gamma'], val, 'debounce')}
                />
              </div>
            </div>

            {/* Group 3: Mixed Reality (VST Aggregated) & Tracking */}
            <div className={`settings-group${dpvrLocked ? ' locked' : ''}`}>
              <div className="setting-aggregate">
                <div className="setting-aggregate-row">
                  <div className="setting-info">
                    <span className="setting-label">{t('settings.vstTitle')}</span>
                    <span className="setting-desc">{t('settings.vstDesc')}</span>
                  </div>
                  <PicoSwitch
                    checked={settings.lab.vstChromaKey.enabled}
                    disabled={dpvrLocked}
                    aria-label={t('settings.vstTitle')}
                    onChange={(checked) => handleVstPatch({ enabled: checked })}
                  />
                </div>

                {settings.lab.vstChromaKey.enabled ? (
                  <>
                    <div className="setting-inset-divider" />
                    <div className="setting-aggregate-row">
                      <span className="setting-label" style={{ fontSize: 14.5 }}>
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
                          className="btn-secondary sm"
                          onClick={() => setVstPickerOpen(true)}
                        >
                          {t('settings.vstCustomColor')}
                        </button>
                      </div>
                    </div>

                    <div className="setting-inset-divider" />
                    <div className="setting-aggregate-row column">
                      <span className="setting-label" style={{ fontSize: 14.5 }}>
                        {t('settings.vstTolerance')}
                      </span>
                      <PicoSlider
                        aria-label={t('settings.vstTolerance')}
                        min={0}
                        max={100}
                        step={1}
                        value={vstSimilarityToTolerance(settings.lab.vstChromaKey.similarity)}
                        onChange={(val) =>
                          handleVstPatch({ similarity: vstToleranceToSimilarity(val) })
                        }
                      />
                    </div>

                    <div className="setting-inset-divider" />
                    <div className="setting-aggregate-row column">
                      <span className="setting-label" style={{ fontSize: 14.5 }}>
                        {t('settings.vstSmoothness')}
                      </span>
                      <PicoSlider
                        aria-label={t('settings.vstSmoothness')}
                        min={0}
                        max={100}
                        step={1}
                        value={vstSmoothnessToSmooth(settings.lab.vstChromaKey.smoothness)}
                        onChange={(val) => handleVstPatch(vstSmoothToSmoothness(val))}
                      />
                    </div>
                  </>
                ) : null}
              </div>
            </div>

            <div className="settings-group">
              <div className="setting-row">
                <div className="setting-info">
                  <span className="setting-label">{t('settings.handTracking')}</span>
                  <span className="setting-desc">{t('settings.handTrackingDesc')}</span>
                </div>
                <PicoSwitch
                  checked={settings.game.handTracking}
                  aria-label={t('settings.handTracking')}
                  onChange={(checked) =>
                    props.onMutateSetting('game', ['handTracking'], checked, 'immediate')
                  }
                />
              </div>

              <div className={`setting-row${!props.ftEnabled ? ' setting-row-disabled' : ''}`}>
                <div className="setting-info">
                  <span className="setting-label">{t('settings.faceTracking')}</span>
                  <span className="setting-desc">{t('settings.faceTrackingDesc')}</span>
                </div>
                <PicoDropdown
                  aria-label={t('settings.faceTracking')}
                  value={faceTrackingValue}
                  options={faceTrackingOptions}
                  disabled={!props.ftEnabled}
                  onChange={handleFaceTrackingSelect}
                />
              </div>

              {props.platform === 'linux' ? (
                <div className="setting-row" data-testid="setting-row-vrcft-osc">
                  <div className="setting-info">
                    <span className="setting-label">{t('settings.vrcftOsc')}</span>
                    <span className="setting-desc">
                      {t('settings.vrcftOscDesc', { port: settings.linux.vrcftOscPort })}
                    </span>
                  </div>
                  <PicoSwitch
                    checked={settings.linux.vrcftOscEnabled}
                    aria-label={t('settings.vrcftOsc')}
                    onChange={(checked) =>
                      props.onMutateSetting('linux', ['vrcftOscEnabled'], checked, 'immediate')
                    }
                  />
                </div>
              ) : null}

              <div className="setting-row setting-row-column">
                <div className="setting-info">
                  <span className="setting-label">{t('settings.controllerSensitivity')}</span>
                  <span className="setting-desc">{t('settings.controllerSensitivityDesc')}</span>
                </div>
                <PicoSlider
                  aria-label={t('settings.controllerSensitivity')}
                  min={0}
                  max={100}
                  step={1}
                  unit="%"
                  value={settings.lab.controllerSensitivity}
                  onChange={(val) =>
                    props.onMutateSetting('lab', ['controllerSensitivity'], val, 'debounce')
                  }
                />
              </div>
            </div>

            {props.platform === 'linux' ? (
              <div className="settings-group">
                <div className="setting-row" data-testid="setting-row-steamvr-driver">
                  <div className="setting-info">
                    <span className="setting-label">{t('settings.steamvrDriver')}</span>
                    <span
                      className="setting-desc setting-path"
                      title={linuxCaps?.steamvrPath || undefined}
                    >
                      {linuxCaps?.steamvrPath || t('diagnostics.steamvrMissing')}
                    </span>
                  </div>
                  <div className="diag-header-actions">
                    <span className="diag-status-cell" data-testid="steamvr-driver-status">
                      <span className={`status-dot ${steamvrDriverDotClass}`} aria-hidden="true" />
                      <span>{steamvrDriverStatusText}</span>
                    </span>
                    <button
                      type="button"
                      className="btn-secondary sm"
                      data-testid="steamvr-driver-action-btn"
                      disabled={
                        Boolean(props.steamvrDriverBusy) ||
                        (!steamvrInstalled && !steamvrDriverRegistered)
                      }
                      onClick={() => {
                        if (steamvrDriverRegistered) {
                          props.onUninstallSteamvrDriver?.();
                        } else {
                          props.onInstallSteamvrDriver?.();
                        }
                      }}
                    >
                      {steamvrDriverRegistered
                        ? t('settings.steamvrDriverUninstall')
                        : t('settings.steamvrDriverInstall')}
                    </button>
                  </div>
                </div>

                <div className="setting-row" data-testid="setting-row-dpvr-status">
                  <div className="setting-info">
                    <span className="setting-label">{t('settings.dpvrDirectMode')}</span>
                    <span className="setting-desc">
                      {dpvrDetected && dpvrDisplayName
                        ? dpvrDisplayName
                        : t('settings.dpvrNotDetected')}
                    </span>
                  </div>
                  <div className="diag-header-actions">
                    <span className="diag-status-cell" data-testid="game-dpvr-status">
                      <span
                        className={`status-dot ${dpvrDetected ? 'ok' : 'muted'}`}
                        aria-hidden="true"
                      />
                      <span>
                        {dpvrDetected ? t('settings.dpvrDetected') : t('settings.dpvrNotDetected')}
                      </span>
                    </span>
                    <button
                      type="button"
                      className="btn-secondary sm"
                      data-testid="game-dpvr-probe-btn"
                      disabled={Boolean(props.dpvrProbing)}
                      onClick={() => props.onProbeDpvr?.()}
                    >
                      {t('settings.dpvrProbeBtn')}
                    </button>
                  </div>
                </div>
              </div>
            ) : null}

            <div className="settings-reset-wrap">
              <button
                type="button"
                className="btn-primary"
                data-testid="settings-auto-optimize-btn"
                onClick={props.onOpenAutoOptimize}
              >
                <span>{t('autoOptimize.action')}</span>
              </button>
              <button
                type="button"
                className="btn-reset-pill"
                data-testid="reset-game-btn"
                disabled={!gameDirty}
                onClick={() => setResetModalScope('game')}
              >
                <ResetIcon size={18} />
                <span>{t('settings.resetDefaults')}</span>
              </button>
            </div>
          </>
        ) : null}

        {/* ================= AUDIO TAB ================= */}
        {props.activeTab === 'audio' ? (
          <>
            {/* Group 1: Aggregated Headset Microphone Card */}
            <div className="settings-group">
              <div className="setting-aggregate">
                <div className="setting-aggregate-row">
                  <div className="setting-info">
                    <span className="setting-label">{t('settings.micEnable')}</span>
                    <span className="setting-desc">{t('settings.micEnableDesc')}</span>
                  </div>
                  <PicoSwitch
                    checked={settings.audio.mic}
                    aria-label={t('settings.micEnable')}
                    onChange={(checked) =>
                      props.onMutateSetting('audio', ['mic'], checked, 'debounce')
                    }
                  />
                </div>

                <div className="setting-inset-divider" />
                <div className="setting-aggregate-row">
                  <div className="setting-info">
                    <span className="setting-label">{t('settings.changeDefaultMic')}</span>
                    <span className="setting-desc">{t('settings.changeDefaultMicDesc')}</span>
                  </div>
                  <PicoSwitch
                    checked={settings.audio.changeDefaultMic}
                    aria-label={t('settings.changeDefaultMic')}
                    onChange={(checked) =>
                      props.onMutateSetting('audio', ['changeDefaultMic'], checked, 'debounce')
                    }
                  />
                </div>

                <div className="setting-inset-divider" />
                <div
                  className={`setting-aggregate-row${
                    !settings.audio.mic ? ' setting-row-disabled' : ''
                  }`}
                >
                  <div className="setting-info">
                    <span className="setting-label">{t('settings.micDenoise')}</span>
                    <span className="setting-desc">{t('settings.micDenoiseDesc')}</span>
                  </div>
                  <PicoSwitch
                    checked={settings.audio.micDenoise}
                    disabled={!settings.audio.mic}
                    aria-label={t('settings.micDenoise')}
                    onChange={(checked) =>
                      props.onMutateSetting('audio', ['micDenoise'], checked, 'debounce')
                    }
                  />
                </div>

                <div className="setting-inset-divider" />
                <div
                  className={`setting-aggregate-row column${
                    !settings.audio.mic ? ' setting-row-disabled' : ''
                  }`}
                >
                  <span className="setting-label">{t('settings.micVolume')}</span>
                  <PicoSlider
                    aria-label={t('settings.micVolume')}
                    min={0}
                    max={100}
                    step={1}
                    unit="%"
                    disabled={!settings.audio.mic}
                    value={settings.audio.volume}
                    onChange={(val) => props.onMutateSetting('audio', ['volume'], val, 'debounce')}
                  />
                </div>
              </div>
            </div>

            {/* Group 2: Audio Output & Latency */}
            <div className="settings-group">
              <div className="setting-row">
                <div className="setting-info">
                  <span className="setting-label">{t('settings.audioOutput')}</span>
                  <span className="setting-desc">{t('settings.audioOutputDesc')}</span>
                </div>
                <PicoDropdown
                  aria-label={t('settings.audioOutput')}
                  value={settings.audio.output}
                  options={audioOutputOptions}
                  onChange={(mode) => props.onMutateSetting('audio', ['output'], mode, 'debounce')}
                />
              </div>

              <div className="setting-row">
                <div className="setting-info">
                  <span className="setting-label">{t('settings.spatialAudio')}</span>
                  <span className="setting-desc">{t('settings.spatialAudioDesc')}</span>
                </div>
                <PicoSwitch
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

              <div className="setting-row setting-row-column">
                <div className="setting-info">
                  <span className="setting-label">{t('settings.audioLatency')}</span>
                  <span className="setting-desc">{t('settings.audioLatencyDesc')}</span>
                </div>
                <PicoSlider
                  aria-label={t('settings.audioLatency')}
                  min={10}
                  max={100}
                  step={5}
                  unit="ms"
                  value={settings.audio.latency}
                  onChange={(val) => props.onMutateSetting('audio', ['latency'], val, 'debounce')}
                />
              </div>
            </div>

            <div className="settings-reset-wrap">
              <button
                type="button"
                className="btn-reset-pill"
                data-testid="reset-audio-btn"
                disabled={!audioDirty}
                onClick={() => setResetModalScope('audio')}
              >
                <ResetIcon size={18} />
                <span>{t('settings.resetAudioDefaults')}</span>
              </button>
            </div>
          </>
        ) : null}

        {/* ================= GENERAL TAB ================= */}
        {props.activeTab === 'general' ? (
          <>
            {/* Group 1: Connection */}
            <div className="settings-group">
              <div className="setting-row">
                <div className="setting-info">
                  <span className="setting-label">{t('settings.autoConnect')}</span>
                  <span className="setting-desc">{t('settings.autoConnectDesc')}</span>
                </div>
                <PicoSwitch
                  checked={settings.general.autoConnect}
                  aria-label={t('settings.autoConnect')}
                  onChange={(checked) =>
                    props.onMutateSetting('general', ['autoConnect'], checked, 'immediate')
                  }
                />
              </div>

              <div className="setting-row">
                <div className="setting-info">
                  <span className="setting-label">{t('settings.confirmWirelessConnect')}</span>
                  <span className="setting-desc">{t('settings.confirmWirelessConnectDesc')}</span>
                  {(settings.general.trustedDevices?.length ?? 0) > 0 ? (
                    <button
                      type="button"
                      className="btn-text-link"
                      data-testid="clear-trusted-devices-btn"
                      style={{ alignSelf: 'flex-start', marginTop: 2 }}
                      onClick={() => {
                        props.onMutateSetting('general', ['trustedDevices'], [], 'immediate');
                        props.onClearTrustedDevices?.();
                      }}
                    >
                      {t('settings.clearTrustedDevices', {
                        count: settings.general.trustedDevices?.length ?? 0,
                      })}
                    </button>
                  ) : null}
                </div>
                <PicoSwitch
                  checked={settings.general.confirmWirelessConnect}
                  aria-label={t('settings.confirmWirelessConnect')}
                  onChange={(checked) =>
                    props.onMutateSetting(
                      'general',
                      ['confirmWirelessConnect'],
                      checked,
                      'immediate',
                    )
                  }
                />
              </div>

              <div className="setting-row">
                <div className="setting-info">
                  <span className="setting-label">{t('settings.discoveryMode')}</span>
                  <span className="setting-desc">{t('settings.discoveryModeDesc')}</span>
                </div>
                <PicoDropdown
                  aria-label={t('settings.discoveryMode')}
                  value={props.discoveryMode}
                  options={discoveryModeOptions}
                  onChange={props.onDiscoveryModeChange}
                />
              </div>

              <div className="setting-row">
                <div className="setting-info">
                  <span className="setting-label">{t('settings.autoKmReverseControl')}</span>
                  <span className="setting-desc">{t('settings.autoKmReverseControlDesc')}</span>
                </div>
                <PicoSwitch
                  checked={settings.general.autoKmReverseControl}
                  aria-label={t('settings.autoKmReverseControl')}
                  onChange={(checked) =>
                    props.onMutateSetting('general', ['autoKmReverseControl'], checked, 'immediate')
                  }
                />
              </div>

              {props.platform === 'linux' ? (
                <div className="setting-row" data-testid="setting-row-pch-edge">
                  <div className="setting-info">
                    <span className="setting-label">{t('settings.pchEdge')}</span>
                    <span className="setting-desc">{t('settings.pchEdgeDesc')}</span>
                  </div>
                  <PicoDropdown
                    aria-label={t('settings.pchEdge')}
                    value={settings.linux.pchEdge}
                    options={pchEdgeOptions}
                    onChange={(edge) =>
                      props.onMutateSetting('linux', ['pchEdge'], edge, 'immediate')
                    }
                  />
                </div>
              ) : null}
            </div>

            {/* Group 2: App & System (Language & Appearance live cleanly here!) */}
            <div className="settings-group">
              <div className="setting-row">
                <div className="setting-info">
                  <span className="setting-label">{t('settings.loginItem')}</span>
                  <span className="setting-desc">{t('settings.loginItemDesc')}</span>
                </div>
                <PicoSwitch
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
                <PicoSwitch
                  checked={settings.general.closeToTray}
                  aria-label={t('settings.closeToTray')}
                  onChange={(checked) =>
                    props.onMutateSetting('general', ['closeToTray'], checked, 'immediate')
                  }
                />
              </div>

              <div className="setting-row">
                <div className="setting-info">
                  <span className="setting-label">{t('settings.language')}</span>
                  <span className="setting-desc">{t('settings.languageDesc')}</span>
                </div>
                <PicoDropdown
                  aria-label={t('settings.language')}
                  value={settings.general.language}
                  options={localeOptions}
                  onChange={(loc) =>
                    props.onMutateSetting('general', ['language'], loc, 'immediate')
                  }
                />
              </div>

              <div className="setting-row">
                <div className="setting-info">
                  <span className="setting-label">{t('settings.appearance')}</span>
                  <span className="setting-desc">{t('settings.appearanceDesc')}</span>
                </div>
                <PicoDropdown
                  aria-label={t('settings.appearance')}
                  value={props.theme}
                  options={themeOptions}
                  onChange={props.onThemeChange}
                />
              </div>
            </div>

            {/* Group 3: Software Version Row */}
            <div className="settings-group">
              <button type="button" className="setting-row clickable" onClick={props.onCheckUpdate}>
                <span className="setting-label">{t('settings.softwareVersion')}</span>
                <span
                  style={{
                    display: 'inline-flex',
                    alignItems: 'center',
                    gap: 8,
                    fontSize: 14,
                    color: 'var(--ink-muted)',
                  }}
                >
                  <span>
                    {t('brand.versionPrefix')}
                    {props.appVersion}
                  </span>
                  {props.hasUpdate ? <span className="nav-update-dot" /> : null}
                  <ChevronRightIcon size={18} />
                </span>
              </button>
            </div>
          </>
        ) : null}

        {/* ================= LAB TAB ================= */}
        {props.activeTab === 'lab' ? (
          <>
            {/* Group 1: Runtime & Experimental Transport */}
            <div className="settings-group">
              <div className="setting-row">
                <div className="setting-info">
                  <span className="setting-label">{t('settings.xrRuntime')}</span>
                  <span className="setting-desc">{t('settings.xrRuntimeDesc')}</span>
                </div>
                <PicoDropdown
                  aria-label={t('settings.xrRuntime')}
                  value={settings.lab.runtime}
                  options={xrRuntimeOptions}
                  onChange={(runtime) => {
                    void handleRuntimeSelect(runtime);
                  }}
                />
              </div>

              <div className="setting-row">
                <div className="setting-info">
                  <span className="setting-label">{t('settings.quicProtocol')}</span>
                  <span className="setting-desc">{t('settings.quicProtocolDesc')}</span>
                </div>
                <PicoSwitch
                  checked={settings.lab.quic}
                  aria-label={t('settings.quicProtocol')}
                  onChange={(checked) =>
                    props.onMutateSetting('lab', ['quic'], checked, 'immediate')
                  }
                />
              </div>

              <div className="setting-row">
                <div className="setting-info">
                  <span className="setting-label">{t('settings.bodyTracking')}</span>
                  <span className="setting-desc">{t('settings.bodyTrackingDesc')}</span>
                </div>
                <PicoSwitch
                  checked={settings.lab.bodyTracking}
                  aria-label={t('settings.bodyTracking')}
                  onChange={(checked) =>
                    props.onMutateSetting('lab', ['bodyTracking'], checked, 'immediate')
                  }
                />
              </div>
            </div>

            {/* Group 2: Developer Mode Aggregated Card */}
            <div className="settings-group">
              <div className="setting-aggregate">
                <div className="setting-aggregate-row">
                  <div className="setting-info">
                    <span className="setting-label">{t('settings.developerMode')}</span>
                    <span className="setting-desc">{t('settings.developerModeDesc')}</span>
                  </div>
                  <PicoSwitch
                    checked={settings.lab.developerMode}
                    aria-label={t('settings.developerMode')}
                    onChange={handleDeveloperToggle}
                  />
                </div>

                {settings.lab.developerMode ? (
                  <>
                    <div className="setting-inset-divider" />
                    <div className="setting-aggregate-row">
                      <div className="setting-info">
                        <span className="setting-label">{t('settings.alphaChannel')}</span>
                        <span className="setting-desc">{t('settings.alphaChannelDesc')}</span>
                      </div>
                      <PicoSwitch
                        checked={settings.lab.alpha}
                        aria-label={t('settings.alphaChannel')}
                        onChange={(checked) =>
                          props.onMutateSetting('lab', ['alpha'], checked, 'immediate')
                        }
                      />
                    </div>
                    <div className="setting-inset-divider" />
                    <div className="setting-aggregate-row">
                      <div className="setting-info">
                        <span className="setting-label">{t('settings.depthChannel')}</span>
                        <span className="setting-desc">{t('settings.depthChannelDesc')}</span>
                      </div>
                      <PicoSwitch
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
            </div>

            {/* Group 3: Conditional DP-PCVR Mode */}
            {props.dpvrVisible ? (
              <div className={`settings-group${!props.dpvrControlsEnabled ? ' locked' : ''}`}>
                <div className="setting-aggregate">
                  <div className="setting-aggregate-row">
                    <div className="setting-info">
                      <span className="setting-label">{t('settings.dpvrMode')}</span>
                      <span className="setting-desc">{t('settings.dpvrModeDesc')}</span>
                    </div>
                    <PicoSwitch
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
                      <div className="setting-inset-divider" />
                      <div className="setting-aggregate-row">
                        <span className="setting-label">{t('settings.dpvrClarity')}</span>
                        <PicoDropdown
                          aria-label={t('settings.dpvrClarity')}
                          value={settings.lab.dpvrClarityMode}
                          options={dpvrClarityOptions}
                          disabled={!props.dpvrControlsEnabled}
                          onChange={(clarity) =>
                            props.onMutateSetting('lab', ['dpvrClarityMode'], clarity, 'immediate')
                          }
                        />
                      </div>

                      <div className="setting-inset-divider" />
                      <div className="setting-aggregate-row">
                        <span className="setting-label">{t('settings.dpvrColorMode')}</span>
                        <PicoDropdown
                          aria-label={t('settings.dpvrColorMode')}
                          value={settings.lab.dpvrColorMode}
                          options={colorModeOptions}
                          disabled={!props.dpvrControlsEnabled}
                          onChange={(color) =>
                            props.onMutateSetting('lab', ['dpvrColorMode'], color, 'immediate')
                          }
                        />
                      </div>

                      <div className="setting-inset-divider" />
                      <div className="setting-aggregate-row column">
                        <span className="setting-label">{t('settings.dpvrGamma')}</span>
                        <PicoSlider
                          aria-label={t('settings.dpvrGamma')}
                          min={0.5}
                          max={1.5}
                          step={0.01}
                          decimals={2}
                          disabled={!props.dpvrControlsEnabled}
                          value={settings.lab.dpvrGamma}
                          onChange={(val) =>
                            props.onMutateSetting('lab', ['dpvrGamma'], val, 'debounce')
                          }
                        />
                      </div>
                    </>
                  ) : null}
                </div>
              </div>
            ) : null}
          </>
        ) : null}
      </div>

      {/* Modals */}
      <PicoModal
        visible={pendingResModal !== null}
        title={t('modals.uhdRiskTitle')}
        titleId="uhd-modal-title"
        onClose={() => setPendingResModal(null)}
        footer={
          <>
            <button
              type="button"
              className="btn-secondary"
              onClick={() => setPendingResModal(null)}
            >
              {t('modals.cancel')}
            </button>
            <button
              type="button"
              className="btn-primary"
              onClick={() => {
                const chosen = pendingResModal;
                setPendingResModal(null);
                if (chosen) {
                  props.onMutateSetting('game', ['resolution'], chosen, 'immediate');
                }
              }}
            >
              {t('modals.confirm')}
            </button>
          </>
        }
      >
        <p style={{ margin: 0 }}>
          {pendingResModal === 'uhd' ? t('modals.uhdRiskDesc') : t('modals.uhdPlusRiskDesc')}
        </p>
      </PicoModal>

      <PicoModal
        visible={bitrateHintVisible}
        title={t('modals.highBitrateHintTitle')}
        titleId="hint-bitrate-title"
        onClose={() => setBitrateHintVisible(false)}
        footer={
          <button
            type="button"
            className="btn-primary"
            onClick={() => setBitrateHintVisible(false)}
          >
            {t('modals.gotIt')}
          </button>
        }
      >
        <p style={{ margin: 0 }}>{t('modals.highBitrateHintDesc')}</p>
      </PicoModal>

      <PicoModal
        visible={ultraBitrateVisible}
        title={t('modals.ultraBitrateWarnTitle')}
        titleId="ultra-bitrate-title"
        footer={
          <button
            type="button"
            className="btn-primary"
            data-testid="ultra-bitrate-confirm"
            disabled={ultraCountdown > 0}
            onClick={() => setUltraBitrateVisible(false)}
          >
            {ultraCountdown > 0
              ? t('modals.countdownBtn', { seconds: ultraCountdown })
              : t('modals.gotIt')}
          </button>
        }
      >
        <p style={{ margin: 0 }}>{t('modals.ultraBitrateWarnDesc')}</p>
      </PicoModal>

      <PicoModal
        visible={resetModalScope !== null}
        title={t('settings.resetConfirmTitle')}
        titleId="reset-modal-title"
        onClose={() => setResetModalScope(null)}
        footer={
          <>
            <button
              type="button"
              className="btn-secondary"
              onClick={() => setResetModalScope(null)}
            >
              {t('modals.cancel')}
            </button>
            <button
              type="button"
              className="btn-primary"
              onClick={() => {
                const scope = resetModalScope;
                setResetModalScope(null);
                if (scope) {
                  props.onResetScope(scope);
                }
              }}
            >
              {t('modals.confirm')}
            </button>
          </>
        }
      >
        <p style={{ margin: 0 }}>{t('settings.resetConfirmDesc')}</p>
      </PicoModal>

      <PicoModal
        visible={devConfirmVisible}
        title={t('settings.devConfirmTitle')}
        titleId="dev-modal-title"
        onClose={() => setDevConfirmVisible(false)}
        footer={
          <>
            <button
              type="button"
              className="btn-secondary"
              onClick={() => setDevConfirmVisible(false)}
            >
              {t('modals.cancel')}
            </button>
            <button
              type="button"
              className="btn-primary"
              onClick={() => {
                setDevConfirmVisible(false);
                props.onMutateSetting('lab', ['developerMode'], true, 'immediate');
              }}
            >
              {t('modals.confirm')}
            </button>
          </>
        }
      >
        <p style={{ margin: 0 }}>{t('settings.devConfirmDesc')}</p>
      </PicoModal>

      <PicoModal
        visible={xrFailVisible}
        title={t('settings.xrSwitchFailTitle')}
        titleId="xr-fail-title"
        onClose={() => setXrFailVisible(false)}
        footer={
          <button type="button" className="btn-primary" onClick={() => setXrFailVisible(false)}>
            {t('modals.gotIt')}
          </button>
        }
      >
        <p style={{ margin: 0 }}>{t('settings.xrSwitchFailDesc')}</p>
      </PicoModal>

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
});
