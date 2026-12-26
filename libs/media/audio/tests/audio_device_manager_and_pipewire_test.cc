#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <numbers>
#include <string>
#include <thread>
#include <vector>

#include <sys/stat.h>
#include <unistd.h>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "openpico/common/error_codes.h"
#include "openpico/media/audio/audio_backend.h"
#include "openpico/media/audio/audio_device_manager.h"
#include "openpico/media/audio/pipewire_audio_backend.h"

#if defined(OPENPICO_HAS_PIPEWIRE)
#if defined(__clang__)
#define OPENPICO_PW_DIAG_PUSH                                          \
  _Pragma("clang diagnostic push")                                     \
  _Pragma("clang diagnostic ignored \"-Wpedantic\"")                   \
  _Pragma("clang diagnostic ignored \"-Wconversion\"")                 \
  _Pragma("clang diagnostic ignored \"-Wsign-conversion\"")            \
  _Pragma("clang diagnostic ignored \"-Wmissing-field-initializers\"") \
  _Pragma("clang diagnostic ignored \"-Wshadow\"")                     \
  _Pragma("clang diagnostic ignored \"-Wgnu-statement-expression\"")   \
  _Pragma("clang diagnostic ignored \"-Wc99-extensions\"")             \
  _Pragma("clang diagnostic ignored \"-Wzero-length-array\"")          \
  _Pragma("clang diagnostic ignored \"-Wnested-anon-types\"")
#define OPENPICO_PW_DIAG_POP _Pragma("clang diagnostic pop")
#else
#define OPENPICO_PW_DIAG_PUSH                                        \
  _Pragma("GCC diagnostic push")                                     \
  _Pragma("GCC diagnostic ignored \"-Wpedantic\"")                   \
  _Pragma("GCC diagnostic ignored \"-Wconversion\"")                 \
  _Pragma("GCC diagnostic ignored \"-Wsign-conversion\"")            \
  _Pragma("GCC diagnostic ignored \"-Wmissing-field-initializers\"") \
  _Pragma("GCC diagnostic ignored \"-Wshadow\"")
#define OPENPICO_PW_DIAG_POP _Pragma("GCC diagnostic pop")
#endif

OPENPICO_PW_DIAG_PUSH
#include <pipewire/pipewire.h>
#include <spa/param/audio/raw-utils.h>
OPENPICO_PW_DIAG_POP

#ifndef PW_KEY_TARGET_OBJECT
#define PW_KEY_TARGET_OBJECT "target.object"
#endif
#endif

namespace openpico::media::audio {
namespace {

std::filesystem::path MakeTempRestorePath(std::string_view tag) {
  auto dir = std::filesystem::temp_directory_path() / "openpico_audio_tests";
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  auto path = dir / (std::string(tag) + "_audio_restore.json");
  std::filesystem::remove(path, ec);
  return path;
}

TEST(AudioDeviceManagerAndPipeWireTest, PreferredAudioFormatsTableExact14Entries) {
  const auto table = AudioDeviceManager::PreferredAudioFormats();
  ASSERT_EQ(table.size(), 14u);

  EXPECT_EQ(table[0].codec_type, common::AudioCodecType::kPcm);
  EXPECT_EQ(table[0].channels, 2u);
  EXPECT_EQ(table[0].sample_depth, 16u);
  EXPECT_EQ(table[0].sample_rate, 48000u);

  EXPECT_EQ(table[1].channels, 2u);
  EXPECT_EQ(table[1].sample_rate, 44100u);
  EXPECT_EQ(table[6].channels, 1u);
  EXPECT_EQ(table[6].sample_rate, 48000u);
  EXPECT_EQ(table[12].channels, 1u);
  EXPECT_EQ(table[12].sample_rate, 192000u);
  EXPECT_EQ(table[13].channels, 2u);
  EXPECT_EQ(table[13].sample_rate, 192000u);

  EXPECT_TRUE(AudioDeviceManager::IsPicoDeviceId(kPicoVirtualSpeakerNodeName));
  EXPECT_TRUE(AudioDeviceManager::IsPicoDeviceId(kPicoVirtualMicNodeName));
  EXPECT_TRUE(AudioDeviceManager::IsPicoDeviceId(kPicoMacSpeakerUid));
  EXPECT_TRUE(AudioDeviceManager::IsPicoDeviceId(kPicoMacMicUid));
  EXPECT_FALSE(AudioDeviceManager::IsPicoDeviceId("alsa_output.pci-0000.analog-stereo"));
}

TEST(AudioDeviceManagerAndPipeWireTest, ThreeTierFallbackAndHistoryRestoration) {
  auto backend = std::make_shared<NullTestAudioBackend>();
  AudioDeviceInfo hdmi{"alsa_output.pci.hdmi", "HDMI Monitor", AudioDeviceRole::kSpeaker,
                       AudioDeviceTransportType::kHdmi, false, false, false, 1.0F, false};
  AudioDeviceInfo builtin{"alsa_output.pci.analog", "Built-in Speaker", AudioDeviceRole::kSpeaker,
                          AudioDeviceTransportType::kBuiltIn, false, false, true, 1.0F, false};
  AudioDeviceInfo usb_hs{"alsa_output.usb.headset", "USB Gaming Headset", AudioDeviceRole::kSpeaker,
                         AudioDeviceTransportType::kUsb, true, false, false, 1.0F, false};
  backend->SetSpeakers({hdmi, builtin, usb_hs});
  ASSERT_TRUE(backend->SetDefaultSpeaker(usb_hs.id).ok());

  int64_t fake_ms = 1000;
  AudioDeviceManagerOptions opts{};
  opts.restore_state_path = MakeTempRestorePath("fallback_3tier");
  opts.clock_fn = [&]() { return fake_ms; };

  AudioDeviceManager mgr(backend, opts);
  ASSERT_TRUE(mgr.Init().ok());
  EXPECT_EQ(mgr.GetSpeakerPreferredAudioFormat().sample_rate, 48000u);

  // Switch to PICO Virtual Speaker; verify restore file is written before switching.
  ASSERT_TRUE(mgr.SetVirtualSpeakerDefault().ok());
  EXPECT_EQ(backend->GetDefaultSpeakerId(), kPicoVirtualSpeakerNodeName);
  EXPECT_TRUE(std::filesystem::exists(opts.restore_state_path));

  // Unplug USB headset while streaming -> history entry becomes unavailable -> fallback Tier 2.
  backend->SetSpeakers({hdmi, builtin});
  fake_ms += 250;  // Exceed 200 ms availability throttle.
  ASSERT_TRUE(mgr.ResetSpeakerDeviceSelect().ok());
  EXPECT_EQ(backend->GetDefaultSpeakerId(), builtin.id);
  EXPECT_FALSE(std::filesystem::exists(opts.restore_state_path));

  // If USB/BT returns and we lose built-in, Tier 1 (BT) beats Tier 3 (HDMI).
  AudioDeviceInfo bt_spk{"bluez_output.AA_BB", "Bluetooth Earbuds", AudioDeviceRole::kSpeaker,
                         AudioDeviceTransportType::kBluetooth, true, false, false, 1.0F, false};
  backend->SetSpeakers({hdmi, bt_spk});
  fake_ms += 250;
  mgr.UpdateHistoryAvailability();
  const auto fb = mgr.PickFallbackSpeakerFromSnapshot();
  ASSERT_TRUE(fb.has_value());
  EXPECT_EQ(fb->id, bt_spk.id);

  // If only HDMI remains, Tier 3 picks HDMI (never PICO virtual).
  backend->SetSpeakers({hdmi});
  fake_ms += 250;
  mgr.UpdateHistoryAvailability();
  const auto fb3 = mgr.PickFallbackSpeakerFromSnapshot();
  ASSERT_TRUE(fb3.has_value());
  EXPECT_EQ(fb3->id, hdmi.id);

  mgr.Reset();
}

TEST(AudioDeviceManagerAndPipeWireTest, ChangeAudioConfigJsonAndDeferredMicVolumeMute) {
  auto backend = std::make_shared<NullTestAudioBackend>();
  AudioDeviceManagerOptions opts{};
  opts.restore_state_path = MakeTempRestorePath("change_config");
  AudioDeviceManager mgr(backend, opts);
  ASSERT_TRUE(mgr.Init().ok());

  AudioOutputRoute last_route = AudioOutputRoute::kPc;
  bool last_bypass = false;
  mgr.SetOutputRouteChangedCallback([&](AudioOutputRoute r) { last_route = r; });
  mgr.SetBypassChangedCallback([&](bool b) { last_bypass = b; });

  // Invalid JSON and out-of-range volume rejected (direct API [0, 1], JSON [0, 100]).
  EXPECT_EQ(mgr.ApplyChangeAudioConfigJson("{invalid"),
            common::errors::service::kInvalidPICOConnectConfig);
  EXPECT_EQ(mgr.SetMicrophoneVolume(1.5F), common::errors::engine::kAudioDeviceInvalidParam);
  EXPECT_EQ(mgr.SetMicrophoneVolume(-0.1F), common::errors::engine::kAudioDeviceInvalidParam);
  EXPECT_EQ(mgr.ApplyChangeAudioConfigJson(R"({"micVolume":-1})"),
            common::errors::engine::kAudioDeviceInvalidParam);
  EXPECT_EQ(mgr.ApplyChangeAudioConfigJson(R"({"micVolume":100.5})"),
            common::errors::engine::kAudioDeviceInvalidParam);
  EXPECT_EQ(mgr.ApplyChangeAudioConfigJson(R"({"micVolume":1e300})"),
            common::errors::engine::kAudioDeviceInvalidParam);
  EXPECT_EQ(mgr.ApplyChangeAudioConfigJson(R"({"micVolume":-1e300})"),
            common::errors::engine::kAudioDeviceInvalidParam);

  // Rendering not started yet -> mic volume & mute must be deferred (0 backend calls!).
  // JSON micVolume=42 divides by 100.0f -> 0.42f (ps_server 0x10015c524..0x10015c530).
  ASSERT_TRUE(mgr.ApplyChangeAudioConfigJson(
                      R"({"mic":false,"micVolume":42,"changeDefaultMic":true,)"
                      R"("output":"hmd","bypass":true})")
                  .ok());
  EXPECT_EQ(backend->SetMicMuteCallCount(), 0u);
  EXPECT_EQ(backend->SetMicVolumeCallCount(), 0u);
  EXPECT_EQ(backend->GetDefaultSpeakerId(), kPicoVirtualSpeakerNodeName);
  EXPECT_EQ(backend->GetDefaultMicrophoneId(), kPicoVirtualMicNodeName);
  EXPECT_EQ(last_route, AudioOutputRoute::kHmd);
  EXPECT_TRUE(last_bypass);

  // Start rendering -> ApplyCachedMicrophoneVolumeAndMute applies mute (defers volume while muted).
  ASSERT_TRUE(backend->StartVirtualMicrophone(false, [](std::span<int16_t>) {}).ok());
  mgr.ApplyCachedMicrophoneVolumeAndMute();
  EXPECT_TRUE(backend->AppliedMicMuted());
  EXPECT_EQ(backend->SetMicMuteCallCount(), 1u);
  EXPECT_EQ(backend->SetMicVolumeCallCount(), 0u);

  // Unmuting via JSON automatically flushes cached volume 0.42!
  ASSERT_TRUE(
      mgr.ApplyChangeAudioConfigJson(R"({"mic":true,"output":"both","bypass":false})").ok());
  EXPECT_FALSE(backend->AppliedMicMuted());
  EXPECT_FLOAT_EQ(backend->AppliedMicVolume(), 0.42F);
  EXPECT_EQ(last_route, AudioOutputRoute::kBoth);
  EXPECT_FALSE(last_bypass);
  // Switching from "hmd" -> "both" restores physical speaker!
  EXPECT_EQ(backend->GetDefaultSpeakerId(), "alsa_output.pci-builtin.analog-stereo");

  // Boundary JSON micVolume values: 0 -> 0.0f, 100 -> 1.0f, 80 -> 0.8f.
  ASSERT_TRUE(mgr.ApplyChangeAudioConfigJson(R"({"micVolume":0})").ok());
  EXPECT_FLOAT_EQ(backend->AppliedMicVolume(), 0.0F);
  ASSERT_TRUE(mgr.ApplyChangeAudioConfigJson(R"({"micVolume":100})").ok());
  EXPECT_FLOAT_EQ(backend->AppliedMicVolume(), 1.0F);
  ASSERT_TRUE(mgr.ApplyChangeAudioConfigJson(R"({"micVolume":80})").ok());
  EXPECT_FLOAT_EQ(backend->AppliedMicVolume(), 0.8F);

  // Toggling changeDefaultMic=false mid-session must restore physical mic and clean restore file.
  ASSERT_TRUE(mgr.ApplyChangeAudioConfigJson(R"({"changeDefaultMic":false})").ok());
  EXPECT_EQ(backend->GetDefaultMicrophoneId(), "alsa_input.pci-builtin.analog-stereo");
  EXPECT_FALSE(std::filesystem::exists(opts.restore_state_path));

  // Re-enabling changeDefaultMic=true switches back to PICO virtual mic (restored on Reset).
  ASSERT_TRUE(mgr.ApplyChangeAudioConfigJson(R"({"changeDefaultMic":true})").ok());
  EXPECT_EQ(backend->GetDefaultMicrophoneId(), kPicoVirtualMicNodeName);
  EXPECT_TRUE(std::filesystem::exists(opts.restore_state_path));

  // Unknown output string falls back to kHmd (exact ConvertConfig 0x10015d6d0).
  EXPECT_EQ(AudioDeviceManager::ParseOutputRoute("hmd"), AudioOutputRoute::kHmd);
  EXPECT_EQ(AudioDeviceManager::ParseOutputRoute("pc"), AudioOutputRoute::kPc);
  EXPECT_EQ(AudioDeviceManager::ParseOutputRoute("both"), AudioOutputRoute::kBoth);
  EXPECT_EQ(AudioDeviceManager::ParseOutputRoute("unknown"), AudioOutputRoute::kHmd);

  mgr.Reset();
  EXPECT_EQ(backend->GetDefaultMicrophoneId(), "alsa_input.pci-builtin.analog-stereo");
  EXPECT_FALSE(std::filesystem::exists(opts.restore_state_path));
}

TEST(AudioDeviceManagerAndPipeWireTest, WireAudioLatencyMicDenoiseSpatialAndRouteCallback) {
  auto backend = std::make_shared<NullTestAudioBackend>();
  AudioDeviceManagerOptions opts{};
  opts.restore_state_path = MakeTempRestorePath("wire_audio_settings");
  AudioDeviceManager mgr(backend, opts);
  ASSERT_TRUE(mgr.Init().ok());

  // Defaults match settings.json schema (latency=30 ms, micDenoise=true, spatial=true).
  EXPECT_EQ(mgr.AudioLatencyMs(), 30);
  EXPECT_TRUE(mgr.MicDenoiseEnabled());
  EXPECT_TRUE(mgr.DesktopSpatialAudioEnabled());
  EXPECT_EQ(mgr.ConfigState().latency_ms, 30);
  EXPECT_TRUE(mgr.ConfigState().mic_denoise);
  EXPECT_TRUE(mgr.ConfigState().desktop_spatial_audio_enabled);

  std::vector<AudioOutputRoute> routes;
  std::vector<int32_t> latencies;
  mgr.SetOutputRouteChangedCallback([&](AudioOutputRoute r) { routes.push_back(r); });
  mgr.SetLatencyChangedCallback([&](int32_t ms) { latencies.push_back(ms); });

  // Parse all 3 newly wired settings together with output route switch.
  ASSERT_TRUE(mgr.ApplyChangeAudioConfigJson(
                      R"({"latency":75,"micDenoise":false,)"
                      R"("desktopSpatialAudioEnabled":false,"output":"hmd"})")
                  .ok());
  EXPECT_EQ(mgr.AudioLatencyMs(), 75);
  EXPECT_FALSE(mgr.MicDenoiseEnabled());
  EXPECT_FALSE(mgr.DesktopSpatialAudioEnabled());
  EXPECT_EQ(mgr.ConfigState().latency_ms, 75);
  EXPECT_FALSE(mgr.ConfigState().mic_denoise);
  EXPECT_FALSE(mgr.ConfigState().desktop_spatial_audio_enabled);
  EXPECT_EQ(backend->GetDefaultSpeakerId(), kPicoVirtualSpeakerNodeName);
  ASSERT_EQ(latencies.size(), 1u);
  EXPECT_EQ(latencies[0], 75);
  ASSERT_EQ(routes.size(), 1u);
  EXPECT_EQ(routes[0], AudioOutputRoute::kHmd);

  // Clamping: negative -> 0, > 200 -> 200, fractional rounds cleanly; toggles flip back to true.
  ASSERT_TRUE(mgr.ApplyChangeAudioConfigJson(R"({"latency":-25,"output":"both"})").ok());
  EXPECT_EQ(mgr.AudioLatencyMs(), 0);
  EXPECT_EQ(backend->GetDefaultSpeakerId(), "alsa_output.pci-builtin.analog-stereo");

  ASSERT_TRUE(mgr.ApplyChangeAudioConfigJson(R"({"latency":500,"output":"pc"})").ok());
  EXPECT_EQ(mgr.AudioLatencyMs(), 200);

  ASSERT_TRUE(mgr.ApplyChangeAudioConfigJson(
                      R"({"latency":42.6,"micDenoise":true,"desktopSpatialAudioEnabled":true})")
                  .ok());
  EXPECT_EQ(mgr.AudioLatencyMs(), 43);
  EXPECT_TRUE(mgr.MicDenoiseEnabled());
  EXPECT_TRUE(mgr.DesktopSpatialAudioEnabled());

  // Unrelated JSON update does not spuriously invoke route or latency callbacks.
  ASSERT_TRUE(mgr.ApplyChangeAudioConfigJson(R"({"micVolume":65})").ok());
  ASSERT_EQ(latencies.size(), 4u);
  EXPECT_EQ(latencies, (std::vector<int32_t>{75, 0, 200, 43}));
  ASSERT_EQ(routes.size(), 3u);
  EXPECT_EQ(routes, (std::vector<AudioOutputRoute>{AudioOutputRoute::kHmd, AudioOutputRoute::kBoth,
                                                   AudioOutputRoute::kPc}));

  mgr.Reset();
}

TEST(AudioDeviceManagerAndPipeWireTest, CrashRecoveryRestoresStaleAudioRestoreJson) {
  const auto restore_path = MakeTempRestorePath("crash_recovery");

  // Simulate previous daemon crashed via SIGKILL leaving PICO virtual devices as system defaults
  // and a stale audio_restore.json written by dead PID 999999.
  {
    const nlohmann::json stale = {
        {"pid", 999999},
        {"prev_sink", "alsa_output.pci-builtin.analog-stereo"},
        {"prev_source", "alsa_input.pci-builtin.analog-stereo"},
        {"timestamp_ms", 12345},
    };
    std::ofstream out(restore_path, std::ios::trunc);
    ASSERT_TRUE(out.is_open());
    out << stale.dump(2) << '\n';
  }

  auto backend = std::make_shared<NullTestAudioBackend>();
  ASSERT_TRUE(backend->SetDefaultSpeaker(kPicoVirtualSpeakerNodeName).ok());
  ASSERT_TRUE(backend->SetDefaultMicrophone(kPicoVirtualMicNodeName).ok());

  AudioDeviceManagerOptions opts{};
  opts.restore_state_path = restore_path;
  opts.current_pid = 4242;
  opts.is_pid_alive_fn = [](int64_t pid) { return pid == 4242; };  // 999999 is dead!

  AudioDeviceManager mgr(backend, opts);
  ASSERT_TRUE(mgr.Init().ok());
  EXPECT_TRUE(mgr.RecoveredFromStaleRestore());
  EXPECT_EQ(backend->GetDefaultSpeakerId(), "alsa_output.pci-builtin.analog-stereo");
  EXPECT_EQ(backend->GetDefaultMicrophoneId(), "alsa_input.pci-builtin.analog-stereo");
  EXPECT_FALSE(std::filesystem::exists(restore_path));

  mgr.Reset();
}

TEST(AudioDeviceManagerAndPipeWireTest, LivePidGuardDoesNotClobberActiveRestoreFile) {
  const auto restore_path = MakeTempRestorePath("live_pid_guard");
  {
    const nlohmann::json active = {
        {"pid", 7777},
        {"prev_sink", "alsa_output.pci-builtin.analog-stereo"},
        {"prev_source", "alsa_input.pci-builtin.analog-stereo"},
        {"timestamp_ms", 99999},
    };
    std::ofstream out(restore_path, std::ios::trunc);
    ASSERT_TRUE(out.is_open());
    out << active.dump(2) << '\n';
  }

  auto backend = std::make_shared<NullTestAudioBackend>();
  ASSERT_TRUE(backend->SetDefaultSpeaker(kPicoVirtualSpeakerNodeName).ok());

  AudioDeviceManagerOptions opts{};
  opts.restore_state_path = restore_path;
  opts.current_pid = 8888;
  opts.is_pid_alive_fn = [](int64_t pid) { return pid == 7777 || pid == 8888; };

  AudioDeviceManager mgr(backend, opts);
  ASSERT_TRUE(mgr.Init().ok());
  EXPECT_FALSE(mgr.RecoveredFromStaleRestore());
  EXPECT_EQ(backend->GetDefaultSpeakerId(), kPicoVirtualSpeakerNodeName);
  EXPECT_TRUE(std::filesystem::exists(restore_path));

  // Reset() MUST NOT delete another live PID's audio_restore.json!
  mgr.Reset();
  EXPECT_TRUE(std::filesystem::exists(restore_path));

  // Cleanup temp file after verifying preservation across Reset().
  std::error_code ec;
  std::filesystem::remove(restore_path, ec);
}

TEST(AudioDeviceManagerAndPipeWireTest,
     OrphanedPicoDefaultsRecoveredAfterRebootWithoutRestoreFile) {
  // Simulate reboot wiping tmpfs audio_restore.json while WirePlumber persisted
  // default.configured.audio.{sink,source} = pico_virtual_* in ~/.local/state/wireplumber/.
  const auto restore_path = MakeTempRestorePath("orphan_reboot_recovery");
  ASSERT_FALSE(std::filesystem::exists(restore_path));

  auto backend = std::make_shared<NullTestAudioBackend>();
  ASSERT_TRUE(backend->SetDefaultSpeaker(kPicoVirtualSpeakerNodeName).ok());
  ASSERT_TRUE(backend->SetDefaultMicrophone(kPicoVirtualMicNodeName).ok());

  AudioDeviceManagerOptions opts{};
  opts.restore_state_path = restore_path;
  AudioDeviceManager mgr(backend, opts);
  ASSERT_TRUE(mgr.Init().ok());
  EXPECT_TRUE(mgr.RecoveredFromStaleRestore());
  EXPECT_EQ(backend->GetDefaultSpeakerId(), "alsa_output.pci-builtin.analog-stereo");
  EXPECT_EQ(backend->GetDefaultMicrophoneId(), "alsa_input.pci-builtin.analog-stereo");
  mgr.Reset();
}

TEST(AudioDeviceManagerAndPipeWireTest, PipeWireActiveVsConfiguredDefaultAndMonitorTarget) {
  // Exact real-world PipeWire/WirePlumber graph observed on host:
  // active default.audio.sink = SPDIF, stale default.configured.audio.sink = Speaker,
  // fallback default.audio.source = SPDIF (an Audio/Sink!), configured.source = pico_virtual_mic.
  const std::vector<AudioDeviceInfo> nodes = {
      {"alsa_output.usb.SPDIF", "USB S/PDIF", AudioDeviceRole::kSpeaker,
       AudioDeviceTransportType::kUsb, false, false, false, 1.0F, false},
      {"alsa_output.usb.Speaker", "USB Speakers", AudioDeviceRole::kSpeaker,
       AudioDeviceTransportType::kUsb, false, false, false, 1.0F, false},
      {"alsa_input.usb.Line", "USB Line Input", AudioDeviceRole::kMicrophone,
       AudioDeviceTransportType::kUsb, false, false, false, 1.0F, false},
      {"alsa_input.usb.Mic", "USB Mic", AudioDeviceRole::kMicrophone,
       AudioDeviceTransportType::kUsb, false, false, false, 1.0F, false},
  };

  // Effective speaker must prefer active default.audio.sink over stale configured sink.
  EXPECT_EQ(PipeWireAudioBackend::ResolveEffectiveDefaultDevice(
                "alsa_output.usb.SPDIF", "alsa_output.usb.Speaker", kPicoVirtualSpeakerNodeName,
                AudioDeviceRole::kSpeaker, nodes),
            "alsa_output.usb.SPDIF");

  // Dangling configured pico_virtual_microphone must still be surfaced for crash recovery.
  EXPECT_EQ(PipeWireAudioBackend::ResolveEffectiveDefaultDevice(
                "alsa_output.usb.SPDIF", kPicoVirtualMicNodeName, kPicoVirtualMicNodeName,
                AudioDeviceRole::kMicrophone, nodes),
            kPicoVirtualMicNodeName);

  // When default.audio.source is an Audio/Sink fallback, pick valid Audio/Source configured_name.
  EXPECT_EQ(PipeWireAudioBackend::ResolveEffectiveDefaultDevice(
                "alsa_output.usb.SPDIF", "alsa_input.usb.Line", kPicoVirtualMicNodeName,
                AudioDeviceRole::kMicrophone, nodes),
            "alsa_input.usb.Line");

  // "both" mode monitor capture must tap active default.audio.sink (SPDIF), NOT stale Speaker.
  EXPECT_EQ(PipeWireAudioBackend::ResolveMonitorTargetSink(
                "alsa_output.usb.SPDIF", "alsa_output.usb.Speaker", kPicoVirtualSpeakerNodeName,
                nodes),
            "alsa_output.usb.SPDIF");

  // Feedback-loop guard: if default.audio.sink is still pico_virtual_speaker, pick physical sink.
  EXPECT_EQ(PipeWireAudioBackend::ResolveMonitorTargetSink(
                kPicoVirtualSpeakerNodeName, "alsa_output.usb.Speaker",
                kPicoVirtualSpeakerNodeName, nodes),
            "alsa_output.usb.Speaker");
  EXPECT_EQ(PipeWireAudioBackend::ResolveMonitorTargetSink(
                kPicoVirtualSpeakerNodeName, kPicoVirtualSpeakerNodeName,
                kPicoVirtualSpeakerNodeName, nodes),
            "alsa_output.usb.SPDIF");
}

TEST(AudioDeviceManagerAndPipeWireTest, FailedVirtualSwitchRollsBackRestoreFile) {
  class FailingSwitchBackend final : public IAudioBackend {
   public:
    common::Result Initialize() override { return inner_.Initialize(); }
    void Shutdown() override { inner_.Shutdown(); }
    bool IsInitialized() const noexcept override { return inner_.IsInitialized(); }
    common::Result StartSpeakerCapture(AudioOutputRoute r, AudioCaptureCallback cb) override {
      return inner_.StartSpeakerCapture(r, std::move(cb));
    }
    void StopSpeakerCapture() override { inner_.StopSpeakerCapture(); }
    bool IsCapturing() const noexcept override { return inner_.IsCapturing(); }
    common::Result StartVirtualMicrophone(bool s, AudioRenderCallback cb) override {
      return inner_.StartVirtualMicrophone(s, std::move(cb));
    }
    void StopVirtualMicrophone() override { inner_.StopVirtualMicrophone(); }
    bool IsRendering() const noexcept override { return inner_.IsRendering(); }
    void SetMicMute(bool m) override { inner_.SetMicMute(m); }
    void SetMicVolume(float v) override { inner_.SetMicVolume(v); }
    std::vector<AudioDeviceInfo> GetSpeakers() const override { return inner_.GetSpeakers(); }
    std::vector<AudioDeviceInfo> GetMicrophones() const override { return inner_.GetMicrophones(); }
    std::string GetDefaultSpeakerId() const override { return inner_.GetDefaultSpeakerId(); }
    std::string GetDefaultMicrophoneId() const override { return inner_.GetDefaultMicrophoneId(); }
    common::Result SetDefaultSpeaker(std::string_view) override {
      return common::errors::engine::kAudioDeviceInternalError;
    }
    common::Result SetDefaultMicrophone(std::string_view) override {
      return common::errors::engine::kAudioDeviceInternalError;
    }

   private:
    NullTestAudioBackend inner_;
  };

  auto backend = std::make_shared<FailingSwitchBackend>();
  const auto restore_path = MakeTempRestorePath("failed_switch_rollback");
  AudioDeviceManagerOptions opts{};
  opts.restore_state_path = restore_path;

  AudioDeviceManager mgr(backend, opts);
  ASSERT_TRUE(mgr.Init().ok());

  EXPECT_EQ(mgr.SetVirtualSpeakerDefault(), common::errors::engine::kAudioDeviceInternalError);
  EXPECT_FALSE(std::filesystem::exists(restore_path));

  EXPECT_EQ(mgr.SetVirtualMicrophoneDefault(), common::errors::engine::kAudioDeviceInternalError);
  EXPECT_FALSE(std::filesystem::exists(restore_path));

  mgr.Reset();
}

TEST(AudioDeviceManagerAndPipeWireTest, DefaultRestoreStatePathPrefersXdgRuntimeDir) {
  const auto path = AudioDeviceManager::DefaultRestoreStatePath();
  EXPECT_EQ(path.filename(), "audio_restore.json");
  EXPECT_EQ(path.parent_path().filename(), "openpicoconnect");
  if (const char* xdg_rt = std::getenv("XDG_RUNTIME_DIR");
      xdg_rt != nullptr && xdg_rt[0] != '\0') {
    EXPECT_EQ(path, std::filesystem::path(xdg_rt) / "openpicoconnect" / "audio_restore.json");
  }
}

TEST(AudioDeviceManagerAndPipeWireTest, PipeWireTransportClassificationMatrix) {
  EXPECT_EQ(PipeWireAudioBackend::ClassifyPipeWireTransport("pci", "alsa", "alsa_output.pci", true),
            AudioDeviceTransportType::kVirtual);
  EXPECT_EQ(
      PipeWireAudioBackend::ClassifyPipeWireTransport("bluetooth", "bluez5", "bluez_output", false),
      AudioDeviceTransportType::kBluetooth);
  EXPECT_EQ(
      PipeWireAudioBackend::ClassifyPipeWireTransport("usb", "alsa", "alsa_output.usb-001", false),
      AudioDeviceTransportType::kUsb);
  EXPECT_EQ(PipeWireAudioBackend::ClassifyPipeWireTransport("pci", "alsa",
                                                            "alsa_output.pci.hdmi-stereo", false),
            AudioDeviceTransportType::kHdmi);
  EXPECT_EQ(PipeWireAudioBackend::ClassifyPipeWireTransport("pci", "alsa",
                                                            "alsa_output.pci.dp-0", false),
            AudioDeviceTransportType::kDisplayPort);
  EXPECT_EQ(PipeWireAudioBackend::ClassifyPipeWireTransport("thunderbolt", "alsa", "tb_audio",
                                                            false),
            AudioDeviceTransportType::kThunderbolt);
  EXPECT_EQ(PipeWireAudioBackend::ClassifyPipeWireTransport("", "raop", "raop_sink", false),
            AudioDeviceTransportType::kAirPlay);
  EXPECT_EQ(PipeWireAudioBackend::ClassifyPipeWireTransport("pci", "alsa",
                                                            "alsa_output.pci.analog", false),
            AudioDeviceTransportType::kBuiltIn);
  EXPECT_EQ(PipeWireAudioBackend::ClassifyPipeWireTransport("", "", "mystery_node", false),
            AudioDeviceTransportType::kUnknown);
}

TEST(AudioDeviceManagerAndPipeWireTest, PipeWireSafeLiveInitVirtualNodesAndTeardownSmoke) {
  if (!PipeWireAudioBackend::IsCompiledWithPipeWire()) {
    GTEST_SKIP() << "Built without libpipewire-0.3 support";
  }

  PipeWireBackendOptions opts{};
  // Never alter the user's desktop default sink/source during automated unit tests!
  opts.allow_default_switching = false;
  opts.speaker_node_name = "openpico_test_virtual_speaker";
  opts.speaker_description = "OpenPICO Test Virtual Speaker";
  opts.mic_node_name = "openpico_test_virtual_microphone";
  opts.mic_description = "OpenPICO Test Virtual Microphone";

  PipeWireAudioBackend pw_backend(opts);
  const common::Result init_res = pw_backend.Initialize();
  if (!init_res) {
    GTEST_SKIP() << "PipeWire daemon unreachable in this environment: " << init_res.description();
  }

  EXPECT_TRUE(pw_backend.IsInitialized());

  // Start virtual Audio/Sink ("hmd" route), switch to "both" (.monitor capture), then "pc" stop.
  std::atomic<uint32_t> capture_callbacks{0};
  ASSERT_TRUE(pw_backend
                  .StartSpeakerCapture(
                      AudioOutputRoute::kHmd,
                      [&](std::span<const int16_t> chunk) {
                        if (chunk.size() == kChunkSamples10Ms) {
                          capture_callbacks.fetch_add(1, std::memory_order_relaxed);
                        }
                      })
                  .ok());
  EXPECT_TRUE(pw_backend.IsCapturing());

  ASSERT_TRUE(pw_backend
                  .StartSpeakerCapture(AudioOutputRoute::kBoth,
                                       [&](std::span<const int16_t>) {})
                  .ok());
  EXPECT_TRUE(pw_backend.IsCapturing());

  ASSERT_TRUE(pw_backend.StartSpeakerCapture(AudioOutputRoute::kPc, nullptr).ok());
  EXPECT_FALSE(pw_backend.IsCapturing());

  // Start virtual Audio/Source ("PICO Virtual Microphone") without switching system default.
  std::atomic<uint32_t> render_callbacks{0};
  ASSERT_TRUE(pw_backend
                  .StartVirtualMicrophone(
                      /*set_as_default=*/false,
                      [&](std::span<int16_t> out) {
                        std::fill(out.begin(), out.end(), 0);
                        render_callbacks.fetch_add(1, std::memory_order_relaxed);
                      })
                  .ok());
  EXPECT_TRUE(pw_backend.IsRendering());

  pw_backend.SetMicVolume(0.75F);
  pw_backend.SetMicMute(true);
  pw_backend.SetMicMute(false);

  // Brief poll so PipeWire RT loop processes callbacks & format negotiation under ASan/TSan.
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(500);
  while (std::chrono::steady_clock::now() < deadline &&
         (render_callbacks.load(std::memory_order_acquire) == 0u ||
          pw_backend.StatsSnapshot().negotiated_mic_rate == 0u)) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }

  const PipeWireAudioStats stats = pw_backend.StatsSnapshot();
  EXPECT_EQ(stats.capture_stream_errors, 0u);
  EXPECT_EQ(stats.mic_stream_errors, 0u);
  EXPECT_GT(stats.mic_rt_callbacks, 0u);
  EXPECT_GT(stats.mic_pulled_chunks, 0u);
  EXPECT_GT(render_callbacks.load(std::memory_order_acquire), 0u);
  EXPECT_EQ(stats.negotiated_mic_rate, kDefaultSampleRateHz);
  EXPECT_EQ(stats.negotiated_mic_channels, kDefaultChannels);

  pw_backend.StopVirtualMicrophone();
  EXPECT_FALSE(pw_backend.IsRendering());

  pw_backend.Shutdown();
  EXPECT_FALSE(pw_backend.IsInitialized());
}

#if defined(OPENPICO_HAS_PIPEWIRE)
TEST(AudioDeviceManagerAndPipeWireTest, PipeWireLiveBidirectionalLoopbackRealAudioPassesThrough) {
  // Real-boundary verification against live PipeWire daemon (zero mock illusion):
  // 1. External PipeWire playback client plays a 440 Hz sine into our virtual Audio/Sink ->
  //    verify StartSpeakerCapture(kHmd) dispatches exact 10 ms (960-sample) non-silent chunks.
  // 2. StartVirtualMicrophone renders an 880 Hz sine into our virtual Audio/Source ->
  //    verify external PipeWire capture client receives real non-silent audio, then silence on
  //    SetMicMute(true), then ~50% scaled amplitude on SetMicVolume(0.5f).
  const std::string suffix = std::to_string(static_cast<long long>(::getpid()));
  PipeWireBackendOptions opts{};
  opts.allow_default_switching = false;  // Never touch desktop defaults!
  opts.speaker_node_name = "openpico_test_loop_spk_" + suffix;
  opts.speaker_description = "OpenPICO Loop Test Speaker";
  opts.mic_node_name = "openpico_test_loop_mic_" + suffix;
  opts.mic_description = "OpenPICO Loop Test Mic";

  PipeWireAudioBackend pw_backend(opts);
  const common::Result init_res = pw_backend.Initialize();
  if (!init_res) {
    GTEST_SKIP() << "PipeWire daemon unreachable in this environment: " << init_res.description();
  }

  std::atomic<uint32_t> spk_chunks{0};
  std::atomic<uint32_t> spk_tone_chunks{0};
  std::atomic<int32_t> spk_max_peak{0};
  ASSERT_TRUE(pw_backend
                  .StartSpeakerCapture(
                      AudioOutputRoute::kHmd,
                      [&](std::span<const int16_t> chunk) {
                        ASSERT_EQ(chunk.size(), kChunkSamples10Ms);
                        spk_chunks.fetch_add(1, std::memory_order_relaxed);
                        int32_t peak = 0;
                        for (int16_t s : chunk) {
                          peak = std::max(peak, std::abs(static_cast<int32_t>(s)));
                        }
                        if (peak > 4000) {
                          spk_tone_chunks.fetch_add(1, std::memory_order_relaxed);
                        }
                        int32_t cur = spk_max_peak.load(std::memory_order_relaxed);
                        while (peak > cur && !spk_max_peak.compare_exchange_weak(cur, peak)) {
                        }
                      })
                  .ok());

  std::atomic<uint64_t> mic_phase{0};
  ASSERT_TRUE(pw_backend
                  .StartVirtualMicrophone(
                      /*set_as_default=*/false,
                      [&](std::span<int16_t> out) {
                        ASSERT_EQ(out.size(), kChunkSamples10Ms);
                        uint64_t p = mic_phase.fetch_add(kChunkFrames10Ms,
                                                         std::memory_order_relaxed);
                        for (size_t f = 0; f < kChunkFrames10Ms; ++f) {
                          const double t = static_cast<double>(p + f) / 48000.0;
                          const auto s = static_cast<int16_t>(
                              16000.0 * std::sin(2.0 * std::numbers::pi * 880.0 * t));
                          out[f * 2u] = s;
                          out[f * 2u + 1u] = s;
                        }
                      })
                  .ok());

  // Spin up an independent PipeWire client with a playback stream targeting opts.speaker_node_name
  // and a capture stream targeting opts.mic_node_name.
  struct TestClients {
    pw_stream* play = nullptr;
    pw_stream* rec = nullptr;
    std::atomic<uint64_t> play_phase{0};
    std::atomic<int32_t> rec_last_peak{0};
    std::atomic<uint32_t> rec_tone_blocks{0};
    std::atomic<uint32_t> rec_silent_blocks{0};
  } tc{};

  auto on_play = [](void* data) {
    auto* c = static_cast<TestClients*>(data);
    pw_buffer* b = pw_stream_dequeue_buffer(c->play);
    if (b == nullptr) return;
    spa_data* d = &b->buffer->datas[0];
    const uint32_t max_f = d->maxsize / 4u;
#if defined(PW_CHECK_VERSION) && PW_CHECK_VERSION(0, 3, 50)
    const uint32_t frames = (b->requested > 0)
                                ? static_cast<uint32_t>(std::min<uint64_t>(b->requested, max_f))
                                : std::min<uint32_t>(480u, max_f);
#else
    const uint32_t frames = std::min<uint32_t>(480u, max_f);
#endif
    auto* samples = static_cast<int16_t*>(d->data);
    uint64_t p = c->play_phase.fetch_add(frames, std::memory_order_relaxed);
    for (uint32_t f = 0; f < frames; ++f) {
      const double t = static_cast<double>(p + f) / 48000.0;
      const auto s = static_cast<int16_t>(16000.0 * std::sin(2.0 * std::numbers::pi * 440.0 * t));
      samples[f * 2u] = s;
      samples[f * 2u + 1u] = s;
    }
    b->size = frames;
    d->chunk->offset = 0;
    d->chunk->stride = 4;
    d->chunk->size = frames * 4u;
    pw_stream_queue_buffer(c->play, b);
  };

  auto on_rec = [](void* data) {
    auto* c = static_cast<TestClients*>(data);
    pw_buffer* b = pw_stream_dequeue_buffer(c->rec);
    if (b == nullptr) return;
    const spa_data* d = &b->buffer->datas[0];
    if (d->data != nullptr && d->chunk != nullptr && d->chunk->size >= 4u &&
        d->chunk->offset < d->maxsize) {
      const size_t bytes =
          std::min<size_t>(d->chunk->size, static_cast<size_t>(d->maxsize - d->chunk->offset));
      const size_t n_samples = bytes / sizeof(int16_t);
      const auto* base = static_cast<const std::byte*>(d->data) + d->chunk->offset;
      int32_t peak = 0;
      for (size_t i = 0; i < n_samples; ++i) {
        int16_t s = 0;
        std::memcpy(&s, base + i * sizeof(int16_t), sizeof(int16_t));
        peak = std::max(peak, std::abs(static_cast<int32_t>(s)));
      }
      c->rec_last_peak.store(peak, std::memory_order_release);
      if (peak > 4000) {
        c->rec_tone_blocks.fetch_add(1, std::memory_order_relaxed);
      } else if (peak == 0) {
        c->rec_silent_blocks.fetch_add(1, std::memory_order_relaxed);
      }
    }
    pw_stream_queue_buffer(c->rec, b);
  };

  pw_thread_loop* loop = pw_thread_loop_new("openpico-pw-test-cli", nullptr);
  ASSERT_NE(loop, nullptr);
  pw_context* ctx = pw_context_new(pw_thread_loop_get_loop(loop), nullptr, 0);
  ASSERT_NE(ctx, nullptr);
  ASSERT_EQ(pw_thread_loop_start(loop), 0);

  pw_core* core = nullptr;
  spa_hook h_play{};
  spa_hook h_rec{};
  {
    pw_thread_loop_lock(loop);
    core = pw_context_connect(ctx, nullptr, 0);
    ASSERT_NE(core, nullptr);

    OPENPICO_PW_DIAG_PUSH
    uint8_t pod_buf[1024];
    spa_pod_builder builder = SPA_POD_BUILDER_INIT(pod_buf, sizeof(pod_buf));
    spa_audio_info_raw info{};
    info.format = SPA_AUDIO_FORMAT_S16_LE;
    info.rate = kDefaultSampleRateHz;
    info.channels = kDefaultChannels;
    info.position[0] = SPA_AUDIO_CHANNEL_FL;
    info.position[1] = SPA_AUDIO_CHANNEL_FR;
    const spa_pod* params[1] = {
        spa_format_audio_raw_build(&builder, SPA_PARAM_EnumFormat, &info),
    };

    pw_properties* p_props = pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Playback",
        PW_KEY_TARGET_OBJECT, opts.speaker_node_name.c_str(), nullptr);
    tc.play = pw_stream_new(core, "openpico-test-player", p_props);
    ASSERT_NE(tc.play, nullptr);
    static const pw_stream_events kPlayEv = {
        PW_VERSION_STREAM_EVENTS, nullptr, nullptr, nullptr, nullptr,
        nullptr, nullptr, nullptr, on_play,
    };
    pw_stream_add_listener(tc.play, &h_play, &kPlayEv, &tc);
    ASSERT_GE(pw_stream_connect(
                  tc.play, PW_DIRECTION_OUTPUT, PW_ID_ANY,
                  static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT |
                                               PW_STREAM_FLAG_MAP_BUFFERS |
                                               PW_STREAM_FLAG_RT_PROCESS),
                  params, 1),
              0);

    pw_properties* r_props = pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Audio", PW_KEY_MEDIA_CATEGORY, "Capture",
        PW_KEY_TARGET_OBJECT, opts.mic_node_name.c_str(), nullptr);
    tc.rec = pw_stream_new(core, "openpico-test-recorder", r_props);
    ASSERT_NE(tc.rec, nullptr);
    static const pw_stream_events kRecEv = {
        PW_VERSION_STREAM_EVENTS, nullptr, nullptr, nullptr, nullptr,
        nullptr, nullptr, nullptr, on_rec,
    };
    pw_stream_add_listener(tc.rec, &h_rec, &kRecEv, &tc);
    ASSERT_GE(pw_stream_connect(
                  tc.rec, PW_DIRECTION_INPUT, PW_ID_ANY,
                  static_cast<pw_stream_flags>(PW_STREAM_FLAG_AUTOCONNECT |
                                               PW_STREAM_FLAG_MAP_BUFFERS |
                                               PW_STREAM_FLAG_RT_PROCESS),
                  params, 1),
              0);
    OPENPICO_PW_DIAG_POP
    pw_thread_loop_unlock(loop);
  }

  // Wait up to 1.5 s for BOTH directions to pass real non-silent tone blocks.
  const auto deadline1 = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
  while (std::chrono::steady_clock::now() < deadline1 &&
         (spk_tone_chunks.load(std::memory_order_relaxed) < 3u ||
          tc.rec_tone_blocks.load(std::memory_order_relaxed) < 3u)) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }

  EXPECT_GE(spk_tone_chunks.load(std::memory_order_relaxed), 3u);
  EXPECT_GT(spk_max_peak.load(std::memory_order_relaxed), 10000);
  EXPECT_GE(tc.rec_tone_blocks.load(std::memory_order_relaxed), 3u);

  // Verify live mic mute silences the recorded stream in PipeWire.
  pw_backend.SetMicMute(true);
  tc.rec_silent_blocks.store(0, std::memory_order_relaxed);
  const auto deadline2 = std::chrono::steady_clock::now() + std::chrono::milliseconds(800);
  while (std::chrono::steady_clock::now() < deadline2 &&
         tc.rec_silent_blocks.load(std::memory_order_relaxed) < 3u) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  EXPECT_GE(tc.rec_silent_blocks.load(std::memory_order_relaxed), 3u);

  // Verify live unmute + 50% mic volume produces ~8000 peak (half of 16000) in recorder.
  pw_backend.SetMicVolume(0.5F);
  pw_backend.SetMicMute(false);
  int32_t scaled_peak = 0;
  const auto deadline3 = std::chrono::steady_clock::now() + std::chrono::milliseconds(800);
  while (std::chrono::steady_clock::now() < deadline3) {
    scaled_peak = tc.rec_last_peak.load(std::memory_order_acquire);
    if (scaled_peak >= 4000 && scaled_peak <= 11000) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  EXPECT_GE(scaled_peak, 4000);
  EXPECT_LE(scaled_peak, 11000);

  const PipeWireAudioStats st = pw_backend.StatsSnapshot();
  EXPECT_EQ(st.negotiated_capture_rate, kDefaultSampleRateHz);
  EXPECT_EQ(st.negotiated_capture_channels, kDefaultChannels);
  EXPECT_EQ(st.negotiated_mic_rate, kDefaultSampleRateHz);
  EXPECT_EQ(st.negotiated_mic_channels, kDefaultChannels);
  EXPECT_EQ(st.capture_stream_errors, 0u);
  EXPECT_EQ(st.mic_stream_errors, 0u);
  EXPECT_GT(st.capture_dispatched_chunks, 0u);

  // Clean teardown of test client streams before shutting down backend.
  pw_thread_loop_lock(loop);
  pw_stream_disconnect(tc.play);
  pw_stream_destroy(tc.play);
  pw_stream_disconnect(tc.rec);
  pw_stream_destroy(tc.rec);
  pw_core_disconnect(core);
  pw_thread_loop_unlock(loop);
  pw_thread_loop_stop(loop);
  pw_context_destroy(ctx);
  pw_thread_loop_destroy(loop);

  pw_backend.StopSpeakerCapture();
  pw_backend.StopVirtualMicrophone();
  pw_backend.Shutdown();
}
#endif  // OPENPICO_HAS_PIPEWIRE

TEST(AudioDeviceManagerAndPipeWireTest, RestoreFileSecuritySymlinkSizeCapAndNonUtf8Dump) {
  // 1. Symlink at audio_restore.json MUST NOT be followed on read or overwritten on write.
  const auto target_path = MakeTempRestorePath("symlink_target_secret");
  const auto link_path = MakeTempRestorePath("symlink_restore_entry");
  {
    const nlohmann::json victim = {
        {"pid", 999999},
        {"prev_sink", "alsa_output.pci-builtin.analog-stereo"},
        {"prev_source", "alsa_input.pci-builtin.analog-stereo"},
        {"timestamp_ms", 123},
    };
    std::ofstream out(target_path, std::ios::trunc);
    ASSERT_TRUE(out.is_open());
    out << victim.dump(2) << '\n';
  }
  std::error_code ec;
  std::filesystem::remove(link_path, ec);
  std::filesystem::create_symlink(target_path, link_path, ec);
  ASSERT_FALSE(ec);

  auto backend = std::make_shared<NullTestAudioBackend>();
  AudioDeviceManagerOptions opts{};
  opts.restore_state_path = link_path;
  opts.is_pid_alive_fn = [](int64_t) { return false; };
  AudioDeviceManager mgr_sym(backend, opts);
  ASSERT_TRUE(mgr_sym.Init().ok());
  EXPECT_FALSE(mgr_sym.RecoveredFromStaleRestore());
  // Symlink target must remain untouched when PersistRestoreFileLocked refuses symlink target.
  ASSERT_TRUE(mgr_sym.SetVirtualSpeakerDefault().ok());
  EXPECT_TRUE(std::filesystem::is_symlink(link_path));
  mgr_sym.Reset();
  std::filesystem::remove(link_path, ec);
  std::filesystem::remove(target_path, ec);

  // 2. Oversized (> 64 KiB) restore file must be rejected cleanly without OOM.
  const auto big_path = MakeTempRestorePath("oversized_restore");
  {
    std::ofstream out(big_path, std::ios::trunc);
    ASSERT_TRUE(out.is_open());
    out << std::string(70000u, ' ');
  }
  auto backend2 = std::make_shared<NullTestAudioBackend>();
  AudioDeviceManagerOptions opts2{};
  opts2.restore_state_path = big_path;
  opts2.is_pid_alive_fn = [](int64_t) { return false; };
  AudioDeviceManager mgr_big(backend2, opts2);
  ASSERT_TRUE(mgr_big.Init().ok());
  EXPECT_FALSE(mgr_big.RecoveredFromStaleRestore());
  mgr_big.Reset();
  std::filesystem::remove(big_path, ec);

  // 3. Non-UTF-8 bytes in device ID must NEVER throw nlohmann::json::type_error / std::terminate.
  const auto utf8_path = MakeTempRestorePath("non_utf8_device_id");
  auto backend3 = std::make_shared<NullTestAudioBackend>();
  const std::string bad_utf8_id = std::string("alsa_output.\xFF\xFE\x80.analog");
  AudioDeviceInfo bad_dev{bad_utf8_id, "Weird ALSA Sink", AudioDeviceRole::kSpeaker,
                          AudioDeviceTransportType::kBuiltIn, false, false, true, 1.0F, false};
  backend3->SetSpeakers({bad_dev});
  ASSERT_TRUE(backend3->SetDefaultSpeaker(bad_utf8_id).ok());

  AudioDeviceManagerOptions opts3{};
  opts3.restore_state_path = utf8_path;
  AudioDeviceManager mgr_utf8(backend3, opts3);
  ASSERT_TRUE(mgr_utf8.Init().ok());
  ASSERT_TRUE(mgr_utf8.SetVirtualSpeakerDefault().ok());
  ASSERT_TRUE(std::filesystem::exists(utf8_path));
  struct stat st{};
  ASSERT_EQ(::lstat(utf8_path.c_str(), &st), 0);
  EXPECT_EQ(st.st_mode & 0777, 0600);
  mgr_utf8.Reset();
  EXPECT_FALSE(std::filesystem::exists(utf8_path));
}

TEST(AudioDeviceManagerAndPipeWireTest, FailedRestoreRetainsRestoreFileAndConfigState) {
  class ToggleFailRestoreBackend final : public IAudioBackend {
   public:
    bool fail_physical_restore = false;
    bool fail_virtual_switch = false;

    common::Result Initialize() override { return inner_.Initialize(); }
    void Shutdown() override { inner_.Shutdown(); }
    bool IsInitialized() const noexcept override { return inner_.IsInitialized(); }
    common::Result StartSpeakerCapture(AudioOutputRoute r, AudioCaptureCallback cb) override {
      return inner_.StartSpeakerCapture(r, std::move(cb));
    }
    void StopSpeakerCapture() override { inner_.StopSpeakerCapture(); }
    bool IsCapturing() const noexcept override { return inner_.IsCapturing(); }
    common::Result StartVirtualMicrophone(bool s, AudioRenderCallback cb) override {
      return inner_.StartVirtualMicrophone(s, std::move(cb));
    }
    void StopVirtualMicrophone() override { inner_.StopVirtualMicrophone(); }
    bool IsRendering() const noexcept override { return inner_.IsRendering(); }
    void SetMicMute(bool m) override { inner_.SetMicMute(m); }
    void SetMicVolume(float v) override { inner_.SetMicVolume(v); }
    std::vector<AudioDeviceInfo> GetSpeakers() const override { return inner_.GetSpeakers(); }
    std::vector<AudioDeviceInfo> GetMicrophones() const override { return inner_.GetMicrophones(); }
    std::string GetDefaultSpeakerId() const override { return inner_.GetDefaultSpeakerId(); }
    std::string GetDefaultMicrophoneId() const override { return inner_.GetDefaultMicrophoneId(); }
    common::Result SetDefaultSpeaker(std::string_view id) override {
      if (AudioDeviceManager::IsPicoDeviceId(id) && fail_virtual_switch) {
        return common::errors::engine::kAudioDeviceInternalError;
      }
      if (!AudioDeviceManager::IsPicoDeviceId(id) && fail_physical_restore) {
        return common::errors::engine::kAudioDeviceInternalError;
      }
      return inner_.SetDefaultSpeaker(id);
    }
    common::Result SetDefaultMicrophone(std::string_view id) override {
      if (AudioDeviceManager::IsPicoDeviceId(id) && fail_virtual_switch) {
        return common::errors::engine::kAudioDeviceInternalError;
      }
      if (!AudioDeviceManager::IsPicoDeviceId(id) && fail_physical_restore) {
        return common::errors::engine::kAudioDeviceInternalError;
      }
      return inner_.SetDefaultMicrophone(id);
    }

   private:
    NullTestAudioBackend inner_;
  };

  const auto restore_path = MakeTempRestorePath("failed_restore_retain");
  auto backend = std::make_shared<ToggleFailRestoreBackend>();
  AudioDeviceManagerOptions opts{};
  opts.restore_state_path = restore_path;
  opts.is_pid_alive_fn = [](int64_t) { return false; };

  AudioDeviceManager mgr(backend, opts);
  ASSERT_TRUE(mgr.Init().ok());

  // 1. Failed backend switch in ApplyChangeAudioConfigJson must NOT mutate config_state_.
  backend->fail_virtual_switch = true;
  EXPECT_EQ(mgr.ConfigState().output, AudioOutputRoute::kBoth);
  EXPECT_EQ(mgr.ApplyChangeAudioConfigJson(R"({"output":"hmd"})"),
            common::errors::engine::kAudioDeviceInternalError);
  EXPECT_EQ(mgr.ConfigState().output, AudioOutputRoute::kBoth);
  backend->fail_virtual_switch = false;

  // 2. Switch to virtual speaker succeeds; then failed restore must retain audio_restore.json
  //    AND keep retry state so a subsequent restore succeeds!
  ASSERT_TRUE(mgr.ApplyChangeAudioConfigJson(R"({"output":"hmd"})").ok());
  EXPECT_EQ(mgr.ConfigState().output, AudioOutputRoute::kHmd);
  ASSERT_TRUE(std::filesystem::exists(restore_path));

  backend->fail_physical_restore = true;
  EXPECT_EQ(mgr.ResetSpeakerDeviceSelect(), common::errors::engine::kAudioDeviceInternalError);
  EXPECT_TRUE(std::filesystem::exists(restore_path));

  // Retry once backend recovers -> must now restore physical speaker and remove restore file!
  backend->fail_physical_restore = false;
  ASSERT_TRUE(mgr.ResetSpeakerDeviceSelect().ok());
  EXPECT_EQ(backend->GetDefaultSpeakerId(), "alsa_output.pci-builtin.analog-stereo");
  EXPECT_FALSE(std::filesystem::exists(restore_path));
  mgr.Reset();

  // 3. Stale recovery on Init() failing SetDefault* must NOT set recovered flag or delete file.
  {
    const nlohmann::json stale = {
        {"pid", 999999},
        {"prev_sink", "alsa_output.pci-builtin.analog-stereo"},
        {"prev_source", "alsa_input.pci-builtin.analog-stereo"},
        {"timestamp_ms", 456},
    };
    std::ofstream out(restore_path, std::ios::trunc);
    ASSERT_TRUE(out.is_open());
    out << stale.dump(2) << '\n';
  }
  auto backend2 = std::make_shared<ToggleFailRestoreBackend>();
  ASSERT_TRUE(backend2->SetDefaultSpeaker(kPicoVirtualSpeakerNodeName).ok());
  backend2->fail_physical_restore = true;

  AudioDeviceManager mgr2(backend2, opts);
  ASSERT_TRUE(mgr2.Init().ok());
  EXPECT_FALSE(mgr2.RecoveredFromStaleRestore());
  EXPECT_TRUE(std::filesystem::exists(restore_path));
  mgr2.Reset();
  EXPECT_TRUE(std::filesystem::exists(restore_path));

  std::error_code ec;
  std::filesystem::remove(restore_path, ec);
}

TEST(AudioDeviceManagerAndPipeWireTest, DefaultPidCheckRejectsTruncationAndNonPicoPid) {
  auto write_stale_file = [](const std::filesystem::path& p, int64_t pid) {
    const nlohmann::json doc = {
        {"pid", pid},
        {"prev_sink", "alsa_output.pci-builtin.analog-stereo"},
        {"prev_source", "alsa_input.pci-builtin.analog-stereo"},
        {"timestamp_ms", 789},
    };
    std::ofstream out(p, std::ios::trunc);
    ASSERT_TRUE(out.is_open());
    out << doc.dump(2) << '\n';
  };

  // Exercises real DefaultIsPidAlive (is_pid_alive_fn unset!):
  // 0x100000000 truncates to pid_t(0), 0xFFFFFFFF to pid_t(-1), and PID 1 is non-openpico init.
  for (int64_t bogus_pid : {int64_t{0x100000000}, int64_t{0xFFFFFFFF}, int64_t{1}}) {
    const auto path = MakeTempRestorePath("pid_trunc_" + std::to_string(bogus_pid));
    write_stale_file(path, bogus_pid);
    auto backend = std::make_shared<NullTestAudioBackend>();
    ASSERT_TRUE(backend->SetDefaultSpeaker(kPicoVirtualSpeakerNodeName).ok());

    AudioDeviceManagerOptions opts{};
    opts.restore_state_path = path;
    opts.current_pid = static_cast<int64_t>(::getpid()) + 100000;
    AudioDeviceManager mgr(backend, opts);
    ASSERT_TRUE(mgr.Init().ok());
    EXPECT_TRUE(mgr.RecoveredFromStaleRestore()) << "failed recovery for pid=" << bogus_pid;
    EXPECT_EQ(backend->GetDefaultSpeakerId(), "alsa_output.pci-builtin.analog-stereo");
    EXPECT_FALSE(std::filesystem::exists(path));
    mgr.Reset();
  }

  // Live openpico process (our own openpico_media_audio_test binary) MUST be recognized as alive!
  const auto live_path = MakeTempRestorePath("pid_live_openpico");
  write_stale_file(live_path, static_cast<int64_t>(::getpid()));
  auto live_backend = std::make_shared<NullTestAudioBackend>();
  ASSERT_TRUE(live_backend->SetDefaultSpeaker(kPicoVirtualSpeakerNodeName).ok());

  AudioDeviceManagerOptions live_opts{};
  live_opts.restore_state_path = live_path;
  live_opts.current_pid = static_cast<int64_t>(::getpid()) + 1;
  AudioDeviceManager live_mgr(live_backend, live_opts);
  ASSERT_TRUE(live_mgr.Init().ok());
  EXPECT_FALSE(live_mgr.RecoveredFromStaleRestore());
  EXPECT_EQ(live_backend->GetDefaultSpeakerId(), kPicoVirtualSpeakerNodeName);
  EXPECT_TRUE(std::filesystem::exists(live_path));
  live_mgr.Reset();
  EXPECT_TRUE(std::filesystem::exists(live_path));

  std::error_code ec;
  std::filesystem::remove(live_path, ec);
}

TEST(AudioDeviceManagerAndPipeWireTest, ExtractNameFromMetadataValueWirePlumber04And05Matrix) {
  // WirePlumber 0.4 & 0.5 standard JSON object format: {"name": "..."}.
  EXPECT_EQ(PipeWireAudioBackend::ExtractNameFromMetadataValue(
                R"({"name":"alsa_output.pci-0000_00_1f.3.analog-stereo"})"),
            "alsa_output.pci-0000_00_1f.3.analog-stereo");
  // Extra metadata keys + surrounding whitespace (WirePlumber 0.5+ / custom policy scripts).
  EXPECT_EQ(PipeWireAudioBackend::ExtractNameFromMetadataValue(
                "  { \"name\" : \"  bluez_output.AA_BB_CC.a2dp-sink  \", \"id\": 42 } \n"),
            "bluez_output.AA_BB_CC.a2dp-sink");
  // Quoted JSON string format.
  EXPECT_EQ(PipeWireAudioBackend::ExtractNameFromMetadataValue(
                "  \"alsa_input.usb-Rode_NT-USB-00.mono-fallback\"  "),
            "alsa_input.usb-Rode_NT-USB-00.mono-fallback");
  // Legacy / pipewire-media-session plain unquoted Spa:String format.
  EXPECT_EQ(PipeWireAudioBackend::ExtractNameFromMetadataValue(
                "  alsa_output.pci-builtin.analog-stereo \t"),
            "alsa_output.pci-builtin.analog-stereo");

  // Empty, whitespace-only, null, non-string JSON, missing name key, and malformed JSON -> empty.
  EXPECT_TRUE(PipeWireAudioBackend::ExtractNameFromMetadataValue("").empty());
  EXPECT_TRUE(PipeWireAudioBackend::ExtractNameFromMetadataValue("   \t\r\n  ").empty());
  EXPECT_TRUE(PipeWireAudioBackend::ExtractNameFromMetadataValue("null").empty());
  EXPECT_TRUE(PipeWireAudioBackend::ExtractNameFromMetadataValue("true").empty());
  EXPECT_TRUE(PipeWireAudioBackend::ExtractNameFromMetadataValue("12345").empty());
  EXPECT_TRUE(PipeWireAudioBackend::ExtractNameFromMetadataValue("{}").empty());
  EXPECT_TRUE(PipeWireAudioBackend::ExtractNameFromMetadataValue(R"({"name":null})").empty());
  EXPECT_TRUE(PipeWireAudioBackend::ExtractNameFromMetadataValue(R"({"name":123})").empty());
  EXPECT_TRUE(PipeWireAudioBackend::ExtractNameFromMetadataValue(R"({"name":"   "})").empty());
  EXPECT_TRUE(PipeWireAudioBackend::ExtractNameFromMetadataValue(R"({"other":"sink"})").empty());
  EXPECT_TRUE(PipeWireAudioBackend::ExtractNameFromMetadataValue(R"(["sink"])").empty());
  EXPECT_TRUE(PipeWireAudioBackend::ExtractNameFromMetadataValue("{broken").empty());
  EXPECT_TRUE(PipeWireAudioBackend::ExtractNameFromMetadataValue("[unclosed").empty());
  EXPECT_TRUE(PipeWireAudioBackend::ExtractNameFromMetadataValue("\"unterminated").empty());
}

}  // namespace
}  // namespace openpico::media::audio
