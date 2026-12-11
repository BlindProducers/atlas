/* Copyright 2013-2019 Matt Tytel
 *
 * vital is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include "synth_lfo.h"

#include "common.h"
#include "line_generator.h"
#include "synth_constants.h"
#include "utils.h"

#include "futils.h"

#include <algorithm>
#include <cmath>
#include <initializer_list>

namespace vital {
  namespace {
    force_inline poly_float lfoRateMultiplier(const poly_float& rate_x10) {
      return utils::maskLoad(poly_float(1.0f), poly_float(10.0f),
                             poly_float::greaterThan(rate_x10, 0.5f));
    }

    force_inline float finiteOr(float value, float fallback) {
      return futils::isFinite(value) ? value : fallback;
    }

    // What a lane at full fade puts out for a shape's value: the value if it
    // is a number, else zero, kept within -1 to 1.
    force_inline poly_float numberWithinOne(poly_float value) {
      const poly_int exponent = utils::reinterpretToInt(value) & poly_int(0x7f800000u);
      const poly_mask is_number = ~poly_int::equal(exponent, poly_int(0x7f800000u));
      return utils::clamp(value & is_number, -1.0f, 1.0f);
    }

    // A lane's phase clock one sample on. loop_bound is the LFO's phase
    // setting, kept between 0 and 1, where the envelope types stop or loop.
    force_inline double advancedClock(double clock, int sync_type, double delta, double loop_bound, bool held) {
      clock += std::max(0.0, delta);

      if (sync_type == SynthLfo::kTrigger || sync_type == SynthLfo::kSync || sync_type == SynthLfo::kFreeRunning) {
        // fmod hands back a clock inside its two cycles as it is, and it is
        // slow: only the sample that leaves them needs it.
        if (!(clock >= 0.0 && clock < 2.0)) {
          clock = std::fmod(clock, 2.0);
          if (clock < 0.0)
            clock += 2.0;
        }
      }
      else if (sync_type == SynthLfo::kEnvelope)
        clock = std::min(clock, 1.0);
      else if (sync_type == SynthLfo::kSustainEnvelope)
        clock = std::min(clock, held ? loop_bound : 1.0);
      else if (sync_type == SynthLfo::kLoopPoint) {
        const double width = 1.0 - loop_bound;
        if (clock >= 1.0)
          clock = width > 1.0e-12 ? loop_bound + std::fmod(clock - 1.0, width) : 1.0;
      }
      else if (sync_type == SynthLfo::kLoopHold) {
        if (held && clock >= loop_bound)
          clock = loop_bound > 1.0e-12 ? std::fmod(clock, loop_bound) : 0.0;
        else if (!held)
          clock = std::min(clock, 1.0);
      }
      return clock;
    }
  } // namespace

  float SynthLfo::simpleShapeValue(int shape, float phase, float morph) {
    static constexpr float kMaxDrive = 8.0f;
    static constexpr float kMinWidth = 0.01f;
    static constexpr float kMaxCurve = 3.0f;
    morph = utils::clamp(finiteOr(morph, 0.0f), -1.0f, 1.0f);
    phase = utils::clamp(phase, 0.0f, 1.0f);

    // Sine bends towards a triangle below 0 and is driven towards a square
    // above it.
    if (shape == kSimpleSine) {
      const float cosine = -std::cos(2.0f * kPi * phase);
      if (morph < 0.0f) {
        const float triangle = 1.0f - 2.0f * std::abs(1.0f - 2.0f * phase);
        return 0.5f + 0.5f * utils::interpolate(cosine, triangle, -morph);
      }
      const float drive = morph * kMaxDrive;
      if (drive < 0.001f)
        return 0.5f + 0.5f * cosine;
      return 0.5f + 0.5f * std::tanh(drive * cosine) / std::tanh(drive);
    }

    // Square's Morph sets the pulse width, from 5 to 95 percent high.
    if (shape == kSimpleSquare)
      return phase < 0.5f + 0.45f * morph ? 1.0f : 0.0f;

    // Saws bend: above 0 they move fast at first, below 0 slowly.
    if (shape == kSimpleSawUp || shape == kSimpleSawDown) {
      const float ramp = shape == kSimpleSawUp ? phase : 1.0f - phase;
      return std::pow(ramp, std::exp2(-kMaxCurve * morph));
    }

    // Triangle's Morph moves its peak, to a falling saw at -1 and a rising
    // one at 1.
    const float peak = utils::clamp(0.5f + 0.5f * morph, kMinWidth, 1.0f - kMinWidth);
    return phase < peak ? phase / peak : (1.0f - phase) / (1.0f - peak);
  }

  SynthLfo::SynthLfo(LineGenerator* source) : Processor(kNumInputs, kNumOutputs), source_(source),
      sync_seconds_(std::make_shared<double>(0.0)), free_clock_(std::make_shared<FreeClock>()) { }

  int SynthLfo::effectiveSyncType() const {
    if (isSimple()) {
      const int trigger = utils::iclamp(static_cast<int>(std::round(input(kSimpleTriggerMode)->at(0)[0])),
                                        0, kNumSimpleTriggers - 1);
      if (trigger == kSimpleSync)
        return kSync;
      if (trigger == kSimpleFreeRunning)
        return kFreeRunning;
      return kTrigger;
    }
    return utils::iclamp(static_cast<int>(std::round(input(kSyncType)->at(0)[0])), 0, kNumSyncTypes - 1);
  }

  void SynthLfo::catchUpFreeClock() {
    FreeClock& clock = *free_clock_;
    if (!clock.started || clock.time != clock.now) {
      if (clock.started) {
        const double elapsed = static_cast<double>(clock.now - clock.time) / getSampleRate();
        clock.phase = std::fmod(clock.phase + elapsed * clock.frequency, 2.0);
      }
      clock.time = clock.now;
      clock.started = true;
    }
    phase_clock_.fill(clock.phase);
  }

  poly_float SynthLfo::applySwingToPhase(poly_float phase, bool preserve_end) const {
    if (preserve_end)
      return utils::clamp(phase, 0.0f, 1.0f);

    const float amount = (source_->swing() - LineGenerator::defaultSwing()) * 2.0f;
    if (fabsf(amount) < 0.0001f)
      return utils::mod(phase);

    static constexpr float kCycleStep = 1.0f;
    static constexpr float kPairWidth = 2.0f;
    const float swing_point = utils::clamp(kCycleStep + amount * 0.5f, 0.25f, 1.75f);
    poly_float source_phase = utils::mod(phase * 0.5f) * 2.0f;
    poly_float pair_start = utils::floor(source_phase * (1.0f / kPairWidth)) * kPairWidth;
    poly_float local = source_phase - pair_start;
    poly_float first_half = local * (1.0f / swing_point);
    poly_float second_half = poly_float(kCycleStep) +
                             (local - swing_point) * (1.0f / (kPairWidth - swing_point));
    poly_float swung = pair_start + utils::maskLoad(second_half, first_half,
                                                    poly_float::lessThan(local, swing_point));
    return utils::mod(swung);
  }

  void SynthLfo::updateLineGeneratorControls() {
    source_->setDeform(utils::clamp(input(kDeform)->at(0)[0], 0.0f, 1.0f));
    source_->setSwing(utils::clamp(input(kSwing)->at(0)[0], 0.0f, 1.0f));
  }

  poly_float SynthLfo::inputAt(int input_index, int sample) const {
    const Output* source = input(input_index)->source;
    if (source->buffer_size > 1)
      return source->buffer[std::min(sample, source->buffer_size - 1)];
    return source->buffer[0];
  }

  void SynthLfo::readControls(Controls* controls, int sample, bool simple, bool smooth_mode, float tick_time) const {
    poly_float frequency = inputAt(kFrequency, sample);
    if (!simple)
      frequency *= lfoRateMultiplier(inputAt(kRateX10, sample));

    poly_float phase_control = 0.0f;
    poly_float delay_time = 0.0f;
    poly_float fade_time = 0.0f;
    if (!simple) {
      const poly_float user_phase = inputAt(kPhase, sample);
      const poly_float stereo_phase = inputAt(kStereoPhase, sample);
      phase_control = user_phase + stereo_phase * poly_float(0.5f, -0.5f);
      delay_time = utils::max(inputAt(kDelay, sample), 0.0f);
      fade_time = utils::max(inputAt(kFade, sample), 0.0f);
    }
    const poly_float smooth_time = utils::max(inputAt(kSmoothTime, sample), 0.0f);

    for (int lane = 0; lane < poly_float::kSize; ++lane) {
      const float safe = utils::clamp(finiteOr(frequency[lane], 0.0f),
                                      0.0f, getSampleRate() * 0.5f);
      frequency.set(lane, safe);
      controls->lane_frequency[lane] = safe;
      const float step = safe * tick_time;
      controls->clock_step[lane] = step;
      controls->loop_point[lane] = finiteOr(phase_control[lane], 0.0f);
      controls->loop_bound[lane] = utils::clampNumber(controls->loop_point[lane], 0.0f, 1.0f);
      controls->delay_time[lane] = delay_time[lane];

      const float fade = fade_time[lane];
      controls->fade_at_once[lane] = fade <= tick_time;
      controls->fade_step[lane] = controls->fade_at_once[lane] ? 0.0f : tick_time / fade;

      controls->smooth_ratio[lane] = 0.0f;
      if (smooth_mode) {
        const float half_life = smooth_time[lane] * kHalfLifeRatio;
        controls->smooth_ratio[lane] = half_life > kMinHalfLife ? std::exp2(-tick_time / half_life) : 0.0f;
      }
    }
    controls->frequency = frequency;
    controls->phase_control = phase_control;
  }

  void SynthLfo::applyEvent(Lanes* lanes, int lane, int sample, int sync_type, float frequency, int event) {
    if (event == kVoiceOff || event == kVoiceKill) {
      lanes->held[lane] = false;
      return;
    }
    if (event != kVoiceOn)
      return;

    lanes->held[lane] = true;
    lanes->delay_time_passed[lane] = 0.0f;
    lanes->fade_amplitude[lane] = 0.0f;
    lanes->smooth_value[lane] = 0.0f;
    if (sync_type == kFreeRunning)
      return;
    if (sync_type == kSync) {
      const double event_seconds = *sync_seconds_ + static_cast<double>(sample) / getSampleRate();
      phase_clock_[lane] = event_seconds * static_cast<double>(frequency);
    }
    else
      phase_clock_[lane] = 0.0;
  }

  // Every sample moves each voice's delay, fade and phase on, and a sample's
  // value comes from its own phase, so a note that starts mid-block, a delay
  // that ends there and a smoothed shape are exact to the sample. What a
  // sample costs matters, though: an LFO runs once for every pair of voices
  // that sounds, at the oversampled rate. So the inputs are read once for a
  // block that holds them still, each lane's state is kept in plain values
  // (a single lane of a poly_float is read and written through memory), and a
  // control-rate LFO that is not smoothed, whose block needs only its last
  // value, works out the shape for the last sample alone. The arithmetic and
  // its order are the same as when every sample did all of it.
  void SynthLfo::process(int num_samples) {
    static_assert(poly_float::kSize == 4, "the lanes below are written out as four");
    if (num_samples <= 0)
      return;

    updateLineGeneratorControls();

    // The Simple view shows only its shape, Morph, rate and Trigger mode, so
    // the custom view's phase, stereo, delay, fade, smoothing, swing and 10x
    // Rate leave it alone.
    const bool simple = isSimple();
    const int simple_shape = utils::iclamp(static_cast<int>(std::round(input(kSimpleShape)->at(0)[0])),
                                           0, kNumSimpleShapes - 1);
    const int sync_type = effectiveSyncType();
    const poly_mask trigger_mask = input(kNoteTrigger)->source->trigger_mask;
    const poly_float trigger_value = input(kNoteTrigger)->source->trigger_value;
    const poly_int trigger_offset = input(kNoteTrigger)->source->trigger_offset;
    const float tick_time = 1.0f / getSampleRate();
    const bool smooth_mode = !simple && input(kSmoothMode)->at(0)[0] >= 0.5f;
    const bool free_running = sync_type == kFreeRunning;
    const bool preserve_end = sync_type != kTrigger && sync_type != kSync && !free_running;
    const bool control_rate = isControlRate();
    if (free_running)
      catchUpFreeClock();
    auto source_buffer = source_->acquireBuffer();
    const int source_resolution = source_->resolution();

    // The sample each lane's note event falls on, -1 without one in this block.
    int event_sample[poly_float::kSize];
    int event[poly_float::kSize];
    Lanes lanes;
    for (int lane = 0; lane < poly_float::kSize; ++lane) {
      const bool has_event = trigger_mask[lane] && trigger_offset[lane] < static_cast<uint32_t>(num_samples);
      event_sample[lane] = has_event ? static_cast<int>(trigger_offset[lane]) : -1;
      event[lane] = has_event ? static_cast<int>(std::round(trigger_value[lane])) : 0;
      lanes.delay_time_passed[lane] = state_.delay_time_passed[lane];
      lanes.fade_amplitude[lane] = state_.fade_amplitude[lane];
      lanes.smooth_value[lane] = state_.smooth_value[lane];
      lanes.held[lane] = held_mask_[lane] != 0;
    }

    auto holdsOneValue = [&](int input_index) { return input(input_index)->source->holdsOneValue(num_samples); };
    bool steady = holdsOneValue(kFrequency);
    if (!simple) {
      steady = steady && holdsOneValue(kRateX10) && holdsOneValue(kPhase) && holdsOneValue(kStereoPhase) &&
               holdsOneValue(kDelay) && holdsOneValue(kFade);
    }
    if (smooth_mode)
      steady = steady && holdsOneValue(kSmoothTime);
    Controls controls;
    readControls(&controls, 0, simple, smooth_mode, tick_time);

    // Without smoothing no sample's value depends on the one before, so the
    // samples before the last only move the delay, the fade and the phase on.
    int sample = 0;
    if (control_rate && !smooth_mode && steady) {
      const int last = num_samples - 1;
      const bool moves = sync_type != kSync;
      for (int lane = 0; lane < poly_float::kSize; ++lane) {
        const float delay_time = controls.delay_time[lane];
        const float fade_step = controls.fade_step[lane];
        const bool fade_at_once = controls.fade_at_once[lane];
        const double clock_step = controls.clock_step[lane];
        const double loop_bound = controls.loop_bound[lane];
        // A note event before the last sample splits the lane's samples in two.
        const int split = event_sample[lane] >= 0 && event_sample[lane] < last ? event_sample[lane] : last;
        int from = 0;
        for (int end : { split, last }) {
          float passed = lanes.delay_time_passed[lane];
          float fade = lanes.fade_amplitude[lane];
          double clock = phase_clock_[lane];
          const bool held = lanes.held[lane];
          for (int i = from; i < end; ++i) {
            const bool past_delay = passed + 1.0e-12f >= delay_time;
            if (past_delay)
              fade = fade_at_once ? 1.0f : std::min(1.0f, fade + fade_step);
            passed += tick_time;
            if (moves && (past_delay || free_running))
              clock = advancedClock(clock, sync_type, clock_step, loop_bound, held);
          }
          lanes.delay_time_passed[lane] = passed;
          lanes.fade_amplitude[lane] = fade;
          phase_clock_[lane] = clock;
          if (end < last)
            applyEvent(&lanes, lane, end, sync_type, controls.lane_frequency[lane], event[lane]);
          from = end;
        }
      }
      sample = last;
    }

    poly_float result = 0.0f;
    poly_float sample_phase = 0.0f;

    // Most samples of a sounding voice only move the phase on: the controls
    // hold still, nothing smooths, and every lane is past its delay and its
    // fade. A run of those up to the next note event keeps each lane's clock
    // in a plain value and leaves the delay and fade checks out, which is
    // what lets an LFO that feeds an audio-rate destination, and so owes a
    // value every sample, keep up with many voices.
    const auto runSettled = [&](int from, int to) {
      double clock[poly_float::kSize];
      double clock_step[poly_float::kSize];
      double loop_bound[poly_float::kSize];
      double frequency[poly_float::kSize];
      float loop_point[poly_float::kSize];
      bool held[poly_float::kSize];
      for (int lane = 0; lane < poly_float::kSize; ++lane) {
        clock[lane] = phase_clock_[lane];
        clock_step[lane] = controls.clock_step[lane];
        loop_bound[lane] = controls.loop_bound[lane];
        frequency[lane] = static_cast<double>(controls.lane_frequency[lane]);
        loop_point[lane] = controls.loop_point[lane];
        held[lane] = lanes.held[lane];
      }
      const int type = sync_type;
      const bool adds_phase = type == kTrigger || type == kSync || type == kFreeRunning;
      const bool is_simple = simple;
      const bool keeps_end = preserve_end;
      const int shape = simple_shape;
      const int resolution = source_resolution;
      const int sample_rate = getSampleRate();
      const double sync_seconds = *sync_seconds_;
      mono_float* line = source_buffer.get();
      poly_float* destination = control_rate ? nullptr : output(kValue)->buffer;
      const poly_float tick = tick_time;
      poly_float passed(lanes.delay_time_passed[0], lanes.delay_time_passed[1],
                        lanes.delay_time_passed[2], lanes.delay_time_passed[3]);
      poly_float waveform_value = 0.0f;
      poly_float phase_value = 0.0f;
      poly_float value = 0.0f;

      for (int i = from; i < to; ++i) {
        float raw_phase[poly_float::kSize];
        for (int lane = 0; lane < poly_float::kSize; ++lane) {
          if (type == kSync)
            clock[lane] = (sync_seconds + static_cast<double>(i) / sample_rate) * frequency[lane];

          double phase = clock[lane];
          if (adds_phase)
            phase += loop_point[lane];
          else if (type == kEnvelope)
            phase = std::min(phase + static_cast<double>(loop_point[lane]), 1.0);
          raw_phase[lane] = static_cast<float>(phase);
        }

        if (is_simple) {
          phase_value = utils::mod(poly_float(raw_phase[0], raw_phase[1], raw_phase[2], raw_phase[3]));
          const poly_float morph = inputAt(kMorph, i);
          for (int lane = 0; lane < poly_float::kSize; ++lane)
            waveform_value.set(lane, simpleShapeValue(shape, phase_value[lane], morph[lane]));
        }
        else {
          phase_value = applySwingToPhase(poly_float(raw_phase[0], raw_phase[1], raw_phase[2], raw_phase[3]),
                                          keeps_end);
          waveform_value = getValueAtPhase(line, resolution, resolution - 1, phase_value);
        }

        value = numberWithinOne(waveform_value);
        if (destination)
          destination[i] = value;
        passed += tick;

        if (type != kSync) {
          for (int lane = 0; lane < poly_float::kSize; ++lane)
            clock[lane] = advancedClock(clock[lane], type, clock_step[lane], loop_bound[lane], held[lane]);
        }
      }

      for (int lane = 0; lane < poly_float::kSize; ++lane) {
        phase_clock_[lane] = clock[lane];
        lanes.delay_time_passed[lane] = passed[lane];
        lanes.fade_amplitude[lane] = 1.0f;
        lanes.smooth_value[lane] = waveform_value[lane];
      }
      result = value;
      sample_phase = phase_value;
    };

    while (sample < num_samples) {
      int settled_end = sample;
      if (steady && !smooth_mode) {
        settled_end = num_samples;
        for (int lane = 0; lane < poly_float::kSize; ++lane) {
          if (event_sample[lane] >= sample)
            settled_end = std::min(settled_end, event_sample[lane]);
          const bool past_delay = lanes.delay_time_passed[lane] + 1.0e-12f >= controls.delay_time[lane];
          const bool faded = controls.fade_at_once[lane] || lanes.fade_amplitude[lane] == 1.0f;
          if (!past_delay || !faded)
            settled_end = sample;
        }
      }
      if (settled_end > sample) {
        runSettled(sample, settled_end);
        sample = settled_end;
        continue;
      }

      if (!steady && sample > 0)
        readControls(&controls, sample, simple, smooth_mode, tick_time);

      float raw_phase[poly_float::kSize];
      bool past_delay[poly_float::kSize];
      for (int lane = 0; lane < poly_float::kSize; ++lane) {
        if (event_sample[lane] == sample)
          applyEvent(&lanes, lane, sample, sync_type, controls.lane_frequency[lane], event[lane]);
        past_delay[lane] = lanes.delay_time_passed[lane] + 1.0e-12f >= controls.delay_time[lane];

        if (sync_type == kSync) {
          const double seconds = *sync_seconds_ + static_cast<double>(sample) / getSampleRate();
          phase_clock_[lane] = seconds * static_cast<double>(controls.lane_frequency[lane]);
        }

        double phase = phase_clock_[lane];
        if (sync_type == kTrigger || sync_type == kSync || free_running)
          phase += controls.loop_point[lane];
        else if (sync_type == kEnvelope)
          phase = std::min(phase + static_cast<double>(controls.loop_point[lane]), 1.0);
        raw_phase[lane] = static_cast<float>(phase);
      }

      poly_float waveform_value = 0.0f;
      if (simple) {
        sample_phase = utils::mod(poly_float(raw_phase[0], raw_phase[1], raw_phase[2], raw_phase[3]));
        const poly_float morph = inputAt(kMorph, sample);
        for (int lane = 0; lane < poly_float::kSize; ++lane)
          waveform_value.set(lane, simpleShapeValue(simple_shape, sample_phase[lane], morph[lane]));
      }
      else {
        sample_phase = applySwingToPhase(poly_float(raw_phase[0], raw_phase[1], raw_phase[2], raw_phase[3]),
                                         preserve_end);
        waveform_value = getValueAtPhase(source_buffer.get(), source_resolution,
                                         source_resolution - 1, sample_phase);
      }

      float value[poly_float::kSize];
      for (int lane = 0; lane < poly_float::kSize; ++lane) {
        float current = 0.0f;
        if (past_delay[lane]) {
          float processed_value = waveform_value[lane];
          if (smooth_mode) {
            processed_value = utils::interpolate(processed_value, lanes.smooth_value[lane],
                                                 controls.smooth_ratio[lane]);
          }
          lanes.smooth_value[lane] = processed_value;

          const float amplitude = controls.fade_at_once[lane] ? 1.0f :
              std::min(1.0f, lanes.fade_amplitude[lane] + controls.fade_step[lane]);
          lanes.fade_amplitude[lane] = amplitude;
          current = processed_value * amplitude;
        }
        value[lane] = utils::clampNumber(finiteOr(current, 0.0f), -1.0f, 1.0f);

        lanes.delay_time_passed[lane] += tick_time;
        // A free-running phase moves on through a voice's delay, as it does
        // between notes.
        if ((past_delay[lane] || free_running) && sync_type != kSync) {
          phase_clock_[lane] = advancedClock(phase_clock_[lane], sync_type, controls.clock_step[lane],
                                             controls.loop_bound[lane], lanes.held[lane]);
        }
      }

      result = poly_float(value[0], value[1], value[2], value[3]);
      if (!control_rate)
        output(kValue)->buffer[sample] = result;
      ++sample;
    }

    for (int lane = 0; lane < poly_float::kSize; ++lane) {
      state_.delay_time_passed.set(lane, lanes.delay_time_passed[lane]);
      state_.fade_amplitude.set(lane, lanes.fade_amplitude[lane]);
      state_.smooth_value.set(lane, lanes.smooth_value[lane]);
      state_.offset.set(lane, static_cast<float>(phase_clock_[lane]));
      if (event_sample[lane] >= 0)
        held_mask_.set(lane, lanes.held[lane] ? poly_int::kFullMask : 0);
    }
    state_.phase = controls.phase_control;

    if (free_running)
      free_clock_->frequency = controls.frequency[0];

    if (control_rate)
      output(kValue)->buffer[0] = result;
    output(kValue)->trigger_value = result;
    output(kOscPhase)->buffer[0] = utils::encodePhaseAndVoice(sample_phase, input(kNoteCount)->at(0));
    output(kOscFrequency)->buffer[0] = controls.frequency;
  }

  void SynthLfo::correctToTime(double seconds) {
    *sync_seconds_ = futils::isFinite(seconds) ? seconds : 0.0;
  }
} // namespace vital
