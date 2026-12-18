// Standalone checks for the PowerPC vector helpers' shorter x86 paths.
//
// Built with Clang 23 per CPU level; each check compares the helper with the old path (kept here
// as an oracle) and a scalar PowerPC reference. To join the Catch2 unit_tests target later, wrap
// each Test* function in REX_TEST_CASE, replace Check with Catch's CHECK, drop main, and add this
// file to the unit_tests sources in tests/unit/CMakeLists.txt.
#include <bit>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <iterator>
#include <limits>
#include <type_traits>

#include <rex/ppc/context.h>
#include <rex/ppc/vmx.h>

using namespace rex::ppc;
using namespace rex::ppc::simd;

namespace {

int failures;

void Check(bool ok, const char* op, const char* what, int case_no) {
  if (!ok) {
    ++failures;
    if (failures <= 20) std::printf("FAIL %s case %d: %s\n", op, case_no, what);
  }
}

void CheckCountMax(simde__m128i count, int max_count, const char* op, int case_no) {
  alignas(16) u16 lanes[8];
  simde_mm_store_si128(reinterpret_cast<simde__m128i*>(lanes), count);
  for (int i = 0; i < 8; ++i) {
    if (lanes[i] > static_cast<u16>(max_count)) Check(false, op, "count contract", case_no);
  }
}

simde__m128i Load(const void* p) {
  return simde_mm_loadu_si128(static_cast<const simde__m128i*>(p));
}

void Store(void* p, simde__m128i v) {
  simde_mm_storeu_si128(static_cast<simde__m128i*>(p), v);
}

VRegister MakeRegister(u32 w0, u32 w1, u32 w2, u32 w3) {
  VRegister v{};
  v.u32[0] = w0;
  v.u32[1] = w1;
  v.u32[2] = w2;
  v.u32[3] = w3;
  return v;
}

uint64_t rng_state = 0x921ba6319e3779b9ull;

uint64_t NextRandom() {
  rng_state ^= rng_state << 13;
  rng_state ^= rng_state >> 7;
  rng_state ^= rng_state << 17;
  return rng_state;
}

VRegister RandomRegister() {
  VRegister r;
  for (int i = 0; i < 2; ++i) r.u64[i] = NextRandom();
  return r;
}

const char* PathName() {
#if defined(__AVX512VBMI__) && defined(__AVX512VL__)
  return "avx512vbmi+vl";
#elif defined(__AVX512F__) && defined(__AVX512VL__)
  return "avx512f+vl";
#elif defined(__AVX2__)
  return "avx2";
#elif defined(__SSE4_1__)
  return "sse4.1";
#else
  return "portable";
#endif
}

simde__m128i LegacyPermuteBytes(simde__m128i a, simde__m128i b, simde__m128i c) {
  simde__m128i d = simde_mm_set1_epi8(0xF);
  simde__m128i e = simde_mm_sub_epi8(d, simde_mm_and_si128(c, d));
  return simde_mm_blendv_epi8(simde_mm_shuffle_epi8(a, e), simde_mm_shuffle_epi8(b, e),
                              simde_mm_slli_epi32(c, 3));
}

void TestPermuteBytes() {
  auto make = [](std::initializer_list<int> values) {
    VRegister r{};
    int i = 0;
    for (int v : values) r.u8[i++] = static_cast<u8>(v);
    return r;
  };
  const VRegister patterns[] = {
      make({}),
      make({255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255, 255}),
      make({0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15}),
      make({15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0}),
      make({0x80, 0x7f, 0, 1, 0xff, 0x01, 0xfe, 0x80, 0x55, 0xaa, 0x13, 0x37, 0x42, 0x99, 0x0f,
            0xf0}),
  };
  int case_no = 0;
  auto check = [&](const VRegister& a, const VRegister& b, const VRegister& c) {
    const auto x = Load(a.u8), y = Load(b.u8), z = Load(c.u8);
    alignas(16) u8 got_bytes[16], want_bytes[16];
    Store(got_bytes, PermuteBytes(x, y, z));
    Store(want_bytes, LegacyPermuteBytes(x, y, z));
    Check(std::memcmp(got_bytes, want_bytes, 16) == 0, "vperm", "legacy oracle", case_no);
    for (int lane = 0; lane < 16; ++lane) {
      const u8 control = c.u8[lane];
      const VRegister& source = (control & 16) ? b : a;
      if (got_bytes[lane] != source.u8[15 - (control & 15)]) {
        Check(false, "vperm", "scalar oracle", case_no);
        break;
      }
    }
    ++case_no;
  };
  for (int value = 0; value < 256; ++value) {
    VRegister c;
    for (int i = 0; i < 16; ++i) c.u8[i] = static_cast<u8>(value);
    for (const auto& p : patterns) check(p, patterns[(value + 1) % std::size(patterns)], c);
  }
  for (int start = 0; start < 32; ++start) {
    VRegister c;
    for (int i = 0; i < 16; ++i) c.u8[i] = static_cast<u8>((start + i) & 0xff);
    for (const auto& p : patterns) check(p, patterns[1], c);
  }
  for (int i = 0; i < 20000; ++i) {
    const VRegister a = RandomRegister(), b = RandomRegister(), c = RandomRegister();
    check(a, b, c);
  }
}

VRegister LegacyRotateLeftWords(const VRegister& vA, const VRegister& vB) {
  VRegister vD;
  for (int i = 0; i < 4; ++i) {
    const u32 sh = vB.u32[i] & 0x1F;
    vD.u32[i] = (vA.u32[i] << sh) | (sh ? (vA.u32[i] >> (32 - sh)) : 0);
  }
  return vD;
}

VRegister ScalarRotateLeftWords(const VRegister& vA, const VRegister& vB) {
  VRegister vD;
  for (int i = 0; i < 4; ++i) vD.u32[i] = std::rotl(vA.u32[i], static_cast<int>(vB.u32[i] & 31));
  return vD;
}

void TestRotateLeftWords() {
  int case_no = 0;
  auto check = [&](const VRegister& a, const VRegister& b) {
    alignas(16) VRegister got;
    Store(got.u8, RotateLeftLanes<u32>(Load(a.u8), Load(b.u8)));
    const VRegister legacy = LegacyRotateLeftWords(a, b);
    const VRegister scalar = ScalarRotateLeftWords(a, b);
    Check(std::memcmp(got.u8, legacy.u8, 16) == 0, "vrlw", "legacy oracle", case_no);
    Check(std::memcmp(got.u8, scalar.u8, 16) == 0, "vrlw", "scalar oracle", case_no);
    ++case_no;
  };
  const u32 values[] = {0u,          1u,          0x80000000u, 0xffffffffu, 0x7fffffffu,
                        0x12345678u, 0xfedcba98u, 0x000000ffu, 0x80000001u, 0xaaaaaaaau,
                        0x55555555u, 0x01010101u};
  for (u32 value : values) {
    VRegister a;
    for (int i = 0; i < 4; ++i) a.u32[i] = value ^ (static_cast<u32>(i) * 0x01020304u);
    for (u32 c = 0; c < 32; ++c) {
      VRegister b;
      for (int i = 0; i < 4; ++i) b.u32[i] = c + (i == 3 ? 32 : 0);
      check(a, b);
    }
    VRegister b;
    b.u32[0] = 0;
    b.u32[1] = 31;
    b.u32[2] = 0xffffffffu;
    b.u32[3] = 32;
    check(a, b);
  }
  for (u32 start = 0; start < 32; ++start) {
    VRegister a, b;
    for (int i = 0; i < 4; ++i) {
      a.u32[i] = static_cast<u32>(NextRandom());
      b.u32[i] = start + static_cast<u32>(i);
    }
    check(a, b);
  }
  for (int i = 0; i < 20000; ++i) {
    const VRegister a = RandomRegister(), b = RandomRegister();
    check(a, b);
  }
}

VRegister LegacyShiftRightBytes(const VRegister& vA, const VRegister& vB) {
  VRegister vD;
  for (int i = 0; i < 16; ++i) vD.u8[i] = vA.u8[i] >> (vB.u8[i] & 7);
  return vD;
}

VRegister ScalarShiftRightBytes(const VRegister& vA, const VRegister& vB) {
  VRegister vD;
  for (int i = 0; i < 16; ++i) {
    const u8 value = vA.u8[i];
    vD.u8[i] = static_cast<u8>(value >> (vB.u8[i] & 7));
  }
  return vD;
}

VRegister LegacyShiftRightBytesArithmetic(const VRegister& vA, const VRegister& vB) {
  VRegister vD;
  for (int i = 0; i < 16; ++i) vD.s8[i] = vA.s8[i] >> (vB.u8[i] & 7);
  return vD;
}

VRegister ScalarShiftRightBytesArithmetic(const VRegister& vA, const VRegister& vB) {
  VRegister vD;
  for (int i = 0; i < 16; ++i) {
    const int value = vA.s8[i];
    const int count = vB.u8[i] & 7;
    vD.s8[i] = static_cast<i8>(value < 0 ? ~(~value >> count) : (value >> count));
  }
  return vD;
}

void TestShiftRightByteLanes() {
  int case_no = 0;
  auto check = [&](const VRegister& a, const VRegister& b) {
    alignas(16) VRegister got_logical, got_arith;
    Store(got_logical.u8, ShiftRightLanes<u8>(Load(a.u8), Load(b.u8)));
    Store(got_arith.u8, ShiftRightLanes<i8>(Load(a.u8), Load(b.u8)));
    const VRegister want_logical = LegacyShiftRightBytes(a, b);
    const VRegister scalar_logical = ScalarShiftRightBytes(a, b);
    const VRegister want_arith = LegacyShiftRightBytesArithmetic(a, b);
    const VRegister scalar_arith = ScalarShiftRightBytesArithmetic(a, b);
    Check(std::memcmp(got_logical.u8, want_logical.u8, 16) == 0, "vsrb", "legacy oracle",
          case_no);
    Check(std::memcmp(got_logical.u8, scalar_logical.u8, 16) == 0, "vsrb", "scalar oracle",
          case_no);
    Check(std::memcmp(got_arith.u8, want_arith.u8, 16) == 0, "vsrab", "legacy oracle", case_no);
    Check(std::memcmp(got_arith.u8, scalar_arith.u8, 16) == 0, "vsrab", "scalar oracle", case_no);
    ++case_no;
  };
  for (int count = 0; count < 8; ++count) {
    for (int block = 0; block < 16; ++block) {
      VRegister a, b;
      for (int i = 0; i < 16; ++i) {
        a.u8[i] = static_cast<u8>(block * 16 + i);
        b.u8[i] = static_cast<u8>(count | ((i & 7) << 4) | (count == 0 && i == 3 ? 0x80 : 0));
      }
      check(a, b);
    }
  }
  for (int i = 0; i < 20000; ++i) {
    const VRegister a = RandomRegister(), b = RandomRegister();
    check(a, b);
  }
}

VRegister LegacyShiftLeftWholeBytes(const VRegister& vA, const VRegister& vB) {
  const int shift = (vB.u8[0] >> 3) & 15;
  if (shift == 0) return vA;
  VRegister vD{};
  std::memcpy(vD.u8 + shift, vA.u8, 16 - shift);
  return vD;
}

VRegister ScalarShiftLeftWholeBytes(const VRegister& vA, const VRegister& vB) {
  const int shift = (vB.u8[0] >> 3) & 15;
  VRegister vD{};
  for (int lane = shift; lane < 16; ++lane) vD.u8[lane] = vA.u8[lane - shift];
  return vD;
}

void TestShiftLeftWholeBytes() {
  int case_no = 0;
  auto check = [&](const VRegister& a, const VRegister& b) {
    alignas(16) VRegister got;
    Store(got.u8, ShiftLeftBytes(Load(a.u8), Load(b.u8)));
    const VRegister legacy = LegacyShiftLeftWholeBytes(a, b);
    const VRegister scalar = ScalarShiftLeftWholeBytes(a, b);
    Check(std::memcmp(got.u8, legacy.u8, 16) == 0, "vslo", "legacy oracle", case_no);
    Check(std::memcmp(got.u8, scalar.u8, 16) == 0, "vslo", "scalar oracle", case_no);
    ++case_no;
  };
  const VRegister patterns[] = {
      {},
      {{-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1}},
      {{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15}},
      {{15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0}},
  };
  for (int byte0 = 0; byte0 < 256; ++byte0) {
    VRegister b = RandomRegister();
    b.u8[0] = static_cast<u8>(byte0);
    for (const auto& a : patterns) check(a, b);
  }
  for (int i = 0; i < 20000; ++i) {
    const VRegister a = RandomRegister(), b = RandomRegister();
    check(a, b);
  }
}

VRegister LegacyShiftRightWholeBytes(const VRegister& vA, const VRegister& vB) {
  const int shift = (vB.u8[0] >> 3) & 15;
  if (shift == 0) return vA;
  VRegister vD{};
  std::memcpy(vD.u8, vA.u8 + shift, 16 - shift);
  return vD;
}

VRegister ScalarShiftRightWholeBytes(const VRegister& vA, const VRegister& vB) {
  const int shift = (vB.u8[0] >> 3) & 15;
  VRegister vD{};
  for (int lane = 0; lane + shift < 16; ++lane) vD.u8[lane] = vA.u8[lane + shift];
  return vD;
}

void TestShiftRightWholeBytes() {
  int case_no = 0;
  auto check = [&](const VRegister& a, const VRegister& b) {
    alignas(16) VRegister got;
    Store(got.u8, ShiftRightBytes(Load(a.u8), Load(b.u8)));
    const VRegister legacy = LegacyShiftRightWholeBytes(a, b);
    const VRegister scalar = ScalarShiftRightWholeBytes(a, b);
    Check(std::memcmp(got.u8, legacy.u8, 16) == 0, "vsro", "legacy oracle", case_no);
    Check(std::memcmp(got.u8, scalar.u8, 16) == 0, "vsro", "scalar oracle", case_no);
    ++case_no;
  };
  const VRegister patterns[] = {
      {},
      {{-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1}},
      {{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15}},
      {{15, 14, 13, 12, 11, 10, 9, 8, 7, 6, 5, 4, 3, 2, 1, 0}},
  };
  for (int byte0 = 0; byte0 < 256; ++byte0) {
    VRegister b = RandomRegister();
    b.u8[0] = static_cast<u8>(byte0);
    for (const auto& a : patterns) check(a, b);
  }
  for (int i = 0; i < 20000; ++i) {
    const VRegister a = RandomRegister(), b = RandomRegister();
    check(a, b);
  }
}

simde__m128i LegacyShiftLeftLanesU16(simde__m128i a, simde__m128i count) {
  const simde__m128i zero = simde_mm_setzero_si128();
  simde__m128i a_lo = simde_mm_unpacklo_epi16(a, zero);
  simde__m128i a_hi = simde_mm_unpackhi_epi16(a, zero);
  simde__m128i s_lo = simde_mm_unpacklo_epi16(count, zero);
  simde__m128i s_hi = simde_mm_unpackhi_epi16(count, zero);
  simde__m128i r_lo = simde_mm_sllv_epi32(a_lo, s_lo);
  simde__m128i r_hi = simde_mm_sllv_epi32(a_hi, s_hi);
  const simde__m128i mask16 = simde_mm_set1_epi32(0xFFFF);
  r_lo = simde_mm_and_si128(r_lo, mask16);
  r_hi = simde_mm_and_si128(r_hi, mask16);
  return simde_mm_packus_epi32(r_lo, r_hi);
}

VRegister ScalarShiftLeftLanesU16(const VRegister& vA, const VRegister& vB) {
  VRegister vD;
  for (int i = 0; i < 8; ++i) {
    vD.u16[i] = static_cast<u16>(static_cast<u32>(vA.u16[i]) << (vB.u16[i] & 15));
  }
  return vD;
}

void TestShiftLeftHalfwords() {
  int case_no = 0;
  auto check = [&](const VRegister& a, const VRegister& b) {
    const simde__m128i masked = simde_mm_and_si128(Load(b.u8), simde_mm_set1_epi16(0xF));
    CheckCountMax(masked, 15, "vslh", case_no);
    alignas(16) VRegister got;
    Store(got.u8, ShiftLeftLanes<u16>(Load(a.u8), masked));
    alignas(16) VRegister legacy;
    Store(legacy.u8, LegacyShiftLeftLanesU16(Load(a.u8), masked));
    const VRegister scalar = ScalarShiftLeftLanesU16(a, b);
    Check(std::memcmp(got.u8, legacy.u8, 16) == 0, "vslh", "legacy oracle", case_no);
    Check(std::memcmp(got.u8, scalar.u8, 16) == 0, "vslh", "scalar oracle", case_no);
    ++case_no;
  };
  for (int count = 0; count < 16; ++count) {
    VRegister b;
    for (int i = 0; i < 8; ++i) b.u16[i] = static_cast<u16>(count);
    for (int block = 0; block < 8192; ++block) {
      VRegister a;
      for (int i = 0; i < 8; ++i) a.u16[i] = static_cast<u16>(block * 8 + i);
      check(a, b);
    }
  }
  for (int i = 0; i < 20000; ++i) {
    const VRegister a = RandomRegister(), b = RandomRegister();
    check(a, b);
  }
}

simde__m128i LegacyShiftRightLanesU16(simde__m128i a, simde__m128i count) {
  const simde__m128i zero = simde_mm_setzero_si128();
  simde__m128i a_lo = simde_mm_unpacklo_epi16(a, zero);
  simde__m128i a_hi = simde_mm_unpackhi_epi16(a, zero);
  simde__m128i s_lo = simde_mm_unpacklo_epi16(count, zero);
  simde__m128i s_hi = simde_mm_unpackhi_epi16(count, zero);
  simde__m128i r_lo = simde_mm_srlv_epi32(a_lo, s_lo);
  simde__m128i r_hi = simde_mm_srlv_epi32(a_hi, s_hi);
  return simde_mm_packus_epi32(r_lo, r_hi);
}

VRegister ScalarShiftRightLanesU16(const VRegister& vA, const VRegister& vB) {
  VRegister vD;
  for (int i = 0; i < 8; ++i) vD.u16[i] = static_cast<u16>(vA.u16[i] >> (vB.u16[i] & 15));
  return vD;
}

void TestShiftRightHalfwords() {
  int case_no = 0;
  auto check = [&](const VRegister& a, const VRegister& b) {
    const simde__m128i masked = simde_mm_and_si128(Load(b.u8), simde_mm_set1_epi16(0xF));
    CheckCountMax(masked, 15, "vsrh", case_no);
    alignas(16) VRegister got;
    Store(got.u8, ShiftRightLanes<u16>(Load(a.u8), masked));
    alignas(16) VRegister legacy;
    Store(legacy.u8, LegacyShiftRightLanesU16(Load(a.u8), masked));
    const VRegister scalar = ScalarShiftRightLanesU16(a, b);
    Check(std::memcmp(got.u8, legacy.u8, 16) == 0, "vsrh", "legacy oracle", case_no);
    Check(std::memcmp(got.u8, scalar.u8, 16) == 0, "vsrh", "scalar oracle", case_no);
    ++case_no;
  };
  for (int count = 0; count < 16; ++count) {
    VRegister b;
    for (int i = 0; i < 8; ++i) b.u16[i] = static_cast<u16>(count);
    for (int block = 0; block < 8192; ++block) {
      VRegister a;
      for (int i = 0; i < 8; ++i) a.u16[i] = static_cast<u16>(block * 8 + i);
      check(a, b);
    }
  }
  for (int i = 0; i < 20000; ++i) {
    const VRegister a = RandomRegister(), b = RandomRegister();
    check(a, b);
  }
  // vrlh passes count 16 for a zero rotate count; every lane must become zero.
  VRegister a = RandomRegister();
  for (int i = 0; i < 8; ++i) a.u16[i] = static_cast<u16>(0x1234 + i);
  const simde__m128i sixteen = simde_mm_set1_epi16(16);
  alignas(16) VRegister got;
  Store(got.u8, ShiftRightLanes<u16>(Load(a.u8), sixteen));
  VRegister zero{};
  Check(std::memcmp(got.u8, zero.u8, 16) == 0, "vsrh", "count 16", case_no);
}

simde__m128i LegacyShiftRightLanesI16(simde__m128i a, simde__m128i count) {
  const simde__m128i zero = simde_mm_setzero_si128();
  simde__m128i a_lo = simde_mm_srai_epi32(simde_mm_unpacklo_epi16(a, a), 16);
  simde__m128i a_hi = simde_mm_srai_epi32(simde_mm_unpackhi_epi16(a, a), 16);
  simde__m128i s_lo = simde_mm_unpacklo_epi16(count, zero);
  simde__m128i s_hi = simde_mm_unpackhi_epi16(count, zero);
  simde__m128i r_lo = simde_mm_srav_epi32(a_lo, s_lo);
  simde__m128i r_hi = simde_mm_srav_epi32(a_hi, s_hi);
  return simde_mm_packs_epi32(r_lo, r_hi);
}

VRegister ScalarShiftRightLanesI16(const VRegister& vA, const VRegister& vB) {
  VRegister vD;
  for (int i = 0; i < 8; ++i) {
    const int value = vA.s16[i];
    const int count = vB.u16[i] & 15;
    vD.s16[i] = static_cast<i16>(value < 0 ? ~(~value >> count) : (value >> count));
  }
  return vD;
}

void TestShiftRightHalfwordsArithmetic() {
  int case_no = 0;
  auto check = [&](const VRegister& a, const VRegister& b) {
    const simde__m128i masked = simde_mm_and_si128(Load(b.u8), simde_mm_set1_epi16(0xF));
    CheckCountMax(masked, 15, "vsrah", case_no);
    alignas(16) VRegister got;
    Store(got.u8, ShiftRightLanes<i16>(Load(a.u8), masked));
    alignas(16) VRegister legacy;
    Store(legacy.u8, LegacyShiftRightLanesI16(Load(a.u8), masked));
    const VRegister scalar = ScalarShiftRightLanesI16(a, b);
    Check(std::memcmp(got.u8, legacy.u8, 16) == 0, "vsrah", "legacy oracle", case_no);
    Check(std::memcmp(got.u8, scalar.u8, 16) == 0, "vsrah", "scalar oracle", case_no);
    ++case_no;
  };
  for (int count = 0; count < 16; ++count) {
    VRegister b;
    for (int i = 0; i < 8; ++i) b.u16[i] = static_cast<u16>(count);
    for (int block = 0; block < 8192; ++block) {
      VRegister a;
      for (int i = 0; i < 8; ++i) a.u16[i] = static_cast<u16>(block * 8 + i);
      check(a, b);
    }
  }
  for (int i = 0; i < 20000; ++i) {
    const VRegister a = RandomRegister(), b = RandomRegister();
    check(a, b);
  }
}

VRegister LegacyRotateLeftHalfwords(const VRegister& a, const VRegister& b) {
  const simde__m128i x = Load(a.u8), y = Load(b.u8);
  const simde__m128i sh = simde_mm_and_si128(y, simde_mm_set1_epi16(0xF));
  const simde__m128i rsh = simde_mm_sub_epi16(simde_mm_set1_epi16(16), sh);
  alignas(16) VRegister d;
  Store(d.u8, simde_mm_or_si128(LegacyShiftLeftLanesU16(x, sh),
                                LegacyShiftRightLanesU16(x, rsh)));
  return d;
}

VRegister ScalarRotateLeftHalfwords(const VRegister& a, const VRegister& b) {
  VRegister d;
  for (int i = 0; i < 8; ++i) d.u16[i] = std::rotl(a.u16[i], static_cast<int>(b.u16[i] & 15));
  return d;
}

void TestRotateLeftHalfwords() {
  int case_no = 0;
  auto check = [&](const VRegister& a, const VRegister& b) {
    alignas(16) VRegister got;
    Store(got.u8, RotateLeftLanes<u16>(Load(a.u8), Load(b.u8)));
    const VRegister legacy = LegacyRotateLeftHalfwords(a, b);
    const VRegister scalar = ScalarRotateLeftHalfwords(a, b);
    Check(std::memcmp(got.u8, legacy.u8, 16) == 0, "vrlh", "legacy oracle", case_no);
    Check(std::memcmp(got.u8, scalar.u8, 16) == 0, "vrlh", "scalar oracle", case_no);
    ++case_no;
  };
  for (int count = 0; count < 16; ++count) {
    VRegister b;
    for (int i = 0; i < 8; ++i) b.u16[i] = static_cast<u16>(count | ((i & 7) << 4));
    for (int block = 0; block < 8192; ++block) {
      VRegister a;
      for (int i = 0; i < 8; ++i) a.u16[i] = static_cast<u16>(block * 8 + i);
      check(a, b);
    }
  }
  for (int i = 0; i < 20000; ++i) {
    const VRegister a = RandomRegister(), b = RandomRegister();
    check(a, b);
  }
}

simde__m128i LegacyShiftLeftLanesU8(simde__m128i a, simde__m128i count) {
  const simde__m128i zero = simde_mm_setzero_si128();
  simde__m128i a_lo = simde_mm_unpacklo_epi8(a, zero);
  simde__m128i a_hi = simde_mm_unpackhi_epi8(a, zero);
  simde__m128i s_lo = simde_mm_unpacklo_epi8(count, zero);
  simde__m128i s_hi = simde_mm_unpackhi_epi8(count, zero);
  simde__m128i r_lo = LegacyShiftLeftLanesU16(a_lo, s_lo);
  simde__m128i r_hi = LegacyShiftLeftLanesU16(a_hi, s_hi);
  const simde__m128i mask8 = simde_mm_set1_epi16(0xFF);
  r_lo = simde_mm_and_si128(r_lo, mask8);
  r_hi = simde_mm_and_si128(r_hi, mask8);
  return simde_mm_packus_epi16(r_lo, r_hi);
}

VRegister ScalarShiftLeftByteLanes(const VRegister& a, const VRegister& b) {
  VRegister d;
  for (int i = 0; i < 16; ++i) d.u8[i] = static_cast<u8>(a.u8[i] << (b.u8[i] & 7));
  return d;
}

void TestShiftLeftByteLanes() {
  int case_no = 0;
  auto check = [&](const VRegister& a, const VRegister& b) {
    const simde__m128i masked = simde_mm_and_si128(Load(b.u8), simde_mm_set1_epi8(0x7));
    alignas(16) VRegister got;
    Store(got.u8, ShiftLeftLanes<u8>(Load(a.u8), masked));
    alignas(16) VRegister legacy;
    Store(legacy.u8, LegacyShiftLeftLanesU8(Load(a.u8), masked));
    const VRegister scalar = ScalarShiftLeftByteLanes(a, b);
    Check(std::memcmp(got.u8, legacy.u8, 16) == 0, "vslb", "legacy oracle", case_no);
    Check(std::memcmp(got.u8, scalar.u8, 16) == 0, "vslb", "scalar oracle", case_no);
    ++case_no;
  };
  for (int count = 0; count < 8; ++count) {
    for (int block = 0; block < 16; ++block) {
      VRegister a, b;
      for (int i = 0; i < 16; ++i) {
        a.u8[i] = static_cast<u8>(block * 16 + i);
        b.u8[i] = static_cast<u8>(count | ((i & 7) << 4) | (count == 0 && i == 3 ? 0x80 : 0));
      }
      check(a, b);
    }
  }
  for (int i = 0; i < 20000; ++i) {
    const VRegister a = RandomRegister(), b = RandomRegister();
    check(a, b);
  }
}

template <int kImm8>
simde__m128 LegacyVmsum(simde__m128 a, simde__m128 b) {
  const simde__m128 r = simde_mm_dp_ps(a, b, kImm8);
  const simde__m128i exponent_mask = simde_mm_set1_epi32(0x7F800000);
  const simde__m128i exponent = simde_mm_and_si128(simde_mm_castps_si128(r), exponent_mask);
  if (simde_mm_movemask_epi8(simde_mm_cmpeq_epi32(exponent, exponent_mask)) != 0)
    return rex::ppc::detail::DotProductNonFinite(a, b, r, kImm8);
  return r;
}

bool IsFiniteBits(u32 bits) {
  return (bits & 0x7F800000u) != 0x7F800000u;
}

bool AllIncludedFinite(const VRegister& a, const VRegister& b, bool four) {
  for (int lane = four ? 0 : 1; lane < 4; ++lane) {
    if (!IsFiniteBits(a.u32[lane]) || !IsFiniteBits(b.u32[lane])) return false;
  }
  return true;
}

bool AllSmallExactInts(const VRegister& a, const VRegister& b, bool four) {
  for (int lane = four ? 0 : 1; lane < 4; ++lane) {
    const float av = std::bit_cast<float>(a.u32[lane]);
    const float bv = std::bit_cast<float>(b.u32[lane]);
    if (std::trunc(av) != av || std::fabs(av) > 1024.0f) return false;
    if (std::trunc(bv) != bv || std::fabs(bv) > 1024.0f) return false;
  }
  return true;
}

u32 ScalarVmsumFiniteBits(const VRegister& a, const VRegister& b, bool four) {
  double products[4] = {};
  for (int lane = four ? 0 : 1; lane < 4; ++lane) {
    products[lane] = static_cast<double>(std::bit_cast<float>(a.u32[lane])) *
                     static_cast<double>(std::bit_cast<float>(b.u32[lane]));
  }
  const float sum = static_cast<float>((products[1] + products[3]) +
                                       (products[0] + products[2]));
  u32 bits = std::bit_cast<u32>(sum);
  if (!IsFiniteBits(bits)) bits = 0x7FC00000u;
  return bits;
}

void CheckVmsum(const char* op, int case_no, const VRegister& a, const VRegister& b,
                simde__m128 got, simde__m128 legacy, bool four) {
  alignas(16) VRegister got_reg, legacy_reg;
  Store(got_reg.u8, simde_mm_castps_si128(got));
  Store(legacy_reg.u8, simde_mm_castps_si128(legacy));
  Check(std::memcmp(got_reg.u8, legacy_reg.u8, 16) == 0, op, "legacy oracle", case_no);
  const bool legacy_nonfinite = !IsFiniteBits(legacy_reg.u32[0]);
  if (AllIncludedFinite(a, b, four) &&
      (legacy_nonfinite || AllSmallExactInts(a, b, four))) {
    const u32 want = ScalarVmsumFiniteBits(a, b, four);
    const u32 want_bits[4] = {want, want, want, want};
    Check(std::memcmp(got_reg.u32, want_bits, 16) == 0, op, "scalar oracle", case_no);
  }
}

void TestVmsum3() {
  constexpr u32 kQNaN = 0x7FC00000u;
  constexpr u32 kPlusInf = 0x7F800000u;
  constexpr u32 kMinusInf = 0xFF800000u;
  constexpr u32 kMaxFloat = 0x7F7FFFFFu;
  constexpr u32 kMinusMax = 0xFF7FFFFFu;
  constexpr u32 kOne = 0x3F800000u;
  constexpr u32 kTwo = 0x40000000u;
  const u32 edges[] = {0u, 0x80000000u, 0x00000001u, 0x007FFFFFu, 0x00800000u,
                       kOne, 0xBF800000u, kTwo, kMaxFloat, kMinusMax, kPlusInf,
                       kMinusInf, kQNaN, 0x7FC12345u, 0x7FC00001u, 0x7F800001u,
                       0xFFC00001u, 0x5F800000u, 0x5F000000u, 0x4F000000u};
  int case_no = 0;
  auto check = [&](const VRegister& a, const VRegister& b) {
    const simde__m128 ax = simde_mm_castsi128_ps(Load(a.u8));
    const simde__m128 bx = simde_mm_castsi128_ps(Load(b.u8));
    const simde__m128 got = Vmsum3fp128(ax, bx);
    const simde__m128 legacy = LegacyVmsum<0xEF>(ax, bx);
    CheckVmsum("vmsum3", case_no, a, b, got, legacy, false);
    ++case_no;
  };
  auto splat = [](u32 value) {
    VRegister r;
    for (int i = 0; i < 4; ++i) r.u32[i] = value;
    return r;
  };
  for (u32 x : edges) {
    for (u32 y : edges) check(splat(x), splat(y));
  }
  // Mixed edge lanes and the overflow issue 491 case.
  for (int i = 0; i < 512; ++i) {
    VRegister a, b;
    for (int lane = 0; lane < 4; ++lane) {
      a.u32[lane] = edges[(NextRandom() + lane * 7 + i) % (sizeof(edges) / sizeof(edges[0]))];
      b.u32[lane] = edges[(NextRandom() + lane * 5 + i) % (sizeof(edges) / sizeof(edges[0]))];
    }
    check(a, b);
  }
  for (int i = 0; i < 20000; ++i) {
    const VRegister a = RandomRegister(), b = RandomRegister();
    check(a, b);
  }
  for (int i = 0; i < 5000; ++i) {
    VRegister a, b;
    for (int lane = 0; lane < 4; ++lane) {
      a.u32[lane] = std::bit_cast<u32>(static_cast<float>(static_cast<int>(NextRandom() % 33) - 16));
      b.u32[lane] = std::bit_cast<u32>(static_cast<float>(static_cast<int>(NextRandom() % 33) - 16));
    }
    check(a, b);
  }
  VRegister v;
  v.u32[0] = 0;
  v.u32[1] = v.u32[2] = v.u32[3] = kMinusMax;
  const simde__m128 ax = simde_mm_castsi128_ps(Load(v.u8));
  alignas(16) VRegister got;
  Store(got.u8, simde_mm_castps_si128(Vmsum3fp128(ax, ax)));
  const u32 qnan[4] = {kQNaN, kQNaN, kQNaN, kQNaN};
  Check(std::memcmp(got.u32, qnan, 16) == 0, "vmsum3", "overflow QNaN", case_no);
}

void TestVmsum4() {
  constexpr u32 kQNaN = 0x7FC00000u;
  constexpr u32 kPlusInf = 0x7F800000u;
  constexpr u32 kMinusInf = 0xFF800000u;
  constexpr u32 kMaxFloat = 0x7F7FFFFFu;
  constexpr u32 kMinusMax = 0xFF7FFFFFu;
  const u32 edges[] = {0u, 0x80000000u, 0x00000001u, 0x007FFFFFu, 0x00800000u,
                       0x3F800000u, 0xBF800000u, 0x40000000u, kMaxFloat, kMinusMax,
                       kPlusInf, kMinusInf, kQNaN, 0x7FC12345u, 0x7F800001u,
                       0x5F800000u, 0x5F000000u, 0xFFC00001u};
  int case_no = 0;
  auto check = [&](const VRegister& a, const VRegister& b) {
    const simde__m128 ax = simde_mm_castsi128_ps(Load(a.u8));
    const simde__m128 bx = simde_mm_castsi128_ps(Load(b.u8));
    const simde__m128 got = Vmsum4fp128(ax, bx);
    const simde__m128 legacy = LegacyVmsum<0xFF>(ax, bx);
    CheckVmsum("vmsum4", case_no, a, b, got, legacy, true);
    ++case_no;
  };
  auto splat = [](u32 value) {
    VRegister r;
    for (int i = 0; i < 4; ++i) r.u32[i] = value;
    return r;
  };
  for (u32 x : edges) {
    for (u32 y : edges) check(splat(x), splat(y));
  }
  for (int i = 0; i < 512; ++i) {
    VRegister a, b;
    for (int lane = 0; lane < 4; ++lane) {
      a.u32[lane] = edges[(NextRandom() + lane * 7 + i) % (sizeof(edges) / sizeof(edges[0]))];
      b.u32[lane] = edges[(NextRandom() + lane * 5 + i) % (sizeof(edges) / sizeof(edges[0]))];
    }
    check(a, b);
  }
  for (int i = 0; i < 20000; ++i) {
    const VRegister a = RandomRegister(), b = RandomRegister();
    check(a, b);
  }
  for (int i = 0; i < 5000; ++i) {
    VRegister a, b;
    for (int lane = 0; lane < 4; ++lane) {
      a.u32[lane] = std::bit_cast<u32>(static_cast<float>(static_cast<int>(NextRandom() % 33) - 16));
      b.u32[lane] = std::bit_cast<u32>(static_cast<float>(static_cast<int>(NextRandom() % 33) - 16));
    }
    check(a, b);
  }
  VRegister v;
  for (int lane = 0; lane < 4; ++lane) v.u32[lane] = kMinusMax;
  const simde__m128 ax = simde_mm_castsi128_ps(Load(v.u8));
  alignas(16) VRegister got;
  Store(got.u8, simde_mm_castps_si128(Vmsum4fp128(ax, ax)));
  const u32 qnan[4] = {kQNaN, kQNaN, kQNaN, kQNaN};
  Check(std::memcmp(got.u32, qnan, 16) == 0, "vmsum4", "overflow QNaN", case_no);
  VRegister big;
  big.u32[0] = kMaxFloat;
  big.u32[1] = big.u32[2] = big.u32[3] = 0;
  const simde__m128 bx = simde_mm_castsi128_ps(Load(big.u8));
  Store(got.u8, simde_mm_castps_si128(Vmsum4fp128(bx, bx)));
  Check(std::memcmp(got.u32, qnan, 16) == 0, "vmsum4", "lane 0 overflow", case_no);
}

void LegacyStoreVectorBytes(u8* host, const u8* bytes, u32 count) {
  if (count == 16) {
    std::memcpy(host, bytes, 16);
  } else if (count >= 8) {
    std::memcpy(host, bytes, 8);
    std::memcpy(host + count - 8, bytes + count - 8, 8);
  } else if (count >= 4) {
    std::memcpy(host, bytes, 4);
    std::memcpy(host + count - 4, bytes + count - 4, 4);
  } else if (count >= 2) {
    std::memcpy(host, bytes, 2);
    std::memcpy(host + count - 2, bytes + count - 2, 2);
  } else if (count == 1) {
    host[0] = bytes[0];
  }
}

void LegacyStoreVectorLeft(u8* host, u32 ea, simde__m128i v) {
  alignas(16) u8 bytes[16];
  simde_mm_store_si128(reinterpret_cast<simde__m128i*>(bytes), ToGuestByteOrder(v));
  LegacyStoreVectorBytes(host, bytes, 16 - (ea & 0xF));
}

void TestStoreVectorLeft() {
  int case_no = 0;
  auto check = [&](const VRegister& a, u32 ea) {
    const simde__m128i v = Load(a.u8);
    alignas(16) u8 got_buf[48], legacy_buf[48], scalar_buf[48];
    for (int i = 0; i < 48; ++i) {
      got_buf[i] = legacy_buf[i] = scalar_buf[i] = 0xA5;
    }
    u8* got_host = got_buf + 16;
    u8* legacy_host = legacy_buf + 16;
    u8* scalar_host = scalar_buf + 16;
    StoreVectorLeft(got_host, ea, v);
    LegacyStoreVectorLeft(legacy_host, ea, v);
    const u32 count = 16 - (ea & 0xF);
    for (u32 i = 0; i < count; ++i) scalar_host[i] = a.u8[15 - i];
    Check(std::memcmp(got_buf, legacy_buf, 48) == 0, "storevectorleft", "legacy oracle",
          case_no);
    Check(std::memcmp(got_buf, scalar_buf, 48) == 0, "storevectorleft", "scalar oracle",
          case_no);
    ++case_no;
  };
  const VRegister patterns[] = {
      {},
      {{-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1}},
      {{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15}},
  };
  for (int offset = 0; offset < 16; ++offset) {
    for (const auto& a : patterns) check(a, static_cast<u32>(offset) | 0x12345600u);
    for (int i = 0; i < 1000; ++i) {
      const VRegister a = RandomRegister();
      check(a, static_cast<u32>(NextRandom() & ~0xFu) | static_cast<u32>(offset));
    }
  }
}

void LegacyStoreVectorRight(u8* host, u32 ea, simde__m128i v) {
  alignas(16) u8 bytes[16];
  simde_mm_store_si128(reinterpret_cast<simde__m128i*>(bytes), ToGuestByteOrder(v));
  const u32 count = ea & 0xF;
  LegacyStoreVectorBytes(host, bytes + 16 - count, count);
}

void TestStoreVectorRight() {
  int case_no = 0;
  auto check = [&](const VRegister& a, u32 ea) {
    const simde__m128i v = Load(a.u8);
    alignas(16) u8 got_buf[48], legacy_buf[48], scalar_buf[48];
    for (int i = 0; i < 48; ++i) {
      got_buf[i] = legacy_buf[i] = scalar_buf[i] = 0xA5;
    }
    u8* got_host = got_buf + 16;
    u8* legacy_host = legacy_buf + 16;
    u8* scalar_host = scalar_buf + 16;
    StoreVectorRight(got_host, ea, v);
    LegacyStoreVectorRight(legacy_host, ea, v);
    const u32 count = ea & 0xF;
    for (u32 i = 0; i < count; ++i) scalar_host[i] = a.u8[count - 1 - i];
    Check(std::memcmp(got_buf, legacy_buf, 48) == 0, "storevectorright", "legacy oracle",
          case_no);
    Check(std::memcmp(got_buf, scalar_buf, 48) == 0, "storevectorright", "scalar oracle",
          case_no);
    ++case_no;
  };
  const VRegister patterns[] = {
      {},
      {{-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1}},
      {{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15}},
  };
  for (int count = 0; count < 16; ++count) {
    for (const auto& a : patterns) check(a, static_cast<u32>(count) | 0x12345600u);
    for (int i = 0; i < 1000; ++i) {
      const VRegister a = RandomRegister();
      check(a, static_cast<u32>(NextRandom() & ~0xFu) | static_cast<u32>(count));
    }
  }
}

void LegacyStoreVectorPair(u8* left_host, u32 left_ea, u8* right_host, u32 right_ea,
                           simde__m128i v) {
  if (right_ea == left_ea + 16 && right_host == left_host + (16 - (left_ea & 0xF))) {
    simde_mm_storeu_si128(reinterpret_cast<simde__m128i*>(left_host), ToGuestByteOrder(v));
    return;
  }
  LegacyStoreVectorLeft(left_host, left_ea, v);
  LegacyStoreVectorRight(right_host, right_ea, v);
}

void TestStoreVectorPair() {
  int case_no = 0;
  auto check = [&](const VRegister& a, u32 left_ea, u32 right_ea, bool jump_right) {
    const simde__m128i v = Load(a.u8);
    constexpr size_t kSize = 0x1100;
    const size_t jump = jump_right ? 0x1000 : 0;
    alignas(16) std::array<u8, kSize> got_buf, legacy_buf, scalar_buf;
    for (size_t i = 0; i < kSize; ++i) {
      got_buf[i] = legacy_buf[i] = scalar_buf[i] = 0xA5;
    }
    u8* got_left = got_buf.data() + left_ea;
    u8* legacy_left = legacy_buf.data() + left_ea;
    u8* scalar_left = scalar_buf.data() + left_ea;
    u8* got_right = got_buf.data() + jump + (right_ea & ~0xFu);
    u8* legacy_right = legacy_buf.data() + jump + (right_ea & ~0xFu);
    u8* scalar_right = scalar_buf.data() + jump + (right_ea & ~0xFu);
    StoreVectorPair(got_left, left_ea, got_right, right_ea, v);
    LegacyStoreVectorPair(legacy_left, left_ea, legacy_right, right_ea, v);
    const u32 left_count = 16 - (left_ea & 0xF);
    const u32 right_count = right_ea & 0xF;
    if (right_ea == left_ea + 16 && got_right == got_left + left_count) {
      for (u32 i = 0; i < 16; ++i) scalar_left[i] = a.u8[15 - i];
    } else {
      for (u32 i = 0; i < left_count; ++i) scalar_left[i] = a.u8[15 - i];
      for (u32 i = 0; i < right_count; ++i) scalar_right[i] = a.u8[right_count - 1 - i];
    }
    Check(std::memcmp(got_buf.data(), legacy_buf.data(), kSize) == 0, "storevectorpair",
          "legacy oracle", case_no);
    Check(std::memcmp(got_buf.data(), scalar_buf.data(), kSize) == 0, "storevectorpair",
          "scalar oracle", case_no);
    ++case_no;
  };
  const VRegister patterns[] = {
      {},
      {{-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1}},
      {{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15}},
  };
  for (u32 off = 0; off < 16; ++off) {
    for (const auto& a : patterns) check(a, 16 + off, 32 + off, false);
    for (int i = 0; i < 100; ++i) {
      const VRegister a = RandomRegister();
      check(a, 16 + off, 32 + off, false);
      check(a, 21, 41, false);
      check(a, 21, 41, true);
    }
  }
}

simde__m128 LegacyConvertUnsigned(simde__m128i src1) {
  simde__m128i xmm1 = simde_mm_add_epi32(src1, simde_mm_set1_epi32(127));
  simde__m128i xmm0 = simde_mm_slli_epi32(src1, 31 - 8);
  xmm0 = simde_mm_srli_epi32(xmm0, 31);
  xmm0 = simde_mm_add_epi32(xmm0, xmm1);
  xmm0 = simde_mm_srai_epi32(xmm0, 8);
  xmm0 = simde_mm_add_epi32(xmm0, simde_mm_set1_epi32(0x4F800000));
  simde__m128 xmm2 = simde_mm_cvtepi32_ps(src1);
  return simde_mm_blendv_ps(xmm2, simde_mm_castsi128_ps(xmm0), simde_mm_castsi128_ps(src1));
}

u32 ScalarRoundUnsignedToFloat(u32 x, u32 mode) {
  if (x == 0) return 0;
  const int k = 31 - std::countl_zero(x);
  if (k <= 23) return std::bit_cast<u32>(static_cast<float>(x));
  const int shift = k - 23;
  u64 sig = x >> shift;
  const u64 rem = x & ((1ull << shift) - 1);
  const u64 half = 1ull << (shift - 1);
  bool round_up = false;
  if (mode == SIMDE_MM_ROUND_NEAREST) {
    round_up = rem > half || (rem == half && (sig & 1));
  } else if (mode == SIMDE_MM_ROUND_UP) {
    round_up = rem != 0;
  }
  if (round_up) ++sig;
  int exp = k;
  if (sig == (1ull << 24)) {
    sig >>= 1;
    ++exp;
  }
  return (static_cast<u32>(exp + 127) << 23) | (static_cast<u32>(sig) & 0x7FFFFF);
}

u32 ScalarConvertUnsigned(u32 x, u32 mode) {
  const u32 effective = (x & 0x80000000u) != 0 ? SIMDE_MM_ROUND_NEAREST : mode;
  return ScalarRoundUnsignedToFloat(x, effective);
}

void TestConvertUnsigned() {
  const u32 modes[] = {SIMDE_MM_ROUND_NEAREST, SIMDE_MM_ROUND_TOWARD_ZERO,
                       SIMDE_MM_ROUND_UP, SIMDE_MM_ROUND_DOWN};
  const u32 edges[] = {0u, 1u, 2u, 3u, 0x7FFFFFu, 0x800000u, 0x800001u, 0xFFFFFFu,
                       0x1000000u, 0x1000001u, 0x12345678u, 0x7FFFFFF0u, 0x7FFFFFFFu,
                       0x80000000u, 0x80000001u, 0x80000003u, 0xFFFFFF00u, 0xFFFFFF01u,
                       0xFFFFFF80u, 0xFFFFFFFEu, 0xFFFFFFFFu, 0xA5A5A5A5u};
  const u32 saved = simde_mm_getcsr();
  int case_no = 0;
  for (u32 mode : modes) {
    simde_mm_setcsr((saved & ~static_cast<u32>(SIMDE_MM_ROUND_MASK)) | mode);
    auto check = [&](const u32 (&in)[4]) {
      const simde__m128i v = simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(in));
      alignas(16) u32 got[4], legacy[4];
      simde_mm_store_si128(reinterpret_cast<simde__m128i*>(got),
                           simde_mm_castps_si128(Convert<f32, u32>(v, simde_mm_getcsr())));
      simde_mm_store_si128(reinterpret_cast<simde__m128i*>(legacy),
                           simde_mm_castps_si128(LegacyConvertUnsigned(v)));
      Check(std::memcmp(got, legacy, 16) == 0, "convert", "legacy oracle", case_no);
      u32 scalar[4];
      for (int lane = 0; lane < 4; ++lane) scalar[lane] = ScalarConvertUnsigned(in[lane], mode);
      Check(std::memcmp(got, scalar, 16) == 0, "convert", "scalar oracle", case_no);
      ++case_no;
    };
    for (int i = 0; i < static_cast<int>(sizeof(edges) / sizeof(edges[0])); i += 4) {
      alignas(16) u32 in[4];
      for (int lane = 0; lane < 4; ++lane) {
        in[lane] = edges[(i + lane) % (sizeof(edges) / sizeof(edges[0]))];
      }
      check(in);
    }
    for (int i = 0; i < 5000; ++i) {
      alignas(16) u32 in[4];
      for (int lane = 0; lane < 4; ++lane) {
        const u64 r = (static_cast<u64>(NextRandom()) << 32) | NextRandom();
        in[lane] = static_cast<u32>(r);
      }
      check(in);
    }
  }
  simde_mm_setcsr(saved);
}

void TestFpscrCsrSync() {
  const u32 saved = simde_mm_getcsr();
  FPSCRRegister fpscr{};
  fpscr.LoadFromHost();
  Check(fpscr.csr == simde_mm_getcsr(), "fpscr", "LoadFromHost matches host", 0);
  const u32 modes[] = {kRoundNearest, kRoundTowardZero, kRoundUp, kRoundDown};
  int case_no = 1;
  for (u32 mode : modes) {
    fpscr.StoreToHost(mode);
    Check((fpscr.csr & FPSCRRegister::kRoundMaskVal) ==
              (simde_mm_getcsr() & FPSCRRegister::kRoundMaskVal),
          "fpscr", "StoreToHost rounding matches host", case_no);
    Check(fpscr.LoadFromHost() == mode, "fpscr", "LoadFromHost reads mode", case_no);
    ++case_no;
  }
  fpscr.StoreToHost(kRoundNearest);
  fpscr.SetFlushMode(true);
  Check((fpscr.csr & FPSCRRegister::kFlushMask) ==
            (simde_mm_getcsr() & FPSCRRegister::kFlushMask),
        "fpscr", "SetFlushMode matches host", case_no);
  fpscr.SetFlushMode(false);
  const u32 up = (fpscr.csr & ~static_cast<u32>(FPSCRRegister::kRoundMaskVal)) |
                 FPSCRRegister::Platform::kGuestToHost[kRoundUp];
  fpscr.SetCSR(up);
  Check(fpscr.csr == up, "fpscr", "SetCSR updates csr", case_no);
  Check((simde_mm_getcsr() & FPSCRRegister::kRoundMaskVal) ==
            (up & FPSCRRegister::kRoundMaskVal),
        "fpscr", "SetCSR writes host", case_no);
  FPSCRRegister::Platform::SetCSR(saved);
}

namespace pack_detail = rex::ppc::simd::detail;

template <u32 Type>
u64 LegacyPackElements(const VRegister& source, u8& saturated) {
  if constexpr (Type == 0) {
    const auto bits = simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(source.u32));
    const auto offset = simde_mm_sub_epi32(bits, simde_mm_set1_epi32(0x40400000));
    const auto negative = simde_mm_srai_epi32(bits, 31);
    const auto below =
        simde_mm_or_si128(negative, simde_mm_cmpgt_epi32(simde_mm_setzero_si128(), offset));
    const auto above =
        simde_mm_andnot_si128(below, simde_mm_cmpgt_epi32(offset, simde_mm_set1_epi32(255)));
    const auto not_a_number = simde_mm_cmpgt_epi32(
        simde_mm_and_si128(bits, simde_mm_set1_epi32(0x7FFFFFFF)),
        simde_mm_set1_epi32(0x7F800000));
    const auto outside = simde_mm_andnot_si128(not_a_number, simde_mm_or_si128(below, above));
    saturated = simde_mm_movemask_epi8(outside) != 0 ? 1 : 0;
    const auto clamped =
        simde_mm_andnot_si128(simde_mm_or_si128(below, not_a_number),
                              simde_mm_or_si128(simde_mm_and_si128(above, simde_mm_set1_epi32(255)),
                                                simde_mm_andnot_si128(above, offset)));
    const auto bytes = simde_mm_shuffle_epi8(
        clamped, simde_mm_set_epi8(-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, 0, 12, 8, 4));
    return static_cast<u32>(simde_mm_cvtsi128_si32(bytes));
  } else {
    constexpr const pack_detail::PackLayout& kLayout = pack_detail::kPackLayouts[Type];
    u64 packed = 0;
    for (u32 i = 0; i < kLayout.count; ++i) {
      const u32 bits = source.u32[3 - i];
      const pack_detail::PackField& lane = kLayout.lanes[i];
      const u64 field = kLayout.half
                            ? pack_detail::PackHalf(bits)
                            : pack_detail::PackInteger(bits, pack_detail::kPackD3DRanges[Type][i], lane,
                                                  saturated);
      packed |= field << lane.shift;
    }
    return packed;
  }
}

template <u32 Type, u32 Mask, u32 Shift>
void LegacyPackD3D(VRegister& dest, const VRegister& source, u8& saturated) {
  saturated = 0;
  const u64 packed = LegacyPackElements<Type>(source, saturated);
  const u32 lo = static_cast<u32>(packed);
  const u32 hi = static_cast<u32>(packed >> 32);
  if constexpr (Mask == 3 && Shift == 3) {
    dest.u32[0] = hi;
  } else {
    dest.u32[Shift] = lo;
    if constexpr (Mask >= 2 && Shift < 3) dest.u32[Shift + 1] = hi;
  }
}

u64 ScalarPackField(u32 bits, const pack_detail::PackField& lane,
                    const pack_detail::PackRange& range,
                    bool half, u8& saturated) {
  if (half) {
    const u32 sign = (bits >> 16) & 0x8000u;
    const u32 magnitude = bits & 0x7FFFFFFFu;
    if (magnitude > 0x477FE000u) return sign | 0x7FFFu;
    const u32 exponent = magnitude >> 23;
    if (exponent <= 0x70u) return sign;
    return sign | (((exponent - 0x70u) << 10) + ((magnitude & 0x7FE000u) >> 13));
  }
  const u64 mask = (u64{1} << lane.width) - 1;
  if ((bits & 0x7FFFFFFFu) > 0x7F800000u) return lane.nan_field;
  i64 k = (bits >> 31) != 0 ? -0x100000000LL : static_cast<i64>(bits) - 0x40400000LL;
  if (range.checked) {
    const i64 low = static_cast<i64>(range.low);
    const i64 high = static_cast<i64>(range.high);
    if (k < low || k > high) {
      saturated = 1;
      k = k < low ? low : high;
    }
  }
  return static_cast<u64>(k) & mask;
}

template <u32 Type, u32 Mask, u32 Shift>
void ScalarPackD3D(VRegister& dest, const VRegister& source, u8& saturated) {
  saturated = 0;
  constexpr const pack_detail::PackLayout& kLayout = pack_detail::kPackLayouts[Type];
  u64 packed = 0;
  for (u32 i = 0; i < kLayout.count; ++i) {
    const pack_detail::PackField& lane = kLayout.lanes[i];
    const u64 field =
        ScalarPackField(source.u32[3 - i], lane, pack_detail::kPackD3DRanges[Type][i], kLayout.half,
                        saturated);
    packed |= field << lane.shift;
  }
  const u32 lo = static_cast<u32>(packed);
  const u32 hi = static_cast<u32>(packed >> 32);
  if constexpr (Mask == 3 && Shift == 3) {
    dest.u32[0] = hi;
  } else {
    dest.u32[Shift] = lo;
    if constexpr (Mask >= 2 && Shift < 3) dest.u32[Shift + 1] = hi;
  }
}

template <u32 Type, u32 Mask, u32 Shift>
void CheckPackCase(const VRegister& source, int& case_no) {
  VRegister got, legacy, scalar;
  for (int i = 0; i < 4; ++i) got.u32[i] = legacy.u32[i] = scalar.u32[i] = 0xCDCDCDCDu;
  const u8 got_sat = PackD3D<Type, Mask, Shift>(got, source);
  u8 legacy_sat = 0;
  LegacyPackD3D<Type, Mask, Shift>(legacy, source, legacy_sat);
  u8 scalar_sat = 0;
  ScalarPackD3D<Type, Mask, Shift>(scalar, source, scalar_sat);
  Check(got_sat == legacy_sat && std::memcmp(got.u32, legacy.u32, 16) == 0, "vpkd3d128",
        "legacy oracle", case_no);
  Check(got_sat == scalar_sat && std::memcmp(got.u32, scalar.u32, 16) == 0, "vpkd3d128",
        "scalar oracle", case_no);
  VRegister place_scalar = source;
  u8 place_scalar_sat = 0;
  ScalarPackD3D<Type, Mask, Shift>(place_scalar, source, place_scalar_sat);
  VRegister in_place = source;
  const u8 place_sat = PackD3D<Type, Mask, Shift>(in_place, in_place);
  Check(place_sat == place_scalar_sat &&
            std::memcmp(in_place.u32, place_scalar.u32, 16) == 0,
        "vpkd3d128", "in place", case_no);
  ++case_no;
}

template <u32 Type, u32 Mask, u32 Shift>
void RunPackCombo(const VRegister (&inputs)[96], int& case_no) {
  for (const VRegister& source : inputs) CheckPackCase<Type, Mask, Shift>(source, case_no);
}
template <u32 Type, u32 Mask>
void RunPackMask(const VRegister (&inputs)[96], int& case_no) {
  RunPackCombo<Type, Mask, 0>(inputs, case_no);
  RunPackCombo<Type, Mask, 1>(inputs, case_no);
  RunPackCombo<Type, Mask, 2>(inputs, case_no);
  RunPackCombo<Type, Mask, 3>(inputs, case_no);
}
template <u32 Type>
void RunPackType(const VRegister (&inputs)[96], int& case_no) {
  RunPackMask<Type, 0>(inputs, case_no);
  RunPackMask<Type, 1>(inputs, case_no);
  RunPackMask<Type, 2>(inputs, case_no);
  RunPackMask<Type, 3>(inputs, case_no);
}

void TestPackD3D() {
  VRegister inputs[96]{};
  const u32 edges[] = {0u, 0x40400000u, 0x40400001u, 0x403FFFFFu, 0x4040007Fu,
                       0x404000FFu, 0x40400100u, 0x404001FFu, 0x40400200u,
                       0x403FFF00u, 0x403F8001u, 0x40407FFFu, 0x4040FFF0u,
                       0x403FC000u, 0x407FF000u, 0x40800000u, 0x3F800000u,
                       0xC0400000u, 0xC2C80000u, 0x42C80000u, 0x7F800000u,
                       0xFF800000u, 0x7FC00000u, 0x7F800001u, 0xFFFFFFFFu,
                       0x7F7FFFFFu, 0x00000000u, 0x80000000u, 0x477FE000u,
                       0x477FF000u, 0x38800000u, 0x38000000u, 0x0F800000u,
                       0xDF800000u, 0x4E9A5A5Au};
  for (int i = 0; i < 64; ++i) {
    for (int lane = 0; lane < 4; ++lane) {
      inputs[i].u32[lane] = edges[(i * 4 + lane) % (sizeof(edges) / sizeof(edges[0]))];
    }
  }
  for (int i = 64; i < 96; ++i) inputs[i] = RandomRegister();
  for (int lane = 0; lane < 4; ++lane) {
    inputs[64].u32[lane] = 0x404000FFu;  // offset 255: largest in-range type 0 field
    inputs[65].u32[lane] = 0x40400100u;  // offset 256: first saturating type 0 field
  }
  int case_no = 0;
  RunPackType<0>(inputs, case_no);
  RunPackType<1>(inputs, case_no);
  RunPackType<2>(inputs, case_no);
  RunPackType<3>(inputs, case_no);
  RunPackType<4>(inputs, case_no);
  RunPackType<5>(inputs, case_no);
  RunPackType<6>(inputs, case_no);
}

simde__m128i LegacyConvertSaturateI32(simde__m128 src1) {
  simde__m128 xmm2 = simde_mm_cmpunord_ps(src1, src1);
  simde__m128i xmm0 = simde_mm_cvttps_epi32(src1);
  simde__m128i xmm1 = simde_mm_cmpeq_epi32(xmm0, simde_mm_set1_epi32(INT_MIN));
  xmm1 = simde_mm_andnot_si128(simde_mm_castps_si128(src1), xmm1);
  simde__m128 dest = simde_mm_blendv_ps(simde_mm_castsi128_ps(xmm0),
                                        simde_mm_castsi128_ps(simde_mm_set1_epi32(INT_MAX)),
                                        simde_mm_castsi128_ps(xmm1));
  return simde_mm_andnot_si128(simde_mm_castps_si128(xmm2), simde_mm_castps_si128(dest));
}

simde__m128i LegacyConvertSaturateU32(simde__m128 src1) {
  simde__m128 nan_mask = simde_mm_cmpunord_ps(src1, src1);
  simde__m128 neg_mask = simde_mm_cmplt_ps(src1, simde_mm_setzero_ps());
  simde__m128 max_val = simde_mm_set1_ps(4294967295.0f);
  simde__m128 overflow_mask = simde_mm_cmpge_ps(src1, max_val);
  simde__m128 clamped = simde_mm_min_ps(simde_mm_max_ps(src1, simde_mm_setzero_ps()), max_val);
  simde__m128 half_range = simde_mm_set1_ps(2147483648.0f);
  simde__m128 high_bit_mask = simde_mm_cmpge_ps(clamped, half_range);
  simde__m128 adjusted = simde_mm_sub_ps(clamped, simde_mm_and_ps(high_bit_mask, half_range));
  simde__m128i result = simde_mm_or_si128(
      simde_mm_cvttps_epi32(adjusted),
      simde_mm_and_si128(simde_mm_castps_si128(high_bit_mask), simde_mm_set1_epi32(INT_MIN)));
  result = simde_mm_andnot_si128(simde_mm_castps_si128(nan_mask), result);
  result = simde_mm_andnot_si128(simde_mm_castps_si128(neg_mask), result);
  return simde_mm_or_si128(
      simde_mm_andnot_si128(simde_mm_castps_si128(overflow_mask), result),
      simde_mm_and_si128(simde_mm_castps_si128(overflow_mask), simde_mm_set1_epi32(-1)));
}

u32 ScalarSaturateI32(float f) {
  if (std::isnan(f)) return 0;
  if (f >= 2147483648.0f) return 0x7FFFFFFFu;
  if (f <= -2147483648.0f) return 0x80000000u;
  return std::bit_cast<u32>(static_cast<i32>(std::trunc(f)));
}

u32 ScalarSaturateU32(float f) {
  if (std::isnan(f) || f < 0.0f) return 0;
  if (f >= 4294967296.0f) return 0xFFFFFFFFu;
  return static_cast<u32>(std::trunc(f));
}

bool ScalarConvertSaturating(float f, bool is_signed) {
  if (std::isnan(f)) return false;
  return is_signed ? (f >= 0x1p31f || f < -0x1p31f) : (f >= 0x1p32f || f <= -1.0f);
}
void TestConvertSaturate() {
  const u32 edges[] = {0x7FC00000u, 0x7F800001u, 0xFFC00001u, 0x7F800000u, 0xFF800000u,
                       0x7F7FFFFFu, 0xFF7FFFFFu, 0x4F000000u, 0x4EFFFFFFu, 0xCF000000u,
                       0xCF000001u, 0x4F800000u, 0x4F7FFFFFu, 0xBF800000u, 0xBF000000u,
                       0x80000000u, 0x00000000u, 0x00000001u, 0x007FFFFFu, 0x3F800000u,
                       0x4F000001u, 0xFEFFFFFFu, 0x7FBFFFFFu};
  int case_no = 0;
  auto check = [&](const float (&in)[4]) {
    const simde__m128 v = simde_mm_load_ps(in);
    alignas(16) u32 got_i32[4], legacy_i32[4], got_u32[4], legacy_u32[4];
    simde_mm_store_si128(reinterpret_cast<simde__m128i*>(got_i32),
                         ConvertSaturate<i32, f32>(v));
    simde_mm_store_si128(reinterpret_cast<simde__m128i*>(legacy_i32),
                         LegacyConvertSaturateI32(v));
    simde_mm_store_si128(reinterpret_cast<simde__m128i*>(got_u32),
                         ConvertSaturate<u32, f32>(v));
    simde_mm_store_si128(reinterpret_cast<simde__m128i*>(legacy_u32),
                         LegacyConvertSaturateU32(v));
    Check(std::memcmp(got_i32, legacy_i32, 16) == 0, "vctsxs", "legacy oracle", case_no);
    Check(std::memcmp(got_u32, legacy_u32, 16) == 0, "vctuxs", "legacy oracle", case_no);
    const bool got_sat_s = IsConvertSaturating<true>(v);
    const bool got_sat_u = IsConvertSaturating<false>(v);
    bool scalar_sat_s = false, scalar_sat_u = false;
    for (int lane = 0; lane < 4; ++lane) {
      const u32 want_i32 = ScalarSaturateI32(in[lane]);
      const u32 want_u32 = ScalarSaturateU32(in[lane]);
      Check(got_i32[lane] == want_i32, "vctsxs", "scalar oracle", case_no);
      Check(got_u32[lane] == want_u32, "vctuxs", "scalar oracle", case_no);
      scalar_sat_s |= ScalarConvertSaturating(in[lane], true);
      scalar_sat_u |= ScalarConvertSaturating(in[lane], false);
    }
    Check(got_sat_s == scalar_sat_s, "vctsxs", "saturation flag", case_no);
    Check(got_sat_u == scalar_sat_u, "vctuxs", "saturation flag", case_no);
    ++case_no;
  };
  for (int i = 0; i < static_cast<int>(sizeof(edges) / sizeof(edges[0])); i += 4) {
    alignas(16) float in[4];
    for (int lane = 0; lane < 4; ++lane) {
      in[lane] = std::bit_cast<float>(
          edges[(i + lane) % (sizeof(edges) / sizeof(edges[0]))]);
    }
    check(in);
  }
  for (int i = 0; i < 20000; ++i) {
    alignas(16) float in[4];
    for (int lane = 0; lane < 4; ++lane) {
      in[lane] = std::bit_cast<float>(static_cast<u32>(NextRandom()));
    }
    check(in);
  }
  alignas(16) const float const_in[4] = {5.0e9f, __builtin_inff(), __builtin_nanf(""), -1.0f};
  alignas(16) u32 const_out[4];
  simde_mm_store_si128(
      reinterpret_cast<simde__m128i*>(const_out),
      ConvertSaturate<u32, f32>(simde_mm_load_ps(const_in)));
  const u32 expected[4] = {0xFFFFFFFFu, 0xFFFFFFFFu, 0u, 0u};
  Check(std::memcmp(const_out, expected, 16) == 0, "vctuxs", "constant fold", case_no);
}

// The 5cdc6f839 flag helpers, copied verbatim as the legacy oracle for the live helpers.
bool LegacyAnyLaneDiffers(simde__m128i wrapped, simde__m128i saturated) {
  return simde_mm_movemask_epi8(simde_mm_cmpeq_epi8(wrapped, saturated)) != 0xFFFF;
}

template <u32 Bits, bool Signed>
bool LegacyAddSaturating(simde__m128i a, simde__m128i b) {
  if constexpr (Bits == 8) {
    return LegacyAnyLaneDiffers(simde_mm_add_epi8(a, b),
                                Signed ? simde_mm_adds_epi8(a, b) : simde_mm_adds_epu8(a, b));
  } else if constexpr (Bits == 16) {
    return LegacyAnyLaneDiffers(simde_mm_add_epi16(a, b),
                                Signed ? simde_mm_adds_epi16(a, b) : simde_mm_adds_epu16(a, b));
  } else if constexpr (Signed) {
    const auto sum = simde_mm_add_epi32(a, b);
    const auto overflow =
        simde_mm_and_si128(simde_mm_xor_si128(a, sum), simde_mm_xor_si128(b, sum));
    return simde_mm_movemask_ps(simde_mm_castsi128_ps(overflow)) != 0;
  } else {
    const auto sum = simde_mm_add_epi32(a, b);
    return simde_mm_movemask_epi8(simde_mm_cmpeq_epi32(simde_mm_max_epu32(a, sum), sum)) != 0xFFFF;
  }
}

template <u32 Bits, bool Signed>
bool LegacySubSaturating(simde__m128i a, simde__m128i b) {
  if constexpr (Bits == 8) {
    return LegacyAnyLaneDiffers(simde_mm_sub_epi8(a, b),
                                Signed ? simde_mm_subs_epi8(a, b) : simde_mm_subs_epu8(a, b));
  } else if constexpr (Bits == 16) {
    return LegacyAnyLaneDiffers(simde_mm_sub_epi16(a, b),
                                Signed ? simde_mm_subs_epi16(a, b) : simde_mm_subs_epu16(a, b));
  } else if constexpr (Signed) {
    const auto difference = simde_mm_sub_epi32(a, b);
    const auto overflow =
        simde_mm_and_si128(simde_mm_xor_si128(a, b), simde_mm_xor_si128(a, difference));
    return simde_mm_movemask_ps(simde_mm_castsi128_ps(overflow)) != 0;
  } else {
    return simde_mm_movemask_epi8(simde_mm_cmpeq_epi32(simde_mm_max_epu32(a, b), a)) != 0xFFFF;
  }
}

template <u32 SourceBits, bool SignedDest>
bool LegacyPackSaturating(simde__m128i a, simde__m128i b) {
  constexpr u32 kDestBits = SourceBits / 2;
  constexpr u32 kRange = (1u << kDestBits) - 1;
  constexpr u32 kLow = SignedDest ? (0u - (1u << (kDestBits - 1))) : 0u;
  if constexpr (SourceBits == 16) {
    const auto low = simde_mm_set1_epi16(static_cast<i16>(kLow));
    const auto range = simde_mm_set1_epi16(static_cast<i16>(kRange));
    const auto outside = simde_mm_or_si128(simde_mm_subs_epu16(simde_mm_sub_epi16(a, low), range),
                                           simde_mm_subs_epu16(simde_mm_sub_epi16(b, low), range));
    return simde_mm_movemask_epi8(simde_mm_cmpeq_epi8(outside, simde_mm_setzero_si128())) != 0xFFFF;
  } else {
    const auto low = simde_mm_set1_epi32(static_cast<i32>(kLow));
    const auto range = simde_mm_set1_epi32(static_cast<i32>(kRange));
    const auto first = simde_mm_sub_epi32(a, low);
    const auto second = simde_mm_sub_epi32(b, low);
    const auto inside =
        simde_mm_and_si128(simde_mm_cmpeq_epi32(simde_mm_max_epu32(first, range), range),
                           simde_mm_cmpeq_epi32(simde_mm_max_epu32(second, range), range));
    return simde_mm_movemask_epi8(inside) != 0xFFFF;
  }
}

template <typename T>
void CheckSaturatingAdd(const VRegister& va, const VRegister& vb, int& case_no) {
  constexpr int kLanes = 16 / sizeof(T);
  alignas(16) T a[kLanes], b[kLanes], got[kLanes], want[kLanes];
  std::memcpy(a, va.u8, 16);
  std::memcpy(b, vb.u8, 16);
  const simde__m128i vi_a = Load(va.u8);
  const simde__m128i vi_b = Load(vb.u8);
  u8 sat = 0;
  simde_mm_store_si128(reinterpret_cast<simde__m128i*>(got), SaturatingAdd<T>(vi_a, vi_b, sat));
  bool want_sat = false;
  for (int i = 0; i < kLanes; ++i) {
    if constexpr (std::is_signed_v<T>) {
      const i64 sum = static_cast<i64>(a[i]) + static_cast<i64>(b[i]);
      constexpr i64 low = std::numeric_limits<T>::min();
      constexpr i64 high = std::numeric_limits<T>::max();
      if (sum < low) {
        want[i] = static_cast<T>(low);
        want_sat = true;
      } else if (sum > high) {
        want[i] = static_cast<T>(high);
        want_sat = true;
      } else {
        want[i] = static_cast<T>(sum);
      }
    } else {
      const u64 sum = static_cast<u64>(a[i]) + static_cast<u64>(b[i]);
      constexpr u64 high = std::numeric_limits<T>::max();
      if (sum > high) {
        want[i] = static_cast<T>(high);
        want_sat = true;
      } else {
        want[i] = static_cast<T>(sum);
      }
    }
  }
  constexpr u32 kBits = sizeof(T) * 8;
  const bool legacy_sat =
      LegacyAddSaturating<kBits, std::is_signed_v<T>>(vi_a, vi_b);
  Check(std::memcmp(got, want, 16) == 0, "vadds", "scalar oracle", case_no);
  Check(sat == want_sat, "vadds", "saturation flag", case_no);
  Check(sat == legacy_sat, "vadds", "legacy flag", case_no);
  ++case_no;
}

template <typename T>
void CheckSaturatingSub(const VRegister& va, const VRegister& vb, int& case_no) {
  constexpr int kLanes = 16 / sizeof(T);
  alignas(16) T a[kLanes], b[kLanes], got[kLanes], want[kLanes];
  std::memcpy(a, va.u8, 16);
  std::memcpy(b, vb.u8, 16);
  const simde__m128i vi_a = Load(va.u8);
  const simde__m128i vi_b = Load(vb.u8);
  u8 sat = 0;
  simde_mm_store_si128(reinterpret_cast<simde__m128i*>(got), SaturatingSub<T>(vi_a, vi_b, sat));
  bool want_sat = false;
  for (int i = 0; i < kLanes; ++i) {
    if constexpr (std::is_signed_v<T>) {
      const i64 difference = static_cast<i64>(a[i]) - static_cast<i64>(b[i]);
      constexpr i64 low = std::numeric_limits<T>::min();
      constexpr i64 high = std::numeric_limits<T>::max();
      if (difference < low) {
        want[i] = static_cast<T>(low);
        want_sat = true;
      } else if (difference > high) {
        want[i] = static_cast<T>(high);
        want_sat = true;
      } else {
        want[i] = static_cast<T>(difference);
      }
    } else {
      const u64 difference =
          static_cast<u64>(a[i]) - static_cast<u64>(b[i]);
      if (a[i] < b[i]) {
        want[i] = 0;
        want_sat = true;
      } else {
        want[i] = static_cast<T>(difference);
      }
    }
  }
  constexpr u32 kBits = sizeof(T) * 8;
  const bool legacy_sat =
      LegacySubSaturating<kBits, std::is_signed_v<T>>(vi_a, vi_b);
  Check(std::memcmp(got, want, 16) == 0, "vsubs", "scalar oracle", case_no);
  Check(sat == want_sat, "vsubs", "saturation flag", case_no);
  Check(sat == legacy_sat, "vsubs", "legacy flag", case_no);
  ++case_no;
}

void TestSaturatingAddSub() {
  int case_no = 0;
  const VRegister edges[] = {
      {},
      {{-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1}},
      {{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15}},
      MakeRegister(0x00000000u, 0x00000000u, 0x00000000u, 0x00000000u),
      MakeRegister(0x01010101u, 0x01010101u, 0x01010101u, 0x01010101u),
      MakeRegister(0x7F7F7F7Fu, 0x7F7F7F7Fu, 0x7F7F7F7Fu, 0x7F7F7F7Fu),
      MakeRegister(0x80808080u, 0x80808080u, 0x80808080u, 0x80808080u),
      MakeRegister(0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu),
      MakeRegister(0x7FFF7FFFu, 0x7FFF7FFFu, 0x7FFF7FFFu, 0x7FFF7FFFu),
      MakeRegister(0x80008000u, 0x80008000u, 0x80008000u, 0x80008000u),
      MakeRegister(0xFFFF0000u, 0xFFFF0000u, 0xFFFF0000u, 0xFFFF0000u),
      MakeRegister(0x00FF00FFu, 0x00FF00FFu, 0x00FF00FFu, 0x00FF00FFu),
      MakeRegister(0x7FFFFFFFu, 0x7FFFFFFFu, 0x7FFFFFFFu, 0x7FFFFFFFu),
      MakeRegister(0x80000000u, 0x80000000u, 0x80000000u, 0x80000000u),
      MakeRegister(0x7FFFFFFFu, 0x80000000u, 0xFFFFFFFFu, 0x00000001u),
      MakeRegister(0x10203040u, 0x50607080u, 0x01020304u, 0x05060708u),
      MakeRegister(0x00100010u, 0x00200020u, 0x00300030u, 0x00400040u),
  };
  for (const VRegister& va : edges) {
    for (const VRegister& vb : edges) {
      CheckSaturatingAdd<i8>(va, vb, case_no);
      CheckSaturatingAdd<u8>(va, vb, case_no);
      CheckSaturatingAdd<i16>(va, vb, case_no);
      CheckSaturatingAdd<u16>(va, vb, case_no);
      CheckSaturatingAdd<i32>(va, vb, case_no);
      CheckSaturatingAdd<u32>(va, vb, case_no);
      CheckSaturatingSub<i8>(va, vb, case_no);
      CheckSaturatingSub<u8>(va, vb, case_no);
      CheckSaturatingSub<i16>(va, vb, case_no);
      CheckSaturatingSub<u16>(va, vb, case_no);
      CheckSaturatingSub<i32>(va, vb, case_no);
      CheckSaturatingSub<u32>(va, vb, case_no);
    }
  }
  for (int i = 0; i < 5000; ++i) {
    const VRegister va = RandomRegister();
    const VRegister vb = RandomRegister();
    CheckSaturatingAdd<i8>(va, vb, case_no);
    CheckSaturatingAdd<u8>(va, vb, case_no);
    CheckSaturatingAdd<i16>(va, vb, case_no);
    CheckSaturatingAdd<u16>(va, vb, case_no);
    CheckSaturatingAdd<i32>(va, vb, case_no);
    CheckSaturatingAdd<u32>(va, vb, case_no);
    CheckSaturatingSub<i8>(va, vb, case_no);
    CheckSaturatingSub<u8>(va, vb, case_no);
    CheckSaturatingSub<i16>(va, vb, case_no);
    CheckSaturatingSub<u16>(va, vb, case_no);
    CheckSaturatingSub<i32>(va, vb, case_no);
    CheckSaturatingSub<u32>(va, vb, case_no);
  }
}

template <typename To, typename From>
void CheckSaturatingPack(const VRegister& va, const VRegister& vb, int& case_no) {
  constexpr int kSrcLanes = 16 / sizeof(From);
  constexpr int kDstLanes = 16 / sizeof(To);
  alignas(16) From av[kSrcLanes], bv[kSrcLanes];
  alignas(16) To got[kDstLanes], want[kDstLanes];
  std::memcpy(av, vb.u8, 16);
  std::memcpy(bv, va.u8, 16);
  const simde__m128i vi_a = Load(vb.u8);
  const simde__m128i vi_b = Load(va.u8);
  u8 sat = 0;
  simde_mm_store_si128(reinterpret_cast<simde__m128i*>(got),
                       SaturatingPack<To, From>(vi_a, vi_b, sat));
  bool want_sat = false;
  constexpr i64 low = std::is_signed_v<To> ? std::numeric_limits<To>::min() : 0;
  constexpr i64 high = std::numeric_limits<To>::max();
  auto pack_lane = [&](From value, To& out) {
    const i64 wide = static_cast<i64>(value);
    if (wide < low) {
      out = static_cast<To>(low);
      want_sat = true;
    } else if (wide > high) {
      out = static_cast<To>(high);
      want_sat = true;
    } else {
      out = static_cast<To>(wide);
    }
  };
  for (int i = 0; i < kSrcLanes; ++i) {
    pack_lane(av[i], want[i]);
    pack_lane(bv[i], want[kSrcLanes + i]);
  }
  constexpr u32 kSourceBits = sizeof(From) * 8;
  const bool legacy_sat =
      LegacyPackSaturating<kSourceBits, std::is_signed_v<To>>(vi_a, vi_b);
  Check(std::memcmp(got, want, 16) == 0, "vpks", "scalar oracle", case_no);
  Check(sat == want_sat, "vpks", "saturation flag", case_no);
  Check(sat == legacy_sat, "vpks", "legacy flag", case_no);
  ++case_no;
}

void TestSaturatingPacks() {
  int case_no = 0;
  const VRegister edges[] = {
      {},
      {{-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1}},
      {{0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15}},
      MakeRegister(0x010000FFu, 0x80007FFFu, 0xFFFFFFFEu, 0x00800000u),
      MakeRegister(0xFF010080u, 0x7FFF8000u, 0x0000FFFFu, 0xFFFF0000u),
      MakeRegister(0x7FFF7FFFu, 0x80008000u, 0x00FF00FFu, 0xFF00FF00u),
      MakeRegister(0x7FFFFFFFu, 0x80000000u, 0xFFFFFFFFu, 0x00000000u),
      MakeRegister(0x0000FFFFu, 0x00010000u, 0x00008000u, 0xFFFF8000u),
      MakeRegister(0x7FFFFFFFu, 0x80000000u, 0x0000FFFEu, 0x000000FFu),
      MakeRegister(0x80008000u, 0x80008000u, 0x80008000u, 0x80008000u),
      MakeRegister(0x7FFF7FFFu, 0x7FFF7FFFu, 0x7FFF7FFFu, 0x7FFF7FFFu),
      MakeRegister(0x00FF00FFu, 0x00FF00FFu, 0x00FF00FFu, 0x00FF00FFu),
      MakeRegister(0x10203040u, 0x50607080u, 0x01020304u, 0x05060708u),
      MakeRegister(0x00100010u, 0x00200020u, 0x00300030u, 0x00400040u),
      MakeRegister(0x01000100u, 0x01000100u, 0x01000100u, 0x01000100u),
      MakeRegister(0x80000000u, 0x80000000u, 0x80000000u, 0x80000000u),
      MakeRegister(0x00010000u, 0x00010000u, 0x00010000u, 0x00010000u),
      MakeRegister(0x0000FFFFu, 0x0000FFFFu, 0x0000FFFFu, 0x0000FFFFu),
  };
  auto check = [&](const VRegister& va, const VRegister& vb) {
    CheckSaturatingPack<u8, u16>(va, vb, case_no);
    CheckSaturatingPack<u8, i16>(va, vb, case_no);
    CheckSaturatingPack<i8, i16>(va, vb, case_no);
    CheckSaturatingPack<u16, u32>(va, vb, case_no);
    CheckSaturatingPack<u16, i32>(va, vb, case_no);
    CheckSaturatingPack<i16, i32>(va, vb, case_no);
  };
  for (const VRegister& va : edges) {
    for (const VRegister& vb : edges) check(va, vb);
  }
  for (int i = 0; i < 5000; ++i) check(RandomRegister(), RandomRegister());
}

}  // namespace

int main() {
  std::printf("target path: %s\n", PathName());
  TestPermuteBytes();
  TestRotateLeftWords();
  TestShiftRightByteLanes();
  TestShiftLeftWholeBytes();
  TestShiftRightWholeBytes();
  TestShiftLeftHalfwords();
  TestShiftRightHalfwords();
  TestShiftRightHalfwordsArithmetic();
  TestRotateLeftHalfwords();
  TestShiftLeftByteLanes();
  TestVmsum3();
  TestVmsum4();
  TestStoreVectorLeft();
  TestStoreVectorRight();
  TestStoreVectorPair();
  TestConvertUnsigned();
  TestFpscrCsrSync();
  TestPackD3D();
  TestConvertSaturate();
  TestSaturatingAddSub();
  TestSaturatingPacks();
  if (failures != 0) {
    std::printf("%d failure(s)\n", failures);
    return 1;
  }
  std::printf("PASS %s\n", PathName());
  return 0;
}
