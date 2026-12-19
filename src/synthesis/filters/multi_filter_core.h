// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

namespace vital {
  // One channel of the Multi model. Order matches the Multi group in
  // Alessio Scala's measured filter JSFX (types 18 through 38).
  class MultiFilterCore {
    public:
      enum Style {
        kLH6, kLH12, kLB12, kLP12, kLN12, kHB12, kHP12, kHN12, kBP12, kBN12, kPP12, kPN12, kNN12,
        kLBH12, kLBH24, kLPH12, kLPH24, kLNH12, kLNH24, kBPN12, kBPN24, kNumStyles
      };
      static bool isMorph(int style) { return style >= kLBH12; }
      static double damping(double resonance);
      // The reference's fully wet level at unity output gain.
      static constexpr double kWetGain = 0.999830894;
      void reset();
      void flushDenormals();
      // Blend is Atlas's 0..2. Drive is a linear gain.
      double tick(int style, double input, double midi, double rate, double damping, double drive, double blend);

      // A lane can borrow another lane's tuning without sharing signal state.
      void setCutoff(int style, double midi, double rate, double blend);
      double tickTuned(int style, double input, double damping, double drive, double blend,
                       const MultiFilterCore& tuning);

    private:
      struct Coefficients {
        double knob = -1, rate = 0, f = 0;
        double f1 = 0, k1 = 0, low_gain = 0, high_gain = 0, band_gain = 0;
        void set(double position, double sample_rate);
      };
      struct Weights {
        double low, high, band;
        double mix(double l, double h, double b) const { return low * l + high * h + band * b; }
      };
      struct Section {
        double low = 0, band = 0, previous = 0;
        double process(double input, const Coefficients& c, double damping, Weights weights, bool one_pole);
      };
      Coefficients first_, second_;
      Section a_, b_;
  };
}
