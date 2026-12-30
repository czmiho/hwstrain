// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Michal Kwolek
//
// hwstrain - CPU / cache / fabric / memory stability test for Linux.
// Command line, test plan, summary and report output.

#define _GNU_SOURCE
#include "report.h"
#include <errno.h>
#include <getopt.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MAXSTEP 512

static void usage(void)
{
    printf("%s %s - CPU / cache / fabric / RAM stability test\n\n"
           "usage: %s [run|info|selftest|calibrate] [options]     (default: run)\n\n"
           "Test plan (steps = test x mode x ws x isa):\n"
           "  --test LIST        fpu,int,fabric,mem            (default all)\n"
           "  --mode LIST        st,mt                         (default st,mt; mem is always mt)\n"
           "  --isa LIST         sse,avx2,avx512|all           (default all available)\n"
           "  --ws LIST          l1,l2,l3,ram or a size per thread, e.g. 64K,8M (default l2,ram; ignored by mem)\n"
           "  --duration T       TOTAL test time, split evenly across steps, e.g. 90s, 30m, 2h (default 30m)\n"
           "  --step-duration T  fixed time per step instead (overrides --duration)\n"
           "  --cycle T          ST: time per core / core pair (default: step time / number of cores)\n"
           "  --threads N        MT: limit the number of threads\n"
           "  --mem-size SIZE    mem test total size, e.g. 4G or 25%% (default max(16 x L3, 2G), <= 50%% of free RAM)\n"
           "  --mem-threads N    fpu mt ram: N threads load memory, the rest run FPU in L2 (default: calibrated)\n"
           "  --no-calibrate     skip memory calibration\n"
           "  --priority P       auto|normal|low|idle  (auto: MT steps nice 19, ST normal)\n\n"
           "Safety / errors:\n"
           "  --max-temp C       abort at this CPU temperature (default 100)\n"
           "  --watchdog T       report a hang after T of thread CPU time without progress (default 10s)\n"
           "  --stop-on-error    abort on the first error\n"
           "  --inject N         fault injection: corrupt every N-th work unit of thread 0 (tests detection)\n\n"
           "Output (an HTML + JSON report is written by default):\n"
           "  --report-dir DIR   directory for the default report (default .)\n"
           "  --html FILE        HTML report path\n"
           "  --json FILE        JSON report path\n"
           "  --csv PREFIX       also write PREFIX_summary.csv, PREFIX_timeseries.csv, PREFIX_errors.csv\n"
           "  --note TEXT        free text stored in the report (e.g. 'EXPO 6000, PBO, CO -20')\n"
           "  --no-report        do not write HTML/JSON\n\n"
           "Run as root (sudo) for effective clocks, power, machine-check monitoring and DIMM details.\n"
           "Exit code: 0 pass, 1 computation/data errors, 2 hardware errors (MCE/EDAC), 3 temperature abort,\n"
           "           4 usage/setup error, 130 interrupted.\n",
           PROG_NAME, PROG_VERSION, PROG_NAME);
}

static void on_sigint(int sig)
{
    (void)sig;
    g_sigint = 1;
}

static int split(char *s, char **out, int max)
{
    int n = 0;
    for (char *t = strtok(s, ","); t && n < max; t = strtok(NULL, ",")) out[n++] = t;
    return n;
}

static int test_from_name(const char *s)
{
    for (int i = 0; i < T_N; i++) if (!strcmp(s, test_name[i])) return i;
    return -1;
}

/* Files written as root via sudo are handed over to the invoking user. */
static void chown_to_sudo_user(const char *path)
{
    const char *u = getenv("SUDO_UID"), *g = getenv("SUDO_GID");
    if (u && g && geteuid() == 0 && chown(path, (uid_t)atoi(u), (gid_t)atoi(g))) { /* best effort */ }
}

/* Whole number >= 0; -1 = invalid. */
static long parse_count(const char *s)
{
    char *e;
    errno = 0;
    long v = strtol(s, &e, 10);
    return e == s || *e || errno || v < 0 || v > 1000000000 ? -1 : v;
}

static double parse_temp(const char *s)
{
    char *e;
    double v = strtod(s, &e);
    return e != s && !*e && v > 0 && v < 1000 ? v : -1;
}

static int parse_options(int argc, char **argv)
{
    static struct option lo[] = {
        {"test", 1, 0, 't'}, {"mode", 1, 0, 'm'}, {"isa", 1, 0, 'i'}, {"ws", 1, 0, 'w'},
        {"duration", 1, 0, 'd'}, {"step-duration", 1, 0, 'D'}, {"cycle", 1, 0, 'c'}, {"threads", 1, 0, 'n'},
        {"max-temp", 1, 0, 'T'}, {"watchdog", 1, 0, 'W'}, {"stop-on-error", 0, 0, 'S'}, {"inject", 1, 0, 'I'},
        {"csv", 1, 0, 'C'}, {"html", 1, 0, 'H'}, {"json", 1, 0, 'J'}, {"report-dir", 1, 0, 'R'}, {"note", 1, 0, 'O'},
        {"no-report", 0, 0, 'X'}, {"mem-size", 1, 0, 'Z'}, {"priority", 1, 0, 'P'}, {"mem-threads", 1, 0, 'M'},
        {"no-calibrate", 0, 0, 'N'}, {"help", 0, 0, 'h'}, {"version", 0, 0, 'V'}, {0, 0, 0, 0}};
    int c, li = 0;
    while ((c = getopt_long(argc, argv, "hV", lo, &li)) != -1) {
        double num = 0;   /* a numeric option leaves -1 here if its value is invalid */
        switch (c) {
        case 't': snprintf(opt.tests, sizeof opt.tests, "%s", optarg); break;
        case 'm': snprintf(opt.modes, sizeof opt.modes, "%s", optarg); break;
        case 'i': snprintf(opt.isas, sizeof opt.isas, "%s", optarg); break;
        case 'w': snprintf(opt.wss, sizeof opt.wss, "%s", optarg); break;
        case 'd': opt.duration = num = parse_time(optarg); break;
        case 'D': opt.step_duration = num = parse_time(optarg); break;
        case 'c': opt.cycle = num = parse_time(optarg); break;
        case 'n': num = opt.threads = (int)parse_count(optarg); break;
        case 'T': opt.max_temp = num = parse_temp(optarg); break;
        case 'W': opt.watchdog = num = parse_time(optarg); break;
        case 'S': opt.stop_on_error = 1; break;
        case 'I': num = opt.inject = parse_count(optarg); break;
        case 'C': opt.csv = optarg; break;
        case 'H': opt.html = optarg; break;
        case 'J': opt.json = optarg; break;
        case 'R': opt.report_dir = optarg; break;
        case 'O': opt.note = optarg; break;
        case 'X': opt.no_report = 1; break;
        case 'Z': opt.mem_size = optarg; break;
        case 'M': num = opt.mem_threads = (int)parse_count(optarg); break;
        case 'N': opt.no_calibrate = 1; break;
        case 'P':
            if (!strcmp(optarg, "auto")) opt.prio = PRIO_AUTO;
            else if (!strcmp(optarg, "normal")) opt.prio = PRIO_NORMAL;
            else if (!strcmp(optarg, "low")) opt.prio = PRIO_LOW;
            else if (!strcmp(optarg, "idle")) opt.prio = PRIO_IDLE;
            else { fprintf(stderr, "invalid --priority '%s'\n", optarg); return -1; }
            break;
        case 'V': printf("%s %s\n", PROG_NAME, PROG_VERSION); exit(0);
        case 'h': usage(); exit(0);
        default: return -1;
        }
        if (num < 0) { fprintf(stderr, "invalid --%s '%s'\n", lo[li].name, optarg); return -1; }
    }
    if (optind < argc) { fprintf(stderr, "unexpected argument '%s'\n", argv[optind]); return -1; }
    return 0;
}

static int valid_ws(const char *s)
{
    if (!strcmp(s, "l1") || !strcmp(s, "l2") || !strcmp(s, "l3") || !strcmp(s, "ram")) return 1;
    return !strchr(s, '%') && parse_size(s, 0) > 0;
}

/* Cartesian product test x mode x ws x isa; mem is MT only and ignores ws. */
static int build_plan(step_t *plan)
{
    char *tl[8], *ml[4], *il[8], *wl[16];
    int nt = split(opt.tests, tl, 8), nm = split(opt.modes, ml, 4);
    int ni = split(opt.isas, il, 8), nws = split(opt.wss, wl, 16);
    for (int i = 0; i < nws; i++)
        if (!valid_ws(wl[i])) { fprintf(stderr, "invalid working set '%s' (use l1, l2, l3, ram or a size like 64K)\n", wl[i]); return -1; }
    if (opt.mem_size && !parse_size(opt.mem_size, SI.mem_avail)) {
        fprintf(stderr, "invalid --mem-size '%s'\n", opt.mem_size);
        return -1;
    }
    for (int k = 0; k < ni; k++)
        if (strcmp(il[k], "all") && strcmp(il[k], "sse") && strcmp(il[k], "avx2") && strcmp(il[k], "avx512")) {
            fprintf(stderr, "unknown ISA '%s'\n", il[k]);
            return -1;
        }
    int isas[ISA_N], nis = 0;
    for (int k = 0; k < ni; k++)
        for (int i = 0; i < ISA_N; i++) {
            if (strcmp(il[k], "all") && strcmp(il[k], isa_name[i])) continue;
            if (!SI.isa_ok[i]) {
                if (strcmp(il[k], "all")) printf("warning: ISA %s not supported on this machine, skipped\n", isa_name[i]);
                continue;
            }
            int dup = 0;
            for (int j = 0; j < nis; j++) dup |= isas[j] == i;
            if (!dup) isas[nis++] = i;
        }

    int np = 0;
    for (int a = 0; a < nt; a++) {
        int t = test_from_name(tl[a]);
        if (t < 0) { fprintf(stderr, "unknown test '%s'\n", tl[a]); return -1; }
        int mem_done = 0;
        for (int b = 0; b < nm; b++) {
            int mode = !strcmp(ml[b], "mt") ? M_MT : !strcmp(ml[b], "st") ? M_ST : -1;
            if (mode < 0) { fprintf(stderr, "unknown mode '%s'\n", ml[b]); return -1; }
            if (t == T_MEM && (mode == M_ST || mem_done)) continue;
            for (int d = 0; d < nws; d++) {
                if (t == T_MEM && d > 0) continue;
                for (int e = 0; e < nis && np < MAXSTEP; e++) {
                    step_t *s = &plan[np++];
                    memset(s, 0, sizeof *s);
                    s->test = t;
                    s->mode = t == T_MEM ? M_MT : mode;
                    s->isa = isas[e];
                    snprintf(s->ws, sizeof s->ws, "%s", t == T_MEM ? "-" : wl[d]);
                }
            }
            if (t == T_MEM) mem_done = 1;
        }
    }
    return np;
}

static void print_summary(const result_t *res, int done)
{
    printf("\n==================== SUMMARY ====================\n");
    printf("%-3s %-6s %-3s %-6s %-5s %8s %4s %10s %7s %6s  %s\n", "#", "test", "mod", "isa", "ws", "ws/thr", "thr",
           "rate", "unit", "Tmax", "result");
    for (int i = 0; i < done; i++) {
        const result_t *r = &res[i];
        if (r->aborted == AB_SKIPPED) continue;
        char wsb[32];
        fmt_size(r->ws_bytes, wsb, sizeof wsb);
        printf("%-3d %-6s %-3s %-6s %-5s %8s %4d %10.1f %7s %6.1f  %s", i + 1, test_name[r->s.test],
               mode_name[r->s.mode], isa_name[r->s.isa], r->s.ws, wsb, r->nthreads, r->rate, r->unit, r->tmax, step_result(r));
        if (r->errors) printf(" (%llu)", (unsigned long long)r->errors);
        if (r->hw_errors) printf(" (%llu HW)", (unsigned long long)r->hw_errors);
        printf("\n");
    }
    if (atomic_load(&g_err_total)) {
        printf("\nErrors per CPU:");
        for (int i = 0; i < MAXCPU; i++)
            if (g_err_cpu[i])
                printf("  cpu%d(core %d, L3 dom %d)=%llu", i, SI.core_of[i], SI.dom_of[i], (unsigned long long)g_err_cpu[i]);
        printf("\n");
    }
}

static void report_failed(const char *path)
{
    fprintf(stderr, "report NOT saved completely: %s: %s\n", path, strerror(errno));
}

static void write_reports(report_t *rep, const char *stamp)
{
    if (!opt.no_report || opt.html || opt.json) {
        char hp[1024], jp[1024];
        if (mkdir(opt.report_dir, 0755) == 0) chown_to_sudo_user(opt.report_dir);
        snprintf(hp, sizeof hp, "%s/%s-%s-%s.html", opt.report_dir, PROG_NAME, SI.hostname, stamp);
        snprintf(jp, sizeof jp, "%s/%s-%s-%s.json", opt.report_dir, PROG_NAME, SI.hostname, stamp);
        const char *h = opt.html ? opt.html : opt.no_report ? NULL : hp;
        const char *j = opt.json ? opt.json : opt.no_report ? NULL : jp;
        if (h) {
            if (write_html(h, rep)) report_failed(h);
            else { chown_to_sudo_user(h); printf("Report   : %s\n", h); }
        }
        if (j) {
            if (write_json(j, rep)) report_failed(j);
            else { chown_to_sudo_user(j); printf("Data     : %s\n", j); }
        }
    }
    if (opt.csv) {
        if (write_csv(opt.csv, rep)) {
            report_failed(opt.csv);
        } else {
            static const char *sfx[] = { "_summary.csv", "_timeseries.csv", "_errors.csv" };
            for (int i = 0; i < 3; i++) {
                char p[1100];
                snprintf(p, sizeof p, "%s%s", opt.csv, sfx[i]);
                chown_to_sudo_user(p);
            }
            printf("CSV      : %s_{summary,timeseries,errors}.csv\n", opt.csv);
        }
    }
}

static int cmd_info(void)
{
    const moncaps_t *mc = mon_caps();
    print_info(&SI);
    print_env_warnings(&SI);
    printf("Sensors  : %s\n", mc->desc);
    if (mc->missing[0]) printf("Missing  : %s\n", mc->missing);
    sample_t s;
    memset(&s, 0, sizeof s);
    mon_sample(&s, SI.cpus, SI.ncpu);   /* baseline for clocks and energy */
    struct timespec ts = { 0, 300000000 };
    nanosleep(&ts, NULL);
    mon_sample(&s, SI.cpus, SI.ncpu);
    printf("Now      : %s %.1f C", mc->tcpu_label, s.tcpu);
    if (!isnan(s.tccd)) printf(", CCD/core max %.1f C", s.tccd);
    if (!isnan(s.tdimm)) printf(", DIMM max %.1f C", s.tdimm);
    if (!isnan(s.fav)) printf(", avg clock %.0f MHz", s.fav);
    if (!isnan(s.pkg_w)) printf(", package %.1f W", s.pkg_w);
    printf("\n");
    return 0;
}

static int cmd_run(const char *cmdline)
{
    const moncaps_t *mc = mon_caps();
    printf("%s %s\n", PROG_NAME, PROG_VERSION);
    print_info(&SI);
    print_env_warnings(&SI);
    printf("Sensors  : %s\n", mc->desc);
    if (mc->missing[0]) printf("Missing  : %s\n", mc->missing);
    if (selftest(0)) {
        printf("SELFTEST FAILED - kernels disagree with the reference, aborting\n");
        return 4;
    }

    static step_t plan[MAXSTEP];
    int np = build_plan(plan);
    if (np < 0) return 4;
    if (np == 0) { fprintf(stderr, "empty test plan (note: the mem test needs --mode mt)\n"); return 4; }
    g_step_dur = opt.step_duration > 0 ? opt.step_duration : opt.duration / np;
    if (g_step_dur < 1) g_step_dur = 1;
    static char runs[MAXSTEP];   /* steps this machine can run */
    int nruns = 0;
    for (int i = 0; i < np; i++) {
        char why[200];
        int chk = step_check(&plan[i], why, sizeof why);
        if (chk == STEP_NO_RAM) { fprintf(stderr, "%s\n", why); return 4; }
        nruns += runs[i] = chk == STEP_OK;
    }
    if (nruns && opt.step_duration <= 0) g_step_dur = opt.duration / nruns < 1 ? 1 : opt.duration / nruns;
    printf("\nPlan: %d steps x %.0fs = %.1f min total (Ctrl+C to stop)\n", nruns, g_step_dur, nruns * g_step_dur / 60);

    signal(SIGINT, on_sigint);
    signal(SIGTERM, on_sigint);
    g_run_t0 = now();
    time_t wall = time(NULL);
    char started[64], stamp[32];
    strftime(started, sizeof started, "%Y-%m-%d %H:%M:%S", localtime(&wall));
    strftime(stamp, sizeof stamp, "%Y%m%d-%H%M%S", localtime(&wall));

    int aborted = 0;
    /* memory calibration for every ISA used by a split fpu/ram step */
    for (int i = 0; i < np && !g_sigint && !aborted; i++) {
        int isa = plan[i].isa;
        if (plan[i].test != T_FPU || plan[i].mode != M_MT || strcmp(plan[i].ws, "ram") || g_mem_threads[isa]) continue;
        if (opt.mem_threads > 0) g_mem_threads[isa] = opt.mem_threads;
        else if (!opt.no_calibrate && opt.threads != 1 && SI.ncpu > 1) {
            int k = calibrate_mem(isa);
            if (k < 0) aborted = AB_TEMP;
            else g_mem_threads[isa] = k;
            if (opt.stop_on_error && atomic_load(&g_err_total) + atomic_load(&g_hw_total)) break;
        }
    }

    static result_t res[MAXSTEP];
    int done = 0, ran = 0, nothing = 0;
    for (int i = 0; i < np && !g_sigint && !aborted; i++) {
        if (opt.stop_on_error && atomic_load(&g_err_total) + atomic_load(&g_hw_total)) break;
        if (opt.step_duration <= 0 && runs[i]) {   /* share the rest, so setup and calibration count into --duration */
            g_step_dur = (g_run_t0 + opt.duration - now()) / nruns--;
            if (g_step_dur < 1) g_step_dur = 1;
        }
        run_step(i + 1, np, &plan[i], &res[i]);
        done = i + 1;
        if (res[i].aborted != AB_SKIPPED) ran++;
        if (res[i].aborted == AB_NOTHING) nothing++;
        else if (res[i].aborted > 0) aborted = res[i].aborted;
    }
    if (g_sigint && !aborted) aborted = AB_SIGNAL;
    double total_s = now() - g_run_t0;

    print_summary(res, done);
    uint64_t tot_err = atomic_load(&g_err_total), tot_hw = atomic_load(&g_hw_total);
    char verdict[256];
    int rc;
    if (tot_err) {
        rc = 1;
        snprintf(verdict, sizeof verdict, "FAIL - %llu computation/data error(s) detected: the system is NOT stable",
                 (unsigned long long)tot_err);
    } else if (tot_hw) {
        rc = 2;
        snprintf(verdict, sizeof verdict, "FAIL - %llu hardware error event(s) reported by the kernel (MCE/EDAC)",
                 (unsigned long long)tot_hw);
    } else if (aborted == AB_TEMP) {
        rc = 3;
        snprintf(verdict, sizeof verdict, "INCOMPLETE - aborted at the temperature limit (%.0f C)", opt.max_temp);
    } else if (aborted == AB_SIGNAL) {
        rc = 130;
        snprintf(verdict, sizeof verdict, "INCOMPLETE - interrupted");
    } else if (!ran) {
        rc = 4;
        snprintf(verdict, sizeof verdict, "INCOMPLETE - no step of the plan can run with the available CPUs");
    } else if (nothing) {
        rc = 4;
        snprintf(verdict, sizeof verdict, "INCOMPLETE - %d step(s) verified nothing (too short or not enough free RAM)", nothing);
    } else {
        rc = 0;
        snprintf(verdict, sizeof verdict, "PASS");
    }
    printf("\nVERDICT: %s\n", verdict);

    static uint64_t errcpu[MAXCPU];
    for (int i = 0; i < MAXCPU; i++) errcpu[i] = g_err_cpu[i];
    report_t rep = {
        .si = &SI, .mc = mc, .total_s = total_s, .plan = plan, .res = res, .nsteps = np, .ndone = done,
        .smp = g_smp, .nsmp = g_nsmp, .err = g_err, .nerr = g_nerr, .err_total = tot_err, .hw_total = tot_hw,
        .cal = g_cal, .ncal = g_ncal, .err_cpu = errcpu, .verdict = verdict, .rc = rc,
    };
    snprintf(rep.cmdline, sizeof rep.cmdline, "%s", cmdline);
    snprintf(rep.note, sizeof rep.note, "%s", opt.note ? opt.note : "");
    snprintf(rep.started, sizeof rep.started, "%s", started);
    write_reports(&rep, stamp);
    return rc;
}

int main(int argc, char **argv)
{
    setvbuf(stdout, NULL, _IOLBF, 0);
    signal(SIGPIPE, SIG_IGN);   /* `hwstrain | less` and q: go on and write the report */
    char cmdline[1024] = "";
    for (int i = 0; i < argc; i++) {
        size_t l = strlen(cmdline);
        snprintf(cmdline + l, sizeof cmdline - l, "%s%s", i ? " " : "", argv[i]);
    }
    const char *cmd = "run";
    if (argc > 1 && argv[1][0] != '-') {
        cmd = argv[1];
        argv++;
        argc--;
    }
    if (parse_options(argc, argv)) {
        fprintf(stderr, "try '%s --help'\n", PROG_NAME);
        return 4;
    }

    detect(&SI);
    engine_init();
    mon_init(&SI, hw_error_cb);

    int rc;
    if (!strcmp(cmd, "info")) {
        rc = cmd_info();
    } else if (!strcmp(cmd, "selftest")) {
        print_info(&SI);
        printf("\n");
        rc = selftest(1);
        printf("%s\n", rc ? "SELFTEST FAILED" : "selftest passed");
    } else if (!strcmp(cmd, "calibrate")) {
        print_info(&SI);
        signal(SIGINT, on_sigint);
        signal(SIGTERM, on_sigint);
        g_run_t0 = now();
        int hot = 0;
        for (int i = 0; i < ISA_N && !g_sigint && !hot; i++)
            if (SI.isa_ok[i]) {
                hot = calibrate_mem(i) < 0;
                if (opt.stop_on_error && atomic_load(&g_err_total) + atomic_load(&g_hw_total)) break;
            }
        rc = atomic_load(&g_err_total) ? 1 : atomic_load(&g_hw_total) ? 2 : hot ? 3 : g_sigint ? 130 : 0;
    } else if (!strcmp(cmd, "run")) {
        rc = cmd_run(cmdline);
    } else {
        fprintf(stderr, "unknown command '%s'\n", cmd);
        usage();
        rc = 4;
    }
    mon_close();
    return rc;
}
