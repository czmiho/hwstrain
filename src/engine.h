// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Michal Kwolek
//
// Test engine: options, test plan steps, results and the shared run state.

#ifndef ENGINE_H
#define ENGINE_H

#include "monitor.h"
#include <signal.h>
#include <stdatomic.h>

#define PROG_NAME "hwstrain"
#define PROG_VERSION "0.2"

enum { T_FPU, T_INT, T_FABRIC, T_MEM, T_N };
enum { M_ST, M_MT };
enum { PRIO_AUTO, PRIO_NORMAL, PRIO_LOW, PRIO_IDLE };

/* result_t.aborted: skipped (not enough CPUs), Ctrl+C, temperature limit,
 * step too short to verify any data */
enum { AB_SKIPPED = -1, AB_NONE, AB_SIGNAL, AB_TEMP, AB_NOTHING };

extern const char *const test_name[T_N];
extern const char *const mode_name[2];

/* One step of the plan: a test, a thread mode, an ISA and a working set. */
typedef struct {
    int test, mode, isa;
    char ws[32];                        /* "l1", "l2", "l3", "ram" or a size; "-" for mem */
} step_t;

typedef struct {
    step_t s;
    size_t ws_bytes;                    /* working set per (memory) thread */
    int nthreads, nmem;                 /* nmem: memory threads in a split fpu/ram step */
    double t_start, t_end, elapsed;     /* t_* relative to the start of the run */
    double rate, mem_rate;
    const char *unit;
    double tmax, fsum, psum;            /* max temperature; sums for clock / power averages */
    int fcnt, pcnt;
    int aborted;                        /* AB_* */
    uint64_t wu, errors, hangs, hw_errors;
} result_t;

typedef struct {
    double t;                           /* seconds since the start of the run */
    int step, cpu;                      /* -1 = not applicable */
    char kind[8];                       /* FPU, INT, FAB, MEM, SIG, HANG, HW, TEMP, REF */
    char msg[320];
} errrec_t;

/* memory bandwidth vs. number of memory threads, for one ISA */
typedef struct {
    int isa, n, nsat;
    int counts[64];
    double bw[64];
} calrec_t;

typedef struct {
    double duration, step_duration, cycle, max_temp, watchdog;
    int threads, stop_on_error, prio, no_calibrate, mem_threads, no_report;
    long inject;
    const char *csv, *html, *json, *report_dir, *note, *mem_size;
    char tests[64], modes[64], isas[64], wss[128];
} options_t;

/* ---- shared run state (engine.c) ---- */
extern options_t opt;
extern sysinfo_t SI;
extern volatile sig_atomic_t g_sigint;
extern _Atomic uint64_t g_err_cpu[MAXCPU];
extern _Atomic uint64_t g_err_total, g_hw_total;
extern double g_run_t0;
extern double g_step_dur;
extern int g_mem_threads[ISA_N];        /* calibrated memory threads per ISA, 0 = all */
extern errrec_t *g_err;
extern int g_nerr;
extern sample_t *g_smp;
extern int g_nsmp;
extern calrec_t g_cal[ISA_N];
extern int g_ncal;

void engine_init(void);
void log_error(const char *kind, int cpu, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
void hw_error_cb(const char *msg);
const char *step_result(const result_t *r);   /* "PASS", "FAIL", ... */
int can_print(void);                         /* stdout accepts data without blocking */
int over_temperature(double tcpu);            /* logs and returns 1 at the --max-temp limit */
/* Can the step run now? 0 = yes, STEP_NO_CPUS, or STEP_NO_RAM with a message in `why`. */
enum { STEP_OK, STEP_NO_CPUS, STEP_NO_RAM };
int step_check(const step_t *s, char *why, size_t n);
void run_step(int no, int total, const step_t *s, result_t *r);

size_t ram_total(int mode);
size_t resolve_ws(const char *tok, int mode, int nthreads);
int spread_list(int *out);
int build_pairs(int physonly, int (*pairs)[2]);

int calibrate_mem(int isa);             /* calibrate.c; 0 = stopped early, -1 = temperature limit */
int selftest(int verbose);              /* selftest.c */

#endif
