#pragma once

#include <array>
#include <cmath>
#include <string_view>

namespace egl {
  // The light level that becomes SDR white (BT.2408 graphics white).
  inline constexpr float sdr_white_nits = 203.0f;

  /// The sdr_map value for a source with this peak.
  inline std::array<float, 3> sdr_map(float source_peak_nits) {
    const auto pq = [](double nits) {
      const double y = std::pow(nits / 10000.0, 2610.0 / 16384.0);
      return static_cast<float>(std::pow((3424.0 / 4096.0 + 2413.0 / 128.0 * y) / (1.0 + 2392.0 / 128.0 * y), 2523.0 / 32.0));
    };
    return {pq(source_peak_nits), pq(sdr_white_nits), sdr_white_nits / 10000.0f};
  }

  // game_hdr_rgb() is what the conversion shaders read their pixels through.
  //
  // With sdr_map set, it turns PQ BT.2020 into SDR BT.709 for a client that
  // asked for SDR: the brightest channel is rolled off with the BT.2390 EETF,
  // from the source's peak to SDR white. sdr_map holds the peak and the white
  // in PQ, and the white as a share of 10000 cd/m².
  //
  // With game_hdr_peaks set, it stays PQ. Called only for PQ BT.2020 inputs with a measured HDR display peak. The
  // shoulder starts at half the target luminance and meets it at the source
  // peak. Scaling all linear RGB components equally preserves their ratios.
  inline constexpr std::string_view game_hdr_glsl = R"GLSL(
precision highp float;
uniform vec2 game_hdr_peaks;
uniform vec3 sdr_map;

const float pq_m1 = 2610.0 / 16384.0;
const float pq_m2 = 2523.0 / 32.0;
const float pq_c1 = 3424.0 / 4096.0;
const float pq_c2 = 2413.0 / 128.0;
const float pq_c3 = 2392.0 / 128.0;

vec3 pq_to_light(vec3 pq) {
  vec3 p = pow(clamp(pq, 0.0, 1.0), vec3(1.0 / pq_m2));
  return pow(max(p - pq_c1, vec3(0.0)) / (pq_c2 - pq_c3 * p), vec3(1.0 / pq_m1));
}

float light_to_pq(float light) {
  float y = pow(clamp(light, 0.0, 1.0), pq_m1);
  return pow((pq_c1 + pq_c2 * y) / (1.0 + pq_c3 * y), pq_m2);
}

vec3 sdr_rgb(vec3 pq) {
  const mat3 bt2020_to_bt709 = mat3(
    1.6605, -0.1246, -0.0182,
    -0.5876, 1.1329, -0.1006,
    -0.0728, -0.0083, 1.1187
  );
  vec3 light = max(bt2020_to_bt709 * pq_to_light(pq), vec3(0.0));
  float peak = max(max(light.r, light.g), light.b);
  if (peak > 0.0 && sdr_map.x > sdr_map.y) {
    float level = min(light_to_pq(peak) / sdr_map.x, 1.0);
    float top = sdr_map.y / sdr_map.x;
    float knee = max(1.5 * top - 0.5, 0.0);
    if (level > knee) {
      float t = (level - knee) / (1.0 - knee);
      float t2 = t * t;
      float t3 = t2 * t;
      float mapped = (2.0 * t3 - 3.0 * t2 + 1.0) * knee + (t3 - 2.0 * t2 + t) * (1.0 - knee) + (3.0 * t2 - 2.0 * t3) * top;
      light *= pq_to_light(vec3(mapped * sdr_map.x)).r / peak;
    }
  }
  light = clamp(light / sdr_map.z, 0.0, 1.0);
  return mix(light * 12.92, 1.055 * pow(light, vec3(1.0 / 2.4)) - 0.055, step(vec3(0.0031308), light));
}

vec3 game_hdr_rgb(vec3 pq) {
  if (sdr_map.z > 0.0) {
    return sdr_rgb(pq);
  }
  if (game_hdr_peaks.y <= 0.0) {
    return pq;
  }
  const float m1 = 2610.0 / 16384.0;
  const float m2 = 2523.0 / 32.0;
  const float c1 = 3424.0 / 4096.0;
  const float c2 = 2413.0 / 128.0;
  const float c3 = 2392.0 / 128.0;
  vec3 p = pow(clamp(pq, 0.0, 1.0), vec3(1.0 / m2));
  vec3 linear_rgb = pow(max(p - c1, vec3(0.0)) / (c2 - c3 * p), vec3(1.0 / m1));
  float peak = max(max(linear_rgb.r, linear_rgb.g), linear_rgb.b);
  float knee = game_hdr_peaks.y * 0.5;
  if (peak <= knee) {
    return pq;
  }
  float strength = 1.0 / (game_hdr_peaks.y - knee) - 1.0 / (game_hdr_peaks.x - knee);
  float above = peak - knee;
  float mapped = min(game_hdr_peaks.y, knee + above / (1.0 + strength * above));
  vec3 light = pow(linear_rgb * (mapped / peak), vec3(m1));
  return pow((c1 + c2 * light) / (1.0 + c3 * light), vec3(m2));
}
)GLSL";
}  // namespace egl
