// SPDX-License-Identifier: GPL-3.0-or-later
#include "phase_distortion_source.h"

#include "futils.h"
#include "synth_constants.h"

#include <algorithm>
#include <cmath>

namespace vital {
  namespace {
    using PdRamp = PhaseDistortionSource::Ramp;
    using PdShape = PhaseDistortionSource::Shape;

    constexpr double kPdPi = 3.14159265358979323846;
    // Saw, Square and Saw pulse at full brightness on low notes: the share of
    // the cycle their knee takes.
    constexpr float kPdFullKnee = 1.0f / 256.0f;
    // Pulse's width at full brightness.
    constexpr float kPdFullPulseWidth = 1.0f / 8.0f;
    // Double sine at full brightness: the share of the cycle its second dip
    // takes.
    constexpr float kPdFullSecondDip = 0.6f;
    // Resonance at full brightness, as a multiple of the line's frequency.
    constexpr float kPdMaxResonance = 32.0f;
    // What keeps aliasing below -60 dB up to C8 at twice the engine's rate:
    // half a cosine cycle, and the resonant waves' fade-in, never take fewer
    // than kPdMinHalfCycleSamples oversampled samples, and the resonance
    // stays below kPdMaxResonanceRatio of the oversampled rate.
    // AtlasSourceSlotTests --phase-distortion measures it.
    constexpr float kPdMinHalfCycleSamples = 5.0f;
    constexpr float kPdMaxResonanceRatio = 0.2f;
    constexpr float kPdMaxIncrement = 0.49f;
    // The shortest ramp, so no inverse length is infinite.
    constexpr float kPdMinRampLength = 1.0e-6f;
    // Two lines sound about as loud as one.
    constexpr float kPdTwoLineGain = 0.70710678119f;
    constexpr float kPdDcBlockerHz = 10.0f;
    // Each wave's gain at 0% and at full brightness, moving evenly in dB in
    // between. At 0% every wave is as loud as a sine, and at full brightness
    // as the Wavetable type's saw (K-weighted, C4).
    constexpr float kPdWaveGains[PhaseDistortionSource::kNumWaves][2] = {
      { 1.0f, 0.9539f },     // Saw
      { 1.0f, 0.6797f },     // Square
      { 1.0f, 1.4570f },     // Pulse
      { 1.0f, 0.9775f },     // Double sine
      { 1.0f, 0.9525f },     // Saw pulse
      { 1.6204f, 0.8905f },  // Resonant saw
      { 0.9753f, 0.9072f },  // Resonant triangle
      { 0.9725f, 0.6959f },  // Resonant trapezoid
    };

    // cos(2 pi x) for x >= -0.5, within about 1e-7.
    force_inline poly_float pdCosineOfCycles(poly_float x) {
      const poly_float fraction = x - utils::trunc(x + 0.5f);
      // cos(2 pi u) = -sin(2 pi (|u| - 1/4)), |u| - 1/4 in [-1/4, 1/4].
      // The sine's Taylor series to v^11, negated.
      const poly_float v = poly_float::abs(fraction) - 0.25f;
      const poly_float v2 = v * v;
      poly_float series = 15.094642576822990f;
      series = utils::mulAdd(-42.058693944897653f, v2, series);
      series = utils::mulAdd(76.705859753061400f, v2, series);
      series = utils::mulAdd(-81.605249276075030f, v2, series);
      series = utils::mulAdd(41.341702240399760f, v2, series);
      series = utils::mulAdd(-6.283185307179586f, v2, series);
      return v * series;
    }

    force_inline poly_float pdRamp(poly_float x, poly_float start, poly_float inverse_length) {
      return utils::clamp((x - start) * inverse_length, 0.0f, 1.0f);
    }

    // 0 to 1 with no slope at either end.
    force_inline poly_float pdSmoothstep(poly_float t) {
      return t * t * utils::mulAdd(3.0f, t, -2.0f);
    }

    template <typename LaneRamp>
    force_inline void pdAdvance(LaneRamp& ramp, const LaneRamp& delta) {
      ramp.start += delta.start;
      ramp.inverse_length += delta.inverse_length;
      ramp.rise += delta.rise;
    }

    struct PdShapeBuilder {
      PdShape shape;
      static PdRamp ramp(float start, float length, float rise) {
        return { start, 1.0f / std::max(length, kPdMinRampLength), rise };
      }
      void bend(float start, float length, float rise) { shape.bend[shape.segments++] = ramp(start, length, rise); }
      void window(float start, float length, float rise) {
        shape.window[shape.window_segments++] = ramp(start, length, rise);
      }
    };

    double pdRampAt(const PdRamp& ramp, double x) {
      return std::clamp((x - ramp.start) * ramp.inverse_length, 0.0, 1.0);
    }

    double pdBendAt(const PdShape& shape, double x) {
      double bend = 0.0;
      for (int i = 0; i < shape.segments; ++i)
        bend += pdRampAt(shape.bend[i], x) * shape.bend[i].rise;
      return bend;
    }

    // The mean over a cycle of window(x) * (cos(2 pi bend(x)) - 1), exactly:
    // between the ramps' ends the bend is linear and the window a cubic.
    double pdMeanOfBentCosine(const PdShape& shape) {
      std::array<double, 2 + 2 * (PhaseDistortionSource::kMaxSegments +
                                  PhaseDistortionSource::kMaxWindowSegments)> points {};
      int count = 0;
      points[count++] = 0.0;
      points[count++] = 1.0;
      auto add_ends = [&](const PdRamp& ramp) {
        points[count++] = std::clamp(static_cast<double>(ramp.start), 0.0, 1.0);
        points[count++] = std::clamp(ramp.start + 1.0 / ramp.inverse_length, 0.0, 1.0);
      };
      for (int i = 0; i < shape.segments; ++i)
        add_ends(shape.bend[i]);
      for (int i = 0; i < shape.window_segments; ++i)
        add_ends(shape.window[i]);
      std::sort(points.begin(), points.begin() + count);

      // Gauss-Legendre, six points: exact for the cubic times the cosine's
      // series up to its eighth power, plenty where it turns less than a radian.
      constexpr double kNodes[3] = { 0.2386191860831909, 0.6612093864662645, 0.9324695142031521 };
      constexpr double kWeights[3] = { 0.4679139345726910, 0.3607615730481386, 0.1713244923791704 };
      double total = 0.0;
      for (int i = 1; i < count; ++i) {
        const double a = points[i - 1];
        const double h = points[i] - a;
        if (h <= 1.0e-12)
          continue;

        // The window on this stretch, as c0 + c1 u + c2 u^2 + c3 u^3 with u = x - a.
        double c[4] = { shape.window_base, 0.0, 0.0, 0.0 };
        for (int w = 0; w < shape.window_segments; ++w) {
          const PdRamp& ramp = shape.window[w];
          const double middle = (a + 0.5 * h - ramp.start) * ramp.inverse_length;
          if (middle >= 1.0) {
            c[0] += ramp.rise;
          }
          else if (middle > 0.0) {
            const double l = ramp.inverse_length;
            const double t = (a - ramp.start) * l;
            c[0] += ramp.rise * t * t * (3.0 - 2.0 * t);
            c[1] += ramp.rise * 6.0 * t * (1.0 - t) * l;
            c[2] += ramp.rise * 3.0 * (1.0 - 2.0 * t) * l * l;
            c[3] -= ramp.rise * 2.0 * l * l * l;
          }
        }
        auto window = [&](double u) { return c[0] + u * (c[1] + u * (c[2] + u * c[3])); };

        const double theta = 2.0 * kPdPi * pdBendAt(shape, a);
        const double omega = 2.0 * kPdPi * (pdBendAt(shape, a + h) - pdBendAt(shape, a)) / h;
        const double window_integral = h * (c[0] + h * (c[1] / 2.0 + h * (c[2] / 3.0 + h * c[3] / 4.0)));
        double cosine_integral = 0.0;
        if (std::abs(omega * h) < 1.0) {
          for (int n = 0; n < 3; ++n) {
            for (double side : { -1.0, 1.0 }) {
              const double u = 0.5 * h * (1.0 + side * kNodes[n]);
              cosine_integral += 0.5 * h * kWeights[n] * window(u) * std::cos(theta + omega * u);
            }
          }
        }
        else {
          // Integrating by parts down to the cubic's last derivative.
          const double omega2 = omega * omega;
          auto antiderivative = [&](double u) {
            const double slope = c[1] + u * (2.0 * c[2] + 3.0 * u * c[3]);
            const double curve = 2.0 * c[2] + 6.0 * u * c[3];
            const double phase = theta + omega * u;
            return (slope - 6.0 * c[3] / omega2) / omega2 * std::cos(phase) +
                   (window(u) - curve / omega2) / omega * std::sin(phase);
          };
          cosine_integral = antiderivative(h) - antiderivative(0.0);
        }
        total += cosine_integral - window_integral;
      }
      return total;
    }

    // The knee at `brightness` before the pitch limit: halving steps from a
    // sine (0.5) to kPdFullKnee, so the sweep sounds even, like a filter's.
    float pdKneeAt(float brightness) {
      return 0.5f * std::pow(kPdFullKnee / 0.5f, brightness);
    }

    const poly_mask kPdLine2Lanes(0, 0xffffffff, 0, 0xffffffff);
  } // namespace

  struct PhaseDistortionSource::BlockSettings {
    // Each lane's wave for its first [0] and second [1] cycle; a line
    // without a second wave plays its first on both.
    int waves[2][poly_float::kSize] {};
    poly_float brightness = 0.0f;
    poly_float ratio = 0.0f;
    bool alternates = false;
    bool ring = false;
    bool noise = false;
  };

  PhaseDistortionSource::Shape PhaseDistortionSource::shapeFor(int wave, float brightness, float ratio) {
    wave = std::clamp(wave, 0, kNumWaves - 1);
    brightness = std::clamp(brightness, 0.0f, 1.0f);
    ratio = std::clamp(ratio, 1.0e-7f, kPdMaxIncrement);
    // The shortest knee the pitch allows: half a cosine cycle over
    // kPdMinHalfCycleSamples oversampled samples.
    const float min_knee = std::min(0.5f, kPdMinHalfCycleSamples * ratio);
    PdShapeBuilder builder;
    Shape& shape = builder.shape;
    // The mean of window * (cos - 1), which the offset cancels.
    double mean = 0.0;
    switch (wave) {
      case kSquare: {
        // Each half cycle bends half a cosine cycle into its first `knee`
        // and holds it: a square with cosine edges.
        const float knee = std::max(pdKneeAt(brightness), min_knee);
        builder.bend(0.0f, knee, 0.5f);
        builder.bend(0.5f, knee, 0.5f);
        mean = -1.0;
        break;
      }
      case kPulse: {
        // A whole cosine cycle squeezed into the start of the cycle, then
        // held at the top: a dip that narrows to a pulse.
        const float width = std::min(1.0f, std::max(std::pow(kPdFullPulseWidth, brightness), 2.0f * min_knee));
        builder.bend(0.0f, width, 1.0f);
        mean = -width;
        break;
      }
      case kDoubleSine: {
        // The sine's dip, then a second dip that grows in width and depth
        // with brightness. Each dip is a whole cosine cycle, so the bend
        // turns only at the cosine's top and bottom and the wave never has a
        // corner. A second dip narrower than the pitch allows fades by the
        // square of how much too narrow it is.
        float width = kPdFullSecondDip * brightness;
        const float narrowness = std::min(1.0f, width / (2.0f * min_knee));
        const float depth = brightness * narrowness * narrowness;
        const float first = std::max(1.0f - width, 2.0f * min_knee);
        width = 1.0f - first;
        builder.bend(0.0f, 0.5f * first, 0.5f);
        builder.bend(0.5f * first, 0.5f * first, 0.5f);
        builder.bend(first, 0.5f * width, 0.5f);
        builder.bend(first + 0.5f * width, 0.5f * width, 0.5f);
        builder.window(first, kPdMinRampLength, depth - 1.0f);
        // A whole cosine cycle averages -1 below its top.
        mean = -(first + depth * width);
        break;
      }
      case kSawPulse: {
        // A saw in the first half of the cycle that holds at the top for
        // the second half.
        const float full_knee = pdKneeAt(brightness);
        const float knee = std::max(full_knee, min_knee);
        const float amount = (0.5f - full_knee) / (0.5f - kPdFullKnee);
        const float end = 1.0f - 0.5f * amount;
        builder.bend(0.0f, knee, 0.5f);
        builder.bend(knee, end - knee, 0.5f);
        mean = -end;
        break;
      }
      case kResonantSaw:
      case kResonantTriangle:
      case kResonantTrapezoid: {
        // A cosine at `resonance` times the line's frequency, restarted
        // every cycle under a window that is zero where it restarts, so the
        // restart never jumps. Saw and Trapezoid fade in over the shortest
        // knee the pitch allows.
        const float limit = std::max(1.0f, kPdMaxResonanceRatio / ratio);
        const float resonance = std::min(std::pow(kPdMaxResonance, brightness), limit);
        const float fade_in = std::min(0.25f, min_knee);
        builder.bend(0.0f, 1.0f, resonance);
        shape.window_base = 0.0f;
        if (wave == kResonantSaw) {
          builder.window(0.0f, fade_in, 1.0f);
          builder.window(fade_in, 1.0f - fade_in, -1.0f);
        }
        else if (wave == kResonantTriangle) {
          builder.window(0.0f, 0.5f, 1.0f);
          builder.window(0.5f, 0.5f, -1.0f);
        }
        else {
          builder.window(0.0f, fade_in, 1.0f);
          builder.window(0.5f, 0.5f, -1.0f);
        }
        mean = pdMeanOfBentCosine(shape);
        break;
      }
      case kSaw:
      default: {
        // Half a cosine cycle in the first `knee` of the cycle, the other
        // half over the rest: 0.5 is a sine, a small knee a saw.
        const float knee = std::max(pdKneeAt(brightness), min_knee);
        builder.bend(0.0f, knee, 0.5f);
        builder.bend(knee, 1.0f - knee, 0.5f);
        mean = -1.0;
        break;
      }
    }

    const float gain = kPdWaveGains[wave][0] * std::pow(kPdWaveGains[wave][1] / kPdWaveGains[wave][0], brightness);
    shape.window_base *= gain;
    for (Ramp& ramp : shape.window)
      ramp.rise *= gain;
    shape.offset = static_cast<float>(-gain * mean);
    return shape;
  }

  PhaseDistortionSource::PhaseDistortionSource() : Processor(kNumInputs, kNumOutputs) {
    for (int i = 0; i < IirHalfbandDecimator::kNumTaps25; ++i) {
      decimator_in_[i] = 0.0f;
      decimator_out_[i] = 0.0f;
    }
  }

  void PhaseDistortionSource::resetLanes(poly_mask reset_mask, float random_phase_voice_0,
                                         float random_phase_voice_1) {
    // As the Wavetable type does: up to half a cycle either side of zero, so
    // 100% is anywhere in the cycle. Each line draws its own.
    for (int lane = 0; lane < poly_float::kSize; ++lane) {
      if (reset_mask[lane] == 0)
        continue;
      const float amount = lane < 2 ? random_phase_voice_0 : random_phase_voice_1;
      float start = amount > 0.0f ? amount * (random_generator_.next() - 0.5f) : 0.0f;
      if (start < 0.0f)
        start += 1.0f;
      phase_.set(lane, start);
    }
    second_ = second_ & ~reset_mask;
    noise_rate_ = utils::maskLoad(noise_rate_, 1.0f, reset_mask);
    // The reset mask's lanes 0-1 and 2-3 are the two voices, as in the
    // decimator's and the DC blocker's state.
    for (int i = 0; i < IirHalfbandDecimator::kNumTaps25; ++i) {
      decimator_in_[i] = utils::maskLoad(decimator_in_[i], 0.0f, reset_mask);
      decimator_out_[i] = utils::maskLoad(decimator_out_[i], 0.0f, reset_mask);
    }
    dc_input_ = utils::maskLoad(dc_input_, 0.0f, reset_mask);
    dc_output_ = utils::maskLoad(dc_output_, 0.0f, reset_mask);
  }

  void PhaseDistortionSource::updateShapes(const BlockSettings& settings, poly_mask reset_mask,
                                           int oversampled_count) {
    // The end of the last block is where this one starts.
    const LaneShapes previous[2] = { end_[0], end_[1] };

    int segments = 0;
    int window_segments = 0;
    for (int slot = 0; slot < 2; ++slot) {
      LaneShapes& end = end_[slot];
      for (int lane = 0; lane < poly_float::kSize; ++lane) {
        const int wave = settings.waves[slot][lane];
        const float brightness = settings.brightness[lane];
        const float ratio = settings.ratio[lane];
        ShapeKey& key = keys_[slot][lane];
        if (slot == 1 && wave == settings.waves[0][lane]) {
          // No second wave: the first one's shape.
          forEachValue([lane](poly_float& to, const poly_float& from) { to.set(lane, from[lane]); }, end, end_[0]);
          wave_offsets_[1].set(lane, wave_offsets_[0][lane]);
          key = keys_[0][lane];
        }
        else if (key.wave != wave || key.brightness != brightness || key.ratio != ratio) {
          const Shape shape = shapeFor(wave, brightness, ratio);
          auto store = [lane](LaneRamp& to, const Ramp& from) {
            to.start.set(lane, from.start);
            to.inverse_length.set(lane, from.inverse_length);
            to.rise.set(lane, from.rise);
          };
          for (int i = 0; i < kMaxSegments; ++i)
            store(end.bend[i], shape.bend[i]);
          for (int i = 0; i < kMaxWindowSegments; ++i)
            store(end.window[i], shape.window[i]);
          end.window_base.set(lane, shape.window_base);
          wave_offsets_[slot].set(lane, shape.offset);
          key = { wave, brightness, ratio, shape.segments, shape.window_segments };
        }
        segments = std::max(segments, key.segments);
        window_segments = std::max(window_segments, key.window_segments);
      }
    }
    // Every wave starts and ends its cycle at its offset, so the two waves of
    // a line share theirs: alternating never steps, and two cycles together
    // still carry no DC.
    end_[0].offset = (wave_offsets_[0] + wave_offsets_[1]) * 0.5f;
    end_[1].offset = end_[0].offset;
    segments_ = segments <= 2 ? 2 : kMaxSegments;
    window_segments_ = window_segments > 0 ? kMaxWindowSegments : 0;

    // Move from where the last block ended to the new shapes across this
    // block; lanes starting a note take the new shapes at once.
    const poly_mask snap = shapes_initialized_ ? reset_mask : constants::kFullMask;
    const float inverse_count = 1.0f / oversampled_count;
    for (int slot = 0; slot < 2; ++slot) {
      forEachValue([&](poly_float& start, poly_float& delta, const poly_float& from, const poly_float& to) {
        start = utils::maskLoad(from, to, snap);
        delta = (to - start) * inverse_count;
      }, begin_[slot], delta_[slot], previous[slot], end_[slot]);
    }
    shapes_initialized_ = true;
    selectShapes(constants::kFullMask, 0);
  }

  void PhaseDistortionSource::selectShapes(poly_mask lanes, int oversampled_index) {
    // Lanes in `lanes` take the shape of the wave `second_` says they play,
    // where it is `oversampled_index` samples into the block.
    const float steps = static_cast<float>(oversampled_index);
    const poly_mask second = second_;
    forEachValue([&](poly_float& value, poly_float& value_delta, const poly_float& first_start,
                     const poly_float& second_start, const poly_float& first_delta, const poly_float& second_delta) {
      const poly_float delta = utils::maskLoad(first_delta, second_delta, second);
      const poly_float chosen = utils::mulAdd(utils::maskLoad(first_start, second_start, second), delta, steps);
      value = utils::maskLoad(value, chosen, lanes);
      value_delta = utils::maskLoad(value_delta, delta, lanes);
    }, current_, current_delta_, begin_[0], begin_[1], delta_[0], delta_[1]);
  }

  template <int kSegments, int kWindowSegments>
  void PhaseDistortionSource::render(const BlockSettings& settings, const SlotModulation::Block& slot_modulation,
                                     int count, poly_float increment_delta, poly_float gain_delta) {
    poly_float* raw = output(kRaw)->buffer;
    const bool fm = slot_modulation.anyFm();
    // Ring: line 2 lanes play line 2 times line 1.
    const poly_mask ring_lanes = settings.ring ? kPdLine2Lanes : poly_mask(0u);
    const poly_mask odd_samples = kPdLine2Lanes;

    poly_float phase = phase_;
    poly_float increment = increment_;
    poly_float gain = line_gain_;
    for (int i = 0; i < count; ++i) {
      const poly_float rate = fm ? slot_modulation.rateScale(i) : poly_float(1.0f);
      poly_float voices[kOversample];
      for (int sub = 0; sub < kOversample; ++sub) {
        for (int s = 0; s < kSegments; ++s)
          pdAdvance(current_.bend[s], current_delta_.bend[s]);
        for (int s = 0; s < kWindowSegments; ++s)
          pdAdvance(current_.window[s], current_delta_.window[s]);
        current_.window_base += current_delta_.window_base;
        current_.offset += current_delta_.offset;

        poly_float bend = 0.0f;
        for (int s = 0; s < kSegments; ++s) {
          const LaneRamp& ramp = current_.bend[s];
          bend = utils::mulAdd(bend, pdRamp(phase, ramp.start, ramp.inverse_length), ramp.rise);
        }
        poly_float window = current_.window_base;
        for (int s = 0; s < kWindowSegments; ++s) {
          const LaneRamp& ramp = current_.window[s];
          window = utils::mulAdd(window, pdSmoothstep(pdRamp(phase, ramp.start, ramp.inverse_length)), ramp.rise);
        }
        const poly_float value = utils::mulAdd(current_.offset, window, pdCosineOfCycles(bend) - 1.0f);

        gain += gain_delta;
        const poly_float lines = value * gain * utils::maskLoad(1.0f, utils::swapStereo(value), ring_lanes);
        voices[sub] = lines + utils::swapStereo(lines);

        increment += increment_delta;
        const poly_float advanced = phase + increment * rate * noise_rate_;
        poly_float whole = utils::trunc(advanced);
        whole = utils::maskLoad(whole, whole - 1.0f, poly_float::lessThan(advanced, whole));
        const poly_float next = advanced - whole;
        const poly_mask cycled = poly_float::notEqual(whole, 0.0f);

        if (settings.noise) {
          // Line 2 runs at a new random rate, up to two octaves down, every
          // half cycle.
          const poly_mask half = poly_float::greaterThanOrEqual(phase, 0.5f) ^
                                 poly_float::greaterThanOrEqual(next, 0.5f);
          const poly_mask redraw = (half | cycled) & kPdLine2Lanes;
          if (redraw.anyMask()) {
            for (int lane = 1; lane < poly_float::kSize; lane += 2) {
              if (redraw[lane])
                noise_rate_.set(lane, std::exp2(-2.0f * random_generator_.next()));
            }
          }
        }
        phase = next;

        if (settings.alternates && cycled.anyMask()) {
          second_ = second_ ^ cycled;
          selectShapes(cycled, i * kOversample + sub + 1);
        }
      }

      // IirHalfbandDecimator's sharp polyphase half-band, two voices at once.
      poly_float x = utils::maskLoad(voices[0], voices[1], odd_samples);
      for (int t = 0; t < IirHalfbandDecimator::kNumTaps25; ++t) {
        const poly_float delta = x - decimator_out_[t];
        const poly_float result = utils::mulAdd(decimator_in_[t], IirHalfbandDecimator::kTaps25[t], delta);
        decimator_in_[t] = x;
        decimator_out_[t] = result;
        x = result;
      }
      raw[i] = (x + utils::swapStereo(x)) * 0.5f;
    }
    phase_ = phase;
    increment_ = increment;
    line_gain_ = gain;
  }

  void PhaseDistortionSource::process(int num_samples) {
    if (num_samples <= 0)
      return;
    const int count = std::min(num_samples, kMaxBufferSize * kMaxOversample);
    const int oversampled_count = count * kOversample;
    const float oversampled_rate = static_cast<float>(getSampleRate()) * kOversample;

    auto choice = [this](int index, int size) {
      return utils::iclamp(static_cast<int>(input(index)->at(0)[0] + 0.5f), 0, size - 1);
    };
    const int lines = choice(kLines, kNumLines);
    const int modulation = lines == kBothLines ? choice(kModulation, kNumLineModulations) : kModulationOff;

    // Line 2 copies line 1's waves and brightness when it doubles it.
    const bool own_line_2 = lines == kBothLines;
    const int line_1_wave = choice(kLine1Wave, kNumWaves);
    const int line_1_second = choice(kLine1SecondWave, kNumWaves + 1) - 1;
    const int line_2_wave = own_line_2 ? choice(kLine2Wave, kNumWaves) : line_1_wave;
    const int line_2_second = own_line_2 ? choice(kLine2SecondWave, kNumWaves + 1) - 1 : line_1_second;

    BlockSettings settings;
    for (int lane = 0; lane < poly_float::kSize; ++lane) {
      const bool line_2 = (lane & 1) != 0;
      const int first = line_2 ? line_2_wave : line_1_wave;
      const int second = line_2 ? line_2_second : line_1_second;
      settings.waves[0][lane] = first;
      settings.waves[1][lane] = second >= 0 ? second : first;
    }
    settings.alternates = line_1_second >= 0 || (lines != kLine1 && line_2_second >= 0);
    settings.ring = modulation == kRing;
    settings.noise = modulation == kNoise;
    if (!settings.noise)
      noise_rate_ = 1.0f;

    const poly_float brightness_1 = utils::clamp(input(kLine1Brightness)->at(0), 0.0f, 1.0f);
    const poly_float brightness_2 = own_line_2 ? utils::clamp(input(kLine2Brightness)->at(0), 0.0f, 1.0f)
                                               : brightness_1;
    settings.brightness = utils::maskLoad(brightness_1, brightness_2, kPdLine2Lanes);

    const poly_float note_1 = input(kMidi)->at(0) + input(kTranspose)->at(0) + input(kTune)->at(0);
    poly_float note_2 = note_1;
    if (lines != kLine1)
      note_2 += input(kLine2Transpose)->at(0) + input(kLine2Detune)->at(0) * 0.01f;
    const poly_float frequency = futils::midiNoteToFrequency(utils::maskLoad(note_1, note_2, kPdLine2Lanes));
    settings.ratio = utils::clamp(frequency * (1.0f / oversampled_rate), 0.0f, kPdMaxIncrement);

    const poly_mask reset_mask = getResetMask(kReset);
    if (reset_mask.anyMask()) {
      const poly_float random_phase = utils::clamp(input(kRandomPhase)->at(0), 0.0f, 1.0f);
      resetLanes(reset_mask, random_phase[0], random_phase[2]);
    }
    updateShapes(settings, reset_mask, oversampled_count);

    const float inverse_oversampled_count = 1.0f / oversampled_count;
    const poly_float start_increment = utils::maskLoad(increment_, settings.ratio, reset_mask);
    increment_ = start_increment;
    const poly_float increment_delta = (settings.ratio - start_increment) * inverse_oversampled_count;

    const poly_float level_1 = utils::clamp(input(kLine1Level)->at(0), 0.0f, 1.0f);
    poly_float level_2 = 0.0f;
    if (lines == kLine1Doubled)
      level_2 = level_1;
    else if (lines == kBothLines)
      level_2 = utils::clamp(input(kLine2Level)->at(0), 0.0f, 1.0f);
    const poly_float levels = utils::maskLoad(level_1, level_2, kPdLine2Lanes);
    const poly_float target_gain = levels * levels * (lines == kLine1 ? 1.0f : kPdTwoLineGain);
    const poly_float start_gain = utils::maskLoad(line_gain_, target_gain, reset_mask);
    line_gain_ = start_gain;
    const poly_float gain_delta = (target_gain - start_gain) * inverse_oversampled_count;

    const SlotModulation::Block slot_modulation = modulation_.resolve(*this, kDistortionType, kDistortionAmount,
                                                                      kSecondaryDistortionType,
                                                                      kSecondaryDistortionAmount, true);
    if (segments_ == kMaxSegments) {
      if (window_segments_ > 0)
        render<kMaxSegments, kMaxWindowSegments>(settings, slot_modulation, count, increment_delta, gain_delta);
      else
        render<kMaxSegments, 0>(settings, slot_modulation, count, increment_delta, gain_delta);
    }
    else {
      if (window_segments_ > 0)
        render<2, kMaxWindowSegments>(settings, slot_modulation, count, increment_delta, gain_delta);
      else
        render<2, 0>(settings, slot_modulation, count, increment_delta, gain_delta);
    }

    poly_float* raw = output(kRaw)->buffer;
    if (settings.ring || settings.noise) {
      // Ring and Noise can leave DC; take it out below about 10 Hz.
      const float coefficient = 1.0f - static_cast<float>(2.0 * kPdPi * kPdDcBlockerHz / getSampleRate());
      poly_float input_memory = dc_input_;
      poly_float output_memory = dc_output_;
      for (int i = 0; i < count; ++i) {
        const poly_float value = raw[i];
        output_memory = utils::mulAdd(value - input_memory, output_memory, coefficient);
        input_memory = value;
        raw[i] = output_memory;
      }
      dc_input_ = input_memory;
      dc_output_ = output_memory;
    }
    else {
      dc_input_ = 0.0f;
      dc_output_ = 0.0f;
    }
    slot_modulation.applyRingMod(raw, count);

    // Slot level and pan, as the Sample type applies them.
    const float inverse_count = 1.0f / count;
    const poly_float target_pan = futils::panAmplitude(utils::clamp(input(kPan)->at(0), -1.0f, 1.0f));
    if (!pan_initialized_) {
      pan_amplitude_ = target_pan;
      pan_initialized_ = true;
    }
    poly_float current_pan = utils::maskLoad(pan_amplitude_, target_pan, reset_mask);
    const poly_float delta_pan = (target_pan - current_pan) * inverse_count;
    pan_amplitude_ = target_pan;

    const Output* level_source = input(kLevel)->source;
    const bool audio_rate_level = level_source->buffer_size > 1;
    poly_float* levelled = output(kLevelled)->buffer;
    for (int i = 0; i < count; ++i) {
      current_pan += delta_pan;
      const poly_float level = utils::clamp(level_source->buffer[audio_rate_level ? i : 0], 0.0f, kMaxAmplitude);
      levelled[i] = current_pan * level * level * raw[i];
    }
  }
} // namespace vital
