/** @file src/platform/linux/pipewire_session.h
 *  @brief Video from an explicitly addressed private-session PipeWire node.
 */
#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace platf::kwin {
  struct dma_buf_device_t;

  struct dma_buf_config_t {
    std::string render_node;
    std::vector<std::uint64_t> modifiers;
  };

  struct dma_buf_frame_t {
    dma_buf_frame_t() = default;
    ~dma_buf_frame_t();
    dma_buf_frame_t(const dma_buf_frame_t &) = delete;
    dma_buf_frame_t &operator=(const dma_buf_frame_t &) = delete;
    std::array<int, 4> fds {-1, -1, -1, -1};
    std::array<std::uint32_t, 4> pitches {};
    std::array<std::uint32_t, 4> offsets {};
    std::uint64_t modifier {};
    int producer_fence {-1};

  private:
    friend class video_receiver_t;
    std::shared_ptr<dma_buf_device_t> drm;
    std::uint32_t acquire_handle {}, release_handle {};
    std::uint64_t acquire_point {}, release_point {};
    bool release_required {};
  };

  struct frame_t {
    std::uint32_t width {};
    std::uint32_t height {};
    std::vector<std::uint8_t> bgrx;
    std::shared_ptr<dma_buf_frame_t> dma_buf;
    std::chrono::steady_clock::time_point timestamp;
  };

  enum class frame_result_t {
    ready,
    timeout,
    failed
  };

  class video_receiver_t {
  public:
    static std::unique_ptr<video_receiver_t> open(const std::string &socket, std::uint64_t serial, std::uint32_t width, std::uint32_t height, std::uint32_t framerate, std::string &error, const dma_buf_config_t *dma_buf = nullptr);
    ~video_receiver_t();
    video_receiver_t(const video_receiver_t &) = delete;
    video_receiver_t &operator=(const video_receiver_t &) = delete;
    frame_result_t next(frame_t &frame, std::chrono::milliseconds timeout, std::string &error);

  private:
    struct impl_t;
    explicit video_receiver_t(std::unique_ptr<impl_t> impl);
    std::unique_ptr<impl_t> impl;
  };
}  // namespace platf::kwin
