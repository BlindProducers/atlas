// SPDX-License-Identifier: GPL-3.0-or-later
// OpenWurli 0.10.0 strike_cache.rs, adapted for Atlas's shared source processors.
#pragma once

#include "wurli_tables.h"

#include <memory>
#include <vector>

namespace openwurli {
  struct Strike {
    std::vector<double> samples;
    ModeArray amplitudes, phases;
    double swing_mm;
  };

  class StrikeCache {
    public:
      // Acquire on the message thread. Processor clones share the same owner.
      static std::shared_ptr<StrikeCache> acquire();
      virtual ~StrikeCache() = default;
      // Both calls are lock-free. A returned strike lives as long as the cache.
      virtual void request(int rate) = 0;
      virtual const Strike* find(int rate, int midi, double velocity) const = 0;
  };
} // namespace openwurli
