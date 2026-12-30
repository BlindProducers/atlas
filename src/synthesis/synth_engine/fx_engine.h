// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <atomic>
#include <cmath>
#include <vector>

#include "fx_splitter.h"
#include "lfo_module.h"
#include "line_generator.h"
#include "random_lfo_module.h"
#include "reorderable_effect_chain.h"
#include "smooth_value.h"

namespace vital {
  // Atlas FX has no voices. Its modulators and both chains run once at the
  // host sample rate. The synth's bus 1 parameter IDs belong to the parallel chain.
  struct FxRack {
    // The host saves the slider. MIDI can move the same source without
    // writing automation or replacing the position recalled on reset.
    struct Wheel final : StoredValue {
      void set(poly_float value) override {
        StoredValue::set(value);
        move(value[0]);
      }
      void move(float position) { target.store(position, std::memory_order_relaxed); }
      float position() const { return target.load(std::memory_order_relaxed); }
      void reset() { move(value()); }

      std::atomic<float> target { 0.0f };
      cr::Value source;
    };

    using Delay = FxAlignmentDelay<constants::kEffectSlotCapacity>;

    struct Lookahead {
      struct Frame { float left, right; };
      Value* milliseconds = nullptr;
      std::vector<Frame> history;
      int target = 0, current = 0, previous = 0;
      int position = 0, valid = 0, fade = 0;

      void prepare(int rate);
      void reset();
      void process(float* left, float* right, int samples, bool first);
    };

    struct InputPair {
      const float* left;
      const float* right;
      float peak(int i) const {
        if (!left) return 0.0f;
        return right ? std::max(std::abs(left[i]), std::abs(right[i])) : std::abs(left[i]);
      }
    };

    struct Gate {
      bool open = false;
      int quiet_samples = 0;
      Gate next(float peak, float threshold, int hold) const;
    };

    struct Trigger {
      cr::Output event;
      Value *source = nullptr, *sidechain = nullptr, *mode = nullptr, *view = nullptr, *simple = nullptr;
      Processor* modulator = nullptr;
      bool audio = false, use_sidechain = false, midi = false, held = false;
      // Only LFOs and random modulators have a sync mode.
      bool isEnvelope() const { return mode == nullptr; }
      void reset();
      void disable();
      bool usesTrigger() const;
      void configure();
    };
    void reset();
    int prepareTriggers(InputPair main, InputPair side, int samples, int rate, bool playing, bool held);
    template <typename Peak>
    void follow(int samples, int rate, Peak peakAt);
    void disableSources();
    void disableSource(const Output* source);
    bool parallelEnabled() const { return parallel->value() >= 0.5f; }

    // A flat list avoids walking the name index on every audio block.
    std::vector<StatusOutput*> meters;
    ModulationConnectionBank routes;
    LineGenerator shapes[kNumLfos];
    LfoModule* lfos[kNumLfos] {};
    RandomLfoModule* random[kNumRandomLfos] {};
    Output input;
    cr::Output reset_event;
    Trigger triggers[kNumLfos + kNumRandomLfos + kNumEnvelopes];
    Gate main_gate, side_gate;
    bool note_on = false;
    Value* threshold = nullptr;
    float threshold_db = 0.0f, threshold_level = 1.0f;
    Wheel mod_wheel, pitch_wheel;
    cr::Value midi_note { kMidiTrackCenter };
    cr::Value key_offset;
    cr::Value follower;
    Value *tap = nullptr, *follower_sidechain = nullptr, *attack = nullptr, *release = nullptr, *gain = nullptr;
    Value* parallel = nullptr;
    Output* blend = nullptr;
    SmoothValue* output_base = nullptr;
    Output* output_level = nullptr;

    Lookahead lookahead;
    Delay alignment, dry;
    bool delay_main = false, started = false, playing = false;
    bool blending = false, bypassing = false;
    poly_float mix = 0.0f;
    float bypass_mix = 0.0f;
    int sample_rate = 0;
    float attack_ms = 0, release_ms = 0, gain_db = 0;
    float rise = 0, fall = 0, sensitivity = 1, level = 0;
  };
}
