// SPDX-License-Identifier: GPL-3.0-or-later
#include "sfz_parser.h"
#include "multisample_container.h"
#include "load_save.h"

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <filesystem>
#include <iterator>
#include <limits>
#include <set>

namespace vital {
namespace multisample {

  namespace {
    bool isAbsolutePath(const std::string& path) {
      if (path.empty())
        return false;
      if (path[0] == '/')
        return true;
      return path.size() > 2 && std::isalpha(static_cast<unsigned char>(path[0])) && path[1] == ':' && path[2] == '/';
    }

    // Whether opening `file` would reach a machine other than the one `root`
    // is on: a path the instrument names may stay on the share its own folder
    // is on, but never lead to another. Decided on the path as it will be
    // opened, after ".." and doubled separators are folded.
    bool reachesOtherMachine(const juce::File& file, const juce::File& root) {
      const juce::String share = container::shareRoot(file.getFullPathName());
      return share.isNotEmpty() &&
             (root == juce::File() || !share.equalsIgnoreCase(container::shareRoot(root.getFullPathName())));
    }

    // Retries a missing relative path matching each component without case.
    juce::File findIgnoringCase(const juce::File& root, const std::string& relative, const PathPolicy& policy) {
      juce::File current = root;
      juce::StringArray parts = juce::StringArray::fromTokens(juce::String(relative), "/", "");
      for (const juce::String& part : parts) {
        if (part.isEmpty() || part == ".")
          continue;
        if (part == "..") {
          current = current.getParentDirectory();
          if (reachesOtherMachine(current, root))
            return {};
          continue;
        }
        // Literally: a part named "~" is a name, not a home folder.
        juce::File exact = current.getChildFile("./" + part);
        if (reachesOtherMachine(exact, root))
          return {};
        current = policy.exists(exact) ? exact : policy.findIgnoringCase(current, part);
        if (current == juce::File())
          return {};
      }
      return current;
    }


    bool isSfzText(const juce::File& file) {
      return file.hasFileExtension("sfz;sfzh");
    }

    juce::File realPath(const juce::File& file) {
      std::error_code code;
      const std::filesystem::path path =
          std::filesystem::weakly_canonical(std::filesystem::u8path(file.getFullPathName().toStdString()), code);
      return code ? juce::File() : juce::File(juce::String::fromUTF8(path.u8string().c_str()));
    }
  } // namespace

  PathPolicy::PathPolicy(const std::vector<juce::File>& folders) : folders_(folders) {
    for (const juce::File& folder : folders_)
      real_folders_.push_back(realPath(folder));
  }

  bool PathPolicy::allows(const juce::File& file) const {
    if (folders_.empty())
      return true;
    // Inside by name first, so nothing outside is ever looked at on disk;
    // then by real path, so a link in the folder cannot lead out of it.
    bool inside = false;
    for (const juce::File& folder : folders_)
      inside = inside || file.isAChildOf(folder);
    if (!inside)
      return false;
    // An entry listed as plain under this exact name, or one in a folder
    // that is not there, is where its folder really is. Anything else (a
    // link, a name the listing spells in another case or Unicode form, one
    // past the listing budget) is looked up itself.
    const juce::File parent = file.getParentDirectory();
    const juce::String name = file.getFileName();
    const Listing& entries = listing(parent);
    const auto entry = entries.plain.find(name);
    const bool plain = entry != entries.plain.end() ? entry->second : entries.folder_missing;
    const juce::File real_parent = plain ? realFolder(parent) : juce::File();
    const juce::File real = real_parent != juce::File() ? real_parent.getChildFile("./" + name) : realPath(file);
    for (const juce::File& folder : real_folders_) {
      if (real != juce::File() && folder != juce::File() && real.isAChildOf(folder))
        return true;
    }
    return false;
  }

  bool PathPolicy::exists(const juce::File& file) const {
    // A name not listed may still be there in another Unicode form, which
    // the file system matches.
    const Listing& entries = listing(file.getParentDirectory());
    return entries.plain.count(file.getFileName()) > 0 || (!entries.folder_missing && file.exists());
  }

  juce::File PathPolicy::findIgnoringCase(const juce::File& folder, const juce::String& name) const {
    const Listing& entries = listing(folder);
    const auto entry = entries.by_lower_case.find(name.toLowerCase());
    return entry == entries.by_lower_case.end() ? juce::File() : folder.getChildFile("./" + entry->second);
  }

  const PathPolicy::Listing& PathPolicy::listing(const juce::File& folder) const {
    // Entries one parse may list: about 64 MB of names.
    constexpr size_t kMaxListedEntries = 1 << 18;
    const juce::String key = folder.getFullPathName();
    auto found = listings_.find(key);
    if (found != listings_.end())
      return found->second;
    Listing& entries = listings_[key];
    if (listed_entries_ >= kMaxListedEntries)
      return entries;
    std::error_code code;
    std::filesystem::directory_iterator iterator(std::filesystem::u8path(key.toStdString()),
                                                 std::filesystem::directory_options::skip_permission_denied, code);
    for (; !code && iterator != std::filesystem::directory_iterator(); iterator.increment(code)) {
      if (++listed_entries_ > kMaxListedEntries)
        return entries;
      // The type comes with the listing; nothing else is read.
      std::error_code type_code;
      const auto type = iterator->symlink_status(type_code).type();
      const juce::String name = juce::String::fromUTF8(iterator->path().filename().u8string().c_str());
      entries.plain.emplace(name, !type_code && (type == std::filesystem::file_type::regular ||
                                                 type == std::filesystem::file_type::directory));
      entries.by_lower_case.emplace(name.toLowerCase(), name);
    }
    entries.folder_missing = code == std::errc::no_such_file_or_directory;
    entries.complete = !code || entries.folder_missing;
    return entries;
  }

  juce::File PathPolicy::realFolder(const juce::File& folder) const {
    const juce::String key = folder.getFullPathName();
    auto found = real_paths_.find(key);
    if (found == real_paths_.end())
      found = real_paths_.emplace(key, realPath(folder)).first;
    return found->second;
  }

  bool isAbsoluteInstrumentPath(const std::string& path) {
    return isAbsolutePath(path);
  }

  bool isRegularInstrumentFile(const juce::File& file) {
    std::error_code code;
    return std::filesystem::is_regular_file(std::filesystem::u8path(file.getFullPathName().toStdString()), code);
  }

  juce::File resolveInstrumentPath(const std::string& written, const std::vector<juce::File>& roots,
                                   const std::map<std::string, juce::File>& overrides, const PathPolicy& policy,
                                   bool* absolute) {
    if (absolute)
      *absolute = false;
    auto override_entry = overrides.find(written);
    if (override_entry != overrides.end())
      return policy.allows(override_entry->second) ? override_entry->second : juce::File();
    if (written.size() > kMaxInstrumentPathBytes)
      return {};
    // A leading "~" is a name in the folder (getChildFile is literal), not
    // a home folder. A path may stay on a root's share, but reach no other.
    if (isAbsolutePath(written)) {
      if (absolute)
        *absolute = true;
      const juce::File file { juce::String(written) };
      const bool on_own_share = std::any_of(roots.begin(), roots.end(), [&file](const juce::File& root) {
        return !reachesOtherMachine(file, root);
      });
      return on_own_share && policy.allows(file) ? file : juce::File();
    }
    // Only roots the path stays allowed under are looked in.
    std::vector<juce::File> allowed_roots;
    std::vector<juce::File> candidates;
    for (const juce::File& root : roots) {
      const juce::File candidate = root.getChildFile(juce::String(written));
      if (reachesOtherMachine(candidate, root) || !policy.allows(candidate))
        continue;
      if (policy.exists(candidate))
        return candidate;
      allowed_roots.push_back(root);
      candidates.push_back(candidate);
    }
    for (const juce::File& root : allowed_roots) {
      const juce::File candidate = findIgnoringCase(root, written, policy);
      if (candidate != juce::File() && policy.allows(candidate))
        return candidate;
    }
    return candidates.empty() ? juce::File() : candidates.front();
  }

  void RefusedPaths::add(const std::string& written) {
    if (count++ == 0)
      first = written;
  }

  std::string RefusedPaths::text() const {
    if (count == 1)
      return "Refused unsafe path " + first;
    return "Refused " + std::to_string(count) + " unsafe paths, such as " + first;
  }

  namespace {
    constexpr int kMaxIncludeDepth = 32;
    // Bounds on what one parse may do, past which it fails with kTooLargeError.
    // Includes count every time a file is read: nested includes can repeat one file endlessly.
    constexpr int kMaxIncludes = 4096;
    // The text #define values add on expansion.
    constexpr size_t kMaxExpandedBytes = 16 << 20;
    // Bytes of definition names compared while looking for defines to expand.
    constexpr size_t kMaxExpandWork = size_t(1) << 30;
    // Opcodes applied to regions: each region applies those of its global, master and group.
    constexpr size_t kMaxAppliedOpcodes = size_t(1) << 24;
    // Applying an opcode reads at most this much of a short name or value;
    // the opcode count bounds that work.
    constexpr size_t kShortOpcodeBytes = 64;
    // Longer names and values, which applying may copy whole, and
    // default_path, joined to every sample path: their bytes over all
    // regions. Inherited header text counts once per region.
    constexpr size_t kMaxAppliedBytes = size_t(64) << 20;
    // An opcode name longer than any real one is ignored.
    constexpr size_t kMaxOpcodeNameBytes = 256;
    // How often the parse asks whether it was cancelled.
    constexpr unsigned kCancelCheckInterval = 256;

    struct Opcode {
      std::string name;
      std::string value;
    };
    using OpcodeList = std::vector<Opcode>;

    bool isSpace(char c) {
      return c == ' ' || c == '\t' || c == '\r' || c == '\n' || c == '\f' || c == '\v';
    }

    bool isNameChar(char c) {
      return std::isalnum(static_cast<unsigned char>(c)) || c == '_' || c == '$';
    }

    std::string trim(const std::string& text) {
      size_t start = 0;
      size_t end = text.size();
      while (start < end && isSpace(text[start]))
        start++;
      while (end > start && isSpace(text[end - 1]))
        end--;
      return text.substr(start, end - start);
    }

    std::string lower(std::string text) {
      for (char& c : text)
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      return text;
    }

    std::string normalizeSlashes(std::string path) {
      std::replace(path.begin(), path.end(), '\\', '/');
      return path;
    }

    double toNumber(const std::string& text) {
      // No number needs more; a long value is not copied whole.
      return juce::String(text.substr(0, 64)).trim().getDoubleValue();
    }

    int toInt(const std::string& text) {
      return static_cast<int>(std::lround(toNumber(text)));
    }

    // "amplitude_oncc70" with prefix "amplitude_oncc" gives 70.
    bool matchNumbered(const std::string& name, const char* prefix, int& number) {
      const size_t length = std::char_traits<char>::length(prefix);
      if (name.size() <= length || name.compare(0, length, prefix) != 0)
        return false;
      for (size_t i = length; i < name.size(); ++i) {
        if (!std::isdigit(static_cast<unsigned char>(name[i])))
          return false;
      }
      number = std::atoi(name.c_str() + length);
      return true;
    }

    class Parser {
      public:
        Parser(const juce::File& main_file, const SfzParser::Options& options) :
            main_file_(main_file), options_(options), policy_(options.confine_to) {
          if (options_.search_roots.empty())
            roots_.push_back(main_file.getParentDirectory());
          else
            roots_ = options_.search_roots;
          result_.instrument = std::make_shared<Instrument>();
          result_.instrument->format = "sfz";
          result_.instrument->name = main_file.getFileNameWithoutExtension().toStdString();
          result_.instrument->source_path = main_file.getFullPathName().toStdString();
          for (float& value : result_.instrument->cc_defaults)
            value = 0.0f;
        }

        SfzParser::Result run(const std::string* text) {
          if (text != nullptr) {
            result_.text_files.push_back(main_file_);
            if (addText(text->size()))
              parseText(*text, 0);
          }
          else
            parseFile(main_file_, 0);
          finishRegion();
          if (failed())
            return std::move(result_);
          finishCurve();
          resolveCurves();

          Instrument& instrument = *result_.instrument;
          for (const auto& unsupported : unsupported_) {
            instrument.warnings.push_back("Ignored opcode " + unsupported.first + " (" +
                                          std::to_string(unsupported.second) + " uses)");
          }
          for (const auto& header : ignored_headers_)
            instrument.warnings.push_back("Ignored <" + header + "> blocks");
          if (refused_.count > 0)
            instrument.warnings.push_back(refused_.text());
          if (instrument.regions.empty())
            result_.error = refused_.count > 0 ? refused_.text() : "The SFZ file has no regions.";
          return std::move(result_);
        }

      private:
        enum class Level { kNone, kControl, kGlobal, kMaster, kGroup, kRegion, kCurve, kIgnored };

        juce::File resolve(const std::string& written, bool* absolute = nullptr) const {
          return resolveInstrumentPath(written, roots_, options_.path_overrides, policy_, absolute);
        }

        bool failed() const { return !result_.error.empty(); }

        void fail() {
          if (result_.error.empty())
            result_.error = kTooLargeError;
        }

        // Fails the parse once its options say it was cancelled.
        bool stopped() {
          if (!failed() && options_.cancelled && ++cancel_checks_ % kCancelCheckInterval == 0 && options_.cancelled())
            result_.error = kCancelledError;
          return failed();
        }

        // Counts text read against the instrument's limit.
        bool addText(int64_t bytes) {
          text_bytes_ += bytes;
          if (text_bytes_ <= kMaxInstrumentTextBytes)
            return true;
          fail();
          return false;
        }

        void parseFile(const juce::File& file, int depth) {
          if (failed())
            return;
          const juce::String path = file.getFullPathName();
          if (depth > kMaxIncludeDepth) {
            result_.instrument->warnings.push_back("Includes nested too deeply at " + path.toStdString());
            return;
          }
          if (include_stack_.count(path)) {
            result_.instrument->warnings.push_back("Circular include of " + path.toStdString());
            return;
          }
          if (!isRegularInstrumentFile(file)) {
            if (depth == 0)
              result_.error = "Cannot open " + path.toStdString();
            else
              result_.instrument->missing_files.push_back(path.toStdString());
            return;
          }
          const int64_t size = file.getSize();
          if ((depth > 0 && ++includes_ > kMaxIncludes) || !addText(size))
            return fail();

          bool seen = false;
          for (const juce::File& existing : result_.text_files)
            seen = seen || existing == file;
          if (!seen)
            result_.text_files.push_back(file);

          include_stack_.insert(path);
          // Read within the limit, whatever the file grew to since its size was
          // counted. Text that is not UTF-8 is read as Windows-1252, which can
          // grow it.
          std::string bytes;
          if (!LoadSave::readFileBytes(file, kMaxInstrumentTextBytes, bytes))
            return fail();
          const std::string text =
              juce::MemoryInputStream(bytes.data(), bytes.size(), false).readEntireStreamAsString().toStdString();
          bytes = {};
          if (addText(static_cast<int64_t>(text.size()) - size))
            parseText(text, depth);
          include_stack_.erase(path);
        }

        std::string expand(const std::string& text) {
          if (text.find('$') == std::string::npos || defines_.empty() || failed())
            return text;
          std::string result;
          size_t i = 0;
          while (i < text.size()) {
            if (text[i] == '$') {
              // Every definition is compared at each '$': bound that work as
              // well as the text the replacements add.
              expand_work_ += define_name_bytes_;
              if (expand_work_ > kMaxExpandWork || stopped()) {
                fail();
                return {};
              }
              // Longest matching definition wins ($kick before $k).
              size_t best = 0;
              const std::string* replacement = nullptr;
              for (const auto& define : defines_) {
                const std::string& name = define.first;
                if (name.size() > best && text.compare(i, name.size(), name) == 0) {
                  best = name.size();
                  replacement = &define.second;
                }
              }
              if (replacement != nullptr) {
                expanded_bytes_ += replacement->size();
                if (expanded_bytes_ > kMaxExpandedBytes) {
                  fail();
                  return {};
                }
                result += *replacement;
                i += best;
                continue;
              }
            }
            result += text[i++];
          }
          return result;
        }

        void parseText(const std::string& text, int depth) {
          const size_t size = text.size();
          size_t i = 0;
          auto skipLine = [&] {
            while (i < size && text[i] != '\n')
              i++;
          };

          while (i < size && !stopped()) {
            const char c = text[i];
            if (isSpace(c)) {
              i++;
              continue;
            }
            if (c == '/' && i + 1 < size && text[i + 1] == '/') {
              skipLine();
              continue;
            }
            if (c == '/' && i + 1 < size && text[i + 1] == '*') {
              const size_t end = text.find("*/", i + 2);
              i = end == std::string::npos ? size : end + 2;
              continue;
            }
            if (c == '#') {
              size_t word_end = i + 1;
              while (word_end < size && std::isalpha(static_cast<unsigned char>(text[word_end])))
                word_end++;
              const std::string directive = text.substr(i + 1, word_end - i - 1);
              i = word_end;
              if (directive == "define") {
                while (i < size && (text[i] == ' ' || text[i] == '\t'))
                  i++;
                size_t name_start = i;
                while (i < size && !isSpace(text[i]))
                  i++;
                const std::string name = text.substr(name_start, i - name_start);
                size_t value_start = i;
                skipLine();
                std::string value = text.substr(value_start, i - value_start);
                const size_t comment = value.find("//");
                if (comment != std::string::npos)
                  value = value.substr(0, comment);
                if (!name.empty() && name[0] == '$') {
                  std::string expanded = expand(trim(value));
                  auto define = defines_.find(name);
                  if (define == defines_.end()) {
                    defines_.emplace(name, std::move(expanded));
                    define_name_bytes_ += name.size();
                  }
                  else
                    define->second = std::move(expanded);
                }
              }
              else if (directive == "include") {
                while (i < size && (text[i] == ' ' || text[i] == '\t'))
                  i++;
                if (i < size && text[i] == '"') {
                  const size_t close = text.find('"', i + 1);
                  if (close == std::string::npos) {
                    skipLine();
                    continue;
                  }
                  const std::string written = normalizeSlashes(expand(text.substr(i + 1, close - i - 1)));
                  i = close + 1;
                  // Only SFZ text is read, since every file read is stored in
                  // the presets that use the instrument. A link could lead
                  // from an SFZ name to any file, so both must be SFZ text.
                  juce::File file = resolve(written);
                  if (!isSfzText(file) || !isSfzText(realPath(file)))
                    file = juce::File();
                  if (file == juce::File())
                    refused_.add(written);
                  else
                    parseFile(file, depth + 1);
                }
                else
                  skipLine();
              }
              else
                skipLine();
              continue;
            }
            if (c == '<') {
              const size_t close = text.find('>', i + 1);
              if (close == std::string::npos)
                break;
              header(lower(trim(text.substr(i + 1, close - i - 1))));
              i = close + 1;
              continue;
            }

            // name=value. A value runs to the end of the line, a header, a
            // comment, or the next "name=" (sample names may contain spaces).
            size_t name_start = i;
            while (i < size && text[i] != '=' && !isSpace(text[i]) && text[i] != '<')
              i++;
            const size_t name_end = i;
            // "volume = -3": spaces (not line breaks) may stand around the '='.
            while (i < size && (text[i] == ' ' || text[i] == '\t') && name_end > name_start)
              i++;
            if (i >= size || text[i] != '=' || name_end == name_start) {
              if (i < size && text[i] == '=')
                i++;
              continue;
            }
            const std::string name = expand(text.substr(name_start, name_end - name_start));
            i++;
            const size_t value_start = i;
            // One pass, so that a long line of opcodes is not scanned to its end once per opcode.
            auto endsValue = [&](size_t p) {
              return text[p] == '\n' || text[p] == '\r' || text[p] == '<' ||
                     (text[p] == '/' && p + 1 < size && text[p + 1] == '/');
            };
            size_t value_end = value_start;
            while (value_end < size && !endsValue(value_end)) {
              if (!isSpace(text[value_end])) {
                value_end++;
                continue;
              }
              size_t k = value_end;
              while (k < size && isSpace(text[k]) && !endsValue(k))
                k++;
              size_t next_name_end = k;
              while (next_name_end < size && isNameChar(text[next_name_end]))
                next_name_end++;
              size_t equals = next_name_end;
              while (equals < size && (text[equals] == ' ' || text[equals] == '\t'))
                equals++;
              if (next_name_end > k && equals < size && text[equals] == '=')
                break;
              value_end = k;
            }
            const std::string value = expand(trim(text.substr(value_start, value_end - value_start)));
            i = value_end;
            opcode(lower(name), value);
          }
        }

        void header(const std::string& name) {
          finishRegion();
          finishCurve();
          if (name == "curve") {
            level_ = Level::kCurve;
            curve_index_ = -1;
            curve_points_.clear();
          }
          else if (name == "control") {
            level_ = Level::kControl;
          }
          else if (name == "global") {
            level_ = Level::kGlobal;
            global_.clear();
            master_.clear();
            group_.clear();
          }
          else if (name == "master") {
            level_ = Level::kMaster;
            master_.clear();
            group_.clear();
          }
          else if (name == "group") {
            level_ = Level::kGroup;
            group_.clear();
          }
          else if (name == "region") {
            level_ = Level::kRegion;
            region_.clear();
            in_region_ = true;
          }
          else {
            level_ = Level::kIgnored;
            ignored_headers_.insert(name);
          }
        }

        void opcode(const std::string& name, const std::string& value) {
          if (name.size() > kMaxOpcodeNameBytes) {
            unsupported("(overlong opcode name)");
            return;
          }
          switch (level_) {
            case Level::kControl:
              controlOpcode(name, value);
              break;
            case Level::kGlobal:
              global_.push_back({ name, value });
              break;
            case Level::kMaster:
              master_.push_back({ name, value });
              break;
            case Level::kGroup:
              group_.push_back({ name, value });
              break;
            case Level::kRegion:
              region_.push_back({ name, value });
              break;
            case Level::kNone:
              // Opcodes before any header behave like <global> ones.
              global_.push_back({ name, value });
              break;
            case Level::kCurve: {
              int number = 0;
              if (name == "curve_index")
                curve_index_ = toInt(value);
              else if (matchNumbered(name, "v", number) && number >= 0 && number < kNumCcs)
                curve_points_[number] = static_cast<float>(toNumber(value));
              else
                unsupported(name);
              break;
            }
            case Level::kIgnored:
              break;
          }
        }

        // A <curve>: points between those given are interpolated, and the
        // ends are 0 and 1 unless given.
        void finishCurve() {
          if (level_ != Level::kCurve || curve_index_ < 0)
            return;
          std::map<int, float> points = curve_points_;
          points.emplace(0, 0.0f);
          points.emplace(kNumCcs - 1, 1.0f);
          std::array<float, kNumCcs> table {};
          for (int i = 0; i < kNumCcs; ++i) {
            // The ends are always present, so a point at or after i exists and one before it when it is past i.
            const auto after = points.lower_bound(i);
            if (after->first == i) {
              table[static_cast<size_t>(i)] = after->second;
              continue;
            }
            const auto before = std::prev(after);
            const float t = static_cast<float>(i - before->first) / static_cast<float>(after->first - before->first);
            table[static_cast<size_t>(i)] = before->second + t * (after->second - before->second);
          }
          user_curves_[curve_index_] = table;
          curve_index_ = -1;
        }

        // SFZ's built-in curves: 0 linear, 1 bipolar, 2 inverted, 3 inverted
        // bipolar, 4 squared, 5 square root, 6 inverted square root.
        static bool builtInCurve(int index, std::array<float, kNumCcs>& table) {
          if (index < 0 || index > 6)
            return false;
          for (int i = 0; i < kNumCcs; ++i) {
            const float x = static_cast<float>(i) / (kNumCcs - 1);
            const float values[] = { x, 2.0f * x - 1.0f, 1.0f - x, 1.0f - 2.0f * x, x * x, std::sqrt(x),
                                     std::sqrt(1.0f - x) };
            table[static_cast<size_t>(i)] = values[index];
          }
          return true;
        }

        // Curve numbers on the CC modulations become indices into the
        // instrument's tables, holding only the curves in use.
        void resolveCurves() {
          Instrument& instrument = *result_.instrument;
          std::map<int, int> slots;
          int unknown = 0;
          auto resolve = [&](std::vector<CcMod>& mods) {
            for (CcMod& mod : mods) {
              if (mod.curve < 0)
                continue;
              auto known = slots.find(mod.curve);
              if (known == slots.end()) {
                std::array<float, kNumCcs> table {};
                auto user = user_curves_.find(mod.curve);
                if (user != user_curves_.end())
                  table = user->second;
                else if (!builtInCurve(mod.curve, table)) {
                  unknown++;
                  mod.curve = -1;
                  continue;
                }
                instrument.curve_tables.push_back(table);
                known = slots.emplace(mod.curve, static_cast<int>(instrument.curve_tables.size()) - 1).first;
              }
              mod.curve = known->second;
            }
          };
          for (Region& region : instrument.regions) {
            for (auto* mods : { &region.amplitude_cc, &region.volume_cc, &region.pan_cc, &region.ampeg_cc.delay,
                                &region.ampeg_cc.start, &region.ampeg_cc.attack, &region.ampeg_cc.hold,
                                &region.ampeg_cc.decay, &region.ampeg_cc.sustain, &region.ampeg_cc.release })
              resolve(*mods);
          }
          if (unknown > 0)
            instrument.warnings.push_back("Undefined curves were read as linear (" + std::to_string(unknown) + " uses)");
        }

        void controlOpcode(const std::string& name, const std::string& value) {
          Instrument& instrument = *result_.instrument;
          int number = 0;
          if (name == "default_path")
            default_path_ = normalizeSlashes(value);
          else if (name == "note_offset")
            note_offset_ = toInt(value);
          else if (name == "octave_offset")
            octave_offset_ = toInt(value);
          else if (matchNumbered(name, "set_cc", number)) {
            if (number >= 0 && number < kNumCcs)
              instrument.cc_defaults[number] = static_cast<float>(std::max(0.0, std::min(127.0, toNumber(value))));
          }
          else if (matchNumbered(name, "set_hdcc", number)) {
            if (number >= 0 && number < kNumCcs)
              instrument.cc_defaults[number] = static_cast<float>(std::max(0.0, std::min(1.0, toNumber(value))) * 127.0);
          }
          else if (matchNumbered(name, "label_cc", number))
            instrument.cc_labels[number] = value;
          else if (name == "sw_default")
            instrument.sw_default = key(value, -1);
          else if (name.rfind("label_key", 0) == 0 || name == "hint_ram_based" || name.rfind("hint_", 0) == 0)
            return;
          else
            unsupported(name);
        }

        int key(const std::string& value, int fallback) const {
          const int parsed = parseKey(value, std::numeric_limits<int>::min());
          if (parsed == std::numeric_limits<int>::min())
            return fallback;
          if (parsed < 0)
            return parsed;
          return parsed + note_offset_ + 12 * octave_offset_;
        }

        void unsupported(const std::string& name) {
          // Count by family: "eq1_gain_oncc77" and "eq2_gain_oncc80" are one entry.
          std::string family;
          for (char c : name) {
            if (!std::isdigit(static_cast<unsigned char>(c)))
              family += c;
            else if (family.empty() || family.back() != 'N')
              family += 'N';
          }
          unsupported_[family]++;
        }

        void finishRegion() {
          if (!in_region_)
            return;
          in_region_ = false;
          if (stopped())
            return;
          applied_opcodes_ += global_.size() + master_.size() + group_.size() + region_.size();
          applied_bytes_ += default_path_.size();
          for (const OpcodeList* list : { &global_, &master_, &group_, &region_ }) {
            for (const Opcode& op : *list) {
              for (const std::string* text : { &op.name, &op.value })
                applied_bytes_ += text->size() > kShortOpcodeBytes ? text->size() : 0;
            }
          }
          if (result_.instrument->regions.size() >= kMaxRegions || applied_opcodes_ > kMaxAppliedOpcodes ||
              applied_bytes_ > kMaxAppliedBytes)
            return fail();

          Region region;
          bool disabled = false;
          pending_curves_.clear();
          for (const OpcodeList* list : { &global_, &master_, &group_, &region_ }) {
            for (const Opcode& op : *list)
              apply(region, op.name, op.value, disabled);
          }
          // A curve may be named before its modulation: attach them now.
          for (const PendingCurve& pending : pending_curves_) {
            for (CcMod& mod : *pending.mods) {
              if (mod.cc == pending.cc)
                mod.curve = pending.curve;
            }
          }
          pending_curves_.clear();
          if (disabled || region.sample_path.empty())
            return;
          if (region.sample_path[0] == '*') {
            if (lower(region.sample_path) != "*silence") {
              unsupported("sample=" + region.sample_path);
              return;
            }
            region.silent = true;
            region.buildVelocityCurve();
            result_.instrument->regions.push_back(std::move(region));
            return;
          }

          const std::string written = default_path_ + region.sample_path;
          bool absolute = false;
          juce::File file = resolve(written, &absolute);
          if (file == juce::File()) {
            refused_.add(written);
            return;
          }
          region.sample_path = file.getFullPathName().toStdString();
          if (sample_files_.insert(file).second)
            result_.samples.push_back({ written, file, absolute });

          region.buildVelocityCurve();
          result_.instrument->regions.push_back(std::move(region));
        }

        void apply(Region& region, const std::string& name, const std::string& value, bool& disabled) {
          int number = 0;
          Instrument& instrument = *result_.instrument;

          if (name == "sample")
            region.sample_path = normalizeSlashes(value);
          else if (name == "lokey")
            region.lokey = key(value, region.lokey);
          else if (name == "hikey")
            region.hikey = key(value, region.hikey);
          else if (name == "key") {
            const int k = key(value, region.lokey);
            region.lokey = k;
            region.hikey = k;
            if (k >= 0)
              region.pitch_keycenter = static_cast<float>(k);
          }
          else if (name == "pitch_keycenter") {
            if (lower(value) == "sample")
              region.keycenter_from_sample = true;
            else {
              region.keycenter_from_sample = false;
              region.pitch_keycenter = static_cast<float>(key(value, static_cast<int>(region.pitch_keycenter)));
            }
          }
          else if (name == "lovel")
            region.lovel = toInt(value);
          else if (name == "hivel")
            region.hivel = toInt(value);
          else if (name == "lorand")
            region.lorand = static_cast<float>(toNumber(value));
          else if (name == "hirand")
            region.hirand = static_cast<float>(toNumber(value));
          else if (name == "seq_length")
            region.seq_length = std::max(1, toInt(value));
          else if (name == "seq_position")
            region.seq_position = std::max(1, toInt(value));
          else if (matchNumbered(name, "locc", number))
            setGate(region, number, static_cast<float>(toNumber(value)), true);
          else if (matchNumbered(name, "hicc", number))
            setGate(region, number, static_cast<float>(toNumber(value)), false);
          else if (matchNumbered(name, "lohdcc", number))
            setGate(region, number, static_cast<float>(toNumber(value) * 127.0), true);
          else if (matchNumbered(name, "hihdcc", number))
            setGate(region, number, static_cast<float>(toNumber(value) * 127.0), false);
          else if (matchNumbered(name, "on_locc", number) || matchNumbered(name, "start_locc", number)) {
            region.trigger = Trigger::kCc;
            region.on_cc = number;
            region.on_low = static_cast<float>(toNumber(value));
          }
          else if (matchNumbered(name, "on_hicc", number) || matchNumbered(name, "start_hicc", number)) {
            region.trigger = Trigger::kCc;
            region.on_cc = number;
            region.on_high = static_cast<float>(toNumber(value));
          }
          else if (name == "trigger") {
            const std::string mode = lower(value);
            if (mode == "release" || mode == "release_key")
              region.trigger = Trigger::kRelease;
            else if (mode == "first")
              region.trigger = Trigger::kFirst;
            else if (mode == "legato")
              region.trigger = Trigger::kLegato;
            else
              region.trigger = Trigger::kAttack;
          }
          else if (name == "sw_last")
            region.sw_last = key(value, -1);
          else if (name == "sw_lokey")
            region.sw_lokey = key(value, -1);
          else if (name == "sw_hikey")
            region.sw_hikey = key(value, -1);
          else if (name == "sw_default")
            instrument.sw_default = key(value, -1);
          else if (name == "group" || name == "polyphony_group")
            region.group = static_cast<int64_t>(toNumber(value));
          else if (name == "off_by" || name == "offby")
            region.off_by = static_cast<int64_t>(toNumber(value));
          else if (name == "off_mode") {
            const std::string mode = lower(value);
            region.off_mode = mode == "normal" ? OffMode::kNormal : mode == "time" ? OffMode::kTime : OffMode::kFast;
          }
          else if (name == "off_time") {
            region.off_mode = OffMode::kTime;
            region.off_time = static_cast<float>(std::max(0.0, toNumber(value)));
          }
          else if (name == "pitch_keytrack")
            region.pitch_keytrack = static_cast<float>(toNumber(value));
          else if (name == "tune" || name == "pitch")
            region.tune_cents = static_cast<float>(toNumber(value));
          else if (name == "transpose")
            region.transpose = toInt(value);
          else if (name == "volume" || name == "gain")
            region.volume_db = static_cast<float>(toNumber(value));
          else if (name == "amplitude")
            region.amplitude = static_cast<float>(toNumber(value) / 100.0);
          else if (name == "pan")
            region.pan = static_cast<float>(std::max(-100.0, std::min(100.0, toNumber(value))) / 100.0);
          else if (name == "width")
            region.width = static_cast<float>(std::max(-100.0, std::min(100.0, toNumber(value))) / 100.0);
          else if (name == "amp_veltrack")
            region.amp_veltrack = static_cast<float>(toNumber(value) / 100.0);
          else if (matchNumbered(name, "amp_velcurve_", number)) {
            auto existing = std::find_if(region.velocity_points.begin(), region.velocity_points.end(),
                                         [number](const std::pair<int, float>& p) { return p.first == number; });
            const float gain = static_cast<float>(toNumber(value));
            if (existing != region.velocity_points.end())
              existing->second = gain;
            else
              region.velocity_points.push_back({ number, gain });
          }
          else if (name == "offset")
            region.offset = std::max<int64_t>(0, static_cast<int64_t>(toNumber(value)));
          else if (name == "offset_random")
            region.offset_random = static_cast<float>(std::max(0.0, toNumber(value)));
          else if (name == "end") {
            // end is the last frame played; 0 or -1 silences the region.
            const int64_t end = static_cast<int64_t>(toNumber(value));
            disabled = end <= 0;
            region.end = end + 1;
          }
          else if (name == "delay")
            region.delay = static_cast<float>(std::max(0.0, toNumber(value)));
          else if (name == "loop_mode" || name == "loopmode") {
            const std::string mode = lower(value);
            region.loop_mode_set = true;
            if (mode == "one_shot")
              region.loop_mode = LoopMode::kOneShot;
            else if (mode == "loop_continuous")
              region.loop_mode = LoopMode::kContinuous;
            else if (mode == "loop_sustain")
              region.loop_mode = LoopMode::kSustain;
            else
              region.loop_mode = LoopMode::kNoLoop;
          }
          else if (name == "loop_start" || name == "loopstart") {
            region.loop_start = std::max<int64_t>(0, static_cast<int64_t>(toNumber(value)));
            region.loop_start_set = true;
          }
          else if (name == "loop_end" || name == "loopend") {
            region.loop_end = static_cast<int64_t>(toNumber(value)) + 1;
            region.loop_end_set = true;
          }
          else if (name == "rt_decay")
            region.rt_decay = static_cast<float>(std::max(0.0, toNumber(value)));
          else if (name == "ampeg_dynamic")
            region.ampeg_dynamic = toInt(value) != 0;
          else if (curveOpcode(region, name, value)) { }
          else if (applyEnvelope(region, name, value)) { }
          else if (matchNumbered(name, "amplitude_oncc", number) || matchNumbered(name, "amplitude_cc", number))
            addMod(region.amplitude_cc, number, static_cast<float>(toNumber(value) / 100.0));
          else if (matchNumbered(name, "volume_oncc", number) || matchNumbered(name, "gain_oncc", number) ||
                   matchNumbered(name, "gain_cc", number) || matchNumbered(name, "volume_cc", number))
            addMod(region.volume_cc, number, static_cast<float>(toNumber(value)));
          else if (matchNumbered(name, "pan_oncc", number) || matchNumbered(name, "pan_cc", number))
            addMod(region.pan_cc, number, static_cast<float>(toNumber(value) / 100.0));
          else if (name == "default_path" || name == "note_offset" || name == "octave_offset" ||
                   name.rfind("set_cc", 0) == 0 || name.rfind("label_cc", 0) == 0)
            controlOpcode(name, value);
          else
            unsupported(name);
        }

        static void setGate(Region& region, int cc, float value, bool low) {
          if (cc < 0 || cc >= kNumCcs)
            return;
          for (CcRange& gate : region.cc_gates) {
            if (gate.cc == cc) {
              (low ? gate.low : gate.high) = value;
              return;
            }
          }
          CcRange gate;
          gate.cc = cc;
          (low ? gate.low : gate.high) = value;
          region.cc_gates.push_back(gate);
        }

        static void addMod(std::vector<CcMod>& mods, int cc, float amount) {
          if (cc < 0 || cc >= kNumCcs)
            return;
          for (CcMod& mod : mods) {
            if (mod.cc == cc) {
              mod.amount = amount;
              return;
            }
          }
          mods.push_back({ cc, amount });
        }

        // "ampeg_release_curvecc64=11" names the curve of a CC modulation.
        bool curveOpcode(Region& region, const std::string& name, const std::string& value) {
          if (name.find("_curvecc") == std::string::npos)
            return false;
          static const std::pair<const char*, std::vector<CcMod> Region::*> kTargets[] = {
            { "amplitude_curvecc", &Region::amplitude_cc }, { "volume_curvecc", &Region::volume_cc },
            { "gain_curvecc", &Region::volume_cc }, { "pan_curvecc", &Region::pan_cc },
          };
          int number = 0;
          for (const auto& target : kTargets) {
            if (matchNumbered(name, target.first, number)) {
              pending_curves_.push_back({ &(region.*target.second), number, toInt(value) });
              return true;
            }
          }
          static const std::pair<const char*, std::vector<CcMod> EnvelopeCcMods::*> kStages[] = {
            { "ampeg_delay_curvecc", &EnvelopeCcMods::delay }, { "ampeg_start_curvecc", &EnvelopeCcMods::start },
            { "ampeg_attack_curvecc", &EnvelopeCcMods::attack }, { "ampeg_hold_curvecc", &EnvelopeCcMods::hold },
            { "ampeg_decay_curvecc", &EnvelopeCcMods::decay }, { "ampeg_sustain_curvecc", &EnvelopeCcMods::sustain },
            { "ampeg_release_curvecc", &EnvelopeCcMods::release },
          };
          for (const auto& stage : kStages) {
            if (matchNumbered(name, stage.first, number)) {
              pending_curves_.push_back({ &(region.ampeg_cc.*stage.second), number, toInt(value) });
              return true;
            }
          }
          return false;
        }

        bool applyEnvelope(Region& region, const std::string& name, const std::string& value) {
          if (name.rfind("ampeg_", 0) != 0)
            return false;
          struct Stage {
            const char* name;
            float Envelope::* value;
            std::vector<CcMod> EnvelopeCcMods::* mods;
            float scale;
          };
          static const Stage kStages[] = {
            { "delay", &Envelope::delay, &EnvelopeCcMods::delay, 1.0f },
            { "start", &Envelope::start, &EnvelopeCcMods::start, 0.01f },
            { "attack", &Envelope::attack, &EnvelopeCcMods::attack, 1.0f },
            { "hold", &Envelope::hold, &EnvelopeCcMods::hold, 1.0f },
            { "decay", &Envelope::decay, &EnvelopeCcMods::decay, 1.0f },
            { "sustain", &Envelope::sustain, &EnvelopeCcMods::sustain, 0.01f },
            { "release", &Envelope::release, &EnvelopeCcMods::release, 1.0f },
          };
          const std::string rest = name.substr(6);
          for (const Stage& stage : kStages) {
            const std::string stage_name = stage.name;
            if (rest == stage_name) {
              region.ampeg.*stage.value = static_cast<float>(toNumber(value)) * stage.scale;
              return true;
            }
            int number = 0;
            if (matchNumbered(rest, (stage_name + "_oncc").c_str(), number) ||
                matchNumbered(rest, (stage_name + "cc").c_str(), number)) {
              addMod(region.ampeg_cc.*stage.mods, number, static_cast<float>(toNumber(value)) * stage.scale);
              return true;
            }
          }
          return false;
        }

        juce::File main_file_;
        SfzParser::Options options_;
        PathPolicy policy_;
        std::vector<juce::File> roots_;
        SfzParser::Result result_;
        // Ordered as juce::File compares, without case where the system does.
        std::set<juce::File> sample_files_;
        RefusedPaths refused_;
        std::map<std::string, std::string> defines_;
        size_t define_name_bytes_ = 0;
        size_t expand_work_ = 0;
        size_t expanded_bytes_ = 0;
        int64_t text_bytes_ = 0;
        int includes_ = 0;
        size_t applied_opcodes_ = 0;
        std::set<juce::String> include_stack_;
        std::map<std::string, int> unsupported_;
        std::set<std::string> ignored_headers_;

        struct PendingCurve {
          std::vector<CcMod>* mods;
          int cc;
          int curve;
        };
        std::vector<PendingCurve> pending_curves_;
        int curve_index_ = -1;
        std::map<int, float> curve_points_;
        std::map<int, std::array<float, kNumCcs>> user_curves_;

        Level level_ = Level::kNone;
        bool in_region_ = false;
        OpcodeList global_;
        OpcodeList master_;
        OpcodeList group_;
        OpcodeList region_;
        size_t applied_bytes_ = 0;
        unsigned cancel_checks_ = 0;
        std::string default_path_;
        int note_offset_ = 0;
        int octave_offset_ = 0;
    };
  } // namespace

  SfzParser::Result SfzParser::parse(const juce::File& file, const Options& options) {
    Parser parser(file, options);
    return parser.run(nullptr);
  }

  SfzParser::Result SfzParser::parseText(const std::string& text, const juce::File& main_file,
                                         const Options& options) {
    Parser parser(main_file, options);
    return parser.run(&text);
  }
} // namespace multisample
} // namespace vital
