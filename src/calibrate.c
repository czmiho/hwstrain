// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Michal Kwolek
//
// Memory bandwidth calibration: how many threads streaming from RAM saturate
// the memory controller? Measured under the same conditions as the split
// "fpu mt ram" step: the remaining threads run the FPU kernel in L2 at the same
// time (an SMT sibling computing next to a memory thread lowers its bandwidth).

#define _GNU_SOURCE
#include "workers.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    _Alignas(64) int idx, cpu, isa;
    size_t n, cn;               /* shared buffer size, private compute buffer size (doubles) */
    const double *buf;
    pthread_t th;
    _Atomic uint64_t steps;     /* kernel steps done while streaming from memory */
} calw_t;

static atomic_int cal_active, cal_quit, cal_ready;

/* Threads with idx < cal_active stream from their own 1/k slice of the shared
 * buffer (no overlap -> no cache hits between threads); the others compute. */
static void *cal_worker(void *a)
{
    calw_t *c = a;
    pin_self(c->cpu);
    apply_priority();
    int L = isa_lanes[c->isa];
    double st[FPU_STATE_MAX] __attribute__((aligned(64)));
    memset(st, 0, sizeof st);
    for (int l = 0; l < L; l++) st[l] = 0.5 + l * 1e-3;
    size_t chunk = (8u << 20) / ((size_t)L * 8), pos = 0, rs = 0, rn = 0, cpos = 0;
    int k_prev = -1;
    double *cbuf = big_alloc(c->cn * 8);
    for (size_t i = 0; i < c->cn; i++) cbuf[i] = 2 - 1.5 * CHAOS_E;
    atomic_fetch_add(&cal_ready, 1);

    void *alt = altstack_on();
    sigjmp_buf jb;
    t_jmp = &jb;
    if (sigsetjmp(jb, 0)) {   /* an unstable CPU may fail already here: report it and give up */
        atomic_fetch_add(&g_err_cpu[c->cpu], 1);
        atomic_fetch_add(&g_err_total, 1);
        log_error("SIG", c->cpu, "SIG  cpu %-3d %s: %s during calibration", c->cpu, isa_name[c->isa], strsignal(t_sig));
        altstack_off(alt);
        return NULL;
    }

    while (!atomic_load(&cal_quit)) {
        int k = atomic_load(&cal_active);
        if (c->idx < k) {
            if (k != k_prev) {
                rn = c->n / (size_t)k / L * L;
                rs = rn * (size_t)c->idx;
                pos = 0;
                k_prev = k;
            }
            fpu_kernel[c->isa](st, c->buf + rs, rn, pos, chunk);
            pos = (pos + chunk * L) % rn;
            atomic_fetch_add(&c->steps, chunk);
        } else if (k > 0) {
            fpu_kernel[c->isa](st, cbuf, c->cn, cpos, 4096);
            cpos = (cpos + 4096 * (size_t)L) % c->cn;
        } else {
            struct timespec ts = { 0, 1000000 };
            nanosleep(&ts, NULL);
        }
    }
    altstack_off(alt);
    free(cbuf);
    return NULL;
}

/* Returns the smallest thread count reaching 95 % of the best bandwidth,
 * 0 if it was interrupted or failed, -1 when the temperature limit was reached. Uses the thread limit and priority of the test. */
int calibrate_mem(int isa)
{
    int L = isa_lanes[isa];
    static int order[MAXCPU];
    int nc = spread_list(order);
    if (opt.threads > 0 && opt.threads < nc) nc = opt.threads;
    g_prio = opt.prio ? opt.prio : PRIO_LOW;
    size_t total = ram_total(M_MT);
    size_t n = total / 8 / L * L;
    double *buf = big_alloc(n * 8);
    if (SI.numa_nodes > 1) interleave_numa(buf, n * 8);   /* use the controllers of all nodes */
    for (size_t i = 0; i < n; i++) buf[i] = 2 - 1.5 * CHAOS_E;
    calw_t *cw = aligned_alloc(64, ((size_t)nc * sizeof(calw_t) + 63) / 64 * 64);
    memset(cw, 0, (size_t)nc * sizeof(calw_t));

    char tb[32];
    fmt_size(total, tb, sizeof tb);
    printf("\nCalibrating memory bandwidth for %s (%s split among memory threads, other threads compute in L2):\n",
           isa_name[isa], tb);
    atomic_store(&cal_active, 0);
    atomic_store(&cal_quit, 0);
    atomic_store(&cal_ready, 0);
    for (int i = 0; i < nc; i++) {
        cw[i].idx = i;
        cw[i].cpu = order[i];
        cw[i].isa = isa;
        cw[i].n = n;
        cw[i].buf = buf;
        cw[i].cn = resolve_ws("l2", M_MT, nc) / 8 / L * L;
        start_thread(&cw[i].th, cal_worker, &cw[i]);
    }
    while (atomic_load(&cal_ready) < nc) {
        struct timespec ts = { 0, 10000000 };
        nanosleep(&ts, NULL);
    }

    calrec_t rec, *cr = &rec;
    memset(cr, 0, sizeof *cr);
    cr->isa = isa;
    static const int cand[] = { 1, 2, 3, 4, 5, 6, 8, 10, 12, 16, 20, 24, 32, 48, 64, 96, 128, 192, 256 };
    for (size_t k = 0; k < sizeof cand / sizeof cand[0]; k++)
        if (cand[k] < nc && cr->n < 63) cr->counts[cr->n++] = cand[k];
    cr->counts[cr->n++] = nc;

    double best = 0;
    int hot = 0;
    uint64_t err0 = atomic_load(&g_err_total);
    for (int k = 0; k < cr->n && !g_sigint && !hot; k++) {
        atomic_store(&cal_active, cr->counts[k]);
        struct timespec warm = { 0, 150000000 }, meas = { 0, 450000000 };
        nanosleep(&warm, NULL);
        uint64_t s0 = 0, s1 = 0;
        for (int i = 0; i < nc; i++) s0 += atomic_load(&cw[i].steps);
        double t0 = now();
        nanosleep(&meas, NULL);
        for (int i = 0; i < nc; i++) s1 += atomic_load(&cw[i].steps);
        cr->bw[k] = (double)(s1 - s0) * L * 8 / (now() - t0) / 1e9;
        if (cr->bw[k] > best) best = cr->bw[k];
        hot = over_temperature(mon_cpu_temp());
        mon_poll_errors();
        if (can_print()) printf("  %3d thread%s %7.1f GB/s\n", cr->counts[k], cr->counts[k] > 1 ? "s" : " ", cr->bw[k]);
        if (atomic_load(&g_err_total) != err0 || (opt.stop_on_error && atomic_load(&g_hw_total))) break;
    }
    atomic_store(&cal_quit, 1);
    int hung = 0;
    struct timespec limit;   /* a kernel call takes milliseconds, so this is generous */
    clock_gettime(CLOCK_REALTIME, &limit);
    limit.tv_sec += 30;
    for (int i = 0; i < nc; i++) {
        if (!pthread_timedjoin_np(cw[i].th, NULL, &limit)) continue;
        pthread_detach(cw[i].th);
        hung = 1;
        atomic_fetch_add(&g_err_cpu[cw[i].cpu], 1);
        atomic_fetch_add(&g_err_total, 1);
        log_error("HANG", cw[i].cpu, "HANG cpu %-3d: stuck during calibration", cw[i].cpu);
    }
    mon_poll_errors();
    if (!hung) {   /* a hung thread may still use its data */
        free(cw);
        free(buf);
    }
    if (hot) return -1;
    if (g_sigint) { printf("  interrupted\n"); return 0; }
    if (atomic_load(&g_err_total) != err0) { printf("  errors detected, calibration discarded\n"); return 0; }
    if (opt.stop_on_error && atomic_load(&g_hw_total)) return 0;

    int nsat = nc;
    for (int k = 0; k < cr->n; k++)
        if (cr->bw[k] >= 0.95 * best) { nsat = cr->counts[k]; break; }
    cr->nsat = nsat;
    if (g_ncal < ISA_N) g_cal[g_ncal++] = rec;
    printf("  -> %d thread%s reach >= 95%% of max %.1f GB/s\n", nsat, nsat > 1 ? "s" : "", best);
    return nsat;
}
