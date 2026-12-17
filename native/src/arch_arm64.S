/*
 * arch_arm64.S — Low-level AArch64 assembly primitives for measure-core
 *
 * Implements:
 *   - measure_tsc_start       : ISB + MRS CNTVCT_EL0 + ISB
 *   - measure_tsc_stop        : ISB + MRS CNTVCT_EL0 + ISB
 *   - measure_tsc_fence_start : ISB + MRS CNTVCT_EL0
 *   - measure_tsc_fence_stop  : ISB + MRS CNTVCT_EL0
 *   - measure_rdpmc           : returns 0 (AArch64 PMU read falls back to read())
 *   - measure_cpu_caps        : TSC + Invariant TSC (architectural generic timer)
 *   - measure_call_aligned    : 8-slot .p2align 6 NOP-sled + 4-way stack-pad timed loop
 */

    .text

    .p2align 4
    .globl measure_tsc_start
    .type  measure_tsc_start, %function
measure_tsc_start:
    isb
    mrs     x1, cntvct_el0
    cbz     x0, 1f
    str     wzr, [x0]
1:
    mov     x0, x1
    isb
    ret
    .size measure_tsc_start, .-measure_tsc_start

    .p2align 4
    .globl measure_tsc_stop
    .type  measure_tsc_stop, %function
measure_tsc_stop:
    isb
    mrs     x1, cntvct_el0
    cbz     x0, 1f
    str     wzr, [x0]
1:
    mov     x0, x1
    isb
    ret
    .size measure_tsc_stop, .-measure_tsc_stop

    .p2align 4
    .globl measure_tsc_fence_start
    .type  measure_tsc_fence_start, %function
measure_tsc_fence_start:
    isb
    mrs     x0, cntvct_el0
    isb
    ret
    .size measure_tsc_fence_start, .-measure_tsc_fence_start

    .p2align 4
    .globl measure_tsc_fence_stop
    .type  measure_tsc_fence_stop, %function
measure_tsc_fence_stop:
    isb
    mrs     x1, cntvct_el0
    cbz     x0, 1f
    str     wzr, [x0]
1:
    mov     x0, x1
    isb
    ret
    .size measure_tsc_fence_stop, .-measure_tsc_fence_stop

    .p2align 4
    .globl measure_rdpmc
    .type  measure_rdpmc, %function
measure_rdpmc:
    mov     x0, #0
    ret
    .size measure_rdpmc, .-measure_rdpmc

    .p2align 4
    .globl measure_cpu_caps
    .type  measure_cpu_caps, %function
measure_cpu_caps:
    /* CNTVCT_EL0 is architectural and invariant on AArch64 */
    mov     w0, #5
    ret
    .size measure_cpu_caps, .-measure_cpu_caps

    .p2align 4
    .globl measure_arch_name
    .type  measure_arch_name, %function
measure_arch_name:
    adrp    x0, .Larch_str
    add     x0, x0, :lo12:.Larch_str
    ret
    .size measure_arch_name, .-measure_arch_name

/* ARM64 instructions are 4 bytes; pad_nops = idx * 2 => 0..56 bytes mod 64 */
.macro ALIGN_TRAMPOLINE_SLOT idx, pad_nops
    .p2align 6
.Lalign_slot_\idx:
    .if \pad_nops > 0
    .rept \pad_nops
        nop
    .endr
    .endif
.Lalign_loop_\idx:
    mov     x0, x20
    blr     x19
    eor     x22, x22, x0
    subs    x21, x21, #1
    b.ne    .Lalign_loop_\idx
    b       .Lalign_after_loop
.endm

    .p2align 4
    .globl measure_call_aligned
    .type  measure_call_aligned, %function
measure_call_aligned:
    stp     x29, x30, [sp, #-64]!
    mov     x29, sp
    stp     x19, x20, [sp, #16]
    stp     x21, x22, [sp, #32]
    stp     x23, x24, [sp, #48]

    mov     x19, x0                 /* fn */
    mov     x20, x1                 /* arg */
    mov     x21, x2                 /* iters */
    and     w3, w3, #7              /* code_slot */
    and     x4, x4, #0x30           /* stack_pad in {0,16,32,48} */
    mov     x23, x5                 /* out */
    mov     x22, #0                 /* sink */

    sub     sp, sp, x4              /* preserve 16-byte SP alignment */

    cbz     x21, .Lalign_zero

    isb
    mrs     x24, cntvct_el0         /* start counter */
    isb

    adrp    x9, .Lalign_table
    add     x9, x9, :lo12:.Lalign_table
    ldrsw   x10, [x9, x3, lsl #2]
    add     x9, x9, x10
    br      x9

    ALIGN_TRAMPOLINE_SLOT 0, 0
    ALIGN_TRAMPOLINE_SLOT 1, 2
    ALIGN_TRAMPOLINE_SLOT 2, 4
    ALIGN_TRAMPOLINE_SLOT 3, 6
    ALIGN_TRAMPOLINE_SLOT 4, 8
    ALIGN_TRAMPOLINE_SLOT 5, 10
    ALIGN_TRAMPOLINE_SLOT 6, 12
    ALIGN_TRAMPOLINE_SLOT 7, 14

    .p2align 4
.Lalign_after_loop:
    isb
    mrs     x9, cntvct_el0
    isb
    sub     x9, x9, x24
    str     x9,  [x23, #0]
    str     x22, [x23, #8]
    str     wzr, [x23, #16]
    str     wzr, [x23, #20]
    str     wzr, [x23, #24]

    mov     sp, x29
    ldp     x23, x24, [sp, #48]
    ldp     x21, x22, [sp, #32]
    ldp     x19, x20, [sp, #16]
    ldp     x29, x30, [sp, #64]!
    ret

.Lalign_zero:
    str     xzr, [x23, #0]
    str     xzr, [x23, #8]
    str     wzr, [x23, #16]
    str     wzr, [x23, #20]
    str     wzr, [x23, #24]
    mov     sp, x29
    ldp     x23, x24, [sp, #48]
    ldp     x21, x22, [sp, #32]
    ldp     x19, x20, [sp, #16]
    ldp     x29, x30, [sp, #64]!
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
    .asciz "arm64"

    .section .note.GNU-stack,"",@progbits
