// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "zeroed_buffer.h"

#include <array>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

// The String oscillator: an extended Karplus-Strong string (Jaffe and Smith,
// "Extensions of the Karplus-Strong Plucked-String Algorithm", CMJ 1983) with
// a bowed waveguide (Smith's bowed string as in the STK's Bowed class), written
// for Atlas. README.atlas.md next to this file describes the model.
namespace atlas::string_synth {
  enum Excitation { kPluck, kPick, kHammer, kBow, kCustom, kNumExcitations };

  // Custom: the shape of the impulse that strikes the string (string_impulse_shape).
  enum ImpulseShape {
    kHalfSine, kRaisedCosine, kGaussian, kTriangle, kRampUp, kRampDown, kRectangle, kExponential, kDirac,
    kSinc, kNoiseBurst, kNumImpulseShapes
  };
  // Its width in milliseconds or as a share of the note's period.
  enum ImpulseWidthMode { kWidthMilliseconds, kWidthPeriod, kNumImpulseWidthModes };
  // Unipolar plays the shape once; bipolar plays it, then its negative, in the same width.
  enum ImpulsePolarity { kUnipolar, kBipolar, kNumImpulsePolarities };
  // How fast the impulse repeats while its envelope is up: a ratio of the note's frequency, or hertz.
  enum ImpulseRepeatMode { kRepeatRatio, kRepeatHertz, kNumImpulseRepeatModes };
  // The clock noise's impulses: each of either sign, or all positive.
  enum ClockPolarity { kClockRandom, kClockPositive, kNumClockPolarities };

  // An attack, decay, sustain and release envelope, in seconds, sustain 0 .. 1.
  struct Adsr {
    double attack = 0.0;
    double decay = 0.0;
    double sustain = 0.0;
    double release = 0.0;
  };

  // A body impulse response prepared for the string: mono, leading silence
  // and the inaudible tail trimmed, faded out and scaled to unit energy, so a
  // body neither louder nor quieter than an impulse excites the string.
  struct Body {
    // Bins of the power spectrum, from DC to half the body's rate.
    static constexpr int kSpectrumSize = 1024;
    std::string name;
    double sample_rate = 0.0;
    std::vector<float> samples;
    // The caller checks position < samples.size(). Interpolate to silence at the end.
    double sampleAt(double position) const {
      const size_t index = static_cast<size_t>(position);
      const double next = index + 1 < samples.size() ? samples[index + 1] : 0.0;
      return samples[index] + (position - index) * (next - samples[index]);
    }
    // The energy in each bin, kSpectrumSize / 2 + 1 of them, summing to 1: a
    // strike weights it by its own filters to set the body's level.
    std::vector<double> spectrum;
  };

  // The most a body may hold, in seconds at its own rate.
  constexpr double kMaxBodySeconds = 5.0;

  // Mixes `left` and `right` (null for mono) to mono, trims the silence at
  // both ends and caps the length: the impulse response a preset stores,
  // peak-normalized. Empty when nothing is audible.
  std::vector<float> trimBody(const float* left, const float* right, int length, double sample_rate);
  // The body the voices read, from trimmed samples. Null when they are silent.
  std::shared_ptr<const Body> prepareBody(const std::vector<float>& trimmed, double sample_rate, std::string name);

  // Controls a voice reads every few samples.
  struct Controls {
    double note = 60.0;         // MIDI note, fractional
    double decay = 3.0;         // seconds to -60 dB at the fundamental
    double damping = 0.5;       // 0 every partial decays alike .. 1 the highs die at once
    double stiffness = 0.0;     // 0 .. 1, inharmonic stretch of the partials
    double detune = 0.0;        // cents of the second string; 0 plays one string
    double position = 0.18;     // where the string is plucked, struck or bowed, 0.02 .. 0.5 of its length
    double pressure = 0.5;      // bow pressure, 0 .. 1
    double bow_speed = 0.5;     // continuous speed trim; 0.5 follows the strike velocity
    double noise = 0.5;         // rosin noise while bowing, 0 .. 1
    double body_mix = 1.0;      // 0 the bare excitation .. 1 the body's response
    double release = 0.5;       // how hard a note-off damps the string, 0 .. 1

    // Custom: how fast the impulse repeats, and the level of each repeat.
    int repeat_mode = kRepeatRatio;
    double repeat_ratio = 1.0;        // times the note's frequency
    double repeat_hz = 8.0;
    Adsr impulse_envelope;
    // Custom: the clock noise, a stream of single-sample impulses.
    bool clock = false;
    double clock_level = 0.5;         // 0 .. 1, against the impulse
    double clock_density = 50.0;      // impulses a second
    double clock_jitter = 0.3;        // 0 a steady clock .. 1 random (Poisson) timing
    double clock_variation = 0.25;    // 0 every impulse alike .. 1 random levels
    int clock_polarity = kClockRandom;
    double clock_grain = 0.0;         // seconds of softening on each impulse; 0 a single sample
    double clock_tone = 3000.0;       // the band-pass centre, Hz
    double clock_position = 0.1;      // where the impulses strike, as `position`
    bool clock_body = true;           // the impulses play the loaded body, by Body mix
    Adsr clock_envelope { 0.0, 0.0, 1.0, 0.09 };
  };

  // What a note-on reads.
  struct Strike {
    int excitation = kPluck;
    double velocity = 0.8;              // 0 .. 1
    double brightness = 0.6;            // 0 .. 1
    double velocity_brightness = 0.5;   // 0 .. 1
    double noise = 0.5;                 // 0 .. 1
    uint32_t seed = 1;
    // 0 .. 1: on a string still sounding, how much the pick, finger or hammer
    // damps and dulls the ringing while it touches the string (Restrike damping).
    double contact_damping = 0.0;
    // Custom: the impulse, built at each note-on.
    int impulse_shape = kHalfSine;
    int width_mode = kWidthMilliseconds;
    double width_seconds = 0.0015;
    double width_periods = 0.25;        // 0.01 .. 1 of the period
    double skew = 0.5;                  // where the peak falls, 0 .. 1 of the width
    int polarity = kUnipolar;
  };

  class Voice {
    public:
      // Delay memory per string and for the pluck-position comb: the lowest
      // note at the highest rate (192 kHz with 2x oversampling) is about 23 Hz.
      static constexpr int kLineSize = 16384;
      static constexpr int kCombSize = 8192;
      static constexpr int kKernelSize = 4096;
      static constexpr int kStep = 16;
      static constexpr double kMinFrequency = 15.0;
      static constexpr double kFadeSeconds = 0.005;
      // Bodies the clock noise plays at once; a new impulse takes the oldest's.
      static constexpr int kClockBodies = 8;

      Voice();
      // A copy is a fresh, silent voice at the same rate: a voice clone.
      Voice(const Voice& other);
      Voice& operator=(const Voice&) = delete;

      void prepare(double sample_rate);
      void clear();
      bool active() const { return active_; }
      bool bowing() const { return active_ && excitation_ == kBow; }

      // A strike on a sounding string adds to what it plays, as a real
      // re-pluck does. `body`, which render then reads from the start, sets
      // how loud the body's part is.
      void strike(const Strike& strike, const Controls& controls, const Body* body = nullptr);
      // A legato note on a sounding string: a hammer-on when `controls.note`
      // is above `from_note`, a pull-off below; a slur for the bow. The
      // string keeps ringing and the finger adds a little. On a silent string,
      // or with another excitation, a strike.
      void legato(const Strike& strike, const Controls& controls, const Body* body, double from_note);
      void noteOff();
      // Fades the voice out over kFadeSeconds, then clears it.
      void kill();

      // Renders `count` samples, the note ramping from `from_note` to
      // `controls.note`. `body` is the body the note started with, or null.
      void render(const Controls& controls, double from_note, const Body* body,
                  float* left, float* right, int count);

      // Read-only inspection for the tests.
      double loopDelay(int string) const { return strings_[string].delay; }
      double lowestFrequency() const;

    private:
      struct Loop {
        float* line = nullptr;
        int write = 0;
        double delay = 2.0;         // current fractional read delay
        double gain = 0.0;          // loss filter: y = gain x + pole y1
        double pole = 0.0;
        double lowpass = 0.0;
        double allpass = 0.0;       // dispersion section coefficient
        int sections = 0;
        // The fingertip after a hammer-on or pull-off: a one-pole low-pass
        // with unit DC gain that fades out, smoothing the kink the new length cuts.
        double finger = 0.0;
        double finger_state = 0.0;
        std::array<double, 4> ap_x {};
        std::array<double, 4> ap_y {};
        // After many successive fingerings the internal wave is rescaled.
        // Convert at most the pages touched by the delay taps and write head.
        static constexpr int kPageSize = 64;
        std::array<double, kLineSize / kPageSize> page_gains {};
        int pending_pages = 0;
        void rebase(double scale);
        void applyPageGain(int index);
        // Low-passes the wave one trip round the loop holds, forwards and
        // backwards so it keeps its phase, blended in by `amount`.
        void smooth(double amount, double pole);
        double advancePlucked(double excitation);
        double read(double delay) const;
        double filter(double x);
        void push(double x) {
          line[write] = static_cast<float>(x);
          write = (write + 1) & (kLineSize - 1);
        }
      };

      // One of the Custom mode's envelopes: linear segments.
      struct Envelope {
        enum Stage { kIdle, kAttack, kDecay, kSustain, kRelease };
        Stage stage = kIdle;
        double value = 0.0;
        // Starts the attack from the current level, so a re-strike does not click.
        void start(const Adsr& adsr);
        // Enters the release; the next sample reads how long it lasts.
        void release();
        double next(const Adsr& adsr, double rate);
        // Still rising, falling or holding above zero.
        bool live() const { return stage != kIdle && (stage != kSustain || value > 0.0); }
        double release_step = 0.0;
      };

      // A clock impulse playing the body.
      struct BodyRead {
        double position = -1.0;   // below 0 while free
        double level = 0.0;
      };

      struct Design {
        double delay;
        double gain;
        double pole;
        double allpass;
        int sections;
        double finger;
      };

      // `finger` is the fingertip low-pass's pole (0 for none).
      Design design(double frequency, const Controls& controls, double damping_scale, double finger = 0.0);
      struct DesignCache {
        std::array<double, 5> parameters {};
        Design result {};
      };
      std::array<DesignCache, 2> designs_;
      double frequencyFor(double note) const;
      double nextRandom();
      void configureRate(double rate);
      void buildKernel(const Strike& strike, double period, double velocity);
      // The Custom impulse, unit energy, at most `most` samples long.
      void buildCustomKernel(const Strike& strike, double period, int most);
      // Samples between the Custom impulse's repeats at `frequency`.
      double repeatInterval(const Controls& controls, double frequency) const;
      // Starts a Custom impulse at `level`, rebuilding it when it holds noise.
      void fireImpulse(double level, double period, int most);
      // The level a drive at `envelope` may add, so a held note settles
      // near a pluck's level whatever its decay.
      double driveLimit(double envelope) const;
      // The clock's filters and level for these controls, recomputed only when they move.
      void updateClock(const Controls& controls, double frequency, const Body* body);
      void designClockFilter(double grain, double tone);
      // The Custom mode's sources for `length` samples, filtered for the loop.
      void customChunk(const Controls& controls, const Body* body, double frequency, int length, double* out);
      // Builds and starts the excitation entering the loop, at `level` times a pluck's.
      void excite(const Strike& strike, const Controls& controls, const Body* body, double frequency, double level);
      void renderPlucked(const Controls& controls, double from_note, const Body* body,
                         float* left, float* right, int count);
      void renderBowed(const Controls& controls, double from_note, float* left, float* right, int count);
      double bowTable(double velocity, double slope) const;

      double rate_ = 44100.0;
      vital::ZeroedBuffer<float> memory_;
      float* comb_ = nullptr;
      float* kernel_ = nullptr;
      std::array<Loop, 2> strings_;

      bool active_ = false;
      int excitation_ = kPluck;
      bool released_ = false;
      bool two_strings_ = false;
      uint32_t random_ = 1;

      // The excitation entering the loop, one-shot modes.
      bool injecting_ = false;
      int kernel_length_ = 0;
      int kernel_position_ = 0;
      // Samples the injection runs on after its source ends, or -1 before.
      int inject_tail_ = -1;
      double body_position_ = 0.0;
      double gain_ = 0.0;
      // Scales of the bare excitation and the body before the low-pass.
      double dry_scale_ = 0.0;
      double body_scale_ = 0.0;
      // Excitation low-pass (a biquad) and pluck-position comb.
      double b0_ = 1.0, b1_ = 0.0, b2_ = 0.0, a1_ = 0.0, a2_ = 0.0;
      double x1_ = 0.0, x2_ = 0.0, y1_ = 0.0, y2_ = 0.0;
      double comb_delay_ = 1.0;
      int comb_write_ = 0;

      // The bow: its speed envelope and the rosin's noise.
      double bow_speed_ = 0.0;
      double speed_trim_ = 1.0;
      double stroke_grain_ = 0.0;
      double catch_depth_ = 0.0;
      double catch_mix_ = 0.0;
      double hand_motion_ = 0.0;
      double contact_tone_ = 0.0;
      double contact_tone2_ = 0.0;
      // Parallel body modes driven by the bridge, followed by radiation roll-off.
      std::array<double, 2> body_band_ {}, body_low_ {}, body_g_ {}, body_normalization_ {};
      double body_output_ = 0.0;
      double body_pole_ = 0.0;
      double bow_envelope_ = 0.0;
      double bow_contact_ = 1.0;
      double bow_target_ = 0.0;
      double bow_attack_ = 0.0;
      double bow_release_ = 0.0;
      double rosin_ = 0.0;

      // Custom: the impulse train and the clock noise.
      Strike custom_strike_;
      Envelope impulse_envelope_;
      Envelope clock_envelope_;
      double velocity_gain_ = 0.0;
      double repeat_phase_ = 0.0;
      double impulse_level_ = 1.0;   // the impulse playing, latched as it starts
      bool first_impulse_ = true;    // the note's first impulse, which shares the body by Body mix
      bool pending_first_ = false;   // an attack holds the first impulse back until it has a level
      double body_level_ = 1.0;      // the first impulse's level, which its body plays at
      bool repeats_ = false;         // the envelope lets the impulse repeat
      // A peak follower on the string, which limits the drive.
      double drive_follow_ = 0.0;
      // The drive's DC blocker.
      double drive_pole_ = 0.0, drive_x1_ = 0.0, drive_y1_ = 0.0;
      double follow_release_ = 0.0;
      float* clock_comb_ = nullptr;
      int clock_comb_write_ = 0;
      double clock_comb_delay_ = 1.0;
      double clock_countdown_ = 0.0;
      double clock_norm_ = 0.0;
      double clock_body_scale_ = 0.0;
      // The clock's grain, two one-poles, and its band-pass.
      double grain_pole_ = 0.0, grain_gain_ = 1.0, grain1_ = 0.0, grain2_ = 0.0;
      double cb0_ = 0.0, cb2_ = 0.0, ca1_ = 0.0, ca2_ = 0.0;
      double cx1_ = 0.0, cx2_ = 0.0, cy1_ = 0.0, cy2_ = 0.0;
      // What the clock's filters were last designed for.
      double clock_grain_ = -1.0, clock_tone_ = -1.0;
      double clock_filter_energy_ = 0.0, clock_peak_limit_ = 1.0;
      const Body* clock_key_body_ = nullptr;
      std::array<BodyRead, kClockBodies> clock_bodies_ {};

      // After a hammer-on or pull-off: samples left of the move to the new
      // length, and the fingertip's damping, 1 as it lands, fading to 0.
      int move_samples_ = 0;
      double finger_ = 0.0;
      // How loud the string nominally rings, on fretboard::strikeLevel's
      // scale, falling by Decay: a finger landing softer damps it more.
      double ring_level_ = 0.0;
      int finger_step_remaining_ = 0;
      double finger_decay_ = 0.0, finger_pole_ = 0.0;

      // Both waveguides and their feedback filters use the same amplitude units.
      double ring_gain_ = 1.0;
      double loss_per_sample_ = 1.0;

      // Output: DC blockers and the silence and kill fades.
      std::array<double, 2> dc_x_ {};
      std::array<double, 2> dc_y_ {};
      int quiet_samples_ = 0;
      int fade_remaining_ = 0;
      int fade_length_ = 1;
  };
} // namespace atlas::string_synth
