// SPDX-License-Identifier: GPL-3.0-or-later
// OpenWurli 0.10.0, hammer.rs. All state lives in the voice, including during a steal.
#pragma once

#include "wurli_tables.h"

namespace openwurli {
  class Contact {
    public:
      void init(int midi, double velocity, double detune);
      bool advanceTo(double time);
      double displacement(double time) const;
      double freeModes(double time, ModeArray& amplitudes, ModeArray& phases) const;

    private:
      bool step();
      void feltForce();

      const HammerNote* note_ = nullptr;
      const HammerGrade* grade_ = nullptr;
      ModeArray omega_ {}, cos_ {}, sin_ {}, q_ {}, qd_ {}, modal_force_ {};
      double memory_[kPoints] {}, previous_[kPoints] {};
      double dt_ = 0, decay_ = 0, w_new_ = 0, w_old_ = 0, stiffness_ = 0;
      double y_ = 0, speed_ = 0, force_ = 0;
      int steps_ = 0, limit_ = 0;
      bool touched_ = false;
  };
} // namespace openwurli
