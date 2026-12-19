// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "multi_filter_core.h"
#include "processor.h"

namespace vital {
  class MultiFilter : public Processor {
    public:
      enum { kAudio, kReset, kMidiCutoff, kResonance, kDriveGain, kBlend, kStyle, kNumInputs };
      MultiFilter() : Processor(kNumInputs, 1) { }
      Processor* clone() const override { return new MultiFilter(*this); }
      void process(int num_samples) override;
      void reset(poly_mask mask) override;
      void hardReset() override;
      void setFxMode(bool fx) { fx_mode_ = fx; }

    private:
      struct Lane {
        MultiFilterCore core;
        double damping = 2, drive = 1, blend = 0;
        bool fresh = true;
        void reset() { core.reset(); fresh = true; }
      };
      Lane lanes_[poly_float::kSize];
      int last_style_ = -1;
      bool fx_mode_ = false;
      JUCE_LEAK_DETECTOR(MultiFilter)
  };
}
