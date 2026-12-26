import type {
  AudioOutputMode,
  AudioSettings,
  BitDepth,
  BoneKey,
  BoneSettingsState,
  CodecDropdownId,
  CodecType,
  ColorMode,
  ControllerPose,
  DesktopStreamingHmdEvent,
  DesktopStreamingStats,
  GameSettings,
  LinuxSettings,
  LocaleCode,
  PchEdge,
  PlatformType,
  ProtoInt64,
  RefreshRateHz,
  ResolutionPresetId,
  RgbNormalized,
  SettingMutationValue,
  Settings,
  SettingsSection,
  SteamVrStreamingConfigSnapshot,
  VideoStreamStat,
  VstChromaKeyConfig,
} from '../bridge/contract';

/** High-bitrate threshold for AVC extended mode (20..1000 Mbps vs 20..600 Mbps). */
export const HIGH_BITRATE_WARNING_THRESHOLD_MBPS = 600;
export const MIN_BITRATE_MBPS = 20;
export const STANDARD_MAX_BITRATE_MBPS = 600;
export const EXTENDED_AVC_MAX_BITRATE_MBPS = 1000;
export const ULTRA_BITRATE_COUNTDOWN_SECONDS = 3;
export const WIRELESS_CONFIRM_TIMEOUT_SECONDS = 30;
export const MAX_VST_HISTORY_COLORS = 10;

export interface ResolutionPresetDef {
  readonly id: ResolutionPresetId;
  readonly perEyeWidth: number;
  readonly recommendedBitrateMbps: number;
  readonly recommendedGpu: string;
  readonly requiresRiskModal: boolean;
  readonly riskModalTier: 'none' | 'uhd' | 'uhdplus';
}

/** Exact 8 resolution tiers from WP-9 §3.2 & WP-8 §8.3 (`dp`) */
export const RESOLUTION_PRESETS: readonly ResolutionPresetDef[] = [
  {
    id: 'smooth',
    perEyeWidth: 1728,
    recommendedBitrateMbps: 20,
    recommendedGpu: 'GTX 1070 / RX 5500-XT',
    requiresRiskModal: false,
    riskModalTier: 'none',
  },
  {
    id: 'sd',
    perEyeWidth: 1920,
    recommendedBitrateMbps: 60,
    recommendedGpu: 'RTX 2070 / RX 5700-XT',
    requiresRiskModal: false,
    riskModalTier: 'none',
  },
  {
    id: 'hd',
    perEyeWidth: 2208,
    recommendedBitrateMbps: 100,
    recommendedGpu: 'RTX 3070 / RX 6800-XT',
    requiresRiskModal: false,
    riskModalTier: 'none',
  },
  {
    id: 'ultra',
    perEyeWidth: 2592,
    recommendedBitrateMbps: 150,
    recommendedGpu: 'RTX 3090 / RX 6950-XT',
    requiresRiskModal: false,
    riskModalTier: 'none',
  },
  {
    id: 'uhd',
    perEyeWidth: 3120,
    recommendedBitrateMbps: 150,
    recommendedGpu: 'RTX 4090 / RX 7900-XTX',
    requiresRiskModal: true,
    riskModalTier: 'uhd',
  },
  {
    id: 'uhdplus',
    perEyeWidth: 3480,
    recommendedBitrateMbps: 150,
    recommendedGpu: 'RTX 4090 / RX 7900-XTX',
    requiresRiskModal: true,
    riskModalTier: 'uhdplus',
  },
  {
    id: 'legend',
    perEyeWidth: 4320,
    recommendedBitrateMbps: 150,
    recommendedGpu: 'RTX 4090 / RX 7900-XTX',
    requiresRiskModal: true,
    riskModalTier: 'uhdplus',
  },
  {
    id: 'legendplus',
    perEyeWidth: 5184,
    recommendedBitrateMbps: 150,
    recommendedGpu: 'RTX 4090 / RX 7900-XTX',
    requiresRiskModal: true,
    riskModalTier: 'uhdplus',
  },
] as const;

export const REFRESH_RATE_OPTIONS: readonly RefreshRateHz[] = [72, 90, 120] as const;
export const PCH_EDGE_OPTIONS: readonly PchEdge[] = [
  'disabled',
  'left',
  'right',
  'top',
  'bottom',
] as const;

export const SUPPORTED_LOCALES: ReadonlyArray<{
  readonly code: LocaleCode;
  readonly label: string;
}> = [
  { code: 'zh-Hans-CN', label: '简体中文' },
  { code: 'en-US', label: 'English' },
  { code: 'de-DE', label: 'Deutsch' },
  { code: 'es-ES', label: 'Español' },
  { code: 'fr-FR', label: 'Français' },
  { code: 'it-IT', label: 'Italiano' },
  { code: 'ja-JP', label: '日本語' },
  { code: 'ko-KR', label: '한국어' },
  { code: 'pt-BR', label: 'Português' },
  { code: 'ru-RU', label: 'Русский язык' },
  { code: 'th-TH', label: 'ภาษาไทย' },
  { code: 'zh-Hant-HK', label: '繁體中文（中國香港）' },
  { code: 'zh-Hant-TW', label: '繁體中文（中國台灣）' },
] as const;

/** Exact 7 VST Chroma Key default swatches from WP-9 §3.8 (`eV`) */
export const VST_COLOR_PRESETS: ReadonlyArray<{
  readonly hex: string;
  readonly rgb: RgbNormalized;
}> = [
  { hex: '#FF595E', rgb: [1, 0.35, 0.37] },
  { hex: '#FFB021', rgb: [1, 0.69, 0.13] },
  { hex: '#FFD60A', rgb: [1, 0.84, 0.04] },
  { hex: '#29C770', rgb: [0.16, 0.78, 0.44] },
  { hex: '#00C2FF', rgb: [0, 0.76, 1] },
  { hex: '#3D8CFF', rgb: [0.24, 0.55, 1] },
  { hex: '#FF4FD9', rgb: [1, 0.31, 0.85] },
] as const;

export interface ControllerPosePresetDef {
  readonly id: 'tr' | 'rr' | 'nr' | 'ir' | 'sr';
  readonly i18nKey: string;
  /** Offset values in overlay UI coordinates (x/y/z cm, pitch/yaw/roll deg) */
  readonly pose: ControllerPose;
  /** Raw upstream meter-based left-hand reference (WP-8 §8.3 `SFI#81909`) */
  readonly upstreamLeftMeters: ControllerPose;
}

/** 5 built-in controller pose presets derived from WP-8 §8.3 (`tr`, `rr`, `nr`, `ir`, `sr`) */
export const CONTROLLER_POSE_PRESETS: readonly ControllerPosePresetDef[] = [
  {
    id: 'tr',
    i18nKey: 'overlay.presetStandard',
    pose: { x: 0, y: 0.7, z: -7.5, pitch: 33, yaw: 0, roll: 0 },
    upstreamLeftMeters: { x: -0.002, y: 0.007, z: -0.075, pitch: 33, yaw: -3, roll: 0 },
  },
  {
    id: 'rr',
    i18nKey: 'overlay.presetCloseGrip',
    pose: { x: 0, y: -1.0, z: -4.0, pitch: 24, yaw: 0, roll: 0 },
    upstreamLeftMeters: { x: 0, y: -0.01, z: -0.04, pitch: 24, yaw: 0, roll: 0 },
  },
  {
    id: 'nr',
    i18nKey: 'overlay.presetRhythm',
    pose: { x: 3.9, y: 0, z: -6.8, pitch: 13, yaw: 0, roll: 0 },
    upstreamLeftMeters: { x: 0.039, y: 0, z: -0.068, pitch: 12.7, yaw: 0, roll: 0 },
  },
  {
    id: 'ir',
    i18nKey: 'overlay.presetFpsAngled',
    pose: { x: 0, y: 2.8, z: -7.0, pitch: 38, yaw: 0, roll: 0 },
    upstreamLeftMeters: { x: 0, y: 0.028, z: -0.07, pitch: 38, yaw: 0, roll: 0 },
  },
  {
    id: 'sr',
    i18nKey: 'overlay.presetNeutral',
    pose: { x: 0, y: 0, z: 0, pitch: 28, yaw: 0, roll: 0 },
    upstreamLeftMeters: { x: 0, y: 0, z: 0, pitch: 28, yaw: 0, roll: 0 },
  },
] as const;

export const ZERO_CONTROLLER_POSE: ControllerPose = {
  x: 0,
  y: 0,
  z: 0,
  pitch: 0,
  yaw: 0,
  roll: 0,
};

export interface BoneToggleDef {
  readonly id: 'chest' | 'waist' | 'hip' | 'ankle' | 'shoulders' | 'elbow' | 'wrist' | 'knee';
  readonly i18nKey: string;
  readonly bones: readonly BoneKey[];
  readonly side: 'left' | 'right';
  readonly cardLeft: number;
  readonly cardTop: number;
  readonly markers: ReadonlyArray<{ readonly x: number; readonly y: number }>;
}

/** Exact 8 toggle cards mapping to all 14 Swift body-tracker bone keys (WP-9 §4.8) */
export const BONE_TOGGLE_DEFS: readonly BoneToggleDef[] = [
  {
    id: 'chest',
    i18nKey: 'overlay.boneChest',
    bones: ['Chest'],
    side: 'left',
    cardLeft: 32,
    cardTop: 58,
    markers: [{ x: 320, y: 170 }],
  },
  {
    id: 'waist',
    i18nKey: 'overlay.boneWaist',
    bones: ['Waist'],
    side: 'left',
    cardLeft: 32,
    cardTop: 158,
    markers: [{ x: 320, y: 224 }],
  },
  {
    id: 'hip',
    i18nKey: 'overlay.boneHips',
    bones: ['LeftHip', 'RightHip'],
    side: 'left',
    cardLeft: 32,
    cardTop: 258,
    markers: [
      { x: 300, y: 254 },
      { x: 340, y: 254 },
    ],
  },
  {
    id: 'ankle',
    i18nKey: 'overlay.boneAnkles',
    bones: ['LeftFoot', 'RightFoot'],
    side: 'left',
    cardLeft: 32,
    cardTop: 358,
    markers: [
      { x: 296, y: 382 },
      { x: 344, y: 382 },
    ],
  },
  {
    id: 'shoulders',
    i18nKey: 'overlay.boneShoulders',
    bones: ['LeftShoulder', 'RightShoulder'],
    side: 'right',
    cardLeft: 468,
    cardTop: 58,
    markers: [
      { x: 352, y: 145 },
      { x: 288, y: 145 },
    ],
  },
  {
    id: 'elbow',
    i18nKey: 'overlay.boneElbows',
    bones: ['LeftElbow', 'RightElbow'],
    side: 'right',
    cardLeft: 468,
    cardTop: 158,
    markers: [
      { x: 360, y: 198 },
      { x: 280, y: 198 },
    ],
  },
  {
    id: 'wrist',
    i18nKey: 'overlay.boneWrists',
    bones: ['LeftWrist', 'RightWrist'],
    side: 'right',
    cardLeft: 468,
    cardTop: 258,
    markers: [
      { x: 368, y: 238 },
      { x: 272, y: 238 },
    ],
  },
  {
    id: 'knee',
    i18nKey: 'overlay.boneKnees',
    bones: ['LeftKnee', 'RightKnee'],
    side: 'right',
    cardLeft: 468,
    cardTop: 358,
    markers: [
      { x: 340, y: 310 },
      { x: 300, y: 310 },
    ],
  },
] as const;

/** Exact `swift.ini` default bone state from WP-8 §8.2 */
export function createDefaultBoneSettings(): BoneSettingsState {
  return {
    Waist: 1,
    LeftHip: 0,
    RightHip: 0,
    LeftKnee: 1,
    RightKnee: 1,
    Chest: 1,
    LeftFoot: 1,
    RightFoot: 1,
    LeftShoulder: 0,
    RightShoulder: 0,
    LeftElbow: 1,
    RightElbow: 1,
    LeftWrist: 0,
    RightWrist: 0,
  };
}

export function createDefaultVstChromaKey(): VstChromaKeyConfig {
  return {
    enabled: false,
    algorithm: 3,
    applyStage: 1,
    keyColor: [1, 0.35, 0.37],
    similarity: 0.1,
    smoothness: 0.03,
    spill: 0,
    saturationGuard: 0.18,
    svWeight: 0.25,
    transparency: 1,
    debugView: 0,
    historyColors: [],
    edgeSmoothing: true,
  };
}

export function createDefaultBitrateMap(): Record<ResolutionPresetId, number> {
  return {
    smooth: 20,
    sd: 60,
    hd: 100,
    ultra: 150,
    uhd: 150,
    uhdplus: 150,
    legend: 150,
    legendplus: 150,
  };
}

export function createDefaultAudioSettings(platform: PlatformType): AudioSettings {
  return {
    mic: true,
    volume: platform === 'win32' ? 50 : 80,
    output: platform === 'darwin' ? 'hmd' : 'both',
    latency: 30,
    changeDefaultMic: true,
    micDenoise: true,
    desktopSpatialAudioEnabled: true,
  };
}

export function createDefaultGameSettings(): GameSettings {
  return {
    resolution: 'sd',
    bitrate: createDefaultBitrateMap(),
    autoBitrate: true,
    refreshRate: 72,
    frameBuffer: true,
    codec: 'avc',
    bitDepth: 8,
    asw: false,
    sharpenRate: 75,
    superResolution: false,
    gamma: 1,
    colorMode: 'default',
    handTracking: false,
    performancePanel: false,
  };
}

export function createDefaultLinuxSettings(): LinuxSettings {
  return {
    vrcftOscEnabled: false,
    vrcftOscPort: 9000,
    hdr10Enabled: false,
    pchEdge: 'disabled',
  };
}

export function createDefaultSettings(
  platform: PlatformType = 'linux',
  language: LocaleCode = 'zh-Hans-CN',
): Settings {
  return {
    game: createDefaultGameSettings(),
    desktop: {
      sharpenRate: 0,
      mipmapBias: -0.25,
      clipboard: false,
      privacyMode: false,
    },
    video: {
      resolution: 'sd',
      bitrate: createDefaultBitrateMap(),
      autoBitrate: true,
      refreshRate90Hz: false,
      frameBuffer: true,
      codec: 'hevc',
      asw: false,
      sharpenRate: 75,
    },
    audio: createDefaultAudioSettings(platform),
    general: {
      autoConnect: true,
      language,
      theme: 'light',
      loginItem: true,
      closeToTray: true,
      confirmWirelessConnect: true,
      trustedDevices: [],
      autoKmReverseControl: false,
    },
    lab: {
      quic: false,
      faceTrackingMode: 0,
      faceTrackingTransferProtocol: 0,
      bodyTracking: false,
      controllerSensitivity: 50,
      superResolution: false,
      gamma: 1,
      runtime: 'steamxr',
      developerMode: false,
      alpha: true,
      depth: false,
      dpvrMode: false,
      dpvrClarityMode: 3,
      dpvrColorMode: 'default',
      dpvrGamma: 1,
      vstChromaKey: createDefaultVstChromaKey(),
    },
    linux: createDefaultLinuxSettings(),
  };
}

export function getResolutionPreset(id: ResolutionPresetId): ResolutionPresetDef {
  for (const preset of RESOLUTION_PRESETS) {
    if (preset.id === id) {
      return preset;
    }
  }
  return {
    id: 'sd',
    perEyeWidth: 1920,
    recommendedBitrateMbps: 60,
    recommendedGpu: 'RTX 2070 / RX 5700-XT',
    requiresRiskModal: false,
    riskModalTier: 'none',
  };
}

/**
 * Extended AVC wired bitrate range (20..1000 Mbps) applies ONLY when
 * codec === 'avc' and resolution is neither 'smooth' nor 'sd'.
 */
export function isExtendedAvcBitrateActive(
  codec: CodecType,
  resolution: ResolutionPresetId,
): boolean {
  return codec === 'avc' && resolution !== 'smooth' && resolution !== 'sd';
}

export function getMaxBitrateMbps(codec: CodecType, resolution: ResolutionPresetId): number {
  return isExtendedAvcBitrateActive(codec, resolution)
    ? EXTENDED_AVC_MAX_BITRATE_MBPS
    : STANDARD_MAX_BITRATE_MBPS;
}

export type BitrateGuardDecision = 'none' | 'hint' | 'warning';

/**
 * Evaluates WP-9 §3.3 bitrate guard thresholds:
 * - Only fires when AVC extended range is active.
 * - `> 600` => `'warning'` (3-second mandatory countdown modal)
 * - `recommendedBitrate < value <= 600` => `'hint'` (one-time wired hint modal)
 */
export function evaluateBitrateGuard(
  codec: CodecType,
  resolution: ResolutionPresetId,
  valueMbps: number,
): BitrateGuardDecision {
  if (!isExtendedAvcBitrateActive(codec, resolution)) {
    return 'none';
  }
  if (valueMbps > HIGH_BITRATE_WARNING_THRESHOLD_MBPS) {
    return 'warning';
  }
  const preset = getResolutionPreset(resolution);
  if (valueMbps > preset.recommendedBitrateMbps) {
    return 'hint';
  }
  return 'none';
}

export function getCodecDropdownId(codec: CodecType, bitDepth: BitDepth): CodecDropdownId {
  if (codec === 'hevc' && bitDepth === 10) {
    return 'hevc10';
  }
  return codec;
}

export function codecDropdownToStored(id: CodecDropdownId): readonly [CodecType, BitDepth] {
  if (id === 'hevc10') {
    return ['hevc', 10] as const;
  }
  return [id, 8] as const;
}

export function getAudioOutputOptions(platform: PlatformType): readonly AudioOutputMode[] {
  return platform === 'darwin' ? (['hmd', 'pc'] as const) : (['hmd', 'pc', 'both'] as const);
}

/**
 * Defensively normalizes `vstChromaKey` so malformed disk JSON (`keyColor` / `historyColors`)
 * can never crash React rendering or `applySettingsMutation`.
 */
export function sanitizeVstChromaKey(raw: unknown): VstChromaKeyConfig {
  const def = createDefaultVstChromaKey();
  if (!raw || typeof raw !== 'object') {
    return def;
  }
  const obj = raw as Partial<VstChromaKeyConfig>;
  const toRgb = (v: unknown): RgbNormalized | null => {
    if (!Array.isArray(v) || v.length < 3) {
      return null;
    }
    const r = Number(v[0]);
    const g = Number(v[1]);
    const b = Number(v[2]);
    if (!Number.isFinite(r) || !Number.isFinite(g) || !Number.isFinite(b)) {
      return null;
    }
    const scale = r > 1 || g > 1 || b > 1 ? 255 : 1;
    const clamp01 = (n: number): number => Math.min(1, Math.max(0, n / scale));
    return [clamp01(r), clamp01(g), clamp01(b)];
  };
  const keyColor = toRgb(obj.keyColor) ?? def.keyColor;
  const historyColors: RgbNormalized[] = [];
  if (Array.isArray(obj.historyColors)) {
    for (const item of obj.historyColors) {
      const rgb = toRgb(item);
      if (rgb && historyColors.length < 10) {
        historyColors.push(rgb);
      }
    }
  }
  const numOr = (v: unknown, fallback: number): number =>
    typeof v === 'number' && Number.isFinite(v) ? v : fallback;
  return {
    enabled: typeof obj.enabled === 'boolean' ? obj.enabled : def.enabled,
    algorithm: numOr(obj.algorithm, def.algorithm),
    applyStage: numOr(obj.applyStage, def.applyStage),
    keyColor,
    similarity: numOr(obj.similarity, def.similarity),
    smoothness: numOr(obj.smoothness, def.smoothness),
    spill: numOr(obj.spill, def.spill),
    saturationGuard: numOr(obj.saturationGuard, def.saturationGuard),
    svWeight: numOr(obj.svWeight, def.svWeight),
    transparency: Math.min(1, Math.max(0, numOr(obj.transparency, def.transparency))),
    debugView: numOr(obj.debugView, def.debugView),
    historyColors,
    edgeSmoothing: typeof obj.edgeSmoothing === 'boolean' ? obj.edgeSmoothing : def.edgeSmoothing,
  };
}

export function isPchEdge(val: unknown): val is PchEdge {
  return (
    val === 'disabled' || val === 'left' || val === 'right' || val === 'top' || val === 'bottom'
  );
}

export function sanitizeLinuxSettings(raw: unknown): LinuxSettings {
  const def = createDefaultLinuxSettings();
  if (!raw || typeof raw !== 'object') {
    return def;
  }
  const obj = raw as Partial<LinuxSettings>;
  const rawPort =
    typeof obj.vrcftOscPort === 'number' && Number.isFinite(obj.vrcftOscPort)
      ? Math.round(obj.vrcftOscPort)
      : def.vrcftOscPort;
  const vrcftOscPort = rawPort >= 1 && rawPort <= 65535 ? rawPort : def.vrcftOscPort;
  const pchEdge: PchEdge = isPchEdge(obj.pchEdge) ? obj.pchEdge : def.pchEdge;
  return {
    vrcftOscEnabled:
      typeof obj.vrcftOscEnabled === 'boolean' ? obj.vrcftOscEnabled : def.vrcftOscEnabled,
    vrcftOscPort,
    hdr10Enabled: typeof obj.hdr10Enabled === 'boolean' ? obj.hdr10Enabled : def.hdr10Enabled,
    pchEdge,
  };
}

export function sanitizeIncomingSettings(incoming: Settings): Settings {
  return {
    ...incoming,
    lab: {
      ...incoming.lab,
      vstChromaKey: sanitizeVstChromaKey(incoming.lab.vstChromaKey),
    },
    linux: sanitizeLinuxSettings((incoming as Partial<Settings>).linux),
  };
}

/**
 * Immutable settings reducer applying single-key or paired-key mutations
 * matching `window.apis.updateSettings(fullSettings, section, keyPath, value)`.
 */
export function applySettingsMutation(
  prev: Settings,
  section: SettingsSection,
  keyPath: readonly string[],
  value: SettingMutationValue,
): Settings {
  const safeVst = sanitizeVstChromaKey(prev.lab.vstChromaKey);
  const next: Settings = {
    ...prev,
    game: { ...prev.game, bitrate: { ...prev.game.bitrate } },
    desktop: { ...prev.desktop },
    video: { ...prev.video, bitrate: { ...prev.video.bitrate } },
    audio: { ...prev.audio },
    general: {
      ...prev.general,
      trustedDevices: [...(prev.general.trustedDevices ?? [])],
    },
    lab: {
      ...prev.lab,
      vstChromaKey: {
        ...safeVst,
        keyColor: [...safeVst.keyColor] as RgbNormalized,
        historyColors: safeVst.historyColors.map((c) => [...c] as RgbNormalized),
      },
    },
    linux: sanitizeLinuxSettings((prev as Partial<Settings>).linux),
  };

  if (section === 'game') {
    if (keyPath[0] === 'bitrate' && keyPath[1]) {
      const resId = keyPath[1] as ResolutionPresetId;
      if (typeof value === 'number') {
        const maxB = getMaxBitrateMbps(next.game.codec, resId);
        next.game.bitrate[resId] = Math.min(maxB, Math.max(MIN_BITRATE_MBPS, Math.round(value)));
      }
      return next;
    }
    if (
      keyPath.length === 2 &&
      keyPath[0] === 'codec' &&
      keyPath[1] === 'bitDepth' &&
      Array.isArray(value)
    ) {
      const codec = value[0] as CodecType;
      const bitDepth = value[1] as BitDepth;
      next.game.codec = codec;
      next.game.bitDepth = codec === 'hevc' ? bitDepth : 8;
      // Clamp per-tier bitrates to new codec limit
      for (const preset of RESOLUTION_PRESETS) {
        const cap = getMaxBitrateMbps(next.game.codec, preset.id);
        if (next.game.bitrate[preset.id] > cap) {
          next.game.bitrate[preset.id] = cap;
        }
      }
      return next;
    }
    if (
      keyPath.length === 2 &&
      keyPath[0] === 'colorMode' &&
      keyPath[1] === 'gamma' &&
      Array.isArray(value)
    ) {
      next.game.colorMode = value[0] as ColorMode;
      next.game.gamma = Number(value[1]);
      return next;
    }
    const key = keyPath[0];
    if (key === 'resolution' && typeof value === 'string') {
      const resId = value as ResolutionPresetId;
      next.game.resolution = resId;
      const cap = getMaxBitrateMbps(next.game.codec, resId);
      if (next.game.bitrate[resId] > cap) {
        next.game.bitrate[resId] = cap;
      }
    } else if (key === 'autoBitrate' && typeof value === 'boolean') {
      next.game.autoBitrate = value;
    } else if (key === 'refreshRate' && typeof value === 'number') {
      next.game.refreshRate = value as RefreshRateHz;
    } else if (key === 'frameBuffer' && typeof value === 'boolean') {
      next.game.frameBuffer = value;
    } else if (key === 'asw' && typeof value === 'boolean') {
      next.game.asw = value;
    } else if (key === 'sharpenRate' && typeof value === 'number') {
      next.game.sharpenRate = Math.min(100, Math.max(0, Math.round(value)));
    } else if (key === 'superResolution' && typeof value === 'boolean') {
      next.game.superResolution = value;
    } else if (key === 'gamma' && typeof value === 'number') {
      next.game.gamma = Number(Math.min(1.5, Math.max(0.5, value)).toFixed(2));
    } else if (key === 'colorMode' && typeof value === 'string') {
      next.game.colorMode = value as ColorMode;
    } else if (key === 'handTracking' && typeof value === 'boolean') {
      next.game.handTracking = value;
    }
    return next;
  }

  if (section === 'desktop') {
    const key = keyPath[0];
    if (key === 'sharpenRate' && typeof value === 'number') {
      next.desktop.sharpenRate = Math.min(100, Math.max(0, Math.round(value)));
    } else if (key === 'mipmapBias' && typeof value === 'number') {
      next.desktop.mipmapBias = Number(Math.min(0.5, Math.max(-1, value)).toFixed(2));
    } else if (key === 'clipboard' && typeof value === 'boolean') {
      next.desktop.clipboard = value;
    } else if (key === 'privacyMode' && typeof value === 'boolean') {
      next.desktop.privacyMode = value;
    }
    return next;
  }

  if (section === 'audio') {
    const key = keyPath[0];
    if (key === 'mic' && typeof value === 'boolean') {
      next.audio.mic = value;
    } else if (key === 'volume' && typeof value === 'number') {
      next.audio.volume = Math.min(100, Math.max(0, Math.round(value)));
    } else if (key === 'output' && typeof value === 'string') {
      next.audio.output = value as AudioOutputMode;
    } else if (key === 'changeDefaultMic' && typeof value === 'boolean') {
      next.audio.changeDefaultMic = value;
    } else if (key === 'micDenoise' && typeof value === 'boolean') {
      next.audio.micDenoise = value;
    } else if (key === 'desktopSpatialAudioEnabled' && typeof value === 'boolean') {
      next.audio.desktopSpatialAudioEnabled = value;
    } else if (key === 'latency' && typeof value === 'number') {
      next.audio.latency = Math.min(100, Math.max(10, Math.round(value)));
    }
    return next;
  }

  if (section === 'general') {
    const key = keyPath[0];
    if (key === 'autoConnect' && typeof value === 'boolean') {
      next.general.autoConnect = value;
    } else if (key === 'language' && typeof value === 'string') {
      next.general.language = value as LocaleCode;
    } else if (key === 'theme' && (value === 'light' || value === 'dark')) {
      next.general.theme = value;
    } else if (key === 'loginItem' && typeof value === 'boolean') {
      next.general.loginItem = value;
    } else if (key === 'closeToTray' && typeof value === 'boolean') {
      next.general.closeToTray = value;
    } else if (key === 'confirmWirelessConnect' && typeof value === 'boolean') {
      next.general.confirmWirelessConnect = value;
    } else if (key === 'trustedDevices' && Array.isArray(value)) {
      const unique: string[] = [];
      for (const item of value) {
        if (typeof item === 'string' && item.trim().length > 0 && !unique.includes(item)) {
          unique.push(item);
        }
      }
      next.general.trustedDevices = unique;
    } else if (key === 'autoKmReverseControl' && typeof value === 'boolean') {
      next.general.autoKmReverseControl = value;
    }
    return next;
  }

  if (section === 'linux') {
    const key = keyPath[0];
    if (key === 'vrcftOscEnabled' && typeof value === 'boolean') {
      next.linux.vrcftOscEnabled = value;
    } else if (key === 'vrcftOscPort' && typeof value === 'number' && Number.isFinite(value)) {
      const rounded = Math.round(value);
      next.linux.vrcftOscPort = rounded >= 1 && rounded <= 65535 ? rounded : 9000;
    } else if (key === 'hdr10Enabled' && typeof value === 'boolean') {
      next.linux.hdr10Enabled = value;
    } else if (key === 'pchEdge' && isPchEdge(value)) {
      next.linux.pchEdge = value;
    }
    return next;
  }

  // section === 'lab'
  if (
    keyPath.length === 2 &&
    keyPath[0] === 'faceTrackingMode' &&
    keyPath[1] === 'faceTrackingTransferProtocol' &&
    Array.isArray(value)
  ) {
    next.lab.faceTrackingMode = value[0] as 0 | 1 | 4;
    next.lab.faceTrackingTransferProtocol = value[1] as 0 | 2;
    return next;
  }
  const key = keyPath[0];
  if (key === 'controllerSensitivity' && typeof value === 'number') {
    next.lab.controllerSensitivity = Math.min(100, Math.max(0, Math.round(value)));
  } else if (key === 'quic' && typeof value === 'boolean') {
    next.lab.quic = value;
  } else if (key === 'bodyTracking' && typeof value === 'boolean') {
    next.lab.bodyTracking = value;
  } else if (key === 'runtime' && typeof value === 'string') {
    next.lab.runtime = value as 'steamxr' | 'openxr';
  } else if (key === 'developerMode' && typeof value === 'boolean') {
    next.lab.developerMode = value;
  } else if (key === 'alpha' && typeof value === 'boolean') {
    next.lab.alpha = value;
  } else if (key === 'depth' && typeof value === 'boolean') {
    next.lab.depth = value;
  } else if (key === 'dpvrMode' && typeof value === 'boolean') {
    next.lab.dpvrMode = value;
  } else if (key === 'dpvrClarityMode' && typeof value === 'number') {
    next.lab.dpvrClarityMode = value as 1 | 2 | 3;
  } else if (key === 'dpvrColorMode' && typeof value === 'string') {
    next.lab.dpvrColorMode = value as ColorMode;
  } else if (key === 'dpvrGamma' && typeof value === 'number') {
    next.lab.dpvrGamma = Number(Math.min(1.5, Math.max(0.5, value)).toFixed(2));
  } else if (key === 'vstChromaKey' && typeof value === 'object' && 'keyColor' in value) {
    next.lab.vstChromaKey = value;
  }
  return next;
}

/**
 * Resets Game + Game-hosted Lab settings (preserving `lab.runtime`, `lab.developerMode`,
 * `lab.alpha`, `lab.depth` exactly per WP-9 §3.9, and including all 8 resolution tiers!).
 */
export function createGameResetSettings(current: Settings): Settings {
  return {
    ...current,
    game: createDefaultGameSettings(),
    lab: {
      ...current.lab,
      faceTrackingMode: 0,
      faceTrackingTransferProtocol: 0,
      controllerSensitivity: 50,
      dpvrMode: false,
      dpvrClarityMode: 3,
      dpvrColorMode: 'default',
      dpvrGamma: 1,
      vstChromaKey: createDefaultVstChromaKey(),
    },
  };
}

/** Resets Audio settings matching platform defaults (fixing WP-9 bug #2). */
export function createAudioResetSettings(current: Settings, platform: PlatformType): Settings {
  return {
    ...current,
    audio: createDefaultAudioSettings(platform),
  };
}

/**
 * Checks whether Game+Lab or Audio settings differ from clean defaults.
 * Fixes WP-9 upstream bugs #1 (`codec === 'avc'`), #2 (platform-aware audio volume/output),
 * and #3 (checks all 8 resolution bitrate tiers including `legend` and `legendplus`).
 */
export function isSettingsDirty(
  settings: Settings,
  scope: 'game' | 'audio',
  platform: PlatformType = 'linux',
): boolean {
  if (scope === 'audio') {
    const def = createDefaultAudioSettings(platform);
    const a = settings.audio;
    return (
      a.mic !== def.mic ||
      a.volume !== def.volume ||
      a.output !== def.output ||
      a.latency !== def.latency ||
      a.changeDefaultMic !== def.changeDefaultMic ||
      a.micDenoise !== def.micDenoise ||
      a.desktopSpatialAudioEnabled !== def.desktopSpatialAudioEnabled
    );
  }

  const defGame = createDefaultGameSettings();
  const defVst = createDefaultVstChromaKey();
  const g = settings.game;
  const l = settings.lab;

  const bitrateDiff = RESOLUTION_PRESETS.some(
    (preset) => g.bitrate[preset.id] !== defGame.bitrate[preset.id],
  );
  const vstDiff =
    l.vstChromaKey.enabled !== defVst.enabled ||
    Math.abs(l.vstChromaKey.similarity - defVst.similarity) > 1e-4 ||
    Math.abs(l.vstChromaKey.smoothness - defVst.smoothness) > 1e-4 ||
    Math.abs(l.vstChromaKey.transparency - defVst.transparency) > 1e-4 ||
    l.vstChromaKey.keyColor.some((c, i) => Math.abs(c - (defVst.keyColor[i] ?? 0)) > 1e-3);

  return (
    g.resolution !== defGame.resolution ||
    bitrateDiff ||
    g.autoBitrate !== defGame.autoBitrate ||
    g.refreshRate !== defGame.refreshRate ||
    g.codec !== defGame.codec ||
    g.bitDepth !== defGame.bitDepth ||
    g.asw !== defGame.asw ||
    g.frameBuffer !== defGame.frameBuffer ||
    g.sharpenRate !== defGame.sharpenRate ||
    g.superResolution !== defGame.superResolution ||
    Math.abs(g.gamma - defGame.gamma) > 1e-4 ||
    g.colorMode !== defGame.colorMode ||
    g.handTracking !== defGame.handTracking ||
    l.faceTrackingMode !== 0 ||
    l.faceTrackingTransferProtocol !== 0 ||
    l.controllerSensitivity !== 50 ||
    l.dpvrMode ||
    l.dpvrClarityMode !== 3 ||
    l.dpvrColorMode !== 'default' ||
    Math.abs(l.dpvrGamma - 1) > 1e-4 ||
    vstDiff
  );
}

/** Checks whether active SteamVR config differs from current Game settings (all 8 tiers). */
export function doesSteamVrConfigDiffer(
  game: GameSettings,
  activeCfg: SteamVrStreamingConfigSnapshot,
): boolean {
  return (
    game.resolution !== activeCfg.resolution ||
    game.bitrate[game.resolution] !== activeCfg.bitrate ||
    game.codec !== activeCfg.codec ||
    game.bitDepth !== activeCfg.bitDepth
  );
}

// ============================================================================
// Wire-Conformance Transform Helpers (WP-8 §6.1 & §8.3)
// ============================================================================

/** WP-8 §8.3: Both game and desktop sharpenRate cap at 0.95 when >= 95. */
export function normalizeSharpenRateForWire(percent: number): number {
  const clamped = Math.min(100, Math.max(0, percent));
  return clamped < 95 ? Number((clamped / 100).toFixed(4)) : 0.95;
}

/** WP-8 §8.3: Non-DPVR gamma scales by 0.9; DPVR sends raw dpvrGamma. */
export function normalizeGammaForWire(settings: Settings): number {
  if (settings.lab.dpvrMode) {
    return settings.lab.dpvrGamma;
  }
  return Number((0.9 * settings.game.gamma).toFixed(4));
}

/** WP-8 §8.3: controllerSensitivity sends Math.round(0.5 * value). */
export function normalizeControllerSensitivityForWire(percent: number): number {
  return Math.round(0.5 * Math.min(100, Math.max(0, percent)));
}

export interface ConnectConfigWirePayload {
  autoConnect: boolean;
  verification: boolean;
  token: string;
  confirmWirelessConnect: boolean;
  autoKmReverseControl: boolean;
}

/** WP-8 §6.1: Flat `connect` payload (verification: boolean, token: string — NOT nested!). */
export function buildConnectPayload(
  general: Settings['general'],
  guestMode: boolean,
  token = '',
): ConnectConfigWirePayload {
  return {
    autoConnect: general.autoConnect,
    verification: !guestMode,
    token: guestMode ? '' : token,
    confirmWirelessConnect: general.confirmWirelessConnect,
    autoKmReverseControl: general.autoKmReverseControl,
  };
}

// ============================================================================
// VST Chroma Key Color & Slider Math (WP-9 §3.8)
// ============================================================================

export function vstToleranceToSimilarity(toleranceUi: number): number {
  const clamped = Math.min(100, Math.max(0, toleranceUi));
  return Number(((clamped / 100) * 0.6).toFixed(4));
}

export function vstSimilarityToTolerance(similarity: number): number {
  return Math.round(Math.min(100, Math.max(0, (similarity / 0.6) * 100)));
}

export function vstSmoothToSmoothness(smoothUi: number): {
  smoothness: number;
  edgeSmoothing: boolean;
} {
  const clamped = Math.min(100, Math.max(0, smoothUi));
  const smoothness = Math.max(1e-4, Number(((clamped / 100) * 0.3).toFixed(4)));
  return {
    smoothness,
    edgeSmoothing: smoothness > 1e-4,
  };
}

export function vstSmoothnessToSmooth(smoothness: number): number {
  if (smoothness <= 1e-4) {
    return 0;
  }
  return Math.round(Math.min(100, Math.max(0, (smoothness / 0.3) * 100)));
}

export function normalizedRgbToBytes(rgb: RgbNormalized): readonly [number, number, number] {
  return [
    Math.round(Math.min(1, Math.max(0, rgb[0])) * 255),
    Math.round(Math.min(1, Math.max(0, rgb[1])) * 255),
    Math.round(Math.min(1, Math.max(0, rgb[2])) * 255),
  ] as const;
}

export function bytesToNormalizedRgb(r: number, g: number, b: number): RgbNormalized {
  return [
    Number((Math.min(255, Math.max(0, r)) / 255).toFixed(4)),
    Number((Math.min(255, Math.max(0, g)) / 255).toFixed(4)),
    Number((Math.min(255, Math.max(0, b)) / 255).toFixed(4)),
  ] as const;
}

export function normalizedRgbToHex(rgb: RgbNormalized): string {
  const [r, g, b] = normalizedRgbToBytes(rgb);
  const toHex = (n: number): string => n.toString(16).padStart(2, '0').toUpperCase();
  return `#${toHex(r)}${toHex(g)}${toHex(b)}`;
}

export function rgbNormalizedToHsv(rgb: RgbNormalized): { h: number; s: number; v: number } {
  const [r, g, b] = rgb;
  const max = Math.max(r, g, b);
  const min = Math.min(r, g, b);
  const d = max - min;
  let h = 0;
  if (d > 1e-6) {
    if (max === r) {
      h = ((g - b) / d + (g < b ? 6 : 0)) * 60;
    } else if (max === g) {
      h = ((b - r) / d + 2) * 60;
    } else {
      h = ((r - g) / d + 4) * 60;
    }
  }
  const s = max <= 1e-6 ? 0 : d / max;
  return { h: Math.round(h) % 360, s, v: max };
}

export function hsvToRgbNormalized(h: number, s: number, v: number): RgbNormalized {
  const hue = ((h % 360) + 360) % 360;
  const sat = Math.min(1, Math.max(0, s));
  const val = Math.min(1, Math.max(0, v));
  const c = val * sat;
  const x = c * (1 - Math.abs(((hue / 60) % 2) - 1));
  const m = val - c;
  let rp = 0;
  let gp = 0;
  let bp = 0;
  if (hue < 60) {
    rp = c;
    gp = x;
  } else if (hue < 120) {
    rp = x;
    gp = c;
  } else if (hue < 180) {
    gp = c;
    bp = x;
  } else if (hue < 240) {
    gp = x;
    bp = c;
  } else if (hue < 300) {
    rp = x;
    bp = c;
  } else {
    rp = c;
    bp = x;
  }
  return [
    Number((rp + m).toFixed(4)),
    Number((gp + m).toFixed(4)),
    Number((bp + m).toFixed(4)),
  ] as const;
}

export function colorsClose(a: RgbNormalized, b: RgbNormalized): boolean {
  const [ar, ag, ab] = normalizedRgbToBytes(a);
  const [br, bg, bb] = normalizedRgbToBytes(b);
  return Math.abs(ar - br) <= 2 && Math.abs(ag - bg) <= 2 && Math.abs(ab - bb) <= 2;
}

/** Prepends color to deduplicated history list capped at 10 slots (WP-9 §3.8). */
export function prependVstHistoryColor(
  history: readonly RgbNormalized[],
  color: RgbNormalized,
): RgbNormalized[] {
  const deduped = history.filter((entry) => !colorsClose(entry, color));
  return [color, ...deduped].slice(0, MAX_VST_HISTORY_COLORS);
}

// ============================================================================
// Display & Device Formatting Helpers (WP-9 §4.4)
// ============================================================================

export function normalizeDeviceName(rawName: string): string {
  const trimmed = rawName.trim();
  const lower = trimmed.toLowerCase();
  if (lower === 'swan') {
    return 'PICO Space Pro';
  }
  if (trimmed.toUpperCase() === 'SPARROW') {
    return 'PICO 4 Ultra';
  }
  return trimmed.replace(/Pico/g, 'PICO');
}

export function parseProtoInt64(value: ProtoInt64 | undefined): number | null {
  if (value === undefined) {
    return null;
  }
  if (typeof value === 'number') {
    return Number.isFinite(value) ? value : null;
  }
  const trimmed = value.trim();
  if (!trimmed) {
    return null;
  }
  const parsed = Number(trimmed);
  return Number.isFinite(parsed) ? parsed : null;
}

export function isDesktopStreamingContentType(contentType: string | number | undefined): boolean {
  return contentType === 'kStreamingContentDesktop' || contentType === 1 || contentType === '1';
}

export function formatBitrateKbps(kbps: ProtoInt64 | undefined): string {
  const numeric = parseProtoInt64(kbps);
  if (numeric === null || numeric < 0) {
    return 'N/A';
  }
  if (numeric >= 1024) {
    return `${Math.round(numeric / 1024)} Mbps`;
  }
  return `${Math.round(numeric)} Kbps`;
}

function isPrintableAsciiWithOptionalTrailingNul(bytes: string): boolean {
  const stripped = bytes.replace(/\0+$/g, '');
  if (!stripped) {
    return false;
  }
  for (let i = 0; i < stripped.length; i += 1) {
    const code = stripped.charCodeAt(i);
    if (code < 0x20 || code > 0x7e) {
      return false;
    }
  }
  return true;
}

function decodeBase64Uint64LittleEndian(binary: string): string | null {
  if (binary.length !== 8) {
    return null;
  }
  const buf = new ArrayBuffer(8);
  const view = new DataView(buf);
  for (let i = 0; i < 8; i += 1) {
    view.setUint8(i, binary.charCodeAt(i) & 0xff);
  }
  return view.getBigUint64(0, true).toString(10);
}

/**
 * Decodes `VideoStreamStatisticData.description` (`bytes` in proto3):
 * - Base64-encoded printable ASCII display IDs (stripping trailing NULs), e.g. `"RFAtMQ==" -> "DP-1"`
 * - Base64-encoded raw 8-byte little-endian uint64 display IDs
 * - Plain raw display ID strings (e.g. `"DP-1"`, `"1001"`) passed directly
 */
export function decodeDisplayIdBase64(encoded: string | undefined): string {
  if (!encoded) {
    return '';
  }
  const trimmed = encoded.replace(/\0+$/g, '').trim();
  if (!trimmed) {
    return '';
  }
  const base64Candidate =
    trimmed.length >= 4 && trimmed.length % 4 === 0 && /^[A-Za-z0-9+/]+={0,2}$/.test(trimmed);
  if (base64Candidate) {
    try {
      const decoded = atob(trimmed);
      if (isPrintableAsciiWithOptionalTrailingNul(decoded)) {
        return decoded.replace(/\0+$/g, '').trim();
      }
      const asUint64 = decodeBase64Uint64LittleEndian(decoded);
      if (asUint64 !== null) {
        return asUint64;
      }
    } catch {
      // Fall through to raw string
    }
  }
  return trimmed;
}

/**
 * Matches a display ID from `DesktopStreamingHmdEvent.display_id` against
 * `UpdateDesktopStreamingStatisticsEvent.video_stream_stats[].description`,
 * supporting raw string/numeric IDs, base64-encoded ASCII IDs, and base64 64-bit binary IDs.
 */
export function matchVideoStreamStatForDisplay(
  stats: readonly VideoStreamStat[] | undefined,
  displayId: string | number | undefined,
): VideoStreamStat | undefined {
  if (!stats || stats.length === 0 || displayId === undefined) {
    return undefined;
  }
  const target = String(displayId).replace(/\0+$/g, '').trim();
  if (!target) {
    return undefined;
  }
  for (const stat of stats) {
    const raw = stat.description?.replace(/\0+$/g, '').trim() ?? '';
    if (!raw) {
      continue;
    }
    if (raw === target) {
      return stat;
    }
    if (decodeDisplayIdBase64(raw) === target) {
      return stat;
    }
  }
  return undefined;
}

export interface DesktopTelemetrySummary {
  bitrateKbps: number | null;
  bitrateLimitKbps: number | null;
  frameRate: number | null;
  encodeTimeMs: number | null;
  transportDelayMs: number | null;
  decodeTimeMs: number | null;
  totalDelayMs: number | null;
  gameRenderTimeMs: number | null;
}

/**
 * Normalizes `UpdateDesktopStreamingStatisticsEvent` proto3 JSON fields
 * (handling both int64-as-string and numeric representations, with fallback to
 * `video_stream_stats[0]` when top-level aggregates are omitted).
 */
export function extractDesktopTelemetrySummary(
  stats: DesktopStreamingStats | null,
): DesktopTelemetrySummary {
  if (!stats) {
    return {
      bitrateKbps: null,
      bitrateLimitKbps: null,
      frameRate: null,
      encodeTimeMs: null,
      transportDelayMs: null,
      decodeTimeMs: null,
      totalDelayMs: null,
      gameRenderTimeMs: null,
    };
  }

  const streamStats = stats.video_stream_stats ?? [];
  const firstStream = streamStats[0];

  const sumLimit = streamStats.reduce((sum, item) => {
    const val = parseProtoInt64(item.bitrate_kbps);
    return sum + (val !== null && val > 0 ? val : 0);
  }, 0);

  const pickPositiveOrPresent = (
    top: ProtoInt64 | undefined,
    nested: ProtoInt64 | undefined,
  ): number | null => {
    const topNum = parseProtoInt64(top);
    if (topNum !== null && topNum > 0) {
      return topNum;
    }
    const nestedNum = parseProtoInt64(nested);
    if (nestedNum !== null && nestedNum > 0) {
      return nestedNum;
    }
    return topNum ?? nestedNum;
  };

  // Top-level `bitrate_kbps` is measured throughput (may be 0 on static frames);
  // `video_stream_stats[].bitrate_kbps` reports stream ceiling/target, so only
  // fall back to `firstStream` when top-level `bitrate_kbps` is absent.
  const topBitrate = parseProtoInt64(stats.bitrate_kbps);
  const bitrateKbps = topBitrate !== null ? topBitrate : parseProtoInt64(firstStream?.bitrate_kbps);
  const frameRate = pickPositiveOrPresent(stats.frame_rate, firstStream?.frame_rate);
  const encodeTimeMs = pickPositiveOrPresent(stats.encode_time_cost, firstStream?.encode_time_cost);
  const transportDelayMs = pickPositiveOrPresent(
    stats.transport_delay,
    firstStream?.transport_delay,
  );
  const decodeTimeMs = pickPositiveOrPresent(stats.decode_time_cost, firstStream?.decode_time_cost);
  const gameRenderTimeMs = pickPositiveOrPresent(
    stats.game_render_time_cost,
    firstStream?.game_render_time_cost,
  );
  const rawTotalDelay = pickPositiveOrPresent(stats.total_delay, firstStream?.total_delay);
  const computedSum =
    encodeTimeMs !== null || transportDelayMs !== null || decodeTimeMs !== null
      ? (encodeTimeMs ?? 0) + (transportDelayMs ?? 0) + (decodeTimeMs ?? 0)
      : null;

  return {
    bitrateKbps,
    bitrateLimitKbps: sumLimit > 0 ? sumLimit : null,
    frameRate,
    encodeTimeMs,
    transportDelayMs,
    decodeTimeMs,
    totalDelayMs: rawTotalDelay !== null && rawTotalDelay > 0 ? rawTotalDelay : computedSum,
    gameRenderTimeMs,
  };
}

export interface BatteryState {
  readonly headset: number | null;
  readonly leftController: number | null;
  readonly rightController: number | null;
}

export function areBatteryStatesEqual(prev: BatteryState, next: BatteryState): boolean {
  return (
    prev.headset === next.headset &&
    prev.leftController === next.leftController &&
    prev.rightController === next.rightController
  );
}

function sameOptionalProtoInt64(a: ProtoInt64 | undefined, b: ProtoInt64 | undefined): boolean {
  if (a === b) {
    return true;
  }
  const numA = parseProtoInt64(a);
  const numB = parseProtoInt64(b);
  if (numA !== null || numB !== null) {
    return numA === numB;
  }
  return (a ?? '') === (b ?? '');
}

function areVideoStreamStatsEqual(
  a: readonly VideoStreamStat[] | undefined,
  b: readonly VideoStreamStat[] | undefined,
): boolean {
  if (a === b) {
    return true;
  }
  const listA = a ?? [];
  const listB = b ?? [];
  if (listA.length !== listB.length) {
    return false;
  }
  for (let i = 0; i < listA.length; i += 1) {
    const itemA = listA[i];
    const itemB = listB[i];
    if (!itemA || !itemB) {
      return false;
    }
    if (
      (itemA.description ?? '') !== (itemB.description ?? '') ||
      !sameOptionalProtoInt64(itemA.bitrate_kbps, itemB.bitrate_kbps) ||
      !sameOptionalProtoInt64(itemA.frame_rate, itemB.frame_rate) ||
      !sameOptionalProtoInt64(itemA.width, itemB.width) ||
      !sameOptionalProtoInt64(itemA.height, itemB.height) ||
      !sameOptionalProtoInt64(itemA.total_delay, itemB.total_delay) ||
      !sameOptionalProtoInt64(itemA.game_render_time_cost, itemB.game_render_time_cost) ||
      !sameOptionalProtoInt64(itemA.encode_time_cost, itemB.encode_time_cost) ||
      !sameOptionalProtoInt64(itemA.decode_time_cost, itemB.decode_time_cost) ||
      !sameOptionalProtoInt64(itemA.transport_delay, itemB.transport_delay)
    ) {
      return false;
    }
  }
  return true;
}

/**
 * Structural equality for `DesktopStreamingStats` snapshots (normalizing int64-as-string vs
 * numeric wire encodings) so identical 1 Hz telemetry ticks preserve the prior object reference.
 */
export function areDesktopStreamingStatsEqual(
  prev: DesktopStreamingStats | null,
  next: DesktopStreamingStats | null,
): boolean {
  if (prev === next) {
    return true;
  }
  if (!prev || !next) {
    return false;
  }
  const sameContent =
    prev.content_type === next.content_type ||
    (isDesktopStreamingContentType(prev.content_type) &&
      isDesktopStreamingContentType(next.content_type));
  return (
    sameContent &&
    (prev.gpu_device_type ?? '') === (next.gpu_device_type ?? '') &&
    sameOptionalProtoInt64(prev.bitrate_kbps, next.bitrate_kbps) &&
    sameOptionalProtoInt64(prev.frame_rate, next.frame_rate) &&
    sameOptionalProtoInt64(prev.total_delay, next.total_delay) &&
    sameOptionalProtoInt64(prev.game_render_time_cost, next.game_render_time_cost) &&
    sameOptionalProtoInt64(prev.encode_time_cost, next.encode_time_cost) &&
    sameOptionalProtoInt64(prev.decode_time_cost, next.decode_time_cost) &&
    sameOptionalProtoInt64(prev.transport_delay, next.transport_delay) &&
    areVideoStreamStatsEqual(prev.video_stream_stats, next.video_stream_stats)
  );
}

function sameOptionalArray(
  a: readonly (string | number)[] | undefined,
  b: readonly (string | number)[] | undefined,
): boolean {
  if (a === b) {
    return true;
  }
  const listA = a ?? [];
  const listB = b ?? [];
  if (listA.length !== listB.length) {
    return false;
  }
  for (let i = 0; i < listA.length; i += 1) {
    if (String(listA[i]) !== String(listB[i])) {
      return false;
    }
  }
  return true;
}

export function areHmdEventsEqual(
  prev: DesktopStreamingHmdEvent | null,
  next: DesktopStreamingHmdEvent | null,
): boolean {
  if (prev === next) {
    return true;
  }
  if (!prev || !next) {
    return false;
  }
  return (
    (prev.wireless_channel ?? '') === (next.wireless_channel ?? '') &&
    (prev.wireless_frequency ?? '') === (next.wireless_frequency ?? '') &&
    (prev.wireless_speed ?? '') === (next.wireless_speed ?? '') &&
    (prev.wireless_rssi ?? '') === (next.wireless_rssi ?? '') &&
    (prev.usb_speed ?? '') === (next.usb_speed ?? '') &&
    (prev.usb_type ?? '') === (next.usb_type ?? '') &&
    sameOptionalArray(prev.display_names, next.display_names) &&
    sameOptionalArray(prev.display_id, next.display_id)
  );
}

/**
 * Anti-flicker merge for incoming `UpdateDesktopStreamingStatisticsEvent` snapshots:
 * carries forward last valid GPU, desktop content_type, stream list, and numeric metrics
 * when partial updates omit fields, and returns `prev` unchanged when nothing differs.
 */
export function mergeDesktopStreamingStats(
  prev: DesktopStreamingStats | null,
  next: DesktopStreamingStats,
): DesktopStreamingStats {
  if (!prev) {
    return next;
  }
  const pickField = (
    nextVal: ProtoInt64 | undefined,
    prevVal: ProtoInt64 | undefined,
  ): ProtoInt64 | undefined => (parseProtoInt64(nextVal) !== null ? nextVal : prevVal);
  const nextContent =
    next.content_type !== undefined && next.content_type !== '' && next.content_type !== 0
      ? next.content_type
      : isDesktopStreamingContentType(prev.content_type)
        ? prev.content_type
        : next.content_type;
  const nextGpu = next.gpu_device_type?.trim() ? next.gpu_device_type : prev.gpu_device_type;
  const nextStreams =
    Array.isArray(next.video_stream_stats) && next.video_stream_stats.length > 0
      ? next.video_stream_stats
      : prev.video_stream_stats;
  const merged: DesktopStreamingStats = {};
  const setNum = (
    key:
      | 'bitrate_kbps'
      | 'frame_rate'
      | 'total_delay'
      | 'game_render_time_cost'
      | 'encode_time_cost'
      | 'decode_time_cost'
      | 'transport_delay',
  ): void => {
    const val = pickField(next[key], prev[key]);
    if (val !== undefined) {
      merged[key] = val;
    }
  };
  setNum('bitrate_kbps');
  setNum('frame_rate');
  setNum('total_delay');
  setNum('game_render_time_cost');
  setNum('encode_time_cost');
  setNum('decode_time_cost');
  setNum('transport_delay');
  if (nextStreams !== undefined) {
    merged.video_stream_stats = nextStreams;
  }
  if (nextContent !== undefined) {
    merged.content_type = nextContent;
  }
  if (nextGpu !== undefined) {
    merged.gpu_device_type = nextGpu;
  }
  return areDesktopStreamingStatsEqual(prev, merged) ? prev : merged;
}

export function isUltraSilhouetteDevice(deviceName: string): boolean {
  const upper = deviceName.toUpperCase();
  return upper.includes('4 ULTRA') || upper.includes('SPARROW');
}

export function areControllerPosesEqual(a: ControllerPose, b: ControllerPose, eps = 1e-4): boolean {
  return (
    Math.abs(a.x - b.x) < eps &&
    Math.abs(a.y - b.y) < eps &&
    Math.abs(a.z - b.z) < eps &&
    Math.abs(a.pitch - b.pitch) < eps &&
    Math.abs(a.yaw - b.yaw) < eps &&
    Math.abs(a.roll - b.roll) < eps
  );
}

export function isControllerPoseZero(pose: ControllerPose): boolean {
  return areControllerPosesEqual(pose, ZERO_CONTROLLER_POSE);
}
