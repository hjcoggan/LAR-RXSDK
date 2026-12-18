// Standalone checks for the PowerPC vector helpers' shorter x86 paths.
//
// Built with Clang 23 per CPU level; each check compares the helper with the old path (kept here
// as an oracle) and a scalar PowerPC reference. To join the Catch2 unit_tests target later, wrap
// each Test* function in REX_TEST_CASE, replace Check with Catch's CHECK, drop main, and add this
// file to the unit_tests sources in tests/unit/CMakeLists.txt.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <initializer_list>
#include <iterator>

#include <rex/ppc/context.h>
#include <rex/ppc/vmx.h>

using namespace rex::ppc;
using namespace rex::ppc::simd;

namespace {

int failures;

void Check(bool ok, const char* op, const char* what, int case_no) {
  if (!ok) {
    ++failures;
    std::printf("FAIL %s case %d: %s\n", op, case_no, what);
  }
}

simde__m128i Load(const void* p) {
  return simde_mm_loadu_si128(static_cast<const simde__m128i*>(p));
}

void Store(void* p, simde__m128i v) {
  simde_mm_storeu_si128(static_cast<simde__m128i*>(p), v);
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

}  // namespace

int main() {
  std::printf("target path: %s\n", PathName());
  TestPermuteBytes();
  if (failures != 0) {
    std::printf("%d failure(s)\n", failures);
    return 1;
  }
  std::printf("PASS %s\n", PathName());
  return 0;
}
