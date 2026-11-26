#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# Copyright (C) 2026 Michal Kwolek
#
# Verify that each kernel variant only uses instructions of its own ISA level:
#   *_sse    no VEX/EVEX instructions (mnemonics starting with 'v')
#   *_avx2   no EVEX: no zmm, no xmm/ymm16-31, no EVEX-only mnemonics
# A violation would assemble fine but crash with SIGILL on older CPUs.
set -eu
obj=${1:-build/kernels.o}
dis=$(objdump -d -M intel --no-show-raw-insn "$obj")
fail=0
fn() { printf '%s\n' "$dis" | awk -v pat="$1" '/^[0-9a-f]+ <.*>:/{f = ($2 ~ pat)} f && /^ /'; }

bad=$(fn '_sse([.][A-Za-z_]+)?>:$' | awk '{print $2}' | grep '^v' || true)
if [ -n "$bad" ]; then echo "SSE variants contain AVX instructions:"; echo "$bad" | sort -u; fail=1; fi

bad=$(fn '_avx2([.][A-Za-z_]+)?>:$' | grep -E 'zmm|[xy]mm(1[6-9]|2[0-9]|3[01])|vpxorq|vporq|vpandq|vmovdqu64|vmovdqa64|vpternlog|\{' || true)
if [ -n "$bad" ]; then echo "AVX2 variants contain EVEX (AVX-512) instructions:"; echo "$bad"; fail=1; fi

[ $fail -eq 0 ] && echo "instruction encodings OK"
exit $fail
