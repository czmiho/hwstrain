// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Michal Kwolek
//
// Hardware monitoring: temperatures, effective clocks, power and hardware
// error reports (machine checks, EDAC). Every source is optional; missing
// values are NAN and never stop a test.

#ifndef MONITOR_H
#define MONITOR_H

#include "sysinfo.h"

/* One sample of the time series (taken once per second during a step). */
typedef struct {
    double t;                    /* seconds since the start of the run */
    int step;                    /* plan step index, -1 outside of a step */
    double tcpu, tccd, tdimm;    /* °C: package (Tctl / Package), max CCD/core, max DIMM */
    double fav, fmax;            /* MHz, average / max over the CPUs loaded by the test */
    double pkg_w, core_w;        /* W: package (RAPL), sum of cores (AMD only) */
    double rate, mem_rate;       /* filled in by the engine */
    uint64_t errors, hw_errors;  /* cumulative counts */
} sample_t;

typedef struct {
    int has_msr, has_rapl, has_core_energy, has_kmsg, has_edac, n_edac;
    int n_tcpu, n_tccd, n_tdimm;
    char tcpu_label[48];         /* "Tctl", "Package", ... */
    char desc[1024];             /* human-readable list of active sources */
    char missing[512];           /* what is unavailable and why */
} moncaps_t;

/* hw_cb is called (from the sampling thread) for every new hardware error message. */
void mon_init(const sysinfo_t *si, void (*hw_cb)(const char *msg));
const moncaps_t *mon_caps(void);
void mon_sample(sample_t *s, const int *cpus, int n);
double mon_cpu_temp(void);        /* hottest CPU sensor (Tctl / Package) or NAN */
void mon_poll_errors(void);       /* only check for new hardware errors */
void mon_close(void);

#endif
