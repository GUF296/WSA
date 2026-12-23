/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "guest-private.h"

#define PCI_ECAM 0x30000000ULL
#define PCI_BAR_WINDOW 0x31000000U
#define PCI_BAR_WINDOW_SIZE 0x10000U
#define PCI_CONSOLE_BAR_WINDOW_SIZE 0x100000U
#define PCI_SLOT 1U
#define PCI_GPU_SLOT 2U
#define PCI_VSOCK_SLOT 3U
#define PCI_CONSOLE_SLOT 4U
#define PCI_CMD_MEMORY 2U
#define PCI_CMD_INTX_DISABLE 0x400U
#define PCI_SHMEM_BAR 0x18U
#define PCI_SHMEM_BAR_FLAGS 0x0cU
#define PCI_SHMEM_CAP 0x84U

#define PCI_NOTIFY 0x100U
#define PCI_ISR 0x200U
#define PCI_DEVICE 0x300U

static const uint8_t Config[0x88] = {
    [0x00] = 0xf4, [0x01] = 0x1a, [0x02] = 0x42, [0x03] = 0x10,
    [0x06] = 0x10,                         /* Capabilities list. */
    [0x08] = 1, [0x0b] = 1,               /* Revision 1, mass storage. */
    [0x2c] = 0xf4, [0x2d] = 0x1a, [0x2e] = 2,
    [0x34] = 0x40,
    [0x3d] = 1,                            /* INTA. */
    [0x40] = 9, [0x41] = 0x50, [0x42] = 16, [0x43] = 1,
    [0x4c] = 0x38,                         /* Common configuration. */
    [0x50] = 9, [0x51] = 0x64, [0x52] = 20, [0x53] = 2,
    [0x59] = PCI_NOTIFY >> 8, [0x5c] = 4, [0x60] = 4,
    [0x64] = 9, [0x65] = 0x74, [0x66] = 16, [0x67] = 3,
    [0x6d] = PCI_ISR >> 8, [0x70] = 1,
    [0x74] = 9, [0x76] = 16, [0x77] = 4,
    [0x7d] = PCI_DEVICE >> 8, [0x80] = 8,
};

static const uint8_t SharedMemoryCapability[24] = {
    [0] = 9, [2] = 24, [3] = 8, [4] = 2, [5] = 1,
};

static uint64_t ReadConfig(const PG_BLOCK *Block, ULONG Offset, ULONG Bytes)
{
    const ULONG bar = Block->BarProbe ? ~(PG_BLOCK_LENGTH - 1) : Block->PciBar;
    const uint64_t arena = Block->GpuArenaIpa;
    const ULONG arenaLow = (Block->GpuArenaProbeLow ? ~(Block->GpuArenaBytes - 1) : (ULONG)arena) |
                           PCI_SHMEM_BAR_FLAGS;
    const ULONG arenaHigh = Block->GpuArenaProbeHigh ? UINT32_MAX : (ULONG)(arena >> 32);
    uint64_t value = 0;
    for (ULONG i = 0; i < Bytes; ++i) {
        const ULONG reg = Offset + i;
        ULONG byte = reg < sizeof(Config) ? Config[reg] : 0;
        if (reg == 2)
            byte = 0x40 + PgVirtioDeviceId(Block);
        else if (Block->Socket && reg == 0x0b)
            byte = 0x07;
        else if (reg == 0x2e)
            byte = PgVirtioDeviceId(Block);
        else if (Block->Console && reg == 0x0b)
            byte = 7;
        else if (Block->Gpu && reg == 0x0b)
            byte = 3;
        else if (reg == 0x5c)
            byte = 4 * PgVirtioQueueMax(Block);
        else if (Block->Gpu && reg == 0x80)
            byte = 16;
        else if (arena && reg == 0x75)
            byte = PCI_SHMEM_CAP;
        else if (arena && reg >= PCI_SHMEM_CAP && reg < PCI_SHMEM_CAP + sizeof(SharedMemoryCapability)) {
            const ULONG position = reg - PCI_SHMEM_CAP;
            byte = position >= 12 && position < 16 ?
                (Block->GpuArenaBytes >> (8 * (position - 12))) & 0xff : SharedMemoryCapability[position];
        }
        else if (arena && reg >= PCI_SHMEM_BAR && reg < PCI_SHMEM_BAR + 8) {
            const ULONG shift = 8 * ((reg - PCI_SHMEM_BAR) & 3);
            byte = ((reg < PCI_SHMEM_BAR + 4 ? arenaLow : arenaHigh) >> shift) & 0xff;
        }
        else if (reg == 4 || reg == 5)
            byte = (Block->PciCommand >> (8 * (reg - 4))) & 0xff;
        else if (reg >= 0x10 && reg < 0x14)
            byte = (bar >> (8 * (reg - 0x10))) & 0xff;
        value |= (uint64_t)byte << (8 * i);
    }
    return value;
}

static VOID WriteConfig(PG_BLOCK *Block, ULONG Offset, ULONG Bytes, ULONG Value, ULONG BarWindowSize)
{
    if (Offset == 4 && (Bytes == 2 || Bytes == 4)) {
        Block->PciCommand = (uint16_t)Value;
    } else if (Offset == 0x10 && Bytes == 4) {
        Block->BarProbe = Value == UINT32_MAX;
        if (!Block->BarProbe) {
            Value &= ~(PG_BLOCK_LENGTH - 1);
            if (Value >= PCI_BAR_WINDOW && Value - PCI_BAR_WINDOW <= BarWindowSize - PG_BLOCK_LENGTH)
                Block->PciBar = Value;
            else
                Block->PciBar = 0;
        }
    } else if (Block->GpuArenaIpa && Bytes == 4) {
        // The guest IPA is assigned by Gunyah before PCI enumeration.
        if (Offset == PCI_SHMEM_BAR)
            Block->GpuArenaProbeLow = Value == UINT32_MAX;
        else if (Offset == PCI_SHMEM_BAR + 4)
            Block->GpuArenaProbeHigh = Value == UINT32_MAX;
    }
}

static BOOLEAN Common(PG_BLOCK *Block, BOOLEAN Write, ULONG Reg, ULONG Bytes, uint64_t *Value)
{
    const PG_VIRTQUEUE *queue = PgVirtioQueue(Block);
    const PG_VIRTQUEUE empty = {0};
    if (!queue)
        queue = &empty;
    ULONG mmio = UINT32_MAX;
    ULONG readable = 0;
    if (Bytes == 4) {
        switch (Reg) {
            case 0x00: mmio = 0x014; readable = Block->DeviceFeaturesSel; break;
            case 0x04: mmio = 0x010; break;
            case 0x08: mmio = 0x024; readable = Block->DriverFeaturesSel; break;
            case 0x0c:
                mmio = 0x020;
                if (Block->DriverFeaturesSel < 2)
                    readable = (ULONG)(Block->DriverFeatures >> (32 * Block->DriverFeaturesSel));
                break;
            case 0x20: mmio = 0x080; readable = (ULONG)queue->Desc; break;
            case 0x24: mmio = 0x084; readable = (ULONG)(queue->Desc >> 32); break;
            case 0x28: mmio = 0x090; readable = (ULONG)queue->Avail; break;
            case 0x2c: mmio = 0x094; readable = (ULONG)(queue->Avail >> 32); break;
            case 0x30: mmio = 0x0a0; readable = (ULONG)queue->Used; break;
            case 0x34: mmio = 0x0a4; readable = (ULONG)(queue->Used >> 32); break;
        }
        if (Reg == 0x04)
            return !Write && PgBlockMmio(Block, FALSE, PG_BLOCK_IPA + mmio, 4, Value, NULL);
    } else if (Bytes == 2) {
        switch (Reg) {
            case 0x10: case 0x1a: readable = 0xffff; break;
            case 0x12: readable = PgVirtioQueueMax(Block); break;
            case 0x16: mmio = 0x030; readable = Block->QueueSel; break;
            case 0x18:
                mmio = 0x038;
                if (queue != &empty)
                    readable = queue->Num ? queue->Num : PG_BLOCK_QMAX;
                break;
            case 0x1c: mmio = 0x044; readable = queue->Ready; break;
            case 0x1e: readable = Block->QueueSel; break;
        }
    } else if (Bytes == 1 && Reg == 0x14) {
        mmio = 0x070;
        readable = Block->Status;
    }
    if (!Write)
        *Value = readable;
    else if (mmio != UINT32_MAX)
        return PgBlockMmio(Block, TRUE, PG_BLOCK_IPA + mmio, 4, Value, NULL);
    return TRUE;
}

ULONG PgPciGpuRoute(const PG_BLOCK *Graphics)
{
    return Graphics->PciBar | (Graphics->PciCommand & PCI_CMD_MEMORY);
}

BOOLEAN PgPciGpuAccess(ULONG Route, uint64_t Address)
{
    const ULONG bar = Route & ~(PG_BLOCK_LENGTH - 1);
    const uint64_t config = PCI_ECAM + (PCI_GPU_SLOT << 15);
    return (Address >= config && Address - config < 0x8000) ||
        (bar && Address >= bar && Address - bar < PG_BLOCK_LENGTH);
}

BOOLEAN PgPciGpuNotify(const PG_BLOCK *Graphics, ULONG Route, uint64_t Address, ULONG Bytes, uint64_t Queue)
{
    const ULONG bar = Route & ~(PG_BLOCK_LENGTH - 1);
    return bar && (Route & PCI_CMD_MEMORY) && Queue < PgVirtioQueueMax(Graphics) &&
        (Bytes == 2 || Bytes == 4) && Address == bar + PCI_NOTIFY + Queue * 4;
}

BOOLEAN PgPciGpuReadIsr(PG_BLOCK *Graphics, ULONG Route, uint64_t Address, ULONG Bytes, uint64_t *Value)
{
    const ULONG bar = Route & ~(PG_BLOCK_LENGTH - 1);
    if (!bar || !(Route & PCI_CMD_MEMORY) || Address != bar + PCI_ISR ||
        (Bytes != 1 && Bytes != 2 && Bytes != 4 && Bytes != 8))
        return FALSE;

    *Value = (ULONG)InterlockedExchange(&Graphics->Interrupt, 0);
    return TRUE;
}

BOOLEAN PgPciGpuKick(PG_BLOCK *Graphics, ULONG Queue)
{
    return (Graphics->PciCommand & PCI_CMD_MEMORY) && PgVirtioKick(Graphics, Queue) &&
        !(Graphics->PciCommand & PCI_CMD_INTX_DISABLE);
}

BOOLEAN PgBlockPciMmio(PG_BLOCK *Block, PG_BLOCK *Graphics, PG_BLOCK *Socket,
                       PG_BLOCK *Consoles, BOOLEAN Write,
                       uint64_t Address, ULONG Bytes, uint64_t *Value, PULONG Signal)
{
    if (Bytes != 1 && Bytes != 2 && Bytes != 4 && Bytes != 8)
        return FALSE;
    if (Address >= PCI_ECAM && Address - PCI_ECAM < 0x100000) {
        const ULONG reg = (ULONG)(Address - PCI_ECAM);
        const ULONG slot = reg >> 15;
        PG_BLOCK *device = NULL;
        if (slot == PCI_SLOT)
            device = Block;
        else if (slot == PCI_GPU_SLOT)
            device = Graphics;
        else if (slot == PCI_VSOCK_SLOT)
            device = Socket;
        else if (Consoles && slot >= PCI_CONSOLE_SLOT && slot < PCI_CONSOLE_SLOT + PG_CONSOLE_PORTS)
            device = &Consoles[slot - PCI_CONSOLE_SLOT];
        if (device && !(reg & 0x7000) && Bytes <= 0x1000 - (reg & 0xfff)) {
            if (Write)
                WriteConfig(device, reg & 0xfff, Bytes, (ULONG)*Value,
                            Consoles ? PCI_CONSOLE_BAR_WINDOW_SIZE : PCI_BAR_WINDOW_SIZE);
            else
                *Value = ReadConfig(device, reg & 0xfff, Bytes);
        } else if (!Write) {
            *Value = UINT64_MAX;
        }
        return TRUE;
    }
    if (Address < PCI_BAR_WINDOW ||
        Address - PCI_BAR_WINDOW >= (Consoles ? PCI_CONSOLE_BAR_WINDOW_SIZE : PCI_BAR_WINDOW_SIZE))
        return FALSE;

    if (Graphics && Graphics->PciBar && Address >= Graphics->PciBar &&
        Address - Graphics->PciBar < PG_BLOCK_LENGTH) {
        Block = Graphics;
    } else if (Socket && Socket->PciBar && Address >= Socket->PciBar &&
               Address - Socket->PciBar < PG_BLOCK_LENGTH) {
        Block = Socket;
    } else if (Consoles) {
        for (ULONG i = 0; i < PG_CONSOLE_PORTS; ++i) {
            const ULONG bar = Consoles[i].PciBar;
            if (bar && Address >= bar && Address - bar < PG_BLOCK_LENGTH) {
                Block = &Consoles[i];
                break;
            }
        }
    }
    if (Block->PciBar && (Block->PciCommand & PCI_CMD_MEMORY) && Address >= Block->PciBar &&
        Address - Block->PciBar < PG_BLOCK_LENGTH) {
        const ULONG reg = (ULONG)(Address - Block->PciBar);
        if (reg < 0x38)
            return Common(Block, Write, reg, Bytes, Value);
        if (reg >= PCI_NOTIFY && reg < PCI_NOTIFY + PgVirtioQueueMax(Block) * 4 &&
            !(reg & 3) && Write && (Bytes == 2 || Bytes == 4)) {
            BOOLEAN raise = FALSE;
            PgBlockMmio(Block, TRUE, PG_BLOCK_IPA + 0x050, 4, Value, &raise);
            if (raise && !(Block->PciCommand & PCI_CMD_INTX_DISABLE))
                *Signal = Block->Console ? PG_CONSOLE_IRQ :
                    (Block->Socket ? PG_VSOCK_IRQ : (Block->Gpu ? PG_GPU_IRQ : PG_BLOCK_IRQ_LABEL));
            return TRUE;
        }
        if (reg == PCI_ISR && !Write) {
            *Value = (ULONG)InterlockedExchange(&Block->Interrupt, 0);
            return TRUE;
        }
        if (reg >= PCI_DEVICE && reg < PCI_DEVICE + (Block->Gpu ? 16 : 8) && !Write)
            return PgBlockMmio(Block, FALSE, PG_BLOCK_IPA + 0x100 + reg - PCI_DEVICE, Bytes, Value, NULL);
    }
    if (!Write)
        *Value = 0;
    return TRUE;
}
