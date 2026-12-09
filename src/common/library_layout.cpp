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
#include <process.h>
#include "windows_files.h"
#else
#include <cerrno>
#include <climits>
#include <csignal>
#include <cstdlib>
#include <sys/stat.h>
#include <unistd.h>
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

  // ---- Links ----
  // Every rule about links in the Atlas folder. A library, and a library's
  // kind folder (Samples, Multisamples and the rest), may be a link to a
  // folder elsewhere: that is the user's setup, and Atlas writes and reads
  // through it. Below a kind folder Atlas never writes through a link, reads
  // through one only to what lies in a kind folder, and moves one only as
  // itself, by a rename on its own disk.
  namespace links {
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

    // Whether `file` is a regular file, not a device or a pipe a link may name.
    bool isRegularFile(const juce::File& file) {
#if JUCE_WINDOWS
      return file.existsAsFile();
#else
      struct stat info;
      return stat(file.getFullPathName().toRawUTF8(), &info) == 0 && S_ISREG(info.st_mode);
#endif
    }

    // Whether two existing folders are on one disk, so that a rename between
    // them moves a link as it is.
    bool sameVolume(const juce::File& a, const juce::File& b) {
#if JUCE_WINDOWS
      const juce::File real_a = realPath(a);
      const juce::File real_b = realPath(b);
      return real_a != juce::File() && real_b != juce::File() &&
             atlas::windows_files::sameVolume(real_a.getFullPathName().toWideCharPointer(),
                                              real_b.getFullPathName().toWideCharPointer());
#else
      struct stat info_a, info_b;
      return stat(a.getFullPathName().toRawUTF8(), &info_a) == 0 && stat(b.getFullPathName().toRawUTF8(), &info_b) == 0 &&
             info_a.st_dev == info_b.st_dev;
#endif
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

    // The links below `folder`, and `folder` itself when it is one, by their
    // paths from it; none below a link.
    juce::StringArray linksIn(const juce::File& folder) {
      if (folder.isSymbolicLink())
        return { folder.getFileName() };
      juce::StringArray found;
      for (const auto& entry : juce::RangedDirectoryIterator(folder, true, "*", juce::File::findFilesAndDirectories,
                                                             juce::File::FollowSymlinks::no)) {
        if (entry.getFile().isSymbolicLink())
          found.add(entry.getFile().getRelativePathFrom(folder));
      }
      found.sort(true);
      return found;
    }

    // Whether `folder` is where the user may link a folder elsewhere: a
    // library, or a library's kind folder.
    bool isLinkPoint(const juce::File& folder, const juce::File& data_directory) {
      if (!folder.isAChildOf(data_directory))
        return false;
      const juce::StringArray parts = pathParts(folder, data_directory);
      Library library;
      Kind kind;
      return libraryFromName(parts[0], library) &&
             (parts.size() == 1 ||
              (parts.size() == 2 && kindFromFolderName(parts[1], kind) && parts[1] == kindFolderName(kind)));
    }

    // Why Atlas may not write into `folder`, a folder in a library below
    // `data_directory`, nor (with `contents`) into what is in it already;
    // empty when it may. A library and its kind folders may be links, leading
    // to a folder; nothing else on the way may be, nor with `contents`
    // anything inside.
    juce::String writeRefusal(const juce::File& folder, const juce::File& data_directory, bool contents) {
      if (!folder.isAChildOf(data_directory))
        return folder.getFullPathName() + " is not in the Atlas folder";
      juce::File step = data_directory;
      for (const auto& part : pathParts(folder, data_directory)) {
        step = childNamed(step, part);
        if (!step.isSymbolicLink())
          continue;
        if (!isLinkPoint(step, data_directory))
          return "The folder " + step.getRelativePathFrom(data_directory) + " is a link";
        if (!realPath(step).isDirectory())   // the target: on Windows a link to a folder is one itself
          return "The " + part + " folder is a link to a missing folder";
      }
      if (contents && folder.isDirectory() && holdsLink(folder))
        return "The folder " + folder.getRelativePathFrom(data_directory) + " holds a link";
      return {};
    }

    // What a link may be read through to, for one Atlas folder: a file or
    // folder in a library's kind folder, wherever the user linked that kind
    // folder or its library.
    class Readable {
     public:
      // Each kind folder as named, as it really is, and as the user's link to
      // it or to its library names it.
      explicit Readable(const juce::File& data_directory) {
        for (Library library : libraries()) {
          const juce::File library_directory = libraryDirectory(library, data_directory);
          for (Kind kind : kinds()) {
            const juce::File folder = kindDirectory(library, kind, data_directory);
            for (const juce::File& root : { folder, realPath(folder),
                                            library_directory.isSymbolicLink()
                                                ? childNamed(linkedPath(library_directory), kindFolderName(kind))
                                                : juce::File(),
                                            folder.isSymbolicLink() ? linkedPath(folder) : juce::File() }) {
              if (root != juce::File() && std::find(roots_.begin(), roots_.end(), root) == roots_.end())
                roots_.push_back(root);
            }
          }
        }
      }

      // Where `link` leads when it may be read through; none otherwise. Each
      // link on the way is read as text first and must name a path in a kind
      // folder, so realpath never reaches a path elsewhere, which under /net
      // would mount a server.
      juce::File target(const juce::File& link) const {
#if !JUCE_WINDOWS
        juce::File hop = link;
        for (int i = 0; i < 8 && hop.isSymbolicLink(); ++i) {
          hop = linkedPath(hop);
          if (!inKindFolder(hop))
            return {};
        }
#endif
        const juce::File real = realPath(link);
        return real != juce::File() && inKindFolder(real) ? real : juce::File();
      }

     private:
      // The path a link names, read as text, from its folder when relative.
      static juce::File linkedPath(const juce::File& link) {
        const juce::String text = link.getNativeLinkedTarget();
        if (text.isEmpty())
          return {};
        return juce::File::isAbsolutePath(text) ? juce::File(text) : link.getParentDirectory().getChildFile(text);
      }

      // At or below a kind folder, with no hidden folder on the way: not the
      // Atlas folder's own files or a staging folder.
      bool inKindFolder(const juce::File& file) const {
        for (const auto& root : roots_) {
          if (file != root && !file.isAChildOf(root))
            continue;
          bool hidden = false;
          for (const auto& part : pathParts(file, root))
            hidden = hidden || isHiddenName(part);
          if (!hidden)
            return true;
        }
        return false;
      }

      std::vector<juce::File> roots_;
    };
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

  // Where mergeMove files things, and what it records.
  struct Filing {
    juce::File data_directory;
    std::vector<Move>& moves;
    juce::StringArray& problems;
    bool replace = false;          // a file of the same name is replaced (and counted), not kept beside it
    int replaced = 0;
    std::function<bool()> stop;    // an import's: folders go file by file onto another disk, checking it
  };

  // Everything under `from` goes to `to`, merging folders that are both
  // there. Two files of one name: `replace` puts the new one in place of the
  // old, otherwise both are kept. Each rename is recorded. A link is never
  // merged or moved through, only renamed as itself on its own disk; `to`
  // and the folders above it follow links::writeRefusal.
  bool mergeMove(const juce::File& from, const juce::File& to, Filing& filing) {
    if (from == to)
      return true;
    auto problem = [&filing](const juce::String& text) {
      filing.problems.add(text);
      return false;
    };
    // A link only renames; without a stop (the message thread) nothing is
    // copied onto another disk, which moveFileTo does for a file.
    auto otherDisk = [&from, &to] { return !links::sameVolume(from.getParentDirectory(), to.getParentDirectory()); };
    auto leftOnItsDisk = [&] {
      return problem("Left " + from.getFullPathName() + " where it is: " + to.getParentDirectory().getFullPathName() +
                     " is on another disk");
    };
    const juce::String refusal = links::writeRefusal(to, filing.data_directory, false);
    if (refusal.isNotEmpty())
      return problem("Left " + from.getFullPathName() + " where it is. " + refusal);
    const bool link = from.isSymbolicLink();
    if (link && to.exists())
      return problem("Left the link " + from.getFullPathName() + " where it is: " + to.getFullPathName() +
                     " is there already");
    if (!to.exists()) {
      if (!to.getParentDirectory().createDirectory())
        return problem("Could not create " + to.getParentDirectory().getFullPathName());
      if ((link || !filing.stop) && otherDisk())
        return leftOnItsDisk();
      if (from.moveFileTo(to)) {
        filing.moves.push_back({ from, to });
        return true;
      }
      // A folder can't be renamed onto another disk (a kind folder linked to
      // one): an import, on its own thread with a stop, moves its files one
      // at a time; the message thread leaves it.
      if (!link && filing.stop && from.isDirectory() && to.createDirectory())
        return mergeMove(from, to, filing);
      return problem("Could not move " + from.getFullPathName() + " to " + to.getFullPathName());
    }
    if (!filing.stop && otherDisk())
      return leftOnItsDisk();
    if (from.isDirectory() && to.isDirectory()) {
      bool ok = true;
      for (const auto& child : contentOf(from)) {
        if (filing.stop && filing.stop())
          return problem("Cancelled");
        ok = mergeMove(child, childNamed(to, child.getFileName()), filing) && ok;
      }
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
    if (filing.replace && !from.isDirectory() && !to.isDirectory()) {
      if (to.deleteFile() && from.moveFileTo(to)) {
        filing.moves.push_back({ from, to });
        ++filing.replaced;
        return true;
      }
      return problem("Could not replace " + to.getFullPathName());
    }
    const juce::File alternative = freeSibling(to);
    if (from.moveFileTo(alternative)) {
      filing.moves.push_back({ from, alternative });
      filing.problems.add(to.getFullPathName() + " was there already, so " + from.getFileName() + " became " +
                          alternative.getFileName());
      return true;
    }
    return problem("Could not move " + from.getFullPathName() + " to " + alternative.getFullPathName());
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
  // either naming inside it. A link is none: a folder holding only a link
  // that can't be moved would be filed again before every scan.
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
  };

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
#if JUCE_WINDOWS
      if (!entry.isSymbolicLink())
        entry.setReadOnly(false);   // Windows deletes no read-only file
#endif
      entry.deleteFile();
    }
    return folder.deleteFile();
  }

  // Hidden folders Atlas's jobs make: an import unpacking, a move copying,
  // and a moved library's old folder being removed.
  constexpr const char* kImportFolderPrefix = ".Atlas import ";
  constexpr const char* kMoveFolderPrefix = ".Atlas move ";
  constexpr const char* kOldFolderPrefix = ".Atlas old ";
  // Each such folder, one path a line, written before the job makes or
  // takes it and taken out once the job is done with it: whatever a crash or
  // Atlas closing leaves goes at the next start (removeLeftovers).
  constexpr const char* kLeftoversName = ".Atlas leftovers";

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

  void writeLeftovers(const juce::File& list, const juce::StringArray& lines) {
    if (lines.isEmpty())
      list.deleteFile();
    else
      list.replaceWithText(lines.joinIntoString("\n") + "\n");
  }

  int processId() {
#if JUCE_WINDOWS
    return _getpid();
#else
    return static_cast<int>(getpid());
#endif
  }

  // Whether the process that listed a folder may still be making it: never
  // this one, whose sweep runs before its jobs; one still running.
  bool mayBeRunning(int pid) {
    if (pid == processId())
      return false;
#if JUCE_WINDOWS
    return pid > 0 && atlas::windows_files::processMayBeRunning(static_cast<unsigned long>(pid));
#else
    return pid > 0 && (kill(pid, 0) == 0 || errno == EPERM);
#endif
  }

  // A job folder's line: its name when it sits in the library, so the line
  // follows the library when it moves, its full path otherwise; then the
  // process that made it.
  juce::String leftoverLine(const juce::File& folder, const juce::File& data_directory) {
    return (folder.getParentDirectory() == data_directory ? folder.getFileName() : folder.getFullPathName()) + "\t" +
           juce::String(processId());
  }

  // Lists a job's folder in `data_directory`'s leftovers before the job
  // starts on it.
  void recordJobFolder(const juce::File& folder, const juce::File& data_directory) {
    std::lock_guard<std::mutex> lock(leftoversMutex());
    childNamed(data_directory, kLeftoversName).appendText(leftoverLine(folder, data_directory) + "\n");
  }

  // Takes a job's folder off the list once the job is done with it.
  void forgetJobFolder(const juce::File& folder, const juce::File& data_directory) {
    std::lock_guard<std::mutex> lock(leftoversMutex());
    const juce::File list = childNamed(data_directory, kLeftoversName);
    juce::StringArray lines = readLeftovers(list);
    lines.removeString(leftoverLine(folder, data_directory));
    writeLeftovers(list, lines);
  }

  // After a copy to another disk: the lines for folders beside the old place
  // go into the new library's list.
  void carryLeftovers(const juce::File& from, const juce::File& to) {
    std::lock_guard<std::mutex> lock(leftoversMutex());
    for (const auto& line : readLeftovers(childNamed(from, kLeftoversName))) {
      if (juce::File::isAbsolutePath(line.upToFirstOccurrenceOf("\t", false, false)))
        childNamed(to, kLeftoversName).appendText(line + "\n");
    }
  }

  // Atlas's own files at the top of a library that a copy leaves behind:
  // the leftovers list and an unpacking cut short.
  bool staysBehind(const juce::String& relative) {
    return relative == kLeftoversName || relative.startsWith(kImportFolderPrefix);
  }

  // Removes the listed folders a job left, never through a link and never
  // anything not named as a job names its folders. Kept for later: one whose
  // disk is away, and an unpacking or a copy changed within a day by a
  // process that may still be making it. Stops once `stop` says so.
  void removeLeftovers(const juce::File& data_directory, const std::function<bool()>& stop) {
    const juce::File list = childNamed(data_directory, kLeftoversName);
    juce::StringArray listed;
    {
      std::lock_guard<std::mutex> lock(leftoversMutex());
      listed = readLeftovers(list);
    }
    const juce::Time day_ago = juce::Time::getCurrentTime() - juce::RelativeTime::days(1);
    juce::StringArray handled;
    for (const auto& line : listed) {
      if (stop && stop())
        break;
      const juce::String path = line.upToFirstOccurrenceOf("\t", false, false);
      const juce::File folder = juce::File::isAbsolutePath(path) ? juce::File(path)
                              : path.isNotEmpty() && !path.containsAnyOf("/\\") ? childNamed(data_directory, path)
                                                                                 : juce::File();
      const juce::String name = folder.getFileName();
      const bool old_library = name.startsWith(kOldFolderPrefix);
      if (folder == juce::File() || folder.isSymbolicLink() ||
          !(old_library || name.startsWith(kImportFolderPrefix) || name.startsWith(kMoveFolderPrefix))) {
        handled.add(line);
        continue;
      }
      if (!folder.getParentDirectory().isDirectory())
        continue;   // its disk is away
      if (!folder.exists()) {
        handled.add(line);
        continue;
      }
      if (!old_library && folder.getLastModificationTime() > day_ago &&
          mayBeRunning(line.fromFirstOccurrenceOf("\t", false, false).getIntValue()))
        continue;
      if (deleteStoppably(folder, stop))
        handled.add(line);
    }
    std::lock_guard<std::mutex> lock(leftoversMutex());
    juce::StringArray left = readLeftovers(list);
    for (const auto& line : handled)
      left.removeString(line);
    writeLeftovers(list, left);
  }

  constexpr const char* kMovedInstrumentsConfigKey = "moved_instrument_links";

  // Remembers, by paths in the Atlas folder, where a linked Multisamples
  // folder was moved as a link, so a preset's saved path into it still leads
  // there (movedInstrumentPath).
  void recordInstrumentLinkMove(const juce::File& from, const juce::File& to, const juce::File& data_directory) {
    json config = LoadSave::getConfigJson();
    if (!config.is_object())
      config = json::object();
    json& moved = config[kMovedInstrumentsConfigKey];
    if (!moved.is_object())
      moved = json::object();
    moved[from.getRelativePathFrom(data_directory).replaceCharacter('\\', '/').toStdString()] =
        to.getRelativePathFrom(data_directory).replaceCharacter('\\', '/').toStdString();
    LoadSave::saveJsonToConfig(config);
  }

  // Where `file` is now when it was in a linked Multisamples folder moved as
  // a link; none otherwise.
  juce::File movedInstrumentPath(const juce::File& file, const juce::File& data_directory) {
    if (!file.isAChildOf(data_directory))
      return {};
    const json config = LoadSave::getConfigJson();
    const auto moved = config.is_object() ? config.find(kMovedInstrumentsConfigKey) : config.end();
    if (moved == config.end() || !moved->is_object())
      return {};
    const juce::String relative = file.getRelativePathFrom(data_directory).replaceCharacter('\\', '/');
    for (const auto& item : moved->items()) {
      const juce::String from = juce::String::fromUTF8(item.key().c_str());
      if (item.value().is_string() && relative.startsWith(from + "/"))
        return fileBelow(fileBelow(data_directory, juce::String::fromUTF8(item.value().get<std::string>().c_str())),
                         relative.substring(from.length() + 1));
    }
    return {};
  }

  // Files `root`, a folder in the shape of a bank archive, into `library`:
  // Presets becomes the bank `name`, every other kind folder a pack of that
  // name (or its contents go straight into the kind folder when `flat`), and
  // each instrument in Multisamples the library's. `importing` (with
  // filing.replace) leaves out an instrument the library has by hash;
  // otherwise both are kept, numbered. Loose presets join the bank; anything
  // else stays where it is. A link moves as itself: a linked Multisamples
  // folder becomes a folder of instruments in the library's Multisamples,
  // named after the bank, which instrument lookups search too, and which a
  // preset's saved path into the old place still finds (movedInstrumentPath).
  void dissolve(const juce::File& root, const juce::String& name, Library library, bool flat, bool importing,
                Filing& filing, juce::StringArray& lines, Dissolved& result) {
    if (root.isSymbolicLink())
      return;
    const juce::File& data_directory = filing.data_directory;
    auto move = [&](const juce::File& from, const juce::File& to) {
      const size_t before = filing.moves.size();
      if (mergeMove(from, to, filing) && filing.moves.size() > before && !importing)
        lines.add("Moved " + from.getRelativePathFrom(data_directory) + " to " + to.getRelativePathFrom(data_directory));
    };
    const juce::File bank = bankDirectory(library, name, data_directory);
    const juce::File instruments = kindDirectory(library, Kind::kMultisamples, data_directory);
    for (const auto& child : contentOf(root)) {
      if (filing.stop && filing.stop()) {
        filing.problems.add("Cancelled");
        return;
      }
      Kind kind;
      if (child.isDirectory() && kindFromFolderName(child.getFileName(), kind)) {
        if (kind == Kind::kPresets) {
          move(child, bank);
          result.presets = true;
        }
        else if (kind == Kind::kMultisamples && child.isSymbolicLink()) {
          const juce::File target = freeInstrumentFolder(instruments, name);
          move(child, target);
          if (!importing && target.isSymbolicLink())
            recordInstrumentLinkMove(child, target, data_directory);
          result.packs.addIfNotAlreadyThere(kindFolderName(kind));
        }
        else if (kind == Kind::kMultisamples) {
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
      Filing filing { data_directory, moves, folder_problems };
      Dissolved dissolved;
      dissolve(folder, folder.getFileName(), target, false, false, filing, folder_lines, dissolved);
      if (moves.size() == before) {
        // A folder left with only what cannot move (a link whose name is
        // taken) comes back at every scan: its problems are logged once.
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
  Filing filing { data_directory, moves, problems };
  auto move = [&](const juce::File& from, const juce::File& to) {
    const size_t before = moves.size();
    if (mergeMove(from, to, filing) && moves.size() > before)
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
      if (name == "Presets" && folder.isSymbolicLink()) {
        problems.add("Left the folder link " + folder.getFullPathName() + " where it is");
        continue;
      }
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
        dissolve(folder, name, library, flat, false, filing, lines, dissolved);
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
  });
  removeLeftoversInBackground(LoadSave::getDataDirectory());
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

  // Where it goes, checked before anything is unpacked (links::writeRefusal),
  // with the free space of each kind folder linked to another disk.
  const juce::String top = archiveBankName(zip);
  result.name = legalName(top.isNotEmpty() ? top : fallback_name, "Imported bank");
  // Bytes for each kind folder; without one, the whole archive is the bank.
  std::map<Kind, juce::int64> kind_bytes;
  juce::int64 loose_presets = 0;
  juce::int64 loose_other = 0;
  const int kind_part = top.isNotEmpty() ? 1 : 0;
  for (int i = 0; i < zip.getNumEntries(); ++i) {
    bool skip = false;
    const juce::StringArray parts = entryParts(*zip.getEntry(i), skip);
    const juce::int64 bytes = zip.getEntry(i)->uncompressedSize;
    Kind kind;
    if (skip || zip.getEntry(i)->isSymbolicLink)
      continue;
    if (parts.size() > kind_part + 1 && kindFromFolderName(parts[kind_part], kind))
      kind_bytes[kind] += bytes;
    else
      (isPresetFile(childNamed(data_directory, parts[parts.size() - 1])) ? loose_presets : loose_other) += bytes;
  }
  if (kind_bytes.empty())
    kind_bytes[Kind::kPresets] = loose_presets + loose_other;
  else if (loose_presets > 0)
    kind_bytes[Kind::kPresets] += loose_presets;
  for (const auto& [kind, bytes] : kind_bytes) {
    const juce::File folder = kind == Kind::kPresets       ? bankDirectory(library, result.name, data_directory)
                            : kind == Kind::kMultisamples ? kindDirectory(library, kind, data_directory)
                                                          : packDirectory(library, kind, result.name, data_directory);
    const juce::String refusal = links::writeRefusal(folder, data_directory, kind != Kind::kMultisamples);
    if (refusal.isNotEmpty()) {
      result.error = refusal;
      return result;
    }
    // Asked of the real folder: on Windows a path names its own drive's space.
    juce::File existing = folder;
    while (!existing.isDirectory() && existing != existing.getParentDirectory())
      existing = existing.getParentDirectory();
    const juce::int64 free_there = links::realPath(existing).getBytesFreeOnVolume();
    if (free_there > 0 && bytes > free_there) {
      result.error = "Not enough free space in " + kindFolderName(kind) + ". It takes " +
                     juce::File::descriptionOfSizeInBytes(bytes);
      return result;
    }
  }

  // Unpacked beside the libraries first, so that filing it is a rename.
  const juce::File staging = data_directory.getChildFile(kImportFolderPrefix + juce::Uuid().toString());
  recordJobFolder(staging, data_directory);
  if (!staging.createDirectory()) {
    forgetJobFolder(staging, data_directory);
    result.error = "The folder " + staging.getFullPathName() + " could not be created";
    return result;
  }
  // Removed, or once cancelled (Atlas closing too) left for the next start,
  // so the host does not wait for it.
  auto discardStaging = [&] {
    if (cancelled != nullptr && cancelled->load())
      return;
    staging.deleteRecursively();
    forgetJobFolder(staging, data_directory);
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
      discardStaging();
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
  Filing filing { data_directory, moves, problems, true };
  filing.stop = [cancelled] { return cancelled != nullptr && cancelled->load(); };
  Dissolved dissolved;
  if (hasKindFolders(root))
    dissolve(root, result.name, library, false, true, filing, lines, dissolved);
  else {
    // A folder of presets with no Presets folder: the whole of it is the bank.
    mergeMove(root, bankDirectory(library, result.name, data_directory), filing);
    dissolved.presets = true;
  }
  discardStaging();
  result.replaced = filing.replaced;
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
        if (!entry.existsAsFile() && juce::File::isAbsolutePath(spec.path))
          entry = movedInstrumentPath(juce::File(spec.path), data_directory);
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
  // A link is read through only to a library's kind folder
  // (links::Readable), so neither an export nor a share carries a file from
  // elsewhere; below a link only files Atlas loads are taken. A file link
  // goes as the file it leads to (addFile would store the link, which no
  // import takes). Every link left out is counted.
  if (sharing && !location.in_library) {
    result.error = "Only a bank in the Atlas folder can be shared.";
    result.spoken = "Unable to share bank";
    return result;
  }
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
  const links::Readable readable(data_directory);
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
  auto add = [&](const juce::File& file, const juce::String& stored_path) {
    // Out of memory, or anything else a large preset throws, leaves the
    // file out of the archive.
    try {
      const juce::File content = file.isSymbolicLink() ? readable.target(file) : file;
      if (content == juce::File() || !links::isRegularFile(content)) {
        ++result.left_out;
        return;
      }
      const bool in_presets = stored_path.startsWith(archiveFolderName(Kind::kPresets) + "/");
      if (in_presets && isPresetFile(content))
        presets.push_back(content);
      // A preset goes without the paths on this computer it may name, read
      // as a load reads it, whatever its size. One that is not plain JSON (a
      // container) goes as it is; a damaged one too, except in a share,
      // which leaves it out.
      if (in_presets && file.hasFileExtension(juce::String(".") + vital::kPresetExtension) &&
          !vital::multisample::container::isContainer(content)) {
        std::string text;
        json data;
        if (vital::multisample::container::readPresetText(content, text))
          data = LoadSave::parseJsonText(text);
        text = {};
        if (!data.is_object() && sharing) {
          ++result.left_out;
          return;
        }
        if (data.is_object() && LoadSave::stripPrivatePaths(data)) {
          text = LoadSave::dumpState(data);
          data = {};
          zip.addEntry(std::make_unique<juce::MemoryInputStream>(text.data(), text.size(), true), 6,
                       bank_name + "/" + freePath(stored_path), content.getLastModificationTime());
          total_bytes += static_cast<juce::int64>(text.size());
          ++result.added;
          return;
        }
      }
      zip.addEntry(std::make_unique<StoppableFileInput>(content, cancelled), compressionFor(content),
                   bank_name + "/" + freePath(stored_path), content.getLastModificationTime());
      total_bytes += content.getSize();
      ++result.added;
    }
    catch (const std::exception&) {
      ++result.left_out;
    }
  };
  // Every file in `folder`, stored under `prefix` at its path below it.
  // Readable folder links are walked too, each real folder once and never
  // deeper than any bank goes.
  LoadSave::FolderWalker walker;
  // The walk ended by its limit on entries, not by Cancel or size.
  bool too_many_files = false;
  auto addFolder = [&](const juce::File& folder, const juce::String& prefix) {
    if (folder.isSymbolicLink() && readable.target(folder) == juce::File()) {
      ++result.left_out;
      return;
    }
    LoadSave::FolderWalker::Options options;
    options.stop = stopped;
    options.order = naturalPathLess;
    options.skip = [&](const juce::File& child) {
      if (isHiddenName(child.getFileName()))
        return true;
      if (child.isSymbolicLink() && readable.target(child) == juce::File()) {
        ++result.left_out;
        return true;
      }
      return false;
    };
    options.on_skipped_folder = [&](const juce::File&) { ++result.left_out; };
    const bool whole = walker.walk(folder, options, [&](const juce::File& file, bool below_link) {
      if (below_link && !isAtlasFile(file)) {
        ++result.left_out;
        return;
      }
      add(file, prefix + "/" + file.getRelativePathFrom(folder).replaceCharacter('\\', '/'));
    });
    too_many_files = too_many_files || (!whole && !stopped());
  };

  if (location.in_kind && location.kind == Kind::kPresets && location.bank.isNotEmpty() && location.folders.isEmpty()) {
    // A bank: its presets, the packs of its name and the instruments its presets play.
    addFolder(source, archiveFolderName(Kind::kPresets));
    for (Kind kind : { Kind::kWavetables, Kind::kSamples, Kind::kLfos, Kind::kFx, Kind::kImpulseResponses }) {
      const juce::File pack = childNamed(kindDirectory(location.library, kind, data_directory), location.bank);
      if (pack.isDirectory())
        addFolder(pack, archiveFolderName(kind));
    }
    const juce::File library_directory = libraryDirectory(location.library, data_directory);
    std::sort(presets.begin(), presets.end(), naturalPathLess);
    // Two instruments of one name from two libraries go in two folders.
    std::set<juce::String> instrument_names;
    for (const auto& instrument : instrumentsOfBank(presets, library_directory, data_directory)) {
      // One in a linked folder of instruments goes only where that link may be read.
      const juce::File pack = instrument.getParentDirectory();
      if (pack.isSymbolicLink() && readable.target(pack) == juce::File()) {
        ++result.left_out;
        continue;
      }
      const juce::String prefix = archiveFolderName(Kind::kMultisamples);
      if (instrument.isDirectory()) {
        juce::String name = instrument.getFileName();
        for (int number = 2; !instrument_names.insert(name.toLowerCase()).second; ++number)
          name = instrument.getFileName() + " " + juce::String(number);
        addFolder(instrument, prefix + "/" + name);
      }
      else
        add(instrument, prefix + "/" + instrument.getFileName());
    }
  }
  else if (location.in_kind && location.kind != Kind::kPresets && location.pack.isNotEmpty() &&
           location.folders.isEmpty()) {
    // A pack: its files, under its kind.
    addFolder(source, archiveFolderName(location.kind));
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
      add(file, archiveFolderName(kind) + "/" + stored.joinIntoString("/"));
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

namespace {
  // A linked folder in Multisamples without a manifest: a bank's linked
  // Multisamples folder, moved there as a link. Its folders and files are
  // instruments.
  bool isLinkedInstrumentPack(const juce::File& folder) {
    return folder.isSymbolicLink() && folder.isDirectory() &&
           !childNamed(folder, kInstrumentManifestName).existsAsFile();
  }
}

juce::File instrumentFolderOf(const juce::File& file, const juce::File& data_directory) {
  const Location location = locate(file, data_directory);
  if (!location.in_kind || location.kind != Kind::kMultisamples || location.pack.isEmpty())
    return {};
  const juce::File folder = childNamed(kindDirectory(location.library, Kind::kMultisamples, data_directory), location.pack);
  if (isLinkedInstrumentPack(folder))
    return location.folders.isEmpty() ? juce::File() : childNamed(folder, location.folders[0]);
  return folder;
}

juce::File findInstrumentByHash(const std::string& hash, const juce::File& library_directory) {
  if (hash.empty())
    return {};
  auto entryIn = [&hash](const juce::File& folder) {
    const auto manifest = readInstrumentManifest(folder);
    const juce::File entry = manifest.valid && manifest.hash == juce::String(hash) ? fileBelow(folder, manifest.entry)
                                                                                     : juce::File();
    return entry.existsAsFile() ? entry : juce::File();
  };
  for (const auto& folder : contentOf(instrumentsDirectory(library_directory), juce::File::findDirectories)) {
    juce::File entry = entryIn(folder);
    if (entry == juce::File() && isLinkedInstrumentPack(folder)) {
      for (const auto& instrument : contentOf(folder, juce::File::findDirectories)) {
        if ((entry = entryIn(instrument)) != juce::File())
          break;
      }
    }
    if (entry != juce::File())
      return entry;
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
    if (manifest.valid && fileBelow(folder, manifest.entry) == entry_file && manifest.hash != juce::String(hash) &&
        links::writeRefusal(folder, library_directory.getParentDirectory(), false).isEmpty()) {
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
  // Reached through a link: left as it is, never rewritten where it leads.
  if (preset.isSymbolicLink() || links::writeRefusal(preset.getParentDirectory(), data_directory, false).isNotEmpty())
    return false;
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

  // What a move to another disk says of the links in the library, which it
  // does not make again there: the first few, by their paths in it.
  juce::String linksRefusal(const juce::StringArray& found) {
    if (found.size() == 1)
      return found[0] + " is a link. Move its target or remove the link, then try again.";
    juce::String list;
    if (found.size() <= 3)
      list = found.joinIntoString(", ", 0, found.size() - 1) + " and " + found[found.size() - 1];
    else
      list = found.joinIntoString(", ", 0, 3) + " and " + juce::String(found.size() - 3) + " more";
    return list + " are links. Move their targets or remove the links, then try again.";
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

  // The library holds no link (moveLibraryFiles checked): one that appears
  // meanwhile stops the copy. Atlas's own leftovers stay behind (staysBehind).
  CopyEnd copyLibrary(const juce::File& from, const juce::File& staging, const std::function<bool()>& cancelled,
                      const std::function<void(double)>& progress, CopiedFiles& copied, juce::String& error) {
    if (!staging.createDirectory()) {
      error = "Could not write to " + staging.getParentDirectory().getFullPathName();
      return CopyEnd::kFailed;
    }
    for (int pass = 0; pass < kMaxCopyPasses; ++pass) {
      juce::Array<juce::File> entries;
      from.findChildFiles(entries, juce::File::findFilesAndDirectories, true, "*", juce::File::FollowSymlinks::no);
      juce::int64 total = 0;
      if (pass == 0) {
        for (const auto& entry : entries) {
          if (!entry.isSymbolicLink() && !entry.isDirectory() && !staysBehind(entry.getRelativePathFrom(from)))
            total += entry.getSize();
        }
        const juce::int64 free_bytes = staging.getBytesFreeOnVolume();
        if (free_bytes > 0 && total > free_bytes) {
          error = "Not enough free space. The library takes " + juce::File::descriptionOfSizeInBytes(total) +
                  " and that disk has " + juce::File::descriptionOfSizeInBytes(free_bytes) + " free";
          return CopyEnd::kFailed;
        }
      }
      juce::int64 done = 0;
      int changes = 0;
      std::set<juce::String> present;
      for (const auto& entry : entries) {
        const juce::String relative = entry.getRelativePathFrom(from);
        if (staysBehind(relative))
          continue;
        const juce::File target = childNamed(staging, relative);
        if (entry.isSymbolicLink()) {
          error = linksRefusal({ relative });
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
    // On the same volume the folder is renamed, all at once, links and all.
    // `to` holds hidden files at most. Across volumes, or with a file of the
    // library open on Windows, the rename is refused and the library is
    // copied instead, which stops at a link rather than make it again there.
    // Judged where the rename acts: on `from` itself when it is a link.
    const bool same_volume =
        !copiesForTesting().load() && links::sameVolume(from.getParentDirectory(), to.getParentDirectory());
    if (!same_volume) {
      const juce::StringArray linked = links::linksIn(from);
      if (!linked.isEmpty())
        return fail(linksRefusal(linked));
    }
    if (to.isDirectory())
      to.deleteRecursively();
    if (copiesForTesting().load() || !from.moveFileTo(to)) {
      if (same_volume && (from.isSymbolicLink() || links::holdsLink(from)))
        return fail("Could not rename the library. Close the files open in it, then try again.");
      const juce::File staging = to.getSiblingFile(kMoveFolderPrefix + juce::Uuid().toString());
      recordJobFolder(staging, from);
      juce::String error;
      const CopyEnd copied = copyLibrary(from, staging, cancelled, progress, plan.copied, error);
      if (copied == CopyEnd::kDone && !staging.moveFileTo(to)) {
        staging.deleteRecursively();
        forgetJobFolder(staging, from);
        return fail("Could not create " + to.getFullPathName());
      }
      // Renamed into place, or removed now unless Atlas is closing: then at the next start.
      if (copied == CopyEnd::kDone || closing == nullptr || !closing->load()) {
        staging.deleteRecursively();
        forgetJobFolder(staging, from);
      }
      if (copied == CopyEnd::kDone)
        carryLeftovers(from, to);
      if (copied != CopyEnd::kDone) {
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

  // Removes the folder a copy moved out of, unless a file or link there is
  // not one copied (a save or a download after the last pass): then it stays.
  // It is renamed first, on its own volume, so it stops being a library at
  // once, and listed in the new library's leftovers before, so what Atlas
  // closing (`stop`) leaves of it goes at the next start. One that can't be
  // renamed stays as it is. `old_folder` names what is left.
  void removeOldFolder(Relocation& result, const CopiedFiles& copied, const std::function<bool()>& stop = nullptr) {
    auto leave = [&result](const juce::File& folder) {
      result.old_folder_left = true;
      result.old_folder = folder;
    };
    for (const auto& entry : juce::RangedDirectoryIterator(result.from, true, "*", juce::File::findFiles,
                                                           juce::File::FollowSymlinks::no)) {
      const juce::File& file = entry.getFile();
      const juce::String relative = file.getRelativePathFrom(result.from);
      // Atlas's own leftovers were not copied: they go with the old folder.
      if (!file.isSymbolicLink() && (isHiddenName(file.getFileName()) || staysBehind(relative)))
        continue;
      const auto found = copied.find(relative);
      if (file.isSymbolicLink() || found == copied.end() || !(found->second == Stamp(file)))
        return leave(result.from);
    }
    const juce::File old = result.from.getSiblingFile(kOldFolderPrefix + juce::Uuid().toString());
    recordJobFolder(old, result.to);
    if (!result.from.moveFileTo(old)) {
      forgetJobFolder(old, result.to);
      return leave(result.from);
    }
    if (deleteStoppably(old, stop))
      forgetJobFolder(old, result.to);
    else if (!(stop && stop()))
      leave(old);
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

  // On the job's own thread, once for each set of job threads (Atlas closing
  // and opening again in one host makes a new one): Atlas closing stops it.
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
  const juce::File mapped = mappedFromPreviousLocation(file).value_or(file);
  if (mapped.exists())
    return mapped;
  const juce::File moved = movedInstrumentPath(mapped, LoadSave::getDataDirectory());
  return moved.exists() ? moved : file;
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
