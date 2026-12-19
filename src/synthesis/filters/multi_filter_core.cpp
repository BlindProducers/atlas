// SPDX-License-Identifier: GPL-3.0-or-later
#include "multi_filter_core.h"
#include "band_reject_core.h"

#include <algorithm>
#include <cmath>
#include <cfloat>

namespace vital {
  double MultiFilterCore::damping(double resonance) {
    // Keep the entire knob active. Above 80% taper toward Q = 16 so a
    // held note still decays at maximum resonance.
    const double r = std::clamp(resonance, 0.0, 1.0);
    constexpr double knee = 0.8;
    if (r <= knee)
      return 2 * (1 - std::sqrt(std::sqrt(r)));
    const double start = 2 * (1 - std::sqrt(std::sqrt(knee)));
    return start + (1.0 / 16 - start) * ((r - knee) / (1 - knee));
  }

  void MultiFilterCore::reset() {
    a_ = {};
    b_ = {};
  }

  void MultiFilterCore::flushDenormals() {
    for (auto* s : { &a_, &b_ }) {
      if (std::abs(s->low) < DBL_MIN) s->low = 0;
      if (std::abs(s->band) < DBL_MIN) s->band = 0;
      if (std::abs(s->previous) < DBL_MIN) s->previous = 0;
    }
  }

  void MultiFilterCore::Coefficients::set(double position, double sample_rate) {
    if (knob == position && rate == sample_rate)
      return;
    knob = position;
    rate = sample_rate;
    const double hz = BandRejectCore::kMinCutoff * BandRejectCore::exp2(BandRejectCore::kOctaves * knob);
    // Keep the full measured knob range at 44.1 kHz (its top is 22.094 kHz).
    // Bound the series argument at lower rates.
    const double angle = std::min(3.141592653589793 * (hz / (2 * rate)), 0.8);
    const double sine = BandRejectCore::sin(angle);
    f = 2 * sine;
    // The single-step fallback is only reachable when f^2 + 2*f*k >= 4
    // for some damping k <= 2.
    if (f * f + 4 * f >= 4) {
      const double cosine = BandRejectCore::cos(angle);
      f1 = f * cosine;
      k1 = 1 / f1;
      low_gain = 0.5 * sine / cosine;
      high_gain = 0.25 * (cosine - sine) * (cosine + sine);
      band_gain = 0.5 * cosine;
    }
  }

  double MultiFilterCore::Section::process(double input, const Coefficients& c, double k,
                                           Weights weights, bool one_pole) {
    // Each stage saturates its own input, including the second in a pair.
    const double u = std::clamp(input, -1.5, 1.5);
    const double x = u - u * u * u * 0.148148148148148;
    if (!one_pole && c.f * c.f + 2 * c.f * k >= 4) {
      const double l = low, h = x - l - c.k1 * band;
      band += c.f1 * h;
      low += c.f1 * band;
      return weights.mix(l + c.low_gain * band, c.high_gain * h, c.band_gain * band);
    }
    auto halfStep = [&] {
      const double l = low;
      if (one_pole) {
        low += c.f * (x - l);
        return weights.mix(l, x - l, 0);
      }
      const double h = x - l - k * band;
      band += c.f * h;
      low += c.f * band;
      return weights.mix(l, h, band);
    };
    const double first = halfStep();
    const double second = halfStep();
    const double result = 0.25 * previous + 0.5 * first + 0.25 * second;
    previous = second;
    return result;
  }

  double MultiFilterCore::tick(int style, double input, double midi, double rate, double k,
                               double drive, double blend) {
    setCutoff(style, midi, rate, blend);
    return tickTuned(style, input, k, drive, blend, *this);
  }

  void MultiFilterCore::setCutoff(int style, double midi, double rate, double blend) {
    const double knob = std::clamp(midi / BandRejectCore::kSemitones, 0.0, 1.0);
    first_.set(knob, rate);
    if (!isMorph(style))
      second_.set(std::clamp(knob - 0.5 + 0.93567 * (0.5 * blend), 0.0, 1.0), rate);
  }

  double MultiFilterCore::tickTuned(int style, double input, double k, double drive, double blend,
                                    const MultiFilterCore& tuning) {
    constexpr Weights low{1, 0, 0}, high{0, 1, 0}, band{0, 0, 1}, peak{1, 1, 1}, notch{1, 1, 0};
    if (!isMorph(style)) {
      struct Pair { Weights a, b; };
      static constexpr Pair pairs[] = {
        {low, high}, {low, high}, {low, band}, {low, peak}, {low, notch}, {high, band}, {high, peak},
        {high, notch}, {band, peak}, {band, notch}, {peak, peak}, {peak, notch}, {notch, notch}
      };
      static_assert(sizeof(pairs) / sizeof(Pair) == kLBH12);
      const auto& pair = pairs[style];
      const bool fixed_notch = style == kLN12 || style == kHN12 || style == kBN12 || style == kPN12;
      const double y = a_.process(input * drive, tuning.first_, k, pair.a, style == kLH6);
      return b_.process(y, tuning.second_, fixed_notch ? 2 : k, pair.b, style == kLH6);
    }

    // Morph the taps of the same state variable filter. The 24 dB styles
    // apply the same morph twice, with a more damped second stage.
    static constexpr Weights stops[][3] = {
      {low, band, high}, {low, peak, high}, {low, notch, high}, {band, peak, notch}
    };
    const auto* row = stops[(style - kLBH12) / 2];
    const int start = blend > 1 ? 1 : 0;
    const auto a = row[start], b = row[start + 1];
    const double t = blend - start;
    const Weights w{a.low + t * (b.low - a.low), a.high + t * (b.high - a.high), a.band + t * (b.band - a.band)};
    const double y = a_.process(input * drive, tuning.first_, k, w, false);
    return (style - kLBH12) % 2 ? b_.process(y, tuning.first_, 1 + k * k * 0.25, w, false) : y;
  }
}
