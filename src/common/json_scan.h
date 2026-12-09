// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

// Checks on JSON text before nlohmann json parses it. Header-only and
// standard library only, so the synthesis code can use it as well.

#include <cstddef>
#include <string_view>

namespace atlas::json_scan {
  // The parser recurses once per nested bracket with no limit, so text nested
  // deeper than this could overflow a thread's stack. No real preset, table,
  // IR or config nests more than about ten levels.
  constexpr int kMaxDepth = 100;

  // Where the JSON string whose opening quote is text[quote] closes, or npos:
  // the first quote no backslash escapes.
  inline size_t stringEnd(std::string_view text, size_t quote) {
    size_t end = quote + 1;
    while (end < text.size() && text[end] != '"')
      end += text[end] == '\\' ? 2 : 1;
    return end < text.size() ? end : std::string_view::npos;
  }

  // The parser keeps 16 bytes or more for every value, so a small file of
  // "[0,0,0,..." asks for many times its size. A real preset is a few long
  // strings: the largest hold about 50,000 values, and the preset index about
  // 11 per preset.
  constexpr size_t kMaxValues = 1 << 22;

  // False when text nests brackets deeper than maxDepth outside strings, or
  // holds more than maxValues values (counted by the commas and opening
  // brackets outside strings).
  inline bool withinLimits(std::string_view text, int maxDepth = kMaxDepth, size_t maxValues = kMaxValues) {
    int depth = 0;
    size_t values = 0;
    for (size_t i = 0; i < text.size(); ++i) {
      const char c = text[i];
      if (c == '"') {
        i = stringEnd(text, i);
        if (i == std::string_view::npos)
          return true;
      }
      else if (c == '[' || c == '{') {
        if (++depth > maxDepth || ++values > maxValues)
          return false;
      }
      else if (c == ',') {
        if (++values > maxValues)
          return false;
      }
      else if ((c == ']' || c == '}') && depth > 0)
        --depth;
    }
    return true;
  }

  // False when text nests brackets deeper than kMaxDepth outside strings.
  inline bool depthWithinLimit(std::string_view text) {
    return withinLimits(text, kMaxDepth, static_cast<size_t>(-1));
  }
}
