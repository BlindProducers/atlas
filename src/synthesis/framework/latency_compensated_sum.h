#pragma once

#include "operators.h"

#include <algorithm>
#include <cstring>
#include <memory>
#include <vector>

namespace vital {
  // Align parallel paths before summing them. Start with room for a rack of
  // serial effects. Splitters can make a path longer, so grow just the lines
  // that need it. With `reserve_now` false, a line gets its initial history
  // the first time it needs a delay (reserveNeededHistory, off the audio
  // thread): most patches never do, and Windows charges even untouched memory
  // to the system. Only the currently required delay is read/written. Invalid
  // history is represented by a count, avoiding large clears on the audio thread.
  class LatencyCompensatedSum : public VariableAdd {
    public:
      LatencyCompensatedSum(int inputs, int maximum_delay, bool reserve_now = true) :
          VariableAdd(inputs), lines_(inputs) {
        for (auto& line : lines_) {
          line.capacity = maximum_delay;
          if (reserve_now && maximum_delay > 0)
            line.history.reset(new float[static_cast<size_t>(maximum_delay) * poly_float::kSize]);
        }
      }

      Processor* clone() const override { VITAL_ASSERT(false); return nullptr; }

      // Whether a line needs a delay it has no history for yet; until it has,
      // it passes its input through undelayed.
      bool needsHistory() const {
        for (const auto& line : lines_)
          if (line.needsHistory()) return true;
        return false;
      }
      // Allocates; call with processing stopped or the callback lock held, or offline.
      void reserveNeededHistory() {
        for (auto& line : lines_) {
          if (!line.needsHistory()) continue;
          const int capacity = std::max(line.capacity, line.wanted);
          line.history.reset(new float[static_cast<size_t>(capacity) * poly_float::kSize]);
          line.capacity = capacity;
          line.position = line.valid = 0;
        }
      }

      // Negative latency denotes a disconnected input. Returns the latency at
      // the sum output, in samples at this processor's effective sample rate.
      int setInputLatencies(const int* latencies) {
        int maximum = 0;
        for (size_t i = 0; i < lines_.size(); ++i)
          maximum = std::max(maximum, latencies[i]);
        for (size_t i = 0; i < lines_.size(); ++i) {
          auto& line = lines_[i];
          const bool connected = latencies[i] >= 0;
          int delay = connected ? maximum - latencies[i] : 0;
          line.wanted = delay;
          // A realtime edit can arrive before the reservation.
          delay = line.history ? std::min(delay, line.capacity) : 0;
          if (line.delay != delay || line.connected != connected) {
            line.position = line.valid = 0;
            line.delay = delay;
            line.connected = connected;
          }
        }
        return maximum;
      }

      void hardReset() override {
        for (auto& line : lines_)
          line.position = line.valid = 0;
      }

      void process(int samples) override {
        auto* destination = output()->buffer;
        bool empty = true;
        for (size_t i = 0; i < lines_.size(); ++i) {
          auto& line = lines_[i];
          if (!line.connected) continue;
          const auto* source = input(static_cast<int>(i))->source->buffer;
          if (line.delay == 0) {
            if (empty)
              utils::copyBuffer(destination, source, samples);
            else
              utils::addBuffers(destination, destination, source, samples);
          }
          else {
            if (empty) utils::zeroBuffer(destination, samples);
            line.addDelayed(destination, source, samples);
          }
          empty = false;
        }
        if (empty) utils::zeroBuffer(destination, samples);
      }

    private:
      struct DelayLine {
        std::unique_ptr<float[]> history;
        int capacity = 0;
        int wanted = 0;
        int delay = 0;
        int position = 0;
        int valid = 0;
        bool connected = true;

        bool needsHistory() const { return wanted > capacity || (wanted > 0 && !history); }

        void addDelayed(poly_float* dest, const poly_float* source, int samples) {
          static_assert(sizeof(poly_float) == sizeof(float) * poly_float::kSize);
          // Read the previous block(s) in at most two spans. Until the first
          // wrap, the unwritten end of the ring contributes silence.
          const int past = std::min(delay, samples);
          for (int offset = 0; offset < past;) {
            const int count = std::min(past - offset, delay - position);
            auto* span = history.get() + size_t(position) * poly_float::kSize;
            if (valid == delay) {
              for (int i = 0; i < count; ++i) {
                poly_float delayed;
                std::memcpy(&delayed.value, span + i * poly_float::kSize, sizeof(delayed.value));
                dest[offset + i] += delayed;
              }
            }
            else
              valid += count;
            if (samples <= delay)
              std::memcpy(span, source + offset, count * sizeof(poly_float));
            offset += count;
            position += count;
            if (position == delay) position = 0;
          }
          if (samples > delay) {
            // The rest of the delayed signal is in this block already.
            utils::addBuffers(dest + delay, dest + delay, source, samples - delay);
            std::memcpy(history.get(), source + samples - delay, delay * sizeof(poly_float));
            position = 0;
          }
        }
      };
      std::vector<DelayLine> lines_;
  };
}
