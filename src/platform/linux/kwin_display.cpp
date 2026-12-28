/** @file kwin_display.cpp
 *  @brief Feed private KWin PipeWire frames into Hermes' existing encoder path.
 */
#include "kwin_display.h"

#include "cuda.h"
#include "graphics.h"
#include "kwin_session.h"
#include "misc.h"
#include "pipewire_session.h"
#include "pyrowave.h"
#include "src/video.h"
#include "vaapi.h"
#include "vulkan_rgb_input.h"
#include "wayland.h"

#include <algorithm>
#include <drm_fourcc.h>
#include <fcntl.h>
#include <filesystem>

namespace platf {
  namespace {
    struct kwin_image_t final: img_t {
      std::vector<std::uint8_t> pixels;

      // KWin's mapped route: the frame is copied out of the screencast buffer.
      platf::pixel_memory_e pixel_memory() const override {
        return platf::pixel_memory_e::cpu;
      }
    };

    struct leased_image_t final: egl::img_descriptor_t {
      std::shared_ptr<kwin::dma_buf_frame_t> lease;
    };

    class kwin_display_t final: public display_t {
    public:
      bool init(mem_type_e memory, const video::config_t &config) {
        // The private KWin output is SDR (is_hdr() stays false), so a client
        // that asks for HDR gets SDR in its 10-bit stream, as it does from an
        // SDR monitor.
        if (config.framerate <= 0 ||
            (memory != mem_type_e::system && memory != mem_type_e::vaapi && memory != mem_type_e::cuda &&
             memory != mem_type_e::vulkan)) {
          BOOST_LOG(::error) << "Private KWin capture requires a compatible encoder";
          return false;
        }
        memory_type = memory;
        frame_rate = config.framerate;
        pipewire_socket = config.kwin_pipewire_socket;
        std::string error;
        connection = kwin::connection_t::open(
          {config.kwin_wayland_socket, config.kwin_pipewire_socket, {}},
          true,
          false,
          error
        );
        if (!connection) {
          BOOST_LOG(::error) << "Private KWin capture: " << error;
          return false;
        }
        if (memory == mem_type_e::vulkan && !config.encoder_probe) {
#ifdef HERMES_BUILD_WAYLAND
          auto options = video::vulkan_capture_options();
          if (!options) {
            BOOST_LOG(::error) << "The selected Vulkan adapter cannot import private KWin DMA-BUFs";
            return false;
          }
          const auto producer = wl::private_compositor_render_node(config.kwin_wayland_socket);
          std::error_code ec;
          if (producer.empty() || !std::filesystem::equivalent(producer, options->render_node, ec)) {
            BOOST_LOG(::error) << "Private KWin and Vulkan Video must use the same verified render device";
            return false;
          }
          sync = options->sync;
          dma_buf = kwin::dma_buf_config_t {std::move(options->render_node), std::move(options->modifiers)};
#else
          BOOST_LOG(::error) << "Private KWin Vulkan capture needs Wayland DMA-BUF GPU discovery";
          return false;
#endif
        }
        const auto &output = connection->output();
        if (output.width <= 0 || output.height <= 0 || output.width > 16384 || output.height > 16384) {
          BOOST_LOG(::error) << "Private KWin output dimensions are unsupported";
          return false;
        }
        width = output.width;
        height = output.height;
        // This adapter deliberately selects a single-output compositor. Its
        // input coordinates are local to that desktop, never the host envelope.
        offset_x = offset_y = 0;
        env_width = width;
        env_height = height;
        return true;
      }

      std::shared_ptr<img_t> alloc_img() override {
        if (memory_type == mem_type_e::vulkan) {
          return vulkan::make_dummy_image(width, height);
        }
        auto image = std::make_shared<kwin_image_t>();
        image->width = width;
        image->height = height;
        image->pixel_pitch = 4;
        image->row_pitch = width * 4;
        image->pixels.resize(static_cast<std::size_t>(image->row_pitch) * height);
        image->data = image->pixels.data();
        return image;
      }

      int dummy_img(img_t *image) override {
        if (memory_type == mem_type_e::vulkan) {
          return image ? 0 : -1;
        }
        auto *mapped = dynamic_cast<kwin_image_t *>(image);
        if (!mapped) {
          return -1;
        }
        std::fill(mapped->pixels.begin(), mapped->pixels.end(), 0);
        mapped->frame_timestamp.reset();
        return 0;
      }

      capture_e capture(const push_captured_image_cb_t &push, const pull_free_image_cb_t &pull, bool *cursor) override {
        std::string error;
        std::uint64_t serial {};
        const bool capture_cursor = *cursor;
        if (!connection->start_capture(capture_cursor, serial, error)) {
          BOOST_LOG(::error) << "Private KWin capture: " << error;
          return capture_e::error;
        }
        // Declared after connection in the class so PipeWire is torn down first.
        receiver = kwin::video_receiver_t::open(pipewire_socket, serial, width, height, frame_rate, error, dma_buf ? &*dma_buf : nullptr);
        if (!receiver) {
          BOOST_LOG(::error) << "Private KWin capture: " << error;
          return capture_e::error;
        }
        for (;;) {
          if (!connection->dispatch(std::chrono::milliseconds(0))) {
            BOOST_LOG(::error) << "Private KWin capture: " << connection->error();
            return capture_e::error;
          }
          // Cursor mode is a stream property; recreate on the same explicit
          // endpoint when the client changes it. Disconnects never fall back.
          if (*cursor != capture_cursor) {
            return capture_e::reinit;
          }
          kwin::frame_t frame;
          auto result = receiver->next(frame, std::chrono::milliseconds(100), error);
          if (result == kwin::frame_result_t::failed) {
            BOOST_LOG(::error) << "Private KWin capture: " << error;
            return capture_e::error;
          }
          if (!connection->dispatch(std::chrono::milliseconds(0))) {
            BOOST_LOG(::error) << "Private KWin capture: " << connection->error();
            return capture_e::error;
          }
          std::shared_ptr<img_t> image;
          if (result == kwin::frame_result_t::timeout) {
            if (!push(std::move(image), false)) {
              return capture_e::ok;
            }
            continue;
          }
          if (dma_buf) {
            auto imported = std::make_shared<leased_image_t>();
            imported->lease = std::move(frame.dma_buf);
            std::fill_n(imported->sd.fds, 4, -1);
            if (!imported->lease) {
              return capture_e::error;
            }
            imported->source_lease = imported->lease;
            imported->width = width;
            imported->height = height;
            imported->sd.width = width;
            imported->sd.height = height;
            imported->sd.fourcc = DRM_FORMAT_XRGB8888;
            imported->sd.modifier = imported->lease->modifier;
            imported->sequence = 1;
            imported->frame_timestamp = frame.timestamp;
            imported->producer_fence = fcntl(imported->lease->producer_fence, F_DUPFD_CLOEXEC, 0);
            if (imported->producer_fence < 0) {
              return capture_e::error;
            }
            for (std::size_t i = 0; i < imported->lease->fds.size() && imported->lease->fds[i] >= 0; ++i) {
              imported->sd.fds[i] = fcntl(imported->lease->fds[i], F_DUPFD_CLOEXEC, 0);
              if (imported->sd.fds[i] < 0) {
                return capture_e::error;
              }
              imported->sd.pitches[i] = imported->lease->pitches[i];
              imported->sd.offsets[i] = imported->lease->offsets[i];
            }
            // Allocate one descriptor per captured frame. The normal image
            // pool keeps spare images alive after their consumers finish.
            if (!push(std::move(imported), true)) {
              return capture_e::ok;
            }
            continue;
          }
          if (!pull(image)) {
            return capture_e::interrupted;
          }
          auto *mapped = dynamic_cast<kwin_image_t *>(image.get());
          if (!mapped || frame.width != static_cast<std::uint32_t>(width) ||
              frame.height != static_cast<std::uint32_t>(height)) {
            return capture_e::error;
          }
          mapped->pixels = std::move(frame.bgrx);
          mapped->data = mapped->pixels.data();
          mapped->frame_timestamp = frame.timestamp;
          if (!push(std::move(image), true)) {
            return capture_e::ok;
          }
        }
      }

#ifdef HAVE_PYROWAVE
      std::unique_ptr<avcodec_encode_device_t> make_pyrowave_encode_device() override {
        // Only Vulkan captures into GPU buffers here. For every other encoder,
        // VAAPI and NVENC included, the frames are in system memory.
        if (memory_type == mem_type_e::vulkan) {
          return nullptr;
        }
        return pyrowave::make_ram_encode_device(width, height);
      }
#endif

      std::unique_ptr<avcodec_encode_device_t> make_avcodec_encode_device(pix_fmt_e) override {
        if (memory_type == mem_type_e::vulkan) {
          return dma_buf ? vulkan::make_encode_device(width, height, false, sync) : nullptr;
        }
#ifdef HERMES_BUILD_VAAPI
        if (memory_type == mem_type_e::vaapi) {
          // The best GPU, as the encoder probe chose it, not whichever one
          // happens to be renderD128 this boot.
          file_t card {open_encode_render_node()};
          if (card.el < 0) {
            BOOST_LOG(::error) << "Private KWin capture: no GPU to encode on";
            return nullptr;
          }
          return va::make_avcodec_encode_device(width, height, std::move(card), 0, 0, false);
        }
#endif
#ifdef HERMES_BUILD_CUDA
        if (memory_type == mem_type_e::cuda) {
          return cuda::make_avcodec_encode_device(width, height, false);
        }
#endif
        return std::make_unique<avcodec_encode_device_t>();
      }

    private:
      mem_type_e memory_type {mem_type_e::system};
      std::uint32_t frame_rate {};
      std::string pipewire_socket;
      std::optional<kwin::dma_buf_config_t> dma_buf;
      vulkan::capture_sync_t sync {vulkan::capture_sync_t::leased_foreign};
      std::unique_ptr<kwin::connection_t> connection;
      std::unique_ptr<kwin::video_receiver_t> receiver;
    };
  }  // namespace

  std::shared_ptr<display_t> kwin_display(mem_type_e memory, const video::config_t &config) {
    auto display = std::make_shared<kwin_display_t>();
    if (!display->init(memory, config)) {
      return nullptr;
    }
    return display;
  }
}  // namespace platf
