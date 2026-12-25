// SPDX-License-Identifier: GPL-3.0-or-later
// OpenWurli 0.10.0, voice.rs and reed.rs.
#pragma once

#include "wurli_hammer.h"
#include "wurli_pickup.h"
#include <cstdint>

namespace openwurli {
  struct Strike;
  class StrikeCache;

  // reed.rs: seven damped modes, each a quadrature oscillator rotated once per sample and
  // renormalised every 1024 samples. Each mode holds its frequency exactly (no pitch jitter).
  class ModalReed {
    public:
      void init(double fundamental_hz, const ModeArray& mode_ratios, const ModeArray& amplitudes,
                const ModeArray& decay_rates_db, const ModeArray& phases, double sample_rate);
      void setAirDrag(const AirDragLaw& law, double scale, double swing_mm, double sample_rate);
      // The damper felt: rates growing 3x per mode (higher modes die first), ramped in over
      // 50 / 25 / 8 ms by register. The top five keys (MIDI 92 up) have no damper.
      void startDamper(int midi_note, double sample_rate);
      // Adds the reed's displacement to `output`.
      void render(double* output, int num_samples);
      double level(const ModeArray& gains) const;
      bool isDamping() const { return damper_active_; }
      double releaseSeconds(double sample_rate) const;
      // Atlas: every mode's frequency times `ratio`, keeping phases and envelopes.
      void setPitchRatio(double ratio);

    private:
      struct Mode {
        double s;            // quadrature sine state (the output)
        double c;            // quadrature cosine state
        double cos_inc;      // rotation per sample
        double sin_inc;
        double amplitude;
        double decay_mult;   // natural decay per sample
        double envelope;
        double damper_rate;  // nepers per sample, set by the damper
        double damper_mult;  // exp(-damper_rate)
        double phase_inc;    // radians per sample as struck (Atlas: the base for setPitchRatio)
      };

      Mode modes_[kNumModes] = {};
      uint64_t sample_ = 0;
      const AirDragLaw* drag_ = nullptr;
      double index_per_env_ = 0.0;
      bool damper_active_ = false;
      double damper_ramp_samples_ = 0.0;
      double damper_release_count_ = 0.0;
      bool damper_ramp_done_ = false;
      // Air drag per sample per unit of mode-1 envelope; 0 = off.
      double drag_k_ = 0.0;
      double pitch_ratio_ = 1.0;
  };

  class Voice {
    public:
      void noteOn(int midi_note, double velocity, double sample_rate, bool mlp_enabled,
                  const VoiceSettings& settings = VoiceSettings(), const StrikeCache* cache = nullptr);
      void noteOff();
      void render(double* output, int num_samples);
      bool isSilent() const;
      void setPitchRatio(double ratio);
      bool active() const { return active_; }
      void clear() { active_ = false; }

    private:
      void startReed(double time);

      const Strike* cached_ = nullptr;
      Contact contact_;
      ModalReed reed_;
      Pickup pickup_;
      ModeArray ratios_ {}, decay_ {}, gate_gains_ {};
      double gain_ = 0.0, fundamental_ = 0.0, swing_mm_ = 0.0;
      double sample_rate_ = 44100.0, pitch_ratio_ = 1.0, swing_scale_ = 1.0, drag_scale_ = 1.0;
      int midi_note_ = kMidiLo, contact_samples_ = 0;
      bool active_ = false, striking_ = false, damper_pending_ = false;
  };
} // namespace openwurli
