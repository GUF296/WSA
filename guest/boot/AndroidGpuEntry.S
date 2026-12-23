/* SPDX-License-Identifier: BSD-2-Clause-Patent */
.text
.align 2

// Gunyah accepts the complete DMA parcel described in the boot FDT. Before
// Linux reads the FDT, reduce its restricted DMA pool to the prefix, leaving
// the already-mapped tail exclusively for the PCI GPU shared-memory BAR.
.global piano_gpu_entry
piano_gpu_entry:
    mov x6, #0x09000000
    mov w7, #'G'
    strb w7, [x6]
    mov x4, x0
    ldr w5, [x4]
    movz w6, #0xfeed
    movk w6, #0xd00d, lsl #16
    rev w5, w5
    cmp w5, w6
    b.ne failed
    ldr w5, [x4, #4]         // totalsize
    ldr w6, [x4, #8]         // off_dt_struct
    ldr w7, [x4, #12]        // off_dt_strings
    ldr w8, [x4, #32]        // size_dt_strings
    ldr w9, [x4, #36]        // size_dt_struct
    rev w5, w5
    rev w6, w6
    rev w7, w7
    rev w8, w8
    rev w9, w9
    cmp w6, w5
    b.hs failed
    cmp w7, w5
    b.hs failed
    sub w10, w5, w6
    cmp w9, w10
    b.hi failed
    sub w10, w5, w7
    cmp w8, w10
    b.hi failed
    cmp w8, #4
    b.lo failed
    sub w8, w8, #4
    add x7, x4, x7
    add x6, x4, x6
    add x9, x6, x9
    ldr w14, dma_high
    ldr w15, dma_low
    ldr w16, original_size
    ldr w17, reduced_size
    ldr x19, total_ram
    ldr x20, visible_ram
    mov x21, #0x80000000
    mov w22, #0
    movz w18, #0x6572
    movk w18, #0x67, lsl #16  // "reg" and NUL.
find_property:
    sub x10, x9, x6
    cmp x10, #4
    b.lo failed
    ldr w10, [x6], #4
    rev w10, w10
    cmp w10, #9              // FDT_END
    b.eq patched
    cmp w10, #1              // FDT_BEGIN_NODE
    b.eq node_name
    cmp w10, #2              // FDT_END_NODE
    b.eq find_property
    cmp w10, #4              // FDT_NOP
    b.eq find_property
    cmp w10, #3              // FDT_PROP
    b.ne failed
    sub x10, x9, x6
    cmp x10, #8
    b.lo failed
    ldr w11, [x6], #4
    ldr w10, [x6], #4
    rev w11, w11
    rev w10, w10
    add x23, x6, x11
    add x23, x23, #3
    and x23, x23, #-4
    cmp x23, x9
    b.hi failed
    tst w11, #15
    b.ne next
    cmp w10, w8
    b.hi next
    // Property names are byte-aligned, and the guest MMU is still off.
    add x10, x7, x10
    ldrb w12, [x10]
    ldrb w13, [x10, #1]
    orr w12, w12, w13, lsl #8
    ldrb w13, [x10, #2]
    orr w12, w12, w13, lsl #16
    ldrb w13, [x10, #3]
    orr w12, w12, w13, lsl #24
    cmp w12, w18
    b.ne next
scan_ranges:
    cmp x6, x23
    b.hs next
    ldr w10, [x6]
    ldr w11, [x6, #4]
    ldr w12, [x6, #8]
    ldr w13, [x6, #12]
    rev w10, w10
    rev w11, w11
    rev w12, w12
    rev w13, w13
    cmp w10, w14
    ccmp w11, w15, #0, eq
    ccmp w12, #0, #0, eq
    ccmp w13, w16, #0, eq
    b.ne check_ram
    rev w10, w17
    str w10, [x6, #12]
    orr w22, w22, #1
    b next_range
check_ram:
    orr x10, x11, x10, lsl #32
    cmp x10, x21
    b.ne next_range
    orr x12, x13, x12, lsl #32
    cmp x12, x19
    b.ne next_range
    lsr x10, x20, #32
    rev w10, w10
    rev w11, w20
    str w10, [x6, #8]
    str w11, [x6, #12]
next_range:
    add x6, x6, #16
    b scan_ranges
node_name:
    cmp x6, x9
    b.hs failed
    ldrb w10, [x6], #1
    cbnz w10, node_name
    add x6, x6, #3
    and x6, x6, #-4
    b find_property
patched:
    cbz w22, failed
    dsb sy
    adr x5, success_message
    b write_result
next:
    mov x6, x23
    b find_property
failed:
    mov x4, #0
    adr x5, failure_message
write_result:
    mov x6, #0x09000000
1:  ldrb w7, [x5], #1
    cbz w7, 2f
    strb w7, [x6]
    b 1b
2:  cbz x4, poweroff
    mov x1, #0
    mov x2, #0
    mov x3, #0
    mov x6, #0x80000000
    add x6, x6, #4
    br x6
poweroff:
    mov w0, #8
    movk w0, #0x8400, lsl #16
    hvc #0
3:  wfe
    b 3b
.align 3
total_ram:     .quad GPU_RAM_BYTES + GPU_DMA_BYTES
visible_ram:   .quad GPU_RAM_BYTES + GPU_DMA_BYTES - GPU_ARENA_BYTES
dma_high:      .word GPU_DMA_HIGH
dma_low:       .word GPU_DMA_LOW
original_size: .word GPU_DMA_BYTES
reduced_size:  .word GPU_DMA_BYTES - GPU_ARENA_BYTES
success_message: .asciz "\r\nPIANO_GPU_DMA_PREFIX_OK\r\n"
failure_message: .asciz "\r\nPIANO_GPU_DMA_PREFIX_FAILED\r\n"
