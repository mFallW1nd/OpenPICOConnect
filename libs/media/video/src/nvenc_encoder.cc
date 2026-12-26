#include "openpico/media/video/video_encoder.h"

#include <dlfcn.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "bitstream_builders.h"
#include "openpico/base/time_util.h"
#include "openpico/common/error_codes.h"
#include "openpico/media/video/bitstream_parser.h"

namespace openpico::media::video {

namespace {

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
constexpr bool kSanitizerBuild = true;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
constexpr bool kSanitizerBuild = true;
#else
constexpr bool kSanitizerBuild = false;
#endif
#else
constexpr bool kSanitizerBuild = false;
#endif

// Clean-room NVENC v12.0 ABI structures verified live against libnvidia-encode.so.1.
struct NvencGuid {
  uint32_t d1;
  uint16_t d2;
  uint16_t d3;
  uint8_t d4[8];
};

bool GuidEq(const NvencGuid& a, const NvencGuid& b) noexcept {
  return std::memcmp(&a, &b, sizeof(NvencGuid)) == 0;
}

constexpr NvencGuid kCodecH264{
    0x6bc82762U, 0x4e63U, 0x4ca4U, {0xaaU, 0x85U, 0x1eU, 0x50U, 0xf3U, 0x21U, 0xf6U, 0xbfU}};
constexpr NvencGuid kCodecHevc{
    0x790cdc88U, 0x4522U, 0x4d7bU, {0x94U, 0x25U, 0xbdU, 0xa9U, 0x97U, 0x5fU, 0x76U, 0x03U}};
constexpr NvencGuid kCodecAv1{
    0x0a352289U, 0x0a7cU, 0x46a2U, {0x99U, 0xe0U, 0xf7U, 0xd4U, 0x0aU, 0x07U, 0x00U, 0xa6U}};
constexpr NvencGuid kPresetP4{
    0x90a7b826U, 0xdf06U, 0x4862U, {0xb9U, 0xd2U, 0xcdU, 0x6dU, 0x73U, 0xa0U, 0x86U, 0x81U}};
constexpr NvencGuid kProfileH264High{
    0xe7cbc309U, 0x4f7aU, 0x4b89U, {0xafU, 0x2aU, 0xd5U, 0x37U, 0xc9U, 0x2bU, 0xe3U, 0x10U}};
constexpr NvencGuid kProfileHevcMain{
    0xb514c39aU, 0xb55bU, 0x40faU, {0x87U, 0x8fU, 0xf1U, 0x25U, 0x3bU, 0x4dU, 0xfdU, 0xecU}};
constexpr NvencGuid kProfileHevcMain10{
    0xfa4d2b6cU, 0x3a5bU, 0x411aU, {0x80U, 0x18U, 0x0aU, 0x3fU, 0x5eU, 0x3cU, 0x9bU, 0x44U}};

constexpr uint32_t kApiVer12 = 12U;
constexpr uint32_t StructVer(uint32_t v) noexcept { return kApiVer12 | (v << 16U) | (0x7U << 28U); }

constexpr uint32_t kBufFmtNv12 = 0x00000001U;
constexpr uint32_t kBufFmtYuv42010Bit = 0x01000000U;
constexpr uint32_t kTuningUltraLowLatency = 3U;
constexpr uint32_t kPicFlagForceIdr = 1U << 2U;
constexpr uint32_t kPicFlagOutputSpsPps = 1U << 5U;

struct NvencOpenExParams {
  uint32_t version;
  uint32_t device_type;
  void* device;
  void* reserved;
  uint32_t api_version;
  uint32_t reserved1[253];
  void* reserved2[64];
};

struct NvencCapsParam {
  uint32_t version;
  uint32_t caps_to_query;
  uint32_t reserved[62];
};

struct alignas(8) NvencPresetConfig {
  uint32_t version;
  uint32_t pad;
  uint32_t cfg[1024];
};

struct NvencMeHintCounts {
  uint32_t bits;
  uint32_t reserved1[3];
};

struct alignas(8) NvencInitParams {
  uint32_t version;
  NvencGuid encode_guid;
  NvencGuid preset_guid;
  uint32_t encode_width;
  uint32_t encode_height;
  uint32_t dar_width;
  uint32_t dar_height;
  uint32_t frame_rate_num;
  uint32_t frame_rate_den;
  uint32_t enable_encode_async;
  uint32_t enable_ptd;
  uint32_t flags;
  uint32_t priv_data_size;
  uint32_t reserved0;
  void* priv_data;
  void* encode_config;
  uint32_t max_encode_width;
  uint32_t max_encode_height;
  NvencMeHintCounts me_hints[2];
  uint32_t tuning_info;
  uint32_t buffer_format;
  uint32_t num_state_buffers;
  uint32_t output_stats_level;
  uint32_t reserved[284];
  void* reserved2[64];
};

struct NvencCreateInputBuf {
  uint32_t version;
  uint32_t width;
  uint32_t height;
  uint32_t memory_heap;
  uint32_t buffer_fmt;
  uint32_t reserved;
  void* input_buffer;
  void* p_sys_mem_buffer;
  uint32_t reserved1[57];
  void* reserved2[63];
};

struct NvencCreateBitstreamBuf {
  uint32_t version;
  uint32_t size;
  uint32_t memory_heap;
  uint32_t reserved;
  void* bitstream_buffer;
  void* bitstream_buffer_ptr;
  uint32_t reserved1[58];
  void* reserved2[64];
};

struct NvencLockInputBuf {
  uint32_t version;
  uint32_t flags;
  void* input_buffer;
  void* buffer_data_ptr;
  uint32_t pitch;
  uint32_t reserved1[251];
  void* reserved2[64];
};

struct alignas(8) NvencLockBitstream {
  uint32_t version;                 // +0x00
  uint32_t flags;                   // +0x04
  void* output_bitstream;           // +0x08
  uint32_t* slice_offsets;          // +0x10
  uint32_t frame_idx;               // +0x18
  uint32_t hw_encode_status;        // +0x1c
  uint32_t num_slices;              // +0x20
  uint32_t bitstream_size_bytes;    // +0x24
  uint64_t output_timestamp;        // +0x28
  uint64_t output_duration;         // +0x30
  void* bitstream_buffer_ptr;       // +0x38
  uint32_t picture_type;            // +0x40
  uint32_t picture_struct;          // +0x44
  uint32_t reserved1[240];
  void* reserved2[64];
};

struct NvencPicParams {
  uint32_t version;
  uint32_t input_width;
  uint32_t input_height;
  uint32_t input_pitch;
  uint32_t encode_pic_flags;
  uint32_t frame_idx;
  uint64_t input_timestamp;
  uint64_t input_duration;
  void* input_buffer;
  void* output_bitstream;
  void* completion_event;
  uint32_t buffer_fmt;
  uint32_t picture_struct;
  uint32_t picture_type;
  uint8_t rest[4096];
};

struct NvencReconfigureParams {
  uint32_t version;
  uint32_t pad;
  NvencInitParams reinit_params;
  uint32_t flags;
  uint32_t pad2;
};

class NvencEncoder final : public IVideoEncoder {
 public:
  NvencEncoder() = default;
  ~NvencEncoder() override { Shutdown(); }

  EncoderBackendType BackendType() const noexcept override { return EncoderBackendType::kNvenc; }
  std::string DeviceName() const override {
    std::lock_guard<std::mutex> lock(mutex_);
    return device_name_;
  }

  common::Result Initialize(const VideoEncoderParams& params) override {
    if (kSanitizerBuild) {
      return common::errors::engine::kNotSupported.ToResult();
    }
    if (params.width < 16U || params.height < 16U || params.fps == 0U) {
      return common::errors::service::kInvalidParam.ToResult();
    }

    NvencGuid codec_guid{};
    switch (params.codec) {
      case common::VideoCodecType::kH264:
        if (params.bit_depth == common::VideoBitDepth::k10Bit) {
          return common::errors::engine::kNotSupported.ToResult();
        }
        codec_guid = kCodecH264;
        break;
      case common::VideoCodecType::kH265:
        codec_guid = kCodecHevc;
        break;
      case common::VideoCodecType::kAv1:
        codec_guid = kCodecAv1;
        break;
      case common::VideoCodecType::kUndefined:
      default:
        return common::errors::engine::kNotSupported.ToResult();
    }

    std::lock_guard<std::mutex> lock(mutex_);
    ShutdownLocked();

    cu_lib_ = dlopen("libcuda.so.1", RTLD_LAZY);
    nv_lib_ = dlopen("libnvidia-encode.so.1", RTLD_LAZY);
    if (cu_lib_ == nullptr || nv_lib_ == nullptr) {
      ShutdownLocked();
      return common::errors::engine::kNotSupported.ToResult();
    }

    auto cu_init = reinterpret_cast<int (*)(unsigned)>(dlsym(cu_lib_, "cuInit"));
    auto cu_dev_get = reinterpret_cast<int (*)(int*, int)>(dlsym(cu_lib_, "cuDeviceGet"));
    auto cu_dev_name =
        reinterpret_cast<int (*)(char*, int, int)>(dlsym(cu_lib_, "cuDeviceGetName"));
    auto cu_ctx_create =
        reinterpret_cast<int (*)(void**, unsigned, int)>(dlsym(cu_lib_, "cuCtxCreate_v2"));
    auto cu_ctx_pop = reinterpret_cast<int (*)(void**)>(dlsym(cu_lib_, "cuCtxPopCurrent_v2"));
    cu_ctx_destroy_ = reinterpret_cast<int (*)(void*)>(dlsym(cu_lib_, "cuCtxDestroy_v2"));
    auto create_inst =
        reinterpret_cast<int (*)(void*)>(dlsym(nv_lib_, "NvEncodeAPICreateInstance"));
    if (cu_init == nullptr || cu_dev_get == nullptr || cu_ctx_create == nullptr ||
        cu_ctx_destroy_ == nullptr || create_inst == nullptr) {
      ShutdownLocked();
      return common::errors::engine::kNotSupported.ToResult();
    }

    int cu_dev = 0;
    if (cu_init(0U) != 0 || cu_dev_get(&cu_dev, 0) != 0 ||
        cu_ctx_create(&cu_ctx_, 0U, cu_dev) != 0 || cu_ctx_ == nullptr) {
      ShutdownLocked();
      return common::errors::engine::kNotSupported.ToResult();
    }
    if (cu_ctx_pop != nullptr) {
      void* popped = nullptr;
      (void)cu_ctx_pop(&popped);
    }

    if (cu_dev_name != nullptr) {
      char name_buf[128] = {};
      if (cu_dev_name(name_buf, static_cast<int>(sizeof(name_buf)), cu_dev) == 0 &&
          name_buf[0] != '\0') {
        device_name_ = std::string("NVENC (") + name_buf + ")";
      }
    }

    fns_.fill(nullptr);
    const uint32_t hdr[2] = {StructVer(2U), 0U};
    std::memcpy(fns_.data(), hdr, sizeof(hdr));
    if (create_inst(fns_.data()) != 0) {
      ShutdownLocked();
      return common::errors::engine::kNotSupported.ToResult();
    }

    auto open_ex = reinterpret_cast<int (*)(NvencOpenExParams*, void**)>(fns_[30]);
    auto get_guid_cnt = reinterpret_cast<int (*)(void*, uint32_t*)>(fns_[2]);
    auto get_guids = reinterpret_cast<int (*)(void*, NvencGuid*, uint32_t, uint32_t*)>(fns_[5]);
    auto get_caps = reinterpret_cast<int (*)(void*, NvencGuid, NvencCapsParam*, int*)>(fns_[8]);
    auto get_preset_ex =
        reinterpret_cast<int (*)(void*, NvencGuid, NvencGuid, uint32_t, void*)>(fns_[40]);
    auto init_enc = reinterpret_cast<int (*)(void*, NvencInitParams*)>(fns_[12]);
    auto create_in = reinterpret_cast<int (*)(void*, NvencCreateInputBuf*)>(fns_[13]);
    auto create_bs = reinterpret_cast<int (*)(void*, NvencCreateBitstreamBuf*)>(fns_[15]);
    if (open_ex == nullptr || get_guid_cnt == nullptr || get_guids == nullptr ||
        get_preset_ex == nullptr || init_enc == nullptr || create_in == nullptr ||
        create_bs == nullptr) {
      ShutdownLocked();
      return common::errors::engine::kNotSupported.ToResult();
    }

    NvencOpenExParams op{};
    op.version = StructVer(1U);
    op.device_type = 1U;
    op.device = cu_ctx_;
    op.api_version = kApiVer12;
    if (open_ex(&op, &encoder_) != 0 || encoder_ == nullptr) {
      ShutdownLocked();
      return common::errors::engine::kNotSupported.ToResult();
    }

    // Verify requested codec GUID is actually supported on this GPU.
    bool codec_ok = false;
    uint32_t guid_cnt = 0U;
    if (get_guid_cnt(encoder_, &guid_cnt) == 0 && guid_cnt > 0U) {
      std::vector<NvencGuid> guids(guid_cnt);
      uint32_t out_cnt = 0U;
      if (get_guids(encoder_, guids.data(), guid_cnt, &out_cnt) == 0) {
        for (uint32_t i = 0U; i < out_cnt; ++i) {
          if (GuidEq(guids[i], codec_guid)) codec_ok = true;
        }
      }
    }
    if (!codec_ok) {
      ShutdownLocked();
      return common::errors::engine::kNotSupported.ToResult();
    }

    const bool ten_bit = (params.bit_depth == common::VideoBitDepth::k10Bit);
    if (ten_bit && get_caps != nullptr) {
      NvencCapsParam cp{};
      cp.version = StructVer(1U);
      cp.caps_to_query = 35U;  // NV_ENC_CAPS_SUPPORT_10BIT_ENCODE
      int val = 0;
      if (get_caps(encoder_, codec_guid, &cp, &val) != 0 || val <= 0) {
        ShutdownLocked();
        return common::errors::engine::kNotSupported.ToResult();
      }
    }

    preset_cfg_ = NvencPresetConfig{};
    preset_cfg_.version = StructVer(4U);
    preset_cfg_.cfg[0] = StructVer(8U) | (1U << 31U);
    if (get_preset_ex(encoder_, codec_guid, kPresetP4, kTuningUltraLowLatency, &preset_cfg_) != 0) {
      ShutdownLocked();
      return common::errors::engine::kInvalidEncoder.ToResult();
    }

    // Configure strict WP-5 low-latency closed-GOP IPPP parameters.
    const uint32_t gop = (params.gop_frames > 0U) ? params.gop_frames : 0xFFFFFFFFU;
    const uint32_t target_bps = std::max(100U, params.target_kbps) * 1000U;
    const uint32_t max_bps = std::max(target_bps, params.EffectiveMaxKbps() * 1000U);
    const uint32_t vbv_bits =
        std::max<uint32_t>(target_bps / std::max(1U, params.fps) * 2U, 65536U);

    if (params.codec == common::VideoCodecType::kH264) {
      std::memcpy(&preset_cfg_.cfg[1], &kProfileH264High, sizeof(NvencGuid));
    } else if (params.codec == common::VideoCodecType::kH265) {
      const NvencGuid& prof = ten_bit ? kProfileHevcMain10 : kProfileHevcMain;
      std::memcpy(&preset_cfg_.cfg[1], &prof, sizeof(NvencGuid));
      // hevcConfig bitfield @ +0x0b8: bit 7 = repeatSPSPPS, bits 11..13 = pixelBitDepthMinus8.
      preset_cfg_.cfg[0x0b8U / 4U] |= (1U << 7U);
      if (ten_bit) {
        preset_cfg_.cfg[0x0b8U / 4U] &= ~(0x7U << 11U);
        preset_cfg_.cfg[0x0b8U / 4U] |= (2U << 11U);
      }
    }

    preset_cfg_.cfg[0x014U / 4U] = gop;       // gopLength
    preset_cfg_.cfg[0x018U / 4U] = 1U;        // frameIntervalP = 1 (0 B-frames!)
    preset_cfg_.cfg[0x02cU / 4U] = 2U;        // rateControlMode = CBR
    preset_cfg_.cfg[0x03cU / 4U] = target_bps;
    preset_cfg_.cfg[0x040U / 4U] = max_bps;
    preset_cfg_.cfg[0x044U / 4U] = vbv_bits;  // vbvBufferSize
    preset_cfg_.cfg[0x048U / 4U] = vbv_bits;  // vbvInitialDelay
    if (params.codec == common::VideoCodecType::kH265) {
      preset_cfg_.cfg[0x0bcU / 4U] = gop;  // hevcConfig.idrPeriod
    }

    init_params_ = NvencInitParams{};
    init_params_.version = StructVer(5U) | (1U << 31U);
    init_params_.encode_guid = codec_guid;
    init_params_.preset_guid = kPresetP4;
    init_params_.encode_width = params.width;
    init_params_.encode_height = params.height;
    init_params_.dar_width = params.width;
    init_params_.dar_height = params.height;
    init_params_.frame_rate_num = params.fps;
    init_params_.frame_rate_den = 1U;
    init_params_.enable_encode_async = 0U;
    init_params_.enable_ptd = 1U;
    init_params_.encode_config = preset_cfg_.cfg;
    init_params_.max_encode_width = params.width;
    init_params_.max_encode_height = params.height;
    init_params_.tuning_info = kTuningUltraLowLatency;

    if (init_enc(encoder_, &init_params_) != 0) {
      ShutdownLocked();
      return common::errors::engine::kInvalidEncoder.ToResult();
    }

    buf_fmt_ = ten_bit ? kBufFmtYuv42010Bit : kBufFmtNv12;

    NvencCreateInputBuf cib{};
    cib.version = StructVer(1U);
    cib.width = params.width;
    cib.height = params.height;
    cib.buffer_fmt = buf_fmt_;
    if (create_in(encoder_, &cib) != 0 || cib.input_buffer == nullptr) {
      ShutdownLocked();
      return common::errors::engine::kMemoryError.ToResult();
    }
    input_buf_ = cib.input_buffer;

    NvencCreateBitstreamBuf cbb{};
    cbb.version = StructVer(1U);
    if (create_bs(encoder_, &cbb) != 0 || cbb.bitstream_buffer == nullptr) {
      ShutdownLocked();
      return common::errors::engine::kMemoryError.ToResult();
    }
    bitstream_buf_ = cbb.bitstream_buffer;

    params_ = params;
    frame_counter_ = 0U;
    keyframe_requested_.store(true, std::memory_order_release);
    initialized_ = true;
    return common::Result::Ok();
  }

  std::expected<EncodedVideoFrame, common::Result> Encode(const RawVideoSurface& input,
                                                          bool force_idr) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_ || encoder_ == nullptr) {
      return std::unexpected(common::errors::engine::kInvalidEncoder.ToResult());
    }

    auto lock_in = reinterpret_cast<int (*)(void*, NvencLockInputBuf*)>(fns_[20]);
    auto unlock_in = reinterpret_cast<int (*)(void*, void*)>(fns_[21]);
    auto enc_pic = reinterpret_cast<int (*)(void*, NvencPicParams*)>(fns_[17]);
    auto lock_bs = reinterpret_cast<int (*)(void*, NvencLockBitstream*)>(fns_[18]);
    auto unlock_bs = reinterpret_cast<int (*)(void*, void*)>(fns_[19]);

    const uint32_t w = params_.width;
    const uint32_t h = params_.height;
    const bool ten_bit = (params_.bit_depth == common::VideoBitDepth::k10Bit);
    if (input.storage != RawVideoSurface::Storage::kDmaBufFd && input.plane_data[0] != nullptr) {
      if (input.width != w || input.height != h) {
        return std::unexpected(common::errors::service::kInvalidParam.ToResult());
      }
      const uint32_t min_stride0 =
          (input.storage == RawVideoSurface::Storage::kCpuBgra)
              ? (w * 4U)
              : ((input.storage == RawVideoSurface::Storage::kCpuP010) ? (w * 2U) : w);
      if (input.stride[0] != 0U && input.stride[0] < min_stride0) {
        return std::unexpected(common::errors::service::kInvalidParam.ToResult());
      }
      if (input.plane_data[1] != nullptr && input.stride[1] != 0U &&
          input.stride[1] < min_stride0) {
        return std::unexpected(common::errors::service::kInvalidParam.ToResult());
      }
    }

    const int64_t start_ms = base::TimestampMs();

    NvencLockInputBuf lib{};
    lib.version = StructVer(1U);
    lib.input_buffer = input_buf_;
    if (lock_in(encoder_, &lib) != 0) {
      return std::unexpected(common::errors::engine::kMemoryError.ToResult());
    }
    if (lib.buffer_data_ptr == nullptr) {
      (void)unlock_in(encoder_, input_buf_);
      return std::unexpected(common::errors::engine::kMemoryError.ToResult());
    }

    auto* dst_y = static_cast<uint8_t*>(lib.buffer_data_ptr);
    uint8_t* dst_uv = dst_y + static_cast<size_t>(lib.pitch) * h;

    if (input.storage == RawVideoSurface::Storage::kCpuBgra && input.plane_data[0] != nullptr) {
      if (ten_bit) {
        detail::ConvertBgraToP010(input.plane_data[0], input.stride[0], w, h, dst_y, lib.pitch,
                                  dst_uv, lib.pitch, params_.full_range);
      } else {
        detail::ConvertBgraToNv12(input.plane_data[0], input.stride[0], w, h, dst_y, lib.pitch,
                                  dst_uv, lib.pitch, params_.full_range);
      }
    } else if (input.storage == RawVideoSurface::Storage::kCpuNv12 && !ten_bit &&
               input.plane_data[0] != nullptr) {
      const uint32_t y_stride = (input.stride[0] >= w) ? input.stride[0] : w;
      for (uint32_t row = 0U; row < h; ++row) {
        std::memcpy(dst_y + static_cast<size_t>(row) * lib.pitch,
                    input.plane_data[0] + static_cast<size_t>(row) * y_stride, w);
      }
      if (input.plane_data[1] != nullptr) {
        const uint32_t uv_stride = (input.stride[1] >= w) ? input.stride[1] : w;
        for (uint32_t row = 0U; row < h / 2U; ++row) {
          std::memcpy(dst_uv + static_cast<size_t>(row) * lib.pitch,
                      input.plane_data[1] + static_cast<size_t>(row) * uv_stride, w);
        }
      } else {
        std::memset(dst_uv, 128, static_cast<size_t>(lib.pitch) * (h / 2U));
      }
    } else if (input.storage == RawVideoSurface::Storage::kCpuP010 && ten_bit &&
               input.plane_data[0] != nullptr) {
      const uint32_t row_bytes = w * 2U;
      const uint32_t y_stride = (input.stride[0] >= row_bytes) ? input.stride[0] : row_bytes;
      for (uint32_t row = 0U; row < h; ++row) {
        std::memcpy(dst_y + static_cast<size_t>(row) * lib.pitch,
                    input.plane_data[0] + static_cast<size_t>(row) * y_stride, row_bytes);
      }
      if (input.plane_data[1] != nullptr) {
        const uint32_t uv_stride = (input.stride[1] >= row_bytes) ? input.stride[1] : row_bytes;
        for (uint32_t row = 0U; row < h / 2U; ++row) {
          std::memcpy(dst_uv + static_cast<size_t>(row) * lib.pitch,
                      input.plane_data[1] + static_cast<size_t>(row) * uv_stride, row_bytes);
        }
      } else {
        std::memset(dst_uv, 128, static_cast<size_t>(lib.pitch) * (h / 2U));
      }
    } else {
      // Neutral gray fallback if caller supplied empty surface pointers.
      std::memset(dst_y, 128, static_cast<size_t>(lib.pitch) * h * 3U / 2U);
    }

    const uint32_t input_pitch = lib.pitch;
    (void)unlock_in(encoder_, input_buf_);

    const bool req_kf = keyframe_requested_.exchange(false, std::memory_order_acq_rel);
    const bool gop_due =
        (params_.gop_frames > 0U) && ((frame_counter_ % params_.gop_frames) == 0U);
    const bool emit_idr = force_idr || (frame_counter_ == 0U) || gop_due || req_kf;

    NvencPicParams pp{};
    pp.version = StructVer(4U) | (1U << 31U);
    pp.input_width = w;
    pp.input_height = h;
    pp.input_pitch = input_pitch;
    pp.encode_pic_flags = emit_idr ? (kPicFlagForceIdr | kPicFlagOutputSpsPps) : 0U;
    pp.frame_idx = frame_counter_;
    pp.input_timestamp = static_cast<uint64_t>(std::max<int64_t>(0, input.timestamp_ns));
    pp.input_buffer = input_buf_;
    pp.output_bitstream = bitstream_buf_;
    pp.buffer_fmt = buf_fmt_;
    pp.picture_struct = 1U;  // FRAME

    if (enc_pic(encoder_, &pp) != 0) {
      return std::unexpected(common::errors::engine::kInvalidEncoder.ToResult());
    }

    NvencLockBitstream lb{};
    lb.version = StructVer(2U);
    lb.output_bitstream = bitstream_buf_;
    if (lock_bs(encoder_, &lb) != 0) {
      return std::unexpected(common::errors::engine::kInvalidEncoder.ToResult());
    }
    if (lb.bitstream_buffer_ptr == nullptr || lb.bitstream_size_bytes == 0U) {
      (void)unlock_bs(encoder_, bitstream_buf_);
      return std::unexpected(common::errors::engine::kInvalidEncoder.ToResult());
    }

    std::vector<std::byte> bitstream(lb.bitstream_size_bytes);
    std::memcpy(bitstream.data(), lb.bitstream_buffer_ptr, lb.bitstream_size_bytes);
    (void)unlock_bs(encoder_, bitstream_buf_);

    const int64_t finish_ms = base::TimestampMs();
    ++frame_counter_;

    EncodedVideoFrame out{};
    out.frame_index = input.frame_index;
    out.encode_start_ms = start_ms;
    out.encode_finish_ms = finish_ms;
    out.is_keyframe = IsKeyFrame(params_.codec, bitstream);
    out.is_closed_rap = IsClosedRandomAccessPoint(params_.codec, bitstream);
    out.full_range_flag = ParseVideoFullRange(params_.codec, bitstream);
    out.bitstream = std::move(bitstream);
    return out;
  }

  void RequestKeyframe() override { keyframe_requested_.store(true, std::memory_order_release); }

  common::Result UpdateBitrate(uint32_t target_kbps, uint32_t max_kbps) override {
    if (target_kbps == 0U) {
      return common::errors::service::kInvalidParam.ToResult();
    }
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_ || encoder_ == nullptr) {
      return common::errors::engine::kInvalidEncoder.ToResult();
    }
    auto reconfig = reinterpret_cast<int (*)(void*, NvencReconfigureParams*)>(fns_[33]);
    if (reconfig == nullptr) {
      return common::errors::engine::kNotSupported.ToResult();
    }

    const uint32_t target_bps = target_kbps * 1000U;
    const uint32_t eff_max_kbps = (max_kbps > 0U) ? max_kbps : (target_kbps * 120U) / 100U;
    const uint32_t max_bps = std::max(target_bps, eff_max_kbps * 1000U);
    const uint32_t vbv_bits =
        std::max<uint32_t>(target_bps / std::max(1U, params_.fps) * 2U, 65536U);

    preset_cfg_.cfg[0x03cU / 4U] = target_bps;
    preset_cfg_.cfg[0x040U / 4U] = max_bps;
    preset_cfg_.cfg[0x044U / 4U] = vbv_bits;
    preset_cfg_.cfg[0x048U / 4U] = vbv_bits;

    NvencReconfigureParams rp{};
    rp.version = StructVer(1U) | (1U << 31U);
    rp.reinit_params = init_params_;
    rp.flags = 0U;  // Hot update without forcing IDR or tearing down session.
    if (reconfig(encoder_, &rp) != 0) {
      return common::errors::engine::kInvalidEncoder.ToResult();
    }
    params_.target_kbps = target_kbps;
    params_.max_kbps = eff_max_kbps;
    return common::Result::Ok();
  }

  void Shutdown() override {
    std::lock_guard<std::mutex> lock(mutex_);
    ShutdownLocked();
  }

 private:
  void ShutdownLocked() noexcept {
    if (encoder_ != nullptr) {
      auto destroy_bs = reinterpret_cast<int (*)(void*, void*)>(fns_[16]);
      auto destroy_in = reinterpret_cast<int (*)(void*, void*)>(fns_[14]);
      auto destroy_enc = reinterpret_cast<int (*)(void*)>(fns_[28]);
      if (bitstream_buf_ != nullptr && destroy_bs != nullptr) {
        (void)destroy_bs(encoder_, bitstream_buf_);
      }
      if (input_buf_ != nullptr && destroy_in != nullptr) {
        (void)destroy_in(encoder_, input_buf_);
      }
      if (destroy_enc != nullptr) {
        (void)destroy_enc(encoder_);
      }
    }
    bitstream_buf_ = nullptr;
    input_buf_ = nullptr;
    encoder_ = nullptr;
    if (cu_ctx_ != nullptr && cu_ctx_destroy_ != nullptr) {
      (void)cu_ctx_destroy_(cu_ctx_);
    }
    cu_ctx_ = nullptr;
    cu_ctx_destroy_ = nullptr;
    if (nv_lib_ != nullptr) {
      dlclose(nv_lib_);
      nv_lib_ = nullptr;
    }
    if (cu_lib_ != nullptr) {
      dlclose(cu_lib_);
      cu_lib_ = nullptr;
    }
    initialized_ = false;
  }

  mutable std::mutex mutex_;
  VideoEncoderParams params_{};
  std::string device_name_ = "NVIDIA NVENC";
  void* cu_lib_ = nullptr;
  void* nv_lib_ = nullptr;
  int (*cu_ctx_destroy_)(void*) = nullptr;
  void* cu_ctx_ = nullptr;
  void* encoder_ = nullptr;
  void* input_buf_ = nullptr;
  void* bitstream_buf_ = nullptr;
  std::array<void*, 128> fns_{};
  NvencPresetConfig preset_cfg_{};
  NvencInitParams init_params_{};
  uint32_t buf_fmt_ = kBufFmtNv12;
  uint32_t frame_counter_ = 0U;
  std::atomic<bool> keyframe_requested_{false};
  bool initialized_ = false;
};

}  // namespace

std::unique_ptr<IVideoEncoder> CreateNvencEncoder() { return std::make_unique<NvencEncoder>(); }

}  // namespace openpico::media::video
