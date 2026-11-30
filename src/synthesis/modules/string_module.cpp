// SPDX-License-Identifier: GPL-3.0-or-later
#include "string_module.h"

#include "string_slot.h"
#include "string_source.h"

namespace vital {
  StringModule::StringModule(std::string prefix, std::shared_ptr<StringSlot> slot, std::string slot_prefix) :
      SynthModule(kNumInputs, kNumOutputs), prefix_(std::move(prefix)), slot_prefix_(std::move(slot_prefix)) {
    source_ = new StringSource(std::move(slot));
  }

  void StringModule::init() {
    Value* amp_env = createBaseControl(prefix_ + "amp_env");
    Value* excitation = createBaseControl(prefix_ + "excitation");
    // The fretboard places notes on strings before the voices (SynthBase); the
    // slot owns its controls like the others.
    Value* fretboard = createBaseControl(prefix_ + "fretboard");
    createBaseControl(prefix_ + "hammer_reach");
    // The voice handler also reads Repeated notes when a key is played (ProducersModule).
    Value* repeat = createBaseControl(prefix_ + "repeat");
    Output* restrike_damping = createPolyModControl(prefix_ + "restrike_damping");
    Output* decay = createPolyModControl(prefix_ + "decay");
    Output* damping = createPolyModControl(prefix_ + "damping");
    Output* brightness = createPolyModControl(prefix_ + "brightness");
    Output* velocity_brightness = createPolyModControl(prefix_ + "velocity_brightness");
    Output* position = createPolyModControl(prefix_ + "position");
    Output* stiffness = createPolyModControl(prefix_ + "stiffness");
    Output* detune = createPolyModControl(prefix_ + "detune");
    Output* noise = createPolyModControl(prefix_ + "noise");
    Output* pressure = createPolyModControl(prefix_ + "pressure");
    Output* release = createPolyModControl(prefix_ + "release");
    Output* body_mix = createPolyModControl(prefix_ + "body_mix");
    Output* transpose = createPolyModControl(prefix_ + "transpose");
    Output* tune = createPolyModControl(prefix_ + "tune");
    // Custom: the impulse and the clock noise.
    Value* impulse_shape = createBaseControl(prefix_ + "impulse_shape");
    Value* impulse_width_mode = createBaseControl(prefix_ + "impulse_width_mode");
    Output* impulse_width = createPolyModControl(prefix_ + "impulse_width");
    Output* impulse_width_period = createPolyModControl(prefix_ + "impulse_width_period");
    Output* impulse_skew = createPolyModControl(prefix_ + "impulse_skew");
    Value* impulse_polarity = createBaseControl(prefix_ + "impulse_polarity");
    Value* impulse_repeat_mode = createBaseControl(prefix_ + "impulse_repeat_mode");
    Output* impulse_ratio = createPolyModControl(prefix_ + "impulse_ratio");
    Output* impulse_rate = createPolyModControl(prefix_ + "impulse_rate");
    Output* impulse_attack = createPolyModControl(prefix_ + "impulse_attack");
    Output* impulse_decay = createPolyModControl(prefix_ + "impulse_decay");
    Output* impulse_sustain = createPolyModControl(prefix_ + "impulse_sustain");
    Output* impulse_release = createPolyModControl(prefix_ + "impulse_release");
    Value* clock = createBaseControl(prefix_ + "clock");
    Output* clock_level = createPolyModControl(prefix_ + "clock_level");
    Output* clock_density = createPolyModControl(prefix_ + "clock_density");
    Output* clock_jitter = createPolyModControl(prefix_ + "clock_jitter");
    Output* clock_variation = createPolyModControl(prefix_ + "clock_variation");
    Value* clock_polarity = createBaseControl(prefix_ + "clock_polarity");
    Output* clock_grain = createPolyModControl(prefix_ + "clock_grain");
    Output* clock_tone = createPolyModControl(prefix_ + "clock_tone");
    Output* clock_position = createPolyModControl(prefix_ + "clock_position");
    Value* clock_body = createBaseControl(prefix_ + "clock_body");
    Output* clock_attack = createPolyModControl(prefix_ + "clock_attack");
    Output* clock_decay = createPolyModControl(prefix_ + "clock_decay");
    Output* clock_sustain = createPolyModControl(prefix_ + "clock_sustain");
    Output* clock_release = createPolyModControl(prefix_ + "clock_release");
    const std::string mix_prefix = slot_prefix_.empty() ? prefix_ : slot_prefix_;
    Output* level = createPolyModControl(mix_prefix + "level", true, true);
    Output* pan = createPolyModControl(mix_prefix + "pan");

    source_->useInput(input(kReset), StringSource::kReset);
    source_->useInput(input(kRetrigger), StringSource::kRetrigger);
    source_->useInput(input(kVoiceEvent), StringSource::kVoiceEvent);
    source_->useInput(input(kMidi), StringSource::kMidi);
    source_->useInput(input(kVelocity), StringSource::kVelocity);
    source_->plug(amp_env, StringSource::kAmpEnvMode);
    source_->plug(excitation, StringSource::kExcitation);
    source_->plug(decay, StringSource::kDecay);
    source_->plug(damping, StringSource::kDamping);
    source_->plug(brightness, StringSource::kBrightness);
    source_->plug(velocity_brightness, StringSource::kVelocityBrightness);
    source_->plug(position, StringSource::kPosition);
    source_->plug(stiffness, StringSource::kStiffness);
    source_->plug(detune, StringSource::kDetune);
    source_->plug(noise, StringSource::kNoise);
    source_->plug(pressure, StringSource::kPressure);
    source_->plug(createPolyModControl(prefix_ + "bow_speed"), StringSource::kBowSpeed);
    source_->plug(release, StringSource::kRelease);
    source_->plug(repeat, StringSource::kRepeat);
    source_->plug(fretboard, StringSource::kFretboard);
    source_->plug(restrike_damping, StringSource::kRestrikeDamping);
    source_->plug(body_mix, StringSource::kBodyMix);
    source_->plug(impulse_shape, StringSource::kImpulseShape);
    source_->plug(impulse_width_mode, StringSource::kImpulseWidthMode);
    source_->plug(impulse_width, StringSource::kImpulseWidth);
    source_->plug(impulse_width_period, StringSource::kImpulseWidthPeriod);
    source_->plug(impulse_skew, StringSource::kImpulseSkew);
    source_->plug(impulse_polarity, StringSource::kImpulsePolarity);
    source_->plug(impulse_repeat_mode, StringSource::kImpulseRepeatMode);
    source_->plug(impulse_ratio, StringSource::kImpulseRatio);
    source_->plug(impulse_rate, StringSource::kImpulseRate);
    source_->plug(impulse_attack, StringSource::kImpulseAttack);
    source_->plug(impulse_decay, StringSource::kImpulseDecay);
    source_->plug(impulse_sustain, StringSource::kImpulseSustain);
    source_->plug(impulse_release, StringSource::kImpulseRelease);
    source_->plug(clock, StringSource::kClock);
    source_->plug(clock_level, StringSource::kClockLevel);
    source_->plug(clock_density, StringSource::kClockDensity);
    source_->plug(clock_jitter, StringSource::kClockJitter);
    source_->plug(clock_variation, StringSource::kClockVariation);
    source_->plug(clock_polarity, StringSource::kClockPolarity);
    source_->plug(clock_grain, StringSource::kClockGrain);
    source_->plug(clock_tone, StringSource::kClockTone);
    source_->plug(clock_position, StringSource::kClockPosition);
    source_->plug(clock_body, StringSource::kClockBody);
    source_->plug(clock_attack, StringSource::kClockAttack);
    source_->plug(clock_decay, StringSource::kClockDecay);
    source_->plug(clock_sustain, StringSource::kClockSustain);
    source_->plug(clock_release, StringSource::kClockRelease);
    source_->plug(transpose, StringSource::kTranspose);
    source_->plug(tune, StringSource::kTune);
    source_->plug(level, StringSource::kLevel);
    source_->plug(pan, StringSource::kPan);
    if (!slot_prefix_.empty()) {
      // Slot-level RM reads the slot's shared distortion controls.
      Value* distortion_type = createBaseControl(slot_prefix_ + "distortion_type");
      Output* distortion_amount = createPolyModControl(slot_prefix_ + "distortion_amount");
      Value* secondary_distortion_type = createBaseControl(slot_prefix_ + "secondary_distortion_type");
      Output* secondary_distortion_amount = createPolyModControl(slot_prefix_ + "secondary_distortion_amount");
      source_->plug(distortion_type, StringSource::kDistortionType);
      source_->plug(distortion_amount, StringSource::kDistortionAmount);
      source_->plug(secondary_distortion_type, StringSource::kSecondaryDistortionType);
      source_->plug(secondary_distortion_amount, StringSource::kSecondaryDistortionAmount);
    }
    source_->useOutput(output(kRaw), StringSource::kRaw);
    source_->useOutput(output(kLevelled), StringSource::kLevelled);
    source_->useOutput(output(kHold), StringSource::kHold);

    addProcessor(source_);
    SynthModule::init();
  }

  void StringModule::setModulatorOutput(int position, Output* output) {
    source_->modulation().setModulatorOutput(position, output);
  }
} // namespace vital
