/**
 * @file src/platform/linux/encode_gpu.cpp
 * @brief Choosing the GPU a stream is encoded on.
 */
// standard includes
#include <algorithm>
#include <cctype>
#include <array>
#include <cerrno>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

// platform includes
#include <fcntl.h>
#include <sys/stat.h>
#include <sys/sysmacros.h>
#include <unistd.h>
#include <amdgpu_drm.h>
#include <i915_drm.h>
#include <xf86drm.h>
// Comes with the kernel headers, not with libdrm.
#if __has_include(<drm/xe_drm.h>)
  #include <drm/xe_drm.h>
#endif

// local includes
#include "gpu_kind.h"
#include "misc.h"
#include "src/config.h"
#include "src/logging.h"
#include "src/utility.h"
#include "vaapi.h"

using namespace std::literals;

namespace platf {
  namespace {
    using version_t = util::safe_ptr<drmVersion, drmFreeVersion>;

    std::string driver_name(int fd) {
      version_t version {drmGetVersion(fd)};
      if (!version || !version->name) {
        return {};
      }
      return {version->name, static_cast<std::size_t>(version->name_len)};
    }

    /**
     * Video memory, where the driver reports it (amdgpu does). A dedicated
     * card has far more than an integrated GPU's carve-out, which is what
     * makes it the tie-breaker between two GPUs that encode the same codecs.
     */
    std::uint64_t video_memory(int fd) {
      struct stat node {};

      if (::fstat(fd, &node) != 0 || !S_ISCHR(node.st_mode)) {
        return 0;
      }
      std::ifstream file {std::format("/sys/dev/char/{}:{}/device/mem_info_vram_total", major(node.st_rdev), minor(node.st_rdev))};
      std::uint64_t bytes = 0;
      file >> bytes;
      return file ? bytes : 0;
    }

    std::string capability_names(int capability) {
      std::string names;
      for (const auto &[bit, name] : std::array<std::pair<int, std::string_view>, 4> {{
             {8, "AV1"sv},
             {4, "HEVC Main10"sv},
             {2, "HEVC"sv},
             {1, "H.264"sv},
           }}) {
        if (capability & bit) {
          names += (names.empty() ? ""s : ", "s) + std::string {name};
        }
      }
      return names.empty() ? "no VAAPI encoding"s : names;
    }

    gpu_kind_e amdgpu_kind(int fd) {
      drm_amdgpu_info_device info {};
      drm_amdgpu_info request {};
      request.return_pointer = reinterpret_cast<std::uintptr_t>(&info);
      request.return_size = sizeof(info);
      request.query = AMDGPU_INFO_DEV_INFO;
      if (drmCommandWrite(fd, DRM_AMDGPU_INFO, &request, sizeof(request)) != 0) {
        return gpu_kind_e::unknown;
      }
      return info.ids_flags & AMDGPU_IDS_FLAGS_FUSION ? gpu_kind_e::built_in : gpu_kind_e::card;
    }

    gpu_kind_e i915_kind(int fd) {
#ifdef DRM_I915_QUERY_MEMORY_REGIONS
      drm_i915_query_item item {};
      item.query_id = DRM_I915_QUERY_MEMORY_REGIONS;
      drm_i915_query query {};
      query.num_items = 1;
      query.items_ptr = reinterpret_cast<std::uintptr_t>(&item);
      // The first call tells the size, the second fills it in.
      if (drmIoctl(fd, DRM_IOCTL_I915_QUERY, &query) != 0 || item.length < static_cast<int>(sizeof(drm_i915_query_memory_regions))) {
        return gpu_kind_e::unknown;
      }
      std::vector<std::uint64_t> buffer(item.length / sizeof(std::uint64_t) + 1);
      item.data_ptr = reinterpret_cast<std::uintptr_t>(buffer.data());
      if (drmIoctl(fd, DRM_IOCTL_I915_QUERY, &query) != 0 || item.length <= 0) {
        return gpu_kind_e::unknown;
      }
      const auto *regions = reinterpret_cast<const drm_i915_query_memory_regions *>(buffer.data());
      for (std::uint32_t i = 0; i < regions->num_regions; ++i) {
        if (regions->regions[i].region.memory_class == I915_MEMORY_CLASS_DEVICE) {
          return gpu_kind_e::card;
        }
      }
      return gpu_kind_e::built_in;
#else
      return gpu_kind_e::unknown;
#endif
    }

    gpu_kind_e xe_kind(int fd) {
#ifdef DRM_XE_QUERY_CONFIG_FLAG_HAS_VRAM
      drm_xe_device_query query {};
      query.query = DRM_XE_DEVICE_QUERY_CONFIG;
      if (drmIoctl(fd, DRM_IOCTL_XE_DEVICE_QUERY, &query) != 0 || query.size < sizeof(drm_xe_query_config)) {
        return gpu_kind_e::unknown;
      }
      std::vector<std::uint64_t> buffer(query.size / sizeof(std::uint64_t) + 1);
      query.data = reinterpret_cast<std::uintptr_t>(buffer.data());
      if (drmIoctl(fd, DRM_IOCTL_XE_DEVICE_QUERY, &query) != 0) {
        return gpu_kind_e::unknown;
      }
      const auto *config = reinterpret_cast<const drm_xe_query_config *>(buffer.data());
      if (config->num_params <= DRM_XE_QUERY_CONFIG_FLAGS) {
        return gpu_kind_e::unknown;
      }
      return config->info[DRM_XE_QUERY_CONFIG_FLAGS] & DRM_XE_QUERY_CONFIG_FLAG_HAS_VRAM ? gpu_kind_e::card : gpu_kind_e::built_in;
#else
      return gpu_kind_e::unknown;
#endif
    }
  }  // namespace

  gpu_kind_e gpu_kind(int fd) {
    const auto driver = driver_name(fd);
    if (driver == "amdgpu"sv) {
      return amdgpu_kind(fd);
    }
    if (driver == "i915"sv) {
      return i915_kind(fd);
    }
    if (driver == "xe"sv) {
      return xe_kind(fd);
    }
    if (driver == "nvidia-drm"sv || driver == "nouveau"sv) {
      // Tegra chips are not on the PCI bus; NVIDIA's other GPUs are cards.
      drmDevicePtr device = nullptr;
      if (drmGetDevice2(fd, 0, &device) != 0 || !device) {
        return gpu_kind_e::unknown;
      }
      const bool pci = device->bustype == DRM_BUS_PCI;
      drmFreeDevice(&device);
      return pci ? gpu_kind_e::card : gpu_kind_e::unknown;
    }
    return gpu_kind_e::unknown;
  }

  std::vector<gpu_node_t> gpus_cards_first() {
    std::vector<gpu_node_t> nodes;
    for (int number = 128; number < 192; ++number) {
      auto path = std::format("/dev/dri/renderD{}", number);
      const int fd = ::open(path.c_str(), O_RDWR | O_CLOEXEC);
      if (fd < 0) {
        continue;
      }
      const auto driver = driver_name(fd);
      if (!driver.empty() && driver != "hermes-kms"sv && driver != "evdi"sv && driver != "vkms"sv && driver != "vgem"sv) {
        nodes.push_back({std::move(path), gpu_kind(fd)});
      }
      ::close(fd);
    }
    return cards_first(std::move(nodes));
  }

  int open_encode_render_node(bool nvenc) {
    if (!config::video.adapter_name.empty()) {
      const auto &node = config::video.adapter_name;
      const int fd = ::open(node.c_str(), O_RDWR | O_CLOEXEC);
      if (fd < 0) {
        BOOST_LOG(error) << "Could not open the configured adapter "sv << node << ": "sv << std::strerror(errno);
        return -1;
      }
      if (driver_name(fd) == "hermes-kms"sv) {
        BOOST_LOG(error) << "The configured adapter "sv << node
                         << " is the capture-only Hermes-KMS render node, not a GPU that can encode."sv;
        ::close(fd);
        return -1;
      }
      return fd;
    }

    std::array<drmDevicePtr, DRM_MAX_MINOR> devices {};
    const int n = drmGetDevices2(0, devices.data(), static_cast<int>(devices.size()));
    if (n <= 0) {
      return -1;
    }
    const int device_count = std::min(n, static_cast<int>(devices.size()));
    auto free_devices = util::fail_guard([&]() {
      drmFreeDevices(devices.data(), device_count);
    });

    struct choice_t {
      int fd = -1;
      std::string node;
      std::string driver;
      bool nvidia = false;
      int capability = 0;
      std::uint64_t memory = 0;
    } best;

    // Better is: the vendor NVENC needs, then more codecs, then more memory.
    const auto better = [nvenc](const choice_t &a, const choice_t &b) {
      if (nvenc && a.nvidia != b.nvidia) {
        return a.nvidia;
      }
      if (a.capability != b.capability) {
        return a.capability > b.capability;
      }
      return a.memory > b.memory;
    };

    for (int i = 0; i < device_count; ++i) {
      if (!devices[i] || !(devices[i]->available_nodes & (1U << DRM_NODE_RENDER)) ||
          !devices[i]->nodes[DRM_NODE_RENDER]) {
        continue;
      }
      choice_t candidate;
      candidate.node = devices[i]->nodes[DRM_NODE_RENDER];
      candidate.fd = ::open(candidate.node.c_str(), O_RDWR | O_CLOEXEC);
      if (candidate.fd < 0) {
        continue;
      }
      candidate.driver = driver_name(candidate.fd);
      if (candidate.driver.empty() || candidate.driver == "hermes-kms"sv) {
        ::close(candidate.fd);
        continue;
      }
      candidate.nvidia = candidate.driver == "nvidia-drm"sv;
#ifdef HERMES_BUILD_VAAPI
      candidate.capability = va::encode_capability(candidate.fd);
#endif
      candidate.memory = video_memory(candidate.fd);
      BOOST_LOG(debug) << "Encoding GPU candidate "sv << candidate.node << " ("sv << candidate.driver
                       << "): "sv << capability_names(candidate.capability) << ", "sv
                       << candidate.memory / (1024 * 1024) << " MiB video memory"sv;

      if (best.fd < 0 || better(candidate, best)) {
        if (best.fd >= 0) {
          ::close(best.fd);
        }
        best = std::move(candidate);
      } else {
        ::close(candidate.fd);
      }
    }

    if (best.fd >= 0) {
      // Every encoder check opens a device, so the choice is reported when it
      // changes rather than each time it is made.
      static std::mutex reported_mutex;
      static std::string reported;
      std::lock_guard lock {reported_mutex};
      if (reported != best.node) {
        reported = best.node;
        BOOST_LOG(info) << "Encoding on "sv << best.node << " ("sv << best.driver << "): "sv
                        << capability_names(best.capability);
      }
    }
    return best.fd;
  }

  namespace {
    /**
     * The name a GPU is sold under, where the system knows it: libdrm's table
     * of AMD names by device and revision, or the NVIDIA driver's model line.
     * Empty when neither says, as for Intel.
     */
    std::string gpu_marketing_name(const std::string &sysfs, const std::string &vendor, const std::string &device, const std::string &revision) {
      const auto upper = [](std::string text) {
        std::ranges::transform(text, text.begin(), [](unsigned char c) {
          return static_cast<char>(std::toupper(c));
        });
        return text;
      };
      if (vendor == "1002") {
        // "7550,\tC0,\tAMD Radeon RX 9070 XT": one line per device and revision.
        for (const auto *path : {"/usr/share/libdrm/amdgpu.ids", "/usr/local/share/libdrm/amdgpu.ids"}) {
          std::ifstream ids {path};
          for (std::string line; std::getline(ids, line);) {
            if (line.empty() || line.front() == '#') {
              continue;
            }
            const auto first = line.find(',');
            const auto second = first == std::string::npos ? first : line.find(',', first + 1);
            if (second == std::string::npos) {
              continue;
            }
            const auto trim = [](std::string text) {
              const auto begin = text.find_first_not_of(" \t");
              const auto end = text.find_last_not_of(" \t\r");
              return begin == std::string::npos ? std::string {} : text.substr(begin, end - begin + 1);
            };
            if (upper(trim(line.substr(0, first))) == upper(device) &&
                upper(trim(line.substr(first + 1, second - first - 1))) == upper(revision)) {
              return trim(line.substr(second + 1));
            }
          }
        }
      } else if (vendor == "10de") {
        // /proc/driver/nvidia/gpus/<PCI address>/information: "Model: \t NVIDIA ...".
        std::error_code ec;
        const auto address = std::filesystem::canonical(sysfs, ec).filename().string();
        std::ifstream information {"/proc/driver/nvidia/gpus/" + address + "/information"};
        for (std::string line; std::getline(information, line);) {
          if (line.starts_with("Model:")) {
            const auto begin = line.find_first_not_of(" \t", 6);
            return begin == std::string::npos ? std::string {} : line.substr(begin);
          }
        }
      }
      return {};
    }
  }  // namespace

  namespace {
    std::string describe_render_node(int fd) {
      struct stat st {};
      if (::fstat(fd, &st) || !S_ISCHR(st.st_mode)) {
        return {};
      }
      const auto sysfs = std::format("/sys/dev/char/{}:{}/device/", major(st.st_rdev), minor(st.st_rdev));
      const auto read_id = [&](const char *file) {
        std::string value;
        std::ifstream {sysfs + file} >> value;
        return value.starts_with("0x") ? value.substr(2) : value;
      };
      std::error_code ec;
      const auto node = std::filesystem::read_symlink(std::format("/proc/self/fd/{}", fd), ec).string();
      const auto driver = driver_name(fd);
      if (driver == "hermes-kms"sv) {
        // A virtual device: no PCI id, but the driver's own version.
        version_t version {drmGetVersion(fd)};
        return version ? std::format("{} (hermes-kms {}.{}.{})", node, version->version_major, version->version_minor, version->version_patchlevel) :
                         std::format("{} (hermes-kms)", node);
      }
      const auto vendor = read_id("vendor");
      const auto device = read_id("device");
      auto name = gpu_marketing_name(sysfs, vendor, device, read_id("revision"));
      if (name.empty()) {
        const auto vendor_name = vendor == "1002" ? "AMD"s : vendor == "10de" ? "NVIDIA"s : vendor == "8086" ? "Intel"s : "PCI"s;
        name = std::format("{} {}:{}", vendor_name, vendor, device);
      }
      // A GPU in the CPU has a small carve-out of memory, a card gigabytes.
      if (const auto memory = video_memory(fd); memory > 0 && memory < 1024ull * 1024 * 1024) {
        name += ", integrated";
      }
      return std::format("{} ({}, {})", node, driver, name);
    }
  }  // namespace

  std::string encode_gpu_description(bool nvenc) {
    const int fd = open_encode_render_node(nvenc);
    if (fd < 0) {
      return {};
    }
    auto close_fd = util::fail_guard([fd]() {
      ::close(fd);
    });
    return describe_render_node(fd);
  }

  namespace {
    std::mutex last_vaapi_node_mutex;
    std::string last_vaapi_node;  ///< Render node path; described only when asked.
  }  // namespace

  void note_vaapi_encode_gpu(int fd) {
    // Only the path: describing reads sysfs and amdgpu.ids, and this runs
    // for every VAAPI device an encoder probe or a stream opens.
    std::string node;
    if (fd >= 0) {
      std::error_code ec;
      node = std::filesystem::read_symlink(std::format("/proc/self/fd/{}", fd), ec).string();
    }
    std::lock_guard lock {last_vaapi_node_mutex};
    last_vaapi_node = std::move(node);
  }

  std::string last_vaapi_encode_gpu() {
    std::string node;
    {
      std::lock_guard lock {last_vaapi_node_mutex};
      node = last_vaapi_node;
    }
    if (node.empty()) {
      return {};
    }
    const int fd = ::open(node.c_str(), O_RDWR | O_CLOEXEC);
    if (fd < 0) {
      return {};
    }
    auto close_fd = util::fail_guard([fd]() {
      ::close(fd);
    });
    return describe_render_node(fd);
  }

  std::vector<std::string> render_node_descriptions() {
    std::vector<std::string> descriptions;
    std::error_code ec;
    std::vector<std::filesystem::path> nodes;
    for (const auto &entry : std::filesystem::directory_iterator {"/dev/dri", ec}) {
      if (entry.path().filename().string().starts_with("renderD")) {
        nodes.push_back(entry.path());
      }
    }
    std::ranges::sort(nodes);
    for (const auto &node : nodes) {
      const int fd = ::open(node.c_str(), O_RDWR | O_CLOEXEC);
      if (fd < 0) {
        descriptions.push_back(node.string() + " (cannot open: " + std::strerror(errno) + ")");
        continue;
      }
      auto description = describe_render_node(fd);
      if (driver_name(fd) == "hermes-kms"sv) {
        description += " - capture node, not used for encoding";
      }
      ::close(fd);
      descriptions.push_back(std::move(description));
    }
    return descriptions;
  }
}  // namespace platf
