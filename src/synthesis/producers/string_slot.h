// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include "string/string_voice.h"

#include <cstdint>
#include <memory>

namespace vital {
  // The String state of one oscillator slot, shared by every voice copy of
  // its module: the body impulse response the strings are excited through.
  class StringSlot {
    public:
      // Message thread, holding the engine's lock. Notes that started on the
      // body before this one finish reading it; older bodies stop. The caller
      // keeps copies of body() and retired() to free them outside the lock.
      void setBody(std::shared_ptr<const atlas::string_synth::Body> body) {
        retired_ = std::move(body_);
        body_ = std::move(body);
        ++generation_;
      }
      std::shared_ptr<const atlas::string_synth::Body> body() const { return body_; }
      std::shared_ptr<const atlas::string_synth::Body> retired() const { return retired_; }

      // ---- Audio thread ----
      uint32_t generation() const { return generation_; }
      // The body a note started at `generation` reads, or null.
      const atlas::string_synth::Body* bodyFor(uint32_t generation) const {
        if (generation == generation_)
          return body_.get();
        if (generation + 1 == generation_)
          return retired_.get();
        return nullptr;
      }

    private:
      std::shared_ptr<const atlas::string_synth::Body> body_;
      std::shared_ptr<const atlas::string_synth::Body> retired_;
      uint32_t generation_ = 0;
  };
} // namespace vital
