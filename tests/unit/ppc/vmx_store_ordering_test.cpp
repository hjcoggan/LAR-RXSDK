/**
 * @file        ppc/vmx_store_ordering_test.cpp
 * @brief       Cross-thread ordering litmus for the store vector helpers.
 *
 * Writer: a store vector helper writes bytes of a vector, then a relaxed flag store. Reader: after
 * seeing the flag, checks the bytes match the flag value. The writer's lwsync is a compiler fence
 * on x86, so a non-temporal mask store can pass the flag before the data is visible; ordinary
 * write-back stores stay ordered.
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

#if defined(__SANITIZE_THREAD__)
inline constexpr bool kThreadSanitized = true;
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer)
inline constexpr bool kThreadSanitized = true;
#else
inline constexpr bool kThreadSanitized = false;
#endif
#else
inline constexpr bool kThreadSanitized = false;
#endif

struct alignas(64) Slot {
  rex::u8 data[128];
};

constexpr rex::u32 kSlots = 4096;

double Now() {
  return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

void GuestBytes(rex::u32 f, rex::u8 out[16]) {
  const rex::u32 be = __builtin_bswap32(f);
  for (int lane = 0; lane < 4; ++lane) {
    std::memcpy(out + lane * 4, &be, 4);
  }
}

template <typename Writer, typename Checker>
long RunLitmus(double seconds, long* checks, Writer write, Checker check) {
  std::vector<Slot> slots(kSlots);
  for (Slot& slot : slots) std::memset(slot.data, 0, sizeof(slot.data));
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
      rex::u8 data[128];
      std::memcpy(data, slots[f % kSlots].data, sizeof(data));
      ++seen;
      if (!check(data, f)) ++violations;
    }
  });
  rex::u32 f = kSlots;
  const double start = Now();
  while (Now() - start < seconds) {
    for (int rep = 0; rep < 256; ++rep, ++f) {
      write(slots[f % kSlots].data, f);
      std::atomic_thread_fence(std::memory_order_acq_rel);  // lwsync
      flag.store(f, std::memory_order_relaxed);              // stw flag
    }
  }
  stop.store(true);
  reader.join();
  *checks = seen;
  return violations;
}

bool CheckLeft(const rex::u8* data, rex::u32 f) {
  rex::u32 lanes[4];
  std::memcpy(lanes, data, sizeof(lanes));
  const rex::u32 idx = __builtin_bswap32(lanes[0]);
  for (int lane = 1; lane < 4; ++lane) {
    if (__builtin_bswap32(lanes[lane]) != idx) return false;
  }
  return idx >= f && idx % kSlots == f % kSlots;
}

bool CheckRightWindow(const rex::u8* data, rex::u32 f) {
  rex::u8 raw[4] = {data[3], data[0], data[1], data[2]};
  rex::u32 be = 0;
  std::memcpy(&be, raw, sizeof(be));
  const rex::u32 idx = __builtin_bswap32(be);
  rex::u8 want[16];
  GuestBytes(idx, want);
  for (int j = 0; j < 15; ++j) {
    if (data[j] != want[1 + j]) return false;
  }
  return idx >= f && idx % kSlots == f % kSlots;
}

bool CheckPair(const rex::u8* data, rex::u32 f) {
  return CheckLeft(data, f) && CheckRightWindow(data + 64, f);
}

}  // namespace

int main(int argc, char** argv) {
  if (kThreadSanitized) {
    // Plain stores, a non-atomic reader copy and fences only: this litmus races by design.
    std::printf("SKIP VMX store ordering under ThreadSanitizer\n");
    return 77;
  }
  const double seconds = argc > 1 ? std::atof(argv[1]) : 0.4;
  bool ok = true;
  auto run = [&](const char* name, auto writer, auto checker) {
    long checks = 0;
    const long stale = RunLitmus(seconds, &checks, writer, checker);
    std::printf("%s ordering: checks=%ld stale=%ld\n", name, checks, stale);
    if (checks == 0 || stale != 0) ok = false;
  };
  run("StoreVectorLeft",
      [](rex::u8* data, rex::u32 f) {
        rex::ppc::simd::StoreVectorLeft(data, 0, simde_mm_set1_epi32(static_cast<int>(f)));
      },
      CheckLeft);
  run("StoreVectorRight",
      [](rex::u8* data, rex::u32 f) {
        rex::ppc::simd::StoreVectorRight(data, 0xF, simde_mm_set1_epi32(static_cast<int>(f)));
      },
      CheckRightWindow);
  run("StoreVectorPair",
      [](rex::u8* data, rex::u32 f) {
        rex::ppc::simd::StoreVectorPair(data, 0x10, data + 64, 0x2F,
                                        simde_mm_set1_epi32(static_cast<int>(f)));
      },
      CheckPair);
  if (!ok) {
    std::printf("FAIL VMX store ordering\n");
    return 1;
  }
  std::printf("PASS VMX store ordering\n");
  return 0;
}
