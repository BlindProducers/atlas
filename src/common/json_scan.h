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

  // False when text nests brackets deeper than kMaxDepth outside strings.
  inline bool depthWithinLimit(std::string_view text) {
    int depth = 0;
    for (size_t i = 0; i < text.size(); ++i) {
      const char c = text[i];
      if (c == '"') {
        i = stringEnd(text, i);
        if (i == std::string_view::npos)
          return true;
      }
      else if (c == '[' || c == '{') {
        if (++depth > kMaxDepth)
          return false;
      }
      else if ((c == ']' || c == '}') && depth > 0)
        --depth;
    }
    return true;
  }
}
