// SPDX-License-Identifier: GPL-3.0-or-later
#include "multi_filter.h"
#include "band_reject_core.h"
#include "utils.h"

#include <algorithm>
#include <cmath>

namespace vital {
  void MultiFilter::reset(poly_mask mask) {
    for (int i = 0; i < poly_float::kSize; ++i)
      if (mask[i])
        lanes_[i].reset();
  }

  void MultiFilter::hardReset() {
    for (auto& lane : lanes_)
      lane.reset();
  }

  void MultiFilter::process(int num_samples) {
    const int style = std::clamp(int(std::round(input(kStyle)->at(0)[0])), 0, MultiFilterCore::kNumStyles - 1);
    if (style != last_style_) {
      hardReset();
      last_style_ = style;
    }
    const auto* cutoff = input(kMidiCutoff)->source;
    const int stride = cutoff->isControlRate() ? 0 : 1;
    const auto* audio = input(kAudio)->source->buffer;
    auto* out = output()->buffer;
    const auto reset_mask = getResetMask(kReset);
    const int lanes = fx_mode_ ? poly_float::kSize / 2 : poly_float::kSize;
    const double rate = getSampleRate();
    for (int i = 0; i < lanes; ++i) {
      auto& lane = lanes_[i];
      const int offset = reset_mask[i] ? input(kReset)->source->trigger_offset[i] : -1;
      const double k = MultiFilterCore::damping(input(kResonance)->at(0)[i]);
      const double db = utils::clamp(input(kDriveGain)->at(0)[i], 0.f, 36.f);
      const double drive = BandRejectCore::exp2(db * (3.321928094887362 / 20));
      const double blend = utils::clamp(input(kBlend)->at(0)[i], 0.f, 2.f);
      lane.ramp.start({ k, drive, blend }, offset, num_samples);
    }
    processTunedLanes<FilterControlRamp::kSnap, true>(
        lanes_, lanes, num_samples, cutoff->buffer, stride, out,
        [=](Lane& lane, double midi, double blend) { lane.core.setCutoff(style, midi, rate, blend); },
        [=](int n, int i, MultiFilterCore& core, const auto& c, const MultiFilterCore& tuning) {
          const double wet = core.tickTuned(style, audio[n][i], c.resonance, c.drive, c.blend, tuning);
          return static_cast<float>(std::clamp(MultiFilterCore::kWetGain * wet, -4.0, 4.0));
        });
    for (int i = 0; i < lanes; ++i)
      lanes_[i].core.flushDenormals();
  }
}
