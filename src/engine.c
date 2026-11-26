// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Michal Kwolek
//
// Runs one step of the test plan:
//   1. decide threads and CPUs (spread across L3 domains, pairs for fabric)
//   2. prepare inputs and golden results (scalar C reference, computed twice)
//   3. start the workers, then once per second: sample sensors, update the
//      status line, run the watchdog, rotate cores in single-thread mode
//   4. stop the workers and summarize the result
//
// Also holds the shared run state and the error log.

#define _GNU_SOURCE
#include "workers.h"
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define MAXERR 20000

const char *const test_name[T_N] = { "fpu", "int", "fabric", "mem" };
const char *const mode_name[2] = { "st", "mt" };

options_t opt = { .duration = 1800, .max_temp = 95, .watchdog = 10, .report_dir = ".",
                  .tests = "fpu,int,fabric,mem", .modes = "st,mt", .isas = "all", .wss = "l2,ram" };
sysinfo_t SI;
volatile sig_atomic_t g_sigint;
_Atomic uint64_t g_err_cpu[MAXCPU];
_Atomic uint64_t g_err_total, g_hw_total;
double g_run_t0, g_step_dur;
int g_mem_threads[ISA_N];
errrec_t *g_err;
int g_nerr;
sample_t *g_smp;
int g_nsmp;
calrec_t g_cal[ISA_N];
int g_ncal;

atomic_int g_stop;
atomic_uint g_step_gen;
double g_t0_step;
int g_prio;
atomic_int g_mem_sub;
uint64_t *g_base_rnd, *g_base_ssn;

static pthread_mutex_t g_log_lock = PTHREAD_MUTEX_INITIALIZER;
static int g_printed, g_cur_step = -1, g_tty, g_capsmp;

/* ---------------------------------------------------------------- init, logging */

/* Data patterns for the fabric and memory tests (512 words = 4 KiB). */
static void init_patterns(void)
{
    g_base_rnd = big_alloc(512 * 8);
    g_base_ssn = big_alloc(512 * 8);
    for (int i = 0; i < 512; i++) {
        uint64_t v;
        switch ((i / 64) % 4) {     /* mixed: random, all 0/1 toggling, 0xAA/0x55, walking one */
        case 0: v = splitmix64(i); break;
        case 1: v = (i & 1) ? ~0ull : 0; break;
        case 2: v = (i & 1) ? 0x5555555555555555ull : 0xAAAAAAAAAAAAAAAAull; break;
        default: v = (i & 1) ? ~(1ull << (i % 64)) : (1ull << (i % 64)); break;
        }
        g_base_rnd[i] = v;
        switch ((i / 128) % 4) {    /* SSN: as many data lines as possible toggle between consecutive words */
        case 0: v = (i & 1) ? ~0ull : 0; break;
        case 1: v = (i & 1) ? 0x5555555555555555ull : 0xAAAAAAAAAAAAAAAAull; break;
        case 2: v = (i & 1) ? ~(0x0101010101010101ull << (i % 8)) : (0x0101010101010101ull << (i % 8)); break;
        default: v = (i & 1) ? 0x00FF00FF00FF00FFull : 0xFF00FF00FF00FF00ull; break;
        }
        g_base_ssn[i] = v;
    }
}

void engine_init(void)
{
    g_tty = isatty(1);
    g_err = calloc(MAXERR, sizeof(errrec_t));
    init_patterns();
    workers_init();
}

/* Store an error for the report and print it (at most 30 lines per step). */
void log_error(const char *kind, int cpu, const char *fmt, ...)
{
    char msg[320];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(msg, sizeof msg, fmt, ap);
    va_end(ap);

    pthread_mutex_lock(&g_log_lock);
    double t = now();
    if (g_nerr < MAXERR) {
        errrec_t *e = &g_err[g_nerr++];
        e->t = t - g_run_t0;
        e->step = g_cur_step;
        e->cpu = cpu;
        snprintf(e->kind, sizeof e->kind, "%s", kind);
        snprintf(e->msg, sizeof e->msg, "%s", msg);
    }
    const char *cr = g_tty ? "\r\033[K" : "";   /* overwrite the status line */
    double rel = t - (g_t0_step > 0 ? g_t0_step : g_run_t0);   /* step time, or run time outside a step */
    if (g_printed < 30) printf("%s  !! [%6.1fs] %s\n", cr, rel, msg);
    else if (g_printed == 30) printf("%s  !! further errors in this step are counted but not printed\n", cr);
    g_printed++;
    fflush(stdout);
    pthread_mutex_unlock(&g_log_lock);
}

void hw_error_cb(const char *msg)
{
    atomic_fetch_add(&g_hw_total, 1);
    log_error("HW", -1, "HW   %s", msg);
}

/* ---------------------------------------------------------------- sizes and CPU placement */

/* Total memory used by "ram" working sets. fpu/int keep a master copy next
 * to the per-thread copies, so stay well below the available memory. */
size_t ram_total(int mode)
{
    size_t l3tot = SI.l3 * (size_t)(SI.nl3 ? SI.nl3 : 1);
    size_t tot = mode == M_ST ? 4 * l3tot : 16 * l3tot;
    size_t min = mode == M_ST ? (256u << 20) : (2048u << 20);
    if (tot < min) tot = min;
    if (SI.mem_avail && tot > SI.mem_avail / 4) tot = SI.mem_avail / 4;
    return tot;
}

/* Working set per thread for a preset or explicit size, rounded to 4 KiB. */
size_t resolve_ws(const char *tok, int mode, int nthreads)
{
    size_t v;
    if (!strcmp(tok, "l1")) v = SI.l1d / 2;
    else if (!strcmp(tok, "l2")) v = mode == M_ST ? SI.l2 / 2 : SI.l2 / SI.l2_share / 2;
    else if (!strcmp(tok, "l3")) v = mode == M_ST ? SI.l3 * 3 / 4 : SI.l3 / SI.l3_share * 3 / 4;
    else if (!strcmp(tok, "ram")) v = ram_total(mode) / (size_t)nthreads;
    else v = parse_size(tok, SI.mem_avail);
    v &= ~(size_t)4095;
    return v < 4096 ? 4096 : v;
}

static int by_core(const void *a, const void *b)
{
    int x = *(const int *)a, y = *(const int *)b;
    if (SI.core_of[x] != SI.core_of[y]) return SI.core_of[x] - SI.core_of[y];
    return x - y;
}

/* Producer/consumer pairs for the fabric test: CPU i of L3 domain 2k with CPU i
 * of domain 2k+1, so every transfer crosses the fabric. With a single domain
 * (or a leftover odd one) cores are paired with distant cores of the same one. */
int build_pairs(int physonly, int (*pairs)[2])
{
    static int dl[64][MAXCPU];
    int cnt[64] = {0}, np = 0, nd = SI.ndom < 64 ? SI.ndom : 64;
    const int *list = physonly ? SI.phys : SI.cpus;
    int nl = physonly ? SI.nphys : SI.ncpu;
    for (int k = 0; k < nl; k++) {
        int d = SI.dom_of[list[k]];
        if (d < nd) dl[d][cnt[d]++] = list[k];
    }
    for (int d = 0; d < nd; d++) qsort(dl[d], cnt[d], sizeof(int), by_core);
    int d = 0;
    for (; d + 1 < nd; d += 2) {
        int m = cnt[d] < cnt[d + 1] ? cnt[d] : cnt[d + 1];
        for (int i = 0; i < m; i++) {
            pairs[np][0] = dl[d][i];
            pairs[np][1] = dl[d + 1][i];
            np++;
        }
    }
    if (d < nd) {
        int h = cnt[d] / 2;
        for (int i = 0; i < h; i++) {
            pairs[np][0] = dl[d][i];
            pairs[np][1] = dl[d][h + i];
            np++;
        }
    }
    return np;
}

/* CPU order for multi-threaded steps: physical cores first, round-robin over
 * the L3 domains, then their SMT siblings. Using the first N entries spreads
 * N threads as evenly as possible. */
int spread_list(int *out)
{
    static int P[64][MAXCPU], S[64][MAXCPU], tmp[MAXCPU];
    static char isphys[MAXCPU];
    int cp[64] = {0}, cs[64] = {0}, nd = SI.ndom < 64 ? SI.ndom : 64, n = 0;
    memset(isphys, 0, sizeof isphys);
    for (int k = 0; k < SI.nphys; k++) isphys[SI.phys[k]] = 1;
    memcpy(tmp, SI.cpus, (size_t)SI.ncpu * sizeof(int));
    qsort(tmp, SI.ncpu, sizeof(int), by_core);
    for (int k = 0; k < SI.ncpu; k++) {
        int cpu = tmp[k], d = SI.dom_of[cpu];
        if (d >= nd) continue;
        if (isphys[cpu]) P[d][cp[d]++] = cpu;
        else S[d][cs[d]++] = cpu;
    }
    for (int pass = 0; pass < 2; pass++)
        for (int i = 0;; i++) {
            int any = 0;
            for (int d = 0; d < nd; d++) {
                int c = pass ? cs[d] : cp[d];
                if (i < c) {
                    out[n++] = pass ? S[d][i] : P[d][i];
                    any = 1;
                }
            }
            if (!any) break;
        }
    return n;
}

/* ---------------------------------------------------------------- golden results */

typedef struct {
    int test, isa;
    void *st;
    const void *buf;
    size_t n, steps;
    uint64_t mask;
} gold_job_t;

static void *gold_thread(void *a)
{
    gold_job_t *j = a;
    if (j->test == T_FPU) fpu_ref(j->isa, j->st, j->buf, j->n, 0, j->steps, -1, 0, 0);
    else int_ref(j->isa, j->st, j->buf, j->n, 0, j->steps, j->mask, -1, 0, 0);
    return NULL;
}

typedef struct {
    void *master, *init, *golden;
    size_t n, steps;
    uint64_t mask;
} kdata_t;

/* Input buffer, NSEED start states and their golden final states for a
 * fpu/int step. Every golden result is computed twice in parallel by the C
 * reference; returns -1 if the two runs disagree (the machine is unstable
 * even under this light load). */
static int kern_prepare(int test, int isa, size_t n, kdata_t *k)
{
    int L = isa_lanes[isa];
    int SL = test == T_FPU ? fpu_state_len(isa) : int_state_len(isa);
    k->n = n;
    k->master = big_alloc(n * 8);
    uint64_t *in = calloc((size_t)NSEED * SL, 8);   /* fpu checksums start at 0 */
    k->init = in;
    if (test == T_FPU) {
        double *m = k->master, *x = (double *)in;
        for (size_t i = 0; i < n; i++) m[i] = 2 - 2 * CHAOS_E + CHAOS_E * u01(splitmix64(i ^ 0x5157ull << 40));
        for (int s = 0; s < NSEED; s++)
            for (int l = 0; l < L; l++)
                x[s * SL + l] = -(2 - CHAOS_E) + 2 * (2 - CHAOS_E) * u01(splitmix64(((uint64_t)s << 32) + l + 12345));
        k->steps = WU_LANEFMA / (2ull * L);
        k->mask = 0;
    } else {
        uint64_t *m = k->master;
        for (size_t i = 0; i < n; i++) m[i] = splitmix64(i ^ 0x1A7ull << 44);
        for (int s = 0; s < NSEED; s++)
            for (int l = 0; l <= L; l++) in[s * SL + l] = splitmix64(((uint64_t)s << 40) + l + 999);
        k->steps = WU_INT / L;
        uint64_t p2 = 1;   /* the scalar chain indexes with r & mask: largest power of two <= n */
        while (p2 * 2 <= n) p2 *= 2;
        k->mask = p2 - 1;
    }

    uint64_t *g = malloc((size_t)2 * NSEED * SL * 8);
    pthread_t th[2 * NSEED];
    gold_job_t jobs[2 * NSEED];
    for (int j = 0; j < 2 * NSEED; j++) {
        memcpy(g + (size_t)j * SL, in + (size_t)(j % NSEED) * SL, (size_t)SL * 8);
        jobs[j] = (gold_job_t){ test, isa, g + (size_t)j * SL, k->master, n, k->steps, k->mask };
        pthread_create(&th[j], NULL, gold_thread, &jobs[j]);
    }
    for (int j = 0; j < 2 * NSEED; j++) pthread_join(th[j], NULL);
    k->golden = g;
    return memcmp(g, g + (size_t)NSEED * SL, (size_t)NSEED * SL * 8) ? -1 : 0;
}

static void kdata_free(kdata_t *k)
{
    free(k->master);
    free(k->init);
    free(k->golden);
}

/* ---------------------------------------------------------------- one step */

typedef struct {
    const step_t *s;
    result_t *r;
    int no, total;
    int nw, np, nmem, cyc_n;        /* workers, fabric pairs, memory threads, ST rotation positions */
    size_t ws, ws_cpu;
    double cycle, sub_dur;          /* ST seconds per core; mem subtest duration */
    worker_t *w;
    kdata_t kd, kd2;                /* fpu/int data; kd2 = compute threads of a split step */
    ring_t **rings;
    int pairs[MAXCPU][2];
    int order[MAXCPU];
} step_ctx_t;

static void add_sample(const sample_t *s)
{
    if (g_nsmp >= g_capsmp) {
        g_capsmp = g_capsmp ? g_capsmp * 2 : 4096;
        g_smp = realloc(g_smp, (size_t)g_capsmp * sizeof(sample_t));
    }
    g_smp[g_nsmp++] = *s;
}

/* Threads, working set and (for ST) the rotation period. Returns -1 to skip. */
static int plan_threads(step_ctx_t *c)
{
    const step_t *s = c->s;
    spread_list(c->order);
    if (s->test == T_FABRIC) {
        c->np = build_pairs(s->mode == M_ST, c->pairs);
        if (c->np == 0) return -1;
        c->cyc_n = c->np;
        if (s->mode == M_ST) c->np = 1;
        else if (opt.threads > 0 && (opt.threads + 1) / 2 < c->np) c->np = (opt.threads + 1) / 2;
        c->nw = 2 * c->np;
    } else {
        c->nw = s->mode == M_ST ? 1 : SI.ncpu;
        if (s->mode == M_MT && opt.threads > 0 && opt.threads < c->nw) c->nw = opt.threads;
        c->cyc_n = SI.nphys;
    }

    /* fpu on "ram" in MT mode: the calibrated number of threads streams from
     * memory, all others run the FPU kernel in L2 - CPU and RAM loaded at once */
    int cal = g_mem_threads[s->isa];
    if (s->test == T_FPU && s->mode == M_MT && !strcmp(s->ws, "ram") && cal > 0 && cal < c->nw) c->nmem = cal;

    if (s->test == T_MEM) {
        size_t tot = opt.mem_size ? parse_size(opt.mem_size, SI.mem_avail) : ram_total(M_MT);
        if (SI.mem_avail && tot > SI.mem_avail / 2) tot = SI.mem_avail / 2;
        c->ws = tot / (size_t)c->nw / 4096 * 4096;
        if (c->ws < 16 * 4096) c->ws = 16 * 4096;
    } else {
        c->ws = resolve_ws(s->ws, s->mode, c->nmem ? c->nmem : c->nw);
        if (c->nmem) c->ws_cpu = resolve_ws("l2", M_MT, c->nw);
    }

    /* ST: by default visit every core once per step */
    c->cycle = opt.cycle > 0 ? opt.cycle : g_step_dur / (c->cyc_n > 0 ? c->cyc_n : 1);
    if (c->cycle < 0.5) c->cycle = 0.5;
    c->sub_dur = g_step_dur / 4 < 15 ? g_step_dur / 4 : 15;
    if (c->sub_dur < 1) c->sub_dur = 1;
    return 0;
}

static void print_header(const step_ctx_t *c)
{
    const step_t *s = c->s;
    char wsb[32], tb[32], extra[64] = "";
    fmt_size(c->ws, wsb, sizeof wsb);
    if (s->mode == M_ST && c->cyc_n > 1)
        snprintf(extra, sizeof extra, ", %.1fs per %s%s", c->cycle, s->test == T_FABRIC ? "pair" : "core",
                 c->cycle * c->cyc_n > g_step_dur + 0.5 ? " (NOT all covered!)" : "");
    if (s->test == T_MEM) {
        fmt_size(c->ws * (size_t)c->nw, tb, sizeof tb);
        printf("\n[%2d/%d] mem    mt  %-6s %s/thread (%s total)  %d threads  %.0fs\n", c->no, c->total, isa_name[s->isa],
               wsb, tb, c->nw, g_step_dur);
        printf("       subtests rotate every %.0fs: seq, ssn (bus toggling), random blocks, pulse (on/off load)\n", c->sub_dur);
    } else {
        printf("\n[%2d/%d] %-6s %s  %-6s ws=%-4s(%s/thread)  %d thread%s  %.0fs%s\n", c->no, c->total, test_name[s->test],
               mode_name[s->mode], isa_name[s->isa], s->ws, wsb, c->nw, c->nw > 1 ? "s" : "", g_step_dur, extra);
    }
    if (s->test == T_FABRIC && SI.ndom < 2)
        printf("       note: single L3 domain - testing core-to-core coherence, not a cross-die fabric\n");
    if (c->nmem) {
        char cb[32];
        fmt_size(c->ws_cpu, cb, sizeof cb);
        printf("       split: %d memory thread%s (ws %s each) + %d compute threads (ws=l2, %s each)\n", c->nmem,
               c->nmem > 1 ? "s" : "", wsb, c->nw - c->nmem, cb);
    }
}

/* Allocate and initialize workers. Returns the thread function, or NULL if
 * the golden reference could not be computed reproducibly. */
static void *(*setup_workers(step_ctx_t *c))(void *)
{
    const step_t *s = c->s;
    unsigned gen = atomic_load(&g_step_gen);
    c->w = calloc((size_t)c->nw, sizeof(worker_t));
    for (int i = 0; i < c->nw; i++) {
        c->w[i].idx = i;
        c->w[i].isa = s->isa;
        c->w[i].test = s->test;
        c->w[i].gen = gen;
    }

    if (s->test == T_FPU || s->test == T_INT) {
        double tg = now();
        int L = isa_lanes[s->isa];
        int bad = kern_prepare(s->test, s->isa, c->ws / 8 / L * L, &c->kd);
        if (c->nmem) bad |= kern_prepare(s->test, s->isa, c->ws_cpu / 8 / L * L, &c->kd2);
        printf("       reference computed in %.1fs\n", now() - tg);
        if (bad) {
            atomic_fetch_add(&g_err_total, 1);
            log_error("REF", -1, "REF  the C reference computed two different results for the same input - "
                      "the system is unstable even under light load");
            return NULL;
        }
        for (int i = 0; i < c->nw; i++) {
            worker_t *w = &c->w[i];
            kdata_t *k = (c->nmem && i >= c->nmem) ? &c->kd2 : &c->kd;
            w->is_mem = c->nmem && i < c->nmem;
            w->master = k->master;
            w->init = k->init;
            w->golden = k->golden;
            w->n = k->n;
            w->steps = k->steps;
            w->mask = k->mask;
            w->bytes_per_wu = w->steps * (size_t)L * 8;
            atomic_store(&w->want_cpu, s->mode == M_ST ? SI.phys[0] : c->order[i]);
        }
        return s->test == T_FPU ? fpu_worker : int_worker;
    }

    if (s->test == T_FABRIC) {
        size_t chunk = (c->ws / RING_K) & ~(size_t)4095;
        if (chunk < 4096) chunk = 4096;
        c->rings = calloc((size_t)2 * c->np, sizeof(ring_t *));
        for (int i = 0; i < 2 * c->np; i++) {
            ring_t *r = c->rings[i] = aligned_alloc(64, sizeof(ring_t));
            memset(r, 0, sizeof *r);
            r->cw = chunk / 8;
            r->id = i;
            r->data = big_alloc(chunk * RING_K);
            memset(r->data, 0, chunk * RING_K);
        }
        for (int p = 0; p < c->np; p++) {   /* a -> ring 2p -> b, b -> ring 2p+1 -> a */
            worker_t *a = &c->w[2 * p], *b = &c->w[2 * p + 1];
            a->base = b->base = g_base_rnd;
            a->out = c->rings[2 * p];
            a->in = c->rings[2 * p + 1];
            b->out = c->rings[2 * p + 1];
            b->in = c->rings[2 * p];
            a->peer = b;
            b->peer = a;
            atomic_store(&a->want_cpu, c->pairs[p][0]);
            atomic_store(&b->want_cpu, c->pairs[p][1]);
            a->cur_cpu = c->pairs[p][0];
            b->cur_cpu = c->pairs[p][1];
        }
        return fab_worker;
    }

    for (int i = 0; i < c->nw; i++) {
        c->w[i].mblocks = c->ws / 4096;
        atomic_store(&c->w[i].want_cpu, c->order[i]);
    }
    return mem_worker;
}

/* The watchdog uses the thread's CPU time, not wall time: at low priority on
 * a busy desktop a worker may legitimately get little CPU. A fabric worker is
 * only hung if its peer also had CPU time and still produced nothing. */
static void watchdog(step_ctx_t *c, worker_t *w, double t)
{
    uint64_t p = atomic_load(&w->progress);
    struct timespec ts;
    double ct = clock_gettime(w->cpuclk, &ts) ? 0 : ts.tv_sec + ts.tv_nsec * 1e-9;
    double pct = 0;
    if (w->peer && !clock_gettime(w->peer->cpuclk, &ts)) pct = ts.tv_sec + ts.tv_nsec * 1e-9;
    if (p != w->last_progress) {
        w->last_progress = p;
        w->last_change = t;
        w->cpu_at_change = ct;
        w->peer_cpu_at_change = pct;
    } else if (!w->hung && ct - w->cpu_at_change > opt.watchdog &&
               (!w->peer || pct - w->peer_cpu_at_change > opt.watchdog)) {
        w->hung = 1;
        c->r->hangs++;
        atomic_fetch_add(&g_err_cpu[w->cur_cpu], 1);
        atomic_fetch_add(&g_err_total, 1);
        log_error("HANG", w->cur_cpu, "HANG cpu %-3d: no progress for %.0fs of CPU time (%.0fs wall)", w->cur_cpu,
                  ct - w->cpu_at_change, t - w->last_change);
    }
}

static double rate_of(const step_ctx_t *c, uint64_t wu, uint64_t bytes, double dt)
{
    switch (c->s->test) {
    case T_FPU: return wu * (double)WU_LANEFMA * 2 / dt / 1e9;                            /* GFLOP/s */
    case T_INT: return wu * (double)(c->kd.steps * isa_lanes[c->s->isa] * INT_OPS) / dt / 1e9; /* Gop/s */
    default: return bytes / dt / 1e9;                                                     /* GB/s */
    }
}

static void run_loop(step_ctx_t *c, double t0)
{
    const step_t *s = c->s;
    result_t *r = c->r;
    worker_t *w = c->w;
    int cyc = 0;
    double next_cycle = t0 + c->cycle, last = t0;
    uint64_t last_wu = 0, last_bytes = 0, last_mbytes = 0;
    static int cpus[MAXCPU];
    sample_t smp;
    memset(&smp, 0, sizeof smp);
    mon_sample(&smp, cpus, 0);   /* baseline for the energy counters */

    for (;;) {
        struct timespec ts = { 0, 100 * 1000 * 1000 };
        nanosleep(&ts, NULL);
        double t = now(), el = t - t0;
        if (g_sigint) { r->aborted = 1; break; }
        if (el >= g_step_dur || atomic_load(&g_stop)) break;
        if (s->test == T_MEM) atomic_store(&g_mem_sub, (int)(el / c->sub_dur) % 4);

        if (s->mode == M_ST && t >= next_cycle && c->cyc_n > 1) {   /* move to the next core / pair */
            cyc = (cyc + 1) % c->cyc_n;
            next_cycle += c->cycle;
            if (s->test == T_FABRIC) {
                atomic_store(&w[0].want_cpu, c->pairs[cyc][0]);
                atomic_store(&w[1].want_cpu, c->pairs[cyc][1]);
            } else {
                atomic_store(&w[0].want_cpu, SI.phys[cyc]);
            }
        }
        if (t - last < 1.0) continue;

        /* once per second: counters, watchdog, sensors, status line */
        uint64_t wu = 0, bytes = 0, err = 0, mbytes = 0;
        for (int i = 0; i < c->nw; i++) {
            uint64_t wi = atomic_load(&w[i].wu);
            wu += wi;
            if (w[i].is_mem) mbytes += wi * w[i].bytes_per_wu;
            bytes += atomic_load(&w[i].bytes);
            err += atomic_load(&w[i].errors);
            cpus[i] = w[i].cur_cpu;
            watchdog(c, &w[i], t);
        }
        double dt = t - last;
        double rate = rate_of(c, wu - last_wu, bytes - last_bytes, dt);
        double mrate = (mbytes - last_mbytes) / dt / 1e9;
        last_wu = wu;
        last_bytes = bytes;
        last_mbytes = mbytes;
        last = t;

        memset(&smp, 0, sizeof smp);
        mon_sample(&smp, cpus, c->nw);
        smp.t = t - g_run_t0;
        smp.step = c->no - 1;
        smp.rate = rate;
        smp.mem_rate = c->nmem ? mrate : NAN;
        smp.errors = atomic_load(&g_err_total);
        add_sample(&smp);
        if (!isnan(smp.tcpu) && (isnan(r->tmax) || smp.tcpu > r->tmax)) r->tmax = smp.tcpu;
        if (!isnan(smp.fav)) { r->fsum += smp.fav; r->fcnt++; }
        if (!isnan(smp.pkg_w)) { r->psum += smp.pkg_w; r->pcnt++; }

        char extra[96] = "", pw[24] = "", dimm[24] = "", clk[24] = "";
        if (c->nmem) snprintf(extra, sizeof extra, "mem %.1f GB/s", mrate);
        if (s->test == T_MEM) snprintf(extra, sizeof extra, "[%s]", mem_sub_name[atomic_load(&g_mem_sub)]);
        if (s->mode == M_ST) {
            if (s->test == T_FABRIC) snprintf(extra, sizeof extra, "cpu %d<->%d", w[0].cur_cpu, w[1].cur_cpu);
            else snprintf(extra, sizeof extra, "cpu %d", w[0].cur_cpu);
        }
        if (!isnan(smp.pkg_w)) snprintf(pw, sizeof pw, "%4.0f W  ", smp.pkg_w);
        if (!isnan(smp.tdimm)) snprintf(dimm, sizeof dimm, "DIMM %4.1fC  ", smp.tdimm);
        if (!isnan(smp.fav)) snprintf(clk, sizeof clk, "%5.2f GHz  ", smp.fav / 1000);
        printf("%s  %4.0fs  %8.1f %-7s err %-4llu %s %5.1fC  %s%s%s%s%s", g_tty ? "\r\033[K" : "", el, rate, r->unit,
               (unsigned long long)(err + r->hangs), mon_caps()->tcpu_label, smp.tcpu, dimm, clk, pw, extra,
               g_tty ? "" : "\n");
        fflush(stdout);
        if (!isnan(smp.tcpu) && smp.tcpu >= opt.max_temp) {
            log_error("TEMP", -1, "temperature %.1fC >= limit %.1fC - aborting", smp.tcpu, opt.max_temp);
            r->aborted = 2;
            break;
        }
    }
}

static void finish(step_ctx_t *c, double t0, uint64_t hw0)
{
    result_t *r = c->r;
    double tend = now();
    r->elapsed = tend - t0;
    r->t_end = tend - g_run_t0;
    uint64_t bytes = 0, mbytes = 0;
    for (int i = 0; i < c->nw; i++) {
        r->wu += c->w[i].wu;
        r->errors += c->w[i].errors;
        bytes += c->w[i].bytes;
        if (c->w[i].is_mem) mbytes += c->w[i].wu * c->w[i].bytes_per_wu;
    }
    r->mem_rate = mbytes / r->elapsed / 1e9;
    r->errors += r->hangs;
    r->hw_errors = atomic_load(&g_hw_total) - hw0;
    r->rate = rate_of(c, r->wu, bytes, r->elapsed);

    const char *res = r->errors || r->hw_errors ? "FAIL" : r->aborted ? "ABORTED" : "PASS";
    const char *what = c->s->test == T_FABRIC ? "chunks verified" : c->s->test == T_MEM ? "passes" : "work units";
    printf("%s  => %s  %.1f %s avg, %llu %s, %llu error(s)", g_tty ? "\r\033[K" : "", res, r->rate, r->unit,
           (unsigned long long)r->wu, what, (unsigned long long)r->errors);
    if (r->hw_errors) printf(", %llu HW error event(s)", (unsigned long long)r->hw_errors);
    printf("\n");
    if (c->nmem) printf("     memory threads: %.1f GB/s avg\n", r->mem_rate);
}

/* Free step memory - unless a worker hung: it may still touch its data. */
static void cleanup(step_ctx_t *c)
{
    for (int i = 0; i < c->nw; i++)
        if (c->w[i].hung) return;
    free(c->w);
    kdata_free(&c->kd);
    kdata_free(&c->kd2);
    if (c->rings) {
        for (int i = 0; i < 2 * c->np; i++) {
            free(c->rings[i]->data);
            free(c->rings[i]);
        }
        free(c->rings);
    }
}

void run_step(int no, int total, const step_t *s, result_t *r)
{
    step_ctx_t *c = calloc(1, sizeof *c);
    c->s = s;
    c->r = r;
    c->no = no;
    c->total = total;
    memset(r, 0, sizeof *r);
    r->s = *s;
    r->tmax = NAN;
    r->unit = s->test == T_FPU ? "GFLOP/s" : s->test == T_INT ? "Gop/s" : "GB/s";
    g_printed = 0;
    g_cur_step = no - 1;
    atomic_store(&g_stop, 0);
    atomic_store(&g_mem_sub, 0);
    g_prio = opt.prio ? opt.prio : (s->mode == M_MT ? PRIO_LOW : PRIO_NORMAL);

    if (plan_threads(c)) {
        printf("\n[%2d/%d] %s: not enough CPUs, skipped\n", no, total, test_name[s->test]);
        r->aborted = -1;
        free(c);
        g_cur_step = -1;
        return;
    }
    r->nthreads = c->nw;
    r->nmem = c->nmem;
    r->ws_bytes = c->ws;
    print_header(c);

    double t0 = now();
    g_t0_step = t0;
    r->t_start = t0 - g_run_t0;
    uint64_t hw0 = atomic_load(&g_hw_total);
    void *(*fn)(void *) = setup_workers(c);
    if (fn) {
        for (int i = 0; i < c->nw; i++) {
            c->w[i].last_change = t0;
            pthread_create(&c->w[i].th, NULL, fn, &c->w[i]);
            pthread_getcpuclockid(c->w[i].th, &c->w[i].cpuclk);
        }
        run_loop(c, t0);
        atomic_store(&g_stop, 1);
        for (int i = 0; i < c->nw; i++) {
            if (c->w[i].hung) pthread_detach(c->w[i].th);   /* never wait for a hung thread */
            else pthread_join(c->w[i].th, NULL);
        }
    } else {
        r->errors = 1;
    }
    atomic_fetch_add(&g_step_gen, 1);   /* abandoned workers stop if they ever resume */
    finish(c, t0, hw0);
    cleanup(c);
    free(c);
    g_cur_step = -1;
}
