/**
 * @file        ppc/vmx_store_ordering_test.cpp
 * @brief       Cross-thread ordering litmus for the store vector helpers.
 *
 * Writer: StoreVectorLeft writes a quadword, then a relaxed flag store. Reader: after seeing the
 * flag, reads the quadword and checks every lane matches the flag value. The writer's lwsync is a
 * compiler fence on x86, so a non-temporal mask store can pass the flag before the data is
 * visible; ordinary write-back stores stay ordered.
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <vector>

#include <rex/ppc/context.h>
#include <rex/ppc/vmx.h>

namespace {

struct alignas(64) Slot {
  rex::u8 data[64];
};

using StoreFn = void (*)(rex::u8*, rex::u32, simde__m128i);

double Now() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

template <StoreFn F>
long RunLitmus(double seconds, long* checks) {
  constexpr rex::u32 kSlots = 4096;
  std::vector<Slot> slots(kSlots);
  for (rex::u32 s = 0; s < kSlots; ++s) {
    std::memset(slots[s].data, 0, sizeof(slots[s].data));
    const rex::u32 be = __builtin_bswap32(s);
    for (int lane = 0; lane < 4; ++lane) {
      std::memcpy(slots[s].data + lane * 4, &be, 4);
    }
  }
  alignas(128) std::atomic<rex::u32> flag{0};
  std::atomic<bool> stop{false};
  long violations = 0;
  long seen = 0;
  std::thread reader([&] {
    rex::u32 last = 0;
    while (!stop.load(std::memory_order_relaxed)) {
      const rex::u32 f = flag.load(std::memory_order_relaxed);
      if (f == last || f < kSlots) continue;
      last = f;
      std::atomic_thread_fence(std::memory_order_acq_rel);  // lwsync
      rex::u32 lanes[4];
      std::memcpy(lanes, slots[f % kSlots].data, 16);
      bool ok = true;
      for (int lane = 0; lane < 4; ++lane) {
        const rex::u32 idx = __builtin_bswap32(lanes[lane]);
        if (idx < f || idx % kSlots != f % kSlots) ok = false;
      }
      ++seen;
      if (!ok) ++violations;
    }
  });
  rex::u32 f = kSlots;
  const double start = Now();
  while (Now() - start < seconds) {
    for (int rep = 0; rep < 256; ++rep, ++f) {
      F(slots[f % kSlots].data, 0, simde_mm_set1_epi32(static_cast<int>(f)));
      std::atomic_thread_fence(std::memory_order_acq_rel);  // lwsync
      flag.store(f, std::memory_order_relaxed);              // stw flag
    }
  }
  stop.store(true);
  reader.join();
  *checks = seen;
  return violations;
}

void LitmusLeft(rex::u8* host, rex::u32 ea, simde__m128i v) {
  rex::ppc::simd::StoreVectorLeft(host, ea, v);
}

}  // namespace

int main(int argc, char** argv) {
  const double seconds = argc > 1 ? std::atof(argv[1]) : 0.5;
  long checks = 0;
  const long stale = RunLitmus<LitmusLeft>(seconds, &checks);
  std::printf("StoreVectorLeft ordering: checks=%ld stale=%ld\n", checks, stale);
  if (checks == 0 || stale != 0) {
    std::printf("FAIL StoreVectorLeft ordering\n");
    return 1;
  }
  std::printf("PASS StoreVectorLeft ordering\n");
  return 0;
}
