/**
 * @file        ppc/vmx.h
 *
 * @copyright   Copyright (c) 2026 Tom Clay <tomc@tctechstuff.com>
 *              All rights reserved.
 *
 * @license     BSD 3-Clause License
 *              See LICENSE file in the project root for full license text.
 */

/*
 * Parts of the SIMD patterns are based on XenonRecomp and UnleashedRecomp.
 */

#pragma once

#include <array>
#include <bit>
#include <climits>
#include <cmath>
#include <cstring>

#include <type_traits>

#if defined(__AVX2__)
#include <simde/x86/avx512/rolv.h>
#endif
#if defined(__AVX512VBMI__) && defined(__AVX512VL__)
#include <simde/x86/avx512/permutex2var.h>
#endif

#include <simde/x86/avx.h>
#include <simde/x86/avx2.h>
#include <simde/x86/sse.h>
#include <simde/x86/sse4.1.h>

#include <rex/ppc/context.h>
#include <rex/ppc/dot_product.h>
#include <rex/types.h>

namespace rex::ppc::simd {

/**
 * Tables for the lvlx, lvrx, stvlx and stvrx vector load and store instructions, 16 rows of 16
 * bytes indexed by the low 4 address bits.
 * @{
 */
alignas(16) inline constexpr u8 kVectorMaskL[] = {
    0x0F, 0x0E, 0x0D, 0x0C, 0x0B, 0x0A, 0x09, 0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01, 0x00,
    0xFF, 0x0F, 0x0E, 0x0D, 0x0C, 0x0B, 0x0A, 0x09, 0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01,
    0xFF, 0xFF, 0x0F, 0x0E, 0x0D, 0x0C, 0x0B, 0x0A, 0x09, 0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02,
    0xFF, 0xFF, 0xFF, 0x0F, 0x0E, 0x0D, 0x0C, 0x0B, 0x0A, 0x09, 0x08, 0x07, 0x06, 0x05, 0x04, 0x03,
    0xFF, 0xFF, 0xFF, 0xFF, 0x0F, 0x0E, 0x0D, 0x0C, 0x0B, 0x0A, 0x09, 0x08, 0x07, 0x06, 0x05, 0x04,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x0F, 0x0E, 0x0D, 0x0C, 0x0B, 0x0A, 0x09, 0x08, 0x07, 0x06, 0x05,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x0F, 0x0E, 0x0D, 0x0C, 0x0B, 0x0A, 0x09, 0x08, 0x07, 0x06,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x0F, 0x0E, 0x0D, 0x0C, 0x0B, 0x0A, 0x09, 0x08, 0x07,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x0F, 0x0E, 0x0D, 0x0C, 0x0B, 0x0A, 0x09, 0x08,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x0F, 0x0E, 0x0D, 0x0C, 0x0B, 0x0A, 0x09,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x0F, 0x0E, 0x0D, 0x0C, 0x0B, 0x0A,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x0F, 0x0E, 0x0D, 0x0C, 0x0B,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x0F, 0x0E, 0x0D, 0x0C,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x0F, 0x0E, 0x0D,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x0F, 0x0E,
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0x0F,
};

alignas(16) inline constexpr u8 kVectorMaskR[] = {
    0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0x01, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0x02, 0x01, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0x03, 0x02, 0x01, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0x04, 0x03, 0x02, 0x01, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0x05, 0x04, 0x03, 0x02, 0x01, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0x06, 0x05, 0x04, 0x03, 0x02, 0x01, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0x09, 0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0x0A, 0x09, 0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01, 0x00, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF,
    0x0B, 0x0A, 0x09, 0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01, 0x00, 0xFF, 0xFF, 0xFF, 0xFF,
    0x0C, 0x0B, 0x0A, 0x09, 0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01, 0x00, 0xFF, 0xFF, 0xFF,
    0x0D, 0x0C, 0x0B, 0x0A, 0x09, 0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01, 0x00, 0xFF, 0xFF,
    0x0E, 0x0D, 0x0C, 0x0B, 0x0A, 0x09, 0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01, 0x00, 0xFF,
};

alignas(16) inline constexpr u8 kVectorShiftTableL[] = {
    0x0F, 0x0E, 0x0D, 0x0C, 0x0B, 0x0A, 0x09, 0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01, 0x00,
    0x10, 0x0F, 0x0E, 0x0D, 0x0C, 0x0B, 0x0A, 0x09, 0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01,
    0x11, 0x10, 0x0F, 0x0E, 0x0D, 0x0C, 0x0B, 0x0A, 0x09, 0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02,
    0x12, 0x11, 0x10, 0x0F, 0x0E, 0x0D, 0x0C, 0x0B, 0x0A, 0x09, 0x08, 0x07, 0x06, 0x05, 0x04, 0x03,
    0x13, 0x12, 0x11, 0x10, 0x0F, 0x0E, 0x0D, 0x0C, 0x0B, 0x0A, 0x09, 0x08, 0x07, 0x06, 0x05, 0x04,
    0x14, 0x13, 0x12, 0x11, 0x10, 0x0F, 0x0E, 0x0D, 0x0C, 0x0B, 0x0A, 0x09, 0x08, 0x07, 0x06, 0x05,
    0x15, 0x14, 0x13, 0x12, 0x11, 0x10, 0x0F, 0x0E, 0x0D, 0x0C, 0x0B, 0x0A, 0x09, 0x08, 0x07, 0x06,
    0x16, 0x15, 0x14, 0x13, 0x12, 0x11, 0x10, 0x0F, 0x0E, 0x0D, 0x0C, 0x0B, 0x0A, 0x09, 0x08, 0x07,
    0x17, 0x16, 0x15, 0x14, 0x13, 0x12, 0x11, 0x10, 0x0F, 0x0E, 0x0D, 0x0C, 0x0B, 0x0A, 0x09, 0x08,
    0x18, 0x17, 0x16, 0x15, 0x14, 0x13, 0x12, 0x11, 0x10, 0x0F, 0x0E, 0x0D, 0x0C, 0x0B, 0x0A, 0x09,
    0x19, 0x18, 0x17, 0x16, 0x15, 0x14, 0x13, 0x12, 0x11, 0x10, 0x0F, 0x0E, 0x0D, 0x0C, 0x0B, 0x0A,
    0x1A, 0x19, 0x18, 0x17, 0x16, 0x15, 0x14, 0x13, 0x12, 0x11, 0x10, 0x0F, 0x0E, 0x0D, 0x0C, 0x0B,
    0x1B, 0x1A, 0x19, 0x18, 0x17, 0x16, 0x15, 0x14, 0x13, 0x12, 0x11, 0x10, 0x0F, 0x0E, 0x0D, 0x0C,
    0x1C, 0x1B, 0x1A, 0x19, 0x18, 0x17, 0x16, 0x15, 0x14, 0x13, 0x12, 0x11, 0x10, 0x0F, 0x0E, 0x0D,
    0x1D, 0x1C, 0x1B, 0x1A, 0x19, 0x18, 0x17, 0x16, 0x15, 0x14, 0x13, 0x12, 0x11, 0x10, 0x0F, 0x0E,
    0x1E, 0x1D, 0x1C, 0x1B, 0x1A, 0x19, 0x18, 0x17, 0x16, 0x15, 0x14, 0x13, 0x12, 0x11, 0x10, 0x0F,
};

alignas(16) inline constexpr u8 kVectorShiftTableR[] = {
    0x1F, 0x1E, 0x1D, 0x1C, 0x1B, 0x1A, 0x19, 0x18, 0x17, 0x16, 0x15, 0x14, 0x13, 0x12, 0x11, 0x10,
    0x1E, 0x1D, 0x1C, 0x1B, 0x1A, 0x19, 0x18, 0x17, 0x16, 0x15, 0x14, 0x13, 0x12, 0x11, 0x10, 0x0F,
    0x1D, 0x1C, 0x1B, 0x1A, 0x19, 0x18, 0x17, 0x16, 0x15, 0x14, 0x13, 0x12, 0x11, 0x10, 0x0F, 0x0E,
    0x1C, 0x1B, 0x1A, 0x19, 0x18, 0x17, 0x16, 0x15, 0x14, 0x13, 0x12, 0x11, 0x10, 0x0F, 0x0E, 0x0D,
    0x1B, 0x1A, 0x19, 0x18, 0x17, 0x16, 0x15, 0x14, 0x13, 0x12, 0x11, 0x10, 0x0F, 0x0E, 0x0D, 0x0C,
    0x1A, 0x19, 0x18, 0x17, 0x16, 0x15, 0x14, 0x13, 0x12, 0x11, 0x10, 0x0F, 0x0E, 0x0D, 0x0C, 0x0B,
    0x19, 0x18, 0x17, 0x16, 0x15, 0x14, 0x13, 0x12, 0x11, 0x10, 0x0F, 0x0E, 0x0D, 0x0C, 0x0B, 0x0A,
    0x18, 0x17, 0x16, 0x15, 0x14, 0x13, 0x12, 0x11, 0x10, 0x0F, 0x0E, 0x0D, 0x0C, 0x0B, 0x0A, 0x09,
    0x17, 0x16, 0x15, 0x14, 0x13, 0x12, 0x11, 0x10, 0x0F, 0x0E, 0x0D, 0x0C, 0x0B, 0x0A, 0x09, 0x08,
    0x16, 0x15, 0x14, 0x13, 0x12, 0x11, 0x10, 0x0F, 0x0E, 0x0D, 0x0C, 0x0B, 0x0A, 0x09, 0x08, 0x07,
    0x15, 0x14, 0x13, 0x12, 0x11, 0x10, 0x0F, 0x0E, 0x0D, 0x0C, 0x0B, 0x0A, 0x09, 0x08, 0x07, 0x06,
    0x14, 0x13, 0x12, 0x11, 0x10, 0x0F, 0x0E, 0x0D, 0x0C, 0x0B, 0x0A, 0x09, 0x08, 0x07, 0x06, 0x05,
    0x13, 0x12, 0x11, 0x10, 0x0F, 0x0E, 0x0D, 0x0C, 0x0B, 0x0A, 0x09, 0x08, 0x07, 0x06, 0x05, 0x04,
    0x12, 0x11, 0x10, 0x0F, 0x0E, 0x0D, 0x0C, 0x0B, 0x0A, 0x09, 0x08, 0x07, 0x06, 0x05, 0x04, 0x03,
    0x11, 0x10, 0x0F, 0x0E, 0x0D, 0x0C, 0x0B, 0x0A, 0x09, 0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02,
    0x10, 0x0F, 0x0E, 0x0D, 0x0C, 0x0B, 0x0A, 0x09, 0x08, 0x07, 0x06, 0x05, 0x04, 0x03, 0x02, 0x01,
};

template <typename T>
using VectorOf = std::conditional_t<std::is_floating_point_v<T>, simde__m128, simde__m128i>;

/** Adds the lanes of two vectors with saturation. */
template <typename T>
simde__m128i AddSaturate(simde__m128i a, simde__m128i b);

/** Adds unsigned 32 bit lanes with saturation. */
template <>
inline simde__m128i AddSaturate<u32>(simde__m128i a, simde__m128i b) {
  return simde_mm_add_epi32(
      a, simde_mm_min_epu32(simde_mm_xor_si128(a, simde_mm_cmpeq_epi32(a, a)), b));
}

/** Averages the lanes of two vectors. */
template <typename T>
simde__m128i Average(simde__m128i a, simde__m128i b);

/** Averages signed 8 bit lanes, rounding toward positive infinity. */
template <>
inline simde__m128i Average<i8>(simde__m128i a, simde__m128i b) {
  simde__m128i c = simde_mm_set1_epi8(static_cast<char>(128));
  return simde_mm_xor_si128(c,
                            simde_mm_avg_epu8(simde_mm_xor_si128(c, a), simde_mm_xor_si128(c, b)));
}

/** Averages signed 16 bit lanes. */
template <>
inline simde__m128i Average<i16>(simde__m128i a, simde__m128i b) {
  simde__m128i c = simde_mm_set1_epi16(static_cast<short>(32768));
  return simde_mm_xor_si128(c,
                            simde_mm_avg_epu16(simde_mm_xor_si128(c, a), simde_mm_xor_si128(c, b)));
}

/** Averages signed 32 bit lanes. */
template <>
inline simde__m128i Average<i32>(simde__m128i a, simde__m128i b) {
  simde__m128i sum = simde_mm_add_epi32(simde_mm_srai_epi32(a, 1), simde_mm_srai_epi32(b, 1));
  return simde_mm_add_epi32(sum,
                            simde_mm_and_si128(simde_mm_or_si128(a, b), simde_mm_set1_epi32(1)));
}

/** Converts the lanes of a vector to another lane type. */
template <typename To, typename From>
VectorOf<To> Convert(VectorOf<From> src, u32 host_csr);

/**
 * Converts unsigned 32 bit integers to floats using the rounding mode in host_csr.
 * Host CSR rounding bits are kept equal to FPSCRRegister::csr by every MXCSR setter.
 */
template <>
inline simde__m128 Convert<f32, u32>(simde__m128i src1, [[maybe_unused]] u32 host_csr) {
#if defined(__AVX512F__) && defined(__AVX512VL__)
  if ((host_csr & SIMDE_MM_ROUND_MASK) == SIMDE_MM_ROUND_NEAREST) {
    using WordVector = u32 __attribute__((vector_size(16)));
    using FloatVector = f32 __attribute__((vector_size(16)));
    WordVector words;
    std::memcpy(&words, &src1, sizeof(words));
    FloatVector floats = __builtin_convertvector(words, FloatVector);
    simde__m128 result;
    std::memcpy(&result, &floats, sizeof(result));
    return result;
  }
  simde__m128i xmm1 = simde_mm_add_epi32(src1, simde_mm_set1_epi32(127));
  simde__m128i xmm0 = simde_mm_slli_epi32(src1, 31 - 8);
  xmm0 = simde_mm_srli_epi32(xmm0, 31);
  xmm0 = simde_mm_add_epi32(xmm0, xmm1);
  xmm0 = simde_mm_srai_epi32(xmm0, 8);
  xmm0 = simde_mm_add_epi32(xmm0, simde_mm_set1_epi32(0x4F800000));
  simde__m128 xmm2 = simde_mm_cvtepi32_ps(src1);
  return simde_mm_blendv_ps(xmm2, simde_mm_castsi128_ps(xmm0), simde_mm_castsi128_ps(src1));
#else
  simde__m128i xmm1 = simde_mm_add_epi32(src1, simde_mm_set1_epi32(127));
  simde__m128i xmm0 = simde_mm_slli_epi32(src1, 31 - 8);
  xmm0 = simde_mm_srli_epi32(xmm0, 31);
  xmm0 = simde_mm_add_epi32(xmm0, xmm1);
  xmm0 = simde_mm_srai_epi32(xmm0, 8);
  xmm0 = simde_mm_add_epi32(xmm0, simde_mm_set1_epi32(0x4F800000));
  simde__m128 xmm2 = simde_mm_cvtepi32_ps(src1);
  return simde_mm_blendv_ps(xmm2, simde_mm_castsi128_ps(xmm0), simde_mm_castsi128_ps(src1));
#endif
}

inline simde__m128i PermuteBytes(simde__m128i a, simde__m128i b, simde__m128i c) {
#if defined(__AVX512VBMI__) && defined(__AVX512VL__)
  return simde_mm_permutex2var_epi8(a, simde_mm_xor_si128(c, simde_mm_set1_epi8(15)), b);
#else
  simde__m128i d = simde_mm_set1_epi8(0xF);
  simde__m128i e = simde_mm_sub_epi8(d, simde_mm_and_si128(c, d));
  return simde_mm_blendv_epi8(simde_mm_shuffle_epi8(a, e), simde_mm_shuffle_epi8(b, e),
                              simde_mm_slli_epi32(c, 3));
#endif
}

/**
 * Compares the lanes of two vectors for greater than.
 *
 * @return All ones in lanes where a is greater than b.
 */
template <typename T>
simde__m128i CompareGreater(simde__m128i a, simde__m128i b);

/**
 * Compares unsigned 8 bit lanes for greater than.
 *
 * @return All ones in lanes where a is greater than b.
 */
template <>
inline simde__m128i CompareGreater<u8>(simde__m128i a, simde__m128i b) {
  simde__m128i c = simde_mm_set1_epi8(static_cast<char>(128));
  return simde_mm_cmpgt_epi8(simde_mm_xor_si128(a, c), simde_mm_xor_si128(b, c));
}

/**
 * Compares unsigned 16 bit lanes for greater than.
 *
 * @return All ones in lanes where a is greater than b.
 */
template <>
inline simde__m128i CompareGreater<u16>(simde__m128i a, simde__m128i b) {
  simde__m128i c = simde_mm_set1_epi16(static_cast<short>(32768));
  return simde_mm_cmpgt_epi16(simde_mm_xor_si128(a, c), simde_mm_xor_si128(b, c));
}

/** Converts the lanes of a vector to another lane type with saturation. */
template <typename To, typename From>
VectorOf<To> ConvertSaturate(VectorOf<From> src);

/** Converts floats to signed fixed point words with saturation (vctsxs). */
template <>
inline simde__m128i ConvertSaturate<i32, f32>(simde__m128 src1) {
#if defined(__SSE4_1__)
  const simde__m128 nan_mask = simde_mm_cmpunord_ps(src1, src1);
  const simde__m128i truncated = simde_mm_cvttps_epi32(src1);
  const simde__m128 overflow = simde_mm_cmpge_ps(src1, simde_mm_set1_ps(2147483648.0f));
  const simde__m128 saturated = simde_mm_blendv_ps(
      simde_mm_castsi128_ps(truncated),
      simde_mm_castsi128_ps(simde_mm_set1_epi32(INT_MAX)), overflow);
  return simde_mm_andnot_si128(simde_mm_castps_si128(nan_mask),
                               simde_mm_castps_si128(saturated));
#else
  simde__m128 xmm2 = simde_mm_cmpunord_ps(src1, src1);
  simde__m128i xmm0 = simde_mm_cvttps_epi32(src1);
  simde__m128i xmm1 = simde_mm_cmpeq_epi32(xmm0, simde_mm_set1_epi32(INT_MIN));
  xmm1 = simde_mm_andnot_si128(simde_mm_castps_si128(src1), xmm1);
  simde__m128 dest = simde_mm_blendv_ps(simde_mm_castsi128_ps(xmm0),
                                        simde_mm_castsi128_ps(simde_mm_set1_epi32(INT_MAX)),
                                        simde_mm_castsi128_ps(xmm1));
  return simde_mm_andnot_si128(simde_mm_castps_si128(xmm2), simde_mm_castps_si128(dest));
#endif
}

/**
 * Converts floats to unsigned fixed point words with saturation (vctuxs).
 *
 * NaN and negative inputs give 0 and inputs above UINT_MAX give UINT_MAX.
 *
 * @return The words, saturated to [0, UINT_MAX].
 */
template <>
inline simde__m128i ConvertSaturate<u32, f32>(simde__m128 src1) {
#if defined(__AVX512F__) && defined(__AVX512VL__)
  const simde__m128 nonnegative = simde_mm_max_ps(src1, simde_mm_setzero_ps());
  return _mm_cvttps_epu32(nonnegative);
#elif defined(__SSE4_1__)
  const simde__m128 zero = simde_mm_setzero_ps();
  const simde__m128 half = simde_mm_set1_ps(2147483648.0f);
  const simde__m128 max_value = simde_mm_set1_ps(4294967296.0f);
  // MAXPS returns its second operand for a NaN lane, so NaN and negative inputs both become 0.
  simde__m128 clamped = simde_mm_max_ps(src1, zero);
  clamped = simde_mm_min_ps(clamped, max_value);
  const simde__m128 high = simde_mm_cmpge_ps(clamped, half);
  const simde__m128 adjusted = simde_mm_sub_ps(clamped, simde_mm_and_ps(high, half));
  const simde__m128i low = simde_mm_cvttps_epi32(adjusted);
  const simde__m128i high_bit =
      simde_mm_and_si128(simde_mm_castps_si128(high), simde_mm_set1_epi32(INT_MIN));
  simde__m128i result = simde_mm_or_si128(low, high_bit);
  const simde__m128 overflow = simde_mm_cmpge_ps(src1, max_value);
  return simde_mm_or_si128(result, simde_mm_castps_si128(overflow));
#else
  simde__m128 nan_mask = simde_mm_cmpunord_ps(src1, src1);
  simde__m128 neg_mask = simde_mm_cmplt_ps(src1, simde_mm_setzero_ps());
  simde__m128 max_val = simde_mm_set1_ps(4294967295.0f);
  simde__m128 overflow_mask = simde_mm_cmpge_ps(src1, max_val);

  simde__m128 clamped = simde_mm_max_ps(src1, simde_mm_setzero_ps());
  clamped = simde_mm_min_ps(clamped, max_val);

  simde__m128 half_range = simde_mm_set1_ps(2147483648.0f);
  simde__m128 high_bit_mask = simde_mm_cmpge_ps(clamped, half_range);

  simde__m128 adjusted = simde_mm_sub_ps(clamped, simde_mm_and_ps(high_bit_mask, half_range));
  simde__m128i low_bits = simde_mm_cvttps_epi32(adjusted);
  simde__m128i high_bit = simde_mm_and_si128(simde_mm_castps_si128(high_bit_mask),
                                             simde_mm_set1_epi32(static_cast<int>(0x80000000u)));
  simde__m128i result = simde_mm_or_si128(low_bits, high_bit);

  result = simde_mm_andnot_si128(simde_mm_castps_si128(nan_mask), result);
  result = simde_mm_andnot_si128(simde_mm_castps_si128(neg_mask), result);
  result = simde_mm_or_si128(
      simde_mm_andnot_si128(simde_mm_castps_si128(overflow_mask), result),
      simde_mm_and_si128(simde_mm_castps_si128(overflow_mask), simde_mm_set1_epi32(-1)));

  return result;
#endif
}

/**
 * Shifts the whole 128 bit vector right (vsr).
 *
 * @param b The shift count source.
 */
inline simde__m128i ShiftRightBits(simde__m128i a, simde__m128i b) {
  b = simde_mm_srli_epi64(simde_mm_slli_epi64(b, 61), 61);
  return simde_mm_castps_si128(simde_mm_insert_ps(
      simde_mm_castsi128_ps(simde_mm_srl_epi64(a, b)),
      simde_mm_castsi128_ps(simde_mm_srl_epi64(simde_mm_srli_si128(a, 4), b)), 0x10));
}

/**
 * Shifts the whole 128 bit vector left (vsl) by the low 3 bits of b.
 *
 * @param b The shift count source, read from byte 15 which is byte 0 in big endian.
 */
inline simde__m128i ShiftLeftBits(simde__m128i a, simde__m128i b) {
  int shift = simde_mm_extract_epi8(b, 15) & 0x7;
  if (shift == 0)
    return a;

  simde__m128i low_shifted = simde_mm_sll_epi64(a, simde_mm_cvtsi32_si128(shift));
  simde__m128i high_carry = simde_mm_srl_epi64(a, simde_mm_cvtsi32_si128(64 - shift));
  high_carry = simde_mm_slli_si128(high_carry, 8);
  return simde_mm_or_si128(low_shifted, high_carry);
}

/**
 * Shifts the whole vector left by bytes (vslo) given by bits [121:124] of b.
 *
 * @param b The byte count source.
 */
alignas(16) inline constexpr auto kShiftLeftBytesMask = [] {
  std::array<std::array<u8, 16>, 16> masks{};
  for (int shift = 0; shift < 16; ++shift) {
    for (int lane = 0; lane < 16; ++lane) {
      masks[shift][lane] = lane >= shift ? static_cast<u8>(lane - shift) : static_cast<u8>(0x80);
    }
  }
  return masks;
}();

alignas(16) inline constexpr auto kShiftRightBytesMask = [] {
  std::array<std::array<u8, 16>, 16> masks{};
  for (int shift = 0; shift < 16; ++shift) {
    for (int lane = 0; lane < 16; ++lane) {
      masks[shift][lane] =
          lane + shift < 16 ? static_cast<u8>(lane + shift) : static_cast<u8>(0x80);
    }
  }
  return masks;
}();

inline simde__m128i ShiftLeftBytes(simde__m128i a, simde__m128i b) {
#if defined(__SSSE3__)
  const unsigned offset = (static_cast<unsigned>(simde_mm_cvtsi128_si32(b)) & 0x78u) * 2u;
  const u8* masks = kShiftLeftBytesMask[0].data();
  const simde__m128i control =
      simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(masks + offset));
  return simde_mm_shuffle_epi8(a, control);
#else
  int shift_bytes = (simde_mm_extract_epi8(b, 0) >> 3) & 0xF;
  if (shift_bytes == 0)
    return a;
  if (shift_bytes >= 16)
    return simde_mm_setzero_si128();

  alignas(16) u8 src[16], dst[16];
  simde_mm_store_si128(reinterpret_cast<simde__m128i*>(src), a);
  memset(dst, 0, sizeof(dst));
  memcpy(dst + shift_bytes, src, 16 - shift_bytes);
  return simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(dst));
#endif
}

/**
 * Shifts the whole vector right by bytes (vsro) given by bits [121:124] of b.
 *
 * @param b The byte count source.
 */
inline simde__m128i ShiftRightBytes(simde__m128i a, simde__m128i b) {
#if defined(__SSSE3__)
  const unsigned offset = (static_cast<unsigned>(simde_mm_cvtsi128_si32(b)) & 0x78u) * 2u;
  const u8* masks = kShiftRightBytesMask[0].data();
  const simde__m128i control =
      simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(masks + offset));
  return simde_mm_shuffle_epi8(a, control);
#else
  int shift_bytes = (simde_mm_extract_epi8(b, 0) >> 3) & 0xF;
  if (shift_bytes == 0)
    return a;
  if (shift_bytes >= 16)
    return simde_mm_setzero_si128();

  alignas(16) u8 src[16], dst[16];
  simde_mm_store_si128(reinterpret_cast<simde__m128i*>(src), a);
  memset(dst, 0, sizeof(dst));
  memcpy(dst, src + shift_bytes, 16 - shift_bytes);
  return simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(dst));
#endif
}

/** Shifts each lane left by the count in the same lane. */
template <typename T>
simde__m128i ShiftLeftLanes(simde__m128i a, simde__m128i count);

/** Byte tables of the 16 bit lane scale 1 << count for counts 0 to 15. */
alignas(16) inline constexpr u8 kShiftLaneScaleLow[16] = {
    0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
};
alignas(16) inline constexpr u8 kShiftLaneScaleHigh[16] = {
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x01, 0x02, 0x04, 0x08, 0x10, 0x20, 0x40, 0x80,
};

/** Shifts 16 bit lanes left by per lane counts; each count must be 0..15. */
template <>
inline simde__m128i ShiftLeftLanes<u16>(simde__m128i a, simde__m128i count) {
#if defined(__AVX512BW__) && defined(__AVX512VL__)
  alignas(16) u16 values[8];
  alignas(16) u16 counts[8];
  simde_mm_store_si128(reinterpret_cast<simde__m128i*>(values), a);
  simde_mm_store_si128(reinterpret_cast<simde__m128i*>(counts), count);
  for (int i = 0; i < 8; ++i) {
    values[i] = static_cast<u16>(static_cast<u32>(values[i]) << counts[i]);
  }
  return simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(values));
#elif defined(__SSE4_1__)
  const simde__m128i idx = simde_mm_mullo_epi16(count, simde_mm_set1_epi16(0x0101));
  const simde__m128i lo = simde_mm_shuffle_epi8(
      simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(kShiftLaneScaleLow)), idx);
  const simde__m128i hi = simde_mm_shuffle_epi8(
      simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(kShiftLaneScaleHigh)), idx);
  const simde__m128i scale = simde_mm_blendv_epi8(lo, hi, simde_mm_set1_epi16(0xFF00));
  return simde_mm_mullo_epi16(a, scale);
#else
  simde__m128i zero = simde_mm_setzero_si128();
  simde__m128i a_lo = simde_mm_unpacklo_epi16(a, zero);
  simde__m128i a_hi = simde_mm_unpackhi_epi16(a, zero);
  simde__m128i s_lo = simde_mm_unpacklo_epi16(count, zero);
  simde__m128i s_hi = simde_mm_unpackhi_epi16(count, zero);
  simde__m128i r_lo = simde_mm_sllv_epi32(a_lo, s_lo);
  simde__m128i r_hi = simde_mm_sllv_epi32(a_hi, s_hi);
  simde__m128i mask16 = simde_mm_set1_epi32(0xFFFF);
  r_lo = simde_mm_and_si128(r_lo, mask16);
  r_hi = simde_mm_and_si128(r_hi, mask16);
  return simde_mm_packus_epi32(r_lo, r_hi);
#endif
}

/**
 * Shifts each lane right by the count in the same lane. A signed lane type shifts arithmetically.
 */
template <typename T>
simde__m128i ShiftRightLanes(simde__m128i a, simde__m128i count);

/**
 * Shifts 16 bit lanes right logically by per lane counts 0..15
 * (the non-x86 vrlh fallback also passes 16).
 */
template <>
inline simde__m128i ShiftRightLanes<u16>(simde__m128i a, simde__m128i count) {
#if defined(__AVX512BW__) && defined(__AVX512VL__)
  alignas(16) u16 values[8];
  alignas(16) u16 counts[8];
  simde_mm_store_si128(reinterpret_cast<simde__m128i*>(values), a);
  simde_mm_store_si128(reinterpret_cast<simde__m128i*>(counts), count);
  for (int i = 0; i < 8; ++i) {
    values[i] = static_cast<u16>(static_cast<u32>(values[i]) >> counts[i]);
  }
  return simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(values));
#elif defined(__SSE4_1__) && !defined(__AVX2__)
  const simde__m128i m = simde_mm_sub_epi16(simde_mm_set1_epi16(16), count);
  const simde__m128i idx = simde_mm_mullo_epi16(m, simde_mm_set1_epi16(0x0101));
  const simde__m128i lo = simde_mm_shuffle_epi8(
      simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(kShiftLaneScaleLow)), idx);
  const simde__m128i hi = simde_mm_shuffle_epi8(
      simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(kShiftLaneScaleHigh)), idx);
  const simde__m128i scale = simde_mm_blendv_epi8(lo, hi, simde_mm_set1_epi16(0xFF00));
  const simde__m128i shifted = simde_mm_mulhi_epu16(a, scale);
  const simde__m128i is_zero = simde_mm_cmpeq_epi16(count, simde_mm_setzero_si128());
  return simde_mm_blendv_epi8(shifted, a, is_zero);
#else
  simde__m128i zero = simde_mm_setzero_si128();
  simde__m128i a_lo = simde_mm_unpacklo_epi16(a, zero);
  simde__m128i a_hi = simde_mm_unpackhi_epi16(a, zero);
  simde__m128i s_lo = simde_mm_unpacklo_epi16(count, zero);
  simde__m128i s_hi = simde_mm_unpackhi_epi16(count, zero);
  simde__m128i r_lo = simde_mm_srlv_epi32(a_lo, s_lo);
  simde__m128i r_hi = simde_mm_srlv_epi32(a_hi, s_hi);
  return simde_mm_packus_epi32(r_lo, r_hi);
#endif
}

/** Shifts 16 bit lanes right arithmetically by per lane counts 0..15. */
template <>
inline simde__m128i ShiftRightLanes<i16>(simde__m128i a, simde__m128i count) {
#if defined(__AVX512BW__) && defined(__AVX512VL__)
  alignas(16) i16 values[8];
  alignas(16) u16 counts[8];
  simde_mm_store_si128(reinterpret_cast<simde__m128i*>(values), a);
  simde_mm_store_si128(reinterpret_cast<simde__m128i*>(counts), count);
  for (int i = 0; i < 8; ++i) {
    values[i] = static_cast<i16>(values[i] >> counts[i]);
  }
  return simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(values));
#elif defined(__SSE4_1__) && !defined(__AVX2__)
  const simde__m128i m = simde_mm_sub_epi16(simde_mm_set1_epi16(16), count);
  const simde__m128i idx = simde_mm_mullo_epi16(m, simde_mm_set1_epi16(0x0101));
  const simde__m128i lo = simde_mm_shuffle_epi8(
      simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(kShiftLaneScaleLow)), idx);
  const simde__m128i hi = simde_mm_shuffle_epi8(
      simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(kShiftLaneScaleHigh)), idx);
  const simde__m128i scale = simde_mm_blendv_epi8(lo, hi, simde_mm_set1_epi16(0xFF00));
  const simde__m128i signbit = simde_mm_set1_epi16(0x8000);
  const simde__m128i shifted = simde_mm_sub_epi16(
      simde_mm_mulhi_epu16(simde_mm_xor_si128(a, signbit), scale),
      simde_mm_mulhi_epu16(signbit, scale));
  const simde__m128i is_zero = simde_mm_cmpeq_epi16(count, simde_mm_setzero_si128());
  return simde_mm_blendv_epi8(shifted, a, is_zero);
#else
  simde__m128i zero = simde_mm_setzero_si128();
  simde__m128i a_lo = simde_mm_srai_epi32(simde_mm_unpacklo_epi16(a, a), 16);
  simde__m128i a_hi = simde_mm_srai_epi32(simde_mm_unpackhi_epi16(a, a), 16);
  simde__m128i s_lo = simde_mm_unpacklo_epi16(count, zero);
  simde__m128i s_hi = simde_mm_unpackhi_epi16(count, zero);
  simde__m128i r_lo = simde_mm_srav_epi32(a_lo, s_lo);
  simde__m128i r_hi = simde_mm_srav_epi32(a_hi, s_hi);
  return simde_mm_packs_epi32(r_lo, r_hi);
#endif
}

/** Shifts 8 bit lanes right logically by per lane counts, masked to 3 bits. */
template <>
inline simde__m128i ShiftRightLanes<u8>(simde__m128i a, simde__m128i count) {
#if defined(__AVX512BW__) && defined(__AVX512VL__)
  // Clang widens this to the 256 bit word shift and narrows it in five instructions.
  alignas(16) u8 values[16];
  alignas(16) u8 counts[16];
  simde_mm_store_si128(reinterpret_cast<simde__m128i*>(values), a);
  simde_mm_store_si128(reinterpret_cast<simde__m128i*>(counts), count);
  for (int i = 0; i < 16; ++i) {
    values[i] = static_cast<u8>(values[i] >> (counts[i] & 7));
  }
  return simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(values));
#elif defined(__SSE4_1__)
  const simde__m128i mask1 = simde_mm_set1_epi16(0x7F7F);
  const simde__m128i mask2 = simde_mm_set1_epi16(0x3F3F);
  const simde__m128i mask4 = simde_mm_set1_epi16(0x0F0F);
  simde__m128i r = a;
  r = simde_mm_blendv_epi8(r, simde_mm_and_si128(simde_mm_srli_epi16(r, 1), mask1),
                           simde_mm_slli_epi16(count, 7));
  r = simde_mm_blendv_epi8(r, simde_mm_and_si128(simde_mm_srli_epi16(r, 2), mask2),
                           simde_mm_slli_epi16(count, 6));
  r = simde_mm_blendv_epi8(r, simde_mm_and_si128(simde_mm_srli_epi16(r, 4), mask4),
                           simde_mm_slli_epi16(count, 5));
  return r;
#else
  alignas(16) u8 values[16];
  alignas(16) u8 counts[16];
  simde_mm_store_si128(reinterpret_cast<simde__m128i*>(values), a);
  simde_mm_store_si128(reinterpret_cast<simde__m128i*>(counts), count);
  for (int i = 0; i < 16; ++i) {
    values[i] = static_cast<u8>(values[i] >> (counts[i] & 7));
  }
  return simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(values));
#endif
}

/** Shifts 8 bit lanes right arithmetically by per lane counts, masked to 3 bits (vsrab). */
template <>
inline simde__m128i ShiftRightLanes<i8>(simde__m128i a, simde__m128i count) {
#if defined(__AVX512BW__) && defined(__AVX512VL__)
  // Clang widens this to the 256 bit arithmetic word shift and narrows it in five instructions.
  alignas(16) i8 values[16];
  alignas(16) u8 counts[16];
  simde_mm_store_si128(reinterpret_cast<simde__m128i*>(values), a);
  simde_mm_store_si128(reinterpret_cast<simde__m128i*>(counts), count);
  for (int i = 0; i < 16; ++i) {
    values[i] = static_cast<i8>(values[i] >> (counts[i] & 7));
  }
  return simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(values));
#elif defined(__SSE4_1__)
  const simde__m128i zero = simde_mm_setzero_si128();
  const simde__m128i sign = simde_mm_cmpgt_epi8(zero, a);
  const simde__m128i fill1 = simde_mm_and_si128(sign, simde_mm_set1_epi8(static_cast<char>(0x80)));
  const simde__m128i fill2 = simde_mm_and_si128(sign, simde_mm_set1_epi8(static_cast<char>(0xC0)));
  const simde__m128i fill4 = simde_mm_and_si128(sign, simde_mm_set1_epi8(static_cast<char>(0xF0)));
  const simde__m128i mask1 = simde_mm_set1_epi16(0x7F7F);
  const simde__m128i mask2 = simde_mm_set1_epi16(0x3F3F);
  const simde__m128i mask4 = simde_mm_set1_epi16(0x0F0F);
  simde__m128i r = a;
  r = simde_mm_blendv_epi8(
      r, simde_mm_or_si128(simde_mm_and_si128(simde_mm_srli_epi16(r, 1), mask1), fill1),
      simde_mm_slli_epi16(count, 7));
  r = simde_mm_blendv_epi8(
      r, simde_mm_or_si128(simde_mm_and_si128(simde_mm_srli_epi16(r, 2), mask2), fill2),
      simde_mm_slli_epi16(count, 6));
  r = simde_mm_blendv_epi8(
      r, simde_mm_or_si128(simde_mm_and_si128(simde_mm_srli_epi16(r, 4), mask4), fill4),
      simde_mm_slli_epi16(count, 5));
  return r;
#else
  alignas(16) i8 values[16];
  alignas(16) u8 counts[16];
  simde_mm_store_si128(reinterpret_cast<simde__m128i*>(values), a);
  simde_mm_store_si128(reinterpret_cast<simde__m128i*>(counts), count);
  for (int i = 0; i < 16; ++i) {
    values[i] = static_cast<i8>(values[i] >> (counts[i] & 7));
  }
  return simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(values));
#endif
}

/** Rotates each lane left by the count in the same lane. */
template <typename T>
simde__m128i RotateLeftLanes(simde__m128i a, simde__m128i count);

/** Rotates 32 bit lanes left by per lane counts, masking each count to 5 bits (vrlw). */
template <>
inline simde__m128i RotateLeftLanes<u32>(simde__m128i a, simde__m128i count) {
#if defined(__AVX2__)
  return simde_mm_rolv_epi32(a, count);
#else
  alignas(16) u32 lanes[4];
  alignas(16) u32 shifts[4];
  simde_mm_store_si128(reinterpret_cast<simde__m128i*>(lanes), a);
  simde_mm_store_si128(reinterpret_cast<simde__m128i*>(shifts), count);
  for (int i = 0; i < 4; ++i) {
    lanes[i] = std::rotl(lanes[i], static_cast<int>(shifts[i] & 31));
  }
  return simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(lanes));
#endif
}

/** Rotates 16 bit lanes left by per lane counts, masking each count to 0..15 (vrlh). */
template <>
inline simde__m128i RotateLeftLanes<u16>(simde__m128i a, simde__m128i count) {
#if defined(__AVX512BW__) && defined(__AVX512VL__)
  alignas(16) u16 values[8];
  alignas(16) u16 counts[8];
  simde_mm_store_si128(reinterpret_cast<simde__m128i*>(values), a);
  simde_mm_store_si128(reinterpret_cast<simde__m128i*>(counts), count);
  for (int i = 0; i < 8; ++i) {
    const unsigned c = counts[i] & 15;
    values[i] = static_cast<u16>((values[i] << c) | (values[i] >> ((16 - c) & 15)));
  }
  return simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(values));
#elif defined(__SSE4_1__)
  const simde__m128i sh = simde_mm_and_si128(count, simde_mm_set1_epi16(0xF));
  const simde__m128i idx = simde_mm_mullo_epi16(sh, simde_mm_set1_epi16(0x0101));
  const simde__m128i lo = simde_mm_shuffle_epi8(
      simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(kShiftLaneScaleLow)), idx);
  const simde__m128i hi = simde_mm_shuffle_epi8(
      simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(kShiftLaneScaleHigh)), idx);
  const simde__m128i scale = simde_mm_blendv_epi8(lo, hi, simde_mm_set1_epi16(0xFF00));
  return simde_mm_or_si128(simde_mm_mullo_epi16(a, scale), simde_mm_mulhi_epu16(a, scale));
#else
  const simde__m128i sh = simde_mm_and_si128(count, simde_mm_set1_epi16(0xF));
  const simde__m128i rsh = simde_mm_sub_epi16(simde_mm_set1_epi16(16), sh);
  return simde_mm_or_si128(ShiftLeftLanes<u16>(a, sh), ShiftRightLanes<u16>(a, rsh));
#endif
}

/** Shifts 8 bit lanes left by per lane counts. */
template <>
inline simde__m128i ShiftLeftLanes<u8>(simde__m128i a, simde__m128i count) {
  simde__m128i zero = simde_mm_setzero_si128();
  simde__m128i a_lo = simde_mm_unpacklo_epi8(a, zero);
  simde__m128i a_hi = simde_mm_unpackhi_epi8(a, zero);
  simde__m128i s_lo = simde_mm_unpacklo_epi8(count, zero);
  simde__m128i s_hi = simde_mm_unpackhi_epi8(count, zero);
  simde__m128i r_lo = ShiftLeftLanes<u16>(a_lo, s_lo);
  simde__m128i r_hi = ShiftLeftLanes<u16>(a_hi, s_hi);
  simde__m128i mask8 = simde_mm_set1_epi16(0xFF);
  r_lo = simde_mm_and_si128(r_lo, mask8);
  r_hi = simde_mm_and_si128(r_hi, mask8);
  return simde_mm_packus_epi16(r_lo, r_hi);
}

/** Reverses the 16 bytes of a vector register into guest byte order. */
inline simde__m128i ToGuestByteOrder(simde__m128i v) {
  return simde_mm_shuffle_epi8(
      v, simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(kVectorMaskL)));
}

/**
 * Writes the first count bytes of a 16 byte buffer to host memory, touching no other byte.
 *
 * @param bytes The 16 byte source in guest memory order.
 * @param count The number of bytes to write, 0 to 16.
 */
inline void StoreVectorBytes(u8* host, const u8* bytes, u32 count) {
  if (count == 16) {
    simde_mm_storeu_si128(reinterpret_cast<simde__m128i*>(host),
                          simde_mm_loadu_si128(reinterpret_cast<const simde__m128i*>(bytes)));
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

/**
 * Stores the first 16 - (ea & 0xF) guest order bytes of a vector, the stvlx operation.
 *
 * @param host The host address of ea.
 */
inline void StoreVectorLeft(u8* host, u32 ea, simde__m128i v) {
  alignas(16) u8 bytes[16];
  simde_mm_store_si128(reinterpret_cast<simde__m128i*>(bytes), ToGuestByteOrder(v));
  StoreVectorBytes(host, bytes, 16 - (ea & 0xF));
}

/**
 * Stores the last ea & 0xF guest order bytes of a vector at the start of the quadword that holds
 * ea, the stvrx operation. Writes nothing when ea is aligned.
 *
 * @param host The host address of the start of that quadword.
 */
inline void StoreVectorRight(u8* host, u32 ea, simde__m128i v) {
  alignas(16) u8 bytes[16];
  simde_mm_store_si128(reinterpret_cast<simde__m128i*>(bytes), ToGuestByteOrder(v));
  const u32 count = ea & 0xF;
  StoreVectorBytes(host, bytes + 16 - count, count);
}

/**
 * Stores a vector with the stvlx and stvrx pair used for unaligned stores.
 *
 * @param left_host The host address of the stvlx address.
 * @param left_ea The stvlx guest effective address.
 * @param right_host Host address of the start of the quadword containing the stvrx address.
 * @param right_ea The stvrx guest effective address.
 */
inline void StoreVectorPair(u8* left_host, u32 left_ea, u8* right_host, u32 right_ea,
                            simde__m128i v) {
  if (right_ea == left_ea + 16 && right_host == left_host + (16 - (left_ea & 0xF))) {
    simde_mm_storeu_si128(reinterpret_cast<simde__m128i*>(left_host), ToGuestByteOrder(v));
    return;
  }
  StoreVectorLeft(left_host, left_ea, v);
  StoreVectorRight(right_host, right_ea, v);
}

/** @} */

}  // namespace rex::ppc::simd

/** Vector tables at global scope for generated code. @{ */
using rex::ppc::simd::kVectorMaskL;
using rex::ppc::simd::kVectorMaskR;
using rex::ppc::simd::kVectorShiftTableL;
using rex::ppc::simd::kVectorShiftTableR;
/** @} */

namespace rex::ppc::simd {

/**
 * Reports whether a float to fixed point conversion clamps any lane, not counting a NaN lane.
 *
 * @tparam Signed True for the signed word conversion, false for the unsigned one.
 * @param scaled The floats after the scale multiply.
 * @return True when a lane lies outside the range of the destination word.
 */
template <bool Signed>
[[nodiscard]] inline bool IsConvertSaturating(simde__m128 scaled) noexcept {
  const auto above = simde_mm_cmpge_ps(scaled, simde_mm_set1_ps(Signed ? 0x1p31f : 0x1p32f));
  const auto below = Signed ? simde_mm_cmplt_ps(scaled, simde_mm_set1_ps(-0x1p31f))
                            : simde_mm_cmple_ps(scaled, simde_mm_set1_ps(-1.0f));
  return simde_mm_movemask_ps(simde_mm_or_ps(above, below)) != 0;
}

namespace detail {

/** Reports whether any byte of a vector is nonzero. */
inline bool AnyLaneNonZero(simde__m128i value) noexcept {
#if defined(__SSE4_1__)
  return !simde_mm_testz_si128(value, value);
#else
  return simde_mm_movemask_epi8(simde_mm_cmpeq_epi8(value, simde_mm_setzero_si128())) != 0xFFFF;
#endif
}

/**
 * Reports whether a saturating result differs from the wrapped one in any lane.
 *
 * @param wrapped The result with modulo arithmetic.
 * @param saturated The result with the clamped arithmetic.
 * @return True when at least one lane differs.
 */
inline bool AnyLaneDiffers(simde__m128i wrapped, simde__m128i saturated) {
#if defined(__SSE4_1__)
  const simde__m128i difference = simde_mm_xor_si128(wrapped, saturated);
  return !simde_mm_testz_si128(difference, difference);
#else
  return simde_mm_movemask_epi8(simde_mm_cmpeq_epi8(wrapped, saturated)) != 0xFFFF;
#endif
}

}  // namespace detail

/**
 * Adds the lanes of two vectors with saturation and reports whether any lane clamped.
 *
 * @tparam T The element type: i8, u8, i16, u16, i32 or u32.
 * @param a The first addend.
 * @param b The second addend.
 * @param saturated Set to 1 when any lane lies outside the range of T, otherwise 0.
 * @return The saturated sum.
 */
template <typename T>
simde__m128i SaturatingAdd(simde__m128i a, simde__m128i b, u8& saturated) noexcept;

/** Saturating signed byte add (vaddsbs). */
template <>
inline simde__m128i SaturatingAdd<i8>(simde__m128i a, simde__m128i b, u8& saturated) noexcept {
  const simde__m128i wrapped = simde_mm_add_epi8(a, b);
  const simde__m128i result = simde_mm_adds_epi8(a, b);
  saturated = detail::AnyLaneDiffers(wrapped, result) ? 1 : 0;
  return result;
}

/** Saturating unsigned byte add (vaddubs). */
template <>
inline simde__m128i SaturatingAdd<u8>(simde__m128i a, simde__m128i b, u8& saturated) noexcept {
  const simde__m128i wrapped = simde_mm_add_epi8(a, b);
  const simde__m128i result = simde_mm_adds_epu8(a, b);
  saturated = detail::AnyLaneDiffers(wrapped, result) ? 1 : 0;
  return result;
}

/** Saturating signed halfword add (vaddshs). */
template <>
inline simde__m128i SaturatingAdd<i16>(simde__m128i a, simde__m128i b, u8& saturated) noexcept {
  const simde__m128i wrapped = simde_mm_add_epi16(a, b);
  const simde__m128i result = simde_mm_adds_epi16(a, b);
  saturated = detail::AnyLaneDiffers(wrapped, result) ? 1 : 0;
  return result;
}

/** Saturating unsigned halfword add (vadduhs). */
template <>
inline simde__m128i SaturatingAdd<u16>(simde__m128i a, simde__m128i b, u8& saturated) noexcept {
  const simde__m128i wrapped = simde_mm_add_epi16(a, b);
  const simde__m128i result = simde_mm_adds_epu16(a, b);
  saturated = detail::AnyLaneDiffers(wrapped, result) ? 1 : 0;
  return result;
}

/** Saturating signed word add (vaddsws). */
template <>
inline simde__m128i SaturatingAdd<i32>(simde__m128i a, simde__m128i b, u8& saturated) noexcept {
  const simde__m128i sum = simde_mm_add_epi32(a, b);
  const simde__m128i overflow =
      simde_mm_and_si128(simde_mm_xor_si128(a, sum), simde_mm_xor_si128(b, sum));
  const simde__m128i saturated_value =
      simde_mm_xor_si128(simde_mm_srai_epi32(a, 31), simde_mm_set1_epi32(0x7FFFFFFF));
  saturated = simde_mm_movemask_ps(simde_mm_castsi128_ps(overflow)) != 0 ? 1 : 0;
  return simde_mm_castps_si128(simde_mm_blendv_ps(
      simde_mm_castsi128_ps(sum), simde_mm_castsi128_ps(saturated_value),
      simde_mm_castsi128_ps(overflow)));
}

/** Saturating unsigned word add (vadduws). */
template <>
inline simde__m128i SaturatingAdd<u32>(simde__m128i a, simde__m128i b, u8& saturated) noexcept {
  const simde__m128i available = simde_mm_xor_si128(a, simde_mm_cmpeq_epi32(a, a));
  const simde__m128i addend = simde_mm_min_epu32(available, b);
  const simde__m128i result = simde_mm_add_epi32(a, addend);
  saturated = detail::AnyLaneDiffers(addend, b) ? 1 : 0;
  return result;
}

/**
 * Subtracts the lanes of two vectors with saturation and reports whether any lane clamped.
 *
 * @tparam T The element type: i8, u8, i16, u16, i32 or u32.
 * @param a The minuend.
 * @param b The subtrahend.
 * @param saturated Set to 1 when any lane lies outside the range of T, otherwise 0.
 * @return The saturated difference.
 */
template <typename T>
simde__m128i SaturatingSub(simde__m128i a, simde__m128i b, u8& saturated) noexcept;

/** Saturating signed byte subtract (vsubsbs). */
template <>
inline simde__m128i SaturatingSub<i8>(simde__m128i a, simde__m128i b, u8& saturated) noexcept {
  const simde__m128i wrapped = simde_mm_sub_epi8(a, b);
  const simde__m128i result = simde_mm_subs_epi8(a, b);
  saturated = detail::AnyLaneDiffers(wrapped, result) ? 1 : 0;
  return result;
}

/** Saturating unsigned byte subtract (vsububs). */
template <>
inline simde__m128i SaturatingSub<u8>(simde__m128i a, simde__m128i b, u8& saturated) noexcept {
  const simde__m128i wrapped = simde_mm_sub_epi8(a, b);
  const simde__m128i result = simde_mm_subs_epu8(a, b);
  saturated = detail::AnyLaneDiffers(wrapped, result) ? 1 : 0;
  return result;
}

/** Saturating signed halfword subtract (vsubshs). */
template <>
inline simde__m128i SaturatingSub<i16>(simde__m128i a, simde__m128i b, u8& saturated) noexcept {
  const simde__m128i wrapped = simde_mm_sub_epi16(a, b);
  const simde__m128i result = simde_mm_subs_epi16(a, b);
  saturated = detail::AnyLaneDiffers(wrapped, result) ? 1 : 0;
  return result;
}

/** Saturating unsigned halfword subtract (vsubuhs). */
template <>
inline simde__m128i SaturatingSub<u16>(simde__m128i a, simde__m128i b, u8& saturated) noexcept {
  const simde__m128i wrapped = simde_mm_sub_epi16(a, b);
  const simde__m128i result = simde_mm_subs_epu16(a, b);
  saturated = detail::AnyLaneDiffers(wrapped, result) ? 1 : 0;
  return result;
}

/** Saturating signed word subtract (vsubsws). */
template <>
inline simde__m128i SaturatingSub<i32>(simde__m128i a, simde__m128i b, u8& saturated) noexcept {
#if defined(__SSE4_1__) && !defined(__AVX512F__)
  const simde__m128i difference = simde_mm_sub_epi32(a, b);
  const simde__m128i overflow =
      simde_mm_and_si128(simde_mm_xor_si128(a, b), simde_mm_xor_si128(a, difference));
  const simde__m128i saturated_value =
      simde_mm_xor_si128(simde_mm_srai_epi32(a, 31), simde_mm_set1_epi32(0x7FFFFFFF));
  saturated = simde_mm_movemask_ps(simde_mm_castsi128_ps(overflow)) != 0 ? 1 : 0;
  return simde_mm_castps_si128(simde_mm_blendv_ps(
      simde_mm_castsi128_ps(difference), simde_mm_castsi128_ps(saturated_value),
      simde_mm_castsi128_ps(overflow)));
#else
  alignas(16) i32 av[4], bv[4], rv[4];
  std::memcpy(av, &a, sizeof(av));
  std::memcpy(bv, &b, sizeof(bv));
  for (int i = 0; i < 4; ++i) {
    const i64 difference = i64(av[i]) - i64(bv[i]);
    rv[i] = difference > INT_MAX ? INT_MAX : difference < INT_MIN ? INT_MIN
                                                                   : static_cast<i32>(difference);
  }
  simde__m128i result;
  std::memcpy(&result, rv, sizeof(result));
  const simde__m128i difference = simde_mm_sub_epi32(a, b);
  const simde__m128i overflow =
      simde_mm_and_si128(simde_mm_xor_si128(a, b), simde_mm_xor_si128(a, difference));
  saturated = simde_mm_movemask_ps(simde_mm_castsi128_ps(overflow)) != 0 ? 1 : 0;
  return result;
#endif
}

/** Saturating unsigned word subtract (vsubuws). */
template <>
inline simde__m128i SaturatingSub<u32>(simde__m128i a, simde__m128i b, u8& saturated) noexcept {
  const simde__m128i subtrahend = simde_mm_min_epu32(a, b);
  const simde__m128i result = simde_mm_sub_epi32(a, subtrahend);
  saturated = detail::AnyLaneDiffers(subtrahend, a) ? 1 : 0;
  return result;
}

/**
 * Packs two vectors with saturation and reports whether any lane clamped.
 *
 * The first argument fills the low half of the result and the second the high half.
 *
 * @tparam To The destination element type: u8, i8, u16 or i16.
 * @tparam From The source element type: u16, i16, u32 or i32.
 * @param a The source for the low half.
 * @param b The source for the high half.
 * @param saturated Set to 1 when any source lane lies outside the destination range.
 * @return The packed result.
 */
template <typename To, typename From>
simde__m128i SaturatingPack(simde__m128i a, simde__m128i b, u8& saturated) noexcept;

/** Saturating pack of unsigned halfwords to unsigned bytes (vpkuhus). */
template <>
inline simde__m128i SaturatingPack<u8, u16>(simde__m128i a, simde__m128i b,
                                            u8& saturated) noexcept {
  const simde__m128i high_mask = simde_mm_set1_epi16(static_cast<i16>(0xFF00));
  saturated =
      detail::AnyLaneNonZero(simde_mm_and_si128(simde_mm_or_si128(a, b), high_mask)) ? 1 : 0;
  const simde__m128i max_value = simde_mm_set1_epi16(0x00FF);
  return simde_mm_packus_epi16(simde_mm_min_epu16(a, max_value),
                               simde_mm_min_epu16(b, max_value));
}

/** Saturating pack of signed halfwords to unsigned bytes (vpkshus). */
template <>
inline simde__m128i SaturatingPack<u8, i16>(simde__m128i a, simde__m128i b,
                                            u8& saturated) noexcept {
  const simde__m128i high_mask = simde_mm_set1_epi16(static_cast<i16>(0xFF00));
  saturated =
      detail::AnyLaneNonZero(simde_mm_and_si128(simde_mm_or_si128(a, b), high_mask)) ? 1 : 0;
  return simde_mm_packus_epi16(a, b);
}

/** Saturating pack of signed halfwords to signed bytes (vpkshss). */
template <>
inline simde__m128i SaturatingPack<i8, i16>(simde__m128i a, simde__m128i b,
                                            u8& saturated) noexcept {
  const simde__m128i low = simde_mm_set1_epi16(static_cast<i16>(-128));
  const simde__m128i high_mask = simde_mm_set1_epi16(static_cast<i16>(0xFF00));
  const simde__m128i outside = simde_mm_and_si128(
      simde_mm_or_si128(simde_mm_sub_epi16(a, low), simde_mm_sub_epi16(b, low)), high_mask);
  saturated = detail::AnyLaneNonZero(outside) ? 1 : 0;
  return simde_mm_packs_epi16(a, b);
}

/** Saturating pack of unsigned words to unsigned halfwords (vpkuwus). */
template <>
inline simde__m128i SaturatingPack<u16, u32>(simde__m128i a, simde__m128i b,
                                             u8& saturated) noexcept {
  const simde__m128i high_mask = simde_mm_set1_epi32(static_cast<i32>(0xFFFF0000u));
  saturated =
      detail::AnyLaneNonZero(simde_mm_and_si128(simde_mm_or_si128(a, b), high_mask)) ? 1 : 0;
  const simde__m128i max_value = simde_mm_set1_epi32(0xFFFF);
  return simde_mm_packus_epi32(simde_mm_min_epu32(a, max_value),
                               simde_mm_min_epu32(b, max_value));
}

/** Saturating pack of signed words to unsigned halfwords (vpkswus). */
template <>
inline simde__m128i SaturatingPack<u16, i32>(simde__m128i a, simde__m128i b,
                                             u8& saturated) noexcept {
  const simde__m128i high_mask = simde_mm_set1_epi32(static_cast<i32>(0xFFFF0000u));
  saturated =
      detail::AnyLaneNonZero(simde_mm_and_si128(simde_mm_or_si128(a, b), high_mask)) ? 1 : 0;
  return simde_mm_packus_epi32(a, b);
}

/** Saturating pack of signed words to signed halfwords (vpkswss). */
template <>
inline simde__m128i SaturatingPack<i16, i32>(simde__m128i a, simde__m128i b,
                                             u8& saturated) noexcept {
  const simde__m128i low = simde_mm_set1_epi32(static_cast<i32>(-32768));
  const simde__m128i high_mask = simde_mm_set1_epi32(static_cast<i32>(0xFFFF0000u));
  const simde__m128i outside = simde_mm_and_si128(
      simde_mm_or_si128(simde_mm_sub_epi32(a, low), simde_mm_sub_epi32(b, low)), high_mask);
  saturated = detail::AnyLaneNonZero(outside) ? 1 : 0;
  return simde_mm_packs_epi32(a, b);
}

/**
 * Reports whether a saturating vector add clamps any lane.
 *
 * @tparam Bits The element width, 8, 16 or 32.
 * @tparam Signed True for the signed forms, false for the unsigned ones.
 * @return True when a lane overflows its element range.
 */
template <u32 Bits, bool Signed>
[[nodiscard]] inline bool IsAddSaturating(simde__m128i a, simde__m128i b) noexcept {
  if constexpr (Bits == 8) {
    return detail::AnyLaneDiffers(simde_mm_add_epi8(a, b),
                                  Signed ? simde_mm_adds_epi8(a, b) : simde_mm_adds_epu8(a, b));
  } else if constexpr (Bits == 16) {
    return detail::AnyLaneDiffers(simde_mm_add_epi16(a, b),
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

/**
 * Reports whether a saturating vector subtract clamps any lane.
 *
 * @tparam Bits The element width, 8, 16 or 32.
 * @tparam Signed True for the signed forms, false for the unsigned ones.
 * @param a The minuend.
 * @param b The subtrahend.
 * @return True when a lane overflows its element range.
 */
template <u32 Bits, bool Signed>
[[nodiscard]] inline bool IsSubSaturating(simde__m128i a, simde__m128i b) noexcept {
  if constexpr (Bits == 8) {
    return detail::AnyLaneDiffers(simde_mm_sub_epi8(a, b),
                                  Signed ? simde_mm_subs_epi8(a, b) : simde_mm_subs_epu8(a, b));
  } else if constexpr (Bits == 16) {
    return detail::AnyLaneDiffers(simde_mm_sub_epi16(a, b),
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

/**
 * Reports whether a saturating vector pack clamps any lane of its two operands.
 *
 * @tparam SourceBits The source element width, 16 or 32.
 * @tparam SignedDest True when the packed elements are signed.
 * @return True when a source element lies outside the range of the packed element.
 */
template <u32 SourceBits, bool SignedDest>
[[nodiscard]] inline bool IsPackSaturating(simde__m128i a, simde__m128i b) noexcept {
  constexpr u32 kDestBits = SourceBits / 2;
  constexpr u32 kRange = (1u << kDestBits) - 1;
  constexpr u32 kLow = SignedDest ? (0u - (1u << (kDestBits - 1))) : 0u;
  if constexpr (SourceBits == 16) {
#if defined(__SSE4_1__)
    const simde__m128i high_mask = simde_mm_set1_epi16(static_cast<i16>(~kRange));
    simde__m128i first = a;
    simde__m128i second = b;
    if constexpr (kLow != 0) {
      const simde__m128i low = simde_mm_set1_epi16(static_cast<i16>(kLow));
      first = simde_mm_sub_epi16(first, low);
      second = simde_mm_sub_epi16(second, low);
    }
    return detail::AnyLaneNonZero(
        simde_mm_and_si128(simde_mm_or_si128(first, second), high_mask));
#else
    const auto low = simde_mm_set1_epi16(static_cast<i16>(kLow));
    const auto range = simde_mm_set1_epi16(static_cast<i16>(kRange));
    const auto outside = simde_mm_or_si128(simde_mm_subs_epu16(simde_mm_sub_epi16(a, low), range),
                                           simde_mm_subs_epu16(simde_mm_sub_epi16(b, low), range));
    return simde_mm_movemask_epi8(simde_mm_cmpeq_epi8(outside, simde_mm_setzero_si128())) != 0xFFFF;
#endif
  } else {
#if defined(__SSE4_1__)
    const simde__m128i high_mask = simde_mm_set1_epi32(static_cast<i32>(~kRange));
    simde__m128i first = a;
    simde__m128i second = b;
    if constexpr (kLow != 0) {
      const simde__m128i low = simde_mm_set1_epi32(static_cast<i32>(kLow));
      first = simde_mm_sub_epi32(first, low);
      second = simde_mm_sub_epi32(second, low);
    }
    return detail::AnyLaneNonZero(
        simde_mm_and_si128(simde_mm_or_si128(first, second), high_mask));
#else
    const auto low = simde_mm_set1_epi32(static_cast<i32>(kLow));
    const auto range = simde_mm_set1_epi32(static_cast<i32>(kRange));
    const auto first = simde_mm_sub_epi32(a, low);
    const auto second = simde_mm_sub_epi32(b, low);
    const auto inside =
        simde_mm_and_si128(simde_mm_cmpeq_epi32(simde_mm_max_epu32(first, range), range),
                           simde_mm_cmpeq_epi32(simde_mm_max_epu32(second, range), range));
    return simde_mm_movemask_epi8(inside) != 0xFFFF;
#endif
  }
}

namespace detail {

/** The integer range a packed field accepts, with a flag for fields that never saturate. */
struct PackRange {
  bool checked;
  f64 low;
  f64 high;
};

inline constexpr PackRange kUnchecked{false, 0.0, 0.0};
inline constexpr PackRange kByteRange{true, 0.0, 255.0};
inline constexpr PackRange kShortRange{true, -32767.0, 32767.0};
inline constexpr PackRange kSigned10Range{true, -511.0, 511.0};
inline constexpr PackRange kSigned20Range{true, -524287.0, 524287.0};
inline constexpr PackRange kTwoBitRange{true, 0.0, 3.0};
inline constexpr PackRange kFourBitRange{true, 0.0, 15.0};

/** The integer range of each vector element, indexed by pack format. */
inline constexpr std::array<std::array<PackRange, 4>, 7> kPackD3DRanges = {{
    {kByteRange, kByteRange, kByteRange, kByteRange},
    {kShortRange, kShortRange, kUnchecked, kUnchecked},
    {kSigned10Range, kSigned10Range, kSigned10Range, kTwoBitRange},
    {kUnchecked, kUnchecked, kUnchecked, kUnchecked},
    {kShortRange, kShortRange, kShortRange, kShortRange},
    {kUnchecked, kUnchecked, kUnchecked, kUnchecked},
    {kSigned20Range, kSigned20Range, kSigned20Range, kFourBitRange},
}};

/** The lowest or highest float of each host lane range, or 0 for a lane that never saturates. */
template <u32 Type, bool High>
inline constexpr std::array<f32, 4> kPackD3DBounds = [] {
  std::array<f32, 4> bounds{};
  for (u32 lane = 0; lane < 4; ++lane) {
    const PackRange& range = kPackD3DRanges[Type][3 - lane];
    bounds[lane] =
        range.checked ? static_cast<f32>(3.0 + (High ? range.high : range.low) / 4194304.0) : 0.0f;
  }
  return bounds;
}();

/** The all ones mask of each host lane that can saturate. */
template <u32 Type>
inline constexpr std::array<u32, 4> kPackD3DChecked = [] {
  std::array<u32, 4> mask{};
  for (u32 lane = 0; lane < 4; ++lane) {
    mask[lane] = kPackD3DRanges[Type][3 - lane].checked ? 0xFFFFFFFFu : 0u;
  }
  return mask;
}();

}  // namespace detail

/**
 * Reports whether a vpkd3d128 pack saturates. Every vector element counts, whatever the mask and
 * shift write, and a NaN element never saturates.
 *
 * @tparam Type The pack format, 0 to 6.
 * @return True when an element lies outside the range of its packed field.
 */
template <u32 Type>
[[nodiscard]] inline bool IsPackD3DSaturating(simde__m128 source) noexcept {
  const auto low = simde_mm_loadu_ps(detail::kPackD3DBounds<Type, false>.data());
  const auto high = simde_mm_loadu_ps(detail::kPackD3DBounds<Type, true>.data());
  const auto checked =
      simde_mm_loadu_ps(reinterpret_cast<const f32*>(detail::kPackD3DChecked<Type>.data()));
  const auto inside =
      simde_mm_and_ps(simde_mm_cmpge_ps(source, low), simde_mm_cmple_ps(source, high));
  const auto outside = simde_mm_andnot_ps(inside, simde_mm_cmpord_ps(source, source));
  return simde_mm_movemask_ps(simde_mm_and_ps(outside, checked)) != 0;
}

}  // namespace rex::ppc::simd

namespace rex::ppc::simd {

namespace detail {

/** The placement and NaN field of a vector element in the 64 bit packed result. */
struct PackField {
  u8 shift;
  u8 width;
  u32 nan_field;
};

/** The lanes of a pack format in element order, with the number of lanes the format packs. */
struct PackLayout {
  std::array<PackField, 4> lanes;
  u32 count;
  bool half;
};

inline constexpr std::array<PackLayout, 7> kPackLayouts = {{
    {{{{16, 8, 0}, {8, 8, 0}, {0, 8, 0}, {24, 8, 0}}}, 4, false},
    {{{{16, 16, 0x8000}, {0, 16, 0x8000}, {}, {}}}, 2, false},
    {{{{0, 10, 0x200}, {10, 10, 0x200}, {20, 10, 0x200}, {30, 2, 0}}}, 4, false},
    {{{{16, 16, 0}, {0, 16, 0}, {}, {}}}, 2, true},
    {{{{48, 16, 0x8000}, {32, 16, 0x8000}, {16, 16, 0x8000}, {0, 16, 0x8000}}}, 4, false},
    {{{{48, 16, 0}, {32, 16, 0}, {16, 16, 0}, {0, 16, 0}}}, 4, true},
    {{{{0, 20, 0x80000}, {20, 20, 0x80000}, {40, 20, 0x80000}, {60, 4, 0}}}, 4, false},
}};

/**
 * Converts the 3.0 + k form of a vector element to a field.
 *
 * @param bits The element bits.
 * @param range The integer range the field accepts.
 * @param saturated Receives 1 when the element lay outside the range.
 * @return The field, clamped to the range, or the NaN field for a NaN.
 */
inline u64 PackInteger(u32 bits, const PackRange& range, const PackField& lane, u8& saturated) {
  const u64 mask = (u64{1} << lane.width) - 1;
  if ((bits & 0x7FFFFFFFu) > 0x7F800000u) {
    return lane.nan_field;
  }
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

/**
 * Converts a vector element to a 16 bit float, truncating the mantissa, flushing a denormal result
 * to a signed zero and setting every mantissa bit for an overflow or a NaN.
 *
 * @param bits The element bits.
 * @return The float16 bits.
 */
inline u64 PackHalf(u32 bits) {
  const u32 sign = (bits >> 16) & 0x8000u;
  const u32 magnitude = bits & 0x7FFFFFFFu;
  if (magnitude > 0x477FE000u) {
    return sign | 0x7FFFu;
  }
  const u32 exponent = magnitude >> 23;
  if (exponent <= 0x70u) {
    return sign;
  }
  return sign | (((exponent - 0x70u) << 10) + ((magnitude & 0x7FE000u) >> 13));
}

#if defined(__SSE4_1__)
/** Per host lane clamp bounds, field mask, NaN field and saturation mask of a pack format. */
template <u32 Type>
struct PackHostLanes {
  alignas(16) std::array<u32, 4> low;
  alignas(16) std::array<u32, 4> high;
  alignas(16) std::array<u32, 4> mask;
  alignas(16) std::array<u32, 4> nan_field;
  alignas(16) std::array<u32, 4> checked;
};

template <u32 Type>
inline constexpr PackHostLanes<Type> kPackHostLanes = [] {
  PackHostLanes<Type> data{};
  constexpr const PackLayout& layout = kPackLayouts[Type];
  for (u32 lane = 0; lane < 4; ++lane) {
    const u32 element = 3 - lane;
    data.low[lane] = 0x80000000u;
    data.high[lane] = 0x7FFFFFFFu;
    if (element < layout.count) {
      const PackField& field = layout.lanes[element];
      const PackRange& range = kPackD3DRanges[Type][element];
      data.mask[lane] = (u32{1} << field.width) - 1;
      data.nan_field[lane] = field.nan_field;
      data.checked[lane] = range.checked ? 0xFFFFFFFFu : 0u;
      if (range.checked) {
        data.low[lane] = static_cast<u32>(static_cast<i32>(range.low));
        data.high[lane] = static_cast<u32>(static_cast<i32>(range.high));
      }
    }
  }
  return data;
}();

/** Converts all four host lanes of an integer pack format to masked fields. */
template <u32 Type>
inline simde__m128i PackIntegerFields(simde__m128i bits, u8& saturated) {
  constexpr const PackHostLanes<Type>& data = kPackHostLanes<Type>;
  const auto abs_bits = simde_mm_and_si128(bits, simde_mm_set1_epi32(0x7FFFFFFF));
  const auto nan = simde_mm_cmpgt_epi32(abs_bits, simde_mm_set1_epi32(0x7F800000));
  const auto offset = simde_mm_sub_epi32(bits, simde_mm_set1_epi32(0x40400000));
  const auto negative = simde_mm_srai_epi32(bits, 31);
  const auto k = simde_mm_andnot_si128(negative, offset);
  const auto load = [](const std::array<u32, 4>& values) {
    return simde_mm_loadu_si128(reinterpret_cast<const simde__m128i*>(values.data()));
  };
  const auto low = load(data.low);
  const auto high = load(data.high);
  const auto checked = load(data.checked);
  const auto below = simde_mm_or_si128(simde_mm_cmpgt_epi32(low, k),
                                       simde_mm_and_si128(negative, checked));
  const auto above = simde_mm_cmpgt_epi32(k, high);
  const auto outside = simde_mm_andnot_si128(nan, simde_mm_or_si128(below, above));
  if (simde_mm_movemask_ps(simde_mm_castsi128_ps(outside)) != 0) saturated = 1;
  auto clamped = simde_mm_blendv_epi8(k, low, below);
  clamped = simde_mm_blendv_epi8(clamped, high, above);
  clamped = simde_mm_blendv_epi8(clamped, load(data.nan_field), nan);
  return simde_mm_and_si128(clamped, load(data.mask));
}

/** Converts all four host lanes of a half float pack format to half fields. */
inline simde__m128i PackHalfFields(simde__m128i bits) {
  const auto magnitude = simde_mm_and_si128(bits, simde_mm_set1_epi32(0x7FFFFFFF));
  const auto sign =
      simde_mm_and_si128(simde_mm_srli_epi32(bits, 16), simde_mm_set1_epi32(0x8000));
  const auto normal = simde_mm_sub_epi32(simde_mm_srli_epi32(magnitude, 13),
                                         simde_mm_set1_epi32(0x1C000));
  auto result = simde_mm_or_si128(sign, normal);
  const auto flush = simde_mm_cmpgt_epi32(simde_mm_set1_epi32(0x38800000), magnitude);
  result = simde_mm_blendv_epi8(result, sign, flush);
  const auto overflow = simde_mm_cmpgt_epi32(magnitude, simde_mm_set1_epi32(0x477FE000));
  const auto nan_field = simde_mm_or_si128(sign, simde_mm_set1_epi32(0x7FFF));
  return simde_mm_blendv_epi8(result, nan_field, overflow);
}

/** Packs the masked host lane fields into the 64 bit result of a pack format. */
template <u32 Type>
inline u64 AssemblePackFields(simde__m128i fields) {
  if constexpr (Type == 1 || Type == 3) {
    const auto words = simde_mm_packus_epi32(fields, fields);
    return static_cast<u64>(
        static_cast<u32>(simde_mm_cvtsi128_si32(simde_mm_srli_si128(words, 4))));
  } else if constexpr (Type == 4 || Type == 5) {
    const auto words = simde_mm_packus_epi32(fields, fields);
    alignas(16) u64 halves[2];
    simde_mm_store_si128(reinterpret_cast<simde__m128i*>(halves), words);
    return halves[0];
  } else if constexpr (Type == 2) {
    const auto reversed = simde_mm_shuffle_epi32(fields, 0x1B);
    const auto shifted = simde_mm_mullo_epi32(
        reversed, simde_mm_set_epi32(0x40000000, 0x00100000, 0x00000400, 0x00000001));
    auto folded = simde_mm_or_si128(shifted, simde_mm_srli_si128(shifted, 8));
    folded = simde_mm_or_si128(folded, simde_mm_srli_si128(folded, 4));
    return static_cast<u64>(static_cast<u32>(simde_mm_cvtsi128_si32(folded)));
  } else if constexpr (Type == 6) {
    alignas(16) u32 lanes[4];
    simde_mm_store_si128(reinterpret_cast<simde__m128i*>(lanes), fields);
    return static_cast<u64>(lanes[3]) | (static_cast<u64>(lanes[2]) << 20) |
           (static_cast<u64>(lanes[1]) << 40) | (static_cast<u64>(lanes[0]) << 60);
  } else {
    return 0;
  }
}
#endif

/**
 * Packs the four elements of a vector into the 64 bit result of a pack format.
 *
 * @tparam Type The pack format, 0 to 6.
 * @param saturated Receives 1 when an element lay outside the range of its field.
 * @return The packed result with the low word in the low 32 bits.
 */
template <u32 Type>
inline u64 PackElements(const VRegister& source, u8& saturated) {
  if constexpr (Type == 0) {
    const auto bits = simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(source.u32));
    const auto offset = simde_mm_sub_epi32(bits, simde_mm_set1_epi32(0x40400000));
#if defined(__SSE4_1__) && !defined(__AVX512F__)
    const auto below =
        simde_mm_cmpgt_epi32(simde_mm_setzero_si128(), simde_mm_or_si128(bits, offset));
    const auto above = simde_mm_cmpgt_epi32(offset, simde_mm_set1_epi32(255));
    const auto not_a_number = simde_mm_cmpgt_epi32(
        simde_mm_and_si128(bits, simde_mm_set1_epi32(0x7FFFFFFF)),
        simde_mm_set1_epi32(0x7F800000));
    const auto outside =
        simde_mm_andnot_si128(not_a_number, simde_mm_or_si128(below, above));
    saturated = simde_mm_movemask_ps(simde_mm_castsi128_ps(outside)) != 0 ? 1 : 0;
    const auto clamped =
        simde_mm_min_epi32(simde_mm_andnot_si128(simde_mm_or_si128(below, not_a_number), offset),
                           simde_mm_set1_epi32(255));
    const auto bytes = simde_mm_shuffle_epi8(
        clamped, simde_mm_set_epi8(-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, 0, 12, 8, 4));
    return static_cast<u32>(simde_mm_cvtsi128_si32(bytes));
#else
    const auto negative = simde_mm_srai_epi32(bits, 31);
    const auto below =
        simde_mm_or_si128(negative, simde_mm_cmpgt_epi32(simde_mm_setzero_si128(), offset));
    const auto above =
        simde_mm_andnot_si128(below, simde_mm_cmpgt_epi32(offset, simde_mm_set1_epi32(255)));
    const auto not_a_number = simde_mm_cmpgt_epi32(
        simde_mm_and_si128(bits, simde_mm_set1_epi32(0x7FFFFFFF)), simde_mm_set1_epi32(0x7F800000));
    const auto outside = simde_mm_andnot_si128(not_a_number, simde_mm_or_si128(below, above));
    saturated = simde_mm_movemask_epi8(outside) != 0 ? 1 : 0;
    const auto clamped =
        simde_mm_andnot_si128(simde_mm_or_si128(below, not_a_number),
                              simde_mm_or_si128(simde_mm_and_si128(above, simde_mm_set1_epi32(255)),
                                                simde_mm_andnot_si128(above, offset)));
    const auto bytes = simde_mm_shuffle_epi8(
        clamped, simde_mm_set_epi8(-1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, -1, 0, 12, 8, 4));
    return static_cast<u32>(simde_mm_cvtsi128_si32(bytes));
#endif
  }
#if defined(__SSE4_1__)
  else if constexpr (Type != 1) {
    const auto bits = simde_mm_load_si128(reinterpret_cast<const simde__m128i*>(source.u32));
    if constexpr (Type == 3 || Type == 5) {
      return AssemblePackFields<Type>(PackHalfFields(bits));
    } else {
      return AssemblePackFields<Type>(PackIntegerFields<Type>(bits, saturated));
    }
  }
#endif
  else {
    constexpr const detail::PackLayout& kLayout = detail::kPackLayouts[Type];
    u64 packed = 0;
    for (u32 i = 0; i < kLayout.count; ++i) {
      const u32 bits = source.u32[3 - i];
      const detail::PackField& lane = kLayout.lanes[i];
      const u64 field = kLayout.half ? detail::PackHalf(bits)
                                     : detail::PackInteger(bits, detail::kPackD3DRanges[Type][i],
                                                           lane, saturated);
      packed |= field << lane.shift;
    }
    return packed;
  }
}

}  // namespace detail

/**
 * Packs a vector the way vpkd3d128 does. Element 0 is word index 3 of the register, and dest may
 * be source.
 *
 * @tparam Type The pack format, 0 to 6.
 * @tparam Mask The vpkd3d128 mask, 0 to 3.
 * @tparam Shift The vpkd3d128 shift, 0 to 3.
 * @return 1 when an element lay outside the range of its field, otherwise 0.
 */
template <u32 Type, u32 Mask, u32 Shift>
inline u8 PackD3D(VRegister& dest, const VRegister& source) {
  u8 saturated = 0;
  const u64 packed = detail::PackElements<Type>(source, saturated);
  const u32 lo = static_cast<u32>(packed);
  const u32 hi = static_cast<u32>(packed >> 32);
  if constexpr (Mask == 3 && Shift == 3) {
    dest.u32[0] = hi;
  } else {
    dest.u32[Shift] = lo;
    if constexpr (Mask >= 2 && Shift < 3) {
      dest.u32[Shift + 1] = hi;
    }
  }
  return saturated;
}

}  // namespace rex::ppc::simd
