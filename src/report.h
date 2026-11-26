// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Michal Kwolek
//
// Report writers (HTML, JSON, CSV).

#ifndef REPORT_H
#define REPORT_H

#include "engine.h"

typedef struct {
    const sysinfo_t *si;
    const moncaps_t *mc;
    char cmdline[1024], note[512], started[64];
    double total_s;
    const step_t *plan;
    const result_t *res;
    int nsteps, ndone;
    const sample_t *smp;
    int nsmp;
    const errrec_t *err;
    int nerr;
    uint64_t err_total, hw_total;
    const calrec_t *cal;
    int ncal;
    const uint64_t *err_cpu;    /* [MAXCPU] */
    const char *verdict;
    int rc;
} report_t;

int write_html(const char *path, const report_t *r);
int write_json(const char *path, const report_t *r);
int write_csv(const char *prefix, const report_t *r);   /* PREFIX_{summary,timeseries,errors}.csv */

#endif
