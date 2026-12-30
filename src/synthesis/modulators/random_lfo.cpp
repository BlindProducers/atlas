/* Copyright 2013-2019 Matt Tytel
 *
 * vital is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 */

#include "random_lfo.h"

#include "futils.h"
#include "synth_constants.h"

#include <algorithm>
#include <cmath>

namespace {
  constexpr float kLorenzInitial1 = 0.0f;
  constexpr float kLorenzInitial2 = 0.0f;
  constexpr float kLorenzInitial3 = 37.6f;
  constexpr float kLorenzA = 10.0f;
  constexpr float kLorenzB = 28.0f;
  constexpr float kLorenzC = 8.0f / 3.0f;
  constexpr float kLorenzSize = 40.0f;
  constexpr float kLorenzScale = 1.0f / kLorenzSize;

  uint64_t splitMix64(uint64_t value) {
    value += 0x9e3779b97f4a7c15ull;
    value = (value ^ (value >> 30)) * 0xbf58476d1ce4e5b9ull;
    value = (value ^ (value >> 27)) * 0x94d049bb133111ebull;
    return value ^ (value >> 31);
  }
}

namespace vital {
  uint64_t RandomLfo::next_stream_id_ = 0;

  namespace {
    force_inline poly_float randomLfoRateMultiplier(const poly_float& rate_x10) {
      return utils::maskLoad(poly_float(1.0f), poly_float(10.0f),
                             poly_float::greaterThan(rate_x10, 0.5f));
    }
  }

  RandomLfo::RandomLfo() : Processor(kNumInputs, 1 + kMaxModulationConnections),
      independent_output_active_(std::make_shared<std::array<bool, kMaxModulationConnections>>()),
      stream_seed_(splitMix64(0x41544c4153524e47ull + next_stream_id_++)),
      free_clocks_(std::make_shared<std::array<FreeClock, 1 + kMaxModulationConnections>>()),
      sync_seconds_(std::make_shared<double>(0.0)) {
    free_seed_ = stream_seed_;
    independent_output_active_->fill(false);
  }

  RandomLfo::RandomLfo(const RandomLfo& other) : Processor(other), state_(other.state_),
      independent_states_(other.independent_states_),
      independent_output_active_(other.independent_output_active_),
      stream_seed_(splitMix64(other.stream_seed_ + next_stream_id_++)),
      free_seed_(other.free_seed_), free_clocks_(other.free_clocks_),
      sync_seconds_(other.sync_seconds_), last_process_end_seconds_(other.last_process_end_seconds_),
      have_process_time_(other.have_process_time_) { }

  poly_float RandomLfo::inputAt(int input_index, int sample) const {
    const Output* source = input(input_index)->source;
    if (source->buffer_size > 1)
      return source->buffer[std::min(sample, source->buffer_size - 1)];
    return source->buffer[0];
  }

  int RandomLfo::syncMode() const {
    return utils::iclamp(static_cast<int>(std::round(input(kSync)->at(0)[0])), 0, kNumSyncModes - 1);
  }

  float RandomLfo::randomForCycle(int64_t cycle, int lane, bool mono, uint64_t stream_seed,
                                  bool shared_voices) const {
    // Voices sharing one stream share its left and right values too.
    const int stream = shared_voices ? (mono ? 0 : lane % 2) : (mono ? lane / 2 : lane);
    const uint64_t cycle_bits = static_cast<uint64_t>(cycle) ^ 0x8000000000000000ull;
    const uint64_t bits = splitMix64(stream_seed ^ splitMix64(cycle_bits) ^
                                     (0xd1b54a32d192ed03ull * static_cast<uint64_t>(stream + 1)));
    const uint32_t mantissa = static_cast<uint32_t>(bits >> 40);
    return static_cast<float>(mantissa) * (2.0f / 16777215.0f) - 1.0f;
  }

  void RandomLfo::resetLane(RandomState* state, int lane) {
    state->phase[lane] = 0.0;
    state->cycle[lane] = 0;
    state->offset.set(lane, 0.0f);
  }

  void RandomLfo::catchUpFreeClock(FreeClock* clock, RandomState* state, bool mono, uint64_t stream_seed) {
    const auto now = kEffectsOnly ? free_clocks_->front().now : clock->now;
    if (!clock->started || clock->time != now) {
      if (clock->started) {
        const double elapsed = static_cast<double>(now - clock->time) / getSampleRate();
        const double phase = clock->phase + elapsed * clock->frequency;
        const double wraps = std::floor(phase);
        clock->cycle += static_cast<int64_t>(wraps);
        clock->phase = phase - wraps;
      }
      else {
        for (int lane = 0; lane < 2; ++lane) {
          const double perturbation = randomForCycle(0, lane, mono, stream_seed, true) * 0.01;
          clock->lorenz_end1[lane] = kLorenzInitial1 + perturbation;
          clock->lorenz_end2[lane] = kLorenzInitial2 - perturbation;
          clock->lorenz_end3[lane] = kLorenzInitial3 + perturbation;
        }
      }
      clock->lorenz_start1 = clock->lorenz_end1;
      clock->lorenz_start2 = clock->lorenz_end2;
      clock->lorenz_start3 = clock->lorenz_end3;
      clock->time = now;
      clock->started = true;
    }

    for (int lane = 0; lane < poly_float::kSize; ++lane) {
      state->phase[lane] = clock->phase;
      state->cycle[lane] = clock->cycle;
      state->lorenz_state1[lane] = clock->lorenz_start1[lane % 2];
      state->lorenz_state2[lane] = clock->lorenz_start2[lane % 2];
      state->lorenz_state3[lane] = clock->lorenz_start3[lane % 2];
    }
    state->lorenz_initialized = true;
  }

  // A note resets its lane on the note's own sample, host sync takes every
  // sample's phase from the song position, and a sample's value comes from its
  // own phase. What a sample costs matters, though: this runs once for every
  // pair of voices that sounds, at the oversampled rate. So each lane's state
  // is kept in plain values, the two random values of a cycle are worked out
  // once for the cycle, and a block at control rate, which hands on only its
  // first sample's value (what a route at control rate has always read) and
  // its last (the source's value for display), only moves the phase on through
  // the samples in between. The arithmetic and its order are the same as when
  // every sample did all of it.
  void RandomLfo::processRandom(RandomState* state, Output* destination, int num_samples, RandomType type,
                                uint64_t stream_seed, FreeClock* free_clock) {
    static_assert(poly_float::kSize == 4, "the lanes below are written out as four");
    const int sync_mode = syncMode();
    const bool sync = sync_mode == kHostSync;
    const bool free_running = sync_mode == kFreeRunning;
    const bool mono = input(kStereo)->at(0)[0] < 0.5f;
    if (free_running)
      catchUpFreeClock(free_clock, state, mono, stream_seed);
    const poly_mask reset_mask = input(kReset)->source->trigger_mask;
    const poly_float reset_value = input(kReset)->source->trigger_value;
    const poly_int reset_offset = input(kReset)->source->trigger_offset;
    const double inverse_sample_rate = 1.0 / getSampleRate();
    const bool control_rate = isControlRate();
    const bool steady = input(kFrequency)->source->holdsOneValue(num_samples) &&
                        input(kRateX10)->source->holdsOneValue(num_samples);
    const int last_sample = num_samples - 1;

    // The sample a note resets each lane on, -1 without one in this block.
    int reset_sample[poly_float::kSize];
    double phase[poly_float::kSize];
    int64_t cycle[poly_float::kSize];
    for (int lane = 0; lane < poly_float::kSize; ++lane) {
      const bool resets = !sync && !free_running && reset_mask[lane] &&
          reset_offset[lane] < static_cast<uint32_t>(num_samples) &&
          static_cast<int>(std::round(reset_value[lane])) == kVoiceOn;
      reset_sample[lane] = resets ? static_cast<int>(reset_offset[lane]) : -1;
      phase[lane] = state->phase[lane];
      cycle[lane] = state->cycle[lane];
    }

    double hz[poly_float::kSize] {};
    double phase_step[poly_float::kSize] {};
    const auto readRate = [&](int sample) {
      const poly_float frequency = inputAt(kFrequency, sample) * randomLfoRateMultiplier(inputAt(kRateX10, sample));
      for (int lane = 0; lane < poly_float::kSize; ++lane) {
        hz[lane] = futils::isFinite(frequency[lane]) ?
            std::clamp(static_cast<double>(frequency[lane]), 0.0, getSampleRate() * 0.5) : 0.0;
        phase_step[lane] = hz[lane] * inverse_sample_rate;
      }
    };
    const auto movePhaseOn = [&](int lane) {
      phase[lane] += phase_step[lane];
      if (phase[lane] >= 1.0) {
        const int64_t wraps = static_cast<int64_t>(std::floor(phase[lane]));
        cycle[lane] += wraps;
        phase[lane] -= static_cast<double>(wraps);
      }
    };

    float from[poly_float::kSize] {};
    float to[poly_float::kSize] {};
    float offset[poly_float::kSize] {};
    int64_t valued_cycle[poly_float::kSize] {};
    bool valued[poly_float::kSize] {};
    // A sample's value in every lane, with its phase moved on after.
    const auto valueAndMoveOn = [&](int sample) {
      float value_phase[poly_float::kSize];
      for (int lane = 0; lane < poly_float::kSize; ++lane) {
        if (sample == reset_sample[lane]) {
          phase[lane] = 0.0;
          cycle[lane] = 0;
        }

        double lane_phase = phase[lane];
        int64_t lane_cycle = cycle[lane];
        if (sync) {
          const double absolute_cycles = (*sync_seconds_ + sample * inverse_sample_rate) * hz[lane];
          const double whole_cycles = std::floor(absolute_cycles);
          lane_cycle = static_cast<int64_t>(whole_cycles);
          lane_phase = absolute_cycles - whole_cycles;
        }

        if (!valued[lane] || valued_cycle[lane] != lane_cycle) {
          from[lane] = randomForCycle(lane_cycle, lane, mono, stream_seed, free_running);
          to[lane] = randomForCycle(lane_cycle + 1, lane, mono, stream_seed, free_running);
          valued_cycle[lane] = lane_cycle;
          valued[lane] = true;
        }
        value_phase[lane] = static_cast<float>(lane_phase);

        if (!sync) {
          movePhaseOn(lane);
          lane_phase = phase[lane];
        }
        offset[lane] = static_cast<float>(lane_phase);
      }

      poly_float values(from[0], from[1], from[2], from[3]);
      if (type == kPerlin || type == kSinInterpolate) {
        const poly_float next(to[0], to[1], to[2], to[3]);
        const poly_float t(value_phase[0], value_phase[1], value_phase[2], value_phase[3]);
        values = type == kPerlin ? utils::perlinInterpolate(values, next, t) : futils::sinInterpolate(values, next, t);
      }
      float result[poly_float::kSize];
      for (int lane = 0; lane < poly_float::kSize; ++lane)
        result[lane] = utils::clampNumber(values[lane] * 0.5f + 0.5f, 0.0f, 1.0f);
      return poly_float(result[0], result[1], result[2], result[3]);
    };

    readRate(0);
    const poly_float first = valueAndMoveOn(0);
    poly_float last = first;
    if (!control_rate)
      destination->buffer[0] = first;

    int sample = 1;
    if (control_rate) {
      for (; sample < last_sample && !sync; ++sample) {
        if (!steady)
          readRate(sample);
        for (int lane = 0; lane < poly_float::kSize; ++lane) {
          if (sample == reset_sample[lane]) {
            phase[lane] = 0.0;
            cycle[lane] = 0;
          }
          movePhaseOn(lane);
        }
      }
      sample = std::max(1, last_sample);
    }
    for (; sample < num_samples; ++sample) {
      if (!steady)
        readRate(sample);
      last = valueAndMoveOn(sample);
      if (!control_rate)
        destination->buffer[sample] = last;
    }

    for (int lane = 0; lane < poly_float::kSize; ++lane) {
      state->phase[lane] = phase[lane];
      state->cycle[lane] = cycle[lane];
    }
    state->offset = poly_float(offset[0], offset[1], offset[2], offset[3]);
    state->last_random_value = poly_float(from[0], from[1], from[2], from[3]);
    state->next_random_value = poly_float(to[0], to[1], to[2], to[3]);
    if (free_running)
      free_clock->frequency = static_cast<float>(hz[0]);

    if (control_rate)
      destination->buffer[0] = first;
    destination->trigger_value = last;
  }

  void RandomLfo::processLorenzAttractor(RandomState* state, Output* destination, int num_samples,
                                         uint64_t stream_seed, bool independent_stream, FreeClock* free_clock) {
    static constexpr float kMaxFrequency = 0.01f;
    const bool mono = input(kStereo)->at(0)[0] < 0.5f;
    const int sync_mode = syncMode();
    const bool sync = sync_mode == kHostSync;
    const bool free_running = sync_mode == kFreeRunning;
    if (free_running)
      catchUpFreeClock(free_clock, state, mono, stream_seed);
    const poly_mask reset_mask = input(kReset)->source->trigger_mask;
    const poly_float reset_value = input(kReset)->source->trigger_value;
    const poly_int reset_offset = input(kReset)->source->trigger_offset;
    const double expected_tolerance = 1.5 / getSampleRate();
    const bool relocated = sync && have_process_time_ &&
        std::abs(*sync_seconds_ - last_process_end_seconds_) > expected_tolerance;

    if (!state->lorenz_initialized) {
      if (independent_stream) {
        for (int lane = 0; lane < poly_float::kSize; ++lane) {
          const double perturbation = randomForCycle(0, lane, mono, stream_seed) * 0.01;
          state->lorenz_state1[lane] += perturbation;
          state->lorenz_state2[lane] -= perturbation;
          state->lorenz_state3[lane] += perturbation;
        }
      }
      state->lorenz_initialized = true;
    }

    poly_float last = 0.5f;

    // The attractor moves every sample, but a control-rate block hands on only
    // its first sample's value and where it ends (see processRandom). While
    // the rate holds still, each stereo pair of lanes is stepped through the
    // block in plain values, as below sample by sample: a mono pair's right
    // lane starts every sample from its left lane's state.
    const bool control_rate = isControlRate();
    poly_float first = 0.5f;
    int first_sample = 0;
    if (control_rate && input(kFrequency)->source->holdsOneValue(num_samples) &&
        input(kRateX10)->source->holdsOneValue(num_samples)) {
      first_sample = num_samples;
      const poly_float frequency = inputAt(kFrequency, 0) * randomLfoRateMultiplier(inputAt(kRateX10, 0));
      for (int pair = 0; pair < poly_float::kSize; pair += 2) {
        double state1[2], state2[2], state3[2], t[2];
        int reset_sample[2];
        float perturbation[2];
        for (int side = 0; side < 2; ++side) {
          const int lane = pair + side;
          state1[side] = state->lorenz_state1[lane];
          state2[side] = state->lorenz_state2[lane];
          state3[side] = state->lorenz_state3[lane];
          const double hz = futils::isFinite(frequency[lane]) ?
              std::max(0.0, static_cast<double>(frequency[lane])) : 0.0;
          t[side] = std::min(static_cast<double>(kMaxFrequency), hz * (0.5 / getSampleRate()));
          const bool note_reset = !sync && !free_running && reset_mask[lane] &&
              reset_offset[lane] < static_cast<uint32_t>(num_samples) &&
              static_cast<int>(std::round(reset_value[lane])) == kVoiceOn;
          reset_sample[side] = note_reset ? static_cast<int>(reset_offset[lane]) : -1;
          perturbation[side] = randomForCycle(0, lane, mono, stream_seed) * 0.01f;
        }

        for (int sample = 0; sample < num_samples; ++sample) {
          if (mono) {
            state1[1] = state1[0];
            state2[1] = state2[0];
            state3[1] = state3[0];
          }
          for (int side = 0; side < 2; ++side) {
            if ((relocated && sample == 0) || sample == reset_sample[side]) {
              state1[side] = kLorenzInitial1 + perturbation[side];
              state2[side] = kLorenzInitial2 - perturbation[side];
              state3[side] = kLorenzInitial3 + perturbation[side];
            }

            const double delta1 = (state2[side] - state1[side]) * kLorenzA;
            const double delta2 = (-state3[side] + kLorenzB) * state1[side] - state2[side];
            const double delta3 = state1[side] * state2[side] - state3[side] * kLorenzC;
            state1[side] += delta1 * t[side];
            state2[side] += delta2 * t[side];
            state3[side] += delta3 * t[side];

            if (!futils::isFinite(state1[side]) || !futils::isFinite(state2[side]) ||
                !futils::isFinite(state3[side])) {
              state1[side] = kLorenzInitial1;
              state2[side] = kLorenzInitial2;
              state3[side] = kLorenzInitial3;
            }
            if (sample == 0) {
              first.set(pair + side, utils::clampNumber(static_cast<float>(state1[side] * kLorenzScale + 0.5),
                                                        0.0f, 1.0f));
            }
          }
        }

        for (int side = 0; side < 2; ++side) {
          const int lane = pair + side;
          state->lorenz_state1[lane] = state1[side];
          state->lorenz_state2[lane] = state2[side];
          state->lorenz_state3[lane] = state3[side];
          last.set(lane, utils::clampNumber(static_cast<float>(state1[side] * kLorenzScale + 0.5), 0.0f, 1.0f));
        }
      }
    }

    for (int sample = first_sample; sample < num_samples; ++sample) {
      poly_float frequency = inputAt(kFrequency, sample) * randomLfoRateMultiplier(inputAt(kRateX10, sample));

      if (mono) {
        state->lorenz_state1[1] = state->lorenz_state1[0];
        state->lorenz_state1[3] = state->lorenz_state1[2];
        state->lorenz_state2[1] = state->lorenz_state2[0];
        state->lorenz_state2[3] = state->lorenz_state2[2];
        state->lorenz_state3[1] = state->lorenz_state3[0];
        state->lorenz_state3[3] = state->lorenz_state3[2];
      }

      for (int lane = 0; lane < poly_float::kSize; ++lane) {
        const bool note_reset = !sync && !free_running && reset_mask[lane] &&
            reset_offset[lane] == static_cast<uint32_t>(sample) &&
            static_cast<int>(std::round(reset_value[lane])) == kVoiceOn;
        if ((relocated && sample == 0) || note_reset) {
          const float perturbation = randomForCycle(0, lane, mono, stream_seed) * 0.01f;
          state->lorenz_state1[lane] = kLorenzInitial1 + perturbation;
          state->lorenz_state2[lane] = kLorenzInitial2 - perturbation;
          state->lorenz_state3[lane] = kLorenzInitial3 + perturbation;
        }

        double state1 = state->lorenz_state1[lane];
        double state2 = state->lorenz_state2[lane];
        double state3 = state->lorenz_state3[lane];
        const double hz = futils::isFinite(frequency[lane]) ?
            std::max(0.0, static_cast<double>(frequency[lane])) : 0.0;
        const double t = std::min(static_cast<double>(kMaxFrequency), hz * (0.5 / getSampleRate()));
        const double delta1 = (state2 - state1) * kLorenzA;
        const double delta2 = (-state3 + kLorenzB) * state1 - state2;
        const double delta3 = state1 * state2 - state3 * kLorenzC;
        state1 += delta1 * t;
        state2 += delta2 * t;
        state3 += delta3 * t;

        if (!futils::isFinite(state1) || !futils::isFinite(state2) || !futils::isFinite(state3)) {
          state1 = kLorenzInitial1;
          state2 = kLorenzInitial2;
          state3 = kLorenzInitial3;
        }
        state->lorenz_state1[lane] = state1;
        state->lorenz_state2[lane] = state2;
        state->lorenz_state3[lane] = state3;
        last.set(lane, utils::clampNumber(static_cast<float>(state1 * kLorenzScale + 0.5), 0.0f, 1.0f));
      }

      if (sample == 0)
        first = last;
      if (!control_rate)
        destination->buffer[sample] = last;
    }

    if (free_running) {
      for (int lane = 0; lane < 2; ++lane) {
        free_clock->lorenz_end1[lane] = state->lorenz_state1[lane];
        free_clock->lorenz_end2[lane] = state->lorenz_state2[lane];
        free_clock->lorenz_end3[lane] = state->lorenz_state3[lane];
      }
    }

    if (control_rate)
      destination->buffer[0] = first;
    destination->trigger_value = last;
  }

  void RandomLfo::process(int num_samples) {
    if (num_samples <= 0)
      return;

    const int type = utils::iclamp(static_cast<int>(std::round(input(kStyle)->at(0)[0])),
                                   0, kNumStyles - 1);
    const uint64_t seed = syncMode() == kFreeRunning ? free_seed_ : stream_seed_;
    if (type == kLorenzAttractor)
      processLorenzAttractor(&state_, output(), num_samples, seed, false, &free_clocks_->at(0));
    else
      processRandom(&state_, output(), num_samples, static_cast<RandomType>(type), seed, &free_clocks_->at(0));

    for (int connection = 0; connection < kMaxModulationConnections; ++connection) {
      if (!independent_output_active_->at(connection))
        continue;

      const uint64_t independent_seed = splitMix64(seed ^
          (0x9e3779b97f4a7c15ull * static_cast<uint64_t>(connection + 1)));
      if (type == kLorenzAttractor) {
        processLorenzAttractor(&independent_states_[connection], output(connection + 1), num_samples,
                               independent_seed, true, &free_clocks_->at(connection + 1));
      }
      else {
        processRandom(&independent_states_[connection], output(connection + 1), num_samples,
                      static_cast<RandomType>(type), independent_seed, &free_clocks_->at(connection + 1));
      }
    }

    last_process_end_seconds_ = *sync_seconds_ + static_cast<double>(num_samples) / getSampleRate();
    have_process_time_ = true;
  }

  void RandomLfo::correctToTime(double seconds) {
    *sync_seconds_ = futils::isFinite(seconds) ? seconds : 0.0;
  }
} // namespace vital
