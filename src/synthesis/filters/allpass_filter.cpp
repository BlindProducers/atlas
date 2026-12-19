// SPDX-License-Identifier: GPL-3.0-or-later
#include "allpass_filter.h"
#include "band_reject_core.h"
#include "prepared_effect_module.h"
#include "utils.h"
#include <algorithm>
#include <new>

namespace vital {
  AllpassFilter::AllpassFilter() : Processor(kNumInputs, 1), shared_(std::make_shared<Shared>()) {
    registerCopy();
  }

  AllpassFilter::AllpassFilter(const AllpassFilter& other) :
      Processor(other), shared_(other.shared_), fx_mode_(other.fx_mode_) {
    registerCopy();
  }

  void AllpassFilter::registerCopy() {
    std::lock_guard<std::mutex> lock(shared_->mutex);
    shared_->copies.push_back(this);
    if (shared_->reserved)
      reserveLanes();
  }

  AllpassFilter::~AllpassFilter() {
    std::lock_guard<std::mutex> lock(shared_->mutex);
    auto& copies = shared_->copies;
    copies.erase(std::remove(copies.begin(), copies.end(), this), copies.end());
  }

  void AllpassFilter::reserveLanes() {
    if (!memory_) {
      memory_.reset(new (std::nothrow) double[poly_float::kSize * AllpassFilterCore::kStorage]);
      hardReset();
    }
  }

  void AllpassFilter::setMemory(bool reserve) {
    std::lock_guard<std::mutex> lock(shared_->mutex);
    shared_->reserved = reserve;
    for (auto* filter : shared_->copies) {
      if (reserve)
        filter->reserveLanes();
      else
        filter->memory_.reset();
    }
  }

  void AllpassFilter::reset(poly_mask mask) {
    for (int i = 0; i < poly_float::kSize; ++i)
      if (mask[i])
        lanes_[i].reset();
  }

  void AllpassFilter::hardReset() {
    for (auto& lane : lanes_)
      lane.reset();
  }

  void AllpassFilter::process(int num_samples) {
    if (num_samples <= 0)
      return;
    if (!memory_ && !RealtimeEffectScope::active())
      setMemory(true);
    if (!memory_) {
      shared_->requested.store(true, std::memory_order_release);
      utils::copyBuffer(output()->buffer, input(kAudio)->source->buffer, num_samples);
      return;
    }
    const auto* cutoff = input(kMidiCutoff)->source;
    const int stride = cutoff->isControlRate() ? 0 : 1;
    const auto* audio = input(kAudio)->source->buffer;
    auto* out = output()->buffer;
    const auto reset_mask = getResetMask(kReset) & input(kReset)->source->trigger_mask;
    const int count = fx_mode_ ? poly_float::kSize / 2 : poly_float::kSize;
    const int factor = getOversampleAmount();
    for (int i = 0; i < count; ++i) {
      auto& lane = lanes_[i];
      lane.core.setRate(getSampleRate() / factor, factor);
      double* memory = memory_.get() + i * AllpassFilterCore::kStorage;
      const int offset = reset_mask[i] ? input(kReset)->source->trigger_offset[i] : -1;
      const double resonance = utils::clamp(input(kResonance)->at(0)[i], 0.f, 1.f);
      const double db = utils::clamp(input(kDriveGain)->at(0)[i], 0.f, 36.f);
      const double drive = BandRejectCore::exp2(db * (3.321928094887362 / 20));
      const double damping = utils::clamp(input(kBlend)->at(0)[i], 0.f, 2.f) * 0.5;
      const double dr = (resonance - lane.resonance) / num_samples;
      const double dg = (drive - lane.drive) / num_samples;
      const double dd = (damping - lane.damping) / num_samples;
      for (int n = 0; n < num_samples; ++n) {
        if (n == offset)
          lane.reset();
        if (lane.fresh || n + 1 == num_samples) {
          lane.resonance = resonance;
          lane.drive = drive;
          lane.damping = damping;
        }
        else {
          lane.resonance += dr;
          lane.drive += dg;
          lane.damping += dd;
        }
        const float wet = static_cast<float>(lane.core.tick(memory, audio[n][i], cutoff->buffer[n * stride][i],
                                                             lane.resonance, lane.damping, lane.drive));
        out[n].set(i, wet);
        if (fx_mode_)
          out[n].set(i + count, wet);
      }
      lane.fresh = false;
    }
  }
}
