// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Michal Kwolek
//
// System detection. Everything comes from CPUID/XGETBV and sysfs; only the
// SMBIOS DIMM table requires root.

#define _GNU_SOURCE
#include "sysinfo.h"
#include <cpuid.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/utsname.h>
#include <unistd.h>

static size_t parse_cache_size(const char *s)
{
    char *e;
    double v = strtod(s, &e);
    if (*e == 'K') v *= 1024;
    else if (*e == 'M') v *= 1048576;
    else if (*e == 'G') v *= 1073741824.0;
    return (size_t)v;
}

static uint64_t xgetbv0(void)
{
    uint32_t a, d;
    __asm__ volatile("xgetbv" : "=a"(a), "=d"(d) : "c"(0));
    return ((uint64_t)d << 32) | a;
}

static void trim_copy(char *dst, size_t n, const char *src)
{
    while (*src == ' ') src++;
    snprintf(dst, n, "%s", src);
    for (int i = (int)strlen(dst) - 1; i >= 0 && dst[i] == ' '; i--) dst[i] = 0;
}

/* ---------------------------------------------------------------- CPUID */

static void detect_cpu(sysinfo_t *si)
{
    unsigned a = 0, b = 0, c = 0, d = 0;
    __get_cpuid(0, &a, &b, &c, &d);
    unsigned maxleaf = a;
    memcpy(si->vendor, &b, 4);
    memcpy(si->vendor + 4, &d, 4);
    memcpy(si->vendor + 8, &c, 4);

    unsigned br[12] = {0};
    if (__get_cpuid_max(0x80000000, NULL) >= 0x80000004)
        for (unsigned i = 0; i < 3; i++)
            __get_cpuid(0x80000002 + i, &br[4 * i], &br[4 * i + 1], &br[4 * i + 2], &br[4 * i + 3]);
    char brand[49];
    memcpy(brand, br, 48);
    brand[48] = 0;
    trim_copy(si->brand, sizeof si->brand, brand);

    __get_cpuid(1, &a, &b, &c, &d);
    si->family = (a >> 8) & 0xF;
    si->model = (a >> 4) & 0xF;
    if (si->family == 0xF) si->family += (a >> 20) & 0xFF;
    if (si->family >= 6) si->model |= ((a >> 16) & 0xF) << 4;
    si->stepping = a & 0xF;
    si->hypervisor = (c >> 31) & 1;
    si->has_sse2 = (d >> 26) & 1;
    si->has_avx = (c >> 28) & 1;
    si->has_fma = (c >> 12) & 1;
    int osxsave = (c >> 27) & 1;
    if (maxleaf >= 7) {
        __cpuid_count(7, 0, a, b, c, d);
        si->has_avx2 = (b >> 5) & 1;
        si->has_avx512f = (b >> 16) & 1;
    }
    /* The CPU flag alone is not enough: the OS must also save the wider
     * register state on context switches (XCR0 bits). */
    if (osxsave) {
        uint64_t xcr0 = xgetbv0();
        si->os_avx = (xcr0 & 0x6) == 0x6;           /* SSE + AVX state */
        si->os_avx512 = (xcr0 & 0xE6) == 0xE6;      /* + opmask, ZMM_Hi256, Hi16_ZMM */
    }
    si->isa_ok[ISA_SSE] = si->has_sse2;
    si->isa_ok[ISA_AVX2] = si->os_avx && si->has_avx && si->has_avx2 && si->has_fma;
    si->isa_ok[ISA_AVX512] = si->os_avx512 && si->has_avx512f && si->has_fma;
}

/* ---------------------------------------------------------------- topology and caches */

static void detect_topology(sysinfo_t *si)
{
    cpu_set_t set;
    CPU_ZERO(&set);
    sched_getaffinity(0, sizeof set, &set);
    for (int i = 0; i < CPU_SETSIZE && i < MAXCPU; i++)
        if (CPU_ISSET(i, &set)) si->cpus[si->ncpu++] = i;
    si->ncpu_online = (int)sysconf(_SC_NPROCESSORS_ONLN);

    /* A core is identified by the first CPU of its thread_siblings_list,
     * an L3 domain by the first CPU of the L3's shared_cpu_list. */
    static int corekey[MAXCPU], domkey[MAXCPU], tmp[MAXCPU];
    static char l3seen[MAXCPU];
    char path[256], buf[4096];
    for (int k = 0; k < si->ncpu; k++) {
        int cpu = si->cpus[k];
        snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/topology/thread_siblings_list", cpu);
        corekey[cpu] = (read_str(path, buf, sizeof buf) == 0 && parse_cpulist(buf, tmp, MAXCPU) > 0) ? tmp[0] : cpu;
        domkey[cpu] = 0;
        for (int idx = 0; idx < 16; idx++) {
            char lv[32], ty[32] = "", sz[32] = "", sh[4096] = "";
            snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cache/index%d/level", cpu, idx);
            if (read_str(path, lv, sizeof lv)) break;
            snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cache/index%d/type", cpu, idx);
            read_str(path, ty, sizeof ty);
            snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cache/index%d/size", cpu, idx);
            read_str(path, sz, sizeof sz);
            snprintf(path, sizeof path, "/sys/devices/system/cpu/cpu%d/cache/index%d/shared_cpu_list", cpu, idx);
            read_str(path, sh, sizeof sh);
            int nsh = parse_cpulist(sh, tmp, MAXCPU);
            int level = atoi(lv);
            if (level == 1 && !strcmp(ty, "Data") && !si->l1d) si->l1d = parse_cache_size(sz);
            if (level == 2 && !si->l2) { si->l2 = parse_cache_size(sz); si->l2_share = nsh; }
            if (level == 3) {
                if (!si->l3) { si->l3 = parse_cache_size(sz); si->l3_share = nsh; }
                domkey[cpu] = nsh > 0 ? tmp[0] : 0;
                if (!l3seen[domkey[cpu]]) {
                    size_t v = parse_cache_size(sz);
                    l3seen[domkey[cpu]] = 1;
                    si->l3_total += v;
                    if (!si->l3_min || v < si->l3_min) si->l3_min = v;
                }
            }
        }
    }
    /* renumber cores and domains to 0..n-1 */
    static int cmap[MAXCPU], dmap[MAXCPU];
    for (int i = 0; i < MAXCPU; i++) cmap[i] = dmap[i] = -1;
    for (int k = 0; k < si->ncpu; k++) {
        int cpu = si->cpus[k];
        if (cmap[corekey[cpu]] < 0) { cmap[corekey[cpu]] = si->ncores++; si->phys[si->nphys++] = cpu; }
        if (dmap[domkey[cpu]] < 0) dmap[domkey[cpu]] = si->ndom++;
        si->core_of[cpu] = cmap[corekey[cpu]];
        si->dom_of[cpu] = dmap[domkey[cpu]];
    }
    si->nl3 = si->l3 ? si->ndom : 0;
    /* conservative fallbacks for systems without cache info (some VMs) */
    if (!si->l1d) si->l1d = 32 << 10;
    if (!si->l2) { si->l2 = 512 << 10; si->l2_share = 1; }
    if (!si->l2_share) si->l2_share = 1;
    if (!si->l3_share) si->l3_share = si->ncpu;
    if (read_str("/sys/devices/system/cpu/smt/active", buf, sizeof buf) == 0) si->smt_active = atoi(buf);
    else si->smt_active = si->ncpu > si->ncores;

    /* hybrid Intel CPUs expose separate PMUs for P- and E-cores */
    if (read_str("/sys/devices/cpu_core/cpus", buf, sizeof buf) == 0) {
        int n = parse_cpulist(buf, tmp, MAXCPU);
        for (int i = 0; i < n; i++) if (tmp[i] < MAXCPU) si->ctype[tmp[i]] = 'P';
        if (read_str("/sys/devices/cpu_atom/cpus", buf, sizeof buf) == 0) {
            n = parse_cpulist(buf, tmp, MAXCPU);
            for (int i = 0; i < n; i++) if (tmp[i] < MAXCPU) si->ctype[tmp[i]] = 'E';
            si->hybrid = n > 0;
        }
    }
}

/* ---------------------------------------------------------------- memory and NUMA */

uint64_t mem_available(void)
{
    FILE *f = fopen("/proc/meminfo", "r");
    if (!f) return 0;
    char line[256];
    unsigned long long v, avail = 0;
    while (fgets(line, sizeof line, f))
        if (sscanf(line, "MemAvailable: %llu kB", &v) == 1) avail = v ? v * 1024 : 1;   /* 0 means unknown */
    fclose(f);
    return avail;
}

static void detect_memory(sysinfo_t *si)
{
    FILE *f = fopen("/proc/meminfo", "r");
    if (f) {
        char line[256];
        unsigned long long v;
        while (fgets(line, sizeof line, f)) {
            if (sscanf(line, "MemTotal: %llu kB", &v) == 1) si->mem_total = v * 1024;
        }
        fclose(f);
    }
    si->mem_avail = mem_available();

    static int tmp[MAXCPU];
    char path[256], buf[4096];
    for (int n = 0; n < MAXNODE; n++) {
        snprintf(path, sizeof path, "/sys/devices/system/node/node%d/cpulist", n);
        if (read_str(path, buf, sizeof buf)) continue;
        si->numa_nodes = n + 1;
        int cnt = parse_cpulist(buf, tmp, MAXCPU);
        for (int i = 0; i < cnt; i++) if (tmp[i] < MAXCPU) si->node_of[tmp[i]] = n;
        snprintf(path, sizeof path, "/sys/devices/system/node/node%d/meminfo", n);
        FILE *nf = fopen(path, "r");
        if (nf) {
            char line[256];
            unsigned long long v;
            int nn;
            while (fgets(line, sizeof line, nf))
                if (sscanf(line, "Node %d MemTotal: %llu kB", &nn, &v) == 2) si->node_mem[n] = v * 1024;
            fclose(nf);
        }
        snprintf(path, sizeof path, "/sys/devices/system/node/node%d/distance", n);
        if (read_str(path, buf, sizeof buf) == 0) {
            char *q = buf;
            for (int j = 0; j < MAXNODE && *q; j++) {
                char *e;
                long v = strtol(q, &e, 10);
                if (e == q) break;
                si->node_dist[n][j] = (int)v;
                q = e;
            }
        }
    }
    if (!si->numa_nodes) { si->numa_nodes = 1; si->node_mem[0] = si->mem_total; }

    /* "Uniform enough": several nodes, but close (distance <= 12, e.g. NPS/SNC
     * modes on one socket) and with similar amounts of memory. */
    if (si->numa_nodes == 1) {
        snprintf(si->numa_class, sizeof si->numa_class, "UMA");
    } else {
        int maxd = 0;
        uint64_t mn = UINT64_MAX, mx = 0;
        for (int i = 0; i < si->numa_nodes; i++) {
            for (int j = 0; j < si->numa_nodes; j++) if (si->node_dist[i][j] > maxd) maxd = si->node_dist[i][j];
            if (si->node_mem[i] < mn) mn = si->node_mem[i];
            if (si->node_mem[i] > mx) mx = si->node_mem[i];
        }
        int uniform = maxd <= 12 && mx > 0 && (double)(mx - mn) / mx < 0.10;
        snprintf(si->numa_class, sizeof si->numa_class, "%s", uniform ? "NUMA, uniform enough" : "NUMA");
    }
}

/* ---------------------------------------------------------------- SMBIOS type 17 (memory device) */

static const char *smbios_string(const uint8_t *s, const uint8_t *end, int idx)
{
    if (idx == 0) return "";
    const char *p = (const char *)s;
    while (--idx > 0) {
        p += strlen(p) + 1;
        if ((const uint8_t *)p >= end || !*p) return "";
    }
    return p;
}

static void detect_dimms(sysinfo_t *si)
{
    FILE *f = fopen("/sys/firmware/dmi/tables/DMI", "rb");   /* root only */
    if (!f) return;
    static uint8_t buf[1 << 20];
    size_t len = fread(buf, 1, sizeof buf, f);
    fclose(f);
    si->dmi_ok = 1;

    size_t off = 0;
    while (off + 4 <= len) {
        uint8_t type = buf[off], hl = buf[off + 1];   /* structure type, formatted-area length */
        if (hl < 4 || off + hl > len) break;
        const uint8_t *h = buf + off, *strs = buf + off + hl;
        size_t e = off + hl;                           /* string set ends with a double NUL */
        while (e + 1 < len && !(buf[e] == 0 && buf[e + 1] == 0)) e++;
        const uint8_t *send = buf + e + 1;
        if (type == 127) break;                        /* end-of-table */
        if (type == 17 && hl >= 0x15 && si->ndimm < MAXDIMM) {
            uint16_t size = h[0x0C] | (h[0x0D] << 8);
            if (size != 0 && size != 0xFFFF) {         /* 0 = empty slot */
                dimm_t *d = &si->dimm[si->ndimm++];
                if (size == 0x7FFF && hl >= 0x20)      /* extended size in MB */
                    d->size_mb = (int)(h[0x1C] | h[0x1D] << 8 | h[0x1E] << 16 | (uint32_t)h[0x1F] << 24);
                else
                    d->size_mb = (size & 0x8000) ? (size & 0x7FFF) / 1024 : size;
                trim_copy(d->locator, sizeof d->locator, smbios_string(strs, send, h[0x10]));
                trim_copy(d->bank, sizeof d->bank, smbios_string(strs, send, h[0x11]));
                uint8_t mt = h[0x12];
                snprintf(d->type, sizeof d->type, "%s", mt == 0x22 ? "DDR5" : mt == 0x1A ? "DDR4" : mt == 0x18 ? "DDR3" :
                         mt == 0x23 ? "LPDDR5" : mt == 0x1E ? "LPDDR4" : "?");
                if (hl >= 0x17) d->speed = h[0x15] | (h[0x16] << 8);
                if (hl >= 0x1B) {
                    trim_copy(d->manuf, sizeof d->manuf, smbios_string(strs, send, h[0x17]));
                    trim_copy(d->part, sizeof d->part, smbios_string(strs, send, h[0x1A]));
                }
                if (hl >= 0x1C) d->rank = h[0x1B] & 0x0F;
                if (hl >= 0x22) d->cfg_speed = h[0x20] | (h[0x21] << 8);
                if (hl >= 0x28) d->voltage_mv = h[0x26] | (h[0x27] << 8);
                /* SMBIOS 3.3+: speeds above 65534 MT/s are stored in extended fields */
                if (hl >= 0x5C && d->speed == 0xFFFF) d->speed = (int)(h[0x54] | h[0x55] << 8 | h[0x56] << 16);
                if (hl >= 0x5C && d->cfg_speed == 0xFFFF) d->cfg_speed = (int)(h[0x58] | h[0x59] << 8 | h[0x5A] << 16);
            }
        }
        off = e + 2;
    }
}

/* ---------------------------------------------------------------- environment */

static void detect_environment(sysinfo_t *si)
{
    char buf[256];
    read_str("/sys/devices/system/cpu/cpu0/cpufreq/scaling_governor", si->governor, sizeof si->governor);
    read_str("/sys/devices/system/cpu/cpu0/cpufreq/scaling_driver", si->freq_driver, sizeof si->freq_driver);
    if (read_str("/sys/kernel/mm/transparent_hugepage/enabled", buf, sizeof buf) == 0) {
        char *l = strchr(buf, '['), *r = l ? strchr(l, ']') : NULL;   /* "always [madvise] never" */
        if (l && r) { *r = 0; snprintf(si->thp, sizeof si->thp, "%s", l + 1); }
    }
    struct utsname u;
    if (uname(&u) == 0) {
        snprintf(si->kernel, sizeof si->kernel, "%s %s", u.sysname, u.release);
        snprintf(si->hostname, sizeof si->hostname, "%s", u.nodename);
    }
}

void detect(sysinfo_t *si)
{
    memset(si, 0, sizeof *si);
    detect_cpu(si);
    detect_topology(si);
    detect_memory(si);
    detect_environment(si);
    detect_dimms(si);
}

/* ---------------------------------------------------------------- output */

void print_info(const sysinfo_t *si)
{
    char a[32], b[32], c[32];
    printf("CPU      : %s (%s, family %d model %d stepping %d)\n", si->brand, si->vendor, si->family, si->model,
           si->stepping);
    printf("Topology : %d logical CPUs, %d cores, %d L3 domain(s), SMT %s", si->ncpu, si->ncores, si->ndom,
           si->smt_active ? "on" : "off");
    if (si->hybrid) {
        int np = 0, ne = 0;
        for (int k = 0; k < si->ncpu; k++) {
            if (si->ctype[si->cpus[k]] == 'P') np++;
            else if (si->ctype[si->cpus[k]] == 'E') ne++;
        }
        printf(", hybrid: %d P-threads + %d E-threads", np, ne);
    }
    printf("\n");
    fmt_size(si->l1d, a, sizeof a);
    fmt_size(si->l2, b, sizeof b);
    fmt_size(si->l3, c, sizeof c);
    printf("Cache    : L1d %s/core, L2 %s (shared by %d), L3 %s x%d (shared by %d)\n", a, b, si->l2_share, c, si->nl3,
           si->l3_share);
    if (si->l3_total != si->l3 * (size_t)si->nl3) {
        fmt_size(si->l3_total, a, sizeof a);
        fmt_size(si->l3_min, b, sizeof b);
        printf("           L3 sizes differ: %s in total, smallest %s\n", a, b);
    }
    for (int d = 0; d < si->ndom; d++) {
        printf("  L3 dom %d: CPUs", d);
        for (int k = 0; k < si->ncpu; k++) if (si->dom_of[si->cpus[k]] == d) printf(" %d", si->cpus[k]);
        printf("\n");
    }
    printf("ISA      : SSE2 %s, AVX %s, FMA3 %s, AVX2 %s, AVX-512F %s | OS state: AVX %s, AVX-512 %s\n",
           si->has_sse2 ? "yes" : "no", si->has_avx ? "yes" : "no", si->has_fma ? "yes" : "no",
           si->has_avx2 ? "yes" : "no", si->has_avx512f ? "yes" : "no", si->os_avx ? "yes" : "no",
           si->os_avx512 ? "yes" : "no");
    printf("Kernels  :");
    for (int i = 0; i < ISA_N; i++) printf(" %s=%s", isa_name[i], si->isa_ok[i] ? "ok" : "n/a");
    printf("\n");
    printf("Memory   : %.1f GiB total, %.1f GiB available, %d NUMA node(s) - %s\n", si->mem_total / 1073741824.0,
           si->mem_avail / 1073741824.0, si->numa_nodes, si->numa_class);
    if (si->numa_nodes > 1)
        for (int n = 0; n < si->numa_nodes; n++) {
            printf("  node %d: %.1f GiB, distances", n, si->node_mem[n] / 1073741824.0);
            for (int j = 0; j < si->numa_nodes; j++) printf(" %d", si->node_dist[n][j]);
            printf("\n");
        }
    for (int i = 0; i < si->ndimm; i++) {
        const dimm_t *d = &si->dimm[i];
        printf("  DIMM %-14s %6d MB %-5s %5d MT/s, configured %5d MT/s, rank %d, %s %s\n", d->locator, d->size_mb,
               d->type, d->speed, d->cfg_speed, d->rank, d->manuf, d->part);
    }
    if (!si->dmi_ok) printf("  DIMM details: run as root to read SMBIOS\n");
    printf("System   : %s, %s, governor %s (%s), THP %s\n", si->hostname, si->kernel,
           si->governor[0] ? si->governor : "n/a", si->freq_driver[0] ? si->freq_driver : "n/a",
           si->thp[0] ? si->thp : "n/a");
}

void print_env_warnings(const sysinfo_t *si)
{
    if (si->hypervisor) printf("warning: running in a virtual machine - sensors and topology may be unreliable\n");
    if (si->ncpu < si->ncpu_online)
        printf("warning: process affinity restricted to %d of %d online CPUs\n", si->ncpu, si->ncpu_online);
    if (si->numa_nodes > 1 && strcmp(si->numa_class, "NUMA, uniform enough"))
        printf("note: non-uniform NUMA - memory is allocated node-locally per thread\n");
    if (si->hybrid) printf("note: hybrid CPU - cache-size presets use the first CPU's (P-core) cache sizes\n");
}
