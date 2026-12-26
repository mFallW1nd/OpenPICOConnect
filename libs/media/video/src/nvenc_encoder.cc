#include "openpico/media/video/video_encoder.h"

#include <dlfcn.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "bitstream_builders.h"
#include "openpico/base/log.h"
#include "openpico/base/time_util.h"
#include "openpico/common/error_codes.h"
#include "openpico/media/video/bitstream_parser.h"
#include "openpico/media/video/encoder_probe.h"
#include "openpico/media/video/hdr_color_convert.h"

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
    0x0a352289U, 0x0aa7U, 0x4759U, {0x86U, 0x2dU, 0x5dU, 0x15U, 0xcdU, 0x16U, 0xd2U, 0x54U}};
constexpr NvencGuid kPresetP1{
    0xfc0a8d3eU, 0x45f8U, 0x4cf8U, {0x80U, 0xc7U, 0x29U, 0x88U, 0x71U, 0x59U, 0x0eU, 0xbfU}};
constexpr NvencGuid kPresetP4{
    0x90a7b826U, 0xdf06U, 0x4862U, {0xb9U, 0xd2U, 0xcdU, 0x6dU, 0x73U, 0xa0U, 0x86U, 0x81U}};
constexpr NvencGuid kProfileH264High{
    0xe7cbc309U, 0x4f7aU, 0x4b89U, {0xafU, 0x2aU, 0xd5U, 0x37U, 0xc9U, 0x2bU, 0xe3U, 0x10U}};
constexpr NvencGuid kProfileHevcMain{
    0xb514c39aU, 0xb55bU, 0x40faU, {0x87U, 0x8fU, 0xf1U, 0x25U, 0x3bU, 0x4dU, 0xfdU, 0xecU}};
constexpr NvencGuid kProfileHevcMain10{
    0xfa4d2b6cU, 0x3a5bU, 0x411aU, {0x80U, 0x18U, 0x0aU, 0x3fU, 0x5eU, 0x3cU, 0x9bU, 0x44U}};
constexpr NvencGuid kProfileAv1Main{
    0x5f2a39f5U, 0xf14eU, 0x4f95U, {0x9aU, 0x9eU, 0xb7U, 0x6dU, 0x56U, 0x8fU, 0xcfU, 0x97U}};

constexpr uint32_t kApiVer12 = 12U;
constexpr uint32_t StructVer(uint32_t v) noexcept { return kApiVer12 | (v << 16U) | (0x7U << 28U); }

constexpr uint32_t kBufFmtNv12 = 0x00000001U;
constexpr uint32_t kBufFmtYuv42010Bit = 0x00010000U;  // NV_ENC_BUFFER_FORMAT_YUV420_10BIT (P010)
constexpr uint32_t kBufFmtArgb = 0x01000000U;         // NV_ENC_BUFFER_FORMAT_ARGB (LE BGRA32)
constexpr uint32_t kResTypeCudaDevicePtr = 1U;
constexpr uint32_t kTuningUltraLowLatency = 3U;
constexpr uint32_t kPicFlagForceIdr = 1U << 1U;      // NV_ENC_PIC_FLAG_FORCEIDR (0x02)
constexpr uint32_t kPicFlagOutputSpsPps = 1U << 2U;  // NV_ENC_PIC_FLAG_OUTPUT_SPSPPS (0x04)
constexpr uint32_t kRcFlagEnableAq = 1U << 3U;       // NV_ENC_RC_PARAMS::enableAQ
constexpr uint32_t kRcAqStrengthMask = 0xFU << 12U;  // NV_ENC_RC_PARAMS::aqStrength [12..15]
constexpr uint32_t kRcAqStrengthDefault = 8U;        // Balanced desktop text sharpness @ <10ms 4K
constexpr uint32_t kMinVbvBits = 2000000U;           // >= 250 KB VBV floor for crisp 4K IDRs
constexpr uint32_t kAv1LevelAutoselect = 24U;        // NV_ENC_LEVEL_AV1_AUTOSELECT
constexpr uint32_t kAv1PartSizeAutoselect = 0U;      // NV_ENC_AV1_PART_SIZE_AUTOSELECT
constexpr uint32_t kNvencBitDepth8 = 8U;             // NV_ENC_BIT_DEPTH_8 (v12.2+)
constexpr uint32_t kNvencBitDepth10 = 10U;           // NV_ENC_BIT_DEPTH_10 (v12.2+)

constexpr uint32_t kMaxEncodeDim = 16384U;
constexpr size_t kPinnedHostCacheCapacity = 8U;
constexpr unsigned kCuStreamNonBlocking = 1U;
constexpr unsigned kCuMemHostRegisterReadOnly = 0x08U;
constexpr int kCuErrHostMemoryAlreadyRegistered = 712;

size_t QueryOsPageSize() noexcept {
  const long sz = sysconf(_SC_PAGESIZE);
  return (sz > 0) ? static_cast<size_t>(sz) : 4096U;
}

template <typename FnPtr>
FnPtr ResolveCudaSym(void* lib, const char* primary, const char* fallback = nullptr) noexcept {
  void* sym = dlsym(lib, primary);
  if (sym == nullptr && fallback != nullptr) {
    sym = dlsym(lib, fallback);
  }
  return reinterpret_cast<FnPtr>(sym);
}

std::string ResolvePciBusIdFromRenderNode(const std::string& render_node) {
  if (render_node.empty()) return {};
  const std::string node_name = std::filesystem::path(render_node).filename().string();
  if (node_name.rfind("renderD", 0U) != 0U) return {};
  std::error_code ec;
  const auto target =
      std::filesystem::read_symlink(std::filesystem::path("/sys/class/drm") / node_name / "device",
                                    ec);
  if (ec || target.empty()) return {};
  return target.filename().string();
}

struct NvencRateSettings {
  uint32_t target_bps = 0U;
  uint32_t max_bps = 0U;
  uint32_t vbv_bits = 0U;
  uint32_t eff_max_kbps = 0U;
};

NvencRateSettings ComputeNvencRates(uint32_t target_kbps, uint32_t max_kbps) noexcept {
  constexpr uint64_t kMaxBps = static_cast<uint64_t>(UINT32_MAX);
  const uint64_t clamped_target_kbps = std::max<uint64_t>(100ULL, target_kbps);
  const uint64_t eff_max_kbps =
      (max_kbps > 0U) ? max_kbps : (clamped_target_kbps * 120ULL) / 100ULL;
  const uint32_t target_bps =
      static_cast<uint32_t>(std::min<uint64_t>(clamped_target_kbps * 1000ULL, kMaxBps));
  const uint32_t max_bps = std::max(
      target_bps, static_cast<uint32_t>(std::min<uint64_t>(eff_max_kbps * 1000ULL, kMaxBps)));
  // 250 ms VBV window (WP-5 §6.2) with >= 250 KB floor prevents 4K IDR blur at low bitrates.
  const uint32_t vbv_bits = std::max<uint32_t>(target_bps / 4U, kMinVbvBits);
  return {target_bps, max_bps, vbv_bits, static_cast<uint32_t>(std::min(eff_max_kbps, kMaxBps))};
}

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

// Clean-room NVENC v12 NV_ENC_CONFIG_AV1 prefix layout overlaid at NV_ENC_CONFIG + 0x0a8.
struct alignas(8) NvencConfigAv1Prefix {
  uint32_t level;                     // +0x00 (NV_ENC_LEVEL_AV1_AUTOSELECT = 24)
  uint32_t tier;                      // +0x04 (0 = Main tier)
  uint32_t min_part_size;             // +0x08 (0 = AUTOSELECT)
  uint32_t max_part_size;             // +0x0c (0 = AUTOSELECT)
  uint32_t flags;                     // +0x10 bitfields (AnnexB/Timing/SeqHdr/Chroma/BitDepth-8)
  uint32_t idr_period;                // +0x14
  uint32_t intra_refresh_period;      // +0x18
  uint32_t intra_refresh_cnt;         // +0x1c
  uint32_t max_num_ref_frames_dpb;    // +0x20
  uint32_t num_tile_columns;          // +0x24
  uint32_t num_tile_rows;             // +0x28
  uint32_t reserved_pad0;             // +0x2c
  uint32_t* tile_widths;              // +0x30
  uint32_t* tile_heights;             // +0x38
  uint32_t max_temporal_layers_m1;    // +0x40
  uint32_t color_primaries;           // +0x44 (ITU-T H.273)
  uint32_t transfer_characteristics;  // +0x48 (ITU-T H.273)
  uint32_t matrix_coefficients;       // +0x4c (ITU-T H.273)
  uint32_t color_range;               // +0x50 (0 = studio/limited, 1 = full)
  uint32_t chroma_sample_position;    // +0x54 (0 = unknown)
  uint32_t use_bframes_as_ref;        // +0x58
  uint32_t reserved_pad1;             // +0x5c
  void* film_grain_params;            // +0x60
  uint32_t num_fwd_refs;              // +0x68
  uint32_t num_bwd_refs;              // +0x6c
  uint32_t output_bit_depth;          // +0x70 (NVENC v12.2+; reserved=0 under v12.0)
  uint32_t input_bit_depth;           // +0x74 (NVENC v12.2+; reserved=0 under v12.0)
};

static_assert(offsetof(NvencConfigAv1Prefix, flags) == 0x10U);
static_assert(offsetof(NvencConfigAv1Prefix, idr_period) == 0x14U);
static_assert(offsetof(NvencConfigAv1Prefix, tile_widths) == 0x30U);
static_assert(offsetof(NvencConfigAv1Prefix, color_primaries) == 0x44U);
static_assert(offsetof(NvencConfigAv1Prefix, transfer_characteristics) == 0x48U);
static_assert(offsetof(NvencConfigAv1Prefix, matrix_coefficients) == 0x4cU);
static_assert(offsetof(NvencConfigAv1Prefix, color_range) == 0x50U);
static_assert(offsetof(NvencConfigAv1Prefix, film_grain_params) == 0x60U);
static_assert(offsetof(NvencConfigAv1Prefix, output_bit_depth) == 0x70U);
static_assert(offsetof(NvencConfigAv1Prefix, input_bit_depth) == 0x74U);

void ConfigureNvencAv1Prefix(NvencConfigAv1Prefix& av1, const ColorVuiParams& vui, uint32_t gop,
                             bool ten_bit, bool use_v12_2_bit_depth) noexcept {
  av1.level = kAv1LevelAutoselect;
  av1.tier = 0U;
  av1.min_part_size = kAv1PartSizeAutoselect;
  av1.max_part_size = kAv1PartSizeAutoselect;

  // NV_ENC_CONFIG_AV1 bitfields @ +0x10:
  //   bit 0: outputAnnexBFormat = 0 (low-overhead OBU stream)
  //   bit 1: enableTimingInfo = 0
  //   bit 4: disableSeqHdr = 0
  //   bit 5: repeatSeqHdr = 1 (emit OBU_SEQUENCE_HEADER on every keyframe)
  //   bits 7..8: chromaFormatIDC = 1 (YUV 4:2:0)
  //   bits 12..14: inputPixelBitDepthMinus8 (v12.0 ABI: 0=8-bit, 2=10-bit)
  //   bits 15..17: pixelBitDepthMinus8      (v12.0 ABI: 0=8-bit, 2=10-bit)
  constexpr uint32_t kClearMask =
      (1U << 0U) | (1U << 1U) | (1U << 4U) | (0x3U << 7U) | (0x7U << 12U) | (0x7U << 15U);
  av1.flags &= ~kClearMask;
  av1.flags |= (1U << 5U) | (1U << 7U);
  if (use_v12_2_bit_depth) {
    const uint32_t bd = ten_bit ? kNvencBitDepth10 : kNvencBitDepth8;
    av1.input_bit_depth = bd;
    av1.output_bit_depth = bd;
  } else {
    const uint32_t bd_minus8 = ten_bit ? 2U : 0U;
    av1.flags |= (bd_minus8 << 12U) | (bd_minus8 << 15U);
  }

  av1.idr_period = gop;
  av1.color_primaries = vui.color_primaries;
  av1.transfer_characteristics = vui.transfer_characteristics;
  av1.matrix_coefficients = vui.matrix_coefficients;
  av1.color_range = vui.video_full_range_flag ? 1U : 0U;
  av1.chroma_sample_position = 0U;
}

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
  uint32_t version;               // +0x00
  uint32_t flags;                 // +0x04
  void* output_bitstream;         // +0x08
  uint32_t* slice_offsets;        // +0x10
  uint32_t frame_idx;             // +0x18
  uint32_t hw_encode_status;      // +0x1c
  uint32_t num_slices;            // +0x20
  uint32_t bitstream_size_bytes;  // +0x24
  uint64_t output_timestamp;      // +0x28
  uint64_t output_duration;       // +0x30
  void* bitstream_buffer_ptr;     // +0x38
  uint32_t picture_type;          // +0x40
  uint32_t picture_struct;        // +0x44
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

struct alignas(8) NvencRegisterResource {
  uint32_t version;
  uint32_t resource_type;
  uint32_t width;
  uint32_t height;
  uint32_t pitch;
  uint32_t subresource_index;
  void* resource_to_register;
  void* registered_resource;
  uint32_t buffer_format;
  uint32_t buffer_usage;
  void* input_fence_point;
  void* output_fence_point;
  uint32_t reserved1[247];
  void* reserved2[61];
};

struct alignas(8) NvencMapInputResource {
  uint32_t version;
  uint32_t subresource_index;
  void* input_resource;
  void* registered_resource;
  void* mapped_resource;
  uint32_t mapped_buffer_fmt;
  uint32_t reserved1[251];
  void* reserved2[61];
};

struct NvencReconfigureParams {
  uint32_t version;
  uint32_t pad;
  NvencInitParams reinit_params;
  uint32_t flags;
  uint32_t pad2;
};

struct CudaMemcpy2D {
  size_t src_x_in_bytes;
  size_t src_y;
  int src_memory_type;
  const void* src_host;
  uint64_t src_device;
  void* src_array;
  size_t src_pitch;
  size_t dst_x_in_bytes;
  size_t dst_y;
  int dst_memory_type;
  void* dst_host;
  uint64_t dst_device;
  void* dst_array;
  size_t dst_pitch;
  size_t width_in_bytes;
  size_t height;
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
    if (params.width < 16U || params.height < 16U || params.width > kMaxEncodeDim ||
        params.height > kMaxEncodeDim || (params.width % 2U) != 0U ||
        (params.height % 2U) != 0U || params.fps == 0U) {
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

    cu_lib_ = OpenSharedLibraryWithFallbacks("OPENPICO_CUDA_LIB", kCudaLibraryCandidates);
    nv_lib_ = OpenSharedLibraryWithFallbacks("OPENPICO_NVENC_LIB", kNvencLibraryCandidates);
    if (cu_lib_ == nullptr || nv_lib_ == nullptr) {
      ShutdownLocked();
      return common::errors::engine::kNotSupported.ToResult();
    }

    auto cu_init = reinterpret_cast<int (*)(unsigned)>(dlsym(cu_lib_, "cuInit"));
    auto cu_dev_get = reinterpret_cast<int (*)(int*, int)>(dlsym(cu_lib_, "cuDeviceGet"));
    auto cu_dev_by_pci =
        reinterpret_cast<int (*)(int*, const char*)>(dlsym(cu_lib_, "cuDeviceGetByPCIBusId"));
    auto cu_dev_name =
        reinterpret_cast<int (*)(char*, int, int)>(dlsym(cu_lib_, "cuDeviceGetName"));
    auto cu_ctx_create =
        reinterpret_cast<int (*)(void**, unsigned, int)>(dlsym(cu_lib_, "cuCtxCreate_v2"));
    cu_ctx_push_ = reinterpret_cast<int (*)(void*)>(dlsym(cu_lib_, "cuCtxPushCurrent_v2"));
    cu_ctx_pop_ = reinterpret_cast<int (*)(void**)>(dlsym(cu_lib_, "cuCtxPopCurrent_v2"));
    cu_ctx_destroy_ = reinterpret_cast<int (*)(void*)>(dlsym(cu_lib_, "cuCtxDestroy_v2"));
    cu_mem_alloc_pitch_ = reinterpret_cast<int (*)(uint64_t*, size_t*, size_t, size_t, unsigned)>(
        dlsym(cu_lib_, "cuMemAllocPitch_v2"));
    cu_mem_free_ = reinterpret_cast<int (*)(uint64_t)>(dlsym(cu_lib_, "cuMemFree_v2"));
    cu_memcpy_2d_ =
        reinterpret_cast<int (*)(const CudaMemcpy2D*)>(dlsym(cu_lib_, "cuMemcpy2D_v2"));
    cu_memcpy_2d_async_ = ResolveCudaSym<int (*)(const CudaMemcpy2D*, void*)>(
        cu_lib_, "cuMemcpy2DAsync_v2", "cuMemcpy2DAsync");
    cu_memset_d2d8_ = reinterpret_cast<int (*)(uint64_t, size_t, uint8_t, size_t, size_t)>(
        dlsym(cu_lib_, "cuMemsetD2D8_v2"));
    cu_memset_d2d8_async_ = ResolveCudaSym<int (*)(uint64_t, size_t, uint8_t, size_t, size_t,
                                                   void*)>(cu_lib_, "cuMemsetD2D8Async");
    cu_mem_host_register_ = ResolveCudaSym<int (*)(void*, size_t, unsigned)>(
        cu_lib_, "cuMemHostRegister_v2", "cuMemHostRegister");
    cu_mem_host_unregister_ =
        ResolveCudaSym<int (*)(void*)>(cu_lib_, "cuMemHostUnregister");
    cu_stream_create_ =
        ResolveCudaSym<int (*)(void**, unsigned)>(cu_lib_, "cuStreamCreate");
    cu_stream_destroy_ = ResolveCudaSym<int (*)(void*)>(
        cu_lib_, "cuStreamDestroy_v2", "cuStreamDestroy");
    cu_stream_sync_ =
        ResolveCudaSym<int (*)(void*)>(cu_lib_, "cuStreamSynchronize");
    page_size_ = QueryOsPageSize();
    auto create_inst =
        reinterpret_cast<int (*)(void*)>(dlsym(nv_lib_, "NvEncodeAPICreateInstance"));
    if (cu_init == nullptr || cu_dev_get == nullptr || cu_ctx_create == nullptr ||
        cu_ctx_destroy_ == nullptr || create_inst == nullptr) {
      ShutdownLocked();
      return common::errors::engine::kNotSupported.ToResult();
    }

    if (cu_init(0U) != 0) {
      ShutdownLocked();
      return common::errors::engine::kNotSupported.ToResult();
    }
    int cu_dev = 0;
    bool dev_resolved = false;
    if (!params.render_node.empty() && cu_dev_by_pci != nullptr) {
      const std::string pci_bus_id = ResolvePciBusIdFromRenderNode(params.render_node);
      if (!pci_bus_id.empty()) {
        if (cu_dev_by_pci(&cu_dev, pci_bus_id.c_str()) != 0) {
          ShutdownLocked();
          return common::errors::engine::kNotSupported.ToResult();
        }
        dev_resolved = true;
      }
    }
    if (!dev_resolved && cu_dev_get(&cu_dev, 0) != 0) {
      ShutdownLocked();
      return common::errors::engine::kNotSupported.ToResult();
    }
    if (cu_ctx_create(&cu_ctx_, 0U, cu_dev) != 0 || cu_ctx_ == nullptr) {
      ShutdownLocked();
      return common::errors::engine::kNotSupported.ToResult();
    }
    if (cu_ctx_pop_ != nullptr) {
      void* popped = nullptr;
      (void)cu_ctx_pop_(&popped);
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
    auto create_bs = reinterpret_cast<int (*)(void*, NvencCreateBitstreamBuf*)>(fns_[15]);
    if (open_ex == nullptr || get_guid_cnt == nullptr || get_guids == nullptr ||
        get_preset_ex == nullptr || init_enc == nullptr || create_bs == nullptr) {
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
        const uint32_t safe_cnt = std::min(out_cnt, guid_cnt);
        for (uint32_t i = 0U; i < safe_cnt; ++i) {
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

    // Prefer P1 + ULTRA_LOW_LATENCY + Spatial AQ for 4K@90fps (<10ms p50 on RTX 3060).
    NvencGuid chosen_preset = kPresetP1;
    preset_cfg_ = NvencPresetConfig{};
    preset_cfg_.version = StructVer(4U);
    preset_cfg_.cfg[0] = StructVer(8U) | (1U << 31U);
    if (get_preset_ex(encoder_, codec_guid, chosen_preset, kTuningUltraLowLatency, &preset_cfg_) !=
        0) {
      chosen_preset = kPresetP4;
      preset_cfg_ = NvencPresetConfig{};
      preset_cfg_.version = StructVer(4U);
      preset_cfg_.cfg[0] = StructVer(8U) | (1U << 31U);
      if (get_preset_ex(encoder_, codec_guid, chosen_preset, kTuningUltraLowLatency,
                        &preset_cfg_) != 0) {
        LogLastErrorLocked("nvEncGetEncodePresetConfigEx");
        ShutdownLocked();
        return common::errors::engine::kInvalidEncoder.ToResult();
      }
    }

    // Configure strict WP-5 low-latency closed-GOP IPPP parameters + VUI + Spatial AQ.
    const uint32_t gop = (params.gop_frames > 0U) ? params.gop_frames : 0xFFFFFFFFU;
    const NvencRateSettings rates =
        ComputeNvencRates(params.target_kbps, params.EffectiveMaxKbps());
    const ColorVuiParams vui = ComputeColorVuiParams(params.color_space, params.full_range);
    const uint32_t full_range_bit = vui.video_full_range_flag ? 1U : 0U;

    if (params.codec == common::VideoCodecType::kH264) {
      std::memcpy(&preset_cfg_.cfg[1], &kProfileH264High, sizeof(NvencGuid));
      // h264Config.h264VUIParameters (NVENC v12.0 ABI): ITU-T H.273 colorimetry + VUI in SPS.
      preset_cfg_.cfg[0x0f8U / 4U] = 1U;                             // videoSignalTypePresentFlag
      preset_cfg_.cfg[0x0fcU / 4U] = 5U;                             // videoFormat = Unspecified
      preset_cfg_.cfg[0x100U / 4U] = full_range_bit;                 // videoFullRangeFlag
      preset_cfg_.cfg[0x104U / 4U] = 1U;                             // colourDescriptionPresentFlag
      preset_cfg_.cfg[0x108U / 4U] = vui.color_primaries;            // colourPrimaries
      preset_cfg_.cfg[0x10cU / 4U] = vui.transfer_characteristics;   // transferCharacteristics
      preset_cfg_.cfg[0x110U / 4U] = vui.matrix_coefficients;        // colourMatrix
    } else if (params.codec == common::VideoCodecType::kH265) {
      const NvencGuid& prof = ten_bit ? kProfileHevcMain10 : kProfileHevcMain;
      std::memcpy(&preset_cfg_.cfg[1], &prof, sizeof(NvencGuid));
      // hevcConfig bitfield @ +0x0b8: bit 7 = repeatSPSPPS, bits 11..13 = pixelBitDepthMinus8.
      preset_cfg_.cfg[0x0b8U / 4U] |= (1U << 7U);
      if (ten_bit) {
        preset_cfg_.cfg[0x0b8U / 4U] &= ~(0x7U << 11U);
        preset_cfg_.cfg[0x0b8U / 4U] |= (2U << 11U);
      }
      // hevcConfig.hevcVUIParameters (NVENC v12.0 ABI): BT.709 SDR or BT.2020 PQ HDR10 VUI.
      preset_cfg_.cfg[0x0f0U / 4U] = 1U;                             // videoSignalTypePresentFlag
      preset_cfg_.cfg[0x0f4U / 4U] = 5U;                             // videoFormat = Unspecified
      preset_cfg_.cfg[0x0f8U / 4U] = full_range_bit;                 // videoFullRangeFlag
      preset_cfg_.cfg[0x0fcU / 4U] = 1U;                             // colourDescriptionPresentFlag
      preset_cfg_.cfg[0x100U / 4U] = vui.color_primaries;            // colourPrimaries
      preset_cfg_.cfg[0x104U / 4U] = vui.transfer_characteristics;   // transferCharacteristics
      preset_cfg_.cfg[0x108U / 4U] = vui.matrix_coefficients;        // colourMatrix
    } else if (params.codec == common::VideoCodecType::kAv1) {
      std::memcpy(&preset_cfg_.cfg[1], &kProfileAv1Main, sizeof(NvencGuid));
      NvencConfigAv1Prefix av1{};
      std::memcpy(&av1, &preset_cfg_.cfg[0x0a8U / 4U], sizeof(av1));
      ConfigureNvencAv1Prefix(av1, vui, gop, ten_bit, /*use_v12_2_bit_depth=*/false);
      std::memcpy(&preset_cfg_.cfg[0x0a8U / 4U], &av1, sizeof(av1));
    }

    preset_cfg_.cfg[0x014U / 4U] = gop;               // gopLength
    preset_cfg_.cfg[0x018U / 4U] = 1U;                // frameIntervalP = 1 (0 B-frames!)
    preset_cfg_.cfg[0x02cU / 4U] = 2U;                // rateControlMode = CBR
    preset_cfg_.cfg[0x03cU / 4U] = rates.target_bps;  // averageBitRate
    preset_cfg_.cfg[0x040U / 4U] = rates.max_bps;     // maxBitRate
    preset_cfg_.cfg[0x044U / 4U] = rates.vbv_bits;    // vbvBufferSize (250 ms, >= 250 KB)
    preset_cfg_.cfg[0x048U / 4U] = rates.vbv_bits;    // vbvInitialDelay
    // Enable Spatial AQ (aqStrength=8) for crisp 4K desktop text within 90fps latency budget.
    preset_cfg_.cfg[0x04cU / 4U] =
        (preset_cfg_.cfg[0x04cU / 4U] & ~kRcAqStrengthMask) | kRcFlagEnableAq |
        (kRcAqStrengthDefault << 12U);
    if (params.codec == common::VideoCodecType::kH265) {
      preset_cfg_.cfg[0x0bcU / 4U] = gop;  // hevcConfig.idrPeriod
    }

    init_params_ = NvencInitParams{};
    init_params_.version = StructVer(5U) | (1U << 31U);
    init_params_.encode_guid = codec_guid;
    init_params_.preset_guid = chosen_preset;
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

    const int init_rc = init_enc(encoder_, &init_params_);
    if (init_rc != 0) {
      LogLastErrorLocked("nvEncInitializeEncoder", init_rc);
      ShutdownLocked();
      return common::errors::engine::kInvalidEncoder.ToResult();
    }

    buf_fmt_ = ten_bit ? kBufFmtYuv42010Bit : kBufFmtNv12;

    NvencCreateBitstreamBuf cbb{};
    cbb.version = StructVer(1U);
    if (create_bs(encoder_, &cbb) != 0 || cbb.bitstream_buffer == nullptr) {
      LogLastErrorLocked("nvEncCreateBitstreamBuffer");
      ShutdownLocked();
      return common::errors::engine::kMemoryError.ToResult();
    }
    bitstream_buf_ = cbb.bitstream_buffer;

    params_ = params;
    // Register native CUDA ARGB (LE BGRA32) surface for zero-CPU GPU hardware CSC on SDR paths;
    // HDR10 PQ and 10-bit AV1 submit directly through the pinned P010 (YUV420_10BIT) input path.
    const bool prefer_p010_only =
        (params.color_space == VideoColorSpace::kHdr10PqBt2020) ||
        (params.codec == common::VideoCodecType::kAv1 && ten_bit);
    if (prefer_p010_only || !InitCudaArgbSurfaceLocked()) {
      if (!EnsureFallbackInputBufferLocked()) {
        ShutdownLocked();
        return common::errors::engine::kMemoryError.ToResult();
      }
    }

    frame_counter_ = 0U;
    last_argb_src_w_ = 0U;
    last_argb_src_h_ = 0U;
    served_keyframe_req_seq_ = 0U;
    keyframe_req_seq_.store(1U, std::memory_order_release);
    initialized_ = true;
    return common::Result::Ok();
  }

  std::expected<EncodedVideoFrame, common::Result> Encode(const RawVideoSurface& input,
                                                          bool force_idr) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_ || encoder_ == nullptr) {
      return std::unexpected(common::errors::engine::kInvalidEncoder.ToResult());
    }
    if (input.storage == RawVideoSurface::Storage::kDmaBufFd) {
      return std::unexpected(common::errors::engine::kNotSupported.ToResult());
    }

    const uint32_t w = params_.width;
    const uint32_t h = params_.height;
    const bool ten_bit = (params_.bit_depth == common::VideoBitDepth::k10Bit);
    if (input.plane_data[0] == nullptr) {
      return std::unexpected(common::errors::service::kInvalidParam.ToResult());
    }
    const bool is_hdr_rgb_10bit =
        (input.storage == RawVideoSurface::Storage::kCpuAbgr2101010) ||
        (input.storage == RawVideoSurface::Storage::kCpuRgba16F);
    if ((input.storage == RawVideoSurface::Storage::kCpuNv12 && ten_bit) ||
        ((input.storage == RawVideoSurface::Storage::kCpuP010 || is_hdr_rgb_10bit) && !ten_bit)) {
      return std::unexpected(common::errors::service::kInvalidParam.ToResult());
    }
    const uint32_t src_w = input.width;
    const uint32_t src_h = input.height;
    if (src_w == 0U || src_h == 0U || src_w > w || src_h > h) {
      return std::unexpected(common::errors::service::kInvalidParam.ToResult());
    }
    uint32_t min_stride0 = src_w;
    switch (input.storage) {
      case RawVideoSurface::Storage::kCpuRgba16F:
        min_stride0 = src_w * 8U;
        break;
      case RawVideoSurface::Storage::kCpuBgra:
      case RawVideoSurface::Storage::kCpuAbgr2101010:
        min_stride0 = src_w * 4U;
        break;
      case RawVideoSurface::Storage::kCpuP010:
        min_stride0 = src_w * 2U;
        break;
      case RawVideoSurface::Storage::kCpuNv12:
      case RawVideoSurface::Storage::kDmaBufFd:
      default:
        min_stride0 = src_w;
        break;
    }
    if (input.stride[0] != 0U && input.stride[0] < min_stride0) {
      return std::unexpected(common::errors::service::kInvalidParam.ToResult());
    }
    if (input.plane_data[1] != nullptr && input.stride[1] != 0U &&
        input.stride[1] < min_stride0) {
      return std::unexpected(common::errors::service::kInvalidParam.ToResult());
    }

    auto enc_pic = reinterpret_cast<int (*)(void*, NvencPicParams*)>(fns_[17]);
    auto lock_bs = reinterpret_cast<int (*)(void*, NvencLockBitstream*)>(fns_[18]);
    auto unlock_bs = reinterpret_cast<int (*)(void*, void*)>(fns_[19]);

    const int64_t start_us = base::TimestampUs();
    const int64_t start_ms = start_us / 1000LL;

    void* pic_input_ptr = nullptr;
    uint32_t pic_input_pitch = 0U;
    uint32_t pic_buf_fmt = buf_fmt_;
    bool mapped_cuda_argb = false;

    const bool use_cuda_argb = (input.storage == RawVideoSurface::Storage::kCpuBgra) &&
                               (params_.color_space == VideoColorSpace::kSdrBt709) &&
                               !(params_.codec == common::VideoCodecType::kAv1 && ten_bit) &&
                               (input.plane_data[0] != nullptr) &&
                               (argb_reg_handle_ != nullptr) && (argb_dev_ptr_ != 0U);
    if (use_cuda_argb) {
      auto map_res = reinterpret_cast<int (*)(void*, NvencMapInputResource*)>(fns_[26]);
      if (map_res == nullptr || !UploadCudaArgbLocked(input, src_w, src_h)) {
        return std::unexpected(common::errors::engine::kMemoryError.ToResult());
      }
      NvencMapInputResource mr{};
      mr.version = StructVer(4U);
      mr.registered_resource = argb_reg_handle_;
      const int mrc = map_res(encoder_, &mr);
      if (mrc != 0 || mr.mapped_resource == nullptr) {
        LogLastErrorLocked("nvEncMapInputResource", mrc);
        return std::unexpected(common::errors::engine::kMemoryError.ToResult());
      }
      pic_input_ptr = mr.mapped_resource;
      pic_input_pitch = static_cast<uint32_t>(argb_dev_pitch_);
      pic_buf_fmt = kBufFmtArgb;
      mapped_cuda_argb = true;
    } else {
      if (!EnsureFallbackInputBufferLocked()) {
        return std::unexpected(common::errors::engine::kMemoryError.ToResult());
      }
      if (!UploadFallbackInputLocked(input, src_w, src_h, ten_bit, &pic_input_pitch)) {
        return std::unexpected(common::errors::engine::kMemoryError.ToResult());
      }
      pic_input_ptr = input_buf_;
      pic_buf_fmt = buf_fmt_;
    }

    auto unmap_if_needed = [&]() {
      if (mapped_cuda_argb && pic_input_ptr != nullptr) {
        auto unmap_res = reinterpret_cast<int (*)(void*, void*)>(fns_[27]);
        if (unmap_res != nullptr) {
          (void)unmap_res(encoder_, pic_input_ptr);
        }
        mapped_cuda_argb = false;
      }
    };

    const uint64_t req_seq = keyframe_req_seq_.load(std::memory_order_acquire);
    const bool req_kf = (req_seq != served_keyframe_req_seq_);
    const bool gop_due =
        (params_.gop_frames > 0U) && ((frame_counter_ % params_.gop_frames) == 0U);
    const bool emit_idr = force_idr || (frame_counter_ == 0U) || gop_due || req_kf;

    NvencPicParams pp{};
    pp.version = StructVer(4U) | (1U << 31U);
    pp.input_width = w;
    pp.input_height = h;
    pp.input_pitch = pic_input_pitch;
    pp.encode_pic_flags = emit_idr ? (kPicFlagForceIdr | kPicFlagOutputSpsPps) : 0U;
    pp.frame_idx = frame_counter_;
    pp.input_timestamp = static_cast<uint64_t>(std::max<int64_t>(0, input.timestamp_ns));
    pp.input_buffer = pic_input_ptr;
    pp.output_bitstream = bitstream_buf_;
    pp.buffer_fmt = pic_buf_fmt;
    pp.picture_struct = 1U;  // FRAME

    const int enc_rc = enc_pic(encoder_, &pp);
    if (enc_rc != 0) {
      unmap_if_needed();
      LogLastErrorLocked("nvEncEncodePicture", enc_rc);
      return std::unexpected(common::errors::engine::kInvalidEncoder.ToResult());
    }

    NvencLockBitstream lb{};
    lb.version = StructVer(2U);
    lb.output_bitstream = bitstream_buf_;
    const int lb_rc = lock_bs(encoder_, &lb);
    if (lb_rc != 0) {
      unmap_if_needed();
      LogLastErrorLocked("nvEncLockBitstream", lb_rc);
      return std::unexpected(common::errors::engine::kInvalidEncoder.ToResult());
    }
    if (lb.bitstream_buffer_ptr == nullptr || lb.bitstream_size_bytes == 0U) {
      (void)unlock_bs(encoder_, bitstream_buf_);
      unmap_if_needed();
      return std::unexpected(common::errors::engine::kInvalidEncoder.ToResult());
    }

    std::vector<std::byte> bitstream(lb.bitstream_size_bytes);
    std::memcpy(bitstream.data(), lb.bitstream_buffer_ptr, lb.bitstream_size_bytes);
    (void)unlock_bs(encoder_, bitstream_buf_);
    unmap_if_needed();

    const int64_t finish_us = base::TimestampUs();
    const int64_t finish_ms = finish_us / 1000LL;
    if (emit_idr) {
      served_keyframe_req_seq_ = req_seq;
    }
    ++frame_counter_;

    EncodedVideoFrame out{};
    out.frame_index = input.frame_index;
    out.encode_start_ms = start_ms;
    out.encode_finish_ms = finish_ms;
    out.encode_duration_us = std::max<int64_t>(0, finish_us - start_us);
    out.is_closed_rap = IsClosedRandomAccessPoint(params_.codec, bitstream);
    out.is_keyframe = out.is_closed_rap || IsKeyFrame(params_.codec, bitstream);
    out.nal_flags_verified = true;
    out.full_range_flag = out.is_keyframe ? ParseVideoFullRange(params_.codec, bitstream) : -1;
    out.bitstream = std::move(bitstream);
    return out;
  }

  void RequestKeyframe() override {
    keyframe_req_seq_.fetch_add(1U, std::memory_order_release);
  }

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

    const NvencRateSettings rates = ComputeNvencRates(target_kbps, max_kbps);
    const std::array<uint32_t, 4> saved_rc{
        preset_cfg_.cfg[0x03cU / 4U],
        preset_cfg_.cfg[0x040U / 4U],
        preset_cfg_.cfg[0x044U / 4U],
        preset_cfg_.cfg[0x048U / 4U],
    };

    preset_cfg_.cfg[0x03cU / 4U] = rates.target_bps;
    preset_cfg_.cfg[0x040U / 4U] = rates.max_bps;
    preset_cfg_.cfg[0x044U / 4U] = rates.vbv_bits;
    preset_cfg_.cfg[0x048U / 4U] = rates.vbv_bits;

    NvencReconfigureParams rp{};
    rp.version = StructVer(1U) | (1U << 31U);
    rp.reinit_params = init_params_;
    rp.flags = 0U;  // Hot update without forcing IDR or tearing down session.
    const int rc = reconfig(encoder_, &rp);
    if (rc != 0) {
      preset_cfg_.cfg[0x03cU / 4U] = saved_rc[0];
      preset_cfg_.cfg[0x040U / 4U] = saved_rc[1];
      preset_cfg_.cfg[0x044U / 4U] = saved_rc[2];
      preset_cfg_.cfg[0x048U / 4U] = saved_rc[3];
      LogLastErrorLocked("nvEncReconfigureEncoder", rc);
      return common::errors::engine::kInvalidEncoder.ToResult();
    }
    params_.target_kbps = target_kbps;
    params_.max_kbps = rates.eff_max_kbps;
    return common::Result::Ok();
  }

  void Shutdown() override {
    std::lock_guard<std::mutex> lock(mutex_);
    ShutdownLocked();
  }

 private:
  struct CudaCtxGuard {
    int (*pop_fn)(void**) = nullptr;
    bool pushed = false;

    CudaCtxGuard(int (*push_fn)(void*), int (*pop)(void**), void* ctx) noexcept : pop_fn(pop) {
      if (push_fn != nullptr && pop_fn != nullptr && ctx != nullptr) {
        pushed = (push_fn(ctx) == 0);
      }
    }
    ~CudaCtxGuard() noexcept {
      if (pushed && pop_fn != nullptr) {
        void* prev = nullptr;
        (void)pop_fn(&prev);
      }
    }
  };

  void LogLastErrorLocked(const char* op, int rc = -1) noexcept {
    const char* err_str = nullptr;
    if (encoder_ != nullptr && fns_[38] != nullptr) {
      auto last_err = reinterpret_cast<const char* (*)(void*)>(fns_[38]);
      err_str = last_err(encoder_);
    }
    OPENPICO_LOG_WARN("NvencEncoder: {} failed (rc={}, detail='{}')", op, rc,
                      (err_str != nullptr && err_str[0] != '\0') ? err_str : "none");
  }

  bool InitCudaArgbSurfaceLocked() noexcept {
    if (cu_ctx_push_ == nullptr || cu_ctx_pop_ == nullptr || cu_mem_alloc_pitch_ == nullptr ||
        cu_mem_free_ == nullptr || cu_memcpy_2d_ == nullptr || cu_memset_d2d8_ == nullptr) {
      return false;
    }
    auto reg_res = reinterpret_cast<int (*)(void*, NvencRegisterResource*)>(fns_[31]);
    auto map_res = reinterpret_cast<int (*)(void*, NvencMapInputResource*)>(fns_[26]);
    auto unmap_res = reinterpret_cast<int (*)(void*, void*)>(fns_[27]);
    if (reg_res == nullptr || map_res == nullptr || unmap_res == nullptr) {
      return false;
    }

    const size_t row_bytes = static_cast<size_t>(params_.width) * 4U;
    uint64_t dev_ptr = 0U;
    size_t dev_pitch = 0U;
    {
      CudaCtxGuard ctx_guard(cu_ctx_push_, cu_ctx_pop_, cu_ctx_);
      if (!ctx_guard.pushed) return false;
      if (cu_mem_alloc_pitch_(&dev_ptr, &dev_pitch, row_bytes, params_.height, 16U) != 0 ||
          dev_ptr == 0U) {
        return false;
      }
      if (dev_pitch < row_bytes || dev_pitch > std::numeric_limits<uint32_t>::max()) {
        (void)cu_mem_free_(dev_ptr);
        return false;
      }
      // Pre-zero VRAM so alignment margins stay pure black with 0.00 ms steady-state pad cost.
      (void)cu_memset_d2d8_(dev_ptr, dev_pitch, 0U, row_bytes, params_.height);
    }

    NvencRegisterResource rr{};
    rr.version = StructVer(3U);
    rr.resource_type = kResTypeCudaDevicePtr;
    rr.width = params_.width;
    rr.height = params_.height;
    rr.pitch = static_cast<uint32_t>(dev_pitch);
    rr.resource_to_register = reinterpret_cast<void*>(dev_ptr);
    rr.buffer_format = kBufFmtArgb;
    rr.buffer_usage = 0U;  // NV_ENC_INPUT_IMAGE
    if (reg_res(encoder_, &rr) != 0 || rr.registered_resource == nullptr) {
      CudaCtxGuard ctx_guard(cu_ctx_push_, cu_ctx_pop_, cu_ctx_);
      if (ctx_guard.pushed) (void)cu_mem_free_(dev_ptr);
      return false;
    }

    argb_dev_ptr_ = dev_ptr;
    argb_dev_pitch_ = dev_pitch;
    argb_reg_handle_ = rr.registered_resource;

    // Create a dedicated non-blocking CUDA stream and bind it to NVENC I/O when supported so
    // pinned host->device DMA runs directly into hardware CSC/encode with zero host sync stall.
    if (cu_stream_create_ != nullptr && cu_stream_destroy_ != nullptr) {
      CudaCtxGuard ctx_guard(cu_ctx_push_, cu_ctx_pop_, cu_ctx_);
      if (ctx_guard.pushed &&
          cu_stream_create_(&cu_stream_, kCuStreamNonBlocking) == 0 && cu_stream_ != nullptr) {
        auto set_io_streams = reinterpret_cast<int (*)(void*, void*, void*)>(fns_[39]);
        if (set_io_streams != nullptr &&
            set_io_streams(encoder_, &cu_stream_, &cu_stream_) == 0) {
          io_cuda_stream_bound_ = true;
        }
      }
    }
    return true;
  }

  void EnsureHostRangePinnedLocked(const void* ptr, size_t byte_len) noexcept {
    if (cu_mem_host_register_ == nullptr || cu_mem_host_unregister_ == nullptr ||
        ptr == nullptr || byte_len == 0U || page_size_ == 0U) {
      return;
    }
    const uintptr_t raw_addr = reinterpret_cast<uintptr_t>(ptr);
    if (raw_addr > (UINTPTR_MAX - byte_len)) return;
    const uintptr_t raw_end = raw_addr + byte_len;
    const uintptr_t mask = page_size_ - 1U;
    if (raw_end > (UINTPTR_MAX - mask)) return;
    const uintptr_t aligned_base = raw_addr & ~mask;
    const uintptr_t aligned_end = (raw_end + mask) & ~mask;
    if (aligned_end <= aligned_base) return;
    const size_t aligned_size = static_cast<size_t>(aligned_end - aligned_base);

    for (auto& entry : pinned_ranges_) {
      if (entry.aligned_base <= aligned_base &&
          (entry.aligned_base + entry.aligned_size) >= aligned_end) {
        entry.last_use = ++pin_lru_clock_;
        return;
      }
    }

    // Evict any partially overlapping cached range before registering the new extent.
    for (auto it = pinned_ranges_.begin(); it != pinned_ranges_.end();) {
      const uintptr_t entry_end = it->aligned_base + it->aligned_size;
      const bool overlaps = (aligned_base < entry_end) && (it->aligned_base < aligned_end);
      if (overlaps) {
        if (it->we_registered) {
          (void)cu_mem_host_unregister_(reinterpret_cast<void*>(it->aligned_base));
        }
        it = pinned_ranges_.erase(it);
      } else {
        ++it;
      }
    }

    if (pinned_ranges_.size() >= kPinnedHostCacheCapacity) {
      auto lru = std::min_element(
          pinned_ranges_.begin(), pinned_ranges_.end(),
          [](const PinnedHostRange& a, const PinnedHostRange& b) noexcept {
            return a.last_use < b.last_use;
          });
      if (lru != pinned_ranges_.end()) {
        if (lru->we_registered) {
          (void)cu_mem_host_unregister_(reinterpret_cast<void*>(lru->aligned_base));
        }
        pinned_ranges_.erase(lru);
      }
    }

    void* const reg_ptr = reinterpret_cast<void*>(aligned_base);
    int rc = cu_mem_host_register_(reg_ptr, aligned_size, kCuMemHostRegisterReadOnly);
    if (rc != 0 && rc != kCuErrHostMemoryAlreadyRegistered) {
      rc = cu_mem_host_register_(reg_ptr, aligned_size, 0U);
    }

    PinnedHostRange entry{};
    entry.aligned_base = aligned_base;
    entry.aligned_size = aligned_size;
    entry.last_use = ++pin_lru_clock_;
    entry.we_registered = (rc == 0);
    pinned_ranges_.push_back(entry);
  }

  bool UploadCudaArgbLocked(const RawVideoSurface& input, uint32_t src_w, uint32_t src_h) noexcept {
    CudaCtxGuard ctx_guard(cu_ctx_push_, cu_ctx_pop_, cu_ctx_);
    if (!ctx_guard.pushed) return false;

    const bool use_async = (cu_stream_ != nullptr && cu_memcpy_2d_async_ != nullptr &&
                            (io_cuda_stream_bound_ || cu_stream_sync_ != nullptr));
    const uint32_t w = params_.width;
    const uint32_t h = params_.height;
    // Only re-zero right/bottom alignment margins if active capture dimensions shrank.
    if (src_w < last_argb_src_w_ && src_w < w) {
      const uint64_t right_ptr = argb_dev_ptr_ + static_cast<uint64_t>(src_w) * 4U;
      const size_t pad_w = static_cast<size_t>(w - src_w) * 4U;
      if (use_async && cu_memset_d2d8_async_ != nullptr) {
        (void)cu_memset_d2d8_async_(right_ptr, argb_dev_pitch_, 0U, pad_w, src_h, cu_stream_);
      } else {
        (void)cu_memset_d2d8_(right_ptr, argb_dev_pitch_, 0U, pad_w, src_h);
      }
    }
    if (src_h < last_argb_src_h_ && src_h < h) {
      const uint64_t bot_ptr =
          argb_dev_ptr_ + static_cast<uint64_t>(src_h) * static_cast<uint64_t>(argb_dev_pitch_);
      const size_t row_w = static_cast<size_t>(w) * 4U;
      if (use_async && cu_memset_d2d8_async_ != nullptr) {
        (void)cu_memset_d2d8_async_(bot_ptr, argb_dev_pitch_, 0U, row_w, h - src_h, cu_stream_);
      } else {
        (void)cu_memset_d2d8_(bot_ptr, argb_dev_pitch_, 0U, row_w, h - src_h);
      }
    }
    last_argb_src_w_ = src_w;
    last_argb_src_h_ = src_h;

    const size_t copy_w = static_cast<size_t>(src_w) * 4U;
    const size_t src_pitch = (input.stride[0] >= copy_w) ? input.stride[0] : copy_w;
    const size_t host_span =
        (src_h > 1U) ? (static_cast<size_t>(src_h - 1U) * src_pitch + copy_w) : copy_w;
    EnsureHostRangePinnedLocked(input.plane_data[0], host_span);

    CudaMemcpy2D cp{};
    cp.src_memory_type = 1;  // CU_MEMORYTYPE_HOST
    cp.src_host = input.plane_data[0];
    cp.src_pitch = src_pitch;
    cp.dst_memory_type = 2;  // CU_MEMORYTYPE_DEVICE
    cp.dst_device = argb_dev_ptr_;
    cp.dst_pitch = argb_dev_pitch_;
    cp.width_in_bytes = copy_w;
    cp.height = src_h;

    if (use_async) {
      if (cu_memcpy_2d_async_(&cp, cu_stream_) != 0) {
        return cu_memcpy_2d_(&cp) == 0;
      }
      if (!io_cuda_stream_bound_) {
        return cu_stream_sync_(cu_stream_) == 0;
      }
      return true;
    }
    return cu_memcpy_2d_(&cp) == 0;
  }

  bool EnsureFallbackInputBufferLocked() noexcept {
    if (input_buf_ != nullptr) return true;
    auto create_in = reinterpret_cast<int (*)(void*, NvencCreateInputBuf*)>(fns_[13]);
    if (create_in == nullptr) return false;
    NvencCreateInputBuf cib{};
    cib.version = StructVer(1U);
    cib.width = params_.width;
    cib.height = params_.height;
    cib.buffer_fmt = buf_fmt_;
    const int rc = create_in(encoder_, &cib);
    if (rc != 0 || cib.input_buffer == nullptr) {
      LogLastErrorLocked("nvEncCreateInputBuffer", rc);
      return false;
    }
    input_buf_ = cib.input_buffer;
    return true;
  }

  bool UploadFallbackInputLocked(const RawVideoSurface& input, uint32_t src_w, uint32_t src_h,
                                 bool ten_bit, uint32_t* out_pitch) noexcept {
    auto lock_in = reinterpret_cast<int (*)(void*, NvencLockInputBuf*)>(fns_[20]);
    auto unlock_in = reinterpret_cast<int (*)(void*, void*)>(fns_[21]);
    if (lock_in == nullptr || unlock_in == nullptr) return false;

    NvencLockInputBuf lib{};
    lib.version = StructVer(1U);
    lib.input_buffer = input_buf_;
    if (lock_in(encoder_, &lib) != 0) return false;
    if (lib.buffer_data_ptr == nullptr) {
      (void)unlock_in(encoder_, input_buf_);
      return false;
    }

    const uint32_t w = params_.width;
    const uint32_t h = params_.height;
    const uint32_t min_pitch = ten_bit ? (w * 2U) : w;
    if (lib.pitch < min_pitch) {
      (void)unlock_in(encoder_, input_buf_);
      return false;
    }
    auto* dst_y = static_cast<uint8_t*>(lib.buffer_data_ptr);
    uint8_t* dst_uv = dst_y + static_cast<size_t>(lib.pitch) * h;

    if (input.storage == RawVideoSurface::Storage::kCpuBgra && input.plane_data[0] != nullptr) {
      if (ten_bit) {
        if (params_.color_space == VideoColorSpace::kHdr10PqBt2020) {
          ConvertBgraToP010Bt2020(input.plane_data[0], src_w, src_h, input.stride[0], dst_y,
                                  lib.pitch, dst_uv, lib.pitch, params_.full_range);
        } else {
          detail::ConvertBgraToP010(input.plane_data[0], input.stride[0], src_w, src_h, dst_y,
                                    lib.pitch, dst_uv, lib.pitch, params_.full_range);
        }
        detail::FillP010Padding(dst_y, lib.pitch, dst_uv, lib.pitch, src_w, src_h, w, h,
                                params_.full_range);
      } else {
        detail::ConvertBgraToNv12(input.plane_data[0], input.stride[0], src_w, src_h, dst_y,
                                  lib.pitch, dst_uv, lib.pitch, params_.full_range);
        detail::FillNv12Padding(dst_y, lib.pitch, dst_uv, lib.pitch, src_w, src_h, w, h,
                                params_.full_range);
      }
    } else if (input.storage == RawVideoSurface::Storage::kCpuAbgr2101010 && ten_bit &&
               input.plane_data[0] != nullptr) {
      const bool bt2020 = (params_.color_space == VideoColorSpace::kHdr10PqBt2020);
      ConvertAbgr2101010ToP010(input.plane_data[0], src_w, src_h, input.stride[0], dst_y, lib.pitch,
                               dst_uv, lib.pitch, params_.full_range, bt2020);
      detail::FillP010Padding(dst_y, lib.pitch, dst_uv, lib.pitch, src_w, src_h, w, h,
                              params_.full_range);
    } else if (input.storage == RawVideoSurface::Storage::kCpuRgba16F && ten_bit &&
               input.plane_data[0] != nullptr) {
      ConvertRgba16FToP010Hdr10Pq(input.plane_data[0], src_w, src_h, input.stride[0], dst_y,
                                  lib.pitch, dst_uv, lib.pitch, params_.full_range);
      detail::FillP010Padding(dst_y, lib.pitch, dst_uv, lib.pitch, src_w, src_h, w, h,
                              params_.full_range);
    } else if (input.storage == RawVideoSurface::Storage::kCpuNv12 && !ten_bit &&
               input.plane_data[0] != nullptr) {
      const uint32_t y_stride = (input.stride[0] >= src_w) ? input.stride[0] : src_w;
      for (uint32_t row = 0U; row < src_h; ++row) {
        std::memcpy(dst_y + static_cast<size_t>(row) * lib.pitch,
                    input.plane_data[0] + static_cast<size_t>(row) * y_stride, src_w);
      }
      if (input.plane_data[1] != nullptr) {
        const uint32_t uv_copy = src_w & ~1U;
        const uint32_t uv_stride = (input.stride[1] >= src_w) ? input.stride[1] : src_w;
        for (uint32_t row = 0U; row < src_h / 2U; ++row) {
          std::memcpy(dst_uv + static_cast<size_t>(row) * lib.pitch,
                      input.plane_data[1] + static_cast<size_t>(row) * uv_stride, uv_copy);
        }
      } else {
        std::memset(dst_uv, 128, static_cast<size_t>(lib.pitch) * (h / 2U));
      }
      detail::FillNv12Padding(dst_y, lib.pitch, dst_uv, lib.pitch, src_w, src_h, w, h,
                              params_.full_range);
    } else if (input.storage == RawVideoSurface::Storage::kCpuP010 && ten_bit &&
               input.plane_data[0] != nullptr) {
      const uint32_t row_bytes = src_w * 2U;
      const uint32_t y_stride = (input.stride[0] >= row_bytes) ? input.stride[0] : row_bytes;
      for (uint32_t row = 0U; row < src_h; ++row) {
        std::memcpy(dst_y + static_cast<size_t>(row) * lib.pitch,
                    input.plane_data[0] + static_cast<size_t>(row) * y_stride, row_bytes);
      }
      if (input.plane_data[1] != nullptr) {
        const uint32_t uv_bytes = (src_w & ~1U) * 2U;
        const uint32_t uv_stride = (input.stride[1] >= row_bytes) ? input.stride[1] : row_bytes;
        for (uint32_t row = 0U; row < src_h / 2U; ++row) {
          std::memcpy(dst_uv + static_cast<size_t>(row) * lib.pitch,
                      input.plane_data[1] + static_cast<size_t>(row) * uv_stride, uv_bytes);
        }
      } else {
        constexpr uint16_t kNeutralUv = static_cast<uint16_t>((128U << 8U) & 0xFFC0U);
        for (uint32_t row = 0U; row < h / 2U; ++row) {
          auto* uv_row = reinterpret_cast<uint16_t*>(dst_uv + static_cast<size_t>(row) * lib.pitch);
          std::fill(uv_row, uv_row + w, kNeutralUv);
        }
      }
      detail::FillP010Padding(dst_y, lib.pitch, dst_uv, lib.pitch, src_w, src_h, w, h,
                              params_.full_range);
    } else {
      (void)unlock_in(encoder_, input_buf_);
      return false;
    }

    *out_pitch = lib.pitch;
    (void)unlock_in(encoder_, input_buf_);
    return true;
  }

  void ShutdownLocked() noexcept {
    if (encoder_ != nullptr) {
      auto unreg_res = reinterpret_cast<int (*)(void*, void*)>(fns_[32]);
      auto destroy_bs = reinterpret_cast<int (*)(void*, void*)>(fns_[16]);
      auto destroy_in = reinterpret_cast<int (*)(void*, void*)>(fns_[14]);
      auto destroy_enc = reinterpret_cast<int (*)(void*)>(fns_[28]);
      if (argb_reg_handle_ != nullptr && unreg_res != nullptr) {
        (void)unreg_res(encoder_, argb_reg_handle_);
      }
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
    argb_reg_handle_ = nullptr;
    bitstream_buf_ = nullptr;
    input_buf_ = nullptr;
    encoder_ = nullptr;

    if (cu_ctx_ != nullptr) {
      CudaCtxGuard ctx_guard(cu_ctx_push_, cu_ctx_pop_, cu_ctx_);
      if (ctx_guard.pushed) {
        if (cu_stream_ != nullptr && cu_stream_sync_ != nullptr) {
          (void)cu_stream_sync_(cu_stream_);
        }
        if (cu_mem_host_unregister_ != nullptr) {
          for (const auto& entry : pinned_ranges_) {
            if (entry.we_registered) {
              (void)cu_mem_host_unregister_(reinterpret_cast<void*>(entry.aligned_base));
            }
          }
        }
        if (cu_stream_ != nullptr && cu_stream_destroy_ != nullptr) {
          (void)cu_stream_destroy_(cu_stream_);
        }
        if (argb_dev_ptr_ != 0U && cu_mem_free_ != nullptr) {
          (void)cu_mem_free_(argb_dev_ptr_);
        }
      }
    }
    pinned_ranges_.clear();
    pin_lru_clock_ = 0U;
    cu_stream_ = nullptr;
    io_cuda_stream_bound_ = false;
    argb_dev_ptr_ = 0U;
    argb_dev_pitch_ = 0U;
    last_argb_src_w_ = 0U;
    last_argb_src_h_ = 0U;

    if (cu_ctx_ != nullptr && cu_ctx_destroy_ != nullptr) {
      (void)cu_ctx_destroy_(cu_ctx_);
    }
    cu_ctx_ = nullptr;
    cu_ctx_push_ = nullptr;
    cu_ctx_pop_ = nullptr;
    cu_ctx_destroy_ = nullptr;
    cu_mem_alloc_pitch_ = nullptr;
    cu_mem_free_ = nullptr;
    cu_memcpy_2d_ = nullptr;
    cu_memcpy_2d_async_ = nullptr;
    cu_memset_d2d8_ = nullptr;
    cu_memset_d2d8_async_ = nullptr;
    cu_mem_host_register_ = nullptr;
    cu_mem_host_unregister_ = nullptr;
    cu_stream_create_ = nullptr;
    cu_stream_destroy_ = nullptr;
    cu_stream_sync_ = nullptr;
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

  struct PinnedHostRange {
    uintptr_t aligned_base = 0U;
    size_t aligned_size = 0U;
    uint64_t last_use = 0U;
    bool we_registered = false;
  };

  mutable std::mutex mutex_;
  VideoEncoderParams params_{};
  std::string device_name_ = "NVIDIA NVENC";
  void* cu_lib_ = nullptr;
  void* nv_lib_ = nullptr;
  int (*cu_ctx_push_)(void*) = nullptr;
  int (*cu_ctx_pop_)(void**) = nullptr;
  int (*cu_ctx_destroy_)(void*) = nullptr;
  int (*cu_mem_alloc_pitch_)(uint64_t*, size_t*, size_t, size_t, unsigned) = nullptr;
  int (*cu_mem_free_)(uint64_t) = nullptr;
  int (*cu_memcpy_2d_)(const CudaMemcpy2D*) = nullptr;
  int (*cu_memcpy_2d_async_)(const CudaMemcpy2D*, void*) = nullptr;
  int (*cu_memset_d2d8_)(uint64_t, size_t, uint8_t, size_t, size_t) = nullptr;
  int (*cu_memset_d2d8_async_)(uint64_t, size_t, uint8_t, size_t, size_t, void*) = nullptr;
  int (*cu_mem_host_register_)(void*, size_t, unsigned) = nullptr;
  int (*cu_mem_host_unregister_)(void*) = nullptr;
  int (*cu_stream_create_)(void**, unsigned) = nullptr;
  int (*cu_stream_destroy_)(void*) = nullptr;
  int (*cu_stream_sync_)(void*) = nullptr;
  void* cu_ctx_ = nullptr;
  void* cu_stream_ = nullptr;
  bool io_cuda_stream_bound_ = false;
  size_t page_size_ = 4096U;
  uint64_t pin_lru_clock_ = 0U;
  std::vector<PinnedHostRange> pinned_ranges_;
  void* encoder_ = nullptr;
  void* input_buf_ = nullptr;
  void* bitstream_buf_ = nullptr;
  uint64_t argb_dev_ptr_ = 0U;
  size_t argb_dev_pitch_ = 0U;
  void* argb_reg_handle_ = nullptr;
  uint32_t last_argb_src_w_ = 0U;
  uint32_t last_argb_src_h_ = 0U;
  std::array<void*, 128> fns_{};
  NvencPresetConfig preset_cfg_{};
  NvencInitParams init_params_{};
  uint32_t buf_fmt_ = kBufFmtNv12;
  uint32_t frame_counter_ = 0U;
  uint64_t served_keyframe_req_seq_ = 0U;
  std::atomic<uint64_t> keyframe_req_seq_{0U};
  bool initialized_ = false;
};

}  // namespace

std::unique_ptr<IVideoEncoder> CreateNvencEncoder() { return std::make_unique<NvencEncoder>(); }

}  // namespace openpico::media::video
