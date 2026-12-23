/* SPDX-License-Identifier: BSD-2-Clause-Patent */
.text
.p2align 2
.globl PianoCurrentEl
PianoCurrentEl:
    mrs x0, CurrentEL
    lsr x0, x0, #2
    ret

.p2align 2
.globl PianoHvc
.seh_proc PianoHvc
PianoHvc:
    stp x19, x20, [sp, #-16]!
    .seh_save_regp_x x19, 16
    .seh_endprologue
    mov x19, x1
    mov x20, x0
    ldp x0, x1, [x20]
    ldp x2, x3, [x20, #16]
    ldr x4, [x20, #32]
    mov x5, xzr
    mov x6, xzr
    mov x7, xzr
    hvc #0
    stp x0, x1, [x19]
    stp x2, x3, [x19, #16]
    .seh_startepilogue
    ldp x19, x20, [sp], #16
    .seh_save_regp_x x19, 16
    .seh_endepilogue
    ret
.seh_endproc

.p2align 2
.globl PianoScm
.seh_proc PianoScm
PianoScm:
    stp x19, x20, [sp, #-16]!
    .seh_save_regp_x x19, 16
    .seh_endprologue
    mov x19, x1
    mov x20, x0
    ldp x0, x1, [x20]
    ldp x2, x3, [x20, #16]
    ldp x4, x5, [x20, #32]
    ldp x6, x7, [x20, #48]
    smc #0
    stp x0, x1, [x19]
    stp x2, x3, [x19, #16]
    str x6, [x19, #32]
    .seh_startepilogue
    ldp x19, x20, [sp], #16
    .seh_save_regp_x x19, 16
    .seh_endepilogue
    ret
.seh_endproc

.p2align 2
.globl PianoCleanCache
PianoCleanCache:
    cbz x1, 2f
    mrs x3, ctr_el0
    ubfx x3, x3, #16, #4
    mov x4, #4
    lsl x3, x4, x3
    sub x4, x3, #1
    add x1, x1, x0
    bic x0, x0, x4
1:
    dc civac, x0
    add x0, x0, x3
    cmp x0, x1
    b.lo 1b
    dsb sy
2:
    ret

.p2align 2
.globl PianoHvcRun
.seh_proc PianoHvcRun
PianoHvcRun:
    stp x19, x20, [sp, #-16]!
    .seh_save_regp_x x19, 16
    .seh_endprologue
    mov x19, x1
    mov x20, x0
    ldp x0, x1, [x20]
    ldp x2, x3, [x20, #16]
    ldr x4, [x20, #32]
    mov x5, xzr
    mov x6, xzr
    mov x7, xzr
    hvc #0
    stp x0, x1, [x19]
    stp x2, x3, [x19, #16]
    str x4, [x19, #32]
    .seh_startepilogue
    ldp x19, x20, [sp], #16
    .seh_save_regp_x x19, 16
    .seh_endepilogue
    ret
.seh_endproc
