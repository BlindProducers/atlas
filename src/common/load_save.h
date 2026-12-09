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

#include "JuceHeader.h"
#include "midi_manager.h"
#include "nlohmann/json.hpp"

#include <atomic>
#include <functional>
#include <map>
#include <set>
#include <string>

using json = nlohmann::json;

namespace vital {
  class StringLayout;
}

class SynthBase;

class LoadSave {
  public:
    class FileSorterAscending {
      public:
        FileSorterAscending() { }

        static int compareElements(File a, File b) {
          return a.getFullPathName().toLowerCase().compareNatural(b.getFullPathName().toLowerCase());
        }

      private:
        JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(FileSorterAscending)
    };

    enum PresetStyle {
      kBass,
      kLead,
      kKeys,
      kPad,
      kPercussion,
      kSequence,
      kExperimental,
      kSfx,
      kTemplate,
      kNumPresetStyles
    };

    static const int kMaxCommentLength = 500;
    static constexpr int kEngineBehaviorVersion = 4;
    static const std::string kUserDirectoryName;
    static const std::string kPresetFolderName;
    static const std::string kWavetableFolderName;
    static const std::string kSkinFolderName;
    static const std::string kSampleFolderName;
    static const std::string kLfoFolderName;
    static const std::string kFxFolderName;
    static const std::string kIrFolderName;
    static const std::string kMultisampleFolderName;
    static const std::string kAdditionalWavetableFoldersName;
    static const std::string kAdditionalSampleFoldersName;

    static void convertBufferToPcm(json& data, const std::string& field);
    static void convertPcmToFloatBuffer(json& data, const std::string& field);
    static json stateToJson(SynthBase* synth, const CriticalSection& critical_section);
    // Takes the paths on this computer out of a patch that leaves it (a
    // shared, exported or bank-archived preset): the file a slot's sample was
    // browsed from and the file an instrument was loaded from. Returns
    // whether anything was removed. `state` is a whole patch or its settings.
    static bool stripPrivatePaths(json& state);
    // Text of saved state. The JSON writer refuses a string that is not UTF-8;
    // rather than fail the save (and throw into the host), such a string is
    // read as Windows-1252.
    static std::string dumpState(json& data);

    static void loadControls(SynthBase* synth, const json& data);
    static void loadModulations(SynthBase* synth, const json& modulations);
    // Loads each oscillator slot's sample from "osc_N_sample" entries.
    static void loadSlotSamples(SynthBase* synth, const json& settings);
    // Multi-sample instruments (osc_N_multisample); slots without one are cleared.
    static void loadSlotInstruments(SynthBase* synth, const json& settings);
    static void loadSlotSpeech(SynthBase* synth, const json& settings);
    static void loadSlotStringBodies(SynthBase* synth, const json& settings);
    // Rewrites a preset saved with fixed Sample/Granular/Spectral/Noise sources
    // into oscillator slots 5-8. Safe to call on presets already migrated.
    static void migrateFixedSourcesToSlots(json& settings, json& modulations);
    static void migrateSlotTypeLevels(json& settings, json& modulations);
    static void loadConvolutionIrs(SynthBase* synth, const json& convolution_irs);
    static void loadWavetables(SynthBase* synth, const json& wavetables);
    static void loadFilterTables(SynthBase* synth, const json& filter_tables);
    static void loadLfos(SynthBase* synth, const json& lfos);
    static void loadSaveState(std::map<std::string, String>& save_info, const json& data);

    static void initSaveInfo(std::map<std::string, String>& save_info);
    static json updateFromOldVersion(json state);
    static bool jsonToState(SynthBase* synth, std::map<std::string, String>& save_info, json state);

    // json::parse(text, nullptr, allow_exceptions), refusing text nested too
    // deeply or holding too many values (json_scan.h) as it refuses invalid
    // text: a json::parse_error with exceptions, a discarded value without.
    static json parseJsonText(const std::string& text, bool allow_exceptions = false);

    // Reads a JSON file of at most max_bytes and parses it with parseJsonText.
    // Anything else (a larger file, a link to a device or pipe, a folder, an
    // unreadable file) is refused the same way as invalid text.
    static json readJsonFile(const File& file, int64 max_bytes, bool allow_exceptions = false);
    // A regular file's bytes, at most max_bytes of them; false for anything
    // else (a link to a device or pipe) or a larger file.
    static bool readFileBytes(const File& file, int64 max_bytes, std::string& bytes);
    // False for a device, pipe or folder, or a link to one: a reader opening
    // one would block or never reach the end.
    static bool isRegularFile(const File& file);
    // Settings, favourites, LFO presets and instrument manifests.
    static constexpr int64 kMaxSettingsFileBytes = 16 * 1024 * 1024;
    // Files that may carry audio: wavetables, presets, FX presets, the preset index.
    static constexpr int64 kMaxContentFileBytes = 128 * 1024 * 1024;

    // These return valid UTF-8 only, and empty when the file's text is not.
    static String getAuthorFromFile(const File& file);
    static String getStyleFromFile(const File& file);
    static String getTagsFromFile(const File& file);
    static String getPresetNameFromFile(const File& file);
    // A preset's top-level string field. Atlas and Vital sort their keys, so
    // metadata sits before "settings" in the first bytes; a preset whose
    // first bytes don't settle it is parsed whole.
    static String getPresetStringField(const File& file, const std::string& key);
    static std::string getAuthor(json file);
    static std::string getLicense(json state);

    static File getConfigFile();
    static File defaultConfigFile();
    // Tests point the config somewhere else, leaving the user's file alone.
    static void setConfigFileForTesting(const File& file);
    static void setFavoritesFileForTesting(const File& file);
    static void writeCrashLog(String crash_log);
    static void writeErrorLog(String error_log);
    static json getConfigJson();
    static File getFavoritesFile();
    static File getDefaultSkin();
    static json getFavoritesJson();
    static void addFavorite(const File& new_favorite);
    static void removeFavorite(const File& old_favorite);
    static std::set<std::string> getFavorites();
    static bool hasDataDirectory();
    static File getAvailablePacksFile();
    static json getAvailablePacks();
    static File getInstalledPacksFile();
    static json getInstalledPacks();
    static void saveInstalledPacks(const json& packs);
    static void markPackInstalled(int id);
    static void markPackInstalled(const std::string& name);
    static void saveDataDirectory(const File& data_directory);
    static bool isInstalled();
    static bool wasUpgraded();
    static bool isExpired();
    static bool doesExpire();
    static int getDaysToExpire();
    static bool shouldCheckForUpdates();
    static bool shouldWorkOffline();
    static std::string getLoadedSkin();
    static bool shouldAnimateWidgets();
    static bool shouldScanDownloads();
    static bool displayHzFrequency();
    // How the Sample type's Start, End, Loop start and Loop end read, in every
    // instance: 0 percent, 1 milliseconds, 2 samples.
    static int samplePositionUnits();
    // The preset browser's Autoload preset when scrolling, shared by every instance.
    static bool presetAutoload();
    static bool authenticated();
    static int getOversamplingAmount();
    static float loadWindowSize();
    static String loadVersion();
    static String loadContentVersion();
    static void saveJsonToConfig(json config_state);
    static void saveJsonToFavorites(json favorites_json);
    static void saveAuthor(std::string author);
    static void savePreferredTTWTLanguage(std::string language);
    static void saveLayoutConfig(vital::StringLayout* layout);
    static void saveVersionConfig();
    static void saveContentVersion(std::string version);
    static void saveUpdateCheckConfig(bool check_for_updates);
    static void saveWorkOffline(bool work_offline);
    static void saveLoadedSkin(const std::string& name);
    static void saveAnimateWidgets(bool animate_widgets);
    static void saveScanDownloads(bool scan_downloads);
    static void saveDisplayHzFrequency(bool display_hz);
    static void saveSamplePositionUnits(int units);
    static void savePresetAutoload(bool autoload);
    static void saveAuthenticated(bool authenticated);
    static void saveWindowSize(float window_size);
    static void saveMidiMapConfig(MidiManager* midi_manager);
    // The map is read by the audio thread: copy it under the callback lock,
    // then write the file from the copy with the lock released.
    static void saveMidiMapConfig(const MidiManager::midi_map& midi_learn_map);
    static void loadConfig(MidiManager* midi_manager, vital::StringLayout* layout = nullptr);

    static std::wstring getComputerKeyboardLayout();
    static std::string getPreferredTTWTLanguage();
    static std::string getAuthor();
    static std::pair<wchar_t, wchar_t> getComputerKeyboardOctaveControls();
    static void saveAdditionalFolders(const std::string& name, std::vector<std::string> folders);
    static std::vector<std::string> getAdditionalFolders(const std::string& name);

    // The Atlas folder in use: the library location while that folder is
    // there, and the default folder otherwise.
    static File getDataDirectory();
    // Where the library is kept: the folder the config names (Settings moves
    // the library, library_layout.h), there or not, and the default folder
    // while it names none. A folder that is missing, on a drive not plugged
    // in, stays the location; getDataDirectory uses the default meanwhile.
    static File getLibraryLocation();
    static bool isLibraryLocationMissing();
    // Documents/Blind Producers Plugins/Atlas; the library used to live in
    // Documents/Alessio Plugins/Atlas and is moved from there once.
    static File getDefaultDataDirectory();
    static File getLegacyDataDirectory();
    static void migrateLegacyDataDirectory();
    static std::vector<File> getDirectories(const String& folder_name);
    static std::vector<File> getPresetDirectories();
    static std::vector<File> getWavetableDirectories();
    static std::vector<File> getSkinDirectories();
    static std::vector<File> getSampleDirectories();
    static std::vector<File> getLfoDirectories();
    static std::vector<File> getFxDirectories();
    static std::vector<File> getIrDirectories();
    static File getUserDirectory();
    static File getUserPresetDirectory();
    static File getUserWavetableDirectory();
    static File getUserSkinDirectory();
    static File getUserSampleDirectory();
    static File getUserLfoDirectory();
    static File getUserFxDirectory();
    static File getUserIrDirectory();
    static File getStringBodyLoadDirectory();
    static void saveStringBodyLoadDirectory(const File& directory);
    static File getDownloadsDirectory();
    static int scanDownloadsForPresets();
    static void getAllFilesOfTypeInDirectories(Array<File>& files, const String& extensions,
                                               const std::vector<File>& directories);

    static constexpr int kMaxFolderDepth = 32;
    static constexpr int kMaxFolderEntries = 1000000;

    // Walks folders depth first. Links to folders can be followed, since
    // people link folders on other drives into the library, but each real
    // folder is entered once per walker, however many links or walks lead to
    // it, and no deeper than kMaxFolderDepth below where a walk starts. A walk
    // stops after kMaxFolderEntries entries in all, once cancelled is set or
    // once stop says so.
    class FolderWalker {
      public:
        struct Options {
          bool subfolders = true;
          // Otherwise a link to a folder, the starting one included, goes to on_skipped_link.
          bool follow_links = true;
          const std::atomic<bool>* cancelled = nullptr;
          std::function<bool()> stop;
          // The order of each folder's entries; the system's without one.
          std::function<bool(const File&, const File&)> order;
          // Entries left out, folders included, besides hidden ones.
          std::function<bool(const File&)> skip;
          std::function<void(const File& link)> on_skipped_link;
          // A folder not read: past kMaxFolderDepth, entered before through
          // another path or link, or one whose identity can't be told.
          std::function<void(const File& folder)> on_skipped_folder;
        };

        // Calls on_file for each entry that is not a folder (links to files
        // included), saying whether a followed folder link led to it. False
        // when the walk stopped early.
        bool walk(const File& folder, const Options& options,
                  const std::function<void(const File& file, bool below_link)>& on_file);

      private:
        std::set<std::string> entered_;
        int entries_ = 0;
    };

    // Adds the regular files below each folder, links followed, whose names
    // match wildcards ("*.atp;*.vital"). False when the walk stopped early.
    static bool findFilesInFolders(Array<File>& files, const String& wildcards, const std::vector<File>& folders,
                                   bool subfolders = true, const std::atomic<bool>* cancelled = nullptr);
    static void getAllPresets(Array<File>& presets);
    static void getAllWavetables(Array<File>& wavetables);
    static void getAllSkins(Array<File>& skins);
    static void getAllLfos(Array<File>& lfos);
    static void getAllSamples(Array<File>& samples);
    static void getAllFx(Array<File>& fx);
    static void getAllUserPresets(Array<File>& presets);
    static void getAllUserWavetables(Array<File>& wavetables);
    static void getAllUserLfos(Array<File>& lfos);
    static void getAllUserSamples(Array<File>& samples);
    static void getAllUserFx(Array<File>& fx);
    static void getAllIrs(Array<File>& irs);
    static void getAllUserIrs(Array<File>& irs);
    static int compareFeatureVersionStrings(String a, String b);
    // A saved version longer than this is damaged or crafted and reads as 0.0.0.
    static constexpr size_t kMaxVersionStringLength = 32;
    static int compareVersionStrings(String a, String b);

    static File getShiftedFile(const String directory_name, const String& extensions,
                               const std::string& additional_folders_name, const File& current_file, int shift);

  private:
    LoadSave() { }
};
