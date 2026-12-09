#pragma once

// The library layout (library_layout.h): where a path sits, the banks and
// kind folders a library holds, the migration from both older layouts, stray
// banks filed into Third Party, and bank archives written, imported and
// merged. Everything runs in a temporary Atlas folder with a config and
// favourites file of its own.
// Included after editor_accessibility_tests.h, whose helpers it uses.

#include "library_layout.h"
#include "load_save.h"
#include "line_generator.h"

#include <thread>

namespace {
  namespace lib = atlas::library;

  struct LayoutTestLibrary {
    File folder = File::getSpecialLocation(File::tempDirectory).getNonexistentChildFile("AtlasLayoutTest", "", false);
    TemporaryFile config { ".config" };
    TemporaryFile favourites { ".favorites" };

    explicit LayoutTestLibrary(int layout_version = -1, const String& default_bank = {}) {
      folder.createDirectory();
      json contents = json::object();
      contents["data_directory"] = folder.getFullPathName().toStdString();
      if (layout_version >= 0)
        contents["library_layout"] = layout_version;
      if (default_bank.isNotEmpty())
        contents["default_bank"] = default_bank.toStdString();
      config.getFile().replaceWithText(contents.dump());
      LoadSave::setConfigFileForTesting(config.getFile());
      LoadSave::setFavoritesFileForTesting(favourites.getFile());
    }
    ~LayoutTestLibrary() {
      LoadSave::setConfigFileForTesting({});
      LoadSave::setFavoritesFileForTesting({});
      folder.deleteRecursively();
    }
    bool isolated() const { return LoadSave::getDataDirectory() == folder; }
  };

  // Keeps what an editor says away from the user's screen reader.
  struct QuietSpeech {
    QuietSpeech() { atlas::speech::setObserverForTesting([](const String&) {}); }
    ~QuietSpeech() { atlas::speech::setObserverForTesting({}); }
  };

  // A preset file as Atlas writes one: sorted keys, so "author" comes first
  // and the metadata readers find it, padded past their minimum size.
  bool writeLayoutPreset(const File& file, const String& author, const String& style = "Bass",
                         const json& settings = json::object()) {
    json data;
    data["author"] = author.toStdString();
    data["comments"] = "A preset written by the layout test, padded past the metadata reader's minimum size.";
    data["preset_name"] = file.getFileNameWithoutExtension().toStdString();
    data["preset_style"] = style.toStdString();
    data["settings"] = settings;
    return file.getParentDirectory().createDirectory() && file.replaceWithText(String(data.dump()));
  }

  bool writeLayoutFile(const File& file, const String& text = "Atlas layout test file") {
    return file.getParentDirectory().createDirectory() && file.replaceWithText(text);
  }

  // Migration.txt, its paths read with slashes: Windows writes them with
  // backslashes, as it shows every path.
  String migrationLog(const File& data) {
    return lib::migrationLogFile(data).loadFileAsString().replaceCharacter('\\', '/');
  }

  // Checks that each path exists, or with a leading '!' that it does not.
  void expectLayout(const File& data, const StringArray& paths, const std::string& when) {
    for (const auto& path : paths) {
      const bool absent = path.startsWithChar('!');
      const String relative = absent ? path.substring(1) : path;
      const bool there = data.getChildFile(relative).exists();
      expect(there != absent, when + (absent ? " there is no " : " there is ") + relative.toStdString());
    }
  }

  void testLocateFindsLibraryBankKindAndCategory() {
    LayoutTestLibrary library;
    expect(library.isolated(), "the test's Atlas folder is its own temporary folder");
    if (!library.isolated())
      return;
    const File data = library.folder;

    expect(lib::libraryName(lib::Library::kThirdParty) == "Third Party" &&
               lib::libraryName(lib::Library::kFactory) == "Factory" &&
               lib::libraryName(lib::Library::kUser) == "User" &&
               lib::libraryName(lib::Library::kCommunity) == "Community",
           "the four library names");
    lib::Library parsed;
    expect(lib::libraryFromName("Community", parsed) && parsed == lib::Library::kCommunity &&
               !lib::libraryFromName("Other", parsed),
           "a library is found by name, and Other is none");
    StringArray folder_names;
    for (lib::Kind kind : lib::kinds())
      folder_names.add(lib::kindFolderName(kind));
    expect(folder_names == StringArray { "Banks", "Wavetables", "Multisamples", "Samples", "LFO Presets", "FX Presets",
                                         "Impulse Responses" },
           "a library's folders, in order: " + folder_names.joinIntoString(", ").toStdString());
    lib::Kind kind;
    expect(lib::archiveFolderName(lib::Kind::kLfos) == "LFOs" && lib::archiveFolderName(lib::Kind::kPresets) == "Presets" &&
               lib::kindFromFolderName("LFOs", kind) && kind == lib::Kind::kLfos &&
               lib::kindFromFolderName("FX Presets", kind) && kind == lib::Kind::kFx &&
               lib::kindFromFolderName("Banks", kind) && kind == lib::Kind::kPresets &&
               lib::kindFromFolderName("Presets", kind) && kind == lib::Kind::kPresets &&
               !lib::kindFromFolderName("Skins", kind),
           "a kind is found by its library or archive folder name, and Skins is none");

    const lib::Location preset = lib::locate(data.getChildFile("Third Party/Banks/VR Vol 1/Bass/Sub/x.atp"), data);
    expect(preset.in_library && preset.library == lib::Library::kThirdParty && preset.in_kind &&
               preset.kind == lib::Kind::kPresets && preset.bank == "VR Vol 1" && preset.pack.isEmpty() &&
               preset.category() == "Bass / Sub",
           "a third-party preset: library, bank and category from its folders");
    const lib::Location community = lib::locate(data.getChildFile("Community/Banks/jay/Lead/g.atp"), data);
    expect(community.library == lib::Library::kCommunity && community.bank == "jay" && community.category() == "Lead",
           "a community preset: the uploader is the bank, the style the category");
    const lib::Location loose_preset = lib::locate(data.getChildFile("User/Banks/x.atp"), data);
    expect(loose_preset.in_kind && loose_preset.bank.isEmpty(), "a preset directly in Banks has no bank");
    const lib::Location table = lib::locate(data.getChildFile("User/Wavetables/Serum/Bass/w.wav"), data);
    expect(table.in_kind && table.kind == lib::Kind::kWavetables && table.pack == "Serum" && table.bank.isEmpty() &&
               table.folders == StringArray { "Bass" },
           "a wavetable in a pack: the pack and its folders");
    const lib::Location loose_table = lib::locate(data.getChildFile("User/Wavetables/w.att"), data);
    expect(loose_table.in_kind && loose_table.pack.isEmpty(), "a wavetable directly in Wavetables has no pack");
    const lib::Location default_patch = lib::locate(data.getChildFile("User/Default.atp"), data);
    expect(default_patch.in_library && default_patch.library == lib::Library::kUser && !default_patch.in_kind,
           "a file at the library level is in no kind folder");
    expect(data.getChildFile("User/Banks/My Bank").createDirectory().wasOk(), "a bank folder is made");
    const lib::Location bank_folder = lib::locate(data.getChildFile("User/Banks/My Bank"), data);
    expect(bank_folder.in_kind && bank_folder.bank == "My Bank" && bank_folder.folders.isEmpty(),
           "a bank folder locates as its bank");
    expect(!lib::locate(data.getChildFile("User/Skins/x"), data).in_kind, "a folder that is no kind leaves the kind unset");
    expect(!lib::locate(File::getSpecialLocation(File::tempDirectory).getChildFile("elsewhere.atp"), data).in_library,
           "a file outside the Atlas folder is in no library");
    expect(!lib::locate(data.getChildFile("Other/x.atp"), data).in_library, "a top-level folder that is no library");

    const String legal = lib::legalName("../Sneaky: Bass?", "x");
    expect(legal.isNotEmpty() && !legal.containsAnyOf("/\\:?") && !legal.startsWithChar('.'),
           "a legal name has no separators, colons or leading dots: " + legal.toStdString());
    expect(lib::legalName("   ", "Fallback") == "Fallback" && lib::legalName("..", "Fallback") == "Fallback",
           "nothing left gives the fallback");
    expect(lib::bankDirectory(lib::Library::kUser, "a/b", data).getParentDirectory() == data.getChildFile("User/Banks"),
           "a bank name with a separator stays one folder");
    expect(lib::packDirectory(lib::Library::kCommunity, lib::Kind::kMultisamples, "jay", data) ==
               data.getChildFile("Community/Multisamples/jay") &&
               lib::kindDirectory(lib::Library::kFactory, lib::Kind::kFx, data) == data.getChildFile("Factory/FX Presets"),
           "kind and pack folders");
  }

  void testBanksAndKindFoldersAreListed() {
    LayoutTestLibrary library;
    if (!library.isolated())
      return;
    const File data = library.folder;
    for (const char* folder : { "User/Banks/Alpha", "User/Banks/beta", "User/Banks/Gamma 10", "User/Banks/Gamma 2",
                                "User/Wavetables/Serum", "Community/Banks/jay", "Community/Archives/jay",
                                "Community/Previews/Presets/jay", "Third Party/Samples/VR", "Factory/Banks/Atlas" })
      expect(data.getChildFile(folder).createDirectory().wasOk(), std::string("made ") + folder);
    writeLayoutPreset(data.getChildFile("User/Default.atp"), "");

    const StringArray user_banks = lib::bankNames(lib::Library::kUser, data);
    expect(user_banks == StringArray { "Alpha", "beta", "Gamma 2", "Gamma 10" },
           "User banks in natural order: " + user_banks.joinIntoString(", ").toStdString());
    expect(lib::bankNames(lib::Library::kCommunity, data) == StringArray { "jay" },
           "Community's banks are its Banks folder's, not its archives or previews");
    expect(lib::bankFolders(data).size() == 6, "every library's banks, library by library");

    const auto presets = lib::kindFolders(lib::Kind::kPresets, data);
    expect(presets.size() == 3 && presets[0] == data.getChildFile("Factory/Banks") &&
               presets[1] == data.getChildFile("User/Banks") && presets[2] == data.getChildFile("Community/Banks"),
           "the Banks folders of every library, Factory first and Community last");
    expect(LoadSave::getPresetDirectories() == presets, "LoadSave scans the same folders for presets");
    expect(LoadSave::getWavetableDirectories() == std::vector<File> { data.getChildFile("User/Wavetables") } &&
               LoadSave::getSampleDirectories() == std::vector<File> { data.getChildFile("Third Party/Samples") } &&
               LoadSave::getSkinDirectories().empty(),
           "the other kinds are each library's kind folder, and there are no skins");

    expect(lib::defaultBankName() == "My Bank", "the default bank is My Bank until one is saved into");
    lib::setDefaultBankName("Alessio");
    expect(lib::defaultBankName() == "Alessio", "the default bank is remembered in the config");
    expect(LoadSave::getUserPresetDirectory() == data.getChildFile("User/Banks/Alessio") &&
               data.getChildFile("User/Banks/Alessio").isDirectory(),
           "the user preset directory is the default bank, made on demand");
    expect(LoadSave::getUserLfoDirectory() == data.getChildFile("User/LFO Presets") &&
               LoadSave::getUserFxDirectory() == data.getChildFile("User/FX Presets") &&
               LoadSave::getUserWavetableDirectory() == data.getChildFile("User/Wavetables"),
           "LFO, FX and wavetable saves go to the User library's kind folders");
    lib::setDefaultBankName("../ /");
    expect(lib::defaultBankName() == "My Bank", "an illegal default bank name falls back");
  }

  // The first layout: libraries holding kind folders, imported banks at the
  // top of the Atlas folder, community presets under Community/Presets and
  // its archives under Community/Banks, loose user files and a hand-made
  // Factory.
  void testMigrationFromTheFirstLayout() {
    LayoutTestLibrary library;
    if (!library.isolated())
      return;
    const File data = library.folder;
    auto preset = [&](const char* relative, const String& author = "Alessio") {
      expect(writeLayoutPreset(data.getChildFile(relative), author), std::string("wrote ") + relative);
    };
    auto file = [&](const char* relative) {
      expect(writeLayoutFile(data.getChildFile(relative)), std::string("wrote ") + relative);
    };
    preset("Avant/Presets/Drop Bass/a.atp", "Avant");
    file("Avant/Wavetables/w.wav");
    preset("Hamo/Presets/h.atp", "Hamo");
    file("Community/Banks/jay/Hamo.atb");
    preset("Community/Presets/jay/Lead/g.atp", "Jay");
    file("Community/Previews/Presets/jay/g preview.mp3");
    preset("User/Presets/loose1.atp");
    preset("User/Presets/loose2.atp");
    preset("User/Presets/loose3.atp", "Someone else");
    preset("User/Presets/Default.atp", "");
    preset("User/Presets/IDK/x.atp");
    preset("User/Presets/IDK/Sub/y.atp");
    file("User/Presets/.DS_Store");
    file("User/Wavetables/Serum/Bass/w.wav");
    file("User/Wavetables/loose.att");
    file("User/LFOs/l.ats");
    expect(data.getChildFile("User/Skins").createDirectory().wasOk(), "an empty skins folder");
    preset("Factory/Presets/Vital/v.atp", "Vital");
    preset("Factory/Presets/Oscillator Slots/o.atp", "Atlas");
    preset("Factory/Presets/stray.atp", "Vital");
    file("Factory/LFOs/Basic/b.ats");
    file("Factory/Wavetables/Vital/t.wav");
    file("Factory/Samples/Tape/Vinyl 1.wav");
    file("Factory/FX/Analogue/a.atf");
    file("Notes/readme.txt");
    file("packs.json");
    json favourites = json::object();
    favourites[data.getChildFile("User/Presets/loose1.atp").getFullPathName().toStdString()] = 1;
    favourites[data.getChildFile("Avant/Presets/Drop Bass/a.atp").getFullPathName().toStdString()] = 1;
    favourites["/Elsewhere/x.atp"] = 1;
    LoadSave::saveJsonToFavorites(favourites);
    expect(lib::needsMigration(), "a config without a layout version needs the migration");

    const lib::MigrationReport report = lib::migrate(data);
    expect(report.ran && report.problems.isEmpty(),
           "the migration ran without problems: " + report.problems.joinIntoString("; ").toStdString());
    expect(report.default_bank == "Alessio", "the loose presets' author names the default bank: " +
                                                 report.default_bank.toStdString());
    expectLayout(data, {
      "Third Party/Banks/Avant/Drop Bass/a.atp", "Third Party/Wavetables/Avant/w.wav", "!Avant",
      "Community/Banks/Hamo/h.atp", "!Hamo", "Community/Archives/jay/Hamo.atb",
      "Community/Banks/jay/Lead/g.atp", "!Community/Presets", "Community/Previews/Presets/jay/g preview.mp3",
      "User/Banks/Alessio/loose1.atp", "User/Banks/Alessio/loose2.atp", "User/Banks/Alessio/loose3.atp",
      "User/Default.atp", "User/Banks/IDK/x.atp", "User/Banks/IDK/Sub/y.atp",
      "User/Wavetables/Serum/Bass/w.wav", "User/Wavetables/loose.att", "User/LFO Presets/l.ats",
      "!User/Presets", "!User/LFOs", "!User/Skins",
      "Factory/Banks/Vital/v.atp", "Factory/Banks/Atlas/Oscillator Slots/o.atp", "Factory/Banks/Vital/stray.atp",
      "Factory/LFO Presets/Basic/b.ats", "Factory/Wavetables/Vital/t.wav", "Factory/Samples/Tape/Vinyl 1.wav",
      "Factory/FX Presets/Analogue/a.atf", "!Factory/Presets", "!Factory/LFOs", "!Factory/FX",
      "Notes/readme.txt", "packs.json"
    }, "after migrating the first layout");
    expect(lib::migrationLogFile(data).existsAsFile() &&
               migrationLog(data).contains("Moved User/Presets/IDK to User/Banks/IDK"),
           "Migration.txt lists the moves");

    const json rewritten = LoadSave::getFavoritesJson();
    expect(rewritten.count(data.getChildFile("User/Banks/Alessio/loose1.atp").getFullPathName().toStdString()) == 1 &&
               rewritten.count(data.getChildFile("Third Party/Banks/Avant/Drop Bass/a.atp").getFullPathName().toStdString()) == 1 &&
               rewritten.count("/Elsewhere/x.atp") == 1 && rewritten.size() == 3,
           "favourites follow their files and others stay");
    expect(report.favourites == 2, "two favourites were rewritten");
    expect(!lib::needsMigration(), "the config records the layout version");

    const lib::MigrationReport again = lib::migrate(data);
    expect(again.ran && again.moves == 0 && again.problems.isEmpty(), "a second run finds nothing to move");
    expect(lib::defaultBankName() == "Alessio", "the default bank stays");

    Array<File> presets;
    LoadSave::getAllPresets(presets);
    expect(presets.size() == 11, "eleven presets are listed, the default patch not among them: " +
                                     std::to_string(presets.size()));
  }

  // The second layout: libraries holding bank folders of kinds.
  void testMigrationFromTheSecondLayout() {
    LayoutTestLibrary library(2, "JayLadder");
    if (!library.isolated())
      return;
    const File data = library.folder;
    auto preset = [&](const char* relative, const String& author = "JayLadder") {
      expect(writeLayoutPreset(data.getChildFile(relative), author), std::string("wrote ") + relative);
    };
    auto file = [&](const char* relative) {
      expect(writeLayoutFile(data.getChildFile(relative)), std::string("wrote ") + relative);
    };
    preset("User/JayLadder/Presets/a.atp");
    file("User/JayLadder/Wavetables/Monkey.vitaltable");
    file("User/JayLadder/FX/Bus.atfx");
    preset("User/IDK/Presets/x.atp");
    preset("User/IDK/Presets/Sub/y.atp");
    file("User/IDK/Multisamples/Piano/p.sfz");
    file("User/Serum/Wavetables/Bass/w.wav");
    file("User/Serum/Samples/s.wav");
    const bool drums_link = File::createSymbolicLink(data.getChildFile("User/Serum/Samples/Drums"),
                                                     data.getChildFile("Factory/Atlas/Samples").getFullPathName(), true);
    // A linked Multisamples folder moves as a link into the library's
    // Multisamples, where a lookup by hash finds its instruments, and a
    // saved path finds one without a manifest.
    const File keys = data.getSiblingFile(data.getFileName() + " keys");
    lib::InstrumentManifest keys_manifest;
    keys_manifest.hash = "keys";
    keys_manifest.entry = "k.sfz";
    const bool keys_link = writeLayoutFile(keys.getChildFile("Keys/k.sfz")) && writeLayoutFile(keys.getChildFile("Loose/l.sfz")) &&
                           lib::writeInstrumentManifest(keys.getChildFile("Keys"), keys_manifest) &&
                           File::createSymbolicLink(data.getChildFile("User/Serum/Multisamples"), keys.getFullPathName(), true);
    preset("User/Default.atp", "");
    preset("Third Party/VR/Presets/v.atp", "VR");
    file("Third Party/VR/Wavetables/t.wav");
    preset("Third Party/KLING/Presets/k.atp", "Kling");
    file("Third Party/KLING/LFOs/l.ats");
    preset("Community/jay/Presets/Bass/b.atp", "Jay");
    file("Community/Banks/jay/Hamo.atb");
    file("Community/Previews/Presets/jay/p.mp3");
    preset("Factory/Atlas/Presets/Oscillator Slots/o.atp", "Atlas");
    file("Factory/Atlas/Wavetables/Filter Wavetables/f.wav");
    file("Factory/Atlas/Samples/Tape/Vinyl 1.wav");
    file("Factory/Atlas/FX/Analogue/a.atf");
    preset("Factory/Vital/Presets/v.atp", "Vital");
    file("Factory/Vital/LFOs/Basic/b.ats");
    file("Migration.txt");
    json favourites = json::object();
    favourites[data.getChildFile("User/JayLadder/Presets/a.atp").getFullPathName().toStdString()] = 1;
    LoadSave::saveJsonToFavorites(favourites);
    expect(lib::needsMigration(), "the second layout needs the migration");

    const lib::MigrationReport report = lib::migrate(data);
    expect(report.ran && report.problems.isEmpty(),
           "the migration ran without problems: " + report.problems.joinIntoString("; ").toStdString());
    expect(report.default_bank == "JayLadder", "the default bank stays JayLadder");
    expectLayout(data, {
      "User/Banks/JayLadder/a.atp", "User/Wavetables/Monkey.vitaltable", "User/FX Presets/Bus.atfx",
      "User/Banks/IDK/x.atp", "User/Banks/IDK/Sub/y.atp", "User/Multisamples/Piano/p.sfz",
      "User/Wavetables/Serum/Bass/w.wav", "User/Samples/Serum/s.wav", "User/Default.atp",
      "!User/JayLadder", "!User/IDK", "!User/Serum",
      "Third Party/Banks/VR/v.atp", "Third Party/Wavetables/VR/t.wav", "Third Party/Banks/KLING/k.atp",
      "Third Party/LFO Presets/KLING/l.ats", "!Third Party/VR", "!Third Party/KLING",
      "Community/Banks/jay/Bass/b.atp", "Community/Archives/jay/Hamo.atb", "Community/Previews/Presets/jay/p.mp3",
      "!Community/jay",
      "Factory/Banks/Atlas/Oscillator Slots/o.atp", "Factory/Wavetables/Filter Wavetables/f.wav",
      "Factory/Samples/Tape/Vinyl 1.wav", "Factory/FX Presets/Analogue/a.atf", "Factory/Banks/Vital/v.atp",
      "Factory/LFO Presets/Basic/b.ats", "!Factory/Atlas", "!Factory/Vital"
    }, "after migrating the second layout");
    expect(LoadSave::getFavoritesJson().count(
               data.getChildFile("User/Banks/JayLadder/a.atp").getFullPathName().toStdString()) == 1,
           "the favourite follows its preset");
    expect(!drums_link || data.getChildFile("User/Samples/Serum/Drums").isSymbolicLink(),
           "the user's own folder link moves with its folder, as a link");
    const File keys_pack = data.getChildFile("User/Multisamples/Serum");
    expect(!keys_link || (keys_pack.isSymbolicLink() && keys.getChildFile("Keys/k.sfz").existsAsFile() &&
                          lib::findInstrumentByHash("keys", data.getChildFile("User")) == keys_pack.getChildFile("Keys/k.sfz") &&
                          lib::instrumentFolderOf(keys_pack.getChildFile("Keys/k.sfz"), data) == keys_pack.getChildFile("Keys") &&
                          lib::currentPath(data.getChildFile("User/Serum/Multisamples/Loose/l.sfz")) ==
                              keys_pack.getChildFile("Loose/l.sfz") &&
                          lib::instrumentFolderOf(keys_pack.getChildFile("Loose/l.sfz"), data) == keys_pack.getChildFile("Loose")),
           "a linked Multisamples folder moves as a link, and its instruments are found in it");
    keys.deleteRecursively();
    expect(migrationLog(data).contains("Moved User/Serum/Wavetables to User/Wavetables/Serum"),
           "the log appends to the earlier one");
    expect(lib::bankNames(lib::Library::kUser, data) == StringArray { "IDK", "JayLadder" },
           "the packs are no banks: " + lib::bankNames(lib::Library::kUser, data).joinIntoString(", ").toStdString());
  }

  void testStrayBankIsAdopted() {
    LayoutTestLibrary library;
    if (!library.isolated())
      return;
    const File data = library.folder;
    lib::migrate(data);
    expect(writeLayoutPreset(data.getChildFile("Dropped/Presets/d.atp"), "Someone") &&
               writeLayoutFile(data.getChildFile("Dropped/Wavetables/w.att")) &&
               writeLayoutFile(data.getChildFile("Loose/readme.txt")),
           "a bank dropped at the top of the Atlas folder, and a folder that is no bank");
    json favourites = json::object();
    favourites[data.getChildFile("Dropped/Presets/d.atp").getFullPathName().toStdString()] = 1;
    LoadSave::saveJsonToFavorites(favourites);

    const auto moves = lib::adoptStrayBanks(data);
    expectLayout(data, { "Third Party/Banks/Dropped/d.atp", "Third Party/Wavetables/Dropped/w.att", "!Dropped",
                         "Loose/readme.txt" },
                 "after filing the dropped bank");
    expect(moves.size() == 2, "two folders moved");
    expect(LoadSave::getFavoritesJson().count(
               data.getChildFile("Third Party/Banks/Dropped/d.atp").getFullPathName().toStdString()) == 1,
           "its favourite followed it");
    expect(lib::adoptStrayBanks(data).empty(), "a second look finds nothing");
    // Absolute paths on every platform: "/a" is none on Windows.
    const File a = data.getChildFile("a"), x = data.getChildFile("x"), z = data.getChildFile("z");
    expect(lib::movedPath(a.getChildFile("b/c.atp").getFullPathName(), { { a.getChildFile("b"), x.getChildFile("y") },
                                                                          { a, z } }) ==
                   x.getChildFile("y/c.atp").getFullPathName() &&
               lib::movedPath(a.getChildFile("other.atp").getFullPathName(), { { a.getChildFile("b"), x.getChildFile("y") } }) ==
                   a.getChildFile("other.atp").getFullPathName() &&
               lib::movedPath(a.getChildFile("bb/c.atp").getFullPathName(), { { a.getChildFile("b"), x } }) ==
                   a.getChildFile("bb/c.atp").getFullPathName(),
           "a path follows the longest moved folder it sits in");
#if JUCE_WINDOWS
    // Windows file names ignore case: a path written HAMO is in the folder Hamo.
    expect(lib::movedPath(a.getChildFile("HAMO Bank/Bass.atp").getFullPathName(), { { a.getChildFile("Hamo Bank"), x } }) ==
               x.getChildFile("Bass.atp").getFullPathName(),
           "a path follows its folder whatever the case of its letters");
#endif
  }

#if JUCE_WINDOWS
  // Windows refuses some names a Mac takes, and compares names without case.
  // A bank typed as Aux is the folder Aux_, as a community download's folder
  // would be (atlas::community::systemFileName). A favourite saved as
  // ...\HAMO Speed Garage Bank\... while the folder reads Hamo Speed Garage
  // Bank (Windows found the preset either way) follows its preset through
  // the migration and is written as the folder reads.
  void testWindowsNamesAndCase() {
    expect(lib::legalName("Aux", "Bank") == "Aux_" && lib::legalName("nul.bank", "Bank") == "nul_.bank" &&
               lib::legalName("COM1 sounds", "Bank") == "COM1 sounds" && lib::legalName("Lpt9", "Bank") == "Lpt9_",
           "a device name gets an underscore, and only a device name: " + lib::legalName("Aux", "Bank").toStdString());
    const String control = String::charToString(static_cast<juce_wchar>(1));
    expect(lib::legalName("Two" + control + "Lines", "Bank") == "Two Lines" &&
               lib::legalName(control + ".Hidden", "Bank") == "Hidden",
           "control characters become spaces and the name stays visible: " +
               lib::legalName(control + ".Hidden", "Bank").toStdString());

    LayoutTestLibrary library;
    if (!library.isolated())
      return;
    const File data = library.folder;
    expect(lib::bankDirectory(lib::Library::kUser, "con", data) == data.getChildFile("User/Banks/con_") &&
               lib::packDirectory(lib::Library::kUser, lib::Kind::kSamples, "PRN", data) ==
                   data.getChildFile("User/Samples/PRN_"),
           "banks and packs take the same names");
    lib::setDefaultBankName("Aux");
    expect(lib::defaultBankName() == "Aux_" && LoadSave::getUserPresetDirectory() == data.getChildFile("User/Banks/Aux_") &&
               data.getChildFile("User/Banks/Aux_").isDirectory(),
           "a default bank typed as Aux is saved into Aux_");

    // The first layout, with favourites saved before the bank's folder was
    // renamed to other capitals.
    expect(writeLayoutPreset(data.getChildFile("User/Presets/Hamo Speed Garage Bank/Bass Alloy.atp"), "Hamo") &&
               writeLayoutPreset(data.getChildFile("User/Presets/Hamo Speed Garage Bank/Pad Cloud.atp"), "Hamo") &&
               writeLayoutPreset(data.getChildFile("User/Presets/loose.atp"), "Hamo"),
           "a bank of presets and a loose one");
    const String old_bank = data.getChildFile("User/Presets/HAMO Speed Garage Bank").getFullPathName();
    json favourites = json::object();
    favourites[(old_bank + "\\Bass Alloy.atp").toStdString()] = 1;
    favourites[(old_bank + "\\Pad Cloud.atp").toStdString()] = 1;
    favourites[data.getChildFile("USER/PRESETS/LOOSE.ATP").getFullPathName().toStdString()] = 1;
    LoadSave::saveJsonToFavorites(favourites);
    const lib::MigrationReport report = lib::migrate(data);
    expect(report.ran && report.problems.isEmpty(), "the migration ran without problems");
    expect(report.favourites == 3, "every favourite was rewritten: " + std::to_string(report.favourites));
    const json rewritten = LoadSave::getFavoritesJson();
    const String bank = data.getChildFile("User/Banks/Hamo Speed Garage Bank").getFullPathName();
    expect(rewritten.size() == 3 && rewritten.count((bank + "\\Bass Alloy.atp").toStdString()) == 1 &&
               rewritten.count((bank + "\\Pad Cloud.atp").toStdString()) == 1 &&
               rewritten.count(data.getChildFile("User/Banks/Hamo/loose.atp").getFullPathName().toStdString()) == 1,
           "each favourite names its preset's new place as the folders read: " + rewritten.dump());
    for (const auto& entry : rewritten.items())
      expect(File(String(entry.key())).existsAsFile(), "the favourite's preset is there: " + entry.key());
  }
#endif

  void testBankArchivesRoundTrip() {
    LayoutTestLibrary library;
    if (!library.isolated())
      return;
    const File data = library.folder;
    lib::migrate(data);
    const File bank = data.getChildFile("User/Banks/Alpha");
    const File piano = data.getChildFile("User/Multisamples/Piano");
    json instrument_settings = json::object();
    instrument_settings["osc_1_multisample"] = { { "format", "sfz" }, { "name", "piano" },
                                                 { "path", piano.getChildFile("piano.sfz").getFullPathName().toStdString() },
                                                 { "hash", "0123456789abcdef0123456789abcdef" }, { "entry", "piano.sfz" },
                                                 { "library_instrument", "Piano/piano.sfz" } };
    lib::InstrumentManifest manifest;
    manifest.hash = "0123456789abcdef0123456789abcdef";
    manifest.entry = "piano.sfz";
    manifest.format = "sfz";
    manifest.name = "piano";
    manifest.valid = true;
    expect(writeLayoutPreset(bank.getChildFile("Bass/a.atp"), "Alessio") &&
               writeLayoutPreset(bank.getChildFile("b.atp"), "Alessio", "Keys", instrument_settings) &&
               writeLayoutFile(bank.getChildFile(".DS_Store")) &&
               writeLayoutFile(data.getChildFile("User/Wavetables/Alpha/w.att")) &&
               writeLayoutFile(data.getChildFile("User/Samples/Other/x.wav")) &&
               writeLayoutFile(piano.getChildFile("piano.sfz"), "<region> sample=Samples/c4.wav") &&
               writeLayoutFile(piano.getChildFile("Samples/c4.wav"), "RIFF") &&
               lib::writeInstrumentManifest(piano, manifest),
           "a bank, a pack of its name, another pack and the instrument one of its presets plays");
    expect(lib::findInstrumentByHash(manifest.hash.toStdString(), data.getChildFile("User")) ==
               piano.getChildFile("piano.sfz") &&
               lib::instrumentFolderOf(piano.getChildFile("Samples/c4.wav"), data) == piano,
           "the instrument is found by its hash, and its folder from any of its files");

    const File archive = File::getSpecialLocation(File::tempDirectory).getNonexistentChildFile("Alpha", ".atb", false);
    const lib::ArchiveResult written = lib::writeBankArchive(bank, archive);
    expect(written.ok() && written.added == 6, "the bank's presets, its pack and the instrument are archived: " +
                                                   std::to_string(written.added) + " " + written.error.toStdString());
    {
      FileInputStream input(archive);
      ZipFile zip(input);
      expect(lib::archiveBankName(zip) == "Alpha", "the archive's bank folder is its name");
      StringArray names;
      for (int i = 0; i < zip.getNumEntries(); ++i)
        names.add(zip.getEntry(i)->filename);
      expect(names.contains("Alpha/Presets/Bass/a.atp") && names.contains("Alpha/Wavetables/w.att") &&
                 names.contains("Alpha/Multisamples/Piano/Samples/c4.wav") &&
                 names.contains("Alpha/Multisamples/Piano/atlas-multisample.json") &&
                 !names.contains("Alpha/Samples/x.wav"),
             "laid out by kind, with the pack of its name and no other: " + names.joinIntoString(", ").toStdString());
    }

    const File other = File::getSpecialLocation(File::tempDirectory).getNonexistentChildFile("AtlasLayoutOther", "", false);
    other.createDirectory();
    lib::ImportResult imported = lib::importBankArchive(archive, lib::Library::kThirdParty, other, "Fallback");
    expect(imported.ok() && imported.files == 6 && imported.replaced == 0 && imported.name == "Alpha" &&
               imported.bank == other.getChildFile("Third Party/Banks/Alpha") &&
               imported.packs == StringArray { "Wavetables", "Multisamples" },
           "the archive files its presets as a Third Party bank and the rest as its packs: " +
               imported.error.toStdString() + " " + imported.packs.joinIntoString(", ").toStdString());
    expectLayout(other, { "Third Party/Banks/Alpha/Bass/a.atp", "Third Party/Banks/Alpha/b.atp",
                          "Third Party/Wavetables/Alpha/w.att", "Third Party/Multisamples/Piano/Samples/c4.wav" },
                 "after the import");
    imported = lib::importBankArchive(archive, lib::Library::kThirdParty, other, "Fallback");
    expect(imported.ok() && imported.files == 6 && imported.replaced == 3 &&
               !other.getChildFile("Third Party/Multisamples/Piano 2").exists(),
           "importing again replaces its files and keeps the instrument once: " + std::to_string(imported.replaced));
    Array<File> left;
    other.findChildFiles(left, File::findDirectories, false);
    expect(left.size() == 1, "no staging folder is left behind");

    // An archive with the kind folders at its root, as some hand-made banks are.
    const File rootless = archive.getSiblingFile("Rootless.vitalbank");
    {
      ZipFile::Builder builder;
      builder.addFile(bank.getChildFile("b.atp"), 9, "Presets/p.atp");
      builder.addFile(bank.getChildFile("b.atp"), 9, "__MACOSX/Presets/._p.atp");
      builder.addFile(bank.getChildFile("b.atp"), 9, "Presets/.DS_Store");
      builder.addFile(data.getChildFile("User/Wavetables/Alpha/w.att"), 9, "Wavetables/w.att");
      FileOutputStream output(rootless);
      expect(output.openedOk() && builder.writeToStream(output, nullptr), "a rootless archive is written");
    }
    imported = lib::importBankArchive(rootless, lib::Library::kCommunity, other, "Hamo Speed Garage Bank");
    expect(imported.ok() && imported.files == 2 &&
               imported.bank == other.getChildFile("Community/Banks/Hamo Speed Garage Bank"),
           "it is named after the fallback: " + imported.error.toStdString());
    expectLayout(other, { "Community/Banks/Hamo Speed Garage Bank/p.atp", "Community/Wavetables/Hamo Speed Garage Bank/w.att",
                          "!Community/Banks/Hamo Speed Garage Bank/__MACOSX", "!Community/Banks/Hamo Speed Garage Bank/.DS_Store" },
                 "after the rootless import");

    // An archive that tries to leave its folder.
    const File evil = archive.getSiblingFile("Evil.atb");
    {
      ZipFile::Builder builder;
      builder.addFile(bank.getChildFile("b.atp"), 9, "Evil/Presets/ok.atp");
      builder.addFile(bank.getChildFile("b.atp"), 9, "Evil/../../escaped.atp");
      FileOutputStream output(evil);
      expect(output.openedOk() && builder.writeToStream(output, nullptr), "an escaping archive is written");
    }
    imported = lib::importBankArchive(evil, lib::Library::kThirdParty, other, "Evil");
    expect(!other.getParentDirectory().getChildFile("escaped.atp").exists() && !other.getChildFile("escaped.atp").exists(),
           "nothing lands outside the library");

    // A link to a file in a library's kind folder is archived as that file;
    // a link to anything else, even the Atlas folder's own errors.txt, stays
    // out, and is counted. A link inside an archive is skipped: filing it
    // would merge what it leads to, here a library into itself, deleting its
    // files. Windows makes links only in Developer Mode.
    const File linked_pack = data.getChildFile("Third Party/Wavetables/Linked");
    const File linked_pack_archive = archive.getSiblingFile("Linked pack.atb");
    const File outside = other.getSiblingFile(other.getFileName() + " outside");
    const bool made_link = linked_pack.createDirectory() &&
                           File::createSymbolicLink(linked_pack.getChildFile("l.att"),
                                                    data.getChildFile("User/Wavetables/Alpha/w.att").getFullPathName(), true);
#if !JUCE_WINDOWS
    expect(made_link, "a linked file is made");
#endif
    const File link = other.getSiblingFile(other.getFileName() + " link");
    const File linked = archive.getSiblingFile("Linked.atb");
    if (made_link) {
      expect(writeLayoutFile(outside.getChildFile("secret.att")) && writeLayoutFile(data.getChildFile("errors.txt")) &&
                 File::createSymbolicLink(linked_pack.getChildFile("outside.att"),
                                          outside.getChildFile("secret.att").getFullPathName(), true) &&
                 File::createSymbolicLink(linked_pack.getChildFile("log.att"),
                                          data.getChildFile("errors.txt").getFullPathName(), true) &&
                 File::createSymbolicLink(linked_pack.getChildFile("Elsewhere"), outside.getFullPathName(), true),
             "links out of the Atlas folder are made");
      const lib::ArchiveResult linked_written = lib::writeBankArchive(linked_pack, linked_pack_archive);
      imported = lib::importBankArchive(linked_pack_archive, lib::Library::kThirdParty, other, "Fallback");
      const File arrived = other.getChildFile("Third Party/Wavetables/Linked pack/l.att");
      expect(linked_written.ok() && imported.ok() && arrived.existsAsFile() && !arrived.isSymbolicLink() &&
                 arrived.loadFileAsString() == "Atlas layout test file",
             "a linked file exports as its contents and imports back: " + imported.error.toStdString());
      expect(linked_written.added == 1 && linked_written.left_out == 3 && !arrived.getSiblingFile("outside.att").exists() &&
                 !arrived.getSiblingFile("log.att").exists() && !arrived.getSiblingFile("Elsewhere").exists(),
             "a link out of the libraries stays out: " + std::to_string(linked_written.added) + " files, " +
                 std::to_string(linked_written.left_out) + " left out");
      // The User library and a share follow the same rule, which also reads
      // through a kind folder the user linked elsewhere.
      const File own_pack = data.getChildFile("User/Wavetables/Own");
      const File linked_irs = data.getChildFile("Community/Impulse Responses");
      expect(writeLayoutFile(own_pack.getChildFile("plain.att")) && !linked_irs.exists() &&
                 writeLayoutFile(outside.getChildFile("IR/hall.wav")) && linked_irs.getParentDirectory().createDirectory() &&
                 File::createSymbolicLink(linked_irs, outside.getChildFile("IR").getFullPathName(), true) &&
                 File::createSymbolicLink(own_pack.getChildFile("hall.wav"),
                                          linked_irs.getChildFile("hall.wav").getFullPathName(), true) &&
                 File::createSymbolicLink(own_pack.getChildFile("hall 2.wav"),
                                          outside.getChildFile("IR/hall.wav").getFullPathName(), true) &&
                 File::createSymbolicLink(own_pack.getChildFile("outside.att"),
                                          outside.getChildFile("secret.att").getFullPathName(), true) &&
                 File::createSymbolicLink(own_pack.getChildFile("Elsewhere"), outside.getFullPathName(), true),
             "links in the User library are made");
      for (const bool share : { false, true }) {
        const lib::ArchiveResult own_written =
            lib::writeBankArchive(own_pack, archive.getSiblingFile("Own.atb"), nullptr, share);
        expect(own_written.ok() && own_written.added == 3 && own_written.left_out == 2,
               std::string(share ? "a share" : "an export") + " reads links into kind folders only: " +
                   std::to_string(own_written.added) + " files, " + std::to_string(own_written.left_out) + " left out");
      }
      own_pack.deleteRecursively();
      linked_irs.deleteFile();
      archive.getSiblingFile("Own.atb").deleteFile();

      // A bank dropped at the top of the Atlas folder is filed with its links,
      // as links; a linked bank folder there is not filed.
      const File stray = data.getChildFile("Stray");
      const File linked_bank = data.getChildFile("Linked bank");
      expect(writeLayoutPreset(stray.getChildFile("Presets/p.atp"), "Alessio") &&
                 File::createSymbolicLink(stray.getChildFile("Presets/Loop"),
                                          stray.getChildFile("Presets").getFullPathName(), true) &&
                 File::createSymbolicLink(stray.getChildFile("Presets/Gone.atp"),
                                          outside.getChildFile("missing.atp").getFullPathName(), true) &&
                 File::createSymbolicLink(stray.getChildFile("Presets/Secret.atp"),
                                          outside.getChildFile("secret.att").getFullPathName(), true) &&
                 writeLayoutPreset(outside.getChildFile("Bank/Presets/o.atp"), "Alessio") &&
                 File::createSymbolicLink(linked_bank, outside.getChildFile("Bank").getFullPathName(), true),
             "a stray bank holding links, and a linked bank folder, are made");
      lib::adoptStrayBanks(data);
      const File filed = data.getChildFile("Third Party/Banks/Stray");
      expect(filed.getChildFile("p.atp").existsAsFile() && filed.getChildFile("Loop").isSymbolicLink() &&
                 filed.getChildFile("Gone.atp").isSymbolicLink() && filed.getChildFile("Secret.atp").isSymbolicLink() &&
                 !stray.exists() && outside.getChildFile("Bank/Presets/o.atp").existsAsFile() &&
                 linked_bank.isSymbolicLink() && !data.getChildFile("Third Party/Banks/Linked bank").exists(),
             "a stray bank is filed with its links as links, and a linked bank folder is not filed");
      linked_bank.deleteFile();
      filed.deleteRecursively();

      expect(File::createSymbolicLink(link, other.getChildFile("Third Party").getFullPathName(), true),
             "a link to the Third Party library is made");
      {
        ZipFile::Builder builder;
        builder.addFile(link, 0, "Linked/Presets");
        builder.addFile(data.getChildFile("User/Wavetables/Alpha/w.att"), 9, "Linked/Wavetables/w.att");
        FileOutputStream output(linked);
        expect(output.openedOk() && builder.writeToStream(output, nullptr), "an archive holding a link is written");
      }
      link.deleteFile();
      imported = lib::importBankArchive(linked, lib::Library::kThirdParty, other, "Linked");
      expect(imported.ok() && imported.skipped_links == 1 && !other.getChildFile("Third Party/Banks/Linked").exists() &&
                 other.getChildFile("Third Party/Wavetables/Linked/w.att").existsAsFile(),
             "an archive's link is skipped and the rest imported: " + imported.error.toStdString());

      // Filing never goes through a link already in the library.
      const File through = other.getChildFile("Third Party/Banks/Through");
      const File through_archive = archive.getSiblingFile("Through.atb");
      {
        ZipFile::Builder builder;
        builder.addFile(bank.getChildFile("b.atp"), 9, "Through/Presets/t.atp");
        FileOutputStream output(through_archive);
        expect(output.openedOk() && builder.writeToStream(output, nullptr) &&
                   File::createSymbolicLink(through, outside.getFullPathName(), true),
               "a bank folder linked out of the library is made");
      }
      imported = lib::importBankArchive(through_archive, lib::Library::kThirdParty, other, "Through");
      expect(imported.error == "The folder " + through.getRelativePathFrom(other) + " is a link" &&
                 !outside.getChildFile("t.atp").exists() &&
                 through.isSymbolicLink(),
             "nothing is filed through a link in the library: " + imported.error.toStdString());
      through.deleteFile();
      // Nor through one below the bank's folder: nothing is filed.
      const File deep = other.getChildFile("Third Party/Banks/Through");
      expect(writeLayoutPreset(deep.getChildFile("d.atp"), "Alessio") &&
                 File::createSymbolicLink(deep.getChildFile("Pads"), outside.getFullPathName(), true),
             "a bank folder holding a link is made");
      imported = lib::importBankArchive(through_archive, lib::Library::kThirdParty, other, "Through");
      expect(imported.error == "The folder " + deep.getRelativePathFrom(other) + " holds a link" &&
                 !outside.getChildFile("t.atp").exists() &&
                 !deep.getChildFile("t.atp").exists(),
             "nothing is filed into a bank folder holding a link: " + imported.error.toStdString());
      deep.deleteRecursively();
      // A library kind folder the user linked to another place takes banks
      // as any folder does.
      const File linked_samples = other.getChildFile("Third Party/Samples");
      const File samples_elsewhere = outside.getChildFile("Samples");
      const File kick_archive = archive.getSiblingFile("Kicks.atb");
      {
        ZipFile::Builder builder;
        builder.addFile(data.getChildFile("User/Wavetables/Alpha/w.att"), 9, "Kicks/Samples/k.wav");
        FileOutputStream output(kick_archive);
        expect(output.openedOk() && builder.writeToStream(output, nullptr) && samples_elsewhere.createDirectory() &&
                   !linked_samples.exists() &&
                   File::createSymbolicLink(linked_samples, samples_elsewhere.getFullPathName(), true),
               "a linked Samples folder is made");
      }
      // Not while it leads nowhere.
      samples_elsewhere.deleteFile();
      imported = lib::importBankArchive(kick_archive, lib::Library::kThirdParty, other, "Kicks");
      expect(imported.error == "The Samples folder is a link to a missing folder",
             "a linked Samples folder leading nowhere refuses the bank: " + imported.error.toStdString());
      samples_elsewhere.createDirectory();
      imported = lib::importBankArchive(kick_archive, lib::Library::kThirdParty, other, "Kicks");
      expect(imported.ok() && samples_elsewhere.getChildFile("Kicks/k.wav").existsAsFile() && linked_samples.isSymbolicLink(),
             "a bank imports into a linked Samples folder: " + imported.error.toStdString());
      linked_samples.deleteFile();
      kick_archive.deleteFile();
      through_archive.deleteFile();
      expectLayout(other, { "Third Party/Banks/Alpha/Bass/a.atp", "Third Party/Wavetables/Alpha/w.att" },
                   "after the archive with a link");
    }

    // Two files at one path, as older exports of a folder wrote: the later
    // one is kept, as imports always did, and logged. The same file twice is
    // taken once. A file and a folder at one path refuse the archive.
    const File twice = archive.getSiblingFile("Twice.atb");
    const File same = archive.getSiblingFile("Same.atb");
    const File clash = archive.getSiblingFile("Clash.atb");
    {
      ZipFile::Builder builder;
      builder.addFile(bank.getChildFile("b.atp"), 9, "Twice/Presets/t.atp");
      builder.addFile(data.getChildFile("User/Wavetables/Alpha/w.att"), 9, "Twice/Presets/t.atp");
      FileOutputStream output(twice);
      ZipFile::Builder same_builder;
      same_builder.addFile(bank.getChildFile("b.atp"), 9, "Same/Presets/t.atp");
      same_builder.addFile(bank.getChildFile("b.atp"), 9, "Same/Presets/t.atp");
      FileOutputStream same_output(same);
      ZipFile::Builder clash_builder;
      clash_builder.addFile(bank.getChildFile("b.atp"), 9, "Clash/Presets/t/x.atp");
      clash_builder.addFile(bank.getChildFile("b.atp"), 9, "Clash/Presets/t");
      FileOutputStream clash_output(clash);
      expect(output.openedOk() && builder.writeToStream(output, nullptr) && same_output.openedOk() &&
                 same_builder.writeToStream(same_output, nullptr) && clash_output.openedOk() &&
                 clash_builder.writeToStream(clash_output, nullptr),
             "archives naming one path twice are written");
    }
    imported = lib::importBankArchive(twice, lib::Library::kThirdParty, other, "Twice");
    const File kept = other.getChildFile("Third Party/Banks/Twice/t.atp");
    expect(imported.ok() && imported.files == 1 && kept.loadFileAsString() == "Atlas layout test file" &&
               other.getChildFile("errors.txt").loadFileAsString().contains("a later file at Twice/Presets/t.atp"),
           "an archive with two files at one path keeps the later one and logs it: " + imported.error.toStdString());
    other.getChildFile("Third Party/Banks/Twice").deleteRecursively();
    twice.deleteFile();
    imported = lib::importBankArchive(same, lib::Library::kThirdParty, other, "Same");
    expect(imported.ok() && imported.files == 1 && other.getChildFile("Third Party/Banks/Same/t.atp").existsAsFile(),
           "an archive with one file twice imports it once: " + imported.error.toStdString());
    other.getChildFile("Third Party/Banks/Same").deleteRecursively();
    same.deleteFile();

    // Import bank runs on the process's own thread, and its result waits.
    expect(lib::startImport(clash, other) == lib::JobStart::kStarted, "an Import bank starts");
    lib::FinishedImport finished;
    for (int waits = 0; waits < 500 && !lib::takeImportResult(finished); ++waits)
      Thread::sleep(10);
    expect(finished.archive == clash && finished.result.error.contains("a file and a folder") &&
               other.getChildFile("errors.txt").loadFileAsString().contains("a file and a folder at one path") &&
               !other.getChildFile("Third Party/Banks/Clash").exists(),
           "its result waits for an editor, and the failure is logged: " + finished.result.error.toStdString());
    clash.deleteFile();

    // Export bank too, and its archive opens.
    const File job_archive = archive.getSiblingFile("Job.atb");
    expect(lib::startExport(bank, job_archive, other) == lib::JobStart::kStarted, "an Export bank starts");
    lib::FinishedExport exported;
    for (int waits = 0; waits < 500 && !lib::takeExportResult(exported); ++waits)
      Thread::sleep(10);
    expect(exported.destination == job_archive && exported.result.ok() && exported.result.added > 0 &&
               ZipFile(job_archive).getNumEntries() == exported.result.added,
           "its result waits for an editor: " + exported.result.error.toStdString());
    job_archive.deleteFile();

    // Names starting with ~ below the bank's folder are names like any other,
    // never the home folder, also when a second import numbers a loose
    // instrument.
    const File tilde = archive.getSiblingFile("Tilde.atb");
    {
      ZipFile::Builder builder;
      builder.addFile(bank.getChildFile("b.atp"), 9, "Tilde/Presets/~/Atlas tilde test.atp");
      builder.addFile(data.getChildFile("User/Wavetables/Alpha/w.att"), 9, "Tilde/Samples/~Atlas tilde test.wav");
      builder.addFile(data.getChildFile("User/Wavetables/Alpha/w.att"), 9, "Tilde/Multisamples/~Atlas tilde test.sfz");
      // Finder's "Kick 1/2" is "Kick 1:2" on disk; Windows takes neither.
      builder.addFile(data.getChildFile("User/Wavetables/Alpha/w.att"), 9, "Tilde/Samples/Kick 1:2?.wav");
      FileOutputStream output(tilde);
      expect(output.openedOk() && builder.writeToStream(output, nullptr), "an archive with ~ names is written");
    }
    imported = lib::importBankArchive(tilde, lib::Library::kThirdParty, other, "Tilde");
    const lib::ImportResult again = lib::importBankArchive(tilde, lib::Library::kThirdParty, other, "Tilde");
    expect(imported.ok() && again.ok(), "an archive with ~ names imports, twice: " + imported.error.toStdString() + " " +
                                            again.error.toStdString());
    expectLayout(other, { "Third Party/Banks/Tilde/~/Atlas tilde test.atp", "Third Party/Samples/Tilde/~Atlas tilde test.wav",
                          "Third Party/Multisamples/~Atlas tilde test.sfz",
                          "Third Party/Multisamples/~Atlas tilde test 2.sfz",
#if JUCE_WINDOWS
                          "Third Party/Samples/Tilde/Kick 1_2_.wav" },
#else
                          "Third Party/Samples/Tilde/Kick 1:2?.wav" },
#endif
                 "after the archive with ~ names");

    // A bank or preset whose name starts with ~ maps to itself, and exports
    // and imports under that name.
    const String accented = String::fromUTF8("Été 夜");
    expect(lib::legalName("~Sketches", "Bank") == "~Sketches" && lib::legalName(" . " + accented, "Bank") == accented &&
               lib::legalName("Pads, Vol #2", "Bank") == "Pads, Vol #2" &&
               lib::bankDirectory(lib::Library::kThirdParty, "~", other) ==
                   lib::childNamed(other.getChildFile("Third Party/Banks"), "~"),
           "a name keeps its letters: " + lib::legalName("~Sketches", "Bank").toStdString());
    const File drafts = lib::bankDirectory(lib::Library::kUser, "~Drafts", data);
    const File drafts_archive = lib::childNamed(archive.getParentDirectory(), "~Drafts.atb");
    expect(drafts.isAChildOf(data) && writeLayoutPreset(lib::childNamed(drafts, "~Intro.atp"), "Alessio"),
           "a ~Drafts bank is made");
    // Saved and exported with the working folder read-only, so that a name
    // joined to it instead of its own folder fails.
    const File work = other.getSiblingFile(other.getFileName() + " work");
    const File previous_work = File::getCurrentWorkingDirectory();
    expect(work.createDirectory().wasOk() && work.setAsCurrentWorkingDirectory() && work.setReadOnly(true),
           "a read-only working folder is set");
    bool saved = false;
    {
      SynthPlugin synth;
      saved = synth.saveToFile(lib::childNamed(drafts, "~Saved"));
    }
    const lib::ArchiveResult drafts_written = lib::writeBankArchive(drafts, drafts_archive);
    previous_work.setAsCurrentWorkingDirectory();
    work.setReadOnly(false);
    work.deleteRecursively();
    expect(saved && lib::childNamed(drafts, "~Saved.atp").existsAsFile(), "a preset named ~Saved is saved in its bank");
    imported = lib::importBankArchive(drafts_archive, lib::Library::kThirdParty, other, "Fallback");
    const File drafts_imported = lib::bankDirectory(lib::Library::kThirdParty, "~Drafts", other);
    expect(drafts_written.ok() && imported.ok() && imported.name == "~Drafts" &&
               lib::childNamed(drafts_imported, "~Intro.atp").existsAsFile() &&
               lib::childNamed(drafts_imported, "~Saved.atp").existsAsFile(),
           "a ~Drafts bank exports and imports as itself: " + drafts_written.error.toStdString() + " " +
               imported.error.toStdString());

    // A bank folder an older build named is found again: one imported as
    // "Pads 2" from "Pads #2" takes the same archive again, and an existing
    // folder of a name legalName would change ("Why..Not", a name every
    // system takes) is used as it is.
    expect(other.getChildFile("Third Party/Banks/Pads 2").createDirectory().wasOk() &&
               other.getChildFile("Third Party/Banks/Why..Not").createDirectory().wasOk(),
           "banks an older build and a user named are made");
    expect(lib::bankDirectory(lib::Library::kThirdParty, "Pads #2", other) ==
                   other.getChildFile("Third Party/Banks/Pads 2") &&
               lib::bankDirectory(lib::Library::kThirdParty, "Why..Not", other) ==
                   other.getChildFile("Third Party/Banks/Why..Not") &&
               lib::bankDirectory(lib::Library::kThirdParty, "Pads #3", other) ==
                   other.getChildFile("Third Party/Banks/Pads #3"),
           "existing bank folders keep their names; a new one takes legalName's");
    const File why = other.getChildFile("Third Party/Banks/Why..Not");
    expect(writeLayoutPreset(why.getChildFile("Why..Not.atp"), "Alessio") &&
               lib::fileNameIn(why, "Why..Not", ".atp", "Untitled") == "Why..Not" &&
               lib::fileNameIn(why, "How?", ".atp", "Untitled") == "How" &&
               lib::namedFolder(why, ".", {}) == File(),
           "a preset of the exact name is found; a new name takes legalName's");

    // A cancelled import stops while it unpacks and files nothing.
    const std::atomic<bool> stop { true };
    imported = lib::importBankArchive(drafts_archive, lib::Library::kCommunity, other, "Fallback", &stop);
    Array<File> staged;
    other.findChildFiles(staged, File::findDirectories, false, ".Atlas import*");
    expect(imported.error == "Cancelled" && staged.isEmpty() &&
               !lib::childNamed(other.getChildFile("Community/Banks"), "~Drafts").exists(),
           "a cancelled import files nothing: " + imported.error.toStdString());

    // An entry whose bytes do not match its CRC is refused.
    const File damaged = archive.getSiblingFile("Damaged.atb");
    {
      ZipFile::Builder builder;
      builder.addFile(data.getChildFile("User/Wavetables/Alpha/w.att"), 0, "Damaged/Wavetables/w.att");
      MemoryOutputStream output;
      builder.writeToStream(output, nullptr);
      MemoryBlock block = output.getMemoryBlock();
      const std::string text = "Atlas layout test file";
      char* begin = static_cast<char*>(block.getData());
      char* found = std::search(begin, begin + block.getSize(), text.begin(), text.end());
      if (found != begin + block.getSize())
        *found = 'B';
      expect(found != begin + block.getSize() && damaged.replaceWithData(block.getData(), block.getSize()),
             "a damaged archive is written");
    }
    imported = lib::importBankArchive(damaged, lib::Library::kThirdParty, other, "Damaged");
    expect(!imported.ok() && imported.error.contains("damaged") &&
               !other.getChildFile("Third Party/Wavetables/Damaged").exists(),
           "a damaged archive is refused: " + imported.error.toStdString());

    // A pack exports and imports as a pack.
    const File tables_archive = archive.getSiblingFile("Alpha Tables.atb");
    const lib::ArchiveResult tables = lib::writeBankArchive(data.getChildFile("User/Wavetables/Alpha"), tables_archive);
    expect(tables.ok() && tables.added == 1, "a pack is archived");
    imported = lib::importBankArchive(tables_archive, lib::Library::kThirdParty, other, "Fallback");
    expect(imported.ok() && imported.bank == File() && imported.packs == StringArray { "Wavetables" } &&
               other.getChildFile("Third Party/Wavetables/Alpha Tables/w.att").existsAsFile(),
           "and comes back as a pack, with no bank: " + imported.error.toStdString());

    // Any folder exports with its files sorted into kinds.
    const File loose = other.getChildFile("Loose");
    expect(writeLayoutPreset(loose.getChildFile("x.atp"), "Alessio") && writeLayoutFile(loose.getChildFile("Wavetables/w.att")) &&
               writeLayoutFile(loose.getChildFile("notes.txt")),
           "a folder that is no bank");
    const File loose_archive = archive.getSiblingFile("Loose.atb");
    const lib::ArchiveResult loose_written = lib::writeBankArchive(loose, loose_archive);
    expect(loose_written.ok() && loose_written.added == 2, "its two Atlas files are archived");
    {
      FileInputStream input(loose_archive);
      ZipFile zip(input);
      StringArray names;
      for (int i = 0; i < zip.getNumEntries(); ++i)
        names.add(zip.getEntry(i)->filename);
      expect(names.contains("Loose/Presets/x.atp") && names.contains("Loose/Wavetables/w.att"),
             "sorted into kind folders: " + names.joinIntoString(", ").toStdString());
    }
    const lib::ArchiveResult empty = lib::writeBankArchive(other.getChildFile("Nothing"), archive.getSiblingFile("Nothing.atb"));
    expect(!empty.ok(), "a missing folder is refused");

    // A container preset nested 20000 levels deep: nlohmann json recurses
    // once a level, which overflowed the stack of the scan thread adopting it
    // (a std::thread has as much).
    const File deep = data.getChildFile("User/Banks/Deep/deep.atp");
    {
      const std::string text = "{\"settings\":{\"osc_1_multisample\":" + std::string(20000, '[') +
                               std::string(20000, ']') + "}}";
      ZipFile::Builder builder;
      builder.addEntry(std::make_unique<MemoryInputStream>(text.data(), text.size(), true), 9, "preset.json",
                       Time::getCurrentTime());
      const bool folder_made = deep.getParentDirectory().createDirectory().wasOk();
      FileOutputStream output(deep);
      expect(folder_made && output.openedOk() && builder.writeToStream(output, nullptr),
             "a deep container preset is written");
    }
    bool adopted = true;
    String adopt_error;
    std::thread scan([&] { adopted = lib::adoptContainerPreset(deep, data, adopt_error); });
    scan.join();
    expect(!adopted && adopt_error == "The preset is not valid.",
           "a container preset nested 20000 levels deep is refused: " + adopt_error.toStdString());

    for (const auto& made : { archive, rootless, evil, linked_pack_archive, linked, tilde, drafts_archive, damaged,
                              tables_archive, loose_archive })
      made.deleteFile();
    outside.deleteRecursively();
    other.deleteRecursively();
  }
  // The Browse menus' lists: FX presets of one effect from every library,
  // loaded into an effect slot's own parameters and stepped with Previous
  // and Next; LFO presets the same way; FX bus presets apart; and the FX and
  // LFO presets groups a screen reader enters.
  void testPresetBrowsersFilterAndLoad() {
    QuietSpeech quiet;
    LayoutTestLibrary library;
    if (!library.isolated())
      return;
    const File data = library.folder;
    lib::migrate(data);
    auto writeFx = [&](const char* relative, const char* effect, std::initializer_list<std::pair<const char*, float>> values) {
      json preset;
      preset["type"] = "Atlas FX Preset";
      preset["version"] = 1;
      preset["effect"] = effect;
      preset["name"] = File(relative).getFileNameWithoutExtension().toStdString();
      json parameters = json::object();
      for (const auto& value : values)
        parameters[value.first] = value.second;
      preset["parameters"] = parameters;
      expect(writeLayoutFile(data.getChildFile(relative), String(preset.dump())), std::string("wrote ") + relative);
    };
    writeFx("Factory/FX Presets/Analogue/Wide.atf", "analoguechorus", { { "analoguechorus_rate", 0.25f }, { "analoguechorus_mix", 0.4f } });
    writeFx("User/FX Presets/Mine.atf", "analoguechorus", { { "analoguechorus_rate", 0.75f }, { "analoguechorus_mix", 0.6f } });
    writeFx("User/FX Presets/Echo.atf", "delay", { { "delay_feedback", 0.3f } });
    expect(writeLayoutFile(data.getChildFile("User/FX Presets/Bus.atfx"), "{}"), "an FX bus preset");
    LineGenerator saw(16);
    saw.initSawUp();
    LineGenerator triangle(16);
    triangle.initTriangle();
    const File saw_file = data.getChildFile("Factory/LFO Presets/Basic/Saw.ats");
    const File triangle_file = data.getChildFile("User/LFO Presets/Triangle.ats");
    expect(writeLayoutFile(saw_file, String(saw.stateToJson().dump())) &&
               writeLayoutFile(triangle_file, String(triangle.stateToJson().dump())),
           "two LFO presets in two libraries");

    SynthPlugin synth;
    synth.parameterChanged("fx_slot_1_type", vital::constants::kAnalogueChorus + 1);
    SynthEditor editor(synth);
    editor.updateFullGui();
    editor.addToDesktop(0);
    editor.setVisible(true);
    pumpEditorEvents();

    const auto chorus = editor.effectPresetFiles("analoguechorus");
    expect(chorus.size() == 2 && chorus[0] == data.getChildFile("Factory/FX Presets/Analogue/Wide.atf") &&
               chorus[1] == data.getChildFile("User/FX Presets/Mine.atf"),
           "the chorus presets of every library, Factory first: " + std::to_string(chorus.size()));
    expect(editor.effectPresetFiles("delay").size() == 1 && editor.effectPresetFiles("reverb").empty(),
           "each effect lists only its own presets");
    expect(editor.presetFiles(SynthEditor::PresetFileList::kFxBusPresets).size() == 1 &&
               editor.presetFiles(SynthEditor::PresetFileList::kLfoPresets).size() == 2,
           "FX bus presets and LFO presets are lists of their own");

    const String chain = "Chain and routing";
    auto rate = [&] {
      const auto found = synth.getControls().find("fx_slot_1_analoguechorus_rate");
      return found != synth.getControls().end() && found->second != nullptr ? found->second->value() : -1.0f;
    };
    expect(editor.loadEffectPresetIntoSlot(chain, 0, chorus[1]) && std::abs(rate() - 0.75f) < 1.0e-4f,
           "a preset loads into the slot's own parameters: " + std::to_string(rate()));
    editor.loadShiftedEffectPreset(chain, 0, 1);
    expect(std::abs(rate() - 0.25f) < 1.0e-4f, "Next wraps to the first preset: " + std::to_string(rate()));
    editor.loadShiftedEffectPreset(chain, 0, -1);
    expect(std::abs(rate() - 0.75f) < 1.0e-4f, "Previous goes back: " + std::to_string(rate()));

    LineGenerator* lfo = synth.getLfoSource(0);
    editor.loadShiftedLfoPreset(0, 1);
    expect(lfo != nullptr && File(String(lfo->getLastBrowsedFile())) == saw_file,
           "Next LFO preset starts with the first in the list");
    editor.loadShiftedLfoPreset(0, 1);
    expect(lfo != nullptr && File(String(lfo->getLastBrowsedFile())) == triangle_file, "and steps to the next");

    auto groupTitles = [&](const String& title) {
      StringArray titles;
      if (auto* group = titled(editor, title)) {
        if (auto* handler = group->getAccessibilityHandler()) {
          expect(handler->getRole() == AccessibilityRole::group, (title + " is a group a screen reader enters").toStdString());
          for (auto* child : handler->getChildren())
            titles.add(child->getTitle());
        }
      }
      return titles;
    };
    expect(groupTitles("FX presets") == StringArray { "Browse FX presets", "Previous FX preset", "Next FX preset",
                                                      "Import FX preset", "Save FX preset" },
           "the slot's FX presets group: " + groupTitles("FX presets").joinIntoString(", ").toStdString());
    expect(groupTitles("LFO presets") == StringArray { "Browse LFO presets", "Previous LFO preset", "Next LFO preset",
                                                       "Import LFO preset", "Save LFO preset" },
           "an LFO's presets group: " + groupTitles("LFO presets").joinIntoString(", ").toStdString());
  }

  // The library moves to another folder (library_layout.h, "The Atlas
  // folder's location"): copied and checked or renamed, with the config, the
  // favourites and paths saved before following; a folder that holds a library
  // is used as it is; and what an installer leaves in the default folder is
  // taken in. Every folder is a temporary one.
  void testLibraryMoves() {
    using Outcome = lib::Relocation::Outcome;
    QuietSpeech quiet;
    LayoutTestLibrary library(lib::kLayoutVersion);
    expect(library.isolated(), "the test's Atlas folder is its own temporary folder");
    if (!library.isolated())
      return;
    const File home = library.folder;
    const File root = File::getSpecialLocation(File::tempDirectory).getNonexistentChildFile("AtlasMoveTest", "", false);
    struct Cleanup {
      File folder;
      ~Cleanup() {
        lib::setRelocationCopiesForTesting(false);
        folder.deleteRecursively();
      }
    } cleanup { root };
    root.createDirectory();

    const String preset = "User/Banks/My Bank/Bass/Deep.atp";
    const String sample = "User/Samples/Kick.wav";
    expect(writeLayoutPreset(home.getChildFile(preset), "Tester") &&
               writeLayoutFile(home.getChildFile(sample), String::repeatedString("kick", 5000)) &&
               home.getChildFile("Third Party/Banks").createDirectory(),
           "a library with a preset, a sample and an empty folder");
    LoadSave::addFavorite(home.getChildFile(preset));

    // Where a chosen folder puts the library.
    const File busy = root.getChildFile("Busy");
    writeLayoutFile(busy.getChildFile("notes.txt"));
    expect(lib::locationFor(root.getChildFile("New")) == root.getChildFile("New") &&
               lib::locationFor(busy) == busy.getChildFile("Atlas") && lib::locationFor(home) == home,
           "a missing folder or a library is the place itself; a folder of other files gets an Atlas folder inside");

    // Refused, and the library stays: a folder inside it, and one holding other files.
    expect(lib::relocate(home, home.getChildFile("User/Inside")).outcome == Outcome::kFailed &&
               lib::relocate(home, busy).outcome == Outcome::kFailed && LoadSave::getDataDirectory() == home &&
               home.getChildFile(preset).existsAsFile() && busy.getChildFile("notes.txt").existsAsFile(),
           "a folder inside the library and a folder that is not empty are refused");

    // A cancel during the copy leaves the library and removes the copy.
    lib::setRelocationCopiesForTesting(true);
    const File first = root.getChildFile("First");
    int asked = 0;
    const auto cancelled = lib::relocate(home, first, [&] { return ++asked > 1; });
    expect(cancelled.outcome == Outcome::kCancelled && !first.exists() &&
               root.getNumberOfChildFiles(File::findFilesAndDirectories) == 1 && home.getChildFile(preset).existsAsFile() &&
               LoadSave::getDataDirectory() == home,
           "a cancelled move leaves the library where it was and nothing beside the new place");

    // Copied, as onto another disk: a link in the library stops it before
    // anything is copied, named.
    const File outside = root.getSiblingFile(root.getFileName() + " outside");
    Cleanup outside_cleanup { outside };
    const File linked_samples = home.getChildFile("User/Samples/Linked");
    if (writeLayoutFile(outside.getChildFile("secret.txt")) &&
        File::createSymbolicLink(linked_samples, outside.getFullPathName(), true)) {
      const auto refused = lib::relocate(home, first);
      expect(refused.outcome == Outcome::kFailed &&
                 refused.error == linked_samples.getRelativePathFrom(home) +
                                      " is a link. Move its target or remove the link, then try again." &&
                 !first.exists() && root.getNumberOfChildFiles(File::findFilesAndDirectories) == 1 &&
                 LoadSave::getDataDirectory() == home,
             "a link stops a move to another disk: " + refused.error.toStdString());
      linked_samples.deleteFile();
    }
#if !JUCE_WINDOWS
    else
      expect(false, "a folder link in the library is made");
#endif
    // Then every file and empty folder arrives, the old folder goes and the
    // records follow.
    const int generation = lib::locationGeneration();
    const auto moved = lib::relocate(home, first);
    expect(moved.outcome == Outcome::kMoved && !moved.old_folder_left && !home.exists(),
           "the library is copied and the old folder removed: " + moved.error.toStdString());
    expectLayout(first, { preset, sample, "Third Party/Banks" }, "after the copy");
    expect(first.getChildFile(sample).getSize() == 20000 && root.getNumberOfChildFiles(File::findFilesAndDirectories) == 2,
           "the sample arrives whole and no copy folder is left");
    expect(LoadSave::getDataDirectory() == first && LoadSave::getLibraryLocation() == first &&
               lib::locationGeneration() == generation + 1,
           "the config names the new folder");
    expect(moved.favourites == 1 &&
               LoadSave::getFavorites().count(first.getChildFile(preset).getFullPathName().toStdString()) == 1,
           "the favourite follows");
    expect(lib::currentPath(home.getChildFile(preset)) == first.getChildFile(preset),
           "a path saved before the move is found in the new folder");
    expect(migrationLog(first).contains("Library moved"), "Migration.txt records the move");

    // Renamed on the same disk, into an empty folder that is there already.
    lib::setRelocationCopiesForTesting(false);
    const File second = root.getChildFile("Second");
    second.createDirectory();
    const auto renamed = lib::relocate(first, second);
    expect(renamed.outcome == Outcome::kMoved && !first.exists() && second.getChildFile(preset).existsAsFile() &&
               LoadSave::getDataDirectory() == second &&
               lib::currentPath(home.getChildFile(preset)) == second.getChildFile(preset),
           "the library is renamed, and a path from two moves ago still leads to it");
    // The mapping alone reads no disk: a path that is not there maps all
    // the same, and one outside the old folders maps to nothing.
    const auto mapped = lib::mappedFromPreviousLocation(first.getChildFile("User/Banks/Gone/x.atp"));
    expect(mapped && *mapped == second.getChildFile("User/Banks/Gone/x.atp") &&
               !lib::mappedFromPreviousLocation(root.getChildFile("Elsewhere/x.atp")) &&
               !lib::mappedFromPreviousLocation(second.getChildFile(preset)),
           "a path in a folder the library left maps to the same path in its location, by text alone");

    // A folder that holds a library is used as it is; nothing is merged.
    const File other = root.getChildFile("Other");
    const String only_here = "User/Banks/My Bank/Only here.atp";
    writeLayoutPreset(other.getChildFile(preset), "Someone else");
    writeLayoutPreset(second.getChildFile(only_here), "Tester");
    LoadSave::addFavorite(second.getChildFile(only_here));
    const auto switched = lib::relocate(second, other);
    expect(switched.outcome == Outcome::kSwitched && LoadSave::getDataDirectory() == other &&
               second.getChildFile(preset).existsAsFile() && !other.getChildFile(only_here).exists(),
           "a folder holding a library is used as it is, and the other library stays");
    const auto favourites = LoadSave::getFavorites();
    expect(switched.favourites == 1 && favourites.count(other.getChildFile(preset).getFullPathName().toStdString()) == 1 &&
               favourites.count(second.getChildFile(only_here).getFullPathName().toStdString()) == 1,
           "a favourite follows only when that library holds its preset");

    // What an installer leaves in the default folder joins the library, but
    // not while that folder holds anything else.
    const File installed = root.getChildFile("Default");
    const String fresh = "Factory/Banks/Atlas/Lead/New.atp";
    const String updated = "Factory/Banks/Atlas/Lead/Old.atp";
    writeLayoutPreset(installed.getChildFile(fresh), "Atlas");
    writeLayoutPreset(installed.getChildFile(updated), "Atlas, updated");
    installed.getChildFile("Community/Samples").createDirectory();
    writeLayoutPreset(other.getChildFile(updated), "Atlas");
    const File mine = installed.getChildFile("User/Banks/My Bank/Mine.atp");
    writeLayoutPreset(mine, "Tester");
    expect(lib::adoptInstalledContent(other, installed) == 0 && installed.getChildFile(fresh).existsAsFile() &&
               !other.getChildFile(fresh).exists(),
           "a default folder holding a preset of the user's is left alone");
    mine.deleteFile();
    expect(lib::adoptInstalledContent(other, installed) == 2 && !installed.exists(),
           "Factory files alone are taken in and the folders left removed");
    expect(other.getChildFile(fresh).existsAsFile() &&
               other.getChildFile(updated).loadFileAsString().contains("Atlas, updated"),
           "a new Factory preset arrives and one of the same name is replaced");

    // The way Settings moves it: on a thread of its own, with the editor
    // saying how it ended and listing the presets where they are now.
    SpokenMessages spoken;
    SynthPlugin synth;
    SynthEditor editor(synth);
    editor.updateFullGui();
    editor.addToDesktop(0);
    editor.setVisible(true);
    pumpEditorEvents();
    editor.refreshPresetLibrary();
    pumpUntil([&] { return !editor.isPresetLibraryBusy(); }, 60000);
    const File last = root.getChildFile("Last");
    const String said = "Library moved to " + last.getFullPathName();
    auto listedIn = [&](const File& folder) {
      return !editor.isPresetLibraryBusy() && editor.presetRowCount() == 3 && editor.presetFileAtRow(0).isAChildOf(folder);
    };
    expect(listedIn(other), "the editor lists the library's three presets");
    editor.moveLibraryToForTesting(last);
    pumpUntil([&] { return !lib::relocationRunning() && spoken.messages.contains(said) && listedIn(last); }, 60000);
    expect(LoadSave::getDataDirectory() == last && !other.exists() && last.getChildFile(preset).existsAsFile(),
           "the editor moves the library in the background");
    expect(spoken.messages.contains(said), "the move is said when it ends: " +
                                               spoken.messages.joinIntoString(" | ").toStdString());
    expect(listedIn(last), "the preset list is read again from the new folder");
    editor.removeFromDesktop();
  }
}
