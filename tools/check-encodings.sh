#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Michal Kwolek
#
# Verify that each kernel variant only uses instructions of its own ISA level,
# judged by the first byte of the machine code (unambiguous in 64-bit mode):
#   *_sse    no VEX (C4, C5) and no EVEX (62)
#   *_avx2   no EVEX (62)
# A violation would assemble fine but crash with SIGILL on older CPUs.
set -eu
obj=${1:-build/kernels.o}
dis=$(objdump -d -M intel --insn-width=16 "$obj")
fail=0

# check VARIANT FORBIDDEN_FIRST_BYTES
check() {
    # local labels (.loop) start a new objdump section of the same function
    code=$(printf '%s\n' "$dis" | awk -v pat="_$1([.][A-Za-z_]+)?>:\$" '/^[0-9a-f]+ <.*>:/{f = ($2 ~ pat)} f')
    n=$(printf '%s\n' "$code" | grep -cE "_$1>:\$" || true)
    if [ "$n" -ne 4 ]; then echo "expected 4 kernels *_$1, found $n"; fail=1; fi
    bad=$(printf '%s\n' "$code" | awk -v b="^($2)\$" '/^ / && $2 ~ b')
    if [ -n "$bad" ]; then echo "*_$1 contains instructions of a newer ISA:"; echo "$bad"; fail=1; fi
}
check sse 'c4|c5|62'
check avx2 '62'

[ $fail -eq 0 ] && echo "instruction encodings OK"
exit $fail
