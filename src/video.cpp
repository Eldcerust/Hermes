/**
 * @file src/video.cpp
 * @brief Definitions for video.
 */
// standard includes
#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <limits>
#include <list>
#include <mutex>
#include <sstream>
#include <thread>
#include <tuple>

// lib includes
#include <boost/pointer_cast.hpp>
#include <dlfcn.h>
#include <drm_fourcc.h>
#include <vulkan/vulkan.h>

extern "C" {
#include <libavutil/hwcontext_vulkan.h>
#include <libavutil/imgutils.h>
#include <libavutil/mastering_display_metadata.h>
#include <libavutil/opt.h>
#include <libavutil/pixdesc.h>
}

// local includes
#include "process.h"
#include "amd_encoder_focus.h"
#include "annexb_filler.h"
#include "capture_clients.h"
#include "cbs.h"
#include "config.h"
#include "display_device.h"
#include "globals.h"
#include "hevc_dolby_vision.h"
#include "hevc_hdr10plus.h"
#include "input.h"
#include "logging.h"
#include "nvenc/nvenc_base.h"
#include "platform/common.h"
#include "pyrowave_ten_bit.h"
#include "sync.h"
#include "video.h"
#include "video_encoder_retry.h"
#include "video_frame_limiter.h"
#include "video_rate_control.h"

#ifdef HAVE_PYROWAVE
  #include <pyrowave.h>
  #include "platform/linux/pyrowave.h"
#endif

#include "platform/linux/misc.h"
#include "platform/linux/vulkan_encode_queue.h"
#include "platform/linux/vulkan_rgb_input.h"


using namespace std::literals;

namespace wl {
  std::string private_compositor_render_node(const std::string &socket);
}  // namespace wl

namespace video {

  bool display_present() {
    // The kernel only reports monitors on real KMS devices. A nested or
    // headless compositor can still capture, so a negative result is only
    // used when a virtual display can take over.
    if (proc::vDisplayDriverStatus != VDISPLAY::DRIVER_STATUS::OK) {
      return true;
    }
    if (!VDISPLAY::matchDisplay("VIRTUAL-").empty()) {
      return true;
    }
    // An output Hermes itself keeps lit for the login greeter is not a monitor.
    return VDISPLAY::displayConnectorLit("/sys/class/drm", VDISPLAY::parkedConnector()).value_or(true);
  }

  void free_ctx(AVCodecContext *ctx) {
    avcodec_free_context(&ctx);
  }

  void free_frame(AVFrame *frame) {
    av_frame_free(&frame);
  }

  void free_buffer(AVBufferRef *ref) {
    av_buffer_unref(&ref);
  }

  namespace nv {

    enum class profile_h264_e : int {
      high = 2,  ///< High profile
      high_444p = 3,  ///< High 4:4:4 Predictive profile
    };

    enum class profile_hevc_e : int {
      main = 0,  ///< Main profile
      main_10 = 1,  ///< Main 10 profile
      rext = 2,  ///< Rext profile
    };

  }  // namespace nv

  util::Either<avcodec_buffer_t, int> vaapi_init_avcodec_hardware_input_buffer(platf::avcodec_encode_device_t *);
  util::Either<avcodec_buffer_t, int> cuda_init_avcodec_hardware_input_buffer(platf::avcodec_encode_device_t *);

  class avcodec_software_encode_device_t: public platf::avcodec_encode_device_t {
  public:
    int convert(platf::img_t &img) override {
      // If we need to add aspect ratio padding, we need to scale into an intermediate output buffer
      bool requires_padding = (sw_frame->width != sws_output_frame->width || sw_frame->height != sws_output_frame->height);

      const bool packed_hdr = pq_input_format != AV_PIX_FMT_NONE;
      const bool requires_scaling = sws_input_frame->width != sws_output_frame->width ||
                                    sws_input_frame->height != sws_output_frame->height;
      if (packed_hdr) {
        // libswscale's packed RGB10 conversion can overshoot limited-range
        // reference white. Use the same code-value matrix as the GPU path.
        auto &p010 = requires_scaling || requires_padding ? *sws_input_frame : *sw_frame;
        rgb10_to_p010(img.data, img.row_pitch, pq_input_format == AV_PIX_FMT_X2BGR10LE, p010, colorspace);
      } else {
        sws_input_frame->data[0] = img.data;
        sws_input_frame->linesize[0] = img.row_pitch;
      }

      if (!packed_hdr || requires_scaling || requires_padding) {
        auto status = sws_scale_frame(sws.get(), requires_padding ? sws_output_frame.get() : sw_frame.get(), sws_input_frame.get());
        if (status < 0) {
          char string[AV_ERROR_MAX_STRING_SIZE];
          BOOST_LOG(error) << "Couldn't scale frame: "sv << av_make_error_string(string, AV_ERROR_MAX_STRING_SIZE, status);
          return -1;
        }
      }

      // If we require aspect ratio padding, copy the output frame into the final padded frame
      if (requires_padding) {
        auto fmt_desc = av_pix_fmt_desc_get((AVPixelFormat) sws_output_frame->format);
        auto planes = av_pix_fmt_count_planes((AVPixelFormat) sws_output_frame->format);
        for (int plane = 0; plane < planes; plane++) {
          auto shift_h = plane == 0 ? 0 : fmt_desc->log2_chroma_h;
          auto shift_w = plane == 0 ? 0 : fmt_desc->log2_chroma_w;
          auto offset = ((offsetW >> shift_w) * fmt_desc->comp[plane].step) + (offsetH >> shift_h) * sw_frame->linesize[plane];

          // Copy line-by-line to preserve leading padding for each row
          for (int line = 0; line < sws_output_frame->height >> shift_h; line++) {
            memcpy(sw_frame->data[plane] + offset + (line * sw_frame->linesize[plane]), sws_output_frame->data[plane] + (line * sws_output_frame->linesize[plane]), (size_t) (sws_output_frame->width >> shift_w) * fmt_desc->comp[plane].step);
          }
        }
      }

      // If frame is not a software frame, it means we still need to transfer from main memory
      // to vram memory
      if (frame->hw_frames_ctx) {
        // Vulkan may keep the input image referenced after send_frame().
        // Get a new image from its pool before uploading over a shared one.
        if (frame->format == AV_PIX_FMT_VULKAN && !av_frame_is_writable(frame)) {
          avcodec_frame_t next {av_frame_alloc()};
          if (!next || av_hwframe_get_buffer(frame->hw_frames_ctx, next.get(), 0) < 0 ||
              av_frame_copy_props(next.get(), frame) < 0) {
            BOOST_LOG(error) << "Couldn't allocate a writable Vulkan input frame"sv;
            return -1;
          }
          av_frame_unref(frame);
          av_frame_move_ref(frame, next.get());
        }
        auto status = av_hwframe_transfer_data(frame, sw_frame.get(), 0);
        if (status < 0) {
          char string[AV_ERROR_MAX_STRING_SIZE];
          BOOST_LOG(error) << "Failed to transfer image data to hardware frame: "sv << av_make_error_string(string, AV_ERROR_MAX_STRING_SIZE, status);
          return -1;
        }
      }

      return 0;
    }

    int set_frame(AVFrame *frame, AVBufferRef *hw_frames_ctx) override {
      this->frame = frame;

      // If it's a hwframe, allocate buffers for hardware
      if (hw_frames_ctx) {
        hw_frame.reset(frame);

        if (av_hwframe_get_buffer(hw_frames_ctx, frame, 0)) {
          return -1;
        }
      } else {
        sw_frame.reset(frame);
      }

      return 0;
    }

    void apply_colorspace() override {
      auto avcodec_colorspace = avcodec_colorspace_from_sunshine_colorspace(colorspace);
      const auto *destination = sws_getCoefficients(avcodec_colorspace.software_format);
      const auto *source = pq_input_format == AV_PIX_FMT_NONE ? sws_getCoefficients(SWS_CS_DEFAULT) : destination;
      const auto range = avcodec_colorspace.range - 1;
      sws_setColorspaceDetails(sws.get(), source, pq_input_format == AV_PIX_FMT_NONE ? 0 : range, destination, range, 0, 1 << 16, 1 << 16);
    }

    /**
     * When preserving aspect ratio, ensure that padding is black
     */
    int prefill() {
      auto frame = sw_frame ? sw_frame.get() : this->frame;
      if (av_frame_get_buffer(frame, 0) < 0 || av_frame_make_writable(frame) < 0) {
        return -1;
      }
      ptrdiff_t linesize[4] = {frame->linesize[0], frame->linesize[1], frame->linesize[2], frame->linesize[3]};
      return av_image_fill_black(frame->data, linesize, (AVPixelFormat) frame->format, frame->color_range, frame->width, frame->height);
    }

    int init(int in_width, int in_height, AVFrame *frame, AVPixelFormat format, bool hardware,
             AVPixelFormat input_format = AV_PIX_FMT_BGR0) {
      // If the device used is hardware, yet the image resides on main memory
      if (hardware) {
        sw_frame.reset(av_frame_alloc());

        sw_frame->width = frame->width;
        sw_frame->height = frame->height;
        sw_frame->format = format;
        sw_frame->color_range = frame->color_range;
      } else {
        this->frame = frame;
      }

      // Fill aspect ratio padding in the destination frame
      if (prefill() < 0) {
        BOOST_LOG(error) << "Couldn't initialize the software input frame"sv;
        return -1;
      }

      auto out_width = frame->width;
      auto out_height = frame->height;

      // Ensure aspect ratio is maintained
      auto scalar = std::fminf((float) out_width / in_width, (float) out_height / in_height);
      out_width = in_width * scalar;
      out_height = in_height * scalar;
      if (frame->format == AV_PIX_FMT_VULKAN) {
        out_width &= ~1;
        out_height &= ~1;
        if (!out_width || !out_height) {
          return -1;
        }
      }

      sws_input_frame.reset(av_frame_alloc());
      sws_input_frame->width = in_width;
      sws_input_frame->height = in_height;
      sws_input_frame->format = input_format;
      if (frame->format == AV_PIX_FMT_VULKAN && colorspace_is_hdr(colorspace) &&
          (input_format == AV_PIX_FMT_X2RGB10LE || input_format == AV_PIX_FMT_X2BGR10LE)) {
        if ((in_width & 1) || (in_height & 1)) {
          BOOST_LOG(error) << "Vulkan Video P010 conversion requires an even-sized scanout."sv;
          return -1;
        }
        pq_input_format = input_format;
        sws_input_frame->format = format;
        sws_input_frame->color_range = frame->color_range;
        if ((in_width != frame->width || in_height != frame->height) &&
            av_frame_get_buffer(sws_input_frame.get(), 0) < 0) {
          return -1;
        }
      }

      sws_output_frame.reset(av_frame_alloc());
      sws_output_frame->width = out_width;
      sws_output_frame->height = out_height;
      sws_output_frame->format = format;
      sws_output_frame->color_range = frame->color_range;

      // Result is always positive
      offsetW = (frame->width - out_width) / 2;
      offsetH = (frame->height - out_height) / 2;
      if (frame->format == AV_PIX_FMT_VULKAN) {
        offsetW &= ~1;
        offsetH &= ~1;
      }

      sws.reset(sws_alloc_context());
      if (!sws) {
        return -1;
      }

      AVDictionary *options {nullptr};
      av_dict_set_int(&options, "srcw", sws_input_frame->width, 0);
      av_dict_set_int(&options, "srch", sws_input_frame->height, 0);
      av_dict_set_int(&options, "src_format", sws_input_frame->format, 0);
      av_dict_set_int(&options, "dstw", sws_output_frame->width, 0);
      av_dict_set_int(&options, "dsth", sws_output_frame->height, 0);
      av_dict_set_int(&options, "dst_format", sws_output_frame->format, 0);
      av_dict_set_int(&options, "sws_flags", SWS_LANCZOS | SWS_ACCURATE_RND, 0);
      av_dict_set_int(&options, "threads", config::video.min_threads, 0);

      auto status = av_opt_set_dict(sws.get(), &options);
      av_dict_free(&options);
      if (status < 0) {
        char string[AV_ERROR_MAX_STRING_SIZE];
        BOOST_LOG(error) << "Failed to set SWS options: "sv << av_make_error_string(string, AV_ERROR_MAX_STRING_SIZE, status);
        return -1;
      }

      status = sws_init_context(sws.get(), nullptr, nullptr);
      if (status < 0) {
        char string[AV_ERROR_MAX_STRING_SIZE];
        BOOST_LOG(error) << "Failed to initialize SWS: "sv << av_make_error_string(string, AV_ERROR_MAX_STRING_SIZE, status);
        return -1;
      }

      return 0;
    }

    // Store ownership when frame is hw_frame
    avcodec_frame_t hw_frame;

    avcodec_frame_t sw_frame;
    avcodec_frame_t sws_input_frame;
    avcodec_frame_t sws_output_frame;
    sws_t sws;
    AVPixelFormat pq_input_format = AV_PIX_FMT_NONE;

    // Offset of input image to output frame in pixels
    int offsetW;
    int offsetH;
  };

  enum flag_e : uint32_t {
    DEFAULT = 0,  ///< Default flags
    PARALLEL_ENCODING = 1 << 1,  ///< Capture and encoding can run concurrently on separate threads
    H264_ONLY = 1 << 2,  ///< When HEVC is too heavy
    LIMITED_GOP_SIZE = 1 << 3,  ///< Some encoders don't like it when you have an infinite GOP_SIZE. e.g. VAAPI
    SINGLE_SLICE_ONLY = 1 << 4,  ///< Never use multiple slices. Older intel iGPU's ruin it for everyone else
    CBR_WITH_VBR = 1 << 5,  ///< Use a VBR rate control mode to simulate CBR
    RELAXED_COMPLIANCE = 1 << 6,  ///< Use FF_COMPLIANCE_UNOFFICIAL compliance mode
    NO_RC_BUF_LIMIT = 1 << 7,  ///< Don't set rc_buffer_size
    REF_FRAMES_INVALIDATION = 1 << 8,  ///< Support reference frames invalidation
    ALWAYS_REPROBE = 1 << 9,  ///< This is an encoder of last resort and we want to aggressively probe for a better one
    YUV444_SUPPORT = 1 << 10,  ///< Encoder may support 4:4:4 chroma sampling depending on hardware
    ASYNC_TEARDOWN = 1 << 11,  ///< Encoder supports async teardown on a different thread
  };

#ifdef HAVE_PYROWAVE
  namespace {
    bool pyrowave_succeeded(pyrowave_result result, std::string_view operation) {
      if (result == PYROWAVE_SUCCESS) {
        return true;
      }

      BOOST_LOG(error) << "PyroWave "sv << operation << " failed with status "sv << static_cast<int>(result);
      return false;
    }
  }  // namespace

  /**
   * Where a PyroWave frame comes from. On the GPU path the capture was
   * converted into images the encoder reads in place; otherwise it was
   * converted to YUV 4:2:0 in system memory and is uploaded by the encoder.
   */
  struct pyrowave_gpu_source_t {
    pyrowave::gpu_encode_device_t *device {};

    explicit operator bool() const {
      return device != nullptr;
    }
  };

  class pyrowave_encode_session_t: public encode_session_t {
  public:
    pyrowave_encode_session_t(
      std::unique_ptr<platf::avcodec_encode_device_t> encode_device,
      pyrowave_gpu_source_t gpu,
      pyrowave_device pyrowave_device_handle,
      bool owns_device,
      pyrowave_encoder pyrowave_encoder_handle,
      size_t maximum_frame_bytes,
      uint8_t colour_tag
    ):
        device {std::move(encode_device)},
        gpu {gpu},
        pyrowave_device_handle {pyrowave_device_handle},
        owns_device {owns_device},
        pyrowave_encoder_handle {pyrowave_encoder_handle},
        maximum_frame_bytes {maximum_frame_bytes},
        colour_tag {colour_tag},
        bitstream(maximum_frame_bytes) {
    }

    ~pyrowave_encode_session_t() override {
      // The encoder before the device it was created on. On the GPU path the
      // device belongs to the encode device, which is destroyed after this.
      if (pyrowave_encoder_handle) {
        pyrowave_encoder_destroy(pyrowave_encoder_handle);
      }
      if (owns_device && pyrowave_device_handle) {
        pyrowave_device_destroy(pyrowave_device_handle);
      }
    }

    int convert(platf::img_t &img) override {
      if (note_frame(img)) {
        return -1;
      }
      return device ? device->convert(img) : -1;
    }

    void request_idr_frame() override {
      // PyroWave is intra-only, so every encoded frame is independently decodable.
    }

    void request_normal_frame() override {
    }

    void invalidate_ref_frames(int64_t, int64_t) override {
    }

    std::unique_ptr<platf::avcodec_encode_device_t> device;
    pyrowave_gpu_source_t gpu;
    pyrowave_device pyrowave_device_handle {};
    bool owns_device {};
    pyrowave_encoder pyrowave_encoder_handle {};
    size_t maximum_frame_bytes {};
    /// A display that changes its colours gets a new session.
    uint8_t colour_tag {};
    /// Reused every frame; only the bytes a frame actually used are copied out.
    std::vector<uint8_t> bitstream;
  };
#endif

  std::size_t pyrowave_frame_budget(const config_t &config) {
    // Older clients send the frame rate in thousandths.
    const int fps = std::max(1, config.framerate > 1000 ? config.framerate / 1000 : config.framerate);
    const std::size_t bitrate_frame_bytes = static_cast<std::size_t>(std::max(1, config.bitrate)) * 1000u / 8u / static_cast<std::size_t>(fps);
    const std::size_t raw_frame_bytes = static_cast<std::size_t>(std::max(0, config.width)) * static_cast<std::size_t>(std::max(0, config.height)) * 3u / 2u;
    return std::min(raw_frame_bytes, std::max<std::size_t>(16u * 1024u, bitrate_frame_bytes));
  }

#ifdef HAVE_PYROWAVE
  static bool pyrowave_api_compatible() {
    uint32_t major = 0;
    uint32_t minor = 0;
    uint32_t patch = 0;
    pyrowave_get_api_version(&major, &minor, &patch);
    // Every 0.x release shares the soname, yet 0.x promises no ABI
    // stability, so until 1.0 only the minor version Hermes was built
    // against is safe to call into.
    const bool compatible = major == PYROWAVE_API_VERSION_MAJOR &&
                            (major == 0 ? minor == PYROWAVE_API_VERSION_MINOR : minor >= PYROWAVE_API_VERSION_MINOR);
    if (!compatible) {
      BOOST_LOG(error) << "Incompatible PyroWave API "sv
                       << major << '.' << minor << '.' << patch
                       << " (need "sv << PYROWAVE_API_VERSION_MAJOR << '.'
                       << PYROWAVE_API_VERSION_MINOR << ".x)"sv;
    }
    return compatible;
  }

  // Whether a PyroWave session captures into system memory. Other threads read
  // it while an encoder probe runs, so it only changes once that has settled.
  static std::atomic<bool> pyrowave_captures_to_memory {true};
#endif

  bool pyrowave_available() {
#ifdef HAVE_PYROWAVE
    static const bool compatible = pyrowave_api_compatible();
    if (!compatible) {
      return false;
    }
    if (pyrowave_captures_to_memory) {
      static const bool available = pyrowave::probe(true);
      return available;
    }
    static const bool available = pyrowave::probe(false);
    return available;
#else
    return false;
#endif
  }

  bool pyrowave_ten_bit_available() {
#ifdef HAVE_PYROWAVE
    return pyrowave_ten_bit::offered(std::getenv(pyrowave_ten_bit::SWITCH), config::video.pyrowave, active_hevc_mode, active_av1_mode, []() {
      static const bool passed = []() {
        const bool works = pyrowave_available() && pyrowave::probe_ten_bit();
        BOOST_LOG(info) << pyrowave_ten_bit::SWITCH << " is set. 10-bit PyroWave: "sv << (works ? "offered"sv : "not possible on this GPU"sv);
        return works;
      }();
      return passed;
    });
#else
    return false;
#endif
  }

  class avcodec_encode_session_t: public encode_session_t {
  public:
    avcodec_encode_session_t() = default;

    avcodec_encode_session_t(avcodec_ctx_t &&avcodec_ctx, std::unique_ptr<platf::avcodec_encode_device_t> encode_device, int inject):
        avcodec_ctx {std::move(avcodec_ctx)},
        device {std::move(encode_device)},
        inject {inject} {
    }

    avcodec_encode_session_t(avcodec_encode_session_t &&other) noexcept = default;

    ~avcodec_encode_session_t() {
      // Some hardware encoders cannot be flushed safely before accepting
      // their first frame. This can happen when importing the first captured
      // DMA-BUF fails and the pipeline immediately tears the session down.
      if (frame_submitted && avcodec_ctx &&
          avcodec_send_frame(avcodec_ctx.get(), nullptr) == 0) {
        packet_raw_avcodec pkt;
        while (avcodec_receive_packet(avcodec_ctx.get(), pkt.av_packet) == 0);
      }

      // Order matters here because the context relies on the hwdevice still being valid
      avcodec_ctx.reset();
      device.reset();
    }

    // Ensure objects are destroyed in the correct order
    avcodec_encode_session_t &operator=(avcodec_encode_session_t &&other) {
      device = std::move(other.device);
      avcodec_ctx = std::move(other.avcodec_ctx);
      replacements = std::move(other.replacements);
      sps = std::move(other.sps);
      vps = std::move(other.vps);
      dynamic_hdr_metadata_pending = std::move(other.dynamic_hdr_metadata_pending);
      dynamic_hdr_metadata_sent = other.dynamic_hdr_metadata_sent;
      dolby_mastering = other.dolby_mastering;

      inject = other.inject;
      frame_submitted = other.frame_submitted;
      other.frame_submitted = false;
      intra_refresh_frames = other.intra_refresh_frames;
      next_after_invalidation = other.next_after_invalidation;
      recovering_until = other.recovering_until;

      return *this;
    }

    int convert(platf::img_t &img) override {
      if (!device || note_frame(img)) {
        return -1;
      }
      return device->convert(img);
    }

    void request_idr_frame() override {
      if (device && device->frame) {
        auto &frame = device->frame;
        frame->pict_type = AV_PICTURE_TYPE_I;
        frame->flags |= AV_FRAME_FLAG_KEY;
      }
    }

    void request_normal_frame() override {
      if (device && device->frame) {
        auto &frame = device->frame;
        frame->pict_type = AV_PICTURE_TYPE_NONE;
        frame->flags &= ~AV_FRAME_FLAG_KEY;
      }
    }

    void invalidate_ref_frames(int64_t first_frame, int64_t last_frame) override {
      if (intra_refresh_frames <= 0) {
        BOOST_LOG(error) << "Encoder doesn't support reference frame invalidation";
        request_idr_frame();
        return;
      }

      // The encoder refreshes a band of rows in every frame, so whatever the
      // lost frames damaged heals within one full refresh. Let the client go
      // on decoding from the next frame instead of freezing for a key frame.
      //
      // Until a frame marked as following the invalidation reaches it, the
      // client drops every frame and asks again, with the same first frame
      // and a later last one. Those repeats are the same loss: mark the next
      // frame again and nothing more. If the picture does not recover, the
      // client asks for a key frame itself after too many dropped frames.
      next_after_invalidation = true;
      if (first_frame <= recovering_until) {
        recovering_until = std::max(recovering_until, last_frame);
        return;
      }
      recovering_until = last_frame;
      BOOST_LOG(info) << "Frames "sv << first_frame << '-' << last_frame
                      << " lost; intra refresh heals them within "sv << intra_refresh_frames << " frames"sv;
    }

    avcodec_ctx_t avcodec_ctx;
    std::unique_ptr<platf::avcodec_encode_device_t> device;

    std::vector<packet_raw_t::replace_t> replacements;
    struct dynamic_hdr_metadata_t {
      int64_t pts;
      std::vector<std::uint8_t> hdr10plus;
      std::optional<dolby_vision::scene_t> dolby_scene;
    };
    std::deque<dynamic_hdr_metadata_t> dynamic_hdr_metadata_pending;
    bool dynamic_hdr_metadata_sent {false};
    dolby_vision::mastering_t dolby_mastering;

    cbs::nal_t sps;
    cbs::nal_t vps;

    // inject sps/vps data into idr pictures
    int inject;
    bool frame_submitted {false};
    /// Filler data has been removed from a frame of this session (logged once).
    bool filler_stripped {false};
    /// Frames per full rolling intra refresh, when the encoder is doing one; 0 otherwise.
    int intra_refresh_frames {0};
    /// The next frame is the first the client may decode after a loss.
    bool next_after_invalidation {false};
    /// The last frame of the loss being recovered; requests up to it are repeats.
    int64_t recovering_until {-1};
    /// AMD VA-API ROI focus settle-frame tracker.
    amd_opt::focus_state_t amd_focus_state;
    bool amd_focus_logged {false};
    std::uint64_t oversize_scene_cuts {0};
  };

  class nvenc_encode_session_t: public encode_session_t {
  public:
    nvenc_encode_session_t(std::unique_ptr<platf::nvenc_encode_device_t> encode_device):
        device(std::move(encode_device)) {
    }

    int convert(platf::img_t &img) override {
      if (!device || note_frame(img)) {
        return -1;
      }
      return device->convert(img);
    }

    void request_idr_frame() override {
      force_idr = true;
    }

    void request_normal_frame() override {
      force_idr = false;
    }

    void invalidate_ref_frames(int64_t first_frame, int64_t last_frame) override {
      if (!device || !device->nvenc) {
        return;
      }

      if (!device->nvenc->invalidate_ref_frames(first_frame, last_frame)) {
        force_idr = true;
      }
    }

    nvenc::nvenc_encoded_frame encode_frame(uint64_t frame_index) {
      if (!device || !device->nvenc) {
        return {};
      }

      auto result = device->nvenc->encode_frame(frame_index, force_idr);
      force_idr = false;
      return result;
    }

  private:
    std::unique_ptr<platf::nvenc_encode_device_t> device;
    bool force_idr = false;
  };

  struct sync_session_ctx_t {
    safe::signal_t *join_event;
    safe::mail_raw_t::event_t<bool> shutdown_event;
    safe::mail_raw_t::queue_t<packet_t> packets;
    safe::mail_raw_t::event_t<bool> idr_events;
    safe::mail_raw_t::event_t<hdr_info_t> hdr_events;
    safe::mail_raw_t::event_t<input::touch_port_t> touch_port_events;

    config_t config;
    int frame_nr;
    void *channel_data;
  };

  struct sync_session_t {
    sync_session_ctx_t *ctx;
    std::unique_ptr<encode_session_t> session;
  };

  using encode_session_ctx_queue_t = safe::queue_t<sync_session_ctx_t>;
  using encode_e = platf::capture_e;

  struct capture_ctx_t {
    img_event_t images;
    config_t config;
  };

  struct capture_thread_async_ctx_t {
    std::shared_ptr<safe::queue_t<capture_ctx_t>> capture_ctx_queue;
    std::thread capture_thread;

    safe::signal_t reinit_event;
    const encoder_t *encoder_p;
    sync_util::sync_t<std::weak_ptr<platf::display_t>> display_wp;
  };

  struct capture_thread_sync_ctx_t {
    encode_session_ctx_queue_t encode_session_ctx_queue {30};
  };

  int start_capture_sync(capture_thread_sync_ctx_t &ctx);
  void end_capture_sync(capture_thread_sync_ctx_t &ctx);
  int start_capture_async(capture_thread_async_ctx_t &ctx);
  int start_capture_async_with_encoder(capture_thread_async_ctx_t &ctx, const encoder_t *encoder);
  void end_capture_async(capture_thread_async_ctx_t &ctx);

  // Keep a reference counter to ensure the capture thread only runs when other threads have a reference to the capture thread
  auto capture_thread_async = safe::make_shared<capture_thread_async_ctx_t>(start_capture_async, end_capture_async);
  auto capture_thread_sync = safe::make_shared<capture_thread_sync_ctx_t>(start_capture_sync, end_capture_sync);

  encoder_t nvenc {
    "nvenc"sv,
    std::make_unique<encoder_platform_formats_avcodec>(
      AV_HWDEVICE_TYPE_CUDA,
      AV_HWDEVICE_TYPE_NONE,
      AV_PIX_FMT_CUDA,
      AV_PIX_FMT_NV12,
      AV_PIX_FMT_P010,
      AV_PIX_FMT_NONE,
      AV_PIX_FMT_NONE,
      cuda_init_avcodec_hardware_input_buffer
    ),
    {
      // Common options
      {
        {"delay"s, 0},
        {"forced-idr"s, 1},
        {"zerolatency"s, 1},
        {"surfaces"s, 1},
        {"cbr_padding"s, false},
        {"preset"s, &config::video.nv_legacy.preset},
        {"tune"s, NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY},
        {"rc"s, NV_ENC_PARAMS_RC_CBR},
        {"multipass"s, &config::video.nv_legacy.multipass},
        {"aq"s, &config::video.nv_legacy.aq},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "av1_nvenc"s,
    },
    {
      // Common options
      {
        {"delay"s, 0},
        {"forced-idr"s, 1},
        {"zerolatency"s, 1},
        {"surfaces"s, 1},
        {"cbr_padding"s, false},
        {"preset"s, &config::video.nv_legacy.preset},
        {"tune"s, NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY},
        {"rc"s, NV_ENC_PARAMS_RC_CBR},
        {"multipass"s, &config::video.nv_legacy.multipass},
        {"aq"s, &config::video.nv_legacy.aq},
      },
      {
        // SDR-specific options
        {"profile"s, (int) nv::profile_hevc_e::main},
      },
      {
        // HDR-specific options
        {"profile"s, (int) nv::profile_hevc_e::main_10},
      },
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "hevc_nvenc"s,
    },
    {
      {
        {"delay"s, 0},
        {"forced-idr"s, 1},
        {"zerolatency"s, 1},
        {"surfaces"s, 1},
        {"cbr_padding"s, false},
        {"preset"s, &config::video.nv_legacy.preset},
        {"tune"s, NV_ENC_TUNING_INFO_ULTRA_LOW_LATENCY},
        {"rc"s, NV_ENC_PARAMS_RC_CBR},
        {"coder"s, &config::video.nv_legacy.h264_coder},
        {"multipass"s, &config::video.nv_legacy.multipass},
        {"aq"s, &config::video.nv_legacy.aq},
      },
      {
        // SDR-specific options
        {"profile"s, (int) nv::profile_h264_e::high},
      },
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "h264_nvenc"s,
    },
    PARALLEL_ENCODING
  };


  encoder_t software {
    "software"sv,
    std::make_unique<encoder_platform_formats_avcodec>(
      AV_HWDEVICE_TYPE_NONE,
      AV_HWDEVICE_TYPE_NONE,
      AV_PIX_FMT_NONE,
      AV_PIX_FMT_YUV420P,
      AV_PIX_FMT_YUV420P10,
      AV_PIX_FMT_YUV444P,
      AV_PIX_FMT_YUV444P10,
      nullptr
    ),
    {
      // libsvtav1 takes different presets than libx264/libx265.
      // We set an infinite GOP length, use a low delay prediction structure,
      // force I frames to be key frames, and set max bitrate to default to work
      // around a FFmpeg bug with CBR mode.
      {
        {"svtav1-params"s, "keyint=-1:pred-struct=1:force-key-frames=1:mbr=0"s},
        {"preset"s, &config::video.sw.svtav1_preset},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options

#ifdef ENABLE_BROKEN_AV1_ENCODER
           // Due to bugs preventing on-demand IDR frames from working and very poor
           // real-time encoding performance, we do not enable libsvtav1 by default.
           // It is only suitable for testing AV1 until the IDR frame issue is fixed.
      "libsvtav1"s,
#else
      {},
#endif
    },
    {
      // x265's Info SEI is so long that it causes the IDR picture data to be
      // kicked to the 2nd packet in the frame, breaking Moonlight's parsing logic.
      // It also looks like gop_size isn't passed on to x265, so we have to set
      // 'keyint=-1' in the parameters ourselves.
      {
        {"forced-idr"s, 1},
        {"x265-params"s, "info=0:keyint=-1"s},
        {"preset"s, &config::video.sw.sw_preset},
        {"tune"s, &config::video.sw.sw_tune},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "libx265"s,
    },
    {
      // Common options
      {
        {"preset"s, &config::video.sw.sw_preset},
        {"tune"s, &config::video.sw.sw_tune},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "libx264"s,
    },
    H264_ONLY | PARALLEL_ENCODING | ALWAYS_REPROBE | YUV444_SUPPORT
  };

  encoder_t vaapi {
    "vaapi"sv,
    std::make_unique<encoder_platform_formats_avcodec>(
      AV_HWDEVICE_TYPE_VAAPI,
      AV_HWDEVICE_TYPE_NONE,
      AV_PIX_FMT_VAAPI,
      AV_PIX_FMT_NV12,
      AV_PIX_FMT_P010,
      AV_PIX_FMT_NONE,
      AV_PIX_FMT_NONE,
      vaapi_init_avcodec_hardware_input_buffer
    ),
    {
      // Common options
      {
        {"async_depth"s, 1},
        {"idr_interval"s, std::numeric_limits<int>::max()},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "av1_vaapi"s,
    },
    {
      // Common options
      {
        {"async_depth"s, 1},
        {"sei"s, 0},
        {"idr_interval"s, std::numeric_limits<int>::max()},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "hevc_vaapi"s,
    },
    {
      // Common options
      {
        {"async_depth"s, 1},
        {"sei"s, 0},
        {"idr_interval"s, std::numeric_limits<int>::max()},
      },
      {},  // SDR-specific options
      {},  // HDR-specific options
      {},  // YUV444 SDR-specific options
      {},  // YUV444 HDR-specific options
      {},  // Fallback options
      "h264_vaapi"s,
    },
    PARALLEL_ENCODING
  };


  using vulkan_uuid_t = std::array<uint8_t, VK_UUID_SIZE>;

  struct vulkan_adapter_t {
    std::string selector;
    std::optional<vulkan_uuid_t> uuid;
    std::string name;
    VkDriverId driver {};
    VkPhysicalDeviceType type {};
    VkDeviceSize local_memory {};
  };

  static std::vector<vulkan_adapter_t> vulkan_adapters() {
    auto loader = dyn::handle({"libvulkan.so.1"});
    if (!loader) {
      return {};
    }
    auto close_loader = util::fail_guard([&]() {
      dlclose(loader);
    });
    auto get_proc = reinterpret_cast<PFN_vkGetInstanceProcAddr>(dlsym(loader, "vkGetInstanceProcAddr"));
    if (!get_proc) {
      return {};
    }
    auto create_instance = reinterpret_cast<PFN_vkCreateInstance>(get_proc(nullptr, "vkCreateInstance"));
    VkApplicationInfo application {};
    application.sType = VK_STRUCTURE_TYPE_APPLICATION_INFO;
    application.apiVersion = VK_API_VERSION_1_3;
    VkInstanceCreateInfo create_info {};
    create_info.sType = VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO;
    create_info.pApplicationInfo = &application;
    VkInstance instance {};
    if (!create_instance || create_instance(&create_info, nullptr, &instance) != VK_SUCCESS) {
      return {};
    }
    auto destroy = reinterpret_cast<PFN_vkDestroyInstance>(get_proc(instance, "vkDestroyInstance"));
    auto destroy_instance = util::fail_guard([&]() {
      destroy(instance, nullptr);
    });
    auto enumerate = reinterpret_cast<PFN_vkEnumeratePhysicalDevices>(get_proc(instance, "vkEnumeratePhysicalDevices"));
    auto properties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(get_proc(instance, "vkGetPhysicalDeviceProperties2"));
    auto memory_properties = reinterpret_cast<PFN_vkGetPhysicalDeviceMemoryProperties>(get_proc(instance, "vkGetPhysicalDeviceMemoryProperties"));
    auto queue_families = reinterpret_cast<PFN_vkGetPhysicalDeviceQueueFamilyProperties>(get_proc(instance, "vkGetPhysicalDeviceQueueFamilyProperties"));
    if (!enumerate || !properties || !memory_properties || !queue_families) {
      return {};
    }

    uint32_t count = 0;
    if (enumerate(instance, &count, nullptr) != VK_SUCCESS || count == 0) {
      return {};
    }
    std::vector<VkPhysicalDevice> devices(count);
    if (enumerate(instance, &count, devices.data()) != VK_SUCCESS) {
      return {};
    }
    std::vector<vulkan_adapter_t> adapters;
    for (uint32_t index = 0; index < count; ++index) {
      const auto physical_device = devices[index];
      uint32_t queue_count = 0;
      queue_families(physical_device, &queue_count, nullptr);
      std::vector<VkQueueFamilyProperties> queues(queue_count);
      queue_families(physical_device, &queue_count, queues.data());
      queues.resize(queue_count);
      if (std::ranges::none_of(queues, [](const auto &queue) {
            return queue.queueCount > 0 && (queue.queueFlags & VK_QUEUE_VIDEO_ENCODE_BIT_KHR) != 0;
          })) {
        continue;
      }

      VkPhysicalDeviceDriverProperties driver {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
      VkPhysicalDeviceIDProperties id {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES, &driver};
      VkPhysicalDeviceProperties2 device {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &id};
      properties(physical_device, &device);

      VkPhysicalDeviceMemoryProperties memory {};
      memory_properties(physical_device, &memory);
      VkDeviceSize local_memory = 0;
      for (uint32_t heap = 0; heap < memory.memoryHeapCount; ++heap) {
        if (memory.memoryHeaps[heap].flags & VK_MEMORY_HEAP_DEVICE_LOCAL_BIT) {
          local_memory += memory.memoryHeaps[heap].size;
        }
      }

      vulkan_uuid_t uuid;
      std::ranges::copy(id.deviceUUID, uuid.begin());
      adapters.push_back({std::to_string(index), uuid, device.properties.deviceName, driver.driverID,
                          device.properties.deviceType, local_memory});
    }
    return adapters;
  }

  // Updated by the encoder probe while no clients are streaming.
  static vulkan_adapter_t selected_vulkan_adapter;

  static bool supports_vulkan_hdr_input(AVPixelFormat format) {
    return format == AV_PIX_FMT_X2RGB10LE || format == AV_PIX_FMT_X2BGR10LE;
  }

  static VkPhysicalDeviceProperties vulkan_device_properties(const AVHWDeviceContext &device, VkPhysicalDeviceIDProperties *id = nullptr) {
    const auto *vk = static_cast<const AVVulkanDeviceContext *>(device.hwctx);
    auto get_properties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(vk->get_proc_addr(vk->inst, "vkGetPhysicalDeviceProperties2"));
    VkPhysicalDeviceProperties2 properties {};
    properties.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2;
    properties.pNext = id;
    get_properties(vk->phys_dev, &properties);
    return properties.properties;
  }

  static util::Either<avcodec_buffer_t, int> vulkan_init_device(platf::avcodec_encode_device_t *encode_device) {
    avcodec_buffer_t device;
    const auto &adapter = selected_vulkan_adapter.selector;
    if (adapter.empty()) {
      return AVERROR(ENODEV);
    }

    AVDictionary *options = nullptr;
    if (encode_device->vulkan_dma_buf_input && !encode_device->vulkan_external_queue) {
      av_dict_set(&options, "device_extensions", VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME, 0);
    }
    const auto free_options = util::fail_guard([&] { av_dict_free(&options); });
    int result;
    if (adapter.starts_with("/dev/dri/")) {
      avcodec_buffer_t drm;
      result = av_hwdevice_ctx_create(&drm, AV_HWDEVICE_TYPE_DRM, adapter.c_str(), nullptr, 0);
      if (result >= 0) {
        result = av_hwdevice_ctx_create_derived_opts(&device, AV_HWDEVICE_TYPE_VULKAN, drm.get(), options, 0);
      }
    } else {
      result = av_hwdevice_ctx_create(&device, AV_HWDEVICE_TYPE_VULKAN, adapter.c_str(), options, 0);
    }

    if (result < 0) {
      char message[AV_ERROR_MAX_STRING_SIZE] {};
      BOOST_LOG(error) << "Couldn't open the Vulkan Video device: "sv << av_make_error_string(message, sizeof(message), result);
      return result;
    }
    // Verify the actual device in case enumeration order changes between instances.
    const auto *hw_device = reinterpret_cast<const AVHWDeviceContext *>(device->data);
    VkPhysicalDeviceIDProperties id {};
    id.sType = VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_ID_PROPERTIES;
    const auto properties = vulkan_device_properties(*hw_device, &id);
    if (const auto &expected = selected_vulkan_adapter.uuid; expected && !std::ranges::equal(*expected, id.deviceUUID)) {
      BOOST_LOG(error) << "Vulkan device order changed while opening adapter ["sv << adapter << "]."sv;
      return AVERROR(ENODEV);
    }
    BOOST_LOG(debug) << "Vulkan Video encoder GPU: "sv << properties.deviceName;
    return device;
  }

  std::optional<platf::vulkan::capture_options_t> vulkan_capture_options() {
    platf::avcodec_encode_device_t probe;
    auto device = vulkan_init_device(&probe);
    if (!device.has_left()) {
      return std::nullopt;
    }
    const auto *context = reinterpret_cast<const AVHWDeviceContext *>(device.left()->data);
    const auto *vk = static_cast<const AVVulkanDeviceContext *>(context->hwctx);
    const auto enumerate = reinterpret_cast<PFN_vkEnumerateDeviceExtensionProperties>(
      vk->get_proc_addr(vk->inst, "vkEnumerateDeviceExtensionProperties"));
    const auto properties = reinterpret_cast<PFN_vkGetPhysicalDeviceProperties2>(
      vk->get_proc_addr(vk->inst, "vkGetPhysicalDeviceProperties2"));
    const auto format_properties = reinterpret_cast<PFN_vkGetPhysicalDeviceFormatProperties2>(
      vk->get_proc_addr(vk->inst, "vkGetPhysicalDeviceFormatProperties2"));
    if (!enumerate || !properties || !format_properties) {
      return std::nullopt;
    }
    std::uint32_t count {};
    if (enumerate(vk->phys_dev, nullptr, &count, nullptr) != VK_SUCCESS) {
      return std::nullopt;
    }
    std::vector<VkExtensionProperties> extensions(count);
    if (enumerate(vk->phys_dev, nullptr, &count, extensions.data()) != VK_SUCCESS) {
      return std::nullopt;
    }
    const auto supports = [&](std::string_view name) {
      return std::ranges::any_of(extensions, [&](const auto &extension) { return name == extension.extensionName; });
    };
    if (!supports(VK_EXT_IMAGE_DRM_FORMAT_MODIFIER_EXTENSION_NAME) ||
        !supports(VK_EXT_EXTERNAL_MEMORY_DMA_BUF_EXTENSION_NAME)) {
      return std::nullopt;
    }

    VkPhysicalDeviceDrmPropertiesEXT drm {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRM_PROPERTIES_EXT};
    VkPhysicalDevicePCIBusInfoPropertiesEXT pci {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PCI_BUS_INFO_PROPERTIES_EXT};
    const bool has_pci = supports(VK_EXT_PCI_BUS_INFO_EXTENSION_NAME);
    VkPhysicalDeviceDriverProperties driver {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
    if (supports(VK_EXT_PHYSICAL_DEVICE_DRM_EXTENSION_NAME)) {
      driver.pNext = &drm;
      if (has_pci) drm.pNext = &pci;
    } else if (has_pci) {
      driver.pNext = &pci;
    }
    VkPhysicalDeviceProperties2 gpu {VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &driver};
    properties(vk->phys_dev, &gpu);
    const bool foreign = supports(VK_EXT_QUEUE_FAMILY_FOREIGN_EXTENSION_NAME);
    if ((!drm.hasRender && !has_pci) || (!foreign && driver.driverID != VK_DRIVER_ID_NVIDIA_PROPRIETARY)) {
      return std::nullopt;
    }

    VkDrmFormatModifierPropertiesListEXT list {VK_STRUCTURE_TYPE_DRM_FORMAT_MODIFIER_PROPERTIES_LIST_EXT};
    VkFormatProperties2 format {VK_STRUCTURE_TYPE_FORMAT_PROPERTIES_2, &list};
    format_properties(vk->phys_dev, VK_FORMAT_B8G8R8A8_UNORM, &format);
    const auto capacity = list.drmFormatModifierCount;
    std::vector<VkDrmFormatModifierPropertiesEXT> modifiers(capacity);
    list.pDrmFormatModifierProperties = modifiers.data();
    format_properties(vk->phys_dev, VK_FORMAT_B8G8R8A8_UNORM, &format);
    platf::vulkan::capture_options_t options;
    options.sync = foreign ? platf::vulkan::capture_sync_t::leased_foreign : platf::vulkan::capture_sync_t::leased_external;
    if (drm.hasRender) {
      options.render_node = "/dev/dri/renderD" + std::to_string(drm.renderMinor);
    } else {
      char node[80] {};
      std::snprintf(node, sizeof(node), "/dev/dri/by-path/pci-%04x:%02x:%02x.%x-render",
                    pci.pciDomain, pci.pciBus, pci.pciDevice, pci.pciFunction);
      options.render_node = node;
    }
    for (std::uint32_t i = 0; i < std::min(capacity, list.drmFormatModifierCount); ++i) {
      const auto &modifier = modifiers[i];
      if (modifier.drmFormatModifier != DRM_FORMAT_MOD_INVALID && modifier.drmFormatModifierPlaneCount <= 4 &&
          (modifier.drmFormatModifierTilingFeatures & VK_FORMAT_FEATURE_SAMPLED_IMAGE_BIT)) {
        options.modifiers.push_back(modifier.drmFormatModifier);
      }
    }
    if (options.modifiers.empty()) {
      return std::nullopt;
    }
    return options;
  }

  // With the stream bitrate set, FFmpeg prefers VBR when the driver supports it.
  static const std::vector<encoder_t::option_t> vulkan_stream_options {
    {"async_depth"s, 1}, {"idr_interval"s, 0},
    {"usage"s, "stream"s}, {"content"s, "rendered"s}
  };
  static constexpr std::array vulkan_tuning {"ull", "ll", "default"};

  // The encoder probe decides which profiles the linked FFmpeg and device can run.
  static encoder_t vulkan {
    "vulkan"sv,
    std::make_unique<encoder_platform_formats_avcodec>(
      AV_HWDEVICE_TYPE_VULKAN, AV_HWDEVICE_TYPE_NONE, AV_PIX_FMT_VULKAN,
      AV_PIX_FMT_NV12, AV_PIX_FMT_P010, AV_PIX_FMT_NONE, AV_PIX_FMT_NONE,
      vulkan_init_device
    ),
    {vulkan_stream_options, {}, {}, {}, {}, {}, "av1_vulkan"s},
    {vulkan_stream_options, {}, {}, {}, {}, {}, "hevc_vulkan"s},
    {vulkan_stream_options, {}, {}, {}, {}, {}, "h264_vulkan"s},
    // FFmpeg derives the HEVC picture order count width from the GOP size.
    PARALLEL_ENCODING | SINGLE_SLICE_ONLY | LIMITED_GOP_SIZE
  };

  static const std::vector<encoder_t *> encoders {
    &nvenc,
    &vaapi,
    &software
  };

  static encoder_t *chosen_encoder;
  static bool chosen_encoder_preferred_vulkan = false;
  int active_hevc_mode;
  int active_av1_mode;

  // Last encoder probe result, for the diagnostics endpoint. Written at the end
  // of probe_encoders(); read via get_encoder_status() under its own mutex.
  static std::mutex encoder_status_mutex;
  static encoder_status_t encoder_status_state;

  encoder_status_t get_encoder_status() {
    std::lock_guard lg {encoder_status_mutex};
    return encoder_status_state;
  }

  static std::string_view hdr10plus_status([[maybe_unused]] int active_mode) {
#if defined(__linux__) && defined(HERMES_BUILD_VAAPI)
    if (!config::video.hevc_hdr10plus) {
      return "disabled";
    }
    if (config::video.virtual_display_backend != "hermes_kms") {
      return "capture_backend";
    }
    const auto status = get_encoder_status();
    if (!status.probed || status.encoder.empty()) {
      return "encoder_unverified";
    }
    if (active_mode != 3 || status.encoder != "vaapi") {
      return "encoder";
    }
    return "available";
#else
    return "unsupported_build";
#endif
  }

  std::string_view hevc_hdr10plus_status() {
    return hdr10plus_status(active_hevc_mode);
  }

  std::string_view av1_hdr10plus_status() {
    return hdr10plus_status(active_av1_mode);
  }

  // Live per-frame pipeline metrics. Accumulated over a window and averaged so
  // the diagnostics endpoint can show where per-frame time goes.
  static std::mutex pipeline_metrics_mutex;
  struct pipeline_metrics_accum_t {
    double encode_ms_sum = 0.0;
    double capture_to_encode_ms_sum = 0.0;
    uint64_t window_frames = 0;  ///< Frames in the current averaging window.
    uint64_t window_bytes = 0;  ///< Encoded bytes in the current window.
    uint64_t frames_encoded = 0;  ///< Total this session.
    uint64_t frames_dropped = 0;
    int width = 0;  ///< Active stream resolution, set at session start.
    int height = 0;
    std::chrono::steady_clock::time_point window_start = std::chrono::steady_clock::now();
    pipeline_metrics_t published;  ///< Last computed averages.
  };
  static pipeline_metrics_accum_t pipeline_metrics_state;

  void metrics_record_frame(double encode_ms, double capture_to_encode_ms, size_t packet_bytes) {
    std::lock_guard lg {pipeline_metrics_mutex};
    auto &s = pipeline_metrics_state;
    s.encode_ms_sum += encode_ms;
    s.capture_to_encode_ms_sum += capture_to_encode_ms;
    s.window_bytes += packet_bytes;
    s.window_frames++;
    s.frames_encoded++;

    // Recompute the published averages roughly once per second.
    const auto now = std::chrono::steady_clock::now();
    const auto elapsed = std::chrono::duration<double>(now - s.window_start).count();
    if (elapsed >= 1.0 && s.window_frames > 0) {
      s.published.valid = true;
      s.published.encode_ms = s.encode_ms_sum / s.window_frames;
      s.published.capture_to_encode_ms = s.capture_to_encode_ms_sum / s.window_frames;
      s.published.fps = s.window_frames / elapsed;
      s.published.bitrate_kbps = (s.window_bytes * 8.0 / 1000.0) / elapsed;
      s.published.frames_encoded = s.frames_encoded;
      s.published.frames_dropped = s.frames_dropped;
      s.published.width = s.width;
      s.published.height = s.height;
      s.encode_ms_sum = 0.0;
      s.capture_to_encode_ms_sum = 0.0;
      s.window_bytes = 0;
      s.window_frames = 0;
      s.window_start = now;
    }
  }

  void metrics_record_drop() {
    std::lock_guard lg {pipeline_metrics_mutex};
    pipeline_metrics_state.frames_dropped++;
    pipeline_metrics_state.published.frames_dropped = pipeline_metrics_state.frames_dropped;
  }

  void metrics_reset() {
    std::lock_guard lg {pipeline_metrics_mutex};
    pipeline_metrics_state = pipeline_metrics_accum_t {};
  }

  void metrics_set_resolution(int width, int height) {
    std::lock_guard lg {pipeline_metrics_mutex};
    auto &s = pipeline_metrics_state;
    s.width = width;
    s.height = height;
    // Publish immediately so diagnostics can report the resolution even before
    // the first averaging window completes.
    s.published.width = width;
    s.published.height = height;
  }

  pipeline_metrics_t get_pipeline_metrics() {
    std::lock_guard lg {pipeline_metrics_mutex};
    return pipeline_metrics_state.published;
  }
  namespace {
    /// vaapi_intra_refresh: rolling intra refresh, when FFmpeg and the driver can do it.
    bool vaapi_intra_refresh_requested() {
      return config::video.vaapi.intra_refresh;
    }

    /// A session opened during the current encoder probe had intra refresh.
    bool probe_saw_intra_refresh = false;
  }  // namespace

  bool last_encoder_probe_supported_ref_frames_invalidation = false;
  std::array<bool, 3> last_encoder_probe_supported_yuv444_for_codec = {
    true,
    true,
    true
  };

  // Scoped to encoder probes that use a synthetic image.
  bool probe_without_display = false;

  void reset_display(std::shared_ptr<platf::display_t> &disp, const platf::mem_type_e &type, const std::string &display_name, const config_t &config, platf::display_refusal_t *refusal = nullptr, const std::function<bool()> &keep_trying = {}) {
    if (probe_without_display && config.encoder_probe) {
      disp = platf::encoder_probe_display(type, config);
      return;
    }
    // We try this twice, in case we still get an error on reinitialization
    for (int x = 0; x < 2; ++x) {
      disp.reset();
      if (refusal) {
        refusal->begin_attempt();
      }
      disp = platf::display(type, display_name, config, refusal);
      if (disp) {
        if (refusal && refusal->lasting()) {
          BOOST_LOG(info) << "The display can be streamed again."sv;
        }
        break;
      }
      if (refusal && refusal->report()) {
        BOOST_LOG(error) << refusal->reason() << " The client's picture stands still until this changes; Hermes keeps trying."sv;
      }

      // The capture code depends on us to sleep between failures
      if (!platf::pause_between_attempts(refusal ? refusal->delay() : platf::display_refusal_t::NOT_READY_DELAY, keep_trying)) {
        return;
      }
    }
  }

  /**
   * @brief Update the list of display names before or during a stream.
   * @details This will attempt to keep `current_display_index` pointing at the same display.
   * @param dev_type The encoder device type used for display lookup.
   * @param display_names The list of display names to repopulate.
   * @param current_display_index The current display index or -1 if not yet known.
   * @return False when enumeration found no displays and the previous list was kept.
   */
  bool refresh_displays(platf::mem_type_e dev_type, std::vector<std::string> &display_names, int &current_display_index, std::string &preferred_display_name) {
    // It is possible that the output name may be empty even if it wasn't before (device disconnected) or vice-versa
    const auto output_name { display_device::map_output_name(config::video.output_name) };
    std::string current_display_name = preferred_display_name;

    // If we have a current display index, let's start with that
    if (current_display_name.empty() && current_display_index >= 0 && current_display_index < display_names.size()) {
      current_display_name = display_names.at(current_display_index);
    }

    // Refresh the display names
    auto old_display_names = std::move(display_names);
    display_names = platf::display_names(dev_type);

    // If we now have no displays, let's put the old display array back and fail
    if (display_names.empty() && !old_display_names.empty()) {
      BOOST_LOG(error) << "No displays were found after reenumeration!"sv;
      display_names = std::move(old_display_names);
      return false;
    } else if (display_names.empty()) {
      display_names.emplace_back(output_name);
    }

    // We now have a new display name list, so reset the index back to 0
    current_display_index = 0;

    if (current_display_name.empty()) {
      current_display_name = display_device::map_output_name(config::video.output_name);
    }

    // If we had a name previously, let's try to find it in the new list
    if (!current_display_name.empty()) {
      for (int x = 0; x < display_names.size(); ++x) {
        if (display_names[x] == current_display_name) {
          current_display_index = x;
          return true;
        }
      }

      // The old display was removed, so we'll start back at the first display again
      BOOST_LOG(warning) << "Previous active display ["sv << current_display_name << "] is no longer present"sv;
    } else {
      for (int x = 0; x < display_names.size(); ++x) {
        if (display_names[x] == output_name) {
          current_display_index = x;
          return true;
        }
      }
    }
    return true;
  }

  /**
   * @brief Give a display that vanished during a stream a moment to come back.
   * @details Monitors can drop off the link and return a few seconds later: a
   * DisplayPort monitor coming out of deep sleep may fail its first link
   * training and reconnect. Falling back to the first display at once would
   * move the stream to another screen. Only runs once @p name has actually
   * gone missing, so a display that stays costs nothing.
   * @param listed What the caller's refresh_displays() returned. False means
   * enumeration found nothing and @p display_names is the stale list, so a
   * name in it does not mean the display is still there.
   * @param keep_waiting Returns false once nobody needs the display any more,
   * or the user has picked another display.
   */
  void wait_for_display(platf::mem_type_e dev_type, std::vector<std::string> &display_names, int &display_p, const std::string &name, bool listed, const std::function<bool()> &keep_waiting) {
    const auto present = [&]() {
      return display_p >= 0 && display_p < (int) display_names.size() && display_names[display_p] == name;
    };
    if (name.empty() || (listed && present())) {
      return;
    }

    BOOST_LOG(info) << "Display ["sv << name << "] went away; giving it up to 10 seconds to come back."sv;
    const auto deadline = std::chrono::steady_clock::now() + 10s;
    while (keep_waiting() && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(500ms);
      std::string preferred = name;
      if (refresh_displays(dev_type, display_names, display_p, preferred) && present()) {
        BOOST_LOG(info) << "Display ["sv << name << "] is back."sv;
        return;
      }
    }
  }

  bool refresh_displays(platf::mem_type_e dev_type, std::vector<std::string> &display_names, int &current_display_index) {
    static std::string empty_str = "";
    return refresh_displays(dev_type, display_names, current_display_index, empty_str);
  }

  void discard_waiting_image(img_event_t::element_type &images) {
    // The encoder may take the image first: a pop without a timeout would then wait for a new
    // image, and the capture thread is the one that makes them.
    images.pop(0ms);
  }

  void captureThread(
    std::shared_ptr<safe::queue_t<capture_ctx_t>> capture_ctx_queue,
    sync_util::sync_t<std::weak_ptr<platf::display_t>> &display_wp,
    safe::signal_t &reinit_event,
    const encoder_t &encoder
  ) {
    std::vector<capture_ctx_t> capture_ctxs;

    auto fg = util::fail_guard([&]() {
      capture_ctx_queue->stop();

      // Stop all sessions listening to this thread
      for (auto &capture_ctx : capture_ctxs) {
        capture_ctx.images->stop();
      }
      for (auto &capture_ctx : capture_ctx_queue->unsafe()) {
        capture_ctx.images->stop();
      }
    });

    auto switch_display_event = mail::man->event<int>(mail::switch_display);

    // Wait for the initial capture context or a request to stop the queue
    auto initial_capture_ctx = capture_ctx_queue->pop();
    if (!initial_capture_ctx) {
      return;
    }
    capture_ctxs.emplace_back(std::move(*initial_capture_ctx));

    std::vector<std::string> display_names;
    int display_p = -1;
    std::shared_ptr<platf::display_t> disp;
    const bool session_scoped_display = !capture_ctxs.front().config.display_name.empty();
    std::string capture_display_name =
      session_scoped_display ? capture_ctxs.front().config.display_name : proc::proc.display_name;
    if (!capture_display_name.empty()) {
      disp = platf::display(encoder.platform_formats->dev_type, capture_display_name, capture_ctxs.front().config);
      if (!disp && session_scoped_display) {
        BOOST_LOG(error) << "Session-scoped capture display ["sv << capture_display_name
                         << "] is unavailable; refusing fallback to another monitor."sv;
        return;
      }
    }
    if (!disp) {
      // Get all the monitor names now, rather than at boot, to
      // get the most up-to-date list available monitors
      refresh_displays(encoder.platform_formats->dev_type, display_names, display_p);
      disp = platf::display(encoder.platform_formats->dev_type, display_names[display_p], capture_ctxs.front().config);
      if (disp) {
        capture_display_name = display_names[display_p];
        proc::proc.display_name = capture_display_name;
      } else {
        return;
      }
    }

    display_wp = disp;

    constexpr auto capture_buffer_size = 12;
    std::list<std::shared_ptr<platf::img_t>> imgs(capture_buffer_size);

    std::vector<std::optional<std::chrono::steady_clock::time_point>> imgs_used_timestamps;
    const std::chrono::seconds trim_timeot = 3s;
    auto trim_imgs = [&]() {
      // count allocated and used within current pool
      size_t allocated_count = 0;
      size_t used_count = 0;
      for (const auto &img : imgs) {
        if (img) {
          allocated_count += 1;
          if (img.use_count() > 1) {
            used_count += 1;
          }
        }
      }

      // remember the timestamp of currently used count
      const auto now = std::chrono::steady_clock::now();
      if (imgs_used_timestamps.size() <= used_count) {
        imgs_used_timestamps.resize(used_count + 1);
      }
      imgs_used_timestamps[used_count] = now;

      // decide whether to trim allocated unused above the currently used count
      // based on last used timestamp and universal timeout
      size_t trim_target = used_count;
      for (size_t i = used_count; i < imgs_used_timestamps.size(); i++) {
        if (imgs_used_timestamps[i] && now - *imgs_used_timestamps[i] < trim_timeot) {
          trim_target = i;
        }
      }

      // trim allocated unused above the newly decided trim target
      if (allocated_count > trim_target) {
        size_t to_trim = allocated_count - trim_target;
        // prioritize trimming least recently used
        for (auto it = imgs.rbegin(); it != imgs.rend(); it++) {
          auto &img = *it;
          if (img && img.use_count() == 1) {
            img.reset();
            to_trim -= 1;
            if (to_trim == 0) {
              break;
            }
          }
        }
        // forget timestamps that no longer relevant
        imgs_used_timestamps.resize(trim_target + 1);
      }
    };

    auto pull_free_image_callback = [&](std::shared_ptr<platf::img_t> &img_out) -> bool {
      img_out.reset();
      while (capture_ctx_queue->running()) {
        // pick first allocated but unused
        for (auto it = imgs.begin(); it != imgs.end(); it++) {
          if (*it && it->use_count() == 1) {
            img_out = *it;
            if (it != imgs.begin()) {
              // move image to the front of the list to prioritize its reusal
              imgs.erase(it);
              imgs.push_front(img_out);
            }
            break;
          }
        }
        // otherwise pick first unallocated
        if (!img_out) {
          for (auto it = imgs.begin(); it != imgs.end(); it++) {
            if (!*it) {
              // allocate image
              *it = disp->alloc_img();
              img_out = *it;
              if (it != imgs.begin()) {
                // move image to the front of the list to prioritize its reusal
                imgs.erase(it);
                imgs.push_front(img_out);
              }
              break;
            }
          }
        }
        if (img_out) {
          // trim allocated but unused portion of the pool based on timeouts
          trim_imgs();
          img_out->frame_timestamp.reset();
          return true;
        } else {
          // sleep and retry if image pool is full
          std::this_thread::sleep_for(1ms);
        }
      }
      return false;
    };

    // Capture takes place on this thread
    platf::adjust_thread_priority(platf::thread_priority_e::critical);

    while (capture_ctx_queue->running()) {
      bool artificial_reinit = false;

      auto push_captured_image_callback = [&](std::shared_ptr<platf::img_t> &&img, bool frame_captured) -> bool {
        KITTY_WHILE_LOOP(auto capture_ctx = std::begin(capture_ctxs), capture_ctx != std::end(capture_ctxs), {
          if (!capture_ctx->images->running()) {
            capture_ctx = capture_ctxs.erase(capture_ctx);

            continue;
          }

          if (frame_captured) {
            capture_ctx->images->raise(img);
          }

          ++capture_ctx;
        })

        if (!capture_ctx_queue->running()) {
          return false;
        }

        while (capture_ctx_queue->peek()) {
          capture_ctxs.emplace_back(std::move(*capture_ctx_queue->pop()));
        }

        if (!session_scoped_display && switch_display_event->peek()) {
          artificial_reinit = true;
          return false;
        }

        return true;
      };

      auto status = disp->capture(push_captured_image_callback, pull_free_image_callback, &display_cursor);

      if (artificial_reinit && status != platf::capture_e::error) {
        status = platf::capture_e::reinit;

        artificial_reinit = false;
      }

      switch (status) {
        case platf::capture_e::reinit:
          {
            reinit_event.raise(true);

            // Some classes of images contain references to the display --> display won't delete unless img is deleted
            for (auto &img : imgs) {
              img.reset();
            }

            // display_wp is modified in this thread only
            // Wait for the other shared_ptr's of display to be destroyed.
            // New displays will only be created in this thread.
            while (display_wp->use_count() != 1) {
              // Free images that weren't consumed by the encoders. These can reference the display and prevent
              // the ref count from reaching 1. We do this here rather than on the encoder thread to avoid race
              // conditions where the encoding loop might free a good frame after reinitializing if we capture
              // a new frame here before the encoder has finished reinitializing.
              KITTY_WHILE_LOOP(auto capture_ctx = std::begin(capture_ctxs), capture_ctx != std::end(capture_ctxs), {
                if (!capture_ctx->images->running()) {
                  capture_ctx = capture_ctxs.erase(capture_ctx);
                  continue;
                }

                discard_waiting_image(*capture_ctx->images);

                ++capture_ctx;
              });

              std::this_thread::sleep_for(20ms);
            }

            platf::display_refusal_t refusal;
            while (capture_ctx_queue->running()) {
              // Release the display before reenumerating displays, since some capture backends
              // only support a single display session per device/application.
              disp.reset();

              // Refresh display names since a display removal might have caused the reinitialization
              if (!session_scoped_display) {
                const auto listed = refresh_displays(encoder.platform_formats->dev_type, display_names, display_p, proc::proc.display_name);
                wait_for_display(encoder.platform_formats->dev_type, display_names, display_p, proc::proc.display_name, listed, [&]() {
                  // A display the user switched to ends the wait for the old one.
                  return capture_ctx_queue->running() && !switch_display_event->peek();
                });

                // Process any pending display switch with the new list of displays
                if (switch_display_event->peek()) {
                  display_p = std::clamp(*switch_display_event->pop(), 0, (int) display_names.size() - 1);
                  refusal = {};
                }
                capture_display_name = display_names[display_p];
              }

              // Clients can leave while the display is away. One that has must not decide how it is
              // opened for the others.
              if (!update_capture_clients(capture_ctxs, *capture_ctx_queue)) {
                break;
              }

              // reset_display() will sleep between retries, but not once every stream here is over,
              // the client it opens the display for has left or the user has picked another display.
              // Nothing above takes that pick for a session's own display, so there it must not end
              // the sleep.
              reset_display(disp, encoder.platform_formats->dev_type, capture_display_name, capture_ctxs.front().config, &refusal, [&]() {
                return capture_ctx_queue->running() && capture_ctxs.front().images->running() &&
                       (session_scoped_display || !switch_display_event->peek());
              });
              if (disp) {
                if (!session_scoped_display) {
                  proc::proc.display_name = capture_display_name;
                }
                break;
              }
            }
            if (!disp) {
              return;
            }

            display_wp = disp;

            reinit_event.reset();
            continue;
          }
        case platf::capture_e::error:
        case platf::capture_e::ok:
        case platf::capture_e::timeout:
        case platf::capture_e::interrupted:
          return;
        default:
          BOOST_LOG(error) << "Unrecognized capture status ["sv << (int) status << ']';
          return;
      }
    }
  }

  int encode_avcodec(int64_t frame_nr, avcodec_encode_session_t &session, safe::mail_raw_t::queue_t<packet_t> &packets, void *channel_data, std::optional<std::chrono::steady_clock::time_point> frame_timestamp) {
    auto &frame = session.device->frame;
    frame->pts = frame_nr;

    auto &ctx = session.avcodec_ctx;

    auto &sps = session.sps;
    auto &vps = session.vps;

    // Measure encode time and capture->encode latency for the metrics endpoint.
    const auto encode_start = std::chrono::steady_clock::now();
    double capture_to_encode_ms = 0.0;
    if (frame_timestamp) {
      const auto cap_to_enc = std::chrono::duration<double, std::milli>(encode_start - *frame_timestamp).count();
      capture_to_encode_ms = cap_to_enc >= 0.0 ? cap_to_enc : 0.0;
    }

    // Attach optional AMD VA-API center-focus ROI side data (skipped on IDR + 30 settle frames).
    av_frame_remove_side_data(frame, AV_FRAME_DATA_REGIONS_OF_INTEREST);
    if (ctx->pix_fmt == AV_PIX_FMT_VAAPI &&
        amd_opt::parse_focus_mode(config::video.vaapi.amd_encoder_focus) == amd_opt::focus_mode_e::centre) {
      const bool keyframe_req = (frame->flags & AV_FRAME_FLAG_KEY) != 0 || frame->pict_type == AV_PICTURE_TYPE_I;
      if (session.amd_focus_state.allow_roi(keyframe_req) && frame->width >= 64 && frame->height >= 64) {
        if (auto *sd = av_frame_new_side_data(frame, AV_FRAME_DATA_REGIONS_OF_INTEREST, sizeof(AVRegionOfInterest))) {
          const auto rect = amd_opt::centre_roi_rect(frame->width, frame->height);
          auto *roi = reinterpret_cast<AVRegionOfInterest *>(sd->data);
          roi->self_size = sizeof(AVRegionOfInterest);
          roi->top = rect.top;
          roi->bottom = rect.bottom;
          roi->left = rect.left;
          roi->right = rect.right;
          roi->qoffset = {rect.qoffset_num, rect.qoffset_den};
          if (!session.amd_focus_logged) {
            session.amd_focus_logged = true;
            BOOST_LOG(info) << "AMD VA-API encoder focus (centre ROI) active: ["sv
                            << rect.left << ',' << rect.top << " -> "sv << rect.right << ',' << rect.bottom
                            << "] qoffset="sv << rect.qoffset_num << '/' << rect.qoffset_den;
          }
        }
      }
    }

    // send the frame to the encoder
    auto ret = avcodec_send_frame(ctx.get(), frame);
    if (ret < 0) {
      char err_str[AV_ERROR_MAX_STRING_SIZE] {0};
      BOOST_LOG(error) << "Could not send a frame for encoding: "sv << av_make_error_string(err_str, AV_ERROR_MAX_STRING_SIZE, ret);

      metrics_record_drop();
      return -1;
    }
    session.frame_submitted = true;

    if (ctx->color_trc == AVCOL_TRC_SMPTE2084 &&
        (!session.device->hdr10plus.empty() || session.device->dolby_vision_scene)) {
      // Delayed packets must use the statistics of their original input frame.
      constexpr std::size_t max_pending = 64;
      if (session.dynamic_hdr_metadata_pending.size() == max_pending) {
        session.dynamic_hdr_metadata_pending.pop_front();
      }
      session.dynamic_hdr_metadata_pending.push_back({frame_nr, session.device->hdr10plus, session.device->dolby_vision_scene});
    }

    size_t packet_bytes = 0;
    auto record_frame_metrics = [&]() {
      const auto encode_ms = std::chrono::duration<double, std::milli>(
                               std::chrono::steady_clock::now() - encode_start)
                               .count();
      metrics_record_frame(encode_ms, capture_to_encode_ms, packet_bytes);
    };

    while (ret >= 0) {
      auto packet = std::make_unique<packet_raw_avcodec>();
      auto av_packet = packet.get()->av_packet;

      ret = avcodec_receive_packet(ctx.get(), av_packet);
      if (ret == AVERROR(EAGAIN) || ret == AVERROR_EOF) {
        record_frame_metrics();
        return 0;
      } else if (ret < 0) {
        return ret;
      }

      // In CBR, radeonsi pads H.264 and HEVC frames with filler data up to the
      // target bitrate: a still screen would stream at the full bitrate. The
      // decoder discards filler, so remove it before anything reads the frame.
      if ((ctx->codec_id == AV_CODEC_ID_H264 || ctx->codec_id == AV_CODEC_ID_HEVC) && av_packet->size > 0 &&
          av_packet_make_writable(av_packet) == 0) {
        const auto codec = ctx->codec_id == AV_CODEC_ID_H264 ? annexb::codec_e::h264 : annexb::codec_e::hevc;
        const auto size = static_cast<std::size_t>(av_packet->size);
        const auto stripped = annexb::strip_filler_data(av_packet->data, size, codec);
        if (stripped < size) {
          if (!session.filler_stripped) {
            BOOST_LOG(info) << "Removing the filler data the encoder pads frames with"sv;
            session.filler_stripped = true;
          }
          av_shrink_packet(av_packet, static_cast<int>(stripped));
        }
      }

      if (config::video.vaapi.amd_scene_cut_guard && av_packet->size > 0) {
        const bool is_key = (av_packet->flags & AV_PKT_FLAG_KEY) != 0;
        const int fps = ctx->framerate.den > 0 ? std::max(1, ctx->framerate.num / ctx->framerate.den) : 60;
        if (is_key) {
          session.amd_focus_state.on_keyframe();
        } else if (amd_opt::is_oversize_scene_cut(
                     static_cast<std::size_t>(av_packet->size),
                     false,
                     static_cast<std::uint64_t>(std::max<int64_t>(0, ctx->bit_rate)),
                     fps
                   )) {
          ++session.oversize_scene_cuts;
          session.amd_focus_state.on_keyframe();
          if (session.oversize_scene_cuts == 1 || (session.oversize_scene_cuts % 25) == 0) {
            BOOST_LOG(info) << "AMD scene-cut guard: oversize P-frame #"sv << session.oversize_scene_cuts
                            << " ("sv << av_packet->size << " bytes at "sv << (ctx->bit_rate / 1000)
                            << " kbps/"sv << fps << " fps); resetting ROI settle window"sv;
          }
        }
      }

      if (!session.dynamic_hdr_metadata_pending.empty() && av_packet->size > 0) {
        auto &pending = session.dynamic_hdr_metadata_pending;
        const auto match = std::ranges::find(pending, av_packet->pts, &avcodec_encode_session_t::dynamic_hdr_metadata_t::pts);
        if (match != pending.end()) {
          const auto size = static_cast<std::size_t>(av_packet->size);
          const bool dolby = match->dolby_scene.has_value();
          std::optional<std::vector<std::uint8_t>> access_unit;
          if (dolby) {
            access_unit = dolby_vision::insert_hevc(
              {av_packet->data, size}, *match->dolby_scene, session.dolby_mastering, av_packet->flags & AV_PKT_FLAG_KEY
            );
          } else if (ctx->codec_id == AV_CODEC_ID_AV1) {
            access_unit = hdr10plus::insert_av1({av_packet->data, size}, match->hdr10plus);
          } else {
            access_unit = hdr10plus::insert_hevc({av_packet->data, size}, match->hdr10plus);
          }
          pending.erase(match);
          if (access_unit && access_unit->size() <= std::numeric_limits<int>::max() &&
              av_grow_packet(av_packet, static_cast<int>(access_unit->size() - size)) == 0) {
            std::ranges::copy(*access_unit, av_packet->data);
            if (!session.dynamic_hdr_metadata_sent) {
              if (dolby) {
                BOOST_LOG(info) << "Streaming HEVC Dolby Vision Profile 8.1 with Game content metadata.";
              } else {
                BOOST_LOG(info) << "Streaming " << avcodec_get_name(ctx->codec_id)
                                << " HDR10+ with per-frame Profile A metadata.";
              }
              session.dynamic_hdr_metadata_sent = true;
            }
          }
        }
      }

      if (av_packet) {
        packet_bytes += static_cast<size_t>(av_packet->size > 0 ? av_packet->size : 0);
      }

      if (av_packet->flags & AV_PKT_FLAG_KEY) {
        BOOST_LOG(debug) << "Frame "sv << frame_nr << ": IDR Keyframe (AV_FRAME_FLAG_KEY)"sv;
      }

      if ((frame->flags & AV_FRAME_FLAG_KEY) && !(av_packet->flags & AV_PKT_FLAG_KEY)) {
        BOOST_LOG(error) << "Encoder did not produce IDR frame when requested!"sv;
      }

      if (session.inject) {
        if (session.inject == 1) {
          auto h264 = cbs::make_sps_h264(ctx.get(), av_packet);

          sps = std::move(h264.sps);
        } else {
          auto hevc = cbs::make_sps_hevc(ctx.get(), av_packet);

          sps = std::move(hevc.sps);
          vps = std::move(hevc.vps);

          session.replacements.emplace_back(
            std::string_view((char *) std::begin(vps.old), vps.old.size()),
            std::string_view((char *) std::begin(vps._new), vps._new.size())
          );
        }

        session.inject = 0;

        session.replacements.emplace_back(
          std::string_view((char *) std::begin(sps.old), sps.old.size()),
          std::string_view((char *) std::begin(sps._new), sps._new.size())
        );
      }

      if (av_packet && av_packet->pts == frame_nr) {
        packet->frame_timestamp = frame_timestamp;
      }

      if (session.intra_refresh_frames > 0) {
        if (session.next_after_invalidation && !(av_packet->flags & AV_PKT_FLAG_KEY)) {
          packet->after_ref_frame_invalidation = true;
        }
        session.next_after_invalidation = false;
      }

      packet->replacements = &session.replacements;
      packet->channel_data = channel_data;
      packets->raise(std::move(packet));
    }

    record_frame_metrics();
    return 0;
  }

  int encode_nvenc(int64_t frame_nr, nvenc_encode_session_t &session, safe::mail_raw_t::queue_t<packet_t> &packets, void *channel_data, std::optional<std::chrono::steady_clock::time_point> frame_timestamp) {
    const auto encode_start = std::chrono::steady_clock::now();
    double capture_to_encode_ms = 0.0;
    if (frame_timestamp) {
      const auto cap_to_enc = std::chrono::duration<double, std::milli>(encode_start - *frame_timestamp).count();
      capture_to_encode_ms = cap_to_enc >= 0.0 ? cap_to_enc : 0.0;
    }

    auto encoded_frame = session.encode_frame(frame_nr);
    if (encoded_frame.data.empty()) {
      BOOST_LOG(error) << "NvENC returned empty packet";
      metrics_record_drop();
      return -1;
    }

    if (frame_nr != encoded_frame.frame_index) {
      BOOST_LOG(error) << "NvENC frame index mismatch " << frame_nr << " " << encoded_frame.frame_index;
    }

    // Capture the encoded size before the buffer is moved into the packet.
    const size_t packet_bytes = encoded_frame.data.size();

    auto packet = std::make_unique<packet_raw_generic>(std::move(encoded_frame.data), encoded_frame.frame_index, encoded_frame.idr);
    packet->channel_data = channel_data;
    packet->after_ref_frame_invalidation = encoded_frame.after_ref_frame_invalidation;
    packet->frame_timestamp = frame_timestamp;
    packets->raise(std::move(packet));

    const auto encode_ms = std::chrono::duration<double, std::milli>(
                             std::chrono::steady_clock::now() - encode_start)
                             .count();
    metrics_record_frame(encode_ms, capture_to_encode_ms, packet_bytes);

    return 0;
  }

#ifdef HAVE_PYROWAVE
  /** Hand the CPU path's YUV 4:2:0 frame to the encoder, which uploads it. */
  pyrowave_result encode_pyrowave_cpu(pyrowave_encode_session_t &session, const pyrowave_rate_control &rate_control) {
    auto *frame = session.device ? session.device->frame : nullptr;
    if (!frame || !frame->data[0] || !frame->data[1] || !frame->data[2]) {
      BOOST_LOG(error) << "PyroWave encoder received an invalid YUV frame"sv;
      return PYROWAVE_ERROR_INVALID_ARGUMENT;
    }

    pyrowave_cpu_buffer input {};
    for (int plane = 0; plane < 3; ++plane) {
      const auto rows = static_cast<size_t>(plane == 0 ? frame->height : frame->height / 2);
      input.data[plane] = frame->data[plane];
      input.row_stride_in_bytes[plane] = static_cast<size_t>(frame->linesize[plane]);
      input.plane_size_in_bytes[plane] = input.row_stride_in_bytes[plane] * rows;
    }
    input.width = frame->width;
    input.height = frame->height;
    input.format = PYROWAVE_CPU_BUFFER_FORMAT_YUV420P;
    return pyrowave_encoder_encode_cpu_synchronous(session.pyrowave_encoder_handle, &input, &rate_control);
  }

  int encode_pyrowave(int64_t frame_nr, pyrowave_encode_session_t &session, safe::mail_raw_t::queue_t<packet_t> &packets, void *channel_data, std::optional<std::chrono::steady_clock::time_point> frame_timestamp) {
    const auto encode_start = std::chrono::steady_clock::now();
    double capture_to_encode_ms = 0.0;
    if (frame_timestamp) {
      const auto elapsed = std::chrono::duration<double, std::milli>(encode_start - *frame_timestamp).count();
      capture_to_encode_ms = std::max(0.0, elapsed);
    }

    const pyrowave_rate_control rate_control {session.maximum_frame_bytes};
    pyrowave_result encoded;
    // The planes' semaphore may only be released once the encode that waits
    // on it has finished, which packetization below waits for.
    auto release_planes = util::fail_guard([&session]() {
      if (session.gpu) {
        session.gpu.device->encoded();
      }
    });
    if (session.gpu) {
      pyrowave_gpu_buffers buffers {};
      const pyrowave_gpu_sync_operation *acquire = nullptr;
      const pyrowave_gpu_sync_operation *release = nullptr;
      if (!session.gpu.device->planes(buffers, acquire, release)) {
        BOOST_LOG(warning) << "PyroWave conversion is not ready; skipping this independent frame"sv;
        metrics_record_drop();
        return 0;
      }
      encoded = pyrowave_encoder_encode_gpu_synchronous(session.pyrowave_encoder_handle, acquire, release, &buffers, &rate_control);
    } else
    {
      encoded = encode_pyrowave_cpu(session, rate_control);
    }
    if (!pyrowave_succeeded(encoded, "frame encode"sv)) {
      metrics_record_drop();
      return -1;
    }

    // One packet for the whole frame: the stream layer splits it for the
    // network and protects it with FEC like any other codec's frame.
    size_t num_packets = 0;
    if (!pyrowave_succeeded(pyrowave_encoder_compute_num_packets(session.pyrowave_encoder_handle, session.maximum_frame_bytes, &num_packets), "packet count"sv) || num_packets == 0) {
      metrics_record_drop();
      return -1;
    }

    std::vector<pyrowave_packet> pyrowave_packets(num_packets);
    size_t written_packets = 0;
    if (!pyrowave_succeeded(pyrowave_encoder_packetize(session.pyrowave_encoder_handle, pyrowave_packets.data(), session.maximum_frame_bytes, &written_packets, session.bitstream.data(), session.bitstream.size()), "packetization"sv) || written_packets == 0 || written_packets > pyrowave_packets.size()) {
      metrics_record_drop();
      return -1;
    }

    const auto &last_packet = pyrowave_packets[written_packets - 1];
    const size_t encoded_size = last_packet.offset + last_packet.size;
    if (encoded_size == 0 || encoded_size > session.bitstream.size()) {
      BOOST_LOG(error) << "PyroWave returned an invalid encoded frame size"sv;
      metrics_record_drop();
      return -1;
    }

    pyrowave_ten_bit::tag_frame({session.bitstream.data(), encoded_size}, session.colour_tag);

    // Every PyroWave frame is intra, so every frame is a key frame.
    auto packet = std::make_unique<packet_raw_generic>(
      std::vector<uint8_t>(session.bitstream.begin(), session.bitstream.begin() + static_cast<std::ptrdiff_t>(encoded_size)),
      frame_nr,
      true
    );
    packet->channel_data = channel_data;
    packet->frame_timestamp = frame_timestamp;
    packets->raise(std::move(packet));

    const auto encode_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - encode_start).count();
    metrics_record_frame(encode_ms, capture_to_encode_ms, encoded_size);
    return 0;
  }
#endif

  int encode(int64_t frame_nr, encode_session_t &session, safe::mail_raw_t::queue_t<packet_t> &packets, void *channel_data, std::optional<std::chrono::steady_clock::time_point> frame_timestamp) {
    if (auto avcodec_session = dynamic_cast<avcodec_encode_session_t *>(&session)) {
      return encode_avcodec(frame_nr, *avcodec_session, packets, channel_data, frame_timestamp);
    } else if (auto nvenc_session = dynamic_cast<nvenc_encode_session_t *>(&session)) {
      return encode_nvenc(frame_nr, *nvenc_session, packets, channel_data, frame_timestamp);
#ifdef HAVE_PYROWAVE
    } else if (auto pyrowave_session = dynamic_cast<pyrowave_encode_session_t *>(&session)) {
      return encode_pyrowave(frame_nr, *pyrowave_session, packets, channel_data, frame_timestamp);
#endif
    }

    return -1;
  }

  static void apply_game_hdr_metadata(SS_HDR_METADATA &metadata, std::uint16_t target_peak) {
    if (target_peak) {
      metadata.maxDisplayLuminance = target_peak;
      metadata.maxContentLightLevel = std::min(metadata.maxContentLightLevel, target_peak);
      metadata.maxFrameAverageLightLevel = std::min(metadata.maxFrameAverageLightLevel, target_peak);
      metadata.maxFullFrameLuminance = std::min(metadata.maxFullFrameLuminance, target_peak);
    }
  }

  static hdr_info_t prepare_hdr_info(platf::display_t &display, platf::encode_device_t &device, const config_t &config) {
    auto hdr_info = std::make_unique<hdr_info_raw_t>(false);
    if (!colorspace_is_hdr(device.colorspace)) {
      return hdr_info;
    }
    if (!display.get_hdr_metadata(hdr_info->metadata)) {
      BOOST_LOG(error) << "Couldn't get display hdr metadata when colorspace selection indicates it should have one";
      return hdr_info;
    }
    hdr_info->enabled = true;
    const auto target = config.game_hdr_peak_nits;
    const auto source = std::max(hdr_info->metadata.maxDisplayLuminance, hdr_info->metadata.maxContentLightLevel);
    // Match the HDR metadata sent in the bitstream. Tone mapping still uses
    // the display's reported values to decide whether a source peak is known.
    apply_mastering_peak_fallback(hdr_info->metadata);
    if (!target) {
      return hdr_info;
    }
    if (source == 0 || source > 10000) {
      BOOST_LOG(info) << "Game HDR tone mapping needs a valid source peak";
    } else if (source <= target) {
      BOOST_LOG(info) << "Game HDR source peak " << source << " nits already fits the " << target << "-nit client display";
    } else if (device.enable_game_hdr_mapping(source, target)) {
      apply_game_hdr_metadata(hdr_info->metadata, device.game_hdr_output_peak_nits);
      BOOST_LOG(info) << "Applying game HDR tone mapping from " << source << " to " << target << " nits";
    } else {
      BOOST_LOG(info) << "Game HDR tone mapping requires PQ RGB10 capture with VA-API";
    }
    return hdr_info;
  }

  std::unique_ptr<avcodec_encode_session_t> make_avcodec_encode_session(
    platf::display_t *disp,
    const encoder_t &encoder,
    const config_t &config,
    int width,
    int height,
    std::unique_ptr<platf::avcodec_encode_device_t> encode_device
  ) {
    auto platform_formats = dynamic_cast<const encoder_platform_formats_avcodec *>(encoder.platform_formats.get());
    if (!platform_formats) {
      return nullptr;
    }

    const bool hardware = platform_formats->avcodec_base_dev_type != AV_HWDEVICE_TYPE_NONE;
    const bool vulkan_encoder = platform_formats->avcodec_dev_pix_fmt == AV_PIX_FMT_VULKAN;

    auto &video_format = encoder.codec_from_config(config);
    if (!video_format[encoder_t::PASSED] || !disp->is_codec_supported(video_format.name, config)) {
      BOOST_LOG(error) << encoder.name << ": "sv << video_format.name << " mode not supported"sv;
      return nullptr;
    }

    if (config.dynamicRange && !video_format[encoder_t::DYNAMIC_RANGE]) {
      BOOST_LOG(error) << video_format.name << ": dynamic range not supported"sv;
      return nullptr;
    }

    if (config.chromaSamplingType == 1 && !video_format[encoder_t::YUV444]) {
      BOOST_LOG(error) << video_format.name << ": YUV 4:4:4 not supported"sv;
      return nullptr;
    }

    auto codec = avcodec_find_encoder_by_name(video_format.name.c_str());
    if (!codec) {
      BOOST_LOG(error) << "Couldn't open ["sv << video_format.name << ']';

      return nullptr;
    }

    auto colorspace = encode_device->colorspace;
    if (vulkan_encoder && !config.encoder_probe) {
      if (!encode_device->vulkan_dma_buf_input) {
        BOOST_LOG(error) << "Live Vulkan Video requires a supported GPU DMA-BUF input."sv;
        return nullptr;
      }
      if (colorspace_is_hdr(colorspace) && !supports_vulkan_hdr_input(encode_device->host_input_format)) {
        BOOST_LOG(error) << "Vulkan Video HDR requires an active 10-bit PQ Hermes-KMS scanout."sv;
        return nullptr;
      }
    }
    auto sw_fmt = (colorspace.bit_depth == 8 && config.chromaSamplingType == 0)  ? platform_formats->avcodec_pix_fmt_8bit :
                  (colorspace.bit_depth == 8 && config.chromaSamplingType == 1)  ? platform_formats->avcodec_pix_fmt_yuv444_8bit :
                  (colorspace.bit_depth == 10 && config.chromaSamplingType == 0) ? platform_formats->avcodec_pix_fmt_10bit :
                  (colorspace.bit_depth == 10 && config.chromaSamplingType == 1) ? platform_formats->avcodec_pix_fmt_yuv444_10bit :
                                                                                   AV_PIX_FMT_NONE;

    const auto attempts = vulkan_encoder ? vulkan_tuning.size() : (video_format.fallback_options.empty() ? 1u : 2u);
    avcodec_ctx_t ctx;
    for (std::size_t attempt = 0; attempt < attempts; ++attempt) {
      ctx.reset(avcodec_alloc_context3(codec));
      if (!ctx) {
        return nullptr;
      }
      ctx->width = config.width;
      ctx->height = config.height;
      if (vulkan_encoder && ((ctx->width & 1) || (ctx->height & 1))) {
        BOOST_LOG(error) << "Vulkan Video requires even dimensions for 4:2:0 encoding."sv;
        return nullptr;
      }
      ctx->time_base = AVRational {1, config.framerate};
      ctx->framerate = AVRational {config.framerate, 1};

      switch (config.videoFormat) {
        case 0:
          // 10-bit h264 encoding is not supported by our streaming protocol
          assert(!config.dynamicRange);
          ctx->profile = (config.chromaSamplingType == 1) ? AV_PROFILE_H264_HIGH_444_PREDICTIVE : AV_PROFILE_H264_HIGH;
          break;

        case 1:
          if (config.chromaSamplingType == 1) {
            // HEVC uses the same RExt profile for both 8 and 10 bit YUV 4:4:4 encoding
            ctx->profile = AV_PROFILE_HEVC_REXT;
          } else {
            ctx->profile = config.dynamicRange ? AV_PROFILE_HEVC_MAIN_10 : AV_PROFILE_HEVC_MAIN;
          }
          break;

        case 2:
          // AV1 supports both 8 and 10 bit encoding with the same Main profile
          // but YUV 4:4:4 sampling requires High profile
          ctx->profile = (config.chromaSamplingType == 1) ? AV_PROFILE_AV1_HIGH : AV_PROFILE_AV1_MAIN;
          break;
      }

      // B-frames delay decoder output, so never use them
      ctx->max_b_frames = 0;

      // Use an infinite GOP length since I-frames are generated on demand
      ctx->gop_size = encoder.flags & LIMITED_GOP_SIZE ?
                        std::numeric_limits<std::int16_t>::max() :
                        std::numeric_limits<int>::max();

      ctx->keyint_min = std::numeric_limits<int>::max();

      // Some client decoders have limits on the number of reference frames
      if (config.numRefFrames) {
        if (video_format[encoder_t::REF_FRAMES_RESTRICT]) {
          ctx->refs = config.numRefFrames;
        } else if (encoder.name == "nvenc"sv) {
          // Applied below as dpb_size.
          BOOST_LOG(info) << "NVENC on this GPU cannot choose its reference frames; limiting its decoded picture buffer to "sv << config.numRefFrames << " instead."sv;
        } else {
          BOOST_LOG(warning) << "Client requested reference frame limit, but encoder doesn't support it!"sv;
        }
      }

      // We forcefully reset the flags to avoid clash on reuse of AVCodecContext
      ctx->flags = 0;
      ctx->flags |= AV_CODEC_FLAG_CLOSED_GOP | AV_CODEC_FLAG_LOW_DELAY;

      ctx->flags2 |= AV_CODEC_FLAG2_FAST;

      auto avcodec_colorspace = avcodec_colorspace_from_sunshine_colorspace(colorspace);

      ctx->color_range = avcodec_colorspace.range;
      ctx->color_primaries = avcodec_colorspace.primaries;
      ctx->color_trc = avcodec_colorspace.transfer_function;
      ctx->colorspace = avcodec_colorspace.matrix;

      // Used by cbs::make_sps_hevc
      ctx->sw_pix_fmt = sw_fmt;

      if (hardware) {
        avcodec_buffer_t encoding_stream_context;

        ctx->pix_fmt = platform_formats->avcodec_dev_pix_fmt;

        // Create the base hwdevice context
        auto buf_or_error = platform_formats->init_avcodec_hardware_input_buffer(encode_device.get());
        if (buf_or_error.has_right()) {
          return nullptr;
        }
        encoding_stream_context = std::move(buf_or_error.left());
        if (vulkan_encoder) {
          const auto *hw = reinterpret_cast<const AVHWDeviceContext *>(encoding_stream_context->data);
          const auto *device = static_cast<const AVVulkanDeviceContext *>(hw->hwctx);
          // The pinned FFmpeg revision can report a successful codec open after a failed queue lookup.
          if (!hermes_vulkan_has_encode_queue(device, codec->id)) {
            BOOST_LOG(warning) << "The Vulkan device has no enabled encode queue for "sv << codec->name;
            return nullptr;
          }
        }

        // If this encoder requires derivation from the base, derive the desired type
        if (platform_formats->avcodec_derived_dev_type != AV_HWDEVICE_TYPE_NONE) {
          avcodec_buffer_t derived_context;

          // Allow the hwdevice to prepare for this type of context to be derived
          if (encode_device->prepare_to_derive_context(platform_formats->avcodec_derived_dev_type)) {
            return nullptr;
          }

          auto err = av_hwdevice_ctx_create_derived(&derived_context, platform_formats->avcodec_derived_dev_type, encoding_stream_context.get(), 0);
          if (err) {
            char err_str[AV_ERROR_MAX_STRING_SIZE] {0};
            BOOST_LOG(error) << "Failed to derive device context: "sv << av_make_error_string(err_str, AV_ERROR_MAX_STRING_SIZE, err);

            return nullptr;
          }

          encoding_stream_context = std::move(derived_context);
        }

        // Initialize avcodec hardware frames
        {
          avcodec_buffer_t frame_ref {av_hwframe_ctx_alloc(encoding_stream_context.get())};

          if (!frame_ref) {
            return nullptr;
          }
          auto frame_ctx = (AVHWFramesContext *) frame_ref->data;
          frame_ctx->format = ctx->pix_fmt;
          frame_ctx->sw_format = sw_fmt;
          frame_ctx->height = ctx->height;
          frame_ctx->width = ctx->width;
          frame_ctx->initial_pool_size = 0;

          // Allow the hwdevice to modify hwframe context parameters
          encode_device->init_hwframes(frame_ctx);

          if (auto err = av_hwframe_ctx_init(frame_ref.get()); err < 0) {
            return nullptr;
          }

          ctx->hw_frames_ctx = av_buffer_ref(frame_ref.get());
        }

        ctx->slices = config.slicesPerFrame;
      } else /* software */ {
        ctx->pix_fmt = sw_fmt;

        // Clients will request for the fewest slices per frame to get the
        // most efficient encode, but we may want to provide more slices than
        // requested to ensure we have enough parallelism for good performance.
        ctx->slices = std::max(config.slicesPerFrame, config::video.min_threads);
      }

      if (encoder.flags & SINGLE_SLICE_ONLY) {
        ctx->slices = 1;
      }

      ctx->thread_type = FF_THREAD_SLICE;
      ctx->thread_count = ctx->slices;

      AVDictionary *options {nullptr};
      auto handle_option = [&options, &config](const encoder_t::option_t &option) {
        std::visit(
          util::overloaded {
            [&](int v) {
              av_dict_set_int(&options, option.name.c_str(), v, 0);
            },
            [&](int *v) {
              av_dict_set_int(&options, option.name.c_str(), *v, 0);
            },
            [&](std::optional<int> *v) {
              if (*v) {
                av_dict_set_int(&options, option.name.c_str(), **v, 0);
              }
            },
            [&](const std::function<int()> &v) {
              av_dict_set_int(&options, option.name.c_str(), v(), 0);
            },
            [&](const std::string &v) {
              av_dict_set(&options, option.name.c_str(), v.c_str(), 0);
            },
            [&](std::string *v) {
              if (!v->empty()) {
                av_dict_set(&options, option.name.c_str(), v->c_str(), 0);
              }
            },
            [&](const std::function<const std::string(const config_t &cfg)> &v) {
              av_dict_set(&options, option.name.c_str(), v(config).c_str(), 0);
            }
          },
          option.value
        );
      };

      // Apply common options, then format-specific overrides
      for (auto &option : video_format.common_options) {
        handle_option(option);
      }
      for (auto &option : (config.dynamicRange ? video_format.hdr_options : video_format.sdr_options)) {
        handle_option(option);
      }
      // NVENC without multiple-reference support (Pascal, such as a GTX 1060)
      // refuses ctx->refs, so the client's limit was dropped and the stream
      // used the driver's automatic picture buffer. dpb_size sets that buffer
      // (maxNumRefFramesInDPB), which also caps the references, as Sunshine's
      // own NVENC encoder does on these GPUs.
      if (encoder.name == "nvenc"sv && config.numRefFrames > 0 && !video_format[encoder_t::REF_FRAMES_RESTRICT]) {
        av_dict_set_int(&options, "dpb_size", config.numRefFrames, 0);
      }
      if (config::video.vaapi.quality >= 0 && encoder.name == "vaapi") {
        av_dict_set_int(&options, "quality", config::video.vaapi.quality, 0);
      }
      if (config.chromaSamplingType == 1) {
        for (auto &option : (config.dynamicRange ? video_format.hdr444_options : video_format.sdr444_options)) {
          handle_option(option);
        }
      }
      if (attempt > 0) {
        for (auto &option : video_format.fallback_options) {
          handle_option(option);
        }
      }

      if (vulkan_encoder) {
        av_dict_set(&options, "tune", vulkan_tuning[attempt], 0);
        if (attempt == vulkan_tuning.size() - 1) {
          av_dict_set(&options, "usage", "default", 0);
          av_dict_set(&options, "content", "default", 0);
        }
      }

      const auto bitrate = rate_control::bits_per_second(config.bitrate);
      ctx->rc_max_rate = bitrate;
      ctx->bit_rate = bitrate;

      if (encoder.flags & CBR_WITH_VBR) {
        // Ensure rc_max_bitrate != bit_rate to force VBR mode
        ctx->bit_rate--;
      } else {
        ctx->rc_min_rate = bitrate;
      }

      if (encoder.flags & RELAXED_COMPLIANCE) {
        ctx->strict_std_compliance = FF_COMPLIANCE_UNOFFICIAL;
      }

      if (!(encoder.flags & NO_RC_BUF_LIMIT)) {
        int buffer_framerate = config.framerate;
        int vbv_increase = 0;
        if (!hardware && (ctx->slices > 1 || config.videoFormat == 1)) {
          // Use a larger rc_buffer_size for software encoding when slices are enabled,
          // because libx264 can severely degrade quality if the buffer is too small.
          // libx265 encounters this issue more frequently, so always scale the
          // buffer by 1.5x for software HEVC encoding.
          buffer_framerate = static_cast<int>(std::int64_t {config.framerate} * 10 / 15);
        } else if (encoder.name == "nvenc") {
          vbv_increase = config::video.nv_legacy.vbv_percentage_increase;
        }
        ctx->rc_buffer_size = rate_control::vbv_buffer_bits<decltype(ctx->rc_buffer_size)>(
          bitrate, buffer_framerate, vbv_increase
        );
      }

      // Rolling intra refresh lets a client recover from a lost frame
      // without a key frame (see invalidate_ref_frames()). It needs an
      // FFmpeg whose VAAPI encoders have the option; others ignore it.
      if (encoder.name == "vaapi"sv && vaapi_intra_refresh_requested()) {
        av_dict_set_int(&options, "intra_refresh", std::max(1, config.framerate / 2), 0);
      } else if (vulkan_encoder && config::video.vaapi.vulkan_intra_refresh) {
        av_dict_set_int(&options, "intra_refresh", std::max(1, config.framerate / 2), 0);
      }

      // Allow the encoding device a final opportunity to set/unset or override any options
      encode_device->init_codec_options(ctx.get(), &options);

      const int open_result = avcodec_open2(ctx.get(), codec, &options);
      av_dict_free(&options);
      if (open_result < 0) {
        char err_str[AV_ERROR_MAX_STRING_SIZE] {0};

        if (attempt + 1 < attempts) {
          BOOST_LOG(info)
            << "Retrying with fallback configuration options for ["sv << video_format.name << "] after error: "sv
            << av_make_error_string(err_str, AV_ERROR_MAX_STRING_SIZE, open_result);

          continue;
        } else {
          BOOST_LOG(error)
            << "Could not open codec ["sv
            << video_format.name << "]: "sv
            << av_make_error_string(err_str, AV_ERROR_MAX_STRING_SIZE, open_result);

          return nullptr;
        }
      }

      if (vulkan_encoder && !config.encoder_probe) {
        BOOST_LOG(info) << "Vulkan Video "sv << video_format.name << " tuning: "sv << vulkan_tuning[attempt];
      }
      break;
    }

    avcodec_frame_t frame {av_frame_alloc()};
    if (!frame) {
      return nullptr;
    }
    frame->format = ctx->pix_fmt;
    frame->width = ctx->width;
    frame->height = ctx->height;
    frame->color_range = ctx->color_range;
    frame->color_primaries = ctx->color_primaries;
    frame->color_trc = ctx->color_trc;
    frame->colorspace = ctx->colorspace;
    frame->chroma_location = ctx->chroma_sample_location;

    // Attach HDR metadata to the AVFrame and reuse it for Dolby Vision Level 6.
    dolby_vision::mastering_t dolby_mastering;
    bool has_mastering_metadata = false;
    SS_HDR_METADATA hdr_metadata {};
    if (colorspace_is_hdr(colorspace)) {
      if (disp->get_hdr_metadata(hdr_metadata)) {
        if (apply_mastering_peak_fallback(hdr_metadata)) {
          BOOST_LOG(info) << "The display reports no mastering peak luminance; assuming 1000 nits.";
        }
        if (hdr_metadata.maxDisplayLuminance > 0 && hdr_metadata.maxDisplayLuminance <= 10000) {
          dolby_mastering = {
            hdr_metadata.maxDisplayLuminance,
            hdr_metadata.minDisplayLuminance,
            hdr_metadata.maxContentLightLevel,
            hdr_metadata.maxFrameAverageLightLevel
          };
        }
        apply_game_hdr_metadata(hdr_metadata, encode_device->game_hdr_output_peak_nits);
        auto mdm = av_mastering_display_metadata_create_side_data(frame.get());

        mdm->display_primaries[0][0] = av_make_q(hdr_metadata.displayPrimaries[0].x, 50000);
        mdm->display_primaries[0][1] = av_make_q(hdr_metadata.displayPrimaries[0].y, 50000);
        mdm->display_primaries[1][0] = av_make_q(hdr_metadata.displayPrimaries[1].x, 50000);
        mdm->display_primaries[1][1] = av_make_q(hdr_metadata.displayPrimaries[1].y, 50000);
        mdm->display_primaries[2][0] = av_make_q(hdr_metadata.displayPrimaries[2].x, 50000);
        mdm->display_primaries[2][1] = av_make_q(hdr_metadata.displayPrimaries[2].y, 50000);

        mdm->white_point[0] = av_make_q(hdr_metadata.whitePoint.x, 50000);
        mdm->white_point[1] = av_make_q(hdr_metadata.whitePoint.y, 50000);

        mdm->min_luminance = av_make_q(hdr_metadata.minDisplayLuminance, 10000);
        mdm->max_luminance = av_make_q(hdr_metadata.maxDisplayLuminance, 1);

        mdm->has_luminance = hdr_metadata.maxDisplayLuminance != 0 ? 1 : 0;
        mdm->has_primaries = hdr_metadata.displayPrimaries[0].x != 0 ? 1 : 0;
        has_mastering_metadata = mdm->has_luminance && mdm->has_primaries;

        if (hdr_metadata.maxContentLightLevel != 0 || hdr_metadata.maxFrameAverageLightLevel != 0) {
          auto clm = av_content_light_metadata_create_side_data(frame.get());

          clm->MaxCLL = hdr_metadata.maxContentLightLevel;
          clm->MaxFALL = hdr_metadata.maxFrameAverageLightLevel;
        }
      } else {
        BOOST_LOG(error) << "Couldn't get display hdr metadata when colorspace selection indicates it should have one";
      }
    }

    std::unique_ptr<platf::avcodec_encode_device_t> encode_device_final;

    if (!encode_device->data) {
      auto software_encode_device = std::make_unique<avcodec_software_encode_device_t>();
      const auto input_format = encode_device->host_input_format;

      software_encode_device->colorspace = colorspace;
      if (software_encode_device->init(width, height, frame.get(), sw_fmt, hardware, input_format)) {
        return nullptr;
      }
      encode_device_final = std::move(software_encode_device);
    } else {
      encode_device_final = std::move(encode_device);
    }

    if (encode_device_final->set_frame(frame.release(), ctx->hw_frames_ctx)) {
      return nullptr;
    }

    encode_device_final->apply_colorspace();
    const bool hevc_dynamic_hdr = ctx->codec_id == AV_CODEC_ID_HEVC && (config.hevc_hdr10plus || config.hevc_dolby_vision);
    const bool av1_dynamic_hdr = ctx->codec_id == AV_CODEC_ID_AV1 && config.av1_hdr10plus;
    if (!config.encoder_probe && (hevc_dynamic_hdr || av1_dynamic_hdr)) {
      // VA-API serializes the AV1 mastering display OBU from this frame's side data.
      std::string_view fallback_reason;
      if (!colorspace_is_hdr(colorspace)) {
        fallback_reason = "capture is not HDR";
      } else if (av1_dynamic_hdr && !has_mastering_metadata) {
        fallback_reason = "AV1 requires mastering display primaries and peak luminance";
        BOOST_LOG(info) << "HDR mastering display metadata: peak luminance " << hdr_metadata.maxDisplayLuminance
                        << " nits, first primary x " << hdr_metadata.displayPrimaries[0].x << "/50000.";
      } else if (av1_dynamic_hdr && (ctx->color_range != AVCOL_RANGE_MPEG || ctx->color_primaries != AVCOL_PRI_BT2020 ||
                                    ctx->colorspace != AVCOL_SPC_BT2020_NCL)) {
        fallback_reason = "AV1 requires a limited-range BT.2020 non-constant-luminance base layer";
      } else if (!encode_device_final->enable_dynamic_hdr_metadata(config.hevc_dolby_vision)) {
        fallback_reason = "the capture or encoder could not initialize per-frame HDR metadata";
      }

      if (!fallback_reason.empty()) {
        BOOST_LOG(info) << "Dynamic HDR metadata is unavailable (" << fallback_reason << "). Streaming the base video mode.";
      }
    }

    int64_t intra_refresh_frames = 0;
    if (encoder.name == "vaapi"sv && vaapi_intra_refresh_requested()) {
      // The patched encoder reads 0 back when the driver cannot do it.
      if (av_opt_get_int(ctx->priv_data, "intra_refresh", 0, &intra_refresh_frames) < 0) {
        intra_refresh_frames = 0;
      }
      if (intra_refresh_frames > 0) {
        probe_saw_intra_refresh = true;
        if (!config.encoder_probe) {
          BOOST_LOG(info) << "VAAPI rolling intra refresh: the whole picture every "sv << intra_refresh_frames
                          << " frames, so a lost frame heals without a key frame"sv;
        }
      } else if (!config.encoder_probe) {
        BOOST_LOG(warning) << "VAAPI intra refresh was requested, but this FFmpeg or driver cannot do it"sv;
      }
    }

    auto session = std::make_unique<avcodec_encode_session_t>(
      std::move(ctx),
      std::move(encode_device_final),

      // 0 ==> don't inject, 1 ==> inject for h264, 2 ==> inject for hevc
      config.videoFormat <= 1 ? (1 - (int) video_format[encoder_t::VUI_PARAMETERS]) * (1 + config.videoFormat) : 0
    );
    session->intra_refresh_frames = static_cast<int>(intra_refresh_frames);
    session->dolby_mastering = dolby_mastering;

    return session;
  }

  std::unique_ptr<nvenc_encode_session_t> make_nvenc_encode_session(const config_t &client_config, std::unique_ptr<platf::nvenc_encode_device_t> encode_device) {
    if (!encode_device->init_encoder(client_config, encode_device->colorspace)) {
      return nullptr;
    }

    return std::make_unique<nvenc_encode_session_t>(std::move(encode_device));
  }

#ifdef HAVE_PYROWAVE
  std::unique_ptr<pyrowave_encode_session_t> make_pyrowave_encode_session(
    const config_t &config,
    int width,
    int height,
    std::unique_ptr<platf::avcodec_encode_device_t> encode_device
  ) {
    if (!pyrowave_available() || config.chromaSamplingType != 0 || config.width <= 0 || config.height <= 0 || (config.width & 1) || (config.height & 1)) {
      BOOST_LOG(error) << "PyroWave requires even dimensions and YUV 4:2:0 input"sv;
      return nullptr;
    }

    auto colorspace = encode_device->colorspace;
    auto avcodec_colorspace = avcodec_colorspace_from_sunshine_colorspace(colorspace);
    avcodec_frame_t frame {av_frame_alloc()};
    if (!frame) {
      return nullptr;
    }
    frame->format = config.dynamicRange ? AV_PIX_FMT_P010 : AV_PIX_FMT_YUV420P;
    frame->width = config.width;
    frame->height = config.height;
    frame->color_range = avcodec_colorspace.range;
    frame->color_primaries = avcodec_colorspace.primaries;
    frame->color_trc = avcodec_colorspace.transfer_function;
    frame->colorspace = avcodec_colorspace.matrix;

    pyrowave_gpu_source_t gpu;
    gpu.device = dynamic_cast<pyrowave::gpu_encode_device_t *>(encode_device.get());

    std::unique_ptr<platf::avcodec_encode_device_t> conversion_device;
    if (gpu) {
      // The frame only carries the output size; the planes are the device's.
      conversion_device = std::move(encode_device);
    } else if (config.dynamicRange) {
      BOOST_LOG(error) << "PyroWave has no 10-bit conversion on the CPU"sv;
      return nullptr;
    } else if (!encode_device->data) {
      auto software_device = std::make_unique<avcodec_software_encode_device_t>();
      if (software_device->init(width, height, frame.get(), AV_PIX_FMT_YUV420P, false)) {
        return nullptr;
      }
      software_device->colorspace = colorspace;
      conversion_device = std::move(software_device);
    } else {
      // A hardware encoder's device writes into its own surfaces, which the
      // CPU path cannot read.
      BOOST_LOG(error) << "PyroWave cannot take frames from this capture's hardware encode device"sv;
      return nullptr;
    }

    if (conversion_device->set_frame(frame.release(), nullptr)) {
      return nullptr;
    }
    conversion_device->apply_colorspace();

    // The GPU path must encode on the device its planes were imported into.
    pyrowave_device pyrowave_device_handle {};
    bool owns_device = false;
    if (gpu) {
      pyrowave_device_handle = gpu.device->device();
    }
    if (!pyrowave_device_handle) {
      pyrowave_device_handle = pyrowave::open_encoder_device(config.width, config.height);
      if (!pyrowave_device_handle) {
        BOOST_LOG(error) << "No GPU can encode PyroWave at "sv << config.width << 'x' << config.height;
        return nullptr;
      }
      owns_device = true;
    }

    pyrowave_encoder_create_info encoder_info {};
    encoder_info.device = pyrowave_device_handle;
    encoder_info.width = config.width;
    encoder_info.height = config.height;
    encoder_info.chroma = PYROWAVE_CHROMA_SUBSAMPLING_420;

    pyrowave_encoder pyrowave_encoder_handle {};
    if (!pyrowave_succeeded(pyrowave_encoder_create(&encoder_info, &pyrowave_encoder_handle), "encoder creation"sv)) {
      if (owns_device) {
        pyrowave_device_destroy(pyrowave_device_handle);
      }
      return nullptr;
    }

    const size_t maximum_frame_bytes = pyrowave_frame_budget(config);
    BOOST_LOG(info) << "Creating experimental PyroWave encoder with "sv << maximum_frame_bytes
                    << " bytes per-frame budget, converting "sv << (gpu ? "on the GPU"sv : "on the CPU"sv);
    return std::make_unique<pyrowave_encode_session_t>(
      std::move(conversion_device),
      gpu,
      pyrowave_device_handle,
      owns_device,
      pyrowave_encoder_handle,
      maximum_frame_bytes,
      pyrowave_ten_bit::colour_tag(colorspace).value_or(0)
    );
  }
#endif

  std::string pixel_trace_t::summary() const {
    std::ostringstream out;
    out << gpu_frames << " frames from GPU memory, " << cpu_frames << " from CPU memory, " << unknown_frames
        << " from an unknown place, " << (software_encode ? "software encoder" : "hardware encoder") << " - "
        << (gpu_only() ? "GPU only" : "not GPU only");
    return out.str();
  }

  std::string pixel_trace_t::path() const {
    if (gpu_only()) {
      return "gpu";
    }
    if (software_encode || cpu_frames > 0) {
      return "cpu";
    }
    return "unknown";
  }

  namespace {
    // The readiness check runs its encode session on the calling thread, so
    // what that session saw is read back from here once it is gone.
    thread_local pixel_trace_t last_pixel_trace;
    thread_local bool strict_refused = false;
  }  // namespace

  encode_session_t::~encode_session_t() {
    const auto frames = pixel_trace.gpu_frames + pixel_trace.cpu_frames + pixel_trace.unknown_frames;
    if (frames > 1) {
      BOOST_LOG(info) << "Pixel path: "sv << pixel_trace.summary();
    }
    last_pixel_trace = pixel_trace;
  }

  int encode_session_t::note_frame(const platf::img_t &img) {
    pixel_trace.note(img);
    if (pixel_trace.strict && !pixel_trace.clean()) {
      if (!strict_refused) {
        BOOST_LOG(error) << "Strict GPU-only: refusing this stream ("sv
                         << (pixel_trace.software_encode ? "software encoder"sv :
                             pixel_trace.cpu_frames ? "capture copied the frame to CPU memory"sv :
                                                      "capture cannot say where the frame is held"sv)
                         << ')';
      }
      strict_refused = true;
      return -1;
    }
    return 0;
  }

  static std::unique_ptr<encode_session_t> make_encode_session_impl(platf::display_t *disp, const encoder_t &encoder, const config_t &config, int width, int height, std::unique_ptr<platf::encode_device_t> encode_device) {
#ifdef HAVE_PYROWAVE
    if (config.videoFormat == PYROWAVE_VIDEO_FORMAT) {
      auto avcodec_encode_device = boost::dynamic_pointer_cast<platf::avcodec_encode_device_t>(std::move(encode_device));
      if (!avcodec_encode_device) {
        BOOST_LOG(error) << "PyroWave requires the software capture conversion path"sv;
        return nullptr;
      }
      return make_pyrowave_encode_session(config, width, height, std::move(avcodec_encode_device));
    }
#endif
    if (dynamic_cast<platf::avcodec_encode_device_t *>(encode_device.get())) {
      auto avcodec_encode_device = boost::dynamic_pointer_cast<platf::avcodec_encode_device_t>(std::move(encode_device));
      return make_avcodec_encode_session(disp, encoder, config, width, height, std::move(avcodec_encode_device));
    } else if (dynamic_cast<platf::nvenc_encode_device_t *>(encode_device.get())) {
      auto nvenc_encode_device = boost::dynamic_pointer_cast<platf::nvenc_encode_device_t>(std::move(encode_device));
      return make_nvenc_encode_session(config, std::move(nvenc_encode_device));
    }

    return nullptr;
  }

  std::unique_ptr<encode_session_t> make_encode_session(platf::display_t *disp, const encoder_t &encoder, const config_t &config, int width, int height, std::unique_ptr<platf::encode_device_t> encode_device) {
    auto session = make_encode_session_impl(disp, encoder, config, width, height, std::move(encode_device));
    if (session) {
      session->pixel_trace.software_encode = &encoder == &software;
      // Encoder probes use stand-in frames; only real streams are held to it.
      session->pixel_trace.strict = (config::video.strict_gpu_only || config.strict_gpu_only) && !config.encoder_probe;
    }
    return session;
  }

  /**
   * @brief Encode one display until it, the session or the encoder stops.
   * @return How long it had worked when the encoder failed (zero when it could
   *         not start), or nothing when the display or session ended.
   */
  std::optional<std::chrono::steady_clock::duration> encode_run(
    int &frame_nr,  // Store progress of the frame number
    safe::mail_t mail,
    img_event_t images,
    config_t config,
    std::shared_ptr<platf::display_t> disp,
    std::unique_ptr<platf::encode_device_t> encode_device,
    safe::signal_t &reinit_event,
    const encoder_t &encoder,
    void *channel_data
  ) {
    auto session = make_encode_session(disp.get(), encoder, config, disp->width, disp->height, std::move(encode_device));
    if (!session) {
      return 0ns;
    }

    // Record the stream resolution so diagnostics can report the real output
    // dimensions (the RTSP layer already reset the counters at session start).
    metrics_set_resolution(config.width, config.height);

    // As a workaround for NVENC hangs and to generally speed up encoder reinit,
    // we will complete the encoder teardown in a separate thread if supported.
    // This will move expensive processing off the encoder thread to allow us
    // to restart encoding as soon as possible. For cases where the NVENC driver
    // hang occurs, this thread may probably never exit, but it will allow
    // streaming to continue without requiring a full restart of Sunshine.
    auto fail_guard = util::fail_guard([&encoder, &session] {
      if (encoder.flags & ASYNC_TEARDOWN) {
        std::thread encoder_teardown_thread {[session = std::move(session)]() mutable {
          BOOST_LOG(info) << "Starting async encoder teardown";
          session.reset();
          BOOST_LOG(info) << "Async encoder teardown complete";
        }};
        encoder_teardown_thread.detach();
      }
    });

    // set max frame time based on client-requested target framerate.
    double minimum_fps_target = (config::video.minimum_fps_target > 0.0) ? config::video.minimum_fps_target * 1000 : std::max(config.encodingFramerate / 5, 10000);
    const auto max_frametime = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::nanoseconds(1000ms) * 1000 / minimum_fps_target);
    const auto encode_frame_period = std::chrono::nanoseconds(1000ms) * 1000 / config.encodingFramerate;
    BOOST_LOG(info) << "Minimum FPS target set to ~"sv << (minimum_fps_target / 1000) << "fps ("sv << max_frametime << ")"sv;
    BOOST_LOG(info) << "Encoding frame period: "sv << encode_frame_period;

    auto shutdown_event = mail->event<bool>(mail::shutdown);
    auto packets = mail::man->queue<packet_t>(mail::video_packets);
    auto idr_events = mail->event<bool>(mail::idr);
    auto invalidate_ref_frames_events = mail->event<std::pair<int64_t, int64_t>>(mail::invalidate_ref_frames);

    {
      // Load a dummy image into the AVFrame to ensure we have something to encode
      // even if we timeout waiting on the first frame. This is a relatively large
      // allocation which can be freed immediately after convert(), so we do this
      // in a separate scope.
      auto dummy_img = disp->alloc_img();
      if (dummy_img) {
        dummy_img->synthetic = true;
      }
      if (!dummy_img || disp->dummy_img(dummy_img.get()) || session->convert(*dummy_img)) {
        return 0ns;
      }
    }

    encoder_run_t run;

    if (config.input_only) {
      BOOST_LOG(info) << "Input only session, video will not be captured."sv;

      // Encode the dummy img only once
      if (encode(frame_nr++, *session, packets, channel_data, std::chrono::steady_clock::now())) {
        BOOST_LOG(error) << "Could not encode dummy video packet"sv;
        return run.worked_for();
      }

      while (true) {
        if (shutdown_event->peek() || !images->running() || (reinit_event.peek())) {
          return std::nullopt;
        } else {
          std::this_thread::sleep_for(300ms);
        }
      }
    }

    using limiter_t = frame_limiter_t<std::shared_ptr<platf::img_t>>;
    limiter_t limiter {encode_frame_period};
    bool missing_frame_timestamp_warning_logged = false;

    while (true) {
      // Break out of the encoding loop if any of the following are true:
      // a) The stream is ending
      // b) Sunshine is quitting
      // c) The capture side is waiting to reinit and we've encoded at least one frame
      //
      // If we have to reinit before we have received any captured frames, we will encode
      // the blank dummy frame just to let Moonlight know that we're alive.
      if (shutdown_event->peek() || !images->running() || (reinit_event.peek() && frame_nr > 1)) {
        break;
      }

      bool requested_idr_frame = false;

      while (invalidate_ref_frames_events->peek()) {
        if (auto frames = invalidate_ref_frames_events->pop(0ms)) {
          session->invalidate_ref_frames(frames->first, frames->second);
        }
      }

      if (idr_events->peek()) {
        requested_idr_frame = true;
        idr_events->pop();
      }

      if (requested_idr_frame) {
        session->request_idr_frame();
      }

      std::optional<std::chrono::steady_clock::time_point> frame_timestamp;
      auto picture = encoder_run_t::picture_e::repeated;

      // Encode at a minimum FPS to avoid image quality issues with static content
      if (!requested_idr_frame || images->peek() || limiter.holding()) {
        const auto now = std::chrono::steady_clock::now();
        std::optional<limiter_t::frame_t> arrived;
        if (auto img = images->pop(requested_idr_frame ? 0ns : limiter.wait(now, max_frametime))) {
          if (!img->frame_timestamp && !missing_frame_timestamp_warning_logged) {
            BOOST_LOG(warning) << "Encoder received image without frame timestamp; substituting steady_clock::now()"sv;
            missing_frame_timestamp_warning_logged = true;
          }
          const auto captured = img->frame_timestamp.value_or(std::chrono::steady_clock::now());
          arrived = limiter_t::frame_t {std::move(img), captured};
        } else if (!images->running()) {
          break;
        }

        // Newest picture first, but no more of them than the client asked for
        if (auto frame = limiter.next(std::move(arrived), std::chrono::steady_clock::now(), requested_idr_frame)) {
          const int converted = session->convert(*frame->picture);
          if (converted < 0) {
            BOOST_LOG(error) << "Could not convert image"sv;
            return run.worked_for();
          }

          if (converted > 0) {
            // Not ready: encode the previous picture again, as on a timeout.
            picture = encoder_run_t::picture_e::late;
          } else {
            picture = encoder_run_t::picture_e::captured;
            frame_timestamp = frame->captured;
          }
        } else if (limiter.holding()) {
          continue;
        }
      }

      if (encode(frame_nr++, *session, packets, channel_data, frame_timestamp)) {
        BOOST_LOG(error) << "Could not encode video packet"sv;
        return run.worked_for();
      }
      run.encoded(picture);

      session->request_normal_frame();
    }

    return std::nullopt;
  }

  input::touch_port_t make_port(platf::display_t *display, const config_t &config) {
    float wd = display->width;
    float hd = display->height;

    float wt = config.width;
    float ht = config.height;

    auto scalar = std::fminf(wt / wd, ht / hd);

    auto w2 = scalar * wd;
    auto h2 = scalar * hd;

    auto offsetX = (config.width - w2) * 0.5f;
    auto offsetY = (config.height - h2) * 0.5f;

    return input::touch_port_t {
      {
        display->offset_x,
        display->offset_y,
        config.width,
        config.height,
      },
      display->env_width,
      display->env_height,
      input::direct_device_port(
        display->width,
        display->height,
        display->offset_x,
        display->offset_y,
        display->env_width,
        display->env_height,
        platf::touch_binds_to_output()
      ),
      offsetX,
      offsetY,
      1.0f / scalar,
    };
  }

#ifdef HAVE_PYROWAVE
  /** Whether @p device can carry this 10-bit PyroWave stream; logs why not. */
  static bool takes_ten_bit_pyrowave(platf::encode_device_t *device, const config_t &config, const sunshine_colorspace_t &colorspace) {
    if (!pyrowave_ten_bit::colour_tag(colorspace)) {
      BOOST_LOG(error) << "Refusing 10-bit PyroWave: it needs limited range, and Rec. 709 or HDR10 colours"sv;
      return false;
    }
    auto *gpu = dynamic_cast<pyrowave::gpu_encode_device_t *>(device);
    if (!gpu) {
      BOOST_LOG(error) << "Refusing 10-bit PyroWave: the frames of this capture cannot be converted on the GPU, and there is no 10-bit conversion on the CPU"sv;
      return false;
    }
    if (!gpu->can_encode_ten_bit(config.width, config.height)) {
      BOOST_LOG(error) << "Refusing 10-bit PyroWave: this GPU cannot encode it at "sv << config.width << 'x' << config.height;
      return false;
    }
    return true;
  }
#endif

  /**
   * An SDR client can meet a PQ capture: a physical monitor in HDR mode, or a
   * shared display that another client set to HDR. Each client has its own
   * encode device, so each gets the picture it asked for.
   */
  static void tone_map_for_sdr_client(platf::display_t &disp, platf::encode_device_t &device, const config_t &config) {
    SS_HDR_METADATA metadata {};
    const bool known = disp.get_hdr_metadata(metadata);
    const auto peak = sdr_tone_map_peak(known ? metadata.maxDisplayLuminance : 0, known ? metadata.maxContentLightLevel : 0);
    const bool converts = device.enable_sdr_tone_map(peak);
    if (config.encoder_probe) {
      return;
    }
    if (converts) {
      BOOST_LOG(info) << "Tone mapping the HDR display ("sv << peak << " nits) to SDR for this client"sv;
    } else {
      BOOST_LOG(warning) << "The display is in HDR, the client asked for SDR and this encoder cannot convert it: "
                            "colours will look washed out. "sv
                         << (config.force_sdr ? "Turn HDR off on the host's display."sv : "Turn HDR on in the client, or off on the host."sv);
    }
  }

  std::unique_ptr<platf::encode_device_t> make_encode_device(platf::display_t &disp, const encoder_t &encoder, const config_t &client_config) {
    std::unique_ptr<platf::encode_device_t> result;

    const bool display_hdr = disp.is_hdr();
    auto config = client_config;
    if (display_hdr && config.accepts_hdr()) {
      if (const auto refusal = disp.hdr_stream_refusal(); !refusal.empty()) {
        // As for an app set to SDR: the stream keeps its bit depth, so this
        // also works when HDR is turned on during it.
        config.force_sdr = true;
        if (!config.encoder_probe) {
          BOOST_LOG(warning) << "Streaming this HDR display in SDR: "sv << refusal << '.';
        }
      }
    }
    auto colorspace = colorspace_from_client_config(config, display_hdr);

    platf::pix_fmt_e pix_fmt;
    if (config.chromaSamplingType == 1) {
      // YUV 4:4:4
      if (!(encoder.flags & YUV444_SUPPORT)) {
        // Encoder can't support YUV 4:4:4 regardless of hardware capabilities
        return {};
      }
      pix_fmt = (colorspace.bit_depth == 10) ?
                  encoder.platform_formats->pix_fmt_yuv444_10bit :
                  encoder.platform_formats->pix_fmt_yuv444_8bit;
    } else {
      // YUV 4:2:0
      pix_fmt = (colorspace.bit_depth == 10) ?
                  encoder.platform_formats->pix_fmt_10bit :
                  encoder.platform_formats->pix_fmt_8bit;
    }

    const bool pyrowave = config.videoFormat == PYROWAVE_VIDEO_FORMAT;
    {
      // PyroWave borrows another encoder's capture, whose codec it does not use.
      std::string encoder_name = pyrowave ? "pyrowave"s : encoder.codec_from_config(config).name;

      BOOST_LOG(info) << "Creating encoder " << logging::bracket(encoder_name);

      auto color_coding = colorspace.colorspace == colorspace_e::bt2020    ? "HDR (Rec. 2020 + SMPTE 2084 PQ)" :
                          colorspace.colorspace == colorspace_e::rec601    ? "SDR (Rec. 601)" :
                          colorspace.colorspace == colorspace_e::rec709    ? "SDR (Rec. 709)" :
                          colorspace.colorspace == colorspace_e::bt2020sdr ? "SDR (Rec. 2020)" :
                                                                             "unknown";

      BOOST_LOG(info) << "Color coding: " << color_coding;
      BOOST_LOG(info) << "Color depth: " << colorspace.bit_depth << "-bit";
      BOOST_LOG(info) << "Color range: " << (colorspace.full_range ? "JPEG" : "MPEG");
    }

    if (pyrowave) {
      // The capture knows where its frames live. One into GPU buffers keeps
      // them there or fails, rather than silently copying every frame through
      // RAM; one into system memory converts on the GPU when it can and on the
      // CPU otherwise.
      result = disp.make_pyrowave_encode_device();
#ifdef HAVE_PYROWAVE
      // Here and not when the encoder starts, which would be tried again.
      if (colorspace.bit_depth == 10 && !takes_ten_bit_pyrowave(result.get(), config, colorspace)) {
        return nullptr;
      }
#endif
      if (!result && encoder.platform_formats->dev_type == platf::mem_type_e::system) {
        result = disp.make_avcodec_encode_device(platf::pix_fmt_e::yuv420p);
      }
      if (!result) {
        BOOST_LOG(error) << "This capture cannot hand its frames to PyroWave"sv;
      }
    } else if (dynamic_cast<const encoder_platform_formats_avcodec *>(encoder.platform_formats.get())) {
      result = disp.make_avcodec_encode_device(pix_fmt);
    } else if (dynamic_cast<const encoder_platform_formats_nvenc *>(encoder.platform_formats.get())) {
      result = disp.make_nvenc_encode_device(pix_fmt);
    }

    if (result) {
      result->colorspace = colorspace;
      // Before the encoder's frame is set, which decides the textures.
      if (needs_sdr_tone_map(display_hdr, colorspace)) {
        tone_map_for_sdr_client(disp, *result, config);
      }
    }

    return result;
  }

  std::optional<sync_session_t> make_synced_session(platf::display_t *disp, const encoder_t &encoder, platf::img_t &img, sync_session_ctx_t &ctx) {
    sync_session_t encode_session;

    encode_session.ctx = &ctx;

    auto encode_device = make_encode_device(*disp, encoder, ctx.config);
    if (!encode_device) {
      return std::nullopt;
    }

    // absolute mouse coordinates require that the dimensions of the screen are known
    ctx.touch_port_events->raise(make_port(disp, ctx.config));

    // Update client with our current HDR display state
    ctx.hdr_events->raise(prepare_hdr_info(*disp, *encode_device, ctx.config));

    auto session = make_encode_session(disp, encoder, ctx.config, img.width, img.height, std::move(encode_device));
    if (!session) {
      return std::nullopt;
    }

    // Load the initial image to prepare for encoding
    if (session->convert(img)) {
      BOOST_LOG(error) << "Could not convert initial image"sv;
      return std::nullopt;
    }

    encode_session.session = std::move(session);

    return encode_session;
  }

  encode_e encode_run_sync(
    std::vector<std::unique_ptr<sync_session_ctx_t>> &synced_session_ctxs,
    encode_session_ctx_queue_t &encode_session_ctx_queue,
    std::vector<std::string> &display_names,
    int &display_p
  ) {
    const auto &encoder = *chosen_encoder;

    std::shared_ptr<platf::display_t> disp;

    auto switch_display_event = mail::man->event<int>(mail::switch_display);

    if (synced_session_ctxs.empty()) {
      auto ctx = encode_session_ctx_queue.pop();
      if (!ctx) {
        return encode_e::ok;
      }

      synced_session_ctxs.emplace_back(std::make_unique<sync_session_ctx_t>(std::move(*ctx)));
    }

    platf::display_refusal_t refusal;
    while (encode_session_ctx_queue.running()) {
      // Refresh display names since a display removal might have caused the reinitialization
      const auto streamed_display = display_p >= 0 && display_p < (int) display_names.size() ? display_names[display_p] : std::string {};
      const auto listed = refresh_displays(encoder.platform_formats->dev_type, display_names, display_p);
      wait_for_display(encoder.platform_formats->dev_type, display_names, display_p, streamed_display, listed, [&]() {
        // A display the user switched to ends the wait for the old one.
        return encode_session_ctx_queue.running() && !switch_display_event->peek();
      });

      // Process any pending display switch with the new list of displays
      if (switch_display_event->peek()) {
        display_p = std::clamp(*switch_display_event->pop(), 0, (int) display_names.size() - 1);
      }

      // reset_display() will sleep between retries
      reset_display(disp, encoder.platform_formats->dev_type, display_names[display_p], synced_session_ctxs.front()->config, &refusal);
      if (disp) {
        break;
      }
    }

    if (!disp) {
      return encode_e::error;
    }

    auto img = disp->alloc_img();
    if (!img || disp->dummy_img(img.get())) {
      return encode_e::error;
    }

    std::vector<sync_session_t> synced_sessions;
    for (auto &ctx : synced_session_ctxs) {
      // The stand-in picture primes the encoder; the same image then holds
      // real captures, which count.
      img->synthetic = true;
      auto synced_session = make_synced_session(disp.get(), encoder, *img, *ctx);
      img->synthetic = false;
      if (!synced_session) {
        return encode_e::error;
      }

      synced_sessions.emplace_back(std::move(*synced_session));
    }

    auto ec = platf::capture_e::ok;
    while (encode_session_ctx_queue.running()) {
      auto push_captured_image_callback = [&](std::shared_ptr<platf::img_t> &&img, bool frame_captured) -> bool {
        while (encode_session_ctx_queue.peek()) {
          auto encode_session_ctx = encode_session_ctx_queue.pop();
          if (!encode_session_ctx) {
            return false;
          }

          synced_session_ctxs.emplace_back(std::make_unique<sync_session_ctx_t>(std::move(*encode_session_ctx)));

          auto encode_session = make_synced_session(disp.get(), encoder, *img, *synced_session_ctxs.back());
          if (!encode_session) {
            ec = platf::capture_e::error;
            return false;
          }

          synced_sessions.emplace_back(std::move(*encode_session));
        }

        KITTY_WHILE_LOOP(auto pos = std::begin(synced_sessions), pos != std::end(synced_sessions), {
          auto ctx = pos->ctx;
          if (ctx->shutdown_event->peek()) {
            // Let waiting thread know it can delete shutdown_event
            ctx->join_event->raise(true);

            pos = synced_sessions.erase(pos);
            synced_session_ctxs.erase(std::find_if(std::begin(synced_session_ctxs), std::end(synced_session_ctxs), [&ctx_p = ctx](auto &ctx) {
              return ctx.get() == ctx_p;
            }));

            if (synced_sessions.empty()) {
              return false;
            }

            continue;
          }

          if (ctx->idr_events->peek()) {
            pos->session->request_idr_frame();
            ctx->idr_events->pop();
          }

          const int converted = frame_captured ? pos->session->convert(*img) : 0;
          if (converted < 0) {
            BOOST_LOG(error) << "Could not convert image"sv;
            ctx->shutdown_event->raise(true);

            continue;
          }

          std::optional<std::chrono::steady_clock::time_point> frame_timestamp;
          // A frame that was not ready encodes the previous picture again.
          if (img && converted == 0) {
            frame_timestamp = img->frame_timestamp;
          }

          if (encode(ctx->frame_nr++, *pos->session, ctx->packets, ctx->channel_data, frame_timestamp)) {
            BOOST_LOG(error) << "Could not encode video packet"sv;
            ctx->shutdown_event->raise(true);

            continue;
          }

          pos->session->request_normal_frame();

          ++pos;
        })

        if (switch_display_event->peek()) {
          ec = platf::capture_e::reinit;
          return false;
        }

        return true;
      };

      auto pull_free_image_callback = [&img](std::shared_ptr<platf::img_t> &img_out) -> bool {
        img_out = img;
        img_out->frame_timestamp.reset();
        return true;
      };

      auto status = disp->capture(push_captured_image_callback, pull_free_image_callback, &display_cursor);
      switch (status) {
        case platf::capture_e::reinit:
        case platf::capture_e::error:
        case platf::capture_e::ok:
        case platf::capture_e::timeout:
        case platf::capture_e::interrupted:
          return ec != platf::capture_e::ok ? ec : status;
      }
    }

    return encode_e::ok;
  }

  void captureThreadSync() {
    auto ref = capture_thread_sync.ref();

    std::vector<std::unique_ptr<sync_session_ctx_t>> synced_session_ctxs;

    auto &ctx = ref->encode_session_ctx_queue;
    auto lg = util::fail_guard([&]() {
      ctx.stop();

      for (auto &ctx : synced_session_ctxs) {
        ctx->shutdown_event->raise(true);
        ctx->join_event->raise(true);
      }

      for (auto &ctx : ctx.unsafe()) {
        ctx.shutdown_event->raise(true);
        ctx.join_event->raise(true);
      }
    });

    // Encoding and capture takes place on this thread
    platf::adjust_thread_priority(platf::thread_priority_e::high);

    std::vector<std::string> display_names;
    int display_p = -1;
    while (encode_run_sync(synced_session_ctxs, ctx, display_names, display_p) == encode_e::reinit) {}
  }

  void capture_async_with_context(
    capture_thread_async_ctx_t &capture_context,
    safe::mail_t mail,
    config_t &config,
    void *channel_data
  ) {
    auto shutdown_event = mail->event<bool>(mail::shutdown);

    auto images = std::make_shared<img_event_t::element_type>();
    auto lg = util::fail_guard([&]() {
      images->stop();
      shutdown_event->raise(true);
    });

    capture_context.capture_ctx_queue->raise(capture_ctx_t {images, config});

    if (!capture_context.capture_ctx_queue->running()) {
      return;
    }

    int frame_nr = 1;

    auto touch_port_event = mail->event<input::touch_port_t>(mail::touch_port);
    auto hdr_event = mail->event<hdr_info_t>(mail::hdr);

    // Encoding takes place on this thread
    platf::adjust_thread_priority(platf::thread_priority_e::high);

    encoder_retry_t retry;
    std::weak_ptr<platf::display_t> retry_display;

    while (!shutdown_event->peek() && images->running()) {
      // Wait for the main capture event when the display is being reinitialized
      if (capture_context.reinit_event.peek()) {
        std::this_thread::sleep_for(20ms);
        continue;
      }
      // Wait for the display to be ready
      std::shared_ptr<platf::display_t> display;
      {
        auto lg = capture_context.display_wp.lock();
        if (capture_context.display_wp->expired()) {
          continue;
        }

        display = capture_context.display_wp->lock();
      }

      // Failures while a display was going away don't count against the next.
      if (retry_display.owner_before(display) || display.owner_before(retry_display)) {
        retry = {};
        retry_display = display;
      }

      auto &encoder = *capture_context.encoder_p;

      auto encode_device = make_encode_device(*display, encoder, config);
      if (!encode_device) {
        return;
      }

      // absolute mouse coordinates require that the dimensions of the screen are known
      touch_port_event->raise(make_port(display.get(), config));

      // Update client with our current HDR display state
      hdr_event->raise(prepare_hdr_info(*display, *encode_device, config));

      const auto failed_after = encode_run(
        frame_nr,
        mail,
        images,
        config,
        display,
        std::move(encode_device),
        capture_context.reinit_event,
        *capture_context.encoder_p,
        channel_data
      );

      if (!failed_after || shutdown_event->peek() || !images->running()) {
        continue;
      }
      if (!retry.failed(*failed_after)) {
        BOOST_LOG(error) << "The video encoder ["sv << encoder.name << "] failed "sv << encoder_retry_t::MAX_FAILURES << " times in a row. Ending the session."sv;
        return;
      }
      // The capture thread can't replace the display while this holds it.
      display.reset();
      std::this_thread::sleep_for(encoder_retry_t::DELAY);
    }
  }

  /**
   * The encoder whose capture a PyroWave session borrows.
   *
   * PyroWave has no capture of its own, so it takes the one the host's
   * hardware encoder uses. With VAAPI that hands over GPU buffers, which are
   * converted and encoded without leaving the GPU. With NVENC most captures
   * hand over GPU buffers too, and Hermes-KMS displays a CPU copy, which is
   * uploaded and converted on the GPU. A host without either captures into
   * system memory; the capture then decides between GPU and CPU conversion.
   */
  static const encoder_t *pyrowave_capture_encoder() {
    if (chosen_encoder) {
      const auto memory = chosen_encoder->platform_formats->dev_type;
      if (memory == platf::mem_type_e::vaapi || memory == platf::mem_type_e::cuda) {
        return chosen_encoder;
      }
    }
    return &software;
  }

  void capture_async(
    safe::mail_t mail,
    config_t &config,
    void *channel_data
  ) {
    if (!config.display_name.empty() || config.videoFormat == PYROWAVE_VIDEO_FORMAT) {
      capture_thread_async_ctx_t session_capture;
      const encoder_t *capture_encoder =
        config.videoFormat == PYROWAVE_VIDEO_FORMAT ? pyrowave_capture_encoder() : chosen_encoder;
      if (start_capture_async_with_encoder(session_capture, capture_encoder)) {
        return;
      }
      auto cleanup = util::fail_guard([&session_capture]() {
        end_capture_async(session_capture);
      });
      capture_async_with_context(session_capture, std::move(mail), config, channel_data);
      return;
    }

    auto ref = capture_thread_async.ref();
    if (!ref) {
      return;
    }
    capture_async_with_context(*ref.get(), std::move(mail), config, channel_data);
  }

  void capture(
    safe::mail_t mail,
    config_t config,
    void *channel_data
  ) {
    auto idr_events = mail->event<bool>(mail::idr);

    idr_events->raise(true);
    if (!config.display_name.empty() && config.videoFormat != PYROWAVE_VIDEO_FORMAT && !(chosen_encoder->flags & PARALLEL_ENCODING)) {
      BOOST_LOG(error) << "Session-scoped multi-output capture requires a parallel encoder pipeline."sv;
      return;
    }
    if (config.videoFormat == PYROWAVE_VIDEO_FORMAT || (chosen_encoder->flags & PARALLEL_ENCODING)) {
      capture_async(std::move(mail), config, channel_data);
    } else {
      safe::signal_t join_event;
      auto ref = capture_thread_sync.ref();
      ref->encode_session_ctx_queue.raise(sync_session_ctx_t {
        &join_event,
        mail->event<bool>(mail::shutdown),
        mail::man->queue<packet_t>(mail::video_packets),
        std::move(idr_events),
        mail->event<hdr_info_t>(mail::hdr),
        mail->event<input::touch_port_t>(mail::touch_port),
        config,
        1,
        channel_data,
      });

      // Wait for join signal
      join_event.view();
    }
  }

  enum validate_flag_e {
    VUI_PARAMS = 0x01,  ///< VUI parameters
  };

  int validate_config(std::shared_ptr<platf::display_t> disp, const encoder_t &encoder, const config_t &config) {
    auto encode_device = make_encode_device(*disp, encoder, config);
    if (!encode_device) {
      return -1;
    }

    auto session = make_encode_session(disp.get(), encoder, config, disp->width, disp->height, std::move(encode_device));
    if (!session) {
      return -1;
    }

    {
      // Image buffers are large, so we use a separate scope to free it immediately after convert()
      auto img = disp->alloc_img();
      if (img) {
        img->synthetic = true;
      }
      if (!img || disp->dummy_img(img.get()) || session->convert(*img)) {
        return -1;
      }
    }

    session->request_idr_frame();

    auto packets = mail::man->queue<packet_t>(mail::video_packets);
    for (int attempt = 0; !packets->peek(); ++attempt) {
      if (attempt == 10 || encode(1, *session, packets, nullptr, {})) {
        BOOST_LOG(error) << "Encoder probe did not produce a packet."sv;
        return -1;
      }
    }

    auto packet = packets->pop();
    if (!packet->is_idr()) {
      BOOST_LOG(error) << "First packet type is not an IDR frame"sv;

      return -1;
    }

    int flag = 0;

    // This check only applies for H.264 and HEVC
    if (config.videoFormat <= 1) {
      if (auto packet_avcodec = dynamic_cast<packet_raw_avcodec *>(packet.get())) {
        if (cbs::validate_sps(packet_avcodec->av_packet, config.videoFormat ? AV_CODEC_ID_H265 : AV_CODEC_ID_H264)) {
          flag |= VUI_PARAMS;
        }
      } else {
        // Don't check it for non-avcodec encoders.
        flag |= VUI_PARAMS;
      }
    }

    return flag;
  }

  bool validate_encoder(encoder_t &encoder, bool expect_failure) {
    const auto output_name {display_device::map_output_name(config::video.output_name)};
    std::shared_ptr<platf::display_t> disp;

    BOOST_LOG(info) << "Trying encoder ["sv << encoder.name << ']';
    auto fg = util::fail_guard([&]() {
      BOOST_LOG(info) << "Encoder ["sv << encoder.name << "] failed"sv;
    });

    probe_saw_intra_refresh = false;

    auto test_hevc = active_hevc_mode >= 2 || (active_hevc_mode == 0 && !(encoder.flags & H264_ONLY));
    auto test_av1 = active_av1_mode >= 2 || (active_av1_mode == 0 && !(encoder.flags & H264_ONLY));

    encoder.h264.capabilities.set();
    encoder.hevc.capabilities.set();
    encoder.av1.capabilities.set();

    // First, test encoder viability
    config_t config_max_ref_frames {1920, 1080, 60, 1000, 1, 1, 1, 0, 0, 0};
    config_t config_autoselect {1920, 1080, 60, 1000, 1, 0, 1, 0, 0, 0};
    config_max_ref_frames.encoder_probe = true;
    config_autoselect.encoder_probe = true;

    // If the encoder isn't supported at all (not even H.264), bail early
    reset_display(disp, encoder.platform_formats->dev_type, output_name, config_autoselect);
    if (!disp) {
      return false;
    }
    if (!disp->is_codec_supported(encoder.h264.name, config_autoselect)) {
      fg.disable();
      BOOST_LOG(info) << "Encoder ["sv << encoder.name << "] is not supported on this GPU"sv;
      return false;
    }

    // If we're expecting failure, use the autoselect ref config first since that will always succeed
    // if the encoder is available.
    auto max_ref_frames_h264 = expect_failure ? -1 : validate_config(disp, encoder, config_max_ref_frames);
    auto autoselect_h264 = max_ref_frames_h264 >= 0 ? max_ref_frames_h264 : validate_config(disp, encoder, config_autoselect);
    if (autoselect_h264 < 0) {
      return false;
    } else if (expect_failure) {
      // We expected failure, but actually succeeded. Do the max_ref_frames probe we skipped.
      max_ref_frames_h264 = validate_config(disp, encoder, config_max_ref_frames);
    }

    std::vector<std::pair<validate_flag_e, encoder_t::flag_e>> packet_deficiencies {
      {VUI_PARAMS, encoder_t::VUI_PARAMETERS},
    };

    for (auto [validate_flag, encoder_flag] : packet_deficiencies) {
      encoder.h264[encoder_flag] = (max_ref_frames_h264 & validate_flag && autoselect_h264 & validate_flag);
    }

    encoder.h264[encoder_t::REF_FRAMES_RESTRICT] = max_ref_frames_h264 >= 0;
    encoder.h264[encoder_t::PASSED] = true;

    if (test_hevc) {
      config_max_ref_frames.videoFormat = 1;
      config_autoselect.videoFormat = 1;

      if (disp->is_codec_supported(encoder.hevc.name, config_autoselect)) {
        auto max_ref_frames_hevc = validate_config(disp, encoder, config_max_ref_frames);

        // Test the codec's default reference count if it rejected the client's limit.
        auto autoselect_hevc = max_ref_frames_hevc >= 0 ?
                                 max_ref_frames_hevc :
                                 validate_config(disp, encoder, config_autoselect);

        for (auto [validate_flag, encoder_flag] : packet_deficiencies) {
          encoder.hevc[encoder_flag] = (max_ref_frames_hevc & validate_flag && autoselect_hevc & validate_flag);
        }

        encoder.hevc[encoder_t::REF_FRAMES_RESTRICT] = max_ref_frames_hevc >= 0;
        encoder.hevc[encoder_t::PASSED] = max_ref_frames_hevc >= 0 || autoselect_hevc >= 0;
      } else {
        BOOST_LOG(info) << "Encoder ["sv << encoder.hevc.name << "] is not supported on this GPU"sv;
        encoder.hevc.capabilities.reset();
      }
    } else {
      // Clear all cap bits for HEVC if we didn't probe it
      encoder.hevc.capabilities.reset();
    }

    if (test_av1) {
      config_max_ref_frames.videoFormat = 2;
      config_autoselect.videoFormat = 2;

      if (disp->is_codec_supported(encoder.av1.name, config_autoselect)) {
        auto max_ref_frames_av1 = validate_config(disp, encoder, config_max_ref_frames);

        // If H.264 succeeded with max ref frames specified, assume that we can count on
        // AV1 to also succeed with max ref frames specified if AV1 is supported.
        auto autoselect_av1 = max_ref_frames_av1 >= 0 ?
                                max_ref_frames_av1 :
                                validate_config(disp, encoder, config_autoselect);

        for (auto [validate_flag, encoder_flag] : packet_deficiencies) {
          encoder.av1[encoder_flag] = (max_ref_frames_av1 & validate_flag && autoselect_av1 & validate_flag);
        }

        encoder.av1[encoder_t::REF_FRAMES_RESTRICT] = max_ref_frames_av1 >= 0;
        encoder.av1[encoder_t::PASSED] = max_ref_frames_av1 >= 0 || autoselect_av1 >= 0;
      } else {
        BOOST_LOG(info) << "Encoder ["sv << encoder.av1.name << "] is not supported on this GPU"sv;
        encoder.av1.capabilities.reset();
      }
    } else {
      // Clear all cap bits for AV1 if we didn't probe it
      encoder.av1.capabilities.reset();
    }

    // Test HDR and YUV444 support
    {
      // H.264 is special because encoders may support YUV 4:4:4 without supporting 10-bit color depth
      if (encoder.flags & YUV444_SUPPORT) {
        config_t config_h264_yuv444 {1920, 1080, 60, 1000, 1, 0, 1, 0, 0, 1};
        encoder.h264[encoder_t::YUV444] = disp->is_codec_supported(encoder.h264.name, config_h264_yuv444) &&
                                          validate_config(disp, encoder, config_h264_yuv444) >= 0;
      } else {
        encoder.h264[encoder_t::YUV444] = false;
      }

      config_t generic_hdr_config = {1920, 1080, 60, 1000, 1, 0, 3, 1, 1, 0};
      generic_hdr_config.encoder_probe = true;

      // Reset the display since we're switching from SDR to HDR
      reset_display(disp, encoder.platform_formats->dev_type, output_name, generic_hdr_config);
      if (!disp) {
        return false;
      }

      auto test_hdr_and_yuv444 = [&](auto &flag_map, auto video_format) {
        auto config = generic_hdr_config;
        config.videoFormat = video_format;

        if (!flag_map[encoder_t::PASSED]) {
          // Probing starts with every flag set. A failed base codec cannot
          // use HDR or 4:4:4 and must never be picked by launch preflight.
          flag_map.capabilities.reset();
          return;
        }

        auto encoder_codec_name = encoder.codec_from_config(config).name;

        // Test 4:4:4 HDR first. If 4:4:4 is supported, 4:2:0 should also be supported.
        config.chromaSamplingType = 1;
        if ((encoder.flags & YUV444_SUPPORT) &&
            disp->is_codec_supported(encoder_codec_name, config) &&
            validate_config(disp, encoder, config) >= 0) {
          flag_map[encoder_t::DYNAMIC_RANGE] = true;
          flag_map[encoder_t::YUV444] = true;
          return;
        } else {
          flag_map[encoder_t::YUV444] = false;
        }

        // Test 4:2:0 HDR
        config.chromaSamplingType = 0;
        if (disp->is_codec_supported(encoder_codec_name, config) &&
            validate_config(disp, encoder, config) >= 0) {
          flag_map[encoder_t::DYNAMIC_RANGE] = true;
        } else {
          flag_map[encoder_t::DYNAMIC_RANGE] = false;
        }
      };

      // HDR is not supported with H.264. Don't bother even trying it.
      encoder.h264[encoder_t::DYNAMIC_RANGE] = false;

      test_hdr_and_yuv444(encoder.hevc, 1);
      test_hdr_and_yuv444(encoder.av1, 2);
    }

    // A VAAPI encoder doing rolling intra refresh can answer a client's
    // reference frame invalidation; advertise it only when a probe session
    // actually had it.
    if (encoder.name == "vaapi"sv) {
      if (probe_saw_intra_refresh) {
        encoder.flags |= REF_FRAMES_INVALIDATION;
        BOOST_LOG(info) << encoder.name << ": rolling intra refresh available; offering reference frame invalidation"sv;
      } else {
        encoder.flags &= ~REF_FRAMES_INVALIDATION;
      }
    }

    encoder.h264[encoder_t::VUI_PARAMETERS] = encoder.h264[encoder_t::VUI_PARAMETERS] && !config::sunshine.flags[config::flag::FORCE_VIDEO_HEADER_REPLACE];
    encoder.hevc[encoder_t::VUI_PARAMETERS] = encoder.hevc[encoder_t::VUI_PARAMETERS] && !config::sunshine.flags[config::flag::FORCE_VIDEO_HEADER_REPLACE];

    if (!encoder.h264[encoder_t::VUI_PARAMETERS]) {
      BOOST_LOG(warning) << encoder.name << ": h264 missing sps->vui parameters"sv;
    }
    if (encoder.hevc[encoder_t::PASSED] && !encoder.hevc[encoder_t::VUI_PARAMETERS]) {
      BOOST_LOG(warning) << encoder.name << ": hevc missing sps->vui parameters"sv;
    }

    fg.disable();
    return true;
  }

  static bool meets_codec_modes(const encoder_t &encoder) {
    const auto supports = [](const encoder_t::codec_t &codec, int mode) {
      return mode < 2 || (codec[encoder_t::PASSED] && (mode != 3 || codec[encoder_t::DYNAMIC_RANGE]));
    };
    return supports(encoder.hevc, active_hevc_mode) && supports(encoder.av1, active_av1_mode);
  }

  static void rank_vulkan_adapters(std::vector<vulkan_adapter_t> &adapters, const std::string &preferred) {
    // Prefer the driver with a qualified capture handoff. The probe can
    // still consider other drivers and integrated GPUs.
    std::ranges::stable_sort(adapters, std::ranges::greater {}, [](const vulkan_adapter_t &adapter) {
      const int gpu_rank = adapter.type == VK_PHYSICAL_DEVICE_TYPE_DISCRETE_GPU ? 2 :
                           adapter.type == VK_PHYSICAL_DEVICE_TYPE_INTEGRATED_GPU ? 1 : 0;
      return std::tuple {adapter.driver == VK_DRIVER_ID_MESA_RADV, gpu_rank, adapter.local_memory};
    });
    if (!preferred.empty()) {
      const auto detected = std::ranges::find_if(adapters, [&](const vulkan_adapter_t &adapter) {
        return adapter.selector == preferred || adapter.name == preferred;
      });
      if (detected != adapters.end()) {
        std::rotate(adapters.begin(), detected, detected + 1);
      } else {
        // Let FFmpeg resolve a DRM node or partial device name.
        adapters.insert(adapters.begin(), {preferred, std::nullopt, {}, {}, {}, {}});
      }
    }
  }

  static bool validate_vulkan_encoder(bool expect_failure) {
    // Codec capability probing uses GPU-generated pictures, independently of
    // the compositor's current output. The launch probe checks the real output.
    const bool old_probe_without_display = std::exchange(probe_without_display, true);
    const auto restore_display_probe = util::fail_guard([&] { probe_without_display = old_probe_without_display; });
    auto adapters = vulkan_adapters();
    rank_vulkan_adapters(adapters, config::video.adapter_name);
    if (adapters.empty()) {
      BOOST_LOG(warning) << "Vulkan Video found no adapter with a video encode queue."sv;
    }

    struct adapter_capabilities_t {
      vulkan_adapter_t adapter;
      std::bitset<encoder_t::MAX_FLAGS> h264, hevc, av1;
    };
    std::optional<adapter_capabilities_t> fallback;
    for (const auto &adapter : adapters) {
      selected_vulkan_adapter = adapter;
      if (!validate_encoder(vulkan, expect_failure)) {
        BOOST_LOG(warning) << "Vulkan Video probe failed on adapter ["sv << adapter.selector << "]."sv;
        continue;
      }
      if (meets_codec_modes(vulkan)) {
        return true;
      }

      // Retain the first usable adapter if none pass the requested modes.
      if (!fallback) {
        fallback = adapter_capabilities_t {adapter, vulkan.h264.capabilities, vulkan.hevc.capabilities, vulkan.av1.capabilities};
      }
      BOOST_LOG(info) << "Vulkan Video adapter ["sv << adapter.selector << "] lacks a configured codec mode; trying other adapters."sv;
    }

    if (!fallback) {
      selected_vulkan_adapter = {};
      return false;
    }
    selected_vulkan_adapter = std::move(fallback->adapter);
    vulkan.h264.capabilities = fallback->h264;
    vulkan.hevc.capabilities = fallback->hevc;
    vulkan.av1.capabilities = fallback->av1;
    BOOST_LOG(info) << "Vulkan Video retaining the supported codec modes on adapter ["sv << selected_vulkan_adapter.selector << "]."sv;
    return true;
  }

  /**
   * @brief Point Vulkan Video at the GPU a private KWin desktop renders on.
   *
   * KWin's virtual backend renders on the first DRM device it can open, and
   * the encoder probe ranks adapters on its own, so on a host with two GPUs
   * they can disagree and the desktop's DMA-BUFs cannot be imported. When
   * they do, use the Vulkan adapter on the desktop's GPU if it passes the
   * encoder probe; otherwise keep the probed adapter and let the capture
   * check report the mismatch. Only called while no stream is running.
   */
#ifdef HERMES_BUILD_WAYLAND
  static void follow_private_compositor_gpu(const std::string &wayland_socket) {
    using namespace std::literals;
    const auto producer = wl::private_compositor_render_node(wayland_socket);
    if (producer.empty()) {
      return;
    }
    const auto renders_on = [&](const std::string &node) {
      std::error_code ec;
      return !node.empty() && std::filesystem::equivalent(producer, node, ec);
    };
    if (const auto options = vulkan_capture_options(); options && renders_on(options->render_node)) {
      return;
    }

    const auto probed = selected_vulkan_adapter;
    const auto h264 = vulkan.h264.capabilities;
    const auto hevc = vulkan.hevc.capabilities;
    const auto av1 = vulkan.av1.capabilities;
    const bool intra_refresh = probe_saw_intra_refresh;
    const int hevc_mode = active_hevc_mode;
    const int av1_mode = active_av1_mode;
    const bool old_probe_without_display = std::exchange(probe_without_display, true);
    const auto restore_display_probe = util::fail_guard([&] { probe_without_display = old_probe_without_display; });
    for (const auto &adapter : vulkan_adapters()) {
      if (probed.uuid && adapter.uuid == probed.uuid) {
        continue;
      }
      selected_vulkan_adapter = adapter;
      const auto options = vulkan_capture_options();
      if (!options || !renders_on(options->render_node)) {
        continue;
      }
      // Probe this GPU against the configured modes, not the ones the first
      // probe resolved from another GPU's capabilities.
      active_hevc_mode = config::video.hevc_mode;
      active_av1_mode = config::video.av1_mode;
      if (validate_encoder(vulkan, false)) {
        // As the encoder probe does: keep the encoder if it lacks a required
        // mode, then resolve Auto from this GPU.
        if ((active_hevc_mode == 3 && !vulkan.hevc[encoder_t::DYNAMIC_RANGE]) ||
            (active_hevc_mode == 2 && !vulkan.hevc[encoder_t::PASSED])) {
          BOOST_LOG(warning) << "Encoder [vulkan] does not support the configured HEVC mode on ["sv << adapter.name << ']';
          active_hevc_mode = 0;
        }
        if ((active_av1_mode == 3 && !vulkan.av1[encoder_t::DYNAMIC_RANGE]) ||
            (active_av1_mode == 2 && !vulkan.av1[encoder_t::PASSED])) {
          BOOST_LOG(warning) << "Encoder [vulkan] does not support the configured AV1 mode on ["sv << adapter.name << ']';
          active_av1_mode = 0;
        }
        if (active_hevc_mode == 0) {
          active_hevc_mode = vulkan.hevc[encoder_t::PASSED] ? (vulkan.hevc[encoder_t::DYNAMIC_RANGE] ? 3 : 2) : 1;
        }
        if (active_av1_mode == 0) {
          active_av1_mode = vulkan.av1[encoder_t::PASSED] ? (vulkan.av1[encoder_t::DYNAMIC_RANGE] ? 3 : 2) : 1;
        }
        BOOST_LOG(info) << "Vulkan Video uses ["sv << adapter.name << "], the GPU the private KWin desktop renders on ("sv
                        << producer << ")."sv;
        return;
      }
      break;
    }
    selected_vulkan_adapter = probed;
    vulkan.h264.capabilities = h264;
    vulkan.hevc.capabilities = hevc;
    vulkan.av1.capabilities = av1;
    probe_saw_intra_refresh = intra_refresh;
    active_hevc_mode = hevc_mode;
    active_av1_mode = av1_mode;
    BOOST_LOG(warning) << "The private KWin desktop renders on "sv << producer
                       << ", and no Vulkan Video adapter on that GPU passed the encoder probe."sv;
  }
#endif

  std::optional<capture_readiness_mode_t> choose_capture_readiness_mode(
    bool client_hdr_requested, bool display_hdr, bool hevc_hdr_supported, bool av1_hdr_supported
  ) {
    if (!display_hdr) {
      // The driver or output may have downgraded a requested HDR launch to SDR.
      return capture_readiness_mode_t {0, 0};
    }
    if (!client_hdr_requested) {
      // Never pass HDR/PQ frames through an SDR encoder without tone mapping.
      return std::nullopt;
    }
    if (hevc_hdr_supported) {
      return capture_readiness_mode_t {1, 1};
    }
    if (av1_hdr_supported) {
      return capture_readiness_mode_t {2, 1};
    }
    return std::nullopt;
  }

  static capture_readiness_status_e check_capture_frame(
    platf::display_t &disp,
    const encoder_t &encoder,
    const config_t &config,
    platf::img_t &frame,
    bool client_hdr_requested,
    const std::string &label,
    std::string &failure,
    capture_readiness_t &result,
    bool &frame_not_ready
  ) {
    using namespace std::literals;
    frame_not_ready = false;
    platf::note_vaapi_encode_gpu(-1);
    if (client_hdr_requested && disp.is_hdr()) {
      if (const auto refusal = disp.hdr_stream_refusal(); !refusal.empty()) {
        // A running stream goes on in SDR. A launch can still choose.
        failure = refusal;
        return capture_readiness_status_e::retry_sdr;
      }
    }
    auto encode_device = make_encode_device(disp, encoder, config);
    if (!encode_device) {
      failure = "The " + std::string {encoder.name} + " encoder cannot take frames from " + label;
      return capture_readiness_status_e::failed;
    }
    auto session = make_encode_session(&disp, encoder, config, disp.width, disp.height, std::move(encode_device));
    if (!session) {
      failure = "The " + std::string {encoder.name} + " encoder could not start for " + label;
      return capture_readiness_status_e::failed;
    }
    if (&encoder == &vulkan) {
      BOOST_LOG(debug) << "Vulkan capture check: converting the first live DMA-BUF frame"sv;
    }
    if (const auto converted = session->convert(frame); converted != 0) {
      // Not ready (the producer is still drawing it): the caller retries
      // with a fresh frame instead of judging the path on this one.
      frame_not_ready = converted > 0;
      failure = frame_not_ready ?
                  "The frame from " + label + " was still being drawn when the " + std::string {encoder.name} + " encoder needed it" :
                  "A frame from " + label + " could not be imported or converted on the " + std::string {encoder.name} + " encoder's GPU";
      return capture_readiness_status_e::failed;
    }
    if (&encoder == &vulkan) {
      BOOST_LOG(debug) << "Vulkan capture check: encoding the converted frame"sv;
    }
    session->request_idr_frame();
    // The one-frame check must never consume a packet from a real stream or
    // from another launch that is probing at the same time.
    const auto probe_mail = std::make_shared<safe::mail_raw_t>();
    auto packets = probe_mail->queue<packet_t>(mail::video_packets);
    for (int attempt = 0; !packets->peek(); ++attempt) {
      if (attempt == 10 || encode(1, *session, packets, nullptr, {})) {
        failure = "The " + std::string {encoder.name} + " encoder failed on a frame from " + label;
        return capture_readiness_status_e::failed;
      }
    }
    packets->pop();

    // Read the GPU identity from the encoder that produced the packet.
    if (&encoder == &vulkan) {
      const auto *avcodec_session = dynamic_cast<const avcodec_encode_session_t *>(session.get());
      if (avcodec_session && avcodec_session->avcodec_ctx->hw_frames_ctx) {
        const auto *frames = reinterpret_cast<const AVHWFramesContext *>(avcodec_session->avcodec_ctx->hw_frames_ctx->data);
        result.gpu = vulkan_device_properties(*frames->device_ctx).deviceName;
      }
    } else if (encoder.name == vaapi.name) {
      if (auto actual = platf::last_vaapi_encode_gpu(); !actual.empty()) {
        result.gpu = std::move(actual);
      }
    }
    return capture_readiness_status_e::ready;
  }

  namespace detail {
    checked_frame_t capture_checked_frame(
      platf::display_t &disp,
      std::chrono::steady_clock::time_point deadline,
      const std::function<bool(platf::img_t &)> &check
    ) {
      checked_frame_t seen;
      std::vector<std::shared_ptr<platf::img_t>> pool;
      bool cursor = false;
      seen.status = disp.capture(
        [&](std::shared_ptr<platf::img_t> &&img, bool frame_captured) {
          // The deadline bounds when a new frame may still be checked; a
          // frame arriving after it is not started on.
          if (std::chrono::steady_clock::now() >= deadline) {
            seen.timed_out = true;
            return false;
          }
          if (frame_captured && img) {
            seen.frame_seen = true;
            seen.late = check(*img);
            // Release the frame (and its lease) before waiting for the next.
            img.reset();
            if (!seen.late) {
              seen.checked = true;
              return false;
            }
          }
          return true;
        },
        [&](std::shared_ptr<platf::img_t> &img_out) {
          for (auto &img : pool) {
            if (img.use_count() == 1) {
              img_out = img;
              return true;
            }
          }
          if (pool.size() >= 3) {
            return false;
          }
          img_out = pool.emplace_back(disp.alloc_img());
          return static_cast<bool>(img_out);
        },
        &cursor
      );
      return seen;
    }
  }  // namespace detail

  static capture_readiness_status_e check_capture_path_impl(const config_t &stream, std::string &failure, capture_readiness_t &result) {
    using namespace std::literals;
    if (!chosen_encoder) {
      failure = "No working video encoder was found";
      return capture_readiness_status_e::failed;
    }
    const auto &encoder = *chosen_encoder;
#ifdef HERMES_BUILD_WAYLAND
    if (&encoder == &vulkan && !stream.kwin_wayland_socket.empty()) {
      follow_private_compositor_gpu(stream.kwin_wayland_socket);
    }
#endif
    // The display the stream's capture will open, chosen the same way: the
    // session's own, else the one this launch set up, else the configured
    // output among those present.
    auto name = stream.display_name.empty() ? proc::proc.display_name : stream.display_name;
    if (name.empty()) {
      std::vector<std::string> display_names;
      int display_p = -1;
      refresh_displays(encoder.platform_formats->dev_type, display_names, display_p);
      if (display_p >= 0 && display_p < static_cast<int>(display_names.size())) {
        name = display_names[display_p];
      }
    }
    // Name what is captured as the user knows it: the output, and how.
    const auto label = !stream.kwin_wayland_socket.empty() ?
                         "the detached desktop via KWin screencast"s :
                         (name.empty() ? "the primary display"s : "display ["s + name + ']') +
                           (config::video.capture.empty() ? ""s : " via "s + config::video.capture);
    result.capture = label;

    // First open a probe-only display to learn the effective output mode;
    // virtual displays may legitimately fall back to SDR despite an HDR request.
    // An SDR request is checked in SDR on an HDR output too, tone-mapped.
    config_t config = stream;
    config.width = 1920;
    config.height = 1080;
    config.framerate = stream.framerate > 0 ? stream.framerate : 60;
    config.bitrate = 1000;
    config.slicesPerFrame = 1;
    config.numRefFrames = 0;
    config.encoderCscMode = 1;
    config.videoFormat = 0;
    config.dynamicRange = 0;
    config.chromaSamplingType = 0;
    config.enableIntraRefresh = 0;
    config.input_only = false;
    config.encoder_probe = true;
    auto disp = platf::display(encoder.platform_formats->dev_type, name, config);
    if (!disp) {
      failure = "Capture could not open " + label;
      return capture_readiness_status_e::failed;
    }

    const bool display_hdr = disp->is_hdr();
    const bool validate_hdr = stream.dynamicRange;
    if (validate_hdr) {
      const auto mode = choose_capture_readiness_mode(
        true, display_hdr,
        encoder.hevc[encoder_t::DYNAMIC_RANGE],
        encoder.av1[encoder_t::DYNAMIC_RANGE]
      );
      if (!mode) {
        failure = "Capture output is HDR, but encoder [" + std::string {encoder.name} +
                  "] has no supported HDR codec (HEVC Main10 or AV1 Main10)";
        return capture_readiness_status_e::failed;
      }

      config.videoFormat = mode->video_format;
      config.dynamicRange = mode->dynamic_range;
    }

    // Do not validate the relaxed encoder probe: reopen with real stream
    // restrictions and test capture, conversion and encoding on that path.
    config.encoder_probe = false;
    disp.reset();
    disp = platf::display(encoder.platform_formats->dev_type, name, config);
    if (!disp) {
      failure = display_hdr && !validate_hdr ?
                  "The display is in HDR and encoder [" + std::string {encoder.name} +
                    "] cannot stream it in SDR. Turn HDR on in the client, or off on the host" :
                  "Capture could not open " + label + (display_hdr ? " in HDR mode" : "");
      return capture_readiness_status_e::failed;
    }
    if (disp->is_hdr() != display_hdr) {
      failure = "Capture color mode changed while checking " + label;
      return capture_readiness_status_e::failed;
    }

    // A prepared Hestia session carries the encoded viewport. This can
    // differ from the capture dimensions when the compositor is scaled.
    const bool use_prepared_size = &encoder == &vulkan && stream.width > 0 && stream.height > 0;
    config.width = use_prepared_size ? stream.width : disp->width;
    config.height = use_prepared_size ? stream.height : disp->height;
    result.width = disp->width;
    result.height = disp->height;
    result.framerate = config.framerate;
    result.encoder = encoder.name;
    if (&encoder != &vulkan) {
      result.gpu = platf::encode_gpu_description(encoder.platform_formats->dev_type == platf::mem_type_e::cuda);
    }

    // One real frame that the encoder can take, from one capture. Capture
    // backends call back on every poll, with frame_captured false when nothing
    // changed, so a deadline here ends it. A frame still being drawn when the
    // encoder needs it says nothing about the path: it is released and the
    // next frame of the same capture is checked, within the same 5 seconds.
    // Capturing again instead would ask some backends (private KWin) for a
    // second screencast while the first is still open.
    const auto deadline = std::chrono::steady_clock::now() + 5s;
    const auto preferred_format = config.videoFormat;
    auto readiness = capture_readiness_status_e::failed;
    const auto check_frame = [&](platf::img_t &frame) {
      bool frame_not_ready = false;
      config.videoFormat = preferred_format;
      readiness = check_capture_frame(*disp, encoder, config, frame, stream.dynamicRange, label, failure, result, frame_not_ready);
      if (!frame_not_ready && readiness == capture_readiness_status_e::failed) {
        // The requested display mode can exceed an individual codec's usable
        // limits (H.264 often stops at 4096 pixels) even when the adapter
        // passed the general codec probe. Try the
        // other advertised codecs at the same color depth on this scanout.
        for (const auto format : {1, 2}) {
          const auto &codec = format == 1 ? encoder.hevc : encoder.av1;
          const auto active_mode = format == 1 ? active_hevc_mode : active_av1_mode;
          if (format == preferred_format || active_mode < (config.dynamicRange ? 3 : 2) || !codec[encoder_t::PASSED] ||
              (config.dynamicRange && !codec[encoder_t::DYNAMIC_RANGE])) {
            continue;
          }

          BOOST_LOG(info) << "Capture readiness: "sv << failure << "; trying ["sv << codec.name << ']';
          config.videoFormat = format;
          readiness = check_capture_frame(*disp, encoder, config, frame, stream.dynamicRange, label, failure, result, frame_not_ready);
          if (frame_not_ready || readiness != capture_readiness_status_e::failed) {
            break;
          }
        }
      }
      return frame_not_ready;
    };
    const auto captured = detail::capture_checked_frame(*disp, deadline, [&](platf::img_t &frame) {
      const bool not_ready = check_frame(frame);
      if (not_ready) {
        BOOST_LOG(info) << "Capture readiness: "sv << failure << "; trying a newer frame"sv;
      }
      return not_ready;
    });
    if (!captured.checked) {
      const bool timed_out = captured.timed_out || captured.status == platf::capture_e::timeout;
      if (captured.late && timed_out) {
        failure = std::string {encoder.name} + " could not get a finished frame from " + label + " within 5 seconds";
        return capture_readiness_status_e::failed;
      }
      if (!captured.frame_seen && timed_out) {
        if (&encoder == &vulkan) {
          failure = "Vulkan Video could not verify a frame from " + label + " within 5 seconds";
          return capture_readiness_status_e::failed;
        }
        // A display that is up but has nothing new to show is not broken.
        BOOST_LOG(warning) << "Capture readiness: " << label << " produced no new frame within 5 seconds; continuing"sv;
        return capture_readiness_status_e::ready;
      }
      failure = "Capture failed on " + label;
      return capture_readiness_status_e::failed;
    }
    if (readiness != capture_readiness_status_e::ready) {
      return readiness;
    }
    failure.clear();
    const auto &gpu = result.gpu;
    result.frame_seen = true;
    BOOST_LOG(info) << "Capture readiness: " << label << " (" << disp->width << 'x' << disp->height
                    << ") encoded at " << config.width << 'x' << config.height << '@' << config.framerate
                    << " by " << encoder.codec_from_config(config).name
                    << (gpu.empty() ? ""s : " on "s + gpu);
    return capture_readiness_status_e::ready;
  }

  static std::mutex capture_readiness_mutex;
  static capture_readiness_t capture_readiness;

  capture_readiness_status_e check_capture_path(const config_t &stream, std::string &failure, const std::string &client) {
    capture_readiness_t result;
    result.client = client;
    last_pixel_trace = {};
    strict_refused = false;
    auto status = check_capture_path_impl(stream, failure, result);
    if (strict_refused) {
      failure = "Strict GPU-only is on, and " + (result.encoder.empty() ? "this host"s : result.encoder) +
                (last_pixel_trace.software_encode ? " encodes in software" :
                 last_pixel_trace.cpu_frames      ? " gets this screen's frames through CPU memory" :
                                                    " cannot confirm this screen's frames stay in GPU memory");
      status = capture_readiness_status_e::failed;
    }
    if (status == capture_readiness_status_e::ready && result.frame_seen) {
      result.pixel_path = last_pixel_trace.path();
    }
    result.checked = true;
    result.ok = status == capture_readiness_status_e::ready;
    result.failure = result.ok ? std::string {} : failure;
    result.checked_at = std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    std::lock_guard lock {capture_readiness_mutex};
    capture_readiness = std::move(result);
    return status;
  }

  capture_readiness_t last_capture_readiness() {
    std::lock_guard lock {capture_readiness_mutex};
    return capture_readiness;
  }

  void forget_capture_readiness(const std::string &client) {
    std::lock_guard lock {capture_readiness_mutex};
    if (capture_readiness.checked && capture_readiness.client == client) {
      capture_readiness = {};
    }
  }

  int probe_encoders_without_display(bool prefer_vulkan) {
    probe_without_display = true;
    auto reset = util::fail_guard([]() {
      probe_without_display = false;
    });
    return probe_encoders(prefer_vulkan);
  }

  int ensure_encoder_for_launch(bool prefer_vulkan) {
    const auto &configured_encoder = config::video.encoder;
    const bool requested_vulkan = prefer_vulkan && configured_encoder.empty();
    if (chosen_encoder && chosen_encoder_preferred_vulkan == requested_vulkan &&
        (configured_encoder != vulkan.name || chosen_encoder == &vulkan)) {
      return 0;
    }
    return probe_encoders(prefer_vulkan);
  }

  int probe_encoders(bool prefer_vulkan) {
    // An explicit host choice always wins over a client's Auto preference.
    prefer_vulkan = prefer_vulkan && config::video.encoder.empty();
    const auto preferred_encoder = prefer_vulkan ? vulkan.name : std::string_view {config::video.encoder};
    auto encoder_list = encoders;
    std::vector<encoder_attempt_t> rejected_attempts;
    if (preferred_encoder == vulkan.name) {
      encoder_list.insert(encoder_list.begin(), &vulkan);
    }

    // If we already have a good encoder, check to see if another probe is required
    if (chosen_encoder && chosen_encoder_preferred_vulkan == prefer_vulkan && !(chosen_encoder->flags & ALWAYS_REPROBE) && !platf::needs_encoder_reenumeration()) {
      return 0;
    }

    // Before validation starts: a configured encoder is validated first, and
    // its failures (an unsupported codec, for one) are among those errors.
    BOOST_LOG(info) << "// Testing for available encoders, this may generate errors. You can safely ignore those errors. //"sv;

    // Restart encoder selection
    auto previous_encoder = chosen_encoder;
    chosen_encoder = nullptr;
    active_hevc_mode = config::video.hevc_mode;
    active_av1_mode = config::video.av1_mode;
    last_encoder_probe_supported_ref_frames_invalidation = false;

    auto adjust_encoder_constraints = [&](encoder_t *encoder) {
      // If we can't satisfy both the encoder and codec requirement, prefer the encoder over codec support
      if (active_hevc_mode == 3 && !encoder->hevc[encoder_t::DYNAMIC_RANGE]) {
        BOOST_LOG(warning) << "Encoder ["sv << encoder->name << "] does not support HEVC Main10 on this system"sv;
        active_hevc_mode = 0;
      } else if (active_hevc_mode == 2 && !encoder->hevc[encoder_t::PASSED]) {
        BOOST_LOG(warning) << "Encoder ["sv << encoder->name << "] does not support HEVC on this system"sv;
        active_hevc_mode = 0;
      }

      if (active_av1_mode == 3 && !encoder->av1[encoder_t::DYNAMIC_RANGE]) {
        BOOST_LOG(warning) << "Encoder ["sv << encoder->name << "] does not support AV1 Main10 on this system"sv;
        active_av1_mode = 0;
      } else if (active_av1_mode == 2 && !encoder->av1[encoder_t::PASSED]) {
        BOOST_LOG(warning) << "Encoder ["sv << encoder->name << "] does not support AV1 on this system"sv;
        active_av1_mode = 0;
      }
    };

    if (!preferred_encoder.empty()) {
      // If there is a specific encoder specified, use it if it passes validation
      KITTY_WHILE_LOOP(auto pos = std::begin(encoder_list), pos != std::end(encoder_list), {
        auto encoder = *pos;

        if (encoder->name == preferred_encoder) {
          // Remove the encoder from the list entirely if it fails validation
          const bool expect_failure = previous_encoder && previous_encoder != encoder;
          const bool valid = encoder == &vulkan ? validate_vulkan_encoder(expect_failure) : validate_encoder(*encoder, expect_failure);
          if (!valid) {
            if (encoder == &vulkan) {
              rejected_attempts.push_back({"vulkan", false, "probe_failed"});
            }
            pos = encoder_list.erase(pos);
            break;
          }

          // We will return an encoder here even if it fails one of the codec requirements specified by the user
          adjust_encoder_constraints(encoder);

          chosen_encoder = encoder;
          break;
        }

        pos++;
      });

      if (chosen_encoder == nullptr) {
        BOOST_LOG(error) << "Couldn't find any working encoder matching ["sv << preferred_encoder << ']';
        if (preferred_encoder == vulkan.name && !prefer_vulkan) {
          // An explicitly selected Vulkan test should report failure rather
          // than continuing with a different encoder.
          return -1;
        }
      }
    }

    // If we haven't found an encoder yet, but we want one with specific codec support, search for that now.
    if (chosen_encoder == nullptr && (active_hevc_mode >= 2 || active_av1_mode >= 2)) {
      KITTY_WHILE_LOOP(auto pos = std::begin(encoder_list), pos != std::end(encoder_list), {
        auto encoder = *pos;

        // Remove the encoder from the list entirely if it fails validation
        const bool expect_failure = previous_encoder && previous_encoder != encoder;
        const bool valid = encoder == &vulkan ? validate_vulkan_encoder(expect_failure) : validate_encoder(*encoder, expect_failure);
        if (!valid) {
          pos = encoder_list.erase(pos);
          continue;
        }

        if (!meets_codec_modes(*encoder)) {
          pos++;
          continue;
        }

        chosen_encoder = encoder;
        break;
      });

      if (chosen_encoder == nullptr) {
        BOOST_LOG(error) << "Couldn't find any working encoder that meets HEVC/AV1 requirements"sv;
      }
    }

    // If no encoder was specified or the specified encoder was unusable, keep trying
    // the remaining encoders until we find one that passes validation. Record each
    // hardware encoder we reject here so diagnostics can explain a software fallback.
    if (chosen_encoder == nullptr) {
      KITTY_WHILE_LOOP(auto pos = std::begin(encoder_list), pos != std::end(encoder_list), {
        auto encoder = *pos;

        // If we've used a previous encoder and it's not this one, we expect this encoder to
        // fail to validate. It will use a slightly different order of checks to more quickly
        // eliminate failing encoders.
        const bool expect_failure = previous_encoder && previous_encoder != encoder;
        const bool valid = encoder == &vulkan ? validate_vulkan_encoder(expect_failure) : validate_encoder(*encoder, expect_failure);
        if (!valid) {
          if (encoder->name != "software") {
            rejected_attempts.push_back({std::string {encoder->name}, false, "probe_failed"});
          }
          pos = encoder_list.erase(pos);
          continue;
        }

        // We will return an encoder here even if it fails one of the codec requirements specified by the user
        adjust_encoder_constraints(encoder);

        chosen_encoder = encoder;
        break;
      });
    }

#ifdef HAVE_PYROWAVE
    pyrowave_captures_to_memory = pyrowave_capture_encoder() == &software;
#endif

    if (chosen_encoder == nullptr) {
      const auto output_name {display_device::map_output_name(config::video.output_name)};
      BOOST_LOG(fatal) << "Unable to find display or encoder during startup."sv;
      if (!config::video.adapter_name.empty() || !output_name.empty()) {
        BOOST_LOG(fatal) << "Please ensure your manually chosen GPU and monitor are connected and powered on."sv;
      } else {
        BOOST_LOG(fatal) << "Please check that a display is connected and powered on."sv;
      }
      return -1;
    }

    BOOST_LOG(info);
    BOOST_LOG(info) << "// Ignore any errors mentioned above, they are not relevant. //"sv;
    BOOST_LOG(info);

    chosen_encoder_preferred_vulkan = prefer_vulkan;
    auto &encoder = *chosen_encoder;

    last_encoder_probe_supported_ref_frames_invalidation = (encoder.flags & REF_FRAMES_INVALIDATION);
    last_encoder_probe_supported_yuv444_for_codec[0] = encoder.h264[encoder_t::PASSED] &&
                                                       encoder.h264[encoder_t::YUV444];
    last_encoder_probe_supported_yuv444_for_codec[1] = encoder.hevc[encoder_t::PASSED] &&
                                                       encoder.hevc[encoder_t::YUV444];
    last_encoder_probe_supported_yuv444_for_codec[2] = encoder.av1[encoder_t::PASSED] &&
                                                       encoder.av1[encoder_t::YUV444];

    // Record the selected encoder for the diagnostics endpoint so users can see
    // whether hardware or software encoding is actually in use, and which codecs
    // the chosen encoder supports.
    {
      encoder_status_t status;
      status.probed = true;
      status.encoder = std::string {encoder.name};
      status.hardware = encoder.name != "software";
      status.h264 = encoder.h264[encoder_t::PASSED];
      status.hevc = encoder.hevc[encoder_t::PASSED];
      status.av1 = encoder.av1[encoder_t::PASSED];
      status.attempts = std::move(rejected_attempts);
      status.attempts.push_back({std::string {encoder.name}, true, "selected"});
      status.fell_back_to_software = !status.hardware && status.attempts.size() > 1;
      if (!status.hardware) {
        std::string tried;
        for (const auto &attempt : status.attempts) {
          if (attempt.selected) {
            continue;
          }
          if (!tried.empty()) {
            tried += ", ";
          }
          tried += attempt.name;
        }
        if (tried.empty()) {
          BOOST_LOG(warning) << "Using SOFTWARE video encoding (no hardware encoder was available). "sv
                             << "Expect higher CPU use and latency; check GPU driver/VAAPI/NVENC availability."sv;
        } else {
          BOOST_LOG(warning) << "Using SOFTWARE video encoding: hardware encoder(s) ["sv << tried
                             << "] failed probing. Expect higher CPU use and latency; "sv
                             << "check GPU driver/VAAPI/NVENC availability and permissions."sv;
        }
      }
      std::lock_guard lg {encoder_status_mutex};
      encoder_status_state = std::move(status);
    }

    BOOST_LOG(debug) << "------  h264 ------"sv;
    for (int x = 0; x < encoder_t::MAX_FLAGS; ++x) {
      auto flag = (encoder_t::flag_e) x;
      BOOST_LOG(debug) << encoder_t::from_flag(flag) << (encoder.h264[flag] ? ": supported"sv : ": unsupported"sv);
    }
    BOOST_LOG(debug) << "-------------------"sv;
    BOOST_LOG(info) << "Found H.264 encoder: "sv << encoder.h264.name << " ["sv << encoder.name << ']';

    if (encoder.hevc[encoder_t::PASSED]) {
      BOOST_LOG(debug) << "------  hevc ------"sv;
      for (int x = 0; x < encoder_t::MAX_FLAGS; ++x) {
        auto flag = (encoder_t::flag_e) x;
        BOOST_LOG(debug) << encoder_t::from_flag(flag) << (encoder.hevc[flag] ? ": supported"sv : ": unsupported"sv);
      }
      BOOST_LOG(debug) << "-------------------"sv;

      BOOST_LOG(info) << "Found HEVC encoder: "sv << encoder.hevc.name << " ["sv << encoder.name << ']';
    }

    if (encoder.av1[encoder_t::PASSED]) {
      BOOST_LOG(debug) << "------  av1 ------"sv;
      for (int x = 0; x < encoder_t::MAX_FLAGS; ++x) {
        auto flag = (encoder_t::flag_e) x;
        BOOST_LOG(debug) << encoder_t::from_flag(flag) << (encoder.av1[flag] ? ": supported"sv : ": unsupported"sv);
      }
      BOOST_LOG(debug) << "-------------------"sv;

      BOOST_LOG(info) << "Found AV1 encoder: "sv << encoder.av1.name << " ["sv << encoder.name << ']';
    }

    if (active_hevc_mode == 0) {
      active_hevc_mode = encoder.hevc[encoder_t::PASSED] ? (encoder.hevc[encoder_t::DYNAMIC_RANGE] ? 3 : 2) : 1;
    }

    if (active_av1_mode == 0) {
      active_av1_mode = encoder.av1[encoder_t::PASSED] ? (encoder.av1[encoder_t::DYNAMIC_RANGE] ? 3 : 2) : 1;
    }

    return 0;
  }

  // Linux only declaration
  typedef int (*vaapi_init_avcodec_hardware_input_buffer_fn)(platf::avcodec_encode_device_t *encode_device, AVBufferRef **hw_device_buf);

  util::Either<avcodec_buffer_t, int> vaapi_init_avcodec_hardware_input_buffer(platf::avcodec_encode_device_t *encode_device) {
    avcodec_buffer_t hw_device_buf;

    // If an egl hwdevice
    if (encode_device->data) {
      if (((vaapi_init_avcodec_hardware_input_buffer_fn) encode_device->data)(encode_device, &hw_device_buf)) {
        return -1;
      }

      return hw_device_buf;
    }

    auto render_device = config::video.adapter_name.empty() ? nullptr : config::video.adapter_name.c_str();

    auto status = av_hwdevice_ctx_create(&hw_device_buf, AV_HWDEVICE_TYPE_VAAPI, render_device, nullptr, 0);
    if (status < 0) {
      char string[AV_ERROR_MAX_STRING_SIZE];
      BOOST_LOG(error) << "Failed to create a VAAPI device: "sv << av_make_error_string(string, AV_ERROR_MAX_STRING_SIZE, status);
      return -1;
    }

    return hw_device_buf;
  }

  util::Either<avcodec_buffer_t, int> cuda_init_avcodec_hardware_input_buffer(platf::avcodec_encode_device_t *encode_device) {
    avcodec_buffer_t hw_device_buf;

    auto status = av_hwdevice_ctx_create(&hw_device_buf, AV_HWDEVICE_TYPE_CUDA, nullptr, nullptr, 1 /* AV_CUDA_USE_PRIMARY_CONTEXT */);
    if (status < 0) {
      char string[AV_ERROR_MAX_STRING_SIZE];
      BOOST_LOG(error) << "Failed to create a CUDA device: "sv << av_make_error_string(string, AV_ERROR_MAX_STRING_SIZE, status);
      return -1;
    }

    return hw_device_buf;
  }

  int start_capture_async(capture_thread_async_ctx_t &capture_thread_ctx) {
    return start_capture_async_with_encoder(capture_thread_ctx, chosen_encoder);
  }

  int start_capture_async_with_encoder(capture_thread_async_ctx_t &capture_thread_ctx, const encoder_t *encoder) {
    capture_thread_ctx.encoder_p = encoder;
    capture_thread_ctx.reinit_event.reset();

    capture_thread_ctx.capture_ctx_queue = std::make_shared<safe::queue_t<capture_ctx_t>>(30);

    capture_thread_ctx.capture_thread = std::thread {
      captureThread,
      capture_thread_ctx.capture_ctx_queue,
      std::ref(capture_thread_ctx.display_wp),
      std::ref(capture_thread_ctx.reinit_event),
      std::ref(*capture_thread_ctx.encoder_p)
    };

    return 0;
  }

  void end_capture_async(capture_thread_async_ctx_t &capture_thread_ctx) {
    capture_thread_ctx.capture_ctx_queue->stop();

    capture_thread_ctx.capture_thread.join();
  }

  int start_capture_sync(capture_thread_sync_ctx_t &ctx) {
    std::thread {&captureThreadSync}.detach();
    return 0;
  }

  void end_capture_sync(capture_thread_sync_ctx_t &ctx) {
  }

  platf::mem_type_e map_base_dev_type(AVHWDeviceType type) {
    switch (type) {
      case AV_HWDEVICE_TYPE_VAAPI:
        return platf::mem_type_e::vaapi;
      case AV_HWDEVICE_TYPE_CUDA:
        return platf::mem_type_e::cuda;
      case AV_HWDEVICE_TYPE_VULKAN:
        return platf::mem_type_e::vulkan;
      case AV_HWDEVICE_TYPE_NONE:
        return platf::mem_type_e::system;
      default:
        return platf::mem_type_e::unknown;
    }

    return platf::mem_type_e::unknown;
  }

  platf::pix_fmt_e map_pix_fmt(AVPixelFormat fmt) {
    switch (fmt) {
      case AV_PIX_FMT_VUYX:
        return platf::pix_fmt_e::ayuv;
      case AV_PIX_FMT_XV30:
        return platf::pix_fmt_e::y410;
      case AV_PIX_FMT_YUV420P10:
        return platf::pix_fmt_e::yuv420p10;
      case AV_PIX_FMT_YUV420P:
        return platf::pix_fmt_e::yuv420p;
      case AV_PIX_FMT_NV12:
        return platf::pix_fmt_e::nv12;
      case AV_PIX_FMT_P010:
        return platf::pix_fmt_e::p010;
      default:
        return platf::pix_fmt_e::unknown;
    }

    return platf::pix_fmt_e::unknown;
  }

}  // namespace video
