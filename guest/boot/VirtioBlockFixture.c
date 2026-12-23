/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <stdint.h>

#define POOL 0x88000000UL
#define MMIO 0x0b000000UL
#define UART 0x09000000UL

typedef struct {
    uint64_t address;
    uint32_t length;
    uint16_t flags, next;
} Descriptor;

static void text(const char *s)
{
    while (*s)
        *(volatile uint8_t *)UART = (uint8_t)*s++;
}

static void write(unsigned offset, uint32_t value)
{
    *(volatile uint32_t *)(MMIO + offset) = value;
}

static uint32_t read(unsigned offset)
{
    return *(volatile uint32_t *)(MMIO + offset);
}

static void barrier(void)
{
    __asm__ volatile("dsb sy" ::: "memory");
}

static int submit(uint16_t phase, uint32_t command, uint16_t data_flags)
{
    volatile Descriptor *table = (void *)POOL;
    volatile uint16_t *avail = (void *)(POOL + 0x1000);
    volatile uint16_t *used = (void *)(POOL + 0x2000);
    volatile uint32_t *header = (void *)(POOL + 0x3000);
    volatile uint8_t *status = (void *)(POOL + 0x5000);
    header[0] = command;
    header[1] = 0;
    header[2] = 1;
    header[3] = 0;
    *status = 0xff;
    table[0] = (Descriptor){POOL + 0x3000, 16, 1, command == 4 ? 2 : 1};
    table[1] = (Descriptor){POOL + 0x4000, 512, (uint16_t)(data_flags | 1), 2};
    table[2] = (Descriptor){POOL + 0x5000, 1, 2, 0};
    avail[2 + (phase % 8)] = 0;
    barrier();
    avail[1] = phase + 1;
    barrier();
    write(0x050, 0);
    barrier();
    if (used[1] != phase + 1 || *status || !(read(0x060) & 1))
        return 0;
    write(0x064, 1);
    return 1;
}

static const char *verify(void)
{
    if (read(0x000) != 0x74726976 || read(0x004) != 2 || read(0x008) != 2)
        return "device absent";
    write(0x070, 0);
    write(0x070, 1);
    write(0x070, 3);
    write(0x014, 1);
    if ((read(0x010) & 3) != 3)
        return "missing DMA feature";
    write(0x024, 1);
    write(0x020, 3);
    write(0x014, 0);
    if (!(read(0x010) & (1 << 9)))
        return "missing FLUSH";
    write(0x024, 0);
    write(0x020, 1 << 9);
    write(0x070, 11);
    if (read(0x070) != 11)
        return "features declined";
    write(0x030, 0);
    write(0x038, 8);
    write(0x080, POOL);
    write(0x090, POOL + 0x1000);
    write(0x0a0, POOL + 0x2000);
    write(0x044, 1);
    write(0x070, 15);
    if (read(0x070) != 15 || !read(0x044))
        return "queue declined";
    volatile uint8_t *data = (void *)(POOL + 0x4000);
    for (unsigned i = 0; i < 512; ++i)
        data[i] = (uint8_t)(i ^ 0x5a);
    if (!submit(0, 1, 0))
        return "write";
    if (!submit(1, 4, 0))
        return "flush";
    for (unsigned i = 0; i < 512; ++i)
        data[i] = 0;
    if (!submit(2, 0, 2))
        return "read";
    for (unsigned i = 0; i < 512; ++i) {
        if (data[i] != (uint8_t)(i ^ 0x5a))
            return "data mismatch";
    }
    return 0;
}

void start_fixture(void)
{
    text("PIANO_VIRTIO_BLOCK_START\n");
    const char *error = verify();
    if (error) {
        text("PIANO_VIRTIO_BLOCK_FAIL ");
        text(error);
        text("\n");
    } else {
        text("PIANO_VIRTIO_BLOCK_OK\n");
    }
    register uint64_t x0 __asm__("x0") = 0x84000008;
    __asm__ volatile("hvc #0" : "+r"(x0) :: "memory");
    for (;;)
        __asm__ volatile("wfi");
}

__asm__(".section .text.start,\"ax\"\n"
        ".global _start\n"
        "_start:\n"
        "msr daifset, #15\n"
        "ldr x9, =0x87dff000\n"
        "mov sp, x9\n"
        "b start_fixture\n");
