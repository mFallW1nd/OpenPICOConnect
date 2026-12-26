#include <atomic>
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include <gtest/gtest.h>
#include <nlohmann/json.hpp>

#include "openpico/common/error_codes.h"
#include "openpico/media/audio/audio_backend.h"
#include "openpico/media/audio/audio_device_manager.h"
#include "openpico/media/audio/pipewire_audio_backend.h"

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

  // Unknown output string falls back to kHmd (exact ConvertConfig 0x10015d6d0).
  EXPECT_EQ(AudioDeviceManager::ParseOutputRoute("hmd"), AudioOutputRoute::kHmd);
  EXPECT_EQ(AudioDeviceManager::ParseOutputRoute("pc"), AudioOutputRoute::kPc);
  EXPECT_EQ(AudioDeviceManager::ParseOutputRoute("both"), AudioOutputRoute::kBoth);
  EXPECT_EQ(AudioDeviceManager::ParseOutputRoute("unknown"), AudioOutputRoute::kHmd);

  mgr.Reset();
  EXPECT_EQ(backend->GetDefaultMicrophoneId(), "alsa_input.pci-builtin.analog-stereo");
  EXPECT_FALSE(std::filesystem::exists(opts.restore_state_path));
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

  // Brief sleep so PipeWire RT loop can process callbacks under ASan/TSan cleanly.
  std::this_thread::sleep_for(std::chrono::milliseconds(30));

  pw_backend.StopVirtualMicrophone();
  EXPECT_FALSE(pw_backend.IsRendering());

  pw_backend.Shutdown();
  EXPECT_FALSE(pw_backend.IsInitialized());
}

}  // namespace
}  // namespace openpico::media::audio
