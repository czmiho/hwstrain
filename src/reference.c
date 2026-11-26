// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Michal Kwolek
//
// Scalar C reference implementations of the SIMD kernels. They define the
// expected ("golden") results, so they must stay bit-exact with kernels.asm.
//
// This file is compiled with -ffp-contract=off: in the SSE variant x*x - c is
// a real multiply followed by a subtract (two roundings), while __builtin_fma
// in the fused variant rounds once - exactly like vfmsub213pd.

#include "arch.h"
#include <string.h>

const char *const isa_name[ISA_N] = { "sse", "avx2", "avx512" };
const int isa_lanes[ISA_N] = { 24, 48, 224 };
const int isa_width[ISA_N] = { 2, 4, 8 };

const fpu_fn fpu_kernel[ISA_N] = { fpu_chaos_sse, fpu_chaos_avx2, fpu_chaos_avx512 };
const int_fn int_kernel[ISA_N] = { int_mix_sse, int_mix_avx2, int_mix_avx512 };
const fill_fn fill_kernel[ISA_N] = { pat_fill_sse, pat_fill_avx2, pat_fill_avx512 };
const verify_fn verify_kernel[ISA_N] = { pat_verify_sse, pat_verify_avx2, pat_verify_avx512 };

static inline uint64_t bits(double d) { uint64_t q; memcpy(&q, &d, 8); return q; }
static inline double flip(double d, int b) { uint64_t q = bits(d) ^ (1ull << b); memcpy(&d, &q, 8); return d; }

/* Lane l belongs to vector register l/W; registers are distributed round-robin
 * over the four checksum accumulators (see kernels.asm). Integer addition is
 * associative, so the order in which the asm code adds does not matter. */
#define FPU_REF_BODY(OP)                                                              \
    int L = isa_lanes[isa], W = isa_width[isa];                                       \
    double x[224];                                                                    \
    uint64_t acc[32];                                                                 \
    memcpy(x, st, (size_t)L * 8);                                                     \
    memcpy(acc, st + L, (size_t)4 * W * 8);                                           \
    for (size_t s = 0; s < steps; s++) {                                              \
        const double *c = buf + pos;                                                  \
        for (int l = 0; l < L; l++) {                                                 \
            int ai = ((l / W) % 4) * W + l % W;                                       \
            double v = OP(x[l], c[l]);                                                \
            if ((long)s == fault_step && l == fault_lane) v = flip(v, fault_bit);     \
            acc[ai] += bits(v);                                                       \
            v = OP(v, c[l]);                                                          \
            acc[ai] += bits(v);                                                       \
            x[l] = v;                                                                 \
        }                                                                             \
        pos += (size_t)L;                                                             \
        if (pos >= n) pos = 0;                                                        \
    }                                                                                 \
    memcpy(st, x, (size_t)L * 8);                                                     \
    memcpy(st + L, acc, (size_t)4 * W * 8);

#define OP_FUSED(v, c) __builtin_fma((v), (v), -(c))
#define OP_PLAIN(v, c) ((v) * (v) - (c))

__attribute__((target("avx2,fma")))
static void fpu_ref_fused(int isa, double *st, const double *buf, size_t n, size_t pos, size_t steps,
                          long fault_step, int fault_lane, int fault_bit)
{
    FPU_REF_BODY(OP_FUSED)
}

static void fpu_ref_plain(int isa, double *st, const double *buf, size_t n, size_t pos, size_t steps,
                          long fault_step, int fault_lane, int fault_bit)
{
    FPU_REF_BODY(OP_PLAIN)
}

void fpu_ref(int isa, double *state, const double *buf, size_t n, size_t pos, size_t steps,
             long fault_step, int fault_lane, int fault_bit)
{
    if (isa == ISA_SSE) fpu_ref_plain(isa, state, buf, n, pos, steps, fault_step, fault_lane, fault_bit);
    else                fpu_ref_fused(isa, state, buf, n, pos, steps, fault_step, fault_lane, fault_bit);
}

void int_ref(int isa, uint64_t *st, const uint64_t *buf, size_t n, size_t pos, size_t steps, uint64_t mask,
             long fault_step, int fault_lane, int fault_bit)
{
    int L = isa_lanes[isa];
    uint64_t x[224], r = st[L];
    memcpy(x, st, (size_t)L * 8);
    for (size_t s = 0; s < steps; s++) {
        r *= 0x9E3779B97F4A7C15ull;
        r ^= r >> 29;
        r += buf[r & mask];
        r = (r >> 17) | (r << 47);
        const uint64_t *c = buf + pos;
        for (int l = 0; l < L; l++) {
            uint64_t v = x[l] ^ c[l];
            v = (v & 0xFFFFFFFFull) * 0xF83F6E2Bull + (v >> 32);
            v ^= v << 13;
            if ((long)s == fault_step && l == fault_lane) v ^= 1ull << fault_bit;
            x[l] = v;
        }
        pos += (size_t)L;
        if (pos >= n) pos = 0;
    }
    memcpy(st, x, (size_t)L * 8);
    st[L] = r;
}

void pat_fill_ref(uint64_t *dst, size_t nwords, const uint64_t *base, uint64_t key)
{
    for (size_t i = 0; i < nwords; i++)
        dst[i] = base[i & 511] ^ key ^ (uint64_t)i;
}
