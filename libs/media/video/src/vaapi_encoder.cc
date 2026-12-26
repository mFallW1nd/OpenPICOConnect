#include "openpico/media/video/video_encoder.h"

#include <memory>
#include <string>

#include "openpico/common/error_codes.h"

#if defined(OPENPICO_HAS_VAAPI)
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

#include <va/va.h>
#include <va/va_drm.h>
#include <va/va_drmcommon.h>
#include <va/va_enc_h264.h>
#include <va/va_enc_hevc.h>

#include "bitstream_builders.h"
#include "openpico/base/time_util.h"
#include "openpico/media/video/bitstream_parser.h"
#include "openpico/media/video/encoder_probe.h"
#include "openpico/media/video/hdr_color_convert.h"
#endif

#if defined(OPENPICO_HAS_VAAPI)
extern "C" {
static void SilenceVaEncoderMessageCallback(void* /*user_context*/, const char* /*message*/) {}
}
#endif

namespace openpico::media::video {

namespace {

#if defined(OPENPICO_HAS_VAAPI)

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

constexpr uint32_t kMaxVaapiEncodeDim = 16384U;

uint32_t ClampKbpsToBps(uint32_t kbps) noexcept {
  const uint64_t bps = static_cast<uint64_t>(kbps) * 1000ULL;
  return static_cast<uint32_t>(std::min<uint64_t>(bps, UINT32_MAX));
}

// Strips leading parameter-set NALUs (H.264 SPS/PPS 7/8, HEVC VPS/SPS/PPS 32/33/34) from Annex-B
// when replacing driver-emitted VUI-less headers with clean-room BT.709 Full-Range headers.
std::vector<std::byte> StripParameterSetNals(common::VideoCodecType codec,
                                             std::span<const std::byte> annexb) {
  const auto* raw = reinterpret_cast<const uint8_t*>(annexb.data());
  const size_t n = annexb.size();
  std::vector<std::byte> out;
  out.reserve(n);

  auto find_sc = [&](size_t pos, size_t* sc_len) -> size_t {
    size_t p = pos;
    while (p + 2U < n) {
      const void* found = std::memchr(raw + p, 0x00, n - p - 2U);
      if (found == nullptr) return n;
      p = static_cast<size_t>(static_cast<const uint8_t*>(found) - raw);
      if (raw[p + 1U] == 0x00U) {
        if (raw[p + 2U] == 0x01U) {
          *sc_len = 3U;
          return p;
        }
        if (p + 3U < n && raw[p + 2U] == 0x00U && raw[p + 3U] == 0x01U) {
          *sc_len = 4U;
          return p;
        }
      }
      ++p;
    }
    return n;
  };

  size_t sc_len = 0U;
  size_t pos = find_sc(0U, &sc_len);
  while (pos < n) {
    const size_t nal_start = pos + sc_len;
    if (nal_start >= n) break;
    size_t next_sc_len = 0U;
    const size_t next_pos = find_sc(nal_start, &next_sc_len);
    bool is_param_set = false;
    if (codec == common::VideoCodecType::kH264) {
      const uint8_t nt = raw[nal_start] & 0x1FU;
      is_param_set = (nt == 7U || nt == 8U);
    } else if (codec == common::VideoCodecType::kH265 && nal_start + 1U < next_pos) {
      const uint8_t nt = static_cast<uint8_t>((raw[nal_start] >> 1U) & 0x3FU);
      is_param_set = (nt == 32U || nt == 33U || nt == 34U);
    }
    if (!is_param_set) {
      out.insert(out.end(), annexb.begin() + static_cast<ptrdiff_t>(pos),
                 annexb.begin() + static_cast<ptrdiff_t>(next_pos));
    }
    pos = next_pos;
    sc_len = next_sc_len;
  }
  return out;
}

std::string ResolveVaapiRenderNode(const std::string& preferred_node, common::VideoCodecType codec,
                                   common::VideoBitDepth bit_depth) {
  if (!preferred_node.empty()) return preferred_node;
  return SelectVaapiRenderNode(ProbeSystemEncoders(), preferred_node, codec, bit_depth);
}

class VaapiEncoder final : public IVideoEncoder {
 public:
  VaapiEncoder() = default;
  ~VaapiEncoder() override { Shutdown(); }

  EncoderBackendType BackendType() const noexcept override { return EncoderBackendType::kVaapi; }
  std::string DeviceName() const override {
    std::lock_guard<std::mutex> lock(mutex_);
    return device_name_;
  }

  common::Result Initialize(const VideoEncoderParams& params) override {
    if (kSanitizerBuild) {
      return common::errors::engine::kNotSupported.ToResult();
    }
    if (params.width < 16U || params.height < 16U || params.width > kMaxVaapiEncodeDim ||
        params.height > kMaxVaapiEncodeDim || (params.width % 2U) != 0U ||
        (params.height % 2U) != 0U || params.fps == 0U) {
      return common::errors::service::kInvalidParam.ToResult();
    }
    if (params.codec != common::VideoCodecType::kH264 &&
        params.codec != common::VideoCodecType::kH265 &&
        params.codec != common::VideoCodecType::kAv1) {
      return common::errors::engine::kNotSupported.ToResult();
    }

    const bool ten_bit = (params.bit_depth == common::VideoBitDepth::k10Bit);
    if (params.codec == common::VideoCodecType::kH264 && ten_bit) {
      return common::errors::engine::kNotSupported.ToResult();
    }

    const std::string node =
        ResolveVaapiRenderNode(params.render_node, params.codec, params.bit_depth);
    if (node.empty()) {
      return common::errors::engine::kNotSupported.ToResult();
    }

    std::lock_guard<std::mutex> lock(mutex_);
    ShutdownLocked();

    drm_fd_ = open(node.c_str(), O_RDWR | O_CLOEXEC);
    if (drm_fd_ < 0) {
      return common::errors::engine::kNotSupported.ToResult();
    }

    dpy_ = vaGetDisplayDRM(drm_fd_);
    if (dpy_ == nullptr) {
      ShutdownLocked();
      return common::errors::engine::kNotSupported.ToResult();
    }

    vaSetInfoCallback(dpy_, SilenceVaEncoderMessageCallback, nullptr);
    vaSetErrorCallback(dpy_, SilenceVaEncoderMessageCallback, nullptr);

    int maj = 0;
    int min = 0;
    if (vaInitialize(dpy_, &maj, &min) != VA_STATUS_SUCCESS) {
      ShutdownLocked();
      return common::errors::engine::kNotSupported.ToResult();
    }

    const char* vendor = vaQueryVendorString(dpy_);
    device_name_ =
        (vendor != nullptr && vendor[0] != '\0') ? std::string(vendor) : ("VA-API " + node);

    VAProfile profile = VAProfileNone;
    uint32_t rt_format = VA_RT_FORMAT_YUV420;
    if (params.codec == common::VideoCodecType::kH264) {
      profile = VAProfileH264High;
    } else if (params.codec == common::VideoCodecType::kH265) {
      profile = ten_bit ? VAProfileHEVCMain10 : VAProfileHEVCMain;
      rt_format = ten_bit ? VA_RT_FORMAT_YUV420_10 : VA_RT_FORMAT_YUV420;
    } else {
      // VA-API AV1 Main (VAProfileAV1Profile0) requires driver-specific packed-OBU back-annotation;
      // probe cleanly and return kNotSupported rather than emitting an unverified AV1 bitstream.
      ShutdownLocked();
      return common::errors::engine::kNotSupported.ToResult();
    }

    VAEntrypoint ep = VAEntrypointEncSlice;
    const int max_eps = vaMaxNumEntrypoints(dpy_);
    if (max_eps > 0) {
      std::vector<VAEntrypoint> eps(static_cast<size_t>(max_eps));
      int n_eps = 0;
      if (vaQueryConfigEntrypoints(dpy_, profile, eps.data(), &n_eps) == VA_STATUS_SUCCESS) {
        const int safe_eps = std::clamp(n_eps, 0, max_eps);
        bool found_slice = false;
        bool found_lp = false;
        for (int i = 0; i < safe_eps; ++i) {
          if (eps[static_cast<size_t>(i)] == VAEntrypointEncSlice) found_slice = true;
          if (eps[static_cast<size_t>(i)] == VAEntrypointEncSliceLP) found_lp = true;
        }
        if (!found_slice && found_lp) {
          ep = VAEntrypointEncSliceLP;
        } else if (!found_slice && !found_lp) {
          ShutdownLocked();
          return common::errors::engine::kNotSupported.ToResult();
        }
      }
    }

    std::vector<VAConfigAttrib> attrs = {
        {VAConfigAttribRTFormat, rt_format},
        {VAConfigAttribRateControl, VA_RC_CBR},
    };
    packed_headers_caps_ = 0U;
    {
      VAConfigAttrib packed_attr{VAConfigAttribEncPackedHeaders, 0U};
      if (vaGetConfigAttributes(dpy_, profile, ep, &packed_attr, 1) == VA_STATUS_SUCCESS &&
          packed_attr.value != VA_ATTRIB_NOT_SUPPORTED) {
        const uint32_t wanted =
            packed_attr.value &
            (VA_ENC_PACKED_HEADER_SEQUENCE | VA_ENC_PACKED_HEADER_PICTURE);
        if (wanted != 0U) {
          packed_headers_caps_ = wanted;
          attrs.push_back({VAConfigAttribEncPackedHeaders, wanted});
        }
      }
    }
    if (vaCreateConfig(dpy_, profile, ep, attrs.data(), static_cast<int>(attrs.size()),
                       &config_id_) != VA_STATUS_SUCCESS) {
      ShutdownLocked();
      return common::errors::engine::kNotSupported.ToResult();
    }

    // 3 surfaces: [0] CPU upload input, [1..2] ping-pong reconstructed reference frames.
    // Request explicit VA_FOURCC_P010 for 10-bit HEVC Main10 surfaces when supported by driver.
    bool surfaces_ok = false;
    if (ten_bit) {
      VASurfaceAttrib p010_attrib{};
      p010_attrib.type = VASurfaceAttribPixelFormat;
      p010_attrib.flags = VA_SURFACE_ATTRIB_SETTABLE;
      p010_attrib.value.type = VAGenericValueTypeInteger;
      p010_attrib.value.value.i = static_cast<int32_t>(VA_FOURCC_P010);
      surfaces_ok =
          (vaCreateSurfaces(dpy_, rt_format, params.width, params.height, surfaces_.data(),
                            static_cast<unsigned int>(surfaces_.size()), &p010_attrib, 1U) ==
           VA_STATUS_SUCCESS);
    }
    if (!surfaces_ok) {
      surfaces_ok =
          (vaCreateSurfaces(dpy_, rt_format, params.width, params.height, surfaces_.data(),
                            static_cast<unsigned int>(surfaces_.size()), nullptr, 0U) ==
           VA_STATUS_SUCCESS);
    }
    if (!surfaces_ok) {
      ShutdownLocked();
      return common::errors::engine::kMemoryError.ToResult();
    }

    if (vaCreateContext(dpy_, config_id_, static_cast<int>(params.width),
                        static_cast<int>(params.height), VA_PROGRESSIVE, surfaces_.data(),
                        static_cast<int>(surfaces_.size()), &context_id_) != VA_STATUS_SUCCESS) {
      ShutdownLocked();
      return common::errors::engine::kInvalidEncoder.ToResult();
    }

    const uint64_t coded_size_u64 = std::clamp<uint64_t>(
        static_cast<uint64_t>(params.width) * static_cast<uint64_t>(params.height) * 2ULL,
        262144ULL, 64ULL * 1024ULL * 1024ULL);
    const unsigned int coded_size = static_cast<unsigned int>(coded_size_u64);
    if (vaCreateBuffer(dpy_, context_id_, VAEncCodedBufferType, coded_size, 1U, nullptr,
                       &coded_buf_) != VA_STATUS_SUCCESS) {
      ShutdownLocked();
      return common::errors::engine::kMemoryError.ToResult();
    }

    params_ = params;
    rt_format_ = rt_format;
    target_kbps_ = std::max(100U, params.target_kbps);
    max_kbps_ = params.EffectiveMaxKbps();
    bitrate_dirty_ = true;
    frame_counter_ = 0U;
    gop_frame_num_ = 0U;
    recon_idx_ = 0U;
    has_ref_ = false;
    served_keyframe_req_seq_ = 0U;
    keyframe_req_seq_.store(1U, std::memory_order_release);
    initialized_ = true;
    return common::Result::Ok();
  }

  std::expected<EncodedVideoFrame, common::Result> Encode(const RawVideoSurface& input,
                                                          bool force_idr) override {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!initialized_ || dpy_ == nullptr) {
      return std::unexpected(common::errors::engine::kInvalidEncoder.ToResult());
    }

    const int64_t start_us = base::TimestampUs();
    const int64_t start_ms = start_us / 1000LL;
    VASurfaceID input_surf = surfaces_[0];
    VASurfaceID imported_dmabuf_surf = VA_INVALID_SURFACE;

    if (input.storage == RawVideoSurface::Storage::kDmaBufFd) {
      if (input.dma_buf_fd < 0) {
        return std::unexpected(common::errors::service::kInvalidParam.ToResult());
      }
      if ((input.width != 0U && input.width != params_.width) ||
          (input.height != 0U && input.height != params_.height)) {
        return std::unexpected(common::errors::service::kInvalidParam.ToResult());
      }
      imported_dmabuf_surf = ImportDmaBufSurface(input);
      if (imported_dmabuf_surf == VA_INVALID_SURFACE) {
        return std::unexpected(common::errors::engine::kMemoryError.ToResult());
      }
      input_surf = imported_dmabuf_surf;
    } else {
      const common::Result upload_res = UploadCpuSurface(input, input_surf);
      if (!upload_res.ok()) {
        return std::unexpected(upload_res);
      }
    }

    const uint64_t req_seq = keyframe_req_seq_.load(std::memory_order_acquire);
    const bool req_kf = (req_seq != served_keyframe_req_seq_);
    const bool gop_due =
        (params_.gop_frames > 0U) && ((frame_counter_ % params_.gop_frames) == 0U);
    const bool emit_idr = force_idr || (frame_counter_ == 0U) || !has_ref_ || gop_due || req_kf;

    const VASurfaceID curr_recon = surfaces_[1U + recon_idx_];
    const VASurfaceID prev_recon = surfaces_[1U + (recon_idx_ ^ 1U)];

    std::vector<VABufferID> bufs;
    const bool send_rc = bitrate_dirty_ || emit_idr;
    if (params_.codec == common::VideoCodecType::kH264) {
      if (!BuildH264Buffers(emit_idr, send_rc, curr_recon, prev_recon, bufs)) {
        DestroyBuffers(bufs);
        if (imported_dmabuf_surf != VA_INVALID_SURFACE) {
          vaDestroySurfaces(dpy_, &imported_dmabuf_surf, 1);
        }
        return std::unexpected(common::errors::engine::kInvalidEncoder.ToResult());
      }
    } else {
      if (!BuildHevcBuffers(emit_idr, send_rc, curr_recon, prev_recon, bufs)) {
        DestroyBuffers(bufs);
        if (imported_dmabuf_surf != VA_INVALID_SURFACE) {
          vaDestroySurfaces(dpy_, &imported_dmabuf_surf, 1);
        }
        return std::unexpected(common::errors::engine::kInvalidEncoder.ToResult());
      }
    }
    if (send_rc) {
      bitrate_dirty_ = false;
    }

    VAStatus st = vaBeginPicture(dpy_, context_id_, input_surf);
    if (st == VA_STATUS_SUCCESS) {
      st = vaRenderPicture(dpy_, context_id_, bufs.data(), static_cast<int>(bufs.size()));
      // Always terminate picture state once vaBeginPicture succeeded so context_id_ never wedges.
      const VAStatus end_st = vaEndPicture(dpy_, context_id_);
      if (st == VA_STATUS_SUCCESS) {
        st = end_st;
      }
    }
    if (st == VA_STATUS_SUCCESS) {
      st = vaSyncSurface(dpy_, input_surf);
    }
    DestroyBuffers(bufs);
    if (imported_dmabuf_surf != VA_INVALID_SURFACE) {
      vaDestroySurfaces(dpy_, &imported_dmabuf_surf, 1);
    }
    if (st != VA_STATUS_SUCCESS) {
      return std::unexpected(common::errors::engine::kInvalidEncoder.ToResult());
    }

    VACodedBufferSegment* seg = nullptr;
    if (vaMapBuffer(dpy_, coded_buf_, reinterpret_cast<void**>(&seg)) != VA_STATUS_SUCCESS ||
        seg == nullptr) {
      return std::unexpected(common::errors::engine::kInvalidEncoder.ToResult());
    }

    std::vector<std::byte> hw_bytes;
    for (VACodedBufferSegment* cur = seg; cur != nullptr;
         cur = static_cast<VACodedBufferSegment*>(cur->next)) {
      if (cur->buf != nullptr && cur->size > 0U) {
        const auto* src = static_cast<const std::byte*>(cur->buf);
        hw_bytes.insert(hw_bytes.end(), src, src + cur->size);
      }
    }
    vaUnmapBuffer(dpy_, coded_buf_);

    if (hw_bytes.empty()) {
      return std::unexpected(common::errors::engine::kInvalidEncoder.ToResult());
    }

    // Ensure valid Annex-B slice NAL header byte on Mesa drivers that emit a 0x00 placeholder
    // when packed slice headers are omitted, and prepend inline parameter sets on keyframes.
    if (params_.codec == common::VideoCodecType::kH264 && hw_bytes.size() >= 5U &&
        std::memcmp(hw_bytes.data(), kAnnexBStartCode4.data(), 4U) == 0 &&
        static_cast<uint8_t>(hw_bytes[4]) == 0x00U) {
      hw_bytes[4] = emit_idr ? std::byte{0x65} : std::byte{0x41};
    }

    std::vector<std::byte> bitstream;
    const bool has_rap = IsClosedRandomAccessPoint(params_.codec, hw_bytes);
    const ColorVuiParams target_vui =
        ComputeColorVuiParams(params_.color_space, params_.full_range);
    const int32_t target_range = target_vui.video_full_range_flag ? 1 : 0;
    bool vui_mismatch = false;
    if (has_rap) {
      if (params_.codec == common::VideoCodecType::kH265) {
        H265SpsInfo sps{};
        vui_mismatch = !ParseH265SpsInfo(hw_bytes, &sps) ||
                       sps.video_full_range_flag != target_range ||
                       sps.colour_primaries != static_cast<int32_t>(target_vui.color_primaries) ||
                       sps.transfer_characteristics !=
                           static_cast<int32_t>(target_vui.transfer_characteristics) ||
                       sps.matrix_coeffs != static_cast<int32_t>(target_vui.matrix_coefficients);
      } else {
        vui_mismatch = (ParseVideoFullRange(params_.codec, hw_bytes) != target_range) ||
                       (params_.color_space != VideoColorSpace::kSdrBt709);
      }
    }
    if (emit_idr && (!has_rap || vui_mismatch)) {
      const bool ten_bit = (params_.bit_depth == common::VideoBitDepth::k10Bit);
      // On HEVC drivers that already emitted VPS/SPS/PPS matching their slice headers, patch ONLY
      // the SPS VUI in place so driver-specific PPS/SPS flags remain bit-exact with slice headers!
      if (params_.codec == common::VideoCodecType::kH265 && has_rap && vui_mismatch) {
        bitstream = RewriteHevcSpsVui(hw_bytes, target_vui.color_primaries,
                                      target_vui.transfer_characteristics,
                                      target_vui.matrix_coefficients,
                                      target_vui.video_full_range_flag);
      }
      if (bitstream.empty()) {
        std::vector<std::byte> param_sets =
            (params_.codec == common::VideoCodecType::kH264)
                ? detail::BuildH264SpsPps(params_.width, params_.height, params_.fps,
                                          params_.full_range, params_.color_space)
                : detail::BuildHevcVpsSpsPps(params_.width, params_.height, ten_bit,
                                             params_.full_range, params_.color_space);
        std::vector<std::byte> slice_bytes =
            vui_mismatch ? StripParameterSetNals(params_.codec, hw_bytes) : std::move(hw_bytes);
        bitstream.reserve(param_sets.size() + slice_bytes.size());
        bitstream.insert(bitstream.end(), param_sets.begin(), param_sets.end());
        bitstream.insert(bitstream.end(), slice_bytes.begin(), slice_bytes.end());
      }
    } else {
      bitstream = std::move(hw_bytes);
    }

    const int64_t finish_us = base::TimestampUs();
    const int64_t finish_ms = finish_us / 1000LL;
    if (emit_idr) {
      served_keyframe_req_seq_ = req_seq;
    }
    ++frame_counter_;
    gop_frame_num_ = emit_idr ? 1U : (gop_frame_num_ + 1U);
    recon_idx_ ^= 1U;
    has_ref_ = true;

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
    if (!initialized_) {
      return common::errors::engine::kInvalidEncoder.ToResult();
    }
    target_kbps_ = target_kbps;
    if (max_kbps > 0U) {
      max_kbps_ = max_kbps;
    } else {
      const uint64_t scaled = (static_cast<uint64_t>(target_kbps) * 120ULL) / 100ULL;
      max_kbps_ = static_cast<uint32_t>(std::min<uint64_t>(scaled, UINT32_MAX));
    }
    bitrate_dirty_ = true;
    return common::Result::Ok();
  }

  void Shutdown() override {
    std::lock_guard<std::mutex> lock(mutex_);
    ShutdownLocked();
  }

 private:
  VASurfaceID ImportDmaBufSurface(const RawVideoSurface& input) {
    const bool ten_bit = (params_.bit_depth == common::VideoBitDepth::k10Bit);
    const uint32_t default_fourcc = ten_bit ? VA_FOURCC_P010 : VA_FOURCC_NV12;
    const uint32_t fourcc = (input.drm_fourcc != 0U) ? input.drm_fourcc : default_fourcc;
    const bool is_packed_rgb = (fourcc == VA_FOURCC_BGRA) || (fourcc == VA_FOURCC_BGRX) ||
                               (fourcc == VA_FOURCC_RGBA) || (fourcc == VA_FOURCC_RGBX) ||
                               (fourcc == VA_FOURCC_ARGB) || (fourcc == VA_FOURCC_XRGB);
    const bool is_p010 = (fourcc == VA_FOURCC_P010);

    VADRMPRIMESurfaceDescriptor desc{};
    desc.fourcc = fourcc;
    desc.width = params_.width;
    desc.height = params_.height;
    desc.num_objects = 1U;
    desc.objects[0].fd = input.dma_buf_fd;
    desc.objects[0].drm_format_modifier = input.drm_modifier;
    desc.num_layers = 1U;
    desc.layers[0].drm_format = fourcc;

    if (is_packed_rgb) {
      const uint64_t min_pitch = static_cast<uint64_t>(params_.width) * 4ULL;
      const uint64_t pitch0 =
          (static_cast<uint64_t>(input.stride[0]) >= min_pitch) ? input.stride[0] : min_pitch;
      const uint64_t total_size = pitch0 * static_cast<uint64_t>(params_.height);
      if (pitch0 > std::numeric_limits<uint32_t>::max() ||
          total_size > std::numeric_limits<uint32_t>::max()) {
        return VA_INVALID_SURFACE;
      }
      desc.layers[0].num_planes = 1U;
      desc.layers[0].object_index[0] = 0U;
      desc.layers[0].offset[0] = 0U;
      desc.layers[0].pitch[0] = static_cast<uint32_t>(pitch0);
      desc.objects[0].size = static_cast<uint32_t>(total_size);
    } else {
      const uint64_t min_pitch = static_cast<uint64_t>(params_.width) * (is_p010 ? 2ULL : 1ULL);
      const uint64_t pitch0 =
          (static_cast<uint64_t>(input.stride[0]) >= min_pitch) ? input.stride[0] : min_pitch;
      const uint64_t pitch1 =
          (static_cast<uint64_t>(input.stride[1]) >= min_pitch) ? input.stride[1] : pitch0;
      const uint64_t offset1 = pitch0 * static_cast<uint64_t>(params_.height);
      const uint64_t chroma_rows = (static_cast<uint64_t>(params_.height) + 1ULL) / 2ULL;
      const uint64_t total_size = offset1 + pitch1 * chroma_rows;
      if (pitch0 > std::numeric_limits<uint32_t>::max() ||
          pitch1 > std::numeric_limits<uint32_t>::max() ||
          offset1 > std::numeric_limits<uint32_t>::max() ||
          total_size > std::numeric_limits<uint32_t>::max()) {
        return VA_INVALID_SURFACE;
      }
      desc.layers[0].num_planes = 2U;
      desc.layers[0].object_index[0] = 0U;
      desc.layers[0].object_index[1] = 0U;
      desc.layers[0].offset[0] = 0U;
      desc.layers[0].pitch[0] = static_cast<uint32_t>(pitch0);
      desc.layers[0].offset[1] = static_cast<uint32_t>(offset1);
      desc.layers[0].pitch[1] = static_cast<uint32_t>(pitch1);
      desc.objects[0].size = static_cast<uint32_t>(total_size);
    }

    VASurfaceAttrib attribs[2]{};
    attribs[0].type = VASurfaceAttribMemoryType;
    attribs[0].flags = VA_SURFACE_ATTRIB_SETTABLE;
    attribs[0].value.type = VAGenericValueTypeInteger;
    attribs[0].value.value.i = VA_SURFACE_ATTRIB_MEM_TYPE_DRM_PRIME_2;
    attribs[1].type = VASurfaceAttribExternalBufferDescriptor;
    attribs[1].flags = VA_SURFACE_ATTRIB_SETTABLE;
    attribs[1].value.type = VAGenericValueTypePointer;
    attribs[1].value.value.p = &desc;

    VASurfaceID surf = VA_INVALID_SURFACE;
    const uint32_t import_rt = is_packed_rgb ? VA_RT_FORMAT_RGB32 : rt_format_;
    if (vaCreateSurfaces(dpy_, import_rt, params_.width, params_.height, &surf, 1U, attribs, 2U) !=
        VA_STATUS_SUCCESS) {
      return VA_INVALID_SURFACE;
    }
    return surf;
  }

  common::Result UploadCpuSurface(const RawVideoSurface& input, VASurfaceID surf) {
    const bool ten_bit = (params_.bit_depth == common::VideoBitDepth::k10Bit);
    if (input.plane_data[0] == nullptr) {
      return common::errors::service::kInvalidParam.ToResult();
    }
    const bool is_hdr_rgb_10bit =
        (input.storage == RawVideoSurface::Storage::kCpuAbgr2101010) ||
        (input.storage == RawVideoSurface::Storage::kCpuRgba16F);
    if ((input.storage == RawVideoSurface::Storage::kCpuNv12 && ten_bit) ||
        ((input.storage == RawVideoSurface::Storage::kCpuP010 || is_hdr_rgb_10bit) && !ten_bit) ||
        (input.storage != RawVideoSurface::Storage::kCpuBgra &&
         input.storage != RawVideoSurface::Storage::kCpuNv12 &&
         input.storage != RawVideoSurface::Storage::kCpuP010 && !is_hdr_rgb_10bit)) {
      return common::errors::service::kInvalidParam.ToResult();
    }
    const uint32_t src_w = input.width;
    const uint32_t src_h = input.height;
    if (src_w == 0U || src_h == 0U || src_w > params_.width || src_h > params_.height) {
      return common::errors::service::kInvalidParam.ToResult();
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
      return common::errors::service::kInvalidParam.ToResult();
    }
    if (input.plane_data[1] != nullptr && input.stride[1] != 0U &&
        input.stride[1] < min_stride0) {
      return common::errors::service::kInvalidParam.ToResult();
    }

    VAImage img{};
    bool needs_put_image = false;
    const uint32_t expected_fourcc = ten_bit ? VA_FOURCC_P010 : VA_FOURCC_NV12;
    if (vaDeriveImage(dpy_, surf, &img) != VA_STATUS_SUCCESS ||
        img.format.fourcc != expected_fourcc) {
      if (img.image_id != VA_INVALID_ID && img.image_id != 0U) {
        vaDestroyImage(dpy_, img.image_id);
        img = VAImage{};
      }
      VAImageFormat fmt{};
      fmt.fourcc = expected_fourcc;
      fmt.byte_order = VA_LSB_FIRST;
      fmt.bits_per_pixel = ten_bit ? 24U : 12U;
      const int max_fmts = vaMaxNumImageFormats(dpy_);
      if (max_fmts > 0) {
        std::vector<VAImageFormat> fmts(static_cast<size_t>(max_fmts));
        int n_fmts = 0;
        if (vaQueryImageFormats(dpy_, fmts.data(), &n_fmts) == VA_STATUS_SUCCESS) {
          for (int i = 0; i < std::min(n_fmts, max_fmts); ++i) {
            if (fmts[static_cast<size_t>(i)].fourcc == expected_fourcc) {
              fmt = fmts[static_cast<size_t>(i)];
              break;
            }
          }
        }
      }
      if (vaCreateImage(dpy_, &fmt, static_cast<int>(params_.width),
                        static_cast<int>(params_.height), &img) != VA_STATUS_SUCCESS) {
        return common::errors::engine::kMemoryError.ToResult();
      }
      needs_put_image = true;
    }
    void* mapped = nullptr;
    if (vaMapBuffer(dpy_, img.buf, &mapped) != VA_STATUS_SUCCESS || mapped == nullptr) {
      vaDestroyImage(dpy_, img.image_id);
      return common::errors::engine::kMemoryError.ToResult();
    }

    const uint64_t min_dst_pitch = static_cast<uint64_t>(params_.width) * (ten_bit ? 2ULL : 1ULL);
    const uint64_t y_plane_end = static_cast<uint64_t>(img.offsets[0]) +
                                 static_cast<uint64_t>(img.pitches[0]) * params_.height;
    const uint64_t uv_rows = (static_cast<uint64_t>(params_.height) + 1ULL) / 2ULL;
    const uint64_t uv_plane_end =
        static_cast<uint64_t>(img.offsets[1]) + static_cast<uint64_t>(img.pitches[1]) * uv_rows;
    if (img.num_planes < 2U || static_cast<uint64_t>(img.pitches[0]) < min_dst_pitch ||
        static_cast<uint64_t>(img.pitches[1]) < min_dst_pitch ||
        y_plane_end > static_cast<uint64_t>(img.data_size) ||
        uv_plane_end > static_cast<uint64_t>(img.data_size)) {
      vaUnmapBuffer(dpy_, img.buf);
      vaDestroyImage(dpy_, img.image_id);
      return common::errors::engine::kMemoryError.ToResult();
    }

    auto* base = static_cast<uint8_t*>(mapped);
    uint8_t* dst_y = base + img.offsets[0];
    uint8_t* dst_uv = base + img.offsets[1];
    const uint32_t y_pitch = img.pitches[0];
    const uint32_t uv_pitch = img.pitches[1];

    if (input.storage == RawVideoSurface::Storage::kCpuBgra) {
      if (ten_bit) {
        if (params_.color_space == VideoColorSpace::kHdr10PqBt2020) {
          ConvertBgraToP010Bt2020(input.plane_data[0], src_w, src_h, input.stride[0], dst_y,
                                  y_pitch, dst_uv, uv_pitch, params_.full_range);
        } else {
          detail::ConvertBgraToP010(input.plane_data[0], input.stride[0], src_w, src_h, dst_y,
                                    y_pitch, dst_uv, uv_pitch, params_.full_range);
        }
        detail::FillP010Padding(dst_y, y_pitch, dst_uv, uv_pitch, src_w, src_h, params_.width,
                                params_.height, params_.full_range);
      } else {
        detail::ConvertBgraToNv12(input.plane_data[0], input.stride[0], src_w, src_h, dst_y,
                                  y_pitch, dst_uv, uv_pitch, params_.full_range);
        detail::FillNv12Padding(dst_y, y_pitch, dst_uv, uv_pitch, src_w, src_h, params_.width,
                                params_.height, params_.full_range);
      }
    } else if (input.storage == RawVideoSurface::Storage::kCpuAbgr2101010 && ten_bit) {
      const bool bt2020 = (params_.color_space == VideoColorSpace::kHdr10PqBt2020);
      ConvertAbgr2101010ToP010(input.plane_data[0], src_w, src_h, input.stride[0], dst_y, y_pitch,
                               dst_uv, uv_pitch, params_.full_range, bt2020);
      detail::FillP010Padding(dst_y, y_pitch, dst_uv, uv_pitch, src_w, src_h, params_.width,
                              params_.height, params_.full_range);
    } else if (input.storage == RawVideoSurface::Storage::kCpuRgba16F && ten_bit) {
      ConvertRgba16FToP010Hdr10Pq(input.plane_data[0], src_w, src_h, input.stride[0], dst_y,
                                  y_pitch, dst_uv, uv_pitch, params_.full_range);
      detail::FillP010Padding(dst_y, y_pitch, dst_uv, uv_pitch, src_w, src_h, params_.width,
                              params_.height, params_.full_range);
    } else if (input.storage == RawVideoSurface::Storage::kCpuNv12 && !ten_bit &&
               input.plane_data[0] != nullptr) {
      const uint32_t sy = (input.stride[0] >= src_w) ? input.stride[0] : src_w;
      for (uint32_t r = 0U; r < src_h; ++r) {
        std::memcpy(dst_y + static_cast<size_t>(r) * y_pitch,
                    input.plane_data[0] + static_cast<size_t>(r) * sy, src_w);
      }
      if (input.plane_data[1] != nullptr) {
        const uint32_t uv_copy = src_w & ~1U;
        const uint32_t suv = (input.stride[1] >= src_w) ? input.stride[1] : src_w;
        for (uint32_t r = 0U; r < src_h / 2U; ++r) {
          std::memcpy(dst_uv + static_cast<size_t>(r) * uv_pitch,
                      input.plane_data[1] + static_cast<size_t>(r) * suv, uv_copy);
        }
      } else {
        std::memset(dst_uv, 128, static_cast<size_t>(uv_pitch) * (params_.height / 2U));
      }
      detail::FillNv12Padding(dst_y, y_pitch, dst_uv, uv_pitch, src_w, src_h, params_.width,
                              params_.height, params_.full_range);
    } else if (input.storage == RawVideoSurface::Storage::kCpuP010 && ten_bit &&
               input.plane_data[0] != nullptr) {
      const uint32_t rb = src_w * 2U;
      const uint32_t sy = (input.stride[0] >= rb) ? input.stride[0] : rb;
      for (uint32_t r = 0U; r < src_h; ++r) {
        std::memcpy(dst_y + static_cast<size_t>(r) * y_pitch,
                    input.plane_data[0] + static_cast<size_t>(r) * sy, rb);
      }
      if (input.plane_data[1] != nullptr) {
        const uint32_t uv_bytes = (src_w & ~1U) * 2U;
        const uint32_t suv = (input.stride[1] >= rb) ? input.stride[1] : rb;
        for (uint32_t r = 0U; r < src_h / 2U; ++r) {
          std::memcpy(dst_uv + static_cast<size_t>(r) * uv_pitch,
                      input.plane_data[1] + static_cast<size_t>(r) * suv, uv_bytes);
        }
      } else {
        constexpr uint16_t kNeutralUv = static_cast<uint16_t>((128U << 8U) & 0xFFC0U);
        for (uint32_t r = 0U; r < params_.height / 2U; ++r) {
          auto* uv_row = reinterpret_cast<uint16_t*>(dst_uv + static_cast<size_t>(r) * uv_pitch);
          std::fill(uv_row, uv_row + params_.width, kNeutralUv);
        }
      }
      detail::FillP010Padding(dst_y, y_pitch, dst_uv, uv_pitch, src_w, src_h, params_.width,
                              params_.height, params_.full_range);
    } else {
      vaUnmapBuffer(dpy_, img.buf);
      vaDestroyImage(dpy_, img.image_id);
      return common::errors::service::kInvalidParam.ToResult();
    }

    vaUnmapBuffer(dpy_, img.buf);
    if (needs_put_image) {
      const VAStatus put_st = vaPutImage(dpy_, surf, img.image_id, 0, 0, params_.width,
                                         params_.height, 0, 0, params_.width, params_.height);
      vaDestroyImage(dpy_, img.image_id);
      if (put_st != VA_STATUS_SUCCESS) {
        return common::errors::engine::kMemoryError.ToResult();
      }
      return common::Result::Ok();
    }
    vaDestroyImage(dpy_, img.image_id);
    return common::Result::Ok();
  }

  void AddRateControlAndFpsBuffers(std::vector<VABufferID>& bufs) {
    const uint64_t denom_kbps = std::max<uint64_t>(1ULL, std::max(target_kbps_, max_kbps_));
    const uint64_t max_bps_u64 =
        std::min<uint64_t>(denom_kbps * 1000ULL, static_cast<uint64_t>(UINT32_MAX));
    const uint32_t max_bps = static_cast<uint32_t>(max_bps_u64);

    {
      std::vector<uint8_t> raw(sizeof(VAEncMiscParameterBuffer) +
                               sizeof(VAEncMiscParameterRateControl),
                               0U);
      auto* hdr = reinterpret_cast<VAEncMiscParameterBuffer*>(raw.data());
      hdr->type = VAEncMiscParameterTypeRateControl;
      VAEncMiscParameterRateControl rc{};
      rc.bits_per_second = max_bps;
      const uint64_t pct = (static_cast<uint64_t>(target_kbps_) * 100ULL) / denom_kbps;
      rc.target_percentage = static_cast<uint32_t>(std::clamp<uint64_t>(pct, 10ULL, 100ULL));
      rc.window_size = 1000U;
      rc.initial_qp = 0U;
      rc.rc_flags.bits.disable_bit_stuffing = 1U;
      rc.rc_flags.bits.disable_frame_skip = 1U;
      std::memcpy(hdr->data, &rc, sizeof(rc));
      VABufferID rc_id = VA_INVALID_ID;
      if (vaCreateBuffer(dpy_, context_id_, VAEncMiscParameterBufferType,
                         static_cast<unsigned int>(raw.size()), 1U, raw.data(),
                         &rc_id) == VA_STATUS_SUCCESS) {
        bufs.push_back(rc_id);
      }
    }

    {
      std::vector<uint8_t> raw(sizeof(VAEncMiscParameterBuffer) + sizeof(VAEncMiscParameterHRD),
                               0U);
      auto* hdr = reinterpret_cast<VAEncMiscParameterBuffer*>(raw.data());
      hdr->type = VAEncMiscParameterTypeHRD;
      VAEncMiscParameterHRD hrd{};
      hrd.buffer_size = max_bps;
      hrd.initial_buffer_fullness = (max_bps / 4U) * 3U;
      std::memcpy(hdr->data, &hrd, sizeof(hrd));
      VABufferID hrd_id = VA_INVALID_ID;
      if (vaCreateBuffer(dpy_, context_id_, VAEncMiscParameterBufferType,
                         static_cast<unsigned int>(raw.size()), 1U, raw.data(),
                         &hrd_id) == VA_STATUS_SUCCESS) {
        bufs.push_back(hrd_id);
      }
    }

    {
      std::vector<uint8_t> raw(sizeof(VAEncMiscParameterBuffer) +
                               sizeof(VAEncMiscParameterFrameRate),
                               0U);
      auto* hdr = reinterpret_cast<VAEncMiscParameterBuffer*>(raw.data());
      hdr->type = VAEncMiscParameterTypeFrameRate;
      VAEncMiscParameterFrameRate fps{};
      fps.framerate = params_.fps;
      std::memcpy(hdr->data, &fps, sizeof(fps));
      VABufferID fps_id = VA_INVALID_ID;
      if (vaCreateBuffer(dpy_, context_id_, VAEncMiscParameterBufferType,
                         static_cast<unsigned int>(raw.size()), 1U, raw.data(),
                         &fps_id) == VA_STATUS_SUCCESS) {
        bufs.push_back(fps_id);
      }
    }
  }

  void AddPackedHeaderBuffer(uint32_t header_type, std::span<const std::byte> data,
                             std::vector<VABufferID>& bufs) {
    if (data.empty()) return;
    VAEncPackedHeaderParameterBuffer param{};
    param.type = header_type;
    param.bit_length = static_cast<unsigned int>(data.size() * 8U);
    param.has_emulation_bytes = 1U;
    VABufferID param_id = VA_INVALID_ID;
    VABufferID data_id = VA_INVALID_ID;
    if (vaCreateBuffer(dpy_, context_id_, VAEncPackedHeaderParameterBufferType, sizeof(param), 1U,
                       &param, &param_id) != VA_STATUS_SUCCESS) {
      return;
    }
    if (vaCreateBuffer(dpy_, context_id_, VAEncPackedHeaderDataBufferType,
                       static_cast<unsigned int>(data.size()), 1U,
                       const_cast<std::byte*>(data.data()), &data_id) != VA_STATUS_SUCCESS) {
      vaDestroyBuffer(dpy_, param_id);
      return;
    }
    bufs.push_back(param_id);
    bufs.push_back(data_id);
  }

  bool BuildH264Buffers(bool emit_idr, bool send_rc, VASurfaceID curr_recon, VASurfaceID prev_recon,
                        std::vector<VABufferID>& bufs) {
    const uint32_t mb_w = (params_.width + 15U) / 16U;
    const uint32_t mb_h = (params_.height + 15U) / 16U;
    const uint32_t gop = (params_.gop_frames > 0U) ? params_.gop_frames : 300U;

    if (emit_idr) {
      VAEncSequenceParameterBufferH264 seq{};
      seq.level_idc = 41U;
      seq.intra_period = gop;
      seq.intra_idr_period = gop;
      seq.ip_period = 1U;  // Zero B-frames!
      seq.bits_per_second = ClampKbpsToBps(target_kbps_);
      seq.max_num_ref_frames = 1U;
      seq.picture_width_in_mbs = static_cast<uint16_t>(mb_w);
      seq.picture_height_in_mbs = static_cast<uint16_t>(mb_h);
      seq.seq_fields.bits.chroma_format_idc = 1U;
      seq.seq_fields.bits.frame_mbs_only_flag = 1U;
      seq.seq_fields.bits.direct_8x8_inference_flag = 1U;
      seq.seq_fields.bits.log2_max_frame_num_minus4 = 0U;
      seq.seq_fields.bits.pic_order_cnt_type = 0U;
      seq.seq_fields.bits.log2_max_pic_order_cnt_lsb_minus4 = 2U;
      seq.vui_parameters_present_flag = 1U;
      seq.vui_fields.bits.timing_info_present_flag = 1U;
      seq.vui_fields.bits.fixed_frame_rate_flag = 1U;
      seq.num_units_in_tick = 1U;
      seq.time_scale = params_.fps * 2U;

      VABufferID seq_id = VA_INVALID_ID;
      if (vaCreateBuffer(dpy_, context_id_, VAEncSequenceParameterBufferType, sizeof(seq), 1U, &seq,
                         &seq_id) != VA_STATUS_SUCCESS) {
        return false;
      }
      bufs.push_back(seq_id);
    }

    if (send_rc) {
      AddRateControlAndFpsBuffers(bufs);
    }

    const uint32_t cur_gop_num = emit_idr ? 0U : gop_frame_num_;
    const int32_t cur_poc = static_cast<int32_t>((cur_gop_num & 0x3FFFFFFFU) * 2U);
    VAEncPictureParameterBufferH264 pic{};
    pic.CurrPic.picture_id = curr_recon;
    pic.CurrPic.frame_idx = cur_gop_num & 15U;
    pic.CurrPic.TopFieldOrderCnt = cur_poc;
    pic.CurrPic.BottomFieldOrderCnt = cur_poc;
    for (int i = 0; i < 16; ++i) pic.ReferenceFrames[i].picture_id = VA_INVALID_SURFACE;
    if (!emit_idr) {
      const uint32_t ref_gop_num = (cur_gop_num > 0U) ? (cur_gop_num - 1U) : 0U;
      const int32_t ref_poc = static_cast<int32_t>((ref_gop_num & 0x3FFFFFFFU) * 2U);
      pic.ReferenceFrames[0].picture_id = prev_recon;
      pic.ReferenceFrames[0].flags = VA_PICTURE_H264_SHORT_TERM_REFERENCE;
      pic.ReferenceFrames[0].frame_idx = ref_gop_num & 15U;
      pic.ReferenceFrames[0].TopFieldOrderCnt = ref_poc;
      pic.ReferenceFrames[0].BottomFieldOrderCnt = ref_poc;
    }
    pic.coded_buf = coded_buf_;
    pic.frame_num = cur_gop_num & 15U;
    pic.pic_init_qp = 26U;
    pic.pic_fields.bits.idr_pic_flag = emit_idr ? 1U : 0U;
    pic.pic_fields.bits.reference_pic_flag = 1U;
    pic.pic_fields.bits.entropy_coding_mode_flag = 1U;
    pic.pic_fields.bits.transform_8x8_mode_flag = 1U;
    pic.pic_fields.bits.deblocking_filter_control_present_flag = 1U;

    VABufferID pic_id = VA_INVALID_ID;
    if (vaCreateBuffer(dpy_, context_id_, VAEncPictureParameterBufferType, sizeof(pic), 1U, &pic,
                       &pic_id) != VA_STATUS_SUCCESS) {
      return false;
    }
    bufs.push_back(pic_id);

    VAEncSliceParameterBufferH264 slc{};
    slc.macroblock_address = 0U;
    slc.num_macroblocks = mb_w * mb_h;
    slc.slice_type = emit_idr ? 2U : 0U;  // 2=I, 0=P
    slc.idr_pic_id = static_cast<uint16_t>(idr_counter_ & 0xFFFFU);
    if (emit_idr) ++idr_counter_;
    for (int i = 0; i < 32; ++i) {
      slc.RefPicList0[i].picture_id = VA_INVALID_SURFACE;
      slc.RefPicList1[i].picture_id = VA_INVALID_SURFACE;
    }
    if (!emit_idr) {
      slc.RefPicList0[0] = pic.ReferenceFrames[0];
    }

    VABufferID slc_id = VA_INVALID_ID;
    if (vaCreateBuffer(dpy_, context_id_, VAEncSliceParameterBufferType, sizeof(slc), 1U, &slc,
                       &slc_id) != VA_STATUS_SUCCESS) {
      return false;
    }
    bufs.push_back(slc_id);
    return true;
  }

  bool BuildHevcBuffers(bool emit_idr, bool send_rc, VASurfaceID curr_recon, VASurfaceID prev_recon,
                        std::vector<VABufferID>& bufs) {
    const bool ten_bit = (params_.bit_depth == common::VideoBitDepth::k10Bit);
    const uint32_t gop = (params_.gop_frames > 0U) ? params_.gop_frames : 300U;
    const uint32_t ctu_w = (params_.width + 63U) / 64U;
    const uint32_t ctu_h = (params_.height + 63U) / 64U;

    if (emit_idr) {
      VAEncSequenceParameterBufferHEVC seq{};
      seq.general_profile_idc = ten_bit ? 2U : 1U;
      seq.general_level_idc =
          (static_cast<uint64_t>(params_.width) * params_.height > 2228224ULL) ? 153U : 120U;
      seq.intra_period = gop;
      seq.intra_idr_period = gop;
      seq.ip_period = 1U;  // Zero B-frames!
      seq.bits_per_second = ClampKbpsToBps(target_kbps_);
      seq.pic_width_in_luma_samples = static_cast<uint16_t>(params_.width);
      seq.pic_height_in_luma_samples = static_cast<uint16_t>(params_.height);
      seq.seq_fields.bits.chroma_format_idc = 1U;
      seq.seq_fields.bits.bit_depth_luma_minus8 = ten_bit ? 2U : 0U;
      seq.seq_fields.bits.bit_depth_chroma_minus8 = ten_bit ? 2U : 0U;
      seq.seq_fields.bits.strong_intra_smoothing_enabled_flag = 0U;
      seq.seq_fields.bits.amp_enabled_flag = 1U;
      seq.seq_fields.bits.sample_adaptive_offset_enabled_flag = 1U;
      seq.seq_fields.bits.low_delay_seq = 0U;
      seq.log2_min_luma_coding_block_size_minus3 = 0U;
      seq.log2_diff_max_min_luma_coding_block_size = 3U;
      seq.log2_min_transform_block_size_minus2 = 0U;
      seq.log2_diff_max_min_transform_block_size = 3U;
      seq.max_transform_hierarchy_depth_inter = 0U;
      seq.max_transform_hierarchy_depth_intra = 0U;
      seq.vui_parameters_present_flag = 1U;
      seq.vui_fields.bits.vui_timing_info_present_flag = 1U;
      seq.vui_num_units_in_tick = 1U;
      seq.vui_time_scale = params_.fps;

      VABufferID seq_id = VA_INVALID_ID;
      if (vaCreateBuffer(dpy_, context_id_, VAEncSequenceParameterBufferType, sizeof(seq), 1U, &seq,
                         &seq_id) != VA_STATUS_SUCCESS) {
        return false;
      }
      bufs.push_back(seq_id);
    }

    if (send_rc) {
      AddRateControlAndFpsBuffers(bufs);
    }

    const uint32_t cur_gop_num = emit_idr ? 0U : gop_frame_num_;
    VAEncPictureParameterBufferHEVC pic{};
    pic.decoded_curr_pic.picture_id = curr_recon;
    pic.decoded_curr_pic.pic_order_cnt = static_cast<int32_t>(cur_gop_num & 0x7FFFFFFFU);
    for (int i = 0; i < 15; ++i) {
      pic.reference_frames[i].picture_id = VA_INVALID_SURFACE;
      pic.reference_frames[i].flags = VA_PICTURE_HEVC_INVALID;
    }
    if (!emit_idr) {
      const uint32_t ref_gop_num = (cur_gop_num > 0U) ? (cur_gop_num - 1U) : 0U;
      pic.reference_frames[0].picture_id = prev_recon;
      pic.reference_frames[0].pic_order_cnt = static_cast<int32_t>(ref_gop_num & 0x7FFFFFFFU);
      pic.reference_frames[0].flags = VA_PICTURE_HEVC_RPS_ST_CURR_BEFORE;
    }
    pic.coded_buf = coded_buf_;
    pic.collocated_ref_pic_index = 0xFFU;
    // IDR_W_RADL (19) on keyframes (NEVER CRA 21!), TRAIL_R (1) on P-frames.
    pic.nal_unit_type = emit_idr ? 19U : 1U;
    pic.pic_init_qp = 26U;
    pic.diff_cu_qp_delta_depth = 0U;
    pic.pic_fields.bits.idr_pic_flag = emit_idr ? 1U : 0U;
    pic.pic_fields.bits.coding_type = emit_idr ? 1U : 2U;  // 1=I, 2=P
    pic.pic_fields.bits.reference_pic_flag = 1U;
    pic.pic_fields.bits.transform_skip_enabled_flag = 1U;
    pic.pic_fields.bits.cu_qp_delta_enabled_flag = 1U;
    pic.pic_fields.bits.pps_loop_filter_across_slices_enabled_flag = 1U;

    VABufferID pic_id = VA_INVALID_ID;
    if (vaCreateBuffer(dpy_, context_id_, VAEncPictureParameterBufferType, sizeof(pic), 1U, &pic,
                       &pic_id) != VA_STATUS_SUCCESS) {
      return false;
    }
    bufs.push_back(pic_id);

    if (emit_idr && (packed_headers_caps_ & VA_ENC_PACKED_HEADER_SEQUENCE) != 0U) {
      const std::vector<std::byte> vps_sps_pps = detail::BuildHevcVpsSpsPps(
          params_.width, params_.height, ten_bit, params_.full_range, params_.color_space);
      AddPackedHeaderBuffer(VAEncPackedHeaderSequence, vps_sps_pps, bufs);
    }

    VAEncSliceParameterBufferHEVC slc{};
    slc.slice_segment_address = 0U;
    slc.num_ctu_in_slice = ctu_w * ctu_h;
    slc.slice_type = emit_idr ? 2U : 1U;  // 2=I, 1=P
    slc.max_num_merge_cand = 5U;
    slc.slice_fields.bits.last_slice_of_pic_flag = 1U;
    slc.slice_fields.bits.slice_sao_luma_flag = 1U;
    slc.slice_fields.bits.slice_sao_chroma_flag = 1U;
    for (int i = 0; i < 15; ++i) {
      slc.ref_pic_list0[i].picture_id = VA_INVALID_SURFACE;
      slc.ref_pic_list0[i].flags = VA_PICTURE_HEVC_INVALID;
      slc.ref_pic_list1[i].picture_id = VA_INVALID_SURFACE;
      slc.ref_pic_list1[i].flags = VA_PICTURE_HEVC_INVALID;
    }
    if (!emit_idr) {
      slc.ref_pic_list0[0] = pic.reference_frames[0];
    }

    VABufferID slc_id = VA_INVALID_ID;
    if (vaCreateBuffer(dpy_, context_id_, VAEncSliceParameterBufferType, sizeof(slc), 1U, &slc,
                       &slc_id) != VA_STATUS_SUCCESS) {
      return false;
    }
    bufs.push_back(slc_id);
    return true;
  }

  void DestroyBuffers(const std::vector<VABufferID>& bufs) noexcept {
    for (VABufferID id : bufs) {
      if (id != VA_INVALID_ID) vaDestroyBuffer(dpy_, id);
    }
  }

  void ShutdownLocked() noexcept {
    if (dpy_ != nullptr) {
      if (coded_buf_ != VA_INVALID_ID) {
        vaDestroyBuffer(dpy_, coded_buf_);
        coded_buf_ = VA_INVALID_ID;
      }
      if (context_id_ != VA_INVALID_ID) {
        vaDestroyContext(dpy_, context_id_);
        context_id_ = VA_INVALID_ID;
      }
      if (surfaces_[0] != VA_INVALID_SURFACE) {
        vaDestroySurfaces(dpy_, surfaces_.data(), static_cast<int>(surfaces_.size()));
        surfaces_.fill(VA_INVALID_SURFACE);
      }
      if (config_id_ != VA_INVALID_ID) {
        vaDestroyConfig(dpy_, config_id_);
        config_id_ = VA_INVALID_ID;
      }
      vaTerminate(dpy_);
      dpy_ = nullptr;
    }
    if (drm_fd_ >= 0) {
      close(drm_fd_);
      drm_fd_ = -1;
    }
    initialized_ = false;
  }

  mutable std::mutex mutex_;
  VideoEncoderParams params_{};
  std::string device_name_ = "VA-API";
  int drm_fd_ = -1;
  VADisplay dpy_ = nullptr;
  VAConfigID config_id_ = VA_INVALID_ID;
  VAContextID context_id_ = VA_INVALID_ID;
  VABufferID coded_buf_ = VA_INVALID_ID;
  std::array<VASurfaceID, 3> surfaces_{
      VA_INVALID_SURFACE, VA_INVALID_SURFACE, VA_INVALID_SURFACE};
  uint32_t rt_format_ = VA_RT_FORMAT_YUV420;
  uint32_t packed_headers_caps_ = 0U;
  uint32_t target_kbps_ = 60000U;
  uint32_t max_kbps_ = 72000U;
  bool bitrate_dirty_ = true;
  uint32_t frame_counter_ = 0U;
  uint32_t gop_frame_num_ = 0U;
  uint32_t idr_counter_ = 0U;
  uint32_t recon_idx_ = 0U;
  bool has_ref_ = false;
  uint64_t served_keyframe_req_seq_ = 0U;
  std::atomic<uint64_t> keyframe_req_seq_{0U};
  bool initialized_ = false;
};

#else

class VaapiEncoder final : public IVideoEncoder {
 public:
  EncoderBackendType BackendType() const noexcept override { return EncoderBackendType::kVaapi; }
  std::string DeviceName() const override { return "VA-API (disabled at build)"; }
  common::Result Initialize(const VideoEncoderParams&) override {
    return common::errors::engine::kNotSupported.ToResult();
  }
  std::expected<EncodedVideoFrame, common::Result> Encode(const RawVideoSurface&, bool) override {
    return std::unexpected(common::errors::engine::kNotSupported.ToResult());
  }
  void RequestKeyframe() override {}
  common::Result UpdateBitrate(uint32_t, uint32_t) override {
    return common::errors::engine::kNotSupported.ToResult();
  }
  void Shutdown() override {}
};

#endif

}  // namespace

std::unique_ptr<IVideoEncoder> CreateVaapiEncoder() { return std::make_unique<VaapiEncoder>(); }

}  // namespace openpico::media::video
