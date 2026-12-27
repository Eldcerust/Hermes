/**
 * @file src/video_colorspace.cpp
 * @brief Definitions for colorspace functions.
 */
// this include
#include "video_colorspace.h"

#include <cstring>

#if defined(__x86_64__) || defined(__i386__)
  #include <immintrin.h>
#endif

// local includes
#include "logging.h"
#include "platform/linux/cuda_pixel.h"
#include "video.h"

extern "C" {
#include <libavutil/frame.h>
#include <libavutil/intreadwrite.h>
#include <libswscale/swscale.h>
}

namespace video {

  bool colorspace_is_hdr(const sunshine_colorspace_t &colorspace) {
    return colorspace.colorspace == colorspace_e::bt2020;
  }

  bool needs_sdr_tone_map(bool hdr_display, const sunshine_colorspace_t &colorspace) {
    return hdr_display && !colorspace_is_hdr(colorspace);
  }

  float sdr_tone_map_peak(unsigned max_display_nits, unsigned max_content_nits) {
    const auto peak = max_display_nits > max_content_nits ? max_display_nits : max_content_nits;
    return peak == 0 || peak > 10000 ? 1000.0f : static_cast<float>(peak);
  }

  sunshine_colorspace_t colorspace_from_client_config(const config_t &config, bool hdr_display) {
    sunshine_colorspace_t colorspace;

    /* See video::config_t declaration for details */

    BOOST_LOG(info) << "Client dynamicRange: " << config.dynamicRange << ", Display is HDR: " << hdr_display << (config.force_sdr ? ", the stream is set to SDR" : "");

    if (config.accepts_hdr() && hdr_display) {
      // Rec. 2020 with ST 2084 perceptual quantizer
      colorspace.colorspace = colorspace_e::bt2020;
    } else {
      switch (config.encoderCscMode >> 1) {
        case 0:
          // Rec. 601
          colorspace.colorspace = colorspace_e::rec601;
          break;

        case 1:
          // Rec. 709
          colorspace.colorspace = colorspace_e::rec709;
          break;

        case 2:
          // Rec. 2020
          colorspace.colorspace = colorspace_e::bt2020sdr;
          break;

        default:
          BOOST_LOG(error) << "Unknown video colorspace in csc, falling back to Rec. 709";
          colorspace.colorspace = colorspace_e::rec709;
          break;
      }
    }

    colorspace.full_range = (config.encoderCscMode & 0x1);

    switch (config.dynamicRange) {
      case 0:
        colorspace.bit_depth = 8;
        break;

      case 1:
        colorspace.bit_depth = 10;
        break;

      default:
        BOOST_LOG(error) << "Unknown dynamicRange value, falling back to 10-bit color depth";
        colorspace.bit_depth = 10;
        break;
    }

    if (colorspace.colorspace == colorspace_e::bt2020sdr && colorspace.bit_depth != 10) {
      BOOST_LOG(error) << "BT.2020 SDR colorspace expects 10-bit color depth, falling back to Rec. 709";
      colorspace.colorspace = colorspace_e::rec709;
    }
    if (hdr_display && config.force_sdr && colorspace.colorspace == colorspace_e::bt2020sdr) {
      // What the tone map makes.
      colorspace.colorspace = colorspace_e::rec709;
    }

    return colorspace;
  }

  avcodec_colorspace_t avcodec_colorspace_from_sunshine_colorspace(const sunshine_colorspace_t &sunshine_colorspace) {
    avcodec_colorspace_t avcodec_colorspace;

    switch (sunshine_colorspace.colorspace) {
      case colorspace_e::rec601:
        // Rec. 601
        avcodec_colorspace.primaries = AVCOL_PRI_SMPTE170M;
        avcodec_colorspace.transfer_function = AVCOL_TRC_SMPTE170M;
        avcodec_colorspace.matrix = AVCOL_SPC_SMPTE170M;
        avcodec_colorspace.software_format = SWS_CS_SMPTE170M;
        break;

      case colorspace_e::rec709:
        // Rec. 709
        avcodec_colorspace.primaries = AVCOL_PRI_BT709;
        avcodec_colorspace.transfer_function = AVCOL_TRC_BT709;
        avcodec_colorspace.matrix = AVCOL_SPC_BT709;
        avcodec_colorspace.software_format = SWS_CS_ITU709;
        break;

      case colorspace_e::bt2020sdr:
        // Rec. 2020
        avcodec_colorspace.primaries = AVCOL_PRI_BT2020;
        assert(sunshine_colorspace.bit_depth == 10);
        avcodec_colorspace.transfer_function = AVCOL_TRC_BT2020_10;
        avcodec_colorspace.matrix = AVCOL_SPC_BT2020_NCL;
        avcodec_colorspace.software_format = SWS_CS_BT2020;
        break;

      case colorspace_e::bt2020:
        // Rec. 2020 with ST 2084 perceptual quantizer
        avcodec_colorspace.primaries = AVCOL_PRI_BT2020;
        assert(sunshine_colorspace.bit_depth == 10);
        avcodec_colorspace.transfer_function = AVCOL_TRC_SMPTE2084;
        avcodec_colorspace.matrix = AVCOL_SPC_BT2020_NCL;
        avcodec_colorspace.software_format = SWS_CS_BT2020;
        break;
    }

    avcodec_colorspace.range = sunshine_colorspace.full_range ? AVCOL_RANGE_JPEG : AVCOL_RANGE_MPEG;

    return avcodec_colorspace;
  }

  const color_t *color_vectors_from_colorspace(const sunshine_colorspace_t &colorspace) {
    return color_vectors_from_colorspace(colorspace.colorspace, colorspace.full_range);
  }

  const color_t *color_vectors_from_colorspace(colorspace_e colorspace, bool full_range) {
    using float2 = float[2];
    auto make_color_matrix = [](float Cr, float Cb, const float2 &range_Y, const float2 &range_UV) -> color_t {
      float Cg = 1.0f - Cr - Cb;

      float Cr_i = 1.0f - Cr;
      float Cb_i = 1.0f - Cb;

      float shift_y = range_Y[0] / 255.0f;
      float shift_uv = range_UV[0] / 255.0f;

      float scale_y = (range_Y[1] - range_Y[0]) / 255.0f;
      float scale_uv = (range_UV[1] - range_UV[0]) / 255.0f;
      return {
        {Cr, Cg, Cb, 0.0f},
        {-(Cr * 0.5f / Cb_i), -(Cg * 0.5f / Cb_i), 0.5f, 0.5f},
        {0.5f, -(Cg * 0.5f / Cr_i), -(Cb * 0.5f / Cr_i), 0.5f},
        {scale_y, shift_y},
        {scale_uv, shift_uv},
      };
    };

    static const color_t colors[] {
      make_color_matrix(0.299f, 0.114f, {16.0f, 235.0f}, {16.0f, 240.0f}),  // BT601 MPEG
      make_color_matrix(0.299f, 0.114f, {0.0f, 255.0f}, {0.0f, 255.0f}),  // BT601 JPEG
      make_color_matrix(0.2126f, 0.0722f, {16.0f, 235.0f}, {16.0f, 240.0f}),  // BT709 MPEG
      make_color_matrix(0.2126f, 0.0722f, {0.0f, 255.0f}, {0.0f, 255.0f}),  // BT709 JPEG
      make_color_matrix(0.2627f, 0.0593f, {16.0f, 235.0f}, {16.0f, 240.0f}),  // BT2020 MPEG
      make_color_matrix(0.2627f, 0.0593f, {0.0f, 255.0f}, {0.0f, 255.0f}),  // BT2020 JPEG
    };

    const color_t *result = nullptr;

    switch (colorspace) {
      case colorspace_e::rec601:
      default:
        result = &colors[0];
        break;
      case colorspace_e::rec709:
        result = &colors[2];
        break;
      case colorspace_e::bt2020:
      case colorspace_e::bt2020sdr:
        result = &colors[4];
        break;
    };

    if (full_range) {
      result++;
    }

    return result;
  }

  const color_t *new_color_vectors_from_colorspace(const sunshine_colorspace_t &colorspace) {
    constexpr auto generate_color_vectors = [](const sunshine_colorspace_t &colorspace) -> color_t {
      double Kr, Kb;
      switch (colorspace.colorspace) {
        case colorspace_e::rec601:
          Kr = 0.299;
          Kb = 0.114;
          break;
        case colorspace_e::rec709:
        default:
          Kr = 0.2126;
          Kb = 0.0722;
          break;
        case colorspace_e::bt2020:
        case colorspace_e::bt2020sdr:
          Kr = 0.2627;
          Kb = 0.0593;
          break;
      }
      double Kg = 1.0 - Kr - Kb;

      double y_mult, y_add;
      double uv_mult, uv_add;

      // "Matrix coefficients" section of ITU-T H.273
      if (colorspace.full_range) {
        y_mult = (1 << colorspace.bit_depth) - 1;
        y_add = 0;
        uv_mult = (1 << colorspace.bit_depth) - 1;
        uv_add = (1 << (colorspace.bit_depth - 1));
      } else {
        y_mult = (1 << (colorspace.bit_depth - 8)) * 219;
        y_add = (1 << (colorspace.bit_depth - 8)) * 16;
        uv_mult = (1 << (colorspace.bit_depth - 8)) * 224;
        uv_add = (1 << (colorspace.bit_depth - 8)) * 128;
      }

      // For rounding
      y_add += 0.5;
      uv_add += 0.5;

      color_t color_vectors;

      color_vectors.color_vec_y[0] = Kr * y_mult;
      color_vectors.color_vec_y[1] = Kg * y_mult;
      color_vectors.color_vec_y[2] = Kb * y_mult;
      color_vectors.color_vec_y[3] = y_add;

      color_vectors.color_vec_u[0] = -0.5 * Kr / (1.0 - Kb) * uv_mult;
      color_vectors.color_vec_u[1] = -0.5 * Kg / (1.0 - Kb) * uv_mult;
      color_vectors.color_vec_u[2] = 0.5 * uv_mult;
      color_vectors.color_vec_u[3] = uv_add;

      color_vectors.color_vec_v[0] = 0.5 * uv_mult;
      color_vectors.color_vec_v[1] = -0.5 * Kg / (1.0 - Kr) * uv_mult;
      color_vectors.color_vec_v[2] = -0.5 * Kb / (1.0 - Kr) * uv_mult;
      color_vectors.color_vec_v[3] = uv_add;

      // Unused
      color_vectors.range_y[0] = 1;
      color_vectors.range_y[1] = 0;
      color_vectors.range_uv[0] = 1;
      color_vectors.range_uv[1] = 0;

      return color_vectors;
    };

    static constexpr color_t colors[] = {
      generate_color_vectors({colorspace_e::rec601, false, 8}),
      generate_color_vectors({colorspace_e::rec601, true, 8}),
      generate_color_vectors({colorspace_e::rec601, false, 10}),
      generate_color_vectors({colorspace_e::rec601, true, 10}),
      generate_color_vectors({colorspace_e::rec709, false, 8}),
      generate_color_vectors({colorspace_e::rec709, true, 8}),
      generate_color_vectors({colorspace_e::rec709, false, 10}),
      generate_color_vectors({colorspace_e::rec709, true, 10}),
      generate_color_vectors({colorspace_e::bt2020, false, 8}),
      generate_color_vectors({colorspace_e::bt2020, true, 8}),
      generate_color_vectors({colorspace_e::bt2020, false, 10}),
      generate_color_vectors({colorspace_e::bt2020, true, 10}),
    };

    const color_t *result = nullptr;

    switch (colorspace.colorspace) {
      case colorspace_e::rec601:
        result = &colors[0];
        break;
      case colorspace_e::rec709:
      default:
        result = &colors[4];
        break;
      case colorspace_e::bt2020:
      case colorspace_e::bt2020sdr:
        result = &colors[8];
        break;
    }

    if (colorspace.bit_depth == 10) {
      result += 2;
    }
    if (colorspace.full_range) {
      result += 1;
    }

    return result;
  }
#if defined(__x86_64__) || defined(__i386__)
  struct rgb10x8_t {
    __m256 r, g, b;
  };

  [[gnu::target("avx2")]] static rgb10x8_t unpack_rgb10x8(const std::uint8_t *source, bool bgr) {
    const auto packed = _mm256_loadu_si256(reinterpret_cast<const __m256i *>(source));
    const auto mask = _mm256_set1_epi32(1023);
    const auto max_rgb = _mm256_set1_ps(1023.0f);
    const auto low = _mm256_div_ps(_mm256_cvtepi32_ps(_mm256_and_si256(packed, mask)), max_rgb);
    const auto green = _mm256_div_ps(_mm256_cvtepi32_ps(_mm256_and_si256(_mm256_srli_epi32(packed, 10), mask)), max_rgb);
    const auto high = _mm256_div_ps(_mm256_cvtepi32_ps(_mm256_and_si256(_mm256_srli_epi32(packed, 20), mask)), max_rgb);
    return bgr ? rgb10x8_t {low, green, high} : rgb10x8_t {high, green, low};
  }

  [[gnu::target("avx2")]] static __m256 chroma_average_x8(__m256 top, __m256 bottom) {
    // Duplicate each 2×2 average into the two corresponding luma lanes.
    // Keep the scalar path's addition order before rounding the code.
    const auto left_top = _mm256_permute_ps(top, _MM_SHUFFLE(2, 2, 0, 0));
    const auto right_top = _mm256_permute_ps(top, _MM_SHUFFLE(3, 3, 1, 1));
    const auto left_bottom = _mm256_permute_ps(bottom, _MM_SHUFFLE(2, 2, 0, 0));
    const auto right_bottom = _mm256_permute_ps(bottom, _MM_SHUFFLE(3, 3, 1, 1));
    const auto sum = _mm256_add_ps(_mm256_add_ps(_mm256_add_ps(left_top, right_top), left_bottom), right_bottom);
    return _mm256_mul_ps(sum, _mm256_set1_ps(0.25f));
  }

  [[gnu::target("avx2")]] static __m256i rgb10x8_to_p010(const cuda::pixel::vec4_t &row, const rgb10x8_t &rgb) {
    const auto r = _mm256_mul_ps(rgb.r, _mm256_set1_ps(row.x));
    const auto g = _mm256_mul_ps(rgb.g, _mm256_set1_ps(row.y));
    const auto b = _mm256_mul_ps(rgb.b, _mm256_set1_ps(row.z));
    const auto code = _mm256_add_ps(_mm256_add_ps(_mm256_add_ps(r, g), b), _mm256_set1_ps(row.w));
    const auto clamped = _mm256_min_ps(_mm256_max_ps(code, _mm256_setzero_ps()), _mm256_set1_ps(1023.0f));
    return _mm256_slli_epi32(_mm256_cvttps_epi32(clamped), 6);
  }

  [[gnu::target("avx2")]] static void store_p010x8(std::uint8_t *out, __m256i codes) {
    const auto packed = _mm_packus_epi32(_mm256_castsi256_si128(codes), _mm256_extracti128_si256(codes, 1));
    _mm_storeu_si128(reinterpret_cast<__m128i *>(out), packed);
  }

  [[gnu::target("avx2")]] static void convert_rgb10_rows_avx2(
    const std::uint8_t *top, const std::uint8_t *bottom, std::uint8_t *y_top,
    std::uint8_t *y_bottom, std::uint8_t *uv, int width, bool bgr, const cuda::pixel::matrix_t &matrix
  ) {
    for (int x = 0; x < width; x += 8) {
      const auto upper = unpack_rgb10x8(top + x * 4, bgr);
      const auto lower = unpack_rgb10x8(bottom + x * 4, bgr);
      store_p010x8(y_top + x * 2, rgb10x8_to_p010(matrix.y, upper));
      store_p010x8(y_bottom + x * 2, rgb10x8_to_p010(matrix.y, lower));
      const rgb10x8_t chroma {
        chroma_average_x8(upper.r, lower.r),
        chroma_average_x8(upper.g, lower.g),
        chroma_average_x8(upper.b, lower.b)
      };
      const auto u = rgb10x8_to_p010(matrix.u, chroma);
      const auto v = rgb10x8_to_p010(matrix.v, chroma);
      store_p010x8(uv + x * 2, _mm256_blend_epi32(u, v, 0xaa));
    }
  }
#endif

  void rgb10_to_p010(const std::uint8_t *rgb, int stride, bool bgr, AVFrame &output, const sunshine_colorspace_t &colorspace) {
    using namespace cuda::pixel;
    matrix_t matrix;
    static_assert(sizeof(matrix) == sizeof(color_t));
    std::memcpy(&matrix, new_color_vectors_from_colorspace(colorspace), sizeof(matrix));

    int vector_width = 0;
#if defined(__x86_64__) || defined(__i386__)
    if (__builtin_cpu_supports("avx2")) {
      vector_width = output.width & ~7;
    }
#endif
    const auto layout = bgr ? layout_e::bgr10 : layout_e::rgb10;
    const auto p010 = [](const vec4_t &row, rgb_t sample) {
      return store<std::uint16_t>(quantize(encode(row, sample), 1023));
    };
    for (int y = 0; y < output.height; y += 2) {
      const auto *top = rgb + y * stride;
      const auto *bottom = top + stride;
      auto *y_top = output.data[0] + y * output.linesize[0];
      auto *y_bottom = y_top + output.linesize[0];
      auto *uv = output.data[1] + (y / 2) * output.linesize[1];

#if defined(__x86_64__) || defined(__i386__)
      if (vector_width != 0) {
        convert_rgb10_rows_avx2(top, bottom, y_top, y_bottom, uv, vector_width, bgr, matrix);
      }
#endif
      for (int x = vector_width; x < output.width; x += 2) {
        const auto tl = unpack(layout, AV_RL32(top + x * 4));
        const auto tr = unpack(layout, AV_RL32(top + x * 4 + 4));
        const auto bl = unpack(layout, AV_RL32(bottom + x * 4));
        const auto br = unpack(layout, AV_RL32(bottom + x * 4 + 4));
        const auto chroma = average(tl, tr, bl, br);
        AV_WL16(y_top + x * 2, p010(matrix.y, tl));
        AV_WL16(y_top + x * 2 + 2, p010(matrix.y, tr));
        AV_WL16(y_bottom + x * 2, p010(matrix.y, bl));
        AV_WL16(y_bottom + x * 2 + 2, p010(matrix.y, br));
        AV_WL16(uv + x * 2, p010(matrix.u, chroma));
        AV_WL16(uv + x * 2 + 2, p010(matrix.v, chroma));
      }
    }
  }
}  // namespace video
