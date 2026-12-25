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

#include "voice_handler.h"

#include "synth_constants.h"
#include "utils.h"

namespace vital {

  namespace {
    constexpr int kParallelVoices = poly_float::kSize / 2;
    constexpr int kChannelShift = 8;
    constexpr int kNoteMask = (1 << kChannelShift) - 1;

    force_inline int combineNoteChannel(int note, int channel) {
      return (channel << kChannelShift) + note;
    }

    force_inline int getChannel(int value) {
      return value >> kChannelShift;
    }

    force_inline int getNote(int value) {
      return value & kNoteMask;
    }

    // One channel per oscillator slot, above the MIDI channels (voice_channels).
    constexpr int kFirstAtlasInternalArpChannel = voice_channels::kFirstArp;
    constexpr int kNumAtlasInternalArpChannels = voice_channels::kNumArp;

    force_inline bool isAtlasInternalArpChannel(int channel) {
      return voice_channels::isArp(channel);
    }

    // An arpeggiator's or a fretboard string's channel.
    force_inline bool isAtlasInternalChannel(int channel) {
      return voice_channels::isInternal(channel);
    }

    // Voices are counted and replaced within the group of the note's
    // channel: one arpeggiator channel (one oscillator slot's arpeggiators)
    // or every key played from outside.
    force_inline bool inVoiceGroup(Voice* voice, int channel) {
      const int voice_channel = voice->state().channel;
      return isAtlasInternalChannel(channel) ? voice_channel == channel :
                                               !isAtlasInternalChannel(voice_channel);
    }

    force_inline int getControlChannel(int channel) {
      return isAtlasInternalChannel(channel) ? 0 : channel;
    }

    force_inline int voiceCompareNewestFirst(Voice* left, Voice* right) {
      int left_count = left->state().note_count;
      int right_count = right->state().note_count;
      return left_count - right_count;
    }

    force_inline int voiceCompareLowestFirst(Voice* left, Voice* right) {
      return right->state().midi_note - left->state().midi_note;
    }

    force_inline int voiceCompareHighestFirst(Voice* left, Voice* right) {
      return left->state().midi_note - right->state().midi_note;
    }

    force_inline int pressedCompareLowestFirst(int left, int right) {
      return getNote(right) - getNote(left);
    }

    force_inline int pressedCompareHighestFirst(int left, int right) {
      return getNote(left) - getNote(right);
    }
  } // namespace

  Voice::Voice(AggregateVoice* parent) : voice_index_(0), voice_mask_(0), event_sample_(-1),
      aftertouch_sample_(-1), aftertouch_(0.0f), slide_sample_(-1), slide_(0.0f), parent_(parent) {
    state_.event = kVoiceOff;
    state_.midi_note = 0;
    state_.tuned_note = 0;
    state_.velocity = 0;
    state_.last_note = 0;
    state_.note_pressed = 0;
    state_.channel = 0;
    key_state_ = kDead;
    last_key_state_ = kDead;
  }

  VoiceHandler::VoiceHandler(int num_outputs, int polyphony, bool control_rate) :
      SynthModule(kNumInputs, num_outputs, control_rate), polyphony_(0), legato_(false),
      voice_killer_(nullptr), last_num_voices_(0), last_played_note_(-1.0f),
      sustain_(), sostenuto_(), mod_wheel_values_(), pitch_wheel_values_(), zoned_pitch_wheel_values_(),
      pressure_values_(), slide_values_(), tuning_(nullptr),
      voice_priority_(kRoundRobin), voice_override_(kKill), total_notes_(0) {
    pressed_notes_.reserve(kMidiSize);
    all_voices_.reserve(kMaxPolyphony + kParallelVoices);
    free_voices_.reserve(kMaxPolyphony + kParallelVoices);
    active_voices_.reserve(kMaxPolyphony + kParallelVoices);
    all_aggregate_voices_.reserve(kMaxPolyphony / kParallelVoices + kParallelVoices);
    active_aggregate_voices_.reserve(kMaxPolyphony / kParallelVoices + kParallelVoices);

    voice_midi_ = &note_;

    voice_event_.owner = &voice_router_;
    retrigger_.owner = &voice_router_;
    reset_.owner = &voice_router_;
    note_.owner = &voice_router_;
    last_note_.owner = &voice_router_;
    for (auto& source : slot_glide_sources_)
      source.owner = &voice_router_;
    note_pressed_.owner = &voice_router_;
    note_count_.owner = &voice_router_;
    note_in_octave_.owner = &voice_router_;
    channel_.owner = &voice_router_;
    velocity_.owner = &voice_router_;
    midi_key_.owner = &voice_router_;
    lift_.owner = &voice_router_;
    aftertouch_.owner = &voice_router_;
    slide_.owner = &voice_router_;
    active_mask_.owner = &voice_router_;
    mod_wheel_.owner = &voice_router_;
    pitch_wheel_.owner = &voice_router_;
    pitch_wheel_percent_.owner = &voice_router_;
    local_pitch_bend_.owner = &voice_router_;
    global_mod_wheel_.owner = &global_router_;
    global_pitch_wheel_percent_.owner = &global_router_;
    global_pitch_wheel_percent_.trigger_value = 0.5f;

    setPolyphony(polyphony);
    voice_router_.router(this);
    global_router_.router(this);
  }

  VoiceHandler::~VoiceHandler() { }

  void VoiceHandler::prepareVoiceTriggers(AggregateVoice* aggregate_voice, int num_samples) {
    note_.clearTrigger();
    last_note_.clearTrigger();
    channel_.clearTrigger();
    velocity_.clearTrigger();
    midi_key_.clearTrigger();
    lift_.clearTrigger();
    voice_event_.clearTrigger();
    retrigger_.clearTrigger();
    reset_.clearTrigger();
    aftertouch_.clearTrigger();
    slide_.clearTrigger();

    for (Voice* voice : aggregate_voice->voices) {
      if (voice->hasNewEvent()) {
        int offset = voice->event_sample() * getOversampleAmount();
        if (num_samples <= offset)
          voice->shiftVoiceEvent(num_samples / getOversampleAmount());
        else {
          poly_mask mask = voice->voice_mask();
          voice_event_.trigger(mask, voice->state().event, offset);

          if (voice->state().event == kVoiceOn) {
            note_.trigger(mask, voice->state().tuned_note, offset);
            last_note_.trigger(mask, voice->state().last_note, offset);
            for (int i = 0; i < kNumOscillators; ++i) {
              const auto& state = voice->state();
              const poly_float start = state.has_slot_notes ? state.last_slot_notes[i] : state.last_note;
              slot_glide_sources_[i].trigger_value = utils::maskLoad(slot_glide_sources_[i].trigger_value, start, mask);
            }
            velocity_.trigger(mask, voice->state().velocity, offset);
            midi_key_.trigger(mask, voice->state().midi_note, offset);
            channel_.trigger(mask, voice->state().channel, offset);

            if (voice->needsSourceResetOnActivation())
              reset_.trigger(mask, kVoiceOn, offset);
          }
          else if (voice->state().event == kVoiceOff)
            lift_.trigger(mask, voice->state().lift, offset);

          // A fretboard string is always legato: a note into a held one is a hammer-on or pull-off.
          const bool legato = legato_ || voice_channels::isString(voice->state().channel);
          if (!legato || voice->last_key_state() != Voice::kHeld || voice->state().event != kVoiceOn)
            retrigger_.trigger(mask, voice->state().event, offset);

          voice->completeVoiceEvent();
        }

        if (voice->hasNewAftertouch()) {
          int aftertouch_sample = voice->aftertouch_sample() * getOversampleAmount();
          if (num_samples <= aftertouch_sample)
            voice->shiftAftertouchEvent(num_samples / getOversampleAmount());
          else {
            aftertouch_.trigger(voice->voice_mask(), voice->aftertouch(), aftertouch_sample);
            voice->clearAftertouchEvent();
          }
        }

        if (voice->hasNewSlide()) {
          int slide_sample = voice->slide_sample() * getOversampleAmount();
          if (num_samples <= slide_sample)
            voice->shiftSlideEvent(num_samples / getOversampleAmount());
          else {
            slide_.trigger(voice->voice_mask(), voice->slide(), slide_sample);
            voice->clearSlideEvent();
          }
        }
      }
    }
  }

  void VoiceHandler::prepareVoiceValues(AggregateVoice* aggregate_voice) {
    for (Voice* voice : aggregate_voice->voices) {
      poly_mask mask = voice->voice_mask();
      int channel = voice->state().channel;
      int control_channel = getControlChannel(channel);
      poly_float note = utils::maskLoad(note_.trigger_value, voice->state().tuned_note, mask);
      note_.trigger_value = note;
      last_note_.trigger_value = utils::maskLoad(last_note_.trigger_value, voice->state().last_note, mask);

      note_pressed_.trigger_value = utils::maskLoad(note_pressed_.trigger_value, voice->state().note_pressed, mask);
      note_count_.trigger_value = utils::maskLoad(note_count_.trigger_value, voice->state().note_count, mask);
      note_in_octave_.trigger_value = utils::mod(note * (1.0f / kNotesPerOctave));
      channel_.trigger_value = utils::maskLoad(channel_.trigger_value, channel, mask);
      velocity_.trigger_value = utils::maskLoad(velocity_.trigger_value, voice->state().velocity, mask);
      midi_key_.trigger_value = utils::maskLoad(midi_key_.trigger_value, voice->state().midi_note, mask);

      mono_float lift = 0.0f;
      if (voice->released())
        lift = voice->state().lift;
      lift_.trigger_value = utils::maskLoad(lift_.trigger_value, lift, mask);

      aftertouch_.trigger_value = utils::maskLoad(aftertouch_.trigger_value, voice->aftertouch(), mask);
      slide_.trigger_value = utils::maskLoad(slide_.trigger_value, voice->slide(), mask);

      bool dead = voice->key_state() == Voice::kDead;
      poly_float active_value = dead ? 0.0f : 1.0f;
      active_mask_.trigger_value = utils::maskLoad(active_mask_.trigger_value, active_value, mask);

      mono_float mod_wheel = mod_wheel_values_[control_channel];
      mod_wheel_.trigger_value = utils::maskLoad(mod_wheel_.trigger_value, mod_wheel, mask);

      mono_float pitch_wheel = zoned_pitch_wheel_values_[control_channel];
      pitch_wheel_.trigger_value = utils::maskLoad(pitch_wheel_.trigger_value, pitch_wheel, mask);

      mono_float pitch_wheel_percent = pitch_wheel * 0.5f + 0.5f;
      pitch_wheel_percent_.trigger_value = utils::maskLoad(pitch_wheel_percent_.trigger_value,
                                                           pitch_wheel_percent, mask);

      mono_float local_pitch_bend = voice->state().local_pitch_bend * kLocalPitchBendRange;
      local_pitch_bend_.trigger_value = utils::maskLoad(local_pitch_bend_.trigger_value, local_pitch_bend, mask);
    }
  }

  void VoiceHandler::processVoice(AggregateVoice* voice, int num_samples) {
    processing_voice_router_ = static_cast<ProcessorRouter*>(voice->processor.get());
    voice->processor->process(num_samples);
    processing_voice_router_ = nullptr;
  }

  void VoiceHandler::clearAccumulatedOutputs() {
    for (auto& output : accumulated_outputs_)
      utils::zeroBuffer(output.second->buffer, output.second->buffer_size);
  }

  void VoiceHandler::clearNonaccumulatedOutputs() {
    for (auto& outputs : nonaccumulated_outputs_)
      utils::zeroBuffer(outputs.second->buffer, outputs.second->buffer_size);
  }

  void VoiceHandler::accumulateOutputs(int num_samples) {
    for (auto& output : accumulated_outputs_) {
      int buffer_size = std::min(num_samples, output.second->buffer_size);
      poly_float* dest = output.second->buffer;
      const poly_float* source = output.first->buffer;

      for (int i = 0; i < buffer_size; ++i)
        dest[i] += source[i];
    }
  }

  void VoiceHandler::combineAccumulatedOutputs(int num_samples) {
    for (auto& output : accumulated_outputs_) {
      int buffer_size = std::min(num_samples, output.second->buffer_size);
      poly_float* dest = output.second->buffer;

      for (int i = 0; i < buffer_size; ++i)
        dest[i] += utils::swapVoices(dest[i]);
    }
  }

  void VoiceHandler::writeNonaccumulatedOutputs(poly_mask voice_mask, int num_samples) {
    for (auto& outputs : nonaccumulated_outputs_) {
      int buffer_size = std::min(num_samples, outputs.second->buffer_size);
      poly_float* dest = outputs.second->buffer;
      const poly_float* source = outputs.first->buffer;

      VITAL_ASSERT(buffer_size == 1);

      for (int i = 0; i < buffer_size; ++i) {
        poly_float masked = source[i] & voice_mask;
        dest[i] = masked + utils::swapVoices(masked);
      }
    }
  }

  bool VoiceHandler::shouldAccumulate(Output* output) {
    return output->buffer_size > 1 || (output->owner && !output->owner->isControlRate());
  }

  void VoiceHandler::process(int num_samples) {
    global_router_.process(num_samples);

    int num_voices = active_voices_.size();
    if (num_voices == 0) {
      if (last_num_voices_)
        clearAccumulatedOutputs();

      last_num_voices_ = num_voices;
      return;
    }

    int polyphony = static_cast<int>(std::roundf(input(kPolyphony)->at(0)[0]));
    setPolyphony(utils::iclamp(polyphony, 1, kMaxActivePolyphony));

    int priority = utils::roundToInt(input(kVoicePriority)->at(0))[0];
    voice_priority_ = static_cast<VoicePriority>(priority);

    int voice_override = utils::roundToInt(input(kVoiceOverride)->at(0))[0];
    voice_override_ = static_cast<VoiceOverride>(voice_override);

    clearAccumulatedOutputs();

    active_aggregate_voices_.clear();
    AggregateVoice* last_aggregate_voice = nullptr;
    int last_aggregate_index = 0;
    for (Voice* active_voice : active_voices_) {
      if (active_aggregate_voices_.count(active_voice->parent()) == 0)
        active_aggregate_voices_.push_back(active_voice->parent());
      last_aggregate_voice = active_voice->parent();
      last_aggregate_index = active_voice->voice_index();
    }

    if (last_aggregate_voice) {
      active_aggregate_voices_.remove(last_aggregate_voice);
      active_aggregate_voices_.push_back(last_aggregate_voice);
    }

    for (AggregateVoice* aggregate_voice : active_aggregate_voices_) {
      prepareVoiceTriggers(aggregate_voice, num_samples);
      prepareVoiceValues(aggregate_voice);
      processVoice(aggregate_voice, num_samples);
      accumulateOutputs(num_samples);

      // Remove voice if the right processor has a full silent buffer.
      poly_mask alive_mask = constants::kFullMask;
      if (voice_killer_)
        alive_mask = ~utils::getSilentMask(voice_killer_->buffer, num_samples);
      for (Voice* single_voice : aggregate_voice->voices) {
        bool released = single_voice->state().event == kVoiceOff || single_voice->state().event == kVoiceKill;
        bool alive = (single_voice->voice_mask() & alive_mask).sum();
        bool active = active_voices_.count(single_voice);
        if (released && !alive && active) {
          active_voices_.remove(single_voice);
          free_voices_.push_back(single_voice);
          single_voice->markDead();
        }
      }
    }

    combineAccumulatedOutputs(num_samples);

    if (active_voices_.size()) {
      poly_mask voice_mask = constants::kFirstMask;
      if (last_aggregate_index)
        voice_mask = ~voice_mask;

      writeNonaccumulatedOutputs(voice_mask, num_samples);

      last_played_note_ = voice_midi_->trigger_value & voice_mask;
      last_played_note_ += utils::swapVoices(last_played_note_);
    }

    last_num_voices_ = num_voices;
  }

  void VoiceHandler::init() {
    voice_router_.init();
    global_router_.init();
    ProcessorRouter::init();
  }

  void VoiceHandler::setSampleRate(int sample_rate) {
    ProcessorRouter::setSampleRate(sample_rate);
    voice_router_.setSampleRate(sample_rate);
    global_router_.setSampleRate(sample_rate);
    for (auto& aggregate_voice : all_aggregate_voices_)
      aggregate_voice->processor->setSampleRate(sample_rate);
  }

  int VoiceHandler::getNumActiveVoices() {
    return active_voices_.size();
  }

  bool VoiceHandler::isNotePlaying(int note) {
    for (Voice* voice : active_voices_) {
      if (voice->state().event != kVoiceKill && voice->state().midi_note == note)
        return true;
    }
    return false;
  }

  bool VoiceHandler::isNotePlaying(int note, int channel) {
    for (Voice* voice : active_voices_) {
      if (voice->state().event != kVoiceKill && voice->state().midi_note == note && voice->state().channel == channel)
        return true;
    }
    return false;
  }

  void VoiceHandler::sustainOn(int channel) {
    sustain_[channel] = true;
  }

  void VoiceHandler::sustainOff(int sample, int channel) {
    sustain_[channel] = false;
    for (Voice* voice : active_voices_) {
      if (voice->sustained() && !voice->sostenuto() && voice->state().channel == channel)
        voice->deactivate(sample);
    }
  }

  void VoiceHandler::sostenutoOn(int channel) {
    sostenuto_[channel] = true;
    for (Voice* voice : active_voices_) {
      if (voice->state().channel == channel)
        voice->setSostenuto(true);
    }
  }

  void VoiceHandler::sostenutoOff(int sample, int channel) {
    sostenuto_[channel] = false;
    for (Voice* voice : active_voices_) {
      if (voice->state().channel == channel) {
        voice->setSostenuto(false);

        if (voice->sustained() && !sustain_[channel])
          voice->deactivate(sample);
      }
    }
  }

  void VoiceHandler::sustainOnRange(int from_channel, int to_channel) {
    for (int i = from_channel; i <= to_channel; ++i)
      sustain_[i] = true;
  }

  void VoiceHandler::sustainOffRange(int sample, int from_channel, int to_channel) {
    for (int i = from_channel; i <= to_channel; ++i)
      sustain_[i] = false;

    for (Voice* voice : active_voices_) {
      int channel = voice->state().channel;
      if (voice->sustained() && !voice->sostenuto() && channel >= from_channel && channel <= to_channel)
        voice->deactivate(sample);
    }
  }

  void VoiceHandler::sostenutoOnRange(int from_channel, int to_channel) {
    for (int i = from_channel; i <= to_channel; ++i)
      sostenuto_[i] = true;
    for (Voice* voice : active_voices_) {
      int channel = voice->state().channel;

      if (channel >= from_channel && channel <= to_channel)
        voice->setSostenuto(true);
    }
  }

  void VoiceHandler::sostenutoOffRange(int sample, int from_channel, int to_channel) {
    for (int i = from_channel; i <= to_channel; ++i)
      sostenuto_[i] = false;

    for (Voice* voice : active_voices_) {
      int channel = voice->state().channel;
      if (channel >= from_channel && channel <= to_channel) {
        voice->setSostenuto(false);

        if (voice->sustained() && !sustain_[channel])
          voice->deactivate(sample);
      }
    }
  }

  void VoiceHandler::allSoundsOff() {
    pressed_notes_.clear();

    for (Voice* voice : active_voices_) {
      voice->kill(0);
      voice->markDead();
      free_voices_.push_back(voice);
    }

    active_voices_.clear();
  }
  
  void VoiceHandler::allNotesOff(int sample) {
    pressed_notes_.clear();

    for (Voice* voice : active_voices_)
      voice->deactivate(sample);
  }

  void VoiceHandler::allNotesOff(int sample, int channel) {
    allNotesOffRange(sample, channel, channel);
  }

  void VoiceHandler::allNotesOffRange(int sample, int from_channel, int to_channel) {
    for (int i = pressed_notes_.size() - 1; i >= 0; --i) {
      const int channel = getChannel(pressed_notes_[i]);
      if (channel >= from_channel && channel <= to_channel)
        pressed_notes_.removeAt(i);
    }

    for (Voice* voice : active_voices_) {
      int channel = voice->state().channel;
      if (channel >= from_channel && channel <= to_channel)
        voice->deactivate(sample);
    }
  }

  poly_mask VoiceHandler::getCurrentVoiceMask() {
    if (active_voices_.size()) {
      if (active_voices_.back()->voice_index())
        return ~constants::kFirstMask;
      return constants::kFirstMask;
    }

    return 0;
  }

  Voice* VoiceHandler::grabVoice(bool legato_transition, int channel) {
    Voice* voice = nullptr;

    // A real mono-legato transition must continue the group's currently
    // sounding voice. There can also be an older Kill tail in active_voices_;
    // never select that tail just because it appears earlier in the priority
    // list. kTriggering covers multiple note-ons queued inside one host block.
    if (legato_transition) {
      voice = grabVoiceOfType(Voice::kHeld, channel);
      if (voice == nullptr)
        voice = grabVoiceOfType(Voice::kTriggering, channel);
      if (voice)
        return voice;
    }

    // Vital's mono Legato mode reuses a released voice after a real key gap.
    // The note still retriggers, but its envelope restarts seamlessly from the
    // current release value instead of summing a new oscillator with a 50 ms
    // Kill tail. Retrig mode keeps the independent outgoing tail behavior.
    const bool allow_release_overlap = voice_override_ == kKill && !legato_;
    // A fretboard string sounds one note at a time: a new one takes over its voice.
    const bool string_channel = voice_channels::isString(channel);
    const bool below_limit = string_channel ? getNumActiveVoices(channel) < 1
                                            : getNumActiveVoices(channel) < polyphony() || allow_release_overlap;
    auto grabSpareVoice = [this] {
      Voice* spare = grabFreeParallelVoice();
      return spare != nullptr ? spare : grabFreeVoice();
    };
    if (below_limit)
      voice = grabSpareVoice();

    // At the limit a note takes over one of its group's voices. A key also
    // does with the pool empty; an arpeggiator note below its limit goes
    // straight to the tails of every arpeggiator instead, so it does not cut
    // its own slot's sounding notes while another slot's tails ring.
    static constexpr Voice::KeyState kStealOrder[] = { Voice::kReleased, Voice::kSustained, Voice::kHeld,
                                                       Voice::kTriggering };
    if (!below_limit || !isAtlasInternalChannel(channel)) {
      for (Voice::KeyState key_state : kStealOrder) {
        if (voice == nullptr)
          voice = grabVoiceOfType(key_state, channel);
      }
    }

    // At the limit with every voice of the group fading out: a spare voice
    // rather than another group's.
    if (voice == nullptr && !below_limit)
      voice = grabSpareVoice();

    // Arpeggiator tails can fill the whole pool. A key played on a slot the
    // arpeggiator does not play then takes one of them rather than going
    // unheard, and so does an arpeggiator note.
    for (Voice::KeyState key_state : kStealOrder) {
      if (voice == nullptr)
        voice = grabArpVoiceOfType(key_state);
    }

    return voice;
  }

  bool VoiceHandler::hasHeldVoice(int channel) const {
    for (Voice* voice : active_voices_) {
      const Voice::KeyState key_state = voice->key_state();
      if (inVoiceGroup(voice, channel) && voice->state().event != kVoiceKill &&
          (key_state == Voice::kHeld || key_state == Voice::kTriggering))
        return true;
    }
    return false;
  }

  Voice* VoiceHandler::grabFreeVoice() {
    Voice* voice = nullptr;
    if (free_voices_.size()) {
      voice = free_voices_.front();
      free_voices_.pop_front();
    }
    return voice;
  }

  Voice* VoiceHandler::grabFreeParallelVoice() {
    for (auto& aggregate_voice : all_aggregate_voices_) {
      Voice* dead_voice = nullptr;
      bool has_active_voice = false;

      for (Voice* single_voice : aggregate_voice->voices) {
        if (single_voice->key_state() == Voice::kDead)
          dead_voice = single_voice;
        else
          has_active_voice = true;
      }

      if (has_active_voice && dead_voice) {
        VITAL_ASSERT(free_voices_.count(dead_voice));
        free_voices_.remove(dead_voice);
        return dead_voice;
      }
    }
    return nullptr;
  }

  Voice* VoiceHandler::grabVoiceOfType(Voice::KeyState key_state, int channel) {
    for (auto iter = active_voices_.begin(); iter != active_voices_.end(); ++iter) {
      Voice* voice = *iter;
      const bool fading_out = voice->state().event == kVoiceKill;
      if (!fading_out && voice->key_state() == key_state && inVoiceGroup(voice, channel)) {
        active_voices_.erase(iter);
        return voice;
      }
    }
    return nullptr;
  }

  Voice* VoiceHandler::grabRingingVoice(int note, int channel) {
    for (auto iter = active_voices_.begin(); iter != active_voices_.end(); ++iter) {
      Voice* voice = *iter;
      const Voice::KeyState key_state = voice->key_state();
      if (voice->state().event != kVoiceKill && voice->state().midi_note == note &&
          voice->state().channel == channel &&
          (key_state == Voice::kSustained || key_state == Voice::kReleased)) {
        active_voices_.erase(iter);
        return voice;
      }
    }
    return nullptr;
  }

  Voice* VoiceHandler::grabArpVoiceOfType(Voice::KeyState key_state) {
    for (auto iter = active_voices_.begin(); iter != active_voices_.end(); ++iter) {
      Voice* voice = *iter;
      const bool fading_out = voice->state().event == kVoiceKill;
      if (!fading_out && voice->key_state() == key_state && isAtlasInternalChannel(voice->state().channel)) {
        active_voices_.erase(iter);
        return voice;
      }
    }
    return nullptr;
  }

  int VoiceHandler::getNumActiveVoices(int channel) const {
    int count = 0;
    for (Voice* voice : active_voices_) {
      if (inVoiceGroup(voice, channel))
        ++count;
    }
    return count;
  }

  Voice* VoiceHandler::getVoiceToKill(int max_voices, int channel) {
    int excess_voices = getNumActiveVoices(channel) - max_voices;
    Voice* released = nullptr;
    Voice* sustained = nullptr;
    Voice* held = nullptr;

    for (Voice* voice : active_voices_) {
      if (!inVoiceGroup(voice, channel))
        continue;
      if (voice->state().event == kVoiceKill)
        excess_voices--;
      else if (released == nullptr && voice->key_state() == Voice::kReleased)
        released = voice;
      else if (sustained == nullptr && voice->key_state() == Voice::kSustained)
        sustained = voice;
      else if (held == nullptr)
        held = voice;
    }

    // Return null if we've killed enough voices.
    if (excess_voices <= 0)
      return nullptr;

    if (released)
      return released;

    if (sustained)
      return sustained;

    if (held)
      return held;

    return nullptr;
  }

  int VoiceHandler::grabNextUnplayedPressedNote() {
    auto iter = pressed_notes_.begin();

    // Round Robin decides which voice a new note takes. A released key hands
    // its voice to the newest held key, as with Newest: Vital moved the key it
    // returned to behind the others, so one voice alternated between two
    // held keys each time a third was tapped.
    if (voice_priority_ == kNewest || voice_priority_ == kRoundRobin) {
      iter = pressed_notes_.end();

      while (iter != pressed_notes_.begin()) {
        iter--;
        if (!isNotePlaying(getNote(*iter), getChannel(*iter)))
          break;
      }
    }
    else {
      for (; iter != pressed_notes_.end(); ++iter) {
        if (!isNotePlaying(getNote(*iter), getChannel(*iter)))
          break;
      }
    }

    return *iter;
  }

  void VoiceHandler::sortVoicePriority() {
    switch (voice_priority_) {
      case kHighest:
        active_voices_.sort<voiceCompareLowestFirst>();
        pressed_notes_.sort<pressedCompareHighestFirst>();
        break;
      case kLowest:
        active_voices_.sort<voiceCompareHighestFirst>();
        pressed_notes_.sort<pressedCompareLowestFirst>();
        break;
      case kOldest:
        active_voices_.sort<voiceCompareNewestFirst>();
        break;
      default:
        break;
    }
  }

  void VoiceHandler::noteOn(int note, mono_float velocity, int sample, int channel) {
    VITAL_ASSERT(channel >= 0 && (channel < kNumMidiChannels || isAtlasInternalChannel(channel)));

    const bool internal_arp = isAtlasInternalChannel(channel);
    const int control_channel = getControlChannel(channel);
    // An arpeggiator's notes follow the voice count like keys do, each
    // oscillator slot's (one channel) on their own. With one voice and
    // Legato, a note played into a held one continues it.
    const bool note_held = internal_arp ? hasHeldVoice(channel) : pressed_notes_.size() != 0;
    const bool string_channel = voice_channels::isString(channel);
    const bool legato_transition = string_channel ? note_held : legato_ && polyphony_ == 1 && note_held;
    // Restrike: the note's ringing voice plays it again. Its sources keep
    // their state (it was not dead), so a String strikes the vibrating string.
    Voice* voice = nullptr;
    if (!legato_transition && restrikesRepeatedNotes(channel))
      voice = grabRingingVoice(note, channel);
    if (voice == nullptr)
      voice = grabVoice(legato_transition, channel);
    if (voice == nullptr)
      return;

    mono_float tuned_note = note;
    if (tuning_)
      tuned_note = tuning_->convertMidiNote(note);

    // Snapshot the previous pitches now. Another note can arrive before this
    // voice renders, in which case it starts from this note's target.
    voice->setSlotGlideSources(!internal_arp && have_slot_notes_ ? &last_slot_notes_ : nullptr);
    // An arpeggiator note glides only out of the note it continues.
    poly_float last_note = tuned_note;
    if (internal_arp) {
      if (legato_transition)
        last_note = voice->state().tuned_note;
    }
    else {
      if (last_played_note_[0] >= 0.0f)
        last_note = last_played_note_;
      last_played_note_ = tuned_note;
      have_slot_notes_ = false;

      int note_value = combineNoteChannel(note, channel);
      pressed_notes_.remove(note_value);
      pressed_notes_.push_back(note_value);
    }

    total_notes_++;
    const int arp_notes_pressed = legato_transition ? 2 : 1;
    const int note_pressed = internal_arp ? arp_notes_pressed : pressed_notes_.size();
    if (legato_transition) {
      voice->retarget(note, tuned_note, last_note, note_pressed, total_notes_, sample, channel);
      // A hammer-on or pull-off on a fretboard string is as hard as its finger.
      if (string_channel)
        voice->setVelocity(velocity);
    }
    else
      voice->activate(note, tuned_note, velocity, last_note, note_pressed, total_notes_, sample, channel);
    voice->setLocalPitchBend(pitch_wheel_values_[control_channel]);
    voice->setAftertouch(pressure_values_[control_channel]);
    voice->setSlide(slide_values_[control_channel]);
    active_voices_.push_back(voice);

    sortVoicePriority();

    // In Kill mode a non-legato note starts on a spare voice while the
    // outgoing voice fades independently. Schedule that fade at the MIDI
    // event's exact sample rather than at the start of the host block.
    if (voice_override_ == kKill && !legato_transition) {
      Voice* sacrifice = getVoiceToKill(string_channel ? 1 : polyphony_, channel);
      if (sacrifice)
        sacrifice->kill(sample);
    }
  }

  void VoiceHandler::noteOff(int note, mono_float lift, int sample, int channel) {
    if (isAtlasInternalChannel(channel)) {
      // Each arpeggiator or string note-off ends one note-on. Releasing a voice that is
      // already ringing out would restart its release from where it is, so
      // repeated notes of one pitch kept every older tail alive and filled
      // the voice pool.
      for (Voice* voice : active_voices_) {
        const Voice::KeyState key_state = voice->key_state();
        if (voice->state().midi_note == note && voice->state().channel == channel &&
            voice->state().event != kVoiceKill && key_state != Voice::kReleased && key_state != Voice::kDead) {
          voice->deactivate(sample);
          voice->setLiftVelocity(lift);
          break;
        }
      }
      return;
    }

    pressed_notes_.removeAll(combineNoteChannel(note, channel));

    for (Voice* voice : active_voices_) {
      if (voice->state().midi_note == note && voice->state().channel == channel) {
        if (sustain_[channel]) {
          voice->sustain();
          voice->setLiftVelocity(lift);
        }
        else {
          if (polyphony_ <= pressed_notes_.size() && voice->state().event != kVoiceKill) {
            Voice* new_voice = voice;
            if (voice_override_ == kKill && !legato_) {
              voice->kill(sample);
              new_voice = grabVoice(false, channel);
              // Every other voice is fading out or belongs to an
              // arpeggiator: hand the held note to this one, as the Steal
              // override does, instead of a voice that does not exist.
              if (new_voice == nullptr) {
                new_voice = voice;
                active_voices_.remove(voice);
              }
            }
            else
              active_voices_.remove(voice);

            if (voice_priority_ == kNewest)
              active_voices_.push_front(new_voice);
            else
              active_voices_.push_back(new_voice);

            int old_note_value = grabNextUnplayedPressedNote();

            mono_float old_note = getNote(old_note_value);
            int old_channel = getChannel(old_note_value);
            mono_float tuned_note = old_note;
            if (tuning_)
              tuned_note = tuning_->convertMidiNote(old_note);

            total_notes_++;
            new_voice->setSlotGlideSources(have_slot_notes_ ? &last_slot_notes_ : nullptr);
            if (legato_)
              new_voice->retarget(old_note, tuned_note, last_played_note_,
                                  pressed_notes_.size() + 1, total_notes_, sample, old_channel);
            else
              new_voice->activate(old_note, tuned_note, voice->state().velocity,
                                  last_played_note_, pressed_notes_.size() + 1, total_notes_, sample, old_channel);
            new_voice->setLocalPitchBend(pitch_wheel_values_[old_channel]);
            new_voice->setAftertouch(pressure_values_[old_channel]);
            new_voice->setSlide(slide_values_[old_channel]);
          }
          else {
            voice->deactivate(sample);
            voice->setLiftVelocity(lift);
          }
        }
      }
    }

    sortVoicePriority();
  }

  void VoiceHandler::setAftertouch(int note, mono_float aftertouch, int sample, int channel) {
    aftertouch_.trigger_value = aftertouch;
    for (Voice* voice : active_voices_) {
      if (voice->state().midi_note == note && voice->state().channel == channel)
        voice->setAftertouch(aftertouch, sample);
    }
  }

  void VoiceHandler::setChannelAftertouch(int channel, mono_float aftertouch, int sample) {
    pressure_values_[channel] = aftertouch;
    aftertouch_.trigger_value = aftertouch;
    for (Voice* voice : active_voices_) {
      if (voice->state().channel == channel && voice->held())
        voice->setAftertouch(aftertouch, sample);
    }
  }

  void VoiceHandler::setChannelRangeAftertouch(int from_channel, int to_channel, mono_float aftertouch, int sample) {
    for (int i = from_channel; i <= to_channel; ++i)
      pressure_values_[i] = aftertouch;
    aftertouch_.trigger_value = aftertouch;
    for (Voice* voice : active_voices_) {
      int channel = voice->state().channel;
      if (channel >= from_channel && channel <= to_channel)
        voice->setAftertouch(aftertouch, sample);
    }
  }

  void VoiceHandler::setChannelSlide(int channel, mono_float slide, int sample) {
    slide_values_[channel] = slide;
    slide_.trigger_value = slide;
    for (Voice* voice : active_voices_) {
      if (voice->state().channel == channel && voice->held())
        voice->setSlide(slide, sample);
    }
  }

  void VoiceHandler::setChannelRangeSlide(int from_channel, int to_channel, mono_float slide, int sample) {
    for (int i = from_channel; i <= to_channel; ++i)
      slide_values_[i] = slide;
    slide_.trigger_value = slide;
    for (Voice* voice : active_voices_) {
      int channel = voice->state().channel;
      if (channel >= from_channel && channel <= to_channel)
        voice->setSlide(slide, sample);
    }
  }

  void VoiceHandler::setPolyphony(int polyphony) {
    while (all_voices_.size() < polyphony)
      addParallelVoices();

    // The keys' voices (group 0), then each arpeggiator channel's.
    int num_voices[1 + kNumAtlasInternalArpChannels] = {};
    for (Voice* voice : active_voices_) {
      const int channel = voice->state().channel;
      // A fretboard string keeps its one voice whatever the polyphony.
      if (voice_channels::isString(channel))
        continue;
      num_voices[isAtlasInternalArpChannel(channel) ? 1 + channel - kFirstAtlasInternalArpChannel : 0]++;
    }
    for (int group = 0; group <= kNumAtlasInternalArpChannels; ++group) {
      const int channel = group == 0 ? 0 : kFirstAtlasInternalArpChannel + group - 1;
      for (int i = polyphony; i < num_voices[group]; ++i) {
        Voice* sacrifice = getVoiceToKill(polyphony, channel);
        if (sacrifice)
          sacrifice->kill();
      }
    }

    polyphony_ = polyphony;
  }

  mono_float VoiceHandler::getLastActiveNote() const {
    if (active_voices_.size())
      return active_voices_.back()->state().tuned_note;
    return 0.0f;
  }

  void VoiceHandler::addProcessor(Processor* processor) {
    processor->setSampleRate(getSampleRate());
    voice_router_.addProcessor(processor);
  }

  void VoiceHandler::addIdleProcessor(Processor* processor) {
    processor->setSampleRate(getSampleRate());
    voice_router_.addIdleProcessor(processor);
  }

  void VoiceHandler::removeProcessor(Processor* processor) {
    voice_router_.removeProcessor(processor);
  }

  void VoiceHandler::addGlobalProcessor(Processor* processor) {
    global_router_.addProcessor(processor);
  }

  void VoiceHandler::removeGlobalProcessor(Processor* processor) {
    global_router_.removeProcessor(processor);
  }

  void VoiceHandler::resetFeedbacks(poly_mask reset_mask) {
    voice_router_.resetFeedbacks(reset_mask);
  }

  Output* VoiceHandler::registerOutput(Output* output) {
    VITAL_ASSERT(accumulated_outputs_.count(output) == 0);
    VITAL_ASSERT(last_voice_outputs_.count(output) == 0);

    Output* new_output = new Output(output->buffer_size);
    new_output->owner = this;
    ProcessorRouter::registerOutput(new_output);

    if (shouldAccumulate(output))
      accumulated_outputs_[output] = std::unique_ptr<Output>(new_output);
    else {
      last_voice_outputs_[output] = std::unique_ptr<Output>(new_output);
      nonaccumulated_outputs_.ensureCapacity(static_cast<int>(last_voice_outputs_.size()));
    }

    return new_output;
  }

  Output* VoiceHandler::registerControlRateOutput(Output* output, bool active) {
    VITAL_ASSERT(accumulated_outputs_.count(output) == 0);
    VITAL_ASSERT(last_voice_outputs_.count(output) == 0);

    cr::Output* new_output = new cr::Output();
    new_output->owner = this;
    ProcessorRouter::registerOutput(new_output);
    last_voice_outputs_[output] = std::unique_ptr<Output>(new_output);
    nonaccumulated_outputs_.ensureCapacity(static_cast<int>(last_voice_outputs_.size()));
    if (active)
      nonaccumulated_outputs_.push_back({ output, new_output });

    return new_output;
  }

  Output* VoiceHandler::registerOutput(Output* output, int index) {
    VITAL_ASSERT(false);
    return output;
  }

  bool VoiceHandler::isPolyphonic(const Processor* processor) const {
    return processor == &voice_router_;
  }

  void VoiceHandler::setActiveNonaccumulatedOutput(Output* output) {
    if (last_voice_outputs_.count(output) == 0)
      return;

    std::pair<Output*, Output*> pair(output, last_voice_outputs_[output].get());
    if (!nonaccumulated_outputs_.contains(pair))
      nonaccumulated_outputs_.push_back(pair);
  }

  void VoiceHandler::setInactiveNonaccumulatedOutput(Output* output) {
    if (last_voice_outputs_.count(output) == 0)
      return;

    std::pair<Output*, Output*> pair(output, last_voice_outputs_[output].get());
    utils::zeroBuffer(pair.second->buffer, pair.second->buffer_size);
    nonaccumulated_outputs_.remove(pair);
  }

  void VoiceHandler::addParallelVoices() {
    poly_float voice_value = 0.0f;
    for (int i = 0; i < kParallelVoices; ++i) {
      voice_value.set(2 * i, i);
      voice_value.set(2 * i + 1, i);
    }

    std::unique_ptr<AggregateVoice> aggregate_voice = std::make_unique<AggregateVoice>();
    aggregate_voice->processor = std::unique_ptr<Processor>(voice_router_.clone());
    aggregate_voice->processor->process(1);
    aggregate_voice->voices.reserve(kParallelVoices);

    for (int i = 0; i < kParallelVoices; ++i) {
      std::unique_ptr<Voice> single_voice = std::make_unique<Voice>(aggregate_voice.get());
      single_voice->setVoiceInfo(i, poly_float::equal(voice_value, i));

      aggregate_voice->voices.push_back(single_voice.get());
      free_voices_.push_back(single_voice.get());
      all_voices_.push_back(std::move(single_voice));
    }

    all_aggregate_voices_.push_back(std::move(aggregate_voice));
  }
} // namespace vital
