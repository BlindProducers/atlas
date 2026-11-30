// String oscillator tests: the string model on its own (tuning, decay,
// damping, release, kill, bodies, determinism), the oscillator type through
// the plugin (pitch, velocity, excitations, envelope modes, host state with a
// body) and its rows in the editor.

#include "JuceHeader.h"
#include "synth_plugin.h"
#include "load_save.h"
#include "synth_editor.h"
#include "parameter_slider.h"
#include "sound_engine.h"
#include "source_types.h"
#include "source_slot_module.h"
#include "string/string_voice.h"
#include "synth_parameters.h"
#include "synth_strings.h"
#include "fretboard.h"
#include "voice_handler.h"

#include <cmath>
#include <complex>
#include <functional>
#include <iostream>
#include <string>
#include <vector>

namespace {
  using namespace atlas::string_synth;

  int failures = 0;

  void expect(bool condition, const std::string& message) {
    if (!condition) {
      std::cerr << "FAIL: " << message << '\n';
      ++failures;
    }
  }

  void close(double actual, double expected, const std::string& message, double tolerance) {
    expect(std::isfinite(actual) && std::abs(actual - expected) <= tolerance,
           message + " (actual=" + std::to_string(actual) + ", expected=" + std::to_string(expected) + ")");
  }

  int finish(const char* name) {
    if (failures == 0)
      std::cout << name << ": all tests passed\n";
    return failures == 0 ? 0 : 1;
  }

  double midiToHz(double note) {
    return 440.0 * std::pow(2.0, (note - 69.0) / 12.0);
  }

  double rms(const std::vector<float>& signal, int start, int end) {
    double sum = 0.0;
    end = std::min<int>(end, static_cast<int>(signal.size()));
    for (int i = start; i < end; ++i)
      sum += double(signal[static_cast<size_t>(i)]) * signal[static_cast<size_t>(i)];
    return end > start ? std::sqrt(sum / (end - start)) : 0.0;
  }

  double peak(const std::vector<float>& signal) {
    double result = 0.0;
    for (float value : signal)
      result = std::max(result, double(std::abs(value)));
    return result;
  }

  double largestStep(const std::vector<float>& audio, int start, int end) {
    double largest = 0.0;
    for (int i = start; i < end; ++i)
      largest = std::max(largest, std::abs(double(audio[i]) - audio[i - 1]));
    return largest;
  }

  bool finite(const std::vector<float>& signal) {
    for (float value : signal) {
      if (!std::isfinite(value))
        return false;
    }
    return true;
  }

  double db(double ratio) {
    return 20.0 * std::log10(std::max(1.0e-30, ratio));
  }

  // The period with the strongest normalised autocorrelation between
  // 1/max_hz and 1/min_hz, refined by parabolic interpolation, as a frequency.
  double pitch(const std::vector<float>& signal, int start, int end, double rate, double min_hz, double max_hz) {
    const int min_lag = std::max(2, static_cast<int>(rate / max_hz));
    const int max_lag = static_cast<int>(rate / min_hz) + 1;
    std::vector<double> scores(static_cast<size_t>(max_lag + 2), 0.0);
    for (int lag = min_lag - 1; lag <= max_lag + 1; ++lag) {
      double sum = 0.0, energy_a = 0.0, energy_b = 0.0;
      for (int i = start; i + lag < end; ++i) {
        const double a = signal[static_cast<size_t>(i)];
        const double b = signal[static_cast<size_t>(i + lag)];
        sum += a * b;
        energy_a += a * a;
        energy_b += b * b;
      }
      scores[static_cast<size_t>(lag)] = sum / std::sqrt(std::max(1.0e-30, energy_a * energy_b));
    }
    int best = min_lag;
    for (int lag = min_lag; lag <= max_lag; ++lag) {
      if (scores[static_cast<size_t>(lag)] > scores[static_cast<size_t>(best)])
        best = lag;
    }
    const double left = scores[static_cast<size_t>(best - 1)];
    const double middle = scores[static_cast<size_t>(best)];
    const double right = scores[static_cast<size_t>(best + 1)];
    const double denominator = left - 2.0 * middle + right;
    const double shift = denominator != 0.0 ? 0.5 * (left - right) / denominator : 0.0;
    return rate / (best + shift);
  }

  // Amplitude of the component at `hz` over [start, end) (Goertzel).
  double toneAmplitude(const std::vector<float>& signal, int start, int end, double rate, double hz) {
    const double w = 2.0 * 3.14159265358979323846 * hz / rate;
    const double coefficient = 2.0 * std::cos(w);
    double s1 = 0.0, s2 = 0.0;
    for (int i = start; i < end; ++i) {
      const double s0 = signal[static_cast<size_t>(i)] + coefficient * s1 - s2;
      s2 = s1;
      s1 = s0;
    }
    const double power = s1 * s1 + s2 * s2 - coefficient * s1 * s2;
    return 2.0 * std::sqrt(std::max(0.0, power)) / (end - start);
  }

  // ---- The string model on its own --------------------------------------------

  struct Played {
    std::vector<float> left, right;
    bool active = false;
  };

  // One note on a fresh voice; `off` in seconds releases it (negative: held).
  Played play(int excitation, double note, double rate, double seconds, Controls controls = {},
              double velocity = 0.8, const Body* body = nullptr, double off = -1.0, uint32_t seed = 77) {
    Voice voice;
    voice.prepare(rate);
    controls.note = note;
    Strike strike;
    strike.excitation = excitation;
    strike.velocity = velocity;
    strike.seed = seed;
    voice.strike(strike, controls, body);
    const int total = static_cast<int>(seconds * rate);
    Played played;
    played.left.assign(static_cast<size_t>(total), 0.0f);
    played.right.assign(static_cast<size_t>(total), 0.0f);
    const int release = off >= 0.0 ? static_cast<int>(off * rate) : -1;
    for (int position = 0; position < total;) {
      int count = std::min(128, total - position);
      if (position < release)
        count = std::min(count, release - position);
      if (position == release)
        voice.noteOff();
      voice.render(controls, controls.note, body, played.left.data() + position, played.right.data() + position, count);
      position += count;
    }
    return played;
  }

  // The frequency of the partial near `hz`: the phase it advances between two
  // Hann-windowed DFTs (50 ms or six periods) 20 ms apart, which other
  // partials barely touch.
  double partialFrequency(const std::vector<float>& signal, int start, double rate, double hz) {
    constexpr double kTwoPi = 2.0 * 3.14159265358979323846;
    const int window = static_cast<int>(rate * std::max(0.05, 6.0 / hz));
    const int gap = static_cast<int>(rate * 0.02);
    auto phase = [&](int from) {
      std::complex<double> sum = 0.0;
      for (int i = 0; i < window; ++i) {
        const double hann = 0.5 - 0.5 * std::cos(kTwoPi * (i + 0.5) / window);
        sum += hann * double(signal[static_cast<size_t>(from + i)]) * std::polar(1.0, -kTwoPi * hz * (from + i) / rate);
      }
      return std::arg(sum);
    };
    double drift = phase(start + gap) - phase(start);
    while (drift > kTwoPi / 2.0) drift -= kTwoPi;
    while (drift < -kTwoPi / 2.0) drift += kTwoPi;
    return hz + drift / (kTwoPi * gap / rate);
  }

  const char* kExcitationNames[] = { "pluck", "pick", "hammer", "bow", "custom" };

  // Every excitation plays in tune across the keyboard and at every rate,
  // stiff or not; its delay compensates the loop filters.
  int tuning() {
    for (double rate : { 44100.0, 48000.0, 96000.0, 192000.0 }) {
      for (int excitation = 0; excitation < kNumExcitations; ++excitation) {
        for (double stiffness : { 0.0, 0.5 }) {
          if (excitation == kBow && stiffness > 0.0)
            continue;
          for (int note : { 28, 40, 52, 64, 76, 88, 100 }) {
            Controls controls;
            controls.stiffness = stiffness;
            const double seconds = excitation == kBow ? 0.9 : 0.5;
            std::vector<float> audio = play(excitation, note, rate, seconds, controls).left;
            const double expected = midiToHz(note);
            const int start = static_cast<int>(rate * (excitation == kBow ? 0.5 : 0.1));
            const int end = std::min(static_cast<int>(audio.size()), start + static_cast<int>(rate * 0.25));
            // A stiff string's partials are inharmonic: read the fundamental's own frequency.
            const double measured = stiffness > 0.0 ? partialFrequency(audio, start, rate, expected)
                                                    : pitch(audio, start, end, rate, expected / 1.3, expected * 1.3);
            const double cents = 1200.0 * std::log2(measured / expected);
            // The bow's friction pulls its pitch a few cents, as a real bow does.
            const double tolerance = excitation == kBow ? 6.0 : stiffness > 0.0 ? 3.0 : 1.5;
            close(cents, 0.0, std::string(kExcitationNames[excitation]) + " note " + std::to_string(note) + " at " +
                  std::to_string(static_cast<int>(rate)) + " Hz, stiffness " + std::to_string(stiffness) +
                  ", cents", tolerance);
          }
        }
      }
    }
    return finish("tuning");
  }

  // Decay sets the fundamental's 60 dB time on every note; Damping makes the
  // upper partials die sooner; Release damping shortens a released note.
  int decay() {
    for (int note : { 40, 64, 88 }) {
      for (double seconds : { 0.5, 2.0, 8.0 }) {
        Controls controls;
        controls.decay = seconds;
        controls.damping = 0.5;
        const double rate = 48000.0;
        const auto audio = play(kPluck, note, rate, std::min(seconds * 1.3, 10.0), controls).left;
        const double hz = midiToHz(note);
        const int window = static_cast<int>(rate * 0.1);
        const int early = static_cast<int>(rate * 0.1);
        const int late = early + static_cast<int>(rate * seconds * 0.5);
        const double drop = db(toneAmplitude(audio, late, late + window, rate, hz) /
                               toneAmplitude(audio, early, early + window, rate, hz));
        // Half the decay time is 30 dB.
        close(drop, -30.0, "note " + std::to_string(note) + " decay " + std::to_string(seconds) + " s", 2.0);
      }
    }

    // Damping: the 6th harmonic against the fundamental after half a second.
    auto upper_partials = [](double damping) {
      Controls controls;
      controls.damping = damping;
      controls.decay = 4.0;
      const auto audio = play(kPluck, 45, 48000.0, 0.8, controls).left;
      const double hz = midiToHz(45);
      return toneAmplitude(audio, 24000, 28800, 48000.0, 6.0 * hz) / toneAmplitude(audio, 24000, 28800, 48000.0, hz);
    };
    expect(upper_partials(0.8) < 0.3 * upper_partials(0.2), "damping dulls the upper partials");

    // Release damping: a released note dies; 0% lets it ring.
    auto after_release = [](double release) {
      Controls controls;
      controls.decay = 6.0;
      controls.release = release;
      const auto audio = play(kPluck, 52, 48000.0, 1.0, controls, 0.8, nullptr, 0.3).left;
      return rms(audio, 33600, 38400) / rms(audio, 9600, 14400);
    };
    expect(after_release(1.0) < 1.0e-3, "full release damping stops the string");
    expect(after_release(0.0) > 0.3, "no release damping lets it ring");
    expect(after_release(0.5) < after_release(0.0) && after_release(0.5) > after_release(1.0),
           "release damping falls between");
    return finish("decay");
  }

  // Each excitation sounds, stays bounded and finite, at similar loudness;
  // velocity makes a note louder and brighter; a voice falls silent and
  // inactive on its own, and a kill fades it out.
  int excitations() {
    std::vector<double> levels;
    for (int excitation = 0; excitation < kNumExcitations; ++excitation) {
      for (int note : { 28, 52, 76, 100 }) {
        const auto played = play(excitation, note, 48000.0, 0.6);
        const std::string name = std::string(kExcitationNames[excitation]) + " note " + std::to_string(note);
        expect(finite(played.left) && finite(played.right), name + " is finite");
        expect(peak(played.left) < 2.0, name + " stays bounded");
        expect(rms(played.left, 0, 24000) > 1.0e-3, name + " sounds");
        if (note == 52)
          levels.push_back(db(rms(played.left, 0, 24000)));
      }
    }
    const double loudest = *std::max_element(levels.begin(), levels.end());
    const double quietest = *std::min_element(levels.begin(), levels.end());
    expect(loudest - quietest < 8.0, "the excitations play at similar levels (" + std::to_string(quietest) +
           " to " + std::to_string(loudest) + " dB)");

    for (int excitation : { kPluck, kPick, kHammer, kCustom }) {
      const auto soft = play(excitation, 57, 48000.0, 0.5, {}, 0.2).left;
      const auto hard = play(excitation, 57, 48000.0, 0.5, {}, 1.0).left;
      expect(rms(hard, 0, 24000) > 2.0 * rms(soft, 0, 24000), std::string(kExcitationNames[excitation]) +
             ": velocity plays louder");
      const double hz = midiToHz(57);
      auto brightness = [hz](const std::vector<float>& audio) {
        return toneAmplitude(audio, 480, 9600, 48000.0, 8.0 * hz) / toneAmplitude(audio, 480, 9600, 48000.0, hz);
      };
      expect(brightness(hard) > brightness(soft), std::string(kExcitationNames[excitation]) +
             ": velocity plays brighter");
    }

    {
      Voice voice;
      voice.prepare(48000.0);
      Controls controls;
      controls.decay = 0.2;
      controls.note = 60.0;
      Strike strike;
      voice.strike(strike, controls);
      std::vector<float> left(128), right(128);
      int blocks = 0;
      while (voice.active() && blocks < 48000 * 4 / 128) {
        voice.render(controls, 60.0, nullptr, left.data(), right.data(), 128);
        ++blocks;
      }
      expect(!voice.active(), "a decayed string falls inactive");

      voice.strike(strike, controls);
      voice.render(controls, 60.0, nullptr, left.data(), right.data(), 128);
      voice.kill();
      for (int i = 0; i < 4; ++i)
        voice.render(controls, 60.0, nullptr, left.data(), right.data(), 128);
      expect(!voice.active() && peak(left) == 0.0, "a killed string fades out within 5 ms");
    }

    // A pitch tracker searching near the requested note also accepts a dominant
    // octave. Check the balance of the actual partials throughout the stroke.
    for (int note : { 48, 57, 69 }) {
      for (double velocity : { 0.25, 0.6, 0.8 }) {
        const auto audio = play(kBow, note, 48000.0, 0.8, {}, velocity).left;
        const double hz = midiToHz(note);
        for (int start = 0; start + 2400 <= static_cast<int>(audio.size()); start += 1200) {
          const double fundamental = toneAmplitude(audio, start, start + 2400, 48000.0, hz);
          double overtone = 0.0;
          for (int harmonic = 2; harmonic <= 8; ++harmonic)
            overtone = std::max(overtone, toneAmplitude(audio, start, start + 2400, 48000.0, hz * harmonic));
          expect(fundamental > overtone, "bow holds its register at note " + std::to_string(note) +
                 ", velocity " + std::to_string(velocity) + ", sample " + std::to_string(start));
        }
      }
    }

    // Strong strikes can briefly catch the octave, then settle. Include both
    // caught and clean attacks across seeds; don't depend on one magic seed.
    int caught = 0;
    for (uint32_t seed = 1; seed <= 16; ++seed) {
      const auto audio = play(kBow, 57, 48000.0, 0.6, {}, 1.0, nullptr, -1.0, seed).left;
      auto octaveRatio = [&](int start) {
        return toneAmplitude(audio, start, start + 1440, 48000.0, 440.0) /
               toneAmplitude(audio, start, start + 1440, 48000.0, 220.0);
      };
      if (octaveRatio(480) > 1.0)
        ++caught;
      expect(octaveRatio(19200) < 0.85, "the hard attack's octave clears during sustain");
    }
    expect(caught > 0 && caught < 16, "hard attacks include both clean and caught strokes");

    // On a long bass string the first returning corner and a sudden change
    // in reflection at lift can both sound like isolated impulses.
    for (int release : { 24000, 24173, 24501 }) {
      const auto audio = play(kBow, 24, 48000.0, 1.0, {}, 0.7, nullptr, release / 48000.0, 11).left;
      const double held = largestStep(audio, 16000, 23000);
      expect(largestStep(audio, 1, 1450) < held && largestStep(audio, release, release + 2400) < 1.6 * held,
             "bass engagement and lift stay within the sustained waveform's slope");
    }

    // Extreme settings stay finite and bounded.
    for (int excitation = 0; excitation < kNumExcitations; ++excitation) {
      Controls controls;
      controls.decay = 30.0;
      controls.damping = 1.0;
      controls.stiffness = 1.0;
      controls.detune = 50.0;
      controls.position = 0.02;
      controls.pressure = 1.0;
      controls.noise = 1.0;
      for (int note : { 0, 127 }) {
        const auto played = play(excitation, note, 44100.0, 1.0, controls, 1.0);
        expect(finite(played.left) && peak(played.left) < 4.0,
               std::string(kExcitationNames[excitation]) + " at extremes, note " + std::to_string(note));
      }
    }
    return finish("excitations");
  }

  // Custom: renders a strike of `strike` with `controls`, the key released at `off` seconds.
  Played playCustom(Strike strike, Controls controls, double note, double rate, double seconds, double off = -1.0,
                    const Body* body = nullptr) {
    Voice voice;
    voice.prepare(rate);
    controls.note = note;
    strike.excitation = kCustom;
    voice.strike(strike, controls, body);
    const int total = static_cast<int>(seconds * rate);
    Played played;
    played.left.assign(static_cast<size_t>(total), 0.0f);
    played.right.assign(static_cast<size_t>(total), 0.0f);
    const int release = off >= 0.0 ? static_cast<int>(off * rate) : -1;
    for (int position = 0; position < total;) {
      int count = std::min(128, total - position);
      if (position < release)
        count = std::min(count, release - position);
      if (position == release)
        voice.noteOff();
      voice.render(controls, note, body, played.left.data() + position, played.right.data() + position, count);
      position += count;
    }
    played.active = voice.active();
    return played;
  }

  // The Custom mode: its impulse plays once with the envelope at zero, as a
  // pluck does; repeats and clock noise hold a note near a pluck's level for
  // as long as the key is down, whatever the decay, and end after release.
  int custom() {
    const double rate = 48000.0;
    Strike strike;
    strike.seed = 5;
    {
      const auto impulse = prepareBody({ 1.0f }, rate, "Unit impulse");
      Controls clock;
      clock.clock = true;
      clock.clock_level = 1.0;
      clock.clock_tone = 500.0;
      clock.clock_density = 10.0;
      clock.clock_jitter = clock.clock_variation = 0.0;
      clock.clock_polarity = kClockPositive;
      // Delay the shaped impulse until after the first clock tick.
      clock.impulse_envelope.attack = 30.0;
      clock.repeat_mode = kRepeatHertz;
      clock.repeat_hz = 0.5;
      const auto wet = playCustom(strike, clock, 45, rate, 0.1, -1.0, impulse.get()).left;
      clock.clock_body = false;
      const auto dry = playCustom(strike, clock, 45, rate, 0.1, -1.0, impulse.get()).left;
      expect(peak(dry) > 0.1, "isolated clock tick is audible");
      close(peak(wet) / peak(dry), 1.0, "a unit impulse preserves clock gain", 0.01);
    }
    {
      Controls controls;
      controls.decay = 0.3;
      const auto once = playCustom(strike, controls, 57, rate, 4.0);
      expect(finite(once.left) && peak(once.left) < 2.0, "a single impulse is bounded");
      expect(rms(once.left, 0, 4800) > 1.0e-3, "a single impulse sounds");
      expect(!once.active, "a single impulse rings out and the voice ends");
      const double pluck = db(rms(play(kPluck, 57, rate, 0.5).left, 0, 24000));
      const double impulse = db(rms(playCustom(strike, {}, 57, rate, 0.5).left, 0, 24000));
      expect(std::abs(pluck - impulse) < 6.0, "the default impulse plays near a pluck's level (" +
             std::to_string(impulse) + " against " + std::to_string(pluck) + " dB)");
    }

    // Every shape and polarity plays, bounded, at similar levels.
    {
      std::vector<double> levels;
      for (int shape = 0; shape < kNumImpulseShapes; ++shape) {
        for (int polarity : { kUnipolar, kBipolar }) {
          for (int width_mode : { kWidthMilliseconds, kWidthPeriod }) {
            Strike shaped = strike;
            shaped.impulse_shape = shape;
            shaped.polarity = polarity;
            shaped.width_mode = width_mode;
            shaped.skew = 0.3;
            const auto audio = playCustom(shaped, {}, 52, rate, 0.5).left;
            const std::string name = "shape " + std::to_string(shape) + " polarity " + std::to_string(polarity) +
                                     " width mode " + std::to_string(width_mode);
            expect(finite(audio) && peak(audio) < 2.0, name + " is bounded");
            const double level = rms(audio, 0, 24000);
            expect(level > 1.0e-3, name + " sounds");
            levels.push_back(db(level));
          }
        }
      }
      const double loudest = *std::max_element(levels.begin(), levels.end());
      const double quietest = *std::min_element(levels.begin(), levels.end());
      expect(loudest - quietest < 15.0, "the shapes play at similar levels (" + std::to_string(quietest) + " to " +
             std::to_string(loudest) + " dB)");
    }

    // A sustained impulse train holds the note at any decay, ratio or rate,
    // settles, follows its sustain level and ends after release.
    for (double decay : { 0.3, 3.0, 20.0 }) {
      for (int mode : { kRepeatRatio, kRepeatHertz }) {
        for (int note : { 33, 57, 84 }) {
          Controls controls;
          controls.decay = decay;
          controls.repeat_mode = mode;
          controls.repeat_ratio = 1.0;
          controls.repeat_hz = 37.0;
          controls.impulse_envelope = { 0.05, 0.2, 1.0, 0.1 };
          const auto held = playCustom(strike, controls, note, rate, 6.0, 3.0);
          const std::string name = "held note " + std::to_string(note) + " decay " + std::to_string(decay) +
                                   (mode == kRepeatRatio ? " ratio" : " hertz");
          expect(finite(held.left) && peak(held.left) < 2.0, name + " is bounded (" +
                 std::to_string(peak(held.left)) + ")");
          const double early = rms(held.left, static_cast<int>(1.0 * rate), static_cast<int>(1.5 * rate));
          const double late = rms(held.left, static_cast<int>(2.4 * rate), static_cast<int>(2.9 * rate));
          expect(late > 3.0e-3, name + " still sounds while held (" + std::to_string(db(late)) + " dB)");
          expect(std::abs(db(late) - db(early)) < 4.0, name + " holds a steady level (" + std::to_string(db(early)) +
                 " to " + std::to_string(db(late)) + " dB)");
          expect(!held.active, name + " ends after release (" +
                 std::to_string(db(rms(held.left, static_cast<int>(5.5 * rate), static_cast<int>(6.0 * rate)))) +
                 " dB at the end)");
        }
      }
    }
    {
      Controls controls;
      controls.decay = 3.0;
      controls.impulse_envelope = { 0.0, 0.0, 1.0, 0.0 };
      const auto full = playCustom(strike, controls, 57, rate, 2.0).left;
      controls.impulse_envelope.sustain = 0.25;
      controls.impulse_envelope.decay = 0.01;
      const auto quarter = playCustom(strike, controls, 57, rate, 2.0).left;
      const double ratio = rms(quarter, 72000, 96000) / rms(full, 72000, 96000);
      expect(ratio < 0.6 && ratio > 0.1, "sustain sets the held level (" + std::to_string(ratio) + ")");
    }
    {
      Controls controls;
      controls.impulse_envelope = { 0.5, 0.0, 1.0, 0.0 };
      const auto swell = playCustom(strike, controls, 57, rate, 1.0).left;
      expect(rms(swell, 0, 960) < 0.3 * rms(swell, 24000, 28800), "an attack swells in from silence");
    }
    // An attack with no sustain still strikes: a short one delays the strike
    // to its peak, a longer one swells the repeats in, at every pitch.
    for (int note : { 33, 57, 84 }) {
      Controls controls;
      const double bare = rms(playCustom(strike, controls, note, rate, 1.0).left, 0, 48000);
      for (double attack : { 0.001, 0.005, 0.03, 0.1, 0.3 }) {
        controls.impulse_envelope = { attack, 0.0, 0.0, 0.0 };
        const auto audio = playCustom(strike, controls, note, rate, 1.0).left;
        const double level = rms(audio, 0, 48000);
        const std::string name = "attack " + std::to_string(attack) + " on note " + std::to_string(note);
        expect(finite(audio) && peak(audio) < 2.0, name + " is bounded");
        expect(level > 0.3 * bare, name + " still sounds (" + std::to_string(db(level / bare)) + " dB against none)");
      }
    }
    {
      // A wide impulse repeating faster than it lasts stays bounded.
      Strike wide = strike;
      wide.width_seconds = 0.02;
      Controls controls;
      controls.repeat_ratio = 8.0;
      controls.impulse_envelope = { 0.0, 0.0, 1.0, 0.0 };
      const auto audio = playCustom(wide, controls, 90, 192000.0, 1.0).left;
      expect(finite(audio) && peak(audio) < 2.0, "a wide impulse repeating fast is bounded");
    }

    // Clock noise alone keeps the string going while the key is held.
    for (double density : { 2.0, 200.0, 20000.0 }) {
      for (double jitter : { 0.0, 1.0 }) {
        for (int polarity : { kClockRandom, kClockPositive }) {
          Controls controls;
          controls.decay = 2.0;
          controls.clock = true;
          controls.clock_level = 1.0;
          controls.clock_density = density;
          controls.clock_jitter = jitter;
          controls.clock_polarity = polarity;
          controls.clock_grain = jitter > 0.5 ? 0.0005 : 0.0;
          controls.clock_envelope = { 0.0, 0.0, 1.0, 0.05 };
          const auto held = playCustom(strike, controls, 50, rate, 6.0, 3.0);
          const std::string name = "clock " + std::to_string(density) + " Hz jitter " + std::to_string(jitter) +
                                   (polarity == kClockRandom ? " random" : " positive");
          expect(finite(held.left) && peak(held.left) < 2.0, name + " is bounded (" +
                 std::to_string(peak(held.left)) + ")");
          const double late = rms(held.left, static_cast<int>(2.0 * rate), static_cast<int>(2.9 * rate));
          expect(late > 1.0e-3, name + " keeps the string sounding (" + std::to_string(db(late)) + " dB)");
          expect(!held.active, name + " ends after release");
        }
      }
    }
    {
      Controls controls;
      controls.clock = true;
      controls.clock_density = 400.0;
      controls.clock_envelope = { 0.0, 0.0, 1.0, 0.0 };
      const auto steady = playCustom(strike, controls, 50, rate, 1.0).left;
      expect(steady == playCustom(strike, controls, 50, rate, 1.0).left, "custom renders repeat exactly");
      controls.clock_level = 0.0;
      controls.impulse_envelope = {};
      const auto silent_clock = playCustom(strike, controls, 50, rate, 3.0, 0.5);
      expect(!silent_clock.active, "a clock at zero level lets the voice end after release");
    }

    // The body plays with the first impulse and, through the body, each clock impulse.
    {
      const double body_rate = 44100.0;
      std::vector<float> response(static_cast<size_t>(body_rate * 0.5));
      for (size_t i = 0; i < response.size(); ++i) {
        const double t = i / body_rate;
        response[i] = static_cast<float>(std::exp(-9.0 * t) * (std::sin(2.0 * 3.14159265 * 210.0 * t) +
                                                              0.6 * std::sin(2.0 * 3.14159265 * 1150.0 * t)));
      }
      const auto body = prepareBody(trimBody(response.data(), nullptr, static_cast<int>(response.size()), body_rate),
                                    body_rate, "Box");
      expect(body != nullptr, "a body prepares");
      Controls controls;
      controls.clock = true;
      controls.clock_level = 1.0;
      controls.clock_density = 3000.0;
      controls.clock_envelope = { 0.0, 0.0, 1.0, 0.0 };
      const auto with_body = playCustom(strike, controls, 45, rate, 2.0, -1.0, body.get()).left;
      expect(finite(with_body) && peak(with_body) < 2.0, "clock noise through a body is bounded");
      expect(rms(with_body, 48000, 96000) > 1.0e-3, "clock noise through a body sounds");
      controls.clock_body = false;
      const auto bare = playCustom(strike, controls, 45, rate, 2.0, -1.0, body.get()).left;
      expect(bare != with_body, "Clock through body changes the sound");
    }

    // A hammer-on in Custom re-strikes softly; the clock runs on.
    {
      Voice voice;
      voice.prepare(rate);
      Controls controls;
      controls.note = 55.0;
      controls.clock = true;
      controls.clock_envelope = { 0.0, 0.0, 1.0, 0.0 };
      Strike custom_strike = strike;
      custom_strike.excitation = kCustom;
      voice.strike(custom_strike, controls);
      std::vector<float> left(4800), right(4800);
      voice.render(controls, 55.0, nullptr, left.data(), right.data(), 4800);
      controls.note = 57.0;
      voice.legato(custom_strike, controls, nullptr, 55.0);
      voice.render(controls, 55.0, nullptr, left.data(), right.data(), 4800);
      expect(finite(left) && peak(left) < 2.0 && rms(left, 0, 4800) > 1.0e-3, "a custom hammer-on plays on");
    }
    return finish("custom");
  }

  // A second string beats against the first and spreads the voice in stereo;
  // renders repeat exactly.
  int secondString() {
    Controls controls;
    controls.detune = 6.0;
    const auto doubled = play(kPluck, 57, 48000.0, 1.0, controls);
    double difference = 0.0;
    for (size_t i = 0; i < doubled.left.size(); ++i)
      difference += std::abs(doubled.left[i] - doubled.right[i]);
    expect(difference > 1.0, "a detuned second string spreads left and right");
    const auto single = play(kPluck, 57, 48000.0, 1.0);
    expect(single.left == single.right, "one string plays in the centre");

    expect(play(kPick, 50, 48000.0, 0.5).left == play(kPick, 50, 48000.0, 0.5).left, "renders repeat exactly");
    expect(play(kPluck, 50, 48000.0, 0.5, {}, 0.8, nullptr, -1.0, 1).left !=
           play(kPluck, 50, 48000.0, 0.5, {}, 0.8, nullptr, -1.0, 2).left, "each pluck has its own grain");
    return finish("strings");
  }

  // A body excites the string through its impulse response; at 0% mix it
  // changes nothing; the bow ignores it; bodies are trimmed and normalised.
  int body() {
    const double body_rate = 44100.0;
    std::vector<float> response(static_cast<size_t>(body_rate * 0.3));
    for (size_t i = 0; i < response.size(); ++i) {
      const double t = i / body_rate;
      response[i] = static_cast<float>(std::exp(-t * 18.0) * (std::sin(2.0 * 3.14159265 * 180.0 * t) +
                                                               0.6 * std::sin(2.0 * 3.14159265 * 420.0 * t)));
    }
    std::vector<float> padded(2000, 0.0f);
    padded.insert(padded.end(), response.begin(), response.end());
    const std::vector<float> trimmed = trimBody(padded.data(), nullptr, static_cast<int>(padded.size()), body_rate);
    expect(!trimmed.empty() && trimmed.size() < padded.size() - 1500, "leading silence is trimmed");
    expect(std::abs(peak(trimmed) - 0.99) < 1.0e-3, "a trimmed body peaks at 0.99");
    expect(trimBody(std::vector<float>(1000, 0.0f).data(), nullptr, 1000, body_rate).empty(), "silence makes no body");
    const auto prepared = prepareBody(trimmed, body_rate, "test");
    expect(prepared != nullptr, "the body prepares");
    if (prepared == nullptr)
      return finish("body");
    double energy = 0.0;
    for (float sample : prepared->samples)
      energy += double(sample) * sample;
    close(energy, 1.0, "a prepared body has unit energy", 1.0e-4);

    const auto bare = play(kPick, 45, 48000.0, 1.0).left;
    Controls dry;
    dry.body_mix = 0.0;
    expect(play(kPick, 45, 48000.0, 1.0, dry, 0.8, prepared.get()).left == bare, "0% body mix leaves the string bare");
    const auto bodied = play(kPick, 45, 48000.0, 1.0, {}, 0.8, prepared.get()).left;
    const auto unit = prepareBody({ 1.0f }, 48000.0, "Unit");
    const auto padded_unit = prepareBody({ 1.0f, 0.0f }, 48000.0, "Padded unit");
    for (int excitation : { kPick, kCustom }) {
      const auto single = play(excitation, 45, 48000.0, 0.1, {}, 0.8, unit.get()).left;
      const auto padded = play(excitation, 45, 48000.0, 0.1, {}, 0.8, padded_unit.get()).left;
      expect(peak(single) > 0.1 && single == padded, "one-sample body plays its final sample");
    }
    const double reference = rms(bodied, 0, 48000);
    for (int rate : { 24000, 96000, 192000 }) {
      const auto resampled = play(kPick, 45, rate, 1.0, {}, 0.8, prepared.get()).left;
      close(db(rms(resampled, 0, rate) / reference), 0.0, "body level across render rates", 0.4);
    }
    expect(finite(bodied) && rms(bodied, 0, 48000) > 1.0e-3, "a string excited through a body sounds");
    const double ratio = db(rms(bodied, 0, 48000) / rms(bare, 0, 48000));
    expect(std::abs(ratio) < 6.0, "a body keeps the level near the bare string's (" + std::to_string(ratio) + " dB)");
    const double hz = midiToHz(45);
    const double bare_fourth = toneAmplitude(bare, 4800, 24000, 48000.0, 4.0 * hz) /
                               toneAmplitude(bare, 4800, 24000, 48000.0, hz);
    const double bodied_fourth = toneAmplitude(bodied, 4800, 24000, 48000.0, 4.0 * hz) /
                                 toneAmplitude(bodied, 4800, 24000, 48000.0, hz);
    // The body resonates near 180 Hz and 420 Hz: the 4th harmonic of A2 (440 Hz) rises against the fundamental (110 Hz).
    expect(bodied_fourth > 1.5 * bare_fourth, "the body colours the string");
    expect(play(kBow, 45, 48000.0, 0.6, {}, 0.8, prepared.get()).left == play(kBow, 45, 48000.0, 0.6).left,
           "the bow ignores the body");

    juce::TemporaryFile config(".json"), external_folder;
    LoadSave::setConfigFileForTesting(config.getFile());
    const auto folder = external_folder.getFile();
    expect(folder.createDirectory().wasOk(), "external impulse folder exists");
    expect(LoadSave::getStringBodyLoadDirectory() == LoadSave::getUserIrDirectory(), "first body load uses the library");
    LoadSave::saveStringBodyLoadDirectory(folder);
    expect(LoadSave::getStringBodyLoadDirectory() == folder, "the body chooser remembers an external folder");
    expect(folder.deleteFile(), "remove the empty test impulse folder");
    expect(LoadSave::getStringBodyLoadDirectory() == LoadSave::getUserIrDirectory(), "a missing folder falls back");
    LoadSave::setConfigFileForTesting({});
    return finish("body");
  }

  // ---- The fretboard ------------------------------------------------------------

  struct Placed {
    int note;
    int string;
    bool on;
  };

  // Notes on a guitar in standard tuning: chords across strings, legato within
  // reach on one string as hammer-ons and pull-offs, a string one note at a time.
  int fretboard() {
    using atlas::fretboard::Assigner;
    std::vector<Placed> placed;
    auto emit = [&placed](int note, float, int string, bool on) { placed.push_back({ note, string, on }); };
    Assigner guitar;
    guitar.setTuning(1);
    guitar.setReach(5);

    // A C major chord struck at once: five strings, higher notes higher up.
    const int chord[] = { 48, 52, 55, 60, 64 };
    for (int i = 0; i < 5; ++i)
      guitar.noteOn(chord[i], 0.8f, 1.0 + 0.002 * i, emit);
    expect(placed.size() == 5, "a chord plays five notes");
    std::vector<int> strings;
    for (const Placed& note : placed) {
      expect(note.on, "a chord's notes are note-ons");
      strings.push_back(note.string);
    }
    for (size_t i = 1; i < strings.size(); ++i)
      expect(strings[i] > strings[i - 1], "each higher chord note sits on a higher string");
    guitar.allNotesOff(emit);

    // A held A3 and then B3 a moment later: a hammer-on on A3's string.
    placed.clear();
    guitar.noteOn(57, 0.8f, 2.0, emit);
    expect(placed.size() == 1, "one note plucked");
    const int string = placed.back().string;
    guitar.noteOn(59, 0.8f, 2.2, emit);
    expect(placed.size() == 2 && placed.back().on && placed.back().string == string && placed.back().note == 59,
           "a legato note within reach hammers on on the same string");
    expect(guitar.stringOf(57) == string && guitar.stringOf(59) == string, "both fingers are down on that string");
    // Lifting B3 with A3 still held pulls off to A3.
    guitar.noteOff(59, 2.4, emit);
    expect(placed.size() == 3 && placed.back().on && placed.back().note == 57 && placed.back().string == string,
           "lifting the upper finger pulls off to the lower note");
    guitar.noteOff(57, 2.6, emit);
    expect(placed.size() == 4 && !placed.back().on && placed.back().note == 57, "lifting the last finger ends the note");

    // Past reach the legato note is plucked on another string.
    placed.clear();
    guitar.noteOn(57, 0.8f, 3.0, emit);
    guitar.noteOn(66, 0.8f, 3.2, emit);
    expect(placed.size() == 2 && placed[1].string != placed[0].string, "a leap past reach takes another string");
    guitar.allNotesOff(emit);

    // Reach 0 plucks every note.
    placed.clear();
    guitar.setReach(0);
    guitar.noteOn(57, 0.8f, 4.0, emit);
    guitar.noteOn(59, 0.8f, 4.2, emit);
    expect(placed.size() == 2 && placed[1].string != placed[0].string, "no reach, no hammer-on");
    guitar.allNotesOff(emit);
    guitar.setReach(5);

    // Detached notes are plucked: a new note on a string cuts its old one.
    placed.clear();
    guitar.noteOn(45, 0.8f, 5.0, emit);
    guitar.noteOff(45, 5.2, emit);
    guitar.noteOn(47, 0.8f, 5.5, emit);
    expect(placed.size() == 3 && !placed[1].on && placed[2].on, "a detached note is a fresh pluck");

    // The sustain pedal holds the strings until it lifts.
    placed.clear();
    guitar.setSustain(true, 6.0, emit);
    guitar.noteOff(47, 6.1, emit);
    expect(placed.empty(), "the pedal holds the string");
    guitar.setSustain(false, 6.2, emit);
    expect(placed.size() == 1 && !placed[0].on && placed[0].note == 47, "lifting the pedal releases it");

    guitar.noteOn(40, 0.8f, 6.3, emit);
    guitar.setSustain(true, 6.4, emit);
    guitar.noteOff(40, 6.5, emit);
    guitar.noteOn(40, 0.8f, 6.6, emit);
    placed.clear();
    guitar.setSustain(false, 6.7, emit);
    expect(placed.empty() && guitar.stringOf(40) >= 0, "pedal-up preserves the new press");
    guitar.noteOff(40, 6.8, emit);
    expect(placed.size() == 1 && !placed[0].on, "the new press releases on key-up");

    // A hammer-on softer than the string still rings is still a hammer-on,
    // but a weak one: the string keeps less of its ringing than after a firm one.
    guitar.allNotesOff(emit);
    guitar.setDecay(3.0);
    auto hammeredLevel = [&](float velocity, double at) {
      placed.clear();
      guitar.noteOn(57, 1.0f, at, emit);
      guitar.noteOn(59, velocity, at + 0.2, emit);
      const bool same = placed.size() == 2 && placed[1].string == placed[0].string;
      const double level = same ? guitar.levelOf(placed[1].string, at + 0.2) : -1.0;
      guitar.allNotesOff(emit);
      return level;
    };
    const double firm = hammeredLevel(1.0f, 8.0);
    const double soft = hammeredLevel(0.3f, 9.0);
    expect(soft > 0.0, "a soft legato note into a loud string still hammers on");
    expect(firm > 0.0 && soft < 0.8 * firm, "a soft hammer-on leaves the string quieter (" +
           std::to_string(soft) + " against " + std::to_string(firm) + ")");
    // Each hammer-on and pull-off leaves the string quieter: a steady trill fades.
    placed.clear();
    guitar.noteOn(57, 0.8f, 12.0, emit);
    const int trill_string = placed.back().string;
    const double start_level = guitar.levelOf(trill_string, 12.0);
    for (int i = 0; i < 8; ++i) {
      guitar.noteOn(59, 0.8f, 12.1 + 0.1 * i, emit);
      guitar.noteOff(59, 12.15 + 0.1 * i, emit);
    }
    expect(guitar.stringOf(57) == trill_string, "the trill stays on its string");
    expect(guitar.levelOf(trill_string, 12.9) < 0.5 * start_level, "a trill loses energy (" +
           std::to_string(guitar.levelOf(trill_string, 12.9) / start_level) + " of the pluck)");
    guitar.allNotesOff(emit);

    // A note below the lowest string still plays, on the lowest string.
    placed.clear();
    guitar.noteOn(30, 0.8f, 7.0, emit);
    expect(placed.size() == 1 && placed[0].string == 0, "a note below the neck plays on the lowest string");

    // Every tuning has strings in range and a name.
    for (int tuning = 1; tuning < atlas::fretboard::kNumTunings; ++tuning) {
      const auto& entry = atlas::fretboard::kTunings[tuning];
      expect(entry.strings > 0 && entry.strings <= vital::voice_channels::kMaxFretboardStrings && entry.frets > 0 &&
             std::string(entry.name).size() > 3, std::string("tuning ") + entry.name);
    }
    return finish("fretboard");
  }

  // A hammer-on keeps the string ringing at the new pitch with a softer
  // attack than a pluck; a pull-off goes down; the bow slurs.
  int legatoNotes() {
    const double rate = 48000.0;
    {
      auto trill = [rate](int block) {
        Voice voice;
        voice.prepare(rate);
        Strike strike;
        Controls controls;
        controls.note = 57;
        controls.detune = 7.0;
        voice.strike(strike, controls);
        constexpr int spacing = 301;
        std::vector<float> left(60 * spacing), right(left.size());
        for (int position = 0; position < static_cast<int>(left.size());) {
          if (position > 0 && position % spacing == 0) {
            const double old_note = controls.note;
            controls.note = old_note == 57 ? 59 : 57;
            voice.legato(strike, controls, nullptr, old_note);
          }
          const int count = std::min(block, spacing - position % spacing);
          voice.render(controls, controls.note, nullptr, left.data() + position, right.data() + position, count);
          position += count;
        }
        return left;
      };
      const auto reference = trill(128);
      const auto singles = trill(1);
      double difference = 0.0;
      for (size_t i = 0; i < singles.size(); ++i)
        difference = std::max(difference, std::abs(double(singles[i]) - reference[i]));
      expect(finite(singles) && finite(reference) && difference < 1.0e-4,
             "finger damping follows elapsed samples throughout a long trill, peak difference " +
             std::to_string(difference));
    }
    auto play_legato = [rate](int excitation, double from, double to, bool legato) {
      Voice voice;
      voice.prepare(rate);
      Controls controls;
      controls.note = from;
      Strike strike;
      strike.excitation = excitation;
      voice.strike(strike, controls);
      std::vector<float> left(static_cast<size_t>(rate)), right(left.size());
      const int change = static_cast<int>(rate * 0.4);
      for (int position = 0; position < static_cast<int>(left.size()); position += 128) {
        if (position == (change / 128) * 128) {
          const double previous = controls.note;
          controls.note = to;
          if (legato)
            voice.legato(strike, controls, nullptr, previous);
          else
            voice.strike(strike, controls);
        }
        voice.render(controls, controls.note, nullptr, left.data() + position, right.data() + position, 128);
      }
      return left;
    };
    for (int excitation : { kPluck, kPick, kHammer }) {
      const std::string name = kExcitationNames[excitation];
      const auto hammered = play_legato(excitation, 57, 59, true);
      const auto plucked = play_legato(excitation, 57, 59, false);
      const int change = static_cast<int>(rate * 0.4);
      const double expected = midiToHz(59);
      close(pitch(hammered, change + 2400, change + 14400, rate, expected / 1.3, expected * 1.3) / expected, 1.0,
            name + ": a hammer-on sounds the new note", 0.003);
      // The attack: the 5 ms after the change against the 5 ms before it.
      const double hammer_attack = rms(hammered, change, change + 240) / rms(hammered, change - 240, change);
      const double pluck_attack = rms(plucked, change, change + 240) / rms(plucked, change - 240, change);
      expect(hammer_attack < pluck_attack, name + ": a hammer-on lands softer than a pluck (" +
             std::to_string(hammer_attack) + " against " + std::to_string(pluck_attack) + ")");
      const auto pulled = play_legato(excitation, 59, 57, true);
      const double lower = midiToHz(57);
      close(pitch(pulled, change + 2400, change + 14400, rate, lower / 1.3, lower * 1.3) / lower, 1.0,
            name + ": a pull-off sounds the lower note", 0.003);
      expect(finite(hammered) && finite(pulled), name + ": legato notes stay finite");
    }
    // A steady trill on one string fades: every hammer-on and pull-off takes
    // energy, more than the finger gives back.
    {
      Voice voice;
      voice.prepare(rate);
      Controls controls;
      controls.note = 57;
      controls.decay = 30.0;
      Strike strike;
      voice.strike(strike, controls);
      std::vector<float> left(static_cast<size_t>(rate * 2)), right(left.size());
      const int every = static_cast<int>(rate * 0.1) / 128 * 128;
      for (int position = 0; position < static_cast<int>(left.size()); position += 128) {
        if (position > 0 && position % every == 0) {
          const double previous = controls.note;
          controls.note = controls.note == 57 ? 59 : 57;
          voice.legato(strike, controls, nullptr, previous);
        }
        voice.render(controls, controls.note, nullptr, left.data() + position, right.data() + position, 128);
      }
      const double early = rms(left, 0, static_cast<int>(rate * 0.1));
      const double late = rms(left, static_cast<int>(rate * 1.8), static_cast<int>(rate * 2.0));
      expect(late < 0.5 * early, "a steady trill fades, even on a string that rings for 30 seconds (" +
             std::to_string(db(late / early)) + " dB)");
      expect(finite(left), "the trill stays finite");
    }
    // A finger landing softer than the string rings still hammers on, but
    // damps more: the new note sounds quieter than after a firm hammer-on.
    {
      auto hammer_at = [rate](double velocity) {
        Voice voice;
        voice.prepare(rate);
        Controls controls;
        controls.note = 57;
        Strike strike;
        strike.velocity = 1.0;
        voice.strike(strike, controls);
        std::vector<float> left(static_cast<size_t>(rate * 0.6)), right(left.size());
        const int change = static_cast<int>(rate * 0.2) / 128 * 128;
        for (int position = 0; position < static_cast<int>(left.size()); position += 128) {
          if (position == change) {
            controls.note = 59;
            Strike finger = strike;
            finger.velocity = velocity;
            voice.legato(finger, controls, nullptr, 57);
          }
          voice.render(controls, controls.note, nullptr, left.data() + position, right.data() + position, 128);
        }
        return std::make_pair(left, change);
      };
      const auto [firm, change] = hammer_at(1.0);
      const auto soft = hammer_at(0.3).first;
      const double expected = midiToHz(59);
      close(pitch(soft, change + 2400, change + 14400, rate, expected / 1.3, expected * 1.3) / expected, 1.0,
            "a soft hammer-on still sounds the new note", 0.003);
      const double firm_level = rms(firm, change + 2400, change + 12000);
      const double soft_level = rms(soft, change + 2400, change + 12000);
      expect(soft_level < 0.75 * firm_level, "a soft hammer-on into a loud string sounds quieter (" +
             std::to_string(db(soft_level / firm_level)) + " dB)");
      expect(finite(soft), "the soft hammer-on stays finite");
    }

    const auto slurred = play_legato(kBow, 55, 57, true);
    const double bowed = midiToHz(57);
    close(pitch(slurred, static_cast<int>(rate * 0.7), static_cast<int>(rate * 0.95), rate, bowed / 1.3, bowed * 1.3) /
          bowed, 1.0, "a bow slurs to the new note", 0.006);
    return finish("legato");
  }

  // ---- Through the plugin -----------------------------------------------------

  struct MidiEvent {
    int sample;
    juce::MidiMessage message;
  };

  constexpr int kRate = 48000;
  constexpr int kBlock = 128;

  void setControl(SynthPlugin& plugin, const std::string& name, float value) {
    auto& controls = plugin.getControls();
    auto found = controls.find(name);
    expect(found != controls.end(), "control exists: " + name);
    if (found != controls.end())
      plugin.valueChanged(name, value);
  }

  float control(SynthPlugin& plugin, const std::string& name) {
    auto& controls = plugin.getControls();
    auto found = controls.find(name);
    return found == controls.end() ? -1.0f : found->second->value();
  }

  // Slot 1 is a String oscillator to the effects, every effect and other
  // oscillator off, Env 1 open with no release.
  void preparePlayback(SynthPlugin& plugin) {
    plugin.setNonRealtime(true);
    plugin.setPlayConfigDetails(0, 2, kRate, kBlock);
    plugin.prepareToPlay(kRate, kBlock);
    setControl(plugin, "oversampling", 0.0f);
    for (int chain = 0; chain <= vital::kNumBuses; ++chain) {
      const auto prefix = chain == 0 ? std::string() : "bus_" + std::to_string(chain) + "_";
      for (int i = 1; i <= vital::constants::kMaxEffectSlots; ++i)
        setControl(plugin, prefix + "fx_slot_" + std::to_string(i) + "_type", 0.0f);
    }
    for (int i = 1; i <= vital::kNumOscillators; ++i)
      setControl(plugin, "osc_" + std::to_string(i) + "_on", 0.0f);
    plugin.parameterChanged("osc_1_type", static_cast<float>(vital::source_types::kString));
    setControl(plugin, "osc_1_on", 1.0f);
    setControl(plugin, "osc_1_destination", static_cast<float>(vital::constants::kEffects));
    setControl(plugin, "env_1_attack", 0.0f);
    setControl(plugin, "env_1_sustain", 1.0f);
    setControl(plugin, "env_1_release", 0.0f);
    plugin.checkOversampling();
    expect(plugin.getEngine()->getSourceSlot(0)->activeType() == vital::source_types::kString,
           "slot 1 runs the String type");
  }

  std::vector<float> render(SynthPlugin& plugin, int samples, const std::vector<MidiEvent>& events) {
    std::vector<float> result(static_cast<size_t>(samples));
    for (int offset = 0; offset < samples;) {
      const int count = std::min(kBlock, samples - offset);
      juce::AudioBuffer<float> audio(2, count);
      audio.clear();
      juce::MidiBuffer midi;
      for (const MidiEvent& event : events) {
        if (event.sample >= offset && event.sample < offset + count)
          midi.addEvent(event.message, event.sample - offset);
      }
      plugin.processBlock(audio, midi);
      for (int i = 0; i < count; ++i)
        result[static_cast<size_t>(offset + i)] = audio.getSample(0, i);
      offset += count;
    }
    return result;
  }

  // Every excitation sounds at its pitch through the plugin; velocity, transpose and tune apply.
  int oscillator() {
    for (int excitation = 0; excitation < kNumExcitations; ++excitation) {
      for (int note : { 40, 60, 84 }) {
        SynthPlugin plugin;
        preparePlayback(plugin);
        setControl(plugin, "osc_1_string_excitation", static_cast<float>(excitation));
        const auto audio = render(plugin, kRate, { { 0, juce::MidiMessage::noteOn(1, note, 0.8f) } });
        const std::string name = std::string(kExcitationNames[excitation]) + " note " + std::to_string(note);
        expect(finite(audio) && rms(audio, 0, kRate / 2) > 1.0e-3, name + " sounds");
        const double expected = midiToHz(note);
        const int start = excitation == kBow ? kRate / 2 : kRate / 10;
        close(pitch(audio, start, start + kRate / 4, kRate, expected / 1.3, expected * 1.3) / expected, 1.0,
              name + " pitch", 0.004);
      }
    }
    {
      SynthPlugin plugin;
      preparePlayback(plugin);
      setControl(plugin, "osc_1_string_transpose", 12.0f);
      setControl(plugin, "osc_1_string_tune", 0.5f);
      const auto audio = render(plugin, kRate / 2, { { 0, juce::MidiMessage::noteOn(1, 57, 0.8f) } });
      const double expected = midiToHz(69.5);
      close(pitch(audio, kRate / 10, kRate / 2, kRate, expected / 1.3, expected * 1.3) / expected, 1.0,
            "transpose and tune", 0.004);
    }
    {
      SynthPlugin plugin;
      preparePlayback(plugin);
      const auto soft = render(plugin, kRate / 2, { { 0, juce::MidiMessage::noteOn(1, 60, 0.2f) } });
      render(plugin, kRate, { { 0, juce::MidiMessage::noteOff(1, 60) } });
      const auto loud = render(plugin, kRate / 2, { { 0, juce::MidiMessage::noteOn(1, 60, 1.0f) } });
      expect(rms(loud, 0, kRate / 2) > 2.0 * rms(soft, 0, kRate / 2), "velocity plucks harder");
    }
    {
      SynthPlugin plugin;
      preparePlayback(plugin);
      setControl(plugin, "osc_1_string_excitation", static_cast<float>(kBow));
      setControl(plugin, "osc_1_string_bow_speed", 0.0f);
      const auto silent = render(plugin, kRate / 2, { { 0, juce::MidiMessage::noteOn(1, 57, 0.6f) } });
      expect(rms(silent, kRate / 4, kRate / 2) < 1.0e-5, "a stationary bow is silent");
      setControl(plugin, "osc_1_string_bow_speed", 0.25f);
      const auto soft = render(plugin, kRate, {});
      const double hz = midiToHz(57);
      expect(toneAmplitude(soft, kRate / 40, kRate / 10, kRate, hz) >
             toneAmplitude(soft, kRate / 40, kRate / 10, kRate, 2.0 * hz), "a swell starts in the played register");
      setControl(plugin, "osc_1_string_bow_speed", 0.8f);
      const auto swell = render(plugin, kRate, {});
      expect(rms(swell, kRate / 2, kRate) > 1.5 * rms(soft, kRate / 2, kRate),
             "bow speed swells the held note without a retrigger");
      auto upperBalance = [&](const std::vector<float>& audio) {
        double upper = 0.0;
        for (int h = 5; h <= 12; ++h) {
          const double amplitude = toneAmplitude(audio, kRate / 2, kRate / 2 + kRate / 20, kRate, h * hz);
          upper += amplitude * amplitude;
        }
        return db(std::sqrt(upper) / toneAmplitude(audio, kRate / 2, kRate / 2 + kRate / 20, kRate, hz));
      };
      const double slow_balance = upperBalance(soft);
      expect(upperBalance(swell) > slow_balance + 3.0, "a faster bow brightens the level-matched harmonics");
      setControl(plugin, "osc_1_string_bow_speed", 0.25f);
      const auto eased = render(plugin, kRate, {});
      close(upperBalance(eased), slow_balance, "easing the same stroke restores its colour", 2.0);
    }
    return finish("oscillator");
  }

  // String mode: the string rings past Env 1 and a note-off damps it, then the
  // voice ends. Envelope 1 mode: Env 1's release ends the note.
  int envelope() {
    const int off = kRate / 2;
    {
      SynthPlugin plugin;
      preparePlayback(plugin);
      expect(control(plugin, "osc_1_string_amp_env") == 0.0f, "String mode is the default");
      setControl(plugin, "osc_1_string_release", 0.6f);
      const auto audio = render(plugin, 3 * kRate, { { 0, juce::MidiMessage::noteOn(1, 48, 0.8f) },
                                                     { off, juce::MidiMessage::noteOff(1, 48) } });
      expect(rms(audio, off + kRate / 500, off + kRate / 100) > 0.1 * rms(audio, off - kRate / 50, off),
             "in String mode the string, not Env 1, ends the note");
      expect(rms(audio, off + 2 * kRate, off + 5 * kRate / 2) < 1.0e-4, "the damped string falls silent");
      expect(plugin.getEngine()->getNumActiveVoices() == 0, "the voice ends once the string is silent");
    }
    {
      SynthPlugin plugin;
      preparePlayback(plugin);
      setControl(plugin, "osc_1_string_amp_env", 1.0f);
      setControl(plugin, "osc_1_string_release", 0.0f);
      const auto audio = render(plugin, kRate, { { 0, juce::MidiMessage::noteOn(1, 48, 0.8f) },
                                                 { off, juce::MidiMessage::noteOff(1, 48) } });
      expect(rms(audio, 0, off) > 1.0e-3, "Envelope 1 mode sounds");
      expect(rms(audio, off + kRate / 100, off + kRate / 50) < 0.02 * rms(audio, off - kRate / 50, off),
             "in Envelope 1 mode Env 1's release ends the note");
    }
    {
      SynthPlugin plugin;
      preparePlayback(plugin);
      setControl(plugin, "osc_1_string_excitation", static_cast<float>(kBow));
      const auto audio = render(plugin, 2 * kRate, { { 0, juce::MidiMessage::noteOn(1, 55, 0.8f) },
                                                     { kRate, juce::MidiMessage::noteOff(1, 55) } });
      expect(rms(audio, 3 * kRate / 4, kRate) > 0.5 * rms(audio, kRate / 2, 3 * kRate / 4),
             "a held bow sustains");
      expect(rms(audio, 3 * kRate / 2, 2 * kRate) < 0.05 * rms(audio, kRate / 2, kRate), "a lifted bow dies away");
    }
    {
      SynthPlugin plugin;
      preparePlayback(plugin);
      setControl(plugin, "osc_1_string_excitation", static_cast<float>(kBow));
      const int on = 39;
      const int lift = 24173;
      const auto audio = render(plugin, kRate, { { on, juce::MidiMessage::noteOn(1, 24, 0.7f) },
                                                 { lift, juce::MidiMessage::noteOff(1, 24) } });
      const double held = largestStep(audio, 16000, 23000);
      expect(largestStep(audio, on, on + 1450) < held && largestStep(audio, lift, lift + 2400) < 1.6 * held,
             "a bass stroke engages and lifts smoothly through the plugin at sub-block MIDI offsets");
    }
    return finish("envelope");
  }

  // The controls exist on every slot under a new host version and, with the
  // body, survive the host's state.
  int parameters() {
    const char* suffixes[] = { "excitation", "amp_env", "decay", "damping", "brightness", "velocity_brightness",
                               "position", "stiffness", "detune", "noise", "pressure", "bow_speed", "release", "body_mix",
                               "fretboard", "hammer_reach", "repeat", "restrike_damping", "transpose", "tune",
                               "impulse_shape", "impulse_width_mode", "impulse_width", "impulse_width_period",
                               "impulse_skew", "impulse_polarity", "impulse_repeat_mode", "impulse_ratio",
                               "impulse_rate", "impulse_attack", "impulse_decay", "impulse_sustain",
                               "impulse_release", "clock", "clock_level", "clock_density", "clock_jitter",
                               "clock_variation", "clock_polarity", "clock_grain", "clock_tone", "clock_position",
                               "clock_body", "clock_attack", "clock_decay", "clock_sustain", "clock_release" };
    juce::MemoryBlock state;
    std::vector<float> body(4000);
    for (size_t i = 0; i < body.size(); ++i)
      body[i] = static_cast<float>(std::exp(-0.002 * i) * std::sin(0.05 * i));
    {
      SynthPlugin plugin;
      preparePlayback(plugin);
      for (int slot = 1; slot <= vital::kNumOscillators; ++slot) {
        for (const char* suffix : suffixes) {
          const std::string name = "osc_" + std::to_string(slot) + "_string_" + suffix;
          expect(plugin.getControls().count(name) == 1, "control exists: " + name);
          expect(vital::Parameters::getDetails(name).version_added == 0x020132, "new host version: " + name);
        }
      }
      expect(strings::kOscillatorTypeNames[vital::source_types::kString] == "String", "the type is named");
      close(std::exp2(control(plugin, "osc_2_string_decay")), 3.0, "decay defaults to 3 seconds", 1.0e-3);
      setControl(plugin, "osc_1_string_excitation", static_cast<float>(kHammer));
      setControl(plugin, "osc_1_string_detune", 7.0f);
      setControl(plugin, "osc_1_string_position", 0.3f);
      setControl(plugin, "osc_1_string_bow_speed", 0.72f);
      setControl(plugin, "osc_1_string_clock_density", 8.0f);
      setControl(plugin, "osc_1_string_impulse_shape", static_cast<float>(kSinc));
      expect(plugin.setStringBody(0, body, 44100.0, "Test body"), "a body loads");
      expect(plugin.hasStringBody(0) && plugin.stringBodyName(0) == "Test body", "the slot has the body");
      plugin.getStateInformation(state);
    }
    {
      SynthPlugin plugin;
      preparePlayback(plugin);
      plugin.setStateInformation(state.getData(), static_cast<int>(state.getSize()));
      plugin.checkOversampling();
      expect(plugin.getEngine()->getSourceSlot(0)->activeType() == vital::source_types::kString,
             "the restored slot runs String");
      expect(control(plugin, "osc_1_string_excitation") == kHammer, "the excitation is restored");
      close(control(plugin, "osc_1_string_detune"), 7.0, "detune is restored", 1.0e-6);
      close(control(plugin, "osc_1_string_position"), 0.3, "position is restored", 1.0e-6);
      close(control(plugin, "osc_1_string_bow_speed"), 0.72, "bow speed is restored", 1.0e-6);
      close(control(plugin, "osc_1_string_clock_density"), 8.0, "clock density is restored", 1.0e-6);
      expect(control(plugin, "osc_1_string_impulse_shape") == kSinc, "the impulse shape is restored");
      expect(plugin.hasStringBody(0) && plugin.stringBodyName(0) == "Test body", "the body is restored");
      const auto audio = render(plugin, kRate / 4, { { 0, juce::MidiMessage::noteOn(1, 60, 1.0f) } });
      expect(finite(audio) && rms(audio, 0, kRate / 4) > 1.0e-3, "the restored patch plays");

      plugin.clearStringBody(0);
      juce::MemoryBlock cleared;
      plugin.getStateInformation(cleared);
      SynthPlugin other;
      preparePlayback(other);
      expect(other.setStringBody(0, body, 44100.0, "Stale"), "a second plugin takes a body");
      other.setStateInformation(cleared.getData(), static_cast<int>(cleared.getSize()));
      expect(!other.hasStringBody(0), "a state without a body clears the slot's body");
    }
    {
      SynthPlugin plugin;
      preparePlayback(plugin);
      expect(!plugin.setStringBody(0, std::vector<float>(100, 0.0f), 44100.0, "Silent"), "a silent body is refused");
      expect(!plugin.hasStringBody(0), "the refused body leaves the slot bare");
    }
    return finish("parameters");
  }

  // A fretboard slot plays the keys on its strings: a legato step is one voice
  // that moves, a chord one voice per string, and the keys start no voices of
  // their own while no other slot plays them.
  int fretboardEngine() {
    const double a3 = midiToHz(57), b3 = midiToHz(59);
    {
      using M = juce::MidiMessage;
      SynthPlugin plugin;
      preparePlayback(plugin);
      setControl(plugin, "osc_1_string_excitation", static_cast<float>(kBow));
      setControl(plugin, "osc_1_string_fretboard", 1.0f);
      setControl(plugin, "osc_1_string_hammer_reach", 0.0f);
      render(plugin, 2 * kRate, { { 0, M::noteOn(1, 45, 0.8f) }, { 0, M::noteOff(1, 45) } });
      expect(plugin.getEngine()->getNumActiveVoices() == 0, "same-sample fretboard tap releases");
      render(plugin, 2 * kRate, { { 0, M::noteOn(1, 45, 0.8f) }, { 4800, M::noteOn(1, 53, 0.8f) },
                                  { 9600, M::noteOn(1, 45, 0.8f) }, { 14400, M::noteOff(1, 45) },
                                  { 19200, M::noteOff(1, 53) } });
      expect(plugin.getEngine()->getNumActiveVoices() == 0, "reassigned pitch releases both strings");
      setControl(plugin, "osc_1_key_zone_end", 55.0f);
      setControl(plugin, "osc_1_velocity_zone_start", 0.5f);
      const auto excluded = render(plugin, kRate / 4, { { 0, M::noteOn(1, 64, 0.8f) },
                                                        { 10, M::noteOn(1, 45, 0.25f) } });
      expect(peak(excluded) < 1.0e-6 && plugin.getEngine()->getNumActiveVoices() == 0,
             "fretboard rejects keys and velocities outside the slot zone");
      const auto included = render(plugin, kRate / 4, { { 0, M::noteOn(1, 45, 0.8f) } });
      expect(peak(included) > 0.01, "an in-zone fretboard press sounds");
      setControl(plugin, "osc_1_key_zone_end", 40.0f);
      render(plugin, 2 * kRate, { { 0, M::noteOff(1, 45) } });
      expect(plugin.getEngine()->getNumActiveVoices() == 0, "zone edits preserve the note-off for a held string");
    }
    {
      SynthPlugin plugin;
      preparePlayback(plugin);
      setControl(plugin, "osc_1_string_excitation", static_cast<float>(kBow));
      setControl(plugin, "osc_1_string_fretboard", 20.0f);  // Cello, C G D A
      setControl(plugin, "osc_1_string_bow_speed", 0.83f);
      setControl(plugin, "osc_1_string_noise", 0.15f);
      setControl(plugin, "osc_1_string_position", 0.16f);
      const int finger_down = 24149, finger_up = 41627;
      const auto audio = render(plugin, kRate * 2, { { 0, juce::MidiMessage::noteOn(1, 36, 0.7f) },
                                                     { finger_down, juce::MidiMessage::noteOn(1, 41, 0.85f) },
                                                     { finger_up, juce::MidiMessage::noteOff(1, 41) } });
      expect(plugin.getEngine()->getNumActiveVoices() == 1, "cello slurs stay on the held C string");
      // A kink circulating around the guide makes the first four cycles
      // disagree even if a pitch tracker reports the correct settled note.
      auto check_slur = [&](int event, int note) {
        const double period = kRate / midiToHz(note);
        const int whole = static_cast<int>(period);
        const double fraction = period - whole;
        double error = 0.0, signal = 0.0;
        for (int i = event + kBlock; i < event + kBlock + 4 * whole; ++i) {
          const double next = audio[i + whole] + fraction * (audio[i + whole + 1] - audio[i + whole]);
          const double difference = audio[i] - next;
          error += difference * difference;
          signal += double(audio[i]) * audio[i];
        }
        expect(signal > 1.0e-4 && error < 0.012 * signal, "low cello slur settles cleanly on MIDI " +
               std::to_string(note) + ", cycle residual " + std::to_string(db(std::sqrt(error / signal))) + " dB");
      };
      check_slur(finger_down, 41);
      check_slur(finger_up, 36);
    }
    {
      SynthPlugin plugin;
      preparePlayback(plugin);
      setControl(plugin, "osc_1_string_fretboard", 1.0f);
      const auto audio = render(plugin, kRate, { { 0, juce::MidiMessage::noteOn(1, 57, 0.8f) },
                                                 { kRate / 2, juce::MidiMessage::noteOn(1, 59, 0.8f) } });
      expect(plugin.getEngine()->getNumActiveVoices() == 1, "a hammer-on continues the string's voice (" +
             std::to_string(plugin.getEngine()->getNumActiveVoices()) + " voices)");
      close(pitch(audio, kRate / 10, kRate / 2 - kRate / 20, kRate, a3 / 1.3, a3 * 1.3) / a3, 1.0, "A3 first", 0.004);
      close(pitch(audio, kRate / 2 + kRate / 20, kRate, kRate, b3 / 1.3, b3 * 1.3) / b3, 1.0, "then B3", 0.004);
      expect(rms(audio, kRate / 2 + kRate / 20, kRate) > 1.0e-3, "the hammered note sounds");

      const auto pulled = render(plugin, kRate / 2, { { 0, juce::MidiMessage::noteOff(1, 59) } });
      close(pitch(pulled, kRate / 20, kRate / 2, kRate, a3 / 1.3, a3 * 1.3) / a3, 1.0,
            "releasing B3 pulls off to the held A3", 0.004);
      expect(plugin.getEngine()->getNumActiveVoices() == 1, "the pull-off stays on the voice");
    }
    {
      SynthPlugin plugin;
      preparePlayback(plugin);
      setControl(plugin, "osc_1_string_fretboard", 1.0f);
      render(plugin, kRate / 4, { { 0, juce::MidiMessage::noteOn(1, 48, 0.8f) },
                                  { 0, juce::MidiMessage::noteOn(1, 52, 0.8f) },
                                  { 0, juce::MidiMessage::noteOn(1, 55, 0.8f) } });
      expect(plugin.getEngine()->getNumActiveVoices() == 3, "a chord takes a voice per string (" +
             std::to_string(plugin.getEngine()->getNumActiveVoices()) + " voices)");
    }
    {
      // Without the fretboard, legato keys are separate plucks on separate voices.
      SynthPlugin plugin;
      preparePlayback(plugin);
      render(plugin, kRate, { { 0, juce::MidiMessage::noteOn(1, 57, 0.8f) },
                              { kRate / 2, juce::MidiMessage::noteOn(1, 59, 0.8f) } });
      expect(plugin.getEngine()->getNumActiveVoices() == 2, "with the fretboard off every key has its voice");
    }
    return finish("fretboard engine");
  }

  // ---- Editor -----------------------------------------------------------------

  Component* findTitled(Component& parent, const std::function<bool(const String&)>& match) {
    if (match(parent.getTitle()))
      return &parent;
    for (auto* child : parent.getChildren()) {
      if (auto* found = findTitled(*child, match))
        return found;
    }
    return nullptr;
  }

  Component* titledExactly(Component& parent, const String& title) {
    return findTitled(parent, [&title](const String& text) { return text == title; });
  }

  Component* titledStarting(Component& parent, const String& start) {
    return findTitled(parent, [&start](const String& text) { return text.startsWith(start); });
  }

  Component* sectionNamed(Component& parent, const String& name) {
    if (parent.getProperties()["SectionName"].toString() == name)
      return &parent;
    for (auto* child : parent.getChildren()) {
      if (auto* found = sectionNamed(*child, name))
        return found;
    }
    return nullptr;
  }

  void pump(int milliseconds) {
    juce::MessageManager::getInstance()->runDispatchLoopUntil(milliseconds);
  }

  int editorTest() {
    SynthPlugin synth;
    synth.parameterChanged("osc_1_type", static_cast<float>(vital::source_types::kString));
    SynthEditor editor(synth);
    editor.updateFullGui();
    pump(200);

    auto* section = sectionNamed(editor, "Oscillator 1");
    expect(section != nullptr, "Oscillator 1 section exists");
    if (section != nullptr) {
      expect(titledExactly(*section, "String controls") != nullptr, "a String controls group");
      for (const char* title : { "1 String Excitation", "1 String Decay", "1 String Damping", "1 String Brightness",
                                 "1 String Position", "1 String Stiffness", "1 String Detune", "1 String Noise",
                                 "1 String Release Damping", "1 String Amplitude Envelope" }) {
        auto* row = titledExactly(*section, title);
        expect(row != nullptr && row->getDescription().isNotEmpty(), std::string("a described row: ") + title);
      }
      expect(titledExactly(*section, "1 String Bow Pressure") == nullptr, "a pluck has no bow pressure");
      expect(titledExactly(*section, "1 String Bow Speed") == nullptr, "a pluck has no bow speed");
      auto* fretboard = titledExactly(*section, "1 String Fretboard");
      expect(fretboard != nullptr && fretboard->getDescription().contains("hammer-on"), "a described fretboard row");
      expect(titledExactly(*section, "1 String Hammer-on Reach") == nullptr, "no reach while the fretboard is off");
      auto* body = titledExactly(*section, "Body");
      expect(body != nullptr, "a Body group");
      if (body != nullptr) {
        expect(titledExactly(*body, "Load body impulse response file") != nullptr, "a load body button");
        expect(titledStarting(*body, "Browse body impulse responses, current: none") != nullptr,
               "the browse button names no body");
        expect(titledExactly(*body, "1 String Body Mix") != nullptr, "the body mix sits in the Body group");
      }
    }

    std::vector<float> response(3000);
    for (size_t i = 0; i < response.size(); ++i)
      response[i] = static_cast<float>(std::exp(-0.003 * i) * std::sin(0.07 * i));
    synth.setStringBody(0, response, 48000.0, "Box");
    pump(300);
    section = sectionNamed(editor, "Oscillator 1");
    expect(section != nullptr && titledExactly(*section, "Browse body impulse responses, current: Box") != nullptr,
           "the browse button follows the loaded body");

    synth.valueChanged("osc_1_string_fretboard", 1.0f);
    editor.updateFullGui();
    pump(300);
    section = sectionNamed(editor, "Oscillator 1");
    expect(section != nullptr && titledExactly(*section, "1 String Hammer-on Reach") != nullptr,
           "a fretboard shows its hammer-on reach");

    synth.valueChanged("osc_1_string_excitation", static_cast<float>(kBow));
    editor.updateFullGui();
    pump(300);
    section = sectionNamed(editor, "Oscillator 1");
    if (section != nullptr) {
      expect(titledExactly(*section, "1 String Bow Pressure") != nullptr, "a bow has its pressure");
      expect(titledExactly(*section, "1 String Bow Speed") != nullptr, "a bow has its speed");
      expect(titledExactly(*section, "1 String Brightness") == nullptr &&
             titledExactly(*section, "Body") == nullptr, "a bow has no brightness or body");
      expect(titledExactly(*section, "Impulse") == nullptr && titledExactly(*section, "Clock noise") == nullptr,
             "a bow has no custom groups");
    }

    synth.valueChanged("osc_1_string_excitation", static_cast<float>(kCustom));
    editor.updateFullGui();
    pump(300);
    section = sectionNamed(editor, "Oscillator 1");
    if (section != nullptr) {
      auto* impulse = titledExactly(*section, "Impulse");
      auto* clock = titledExactly(*section, "Clock noise");
      expect(impulse != nullptr && clock != nullptr, "Custom has Impulse and Clock noise groups");
      expect(titledExactly(*section, "Body") != nullptr, "Custom has a body");
      if (impulse != nullptr) {
        for (const char* title : { "1 String Impulse Shape", "1 String Impulse Polarity", "1 String Impulse Width Mode",
                                   "1 String Impulse Width", "1 String Impulse Skew", "1 String Impulse Repeat Mode",
                                   "1 String Impulse Repeat Ratio", "1 String Impulse Attack",
                                   "1 String Impulse Decay", "1 String Impulse Sustain",
                                   "1 String Impulse Release" }) {
          auto* row = titledExactly(*impulse, title);
          expect(row != nullptr && row->getDescription().isNotEmpty(), std::string("a described impulse row: ") + title);
        }
        expect(titledExactly(*impulse, "1 String Impulse Period Width") == nullptr, "milliseconds hide the period width");
        expect(titledExactly(*impulse, "1 String Impulse Repeat Rate") == nullptr, "a note ratio hides the rate");
      }
      if (clock != nullptr) {
        expect(titledExactly(*clock, "1 String Clock Noise") != nullptr, "the clock switch");
        expect(titledExactly(*clock, "1 String Clock Density") == nullptr, "the clock's rows wait for the switch");
      }
      expect(titledExactly(*section, "1 String Bow Pressure") == nullptr, "Custom has no bow pressure");
    }

    // The editor's timer rebuilds the rows each choice picks, with no full update.
    synth.valueChanged("osc_1_string_clock", 1.0f);
    synth.valueChanged("osc_1_string_impulse_width_mode", static_cast<float>(kWidthPeriod));
    synth.valueChanged("osc_1_string_impulse_repeat_mode", static_cast<float>(kRepeatHertz));
    pump(500);
    section = sectionNamed(editor, "Oscillator 1");
    auto* clock = section != nullptr ? titledExactly(*section, "Clock noise") : nullptr;
    auto* impulse = section != nullptr ? titledExactly(*section, "Impulse") : nullptr;
    if (clock != nullptr) {
      for (const char* title : { "1 String Clock Level", "1 String Clock Density", "1 String Clock Jitter",
                                 "1 String Clock Level Variation", "1 String Clock Polarity", "1 String Clock Grain",
                                 "1 String Clock Tone", "1 String Clock Position", "1 String Clock Through Body",
                                 "1 String Clock Attack", "1 String Clock Decay", "1 String Clock Sustain",
                                 "1 String Clock Release" }) {
        auto* row = titledExactly(*clock, title);
        expect(row != nullptr && row->getDescription().isNotEmpty(), std::string("a described clock row: ") + title);
      }
    }
    expect(impulse != nullptr && titledExactly(*impulse, "1 String Impulse Period Width") != nullptr &&
           titledExactly(*impulse, "1 String Impulse Width") == nullptr, "Period shows the period width");
    expect(impulse != nullptr && titledExactly(*impulse, "1 String Impulse Repeat Rate") != nullptr &&
           titledExactly(*impulse, "1 String Impulse Repeat Ratio") == nullptr, "Hertz shows the repeat rate");
    return finish("editor");
  }
  // Repeated notes: a key played again while its note rings under the pedal
  // or in its release stacks a new string by default, and with Restrike
  // strikes the ringing string again on its voice.
  int restrike() {
    // Restrike damping: a silent strike on a ringing string leaves the ringing
    // a quarter as loud and duller at 100%, untouched at 0%; a fresh string
    // ignores it.
    for (int excitation : { kPluck, kPick, kHammer, kCustom }) {
      const std::string name = kExcitationNames[excitation];
      const double hz = midiToHz(57);
      auto ring = [&](double contact, bool ringing, double velocity) {
        Voice voice;
        voice.prepare(48000.0);
        Controls controls;
        controls.note = 57.0;
        controls.decay = 4.0;
        Strike strike;
        strike.excitation = excitation;
        std::vector<float> left(9600), right(9600);
        if (ringing) {
          voice.strike(strike, controls);
          voice.render(controls, 57.0, nullptr, left.data(), right.data(), 9600);
        }
        // A dark, near silent second strike, so the highs measured are the ringing's.
        strike.velocity = velocity;
        strike.brightness = 0.0;
        strike.velocity_brightness = 0.0;
        strike.width_seconds = 0.02;
        strike.contact_damping = contact;
        voice.strike(strike, controls);
        voice.render(controls, 57.0, nullptr, left.data(), right.data(), 9600);
        return left;
      };
      // The string is linear: take away what the second strike adds on its own
      // and what is left is the old ringing.
      const auto added = ring(0.0, false, 0.0);
      auto ringing = [&](double contact) {
        auto audio = ring(contact, true, 0.0);
        for (size_t i = 0; i < audio.size(); ++i)
          audio[i] -= added[i];
        return audio;
      };
      const auto open = ringing(0.0), damped = ringing(1.0);
      const double level = rms(damped, 2400, 9600) / rms(open, 2400, 9600);
      expect(level > 0.15 && level < 0.4, name + ": full restrike damping leaves about a quarter of the ringing (" +
             std::to_string(level) + ")");
      // Harmonics 3 and 4, clear of the pluck position's notch near the 5.5th.
      auto brightness = [hz](const std::vector<float>& audio) {
        return (toneAmplitude(audio, 2400, 9600, 48000.0, 3.0 * hz) +
                toneAmplitude(audio, 2400, 9600, 48000.0, 4.0 * hz)) /
               toneAmplitude(audio, 2400, 9600, 48000.0, hz);
      };
      expect(brightness(damped) < 0.9 * brightness(open), name + ": restrike damping dulls the ringing (" +
             std::to_string(brightness(damped)) + " against " + std::to_string(brightness(open)) + ")");
      const auto fresh_open = ring(0.0, false, 0.8), fresh_damped = ring(1.0, false, 0.8);
      expect(fresh_open == fresh_damped, name + ": a fresh strike ignores restrike damping");
    }

    using M = juce::MidiMessage;
    auto voices = [](SynthPlugin& plugin) { return plugin.getEngine()->getNumActiveVoices(); };
    const std::vector<MidiEvent> pedalled = {
      { 0, M::controllerEvent(1, 64, 127) },
      { 0, M::noteOn(1, 60, 0.8f) }, { 2400, M::noteOff(1, 60) },
      { 4800, M::noteOn(1, 60, 0.8f) }, { 7200, M::noteOff(1, 60) },
      { 9600, M::noteOn(1, 60, 0.8f) }, { 12000, M::noteOff(1, 60) } };
    {
      SynthPlugin plugin;
      preparePlayback(plugin);
      setControl(plugin, "osc_1_string_decay", 3.0f);
      render(plugin, kRate / 2, pedalled);
      expect(voices(plugin) == 3, "New string stacks repeated notes under the pedal (" +
             std::to_string(voices(plugin)) + " voices)");
    }
    for (int excitation = 0; excitation < kNumExcitations; ++excitation) {
      SynthPlugin plugin;
      preparePlayback(plugin);
      setControl(plugin, "osc_1_string_excitation", static_cast<float>(excitation));
      setControl(plugin, "osc_1_string_decay", 3.0f);
      setControl(plugin, "osc_1_string_repeat", 1.0f);
      const auto audio = render(plugin, kRate / 2, pedalled);
      const std::string name = "excitation " + std::to_string(excitation);
      expect(voices(plugin) == 1, "Restrike keeps repeated notes on one voice under the pedal, " + name + " (" +
             std::to_string(voices(plugin)) + " voices)");
      expect(rms(audio, 9600, 9600 + 2400) > 1.0e-3 && rms(audio, 9600, 9600 + 2400) < 0.7,
             "the restruck string sounds and stays in range, " + name);
      close(pitch(audio, 9600 + kRate / 20, kRate / 2, kRate, midiToHz(60) / 1.3, midiToHz(60) * 1.3) /
            midiToHz(60), 1.0, "the restruck string keeps its pitch, " + name, 0.006);

      render(plugin, kRate / 4, { { 0, M::noteOn(1, 64, 0.8f) } });
      expect(voices(plugin) == 2, "another key still sounds its own string, " + name);
      render(plugin, kRate / 4, { { 0, M::controllerEvent(1, 64, 0) }, { 0, M::noteOff(1, 64) } });
    }
    {
      // Without the pedal: a released string still ringing is struck again.
      SynthPlugin plugin;
      preparePlayback(plugin);
      setControl(plugin, "osc_1_string_decay", 3.0f);
      setControl(plugin, "osc_1_string_release", 0.0f);
      setControl(plugin, "osc_1_string_repeat", 1.0f);
      render(plugin, kRate / 2, { { 0, M::noteOn(1, 48, 0.8f) }, { 2400, M::noteOff(1, 48) },
                                  { 4800, M::noteOn(1, 48, 0.8f) }, { 7200, M::noteOff(1, 48) } });
      expect(voices(plugin) == 1, "Restrike strikes a released, ringing string again (" +
             std::to_string(voices(plugin)) + " voices)");
    }
    {
      // Off, the slot leaves the keys' voices alone.
      SynthPlugin plugin;
      preparePlayback(plugin);
      setControl(plugin, "osc_1_string_decay", 3.0f);
      setControl(plugin, "osc_1_string_repeat", 1.0f);
      setControl(plugin, "osc_1_on", 0.0f);
      render(plugin, kRate / 2, pedalled);
      expect(voices(plugin) != 1, "a slot that is off does not restrike");
    }
    return finish("restrike");
  }
} // namespace

int main(int argc, char** argv) {
  juce::ScopedJuceInitialiser_GUI juce;
  const juce::String flag = argc > 1 ? juce::String(argv[1]) : juce::String();
  if (flag == "--tuning")
    return tuning();
  if (flag == "--decay")
    return decay();
  if (flag == "--excitations")
    return excitations();
  if (flag == "--strings")
    return secondString();
  if (flag == "--body")
    return body();
  if (flag == "--oscillator")
    return oscillator();
  if (flag == "--envelope")
    return envelope();
  if (flag == "--parameters")
    return parameters();
  if (flag == "--fretboard")
    return fretboard();
  if (flag == "--legato")
    return legatoNotes();
  if (flag == "--fretboard-engine")
    return fretboardEngine();
  if (flag == "--editor")
    return editorTest();
  if (flag == "--custom")
    return custom();
  if (flag == "--restrike")
    return restrike();
  std::cerr << "usage: AtlasStringTests --tuning | --decay | --excitations | --strings | --body | --oscillator | "
               "--envelope | --parameters | --fretboard | --legato | --fretboard-engine | --editor | --custom | "
               "--restrike\n";
  return 2;
}
