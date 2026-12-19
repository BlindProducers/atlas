// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

namespace vital {
  // One channel of the four serial Schroeder allpasses. The caller supplies
  // the delay storage. After a reset no tap can read unwritten samples.
  class AllpassFilterCore {
    public:
      static constexpr int kStages = 4;
      static constexpr int kMaxFactor = 8;
      // The longest delay at Atlas's maximum effective rate (8 * 88.2 kHz)
      // and the bottom of the modulated cutoff range is under 35k samples.
      static constexpr int kLength = 36864;
      // Stagger the delay lines across cache sets. All stages and lanes
      // write at the same position, and kLength in bytes is a page multiple.
      static constexpr int kStride = kLength + 80;
      static constexpr int kStorage = kStages * kStride;
      static constexpr double kWetGain = 0.999830894;

      void reset();
      void setRate(int host_rate, int factor);
      // Resonance and damping in [0,1], drive as linear gain.
      double tick(double* memory, double input, double midi, double resonance, double damping, double drive);

      void setCutoff(double midi);
      double tickTuned(double* memory, double input, double resonance, double damping, double drive,
                       const AllpassFilterCore& tuning);

    private:
      struct Stage {
        double previous = 0, high = 0, low = 0;
      };
      Stage stages_[kMaxFactor][kStages] {};
      int rate_ = 0, factor_ = 1, position_ = 0, valid_ = 0;
      double midi_ = -1;
      int delays_[kStages] {};
  };
}
