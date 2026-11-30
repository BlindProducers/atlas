// SPDX-License-Identifier: GPL-3.0-or-later
#include "string_voice.h"

#include "fretboard.h"

#include <algorithm>
#include <cmath>
#include <complex>
#include <cstring>

namespace atlas::string_synth {
  namespace {
    constexpr double kPi = 3.14159265358979323846;
    constexpr int kAllpassSections = 4;
    // Output level: a medium pluck peaks around -6 dBFS before the slot level.
    constexpr double kOutputGain = 0.4;
    constexpr double kBowOutputGain = 0.85;
    constexpr double kExcitationPeak = 3.0;
    // A hammer-on's and a pull-off's excitation against a pluck's, and the
    // share of the ringing the finger leaves: the fretboard's model of how
    // loud a string still rings follows the same numbers.
    constexpr double kHammerOnLevel = atlas::fretboard::kHammerOnAdds;
    constexpr double kPullOffLevel = atlas::fretboard::kPullOffAdds;
    constexpr double kHammerOnKeeps = atlas::fretboard::kHammerOnKeeps;
    constexpr double kPullOffKeeps = atlas::fretboard::kPullOffKeeps;
    // After a hammer-on or pull-off: how long the string takes to reach its
    // new length, and the fingertip's damping, a low-pass in the loop from
    // kFingerHz fading out with this time constant.
    constexpr double kLengthMoveSeconds = 0.004;
    constexpr double kFingerSeconds = 0.025;
    constexpr double kFingerHz = 1500.0;
    // A strike on a sounding string at full Restrike damping leaves this
    // share of the ringing: the pick, finger or hammer meets the vibrating
    // string first, taking level and, through the fingertip low-pass, highs.
    constexpr double kRestrikeKeeps = 0.25;
    // The contact's low-pass: this many times the fundamental, within
    // kRestrikeMinHz and kFingerHz.
    constexpr double kRestrikeCornerRatio = 3.0;
    constexpr double kRestrikeMinHz = 300.0;
    // How long each excitation touches the string before it lets go: a
    // finger rests on it, a hammer bounces off, a pick snaps past.
    double contactSeconds(int excitation) {
      switch (excitation) {
        case kPluck: return 0.008;
        case kPick: return 0.003;
        case kHammer: return 0.004;
        default: return 0.004;
      }
    }
    // The loop's gain at DC, which the excitation's comb leaves empty.
    constexpr double kMaxDcGain = 0.99999;
    // The voice is silent once its output stays below -100 dB for a period.
    constexpr double kSilence = 1.0e-5;
    // How long a note-off lets the string ring at full damping, in seconds.
    constexpr double kDampedDecay = 0.03;
    // The output's DC blocker, in hertz.
    constexpr double kDcCutoff = 5.0;
    // Custom: how loud a held drive may keep the string, against a pluck's
    // peak at the same velocity, and how fast the string's follower falls.
    constexpr double kDriveCeiling = 1.5;
    constexpr double kFollowSeconds = 0.05;
    // The clock noise's band-pass Q.
    constexpr double kClockQ = 0.7071067811865476;

    double clamp01(double value) {
      return std::isfinite(value) ? std::clamp(value, 0.0, 1.0) : 0.0;
    }

    // Zero slope at either end of a contact or lift.
    double smoothContact(double x) {
      return x * x * (3.0 - 2.0 * x);
    }

    double bridgeDelay(double total, double position) {
      const double fraction = std::clamp(std::isfinite(position) ? position : 0.1, 0.02, 0.5);
      return std::clamp(fraction * total, 2.0, total - 2.0);
    }

    // Change a ringing guide's length while preserving the wave at each
    // fractional position. Walk away from unread history so no scratch buffer
    // is needed. Include the guard samples used by the fractional-delay reader.
    void resizeHistory(float* line, int size, int write, double old_length, double new_length) {
      if (std::abs(old_length - new_length) < 0.001)
        return;
      const double scale = old_length / new_length;
      const int last = std::min(size - 1, static_cast<int>(std::ceil(new_length)) + 2);
      const double oldest = std::min(double(size - 2), std::ceil(old_length) + 2.0);
      const int mask = size - 1;
      const bool expanding = new_length > old_length;
      const int step = expanding ? -1 : 1;
      for (int age = expanding ? last : 1; age >= 1 && age <= last; age += step) {
        const double source = std::clamp(age * scale, 1.0, oldest);
        const int near_age = static_cast<int>(source);
        const double near_value = line[(write - near_age) & mask];
        const double far_value = line[(write - near_age - 1) & mask];
        line[(write - age) & mask] = static_cast<float>(near_value + (source - near_age) * (far_value - near_value));
      }
    }

    // Phase delay, in samples, of a filter whose response at `w` is `h`.
    double phaseDelay(std::complex<double> h, double w) {
      return -std::arg(h) / w;
    }

    // In-place radix-2 FFT of a power-of-two length.
    void fft(std::vector<std::complex<double>>& data) {
      const size_t size = data.size();
      for (size_t i = 1, j = 0; i < size; ++i) {
        size_t bit = size >> 1;
        for (; j & bit; bit >>= 1)
          j ^= bit;
        j ^= bit;
        if (i < j)
          std::swap(data[i], data[j]);
      }
      for (size_t length = 2; length <= size; length <<= 1) {
        const std::complex<double> step = std::polar(1.0, -2.0 * kPi / length);
        for (size_t start = 0; start < size; start += length) {
          std::complex<double> w = 1.0;
          for (size_t k = 0; k < length / 2; ++k) {
            const std::complex<double> a = data[start + k];
            const std::complex<double> b = data[start + k + length / 2] * w;
            data[start + k] = a + b;
            data[start + k + length / 2] = a - b;
            w *= step;
          }
        }
      }
    }
  } // namespace

  std::vector<float> trimBody(const float* left, const float* right, int length, double sample_rate) {
    std::vector<float> mono;
    if (left == nullptr || length <= 0 || !(sample_rate > 0.0))
      return mono;
    mono.resize(static_cast<size_t>(length));
    double peak = 0.0;
    for (int i = 0; i < length; ++i) {
      const double sample = right != nullptr ? 0.5 * (static_cast<double>(left[i]) + right[i]) : left[i];
      mono[static_cast<size_t>(i)] = std::isfinite(sample) ? static_cast<float>(sample) : 0.0f;
      peak = std::max(peak, std::abs(static_cast<double>(mono[static_cast<size_t>(i)])));
    }
    if (peak < 1.0e-6)
      return {};

    // From the first sample within 60 dB of the peak to the last within 80 dB.
    int start = 0;
    while (start < length && std::abs(mono[static_cast<size_t>(start)]) < peak * 1.0e-3)
      ++start;
    int end = length;
    while (end > start + 1 && std::abs(mono[static_cast<size_t>(end - 1)]) < peak * 1.0e-4)
      --end;
    const int most = static_cast<int>(kMaxBodySeconds * sample_rate);
    end = std::min(end, start + most);
    std::vector<float> trimmed(mono.begin() + start, mono.begin() + end);

    // A short fade so a body cut at kMaxBodySeconds ends without a click.
    const int fade = std::min(static_cast<int>(0.01 * sample_rate), static_cast<int>(trimmed.size()) / 4);
    for (int i = 0; i < fade; ++i) {
      const double gain = 0.5 - 0.5 * std::cos(kPi * (i + 0.5) / fade);
      trimmed[trimmed.size() - 1 - static_cast<size_t>(i)] *= static_cast<float>(gain);
    }
    const float scale = static_cast<float>(0.99 / peak);
    for (float& sample : trimmed)
      sample *= scale;
    return trimmed;
  }

  std::shared_ptr<const Body> prepareBody(const std::vector<float>& trimmed, double sample_rate, std::string name) {
    if (trimmed.empty() || !(sample_rate > 0.0))
      return nullptr;
    double energy = 0.0;
    for (float sample : trimmed)
      energy += static_cast<double>(sample) * sample;
    if (!(energy > 1.0e-12))
      return nullptr;
    auto body = std::make_shared<Body>();
    body->name = std::move(name);
    body->sample_rate = sample_rate;
    body->samples.resize(trimmed.size());
    const double scale = 1.0 / std::sqrt(energy);
    for (size_t i = 0; i < trimmed.size(); ++i)
      body->samples[i] = static_cast<float>(trimmed[i] * scale);

    // The energy spectrum, summed over plain frames: by Parseval each frame's
    // bins add up to its energy, so the bins sum to the body's, 1.
    constexpr int size = Body::kSpectrumSize;
    body->spectrum.assign(size / 2 + 1, 0.0);
    std::vector<std::complex<double>> frame(size);
    for (size_t start = 0; start < body->samples.size(); start += size) {
      for (int i = 0; i < size; ++i) {
        const size_t index = start + static_cast<size_t>(i);
        frame[static_cast<size_t>(i)] = index < body->samples.size() ? body->samples[index] : 0.0f;
      }
      fft(frame);
      for (int k = 0; k <= size / 2; ++k) {
        const double power = std::norm(frame[static_cast<size_t>(k)]) / size;
        body->spectrum[static_cast<size_t>(k)] += (k == 0 || k == size / 2) ? power : 2.0 * power;
      }
    }
    return body;
  }

  double Voice::Loop::read(double delay) const {
    // Third-order Lagrange interpolation between the samples `delay` - 1 to
    // `delay` + 2 old; delay 1 is the sample pushed last.
    const int whole = static_cast<int>(delay);
    const double t = delay - whole;
    const int base = write - whole;
    constexpr int mask = kLineSize - 1;
    const double y0 = line[(base + 1) & mask];
    const double y1 = line[base & mask];
    const double y2 = line[(base - 1) & mask];
    const double y3 = line[(base - 2) & mask];
    const double c0 = -t * (t - 1.0) * (t - 2.0) * (1.0 / 6.0);
    const double c1 = (t + 1.0) * (t - 1.0) * (t - 2.0) * 0.5;
    const double c2 = -(t + 1.0) * t * (t - 2.0) * 0.5;
    const double c3 = (t + 1.0) * t * (t - 1.0) * (1.0 / 6.0);
    return c0 * y0 + c1 * y1 + c2 * y2 + c3 * y3;
  }

  double Voice::Loop::filter(double x) {
    // The loss filter, a one-pole low-pass, then the dispersion allpasses.
    lowpass = gain * x + pole * lowpass;
    double y = lowpass;
    if (finger > 0.0) {
      finger_state = (1.0 - finger) * y + finger * finger_state;
      y = finger_state;
    }
    else {
      finger_state = y;
    }
    for (int i = 0; i < sections; ++i) {
      const double out = allpass * y + ap_x[static_cast<size_t>(i)] - allpass * ap_y[static_cast<size_t>(i)];
      ap_x[static_cast<size_t>(i)] = y;
      ap_y[static_cast<size_t>(i)] = out;
      y = out;
    }
    return y;
  }

  Voice::Voice() {
    memory_ = vital::allocateZeroed<float>(2 * kLineSize + 2 * kCombSize + kKernelSize);
    strings_[0].line = memory_.get();
    strings_[1].line = memory_.get() + kLineSize;
    comb_ = memory_.get() + 2 * kLineSize;
    clock_comb_ = comb_ + kCombSize;
    kernel_ = clock_comb_ + kCombSize;
    configureRate(rate_);
  }

  Voice::Voice(const Voice& other) : Voice() {
    configureRate(other.rate_);
  }

  void Voice::prepare(double sample_rate) {
    if (!(sample_rate > 0.0))
      return;
    configureRate(sample_rate);
    clear();
  }

  void Voice::configureRate(double sample_rate) {
    rate_ = sample_rate;
    designs_ = {};
    finger_decay_ = std::exp(-kStep / (kFingerSeconds * rate_));
    finger_pole_ = std::exp(-2.0 * kPi * kFingerHz / rate_);
    // Broad air/wood and bridge resonances. Integrator coefficients track host oversampling.
    body_g_[0] = std::tan(kPi * std::min(460.0 / rate_, 0.4));
    body_g_[1] = std::tan(kPi * std::min(2400.0 / rate_, 0.4));
    for (size_t mode = 0; mode < body_g_.size(); ++mode) {
      const double g = body_g_[mode];
      body_normalization_[mode] = 1.0 / (1.0 + g * (1.0 + g));
    }
    body_pole_ = std::exp(-2.0 * kPi * 4800.0 / rate_);
    fade_length_ = std::max(1, static_cast<int>(rate_ * kFadeSeconds));
    follow_release_ = std::exp(-1.0 / (kFollowSeconds * rate_));
    drive_pole_ = 1.0 - 2.0 * kPi * kDcCutoff / rate_;
    clock_grain_ = clock_tone_ = -1.0;
    clock_key_body_ = nullptr;
  }

  void Voice::clear() {
    std::memset(memory_.get(), 0, sizeof(float) * (2 * kLineSize + 2 * kCombSize));
    move_samples_ = 0;
    finger_ = 0.0;
    ring_level_ = 0.0;
    ring_gain_ = 1.0;
    for (Loop& loop : strings_) {
      loop.pending_pages = 0;
      loop.write = 0;
      loop.lowpass = 0.0;
      loop.finger = 0.0;
      loop.finger_state = 0.0;
      loop.ap_x.fill(0.0);
      loop.ap_y.fill(0.0);
    }
    active_ = false;
    released_ = false;
    injecting_ = false;
    kernel_length_ = 0;
    kernel_position_ = 0;
    inject_tail_ = -1;
    x1_ = x2_ = y1_ = y2_ = 0.0;
    comb_write_ = 0;
    bow_envelope_ = 0.0;
    bow_contact_ = 1.0;
    bow_target_ = 0.0;
    rosin_ = 0.0;
    catch_mix_ = hand_motion_ = contact_tone_ = contact_tone2_ = 0.0;
    body_band_.fill(0.0);
    body_low_.fill(0.0);
    body_output_ = 0.0;
    dc_x_.fill(0.0);
    dc_y_.fill(0.0);
    quiet_samples_ = 0;
    fade_remaining_ = 0;
    impulse_envelope_ = {};
    clock_envelope_ = {};
    repeat_phase_ = 0.0;
    first_impulse_ = true;
    pending_first_ = false;
    drive_follow_ = 0.0;
    drive_x1_ = drive_y1_ = 0.0;
    clock_comb_write_ = 0;
    clock_countdown_ = 0.0;
    grain1_ = grain2_ = 0.0;
    cx1_ = cx2_ = cy1_ = cy2_ = 0.0;
    for (BodyRead& read : clock_bodies_)
      read.position = -1.0;
  }

  void Voice::Envelope::start(const Adsr& adsr) {
    if (adsr.attack > 0.0) {
      stage = kAttack;
    }
    else {
      stage = kDecay;
      value = 1.0;
    }
  }

  void Voice::Envelope::release() {
    if (stage == kIdle)
      return;
    stage = kRelease;
    release_step = -1.0;
  }

  double Voice::Envelope::next(const Adsr& adsr, double rate) {
    switch (stage) {
      case kAttack:
        value += 1.0 / std::max(1.0, adsr.attack * rate);
        if (value >= 1.0) {
          value = 1.0;
          stage = kDecay;
        }
        break;
      case kDecay: {
        const double sustain = clamp01(adsr.sustain);
        value -= (1.0 - sustain) / std::max(1.0, adsr.decay * rate);
        if (value <= sustain) {
          value = sustain;
          stage = kSustain;
        }
        break;
      }
      case kSustain:
        value = clamp01(adsr.sustain);
        break;
      case kRelease:
        if (release_step < 0.0) {
          // The release falls from wherever the note-off found the envelope.
          release_step = adsr.release > 0.0 ? value / std::max(1.0, adsr.release * rate) : value;
        }
        value -= release_step;
        if (value <= 0.0) {
          value = 0.0;
          stage = kIdle;
        }
        break;
      case kIdle:
        value = 0.0;
        break;
    }
    return value;
  }

  double Voice::lowestFrequency() const {
    return std::max(kMinFrequency, rate_ / (kLineSize - 8));
  }

  double Voice::frequencyFor(double note) const {
    const double frequency = 440.0 * std::exp2((note - 69.0) / 12.0);
    if (!std::isfinite(frequency))
      return 440.0;
    return std::clamp(frequency, lowestFrequency(), rate_ / 6.0);
  }

  double Voice::nextRandom() {
    // xorshift32, uniform in [-1, 1).
    random_ ^= random_ << 13;
    random_ ^= random_ >> 17;
    random_ ^= random_ << 5;
    return random_ * (2.0 / 4294967296.0) - 1.0;
  }

  Voice::Design Voice::design(double frequency, const Controls& controls, double damping_scale,
                              double finger) {
    double decay = std::isfinite(controls.decay) ? std::max(0.01, controls.decay) : 3.0;
    if (released_ || (excitation_ == kBow && bow_contact_ < 0.9999)) {
      // A note-off moves the decay towards kDampedDecay, in proportion on a log scale.
      double release = clamp01(controls.release);
      if (excitation_ == kBow)
        release *= smoothContact(1.0 - bow_contact_);
      const double damped = std::exp(std::log(decay) + release * (std::log(kDampedDecay) - std::log(decay)));
      decay = std::min(decay, damped);
    }
    const double damping = clamp01(controls.damping);
    const double stiffness = clamp01(controls.stiffness);
    // The main string and its detuned partner use fixed, different damping scales.
    DesignCache& cache = designs_[damping_scale == 1.0 ? 0 : 1];
    const std::array<double, 5> parameters { frequency, decay, damping, stiffness, finger };
    if (cache.parameters == parameters)
      return cache.result;
    const double period = rate_ / frequency;
    const double w0 = 2.0 * kPi * frequency / rate_;
    const std::complex<double> z = std::polar(1.0, -w0);
    // Loop gain per period for the fundamental to fall 60 dB in `decay`.
    const double loop_gain = std::pow(10.0, -3.0 / (frequency * decay));

    // Damping sets how much faster the highs die: at the reference frequency
    // they reach -60 dB in decay / 2^(9 x damping). The loss filter is the
    // one-pole low-pass with exactly that extra loss there.
    double pole = 0.0;
    const double high_decay = std::min(decay, decay * std::exp2(-9.0 * damping) * damping_scale);
    const double reference = std::min(std::max(4000.0, 3.0 * frequency), 0.45 * rate_);
    if (reference > 1.2 * frequency && high_decay < decay) {
      const double t = std::pow(10.0, -3.0 / frequency * (1.0 / high_decay - 1.0 / decay));
      const double t2 = t * t;
      const double a = 1.0 - t2 * std::cos(2.0 * kPi * reference / rate_);
      const double b = 1.0 - t2;
      pole = b / (a + std::sqrt(std::max(0.0, a * a - b * b)));
    }
    // The decay comes first: the low-pass may not cut the fundamental so far
    // below DC that holding it at `loop_gain` would lift DC past 1. On a high
    // note with a long decay that leaves its upper partials less damped.
    // DC may decay at most four times slower than the fundamental, so what
    // little reaches it dies away and the voice can end.
    const double dc_gain = std::min(kMaxDcGain, std::pow(10.0, -3.0 / (frequency * 4.0 * decay)));
    const double ceiling = std::min(loop_gain / dc_gain, 1.0 - 1.0e-12);
    {
      const double q2 = ceiling * ceiling;
      const double a = 1.0 - q2 * std::cos(w0);
      const double b = 1.0 - q2;
      pole = std::min(pole, b / (a + std::sqrt(std::max(0.0, a * a - b * b))));
    }
    pole = std::clamp(pole, 0.0, 0.995);
    // The fundamental keeps `loop_gain`; DC stays just below 1.
    // The fingertip low-pass passes DC whole; the loss filter makes up what
    // it takes from the fundamental, and the delay what it holds it back.
    const std::complex<double> fingertip = finger > 0.0 ? (1.0 - finger) / (1.0 - finger * z) : 1.0;
    const double gain = std::min(loop_gain / std::abs(fingertip) * std::abs(1.0 - pole * z), dc_gain * (1.0 - pole));
    double delay = period - phaseDelay(1.0 / (1.0 - pole * z), w0) - (finger > 0.0 ? phaseDelay(fingertip, w0) : 0.0);

    // Stiffness: allpasses whose delay falls with frequency stretch the upper
    // partials sharp, as in a stiff string. The pole is set for 48 kHz and
    // moved so the stretch covers the same hertz at every rate; together the
    // sections never take more than 40% of the period.
    double allpass = 0.0;
    int sections = 0;
    if (stiffness > 0.0005) {
      const double pole_48k = 0.92 * std::pow(stiffness, 0.7);
      double radius = std::pow(pole_48k, 48000.0 / rate_);
      const double most = 0.4 * period / kAllpassSections;
      if (most > 1.1 && radius > 0.0) {
        radius = std::min(radius, (most - 1.0) / (most + 1.0));
        allpass = -radius;
        sections = kAllpassSections;
        const std::complex<double> section = (allpass + z) / (1.0 + allpass * z);
        delay -= sections * phaseDelay(section, w0);
      }
    }

    cache.parameters = parameters;
    cache.result = { std::clamp(delay, 2.0, kLineSize - 4.0), gain, pole, allpass, sections, finger };
    return cache.result;
  }

  void Voice::buildKernel(const Strike& strike, double period, double velocity) {
    const double noise = clamp01(strike.noise);
    // excite() clears the excitation comb before filtering. Borrow it for the
    // noise component while building the deterministic component in kernel_.
    static_assert(kCombSize >= kKernelSize);
    float* grit = comb_;
    double share = noise;
    int length;
    switch (strike.excitation) {
      case kPick: {
        length = std::clamp(static_cast<int>(std::lround(0.003 * rate_)), 2, kKernelSize);
        const double scrape = 0.0008 * rate_;
        for (int i = 0; i < length; ++i) {
          kernel_[i] = i == 0 ? 1.0f : 0.0f;
          grit[i] = static_cast<float>(nextRandom() * std::exp(-i / scrape));
        }
        share *= 0.7;
        break;
      }
      case kHammer: {
        const double brightness = clamp01(strike.brightness);
        const double contact = std::clamp((5.0 - 4.0 * velocity) * (1.4 - 0.8 * brightness) * 1.0e-3, 3.0e-4, 8.0e-3);
        length = std::clamp(static_cast<int>(std::lround(contact * rate_)), 2, kKernelSize);
        for (int i = 0; i < length; ++i) {
          const double window = std::sin(kPi * (i + 0.5) / length);
          kernel_[i] = static_cast<float>(window);
          grit[i] = static_cast<float>(nextRandom() * window);
        }
        share *= 0.25;
        break;
      }
      default: {
        length = std::clamp(static_cast<int>(std::lround(period)), 2, kKernelSize);
        const int pad = std::clamp(static_cast<int>(std::lround(0.0015 * rate_ * (1.3 - 0.6 * velocity))), 2, length);
        for (int i = 0; i < length; ++i) {
          kernel_[i] = i < pad ? static_cast<float>(std::sin(kPi * (i + 0.5) / pad)) : 0.0f;
          const double window = std::sin(kPi * (i + 0.5) / length);
          grit[i] = static_cast<float>(nextRandom() * window * window);
        }
        break;
      }
    }

    double shape_energy = 0.0, grit_energy = 0.0;
    for (int i = 0; i < length; ++i) {
      shape_energy += double(kernel_[i]) * kernel_[i];
      grit_energy += double(grit[i]) * grit[i];
    }
    const double dry = std::sqrt((1.0 - share) / shape_energy);
    const double wet = grit_energy > 0.0 ? std::sqrt(share / grit_energy) : 0.0;
    for (int i = 0; i < length; ++i)
      kernel_[i] = static_cast<float>(dry * kernel_[i] + wet * grit[i]);

    // Unit energy, as a body impulse response has.
    double energy = 0.0;
    for (int i = 0; i < length; ++i)
      energy += static_cast<double>(kernel_[i]) * kernel_[i];
    if (energy > 0.0) {
      const float scale = static_cast<float>(1.0 / std::sqrt(energy));
      for (int i = 0; i < length; ++i)
        kernel_[i] *= scale;
    }
    kernel_length_ = length;
  }

  void Voice::buildCustomKernel(const Strike& strike, double period, int most) {
    const double width = strike.width_mode == kWidthPeriod ?
        std::clamp(std::isfinite(strike.width_periods) ? strike.width_periods : 0.25, 0.01, 1.0) * period :
        (std::isfinite(strike.width_seconds) ? strike.width_seconds : 0.0015) * rate_;
    const int length = std::clamp(static_cast<int>(std::lround(width)), 1, std::clamp(most, 1, kKernelSize));
    const int shape = std::clamp(strike.impulse_shape, 0, kNumImpulseShapes - 1);
    const bool bipolar = strike.polarity == kBipolar && shape != kNoiseBurst && length >= 2;
    const double skew = std::clamp(std::isfinite(strike.skew) ? strike.skew : 0.5, 0.01, 0.99);
    // Skew moves the shape's middle to `skew` of its width.
    auto warp = [skew](double u) {
      return u < skew ? 0.5 * u / skew : 0.5 + 0.5 * (u - skew) / (1.0 - skew);
    };
    auto value = [&](int index, int size) -> double {
      if (shape == kDirac)
        return index == 0 ? 1.0 : 0.0;
      const double v = warp((index + 0.5) / size);
      switch (shape) {
        case kHalfSine: return std::sin(kPi * v);
        case kRaisedCosine: return 0.5 - 0.5 * std::cos(2.0 * kPi * v);
        case kGaussian: {
          const double d = (v - 0.5) / 0.16;
          return std::exp(-0.5 * d * d);
        }
        case kTriangle: return 1.0 - std::abs(2.0 * v - 1.0);
        case kRampUp: return v;
        case kRampDown: return 1.0 - v;
        case kRectangle: return 1.0;
        case kExponential: return std::exp(-5.0 * v);
        case kSinc: {
          const double x = 8.0 * (v - 0.5);
          const double sinc = std::abs(x) < 1.0e-9 ? 1.0 : std::sin(kPi * x) / (kPi * x);
          return sinc * (0.5 - 0.5 * std::cos(2.0 * kPi * v));
        }
        case kNoiseBurst:
        default:
          return nextRandom();
      }
    };

    // Bipolar plays the shape in the first half of the width, then its negative.
    const int first = bipolar ? length / 2 : length;
    double shape_energy = 0.0;
    for (int i = 0; i < length; ++i) {
      const double sample = i < first ? value(i, first) : -value(i - first, length - first);
      kernel_[i] = static_cast<float>(sample);
      shape_energy += sample * sample;
    }

    // Noise blends in a windowed burst, drawn twice from the same seed: once
    // for its energy, once to add, so nothing is allocated.
    const double noise = shape == kNoiseBurst ? 0.0 : clamp01(strike.noise);
    if (noise > 0.0 && shape_energy > 0.0) {
      auto window = [length](int i) { return length > 1 ? std::sin(kPi * (i + 0.5) / length) : 1.0; };
      const uint32_t seed = random_;
      double grit_energy = 0.0;
      for (int i = 0; i < length; ++i) {
        const double grit = nextRandom() * window(i);
        grit_energy += grit * grit;
      }
      random_ = seed;
      const double dry = std::sqrt((1.0 - noise) / shape_energy);
      const double wet = grit_energy > 0.0 ? std::sqrt(noise / grit_energy) : 0.0;
      for (int i = 0; i < length; ++i)
        kernel_[i] = static_cast<float>(dry * kernel_[i] + wet * nextRandom() * window(i));
    }

    double energy = 0.0;
    for (int i = 0; i < length; ++i)
      energy += static_cast<double>(kernel_[i]) * kernel_[i];
    if (energy > 0.0) {
      const float scale = static_cast<float>(1.0 / std::sqrt(energy));
      for (int i = 0; i < length; ++i)
        kernel_[i] *= scale;
    }
    kernel_length_ = length;
  }

  double Voice::repeatInterval(const Controls& controls, double frequency) const {
    double hz = controls.repeat_mode == kRepeatHertz ? controls.repeat_hz : controls.repeat_ratio * frequency;
    if (!std::isfinite(hz))
      hz = frequency;
    return rate_ / std::clamp(hz, 0.05, 0.5 * rate_);
  }

  void Voice::fireImpulse(double level, double period, int most) {
    // A noisy impulse draws new noise each time, so the repeats do not buzz.
    if (custom_strike_.impulse_shape == kNoiseBurst || clamp01(custom_strike_.noise) > 0.0)
      buildCustomKernel(custom_strike_, period, most);
    kernel_position_ = 0;
    impulse_level_ = level;
    first_impulse_ = false;
    inject_tail_ = -1;
    injecting_ = true;
  }

  double Voice::driveLimit(double envelope) const {
    // A gate rather than a ratio: scaling by target / level settles a drive
    // landing on the partials at the square root of its overshoot, which on a
    // long low note is still several times the target. Closing over the top
    // 30% holds it there whatever the decay.
    const double target = kDriveCeiling * velocity_gain_ * std::max(0.0, envelope);
    if (!(target > 0.0))
      return 0.0;
    return std::clamp((target - drive_follow_) / (0.3 * target), 0.0, 1.0);
  }

  void Voice::updateClock(const Controls& controls, double frequency, const Body* body) {
    const double period = rate_ / frequency;
    const double position = std::clamp(std::isfinite(controls.clock_position) ? controls.clock_position : 0.1,
                                       0.02, 0.5);
    clock_comb_delay_ = std::clamp(position * period, 1.0, kCombSize - 2.0);
    const double grain = std::isfinite(controls.clock_grain) ? std::clamp(controls.clock_grain, 0.0, 0.002) : 0.0;
    const double tone = std::clamp(std::isfinite(controls.clock_tone) ? controls.clock_tone : 3000.0, 20.0,
                                   0.45 * rate_);
    auto changed = [](double value, double previous) {
      return std::abs(value - previous) > 0.01 * std::abs(previous) + 1.0e-12;
    };
    const bool redesign = changed(grain, clock_grain_) || changed(tone, clock_tone_);
    if (redesign) {
      designClockFilter(grain, tone);
      clock_grain_ = grain;
      clock_tone_ = tone;
    }
    clock_norm_ = std::min(std::sqrt(period / (3.0 * clock_filter_energy_)), clock_peak_limit_);

    if (!redesign && body == clock_key_body_)
      return;
    clock_key_body_ = body;
    clock_body_scale_ = 0.0;
    if (body != nullptr && !body->spectrum.empty()) {
      double body_energy = 0.0;
      const int bins = static_cast<int>(body->spectrum.size());
      const double bin_hz = body->sample_rate / Body::kSpectrumSize;
      for (int k = 0; k < bins; ++k) {
        const double bin_w = 2.0 * kPi * k * bin_hz / rate_;
        if (bin_w >= kPi)
          break;
        const std::complex<double> z = std::polar(1.0, -bin_w);
        std::complex<double> response = (cb0_ + cb2_ * z * z) / (1.0 + ca1_ * z + ca2_ * z * z);
        if (grain_pole_ > 0.0) {
          const std::complex<double> pole = (1.0 - grain_pole_) / (1.0 - grain_pole_ * z);
          response *= pole * pole * grain_gain_;
        }
        body_energy += body->spectrum[static_cast<size_t>(k)] * std::norm(response);
      }
      // The shared clock gain already normalizes the dry filter response.
      if (body_energy > 1.0e-12)
        clock_body_scale_ = std::sqrt(clock_filter_energy_ * (body->sample_rate / rate_) / body_energy);
    }
  }

  void Voice::designClockFilter(double grain, double tone) {
    // The grain: two one-poles, each a quarter of its length, scaled so an
    // impulse keeps its energy.
    if (grain * rate_ >= 1.0) {
      grain_pole_ = std::exp(-4.0 / (grain * rate_));
      const double a = grain_pole_;
      const double one = 1.0 - a;
      const double energy = one * one * one * one * (1.0 + a * a) / std::pow(1.0 - a * a, 3.0);
      grain_gain_ = 1.0 / std::sqrt(energy);
    }
    else {
      grain_pole_ = 0.0;
      grain_gain_ = 1.0;
    }
    // A band-pass with unit gain at its centre.
    const double w = 2.0 * kPi * tone / rate_;
    const double alpha = std::sin(w) / (2.0 * kClockQ);
    const double a0 = 1.0 + alpha;
    cb0_ = alpha / a0;
    cb2_ = -alpha / a0;
    ca1_ = -2.0 * std::cos(w) / a0;
    ca2_ = (1.0 - alpha) / a0;

    // Each impulse carries a pluck's energy after the grain and band-pass,
    // never peaking above kExcitationPeak, as excite() scales a pluck.
    double energy = 0.0;
    double peak = 0.0;
    {
      double g1 = 0.0, g2 = 0.0, x1 = 0.0, x2 = 0.0, y1 = 0.0, y2 = 0.0;
      const int samples = std::min(16384, static_cast<int>(0.05 * rate_) + 64);
      // Both filters have decayed by at least 16 time constants at this point.
      const double radius = std::max(grain_pole_, std::sqrt(ca2_));
      const int settled = 4 + static_cast<int>(std::min(double(samples), -16.0 / std::log(radius)));
      for (int i = 0; i < std::min(samples, settled); ++i) {
        double x = i == 0 ? 1.0 : 0.0;
        if (grain_pole_ > 0.0) {
          g1 = (1.0 - grain_pole_) * x + grain_pole_ * g1;
          g2 = (1.0 - grain_pole_) * g1 + grain_pole_ * g2;
          x = g2 * grain_gain_;
        }
        const double y = cb0_ * x + cb2_ * x2 - ca1_ * y1 - ca2_ * y2;
        x2 = x1; x1 = x; y2 = y1; y1 = y;
        energy += y * y;
        peak = std::max(peak, std::abs(y));
      }
    }
    clock_filter_energy_ = energy;
    clock_peak_limit_ = kExcitationPeak / peak;
  }

  void Voice::customChunk(const Controls& controls, const Body* body, double frequency, int length, double* out) {
    const double period = rate_ / frequency;
    const double mix = body != nullptr ? clamp01(controls.body_mix) : 0.0;
    const double body_step = body != nullptr ? body->sample_rate / rate_ : 0.0;
    const int body_length = body != nullptr ? static_cast<int>(body->samples.size()) : 0;
    // The share of its energy the string loses each period. Clock noise is
    // random, so its impulses add as energy: each carries the loss over r, r
    // being impulses a period, and the noise settles near one pluck's energy.
    // driveLimit holds back what the clock adds on top.
    const double decay = std::isfinite(controls.decay) ? std::max(0.01, controls.decay) : 3.0;
    const double loop_gain = std::pow(10.0, -3.0 / (frequency * decay));
    const double loss = 1.0 - loop_gain * loop_gain;

    const Adsr& impulse = controls.impulse_envelope;
    repeats_ = impulse.attack > 0.0 || impulse.decay > 0.0 || impulse.sustain > 0.0;
    const double interval = repeatInterval(controls, frequency);
    const double repeat_step = 1.0 / interval;
    // Repeats faster than the note's period land several times on each
    // partial before the limit sees them: each carries less.
    const double repeat_scale = std::min(1.0, std::sqrt(interval / period));
    const int most = repeats_ ? std::clamp(static_cast<int>(interval), 1, kKernelSize) : kKernelSize;

    const bool clock = controls.clock;
    if (clock)
      updateClock(controls, frequency, controls.clock_body && mix > 0.0 ? body : nullptr);
    const double density = std::clamp(std::isfinite(controls.clock_density) ? controls.clock_density : 50.0, 0.1,
                                      0.5 * rate_);
    const double clock_interval = rate_ / density;
    const double clock_scale = std::min(1.0, std::sqrt(loss * clock_interval / period));
    const double clock_mix = clock && controls.clock_body ? mix : 0.0;
    const double clock_level = clamp01(controls.clock_level);
    const double jitter = clamp01(controls.clock_jitter);
    const double variation = clamp01(controls.clock_variation);
    const bool random_sign = controls.clock_polarity != kClockPositive;

    const int whole = static_cast<int>(comb_delay_);
    const double fraction = comb_delay_ - whole;
    const int clock_whole = static_cast<int>(clock_comb_delay_);
    const double clock_fraction = clock_comb_delay_ - clock_whole;
    constexpr int mask = kCombSize - 1;

    for (int i = 0; i < length; ++i) {
      if (!injecting_) {
        out[i] = 0.0;
        continue;
      }
      bool sounding = false;

      // The impulse, repeating while its envelope is up. driveLimit keeps
      // the string near the envelope's level, so a held note neither grows
      // without end nor falls silent.
      const bool attacking = impulse_envelope_.stage == Envelope::kAttack;
      const double envelope = impulse_envelope_.next(impulse, rate_);
      if (repeats_ && impulse_envelope_.live()) {
        sounding = true;
        bool fire = false;
        repeat_phase_ += repeat_step;
        if (repeat_phase_ >= 1.0) {
          repeat_phase_ -= std::floor(repeat_phase_);
          fire = true;
        }
        // The attack's peak strikes too, unless a repeat just did, so an
        // attack shorter than the repeats delays the strike instead of losing it.
        if (attacking && impulse_envelope_.stage != Envelope::kAttack) {
          fire = fire || pending_first_ || repeat_phase_ > 0.5;
          repeat_phase_ = 0.0;
        }
        if (fire) {
          const double level = envelope * repeat_scale * driveLimit(envelope);
          if (level > 1.0e-6) {
            if (pending_first_) {
              // The note's first audible impulse: it plays the body, as a strike does.
              kernel_position_ = 0;
              impulse_level_ = level;
              body_level_ = level;
              body_position_ = 0.0;
              first_impulse_ = true;
              pending_first_ = false;
            }
            else {
              fireImpulse(level, period, most);
            }
          }
        }
      }
      double source = 0.0;
      if (kernel_position_ < kernel_length_) {
        const double dry = first_impulse_ ? 1.0 - mix : 1.0;
        source += impulse_level_ * dry * dry_scale_ * kernel_[kernel_position_++];
        sounding = true;
      }
      if (mix > 0.0 && body_position_ < body_length) {
        source += body_level_ * mix * body_scale_ * body->sampleAt(body_position_);
        body_position_ += body_step;
        sounding = true;
      }
      const double y = b0_ * source + b1_ * x1_ + b2_ * x2_ - a1_ * y1_ - a2_ * y2_;
      x2_ = x1_; x1_ = source; y2_ = y1_; y1_ = y;
      comb_[comb_write_] = static_cast<float>(y);
      const double late = (1.0 - fraction) * comb_[(comb_write_ - whole) & mask] +
                          fraction * comb_[(comb_write_ - whole - 1) & mask];
      comb_write_ = (comb_write_ + 1) & mask;
      double drive = y - late;

      // The clock noise: impulses at random or steady spacing, each playing
      // the body when it is on.
      if (clock) {
        const double clock_envelope = clock_envelope_.next(controls.clock_envelope, rate_);
        double click = 0.0;
        if (clock_envelope_.live()) {
          sounding = true;
          clock_countdown_ -= 1.0;
          for (int fired = 0; clock_countdown_ <= 0.0 && fired < 4; ++fired) {
            // From a steady clock (0) to exponential, Poisson spacing (1).
            const double u = 0.5 * (1.0 + nextRandom());
            const double spacing = (1.0 - jitter) + jitter * -std::log(std::max(1.0e-9, 1.0 - u));
            clock_countdown_ += std::max(1.0, clock_interval * spacing);
            const double level = clock_envelope * clock_level;
            double amplitude = level * clock_scale * driveLimit(level) *
                               (1.0 - variation * 0.5 * (1.0 + nextRandom()));
            if (random_sign && nextRandom() < 0.0)
              amplitude = -amplitude;
            click += (1.0 - clock_mix) * amplitude;
            if (clock_mix > 0.0 && clock_body_scale_ > 0.0 && amplitude != 0.0) {
              // A free read, or the one furthest along.
              BodyRead* slot = &clock_bodies_[0];
              for (BodyRead& read : clock_bodies_) {
                if (read.position < 0.0) {
                  slot = &read;
                  break;
                }
                if (read.position > slot->position)
                  slot = &read;
              }
              slot->position = 0.0;
              slot->level = amplitude;
            }
          }
        }
        if (clock_mix > 0.0) {
          for (BodyRead& read : clock_bodies_) {
            if (read.position < 0.0)
              continue;
            if (read.position >= body_length) {
              read.position = -1.0;
              continue;
            }
            click += read.level * clock_mix * clock_body_scale_ * body->sampleAt(read.position);
            read.position += body_step;
            sounding = true;
          }
        }
        double x = click * clock_norm_;
        if (grain_pole_ > 0.0) {
          grain1_ = (1.0 - grain_pole_) * x + grain_pole_ * grain1_;
          grain2_ = (1.0 - grain_pole_) * grain1_ + grain_pole_ * grain2_;
          x = grain2_ * grain_gain_;
        }
        const double band = cb0_ * x + cb2_ * cx2_ - ca1_ * cy1_ - ca2_ * cy2_;
        cx2_ = cx1_; cx1_ = x; cy2_ = cy1_; cy1_ = band;
        clock_comb_[clock_comb_write_] = static_cast<float>(band);
        const double clock_late = (1.0 - clock_fraction) * clock_comb_[(clock_comb_write_ - clock_whole) & mask] +
                                  clock_fraction * clock_comb_[(clock_comb_write_ - clock_whole - 1) & mask];
        clock_comb_write_ = (clock_comb_write_ + 1) & mask;
        drive += band - clock_late;
      }
      // The repeats' changing levels carry sub-audio content that the loop,
      // whose DC dies four times slower than its fundamental, would hold as
      // an offset long after release: block it before the loop.
      const double blocked = drive - drive_x1_ + drive_pole_ * drive_y1_;
      drive_x1_ = drive;
      drive_y1_ = blocked;
      out[i] = blocked * velocity_gain_;

      // Once every source is done, the filters ring down and the combs let
      // out what they hold.
      if (sounding)
        inject_tail_ = -1;
      else if (inject_tail_ < 0)
        inject_tail_ = std::max(whole, clock_whole) + 2048;
      if (inject_tail_ >= 0 && inject_tail_-- == 0)
        injecting_ = false;
    }
  }

  void Voice::strike(const Strike& strike, const Controls& controls, const Body* body) {
    if (fade_remaining_ > 0)
      clear();
    const int excitation = std::clamp(strike.excitation, 0, kNumExcitations - 1);
    // The bow's two delay lines and a plucked string's two strings hold different things.
    if (active_ && (excitation == kBow) != (excitation_ == kBow))
      clear();

    random_ = strike.seed != 0 ? strike.seed : 0x9e3779b9u;
    for (int i = 0; i < 4; ++i)
      nextRandom();
    excitation_ = excitation;
    released_ = false;
    // A fresh pluck: no finger is settling on the string.
    move_samples_ = 0;
    finger_ = 0.0;
    const double velocity = clamp01(strike.velocity);
    const double frequency = frequencyFor(controls.note);
    // A re-strike adds its energy to what still rings.
    ring_level_ = std::hypot(active_ ? ring_level_ : 0.0, atlas::fretboard::strikeLevel(velocity));

    const double detune = std::isfinite(controls.detune) ? std::max(0.0, controls.detune) : 0.0;
    const bool was_active = active_;
    // A second string joins on a strike with Detune up, and plays on once it has.
    const bool second_starts = excitation != kBow && detune > 0.0 && !(was_active && two_strings_);
    if (!was_active) {
      // Start from the tuned delay rather than ramping up to it.
      const Design first = design(frequency, controls, 1.0);
      strings_[0].delay = strings_[1].delay = first.delay;
      if (excitation == kBow) {
        const double total = std::max(4.0, first.delay);
        const double bridge = bridgeDelay(total, controls.position);
        strings_[1].delay = bridge;
        strings_[0].delay = total - bridge;
      }
      two_strings_ = false;
    }
    if (second_starts) {
      const double second = std::min(frequency * std::exp2(detune / 1200.0), rate_ / 6.0);
      strings_[1].delay = design(second, controls, 0.85).delay;
      two_strings_ = true;
    }
    active_ = true;
    quiet_samples_ = 0;

    // Restrike damping: before the new excitation leaves the string, the
    // pick, finger or hammer touching it dulls the ringing at once, taking the
    // partials above the first few, and takes some of its level over the
    // contact time. The new excitation is added in physical units, so it
    // keeps its own level and brightness.
    const double contact = clamp01(strike.contact_damping);
    if (was_active && excitation != kBow && contact > 0.0) {
      const double corner = std::clamp(kRestrikeCornerRatio * frequency, kRestrikeMinHz, kFingerHz);
      const double pole = std::exp(-2.0 * kPi * corner / rate_);
      for (Loop& loop : strings_)
        loop.smooth(contact, pole);
      const double seconds = contactSeconds(excitation);
      move_samples_ = std::max(1, static_cast<int>(std::lround(seconds * rate_)));
      loss_per_sample_ = std::pow(1.0 - (1.0 - kRestrikeKeeps) * contact, 1.0 / move_samples_);
      if (ring_gain_ < 1.0 / 256.0) {
        for (Loop& loop : strings_)
          loop.rebase(ring_gain_);
        ring_gain_ = 1.0;
      }
    }

    if (excitation == kBow) {
      // Strike velocity sets the stroke's reference speed and audible attack.
      bow_speed_ = 0.03 + 0.2 * velocity;
      stroke_grain_ = 1.0;
      const double accent = clamp01((velocity - 0.8) / 0.2);
      const double catch_draw = 0.5 * (1.0 + nextRandom());
      catch_depth_ = catch_draw < 0.45 * accent * accent ? 0.85 + 0.08 * nextRandom() : 0.0;
      if (!was_active) {
        speed_trim_ = 2.0 * clamp01(controls.bow_speed);
        // Start the two travelling waves in phase for one slip per period.
        // The velocity at contact is the difference of the ramp and its delayed
        // reflection: constant through the stick, with a single returning corner.
        const double period = strings_[0].delay + strings_[1].delay;
        const double bridge = strings_[1].delay;
        const double amplitude = std::min(1.5, bow_speed_ * period / bridge);
        const double corner_width = std::min(0.12, 0.002 * frequency);
        for (int side = 0; side < 2; ++side) {
          Loop& line = strings_[side];
          for (int age = 1; age <= static_cast<int>(std::ceil(line.delay)) + 2; ++age) {
            const double phase = 0.5 - (age + (side == 0 ? bridge : 0.0)) / period;
            const double saw = phase - std::floor(phase) - 0.5;
            const double corner = std::max(0.0, (std::abs(saw) - 0.5 + corner_width) / corner_width);
            const double ramp = saw - std::copysign(0.5 * corner * corner, saw);
            line.line[(line.write - age) & (kLineSize - 1)] =
                static_cast<float>((side == 0 ? -amplitude : amplitude) * ramp);
          }
        }
      }
      bow_target_ = 1.0;
      bow_attack_ = 1.0 - std::exp(-1.0 / ((0.02 + 0.12 * (1.0 - velocity)) * rate_));
      bow_release_ = 1.0 - std::exp(-1.0 / (0.06 * rate_));
      injecting_ = false;
      return;
    }
    if (excitation == kCustom) {
      clock_key_body_ = nullptr;
      custom_strike_ = strike;
      const Adsr& impulse = controls.impulse_envelope;
      repeats_ = impulse.attack > 0.0 || impulse.decay > 0.0 || impulse.sustain > 0.0;
      impulse_envelope_.start(impulse);
      clock_envelope_.start(controls.clock_envelope);
      repeat_phase_ = 0.0;
      if (!was_active) {
        const double density = std::clamp(std::isfinite(controls.clock_density) ? controls.clock_density : 50.0,
                                          0.1, 0.5 * rate_);
        clock_countdown_ = 0.5 * (1.0 + nextRandom()) * rate_ / density;
        drive_follow_ = 0.0;
      }
    }
    excite(strike, controls, body, frequency, 1.0);
    if (excitation == kCustom) {
      // Without an attack the first impulse strikes as the note starts. With
      // one it waits for the first repeat or the attack's peak, and the
      // repeats swell in.
      impulse_level_ = impulse_envelope_.value;
      body_level_ = impulse_level_;
      first_impulse_ = true;
      pending_first_ = !(impulse_level_ > 0.0);
      if (pending_first_) {
        kernel_position_ = kernel_length_;
        body_position_ = 1.0e30;
      }
    }
  }

  void Voice::legato(const Strike& strike, const Controls& controls, const Body* body, double from_note) {
    const int excitation = std::clamp(strike.excitation, 0, kNumExcitations - 1);
    if (!active_ || fade_remaining_ > 0 || excitation != excitation_) {
      this->strike(strike, controls, body);
      return;
    }
    released_ = false;
    quiet_samples_ = 0;
    if (excitation_ == kBow) {
      // Retune the waves already travelling along both sides of the bow.
      // Sweeping the taps through stationary history skips (or repeats) the
      // slip corner, which circulates as a buzz on a long bass string.
      const double frequency = frequencyFor(controls.note);
      const double total = std::max(4.0, design(frequency, controls, 1.0).delay);
      const double bridge = bridgeDelay(total, controls.position);
      for (int side = 0; side < 2; ++side) {
        Loop& line = strings_[side];
        const double length = side == 0 ? total - bridge : bridge;
        resizeHistory(line.line, kLineSize, line.write, line.delay, length);
        line.delay = length;
      }
      if (catch_mix_ > 1.0e-5 || (catch_depth_ > 0.0 && stroke_grain_ > 0.12)) {
        const double old_half = std::clamp(0.5 * rate_ / frequencyFor(from_note), 1.0, kCombSize - 2.0);
        const double new_half = std::clamp(0.5 * rate_ / frequency, 1.0, kCombSize - 2.0);
        resizeHistory(comb_, kCombSize, comb_write_, old_half, new_half);
      }
      bow_target_ = 1.0;
      return;
    }

    random_ = strike.seed != 0 ? strike.seed : 0x9e3779b9u;
    for (int i = 0; i < 4; ++i)
      nextRandom();
    // The string reaches its new length over a few milliseconds, and the
    // fingertip damps the highs while it settles (renderPlucked).
    move_samples_ = std::max(1, static_cast<int>(std::lround(kLengthMoveSeconds * rate_)));
    finger_ = 1.0;
    finger_step_remaining_ = kStep;
    // Attenuate the circulating wave over the move, the more for a finger
    // landing softer than the string rings (fretboard::fingerKeeps). The
    // excitation is in physical units, so each sample it adds feels only the
    // remaining loss.
    const double strike_level = atlas::fretboard::strikeLevel(clamp01(strike.velocity));
    const double keeps = atlas::fretboard::fingerKeeps(controls.note >= from_note ? kHammerOnKeeps : kPullOffKeeps,
                                                       strike_level, ring_level_);
    ring_level_ = std::hypot(ring_level_ * keeps,
                             strike_level * (controls.note >= from_note ? kHammerOnLevel : kPullOffLevel));
    loss_per_sample_ = std::pow(keeps, 1.0 / move_samples_);
    if (ring_gain_ < 1.0 / 256.0) {
      for (Loop& loop : strings_)
        loop.rebase(ring_gain_);
      ring_gain_ = 1.0;
    }

    if (excitation_ == kCustom) {
      // The custom impulse strikes once more, at a finger's level; the
      // envelopes and the clock run on.
      const double frequency = frequencyFor(controls.note);
      const double level = controls.note >= from_note ? kHammerOnLevel : kPullOffLevel;
      const int most = repeats_ ? std::clamp(static_cast<int>(repeatInterval(controls, frequency)), 1, kKernelSize) :
                                  kKernelSize;
      if (!injecting_) {
        x1_ = x2_ = y1_ = y2_ = 0.0;
        body_position_ = 1.0e30;
      }
      fireImpulse(level, rate_ / frequency, most);
      return;
    }

    // The finger adds a soft, round pluck of its own: a hammer-on as the
    // fingertip lands, darker and quieter; a pull-off as it leaves.
    Strike finger = strike;
    finger.excitation = kPluck;
    finger.noise = 0.2 * clamp01(strike.noise);
    double level = 0.0;
    if (controls.note >= from_note) {
      finger.brightness = clamp01(strike.brightness - 0.3);
      level = kHammerOnLevel;
    }
    else {
      finger.brightness = clamp01(strike.brightness - 0.15);
      level = kPullOffLevel;
    }
    excite(finger, controls, body, frequencyFor(controls.note), level);
  }

  void Voice::excite(const Strike& strike, const Controls& controls, const Body* body, double frequency,
                     double level) {
    const double velocity = clamp01(strike.velocity);
    const double period = rate_ / frequency;
    // Each pluck lands a little differently.
    const double position = std::clamp(controls.position * (1.0 + 0.04 * nextRandom()), 0.02, 0.5);
    const double brightness = clamp01(strike.brightness) + 0.03 * nextRandom();
    if (strike.excitation == kCustom) {
      const int most = repeats_ ? std::clamp(static_cast<int>(repeatInterval(controls, frequency)), 1, kKernelSize) :
                                  kKernelSize;
      buildCustomKernel(strike, period, most);
    }
    else {
      buildKernel(strike, period, velocity);
    }

    // The excitation's low-pass: brighter for a brighter setting and, by
    // Velocity brightness, for a harder strike; it follows the pitch.
    const double velocity_brightness = clamp01(strike.velocity_brightness);
    // 0% puts the corner at the fundamental, 100% six octaves above it.
    const double octaves = 6.0 * brightness + 4.0 * velocity_brightness * (velocity - 0.75);
    const double cutoff = std::clamp(frequency * std::exp2(octaves), std::min(60.0, 0.4 * rate_), 0.45 * rate_);
    const double w = 2.0 * kPi * cutoff / rate_;
    const double alpha = std::sin(w) / (2.0 * 0.70710678118654752);
    const double a0 = 1.0 + alpha;
    b0_ = (1.0 - std::cos(w)) * 0.5 / a0;
    b1_ = (1.0 - std::cos(w)) / a0;
    b2_ = b0_;
    a1_ = -2.0 * std::cos(w) / a0;
    a2_ = (1.0 - alpha) / a0;

    // The pluck position: a comb on the excitation, the reflection from the
    // nearer end arriving position x period later.
    comb_delay_ = std::clamp(position * period, 1.0, kCombSize - 2.0);

    // Level: the filtered excitation carries the energy of a noise burst a
    // period long at full scale, but never peaks above kExcitationPeak, so a
    // sharp pick on a low string stays in range.
    double energy = 0.0;
    double peak = 0.0;
    {
      double x1 = 0.0, x2 = 0.0, y1 = 0.0, y2 = 0.0;
      std::fill(comb_, comb_ + kCombSize, 0.0f);
      const int whole = static_cast<int>(comb_delay_);
      const double fraction = comb_delay_ - whole;
      const int total = std::min(kKernelSize + kCombSize, kernel_length_ + whole + 1024);
      for (int i = 0; i < total; ++i) {
        const double x = i < kernel_length_ ? kernel_[i] : 0.0;
        const double y = b0_ * x + b1_ * x1 + b2_ * x2 - a1_ * y1 - a2_ * y2;
        x2 = x1; x1 = x; y2 = y1; y1 = y;
        const int index = i & (kCombSize - 1);
        comb_[index] = static_cast<float>(y);
        const double late = (1.0 - fraction) * comb_[(index - whole) & (kCombSize - 1)] +
                            fraction * comb_[(index - whole - 1) & (kCombSize - 1)];
        const double out = i >= whole + 1 ? y - late : y;
        energy += out * out;
        peak = std::max(peak, std::abs(out));
      }
      std::fill(comb_, comb_ + kCombSize, 0.0f);
    }
    const double by_energy = energy > 0.0 ? std::sqrt(period / 3.0 / energy) : 0.0;
    const double norm = std::min(by_energy, peak > 0.0 ? kExcitationPeak / peak : 1.0);
    dry_scale_ = norm;
    velocity_gain_ = 0.12 + 0.88 * std::pow(velocity, 1.6);
    gain_ = level * velocity_gain_;

    // The body gets the energy the bare excitation would after the same
    // low-pass and comb, and the same cut if that one peaked too high: its
    // spectrum weighted by both, the comb as 2 - 2 cos(w x position).
    body_scale_ = 0.0;
    if (body != nullptr && !body->spectrum.empty() && by_energy > 0.0) {
      double body_energy = 0.0;
      const int bins = static_cast<int>(body->spectrum.size());
      const double bin_hz = body->sample_rate / Body::kSpectrumSize;
      for (int k = 0; k < bins; ++k) {
        const double w = 2.0 * kPi * k * bin_hz / rate_;
        if (w >= kPi)
          break;
        const std::complex<double> z = std::polar(1.0, -w);
        const std::complex<double> response = (b0_ + b1_ * z + b2_ * z * z) / (1.0 + a1_ * z + a2_ * z * z);
        body_energy += body->spectrum[static_cast<size_t>(k)] * std::norm(response) *
                       (2.0 - 2.0 * std::cos(w * comb_delay_));
      }
      if (body_energy > 1.0e-12)
        body_scale_ = std::sqrt((body->sample_rate / rate_) * period / (3.0 * body_energy)) * (norm / by_energy);
    }

    x1_ = x2_ = y1_ = y2_ = 0.0;
    comb_write_ = 0;
    kernel_position_ = 0;
    body_position_ = 0.0;
    inject_tail_ = -1;
    injecting_ = true;
  }

  void Voice::Loop::rebase(double scale) {
    // Delay pages may still carry a gain from an earlier rebase.
    if (pending_pages == 0)
      page_gains.fill(scale);
    else {
      for (double& gain : page_gains)
        gain *= scale;
    }
    pending_pages = static_cast<int>(page_gains.size());
    lowpass *= scale;
    finger_state *= scale;
    for (int i = 0; i < 4; ++i) {
      ap_x[i] *= scale;
      ap_y[i] *= scale;
    }
  }

  void Voice::Loop::applyPageGain(int index) {
    const int page = (index & (kLineSize - 1)) / kPageSize;
    const double scale = page_gains[page];
    if (scale == 1.0)
      return;
    float* data = line + page * kPageSize;
    for (int i = 0; i < kPageSize; ++i)
      data[i] = static_cast<float>(data[i] * scale);
    page_gains[page] = 1.0;
    --pending_pages;
  }

  void Voice::Loop::smooth(double amount, double pole) {
    constexpr int mask = kLineSize - 1;
    // The samples the read tap reaches over the next trip, with its taps.
    const int length = std::min(kLineSize - 8, static_cast<int>(delay) + 4);
    const int start = write - length;
    if (pending_pages > 0) {
      for (int offset = 0; offset < length; offset += kPageSize)
        applyPageGain(start + offset);
      applyPageGain(write - 1);
    }
    // Each pass starts from the sample at its end, so both ends of the trip,
    // which meet in the ringing wave, stay as they were.
    // Each pass blends in by `amount`; the filter runs on what it reads.
    double state = line[start & mask];
    for (int i = 0; i < length; ++i) {
      float& sample = line[(start + i) & mask];
      state = pole * state + (1.0 - pole) * sample;
      sample = static_cast<float>(sample + amount * (state - sample));
    }
    state = line[(write - 1) & mask];
    for (int i = length - 1; i >= 0; --i) {
      float& sample = line[(start + i) & mask];
      state = pole * state + (1.0 - pole) * sample;
      sample = static_cast<float>(sample + amount * (state - sample));
    }
  }

  double Voice::Loop::advancePlucked(double excitation) {
    if (pending_pages > 0) {
      // The four interpolation taps can span two pages, including at wrap.
      const int base = write - static_cast<int>(delay);
      applyPageGain(base - 2);
      applyPageGain(base + 1);
      applyPageGain(write);
    }
    const double sample = filter(read(delay)) + excitation;
    push(sample);
    return sample;
  }

  void Voice::noteOff() {
    if (!active_)
      return;
    released_ = true;
    bow_target_ = 0.0;
    impulse_envelope_.release();
    clock_envelope_.release();
  }

  void Voice::kill() {
    if (!active_ || fade_remaining_ > 0)
      return;
    fade_remaining_ = fade_length_;
  }

  double Voice::bowTable(double velocity, double slope) const {
    // The STK's BowTable: friction falls as the bow slips faster.
    const double x = std::abs(velocity * slope) + 0.75;
    const double x2 = x * x;
    return std::clamp(1.0 / (x2 * x2), 0.01, 0.98);
  }

  void Voice::renderPlucked(const Controls& controls, double from_note, const Body* body,
                            float* left, float* right, int count) {
    const double mix = body != nullptr ? clamp01(controls.body_mix) : 0.0;
    const double body_step = body != nullptr ? body->sample_rate / rate_ : 0.0;
    const int body_length = body != nullptr ? static_cast<int>(body->samples.size()) : 0;
    const double detune = std::isfinite(controls.detune) ? std::max(0.0, controls.detune) : 0.0;
    const int whole = static_cast<int>(comb_delay_);
    const double fraction = comb_delay_ - whole;

    for (int position = 0; position < count;) {
      int length = std::min(finger_ > 0.0 ? finger_step_remaining_ : kStep, count - position);
      if (move_samples_ > 0)
        length = std::min(length, move_samples_);
      const double note = from_note + (controls.note - from_note) * (position + length) / count;
      const double frequency = frequencyFor(note);
      Loop& first = strings_[0];
      Loop& second = strings_[1];
      // After a hammer-on or pull-off the string reaches its new length over
      // a few milliseconds, as the finger presses it down, and the fingertip
      // damps the kink the change leaves.
      const double finger = finger_ * finger_pole_;
      const double ramp_samples = move_samples_ > 0 ? move_samples_ :
          (finger_ > 0.0 && from_note == controls.note ? finger_step_remaining_ : length);
      const double share = length / ramp_samples;
      if (finger_ > 0.0) {
        finger_step_remaining_ -= length;
        if (finger_step_remaining_ == 0) {
          finger_ *= finger_decay_;
          if (finger_ < 1.0e-3)
            finger_ = 0.0;
          finger_step_remaining_ = kStep;
        }
      }
      const Design one = design(frequency, controls, 1.0, finger);
      first.gain = one.gain;
      first.pole = one.pole;
      first.allpass = one.allpass;
      first.sections = one.sections;
      first.finger = one.finger;
      const double first_step = (one.delay - first.delay) * share / length;
      double second_step = 0.0;
      if (two_strings_) {
        const double detuned = std::min(frequency * std::exp2(detune / 1200.0), rate_ / 6.0);
        const Design two = design(detuned, controls, 0.85, finger);
        second.gain = two.gain;
        second.pole = two.pole;
        second.allpass = two.allpass;
        second.sections = two.sections;
        second.finger = two.finger;
        second_step = (two.delay - second.delay) * share / length;
      }

      const bool custom = excitation_ == kCustom;
      std::array<double, kStep> drive {};
      if (custom && injecting_)
        customChunk(controls, body, frequency, length, drive.data());

      double inverse_gain = 1.0 / ring_gain_;
      for (int i = 0; i < length; ++i) {
        if (move_samples_ > 0) {
          ring_gain_ *= loss_per_sample_;
          inverse_gain = 1.0 / ring_gain_;
          --move_samples_;
        }
        double excitation = drive[static_cast<size_t>(i)];
        if (injecting_ && !custom) {
          double source = 0.0;
          bool sounding = false;
          if (kernel_position_ < kernel_length_) {
            source += (1.0 - mix) * dry_scale_ * kernel_[kernel_position_++];
            sounding = true;
          }
          if (mix > 0.0 && body_position_ < body_length) {
            source += mix * body_scale_ * body->sampleAt(body_position_);
            body_position_ += body_step;
            sounding = true;
          }
          const double y = b0_ * source + b1_ * x1_ + b2_ * x2_ - a1_ * y1_ - a2_ * y2_;
          x2_ = x1_; x1_ = source; y2_ = y1_; y1_ = y;
          comb_[comb_write_] = static_cast<float>(y);
          const double late = (1.0 - fraction) * comb_[(comb_write_ - whole) & (kCombSize - 1)] +
                              fraction * comb_[(comb_write_ - whole - 1) & (kCombSize - 1)];
          comb_write_ = (comb_write_ + 1) & (kCombSize - 1);
          excitation = (y - late) * gain_;
          // Once the source runs out, the filter rings down and the comb
          // lets out what it holds.
          if (!sounding && inject_tail_ < 0)
            inject_tail_ = whole + 2048;
          if (inject_tail_ >= 0 && inject_tail_-- == 0)
            injecting_ = false;
        }

        first.delay += first_step;
        const double internal_excitation = excitation * inverse_gain;
        const double out_one = first.advancePlucked(internal_excitation) * ring_gain_;
        if (custom)
          drive_follow_ = std::max(std::abs(out_one), drive_follow_ * follow_release_);
        double out_left = out_one;
        double out_right = out_one;
        if (two_strings_) {
          second.delay += second_step;
          const double out_two = second.advancePlucked(internal_excitation) * ring_gain_;
          out_left = 0.62 * out_one + 0.38 * out_two;
          out_right = 0.38 * out_one + 0.62 * out_two;
        }
        left[position + i] = static_cast<float>(out_left * kOutputGain);
        right[position + i] = static_cast<float>(out_right * kOutputGain);
      }
      position += length;
    }
    // render() judges silence on the output, after its DC blocker.
  }

  void Voice::renderBowed(const Controls& controls, double from_note, float* left, float* right, int count) {
    Loop& neck = strings_[0];
    Loop& bridge = strings_[1];
    // Compensate the friction curve's breakaway speed across strike velocities.
    const double slope = (5.0 - 4.0 * clamp01(controls.pressure)) * 0.15 / (0.006 + 0.96 * bow_speed_);
    const double noise = clamp01(controls.noise);
    const double held_grain = 0.35 + 0.65 * noise * noise;
    const double grain_decay = std::exp(-1.0 / (0.045 * rate_));
    const double trim_target = 2.0 * clamp01(controls.bow_speed);
    const double trim_step = -std::expm1(-1.0 / (0.012 * rate_));
    const double rosin_pole = std::exp(-2.0 * kPi * 2000.0 / rate_);
    // Preserve grain level under oversampling. A one-pole driven by white
    // noise passes (1 - pole)/(1 + pole) of its power; reference is 48 kHz.
    constexpr double reference_power = 0.13015713924;  // tanh(pi * 2000 / 48000)
    const double rosin = 1.2 * noise * noise * std::sqrt(reference_power * (1.0 + rosin_pole) / (1.0 - rosin_pole));
    const double motion_step = -std::expm1(-2.0 * kPi * 3.0 / rate_);
    const double motion_scale = 3.0 * std::sqrt(rate_ / 48000.0);
    const double catch_step = -std::expm1(-1.0 / (0.004 * rate_));
    double peak = 0.0;

    for (int offset = 0; offset < count; offset += kStep) {
      const int length = std::min(kStep, count - offset);
      const double note = from_note + (controls.note - from_note) * (offset + length) / count;
      const double frequency = frequencyFor(note);
      const Design loop = design(frequency, controls, 1.0);
      bridge.gain = loop.gain;
      bridge.pole = loop.pole;
      bridge.allpass = loop.allpass;
      bridge.sections = loop.sections;
      // The bow divides the string: the bridge side, then the neck side.
      const double total = std::max(4.0, loop.delay);
      const double bridge_target = bridgeDelay(total, controls.position);
      const double bridge_step = (bridge_target - bridge.delay) / length;
      const double neck_step = ((total - bridge_target) - neck.delay) / length;
      const double half_period = std::clamp(0.5 * rate_ / frequency, 1.0, kCombSize - 2.0);
      const int half_samples = static_cast<int>(half_period);
      const double fraction = half_period - half_samples;
      const double angular_frequency = 2.0 * kPi * frequency / rate_;

      for (int i = 0; i < length; ++i) {
        bridge.delay += bridge_step;
        neck.delay += neck_step;
        const double bridge_out = bridge.read(bridge.delay);
        const double bridge_reflection = -bridge.filter(bridge_out);
        const double nut_reflection = -neck.read(neck.delay);
        const double string_velocity = bridge_reflection + nut_reflection;

        if (!released_)
          bow_envelope_ += (1.0 - bow_envelope_) * bow_attack_;
        bow_contact_ += (bow_target_ - bow_contact_) * (released_ ? bow_release_ : bow_attack_);
        speed_trim_ += (trim_target - speed_trim_) * trim_step;
        stroke_grain_ *= grain_decay;
        rosin_ = rosin_pole * rosin_ + (1.0 - rosin_pole) * nextRandom();
        hand_motion_ += motion_step * (rosin_ - hand_motion_);
        const double motion = std::clamp(motion_scale * hand_motion_, -0.09, 0.09);
        const double contact = smoothContact(bow_contact_);
        const double bow = bow_speed_ * (0.75 + 0.25 * speed_trim_) * (1.0 + motion);
        const double difference = bow - string_velocity;
        const double force = contact * difference * bowTable(difference, slope);
        neck.push(bridge_reflection + force);
        bridge.push(nut_reflection + force);

        // A poor catch briefly favours even partials. Reuse the pluck comb as
        // a bridge history: the colour disappears as contact settles, without
        // launching a second circulating wave. A slur keeps the same stroke.
        constexpr int mask = kCombSize - 1;
        const int tap = comb_write_ - half_samples;
        const double delayed = (1.0 - fraction) * comb_[tap & mask] + fraction * comb_[(tap - 1) & mask];
        comb_[comb_write_] = static_cast<float>(bridge_out);
        comb_write_ = (comb_write_ + 1) & mask;
        const double catch_window = smoothContact(clamp01((stroke_grain_ - 0.12) / 0.50));
        catch_mix_ += catch_step * (catch_depth_ * catch_window * contact - catch_mix_);
        const double caught = bridge_out + 0.5 * catch_mix_ * (delayed - bridge_out);

        // Slow strokes keep a round contact sound; faster strokes reveal more
        // upper partials. Opening the bandwidth as the bow seats also rounds
        // the first bridge return on long bass strings.
        const double brightness = 12.0 * speed_trim_ * speed_trim_ * (1.0 + motion);
        const double bandwidth = angular_frequency * (0.9 + brightness * bow_envelope_ * (0.25 + 0.75 * contact));
        const double tone_step = bandwidth / (1.0 + bandwidth);
        contact_tone_ += tone_step * (caught - contact_tone_);
        contact_tone2_ += tone_step * (contact_tone_ - contact_tone2_);
        const double slip = std::min(std::abs(difference), 3.0 * bow_speed_);
        const double grain = rosin * (held_grain + 0.5 * stroke_grain_) * rosin_ * slip * contact;
        const double speed_gain = 1.6 * speed_trim_ / (0.6 + speed_trim_);
        const double bridge_velocity = speed_gain * (contact_tone2_ + grain);
        double radiated = bridge_velocity;
        for (int mode = 0; mode < 2; ++mode) {
          const double g = body_g_[mode];
          const double band = (body_band_[mode] + g * (bridge_velocity - body_low_[mode])) * body_normalization_[mode];
          const double low = body_low_[mode] + g * band;
          body_band_[mode] = 2.0 * band - body_band_[mode];
          body_low_[mode] = 2.0 * low - body_low_[mode];
          // Fast strokes bring out the body's upper bridge resonance.
          const double strength = mode == 0 ? 0.45 : 0.18 + 1.25 * std::max(0.0, speed_trim_ - 0.7);
          radiated += strength * band;
        }
        body_output_ += (1.0 - body_pole_) * (radiated - body_output_);
        const double out = body_output_ * smoothContact(bow_envelope_) * kBowOutputGain;
        left[offset + i] = static_cast<float>(out * kOutputGain);
        right[offset + i] = static_cast<float>(out * kOutputGain);
        peak = std::max(peak, std::abs(out));
      }
    }

    if (bow_contact_ <= 1.0e-4 && peak < kSilence)
      quiet_samples_ += count;
    else
      quiet_samples_ = 0;
  }

  void Voice::render(const Controls& controls, double from_note, const Body* body,
                     float* left, float* right, int count) {
    if (count <= 0)
      return;
    if (!active_) {
      std::fill(left, left + count, 0.0f);
      std::fill(right, right + count, 0.0f);
      return;
    }

    if (excitation_ == kBow)
      renderBowed(controls, from_note, left, right, count);
    else
      renderPlucked(controls, from_note, body, left, right, count);
    // As fretboard::Assigner::levelOf: -60 dB over Decay.
    if (std::isfinite(controls.decay) && controls.decay > 0.0)
      ring_level_ *= std::pow(10.0, -3.0 * count / (std::max(0.01, controls.decay) * rate_));

    // Take out any DC the excitation left.
    const double coefficient = 1.0 - 2.0 * kPi * kDcCutoff / rate_;
    float* channels[2] = { left, right };
    for (int channel = 0; channel < 2; ++channel) {
      float* data = channels[channel];
      double x1 = dc_x_[static_cast<size_t>(channel)];
      double y1 = dc_y_[static_cast<size_t>(channel)];
      for (int i = 0; i < count; ++i) {
        const double x = data[i];
        const double y = x - x1 + coefficient * y1;
        x1 = x;
        y1 = y;
        data[i] = static_cast<float>(y);
      }
      dc_x_[static_cast<size_t>(channel)] = x1;
      dc_y_[static_cast<size_t>(channel)] = y1;
    }

    // A plucked string is silent once what it plays, without the DC its loop
    // may hold (from rounding, dying four times slower than the fundamental),
    // stays below kSilence for a period.
    if (excitation_ != kBow) {
      double heard = 0.0;
      for (int i = 0; i < count; ++i)
        heard = std::max(heard, static_cast<double>(std::max(std::abs(left[i]), std::abs(right[i]))));
      if (!injecting_ && heard < kSilence * kOutputGain)
        quiet_samples_ += count;
      else
        quiet_samples_ = 0;
    }

    if (fade_remaining_ > 0) {
      const double inverse = 1.0 / fade_length_;
      for (int i = 0; i < count; ++i) {
        const double gain = std::max(0, fade_remaining_ - i) * inverse;
        left[i] = static_cast<float>(left[i] * gain);
        right[i] = static_cast<float>(right[i] * gain);
      }
      fade_remaining_ = std::max(0, fade_remaining_ - count);
      if (fade_remaining_ == 0)
        clear();
      return;
    }

    const double period = rate_ / frequencyFor(controls.note);
    if (quiet_samples_ > static_cast<int>(period) + kStep)
      clear();
  }
} // namespace atlas::string_synth
