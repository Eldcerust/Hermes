// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <vector>

extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vulkan.h>
}

namespace platf {
  struct avcodec_encode_device_t;
  struct img_t;
}

namespace platf::vulkan {
  enum class capture_sync_t { amdgpu_reservation, leased_foreign, leased_external };

  struct capture_options_t {
    std::string render_node;
    std::vector<std::uint64_t> modifiers;
    capture_sync_t sync;
  };

  std::unique_ptr<avcodec_encode_device_t> make_encode_device(int width, int height, bool ten_bit, capture_sync_t sync = capture_sync_t::amdgpu_reservation);
  std::shared_ptr<img_t> make_dummy_image(int width, int height);
  struct scanout_t {
    std::array<int, 4> fds;
    std::array<std::uint32_t, 4> pitches;
    std::array<std::uint32_t, 4> offsets;
    std::uint64_t modifier;
    std::uint32_t fourcc;
    int producer_fence;
    // Held until the conversion that reads this scanout has finished on the GPU.
    std::shared_ptr<void> keep_alive;
  };

  /// The push constants of hermes_video.comp.
  struct shader_constants_t {
    std::array<float, 12> matrix;
    std::array<float, 4> sdr_map;  ///< From egl::sdr_map(); zeros keep pixels as they are.
  };

  /// Copies converted planes into FFmpeg's encoder image using the same Vulkan device.
  class rgb_input_t {
  public:
    explicit rgb_input_t(AVFrame &frame, capture_sync_t sync = capture_sync_t::amdgpu_reservation);
    ~rgb_input_t();

    VkResult init();

    /// A null source initializes the dummy encoder input using GPU commands.
    VkResult write(AVFrame &frame, const scanout_t *source, const shader_constants_t &constants, bool full_range);

    static bool supports_format(std::uint32_t fourcc);

  private:
    struct state_t;
    std::unique_ptr<state_t> state;
  };
}

namespace video {
  std::optional<platf::vulkan::capture_options_t> vulkan_capture_options();
}
