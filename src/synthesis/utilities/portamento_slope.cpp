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

#include "portamento_slope.h"

#include "utils.h"
#include "futils.h"

namespace vital {
  PortamentoSlope::PortamentoSlope() : Processor(kNumInputs, kNumOutputs, true) { }

  poly_float PortamentoSlope::advance(poly_float& position, poly_float source, poly_float seconds, bool scale,
                                      poly_mask reset, poly_mask skip, int num_samples) const {
    const poly_float target = input(kTarget)->at(0);
    const poly_mask active = poly_float::greaterThan(seconds, kMinPortamentoTime);
    if (!active.anyMask()) {
      position = 1.0f;
      return target;
    }

    position = utils::maskLoad(position, 0.0f, reset);
    position = utils::maskLoad(position, 1.0f, skip);
    if (scale)
      seconds *= poly_float::abs(target - source) * (1.0f / kNotesPerOctave);

    // A scaled glide between equal notes lasts zero samples.
    const poly_float delta = poly_float(num_samples) / poly_float::max(seconds * getSampleRate(), 1.0f);
    position = utils::clamp(position + delta, 0.0f, 1.0f);
    return utils::interpolate(source, target, futils::powerScale(position, -input(kSlopePower)->at(0)));
  }

  void PortamentoSlope::process(int num_samples) {
    const poly_mask reset = getResetMask(kReset);
    const poly_mask skip = input(kPortamentoForce)->at(0)[0] ? poly_mask(0) :
                           reset & poly_float::equal(input(kNumNotesPressed)->at(0), 1.0f);
    const poly_float source = input(kSource)->at(0);
    const poly_float previous_position = position_;
    output(kVoice)->buffer[0] = advance(position_, source, input(kRunSeconds)->at(0),
                                       input(kPortamentoScale)->at(0)[0], reset, skip, num_samples);

    if (input(kIndependent)->at(0)[0] < 0.5f) {
      independent_ = false;
      return;
    }
    for (int i = 0; i < kNumOscillators; ++i) {
      // Enabling independent glide mid-note continues the shared glide.
      if (!independent_) {
        slot_positions_[i] = previous_position;
        slot_sources_[i] = source;
      }
      if (reset.anyMask())
        slot_sources_[i] = utils::maskLoad(slot_sources_[i], input(kSlotSource + i)->at(0), reset);
      // Convert log seconds here so shared mode skips all eight exponentials.
      const poly_float seconds = futils::pow(2.0f, utils::clamp(input(kSlotTime + i)->at(0), -10.0f, 4.0f));
      output(kSlot + i)->buffer[0] = advance(slot_positions_[i], slot_sources_[i], seconds,
                                            input(kSlotScale + i)->at(0)[0], reset, skip, num_samples);
    }
    independent_ = true;
  }
} // namespace vital
