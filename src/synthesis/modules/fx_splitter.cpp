// SPDX-License-Identifier: GPL-3.0-or-later
#include "fx_splitter.h"

#include <cmath>

namespace vital {
  FxSplitter::Controls::Controls(const std::string& prefix) : SynthModule(0, 0) {
    two = createMonoModControl(prefix + "split_two_crossover");
    low = createMonoModControl(prefix + "split_three_low_crossover");
    high = createMonoModControl(prefix + "split_three_high_crossover");
    limit_two[0] = createBaseControl(prefix + "split_two_limit_low");
    limit_two[1] = createBaseControl(prefix + "split_two_limit_high");
    limit_three[0] = createBaseControl(prefix + "split_three_limit_low");
    limit_three[1] = createBaseControl(prefix + "split_three_limit_mid");
    limit_three[2] = createBaseControl(prefix + "split_three_limit_high");
  }

  poly_float FxSplitter::Section::process(poly_float input, Coefficients c, poly_float& phase) {
    const poly_float v = input - s2;
    const poly_float band = s1 * c.a1 + v * c.a2;
    const poly_float low = s2 + s1 * c.a2 + v * c.a3;
    s1 = band + band - s1;
    s2 = low + low - s2;
    phase = input - band * 2.828427125f;
    return low;
  }

  poly_float FxSplitter::Crossover::lowpass(poly_float input, Coefficients c, poly_float& phase) {
    poly_float unused;
    return second.process(first.process(input, c, phase), c, unused);
  }

  void FxSplitter::Edge::prepare(float hz, int samples, int rate) {
    const float normalized = std::clamp(hz / rate, 20.0f / rate, 0.475f);
    if (normalized == frequency && !ramped) return;
    const float target = normalized == frequency ? g : std::tan(3.141592654f * normalized);
    const float step = frequency ? (target - g) / samples : 0.0f;
    frequency = normalized;
    auto coefficients = [](float x) {
      const float a = 1.0f / (1.0f + x * (1.414213562f + x));
      return Coefficients { a, x * a, x * x * a };
    };
    ramped = step != 0.0f;
    if (ramped) {
      for (int i = 0; i < samples; ++i)
        values[i] = coefficients(g += step);
    }
    else
      std::fill_n(values, kMaxSamples, coefficients(target));
    g = target;
  }

  // Keep the other branches in phase with each output filter. When the
  // switch changes, fade both the filter and its phase compensation together.
  template<int Count>
  void FxSplitter::Edge::restrictOutputs(poly_float (&bands)[3][kMaxSamples], int samples, int edge,
                                         bool lower, bool upper, bool first) {
    const bool align = lower || upper;
    if (!align && !aligned) return;
    float wet = first ? float(align) : float(aligned);
    const float fade = (float(align) - wet) / samples;
    float amount[Count], step[Count];
    for (int b = 0; b < Count; ++b) {
      const float target = float((b == edge && lower) || (b == edge + 1 && upper));
      amount[b] = first ? target : mix[b];
      step[b] = (target - amount[b]) / samples;
      mix[b] = target;
    }
    // The bands have independent filter state. Run them side by side so
    // they share coefficients and can advance while another filter waits.
    for (int i = 0; i < samples; ++i) {
      wet += fade;
      for (int b = 0; b < Count; ++b) {
        auto& sample = bands[b][i];
        poly_float phase;
        const auto low = output[b].lowpass(sample, values[i], phase);
        const auto filtered = b > edge ? phase - low : low;
        amount[b] += step[b];
        sample += (phase - sample) * wet + (filtered - phase) * amount[b];
      }
    }
    if (!align)
      for (auto& crossover : output) crossover = {};
    aligned = align;
  }

  void FxSplitter::reset() {
    if (last_type < 0) return;
    last_type = -1;
    low_phase = {};
    for (auto& edge : edges) edge = {};
    for (auto& line : delay) line.valid = 0;
  }

  void FxSplitter::split(const poly_float* input, int samples, int type, const Controls& controls, int rate) {
    VITAL_ASSERT(samples <= kMaxSamples);
    if (last_type != type) reset();
    if (type == constants::kMidSideSplitter) {
      for (int i = 0; i < samples; ++i) {
        bands[0][i] = (input[i][0] + input[i][1]) * 0.5f;
        bands[1][i] = (input[i][0] - input[i][1]) * 0.5f;
      }
      return;
    }

    const bool three = type == constants::kThreeBandSplitter;
    if (three) {
      const float a = controls.low->buffer[0][0], b = controls.high->buffer[0][0];
      edges[0].prepare(std::min(a, b), samples, rate);
      edges[1].prepare(std::max(a, b), samples, rate);
    }
    else
      edges[0].prepare(controls.two->buffer[0][0], samples, rate);
    for (int i = 0; i < samples; ++i) {
      poly_float phase;
      const auto low = edges[0].input.lowpass(input[i], edges[0].values[i], phase);
      const auto upper = phase - low;
      if (three) {
        // The low band bypasses the second split, so match its phase here.
        low_phase.process(low, edges[1].values[i], bands[0][i]);
        bands[1][i] = edges[1].input.lowpass(upper, edges[1].values[i], phase);
        bands[2][i] = phase - bands[1][i];
      }
      else {
        bands[0][i] = low;
        bands[1][i] = upper;
      }
    }
  }

  void FxSplitter::merge(poly_float* output, int samples, int type, const Controls& controls, const Layout& layout) {
    const int count = constants::splitterBranches(type);
    const bool first = last_type < 0;
    last_type = type;
    for (int b = 0; b < count; ++b) {
      delay[b].set(layout.latency - layout.delays[b]);
      if (delay[b].length) {
        for (int i = 0; i < samples; ++i)
          bands[b][i] = delay[b].tick(processed[b][i]);
      }
      else if (processed[b] != bands[b])
        utils::copyBuffer(bands[b], processed[b], samples);
    }
    if (type == constants::kMidSideSplitter) {
      for (int i = 0; i < samples; ++i) {
        const float mid = (bands[0][i][0] + bands[0][i][1]) * 0.5f;
        const float side = (bands[1][i][0] + bands[1][i][1]) * 0.5f;
        output[i] = poly_float(mid + side, mid - side);
      }
      return;
    }

    const auto* limits = count == 3 ? controls.limit_three : controls.limit_two;
    for (int e = 0; e < count - 1; ++e) {
      const bool lower = layout.active[e] && limits[e]->value() >= 0.5f;
      const bool upper = layout.active[e + 1] && limits[e + 1]->value() >= 0.5f;
      if (count == 3)
        edges[e].restrictOutputs<3>(bands, samples, e, lower, upper, first);
      else
        edges[e].restrictOutputs<2>(bands, samples, e, lower, upper, first);
    }
    for (int i = 0; i < samples; ++i)
      output[i] = bands[0][i] + bands[1][i] + (count == 3 ? bands[2][i] : poly_float(0.0f));
  }
}
