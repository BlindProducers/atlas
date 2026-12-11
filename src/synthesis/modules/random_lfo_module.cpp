/* Copyright 2013-2019 Matt Tytel
 *
 * vital is free software: you can redistribute it and/or modify
 * it under the terms of the GNU General Public License as published by
 * the Free Software Foundation, either version 3 of the License, or
 * (at your option) any later version.
 *
 * vital is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with vital.  If not, see <http://www.gnu.org/licenses/>.
 */

#include "random_lfo_module.h"

#include "random_lfo.h"

namespace vital {

  RandomLfoModule::RandomLfoModule(const std::string& prefix, const Output* beats_per_second) :
      SynthModule(kNumInputs, 1), prefix_(prefix), beats_per_second_(beats_per_second) {
    lfo_ = new RandomLfo();
    addProcessor(lfo_);

    // As an LFO does, a random source works at control rate until a route to
    // an audio-rate destination needs every sample of it (SoundEngine's
    // connectModulation).
    setControlRate(true);
  }

  void RandomLfoModule::init() {
    Output* free_frequency = createAudioRateExponentialPolyModControl(prefix_ + "_frequency");
    Output* rate_x10 = createPolyModControl(prefix_ + "_rate_x10");
    Value* style = createBaseControl(prefix_ + "_style");
    Value* stereo = createBaseControl(prefix_ + "_stereo");
    Value* sync_type = createBaseControl(prefix_ + "_sync_type");

    Output* frequency = createTempoSyncSwitch(prefix_, free_frequency->owner, beats_per_second_, true, input(kMidi));
    lfo_->useInput(input(kNoteTrigger), RandomLfo::kReset);
    lfo_->useOutput(output());
    lfo_->plug(frequency, RandomLfo::kFrequency);
    lfo_->plug(rate_x10, RandomLfo::kRateX10);
    lfo_->plug(style, RandomLfo::kStyle);
    lfo_->plug(stereo, RandomLfo::kStereo);
    lfo_->plug(sync_type, RandomLfo::kSync);
  }

  void RandomLfoModule::correctToTime(double seconds) {
    lfo_->correctToTime(seconds);
  }

  void RandomLfoModule::advanceFreeClock(int num_samples) {
    lfo_->advanceFreeClock(num_samples);
  }

  bool RandomLfoModule::runsFreely() const {
    return lfo_->runsFreely();
  }

  Output* RandomLfoModule::independentOutput(int connection_index) {
    return lfo_->independentOutput(connection_index);
  }

  void RandomLfoModule::setControlRate(bool control_rate) {
    Processor::setControlRate(control_rate);
    lfo_->setControlRate(control_rate);
  }
} // namespace vital
