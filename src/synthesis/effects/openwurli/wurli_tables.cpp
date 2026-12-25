// SPDX-License-Identifier: GPL-3.0-or-later
// OpenWurli 0.10.0, tables.rs, variation.rs and generated mechanical data.
#include "wurli_tables.h"

#include <cmath>
#include <cstdint>

namespace openwurli {
  namespace {

    struct Anchor {
      double x;
      double y;
    };

    template <int kSize>
    double interpolateAnchors(const Anchor (&anchors)[kSize], double m) {
      if (m <= anchors[0].x)
        return anchors[0].y;
      if (m >= anchors[kSize - 1].x)
        return anchors[kSize - 1].y;
      for (int i = 0; i < kSize - 1; ++i) {
        const double x0 = anchors[i].x;
        const double y0 = anchors[i].y;
        const double x1 = anchors[i + 1].x;
        const double y1 = anchors[i + 1].y;
        if (m <= x1) {
          const double t = (m - x0) / (x1 - x0);
          return y0 + t * (y1 - y0);
        }
      }
      return 0.0;
    }

    double hashUnit(int midi, uint32_t seed) {
      uint32_t h = 2166136261u;
      h ^= static_cast<uint32_t>(midi);
      h *= 16777619u;
      h ^= seed;
      h *= 16777619u;
      h ^= h >> 16;
      h *= 2654435769u;
      return static_cast<double>(h & 0x00ffffffu) / 16777216.0;
    }
  } // namespace

  double midiToFreq(int midi) {
    // f64::powf(2.0, x) is exp2 in the Rust build (see wurli_math.h).
    return 440.0 * std::exp2((static_cast<double>(midi) - 69.0) / 12.0);
  }

  double fundamentalDecayRate(int midi) {
    return std::fmax(0.005 * std::pow(midiToFreq(midi), 1.22), 3.0);
  }

  double freqDetune(int midi) {
    return 1.0 + detuneUnit(midi) * 0.00173;
  }

  double detuneUnit(int midi) {
    return hashUnit(midi, 0xdead) * 2.0 - 1.0;
  }

  // Retain the relative effect of switching off Atlas's 0.9 register balance.
  double registerTrimDb(int midi) {
    // Re-calibrated 2026-09-23 upstream on the shipping chain at volume 0.5, the least-squares
    // shift over ff and mf renders against C4.
    static constexpr Anchor kAnchors[] = {
      { 36.0, -2.6 }, { 40.0, -0.2 }, { 44.0, -1.6 }, { 48.0, 1.3 }, { 52.0, 0.5 },
      { 56.0, -2.0 }, { 60.0, 0.0 }, { 64.0, 0.7 }, { 68.0, 0.8 }, { 72.0, -0.6 },
      { 76.0, 1.4 }, { 80.0, 2.1 }, { 84.0, 3.6 },
    };
    return interpolateAnchors(kAnchors, static_cast<double>(midi));
  }

} // namespace openwurli
