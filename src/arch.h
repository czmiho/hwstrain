// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Michal Kwolek
//
// Instruction-set variants and the interface of the SIMD kernels (kernels.asm)
// together with their bit-exact C reference implementations (reference.c).

#ifndef ARCH_H
#define ARCH_H

#include <stddef.h>
#include <stdint.h>

enum { ISA_SSE, ISA_AVX2, ISA_AVX512, ISA_N };

extern const char *const isa_name[ISA_N];

/* Every kernel processes L independent "lanes" = chains * vector width W.
 * The same lane count is used by fpu_chaos and int_mix. */
extern const int isa_lanes[ISA_N];   /* L: 24 / 48 / 224 */
extern const int isa_width[ISA_N];   /* W: doubles per vector, 2 / 4 / 8 */

/* ---------------------------------------------------------------------------
 * fpu_chaos: chaotic FMA iteration with an integer checksum
 *
 *   state = x[L] (double) followed by acc[4*W] (uint64)
 *   one step, for every lane l:   c = buf[pos + l]
 *                                 2x { x = x*x - c;  acc[(l/W)%4][l%W] += bits(x) }
 *   pos advances by L and wraps at n (n must be a multiple of L).
 *
 * The SSE variant uses mulpd+subpd (two roundings), AVX2/AVX-512 use a fused
 * multiply-subtract (one rounding); each has a matching C reference.
 * ------------------------------------------------------------------------- */
typedef void (*fpu_fn)(double *state, const double *buf, size_t n, size_t pos, size_t steps);
void fpu_chaos_sse(double *, const double *, size_t, size_t, size_t);
void fpu_chaos_avx2(double *, const double *, size_t, size_t, size_t);
void fpu_chaos_avx512(double *, const double *, size_t, size_t, size_t);

#define FPU_STATE_MAX (224 + 32)
static inline int fpu_state_len(int isa) { return isa_lanes[isa] + 4 * isa_width[isa]; }

/* ---------------------------------------------------------------------------
 * int_mix: vector multiply-with-carry + xorshift, plus a scalar chain with
 * data-dependent loads (exercises AGU/TLB/load latency)
 *
 *   state = x[L] (uint64) followed by the scalar chain value r
 *   scalar:  r = r*K64;  r ^= r>>29;  r += buf[r & mask];  r = ror(r, 17)
 *   vector:  x ^= buf[pos+l];  x = lo32(x)*K32 + (x>>32);  x ^= x<<13
 * ------------------------------------------------------------------------- */
typedef void (*int_fn)(uint64_t *state, const uint64_t *buf, size_t n, size_t pos, size_t steps, uint64_t mask);
void int_mix_sse(uint64_t *, const uint64_t *, size_t, size_t, size_t, uint64_t);
void int_mix_avx2(uint64_t *, const uint64_t *, size_t, size_t, size_t, uint64_t);
void int_mix_avx512(uint64_t *, const uint64_t *, size_t, size_t, size_t, uint64_t);

#define INT_STATE_MAX (224 + 8)
static inline int int_state_len(int isa) { return isa_lanes[isa] + 8; }   /* x[L], r, padding */

/* ---------------------------------------------------------------------------
 * pattern fill / verify (fabric and memory tests)
 *
 *   dst[i] = base[i & 511] ^ key ^ i          nwords % 512 == 0, dst 64-byte aligned
 *   verify returns the OR of (src[i] ^ expected) over all words: 0 = no error
 * ------------------------------------------------------------------------- */
typedef void (*fill_fn)(uint64_t *dst, size_t nwords, const uint64_t *base, uint64_t key);
typedef uint64_t (*verify_fn)(const uint64_t *src, size_t nwords, const uint64_t *base, uint64_t key);
void pat_fill_sse(uint64_t *, size_t, const uint64_t *, uint64_t);
void pat_fill_avx2(uint64_t *, size_t, const uint64_t *, uint64_t);
void pat_fill_avx512(uint64_t *, size_t, const uint64_t *, uint64_t);
uint64_t pat_verify_sse(const uint64_t *, size_t, const uint64_t *, uint64_t);
uint64_t pat_verify_avx2(const uint64_t *, size_t, const uint64_t *, uint64_t);
uint64_t pat_verify_avx512(const uint64_t *, size_t, const uint64_t *, uint64_t);

extern const fpu_fn fpu_kernel[ISA_N];
extern const int_fn int_kernel[ISA_N];
extern const fill_fn fill_kernel[ISA_N];
extern const verify_fn verify_kernel[ISA_N];

/* ---------------------------------------------------------------------------
 * C reference implementations (reference.c). Optional fault injection models a
 * wrong arithmetic result: after the first operation of step fault_step the bit
 * fault_bit of lane fault_lane is flipped (fault_step < 0 = no fault).
 * ------------------------------------------------------------------------- */
void fpu_ref(int isa, double *state, const double *buf, size_t n, size_t pos, size_t steps,
             long fault_step, int fault_lane, int fault_bit);
void int_ref(int isa, uint64_t *state, const uint64_t *buf, size_t n, size_t pos, size_t steps, uint64_t mask,
             long fault_step, int fault_lane, int fault_bit);
void pat_fill_ref(uint64_t *dst, size_t nwords, const uint64_t *base, uint64_t key);

/* Parameters of the chaotic map: c ∈ [2-2e, 2-e] keeps x inside [-(2-e), 2-e]. */
#define CHAOS_E 0x1p-12

static inline uint64_t splitmix64(uint64_t x)
{
    x += 0x9E3779B97F4A7C15ull;
    x = (x ^ (x >> 30)) * 0xBF58476D1CE4E5B9ull;
    x = (x ^ (x >> 27)) * 0x94D049BB133111EBull;
    return x ^ (x >> 31);
}

/* uniform double in [0, 1) */
static inline double u01(uint64_t r) { return (double)(r >> 11) * (1.0 / 9007199254740992.0); }

#endif
