/**
 * @file src/platform/linux/encoder_probe_display.cpp
 * @brief A display with no screen behind it, for probing encoders.
 */
// standard includes
#include <algorithm>
#include <memory>
#include <vector>

// local includes
#include "cuda.h"
#include "misc.h"
#include "src/logging.h"
#include "src/platform/common.h"
#include "src/video.h"
#include "vaapi.h"
#include "vulkan_rgb_input.h"

namespace platf {
  namespace {
    struct probe_image_t final: img_t {
      std::vector<std::uint8_t> pixels;
    };

    /**
     * Encoder validation only ever encodes the synthetic frames dummy_img()
     * fills in, so whether an encoder works is a property of the GPU and its
     * driver, not of any screen. Vulkan generates test frames on the GPU.
     *
     * VAAPI is opened on the GPU a Hermes-KMS stream encodes on, so what the
     * probe finds is what such a stream can do.
     */
    class encoder_probe_display_t final: public display_t {
    public:
      encoder_probe_display_t(mem_type_e memory, const video::config_t &config):
          memory_type {memory}, vulkan_hdr {memory == mem_type_e::vulkan && config.dynamicRange > 0} {
        width = config.width;
        height = config.height;
        env_width = width;
        env_height = height;
      }

      bool is_hdr() override {
        return vulkan_hdr;
      }

      bool get_hdr_metadata(SS_HDR_METADATA &metadata) override {
        metadata = {};
        return vulkan_hdr;
      }

      std::shared_ptr<img_t> alloc_img() override {
        if (memory_type == mem_type_e::vulkan) {
          return vulkan::make_dummy_image(width, height);
        }
        auto image = std::make_shared<probe_image_t>();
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
          return 0;
        }
        auto *probe = dynamic_cast<probe_image_t *>(image);
        if (!probe) {
          return -1;
        }
        std::fill(probe->pixels.begin(), probe->pixels.end(), 0);
        return 0;
      }

      capture_e capture(const push_captured_image_cb_t &, const pull_free_image_cb_t &, bool *) override {
        BOOST_LOG(error) << "The encoder probe display has nothing to capture";
        return capture_e::error;
      }

      std::unique_ptr<avcodec_encode_device_t> make_avcodec_encode_device(pix_fmt_e format) override {
        if (memory_type == mem_type_e::vulkan) {
          return vulkan::make_encode_device(width, height, format == pix_fmt_e::yuv420p10 || format == pix_fmt_e::p010);
        }
#ifdef HERMES_BUILD_VAAPI
        if (memory_type == mem_type_e::vaapi) {
          file_t card {open_encode_render_node()};
          if (card.el < 0) {
            BOOST_LOG(error) << "The encoder probe found no GPU to encode on";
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
      mem_type_e memory_type;
      bool vulkan_hdr;
    };
  }  // namespace

  std::shared_ptr<display_t> encoder_probe_display(mem_type_e memory, const video::config_t &config) {
    if (config.width <= 0 || config.height <= 0) {
      return nullptr;
    }
    return std::make_shared<encoder_probe_display_t>(memory, config);
  }
}  // namespace platf
