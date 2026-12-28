/**
 * @file tests/unit/platform/sdr_tone_map_reference.h
 * @brief The HDR to SDR conversion in double precision, which the OpenGL and CUDA ones are checked against.
 */
#pragma once

#include <algorithm>
#include <array>
#include <cmath>

namespace {
  inline double pq_from_nits(double nits) {
    const double y = std::pow(nits / 10000, 2610.0 / 16384);
    return std::pow((3424.0 / 4096 + 2413.0 / 128 * y) / (1 + 2392.0 / 128 * y), 2523.0 / 32);
  }

  inline double nits_from_pq(double pq) {
    const double p = std::pow(pq, 32.0 / 2523);
    return 10000 * std::pow(std::max(p - 3424.0 / 4096, 0.0) / (2413.0 / 128 - 2392.0 / 128 * p), 16384.0 / 2610);
  }

  /// PQ BT.2020 to sRGB-coded BT.709, rolled off from `source` nits (BT.2390).
  inline std::array<double, 3> sdr_reference(const std::array<double, 3> &pq, double source) {
    constexpr double white = 203;
    const double r = nits_from_pq(pq[0]), g = nits_from_pq(pq[1]), b = nits_from_pq(pq[2]);
    std::array<double, 3> light {
      std::max(1.6605 * r - .5876 * g - .0728 * b, 0.0),
      std::max(-.1246 * r + 1.1329 * g - .0083 * b, 0.0),
      std::max(-.0182 * r - .1006 * g + 1.1187 * b, 0.0),
    };
    const double peak = std::max({light[0], light[1], light[2]});
    const double source_pq = pq_from_nits(source), white_pq = pq_from_nits(white);
    double scale = 1;
    if (peak > 0 && source_pq > white_pq) {
      const double level = std::min(pq_from_nits(std::min(peak, 10000.0)) / source_pq, 1.0);
      const double top = white_pq / source_pq, knee = std::max(1.5 * top - .5, 0.0);
      if (level > knee) {
        const double t = (level - knee) / (1 - knee), t2 = t * t, t3 = t2 * t;
        const double mapped = (2 * t3 - 3 * t2 + 1) * knee + (t3 - 2 * t2 + t) * (1 - knee) + (3 * t2 - 2 * t3) * top;
        scale = nits_from_pq(mapped * source_pq) / peak;
      }
    }
    for (auto &c : light) {
      const double l = std::clamp(c * scale / white, 0.0, 1.0);
      c = l <= .0031308 ? 12.92 * l : 1.055 * std::pow(l, 1 / 2.4) - .055;
    }
    return light;
  }
}  // namespace
