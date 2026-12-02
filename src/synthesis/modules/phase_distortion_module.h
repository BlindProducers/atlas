// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "phase_distortion_source.h"
#include "synth_module.h"

#include <string>

namespace vital {
  // The Phase Distortion oscillator type, after Casio's CZ synthesizers.
  // `prefix` names its controls ("osc_3_pd_"); level, pan and the FM/RM
  // distortion pairs are the slot's shared controls.
  class PhaseDistortionModule : public SynthModule, public SlotModulationTarget {
    public:
      enum {
        kReset,
        kMidi,
        kNumInputs
      };

      enum {
        kRaw,
        kLevelled,
        kNumOutputs
      };

      PhaseDistortionModule(std::string prefix, std::string slot_prefix);
      virtual ~PhaseDistortionModule() { }

      void init() override;
      void setModulatorOutput(int position, Output* output) override {
        source_->modulation().setModulatorOutput(position, output);
      }
      Processor* clone() const override { return new PhaseDistortionModule(*this); }

    protected:
      std::string prefix_;
      std::string slot_prefix_;
      PhaseDistortionSource* source_;

      JUCE_LEAK_DETECTOR(PhaseDistortionModule)
  };
} // namespace vital
