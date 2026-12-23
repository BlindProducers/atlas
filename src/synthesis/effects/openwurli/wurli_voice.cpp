// SPDX-License-Identifier: GPL-3.0-or-later
// OpenWurli 0.10.0, voice.rs and reed.rs.
#include "wurli_voice.h"
#include "wurli_strike_cache.h"
#include "wurli_mlp.h"
#include "wurli_math.h"

#include <algorithm>
#include <cmath>

namespace openwurli {
  namespace {
    constexpr uint64_t kRenormInterval = 1024;
    constexpr double kDbPerNeper = 8.686;
    constexpr double kVoiceGate = 1.373707804e-6;
  }

  void ModalReed::init(double fundamental_hz, const ModeArray& mode_ratios, const ModeArray& amplitudes,
                       const ModeArray& decay_rates_db, const ModeArray& phases, double sample_rate) {
    for (int i = 0; i < kNumModes; ++i) {
      Mode& mode = modes_[i];
      const double freq = fundamental_hz * mode_ratios[i];
      const double phase_inc = kTau * freq / sample_rate;
      const double alpha_nepers = decay_rates_db[i] / kDbPerNeper;
      const double decay_per_sample = alpha_nepers / sample_rate;

      math::sinCos(phases[i], mode.s, mode.c);
      math::sinCos(phase_inc, mode.sin_inc, mode.cos_inc);
      mode.amplitude = amplitudes[i];
      mode.decay_mult = std::exp(-decay_per_sample);
      mode.envelope = 1.0;
      mode.damper_rate = 0.0;
      mode.damper_mult = 1.0;
      mode.phase_inc = phase_inc;
    }

    sample_ = 0;
    damper_active_ = false;
    damper_ramp_samples_ = 0.0;
    damper_release_count_ = 0.0;
    damper_ramp_done_ = false;
    drag_k_ = 0.0;
    pitch_ratio_ = 1.0;
  }

  void ModalReed::setAirDrag(const AirDragLaw& law, double scale, double swing_mm, double sample_rate) {
    const double swing = std::abs(modes_[0].amplitude) * std::abs(swing_mm);
    drag_ = &law;
    drag_k_ = law.db_per_mm * scale / kDbPerNeper * swing / sample_rate;
    index_per_env_ = swing / law.step_mm;
  }

  void ModalReed::startDamper(int midi_note, double sample_rate) {
    if (midi_note >= 92)
      return;

    const double base_rate = std::fmax(55.0 * std::exp2((static_cast<double>(midi_note) - 60.0) / 24.0), 0.5);
    for (int m = 0; m < kNumModes; ++m) {
      Mode& mode = modes_[m];
      const double factor = std::fmin(base_rate * math::powi(3.0, m), 2000.0);
      mode.damper_rate = factor / sample_rate;
      mode.damper_mult = std::exp(-mode.damper_rate);
    }

    double ramp_time = 0.008;
    if (midi_note < 48)
      ramp_time = 0.050;
    else if (midi_note < 72)
      ramp_time = 0.025;

    damper_ramp_samples_ = ramp_time * sample_rate;
    damper_active_ = true;
    damper_release_count_ = 0.0;
    damper_ramp_done_ = false;
  }

  void ModalReed::render(double* output, int num_samples) {
    for (int i = 0; i < num_samples; ++i) {
      double sum = 0.0;

      if (damper_active_) {
        damper_release_count_ += 1.0;
        const double t = damper_release_count_;
        const double ramp = damper_ramp_samples_;
        if (!damper_ramp_done_) {
          if (t > ramp) {
            damper_ramp_done_ = true;
          }
          else {
            // During the ramp the felt's contact grows: the instantaneous rate needs an exp.
            for (Mode& mode : modes_) {
              const double inst_rate = mode.damper_rate * t / ramp;
              mode.envelope *= std::exp(-inst_rate);
            }
          }
        }
        if (damper_ramp_done_) {
          for (Mode& mode : modes_)
            mode.envelope *= mode.damper_mult;
        }
      }

      for (Mode& mode : modes_) {
        sum += mode.amplitude * mode.s * mode.envelope;

        const double s_new = mode.s * mode.cos_inc + mode.c * mode.sin_inc;
        const double c_new = mode.c * mode.cos_inc - mode.s * mode.sin_inc;
        mode.s = s_new;
        mode.c = c_new;

        mode.envelope *= mode.decay_mult;
      }

      // Air drag: the decay rate of mode 1 grows with its current amplitude (linearised update).
      if (drag_k_ > 0.0) {
        const double env = modes_[0].envelope;
        const double x = std::fmax(0.0, env * index_per_env_);
        const double* c = drag_->coefficient;
        const int i = static_cast<int>(std::min(x, 64.0));
        const double coefficient = i == 64 ? c[i] : c[i] + (x - i) * (c[i + 1] - c[i]);
        modes_[0].envelope = env * (1.0 - drag_k_ * coefficient * env);
      }

      if ((sample_ & (kRenormInterval - 1)) == 0 && sample_ > 0) {
        for (Mode& mode : modes_) {
          const double r_sq = mode.s * mode.s + mode.c * mode.c;
          const double r_inv = 1.0 / std::sqrt(r_sq);
          mode.s *= r_inv;
          mode.c *= r_inv;
        }
      }

      output[i] += sum;
      sample_ += 1;
    }
  }

  double ModalReed::level(const ModeArray& gains) const {
    double sum = 0.0;
    for (int i = 0; i < kNumModes; ++i)
      sum += gains[i] * std::abs(modes_[i].amplitude * modes_[i].envelope);
    return sum;
  }

  double ModalReed::releaseSeconds(double sample_rate) const {
    return damper_active_ ? damper_release_count_ / sample_rate : 0.0;
  }

  void ModalReed::setPitchRatio(double ratio) {
    if (ratio == pitch_ratio_)
      return;
    pitch_ratio_ = ratio;
    for (Mode& mode : modes_)
      math::sinCos(mode.phase_inc * ratio, mode.sin_inc, mode.cos_inc);
  }

  void Voice::noteOn(int midi_note, double velocity, double sample_rate, bool mlp_enabled,
                     const VoiceSettings& settings, const StrikeCache* cache) {
    midi_note_ = std::clamp(midi_note, kMidiLo, kMidiHi);
    sample_rate_ = sample_rate;
    pitch_ratio_ = 1.0;
    contact_samples_ = 0;
    damper_pending_ = false;
    active_ = striking_ = true;
    const HammerNote& note = hammerNote(midi_note_);
    const double detune = 1.0 + detuneUnit(midi_note_) * (0.00173 * settings.detune_scale);
    fundamental_ = note.f1_hz * detune;
    cached_ = cache && settings.detune_scale == 1.0 && sample_rate == std::floor(sample_rate) ?
                cache->find(static_cast<int>(sample_rate), midi_note_, velocity) : nullptr;
    if (!cached_)
      contact_.init(midi_note_, velocity, detune);
    const double base_decay = fundamentalDecayRate(midi_note_);
    for (int i = 0; i < kNumModes; ++i) {
      ratios_[i] = note.omega[i] / note.omega[0];
      decay_[i] = base_decay * note.decay_multiple[i];
    }
    if (mlp_enabled) {
      const auto correction = MlpCorrections::infer(midi_note_, velocity);
      for (int i = 0; i < MlpCorrections::kNumFreq; ++i) {
        ratios_[i + 1] *= std::exp2(correction.freq_offsets_cents[i] / 1200.0);
        decay_[i + 1] /= correction.decay_offsets[i];
      }
    }
    pickup_.init(sample_rate_, midi_note_, 1.0, settings.c2_to_emitter);
    swing_scale_ = settings.swing_scale;
    drag_scale_ = settings.air_drag_scale;
    // Atlas's voicing controls are offsets around the new fixed anchor.
    const double treble = settings.voicing_slope * std::max(0, midi_note_ - 60);
    const double trim = settings.register_trim ? 0.0 : registerTrimDb(midi_note_) * std::pow(velocity, 1.3);
    gain_ = math::exp10((-34.72 + treble - trim) / 20.0);
  }

  void Voice::startReed(double time) {
    ModeArray amplitudes, phases;
    if (cached_) {
      amplitudes = cached_->amplitudes;
      phases = cached_->phases;
      swing_mm_ = cached_->swing_mm * swing_scale_;
      cached_ = nullptr;
    }
    else
      swing_mm_ = contact_.freeModes(time, amplitudes, phases) * swing_scale_;
    reed_.init(fundamental_, ratios_, amplitudes, decay_, phases, sample_rate_);
    reed_.setPitchRatio(pitch_ratio_);
    reed_.setAirDrag(airDragLaw(midi_note_), drag_scale_, swing_mm_, sample_rate_);
    for (int i = 0; i < kNumModes; ++i)
      gate_gains_[i] = gain_ * std::abs(swing_mm_) * pickup_.gainPerSlope(fundamental_ * ratios_[i]);
    striking_ = false;
    if (damper_pending_)
      reed_.startDamper(midi_note_, sample_rate_);
  }

  void Voice::noteOff() {
    if (striking_)
      damper_pending_ = true;
    else if (active_)
      reed_.startDamper(midi_note_, sample_rate_);
  }

  void Voice::setPitchRatio(double ratio) {
    pitch_ratio_ = ratio;
    if (!striking_)
      reed_.setPitchRatio(ratio);
  }

  void Voice::render(double* output, int num_samples) {
    std::fill_n(output, num_samples, 0.0);
    if (!active_)
      return;
    int start = 0;
    while (striking_ && start < num_samples) {
      const double time = contact_samples_ / sample_rate_;
      if (cached_ ? static_cast<size_t>(contact_samples_) == cached_->samples.size() : contact_.advanceTo(time)) {
        startReed(time);
        break;
      }
      const double displacement = cached_ ? cached_->samples[contact_samples_] : contact_.displacement(time);
      output[start++] = displacement * swing_scale_;
      ++contact_samples_;
    }
    if (!striking_) {
      reed_.render(output + start, num_samples - start);
      for (int i = start; i < num_samples; ++i)
        output[i] *= swing_mm_;
    }
    pickup_.process(output, num_samples);
    for (int i = 0; i < num_samples; ++i)
      output[i] *= gain_;
  }

  bool Voice::isSilent() const {
    if (!active_)
      return true;
    if (striking_)
      return false;
    if (reed_.isDamping() && reed_.releaseSeconds(sample_rate_) > 10.0)
      return true;
    const double level = reed_.level(gate_gains_);
    constexpr ModeArray all { 1, 1, 1, 1, 1, 1, 1 };
    return level * pickup_.restSlope() <= kVoiceGate &&
           level * pickup_.maxSlopeWithin(reed_.level(all) * std::abs(swing_mm_)) <= kVoiceGate;
  }
} // namespace openwurli
