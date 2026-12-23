/* SPDX-License-Identifier: BSD-2-Clause-Patent */
.text
.globl AndroidBootTest
AndroidBootTest:
    b start
    .word 0
    .quad 0x80000              /* Exercise the RM fallback entry stub. */
    .quad 0x100000             /* Effective ARM64 Image size. */
    .quad 2                    /* Little endian, 4 KiB pages. */
    .quad 0, 0, 0
    .ascii "ARMd"
    .word 0
start:
    msr daifset, #15
    ldr w1, [x0]
    ldr w2, =0xedfe0dd0
    cmp w1, w2
    b.ne failed
    mov x3, #0x80200000         /* 2 MiB alignment after offset + Image size. */
    mov x4, #0x1000
    ldr w5, [x3]
    ldr w6, =0x37303730         /* First four bytes of newc cpio magic. */
    cmp w5, w6
    b.ne failed

    /* Find the trailer and verify its data, checksum and preceding bootconfig. */
    ldr w5, =0x4f4f4223         /* "#BOO" */
    ldr w6, =0x4e4f4354         /* "TCON" */
    ldr w13, =0x0a474946        /* "FIG\n" */
find_trailer:
    ldr w7, [x3]
    cmp w7, w5
    b.ne advance
    ldr w7, [x3, #4]
    cmp w7, w6
    b.ne advance
    ldr w7, [x3, #8]
    cmp w7, w13
    b.eq check_trailer
advance:
    add x3, x3, #4
    subs x4, x4, #4
    b.ne find_trailer
    b failed
check_trailer:
    ldp w8, w9, [x3, #-8]
    cmp w8, #32
    b.lo failed
    cmp w8, #64
    b.hi failed
    sub x10, x3, #8
    sub x10, x10, x8
    ldr w11, [x10]
    ldr w12, =0x72646e61       /* "andr" */
    cmp w11, w12
    b.ne failed
    ldr w11, [x10, #4]
    ldr w12, =0x6264696f       /* "oidb" */
    cmp w11, w12
    b.ne failed
    mov w11, #0
sum:
    ldrb w12, [x10], #1
    add w11, w11, w12
    subs w8, w8, #1
    b.ne sum
    cmp w11, w9
    b.ne failed
    adr x2, success_banner
    b print
failed:
    adr x2, failure_banner
print:
    mov x1, #0x09000000
next:
    ldrb w3, [x2], #1
    cbz w3, poweroff
    strb w3, [x1]
    b next
poweroff:
    mov w0, #0x84000000
    orr w0, w0, #8
    hvc #0
wait:
    wfi
    b wait
success_banner:
    .asciz "PIANO_ANDROID_BOOT_CONTRACT_OK\n"
failure_banner:
    .asciz "PIANO_ANDROID_BOOT_CONTRACT_FAILED\n"
.p2align 3
