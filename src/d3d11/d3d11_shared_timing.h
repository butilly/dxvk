#pragma once

#include <chrono>
#include "../util/util_env.h"
#include "../util/log/log.h"

namespace dxvk {
  // Collect per-thread costs without serializing the decoder and renderer.
  struct SharedTextureTiming {
    using Clock = std::chrono::steady_clock;
    const char* name;
    uint64_t count = 0, totalUs = 0, maxUs = 0, slow = 0;

    struct Scope {
      SharedTextureTiming& stats;
      Clock::time_point start;

      explicit Scope(SharedTextureTiming& s) : stats(s) {
        static const bool enabled = env::getExeName() == "PUKEY_GODDESS_SHOT_TRICK-Win64-Shipping.exe";
        if (enabled)
          start = Clock::now();
      }

      ~Scope() {
        if (start == Clock::time_point())
          return;
        uint64_t us = std::chrono::duration_cast<std::chrono::microseconds>(Clock::now() - start).count();
        stats.totalUs += us;
        if (us > stats.maxUs)
          stats.maxUs = us;
        stats.slow += us >= 8000;
        if (++stats.count == 1 || !(stats.count % 64))
          Logger::info(str::format("SharedTexture ", stats.name, " tid=", GetCurrentThreadId(),
            " calls=", stats.count, " total_us=", stats.totalUs, " max_us=", stats.maxUs,
            " over_8ms=", stats.slow));
      }
    };
  };
}
