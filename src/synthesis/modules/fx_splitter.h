// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "synth_constants.h"
#include "synth_module.h"

#include <algorithm>
#include <memory>

namespace vital {
  template<int Slots>
  struct FxAlignmentDelay {
    // At high sample rates each Spectral Lock can delay the signal by 32768 samples.
    static constexpr int kCapacity = Slots * 32768;
    struct Stereo { float left, right; };
    std::unique_ptr<Stereo[]> history { new Stereo[kCapacity] };
    int length = 0, position = 0, valid = 0;

    void set(int samples) {
      samples = std::clamp(samples, 0, kCapacity);
      if (samples == length)
        return;
      length = samples;
      position = valid = 0;
    }

    poly_float tick(poly_float sample) {
      if (!length)
        return sample;
      poly_float result = 0.0f;
      if (valid == length)
        result = poly_float(history[position].left, history[position].right);
      else
        ++valid;
      history[position] = { sample[0], sample[1] };
      if (++position == length)
        position = 0;
      return result;
    }
  };

  struct FxSplitter {
    // The synth runs its effects at up to 8x the host rate.
    static constexpr int kMaxSamples = kMaxBufferSize * (kEffectsOnly ? 1 : kMaxOversample);

    struct Controls : SynthModule {
      explicit Controls(const std::string& prefix);
      Output *two = nullptr, *low = nullptr, *high = nullptr;
      Value* limit_two[2] {};
      Value* limit_three[3] {};
    };

    struct Child { int slot, branch; };
    Child children[constants::kMaxSplitterEffects];
    int count = 0;

    struct Layout {
      int latency = 0;
      int delays[3] {};
      bool active[3] {};
    };

    // A fourth-order Linkwitz-Riley pair. Its two outputs add to the
    // all-pass response of one Butterworth section.
    struct Coefficients {
      float a1, a2, a3;
    };
    struct Section {
      poly_float s1 = 0.0f, s2 = 0.0f;
      poly_float process(poly_float input, Coefficients c, poly_float& phase);
    };
    struct Crossover {
      Section first, second;
      poly_float lowpass(poly_float input, Coefficients c, poly_float& phase);
    };
    struct Edge {
      float frequency = 0, g = 0;
      Coefficients values[kMaxSamples];
      Crossover input, output[3];
      float mix[3] {};
      bool ramped = false, aligned = false;
      void prepare(float hz, int samples, int rate);
      template<int Count>
      void restrictOutputs(poly_float (&bands)[3][kMaxSamples], int samples, int edge,
                           bool lower, bool upper, bool first);
    };
    void reset();
    void split(const poly_float* input, int samples, int type, const Controls& controls, int rate);
    void merge(poly_float* output, int samples, int type, const Controls& controls, const Layout& layout);

    int last_type = -1;
    Edge edges[2];
    Section low_phase;
    FxAlignmentDelay<constants::kMaxSplitterEffects> delay[3];
    poly_float bands[3][kMaxSamples];
    const poly_float* processed[3] {};
  };
}
