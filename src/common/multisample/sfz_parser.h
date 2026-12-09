// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "JuceHeader.h"
#include "multisample_instrument.h"

#include <functional>
#include <map>
#include <memory>
#include <string>
#include <vector>

namespace vital {
namespace multisample {

  // The most text one instrument may read, its main file and every include together.
  constexpr int64_t kMaxInstrumentTextBytes = 32ll << 20;
  // The longest path an instrument may name; longer ones are refused unread.
  constexpr size_t kMaxInstrumentPathBytes = 4096;
  // The error of a parse its options' `cancelled` stopped.
  constexpr const char* kCancelledError = "Loading was cancelled.";

  // Which files an instrument from other people may read: with folders
  // given, nothing outside them, followed through links. Without, any file.
  class PathPolicy {
    public:
      explicit PathPolicy(const std::vector<juce::File>& folders = {});
      bool allows(const juce::File& file) const;
      // A folder's entries by lower-cased name, listed once per parse for
      // paths whose case does not match. Listing stops at a budget for the
      // parse, past which a mismatched name is missing.
      const std::map<juce::String, juce::File>& listing(const juce::File& folder) const;

    private:
      std::vector<juce::File> folders_;
      std::vector<juce::File> real_folders_;
      mutable std::map<juce::String, std::map<juce::String, juce::File>> listings_;
      mutable size_t listed_entries_ = 0;
  };

  // Finds a file an instrument names: an override first, then each root in
  // order, then each root again ignoring case. Missing files resolve
  // against the first root. Returns no file for a path the policy refuses
  // or one that would reach another machine than a root's (as it will be
  // opened, ".." folded). A leading "~" is a name. Shared by the
  // SFZ and DecentSampler parsers.
  juce::File resolveInstrumentPath(const std::string& written, const std::vector<juce::File>& roots,
                                   const std::map<std::string, juce::File>& overrides, const PathPolicy& policy,
                                   bool* absolute = nullptr);
  bool isAbsoluteInstrumentPath(const std::string& path);
  // A plain file, not a folder, device or pipe, which a read could never finish.
  bool isRegularInstrumentFile(const juce::File& file);

  // Paths a parser refused, reported once as a warning, or as the error
  // when nothing else is left to play.
  struct RefusedPaths {
    int count = 0;
    std::string first;
    void add(const std::string& written);
    std::string text() const;
  };

  // Parses SFZ text into an Instrument whose regions name their sample files
  // but hold no audio yet (the loader decodes them). Supported opcodes and the
  // deliberate differences from other players are listed in README.atlas.md.
  class SfzParser {
    public:
      struct Options {
        // Folders that stand in for the main file's folder when resolving
        // #include and sample paths, tried in order (an edited working copy
        // first, then the extracted preset). Empty: the main file's folder.
        std::vector<juce::File> search_roots;
        // Paths as written in the file (after default_path, with forward
        // slashes) mapped to the file that replaces them.
        std::map<std::string, juce::File> path_overrides;
        // Folders every file the instrument reads must lie in (PathPolicy):
        // set for instruments in the cache or a library, which come from
        // other people. Empty: any file the user's own instrument names.
        std::vector<juce::File> confine_to;
        // DecentSampler: control values by Control::index, replacing the
        // file's own (the user turned a knob).
        std::map<int, double> control_values;
        // Asked now and then: true stops the parse with kCancelledError (the
        // slot moved on, or the plugin is closing).
        std::function<bool()> cancelled;
      };

      struct SampleReference {
        // Path as written (after default_path, forward slashes).
        std::string written;
        juce::File file;
        bool absolute = false;
        // A region plays it. DecentSampler samples that only disabled groups
        // and tags name are reported with `played` false: presets store and
        // hash them so that enabling the group later finds them, but the
        // loader does not decode them.
        bool played = true;
      };

      struct Result {
        std::shared_ptr<Instrument> instrument;
        // The main file first, then every included file, each once.
        std::vector<juce::File> text_files;
        // Every sample file the instrument names, each once, whether or not
        // a region plays it at the moment (see SampleReference::played).
        std::vector<SampleReference> samples;
        std::string error;
      };

      static Result parse(const juce::File& file, const Options& options = {});
      // Parses text as if it were the file `main_file` (tests).
      static Result parseText(const std::string& text, const juce::File& main_file, const Options& options = {});
  };
} // namespace multisample
} // namespace vital
