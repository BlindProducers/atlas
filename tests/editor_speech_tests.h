#pragma once

#include "screen_reader_speech.h"
#include "wave_source.h"
#include "wavetable_edit_model.h"
#if JUCE_WINDOWS
#include "windows_screen_reader.h"
#endif

namespace {
  // Captures what Atlas would say. Announcements go to the observer instead of
  // the screen reader, and the default speech settings replace the saved ones.
  struct SpokenMessages {
    SpokenMessages() {
      atlas::speech::useDefaultSettingsForTesting();
      atlas::speech::setObserverForTesting([this](const String& message) { messages.add(message); });
    }
    ~SpokenMessages() { atlas::speech::setObserverForTesting(nullptr); }

    StringArray messages;
  };

  KeyPress characterKey(juce_wchar character) {
    return KeyPress(static_cast<int>(character), ModifierKeys(), character);
  }

  // Each navigation key in a keyboard editor says where the cursor landed:
  // exactly one message, containing `expected`.
  void expectNavigationSpoken(Component& editor, SpokenMessages& spoken, const KeyPress& key,
                              const String& expected, const String& what) {
    spoken.messages.clear();
    const String name = what + " " + key.getTextDescription();
    expect(editor.keyPressed(key), (name + " is handled").toStdString());
    std::cout << "  " << name << ": " << spoken.messages.joinIntoString(" | ") << '\n';
    expect(spoken.messages.size() == 1 && spoken.messages[0].contains(expected),
           (name + " announces " + expected + " (heard: " + spoken.messages.joinIntoString(" | ") + ")").toStdString());
  }

  // The LFO, Trance gate and wavetable keyboard editors have no other spoken
  // feedback, so moving between their points, steps, frames and harmonics is
  // announced with the default settings.
  void testKeyboardEditorsAnnounceNavigation() {
    SpokenMessages spoken;
    SynthPlugin synth;
    SynthEditor editor(synth);
    synth.getControls().at("fx_slot_1_type")->set(vital::constants::kTranceGate + 1);
    editor.updateFullGui();
    editor.addToDesktop(0);
    editor.setVisible(true);
    pumpEditorEvents();

    // Each LFO section has its own keyboard editor. Opening the wavetable
    // editor below rebuilds the rows, so hold it as the others are held.
    Component::SafePointer<Component> lfo(titled(editor, "LFO 1 accessible editor"));
    expect(lfo != nullptr, "the editor has LFO 1's keyboard editor");
    if (lfo != nullptr) {
      expectNavigationSpoken(*lfo, spoken, KeyPress(KeyPress::rightKey), "Bar 1", "LFO editor");
      expectNavigationSpoken(*lfo, spoken, KeyPress(KeyPress::leftKey), "Bar 1 beat 1 0%", "LFO editor");
      expectNavigationSpoken(*lfo, spoken, characterKey('.'), "Point 2 of ", "LFO editor next point");
      expectNavigationSpoken(*lfo, spoken, characterKey(','), "Point 1 of ", "LFO editor previous point");
      // Move a new point onto the first one, visit both, then move just the new point back.
      expectNavigationSpoken(*lfo, spoken, KeyPress(KeyPress::rightKey), "no point", "LFO editor");
      expectNavigationSpoken(*lfo, spoken, characterKey('a'), "Added point", "LFO editor");
      expectNavigationSpoken(*lfo, spoken, KeyPress(KeyPress::leftKey, ModifierKeys::shiftModifier, 0),
                             "Moved point, Bar 1 beat 1 0%, 25%", "LFO editor move onto start");
      expectNavigationSpoken(*lfo, spoken, characterKey(','), "Point 1 of 4", "LFO editor start");
      expectNavigationSpoken(*lfo, spoken, characterKey('.'), "Point 2 of 4", "LFO editor same time");
      expectNavigationSpoken(*lfo, spoken, characterKey('.'), "Point 3 of 4", "LFO editor past both");
      expectNavigationSpoken(*lfo, spoken, characterKey(','), "Point 2 of 4", "LFO editor return");
      expectNavigationSpoken(*lfo, spoken, KeyPress(KeyPress::rightKey, ModifierKeys::shiftModifier, 0),
                             "Moved point, Bar 1 beat 1 25%, 25%", "LFO editor move off start");
      expectNavigationSpoken(*lfo, spoken, characterKey('e'), "Deleted point", "LFO editor");
      expectNavigationSpoken(*lfo, spoken, characterKey(','), "Point 1 of 3", "LFO editor back to start");
      expectNavigationSpoken(*lfo, spoken, characterKey('='), "Grid ", "LFO editor finer grid");
      // KeyPress == ignores keys with a modifier held, so Shift's 5% step was never reached.
      expectNavigationSpoken(*lfo, spoken, KeyPress(KeyPress::upKey, ModifierKeys::shiftModifier, 0), "5%",
                             "LFO editor five percent up");
      expectNavigationSpoken(*lfo, spoken, KeyPress(KeyPress::upKey, ModifierKeys::commandModifier, 0), "Curve 5%",
                             "LFO editor curve bend up");
      expectNavigationSpoken(*lfo, spoken, KeyPress(KeyPress::downKey, ModifierKeys::commandModifier, 0), "Linear",
                             "LFO editor curve bend back to linear");
    }

    auto* slot = editorSection(editor, "Chain and routing", 0);
    Component::SafePointer<Component> gate(slot != nullptr ? titled(*slot, "Trance gate Editor") : nullptr);
    expect(gate != nullptr, "the Trance gate slot has its keyboard editor");
    if (gate != nullptr) {
      expectNavigationSpoken(*gate, spoken, KeyPress(KeyPress::rightKey), "Whole, step 2 of 32", "Trance gate editor");
      expectNavigationSpoken(*gate, spoken, KeyPress(KeyPress::rightKey), "Whole, step 3 of 32", "Trance gate editor");
      expectNavigationSpoken(*gate, spoken, KeyPress(KeyPress::leftKey), "Whole, step 2 of 32", "Trance gate editor");
      expectNavigationSpoken(*gate, spoken, KeyPress(KeyPress::upKey), "Medium", "Trance gate editor step shape");
      expectNavigationSpoken(*gate, spoken, characterKey('m'), "Muted", "Trance gate editor mute");
    }

    auto* show = dynamic_cast<Button*>(titled(*editorSection(editor, "Oscillator 1"), "Show wavetable editor"));
    expect(show != nullptr && show->onClick != nullptr, "Oscillator 1 offers the wavetable editor");
    if (show != nullptr && show->onClick)
      show->onClick();
    pumpUntil([&] { return editorSection(editor, "Oscillator 1 wavetable editor") != nullptr; });
    // Showing the editor rebuilt the rows, and the editor holds what it says
    // until it has moved the screen reader back onto its control
    // (kScreenReaderRefocusDelayMs). Wait for that, so each key below speaks at once.
    pumpUntil([&] { return spoken.messages.joinIntoString(" ").contains("Wavetable editor shown"); });
    auto* wavetable_section = editorSection(editor, "Oscillator 1 wavetable editor");
    Component::SafePointer<Component> wavetable(
        wavetable_section != nullptr ? titled(*wavetable_section, "Wavetable keyboard editor") : nullptr);
    expect(wavetable != nullptr, "the wavetable editor has its keyboard editor");
    if (wavetable != nullptr) {
      // The default table, Basic Shapes, has a keyframe for each of its seven shapes.
      expectNavigationSpoken(*wavetable, spoken, KeyPress(KeyPress::endKey), "Frame 7 of 7", "Wavetable editor");
      expectNavigationSpoken(*wavetable, spoken, KeyPress(KeyPress::rightKey), "Frame 7 of 7", "Wavetable editor");
      expectNavigationSpoken(*wavetable, spoken, characterKey('.'), "Harmonic 2", "Wavetable editor next harmonic");
      expectNavigationSpoken(*wavetable, spoken, characterKey(','), "Harmonic 1", "Wavetable editor previous harmonic");
      expectNavigationSpoken(*wavetable, spoken, KeyPress(KeyPress::pageUpKey), "Harmonic 11", "Wavetable editor ten harmonics up");

      // The Frame slider follows the cursor and the frames the keyboard adds and deletes.
      auto* frame_slider = dynamic_cast<Slider*>(titled(*wavetable_section, "Frame"));
      expect(frame_slider != nullptr, "the wavetable editor has its Frame slider");
      if (frame_slider != nullptr) {
        auto frame_range = [frame_slider] {
          return String(roundToInt(frame_slider->getValue())) + " of " + String(roundToInt(frame_slider->getMaximum()));
        };
        auto expect_frames = [&](const String& expected, const String& after) {
          expect(frame_range() == expected,
                 ("after " + after + " the Frame slider reads " + expected + " (it reads " + frame_range() + ")").toStdString());
        };
        expect_frames("7 of 7", "End");
        wavetable->keyPressed(KeyPress(KeyPress::homeKey));
        expect_frames("1 of 7", "Home");
        wavetable->keyPressed(characterKey('a'));
        expect_frames("2 of 8", "adding a frame");
        wavetable->keyPressed(characterKey('e'));
        expect_frames("2 of 7", "deleting a frame");
      }
    }

    // Use speech feedback off silences them all.
    atlas::speech::settings().speech_feedback = false;
    spoken.messages.clear();
    if (lfo != nullptr) lfo->keyPressed(KeyPress(KeyPress::rightKey));
    if (gate != nullptr) gate->keyPressed(KeyPress(KeyPress::rightKey));
    if (wavetable != nullptr) wavetable->keyPressed(KeyPress(KeyPress::leftKey));
    expect(spoken.messages.isEmpty(), "Use speech feedback off silences the keyboard editors");
    atlas::speech::settings().speech_feedback = true;
  }

  // Issue 5: a harmonic edit changes that harmonic alone, the harmonic sliders
  // show the selected harmonic, and the rows that count frames follow a deletion.
  void testWavetableFrameEdits() {
    SpokenMessages spoken;
    SynthPlugin synth;
    SynthEditor editor(synth);
    editor.updateFullGui();
    editor.addToDesktop(0);
    editor.setVisible(true);
    pumpEditorEvents();
    auto* show = dynamic_cast<Button*>(titled(*editorSection(editor, "Oscillator 1"), "Show wavetable editor"));
    if (show != nullptr && show->onClick)
      show->onClick();
    pumpUntil([&] { return spoken.messages.joinIntoString(" ").contains("Wavetable editor shown"); });
    auto* section = editorSection(editor, "Oscillator 1 wavetable editor");
    auto* keyboard = section != nullptr ? titled(*section, "Wavetable keyboard editor") : nullptr;
    auto* level = section != nullptr ? dynamic_cast<Slider*>(titled(*section, "Harmonic level")) : nullptr;
    auto* phase = section != nullptr ? dynamic_cast<Slider*>(titled(*section, "Harmonic phase")) : nullptr;
    auto* set = section != nullptr ? dynamic_cast<Button*>(titled(*section, "Set harmonic")) : nullptr;
    auto* layer = section != nullptr ? dynamic_cast<ComboBox*>(titled(*section, "Layer")) : nullptr;
    auto* source = atlas::wavetable_edit::waveSourceOfLayer(synth.getWavetableCreator(0), 0);
    expect(keyboard && level && phase && set && layer && source, "the wavetable editor has its harmonic rows");
    if (!(keyboard && level && phase && set && layer && source))
      return;

    // Frame 2, the saturated sine: harmonics 1, 3 and 5, in sine phase.
    auto bin = [&](int harmonic) { return source->getKeyframe(1)->wave_frame()->frequency_domain[harmonic]; };
    auto percent = [&](int harmonic) { return 100.0f * std::abs(bin(harmonic)) / (vital::WaveFrame::kWaveformSize * 0.5f); };
    keyboard->keyPressed(KeyPress(KeyPress::homeKey));
    keyboard->keyPressed(KeyPress(KeyPress::rightKey));
    const auto third = bin(3);
    const auto fifth = bin(5);
    const KeyPress shift_up(KeyPress::upKey, ModifierKeys::shiftModifier, 0);
    const KeyPress shift_down(KeyPress::downKey, ModifierKeys::shiftModifier, 0);
    keyboard->keyPressed(characterKey('.'));
    for (int i = 0; i < 16; ++i)
      keyboard->keyPressed(shift_up);
    expect(std::abs(percent(2) - 80.0f) < 0.01f && std::abs(std::arg(bin(2))) < 1.0e-4f,
           "a silent harmonic raised to 80% starts at phase 0 (" + std::to_string(percent(2)) + "%)");
    keyboard->keyPressed(characterKey(','));
    for (int i = 0; i < 4; ++i)
      keyboard->keyPressed(shift_down);
    expect(std::abs(percent(1) - 80.0f) < 0.01f && std::abs(percent(2) - 80.0f) < 0.01f && bin(3) == third &&
           bin(5) == fifth, "lowering harmonic 1 leaves the other harmonics as they were");
    expect(std::abs(level->getValue() - 80.0) < 0.01 && std::abs(phase->getValue() + 90.0) < 0.01,
           "the level and phase sliders show harmonic 1 (" + level->getTextFromValue(level->getValue()).toStdString() +
           ", " + phase->getTextFromValue(phase->getValue()).toStdString() + ")");

    level->setValue(50.0, sendNotificationSync);
    set->onClick();
    expect(std::abs(percent(1) - 50.0f) < 0.01f && std::abs(std::arg(bin(1)) + vital::kPi / 2.0f) < 1.0e-3f &&
           std::abs(percent(2) - 80.0f) < 0.01f && bin(3) == third && bin(5) == fifth,
           "Set harmonic changes the level it is given and keeps the phase and the other harmonics");

    // Delete frames 2 to 4 of 7.
    for (int i = 0; i < 2; ++i)
      keyboard->keyPressed(KeyPress(KeyPress::rightKey, ModifierKeys::shiftModifier, 0));
    keyboard->keyPressed(characterKey('e'));
    expect(source->numFrames() == 4 && layer->getText() == "Layer 1, Wave source, 4 frames",
           "the Layer row counts the frames left after a deletion (" + layer->getText().toStdString() + ")");

    // Keyframe edits are undo steps: undo puts back the frames Spread frames evenly moved.
    auto positions = [&] {
      std::vector<int> result;
      if (auto* now = atlas::wavetable_edit::waveSourceOfLayer(synth.getWavetableCreator(0), 0))
        for (int i = 0; i < now->numFrames(); ++i)
          result.push_back(now->getFrameAt(i)->position());
      return result;
    };
    auto* spread = dynamic_cast<Button*>(titled(*section, "Spread frames evenly"));
    expect(spread != nullptr, "the wave source has Spread frames evenly");
    if (spread == nullptr)
      return;
    synth.undoHistory().commitPendingEdits();
    const auto before = positions();
    spread->onClick();
    const auto spread_out = positions();
    expect(spread_out != before && synth.undoHistory().undoDescription() == "Oscillator 1 wavetable",
           "Spread frames evenly is an undo step (" + synth.undoHistory().undoDescription().toStdString() + ")");
    expect(synth.undoHistory().undo().applied && positions() == before,
           "undo puts back the frames Spread frames evenly moved");
  }

  // A list's selection keys say the row on Windows, where JUCE leaves NVDA
  // silent. VoiceOver reads the row itself, so macOS adds nothing.
  void expectListRowSpoken(Component& list, SpokenMessages& spoken, const KeyPress& key,
                           const String& expected, const String& what) {
#if JUCE_WINDOWS
    expectNavigationSpoken(list, spoken, key, expected, what);
#else
    spoken.messages.clear();
    const String name = what + " " + key.getTextDescription();
    expect(list.keyPressed(key), (name + " is handled").toStdString());
    expect(spoken.messages.isEmpty(), (name + " leaves the row to VoiceOver").toStdString());
#endif
  }

  void testListsSayTheSelectedRow() {
    SpokenMessages spoken;
    SynthPlugin synth;
    SynthEditor editor(synth);
    editor.updateFullGui();
    editor.addToDesktop(0);
    editor.setVisible(true);
    editor.refreshPresetLibrary();
    pumpUntil([&] { return !editor.isPresetLibraryBusy(); }, 60000);

    auto* autoload = dynamic_cast<Button*>(titled(editor, "Autoload preset when scrolling"));
    const bool autoload_was_on = autoload != nullptr && autoload->getToggleState();
    if (autoload != nullptr)
      autoload->setToggleState(false, dontSendNotification);

    // The Community rows fetch the library's lists; saved empty pages stand
    // in for the library, so the test needs no network.
    const File saved_library = File::getSpecialLocation(File::tempDirectory)
                                   .getNonexistentChildFile("AtlasSpeechTestLibrary", "", false);
    saved_library.createDirectory();
    saved_library.getChildFile("presets.json").replaceWithText(R"({"count": 0, "next": null, "results": []})");
    saved_library.getChildFile("banks.json").replaceWithText(R"({"count": 0, "next": null, "results": []})");
    atlas::community::setLibraryUrlForTesting(URL(saved_library.getChildFile("presets.json")).toString(false));
    auto* collection = dynamic_cast<TableListBox*>(titled(editor, "Collection"));
    expect(collection != nullptr && collection->getNumRows() == 4,
           "the preset browser lists All presets, Favourites, Community presets and Community banks");
    if (collection != nullptr && collection->getNumRows() == 4) {
      collection->selectRow(0);
      expectListRowSpoken(*collection, spoken, KeyPress(KeyPress::downKey), "Favourites, 2 of 4", "Collection");
      expectListRowSpoken(*collection, spoken, KeyPress(KeyPress::downKey), "Community presets, 3 of 4", "Collection");
      expectListRowSpoken(*collection, spoken, KeyPress(KeyPress::downKey), "Community banks, 4 of 4", "Collection");
      expectListRowSpoken(*collection, spoken, KeyPress(KeyPress::downKey), "Community banks, 4 of 4", "Collection at its end");
      // The lists the Community rows asked for land and are said; not part of the rows.
      pumpUntil([&] { return !editor.isCommunityLibraryBusy() && !editor.isCommunityBankLibraryBusy(); }, 10000);
      spoken.messages.clear();
      expectListRowSpoken(*collection, spoken, KeyPress(KeyPress::homeKey), "All presets, 1 of 4", "Collection");
    }
    atlas::community::setLibraryUrlForTesting({});
    saved_library.deleteRecursively();

    auto* results = dynamic_cast<TableListBox*>(titled(editor, "Preset results table"));
    expect(results != nullptr, "the preset browser has its results table");
    const int rows = results != nullptr ? results->getNumRows() : 0;
    if (rows >= 2) {
      auto rowText = [&](int row) {
        return editor.presetFileAtRow(row).getFileNameWithoutExtension() + ", " + String(row + 1) + " of " + String(rows);
      };
      results->selectRow(0);
      expectListRowSpoken(*results, spoken, KeyPress(KeyPress::downKey), rowText(1), "Preset results");
      expectListRowSpoken(*results, spoken, KeyPress(KeyPress::endKey), rowText(rows - 1), "Preset results");
      expectListRowSpoken(*results, spoken, KeyPress(KeyPress::upKey), rowText(rows - 2), "Preset results");
    }
    else {
      std::cout << "  fewer than two presets installed; skipped the preset results rows\n";
    }

    // Use speech feedback off silences them too.
    atlas::speech::settings().speech_feedback = false;
    spoken.messages.clear();
    if (collection != nullptr) collection->keyPressed(KeyPress(KeyPress::endKey));
    expect(spoken.messages.isEmpty(), "Use speech feedback off silences the lists");
    atlas::speech::settings().speech_feedback = true;

    if (autoload != nullptr)
      autoload->setToggleState(autoload_was_on, dontSendNotification);
    editor.removeFromDesktop();
  }

  // Bypass, Tab away and come back. What the screen reader finds must
  // agree with what Atlas just said and with the actual effect.
  void testBusToggleSpeech() {
    SpokenMessages spoken;
    SynthPlugin synth;
    synth.parameterChanged("bus_1_fx_slot_2_type", vital::constants::kDelay + 1);
    SynthEditor editor(synth);
    editor.updateFullGui();
    editor.addToDesktop(0);
    editor.setVisible(true);
    editor.toFront(true);
    pumpEditorEvents();

    auto* empty = fxBusControls(editor, "Bus 2 - Chain and routing");
    expect(empty && !titled(*empty, "Bus enabled"), "An empty bus cannot announce a spurious bypass");
    auto* group = fxBusControls(editor, "Bus 1 - Chain and routing");
    Component::SafePointer<Component> toggle(group ? titled(*group, "Bus enabled") : nullptr);
    expect(toggle != nullptr, "A populated bus has a bypass switch");
    if (toggle != nullptr) {
      editor.ensureComponentVisible(toggle);
      toggle->grabKeyboardFocus();
      spoken.messages.clear();
      atlas::speech::settings().other = true;
      auto* peer = editor.getPeer();
      peer->handleKeyPress(KeyPress(KeyPress::returnKey));
      pumpEditorEvents();
#if JUCE_WINDOWS
      expect(toggle && toggle->getAccessibilityHandler()->getValueInterface() == nullptr,
             "Windows exposes the checkbox through Toggle without a read-only text value");
      expect(spoken.messages.size() == 1 && spoken.messages[0] == "Bypassed",
             "Windows speaks the bypass state once even with Other enabled");
#else
      expect(!spoken.messages.contains("Bypassed"), "VoiceOver reads the toggle state itself");
#endif
      peer->handleKeyPress(KeyPress(KeyPress::tabKey));
      expect(toggle && !toggle->hasKeyboardFocus(false), "Tab leaves the switch");
      peer->handleKeyPress(KeyPress(KeyPress::tabKey, ModifierKeys::shiftModifier, 0));
      pumpEditorEvents();
      expect(toggle && toggle->hasKeyboardFocus(false) && !toggle->getAccessibilityHandler()->getCurrentState().isChecked(),
             "Shift Tab returns to the unchecked bus switch");
      auto* enabled = synth.getControls().at("bus_1_fx_slot_2_enabled");
      close(enabled->value(), 0, "The effect stays bypassed");
      if (toggle) {
        const auto& actions = toggle->getAccessibilityHandler()->getActions();
        actions.invoke(AccessibilityActionType::toggle);
        close(enabled->value(), 1, "The first accessibility action enables the effect");
        actions.invoke(AccessibilityActionType::toggle);
        pumpEditorEvents();
        close(enabled->value(), 0, "A second immediate action bypasses it again");
      }
    }
    editor.removeFromDesktop();
  }

  void testNavigationSpeechSetting() {
    SpokenMessages spoken;
    SynthPlugin synth;
    SynthEditor editor(synth);
    editor.updateFullGui();
    editor.addToDesktop(0);
    editor.setVisible(true);
    pumpEditorEvents();
    for (bool navigation : { true, false }) {
      atlas::speech::settings().navigation = navigation;
      spoken.messages.clear();
      editor.keyPressed(KeyPress('2', ModifierKeys::ctrlModifier, 0));
      editor.keyPressed(characterKey('v'));
      editor.keyPressed(characterKey('l'));
      editor.keyPressed(characterKey('m'));
      editor.keyPressed(characterKey('8'));
      const StringArray headings { "Bus 2", "Voice and performance", "LFOs", "Modulation routing",
                                   "Modulation eight, empty" };
      expect(navigation ? spoken.messages == headings : spoken.messages.isEmpty(),
             "Only Navigation controls shortcut announcements");
    }
    editor.removeFromDesktop();
  }

  void testSampleModeAndSliceMenu() {
    SpokenMessages spoken;
    SynthPlugin synth;
    synth.parameterChanged("osc_1_type", float(vital::source_types::kSample));
    auto* sample = synth.getSample(0);
    std::vector<float> audio(48000);
    sample->loadSample(audio.data(), int(audio.size()), 48000);
    SynthEditor editor(synth);
    editor.updateFullGui();
    editor.addToDesktop(0);
    editor.setVisible(true);
    editor.toFront(true);
    pumpEditorEvents();
    auto* mode = editorSection(editor, "Oscillator 1 sample mode");
    auto* classic = mode ? titled(*mode, "Classic") : nullptr;
    auto* slicer = mode ? titled(*mode, "Slicer") : nullptr;
    expect(classic && slicer, "Sample mode offers Classic and Slicer");
    if (classic && slicer) {
      classic->getAccessibilityHandler()->getActions().invoke(AccessibilityActionType::toggle);
      expect(classic->getAccessibilityHandler()->getCurrentState().isChecked() &&
                 !slicer->getAccessibilityHandler()->getCurrentState().isChecked(),
             "Activating the selected radio button keeps Classic selected");
      slicer->getAccessibilityHandler()->getActions().invoke(AccessibilityActionType::press);
      pumpUntil([&] { return titled(editor, "Slices editor") != nullptr; });
    }
    auto* slices = titled(editor, "Slices editor");
    expect(slices != nullptr, "Choosing Slicer exposes the Slices editor");
    if (slices) {
      editor.ensureComponentVisible(slices);
      slices->grabKeyboardFocus();
      auto* peer = editor.getPeer();
      peer->handleKeyPress(KeyPress(KeyPress::downKey));
      const auto before = sample->slices();
      peer->handleKeyPress(KeyPress('M', ModifierKeys::shiftModifier, 'M'));
      expect(Component::getCurrentlyModalComponent() != nullptr, "Shift M opens the slice menu");
      spoken.messages.clear();
      peer->handleKeyPress(KeyPress(KeyPress::leftKey));
      expect(sample->slices() == before && spoken.messages.isEmpty(),
             "Left in the menu neither moves the slice nor announces an edit");
      PopupMenu::dismissAllActiveMenus();
      pumpEditorEvents();
    }
    editor.removeFromDesktop();
  }

  // Without NVDA, other screen readers get a UI Automation notification raised
  // on the focused control's JUCE element. Check that JUCE's element accepts it.
  void testUiaNotificationOnJuceElement() {
#if JUCE_WINDOWS
    TextButton control("Notification target");
    control.setSize(120, 30);
    control.addToDesktop(0);
    control.setVisible(true);
    pumpEditorEvents();
    auto* handler = control.getAccessibilityHandler();
    expect(handler != nullptr && handler->getNativeImplementation() != nullptr,
           "a JUCE control on the desktop has a native accessibility element");
    if (handler != nullptr)
      expect(atlas::windows_screen_reader::raiseNotification(handler->getNativeImplementation(),
                                                             L"Atlas notification test", false),
             "a UI Automation notification can be raised on a JUCE control");
    control.removeFromDesktop();
#endif
  }

  // With NVDA running, an announcement goes to NVDA itself (never SAPI).
  void testAnnouncementsReachNvda() {
    if (!atlas::speech::isNvdaRunning()) {
      std::cout << "  NVDA is not running; skipped the NVDA speech check\n";
      return;
    }
    const auto route = atlas::speech::announce("Atlas speech test",
                                               AccessibilityHandler::AnnouncementPriority::high);
    expect(route == atlas::speech::Route::kNvda, "with NVDA running, announcements are spoken by NVDA");
    std::cout << "  NVDA spoke the test announcement\n";
  }
}
