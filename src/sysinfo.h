// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Michal Kwolek
//
// System detection: instruction sets, CPU topology, caches, NUMA, memory,
// environment and DIMM details.

#ifndef SYSINFO_H
#define SYSINFO_H

#include "arch.h"
#include "util.h"

#define MAXNODE 64
#define MAXDIMM 32

typedef struct {
    char locator[32], bank[32], manuf[32], part[40];
    int size_mb, speed, cfg_speed, rank, voltage_mv;
    char type[8];
} dimm_t;

typedef struct {
    /* CPU identification and instruction sets */
    char brand[64], vendor[13];
    int family, model, stepping, hypervisor;
    int has_sse2, has_avx, has_fma, has_avx2, has_avx512f;
    int os_avx, os_avx512;          /* OS saves the AVX / AVX-512 register state (XCR0) */
    int isa_ok[ISA_N];              /* kernel variant usable on this machine */

    /* topology; per-CPU arrays are indexed by the logical CPU number */
    int ncpu, ncpu_online;
    int cpus[MAXCPU];               /* CPUs allowed by the process affinity mask */
    int core_of[MAXCPU];            /* physical core index 0..ncores-1 */
    int dom_of[MAXCPU];             /* L3 domain (CCD/CCX/die) index 0..ndom-1 */
    int node_of[MAXCPU];            /* NUMA node */
    char ctype[MAXCPU];             /* 'P' / 'E' on hybrid CPUs, otherwise 0 */
    int hybrid, smt_active;
    int ncores, ndom;
    int phys[MAXCPU];               /* first SMT thread of every core */
    int nphys;

    /* caches: size of one instance and how many logical CPUs share it */
    size_t l1d, l2, l3;
    size_t l3_total, l3_min;        /* sum and smallest of all L3 domains (X3D CPUs mix sizes) */
    int l2_share, l3_share, nl3;

    /* memory */
    uint64_t mem_total, mem_avail;
    int numa_nodes;
    uint64_t node_mem[MAXNODE];
    int node_dist[MAXNODE][MAXNODE];
    char numa_class[48];            /* "UMA", "NUMA, uniform enough", "NUMA" */

    /* environment */
    char governor[32], freq_driver[32], thp[32], kernel[160], hostname[72];

    /* DIMMs from SMBIOS type 17 (needs root) */
    int dmi_ok, ndimm;
    dimm_t dimm[MAXDIMM];
} sysinfo_t;

void detect(sysinfo_t *si);
uint64_t mem_available(void);     /* MemAvailable right now, bytes; 0 = unknown */
void print_info(const sysinfo_t *si);
void print_env_warnings(const sysinfo_t *si);

#endif
