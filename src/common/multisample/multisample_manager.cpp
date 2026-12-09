// SPDX-License-Identifier: GPL-3.0-or-later
#include "multisample_manager.h"
#include "multisample_container.h"
#include "library_layout.h"
#include "load_save.h"

#include <cctype>
#include <chrono>
#include <deque>
#include <filesystem>
#include <thread>

namespace vital {
namespace multisample {

  namespace {
    // A direct load is linked into the cache; copying is limited to this size.
    constexpr int64_t kMaxCacheCopyBytes = 2ll << 30;
    constexpr int64_t kCacheBudgetBytes = 20ll << 30;
    // How long closing waits for loads to stop before leaving them to end on
    // their own.
    constexpr int kShutdownWaitMs = 1000;

    // Worker threads still running, which the plugin's code must outlive.
    std::atomic<int> running_workers { 0 };

    // When the plugin's code unloads, its static objects go first: give a
    // worker still inside a read a moment to end.
    struct WorkersAtUnload {
      ~WorkersAtUnload() {
        const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(2);
        while (running_workers > 0 && std::chrono::steady_clock::now() < deadline)
          std::this_thread::sleep_for(std::chrono::milliseconds(5));
      }
    } workers_at_unload;

    // Runs queued work in order on one thread, started when work is queued
    // and ended once the queue is empty. The thread holds `keep` (what owns
    // this worker), so it may outlive whoever queued the work.
    class Worker {
      public:
        void add(std::function<void()> work, std::shared_ptr<void> keep) {
          std::lock_guard<std::mutex> lock(mutex_);
          queue_.push_back(std::move(work));
          if (running_)
            return;
          running_ = true;
          running_workers++;
          std::thread([this, keep = std::move(keep)]() mutable {
            for (;;) {
              std::function<void()> next;
              {
                std::lock_guard<std::mutex> lock(mutex_);
                if (queue_.empty()) {
                  running_ = false;
                  break;
                }
                next = std::move(queue_.front());
                queue_.pop_front();
              }
              next();
            }
            // Last, so nothing of this thread runs once it is counted out.
            keep.reset();
            running_workers--;
          }).detach();
        }

        bool idle() const {
          std::lock_guard<std::mutex> lock(mutex_);
          return !running_;
        }

      private:
        mutable std::mutex mutex_;
        std::deque<std::function<void()>> queue_;
        bool running_ = false;
    };

    std::string stringField(const nlohmann::json& data, const char* key) {
      auto found = data.find(key);
      return found != data.end() && found->is_string() ? found->get<std::string>() : std::string();
    }

    int intField(const nlohmann::json& data, const char* key, int fallback) {
      auto found = data.find(key);
      return found != data.end() && found->is_number() ? found->get<int>() : fallback;
    }

    std::filesystem::path fsPath(const juce::File& file) {
      return std::filesystem::u8path(file.getFullPathName().toStdString());
    }

    // The folders above `file`, spelled as `file` is, that are `folders` on
    // disk under whatever name: a link, a macOS firmlink
    // (/System/Volumes/Data), a junction, a short name or a mapped drive.
    // None for a folder `file` is not in. One walk up for all of them.
    std::vector<juce::File> ancestorsAs(const juce::File& file, const std::vector<juce::File>& folders) {
      std::vector<juce::File> found(folders.size());
      for (size_t i = 0; i < folders.size(); ++i) {
        if (folders[i] != juce::File() && file.isAChildOf(folders[i]))
          found[i] = folders[i];
      }
      if (std::any_of(found.begin(), found.end(), [](const juce::File& folder) { return folder != juce::File(); }))
        return found;
      std::error_code code;
      std::vector<std::filesystem::path> targets;
      for (const juce::File& folder : folders)
        targets.push_back(folder != juce::File() && folder.isDirectory() ? fsPath(folder) : std::filesystem::path());
      for (juce::File up = file.getParentDirectory(); up != up.getParentDirectory(); up = up.getParentDirectory()) {
        const std::filesystem::path here = fsPath(up);
        for (size_t i = 0; i < targets.size(); ++i) {
          if (found[i] == juce::File() && !targets[i].empty() && std::filesystem::equivalent(here, targets[i], code)) {
            found[i] = up;
            return found;
          }
        }
      }
      return found;
    }

    // `entry`'s path below `root` (one of its folders) as the disk spells it,
    // with forward slashes: a case, short-name or trailing-dot variant of a
    // folder is that folder all the same.
    juce::String relativeOnDisk(const std::filesystem::path& real_entry, const juce::File& root,
                                const juce::File& entry) {
      std::error_code code;
      const std::filesystem::path real_root = std::filesystem::weakly_canonical(fsPath(root), code);
      const std::filesystem::path relative = code ? std::filesystem::path() : real_entry.lexically_relative(real_root);
      if (relative.empty() || *relative.begin() == "..")
        return entry.getRelativePathFrom(root).replaceCharacter('\\', '/');
      return juce::String::fromUTF8(relative.generic_u8string().c_str());
    }

    // A path below the Atlas folder with its library and kind folders named
    // as library_layout names them, which it compares with case.
    juce::String withLayoutNames(const juce::String& relative) {
      juce::StringArray parts = juce::StringArray::fromTokens(relative, "/", "");
      if (parts.size() > 0) {
        for (const auto library : atlas::library::libraries()) {
          if (parts[0].equalsIgnoreCase(atlas::library::libraryName(library)))
            parts.set(0, atlas::library::libraryName(library));
        }
      }
      if (parts.size() > 1) {
        for (const auto kind : atlas::library::kinds()) {
          for (const juce::String& name : { atlas::library::kindFolderName(kind), atlas::library::archiveFolderName(kind) }) {
            if (parts[1].equalsIgnoreCase(name))
              parts.set(1, name);
          }
        }
      }
      return parts.joinIntoString("/");
    }

    // A full local path, as Atlas saves one on this system. "~" would be
    // expanded to a home folder.
    bool isFullPath(const std::string& path) {
#if JUCE_WINDOWS
      return path.size() > 2 && std::isalpha(static_cast<unsigned char>(path[0])) && path[1] == ':' &&
             (path[2] == '\\' || path[2] == '/');
#else
      return !path.empty() && path[0] == '/';
#endif
    }

    // The shares the user loaded instruments from, kept in the config so that
    // a project naming one opens it after a restart.
    constexpr const char* kInstrumentSharesConfigKey = "instrument_shares";
    constexpr int kMaxInstrumentShares = 32;

    juce::StringArray chosenShares(const nlohmann::json& config) {
      juce::StringArray shares;
      auto found = config.is_object() ? config.find(kInstrumentSharesConfigKey) : config.end();
      if (found != config.end() && found->is_array()) {
        for (const auto& share : *found) {
          if (share.is_string())
            shares.add(juce::String::fromUTF8(share.get<std::string>().c_str()));
        }
      }
      return shares;
    }

    void rememberShare(const juce::File& file) {
      const juce::String share = container::shareRoot(file.getFullPathName());
      if (!container::isServerShare(share))
        return;
      nlohmann::json config = LoadSave::getConfigJson();
      juce::StringArray shares = chosenShares(config);
      if (shares.contains(share, true))
        return;
      shares.insert(0, share);
      nlohmann::json list = nlohmann::json::array();
      for (int i = 0; i < shares.size() && i < kMaxInstrumentShares; ++i)
        list.push_back(shares[i].toStdString());
      if (!config.is_object())
        config = nlohmann::json::object();
      config[kInstrumentSharesConfigKey] = list;
      LoadSave::saveJsonToConfig(config);
    }

    // Whether the user chose to load instruments from the share `file` is
    // on: one they picked an instrument from, the one they keep the library
    // on, or the place their own cached copy of the instrument came from.
    bool userChoseShare(const juce::File& file, const std::string& hash) {
      if (chosenShares(LoadSave::getConfigJson()).contains(container::shareRoot(file.getFullPathName()), true))
        return true;
      const juce::File library = LoadSave::getLibraryLocation();
      if (library != juce::File() && file.isAChildOf(library))
        return true;
      const juce::String own = container::ownSource(hash);
      return own.isNotEmpty() && juce::File(own) == file;
    }

    // What a slot keeps of a spec: all but the file list. A path that may not
    // be opened stays as text for the project's next save.
    InstrumentSpec keptSpec(const InstrumentSpec& spec) {
      InstrumentSpec kept = spec;
      kept.files.clear();
      kept.path_overrides.clear();
      return kept;
    }

    // Instruments in the Community and Third Party libraries come from other
    // people: they read only from that library's Multisamples folder (or the
    // library, for one kept elsewhere in it). The user's own read anything.
    // `entry` as the Atlas folder names it.
    std::vector<juce::File> libraryBoundary(const juce::File& entry) {
      const juce::File data_directory = LoadSave::getDataDirectory();
      const atlas::library::Location location = atlas::library::locate(entry, data_directory);
      if (!location.in_library ||
          (location.library != atlas::library::Library::kCommunity &&
           location.library != atlas::library::Library::kThirdParty))
        return {};
      const juce::File library = atlas::library::libraryDirectory(location.library, data_directory);
      if (location.in_kind && location.kind == atlas::library::Kind::kMultisamples)
        return { atlas::library::instrumentsDirectory(library) };
      return { library };
    }

    void describePreset(InstrumentSpec& spec, const std::vector<PresetName>& presets, int index) {
      spec.sf2_index = index;
      for (const PresetName& preset : presets) {
        if (preset.index == index) {
          spec.sf2_bank = preset.bank;
          spec.sf2_program = preset.program;
          spec.sf2_name = preset.name;
        }
      }
    }

    void describePreset(InstrumentSpec& spec, const Instrument& instrument) {
      describePreset(spec, instrument.preset_names, instrument.preset_index);
    }
  } // namespace

  struct Manager::Placement {
    bool in_cache = false;
    // In a library's Multisamples folder: the library keeps it, so the
    // cache needs no copy.
    bool in_library = false;
    // The folder Atlas placed it in and that folder's manifest, if any.
    juce::File instrument_folder;
    atlas::library::InstrumentManifest manifest;
    // What it may read; empty for anywhere.
    std::vector<juce::File> boundary;
  };

  // What an instrument file may read is decided by where it is kept,
  // whatever led to it or however its path is spelled: a cached copy only
  // from its cache and working folders, unless the cache records it as the
  // user's own; one whose folder's manifest says it is someone else's only
  // from that folder; one in the Community or Third Party library only from
  // there. Folders are spelled as `entry` is, so its own samples resolve
  // inside them. A file whose real path cannot be found reads only beside
  // itself.
  Manager::Placement Manager::placementOf(const juce::File& entry) {
    Placement place;
    std::error_code code;
    const std::filesystem::path real_entry = std::filesystem::weakly_canonical(fsPath(entry), code);
    if (code) {
      place.boundary = { entry.getParentDirectory() };
      return place;
    }
    const juce::File data_directory = LoadSave::getDataDirectory();
    const std::vector<juce::File> roots = ancestorsAs(entry, { container::cacheRoot(), data_directory });

    if (const juce::File& cache = roots[0]; cache != juce::File()) {
      place.in_cache = true;
      juce::String relative = relativeOnDisk(real_entry, cache, entry);
      if (relative.startsWithIgnoreCase("Working/"))
        relative = relative.substring(8);
      const std::string hash = relative.upToFirstOccurrenceOf("/", false, false).toStdString();
      if (!container::isValidHash(hash))
        place.boundary = { entry.getParentDirectory() };
      else if (container::ownSource(hash).isEmpty())
        place.boundary = { cache.getChildFile(juce::String(hash)),
                           cache.getChildFile("Working").getChildFile(juce::String(hash)) };
      return place;
    }

    const juce::File& root = roots[1];
    if (root == juce::File())
      return place;
    auto spelledAsEntry = [&](const juce::File& named) {
      return root.getChildFile("./" + named.getRelativePathFrom(data_directory));
    };
    const juce::File named = data_directory.getChildFile("./" + withLayoutNames(relativeOnDisk(real_entry, root, entry)));
    const auto location = atlas::library::locate(named, data_directory);
    place.in_library = location.in_library && location.in_kind && location.kind == atlas::library::Kind::kMultisamples;
    const juce::File folder = atlas::library::instrumentFolderOf(named, data_directory);
    if (folder != juce::File()) {
      place.manifest = atlas::library::readInstrumentManifest(folder);
      place.instrument_folder = spelledAsEntry(folder);
    }
    place.boundary = folder != juce::File() && place.manifest.confined ? std::vector<juce::File> { folder }
                                                                       : libraryBoundary(named);
    for (auto& bound : place.boundary)
      bound = spelledAsEntry(bound);
    return place;
  }

  // A relative path, or one written on the other system, is never opened. A
  // network path is opened only from a share the user chose (userChoseShare):
  // a preset or project alone may come from anyone, and reaching a server
  // makes Windows send it the user's credentials.
  juce::File openableFile(const std::string& path, const std::string& hash, bool* unchosen_share) {
    if (unchosen_share)
      *unchosen_share = false;
    const juce::String written = juce::String::fromUTF8(path.c_str());
    if (!isFullPath(path) && !container::isNetworkPath(written))
      return {};
    // Decided on the folded path: "C:\..\\\server" opens a share on Windows,
    // "/tmp/../net/host" automounts on macOS.
    const juce::File file(written);
    const juce::String share = container::shareRoot(file.getFullPathName());
    if (share.isEmpty())
      return atlas::library::currentPath(file);
    // A device path (\\?\C:\, \\.\pipe) is never an instrument's place.
    if (!container::isServerShare(share))
      return {};
    // From the text alone: nothing at the library's old place is opened.
    const juce::File moved = atlas::library::mappedFromPreviousLocation(file).value_or(file);
    if (moved != file && !container::isNetworkPath(moved.getFullPathName()))
      return moved;
    if (userChoseShare(moved, hash))
      return moved;
    if (unchosen_share)
      *unchosen_share = true;
    return {};
  }

  juce::File openablePath(const InstrumentSpec& spec, bool* unchosen_share) {
    return openableFile(spec.path, spec.hash, unchosen_share);
  }

  void rememberChosenShare(const juce::File& file) {
    rememberShare(file);
  }

  nlohmann::json InstrumentSpec::toJson(bool with_files) const {
    nlohmann::json data;
    data["format"] = format;
    data["name"] = name;
    data["path"] = path;
    data["hash"] = hash;
    data["entry"] = entry;
    if (!library_instrument.empty())
      data["library_instrument"] = library_instrument;
    if (format == "sf2") {
      data["sf2_preset"] = { { "index", sf2_index }, { "bank", sf2_bank }, { "program", sf2_program },
                             { "name", sf2_name } };
    }
    if (!control_values.empty()) {
      nlohmann::json controls = nlohmann::json::object();
      for (const auto& control : control_values)
        controls[std::to_string(control.first)] = control.second;
      data["controls"] = controls;
    }
    if (with_files) {
      nlohmann::json list = nlohmann::json::array();
      for (const FileInfo& file : files)
        list.push_back({ { "path", file.relative }, { "size", file.size }, { "crc", file.crc } });
      data["files"] = list;
      nlohmann::json overrides = nlohmann::json::object();
      for (const auto& entry_override : path_overrides)
        overrides[entry_override.first] = entry_override.second;
      data["path_overrides"] = overrides;
    }
    return data;
  }

  InstrumentSpec InstrumentSpec::fromJson(const nlohmann::json& data) {
    InstrumentSpec spec;
    if (!data.is_object())
      return spec;
    // Paths inside a folder (the library's Multisamples, the cache) must stay inside it.
    spec.library_instrument = stringField(data, "library_instrument");
    if (!container::isSafeRelativePath(spec.library_instrument))
      spec.library_instrument.clear();
    spec.format = stringField(data, "format");
    spec.name = stringField(data, "name");
    spec.path = stringField(data, "path");
    spec.hash = stringField(data, "hash");
    // The hash names the cache folder, so only the loader's own form passes.
    if (!container::isValidHash(spec.hash))
      spec.hash.clear();
    spec.entry = stringField(data, "entry");
    if (!container::isSafeRelativePath(spec.entry))
      spec.entry.clear();
    auto preset = data.find("sf2_preset");
    if (preset != data.end() && preset->is_object()) {
      spec.sf2_index = intField(*preset, "index", -1);
      spec.sf2_bank = intField(*preset, "bank", -1);
      spec.sf2_program = intField(*preset, "program", -1);
      spec.sf2_name = stringField(*preset, "name");
    }
    auto files = data.find("files");
    if (files != data.end() && files->is_array()) {
      for (const auto& item : *files) {
        if (!item.is_object())
          continue;
        FileInfo info;
        info.relative = stringField(item, "path");
        auto size = item.find("size");
        info.size = size != item.end() && size->is_number() ? size->get<int64_t>() : 0;
        auto crc = item.find("crc");
        info.crc = crc != item.end() && crc->is_number() ? crc->get<uint32_t>() : 0;
        info.text = juce::String(info.relative).endsWithIgnoreCase(".sfz") ||
                    juce::String(info.relative).endsWithIgnoreCase(".dspreset");
        spec.files.push_back(info);
      }
    }
    auto controls = data.find("controls");
    if (controls != data.end() && controls->is_object()) {
      for (auto it = controls->begin(); it != controls->end(); ++it) {
        const juce::String key(it.key());
        if (it.value().is_number() && key.containsOnly("0123456789") && key.isNotEmpty())
          spec.control_values[key.getIntValue()] = it.value().get<double>();
      }
    }
    auto overrides = data.find("path_overrides");
    if (overrides != data.end() && overrides->is_object()) {
      for (auto it = overrides->begin(); it != overrides->end(); ++it) {
        if (it.value().is_string() && container::isSafeRelativePath(it.value().get<std::string>()))
          spec.path_overrides[it.key()] = it.value().get<std::string>();
      }
    }
    return spec;
  }

  struct Manager::Core : std::enable_shared_from_this<Core> {
    std::mutex mutex;
    std::array<Slot, kNumSlots> slots;
    std::atomic<bool> shutting_down { false };
    std::atomic<int> loading { 0 };
    std::atomic<int> caching { 0 };
    Worker loads;
    // The cache copy of a loaded instrument (up to 2 GB from another drive)
    // must not hold up the next load.
    Worker caches;
    // The Manager to tell when a result waits, until it goes.
    std::mutex owner_mutex;
    Manager* owner = nullptr;

    // The slot moved on, or the plugin is closing.
    bool cancelled(int slot, uint64_t request) {
      std::lock_guard<std::mutex> lock(mutex);
      return shutting_down || slots[static_cast<size_t>(slot)].request != request;
    }
    void run(Job job);
    void finish(int slot, uint64_t request, std::shared_ptr<const LoadResult> result, const std::string& notice,
                const juce::File& loaded_file, const SfzParser::Options& options, bool from_cache,
                bool rebuild = false, bool missing = false);
    std::set<std::string> hashesInUse();
  };

  Manager::Manager(ApplyCallback apply)
      : apply_(std::move(apply)), core_(std::make_shared<Core>()), mutex_(core_->mutex), slots_(core_->slots) {
    core_->owner = this;
  }

  Manager::~Manager() {
    core_->shutting_down = true;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      for (Slot& slot : slots_)
        slot.request = next_request_++;
    }
    {
      std::lock_guard<std::mutex> lock(core_->owner_mutex);
      core_->owner = nullptr;
    }
    // Jobs stop soon once cancelled (a parse through its options, decoding
    // through its progress, a cache copy within one piece). One inside a
    // read that does not return holds the core and ends on its own; no
    // thread is killed.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(kShutdownWaitMs);
    while (!(core_->loads.idle() && core_->caches.idle()) && std::chrono::steady_clock::now() < deadline)
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    cancelPendingUpdate();
  }

  void Manager::setStatus(int slot, SlotStatus::State state, const std::string& phase, float progress,
                          const std::string& error) {
    SlotStatus& status = slots_[static_cast<size_t>(slot)].status;
    status.request = slots_[static_cast<size_t>(slot)].request;
    status.unchosen_share = false;
    status.missing = false;
    status.state = state;
    status.phase = phase;
    status.progress = progress;
    status.error = error;
    if (state != SlotStatus::kLoaded)
      status.notice.clear();
    status.revision++;
  }

  uint64_t Manager::start(Job job) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      job.request = next_request_++;
      Slot& slot = slots_[static_cast<size_t>(job.slot)];
      slot.request = job.request;
      slot.record_share = job.record_share;
      slot.has_pending = false;
      slot.pending = nullptr;
      // A rebuild and a preset switch play on what the slot has until they land.
      if (!job.rebuild && job.sf2_source == nullptr)
        setStatus(job.slot, SlotStatus::kLoading, "Loading", 0.0f);
    }
    core_->loading++;
    core_->loads.add([core = core_.get(), job] {
      // An exception must not leave the slot loading for ever, or end the thread.
      try {
        core->run(job);
      }
      catch (const std::exception&) {
        try {
          auto result = std::make_shared<LoadResult>();
          result->error = "The instrument did not load.";
          core->finish(job.slot, job.request, result, {}, {}, {}, job.from_cache);
        }
        catch (const std::exception&) {
        }
      }
      core->loading--;
    }, core_);
    return job.request;
  }

  SfzParser::Options Manager::cacheOptions(const InstrumentSpec& spec) {
    SfzParser::Options options;
    const juce::File cache = container::cacheFolder(spec.hash);
    const juce::File working = container::workingFolder(spec.hash);
    options.search_roots = { container::fileBelow(working, spec.entry).getParentDirectory(),
                             container::fileBelow(cache, spec.entry).getParentDirectory() };
    for (const auto& path_override : spec.path_overrides) {
      const juce::File target = container::fileBelow(cache, path_override.second);
      if (target != juce::File())
        options.path_overrides[path_override.first] = target;
    }
    return options;
  }

  void Manager::Core::run(Job job) {
    const int slot = job.slot;
    const uint64_t request = job.request;
    auto progress = [this, slot, request, &job](float amount, const std::string& phase) {
      std::lock_guard<std::mutex> lock(mutex);
      Slot& state = slots[static_cast<size_t>(slot)];
      if (state.request != request)
        return false;
      if (job.rebuild)
        return true;
      if (state.status.phase != phase || amount - state.status.progress >= 0.01f || amount < state.status.progress) {
        state.status.phase = phase;
        state.status.progress = amount;
        state.status.revision++;
      }
      return true;
    };

    // A parse stops soon after the slot moves on or the plugin closes.
    const std::function<bool()> cancelled = [this, slot, request] { return this->cancelled(slot, request); };

    auto fail = [&](const std::string& error, bool missing = false) {
      auto result = std::make_shared<LoadResult>();
      result->error = error;
      finish(slot, request, result, {}, {}, {}, job.from_cache, false, missing);
    };

    if (job.sf2_source) {
      std::string notice;
      {
        std::lock_guard<std::mutex> lock(mutex);
        notice = slots[static_cast<size_t>(slot)].status.notice;
      }
      finish(slot, request, withSf2Preset(*job.sf2_source, job.sf2_preset), notice, job.load.file,
             job.load.sfz_options, job.from_cache);
      return;
    }

    if (job.container != juce::File()) {
      std::string error;
      const bool extracted = container::extractToCache(job.container, job.spec.hash, job.spec.files,
                                                       [&progress](float amount) {
                                                         return progress(amount, "Unpacking samples");
                                                       }, error);
      if (!extracted) {
        if (!error.empty())
          fail(error);
        return;
      }
    }

    if (job.classify != Job::Classify::kNone && !classifyJob(job, cancelled)) {
      fail("Instrument not found: " + job.load.file.getFullPathName().toStdString(),
           job.named_by_state);
      return;
    }

    std::string notice;
    // A cached instrument named by its spec; a reload names its file.
    if (job.from_cache && job.load.file == juce::File()) {
      container::touch(job.spec.hash);
      const juce::File working = container::fileBelow(container::workingFolder(job.spec.hash), job.spec.entry);
      const juce::File cached = container::fileBelow(container::cacheFolder(job.spec.hash), job.spec.entry);
      job.load.file = working.existsAsFile() ? working : cached;
      if (isTextInstrument(job.load.file)) {
        job.load.sfz_options = cacheOptions(job.spec);
        job.load.sfz_options.control_values = job.spec.control_values;
      }
      job.load.sfz_options.confine_to = placementOf(job.load.file).boundary;
    }

    job.load.sfz_options.cancelled = cancelled;
    std::shared_ptr<LoadResult> result = loadInstrument(job.load, progress);
    if (result == nullptr)
      return;

    if (job.check_hash && result->error.empty() && !job.spec.hash.empty() && result->hash != job.spec.hash) {
      if (container::isCached(job.spec.hash)) {
        // The file changed on disk: play the copy saved with the project.
        Job cached = job;
        cached.check_hash = false;
        cached.populate_cache = false;
        cached.from_cache = true;
        cached.load.previous = nullptr;
        container::touch(job.spec.hash);
        const juce::File entry = container::fileBelow(container::cacheFolder(job.spec.hash), job.spec.entry);
        cached.load.file = entry;
        if (isTextInstrument(entry)) {
          cached.load.sfz_options = cacheOptions(job.spec);
          cached.load.sfz_options.control_values = job.spec.control_values;
        }
        cached.load.sfz_options.confine_to = placementOf(entry).boundary;
        cached.load.sfz_options.cancelled = cancelled;
        std::shared_ptr<LoadResult> cached_result = loadInstrument(cached.load, progress);
        if (cached_result == nullptr)
          return;
        finish(slot, request, cached_result,
               "The instrument file changed since this was saved; playing the saved copy.",
               cached.load.file, cached.load.sfz_options, true);
        return;
      }
      notice = "The instrument file changed since this was saved.";
    }

    finish(slot, request, result, notice, job.load.file, job.load.sfz_options, job.from_cache, job.rebuild);

    // The instrument plays now. Keeping a copy for projects whose files later
    // move is background work: saving, rendering and the next load do not
    // wait for it.
    // Only an instrument that reads where it likes is the user's own.
    if (result->error.empty() && job.populate_cache && !job.from_cache && job.load.sfz_options.confine_to.empty() &&
        !shutting_down) {
      caching++;
      caches.add([this, hash = result->hash, files = result->files, source = job.load.file] {
        const auto closing = [this] { return shutting_down.load(); };
        try {
          if (!closing())
            container::populateCache(hash, files, source, kMaxCacheCopyBytes, closing);
          if (!closing())
            container::pruneCache(kCacheBudgetBytes, hashesInUse(), closing);
        }
        catch (const std::exception&) {
        }
        caching--;
      }, shared_from_this());
    }
  }

  void Manager::Core::finish(int slot, uint64_t request, std::shared_ptr<const LoadResult> result,
                             const std::string& notice, const juce::File& loaded_file,
                             const SfzParser::Options& options, bool from_cache, bool rebuild, bool missing) {
    {
      std::lock_guard<std::mutex> lock(mutex);
      Slot& state = slots[static_cast<size_t>(slot)];
      if (state.request != request)
        return;
      state.pending = result;
      state.has_pending = true;
      state.pending_rebuild = rebuild;
      if (!rebuild)
        state.status.notice = notice;
      // They become the slot's own when the result is applied: a load or
      // preset switch started before then must not take them.
      state.pending_file = loaded_file;
      state.pending_options = options;
      // A later load asks its own question.
      state.pending_options.cancelled = nullptr;
      state.pending_from_cache = from_cache;
      state.pending_missing = missing;
    }
    std::lock_guard<std::mutex> lock(owner_mutex);
    if (owner != nullptr)
      owner->triggerAsyncUpdate();
  }

  void Manager::handleAsyncUpdate() {
    processPendingResults();
    recordChosenShares();
  }

  void Manager::recordChosenShares() {
    std::vector<juce::File> files;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      for (Slot& state : slots_) {
        if (state.share_to_record != juce::File())
          files.push_back(std::exchange(state.share_to_record, juce::File()));
      }
    }
    for (const juce::File& file : files)
      rememberShare(file);
  }

  Manager::OwnState::OwnState(Manager* manager) : manager_(manager) {
    if (manager_)
      manager_->own_state_++;
  }

  Manager::OwnState::~OwnState() {
    if (manager_)
      manager_->own_state_--;
  }

  Manager::Job Manager::specJob(int slot, const InstrumentSpec& spec) {
    Job job;
    job.slot = slot;
    job.spec = spec;
    job.load.sf2_index = spec.sf2_index;
    job.load.sf2_bank = spec.sf2_bank;
    job.load.sf2_program = spec.sf2_program;
    job.load.sf2_name = spec.sf2_name;
    return job;
  }

  bool Manager::classifyJob(Job& job, const std::function<bool()>& cancelled) {
    if (job.classify == Job::Classify::kReload) {
      job.populate_cache = !placementOf(job.load.file).in_library;
      return true;
    }
    const juce::File named = job.load.file;
    const bool chosen = job.classify == Job::Classify::kChosen;
    if (named.existsAsFile()) {
      // One a library keeps loads as the library has it.
      const Placement place = placementOf(named);
      if (place.in_library && libraryJob(job, named, place))
        return true;
      if (!place.in_library || chosen) {
        job.load.sfz_options.confine_to = place.boundary;
        if (chosen)
          job.populate_cache = !place.in_library && place.boundary.empty() && !place.in_cache;
        else {
          job.check_hash = !place.in_cache;
          job.populate_cache = job.check_hash;
        }
        return true;
      }
    }
    if (chosen || cancelled())
      return false;
    // A library holds its hash: a project made before the preset or its
    // instrument moved, or a preset copied out of its bank.
    if (!job.spec.hash.empty() &&
        libraryJob(job, atlas::library::findInstrumentAnywhere(job.spec.hash, LoadSave::getDataDirectory())))
      return true;
    if (!cancelled() && container::isCached(job.spec.hash) && !job.spec.entry.empty()) {
      job.from_cache = true;
      job.load.file = juce::File();
      return true;
    }
    return false;
  }

  void Manager::applyNow(int slot, std::shared_ptr<const LoadResult> result, bool keep_sounding) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      slots_[static_cast<size_t>(slot)].current = result;
    }
    if (apply_)
      apply_(slot, result ? result->instrument : nullptr, keep_sounding);
  }

  void Manager::processPendingResults(bool blocking) {
    std::unique_lock<std::mutex> apply_lock(apply_mutex_, std::defer_lock);
    if (blocking)
      apply_lock.lock();
    else if (!apply_lock.try_lock())
      return;
    // Recorded on the message thread: this may run on the audio thread.
    bool record_shares = false;
    for (int slot = 0; slot < kNumSlots; ++slot) {
      std::shared_ptr<const LoadResult> result;
      bool keep_sounding = false;
      bool controls_changed = false;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        Slot& state = slots_[static_cast<size_t>(slot)];
        if (!state.has_pending)
          continue;
        result = state.pending;
        state.pending = nullptr;
        state.has_pending = false;
        keep_sounding = state.pending_rebuild && state.current != nullptr;
        state.pending_rebuild = false;

        if (result == nullptr || !result->error.empty() || result->instrument == nullptr) {
          const std::string error = result && !result->error.empty() ? result->error : "The instrument did not load.";
          setStatus(slot, SlotStatus::kFailed, "Failed", 0.0f, error);
          state.status.missing = state.pending_missing;
          // The previous instrument keeps playing when there was one.
          if (state.current) {
            state.spec = state.applied_spec;
            continue;
          }
          state.loaded_file = juce::File();
          result = nullptr;
        }
        else {
          state.loaded_file = state.pending_file;
          state.sfz_options = state.pending_options;
          state.from_cache = state.pending_from_cache;
          InstrumentSpec& spec = state.spec;
          spec.format = result->instrument->format;
          spec.name = result->instrument->name;
          spec.hash = result->hash;
          spec.entry = result->entry;
          if (!state.from_cache)
            spec.path = state.loaded_file.getFullPathName().toStdString();
          if (state.record_share && !state.from_cache) {
            state.share_to_record = state.loaded_file;
            record_shares = true;
          }
          if (spec.format == "sf2")
            describePreset(spec, *result->instrument);
          spec.files.clear();
          spec.path_overrides.clear();
          state.applied_spec = spec;
          const std::string notice = state.status.notice;
          setStatus(slot, SlotStatus::kLoaded, "Loaded", 1.0f);
          state.status.notice = notice;
          // Controls moved while it loaded.
          controls_changed = state.sfz_options.control_values != spec.control_values &&
                             isTextInstrument(state.loaded_file);
        }
      }
      applyNow(slot, result, keep_sounding);
      if (controls_changed)
        rebuildControls(slot);
    }
    if (record_shares)
      triggerAsyncUpdate();
  }

  void Manager::loadFromUser(int slot, const juce::File& file) {
    if (slot < 0 || slot >= kNumSlots)
      return;
    Job job;
    job.slot = slot;
    job.load.file = file;
    job.classify = Job::Classify::kChosen;
    job.record_share = true;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      Slot& state = slots_[static_cast<size_t>(slot)];
      if (state.current && !state.from_cache && state.loaded_file == file)
        job.load.previous = state.current;
      state.spec = InstrumentSpec();
      state.spec.format = instrumentFormat(file);
      state.spec.name = file.getFileNameWithoutExtension().toStdString();
      state.spec.path = file.getFullPathName().toStdString();
    }
    start(job);
  }

  bool Manager::loadFromChosenShare(int slot) {
    if (slot < 0 || slot >= kNumSlots)
      return false;
    InstrumentSpec spec;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      const Slot& state = slots_[static_cast<size_t>(slot)];
      if (state.status.state != SlotStatus::kFailed || !state.status.unchosen_share)
        return false;
      spec = state.spec;
    }
    const juce::File file(juce::String(spec.path));
    if (!container::isServerShare(container::shareRoot(file.getFullPathName())))
      return false;
    Job job = specJob(slot, spec);
    job.load.file = file;
    job.load.sfz_options.control_values = spec.control_values;
    job.classify = Job::Classify::kNamed;
    job.record_share = true;
    start(job);
    return true;
  }

  uint64_t Manager::selectSf2Preset(int slot, int preset_index) {
    if (slot < 0 || slot >= kNumSlots)
      return 0;
    Job job;
    job.slot = slot;
    job.sf2_preset = preset_index;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      Slot& state = slots_[static_cast<size_t>(slot)];
      if (state.current == nullptr || state.current->sf2 == nullptr || state.current->instrument == nullptr)
        return 0;
      // A large preset takes a while to build, so it builds in the background
      // from the playing file's samples. Starting it cancels a load in
      // progress, whose spec names another file; the spec names the chosen
      // preset at once, and returns to the playing one if it fails.
      job.sf2_source = state.current;
      job.load.file = state.loaded_file;
      job.load.sfz_options = state.sfz_options;
      job.from_cache = state.from_cache;
      state.spec = state.applied_spec;
      describePreset(state.spec, state.current->instrument->preset_names, preset_index);
    }
    return start(job);
  }

  void Manager::reload(int slot) {
    if (slot < 0 || slot >= kNumSlots)
      return;
    Job job;
    job.slot = slot;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      Slot& state = slots_[static_cast<size_t>(slot)];
      if (state.loaded_file == juce::File())
        return;
      // The same file as it is now, with what it may read.
      job.load.file = state.loaded_file;
      job.load.sfz_options = state.sfz_options;
      job.from_cache = state.from_cache;
      job.load.previous = state.current;
      if (state.current && state.current->sf2) {
        describePreset(state.spec, *state.current->instrument);
        job.load.sf2_index = state.spec.sf2_index;
        job.load.sf2_bank = state.spec.sf2_bank;
        job.load.sf2_program = state.spec.sf2_program;
        job.load.sf2_name = state.spec.sf2_name;
        job.load.previous = nullptr;
      }
    }
    job.classify = Job::Classify::kReload;
    start(job);
  }

  void Manager::setControlValue(int slot, int index, double value) {
    if (slot < 0 || slot >= kNumSlots)
      return;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      Slot& state = slots_[static_cast<size_t>(slot)];
      // While another file loads, the controls on show belong to the old one.
      if (state.current == nullptr || state.current->instrument == nullptr ||
          state.status.state == SlotStatus::kLoading)
        return;
      state.spec.control_values[index] = value;
      state.applied_spec.control_values = state.spec.control_values;
    }
    rebuildControls(slot);
  }

  void Manager::rebuildControls(int slot) {
    Job job;
    job.slot = slot;
    job.rebuild = true;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      Slot& state = slots_[static_cast<size_t>(slot)];
      if (state.current == nullptr || state.loaded_file == juce::File() || !isTextInstrument(state.loaded_file))
        return;
      // A load in progress picks the values up when it finishes.
      if (state.status.state == SlotStatus::kLoading)
        return;
      state.sfz_options.control_values = state.spec.control_values;
      job.load.file = state.loaded_file;
      job.load.sfz_options = state.sfz_options;
      job.load.previous = state.current;
      job.from_cache = state.from_cache;
    }
    start(job);
  }

  void Manager::clear(int slot) {
    if (slot < 0 || slot >= kNumSlots)
      return;
    bool had_instrument = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      Slot& state = slots_[static_cast<size_t>(slot)];
      state.request = next_request_++;
      state.has_pending = false;
      state.pending = nullptr;
      had_instrument = state.current != nullptr || !state.spec.empty();
      state.spec = InstrumentSpec();
      state.applied_spec = InstrumentSpec();
      state.loaded_file = juce::File();
      state.from_cache = false;
      if (had_instrument || state.status.state != SlotStatus::kEmpty)
        setStatus(slot, SlotStatus::kEmpty, "", 0.0f);
    }
    if (had_instrument)
      applyNow(slot, nullptr);
  }

  void Manager::clearAll() {
    for (int slot = 0; slot < kNumSlots; ++slot)
      clear(slot);
  }

  bool Manager::shareLoaded(int slot, const InstrumentSpec& spec) {
    if (spec.hash.empty())
      return false;
    std::shared_ptr<const LoadResult> found;
    juce::File loaded_file;
    SfzParser::Options options;
    bool from_cache = false;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      for (int other = 0; other < kNumSlots; ++other) {
        const Slot& state = slots_[static_cast<size_t>(other)];
        if (state.current && state.current->hash == spec.hash && state.current->instrument) {
          found = state.current;
          loaded_file = state.loaded_file;
          options = state.sfz_options;
          from_cache = state.from_cache;
          if (other == slot)
            break;
        }
      }
    }
    if (found == nullptr)
      return false;

    const int preset = found->sf2 ? found->sf2->findPreset(spec.sf2_bank, spec.sf2_program, spec.sf2_name,
                                                           spec.sf2_index)
                                  : found->instrument->preset_index;
    if (preset != found->instrument->preset_index) {
      // Another preset of a SoundFont a slot plays builds in the background
      // from its samples, as a preset switch does.
      Job job;
      job.slot = slot;
      job.sf2_source = found;
      job.sf2_preset = preset;
      job.load.file = loaded_file;
      job.load.sfz_options = options;
      job.from_cache = from_cache;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        Slot& state = slots_[static_cast<size_t>(slot)];
        state.spec = keptSpec(spec);
        describePreset(state.spec, found->instrument->preset_names, preset);
        state.current = nullptr;
        setStatus(slot, SlotStatus::kLoading, "Loading", 0.0f);
      }
      if (apply_)
        apply_(slot, nullptr, false);
      start(job);
      return true;
    }
    {
      std::lock_guard<std::mutex> lock(mutex_);
      Slot& state = slots_[static_cast<size_t>(slot)];
      state.request = next_request_++;
      state.has_pending = false;
      state.spec = keptSpec(spec);
      if (found->sf2)
        describePreset(state.spec, *found->instrument);
      state.applied_spec = state.spec;
      state.loaded_file = loaded_file;
      state.sfz_options = options;
      state.from_cache = from_cache;
      setStatus(slot, SlotStatus::kLoaded, "Loaded", 1.0f);
    }
    applyNow(slot, found);
    // The other slot may have its controls set differently.
    if (options.control_values != spec.control_values)
      rebuildControls(slot);
    return true;
  }

  bool Manager::libraryJob(Job& job, const juce::File& entry) {
    return entry != juce::File() && entry.existsAsFile() && libraryJob(job, entry, placementOf(entry));
  }

  bool Manager::libraryJob(Job& job, const juce::File& entry, const Placement& placement) {
    if (entry == juce::File() || !entry.existsAsFile())
      return false;
    const juce::File data_directory = LoadSave::getDataDirectory();
    const juce::File& folder = placement.instrument_folder;
    const atlas::library::InstrumentManifest& manifest = placement.manifest;
    const bool described = manifest.valid && container::fileBelow(folder, manifest.entry.toStdString()) == entry;
    // A folder Atlas placed an instrument in names it by hash: another
    // instrument that took its name is not the one the preset plays.
    if (described && !job.spec.hash.empty() && manifest.hash != juce::String(job.spec.hash) &&
        atlas::library::findInstrumentAnywhere(job.spec.hash, data_directory) != juce::File())
      return false;
    job.load.file = entry;
    if (isTextInstrument(entry)) {
      if (described) {
        for (const auto& path_override : manifest.path_overrides) {
          const juce::File target = container::fileBelow(folder, path_override.second);
          if (target != juce::File())
            job.load.sfz_options.path_overrides[path_override.first] = target;
        }
      }
      job.load.sfz_options.control_values = job.spec.control_values;
    }
    job.load.sfz_options.confine_to = placement.boundary;
    // The library's copy is the one the user keeps, and may have edited: it
    // plays as it is, and needs no second copy in the cache.
    job.check_hash = false;
    job.populate_cache = false;
    job.from_cache = false;
    return true;
  }

  void Manager::applySpec(int slot, const InstrumentSpec& spec, const juce::File& container_file,
                          const juce::File& library) {
    if (slot < 0 || slot >= kNumSlots)
      return;
    if (spec.empty()) {
      clear(slot);
      return;
    }
    if (shareLoaded(slot, spec))
      return;

    Job job = specJob(slot, spec);

    // Where the path leads now: the library may have moved since it was saved.
    bool unchosen_share = false;
    const juce::File original = openablePath(spec, &unchosen_share);
    // Only the user's own state offers to open a share they have not chosen.
    const juce::File user_library =
        atlas::library::libraryDirectory(atlas::library::Library::kUser, LoadSave::getDataDirectory());
    const bool own_state = own_state_ > 0 || (library != juce::File() && library == user_library);
    bool found = false;
    // The preset's own library first: the copy it was saved with.
    if (library != juce::File() && !spec.library_instrument.empty())
      found = libraryJob(job, container::fileBelow(atlas::library::instrumentsDirectory(library),
                                                   spec.library_instrument));
    if (!found && container_file != juce::File() && !spec.hash.empty() && !spec.files.empty() && !spec.entry.empty()) {
      job.container = container_file;
      job.from_cache = true;
      found = true;
    }
    // The path, decided on the load thread: it may be on a share, and a
    // library may keep it (then it loads as the library has it). When it is
    // gone there, a library or the cache may hold its hash.
    if (!found && original != juce::File()) {
      job.load.file = original;
      job.load.sfz_options.control_values = spec.control_values;
      job.classify = Job::Classify::kNamed;
      job.named_by_state = true;
      found = true;
    }
    // A library holds it: a project made before the preset or its instrument
    // moved, or a preset copied out of its bank.
    if (!found && !spec.hash.empty())
      found = libraryJob(job, atlas::library::findInstrumentAnywhere(spec.hash, LoadSave::getDataDirectory()));
    if (!found && container::isCached(spec.hash) && !spec.entry.empty()) {
      job.from_cache = true;
      found = true;
    }
    if (!found) {
      {
        std::lock_guard<std::mutex> lock(mutex_);
        Slot& state = slots_[static_cast<size_t>(slot)];
        state.request = next_request_++;
        state.has_pending = false;
        // The reference stays for the project's next save, in case the
        // instrument comes back (a drive plugged in again).
        state.spec = keptSpec(spec);
        state.loaded_file = juce::File();
        setStatus(slot, SlotStatus::kFailed, "Failed", 0.0f,
                  (unchosen_share ? "Instrument on a network share: " : "Instrument not found: ") +
                      (state.spec.path.empty() ? spec.name : state.spec.path));
        state.status.unchosen_share = unchosen_share && own_state;
      }
      applyNow(slot, nullptr);
      return;
    }

    {
      std::lock_guard<std::mutex> lock(mutex_);
      Slot& state = slots_[static_cast<size_t>(slot)];
      state.spec = keptSpec(spec);
      // A different instrument's sound must not linger while this one loads.
      state.current = nullptr;
    }
    if (apply_)
      apply_(slot, nullptr, false);
    start(job);
  }

  bool Manager::isConfined(int slot) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return slot >= 0 && slot < kNumSlots && slots_[static_cast<size_t>(slot)].current != nullptr &&
           !slots_[static_cast<size_t>(slot)].sfz_options.confine_to.empty();
  }

  juce::File Manager::loadedFile(int slot) const {
    std::lock_guard<std::mutex> lock(mutex_);
    if (slot < 0 || slot >= kNumSlots)
      return {};
    const Slot& state = slots_[static_cast<size_t>(slot)];
    return state.current != nullptr && !state.from_cache ? state.loaded_file : juce::File();
  }

  InstrumentSpec Manager::spec(int slot) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return slot >= 0 && slot < kNumSlots ? slots_[static_cast<size_t>(slot)].spec : InstrumentSpec();
  }

  std::shared_ptr<const LoadResult> Manager::result(int slot) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return slot >= 0 && slot < kNumSlots ? slots_[static_cast<size_t>(slot)].current : nullptr;
  }

  SlotStatus Manager::status(int slot) const {
    std::lock_guard<std::mutex> lock(mutex_);
    return slot >= 0 && slot < kNumSlots ? slots_[static_cast<size_t>(slot)].status : SlotStatus();
  }

  juce::File Manager::editableFile(int slot) {
    std::lock_guard<std::mutex> lock(mutex_);
    if (slot < 0 || slot >= kNumSlots)
      return {};
    Slot& state = slots_[static_cast<size_t>(slot)];
    if (state.current == nullptr || state.spec.format == "sf2" || state.loaded_file == juce::File())
      return {};
    const juce::File working_root = container::cacheRoot().getChildFile("Working");
    if (!state.from_cache || state.loaded_file.isAChildOf(working_root))
      return state.loaded_file;

    // A cached instrument is never edited in place: copy its text out.
    const std::string& hash = state.current->hash;
    const juce::File working = container::workingFolder(hash);
    if (!container::isValidHash(hash) || !container::isSafeRelativePath(state.current->entry))
      return {};
    for (const FileInfo& info : state.current->files) {
      if (!info.text || !container::isSafeRelativePath(info.relative))
        continue;
      const juce::File target = container::fileBelow(working, info.relative);
      if (!target.existsAsFile()) {
        target.getParentDirectory().createDirectory();
        info.file.copyFileTo(target);
      }
    }
    const juce::File entry = container::fileBelow(working, state.current->entry);
    const juce::File cache_entry = container::fileBelow(container::cacheFolder(hash), state.current->entry);
    SfzParser::Options options = state.sfz_options;
    options.search_roots = { entry.getParentDirectory(), cache_entry.getParentDirectory() };
    state.sfz_options = options;
    state.loaded_file = entry;
    return entry;
  }

  bool Manager::hasPendingLoads() const {
    if (core_->loading > 0)
      return true;
    std::lock_guard<std::mutex> lock(mutex_);
    for (const Slot& slot : slots_) {
      if (slot.has_pending)
        return true;
    }
    return false;
  }

  bool Manager::waitForPendingLoads(int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (core_->loading > 0) {
      if (std::chrono::steady_clock::now() > deadline)
        return false;
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return true;
  }

  bool Manager::waitForCacheWork(int timeout_ms) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(timeout_ms);
    while (core_->loading > 0 || core_->caching > 0) {
      if (std::chrono::steady_clock::now() > deadline)
        return false;
      std::this_thread::sleep_for(std::chrono::milliseconds(2));
    }
    return true;
  }

  void Manager::followLibraryLocation() {
    std::lock_guard<std::mutex> lock(mutex_);
    for (Slot& slot : slots_) {
      if (slot.from_cache || slot.loaded_file == juce::File() || slot.loaded_file.exists())
        continue;
      const juce::String before = slot.loaded_file.getFullPathName();
      slot.loaded_file = atlas::library::currentPath(slot.loaded_file);
      const std::string now = slot.loaded_file.getFullPathName().toStdString();
      for (InstrumentSpec* spec : { &slot.spec, &slot.applied_spec }) {
        if (juce::String(spec->path) == before)
          spec->path = now;
      }
      // What it may read and where it looks move with it.
      for (auto& path_override : slot.sfz_options.path_overrides)
        path_override.second = atlas::library::currentPath(path_override.second);
      for (auto* folders : { &slot.sfz_options.confine_to, &slot.sfz_options.search_roots }) {
        for (auto& folder : *folders)
          folder = atlas::library::currentPath(folder);
      }
    }
  }

  std::set<std::string> Manager::hashesInUse() const {
    return core_->hashesInUse();
  }

  std::set<std::string> Manager::Core::hashesInUse() {
    std::set<std::string> hashes;
    std::lock_guard<std::mutex> lock(mutex);
    for (const Slot& slot : slots) {
      if (slot.current)
        hashes.insert(slot.current->hash);
      if (!slot.spec.hash.empty())
        hashes.insert(slot.spec.hash);
    }
    return hashes;
  }
} // namespace multisample
} // namespace vital
