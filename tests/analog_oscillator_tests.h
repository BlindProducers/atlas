#include "source_types.h"
// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "oscillator_warp_fixture.h"
#include "wavetable_reference_tests.h"
#include "../src/common/wavetable/wavetable_creator.h"
#include "../src/plugin/synth_editor.h"
#include <complex>
#include <fstream>

namespace analog_oscillator_tests {
  using O = vital::SynthOscillator;

  namespace A = vital::analog;

  struct AnalogFixture : oscillator_warp_tests::Fixture<O> {
    AnalogFixture(int rate, int waveform, float shape = 0.0f, int voices = 1, int active = 1) :
        oscillator_warp_tests::Fixture<O>(rate, voices, active) {
      set(O::kOscillatorType, O::kAnalogType);
      set(O::kAnalogWaveform, waveform);
      set(O::kAnalogShape, shape);
      set(O::kSubOctave, A::kSubOctaveDown1);
      set(O::kSubWaveform, A::kSubSquare);
    }

    // The first block starts a note, as the voice handler does. The FM and
    // ring mod source is the usual moving test signal, or a constant.
    bool note_started = false;
    bool constant_modulation = false;
    float modulation_value = 0.0f;
    void process(int block) {
      auto* reset = controls[O::kReset].output();
      if (!note_started)
        reset->trigger(vital::poly_mask(A::kUninitializedStep), vital::kVoiceOn, 0);
      for (int i = 0; i < block; ++i)
        modulation.buffer[i] = constant_modulation ? vital::poly_float(modulation_value) : movingModulation(time + i);
      oscillator->process(block);
      time += block;
      reset->clearTrigger();
      note_started = true;
    }

    static vital::poly_float movingModulation(int sample) {
      const float t = float(sample);
      return vital::poly_float(.6f * std::sin(t * .021f), .4f * std::cos(t * .018f),
                               .5f * std::cos(t * .027f), .7f * std::sin(t * .031f));
    }

    void distortion(int primary, float primary_amount, int secondary = O::kNone, float secondary_amount = .5f) {
      set(O::kDistortionType, primary);
      set(O::kDistortionAmount, primary_amount);
      set(O::kSecondaryDistortionType, secondary);
      set(O::kSecondaryDistortionAmount, secondary_amount);
    }

    void fixedFrequency(float frequency) {
      set(O::kMidiTrack, 0);
      set(O::kFixedFrequencyMode, 1);
      set(O::kFixedFrequency, frequency);
    }

    // Samples of every output lane from the same render, after letting
    // parameter smoothing settle.
    std::array<std::vector<float>, vital::poly_float::kSize> lanes(int samples, int output = O::kRaw, int block = 128) {
      for (int b = 0; b < 16; ++b)
        process(block);
      std::array<std::vector<float>, vital::poly_float::kSize> result;
      while (static_cast<int>(result[0].size()) < samples) {
        process(block);
        for (int i = 0; i < block && static_cast<int>(result[0].size()) < samples; ++i)
          for (int lane = 0; lane < vital::poly_float::kSize; ++lane)
            result[lane].push_back(oscillator->output(output)->buffer[i][lane]);
      }
      return result;
    }

    std::vector<float> lane(int samples, int lane_index = 0, int output = O::kRaw) {
      return lanes(samples, output)[lane_index];
    }
  };

  // Power per DFT bin, for signals that are periodic in the window.
  std::vector<double> powerSpectrum(const std::vector<float>& samples) {
    const int size = static_cast<int>(samples.size());
    std::vector<double> power(size / 2 + 1);
    for (int k = 0; k <= size / 2; ++k) {
      const double w = 2.0 * juce::MathConstants<double>::pi * k / size;
      std::complex<double> step(std::cos(w), -std::sin(w)), rotation(1.0, 0.0), sum(0.0, 0.0);
      for (int n = 0; n < size; ++n) {
        sum += double(samples[n]) * rotation;
        rotation *= step;
        if ((n & 255) == 255)
          rotation /= std::abs(rotation);
      }
      power[k] = std::norm(sum);
    }
    return power;
  }

  // Energy outside the harmonics of `fundamental_bin`, relative to the total, in dB.
  double aliasingDb(const std::vector<float>& samples, int fundamental_bin) {
    const auto power = powerSpectrum(samples);
    double harmonic = 0.0, other = 0.0;
    for (size_t k = 1; k < power.size(); ++k)
      (k % fundamental_bin == 0 ? harmonic : other) += power[k];
    return 10.0 * std::log10(std::max(1e-30, other / std::max(1e-30, harmonic + other)));
  }

  double rms(const std::vector<float>& samples) {
    double sum = 0.0;
    for (float sample : samples) sum += double(sample) * sample;
    return std::sqrt(sum / std::max<size_t>(1, samples.size()));
  }

  double mean(const std::vector<float>& samples) {
    double sum = 0.0;
    for (float sample : samples) sum += sample;
    return sum / std::max<size_t>(1, samples.size());
  }

  double correlation(const std::vector<float>& a, const std::vector<float>& b, int offset = 0) {
    double ab = 0.0, aa = 0.0, bb = 0.0;
    for (size_t i = 0; i + offset < b.size() && i < a.size(); ++i) {
      ab += double(a[i]) * b[i + offset];
      aa += double(a[i]) * a[i];
      bb += double(b[i + offset]) * b[i + offset];
    }
    return ab / std::sqrt(std::max(1e-30, aa * bb));
  }

  double toDb(double ratio) { return 20.0 * std::log10(std::max(1e-30, ratio)); }

  // A falling saw without any band-limiting, for comparison.
  std::vector<float> naiveSaw(float frequency, int rate, int samples) {
    std::vector<float> result(samples);
    double t = 0.0;
    for (int i = 0; i < samples; ++i) {
      t += frequency / rate;
      t -= std::floor(t);
      double u = t + 0.5 - std::floor(t + 0.5);
      result[i] = float(1.0 - 2.0 * u);
    }
    return result;
  }

  void testLevelMatchesDefaultWavetable() {
    vital::Wavetable table(vital::kNumOscillatorWaveFrames);
    WavetableCreator creator(&table);
    creator.loadDefaultCreator();
    creator.render();
    for (float frequency : {55.0f, 110.0f, 440.0f}) {
      AnalogFixture analog(48000, A::kSaw);
      analog.fixedFrequency(frequency);
      AnalogFixture wavetable(48000, A::kSaw);
      wavetable.set(O::kOscillatorType, O::kWavetableType);
      wavetable.oscillator = std::make_unique<O>(&table);
      for (int i = 0; i < O::kNumInputs; ++i) wavetable.oscillator->plug(&wavetable.controls[i], i);
      wavetable.oscillator->setSampleRate(48000);
      wavetable.fixedFrequency(frequency);
      const auto a = analog.lane(9600);
      const auto w = wavetable.lane(9600);
      const double difference = toDb(rms(a) / rms(w));
      const double match = correlation(a, w);
      std::cout << "Saw level vs default wavetable at " << frequency << " Hz: " << difference
                << " dB, correlation " << match << '\n';
      expect(std::abs(difference) < 0.25, "Analog saw matches the default wavetable level at " + std::to_string(frequency) + " Hz");
      expect(match > 0.99, "Analog saw is phase aligned with the default wavetable at " + std::to_string(frequency) + " Hz");
    }
  }

  void testAliasing() {
    struct Case { int rate; float frequency; int bin; };
    // Bins are 10 Hz wide. Frequencies avoid dividing the rate so aliases land between harmonics.
    for (const Case& c : { Case { 48000, 1990.0f, 199 }, Case { 48000, 4430.0f, 443 }, Case { 96000, 4430.0f, 443 } }) {
      const int samples = c.rate / 10;
      const double naive = aliasingDb(naiveSaw(c.frequency, c.rate, samples), c.bin);
      for (int waveform : {A::kSaw, A::kSquare, A::kTriangle, A::kSine}) {
        for (float shape : {0.0f, 0.6f}) {
          AnalogFixture f(c.rate, waveform, shape);
          f.fixedFrequency(c.frequency);
          const double aliasing = aliasingDb(f.lane(samples), c.bin);
          std::cout << "Aliasing rate=" << c.rate << " f=" << c.frequency << " waveform=" << waveform
                    << " shape=" << shape << ": " << aliasing << " dB (naive saw " << naive << " dB)\n";
          expect(aliasing < naive - 15.0, "Band-limiting reduces aliasing well below a naive saw");
        }
      }
    }
  }

  void testPureShapes() {
    const int rate = 48000, samples = 4800;
    auto harmonicDb = [](const std::vector<double>& power, int bin, int harmonic) {
      return 10.0 * std::log10(std::max(1e-30, power[bin * harmonic] / power[bin]));
    };
    {
      AnalogFixture f(rate, A::kSine);
      f.fixedFrequency(440.0f);
      const auto power = powerSpectrum(f.lane(samples));
      double worst = -300.0;
      for (int h = 2; h <= 10; ++h) worst = std::max(worst, harmonicDb(power, 44, h));
      std::cout << "Sine worst harmonic: " << worst << " dB\n";
      expect(worst < -90.0, "Sine at Shape 0 is pure");
    }
    for (int waveform : {A::kSquare, A::kTriangle}) {
      AnalogFixture f(rate, waveform);
      f.fixedFrequency(440.0f);
      const auto samples_out = f.lane(samples);
      const auto power = powerSpectrum(samples_out);
      double worst_even = -300.0;
      for (int h = 2; h <= 20; h += 2) worst_even = std::max(worst_even, harmonicDb(power, 44, h));
      std::cout << "Waveform " << waveform << " worst even harmonic: " << worst_even << " dB, mean " << mean(samples_out) << '\n';
      expect(worst_even < -70.0, "Symmetric waveform at Shape 0 has only odd harmonics");
      expect(std::abs(mean(samples_out)) < 1e-3, "Symmetric waveform has no DC");
    }
    for (int waveform : {A::kSine, A::kTriangle, A::kSaw, A::kSquare}) {
      AnalogFixture f(rate, waveform);
      f.fixedFrequency(55.0f);
      const auto out = f.lane(samples);
      const float peak = *std::max_element(out.begin(), out.end());
      std::cout << "Waveform " << waveform << " peak " << peak << '\n';
      expect(peak > 0.97f && peak < 1.12f, "Waveform peaks at full scale");
    }
    for (float shape : {0.3f, 0.9f}) {
      AnalogFixture f(rate, A::kSquare, shape);
      f.fixedFrequency(110.0f);
      expect(std::abs(mean(f.lane(samples))) < 2e-3, "Narrow pulses have no DC");
    }
    {
      // A saw's second harmonic is half the fundamental; a triangle has none.
      AnalogFixture f(rate, A::kTriangle, 1.0f);
      f.fixedFrequency(440.0f);
      const double second = harmonicDb(powerSpectrum(f.lane(samples)), 44, 2);
      std::cout << "Triangle at full Shape second harmonic " << second << " dB\n";
      expect(std::abs(second + 6.02) < 1.0, "Triangle Shape tilts it into a saw");
    }
  }

  void testNoise() {
    const int rate = 48000, samples = 48000;
    AnalogFixture white(rate, A::kWhiteNoise, 0.0f), dark(rate, A::kWhiteNoise, 1.0f);
    const auto w = white.lane(samples), d = dark.lane(samples);
    const auto high_fraction = [](const std::vector<float>& x) {
      double high = 0.0, total = 0.0;
      for (size_t i = 1; i < x.size(); ++i) {
        const double difference = double(x[i]) - x[i - 1];
        high += difference * difference;
        total += 2.0 * double(x[i]) * x[i];
      }
      return high / std::max(1e-30, total);
    };
    std::cout << "White noise rms " << rms(w) << " dark rms " << rms(d) << " high fraction " << high_fraction(w)
              << " vs " << high_fraction(d) << '\n';
    expect(std::abs(rms(w) - 0.57735) < 0.02, "White noise has the expected level");
    expect(std::abs(toDb(rms(d) / rms(w))) < 1.5, "Dark noise keeps the same level");
    expect(high_fraction(d) < 0.1 * high_fraction(w), "Shape darkens white noise");
    expect(std::abs(correlation(w, std::vector<float>(w.begin() + 1, w.end()))) < 0.05, "Shape 0 is white");

    for (int active : {1, 3}) {
      AnalogFixture mono(rate, A::kWhiteNoise, 0.0f, 1, active), wide(rate, A::kWhiteNoise, 0.0f, 4, active);
      const auto centred = mono.lanes(4096), spread = wide.lanes(4096);
      expect(correlation(centred[0], centred[1]) > 0.9999, "A single noise voice is centred");
      expect(std::abs(correlation(spread[0], spread[1])) < 0.9, "Noise unison spreads across the stereo field");
      if (active == 3)
        expect(std::abs(correlation(centred[0], centred[2])) < 0.1, "Two notes play independent noise");
    }

    for (float frequency : {120.0f, 320.0f}) {
      const int period = int(std::lround(rate / frequency));
      AnalogFixture looped(rate, A::kPitchedNoise, 1.0f), random(rate, A::kPitchedNoise, 0.0f);
      looped.fixedFrequency(frequency);
      random.fixedFrequency(frequency);
      const auto l = looped.lane(8 * period + 64), r = random.lane(8 * period + 64);
      const double looped_match = correlation(l, l, period);
      const double random_match = correlation(r, r, period);
      std::cout << "Pitched noise at " << frequency << " Hz period correlation looped " << looped_match
                << " random " << random_match << " rms " << rms(l) << '\n';
      expect(looped_match > 0.97, "Looped pitched noise repeats every cycle");
      expect(std::abs(random_match) < 0.4, "Random pitched noise does not repeat");
    }
    for (int bin : {44, 199, 443}) {
      AnalogFixture looped(rate, A::kPitchedNoise, 1.0f);
      looped.fixedFrequency(bin * 10.0f);
      const double aliasing = aliasingDb(looped.lane(4800), bin);
      std::cout << "Looped pitched noise inharmonic energy at " << bin * 10 << " Hz: " << aliasing << " dB\n";
      expect(aliasing < -25.0, "Looped pitched noise follows the pitch at " + std::to_string(bin * 10) + " Hz");
    }
  }

  void testSub() {
    const int rate = 48000, samples = 4800;
    for (int octave : {A::kSubOctaveDown1, A::kSubOctaveDown2}) for (int waveform : {A::kSubSine, A::kSubTriangle, A::kSubSquare}) {
      AnalogFixture f(rate, A::kSine);
      f.fixedFrequency(440.0f);
      f.set(O::kSubLevel, 1.0f);
      f.set(O::kSubOctave, octave);
      f.set(O::kSubWaveform, waveform);
      const auto power = powerSpectrum(f.lane(samples));
      const int sub_bin = octave == A::kSubOctaveDown1 ? 22 : 11;
      const double ratio = 10.0 * std::log10(power[sub_bin] / power[44]);
      std::cout << "Sub octave " << octave << " waveform " << waveform << ": sub vs main " << ratio << " dB\n";
      expect(ratio > -3.0, "Sub oscillator plays below the note");
      if (waveform == A::kSubSine)
        expect(std::abs(ratio) < 0.1, "Sub sine at full level matches the main sine");
    }

    // The sub stays centred and follows the oscillator's Level and Pan.
    auto render = [](float sub_level, int output, float pan) {
      AnalogFixture f(48000, A::kSaw, 0.3f, 5, 3);
      f.set(O::kUnisonDetune, .4f);
      f.set(O::kSubLevel, sub_level);
      f.set(O::kAmplitude, .6f);
      f.set(O::kPan, pan);
      std::vector<float> result;
      for (int lane = 0; lane < 4; ++lane) {
        AnalogFixture g(48000, A::kSaw, 0.3f, 5, 3);
        g.set(O::kUnisonDetune, .4f);
        g.set(O::kSubLevel, sub_level);
        g.set(O::kAmplitude, .6f);
        g.set(O::kPan, pan);
        const auto x = g.lane(2048, lane, output);
        result.insert(result.end(), x.begin(), x.end());
      }
      return result;
    };
    const auto with = render(1.0f, O::kRaw, 0.0f), without = render(0.0f, O::kRaw, 0.0f);
    std::vector<float> sub_left(2048), sub_right(2048);
    for (int i = 0; i < 2048; ++i) {
      sub_left[i] = with[i] - without[i];
      sub_right[i] = with[2048 + i] - without[2048 + i];
    }
    expect(rms(sub_left) > 0.3, "Sub is audible");
    expect(correlation(sub_left, sub_right) > 0.99999, "Sub stays centred with stereo unison");

    const auto raw = render(1.0f, O::kRaw, -.4f), levelled = render(1.0f, O::kLevelled, -.4f);
    const auto pan = vital::futils::panAmplitude(vital::poly_float(-.4f));
    double error = 0.0, energy = 0.0;
    for (int lane = 0; lane < 4; ++lane) for (int i = 0; i < 2048; ++i) {
      const double expected = double(raw[lane * 2048 + i]) * .36 * pan[lane];
      energy += expected * expected;
      error += (levelled[lane * 2048 + i] - expected) * (levelled[lane * 2048 + i] - expected);
    }
    expect(std::sqrt(error / energy) < 1e-5, "Level and Pan apply to the whole oscillator, sub included");
  }

  void testVoiceLayoutsAndStability() {
    // One active voice packs four unison oscillators per vector; it must sound
    // the same as when both voices are playing.
    // Loop decisions are random, so pitched noise is compared fully looped.
    for (int waveform : {A::kSaw, A::kSquare, A::kPitchedNoise}) for (int voices : {1, 3, 6, 16}) {
      const float shape = waveform == A::kPitchedNoise ? 1.0f : .4f;
      AnalogFixture one(48000, waveform, shape, voices, 1), both(48000, waveform, shape, voices, 3);
      one.set(O::kUnisonDetune, .3f); both.set(O::kUnisonDetune, .3f);
      const auto a = one.lane(1024, 0), b = both.lane(1024, 0);
      double difference = 0.0;
      for (size_t i = 0; i < a.size(); ++i) difference = std::max(difference, std::abs(double(a[i]) - b[i]));
      expect(difference < 1e-4, "Single and dual voice layouts match, waveform " + std::to_string(waveform) +
                                " voices " + std::to_string(voices) + " difference " + std::to_string(difference));
    }

    for (int rate : {44100, 48000, 96000}) for (int block : {1, 17, 128}) for (int active : {1, 2, 3}) {
      for (int waveform = 0; waveform < A::kNumWaveforms; ++waveform) for (int voices : {1, 4, 16}) {
        AnalogFixture f(rate, waveform, 0.0f, voices, active);
        f.set(O::kSubLevel, .7f);
        f.set(O::kSubWaveform, waveform % A::kNumSubWaveforms);
        float peak = 0.0f;
        bool finite = true;
        static const int primaries[] = { O::kNone, O::kSync, O::kFmOscillatorA, O::kRmOscillatorB, O::kFmSample, O::kBend };
        static const int secondaries[] = { O::kNone, O::kFmOscillatorB, O::kSync, O::kRmOscillatorA };
        for (int b = 0; b < std::max(8, 1024 / block); ++b) {
          f.set(O::kAnalogShape, (b % 11) / 10.0f);
          f.distortion(primaries[(b / 3) % 6], (b % 13) / 12.0f, secondaries[(b / 7) % 4], (b % 5) / 4.0f);
          f.set(O::kMidiNote, 20 + (b * 7) % 100);
          if (b % 5 == 3)
            f.set(O::kOscillatorType, (b / 5) % 2 ? O::kWavetableType : O::kAnalogType);
          tracked_allocations.store(0);
          track_allocations.store(true);
          f.process(block);
          track_allocations.store(false);
          expect(tracked_allocations.load() == 0, "Analog oscillator does not allocate while processing");
          for (int i = 0; i < block; ++i) {
            finite = finite && vital::utils::isFinite(f.oscillator->output(O::kRaw)->buffer[i]);
            const vital::poly_float magnitude = vital::poly_float::abs(f.oscillator->output(O::kRaw)->buffer[i]);
            for (int lane = 0; lane < vital::poly_float::kSize; ++lane)
              peak = std::max(peak, magnitude[lane]);
          }
        }
        expect(finite, "Analog oscillator stays finite");
        // Sixteen in-phase unison voices of a narrow, DC-free pulse peak near 6.4.
        expect(peak < 8.0f, "Analog oscillator stays bounded, waveform " + std::to_string(waveform) + " voices " +
                            std::to_string(voices) + " peak " + std::to_string(peak));
      }
    }
  }

  double maximumDifference(const std::vector<float>& a, const std::vector<float>& b, int offset = 0) {
    double difference = 0.0;
    for (size_t i = 0; i + offset < b.size() && i < a.size(); ++i)
      difference = std::max(difference, std::abs(double(a[i]) - b[i + offset]));
    return difference;
  }

  // A hard-synced falling saw without any band-limiting, for comparison.
  std::vector<float> naiveSyncedSaw(float frequency, float ratio, int rate, int samples) {
    std::vector<float> result(samples);
    for (int i = 0; i < samples; ++i) {
      double master = double(i + 1) * frequency / rate + 0.5;
      master -= std::floor(master);
      double slave = master * ratio;
      slave -= std::floor(slave);
      result[i] = float(1.0 - 2.0 * slave);
    }
    return result;
  }

  void testHardSync() {
    // At a 1:1 ratio (50%) Hard Sync is the free-running oscillator, two samples later.
    for (int waveform : {A::kSine, A::kTriangle, A::kSaw, A::kSquare}) for (float shape : {0.0f, .4f}) {
      AnalogFixture free(48000, waveform, shape), synced(48000, waveform, shape);
      free.fixedFrequency(440.0f);
      synced.fixedFrequency(440.0f);
      synced.distortion(O::kSync, .5f);
      const double difference = maximumDifference(free.lane(4800), synced.lane(4800), 2);
      std::cout << "Hard Sync at 1:1, waveform " << waveform << " shape " << shape << ": difference " << difference << '\n';
      expect(difference < 2e-3, "Hard Sync at 50% matches the free-running waveform");
    }

    const double naive = aliasingDb(naiveSyncedSaw(1990.0f, 3.03f, 48000, 4800), 199);
    for (int waveform : {A::kSine, A::kTriangle, A::kSaw, A::kSquare}) for (float amount : {.7f, .9f}) {
      AnalogFixture synced(48000, waveform);
      synced.fixedFrequency(1990.0f);
      synced.distortion(O::kSync, amount);
      const auto samples = synced.lane(4800);
      const double aliasing = aliasingDb(samples, 199);
      std::cout << "Hard Sync aliasing, waveform " << waveform << " amount " << amount << ": " << aliasing
                << " dB (naive synced saw " << naive << " dB), rms " << rms(samples) << "\n";
      expect(aliasing < naive - 15.0, "Hard Sync is band-limited and keeps the note's pitch");
      expect(rms(samples) > .2, "Hard Sync stays audible");
    }

    // Distortion Spread gives each unison oscillator its own sync ratio.
    AnalogFixture even(48000, A::kSaw, 0.0f, 3, 1), spread(48000, A::kSaw, 0.0f, 3, 1);
    for (auto* f : {&even, &spread}) {
      f->set(O::kUnisonDetune, 0.0f);
      f->distortion(O::kSync, .7f);
    }
    spread.set(O::kUnisonDistortionSpread, .25f);
    expect(maximumDifference(even.lane(2048), spread.lane(2048)) > .1, "Distortion Spread changes the sync across unison");
  }

  void testFmAndRingMod() {
    // FM uses the wavetable depth: a constant 0.5 at 30% moves the phase by 6 x 0.3^2 x 0.5 = 0.27 cycles.
    AnalogFixture free(48000, A::kSine), modulated(48000, A::kSine);
    free.fixedFrequency(480.0f);
    modulated.fixedFrequency(480.0f);
    modulated.constant_modulation = true;
    modulated.modulation_value = .5f;
    modulated.distortion(O::kFmOscillatorA, .3f);
    const double fm_difference = maximumDifference(modulated.lane(4800), free.lane(4800 + 100), 27);
    std::cout << "FM phase offset difference " << fm_difference << '\n';
    expect(fm_difference < 1e-3, "FM depth matches the wavetable oscillator's");

    for (int waveform : {A::kSaw, A::kPitchedNoise}) {
      const float shape = waveform == A::kPitchedNoise ? 1.0f : 0.0f;
      AnalogFixture plain(48000, waveform, shape, 1, 3), zero(48000, waveform, shape, 1, 3);
      zero.distortion(O::kFmOscillatorA, 0.0f);
      expect(maximumDifference(plain.lane(2048), zero.lane(2048)) < 1e-4, "FM at zero amount leaves the sound alone");
    }

    // Ring mod scales the output towards the modulator.
    AnalogFixture plain(48000, A::kSaw, 0.0f, 1, 3), ring(48000, A::kSaw, 0.0f, 1, 3);
    ring.distortion(O::kRmOscillatorB, .6f);
    const auto dry = plain.lanes(2048), wet = ring.lanes(2048);
    double ring_error = 0.0;
    for (int lane = 0; lane < 4; ++lane) for (int i = 0; i < 2048; ++i) {
      const float modulator = AnalogFixture::movingModulation(16 * 128 + i)[lane];
      const double expected = dry[lane][i] * (1.0 + (modulator - 1.0) * .6);
      ring_error = std::max(ring_error, std::abs(expected - wet[lane][i]));
    }
    std::cout << "Ring mod error " << ring_error << '\n';
    expect(ring_error < 1e-4, "Ring mod mixes the modulator in like the wavetable oscillator");

    // Slot order doesn't matter for Analog oscillators.
    AnalogFixture forward(48000, A::kSquare, .3f, 3, 3), backward(48000, A::kSquare, .3f, 3, 3);
    forward.distortion(O::kFmOscillatorA, .4f, O::kRmOscillatorB, .4f);
    backward.distortion(O::kRmOscillatorB, .4f, O::kFmOscillatorA, .4f);
    expect(maximumDifference(forward.lane(2048), backward.lane(2048)) < 1e-5, "Distortion slot order doesn't change Analog");

    // Wavetable-only warps, and Hard Sync on Pitched Noise, do nothing.
    AnalogFixture saw(48000, A::kSaw), bent(48000, A::kSaw);
    bent.distortion(O::kBend, .8f, O::kQuantize, .7f);
    expect(maximumDifference(saw.lane(2048), bent.lane(2048)) == 0.0, "Wavetable warps are off for Analog");
    AnalogFixture noise(48000, A::kPitchedNoise, 1.0f), synced_noise(48000, A::kPitchedNoise, 1.0f);
    synced_noise.distortion(O::kSync, .8f);
    expect(maximumDifference(noise.lane(2048), synced_noise.lane(2048)) == 0.0, "Hard Sync is off for Pitched Noise");
  }

  // Average frequency from interpolated rising zero crossings.
  double crossingFrequency(const std::vector<float>& samples, int rate) {
    double first = -1.0, last = -1.0;
    int cycles = 0;
    for (size_t i = 1; i < samples.size(); ++i) {
      if (samples[i - 1] < 0.0f && samples[i] >= 0.0f) {
        const double t = double(i - 1) + samples[i - 1] / double(samples[i - 1] - samples[i]);
        if (first < 0.0)
          first = t;
        else
          ++cycles;
        last = t;
      }
    }
    return cycles > 0 ? cycles * rate / (last - first) : 0.0;
  }

  double centsBetween(double frequency, double reference) { return 1200.0 * std::log2(frequency / reference); }

  // Amplitude of one frequency, by Goertzel over a whole number of its cycles.
  double amplitudeAt(const std::vector<float>& samples, double frequency, int rate) {
    const double w = 2.0 * juce::MathConstants<double>::pi * frequency / rate;
    double s1 = 0.0, s2 = 0.0;
    for (float sample : samples) {
      const double s0 = sample + 2.0 * std::cos(w) * s1 - s2;
      s2 = s1;
      s1 = s0;
    }
    const double power = s1 * s1 + s2 * s2 - 2.0 * std::cos(w) * s1 * s2;
    return 2.0 * std::sqrt(std::max(0.0, power)) / samples.size();
  }

  void testAnalogStack() {
    static constexpr int rate = 48000;
    auto stack = [](int voices, int active, float drift = 0.0f, float spread = 0.0f) {
      auto f = std::make_unique<AnalogFixture>(rate, A::kSaw, 0.0f, voices, active);
      f->oscillator->setVoiceCardSalt("osc_1");
      // Real host values, before the two-semitone Detune Range.
      f->set(O::kUnisonDetune, 20.0f);
      f->set(O::kDetunePower, 1.5f);
      f->set(O::kAnalogDrift, drift);
      f->set(O::kAnalogVoiceSpread, spread);
      return f;
    };

    const double upper = 220.0 * std::exp2(7.0 / 1200);
    const double lower = 220.0 * std::exp2(-7.0 / 1200);
    for (int count : {2, 3}) {
      const auto x = stack(count, 1)->lanes(rate * 4);
      for (int channel : {0, 1}) {
        const auto& y = x[channel];
        expect(amplitudeAt(y, lower, rate) > .12 && amplitudeAt(y, upper, rate) > .12,
               "Both ears hear both outer pitches at the default detune");
        expect((amplitudeAt(y, 220.0, rate) > .12) == (count == 3), "Only the odd stack has a centre");
      }
      const double similarity = correlation(x[0], x[1]);
      expect(similarity > .60 && similarity < .995, "Stereo stack retains its mono body");
    }

    for (int count : {2, 3, 4, 6, 8, 16}) {
      const int length = count == 3 ? rate * 4 : rate / 2;
      const auto both = stack(count, 3, .88f, .4f)->lanes(length);
      for (int active : {1, 2}) {
        const auto one = stack(count, active, .88f, .4f)->lanes(length);
        for (int i = 2 * (active - 1); i < 2 * active; ++i)
          expect(maximumDifference(one[i], both[i]) < .0002,
                 "Same detuning and tone when packing voice " + std::to_string(active) +
                 " with " + std::to_string(count) + " members");
      }
    }
    auto single = stack(2, 1, .65f);
    single->lane(rate / 6);
    single->set(O::kUnisonVoices, 1.0f);
    const auto joined = single->lanes(rate / 6);
    expect(maximumDifference(joined[0], joined[1]) < .0001, "Returning to one saw centres the held note");

    auto sync = stack(3, 1);
    sync->fixedFrequency(200.0f);
    sync->set(O::kUnisonDetune, 0.0f);
    sync->distortion(O::kSync, .552f);
    expect(std::abs(mean(sync->lane(rate))) < .001, "Unison saw keeps non-integer sync free of DC");

    AnalogFixture bass(rate, A::kSine, 0.0f, 2);
    bass.set(O::kUnisonDetune, 20.0f);
    bass.fixedFrequency(55.0f);
    bass.distortion(O::kSync, .552f);
    bass.lane(4800);
    bass.set(O::kUnisonVoices, 1.0f);
    bass.process(128);
    bass.process(128);
    const auto* rejoined = bass.oscillator->output(O::kRaw)->buffer;
    double error = 0.0;
    for (int i = 0; i < 128; ++i)
      error = std::max(error, std::abs(double(rejoined[i][0] - rejoined[i][1])));
    expect(error < .0001, "A rejoined bass copies the sync history immediately");

    AnalogFixture frozen(rate, A::kSine, 0.0f, 8, 3);
    frozen.set(O::kUnisonDetune, 20.0f);
    frozen.set(O::kRandomPhase, .5f);
    frozen.set(O::kRandomPhaseMode, O::kRandomPhaseFrozen);
    const auto locked = frozen.lanes(4096);
    expect(locked[0] == locked[2] && locked[1] == locked[3], "Frozen offsets repeat on another card");

    auto frozen_saw = stack(8, 3);
    frozen_saw->set(O::kRandomPhase, .5f);
    frozen_saw->set(O::kRandomPhaseMode, O::kRandomPhaseFrozen);
    const auto saws = frozen_saw->lanes(4096);
    expect(saws[0] == saws[2] && saws[1] == saws[3],
           "A Frozen saw bank with aging off repeats on another voice card");

    // The modulation sum is squared after adding the base Detune control.
    // A full knob plus a full-scale source therefore reaches 400.
    auto extreme = stack(3, 1);
    auto limit = stack(3, 1);
    for (auto* f : {extreme.get(), limit.get()})
      f->set(O::kDetuneRange, 6.0f);
    extreme->set(O::kUnisonDetune, 400.0f);
    limit->set(O::kUnisonDetune, 100.0f);
    expect(extreme->lane(4096) == limit->lane(4096), "Detune modulation stops at the maximum range");
    for (auto* f : {extreme.get(), limit.get()})
      f->set(O::kUnisonDetune, 20.0f);
    expect(extreme->lane(4096) == limit->lane(4096), "A held note recovers after extreme Detune modulation");

    // An octave either side of 16 kHz produces 8 kHz and 32 kHz. The
    // latter must disappear instead of turning into a tone at Nyquist.
    AnalogFixture high(rate, A::kSine, 0.0f, 2);
    high.fixedFrequency(16000.0f);
    high.set(O::kUnisonDetune, 100.0f);
    high.set(O::kDetuneRange, 12.0f);
    const auto band = high.lanes(4800);
    for (int i : {0, 1}) {
      expect(amplitudeAt(band[i], 8000.0, rate) > .25, "High stack retains the lower oscillator");
      expect(amplitudeAt(band[i], 24000.0, rate) < .001, "High stack avoids a pinned Nyquist tone");
    }

    // MIDI 129 is 14.08 kHz. One octave up the carrier is inaudible
    // but its first sub octave is still well inside the pass band.
    AnalogFixture divided(rate, A::kSine);
    divided.set(O::kMidiNote, 117.0f);
    divided.set(O::kTranspose, 24.0f);
    divided.set(O::kSubWaveform, A::kSubSine);
    divided.set(O::kSubLevel, 1.0f);
    const auto sub = divided.lane(4800);
    expect(amplitudeAt(sub, 14080.0, rate) > .95 && amplitudeAt(sub, 12000.0, rate) < .001,
           "The sub divides the actual pitch above Nyquist");

    for (float detune : { 0.0f, 20.0f }) for (int block : { 1, 17, 32, 128 }) {
      AnalogFixture changing(rate, A::kSine, 0.0f, 3);
      changing.fixedFrequency(55.0f);
      changing.set(O::kUnisonDetune, detune);
      changing.set(O::kDetunePower, 1.5f);
      changing.lane(4096);
      const auto* data = changing.oscillator->output(O::kRaw)->buffer;
      auto previous = data[127];
      double worst_step = 0.0;
      for (int voices : {2, 8, 3, 1, 5, 3, 4, 2, 1, 16, 1}) {
        changing.set(O::kUnisonVoices, voices);
        for (int start = 0; start < 256; start += block) {
          changing.process(block);
          for (int i = 0; i < block; ++i) {
            for (int side : {0, 1})
              worst_step = std::max(worst_step, std::abs(double(data[i][side]) - previous[side]));
            previous = data[i];
          }
        }
      }
      std::cout << "Largest 55 Hz step during voice changes, detune " << detune << ", block " << block
                << ": " << worst_step << '\n';
      expect(worst_step < .075, "Changing Unison Voices on a held note fades the entering and leaving pairs");
    }

    // A slow fade can hide a large gain change from the sample-step test.
    // Switch mid-cycle so resuming an idle oscillator at zero also fails.
    for (int active : {1, 2, 3}) {
      AnalogFixture aligned(rate, A::kSine, 0.0f, 1, active);
      aligned.fixedFrequency(220.0f);
      aligned.set(O::kUnisonDetune, 0.0f);
      const auto single = aligned.lanes(4800);
      for (int voices : {16, 1, 3, 8, 2, 15, 1}) {
        aligned.set(O::kUnisonVoices, voices);
        const auto held = aligned.lanes(4800);
        for (int lane = 0; lane < vital::poly_float::kSize; ++lane) {
          if (active & (1 << (lane / 2)))
            expect(std::abs(toDb(rms(held[lane]) / rms(single[lane]))) < .1,
                   "Aligned unison voices keep the same level when the count changes");
        }
      }
    }

    auto first = stack(1, 3, 1.0f);
    first->controls[O::kNotePressed].output()->trigger_value = 1.0f;
    const auto lines = first->lanes(rate);
    expect(lines[0] == lines[2], "Detached notes repeat the same pitch on a different card");
    auto chord = stack(1, 3, 1.0f);
    chord->controls[O::kNotePressed].output()->trigger_value = vital::poly_float(1, 1, 2, 2);
    const auto held = chord->lanes(rate);
    expect(maximumDifference(held[0], held[2]) > .5, "Overlapping notes wander independently");
  }

  void testAging() {
    // Static, so the lambdas below can use them without capturing them: MSVC
    // asks for a capture where Clang does not.
    static constexpr int rate = 48000, samples = 9600;
    auto make = [](int note, float drift, float spread, const std::string& salt = "osc_1") {
      auto f = std::make_unique<AnalogFixture>(rate, A::kSine);
      f->oscillator->setVoiceCardSalt(salt);
      f->set(O::kMidiNote, note);
      f->set(O::kAnalogDrift, drift);
      f->set(O::kAnalogVoiceSpread, spread);
      return f;
    };

    // Every amount at 0 leaves the oscillator exactly as it was, whatever the
    // voice count and hum frequency.
    const auto plain = make(60, 0.0f, 0.0f)->lane(samples);
    auto unaged = make(60, 0.0f, 0.0f);
    unaged->set(O::kAnalogHumFrequency, 1.0f);
    unaged->set(O::kSoundingVoices, 16.0f);
    expect(unaged->lane(samples) == plain, "Aging at 0 leaves the output unchanged");
    const double plain_frequency = crossingFrequency(plain, rate);

    // Voice Spread offsets a voice by a fixed amount, the same for every load,
    // and different for another oscillator.
    const auto spread = make(60, 0.0f, 1.0f)->lane(samples);
    const double spread_cents = centsBetween(crossingFrequency(spread, rate), plain_frequency);
    const double spread_db = 20.0 * std::log10(rms(spread) / rms(plain));
    std::cout << "Voice Spread offset " << spread_cents << " cents, " << spread_db << " dB\n";
    expect(std::abs(spread_cents) <= 100.5 && std::abs(spread_cents) > 0.01, "Voice Spread offsets the pitch");
    expect(std::abs(spread_db) <= 8.05 && std::abs(spread_db) > 0.001, "Voice Spread offsets the level");
    expect(make(60, 0.0f, 1.0f)->lane(samples) == spread, "Voice Spread is the same every load");
    expect(make(60, 0.0f, 1.0f, "osc_2")->lane(samples) != spread,
           "Each oscillator has its own voice cards");

    // Drift wanders over seconds and stays within a sensible range.
    auto drifting = make(60, 1.0f, 0.0f);
    const auto drifted = drifting->lane(rate * 8);
    double lowest = 1.0e9, highest = -1.0e9;
    for (int start = 0; start + rate / 4 <= static_cast<int>(drifted.size()); start += rate / 4) {
      const std::vector<float> window(drifted.begin() + start, drifted.begin() + start + rate / 4);
      const double offset = centsBetween(crossingFrequency(window, rate), plain_frequency);
      lowest = std::min(lowest, offset);
      highest = std::max(highest, offset);
    }
    std::cout << "Drift range " << lowest << " to " << highest << " cents\n";
    expect(highest - lowest > 10.0, "Drift moves the pitch over time");
    expect(lowest > -400.0 && highest < 400.0, "Drift stays within range");

    // Compare the same part of a held note across different buffer sizes.
    // The trajectory should depend on elapsed time, not buffer size.
    auto pitchTrace = [&](float depth, int block) {
      auto f = make(60, depth, 0.0f);
      std::vector<double> trace;
      std::vector<float> segment(6144);
      for (int window = 0; window < 48; ++window) {
        for (int n = 0; n < int(segment.size()); n += block) {
          f->process(block);
          const auto* out = f->oscillator->output(O::kRaw)->buffer;
          for (int i = 0; i < block; ++i)
            segment[n + i] = out[i][0];
        }
        trace.push_back(centsBetween(crossingFrequency(segment, rate), plain_frequency));
      }
      return trace;
    };
    const auto small = pitchTrace(.65f, 32);
    double previous = 0.0;
    for (float amount : { .25f, .45f, .65f, .85f, 1.0f }) {
      const auto pitch = pitchTrace(amount, 128);
      double sum = 0.0, error = 0.0;
      for (size_t i = 0; i < pitch.size(); ++i) {
        sum += pitch[i] * pitch[i];
        error = std::max(error, std::abs(pitch[i] - small[i]));
      }
      const double excursion = std::sqrt(sum / pitch.size());
      std::cout << "Drift " << amount << " RMS cents " << excursion << '\n';
      expect(excursion > previous && excursion < 35.0, "Drift increases progressively and stays bounded");
      if (amount == .65f) {
        expect(excursion > 2.0 && excursion < 12.0, "Midrange Drift stays musical");
        expect(error < .25, "32 and 128 sample blocks follow the same tuning curve");
      }
      previous = excursion;
    }
    auto centre = make(60, .9f, .35f);
    centre->set(O::kSubLevel, .5f);
    const auto centred = centre->lanes(rate);
    expect(centred[0] == centred[1], "One drifting oscillator keeps a centred image with its sub");

    // Each unison oscillator drifts on its own as well.
    auto unison = [](float drift) {
      AnalogFixture f(rate, A::kSaw, 0.0f, 4);
      f.oscillator->setVoiceCardSalt("osc_1");
      f.set(O::kAnalogDrift, drift);
      return f.lane(rate);
    };
    const auto unison_drifted = unison(1.0f);
    bool finite = true;
    for (float sample : unison_drifted)
      finite = finite && std::isfinite(sample);
    expect(finite && unison_drifted != unison(0.0f), "Drift moves unison oscillators");

    // Supply Sag: many sounding voices pull the pitch and level down.
    auto sagging = make(60, 0.0f, 0.0f);
    sagging->set(O::kAnalogSag, 1.0f);
    sagging->set(O::kSoundingVoices, 16.0f);
    const auto sagged = sagging->lane(samples);
    const double sag_cents = centsBetween(crossingFrequency(sagged, rate), plain_frequency);
    const double sag_db = 20.0 * std::log10(rms(sagged) / rms(plain));
    std::cout << "Supply Sag with 16 voices " << sag_cents << " cents, " << sag_db << " dB\n";
    // 16 voices load the supply to 1 - e^(-15 / 6), about 0.918.
    expect(std::abs(sag_cents + 73.5) < 2.0, "Supply Sag flattens big chords");
    expect(std::abs(sag_db + 3.97) < 0.3, "Supply Sag lowers the level");
    auto lone = make(60, 0.0f, 0.0f);
    lone->set(O::kAnalogSag, 1.0f);
    lone->set(O::kSoundingVoices, 1.0f);
    expect(std::abs(centsBetween(crossingFrequency(lone->lane(samples), rate), plain_frequency)) < 0.1,
           "One voice doesn't sag");

    // The supply should settle under a chord, then recover over time.
    lone->set(O::kSoundingVoices, 12.0f);
    const double loaded = rms(lone->lane(rate / 2));
    lone->set(O::kSoundingVoices, 1.0f);
    const double recovering = rms(lone->lane(rate / 12));
    lone->lane(rate);
    const double recovered = rms(lone->lane(samples));
    expect(loaded < recovering && recovering < recovered * .98 && recovered > rms(plain) * .99,
           "Sag releases gradually to the original level");

    // Wear moves the pulse width, softens edges on high notes and adds even harmonics.
    auto worn = [](int waveform, int note, float wear) {
      AnalogFixture f(rate, waveform);
      f.oscillator->setVoiceCardSalt("osc_1");
      f.set(O::kMidiNote, note);
      f.set(O::kAnalogWear, wear);
      return f.lane(samples);
    };
    auto positiveFraction = [](const std::vector<float>& x) {
      int positive = 0;
      for (float sample : x) positive += sample > 0.0f;
      return double(positive) / x.size();
    };
    auto roughness = [](const std::vector<float>& x) {
      std::vector<float> difference(x.size() - 1);
      for (size_t i = 1; i < x.size(); ++i) difference[i - 1] = x[i] - x[i - 1];
      return rms(difference) / rms(x);
    };
    const double duty = positiveFraction(worn(A::kSquare, 60, 1.0f));
    const double edge_ratio = roughness(worn(A::kSaw, 96, 1.0f)) / roughness(worn(A::kSaw, 96, 0.0f));
    const double plain_duty = positiveFraction(worn(A::kSquare, 60, 0.0f));
    const auto worn_sine = worn(A::kSine, 60, 1.0f);
    const double second = amplitudeAt(worn_sine, plain_frequency * 2.0, rate) /
                          amplitudeAt(worn_sine, plain_frequency, rate);
    std::cout << "Wear: square duty " << duty << " (was " << plain_duty << "), high saw edges x" << edge_ratio
              << ", sine second harmonic " << 20.0 * std::log10(second) << " dB\n";
    expect(std::abs(duty - plain_duty) > 0.01 && std::abs(duty - plain_duty) < 0.3, "Wear moves the pulse width");
    expect(edge_ratio < 0.9, "Wear softens edges on high notes");
    expect(second > 0.01 && second < 0.5, "Wear adds even harmonics");

    // Noise is hiss, with crackle only near the top. Hum is separate, at the
    // chosen mains frequency. Hum is measured under a 1 kHz tone, a whole
    // number of cycles per window.
    auto noisy = [](float noise, float hum, float hum_frequency, bool fixed_tone = true) {
      AnalogFixture f(rate, A::kSine);
      f.oscillator->setVoiceCardSalt("osc_1");
      f.set(O::kMidiNote, 60);
      if (fixed_tone)
        f.fixedFrequency(1000.0f);
      f.set(O::kAnalogNoise, noise);
      f.set(O::kAnalogHum, hum);
      f.set(O::kAnalogHumFrequency, hum_frequency);
      return f.lane(rate);
    };
    const auto sixty = noisy(0.0f, 0.5f, 1.0f), fifty = noisy(0.0f, 0.5f, 0.0f);
    const double hum_120 = amplitudeAt(sixty, 120.0, rate), hum_100 = amplitudeAt(sixty, 100.0, rate);
    std::cout << "Hum at 60 Hz mains: 120 Hz " << hum_120 << ", 100 Hz " << hum_100
              << "; at 50 Hz mains: 100 Hz " << amplitudeAt(fifty, 100.0, rate) << '\n';
    expect(std::abs(hum_120 / 0.01 - 1.0) < 0.2, "Hum is at the expected level");
    expect(hum_100 < hum_120 * 0.2, "60 Hz mains hums at 120 Hz");
    expect(std::abs(amplitudeAt(fifty, 100.0, rate) / 0.01 - 1.0) < 0.2, "50 Hz mains hums at 100 Hz");

    // Noise doesn't bring in hum, and Hum doesn't bring in hiss: with Hum
    // alone, the difference from the plain tone has nothing at 5 kHz.
    const auto hiss = noisy(0.5f, 0.0f, 1.0f), tone = noisy(0.0f, 0.0f, 1.0f);
    std::vector<float> hum_only(sixty.size());
    for (size_t i = 0; i < hum_only.size(); ++i)
      hum_only[i] = sixty[i] - tone[i];
    const double hiss_hum = amplitudeAt(hiss, 120.0, rate);
    const double hiss_high = amplitudeAt(hiss, 5000.0, rate), hum_high = amplitudeAt(hum_only, 5000.0, rate);
    std::cout << "50% Noise alone: 120 Hz " << hiss_hum << ", 5 kHz " << hiss_high << "; 50% Hum alone: 5 kHz "
              << hum_high << '\n';
    expect(hiss_hum < hum_120 * 0.1, "Noise doesn't bring in hum");
    expect(hiss_high > 1.0e-6 && hum_high < 1.0e-7, "Hum doesn't bring in hiss");

    for (int mains : {50, 60}) {
      AnalogFixture matching(rate, A::kSine);
      matching.fixedFrequency(2.0f * mains);
      matching.set(O::kAnalogHumFrequency, mains == 60 ? 1.0f : 0.0f);
      matching.set(O::kAnalogHum, 1.0f);
      matching.lane(rate / 2);
      double sum = 0.0;
      for (float sample : matching.lane(rate))
        sum += sample;
      expect(std::abs(sum / rate) < .0001, "Hum does not rectify a matching note to DC");
    }

    const auto crackling = noisy(1.0f, 0.0f, 1.0f, false), quiet = noisy(0.5f, 0.0f, 1.0f, false);
    int pops = 0;
    for (size_t i = 1; i < crackling.size(); ++i)
      pops += std::abs(crackling[i] - crackling[i - 1]) > 0.12f;
    int quiet_pops = 0;
    for (size_t i = 1; i < quiet.size(); ++i)
      quiet_pops += std::abs(quiet[i] - quiet[i - 1]) > 0.12f;
    std::cout << "Crackle: " << pops << " sharp jumps at 100% Noise, " << quiet_pops << " at 50%\n";
    expect(pops > 0 && quiet_pops == 0, "Crackle only in the top half of Noise");

    // Sweep each remaining slider independently. Measure the intended
    // property rather than peak output, which varies as oscillators beat.
    double detune = 0.0, droop = 0.0, colour = 0.0, floor = 0.0, ripple = 0.0;
    for (float amount : {.25f, .5f, .75f, 1.0f}) {
      auto card = make(60, 0.0f, amount);
      auto supply = make(60, 0.0f, 0.0f);
      supply->set(O::kAnalogSag, amount);
      supply->set(O::kSoundingVoices, 6.0f);
      const double pitch = std::abs(centsBetween(crossingFrequency(card->lane(samples), rate), plain_frequency));
      const double sag = centsBetween(plain_frequency, crossingFrequency(supply->lane(samples), rate));
      const auto sine = worn(A::kSine, 60, amount);
      const double harmonic = amplitudeAt(sine, plain_frequency * 2.0, rate) / amplitudeAt(sine, plain_frequency, rate);
      auto residual = noisy(amount, 0.0f, 1.0f);
      for (size_t i = 0; i < residual.size(); ++i)
        residual[i] -= tone[i];
      const double noise = rms(residual);
      const double hum = amplitudeAt(noisy(0.0f, amount, 1.0f), 120.0, rate);
      expect(pitch > detune, "Spread strengthens card detuning");
      expect(sag > droop, "Sag increases pitch droop");
      expect(harmonic > colour, "Wear increases the second harmonic");
      expect(noise > floor, "Noise raises the noise floor");
      expect(hum > ripple, "Hum increases mains ripple");
      detune = pitch;
      droop = sag;
      colour = harmonic;
      floor = noise;
      ripple = hum;
    }

    // A recycled lane must be silent before the next sample-accurate attack.
    for (int sample_rate : {44100, 48000, 96000}) {
      AnalogFixture f(sample_rate, A::kSaw, .0f, 5, 3);
      f.set(O::kSoundingVoices, 8);
      for (int b = 0; b < 100; ++b) {
        for (int id : {O::kAnalogDrift, O::kAnalogVoiceSpread, O::kAnalogSag,
                       O::kAnalogWear, O::kAnalogNoise, O::kAnalogHum})
          f.set(id, b % 3 == 0 ? 1.0f : (b % 3 == 1 ? 0.0f : .65f));
        tracked_allocations.store(0);
        track_allocations.store(true);
        f.process(128);
        track_allocations.store(false);
        expect(tracked_allocations.load() == 0, "Changing aging amounts allocates nothing");
        bool finite = true;
        for (int i = 0; i < 128; ++i)
          finite = finite && vital::utils::isFinite(f.oscillator->output(O::kRaw)->buffer[i]);
        expect(finite, "Automating the six aging controls stays finite");
      }
      f.controls[O::kReset].output()->trigger(vital::poly_mask(A::kUninitializedStep), vital::kVoiceOn, 41);
      f.process(128);
      bool silent = true;
      for (int i = 0; i < 41; ++i)
        silent = silent && vital::poly_float::abs(f.oscillator->output(O::kRaw)->buffer[i]).sum() == 0.0f;
      expect(silent, "Wear, Noise and Hum respect the note offset on retrigger");
    }
  }

  int runDsp() {
    testAnalogStack();
    testAging();
    testHardSync();
    testFmAndRingMod();
    testLevelMatchesDefaultWavetable();
    testAliasing();
    testPureShapes();
    testNoise();
    testSub();
    testVoiceLayoutsAndStability();
    std::cout << "Analog oscillator DSP tests: " << failures << " failures\n";
    return failures ? 1 : 0;
  }

  // Finds a visible control; the editor keeps some hidden legacy controls.
  Component* findTitled(Component& parent, const String& title, bool root = true) {
    if (!root && !parent.isVisible())
      return nullptr;
    if (parent.getTitle().equalsIgnoreCase(title))
      return &parent;
    for (auto* child : parent.getChildren())
      if (auto* found = findTitled(*child, title, false))
        return found;
    return nullptr;
  }

  // The editor lists every section; search only the given oscillator's page.
  Component* findInSection(Component& editor, const String& section, const String& title) {
    std::function<Component*(Component&)> findSection = [&](Component& parent) -> Component* {
      if (parent.getProperties()["SectionName"].toString() == section && parent.getNumChildComponents() > 0)
        return &parent;
      for (auto* child : parent.getChildren())
        if (auto* found = findSection(*child))
          return found;
      return nullptr;
    };
    auto* page = findSection(editor);
    expect(page != nullptr, "Section page exists: " + section.toStdString());
    return page != nullptr ? findTitled(*page, title) : nullptr;
  }

  void pumpEditor() {
    for (int i = 0; i < 4; ++i) {
      Thread::sleep(40);
      Timer::callPendingTimersSynchronously();
    }
  }

  // Renders a held note and returns the RMS of each output channel.
  std::pair<double, double> playNote(SynthPlugin& plugin) {
    AudioSampleBuffer audio(2, 128);
    MidiBuffer midi;
    midi.addEvent(MidiMessage::noteOn(1, 48, .9f), 0);
    double left = 0.0, right = 0.0;
    int count = 0;
    for (int b = 0; b < 80; ++b) {
      audio.clear();
      plugin.processBlock(audio, midi);
      midi.clear();
      if (b < 40)
        continue;
      for (int i = 0; i < 128; ++i, ++count) {
        left += double(audio.getSample(0, i)) * audio.getSample(0, i);
        right += double(audio.getSample(1, i)) * audio.getSample(1, i);
      }
    }
    midi.addEvent(MidiMessage::allNotesOff(1), 0);
    for (int b = 0; b < 200; ++b) {
      audio.clear();
      plugin.processBlock(audio, midi);
      midi.clear();
    }
    return { std::sqrt(left / count), std::sqrt(right / count) };
  }

  int runControls() {
    juce::ScopedJuceInitialiser_GUI gui;
    SynthPlugin plugin;
    plugin.setPlayConfigDetails(0, 2, 48000, 128);
    plugin.prepareToPlay(48000, 128);
    const auto controls = plugin.getControls();
    const std::pair<const char*, float> defaults[] = {
      { "type", O::kWavetableType }, { "analog_waveform", A::kSaw }, { "analog_shape", 0.0f },
      { "sub_level", 0.0f }, { "sub_octave", A::kSubOctaveDown1 }, { "sub_waveform", A::kSubSquare },
      { "analog_drift", 0.0f }, { "analog_voice_spread", 0.0f }, { "analog_wear", 0.0f },
      { "analog_noise", 0.0f }, { "analog_hum", 0.0f }, { "analog_hum_frequency", 1.0f }, { "analog_sag", 0.0f }
    };
    for (int osc = 1; osc <= vital::kNumOscillators; ++osc) for (const auto& entry : defaults) {
      const std::string id = "osc_" + std::to_string(osc) + "_" + entry.first;
      expect(controls.count(id) == 1, "Control exists: " + id);
      if (controls.count(id))
        expectClose(controls.at(id)->value(), entry.second, 0, "Clean default for " + id);
    }
    // A preset saved before slots had a type loads slots 5-8 as the Sample,
    // Granular, Spectral and Noise sources they replaced.
    auto loadedFor = [](int osc, const std::pair<const char*, float>& entry) {
      if (std::string(entry.first) == "type" && osc > 4)
        return float(vital::source_types::kLegacySourceTypes[osc - 5]);
      return entry.second;
    };

    // Envelope 1 alone has an analog mode, off by default.
    for (const auto& entry : std::vector<std::pair<std::string, float>> { { "env_1_analog", 0.0f },
                                                                          { "env_1_analog_age", 0.0f } }) {
      expect(controls.count(entry.first) == 1, "Control exists: " + entry.first);
      if (controls.count(entry.first))
        expectClose(controls.at(entry.first)->value(), entry.second, 0, "Clean default for " + entry.first);
    }
    expect(controls.count("env_2_analog") == 0, "Only Envelope 1 has an analog mode");

    // Existing host automation IDs keep their positions.
    int legacy_index = 0;
    for (int i = 0; i < vital::Parameters::getNumParameters(); ++i) {
      const auto* details = vital::Parameters::getDetails(i);
      if (details->version_added >= 0x020113 ||
          (!controls.count(details->name) && !controls.count(SynthPlugin::legacyAliasTarget(details->name))))
        continue; // Legacy source aliases keep their number.
      for (auto* parameter : plugin.getParameters()) {
        auto* bridge = dynamic_cast<ValueBridge*>(parameter);
        if (bridge && bridge->getParameterId().toStdString() == details->name)
          expect(bridge->getParameterID() == String(legacy_index), "Original host automation ID remains stable");
      }
      ++legacy_index;
    }

    // Level and Pan control the whole Analog oscillator, sub included.
    plugin.parameterChanged("osc_1_type", O::kAnalogType);
    plugin.parameterChanged("osc_1_sub_level", 1.0f);
    const auto normal = playNote(plugin);
    std::cout << "Analog note rms " << normal.first << " / " << normal.second << '\n';
    expect(normal.first > 1e-3 && normal.second > 1e-3, "Analog oscillator plays through the synth");
    plugin.parameterChanged("osc_1_analog_waveform", A::kSine);
    plugin.parameterChanged("osc_1_sub_waveform", A::kSubSine);
    const auto with_sub = playNote(plugin);
    plugin.parameterChanged("osc_1_sub_level", 0.0f);
    const auto without_sub = playNote(plugin);
    std::cout << "Sine note with sub " << with_sub.first << ", without " << without_sub.first << '\n';
    expectClose(float(toDb(with_sub.first / without_sub.first)), 3.01f, 0.3f, "Sub adds an equal-level sine an octave down");
    plugin.parameterChanged("osc_1_sub_level", 1.0f);
    plugin.parameterChanged("osc_1_level", 0.0f);
    // The first note lets Atlas's usual Level smoothing reach zero.
    playNote(plugin);
    const auto silent = playNote(plugin);
    expect(silent.first < 1e-6 && silent.second < 1e-6, "Level at zero silences the oscillator and its sub");
    const float default_level = vital::Parameters::getDetails("osc_1_level").default_value;
    plugin.parameterChanged("osc_1_level", default_level);
    plugin.parameterChanged("osc_1_pan", -1.0f);
    const auto left = playNote(plugin);
    std::cout << "Hard left pan rms " << left.first << " / " << left.second << '\n';
    expect(left.second < left.first * 1e-3, "Pan moves the oscillator and its sub together");
    plugin.parameterChanged("osc_1_pan", 0.0f);

    // Modulation reaches the new destinations.
    for (const char* id : {"osc_1_analog_shape", "osc_1_sub_level", "osc_1_analog_drift",
                           "osc_1_analog_voice_spread", "osc_1_analog_wear", "osc_1_analog_noise",
                           "osc_1_analog_hum", "osc_1_analog_sag"})
      expect(plugin.connectModulation("macro_control_1", id), std::string("Modulation route to ") + id);

    // State round trip, and old presets load as wavetables.
    plugin.parameterChanged("osc_2_type", O::kAnalogType);
    plugin.parameterChanged("osc_2_analog_waveform", A::kPitchedNoise);
    plugin.parameterChanged("osc_2_analog_shape", .7f);
    plugin.parameterChanged("osc_2_sub_octave", A::kSubOctaveDown2);
    plugin.parameterChanged("osc_2_sub_waveform", A::kSubTriangle);
    const char* aging[] = { "analog_drift", "analog_voice_spread", "analog_wear",
                            "analog_sag", "analog_noise", "analog_hum" };
    for (const char* id : aging)
      plugin.parameterChanged(std::string("osc_2_") + id, .625f);
    MemoryBlock state;
    plugin.getStateInformation(state);
    SynthPlugin restored;
    restored.setStateInformation(state.getData(), int(state.getSize()));
    for (int osc = 1; osc <= vital::kNumOscillators; ++osc) for (const auto& entry : defaults) {
      const std::string id = "osc_" + std::to_string(osc) + "_" + entry.first;
      expectClose(restored.getControls().at(id)->value(), controls.at(id)->value(), 0, "State reload keeps " + id);
    }
    expect(restored.getConnectionIndex("macro_control_1", "osc_1_analog_shape") >= 0, "Shape modulation survives reload");
    MemoryInputStream stream(state.getData(), state.getSize(), false);
    auto legacy = json::parse(stream.readEntireStreamAsString().toStdString());
    legacy["engine_behavior_version"] = 4;
    const auto beta = legacy.dump();
    restored.setStateInformation(beta.data(), int(beta.size()));
    for (const char* id : aging)
      expectClose(restored.getControls().at(std::string("osc_2_") + id)->value(), .625f, 0,
                  std::string("Older Analog preset keeps ") + id);
    MemoryBlock migrated;
    restored.getStateInformation(migrated);
    MemoryInputStream updated(migrated.getData(), migrated.getSize(), false);
    expect(json::parse(updated.readEntireStreamAsString().toStdString()).value("engine_behavior_version", 0) >= 5,
           "Resaving records the revised Analog behavior");
    for (int osc = 1; osc <= vital::kNumOscillators; ++osc) for (const auto& entry : defaults)
      legacy["settings"].erase("osc_" + std::to_string(osc) + "_" + entry.first);
    legacy["settings"]["modulations"] = json::array();
    const auto text = legacy.dump();
    restored.setStateInformation(text.data(), int(text.size()));
    for (int osc = 1; osc <= vital::kNumOscillators; ++osc) for (const auto& entry : defaults) {
      const std::string id = "osc_" + std::to_string(osc) + "_" + entry.first;
      expectClose(restored.getControls().at(id)->value(), loadedFor(osc, entry), 0, "Old preset loads the default " + id);
    }

    // The accessible editor shows the controls for the current type.
    plugin.parameterChanged("osc_1_type", O::kWavetableType);
    plugin.parameterChanged("osc_1_analog_waveform", A::kSaw);
    SynthEditor editor(plugin);
    // JUCE only creates accessibility handlers with a native peer. Keep
    // the editor hidden so the checks never take keyboard focus.
    editor.setVisible(false);
    editor.addToDesktop(ComponentPeer::windowIsTemporary);
    pumpEditor();
    const char* analog_rows[] = { "1 Analog Waveform", "1 Analog Shape", "1 Sub Level",
                                  "1 Sub Octave", "1 Sub Waveform", "1 Analog Drift", "1 Analog Voice Spread",
                                  "1 Analog Wear", "1 Analog Supply Sag", "1 Analog Noise", "1 Analog Hum",
                                  "1 Analog Hum Frequency" };
    const char* wavetable_rows[] = { "1 Wave Frame", "Load wavetable",
                                     "1 Frequency Morph Type" };
    const char* shared_rows[] = { "1 Type", "1 Level", "1 Pan", "1 Unison Voices",
                                  "1 Distortion mode", "1 Secondary distortion mode" };
    auto checkRows = [&](bool analog) {
      const auto& order = editor.getKeyboardFocusOrder();
      for (const char* title : shared_rows) {
        auto* control = findInSection(editor, "Oscillator 1", title);
        expect(control != nullptr, std::string("Row is visible: ") + title);
        if (control)
          expect(std::find(order.begin(), order.end(), control) != order.end(), std::string("Row is in focus order: ") + title);
      }
      for (const char* title : analog_rows) {
        auto* control = findInSection(editor, "Oscillator 1", title);
        expect((control != nullptr) == analog, std::string(analog ? "Analog shows " : "Wavetable hides ") + title);
        if (control && analog)
          expect(std::find(order.begin(), order.end(), control) != order.end(), std::string("Row is in focus order: ") + title);
      }
      for (const char* title : wavetable_rows)
        expect((findInSection(editor, "Oscillator 1", title) != nullptr) != analog,
               std::string(analog ? "Analog hides " : "Wavetable shows ") + title);
      expect(findInSection(editor, "Oscillator 3", "Load wavetable") != nullptr,
             "Other oscillators keep their own type and wavetable actions");
    };
    checkRows(false);

    // Changing the type rebuilds the editor, so it is a menu. Arrows step
    // through types without opening it, and the chosen type applies.
    auto* type = dynamic_cast<ComboBox*>(findInSection(editor, "Oscillator 1", "1 Type"));
    expect(type != nullptr, "Type is a menu with named choices");
    if (type != nullptr) {
      expect(type->getNumItems() == vital::source_types::kNumTypes && type->getText() == "Wavetable",
             "The type menu lists every type and shows the current one");
      expect(type->keyPressed(KeyPress(KeyPress::rightKey)), "Arrow keys step the type");
      expect(!type->isPopupActive(), "An arrow does not open the type menu");
      expectClose(controls.at("osc_1_type")->value(), O::kWavetableType + 1, 0, "An arrow steps to the next type");
      pumpEditor();
      type = dynamic_cast<ComboBox*>(findInSection(editor, "Oscillator 1", "1 Type"));
    }
    expect(type != nullptr, "Type is still a menu after the rebuild");
    if (type != nullptr) {
      type->setSelectedItemIndex(O::kAnalogType, sendNotificationSync);
      expectClose(controls.at("osc_1_type")->value(), O::kAnalogType, 0, "Choosing Analog from the menu applies it");
    }
    pumpEditor();
    checkRows(true);

    // Analog rows sit after Level and Pan, where Wave Frame sits for wavetables.
    {
      const auto& order = editor.getKeyboardFocusOrder();
      auto position = [&](const char* title) {
        auto* control = findInSection(editor, "Oscillator 1", title);
        return int(std::find(order.begin(), order.end(), control) - order.begin());
      };
      expect(position("1 Switch") < position("1 Solo") &&
             position("1 Solo") < position("1 Type"), "Solo follows the switch, then Type");
      expect(position("1 Pan") < position("1 Analog Waveform"), "Analog rows follow Pan");
      expect(position("1 Sub Waveform") < position("1 Unison Voices"), "Analog rows precede unison");
      int last = position("1 Sub Waveform");
      for (const char* title : { "1 Analog Drift", "1 Analog Voice Spread", "1 Analog Wear",
                                 "1 Analog Supply Sag", "1 Analog Noise", "1 Analog Hum" }) {
        auto* slider = dynamic_cast<Slider*>(findInSection(editor, "Oscillator 1", title));
        expect(slider != nullptr && position(title) > last, std::string("Analog slider in order: ") + title);
        if (!slider)
          continue;
        last = position(title);
        auto* handler = slider->getAccessibilityHandler();
        auto* value = handler ? handler->getValueInterface() : nullptr;
        expect(handler && handler->getRole() == AccessibilityRole::slider && handler->getTitle() == title,
               std::string("Accessible slider name and role: ") + title);
        expect(value && !value->isReadOnly(), std::string("Accessible value is editable: ") + title);
        slider->keyPressed(KeyPress(KeyPress::endKey));
        slider->keyPressed(KeyPress(KeyPress::rightKey));
        const double step = slider->getValue() - slider->getMinimum();
        slider->keyPressed(KeyPress(KeyPress::rightKey, ModifierKeys::shiftModifier, 0));
        expect(std::abs(slider->getValue() - slider->getMinimum() - step * 1.1) < 1e-5,
               std::string("Shift and arrow make a fine step: ") + title);
        slider->keyPressed(KeyPress(KeyPress::leftKey, ModifierKeys::shiftModifier, 0));
        slider->keyPressed(KeyPress(KeyPress::pageUpKey));
        expect(step > 0.0 && std::abs(slider->getValue() - slider->getMinimum() - 11 * step) < 1e-5,
               std::string("Arrow and page steps: ") + title);
        slider->keyPressed(KeyPress(KeyPress::homeKey));
        expect(slider->getValue() == slider->getMaximum() && value && value->getCurrentValueAsString() == "100%",
               std::string("Home exposes 100 percent: ") + title);
        slider->keyPressed(KeyPress(KeyPress::endKey));
        expect(slider->getValue() == slider->getMinimum() && value && value->getCurrentValueAsString() == "0%",
               std::string("End exposes 0 percent: ") + title);
      }
      expect(last < position("1 Analog Hum Frequency"), "Hum frequency follows the aging sliders");
    }

    // Distortion modes for Analog: None, Hard Sync, then FM and ring mod sources.
    auto distortionSlider = [&] { return dynamic_cast<Slider*>(findInSection(editor, "Oscillator 1", "1 Distortion mode")); };
    if (auto* mode = distortionSlider()) {
      expect(mode->getDescription().contains("Hard Sync"), "Distortion mode explains the Analog modes");
      mode->keyPressed(KeyPress(KeyPress::backspaceKey));
      mode->keyPressed(KeyPress(KeyPress::rightKey));
      expectClose(controls.at("osc_1_distortion_type")->value(), O::kSync, 0, "Hard Sync follows None");
      expect(mode->getTextFromValue(mode->getValue()) == "Hard Sync", "The sync mode reads Hard Sync");
      mode->keyPressed(KeyPress(KeyPress::rightKey));
      expectClose(controls.at("osc_1_distortion_type")->value(), O::kFmOscillatorA, 0, "FM follows Hard Sync, skipping wavetable warps");
      mode->keyPressed(KeyPress(KeyPress::backspaceKey));
    }
    else
      expect(false, "Distortion mode is available for Analog");
    plugin.parameterChanged("osc_1_distortion_type", O::kBend);
    pumpEditor();
    if (auto* mode = distortionSlider())
      expect(mode->getTextFromValue(mode->getValue()) == "None", "A stored wavetable warp reads as None for Analog");
    plugin.parameterChanged("osc_1_distortion_type", O::kNone);
    plugin.parameterChanged("osc_1_analog_waveform", A::kPitchedNoise);
    pumpEditor();
    if (auto* mode = distortionSlider()) {
      mode->keyPressed(KeyPress(KeyPress::rightKey));
      expectClose(controls.at("osc_1_distortion_type")->value(), O::kFmOscillatorA, 0, "Pitched Noise offers FM but not Hard Sync");
      mode->keyPressed(KeyPress(KeyPress::backspaceKey));
    }
    else
      expect(false, "Distortion mode is available for Pitched Noise");
    plugin.parameterChanged("osc_1_analog_waveform", A::kWhiteNoise);
    pumpEditor();
    expect(findInSection(editor, "Oscillator 1", "1 Distortion mode") == nullptr, "White Noise hides the Distortion rows");
    expect(findInSection(editor, "Oscillator 1", "1 Distortion Amount") == nullptr, "White Noise hides Distortion Amount");
    plugin.parameterChanged("osc_1_analog_waveform", A::kSaw);
    pumpEditor();
    auto* shape = findInSection(editor, "Oscillator 1", "1 Analog Shape");
    expect(shape != nullptr && shape->getDescription().contains("Second saw"), "Shape describes what it does on a saw");
    plugin.parameterChanged("osc_1_analog_waveform", A::kSquare);
    pumpEditor();
    shape = findInSection(editor, "Oscillator 1", "1 Analog Shape");
    expect(shape != nullptr && shape->getDescription().contains("Pulse width"), "Shape describes pulse width on a square");
    expect(findTitled(editor, "Oscillator 1, analog square") != nullptr, "Oscillator page title names the analog waveform");
    if (auto* restored_type = dynamic_cast<ComboBox*>(findInSection(editor, "Oscillator 1", "1 Type"))) {
      expect(restored_type->keyPressed(KeyPress(KeyPress::backspaceKey)), "Backspace resets the oscillator type");
      expectClose(controls.at("osc_1_type")->value(), O::kWavetableType, 0, "Backspace restores Wavetable");
    }
    pumpEditor();
    checkRows(false);
    std::cout << "Analog oscillator control tests: " << failures << " failures\n";
    return failures ? 1 : 0;
  }

  int benchmark() {
    for (int mode : {int(O::kSync), int(O::kFmOscillatorA), int(O::kRmOscillatorA)}) for (int waveform : {A::kSaw, A::kTriangle}) {
      AnalogFixture f(48000, waveform, .3f, 16, 3);
      f.distortion(mode, .7f);
      for (int b = 0; b < 100; ++b) f.process(128);
      const auto start = std::chrono::steady_clock::now();
      for (int b = 0; b < 4000; ++b) f.process(128);
      const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
      std::cout << "Analog waveform " << waveform << " distortion " << mode
                << " 16 unison, 2 voices: " << ms / 4000.0 * 1000.0 << " us per 128 samples\n";
    }
    for (int type : {O::kWavetableType, O::kAnalogType}) for (int waveform : {A::kSaw, A::kSquare, A::kWhiteNoise, A::kSine})
    for (float shape : {0.0f, .3f}) {
      AnalogFixture f(48000, waveform, shape, 16, 3);
      f.set(O::kOscillatorType, type);
      f.set(O::kSubLevel, .5f);
      for (int b = 0; b < 100; ++b) f.process(128);
      const auto start = std::chrono::steady_clock::now();
      for (int b = 0; b < 4000; ++b) f.process(128);
      const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
      std::cout << (type ? "Analog" : "Wavetable") << " waveform " << waveform << " shape " << shape
                << " 16 unison, 2 voices: " << ms / 4000.0 * 1000.0 << " us per 128 samples\n";
      if (type == O::kWavetableType) break;
    }
    return 0;
  }
}
