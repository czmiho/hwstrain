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

__thread sigjmp_buf *t_jmp;
__thread int t_sig;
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

void apply_priority(void)
{
    if (g_prio == PRIO_LOW) setpriority(PRIO_PROCESS, (id_t)gettid(), 19);
    else if (g_prio == PRIO_IDLE) {
        struct sched_param sp = { 0 };
        pthread_setschedparam(pthread_self(), SCHED_IDLE, &sp);
    }
}

void *altstack_on(void)
{
    stack_t ss;
    ss.ss_size = 64 * 1024;
    ss.ss_sp = malloc(ss.ss_size);
    ss.ss_flags = 0;
    sigaltstack(&ss, NULL);
    return ss.ss_sp;
}

void altstack_off(void *stack)
{
    t_jmp = NULL;
    stack_t ss;
    memset(&ss, 0, sizeof ss);
    ss.ss_flags = SS_DISABLE;
    sigaltstack(&ss, NULL);
    free(stack);
}

static void *worker_begin(worker_t *w)
{
    w->cur_cpu = atomic_load(&w->want_cpu);
    pin_self(w->cur_cpu);
    apply_priority();
    return altstack_on();
}

static void worker_end(void *altstack) { altstack_off(altstack); }

/* Keep running while the step is active. A worker that was declared hung and
 * abandoned must not continue into the next step if it ever wakes up. */
static inline int keep_running(const worker_t *w)
{
    return !atomic_load_explicit(&g_stop, memory_order_relaxed) &&
           w->gen == atomic_load_explicit(&g_step_gen, memory_order_relaxed);
}

/* Emergency stop, or abandoned by the watchdog: drop unfinished work. */
static inline int aborting(const worker_t *w)
{
    return atomic_load_explicit(&g_abort, memory_order_relaxed) ||
           w->gen != atomic_load_explicit(&g_step_gen, memory_order_relaxed);
}

static inline void progress(worker_t *w) { atomic_fetch_add_explicit(&w->progress, 1, memory_order_relaxed); }

/* Setup is done: wait until all workers are ready and the step clock starts,
 * so that preparation neither eats test time nor distorts the rates. */
static void wait_for_start(worker_t *w)
{
    atomic_store(&w->ready, 1);
    while (!atomic_load(&g_go) && keep_running(w)) {
        struct timespec ts = { 0, 1000000 };
        nanosleep(&ts, NULL);
    }
}

/* Private copy of the input buffer, in pieces to keep the watchdog informed. */
static void copy_master(worker_t *w, void *buf)
{
    size_t total = w->n * 8, piece = 64u << 20;
    for (size_t o = 0; o < total && !aborting(w); o += piece) {
        memcpy((char *)buf + o, (const char *)w->master + o, total - o < piece ? total - o : piece);
        progress(w);
    }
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

/* One work unit in slices: the state carries over, so the result is the same
 * as that of a single call, but the watchdog sees progress in between.
 * Returns 0 if it was aborted (the state is then incomplete). */
static int fpu_wu(worker_t *w, double *st, const double *buf)
{
    size_t L = (size_t)isa_lanes[w->isa], slice = WU_SLICE / L, pos = 0;
    for (size_t left = w->steps; left;) {
        size_t k = left < slice ? left : slice;
        fpu_kernel[w->isa](st, buf, w->n, pos, k);
        pos = (pos + k * L) % w->n;
        left -= k;
        atomic_fetch_add_explicit(&w->bytes, k * L * 8, memory_order_relaxed);
        progress(w);
        if (left && aborting(w)) return 0;
    }
    return 1;
}

void *fpu_worker(void *arg)
{
    worker_t *w = arg;
    void *alt = worker_begin(w);
    int L = isa_lanes[w->isa], SL = fpu_state_len(w->isa);
    const double *init = w->init, *golden = w->golden;
    double *buf = big_alloc(w->n * 8);   /* private copy, first-touched on our CPU (NUMA-local) */
    copy_master(w, buf);
    double st[FPU_STATE_MAX] __attribute__((aligned(64)));
    uint64_t it = 0;
    sigjmp_buf jb;
    wait_for_start(w);

    while (keep_running(w)) {
        maybe_migrate(w);
        t_jmp = &jb;
        if (sigsetjmp(jb, 0)) {
            if (handle_signal(w)) break;
            copy_master(w, buf);   /* the crash may have corrupted the buffer */
            it++;
            continue;
        }
        int s = (int)(it % NSEED), done;
        memcpy(st, init + (size_t)s * SL, (size_t)SL * 8);
        if (inject_now(w, it)) {
            /* fault injection: flip the lowest bit of one constant for this WU */
            size_t p = splitmix64(it) % w->n;
            uint64_t q;
            memcpy(&q, &buf[p], 8);
            q ^= 1;
            memcpy(&buf[p], &q, 8);
            done = fpu_wu(w, st, buf);
            q ^= 1;
            memcpy(&buf[p], &q, 8);
        } else {
            done = fpu_wu(w, st, buf);
        }
        if (!done) break;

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
        it++;
    }
    worker_end(alt);
    free(buf);
    return NULL;
}

/* ---------------------------------------------------------------- int */

static int int_wu(worker_t *w, uint64_t *st, const uint64_t *buf)
{
    size_t L = (size_t)isa_lanes[w->isa], slice = WU_SLICE / L, pos = 0;
    for (size_t left = w->steps; left;) {
        size_t k = left < slice ? left : slice;
        int_kernel[w->isa](st, buf, w->n, pos, k, w->mask);
        pos = (pos + k * L) % w->n;
        left -= k;
        atomic_fetch_add_explicit(&w->bytes, k * L * 8, memory_order_relaxed);
        progress(w);
        if (left && aborting(w)) return 0;
    }
    return 1;
}

void *int_worker(void *arg)
{
    worker_t *w = arg;
    void *alt = worker_begin(w);
    int L = isa_lanes[w->isa], SL = int_state_len(w->isa);
    const uint64_t *init = w->init, *golden = w->golden;
    uint64_t *buf = big_alloc(w->n * 8);
    copy_master(w, buf);
    uint64_t st[INT_STATE_MAX] __attribute__((aligned(64)));
    uint64_t it = 0;
    sigjmp_buf jb;
    wait_for_start(w);

    while (keep_running(w)) {
        maybe_migrate(w);
        t_jmp = &jb;
        if (sigsetjmp(jb, 0)) {
            if (handle_signal(w)) break;
            copy_master(w, buf);
            it++;
            continue;
        }
        int s = (int)(it % NSEED), done;
        memcpy(st, init + (size_t)s * SL, (size_t)SL * 8);
        if (inject_now(w, it)) {
            size_t p = splitmix64(it) % w->n;
            buf[p] ^= 1ull << (it % 64);
            done = int_wu(w, st, buf);
            buf[p] ^= 1ull << (it % 64);
        } else {
            done = int_wu(w, st, buf);
        }
        if (!done) break;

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
        it++;
    }
    worker_end(alt);
    free(buf);
    return NULL;
}

/* ---------------------------------------------------------------- fabric */

static void fab_diagnose(worker_t *w, const volatile uint64_t *d, uint64_t seq, uint64_t key, int prod)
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
    wait_for_start(w);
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
            out->slot[so].cpu = w->cur_cpu;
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
                fab_diagnose(w, d, seq, key, in->slot[si].cpu);
            }
            atomic_store_explicit(&in->slot[si].full, 0, memory_order_release);
            in->tail++;
            atomic_fetch_add_explicit(&w->wu, 1, memory_order_relaxed);
            atomic_fetch_add_explicit(&w->bytes, in->cw * 8, memory_order_relaxed);
            prog = 1;
        }

        if (prog) progress(w);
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
    uint64_t diff = verify((const uint64_t *)d, MEM_BLK_WORDS, base, key);
    atomic_fetch_add_explicit(&w->checked, 1, memory_order_relaxed);
    atomic_fetch_add_explicit(&w->bytes, MEM_BLK_WORDS * 8, memory_order_relaxed);
    progress(w);
    if (!diff) return;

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
 * previous pass can never verify as correct. When the subtest changes or the
 * step ends in the middle of a pass, the blocks written so far are verified. */
void *mem_worker(void *arg)
{
    worker_t *w = arg;
    void *alt = worker_begin(w);
    fill_fn fill = fill_kernel[w->isa];
    verify_fn verify = verify_kernel[w->isa];
    size_t nb = w->mblocks, D = nb / 4 ? nb / 4 : 1;
    uint64_t *buf = big_alloc(nb * MEM_BLK_WORDS * 8);
    volatile uint64_t pass = 0, ninj = 0;
    volatile size_t start = 0;   /* sequential subtests go on where the last pass ended */
    volatile int seg = 0;
    volatile double seg_end = 0;
    sigjmp_buf jb;
    wait_for_start(w);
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
        atomic_store(&w->cur_sub, sub);
        const uint64_t *base = sub == 1 ? g_base_ssn : g_base_rnd;
        size_t P = 1, off = start;
        if (sub == 2) {   /* random block order: i -> (off + i*P) mod nb, P coprime to nb */
            P = (splitmix64(pass ^ ((uint64_t)w->idx << 20)) % nb) | 1;
            while (gcd(P, nb) != 1) P += 2;
            off = splitmix64(pass + 7) % nb;
        }
#define ORD(i) ((off + (size_t)(i) * P) % nb)
        size_t i;
        for (i = 0; i < nb; i++) {
            if ((i & 63) == 0 && (!keep_running(w) || (i && atomic_load(&g_mem_sub) != sub))) break;
            if (sub == 3) {
                int sg = seg;
                double se = seg_end;
                pulse_wait(&sg, &se);
                seg = sg;
                seg_end = se;
            }
            size_t b = ORD(i);
            fill(buf + b * MEM_BLK_WORDS, MEM_BLK_WORDS, base, mem_key(w->idx, pass, b));
            atomic_fetch_add_explicit(&w->bytes, MEM_BLK_WORDS * 8, memory_order_relaxed);
            progress(w);
            if (inject_now(w, ninj++)) buf[b * MEM_BLK_WORDS + 5] ^= 8;
            if (i >= D) mem_check(w, buf, ORD(i - D), pass, base, sub, verify);
        }
        for (size_t j = i > D ? i - D : 0; j < i && !aborting(w); j++) mem_check(w, buf, ORD(j), pass, base, sub, verify);
#undef ORD
        if (sub != 2) start = (off + i) % nb;
        if (i == nb) atomic_fetch_add_explicit(&w->wu, 1, memory_order_relaxed);
        pass++;
    }
    worker_end(alt);
    free(buf);
    return NULL;
}
