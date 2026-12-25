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

#include "futils.h"
#include "processor.h"
#include "utils.h"

#include <array>

namespace vital {

  class Operator : public Processor {
    public:
      Operator(int num_inputs, int num_outputs, bool control_rate = false) :
          Processor(num_inputs, num_outputs, control_rate) {
        externally_enabled_ = true;
        Processor::enable(false);
      }

      force_inline bool hasEnoughInputs() {
        return connectedInputs() > 0;
      }

      void setEnabled() {
        bool will_enable = hasEnoughInputs() && externally_enabled_;
        Processor::enable(will_enable);
        if (!will_enable) {
          for (int i = 0; i < numOutputs(); ++i)
            output(i)->clearBuffer();
          process(1);
        }
      }

      void numInputsChanged() override {
        Processor::numInputsChanged();
        setEnabled();
      }

      void enable(bool enable) override {
        externally_enabled_ = enable;
        setEnabled();
      }

      virtual bool hasState() const override { return false; }

    private:
      Operator() : Processor(0, 0), externally_enabled_(false) { }
      bool externally_enabled_;

      JUCE_LEAK_DETECTOR(Operator)
  };

  class Clamp : public Operator {
    public:
      Clamp(mono_float min = -1, mono_float max = 1) : Operator(1, 1),
                                                       min_(min), max_(max) { }

      virtual Processor* clone() const override { return new Clamp(*this); }

      void process(int num_samples) override;

    private:
      mono_float min_, max_;

      JUCE_LEAK_DETECTOR(Clamp)
  };

  class Negate : public Operator {
    public:
      Negate() : Operator(1, 1) { }

      virtual Processor* clone() const override { return new Negate(*this); }

      void process(int num_samples) override;

    private:
      JUCE_LEAK_DETECTOR(Negate)
  };

  class Inverse : public Operator {
    public:
      Inverse() : Operator(1, 1) { }

      void process(int num_samples) override;

      virtual Processor* clone() const override { return new Inverse(*this); }

    private:
      JUCE_LEAK_DETECTOR(Inverse)
  };

  class LinearScale : public Operator {
    public:
      LinearScale(mono_float scale = 1.0f) : Operator(1, 1), scale_(scale) { }
      virtual Processor* clone() const override {
        return new LinearScale(*this);
      }

      void process(int num_samples) override;

    private:
      mono_float scale_;

      JUCE_LEAK_DETECTOR(LinearScale)
  };

  class Square : public Operator {
    public:
      Square() : Operator(1, 1) { }
      virtual Processor* clone() const override { return new Square(*this); }

      void process(int num_samples) override;

    private:
      JUCE_LEAK_DETECTOR(Square)
  };

  // Converts an audio-rate parameter in exponent space to its linear value.
  // This is the sample-rate counterpart of cr::ExponentialScale and is used
  // where a smoothed controller modulates an exponential parameter such as
  // free-running LFO frequency.
  class ExponentialScale : public Operator {
    public:
      ExponentialScale(mono_float min, mono_float max, mono_float scale = 1.0f) :
          Operator(1, 1), min_(min), max_(max), scale_(scale) { }

      virtual Processor* clone() const override { return new ExponentialScale(*this); }

      void process(int num_samples) override;

    private:
      mono_float min_;
      mono_float max_;
      mono_float scale_;

      JUCE_LEAK_DETECTOR(ExponentialScale)
  };

  class Add : public Operator {
    public:
      Add() : Operator(2, 1) { }

      virtual Processor* clone() const override { return new Add(*this); }

      void process(int num_samples) override;

    private:
      JUCE_LEAK_DETECTOR(Add)
  };

  class VariableAdd : public Operator {
    public:
      VariableAdd(int num_inputs = 0) : Operator(num_inputs, 1) { }

      virtual Processor* clone() const override {
        return new VariableAdd(*this);
      }

      void process(int num_samples) override;

    private:
      JUCE_LEAK_DETECTOR(VariableAdd)
  };

  class ModulationSum : public Operator {
    public:
      enum {
        kReset,
        kNumStaticInputs
      };

      ModulationSum(int num_inputs = 0) : Operator(num_inputs + kNumStaticInputs, 1) {
        setPluggingStart(kNumStaticInputs);
      }

      virtual Processor* clone() const override {
        return new ModulationSum(*this);
      }

      void process(int num_samples) override;

      virtual bool hasState() const override { return true; }

    private:
      poly_float control_value_;

      JUCE_LEAK_DETECTOR(ModulationSum)
  };

  class Subtract : public Operator {
    public:
      Subtract() : Operator(2, 1) { }

      virtual Processor* clone() const override { return new Subtract(*this); }

      void process(int num_samples) override;

    private:
      JUCE_LEAK_DETECTOR(Subtract)
  };

  class Multiply : public Operator {
    public:
      Multiply() : Operator(2, 1) { }

      virtual ~Multiply() { }

      virtual Processor* clone() const override { return new Multiply(*this); }

      void process(int num_samples) override;

    private:
      JUCE_LEAK_DETECTOR(Multiply)
  };

  // Rounds the corners of the amplitude envelope over about a millisecond.
  // Where a release starts or a retrigger rises, the gain bends at once, and on
  // a wave a filter has smoothed, that bend clicks. Two one-pole stages of
  // kTime each. A voice starting from silence (kReset) follows its envelope
  // exactly until the envelope first falls, so its attack is unchanged.
  class AmplitudeSmoother : public Operator {
    public:
      enum {
        kAudioRate,
        kReset,
        kNumInputs
      };

      static constexpr mono_float kTime = 0.0005f;

      AmplitudeSmoother() : Operator(kNumInputs, 1), first_(0.0f), second_(0.0f), previous_(0.0f),
                            following_(0), coefficient_rate_(0), coefficient_(1.0f) { }

      virtual Processor* clone() const override { return new AmplitudeSmoother(*this); }

      bool hasState() const override { return true; }

      void process(int num_samples) override;

    private:
      poly_float first_;
      poly_float second_;
      poly_float previous_;
      poly_mask following_;
      int coefficient_rate_;
      mono_float coefficient_;

      JUCE_LEAK_DETECTOR(AmplitudeSmoother)
  };

  class SmoothMultiply : public Operator {
    public:
      enum {
        kAudioRate,
        kControlRate,
        kReset,
        kNumInputs
      };

      SmoothMultiply() : Operator(kNumInputs, 1), multiply_(0.0f) { }

      virtual ~SmoothMultiply() { }

      virtual Processor* clone() const override { return new SmoothMultiply(*this); }

      bool hasState() const override { return true; }

      virtual void process(int num_samples) override;

    protected:
      void processMultiply(int num_samples, poly_float multiply);

      poly_float multiply_;

    private:
      JUCE_LEAK_DETECTOR(SmoothMultiply)
  };

  // Turns a stepped control-rate source (for example a 7-bit MIDI CC) into a
  // normal audio-rate modulation source. Keeping this in the voice graph means
  // every voice owns its smoothing state and downstream modulation processors
  // can use their regular, well-tested audio-rate path.
  class SmoothControlSource : public Operator {
    public:
      enum {
        kTarget,
        kReset,
        kNumInputs
      };

      explicit SmoothControlSource(mono_float cutoff = 20.0f) :
          Operator(kNumInputs, 1), cutoff_(cutoff), current_value_(0.0f), initialized_(false) { }

      virtual Processor* clone() const override { return new SmoothControlSource(*this); }
      bool hasState() const override { return true; }
      void process(int num_samples) override;
      void hardReset() override {
        current_value_ = 0.0f;
        initialized_ = false;
      }

    private:
      mono_float cutoff_;
      poly_float current_value_;
      bool initialized_;

      JUCE_LEAK_DETECTOR(SmoothControlSource)
  };

  class SmoothVolume : public SmoothMultiply {
    public:
      static constexpr int kDb = kControlRate;
      static constexpr mono_float kMinDb = -80.0f;
      static constexpr mono_float kDefaultMaxDb = 12.2f;

      SmoothVolume(mono_float max_db = kDefaultMaxDb) : SmoothMultiply(), max_db_(max_db) { }
      virtual ~SmoothVolume() { }

      virtual Processor* clone() const override { return new SmoothVolume(*this); }

      void process(int num_samples) override;

    private:
      mono_float max_db_;

      JUCE_LEAK_DETECTOR(SmoothVolume)
  };

  class Interpolate : public Operator {
    public:
      enum {
        kFrom,
        kTo,
        kFractional,
        kReset,
        kNumInputs
      };

      Interpolate() : Operator(kNumInputs, 1) { }

      virtual Processor* clone() const override {
        return new Interpolate(*this);
      }

      void process(int num_samples) override;

    private:
      poly_float fraction_;

      JUCE_LEAK_DETECTOR(Interpolate)
  };

  class BilinearInterpolate : public Operator {
    public:
      enum {
        kTopLeft,
        kTopRight,
        kBottomLeft,
        kBottomRight,
        kXPosition,
        kYPosition,
        kNumInputs
      };

      static const int kPositionStart = kTopLeft;

      BilinearInterpolate() : Operator(kNumInputs, 1) { }

      virtual Processor* clone() const override {
        return new BilinearInterpolate(*this);
      }

      void process(int num_samples) override;

    private:
      JUCE_LEAK_DETECTOR(BilinearInterpolate)
  };

  class SampleAndHoldBuffer : public Operator {
    public:
      SampleAndHoldBuffer() : Operator(1, 1) { }

      virtual Processor* clone() const override {
        return new SampleAndHoldBuffer(*this);
      }

      void process(int num_samples) override;

    private:
      JUCE_LEAK_DETECTOR(SampleAndHoldBuffer)
  };

  class StereoEncoder : public Operator {
    public:
      enum {
        kAudio,
        kEncodingValue,
        kMode,
        kNumInputs
      };

      enum {
        kSpread,
        kRotate,
        kNumStereoModes
      };

      StereoEncoder(bool decoding = false) : Operator(kNumInputs, 1), cos_mult_(0.0f), sin_mult_(0.0f) {
        decoding_mult_ = 1.0f;
        if (decoding)
          decoding_mult_ = -1.0f;
      }

      virtual Processor* clone() const override {
        return new StereoEncoder(*this);
      }

      void process(int num_samples) override;
      void processRotate(int num_samples);
      void processCenter(int num_samples);

      bool hasState() const override { return true; }

    protected:
      poly_float cos_mult_;
      poly_float sin_mult_;
      mono_float decoding_mult_;

    private:
      JUCE_LEAK_DETECTOR(StereoEncoder)
  };

  class TempoChooser : public Operator {
    public:
      enum {
        kFrequencyMode,
        kTempoMode,
        kDottedMode,
        kTripletMode,
        kKeytrack,
        kHertzMode,   // kFrequencyMode, which an LFO reads in Hz
        kNumSyncModes
      };

      enum {
        kFrequency,
        kTempoIndex,
        kBeatsPerSecond,
        kSync,
        kMidi,
        kKeytrackTranspose,
        kKeytrackTune,
        kNumInputs
      };

      explicit TempoChooser(bool audio_rate = false) : Operator(kNumInputs, 1, !audio_rate) { }

      virtual Processor* clone() const override {
        return new TempoChooser(*this);
      }

      void process(int num_samples) override;

    private:
      JUCE_LEAK_DETECTOR(TempoChooser)
  };

  namespace cr {

    class Clamp : public Operator {
      public:
        Clamp(mono_float min = -1, mono_float max = 1) : Operator(1, 1, true), min_(min), max_(max) { }

        virtual Processor* clone() const override { return new Clamp(*this); }

        void process(int num_samples) override {
          output()->buffer[0] = utils::clamp(input()->at(0), min_, max_);
        }

      private:
        mono_float min_, max_;
        JUCE_LEAK_DETECTOR(Clamp)
    };

    class LowerBound : public Operator {
      public:
        LowerBound(mono_float min = 0.0f) : Operator(1, 1, true), min_(min) { }

        virtual Processor* clone() const override { return new LowerBound(*this); }

        void process(int num_samples) override {
          output()->buffer[0] = utils::max(input()->at(0), min_);
        }
        
      private:
        mono_float min_;

        JUCE_LEAK_DETECTOR(LowerBound)
    };

    class UpperBound : public Operator {
      public:
        UpperBound(mono_float max = 0.0f) : Operator(1, 1, true), max_(max) { }

        virtual Processor* clone() const override { return new UpperBound(*this); }

        void process(int num_samples) override {
          output()->buffer[0] = utils::min(input()->at(0), max_);
        }
        
      private:
        mono_float max_;

        JUCE_LEAK_DETECTOR(UpperBound)
    };

    class Add : public Operator {
      public:
        Add() : Operator(2, 1, true) {
        }

        virtual Processor* clone() const override { return new Add(*this); }

        void process(int num_samples) override {
          output()->buffer[0] = input(0)->at(0) + input(1)->at(0);
        }

      private:
        JUCE_LEAK_DETECTOR(Add)
    };

    class Multiply : public Operator {
      public:
        Multiply() : Operator(2, 1, true) {
        }

        virtual ~Multiply() { }

        virtual Processor* clone() const override { return new Multiply(*this); }

        void process(int num_samples) override {
          output()->buffer[0] = input(0)->at(0) * input(1)->at(0);
        }

      private:
        JUCE_LEAK_DETECTOR(Multiply)
    };

    class Interpolate : public Operator {
      public:
        enum {
          kFrom,
          kTo,
          kFractional,
          kNumInputs
        };

        Interpolate() : Operator(kNumInputs, 1, true) { }

        virtual Processor* clone() const override {
          return new Interpolate(*this);
        }

        void process(int num_samples) override {
          poly_float from = input(kFrom)->at(0);
          poly_float to = input(kTo)->at(0);
          poly_float fraction = input(kFractional)->at(0);
          output()->buffer[0] = utils::interpolate(from, to, fraction);
        }

      private:
        JUCE_LEAK_DETECTOR(Interpolate)
    };

    class Square : public Operator {
      public:
        Square() : Operator(1, 1, true) { }
        virtual Processor* clone() const override { return new Square(*this); }

        void process(int num_samples) override {
          poly_float value = utils::max(input()->at(0), 0.0f);
          output()->buffer[0] = value * value;
        }

      private:
        JUCE_LEAK_DETECTOR(Square)
    };

    class Cube : public Operator {
      public:
        Cube() : Operator(1, 1, true) { }
        virtual Processor* clone() const override { return new Cube(*this); }

        void process(int num_samples) override {
          poly_float value = utils::max(input()->at(0), 0.0f);
          output()->buffer[0] = value * value * value;
        }

      private:
        JUCE_LEAK_DETECTOR(Cube)
    };

    class Quart : public Operator {
      public:
        Quart() : Operator(1, 1, true) { }
        virtual Processor* clone() const override { return new Quart(*this); }

        void process(int num_samples) override {
          poly_float value = utils::max(input()->at(0), 0.0f);
          value *= value;
          output()->buffer[0] = value * value;
        }

      private:
        JUCE_LEAK_DETECTOR(Quart)
    };

    class Quadratic : public Operator {
      public:
        Quadratic(mono_float offset) : Operator(1, 1, true), offset_(offset) { }
        virtual Processor* clone() const override { return new Quadratic(*this); }

        void process(int num_samples) override {
          poly_float value = utils::max(input()->at(0), 0.0f);
          output()->buffer[0] = value * value + offset_;
        }

      private:
        mono_float offset_;

        JUCE_LEAK_DETECTOR(Quadratic)
    };

    class Cubic : public Operator {
      public:
        Cubic(mono_float offset) : Operator(1, 1, true), offset_(offset) { }
        virtual Processor* clone() const override { return new Cubic(*this); }

        void process(int num_samples) override {
          poly_float value = utils::max(input()->at(0), 0.0f);
          output()->buffer[0] = value * value * value + offset_;
        }

      private:
        mono_float offset_;

        JUCE_LEAK_DETECTOR(Cubic)
    };

    class Quartic : public Operator {
      public:
        Quartic(mono_float offset) : Operator(1, 1, true), offset_(offset) { }
        virtual Processor* clone() const override { return new Quartic(*this); }

        void process(int num_samples) override {
          poly_float value = utils::max(input()->at(0), 0.0f);
          value *= value;
          output()->buffer[0] = value * value + offset_;
        }

      private:
        mono_float offset_;

        JUCE_LEAK_DETECTOR(Quartic)
    };

    class Root : public Operator {
      public:
        Root(mono_float offset) : Operator(1, 1, true), offset_(offset) { }
        virtual Processor* clone() const override { return new Root(*this); }

        void process(int num_samples) override {
          poly_float value = utils::max(input()->at(0), 0.0f);
          output()->buffer[0] = utils::sqrt(value) + offset_;
        }
        
      private:
        mono_float offset_;

        JUCE_LEAK_DETECTOR(Root)
    };

    class ExponentialScale : public Operator {
      public:
        ExponentialScale(mono_float min, mono_float max, mono_float scale = 1, mono_float offset = 0.0f) :
            Operator(1, 1, true), min_(min), max_(max), scale_(scale), offset_(offset) { }

        virtual Processor* clone() const override {
          return new ExponentialScale(*this);
        }

        void process(int num_samples) override {
          output()->buffer[0] = futils::pow(scale_, utils::clamp(input()->at(0), min_, max_));
        }

      private:
        mono_float min_;
        mono_float max_;
        mono_float scale_;
        mono_float offset_;

        JUCE_LEAK_DETECTOR(ExponentialScale)
    };

    class VariableAdd : public Operator {
      public:
        VariableAdd(int num_inputs = 0) : Operator(num_inputs, 1, true) {
        }

        virtual Processor* clone() const override {
          return new VariableAdd(*this);
        }

        void process(int num_samples) override {
          int num_inputs = static_cast<int>(inputs_->size());
          poly_float value = 0.0;

          for (int in = 0; in < num_inputs; ++in)
            value += input(in)->at(0);

          output()->buffer[0] = value;
        }

      private:
        JUCE_LEAK_DETECTOR(VariableAdd)
    };

    class FrequencyToPhase : public Operator {
      public:
        FrequencyToPhase() : Operator(1, 1, true) { }

        virtual Processor* clone() const override {
          return new FrequencyToPhase(*this);
        }

        void process(int num_samples) override {
          output()->buffer[0] = input()->at(0) * (1.0f / getSampleRate());
        }

      private:
        JUCE_LEAK_DETECTOR(FrequencyToPhase)
    };

    class FrequencyToSamples : public Operator {
      public:
        FrequencyToSamples() : Operator(1, 1, true) { }

        virtual Processor* clone() const override {
          return new FrequencyToSamples(*this);
        }

        void process(int num_samples) override {
          output()->buffer[0] = poly_float(getSampleRate()) / input()->at(0);
        }

      private:
        JUCE_LEAK_DETECTOR(FrequencyToSamples)
    };

    class TimeToSamples : public Operator {
      public:
        TimeToSamples() : Operator(1, 1, true) { }

        virtual Processor* clone() const override {
          return new TimeToSamples(*this);
        }

        void process(int num_samples) override {
          output()->buffer[0] = input()->at(0) * getSampleRate();
        }

      private:
        JUCE_LEAK_DETECTOR(TimeToSamples)
    };

    class MagnitudeScale : public Operator {
      public:
        MagnitudeScale() : Operator(1, 1, true) { }

        virtual Processor* clone() const override {
          return new MagnitudeScale(*this);
        }

        void process(int num_samples) override {
          output()->buffer[0] = futils::dbToMagnitude(input()->at(0));
        }

      private:
        JUCE_LEAK_DETECTOR(MagnitudeScale)
    };

    class MidiScale : public Operator {
      public:
        MidiScale() : Operator(1, 1, true) { }

        virtual Processor* clone() const override {
          return new MidiScale(*this);
        }

        void process(int num_samples) override {
          output()->buffer[0] = utils::midiCentsToFrequency(input()->at(0));
        }

      private:
        JUCE_LEAK_DETECTOR(MidiScale)
    };

    class BilinearInterpolate : public Operator {
      public:
        enum {
          kTopLeft,
          kTopRight,
          kBottomLeft,
          kBottomRight,
          kXPosition,
          kYPosition,
          kNumInputs
        };

        static const int kPositionStart = kTopLeft;

        BilinearInterpolate() : Operator(kNumInputs, 1, true) { }

        virtual Processor* clone() const override {
          return new BilinearInterpolate(*this);
        }

        void process(int num_samples) override {
          poly_float top = utils::interpolate(input(kTopLeft)->at(0),
                                              input(kTopRight)->at(0),
                                              input(kXPosition)->at(0));
          poly_float bottom = utils::interpolate(input(kBottomLeft)->at(0),
                                                 input(kBottomRight)->at(0),
                                                 input(kXPosition)->at(0));
          output()->buffer[0] = utils::interpolate(top, bottom, input(kYPosition)->at(0));
        }

      private:
        JUCE_LEAK_DETECTOR(BilinearInterpolate)
    };

    // Shifts a MIDI pitch so its glide component is clamped to a zone's key range.
    // A slot can replace the shared glide without losing tuning or pitch bend.
    class ZonePitchClamp : public Operator {
      public:
        enum {
          kMidi,
          kGlideMidi,
          kIndependent,
          kSlotGlide,
          kZoneStart,
          kZoneEnd,
          kEnable,
          kNumInputs
        };

        ZonePitchClamp() : Operator(kNumInputs, 1, true) { }

        virtual Processor* clone() const override {
          return new ZonePitchClamp(*this);
        }

        void process(int num_samples) override {
          poly_float midi = input(kMidi)->at(0);
          poly_float glide = input(kGlideMidi)->at(0);
          if (input(kIndependent)->at(0)[0] >= 0.5f) {
            const poly_float slot = input(kSlotGlide)->at(0);
            midi = slot + (midi - glide);
            glide = slot;
          }
          if (input(kEnable)->at(0)[0] == 0.0f) {
            output()->buffer[0] = midi;
            return;
          }

          poly_float start = input(kZoneStart)->at(0);
          poly_float end = input(kZoneEnd)->at(0);
          poly_float low = poly_float::min(start, end);
          poly_float high = poly_float::max(start, end);
          poly_float clamped = utils::clamp(glide, low, high);
          output()->buffer[0] = midi + (clamped - glide);
        }

      private:
        JUCE_LEAK_DETECTOR(ZonePitchClamp)
    };
  } // namespace cr
} // namespace vital
