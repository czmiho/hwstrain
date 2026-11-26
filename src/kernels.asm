; SPDX-License-Identifier: GPL-2.0-or-later
; Copyright (C) 2026 Michal Kwolek
;
; SIMD stress kernels (NASM, x86-64 System V ABI). Each kernel is written once
; as a macro and instantiated for SSE2, AVX2(+FMA3) and AVX-512F. The exact
; semantics are documented in arch.h; reference.c contains bit-exact C models
; that `selftest` checks the assembly against.
;
; Only caller-saved registers are used (rax, rcx, rdx, rsi, rdi, r8-r11 and
; all vector registers), so no prologue/epilogue is needed.
;
; Encoding note: the AVX2 variants must use VEX-encoded instructions only.
; EVEX forms such as `vpxorq ymm` assemble fine but need AVX-512VL and would
; raise SIGILL on AVX2-only CPUs - hence the VXOR/VOR helpers below.

default rel

section .rodata
align 64
idx8:   dq 0, 1, 2, 3, 4, 5, 6, 7     ; initial word index per lane
c8:     dq 8                           ; index increment, AVX-512
c4:     dq 4                           ; index increment, AVX2
align 16
c2:     dq 2, 2                        ; index increment, SSE
k32x2:  dq 0xF83F6E2B, 0xF83F6E2B      ; int_mix multiplier (low 32 bits used)

section .text

; ---------------------------------------------------------------------------
; Per-ISA parameters. Invoke ISA_SSE / ISA_AVX2 / ISA_AVX512 before
; instantiating kernels; V(n) then names vector register n of that width.
;   VB    vector size in bytes
;   NCH   independent dependency chains (one vector register each),
;         so a kernel has L = NCH * VB / 8 lanes
;   VEX   1 = three-operand AVX encoding, 0 = legacy SSE
; ---------------------------------------------------------------------------
%define V(n) VP %+ n

%macro ISA_SSE 0
  %undef VP
  %define VP xmm
  %assign VB 16
  %assign NCH 12              ; xmm0-11 state, xmm12-15 checksums / temporaries
  %assign VEX 0
%endmacro
%macro ISA_AVX2 0
  %undef VP
  %define VP ymm
  %assign VB 32
  %assign NCH 12              ; ymm0-11 state, ymm12-15 checksums / temporaries
  %assign VEX 1
%endmacro
%macro ISA_AVX512 0
  %undef VP
  %define VP zmm
  %assign VB 64
  %assign NCH 28              ; zmm0-27 state, zmm28-31 checksums / temporaries
  %assign VEX 1
%endmacro

; vector moves of the current width: VMOVU unaligned (load or store), VSTOREA aligned store
%macro VMOVU 2
  %if VB == 16
        movdqu  %1, %2
  %elif VB == 32
        vmovdqu %1, %2
  %else
        vmovdqu64 %1, %2
  %endif
%endmacro
%macro VSTOREA 2
  %if VB == 16
        movdqa  %1, %2
  %elif VB == 32
        vmovdqa %1, %2
  %else
        vmovdqa64 %1, %2
  %endif
%endmacro

; three-operand integer xor / or (VEX for ymm, EVEX only for zmm)
%macro VXOR 3
  %if VB == 64
        vpxorq  %1, %2, %3
  %else
        vpxor   %1, %2, %3
  %endif
%endmacro
%macro VOR 3
  %if VB == 64
        vporq   %1, %2, %3
  %else
        vpor    %1, %2, %3
  %endif
%endmacro

; ===========================================================================
; fpu_chaos_<isa>(double *state, const double *buf, size_t n, size_t pos, size_t steps)
;   rdi = state: x[L] followed by four checksum vectors
;   rsi = buf, rdx = n (doubles, multiple of L), rcx = pos, r8 = steps
;
; Per step and chain j:  x_j = x_j*x_j - c_j ; acc[j%4] += bits(x_j)   (twice)
; The chaotic map amplifies any wrong result; the integer checksum makes sure a
; wrong intermediate value is never lost to rounding in a later step.
; ===========================================================================
%macro FPU_CHAOS 1
global fpu_chaos_%1
fpu_chaos_%1:
%assign i 0
%rep NCH+4                                  ; x chains + 4 checksum vectors
        VMOVU   V(i), [rdi + i*VB]
%assign i i+1
%endrep
        lea     r9, [rsi + rcx*8]           ; current position in buf
        lea     r10, [rsi + rdx*8]          ; end of buf
        test    r8, r8
        jz      .done
.loop:
%rep 2
  %assign i 0
  %rep NCH
    %if VEX
        vfmsub213pd V(i), V(i), [r9 + i*VB] ; x = x*x - c, single rounding
    %else
        mulpd   V(i), V(i)                  ; SSE: two roundings
        subpd   V(i), [r9 + i*VB]
    %endif
  %assign i i+1
  %endrep
  %assign i 0
  %rep NCH
    %assign r NCH + (i % 4)
    %if VEX
        vpaddq  V(r), V(r), V(i)            ; checksum of the raw bits of x
    %else
        paddq   V(r), V(i)
    %endif
  %assign i i+1
  %endrep
%endrep
        add     r9, NCH*VB
        cmp     r9, r10
        jb      .nowrap
        mov     r9, rsi
.nowrap:
        dec     r8
        jnz     .loop
.done:
%assign i 0
%rep NCH+4
        VMOVU    [rdi + i*VB], V(i)
%assign i i+1
%endrep
%if VEX
        vzeroupper
%endif
        ret
%endmacro

; ===========================================================================
; int_mix_<isa>(uint64_t *state, const uint64_t *buf, size_t n, size_t pos,
;               size_t steps, uint64_t mask)
;   rdi = state: x[L] followed by the scalar chain r
;   rsi = buf, rdx = n (multiple of L), rcx = pos, r8 = steps, r9 = mask
;
; Scalar chain (once per step): r = r*K64; r ^= r>>29; r += buf[r & mask]; ror 17
; Vector lanes: x ^= buf[pos+l]; x = lo32(x)*K32 + hi32(x); x ^= x<<13
; Multiply-with-carry + xorshift is (almost) a bijection, so a flipped bit
; propagates to the final state instead of being absorbed.
; ===========================================================================
%macro INT_MIX 1
global int_mix_%1
int_mix_%1:
%assign i 0
%rep NCH
        VMOVU   V(i), [rdi + i*VB]
%assign i i+1
%endrep
        mov     rax, [rdi + NCH*VB]         ; scalar chain r
%assign K NCH+3                             ; multiplier register
%if VEX
        vpbroadcastq V(K), [k32x2]
%else
        movdqa  V(K), [k32x2]
%endif
        lea     r10, [rsi + rcx*8]          ; current position in buf
        lea     r11, [rsi + rdx*8]          ; end of buf
        mov     rdx, 0x9E3779B97F4A7C15     ; rdx/rcx are free from here on
        test    r8, r8
        jz      .done
.loop:
        imul    rax, rdx                    ; scalar chain
        mov     rcx, rax
        shr     rcx, 29
        xor     rax, rcx
        mov     rcx, rax
        and     rcx, r9
        add     rax, [rsi + rcx*8]          ; data-dependent load
        ror     rax, 17
%assign i 0
%rep NCH
  %assign T NCH + 1 + (i % 2)               ; alternate two temporaries
  %if VEX
        VXOR    V(i), V(i), [r10 + i*VB]
        vpsrlq  V(T), V(i), 32
        vpmuludq V(i), V(i), V(K)
        vpaddq  V(i), V(i), V(T)
        vpsllq  V(T), V(i), 13
        VXOR    V(i), V(i), V(T)
  %else
        pxor    V(i), [r10 + i*VB]
        movdqa  V(T), V(i)
        psrlq   V(T), 32
        pmuludq V(i), V(K)
        paddq   V(i), V(T)
        movdqa  V(T), V(i)
        psllq   V(T), 13
        pxor    V(i), V(T)
  %endif
%assign i i+1
%endrep
        add     r10, NCH*VB
        cmp     r10, r11
        jb      .nowrap
        mov     r10, rsi
.nowrap:
        dec     r8
        jnz     .loop
.done:
%assign i 0
%rep NCH
        VMOVU   [rdi + i*VB], V(i)
%assign i i+1
%endrep
        mov     [rdi + NCH*VB], rax
%if VEX
        vzeroupper
%endif
        ret
%endmacro

; ===========================================================================
; pat_fill_<isa>(uint64_t *dst, size_t nwords, const uint64_t *base, uint64_t key)
;   dst[i] = base[i & 511] ^ key ^ i
; pat_verify_<isa>(const uint64_t *src, size_t nwords, const uint64_t *base, uint64_t key)
;   returns OR over all (src[i] ^ expected); 0 means the data is intact
;
; rdi = dst/src (64-byte aligned), rsi = nwords (multiple of 512),
; rdx = base (512 words = 4 KiB, stays in L1), rcx = key
; KEY = broadcast key, IDX = per-lane word index, INC = index step,
; ACC = error accumulator (verify only). Unrolled 4x.
; ===========================================================================
%macro PAT_SETUP 0
  %if VB == 64
    %define KEY zmm16
    %define IDX zmm17
    %define INC zmm18
    %define ACC zmm20
        vpbroadcastq KEY, rcx
        vmovdqa64 IDX, [idx8]
        vpbroadcastq INC, [c8]
  %elif VB == 32
    %define KEY ymm8
    %define IDX ymm9
    %define INC ymm10
    %define ACC ymm12
        vmovq   xmm8, rcx
        vpbroadcastq KEY, xmm8
        vmovdqa IDX, [idx8]
        vpbroadcastq INC, [c4]
  %else
    %define KEY xmm8
    %define IDX xmm9
    %define INC xmm10
    %define ACC xmm12
        movq    KEY, rcx
        punpcklqdq KEY, KEY
        movdqa  IDX, [idx8]
        movdqa  INC, [c2]
  %endif
%endmacro

%macro PAT_FILL 1
global pat_fill_%1
pat_fill_%1:
        PAT_SETUP
        shr     rsi, 9                      ; number of 4 KiB blocks
        jz      .done
.block:
        xor     eax, eax                    ; byte offset inside the block
.inner:
%assign j 0
%rep 4
  %if VEX
        VXOR    V(j), KEY, [rdx + rax + j*VB]
        VXOR    V(j), V(j), IDX
        vpaddq  IDX, IDX, INC
  %else
        movdqa  V(j), [rdx + rax + j*VB]
        pxor    V(j), KEY
        pxor    V(j), IDX
        paddq   IDX, INC
  %endif
        VSTOREA [rdi + rax + j*VB], V(j)
%assign j j+1
%endrep
        add     rax, 4*VB
        cmp     rax, 4096
        jb      .inner
        add     rdi, 4096
        dec     rsi
        jnz     .block
.done:
%if VEX
        vzeroupper
%endif
        ret
%endmacro

%macro PAT_VERIFY 1
global pat_verify_%1
pat_verify_%1:
        PAT_SETUP
%if VEX
        VXOR    ACC, ACC, ACC
%else
        pxor    ACC, ACC
%endif
        shr     rsi, 9
        jz      .done
.block:
        xor     eax, eax
.inner:
%assign j 0
%rep 4
  %if VB == 64
        vpxorq  V(j), IDX, [rdx + rax + j*VB]               ; base ^ idx
        vpaddq  IDX, IDX, INC
        vpternlogq V(j), KEY, [rdi + rax + j*VB], 0x96      ; ^ key ^ data
        vporq   ACC, ACC, V(j)
  %elif VB == 32
        vpxor   V(j), IDX, [rdx + rax + j*VB]
        vpaddq  IDX, IDX, INC
        vpxor   V(j), V(j), KEY
        vpxor   V(j), V(j), [rdi + rax + j*VB]
        vpor    ACC, ACC, V(j)
  %else
        movdqa  V(j), [rdi + rax + j*VB]
        pxor    V(j), [rdx + rax + j*VB]
        pxor    V(j), KEY
        pxor    V(j), IDX
        paddq   IDX, INC
        por     ACC, V(j)
  %endif
%assign j j+1
%endrep
        add     rax, 4*VB
        cmp     rax, 4096
        jb      .inner
        add     rdi, 4096
        dec     rsi
        jnz     .block
.done:                                      ; horizontal OR of ACC into rax
%if VB == 64
        vshufi64x2 zmm1, ACC, ACC, 0x4E
        vporq   ACC, ACC, zmm1
        vshufi64x2 zmm1, ACC, ACC, 0xB1
        vporq   ACC, ACC, zmm1
        vpshufd zmm1, ACC, 0x4E
        vporq   zmm0, ACC, zmm1
        vmovq   rax, xmm0
        vzeroupper
%elif VB == 32
        vextracti128 xmm1, ACC, 1
        vpor    xmm0, xmm12, xmm1
        vpshufd xmm1, xmm0, 0x4E
        vpor    xmm0, xmm0, xmm1
        vmovq   rax, xmm0
        vzeroupper
%else
        pshufd  xmm1, ACC, 0x4E
        por     ACC, xmm1
        movq    rax, ACC
%endif
        ret
%endmacro

; ---------------------------------------------------------------------------
; instantiation
; ---------------------------------------------------------------------------
ISA_SSE
FPU_CHAOS sse
INT_MIX sse
PAT_FILL sse
PAT_VERIFY sse

ISA_AVX2
FPU_CHAOS avx2
INT_MIX avx2
PAT_FILL avx2
PAT_VERIFY avx2

ISA_AVX512
FPU_CHAOS avx512
INT_MIX avx512
PAT_FILL avx512
PAT_VERIFY avx512

section .note.GNU-stack noalloc noexec nowrite progbits
