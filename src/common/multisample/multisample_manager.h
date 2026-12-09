// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "JuceHeader.h"
#include "multisample_loader.h"
#include "nlohmann/json.hpp"

#include <array>
#include <atomic>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace vital {
namespace multisample {

  // Which instrument an oscillator slot plays, as presets and host state store it.
  struct InstrumentSpec {
    std::string format;
    std::string name;
    // The entry file where the user loaded it from.
    std::string path;
    std::string hash;
    // The entry file relative to the instrument's root folder.
    std::string entry;
    // In a preset saved into a bank: the entry file's path in its library's
    // Multisamples folder (library_layout.h), where it is looked for first.
    std::string library_instrument;
    int sf2_index = -1;
    int sf2_bank = -1;
    int sf2_program = -1;
    std::string sf2_name;
    // Present in container presets: every file, and SFZ paths outside the
    // library mapped to their place under "_external/".
    std::vector<FileInfo> files;
    std::map<std::string, std::string> path_overrides;
    // DecentSampler control values the user chose, by Control::index.
    std::map<int, double> control_values;

    bool empty() const { return path.empty() && hash.empty(); }
    nlohmann::json toJson(bool with_files) const;
    static InstrumentSpec fromJson(const nlohmann::json& data);
  };

  struct SlotStatus {
    enum State { kEmpty, kLoading, kLoaded, kFailed };
    State state = kEmpty;
    float progress = 0.0f;
    std::string phase;
    std::string error;
    // Notes for the user after a load (file changed on disk, played from the cache).
    std::string notice;
    // Increases on every change, for the editor to notice.
    uint32_t revision = 0;
    // The load or switch this status is about, as selectSf2Preset returns it.
    uint64_t request = 0;
    // The failed instrument is on a network share the user has not chosen:
    // choosing its file (the spec's path) loads it and records the share.
    bool unchosen_share = false;
    // The failed instrument is one a preset or project names that is not
    // there: said, not warned about, as nothing the user did failed.
    bool missing = false;
  };

  // Loads SFZ/SF2 instruments for the oscillator slots on a background thread
  // and hands finished instruments to the engine on the message thread.
  // The file a preset's or project's path for an instrument names, as it
  // will be opened, or none when it may not be: a relative path, one from
  // the other system, or a network path on a share the user did not choose
  // (`unchosen_share` set). Choosing a file there records its share.
  juce::File openablePath(const InstrumentSpec& spec, bool* unchosen_share = nullptr);
  // The same for any path a preset or project names (`hash`: the
  // instrument's, whose own cached copy may name its source).
  juce::File openableFile(const std::string& path, const std::string& hash = {}, bool* unchosen_share = nullptr);
  // The user chose `file`: its share, if it is on one, is opened from now on.
  // Writes the config; call on the message thread.
  void rememberChosenShare(const juce::File& file);

  class Manager : private juce::AsyncUpdater {
    public:
      static constexpr int kNumSlots = 8;
      // Message thread (or the audio thread offline): give a slot its instrument.
      // `keep_sounding`: the same instrument with other control values, so
      // notes already playing go on with the previous one.
      using ApplyCallback = std::function<void(int slot, std::shared_ptr<const Instrument> instrument,
                                               bool keep_sounding)>;

      explicit Manager(ApplyCallback apply);
      ~Manager() override;

      // The user chose a file. Its share, if it is on one, joins the shares
      // the user chose once it loads.
      void loadFromUser(int slot, const juce::File& file);
      // Loads the slot's instrument from the network share its spec names,
      // which applySpec left unopened (status().unchosen_share): the user's
      // choice of that share, recorded once it loads. The spec's preset,
      // controls and checksum stay. False when the slot is not waiting so.
      bool loadFromChosenShare(int slot);
      // While one lives, applySpec takes specs as the user's own state (host
      // state, the default patch): an instrument on a share the user has not
      // chosen is offered for loading from there. Presets in the User library
      // are the user's own too; others are not.
      class OwnState {
       public:
        explicit OwnState(Manager* manager);
        ~OwnState();
        OwnState(const OwnState&) = delete;
        OwnState& operator=(const OwnState&) = delete;

       private:
        Manager* manager_;
      };
      // Switches an SF2 slot to another preset of the same file, built in
      // the background from its samples; the spec names it at once.
      // Returns the switch's request, or 0 when nothing started.
      uint64_t selectSf2Preset(int slot, int preset_index);
      // Parses the SFZ text again (after editing), reusing decoded audio.
      void reload(int slot);
      // Sets one of the instrument's controls and rebuilds its regions in the
      // background, reusing the decoded audio. The status stays as it is.
      void setControlValue(int slot, int index, double value);
      void clear(int slot);
      void clearAll();
      // A preset or host state names this slot's instrument. `container` is
      // the preset file when it holds the instrument's files; `library` is the
      // library folder of a preset in a bank, whose Multisamples folder is
      // looked in first. The instrument is then looked for at its path, in
      // every library's Multisamples by its hash, and in the cache.
      void applySpec(int slot, const InstrumentSpec& spec, const juce::File& container,
                     const juce::File& library = juce::File());

      InstrumentSpec spec(int slot) const;
      // The slot plays an instrument from other people, which reads only
      // from its own folder; one placed in a library stays confined.
      bool isConfined(int slot) const;
      // The file the slot's instrument was loaded from, outside the cache;
      // none for a cached copy or an empty slot.
      juce::File loadedFile(int slot) const;

      std::shared_ptr<const LoadResult> result(int slot) const;
      SlotStatus status(int slot) const;
      // The SFZ file to open in a text editor; a cached instrument gets an
      // editable working copy of its text first.
      juce::File editableFile(int slot);

      // Loads only: copying a loaded instrument into the cache and pruning the
      // cache run afterwards on their own thread, and nothing waits for them.
      bool hasPendingLoads() const;
      // Tests and offline rendering: wait for loads, then apply them here.
      // The audio thread passes `blocking` false: if the message thread is
      // applying a result at that moment it waits for the audio lock this
      // thread holds, so this thread must not wait for it in turn.
      bool waitForPendingLoads(int timeout_ms);
      void processPendingResults(bool blocking = true);
      // Tests: waits for the cache copy and pruning as well.
      bool waitForCacheWork(int timeout_ms);

      // The library was moved (library_layout.h): the slots' instruments in
      // it are reloaded and saved from where they are now.
      void followLibraryLocation();

      // Every cached instrument a slot uses (kept by cache pruning).
      std::set<std::string> hashesInUse() const;

    private:
      struct Slot {
        InstrumentSpec spec;
        // The spec of the instrument playing now (a failed load returns to it).
        InstrumentSpec applied_spec;
        std::shared_ptr<const LoadResult> current;
        std::shared_ptr<const LoadResult> pending;
        bool has_pending = false;
        // The pending result only changes control values.
        bool pending_rebuild = false;
        uint64_t request = 0;
        SlotStatus status;
        // Where the loaded copy lives, for reloads.
        juce::File loaded_file;
        SfzParser::Options sfz_options;
        bool from_cache = false;
        // The same for the pending result, until it is applied.
        juce::File pending_file;
        SfzParser::Options pending_options;
        bool pending_from_cache = false;
        // The current request's file joins the chosen shares once it loads,
        // and then waits here for the message thread to record it.
        bool record_share = false;
        juce::File share_to_record;
        // The pending failure is a named instrument not found.
        bool pending_missing = false;
      };

      struct Job {
        int slot = 0;
        uint64_t request = 0;
        LoadRequest load;
        juce::File container;
        InstrumentSpec spec;
        bool from_cache = false;
        bool check_hash = false;
        bool populate_cache = false;
        // A control changed: parse the same file again, quietly.
        bool rebuild = false;
        // Another preset of the playing SF2 file, built from its samples.
        std::shared_ptr<const LoadResult> sf2_source;
        int sf2_preset = -1;
        // How run() decides, off the message thread (the file may be on a
        // share), where load.file is kept and so what it may read: a file
        // the user chose, one a spec names (whose hash the libraries and the
        // cache may hold when it is gone), or a reload's.
        enum class Classify { kNone, kChosen, kNamed, kReload };
        Classify classify = Classify::kNone;
        bool record_share = false;
        // A preset or project named it, not the user: not finding it is
        // said quietly (SlotStatus::missing).
        bool named_by_state = false;
      };
      // What jobs share with the Manager: the slots, their lock and the
      // background threads. Jobs hold it, so one stuck in a read (a share
      // that stopped answering) ends on its own after the Manager is gone.
      struct Core;
      // A job for `spec` in `slot`, its SF2 preset chosen.
      static Job specJob(int slot, const InstrumentSpec& spec);
      // Decides load.file's placement for a classifying job; false when it
      // is nowhere to be found or the job was cancelled.
      static bool classifyJob(Job& job, const std::function<bool()>& cancelled);
      void recordChosenShares();

      void handleAsyncUpdate() override;
      uint64_t start(Job job);
      bool shareLoaded(int slot, const InstrumentSpec& spec);
      void applyNow(int slot, std::shared_ptr<const LoadResult> result, bool keep_sounding = false);
      // Rebuilds a slot whose control values differ from what it plays.
      void rebuildControls(int slot);
      void setStatus(int slot, SlotStatus::State state, const std::string& phase, float progress,
                     const std::string& error = {});
      static SfzParser::Options cacheOptions(const InstrumentSpec& spec);
      // Where an instrument file is kept and what it may read, found once per
      // load (multisample_manager.cpp).
      struct Placement;
      static Placement placementOf(const juce::File& entry);
      // Makes `job` load the instrument whose entry file in a library's
      // Multisamples is `entry`, as it is there; false when it is not there.
      static bool libraryJob(Job& job, const juce::File& entry, const Placement& placement);
      static bool libraryJob(Job& job, const juce::File& entry);

      ApplyCallback apply_;
      std::shared_ptr<Core> core_;
      // The core's lock and slots, which the Manager uses as its own.
      std::mutex& mutex_;
      std::array<Slot, kNumSlots>& slots_;
      std::atomic<uint64_t> next_request_ { 1 };
      std::atomic<int> own_state_ { 0 };
      std::mutex apply_mutex_;

      JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR(Manager)
  };
} // namespace multisample
} // namespace vital
