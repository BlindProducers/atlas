// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <array>

namespace openwurli {
  constexpr int kNumModes = 7;
  constexpr int kMidiLo = 33;
  constexpr int kMidiHi = 96;
  constexpr int kNumKeys = kMidiHi - kMidiLo + 1;
  constexpr int kPoints = 81;
  using ModeArray = std::array<double, kNumModes>;

  struct VoiceSettings {
    double swing_scale = 1.0;
    double air_drag_scale = 1.0;
    double voicing_slope = 0.0;
    bool register_trim = true;
    double detune_scale = 1.0;
    bool c2_to_emitter = false;
  };

  struct HammerGrade {
    double p, p_point, mass, felt, point_share;
    double drop[kPoints];
  };

  struct HammerNote {
    int midi, grade;
    double f1_hz, z_star;
    int crown_on[2];
    double omega[kNumModes], phi_pickup[kNumModes], crown_reach[kNumModes], decay_multiple[kNumModes];
    double crown_phi[kNumModes][kPoints];
  };

  struct AirDragLaw {
    double db_per_mm, step_mm, coefficient[65];
  };

  const HammerNote& hammerNote(int midi);
  const HammerGrade& hammerGrade(int grade);
  const AirDragLaw& airDragLaw(int midi);
  double hammerSpeed(double velocity);
  double fundamentalDecayRate(int midi);
  double midiToFreq(int midi);
  double freqDetune(int midi);
  double detuneUnit(int midi);
  double registerTrimDb(int midi);
} // namespace openwurli
