// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "processor.h"
#include "slot_modulation.h"
#include "string/string_voice.h"

#include <array>
#include <cstdint>
#include <memory>

namespace vital {
  class StringSlot;

  // The per-voice engine of the String oscillator type: each note plucks,
  // picks, strikes, bows or drives (Custom) a string modelled in
  // src/synthesis/effects/string.
  // Its pitch follows the voice, so bends and glides move the string, and a
  // note on a sounding voice adds to what the string plays. Plucked, picked
  // and struck strings reach the slot's body through their excitation.
  class StringSource : public Processor {
    public:
      static constexpr int kVoicesPerProcessor = poly_float::kSize / 2;
      static constexpr mono_float kMaxAmplitude = 1.41421356237f;

      // Amplitude envelope modes (osc_N_string_amp_env).
      enum AmpEnvMode { kStringEnvelope, kEnvelope1, kNumAmpEnvModes };

      enum {
        kReset,
        // Fires on a note-on that is not a legato continuation.
        kRetrigger,
        kVoiceEvent,
        kMidi,
        kVelocity,
        kAmpEnvMode,
        kExcitation,
        kDecay,
        kDamping,
        kBrightness,
        kVelocityBrightness,
        kPosition,
        kStiffness,
        kDetune,
        kNoise,
        kPressure,
        kBowSpeed,
        kRelease,
        kBodyMix,
        // Custom: the impulse and its envelope, then the clock noise and its envelope.
        kImpulseShape,
        kImpulseWidthMode,
        kImpulseWidth,
        kImpulseWidthPeriod,
        kImpulseSkew,
        kImpulsePolarity,
        kImpulseRepeatMode,
        kImpulseRatio,
        kImpulseRate,
        kImpulseAttack,
        kImpulseDecay,
        kImpulseSustain,
        kImpulseRelease,
        kClock,
        kClockLevel,
        kClockDensity,
        kClockJitter,
        kClockVariation,
        kClockPolarity,
        kClockGrain,
        kClockTone,
        kClockPosition,
        kClockBody,
        kClockAttack,
        kClockDecay,
        kClockSustain,
        kClockRelease,
        kTranspose,
        kTune,
        kLevel,
        kPan,
        kDistortionType,
        kDistortionAmount,
        kSecondaryDistortionType,
        kSecondaryDistortionAmount,
        // Restrike damping applies with Repeated notes on Restrike or a fretboard.
        kRepeat,
        kFretboard,
        kRestrikeDamping,
        kNumInputs
      };

      enum {
        kRaw,
        kLevelled,
        // 1 per voice while its string still sounds (String envelope mode only).
        kHold,
        kNumOutputs
      };

      explicit StringSource(std::shared_ptr<StringSlot> slot);

      void process(int num_samples) override;
      Processor* clone() const override { return new StringSource(*this); }
      SlotModulation& modulation() { return modulation_; }

    private:
      struct VoiceState {
        atlas::string_synth::Voice string;
        // The body generation the sounding note started with.
        uint32_t body_generation = 0;
        // The previous block's note, for a ramp across this block.
        float note = 60.0f;
      };

      atlas::string_synth::Controls controls(int lane, float note) const;
      atlas::string_synth::Strike strikeFor(int lane, float velocity, float note);

      std::shared_ptr<StringSlot> slot_;
      std::array<VoiceState, kVoicesPerProcessor> voices_;
      double sample_rate_ = 0.0;
      uint32_t strike_count_ = 0;
      poly_float pan_amplitude_ = 0.0f;
      bool pan_initialized_ = false;
      SlotModulation modulation_;

      JUCE_LEAK_DETECTOR(StringSource)
  };
} // namespace vital
