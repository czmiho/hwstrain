// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Michal Kwolek

#define _GNU_SOURCE
#include "util.h"
#include <math.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

double now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

/* Large buffers are 2 MiB aligned and advised for transparent huge pages:
 * fewer TLB misses means the memory tests really stress DRAM, not page walks. */
void *big_alloc(size_t n)
{
    void *p;
    size_t al = n >= (4u << 20) ? (2u << 20) : 64;
    size_t sz = (n + al - 1) / al * al;
    if (posix_memalign(&p, al, sz)) {
        fprintf(stderr, "out of memory allocating %zu bytes\n", sz);
        exit(4);
    }
    if (al > 64) madvise(p, sz, MADV_HUGEPAGE);
    return p;
}

void start_thread(pthread_t *th, void *(*fn)(void *), void *arg)
{
    int e = pthread_create(th, NULL, fn, arg);
    if (e) {
        fprintf(stderr, "\ncannot create a thread: %s (check the process / thread limits)\n", strerror(e));
        exit(4);
    }
}

void interleave_numa(void *p, size_t n)
{
    unsigned long nodes = ~0ul;   /* the kernel ignores nodes without memory */
    syscall(SYS_mbind, p, n, 3 /* MPOL_INTERLEAVE */, &nodes, 8 * sizeof nodes + 1, 0);
}

void pin_self(int cpu)
{
    cpu_set_t s;
    CPU_ZERO(&s);
    CPU_SET(cpu, &s);
    pthread_setaffinity_np(pthread_self(), sizeof s, &s);
}

int read_str(const char *path, char *buf, size_t n)
{
    FILE *f = fopen(path, "r");
    if (!f) return -1;
    size_t r = fread(buf, 1, n - 1, f);
    fclose(f);
    buf[r] = 0;
    while (r && (buf[r - 1] == '\n' || buf[r - 1] == ' ')) buf[--r] = 0;
    return 0;
}

double read_num(const char *path)
{
    char b[64];
    if (read_str(path, b, sizeof b) || !b[0]) return NAN;
    return atof(b);
}

int parse_cpulist(const char *s, int *out, int max)
{
    int n = 0;
    while (*s) {
        char *e;
        long a = strtol(s, &e, 10), b = a;
        if (e == s) break;
        s = e;
        if (*s == '-') { s++; b = strtol(s, &e, 10); s = e; }
        for (long i = a; i <= b && n < max; i++) out[n++] = (int)i;
        if (*s == ',') s++;
        else break;
    }
    return n;
}

size_t parse_size(const char *s, uint64_t avail)
{
    char *e;
    double v = strtod(s, &e);
    if (e == s) return 0;
    switch (*e) {
    case 'k': case 'K': v *= 1024; e++; break;
    case 'm': case 'M': v *= 1048576; e++; break;
    case 'g': case 'G': v *= 1073741824.0; e++; break;
    case 't': case 'T': v *= 1099511627776.0; e++; break;
    case '%': v = v / 100.0 * (double)avail; e++; break;
    }
    return !*e && v >= 1 && v < 1e18 ? (size_t)v : 0;
}

double parse_time(const char *s)
{
    char *e;
    double v = strtod(s, &e);
    if (e == s) return -1;
    switch (*e) {
    case 's': case 'S': e++; break;
    case 'm': case 'M': v *= 60; e++; break;
    case 'h': case 'H': v *= 3600; e++; break;
    }
    return !*e && v > 0 && v < 1e9 ? v : -1;
}

void fmt_size(size_t v, char *o, size_t n)
{
    if (v >= (1u << 30)) snprintf(o, n, "%.3gG", v / 1073741824.0);
    else if (v >= (1u << 20)) snprintf(o, n, "%.3gM", v / 1048576.0);
    else snprintf(o, n, "%zuK", v >> 10);
}
