/*
 * arch_x86_64.S — Low-level x86-64 assembly primitives for measure-core
 *
 * Implements:
 *   - measure_tsc_start       : CPUID + RDTSCP + LFENCE (serialized entry + CPU id)
 *   - measure_tsc_stop        : RDTSCP + CPUID (serialized exit + CPU id)
 *   - measure_tsc_fence_start : LFENCE + RDTSC
 *   - measure_tsc_fence_stop  : RDTSCP + LFENCE
 *   - measure_rdpmc           : LFENCE + RDPMC (userspace hardware counter read)
 *   - measure_cpu_caps        : CPUID capability probe (TSC, RDTSCP, invariant TSC, PMU)
 *   - measure_call_aligned    : 8-slot .p2align 6 NOP-sled + 4-way stack-pad timed loop
 *
 * SysV AMD64 ABI:
 *   Args: rdi, rsi, rdx, rcx, r8, r9
 *   Callee-saved: rbx, rbp, r12, r13, r14, r15
 *   100% PIC-safe (no text relocations).
 */

    .text

/* -------------------------------------------------------------------------
 * uint64_t measure_tsc_start(uint32_t *aux_out)
 *
 * Full serializing start barrier:
 *   1. CPUID drains all prior out-of-order instructions.
 *   2. RDTSCP reads 64-bit TSC (edx:eax) and IA32_TSC_AUX (ecx).
 *   3. LFENCE prevents timed instructions from speculating ahead of RDTSCP.
 * Saves %rbx in %r8 (leaf function, zero stack traffic).
 * ------------------------------------------------------------------------- */
    .p2align 4
    .globl measure_tsc_start
    .type  measure_tsc_start, @function
measure_tsc_start:
    movq    %rbx, %r8
    xorl    %eax, %eax
    cpuid
    rdtscp
    shlq    $32, %rdx
    orq     %rdx, %rax
    testq   %rdi, %rdi
    jz      1f
    movl    %ecx, (%rdi)
1:
    movq    %r8, %rbx
    lfence
    ret
    .size measure_tsc_start, .-measure_tsc_start

/* -------------------------------------------------------------------------
 * uint64_t measure_tsc_stop(uint32_t *aux_out)
 *
 * Full serializing stop barrier:
 *   1. RDTSCP waits until all prior instructions have retired, then reads TSC + AUX.
 *   2. CPUID prevents any later instruction from entering the timed region.
 * ------------------------------------------------------------------------- */
    .p2align 4
    .globl measure_tsc_stop
    .type  measure_tsc_stop, @function
measure_tsc_stop:
    rdtscp
    shlq    $32, %rdx
    orq     %rdx, %rax
    movq    %rax, %r9
    testq   %rdi, %rdi
    jz      1f
    movl    %ecx, (%rdi)
1:
    movq    %rbx, %r8
    xorl    %eax, %eax
    cpuid
    movq    %r8, %rbx
    movq    %r9, %rax
    ret
    .size measure_tsc_stop, .-measure_tsc_stop

/* -------------------------------------------------------------------------
 * uint64_t measure_tsc_fence_start(void)
 * Lower-overhead serializing timestamp using LFENCE + RDTSC + LFENCE.
 * ------------------------------------------------------------------------- */
    .p2align 4
    .globl measure_tsc_fence_start
    .type  measure_tsc_fence_start, @function
measure_tsc_fence_start:
    lfence
    rdtsc
    shlq    $32, %rdx
    orq     %rdx, %rax
    lfence
    ret
    .size measure_tsc_fence_start, .-measure_tsc_fence_start

/* -------------------------------------------------------------------------
 * uint64_t measure_tsc_fence_stop(uint32_t *aux_out)
 * Lower-overhead stop timestamp using RDTSCP + LFENCE.
 * ------------------------------------------------------------------------- */
    .p2align 4
    .globl measure_tsc_fence_stop
    .type  measure_tsc_fence_stop, @function
measure_tsc_fence_stop:
    rdtscp
    shlq    $32, %rdx
    orq     %rdx, %rax
    testq   %rdi, %rdi
    jz      1f
    movl    %ecx, (%rdi)
1:
    lfence
    ret
    .size measure_tsc_fence_stop, .-measure_tsc_fence_stop

/* -------------------------------------------------------------------------
 * uint64_t measure_rdpmc(uint32_t counter_index)
 * Direct userspace PMU read (zero syscall). Caller supplies pc->index - 1.
 * ------------------------------------------------------------------------- */
    .p2align 4
    .globl measure_rdpmc
    .type  measure_rdpmc, @function
measure_rdpmc:
    lfence
    movl    %edi, %ecx
    rdpmc
    shlq    $32, %rdx
    orq     %rdx, %rax
    lfence
    ret
    .size measure_rdpmc, .-measure_rdpmc

/* -------------------------------------------------------------------------
 * uint32_t measure_cpu_caps(void)
 * Queries CPUID leaves 1, 0xA, 0x80000000, 0x80000001, 0x80000007.
 *   bit 0: TSC
 *   bit 1: RDTSCP
 *   bit 2: Invariant TSC (constant/nonstop across P/C states)
 *   bit 3: Architectural PerfMon / AMD PerfCtr
 * ------------------------------------------------------------------------- */
    .p2align 4
    .globl measure_cpu_caps
    .type  measure_cpu_caps, @function
measure_cpu_caps:
    pushq   %rbx
    xorl    %r9d, %r9d              /* r9d = result bitmask */

    /* Leaf 0: max basic leaf */
    xorl    %eax, %eax
    cpuid
    movl    %eax, %r10d             /* r10d = max basic leaf */

    /* Leaf 1: EDX bit 4 = TSC */
    cmpl    $1, %r10d
    jb      .Lcaps_ext
    movl    $1, %eax
    cpuid
    testl   $(1 << 4), %edx
    jz      .Lcaps_pmu_intel
    orl     $1, %r9d

.Lcaps_pmu_intel:
    /* Leaf 0xA: Intel architectural perfmon version > 0 */
    cmpl    $0xA, %r10d
    jb      .Lcaps_ext
    movl    $0xA, %eax
    cpuid
    andl    $0xFF, %eax
    testl   %eax, %eax
    jz      .Lcaps_ext
    orl     $8, %r9d

.Lcaps_ext:
    /* Extended leaf 0x80000000: max extended leaf */
    movl    $0x80000000, %eax
    cpuid
    movl    %eax, %r11d

    /* Leaf 0x80000001: EDX bit 27 = RDTSCP, ECX bit 23 = AMD PerfCtrExtCore */
    cmpl    $0x80000001, %r11d
    jb      .Lcaps_done
    movl    $0x80000001, %eax
    cpuid
    testl   $(1 << 27), %edx
    jz      1f
    orl     $2, %r9d
1:
    testl   $(1 << 23), %ecx
    jz      .Lcaps_invtsc
    orl     $8, %r9d

.Lcaps_invtsc:
    /* Leaf 0x80000007: EDX bit 8 = Invariant TSC */
    cmpl    $0x80000007, %r11d
    jb      .Lcaps_done
    movl    $0x80000007, %eax
    cpuid
    testl   $(1 << 8), %edx
    jz      .Lcaps_done
    orl     $4, %r9d

.Lcaps_done:
    movl    %r9d, %eax
    popq    %rbx
    ret
    .size measure_cpu_caps, .-measure_cpu_caps

/* -------------------------------------------------------------------------
 * const char *measure_arch_name(void)
 * ------------------------------------------------------------------------- */
    .p2align 4
    .globl measure_arch_name
    .type  measure_arch_name, @function
measure_arch_name:
    leaq    .Larch_str(%rip), %rax
    ret
    .size measure_arch_name, .-measure_arch_name

/* -------------------------------------------------------------------------
 * void measure_call_aligned(
 *     measure_bench_fn       fn,        // rdi
 *     uint64_t               arg,       // rsi
 *     uint64_t               iters,     // rdx
 *     uint32_t               code_slot, // ecx  (0..7 => 0..56 B NOP pad mod 64)
 *     uint32_t               stack_pad, // r8d  (0, 16, 32, 48 B stack shift)
 *     measure_call_result_t *out        // r9
 * )
 *
 * Struct layout of measure_call_result_t:
 *   +0  uint64_t tsc_cycles
 *   +8  uint64_t sink
 *   +16 uint32_t aux_start
 *   +20 uint32_t aux_end
 *   +24 uint32_t migrated
 *
 * Runs `iters` invocations of fn(arg) inside a .p2align 6 slot offset by
 * code_slot * 8 NOP bytes, with %rsp shifted by stack_pad bytes (mod 64,
 * strictly preserving 16-byte ABI stack alignment before `call`).
 * Serialized TSC boundaries surround the exact slot loop.
 * ------------------------------------------------------------------------- */

.macro ALIGN_TRAMPOLINE_SLOT idx, pad_bytes
    .p2align 6
.Lalign_slot_\idx:
    .if \pad_bytes > 0
    .rept \pad_bytes
        nop
    .endr
    .endif
.Lalign_loop_\idx:
    movq    %r13, %rdi
    call    *%r12
    xorq    %rax, %r15
    decq    %r14
    jnz     .Lalign_loop_\idx
    jmp     .Lalign_after_loop
.endm

    .p2align 4
    .globl measure_call_aligned
    .type  measure_call_aligned, @function
measure_call_aligned:
    pushq   %rbp
    movq    %rsp, %rbp              /* %rbp is 16-byte aligned */
    pushq   %rbx                    /* -8  */
    pushq   %r12                    /* -16 */
    pushq   %r13                    /* -24 */
    pushq   %r14                    /* -32 */
    pushq   %r15                    /* -40 */
    subq    $40, %rsp               /* -80: local slots + 16-byte alignment */

    /* Local frame slots:
     *   -48(%rbp): out pointer (r9)
     *   -56(%rbp): start TSC
     *   -60(%rbp): aux_start
     *   -64(%rbp): code_slot (0..7)
     */
    movq    %r9, -48(%rbp)
    andl    $7, %ecx
    movl    %ecx, -64(%rbp)

    movq    %rdi, %r12              /* r12 = fn */
    movq    %rsi, %r13              /* r13 = arg */
    movq    %rdx, %r14              /* r14 = iters */
    xorq    %r15, %r15              /* r15 = sink accumulator */

    /* Apply stack cache-line alignment shift in {0, 16, 32, 48} bytes.
     * %rsp is 16-byte aligned before and after this subtraction. */
    movl    %r8d, %eax
    andl    $0x30, %eax
    subq    %rax, %rsp

    /* Handle iters == 0 cleanly */
    testq   %r14, %r14
    jz      .Lalign_zero_iters

    /* Serialized start timestamp: CPUID + RDTSCP + LFENCE */
    xorl    %eax, %eax
    cpuid
    rdtscp
    shlq    $32, %rdx
    orq     %rdx, %rax
    movq    %rax, -56(%rbp)
    movl    %ecx, -60(%rbp)
    lfence

    /* PIC-safe indirect dispatch into alignment slot 0..7 */
    movl    -64(%rbp), %ecx
    leaq    .Lalign_table(%rip), %rax
    movslq  (%rax, %rcx, 4), %rdx
    addq    %rdx, %rax
    jmp     *%rax

    /* 8 cache-line-aligned trampoline slots: 0, 8, 16, 24, 32, 40, 48, 56 B NOPs */
    ALIGN_TRAMPOLINE_SLOT 0, 0
    ALIGN_TRAMPOLINE_SLOT 1, 8
    ALIGN_TRAMPOLINE_SLOT 2, 16
    ALIGN_TRAMPOLINE_SLOT 3, 24
    ALIGN_TRAMPOLINE_SLOT 4, 32
    ALIGN_TRAMPOLINE_SLOT 5, 40
    ALIGN_TRAMPOLINE_SLOT 6, 48
    ALIGN_TRAMPOLINE_SLOT 7, 56

    .p2align 4
.Lalign_after_loop:
    /* Serialized stop timestamp: RDTSCP + CPUID */
    rdtscp
    shlq    $32, %rdx
    orq     %rdx, %rax
    movq    %rax, %r10              /* r10 = stop TSC */
    movl    %ecx, %r11d             /* r11d = aux_end */
    xorl    %eax, %eax
    cpuid

    /* Populate *out */
    movq    -48(%rbp), %rdi
    subq    -56(%rbp), %r10         /* delta = stop - start */
    movq    %r10, 0(%rdi)           /* out->tsc_cycles */
    movq    %r15, 8(%rdi)           /* out->sink */
    movl    -60(%rbp), %eax
    movl    %eax, 16(%rdi)          /* out->aux_start */
    movl    %r11d, 20(%rdi)         /* out->aux_end */
    cmpl    %eax, %r11d
    setne   %al
    movzbl  %al, %eax
    movl    %eax, 24(%rdi)          /* out->migrated */

    leaq    -40(%rbp), %rsp
    popq    %r15
    popq    %r14
    popq    %r13
    popq    %r12
    popq    %rbx
    popq    %rbp
    ret

.Lalign_zero_iters:
    movq    -48(%rbp), %rdi
    movq    $0, 0(%rdi)
    movq    $0, 8(%rdi)
    movl    $0, 16(%rdi)
    movl    $0, 20(%rdi)
    movl    $0, 24(%rdi)
    leaq    -40(%rbp), %rsp
    popq    %r15
    popq    %r14
    popq    %r13
    popq    %r12
    popq    %rbx
    popq    %rbp
    ret
    .size measure_call_aligned, .-measure_call_aligned

    .section .rodata
    .p2align 3
.Lalign_table:
    .long .Lalign_slot_0 - .Lalign_table
    .long .Lalign_slot_1 - .Lalign_table
    .long .Lalign_slot_2 - .Lalign_table
    .long .Lalign_slot_3 - .Lalign_table
    .long .Lalign_slot_4 - .Lalign_table
    .long .Lalign_slot_5 - .Lalign_table
    .long .Lalign_slot_6 - .Lalign_table
    .long .Lalign_slot_7 - .Lalign_table

.Larch_str:
    .asciz "x86_64"

    .section .note.GNU-stack,"",@progbits
