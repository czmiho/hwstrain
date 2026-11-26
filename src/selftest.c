// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Michal Kwolek
//
// Self-test, run before every test and by the `selftest` command:
//   1. every assembly kernel must match its C reference bit for bit
//      (including buffer wrap-around and a non-zero start position)
//   2. sensitivity: a single wrong arithmetic result injected into the C
//      reference (one lane, one bit, also the lowest bit) must change the
//      final state - otherwise errors could go unnoticed
//   3. pattern verify must report every single flipped bit

#include "engine.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int test_fpu(int isa, int *det, int *trials)
{
    int L = isa_lanes[isa], SL = fpu_state_len(isa), ok = 1;
    size_t n = (size_t)L * 37, steps = 3000;
    double *m = big_alloc(n * 8);
    for (size_t i = 0; i < n; i++) m[i] = 2 - 2 * CHAOS_E + CHAOS_E * u01(splitmix64(i + 99));
    double a[FPU_STATE_MAX] __attribute__((aligned(64))), b[FPU_STATE_MAX] __attribute__((aligned(64)));
    double s0[FPU_STATE_MAX];

    for (int t = 0; t < 4; t++) {
        size_t pos = (size_t)L * (t * 13) % n;
        memset(a, 0, sizeof a);
        for (int l = 0; l < L; l++) a[l] = -(2 - CHAOS_E) + 2 * (2 - CHAOS_E) * u01(splitmix64(t * 1000 + l));
        memcpy(b, a, sizeof a);
        fpu_kernel[isa](a, m, n, pos, steps);
        fpu_ref(isa, b, m, n, pos, steps, -1, 0, 0);
        if (memcmp(a, b, (size_t)SL * 8)) ok = 0;
    }

    memset(s0, 0, sizeof s0);
    for (int l = 0; l < L; l++) s0[l] = -(2 - CHAOS_E) + 2 * (2 - CHAOS_E) * u01(splitmix64(7777 + l));
    memcpy(a, s0, sizeof s0);
    fpu_ref(isa, a, m, n, 0, 2000, -1, 0, 0);
    *det = *trials = 0;
    for (int k = 0; k < L; k++)
        for (int r = 0; r < 4; r++) {   /* two faults in the lowest mantissa bit, two in random bits */
            memcpy(b, s0, sizeof s0);
            int bit = r < 2 ? 0 : (int)(splitmix64(k * 4 + r) % 52);
            fpu_ref(isa, b, m, n, 0, 2000, 100 + (long)(splitmix64(k + r * 1000) % 1800), k, bit);
            (*trials)++;
            if (memcmp(a, b, (size_t)SL * 8)) (*det)++;
        }
    free(m);
    return ok;
}

static int test_int(int isa, int *det, int *trials)
{
    int L = isa_lanes[isa], ok = 1;
    size_t n = (size_t)L * 37, steps = 3000;
    uint64_t *m = big_alloc(n * 8);
    for (size_t i = 0; i < n; i++) m[i] = splitmix64(i + 5);
    uint64_t p2 = 1;
    while (p2 * 2 <= n) p2 *= 2;
    uint64_t a[INT_STATE_MAX] __attribute__((aligned(64))), b[INT_STATE_MAX] __attribute__((aligned(64)));
    uint64_t s0[INT_STATE_MAX] = {0};

    for (int t = 0; t < 4; t++) {
        size_t pos = (size_t)L * (t * 11) % n;
        for (int l = 0; l <= L; l++) a[l] = b[l] = splitmix64(t * 7000 + l);
        int_kernel[isa](a, m, n, pos, steps, p2 - 1);
        int_ref(isa, b, m, n, pos, steps, p2 - 1, -1, 0, 0);
        if (memcmp(a, b, (size_t)(L + 1) * 8)) ok = 0;
    }

    for (int l = 0; l <= L; l++) s0[l] = splitmix64(4242 + l);
    memcpy(a, s0, (size_t)(L + 1) * 8);
    int_ref(isa, a, m, n, 0, 2000, p2 - 1, -1, 0, 0);
    *det = *trials = 0;
    for (int k = 0; k < L; k++)
        for (int r = 0; r < 2; r++) {
            memcpy(b, s0, (size_t)(L + 1) * 8);
            int_ref(isa, b, m, n, 0, 2000, p2 - 1, 100 + (long)(splitmix64(k * 3 + r) % 1800), k,
                    (int)(splitmix64(k + r * 77) % 64));
            (*trials)++;
            if (memcmp(a, b, (size_t)(L + 1) * 8)) (*det)++;
        }
    free(m);
    return ok;
}

static int test_pattern(int isa)
{
    size_t nw = 512 * 8;
    uint64_t *fb = big_alloc(nw * 8), *fr = big_alloc(nw * 8), *base = big_alloc(512 * 8);
    for (int i = 0; i < 512; i++) base[i] = splitmix64(i * 3 + 1);
    uint64_t key = 0x0123456789ABCDEFull;
    fill_kernel[isa](fb, nw, base, key);
    pat_fill_ref(fr, nw, base, key);
    int ok = !memcmp(fb, fr, nw * 8) && verify_kernel[isa](fb, nw, base, key) == 0;
    for (int t = 0; t < 64 && ok; t++) {
        size_t pos = (size_t)splitmix64(t) % nw;
        fb[pos] ^= 1ull << (t % 64);
        if (verify_kernel[isa](fb, nw, base, key) == 0) ok = 0;
        fb[pos] ^= 1ull << (t % 64);
    }
    free(fb);
    free(fr);
    free(base);
    return ok;
}

int selftest(int verbose)
{
    int fail = 0;
    for (int isa = 0; isa < ISA_N; isa++) {
        if (!SI.isa_ok[isa]) continue;
        int fdet, ftr, idet, itr;
        int fok = test_fpu(isa, &fdet, &ftr);
        int iok = test_int(isa, &idet, &itr);
        int pok = test_pattern(isa);
        int bad = !fok || !iok || !pok || fdet != ftr || idet != itr;
        if (verbose || bad)
            printf("selftest %-6s: fpu asm==ref %s, faults detected %d/%d | int asm==ref %s, faults detected %d/%d | "
                   "pattern fill/verify %s\n",
                   isa_name[isa], fok ? "OK" : "FAIL", fdet, ftr, iok ? "OK" : "FAIL", idet, itr, pok ? "OK" : "FAIL");
        fail |= bad;
    }
    return fail;
}
