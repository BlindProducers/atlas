// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "JuceHeader.h"
#include "multisample_loader.h"

#include <functional>
#include <set>
#include <string>
#include <vector>

namespace vital {
namespace multisample {

  // Self-contained presets. A preset whose oscillators play SFZ/SF2
  // instruments is a zip: "preset.json" first, then each instrument's files
  // under "multisample/<hash>/" in their original layout (audio and SF2
  // files stored as they are, SFZ text compressed). Every other preset stays
  // plain JSON. Instruments are played from an extracted copy in the cache.
  namespace container {
    // The most preset JSON read, plain or in a container: more than Atlas
    // writes for every slot's longest sample with wavetables, impulse
    // responses and string bodies (sample_source.cpp checks the arithmetic),
    // and small enough to read into memory.
    constexpr int64_t kMaxPresetTextBytes = 1ll << 30;
    constexpr const char* kPresetEntry = "preset.json";

    bool isContainer(const juce::File& file);
    // A path that stays inside whatever folder it is taken from: relative,
    // with no ".." or drive. Instrument files are stored and placed only by
    // these, joined with fileBelow.
    bool isSafeRelativePath(const std::string& relative);
    // `relative` under `folder`, taken literally (a leading "~" is a name);
    // none when it is not a safe relative path.
    juce::File fileBelow(const juce::File& folder, const std::string& relative);
    // A path that makes the system connect to another machine: a Windows
    // share, or a macOS automount path (/net, /Network). Give the path as it
    // will be opened (getFullPathName), since ".." and doubled separators
    // can turn a local spelling into a share.
    bool isNetworkPath(const juce::String& path);
    // The machine and share a network path reaches, "\\server\share" or
    // "/net/host"; empty for a local path.
    juce::String shareRoot(const juce::String& path);
    // Whether a share root names a server and share ("\\server\share",
    // "/net/host"), rather than a Windows device path (\\?\C:, \\.\pipe),
    // which is never opened or chosen.
    bool isServerShare(const juce::String& share);
    // The server a share root names: "server" for "\\server\share", "host"
    // for "/net/host"; empty for anything else.
    juce::String serverName(const juce::String& share);
    // The preset JSON of a plain or container preset, from a regular file
    // only. Text over kMaxPresetTextBytes is refused; a positive `max_bytes` reads only
    // that much of the start (metadata reads).
    bool readPresetText(const juce::File& file, std::string& text, int64_t max_bytes = -1);

    struct Instrument {
      std::string hash;
      std::vector<FileInfo> files;
    };

    // Writes a container preset (to a temporary file, then into place).
    bool write(const juce::File& target, const std::string& preset_json,
               const std::vector<Instrument>& instruments, std::string& error);
    // Replaces the preset JSON of an existing preset, plain or container.
    bool replacePresetText(const juce::File& file, const std::string& preset_json, std::string& error);

    // ---- The instrument cache ----
    juce::File cacheRoot();
    // Tests point the cache somewhere temporary.
    void setCacheRootForTesting(const juce::File& folder);
    juce::File cacheFolder(const std::string& hash);
    // Editable copies of cached SFZ text, by hash.
    juce::File workingFolder(const std::string& hash);
    // True for the loader's own 32-digit hex hashes, the only form that may name a cache folder.
    bool isValidHash(const std::string& hash);
    bool isCached(const std::string& hash);
    // The file the user loaded a cached instrument of their own from; empty
    // for any other.
    juce::String ownSource(const std::string& hash);
    // Marks a cached instrument as just used (eviction is least recently used first).
    void touch(const std::string& hash);

    // Extracts an instrument from a container preset into the cache, checking
    // each file's CRC, and records it as shared. `progress` returns false to
    // cancel.
    bool extractToCache(const juce::File& container, const std::string& hash, const std::vector<FileInfo>& files,
                        const std::function<bool(float)>& progress, std::string& error);
    // Places an instrument the user loaded from `source` in the cache by
    // hard link, or by copy when linking fails and the files total less than
    // `max_copy_bytes`, and records it as theirs. A copy asks `cancelled`
    // between pieces of a few megabytes.
    bool populateCache(const std::string& hash, const std::vector<FileInfo>& files, const juce::File& source,
                       int64_t max_copy_bytes, const std::function<bool()>& cancelled = {});
    // Extracts an instrument's files from a container preset into `folder`,
    // made fresh, checking each file's CRC; on failure the folder is removed.
    // `progress` returns false to cancel.
    bool extractTo(const juce::File& container, const std::string& hash, const std::vector<FileInfo>& files,
                   const juce::File& folder, const std::function<bool(float)>& progress, std::string& error);
    // Places an instrument's files under `folder` (made if need be) by hard
    // link, or by copy when linking fails and the copies total at most
    // `max_copy_bytes` (negative for no limit). A copy asks `cancelled`
    // between pieces of a few megabytes.
    bool placeFiles(const std::vector<FileInfo>& files, const juce::File& folder, int64_t max_copy_bytes,
                    const std::function<bool()>& cancelled, std::string& error);
    // Removes least recently used instruments until the cache fits the budget.
    // `cancelled` is asked between folders.
    void pruneCache(int64_t budget_bytes, const std::set<std::string>& in_use,
                    const std::function<bool()>& cancelled = {});
  } // namespace container
} // namespace multisample
} // namespace vital
