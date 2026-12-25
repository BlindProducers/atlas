// SPDX-License-Identifier: GPL-3.0-or-later
// OpenWurli 0.10.0, hammer.rs. Preserve the four-lane reductions and split
// logarithm/exponential so strikes round the same way as in the Rust engine.
#include "wurli_hammer.h"
#include "wurli_math.h"

#include <algorithm>
#include <limits>

namespace openwurli {
  namespace {
#include "wurli_mechanics.inc"

    // fdlibm e_log.c and e_exp.c (Sun Microsystems, 1993), as adapted in hammer.rs.
    double feltPower(double delta, double p) {
      using math::fromBits;
      using math::toBits;
      if (delta <= 0.0)
        return 0.0;

      constexpr double ln_hi = 0x1.62e42fee00000p-1;
      constexpr double ln_lo = 0x1.a39ef35793c76p-33;
      constexpr double inv_ln = 0x1.71547652b82fep+0;
      const uint64_t bits = toBits(std::max(delta, std::numeric_limits<double>::min()));
      const uint64_t m = bits & ((1ULL << 52) - 1);
      const uint64_t up = (m + (0x95f64ULL << 32)) >> 52;
      const double dk = double((bits >> 52) + up) - 1023.0;
      const double f = fromBits(m | ((1023 - up) << 52)) - 1.0;
      const double s = f / (2.0 + f);
      const double z = s * s;
      const double w = z * z;
      const double t1 = w * (0x1.999999997fa04p-2 + w * (0x1.c71c51d8e78afp-3 + w * 0x1.39a09d078c69fp-3));
      const double t2 = z * (0x1.5555555555593p-1 + w * (0x1.2492494229359p-2 +
                              w * (0x1.7466496cb03dep-3 + w * 0x1.2f112df3e5244p-3)));
      const double r = t2 + t1;
      const double half = 0.5 * f * f;
      const auto hx = m >> 32;
      const double b = hx >= 0x6147a && hx <= 0x6b851
                         ? f - (half - (s * (half + r) + dk * ln_lo))
                         : f - (s * (f - r) - dk * ln_lo);
      const double a = dk * ln_hi;
      const double p_hi = fromBits(toBits(p) & ~((1ULL << 43) - 1));
      const double x_hi = p_hi * a;
      const double x_lo = (p - p_hi) * a + p * b;
      if (x_hi + x_lo <= -700.0)
        return 0.0;

      constexpr double shift = 6755399441055744.0;
      const double shifted = std::min(x_hi + x_lo, 700.0) * inv_ln + shift;
      const double t = shifted - shift;
      const double hi = (std::clamp(x_hi, -700.0, 700.0) - t * ln_hi) + x_lo;
      const double lo = t * ln_lo;
      const double u = hi - lo;
      const double v = u * u;
      const double c = u - v * (0x1.555555555553ep-3 + v * (-0x1.6c16c16bebd93p-9 +
                            v * (0x1.1566aaf25de2cp-14 + v * (-0x1.bbd41c5d26bf1p-20 +
                            v * 0x1.6376972bea4d0p-25))));
      const double result = 1.0 - ((lo - (u * c) / (2.0 - c)) - hi);
      return fromBits(toBits(result) + ((toBits(shifted) - toBits(shift)) << 52));
    }

    template <typename Term>
    double sumPoints(Term term) {
      double acc[4] {};
      for (int i = 0; i < kPoints - 1; i += 4)
        for (int j = 0; j < 4; ++j)
          acc[j] += term(i + j);
      return ((acc[0] + acc[1]) + (acc[2] + acc[3])) + term(kPoints - 1);
    }
  } // namespace

  const HammerNote& hammerNote(int midi) { return notes[midi - kMidiLo]; }
  const HammerGrade& hammerGrade(int grade) { return grades[grade]; }
  const AirDragLaw& airDragLaw(int midi) { return drag[midi - kMidiLo]; }

  double hammerSpeed(double velocity) {
    const double m = std::fmin(std::fmax(velocity * 127.0, VEL_MIDI_MIN), VEL_MIDI_MAX);
    return V_PP_MS * std::pow(V_FF_MS / V_PP_MS, (m - VEL_MIDI_MIN) / (VEL_MIDI_MAX - VEL_MIDI_MIN));
  }

  void Contact::init(int midi, double velocity, double detune) {
    *this = Contact {};
    note_ = &hammerNote(midi);
    grade_ = &hammerGrade(note_->grade);
    speed_ = hammerSpeed(velocity);
    const double p = grade_->p;
    const double rigid = F_REF_N / std::pow(note_->z_star, p);
    stiffness_ = rigid * grade_->point_share / (1.0 - STULOV_EPS);
    const double period = 1.0 / (note_->f1_hz * detune);
    const double depth = std::pow((p + 1.0) * 0.5 * grade_->mass * (speed_ * speed_) / rigid, 1.0 / (p + 1.0));
    dt_ = std::min(depth / speed_ / STEPS_PER_COMPRESSION, period / STEPS_PER_T1_MIN);
    limit_ = static_cast<int>(WINDOW_PERIODS * period / dt_) + 1;
    const double tau = TAU_D_S * (1.0 - STULOV_EPS) / STULOV_EPS;
    decay_ = std::exp(-dt_ / tau);
    const double hold = (1.0 - decay_) * tau / dt_;
    w_new_ = 1.0 - hold;
    w_old_ = hold - decay_;
    for (int n = 0; n < kNumModes; ++n) {
      omega_[n] = note_->omega[n] * detune;
      math::sinCos(omega_[n] * dt_, sin_[n], cos_[n]);
    }
  }

  void Contact::feltForce() {
    double forces[kPoints] {};
    const double wall = WALL_AT * grade_->felt;
    for (int i = note_->crown_on[0]; i < note_->crown_on[1]; ++i) {
      double reed = 0.0;
      for (int n = 0; n < kNumModes; ++n)
        reed += note_->crown_phi[n][i] * q_[n];
      const double x = y_ - grade_->drop[i] - reed;
      const double depth = x > wall ? wall * wall / std::max(grade_->felt - x, WALL_FLOOR * grade_->felt) : x;
      const double g = feltPower(depth, grade_->p_point);
      memory_[i] = memory_[i] * decay_ + g * w_new_ + previous_[i] * w_old_;
      previous_[i] = g;
      forces[i] = std::max(0.0, stiffness_ * (g - STULOV_EPS * memory_[i]));
    }
    force_ = sumPoints([&](int i) { return forces[i]; });
    for (int n = 0; n < kNumModes; ++n)
      modal_force_[n] = sumPoints([&](int i) { return note_->crown_phi[n][i] * forces[i]; });
  }

  bool Contact::step() {
    // Half an impulse, free flight and modal rotation, then the second half impulse.
    const double half = dt_ / 2.0;
    speed_ -= (force_ / grade_->mass + GRAVITY_MS2) * half;
    y_ += speed_ * dt_;
    double bound = 0.0;
    for (int n = 0; n < kNumModes; ++n) {
      const double v = qd_[n] + modal_force_[n] * half;
      qd_[n] = v * cos_[n] - (omega_[n] * q_[n]) * sin_[n];
      q_[n] = q_[n] * cos_[n] + v / omega_[n] * sin_[n];
      bound += note_->crown_reach[n] * std::abs(q_[n]);
    }
    if (y_ < -bound) {
      for (int i = 0; i < kPoints; ++i) {
        memory_[i] = memory_[i] * decay_ + previous_[i] * w_old_;
        previous_[i] = 0.0;
      }
      force_ = 0.0;
      modal_force_.fill(0.0);
    }
    else
      feltForce();

    speed_ -= (force_ / grade_->mass + GRAVITY_MS2) * half;
    for (int n = 0; n < kNumModes; ++n)
      qd_[n] += modal_force_[n] * half;
    ++steps_;
    // Allow a second touch until even the maximum excursion cannot reach the hammer.
    if (force_ > 0.0)
      touched_ = true;
    else if (speed_ < 0.0 && touched_) {
      double reach = 0.0;
      for (int n = 0; n < kNumModes; ++n) {
        const double v = qd_[n] / omega_[n];
        reach += note_->crown_reach[n] * std::sqrt(q_[n] * q_[n] + v * v);
      }
      if (y_ < -reach)
        return true;
    }
    return steps_ >= limit_;
  }

  bool Contact::advanceTo(double time) {
    while ((steps_ + 1) * dt_ <= time)
      if (step())
        return true;
    return false;
  }

  double Contact::displacement(double time) const {
    double u = 0.0;
    for (int n = 0; n < kNumModes; ++n) {
      double s, c;
      math::sinCos(omega_[n] * (time - steps_ * dt_), s, c);
      const double v = qd_[n] + modal_force_[n] * (dt_ / 2.0);
      u += note_->phi_pickup[n] * (q_[n] * c + v / omega_[n] * s);
    }
    return u * 1000.0;
  }

  double Contact::freeModes(double time, ModeArray& amplitudes, ModeArray& phases) const {
    for (int n = 0; n < kNumModes; ++n) {
      const double v = qd_[n] / omega_[n];
      amplitudes[n] = note_->phi_pickup[n] * std::sqrt(q_[n] * q_[n] + v * v);
      phases[n] = std::atan2(q_[n], v) + omega_[n] * (time - steps_ * dt_);
    }
    const double swing = std::abs(amplitudes[0]);
    for (double& amplitude : amplitudes)
      amplitude = swing > 0.0 ? amplitude / swing : 0.0;
    return swing * 1000.0;
  }
} // namespace openwurli
