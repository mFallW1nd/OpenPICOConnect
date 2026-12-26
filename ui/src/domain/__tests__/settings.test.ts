import { describe, expect, it } from 'vitest';
import {
  applySettingsMutation,
  areBatteryStatesEqual,
  areControllerPosesEqual,
  areDesktopStreamingStatsEqual,
  areHmdEventsEqual,
  BONE_TOGGLE_DEFS,
  buildConnectPayload,
  CONTROLLER_POSE_PRESETS,
  createAudioResetSettings,
  createDefaultSettings,
  createGameResetSettings,
  decodeDisplayIdBase64,
  doesSteamVrConfigDiffer,
  evaluateBitrateGuard,
  extractDesktopTelemetrySummary,
  formatBitrateKbps,
  getAudioOutputOptions,
  getMaxBitrateMbps,
  hsvToRgbNormalized,
  isDesktopStreamingContentType,
  isSettingsDirty,
  matchVideoStreamStatForDisplay,
  mergeDesktopStreamingStats,
  normalizeControllerSensitivityForWire,
  normalizeDeviceName,
  normalizeGammaForWire,
  normalizeSharpenRateForWire,
  parseProtoInt64,
  prependVstHistoryColor,
  RESOLUTION_PRESETS,
  rgbNormalizedToHsv,
  sanitizeVstChromaKey,
  SUPPORTED_LOCALES,
  VST_COLOR_PRESETS,
  vstSimilarityToTolerance,
  vstSmoothnessToSmooth,
  vstSmoothToSmoothness,
  vstToleranceToSimilarity,
} from '../settings';
import { enUS } from '../../i18n/en-US';

describe('WP-9 & WP-8 Settings Schema, Presets & Wire Serializers', () => {
  it('defines all 8 resolution presets with exact per-eye dimensions and UHD/UHD+ risk flags', () => {
    expect(RESOLUTION_PRESETS.map((p) => [p.id, p.perEyeWidth, p.recommendedBitrateMbps])).toEqual([
      ['smooth', 1728, 20],
      ['sd', 1920, 60],
      ['hd', 2208, 100],
      ['ultra', 2592, 150],
      ['uhd', 3120, 150],
      ['uhdplus', 3480, 150],
      ['legend', 4320, 150],
      ['legendplus', 5184, 150],
    ]);
    expect(RESOLUTION_PRESETS.filter((p) => p.requiresRiskModal).map((p) => p.id)).toEqual([
      'uhd',
      'uhdplus',
      'legend',
      'legendplus',
    ]);
    expect(SUPPORTED_LOCALES).toHaveLength(13);
    expect(VST_COLOR_PRESETS).toHaveLength(7);
    expect(CONTROLLER_POSE_PRESETS).toHaveLength(5);
    expect(BONE_TOGGLE_DEFS).toHaveLength(8);
  });

  it('enforces exact AVC 1000 Mbps vs HEVC/AV1 600 Mbps caps and bitrate guard thresholds', () => {
    expect(getMaxBitrateMbps('avc', 'smooth')).toBe(600);
    expect(getMaxBitrateMbps('avc', 'sd')).toBe(600);
    expect(getMaxBitrateMbps('avc', 'hd')).toBe(1000);
    expect(getMaxBitrateMbps('avc', 'legendplus')).toBe(1000);
    expect(getMaxBitrateMbps('hevc', 'hd')).toBe(600);
    expect(getMaxBitrateMbps('av1', 'ultra')).toBe(600);

    expect(evaluateBitrateGuard('avc', 'hd', 100)).toBe('none');
    expect(evaluateBitrateGuard('avc', 'hd', 150)).toBe('hint');
    expect(evaluateBitrateGuard('avc', 'hd', 600)).toBe('hint');
    expect(evaluateBitrateGuard('avc', 'hd', 601)).toBe('warning');
    expect(evaluateBitrateGuard('hevc', 'hd', 550)).toBe('none');
  });

  it('implements exact WP-8 wire serialization transforms', () => {
    // sharpenRate caps at 0.95 when >= 95
    expect(normalizeSharpenRateForWire(0)).toBe(0);
    expect(normalizeSharpenRateForWire(75)).toBe(0.75);
    expect(normalizeSharpenRateForWire(94)).toBe(0.94);
    expect(normalizeSharpenRateForWire(95)).toBe(0.95);
    expect(normalizeSharpenRateForWire(100)).toBe(0.95);

    // gamma: 0.9 * game.gamma vs raw dpvrGamma
    const defaults = createDefaultSettings('linux');
    expect(normalizeGammaForWire(defaults)).toBe(0.9);
    const dpvrOn = applySettingsMutation(
      applySettingsMutation(defaults, 'lab', ['dpvrMode'], true),
      'lab',
      ['dpvrGamma'],
      1.25,
    );
    expect(normalizeGammaForWire(dpvrOn)).toBe(1.25);

    // controllerSensitivity: Math.round(0.5 * val)
    expect(normalizeControllerSensitivityForWire(50)).toBe(25);
    expect(normalizeControllerSensitivityForWire(75)).toBe(38);

    // Flat connect payload (verification boolean + token string)
    expect(buildConnectPayload(defaults.general, true, 'ignored')).toEqual({
      autoConnect: true,
      verification: false,
      token: '',
      confirmWirelessConnect: true,
      autoKmReverseControl: false,
    });
    expect(buildConnectPayload(defaults.general, false, 'tok_123')).toEqual({
      autoConnect: true,
      verification: true,
      token: 'tok_123',
      confirmWirelessConnect: true,
      autoKmReverseControl: false,
    });
  });

  it('implements VST chroma key slider conversions, HSV math, and 10-slot deduplicated history', () => {
    expect(vstToleranceToSimilarity(100)).toBe(0.6);
    expect(vstSimilarityToTolerance(0.1)).toBe(17);

    expect(vstSmoothToSmoothness(0)).toEqual({ smoothness: 1e-4, edgeSmoothing: false });
    expect(vstSmoothToSmoothness(10)).toEqual({ smoothness: 0.03, edgeSmoothing: true });
    expect(vstSmoothnessToSmooth(0.03)).toBe(10);
    expect(vstSmoothnessToSmooth(1e-4)).toBe(0);

    const hsv = rgbNormalizedToHsv([0.16, 0.78, 0.44]);
    const roundTrip = hsvToRgbNormalized(hsv.h, hsv.s, hsv.v);
    expect(roundTrip[0]).toBeCloseTo(0.16, 1);
    expect(roundTrip[1]).toBeCloseTo(0.78, 1);
    expect(roundTrip[2]).toBeCloseTo(0.44, 1);

    let history: readonly (readonly [number, number, number])[] = [];
    for (let i = 0; i < 12; i += 1) {
      history = prependVstHistoryColor(history, [i / 12, 0.5, 0.2]);
    }
    expect(history).toHaveLength(10);
    // Dedup moves existing entry to front without exceeding 10
    const deduped = prependVstHistoryColor(history, history[5] ?? [0, 0, 0]);
    expect(deduped).toHaveLength(10);
    expect(deduped[0]).toEqual(history[5]);
  });

  it('fixes ALL 5 upstream WP-9 bugs and Linux platform conditionals', () => {
    // Bug #1: Game dirty-check uses 'avc' default (not 'hevc')
    const linuxDefaults = createDefaultSettings('linux');
    expect(isSettingsDirty(linuxDefaults, 'game', 'linux')).toBe(false);

    // Bug #2 & ADR-0004 Linux parity: Audio defaults & dirty-check match all 3 platforms
    // (linux: 80/'both', darwin: 80/'hmd', win32: 50/'both')
    const darwinDefaults = createDefaultSettings('darwin');
    const win32Defaults = createDefaultSettings('win32');
    expect(linuxDefaults.audio.volume).toBe(80);
    expect(linuxDefaults.audio.output).toBe('both');
    expect(darwinDefaults.audio.volume).toBe(80);
    expect(darwinDefaults.audio.output).toBe('hmd');
    expect(win32Defaults.audio.volume).toBe(50);
    expect(win32Defaults.audio.output).toBe('both');
    expect(isSettingsDirty(linuxDefaults, 'audio', 'linux')).toBe(false);
    expect(isSettingsDirty(darwinDefaults, 'audio', 'darwin')).toBe(false);
    expect(isSettingsDirty(win32Defaults, 'audio', 'win32')).toBe(false);
    expect(getAudioOutputOptions('linux')).toEqual(['hmd', 'pc', 'both']);
    expect(getAudioOutputOptions('darwin')).toEqual(['hmd', 'pc']);

    // Bug #3: legend & legendplus included in dirty-check, SteamVR diff, and reset
    const legendEdited = applySettingsMutation(
      applySettingsMutation(linuxDefaults, 'game', ['resolution'], 'legendplus'),
      'game',
      ['bitrate', 'legendplus'],
      720,
    );
    expect(isSettingsDirty(legendEdited, 'game', 'linux')).toBe(true);
    expect(
      doesSteamVrConfigDiffer(legendEdited.game, {
        resolution: 'legendplus',
        bitrate: 150,
        codec: 'avc',
        bitDepth: 8,
      }),
    ).toBe(true);

    // Reset preserves lab.runtime and lab.developerMode while resetting all 8 tiers
    const withDev = applySettingsMutation(
      applySettingsMutation(legendEdited, 'lab', ['runtime'], 'openxr'),
      'lab',
      ['developerMode'],
      true,
    );
    const resetGame = createGameResetSettings(withDev);
    expect(resetGame.game.resolution).toBe('sd');
    expect(resetGame.game.bitrate.legendplus).toBe(150);
    expect(resetGame.lab.runtime).toBe('openxr');
    expect(resetGame.lab.developerMode).toBe(true);
    expect(isSettingsDirty(resetGame, 'game', 'linux')).toBe(false);

    // Audio reset matches platform defaults (including audio.latency & game.autoBitrate dirty checks)
    const loudAudio = applySettingsMutation(linuxDefaults, 'audio', ['volume'], 92);
    expect(isSettingsDirty(loudAudio, 'audio', 'linux')).toBe(true);
    expect(isSettingsDirty(createAudioResetSettings(loudAudio, 'linux'), 'audio', 'linux')).toBe(
      false,
    );
    const delayedAudio = applySettingsMutation(linuxDefaults, 'audio', ['latency'], 80);
    expect(isSettingsDirty(delayedAudio, 'audio', 'linux')).toBe(true);
    const manualAbrGame = applySettingsMutation(linuxDefaults, 'game', ['autoBitrate'], false);
    expect(isSettingsDirty(manualAbrGame, 'game', 'linux')).toBe(true);
    const darkGeneral = applySettingsMutation(linuxDefaults, 'general', ['theme'], 'dark');
    expect(darkGeneral.general.theme).toBe('dark');

    // Bug #5: English wireless translation fixed
    expect(enUS.connected.wirelessNetwork).toBe('Wireless Connection');
    expect(enUS.connect.guideWifiTitle).toBe('Wireless Connection');
  });

  it('normalizes device names, formats bitrates, parses proto3 int64 strings, and matches raw/base64 display IDs', () => {
    expect(normalizeDeviceName('swan')).toBe('PICO Space Pro');
    expect(normalizeDeviceName('SPARROW')).toBe('PICO 4 Ultra');
    expect(normalizeDeviceName('Pico 4 Pro')).toBe('PICO 4 Pro');

    expect(formatBitrateKbps(512)).toBe('512 Kbps');
    expect(formatBitrateKbps('61440')).toBe('60 Mbps');
    expect(formatBitrateKbps(undefined)).toBe('N/A');

    expect(parseProtoInt64('51200')).toBe(51200);
    expect(parseProtoInt64(90)).toBe(90);
    expect(parseProtoInt64('')).toBeNull();
    expect(parseProtoInt64(undefined)).toBeNull();

    expect(isDesktopStreamingContentType('kStreamingContentDesktop')).toBe(true);
    expect(isDesktopStreamingContentType(1)).toBe(true);
    expect(isDesktopStreamingContentType('kStreamingContentSteamVRApp')).toBe(false);

    // Base64 ASCII, raw decimal ID, and 8-byte little-endian uint64 base64
    expect(decodeDisplayIdBase64(btoa('DP-1\0\0'))).toBe('DP-1');
    expect(decodeDisplayIdBase64('1001')).toBe('1001');
    const le8 = new Uint8Array(8);
    new DataView(le8.buffer).setBigUint64(0, 4294967297n, true);
    const b64Le8 = btoa(String.fromCharCode(...le8));
    expect(decodeDisplayIdBase64(b64Le8)).toBe('4294967297');

    const streamStats = [
      {
        description: btoa('DP-1\0'),
        width: '3840',
        height: '2160',
        frame_rate: '90',
        bitrate_kbps: '61440',
      },
      {
        description: '1001',
        width: '2560',
        height: '1440',
        frame_rate: '90',
        bitrate_kbps: '40960',
      },
      {
        description: b64Le8,
        width: '1920',
        height: '1080',
        frame_rate: '60',
        bitrate_kbps: '20480',
      },
    ];
    expect(matchVideoStreamStatForDisplay(streamStats, 'DP-1')?.width).toBe('3840');
    expect(matchVideoStreamStatForDisplay(streamStats, 1001)?.width).toBe('2560');
    expect(matchVideoStreamStatForDisplay(streamStats, '4294967297')?.width).toBe('1920');

    const summary = extractDesktopTelemetrySummary({
      bitrate_kbps: '51200',
      frame_rate: '90',
      total_delay: '15',
      game_render_time_cost: '0',
      encode_time_cost: '4',
      decode_time_cost: '5',
      transport_delay: '6',
      content_type: 'kStreamingContentDesktop',
      gpu_device_type: 'NVIDIA GeForce RTX 3060',
      video_stream_stats: streamStats,
    });
    expect(summary).toEqual({
      bitrateKbps: 51200,
      bitrateLimitKbps: 122880,
      frameRate: 90,
      encodeTimeMs: 4,
      transportDelayMs: 6,
      decodeTimeMs: 5,
      totalDelayMs: 15,
      gameRenderTimeMs: 0,
    });

    // Static desktop frame: top-level bitrate_kbps=0 stays 0 (distinct from stream ceiling)
    const idleSummary = extractDesktopTelemetrySummary({
      bitrate_kbps: '0',
      frame_rate: '90',
      content_type: 'kStreamingContentDesktop',
      video_stream_stats: [{ description: '1001', bitrate_kbps: '61440', frame_rate: '90' }],
    });
    expect(idleSummary.bitrateKbps).toBe(0);
    expect(idleSummary.bitrateLimitKbps).toBe(61440);
    expect(idleSummary.totalDelayMs).toBeNull();

    // Anti-flicker stats merge carries forward GPU, desktop content_type, streams & missing metrics
    const prevStats = {
      bitrate_kbps: '51200',
      frame_rate: '90',
      encode_time_cost: '4',
      transport_delay: '5',
      decode_time_cost: '6',
      total_delay: '15',
      content_type: 'kStreamingContentDesktop',
      gpu_device_type: 'NVIDIA GeForce RTX 3060',
      video_stream_stats: streamStats,
    };
    const mergedPartial = mergeDesktopStreamingStats(prevStats, {
      bitrate_kbps: '48000',
      video_stream_stats: [],
      gpu_device_type: '',
    });
    expect(mergedPartial.bitrate_kbps).toBe('48000');
    expect(mergedPartial.frame_rate).toBe('90');
    expect(mergedPartial.decode_time_cost).toBe('6');
    expect(mergedPartial.gpu_device_type).toBe('NVIDIA GeForce RTX 3060');
    expect(mergedPartial.content_type).toBe('kStreamingContentDesktop');
    expect(mergedPartial.video_stream_stats).toEqual(streamStats);

    // Malformed vstChromaKey never throws and normalizes cleanly
    const safeVst = sanitizeVstChromaKey({
      enabled: true,
      keyColor: 'broken',
      historyColors: null,
      transparency: Number.NaN,
    });
    expect(safeVst.enabled).toBe(true);
    expect(safeVst.keyColor).toHaveLength(3);
    expect(safeVst.historyColors).toEqual([]);
    expect(safeVst.transparency).toBe(1);

    // Key-order-independent 6-axis pose compare
    expect(
      areControllerPosesEqual(
        { x: 3.9, y: 0, z: -6.8, pitch: 13, yaw: 0, roll: 0 },
        { pitch: 13, roll: 0, x: 3.9, y: 0, yaw: 0, z: -6.8 },
      ),
    ).toBe(true);
  });

  it('preserves object identity on steady telemetry ticks via areDesktopStreamingStatsEqual, areBatteryStatesEqual, and areHmdEventsEqual', () => {
    const baseStats = {
      bitrate_kbps: '51200',
      frame_rate: '90',
      encode_time_cost: '4',
      transport_delay: '5',
      decode_time_cost: '6',
      total_delay: '15',
      content_type: 'kStreamingContentDesktop',
      gpu_device_type: 'NVIDIA GeForce RTX 3060',
      video_stream_stats: [
        {
          description: 'DP-1',
          width: '3840',
          height: '2160',
          frame_rate: '90',
          bitrate_kbps: '51200',
        },
      ],
    };

    // Numeric vs string proto3 int64 and enum string vs 1 compare equal
    expect(
      areDesktopStreamingStatsEqual(baseStats, {
        bitrate_kbps: 51200,
        frame_rate: 90,
        encode_time_cost: 4,
        transport_delay: 5,
        decode_time_cost: 6,
        total_delay: 15,
        content_type: 1,
        gpu_device_type: 'NVIDIA GeForce RTX 3060',
        video_stream_stats: [
          {
            description: 'DP-1',
            width: 3840,
            height: 2160,
            frame_rate: 90,
            bitrate_kbps: 51200,
          },
        ],
      }),
    ).toBe(true);
    expect(areDesktopStreamingStatsEqual(null, null)).toBe(true);
    expect(areDesktopStreamingStatsEqual(baseStats, null)).toBe(false);
    expect(areDesktopStreamingStatsEqual(baseStats, { ...baseStats, bitrate_kbps: '50000' })).toBe(
      false,
    );
    expect(
      areDesktopStreamingStatsEqual(baseStats, {
        ...baseStats,
        video_stream_stats: [
          {
            description: 'DP-1',
            width: '2560',
            height: '1440',
            frame_rate: '90',
            bitrate_kbps: '51200',
          },
        ],
      }),
    ).toBe(false);

    // mergeDesktopStreamingStats MUST return the exact prior reference when unchanged
    const sameFull = mergeDesktopStreamingStats(baseStats, { ...baseStats });
    expect(sameFull).toBe(baseStats);
    const samePartial = mergeDesktopStreamingStats(baseStats, {
      bitrate_kbps: 51200,
      video_stream_stats: [],
      gpu_device_type: '',
    });
    expect(samePartial).toBe(baseStats);

    // Actual metric change produces a new merged snapshot
    const updated = mergeDesktopStreamingStats(baseStats, { bitrate_kbps: '46080' });
    expect(updated).not.toBe(baseStats);
    expect(updated.bitrate_kbps).toBe('46080');
    expect(updated.gpu_device_type).toBe('NVIDIA GeForce RTX 3060');

    // Battery & HMD event structural equality
    expect(
      areBatteryStatesEqual(
        { headset: 86, leftController: 74, rightController: null },
        { headset: 86, leftController: 74, rightController: null },
      ),
    ).toBe(true);
    expect(
      areBatteryStatesEqual(
        { headset: 86, leftController: 74, rightController: null },
        { headset: 85, leftController: 74, rightController: null },
      ),
    ).toBe(false);

    const baseHmd = {
      wireless_channel: 'Ch 36',
      wireless_frequency: '5 GHz',
      wireless_speed: '1200 Mbps',
      display_names: ['DP-1'],
      display_id: ['1001'],
    };
    expect(areHmdEventsEqual(baseHmd, { ...baseHmd, display_id: [1001] })).toBe(true);
    expect(areHmdEventsEqual(baseHmd, { ...baseHmd, wireless_speed: '866 Mbps' })).toBe(false);
  });
});
