/* Copyright 2013-2019 Matt Tytel
 *
 * vital is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * vital is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with vital.  If not, see <http://www.gnu.org/licenses/>.
 */

#pragma once

#include "processor.h"
#include "synth_constants.h"

namespace vital {

  class PortamentoSlope : public Processor {
    public:
      static constexpr float kMinPortamentoTime = 0.001f;

      enum {
        kTarget,
        kSource,
        kPortamentoForce,
        kPortamentoScale,
        kRunSeconds,
        kSlopePower,
        kReset,
        kNumNotesPressed,
        kIndependent,
        kSlotTime,
        kSlotScale = kSlotTime + kNumOscillators,
        kSlotSource = kSlotScale + kNumOscillators,
        kNumInputs = kSlotSource + kNumOscillators
      };

      enum { kVoice, kSlot, kNumOutputs = kSlot + kNumOscillators };

      PortamentoSlope();
      virtual ~PortamentoSlope() { }

      virtual Processor* clone() const override {
        return new PortamentoSlope(*this);
      }

      virtual void process(int num_samples) override;

    private:
      poly_float advance(poly_float& position, poly_float source, poly_float seconds, bool scale,
                         poly_mask reset, poly_mask skip, int num_samples) const;

      poly_float position_ = 0.0f;
      poly_float slot_positions_[kNumOscillators] {};
      poly_float slot_sources_[kNumOscillators] {};
      bool independent_ = false;

      JUCE_LEAK_DETECTOR(PortamentoSlope)
  };
} // namespace vital

