// SPDX-License-Identifier: GPL-3.0-or-later
#include "wurli_strike_cache.h"
#include "wurli_hammer.h"

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <thread>

namespace openwurli {
  namespace {
    // Atlas and JUCE may divide by 127 or multiply by its float reciprocal.
    // Keep both roundings when they differ, and never quantise a continuous velocity.
    constexpr int kVelocities = 127;
    struct Key {
      Strike strikes[kVelocities];
      std::unique_ptr<Strike> alternate[kVelocities];
    };

    struct Bank {
      std::atomic<int> rate { 0 };
      std::unique_ptr<Key> keys[kNumKeys];
      std::atomic<int> ready { 0 };
    };

    class SharedCache final : public StrikeCache {
      public:
        SharedCache() : worker_([this] { build(); }) {}
        ~SharedCache() override {
          {
            std::lock_guard<std::mutex> lock(mutex_);
            stop_.store(true);
          }
          wake_.notify_one();
          worker_.join();
        }

        void request(int rate) override {
          // Bound storage even if the host cycles through many project rates.
          if (rate < 8000 || rate > 192000)
            return;
          for (auto& bank : banks_) {
            int empty = 0;
            if (bank.rate.compare_exchange_strong(empty, rate) || empty == rate)
              return;
          }
        }

        const Strike* find(int rate, int midi, double velocity) const override {
          if (!(velocity > 0.0 && velocity <= 1.0) || midi < kMidiLo || midi > kMidiHi)
            return nullptr;
          const int v = static_cast<int>(velocity * kVelocities + 0.5);
          if (!v)
            return nullptr;
          const int index = kMidiHi - midi;
          for (const auto& bank : banks_) {
            if (bank.rate.load() != rate || bank.ready.load(std::memory_order_acquire) <= index)
              continue;
            const auto& key = *bank.keys[index];
            if (velocity == v / 127.0f)
              return &key.strikes[v - 1];
            if (velocity == v * (1.0f / 127.0f))
              return key.alternate[v - 1].get();
          }
          return nullptr;
        }

      private:
        static void record(Strike& strike, int midi, double velocity, double rate) {
          Contact contact;
          contact.init(midi, velocity, freqDetune(midi));
          for (int sample = 0; ; ++sample) {
            const double time = sample / rate;
            if (contact.advanceTo(time)) {
              strike.swing_mm = contact.freeModes(time, strike.amplitudes, strike.phases);
              return;
            }
            strike.samples.push_back(contact.displacement(time));
          }
        }

        void build() {
          // Publish complete keys, highest first (the most expensive to integrate).
          // Only this worker writes banks. Published entries are never moved or replaced.
          while (!stop_.load()) {
            bool idle = true;
            for (auto& bank : banks_) {
              const int rate = bank.rate.load();
              const int index = bank.ready.load(std::memory_order_relaxed);
              if (!rate || index == kNumKeys)
                continue;
              idle = false;
              const int midi = kMidiHi - index;
              auto key = std::make_unique<Key>();
              for (int v = 1; v <= kVelocities; ++v) {
                if (stop_.load())
                  return;
                record(key->strikes[v - 1], midi, v / 127.0f, rate);
                const float alternate = v * (1.0f / 127.0f);
                if (alternate != v / 127.0f) {
                  key->alternate[v - 1] = std::make_unique<Strike>();
                  record(*key->alternate[v - 1], midi, alternate, rate);
                }
              }
              bank.keys[index] = std::move(key);
              bank.ready.store(index + 1, std::memory_order_release);
            }
            if (idle) {
              // Poll requests so the audio thread never has to wake the worker.
              std::unique_lock<std::mutex> lock(mutex_);
              wake_.wait_for(lock, std::chrono::milliseconds(100), [this] { return stop_.load(); });
            }
          }
        }

        Bank banks_[4];
        std::atomic<bool> stop_ { false };
        std::mutex mutex_;
        std::condition_variable wake_;
        std::thread worker_;
    };
  } // namespace

  std::shared_ptr<StrikeCache> StrikeCache::acquire() {
    static std::mutex mutex;
    static std::weak_ptr<StrikeCache> shared;
    std::lock_guard<std::mutex> lock(mutex);
    auto cache = shared.lock();
    if (!cache) {
      cache = std::make_shared<SharedCache>();
      shared = cache;
    }
    return cache;
  }
} // namespace openwurli
