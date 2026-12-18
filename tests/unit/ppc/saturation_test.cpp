/**
 * @file        tests/unit/ppc/saturation_test.cpp
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

#include <array>
#include <cstddef>
#include <cstring>
#include <limits>
#include <set>
#include <type_traits>
#include <vector>

#include "rex_test.h"

#include <rex/ppc/vmx.h>

#include "pack_d3d_cases.h"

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

/** Returns every value below count, or a strided sample plus the edges under ThreadSanitizer. */
std::vector<u32> SweptValues(u32 count, u32 stride, const std::vector<u32>& edges) {
  std::set<u32> picked;
  if (!kThreadSanitized) {
    for (u32 i = 0; i < count; ++i) {
      picked.insert(i);
    }
  } else {
    for (u32 i = 0; i < count; i += stride) {
      picked.insert(i);
    }
    for (const u32 edge : edges) {
      for (const i64 delta : {-1, 0, 1}) {
        const i64 value = static_cast<i64>(edge) + delta;
        if (value >= 0 && value < count) {
          picked.insert(static_cast<u32>(value));
        }
      }
    }
  }
  return {picked.begin(), picked.end()};
}

std::vector<u32> OperandValues(u32 bits) {
  std::vector<u32> values;
  if (bits == 8) {
    return SweptValues(256, 37, {0x00, 0x7F, 0x80, 0xFF});
  }
  const u32 top = bits == 16 ? 0xFFFFu : 0xFFFFFFFFu;
  const u32 half = (top >> 1) + 1;
  for (const u32 base : {0u, half, top}) {
    for (u32 delta = 0; delta < 4; ++delta) {
      values.push_back((base + delta) & top);
      values.push_back((base - delta) & top);
    }
  }
  values.push_back(top / 3);
  values.push_back(top / 3 * 2);
  return values;
}

i64 Widen(u32 pattern, u32 bits, bool is_signed) {
  if (is_signed && (pattern >> (bits - 1)) != 0) {
    return static_cast<i64>(pattern) - (i64{1} << bits);
  }
  return static_cast<i64>(pattern);
}

struct Mismatch {
  bool found = false;
  u32 x = 0;
  u32 y = 0;
  size_t position = 0;
  size_t operand = 0;
  u32 got = 0;
  u32 want = 0;
  u32 got_flag = 0;
  bool want_flag = false;
};

template <typename T, bool Subtract>
void CheckSaturatingAddSub() {
  constexpr u32 kBits = sizeof(T) * 8;
  constexpr bool kSigned = std::is_signed_v<T>;
  constexpr i64 kLow = kSigned ? -(i64{1} << (kBits - 1)) : 0;
  constexpr i64 kHigh = kSigned ? (i64{1} << (kBits - 1)) - 1 : (i64{1} << kBits) - 1;
  constexpr size_t kElements = 128 / kBits;
  const u32 mask = kBits == 32 ? 0xFFFFFFFFu : ((1u << kBits) - 1);
  const std::vector<u32> values = OperandValues(kBits);
  Mismatch mismatch;
  for (const u32 x : values) {
    for (const u32 y : values) {
      const i64 a = Widen(x, kBits, kSigned);
      const i64 b = Widen(y, kBits, kSigned);
      const i64 exact = Subtract ? a - b : a + b;
      const bool want_flag = exact < kLow || exact > kHigh;
      const i64 clamped = exact < kLow ? kLow : exact > kHigh ? kHigh : exact;
      const u32 pattern = static_cast<u32>(clamped) & mask;
      for (size_t position = 0; position < kElements; ++position) {
        alignas(16) std::array<u8, 16> left{};
        alignas(16) std::array<u8, 16> right{};
        alignas(16) std::array<u8, 16> want{};
        std::memcpy(left.data() + position * (kBits / 8), &x, kBits / 8);
        std::memcpy(right.data() + position * (kBits / 8), &y, kBits / 8);
        std::memcpy(want.data() + position * (kBits / 8), &pattern, kBits / 8);
        const simde__m128i va =
            simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(left.data()));
        const simde__m128i vb =
            simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(right.data()));
        u8 saturated = 0xA5;
        simde__m128i result;
        if constexpr (Subtract) {
          result = rex::ppc::simd::SaturatingSub<T>(va, vb, saturated);
        } else {
          result = rex::ppc::simd::SaturatingAdd<T>(va, vb, saturated);
        }
        alignas(16) std::array<u8, 16> got{};
        simde_mm_store_si128(reinterpret_cast<simde__m128i*>(got.data()), result);
        if ((std::memcmp(got.data(), want.data(), 16) != 0 ||
             saturated != (want_flag ? 1 : 0)) &&
            !mismatch.found) {
          mismatch = {true, x, y, position, 0, pattern, pattern, saturated, want_flag};
        }
      }
    }
  }
  CAPTURE(kBits, kSigned, Subtract, mismatch.x, mismatch.y, mismatch.position, mismatch.got_flag,
          mismatch.want_flag);
  REQUIRE_FALSE(mismatch.found);
}

template <typename T, bool Subtract>
void CheckClearPair(u32 x, u32 y) {
  constexpr u32 kBits = sizeof(T) * 8;
  constexpr bool kSigned = std::is_signed_v<T>;
  constexpr i64 kLow = kSigned ? -(i64{1} << (kBits - 1)) : 0;
  constexpr i64 kHigh = kSigned ? (i64{1} << (kBits - 1)) - 1 : (i64{1} << kBits) - 1;
  const u32 mask = kBits == 32 ? 0xFFFFFFFFu : ((1u << kBits) - 1);
  x &= mask;
  y &= mask;
  const i64 a = Widen(x, kBits, kSigned);
  const i64 b = Widen(y, kBits, kSigned);
  const i64 exact = Subtract ? a - b : a + b;
  REQUIRE(exact >= kLow);
  REQUIRE(exact <= kHigh);
  const u32 pattern = static_cast<u32>(exact) & mask;
  alignas(16) std::array<u8, 16> left{};
  alignas(16) std::array<u8, 16> right{};
  alignas(16) std::array<u8, 16> want{};
  for (size_t lane = 0; lane < 128 / kBits; ++lane) {
    std::memcpy(left.data() + lane * (kBits / 8), &x, kBits / 8);
    std::memcpy(right.data() + lane * (kBits / 8), &y, kBits / 8);
    std::memcpy(want.data() + lane * (kBits / 8), &pattern, kBits / 8);
  }
  const simde__m128i va =
      simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(left.data()));
  const simde__m128i vb =
      simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(right.data()));
  u8 saturated = 0xA5;
  simde__m128i result;
  if constexpr (Subtract) {
    result = rex::ppc::simd::SaturatingSub<T>(va, vb, saturated);
  } else {
    result = rex::ppc::simd::SaturatingAdd<T>(va, vb, saturated);
  }
  alignas(16) std::array<u8, 16> got{};
  simde_mm_store_si128(reinterpret_cast<simde__m128i*>(got.data()), result);
  CAPTURE(kBits, Subtract, x, y, saturated);
  REQUIRE(saturated == 0);
  REQUIRE(std::memcmp(got.data(), want.data(), 16) == 0);
}

template <typename To, typename From>
void CheckSaturatingPackLive() {
  constexpr u32 kSourceBits = sizeof(From) * 8;
  constexpr u32 kDestBits = sizeof(To) * 8;
  constexpr bool kSignedSource = std::is_signed_v<From>;
  constexpr bool kSignedDest = std::is_signed_v<To>;
  std::vector<u32> values = OperandValues(kSourceBits);
  if (kSourceBits == 16) {
    values =
        SweptValues(65536, 251, {0x0000, 0x007F, 0x0080, 0x00FF, 0x0100, 0x7FFF, 0x8000, 0xFFFF});
  } else {
    for (const u32 v :
         {0x7Fu, 0x80u, 0xFFu, 0x100u, 0x7FFFu, 0x8000u, 0xFFFFu, 0x10000u, 0xFFFF8000u,
          0xFFFF7FFFu, 0xFFFF0000u, 0xFFFFFF80u, 0xFFFFFF7Fu, 0xFFFFFF00u}) {
      values.push_back(v);
    }
  }
  constexpr i64 kLow = kSignedDest ? -(i64{1} << (kDestBits - 1)) : 0;
  constexpr i64 kHigh = kSignedDest ? (i64{1} << (kDestBits - 1)) - 1 : (i64{1} << kDestBits) - 1;
  constexpr size_t kSourceElements = 128 / kSourceBits;
  const u32 mask = kDestBits == 32 ? 0xFFFFFFFFu : ((1u << kDestBits) - 1);
  Mismatch mismatch;
  for (const u32 x : values) {
    const i64 value = Widen(x, kSourceBits, kSignedSource);
    const bool want_flag = value < kLow || value > kHigh;
    const i64 clamped = value < kLow ? kLow : value > kHigh ? kHigh : value;
    const u32 pattern = static_cast<u32>(clamped) & mask;
    for (size_t operand = 0; operand < 2; ++operand) {
      for (size_t position = 0; position < kSourceElements; ++position) {
        alignas(16) std::array<u8, 16> bytes[2] = {};
        alignas(16) std::array<u8, 16> want{};
        std::memcpy(bytes[operand].data() + position * (kSourceBits / 8), &x,
                    kSourceBits / 8);
        const size_t dest_lane = operand * kSourceElements + position;
        std::memcpy(want.data() + dest_lane * sizeof(To), &pattern, sizeof(To));
        const simde__m128i va =
            simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(bytes[0].data()));
        const simde__m128i vb =
            simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(bytes[1].data()));
        u8 saturated = 0xA5;
        const simde__m128i result =
            rex::ppc::simd::SaturatingPack<To, From>(va, vb, saturated);
        alignas(16) std::array<u8, 16> got{};
        simde_mm_store_si128(reinterpret_cast<simde__m128i*>(got.data()), result);
        if ((std::memcmp(got.data(), want.data(), 16) != 0 ||
             saturated != (want_flag ? 1 : 0)) &&
            !mismatch.found) {
          mismatch = {true, x, 0, position, operand, pattern, pattern, saturated, want_flag};
        }
      }
    }
  }
  CAPTURE(kSourceBits, kDestBits, kSignedSource, kSignedDest, mismatch.x, mismatch.operand,
          mismatch.position, mismatch.got_flag, mismatch.want_flag);
  REQUIRE_FALSE(mismatch.found);
}

}  // namespace

REX_TEST_CASE("SaturatingAdd matches the scalar oracle for every width", "[ppc][saturation]") {
  CheckSaturatingAddSub<i8, false>();
  CheckSaturatingAddSub<u8, false>();
  CheckSaturatingAddSub<i16, false>();
  CheckSaturatingAddSub<u16, false>();
  CheckSaturatingAddSub<i32, false>();
  CheckSaturatingAddSub<u32, false>();
}

REX_TEST_CASE("SaturatingSub matches the scalar oracle for every width", "[ppc][saturation]") {
  CheckSaturatingAddSub<i8, true>();
  CheckSaturatingAddSub<u8, true>();
  CheckSaturatingAddSub<i16, true>();
  CheckSaturatingAddSub<u16, true>();
  CheckSaturatingAddSub<i32, true>();
  CheckSaturatingAddSub<u32, true>();
}

REX_TEST_CASE("Saturating helpers clear the flag for in-range 8 and 16 bit lanes",
              "[ppc][saturation]") {
  CheckClearPair<i8, false>(0x10, 0x20);
  CheckClearPair<i8, false>(0x7F, 0x00);
  CheckClearPair<i8, false>(0x80, 0x7F);
  CheckClearPair<u8, false>(0x10, 0x20);
  CheckClearPair<u8, false>(0xF0, 0x0F);
  CheckClearPair<i8, true>(0x10, 0x05);
  CheckClearPair<i8, true>(0x80, 0x80);
  CheckClearPair<i8, true>(0x7F, 0x7F);
  CheckClearPair<u8, true>(0x20, 0x10);
  CheckClearPair<u8, true>(0x00, 0x00);
  CheckClearPair<i16, false>(0x1000, 0x2000);
  CheckClearPair<i16, false>(0x7FFF, 0x0000);
  CheckClearPair<i16, false>(0x8000, 0x7FFF);
  CheckClearPair<u16, false>(0x1000, 0x2000);
  CheckClearPair<u16, false>(0xF000, 0x0FFF);
  CheckClearPair<i16, true>(0x1000, 0x0800);
  CheckClearPair<i16, true>(0x8000, 0x8000);
  CheckClearPair<i16, true>(0x7FFF, 0x7FFF);
  CheckClearPair<u16, true>(0x3000, 0x1000);
  CheckClearPair<u16, true>(0x0000, 0x0000);
}

REX_TEST_CASE("SaturatingPack matches the scalar oracle for every pack", "[ppc][saturation]") {
  CheckSaturatingPackLive<u8, u16>();
  CheckSaturatingPackLive<u8, i16>();
  CheckSaturatingPackLive<i8, i16>();
  CheckSaturatingPackLive<u16, u32>();
  CheckSaturatingPackLive<u16, i32>();
  CheckSaturatingPackLive<i16, i32>();
}

REX_TEST_CASE("IsPackD3DSaturating matches the captured saturation of every pack format",
              "[ppc][saturation]") {
  for (const PackD3DCase& expected : kPackD3DCases) {
    alignas(16) std::array<u32, 4> words;
    for (size_t i = 0; i < 4; ++i) {
      words[3 - i] = expected.source[i];
    }
    const simde__m128 source = simde_mm_castsi128_ps(
        simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(words.data())));
    bool got = false;
    switch (expected.type) {
      case 0:
        got = rex::ppc::simd::IsPackD3DSaturating<0>(source);
        break;
      case 1:
        got = rex::ppc::simd::IsPackD3DSaturating<1>(source);
        break;
      case 2:
        got = rex::ppc::simd::IsPackD3DSaturating<2>(source);
        break;
      case 3:
        got = rex::ppc::simd::IsPackD3DSaturating<3>(source);
        break;
      case 4:
        got = rex::ppc::simd::IsPackD3DSaturating<4>(source);
        break;
      case 5:
        got = rex::ppc::simd::IsPackD3DSaturating<5>(source);
        break;
      default:
        got = rex::ppc::simd::IsPackD3DSaturating<6>(source);
        break;
    }
    CAPTURE(expected.type, expected.source[0], expected.source[1], expected.source[2],
            expected.source[3]);
    CHECK(got == expected.saturated);
  }
}
