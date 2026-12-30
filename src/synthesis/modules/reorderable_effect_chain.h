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

#pragma once

#include "synth_module.h"

#include "synth_constants.h"
#ifdef ATLAS_FX_PLUGIN
#include "fx_splitter.h"
#endif

#include <memory>
#include <array>
#include <utility>
#include <string_view>
#include <vector>

namespace vital {
  class Wavetable;
  class PreparedEffectModule;

  class TranceGateClock;
  class NoteMonitor;
  class StereoMemory;
  class ConvolutionReverbModule;
  class ConvolutionIrWorker;
  class EffectPreparationWorker;

  class ReorderableEffectChain : public SynthModule {
    public:
      enum {
        kAudio,
        kOrder,
        kNumInputs
      };

      ReorderableEffectChain(const Output* beats_per_second, const Output* keytrack,
                             std::string prefix = "",
                             std::shared_ptr<ConvolutionIrWorker> convolution_worker = nullptr,
                             const TranceGateClock* trance_gate_clock = nullptr,
                             std::shared_ptr<EffectPreparationWorker> preparation_worker = nullptr,
                             const NoteMonitor* note_monitor = nullptr);

      virtual void process(int num_samples) override;
      void init() override;
      virtual void hardReset() override;
      void enable(bool on) override;
      virtual void processWithInput(const poly_float* audio_in, int num_samples) override;
      virtual Processor* clone() const override { return new ReorderableEffectChain(*this); }

      virtual void correctToTime(double seconds) override;
      // Silent for longer than this, a slot sleeps (see processWithInput).
      static constexpr mono_float kSleepThreshold = 1.0e-6f;  // -120 dB
      static constexpr mono_float kSleepProbeSeconds = 0.25f;
      bool isSlotAsleep(int slot) const { return asleep_[slot]; }
      int silenceHoldSamples(int slot, int index) const;
      void wakeSlot(int slot) { asleep_[slot] = false; quiet_samples_[slot] = 0; probe_samples_[slot] = 0; }

      int numSlots() const { return allocated_slots_; }
      int getLatencySamples() const override;
#ifdef ATLAS_FX_PLUGIN
      // Append a child slot with processing stopped. Existing control addresses stay valid.
      void appendSplitterSlot(control_map& added);
#endif
      void ensureSlotEffect(int slot, int effect, control_map& added);
      void ensureSelectedSlotEffects(control_map& added);
      int effectForControl(std::string_view suffix);
      void ensureMatchingSlots(int first, int second, control_map& added);
#ifdef ATLAS_FX_PLUGIN
      void setCrossovers(int slot, Output* two, Output* low, Output* high) {
        auto& controls = splitter_controls_[slot];
        controls.two = two;
        controls.low = low;
        controls.high = high;
      }
#endif
      // Largest supported spectral FFT, in each of the twenty serial slots.
      static constexpr int kMaxLatencySamples = constants::kMaxEffectSlots * 8192;

      SynthModule* getEffect(constants::Effect effect) { return effects_[effect]; }
      // Filter Table: the wavetable the Filter FX in `slot` reads (-1: the
      // fixed-order Filter FX), and its buffer allocation (message thread, before
      // the model is first used).
      void setFilterTable(int slot, Wavetable* table);
      void prepareFilterTable(int slot);
      PreparedEffectModule* filterFx(int slot);
      const StereoMemory* getEqualizerMemory() { return equalizer_memory_; }

      void collectConvolutionModules(std::vector<std::pair<std::string, ConvolutionReverbModule*>>& modules);

      ~ReorderableEffectChain() override;
      void stopPreparation();
      void prepareSelectedEffects();
      // Makes every slot's selected effect live, enabled or not: its modulation
      // wiring and its controls' buffers. Allocates: processing stopped or the
      // callback lock held.
      void reserveSelectedControls();
      // Parks every effect its slot does not select (and the never-processed
      // fixed-order set), keeping only the wiring routes reach. Message
      // thread, with processing stopped or the callback lock held.
      void parkUnselectedEffects();
      // Wires a parked effect's modulated parameter so a route can reach it.
      // False when `name` is not a modulated parameter of this chain's effects.
      bool wireModulationDestination(const std::string& name);
      void setSampleRate(int rate) override;
      void setOversampleAmount(int amount) override;

    protected:
      int allocated_slots_ = constants::kMaxEffectSlots;
      void createSlot(int slot, control_map* added);
      int slotType(int slot) const;
      int selectedEffect(int slot) const;
      const poly_float* processSlot(int slot, const poly_float* input, int samples, float dc_coefficient);
#ifdef ATLAS_FX_PLUGIN
      FxSplitter::Layout splitterLayout(const FxSplitter& splitter) const;
      const poly_float* processSplitter(int slot, int type, const poly_float* input, int samples, float dc_coefficient);
      FxSplitter::Controls splitter_controls_[constants::kEffectSlotCapacity];
      std::shared_ptr<FxSplitter> splitters_[constants::kMaxEffectSlots];
#endif
      void configureEffect(int slot, int index);
      SynthModule* createEffectDsp(int index, const std::string& module_prefix);
      SynthModule* createEffectModule(int index, const std::string& module_prefix);

      const StereoMemory* equalizer_memory_;
      const Output* beats_per_second_;
      const Output* keytrack_;
      const TranceGateClock* trance_gate_clock_;
      const NoteMonitor* note_monitor_;
      std::string prefix_;
      std::shared_ptr<ConvolutionIrWorker> convolution_worker_;
      std::shared_ptr<EffectPreparationWorker> preparation_worker_;
      SynthModule* effects_[constants::kNumEffects] {};
      Value* effects_on_[constants::kNumEffects];
      Value* effect_order_slots_[constants::kNumEffects];
      SynthModule* slot_effects_[constants::kEffectSlotCapacity][constants::kNumEffects] {};
      Value* slot_types_[constants::kEffectSlotCapacity];
      Value* slot_enabled_[constants::kEffectSlotCapacity];
      std::array<std::shared_ptr<Output>, constants::kEffectSlotCapacity> slot_outputs_;
      std::shared_ptr<Output> unused_output_;
      // -2 requires a full reconciliation (initial use or recursive enable).
      std::array<int, constants::kEffectSlotCapacity> selected_effects_;
      std::array<std::array<int, constants::kNumEffects>, constants::kEffectSlotCapacity> slot_rates_ {}, slot_oversamples_ {};
      bool buffers_prepared_ = false;
      // A slot whose input and output have stayed silent for its hold time
      // sleeps: its input passes through and the effect only runs a block now
      // and then, to notice it making sound again (a noise control turned up).
      std::array<int, constants::kEffectSlotCapacity> quiet_samples_ {};
      std::array<int, constants::kEffectSlotCapacity> probe_samples_ {};
      std::array<bool, constants::kEffectSlotCapacity> asleep_ {};
      // What each slot's effect added below 5 Hz, taken back out of its output.
      std::array<poly_float, constants::kEffectSlotCapacity> added_dc_ {};
      Value* post_effect_order_;
      int effect_order_[constants::kNumEffects];
      float last_order_;

      JUCE_LEAK_DETECTOR(ReorderableEffectChain)
  };
} // namespace vital
