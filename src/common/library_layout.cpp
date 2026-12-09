// SPDX-License-Identifier: GPL-3.0-or-later
#include "library_layout.h"
#include "community_library.h"
#include "load_save.h"
#include "multisample_container.h"
#include "multisample_loader.h"
#include "multisample_manager.h"
#include "synth_constants.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <optional>
#include <map>
#include <mutex>
#include <set>
#include <thread>

#if JUCE_WINDOWS
#include <filesystem>
#else
#include <climits>
#include <cstdlib>
#include <sys/stat.h>
#endif

#if JUCE_WINDOWS
namespace juce {
  // juce8-windows-reparse-links.patch: a symbolic link, or a junction for a
  // folder on a local drive, made without privilege; and a link's target as
  // it is stored, with whether the link calls it relative.
  bool juce_createWindowsLink(const File& link, const String& nativePathOfTarget, bool isDirectory);
  bool juce_readWindowsLink(const File& link, String& target, bool& relative);
}
#endif

namespace atlas::library {

juce::File childNamed(const juce::File& folder, const juce::String& name) {
  return juce::File::createFileWithoutCheckingPath(juce::File::addTrailingSeparator(folder.getFullPathName()) + name);
}

namespace {
  const char* const kLibraryNames[] = { "Factory", "User", "Third Party", "Community" };
  // By Kind: the folder in a library, and the folder in a bank archive.
  const char* const kKindFolderNames[] = { "Banks", "Wavetables", "Multisamples", "Samples", "LFO Presets",
                                           "FX Presets", "Impulse Responses" };
  const char* const kArchiveFolderNames[] = { "Presets", "Wavetables", "Multisamples", "Samples", "LFOs", "FX",
                                              "Impulse Responses" };
  constexpr const char* kCommunityArchives = "Archives";
  constexpr const char* kCommunityPreviews = "Previews";
  constexpr const char* kDefaultBankFallback = "My Bank";
  constexpr const char* kLayoutConfigKey = "library_layout";
  constexpr const char* kDefaultBankConfigKey = "default_bank";
  constexpr const char* kMigrationLogName = "Migration.txt";
  // The Factory content in the Atlas repository; Vital's content, which users
  // copied in by hand, is the Vital bank.
  constexpr const char* kAtlasFactoryBank = "Atlas";
  constexpr const char* kAtlasFactoryPresets = "Oscillator Slots";
  constexpr const char* kVitalFactoryBank = "Vital";

  juce::StringArray pathParts(const juce::File& path, const juce::File& base) {
    juce::StringArray parts;
    parts.addTokens(path.getRelativePathFrom(base), juce::File::getSeparatorString(), "");
    parts.removeEmptyStrings();
    return parts;
  }

  bool naturalLess(const juce::File& a, const juce::File& b) {
    return a.getFileName().compareNatural(b.getFileName()) < 0;
  }

  bool naturalPathLess(const juce::File& a, const juce::File& b) {
    return a.getFullPathName().compareNatural(b.getFullPathName()) < 0;
  }

  // Names the library never treats as content: dot files (.DS_Store, a
  // staging folder) and macOS resource forks.
  bool isHiddenName(const juce::String& name) {
    return name.startsWithChar('.') || name == "__MACOSX";
  }

  // The children of a folder that are content, in natural order.
  juce::Array<juce::File> contentOf(const juce::File& folder, int what = juce::File::findFilesAndDirectories) {
    juce::Array<juce::File> children;
    if (folder.isDirectory())
      folder.findChildFiles(children, what | juce::File::ignoreHiddenFiles, false);
    for (int i = children.size() - 1; i >= 0; --i) {
      if (isHiddenName(children[i].getFileName()))
        children.remove(i);
    }
    std::sort(children.begin(), children.end(), naturalLess);
    return children;
  }

  bool isPresetFile(const juce::File& file) {
    return file.hasFileExtension(vital::kPresetExtension) || file.hasFileExtension(vital::kLegacyPresetExtension);
  }

  // `file` with every link on its path resolved; none when it does not
  // exist. Not getLinkedTarget, which reads a target starting with '~' as a
  // home folder where the system reads a name.
  juce::File realPath(const juce::File& file) {
#if JUCE_WINDOWS
    // std::filesystem::canonical asks GetFinalPathNameByHandleW: every link,
    // junction, SUBST drive and short name on the way resolved. None when it
    // cannot, so a link that leads where it cannot be read never passes.
    std::error_code error;
    const auto real = std::filesystem::canonical(std::filesystem::path(file.getFullPathName().toWideCharPointer()), error);
    if (error)
      return {};
    juce::String path(real.wstring().c_str());
    if (path.startsWith("\\\\?\\UNC\\"))
      path = "\\\\" + path.substring(8);
    else if (path.startsWith("\\\\?\\"))
      path = path.substring(4);
    return juce::File(path);
#else
    char resolved[PATH_MAX];
    if (realpath(file.getFullPathName().toRawUTF8(), resolved) == nullptr)
      return {};
    return juce::File(juce::String::fromUTF8(resolved));
#endif
  }

  // Whether `file` lies in a library's kind folder (Banks, Wavetables and
  // the rest) below `data_directory`, with no hidden folder on the way: not
  // the Atlas folder's own files (errors.txt, Migration.txt, the preset
  // index, Downloads.json) or a staging folder.
  bool isInKindFolder(const juce::File& file, const juce::File& data_directory) {
    if (!file.isAChildOf(data_directory))
      return false;
    const juce::StringArray parts = pathParts(file, data_directory);
    Library library;
    Kind kind;
    if (parts.size() < 3 || !libraryFromName(parts[0], library) || !kindFromFolderName(parts[1], kind) ||
        parts[1] != kindFolderName(kind))
      return false;
    for (const auto& part : parts) {
      if (isHiddenName(part))
        return false;
    }
    return true;
  }

  // Whether `file` is a regular file, not a device or a pipe a link may name.
  bool isRegularFile(const juce::File& file) {
#if JUCE_WINDOWS
    return file.existsAsFile();
#else
    struct stat info;
    return stat(file.getFullPathName().toRawUTF8(), &info) == 0 && S_ISREG(info.st_mode);
#endif
  }

  // The file a link leads to when it is a regular file in a library's kind
  // folder (`real_data_directory` is the Atlas folder's real path); none
  // otherwise. Each link on the way is read as text first and must name a
  // path in the Atlas folder, so realpath never reaches a path elsewhere,
  // which under /net would mount a server.
  juce::File linkedFileIn(const juce::File& link, const juce::File& data_directory,
                          const juce::File& real_data_directory) {
#if !JUCE_WINDOWS
    juce::File hop = link;
    for (int i = 0; i < 8 && hop.isSymbolicLink(); ++i) {
      const juce::String target = hop.getNativeLinkedTarget();
      hop = juce::File(target.startsWithChar('/') ? target : hop.getParentDirectory().getFullPathName() + "/" + target);
      if (!hop.isAChildOf(data_directory) && !hop.isAChildOf(real_data_directory))
        return {};
    }
#endif
    const juce::File target = realPath(link);
    if (target == juce::File() || !isInKindFolder(target, real_data_directory))
      return {};
    return isRegularFile(target) ? target : juce::File();
  }

  // A free name beside `file`, numbered as freeInstrumentFolder numbers a
  // folder and joined literally: getNonexistentSibling reads a name starting
  // with '~' as a home folder.
  juce::File freeSibling(const juce::File& file) {
    const juce::File folder = file.getParentDirectory();
    const juce::String stem = file.getFileNameWithoutExtension();
    const juce::String extension = file.getFileExtension();
    juce::File candidate = file;
    for (int n = 2; candidate.exists() || candidate.isSymbolicLink(); ++n)
      candidate = childNamed(folder, stem + " " + juce::String(n) + extension);
    return candidate;
  }

  // A relative path read from an archive, preset or manifest, below
  // `folder`, by the rule instrument files follow: none when it is absolute,
  // names a drive or has a ".." part.
  juce::File fileBelow(const juce::File& folder, const juce::String& relative) {
    return vital::multisample::container::fileBelow(folder, relative.toStdString());
  }

  // legalName as builds before 2.1 had it: createLegalFileName also took
  // out # @ , ; ^ and cut a name at 128 characters.
  juce::String olderLegalName(const juce::String& name, const juce::String& fallback) {
    return legalName(juce::File::createLegalFileName(name.trim()), fallback);
  }

  // A name that is one folder below another, as it is: not hidden, no
  // separator, neither "." nor "..".
  bool isPlainName(const juce::String& name) {
    return name.isNotEmpty() && !name.startsWithChar('.') && !name.containsAnyOf("/\\") && name.trim() == name;
  }


  // Whether a link lies anywhere below `folder`.
  bool holdsLink(const juce::File& folder) {
    for (const auto& entry : juce::RangedDirectoryIterator(folder, true, "*", juce::File::findFilesAndDirectories,
                                                           juce::File::FollowSymlinks::no)) {
      if (entry.getFile().isSymbolicLink())
        return true;
    }
    return false;
  }

  // Everything under `from` goes to `to`, merging folders that are both
  // there. Two files of one name: `replace` puts the new one in place of the
  // old (and counts it), otherwise both are kept. Each rename is recorded.
  // With `leave_links`, a link below `from` stays where it is and the rest
  // moves around it.
  bool mergeMove(const juce::File& from, const juce::File& to, std::vector<Move>& moves, juce::StringArray& problems,
                 bool replace = false, int* replaced = nullptr, bool leave_links = false) {
    if (from == to)
      return true;
    // A link is only ever renamed: merging or replacing through it would
    // move or delete the files it points at, on either side.
    if (from.isSymbolicLink() && (to.exists() || to.isSymbolicLink() || leave_links)) {
      problems.add("Left the link " + from.getFullPathName() + " where it is");
      return false;
    }
    if (to.isSymbolicLink()) {
      problems.add("Left " + from.getFullPathName() + " where it is: " + to.getFullPathName() + " is a link");
      return false;
    }
    if (leave_links && !to.exists() && from.isDirectory() && holdsLink(from) && !to.createDirectory()) {
      problems.add("Could not create " + to.getFullPathName());
      return false;
    }
    if (!to.exists()) {
      if (!to.getParentDirectory().createDirectory()) {
        problems.add("Could not create " + to.getParentDirectory().getFullPathName());
        return false;
      }
      if (from.moveFileTo(to)) {
        moves.push_back({ from, to });
        return true;
      }
      // A folder can't be renamed onto another disk on Windows (a kind
      // folder linked to another drive): its files go one at a time.
      if (from.isDirectory() && !from.isSymbolicLink() && !to.exists() && to.createDirectory())
        return mergeMove(from, to, moves, problems, replace, replaced, leave_links);
      problems.add("Could not move " + from.getFullPathName() + " to " + to.getFullPathName());
      return false;
    }
    if (from.isDirectory() && to.isDirectory()) {
      bool ok = true;
      for (const auto& child : contentOf(from))
        ok = mergeMove(child, childNamed(to, child.getFileName()), moves, problems, replace, replaced, leave_links) && ok;
      // What is left is hidden (.DS_Store); the folder goes with it.
      juce::Array<juce::File> left;
      from.findChildFiles(left, juce::File::findFilesAndDirectories, false);
      bool only_hidden_files = true;
      for (const auto& file : left)
        only_hidden_files = only_hidden_files && !file.isDirectory() &&
                            (file.isHidden() || isHiddenName(file.getFileName()));
      if (ok && only_hidden_files)
        from.deleteRecursively();
      return ok;
    }
    if (replace && !from.isDirectory() && !to.isDirectory()) {
      if (to.deleteFile() && from.moveFileTo(to)) {
        moves.push_back({ from, to });
        if (replaced != nullptr)
          ++*replaced;
        return true;
      }
      problems.add("Could not replace " + to.getFullPathName());
      return false;
    }
    const juce::File alternative = freeSibling(to);
    if (from.moveFileTo(alternative)) {
      moves.push_back({ from, alternative });
      problems.add(to.getFullPathName() + " was there already, so " + from.getFileName() + " became " +
                   alternative.getFileName());
      return true;
    }
    problems.add("Could not move " + from.getFullPathName() + " to " + alternative.getFullPathName());
    return false;
  }

  // Deletes a folder that holds nothing but hidden files.
  void removeIfEmpty(const juce::File& folder) {
    if (!folder.isDirectory())
      return;
    juce::Array<juce::File> left;
    folder.findChildFiles(left, juce::File::findFilesAndDirectories, false);
    for (const auto& file : left) {
      if (file.isDirectory() || !(file.isHidden() || isHiddenName(file.getFileName())))
        return;
    }
    folder.deleteRecursively();
  }

  int layoutVersion() {
    const json config = LoadSave::getConfigJson();
    if (config.is_object() && config.count(kLayoutConfigKey) && config[kLayoutConfigKey].is_number_integer())
      return config[kLayoutConfigKey].get<int>();
    return 0;
  }

  void setLayoutVersion(int version) {
    json config = LoadSave::getConfigJson();
    if (!config.is_object())
      config = json::object();
    config[kLayoutConfigKey] = version;
    LoadSave::saveJsonToConfig(config);
  }

  // Whether the community library's downloaded archives hold one called `name`.
  bool cameFromTheCommunity(const juce::File& data_directory, const juce::String& name) {
    const juce::File community = libraryDirectory(Library::kCommunity, data_directory);
    for (const char* folder_name : { kCommunityArchives, "Banks" }) {
      const juce::File archives = community.getChildFile(folder_name);
      if (!archives.isDirectory())
        continue;
      juce::Array<juce::File> found;
      archives.findChildFiles(found, juce::File::findFiles | juce::File::ignoreHiddenFiles, true, vital::kBankExtensionsList,
                              juce::File::FollowSymlinks::no);
      for (const auto& archive : found) {
        if (archive.getFileNameWithoutExtension().equalsIgnoreCase(name))
          return true;
      }
    }
    return false;
  }

  void appendLog(const juce::File& data_directory, const juce::String& title, const juce::StringArray& lines,
                 const juce::StringArray& problems) {
    if (lines.isEmpty() && problems.isEmpty())
      return;
    juce::String text = title + ", " + juce::Time::getCurrentTime().toString(true, true, false, true) + "\n";
    for (const auto& line : lines)
      text += "  " + line + "\n";
    for (const auto& problem : problems)
      text += "  Problem: " + problem + "\n";
    migrationLogFile(data_directory).appendText(text + "\n");
  }

  // The author the loose presets in `folder` agree on, as a bank name; empty
  // when they name none.
  juce::String commonAuthor(const juce::File& folder) {
    juce::Array<juce::File> presets;
    folder.findChildFiles(presets, juce::File::findFiles | juce::File::ignoreHiddenFiles, false,
                          vital::kPresetExtensionsList);
    std::map<juce::String, int> counts;
    for (const auto& preset : presets) {
      const juce::String author = legalName(LoadSave::getAuthorFromFile(preset), {});
      if (author.isNotEmpty())
        ++counts[author];
    }
    juce::String best;
    int best_count = 0;
    for (const auto& [author, count] : counts) {
      if (count > best_count) {
        best = author;
        best_count = count;
      }
    }
    return best;
  }

  bool isTextFile(const juce::File& file) {
    static const char* const kTextExtensions[] = { "atp", "vital", "att", "vitaltable", "ats", "vitallfo", "atf",
                                                   "atfx", "sfz", "sfzh", "dspreset", "txt", "json", "xml", "md" };
    for (const char* extension : kTextExtensions) {
      if (file.hasFileExtension(extension))
        return true;
    }
    return false;
  }

  int compressionFor(const juce::File& file) {
    // Presets carrying multi-sample instruments are zips of audio already.
    if (!isTextFile(file) || vital::multisample::container::isContainer(file))
      return 0;
    return 9;
  }

  // An archive entry's path, with directory entries, resource forks and
  // hidden files marked as nothing to unpack.
  juce::StringArray entryParts(const juce::ZipFile::ZipEntry& entry, bool& skip) {
    juce::StringArray parts;
    parts.addTokens(entry.filename.replaceCharacter('\\', '/'), "/", "");
    parts.removeEmptyStrings();
    skip = parts.isEmpty() || entry.filename.endsWithChar('/');
    for (const auto& part : parts) {
      if (isHiddenName(part))
        skip = true;
    }
    return parts;
  }

  // Whether `folder` is in the shape of a bank archive: a kind folder of
  // either naming inside it. A link is none, since dissolve leaves it: a
  // folder holding one would be filed again before every scan.
  bool hasKindFolders(const juce::File& folder) {
    for (const auto& child : contentOf(folder, juce::File::findDirectories)) {
      Kind kind;
      if (!child.isSymbolicLink() && kindFromFolderName(child.getFileName(), kind))
        return true;
    }
    return false;
  }

  // The folders a library holds in the current layout.
  bool isLayoutFolder(Library library, const juce::String& name) {
    for (Kind kind : kinds()) {
      if (name == kindFolderName(kind))
        return true;
    }
    return library == Library::kCommunity && (name == kCommunityArchives || name == kCommunityPreviews);
  }

  bool isInstrumentText(const std::string& relative) {
    const juce::String name(relative);
    return name.endsWithIgnoreCase(".sfz") || name.endsWithIgnoreCase(".sfzh") || name.endsWithIgnoreCase(".dspreset") ||
           name.endsWithIgnoreCase(".txt") || name.endsWithIgnoreCase(".json");
  }

  // A free folder in `instruments` for an instrument called `name`: the name,
  // or a numbered sibling when it is taken.
  juce::File freeInstrumentFolder(const juce::File& instruments, const juce::String& name) {
    const juce::String legal = legalName(name, "Instrument");
    juce::File folder = childNamed(instruments, legal);
    for (int n = 2; folder.exists() || folder.isSymbolicLink() ||
                    folder.getSiblingFile("." + folder.getFileName() + ".placing").exists();
         ++n)
      folder = childNamed(instruments, legal + " " + juce::String(n));
    return folder;
  }

  // The hidden folder an instrument is filled in before it takes its name.
  juce::File placingFolder(const juce::File& folder) {
    return folder.getSiblingFile("." + folder.getFileName() + ".placing");
  }

  // Writes the manifest into the folder being filled and moves it into place.
  bool completeInstrumentFolder(const juce::File& partial, const juce::File& folder, const InstrumentManifest& manifest,
                                juce::String& error) {
    if (!writeInstrumentManifest(partial, manifest)) {
      error = "Could not write " + partial.getChildFile(kInstrumentManifestName).getFullPathName();
      partial.deleteRecursively();
      return false;
    }
    if (!partial.moveFileTo(folder)) {
      error = "Could not move the instrument into " + folder.getFullPathName();
      partial.deleteRecursively();
      return false;
    }
    return true;
  }

  InstrumentManifest manifestFor(const juce::String& name, const std::string& hash, const std::string& entry,
                                 const std::string& format, const std::vector<vital::multisample::FileInfo>& files,
                                 const std::map<std::string, std::string>& path_overrides, bool confined) {
    InstrumentManifest manifest;
    manifest.confined = confined;
    manifest.hash = juce::String(hash);
    manifest.entry = juce::String(entry);
    manifest.format = juce::String(format);
    manifest.name = name;
    for (const auto& info : files)
      manifest.files.push_back({ info.relative, info.size, info.crc, info.text });
    manifest.path_overrides = path_overrides;
    manifest.valid = true;
    return manifest;
  }

  // What dissolving a bank-shaped folder came to.
  struct Dissolved {
    bool presets = false;
    juce::StringArray packs;
    int replaced = 0;
  };

  // Files `root`, a folder in the shape of a bank archive, into `library`:
  // Presets becomes the bank `name`, every other kind folder a pack of that
  // name (or its contents go straight into the kind folder when `flat`), and
  // each instrument in Multisamples the library's. `importing` replaces files
  // already there and leaves out an instrument the library has by hash;
  // otherwise both are kept, numbered. Loose presets join the bank; anything
  // else stays where it is.
  // Deletes `folder` and everything below it a file at a time, never
  // through a link, until `stop` says so. True once it is gone.
  bool deleteStoppably(const juce::File& folder, const std::function<bool()>& stop) {
    if (folder.isSymbolicLink() || !folder.isDirectory())
      return folder.deleteFile();
    juce::Array<juce::File> entries;
    folder.findChildFiles(entries, juce::File::findFilesAndDirectories, true, "*", juce::File::FollowSymlinks::no);
    // Deepest first, so each folder is empty when its turn comes.
    std::sort(entries.begin(), entries.end(), [](const juce::File& a, const juce::File& b) {
      return a.getFullPathName().length() > b.getFullPathName().length();
    });
    for (const auto& entry : entries) {
      if (stop && stop())
        return false;
      entry.deleteFile();
    }
    return folder.deleteFile();
  }

  // Hidden folders Atlas's jobs make: an import unpacking, a move copying,
  // and a moved library's old folder being removed.
  constexpr const char* kImportFolderPrefix = ".Atlas import ";
  constexpr const char* kMoveFolderPrefix = ".Atlas move ";
  constexpr const char* kOldFolderPrefix = ".Atlas old ";
  // Such folders a job left when Atlas closed, one path a line, removed when
  // Atlas next starts rather than while the host waits.
  constexpr const char* kLeftoversName = ".Atlas leftovers";

  bool isJobFolderName(const juce::String& name) {
    return name.startsWith(kImportFolderPrefix) || name.startsWith(kMoveFolderPrefix) ||
           name.startsWith(kOldFolderPrefix);
  }

  // The leftovers list is read and written by one thread at a time.
  std::mutex& leftoversMutex() {
    static std::mutex mutex;
    return mutex;
  }

  juce::StringArray readLeftovers(const juce::File& list) {
    if (!list.existsAsFile() || list.isSymbolicLink() || list.getSize() > (1 << 20))
      return {};
    juce::StringArray lines = juce::StringArray::fromLines(list.loadFileAsString());
    lines.removeEmptyStrings();
    return lines;
  }

  void leaveForLater(const juce::File& folder, const juce::File& data_directory) {
    std::lock_guard<std::mutex> lock(leftoversMutex());
    childNamed(data_directory, kLeftoversName).appendText(folder.getFullPathName() + "\n");
  }

  // Removes the listed folders, keeping a line whose disk is away, then any
  // job folder at the top of the library a day old (one a job cut short
  // before the list was kept; a day, since another process may be using
  // one). Stops once `stop` says so.
  void removeLeftovers(const juce::File& data_directory, const std::function<bool()>& stop) {
    const juce::File list = childNamed(data_directory, kLeftoversName);
    juce::StringArray listed;
    {
      std::lock_guard<std::mutex> lock(leftoversMutex());
      listed = readLeftovers(list);
    }
    juce::StringArray handled;
    for (const auto& line : listed) {
      if (stop && stop())
        break;
      // Only what a job named so: never anything else the file may list.
      const juce::File folder = juce::File::isAbsolutePath(line) ? juce::File(line) : juce::File();
      if (folder == juce::File() || !isJobFolderName(folder.getFileName())) {
        handled.add(line);
        continue;
      }
      if (!folder.getParentDirectory().isDirectory())
        continue;   // its disk is away
      if (deleteStoppably(folder, stop) || !folder.exists())
        handled.add(line);
    }
    const juce::Time day_ago = juce::Time::getCurrentTime() - juce::RelativeTime::days(1);
    juce::Array<juce::File> top;
    data_directory.findChildFiles(top, juce::File::findDirectories, false, "*");
    for (const auto& folder : top) {
      if (stop && stop())
        break;
      if (isJobFolderName(folder.getFileName()) && !folder.isSymbolicLink() &&
          folder.getLastModificationTime() < day_ago && !listed.contains(folder.getFullPathName()))
        deleteStoppably(folder, stop);
    }
    std::lock_guard<std::mutex> lock(leftoversMutex());
    juce::StringArray left = readLeftovers(list);
    for (const auto& line : handled)
      left.removeString(line);
    if (left.isEmpty())
      list.deleteFile();
    else
      list.replaceWithText(left.joinIntoString("\n") + "\n");
  }

  // A link at `link` to `target_path`, a folder's or a file's.
  bool makeLinkTo(const juce::File& link, const juce::String& target_path, bool folder) {
#if JUCE_WINDOWS
    return juce::juce_createWindowsLink(link, target_path, folder) && link.isSymbolicLink();
#else
    juce::ignoreUnused(folder);
    return juce::File::createSymbolicLink(link, target_path, false) && link.isSymbolicLink();
#endif
  }

  // Links each instrument in the linked folder `linked` into `instruments`,
  // under a free name, to where it really is. False, with nothing made, when
  // a folder's link fails; a loose file whose link can't be made (Windows
  // without Developer Mode) is left out with a line.
  bool linkInstrumentsOf(const juce::File& linked, const juce::File& instruments, juce::StringArray& lines,
                         const juce::File& data_directory) {
    const juce::File real = realPath(linked);
    if (real == juce::File() || !instruments.createDirectory())
      return false;
    std::vector<juce::File> made;
    juce::StringArray made_lines;
    for (const auto& instrument : contentOf(real)) {
      const juce::File link = instrument.isDirectory() ? freeInstrumentFolder(instruments, instrument.getFileName())
                                                       : freeSibling(childNamed(instruments, instrument.getFileName()));
      if (!makeLinkTo(link, instrument.getFullPathName(), instrument.isDirectory())) {
        if (!instrument.isDirectory()) {
          made_lines.add("Left " + instrument.getFullPathName() + " out of Multisamples: it could not be linked");
          continue;
        }
        for (const auto& undo : made)
          undo.deleteFile();
        return false;
      }
      made.push_back(link);
      made_lines.add("Linked " + link.getRelativePathFrom(data_directory) + " to " + instrument.getFullPathName());
    }
    lines.addArray(made_lines);
    return true;
  }

  void dissolve(const juce::File& root, const juce::String& name, Library library, const juce::File& data_directory,
                bool flat, bool importing, bool leave_links, std::vector<Move>& moves, juce::StringArray& lines,
                juce::StringArray& problems, Dissolved& result) {
    if (root.isSymbolicLink())
      return;
    auto move = [&](const juce::File& from, const juce::File& to) {
      const size_t before = moves.size();
      // With `leave_links` (a folder dropped in from elsewhere), a link stays
      // where it is and the rest moves around it: filing it would bring into
      // the library what it leads to, which scans follow. The user's own
      // folders take their links along, as links.
      if (mergeMove(from, to, moves, problems, importing, &result.replaced, leave_links) && moves.size() > before &&
          !importing)
        lines.add("Moved " + from.getRelativePathFrom(data_directory) + " to " + to.getRelativePathFrom(data_directory));
    };
    const juce::File bank = bankDirectory(library, name, data_directory);
    for (const auto& child : contentOf(root)) {
      Kind kind;
      if (child.isSymbolicLink() && leave_links) {
        if (!importing)
          lines.add("Left " + child.getRelativePathFrom(data_directory) + " where it is");
      }
      else if (child.isDirectory() && kindFromFolderName(child.getFileName(), kind)) {
        if (kind == Kind::kPresets) {
          move(child, bank);
          result.presets = true;
        }
        else if (kind == Kind::kMultisamples && child.isSymbolicLink()) {
          // The user's own linked folder of instruments: each instrument in
          // it gets a link of its own in the library's Multisamples, where
          // presets look for it, and nothing is moved out through it. Where
          // one can't be made, the folder link stays where it is.
          if (linkInstrumentsOf(child, kindDirectory(library, Kind::kMultisamples, data_directory), lines,
                                data_directory)) {
            child.deleteFile();
            result.packs.addIfNotAlreadyThere(kindFolderName(kind));
          }
          else
            problems.add("Left " + child.getRelativePathFrom(data_directory) +
                         " where it is: its instruments could not be linked into Multisamples");
        }
        else if (kind == Kind::kMultisamples) {
          const juce::File instruments = kindDirectory(library, Kind::kMultisamples, data_directory);
          for (const auto& instrument : contentOf(child)) {
            if (importing && instrument.isDirectory()) {
              const auto incoming = readInstrumentManifest(instrument);
              if (incoming.valid && findInstrumentByHash(incoming.hash.toStdString(),
                                                         libraryDirectory(library, data_directory)) != juce::File())
                continue;   // the library has it; the copy goes with the staging folder
            }
            juce::File target = childNamed(instruments, instrument.getFileName());
            // A link there, even one leading nowhere, is taken too.
            if (target.exists() || target.isSymbolicLink()) {
              // Two instruments are never merged into one folder.
              target = instrument.isDirectory() ? freeInstrumentFolder(instruments, instrument.getFileName())
                                                : freeSibling(target);
            }
            move(instrument, target);
          }
          removeIfEmpty(child);
          result.packs.addIfNotAlreadyThere(kindFolderName(kind));
        }
        else {
          move(child, flat ? kindDirectory(library, kind, data_directory) : packDirectory(library, kind, name, data_directory));
          result.packs.addIfNotAlreadyThere(kindFolderName(kind));
        }
      }
      else if (!child.isDirectory() && isPresetFile(child)) {
        move(child, childNamed(bank, child.getFileName()));
        result.presets = true;
      }
      else if (!importing) {
        lines.add("Left " + child.getRelativePathFrom(data_directory) + " where it is");
      }
    }
    removeIfEmpty(root);
  }

  // Files every bank-shaped folder at the top of the Atlas folder into Third
  // Party, or Community when its archive was downloaded from there.
  // The end of Migration.txt, where a scan's logged problems are: the log
  // only grows, and a pipe or device in its place would block the scan.
  juce::String recentMigrationLog(const juce::File& data_directory) {
    constexpr juce::int64 kTailBytes = 1 << 20;
    const juce::File log = migrationLogFile(data_directory);
    if (!LoadSave::isRegularFile(log))
      return {};
    juce::FileInputStream stream(log);
    if (!stream.openedOk())
      return {};
    stream.setPosition(std::max<juce::int64>(0, stream.getTotalLength() - kTailBytes));
    juce::MemoryBlock tail;
    stream.readIntoMemoryBlock(tail, kTailBytes);
    return tail.toString();
  }

  void moveStrayBanks(const juce::File& data_directory, std::vector<Move>& moves, juce::StringArray& lines,
                      juce::StringArray& problems) {
    std::optional<juce::String> logged;
    auto alreadyLogged = [&](const juce::String& problem) {
      if (!logged)
        logged = recentMigrationLog(data_directory);
      return logged->contains("Problem: " + problem);
    };
    for (const auto& folder : contentOf(data_directory, juce::File::findDirectories)) {
      Library library;
      if (libraryFromName(folder.getFileName(), library) || !hasKindFolders(folder))
        continue;
      // A folder linked in (Atlas/Vital -> a folder elsewhere) is not filed:
      // its files would leave the folder it leads to. Said once.
      if (folder.isSymbolicLink()) {
        const juce::String problem = "Left the folder link " + folder.getFullPathName() + " where it is";
        if (!alreadyLogged(problem))
          problems.add(problem);
        continue;
      }
      const Library target = cameFromTheCommunity(data_directory, folder.getFileName()) ? Library::kCommunity
                                                                                        : Library::kThirdParty;
      const size_t before = moves.size();
      juce::StringArray folder_lines, folder_problems;
      Dissolved dissolved;
      dissolve(folder, folder.getFileName(), target, data_directory, false, false, true, moves, folder_lines,
               folder_problems, dissolved);
      if (moves.size() == before) {
        // A folder left with only what cannot move (a link where its
        // target's name is taken) comes back at every scan: its problems
        // are logged once.
        for (const auto& problem : folder_problems) {
          if (!alreadyLogged(problem))
            problems.add(problem);
        }
        continue;
      }
      lines.add("Filed " + folder.getFileName() + " into " + libraryName(target));
      lines.addArray(folder_lines);
      problems.addArray(folder_problems);
    }
  }
}

const std::vector<Library>& libraries() {
  static const std::vector<Library> all { Library::kFactory, Library::kUser, Library::kThirdParty, Library::kCommunity };
  return all;
}

juce::String libraryName(Library library) {
  return kLibraryNames[static_cast<int>(library)];
}

bool libraryFromName(const juce::String& name, Library& library) {
  for (Library candidate : libraries()) {
    if (name == libraryName(candidate)) {
      library = candidate;
      return true;
    }
  }
  return false;
}

const std::vector<Kind>& kinds() {
  static const std::vector<Kind> all { Kind::kPresets, Kind::kWavetables, Kind::kMultisamples, Kind::kSamples,
                                       Kind::kLfos, Kind::kFx, Kind::kImpulseResponses };
  return all;
}

juce::String kindFolderName(Kind kind) {
  return kKindFolderNames[static_cast<int>(kind)];
}

juce::String archiveFolderName(Kind kind) {
  return kArchiveFolderNames[static_cast<int>(kind)];
}

bool kindFromFolderName(const juce::String& name, Kind& kind) {
  for (Kind candidate : kinds()) {
    if (name == kindFolderName(candidate) || name == archiveFolderName(candidate)) {
      kind = candidate;
      return true;
    }
  }
  return false;
}

juce::String Location::category() const {
  return folders.joinIntoString(" / ");
}

Location locate(const juce::File& path, const juce::File& data_directory) {
  Location location;
  if (data_directory == juce::File() || !path.isAChildOf(data_directory))
    return location;
  const juce::StringArray parts = pathParts(path, data_directory);
  if (parts.isEmpty() || !libraryFromName(parts[0], location.library))
    return location;
  location.in_library = true;
  // A path that is no folder (a file, or a download not made yet) ends in its name.
  const int folder_parts = path.isDirectory() ? parts.size() : parts.size() - 1;
  if (folder_parts < 2)
    return location;
  bool found = false;
  for (Kind kind : kinds()) {
    if (parts[1] == kindFolderName(kind)) {
      location.kind = kind;
      found = true;
    }
  }
  if (!found)
    return location;
  location.in_kind = true;
  if (folder_parts < 3)
    return location;
  (location.kind == Kind::kPresets ? location.bank : location.pack) = parts[2];
  for (int i = 3; i < folder_parts; ++i)
    location.folders.add(parts[i]);
  return location;
}

juce::File libraryDirectory(Library library, const juce::File& data_directory) {
  return data_directory.getChildFile(libraryName(library));
}

juce::File defaultPatchFile(const juce::File& data_directory) {
  return libraryDirectory(Library::kUser, data_directory).getChildFile("Default")
      .withFileExtension(vital::kPresetExtension);
}

juce::File kindDirectory(Library library, Kind kind, const juce::File& data_directory) {
  return libraryDirectory(library, data_directory).getChildFile(kindFolderName(kind));
}

juce::File namedFolder(const juce::File& folder, const juce::String& name, const juce::String& fallback) {
  if (isPlainName(name) && childNamed(folder, name).isDirectory())
    return childNamed(folder, name);
  const juce::String legal_name = legalName(name, fallback);
  if (legal_name.isEmpty())
    return {};
  const juce::File legal = childNamed(folder, legal_name);
  if (legal.isDirectory())
    return legal;
  const juce::File older = childNamed(folder, olderLegalName(name, fallback));
  return older.isDirectory() ? older : legal;
}

juce::String fileNameIn(const juce::File& folder, const juce::String& name, const juce::String& extension,
                        const juce::String& fallback) {
  if (isPlainName(name) && childNamed(folder, name + extension).existsAsFile())
    return name;
  return legalName(name, fallback);
}

juce::File bankDirectory(Library library, const juce::String& bank, const juce::File& data_directory) {
  return namedFolder(kindDirectory(library, Kind::kPresets, data_directory), bank, kDefaultBankFallback);
}

juce::File packDirectory(Library library, Kind kind, const juce::String& pack, const juce::File& data_directory) {
  return namedFolder(kindDirectory(library, kind, data_directory), pack, "Pack");
}

std::vector<juce::File> bankFolders(Library library, const juce::File& data_directory) {
  std::vector<juce::File> banks;
  for (const auto& folder : contentOf(kindDirectory(library, Kind::kPresets, data_directory), juce::File::findDirectories))
    banks.push_back(folder);
  return banks;
}

std::vector<juce::File> bankFolders(const juce::File& data_directory) {
  std::vector<juce::File> banks;
  for (Library library : libraries()) {
    const auto found = bankFolders(library, data_directory);
    banks.insert(banks.end(), found.begin(), found.end());
  }
  return banks;
}

juce::StringArray bankNames(Library library, const juce::File& data_directory) {
  juce::StringArray names;
  for (const auto& bank : bankFolders(library, data_directory))
    names.add(bank.getFileName());
  return names;
}

std::vector<juce::File> kindFolders(Kind kind, Library library, const juce::File& data_directory) {
  const juce::File folder = kindDirectory(library, kind, data_directory);
  if (folder.isDirectory())
    return { folder };
  return {};
}

std::vector<juce::File> kindFolders(Kind kind, const juce::File& data_directory) {
  std::vector<juce::File> folders;
  for (Library library : libraries()) {
    const auto found = kindFolders(kind, library, data_directory);
    folders.insert(folders.end(), found.begin(), found.end());
  }
  return folders;
}

juce::String legalName(const juce::String& name, const juce::String& fallback) {
  // Only what no system takes in a name goes: '#', ',' or '~' stay, so a
  // folder or preset of that name maps to itself.
  juce::String legal = name.trim().removeCharacters("\\/:*?\"<>|");
  while (legal.contains(".."))
    legal = legal.replace("..", ".");
  legal = legal.trimCharactersAtStart(". ").trimCharactersAtEnd(". ");
  // As Windows takes a name: control characters become spaces and a device
  // name (CON, AUX, NUL, COM1 and the like) gets an underscore, so a bank
  // typed as "Aux" is the folder Aux_. Nothing changes elsewhere.
  legal = atlas::community::systemFileName(legal).trimCharactersAtStart(". ").trimCharactersAtEnd(". ");
  return legal.isNotEmpty() ? legal : fallback;
}

juce::String defaultBankName() {
  const json config = LoadSave::getConfigJson();
  if (config.is_object() && config.count(kDefaultBankConfigKey) && config[kDefaultBankConfigKey].is_string())
    return legalName(juce::String(config[kDefaultBankConfigKey].get<std::string>()), kDefaultBankFallback);
  return kDefaultBankFallback;
}

void setDefaultBankName(const juce::String& name) {
  json config = LoadSave::getConfigJson();
  if (!config.is_object())
    config = json::object();
  config[kDefaultBankConfigKey] = legalName(name, kDefaultBankFallback).toStdString();
  LoadSave::saveJsonToConfig(config);
}

juce::File defaultBankDirectory(const juce::File& data_directory) {
  return bankDirectory(Library::kUser, defaultBankName(), data_directory);
}

juce::File userKindDirectory(Kind kind, const juce::File& data_directory) {
  const juce::File directory = kind == Kind::kPresets ? defaultBankDirectory(data_directory)
                                                      : kindDirectory(Library::kUser, kind, data_directory);
  if (!directory.exists())
    directory.createDirectory();
  return directory;
}

juce::File communityArchiveDirectory(const juce::File& data_directory) {
  return libraryDirectory(Library::kCommunity, data_directory).getChildFile(kCommunityArchives);
}

juce::File communityPreviewDirectory(const juce::File& data_directory) {
  return libraryDirectory(Library::kCommunity, data_directory).getChildFile(kCommunityPreviews);
}

namespace {
  // Whether `path` is `folder` or below it. Windows compares file names
  // without case, so a favourite saved as ...\HAMO Bank\x.atp is the preset
  // in ...\Hamo Bank and must follow that folder when it moves.
  bool isAtOrBelow(const juce::String& path, const juce::String& folder) {
    const juce::String below = folder + juce::File::getSeparatorString();
#if JUCE_WINDOWS
    return path.equalsIgnoreCase(folder) || path.startsWithIgnoreCase(below);
#else
    return path == folder || path.startsWith(below);
#endif
  }
}

juce::String movedPath(const juce::String& path, const std::vector<Move>& moves) {
  const Move* best = nullptr;
  for (const auto& move : moves) {
    const juce::String from = move.from.getFullPathName();
    if (!isAtOrBelow(path, from))
      continue;
    if (best == nullptr || from.length() > best->from.getFullPathName().length())
      best = &move;
  }
  if (best == nullptr)
    return path;
  return best->to.getFullPathName() + path.substring(best->from.getFullPathName().length());
}

int rewriteFavourites(const std::vector<Move>& moves) {
  if (moves.empty())
    return 0;
  const json favourites = LoadSave::getFavoritesJson();
  if (!favourites.is_object())
    return 0;
  json rewritten = json::object();
  int changed = 0;
  for (const auto& entry : favourites.items()) {
    const juce::String key(entry.key());
    const juce::String moved = movedPath(key, moves);
    if (moved != key)
      ++changed;
    rewritten[moved.toStdString()] = entry.value();
  }
  if (changed > 0)
    LoadSave::saveJsonToFavorites(rewritten);
  return changed;
}

juce::File migrationLogFile(const juce::File& data_directory) {
  return data_directory.getChildFile(kMigrationLogName);
}

std::vector<Move> adoptStrayBanks(const juce::File& data_directory) {
  std::vector<Move> moves;
  if (!data_directory.isDirectory())
    return moves;
  juce::StringArray lines, problems;
  moveStrayBanks(data_directory, moves, lines, problems);
  if (!moves.empty()) {
    const int favourites = rewriteFavourites(moves);
    if (favourites > 0)
      lines.add(juce::String(favourites) + (favourites == 1 ? " favourite" : " favourites") + " rewritten");
  }
  appendLog(data_directory, "Banks filed into the library", lines, problems);
  return moves;
}

bool needsMigration() {
  return layoutVersion() < kLayoutVersion;
}

MigrationReport migrate(const juce::File& data_directory) {
  MigrationReport report;
  if (!data_directory.isDirectory()) {
    setLayoutVersion(kLayoutVersion);
    return report;
  }
  const int from_version = layoutVersion();
  std::vector<Move> moves;
  juce::StringArray& lines = report.lines;
  juce::StringArray& problems = report.problems;
  auto move = [&](const juce::File& from, const juce::File& to) {
    const size_t before = moves.size();
    if (mergeMove(from, to, moves, problems) && moves.size() > before)
      lines.add("Moved " + from.getRelativePathFrom(data_directory) + " to " + to.getRelativePathFrom(data_directory));
  };

  // The first layout's loose user presets name the default bank, when they agree.
  const juce::File first_user_presets = libraryDirectory(Library::kUser, data_directory).getChildFile("Presets");
  juce::String default_bank = from_version < 2 && first_user_presets.isDirectory() ? commonAuthor(first_user_presets)
                                                                                   : juce::String();
  if (default_bank.isEmpty())
    default_bank = defaultBankName();
  setDefaultBankName(default_bank);
  report.default_bank = default_bank;

  // Community kept its downloaded archives in Community/Banks, where its banks go now.
  if (from_version < 3) {
    const juce::File old_archives = libraryDirectory(Library::kCommunity, data_directory).getChildFile("Banks");
    if (old_archives.isDirectory())
      move(old_archives, communityArchiveDirectory(data_directory));
  }

  // Banks at the top of the Atlas folder.
  moveStrayBanks(data_directory, moves, lines, problems);

  for (Library library : libraries()) {
    const juce::File root = libraryDirectory(library, data_directory);
    for (const auto& folder : contentOf(root, juce::File::findDirectories)) {
      const juce::String name = folder.getFileName();
      if (isLayoutFolder(library, name))
        continue;
      if (name == "Presets") {
        // The first layout: a library's Presets held its banks, and loose presets.
        if (library == Library::kUser) {
          const juce::File default_patch = folder.getChildFile("Default").withFileExtension(vital::kPresetExtension);
          if (default_patch.existsAsFile())
            move(default_patch, root.getChildFile(default_patch.getFileName()));
        }
        for (const auto& entry : contentOf(folder)) {
          juce::File target;
          if (entry.isDirectory()) {
            if (library == Library::kFactory) {
              if (entry.getFileName() == kAtlasFactoryPresets)
                target = childNamed(bankDirectory(library, kAtlasFactoryBank, data_directory), entry.getFileName());
              else if (entry.getFileName() == kVitalFactoryBank)
                target = bankDirectory(library, kVitalFactoryBank, data_directory);
              else
                target = childNamed(bankDirectory(library, kVitalFactoryBank, data_directory), entry.getFileName());
            }
            else
              target = bankDirectory(library, entry.getFileName(), data_directory);
          }
          else if (isPresetFile(entry)) {
            const juce::String bank = library == Library::kUser ? default_bank
                                    : library == Library::kFactory ? juce::String(kVitalFactoryBank)
                                    : library == Library::kCommunity ? juce::String("Unknown uploader")
                                                                     : juce::String("Imported");
            target = childNamed(bankDirectory(library, bank, data_directory), entry.getFileName());
          }
          else {
            lines.add("Left " + entry.getRelativePathFrom(data_directory) + " where it is");
            continue;
          }
          move(entry, target);
        }
        removeIfEmpty(folder);
      }
      else if (name == "LFOs")
        move(folder, kindDirectory(library, Kind::kLfos, data_directory));
      else if (name == "FX")
        move(folder, kindDirectory(library, Kind::kFx, data_directory));
      else if (name == "Skins")
        removeIfEmpty(folder);   // Vital's skins, which Atlas never used
      else if (hasKindFolders(folder)) {
        // The second layout: a bank folder of kinds. Its presets stay a bank,
        // the rest become packs of its name; Factory's banks and the default
        // User bank held loose files, which go straight into the kind folders.
        const bool flat = library == Library::kFactory || (library == Library::kUser && name == default_bank);
        Dissolved dissolved;
        dissolve(folder, name, library, data_directory, flat, false, false, moves, lines, problems, dissolved);
      }
      else
        lines.add("Left " + folder.getRelativePathFrom(data_directory) + " where it is");
    }
  }

  report.ran = true;
  report.moves = static_cast<int>(moves.size());
  report.favourites = rewriteFavourites(moves);
  if (report.favourites > 0)
    lines.add(juce::String(report.favourites) + (report.favourites == 1 ? " favourite" : " favourites") + " rewritten");
  lines.add("Default bank: " + default_bank);
  appendLog(data_directory, "Library reorganised: each library's Banks, Wavetables, Multisamples, Samples, "
                            "LFO Presets, FX Presets and Impulse Responses",
            lines, problems);
  setLayoutVersion(kLayoutVersion);
  return report;
}

namespace {
  void removeLeftoversInBackground(const juce::File& data_directory);
}

MigrationReport migrateIfNeeded() {
  static std::once_flag once;
  static MigrationReport first_report;
  std::call_once(once, [] {
    if (needsMigration())
      first_report = migrate(LoadSave::getDataDirectory());
    removeLeftoversInBackground(LoadSave::getDataDirectory());
  });
  return first_report.ran ? std::exchange(first_report, MigrationReport()) : MigrationReport();
}

juce::String archiveBankName(juce::ZipFile& zip) {
  juce::String top;
  for (int i = 0; i < zip.getNumEntries(); ++i) {
    bool skip = false;
    const juce::StringArray parts = entryParts(*zip.getEntry(i), skip);
    if (skip)
      continue;
    if (parts.size() < 2)
      return {};
    if (top.isEmpty())
      top = parts[0];
    else if (top != parts[0])
      return {};
  }
  Kind kind;
  if (kindFromFolderName(top, kind))
    return {};
  return top;
}

namespace {
  // A part of an entry's path as the disk takes it. On Windows only what it
  // refuses changes: a character it reserves (a bank made on a Mac may hold
  // ? or Finder's ':') becomes '_', a device name (COM1, NUL) gets one, and
  // trailing dots and spaces go. Elsewhere the part is as it is.
  juce::String diskName(const juce::String& part) {
#if JUCE_WINDOWS
    juce::String name;
    for (const juce::juce_wchar character : part)
      name += juce::String("<>:\"|?*").containsChar(character) ? juce::juce_wchar('_') : character;
    name = atlas::community::systemFileName(name);
    return name.isEmpty() ? juce::String("_") : name;
#else
    return part;
#endif
  }

  // The archive as an import reads it: at most `budget` bytes in all, and
  // nothing once `cancelled` is set. Entries can share one deflate stream,
  // which each would otherwise inflate again, for hours.
  class BoundedInput : public juce::InputStream {
  public:
    BoundedInput(juce::InputStream& source, juce::int64 budget, const std::atomic<bool>* cancelled)
        : source_(source), budget_(budget), cancelled_(cancelled) {}
    juce::int64 getTotalLength() override { return source_.getTotalLength(); }
    bool isExhausted() override { return source_.isExhausted(); }
    juce::int64 getPosition() override { return source_.getPosition(); }
    bool setPosition(juce::int64 position) override { return source_.setPosition(position); }
    int read(void* buffer, int bytes) override {
      if ((cancelled_ != nullptr && cancelled_->load()) || budget_ <= 0)
        return 0;
      const int read = source_.read(buffer, static_cast<int>(std::min<juce::int64>(bytes, budget_)));
      budget_ -= std::max(0, read);
      return read;
    }

  private:
    juce::InputStream& source_;
    juce::int64 budget_;
    const std::atomic<bool>* cancelled_;
  };

  // Where an entry of `parts` unpacks in `staging`; none when a part would
  // leave it ("..").
  juce::File entryDestination(const juce::File& staging, const juce::StringArray& parts) {
    juce::File destination = staging;
    for (const auto& part : parts) {
      if (part == "." || part == "..")
        return {};
      destination = childNamed(destination, diskName(part));
    }
    return destination.isAChildOf(staging) ? destination : juce::File();
  }

  // Unpacks entry `index` to `destination`, never past the size the central
  // directory lists, and checks that size and the CRC-32. The error, or
  // nothing once it is unpacked.
  juce::String unpackEntry(juce::ZipFile& zip, int index, const juce::File& destination,
                           const std::atomic<bool>* cancelled) {
    const juce::ZipFile::ZipEntry& entry = *zip.getEntry(index);
    const juce::String failed = "Could not unpack " + entry.filename;
    std::unique_ptr<juce::InputStream> in(zip.createStreamForEntry(index));
    if (in == nullptr || !destination.getParentDirectory().createDirectory().wasOk() || !destination.deleteFile())
      return failed;
    juce::FileOutputStream out(destination);
    if (!out.openedOk())
      return failed;
    std::vector<char> buffer(1 << 16);
    juce::int64 written = 0;
    juce::uint32 crc = 0;
    for (int read; (read = in->read(buffer.data(), static_cast<int>(buffer.size()))) > 0;) {
      if (cancelled != nullptr && cancelled->load())
        return "Cancelled";
      written += read;
      if (written > entry.uncompressedSize)
        return "The bank file is damaged: " + entry.filename;
      crc = vital::multisample::crc32(buffer.data(), static_cast<size_t>(read), crc);
      if (!out.write(buffer.data(), static_cast<size_t>(read)))
        return failed;
    }
    if (cancelled != nullptr && cancelled->load())
      return "Cancelled";
    out.flush();
    if (!out.getStatus().wasOk())
      return failed;
    if (written != entry.uncompressedSize || crc != entry.crc32)
      return "The bank file is damaged: " + entry.filename;
    return {};
  }
}

ImportResult importBankArchive(const juce::File& archive, Library library, const juce::File& data_directory,
                               const juce::String& fallback_name, const std::atomic<bool>* cancelled) {
  ImportResult result;
  juce::FileInputStream file_input(archive);
  if (!file_input.openedOk()) {
    result.error = "The bank file could not be opened";
    return result;
  }
  // Every byte of the file read about once: the directory, then each entry.
  BoundedInput input(file_input, 2 * file_input.getTotalLength() + (1 << 20), cancelled);
  juce::ZipFile zip(input);
  if (cancelled != nullptr && cancelled->load()) {
    result.error = "Cancelled";
    return result;
  }
  if (zip.getNumEntries() == 0) {
    result.error = "The bank file holds no files";
    return result;
  }
  juce::int64 total = 0;
  for (int i = 0; i < zip.getNumEntries(); ++i)
    total += zip.getEntry(i)->uncompressedSize;
  if (zip.getNumEntries() > kMaxArchiveEntries || total > kMaxArchiveBytes) {
    result.error = "The bank file is too big to import";
    return result;
  }
  const juce::int64 free_bytes = data_directory.getBytesFreeOnVolume();
  if (free_bytes > 0 && total > free_bytes) {
    result.error = "Not enough free space. The bank takes " + juce::File::descriptionOfSizeInBytes(total);
    return result;
  }

  // Where it goes, checked before anything is unpacked: filing never merges
  // through a link, so a bank or pack folder that is or holds one stops it
  // here. The library's own kind folders may be links (Samples on another
  // disk): a bank is filed into them as into any folder.
  const juce::String top = archiveBankName(zip);
  result.name = legalName(top.isNotEmpty() ? top : fallback_name, "Imported bank");
  auto linkIn = [](const juce::File& folder) -> juce::String {
    if (folder.isSymbolicLink())
      return " is a link";
    return folder.isDirectory() && holdsLink(folder) ? " holds a link" : juce::String();
  };
  juce::String linked = linkIn(bankDirectory(library, result.name, data_directory));
  if (linked.isNotEmpty()) {
    result.error = "The bank folder " + result.name + linked;
    return result;
  }
  for (Kind kind : { Kind::kWavetables, Kind::kSamples, Kind::kLfos, Kind::kFx, Kind::kImpulseResponses }) {
    linked = linkIn(packDirectory(library, kind, result.name, data_directory));
    if (linked.isNotEmpty()) {
      result.error = "The " + kindFolderName(kind) + " folder " + result.name + linked;
      return result;
    }
  }

  // Unpacked beside the libraries first, so that filing it is a rename.
  const juce::File staging = data_directory.getChildFile(kImportFolderPrefix + juce::Uuid().toString());
  if (!staging.createDirectory()) {
    result.error = "The folder " + staging.getFullPathName() + " could not be created";
    return result;
  }
  // Removed, or once Atlas closes left for its next start (removeLeftovers),
  // so the host does not wait for it.
  auto discardStaging = [&] {
    if (cancelled != nullptr && cancelled->load())
      leaveForLater(staging, data_directory);
    else
      staging.deleteRecursively();
  };
  // What each unpacked file was, so an exact second copy is skipped.
  std::map<juce::String, std::pair<juce::int64, juce::uint32>> unpacked;
  // Files a later entry replaced, as older builds' imports did; logged.
  juce::StringArray replaced_entries;
  for (int i = 0; i < zip.getNumEntries(); ++i) {
    if (cancelled != nullptr && cancelled->load()) {
      result.error = "Cancelled";
      discardStaging();
      return result;
    }
    bool skip = false;
    juce::StringArray parts = entryParts(*zip.getEntry(i), skip);
    if (skip)
      continue;
    const juce::ZipFile::ZipEntry& entry = *zip.getEntry(i);
    // Unpacked by hand, to check each entry's size and CRC.
    const juce::File destination = entryDestination(staging, parts);
    if (destination == juce::File()) {
      result.error = "The bank file holds an entry outside its folder: " + entry.filename;
      staging.deleteRecursively();
      return result;
    }
    // Left out: filing the bank would follow it. Older builds stored a
    // linked file as a link.
    if (entry.isSymbolicLink) {
      ++result.skipped_links;
      continue;
    }
    // Two entries the disk takes as one file (the same name twice, "A.wav"
    // and "a.wav", or on Windows "Kick?" and "Kick*"): the same file again
    // is skipped, and a different one replaces the first, as imports always
    // did. Older exports of a folder could store two files at one path.
    if (destination.isSymbolicLink() || destination.isDirectory()) {
      result.error = "The bank file holds a file and a folder at one path: " + entry.filename;
      discardStaging();
      return result;
    }
    if (destination.exists()) {
      const auto first = unpacked.find(destination.getFullPathName());
      if (first != unpacked.end() && first->second == std::make_pair(entry.uncompressedSize, entry.crc32))
        continue;
      destination.deleteFile();
      replaced_entries.add(entry.filename);
      --result.files;
    }
    const juce::String unpack_error = unpackEntry(zip, i, destination, cancelled);
    if (unpack_error.isNotEmpty()) {
      result.error = unpack_error;
      discardStaging();
      return result;
    }
    destination.setLastModificationTime(entry.fileTime);
    unpacked[destination.getFullPathName()] = { entry.uncompressedSize, entry.crc32 };
    ++result.files;
  }
  if (result.files == 0) {
    result.error = "The bank file holds no files";
    discardStaging();
    return result;
  }
  for (const auto& name : replaced_entries) {
    childNamed(data_directory, "errors.txt")
        .appendText("Importing " + archive.getFileName() + ": a later file at " + name + " replaced the first\n");
  }

  const juce::File root = top.isNotEmpty() ? childNamed(staging, diskName(top)) : staging;
  std::vector<Move> moves;
  juce::StringArray lines, problems;
  Dissolved dissolved;
  if (hasKindFolders(root))
    dissolve(root, result.name, library, data_directory, false, true, true, moves, lines, problems, dissolved);
  else {
    // A folder of presets with no Presets folder: the whole of it is the bank.
    mergeMove(root, bankDirectory(library, result.name, data_directory), moves, problems, true, &dissolved.replaced);
    dissolved.presets = true;
  }
  discardStaging();
  result.replaced = dissolved.replaced;
  // In the order a library lists its folders.
  for (Kind kind : kinds()) {
    if (dissolved.packs.contains(kindFolderName(kind)))
      result.packs.add(kindFolderName(kind));
  }
  if (dissolved.presets)
    result.bank = bankDirectory(library, result.name, data_directory);
  // Said without the hidden folder it was unpacked into.
  if (!problems.isEmpty())
    result.error = problems[0].replace(staging.getFullPathName() + juce::File::getSeparatorString(), {});
  return result;
}

juce::File archiveBankDirectory(const juce::File& archive, Library library, const juce::File& data_directory,
                                const juce::String& fallback_name) {
  juce::FileInputStream input(archive);
  if (!input.openedOk())
    return {};
  juce::ZipFile zip(input);
  if (zip.getNumEntries() == 0)
    return {};
  const juce::String top = archiveBankName(zip);
  return bankDirectory(library, legalName(top.isNotEmpty() ? top : fallback_name, "Imported bank"), data_directory);
}

namespace {
  // The instruments the presets of a bank play, as folders (or single files)
  // in a library's Multisamples.
  std::vector<juce::File> instrumentsOfBank(const std::vector<juce::File>& presets, const juce::File& library_directory,
                                            const juce::File& data_directory) {
    std::vector<juce::File> found;
    std::set<juce::String> seen;
    for (const auto& preset : presets) {
      if (vital::multisample::container::isContainer(preset))
        continue;   // it carries its instruments
      std::string text;
      if (!vital::multisample::container::readPresetText(preset, text) || text.find("_multisample\"") == std::string::npos)
        continue;
      json data;
      try {
        data = LoadSave::parseJsonText(text);
      }
      catch (const json::exception&) {
        continue;
      }
      if (data.is_discarded() || !data.is_object() || !data.count("settings") || !data["settings"].is_object())
        continue;
      for (const auto& item : data["settings"].items()) {
        const std::string& key = item.key();
        if (key.size() < 12 || key.compare(key.size() - 12, 12, "_multisample") != 0 || !item.value().is_object())
          continue;
        const auto spec = vital::multisample::InstrumentSpec::fromJson(item.value());
        juce::File entry;
        if (!spec.library_instrument.empty())
          entry = fileBelow(instrumentsDirectory(library_directory), juce::String(spec.library_instrument));
        if (!entry.existsAsFile())
          entry = findInstrumentAnywhere(spec.hash, data_directory);
        if (!entry.existsAsFile())
          continue;
        juce::File instrument = instrumentFolderOf(entry, data_directory);
        if (instrument == juce::File())
          instrument = entry;
        if (seen.insert(instrument.getFullPathName()).second)
          found.push_back(instrument);
      }
    }
    return found;
  }
}

namespace {
  // Every file Atlas loads, by name: its own kinds, the audio formats JUCE
  // reads here and instrument files (SFZ with its headers, DecentSampler,
  // SF2, the manifest).
  const juce::StringArray& loadablePatterns() {
    static const juce::StringArray patterns = [] {
      juce::AudioFormatManager formats;
      formats.registerBasicFormats();
      juce::StringArray list;
      list.addTokens(juce::String(vital::kPresetExtensionsList) + ";*." + vital::kWavetableExtension + ";*." +
                         vital::kLegacyWavetableExtension + ";" + vital::kSampleExtensionsList + ";" +
                         vital::kLfoExtensionsList + ";*." + vital::kFxExtension + ";*." + vital::kFxBusExtension +
                         ";" + formats.getWildcardForAllFormats() + ";*.sfz;*.sfzh;*.dspreset;*.sf2;" +
                         kInstrumentManifestName,
                     ";", "");
      list.trim();
      list.removeEmptyStrings();
      list.removeDuplicates(true);
      return list;
    }();
    return patterns;
  }

  // A file the zip writer opens only when it writes its entry, so one file is
  // open at a time, and that fails once `cancelled` is set, which stops the
  // writer.
  class StoppableFileInput : public juce::InputStream {
  public:
    StoppableFileInput(const juce::File& file, const std::atomic<bool>* cancelled)
        : file_(file), cancelled_(cancelled) {}
    juce::int64 getTotalLength() override { return file_.getSize(); }
    // Not exhausted when stopped or unreadable, so read fails and the writer stops.
    bool isExhausted() override { return !stopped() && open() && stream_->isExhausted(); }
    juce::int64 getPosition() override { return stream_ != nullptr ? stream_->getPosition() : 0; }
    bool setPosition(juce::int64 position) override { return open() && stream_->setPosition(position); }
    int read(void* buffer, int bytes) override {
      if (stopped() || !open())
        return -1;
      return stream_->read(buffer, bytes);
    }

  private:
    bool stopped() const { return cancelled_ != nullptr && cancelled_->load(); }
    bool open() {
      if (stream_ == nullptr)
        stream_ = std::make_unique<juce::FileInputStream>(file_);
      return stream_->openedOk();
    }

    juce::File file_;
    const std::atomic<bool>* cancelled_;
    std::unique_ptr<juce::FileInputStream> stream_;
  };
}

ArchiveResult writeBankArchive(const juce::File& source, const juce::File& destination,
                               const std::atomic<bool>* cancelled, bool sharing) {
  ArchiveResult result;
  if (!source.isDirectory()) {
    result.error = "The selected source is not a folder.";
    result.spoken = "Unable to export bank";
    return result;
  }
  const juce::String bank_name = legalName(destination.getFileNameWithoutExtension(), "Atlas Bank");
  const juce::File data_directory = LoadSave::getDataDirectory();
  const Location location = locate(source, data_directory);
  // A link goes as the file it leads to (addFile would store the link, which
  // no import takes). In the User library the links are the user's own, so
  // an export follows them to files Atlas loads wherever those are; a link
  // to anything else, private files included, stays out. Elsewhere, for
  // instruments outside User and for a share, only a link to a file in a
  // library's kind folder is followed, so a bank someone else made, or one
  // uploaded, never carries a file from outside the Atlas folder. Every link
  // left out is counted.
  if (sharing && !location.in_library) {
    result.error = "Only a bank in the Atlas folder can be shared.";
    result.spoken = "Unable to share bank";
    return result;
  }
  const bool own_links = !sharing && location.in_kind && location.library == Library::kUser;
  const juce::String atlas_files = vital::kPresetExtensionsList + ";*." + vital::kWavetableExtension +
                                   ";*." + vital::kLegacyWavetableExtension + ";" + vital::kSampleExtensionsList +
                                   ";" + vital::kLfoExtensionsList + ";*." + vital::kFxExtension +
                                   ";*." + vital::kFxBusExtension;
  const juce::StringArray& loadable = loadablePatterns();
  auto isAtlasFile = [&loadable](const juce::File& file) {
    for (const auto& pattern : loadable) {
      if (file.getFileName().matchesWildcard(pattern, true))
        return true;
    }
    return false;
  };
  const juce::File real_data_directory = realPath(data_directory);
  juce::ZipFile::Builder zip;
  juce::int64 total_bytes = 0;
  // Cancelled, or past what a bank holds: nothing more is listed.
  auto stopped = [&] {
    return (cancelled != nullptr && cancelled->load()) || total_bytes > kMaxArchiveBytes ||
           result.added > kMaxArchiveEntries;
  };
  std::vector<juce::File> presets;
  // Every path stored, as an import compares them (case folded), so an
  // archive never names one file twice: a second file at a taken path is
  // numbered.
  std::set<juce::String> stored_paths;
  auto freePath = [&stored_paths](const juce::String& path) {
    juce::String free = path;
    const int slash = path.lastIndexOfChar('/');
    const int dot = path.lastIndexOfChar('.');
    const bool has_extension = dot > slash + 1;
    for (int number = 2; !stored_paths.insert(free.toLowerCase()).second; ++number) {
      free = has_extension ? path.substring(0, dot) + " " + juce::String(number) + path.substring(dot)
                           : path + " " + juce::String(number);
    }
    return free;
  };
  auto add = [&](const juce::File& file, const juce::String& stored_path, bool follow) {
    juce::File content = file;
    if (file.isSymbolicLink()) {
      content = follow ? realPath(file) : linkedFileIn(file, data_directory, real_data_directory);
      if (content == juce::File() || !isRegularFile(content) || (follow && !isAtlasFile(content))) {
        ++result.left_out;
        return;
      }
    }
    if (stored_path.startsWith(archiveFolderName(Kind::kPresets) + "/") && isPresetFile(content))
      presets.push_back(content);
    // A preset goes without the paths on this computer it may name, read as
    // a load reads it, whatever its size. One that is not plain JSON (a
    // container) goes as it is; a damaged one too, except in a share, which
    // leaves it out.
    if (file.hasFileExtension(juce::String(".") + vital::kPresetExtension) &&
        stored_path.startsWith(archiveFolderName(Kind::kPresets) + "/") &&
        !vital::multisample::container::isContainer(content)) {
      // Out of memory, or anything else a preset this large throws, leaves
      // it out of the archive.
      std::string text;
      bool stripped = false;
      try {
        std::string preset_text;
        json data;
        if (vital::multisample::container::readPresetText(content, preset_text))
          data = LoadSave::parseJsonText(preset_text);
        preset_text = {};
        if (!data.is_object() && sharing) {
          ++result.left_out;
          return;
        }
        if (data.is_object() && LoadSave::stripPrivatePaths(data)) {
          text = LoadSave::dumpState(data);
          stripped = true;
        }
      }
      catch (const std::exception&) {
        ++result.left_out;
        return;
      }
      if (stripped) {
        zip.addEntry(new juce::MemoryInputStream(text.data(), text.size(), true), 6,
                     bank_name + "/" + freePath(stored_path), content.getLastModificationTime());
        total_bytes += static_cast<juce::int64>(text.size());
        ++result.added;
        return;
      }
    }
    zip.addEntry(new StoppableFileInput(content, cancelled), compressionFor(content),
                 bank_name + "/" + freePath(stored_path), content.getLastModificationTime());
    total_bytes += content.getSize();
    ++result.added;
  };
  // Every file in `folder`, stored under `prefix` at its path below it.
  // With `follow`, folder links are walked too, each real folder once and
  // never deeper than any bank goes, and below a link only Atlas files are
  // taken.
  LoadSave::FolderWalker walker;
  // The walk ended by its limit on entries, not by Cancel or size.
  bool too_many_files = false;
  auto addFolder = [&](const juce::File& folder, const juce::String& prefix, bool follow) {
    LoadSave::FolderWalker::Options options;
    options.follow_links = follow;
    options.stop = stopped;
    options.order = naturalPathLess;
    options.skip = [](const juce::File& child) { return isHiddenName(child.getFileName()); };
    options.on_skipped_link = [&](const juce::File&) { ++result.left_out; };
    options.on_skipped_folder = [&](const juce::File&) { ++result.left_out; };
    const bool whole = walker.walk(folder, options, [&](const juce::File& file, bool below_link) {
      if (below_link && !isAtlasFile(file)) {
        ++result.left_out;
        return;
      }
      add(file, prefix + "/" + file.getRelativePathFrom(folder).replaceCharacter('\\', '/'), follow);
    });
    too_many_files = too_many_files || (!whole && !stopped());
  };

  if (location.in_kind && location.kind == Kind::kPresets && location.bank.isNotEmpty() && location.folders.isEmpty()) {
    // A bank: its presets, the packs of its name and the instruments its presets play.
    addFolder(source, archiveFolderName(Kind::kPresets), own_links);
    for (Kind kind : { Kind::kWavetables, Kind::kSamples, Kind::kLfos, Kind::kFx, Kind::kImpulseResponses }) {
      const juce::File pack = childNamed(kindDirectory(location.library, kind, data_directory), location.bank);
      if (pack.isDirectory())
        addFolder(pack, archiveFolderName(kind), own_links);
    }
    const juce::File library_directory = libraryDirectory(location.library, data_directory);
    std::sort(presets.begin(), presets.end(), naturalPathLess);
    // Two instruments of one name from two libraries go in two folders.
    std::set<juce::String> instrument_names;
    for (const auto& instrument : instrumentsOfBank(presets, library_directory, data_directory)) {
      // An instrument found in Third Party or Community keeps their rule.
      const Location placed = locate(instrument, data_directory);
      const bool follow = own_links && placed.in_library && placed.library == Library::kUser;
      const juce::String prefix = archiveFolderName(Kind::kMultisamples);
      if (instrument.isDirectory()) {
        juce::String name = instrument.getFileName();
        for (int number = 2; !instrument_names.insert(name.toLowerCase()).second; ++number)
          name = instrument.getFileName() + " " + juce::String(number);
        addFolder(instrument, prefix + "/" + name, follow);
      }
      else
        add(instrument, prefix + "/" + instrument.getFileName(), follow);
    }
  }
  else if (location.in_kind && location.kind != Kind::kPresets && location.pack.isNotEmpty() &&
           location.folders.isEmpty()) {
    // A pack: its files, under its kind.
    addFolder(source, archiveFolderName(location.kind), own_links);
  }
  else {
    // Any other folder: its Atlas files sorted into kinds by extension, below
    // the kind folder on their path when there is one.
    juce::Array<juce::File> files;
    source.findChildFiles(files, juce::File::findFiles | juce::File::ignoreHiddenFiles, true, atlas_files,
                          juce::File::FollowSymlinks::no);
    std::sort(files.begin(), files.end(), naturalPathLess);
    for (const auto& file : files) {
      const juce::StringArray parts = pathParts(file, source);
      auto indexOfKind = [&parts](Kind kind) {
        const int library_index = parts.indexOf(kindFolderName(kind));
        return library_index >= 0 ? library_index : parts.indexOf(archiveFolderName(kind));
      };
      Kind kind;
      if (isPresetFile(file))
        kind = Kind::kPresets;
      else if (file.hasFileExtension(vital::kWavetableExtension) || file.hasFileExtension(vital::kLegacyWavetableExtension))
        kind = Kind::kWavetables;
      else if (file.hasFileExtension(vital::kLfoExtension) || file.hasFileExtension(vital::kLegacyLfoExtension))
        kind = Kind::kLfos;
      else if (file.hasFileExtension(vital::kFxExtension) || file.hasFileExtension(vital::kFxBusExtension))
        kind = Kind::kFx;
      else if (indexOfKind(Kind::kWavetables) >= 0)
        kind = Kind::kWavetables;
      else if (indexOfKind(Kind::kImpulseResponses) >= 0)
        kind = Kind::kImpulseResponses;
      else
        kind = Kind::kSamples;
      const int kind_index = indexOfKind(kind);
      juce::StringArray stored;
      for (int i = kind_index >= 0 ? kind_index + 1 : 0; i < parts.size(); ++i)
        stored.add(parts[i]);
      add(file, archiveFolderName(kind) + "/" + stored.joinIntoString("/"), own_links);
    }
  }

  if (cancelled != nullptr && cancelled->load()) {
    result.error = "Cancelled";
    result.spoken = "Export cancelled";
    return result;
  }
  if (too_many_files) {
    result.error = "The bank holds more files than Atlas lists.";
    result.spoken = "Bank too large to export";
    return result;
  }

  if (result.added == 0) {
    result.error = "No Atlas presets, tables, samples, LFOs, FX presets or instruments were found.";
    result.spoken = "No bank content found";
    return result;
  }
  if (result.added > kMaxArchiveEntries) {
    result.error = "The bank holds more than the " + juce::String(kMaxArchiveEntries) + " files a bank file can.";
    result.spoken = "Bank too large to export";
    return result;
  }
  if (total_bytes > kMaxArchiveBytes) {
    result.error = "The bank is " + juce::File::descriptionOfSizeInBytes(total_bytes) +
                   ", more than the 4 GB a bank can hold.";
    result.spoken = "Bank too large to export";
    return result;
  }

  // FileOutputStream appends to a file that is there already, which made a
  // broken archive of an export over an older one.
  juce::TemporaryFile temporary(destination);
  bool written = false;
  {
    juce::FileOutputStream output(temporary.getFile());
    written = output.openedOk() && zip.writeToStream(output, nullptr);
    output.flush();
    written = written && !output.getStatus().failed();
  }
  // The temporary file goes with `temporary`.
  if (cancelled != nullptr && cancelled->load()) {
    result.error = "Cancelled";
    result.spoken = "Export cancelled";
    return result;
  }
  if (!written || !temporary.overwriteTargetFileWithTemporary()) {
    result.error = "The bank file could not be written.";
    result.spoken = "Unable to export bank";
  }
  return result;
}

// ---- Multisample instruments ----

juce::File instrumentsDirectory(const juce::File& library_directory) {
  return library_directory.getChildFile(kindFolderName(Kind::kMultisamples));
}

InstrumentManifest readInstrumentManifest(const juce::File& folder) {
  InstrumentManifest manifest;
  const juce::File file = folder.getChildFile(kInstrumentManifestName);
  if (!file.existsAsFile())
    return manifest;
  // value() throws when a field has another type: a manifest from someone
  // else's bank must not end the host.
  try {
    const json data = LoadSave::readJsonFile(file, LoadSave::kMaxSettingsFileBytes);
    if (data.is_discarded() || !data.is_object())
      return manifest;
    manifest.hash = juce::String(data.value("hash", std::string()));
    manifest.entry = juce::String(data.value("entry", std::string()));
    manifest.format = juce::String(data.value("format", std::string()));
    manifest.name = juce::String(data.value("name", std::string()));
    if (data.count("files") && data["files"].is_array()) {
      for (const auto& item : data["files"]) {
        if (!item.is_object() || !item.count("path") || !item["path"].is_string())
          continue;
        InstrumentManifest::File info;
        info.relative = item["path"].get<std::string>();
        info.size = item.value("size", static_cast<juce::int64>(0));
        info.crc = item.value("crc", static_cast<juce::uint32>(0));
        info.text = item.value("text", isInstrumentText(info.relative));
        manifest.files.push_back(info);
      }
    }
    if (data.count("path_overrides") && data["path_overrides"].is_object()) {
      for (const auto& entry : data["path_overrides"].items()) {
        if (entry.value().is_string())
          manifest.path_overrides[entry.key()] = entry.value().get<std::string>();
      }
    }
    manifest.confined = data.value("confined", false);
  }
  catch (const json::exception&) {
    return InstrumentManifest();
  }
  manifest.valid = manifest.hash.isNotEmpty() && manifest.entry.isNotEmpty();
  return manifest;
}

bool writeInstrumentManifest(const juce::File& folder, const InstrumentManifest& manifest) {
  json data;
  data["hash"] = manifest.hash.toStdString();
  data["entry"] = manifest.entry.toStdString();
  data["format"] = manifest.format.toStdString();
  data["name"] = manifest.name.toStdString();
  json files = json::array();
  for (const auto& info : manifest.files)
    files.push_back({ { "path", info.relative }, { "size", info.size }, { "crc", info.crc }, { "text", info.text } });
  data["files"] = files;
  json overrides = json::object();
  for (const auto& entry : manifest.path_overrides)
    overrides[entry.first] = entry.second;
  data["path_overrides"] = overrides;
  if (manifest.confined)
    data["confined"] = true;
  return folder.getChildFile(kInstrumentManifestName).replaceWithText(juce::String(data.dump(2)));
}

juce::File instrumentFolderOf(const juce::File& file, const juce::File& data_directory) {
  const Location location = locate(file, data_directory);
  if (!location.in_kind || location.kind != Kind::kMultisamples || location.pack.isEmpty())
    return {};
  return childNamed(kindDirectory(location.library, Kind::kMultisamples, data_directory), location.pack);
}

juce::File findInstrumentByHash(const std::string& hash, const juce::File& library_directory) {
  if (hash.empty())
    return {};
  for (const auto& folder : contentOf(instrumentsDirectory(library_directory), juce::File::findDirectories)) {
    const auto manifest = readInstrumentManifest(folder);
    if (manifest.valid && manifest.hash == juce::String(hash)) {
      const juce::File entry = fileBelow(folder, manifest.entry);
      if (entry.existsAsFile())
        return entry;
    }
  }
  return {};
}

juce::File findInstrumentAnywhere(const std::string& hash, const juce::File& data_directory) {
  if (hash.empty())
    return {};
  for (Library library : libraries()) {
    const juce::File found = findInstrumentByHash(hash, libraryDirectory(library, data_directory));
    if (found != juce::File())
      return found;
  }
  return {};
}

juce::String libraryInstrumentPath(const juce::File& entry, const juce::File& library_directory) {
  return entry.getRelativePathFrom(instrumentsDirectory(library_directory)).replaceCharacter('\\', '/');
}

juce::File placeInstrument(const juce::File& library_directory, const juce::String& name, const std::string& hash,
                           const std::string& entry, const std::string& format,
                           const std::vector<vital::multisample::FileInfo>& files,
                           const std::map<std::string, std::string>& path_overrides, bool confined,
                           const std::function<bool()>& cancelled, juce::String& error) {
  if (hash.empty() || entry.empty() || files.empty()) {
    error = "The instrument has no files to keep.";
    return {};
  }
  const juce::File instruments = instrumentsDirectory(library_directory);

  // Already in the library's Multisamples: referred to where it is. A folder
  // Atlas placed it in has its manifest brought up to date (an edited SFZ).
  bool in_place = true;
  juce::File entry_file;
  for (const auto& info : files) {
    in_place = in_place && info.file.isAChildOf(instruments);
    if (info.relative == entry)
      entry_file = info.file;
  }
  if (in_place && entry_file.existsAsFile()) {
    const juce::File folder = instrumentFolderOf(entry_file, library_directory.getParentDirectory());
    const auto manifest = folder != juce::File() ? readInstrumentManifest(folder) : InstrumentManifest();
    if (manifest.valid && fileBelow(folder, manifest.entry) == entry_file && manifest.hash != juce::String(hash)) {
      std::vector<vital::multisample::FileInfo> relative_to_folder = files;
      for (auto& info : relative_to_folder)
        info.relative = info.file.getRelativePathFrom(folder).replaceCharacter('\\', '/').toStdString();
      writeInstrumentManifest(folder, manifestFor(manifest.name, hash, manifest.entry.toStdString(), format,
                                                  relative_to_folder, manifest.path_overrides,
                                                  manifest.confined || confined));
    }
    return entry_file;
  }

  // Placed before.
  const juce::File existing = findInstrumentByHash(hash, library_directory);
  if (existing != juce::File())
    return existing;

  const juce::File folder = freeInstrumentFolder(instruments, name);
  const juce::File placed_entry = fileBelow(folder, juce::String(entry));
  if (placed_entry == juce::File()) {
    error = "The instrument has unsafe paths.";
    return {};
  }
  const juce::File partial = placingFolder(folder);
  partial.deleteRecursively();
  std::string place_error;
  if (!vital::multisample::container::placeFiles(files, partial, -1, cancelled, place_error)) {
    error = juce::String(place_error);
    partial.deleteRecursively();
    return {};
  }
  if (!completeInstrumentFolder(partial, folder, manifestFor(name, hash, entry, format, files, path_overrides, confined),
                                error))
    return {};
  return placed_entry;
}

bool adoptContainerPreset(const juce::File& preset, const juce::File& data_directory, juce::String& error) {
  namespace ms = vital::multisample;
  if (!ms::container::isContainer(preset))
    return false;
  const Location location = locate(preset, data_directory);
  if (!location.in_kind || location.kind != Kind::kPresets || location.bank.isEmpty()) {
    error = "The preset is not in a bank.";
    return false;
  }
  const juce::File library_directory = libraryDirectory(location.library, data_directory);
  std::string text;
  if (!ms::container::readPresetText(preset, text)) {
    error = "The preset could not be read.";
    return false;
  }
  json data;
  try {
    data = LoadSave::parseJsonText(text);
  }
  catch (const json::exception&) {
    data = json();
  }
  catch (const std::bad_alloc&) {
    // Too large for the memory left, which on Windows fails rather than swaps.
    data = json();
  }
  if (data.is_discarded() || !data.is_object() || !data.count("settings") || !data["settings"].is_object()) {
    error = "The preset is not valid.";
    return false;
  }
  json& settings = data["settings"];
  for (auto& item : settings.items()) {
    const std::string& key = item.key();
    json& value = item.value();
    if (key.size() < 12 || key.compare(key.size() - 12, 12, "_multisample") != 0 || !value.is_object())
      continue;
    ms::InstrumentSpec spec = ms::InstrumentSpec::fromJson(value);
    if (spec.hash.empty() || spec.files.empty() || spec.entry.empty())
      continue;
    juce::File entry = findInstrumentByHash(spec.hash, library_directory);
    if (entry == juce::File()) {
      const juce::File folder = freeInstrumentFolder(instrumentsDirectory(library_directory), juce::String(spec.name));
      entry = fileBelow(folder, juce::String(spec.entry));
      if (entry == juce::File()) {
        error = "The instrument has unsafe paths.";
        return false;
      }
      const juce::File partial = placingFolder(folder);
      std::string extract_error;
      if (!ms::container::extractTo(preset, spec.hash, spec.files, partial, {}, extract_error)) {
        error = juce::String(extract_error);
        return false;
      }
      std::vector<ms::FileInfo> files = spec.files;
      for (auto& info : files)
        info.text = isInstrumentText(info.relative);
      if (!completeInstrumentFolder(partial, folder,
                                    // It came inside a preset: someone else's.
                                    manifestFor(juce::String(spec.name), spec.hash, spec.entry, spec.format, files,
                                                spec.path_overrides, true),
                                    error))
        return false;
    }
    spec.library_instrument = libraryInstrumentPath(entry, library_directory).toStdString();
    spec.path = entry.getFullPathName().toStdString();
    spec.files.clear();
    spec.path_overrides.clear();
    value = spec.toJson(false);
  }
  // Plain JSON takes the container's place.
  juce::TemporaryFile temporary(preset);
  if (!temporary.getFile().replaceWithText(juce::String(LoadSave::dumpState(data))) ||
      !temporary.overwriteTargetFileWithTemporary()) {
    error = "Could not rewrite " + preset.getFullPathName();
    return false;
  }
  return true;
}

// ---- The Atlas folder's location ----

namespace {
  constexpr const char* kDataDirectoryConfigKey = "data_directory";
  constexpr const char* kPreviousLocationsConfigKey = "previous_data_directories";
  constexpr int kMaxPreviousLocations = 8;
  // The editor's preset index, kept in the Atlas folder with full paths.
  constexpr const char* kPresetIndexName = "AtlasPresetIndex.db";
  // The copy, the pass that checks it, and two more for a library that
  // changed meanwhile.
  constexpr int kMaxCopyPasses = 4;

  // Whether a folder holds nothing anyone put there: no folders, and only hidden files.
  bool isEmptyFolder(const juce::File& folder) {
    juce::Array<juce::File> children;
    folder.findChildFiles(children, juce::File::findFilesAndDirectories, false);
    for (const auto& child : children) {
      if (child.isDirectory() || !(child.isHidden() || isHiddenName(child.getFileName())))
        return false;
    }
    return true;
  }

  // Rewrites every path in a JSON value that `moves` carried elsewhere.
  bool followMoves(json& value, const std::vector<Move>& moves) {
    bool changed = false;
    if (value.is_string()) {
      const juce::String path(value.get<std::string>());
      const juce::String moved = movedPath(path, moves);
      if (moved != path) {
        value = moved.toStdString();
        changed = true;
      }
    }
    else if (value.is_array() || value.is_object()) {
      for (auto& item : value)
        changed = followMoves(item, moves) || changed;
    }
    return changed;
  }

  juce::StringArray previousLocations(const json& config) {
    juce::StringArray locations;
    if (config.is_object() && config.count(kPreviousLocationsConfigKey) && config[kPreviousLocationsConfigKey].is_array()) {
      for (const auto& entry : config[kPreviousLocationsConfigKey]) {
        if (entry.is_string())
          locations.add(juce::String(entry.get<std::string>()));
      }
    }
    return locations;
  }

  // The preset index went with the folder; its paths still name the old one.
  void rebasePresetIndex(const juce::File& from, const juce::File& to) {
    const juce::File index = to.getChildFile(kPresetIndexName);
    if (!index.existsAsFile())
      return;
    try {
      json data = LoadSave::readJsonFile(index, LoadSave::kMaxContentFileBytes);
      if (!data.is_discarded() && followMoves(data, { { from, to } }))
        index.replaceWithText(juce::String(data.dump(2)));
    }
    catch (const json::exception&) {
      index.deleteFile();   // the next scan writes it again
    }
  }

  enum class CopyEnd { kDone, kCancelled, kFailed };

  // What `link` leads to when a copy can stand in for it: a file, or a
  // folder with no link below it, in the library being moved (`real_from` is
  // its real path). None otherwise.
  juce::File copyableTarget(const juce::File& link, const juce::File& real_from) {
    const juce::File real = realPath(link);
    if (real == juce::File() || !real.isAChildOf(real_from))
      return {};
    return isRegularFile(real) || (real.isDirectory() && !holdsLink(real)) ? real : juce::File();
  }

  // Copies what `link` leads to into `target`, when copyableTarget allows.
  bool copyLinkedContent(const juce::File& link, const juce::File& real_from, const juce::File& target) {
    const juce::File real = copyableTarget(link, real_from);
    if (real == juce::File())
      return false;
    if (isRegularFile(real))
      return real.copyFileTo(target);
    if (!target.createDirectory())
      return false;
    for (const auto& entry : juce::RangedDirectoryIterator(real, true, "*", juce::File::findFiles,
                                                           juce::File::FollowSymlinks::no)) {
      const juce::File copy = childNamed(target, entry.getFile().getRelativePathFrom(real));
      if (!copy.getParentDirectory().createDirectory() || !entry.getFile().copyFileTo(copy))
        return false;
    }
    return true;
  }

  // Makes `link` in staging as `source_link` is in the library; true once it
  // is a link. False when the source's target can't be read, so the caller
  // copies what it leads to or stops. On Windows its kind comes from the
  // source, since its target may not be copied yet; a folder link the source
  // calls relative names where that target will be (`final_link` is the
  // link's path once staging is the library), as a junction must; and an
  // absolute link must lead where the source does.
  bool makeLinkLike(const juce::File& source_link, const juce::File& link, const juce::File& final_link) {
    if (!link.getParentDirectory().createDirectory())
      return false;
#if JUCE_WINDOWS
    juce::String target;
    bool relative = false;
    if (!juce::juce_readWindowsLink(source_link, target, relative))
      return false;
    const bool folder = source_link.isDirectory();
    if (folder && relative)
      target = final_link.getParentDirectory().getChildFile(target).getFullPathName();
    if (!juce::juce_createWindowsLink(link, target, folder) || !link.isSymbolicLink())
      return false;
    const juce::File reached = realPath(source_link);
    if (!relative && reached != juce::File() && realPath(link) != reached) {
      link.deleteFile();
      return false;
    }
    return true;
#else
    juce::ignoreUnused(final_link);
    const juce::String native = source_link.getNativeLinkedTarget();
    return native.isNotEmpty() && juce::File::createSymbolicLink(link, native, false) && link.isSymbolicLink();
#endif
  }

  // Copies `source` to `target`. A large file goes a megabyte at a time and
  // stops (false) once `cancelled` says so, keeping its date; a small one is
  // copied whole, with what the system copies along.
  bool copyFileStoppably(const juce::File& source, const juce::File& target, const std::function<bool()>& cancelled) {
    constexpr juce::int64 kWholeCopyBytes = 8 << 20;
    if (source.getSize() < kWholeCopyBytes)
      return source.copyFileTo(target);
    juce::FileInputStream input(source);
    if (!input.openedOk() || !target.deleteFile())
      return false;
    {
      juce::FileOutputStream output(target);
      if (!output.openedOk())
        return false;
      std::vector<char> buffer(1 << 20);
      for (int read; (read = input.read(buffer.data(), static_cast<int>(buffer.size()))) > 0;) {
        if ((cancelled && cancelled()) || !output.write(buffer.data(), static_cast<size_t>(read)))
          return false;
      }
      output.flush();
      if (output.getStatus().failed())
        return false;
    }
    return target.setLastModificationTime(source.getLastModificationTime());
  }

  // Copies everything in `from` into `staging`, then lists `from` again and
  // checks each file against what was copied: one that changed or appeared
  // meanwhile is copied again and one that went is removed, until a pass finds
  // nothing to do. Sizes are compared, and a file is known to be the one that
  // was copied by its size and date in `from`, since volumes keep dates at
  // different resolutions.
  // A copied file is known by its size and date in the library.
  struct Stamp {
    juce::int64 size = 0;
    juce::int64 modified = 0;
    Stamp() = default;
    explicit Stamp(const juce::File& file)
        : size(file.getSize()), modified(file.getLastModificationTime().toMilliseconds()) {}
    bool operator==(const Stamp& other) const { return size == other.size && modified == other.modified; }
  };
  using CopiedFiles = std::map<juce::String, Stamp>;

  CopyEnd copyLibrary(const juce::File& from, const juce::File& staging, const juce::File& to,
                      const std::function<bool()>& cancelled, const std::function<void(double)>& progress,
                      CopiedFiles& copied, juce::String& error) {
    if (!staging.createDirectory()) {
      error = "Could not write to " + staging.getParentDirectory().getFullPathName();
      return CopyEnd::kFailed;
    }
    const juce::File real_from = realPath(from);
    for (int pass = 0; pass < kMaxCopyPasses; ++pass) {
      juce::Array<juce::File> entries;
      // A link is copied as a link, as a rename on one disk keeps it: never
      // what it points at, which may be anywhere.
      from.findChildFiles(entries, juce::File::findFilesAndDirectories, true, "*", juce::File::FollowSymlinks::no);
      juce::int64 total = 0;
      if (pass == 0) {
        for (const auto& entry : entries) {
          if (!entry.isSymbolicLink() && !entry.isDirectory())
            total += entry.getSize();
        }
        const juce::int64 free_bytes = staging.getBytesFreeOnVolume();
        if (free_bytes > 0 && total > free_bytes) {
          error = "Not enough free space. The library takes " + juce::File::descriptionOfSizeInBytes(total) +
                  " and that disk has " + juce::File::descriptionOfSizeInBytes(free_bytes) + " free";
          return CopyEnd::kFailed;
        }
        // Links first: each is made again as a link (on Windows a folder's
        // as a junction where no symbolic link can be made), or must lead to
        // what a copy can stand for, so one that cannot go stops the move
        // before anything is copied.
        for (const auto& entry : entries) {
          if (!entry.isSymbolicLink())
            continue;
          if (cancelled && cancelled())
            return CopyEnd::kCancelled;
          const juce::String relative = entry.getRelativePathFrom(from);
          const juce::File target = childNamed(staging, relative);
          const bool made = makeLinkLike(entry, target, childNamed(to, relative));
          if (!made && copyableTarget(entry, real_from) == juce::File()) {
            error = "The link " + relative + " cannot be made on that disk";
            return CopyEnd::kFailed;
          }
        }
      }
      juce::int64 done = 0;
      int changes = 0;
      std::set<juce::String> present;
      for (const auto& entry : entries) {
        const juce::String relative = entry.getRelativePathFrom(from);
        const juce::File target = childNamed(staging, relative);
        if (entry.isSymbolicLink()) {
          // Made above, or copied once here; one that came later is made now.
          if (target.isSymbolicLink() || target.exists())
            continue;
          if (makeLinkLike(entry, target, childNamed(to, relative)) ||
              (target.getParentDirectory().createDirectory() && copyLinkedContent(entry, real_from, target)))
            continue;
          error = "The link " + relative + " cannot be made on that disk";
          return CopyEnd::kFailed;
        }
        if (entry.isDirectory()) {
          if (!target.isDirectory() && !target.createDirectory()) {
            error = "Could not create " + target.getFullPathName();
            return CopyEnd::kFailed;
          }
          continue;
        }
        if (!entry.existsAsFile())
          continue;   // removed since it was listed
        present.insert(relative);
        const Stamp stamp(entry);
        const auto found = copied.find(relative);
        if (found != copied.end() && found->second == stamp && target.existsAsFile() && target.getSize() == stamp.size)
          continue;
        if (cancelled && cancelled())
          return CopyEnd::kCancelled;
        if (!target.getParentDirectory().createDirectory() || !copyFileStoppably(entry, target, cancelled)) {
          if (cancelled && cancelled())
            return CopyEnd::kCancelled;
          if (!entry.existsAsFile()) {
            present.erase(relative);
            continue;
          }
          error = "Could not copy " + relative;
          return CopyEnd::kFailed;
        }
        copied[relative] = stamp;
        ++changes;
        done += stamp.size;
        if (pass == 0 && progress && total > 0)
          progress(juce::jmin(1.0, static_cast<double>(done) / static_cast<double>(total)));
      }
      for (auto it = copied.begin(); it != copied.end();) {
        if (present.count(it->first) > 0) {
          ++it;
          continue;
        }
        childNamed(staging, it->first).deleteFile();
        it = copied.erase(it);
        ++changes;
      }
      if (pass > 0 && changes == 0)
        return CopyEnd::kDone;
    }
    error = "The library kept changing while it was copied";
    return CopyEnd::kFailed;
  }

  std::atomic<bool>& copiesForTesting() {
    static std::atomic<bool> copies { false };
    return copies;
  }

  // The file work of a move, and what is left to do after it.
  struct MovePlan {
    Relocation result;
    CopiedFiles copied;        // what a copy took, checked before `from` is removed
    bool commit = false;       // the config and favourites are to name `to`
    bool remove_old = false;   // `from` was copied and is to be removed once they do
  };

  // With `closing` set, a cut-short copy is left for Atlas's next start.
  MovePlan moveLibraryFiles(const juce::File& from, const juce::File& to, const std::function<bool()>& cancelled,
                            const std::function<void(double)>& progress, const std::atomic<bool>* closing = nullptr) {
    using Outcome = Relocation::Outcome;
    MovePlan plan;
    Relocation& result = plan.result;
    result.from = from;
    result.to = to;
    auto fail = [&](const juce::String& error) {
      result.outcome = Outcome::kFailed;
      result.error = error;
      return plan;
    };
    if (to == juce::File())
      return fail("No folder was chosen");
    if (to == from) {
      result.outcome = Outcome::kUnchanged;
      return plan;
    }
    if (to.isAChildOf(from))
      return fail("The folder is inside the library");
    if (to.existsAsFile())
      return fail(to.getFullPathName() + " is a file");
    if (holdsLibrary(to)) {
      result.outcome = Outcome::kSwitched;
      plan.commit = true;
      return plan;
    }
    if (to.isDirectory() && !isEmptyFolder(to))
      return fail(to.getFullPathName() + " is not empty");
    if (!to.getParentDirectory().createDirectory())
      return fail("Could not create " + to.getParentDirectory().getFullPathName());

    result.outcome = Outcome::kMoved;
    if (!from.isDirectory()) {
      // No library yet: it starts in the new place.
      if (!to.createDirectory())
        return fail("Could not create " + to.getFullPathName());
      plan.commit = true;
      return plan;
    }
    if (cancelled && cancelled()) {
      result.outcome = Outcome::kCancelled;
      return plan;
    }
    // On the same volume the folder is renamed, all at once. `to` holds
    // hidden files at most. Across volumes, or with a file of the library open
    // on Windows, the rename is refused and the library is copied instead.
    if (to.isDirectory())
      to.deleteRecursively();
    if (copiesForTesting().load() || !from.moveFileTo(to)) {
      const juce::File staging = to.getSiblingFile(kMoveFolderPrefix + juce::Uuid().toString());
      juce::String error;
      const CopyEnd copied = copyLibrary(from, staging, to, cancelled, progress, plan.copied, error);
      if (copied == CopyEnd::kDone && !staging.moveFileTo(to)) {
        staging.deleteRecursively();
        return fail("Could not create " + to.getFullPathName());
      }
      if (copied != CopyEnd::kDone) {
        if (closing != nullptr && closing->load())
          leaveForLater(staging, from);
        else
          staging.deleteRecursively();
        if (copied == CopyEnd::kCancelled) {
          result.outcome = Outcome::kCancelled;
          return plan;
        }
        return fail(error);
      }
      plan.remove_old = true;
    }
    rebasePresetIndex(from, to);
    appendLog(to, "Library moved", { "From " + from.getFullPathName(), "To " + to.getFullPathName() }, {});
    plan.commit = true;
    return plan;
  }

  std::atomic<int>& locationCounter() {
    static std::atomic<int> generation { 0 };
    return generation;
  }

  // The config names `to`, remembers `from` and has its other paths follow a
  // move; the favourites follow too. After a switch to a library that was
  // there already, a favourite follows only when that library holds its preset.
  void commitRelocation(Relocation& result) {
    const bool moved = result.outcome == Relocation::Outcome::kMoved;
    const std::vector<Move> moves { { result.from, result.to } };
    json config = LoadSave::getConfigJson();
    if (!config.is_object())
      config = json::object();
    if (moved)
      followMoves(config, moves);
    juce::StringArray previous = previousLocations(config);
    previous.removeString(result.from.getFullPathName());
    previous.removeString(result.to.getFullPathName());
    previous.insert(0, result.from.getFullPathName());
    previous.removeRange(kMaxPreviousLocations, previous.size());
    json listed = json::array();
    for (const auto& location : previous)
      listed.push_back(location.toStdString());
    config[kPreviousLocationsConfigKey] = listed;
    config[kDataDirectoryConfigKey] = result.to.getFullPathName().toStdString();
    LoadSave::saveJsonToConfig(config);

    if (moved)
      result.favourites = rewriteFavourites(moves);
    else {
      const json favourites = LoadSave::getFavoritesJson();
      if (favourites.is_object()) {
        json rewritten = json::object();
        for (const auto& entry : favourites.items()) {
          const juce::String key(entry.key());
          const juce::String followed = movedPath(key, moves);
          const bool follows = followed != key && juce::File(followed).existsAsFile();
          result.favourites += follows ? 1 : 0;
          rewritten[(follows ? followed : key).toStdString()] = entry.value();
        }
        if (result.favourites > 0)
          LoadSave::saveJsonToFavorites(rewritten);
      }
    }
    locationCounter().fetch_add(1);
  }

  // Removes the folder a copy moved out of, unless a file there is not the
  // one copied: a save or a download after the last pass. That folder stays.
  // Stops, leaving the rest, once `stop` says so.
  void removeOldFolder(Relocation& result, const CopiedFiles& copied, const std::function<bool()>& stop = nullptr) {
    for (const auto& entry : juce::RangedDirectoryIterator(result.from, true, "*", juce::File::findFiles,
                                                           juce::File::FollowSymlinks::no)) {
      const juce::File& file = entry.getFile();
      if (file.isSymbolicLink() || isHiddenName(file.getFileName()))
        continue;
      const auto found = copied.find(file.getRelativePathFrom(result.from));
      if (found == copied.end() || !(found->second == Stamp(file))) {
        result.old_folder_left = true;
        return;
      }
    }
    // Renamed first, on its own volume, so it stops being a library at once;
    // what Atlas closing leaves of it goes at the next start.
    const juce::File old = result.from.getSiblingFile(kOldFolderPrefix + juce::Uuid().toString());
    const juce::File removing = result.from.moveFileTo(old) ? old : result.from;
    if (!deleteStoppably(removing, stop) && removing == old)
      leaveForLater(old, result.to);
    result.old_folder_left = result.from.exists();
  }

  // Moves a folder's files into another across volumes too, replacing files
  // of the same name. Counts the files moved.
  bool takeIn(const juce::File& from, const juce::File& to, int& files) {
    if (!to.createDirectory())
      return false;
    bool ok = true;
    juce::Array<juce::File> children;
    from.findChildFiles(children, juce::File::findFilesAndDirectories, false);
    for (const auto& child : children) {
      const juce::File target = childNamed(to, child.getFileName());
      if (child.isDirectory())
        ok = takeIn(child, target, files) && ok;
      else if (isHiddenName(child.getFileName()) || child.isHidden())
        continue;
      else if (child.moveFileTo(target))
        ++files;
      else
        ok = false;
    }
    return ok;
  }

  // Whether a folder and everything below it holds no file but hidden ones.
  bool holdsNoFiles(const juce::File& folder) {
    juce::Array<juce::File> files;
    folder.findChildFiles(files, juce::File::findFiles, true, "*", juce::File::FollowSymlinks::no);
    for (const auto& file : files) {
      if (!(file.isHidden() || isHiddenName(file.getFileName())))
        return false;
    }
    return true;
  }

  // The move and Import bank threads, one set for the process. JUCE deletes
  // it when the last instance shuts JUCE down, which cancels and joins them:
  // never a static destructor, which Windows runs under the loader lock that
  // a thread needs to end.
  struct RelocationJob : juce::DeletedAtShutdown {
    std::mutex mutex;
    std::thread thread;
    std::atomic<bool> running { false };
    std::atomic<bool> cancelled { false };
    std::atomic<bool> closing { false };
    std::atomic<double> progress { 0.0 };
    bool has_result = false;
    Relocation result;
    // Imports running now (under `mutex`), the thread Import bank runs on,
    // and the import that ended since an editor last took it.
    int imports = 0;
    std::thread import_thread;
    std::atomic<bool> import_running { false };
    std::atomic<bool> has_import { false };
    FinishedImport finished_import;
    // Removes what jobs left when Atlas last closed (removeLeftovers).
    std::thread cleanup_thread;
    // Export bank's thread, and the export that ended since an editor last took it.
    std::thread export_thread;
    std::atomic<bool> export_running { false };
    std::atomic<bool> has_export { false };
    FinishedExport finished_export;

    ~RelocationJob() override {
      closing.store(true);
      cancelled.store(true);
      if (thread.joinable())
        thread.join();
      if (import_thread.joinable())
        import_thread.join();
      if (export_thread.joinable())
        export_thread.join();
      if (cleanup_thread.joinable())
        cleanup_thread.join();
      clearSingletonInstance();
    }

    JUCE_DECLARE_SINGLETON_INLINE(RelocationJob, false)
  };

  RelocationJob& relocationJob() {
    return *RelocationJob::getInstance();
  }

  // On the job's own thread, once a process: Atlas closing stops it.
  void removeLeftoversInBackground(const juce::File& data_directory) {
    RelocationJob& job = relocationJob();
    std::lock_guard<std::mutex> lock(job.mutex);
    if (job.cleanup_thread.joinable())
      return;
    job.cleanup_thread = std::thread([&job, data_directory] {
      removeLeftovers(data_directory, [&job] { return job.closing.load(); });
    });
  }

  // Writes the config and favourites on the message thread, where every
  // other writer of them runs, and waits for it. Once the process is closing
  // the message thread is waiting for this one, so the write happens here.
  void commitOnMessageThread(Relocation& result, const std::atomic<bool>& closing) {
    struct Commit {
      Relocation result;
      std::atomic<bool> taken { false };
      juce::WaitableEvent done;
    };
    auto* messages = juce::MessageManager::getInstanceWithoutCreating();
    if (messages == nullptr || messages->isThisTheMessageThread()) {
      commitRelocation(result);
      return;
    }
    auto commit = std::make_shared<Commit>();
    commit->result = result;
    const bool posted = juce::MessageManager::callAsync([commit] {
      if (!commit->taken.exchange(true)) {
        commitRelocation(commit->result);
        commit->done.signal();
      }
    });
    // The message thread may never get to it: the last instance closed and
    // took the message loop with it, or the thread is held up. The files have
    // moved by now, so the config must name them whatever happens.
    constexpr int kWaitMs = 50;
    constexpr int kMaxWaits = 100;
    for (int waits = 0; !commit->done.wait(posted ? kWaitMs : 0); ++waits) {
      const bool stranded = !posted || closing.load() || waits >= kMaxWaits ||
                            juce::MessageManager::getInstanceWithoutCreating() == nullptr;
      if (stranded && !commit->taken.exchange(true)) {
        commitRelocation(commit->result);
        break;
      }
    }
    result = commit->result;
  }
}

bool holdsLibrary(const juce::File& folder) {
  for (Library library : libraries()) {
    if (libraryDirectory(library, folder).isDirectory())
      return true;
  }
  return false;
}

juce::File locationFor(const juce::File& chosen) {
  if (!chosen.exists() || holdsLibrary(chosen) || (chosen.isDirectory() && isEmptyFolder(chosen)))
    return chosen;
  return chosen.getChildFile("Atlas");
}

Relocation relocate(const juce::File& from, const juce::File& to, const std::function<bool()>& cancelled,
                    const std::function<void(double)>& progress) {
  MovePlan plan = moveLibraryFiles(from, to, cancelled, progress);
  if (plan.commit)
    commitRelocation(plan.result);
  if (plan.remove_old)
    removeOldFolder(plan.result, plan.copied);
  return plan.result;
}

void setRelocationCopiesForTesting(bool copies) {
  copiesForTesting().store(copies);
}

bool startRelocation(const juce::File& from, const juce::File& to, const juce::File& default_directory) {
  RelocationJob& job = relocationJob();
  std::lock_guard<std::mutex> lock(job.mutex);
  if (job.running.load() || job.imports > 0)
    return false;
  if (job.thread.joinable())
    job.thread.join();
  job.cancelled.store(false);
  job.progress.store(0.0);
  job.has_result = false;
  job.running.store(true);
  job.thread = std::thread([&job, from, to, default_directory] {
    adoptInstalledContent(from, default_directory);
    MovePlan plan = moveLibraryFiles(from, to, [&job] { return job.cancelled.load(); },
                                     [&job](double part) { job.progress.store(part); }, &job.closing);
    if (job.closing.load() && plan.result.outcome == Relocation::Outcome::kCancelled)
      childNamed(from, "errors.txt").appendText("Library move to " + to.getFullPathName() +
                                                " stopped: Atlas closed. The library stays here.\n");
    if (plan.commit)
      commitOnMessageThread(plan.result, job.closing);
    if (plan.remove_old)
      removeOldFolder(plan.result, plan.copied, [&job] { return job.closing.load(); });
    {
      std::lock_guard<std::mutex> result_lock(job.mutex);
      job.result = plan.result;
      job.has_result = true;
    }
    job.running.store(false);
  });
  return true;
}

bool relocationRunning() {
  return relocationJob().running.load();
}

bool beginImport() {
  RelocationJob& job = relocationJob();
  std::lock_guard<std::mutex> lock(job.mutex);
  if (job.running.load())
    return false;
  ++job.imports;
  return true;
}

void endImport() {
  RelocationJob& job = relocationJob();
  std::lock_guard<std::mutex> lock(job.mutex);
  job.imports = std::max(0, job.imports - 1);
}

bool importRunning() {
  RelocationJob& job = relocationJob();
  std::lock_guard<std::mutex> lock(job.mutex);
  return job.imports > 0;
}

JobStart startImport(const juce::File& archive, const juce::File& data_directory) {
  RelocationJob& job = relocationJob();
  std::lock_guard<std::mutex> lock(job.mutex);
  if (job.running.load())
    return JobStart::kMoving;
  if (job.import_running.load())
    return JobStart::kBusy;
  if (job.import_thread.joinable())
    job.import_thread.join();
  ++job.imports;
  job.import_running.store(true);
  job.import_thread = std::thread([&job, archive, data_directory] {
    FinishedImport finished { archive, importBankArchive(archive, Library::kThirdParty, data_directory,
                                                         archive.getFileNameWithoutExtension(), &job.closing) };
    endImport();
    // Logged here, since no editor may be open to take it.
    const juce::File log = childNamed(data_directory, "errors.txt");
    if (job.closing.load() && finished.result.error == "Cancelled")
      log.appendText("Import of " + archive.getFileName() + " stopped: Atlas closed\n");
    else if (!finished.result.ok())
      log.appendText("Unzipping bank failed: " + finished.result.error + "\n");
    {
      std::lock_guard<std::mutex> result_lock(job.mutex);
      job.finished_import = finished;
      job.has_import.store(!job.closing.load());
    }
    job.import_running.store(false);
  });
  return JobStart::kStarted;
}

JobStart startExport(const juce::File& source, const juce::File& destination, const juce::File& data_directory) {
  RelocationJob& job = relocationJob();
  std::lock_guard<std::mutex> lock(job.mutex);
  if (job.running.load())
    return JobStart::kMoving;
  if (job.export_running.load())
    return JobStart::kBusy;
  if (job.export_thread.joinable())
    job.export_thread.join();
  ++job.imports;
  job.export_running.store(true);
  job.export_thread = std::thread([&job, source, destination, data_directory] {
    FinishedExport finished { destination, writeBankArchive(source, destination, &job.closing) };
    endImport();
    if (job.closing.load() && finished.result.error == "Cancelled")
      childNamed(data_directory, "errors.txt")
          .appendText("Export of " + destination.getFileName() + " stopped: Atlas closed\n");
    {
      std::lock_guard<std::mutex> result_lock(job.mutex);
      job.finished_export = finished;
      job.has_export.store(!job.closing.load());
    }
    job.export_running.store(false);
  });
  return JobStart::kStarted;
}

bool takeExportResult(FinishedExport& finished) {
  RelocationJob& job = relocationJob();
  if (!job.has_export.load())
    return false;
  std::lock_guard<std::mutex> lock(job.mutex);
  if (!job.has_export.exchange(false))
    return false;
  finished = job.finished_export;
  return true;
}

bool takeImportResult(FinishedImport& finished) {
  RelocationJob& job = relocationJob();
  if (!job.has_import.load())
    return false;   // every editor asks at each tick
  std::lock_guard<std::mutex> lock(job.mutex);
  if (!job.has_import.exchange(false))
    return false;
  finished = job.finished_import;
  return true;
}

double relocationProgress() {
  return relocationJob().progress.load();
}

void cancelRelocation() {
  relocationJob().cancelled.store(true);
}

bool takeRelocationResult(Relocation& result) {
  RelocationJob& job = relocationJob();
  std::lock_guard<std::mutex> lock(job.mutex);
  if (!job.has_result)
    return false;
  result = job.result;
  job.has_result = false;
  return true;
}

int locationGeneration() {
  return locationCounter().load();
}

std::optional<juce::File> mappedFromPreviousLocation(const juce::File& file) {
  if (file == juce::File())
    return std::nullopt;
  const juce::String path = file.getFullPathName();
  // The folder nearest the path, when the library left one inside another.
  juce::String from;
  for (const auto& location : previousLocations(LoadSave::getConfigJson())) {
    if (!juce::File::isAbsolutePath(location))
      continue;
    const juce::String folder = juce::File(location).getFullPathName();
    if (folder.length() > from.length() && isAtOrBelow(path, folder))
      from = folder;
  }
  const juce::File current = LoadSave::getLibraryLocation();
  if (from.isEmpty() || juce::File(from) == current)
    return std::nullopt;
  return juce::File(movedPath(path, { { juce::File(from), current } }));
}

juce::File currentPath(const juce::File& file) {
  if (file == juce::File() || file.exists())
    return file;
  const auto mapped = mappedFromPreviousLocation(file);
  return mapped && mapped->exists() ? *mapped : file;
}

int adoptInstalledContent(const juce::File& data_directory, const juce::File& default_directory) {
  if (default_directory == juce::File() || data_directory == default_directory || !data_directory.isDirectory() ||
      default_directory.isAChildOf(data_directory) || data_directory.isAChildOf(default_directory))
    return 0;
  const juce::File installed = libraryDirectory(Library::kFactory, default_directory);
  if (!installed.isDirectory() || holdsNoFiles(installed))
    return 0;
  // Only what an installer leaves: the four libraries, and files in Factory alone.
  juce::Array<juce::File> top;
  default_directory.findChildFiles(top, juce::File::findFilesAndDirectories, false);
  for (const auto& child : top) {
    const bool hidden_file = !child.isDirectory() && (child.isHidden() || isHiddenName(child.getFileName()));
    Library library;
    if (hidden_file)
      continue;
    if (!child.isDirectory() || !libraryFromName(child.getFileName(), library))
      return 0;
    if (library != Library::kFactory && !holdsNoFiles(child))
      return 0;
  }
  int files = 0;
  const bool complete = takeIn(installed, libraryDirectory(Library::kFactory, data_directory), files);
  if (complete && holdsNoFiles(default_directory))
    default_directory.deleteRecursively();
  if (files > 0)
    appendLog(data_directory, "Installed content taken in",
              { juce::String(files) + (files == 1 ? " Factory file" : " Factory files") + " from " +
                default_directory.getFullPathName() },
              complete ? juce::StringArray() : juce::StringArray("Some files could not be moved"));
  return files;
}

} // namespace atlas::library
