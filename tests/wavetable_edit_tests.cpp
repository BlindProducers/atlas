// SPDX-License-Identifier: GPL-3.0-or-later
// The accessible wavetable editor's model: layers, keyframes and every
// source and modifier setting, checked on the rendered wavetable.
#include "JuceHeader.h"

#include "file_source.h"
#include "line_generator.h"
#include "phase_modifier.h"
#include "wave_frame.h"
#include "wave_line_source.h"
#include "wave_source.h"
#include "wavetable.h"
#include "wavetable_creator.h"
#include "wavetable_edit_model.h"
#include "wavetable_group.h"

#include <algorithm>
#include <cmath>
#include <iostream>
#include <memory>
#include <string>
#include <vector>

namespace {
  int failures = 0;
  void expect(bool condition, const std::string& message) {
    if (!condition) {
      ++failures;
      std::cout << "FAIL: " << message << '\n';
    }
  }

  namespace edit = atlas::wavetable_edit;

  struct Table {
    vital::Wavetable wavetable { vital::kNumOscillatorWaveFrames };
    WavetableCreator creator { &wavetable };
  };

  std::vector<float> frameAt(Table& table, int position) {
    const auto* data = table.wavetable.getAllData();
    std::vector<float> frame(vital::WaveFrame::kWaveformSize, 0.0f);
    if (data == nullptr || position >= data->num_frames)
      return frame;
    for (int i = 0; i < vital::WaveFrame::kWaveformSize; ++i)
      frame[i] = data->wave_data[position][i];
    return frame;
  }

  double difference(const std::vector<float>& a, const std::vector<float>& b) {
    double total = 0.0;
    for (size_t i = 0; i < a.size(); ++i)
      total += std::abs(a[i] - b[i]);
    return total / double(a.size());
  }

  void setShape(WaveSource* source, int keyframe, bool square) {
    auto* frame = source->getKeyframe(keyframe)->wave_frame();
    for (int i = 0; i < vital::WaveFrame::kWaveformSize; ++i) {
      const float phase = float(i) / vital::WaveFrame::kWaveformSize;
      frame->time_domain[i] = square ? (phase < 0.5f ? 0.8f : -0.8f) : 0.8f * std::sin(6.2831853f * phase);
    }
    frame->toFrequencyDomain();
  }

  // The reported bug: the blend modes must change what plays between frames.
  void testFrameInterpolationIsAudible() {
    Table table;
    table.creator.loadDefaultCreator();
    auto* source = edit::waveSourceOfLayer(&table.creator, 0);
    expect(source != nullptr && source->numFrames() == 1, "the default table is one wave source frame");
    if (source == nullptr) return;
    setShape(source, 0, false);
    const int position = edit::suggestKeyframePosition(source, 0);
    expect(position == edit::kNumPositions - 1, "a frame added after the last one goes to the end of the timeline");
    const int added = edit::addKeyframe(source, position);
    expect(added == 1, "the new frame is the second");
    setShape(source, 1, true);

    std::vector<std::vector<float>> middles;
    for (int mode = 0; mode < 5; ++mode) {
      expect(edit::setValue(source, "interpolation", 0, mode), "each frame interpolation mode can be chosen");
      expect(int(edit::getValue(source, "interpolation", 0)) == mode, "the chosen mode reads back");
      table.creator.render();
      middles.push_back(frameAt(table, 128));
      if (mode == 0)
        expect(difference(middles[0], frameAt(table, 0)) < 1.0e-6, "None holds the first frame until the next");
    }
    for (int a = 0; a < 5; ++a)
      for (int b = a + 1; b < 5; ++b)
        expect(difference(middles[a], middles[b]) > 1.0e-4,
               "interpolation modes " + std::to_string(a) + " and " + std::to_string(b) + " render differently");
    expect(edit::interpolatedPositions(source) == 254, "254 positions are generated between the two frames");
    // A hand-built table with frames on neighbouring positions spreads out.
    edit::moveKeyframe(source, 1, 1);
    edit::addKeyframe(source, 2);
    expect(edit::interpolatedPositions(source) == 0, "frames on neighbouring positions leave nothing to interpolate");
    expect(edit::spreadKeyframes(source) && source->getFrameAt(1)->position() == 128 &&
           source->getFrameAt(2)->position() == 255, "spreading puts three frames at 1, 129 and 256");
  }

  // Changing an audio file layer's blend never flattens it into frames.
  void testAudioLayerKeepsItsStructure() {
    Table table;
    const int rate = 44100;
    std::vector<float> audio(rate);
    for (int i = 0; i < rate; ++i) {
      const float t = float(i) / rate;
      audio[i] = 0.5f * std::sin(6.2831853f * 220.0f * t) + 0.3f * t * std::sin(6.2831853f * 660.0f * t);
    }
    table.creator.initFromAudioFile(audio.data(), rate, rate, WavetableCreator::kWavetableSplice, FileSource::kTimeInterpolate);
    auto* component = table.creator.getGroup(0)->getComponent(0);
    expect(component->getType() == WavetableComponentFactory::kFileSource, "a spliced import is an audio file source");
    expect(edit::waveSourceOfLayer(&table.creator, 0) == nullptr, "an audio layer offers no wave source to edit");
    const auto list = edit::parameters(component);
    expect(edit::findParameter(list, "fade_style") != nullptr && edit::findParameter(list, "start_position") != nullptr &&
           edit::findParameter(list, "window_size") != nullptr && edit::findParameter(list, "phase_style") != nullptr,
           "an audio layer exposes frame blend, phase style, window size and start position");

    std::vector<std::vector<float>> middles;
    for (int style = 1; style <= 3; ++style) {
      edit::setValue(component, "fade_style", 0, style);
      table.creator.render();
      middles.push_back(frameAt(table, 100));
    }
    expect(table.creator.numGroups() == 1 && table.creator.getGroup(0)->getComponent(0) == component,
           "changing the frame blend keeps the audio layer");
    expect(difference(middles[0], middles[1]) > 1.0e-5 || difference(middles[1], middles[2]) > 1.0e-5,
           "frame blend styles render differently");

    // Cropping: move the last keyframe earlier and its start position to the middle of the file.
    const int last = component->numFrames() - 1;
    const int moved = edit::moveKeyframe(component, last, 127);
    expect(moved == 127, "the last keyframe moves to position 128");
    edit::setValue(component, "start_position", last, rate / 2);
    expect(std::abs(edit::getValue(component, "start_position", last) - rate / 2) < 1.0, "the start position reads back");
    edit::setValue(component, "start_position", last, 1.0e9);
    expect(edit::getValue(component, "start_position", last) <= rate - edit::getValue(component, "window_size", 0) + 1.0,
           "the start position stays inside the file");
    table.creator.render();
    expect(table.wavetable.getAllData()->num_frames == 128, "the table ends at the last keyframe");
    // Vital's note names: C3 is MIDI 48, 130.81 Hz.
    expect(std::abs(edit::windowSizeFromText("C3", 44100) - 44100.0 / 130.8128) < 0.5, "a note name sets one period");
    expect(std::abs(edit::windowSizeFromText("2048", 44100) - 2048.0) < 1.0e-6, "a number sets samples");
  }

  void testKeyframesAndModifiers() {
    Table table;
    table.creator.loadDefaultCreator();
    auto* group = table.creator.getGroup(0);
    auto* phase = edit::addModifier(*group, 0);
    expect(phase != nullptr && phase->getType() == WavetableComponentFactory::kPhaseModifier, "a phase shift is added");
    if (phase == nullptr) return;
    const int second = edit::addKeyframe(phase, edit::suggestKeyframePosition(phase, 0));
    expect(second == 1 && phase->getFrameAt(1)->position() == 255, "the modifier gets a second keyframe at the end");
    expect(edit::addKeyframe(phase, 255) < 0, "a taken position is refused");
    edit::setValue(phase, "phase", 0, 0.0);
    edit::setValue(phase, "phase", 1, 180.0);
    expect(std::abs(edit::getValue(phase, "phase", 1) - 180.0) < 1.0e-3, "the phase reads back in degrees");
    edit::setValue(phase, "phase", 1, 999.0);
    expect(std::abs(edit::getValue(phase, "phase", 1) - 180.0) < 1.0e-3, "values clamp to their range");
    // A table needs frames up to the last keyframe for the modifier to sweep.
    auto* source = edit::waveSourceOfLayer(&table.creator, 0);
    edit::addKeyframe(source, 255);
    table.creator.render();
    const auto start = frameAt(table, 0), middle = frameAt(table, 128), end = frameAt(table, 255);
    expect(difference(start, middle) > 1.0e-4 && difference(middle, end) > 1.0e-4, "the phase sweeps across the table");
    edit::setValue(phase, "interpolation", 0, 0);
    table.creator.render();
    const auto held_start = frameAt(table, 0), held_middle = frameAt(table, 128);
    expect(difference(held_middle, held_start) < 1.0e-5, "with no interpolation the first keyframe holds");

    expect(edit::moveKeyframe(phase, 1, 0) == 1, "a keyframe cannot cross its neighbour");
    expect(edit::removeKeyframe(phase, 1) && phase->numFrames() == 1, "a keyframe can be removed");
    expect(!edit::removeKeyframe(phase, 0), "the last keyframe stays");
    expect(edit::describeKeyframe(phase, 0) == "Keyframe 1 of 1, position 1 of 256", "keyframes are described");

    for (int type = 0; type < int(edit::modifierTypeNames().size()); ++type) {
      auto* modifier = edit::addModifier(*group, type);
      expect(modifier != nullptr, "modifier " + edit::modifierTypeNames()[type].toStdString() + " is added");
      for (const auto& parameter : edit::parameters(modifier)) {
        const double target = parameter.isChoice() ? parameter.maximum : parameter.minimum + 0.25 * (parameter.maximum - parameter.minimum);
        expect(edit::setValue(modifier, parameter.id, 0, target), "set " + parameter.id);
        expect(std::abs(edit::getValue(modifier, parameter.id, 0) - target) < 1.0e-3 * (1.0 + std::abs(target)),
               edit::modifierTypeNames()[type].toStdString() + " " + parameter.id + " reads back");
      }
    }
    table.creator.render();
  }

  void testLayersAndLines() {
    Table table;
    table.creator.loadDefaultCreator();
    expect(!edit::removeLayer(table.creator, 0), "the only layer stays");
    for (int type = 0; type < 3; ++type)
      expect(edit::addLayer(table.creator, type) != nullptr, "a " + edit::sourceTypeNames()[type].toStdString() + " layer is added");
    expect(table.creator.numGroups() == 4, "four layers");
    expect(edit::describeLayer(table.creator, 1).startsWith("Layer 2, Wave source"), "layers describe their source");
    expect(edit::moveLayer(table.creator, 1, 1) &&
           table.creator.getGroup(2)->getComponent(0)->getType() == WavetableComponentFactory::kWaveSource,
           "a layer moves later");
    expect(!edit::moveLayer(table.creator, 0, -1), "the first layer cannot move earlier");

    auto* line = dynamic_cast<WaveLineSource*>(table.creator.getGroup(1)->getComponent(0));
    expect(line != nullptr, "layer 2 is now the line source");
    if (line != nullptr) {
      edit::addKeyframe(line, 255);
      const int points = edit::numLinePoints(line);
      const int added = edit::addLinePoint(line, 0);
      expect(added == 1 && edit::numLinePoints(line) == points + 1, "a line point is added after the first");
      expect(line->getKeyframe(1)->getNumPoints() == points + 1, "every keyframe gets the point");
      edit::setLinePointValue(line, 1, added, "level", 100.0);
      expect(std::abs(edit::linePointValue(line, 1, added, "level") - 100.0) < 1.0e-3, "point level reads back");
      edit::setLinePointValue(line, 0, 0, "phase", 50.0);
      expect(edit::linePointValue(line, 0, 0, "phase") == 0.0, "the first point stays at the start of the cycle");
      expect(edit::removeLinePoint(line, added) && line->getKeyframe(1)->getNumPoints() == points,
             "a line point is removed from every keyframe");
      expect(edit::setValue(line, "smooth", 0, 1) && edit::getValue(line, "smooth", 0) == 1.0, "Smooth line turns on");
    }
    table.creator.render();
    expect(edit::removeLayer(table.creator, 3) && table.creator.numGroups() == 3, "a layer is removed");

    auto* flat = edit::flattenToWaveSource(&table.creator);
    expect(flat != nullptr && table.creator.numGroups() == 1 && flat->numFrames() == 256,
           "flattening makes one wave source with every rendered position");
  }

  // Vocode and pitched imports detect the file's pitch. A file too short to
  // hold two of the shortest periods the detector looks for (an 8 ms hit, a
  // 600-sample single cycle) crashed on Windows: the detector divided by its
  // count of whole waves, zero there. Every length must load, with a finite
  // table, and a file that short plays whole as one cycle.
  void testShortAudioImports() {
    const int rate = 48000;
    // A fundamental and its third harmonic, starting off zero (an import
    // trims leading silence).
    auto tone = [rate](int length, double hz) {
      std::vector<float> audio(length);
      for (int i = 0; i < length; ++i) {
        const double phase = 6.283185307179586 * hz * i / rate + 0.5;
        audio[i] = float(0.5 * std::sin(phase) + 0.2 * std::sin(3.0 * phase));
      }
      return audio;
    };
    const WavetableCreator::AudioFileLoadStyle styles[] { WavetableCreator::kWavetableSplice, WavetableCreator::kVocoded,
                                                         WavetableCreator::kTtwt, WavetableCreator::kPitched };
    const char* names[] { "splice", "vocode", "TTWT", "pitched" };
    auto finite = [](Table& table) {
      const auto* data = table.wavetable.getAllData();
      if (data == nullptr || data->num_frames <= 0)
        return false;
      for (int frame = 0; frame < data->num_frames; ++frame) {
        for (int i = 0; i < vital::WaveFrame::kWaveformSize; ++i) {
          if (!std::isfinite(data->wave_data[frame][i]))
            return false;
        }
      }
      return true;
    };
    auto fileSource = [](Table& table) {
      return table.creator.numGroups() > 0 && table.creator.getGroup(0)->numComponents() > 0 ?
          dynamic_cast<FileSource*>(table.creator.getGroup(0)->getComponent(0)) : nullptr;
    };

    // The reported file: 8 ms, and a single cycle of the common 600-sample kind.
    for (int length : { rate * 8 / 1000, 600 }) {
      const auto audio = tone(length, double(rate) / length);
      for (int style = 0; style < 4; ++style) {
        Table table;
        table.creator.initFromAudioFile(audio.data(), length, rate, styles[style], FileSource::kWaveBlend);
        const std::string name = std::string(names[style]) + " import of " + std::to_string(length) + " samples";
        expect(finite(table), name + " renders a finite table");
        auto* file = fileSource(table);
        expect(file != nullptr, name + " is an audio layer");
        if (file != nullptr && style != 0)
          expect(std::abs(file->getWindowSize() - length) < 1.0e-6,
                 name + " plays the whole file as one cycle (window " + std::to_string(file->getWindowSize()) + ")");
      }
    }

    // Pitch detection at every length up to where the detector always has room
    // (it searches periods up to half the file), as vocode and pitched imports
    // and the audio layer's Load and Replace run it, with a very low tone
    // whose best period falls at the top of the search. No length may crash.
    for (int length = 2; length <= 4200; length += length < 1300 ? 1 : 37) {
      for (double hz : { 10.0, 160.0 }) {
        const auto audio = tone(length, hz);
        for (int max_period : { vital::WaveFrame::kWaveformSize, rate / 50 }) {
          FileSource file;
          file.loadBuffer(audio.data(), length, rate);
          file.detectPitch(max_period);
          const double window = file.getWindowSize();
          if (!(window >= 1.0 && window <= std::max(length, vital::WaveFrame::kWaveformSize))) {
            expect(false, "pitch detection of " + std::to_string(length) + " samples gives a usable period (" +
                              std::to_string(window) + ")");
            return;
          }
        }
      }
    }

    // A file long enough is still measured: a second of a 100 Hz tone gives its
    // period of 480 samples (or a whole multiple of it, which repeats as well).
    const auto long_tone = tone(rate, 100.0);
    Table table;
    table.creator.initFromAudioFile(long_tone.data(), rate, rate, WavetableCreator::kPitched, FileSource::kWaveBlend);
    auto* file = fileSource(table);
    const double window = file != nullptr ? file->getWindowSize() : 0.0;
    const double periods = window / 480.0;
    expect(window >= 479.0 && std::abs(periods - std::round(periods)) * 480.0 < 1.0,
           "a long file still gets its detected period (window " + std::to_string(window) + ")");
  }

  // Preset resynthesis: a held note under a filter sweep becomes frames cut on
  // whole cycles, each looping without a step, that move evenly through the
  // sweep. (Wave blend cuts its windows at every phase, so every third frame
  // or so moved several times further than its neighbours.)
  void testResynthesisCycles() {
    constexpr int kRate = 48000;
    constexpr int kSize = vital::WaveFrame::kWaveformSize;
    const double pitch = 440.0 * std::pow(2.0, (16 - 69) / 12.0);
    const double period = kRate / pitch;
    // Two seconds of a saw under a cutoff rising from 60 Hz to 2.4 kHz, started
    // a quarter of a cycle in so that its reset is not where the frames loop.
    std::vector<float> audio(2 * kRate);
    for (int i = 0; i < int(audio.size()); ++i) {
      const double t = double(i) / kRate;
      const double cutoff = 60.0 * std::pow(40.0, t / 2.0);
      const double phase = 6.283185307179586 * (pitch * t + 0.25);
      double value = 0.0;
      for (int h = 1; h * pitch < 2500.0; ++h) {
        const double ratio = h * pitch / cutoff;
        value += std::sin(h * phase) / (h * std::sqrt(1.0 + ratio * ratio * ratio * ratio));
      }
      audio[i] = float(0.5 * value);
    }

    Table table;
    table.creator.initFromCycles(audio.data(), int(audio.size()), kRate, period);
    auto* file = table.creator.numGroups() > 0 && table.creator.getGroup(0)->numComponents() > 0 ?
        dynamic_cast<FileSource*>(table.creator.getGroup(0)->getComponent(0)) : nullptr;
    expect(file != nullptr && file->getFadeStyle() == FileSource::kCycleBlend &&
           std::abs(file->getWindowSize() - period) < 1.0e-9, "resynthesis cuts Cycle blend frames of its period");

    const auto* data = table.wavetable.getAllData();
    if (file == nullptr || data == nullptr)
      return;
    // The loop point's step against the frame's typical step, and the change
    // in harmonics from each frame to the next.
    double worst_loop = 0.0;
    std::vector<double> changes;
    std::vector<float> previous;
    for (int f = 0; f < data->num_frames; ++f) {
      const float* wave = data->wave_data[f];
      std::vector<float> steps;
      for (int i = 0; i + 1 < kSize; ++i)
        steps.push_back(std::abs(wave[i + 1] - wave[i]));
      std::nth_element(steps.begin(), steps.begin() + steps.size() / 2, steps.end());
      worst_loop = std::max(worst_loop, double(std::abs(wave[0] - wave[kSize - 1]) / steps[steps.size() / 2]));

      vital::WaveFrame frame;
      for (int i = 0; i < kSize; ++i)
        frame.time_domain[i] = wave[i];
      frame.toFrequencyDomain();
      std::vector<float> magnitudes(128);
      for (int h = 0; h < 128; ++h)
        magnitudes[h] = std::abs(frame.frequency_domain[h + 1]);
      if (!previous.empty()) {
        double change = 0.0;
        for (int h = 0; h < 128; ++h)
          change += std::abs(magnitudes[h] - previous[h]);
        changes.push_back(change);
      }
      previous = magnitudes;
    }
    // Each frame's change against the mean of the nine around it.
    double worst_uneven = 0.0;
    for (int f = 4; f < int(changes.size()) - 4; ++f) {
      double local = 0.0;
      for (int k = -4; k <= 4; ++k)
        local += changes[f + k];
      worst_uneven = std::max(worst_uneven, std::abs(changes[f] * 9.0 / local - 1.0));
    }
    // Time interpolate, which loops a cycle as it is, steps 5.7 times further;
    // Wave blend is off by up to 1.07.
    expect(worst_loop < 2.0, "every resynthesized frame loops without a step (up to " +
                                 std::to_string(worst_loop) + " typical steps)");
    expect(worst_uneven < 0.25, "resynthesized frames move evenly through the sweep (off by up to " +
                                    std::to_string(worst_uneven) + ")");

    // A saved table keeps the cycle its last frame loops into.
    Table loaded;
    loaded.creator.jsonToState(table.creator.stateToJson());
    const int last = data->num_frames - 1;
    const double reloaded = difference(frameAt(loaded, last), frameAt(table, last));
    expect(reloaded < 1.0e-3, "a reloaded resynthesis plays its last frame as before (off by " +
                                  std::to_string(reloaded) + ")");
  }

  // Issue 16: two layers in opposite phase, one turned down 1%. Normalized,
  // the small difference is raised to full level; not normalized, it stays quiet.
  void testNormalizeSwitch() {
    auto build = [](Table& table, bool normalize) {
      table.creator.loadDefaultCreator();
      edit::addLayer(table.creator, 0);
      table.creator.setFullNormalize(normalize);
      for (int layer = 0; layer < 2; ++layer) {
        auto* source = edit::waveSourceOfLayer(&table.creator, layer);
        while (source->numFrames() > 1)
          source->remove(source->getKeyframe(source->numFrames() - 1));
        auto* frame = source->getKeyframe(0)->wave_frame();
        for (int i = 0; i < vital::WaveFrame::kNumRealComplex; ++i)
          frame->frequency_domain[i] = 0.0f;
        frame->frequency_domain[2] = std::polar(vital::WaveFrame::kWaveformSize * 0.5f * (layer == 0 ? 1.0f : 0.99f),
                                                (layer == 0 ? -0.5f : 0.5f) * vital::kPi);
        frame->toTimeDomain();
      }
      table.creator.render();
    };
    auto peak = [](Table& table) {
      float result = 0.0f;
      for (float value : frameAt(table, 0))
        result = std::max(result, std::abs(value));
      return result;
    };

    Table normalized;
    build(normalized, true);
    expect(peak(normalized) > 0.9f, "a normalized table raises what is left of cancelled layers to full level");

    Table exact;
    build(exact, false);
    expect(peak(exact) < 0.01f, "without normalizing, layers 1% apart stay quiet (peak " +
                                    std::to_string(peak(exact)) + ")");

    Table loaded;
    loaded.creator.jsonToState(exact.creator.stateToJson());
    expect(!loaded.creator.fullNormalize() && peak(loaded) < 0.01f, "a reloaded table stays unnormalized");
  }
}

int main() {
  juce::ScopedJuceInitialiser_GUI juce;
  testFrameInterpolationIsAudible();
  testAudioLayerKeepsItsStructure();
  testKeyframesAndModifiers();
  testLayersAndLines();
  testShortAudioImports();
  testResynthesisCycles();
  testNormalizeSwitch();
  std::cout << "Wavetable edit failures: " << failures << '\n';
  return failures == 0 ? 0 : 1;
}
