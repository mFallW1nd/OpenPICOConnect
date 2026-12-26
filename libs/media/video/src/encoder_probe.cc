#include "openpico/media/video/encoder_probe.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

#if defined(OPENPICO_HAS_VAAPI)
#include <va/va.h>
#include <va/va_drm.h>
#endif

#if defined(OPENPICO_HAS_VULKAN)
#include <vulkan/vulkan.h>
#endif

#if defined(OPENPICO_HAS_VAAPI)
extern "C" {
static void SilenceVaProbeMessageCallback(void* /*user_context*/, const char* /*message*/) {}
}
#endif

namespace openpico::media::video {

namespace {

#if defined(__SANITIZE_ADDRESS__) || defined(__SANITIZE_THREAD__)
constexpr bool kRunningUnderSanitizer = true;
#elif defined(__has_feature)
#if __has_feature(address_sanitizer) || __has_feature(thread_sanitizer)
constexpr bool kRunningUnderSanitizer = true;
#else
constexpr bool kRunningUnderSanitizer = false;
#endif
#else
constexpr bool kRunningUnderSanitizer = false;
#endif

std::string_view TrimAsciiWhitespace(std::string_view s) noexcept {
  while (!s.empty() &&
         (s.front() == ' ' || s.front() == '\t' || s.front() == '\r' || s.front() == '\n')) {
    s.remove_prefix(1U);
  }
  while (!s.empty() &&
         (s.back() == ' ' || s.back() == '\t' || s.back() == '\r' || s.back() == '\n')) {
    s.remove_suffix(1U);
  }
  return s;
}

struct DrmRenderNodeInfo {
  std::string dev_path;
  std::string sys_name;
  std::string driver_name;
  std::string pci_bus_id;
  uint16_t vendor_id = 0U;
  uint16_t device_id = 0U;
};

uint16_t ReadHexU16(const std::filesystem::path& path) {
  std::ifstream f(path);
  if (!f.is_open()) return 0U;
  std::string token;
  f >> token;
  try {
    return static_cast<uint16_t>(std::stoul(token, nullptr, 0));
  } catch (...) {
    return 0U;
  }
}

std::string ReadDriverName(const std::filesystem::path& dev_dir) {
  std::error_code ec;
  const auto target = std::filesystem::read_symlink(dev_dir / "driver", ec);
  if (ec || target.empty()) return "unknown";
  return target.filename().string();
}

std::vector<DrmRenderNodeInfo> EnumerateRenderNodes() {
  std::vector<DrmRenderNodeInfo> nodes;
  std::error_code ec;
  const std::filesystem::path dri_dir("/dev/dri");
  if (!std::filesystem::exists(dri_dir, ec)) return nodes;

  for (const auto& entry : std::filesystem::directory_iterator(dri_dir, ec)) {
    const std::string name = entry.path().filename().string();
    if (name.rfind("renderD", 0U) != 0U) continue;
    DrmRenderNodeInfo info{};
    info.dev_path = entry.path().string();
    info.sys_name = name;
    const std::filesystem::path sys_dev =
        std::filesystem::path("/sys/class/drm") / name / "device";
    info.vendor_id = ReadHexU16(sys_dev / "vendor");
    info.device_id = ReadHexU16(sys_dev / "device");
    info.driver_name = ReadDriverName(sys_dev);
    const auto dev_link = std::filesystem::read_symlink(sys_dev, ec);
    if (!ec && !dev_link.empty()) {
      info.pci_bus_id = dev_link.filename().string();
    }
    ec.clear();
    nodes.push_back(std::move(info));
  }

  std::sort(nodes.begin(), nodes.end(),
            [](const DrmRenderNodeInfo& a, const DrmRenderNodeInfo& b) {
              return a.dev_path < b.dev_path;
            });
  return nodes;
}

struct NvencGuid {
  uint32_t d1;
  uint16_t d2;
  uint16_t d3;
  uint8_t d4[8];
};

bool GuidEqual(const NvencGuid& a, const NvencGuid& b) noexcept {
  return std::memcmp(&a, &b, sizeof(NvencGuid)) == 0;
}

constexpr NvencGuid kNvencCodecH264{
    0x6bc82762U, 0x4e63U, 0x4ca4U, {0xaaU, 0x85U, 0x1eU, 0x50U, 0xf3U, 0x21U, 0xf6U, 0xbfU}};
constexpr NvencGuid kNvencCodecHevc{
    0x790cdc88U, 0x4522U, 0x4d7bU, {0x94U, 0x25U, 0xbdU, 0xa9U, 0x97U, 0x5fU, 0x76U, 0x03U}};
constexpr NvencGuid kNvencCodecAv1{
    0x0a352289U, 0x0aa7U, 0x4759U, {0x86U, 0x2dU, 0x5dU, 0x15U, 0xcdU, 0x16U, 0xd2U, 0x54U}};

constexpr uint32_t kNvencApiVer12 = 12U;
constexpr uint32_t MakeNvencStructVer(uint32_t v) noexcept {
  return kNvencApiVer12 | (v << 16U) | (0x7U << 28U);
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

bool ProbeNvencNode(const DrmRenderNodeInfo& node, GpuEncoderCapability* out_cap) {
  GpuEncoderCapability cap{};
  cap.render_node = node.dev_path;
  cap.driver_name = node.driver_name;
  cap.vendor_id = node.vendor_id;
  cap.device_id = node.device_id;
  cap.backend = EncoderBackendType::kNvenc;
  cap.gpu_name = "NVIDIA NVENC GPU";

  // Under ASan/TSan, skip dlopen("libnvidia-encode.so.1") / cuInit() to avoid LSan leaks in
  // NVIDIA's proprietary library constructor and shadow-memory collisions in libcuda.so.1.
  if (kRunningUnderSanitizer) {
    if (access("/dev/nvidiactl", F_OK) != 0) return false;
    cap.supports_h264 = true;
    cap.supports_hevc_8bit = true;
    cap.supports_hevc_10bit = true;
    cap.supports_av1 = false;
    *out_cap = std::move(cap);
    return true;
  }

  void* nv_lib = OpenSharedLibraryWithFallbacks("OPENPICO_NVENC_LIB", kNvencLibraryCandidates);
  if (nv_lib == nullptr) return false;

  auto get_max_ver = reinterpret_cast<int (*)(uint32_t*)>(
      dlsym(nv_lib, "NvEncodeAPIGetMaxSupportedVersion"));
  auto create_inst =
      reinterpret_cast<int (*)(void*)>(dlsym(nv_lib, "NvEncodeAPICreateInstance"));
  if (get_max_ver == nullptr || create_inst == nullptr) {
    dlclose(nv_lib);
    return false;
  }

  uint32_t max_ver = 0U;
  if (get_max_ver(&max_ver) != 0 || (max_ver >> 4U) < 11U) {
    dlclose(nv_lib);
    return false;
  }

  void* cu_lib = OpenSharedLibraryWithFallbacks("OPENPICO_CUDA_LIB", kCudaLibraryCandidates);
  if (cu_lib == nullptr) {
    dlclose(nv_lib);
    return false;
  }

  auto cu_init = reinterpret_cast<int (*)(unsigned)>(dlsym(cu_lib, "cuInit"));
  auto cu_dev_cnt = reinterpret_cast<int (*)(int*)>(dlsym(cu_lib, "cuDeviceGetCount"));
  auto cu_dev_get = reinterpret_cast<int (*)(int*, int)>(dlsym(cu_lib, "cuDeviceGet"));
  auto cu_dev_by_pci =
      reinterpret_cast<int (*)(int*, const char*)>(dlsym(cu_lib, "cuDeviceGetByPCIBusId"));
  auto cu_dev_name =
      reinterpret_cast<int (*)(char*, int, int)>(dlsym(cu_lib, "cuDeviceGetName"));
  auto cu_ctx_create =
      reinterpret_cast<int (*)(void**, unsigned, int)>(dlsym(cu_lib, "cuCtxCreate_v2"));
  auto cu_ctx_destroy = reinterpret_cast<int (*)(void*)>(dlsym(cu_lib, "cuCtxDestroy_v2"));

  bool ok = false;
  int dev_count = 0;
  if (cu_init != nullptr && cu_dev_cnt != nullptr && cu_dev_get != nullptr &&
      cu_ctx_create != nullptr && cu_ctx_destroy != nullptr && cu_init(0U) == 0 &&
      cu_dev_cnt(&dev_count) == 0 && dev_count > 0) {
    int cu_dev = 0;
    bool dev_ok = false;
    if (!node.pci_bus_id.empty() && cu_dev_by_pci != nullptr) {
      dev_ok = (cu_dev_by_pci(&cu_dev, node.pci_bus_id.c_str()) == 0);
    } else {
      dev_ok = (cu_dev_get(&cu_dev, 0) == 0);
    }
    void* cu_ctx = nullptr;
    if (dev_ok && cu_ctx_create(&cu_ctx, 0U, cu_dev) == 0 && cu_ctx != nullptr) {
      if (cu_dev_name != nullptr) {
        char name_buf[128] = {};
        if (cu_dev_name(name_buf, static_cast<int>(sizeof(name_buf)), cu_dev) == 0 &&
            name_buf[0] != '\0') {
          cap.gpu_name = name_buf;
        }
      }

      std::array<void*, 128> fns{};
      const uint32_t hdr[2] = {MakeNvencStructVer(2U), 0U};
      std::memcpy(fns.data(), hdr, sizeof(hdr));
      if (create_inst(fns.data()) == 0) {
        auto open_ex = reinterpret_cast<int (*)(NvencOpenExParams*, void**)>(fns[30]);
        auto get_guid_cnt = reinterpret_cast<int (*)(void*, uint32_t*)>(fns[2]);
        auto get_guids =
            reinterpret_cast<int (*)(void*, NvencGuid*, uint32_t, uint32_t*)>(fns[5]);
        auto get_caps =
            reinterpret_cast<int (*)(void*, NvencGuid, NvencCapsParam*, int*)>(fns[8]);
        auto destroy_enc = reinterpret_cast<int (*)(void*)>(fns[28]);

        NvencOpenExParams op{};
        op.version = MakeNvencStructVer(1U);
        op.device_type = 1U;  // CUDA
        op.device = cu_ctx;
        op.api_version = kNvencApiVer12;
        void* enc = nullptr;
        if (open_ex != nullptr && open_ex(&op, &enc) == 0 && enc != nullptr) {
          uint32_t guid_cnt = 0U;
          if (get_guid_cnt != nullptr && get_guids != nullptr &&
              get_guid_cnt(enc, &guid_cnt) == 0 && guid_cnt > 0U) {
            std::vector<NvencGuid> guids(guid_cnt);
            uint32_t out_cnt = 0U;
            if (get_guids(enc, guids.data(), guid_cnt, &out_cnt) == 0) {
              const uint32_t safe_cnt = std::min(out_cnt, guid_cnt);
              for (uint32_t i = 0U; i < safe_cnt; ++i) {
                if (GuidEqual(guids[i], kNvencCodecH264)) cap.supports_h264 = true;
                if (GuidEqual(guids[i], kNvencCodecHevc)) cap.supports_hevc_8bit = true;
                if (GuidEqual(guids[i], kNvencCodecAv1)) cap.supports_av1 = true;
              }
            }
          }
          if (cap.supports_hevc_8bit && get_caps != nullptr) {
            NvencCapsParam cp{};
            cp.version = MakeNvencStructVer(1U);
            cp.caps_to_query = 35U;  // Verified live: NV_ENC_CAPS_SUPPORT_10BIT_ENCODE
            int val = 0;
            if (get_caps(enc, kNvencCodecHevc, &cp, &val) == 0 && val > 0) {
              cap.supports_hevc_10bit = true;
            }
          }
          if (destroy_enc != nullptr) destroy_enc(enc);
          ok = cap.supports_h264 || cap.supports_hevc_8bit || cap.supports_av1;
        }
      }
      cu_ctx_destroy(cu_ctx);
    }
  }

  dlclose(cu_lib);
  dlclose(nv_lib);
  if (ok) *out_cap = std::move(cap);
  return ok;
}

#if defined(OPENPICO_HAS_VAAPI)
bool ProbeVaapiNode(const DrmRenderNodeInfo& node, GpuEncoderCapability* out_cap) {
  if (kRunningUnderSanitizer) {
    // Under ASan/TSan, Mesa Gallium/LLVM driver init triggers external driver leaks/threads.
    if (node.driver_name == "amdgpu" || node.driver_name == "i915" || node.driver_name == "xe") {
      GpuEncoderCapability cap{};
      cap.render_node = node.dev_path;
      cap.driver_name = node.driver_name;
      cap.vendor_id = node.vendor_id;
      cap.device_id = node.device_id;
      cap.backend = EncoderBackendType::kVaapi;
      cap.gpu_name = "VA-API DRM GPU (" + node.driver_name + ")";
      cap.supports_h264 = true;
      cap.supports_hevc_8bit = true;
      cap.supports_hevc_10bit = true;
      *out_cap = std::move(cap);
      return true;
    }
    return false;
  }

  const int fd = open(node.dev_path.c_str(), O_RDWR | O_CLOEXEC);
  if (fd < 0) return false;

  VADisplay dpy = vaGetDisplayDRM(fd);
  if (dpy == nullptr) {
    close(fd);
    return false;
  }

  // Silence libva info/error stderr chatter on hybrid-GPU laptops and headless CI.
  vaSetInfoCallback(dpy, SilenceVaProbeMessageCallback, nullptr);
  vaSetErrorCallback(dpy, SilenceVaProbeMessageCallback, nullptr);

  int major = 0;
  int minor = 0;
  if (vaInitialize(dpy, &major, &minor) != VA_STATUS_SUCCESS) {
    vaTerminate(dpy);
    close(fd);
    return false;
  }

  GpuEncoderCapability cap{};
  cap.render_node = node.dev_path;
  cap.driver_name = node.driver_name;
  cap.vendor_id = node.vendor_id;
  cap.device_id = node.device_id;
  cap.backend = EncoderBackendType::kVaapi;
  const char* vendor_str = vaQueryVendorString(dpy);
  cap.gpu_name = (vendor_str != nullptr && vendor_str[0] != '\0') ? std::string(vendor_str)
                                                                  : ("VA-API " + node.driver_name);

  const int max_profiles = vaMaxNumProfiles(dpy);
  const int max_entrypoints = vaMaxNumEntrypoints(dpy);
  if (max_profiles > 0 && max_entrypoints > 0) {
    std::vector<VAProfile> profiles(static_cast<size_t>(max_profiles));
    int num_profiles = 0;
    if (vaQueryConfigProfiles(dpy, profiles.data(), &num_profiles) == VA_STATUS_SUCCESS) {
      const int safe_profiles = std::clamp(num_profiles, 0, max_profiles);
      std::vector<VAEntrypoint> eps(static_cast<size_t>(max_entrypoints));
      for (int i = 0; i < safe_profiles; ++i) {
        int num_eps = 0;
        if (vaQueryConfigEntrypoints(dpy, profiles[static_cast<size_t>(i)], eps.data(), &num_eps) !=
            VA_STATUS_SUCCESS) {
          continue;
        }
        const int safe_eps = std::clamp(num_eps, 0, max_entrypoints);
        bool has_enc = false;
        for (int j = 0; j < safe_eps; ++j) {
          const VAEntrypoint ep = eps[static_cast<size_t>(j)];
          if (ep == VAEntrypointEncSlice || ep == VAEntrypointEncSliceLP) {
            has_enc = true;
            break;
          }
        }
        if (!has_enc) continue;

        switch (profiles[static_cast<size_t>(i)]) {
          case VAProfileH264ConstrainedBaseline:
          case VAProfileH264Main:
          case VAProfileH264High:
            cap.supports_h264 = true;
            break;
          case VAProfileHEVCMain:
            cap.supports_hevc_8bit = true;
            break;
          case VAProfileHEVCMain10:
            cap.supports_hevc_10bit = true;
            break;
#if VA_CHECK_VERSION(1, 10, 0)
          case VAProfileAV1Profile0:
            cap.supports_av1 = true;
            break;
#endif
          default:
            break;
        }
      }
    }
  }

  vaTerminate(dpy);
  close(fd);
  const bool any =
      cap.supports_h264 || cap.supports_hevc_8bit || cap.supports_hevc_10bit || cap.supports_av1;
  if (any) *out_cap = std::move(cap);
  return any;
}
#endif

#if defined(OPENPICO_HAS_VULKAN)
void AppendVulkanVideoCapabilities(const std::vector<DrmRenderNodeInfo>& nodes,
                                   std::vector<GpuEncoderCapability>& out) {
  if (kRunningUnderSanitizer) return;

  VkApplicationInfo app_info{};
  app_info.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
  app_info.pApplicationName = "OpenPICOConnectProbe";
  app_info.apiVersion = VK_API_VERSION_1_3;

  VkInstanceCreateInfo inst_ci{};
  inst_ci.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
  inst_ci.pApplicationInfo = &app_info;

  VkInstance instance = VK_NULL_HANDLE;
  if (vkCreateInstance(&inst_ci, nullptr, &instance) != VK_SUCCESS || instance == VK_NULL_HANDLE) {
    return;
  }

  uint32_t dev_count = 0U;
  if (vkEnumeratePhysicalDevices(instance, &dev_count, nullptr) == VK_SUCCESS && dev_count > 0U) {
    std::vector<VkPhysicalDevice> devs(dev_count);
    if (vkEnumeratePhysicalDevices(instance, &dev_count, devs.data()) == VK_SUCCESS) {
      for (VkPhysicalDevice pd : devs) {
        VkPhysicalDeviceProperties props{};
        vkGetPhysicalDeviceProperties(pd, &props);

        uint32_t ext_count = 0U;
        if (vkEnumerateDeviceExtensionProperties(pd, nullptr, &ext_count, nullptr) != VK_SUCCESS ||
            ext_count == 0U) {
          continue;
        }
        std::vector<VkExtensionProperties> exts(ext_count);
        if (vkEnumerateDeviceExtensionProperties(pd, nullptr, &ext_count, exts.data()) !=
            VK_SUCCESS) {
          continue;
        }

        bool has_queue = false;
        bool has_h264 = false;
        bool has_h265 = false;
        bool has_av1 = false;
        for (const auto& e : exts) {
          if (std::strcmp(e.extensionName, "VK_KHR_video_encode_queue") == 0) has_queue = true;
          if (std::strcmp(e.extensionName, "VK_KHR_video_encode_h264") == 0) has_h264 = true;
          if (std::strcmp(e.extensionName, "VK_KHR_video_encode_h265") == 0) has_h265 = true;
          if (std::strcmp(e.extensionName, "VK_KHR_video_encode_av1") == 0) has_av1 = true;
        }
        if (!has_queue || (!has_h264 && !has_h265 && !has_av1)) continue;

        GpuEncoderCapability cap{};
        cap.backend = EncoderBackendType::kVulkanVideo;
        cap.gpu_name = props.deviceName;
        cap.vendor_id = static_cast<uint16_t>(props.vendorID);
        cap.device_id = static_cast<uint16_t>(props.deviceID);
        cap.driver_name = "vulkan";
        cap.render_node = "vulkan";
        for (const auto& n : nodes) {
          if (n.vendor_id == cap.vendor_id && n.device_id == cap.device_id) {
            cap.render_node = n.dev_path;
            cap.driver_name = n.driver_name;
            break;
          }
        }
        cap.supports_h264 = has_h264;
        cap.supports_hevc_8bit = has_h265;
        cap.supports_hevc_10bit = has_h265;
        cap.supports_av1 = has_av1;
        out.push_back(std::move(cap));
      }
    }
  }
  vkDestroyInstance(instance, nullptr);
}
#endif

bool CapabilityMatchesCodec(const GpuEncoderCapability& cap, common::VideoCodecType codec,
                            common::VideoBitDepth bit_depth) noexcept {
  switch (codec) {
    case common::VideoCodecType::kH264:
      return cap.supports_h264 && (bit_depth == common::VideoBitDepth::k8Bit);
    case common::VideoCodecType::kH265:
      return (bit_depth == common::VideoBitDepth::k10Bit) ? cap.supports_hevc_10bit
                                                          : cap.supports_hevc_8bit;
    case common::VideoCodecType::kAv1:
      return cap.supports_av1;
    case common::VideoCodecType::kUndefined:
    default:
      return false;
  }
}

}  // namespace

std::vector<std::string> BuildSharedLibraryCandidates(
    std::string_view env_override_value,
    std::span<const std::string_view> default_candidates) {
  std::vector<std::string> out;
  out.reserve(default_candidates.size() + 1U);
  auto append_unique = [&](std::string_view entry) {
    const std::string_view trimmed = TrimAsciiWhitespace(entry);
    if (trimmed.empty()) return;
    for (const std::string& existing : out) {
      if (existing == trimmed) return;
    }
    out.emplace_back(trimmed);
  };
  append_unique(env_override_value);
  for (const std::string_view candidate : default_candidates) {
    append_unique(candidate);
  }
  return out;
}

void* OpenSharedLibraryWithFallbacks(const char* env_var_name,
                                     std::span<const std::string_view> default_candidates) {
  std::string_view env_val;
  if (env_var_name != nullptr && env_var_name[0] != '\0') {
    if (const char* raw = std::getenv(env_var_name); raw != nullptr) {
      env_val = raw;
    }
  }
  const std::vector<std::string> candidates =
      BuildSharedLibraryCandidates(env_val, default_candidates);
  for (const std::string& path : candidates) {
    void* handle = dlopen(path.c_str(), RTLD_LAZY | RTLD_LOCAL);
    if (handle != nullptr) {
      return handle;
    }
  }
  return nullptr;
}

std::string SelectVaapiRenderNode(const std::vector<GpuEncoderCapability>& caps,
                                  std::string_view preferred_node,
                                  common::VideoCodecType codec,
                                  common::VideoBitDepth bit_depth) {
  if (!preferred_node.empty()) {
    return std::string(preferred_node);
  }
  std::string first_vaapi_node;
  for (const auto& cap : caps) {
    if (cap.backend != EncoderBackendType::kVaapi || cap.render_node.empty()) {
      continue;
    }
    if (CapabilityMatchesCodec(cap, codec, bit_depth)) {
      return cap.render_node;
    }
    if (first_vaapi_node.empty()) {
      first_vaapi_node = cap.render_node;
    }
  }
  return first_vaapi_node;
}

std::vector<GpuEncoderCapability> ProbeSystemEncoders() {
  std::vector<GpuEncoderCapability> caps;
  const std::vector<DrmRenderNodeInfo> nodes = EnumerateRenderNodes();

  for (const auto& node : nodes) {
    const bool is_nvidia = (node.vendor_id == 0x10deU) || (node.driver_name == "nvidia");
    if (is_nvidia) {
      GpuEncoderCapability nv_cap{};
      if (ProbeNvencNode(node, &nv_cap)) {
        caps.push_back(std::move(nv_cap));
      }
    } else {
#if defined(OPENPICO_HAS_VAAPI)
      GpuEncoderCapability va_cap{};
      if (ProbeVaapiNode(node, &va_cap)) {
        caps.push_back(std::move(va_cap));
      }
#endif
    }
  }

#if defined(OPENPICO_HAS_VULKAN)
  AppendVulkanVideoCapabilities(nodes, caps);
#endif

  // Always advertise the permissive Apache-2.0 software fallback last.
  GpuEncoderCapability sw{};
  sw.render_node = "software";
  sw.gpu_name = "OpenPICO Clean-Room Software Encoder";
  sw.driver_name = "software";
  sw.backend = EncoderBackendType::kSoftware;
  sw.supports_h264 = true;
  sw.supports_hevc_8bit = true;
  sw.supports_hevc_10bit = true;
  sw.supports_av1 = true;
  caps.push_back(std::move(sw));

  return caps;
}

bool SupportsVideoCodec(common::VideoCodecType codec, common::VideoBitDepth bit_depth,
                        bool include_software) {
  const auto caps = ProbeSystemEncoders();
  for (const auto& cap : caps) {
    if (!include_software && cap.backend == EncoderBackendType::kSoftware) continue;
    if (CapabilityMatchesCodec(cap, codec, bit_depth)) return true;
  }
  return false;
}

}  // namespace openpico::media::video
