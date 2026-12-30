// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Michal Kwolek
//
// Report writers: a self-contained HTML page (inline CSS + SVG charts, no
// external resources), the complete data as JSON, and optional CSV files.

#include "report.h"
#include <stddef.h>
#include <stdio.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

/* ---------------------------------------------------------------- helpers */

static void esc(FILE *f, const char *s)
{
    for (; *s; s++) {
        switch (*s) {
        case '<': fputs("&lt;", f); break;
        case '>': fputs("&gt;", f); break;
        case '&': fputs("&amp;", f); break;
        case '"': fputs("&quot;", f); break;
        default: fputc(*s, f);
        }
    }
}

static void jstr(FILE *f, const char *s)
{
    fputc('"', f);
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') { fputc('\\', f); fputc(c, f); }
        else if (c == '\n') fputs("\\n", f);
        else if (c < 0x20) fprintf(f, "\\u%04x", c);
        else fputc(c, f);
    }
    fputc('"', f);
}

static void jnum(FILE *f, double v, int prec)
{
    if (isnan(v) || isinf(v)) fputs("null", f);
    else fprintf(f, "%.*f", prec, v);
}

/* Close a report file; -1 if anything could not be written (disk full). */
static int close_file(FILE *f)
{
    int err = ferror(f);
    return fclose(f) || err ? -1 : 0;
}

static void step_label(const step_t *s, char *o, size_t n)
{
    if (s->test == T_MEM) snprintf(o, n, "%s %s %s", test_name[s->test], mode_name[s->mode], isa_name[s->isa]);
    else snprintf(o, n, "%s %s %s %s", test_name[s->test], mode_name[s->mode], isa_name[s->isa], s->ws);
}

static void fmt_bytes(size_t v, char *o, size_t n)
{
    if (v >= (1u << 30)) snprintf(o, n, "%.3g GiB", v / 1073741824.0);
    else if (v >= (1u << 20)) snprintf(o, n, "%.3g MiB", v / 1048576.0);
    else snprintf(o, n, "%zu KiB", v >> 10);
}

static void fmt_dur(double s, char *o, size_t n)
{
    int t = (int)(s + 0.5);
    if (t >= 3600) snprintf(o, n, "%dh %02dm %02ds", t / 3600, t / 60 % 60, t % 60);
    else if (t >= 60) snprintf(o, n, "%dm %02ds", t / 60, t % 60);
    else snprintf(o, n, "%ds", t);
}

/* ---------------------------------------------------------------- CSV */

static const char *cn(double v, int prec)   /* CSV number; a missing value is an empty field */
{
    static char b[16][32];   /* more slots than numbers in one fprintf() */
    static int k;
    k = (k + 1) % 16;
    if (isnan(v) || isinf(v)) b[k][0] = 0;
    else snprintf(b[k], sizeof b[k], "%.*f", prec, v);
    return b[k];
}

int write_csv(const char *prefix, const report_t *r)
{
    char p[1024];
    FILE *f;
    snprintf(p, sizeof p, "%s_summary.csv", prefix);
    if (!(f = fopen(p, "w"))) return -1;
    fprintf(f, "step,test,mode,isa,ws,ws_bytes_per_thread,threads,mem_threads,seconds,work_units,rate,rate_unit,mem_gbps,"
               "tmax_c,avg_freq_mhz,avg_pkg_w,errors,hw_errors,result\n");
    for (int i = 0; i < r->ndone; i++) {
        const result_t *x = &r->res[i];
        if (x->aborted < 0) continue;
        fprintf(f, "%d,%s,%s,%s,%s,%zu,%d,%d,%.1f,%llu,%.2f,%s,%s,%s,%s,%s,%llu,%llu,%s\n", i + 1,
                test_name[x->s.test], mode_name[x->s.mode], isa_name[x->s.isa], x->s.test == T_MEM ? "" : x->s.ws,
                x->ws_bytes, x->nthreads, x->nmem, x->elapsed, (unsigned long long)x->wu, x->rate, x->unit,
                x->nmem ? cn(x->mem_rate, 2) : "", cn(x->tmax, 1), cn(x->fcnt ? x->fsum / x->fcnt : NAN, 0),
                cn(x->pcnt ? x->psum / x->pcnt : NAN, 1),
                (unsigned long long)x->errors, (unsigned long long)x->hw_errors, step_result(x));
    }
    if (close_file(f)) return -1;
    snprintf(p, sizeof p, "%s_timeseries.csv", prefix);
    if (!(f = fopen(p, "w"))) return -1;
    fprintf(f, "t_s,step,t_cpu_c,t_ccd_max_c,t_dimm_max_c,freq_avg_mhz,freq_max_mhz,pkg_w,cores_w,rate,mem_gbps,errors,hw_errors\n");
    for (int i = 0; i < r->nsmp; i++) {
        const sample_t *s = &r->smp[i];
        fprintf(f, "%.1f,%d,%s,%s,%s,%s,%s,%s,%s,%s,%s,%llu,%llu\n", s->t, s->step + 1, cn(s->tcpu, 1), cn(s->tccd, 1),
                cn(s->tdimm, 1), cn(s->fav, 0), cn(s->fmax, 0), cn(s->pkg_w, 1), cn(s->core_w, 1), cn(s->rate, 2),
                cn(s->mem_rate, 2), (unsigned long long)s->errors, (unsigned long long)s->hw_errors);
    }
    if (close_file(f)) return -1;
    snprintf(p, sizeof p, "%s_errors.csv", prefix);
    if (!(f = fopen(p, "w"))) return -1;
    fprintf(f, "t_s,step,kind,cpu,message\n");
    for (int i = 0; i < r->nerr; i++) {
        const errrec_t *e = &r->err[i];
        fprintf(f, "%.1f,%d,%s,%d,\"", e->t, e->step + 1, e->kind, e->cpu);
        for (const char *c = e->msg; *c; c++) { if (*c == '"') fputc('"', f); fputc(*c, f); }
        fprintf(f, "\"\n");
    }
    return close_file(f);
}

/* ---------------------------------------------------------------- JSON */

int write_json(const char *path, const report_t *r)
{
    FILE *f = fopen(path, "w");
    if (!f) return -1;
    const sysinfo_t *si = r->si;
    fprintf(f, "{\n  \"program\": \"%s\",\n  \"version\": \"%s\",\n  \"started\": ", PROG_NAME, PROG_VERSION);
    jstr(f, r->started);
    fprintf(f, ",\n  \"command_line\": "); jstr(f, r->cmdline);
    fprintf(f, ",\n  \"note\": "); jstr(f, r->note);
    fprintf(f, ",\n  \"verdict\": "); jstr(f, r->verdict);
    fprintf(f, ",\n  \"exit_code\": %d,\n  \"duration_s\": %.1f,\n  \"errors\": %llu,\n  \"hw_errors\": %llu,\n", r->rc,
            r->total_s, (unsigned long long)r->err_total, (unsigned long long)r->hw_total);

    fprintf(f, "  \"system\": {\n    \"hostname\": "); jstr(f, si->hostname);
    fprintf(f, ",\n    \"kernel\": "); jstr(f, si->kernel);
    fprintf(f, ",\n    \"cpu\": "); jstr(f, si->brand);
    fprintf(f, ",\n    \"vendor\": "); jstr(f, si->vendor);
    fprintf(f, ",\n    \"family\": %d, \"model\": %d, \"stepping\": %d, \"hypervisor\": %s,\n", si->family, si->model,
            si->stepping, si->hypervisor ? "true" : "false");
    fprintf(f, "    \"logical_cpus\": %d, \"cores\": %d, \"l3_domains\": %d, \"smt\": %s, \"hybrid\": %s,\n", si->ncpu,
            si->ncores, si->ndom, si->smt_active ? "true" : "false", si->hybrid ? "true" : "false");
    fprintf(f, "    \"cache\": {\"l1d\": %zu, \"l2\": %zu, \"l2_shared_by\": %d, \"l3\": %zu, \"l3_instances\": %d, \"l3_shared_by\": %d, \"l3_total\": %zu},\n",
            si->l1d, si->l2, si->l2_share, si->l3, si->nl3, si->l3_share, si->l3_total);
    fprintf(f, "    \"isa\": {\"sse2\": %s, \"avx\": %s, \"fma3\": %s, \"avx2\": %s, \"avx512f\": %s, \"os_avx\": %s, \"os_avx512\": %s},\n",
            si->has_sse2 ? "true" : "false", si->has_avx ? "true" : "false", si->has_fma ? "true" : "false",
            si->has_avx2 ? "true" : "false", si->has_avx512f ? "true" : "false", si->os_avx ? "true" : "false",
            si->os_avx512 ? "true" : "false");
    fprintf(f, "    \"memory_total\": %llu, \"memory_available\": %llu, \"numa_nodes\": %d, \"numa_class\": ",
            (unsigned long long)si->mem_total, (unsigned long long)si->mem_avail, si->numa_nodes);
    jstr(f, si->numa_class);
    fprintf(f, ",\n    \"governor\": "); jstr(f, si->governor);
    fprintf(f, ", \"freq_driver\": "); jstr(f, si->freq_driver);
    fprintf(f, ", \"thp\": "); jstr(f, si->thp);
    fprintf(f, ",\n    \"dimms\": [");
    for (int i = 0; i < si->ndimm; i++) {
        const dimm_t *d = &si->dimm[i];
        fprintf(f, "%s\n      {\"locator\": ", i ? "," : ""); jstr(f, d->locator);
        fprintf(f, ", \"size_mb\": %d, \"type\": ", d->size_mb); jstr(f, d->type);
        fprintf(f, ", \"speed\": %d, \"configured_speed\": %d, \"rank\": %d, \"voltage_mv\": %d, \"manufacturer\": ",
                d->speed, d->cfg_speed, d->rank, d->voltage_mv);
        jstr(f, d->manuf);
        fprintf(f, ", \"part\": "); jstr(f, d->part);
        fprintf(f, "}");
    }
    fprintf(f, "%s],\n    \"sensors\": ", si->ndimm ? "\n    " : "");
    jstr(f, r->mc->desc);
    fprintf(f, ",\n    \"sensors_missing\": "); jstr(f, r->mc->missing);
    fprintf(f, "\n  },\n  \"calibration\": [");
    for (int i = 0; i < r->ncal; i++) {
        const calrec_t *c = &r->cal[i];
        fprintf(f, "%s\n    {\"isa\": \"%s\", \"memory_threads\": %d, \"points\": [", i ? "," : "", isa_name[c->isa], c->nsat);
        for (int k = 0; k < c->n; k++) fprintf(f, "%s[%d, %.2f]", k ? ", " : "", c->counts[k], c->bw[k]);
        fprintf(f, "]}");
    }
    fprintf(f, "%s],\n  \"steps\": [", r->ncal ? "\n  " : "");
    for (int i = 0; i < r->ndone; i++) {
        const result_t *x = &r->res[i];
        fprintf(f, "%s\n    {\"step\": %d, \"test\": \"%s\", \"mode\": \"%s\", \"isa\": \"%s\", \"ws\": ", i ? "," : "", i + 1,
                test_name[x->s.test], mode_name[x->s.mode], isa_name[x->s.isa]);
        jstr(f, x->s.test == T_MEM ? "" : x->s.ws);
        fprintf(f, ", \"ws_bytes_per_thread\": %zu, \"threads\": %d, \"memory_threads\": %d, \"t_start\": %.1f, \"t_end\": %.1f, "
                   "\"work_units\": %llu, \"rate\": ", x->ws_bytes, x->nthreads, x->nmem, x->t_start, x->t_end,
                (unsigned long long)x->wu);
        jnum(f, x->rate, 2);
        fprintf(f, ", \"rate_unit\": \"%s\", \"mem_gbps\": ", x->unit ? x->unit : "");
        jnum(f, x->mem_rate, 2);
        fprintf(f, ", \"tmax_c\": "); jnum(f, x->tmax, 1);
        fprintf(f, ", \"avg_freq_mhz\": "); jnum(f, x->fcnt ? x->fsum / x->fcnt : NAN, 0);
        fprintf(f, ", \"avg_pkg_w\": "); jnum(f, x->pcnt ? x->psum / x->pcnt : NAN, 1);
        fprintf(f, ", \"errors\": %llu, \"hw_errors\": %llu, \"result\": \"%s\"}", (unsigned long long)x->errors,
                (unsigned long long)x->hw_errors, step_result(x));
    }
    fprintf(f, "%s],\n  \"errors_per_cpu\": {", r->ndone ? "\n  " : "");
    int first = 1;
    for (int i = 0; i < MAXCPU; i++)
        if (r->err_cpu[i]) { fprintf(f, "%s\"%d\": %llu", first ? "" : ", ", i, (unsigned long long)r->err_cpu[i]); first = 0; }
    fprintf(f, "},\n  \"error_log\": [");
    for (int i = 0; i < r->nerr; i++) {
        const errrec_t *e = &r->err[i];
        fprintf(f, "%s\n    {\"t\": %.1f, \"step\": %d, \"kind\": \"%s\", \"cpu\": %d, \"message\": ", i ? "," : "", e->t,
                e->step + 1, e->kind, e->cpu);
        jstr(f, e->msg);
        fprintf(f, "}");
    }
    fprintf(f, "%s],\n  \"timeseries\": {\n    \"columns\": [\"t\", \"step\", \"t_cpu\", \"t_ccd_max\", \"t_dimm_max\", "
               "\"freq_avg\", \"freq_max\", \"pkg_w\", \"cores_w\", \"rate\", \"mem_gbps\", \"errors\", \"hw_errors\"],\n    \"rows\": [",
            r->nerr ? "\n  " : "");
    for (int i = 0; i < r->nsmp; i++) {
        const sample_t *s = &r->smp[i];
        fprintf(f, "%s\n      [%.1f, %d, ", i ? "," : "", s->t, s->step + 1);
        jnum(f, s->tcpu, 1); fputs(", ", f);
        jnum(f, s->tccd, 1); fputs(", ", f);
        jnum(f, s->tdimm, 1); fputs(", ", f);
        jnum(f, s->fav, 0); fputs(", ", f);
        jnum(f, s->fmax, 0); fputs(", ", f);
        jnum(f, s->pkg_w, 1); fputs(", ", f);
        jnum(f, s->core_w, 1); fputs(", ", f);
        jnum(f, s->rate, 2); fputs(", ", f);
        jnum(f, s->mem_rate, 2);
        fprintf(f, ", %llu, %llu]", (unsigned long long)s->errors, (unsigned long long)s->hw_errors);
    }
    fprintf(f, "\n    ]\n  }\n}\n");
    return close_file(f);
}

/* ---------------------------------------------------------------- HTML */

static const char *CSS =
    ":root{--bg:#f6f7f9;--card:#fff;--fg:#1d2330;--mut:#636b7a;--line:#e3e6eb;--grid:#eceef2;"
    "--pass:#1f8a4c;--pass-bg:#e5f4ea;--fail:#c62828;--fail-bg:#fdeaea;--warn:#a86400;--warn-bg:#fdf1dc;"
    "--s1:#2f6fdb;--s2:#d9772b;--s3:#7a52c7;--s4:#1f9a8a;--band:#f1f3f6;--bandfail:#fbe3e3}"
    "@media(prefers-color-scheme:dark){:root{--bg:#14171c;--card:#1c2027;--fg:#e6e8ec;--mut:#9aa2b1;--line:#2c323c;"
    "--grid:#262b34;--pass:#4cc27e;--pass-bg:#173123;--fail:#ff6b6b;--fail-bg:#3a1c1c;--warn:#f0a948;--warn-bg:#3a2c14;"
    "--s1:#6ea1ff;--s2:#f0a060;--s3:#b496ff;--s4:#4fd1c0;--band:#20252d;--bandfail:#3a2124}}"
    "*{box-sizing:border-box}body{margin:0;background:var(--bg);color:var(--fg);"
    "font:14px/1.5 system-ui,-apple-system,'Segoe UI',Roboto,sans-serif}"
    "main{max-width:1180px;margin:0 auto;padding:28px 20px 60px}"
    "h1{font-size:22px;margin:0}h2{font-size:16px;margin:0 0 12px}"
    ".mut{color:var(--mut)}.mono{font-family:ui-monospace,SFMono-Regular,Menlo,Consolas,monospace;font-size:12.5px}"
    "header{display:flex;gap:18px;align-items:center;margin-bottom:20px}"
    ".verdict{font-weight:700;font-size:18px;padding:10px 18px;border-radius:10px;letter-spacing:.03em}"
    ".v-pass{background:var(--pass-bg);color:var(--pass)}.v-fail{background:var(--fail-bg);color:var(--fail)}"
    ".v-warn{background:var(--warn-bg);color:var(--warn)}"
    "section{background:var(--card);border:1px solid var(--line);border-radius:12px;padding:18px 20px;margin:14px 0}"
    ".kpis{display:grid;grid-template-columns:repeat(auto-fit,minmax(150px,1fr));gap:10px;background:none;border:0;padding:0}"
    ".kpi{background:var(--card);border:1px solid var(--line);border-radius:12px;padding:12px 14px}"
    ".kpi b{display:block;font-size:22px;font-variant-numeric:tabular-nums}.kpi span{color:var(--mut);font-size:12px}"
    "table{border-collapse:collapse;width:100%;font-variant-numeric:tabular-nums}"
    "th,td{text-align:left;padding:6px 8px;border-bottom:1px solid var(--line);white-space:nowrap}"
    "th{color:var(--mut);font-weight:600;font-size:12px}td.r,th.r{text-align:right}"
    ".tag{display:inline-block;padding:1px 8px;border-radius:6px;font-weight:600;font-size:12px}"
    ".t-PASS{background:var(--pass-bg);color:var(--pass)}.t-FAIL{background:var(--fail-bg);color:var(--fail)}"
    ".t-ABORTED,.t-SKIPPED,.t-INCOMPLETE{background:var(--warn-bg);color:var(--warn)}"
    ".scroll{overflow-x:auto}.chart{margin:4px 0 18px}.chart h3{font-size:13px;margin:0 0 2px;font-weight:600}"
    ".legend{display:flex;gap:14px;font-size:12px;color:var(--mut);margin-bottom:2px}"
    ".legend i{display:inline-block;width:12px;height:3px;border-radius:2px;margin-right:5px;vertical-align:middle}"
    "svg{width:100%;height:auto;display:block}svg text{fill:var(--mut);font-size:11px}"
    ".grid{display:flex;flex-wrap:wrap;gap:4px}.cpu{width:46px;padding:4px 0;text-align:center;border-radius:6px;"
    "font-size:11px;background:var(--pass-bg);color:var(--pass)}.cpu.bad{background:var(--fail);color:#fff}"
    ".dom{margin:6px 0 10px}.dom>div:first-child{font-size:12px;color:var(--mut);margin-bottom:4px}"
    "dl{display:grid;grid-template-columns:180px 1fr;gap:4px 14px;margin:0}dt{color:var(--mut)}dd{margin:0}"
    ".note{background:var(--warn-bg);color:var(--warn);padding:8px 12px;border-radius:8px;margin-top:8px;font-size:13px}"
    "footer{color:var(--mut);font-size:12px;text-align:center;margin-top:24px}";

typedef struct { const char *name; const char *color; size_t off; } series_t;

static double sval(const sample_t *s, size_t off) { return *(const double *)((const char *)s + off); }

static double nice_step(double range)
{
    double raw = range / 4, mag = pow(10, floor(log10(raw))), n = raw / mag;
    return (n < 1.5 ? 1 : n < 3 ? 2 : n < 7 ? 5 : 10) * mag;
}

/* Time chart: step bands (red when the step had errors), data series and
 * optionally error markers. pct_of_step plots the rate as % of the step average.
 * Returns 0 if there is no data to draw. */
static int chart(FILE *f, const report_t *r, const char *title, const char *unit, const series_t *se, int ns,
                  int show_events, int pct_of_step)
{
    double ymin = INFINITY, ymax = -INFINITY;
    double *norm = NULL;
    if (pct_of_step) {   /* shows drops inside a step (throttling, interference) */
        norm = malloc(sizeof(double) * (size_t)(r->nsmp ? r->nsmp : 1));
        for (int i = 0; i < r->nsmp; i++) {
            int st = r->smp[i].step;
            double v = NAN;
            if (st >= 0 && st < r->ndone && r->res[st].rate > 0)
                v = 100.0 * r->smp[i].rate / r->res[st].rate;
            norm[i] = v;
        }
    }
    int any = 0;
    for (int i = 0; i < r->nsmp; i++)
        for (int k = 0; k < ns; k++) {
            double v = pct_of_step ? norm[i] : sval(&r->smp[i], se[k].off);
            if (isnan(v)) continue;
            any = 1;
            if (v < ymin) ymin = v;
            if (v > ymax) ymax = v;
        }
    if (!any) { free(norm); return 0; }
    if (pct_of_step) { if (ymax < 110) ymax = 110; if (ymin > 80) ymin = 80; }
    double pad = (ymax - ymin) * 0.08;
    if (pad < 1) pad = 1;   /* constant series: keep a sensible scale */
    ymin -= pad; ymax += pad;
    if (ymin < 0) ymin = 0;
    double st = nice_step(ymax - ymin);
    ymin = floor(ymin / st) * st;
    ymax = ceil(ymax / st) * st;

    const double W = 1000, H = 190, L = 52, R = 10, T = 18, B = 22;
    double T0 = 0, T1 = r->total_s > 1 ? r->total_s : 1;
#define X(t) (L + ((t) - T0) / (T1 - T0) * (W - L - R))
#define Y(v) (T + (ymax - (v)) / (ymax - ymin) * (H - T - B))
    fprintf(f, "<div class=chart><h3>%s</h3><div class=legend>", title);
    for (int k = 0; k < ns; k++) fprintf(f, "<span><i style='background:var(%s)'></i>%s</span>", se[k].color, se[k].name);
    fprintf(f, "</div><svg viewBox='0 0 %.0f %.0f' role=img aria-label='%s'>", W, H, title);
    for (int i = 0; i < r->ndone; i++) {
        const result_t *x = &r->res[i];
        if (x->aborted < 0) continue;
        int bad = x->errors || x->hw_errors;
        double x0 = X(x->t_start), x1 = X(x->t_end);
        char lab[96];
        step_label(&x->s, lab, sizeof lab);
        fprintf(f, "<rect x='%.1f' y='%.0f' width='%.1f' height='%.0f' fill='var(%s)' opacity='%s'><title>Step %d: %s – %s</title></rect>",
                x0, T, x1 - x0 > 0.5 ? x1 - x0 : 0.5, H - T - B, bad ? "--bandfail" : "--band", (i % 2 && !bad) ? "0.45" : "1",
                i + 1, lab, step_result(x));
        if (x1 - x0 > 16) fprintf(f, "<text x='%.1f' y='%.0f' text-anchor='middle'>%d</text>", (x0 + x1) / 2, T - 5, i + 1);
    }
    for (double v = ymin; v <= ymax + st / 2; v += st) {
        fprintf(f, "<line x1='%.0f' x2='%.0f' y1='%.1f' y2='%.1f' stroke='var(--grid)'/>", L, W - R, Y(v), Y(v));
        fprintf(f, "<text x='%.0f' y='%.1f' text-anchor='end' dy='4'>%g%s</text>", L - 6, Y(v), v, unit);
    }
    for (int k = 0; k < ns; k++) {
        int open = 0;
        for (int i = 0; i < r->nsmp; i++) {
            double v = pct_of_step ? norm[i] : sval(&r->smp[i], se[k].off);
            int brk = isnan(v) || (i > 0 && r->smp[i].step != r->smp[i - 1].step && pct_of_step);
            if (brk && open) { fputs("'/>", f); open = 0; }
            if (isnan(v)) continue;
            if (!open) {
                fprintf(f, "<polyline fill='none' stroke='var(%s)' stroke-width='1.6' stroke-linejoin='round' stroke-linecap='round' points='", se[k].color);
                fprintf(f, "%.1f,%.1f ", X(r->smp[i].t), Y(v));   /* doubled: a single sample shows as a dot */
                open = 1;
            }
            fprintf(f, "%.1f,%.1f ", X(r->smp[i].t), Y(v));
        }
        if (open) fputs("'/>", f);
    }
    if (show_events && r->nerr) {   /* error markers: short ticks at the top, at most one per pixel */
        static char used[2][1001];
        memset(used, 0, sizeof used);
        for (int i = 0; i < r->nerr; i++) {
            const errrec_t *e = &r->err[i];
            int hw = !strcmp(e->kind, "HW");
            int px = (int)X(e->t);
            if (px < 0 || px > 1000 || used[hw][px]) continue;
            used[hw][px] = 1;
            fprintf(f, "<line x1='%d' x2='%d' y1='%.0f' y2='%.0f' stroke='var(%s)' stroke-width='2'><title>", px, px, T,
                    T + 9, hw ? "--warn" : "--fail");
            esc(f, e->msg);
            fputs("</title></line>", f);
        }
    }
    /* x axis */
    double xs = nice_step(T1 - T0);
    if (xs < 1) xs = 1;
    for (double t = 0; t <= T1 + 0.01; t += xs) {
        char d[32];
        int ti = (int)t;
        if (T1 >= 120) snprintf(d, sizeof d, "%d:%02d", ti / 60, ti % 60); else snprintf(d, sizeof d, "%ds", ti);
        fprintf(f, "<text x='%.1f' y='%.0f' text-anchor='middle'>%s</text>", X(t), H - 6, d);
    }
    fputs("</svg></div>\n", f);
#undef X
#undef Y
    free(norm);
    return 1;
}

int write_html(const char *path, const report_t *r)
{
    FILE *f = fopen(path, "w");
    if (!f) return -1;
    const sysinfo_t *si = r->si;
    const char *vcls = !strncmp(r->verdict, "PASS", 4) ? "v-pass" : !strncmp(r->verdict, "FAIL", 4) ? "v-fail" : "v-warn";
    char vshort[16];
    snprintf(vshort, sizeof vshort, "%s", !strncmp(r->verdict, "PASS", 4) ? "PASS" : !strncmp(r->verdict, "FAIL", 4) ? "FAIL" : "INCOMPLETE");

    fprintf(f, "<!doctype html><html lang=en><head><meta charset=utf-8>"
               "<meta name=viewport content='width=device-width,initial-scale=1'><title>%s %s – ", PROG_NAME, vshort);
    esc(f, si->hostname);
    fprintf(f, "</title><style>%s</style></head><body><main>\n", CSS);

    /* header */
    char dur[32];
    fmt_dur(r->total_s, dur, sizeof dur);
    fprintf(f, "<header><div class='verdict %s'>%s</div><div><h1>Stability test report</h1><div class=mut>", vcls, vshort);
    esc(f, si->hostname);
    fputs(" · ", f);
    esc(f, si->brand);
    fprintf(f, " · %s · %s · %s %s</div></div></header>\n", r->started, dur, PROG_NAME, PROG_VERSION);
    if (strncmp(r->verdict, "PASS", 4)) {
        fputs("<section><b>", f);
        esc(f, r->verdict);
        fputs("</b></section>\n", f);
    }
    if (r->note[0]) {
        fputs("<section><h2>Note</h2>", f);
        esc(f, r->note);
        fputs("</section>\n", f);
    }

    /* key figures */
    int npass = 0, nrun = 0;
    double tmax = NAN, pmax = NAN, dmax = NAN;
    for (int i = 0; i < r->ndone; i++) {
        if (r->res[i].aborted < 0) continue;
        nrun++;
        if (!strcmp(step_result(&r->res[i]), "PASS")) npass++;
    }
    for (int i = 0; i < r->nsmp; i++) {
        if (!isnan(r->smp[i].tcpu) && (isnan(tmax) || r->smp[i].tcpu > tmax)) tmax = r->smp[i].tcpu;
        if (!isnan(r->smp[i].pkg_w) && (isnan(pmax) || r->smp[i].pkg_w > pmax)) pmax = r->smp[i].pkg_w;
        if (!isnan(r->smp[i].tdimm) && (isnan(dmax) || r->smp[i].tdimm > dmax)) dmax = r->smp[i].tdimm;
    }
    fprintf(f, "<section class=kpis>"
               "<div class=kpi><b>%d / %d</b><span>steps passed</span></div>"
               "<div class=kpi><b style='color:var(%s)'>%llu</b><span>computation / data errors</span></div>"
               "<div class=kpi><b style='color:var(%s)'>%llu</b><span>hardware errors (MCE/EDAC)%s</span></div>",
            npass, nrun, r->err_total ? "--fail" : "--fg", (unsigned long long)r->err_total, r->hw_total ? "--fail" : "--fg",
            (unsigned long long)r->hw_total, r->mc->has_kmsg || r->mc->has_edac ? "" : " – not monitored");
    if (!isnan(tmax)) fprintf(f, "<div class=kpi><b>%.1f °C</b><span>max %s</span></div>", tmax, r->mc->tcpu_label);
    if (!isnan(dmax)) fprintf(f, "<div class=kpi><b>%.1f °C</b><span>max DIMM</span></div>", dmax);
    if (!isnan(pmax)) fprintf(f, "<div class=kpi><b>%.0f W</b><span>max package power</span></div>", pmax);
    fprintf(f, "<div class=kpi><b>%s</b><span>duration</span></div></section>\n", dur);

    /* results table */
    fputs("<section><h2>Results</h2><div class=scroll><table><tr><th>#</th><th>test</th><th>mode</th><th>ISA</th>"
          "<th>working set</th><th class=r>threads</th><th class=r>throughput</th><th class=r>max temp</th>"
          "<th class=r>avg freq</th><th class=r>avg power</th><th class=r>errors</th><th>result</th></tr>\n", f);
    for (int i = 0; i < r->ndone; i++) {
        const result_t *x = &r->res[i];
        if (x->aborted < 0) continue;
        char ws[128], b[32];
        fmt_bytes(x->ws_bytes, b, sizeof b);
        if (x->s.test == T_MEM) snprintf(ws, sizeof ws, "%s / thread", b);
        else snprintf(ws, sizeof ws, "%s (%s / thread)", x->s.ws, b);
        fprintf(f, "<tr><td>%d</td><td>%s</td><td>%s</td><td>%s</td><td>%s</td><td class=r>%d", i + 1, test_name[x->s.test],
                mode_name[x->s.mode], isa_name[x->s.isa], ws, x->nthreads);
        if (x->nmem) fprintf(f, " <span class=mut>(%d mem)</span>", x->nmem);
        fprintf(f, "</td><td class=r>%.1f %s", x->rate, x->unit ? x->unit : "");
        if (x->nmem) fprintf(f, "<br><span class=mut>+ %.1f GB/s RAM</span>", x->mem_rate);
        fprintf(f, "</td><td class=r>");
        if (!isnan(x->tmax)) fprintf(f, "%.1f °C", x->tmax); else fputs("–", f);
        fputs("</td><td class=r>", f);
        if (x->fcnt) fprintf(f, "%.2f GHz", x->fsum / x->fcnt / 1000); else fputs("–", f);
        fputs("</td><td class=r>", f);
        if (x->pcnt) fprintf(f, "%.0f W", x->psum / x->pcnt); else fputs("–", f);
        fprintf(f, "</td><td class=r>%llu", (unsigned long long)x->errors);
        if (x->hw_errors) fprintf(f, " + %llu HW", (unsigned long long)x->hw_errors);
        fprintf(f, "</td><td><span class='tag t-%s'>%s</span></td></tr>\n", step_result(x), step_result(x));
    }
    fputs("</table></div></section>\n", f);

    /* charts */
    fputs("<section><h2>Timeline</h2><div class=mut style='margin-bottom:8px;font-size:12px'>Shaded bands are test steps "
          "(hover for details, red = step with errors); red ticks at the top of the first chart mark errors.</div>\n", f);
    series_t tsr[3];
    int nt = 0;
    tsr[nt++] = (series_t){ r->mc->tcpu_label, "--s2", offsetof(sample_t, tcpu) };
    if (r->mc->n_tccd) tsr[nt++] = (series_t){ "CCD / core max", "--s3", offsetof(sample_t, tccd) };
    if (r->mc->n_tdimm) tsr[nt++] = (series_t){ "DIMM max", "--s4", offsetof(sample_t, tdimm) };
    int ev = !chart(f, r, "Temperature", "°", tsr, nt, 1, 0);   /* error markers go to the first chart with data */
    series_t fs[2] = { { "average", "--s1", offsetof(sample_t, fav) }, { "max", "--s3", offsetof(sample_t, fmax) } };
    if (chart(f, r, r->mc->has_msr ? "Effective frequency of loaded CPUs (MHz)" : "Frequency of loaded CPUs (MHz, cpufreq)", "", fs, 2, ev, 0)) ev = 0;
    if (r->mc->has_rapl || r->mc->has_core_energy) {
        series_t ps[2];
        int np = 0;
        if (r->mc->has_rapl) ps[np++] = (series_t){ "package", "--s2", offsetof(sample_t, pkg_w) };
        if (r->mc->has_core_energy) ps[np++] = (series_t){ "cores", "--s1", offsetof(sample_t, core_w) };
        if (chart(f, r, "Power (W)", "", ps, np, ev, 0)) ev = 0;
    }
    series_t rs[1] = { { "throughput vs. step average", "--s4", offsetof(sample_t, rate) } };
    chart(f, r, "Throughput, % of step average (drops = throttling or interference)", "%", rs, 1, ev, 1);
    fputs("</section>\n", f);

    /* errors per CPU */
    fputs("<section><h2>Errors per CPU</h2>", f);
    for (int d = 0; d < si->ndom; d++) {
        fprintf(f, "<div class=dom><div>L3 domain %d</div><div class=grid>", d);
        for (int k = 0; k < si->ncpu; k++) {
            int cpu = si->cpus[k];
            if (si->dom_of[cpu] != d) continue;
            uint64_t e = r->err_cpu[cpu];
            fprintf(f, "<div class='cpu%s' title='CPU %d, core %d%s: %llu error(s)'>%d%s<br>%llu</div>", e ? " bad" : "", cpu,
                    si->core_of[cpu], si->ctype[cpu] == 'E' ? " (E)" : si->ctype[cpu] == 'P' ? " (P)" : "",
                    (unsigned long long)e, cpu, si->ctype[cpu] == 'E' ? "e" : "", (unsigned long long)e);
        }
        fputs("</div></div>", f);
    }
    fputs("<div class=mut style='font-size:12px'>Box = logical CPU (number), value = errors detected on it. "
          "Data-transfer errors are attributed to the reading CPU.</div></section>\n", f);

    /* error log */
    if (r->nerr) {
        fprintf(f, "<section><h2>Error log</h2><div class=scroll><table><tr><th class=r>time</th><th>step</th><th>kind</th>"
                   "<th class=r>CPU</th><th>message</th></tr>\n");
        for (int i = 0; i < r->nerr && i < 1000; i++) {
            const errrec_t *e = &r->err[i];
            char cs[16] = "–", ss[16] = "–";
            if (e->cpu >= 0) snprintf(cs, sizeof cs, "%d", e->cpu);
            if (e->step >= 0) snprintf(ss, sizeof ss, "%d", e->step + 1);
            fprintf(f, "<tr><td class=r>%.1fs</td><td>%s</td><td>%s</td><td class=r>%s</td><td class=mono>", e->t, ss,
                    e->kind, cs);
            esc(f, e->msg);
            fputs("</td></tr>\n", f);
        }
        if (r->nerr >= 1000) fputs("<tr><td colspan=5 class=mut>… truncated, see JSON/CSV</td></tr>", f);
        fputs("</table></div></section>\n", f);
    }

    /* hardware errors */
    fputs("<section><h2>Hardware error monitoring</h2>", f);
    if (r->hw_total) fprintf(f, "<p><b style='color:var(--fail)'>%llu hardware error event(s) reported by the kernel</b> – "
                                "see the error log above (kind HW).</p>", (unsigned long long)r->hw_total);
    else fputs("<p>No machine-check or EDAC events during the test.</p>", f);
    if (!r->mc->has_kmsg) fputs("<div class=note>The kernel log was not readable, so machine-check exceptions (MCE) were "
                                "<b>not</b> monitored. Run as root to enable it.</div>", f);
    fputs("</section>\n", f);

    /* calibration */
    if (r->ncal) {
        fputs("<section><h2>Memory bandwidth calibration</h2><div class=mut style='font-size:12px;margin-bottom:8px'>"
              "Read bandwidth vs. number of memory threads (remaining threads compute in L2). The smallest count reaching "
              "95&nbsp;% of the maximum loads memory in the <i>fpu mt ram</i> steps.</div><div class=scroll><table><tr><th>ISA</th>", f);
        int maxn = 0;
        for (int i = 0; i < r->ncal; i++) if (r->cal[i].n > maxn) maxn = r->cal[i].n;
        const calrec_t *c0 = &r->cal[0];
        for (int k = 0; k < c0->n; k++) fprintf(f, "<th class=r>%d</th>", c0->counts[k]);
        fputs("<th class=r>chosen</th></tr>", f);
        for (int i = 0; i < r->ncal; i++) {
            const calrec_t *c = &r->cal[i];
            fprintf(f, "<tr><td>%s</td>", isa_name[c->isa]);
            for (int k = 0; k < c->n; k++)
                fprintf(f, "<td class=r%s>%.1f</td>", c->counts[k] == c->nsat ? " style='font-weight:700'" : "", c->bw[k]);
            fprintf(f, "<td class=r>%d</td></tr>", c->nsat);
        }
        fputs("</table></div><div class=mut style='font-size:12px'>GB/s per thread count.</div></section>\n", f);
    }

    /* system */
    char a[32], b[32], c[32];
    fmt_bytes(si->l1d, a, sizeof a); fmt_bytes(si->l2, b, sizeof b); fmt_bytes(si->l3, c, sizeof c);
    fputs("<section><h2>System</h2><dl>", f);
    fputs("<dt>CPU</dt><dd>", f); esc(f, si->brand);
    fprintf(f, " <span class=mut>(%s, family %d, model %d, stepping %d)</span></dd>", si->vendor, si->family, si->model, si->stepping);
    fprintf(f, "<dt>Topology</dt><dd>%d logical CPUs, %d cores, %d L3 domain(s), SMT %s%s</dd>", si->ncpu, si->ncores,
            si->ndom, si->smt_active ? "on" : "off", si->hybrid ? ", hybrid (P/E cores)" : "");
    fprintf(f, "<dt>Cache</dt><dd>L1d %s / core, L2 %s (shared by %d), L3 %s × %d (shared by %d)</dd>", a, b, si->l2_share,
            c, si->nl3, si->l3_share);
    if (si->l3_total != si->l3 * (size_t)si->nl3) {
        fmt_bytes(si->l3_total, a, sizeof a);
        fmt_bytes(si->l3_min, b, sizeof b);
        fprintf(f, "<dt></dt><dd>L3 sizes differ: %s in total, smallest %s</dd>", a, b);
    }
    fprintf(f, "<dt>Instruction sets</dt><dd>SSE2 %s · AVX %s · FMA3 %s · AVX2 %s · AVX-512F %s (OS: AVX %s, AVX-512 %s)</dd>",
            si->has_sse2 ? "✓" : "✗", si->has_avx ? "✓" : "✗", si->has_fma ? "✓" : "✗", si->has_avx2 ? "✓" : "✗",
            si->has_avx512f ? "✓" : "✗", si->os_avx ? "✓" : "✗", si->os_avx512 ? "✓" : "✗");
    fprintf(f, "<dt>Memory</dt><dd>%.1f GiB total, %d NUMA node(s) – %s</dd>", si->mem_total / 1073741824.0, si->numa_nodes,
            si->numa_class);
    if (si->ndimm) {
        fputs("<dt>DIMMs</dt><dd>", f);
        for (int i = 0; i < si->ndimm; i++) {
            const dimm_t *d = &si->dimm[i];
            esc(f, d->locator);
            fprintf(f, ": %d GB %s, %d MT/s (configured %d MT/s), rank %d", d->size_mb / 1024, d->type, d->speed, d->cfg_speed, d->rank);
            if (d->voltage_mv) fprintf(f, ", %.2f V", d->voltage_mv / 1000.0);
            fputs(" – ", f); esc(f, d->manuf); fputs(" ", f); esc(f, d->part);
            fputs("<br>", f);
        }
        fputs("</dd>", f);
    }
    fputs("<dt>Kernel</dt><dd>", f); esc(f, si->kernel); fputs("</dd>", f);
    fputs("<dt>Frequency governor</dt><dd>", f); esc(f, si->governor[0] ? si->governor : "n/a");
    fputs(" (", f); esc(f, si->freq_driver[0] ? si->freq_driver : "n/a"); fputs(")</dd>", f);
    fputs("<dt>Transparent huge pages</dt><dd>", f); esc(f, si->thp[0] ? si->thp : "n/a"); fputs("</dd>", f);
    fputs("<dt>Sensors</dt><dd>", f); esc(f, r->mc->desc); fputs("</dd>", f);
    if (r->mc->missing[0]) { fputs("<dt>Not available</dt><dd class=mut>", f); esc(f, r->mc->missing); fputs("</dd>", f); }
    fputs("</dl></section>\n", f);

    fputs("<section><h2>Configuration</h2><div class=mono>", f);
    esc(f, r->cmdline);
    fputs("</div></section>\n", f);
    fprintf(f, "<footer>Generated by %s %s · computation results are verified bit-exactly against a reference</footer>"
               "</main></body></html>\n", PROG_NAME, PROG_VERSION);
    return close_file(f);
}
