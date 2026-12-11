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

#include "operators.h"
#include "synth_constants.h"

namespace vital {

  void Clamp::process(int num_samples) {
    VITAL_ASSERT(inputMatchesBufferSize());

    const poly_float* source = input()->source->buffer;
    poly_float* dest = output()->buffer;

    for (int i = 0; i < num_samples; ++i)
      dest[i] = utils::clamp(source[i], min_, max_);
  }

  void Negate::process(int num_samples) {
    VITAL_ASSERT(inputMatchesBufferSize());

    const poly_float* source = input()->source->buffer;
    poly_float* dest = output()->buffer;

    for (int i = 0; i < num_samples; ++i)
      dest[i] = -source[i];
  }

  void Inverse::process(int num_samples) {
    VITAL_ASSERT(inputMatchesBufferSize());

    const poly_float* source = input()->source->buffer;
    poly_float* dest = output()->buffer;

    for (int i = 0; i < num_samples; ++i)
      dest[i] = poly_float(1.0f) / source[i];
  }

  void LinearScale::process(int num_samples) {
    VITAL_ASSERT(inputMatchesBufferSize());

    const poly_float* source = input()->source->buffer;
    poly_float* dest = output()->buffer;

    for (int i = 0; i < num_samples; ++i)
      dest[i] = source[i] * scale_;
  }

  void Square::process(int num_samples) {
    VITAL_ASSERT(inputMatchesBufferSize(0));
    poly_float* dest = output()->buffer;
    const poly_float* source = input()->source->buffer;

    for (int i = 0; i < num_samples; ++i) {
      poly_float value = source[i];
      dest[i] = value * value;
    }
  }

  void ExponentialScale::process(int num_samples) {
    VITAL_ASSERT(inputMatchesBufferSize());

    const poly_float* source = input()->source->buffer;
    poly_float* destination = output()->buffer;
    // An input that holds one value through the block, as an LFO's rate does
    // while nothing modulates it, needs the power worked out once. Every
    // voice's LFOs come through here at the oversampled rate.
    if (num_samples > 1 && input()->source->holdsOneValue(num_samples)) {
      const poly_float value = futils::pow(scale_, utils::clamp(source[0], min_, max_));
      for (int sample = 0; sample < num_samples; ++sample)
        destination[sample] = value;
      return;
    }

    for (int sample = 0; sample < num_samples; ++sample)
      destination[sample] = futils::pow(scale_, utils::clamp(source[sample], min_, max_));
  }

  void Add::process(int num_samples) {
    VITAL_ASSERT(inputMatchesBufferSize(0));
    VITAL_ASSERT(inputMatchesBufferSize(1));

    poly_float* dest = output()->buffer;
    const poly_float* source_left = input(0)->source->buffer;
    const poly_float* source_right = input(1)->source->buffer;

    for (int i = 0; i < num_samples; ++i)
      dest[i] = source_left[i] + source_right[i];
  }

  void Subtract::process(int num_samples) {
    VITAL_ASSERT(inputMatchesBufferSize(0));
    VITAL_ASSERT(inputMatchesBufferSize(1));

    poly_float* dest = output()->buffer;
    const poly_float* source_left = input(0)->source->buffer;
    const poly_float* source_right = input(1)->source->buffer;

    for (int i = 0; i < num_samples; ++i)
      dest[i] = source_left[i] - source_right[i];
  }

  void Multiply::process(int num_samples) {
    VITAL_ASSERT(inputMatchesBufferSize(0));
    VITAL_ASSERT(inputMatchesBufferSize(1));

    poly_float* dest = output()->buffer;
    const poly_float* source_left = input(0)->source->buffer;
    const poly_float* source_right = input(1)->source->buffer;

    for (int i = 0; i < num_samples; ++i)
      dest[i] = source_left[i] * source_right[i];
  }

  void AmplitudeSmoother::process(int num_samples) {
    VITAL_ASSERT(inputMatchesBufferSize(kAudioRate));

    if (coefficient_rate_ != getSampleRate()) {
      coefficient_rate_ = getSampleRate();
      coefficient_ = 1.0f - futils::exp(-1.0f / (kTime * coefficient_rate_));
    }

    const poly_float* audio_in = input(kAudioRate)->source->buffer;
    poly_float* audio_out = output()->buffer;
    const Output* reset_source = input(kReset)->source;
    const poly_mask reset_mask = reset_source->trigger_mask & poly_float::equal(reset_source->trigger_value, kVoiceOn);
    const poly_int reset_offset = reset_source->trigger_offset;

    poly_float first = first_;
    poly_float second = second_;
    poly_float previous = previous_;
    poly_mask following = following_;
    for (int i = 0; i < num_samples; ++i) {
      const poly_float value = audio_in[i];
      following = (following & ~poly_float::lessThan(value, previous)) |
                  (reset_mask & poly_int::equal(i, reset_offset));
      previous = value;
      first = utils::maskLoad(first + (value - first) * coefficient_, value, following);
      second = utils::maskLoad(second + (first - second) * coefficient_, value, following);
      audio_out[i] = second;
    }

    // Once the envelope has ended, end the tail too, so the voice can end.
    const poly_mask ended = poly_float::equal(previous, 0.0f) &
                            poly_float::lessThan(poly_float::abs(second), 1.0e-4f) &
                            poly_float::lessThan(poly_float::abs(first), 1.0e-4f);
    first_ = first & ~ended;
    second_ = second & ~ended;
    previous_ = previous;
    following_ = following;
  }

  void SmoothMultiply::process(int num_samples) {
    processMultiply(num_samples, input(kControlRate)->at(0));
  }

  void SmoothMultiply::processMultiply(int num_samples, poly_float multiply) {
    VITAL_ASSERT(inputMatchesBufferSize(kAudioRate));

    poly_float* audio_out = output()->buffer;
    const poly_float* audio_in = input(kAudioRate)->source->buffer;

    poly_float current_multiply = multiply_;
    multiply_ = multiply;
    current_multiply = utils::maskLoad(current_multiply, multiply_, getResetMask(kReset));
    poly_float delta_multiply = (multiply_ - current_multiply) * (1.0f / num_samples);

    for (int i = 0; i < num_samples; ++i) {
      current_multiply += delta_multiply;
      audio_out[i] = audio_in[i] * current_multiply;
    }
  }

  void SmoothControlSource::process(int num_samples) {
    if (num_samples <= 0)
      return;

    const poly_float target = input(kTarget)->at(0);
    if (!initialized_) {
      current_value_ = target;
      initialized_ = true;
    }

    const Output* reset_source = input(kReset)->source;
    const poly_mask note_on_mask = reset_source->trigger_mask &
                                   poly_float::equal(reset_source->trigger_value, kVoiceOn);
    const poly_int reset_offset = reset_source->trigger_offset;
    const mono_float decay = futils::exp(-2.0f * kPi * cutoff_ / getSampleRate());
    poly_float* destination = output()->buffer;

    // Settled (the next step changes no bit, so it lands on the target, as in
    // utils::smoothTowards) and no note starts: every sample is the target.
    if (!note_on_mask.anyMask()) {
      const poly_float next = utils::interpolate(target, current_value_, decay);
      const poly_mask same = poly_int::equal(utils::reinterpretToInt(next), utils::reinterpretToInt(current_value_));
      if (!(~same).anyMask()) {
        current_value_ = target;
        for (int sample = 0; sample < num_samples; ++sample)
          destination[sample] = current_value_;
        output()->trigger_value = destination[0];
        return;
      }
    }

    for (int sample = 0; sample < num_samples; ++sample) {
      const poly_mask reset_now = note_on_mask & poly_int::equal(sample, reset_offset);
      current_value_ = utils::maskLoad(current_value_, target, reset_now);
      current_value_ = utils::smoothTowards(target, current_value_, decay);
      destination[sample] = current_value_;
    }

    output()->trigger_value = destination[0];
  }

  void SmoothVolume::process(int num_samples) {
    poly_float db = utils::clamp(input(kDb)->at(0), kMinDb, max_db_);
    poly_float amplitude = futils::dbToMagnitude(db);
    poly_mask zero_mask = poly_float::lessThanOrEqual(db, kMinDb);
    amplitude = utils::maskLoad(amplitude, 0.0f, zero_mask);
    processMultiply(num_samples, amplitude);
  }

  void Interpolate::process(int num_samples) {
    VITAL_ASSERT(inputMatchesBufferSize(kFrom));
    VITAL_ASSERT(inputMatchesBufferSize(kTo));

    poly_float* dest = output()->buffer;
    const poly_float* from = input(kFrom)->source->buffer;
    const poly_float* to = input(kTo)->source->buffer;
    const poly_float* fractional = input(kFractional)->source->buffer;

    if (input(kFractional)->source->isControlRate()) {
      poly_float current_fraction = fraction_;
      fraction_ = fractional[0];
      current_fraction = utils::maskLoad(current_fraction, fraction_, getResetMask(kReset));
      poly_float delta_fraction = (fraction_ - current_fraction) * (1.0f / num_samples);

      for (int i = 0; i < num_samples; ++i) {
        current_fraction += delta_fraction;
        dest[i] = utils::interpolate(from[i], to[i], current_fraction);
      }
    }
    else {
      for (int i = 0; i < num_samples; ++i)
        dest[i] = utils::interpolate(from[i], to[i], fractional[i]);
    }
  }

  void BilinearInterpolate::process(int num_samples) {
    static constexpr float kMaxOffset = 1.0f;

    VITAL_ASSERT(inputMatchesBufferSize(kXPosition));
    VITAL_ASSERT(inputMatchesBufferSize(kYPosition));

    poly_float top_left = input(kTopLeft)->at(0);
    poly_float top_right = input(kTopRight)->at(0);
    poly_float bottom_left = input(kBottomLeft)->at(0);
    poly_float bottom_right = input(kBottomRight)->at(0);

    const poly_float* x_position = input(kXPosition)->source->buffer;
    const poly_float* y_position = input(kYPosition)->source->buffer;
    poly_float* dest = output()->buffer;
    for (int i = 0; i < num_samples; ++i) {
      poly_float x = utils::clamp(x_position[i], -kMaxOffset, 1.0f + kMaxOffset);
      poly_float y = utils::clamp(y_position[i], -kMaxOffset, 1.0f + kMaxOffset);
      poly_float top = utils::interpolate(top_left, top_right, x);
      poly_float bottom = utils::interpolate(bottom_left, bottom_right, x);
      dest[i] = utils::interpolate(top, bottom, y);
    }
  }

  void VariableAdd::process(int num_samples) {
#if DEBUG
    for (int i = 0; i < inputs_->size(); ++i)
      VITAL_ASSERT(inputMatchesBufferSize(i));
#endif

    poly_float* dest = output()->buffer;
    int num_inputs = static_cast<int>(inputs_->size());

    if (isControlRate()) {
      dest[0] = 0.0f;

      for (int i = 0; i < num_inputs; ++i)
        dest[0] += input(i)->at(0);
    }
    else {
      utils::zeroBuffer(dest, num_samples);

      for (int i = 0; i < num_inputs; ++i) {
        if (input(i)->source != &Processor::null_source_) {
          const poly_float* source = input(i)->source->buffer;

          for (int s = 0; s < num_samples; ++s)
            dest[s] += source[s];
        }
      }
    }
  }
  
  void ModulationSum::process(int num_samples) {
    VITAL_ASSERT(output()->buffer_size >= num_samples);

    poly_float* dest = output()->buffer;
    int num_inputs = static_cast<int>(inputs_->size());

    poly_float current_control_value = control_value_;
    control_value_ = 0.0f;

    for (int i = kNumStaticInputs; i < num_inputs; ++i) {
      if (input(i)->source != &Processor::null_source_ && input(i)->source->owner->isControlRate())
        control_value_ += input(i)->source->buffer[0];
    }

    current_control_value = utils::maskLoad(current_control_value, control_value_, getResetMask(kReset));
    poly_float delta_control_value = (control_value_ - current_control_value) * (1.0f / num_samples);

    // Every per-voice parameter's mono total runs each block, voices or not,
    // and most only pass their smoothed base through. Write the control ramp
    // together with the first audio-rate input in one pass (a copy when the
    // ramp is zero) rather than writing it and then adding to it.
    bool written = false;
    for (int i = kNumStaticInputs; i < num_inputs; ++i) {
      if (input(i)->source == &Processor::null_source_ || input(i)->source->owner->isControlRate())
        continue;

      VITAL_ASSERT(inputMatchesBufferSize(i));
      const poly_float* source = input(i)->source->buffer;
      if (written) {
        for (int s = 0; s < num_samples; ++s)
          dest[s] += source[s];
      }
      else if (utils::equal(current_control_value, 0.0f) && utils::equal(control_value_, 0.0f)) {
        utils::copyBuffer(dest, source, num_samples);
        written = true;
      }
      else {
        for (int s = 0; s < num_samples; ++s) {
          current_control_value += delta_control_value;
          dest[s] = current_control_value + source[s];
        }
        written = true;
      }
    }

    if (!written) {
      for (int s = 0; s < num_samples; ++s) {
        current_control_value += delta_control_value;
        dest[s] = current_control_value;
      }
    }

    output()->trigger_value = dest[0];
  }

  void SampleAndHoldBuffer::process(int num_samples) {
    poly_float value = input()->source->buffer[0];
    poly_float* dest = output()->buffer;
    if (utils::equal(value, dest[0]))
      return;

    for (int i = 0; i < num_samples; ++i)
      dest[i] = value;
  }

  void StereoEncoder::process(int num_samples) {
    if (input(kMode)->at(0)[0])
      processRotate(num_samples);
    else
      processCenter(num_samples);
  }

  void StereoEncoder::processRotate(int num_samples) {
    static const poly_float kSign(1.0f, -1.0f);
    VITAL_ASSERT(inputMatchesBufferSize());

    poly_float current_cos_mult = cos_mult_;
    poly_float current_sin_mult = sin_mult_;
    poly_float encoding = utils::clamp(input(kEncodingValue)->at(0), 0.0f, 1.0f) * decoding_mult_ * (2.0f * kPi);
    cos_mult_ = utils::cos(encoding);
    sin_mult_ = utils::sin(encoding);
    mono_float delta_tick = 1.0f / num_samples;
    poly_float delta_cos = (cos_mult_ - current_cos_mult) * delta_tick;
    poly_float delta_sin = (sin_mult_ - current_sin_mult) * delta_tick;

    const poly_float* source = input()->source->buffer;
    poly_float* dest = output()->buffer;

    for (int i = 0; i < num_samples; ++i) {
      current_cos_mult += delta_cos;
      current_sin_mult += delta_sin;
      poly_float swap = kSign * utils::swapStereo(source[i]);
      dest[i] = source[i] * current_cos_mult + swap * current_sin_mult;
    }
  }

  void StereoEncoder::processCenter(int num_samples) {
    poly_float current_cos_mult = cos_mult_;
    poly_float current_sin_mult = sin_mult_;
    poly_float encoding = utils::clamp(input(kEncodingValue)->at(0), 0.0f, 1.0f);
    poly_float phase = (poly_float(1.0f) - encoding) * (0.25f * kPi);
    cos_mult_ = utils::cos(phase);
    sin_mult_ = utils::sin(phase);
    mono_float delta_tick = 1.0f / num_samples;
    poly_float delta_cos = (cos_mult_ - current_cos_mult) * delta_tick;
    poly_float delta_sin = (sin_mult_ - current_sin_mult) * delta_tick;

    const poly_float* source = input()->source->buffer;
    poly_float* dest = output()->buffer;

    for (int i = 0; i < num_samples; ++i) {
      current_cos_mult += delta_cos;
      current_sin_mult += delta_sin;
      poly_float swap = utils::swapStereo(source[i]);
      dest[i] = source[i] * current_cos_mult + swap * current_sin_mult;
    }
  }

  void TempoChooser::process(int num_samples) {
    static const poly_float dotted_ratio = 2.0f / 3.0f;
    static const poly_float triplet_ratio = 3.0f / 2.0f;

    poly_float tempo = utils::clamp(input(kTempoIndex)->at(0), 0.0f, constants::kNumSyncedFrequencyRatios - 1);
    poly_int tempo_index = utils::toInt(tempo + 0.3f);
    poly_float tempo_value = 0.0f;
    for (int i = 0; i < poly_float::kSize; ++i)
      tempo_value.set(i, constants::kSyncedFrequencyRatios[tempo_index[i]]);

    poly_float beats_per_second = input(kBeatsPerSecond)->at(0);
    tempo_value *= beats_per_second;

    poly_float sync = input(kSync)->at(0);
    poly_mask triplet_mask = poly_float::equal(sync, kTripletMode);
    poly_mask dotted_mask = poly_float::equal(sync, kDottedMode) & ~triplet_mask;

    poly_float triplet_mult = utils::maskLoad(1.0f, triplet_ratio, triplet_mask);
    poly_float dotted_mult = utils::maskLoad(1.0f, dotted_ratio, dotted_mask);
    poly_float tempo_adjusted = triplet_mult * dotted_mult * tempo_value;

    poly_mask frequency_mask = poly_float::equal(sync, kFrequencyMode) | poly_float::equal(sync, kHertzMode);

    poly_mask keytrack_mask = poly_float::equal(sync, kKeytrack);
    poly_float midi = input(kKeytrackTranspose)->at(0) + input(kKeytrackTune)->at(0) + input(kMidi)->at(0);
    poly_float keytrack_frequency = utils::midiNoteToFrequency(midi);
    if (isControlRate()) {
      poly_float result = utils::maskLoad(tempo_adjusted, input(kFrequency)->at(0), frequency_mask);
      output()->buffer[0] = utils::maskLoad(result, keytrack_frequency, keytrack_mask);
      return;
    }

    const Output* frequency_source = input(kFrequency)->source;
    const bool frequency_is_control_rate = frequency_source->buffer_size == 1;
    poly_float* destination = output()->buffer;
    for (int sample = 0; sample < num_samples; ++sample) {
      const poly_float free_frequency = frequency_source->buffer[frequency_is_control_rate ? 0 : sample];
      const poly_float result = utils::maskLoad(tempo_adjusted, free_frequency, frequency_mask);
      destination[sample] = utils::maskLoad(result, keytrack_frequency, keytrack_mask);
    }
  }
} // namespace vital
