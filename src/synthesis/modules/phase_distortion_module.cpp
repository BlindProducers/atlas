// SPDX-License-Identifier: GPL-3.0-or-later
#include "phase_distortion_module.h"

namespace vital {
  PhaseDistortionModule::PhaseDistortionModule(std::string prefix, std::string slot_prefix) :
      SynthModule(kNumInputs, kNumOutputs), prefix_(std::move(prefix)), slot_prefix_(std::move(slot_prefix)) {
    source_ = new PhaseDistortionSource();
  }

  void PhaseDistortionModule::init() {
    using Source = PhaseDistortionSource;
    source_->useInput(input(kReset), Source::kReset);
    source_->useInput(input(kMidi), Source::kMidi);
    source_->plug(createBaseControl(prefix_ + "lines"), Source::kLines);
    source_->plug(createBaseControl(prefix_ + "modulation"), Source::kModulation);
    source_->plug(createBaseControl(prefix_ + "line_1_wave"), Source::kLine1Wave);
    source_->plug(createBaseControl(prefix_ + "line_1_second_wave"), Source::kLine1SecondWave);
    source_->plug(createPolyModControl(prefix_ + "line_1_brightness"), Source::kLine1Brightness);
    source_->plug(createPolyModControl(prefix_ + "line_1_level"), Source::kLine1Level);
    source_->plug(createBaseControl(prefix_ + "line_2_wave"), Source::kLine2Wave);
    source_->plug(createBaseControl(prefix_ + "line_2_second_wave"), Source::kLine2SecondWave);
    source_->plug(createPolyModControl(prefix_ + "line_2_brightness"), Source::kLine2Brightness);
    source_->plug(createPolyModControl(prefix_ + "line_2_level"), Source::kLine2Level);
    source_->plug(createPolyModControl(prefix_ + "line_2_transpose"), Source::kLine2Transpose);
    source_->plug(createPolyModControl(prefix_ + "line_2_detune"), Source::kLine2Detune);
    source_->plug(createPolyModControl(prefix_ + "transpose"), Source::kTranspose);
    source_->plug(createPolyModControl(prefix_ + "tune"), Source::kTune);
    source_->plug(createPolyModControl(prefix_ + "random_phase"), Source::kRandomPhase);
    const std::string mix_prefix = slot_prefix_.empty() ? prefix_ : slot_prefix_;
    source_->plug(createPolyModControl(mix_prefix + "level", true, true), Source::kLevel);
    source_->plug(createPolyModControl(mix_prefix + "pan"), Source::kPan);
    if (!slot_prefix_.empty()) {
      // Slot-level FM/RM reads the slot's shared distortion controls.
      source_->plug(createBaseControl(slot_prefix_ + "distortion_type"), Source::kDistortionType);
      source_->plug(createPolyModControl(slot_prefix_ + "distortion_amount"), Source::kDistortionAmount);
      source_->plug(createBaseControl(slot_prefix_ + "secondary_distortion_type"), Source::kSecondaryDistortionType);
      source_->plug(createPolyModControl(slot_prefix_ + "secondary_distortion_amount"),
                    Source::kSecondaryDistortionAmount);
    }
    source_->useOutput(output(kRaw), Source::kRaw);
    source_->useOutput(output(kLevelled), Source::kLevelled);

    addProcessor(source_);
    SynthModule::init();
  }
} // namespace vital
