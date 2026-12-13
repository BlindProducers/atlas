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

#include "synth_constants.h"
#include "fourier_transform.h"
#include "futils.h"
#include "wavetable.h"

namespace vital {
  static constexpr int kNumHarmonics = WaveFrame::kWaveformSize / 2 + 1;
  static constexpr mono_float kMaxFormantShift = 1.0f;
  static constexpr mono_float kMaxEvenOddFormantShift = 2.0f;
  static constexpr mono_float kMaxHarmonicScale = 4.0f;
  static constexpr mono_float kMaxInharmonicScale = 12.0f;
  static constexpr int kMaxSplitScale = 2;
  static constexpr mono_float kMaxSplitShift = 24.0f;
  static constexpr int kRandomAmplitudeStages = 16;
  static constexpr mono_float kPhaseDisperseScale = 0.05f;
  static constexpr mono_float kSkewScale = 16.0f;
  static constexpr int kMaxPolyIndex = WaveFrame::kWaveformSize / poly_float::kSize;
  // Comb: the first notch moves from harmonic 2048 (0%) down to the fundamental (100%).
  static constexpr mono_float kCombOctaves = 11.0f;
  // Resonant Low Pass: ladder feedback, a 7.4 dB peak at the cutoff.
  static constexpr mono_float kLadderFeedback = 2.5f;
  static constexpr mono_float kMaxHarmonicShift = 32.0f;
  // Spectral Gate: the threshold, relative to the loudest harmonic, is the
  // amount to this power, so it falls 24 dB each time the amount halves.
  static constexpr mono_float kSpectralGateExponent = 4.0f;
  // The amount the threshold stops falling at: 240 dB down, which every
  // harmonic passes, so 0% leaves the wave alone.
  static constexpr mono_float kMinSpectralGateAmount = 1.0f / 1024.0f;
  static constexpr int kNumVowels = 5;
  static constexpr int kNumVowelFormants = 5;

  // Each poly_float of a spectrum holds the real and imaginary parts of
  // harmonics 2i (lanes 0-1) and 2i + 1 (lanes 2-3).
  static force_inline poly_float harmonicNumbers(int poly_index) {
    return poly_float(0.0f, 0.0f, 1.0f, 1.0f) + 2.0f * poly_index;
  }

  // The wrap below copies the first samples to where the Nyquist bin's real
  // part goes. A morph must therefore set every bin through Nyquist (poly
  // index kMaxPolyIndex): a slot it skips still holds samples of the waveform
  // the buffer played before, which the next inverse transform reads as a
  // Nyquist component.
  static force_inline void transformAndWrapBuffer(FourierTransform* transform, mono_float* buffer) {
    // A chained stage leaves complex bins for the following morph. Only the
    // last stage converts them to a playable waveform.
    if (transform == nullptr)
      return;
    transform->transformRealInverse(buffer + poly_float::kSize);

    for (int i = 0; i < poly_float::kSize; ++i) {
      buffer[i] = buffer[i + Wavetable::kWaveformSize];
      buffer[i + Wavetable::kWaveformSize + poly_float::kSize] = buffer[i + poly_float::kSize];
    }

#if DEBUG
    for (int i = 0; i < Wavetable::kWaveformSize + 2 * poly_float::kSize; ++i)
      VITAL_ASSERT(utils::isFinite(buffer[i]));
#endif
  }

  static force_inline void transformAndWrapBuffer(FourierTransform* transform, poly_float* buffer) {
    transformAndWrapBuffer(transform, (mono_float*)buffer);
  }

  template<class Source>
  static void passthroughMorph(const Source* wavetable_data,
                               int wavetable_index, poly_float* dest, FourierTransform* transform,
                               float shift, int last_harmonic, const poly_float* data_buffer) {
    const poly_float* frequency_amplitudes = wavetable_data->frequency_amplitudes[wavetable_index];
    const poly_float* normalized_frequencies = wavetable_data->normalized_frequencies[wavetable_index];

    poly_float* wave_start = dest + 1;
    int last_index = 2 * last_harmonic / poly_float::kSize;

    for (int i = 0; i <= last_index; ++i)
      wave_start[i] = frequency_amplitudes[i] * normalized_frequencies[i];

    for (int i = last_index + 1; i <= kMaxPolyIndex; ++i)
      wave_start[i] = 0.0f;

    transformAndWrapBuffer(transform, dest);
  }

  template<class Source>
  static void shepardMorph(const Source* wavetable_data,
                           int wavetable_index, poly_float* dest, FourierTransform* transform,
                           float shift, int last_harmonic, const poly_float* data_buffer) {
    static constexpr float kMinAmplitudeRatio = 2.0f;
    static constexpr float kMinAmplitudeAdd = 0.001f;
    const poly_float* poly_amplitudes = wavetable_data->frequency_amplitudes[wavetable_index];
    const poly_float* poly_normalized_frequencies = wavetable_data->normalized_frequencies[wavetable_index];

    poly_float* poly_wave_start = dest + 1;
    int last_index = 2 * last_harmonic / poly_float::kSize;

    float regular_amount = 1.0f - shift;
    for (int i = 0; i <= last_index; ++i) {
      poly_float value = poly_amplitudes[i] * poly_normalized_frequencies[i] * regular_amount;
      poly_wave_start[i] = value & constants::kSecondMask;
    }

    for (int i = last_index + 1; i <= kMaxPolyIndex; ++i)
      poly_wave_start[i] = 0.0f;

    const mono_float* frequency_amplitudes = (const mono_float*)wavetable_data->frequency_amplitudes[wavetable_index];
    const mono_float* normalized = (const mono_float*)wavetable_data->normalized_frequencies[wavetable_index];
    const mono_float* phases = (const mono_float*)wavetable_data->phases[wavetable_index];
    mono_float* wave_start = (mono_float*)(dest + 1);

    for (int i = 0; i <= last_harmonic; i += 2) {
      int real_index = 2 * i;
      int imag_index = real_index + 1;

      float fundamental_amplitude = frequency_amplitudes[real_index];
      float shepard_amplitude = frequency_amplitudes[i];
      float amplitude = fundamental_amplitude + (shepard_amplitude - fundamental_amplitude) * shift;

      float ratio = (fundamental_amplitude + kMinAmplitudeAdd) / (shepard_amplitude + kMinAmplitudeAdd);
      float real, imag;
      if (ratio < kMinAmplitudeRatio && ratio > (1.0f / kMinAmplitudeRatio)) {
        float fundamental_phase = phases[real_index] * (0.5f / kPi);
        float shepard_phase = phases[i] * (0.5f / kPi);
        float delta_phase = shepard_phase - fundamental_phase;
        int wraps = delta_phase;
        wraps = (wraps + 1) / 2;
        delta_phase -= 2.0f * wraps;

        float phase = fundamental_phase + delta_phase * shift;
        real = futils::sin(utils::mod(phase + 0.75f)[0] - 0.5f);
        imag = futils::sin(utils::mod(phase + 0.5f)[0] - 0.5f);
      }
      else {
        float fundamental_real = normalized[real_index];
        real = (normalized[i] - fundamental_real) * shift + fundamental_real;
        float fundamental_imag = normalized[real_index + 1];
        imag = (normalized[i + 1] - fundamental_imag) * shift + fundamental_imag;
      }

      wave_start[real_index] = amplitude * real;
      wave_start[imag_index] = amplitude * imag;
    }

    transformAndWrapBuffer(transform, dest);
  }

  // Where Spectral Time Skew reads a harmonic of the frame at `base_t` (its
  // index over the last frame there can be): `shift * shift_scale` further
  // along the table, folding back at its ends, as two frames to blend and how
  // far toward the second.
  struct SkewPosition {
    int from_index;
    float t;
  };

  static force_inline SkewPosition skewPosition(float base_t, float shift, float shift_scale, int num_frames) {
    float max_frame = kNumOscillatorWaveFrames - 1;
    poly_float base_value = poly_float(1.0f) - utils::mod((base_t + shift * shift_scale) * 0.5f) * 2.0f;
    float shifted_index = (1.0f - poly_float::abs(base_value)[0]) * max_frame;
    int from_index = std::min<int>(shifted_index, num_frames - 2);
    return { from_index, std::min(1.0f, shifted_index - from_index) };
  }

  // A harmonic's level and phase (as cosine and sine) blended between the
  // two frames of `position`. `real_index` is twice the harmonic number.
  template<class Source>
  static force_inline void readSkewedHarmonic(const Source* wavetable_data, SkewPosition position, int real_index,
                                              float& amplitude, float& real, float& imag) {
    int from_index = position.from_index;
    int to_index = from_index + 1;
    float t = position.t;
    const mono_float* from_amplitudes = (const mono_float*)wavetable_data->frequency_amplitudes[from_index];
    const mono_float* to_amplitudes = (const mono_float*)wavetable_data->frequency_amplitudes[to_index];
    amplitude = utils::interpolate(from_amplitudes[real_index], to_amplitudes[real_index], t);

    const mono_float* from_normalized = (const mono_float*)wavetable_data->normalized_frequencies[from_index];
    const mono_float* to_normalized = (const mono_float*)wavetable_data->normalized_frequencies[to_index];
    real = utils::interpolate(from_normalized[real_index], to_normalized[real_index], t);
    imag = utils::interpolate(from_normalized[real_index + 1], to_normalized[real_index + 1], t);
  }

  template<class Source>
  static void wavetableSkewMorph(const Source* wavetable_data,
                                 int wavetable_index, poly_float* dest, FourierTransform* transform,
                                 float shift, int last_harmonic, const poly_float* data_buffer) {
    mono_float* wave_start = (mono_float*)(dest + 1);

    int num_frames = wavetable_data->num_frames;
    if (num_frames <= 1) {
      passthroughMorph(wavetable_data, wavetable_index, dest, transform, shift, last_harmonic, data_buffer);
      return;
    }

    float dc_amplitude = wavetable_data->frequency_amplitudes[wavetable_index][0][0];
    float dc_real = wavetable_data->normalized_frequencies[wavetable_index][0][0];
    float dc_imag = wavetable_data->normalized_frequencies[wavetable_index][0][1];
    wave_start[0] = dc_amplitude * dc_real;
    wave_start[1] = dc_amplitude * dc_imag;

    float base_wavetable_t = wavetable_index / (kNumOscillatorWaveFrames - 1.0f);
    for (int i = 1; i <= last_harmonic; ++i) {
      float shift_scale = futils::log2(i) / Wavetable::kFrequencyBins;
      SkewPosition position = skewPosition(base_wavetable_t, shift, shift_scale, num_frames);
      int real_index = 2 * i;
      float amplitude, real, imag;
      readSkewedHarmonic(wavetable_data, position, real_index, amplitude, real, imag);
      wave_start[real_index] = amplitude * real;
      wave_start[real_index + 1] = amplitude * imag;
    }

    for (int i = 2 * (last_harmonic + 1); i < 2 * WaveFrame::kWaveformSize; ++i)
      wave_start[i] = 0.0f;

    transformAndWrapBuffer(transform, dest);
  }

  // Spectral Time Skew by `secondary_shift` applied to the output of one by
  // `primary_shift`. The second reads each harmonic from only two frames of
  // the first, so this works out those two values harmonic by harmonic
  // instead of running the first on every frame the second visits, which at a
  // strong skew is nearly all of them. Each value is split into level and
  // phase as the morph chain splits a morph's output for the next.
  static void doubleSkewMorph(const Wavetable::WavetableData* wavetable_data,
                              int wavetable_index, poly_float* dest, FourierTransform* transform,
                              float primary_shift, float secondary_shift, int last_harmonic) {
    int num_frames = wavetable_data->num_frames;
    if (num_frames <= 1) {
      passthroughMorph(wavetable_data, wavetable_index, dest, transform, primary_shift, last_harmonic, nullptr);
      return;
    }

    mono_float* wave_start = (mono_float*)(dest + 1);
    float dc_amplitude = wavetable_data->frequency_amplitudes[wavetable_index][0][0];
    wave_start[0] = dc_amplitude * wavetable_data->normalized_frequencies[wavetable_index][0][0];
    wave_start[1] = dc_amplitude * wavetable_data->normalized_frequencies[wavetable_index][0][1];

    float max_frame = kNumOscillatorWaveFrames - 1.0f;
    for (int i = 1; i <= last_harmonic; ++i) {
      float shift_scale = futils::log2(i) / Wavetable::kFrequencyBins;
      int real_index = 2 * i;
      SkewPosition outer = skewPosition(wavetable_index / max_frame, secondary_shift, shift_scale, num_frames);
      float levels[2], reals[2], imags[2];
      for (int k = 0; k < 2; ++k) {
        SkewPosition inner = skewPosition((outer.from_index + k) / max_frame, primary_shift, shift_scale, num_frames);
        float amplitude, real, imag;
        readSkewedHarmonic(wavetable_data, inner, real_index, amplitude, real, imag);
        real *= amplitude;
        imag *= amplitude;
        levels[k] = std::sqrt(real * real + imag * imag);
        float inverse = levels[k] > 0.0f ? 1.0f / levels[k] : 0.0f;
        reals[k] = levels[k] > 0.0f ? real * inverse : 1.0f;
        imags[k] = imag * inverse;
      }
      float amplitude = utils::interpolate(levels[0], levels[1], outer.t);
      wave_start[real_index] = amplitude * utils::interpolate(reals[0], reals[1], outer.t);
      wave_start[real_index + 1] = amplitude * utils::interpolate(imags[0], imags[1], outer.t);
    }

    for (int i = 2 * (last_harmonic + 1); i < 2 * kNumHarmonics; ++i)
      wave_start[i] = 0.0f;

    transformAndWrapBuffer(transform, dest);
  }

  template<class Source>
  static void phaseMorph(const Source* wavetable_data,
                         int wavetable_index, poly_float* dest, FourierTransform* transform,
                         float phase_shift, int last_harmonic, const poly_float* data_buffer) {
    static constexpr float kCenterMorph = 24.0f;

    const poly_float* frequency_amplitudes = wavetable_data->frequency_amplitudes[wavetable_index];
    const poly_float* normalized_frequencies = wavetable_data->normalized_frequencies[wavetable_index];

    poly_float* wave_start = dest + 1;
    int last_index = 2 * last_harmonic / poly_float::kSize;

    float offset = -(kCenterMorph - 1.0f) * (kCenterMorph - 1.0f) * phase_shift;
    poly_float value_offset(0.0f, 0.0f, 1.0f, 1.0f);
    poly_float phase_offset(0.25f, 0.0f, 0.25f, 0.0f);
    poly_float scale = 0.5f / kPi;
    for (int i = 0; i <= last_index; ++i) {
      poly_float amplitude = frequency_amplitudes[i];
      poly_float normalized = normalized_frequencies[i];
      poly_float index = value_offset + 2.0f * i;

      poly_float delta_center = (index - kCenterMorph) * (index - kCenterMorph) * phase_shift + offset;
      poly_float phase = utils::mod(delta_center * scale + phase_offset);
      poly_float shift = futils::sin1(phase);

      poly_float match_mult = normalized * shift;
      poly_float switch_mult = utils::swapStereo(normalized) * shift;
      poly_float real = match_mult - utils::swapStereo(match_mult);
      poly_float imag = switch_mult + utils::swapStereo(switch_mult);

      wave_start[i] = amplitude * utils::maskLoad(imag, real, constants::kLeftMask);
    }
    for (int i = last_index + 1; i <= kMaxPolyIndex; ++i)
      wave_start[i] = 0.0f;

    transformAndWrapBuffer(transform, dest);
  }

  template<class Source>
  static void smearMorph(const Source* wavetable_data,
                         int wavetable_index, poly_float* dest, FourierTransform* transform,
                         float smear, int last_harmonic, const poly_float* data_buffer) {
    const poly_float* frequency_amplitudes = wavetable_data->frequency_amplitudes[wavetable_index];
    const poly_float* normalized_frequencies = wavetable_data->normalized_frequencies[wavetable_index];

    poly_float* wave_start = dest + 1;
    int last_index = 2 * last_harmonic / poly_float::kSize;

    poly_float amplitude = frequency_amplitudes[0] * (1.0f - smear);
    wave_start[0] = amplitude * normalized_frequencies[0];

    for (int i = 1; i <= last_index; ++i) {
      poly_float original_amplitude = frequency_amplitudes[i];
      amplitude = utils::interpolate(original_amplitude, amplitude, smear);

      wave_start[i] = amplitude * normalized_frequencies[i];
      amplitude *= (i + 0.25f) / i;
    }

    for (int i = last_index + 1; i <= kMaxPolyIndex; ++i)
      wave_start[i] = 0.0f;

    transformAndWrapBuffer(transform, dest);
  }

  template<class Source>
  static void lowPassMorph(const Source* wavetable_data,
                           int wavetable_index, poly_float* dest, FourierTransform* transform,
                           float cutoff_t, int last_harmonic, const poly_float* data_buffer) {
    const poly_float* frequency_amplitudes = wavetable_data->frequency_amplitudes[wavetable_index];
    const poly_float* normalized_frequencies = wavetable_data->normalized_frequencies[wavetable_index];

    poly_float* wave_start = dest + 1;
    float cutoff = futils::pow(2.0f, (Wavetable::kFrequencyBins - 1) * cutoff_t) + 1.0f;
    int last_index = 2 * last_harmonic / poly_float::kSize;
    float poly_cutoff = std::min(last_index + 1.0f, 2.0f * cutoff / poly_float::kSize);
    last_index = std::min<int>(last_index, poly_cutoff);
    float t = poly_float::kSize * (poly_cutoff - last_index) / 2.0f;

    for (int i = 0; i <= last_index; ++i)
      wave_start[i] = frequency_amplitudes[i] * normalized_frequencies[i];

    for (int i = last_index + 1; i <= kMaxPolyIndex; ++i)
      wave_start[i] = 0.0f;

    poly_float last_mult = 1.0f;
    if (t >= 1.0f)
      last_mult = poly_float(1.0f, 1.0f, t - 1.0f, t - 1.0f);
    else
      last_mult = poly_float(t, t, 0.0f, 0.0f);

    wave_start[last_index] = wave_start[last_index] * last_mult;

    transformAndWrapBuffer(transform, dest);
  }

  template<class Source>
  static void highPassMorph(const Source* wavetable_data,
                            int wavetable_index, poly_float* dest, FourierTransform* transform,
                            float cutoff_t, int last_harmonic, const poly_float* data_buffer) {
    const poly_float* frequency_amplitudes = wavetable_data->frequency_amplitudes[wavetable_index];
    const poly_float* normalized_frequencies = wavetable_data->normalized_frequencies[wavetable_index];

    poly_float* wave_start = dest + 1;
    float cutoff = futils::pow(2.0f, (Wavetable::kFrequencyBins - 1) * cutoff_t);
    cutoff *= (kNumHarmonics + 1.0f) / kNumHarmonics;
    int last_index = 2 * last_harmonic / poly_float::kSize;
    float poly_cutoff = std::min(last_index + 1.0f, 2.0f * cutoff / poly_float::kSize);
    int start_index = poly_cutoff;
    float t = poly_float::kSize * (poly_cutoff - start_index) / 2.0f;

    for (int i = 0; i < start_index; ++i)
      wave_start[i] = 0.0f;

    for (int i = start_index; i <= last_index; ++i)
      wave_start[i] = frequency_amplitudes[i] * normalized_frequencies[i];

    for (int i = last_index + 1; i <= kMaxPolyIndex; ++i)
      wave_start[i] = 0.0f;

    poly_float last_mult = 1.0f;
    if (t >= 1.0f)
      last_mult = poly_float(0.0f, 0.0f, 2.0f - t, 2.0f - t);
    else
      last_mult = poly_float(1.0f - t, 1.0f - t, 1.0f, 1.0f);

    wave_start[start_index] = wave_start[start_index] * last_mult;

    transformAndWrapBuffer(transform, dest);
  }

  template<class Source>
  static void evenOddVocodeMorph(const Source* wavetable_data,
                                 int wavetable_index, poly_float* dest, FourierTransform* transform,
                                 float shift, int last_harmonic, const poly_float* data_buffer) {
    mono_float* wave_start = (mono_float*)(dest + 1);
    int last_index = std::min<int>(last_harmonic, WaveFrame::kWaveformSize / (2 * shift));

    const mono_float* amplitudes = (const mono_float*)wavetable_data->frequency_amplitudes[wavetable_index];
    const mono_float* normalized = (const mono_float*)wavetable_data->normalized_frequencies[wavetable_index];

    float dc_amplitude = amplitudes[0];
    wave_start[0] = dc_amplitude * normalized[0];
    wave_start[1] = dc_amplitude * normalized[1];

    for (int i = 1; i <= last_index; ++i) {
      float shifted_index = std::max(1.0f, i * shift);
      int index_start = shifted_index;
      index_start = index_start - (i + index_start) % 2;
      VITAL_ASSERT(index_start >= 0 && index_start < kNumHarmonics);

      float t = (shifted_index - index_start) * 0.5f;
      int real_index1 = 2 * index_start;
      int real_index2 = real_index1 + 4;
      float amplitude_from = amplitudes[real_index1];
      float amplitude_to = amplitudes[real_index2];
      float real_from = amplitude_from * normalized[real_index1];
      float real_to = amplitude_to * normalized[real_index2];
      float imag_from = amplitude_from * normalized[real_index1 + 1];
      float imag_to = amplitude_to * normalized[real_index2 + 1];

      VITAL_ASSERT(utils::isFinite(real_from) && utils::isFinite(real_to));
      VITAL_ASSERT(utils::isFinite(imag_from) && utils::isFinite(imag_to));

      int real_index = 2 * i;
      wave_start[real_index] = shift * utils::interpolate(real_from, real_to, t);
      wave_start[real_index + 1] = shift * utils::interpolate(imag_from, imag_to, t);
    }
    for (int i = 2 * (last_index + 1); i < 2 * kNumHarmonics; ++i)
      wave_start[i] = 0.0f;

    transformAndWrapBuffer(transform, dest);
  }

  template<class Source>
  static void harmonicScaleMorph(const Source* wavetable_data,
                                 int wavetable_index, poly_float* dest, FourierTransform* transform,
                                 float shift, int last_harmonic, const poly_float* data_buffer) {
    mono_float* wave_start = (mono_float*)(dest + 1);
    memset(wave_start, 0, 2 * WaveFrame::kWaveformSize * sizeof(mono_float));
    int harmonics = std::min<int>(kNumHarmonics, (last_harmonic - 1) / shift + 1);

    const mono_float* amplitudes = (const mono_float*)wavetable_data->frequency_amplitudes[wavetable_index];
    const mono_float* normalized = (const mono_float*)wavetable_data->normalized_frequencies[wavetable_index];

    float dc_amplitude = amplitudes[0];
    wave_start[0] = dc_amplitude * normalized[0];
    wave_start[1] = dc_amplitude * normalized[1];

    for (int i = 1; i <= harmonics; ++i) {
      float shifted_index = std::max(1.0f, (i - 1) * shift + 1);
      int dest_index = shifted_index;
      VITAL_ASSERT(dest_index >= 0 && dest_index <= kNumHarmonics);

      float t = shifted_index - dest_index;
      float real_amount = normalized[2 * i];
      float imag_amount = normalized[2 * i + 1];
      float amplitude = amplitudes[2 * i];
      float amplitude1 = (1.0f - t) * amplitude;
      float amplitude2 = t * amplitude;

      int real_index1 = 2 * dest_index;
      int imaginary_index1 = real_index1 + 1;
      wave_start[real_index1] += amplitude1 * real_amount;
      wave_start[imaginary_index1] += amplitude1 * imag_amount;

      int real_index2 = imaginary_index1 + 1;
      int imaginary_index2 = real_index2 + 1;
      wave_start[real_index2] += amplitude2 * real_amount;
      wave_start[imaginary_index2] += amplitude2 * imag_amount;
    }

    transformAndWrapBuffer(transform, dest);
  }

  template<class Source>
  static void inharmonicScaleMorph(const Source* wavetable_data,
                                   int wavetable_index, poly_float* dest, FourierTransform* transform,
                                   float mult, int last_harmonic, const poly_float* data_buffer) {
    poly_float* poly_data_start = dest + 2 + kMaxPolyIndex;

    // Each pass places harmonics 4i to 4i + 3. The loop below stops at the
    // first harmonic placed above 2 * last_harmonic, so the table can stop
    // after a pass that places all four there.
    poly_float offset(0.0f, 2.0f, 1.0f, 3.0f);
    poly_float first_unused = 2.0f * last_harmonic + 1.0f;
    for (int i = 0; i <= kMaxPolyIndex / 2; ++i) {
      poly_float index = offset + i * 4;
      poly_float octave = futils::log2(index);
      poly_float power = octave * (1.0f / (Wavetable::kFrequencyBins - 1.0f));
      poly_float shift = futils::pow(mult, power);
      poly_float shifted_index = utils::max(1.0f, shift * (index - 1.0f) + 1.0f);
      poly_data_start[2 * i] = shifted_index;
      poly_data_start[2 * i + 1] = utils::swapStereo(shifted_index);
      if (!poly_float::lessThan(shifted_index, first_unused).anyMask())
        break;
    }

    const mono_float* amplitudes = (const mono_float*)wavetable_data->frequency_amplitudes[wavetable_index];
    const mono_float* normalized = (const mono_float*)wavetable_data->normalized_frequencies[wavetable_index];
    mono_float* wave_start = (mono_float*)(dest + 1);
    mono_float* index_data = (mono_float*)(poly_data_start);
    memset(wave_start, 0, 2 * kNumHarmonics * sizeof(mono_float));

    float dc_amplitude = amplitudes[0];
    wave_start[0] = dc_amplitude * normalized[0];
    wave_start[1] = dc_amplitude * normalized[1];

    int processed_index = 1;
    for (; processed_index <= kNumHarmonics; ++processed_index) {
      int index = 2 * processed_index;
      float shifted_index = index_data[index];
      int dest_index = shifted_index;
      if (dest_index > 2 * last_harmonic)
        break;
      VITAL_ASSERT(dest_index >= 0 && dest_index <= kNumHarmonics * 2);

      float t = shifted_index - dest_index;
      float amplitude = amplitudes[index];
      float real = normalized[index];
      float imag = normalized[index + 1];
      VITAL_ASSERT(real < 10000.0f);
      VITAL_ASSERT(imag < 10000.0f);

      int real_index = 2 * dest_index;
      float value1 = (1.0f - t) * amplitude;
      wave_start[real_index] += value1 * real;
      wave_start[real_index + 1] += value1 * imag;
      float value2 = t * amplitude;
      wave_start[real_index + 2] += value2 * real;
      wave_start[real_index + 3] += value2 * imag;
    }

    transformAndWrapBuffer(transform, dest);
  }

  template<class Source>
  static void randomAmplitudeMorph(const Source* wavetable_data,
                                   int wavetable_index, poly_float* dest, FourierTransform* transform,
                                   float shift, int last_harmonic, const poly_float* data_buffer) {
    const poly_float* frequency_amplitudes = wavetable_data->frequency_amplitudes[wavetable_index];
    const poly_float* normalized_frequencies = wavetable_data->normalized_frequencies[wavetable_index];

    poly_float* wave_start = dest + 1;
    int last_index = 2 * last_harmonic / poly_float::kSize;
    int index = std::min<int>(shift, kRandomAmplitudeStages - 2);
    float amount = shift / kRandomAmplitudeStages;
    float t = shift - index;
    poly_float scale = shift;
    poly_float center = poly_float(1.0f) - scale;
    poly_float mult = 1.0f + shift;

    const poly_float* buffer1 = data_buffer + index * kNumHarmonics / poly_float::kSize;
    const poly_float* buffer2 = data_buffer + (index + 1) * kNumHarmonics / poly_float::kSize;

    poly_float random_t(amount, 1.0f - amount, amount, 1.0f - amount);
    for (int i = 0; i <= last_index; ++i) {
      poly_float random_value1 = buffer1[i] & constants::kLeftMask;
      random_value1 = random_value1 + utils::swapStereo(random_value1);
      poly_float random_value2 = buffer2[i] & constants::kLeftMask;
      random_value2 = random_value2 + utils::swapStereo(random_value2);
      poly_float random1 = mult * utils::max(center - scale * random_value1, 0.0f);
      poly_float random2 = mult * utils::max(center - scale * random_value2, 0.0f);
      poly_float amplitude = utils::min(utils::interpolate(random1, random2, t) * frequency_amplitudes[i], 1024.0f);

      wave_start[i] = amplitude * normalized_frequencies[i];
    }
    for (int i = last_index + 1; i <= kMaxPolyIndex; ++i)
      wave_start[i] = 0.0f;

    transformAndWrapBuffer(transform, dest);
  }

  // A feedforward comb across the harmonics: |cos(pi h d)| silences each
  // harmonic h where h d is a whole number plus a half. d is the comb's delay
  // in periods of the fundamental, so the notches follow the played note.
  template<class Source>
  static void combMorph(const Source* wavetable_data,
                        int wavetable_index, poly_float* dest, FourierTransform* transform,
                        float delay, int last_harmonic, const poly_float* data_buffer) {
    const poly_float* frequency_amplitudes = wavetable_data->frequency_amplitudes[wavetable_index];
    const poly_float* normalized_frequencies = wavetable_data->normalized_frequencies[wavetable_index];

    poly_float* wave_start = dest + 1;
    int last_index = 2 * last_harmonic / poly_float::kSize;

    for (int i = 0; i <= last_index; ++i) {
      poly_float turns = utils::mod(harmonicNumbers(i) * (0.5f * delay) + 0.25f);
      poly_float gain = poly_float::abs(futils::sin1(turns));
      wave_start[i] = gain * frequency_amplitudes[i] * normalized_frequencies[i];
    }
    for (int i = last_index + 1; i <= kMaxPolyIndex; ++i)
      wave_start[i] = 0.0f;

    transformAndWrapBuffer(transform, dest);
  }

  // Magnitude of a four-pole ladder low pass at x times its cutoff, unity at
  // DC: (1 + k) / |(1 + jx)^4 + k|.
  static force_inline poly_float ladderLowPassGain(poly_float x) {
    poly_float x2 = x * x;
    poly_float real = x2 * (x2 - 6.0f) + (1.0f + kLadderFeedback);
    poly_float imag = x * (poly_float(1.0f) - x2) * 4.0f;
    return poly_float(1.0f + kLadderFeedback) / utils::sqrt(real * real + imag * imag);
  }

  // A resonant four-pole low pass on the harmonics, magnitude only, with the
  // cutoff from the fundamental (0%) to harmonic 1024 (100%). Where the peak
  // would lift the fundamental, the whole spectrum is scaled to keep the
  // fundamental at its level, so low cutoffs do not jump in loudness.
  template<class Source>
  static void resonantLowPassMorph(const Source* wavetable_data,
                                   int wavetable_index, poly_float* dest, FourierTransform* transform,
                                   float cutoff_t, int last_harmonic, const poly_float* data_buffer) {
    const poly_float* frequency_amplitudes = wavetable_data->frequency_amplitudes[wavetable_index];
    const poly_float* normalized_frequencies = wavetable_data->normalized_frequencies[wavetable_index];

    poly_float* wave_start = dest + 1;
    int last_index = 2 * last_harmonic / poly_float::kSize;

    float inverse_cutoff = futils::exp2(-(Wavetable::kFrequencyBins - 1) * cutoff_t);
    float scale = 1.0f / std::max(1.0f, ladderLowPassGain(inverse_cutoff)[0]);
    for (int i = 0; i <= last_index; ++i) {
      poly_float gain = ladderLowPassGain(harmonicNumbers(i) * inverse_cutoff) * scale;
      wave_start[i] = gain * frequency_amplitudes[i] * normalized_frequencies[i];
    }
    for (int i = last_index + 1; i <= kMaxPolyIndex; ++i)
      wave_start[i] = 0.0f;

    transformAndWrapBuffer(transform, dest);
  }

  // 0% keeps only the even harmonics, 50% leaves the wave alone and 100% keeps
  // only the odd ones. DC and the fundamental always stay, so the pitch holds.
  template<class Source>
  static void oddEvenMorph(const Source* wavetable_data,
                           int wavetable_index, poly_float* dest, FourierTransform* transform,
                           float balance, int last_harmonic, const poly_float* data_buffer) {
    const poly_float* frequency_amplitudes = wavetable_data->frequency_amplitudes[wavetable_index];
    const poly_float* normalized_frequencies = wavetable_data->normalized_frequencies[wavetable_index];

    poly_float* wave_start = dest + 1;
    int last_index = 2 * last_harmonic / poly_float::kSize;

    float even_gain = std::min(1.0f, 2.0f - 2.0f * balance);
    float odd_gain = std::min(1.0f, 2.0f * balance);
    // After the first poly_float, which holds DC and the fundamental, harmonic
    // 2i is even and 2i + 1 odd.
    poly_float gain(even_gain, even_gain, odd_gain, odd_gain);

    wave_start[0] = frequency_amplitudes[0] * normalized_frequencies[0];
    for (int i = 1; i <= last_index; ++i)
      wave_start[i] = gain * frequency_amplitudes[i] * normalized_frequencies[i];
    for (int i = last_index + 1; i <= kMaxPolyIndex; ++i)
      wave_start[i] = 0.0f;

    transformAndWrapBuffer(transform, dest);
  }

  // Moves every harmonic up by the same number of harmonics; their spacing, and
  // so the pitch, stays. A fractional shift reads the spectrum between two
  // source harmonics: the level is interpolated and the phase turns the short
  // way, so the level holds between whole steps and the waveform changes
  // smoothly as the shift moves.
  template<class Source>
  static void harmonicShiftMorph(const Source* wavetable_data,
                                 int wavetable_index, poly_float* dest, FourierTransform* transform,
                                 float shift, int last_harmonic, const poly_float* data_buffer) {
    const mono_float* amplitudes = (const mono_float*)wavetable_data->frequency_amplitudes[wavetable_index];
    const mono_float* normalized = (const mono_float*)wavetable_data->normalized_frequencies[wavetable_index];
    const mono_float* phases = (const mono_float*)wavetable_data->phases[wavetable_index];
    mono_float* wave_start = (mono_float*)(dest + 1);

    int whole_shift = shift;
    float t = shift - whole_shift;
    int first_harmonic = std::min(whole_shift + 1, last_harmonic + 1);

    wave_start[0] = amplitudes[0] * normalized[0];
    wave_start[1] = amplitudes[0] * normalized[1];
    for (int i = 2; i < 2 * first_harmonic; ++i)
      wave_start[i] = 0.0f;

    for (int h = first_harmonic; h <= last_harmonic; ++h) {
      // Harmonic h reads source harmonic h - shift, between `from` and `to`.
      int from = 2 * (h - whole_shift);
      int to = from - 2;
      float amplitude, real, imag;
      if (t == 0.0f || to == 0) {
        // A whole shift, or the moved fundamental fading in: DC never moves.
        amplitude = to == 0 ? (1.0f - t) * amplitudes[from] : amplitudes[from];
        real = normalized[from];
        imag = normalized[from + 1];
      }
      else {
        amplitude = utils::interpolate(amplitudes[from], amplitudes[to], t);
        float from_phase = phases[from] * (0.5f / kPi);
        float delta_phase = phases[to] * (0.5f / kPi) - from_phase;
        delta_phase -= std::round(delta_phase);
        float phase = from_phase + delta_phase * t;
        real = futils::sin(utils::mod(phase + 0.75f)[0] - 0.5f);
        imag = futils::sin(utils::mod(phase + 0.5f)[0] - 0.5f);
      }
      wave_start[2 * h] = amplitude * real;
      wave_start[2 * h + 1] = amplitude * imag;
    }
    for (int i = 2 * (last_harmonic + 1); i < 2 * kNumHarmonics; ++i)
      wave_start[i] = 0.0f;

    transformAndWrapBuffer(transform, dest);
  }

  // The level of the loudest harmonic up to poly index `last_index`, DC left out.
  static force_inline float loudestHarmonic(const poly_float* frequency_amplitudes, int last_index) {
    poly_float loudest = frequency_amplitudes[0] * poly_float(0.0f, 0.0f, 1.0f, 1.0f);
    for (int i = 1; i <= last_index; ++i)
      loudest = utils::max(loudest, frequency_amplitudes[i]);
    return std::max(std::max(loudest[0], loudest[1]), std::max(loudest[2], loudest[3]));
  }

  // Raises each harmonic's level, relative to the loudest, to `power`: below 1
  // the levels even out, above 1 the strongest harmonics take over. The result
  // is scaled so that neither its energy nor the sum of its levels, which
  // bounds its peak, grows. DC keeps its level, and harmonics 80 dB or more
  // below the loudest stay silent, so a pure wave gains no noise.
  template<class Source>
  static void spectralContrastMorph(const Source* wavetable_data,
                                    int wavetable_index, poly_float* dest, FourierTransform* transform,
                                    float power, int last_harmonic, const poly_float* data_buffer) {
    static constexpr mono_float kSilentRatio = 0.0001f;
    // Keeps exp2 far above the smallest normal float.
    static constexpr mono_float kMinExponent = -100.0f;

    const poly_float* frequency_amplitudes = wavetable_data->frequency_amplitudes[wavetable_index];
    const poly_float* normalized_frequencies = wavetable_data->normalized_frequencies[wavetable_index];
    poly_float* wave_start = dest + 1;
    int last_index = 2 * last_harmonic / poly_float::kSize;
    const poly_float dc_lanes(1.0f, 1.0f, 0.0f, 0.0f);
    const poly_float harmonic_lanes(0.0f, 0.0f, 1.0f, 1.0f);

    float max_amplitude = loudestHarmonic(frequency_amplitudes, last_index);
    if (power == 1.0f || max_amplitude <= 0.0f) {
      passthroughMorph(wavetable_data, wavetable_index, dest, transform, power, last_harmonic, data_buffer);
      return;
    }

    float inverse_max = 1.0f / max_amplitude;
    poly_float energy = 0.0f;
    poly_float level_sum = 0.0f;
    poly_float shaped_energy = 0.0f;
    poly_float shaped_sum = 0.0f;
    for (int i = 0; i <= last_index; ++i) {
      poly_float amplitude = i == 0 ? frequency_amplitudes[0] * harmonic_lanes : frequency_amplitudes[i];
      poly_float ratio = amplitude * inverse_max;
      poly_float exponent = utils::max(futils::log2(utils::max(ratio, kSilentRatio)) * power, kMinExponent);
      poly_float shaped = utils::maskLoad(poly_float(0.0f), futils::exp2(exponent) * max_amplitude,
                                          poly_float::greaterThan(ratio, kSilentRatio));
      energy += amplitude * amplitude;
      level_sum += amplitude;
      shaped_energy += shaped * shaped;
      shaped_sum += shaped;
      wave_start[i] = shaped;
    }

    // The loudest harmonic keeps its level, so both shaped sums are above zero.
    float scale = std::min(std::sqrt(energy.sum() / shaped_energy.sum()), level_sum.sum() / shaped_sum.sum());
    for (int i = 0; i <= last_index; ++i)
      wave_start[i] = wave_start[i] * scale * normalized_frequencies[i];
    wave_start[0] += dc_lanes * frequency_amplitudes[0] * normalized_frequencies[0];
    for (int i = last_index + 1; i <= kMaxPolyIndex; ++i)
      wave_start[i] = 0.0f;

    transformAndWrapBuffer(transform, dest);
  }

  // Lets through only the harmonics near the loudest. `threshold` is the
  // lowest level that passes whole, as log2 of its ratio to the loudest (0 or
  // below; -1 is 6 dB down). Each harmonic fades out over the 6 dB below it,
  // so sweeping the threshold never switches a harmonic abruptly. What passes
  // keeps its level, and DC always passes.
  template<class Source>
  static void spectralGateMorph(const Source* wavetable_data,
                                int wavetable_index, poly_float* dest, FourierTransform* transform,
                                float threshold, int last_harmonic, const poly_float* data_buffer) {
    // Keeps log2 finite; a silent harmonic stays silent at any gain.
    static constexpr mono_float kMinRatio = 1e-9f;

    const poly_float* frequency_amplitudes = wavetable_data->frequency_amplitudes[wavetable_index];
    const poly_float* normalized_frequencies = wavetable_data->normalized_frequencies[wavetable_index];
    poly_float* wave_start = dest + 1;
    int last_index = 2 * last_harmonic / poly_float::kSize;

    float max_amplitude = loudestHarmonic(frequency_amplitudes, last_index);
    if (max_amplitude <= 0.0f) {
      passthroughMorph(wavetable_data, wavetable_index, dest, transform, threshold, last_harmonic, data_buffer);
      return;
    }

    float inverse_max = 1.0f / max_amplitude;
    float open_offset = 1.0f - threshold;
    for (int i = 0; i <= last_index; ++i) {
      poly_float ratio = utils::max(frequency_amplitudes[i] * inverse_max, kMinRatio);
      poly_float gain = utils::clamp(futils::log2(ratio) + open_offset, 0.0f, 1.0f);
      wave_start[i] = gain * frequency_amplitudes[i] * normalized_frequencies[i];
    }
    wave_start[0] = utils::maskLoad(wave_start[0], frequency_amplitudes[0] * normalized_frequencies[0],
                                    constants::kFirstMask);
    for (int i = last_index + 1; i <= kMaxPolyIndex; ++i)
      wave_start[i] = 0.0f;

    transformAndWrapBuffer(transform, dest);
  }

  // Formant centres in Hz for A, E, I, O and U. F1 to F3 are Peterson and
  // Barney's (1952) averages for adult men; F4 and F5 are typical values.
  static constexpr mono_float kVowelFormants[kNumVowels][kNumVowelFormants] = {
    { 730.0f, 1090.0f, 2440.0f, 3300.0f, 3750.0f },
    { 530.0f, 1840.0f, 2480.0f, 3300.0f, 3750.0f },
    { 270.0f, 2290.0f, 3010.0f, 3300.0f, 3750.0f },
    { 570.0f, 840.0f, 2410.0f, 3300.0f, 3750.0f },
    { 300.0f, 870.0f, 2240.0f, 3300.0f, 3750.0f }
  };
  static constexpr mono_float kFormantGains[kNumVowelFormants] = { 1.0f, 0.5f, 0.25f, 0.125f, 0.0625f };
  static constexpr mono_float kFormantBandwidths[kNumVowelFormants] = { 80.0f, 100.0f, 120.0f, 150.0f, 200.0f };
  // The note's frequency when the caller gives none: C3.
  static constexpr mono_float kDefaultVowelFundamental = 130.81f;

  // A bank of formant peaks placed in Hz, so a vowel stays the same vowel on
  // every note. `position` glides through A, E, I, O and U (0 to 4), moving
  // each formant geometrically. data_buffer[0][0] is the note's frequency in
  // Hz. The result keeps the wave's energy, so vowels and notes stay level.
  template<class Source>
  static void vowelMorph(const Source* wavetable_data,
                         int wavetable_index, poly_float* dest, FourierTransform* transform,
                         float position, int last_harmonic, const poly_float* data_buffer) {
    const poly_float* frequency_amplitudes = wavetable_data->frequency_amplitudes[wavetable_index];
    const poly_float* normalized_frequencies = wavetable_data->normalized_frequencies[wavetable_index];
    poly_float* wave_start = dest + 1;
    int last_index = 2 * last_harmonic / poly_float::kSize;
    const poly_float dc_lanes(1.0f, 1.0f, 0.0f, 0.0f);
    const poly_float harmonic_lanes(0.0f, 0.0f, 1.0f, 1.0f);

    float fundamental = std::max(1.0f, data_buffer ? data_buffer[0][0] : kDefaultVowelFundamental);
    int from_vowel = utils::iclamp(static_cast<int>(position), 0, kNumVowels - 2);
    float t = utils::clamp(position - from_vowel, 0.0f, 1.0f);
    // Each formant's centre, in harmonics, and the inverse of its half bandwidth.
    float centres[kNumVowelFormants];
    float sharpness[kNumVowelFormants];
    for (int f = 0; f < kNumVowelFormants; ++f) {
      float from = futils::log2(kVowelFormants[from_vowel][f]);
      float to = futils::log2(kVowelFormants[from_vowel + 1][f]);
      centres[f] = futils::exp2(from + (to - from) * t) / fundamental;
      sharpness[f] = 2.0f * fundamental / kFormantBandwidths[f];
    }

    poly_float energy = 0.0f;
    poly_float filtered_energy = 0.0f;
    for (int i = 0; i <= last_index; ++i) {
      poly_float harmonic = harmonicNumbers(i);
      poly_float gain = 0.0f;
      for (int f = 0; f < kNumVowelFormants; ++f) {
        poly_float distance = (harmonic - centres[f]) * sharpness[f];
        gain += poly_float(kFormantGains[f]) / utils::sqrt(distance * distance + 1.0f);
      }
      poly_float amplitude = i == 0 ? frequency_amplitudes[0] * harmonic_lanes : frequency_amplitudes[i];
      poly_float filtered = amplitude * gain;
      energy += amplitude * amplitude;
      filtered_energy += filtered * filtered;
      wave_start[i] = filtered * normalized_frequencies[i];
    }

    float filtered_total = filtered_energy.sum();
    float scale = filtered_total > 0.0f ? std::sqrt(energy.sum() / filtered_total) : 1.0f;
    for (int i = 0; i <= last_index; ++i)
      wave_start[i] = wave_start[i] * scale;
    wave_start[0] += dc_lanes * frequency_amplitudes[0] * normalized_frequencies[0];
    for (int i = last_index + 1; i <= kMaxPolyIndex; ++i)
      wave_start[i] = 0.0f;

    transformAndWrapBuffer(transform, dest);
  }
} // namespace vital
