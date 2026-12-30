// SPDX-License-Identifier: GPL-3.0-or-later
#include "fx_engine.h"
#include "envelope_module.h"
#include "modulation_connection_processor.h"
#include "sound_engine.h"
#include "spectral_lock_module.h"
#include "maim_module.h"
#include "synth_lfo.h"
#include "random_lfo.h"
#include "operators.h"

namespace vital {
  namespace {
    // The synth retires voices after release. FX has a single persistent
    // envelope per source, so sleep between gates and reset only fresh attacks.
    class FxEnvelope final : public EnvelopeModule {
      public:
        FxEnvelope(const std::string& name, const Output* tempo, bool analog_capable)
            : EnvelopeModule(name, tempo, analog_capable) {
          plug(&fresh_, kReset);
        }

        void hardReset() override {
          if (!active_) return;
          active_ = false;
          output(kValue)->clearBuffer();
          output(kValue)->clearTrigger();
          output(kPhase)->buffer[0] = 0.0f;
        }

        void process(int samples) override {
          // Phase encodes stage + progress. Leave the last block of the
          // release intact until every destination has read it.
          if (active_ && utils::minFloat(output(kPhase)->buffer[0]) >= kVoiceKill)
            hardReset();
          if (!active_) {
            const auto* event = input(kTrigger)->source;
            if (!event->trigger_mask.anyMask() || event->trigger_value[0] != kVoiceOn)
              return;
            active_ = true;
            fresh_.trigger(poly_mask(-1), kVoiceOn, 0);
          }
          EnvelopeModule::process(samples);
          fresh_.clearTrigger();
        }

      private:
        cr::Output fresh_;
        bool active_ = false;
    };
  }

  static_assert(FxRack::Delay::kCapacity >= constants::kEffectSlotCapacity * SpectralLockModule::kMaxSpectralLatencySamples);
  static_assert(FxRack::Delay::kCapacity >= constants::kEffectSlotCapacity * MaimModule::kMaxLatencySamples);

  void FxRack::Lookahead::prepare(int rate) {
    const int capacity = (rate + 99) / 100; // 10 ms, rounded up
    if (capacity != static_cast<int>(history.size())) {
      history.resize(capacity);
      reset();
    }
  }

  void FxRack::Lookahead::reset() {
    position = valid = fade = 0;
    current = previous = 0;
  }

  void FxRack::Lookahead::process(float* left, float* right, int samples, bool first) {
    if (first) current = target;
    if (target == 0 && current == 0 && fade == 0) {
      valid = 0;
      return;
    }
    const int size = static_cast<int>(history.size());
    if (!size) return;
    constexpr int kFadeSamples = 64;
    for (int i = 0; i < samples; ++i) {
      // Keep playing the old tap until the new one has enough history.
      if (target != current && !fade && valid >= target) {
        previous = current;
        current = target;
        fade = kFadeSamples;
      }
      const Frame input { left[i], right ? right[i] : left[i] };
      auto read = [&](int delay) {
        if (!delay) return input;
        if (delay > valid) return Frame{};
        const int index = position - delay;
        return history[index < 0 ? index + size : index];
      };
      Frame output = read(current);
      if (fade) {
        const Frame old = read(previous);
        const float mix = static_cast<float>(--fade) / kFadeSamples;
        output.left += mix * (old.left - output.left);
        output.right += mix * (old.right - output.right);
      }
      history[position] = input;
      if (++position == size) position = 0;
      if (valid < size) ++valid;
      left[i] = output.left;
      if (right) right[i] = output.right;
    }
  }

  void SoundEngine::applyEffectLookahead(float* left, float* right, int samples) {
    auto& fx = *fx_rack_;
    fx.lookahead.process(left, right, samples, !fx.started);
  }

  void FxRack::reset() {
    started = playing = blending = bypassing = false;
    note_on = false;
    main_gate = side_gate = {};
    lookahead.reset();
    mod_wheel.reset();
    pitch_wheel.reset();
    for (auto& trigger : triggers) trigger.reset();
    mix = 0.0f;
    bypass_mix = level = 0;
    follower.set(0.0f);
    alignment.valid = dry.valid = 0;
  }

  void SoundEngine::effectMidiEvent(int status, int data, int value) {
    auto& fx = *fx_rack_;
    const int channel = status & 15;
    const int type = status & 0xf0;
    if (type == 0x90 && value > 0) {
      noteOn(data, value / 127.0f, 0, channel);
      fx.note_on = true;
    }
    else if (type == 0x80 || type == 0x90)
      noteOff(data, value / 127.0f, 0, channel);
    else if (type == 0xe0) {
      // The centre is exactly 8192. Reach both endpoints despite the odd
      // number of steps between centre and the top of the wheel.
      const int offset = (value << 7 | data) - 8192;
      const float bend = offset / (offset < 0 ? 8192.0f : 8191.0f);
      fx.pitch_wheel.move(bend);
    }
    else if (type == 0xb0) {
      if (data == 1)
        fx.mod_wheel.move(value / 127.0f);
      else if (data == 121) {
        fx.mod_wheel.move(0.0f);
        fx.pitch_wheel.move(0.0f);
      }
      else if (data == 120 || data == 123)
        allNotesOff(0, channel);
    }
  }

  void FxRack::Trigger::reset() {
    held = false;
    if (isEnvelope()) modulator->hardReset();
  }

  void FxRack::Trigger::disable() {
    reset();
    modulator->enable(false);
  }

  bool FxRack::Trigger::usesTrigger() const {
    if (isEnvelope()) return true;
    const int sync = static_cast<int>(mode->value());
    if (!view) return sync == RandomLfo::kNoteTrigger;
    if (view->value() >= 0.5f) return simple->value() == SynthLfo::kSimpleTrigger;
    return sync != SynthLfo::kSync && sync != SynthLfo::kFreeRunning;
  }

  void FxRack::Trigger::configure() {
    if (!modulator->enabled()) {
      audio = midi = held = false;
      return;
    }
    event.clearTrigger();
    audio = midi = false;
    if (usesTrigger()) {
      audio = source->value() != 1.0f;
      use_sidechain = audio && sidechain->value() >= 0.5f;
      midi = source->value() != 0.0f;
    }
  }

  FxRack::Gate FxRack::Gate::next(float peak, float threshold, int hold) const {
    if (!open) return { peak >= threshold, 0 };
    // Re-arm only after 30 ms below the threshold by 6 dB on both channels.
    if (peak >= threshold * 0.5f) return { true, 0 };
    if (quiet_samples + 1 >= hold) return {};
    return { true, quiet_samples + 1 };
  }

  int FxRack::prepareTriggers(InputPair main, InputPair side, int samples, int rate, bool transport, bool held) {
    bool listen_main = false, listen_side = false;
    for (auto& trigger : triggers) {
      trigger.configure();
      if (trigger.audio) {
        if (trigger.use_sidechain) listen_side = true;
        else listen_main = true;
      }
    }

    if (!listen_main) main_gate = {};
    if (!listen_side) side_gate = {};
    const bool main_was_open = main_gate.open, side_was_open = side_gate.open;
    if (listen_main || listen_side) {
      if (threshold_db != threshold->value()) {
        threshold_db = threshold->value();
        threshold_level = std::pow(10.0f, threshold_db * 0.05f);
      }
      const int hold = std::max(1, rate * 30 / 1000);
      for (int i = 0; i < samples; ++i) {
        const Gate next_main = listen_main ? main_gate.next(main.peak(i), threshold_level, hold) : Gate{};
        const Gate next_side = listen_side ? side_gate.next(side.peak(i), threshold_level, hold) : Gate{};
        // Begin a graph block at the earliest edge. Neither gate may consume
        // the event sample twice, even if both change at the same time.
        if (i > 0 && (next_main.open != main_gate.open || next_side.open != side_gate.open)) {
          samples = i;
          break;
        }
        main_gate = next_main;
        side_gate = next_side;
      }
    }

    for (auto& trigger : triggers) {
      if (!trigger.modulator->enabled()) continue;
      const bool clocked = !trigger.audio && !trigger.midi;
      const bool audio_gate = trigger.audio && (trigger.use_sidechain ? side_gate.open : main_gate.open);
      const bool audio_on = audio_gate && !(trigger.use_sidechain ? side_was_open : main_was_open);
      const bool down = audio_gate || (trigger.midi && held);
      // An envelope assigned while a note is held or the input is already
      // above threshold opens immediately. Overlapping notes retrigger it.
      const bool start = audio_on || (trigger.midi && note_on) ||
                         (trigger.isEnvelope() && down && !trigger.held);
      if (clocked) {
        if (!started || transport != playing)
          trigger.event.trigger(poly_mask(-1), !started || transport ? kVoiceOn : kVoiceOff, 0);
      }
      else if (start || (trigger.held && !down))
        trigger.event.trigger(poly_mask(-1), start ? kVoiceOn : kVoiceOff, 0);
      trigger.held = down || start;
    }
    note_on = false;
    playing = transport;
    return samples;
  }

  void FxRack::disableSources() {
    for (auto& trigger : triggers) trigger.disable();
    disableSource(follower.output());
  }

  void FxRack::disableSource(const Output* source) {
    if (source == follower.output()) {
      level = 0.0f;
      follower.set(0.0f);
      follower.enable(false);
      return;
    }
    for (auto& trigger : triggers) {
      if (trigger.modulator == source->owner) {
        trigger.disable();
        return;
      }
    }
  }

  template <typename Peak>
  void FxRack::follow(int samples, int rate, Peak peakAt) {
    if (rate != sample_rate || attack_ms != attack->value() || release_ms != release->value()) {
      sample_rate = rate;
      attack_ms = attack->value();
      release_ms = release->value();
      rise = -std::expm1(-1000.0f / (attack_ms * rate));
      fall = -std::expm1(-1000.0f / (release_ms * rate));
    }
    if (gain_db != gain->value()) {
      gain_db = gain->value();
      sensitivity = std::pow(10.0f, gain_db * 0.05f);
    }
    // Link the channels so a transient on either side moves both together.
    for (int i = 0; i < samples; ++i) {
      const float peak = peakAt(i);
      level += (peak - level) * (peak > level ? rise : fall);
    }
    follower.set(std::min(level * sensitivity, 1.0f));
  }

  void SoundEngine::initFxRack() {
    fx_rack_ = std::make_unique<FxRack>();
    auto& fx = *fx_rack_;
    last_oversampling_amount_ = 1;
    createBaseControl("bypass");
    Output* tempo = createMonoModControl("beats_per_minute");
    fx.parallel = createBaseControl("parallel_enabled");
    fx.blend = createMonoModControl("parallel_blend");
    note_monitor_.setPitchControls(createBaseControl("pitch_bend_range"), nullptr, nullptr);
    fx.tap = createBaseControl("follower_tap");
    fx.follower_sidechain = createBaseControl("follower_sidechain");
    fx.attack = createBaseControl("follower_attack");
    fx.release = createBaseControl("follower_release");
    fx.gain = createBaseControl("follower_gain");
    fx.threshold = createBaseControl("follower_threshold");
    fx.lookahead.milliseconds = createBaseControl("follower_lookahead");

    auto source = [this](const std::string& id, Output* output) {
      data_->mod_sources[id] = output;
      createStatusOutput(id, output);
    };
    source("audio_follower", fx.follower.output());
    data_->controls["pitch_wheel"] = &fx.pitch_wheel;
    data_->controls["mod_wheel"] = &fx.mod_wheel;
    fx.pitch_wheel.source.set(0.5f);
    source("pitch_wheel", fx.pitch_wheel.source.output());
    source("mod_wheel", fx.mod_wheel.source.output());
    for (int i = 0; i < kNumMacros; ++i) {
      const auto name = "macro_control_" + std::to_string(i + 1);
      source(name, createMonoModControl(name));
    }
    auto addModulator = [&](FxRack::Trigger& trigger, const std::string& name, SynthModule* module, int input) {
      module->shareDependencyScratch(*this);
      trigger.modulator = module;
      trigger.source = createBaseControl(name + "_trigger_source");
      trigger.sidechain = createBaseControl(name + "_trigger_sidechain");
      module->plug(&trigger.event, input);
      addSubmodule(module);
      addProcessor(module);
      source(name, module->output());
    };
    for (int i = 0; i < kNumLfos; ++i) {
      const auto name = "lfo_" + std::to_string(i + 1);
      fx.shapes[i].setLoop(false);
      fx.shapes[i].initTriangle();
      auto* lfo = fx.lfos[i] = new LfoModule(name, &fx.shapes[i], tempo);
      lfo->plug(&fx.midi_note, LfoModule::kMidi);
      addModulator(fx.triggers[i], name, lfo, LfoModule::kNoteTrigger);
      createStatusOutput(name + "_phase", lfo->output(LfoModule::kOscPhase));
      createStatusOutput(name + "_frequency", lfo->output(LfoModule::kOscFrequency));
    }
    for (int i = 0; i < kNumRandomLfos; ++i) {
      const auto name = "random_" + std::to_string(i + 1);
      auto* random = fx.random[i] = new RandomLfoModule(name, tempo);
      random->plug(&fx.midi_note, RandomLfoModule::kMidi);
      addModulator(fx.triggers[kNumLfos + i], name, random, RandomLfoModule::kNoteTrigger);
    }
    for (int i = 0; i < kNumEnvelopes; ++i) {
      const auto name = "env_" + std::to_string(i + 1);
      auto* envelope = new FxEnvelope(name, tempo, i == 0);
      addModulator(fx.triggers[kNumLfos + kNumRandomLfos + i], name, envelope, EnvelopeModule::kTrigger);
      createStatusOutput(name + "_phase", envelope->output(EnvelopeModule::kPhase));
    }
    for (int i = 0; i < kMaxModulationConnections; ++i) {
      const auto number = std::to_string(i + 1);
      const auto prefix = "modulation_" + number;
      auto* route = fx.routes.atIndex(i)->modulation_processor.get();
      route->shareDependencyScratch(*this);
      route->plug(&fx.reset_event, ModulationConnectionProcessor::kReset);
      route->plug(createMonoModControl(prefix + "_amount"), ModulationConnectionProcessor::kModulationAmount);
      route->initializeBaseValue(data_->controls.at(prefix + "_amount"));
      route->plug(createMonoModControl(prefix + "_power"), ModulationConnectionProcessor::kModulationPower);
      addProcessor(route);
      addSubmodule(route);
      route->enable(false);
      createStatusOutput("modulation_source_" + number, route->output(ModulationConnectionProcessor::kModulationSource));
      createStatusOutput("modulation_amount_" + number, route->output(ModulationConnectionProcessor::kModulationPreScale));
    }
    // The rack runs in insertion order. Sum the current block of modulation
    // after the routes, including a note that split a host block in two.
    fx.output_level = createMonoModControl("global_output", true, true);
    fx.output_base = static_cast<SmoothValue*>(data_->controls.at("global_output"));
    getMonoModulationDestination("global_output")->plug(&fx.reset_event, ModulationSum::kReset);
    auto chain = [&](const std::string& prefix) {
      auto* result = new ReorderableEffectChain(tempo, fx.key_offset.output(), prefix, convolution_worker_,
                                                &trance_gate_clock_, preparation_worker_, &note_monitor_);
#ifdef ATLAS_FX_PLUGIN
      for (int slot = 0; slot < constants::kMaxEffectSlots; ++slot) {
        const auto id = prefix + "fx_slot_" + std::to_string(slot + 1) + "_";
        result->setCrossovers(slot, createMonoModControl(id + "split_two_crossover"),
                              createMonoModControl(id + "split_three_low_crossover"),
                              createMonoModControl(id + "split_three_high_crossover"));
      }
#endif
      result->plug(&fx.input, ReorderableEffectChain::kAudio);
      result->plug(createBaseControl(prefix + "effect_chain_order"), ReorderableEffectChain::kOrder);
      addSubmodule(result);
      addProcessor(result);
      return result;
    };
    effect_chain_ = chain("");
    bus_effect_chains_[0] = chain("bus_1_");
    SynthModule::init();
    for (int i = 0; i < kNumLfos; ++i) {
      const auto name = "lfo_" + std::to_string(i + 1);
      const auto controls = fx.lfos[i]->getControls();
      auto& trigger = fx.triggers[i];
      trigger.mode = controls.at(name + "_sync_type");
      trigger.view = controls.at(name + "_view");
      trigger.simple = controls.at(name + "_simple_trigger");
    }
    for (int i = 0; i < kNumRandomLfos; ++i) {
      const auto name = "random_" + std::to_string(i + 1);
      fx.triggers[kNumLfos + i].mode = fx.random[i]->getControls().at(name + "_sync_type");
    }
    effect_chain_->setOversampleAmount(1);
    bus_effect_chains_[0]->setOversampleAmount(1);
    for (auto& status : data_->status_outputs)
      fx.meters.push_back(status.second.get());
    fx.disableSources();
  }

  int SoundEngine::processEffectInput(float* left, float* right, const float* side_left, const float* side_right,
                                      int samples, bool bypassed, bool playing) {
    auto& fx = *fx_rack_;
    auto* parallel = bus_effect_chains_[0];
    const bool enabled = fx.parallelEnabled();
    const bool first = !fx.started;
    const FxRack::InputPair main_input { left, right }, side_input { side_left, side_right };
    samples = fx.prepareTriggers(main_input, side_input, samples, getSampleRate(), playing, note_monitor_.held());
    const float mod = fx.mod_wheel.position();
    if (mod != fx.mod_wheel.source.value())
      fx.mod_wheel.source.set(mod);
    const float bend = fx.pitch_wheel.position();
    const float normalized = 0.5f + 0.5f * bend;
    if (first || normalized != fx.pitch_wheel.source.value()) {
      fx.pitch_wheel.source.set(normalized);
      setZonedPitchWheel(bend, 0, kLastMidiChannel);
    }
    const float pitch = note_monitor_.note(NoteMonitor::kLastNote) + note_monitor_.offsetSemitones(NoteMonitor::kLastNote);
    if (pitch != fx.midi_note.value()) {
      fx.midi_note.set(pitch);
      fx.key_offset.set(pitch - kMidiTrackCenter);
    }
    // Start the gain and its routes at their recalled values. Otherwise a
    // previous wheel position can briefly open a closed gate after reset.
    if (first) {
      fx.output_base->setHard(fx.output_base->value());
      fx.reset_event.trigger(poly_mask(-1), kVoiceOn, 0);
    }
    fx.started = true;
    trance_gate_clock_.prepare(samples, getSampleRate(), bps_->value());

    for (int i = 0; i < samples; ++i)
      fx.input.buffer[i] = poly_float(left[i], right ? right[i] : left[i]);
    const bool follow_side = fx.follower.enabled() && fx.follower_sidechain->value() >= 0.5f;
    const bool follow_post = fx.follower.enabled() && !follow_side && fx.tap->value() >= 0.5f;
    if (fx.follower.enabled() && !follow_post) {
      const auto input = follow_side ? side_input : main_input;
      fx.follow(samples, getSampleRate(), [input](int i) { return input.peak(i); });
    }

    // Gate the whole chain without recursively enabling every parked effect.
    const bool render = !bypassed || (!first && fx.bypass_mix < 1.0f);
    // If disabling the parallel chain changes latency, its output no longer
    // lines up with the main chain. Only fade between time-aligned signals.
    const bool fade_out = fx.blending && !enabled &&
                          parallel->getLatencySamples() == effect_chain_->getLatencySamples();
    const bool render_parallel = render && (enabled || fade_out);
    effect_chain_->Processor::enable(render);
    parallel->Processor::enable(render_parallel);
    ProcessorRouter::process(samples);
    if (first) fx.reset_event.clearTrigger();
    for (auto* lfo : fx.lfos) lfo->advanceFreeClock(samples);
    for (auto* random : fx.random) random->advanceFreeClock(samples);

    const poly_float target = enabled ? utils::clamp(fx.blend->buffer[0], 0.0f, 1.0f) : poly_float(0.0f);
    const float dry_target = bypassed ? 1.0f : 0.0f;
    if (first) {
      fx.mix = target;
      fx.bypass_mix = dry_target;
    }
    const poly_float step = (target - fx.mix) * (1.0f / samples);
    const float dry_step = (dry_target - fx.bypass_mix) / samples;
    auto* out = output()->buffer;
    const auto* gain = fx.output_level->buffer;
    if (render && !render_parallel && !follow_post && right && !fx.dry.length &&
        !bypassed && fx.bypass_mix == 0.0f) {
      // With no parallel signal, post tap or delay history to maintain, the
      // main chain goes straight to the global gain and stereo outputs.
      const auto* main = effect_chain_->output()->buffer;
      for (int i = 0; i < samples; ++i) {
        const auto value = main[i] * utils::clamp(gain[i], 0.0f, 1.0f);
        left[i] = value[0];
        right[i] = value[1];
        out[i] = value;
      }
    }
    else {
      for (int i = 0; i < samples; ++i) {
        const auto dry = fx.dry.tick(fx.input.buffer[i]);
        poly_float value = dry;
        if (render) {
          value = effect_chain_->output()->buffer[i];
          if (render_parallel) {
            auto other = parallel->output()->buffer[i];
            if (fx.delay_main) value = fx.alignment.tick(value);
            else other = fx.alignment.tick(other);
            fx.mix += step;
            value += fx.mix * (other - value);
          }
        }
        // The dry delay has consumed this input. Reuse it for the post-FX
        // follower so gating the output cannot close its own detector.
        if (follow_post)
          fx.input.buffer[i] = right ? value : poly_float(0.5f * (value[0] + value[1]));
        if (render) {
          value *= utils::clamp(gain[i], 0.0f, 1.0f);
          fx.bypass_mix += dry_step;
          value += (dry - value) * fx.bypass_mix;
        }
        if (right) {
          left[i] = value[0];
          right[i] = value[1];
        }
        else {
          left[i] = 0.5f * (value[0] + value[1]);
          value = left[i];
        }
        out[i] = value;
      }
    }
    fx.mix = target;
    fx.bypass_mix = dry_target;
    if (fx.blending && !enabled)
      parallel->hardReset();
    fx.blending = enabled;
    if (!fx.bypassing && bypassed) {
      effect_chain_->hardReset();
      if (enabled) parallel->hardReset();
      fx.alignment.valid = 0;
    }
    fx.bypassing = bypassed;
    // Read the finished mix only after all routes have run, breaking feedback.
    if (follow_post)
      fx.follow(samples, getSampleRate(), [&fx](int i) {
        return std::max(std::abs(fx.input.buffer[i][0]), std::abs(fx.input.buffer[i][1]));
      });
    for (auto* meter : fx.meters) meter->update();
    return samples;
  }
}
