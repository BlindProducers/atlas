// SPDX-License-Identifier: GPL-3.0-or-later
#include "allpass_filter_core.h"
#include "band_reject_core.h"

#include <algorithm>
#include <cmath>

namespace vital {
  void AllpassFilterCore::reset() {
    position_ = valid_ = 0;
    for (auto& phase : stages_)
      for (auto& stage : phase)
        stage = {};
  }

  void AllpassFilterCore::setRate(int host_rate, int factor) {
    if (rate_ == host_rate && factor_ == factor)
      return;
    rate_ = host_rate;
    factor_ = std::clamp(factor, 1, kMaxFactor);
    midi_ = -1;
    reset();
  }

  double AllpassFilterCore::tick(double* memory, double input, double midi, double resonance,
                                 double damping, double drive) {
    setCutoff(midi);
    return tickTuned(memory, input, resonance, damping, drive, *this);
  }

  void AllpassFilterCore::setCutoff(double midi) {
    midi = std::clamp(midi, 0.0, BandRejectCore::kSemitones);
    if (midi != midi_) {
      midi_ = midi;
      constexpr double ratios[kStages] = { 0.163313, 0.247417, 0.320021, 0.403500 };
      const double hz = BandRejectCore::kMinCutoff * BandRejectCore::exp2(midi / 12);
      for (int i = 0; i < kStages; ++i) {
        const int delay = static_cast<int>(ratios[i] * rate_ / hz + 0.8);
        delays_[i] = factor_ * std::clamp(delay, 1, std::min(16383, kLength / factor_));
      }
    }
  }

  double AllpassFilterCore::tickTuned(double* memory, double input, double resonance, double damping,
                                      double drive, const AllpassFilterCore& tuning) {
    // Round the delays at the host rate, then run each oversampled phase
    // independently to preserve the same feedback and damping response.
    auto& phase = stages_[position_ % factor_];
    const double g = 0.99 * resonance;
    const double x = std::clamp(input * drive, -1.5, 1.5);
    double u = x - x * x * x * 0.148148148148148;
    for (int i = 0; i < kStages; ++i) {
      auto& s = phase[i];
      int read = position_ - tuning.delays_[i];
      if (read < 0)
        read += kLength;
      const double tap = valid_ >= tuning.delays_[i] ? memory[read] : 0;
      s.high = 0.99 * (tap - s.previous + s.high);
      s.previous = tap;
      // At full damping the reference would hold the last sample forever
      // if automated there. Clear it to match a fresh start at 100%.
      s.low = damping >= 1 ? 0 : s.low + (1 - damping) * (s.high - s.low);
      const double y = s.low - g * u;
      memory[position_] = u + g * y;
      u = y;
      memory += kStride;
    }
    valid_ = std::min(valid_ + 1, kLength);
    if (++position_ == kLength)
      position_ = 0;
    return std::clamp(kWetGain * u, -4.0, 4.0);
  }
}
