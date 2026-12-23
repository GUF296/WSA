/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <stdint.h>

#define GPU_PCI 0x30010000UL
#define UART 0x09000000UL
#define ARENA_BYTES 0x1000000U

static void text(const char *message)
{
    while (*message)
        *(volatile uint8_t *)UART = (uint8_t)*message++;
}

static uint64_t ticks(void)
{
    uint64_t now;
    __asm__ volatile("mrs %0, cntvct_el0" : "=r"(now));
    return now;
}

static int wait_for(volatile uint32_t *address, uint32_t expected)
{
    uint64_t frequency;
    __asm__ volatile("mrs %0, cntfrq_el0" : "=r"(frequency));
    const uint64_t start = ticks();
    do {
        if (*address == expected) {
            __asm__ volatile("dsb sy" ::: "memory");
            return 1;
        }
        __asm__ volatile("yield" ::: "memory");
    } while (ticks() - start < frequency * 8);
    return 0;
}

#ifdef GPU_3D
#define PCI_BAR0 0x31000000UL
#define DMA 0x88000000UL
#define CONFIG32(offset) (*(volatile uint32_t *)(PCI_BAR0 + (offset)))
#define CONFIG16(offset) (*(volatile uint16_t *)(PCI_BAR0 + (offset)))
#define CONFIG8(offset) (*(volatile uint8_t *)(PCI_BAR0 + (offset)))

typedef struct {
    uint64_t address;
    uint32_t length;
    uint16_t flags, next;
} Descriptor;

static volatile uint32_t *const request = (void *)(DMA + 0x3000);
static volatile uint32_t *const response = (void *)(DMA + 0x4000);
static uint16_t phase;

static void start_command(uint32_t opcode, uint32_t context)
{
    for (unsigned i = 0; i < 24; ++i)
        request[i] = 0;
    request[0] = opcode;
    request[4] = context;
}

static int send(uint32_t bytes, uint32_t expected, uint32_t fence)
{
    volatile Descriptor *table = (void *)DMA;
    volatile uint16_t *avail = (void *)(DMA + 0x1000);
    volatile uint16_t *used = (void *)(DMA + 0x2000);
    if (fence) {
        request[1] = 1;
        request[2] = fence;
    }
    response[0] = 0;
    table[0] = (Descriptor){DMA + 0x3000, bytes, 1, 1};
    table[1] = (Descriptor){DMA + 0x4000, 408, 2, 0};
    avail[2 + (phase & 7)] = 0;
    __asm__ volatile("dsb sy" ::: "memory");
    avail[1] = ++phase;
    __asm__ volatile("dsb sy" ::: "memory");
    CONFIG16(0x100) = 0;
    __asm__ volatile("dsb sy" ::: "memory");
    const uint8_t interrupted = CONFIG8(0x200);
    if (used[1] == phase && (interrupted & 1) && response[0] == expected &&
        (!fence || (response[1] & 1 && response[2] == fence)))
        return 1;
    text("PIANO_GPU_COMMAND_FAILED\r\n");
    return 0;
}

static int test_linear_resource(void)
{
    const uint32_t context = 2, resource = 3;
    start_command(0x0200, context);
    if (!send(96, 0x1100, 0))
        return 0;

    start_command(0x0204, 0);
    request[6] = resource;
    request[7] = 2;  // 2D texture.
    request[8] = 67; // R8G8B8A8.
    request[10] = request[11] = request[12] = request[13] = 1;
    if (!send(72, 0x1100, 0x4567))
        return 0;
    start_command(0x0106, 0);
    request[6] = resource;
    request[7] = 1;
    request[8] = DMA + 0x5000;
    request[10] = 4096;
    if (!send(48, 0x1100, 0))
        return 0;
    start_command(0x0202, context);
    request[6] = resource;
    if (!send(32, 0x1100, 0))
        return 0;
#ifdef GPU_TRANSFER
    volatile uint32_t *pixel = (volatile uint32_t *)(DMA + 0x5000);
    *pixel = 0xff816623;
#endif
    start_command(0x0205, context);
    request[9] = request[10] = request[11] = 1;
    request[14] = resource;
    request[16] = 4;
    if (!send(72, 0x1100, 0x89ab))
        return 0;
#ifdef GPU_TRANSFER
    *pixel = 0;
    start_command(0x0206, context);
    request[9] = request[10] = request[11] = 1;
    request[14] = resource;
    request[16] = 4;
    if (!send(72, 0x1100, 0) || *pixel != 0xff816623)
        return 0;
    text("PIANO_GPU_COLORBUFFER_TRANSFER_OK\r\n");
#endif
    start_command(0x0102, 0);
    request[6] = resource;
    if (!send(32, 0x1100, 0))
        return 0;
    start_command(0x0201, context);
    return send(24, 0x1100, 0);
}

static int test_3d(volatile uint32_t *arena)
{
    volatile uint32_t *pci = (void *)GPU_PCI;
    pci[0x10 / 4] = PCI_BAR0;
    CONFIG8(0x14) = 0;
    CONFIG32(0x00) = 0;
    if (!wait_for((volatile uint32_t *)(PCI_BAR0 + 4), 25) || CONFIG32(0x30c) != 1)
        return 0;
    CONFIG8(0x14) = 1;
    CONFIG8(0x14) = 3;
    CONFIG32(0x08) = 0;
    CONFIG32(0x0c) = 25;
    CONFIG32(0x08) = 1;
    CONFIG32(0x0c) = 3;
    CONFIG8(0x14) = 11;
    if (CONFIG8(0x14) != 11)
        return 0;
    CONFIG16(0x16) = 0;
    CONFIG16(0x18) = 8;
    CONFIG32(0x20) = DMA;
    CONFIG32(0x24) = 0;
    CONFIG32(0x28) = DMA + 0x1000;
    CONFIG32(0x2c) = 0;
    CONFIG32(0x30) = DMA + 0x2000;
    CONFIG32(0x34) = 0;
    CONFIG16(0x1c) = 1;
    CONFIG8(0x14) = 15;

    start_command(0x0108, 0);
    if (!send(32, 0x1102, 0) || response[6] != 3 || response[8] < 84 || response[8] > 384)
        return 0;
    if (response[7] != 1)
        return 0;
    for (uint32_t version = 0; version <= 1; ++version) {
        start_command(0x0109, 0);
        request[6] = 3;
        request[7] = version;
        if (!send(32, 0x1103, 0) || response[6] != 1 || response[7] != 12288 || response[8] != 1048576)
            return 0;
    }
    const uint32_t bytes = response[7] + response[8];
    text("PIANO_GPU_CAPSET_OK\r\n");

    if (!test_linear_resource())
        return 0;
    text("PIANO_GPU_LINEAR_RESOURCE_OK\r\n");

    start_command(0x0200, 1);
    request[6] = 4;
    request[7] = 3;
    request[8] = 0x414c4750; // PGLA
    if (!send(96, 0x1100, 0))
        return 0;
    start_command(0x010c, 1);
    request[6] = 1;
    request[7] = 2;
    request[8] = 1;
    request[12] = bytes;
    if (!send(56, 0x1100, 0))
        return 0;
    start_command(0x0208, 1);
    request[6] = 1;
    if (!send(40, 0x1106, 0) || response[6] != 1)
        return 0;
    start_command(0x0207, 1);
    request[6] = 8;
    request[8] = 0x1001;
    request[9] = 1;
    if (!send(40, 0x1100, 0x12345678))
        return 0;
    text("PIANO_GPU_RENDERER_FENCE_OK\r\n");

    volatile uint32_t *stream = arena + 12288 / 4;
    stream[0] = 0;      // Stream connection flags.
    stream[1] = 20137;  // vkEnumerateInstanceVersion.
    stream[2] = 16;
    stream[3] = 1;
    stream[4] = 0;
    arena[32] = 0;      // Offset and length of this type-1 transfer.
    arena[33] = 20;
    __asm__ volatile("dsb sy" ::: "memory");
    arena[2] = 8;       // Write position of the to-host ring.
    start_command(0x0207, 1);
    request[6] = 8;
    request[8] = 0x1002;
    request[9] = 1;
    if (!send(40, 0x1100, 0) || !wait_for(arena + 8192 / 4 + 2, 8) ||
        stream[0] < 0x403000 || stream[1] != 0)
        return 0;
    arena[8192 / 4 + 16] = 8; // Consume the reply.
    text("PIANO_GPU_GUEST_VULKAN_1_3_OK\r\n");

    start_command(0x0201, 1);
    if (!send(24, 0x1100, 0))
        return 0;
    start_command(0x0209, 0);
    request[6] = 1;
    if (!send(32, 0x1100, 0))
        return 0;
    start_command(0x0102, 0);
    request[6] = 1;
    return send(32, 0x1100, 0);
}
#endif

static int test(void)
{
    volatile uint32_t *pci = (void *)GPU_PCI;
    if (pci[0] != 0x10501af4)
        return 0;
    text("PIANO_GPU_PCI_OK\r\n");
#ifdef GPU_CONTROL
    return 1;
#endif
    if (pci[0x84 / 4] != 0x08180009 ||
        pci[0x88 / 4] != 0x102 || pci[0x90 / 4] != ARENA_BYTES)
        return 0;
    const uint32_t low = pci[0x18 / 4], high = pci[0x1c / 4];
    if ((low & 15) != 12 || (((uint64_t)high << 32) | (low & ~15U)) != 0x89000000ULL)
        return 0;
    pci[0x18 / 4] = 0xffffffff;
    pci[0x1c / 4] = 0xffffffff;
    const int correct_probe = pci[0x18 / 4] == 0xff00000c && pci[0x1c / 4] == 0xffffffff;
    pci[0x18 / 4] = low;
    pci[0x1c / 4] = high;
    *(volatile uint16_t *)(GPU_PCI + 4) = 2;
    if (!correct_probe)
        return 0;

    volatile uint32_t *arena = (void *)(uintptr_t)(((uint64_t)high << 32) | (low & ~15U));
    text("PIANO_GPU_BAR_OK\r\n");
#ifdef GPU_3D
    return test_3d(arena);
#else
    if (!wait_for(arena, 0x47505531))
        return 0;
    arena[ARENA_BYTES / sizeof(uint32_t) - 1] = 0x47505532;
    __asm__ volatile("dsb sy" ::: "memory");
    return wait_for(arena + 1, 0x47505533);
#endif
}

__attribute__((used, noinline, noreturn)) static void run(void)
{
#ifdef GPU_CONTROL
    text(test() ? "PIANO_GPU_CONTROL_OK\r\n" : "PIANO_GPU_CONTROL_FAILED\r\n");
#elif defined(GPU_3D)
    text(test() ? "PIANO_GPU_3D_OK\r\n" : "PIANO_GPU_3D_FAILED\r\n");
#else
    text(test() ? "PIANO_GPU_ARENA_ROUNDTRIP_OK\r\n" : "PIANO_GPU_ARENA_FAILED\r\n");
#endif
    register uint64_t x0 __asm__("x0") = 0x84000008;
    __asm__ volatile("hvc #0" : "+r"(x0) :: "memory");
    for (;;)
        __asm__ volatile("wfe");
}

__attribute__((naked, section(".text.start"))) void _start(void)
{
    __asm__ volatile("mov x0, #0x80010000\n mov sp, x0\n b run");
}
