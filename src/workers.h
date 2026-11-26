// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Michal Kwolek
//
// Worker threads (internal interface between engine.c and workers.c).

#ifndef WORKERS_H
#define WORKERS_H

#include "engine.h"
#include <pthread.h>
#include <time.h>

#define NSEED 4                   /* distinct start states per kernel; golden result for each */
#define WU_LANEFMA (1ull << 29)   /* fpu work unit: lane-FMAs (~10 ms .. 1 s) */
#define WU_INT (1ull << 27)       /* int work unit: lane-steps */
#define INT_OPS 6                 /* vector integer ops per int lane-step (for Gop/s) */
#define RING_K 16                 /* chunks in flight per fabric ring */
#define MEM_BLK_WORDS 512         /* memory test block = 4 KiB */

/* Single-producer / single-consumer ring for the fabric test. Each slot flag
 * sits on its own cache line; head and tail are private to one thread each. */
typedef struct ring {
    struct { _Alignas(64) atomic_int full; uint64_t seq; } slot[RING_K];
    uint64_t *data;
    size_t cw;                    /* words per chunk */
    int id;
    _Alignas(64) uint64_t head;   /* producer only */
    _Alignas(64) uint64_t tail;   /* consumer only */
} ring_t;

typedef struct worker {
    _Alignas(64) atomic_int want_cpu;  /* main thread moves ST workers between cores */
    int cur_cpu, idx, isa, test;
    unsigned gen;                 /* step generation the worker belongs to */
    pthread_t th;

    /* fpu / int: input buffer, start states and golden results (shared, read-only) */
    const void *master, *init, *golden;
    size_t n, steps;
    uint64_t mask;
    int is_mem;                   /* memory thread of a split fpu/ram step */
    size_t bytes_per_wu;

    /* fabric */
    ring_t *out, *in;
    const uint64_t *base;
    struct worker *peer;

    /* mem */
    size_t mblocks;
    void *repeat_addr[16];        /* recent failing addresses (bad-cell detection) */
    int nrepeat;

    int nsig;                     /* signals caught so far */

    /* counters, updated by the worker, read by the main thread */
    _Alignas(64) _Atomic uint64_t wu, errors, progress, bytes;

    /* watchdog state, main thread only */
    clockid_t cpuclk;
    uint64_t last_progress;
    double last_change, cpu_at_change, peer_cpu_at_change;
    int hung;
} worker_t;

/* per-step state shared with the workers (engine.c) */
extern atomic_int g_stop;
extern atomic_uint g_step_gen;
extern double g_t0_step;
extern int g_prio;
extern atomic_int g_mem_sub;      /* active memory subtest */
extern uint64_t *g_base_rnd, *g_base_ssn;
extern const char *const mem_sub_name[4];

void workers_init(void);            /* signal handlers, /proc/self/pagemap */
void install_fault_handlers(void);
void *fpu_worker(void *arg);
void *int_worker(void *arg);
void *fab_worker(void *arg);
void *mem_worker(void *arg);

static inline uint64_t fab_key(int ring, uint64_t seq) { return splitmix64(((uint64_t)ring << 48) ^ seq); }

#endif
