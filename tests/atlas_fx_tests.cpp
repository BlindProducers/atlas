// SPDX-License-Identifier: GPL-3.0-or-later
#include "JuceHeader.h"
#include "synth_plugin.h"
#include "synth_editor.h"
#include "screen_reader_speech.h"
#include "sound_engine.h"
#include "synth_lfo.h"

#include <cmath>
#include <iostream>
#include <stdexcept>

namespace {
  void check(bool result, const char* message) {
    if (!result) throw std::runtime_error(message);
  }

  void testSidechain() {
    auto fx = std::make_unique<SynthPlugin>();
    auto layout = fx->getBusesLayout();
    check(layout.inputBuses.size() == 2 && layout.inputBuses[1].isDisabled(), "optional sidechain");
    layout.inputBuses.getReference(1) = AudioChannelSet::stereo();
    check(fx->setBusesLayout(layout), "stereo sidechain");
    fx->setNonRealtime(true);
    fx->setRateAndBufferSizeDetails(48000, 513);
    fx->valueChanged("follower_tap", 1);
    fx->valueChanged("follower_sidechain", 1);
    fx->valueChanged("follower_attack", 0.1f);
    fx->valueChanged("env_2_trigger_source", 2);
    fx->valueChanged("env_2_trigger_sidechain", 1);
    fx->valueChanged("global_output", 0);
    check(fx->connectModulation("env_2", "global_output") &&
          fx->connectModulation("env_1", "macro_control_1") &&
          fx->connectModulation("audio_follower", "macro_control_2"), "sidechain routes");
    fx->valueChanged("modulation_1_amount", 1);
    fx->valueChanged("modulation_3_amount", 1);
    MemoryBlock state;
    fx->getStateInformation(state);
    fx->loadInitPreset();
    fx->setStateInformation(state.getData(), static_cast<int>(state.getSize()));
    fx->prepareToPlay(48000, 513);

    MidiBuffer midi;
    AudioBuffer<float> audio(4, 513);
    audio.clear();
    FloatVectorOperations::fill(audio.getWritePointer(0), 0.25f, 513);
    FloatVectorOperations::fill(audio.getWritePointer(3, 203), -0.75f, 310);
    midi.addEvent(MidiMessage::pitchWheel(1, 8192), 175);
    fx->processBlock(audio, midi);
    auto source = [&](const char* id) { return fx->getEngine()->getModulationSource(id)->buffer[0][0]; };
    check(audio.getMagnitude(0, 0, 203) == 0 && audio.getSample(0, 300) == 0.25f &&
          audio.getMagnitude(1, 0, 513) == 0, "channel four opens the main signal at the sidechain onset");
    check(source("env_1") > 0.95f && std::abs(source("macro_control_2") - 0.75f) < 0.001f,
          "main envelope and sidechain follower run independently after restore");

    fx->reset();
    audio.clear();
    FloatVectorOperations::fill(audio.getWritePointer(2), 0.5f, 513);
    fx->processBlock(audio, midi);
    check(source("env_1") == 0 && source("env_2") > 0.95f && audio.getMagnitude(0, 0, 513) == 0 &&
          audio.getMagnitude(1, 0, 513) == 0, "sidechain alone triggers only its envelope and stays inaudible");

    // Both transients arrive together, but only the sidechain opens its
    // envelope in this block. It must already be open for the delayed hit.
    fx->valueChanged("follower_lookahead", 5);
    fx->prepareToPlay(48000, 513);
    audio.clear();
    audio.setSample(0, 333, 0.5f);
    audio.setSample(2, 333, 1.0f);
    fx->processBlock(audio, midi);
    check(fx->getLatencySamples() == 240 && audio.getMagnitude(0, 0, 513) == 0 &&
          source("env_1") == 0 && source("env_2") > 0.95f && source("audio_follower") > 0,
          "sidechain envelope and follower lead the main trigger");
    audio.clear();
    fx->processBlock(audio, midi);
    check(audio.getSample(0, 60) == 0.5f && source("env_1") > 0.95f, "lookahead across block boundaries");
    fx->valueChanged("follower_lookahead", 0);
    fx->reset();
    check(fx->disableNonMainBuses(), "disconnect sidechain");
    AudioBuffer<float> stereo(2, 513);
    stereo.clear();
    FloatVectorOperations::fill(stereo.getWritePointer(0), 0.5f, 513);
    fx->processBlock(stereo, midi);
    check(source("audio_follower") == 0 && source("env_2") == 0 && source("env_1") > 0.95f,
          "disconnected sidechain stays silent with a loud main input");
    midi.addEvent(MidiMessage::noteOn(1, 60, 1.0f), 111);
    fx->processBlock(stereo, midi);
    check(source("env_2") > 0.95f, "MIDI can still trigger a combined envelope");

    layout.inputBuses.getReference(0) = layout.outputBuses.getReference(0) = AudioChannelSet::mono();
    layout.inputBuses.getReference(1) = AudioChannelSet::mono();
    check(fx->setBusesLayout(layout), "mono main and mono sidechain");
    fx->prepareToPlay(48000, 513);
    stereo.clear();
    FloatVectorOperations::fill(stereo.getWritePointer(1), 0.625f, 513);
    fx->processBlock(stereo, midi);
    check(stereo.getMagnitude(0, 0, 513) == 0 && stereo.getSample(1, 0) == 0.625f &&
          std::abs(source("audio_follower") - 0.625f) < 0.001f, "mono sidechain is a read-only input");

    fx->valueChanged("follower_lookahead", 10);
    fx->prepareToPlay(44100, 513);
    stereo.clear();
    stereo.setSample(0, 7, 0.5f);
    fx->processBlockBypassed(stereo, midi);
    check(fx->getLatencySamples() == 441 && stereo.getSample(0, 448) == 0.5f, "host bypass keeps lookahead");
  }

  void run() {
    auto fx = std::make_unique<SynthPlugin>();
    auto& controls = fx->getControls();
    check(fx->getTotalNumInputChannels() == 2 && fx->getTotalNumOutputChannels() == 2, "stereo I/O");
    check(!controls.count("osc_1_type") && !controls.count("bus_2_fx_slot_1_type"), "FX control set");
    check(!controls.count("fx_slot_1_utility_width"), "unused effects have no slot controls");
    fx->setNonRealtime(true);
    fx->setRateAndBufferSizeDetails(48000, 513);
    fx->prepareToPlay(48000, 513);
    MidiBuffer midi;
    AudioBuffer<float> audio(2, 513);
    auto render = [&](float left, float right) {
      FloatVectorOperations::fill(audio.getWritePointer(0), left, audio.getNumSamples());
      FloatVectorOperations::fill(audio.getWritePointer(1), right, audio.getNumSamples());
      fx->processBlock(audio, midi);
      return audio.getSample(0, audio.getNumSamples() - 1);
    };
    render(0.25f, -0.5f);
    for (int i = 0; i < audio.getNumSamples(); ++i)
      check(audio.getSample(0, i) == 0.25f && audio.getSample(1, i) == -0.5f, "unity with empty chains");

    fx->valueChanged("parallel_enabled", 1);
    fx->valueChanged("bus_1_fx_slot_1_type", vital::constants::kUtility + 1);
    fx->valueChanged("bus_1_fx_slot_1_utility_width", 0);
    fx->prepareToPlay(48000, 513);
    render(0.5f, -0.5f);
    check(std::abs(render(0.5f, -0.5f) - 0.25f) < 0.0001f, "half main and half mono parallel");
    fx->valueChanged("parallel_blend", 1);
    check(std::abs(render(0.5f, -0.5f)) < 0.0001f, "parallel only");
    fx->valueChanged("bypass", 1);
    check(render(0.5f, -0.5f) == 0.5f, "bypass");
    fx->valueChanged("bypass", 0);

    fx->connectModulation("audio_follower", "macro_control_1");
    fx->valueChanged("modulation_1_amount", 1);
    fx->valueChanged("follower_attack", 0.1f);
    fx->valueChanged("follower_release", 1);
    auto source = [&](const char* id) { return fx->getEngine()->getModulationSource(id)->buffer[0][0]; };
    render(0.5f, -0.5f);
    check(std::abs(source("macro_control_1") - 0.5f) < 0.001f, "pre FX follower route");
    fx->valueChanged("follower_tap", 1);
    AudioBuffer<float> short_block(2, 128);
    short_block.clear();
    fx->processBlock(short_block, midi);
    check(source("macro_control_1") > 0.49f && source("audio_follower") < 0.05f, "post FX changes the next block");
    render(0.5f, -0.5f);
    check(source("macro_control_1") < 0.001f, "post FX follower hears the mix");
    fx->connectModulation("lfo_1", "parallel_blend");
    fx->connectModulation("random_1", "bus_1_fx_slot_1_utility_width");
    fx->valueChanged("modulation_2_amount", -0.5f);
    fx->valueChanged("modulation_3_amount", 0.25f);
    float low = 1, high = 0, random_low = 1, random_high = 0;
    for (int i = 0; i < 120; ++i) {
      const auto sample = render(0.5f, -0.5f);
      low = jmin(low, sample);
      high = jmax(high, sample);
      random_low = jmin(random_low, source("random_1"));
      random_high = jmax(random_high, source("random_1"));
    }
    check(high - low > 0.05f, "modulated audio without notes");
    check(random_high > random_low, "random modulation without notes");

    MemoryBlock state;
    fx->getStateInformation(state);
    fx->loadInitPreset();
    fx->setStateInformation(state.getData(), static_cast<int>(state.getSize()));
    check(controls.at("follower_tap")->value() == 1 && controls.at("parallel_enabled")->value() == 1 &&
          fx->getModulationConnections().size() == 3, "project restore");
    render(0.5f, -0.5f);
    std::unique_ptr<AudioProcessorEditor> editor(fx->createEditor());
    check(editor->getTitle() == "Atlas FX", "editor title");
    Component* shape = nullptr;
    for (auto* control : static_cast<SynthEditor*>(editor.get())->getKeyboardFocusOrder())
      if (control->getTitle() == "LFO 1 accessible editor") shape = control;
    check(shape != nullptr, "LFO keyboard editor in Tab order");
    StringArray spoken;
    atlas::speech::useDefaultSettingsForTesting();
    atlas::speech::setObserverForTesting([&](const String& message) { spoken.add(message); });
    auto announces = [&](int code, int modifiers, const String& expected) {
      spoken.clear();
      return shape->keyPressed(KeyPress(code, modifiers, 0)) && spoken.size() == 1 && spoken[0].contains(expected);
    };
    const bool speech = announces(KeyPress::rightKey, 0, "Bar 1") && announces(KeyPress::leftKey, 0, "Point 1") &&
                        announces(KeyPress::upKey, ModifierKeys::shiftModifier, "1%") &&
                        announces(KeyPress::pageUpKey, 0, "Curve 5%") &&
                        announces(KeyPress::pageDownKey, ModifierKeys::shiftModifier, "Curve 4%") &&
                        !shape->keyPressed(KeyPress(KeyPress::upKey, ModifierKeys::commandModifier, 0));
    atlas::speech::setObserverForTesting(nullptr);
    if (!speech) std::cerr << "Last LFO announcement: " << spoken.joinIntoString(" | ") << '\n';
    check(speech, "LFO navigation, fine edits and curve announcements");
    editor.reset();
    fx->loadInitPreset();
    check(fx->acceptsMidi() && !fx->producesMidi(), "MIDI input only");
    check(fx->connectModulation("audio_follower", "lfo_1_frequency"), "modulate LFO rate");
    fx->disconnectModulation("audio_follower", "lfo_1_frequency");

    // Two rising ramps make a reset visible in the last sample of the block.
    for (int i = 1; i <= 2; ++i) {
      const auto name = "lfo_" + std::to_string(i);
      fx->valueChanged(name + "_view", vital::SynthLfo::kSimpleView);
      fx->valueChanged(name + "_simple_shape", vital::SynthLfo::kSimpleSawUp);
      fx->valueChanged(name + "_simple_trigger", vital::SynthLfo::kSimpleTrigger);
      fx->valueChanged(name + "_sync", vital::SynthLfo::kTime);
      fx->valueChanged(name + "_frequency", 1.0f);
      fx->valueChanged(name + "_trigger_source", i == 1 ? 1 : 0);
      fx->connectModulation(name, "macro_control_" + std::to_string(i));
    }
    fx->connectModulation("random_1", "macro_control_3");
    fx->valueChanged("random_1_sync_type", 0);
    fx->valueChanged("random_1_trigger_source", 2);
    fx->prepareToPlay(48000, 513);
    for (int i = 0; i < 6; ++i) render(0, 0);
    midi.addEvent(MidiMessage::noteOn(2, 60, 0.7f), 51);
    midi.addEvent(MidiMessage::noteOn(2, 64, 0.9f), 489);
    render(0, 0);
    check(midi.isEmpty() && source("lfo_1") < 0.002f && source("lfo_2") > 0.1f, "MIDI retriggers only the selected LFO");
    const float midi_random = source("random_1");
    midi.addEvent(MidiMessage::noteOff(2, 64), 100);
    audio.clear();
    audio.setSample(1, 489, 0.5f);
    fx->processBlock(audio, midi);
    check(source("lfo_1") > 0.02f && source("lfo_2") < 0.002f, "right-channel input retriggers only the audio LFO");
    check(source("random_1") == midi_random, "same random sequence after either trigger");
    for (int i = 0; i < 6; ++i) render(0.5f, 0);
    check(source("lfo_2") > 0.1f, "sustained audio does not retrigger");
    for (int i = 0; i < 3; ++i) render(0, 0);
    render(0.001f, 0);
    check(source("lfo_2") > 0.1f, "ignore quiet input");
    render(0.5f, 0);
    check(source("lfo_2") < 0.025f, "re-arm after silence");

    fx->valueChanged("lfo_1_trigger_source", 0);
    fx->valueChanged("lfo_1_trigger_sidechain", 1);
    fx->valueChanged("random_1_trigger_sidechain", 1);
    check(fx->getBus(true, 1)->enable(true), "enable sidechain for modulators");
    fx->prepareToPlay(48000, 513);
    AudioBuffer<float> four_channels(4, 513);
    four_channels.clear();
    for (int i = 0; i < 6; ++i) fx->processBlock(four_channels, midi);
    four_channels.setSample(2, 489, 0.5f);
    fx->processBlock(four_channels, midi);
    check(source("lfo_1") < 0.002f && source("lfo_2") > 0.1f && source("random_1") == midi_random,
          "sidechain restarts its LFO and random modulator independently of track audio");
    check(fx->disableNonMainBuses(), "disable modulator sidechain");

    // Three envelopes share a stereo input and a chord. Only the MIDI
    // envelope narrows the anti-phase signal to mono, which cancels it.
    fx->loadInitPreset();
    fx->valueChanged("fx_slot_1_type", vital::constants::kUtility + 1);
    fx->valueChanged("env_1_analog", 1);
    fx->valueChanged("env_2_trigger_source", 2);
    fx->valueChanged("env_10_trigger_source", 1);
    for (const auto* name : { "env_1", "env_2", "env_10" })
      fx->valueChanged(std::string(name) + "_release", 0.25f);
    check(fx->connectModulation("env_1", "macro_control_1") &&
          fx->connectModulation("env_2", "macro_control_2") &&
          fx->connectModulation("env_10", "fx_slot_1_utility_width"), "envelope routes");
    fx->valueChanged("modulation_3_amount", -0.5f);
    fx->prepareToPlay(48000, 513);
    render(0, 0);
    check(source("env_1") == 0 && source("env_2") == 0 && source("env_10") == 0, "idle envelopes");
    render(0, 0.5f);
    check(source("env_1") > 0.95f && source("env_2") > 0.95f && source("env_10") == 0,
          "audio and combined envelopes respond to right channel");
    midi.addEvent(MidiMessage::noteOn(1, 60, 0.7f), 12);
    midi.addEvent(MidiMessage::noteOn(2, 64, 0.9f), 360);
    render(0, 0);
    midi.addEvent(MidiMessage::noteOff(1, 60), 100);
    render(0, 0);
    check(source("env_1") > 0.95f, "audio gate holds through short gaps");
    for (int i = 0; i < 6; ++i) render(0, 0);
    check(source("env_1") == 0 && source("env_2") > 0.95f && source("env_10") > 0.95f,
          "audio releases while last MIDI note sustains");
    check(std::abs(render(0.5f, -0.5f)) < 0.0001f, "envelope modulates Utility width");
    midi.addEvent(MidiMessage::noteOff(2, 64), 100);
    render(0.5f, -0.5f);
    check(std::abs(render(0.5f, -0.5f) - 0.5f) < 0.0001f && source("env_2") > 0.95f,
          "last note releases MIDI envelope while audio sustains combined envelope");
    fx->getStateInformation(state);
    fx->reset();
    render(0, 0);
    check(source("env_1") == 0 && source("env_2") == 0, "reset clears held envelopes");
    fx->loadInitPreset();
    fx->setStateInformation(state.getData(), static_cast<int>(state.getSize()));
    check(controls.at("env_2_trigger_source")->value() == 2 && controls.at("env_10_trigger_source")->value() == 1 &&
          controls.at("env_1_analog")->value() == 1 && fx->getModulationConnections().size() == 3,
          "recall envelope triggers and routes");

    auto wheel = [&](const String& id) -> AudioProcessorParameter& {
      for (auto* parameter : fx->getParameters())
        if (auto* bridge = dynamic_cast<ValueBridge*>(parameter); bridge && bridge->paramID == id)
          return *bridge;
      throw std::runtime_error("missing wheel parameter");
    };
    auto& pitch = wheel("pitch_wheel");
    auto& mod = wheel("mod_wheel");
    check(pitch.isAutomatable() && mod.isAutomatable() && pitch.getDefaultValue() == 0.5f &&
          mod.getDefaultValue() == 0, "automatable wheels");

    // Measure a steady 750 Hz tone through an actual low-pass slot. An
    // octave bend should open it just as far as playing the octave above.
    fx->loadInitPreset();
    fx->valueChanged("fx_slot_1_type", vital::constants::kFilterFx + 1);
    fx->valueChanged("fx_slot_1_filter_fx_keytrack", 1);
    fx->valueChanged("fx_slot_1_filter_fx_resonance", 0);
    fx->valueChanged("pitch_bend_range", 12);
    fx->prepareToPlay(48000, 513);
    auto filtered = [&] {
      for (int block = 0; block < 32; ++block) {
        for (int i = 0; i < 128; ++i) {
          const float sample = 0.1f * std::sin(i * MathConstants<float>::twoPi / 64);
          for (int channel = 0; channel < 2; ++channel) short_block.setSample(channel, i, sample);
        }
        fx->processBlock(short_block, midi);
      }
      return short_block.getRMSLevel(0, 0, 128);
    };
    const float middle = filtered();
    pitch.setValue(1);
    const float automated = filtered();
    pitch.setValue(0.5f);
    midi.addEvent(MidiMessage::noteOn(1, 60, 1.0f), 0);
    midi.addEvent(MidiMessage::noteOn(2, 72, 1.0f), 0);
    const float octave = filtered();
    midi.addEvent(MidiMessage::noteOff(2, 72), 0);
    const float back = filtered();
    midi.addEvent(MidiMessage::pitchWheel(1, 16383), 0);
    const float bent = filtered();
    check(octave > middle * 1.5f && std::abs(back - middle) < 0.0001f &&
          std::abs(bent - octave) < 0.0001f && std::abs(automated - octave) < 0.0001f,
          "Filter Key Track follows automation without MIDI, held notes and MIDI pitch bend");

    fx->loadInitPreset();
    fx->valueChanged("global_output", 0);
    fx->valueChanged("env_2_trigger_source", 1);
    fx->valueChanged("env_2_release", 0.25f);
    fx->valueChanged("follower_tap", 1);
    fx->valueChanged("follower_attack", 0.1f);
    check(fx->connectModulation("env_2", "global_output") &&
          fx->connectModulation("audio_follower", "macro_control_1"), "output and follower routes");
    fx->valueChanged("modulation_1_amount", 1);
    fx->prepareToPlay(48000, 513);
    fx->getStateInformation(state);
    fx->loadInitPreset();
    fx->setStateInformation(state.getData(), static_cast<int>(state.getSize()));
    render(0.5f, -0.5f);
    check(audio.getMagnitude(0, 513) == 0 && source("audio_follower") > 0.49f,
          "recalled gate starts silent while Post FX hears the mix");
    midi.addEvent(MidiMessage::noteOn(1, 60, 1.0f), 203);
    check(render(0.5f, -0.5f) > 0.499f && audio.getMagnitude(0, 203) == 0 &&
          audio.getSample(1, 267) < -0.499f, "MIDI opens the stereo output at the note");
    midi.addEvent(MidiMessage::noteOff(1, 60), 21);
    check(render(0.5f, -0.5f) == 0, "output closes at the end of release");
    fx->valueChanged("global_output", 1);
    fx->valueChanged("modulation_1_amount", -1);
    fx->reset();
    midi.addEvent(MidiMessage::noteOn(1, 60, 1.0f), 203);
    check(render(0.5f, -0.5f) < 0.001f && audio.getSample(0, 202) == 0.5f, "negative envelope ducks output");
    fx->valueChanged("bypass", 1);
    check(render(0.5f, -0.5f) == 0.5f, "bypass ignores Global output");

    fx->loadInitPreset();
    fx->valueChanged("global_output", 0);
    fx->valueChanged("macro_control_2", 0.5f);
    check(fx->connectModulation("mod_wheel", "global_output") &&
          fx->connectModulation("pitch_wheel", "macro_control_2"), "wheel routes");
    fx->valueChanged("modulation_1_amount", 1);
    fx->valueChanged("modulation_2_amount", 1);
    fx->prepareToPlay(48000, 513);
    auto settle = [&] {
      for (int i = 0; i < 10; ++i) render(0.5f, -0.5f);
      return render(0.5f, -0.5f);
    };
    check(settle() == 0 && source("macro_control_2") == 0.5f, "wheel defaults");
    midi.addEvent(MidiMessage::controllerEvent(1, 1, 127), 73);
    midi.addEvent(MidiMessage::pitchWheel(1, 0), 73);
    check(settle() > 0.499f && source("macro_control_2") < 0.001f, "CC1 and bipolar pitch bend");
    midi.addEvent(MidiMessage::controllerEvent(1, 121, 0), 0);
    check(settle() < 0.001f && std::abs(source("macro_control_2") - 0.5f) < 0.001f, "reset controllers");
    midi.addEvent(MidiMessage::controllerEvent(1, 1, 127), 0);
    settle();
    fx->reset();
    render(0.5f, -0.5f);
    check(audio.getMagnitude(0, 513) == 0, "host reset clears previous wheel modulation");
    mod.setValue(0.75f);
    pitch.setValue(0.25f);
    auto checkSliders = [&] {
      check(std::abs(settle() - 0.375f) < 0.001f && std::abs(source("macro_control_2") - 0.25f) < 0.001f,
            "wheel automation drives both routes without MIDI");
    };
    checkSliders();
    midi.addEvent(MidiMessage::controllerEvent(1, 1, 0), 0);
    check(settle() < 0.001f, "MIDI takes over from automation");
    fx->getStateInformation(state);
    fx->loadInitPreset();
    fx->setStateInformation(state.getData(), static_cast<int>(state.getSize()));
    fx->prepareToPlay(48000, 513);
    checkSliders();

    for (const std::string prefix : { "bus_1_", "" }) {
      fx->loadInitPreset();
      fx->valueChanged("parallel_enabled", 1);
      fx->valueChanged(prefix + "fx_slot_1_type", vital::constants::kSpectralGate + 1);
      fx->valueChanged(prefix + "fx_slot_1_spectral_gate_fft_size", 0);
      fx->valueChanged(prefix + "fx_slot_1_spectral_gate_mix", 0);
      fx->prepareToPlay(48000, 513);
      check(fx->getLatencySamples() == 256, "report the longer chain");
      fx->valueChanged("follower_lookahead", 2);
      fx->prepareToPlay(48000, 513);
      check(fx->getLatencySamples() == 352, "add lookahead once to the longer chain");
      render(0, 0);
      audio.clear();
      audio.setSample(0, 7, 0.5f);
      fx->processBlock(audio, midi);
      for (int i = 0; i < 513; ++i)
        check(std::abs(audio.getSample(0, i) - (i == 359 ? 0.5f : 0.0f)) < 0.0001f, "time-aligned blend");
      fx->valueChanged("follower_lookahead", 0);
      fx->valueChanged("parallel_enabled", 0);
      render(0, 0);
      check(fx->getLatencySamples() == (prefix.empty() ? 256 : 0), "ignore disabled parallel latency");
    }

    fx->loadInitPreset();
    fx->ensureEffectSlots(0, 21);
    fx->valueChanged("fx_slot_1_type", vital::constants::kMidSideSplitter + 1);
    fx->valueChanged("fx_slot_21_split_parent", 1);
    fx->valueChanged("fx_slot_21_split_branch", 1);
    fx->valueChanged("fx_slot_21_type", vital::constants::kUtility + 1);
    fx->connectModulation("macro_control_16", "fx_slot_21_utility_output_gain");
    fx->valueChanged("modulation_1_amount", -6.0206f / 48.0f);
    fx->valueChanged("macro_control_16", 1);
    fx->prepareToPlay(48000, 513);
    for (int i = 0; i < 24; ++i) render(0.5f, 0);  // Let Utility's gain settle.
    check(std::abs(render(0.5f, 0) - 0.375f) < 0.001f && std::abs(audio.getSample(1, 512) - 0.125f) < 0.001f,
          "Macro 16 adjusts Side gain and leaves Mid alone");
    // The same Utility now attenuates only the high band. Sweep the
    // crossover past the test tone using a macro.
    fx->valueChanged("fx_slot_1_type", vital::constants::kTwoBandSplitter + 1);
    fx->valueChanged("fx_slot_1_split_two_crossover", 200);
    fx->connectModulation("macro_control_1", "fx_slot_1_split_two_crossover");
    fx->valueChanged("modulation_2_amount", 0.25f);
    fx->prepareToPlay(48000, 513);
    auto toneLevel = [&](double inputHz, double outputHz) {
      double re = 0, im = 0;
      AudioBuffer<float> block(2, 480);
      for (int pass = 0; pass < 24; ++pass) {
        for (int i = 0; i < 480; ++i) {
          const float sample = 0.25f * std::sin(i * MathConstants<double>::twoPi * inputHz / 48000);
          block.setSample(0, i, sample);
          block.setSample(1, i, sample);
        }
        fx->processBlock(block, midi);
        if (pass < 16) continue;
        for (int i = 0; i < 480; ++i) {
          const auto phase = i * MathConstants<double>::twoPi * outputHz / 48000;
          re += block.getSample(0, i) * std::cos(phase);
          im += block.getSample(0, i) * std::sin(phase);
        }
      }
      return std::hypot(re, im) / (240 * 8);
    };
    const float attenuated = toneLevel(1000, 1000);
    fx->valueChanged("macro_control_1", 1);
    const float unattenuated = toneLevel(1000, 1000);
    check(std::abs(attenuated - 0.125f) < 0.002f && std::abs(unattenuated - 0.25f) < 0.002f,
          "modulated two-band crossover");
    fx->disconnectModulation("macro_control_1", "fx_slot_1_split_two_crossover");
    fx->disconnectModulation("macro_control_16", "fx_slot_21_utility_output_gain");
    fx->valueChanged("fx_slot_1_type", vital::constants::kMidSideSplitter + 1);
    fx->valueChanged("fx_slot_21_type", vital::constants::kSpectralGate + 1);
    fx->valueChanged("fx_slot_21_spectral_gate_fft_size", 0);
    fx->valueChanged("fx_slot_21_spectral_gate_mix", 0);
    fx->prepareToPlay(48000, 513);
    render(0, 0);
    audio.clear();
    audio.setSample(0, 7, 0.5f);
    fx->processBlock(audio, midi);
    check(fx->getLatencySamples() == 256 && std::abs(audio.getSample(0, 263) - 0.5f) < 0.0001f &&
          audio.getMagnitude(1, 0, 513) < 0.0001f, "align Mid to delayed Side");
    fx->valueChanged("fx_slot_1_enabled", 0);
    check(render(0.5f, 0) == 0.5f && fx->getLatencySamples() == 0, "bypass the whole splitter");

    fx->valueChanged("fx_slot_1_enabled", 1);
    fx->valueChanged("fx_slot_1_type", vital::constants::kThreeBandSplitter + 1);
    fx->valueChanged("fx_slot_21_type", vital::constants::kFrequencyShifter + 1);
    fx->valueChanged("fx_slot_21_frequency_shifter_shift", -500);
    fx->prepareToPlay(48000, 513);
    // Send 600 Hz into the 300–1200 Hz band. Measure just the shifted 100 Hz tone.
    const double open = toneLevel(600, 100);
    fx->valueChanged("fx_slot_1_split_three_limit_mid", 1);
    const double limited = toneLevel(600, 100);
    std::cout << "Shifted 100 Hz amplitude " << open << ", limited " << limited << '\n';
    check(open > 0.1 && limited < open * 0.02, "limit post-shift spill below the lower crossover");
    const auto preset = fx->fxBusPreset(0);
    String error;
    check(fx->loadFxBusPreset(1, preset, error) && fx->fxBusPreset(1) == preset, "parallel splitter preset");
    auto invalid = preset;
    invalid["slots"][20]["parent"] = 21;
    check(!fx->loadFxBusPreset(1, invalid, error) && fx->fxBusPreset(1) == preset, "reject a loop before changing the chain");
    fx->getStateInformation(state);
    fx->loadInitPreset();
    fx->setStateInformation(state.getData(), static_cast<int>(state.getSize()));
    check(fx->fxBusPreset(0) == preset, "restore splitter routing and filters");
    {
      const std::string target = "bus_1_fx_slot_21_frequency_shifter_shift";
      check(fx->assignFxParameterToAutomationSlot(target) >= 0, "assign child automation");
      fx->getStateInformation(state);
      auto fresh = std::make_unique<SynthPlugin>();
      fresh->setStateInformation(state.getData(), static_cast<int>(state.getSize()));
      check(fresh->fxBusPreset(1) == preset && fresh->fxAutomationSlotNameForParameter(target).isNotEmpty(),
            "restore parameters and automation into a new splitter");
      auto* original = fresh->getControls().at(target);
      fresh->valueChanged("bus_1_fx_slot_21_type", vital::constants::kUtility + 1);
      fresh->valueChanged("bus_1_fx_slot_21_type", vital::constants::kFrequencyShifter + 1);
      check(fresh->getControls().at(target) == original && original->value() == -500,
            "switching effects preserves automation targets");
    }
    editor.reset(fx->createEditor());
    StringArray titles;
    for (auto* control : static_cast<SynthEditor*>(editor.get())->getKeyboardFocusOrder())
      titles.add(control->getTitle());
    check(titles.contains("Add mid band effect") && titles.contains("Slot 1 Mid band 1 (Frequency Shifter)") &&
          !titles.contains("Slot 2 (Frequency Shifter)"), "branch controls in Tab order once per chain");
    editor.reset();

    auto full = preset;
    const nlohmann::json utility = { { "effect", "utility" }, { "enabled", true }, { "parameters", nlohmann::json::object() } };
    for (int i = 1; i < 20; ++i) full["slots"][i] = utility;
    auto child = utility;
    child["parent"] = 1;
    child["branch"] = 1;
    for (int i = 0; i < 4; ++i) full["slots"].push_back(child);
    check(fx->loadFxBusPreset(0, full, error) && fx->fxBusPreset(0).at("slots").size() == 25,
          "five child effects leave nineteen slots after the splitter");
    full["slots"].push_back(child);
    check(!fx->loadFxBusPreset(0, full, error), "reject a sixth child");

    fx->loadInitPreset();
    auto layout = fx->getBusesLayout();
    layout.inputBuses.getReference(0) = layout.outputBuses.getReference(0) = AudioChannelSet::mono();
    check(fx->setBusesLayout(layout), "mono layout");
    fx->prepareToPlay(48000, 37);
    AudioBuffer<float> mono(1, 37);
    FloatVectorOperations::fill(mono.getWritePointer(0), 0.25f, mono.getNumSamples());
    fx->processBlock(mono, midi);
    check(mono.getSample(0, 36) == 0.25f, "mono unity");
  }
}

int main() {
  ScopedJuceInitialiser_GUI gui;
  try {
    run();
    testSidechain();
    std::cout << "Atlas FX passed\n";
    return 0;
  }
  catch (const std::exception& error) {
    std::cerr << "Atlas FX failed: " << error.what() << '\n';
    return 1;
  }
}
