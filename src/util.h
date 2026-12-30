// SPDX-License-Identifier: GPL-2.0-or-later
// Copyright (C) 2026 Michal Kwolek
//
// Small helpers shared by all modules.

#ifndef UTIL_H
#define UTIL_H

#include <pthread.h>
#include <stddef.h>
#include <stdint.h>

#define MAXCPU 1024

double now(void);                                   /* CLOCK_MONOTONIC in seconds */
void *big_alloc(size_t n);                          /* aligned, THP-advised; exits on failure */
void start_thread(pthread_t *th, void *(*fn)(void *), void *arg);   /* exits on failure */
void interleave_numa(void *p, size_t n);            /* spread untouched pages over all NUMA nodes */
void pin_self(int cpu);                             /* pin the calling thread to one CPU */

int read_str(const char *path, char *buf, size_t n); /* read a small sysfs file, trimmed; 0 = ok */
double read_num(const char *path);                  /* number from a sysfs file or NAN */
int parse_cpulist(const char *s, int *out, int max); /* "0-3,8" -> {0,1,2,3,8} */

size_t parse_size(const char *s, uint64_t avail);   /* "64K", "2G", "25%" (of avail); 0 = invalid */
double parse_time(const char *s);                   /* "90", "90s", "5m", "2h"; -1 = invalid */
void fmt_size(size_t v, char *out, size_t n);       /* 1536K -> "1.5M" */

#endif
