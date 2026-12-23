/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <ntifs.h>
#include "guest-private.h"

#define VBLK_SECTOR 512U
#define VBLK_MAX_IO (1024U * 1024U)
#define VBLK_F_RO (1ULL << 5)
#define VBLK_F_FLUSH (1ULL << 9)
#define VIRTIO_F_VERSION_1 (1ULL << 32)
#define VIRTIO_F_ACCESS_PLATFORM (1ULL << 33)
#define VIRTIO_ACK 1U
#define VIRTIO_DRIVER 2U
#define VIRTIO_DRIVER_OK 4U
#define VIRTIO_FEATURES_OK 8U
#define VIRTIO_NEEDS_RESET 64U
#define VIRTIO_FAILED 128U
#define VQ_NEXT 1U
#define VQ_WRITE 2U
#define VQ_NO_INTERRUPT 1U

NTSTATUS PgBlockOpen(PG_BLOCK *Block, HANDLE UserFile, BOOLEAN ReadOnly)
{
    PFILE_OBJECT file = NULL;
    ACCESS_MASK access = FILE_READ_DATA | FILE_READ_ATTRIBUTES | SYNCHRONIZE;
    if (!ReadOnly)
        access |= FILE_WRITE_DATA;
    NTSTATUS status = ObReferenceObjectByHandle(UserFile, access, *IoFileObjectType, UserMode,
                                               (PVOID *)&file, NULL);
    if (!NT_SUCCESS(status))
        return status;

    if (file->Flags & FO_VOLUME_OPEN || !(file->Flags & FO_SYNCHRONOUS_IO)) {
        status = STATUS_INVALID_PARAMETER;
    } else {
        status = ObOpenObjectByPointer(file, OBJ_KERNEL_HANDLE, NULL, access,
                                       *IoFileObjectType, KernelMode, &Block->File);
    }
    ObDereferenceObject(file);
    if (!NT_SUCCESS(status))
        return status;

    IO_STATUS_BLOCK io;
    FILE_FS_DEVICE_INFORMATION device;
    status = ZwQueryVolumeInformationFile(Block->File, &io, &device, sizeof(device), FileFsDeviceInformation);
    if (NT_SUCCESS(status) && (device.DeviceType != FILE_DEVICE_DISK ||
                              (device.Characteristics & FILE_REMOTE_DEVICE)))
        status = STATUS_INVALID_DEVICE_REQUEST;
    FILE_STANDARD_INFORMATION standard;
    if (NT_SUCCESS(status))
        status = ZwQueryInformationFile(Block->File, &io, &standard, sizeof(standard), FileStandardInformation);
    if (NT_SUCCESS(status)) {
        uint64_t bytes = (uint64_t)standard.EndOfFile.QuadPart;
        if (standard.Directory || standard.EndOfFile.QuadPart <= 0 || bytes % VBLK_SECTOR) {
            status = STATUS_INVALID_PARAMETER;
        } else {
            Block->Capacity = bytes / VBLK_SECTOR;
            Block->ReadOnly = ReadOnly;
        }
    }
    if (!NT_SUCCESS(status))
        PgBlockClose(Block);
    return status;
}

VOID PgBlockClose(PG_BLOCK *Block)
{
    if (Block->File) {
        ZwClose(Block->File);
        Block->File = NULL;
    }
}

static uint64_t Features(const PG_BLOCK *Block)
{
    const uint64_t common = VIRTIO_F_VERSION_1 | VIRTIO_F_ACCESS_PLATFORM |
        (Block->GpuEdid ? PG_GPU_F_EDID : 0U);
    if (Block->GpuArenaIpa && PgGpuRendererReady())
        return common | 1U | (1U << 3) | (1U << 4);
    return common |
        (PgVirtioDeviceId(Block) != 2 ? 0 : (Block->ReadOnly ? VBLK_F_RO : VBLK_F_FLUSH));
}

uint8_t *PgVirtioShared(const PG_BLOCK *Block, uint64_t Address, ULONG Bytes)
{
    if (Address < Block->PoolIpa || Bytes > Block->PoolSize ||
        Address - Block->PoolIpa > Block->PoolSize - Bytes)
        return NULL;
    return Block->Pool + (ULONG)(Address - Block->PoolIpa);
}

static BOOLEAN Gather(const PG_BLOCK *Block, const PG_VIRTQUEUE *Queue, const uint8_t *Desc, uint16_t Head,
                      PG_VIRTIO_BUFFER *Buffers, PULONG Count)
{
    uint16_t id = Head;
    for (ULONG i = 0; i < Queue->Num; ++i) {
        if (id >= Queue->Num)
            return FALSE;
        const uint8_t *d = Desc + 16 * id;
        const ULONG size = PgRead32(d + 8);
        const uint16_t flags = PgRead16(d + 12);
        uint8_t *buffer = PgVirtioShared(Block, PgRead64(d), size);
        if (!buffer || !size || (flags & ~(VQ_NEXT | VQ_WRITE)))
            return FALSE;
        Buffers[i] = (PG_VIRTIO_BUFFER){buffer, size, (BOOLEAN)((flags & VQ_WRITE) != 0)};
        if (!(flags & VQ_NEXT)) {
            *Count = i + 1;
            return TRUE;
        }
        id = PgRead16(d + 14);
    }
    return FALSE;
}

static uint8_t BlockRequest(PG_BLOCK *Block, PG_VIRTIO_BUFFER *Buffers, ULONG Count, PULONG Written)
{
    const uint8_t *header = Buffers[0].Data;
    const ULONG type = PgRead32(header);
    uint64_t sector = PgRead64(header + 8);
    IO_STATUS_BLOCK io;
    if (type == 4 && !Block->ReadOnly && Count == 2 &&
        (Block->DriverFeatures & VBLK_F_FLUSH))
        return NT_SUCCESS(ZwFlushBuffersFile(Block->File, &io)) ? 0 : 1;

    if (type == 8 && Count == 3 && Buffers[1].Write && Buffers[1].Size >= 20) {
        static const char serial[20] = "Piano Android Disk";
        RtlCopyMemory(Buffers[1].Data, serial, sizeof(serial));
        *Written = sizeof(serial);
        return 0;
    }
    if (type != 0 && type != 1)
        return 2;
    if (Count < 3 || (type == 1 && Block->ReadOnly))
        return 1;

    ULONG length = 0;
    for (ULONG i = 1; i + 1 < Count; ++i) {
        const PG_VIRTIO_BUFFER *part = &Buffers[i];
        if (part->Write != (type == 0) || part->Size > VBLK_MAX_IO - length)
            return 1;
        length += part->Size;
    }
    if (length % VBLK_SECTOR || sector >= Block->Capacity || length / VBLK_SECTOR > Block->Capacity - sector)
        return 1;

    LARGE_INTEGER offset;
    offset.QuadPart = sector * VBLK_SECTOR;
    for (ULONG i = 1; i + 1 < Count; ++i) {
        const PG_VIRTIO_BUFFER *part = &Buffers[i];
        NTSTATUS status;
        if (type == 0) {
            status = ZwReadFile(Block->File, NULL, NULL, NULL, &io, part->Data, part->Size, &offset, NULL);
        } else {
            status = ZwWriteFile(Block->File, NULL, NULL, NULL, &io, part->Data, part->Size, &offset, NULL);
        }
        if (!NT_SUCCESS(status) || io.Information != part->Size)
            return 1;
        if (type == 0)
            *Written += part->Size;
        offset.QuadPart += part->Size;
    }
    if (type == 0)
        ++Block->Reads;
    else
        ++Block->Writes;
    return 0;
}

static BOOLEAN ProcessQueue(PG_BLOCK *Block, PG_VIRTQUEUE *Queue)
{
    uint8_t *desc = PgVirtioShared(Block, Queue->Desc, 16 * Queue->Num);
    uint8_t *avail = PgVirtioShared(Block, Queue->Avail, 4 + 2 * Queue->Num);
    uint8_t *used = PgVirtioShared(Block, Queue->Used, 4 + 8 * Queue->Num);
    KeMemoryBarrier();
    const uint16_t pending = (uint16_t)(PgRead16(avail + 2) - Queue->LastAvail);
    if (pending > Queue->Num) {
        Block->Status |= VIRTIO_NEEDS_RESET;
        ++Block->Errors;
        return FALSE;
    }

    const uint16_t before = Queue->LastUsed;
    for (ULONG i = 0; i < pending; ++i) {
        const ULONG slot = Queue->LastAvail % Queue->Num;
        const uint16_t head = PgRead16(avail + 4 + 2 * slot);
        PG_VIRTIO_BUFFER buffers[PG_BLOCK_QMAX];
        ULONG count, written = 0;
        if (!Gather(Block, Queue, desc, head, buffers, &count) ||
            (!Block->Socket && !Block->Console && buffers[0].Write) ||
            (PgVirtioDeviceId(Block) == 2 && (count < 2 || buffers[0].Size < 16 || !buffers[count - 1].Write))) {
            Block->Status |= VIRTIO_NEEDS_RESET;
            ++Block->Errors;
            break;
        }
        if (Block->Socket) {
            if (Queue == &Block->Queues[0]) {
                if (!PgVsockReceive(Block->Socket, buffers, count, &written))
                    break;
            } else if (Queue == &Block->Queues[1]) {
                PgVsockSend(Block->Socket, buffers, count);
            } else {
                break; // Event buffers stay posted until reset is needed.
            }
        } else if (Block->Console) {
            if (Queue == &Block->Queues[0]) {
                if (!PgConsoleRead(Block->Console, buffers, count, &written))
                    break;
            } else {
                PgConsoleWrite(Block->Console, buffers, count);
            }
        } else if (Block->Gpu) {
            written = PgGpuRequest(Block, Queue == &Block->Queues[1], buffers, count);
        } else {
            const uint8_t reply = BlockRequest(Block, buffers, count, &written);
            *buffers[count - 1].Data = reply;
            ++written;
            if (reply)
                ++Block->Errors;
        }

        uint8_t *elem = used + 4 + 8 * (Queue->LastUsed % Queue->Num);
        PgWrite32(elem, head);
        PgWrite32(elem + 4, written);
        KeMemoryBarrier();
        PgWrite16(used + 2, ++Queue->LastUsed);
        ++Queue->LastAvail;
        ++Block->Completed;
    }
    KeMemoryBarrier();
    if (Queue->LastUsed != before && !(PgRead16(avail) & VQ_NO_INTERRUPT)) {
        InterlockedOr(&Block->Interrupt, 1);
        return TRUE;
    }
    return FALSE;
}

BOOLEAN PgVirtioKick(PG_BLOCK *Device, ULONG Queue)
{
    return Queue < PgVirtioQueueMax(Device) && Device->Queues[Queue].Ready &&
        (Device->Status & (VIRTIO_DRIVER_OK | VIRTIO_NEEDS_RESET | VIRTIO_FAILED)) == VIRTIO_DRIVER_OK &&
        ProcessQueue(Device, &Device->Queues[Queue]);
}

BOOLEAN PgVirtioPollRx(PG_BLOCK *Device)
{
    return PgVirtioKick(Device, 0);
}

ULONG PgVirtioQueueMax(const PG_BLOCK *Device)
{
    return Device->Socket ? 3U : (Device->Gpu || Device->Console ? 2U : 1U);
}

PG_VIRTQUEUE *PgVirtioQueue(PG_BLOCK *Device)
{
    return Device->QueueSel < PgVirtioQueueMax(Device) ? &Device->Queues[Device->QueueSel] : NULL;
}

ULONG PgVirtioDeviceId(const PG_BLOCK *Device)
{
    if (Device->Socket)
        return 19;
    if (Device->Gpu)
        return 16;
    return Device->Console ? 3 : 2;
}

static VOID Reset(PG_BLOCK *Block)
{
    RtlZeroMemory(Block->Queues, sizeof(Block->Queues));
    Block->DeviceFeaturesSel = Block->DriverFeaturesSel = Block->QueueSel = 0;
    Block->Status = 0;
    InterlockedExchange(&Block->Interrupt, 0);
    Block->DriverFeatures = 0;
    if (Block->Gpu)
        PgGpuReset(Block->Gpu);
    if (Block->Socket)
        PgVsockReset(Block->Socket);
    if (Block->Console) {
        Block->Console->PendingBytes = 0;
        Block->Console->ReplyBytes = 0;
    }
}

static VOID StoreStatus(PG_BLOCK *Block, ULONG Value)
{
    if (!Value) {
        Reset(Block);
        return;
    }
    const ULONG valid = VIRTIO_ACK | VIRTIO_DRIVER | VIRTIO_FEATURES_OK | VIRTIO_DRIVER_OK | VIRTIO_FAILED;
    if ((Value & ~valid) || (Value & Block->Status) != Block->Status)
        return;
    if (Value & VIRTIO_FEATURES_OK) {
        const uint64_t required = VIRTIO_F_VERSION_1 | VIRTIO_F_ACCESS_PLATFORM;
        if ((Block->DriverFeatures & required) != required || (Block->DriverFeatures & ~Features(Block)))
            Value &= ~(VIRTIO_FEATURES_OK | VIRTIO_DRIVER_OK);
    }
    if (!(Value & VIRTIO_FEATURES_OK) || !Block->Queues[0].Ready)
        Value &= ~VIRTIO_DRIVER_OK;
    Block->Status = Value;
}

static VOID StoreQueue(PG_BLOCK *Block, ULONG Register, ULONG Value)
{
    PG_VIRTQUEUE *Queue = PgVirtioQueue(Block);
    if (!Queue)
        return;
    if (Register == 0x044 && !Value) {
        Queue->Ready = FALSE;
        Queue->LastAvail = Queue->LastUsed = 0;
        return;
    }
    if (Queue->Ready)
        return;
    switch (Register) {
        case 0x038:
            if (Value && Value <= PG_BLOCK_QMAX && !(Value & (Value - 1)))
                Queue->Num = Value;
            break;
        case 0x044:
            if (Value == 1 && Queue->Num && !(Queue->Desc & 15) && !(Queue->Avail & 1) &&
                !(Queue->Used & 3) &&
                PgVirtioShared(Block, Queue->Desc, 16 * Queue->Num) &&
                PgVirtioShared(Block, Queue->Avail, 4 + 2 * Queue->Num) &&
                PgVirtioShared(Block, Queue->Used, 4 + 8 * Queue->Num))
                Queue->Ready = TRUE;
            break;
        case 0x080: Queue->Desc = (Queue->Desc & 0xffffffff00000000ULL) | Value; break;
        case 0x084: Queue->Desc = (Queue->Desc & 0xffffffffULL) | ((uint64_t)Value << 32); break;
        case 0x090: Queue->Avail = (Queue->Avail & 0xffffffff00000000ULL) | Value; break;
        case 0x094: Queue->Avail = (Queue->Avail & 0xffffffffULL) | ((uint64_t)Value << 32); break;
        case 0x0a0: Queue->Used = (Queue->Used & 0xffffffff00000000ULL) | Value; break;
        case 0x0a4: Queue->Used = (Queue->Used & 0xffffffffULL) | ((uint64_t)Value << 32); break;
    }
}

static ULONG ReadCommon(PG_BLOCK *Block, ULONG Register)
{
    const PG_VIRTQUEUE *Queue = PgVirtioQueue(Block);
    switch (Register) {
        case 0x000: return 0x74726976U;
        case 0x004: return 2;
        case 0x008: return PgVirtioDeviceId(Block);
        case 0x00c: return 0x4f4e4150U;
        case 0x010:
            return Block->DeviceFeaturesSel < 2 ?
                (ULONG)(Features(Block) >> (32 * Block->DeviceFeaturesSel)) : 0;
        case 0x034: return Queue ? PG_BLOCK_QMAX : 0;
        case 0x044: return Queue && Queue->Ready;
        case 0x060: return (ULONG)InterlockedCompareExchange(&Block->Interrupt, 0, 0);
        case 0x070: return Block->Status;
        default: return 0;
    }
}

BOOLEAN PgBlockMmio(PG_BLOCK *Block, BOOLEAN Write, uint64_t Address, ULONG Bytes,
                    uint64_t *Value, PBOOLEAN Signal)
{
    if (Address < PG_BLOCK_IPA || Address - PG_BLOCK_IPA >= PG_BLOCK_LENGTH)
        return FALSE;

    const ULONG reg = (ULONG)(Address - PG_BLOCK_IPA);
    if (reg >= 0x100) {
        if (!Write) {
            *Value = 0;
            if (Block->Gpu) {
                if (reg == 0x108 && Bytes == 4)
                    *Value = 1; // One scanout.
                if (reg == 0x10c && Bytes == 4 && Block->GpuArenaIpa && PgGpuRendererReady())
                    *Value = 1; // One gfxstream Vulkan capset.
            } else if (reg < 0x108 && Bytes <= 0x108 - reg)
                for (ULONG i = 0; i < Bytes; ++i)
                    *Value |= (((Block->Socket ? PG_VSOCK_GUEST : Block->Capacity) >> (8 * (reg - 0x100 + i))) & 0xff) << (8 * i);
        }
        return TRUE;
    }
    if (Bytes != 4 || (reg & 3))
        return FALSE;

    if (!Write) {
        *Value = ReadCommon(Block, reg);
        return TRUE;
    }
    switch (reg) {
        case 0x014: Block->DeviceFeaturesSel = (ULONG)*Value; break;
        case 0x020:
            if (Block->DriverFeaturesSel < 2 && !(Block->Status & VIRTIO_FEATURES_OK)) {
                const ULONG shift = 32 * Block->DriverFeaturesSel;
                const uint64_t mask = 0xffffffffULL << shift;
                Block->DriverFeatures = (Block->DriverFeatures & ~mask) | ((uint64_t)(ULONG)*Value << shift);
            }
            break;
        case 0x024: Block->DriverFeaturesSel = (ULONG)*Value; break;
        case 0x030: Block->QueueSel = (ULONG)*Value; break;
        case 0x050:
            *Signal = *Value < PgVirtioQueueMax(Block) && PgVirtioKick(Block, (ULONG)*Value);
            break;
        case 0x064: InterlockedAnd(&Block->Interrupt, ~(LONG)*Value); break;
        case 0x070: StoreStatus(Block, (ULONG)*Value); break;
        default: StoreQueue(Block, reg, (ULONG)*Value); break;
    }
    return TRUE;
}
