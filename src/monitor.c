// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Michal Kwolek
//
// Sources, from always available to root-only:
//   hwmon        k10temp/zenpower/coretemp (CPU), spd5118/jc42 (DIMM)
//   cpufreq      scaling_cur_freq (fallback clock)
//   MSR          APERF/MPERF effective clock, RAPL energy, AMD per-core energy
//                (root + msr module)
//   powercap     RAPL package energy (root since the PLATYPUS mitigation)
//   /dev/kmsg    machine-check and hardware-error messages (root / CAP_SYSLOG)
//   EDAC         corrected / uncorrected ECC error counters

#define _GNU_SOURCE
#include "monitor.h"
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <x86intrin.h>

/* MSR addresses */
#define MSR_MPERF            0xE7
#define MSR_APERF            0xE8
#define MSR_INTEL_RAPL_UNIT  0x606
#define MSR_INTEL_PKG_ENERGY 0x611
#define MSR_AMD_RAPL_UNIT    0xC0010299
#define MSR_AMD_CORE_ENERGY  0xC001029A
#define MSR_AMD_PKG_ENERGY   0xC001029B

enum { K_CPU, K_CCD, K_DIMM };
typedef struct { char path[300]; char label[48]; int kind; } tsens_t;

static const sysinfo_t *S;
static moncaps_t C;
static void (*hw_cb)(const char *);
static uint64_t hw_count;

static tsens_t ts[256];
static int nts;

static int msr_fd[MAXCPU];
static double tsc_mhz;
static uint64_t last_a[MAXCPU], last_m[MAXCPU];
static char have_last[MAXCPU];

static char rapl_path[8][300];
static double rapl_max[8], last_rapl_j[8];
static int nrapl;
static int msr_pkg_mode;              /* 0 none, 1 AMD MSR, 2 Intel MSR (fallback without powercap) */
static double energy_unit;            /* joules per MSR energy count */
static uint32_t last_pkg_raw, last_core_raw[MAXCPU];
static double last_pwr_t = -1;

static int edac_n;
static char edac_ce[16][300], edac_ue[16][300];
static double last_ce[16], last_ue[16];   /* NAN until the first successful read */

static int kmsg_fd = -1;

static int rd_msr(int cpu, uint32_t reg, uint64_t *v)
{
    if (cpu < 0 || cpu >= MAXCPU || msr_fd[cpu] < 0) return -1;
    return pread(msr_fd[cpu], v, 8, reg) == 8 ? 0 : -1;
}

static void appendf(char *dst, size_t n, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
static void appendf(char *dst, size_t n, const char *fmt, ...)
{
    size_t l = strlen(dst);
    if (l + 1 >= n) return;
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(dst + l, n - l, fmt, ap);
    va_end(ap);
}

static void add_temp(int h, int idx, const char *label, int kind)
{
    if (nts >= 256) return;
    snprintf(ts[nts].path, sizeof ts[nts].path, "/sys/class/hwmon/hwmon%d/temp%d_input", h, idx);
    snprintf(ts[nts].label, sizeof ts[nts].label, "%s", label);
    ts[nts].kind = kind;
    nts++;
    if (kind == K_CPU) {
        if (!C.n_tcpu) snprintf(C.tcpu_label, sizeof C.tcpu_label, "%s", label);
        C.n_tcpu++;
    } else if (kind == K_CCD) C.n_tccd++;
    else C.n_tdimm++;
}

static void init_temperatures(void)
{
    char path[300], name[64], lab[64];
    for (int h = 0; h < 256; h++) {
        snprintf(path, sizeof path, "/sys/class/hwmon/hwmon%d/name", h);
        if (read_str(path, name, sizeof name)) continue;
        int amd = !strcmp(name, "k10temp") || !strcmp(name, "zenpower");
        int intel = !strcmp(name, "coretemp");
        int dimm = !strcmp(name, "spd5118") || !strcmp(name, "jc42");
        if (!amd && !intel && !dimm) continue;
        for (int i = 1; i < 128; i++) {
            snprintf(path, sizeof path, "/sys/class/hwmon/hwmon%d/temp%d_input", h, i);
            if (access(path, R_OK)) continue;
            snprintf(path, sizeof path, "/sys/class/hwmon/hwmon%d/temp%d_label", h, i);
            if (read_str(path, lab, sizeof lab)) snprintf(lab, sizeof lab, "temp");
            if (dimm) {
                char l2[64];
                snprintf(l2, sizeof l2, "DIMM%d", C.n_tdimm);
                add_temp(h, i, l2, K_DIMM);
            } else if (amd) {
                if (!strncmp(lab, "Tccd", 4)) add_temp(h, i, lab, K_CCD);
                else if (!strcmp(lab, "Tctl") || !strcmp(lab, "temp") || (!strcmp(lab, "Tdie") && !C.n_tcpu))
                    add_temp(h, i, lab, K_CPU);   /* Tctl is what the CPU throttles on; Tdie only as fallback */
            } else {
                if (!strncmp(lab, "Package", 7)) add_temp(h, i, "Package", K_CPU);
                else if (!strncmp(lab, "Core", 4)) add_temp(h, i, lab, K_CCD);
            }
        }
    }
}

static void init_msr(const sysinfo_t *si)
{
    for (int i = 0; i < MAXCPU; i++) msr_fd[i] = -1;
    for (int k = 0; k < si->ncpu; k++) {
        char p[64];
        snprintf(p, sizeof p, "/dev/cpu/%d/msr", si->cpus[k]);
        msr_fd[si->cpus[k]] = open(p, O_RDONLY);
    }
    uint64_t v;
    if (!si->ncpu || rd_msr(si->cpus[0], MSR_APERF, &v)) {
        for (int i = 0; i < MAXCPU; i++) if (msr_fd[i] >= 0) { close(msr_fd[i]); msr_fd[i] = -1; }
        return;
    }
    C.has_msr = 1;
    /* MPERF counts at the TSC rate (invariant TSC), so
     * effective clock = TSC frequency * dAPERF / dMPERF. */
    double t0 = now();
    uint64_t c0 = __rdtsc();
    struct timespec sl = { 0, 50000000 };
    nanosleep(&sl, NULL);
    tsc_mhz = (__rdtsc() - c0) / (now() - t0) / 1e6;
    /* Baseline for every CPU, so the first sample on a newly visited core
     * (single-thread steps hop between cores) already yields a value. */
    for (int k = 0; k < si->ncpu; k++) {
        int cpu = si->cpus[k];
        if (rd_msr(cpu, MSR_APERF, &last_a[cpu]) == 0 && rd_msr(cpu, MSR_MPERF, &last_m[cpu]) == 0) have_last[cpu] = 1;
    }
}

static void init_power(const sysinfo_t *si)
{
    char path[300];
    for (int i = 0; i < 8; i++) {   /* top-level powercap zones = packages */
        snprintf(path, sizeof path, "/sys/class/powercap/intel-rapl:%d/energy_uj", i);
        if (isnan(read_num(path))) continue;
        char zone[300], name[32];   /* "psys" (whole platform) already includes the package */
        snprintf(zone, sizeof zone, "/sys/class/powercap/intel-rapl:%d/name", i);
        if (read_str(zone, name, sizeof name) || strncmp(name, "package", 7)) continue;
        snprintf(rapl_path[nrapl], sizeof rapl_path[nrapl], "%s", path);
        snprintf(path, sizeof path, "/sys/class/powercap/intel-rapl:%d/max_energy_range_uj", i);
        rapl_max[nrapl] = read_num(path) / 1e6;
        nrapl++;
    }
    C.has_rapl = nrapl > 0;
    if (!C.has_msr) return;
    int amd = !strcmp(si->vendor, "AuthenticAMD") || !strcmp(si->vendor, "HygonGenuine");
    uint64_t u;
    if (amd && rd_msr(si->cpus[0], MSR_AMD_RAPL_UNIT, &u) == 0) {
        energy_unit = 1.0 / (double)(1ull << ((u >> 8) & 0x1F));
        if (!C.has_rapl && rd_msr(si->cpus[0], MSR_AMD_PKG_ENERGY, &u) == 0) msr_pkg_mode = 1;
        if (rd_msr(si->phys[0], MSR_AMD_CORE_ENERGY, &u) == 0) C.has_core_energy = 1;
    } else if (!amd && rd_msr(si->cpus[0], MSR_INTEL_RAPL_UNIT, &u) == 0) {
        energy_unit = 1.0 / (double)(1ull << ((u >> 8) & 0x1F));
        if (!C.has_rapl && rd_msr(si->cpus[0], MSR_INTEL_PKG_ENERGY, &u) == 0) msr_pkg_mode = 2;
    }
    if (msr_pkg_mode) C.has_rapl = 1;
}

static void init_errors(void)
{
    for (int i = 0; i < 16 && edac_n < 16; i++) {
        snprintf(edac_ce[edac_n], sizeof edac_ce[0], "/sys/devices/system/edac/mc/mc%d/ce_count", i);
        snprintf(edac_ue[edac_n], sizeof edac_ue[0], "/sys/devices/system/edac/mc/mc%d/ue_count", i);
        if (access(edac_ce[edac_n], R_OK) && access(edac_ue[edac_n], R_OK)) continue;
        edac_n++;
    }
    C.has_edac = edac_n > 0;
    C.n_edac = edac_n;
    for (int i = 0; i < edac_n; i++) {
        last_ce[i] = read_num(edac_ce[i]);
        last_ue[i] = read_num(edac_ue[i]);
    }
    /* open() already enforces dmesg_restrict; start reading at the end so
     * only messages logged during the run are considered */
    kmsg_fd = open("/dev/kmsg", O_RDONLY | O_NONBLOCK);
    if (kmsg_fd >= 0) lseek(kmsg_fd, 0, SEEK_END);
    C.has_kmsg = kmsg_fd >= 0;
}

static void describe(void)
{
    char t[256] = "";
    for (int i = 0; i < nts; i++)
        if (ts[i].kind != K_DIMM) appendf(t, sizeof t, "%s%s", t[0] ? " " : "", ts[i].label);
    appendf(C.desc, sizeof C.desc, "CPU temperatures: %s; ", t[0] ? t : "none");
    if (C.n_tdimm) appendf(C.desc, sizeof C.desc, "%d DIMM sensor(s); ", C.n_tdimm);
    appendf(C.desc, sizeof C.desc, "clock: %s; ", C.has_msr ? "APERF/MPERF (effective)" : "cpufreq scaling_cur_freq");
    if (C.has_rapl) appendf(C.desc, sizeof C.desc, "power: %s; ", nrapl ? "RAPL package (powercap)" : "RAPL package (MSR)");
    if (C.has_core_energy) appendf(C.desc, sizeof C.desc, "core power: AMD core energy MSR; ");
    appendf(C.desc, sizeof C.desc, "HW errors: %s", C.has_kmsg ? "kernel log (machine checks)" : "no kernel log access");
    if (C.has_edac) appendf(C.desc, sizeof C.desc, ", EDAC (%d controller(s))", edac_n);

    if (!C.n_tcpu) appendf(C.missing, sizeof C.missing, "no CPU temperature sensor - the temperature limit is inactive; ");
    if (!C.has_msr) appendf(C.missing, sizeof C.missing, "effective clock and core power need root + 'modprobe msr'; ");
    if (!C.has_rapl) appendf(C.missing, sizeof C.missing, "package power needs root; ");
    if (!C.has_kmsg) appendf(C.missing, sizeof C.missing, "machine-check monitoring needs root; ");
    if (!C.n_tdimm) appendf(C.missing, sizeof C.missing, "no DIMM temperature sensor (try 'modprobe spd5118' or 'jc42'); ");
    if (!C.has_edac) appendf(C.missing, sizeof C.missing, "no EDAC (non-ECC memory or driver not loaded); ");
}

void mon_init(const sysinfo_t *si, void (*cb)(const char *))
{
    S = si;
    hw_cb = cb;
    memset(&C, 0, sizeof C);
    snprintf(C.tcpu_label, sizeof C.tcpu_label, "CPU");
    init_temperatures();
    init_msr(si);
    init_power(si);
    init_errors();
    describe();
}

const moncaps_t *mon_caps(void) { return &C; }

static void report_hw(const char *msg)
{
    hw_count++;
    if (hw_cb) hw_cb(msg);
}

/* Messages that report an error. Merely matching "mce:" would also catch
 * information such as "CPU supports 32 MCE banks" (logged on resume) or
 * thermal throttling notices of older kernels. */
static int is_hw_error(const char *m)
{
    static const char *const pat[] = { "hardware error", "hardware memory error", "machine check events",
                                       "machine check exception", "machine check:", "memory failure" };
    for (size_t i = 0; i < sizeof pat / sizeof pat[0]; i++) if (strcasestr(m, pat[i])) return 1;
    return strstr(m, "EDAC") && (strstr(m, " CE ") || strstr(m, " UE "));
}

/* Each read() of /dev/kmsg returns one record: "prio,seq,usec,flags;text\n". */
static void poll_kmsg(void)
{
    if (kmsg_fd < 0) return;
    char buf[8192];
    for (int guard = 0; guard < 1000; guard++) {
        ssize_t r = read(kmsg_fd, buf, sizeof buf - 1);
        if (r < 0) {
            if (errno == EPIPE) continue;   /* ring buffer overrun, next read resyncs */
            break;                          /* EAGAIN: no more records */
        }
        if (r == 0) break;
        buf[r] = 0;
        char *msg = strchr(buf, ';');
        if (!msg) continue;
        msg++;
        char *nl = strchr(msg, '\n');
        if (nl) *nl = 0;
        if (is_hw_error(msg)) report_hw(msg);
    }
}

/* Increase of one counter since its last successful read. */
static long edac_new(const char *path, double *last)
{
    double v = read_num(path), d = v - *last;
    if (isnan(v)) return 0;
    *last = v;
    return d > 0 ? (long)d : 0;
}

static void poll_edac(void)
{
    long ce = 0, ue = 0;
    for (int i = 0; i < edac_n; i++) {
        ce += edac_new(edac_ce[i], &last_ce[i]);
        ue += edac_new(edac_ue[i], &last_ue[i]);
    }
    char m[128];
    if (ce) { snprintf(m, sizeof m, "EDAC: %ld new corrected memory error(s) (ECC)", ce); report_hw(m); }
    if (ue) { snprintf(m, sizeof m, "EDAC: %ld new UNCORRECTED memory error(s)", ue); report_hw(m); }
}

static void sample_clocks(sample_t *s, const int *cpus, int n)
{
    double sum = 0, mx = NAN;
    int cnt = 0;
    for (int k = 0; k < n; k++) {
        int cpu = cpus[k];
        double f = NAN;
        if (C.has_msr) {
            uint64_t a, m;
            if (rd_msr(cpu, MSR_APERF, &a) == 0 && rd_msr(cpu, MSR_MPERF, &m) == 0) {
                if (have_last[cpu] && m > last_m[cpu])
                    f = tsc_mhz * (double)(a - last_a[cpu]) / (double)(m - last_m[cpu]);
                last_a[cpu] = a;
                last_m[cpu] = m;
                have_last[cpu] = 1;
            }
        } else {
            char p[128];
            snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_cur_freq", cpu);
            f = read_num(p) / 1000.0;
        }
        if (!isnan(f) && f > 0) {
            sum += f;
            cnt++;
            if (isnan(mx) || f > mx) mx = f;
        }
    }
    s->fav = cnt ? sum / cnt : NAN;
    s->fmax = mx;
}

/* Power = energy delta / time delta. The first call only sets the baseline.
 * MSR energy counters are 32 bit and wrap; unsigned subtraction handles that. */
static void sample_power(sample_t *s)
{
    double t = now(), dt = last_pwr_t > 0 ? t - last_pwr_t : 0;
    s->pkg_w = s->core_w = NAN;
    if (nrapl) {
        double tot = 0;
        int ok = 1;
        for (int i = 0; i < nrapl; i++) {
            double j = read_num(rapl_path[i]) / 1e6;
            if (isnan(j)) { ok = 0; continue; }
            double d = j - last_rapl_j[i];
            if (d < 0) d += rapl_max[i];   /* powercap counter wrapped */
            tot += d;
            last_rapl_j[i] = j;
        }
        if (dt > 0 && ok) s->pkg_w = tot / dt;
    } else if (msr_pkg_mode) {
        uint64_t v;
        if (rd_msr(S->cpus[0], msr_pkg_mode == 1 ? MSR_AMD_PKG_ENERGY : MSR_INTEL_PKG_ENERGY, &v) == 0) {
            uint32_t raw = (uint32_t)v;
            if (dt > 0) s->pkg_w = (double)(uint32_t)(raw - last_pkg_raw) * energy_unit / dt;
            last_pkg_raw = raw;
        }
    }
    if (C.has_core_energy) {
        double tot = 0;
        for (int k = 0; k < S->nphys; k++) {
            uint64_t v;
            int cpu = S->phys[k];
            if (rd_msr(cpu, MSR_AMD_CORE_ENERGY, &v)) continue;
            uint32_t raw = (uint32_t)v;
            tot += (double)(uint32_t)(raw - last_core_raw[cpu]) * energy_unit;
            last_core_raw[cpu] = raw;
        }
        if (dt > 0) s->core_w = tot / dt;
    }
    last_pwr_t = t;
}

void mon_sample(sample_t *s, const int *cpus, int n)
{
    s->tcpu = s->tccd = s->tdimm = NAN;
    for (int i = 0; i < nts; i++) {
        double v = read_num(ts[i].path) / 1000.0;
        if (isnan(v)) continue;
        double *d = ts[i].kind == K_CPU ? &s->tcpu : ts[i].kind == K_CCD ? &s->tccd : &s->tdimm;
        if (isnan(*d) || v > *d) *d = v;
    }
    sample_clocks(s, cpus, n);
    sample_power(s);
    mon_poll_errors();
    s->hw_errors = hw_count;
}

double mon_cpu_temp(void)
{
    double t = NAN;
    for (int i = 0; i < nts; i++) {
        if (ts[i].kind != K_CPU) continue;
        double v = read_num(ts[i].path) / 1000.0;
        if (!isnan(v) && (isnan(t) || v > t)) t = v;
    }
    return t;
}

void mon_poll_errors(void)
{
    poll_kmsg();
    poll_edac();
}

void mon_close(void)
{
    for (int i = 0; i < MAXCPU; i++) if (msr_fd[i] >= 0) close(msr_fd[i]);
    if (kmsg_fd >= 0) close(kmsg_fd);
}
