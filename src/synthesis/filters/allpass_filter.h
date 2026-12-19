// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "allpass_filter_core.h"
#include "processor.h"

#include <atomic>
#include <memory>
#include <mutex>
#include <vector>

namespace vital {
  class AllpassFilter : public Processor {
    public:
      enum { kAudio, kReset, kMidiCutoff, kResonance, kDriveGain, kBlend, kNumInputs };
      AllpassFilter();
      AllpassFilter(const AllpassFilter& other);
      ~AllpassFilter() override;
      Processor* clone() const override { return new AllpassFilter(*this); }
      void process(int num_samples) override;
      void reset(poly_mask mask) override;
      void hardReset() override;
      void setFxMode(bool fx) { fx_mode_ = fx; }

      // Called with processing stopped, like ReverbFilter's delay storage.
      void setMemory(bool reserve);
      bool takeMemoryRequest() { return shared_->requested.exchange(false, std::memory_order_acq_rel); }

    private:
      struct Shared {
        std::mutex mutex;
        std::vector<AllpassFilter*> copies;
        std::atomic<bool> requested { false };
        bool reserved = true;
      };
      struct Lane {
        AllpassFilterCore core;
        double resonance = 0, drive = 1, damping = 0;
        bool fresh = true;
        void reset() { core.reset(); fresh = true; }
      };
      void registerCopy();
      void reserveLanes();
      std::shared_ptr<Shared> shared_;
      std::unique_ptr<double[]> memory_;
      Lane lanes_[poly_float::kSize];
      bool fx_mode_ = false;
      JUCE_LEAK_DETECTOR(AllpassFilter)
  };
}
