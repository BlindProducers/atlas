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

#include "reorderable_effect_chain.h"
#include "prepared_effect_module.h"
#include "dc_filter.h"

#include "analogue_chorus_module.h"
#include "analogue_flanger_module.h"
#include "analogue_echo_module.h"
#include "analogue_rotary_module.h"
#include "analogue_spring_module.h"
#include "analogue_wah_module.h"
#include "analogue_compressor_module.h"
#include "maim_module.h"
#include "particles_module.h"
#include "drive_dynamics_modules.h"
#include "filter_fx_module.h"
#include "spectral_balance_module.h"
#include "glitch_delay_module.h"
#include "openwurli_amp_module.h"
#include "scanner_vibrato_module.h"
#include "chorus_module.h"
#include "compressor_module.h"
#include "convolution_reverb_module.h"
#include "delay_module.h"
#include "dimension_expander_module.h"
#include "distortion_module.h"
#include "equalizer_module.h"
#include "frequency_shifter_module.h"
#include "flanger_module.h"
#include "filter_module.h"
#include "limiter_module.h"
#include "mid_side_eq_module.h"
#include "phase_shift_module.h"
#include "phaser_module.h"
#include "reverb_module.h"
#include "spectral_gate_module.h"
#include "spectral_compressor_module.h"
#include "spectral_lock_module.h"
#include "resonator_module.h"
#include "tremolo_pan_module.h"
#include "trance_gate_module.h"
#include "tape_module.h"
#include "defuse_module.h"
#include "suppressor_module.h"
#include "jsfx_effect_modules.h"
#include "synth_strings.h"
#include "utility_module.h"
#include "waveshaper_module.h"

#include <algorithm>

namespace vital {

  namespace {
    // The number the removed Scream effect had: it stays reserved so every
    // later effect keeps its saved number, and a slot that still names it
    // passes its input through. Scream lives on as a filter model.
    class RemovedEffectModule : public SynthModule {
      public:
        RemovedEffectModule() : SynthModule(0, 1) { }
        void processWithInput(const poly_float* input, int num_samples) override {
          SynthModule::process(num_samples);
          utils::copyBuffer(output()->buffer, input, num_samples);
        }
        Processor* clone() const override { VITAL_ASSERT(false); return nullptr; }
    };
  }

  ReorderableEffectChain::ReorderableEffectChain(const Output* beats_per_second, const Output* keytrack,
                                                 std::string prefix,
                                                 std::shared_ptr<ConvolutionIrWorker> convolution_worker,
                                                 const TranceGateClock* trance_gate_clock,
                                                 std::shared_ptr<EffectPreparationWorker> preparation_worker,
                                                 const NoteMonitor* note_monitor) :
      vital::SynthModule(kNumInputs, 1), equalizer_memory_(nullptr),
      beats_per_second_(beats_per_second), keytrack_(keytrack),
      trance_gate_clock_(trance_gate_clock), note_monitor_(note_monitor), prefix_(prefix),
      convolution_worker_(convolution_worker ? std::move(convolution_worker) :
                                              std::make_shared<ConvolutionIrWorker>()),
      preparation_worker_(preparation_worker ? std::move(preparation_worker) : std::make_shared<EffectPreparationWorker>()),
      unused_output_(std::make_shared<Output>()), post_effect_order_(nullptr), last_order_(0.0f) {
    unused_output_->owner = this;
    selected_effects_.fill(-2);
    for (int i = 0; i < constants::kNumEffects; ++i) {
      // Legacy presets are converted to dynamic slots before Atlas FX loads
      // their controls. No fixed-order effects run in the plug-in.
      if (kEffectsOnly) {
        effect_order_[i] = i;
        continue;
      }
      SynthModule* effect_module = createEffectModule(i, prefix_);
      VITAL_ASSERT(effect_module);

      effect_module->shareDependencyScratch(*this);
      addSubmodule(effect_module);
      addProcessor(effect_module);
      effects_on_[i] = createBaseControl(prefix_ + strings::kEffectOrder[i] + "_on");
      effect_order_slots_[i] = createBaseControl(prefix_ + "effect_chain_slot_" + std::to_string(i + 1));
      effects_[i] = effect_module;
      effect_order_[i] = i;
    }

    for (int slot = 0; slot < constants::kMaxEffectSlots; ++slot)
      createSlot(slot, nullptr);

    post_effect_order_ = createBaseControl(prefix_ + "post_effect_order");
    last_order_ = utils::encodeOrderToFloat(effect_order_, constants::kNumReorderableEffects);
  }

  void ReorderableEffectChain::appendSplitterSlot(control_map& added) {
    if (allocated_slots_ >= constants::kEffectSlotCapacity) return;
    createSlot(allocated_slots_, &added);
    ++allocated_slots_;
  }

  void ReorderableEffectChain::createSlot(int slot, control_map* added) {
    const std::string slot_prefix = prefix_ + "fx_slot_" + std::to_string(slot + 1) + "_";
    slot_types_[slot] = createBaseControl(slot_prefix + "type");
    slot_enabled_[slot] = createBaseControl(slot_prefix + "enabled");
    if (added) {
      auto& route = child_routes_[slot - constants::kMaxEffectSlots];
      route.parent = createBaseControl(slot_prefix + "split_parent");
      route.branch = createBaseControl(slot_prefix + "split_branch");
      for (const char* suffix : { "type", "enabled", "split_parent", "split_branch" })
        added->emplace(slot_prefix + suffix, data_->controls.at(slot_prefix + suffix));
    }
    slot_outputs_[slot] = std::make_shared<Output>();
    slot_outputs_[slot]->owner = this;
    if (added) slot_outputs_[slot]->ensureBufferSize(FxSplitter::kMaxSamples);
  }

  // Only instantiate a slot's effect when selected, restored or routed.
  // Its controls then keep their addresses for undo and host automation.
  void ReorderableEffectChain::ensureSlotEffect(int slot, int effect, control_map& added) {
    if (slot < 0 || slot >= allocated_slots_ || effect < 0) return;
    if (constants::splitterBranches(effect)) {
      if (slot >= constants::kMaxEffectSlots || splitter_controls_[slot]) return;
      auto* controls = new FxSplitter::Controls(prefix_ + "fx_slot_" + std::to_string(slot + 1) + "_");
      addSubmodule(controls);
      addProcessor(controls);
      controls->init();
      splitter_controls_[slot] = controls;
      added.merge(controls->getControls());
      return;
    }
    if (effect >= constants::kNumEffects || slot_effects_[slot][effect]) return;
    auto* module = createEffectModule(effect, prefix_ + "fx_slot_" + std::to_string(slot + 1) + "_");
    // Only the selected effect writes the slot's audio buffer.
    module->useOutput(slot_outputs_[slot].get(), 0);
    for (int output = 1; output < module->numOutputs(); ++output)
      module->useOutput(unused_output_.get(), output);
    module->releaseReplacedOutputs();
    module->shareDependencyScratch(*this);
    addSubmodule(module);
    addProcessor(module);
    module->init();
    const int amount = getOversampleAmount();
    module->setSampleRate(getSampleRate() / amount);
    module->enable(false);
    slot_rates_[slot][effect] = getSampleRate() / amount;
    slot_oversamples_[slot][effect] = amount;
    slot_effects_[slot][effect] = module;
    added.merge(module->getControls());
  }

  void ReorderableEffectChain::ensureSelectedSlotEffects(control_map& added) {
    for (int slot = 0; slot < allocated_slots_; ++slot)
      ensureSlotEffect(slot, slotType(slot), added);
  }

  int ReorderableEffectChain::effectForControl(std::string_view suffix) {
    if (suffix.substr(0, 10) == "split_two_") return constants::kTwoBandSplitter;
    if (suffix.substr(0, 12) == "split_three_") return constants::kThreeBandSplitter;
    for (int i = 0; i < constants::kNumEffects; ++i) {
      const auto& id = strings::kEffectOrder[i];
      if (suffix.size() <= id.size() || suffix[id.size()] != '_' || suffix.substr(0, id.size()) != id) continue;
      const std::string prefix = "fx_slot_1_";
      if (PreparedEffectModule::hasControl(i, prefix, [this, i, &prefix] {
            return std::unique_ptr<SynthModule>(createEffectDsp(i, prefix));
          }, suffix)) return i;
    }
    return -1;
  }

  void ReorderableEffectChain::ensureMatchingSlots(int first, int second, control_map& added) {
    if (first < 0 || second < 0 || first >= allocated_slots_ || second >= allocated_slots_) return;
    if (first < constants::kMaxEffectSlots && second < constants::kMaxEffectSlots) {
      if (splitter_controls_[first]) ensureSlotEffect(second, constants::kTwoBandSplitter, added);
      else if (splitter_controls_[second]) ensureSlotEffect(first, constants::kTwoBandSplitter, added);
    }
    // A swap moves the parked settings, routes and IRs along with the active effect.
    for (int effect = 0; effect < constants::kNumEffects; ++effect) {
      if (slot_effects_[first][effect]) ensureSlotEffect(second, effect, added);
      else if (slot_effects_[second][effect]) ensureSlotEffect(first, effect, added);
    }
  }

  SynthModule* ReorderableEffectChain::createEffectModule(int index, const std::string& module_prefix) {
    // A slot keeps the parameters of effects it has used. The worker
    // builds the DSP only while the effect is active.
#if !VITAL_ACCESSIBLE_UI
    if (index == constants::kEq && module_prefix == prefix_)
      return createEffectDsp(index, module_prefix);
#endif
    return new PreparedEffectModule(index, module_prefix, [this, index, module_prefix] {
      return std::unique_ptr<SynthModule>(createEffectDsp(index, module_prefix));
    }, preparation_worker_, convolution_worker_);
  }

  SynthModule* ReorderableEffectChain::createEffectDsp(int index, const std::string& module_prefix) {
    switch(index) {
      case constants::kChorus:
        return new ChorusModule(beats_per_second_, module_prefix);
      case constants::kCompressor:
        return new CompressorModule(module_prefix);
      case constants::kDelay:
        return new DelayModule(beats_per_second_, module_prefix);
      case constants::kDistortion:
        return new DistortionModule(module_prefix);
      case constants::kEq: {
#if VITAL_ACCESSIBLE_UI
        EqualizerModule* eq = new EqualizerModule(module_prefix, false);
#else
        EqualizerModule* eq = new EqualizerModule(module_prefix);
#endif
        if (module_prefix == prefix_ && !VITAL_ACCESSIBLE_UI)
          equalizer_memory_ = eq->getAudioMemory();
        return eq;
      }
      case constants::kFlanger:
        return new FlangerModule(beats_per_second_, module_prefix);
      case constants::kFilterFx:
        return new FilterFxModule(keytrack_, module_prefix);
      case constants::kPhaser:
        return new PhaserModule(beats_per_second_, module_prefix);
      case constants::kReverb:
        return new ReverbModule(module_prefix);
      case constants::kUtility:
        return new UtilityModule(module_prefix);
      case constants::kPhaseShift:
        return new PhaseShiftModule(module_prefix);
      case constants::kLimiter:
        return new LimiterModule(module_prefix);
      case constants::kFrequencyShifter:
        return new FrequencyShifterModule(module_prefix);
      case constants::kDimensionExpander:
        return new DimensionExpanderModule(module_prefix);
      case constants::kWaveShaper:
        return new WaveShaperModule(module_prefix);
      case constants::kConvolutionReverb:
        return new ConvolutionReverbModule(module_prefix, convolution_worker_, false, beats_per_second_);
      case constants::kMidSideEq:
        return new MidSideEqModule(module_prefix);
      case constants::kSpectralGate:
        return new SpectralGateModule(module_prefix);
      case constants::kSuppressor:
        return new SuppressorModule(module_prefix);
      case constants::kDefuse:
        return new DefuseModule(module_prefix);
      case constants::kTape:
        return new TapeModule(module_prefix);
      case constants::kTranceGate:
        return new TranceGateModule(beats_per_second_, trance_gate_clock_, module_prefix);
      case constants::kTremoloPan:
        return new TremoloPanModule(beats_per_second_, module_prefix);
      case constants::kRemovedScream:
        return new RemovedEffectModule();
      case constants::kSpectralLock:
        return new SpectralLockModule(module_prefix);
      case constants::kResonator:
        return new ResonatorModule(beats_per_second_, note_monitor_, module_prefix);
      case constants::kSpectralCompressor:
        return new SpectralCompressorModule(module_prefix);
      case constants::kErosion:
        return new ErosionModule(module_prefix);
      case constants::kFloatyDelay:
        return new FloatyDelayModule(beats_per_second_, module_prefix);
      case constants::kAnalogueChorus:
        return new AnalogueChorusModule(module_prefix);
      case constants::kAnalogueFlanger:
        return new AnalogueFlangerModule(beats_per_second_, module_prefix);
      case constants::kAnalogueEcho:
        return new AnalogueEchoModule(beats_per_second_, module_prefix);
      case constants::kAnalogueRotary:
        return new AnalogueRotaryModule(module_prefix);
      case constants::kAnalogueSpring:
        return new AnalogueSpringModule(module_prefix);
      case constants::kAnalogueWah:
        return new AnalogueWahModule(module_prefix);
      case constants::kSpectralBalance:
        return new SpectralBalanceModule(module_prefix);
      case constants::kGlitchDelay:
        return new GlitchDelayModule(beats_per_second_, trance_gate_clock_, module_prefix);
      case constants::kOpenWurliAmp:
        return new OpenWurliAmpModule(module_prefix);
      case constants::kScannerVibrato:
        return new ScannerVibratoModule(module_prefix);
      case constants::kAnalogueCompressor:
        return new AnalogueCompressorModule(module_prefix);
      case constants::kMaim:
        return new MaimModule(module_prefix);
      case constants::kParticles:
        return new ParticlesModule(note_monitor_, module_prefix);
      case constants::kSaturator:
        return new SaturatorModule(module_prefix);
      case constants::kDynamicTube:
        return new DynamicTubeModule(module_prefix);
      case constants::kOverdrive:
        return new OverdriveModule(module_prefix);
      case constants::kMultibandDynamics:
        return new MultibandDynamicsModule(module_prefix);
      case constants::kDestroy:
        return new DestroyModule(module_prefix);
      default:
        return nullptr;
    }
  }

  void ReorderableEffectChain::init() {
    SynthModule::init();
    // Start unused effects disabled before playback. Their initial resets
    // belong to construction, rather than the first host audio callback.
    for (auto* module : effects_) if (module) module->enable(false);
    selected_effects_.fill(-1);
  }

  void ReorderableEffectChain::setSampleRate(int rate) {
    // Hosts call this with processing stopped. All lightweight controls can
    // update here; expensive DSP receives its new rate on the worker.
    SynthModule::setSampleRate(rate);
    for (auto& slot : slot_rates_) slot.fill(rate);
  }

  int ReorderableEffectChain::slotType(int slot) const {
    return utils::iclamp(static_cast<int>(slot_types_[slot]->value() + 0.5f) - 1,
                         -1, constants::kNumSlotEffects - 1);
  }

  int ReorderableEffectChain::selectedEffect(int slot) const {
    const int type = slotType(slot);
    return type < constants::kNumEffects ? type : -1;
  }

  void ReorderableEffectChain::configureEffect(int slot, int index) {
    auto* module = slot_effects_[slot][index];
    const int rate = getSampleRate() / getOversampleAmount();
    if (slot_rates_[slot][index] != rate) {
      module->setSampleRate(rate);
      slot_rates_[slot][index] = rate;
    }
    if (slot_oversamples_[slot][index] != getOversampleAmount()) {
      module->setOversampleAmount(getOversampleAmount());
      slot_oversamples_[slot][index] = getOversampleAmount();
    }
  }

  void ReorderableEffectChain::setOversampleAmount(int amount) {
    if (!buffers_prepared_) {
      // Reserve the chain's and slots' audio buffers once during graph setup.
      // Each effect's parameter controls reserve theirs when a slot first
      // selects it (reserveSelectedControls).
      SynthModule::setOversampleAmount(amount);
      for (int slot = 0; slot < allocated_slots_; ++slot)
        slot_outputs_[slot]->ensureBufferSize(kMaxBufferSize * amount);
      unused_output_->ensureBufferSize(kMaxBufferSize * amount);
      for (auto& slot : slot_oversamples_) slot.fill(amount);
      for (auto& slot : slot_rates_) slot.fill(getSampleRate() / amount);
      buffers_prepared_ = true;
      return;
    }
    Processor::setOversampleAmount(amount);
    // Inactive effect graphs need no rate changes on the audio thread.
    for (int slot = 0; slot < allocated_slots_; ++slot) {
      const int index = selectedEffect(slot);
      if (index >= 0 && slot_effects_[slot][index] && slot_enabled_[slot]->value()) configureEffect(slot, index);
    }
  }

  void ReorderableEffectChain::process(int num_samples) {
    const poly_float* audio_in = input(kAudio)->source->buffer;
    processWithInput(audio_in, num_samples);
  }

  namespace {
    bool isQuiet(const poly_float* buffer, int num_samples) {
      // For a sounding note the first sample usually answers the question.
      if (num_samples > 0 && std::abs(buffer[0][0]) >= ReorderableEffectChain::kSleepThreshold)
        return false;
      // Independent maxima keep the scan of a quiet block off a single
      // dependency chain. Check every lane, including the last partial group.
      poly_float even = 0.0f, odd = 0.0f;
      int sample = 0;
      for (; sample + 1 < num_samples; sample += 2) {
        even = poly_float::max(even, poly_float::abs(buffer[sample]));
        odd = poly_float::max(odd, poly_float::abs(buffer[sample + 1]));
      }
      poly_float peak = poly_float::max(even, odd);
      if (sample < num_samples) peak = poly_float::max(peak, poly_float::abs(buffer[sample]));
      for (int i = 0; i < poly_float::kSize; ++i) {
        if (!(peak[i] < ReorderableEffectChain::kSleepThreshold))
          return false;
      }
      return true;
    }

    // Effects that can add DC: saturating stages (delay lines clip what
    // they write), codecs, dynamics that ride the gain within a cycle, and
    // the Frequency Shifter, which can move a partial to 0 Hz.
    // The others are linear, were measured without any, or block their own
    // (Saturator, Dynamic Tube, Overdrive, Destroy, and Waveshaper, whose
    // Remove DC can be switched off on purpose).
    bool addsDc(int effect) {
      switch (effect) {
        case constants::kChorus:
        case constants::kCompressor:
        case constants::kDelay:
        case constants::kDistortion:
        case constants::kFilterFx:
        case constants::kFlanger:
        case constants::kPhaser:
        case constants::kReverb:
        case constants::kFrequencyShifter:
        case constants::kLimiter:
        case constants::kDimensionExpander:
        case constants::kErosion:
        case constants::kFloatyDelay:
        case constants::kTape:
        case constants::kAnalogueFlanger:
        case constants::kAnalogueEcho:
        case constants::kAnalogueRotary:
        case constants::kOpenWurliAmp:
        case constants::kAnalogueCompressor:
        case constants::kMaim:
        case constants::kParticles:
        case constants::kMultibandDynamics:
          return true;
        default:
          return false;
      }
    }

    // Takes out the part of `out - in` below 5 Hz, which `added` low-passes:
    // the DC an effect added, while the dry signal passes untouched.
    void removeAddedDc(poly_float& added, const poly_float* in, poly_float* out, int num_samples,
                       mono_float coefficient) {
      poly_float dc = added;
      for (int i = 0; i < num_samples; ++i) {
        dc = utils::mulAdd(dc, out[i] - in[i] - dc, coefficient);
        out[i] -= dc;
      }
      added = dc;
    }

    bool isValidEffectOrder(const int* order) {
      bool seen[constants::kNumEffects] = {};
      for (int i = 0; i < constants::kNumEffects; ++i) {
        if (order[i] < 0 || order[i] >= constants::kNumEffects || seen[order[i]])
          return false;
        seen[order[i]] = true;
      }
      return true;
    }
  }

  PreparedEffectModule* ReorderableEffectChain::filterFx(int slot) {
    SynthModule* module = slot < 0 ? effects_[constants::kFilterFx] : slot_effects_[slot][constants::kFilterFx];
    return static_cast<PreparedEffectModule*>(module);
  }

  void ReorderableEffectChain::setFilterTable(int slot, Wavetable* table) {
    if (auto* filter = filterFx(slot)) filter->setFilterTable(table);
  }

  void ReorderableEffectChain::prepareFilterTable(int slot) {
    if (auto* filter = filterFx(slot)) filter->prepareFilterTable();
  }

  int ReorderableEffectChain::silenceHoldSamples(int slot, int index) const {
    // Delays can be silent between echoes far apart; wait out the longest.
    float seconds = 1.0f;
    switch (index) {
      case constants::kDelay:              // 4 s line
      case constants::kAnalogueEcho:       // three heads, up to 1.2 s each
        seconds = 5.0f;
        break;
      case constants::kGlitchDelay:        // 10 s line
        seconds = 11.0f;
        break;
      case constants::kFloatyDelay:        // 16 s line, played back slower
        seconds = 40.0f;
        break;
      case constants::kConvolutionReverb:  // an impulse response's quiet start
        seconds = 2.0f;
        break;
      case constants::kParticles:          // up to 7.4 s recorded, frozen or fed back
        seconds = 9.0f;
        break;
      default:
        break;
    }
    return static_cast<int>(seconds * getSampleRate()) + 2 * slot_effects_[slot][index]->getLatencySamples();
  }

  int ReorderableEffectChain::getLatencySamples() const {
    static_assert(kMaxLatencySamples >= constants::kMaxEffectSlots * SpectralGateModule::kMaxFftSize);
    static_assert(kMaxLatencySamples >= constants::kMaxEffectSlots * SpectralCompressorModule::kLatencySamples);
    static_assert(kMaxLatencySamples >= constants::kMaxEffectSlots * SuppressorModule::kLatencySamples);
    // Longer paths through splitters grow the initial compensation storage
    // off the audio thread. Each branch has its own fixed delay limit.
    using BranchDelay = FxAlignmentDelay<constants::kMaxSplitterEffects>;
    static_assert(BranchDelay::kCapacity >= constants::kMaxSplitterEffects * SpectralLockModule::kMaxSpectralLatencySamples);
    static_assert(BranchDelay::kCapacity >= constants::kMaxSplitterEffects * MaimModule::kMaxLatencySamples);
    static_assert(BranchDelay::kCapacity >= constants::kMaxSplitterEffects * ParticlesModule::kMaxLatencySamples);
    int latency = 0;
    for (int slot = 0; slot < constants::kMaxEffectSlots; ++slot) {
      if (!slot_enabled_[slot]->value()) continue;
      const int type = slotType(slot);
      if (type >= 0 && type < constants::kNumEffects && slot_effects_[slot][type])
        latency += slot_effects_[slot][type]->getLatencySamples();
      else if (constants::splitterBranches(type) && splitters_[slot])
        latency += splitterLayout(*splitters_[slot]).latency;
    }
    return latency;
  }

  void ReorderableEffectChain::processWithInput(const poly_float* audio_in, int num_samples) {
    const mono_float dc_coefficient = 1.0f - DcBlocker::coefficient(getSampleRate());
    for (int slot = 0; slot < constants::kMaxEffectSlots; ++slot) {
      if (selected_effects_[slot] == -1 && slot_types_[slot]->value() == 0.0f) continue;
      audio_in = processSlot(slot, audio_in, num_samples, dc_coefficient);
      if (splitters_[slot])
        audio_in = processSplitter(slot, slotType(slot), audio_in, num_samples, dc_coefficient);
    }

    VITAL_ASSERT(utils::isFinite(audio_in, num_samples));
    utils::copyBuffer(output()->buffer, audio_in, num_samples);
  }

  const poly_float* ReorderableEffectChain::processSlot(int slot, const poly_float* audio_in, int num_samples,
                                                         float dc_coefficient) {
    VITAL_ASSERT(utils::isFinite(audio_in, num_samples));

    int index = selectedEffect(slot);
    if (index >= 0 && !slot_effects_[slot][index]) {
      preparation_worker_->requestControlReservation();
      index = -1;
    }
    const bool on = index >= 0 && slot_enabled_[slot]->value();
    const int previous = selected_effects_[slot];
    if (previous == -2) {
      for (int effect = 0; effect < constants::kNumEffects; ++effect) {
        if (effect != index && slot_effects_[slot][effect] && slot_effects_[slot][effect]->enabled())
          slot_effects_[slot][effect]->enable(false);
      }
    }
    else if (previous >= 0 && previous != index && slot_effects_[slot][previous]->enabled())
      slot_effects_[slot][previous]->enable(false);
    selected_effects_[slot] = index;
    if (previous != index) {
      wakeSlot(slot);
      added_dc_[slot] = 0.0f;
    }
    if (!on) {
      wakeSlot(slot);
      added_dc_[slot] = 0.0f;
      if (index >= 0 && slot_effects_[slot][index]->enabled())
        slot_effects_[slot][index]->enable(false);
      return audio_in;
    }

    configureEffect(slot, index);
    bool enabled = slot_effects_[slot][index]->enabled();
    if (on != enabled)
      slot_effects_[slot][index]->enable(on);

    // Effects run whether or not anything plays, so a chain left on costs
    // CPU in silence. Once a slot's input and output have stayed below
    // -120 dB for longer than anything it holds can take to come out
    // (silenceHoldSamples), it passes its silent input through instead.
    const bool input_quiet = isQuiet(audio_in, num_samples);
    if (!input_quiet)
      wakeSlot(slot);
    else if (asleep_[slot]) {
      probe_samples_[slot] += num_samples;
      if (probe_samples_[slot] < kSleepProbeSeconds * getSampleRate())
        return audio_in;
      probe_samples_[slot] = 0;
    }

    slot_effects_[slot][index]->processWithInput(audio_in, num_samples);
    poly_float* effect_out = slot_effects_[slot][index]->output(0)->buffer;
    if (addsDc(index))
      removeAddedDc(added_dc_[slot], audio_in, effect_out, num_samples, dc_coefficient);
    audio_in = effect_out;

    if (input_quiet && isQuiet(audio_in, num_samples)) {
      const int hold = silenceHoldSamples(slot, index);
      quiet_samples_[slot] = std::min(quiet_samples_[slot] + num_samples, hold);
      asleep_[slot] = quiet_samples_[slot] >= hold;
      if (asleep_[slot])
        added_dc_[slot] = 0.0f;
    }
    else
      wakeSlot(slot);
    return audio_in;
  }

  FxSplitter::Layout ReorderableEffectChain::splitterLayout(const FxSplitter& splitter) const {
    FxSplitter::Layout layout;
    for (int i = 0; i < splitter.count; ++i) {
      const auto [slot, branch] = splitter.children[i];
      const int index = selectedEffect(slot);
      if (index < 0 || !slot_effects_[slot][index] || !slot_enabled_[slot]->value()) continue;
      layout.active[branch] = true;
      layout.delays[branch] += slot_effects_[slot][index]->getLatencySamples();
      layout.latency = std::max(layout.latency, layout.delays[branch]);
    }
    return layout;
  }

  const poly_float* ReorderableEffectChain::processSplitter(int slot, int type, const poly_float* input,
                                                             int samples, float dc_coefficient) {
    auto& splitter = *splitters_[slot];
    if (!constants::splitterBranches(type)) return input;
    const auto layout = slot_enabled_[slot]->value() ? splitterLayout(splitter) : FxSplitter::Layout{};
    if (!(layout.active[0] || layout.active[1] || layout.active[2])) {
      if (splitter.last_type >= 0) {
        for (int i = 0; i < splitter.count; ++i) {
          const int child = splitter.children[i].slot;
          const int index = selected_effects_[child];
          if (index >= 0) slot_effects_[child][index]->enable(false);
          selected_effects_[child] = -1;
        }
        splitter.reset();
      }
      return input;
    }

    auto& controls = *splitter_controls_[slot];
    // Run the control-rate modulation sums before reading the crossovers.
    if (type != constants::kMidSideSplitter) controls.process(1);
    splitter.split(input, samples, type, controls, getSampleRate());
    for (int b = 0; b < constants::splitterBranches(type); ++b)
      splitter.processed[b] = splitter.bands[b];
    for (int i = 0; i < splitter.count; ++i) {
      const auto& child = splitter.children[i];
      auto& signal = splitter.processed[child.branch];
      signal = processSlot(child.slot, signal, samples, dc_coefficient);
    }
    auto* out = slot_outputs_[slot]->buffer;
    splitter.merge(out, samples, type, controls, layout);
    return out;
  }

  void ReorderableEffectChain::collectConvolutionModules(
      std::vector<std::pair<std::string, ConvolutionReverbModule*>>& modules) {
    auto* legacy = static_cast<PreparedEffectModule*>(effects_[constants::kConvolutionReverb]);
    if (legacy && legacy->convolutionState())
      modules.emplace_back(prefix_, legacy->convolutionState());

    for (int slot = 0; slot < allocated_slots_; ++slot) {
      auto* shell = static_cast<PreparedEffectModule*>(slot_effects_[slot][constants::kConvolutionReverb]);
      auto* module = shell ? shell->convolutionState() : nullptr;
      if (module)
        modules.emplace_back(prefix_ + "fx_slot_" + std::to_string(slot + 1) + "_", module);
    }
  }

  void ReorderableEffectChain::stopPreparation() {
    for (auto* module : effects_)
      if (auto* prepared = dynamic_cast<PreparedEffectModule*>(module)) prepared->stopPreparation();
    for (int slot = 0; slot < allocated_slots_; ++slot)
      for (auto* module : slot_effects_[slot])
        if (auto* prepared = dynamic_cast<PreparedEffectModule*>(module)) prepared->stopPreparation();
  }

  ReorderableEffectChain::~ReorderableEffectChain() { stopPreparation(); }

  void ReorderableEffectChain::reserveSelectedControls() {
    // Membership changes only while processing is stopped. Keep the audio
    // callback proportional to the effects in each splitter.
    for (auto& splitter : splitters_) if (splitter) splitter->count = 0;
    for (int child = constants::kMaxEffectSlots; child < allocated_slots_; ++child) {
      if (selectedEffect(child) < 0) continue;
      const auto& controls = child_routes_[child - constants::kMaxEffectSlots];
      const int parent = int(controls.parent->value()) - 1;
      const int branch = int(controls.branch->value());
      if (parent < 0 || parent >= constants::kMaxEffectSlots || !splitter_controls_[parent] || branch < 0 ||
          branch >= constants::splitterBranches(slotType(parent))) continue;
      auto& splitter = splitters_[parent];
      if (!splitter) splitter = std::make_shared<FxSplitter>();
      if (splitter->count < constants::kMaxSplitterEffects)
        splitter->children[splitter->count++] = { child, branch };
    }
    for (auto& splitter : splitters_) if (splitter && !splitter->count) splitter.reset();
    for (int slot = 0; slot < allocated_slots_; ++slot) {
      const int index = selectedEffect(slot);
      if (index < 0) continue;
      if (auto* prepared = dynamic_cast<PreparedEffectModule*>(slot_effects_[slot][index]))
        prepared->reserveControls();
    }
  }

  void ReorderableEffectChain::parkUnselectedEffects() {
    auto park = [](SynthModule* module) {
      if (auto* prepared = dynamic_cast<PreparedEffectModule*>(module))
        if (prepared->controlsReserved() || prepared->hasWiring()) prepared->park();
    };
    for (auto* module : effects_)
      park(module);
    for (int slot = 0; slot < allocated_slots_; ++slot) {
      const int index = selectedEffect(slot);
      for (int effect = 0; effect < constants::kNumEffects; ++effect)
        if (effect != index) park(slot_effects_[slot][effect]);
    }
  }

  bool ReorderableEffectChain::wireModulationDestination(const std::string& name) {
    if (name.compare(0, prefix_.size(), prefix_) != 0)
      return false;
    auto wire = [&name](SynthModule* module) {
      auto* prepared = dynamic_cast<PreparedEffectModule*>(module);
      return prepared != nullptr && prepared->wireModulationDestination(name);
    };
    const std::string slots = prefix_ + "fx_slot_";
    if (name.compare(0, slots.size(), slots) == 0) {
      for (int slot = 0; slot < allocated_slots_; ++slot) {
        const std::string slot_prefix = slots + std::to_string(slot + 1) + "_";
        if (name.compare(0, slot_prefix.size(), slot_prefix) != 0)
          continue;
        for (auto* module : slot_effects_[slot])
          if (wire(module)) return true;
        return false;
      }
      return false;
    }
    for (auto* module : effects_)
      if (wire(module)) return true;
    return false;
  }

  void ReorderableEffectChain::prepareSelectedEffects() {
    reserveSelectedControls();
    for (int slot = 0; slot < allocated_slots_; ++slot) {
      const int index = selectedEffect(slot);
      if (index < 0 || !slot_effects_[slot][index] || !slot_enabled_[slot]->value()) continue;
      configureEffect(slot, index);
      auto* module = slot_effects_[slot][index];
      if (!module->enabled()) module->enable(true);
      if (auto* prepared = dynamic_cast<PreparedEffectModule*>(module))
        prepared->prepareForPlayback();
    }
  }

  void ReorderableEffectChain::hardReset() {
    for (int slot = 0; slot < allocated_slots_; ++slot)
      wakeSlot(slot);
    added_dc_.fill(0.0f);
    for (auto& splitter : splitters_) if (splitter) splitter->reset();
    if (kEffectsOnly && RealtimeEffectScope::active()) {
      // Bypassing Atlas FX only needs to clear the slots that just ran.
      for (int slot = 0; slot < allocated_slots_; ++slot) {
        const int index = selected_effects_[slot];
        if (index >= 0) slot_effects_[slot][index]->hardReset();
      }
      return;
    }
    for (int i = 0; i < constants::kNumEffects; ++i)
      if (effects_[i]) effects_[i]->hardReset();
    for (int slot = 0; slot < allocated_slots_; ++slot)
      for (int effect = 0; effect < constants::kNumEffects; ++effect)
        if (auto* module = slot_effects_[slot][effect]) module->hardReset();
  }

  void ReorderableEffectChain::enable(bool on) {
    if (on != enabled()) {
      SynthModule::enable(on);
      selected_effects_.fill(-2);
      for (int slot = 0; slot < allocated_slots_; ++slot)
        wakeSlot(slot);
    }
  }

  void ReorderableEffectChain::correctToTime(double seconds) {
    // Read the pending selection, not the last processed one: this runs before
    // processWithInput and must synchronize an effect on its first active block.
    for (int slot = 0; slot < allocated_slots_; ++slot) {
      const int index = selectedEffect(slot);
      if (index >= 0 && slot_effects_[slot][index] && slot_enabled_[slot]->value()) {
        configureEffect(slot, index);
        slot_effects_[slot][index]->correctToTime(seconds);
      }
    }
  }
} // namespace vital
