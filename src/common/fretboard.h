// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdlib>
#include <string>

// The String oscillator's fretboard: incoming notes are placed on the strings
// of a chosen instrument and tuning, so that a note played into a held one on
// the same string within reach is a hammer-on or pull-off, notes struck
// together are a chord across strings, and a string sounds one note at a time.
namespace atlas::fretboard {
  constexpr int kMaxStrings = 8;

  struct Tuning {
    const char* name;
    int strings;
    int frets;
    // Open strings as MIDI notes, in the strings' physical order from the
    // lowest-sounding course (a re-entrant string sits where it is on the neck).
    std::array<int, kMaxStrings> open;
  };

  // Index 0 is Off. Presets store the index: append only.
  inline constexpr Tuning kTunings[] = {
    { "Off", 0, 0, {} },
    { "Guitar, standard (E A D G B E)", 6, 22, { 40, 45, 50, 55, 59, 64 } },
    { "Guitar, Drop D (D A D G B E)", 6, 22, { 38, 45, 50, 55, 59, 64 } },
    { "Guitar, half step down (Eb Ab Db Gb Bb Eb)", 6, 22, { 39, 44, 49, 54, 58, 63 } },
    { "Guitar, D standard (D G C F A D)", 6, 22, { 38, 43, 48, 53, 57, 62 } },
    { "Guitar, Drop C (C G C F A D)", 6, 22, { 36, 43, 48, 53, 57, 62 } },
    { "Guitar, DADGAD", 6, 22, { 38, 45, 50, 55, 57, 62 } },
    { "Guitar, open G (D G D G B D)", 6, 22, { 38, 43, 50, 55, 59, 62 } },
    { "Guitar, open D (D A D F# A D)", 6, 22, { 38, 45, 50, 54, 57, 62 } },
    { "Guitar, open E (E B E G# B E)", 6, 22, { 40, 47, 52, 56, 59, 64 } },
    { "Seven-string guitar, standard (B E A D G B E)", 7, 24, { 35, 40, 45, 50, 55, 59, 64 } },
    { "Bass, standard (E A D G)", 4, 24, { 28, 33, 38, 43 } },
    { "Bass, Drop D (D A D G)", 4, 24, { 26, 33, 38, 43 } },
    { "Five-string bass (B E A D G)", 5, 24, { 23, 28, 33, 38, 43 } },
    { "Mandolin (G D A E)", 4, 20, { 55, 62, 69, 76 } },
    { "Ukulele, standard (G C E A, high G)", 4, 15, { 67, 60, 64, 69 } },
    { "Ukulele, low G (G C E A)", 4, 15, { 55, 60, 64, 69 } },
    { "Banjo, open G (g D G B D)", 5, 22, { 67, 50, 55, 59, 62 } },
    { "Violin (G D A E)", 4, 24, { 55, 62, 69, 76 } },
    { "Viola (C G D A)", 4, 24, { 48, 55, 62, 69 } },
    { "Cello (C G D A)", 4, 24, { 36, 43, 50, 57 } },
    { "Double bass (E A D G)", 4, 24, { 28, 33, 38, 43 } },
  };
  inline constexpr int kNumTunings = static_cast<int>(sizeof(kTunings) / sizeof(kTunings[0]));

  // The tunings' names, for the parameter's choices.
  inline const std::string* tuningNames() {
    static const std::array<std::string, kNumTunings> names = [] {
      std::array<std::string, kNumTunings> result;
      for (int i = 0; i < kNumTunings; ++i)
        result[static_cast<size_t>(i)] = kTunings[i].name;
      return result;
    }();
    return names.data();
  }

  // How loud a string struck at `velocity` (0 to 1) rings, against full
  // scale: string_synth::Voice scales its excitation by the same curve.
  inline double strikeLevel(double velocity) {
    return 0.12 + 0.88 * std::pow(std::clamp(velocity, 0.0, 1.0), 1.6);
  }

  // What a hammer-on or pull-off does to a ringing string: the share of its
  // vibration the finger leaves (the rest it absorbs), and what it adds,
  // against a pluck at the same velocity. string_synth::Voice applies them.
  constexpr double kHammerOnKeeps = 0.7;
  constexpr double kPullOffKeeps = 0.75;
  constexpr double kHammerOnAdds = 0.2;
  constexpr double kPullOffAdds = 0.35;

  // The share of the ringing a finger landing at `strike` (strikeLevel scale)
  // leaves on a string ringing at `ringing`, from its share `keeps` for a
  // firm one. A finger softer than the string rings does not stop it cleanly
  // at the fret: it damps more of the vibration, so the note sounds quieter.
  inline double fingerKeeps(double keeps, double strike, double ringing) {
    if (!(ringing > strike) || !(strike > 0.0))
      return keeps;
    return keeps * std::sqrt(strike / ringing);
  }

  // Places notes on strings. Not thread-safe; the audio thread owns it.
  // Every call reports what the strings play through `emit(note, velocity,
  // string, on)`: a note-on on a string already sounding a held note is a
  // hammer-on or pull-off (the engine continues that string's voice), any
  // other note-on a fresh pluck.
  class Assigner {
    public:
      // Notes starting within this many seconds of each other are one chord.
      static constexpr double kChordSeconds = 0.03;
      static constexpr int kMaxHeld = 16;

      Assigner() { clear(); }

      void setTuning(int tuning) {
        tuning_ = std::clamp(tuning, 0, kNumTunings - 1);
        clear();
      }
      int tuning() const { return tuning_; }
      // How many frets a hammer-on or pull-off may span; 0 plucks every note.
      void setReach(int frets) { reach_ = std::max(0, frets); }
      // The strings' decay, seconds to -60 dB, for how loud each still rings.
      void setDecay(double seconds) { decay_ = std::isfinite(seconds) ? std::max(0.01, seconds) : 3.0; }
      // How loud `string` rings at `seconds`, by strikeLevel, or 0.
      double levelOf(int string, double seconds) const {
        if (string < 0 || string >= strings())
          return 0.0;
        const String& state = strings_[static_cast<size_t>(string)];
        if (state.count == 0)
          return 0.0;
        return state.level * std::pow(10.0, -3.0 * std::max(0.0, seconds - state.level_time) / decay_);
      }

      // The string a note sounds on now, or -1.
      int stringOf(int note) const {
        for (int string = 0; string < strings(); ++string) {
          const String& state = strings_[static_cast<size_t>(string)];
          for (int i = 0; i < state.count; ++i) {
            if (state.held[static_cast<size_t>(i)] == note)
              return string;
          }
        }
        return -1;
      }

      template <typename Emit>
      void noteOn(int note, float velocity, double seconds, Emit&& emit) {
        if (strings() == 0)
          return;
        // End the previous press on its own string before placing this one.
        auto end = pending_.begin() + pending_count_;
        pending_count_ = static_cast<int>(std::remove(pending_.begin(), end, note) - pending_.begin());
        release(note, seconds, emit);

        if (const int string = legatoString(note, seconds); string >= 0) {
          String& state = strings_[static_cast<size_t>(string)];
          // The finger takes some of the vibration and adds its own; a soft
          // one takes more.
          const double ringing = levelOf(string, seconds);
          const double keeps = fingerKeeps(note > top(state) ? kHammerOnKeeps : kPullOffKeeps,
                                           strikeLevel(velocity), ringing);
          const double adds = note > top(state) ? kHammerOnAdds : kPullOffAdds;
          setLevel(state, ringing * keeps, strikeLevel(velocity) * adds, seconds);
          push(state, note, velocity);
          hand_ = fretOf(string, note);
          emit(note, velocity, string, true);
          return;
        }

        if (seconds - chord_start_ > kChordSeconds) {
          chord_start_ = seconds;
          chord_.fill(-1);
        }
        const int string = pluckString(note);
        String& state = strings_[static_cast<size_t>(string)];
        // A string sounds one note: plucking a held one cuts it.
        if (state.count > 0)
          emit(state.held[static_cast<size_t>(state.count - 1)], 0.0f, string, false);
        state.count = 0;
        push(state, note, velocity);
        state.started = seconds;
        state.level = strikeLevel(velocity);
        state.level_time = seconds;
        chord_[static_cast<size_t>(string)] = note;
        hand_ = fretOf(string, note);
        emit(note, velocity, string, true);
      }

      template <typename Emit>
      void noteOff(int note, double seconds, Emit&& emit) {
        if (sustain_) {
          if (stringOf(note) >= 0 && pending_count_ < kMaxHeld * kMaxStrings)
            pending_[static_cast<size_t>(pending_count_++)] = note;
          return;
        }
        release(note, seconds, emit);
      }

      template <typename Emit>
      void setSustain(bool down, double seconds, Emit&& emit) {
        sustain_ = down;
        if (down)
          return;
        const int count = pending_count_;
        pending_count_ = 0;
        for (int i = 0; i < count; ++i)
          release(pending_[static_cast<size_t>(i)], seconds, emit);
      }

      template <typename Emit>
      void allNotesOff(Emit&& emit) {
        for (int string = 0; string < strings(); ++string) {
          String& state = strings_[static_cast<size_t>(string)];
          if (state.count > 0)
            emit(state.held[static_cast<size_t>(state.count - 1)], 0.0f, string, false);
          state.count = 0;
        }
        pending_count_ = 0;
      }

    private:
      struct String {
        // The keys held on the string in the order they were pressed; the
        // last sounds, the others are fingers still down below it.
        std::array<int, kMaxHeld> held {};
        std::array<float, kMaxHeld> velocity {};
        int count = 0;
        double started = -1.0e9;
        // How loud it rang at level_time (strikeLevel scale).
        double level = 0.0;
        double level_time = 0.0;
      };

      int strings() const { return kTunings[tuning_].strings; }
      int openNote(int string) const { return kTunings[tuning_].open[static_cast<size_t>(string)]; }
      int fretOf(int string, int note) const { return note - openNote(string); }
      bool playable(int string, int note) const {
        const int fret = fretOf(string, note);
        return fret >= 0 && fret <= kTunings[tuning_].frets;
      }

      static int top(const String& state) { return state.held[static_cast<size_t>(state.count - 1)]; }

      static void push(String& state, int note, float velocity) {
        if (state.count == kMaxHeld) {
          std::copy(state.held.begin() + 1, state.held.end(), state.held.begin());
          std::copy(state.velocity.begin() + 1, state.velocity.end(), state.velocity.begin());
          --state.count;
        }
        state.velocity[static_cast<size_t>(state.count)] = velocity;
        state.held[static_cast<size_t>(state.count++)] = note;
      }

      // What remains of the vibration and what the finger adds, as energies:
      // the two are not in step.
      static void setLevel(String& state, double kept, double added, double seconds) {
        state.level = std::sqrt(kept * kept + added * added);
        state.level_time = seconds;
      }

      static void erase(String& state, int index) {
        std::copy(state.held.begin() + index + 1, state.held.begin() + state.count, state.held.begin() + index);
        std::copy(state.velocity.begin() + index + 1, state.velocity.begin() + state.count,
                  state.velocity.begin() + index);
        --state.count;
      }

      // The nearest held string whose sounding note is within reach of
      // `note` and was not struck in this chord. A soft finger still hammers
      // on or pulls off there, only weaker (fingerKeeps).
      int legatoString(int note, double seconds) const {
        int best = -1;
        int best_distance = reach_ + 1;
        for (int string = 0; string < strings(); ++string) {
          const String& state = strings_[static_cast<size_t>(string)];
          if (state.count == 0 || !playable(string, note) || seconds - state.started <= kChordSeconds)
            continue;
          const int distance = std::abs(note - state.held[static_cast<size_t>(state.count - 1)]);
          if (distance > 0 && distance < best_distance) {
            best = string;
            best_distance = distance;
          }
        }
        return best;
      }

      // The string to pluck `note` on: one that can play it, preferably free
      // and near the hand; in a chord, higher notes on higher strings.
      int pluckString(int note) const {
        int best = -1;
        double best_cost = 1.0e30;
        for (int string = 0; string < strings(); ++string) {
          const String& state = strings_[static_cast<size_t>(string)];
          double cost = 0.0;
          if (playable(string, note))
            cost += std::abs(fretOf(string, note) - hand_);
          else
            cost += 1.0e6 + 100.0 * std::abs(fretOf(string, note));
          if (state.count > 0)
            cost += chord_[static_cast<size_t>(string)] >= 0 ? 1.0e4 : 100.0;
          for (int other = 0; other < strings(); ++other) {
            const int chord_note = chord_[static_cast<size_t>(other)];
            if (other == string || chord_note < 0)
              continue;
            if ((note > chord_note) != (openNote(string) > openNote(other)))
              cost += 50.0;
          }
          if (cost < best_cost) {
            best = string;
            best_cost = cost;
          }
        }
        return best;
      }

      template <typename Emit>
      void release(int note, double seconds, Emit&& emit) {
        const int string = stringOf(note);
        if (string < 0)
          return;
        String& state = strings_[static_cast<size_t>(string)];
        const bool sounding = top(state) == note;
        float lifted = 0.0f;
        for (int i = 0; i < state.count; ++i) {
          if (state.held[static_cast<size_t>(i)] == note) {
            lifted = state.velocity[static_cast<size_t>(i)];
            erase(state, i);
            break;
          }
        }
        if (!sounding)
          return;
        if (state.count > 0) {
          // Lifting the sounding finger with another still down: a pull-off
          // to it, flicked about as hard as the finger came down.
          const float flick = 0.8f * lifted;
          const double ringing = levelOf(string, seconds);
          setLevel(state, ringing * fingerKeeps(kPullOffKeeps, strikeLevel(flick), ringing),
                   strikeLevel(flick) * kPullOffAdds, seconds);
          emit(top(state), flick, string, true);
          return;
        }
        emit(note, 0.0f, string, false);
      }

      void clear() {
        for (String& state : strings_)
          state = String();
        chord_.fill(-1);
        chord_start_ = -1.0e9;
        pending_count_ = 0;
        hand_ = 0;
      }

      int tuning_ = 0;
      int reach_ = 5;
      double decay_ = 3.0;
      int hand_ = 0;
      bool sustain_ = false;
      double chord_start_ = -1.0e9;
      std::array<String, kMaxStrings> strings_ {};
      std::array<int, kMaxStrings> chord_ {};
      std::array<int, kMaxHeld * kMaxStrings> pending_ {};
      int pending_count_ = 0;
  };
} // namespace atlas::fretboard
