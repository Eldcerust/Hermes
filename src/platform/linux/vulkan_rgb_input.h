// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <array>
#include <cstdint>
#include <memory>

extern "C" {
#include <libavutil/hwcontext.h>
#include <libavutil/hwcontext_vulkan.h>
}

namespace platf {
  struct avcodec_encode_device_t;
  struct img_t;
}

namespace platf::vulkan {
  std::unique_ptr<avcodec_encode_device_t> make_encode_device(int width, int height, bool ten_bit);
  std::shared_ptr<img_t> make_dummy_image(int width, int height);
  struct scanout_t {
    std::array<int, 4> fds;
    std::array<std::uint32_t, 4> pitches;
    std::array<std::uint32_t, 4> offsets;
    std::uint64_t modifier;
    std::uint32_t fourcc;
    int producer_fence;
  };

  /// Copies converted planes into FFmpeg's encoder image using the same Vulkan device.
  class rgb_input_t {
  public:
    explicit rgb_input_t(AVFrame &frame);
    ~rgb_input_t();

    VkResult init();

    /// A null source initializes the dummy encoder input using GPU commands.
    VkResult write(AVFrame &frame, const scanout_t *source, const std::array<float, 12> &matrix, bool full_range);

    static bool supports_format(std::uint32_t fourcc, bool ten_bit);

  private:
    struct state_t;
    std::unique_ptr<state_t> state;
  };
}
