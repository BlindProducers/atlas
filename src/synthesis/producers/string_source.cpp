// SPDX-License-Identifier: GPL-3.0-or-later
#include "string_source.h"

#include "futils.h"
#include "string_slot.h"
#include "synth_constants.h"

#include <algorithm>
#include <cmath>

namespace vital {
  namespace {
    double finiteOr(float value, double fallback) {
      return std::isfinite(value) ? static_cast<double>(value) : fallback;
    }
  }

  StringSource::StringSource(std::shared_ptr<StringSlot> slot) :
      Processor(kNumInputs, kNumOutputs), slot_(std::move(slot)) { }

  atlas::string_synth::Controls StringSource::controls(int lane, float note) const {
    auto at = [this, lane](int index) { return input(index)->at(0)[lane]; };
    atlas::string_synth::Controls controls;
    controls.note = note;
    // Decay is stored as log2 seconds.
    controls.decay = std::exp2(std::clamp(finiteOr(at(kDecay), 1.584963), -6.0, 6.0));
    controls.damping = finiteOr(at(kDamping), 0.5);
    controls.stiffness = finiteOr(at(kStiffness), 0.0);
    controls.detune = std::clamp(finiteOr(at(kDetune), 0.0), 0.0, 100.0);
    controls.position = std::clamp(finiteOr(at(kPosition), 0.18), 0.02, 0.5);
    controls.pressure = finiteOr(at(kPressure), 0.5);
    controls.bow_speed = finiteOr(at(kBowSpeed), 0.5);
    controls.noise = finiteOr(at(kNoise), 0.5);
    controls.body_mix = finiteOr(at(kBodyMix), 1.0);
    controls.release = finiteOr(at(kRelease), 0.5);

    // Custom. Times are stored as the fourth root of seconds, as the
    // envelopes' are; rates and the width as log2.
    auto seconds = [&at](int index) {
      const double root = std::clamp(finiteOr(at(index), 0.0), 0.0, 2.5);
      return root * root * root * root;
    };
    controls.repeat_mode = static_cast<int>(finiteOr(at(kImpulseRepeatMode), 0.0) + 0.5);
    controls.repeat_ratio = std::exp2(std::clamp(finiteOr(at(kImpulseRatio), 0.0), -3.0, 3.0));
    controls.repeat_hz = std::exp2(std::clamp(finiteOr(at(kImpulseRate), 3.0), -1.0, 11.0));
    controls.impulse_envelope = { seconds(kImpulseAttack), seconds(kImpulseDecay),
                                  std::clamp(finiteOr(at(kImpulseSustain), 0.0), 0.0, 1.0),
                                  seconds(kImpulseRelease) };
    controls.clock = finiteOr(at(kClock), 0.0) >= 0.5;
    controls.clock_level = finiteOr(at(kClockLevel), 0.5);
    controls.clock_density = std::exp2(std::clamp(finiteOr(at(kClockDensity), 5.643856), -1.0, 14.3));
    controls.clock_jitter = finiteOr(at(kClockJitter), 0.3);
    controls.clock_variation = finiteOr(at(kClockVariation), 0.25);
    controls.clock_polarity = static_cast<int>(finiteOr(at(kClockPolarity), 0.0) + 0.5);
    controls.clock_grain = 0.001 * std::clamp(finiteOr(at(kClockGrain), 0.0), 0.0, 1.0);
    controls.clock_tone = std::exp2(std::clamp(finiteOr(at(kClockTone), 11.550747), 6.0, 14.0));
    controls.clock_position = std::clamp(finiteOr(at(kClockPosition), 0.1), 0.02, 0.5);
    controls.clock_body = finiteOr(at(kClockBody), 1.0) >= 0.5;
    controls.clock_envelope = { seconds(kClockAttack), seconds(kClockDecay),
                                std::clamp(finiteOr(at(kClockSustain), 1.0), 0.0, 1.0),
                                seconds(kClockRelease) };
    return controls;
  }

  atlas::string_synth::Strike StringSource::strikeFor(int lane, float velocity, float note) {
    auto at = [this, lane](int index) { return input(index)->at(0)[lane]; };
    atlas::string_synth::Strike strike;
    strike.excitation = std::clamp(static_cast<int>(finiteOr(at(kExcitation), 0.0) + 0.5), 0,
                                   atlas::string_synth::kNumExcitations - 1);
    strike.velocity = std::clamp(finiteOr(velocity, 0.8), 0.0, 1.0);
    strike.brightness = finiteOr(at(kBrightness), 0.6);
    strike.velocity_brightness = finiteOr(at(kVelocityBrightness), 0.5);
    strike.noise = finiteOr(at(kNoise), 0.5);
    // Only a restrike or a fretboard string's re-pluck strikes the same
    // string again; with New string a sounding voice struck anew is a stolen one.
    if (finiteOr(at(kRepeat), 0.0) >= 0.5 || finiteOr(at(kFretboard), 0.0) >= 0.5)
      strike.contact_damping = std::clamp(finiteOr(at(kRestrikeDamping), 0.5), 0.0, 1.0);
    // As OpenWurli seeds its hammer noise: the key and a running count, so a
    // render repeats exactly while no two notes in a row sound the same.
    const int key = std::clamp(static_cast<int>(std::lround(finiteOr(note, 60.0))), 0, 127);
    strike.seed = static_cast<uint32_t>(key) * 2654435761u + ++strike_count_;
    strike.impulse_shape = std::clamp(static_cast<int>(finiteOr(at(kImpulseShape), 0.0) + 0.5), 0,
                                      atlas::string_synth::kNumImpulseShapes - 1);
    strike.width_mode = static_cast<int>(finiteOr(at(kImpulseWidthMode), 0.0) + 0.5);
    // Milliseconds as log2.
    strike.width_seconds = 0.001 * std::exp2(std::clamp(finiteOr(at(kImpulseWidth), 0.584963), -6.0, 4.4));
    strike.width_periods = std::clamp(finiteOr(at(kImpulseWidthPeriod), 0.25), 0.01, 1.0);
    strike.skew = std::clamp(finiteOr(at(kImpulseSkew), 0.5), 0.0, 1.0);
    strike.polarity = static_cast<int>(finiteOr(at(kImpulsePolarity), 0.0) + 0.5);
    return strike;
  }

  void StringSource::process(int num_samples) {
    if (num_samples <= 0)
      return;

    const double sample_rate = getSampleRate();
    if (sample_rate != sample_rate_) {
      for (VoiceState& state : voices_)
        state.string.prepare(sample_rate);
      sample_rate_ = sample_rate;
    }

    const int count = std::min(num_samples, kMaxBufferSize * kMaxOversample);
    const poly_float note_input = input(kMidi)->at(0) + input(kTranspose)->at(0) + input(kTune)->at(0);
    const poly_float velocity_input = input(kVelocity)->at(0);
    const bool hold_enabled = static_cast<int>(input(kAmpEnvMode)->at(0)[0] + 0.5f) == kStringEnvelope;

    // A voice starting from silence drops whatever its lane played before.
    const poly_mask reset_mask = getResetMask(kReset);
    const Output* events = input(kVoiceEvent)->source;
    const Output* retriggers = input(kRetrigger)->source;
    // Ring modulation only, as on the other physical models.
    const SlotModulation::Block modulation = modulation_.resolve(*this, kDistortionType, kDistortionAmount,
                                                                 kSecondaryDistortionType,
                                                                 kSecondaryDistortionAmount, false);

    poly_float* raw = output(kRaw)->buffer;
    poly_float* hold = output(kHold)->buffer;
    float left[kMaxBufferSize * kMaxOversample];
    float right[kMaxBufferSize * kMaxOversample];
    poly_float hold_value = 0.0f;

    for (int voice = 0; voice < kVoicesPerProcessor; ++voice) {
      const int lane = 2 * voice;
      VoiceState& state = voices_[static_cast<size_t>(voice)];
      const float note = note_input[lane];
      if (reset_mask[lane]) {
        state.string.clear();
        state.note = note;
      }

      int event = -1;
      int offset = count;
      if (events->trigger_mask[lane]) {
        event = static_cast<int>(events->trigger_value[lane]);
        offset = std::max(0, std::min(count - 1, static_cast<int>(events->trigger_offset[lane])));
      }

      // Keep the old pitch up to the finger change. Voice::legato transfers
      // the bowed wave to the new length at the event's sample offset.
      const bool bow_slur = event == kVoiceOn && state.string.bowing() &&
                            retriggers != nullptr && !retriggers->trigger_mask[lane];
      const float note_at_event = bow_slur ? state.note :
          state.note + (note - state.note) * (static_cast<float>(offset) / count);
      const atlas::string_synth::Body* body = slot_ != nullptr ? slot_->bodyFor(state.body_generation) : nullptr;
      if (offset > 0)
        state.string.render(controls(lane, note_at_event), state.note, body, left, right, offset);

      if (event == kVoiceOn) {
        // A note-on without a retrigger continues a held note (Legato, or a
        // fretboard string): a hammer-on or pull-off on the ringing string.
        const bool legato = state.string.active() && retriggers != nullptr && !retriggers->trigger_mask[lane];
        if (legato) {
          state.string.legato(strikeFor(lane, velocity_input[lane], note), controls(lane, note), body, state.note);
        }
        else {
          if (slot_ != nullptr)
            state.body_generation = slot_->generation();
          body = slot_ != nullptr ? slot_->bodyFor(state.body_generation) : nullptr;
          state.string.strike(strikeFor(lane, velocity_input[lane], note_at_event), controls(lane, note_at_event),
                              body);
        }
      }
      else if (event == kVoiceOff)
        state.string.noteOff();
      else if (event == kVoiceKill)
        state.string.kill();

      if (offset < count)
        state.string.render(controls(lane, note), bow_slur ? note : note_at_event, body,
                            left + offset, right + offset, count - offset);
      state.note = note;

      if (hold_enabled && state.string.active()) {
        hold_value.set(lane, 1.0f);
        hold_value.set(lane + 1, 1.0f);
      }

      for (int i = 0; i < count; ++i) {
        raw[i].set(lane, left[i]);
        raw[i].set(lane + 1, right[i]);
      }
    }
    for (int i = 0; i < count; ++i)
      hold[i] = hold_value;
    modulation.applyRingMod(raw, count);

    // Slot level and pan, as the Sample type applies them.
    const poly_float target_pan = futils::panAmplitude(utils::clamp(input(kPan)->at(0), -1.0f, 1.0f));
    if (!pan_initialized_) {
      pan_amplitude_ = target_pan;
      pan_initialized_ = true;
    }
    poly_float current_pan = utils::maskLoad(pan_amplitude_, target_pan, reset_mask);
    const poly_float delta_pan = (target_pan - current_pan) * (1.0f / count);
    pan_amplitude_ = target_pan;

    const Output* level_source = input(kLevel)->source;
    const bool audio_rate_level = level_source->buffer_size > 1;
    poly_float* levelled = output(kLevelled)->buffer;
    for (int i = 0; i < count; ++i) {
      current_pan += delta_pan;
      const poly_float level = utils::clamp(level_source->buffer[audio_rate_level ? i : 0], 0.0f, kMaxAmplitude);
      levelled[i] = current_pan * level * level * raw[i];
    }
  }
} // namespace vital
