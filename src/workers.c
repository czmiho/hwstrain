// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Michal Kwolek
//
// Worker threads of the four tests. A worker pins itself to its CPU, lowers
// its priority if requested, then loops until the step ends:
//
//   fpu / int  run one work unit (WU) on a private copy of the input buffer and
//              compare the final state bit-exactly with the golden result
//   fabric     producer/consumer pair on different L3 domains exchanging
//              verified chunks through two rings
//   mem        fill 4 KiB blocks with patterns and verify each one after a lag
//              (so it has left the caches), rotating through four subtests
//
// A crash inside a kernel (SIGSEGV/SIGBUS/SIGILL/SIGFPE) is caught with
// sigsetjmp/siglongjmp, counted as an error of that CPU and the loop goes on.

#define _GNU_SOURCE
#include "workers.h"
#include <fcntl.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <unistd.h>

const char *const mem_sub_name[4] = { "seq", "ssn", "random", "pulse" };

/* ---------------------------------------------------------------- common */

static __thread sigjmp_buf *t_jmp;   /* recovery point of the current worker, NULL outside */
static __thread int t_sig;
static __thread void *t_addr;

static void fault_handler(int sig, siginfo_t *info, void *uc)
{
    (void)uc;
    if (!t_jmp) {                    /* not inside a worker: crash normally */
        signal(sig, SIG_DFL);
        raise(sig);
        return;
    }
    t_sig = sig;
    t_addr = info ? info->si_addr : NULL;
    siglongjmp(*t_jmp, 1);
}

/* SA_NODEFER: the signal stays unblocked after the longjmp, so sigsetjmp does
 * not need to save the signal mask (cheap enough to call once per WU).
 * SA_ONSTACK: survive a corrupted stack pointer. */
void install_fault_handlers(void)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_sigaction = fault_handler;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGILL, &sa, NULL);
    sigaction(SIGFPE, &sa, NULL);
    sigaction(SIGSEGV, &sa, NULL);
    sigaction(SIGBUS, &sa, NULL);
}

static void *worker_begin(worker_t *w)
{
    w->cur_cpu = atomic_load(&w->want_cpu);
    pin_self(w->cur_cpu);
    if (g_prio == PRIO_LOW) setpriority(PRIO_PROCESS, (id_t)gettid(), 19);
    else if (g_prio == PRIO_IDLE) {
        struct sched_param sp = { 0 };
        pthread_setschedparam(pthread_self(), SCHED_IDLE, &sp);
    }
    stack_t ss;
    ss.ss_size = 64 * 1024;
    ss.ss_sp = malloc(ss.ss_size);
    ss.ss_flags = 0;
    sigaltstack(&ss, NULL);
    return ss.ss_sp;
}

static void worker_end(void *altstack)
{
    t_jmp = NULL;
    stack_t ss;
    memset(&ss, 0, sizeof ss);
    ss.ss_flags = SS_DISABLE;
    sigaltstack(&ss, NULL);
    free(altstack);
}

/* Keep running while the step is active. A worker that was declared hung and
 * abandoned must not continue into the next step if it ever wakes up. */
static inline int keep_running(const worker_t *w)
{
    return !atomic_load_explicit(&g_stop, memory_order_relaxed) &&
           w->gen == atomic_load_explicit(&g_step_gen, memory_order_relaxed);
}

static void maybe_migrate(worker_t *w)
{
    int want = atomic_load_explicit(&w->want_cpu, memory_order_relaxed);
    if (want != w->cur_cpu) {
        pin_self(want);
        w->cur_cpu = want;
    }
}

static void count_error(worker_t *w)
{
    atomic_fetch_add(&w->errors, 1);
    atomic_fetch_add(&g_err_cpu[w->cur_cpu], 1);
    atomic_fetch_add(&g_err_total, 1);
    if (opt.stop_on_error) atomic_store(&g_stop, 1);
}

/* Called after a caught signal; returns 1 if the worker should give up. */
static int handle_signal(worker_t *w)
{
    count_error(w);
    log_error("SIG", w->cur_cpu, "SIG  cpu %-3d core %-3d %s %s: %s at %p - crash inside the test kernel", w->cur_cpu,
              SI.core_of[w->cur_cpu], test_name[w->test], isa_name[w->isa], strsignal(t_sig), t_addr);
    return ++w->nsig >= 100;
}

static int inject_now(const worker_t *w, uint64_t count)
{
    return opt.inject && w->idx == 0 && count % (uint64_t)opt.inject == (uint64_t)opt.inject - 1;
}

/* ---------------------------------------------------------------- fpu */

void *fpu_worker(void *arg)
{
    worker_t *w = arg;
    void *alt = worker_begin(w);
    int L = isa_lanes[w->isa], SL = fpu_state_len(w->isa);
    fpu_fn k = fpu_kernel[w->isa];
    const double *init = w->init, *golden = w->golden;
    double *buf = big_alloc(w->n * 8);   /* private copy, first-touched on our CPU (NUMA-local) */
    memcpy(buf, w->master, w->n * 8);
    double st[FPU_STATE_MAX] __attribute__((aligned(64)));
    uint64_t it = 0;
    sigjmp_buf jb;

    while (keep_running(w)) {
        maybe_migrate(w);
        t_jmp = &jb;
        if (sigsetjmp(jb, 0)) {
            if (handle_signal(w)) break;
            memcpy(buf, w->master, w->n * 8);   /* the crash may have corrupted the buffer */
            it++;
            continue;
        }
        int s = (int)(it % NSEED);
        memcpy(st, init + (size_t)s * SL, (size_t)SL * 8);
        if (inject_now(w, it)) {
            /* fault injection: flip the lowest bit of one constant for this WU */
            size_t p = splitmix64(it) % w->n;
            uint64_t q;
            memcpy(&q, &buf[p], 8);
            q ^= 1;
            memcpy(&buf[p], &q, 8);
            k(st, buf, w->n, 0, w->steps);
            q ^= 1;
            memcpy(&buf[p], &q, 8);
        } else {
            k(st, buf, w->n, 0, w->steps);
        }

        const double *g = golden + (size_t)s * SL;
        int bad = 0, bad_acc = 0, first = -1;
        for (int l = 0; l < SL; l++)
            if (memcmp(&st[l], &g[l], 8)) {
                if (l < L) bad++; else bad_acc++;
                if (first < 0) first = l;
            }
        if (bad || bad_acc) {
            uint64_t e, a;
            memcpy(&e, &g[first], 8);
            memcpy(&a, &st[first], 8);
            count_error(w);
            log_error("FPU", w->cur_cpu,
                      "FPU  cpu %-3d core %-3d %s seed %d: %d/%d lanes + %d/%d checksums wrong, %s %d expected %016llx got %016llx",
                      w->cur_cpu, SI.core_of[w->cur_cpu], isa_name[w->isa], s, bad, L, bad_acc, SL - L,
                      first < L ? "lane" : "checksum", first < L ? first : first - L, (unsigned long long)e,
                      (unsigned long long)a);
        }
        atomic_fetch_add_explicit(&w->wu, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&w->progress, 1, memory_order_relaxed);
        it++;
    }
    worker_end(alt);
    free(buf);
    return NULL;
}

/* ---------------------------------------------------------------- int */

void *int_worker(void *arg)
{
    worker_t *w = arg;
    void *alt = worker_begin(w);
    int L = isa_lanes[w->isa], SL = int_state_len(w->isa);
    int_fn k = int_kernel[w->isa];
    const uint64_t *init = w->init, *golden = w->golden;
    uint64_t *buf = big_alloc(w->n * 8);
    memcpy(buf, w->master, w->n * 8);
    uint64_t st[INT_STATE_MAX] __attribute__((aligned(64)));
    uint64_t it = 0;
    sigjmp_buf jb;

    while (keep_running(w)) {
        maybe_migrate(w);
        t_jmp = &jb;
        if (sigsetjmp(jb, 0)) {
            if (handle_signal(w)) break;
            memcpy(buf, w->master, w->n * 8);
            it++;
            continue;
        }
        int s = (int)(it % NSEED);
        memcpy(st, init + (size_t)s * SL, (size_t)SL * 8);
        if (inject_now(w, it)) {
            size_t p = splitmix64(it) % w->n;
            buf[p] ^= 1ull << (it % 64);
            k(st, buf, w->n, 0, w->steps, w->mask);
            buf[p] ^= 1ull << (it % 64);
        } else {
            k(st, buf, w->n, 0, w->steps, w->mask);
        }

        const uint64_t *g = golden + (size_t)s * SL;
        int bad = 0, first = -1;
        for (int l = 0; l <= L; l++)   /* L lanes + the scalar chain */
            if (st[l] != g[l]) { bad++; if (first < 0) first = l; }
        if (bad) {
            count_error(w);
            log_error("INT", w->cur_cpu,
                      "INT  cpu %-3d core %-3d %s seed %d: %d/%d values wrong, %s %d expected %016llx got %016llx",
                      w->cur_cpu, SI.core_of[w->cur_cpu], isa_name[w->isa], s, bad, L + 1,
                      first < L ? "lane" : "scalar chain", first < L ? first : 0, (unsigned long long)g[first],
                      (unsigned long long)st[first]);
        }
        atomic_fetch_add_explicit(&w->wu, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&w->progress, 1, memory_order_relaxed);
        it++;
    }
    worker_end(alt);
    free(buf);
    return NULL;
}

/* ---------------------------------------------------------------- fabric */

static void fab_diagnose(worker_t *w, const volatile uint64_t *d, uint64_t seq, uint64_t key)
{
    size_t bad = 0, first = 0;
    uint64_t fe = 0, fg = 0, mask = 0;
    for (size_t i = 0; i < w->in->cw; i++) {
        uint64_t e = w->base[i & 511] ^ key ^ i, g = d[i];
        if (e != g) {
            if (!bad) { first = i; fe = e; fg = g; }
            bad++;
            mask |= e ^ g;
        }
    }
    int prod = w->peer->cur_cpu;
    if (!bad)   /* verify saw a difference that a second read does not: a transient read error */
        log_error("FAB", w->cur_cpu,
                  "FAB  cpu %-3d (L3 dom %d) <- cpu %-3d (L3 dom %d) %s chunk %llu: mismatch NOT reproducible on re-read (transient read error)",
                  w->cur_cpu, SI.dom_of[w->cur_cpu], prod, SI.dom_of[prod], isa_name[w->isa], (unsigned long long)seq);
    else
        log_error("FAB", w->cur_cpu,
                  "FAB  cpu %-3d (L3 dom %d) <- cpu %-3d (L3 dom %d) %s chunk %llu: %zu/%zu words wrong, first +%zu exp %016llx got %016llx, bitmask %016llx",
                  w->cur_cpu, SI.dom_of[w->cur_cpu], prod, SI.dom_of[prod], isa_name[w->isa], (unsigned long long)seq,
                  bad, w->in->cw, first * 8, (unsigned long long)fe, (unsigned long long)fg, (unsigned long long)mask);
}

/* Each thread produces into `out` (read by its peer) and consumes from `in`
 * (written by its peer). Both steps are non-blocking, so the pair can never
 * deadlock. The release store of the slot flag publishes the chunk data. */
void *fab_worker(void *arg)
{
    worker_t *w = arg;
    void *alt = worker_begin(w);
    fill_fn fill = fill_kernel[w->isa];
    verify_fn verify = verify_kernel[w->isa];
    ring_t *out = w->out, *in = w->in;
    volatile uint64_t nprod = 0;
    sigjmp_buf jb;
    t_jmp = &jb;
    if (sigsetjmp(jb, 0) && handle_signal(w)) {
        worker_end(alt);
        return NULL;
    }

    while (keep_running(w)) {
        maybe_migrate(w);
        int prog = 0;

        unsigned so = (unsigned)(out->head % RING_K);
        if (!atomic_load_explicit(&out->slot[so].full, memory_order_acquire)) {
            uint64_t *d = out->data + (size_t)so * out->cw;
            fill(d, out->cw, w->base, fab_key(out->id, out->head));
            if (inject_now(w, nprod++)) d[17] ^= 1;
            out->slot[so].seq = out->head;
            atomic_store_explicit(&out->slot[so].full, 1, memory_order_release);
            out->head++;
            prog = 1;
        }

        unsigned si = (unsigned)(in->tail % RING_K);
        if (atomic_load_explicit(&in->slot[si].full, memory_order_acquire)) {
            uint64_t *d = in->data + (size_t)si * in->cw;
            uint64_t seq = in->slot[si].seq;
            if (seq != in->tail) {
                count_error(w);
                log_error("FAB", w->cur_cpu, "FAB  cpu %-3d: sequence error, expected chunk %llu got %llu", w->cur_cpu,
                          (unsigned long long)in->tail, (unsigned long long)seq);
            }
            uint64_t key = fab_key(in->id, seq);
            if (verify(d, in->cw, w->base, key)) {
                count_error(w);
                fab_diagnose(w, d, seq, key);
            }
            atomic_store_explicit(&in->slot[si].full, 0, memory_order_release);
            in->tail++;
            atomic_fetch_add_explicit(&w->wu, 1, memory_order_relaxed);
            atomic_fetch_add_explicit(&w->bytes, in->cw * 8, memory_order_relaxed);
            prog = 1;
        }

        if (prog) atomic_fetch_add_explicit(&w->progress, 1, memory_order_relaxed);
        else __builtin_ia32_pause();
    }
    worker_end(alt);
    return NULL;
}

/* ---------------------------------------------------------------- mem */

static int pagemap_fd = -1;

void workers_init(void)
{
    install_fault_handlers();
    pagemap_fd = open("/proc/self/pagemap", O_RDONLY);
}

/* Physical address of a virtual one; needs root (without it the PFN reads as 0). */
static uint64_t virt2phys(const void *p)
{
    if (pagemap_fd < 0) return 0;
    uint64_t e;
    long ps = sysconf(_SC_PAGESIZE);
    if (pread(pagemap_fd, &e, 8, (off_t)((uintptr_t)p / ps * 8)) != 8) return 0;
    uint64_t pfn = e & ((1ull << 55) - 1);
    if (!(e >> 63) || !pfn) return 0;
    return pfn * ps + (uintptr_t)p % ps;
}

static inline uint64_t mem_key(int thr, uint64_t pass, size_t blk)
{
    return splitmix64(((uint64_t)thr << 52) ^ (pass << 26) ^ blk ^ 0x6D656D);
}

static void mem_check(worker_t *w, uint64_t *buf, size_t b, uint64_t pass, const uint64_t *base, int sub,
                      verify_fn verify)
{
    uint64_t key = mem_key(w->idx, pass, b);
    volatile uint64_t *d = buf + b * MEM_BLK_WORDS;
    if (!verify((const uint64_t *)d, MEM_BLK_WORDS, base, key)) return;

    count_error(w);
    size_t bad = 0, first = 0;
    uint64_t fe = 0, fg = 0, mask = 0;
    for (size_t i = 0; i < MEM_BLK_WORDS; i++) {
        uint64_t e = base[i & 511] ^ key ^ i, g = d[i];
        if (e != g) {
            if (!bad) { first = i; fe = e; fg = g; }
            bad++;
            mask |= e ^ g;
        }
    }
    /* the same address failing again points to a bad cell rather than instability */
    void *addr = (void *)(d + first);
    int repeat = 0;
    int nr = w->nrepeat < 16 ? w->nrepeat : 16;
    for (int i = 0; i < nr; i++) if (w->repeat_addr[i] == addr) repeat = 1;
    if (!repeat) w->repeat_addr[w->nrepeat++ % 16] = addr;

    uint64_t pa = virt2phys(addr);
    char pas[48] = "";
    if (pa) snprintf(pas, sizeof pas, ", phys 0x%llx", (unsigned long long)pa);
    if (!bad)
        log_error("MEM", w->cur_cpu, "MEM  cpu %-3d %s %s pass %llu: mismatch NOT reproducible on re-read (transient read error)",
                  w->cur_cpu, isa_name[w->isa], mem_sub_name[sub], (unsigned long long)pass);
    else
        log_error("MEM", w->cur_cpu,
                  "MEM  cpu %-3d %s %s pass %llu: %zu/%d words wrong, first exp %016llx got %016llx, bitmask %016llx%s%s",
                  w->cur_cpu, isa_name[w->isa], mem_sub_name[sub], (unsigned long long)pass, bad, MEM_BLK_WORDS,
                  (unsigned long long)fe, (unsigned long long)fg, (unsigned long long)mask, pas,
                  repeat ? " - SAME ADDRESS AGAIN: possibly a bad memory cell, run memtest86" : "");
}

static size_t gcd(size_t a, size_t b)
{
    while (b) { size_t t = a % b; a = b; b = t; }
    return a;
}

/* "pulse" subtest: all threads follow the same pseudo-random schedule of
 * load / idle segments (5-500 ms) derived from the step start time, which
 * causes current steps on the memory controller supply and memory power-state
 * changes. Odd segments are idle. */
static void pulse_wait(int *seg, double *seg_end)
{
    double t = now() - g_t0_step;
    while (t >= *seg_end) {
        (*seg)++;
        *seg_end += 0.005 + 0.495 * u01(splitmix64((uint64_t)*seg + 1234));
    }
    if (*seg % 2) {
        double d = *seg_end - t;
        struct timespec ts = { (time_t)d, (long)((d - (time_t)d) * 1e9) };
        nanosleep(&ts, NULL);
    }
}

/* One pass writes every block of the buffer and verifies each block D blocks
 * later, so verification reads come from DRAM while writes are still going on
 * (mixed read/write traffic). Every pass uses new keys, so stale data from a
 * previous pass can never verify as correct. */
void *mem_worker(void *arg)
{
    worker_t *w = arg;
    void *alt = worker_begin(w);
    fill_fn fill = fill_kernel[w->isa];
    verify_fn verify = verify_kernel[w->isa];
    size_t nb = w->mblocks, D = nb / 4 ? nb / 4 : 1;
    uint64_t *buf = big_alloc(nb * MEM_BLK_WORDS * 8);
    memset(buf, 0, nb * MEM_BLK_WORDS * 8);
    volatile uint64_t pass = 0, ninj = 0;
    volatile int seg = 0;
    volatile double seg_end = 0;
    sigjmp_buf jb;
    t_jmp = &jb;
    if (sigsetjmp(jb, 0)) {
        if (handle_signal(w)) {
            worker_end(alt);
            free(buf);
            return NULL;
        }
        pass++;   /* restart with fresh keys */
    }

    while (keep_running(w)) {
        int sub = atomic_load(&g_mem_sub);
        const uint64_t *base = sub == 1 ? g_base_ssn : g_base_rnd;
        size_t P = 1, off = 0;
        if (sub == 2) {   /* random block order: i -> (off + i*P) mod nb, P coprime to nb */
            P = (splitmix64(pass ^ ((uint64_t)w->idx << 20)) % nb) | 1;
            while (gcd(P, nb) != 1) P += 2;
            off = splitmix64(pass + 7) % nb;
        }
#define ORD(i) (sub == 2 ? (off + (size_t)(i) * P) % nb : (size_t)(i))
        size_t i;
        for (i = 0; i < nb; i++) {
            if ((i & 63) == 0) {
                if (!keep_running(w)) break;
                atomic_fetch_add_explicit(&w->progress, 1, memory_order_relaxed);
            }
            if (sub == 3) {
                int sg = seg;
                double se = seg_end;
                pulse_wait(&sg, &se);
                seg = sg;
                seg_end = se;
            }
            size_t b = ORD(i);
            fill(buf + b * MEM_BLK_WORDS, MEM_BLK_WORDS, base, mem_key(w->idx, pass, b));
            if (inject_now(w, ninj++)) buf[b * MEM_BLK_WORDS + 5] ^= 8;
            if (i >= D) mem_check(w, buf, ORD(i - D), pass, base, sub, verify);
        }
        if (i < nb) break;   /* step ended mid-pass */
        for (size_t j = nb - D; j < nb; j++) mem_check(w, buf, ORD(j), pass, base, sub, verify);
#undef ORD
        atomic_fetch_add_explicit(&w->wu, 1, memory_order_relaxed);
        atomic_fetch_add_explicit(&w->bytes, nb * MEM_BLK_WORDS * 8 * 2, memory_order_relaxed);
        pass++;
    }
    worker_end(alt);
    free(buf);
    return NULL;
}
