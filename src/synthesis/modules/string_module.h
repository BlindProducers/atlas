// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "slot_modulation.h"
#include "synth_module.h"

#include <memory>
#include <string>

namespace vital {
  class StringSlot;
  class StringSource;

  // The String oscillator type: a plucked, picked, struck or bowed string.
  // `prefix` names its controls ("osc_3_string_"); level, pan and the RM
  // distortion pairs are the slot's shared controls.
  class StringModule : public SynthModule, public SlotModulationTarget {
    public:
      enum {
        kReset,
        kRetrigger,
        kVoiceEvent,
        kMidi,
        kVelocity,
        kNumInputs
      };

      enum {
        kRaw,
        kLevelled,
        kHold,
        kNumOutputs
      };

      StringModule(std::string prefix, std::shared_ptr<StringSlot> slot, std::string slot_prefix);
      virtual ~StringModule() { }

      void init() override;
      void setModulatorOutput(int position, Output* output) override;
      Processor* clone() const override { return new StringModule(*this); }

    protected:
      std::string prefix_;
      std::string slot_prefix_;
      StringSource* source_;

      JUCE_LEAK_DETECTOR(StringModule)
  };
} // namespace vital
