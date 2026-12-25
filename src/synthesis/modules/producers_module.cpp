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

#include "producers_module.h"
#include "filter_routing.h"
#include "modulation_connection_processor.h"
#include "voice_handler.h"

#include <algorithm>
#include <new>

namespace vital {
  namespace {
    // Internal arpeggiator notes arrive on MIDI channels 16.. with one channel per slot.
    constexpr int kFirstArpDestinationChannel = 16;
    constexpr int kNumArpDestinations = kNumOscillators;
  }

  ProducersModule::ProducersModule(const Output* beats_per_second) :
      SynthModule(kNumInputs, kNumOutputs),
      oscillator_routes_(std::make_shared<std::vector<OscillatorRoute>>()),
      playhead_routed_slots_(std::make_shared<unsigned>(0)),
      portamento_glide_zones_(nullptr), zone_crossfade_(nullptr),
      filter1_on_(nullptr), filter2_on_(nullptr) {
    // Routes change on the audio thread; never allocate there.
    oscillator_routes_->reserve(kMaxModulationConnections);
    for (int i = 0; i < kNumOscillators; ++i) {
      slots_[i] = new SourceSlotModule(i, beats_per_second);
      addSubmodule(slots_[i]);
      addProcessor(slots_[i]);
      // Slots are processed explicitly, in modulation order, not by the router loop.
      slots_[i]->enable(false);
      slot_destinations_[i] = nullptr;
      slot_solo_[i] = nullptr;
      slot_key_zone_start_[i] = nullptr;
      slot_key_zone_end_[i] = nullptr;
      slot_velocity_zone_start_[i] = nullptr;
      slot_velocity_zone_end_[i] = nullptr;
      slot_pitch_clamp_[i] = new cr::ZonePitchClamp();
      addProcessor(slot_pitch_clamp_[i]);
      slot_zone_gain_[i] = 0.0f;
    }
    for (int arp = 0; arp < kNumArpeggiators; ++arp) {
      arp_on_[arp] = nullptr;
      for (int destination = 0; destination < kNumArpDestinations; ++destination)
        arp_destinations_[arp][destination] = nullptr;
    }
  }

  void ProducersModule::init() {
    portamento_glide_zones_ = createBaseControl("portamento_glide_zones");
    zone_crossfade_ = createBaseControl("zone_crossfade");
    for (int arp = 0; arp < kNumArpeggiators; ++arp) {
      const std::string prefix = "arp_" + std::to_string(arp + 1) + "_";
      arp_on_[arp] = createBaseControl(prefix + "on");
      // The arpeggiator runs outside the voices (SynthBase) and reads these
      // three as the engine's modulation leaves them, so an LFO, envelope or
      // wheel can drive its speed.
      createMonoModControl(prefix + "time_mode");
      createMonoModControl(prefix + "sync_rate");
      createMonoModControl(prefix + "free_rate");
      createBaseControl(prefix + "style");
      createBaseControl(prefix + "play_order");
      createBaseControl(prefix + "gate");
      createBaseControl(prefix + "random_gate");
      createBaseControl(prefix + "swing");
      createBaseControl(prefix + "repeats");
      createBaseControl(prefix + "loop");
      createBaseControl(prefix + "offset");
      createBaseControl(prefix + "distance");
      createBaseControl(prefix + "octave");
      createBaseControl(prefix + "steps");
      createBaseControl(prefix + "velocity");
      createBaseControl(prefix + "velocity_decay");
      createBaseControl(prefix + "random_velocity");
      createBaseControl(prefix + "hold");
      createBaseControl(prefix + "retrigger");
      createBaseControl(prefix + "retrigger_division");
      createBaseControl(prefix + "channel");
      for (int destination = 0; destination < kNumArpDestinations; ++destination) {
        arp_destinations_[arp][destination] =
            createBaseControl(prefix + "destination_osc_" + std::to_string(destination + 1));
      }
    }

    for (int i = 0; i < kNumOscillators; ++i) {
      const std::string prefix = source_types::slotPrefix(i);
      slot_destinations_[i] = createBaseControl(prefix + "destination");
      slot_solo_[i] = createBaseControl(prefix + "solo");
      slot_key_zone_start_[i] = createBaseControl(prefix + "key_zone_start");
      slot_key_zone_end_[i] = createBaseControl(prefix + "key_zone_end");
      slot_velocity_zone_start_[i] = createBaseControl(prefix + "velocity_zone_start");
      slot_velocity_zone_end_[i] = createBaseControl(prefix + "velocity_zone_end");

      plugPitchClamp(i);

      slots_[i]->useInput(input(kReset), SourceSlotModule::kReset);
      slots_[i]->useInput(input(kRetrigger), SourceSlotModule::kRetrigger);
      slots_[i]->useInput(input(kVoiceEvent), SourceSlotModule::kVoiceEvent);
      slots_[i]->plug(slot_pitch_clamp_[i]->output(), SourceSlotModule::kMidi);
      slots_[i]->useInput(input(kActiveVoices), SourceSlotModule::kActiveVoices);
      slots_[i]->useInput(input(kNoteCount), SourceSlotModule::kNoteCount);
      slots_[i]->useInput(input(kNotePressed), SourceSlotModule::kNotePressed);
      slots_[i]->useInput(input(kVelocity), SourceSlotModule::kVelocity);
      slots_[i]->useInput(input(kZoneMidi), SourceSlotModule::kNote);
      slots_[i]->useInput(input(kMidiKey), SourceSlotModule::kMidiKey);
      slots_[i]->useInput(input(kSoundingVoices), SourceSlotModule::kSoundingVoices);
    }

    SynthModule::init();

    for (int i = 0; i < kNumOscillators; ++i) {
      const control_map& string_controls = slots_[i]->typeControls(source_types::kString);
      const auto found = string_controls.find(source_types::slotPrefix(i) + "string_fretboard");
      slot_fretboard_[i] = found != string_controls.end() ? found->second : nullptr;
      const auto repeat = string_controls.find(source_types::slotPrefix(i) + "string_repeat");
      slot_string_repeat_[i] = repeat != string_controls.end() ? repeat->second : nullptr;
    }

    // Every slot can modulate every other slot: position k reads the k-th other slot.
    for (int i = 0; i < kNumOscillators; ++i) {
      for (int position = 0; position < SourceSlotModule::kNumModulatorPositions; ++position) {
        const int source = getModulationIndex(i, position);
        slots_[i]->setModulatorOutput(position, slots_[source]->output(SourceSlotModule::kRaw));
      }
    }
  }

  bool ProducersModule::prepareSelectedSources() {
    bool changed = false;
    for (int i = 0; i < kNumOscillators; ++i)
      changed = slots_[i]->prepareActiveType() || changed;
    return changed;
  }

  void ProducersModule::plugPitchClamp(int slot) {
    auto* clamp = slot_pitch_clamp_[slot];
    clamp->useInput(input(kIndependentPortamento), cr::ZonePitchClamp::kIndependent);
    clamp->useInput(input(kSlotGlideMidi + slot), cr::ZonePitchClamp::kSlotGlide);
    clamp->useInput(input(kMidi), cr::ZonePitchClamp::kMidi);
    clamp->useInput(input(kZoneGlideMidi), cr::ZonePitchClamp::kGlideMidi);
    clamp->plug(slot_key_zone_start_[slot], cr::ZonePitchClamp::kZoneStart);
    clamp->plug(slot_key_zone_end_[slot], cr::ZonePitchClamp::kZoneEnd);
    clamp->plug(portamento_glide_zones_, cr::ZonePitchClamp::kEnable);
  }

  bool ProducersModule::arpDestinationOn(int arp, int destination) const {
    return isPositiveAndBelow(arp, kNumArpeggiators) && isPositiveAndBelow(destination, kNumArpDestinations) &&
           arp_on_[arp] != nullptr && arp_on_[arp]->value() != 0.0f &&
           arp_destinations_[arp][destination] != nullptr && arp_destinations_[arp][destination]->value() != 0.0f;
  }

  bool ProducersModule::sourceHasActiveArp(int destination) const {
    for (int arp = 0; arp < kNumArpeggiators; ++arp) {
      if (arpDestinationOn(arp, destination))
        return true;
    }
    return false;
  }

  bool ProducersModule::slotPlaysFretboard(int slot) const {
    return slot_fretboard_[slot] != nullptr && slot_fretboard_[slot]->value() >= 0.5f &&
           slots_[slot]->activeType() == source_types::kString;
  }

  bool ProducersModule::restrikesRepeatedNotes(int channel) const {
    // A fretboard string already plays one note at a time.
    if (voice_channels::isString(channel))
      return false;
    // An arpeggiator's channel plays its own slot; the keys every slot that no
    // arpeggiator or fretboard plays.
    const int arp_slot = voice_channels::slotFor(channel);
    for (int i = 0; i < kNumOscillators; ++i) {
      const bool played = arp_slot >= 0 ? i == arp_slot : !sourceHasActiveArp(i) && !slotPlaysFretboard(i);
      if (played && slot_string_repeat_[i] != nullptr && slot_string_repeat_[i]->value() >= 0.5f &&
          slots_[i]->activeType() == source_types::kString && slots_[i]->isOn())
        return true;
    }
    return false;
  }

  poly_float ProducersModule::getSourcePlaybackMask(int destination, poly_float zone_mask) const {
    poly_float channel = input(kChannel)->at(0);
    // Arpeggiator and fretboard string channels: every channel from the first
    // arpeggiator's up.
    const poly_mask internal_mask = poly_float::greaterThanOrEqual(channel, kFirstArpDestinationChannel);
    // An arpeggiator note plays only the slot its channel names, also while it
    // rings out after the arpeggiator stops. It used to take on every slot
    // then, each of a step's voices at once.
    poly_mask plays = poly_float::equal(channel, kFirstArpDestinationChannel + destination);
    // So does a note on one of the slot's fretboard strings.
    const float first_string = static_cast<float>(voice_channels::stringChannel(destination, 0));
    plays |= poly_float::greaterThanOrEqual(channel, first_string) &
             poly_float::lessThan(channel, first_string + voice_channels::kMaxFretboardStrings);
    // Keyboard notes play the slot unless an arpeggiator or its fretboard plays it.
    if (!sourceHasActiveArp(destination) && !slotPlaysFretboard(destination))
      plays |= poly_float::notEqual(zone_mask, 0.0f) & ~internal_mask;
    // Combine masks, never 1.0f & mask sums: MSVC's /fp:fast (19.44) compiles
    // x + (1.0f & (a == b)) as x - (a == b), which is NaN wherever a == b.
    return poly_float(1.0f) & plays;
  }

  unsigned ProducersModule::slotsToRender(const ZoneGain* zone_gains, const bool* audible,
                                          const unsigned* dependencies) const {
    constexpr unsigned kAllSlots = (1u << kNumOscillators) - 1;
    poly_float channel = input(kChannel)->at(0);
    // Arpeggiator and fretboard string channels: every channel from the first arpeggiator's up.
    const poly_mask internal_mask = poly_float::greaterThanOrEqual(channel, kFirstArpDestinationChannel);
    // Keyboard notes (or a lane last used by one) keep every slot running, as
    // a zone or a glide can bring any of them in.
    if ((~internal_mask).anyMask())
      return kAllSlots;

    unsigned needed = 0;
    for (int i = 0; i < kNumOscillators; ++i) {
      if (audible[i] && (poly_float::notEqual(zone_gains[i].start, 0.0f).anyMask() ||
                         poly_float::notEqual(zone_gains[i].end, 0.0f).anyMask()))
        needed |= 1u << i;
    }
    if (needed == 0)
      return 0;

    for (const OscillatorRoute& route : *oscillator_routes_)
      needed |= 1u << route.source;
    needed |= *playhead_routed_slots_ & kAllSlots;
    // What the needed slots read through FM, RM, sync or routes into them.
    for (unsigned previous = 0; previous != needed;) {
      previous = needed;
      for (int i = 0; i < kNumOscillators; ++i) {
        if (needed & (1u << i))
          needed |= dependencies[i];
      }
    }
    return needed & kAllSlots;
  }

  poly_float ProducersModule::getZoneMask(int slot) const {
    const auto* key_start = slot_key_zone_start_[slot];
    const auto* key_end = slot_key_zone_end_[slot];
    const auto* velocity_start = slot_velocity_zone_start_[slot];
    const auto* velocity_end = slot_velocity_zone_end_[slot];
    const int glide = input(kIndependentPortamento)->at(0)[0] >= 0.5f ? kSlotGlideMidi + slot : kZoneGlideMidi;
    const poly_float note = input(portamento_glide_zones_->value() != 0.0f ? glide : kZoneMidi)->at(0);
    poly_float velocity = input(kVelocity)->at(0);
    poly_float key_min = std::min(key_start->value(), key_end->value());
    poly_float key_max = std::max(key_start->value(), key_end->value());
    poly_float velocity_min = std::min(velocity_start->value(), velocity_end->value());
    poly_float velocity_max = std::max(velocity_start->value(), velocity_end->value());
    poly_mask key_mask = poly_float::greaterThanOrEqual(note, key_min) &
                         poly_float::lessThanOrEqual(note, key_max);
    poly_mask velocity_mask = poly_float::greaterThanOrEqual(velocity, velocity_min) &
                              poly_float::lessThanOrEqual(velocity, velocity_max);
    return poly_float(1.0f) & key_mask & velocity_mask;
  }

  ProducersModule::ZoneGain ProducersModule::advanceZoneGain(poly_float& gain_state, poly_float target,
                                                             poly_mask reset_mask, bool crossfade_on,
                                                             mono_float max_move) {
    ZoneGain gain;
    if (crossfade_on) {
      // Snap to the target on note-on so fresh notes don't crossfade in; glides ramp.
      gain.start = utils::maskLoad(gain_state, target, reset_mask);
      poly_float diff = target - gain.start;
      gain.end = gain.start + utils::clamp(diff, -max_move, max_move);
    }
    else {
      gain.start = target;
      gain.end = target;
    }
    gain_state = gain.end;
    return gain;
  }

  void ProducersModule::addZonedBuffer(poly_float* dest, const poly_float* source,
                                       const ZoneGain& gain, int num_samples, const poly_float* ratio) const {
    poly_float current = gain.start;
    poly_float delta = (gain.end - gain.start) * (1.0f / num_samples);
    if (ratio != nullptr) {
      for (int i = 0; i < num_samples; ++i) {
        dest[i] += source[i] * current * ratio[i];
        current += delta;
      }
      return;
    }
    for (int i = 0; i < num_samples; ++i) {
      dest[i] += source[i] * current;
      current += delta;
    }
  }

  void ProducersModule::addOscillatorRoute(ModulationConnectionProcessor* processor, int source, int destination) {
    removeOscillatorRoute(processor);
    if (oscillator_routes_->size() < oscillator_routes_->capacity())
      oscillator_routes_->push_back({ processor, source, destination });
  }

  void ProducersModule::removeOscillatorRoute(ModulationConnectionProcessor* processor) {
    auto& routes = *oscillator_routes_;
    routes.erase(std::remove_if(routes.begin(), routes.end(),
                                [processor](const OscillatorRoute& route) { return route.processor == processor; }),
                 routes.end());
  }

  void ProducersModule::runOscillatorRoutes(int slot, bool into_slot, int num_samples) {
    ProcessorRouter* voice = voice_handler_ != nullptr ? voice_handler_->processingVoiceRouter() : nullptr;
    if (voice == nullptr)
      return;

    for (const OscillatorRoute& route : *oscillator_routes_) {
      const bool runs_now = into_slot ? route.destination == slot
                                      : route.source == slot && route.destination < 0;
      if (!runs_now)
        continue;
      if (Processor* local = voice->findLocalProcessor(route.processor))
        static_cast<ModulationConnectionProcessor*>(local)->processRoute(num_samples);
    }
  }

  void ProducersModule::process(int num_samples) {
    SynthModule::process(num_samples);

    // A slot reading another slot through FM, RM or sync, or through a
    // modulation route from that slot's audio, renders after it.
    unsigned dependencies[kNumOscillators];
    for (int i = 0; i < kNumOscillators; ++i) {
      dependencies[i] = 0;
      for (int which = 0; which < 2; ++which) {
        const int position = slots_[i]->modulatorPosition(which == 1);
        if (position >= 0)
          dependencies[i] |= 1u << getModulationIndex(i, position);
      }
    }
    for (const OscillatorRoute& route : *oscillator_routes_) {
      if (route.destination >= 0)
        dependencies[route.destination] |= 1u << route.source;
    }

    bool any_source_solo = false;
    for (int i = 0; i < kNumOscillators; ++i)
      any_source_solo = any_source_solo || slot_solo_[i]->value() >= 0.5f;

    // Zone crossfade smooths the gain when a producer enters or leaves its zone during a glide.
    poly_mask zone_reset_mask = getResetMask(kReset);
    mono_float crossfade_seconds = zone_crossfade_->value();
    bool crossfade_on = portamento_glide_zones_->value() != 0.0f && crossfade_seconds > 0.0f;
    mono_float zone_max_move = crossfade_on ? (num_samples / (crossfade_seconds * getSampleRate())) : 0.0f;

    // The zone gains come first: they decide which slots the voice renders.
    ZoneGain zone_gains[kNumOscillators];
    poly_float source_masks[kNumOscillators];
    bool audible[kNumOscillators];
    for (int i = 0; i < kNumOscillators; ++i) {
      audible[i] = !(any_source_solo && slot_solo_[i]->value() < 0.5f);
      if (!audible[i])
        continue;
      source_masks[i] = getSourcePlaybackMask(i, getZoneMask(i));
      zone_gains[i] = advanceZoneGain(slot_zone_gain_[i], source_masks[i],
                                      zone_reset_mask, crossfade_on, zone_max_move);
    }
    const unsigned rendered = slotsToRender(zone_gains, audible, dependencies);

    // A slot the voice doesn't need counts as done, so the order below skips it.
    unsigned processed = ~rendered & ((1u << kNumOscillators) - 1);
    auto render = [&](int slot) {
      runOscillatorRoutes(slot, true, num_samples);
      getLocalProcessor(slots_[slot])->process(num_samples);
      processed |= 1u << slot;
      runOscillatorRoutes(slot, false, num_samples);
    };

    int num_processed = 0;
    for (int i = 0; i < kNumOscillators; ++i)
      num_processed += (processed >> i) & 1u;
    int index = 0;
    for (int i = 0; i < kNumOscillators * kNumOscillators && num_processed < kNumOscillators; ++i) {
      const unsigned slot_bit = 1u << index;
      if ((processed & slot_bit) == 0 && (dependencies[index] & ~processed) == 0) {
        num_processed++;
        render(index);
      }
      index = (index + 1) % kNumOscillators;
    }
    // FM, RM, sync and audio routes can form a cycle. Break it in slot order
    // using the preceding block for sources not yet rendered, so every slot
    // advances instead of replaying a stale output.
    if (num_processed < kNumOscillators) {
      for (int i = 0; i < kNumOscillators; ++i) {
        if ((processed & (1u << i)) == 0)
          render(i);
      }
    }

    poly_float* filter1_output = output(kToFilter1)->buffer;
    poly_float* filter2_output = output(kToFilter2)->buffer;
    poly_float* raw_output = output(kRawOut)->buffer;
    poly_float* bus1_output = output(kBus1Out)->buffer;
    poly_float* bus2_output = output(kBus2Out)->buffer;
    poly_float* bus3_output = output(kBus3Out)->buffer;
    poly_float* direct_output = output(kDirectOut)->buffer;
    bool filter1_on = isFilter1On();
    bool filter2_on = isFilter2On();
    FilterRouting routing = filterRouting(filter1_on, filter2_on,
                                          filter1_input_ && filter1_input_->value() > 0.5f,
                                          filter2_input_ && filter2_input_->value() > 0.5f);
    auto sourceDestination = [routing, filter1_on, filter2_on](const Value* destination) {
      return filterSourceDestination(destination->value(), routing, filter1_on, filter2_on);
    };
    // The outputs (bits kToFilter1 to kDirectOut) a rendered slot adds to.
    auto slotOutputs = [&](int i) {
      int destination = sourceDestination(slot_destinations_[i]);
      bool raw = destination == constants::kEffects;
      bool filter1 = destination == constants::kFilter1 || destination == constants::kDualFilters;
      bool filter2 = destination == constants::kFilter2 || destination == constants::kDualFilters;
      unsigned mask = 0;
      if (raw || (!filter2 && filter1 && !filter1_on) ||
                 (!filter1 && filter2 && !filter2_on) ||
                 (filter1 && filter2 && !filter1_on && !filter2_on))
        mask |= 1u << kRawOut;
      if (filter1) mask |= 1u << kToFilter1;
      if (filter2) mask |= 1u << kToFilter2;
      if (destination == constants::kBus1) mask |= 1u << kBus1Out;
      if (destination == constants::kBus2) mask |= 1u << kBus2Out;
      if (destination == constants::kBus3) mask |= 1u << kBus3Out;
      if (destination == constants::kDirectOut) mask |= 1u << kDirectOut;
      return mask;
    };

    // Clear only the outputs written this block or the last: every voice has
    // seven, and clearing all of them each block was a real share of a voice.
    unsigned written = 0;
    for (int i = 0; i < kNumOscillators; ++i) {
      if (audible[i] && (rendered & (1u << i)) != 0)
        written |= slotOutputs(i);
    }
    // An output no longer written is cleared whole, as a later, longer block
    // reads past this one's samples.
    for (int index = kToFilter1; index <= kDirectOut; ++index) {
      const unsigned bit = 1u << index;
      if (written & bit)
        utils::zeroBuffer(output(index)->buffer, num_samples);
      else if (*written_outputs_ & bit)
        utils::zeroBuffer(output(index)->buffer, output(index)->buffer_size);
    }
    *written_outputs_ = written;

    // Whether a Multi-sample instrument holds the voice open.
    poly_float instrument_hold = 0.0f;
    for (int i = 0; i < kNumOscillators; ++i) {
      if (audible[i] && (rendered & (1u << i)) != 0)
        instrument_hold = utils::max(instrument_hold,
                                     slots_[i]->output(SourceSlotModule::kHold)->buffer[0] * source_masks[i]);
    }

    // The voice amplitude follows Env 1, raised to full while an instrument in
    // Instrument envelope mode still sounds (closing over 5 ms after). Only that
    // instrument's slot plays at the raised level: every other slot is scaled by
    // (Env 1 / raised)^2, the voice amplitude being the square of the envelope,
    // so it still follows Env 1. With no instrument holding nothing changes.
    const poly_float* envelope = input(kAmplitudeEnvelope)->source->buffer;
    poly_float* gated_envelope = output(kGatedAmplitudeEnvelope)->buffer;
    envelope_gate_ = envelope_gate_ & ~zone_reset_mask;
    const bool gating = poly_float::greaterThan(envelope_gate_, 0.0f).anyMask() ||
                        poly_float::greaterThan(instrument_hold, 0.0f).anyMask();
    // Only a held instrument fills these in, so they are raw storage. As an
    // array of poly_float, every block of every voice built and took down all
    // 1,024 of them, which MSVC does with a library call each: at small
    // buffers that was a real share of a voice.
    alignas(poly_float) unsigned char ratio_storage[sizeof(poly_float) * kMaxBufferSize * kMaxOversample];
    poly_float* envelope_ratio = reinterpret_cast<poly_float*>(ratio_storage);
    if (gating) {
      const mono_float step = 1.0f / std::max(1.0f, kInstrumentGateSeconds * getSampleRate());
      const int count = std::min(num_samples, kMaxBufferSize * kMaxOversample);
      for (int i = 0; i < count; ++i) {
        envelope_gate_ = utils::max(instrument_hold, utils::max(envelope_gate_ - step, 0.0f));
        const poly_float gated = utils::max(envelope[i], envelope_gate_);
        gated_envelope[i] = gated;
        const poly_float ratio = envelope[i] / utils::max(gated, 1.0e-30f);
        new (envelope_ratio + i) poly_float(ratio * ratio);
      }
    }
    else {
      for (int i = 0; i < num_samples; ++i)
        gated_envelope[i] = envelope[i];
    }

    for (int i = 0; i < kNumOscillators; ++i) {
      // A slot the voice didn't render has no gain in it.
      if (!audible[i] || (rendered & (1u << i)) == 0)
        continue;

      const poly_float* buffer = slots_[i]->output(SourceSlotModule::kLevelled)->buffer;
      const ZoneGain& zone_gain = zone_gains[i];
      const poly_float* ratio = gating && !slots_[i]->holdsVoiceOpen() ? envelope_ratio : nullptr;
      const unsigned outputs = slotOutputs(i);
      if (outputs & (1u << kRawOut))
        addZonedBuffer(raw_output, buffer, zone_gain, num_samples, ratio);
      if (outputs & (1u << kToFilter1))
        addZonedBuffer(filter1_output, buffer, zone_gain, num_samples, ratio);
      if (outputs & (1u << kToFilter2))
        addZonedBuffer(filter2_output, buffer, zone_gain, num_samples, ratio);
      if (outputs & (1u << kBus1Out))
        addZonedBuffer(bus1_output, buffer, zone_gain, num_samples, ratio);
      if (outputs & (1u << kBus2Out))
        addZonedBuffer(bus2_output, buffer, zone_gain, num_samples, ratio);
      if (outputs & (1u << kBus3Out))
        addZonedBuffer(bus3_output, buffer, zone_gain, num_samples, ratio);
      if (outputs & (1u << kDirectOut))
        addZonedBuffer(direct_output, buffer, zone_gain, num_samples, ratio);
    }
  }

  void ProducersModule::correctToTime(double seconds) {
    for (int i = 0; i < kNumOscillators; ++i) {
      if (SynthModule* module = slots_[i]->activeModule())
        module->correctToTime(seconds);
    }
  }
} // namespace vital
