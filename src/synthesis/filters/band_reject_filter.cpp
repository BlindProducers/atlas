// SPDX-License-Identifier: GPL-3.0-or-later
// Built with the core, outside the fast-math unity file (CMakeLists.txt).
#include "band_reject_filter.h"

#include "utils.h"

namespace vital {
  namespace {
    // Decibels to octaves of gain: log2(10) / 20.
    constexpr double kDecibelsToOctaves = 3.321928094887362 / 20.0;
  } // namespace

  BandRejectFilter::BandRejectFilter() : Processor(kNumInputs, 1) { }

  void BandRejectFilter::reset(poly_mask reset_mask) {
    for (int lane = 0; lane < poly_float::kSize; ++lane)
      if (reset_mask[lane])
        lanes_[lane].reset();
  }

  void BandRejectFilter::hardReset() {
    for (Lane& lane : lanes_)
      lane.reset();
  }

  void BandRejectFilter::process(int num_samples) {
    const Output* resets = input(kReset)->source;
    const poly_mask reset_mask = getResetMask(kReset);
    const poly_float resonance = input(kResonance)->at(0);
    const poly_float drive_db = input(kDriveGain)->at(0);
    const poly_float blend = input(kWidth)->at(0);
    const Output* cutoff = input(kMidiCutoff)->source;
    const int cutoff_step = cutoff->isControlRate() ? 0 : 1;
    const double rate = getSampleRate();
    const poly_float* audio_in = input(kAudio)->source->buffer;
    poly_float* audio_out = output()->buffer;
    const int lanes = fx_mode_ ? poly_float::kSize / 2 : poly_float::kSize;

    for (int index = 0; index < lanes; ++index) {
      Lane& lane = lanes_[index];
      const double damping_target = BandRejectCore::damping(resonance[index]);
      const double drive_target =
          BandRejectCore::exp2(utils::clamp(drive_db[index], kMinDriveDb, kMaxDriveDb) * kDecibelsToOctaves);
      // The script's Var, in percent.
      const double width_target = utils::clamp(blend[index], 0.0f, 2.0f) * 50.0;
      const int reset_offset = reset_mask[index] ? resets->trigger_offset[index] : -1;

      lane.ramp.start<FilterControlRamp::kAccumulate>(
          { damping_target, drive_target, width_target }, reset_offset, num_samples);
    }
    processTunedLanes<FilterControlRamp::kAccumulate, true>(
        lanes_, lanes, num_samples, cutoff->buffer, cutoff_step, audio_out,
        [rate](Lane& lane, double midi, double width) {
          if (midi != lane.set_midi || width != lane.set_width || rate != lane.set_rate) {
            lane.core.setCutoff(midi, width, rate);
            lane.set_midi = midi;
            lane.set_width = width;
            lane.set_rate = rate;
          }
        },
        [audio_in](int n, int i, BandRejectCore& core, const auto& c, const BandRejectCore& tuning) {
          return static_cast<float>(core.tickTuned(audio_in[n][i], c.drive, c.resonance, tuning));
        });
    for (int i = 0; i < lanes; ++i)
      lanes_[i].core.flushDenormals();
  }
} // namespace vital
