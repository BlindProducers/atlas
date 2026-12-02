// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "iir_halfband_decimator.h"
#include "processor.h"
#include "slot_modulation.h"
#include "utils.h"

#include <array>

namespace vital {
  // The per-voice engine of the Phase Distortion oscillator type, after
  // Casio's CZ synthesizers: a cosine read through a bent phase. Each voice
  // plays one or two lines, and each line can alternate two waves cycle by
  // cycle. One poly_float holds line 1 and line 2 of two voices
  // (lanes: voice 1 line 1, voice 1 line 2, voice 2 line 1, voice 2 line 2),
  // so both lines of both voices render in one pass. The lines render at
  // twice the engine's rate and a half-band decimator brings them down.
  // Each wave's shape is described in shapeFor.
  class PhaseDistortionSource : public Processor {
    public:
      static_assert(poly_float::kSize == 4, "one poly_float holds two lines of two voices");
      static constexpr int kVoicesPerProcessor = poly_float::kSize / 2;
      static constexpr mono_float kMaxAmplitude = 1.41421356237f;
      static constexpr int kOversample = 2;
      static constexpr int kMaxSegments = 4;
      static constexpr int kMaxWindowSegments = 2;

      enum Wave {
        kSaw,
        kSquare,
        kPulse,
        kDoubleSine,
        kSawPulse,
        kResonantSaw,
        kResonantTriangle,
        kResonantTrapezoid,
        kNumWaves
      };

      enum Lines {
        kLine1,
        kLine1Doubled,
        kBothLines,
        kNumLines
      };

      enum LineModulation {
        kModulationOff,
        kRing,
        kNoise,
        kNumLineModulations
      };

      enum {
        kReset,
        kMidi,
        kLines,
        kModulation,
        kLine1Wave,
        kLine1SecondWave,
        kLine1Brightness,
        kLine1Level,
        kLine2Wave,
        kLine2SecondWave,
        kLine2Brightness,
        kLine2Level,
        kLine2Transpose,
        kLine2Detune,
        kTranspose,
        kTune,
        kRandomPhase,
        kLevel,
        kPan,
        kDistortionType,
        kDistortionAmount,
        kSecondaryDistortionType,
        kSecondaryDistortionAmount,
        kNumInputs
      };

      enum {
        kRaw,
        kLevelled,
        kNumOutputs
      };

      // A ramp across the cycle: clamp((x - start) * inverse_length, 0, 1),
      // times `rise`. The bend adds its ramps as they are; the window adds
      // them through a smoothstep, so it never has a corner.
      struct Ramp {
        float start = 0.0f;
        float inverse_length = 0.0f;
        float rise = 0.0f;
      };

      // One wave at one setting. Across a cycle (x from 0 to 1) it reads
      //   window(x) * (cos(2 pi bend(x)) - 1) + offset,
      // where the bend is the sum of its ramps and the window is window_base
      // plus its ramps: the wave without its DC, at its loudness-matched
      // level.
      struct Shape {
        std::array<Ramp, kMaxSegments> bend {};
        std::array<Ramp, kMaxWindowSegments> window {};
        float window_base = 1.0f;
        float offset = 0.0f;
        int segments = 0;
        int window_segments = 0;
      };

      PhaseDistortionSource();

      void process(int num_samples) override;
      Processor* clone() const override { return new PhaseDistortionSource(*this); }
      SlotModulation& modulation() { return modulation_; }

    private:
      // `wave` at `brightness` (0 to 1) for a line whose frequency is `ratio`
      // of the oversampled rate. The bend's steepest part, the resonance and
      // the fade-in are limited by pitch, so high notes stay clean.
      static Shape shapeFor(int wave, float brightness, float ratio);

      // Shape in SIMD form, a lane each.
      struct LaneRamp {
        poly_float start;
        poly_float inverse_length;
        poly_float rise;
      };

      struct LaneShapes {
        LaneRamp bend[kMaxSegments];
        LaneRamp window[kMaxWindowSegments];
        poly_float window_base;
        poly_float offset;
      };

      // Calls f with the same value of each LaneShapes, for every value.
      template <typename F, typename... Shapes>
      static void forEachValue(F&& f, Shapes&... shapes) {
        for (int i = 0; i < kMaxSegments; ++i) {
          f(shapes.bend[i].start...);
          f(shapes.bend[i].inverse_length...);
          f(shapes.bend[i].rise...);
        }
        for (int i = 0; i < kMaxWindowSegments; ++i) {
          f(shapes.window[i].start...);
          f(shapes.window[i].inverse_length...);
          f(shapes.window[i].rise...);
        }
        f(shapes.window_base...);
        f(shapes.offset...);
      }

      // What a lane's shape was last computed from, to skip unchanged ones.
      struct ShapeKey {
        int wave = -1;
        float brightness = -1.0f;
        float ratio = -1.0f;
        int segments = 0;
        int window_segments = 0;
      };

      struct BlockSettings;
      void updateShapes(const BlockSettings& settings, poly_mask reset_mask, int oversampled_count);
      template <int kSegments, int kWindowSegments>
      void render(const BlockSettings& settings, const SlotModulation::Block& slot_modulation, int count,
                  poly_float increment_delta, poly_float gain_delta);
      void selectShapes(poly_mask lanes, int oversampled_index);
      void resetLanes(poly_mask reset_mask, float random_phase_voice_0, float random_phase_voice_1);

      // For each lane's first [0] and second [1] wave: the shapes at the end
      // of the last block, at the start of this one, and how far each moves
      // per oversampled sample.
      LaneShapes end_[2];
      LaneShapes begin_[2];
      LaneShapes delta_[2];
      std::array<std::array<ShapeKey, poly_float::kSize>, 2> keys_ {};
      // Each wave's own offset; the line plays their average.
      poly_float wave_offsets_[2] = { 0.0f, 0.0f };
      // The shape each lane plays now, and how it moves.
      LaneShapes current_;
      LaneShapes current_delta_;
      int segments_ = 2;
      int window_segments_ = 0;

      poly_float phase_ = 0.0f;
      poly_float increment_ = 0.0f;
      // Lanes playing their second wave this cycle.
      poly_mask second_ = 0;
      // Line 2's rate under noise modulation, redrawn every half cycle.
      poly_float noise_rate_ = 1.0f;
      poly_float line_gain_ = 0.0f;
      bool shapes_initialized_ = false;

      // Half-band decimator state (IirHalfbandDecimator's sharp taps), lanes
      // voice 1 even, voice 1 odd, voice 2 even, voice 2 odd.
      poly_float decimator_in_[IirHalfbandDecimator::kNumTaps25];
      poly_float decimator_out_[IirHalfbandDecimator::kNumTaps25];
      // DC blocker for Ring and Noise, lanes as the raw output.
      poly_float dc_input_ = 0.0f;
      poly_float dc_output_ = 0.0f;

      utils::RandomGenerator random_generator_ { 0.0f, 1.0f };
      poly_float pan_amplitude_ = 0.0f;
      bool pan_initialized_ = false;
      SlotModulation modulation_;

      JUCE_LEAK_DETECTOR(PhaseDistortionSource)
  };
} // namespace vital
