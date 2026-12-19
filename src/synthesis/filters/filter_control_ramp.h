// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include "poly_values.h"

namespace vital {
  // One independent ramp per lane. Its start is always the previous block's
  // exact target, even when repeated additions drift slightly on the way.
  struct FilterControlRamp {
    struct Values {
      double resonance, drive, blend;
    };
    Values value {}, target {}, step {};
    bool fresh = true;
    int offset = -1;

    // Band Reject historically multiplies by the reciprocal and takes the
    // last step. Multi and Allpass divide and snap to the target instead.
    enum Mode { kSnap, kAccumulate };

    template<Mode mode = kSnap>
    void start(Values next, int reset_offset, int samples) {
      offset = reset_offset;
      value = fresh ? next : target;
      target = next;
      fresh = false;
      auto delta = [samples](double difference) {
        return mode == kSnap ? difference / samples : difference * (1.0 / samples);
      };
      step = { delta(next.resonance - value.resonance), delta(next.drive - value.drive),
               delta(next.blend - value.blend) };
    }

    template<Mode mode = kSnap, class Core>
    void advance(Core& core, int n, int samples) {
      if (n == offset) {
        core.reset();
        step = {};
        value = target;
      }
      else if (mode == kSnap && n + 1 == samples)
        value = target;
      else {
        value.resonance += step.resonance;
        value.drive += step.drive;
        value.blend += step.blend;
      }
    }
  };

  // Compare only controls that affect tuning. Adjacent lanes with equal
  // controls (often a stereo pair or a global LFO) can use one calculation
  // per sample. Each still runs its own ramp, reset and signal history.
  template<FilterControlRamp::Mode mode, bool use_blend, class Lane, class Tune, class Tick>
  void processTunedLanes(Lane* lanes, int count, int samples, const poly_float* cutoff, int stride,
                         poly_float* out, Tune tune, Tick tick) {
    for (int n = 0; n < samples; ++n) {
      const auto notes = cutoff[n * stride];
      int source = 0;
      for (int i = 0; i < count; ++i) {
        auto& lane = lanes[i];
        lane.ramp.template advance<mode>(lane.core, n, samples);
        const auto& controls = lane.ramp.value;
        if (i == 0 || notes[i] != notes[source] ||
            (use_blend && controls.blend != lanes[source].ramp.value.blend)) {
          source = i;
          tune(lane, notes[i], controls.blend);
        }
        const float wet = tick(n, i, lane.core, controls, lanes[source].core);
        out[n].set(i, wet);
        if (count < poly_float::kSize)
          out[n].set(i + count, wet);
      }
    }
  }
}
