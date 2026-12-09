#pragma once

// Regression tests for the problems the 2026-10-14 audit confirmed: voice
// allocation with arpeggiator tails, MIDI learn, state restore and the host's
// view of changes. Included into macro_modulation_tests.cpp.

#include "load_save.h"
#include "../src/common/multisample/decentsampler_parser.h"
#include "preset_preview.h"
#include "json_scan.h"
#include "wave_line_source.h"
#include "wavetable_group.h"
#include "convolution_reverb_module.h"
#include "screen_reader_speech.h"
#include "../src/synthesis/utilities/value_switch.h"

#include <chrono>
#include <filesystem>
#include <thread>

namespace {
  bool hasMapping(const std::vector<std::pair<int, std::string>>& mappings, int controller, const std::string& name) {
    for (const auto& mapping : mappings)
      if (mapping.first == controller && mapping.second == name)
        return true;
    return false;
  }

  // Points Atlas.config at a temporary copy of the user's, so these tests
  // never write the real one.
  struct TemporaryConfig {
    TemporaryFile file { ".config" };
    explicit TemporaryConfig(json contents = LoadSave::getConfigJson()) {
      if (!contents.is_object())
        contents = json::object();
      file.getFile().replaceWithText(contents.dump());
      LoadSave::setConfigFileForTesting(file.getFile());
    }
    ~TemporaryConfig() { LoadSave::setConfigFileForTesting({}); }
    String text() const { return file.getFile().loadFileAsString(); }
  };

  struct TemporaryDirectory {
    File directory = File::getSpecialLocation(File::tempDirectory).getNonexistentChildFile("atlas-test", {}, false);
    TemporaryDirectory() { directory.createDirectory(); }
    ~TemporaryDirectory() { directory.deleteRecursively(); }
  };

  // Each arpeggiator note-off ends its own note. It used to release every
  // voice of that pitch again, restarting tails that were already fading, so
  // they rang many times their Release and filled the voice pool.
  void testArpeggiatorTailsEndAfterTheirRelease() {
    SynthPlugin synth;
    prepare(synth);
    auto& controls = synth.getControls();
    for (int slot = 1; slot <= vital::kNumOscillators; ++slot)
      controls.at("osc_" + std::to_string(slot) + "_on")->set(slot == 1 ? 1.0f : 0.0f);
    controls.at("env_1_release")->set(std::pow(0.5f, 0.25f));  // half a second
    controls.at("arp_1_on")->set(1.0f);
    controls.at("arp_1_time_mode")->set(1.0f);
    controls.at("arp_1_free_rate")->set(8.0f);  // eight steps a second, all one pitch
    MidiBuffer hold;
    hold.addEvent(MidiMessage::noteOn(1, 60, 1.0f), 0);
    renderMidi(synth, hold);
    MidiBuffer empty;
    int most = 0;
    for (int i = 0; i < 1500; ++i) {  // four seconds
      renderMidi(synth, empty);
      most = std::max(most, synth.getEngine()->getNumActiveVoices());
    }
    // About 8 notes a second each ringing half a second, against the whole
    // pool when every note-off restarted the older tails.
    expect(most <= 10, "arpeggiator tails end after their Release (" + std::to_string(most) + " voices at most)");

    controls.at("arp_1_on")->set(0.0f);
    MidiBuffer release;
    release.addEvent(MidiMessage::noteOff(1, 60), 0);
    renderMidi(synth, release);
    int blocks = 0;
    while (synth.getEngine()->getNumActiveVoices() > 0 && blocks < 3000) {
      renderMidi(synth, empty);
      ++blocks;
    }
    expect(blocks * 128 < 48000, "the last tail ends within a second of the arpeggiator stopping (" +
                                     std::to_string(blocks * 128 / 48) + " ms)");
  }

  // Each slot's arpeggiator notes count against the voice limit on their own,
  // so several slots' tails can fill the whole pool. A key on a slot the
  // arpeggiator does not play must still sound, and releasing a key at the
  // voice limit there (Kill override, legato off) used to hand a voice that
  // did not exist to the audio thread.
  void testKeyboardNotesSurviveAFullVoicePool() {
    // The pool holds every voice, made in pairs; the seven arpeggiated slots'
    // tails together must overfill it.
    static constexpr int kPool = (vital::kMaxPolyphony + 1) / 2 * 2;
    static constexpr int kVoices = (kPool + vital::kNumOscillators - 2) / (vital::kNumOscillators - 1);
    SynthPlugin synth;
    prepare(synth);
    auto& controls = synth.getControls();
    for (int slot = 1; slot <= vital::kNumOscillators; ++slot)
      controls.at("osc_" + std::to_string(slot) + "_on")->set(1.0f);
    controls.at("polyphony")->set(static_cast<float>(kVoices));
    controls.at("env_1_release")->set(std::pow(16.0f, 0.25f));  // sixteen seconds
    controls.at("arp_1_on")->set(1.0f);
    controls.at("arp_1_time_mode")->set(1.0f);
    controls.at("arp_1_free_rate")->set(16.0f);
    controls.at("arp_1_destination_osc_8")->set(0.0f);  // oscillator 8 plays from the keyboard
    MidiBuffer keys;
    for (int key = 0; key < kVoices; ++key)
      keys.addEvent(MidiMessage::noteOn(1, 52 + key, 1.0f), 0);
    renderMidi(synth, keys);
    MidiBuffer empty;
    for (int i = 0; i < 2000 && synth.getEngine()->getNumActiveVoices() < kPool; ++i)
      renderMidi(synth, empty);
    expect(synth.getEngine()->getNumActiveVoices() == kPool, "arpeggiator tails fill the voice pool");

    const int extra_key = 52 + kVoices;  // above the held keys
    MidiBuffer one_more;
    one_more.addEvent(MidiMessage::noteOn(1, extra_key, 1.0f), 0);
    renderMidi(synth, one_more);
    expect(synth.getEngine()->getNumPressedNotes() == kVoices + 1, "a key pressed with the pool full is played (" +
           std::to_string(synth.getEngine()->getNumPressedNotes()) + " pressed, " +
           std::to_string(synth.getEngine()->getNumActiveVoices()) + " voices)");
    MidiBuffer release;
    release.addEvent(MidiMessage::noteOff(1, extra_key), 0);
    renderMidi(synth, release);
    for (int i = 0; i < 10; ++i)
      renderMidi(synth, empty);
    expect(synth.getEngine()->getNumPressedNotes() == kVoices, "releasing it returns to the held keys (" +
           std::to_string(synth.getEngine()->getNumPressedNotes()) + " pressed)");
    expect(synth.getEngine()->getNumActiveVoices() >= kPool - 1, "the pool stays in use and nothing breaks");
  }

  // A MIDI-learn mapping in Atlas.config, which every Atlas build shares,
  // could name a parameter that is no longer a control (the fixed Sample,
  // Granular, Spectral and Noise sources became slots 5-8). Its controller
  // then crashed the audio thread; a malformed entry made the plugin throw.
  void testStaleMidiLearnMappingsAreTranslatedOrDropped() {
    json data = LoadSave::getConfigJson();
    if (!data.is_object())
      data = json::object();
    // Atlas reads the config only once its library folder exists, which a
    // machine without Atlas installed lacks.
    TemporaryDirectory library;
    data["data_directory"] = library.directory.getFullPathName().toStdString();
    data["midi_learn"] = json::array({
      { { "source", 21 }, { "destinations", json::array({ { { "destination", "sample_level" } } }) } },
      { { "source", 22 }, { "destinations", json::array({ { { "destination", "osc_5_sample_level" } } }) } },
      { { "source", "twenty" }, { "destinations", 7 } },
      { { "source", 23 }, { "destinations", json::array({ { { "destination", 5 } },
                                                          { { "destination", "osc_1_tune" } } }) } } });
    TemporaryConfig config(data);
    {
      SynthPlugin synth;  // reads the config while it is built
      prepare(synth);
      const auto mappings = synth.midiLearnMappings();
      expect(hasMapping(mappings, 21, "osc_5_level"), "a fixed-source mapping drives its slot control");
      expect(hasMapping(mappings, 23, "osc_1_tune"), "valid mappings load");
      expect(mappings.size() == 2, "mappings to nothing are dropped (" + std::to_string(mappings.size()) + " left)");

      MidiBuffer controllers;
      controllers.addEvent(MidiMessage::controllerEvent(1, 21, 127), 0);
      controllers.addEvent(MidiMessage::controllerEvent(1, 22, 64), 1);
      renderMidi(synth, controllers);
      close(synth.getControls().at("osc_5_level")->value(), vital::Parameters::getDetails("osc_5_level").max,
            "the translated mapping follows its controller");
      synth.valueChanged("osc_5_sample_level", 1.0f);
      synth.valueChanged("sample_level", 1.0f);
      expect(synth.getControls().count("osc_5_sample_level") == 0 && synth.getControls().count("sample_level") == 0,
             "a name that is no control changes nothing and is never added");
    }
  }

  // Completing a MIDI learn happens on the audio thread, which must not touch
  // files: the mapping is handed over and follows the controller at once; the
  // message thread adds it to the map and saves the config.
  void testMidiLearnSavesOffTheAudioThread() {
    json data = LoadSave::getConfigJson();
    if (data.is_object())
      data.erase("midi_learn");
    TemporaryConfig config(data);
    {
      SynthPlugin synth;
      prepare(synth);
      const String before = config.text();
      synth.armMidiLearn("osc_1_tune");
      MidiBuffer up;
      up.addEvent(MidiMessage::controllerEvent(1, 16, 127), 0);
      renderMidi(synth, up);
      expect(config.text() == before, "the audio thread writes no file when a learn completes");
      const auto& tune = vital::Parameters::getDetails("osc_1_tune");
      close(synth.getControls().at("osc_1_tune")->value(), tune.max, "the learned control follows at once");
      MidiBuffer down;
      down.addEvent(MidiMessage::controllerEvent(1, 16, 0), 0);
      renderMidi(synth, down);
      close(synth.getControls().at("osc_1_tune")->value(), tune.min, "and keeps following before it is saved");

      expect(hasMapping(synth.midiLearnMappings(), 16, "osc_1_tune"), "the message thread adds the mapping");
      expect(config.text().contains("osc_1_tune"), "and saves it");
      synth.clearMidiLearn("osc_1_tune");
      expect(synth.midiLearnMappings().empty() && !config.text().contains("osc_1_tune"), "removing it saves too");

      synth.armMidiLearn("not_a_parameter");
      expect(synth.midiLearnArmedName().empty(), "only a control can be learned");
    }
  }

  // Restoring a patch builds each slot's saved type before connecting its
  // routes. A route into the type's own parameter used to be dropped (and
  // lost on the next save), and one into the slot's level was plugged into
  // the module that was then replaced, so it did nothing.
  void testRestoredRoutesReachTheSlotType() {
    auto plugged = [](SynthPlugin& synth, const std::string& destination) {
      vital::ValueSwitch* modulation = synth.getEngine()->getMonoModulationSwitch(destination);
      return modulation != nullptr && modulation->value() >= 0.5f;
    };
    juce::MemoryBlock state;
    {
      SynthPlugin synth;
      prepare(synth);
      synth.valueChanged("osc_1_type", float(vital::source_types::kGranular));
      connect(synth, "lfo_1", "osc_1_granular_density", 0.9f);
      connect(synth, "lfo_1", "osc_1_level", 0.9f);
      synth.getStateInformation(state);

      // The same in the editor: the slot changes type under a level route.
      synth.valueChanged("osc_1_type", float(vital::source_types::kSample));
      expect(synth.getConnectionIndex("lfo_1", "osc_1_level") >= 0, "a level route stays across a type change");
      expect(plugged(synth, "osc_1_level"), "and reaches the new type");
    }
    SynthPlugin restored;
    prepare(restored);
    restored.setStateInformation(state.getData(), int(state.getSize()));
    expect(restored.getConnectionIndex("lfo_1", "osc_1_granular_density") >= 0,
           "a route into the type's own parameter survives a restore");
    expect(plugged(restored, "osc_1_granular_density"), "and is connected");
    expect(restored.getConnectionIndex("lfo_1", "osc_1_level") >= 0, "a route into the slot's level survives");
    expect(plugged(restored, "osc_1_level"), "and is connected to the restored type");
    juce::MemoryBlock saved;
    restored.getStateInformation(saved);
    expect(saved.toString().contains("osc_1_granular_density"), "the next save keeps the route");
  }

  // A host restoring state (a preset, undo) pauses processing, and note-offs
  // sent meanwhile never arrive. Held notes are released, so neither a note
  // nor an arpeggio hangs on into the new patch.
  void testHostStateRestoreReleasesHeldNotes() {
    for (bool arp : { false, true }) {
      SynthPlugin synth;
      prepare(synth);
      auto& controls = synth.getControls();
      controls.at("env_1_release")->set(std::pow(0.2f, 0.25f));
      if (arp) {
        controls.at("arp_1_on")->set(1.0f);
        controls.at("arp_1_time_mode")->set(1.0f);
        controls.at("arp_1_free_rate")->set(8.0f);
      }
      juce::MemoryBlock state;
      synth.getStateInformation(state);
      MidiBuffer on;
      on.addEvent(MidiMessage::noteOn(1, 60, 1.0f), 0);
      renderMidi(synth, on);
      MidiBuffer empty;
      for (int i = 0; i < 40; ++i)
        renderMidi(synth, empty);
      expect(synth.getEngine()->getNumActiveVoices() > 0, "the note plays");
      synth.setStateInformation(state.getData(), int(state.getSize()));  // its note-off is lost
      for (int i = 0; i < 1500; ++i)
        renderMidi(synth, empty);
      expect(synth.getEngine()->getNumActiveVoices() == 0,
             std::string(arp ? "an arpeggio" : "a note") + " held across a host restore ends");
    }
  }

  struct StateChangeCounter : public AudioProcessorListener {
    int changes = 0;
    void audioProcessorParameterChanged(AudioProcessor*, int, float) override { }
    void audioProcessorChanged(AudioProcessor*, const ChangeDetails& details) override {
      if (details.nonParameterStateChanged)
        ++changes;
    }
  };

  // Preset loads and edits the host has no parameter for (effects, routes,
  // wavetables) never told the host the project changed, so it did not offer
  // to save them. A state the host restores is not such a change.
  void testUserEditsMarkTheHostProjectChanged() {
    SynthPlugin synth;
    prepare(synth);
    juce::MemoryBlock state;
    synth.getStateInformation(state);
    TemporaryFile preset(".atp");
    preset.getFile().replaceWithText(state.toString());
    StateChangeCounter counter;
    synth.addListener(&counter);
    auto changes = [&](const std::function<void()>& action) {
      counter.changes = 0;
      action();
      MessageManager::getInstance()->runDispatchLoopUntil(40);
      return counter.changes;
    };
    expect(changes([&] { synth.setStateInformation(state.getData(), int(state.getSize())); }) == 0,
           "a host restore is not a change to save");
    expect(changes([&] { synth.parameterChanged("fx_slot_1_enabled", 0.0f); }) == 1,
           "an edit to a control the host does not see marks the project (once)");
    expect(changes([&] { synth.connectModulation("lfo_1", "osc_1_level"); }) == 1, "a new route marks it");
    expect(changes([&] {
      std::string error;
      synth.loadFromFile(preset.getFile(), error);
    }) == 1, "a preset load marks it");
    expect(changes([&] { synth.parameterChanged("osc_1_level", 0.4f); }) == 0,
           "a host parameter needs no mark: the host saw the edit");
    synth.removeListener(&counter);
  }

  // The editor's first timer tick rebuilt every row it had just built, since
  // the glide setting it compares with was never recorded.
  void testEditorFirstTickKeepsItsRows() {
    // Silent until the editor is gone, so nothing reaches the screen reader.
    struct SilentSpeech {
      SilentSpeech() { atlas::speech::setObserverForTesting([](const String&) {}); }
      ~SilentSpeech() { atlas::speech::setObserverForTesting({}); }
    } silent_speech;
    SynthPlugin synth;
    SynthEditor editor(synth);
    std::vector<Component*> rows;
    std::function<void(Component&)> collect = [&](Component& component) {
      if (component.getTitle().isNotEmpty())
        rows.push_back(&component);
      for (auto* child : component.getChildren())
        collect(*child);
    };
    collect(editor);
    const auto before = rows;
    editor.pollStateNow();
    rows.clear();
    collect(editor);
    expect(!before.empty() && rows == before, "the first timer tick keeps the rows the editor opened with");
  }

  // Preset metadata is read from shared banks and downloads. Bytes that are
  // not UTF-8 reached a juce::String unchecked and overflowed its buffer, and
  // later stopped the scan's index dump; real names keep reading as before.
  void testPresetMetadataReadsOnlyValidUtf8() {
    auto presetFile = [](const std::string& text) {
      auto file = std::make_unique<TemporaryFile>(".atp");
      file->getFile().replaceWithData(text.data(), text.size());
      return file;
    };
    const std::string padding = ",\"settings\":{\"pad\":\"" + std::string(6000, 'x') + "\"}}";

    const std::string bad(40, '\xff');
    auto hostile = presetFile("{\"author\":\"" + bad + "\",\"preset_name\":\"" + bad + "\",\"preset_style\":\"" + bad +
                              "\",\"preset_tags\":[\"" + bad + "\"]" + padding);
    expect(LoadSave::getAuthorFromFile(hostile->getFile()).isEmpty() &&
           LoadSave::getPresetNameFromFile(hostile->getFile()).isEmpty() &&
           LoadSave::getStyleFromFile(hostile->getFile()).isEmpty() &&
           LoadSave::getTagsFromFile(hostile->getFile()).isEmpty(),
           "preset metadata that is not UTF-8 reads as empty");

    const String author = String(CharPointer_UTF8("Zo\xc3\xab \xe6\x9d\xb1\xe4\xba\xac"));
    const std::string utf8_author = author.toStdString();
    auto legit = presetFile("{\"author\":\"" + utf8_author + "\",\"comments\":\"" + utf8_author + "\"," +
                            "\"preset_name\":\"Caf\\u00e9 \\\"Lead\\\"\"," +
                            "\"preset_style\":\"Bass\",\"preset_tags\":[\"Warm\", \"" + utf8_author + "\"]" + padding);
    expect(LoadSave::getAuthorFromFile(legit->getFile()) == author &&
           LoadSave::getPresetNameFromFile(legit->getFile()) == String(CharPointer_UTF8("Caf\xc3\xa9 \"Lead\"")) &&
           LoadSave::getStyleFromFile(legit->getFile()) == "Bass" &&
           LoadSave::getTagsFromFile(legit->getFile()) == "Warm, " + author &&
           LoadSave::getPresetStringField(legit->getFile(), "comments") == author,
           "accented and non-Latin preset metadata reads as written");

    auto author_later = presetFile("{\"comments\":\"\",\"author\":\"" + utf8_author + "\"" + padding);
    expect(LoadSave::getAuthorFromFile(author_later->getFile()) == author, "an author after other keys reads as written");
  }

  // The scan reads presets on a thread with about half a megabyte of stack,
  // and the JSON parser recursed once per bracket: a preset nested a few
  // thousand levels deep crashed the host at every scan, or when loaded.
  void testDeeplyNestedPresetIsRefused() {
    // No metadata key and no settings, so every reader parses the whole file.
    const std::string deep = "{\"a\":" + std::string(20000, '[') + std::string(20000, ']') + "}";
    TemporaryFile file(".atp");
    file.getFile().replaceWithText(deep);
    SynthPlugin synth;
    String author = "unread";
    String comments = "unread";
    bool loaded = true;
    std::string error;
    // A std::thread has the scan thread's stack.
    std::thread scan([&] {
      author = LoadSave::getAuthorFromFile(file.getFile());
      comments = LoadSave::getPresetStringField(file.getFile(), "comments");
      loaded = synth.loadFromFile(file.getFile(), error);
    });
    scan.join();
    expect(author.isEmpty() && comments.isEmpty(), "the scan refuses a preset nested 20000 levels deep");
    expect(!loaded && error == "Preset file is corrupted.", "loading a preset nested 20000 levels deep fails cleanly");

    const auto nested = [](int depth) { return std::string(depth, '[') + std::string(depth, ']'); };
    expect(atlas::json_scan::depthWithinLimit(nested(atlas::json_scan::kMaxDepth)) &&
           !atlas::json_scan::depthWithinLimit(nested(atlas::json_scan::kMaxDepth + 1)) &&
           atlas::json_scan::depthWithinLimit("[\"" + std::string(500, '[') + "\\\"\"]"),
           "the depth check counts brackets outside strings only");
  }

  // IR packs ship in banks, and the IR worker's std::thread, with the scan
  // thread's small stack, parsed an .atpir with no depth limit.
  void testDeeplyNestedIrIsRefused() {
    using Module = vital::ConvolutionReverbModule;
    TemporaryFile file("." + String(vital::kIrExtension));
    file.getFile().replaceWithText("{\"a\":" + String::repeatedString("[", 20000) + String::repeatedString("]", 20000) + "}");
    Module module("", nullptr, true);
    const uint64_t request = module.requestIrFile(file.getFile());
    Module::IrLoadResult result = Module::IrLoadResult::loading;
    for (int attempt = 0; attempt < 2000 && result == Module::IrLoadResult::loading; ++attempt) {
      const auto status = module.irLoadStatus();
      if (status.request == request)
        result = status.result;
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    expect(result == Module::IrLoadResult::failed && !module.hasCustomIr(),
           "an IR file nested 20000 levels deep fails to load");

    // The String oscillator's body reads IR files through the same reader, so
    // it has the same limits. On a thread with the scan's stack, the deep file
    // crashes any reader without the depth check.
    Module::IrData ir;
    ir.sample_rate = 48000;
    ir.left.resize(8192);
    ir.left[640] = 1.0f;
    const std::string ir_text = Module::irToJson(ir).dump();
    TemporaryFile body("." + String(vital::kIrExtension));
    body.getFile().replaceWithText(ir_text);
    // The same IR padded with spaces to one byte over the size limit.
    TemporaryFile oversized("." + String(vital::kIrExtension));
    {
      FileOutputStream out(oversized.getFile());
      out.write(ir_text.data(), ir_text.size());
      const std::string spaces(1 << 20, ' ');
      for (juce::int64 left = Module::kMaxIrFileBytes + 1 - juce::int64(ir_text.size()); left > 0;) {
        const size_t chunk = size_t(std::min<juce::int64>(left, juce::int64(spaces.size())));
        out.write(spaces.data(), chunk);
        left -= juce::int64(chunk);
      }
    }
    SynthPlugin synth;
    bool loads_valid = false;
    bool loads_deep = true;
    bool loads_oversized = true;
    std::thread load([&] {
      loads_valid = synth.loadStringBodyFile(0, body.getFile());
      loads_deep = synth.loadStringBodyFile(0, file.getFile());
      loads_oversized = synth.loadStringBodyFile(0, oversized.getFile());
    });
    load.join();
    expect(loads_valid && !loads_deep && !loads_oversized,
           "a String body loads an IR file and refuses one nested 20000 levels deep or over the size limit");
  }

  // A bank unpacked into the library can carry folder links to '.', and the
  // scans followed them for ever. Links to folders elsewhere still count.
  void testLibraryScanSkipsLinkCycles() {
    const File root = File::getSpecialLocation(File::tempDirectory)
                          .getNonexistentChildFile("atlas-link-cycles", {}, false);
    const File library = root.getChildFile("Library");
    const File elsewhere = root.getChildFile("Elsewhere");
    library.createDirectory();
    elsewhere.createDirectory();
    library.getChildFile("Here.atp").replaceWithText("{}");
    elsewhere.getChildFile("There.atp").replaceWithText("{}");
    const File sub = library.getChildFile("Sub");
    sub.createDirectory();
    // Links back into the library: an absolute one, a relative one to '.' as
    // an unpacked archive leaves, one to a parent folder and a chain through
    // another link. Two links reach Elsewhere, and a preset links to a device.
    // Windows makes links only with Developer Mode or elevation, and has no
    // /dev/zero, so there the check runs only when the folder links were made.
    auto relativeLink = [](const char* target, const File& link) {
      std::error_code error;
      std::filesystem::create_directory_symlink(target, link.getFullPathName().toStdString(), error);
      return !error;
    };
    bool linked = library.createSymbolicLink(library.getChildFile("Loop A"), false) &&
                  relativeLink(".", library.getChildFile("Loop B")) &&
                  relativeLink("..", sub.getChildFile("Up")) &&
                  library.getChildFile("Loop A").createSymbolicLink(sub.getChildFile("Chain"), false) &&
                  elsewhere.createSymbolicLink(library.getChildFile("Linked"), false) &&
                  elsewhere.createSymbolicLink(sub.getChildFile("Linked again"), false);
#if !JUCE_WINDOWS
    std::error_code device_error;
    std::filesystem::create_symlink("/dev/zero", library.getChildFile("Zero.atp").getFullPathName().toStdString(),
                                    device_error);
    linked = linked && !device_error;
#else
    if (!linked) {
      std::cout << "Skipped the folder link walk: this account can't make links\n";
      root.deleteRecursively(false);
      return;
    }
#endif
    Array<File> found;
    LoadSave::getAllFilesOfTypeInDirectories(found, "*.atp", { library });
    StringArray names;
    for (const File& file : found)
      names.add(file.getFileName());
    names.sort(false);
    expect(linked && names.joinIntoString(",") == "Here.atp,There.atp",
           "the library scan reads each real folder once and lists only regular files (" +
               names.joinIntoString(",").toStdString() + ")");
    root.deleteRecursively(false);
  }

  // Damaged or crafted wavetables fail as JSON errors. Line Sources saved
  // before 0.7.7 give their point count, which the loader trusted: 99 or more
  // wrote past LineGenerator's arrays and 0 threw an exception no caller
  // caught. An unknown component type, or an old type number past the list,
  // was dereferenced or indexed, and a version with thousands of dots
  // recursed once per dot.
  void testDamagedWavetablesAreRefused() {
    auto oldTable = [](json num_points, int stored_points) {
      json points = json::array();
      json powers = json::array();
      for (int i = 0; i < stored_points; ++i) {
        points.push_back(float(i) / stored_points);
        points.push_back(0.0f);
        powers.push_back(0.0f);
      }
      json keyframe = { { "position", 0 }, { "points", points }, { "powers", powers } };
      json component = { { "type", "Line Source" }, { "num_points", num_points },
                         { "keyframes", json::array({ keyframe }) } };
      json group = { { "components", json::array({ component }) } };
      return json { { "version", "0.7.0" }, { "name", "Old" }, { "groups", json::array({ group }) } };
    };
    auto fails = [](const json& data) {
      vital::Wavetable table(vital::kNumOscillatorWaveFrames);
      WavetableCreator creator(&table);
      try {
        creator.jsonToState(data, false);
      }
      catch (const json::exception&) {
        return true;
      }
      catch (...) {
        return false;
      }
      return false;
    };
    auto failsAsJson = [&](json num_points, int stored_points) { return fails(oldTable(num_points, stored_points)); };
    expect(failsAsJson(150, 150) && failsAsJson(99, 99) && failsAsJson(0, 1) && failsAsJson(-5, 1) &&
           failsAsJson(4, 3) && failsAsJson("4", 4),
           "an old Line Source whose point count its arrays or LineGenerator can't hold fails as a JSON error");

    vital::Wavetable table(vital::kNumOscillatorWaveFrames);
    WavetableCreator creator(&table);
    creator.jsonToState(oldTable(98, 98), false);
    auto* source = creator.numGroups() == 1 && creator.getGroup(0)->numComponents() == 1
                   ? dynamic_cast<WaveLineSource*>(creator.getGroup(0)->getComponent(0)) : nullptr;
    expect(source != nullptr && source->numFrames() == 1 &&
           source->getKeyframe(0)->getLineGenerator()->getNumPoints() == LineGenerator::kMaxPoints,
           "an old Line Source with 98 points converts to 100");

    auto withType = [](const char* version, json type) {
      json data = { { "version", version }, { "name", "Typed" },
                    { "groups", json::array({ { { "components", json::array({ { { "type", type } } }) } } }) } };
      return data;
    };
    expect(fails(withType("1.0.0", "No Such Source")) && fails(withType("0.3.0", 9)) &&
           fails(withType("0.3.0", -1)) && fails(withType("0.3.0", 2.5)),
           "unknown wavetable component types fail as JSON errors");

    // The table loaded above stays as it was when the next load fails in a group.
    bool refused = false;
    try {
      creator.jsonToState(withType("1.0.0", "No Such Source"), false);
    }
    catch (const json::exception&) {
      refused = true;
    }
    expect(refused && creator.numGroups() == 1 && table.getName() == "Old",
           "a wavetable that fails to load leaves the table as it was");

    std::string dots(200000, '.');
    expect(LoadSave::compareVersionStrings(dots, "1.0.0") < 0 &&
           LoadSave::compareVersionStrings("1.2.3", "1.2.10") < 0 &&
           LoadSave::compareVersionStrings("1.10", "1.9.9") > 0 && LoadSave::compareVersionStrings("1.0", "1") == 0 &&
           LoadSave::compareVersionStrings("x.5", "0.5") == 0,
           "versions compare part by part, without recursing");
  }

  // XML from files: a WAV's iXML chunk nested deep enough to overflow the
  // stack in JUCE's recursive parser, and a value of a few hundred KiB of '&'
  // that took quadratic time.
  void testUntrustedXmlIsParsedWithinLimits() {
    MemoryOutputStream riff;
    riff.write("WAVE", 4);
    auto addChunk = [&](const char* id, const void* data, size_t size) {
      riff.write(id, 4);
      riff.writeInt(static_cast<int>(size));
      riff.write(data, size);
      if (size % 2 != 0)
        riff.writeByte(0);
    };
    MemoryOutputStream format;
    format.writeShort(1);
    format.writeShort(1);
    format.writeInt(48000);
    format.writeInt(96000);
    format.writeShort(2);
    format.writeShort(16);
    std::string xml = "<BWFXML>";
    for (int i = 0; i < 200000; ++i)
      xml += "<a>";
    const MemoryBlock samples(64, true);
    addChunk("fmt ", format.getData(), format.getDataSize());
    addChunk("iXML", xml.data(), xml.size());
    addChunk("data", samples.getData(), samples.getSize());
    MemoryOutputStream file;
    file.write("RIFF", 4);
    file.writeInt(static_cast<int>(riff.getDataSize()));
    file.write(riff.getData(), riff.getDataSize());

    // On a scan-sized stack, as instrument files are decoded off the message thread.
    bool decoded = false;
    std::thread reader([&] {
      WavAudioFormat wav_format;
      std::unique_ptr<AudioFormatReader> wav_reader(wav_format.createReaderFor(
          new MemoryInputStream(file.getData(), file.getDataSize(), false), true));
      decoded = wav_reader != nullptr && wav_reader->lengthInSamples == 32;
    });
    reader.join();
    expect(decoded, "a WAV whose iXML nests 200,000 deep decodes without its metadata");

    const std::string text = "<a b=\"" + std::string(300000, '&') + "\">" + std::string(300000, '&') + "&#x</a>";
    const auto start = std::chrono::steady_clock::now();
    XmlDocument document(String::fromUTF8(text.data(), static_cast<int>(text.size())));
    document.setParseLimits(16, 16, 16);
    const auto root = document.getDocumentElement();
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    expect(root != nullptr && root->getStringAttribute("b").length() == 300000 && seconds < 2.0,
           "XML full of '&' parses in linear time (" + std::to_string(seconds) + " s)");

    // An entity named like an element stays text, which the limits count.
    std::string entities = "<a>";
    for (int i = 0; i < 10000; ++i)
      entities += "&<b/>;";
    XmlDocument entity_document(String(entities + "</a>"));
    entity_document.setParseLimits(16, 16, 16);
    const auto entity_root = entity_document.getDocumentElement();
    expect(entity_root == nullptr || entity_root->getNumChildElements() <= 16,
           "entities never become elements past the parse limits");
  }

  // A crafted DecentSampler preset: one element with 200,000 attributes
  // (read by index, each lookup walked the list from its start), and a
  // megabyte value every sample inherits. It parses in seconds, not minutes,
  // and a parse whose load was cancelled stops. Most of what is left is
  // JUCE pooling 200,000 new attribute names, about 2.7 s on an Apple silicon Mac
  // and 5 s on a Windows CI runner.
  void testDecentSamplerParseStopsPromptly() {
    std::string text = "<DecentSampler><groups releaseTriggerDecay=\"" + std::string(1 << 20, '0') + "\"";
    for (int i = 0; i < 200000; ++i)
      text += " a" + std::to_string(i) + "=\"1\"";
    text += "><group locc1=\"0\" hicc1=\"127\">";
    for (int i = 0; i < 2000; ++i)
      text += "<sample path=\"a.wav\"/>";
    text += "</group></groups></DecentSampler>";
    const File folder = File::getSpecialLocation(File::tempDirectory)
                            .getNonexistentChildFile("atlas-crafted", {}, false);
    folder.createDirectory();
    folder.getChildFile("a.wav").create();
    const File preset = folder.getChildFile("Crafted.dspreset");
    using vital::multisample::DecentSamplerParser;
    const auto start = std::chrono::steady_clock::now();
    const auto parsed = DecentSamplerParser::parseText(text, preset);
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    expect(parsed.error.empty() && seconds < 10.0,
           "a crafted DecentSampler preset parses in moments (" + std::to_string(seconds) + " s, '" +
               parsed.error + "')");

    vital::multisample::SfzParser::Options options;
    options.cancelled = [] { return true; };
    expect(DecentSamplerParser::parseText(text, preset, options).error == vital::multisample::kCancelledError,
           "a cancelled DecentSampler parse stops");

    // A fixed binding value of a megabyte, set on 20,000 groups by their tag.
    std::string bound = "<DecentSampler><ui><tab><labeled-knob value=\"1\"><binding level=\"group\" "
                        "parameter=\"ENV_ATTACK\" translation=\"fixed_value\" tags=\"t\" translationValue=\"" +
                        std::string(1 << 20, '1') + "\"/></labeled-knob></tab></ui><groups>";
    for (int i = 0; i < 20000; ++i)
      bound += "<group tags=\"t\"><sample path=\"a.wav\"/></group>";
    bound += "</groups></DecentSampler>";
    const auto bound_start = std::chrono::steady_clock::now();
    const auto bound_parsed = DecentSamplerParser::parseText(bound, preset);
    const double bound_seconds =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - bound_start).count();
    expect(bound_seconds < 3.0, "a long binding value set on many groups parses in moments (" +
                                    std::to_string(bound_seconds) + " s, '" + bound_parsed.error + "')");

    // Presets saved by other editors: a UTF-8 byte order mark, UTF-16, and
    // Windows-1252 for a sample named with an accent.
    const File accented = folder.getChildFile(String::fromUTF8("Caf\xc3\xa9.wav"));
    accented.create();
    const std::string body = "<DecentSampler><groups><group><sample path=\"Caf\xe9.wav\"/></group></groups>"
                             "</DecentSampler>";
    auto playsAccented = [&](const std::string& bytes) {
      const File file = folder.getChildFile("Encoded.dspreset");
      file.replaceWithData(bytes.data(), bytes.size());
      const auto result = DecentSamplerParser::parse(file);
      return result.error.empty() && result.samples.size() == 1 && result.samples[0].file == accented;
    };
    const String text_of_body = String::fromUTF8("<DecentSampler><groups><group><sample path=\"Caf\xc3\xa9.wav\"/>"
                                                 "</group></groups></DecentSampler>");
    std::string utf16 = "\xff\xfe";
    for (auto c = text_of_body.getCharPointer(); !c.isEmpty(); ++c) {
      utf16 += static_cast<char>(*c & 0xff);
      utf16 += static_cast<char>((*c >> 8) & 0xff);
    }
    expect(playsAccented("\xef\xbb\xbf" + text_of_body.toStdString()) && playsAccented(utf16) &&
               playsAccented(body),
           "DecentSampler presets with a byte order mark, in UTF-16 or in Windows-1252 load");
    folder.deleteRecursively();
  }

  // WAV and AIFF headers with more channels than any real file: a frame
  // larger than JUCE's read buffer looped for ever, and a count of 0x8000 or
  // more read as a negative one. Readers are refused; a real file still opens.
  void testCraftedAudioHeadersAreRefused() {
    // `metadata` names a chunk ("smpl", "cue ") whose header claims `claimed`
    // bytes and as many loops or cue points as fit in 2 GB.
    auto wav = [](uint16 channels, const char* metadata = nullptr, int claimed = 0) {
      MemoryOutputStream out;
      const uint16 block = static_cast<uint16>(channels * 2u);
      out.write("RIFF", 4);
      out.writeInt(36 + 8000 + (metadata != nullptr ? 48 : 0));
      out.write("WAVEfmt ", 8);
      out.writeInt(16);
      out.writeShort(1);
      out.writeShort(static_cast<short>(channels));
      out.writeInt(44100);
      out.writeInt(static_cast<int>(44100u * block));
      out.writeShort(static_cast<short>(block));
      out.writeShort(16);
      if (metadata != nullptr) {
        out.write(metadata, 4);
        out.writeInt(claimed);
        for (int i = 0; i < 10; ++i)
          out.writeInt(0x7fffffff);
      }
      out.write("data", 4);
      out.writeInt(8000);
      for (int i = 0; i < 8000; ++i)
        out.writeByte(0);
      return out.getMemoryBlock();
    };
    auto aiff = [](uint16 channels) {
      MemoryOutputStream out;
      out.write("FORM", 4);
      out.writeIntBigEndian(4 + 26 + 16 + 8000);
      out.write("AIFFCOMM", 8);
      out.writeIntBigEndian(18);
      out.writeShortBigEndian(static_cast<short>(channels));
      out.writeIntBigEndian(1);
      out.writeShortBigEndian(16);
      const uint8 rate[10] = { 0x40, 0x0e, 0xac, 0x44, 0, 0, 0, 0, 0, 0 };  // 44100 Hz
      out.write(rate, 10);
      out.write("SSND", 4);
      out.writeIntBigEndian(8 + 8000);
      out.writeIntBigEndian(0);
      out.writeIntBigEndian(0);
      for (int i = 0; i < 8000; ++i)
        out.writeByte(0);
      return out.getMemoryBlock();
    };
    auto opens = [](AudioFormat& format, const MemoryBlock& bytes) {
      std::unique_ptr<AudioFormatReader> reader(
          format.createReaderFor(new MemoryInputStream(bytes, true), true));
      return reader != nullptr;
    };
    WavAudioFormat wav_format;
    AiffAudioFormat aiff_format;
    expect(opens(wav_format, wav(2)) && opens(aiff_format, aiff(2)), "a stereo WAV and AIFF open");
    expect(!opens(wav_format, wav(3000)) && !opens(wav_format, wav(0xffff)) && !opens(wav_format, wav(65)) &&
               !opens(aiff_format, aiff(3000)) && !opens(aiff_format, aiff(0xffff)),
           "WAV and AIFF headers with more than 64 channels are refused");

    // Metadata chunks claiming far more than the file holds, past the
    // metadata budget or within it: skipped, or parsed from the bytes there
    // are, in moments.
    const auto start = std::chrono::steady_clock::now();
    for (const char* chunk : { "smpl", "cue ", "bext", "LIST" }) {
      opens(wav_format, wav(2, chunk, 0x7ffffff0));
      opens(wav_format, wav(2, chunk, 0xffff0));
    }
    // A list that claims more than the file holds, cut off after its type.
    for (const char* list : { "adtl", "INFO" }) {
      MemoryBlock cut = wav(2);
      cut.setSize(36, false);   // RIFF, WAVE and fmt, no data
      MemoryOutputStream out(cut, true);
      out.write("LIST", 4);
      out.writeInt(100);
      out.write(list, 4);
      out.flush();
      opens(wav_format, out.getMemoryBlock());
    }
    const double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    expect(seconds < 1.0, "WAV metadata chunks claiming more than the file holds open in moments (" +
                              std::to_string(seconds) + " s)");
  }

  // The preview's MIDI reader: times across a tempo change, a real-sized
  // file with a dense tempo map, and a hostile one of two million events at
  // one moment (JUCE's reader reorders those in quadratic time).
  void testPreviewMidiReadsInLinearTime() {
    auto variable = [](std::string& out, uint32 value) {
      char bytes[4];
      int count = 0;
      do {
        bytes[count++] = static_cast<char>(value & 0x7f);
        value >>= 7;
      } while (value != 0);
      while (count > 1)
        out += static_cast<char>(bytes[--count] | 0x80);
      out += bytes[0];
    };
    auto bigEndian = [](std::string& out, uint32 value, int count) {
      for (int i = count - 1; i >= 0; --i)
        out += static_cast<char>((value >> (8 * i)) & 0xff);
    };
    auto midiFile = [&](const std::vector<std::string>& tracks) {
      std::string file = "MThd";
      bigEndian(file, 6, 4);
      bigEndian(file, 1, 2);
      bigEndian(file, static_cast<uint32>(tracks.size()), 2);
      bigEndian(file, 480, 2);
      for (const std::string& track : tracks) {
        file += "MTrk";
        bigEndian(file, static_cast<uint32>(track.size()), 4);
        file += track;
      }
      return file;
    };
    auto tempo = [&](std::string& track, uint32 delta, uint32 microseconds) {
      variable(track, delta);
      track += "\xff\x51\x03";
      bigEndian(track, microseconds, 3);
    };
    auto note = [&](std::string& track, uint32 delta, uint8 velocity) {
      variable(track, delta);
      track += '\x90';
      track += '\x3c';
      track += static_cast<char>(velocity);
    };
    using atlas::preview::readMidiFileContents;

    // A second a beat, then half a second from beat 1: notes at beats 1 and 2.
    std::string tempos, notes;
    tempo(tempos, 0, 1000000);
    tempo(tempos, 480, 500000);
    note(notes, 480, 100);
    note(notes, 480, 0);
    atlas::preview::MidiFileContents contents;
    const std::string small = midiFile({ tempos, notes });
    expect(readMidiFileContents(small.data(), small.size(), 60.0, 1.0, contents) &&
               contents.messages.size() == 2 && std::abs(contents.messages[0].getTimeStamp() - 1.0) < 1.0e-9 &&
               std::abs(contents.messages[1].getTimeStamp() - 1.5) < 1.0e-9 && contents.seconds_per_quarter == 1.0,
           "preview MIDI times follow the tempo map");

    std::string dense_tempos, dense_notes;
    for (int i = 0; i < 11500; ++i)
      tempo(dense_tempos, i == 0 ? 0 : 5, 500000);
    for (int i = 0; i < 50000; ++i) {
      note(dense_notes, 1, 100);
      note(dense_notes, 0, 0);
    }
    const std::string dense = midiFile({ dense_tempos, dense_notes });
    auto start = std::chrono::steady_clock::now();
    const bool dense_read = readMidiFileContents(dense.data(), dense.size(), 60.0, 1.0, contents);
    double seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    expect(dense_read && contents.messages.size() == 100000 && !contents.cut && seconds < 0.5,
           "a MIDI file of 100,000 notes and 11,500 tempos reads in moments (" + std::to_string(seconds) + " s)");

    // 2,000 controller values before the first note: the note and the last value play.
    std::string lead_in;
    for (int i = 0; i < 2000; ++i) {
      variable(lead_in, 1);
      lead_in += std::string("\xb0\x01", 2) + static_cast<char>(i % 128);
    }
    note(lead_in, 1, 100);
    const std::string ramp = midiFile({ lead_in });
    MidiMessageSequence played;
    double played_seconds = 0.0;
    expect(readMidiFileContents(ramp.data(), ramp.size(), 60.0, 1.0, contents) &&
               atlas::preview::playedEvents(contents, 0, played, played_seconds) && played.getNumEvents() == 3 &&
               played.getEventPointer(0)->message.getControllerValue() == 1999 % 128 &&
               played.getEventPointer(1)->message.isNoteOn(),
           "a MIDI file with 2,000 controller events before its first note keeps the note");

    // One note in each of 100,000 tracks, after 200,000 tempo events.
    std::vector<std::string> many_tracks(1);
    for (int i = 0; i < 200000; ++i)
      tempo(many_tracks[0], 1, 500000);
    for (int i = 0; i < 100000; ++i) {
      many_tracks.emplace_back();
      note(many_tracks.back(), 300000, 100);
    }
    const std::string spread = midiFile(many_tracks);
    start = std::chrono::steady_clock::now();
    const bool spread_read = readMidiFileContents(spread.data(), spread.size(), 60.0, 1.0, contents);
    seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    expect(spread_read && contents.messages.size() == 100000 && seconds < 0.5,
           "100,000 MIDI tracks after 200,000 tempo events read in moments (" + std::to_string(seconds) + " s)");

    std::string hostile("\x00\x90\x3c\x64", 4);
    for (int i = 1; i < 1000000; ++i)
      hostile += std::string("\x00\x3c\x64", 3);
    for (int i = 0; i < 1000000; ++i)
      hostile += std::string("\x00\x3c\x00", 3);
    const std::string flood = midiFile({ hostile });
    start = std::chrono::steady_clock::now();
    const bool flood_read = readMidiFileContents(flood.data(), flood.size(), 60.0, 1.0, contents);
    seconds = std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count();
    expect(flood_read && contents.messages.size() == 1000000 && seconds < 1.0,
           "two million MIDI events at one moment read in moments (" + std::to_string(seconds) + " s)");
  }

  int runReleaseHardeningTests() {
    testArpeggiatorTailsEndAfterTheirRelease();
    testKeyboardNotesSurviveAFullVoicePool();
    testStaleMidiLearnMappingsAreTranslatedOrDropped();
    testMidiLearnSavesOffTheAudioThread();
    testRestoredRoutesReachTheSlotType();
    testHostStateRestoreReleasesHeldNotes();
    testUserEditsMarkTheHostProjectChanged();
    testEditorFirstTickKeepsItsRows();
    testPresetMetadataReadsOnlyValidUtf8();
    testDeeplyNestedPresetIsRefused();
    testDeeplyNestedIrIsRefused();
    testLibraryScanSkipsLinkCycles();
    testDamagedWavetablesAreRefused();
    testUntrustedXmlIsParsedWithinLimits();
    testDecentSamplerParseStopsPromptly();
    testCraftedAudioHeadersAreRefused();
    testPreviewMidiReadsInLinearTime();
    if (failures == 0)
      std::cout << "Atlas release hardening tests passed\n";
    return failures == 0 ? 0 : 1;
  }
}
