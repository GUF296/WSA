/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once

#define PG_BLOCK_IPA 0x0b000000ULL
#define PG_BLOCK_LENGTH 0x1000U
#define PG_BLOCK_POOL (2U * 1024U * 1024U)
#define PG_GPU_POOL (32U * 1024U * 1024U)
#define PG_GPU_LARGE_POOL (128U * 1024U * 1024U)
#define PG_GPU_DISPLAY_POOL (384U * 1024U * 1024U)
#define PG_GPU_ARENA_SIZE (16U * 1024U * 1024U)
#define PG_GPU_LARGE_ARENA_SIZE (64U * 1024U * 1024U)
#define PG_GPU_F_EDID (1U << 1)
#define PG_BLOCK_MEM_LABEL 0x50424c4bU
#define PG_BLOCK_IRQ_LABEL 2U
#define PG_GPU_IRQ 3U
#define PG_BLOCK_QMAX 128U
#define PG_CONSOLE_PORTS 20U
#define PG_CONSOLE_IRQ 5U

typedef struct {
    uint8_t *Data;
    ULONG Size;
    BOOLEAN Write;
} PG_VIRTIO_BUFFER;

typedef struct {
    uint64_t Desc, Avail, Used;
    ULONG Num;
    uint16_t LastAvail, LastUsed;
    BOOLEAN Ready;
} PG_VIRTQUEUE;

typedef struct _PG_GPU PG_GPU;
typedef struct _PG_VSOCK PG_VSOCK;

typedef struct {
    ULONG Number, PendingBytes, ReplyBytes;
    uint8_t Pending[136];
    uint8_t Reply[128];
} PG_CONSOLE;

typedef struct {
    HANDLE File;
    uint8_t *Pool;
    uint64_t PoolIpa, Capacity;
    ULONG PoolSize, DeviceFeaturesSel, DriverFeaturesSel, QueueSel;
    ULONG Status;
    volatile LONG Interrupt;
    uint64_t DriverFeatures;
    PG_VIRTQUEUE Queues[3];
    PG_GPU *Gpu;
    PG_VSOCK *Socket;
    PG_CONSOLE *Console;
    BOOLEAN ReadOnly;
    ULONG Completed, Reads, Writes, Errors, PciBar;
    uint64_t GpuArenaIpa;
    ULONG GpuArenaBytes;
    BOOLEAN GpuArenaProbeLow, GpuArenaProbeHigh, GpuEdid;
    uint16_t PciCommand;
    BOOLEAN BarProbe;
} PG_BLOCK;

ULONG PgVirtioQueueMax(const PG_BLOCK *Device);
PG_VIRTQUEUE *PgVirtioQueue(PG_BLOCK *Device);
uint8_t *PgVirtioShared(const PG_BLOCK *Device, uint64_t Address, ULONG Bytes);

NTSTATUS PgBlockOpen(PG_BLOCK *Block, HANDLE UserFile, BOOLEAN ReadOnly);
VOID PgBlockClose(PG_BLOCK *Block);
BOOLEAN PgBlockMmio(PG_BLOCK *Block, BOOLEAN Write, uint64_t Address, ULONG Bytes,
                    uint64_t *Value, PBOOLEAN Signal);
BOOLEAN PgBlockPciMmio(PG_BLOCK *Block, PG_BLOCK *Graphics, PG_BLOCK *Socket,
                       PG_BLOCK *Consoles, BOOLEAN Write,
                       uint64_t Address, ULONG Bytes, uint64_t *Value, PULONG Signal);
ULONG PgPciGpuRoute(const PG_BLOCK *Graphics);
BOOLEAN PgPciGpuAccess(ULONG Route, uint64_t Address);
BOOLEAN PgPciGpuNotify(const PG_BLOCK *Graphics, ULONG Route, uint64_t Address, ULONG Bytes, uint64_t Queue);
BOOLEAN PgPciGpuReadIsr(PG_BLOCK *Graphics, ULONG Route, uint64_t Address, ULONG Bytes, uint64_t *Value);
BOOLEAN PgPciGpuKick(PG_BLOCK *Graphics, ULONG Queue);
BOOLEAN PgVirtioKick(PG_BLOCK *Device, ULONG Queue);
BOOLEAN PgVirtioPollRx(PG_BLOCK *Device);
ULONG PgVirtioDeviceId(const PG_BLOCK *Device);
BOOLEAN PgConsoleRead(PG_CONSOLE *Port, const PG_VIRTIO_BUFFER *Buffers, ULONG Count, PULONG Written);
VOID PgConsoleWrite(PG_CONSOLE *Port, const PG_VIRTIO_BUFFER *Buffers, ULONG Count);
NTSTATUS PgGpuCreate(PG_GPU **Gpu, BOOLEAN LargePool);
VOID PgGpuReset(PG_GPU *Gpu);
VOID PgGpuDestroy(PG_GPU *Gpu);
ULONG PgGpuRequest(PG_BLOCK *Device, BOOLEAN Cursor, const PG_VIRTIO_BUFFER *Buffers, ULONG Count);
uint64_t PgGpuProgress(const PG_GPU *Gpu);
