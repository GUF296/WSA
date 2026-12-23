/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Guest lifecycle follows the AuxiliaryOS Gunyah backend:
 * assign, share, configure, init, run, stop/reset, reclaim and restore.
 */
#include <ntifs.h>
#include <stdlib.h>
#include "guest-private.h"
#include "guest-ram-plan.h"

#define PG_VM_TAG 'vGgP'
#define PG_INVALID_PARCEL UINT32_MAX
#define PG_UART 0x09000000ULL
#define PG_DOORBELL 0xc6008012U
#define PG_RUN 0xc6008065U
#define PG_FDT_MAGIC 0xedfe0dd0U
#define PG_RUN_LIMIT 300000U
#define PG_DMA_MIN_GRANULE (512U * 1024U)
#define PG_PARCEL_EXTENTS ((PG_RM_MAX_FRAGMENTS * PG_RM_PACKET_BODY - 28U) / 16U)
#define PG_GPU_RENDERER_RINGS 1
#define PG_GPU_RENDERER_COLOR_BUFFERS 2
#define PG_GPU_RENDERER_PIXEL_TRANSFER 3
#define PG_GPU_RENDERER_APP_WINDOWS 4

typedef struct {
    uint8_t *Address;
    uint64_t Physical;
    ULONG AllocationBytes; // Nonzero only at the head of a contiguous allocation.
} PG_RAM_CHUNK;

typedef struct {
    PMDL Mdl;
    uint8_t *View;
} PG_RAM_BATCH_VIEW;

typedef struct {
    PG_RM_CHANNEL Rm;
    PG_SCM_SESSION Scm;
    PG_GUEST_RESULT *Result;
    PG_RAM_CHUNK *Chunks;
    PG_PHYS_EXTENT *Extents;
    PG_RAM_BATCH_VIEW Batches[PG_RAM_BATCHES];
    ULONG BatchCount;
    PG_GUEST_REQUEST Header;
    PG_GUEST_SEGMENT Segments[3];
    uint8_t Command[PG_GUEST_COMMAND];
    uint32_t ChunkCount, ExtentCount, Parcel, UartMask, UartReg[20];
    uint64_t RamBytes, Cpu[PG_ANDROID_CPUS_MAX], Doorbell, BlockBell, GpuBell, SocketBell, ConsoleBell;
    ULONG RequestedCpus;
    ULONG SecondaryCalls[PG_ANDROID_CPUS_MAX];
    KMUTEX Devices;
    volatile LONG StopWorker, WorkerExited, WorkerStatus;
    KMUTEX GraphicsLock;
    KEVENT GraphicsKick;
    BOOLEAN AsyncGraphics;
    volatile LONG GraphicsRoute, GraphicsPending, GraphicsStatus, StopGraphics;
    PG_BLOCK Block, Graphics, Socket, Consoles[PG_CONSOLE_PORTS];
    PG_CONSOLE ConsolePorts[PG_CONSOLE_PORTS];
    PG_PHYS_EXTENT BlockExtents[(PG_GPU_DISPLAY_POOL + PG_GPU_LARGE_ARENA_SIZE) / PG_DMA_MIN_GRANULE];
    PMDL BlockMdl, GpuArenaMdl;
    PVOID GpuArenaView;
    BOOLEAN GpuArenaLeaseTimedOut;
    ULONG BlockExtentCount;
    uint32_t BlockParcel;
    BOOLEAN Allocated, Configured, Started, Uncertain;
    BOOLEAN InputQueued, AndroidPrompt;
} PG_GUEST;

static volatile LONG Quarantined;
static FAST_MUTEX GpuWindowLock;
static KEVENT GpuWindowReleased;
static PEPROCESS GpuWindowProcess;
static PG_GPU_WINDOW GpuWindow;
static BOOLEAN GpuWindowLeased, GpuWindowClosing;
static KEVENT GpuRendererCommandEvent;
static KEVENT GpuRendererReplyEvent;
static volatile LONG GpuRendererOnline;
static ULONG GpuSequence, GpuQueued, GpuRead, GpuReplyLength, GpuReplyType;
static uint8_t *GpuCommand;
static uint8_t GpuReply[PG_GPU_REPLY_MAX];
static uint8_t *GpuPixels;
static ULONG GpuPixelBytes;
static BOOLEAN GpuPixelUpload, GpuPixelsTransferred;

VOID PianoGpuInitialize(VOID)
{
    ExInitializeFastMutex(&GpuWindowLock);
    KeInitializeEvent(&GpuWindowReleased, NotificationEvent, TRUE);
    KeInitializeEvent(&GpuRendererCommandEvent, NotificationEvent, FALSE);
    KeInitializeEvent(&GpuRendererReplyEvent, NotificationEvent, FALSE);
}

NTSTATUS PianoGpuWindow(PG_GPU_WINDOW *Window)
{
    NTSTATUS status = STATUS_DEVICE_NOT_READY;
    ExAcquireFastMutex(&GpuWindowLock);
    if (GpuWindowProcess == PsGetCurrentProcess() && !GpuWindowLeased && !GpuWindowClosing) {
        GpuWindowLeased = TRUE;
        KeClearEvent(&GpuWindowReleased);
        *Window = GpuWindow;
        status = STATUS_SUCCESS;
    }
    ExReleaseFastMutex(&GpuWindowLock);
    return status;
}

NTSTATUS PianoGpuRelease(VOID)
{
    NTSTATUS status = STATUS_DEVICE_NOT_READY;
    ExAcquireFastMutex(&GpuWindowLock);
    if (GpuWindowProcess == PsGetCurrentProcess() && GpuWindowLeased) {
        InterlockedExchange(&GpuRendererOnline, FALSE);
        KeSetEvent(&GpuRendererCommandEvent, IO_NO_INCREMENT, FALSE);
        KeSetEvent(&GpuRendererReplyEvent, IO_NO_INCREMENT, FALSE);
        GpuWindowLeased = FALSE;
        KeSetEvent(&GpuWindowReleased, IO_NO_INCREMENT, FALSE);
        status = STATUS_SUCCESS;
    }
    ExReleaseFastMutex(&GpuWindowLock);
    return status;
}

BOOLEAN PgGpuRendererReady(VOID)
{
    return InterlockedCompareExchange(&GpuRendererOnline, 0, 0) != 0;
}

BOOLEAN PgGpuRendererMirrorsColorBuffers(VOID)
{
    return InterlockedCompareExchange(&GpuRendererOnline, 0, 0) >= PG_GPU_RENDERER_COLOR_BUFFERS;
}

BOOLEAN PgGpuRendererTransfersColorBuffers(VOID)
{
    return InterlockedCompareExchange(&GpuRendererOnline, 0, 0) >= PG_GPU_RENDERER_PIXEL_TRANSFER;
}

BOOLEAN PgGpuRendererAppWindows(VOID)
{
    return InterlockedCompareExchange(&GpuRendererOnline, 0, 0) == PG_GPU_RENDERER_APP_WINDOWS;
}

NTSTATUS PianoGpuRendererControl(ULONG Control, PVOID Buffer, ULONG Input, ULONG Output, PULONG Returned)
{
    const ULONG header = 8;
    uint8_t *bytes = Buffer;
    NTSTATUS status = STATUS_DEVICE_NOT_READY;
    BOOLEAN waited = FALSE;
retry:
    ExAcquireFastMutex(&GpuWindowLock);
    if (GpuWindowProcess != PsGetCurrentProcess() || !GpuWindowLeased || !GpuCommand)
        goto out;
    if (GpuWindowClosing) {
        status = Control == PG_GPU_READ_IOCTL ? STATUS_SUCCESS : STATUS_DELETE_PENDING;
        goto out;
    }
    if (Control == PG_GPU_ENABLE_IOCTL && !Output && !PgGpuRendererReady() &&
        (!Input || (Input == sizeof(ULONG) && (PgRead32(bytes) == PG_GPU_RENDERER_COLOR_BUFFERS ||
                                              PgRead32(bytes) == PG_GPU_RENDERER_PIXEL_TRANSFER ||
                                              PgRead32(bytes) == PG_GPU_RENDERER_APP_WINDOWS)))) {
        InterlockedExchange(&GpuRendererOnline, Input ? (LONG)PgRead32(bytes) : PG_GPU_RENDERER_RINGS);
        status = STATUS_SUCCESS;
    } else if (Control == PG_GPU_READ_IOCTL && !Input && Output >= header && PgGpuRendererReady() &&
               GpuQueued && !GpuRead) {
        if (Output - header < GpuQueued) {
            status = STATUS_BUFFER_TOO_SMALL;
        } else {
            PgWrite32(bytes, GpuSequence);
            PgWrite32(bytes + 4, GpuQueued);
            RtlCopyMemory(bytes + header, GpuCommand, GpuQueued);
            *Returned = header + GpuQueued;
            GpuRead = GpuQueued;
            KeClearEvent(&GpuRendererCommandEvent);
            status = STATUS_SUCCESS;
        }
    } else if (Control == PG_GPU_REPLY_IOCTL && !Output && Input >= header && PgGpuRendererReady() &&
               GpuQueued && GpuRead && PgRead32(bytes) == GpuSequence) {
        const ULONG reply = PgRead32(bytes + 4);
        const ULONG length = Input - header;
        if (length > sizeof(GpuReply) || (reply == 0x1100 && GpuPixels && !GpuPixelsTransferred) ||
            !((reply >= 0x1100 && reply <= 0x1106) || (reply >= 0x1200 && reply <= 0x1205))) {
            status = STATUS_INVALID_PARAMETER;
        } else {
            if (length)
                RtlCopyMemory(GpuReply, bytes + header, length);
            GpuReplyLength = length;
            GpuReplyType = reply;
            GpuQueued = GpuRead = 0;
            KeSetEvent(&GpuRendererReplyEvent, IO_NO_INCREMENT, FALSE);
            status = STATUS_SUCCESS;
        }
    } else if (Control == PG_GPU_PIXELS_IOCTL && Input >= 4 && GpuQueued && GpuRead &&
               GpuPixels && !GpuPixelsTransferred && PgRead32(bytes) == GpuSequence) {
        status = STATUS_INVALID_BUFFER_SIZE;
        if (GpuPixelUpload && Input == 4 && Output == GpuPixelBytes) {
            RtlCopyMemory(bytes, GpuPixels, GpuPixelBytes);
            *Returned = GpuPixelBytes;
            GpuPixelsTransferred = TRUE;
            status = STATUS_SUCCESS;
        } else if (!GpuPixelUpload && !Output && Input - 4 == GpuPixelBytes) {
            RtlCopyMemory(GpuPixels, bytes + 4, GpuPixelBytes);
            GpuPixelsTransferred = TRUE;
            status = STATUS_SUCCESS;
        }
    } else if (Control == PG_GPU_READ_IOCTL && !Input && Output >= header && !PgGpuRendererReady()) {
        status = STATUS_SUCCESS;
    } else if (Control == PG_GPU_READ_IOCTL && !Input && Output >= header && !waited) {
        LARGE_INTEGER timeout = { .QuadPart = -500000LL };
        ExReleaseFastMutex(&GpuWindowLock);
        KeWaitForSingleObject(&GpuRendererCommandEvent, Executive, KernelMode, FALSE, &timeout);
        waited = TRUE;
        goto retry;
    }
out:
    ExReleaseFastMutex(&GpuWindowLock);
    return status;
}

static ULONG ForwardGpu(const uint8_t *Command, ULONG Length, uint8_t *Payload, PULONG PayloadBytes,
                        uint8_t *Pixels, ULONG PixelBytes, BOOLEAN Upload)
{
    const ULONG failure = 0x1200;
    ExAcquireFastMutex(&GpuWindowLock);
    if (!PgGpuRendererReady() || !GpuCommand || Length > PG_GPU_COMMAND_MAX || GpuQueued) {
        ExReleaseFastMutex(&GpuWindowLock);
        *PayloadBytes = 0;
        return failure;
    }
    ++GpuSequence;
    RtlCopyMemory(GpuCommand, Command, Length);
    GpuQueued = Length;
    GpuRead = GpuReplyLength = 0;
    GpuReplyType = failure;
    GpuPixels = Pixels;
    GpuPixelBytes = PixelBytes;
    GpuPixelUpload = Upload;
    GpuPixelsTransferred = FALSE;
    KeClearEvent(&GpuRendererReplyEvent);
    KeSetEvent(&GpuRendererCommandEvent, IO_NO_INCREMENT, FALSE);
    ExReleaseFastMutex(&GpuWindowLock);

    LARGE_INTEGER deadline = { .QuadPart = -20000000LL };
    NTSTATUS status = KeWaitForSingleObject(&GpuRendererReplyEvent, Executive, KernelMode, FALSE, &deadline);
    ExAcquireFastMutex(&GpuWindowLock);
    ULONG reply = failure;
    if (status == STATUS_SUCCESS && PgGpuRendererReady() && GpuReplyLength <= *PayloadBytes) {
        reply = GpuReplyType;
        *PayloadBytes = GpuReplyLength;
        RtlCopyMemory(Payload, GpuReply, GpuReplyLength);
    } else {
        *PayloadBytes = 0;
        InterlockedExchange(&GpuRendererOnline, FALSE);
        KeSetEvent(&GpuRendererCommandEvent, IO_NO_INCREMENT, FALSE);
    }
    GpuQueued = GpuRead = 0;
    GpuPixels = NULL;
    GpuPixelBytes = 0;
    ExReleaseFastMutex(&GpuWindowLock);
    return reply;
}

ULONG PgGpuForward(const uint8_t *Command, ULONG Length, uint8_t *Payload, PULONG PayloadBytes)
{
    return ForwardGpu(Command, Length, Payload, PayloadBytes, NULL, 0, FALSE);
}

ULONG PgGpuForwardPixels(const uint8_t *Command, ULONG Length, uint8_t *Pixels, ULONG Bytes, BOOLEAN Upload)
{
    uint8_t ignored;
    ULONG payloadBytes = 0;
    return ForwardGpu(Command, Length, &ignored, &payloadBytes, Pixels, Bytes, Upload);
}

static VOID Event(PG_GUEST *Vm, uint32_t Stage, uint32_t Operation, NTSTATUS Status, uint32_t RmError, uint64_t Detail)
{
    PG_GUEST_RESULT *result = Vm->Result;
    if (result->Events < PG_GUEST_TRACE) {
        PG_GUEST_EVENT *event = &result->Trace[result->Events++];
        *event = (PG_GUEST_EVENT){Stage, Operation, (uint32_t)Status, RmError, Detail};
    }
}

static BOOLEAN Overlaps(uint64_t A, uint64_t Sa, uint64_t B, uint64_t Sb)
{
    return A < B + Sb && B < A + Sa;
}

static NTSTATUS Verify(PG_GUEST *Vm, const UCHAR *Input, ULONG Bytes)
{
    if (Bytes < sizeof(PG_GUEST_REQUEST) || Bytes > PG_ANDROID_INPUT_LIMIT)
        return STATUS_INVALID_BUFFER_SIZE;
    RtlCopyMemory(&Vm->Header, Input, sizeof(Vm->Header));
    const PG_GUEST_REQUEST *h = &Vm->Header;
    const BOOLEAN android = h->Kind == GuestAndroid;
    const BOOLEAN block = (h->Flags & PG_GUEST_BLOCK) != 0;
    const BOOLEAN handle = (h->Reserved[0] || h->Reserved[1]);
    const BOOLEAN ram4g = (h->Flags & PG_GUEST_RAM_4G) != 0;
    const BOOLEAN ramMiB = (h->Flags & PG_GUEST_RAM_MIB) != 0;
    const uint64_t memory = ram4g ? PG_ANDROID_RAM_4G :
        (ramMiB ? (uint64_t)h->MemoryBytes << 20 : h->MemoryBytes);
    const ULONG cpuCount = (h->Flags & PG_GUEST_CPU_MASK) >> PG_GUEST_CPU_SHIFT;
    const ULONG pciFlags = PG_GUEST_GPU | PG_GUEST_VSOCK | PG_GUEST_CUTTLEFISH_CONSOLE;
    const ULONG androidFlags = PG_GUEST_LEND | PG_GUEST_BLOCK | PG_GUEST_BLOCK_RO | PG_GUEST_BLOCK_PCI |
        pciFlags | PG_GUEST_INTERACTIVE | PG_GUEST_RAM_4G | PG_GUEST_SMP | PG_GUEST_LARGE_DMA |
        PG_GUEST_GPU_ARENA | PG_GUEST_GPU_LARGE_ARENA | PG_GUEST_RAM_MIB | PG_GUEST_DISPLAY_DMA |
        PG_GUEST_CPU_MASK;
    if (!android && Bytes > PG_GUEST_INPUT_LIMIT)
        return STATUS_INVALID_BUFFER_SIZE;
    if (h->Magic != PG_GUEST_MAGIC || h->Version != 1 || h->Size != Bytes ||
        (!android && h->Kind != GuestFixture && h->Kind != GuestLinux) ||
        (h->Flags & ~(android ? androidFlags : PG_GUEST_LEND | PG_GUEST_DISPLAY)) ||
        (android && (!(h->Flags & PG_GUEST_LEND) || (!block && h->CommandBytes) || h->EntryOffset ||
                     h->Base != 0x80000000U || memory < PG_ANDROID_RAM_MIN)) ||
        (ram4g && (h->MemoryBytes || ramMiB)) || (ramMiB && memory <= PG_ANDROID_RAM_4G) ||
        (cpuCount && (!(h->Flags & PG_GUEST_SMP) || cpuCount < 3 || cpuCount > PG_ANDROID_CPUS_MAX)) ||
        (!block && (h->Flags & (PG_GUEST_BLOCK_RO | PG_GUEST_BLOCK_PCI))) || block != handle ||
        ((h->Flags & pciFlags) && !(h->Flags & PG_GUEST_BLOCK_PCI)) ||
        ((h->Flags & PG_GUEST_INTERACTIVE) && !(h->Flags & PG_GUEST_GPU)) ||
        ((h->Flags & (PG_GUEST_LARGE_DMA | PG_GUEST_GPU_ARENA)) && !(h->Flags & PG_GUEST_GPU)) ||
        ((h->Flags & PG_GUEST_DISPLAY_DMA) && !(h->Flags & PG_GUEST_GPU_LARGE_ARENA)) ||
        ((h->Flags & PG_GUEST_GPU_LARGE_ARENA) &&
         (h->Flags & (PG_GUEST_GPU_ARENA | PG_GUEST_LARGE_DMA)) != (PG_GUEST_GPU_ARENA | PG_GUEST_LARGE_DMA)) ||
        ((h->Flags & PG_GUEST_DISPLAY) && (h->Kind != GuestLinux || h->CommandBytes || !(h->Flags & PG_GUEST_LEND))) ||
        h->LimitToLowMemory > 1 ||
        (h->Base && h->Base != 0x80000000U) ||
        memory < PG_GUEST_CHUNK || memory > (android ? PG_ANDROID_RAM_MAX : PG_GUEST_LIMIT) ||
        memory % PG_GUEST_CHUNK || h->EntryOffset >= memory || h->EntryOffset % 4 ||
        h->ImageBytes > memory - h->EntryOffset ||
        (h->Kind == GuestFixture && memory != PG_GUEST_CHUNK && memory != 2 * PG_GUEST_CHUNK) ||
        h->DtbOffset >= memory || !h->DtbLength || h->DtbLength > PG_GUEST_CHUNK ||
        h->DtbLength % PAGE_SIZE || h->DtbOffset % PAGE_SIZE || h->DtbLength > memory - h->DtbOffset ||
        h->Segments < 2 || h->Segments > RTL_NUMBER_OF(Vm->Segments) ||
        h->CommandBytes > PG_GUEST_COMMAND || (h->Kind == GuestFixture && h->CommandBytes))
        return STATUS_INVALID_PARAMETER;

    const ULONG segmentBytes = h->Segments * sizeof(PG_GUEST_SEGMENT);
    const ULONG end = sizeof(*h) + segmentBytes + h->CommandBytes;
    if (end > Bytes)
        return STATUS_INVALID_BUFFER_SIZE;
    RtlCopyMemory(Vm->Segments, Input + sizeof(*h), segmentBytes);
    RtlCopyMemory(Vm->Command, Input + sizeof(*h) + segmentBytes, h->CommandBytes);

    BOOLEAN dtb = FALSE, entry = FALSE;
    for (ULONG i = 0; i < h->Segments; ++i) {
        const PG_GUEST_SEGMENT *part = &Vm->Segments[i];
        if (part->Reserved || !part->Bytes || part->FileOffset < end || part->FileOffset > Bytes ||
            part->Bytes > Bytes - part->FileOffset || part->GuestOffset >= memory ||
            part->Bytes > memory - part->GuestOffset ||
            (uint64_t)part->GuestOffset + part->Bytes > PG_ANDROID_RAM_4G)
            return STATUS_INVALID_PARAMETER;
        for (ULONG j = 0; j < i; ++j) {
            if (Overlaps(part->GuestOffset, part->Bytes, Vm->Segments[j].GuestOffset, Vm->Segments[j].Bytes))
                return STATUS_INVALID_PARAMETER;
        }
        if (part->GuestOffset == h->DtbOffset && part->Bytes == h->DtbLength) {
            const uint8_t *blob = Input + part->FileOffset;
            const uint32_t fdtSize = _byteswap_ulong(PgRead32(blob + 4));
            dtb = PgRead32(blob) == PG_FDT_MAGIC && fdtSize >= 40 && fdtSize <= h->DtbLength;
        } else if (h->EntryOffset >= part->GuestOffset && h->EntryOffset - part->GuestOffset + 4 <= part->Bytes)
            entry = TRUE;
    }
    Vm->RamBytes = memory;
    Vm->RequestedCpus = cpuCount ? cpuCount : (h->Flags & PG_GUEST_SMP ? 2 : 1);
    return dtb && entry ? STATUS_SUCCESS : STATUS_DATA_ERROR;
}

static VOID AppendDmaExtents(PG_GUEST *Vm, PMDL Mdl, ULONG Bytes, ULONG Granule)
{
    const PFN_NUMBER *pages = MmGetMdlPfnArray(Mdl);
    for (ULONG offset = 0; offset < Bytes; offset += Granule) {
        const uint64_t physical = (uint64_t)pages[offset >> PAGE_SHIFT] << PAGE_SHIFT;
        PG_PHYS_EXTENT *last = Vm->BlockExtentCount ? &Vm->BlockExtents[Vm->BlockExtentCount - 1] : NULL;
        if (last && last->Physical + last->Size == physical)
            last->Size += Granule;
        else
            Vm->BlockExtents[Vm->BlockExtentCount++] = (PG_PHYS_EXTENT){physical, Granule, FALSE};
    }
}

static NTSTATUS MapGpuArena(PG_GUEST *Vm)
{
    const uint64_t address = Vm->Block.PoolIpa + Vm->Block.PoolSize;
    const ULONG bytes = Vm->Graphics.GpuArenaBytes;
    if (address & (bytes - 1))
        return STATUS_INVALID_PARAMETER;
    PVOID tail = (uint8_t *)MmGetMdlVirtualAddress(Vm->BlockMdl) + Vm->Block.PoolSize;
    Vm->GpuArenaMdl = IoAllocateMdl(tail, bytes, FALSE, FALSE, NULL);
    if (!Vm->GpuArenaMdl)
        return STATUS_INSUFFICIENT_RESOURCES;
    IoBuildPartialMdl(Vm->BlockMdl, Vm->GpuArenaMdl, tail, bytes);
    // Map only the reserved tail. Virtqueue descriptors and block I/O use
    // the separate prefix, while RM accepts both through the original SGL.
    __try {
        Vm->GpuArenaView = MmMapLockedPagesSpecifyCache(Vm->GpuArenaMdl, UserMode, MmCached, NULL,
                                                       FALSE, NormalPagePriority);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return GetExceptionCode();
    }
    if (!Vm->GpuArenaView)
        return STATUS_INSUFFICIENT_RESOURCES;
    uint8_t *command = ExAllocatePool2(POOL_FLAG_NON_PAGED, PG_GPU_COMMAND_MAX, PG_VM_TAG);
    if (!command)
        return STATUS_INSUFFICIENT_RESOURCES;
    Vm->Graphics.GpuArenaIpa = address;
    ExAcquireFastMutex(&GpuWindowLock);
    GpuWindow = (PG_GPU_WINDOW){(uint64_t)(ULONG_PTR)Vm->GpuArenaView, address, bytes, 0};
    GpuWindowProcess = PsGetCurrentProcess();
    GpuCommand = command;
    GpuQueued = GpuRead = 0;
    GpuWindowClosing = FALSE;
    GpuWindowLeased = FALSE;
    KeClearEvent(&GpuRendererCommandEvent);
    KeSetEvent(&GpuWindowReleased, IO_NO_INCREMENT, FALSE);
    ExReleaseFastMutex(&GpuWindowLock);
    return STATUS_SUCCESS;
}

static NTSTATUS AllocateBlockPool(PG_GUEST *Vm, PHYSICAL_ADDRESS Low, PHYSICAL_ADDRESS High)
{
    ULONG bytes = PG_BLOCK_POOL;
    if (Vm->Header.Flags & (PG_GUEST_GPU | PG_GUEST_VSOCK | PG_GUEST_CUTTLEFISH_CONSOLE))
        bytes = Vm->Header.Flags & PG_GUEST_LARGE_DMA ? PG_GPU_LARGE_POOL : PG_GPU_POOL;
    if (Vm->Header.Flags & PG_GUEST_DISPLAY_DMA)
        bytes = PG_GPU_DISPLAY_POOL;
    if (Vm->Header.Flags & PG_GUEST_GPU_LARGE_ARENA) {
        Vm->Graphics.GpuArenaBytes = PG_GPU_LARGE_ARENA_SIZE;
        bytes += PG_GPU_LARGE_ARENA_SIZE;
    } else if (Vm->Header.Flags & PG_GUEST_GPU_ARENA) {
        Vm->Graphics.GpuArenaBytes = PG_GPU_ARENA_SIZE;
    }
    PHYSICAL_ADDRESS chunk;
    chunk.QuadPart = PG_GUEST_CHUNK;
    Vm->Block.PoolSize = bytes - Vm->Graphics.GpuArenaBytes;
    if (bytes > PG_BLOCK_POOL) {
        // Keep the DMA aperture contiguous in Windows virtual memory and guest IPA.
        // Accept an SGL of 2 MiB-aligned physical allocations from the host.
        Vm->BlockMdl = MmAllocatePagesForMdlEx(Low, High, chunk, bytes, MmCached,
            MM_ALLOCATE_FULLY_REQUIRED | MM_ALLOCATE_REQUIRE_CONTIGUOUS_CHUNKS);
        if (!Vm->BlockMdl && (Vm->Header.Flags & PG_GUEST_GPU_ARENA)) {
            chunk.QuadPart = PG_DMA_MIN_GRANULE;
            Vm->BlockMdl = MmAllocatePagesForMdlEx(Low, High, chunk, bytes, MmCached,
                MM_ALLOCATE_FULLY_REQUIRED | MM_ALLOCATE_REQUIRE_CONTIGUOUS_CHUNKS);
        }
        if (!Vm->BlockMdl || MmGetMdlByteCount(Vm->BlockMdl) != bytes)
            return STATUS_INSUFFICIENT_RESOURCES;
        Vm->Block.Pool = MmMapLockedPagesSpecifyCache(Vm->BlockMdl, KernelMode, MmCached, NULL,
                                                      FALSE, NormalPagePriority | MdlMappingNoExecute);
        if (!Vm->Block.Pool)
            return STATUS_INSUFFICIENT_RESOURCES;
        AppendDmaExtents(Vm, Vm->BlockMdl, bytes, (ULONG)chunk.QuadPart);
    } else {
        Vm->Block.Pool = MmAllocateContiguousMemorySpecifyCache(bytes, Low, High, chunk, MmCached);
        if (!Vm->Block.Pool)
            return STATUS_INSUFFICIENT_RESOURCES;
        Vm->BlockExtents[0] = (PG_PHYS_EXTENT){
            (uint64_t)MmGetPhysicalAddress(Vm->Block.Pool).QuadPart, bytes, FALSE};
        Vm->BlockExtentCount = 1;
    }
    Vm->Block.PoolIpa = (uint64_t)Vm->Header.Base + Vm->RamBytes;
    Vm->Graphics.Pool = Vm->Block.Pool;
    Vm->Graphics.PoolIpa = Vm->Block.PoolIpa;
    Vm->Graphics.PoolSize = Vm->Block.PoolSize;
    Vm->Socket.Pool = Vm->Block.Pool;
    Vm->Socket.PoolIpa = Vm->Block.PoolIpa;
    Vm->Socket.PoolSize = Vm->Block.PoolSize;
    if (Vm->Header.Flags & PG_GUEST_CUTTLEFISH_CONSOLE) {
        for (ULONG i = 0; i < PG_CONSOLE_PORTS; ++i) {
            Vm->Consoles[i].Pool = Vm->Block.Pool;
            Vm->Consoles[i].PoolIpa = Vm->Block.PoolIpa;
            Vm->Consoles[i].PoolSize = Vm->Block.PoolSize;
            Vm->Consoles[i].Console = &Vm->ConsolePorts[i];
            Vm->ConsolePorts[i].Number = i;
        }
    }
    RtlZeroMemory(Vm->Block.Pool, bytes);
    PianoCleanCache(Vm->Block.Pool, bytes);
    Event(Vm, GuestAllocateMemory, PG_BLOCK_MEM_LABEL, STATUS_SUCCESS, Vm->BlockExtentCount, bytes);
    return Vm->Header.Flags & PG_GUEST_GPU_ARENA ? MapGpuArena(Vm) : STATUS_SUCCESS;
}

static int __cdecl CompareRam(const void *Left, const void *Right)
{
    const uint64_t a = ((const PG_RAM_CHUNK *)Left)->Physical;
    const uint64_t b = ((const PG_RAM_CHUNK *)Right)->Physical;
    return (a > b) - (a < b);
}

// Physical runs are sorted for RM. Track ownership separately: several
// adjacent allocations may coalesce into one run, and an MDL may span many.
static NTSTATUS AllocateAndroidRam(PG_GUEST *Vm, PHYSICAL_ADDRESS Low, PHYSICAL_ADDRESS High)
{
    PG_RAM_PLAN plan = { .Remaining = Vm->RamBytes };
    ULONG preferred = PG_RAM_PREFERRED, contiguousCalls = 0;
    while (plan.Remaining) {
        const ULONG bytes = PgRamContiguousRequest(plan.Remaining, preferred);
        if (!bytes)
            break;
        PHYSICAL_ADDRESS boundary;
        boundary.QuadPart = bytes;
        PVOID memory = MmAllocateContiguousMemorySpecifyCache(bytes, Low, High, boundary, MmCached);
        if (!memory) {
            preferred = bytes >> 1;
            continue;
        }
        const uint64_t physical = (uint64_t)MmGetPhysicalAddress(memory).QuadPart;
        if (physical % PG_RAM_GRANULE || !PgRamAccept(&plan, bytes)) {
            MmFreeContiguousMemory(memory);
            return STATUS_DATA_ERROR;
        }
        RtlZeroMemory(memory, bytes);
        for (ULONG offset = 0; offset < bytes; offset += PG_RAM_GRANULE)
            Vm->Chunks[Vm->ChunkCount++] = (PG_RAM_CHUNK){
                (uint8_t *)memory + offset, physical + offset, offset ? 0 : bytes};
        preferred = bytes;
        ++contiguousCalls;
    }
    Event(Vm, GuestAllocateMemory, 0x52414d43U, STATUS_SUCCESS,
          contiguousCalls ? max(preferred, PG_GUEST_CHUNK) : 0, plan.Allocated[0]);

    // Try page-aligned runs before falling back to a large number of
    // small MDL chunks. No boundary multiple is required for donated RAM.
    // Bound the extra search on a fragmented host. Declining a run never
    // changes the requested guest capacity or the DMA pool allocation.
    const uint64_t started = KeQueryInterruptTime();
    ULONG ceiling = PG_GUEST_CHUNK, runCount = 0, nonAligned = 0;
    while (plan.Remaining && KeQueryInterruptTime() - started < 80000000ULL) {
        const ULONG bytes = PgRamRunRequest(plan.Remaining, ceiling);
        if (!bytes)
            break;
        const PHYSICAL_ADDRESS noBoundary = {0};
        PVOID memory = MmAllocateContiguousMemorySpecifyCache(bytes, Low, High, noBoundary, MmCached);
        if (!memory) {
            ceiling = bytes - 1;
            continue;
        }
        const uint64_t physical = (uint64_t)MmGetPhysicalAddress(memory).QuadPart;
        if ((physical & (PAGE_SIZE - 1)) || !PgRamAcceptRun(&plan, bytes)) {
            MmFreeContiguousMemory(memory);
            return STATUS_DATA_ERROR;
        }
        RtlZeroMemory(memory, bytes);
        for (ULONG offset = 0; offset < bytes; offset += PG_RAM_GRANULE)
            Vm->Chunks[Vm->ChunkCount++] = (PG_RAM_CHUNK){
                (uint8_t *)memory + offset, physical + offset, offset ? 0 : bytes};
        if (physical % PG_RAM_GRANULE)
            ++nonAligned;
        ceiling = bytes;
        ++runCount;
    }
    Event(Vm, GuestAllocateMemory, 0x52414d52U, STATUS_SUCCESS, runCount, plan.Runs);
    Event(Vm, GuestAllocateMemory, 0x52414d54U, STATUS_SUCCESS, nonAligned,
          KeQueryInterruptTime() - started);
    contiguousCalls += runCount;

    // Aligned, zeroed MDL chunks cover only the remaining bytes.
    while (plan.Remaining) {
        if (Vm->BatchCount == RTL_NUMBER_OF(Vm->Batches))
            break;
        PHYSICAL_ADDRESS alignment;
        alignment.QuadPart = PgRamAlignment(&plan);
        const ULONG request = PgRamRequest(&plan);
        PMDL mdl = request ? MmAllocatePagesForMdlEx(Low, High, alignment, request, MmCached,
                                                      MM_ALLOCATE_REQUIRE_CONTIGUOUS_CHUNKS) : NULL;
        if (!mdl) {
            if (!PgRamNextTier(&plan))
                break;
            continue;
        }
        // Register this allocation before any operation that can fail.
        PG_RAM_BATCH_VIEW *batch = &Vm->Batches[Vm->BatchCount++];
        batch->Mdl = mdl;
        const ULONG bytes = MmGetMdlByteCount(mdl);
        if (MmGetMdlByteOffset(mdl) || !PgRamAccept(&plan, bytes))
            return STATUS_DATA_ERROR;
        batch->View = MmMapLockedPagesSpecifyCache(mdl, KernelMode, MmCached, NULL,
                                                  FALSE, NormalPagePriority | MdlMappingNoExecute);
        if (!batch->View)
            return STATUS_INSUFFICIENT_RESOURCES;
        const PFN_NUMBER *pages = MmGetMdlPfnArray(mdl);
        for (ULONG offset = 0; offset < bytes; offset += PG_RAM_GRANULE) {
            const uint64_t physical = (uint64_t)pages[offset >> PAGE_SHIFT] << PAGE_SHIFT;
            if (physical % PG_RAM_GRANULE)
                return STATUS_DATATYPE_MISALIGNMENT;
            Vm->Chunks[Vm->ChunkCount++] = (PG_RAM_CHUNK){batch->View + offset, physical, 0};
        }
    }
    for (ULONG i = 0; i < PG_RAM_TIERS; ++i)
        if (plan.Allocated[i])
            Event(Vm, GuestAllocateMemory, 0x52414d00U + i, STATUS_SUCCESS,
                  PG_RAM_ALIGNMENT(i), plan.Allocated[i]);
    if (plan.Remaining) {
        Event(Vm, GuestAllocateMemory, 1, STATUS_INSUFFICIENT_RESOURCES,
              Vm->ChunkCount, Vm->RamBytes - plan.Remaining);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    if ((uint64_t)Vm->ChunkCount * PG_RAM_GRANULE != Vm->RamBytes)
        return STATUS_DATA_ERROR;
    qsort(Vm->Chunks, Vm->ChunkCount, sizeof(*Vm->Chunks), CompareRam);
    for (ULONG i = 1; i < Vm->ChunkCount; ++i)
        if (Vm->Chunks[i - 1].Physical + PG_RAM_GRANULE > Vm->Chunks[i].Physical)
            return STATUS_DATA_ERROR;
    Event(Vm, GuestAllocateMemory, 0x52414d42U, STATUS_SUCCESS, Vm->BatchCount, contiguousCalls);
    return STATUS_SUCCESS;
}

static NTSTATUS CleanGuestRam(PG_GUEST *Vm)
{
    uint64_t cleaned = 0;
    for (ULONG i = 0; i < Vm->ChunkCount; ++i) {
        const PG_RAM_CHUNK *chunk = &Vm->Chunks[i];
        if (chunk->AllocationBytes) {
            PianoCleanCache(chunk->Address, chunk->AllocationBytes);
            cleaned += chunk->AllocationBytes;
        }
    }
    for (ULONG i = 0; i < Vm->BatchCount; ++i) {
        const PG_RAM_BATCH_VIEW *batch = &Vm->Batches[i];
        const ULONG bytes = MmGetMdlByteCount(batch->Mdl);
        PianoCleanCache(batch->View, bytes);
        cleaned += bytes;
    }
    const NTSTATUS status = cleaned == Vm->RamBytes ? STATUS_SUCCESS : STATUS_DATA_ERROR;
    Event(Vm, GuestAllocateMemory, 0x52414d4bU, status, Vm->ExtentCount, cleaned);
    return status;
}

static NTSTATUS AllocateMemory(PG_GUEST *Vm, const uint8_t *Input)
{
    PHYSICAL_ADDRESS low = {0}, high, boundary;
    high.QuadPart = Vm->Header.LimitToLowMemory ? 0xffffffffULL : MAXLONGLONG;
    if (Vm->Block.File) {
        NTSTATUS status = AllocateBlockPool(Vm, low, high);
        if (!NT_SUCCESS(status)) {
            Event(Vm, GuestAllocateMemory, PG_BLOCK_MEM_LABEL, status, 0, Vm->Block.PoolSize);
            return status;
        }
    }
    const BOOLEAN android = Vm->Header.Kind == GuestAndroid;
    const ULONG granule = android ? PG_RAM_GRANULE : PG_GUEST_CHUNK;
    const ULONG chunks = (ULONG)(Vm->RamBytes / granule);
    Vm->Chunks = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*Vm->Chunks) * chunks, PG_VM_TAG);
    if (!Vm->Chunks)
        return STATUS_INSUFFICIENT_RESOURCES;
    if (android) {
        NTSTATUS status = AllocateAndroidRam(Vm, low, high);
        if (!NT_SUCCESS(status))
            return status;
    } else {
        boundary.QuadPart = granule;
        while (Vm->ChunkCount < chunks) {
            PVOID memory = MmAllocateContiguousMemorySpecifyCache(granule, low, high, boundary, MmCached);
            if (!memory)
                return STATUS_INSUFFICIENT_RESOURCES;
            RtlZeroMemory(memory, granule);
            Vm->Chunks[Vm->ChunkCount++] = (PG_RAM_CHUNK){
                memory, (uint64_t)MmGetPhysicalAddress(memory).QuadPart, granule};
        }
    }

    ULONG runs = 1;
    for (ULONG i = 1; i < Vm->ChunkCount; ++i)
        runs += Vm->Chunks[i - 1].Physical + granule != Vm->Chunks[i].Physical;
    if (runs > UINT16_MAX) {
        Event(Vm, GuestAllocateMemory, 3, STATUS_INSUFFICIENT_RESOURCES, runs, Vm->RamBytes);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    Vm->Extents = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*Vm->Extents) * runs, PG_VM_TAG);
    if (!Vm->Extents)
        return STATUS_INSUFFICIENT_RESOURCES;
    for (ULONG i = 0; i < Vm->ChunkCount; ++i) {
        const uint64_t physical = Vm->Chunks[i].Physical;
        PG_PHYS_EXTENT *last = Vm->ExtentCount ? &Vm->Extents[Vm->ExtentCount - 1] : NULL;
        if (last && last->Physical + last->Size == physical) {
            last->Size += granule;
        } else {
            Vm->Extents[Vm->ExtentCount++] = (PG_PHYS_EXTENT){physical, granule, FALSE};
        }
    }

    if (android) {
        // Count distinct 2 MiB physical regions touched by the ordered runs.
        // A receiver can need a separate page table even for one slice in a region.
        uint64_t previous = UINT64_MAX;
        ULONG touched = 0, partial = 0;
        for (ULONG i = 0; i < Vm->ExtentCount; ++i) {
            const PG_PHYS_EXTENT *e = &Vm->Extents[i];
            const uint64_t first = e->Physical / PG_GUEST_CHUNK;
            const uint64_t last = (e->Physical + e->Size - 1) / PG_GUEST_CHUNK;
            touched += (ULONG)(last - first) + (first != previous);
            previous = last;
            if (e->Size < PG_GUEST_CHUNK)
                ++partial;
        }
        Event(Vm, GuestAllocateMemory, 0x52414d50U, STATUS_SUCCESS, touched, partial);
    }
    for (ULONG i = 0; i < Vm->Header.Segments; ++i) {
        const PG_GUEST_SEGMENT *part = &Vm->Segments[i];
        ULONG copied = 0;
        while (copied < part->Bytes) {
            ULONG dst = part->GuestOffset + copied;
            ULONG offset = dst % granule;
            ULONG count = min(part->Bytes - copied, granule - offset);
            RtlCopyMemory(Vm->Chunks[dst / granule].Address + offset,
                          Input + part->FileOffset + copied, count);
            copied += count;
        }
    }
    NTSTATUS clean = CleanGuestRam(Vm);
    if (!NT_SUCCESS(clean))
        return clean;
    Vm->Result->MemoryBytes = Vm->Header.MemoryBytes;
    Vm->Result->Extents = Vm->ExtentCount;
    Event(Vm, GuestAllocateMemory, 0, STATUS_SUCCESS, 0, Vm->Extents[0].Physical);
    return STATUS_SUCCESS;
}

static NTSTATUS RmCall(PG_GUEST *Vm, uint32_t Stage, uint32_t Id, const void *Request, ULONG Length,
                       void *Reply, ULONG Capacity, ULONG *Bytes)
{
    NTSTATUS status = PgRmCall(&Vm->Rm, Id, Request, Length, Reply, Capacity, Bytes);
    uint64_t detail = NT_SUCCESS(status) && Bytes ? *Bytes : Vm->Rm.Raw;
    // Repeated successful appends otherwise exhaust the fixed-size trace
    // before VM_INIT. Keep every failed request and the initial parcel call.
    if (Id != PG_RM_MEM_APPEND || !NT_SUCCESS(status))
        Event(Vm, Stage, Id, status, Vm->Rm.ErrorValid ? Vm->Rm.Error : UINT32_MAX, detail);
    if (!NT_SUCCESS(status) && Vm->Rm.Sent && (!Vm->Rm.ErrorValid || !Vm->Rm.Error)) {
        // A successful or missing RM status with an invalid reply cannot prove
        // ownership for a mutating request.
        if (Id != PG_RM_VM_RESOURCES && Id != PIANO_RM_GET_VMID &&
            Id != PG_RM_MEM_LOOKUP_SGL && Id != PG_RM_GET_LOG)
            Vm->Uncertain = TRUE;
    }
    return status;
}

static NTSTATUS VmCommand(PG_GUEST *Vm, uint32_t Stage, uint32_t Id)
{
    const uint8_t q[4] = {(uint8_t)Vm->Rm.GuestVmid, (uint8_t)(Vm->Rm.GuestVmid >> 8), 0, 0};
    return RmCall(Vm, Stage, Id, q, sizeof(q), NULL, 0, NULL);
}

static NTSTATUS WaitVm(PG_GUEST *Vm, uint32_t Wanted, uint32_t Stage)
{
    const uint64_t start = KeQueryInterruptTime();
    NTSTATUS status = STATUS_IO_TIMEOUT;
    while (KeQueryInterruptTime() - start < 18000000ULL) {
        if (Vm->Rm.State == Wanted) {
            status = STATUS_SUCCESS;
            break;
        }
        if (Wanted == PG_RM_READY && (Vm->Rm.State == PG_RM_INIT_FAILED || Vm->Rm.State == PG_RM_EXITED)) {
            status = STATUS_DEVICE_NOT_READY;
            break;
        }
        BOOLEAN progress;
        NTSTATUS step = PgRmPoll(&Vm->Rm, &progress);
        if (!NT_SUCCESS(step)) {
            status = step;
            break;
        }
        if (!progress)
            PgDelay();
    }
    Event(Vm, Stage, PG_RM_VM_STATUS, status, 0, Vm->Rm.State);
    return status;
}

static NTSTATUS OpenRm(PG_GUEST *Vm)
{
    PIANO_RM_RESULT proof = {0};
    NTSTATUS status = PianoVerifyTransport(&proof);
    if (!NT_SUCCESS(status))
        return status;
    Vm->Rm.Tx = proof.Tx;
    Vm->Rm.Rx = proof.Rx;
    Vm->Rm.Sequence = (uint16_t)KeQueryPerformanceCounter(NULL).LowPart;
    uint8_t reply[4];
    ULONG bytes = 0;
    status = RmCall(Vm, GuestOpenRm, PIANO_RM_GET_VMID, NULL, 0, reply, sizeof(reply), &bytes);
    if (!NT_SUCCESS(status))
        return status;
    if (bytes != 4 || PgRead16(reply) != 3 || PgRead16(reply + 2))
        return STATUS_DATA_ERROR;
    Vm->Result->HostVmid = PgRead16(reply);

    Vm->Result->Stage = GuestAllocateId;
    const uint8_t any[4] = {0};
    status = RmCall(Vm, GuestAllocateId, PG_RM_VM_ALLOC, any, sizeof(any), reply, sizeof(reply), &bytes);
    if (!NT_SUCCESS(status))
        return status;
    const uint16_t id = PgRead16(reply);
    if (bytes != 4 || PgRead16(reply + 2) || id < 0x80 || id == 0xff || id == UINT16_MAX) {
        Vm->Uncertain = TRUE;
        return STATUS_DATA_ERROR;
    }
    Vm->Rm.GuestVmid = id;
    Vm->Allocated = TRUE;
    Vm->Result->GuestVmid = id;
    return STATUS_SUCCESS;
}

static NTSTATUS OfferParcel(PG_GUEST *Vm, const PG_PHYS_EXTENT *Extents, ULONG Count,
                            ULONG Label, BOOLEAN Lend, uint32_t *Parcel)
{
    uint8_t payload[28 + 16 * PG_PARCEL_EXTENTS] = {0};
    uint8_t response[4];
    ULONG length = 0;
    const ULONG initial = min(Count, PG_PARCEL_EXTENTS);
    if (initial < Count)
        payload[2] = 2; // Mark this parcel as expecting additional extents.
    PgWrite32(payload + 4, Label);
    PgWrite16(payload + 8, Lend ? 1 : 2);
    ULONG cursor = 12;
    PgWrite16(payload + cursor, Vm->Rm.GuestVmid);
    payload[cursor + 2] = Label == PG_BLOCK_MEM_LABEL ? PG_MEM_RW : PG_MEM_RWX;
    cursor += 4;
    if (!Lend) {
        PgWrite16(payload + cursor, (uint16_t)Vm->Result->HostVmid);
        payload[cursor + 2] = PG_MEM_RWX;
        cursor += 4;
    }
    PgWrite16(payload + cursor, (uint16_t)initial);
    cursor += 4;
    for (ULONG i = 0; i < initial; ++i) {
        PgWrite64(payload + cursor, Extents[i].Physical);
        PgWrite64(payload + cursor + 8, Extents[i].Size);
        cursor += 16;
    }
    Vm->Result->Stage = GuestShareParcel;
    NTSTATUS status = RmCall(Vm, GuestShareParcel, Lend ? PG_RM_MEM_LEND : PG_RM_MEM_SHARE,
                             payload, cursor + 4, response, sizeof(response), &length);
    if (!NT_SUCCESS(status))
        return status;
    if (length != 4 || PgRead32(response) == PG_INVALID_PARCEL) {
        Vm->Uncertain = TRUE;
        return STATUS_DATA_ERROR;
    }
    *Parcel = PgRead32(response);

    if (initial < Count) {
        for (ULONG offset = initial; offset < Count;) {
            const ULONG count = min(Count - offset, PG_PARCEL_EXTENTS);
            RtlZeroMemory(payload, sizeof(payload));
            PgWrite32(payload, *Parcel);
            payload[4] = (BOOLEAN)(offset + count == Count); // Last append.
            PgWrite16(payload + 8, (uint16_t)count);
            for (ULONG i = 0; i < count; ++i) {
                PgWrite64(payload + 12 + 16 * i, Extents[offset + i].Physical);
                PgWrite64(payload + 20 + 16 * i, Extents[offset + i].Size);
            }
            status = RmCall(Vm, GuestShareParcel, PG_RM_MEM_APPEND, payload, 12 + 16 * count,
                            NULL, 0, NULL);
            if (!NT_SUCCESS(status))
                return status;
            offset += count;
        }
        return STATUS_SUCCESS;
    }

    status = RmCall(Vm, GuestShareParcel, PG_RM_MEM_LOOKUP_SGL, payload, cursor + 4,
                    response, sizeof(response), &length);
    if (NT_SUCCESS(status) && (length != sizeof(response) || PgRead32(response) != *Parcel))
        return STATUS_DATA_ERROR;
    return STATUS_SUCCESS;
}

static NTSTATUS Share(PG_GUEST *Vm)
{
    uint64_t uid0, uid1;
    BOOLEAN qcom;
    NTSTATUS status = PgScmProbeQcom(&qcom, &uid0, &uid1);
    Event(Vm, GuestSecureAssign, PG_SCM_QCOM_UID, status, qcom, uid0);
    Event(Vm, GuestSecureAssign, PG_SCM_QCOM_UID, status, qcom, uid1);
    if (!NT_SUCCESS(status))
        return status;

    uint64_t raw = UINT64_MAX;
    if (qcom) {
        status = PgScmOpen(&Vm->Scm, &raw);
        Event(Vm, GuestSecureAssign, 0x42000c1e, status, 0, raw);
        if (!NT_SUCCESS(status))
            return status;

        uint64_t assignedBytes = 0;
        for (ULONG i = 0; i < Vm->ExtentCount; ++i) {
            status = PgScmAssign(&Vm->Scm, &Vm->Extents[i], Vm->Rm.GuestVmid,
                                 (BOOLEAN)(Vm->Header.Flags & PG_GUEST_LEND), FALSE, 7, &raw);
            if (!NT_SUCCESS(status) || i == Vm->ExtentCount - 1)
                Event(Vm, GuestSecureAssign, 0x42000c16, status, i + 1, raw);
            if (!NT_SUCCESS(status)) {
                Event(Vm, GuestSecureAssign, 0x52414d46U, status,
                      (uint32_t)(Vm->Extents[i].Size >> PAGE_SHIFT), Vm->Extents[i].Physical);
                Event(Vm, GuestSecureAssign, 0x52414d47U, status,
                      (uint32_t)(Vm->Extents[i].Size >> PAGE_SHIFT), assignedBytes);
                return status;
            }
            assignedBytes += Vm->Extents[i].Size;
        }
        for (ULONG i = 0; i < Vm->BlockExtentCount; ++i) {
            status = PgScmAssign(&Vm->Scm, &Vm->BlockExtents[i], Vm->Rm.GuestVmid, FALSE, FALSE, PG_MEM_RW, &raw);
            if (!NT_SUCCESS(status) || i == Vm->BlockExtentCount - 1)
                Event(Vm, GuestSecureAssign, 0x42000c16, status, PG_BLOCK_MEM_LABEL, raw);
            if (!NT_SUCCESS(status))
                return status;
        }
    }

    BOOLEAN lend = (BOOLEAN)(Vm->Header.Flags & PG_GUEST_LEND);
    status = OfferParcel(Vm, Vm->Extents, Vm->ExtentCount, 0, lend, &Vm->Parcel);
    Vm->Result->Parcel = Vm->Parcel;
    if (!NT_SUCCESS(status))
        return status;
    if (Vm->Block.Pool) {
        status = OfferParcel(Vm, Vm->BlockExtents, Vm->BlockExtentCount, PG_BLOCK_MEM_LABEL, FALSE, &Vm->BlockParcel);
        if (!NT_SUCCESS(status))
            return status;
        Event(Vm, GuestShareParcel, PG_BLOCK_MEM_LABEL, STATUS_SUCCESS, 0, Vm->BlockParcel);
    }
    if (!lend) {
        const uint8_t *dtb = Vm->Chunks[Vm->Header.DtbOffset / PG_GUEST_CHUNK].Address +
                             Vm->Header.DtbOffset % PG_GUEST_CHUNK;
        PianoCleanCache(dtb, 64);
        const uint64_t header = PgRead64(dtb);
        Event(Vm, GuestShareParcel, 0, STATUS_SUCCESS, 0, header);
    }
    return STATUS_SUCCESS;
}

static VOID QueryRmLog(PG_GUEST *Vm, PG_RM_LOG_CURSOR *Cursor, NTSTATUS CursorStatus)
{
    const uint8_t request[4] = {0};
    uint8_t reply[16];
    ULONG size;
    NTSTATUS status = RmCall(Vm, GuestInit, PG_RM_GET_LOG, request, sizeof(request),
                             reply, sizeof(reply), &size);
    if (NT_SUCCESS(status) && size == sizeof(reply)) {
        // Record the exported size alone. The address is vendor-specific and
        // cannot be mapped safely without a firmware-described resource.
        Event(Vm, GuestInit, PG_RM_GET_LOG, STATUS_SUCCESS, 0, PgRead64(reply + 8));
    }
    ULONG finding = 0;
    status = NT_SUCCESS(CursorStatus) ? PgReadFirmwareRmLog(Cursor, &finding) : CursorStatus;
    Event(Vm, GuestInit, 0x50474859U, status, finding, Cursor->Index);
}

static NTSTATUS ReadResources(PG_GUEST *Vm)
{
    uint8_t req[4] = {0};
    uint8_t *reply = ExAllocatePool2(POOL_FLAG_NON_PAGED, 4 + 44 * 32, PG_VM_TAG);
    if (!reply)
        return STATUS_INSUFFICIENT_RESOURCES;
    PgWrite16(req, Vm->Rm.GuestVmid);
    ULONG size = 0;
    NTSTATUS status = RmCall(Vm, GuestResources, PG_RM_VM_RESOURCES, req, sizeof(req),
                             reply, 4 + 44 * 32, &size);
    if (NT_SUCCESS(status)) {
        ULONG count = size >= 4 ? PgRead32(reply) : 0;
        if (size < 4 || count > 32 || size != 4 + 44 * count)
            status = STATUS_DATA_ERROR;
        else {
            for (ULONG i = 0; i < count; ++i) {
                const uint8_t *p = reply + 4 + 44 * i;
                const uint64_t cap = PgRead64(p + 12);
                unsigned label = PgRead32(p + 8);
                if (!cap || cap == UINT64_MAX || p[1]) {
                    status = STATUS_DATA_ERROR;
                    break;
                }
                if (p[0] == 4) {
                    if (label >= Vm->RequestedCpus || Vm->Cpu[label]) {
                        status = STATUS_DATA_ERROR;
                        break;
                    }
                    Vm->Cpu[label] = cap;
                    ++Vm->Result->CpuCount;
                    Event(Vm, GuestResources, 4, STATUS_SUCCESS, label, PgRead32(p + 24));
                } else if (p[0] == 0 && label == 1 && !Vm->Doorbell) {
                    Vm->Doorbell = cap;
                    Event(Vm, GuestResources, 0, STATUS_SUCCESS, 0, PgRead32(p + 24));
                } else if (p[0] == 0 && label == PG_BLOCK_IRQ_LABEL && !Vm->BlockBell) {
                    Vm->BlockBell = cap;
                    Event(Vm, GuestResources, 0, STATUS_SUCCESS, label, PgRead32(p + 24));
                } else if (p[0] == 0 && label == PG_GPU_IRQ && !Vm->GpuBell) {
                    Vm->GpuBell = cap;
                    Event(Vm, GuestResources, 0, STATUS_SUCCESS, label, PgRead32(p + 24));
                } else if (p[0] == 0 && label == PG_VSOCK_IRQ && !Vm->SocketBell) {
                    Vm->SocketBell = cap;
                    Event(Vm, GuestResources, 0, STATUS_SUCCESS, label, PgRead32(p + 24));
                } else if (p[0] == 0 && label == PG_CONSOLE_IRQ && !Vm->ConsoleBell) {
                    Vm->ConsoleBell = cap;
                    Event(Vm, GuestResources, 0, STATUS_SUCCESS, label, PgRead32(p + 24));
                }
            }
            if (NT_SUCCESS(status) && (Vm->Result->CpuCount != Vm->RequestedCpus ||
                                       (Vm->Block.Pool && !Vm->BlockBell) || (Vm->Graphics.Gpu && !Vm->GpuBell) ||
                                       (Vm->Socket.Socket && !Vm->SocketBell) || (Vm->Consoles[0].Console && !Vm->ConsoleBell)))
                status = STATUS_NOT_FOUND;
        }
    }
    ExFreePoolWithTag(reply, PG_VM_TAG);
    return status;
}

static uint64_t GuestBase(const PG_GUEST *Vm)
{
    if (Vm->Header.Base)
        return Vm->Header.Base;
    return Vm->Header.Kind == GuestLinux ? 0x80000000ULL : PG_GUEST_BASE;
}

static NTSTATUS Boot(PG_GUEST *Vm)
{
    uint8_t request[40] = {0};
    PgWrite16(request, Vm->Rm.GuestVmid);
    PgWrite32(request + 4, Vm->Parcel);
    PgWrite64(request + 8, Vm->Header.EntryOffset);
    PgWrite64(request + 16, Vm->Header.ImageBytes);
    PgWrite64(request + 24, Vm->Header.DtbOffset);
    PgWrite64(request + 32, Vm->Header.DtbLength);
    Vm->Result->Stage = GuestConfigure;
    NTSTATUS status = RmCall(Vm, GuestConfigure, PG_RM_VM_CONFIG, request, sizeof(request), NULL, 0, NULL);
    if (!NT_SUCCESS(status))
        return status;
    Vm->Configured = TRUE;

    // Keep the entire boot parcel resident so MEM_RECLAIM can recover its
    // handle after reset. Older RM versions get the range from the DT.
    uint8_t layout[24] = {0};
    PgWrite16(layout, Vm->Rm.GuestVmid);
    PgWrite64(layout + 8, GuestBase(Vm));
    PgWrite64(layout + 16, Vm->RamBytes);
    status = RmCall(Vm, GuestConfigure, PG_RM_VM_LAYOUT, layout, sizeof(layout), NULL, 0, NULL);
    if (!NT_SUCCESS(status) && (!Vm->Rm.ErrorValid || Vm->Rm.Error != PG_RM_UNIMPLEMENTED))
        return status;

    Vm->Result->Stage = GuestInit;
    PG_RM_LOG_CURSOR cursor = {0};
    NTSTATUS logStatus = PgReadFirmwareRmLog(&cursor, NULL);
    status = VmCommand(Vm, GuestInit, PG_RM_VM_INIT);
    if (!NT_SUCCESS(status)) {
        if (Vm->Rm.ErrorValid && Vm->Rm.Error == PG_RM_MEM_INVALID)
            QueryRmLog(Vm, &cursor, logStatus);
        return status;
    }

    Vm->Result->Stage = GuestReady;
    status = WaitVm(Vm, PG_RM_READY, GuestReady);
    if (!NT_SUCCESS(status))
        return status;

    Vm->Result->Stage = GuestResources;
    status = ReadResources(Vm);
    if (!NT_SUCCESS(status))
        return status;

    Vm->Result->Stage = GuestContext;
    uint8_t context[16] = {0};
    PgWrite16(context, Vm->Rm.GuestVmid);
    context[2] = 1;
    PgWrite64(context + 8, GuestBase(Vm) + Vm->Header.EntryOffset);
    status = RmCall(Vm, GuestContext, PG_RM_VM_CONTEXT, context, sizeof(context), NULL, 0, NULL);
    if (status == STATUS_REQUEST_NOT_ACCEPTED && Vm->Rm.Error == PG_RM_UNIMPLEMENTED && !Vm->Header.EntryOffset) {
        // RM can start at the DT-configured image base with x0 pointing to its DTB.
        status = STATUS_SUCCESS;
    } else if (NT_SUCCESS(status)) {
        context[2] = 0;
        PgWrite64(context + 8, GuestBase(Vm) + Vm->Header.DtbOffset);
        status = RmCall(Vm, GuestContext, PG_RM_VM_CONTEXT, context, sizeof(context), NULL, 0, NULL);
    }
    if (!NT_SUCCESS(status))
        return status;

    Vm->Result->Stage = GuestStart;
    status = VmCommand(Vm, GuestStart, PG_RM_VM_START);
    if (NT_SUCCESS(status)) {
        Vm->Started = TRUE;
        if (Vm->Rm.State != PG_RM_EXITED)
            Vm->Rm.State = PG_RM_RUNNING;
    } else if (Vm->Header.Flags & PG_GUEST_GPU_ARENA) {
        QueryRmLog(Vm, &cursor, logStatus);
    }
    return status;
}

static VOID PutChar(PG_GUEST *Vm, uint8_t Letter)
{
    PG_GUEST_RESULT *result = Vm->Result;
    const BOOLEAN android = Vm->Header.Kind == GuestAndroid;
    if (Vm->Graphics.Gpu)
        PgDisplaySerial(Letter);
    if (android && result->ConsoleBytes == sizeof(result->Console)) {
        const ULONG drop = 4096;
        RtlMoveMemory(result->Console, result->Console + drop, sizeof(result->Console) - drop);
        result->ConsoleBytes -= drop;
    }
    if (result->ConsoleBytes < sizeof(result->Console))
        result->Console[result->ConsoleBytes++] = Letter;
    if (android && Letter == ' ' && result->ConsoleBytes >= 5) {
        const uint8_t *tail = result->Console + result->ConsoleBytes - 5;
        if (tail[0] == ':' && tail[1] == '/' && tail[2] == ' ' && (tail[3] == '$' || tail[3] == '#'))
            Vm->AndroidPrompt = TRUE;
    }
}

static BOOLEAN ConsoleContains(const PG_GUEST_RESULT *Result, const char *Bytes, ULONG Length)
{
    if (Result->ConsoleBytes < Length)
        return FALSE;
    for (ULONG i = 0; i <= Result->ConsoleBytes - Length; ++i)
        if (RtlCompareMemory(Result->Console + i, Bytes, Length) == Length)
            return TRUE;
    return FALSE;
}

static NTSTATUS KickConsole(PG_GUEST *Vm)
{
    if (Vm->InputQueued || !Vm->Header.CommandBytes || !(Vm->UartMask & 0x50))
        return STATUS_SUCCESS;
    const BOOLEAN prompt = Vm->Header.Kind == GuestAndroid ? Vm->AndroidPrompt :
        ConsoleContains(Vm->Result, "piano# ", 7);
    if (!prompt)
        return STATUS_SUCCESS;
    if (!Vm->Doorbell)
        return STATUS_NOT_SUPPORTED;
    Vm->InputQueued = TRUE;
    uint64_t reply[4];
    NTSTATUS status = PianoCallHvc(PG_DOORBELL, Vm->Doorbell, 1, 0, 0, reply);
    if (NT_SUCCESS(status) && reply[0])
        status = STATUS_DEVICE_PROTOCOL_ERROR;
    Event(Vm, GuestRun, PG_DOORBELL, status, 0, NT_SUCCESS(status) ? reply[0] : UINT64_MAX);
    return status;
}

static uint64_t ReadUart(PG_GUEST *Vm, ULONG Offset)
{
    const BOOLEAN available = Vm->InputQueued && Vm->Result->CommandBytesSent < Vm->Header.CommandBytes;
    if (Offset == 0)
        return available ? Vm->Command[Vm->Result->CommandBytesSent++] : 0;
    if (Offset == 0x18)
        return 0x80 | (available ? 0 : 0x10); // TXFE, RXFE
    if (Offset == 0x3c || Offset == 0x40)
        return available ? 0x10 & (Offset == 0x40 ? Vm->UartMask : UINT32_MAX) : 0;
    if (Offset >= 0xfe0 && Offset < 0x1000 && !(Offset % 4)) {
        static const uint8_t ids[8] = {0x11, 0x10, 0x14, 0x00, 0x0d, 0xf0, 0x05, 0xb1};
        return ids[(Offset - 0xfe0) / 4];
    }
    if (!(Offset % 4) && Offset / 4 < RTL_NUMBER_OF(Vm->UartReg))
        return Vm->UartReg[Offset / 4];
    return 0;
}

static VOID WriteUart(PG_GUEST *Vm, ULONG Offset, uint64_t Data)
{
    if (Offset == 0)
        PutChar(Vm, (uint8_t)Data);
    else if (!(Offset % 4) && Offset / 4 < RTL_NUMBER_OF(Vm->UartReg))
        Vm->UartReg[Offset / 4] = (uint32_t)Data;
    if (Offset == 0x38)
        Vm->UartMask = (uint32_t)Data;
}

static NTSTATUS SignalVirtio(uint64_t Bell)
{
    uint64_t reply[5];
    NTSTATUS status = PianoCallHvc(PG_DOORBELL, Bell, 1, 0, 0, reply);
    return NT_SUCCESS(status) && reply[0] ? STATUS_DEVICE_PROTOCOL_ERROR : status;
}

static NTSTATUS PollDevices(PG_GUEST *Vm, BOOLEAN TickDisplay, BOOLEAN *Stop)
{
    if (TickDisplay) {
        NTSTATUS status = PgDisplayTick(Stop);
        if (!NT_SUCCESS(status) || *Stop)
            return status;
    }
    if (Vm->Socket.Socket && PgVirtioPollRx(&Vm->Socket)) {
        NTSTATUS status = SignalVirtio(Vm->SocketBell);
        if (!NT_SUCCESS(status))
            return status;
    }
    for (ULONG port = 0; Vm->ConsoleBell && port < PG_CONSOLE_PORTS; ++port) {
        if (Vm->ConsolePorts[port].ReplyBytes && PgVirtioPollRx(&Vm->Consoles[port])) {
            NTSTATUS status = SignalVirtio(Vm->ConsoleBell);
            if (!NT_SUCCESS(status))
                return status;
        }
    }
    return STATUS_SUCCESS;
}

static NTSTATUS RunMmio(PG_GUEST *Vm, const uint64_t Out[5], uint64_t *Resume, BOOLEAN Graphics)
{
    const BOOLEAN write = Out[1] == 5;
    const ULONG bytes = (ULONG)Out[3];
    uint64_t value = write ? Out[4] : 0;
    BOOLEAN mmioSignal = FALSE;
    ULONG pciSignal = 0;
    PG_BLOCK *gpu = Graphics && Vm->Graphics.Gpu ? &Vm->Graphics : NULL;
    PG_BLOCK *socket = Vm->Socket.Socket ? &Vm->Socket : NULL;
    PG_BLOCK *consoles = Vm->Consoles[0].Console ? Vm->Consoles : NULL;
    const BOOLEAN pci = (Vm->Header.Flags & PG_GUEST_BLOCK_PCI) != 0;
    if (Vm->Block.Pool &&
        (pci ? PgBlockPciMmio(&Vm->Block, gpu, socket, consoles, write, Out[2], bytes, &value, &pciSignal) :
               PgBlockMmio(&Vm->Block, write, Out[2], bytes, &value, &mmioSignal))) {
        if (pciSignal || mmioSignal) {
            uint64_t bell = pciSignal == PG_CONSOLE_IRQ ? Vm->ConsoleBell :
                pciSignal == PG_VSOCK_IRQ ? Vm->SocketBell :
                (pciSignal == PG_GPU_IRQ ? Vm->GpuBell : Vm->BlockBell);
            NTSTATUS status = SignalVirtio(bell);
            if (!NT_SUCCESS(status))
                return status;
        }
    } else if (!(Vm->Header.Flags & PG_GUEST_DISPLAY) || !PgDisplayMmio(write, Out[2], bytes, &value)) {
        if ((Out[3] != 1 && Out[3] != 2 && Out[3] != 4 && Out[3] != 8) ||
            Out[2] < PG_UART || Out[2] > PG_UART + 0x1000 - Out[3]) {
            Vm->Result->FaultAddress = Out[2];
            return STATUS_NOT_SUPPORTED;
        }
        const ULONG offset = (ULONG)(Out[2] - PG_UART);
        if (write)
            WriteUart(Vm, offset, value);
        else
            value = ReadUart(Vm, offset);
    }
    if (!write)
        *Resume = value;
    return STATUS_SUCCESS;
}

static VOID LockDevices(PG_GUEST *Vm)
{
    if (Vm->Header.Flags & PG_GUEST_SMP)
        KeWaitForSingleObject(&Vm->Devices, Executive, KernelMode, FALSE, NULL);
}

static VOID UnlockDevices(PG_GUEST *Vm)
{
    if (Vm->Header.Flags & PG_GUEST_SMP)
        KeReleaseMutex(&Vm->Devices, FALSE);
}

static NTSTATUS RunVcpuMmio(PG_GUEST *Vm, const uint64_t Out[5], uint64_t *Resume)
{
    if (Vm->AsyncGraphics) {
        // PCI configuration publishes the BAR and its memory-enable bit together.
        const ULONG route = (ULONG)InterlockedCompareExchange(&Vm->GraphicsRoute, 0, 0);
        // An interrupt acknowledgment must not wait for the renderer to finish
        // processing an unrelated request on the same virtqueue.
        if (Out[1] == 4 && PgPciGpuReadIsr(&Vm->Graphics, route, Out[2], (ULONG)Out[3], Resume))
            return STATUS_SUCCESS;
        if (Out[1] == 5 && PgPciGpuNotify(&Vm->Graphics, route, Out[2], (ULONG)Out[3], Out[4])) {
            InterlockedOr(&Vm->GraphicsPending, 1L << (ULONG)Out[4]);
            KeSetEvent(&Vm->GraphicsKick, IO_NO_INCREMENT, FALSE);
            return STATUS_SUCCESS;
        }
        if (PgPciGpuAccess(route, Out[2])) {
            KeWaitForSingleObject(&Vm->GraphicsLock, Executive, KernelMode, FALSE, NULL);
            const BOOLEAN gpuAccess = PgPciGpuAccess(PgPciGpuRoute(&Vm->Graphics), Out[2]);
            NTSTATUS status = gpuAccess ? RunMmio(Vm, Out, Resume, TRUE) : STATUS_SUCCESS;
            if (gpuAccess && Out[1] == 5)
                InterlockedExchange(&Vm->GraphicsRoute, (LONG)PgPciGpuRoute(&Vm->Graphics));
            KeReleaseMutex(&Vm->GraphicsLock, FALSE);
            if (gpuAccess)
                return status;
        }
    }

    LockDevices(Vm);
    NTSTATUS status = RunMmio(Vm, Out, Resume, !Vm->AsyncGraphics);
    if (NT_SUCCESS(status))
        status = KickConsole(Vm);
    UnlockDevices(Vm);
    return status;
}

static VOID RunGraphics(PVOID Context)
{
    PG_GUEST *vm = Context;
    for (;;) {
        KeWaitForSingleObject(&vm->GraphicsKick, Executive, KernelMode, FALSE, NULL);
        if (InterlockedCompareExchange(&vm->StopGraphics, 0, 0))
            break;

        const LONG pending = InterlockedExchange(&vm->GraphicsPending, 0);
        KeWaitForSingleObject(&vm->GraphicsLock, Executive, KernelMode, FALSE, NULL);
        BOOLEAN raise = FALSE;
        for (ULONG queue = 0; queue < PgVirtioQueueMax(&vm->Graphics); ++queue) {
            if (pending & (1L << queue))
                raise |= PgPciGpuKick(&vm->Graphics, queue);
        }
        NTSTATUS status = raise ? SignalVirtio(vm->GpuBell) : STATUS_SUCCESS;
        KeReleaseMutex(&vm->GraphicsLock, FALSE);
        if (!NT_SUCCESS(status)) {
            InterlockedExchange(&vm->GraphicsStatus, status);
            break;
        }
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static VOID WaitForVcpu(PEX_TIMER Timer)
{
    if (!Timer) {
        PgDelay();
        return;
    }

    // Poll until Windows has a VCPU_RUN_WAKEUP interrupt binding. The default
    // kernel delay can miss an entire display interval on a sleeping vCPU.
    ExSetTimer(Timer, -10000, 0, NULL);
    KeWaitForSingleObject(Timer, Executive, KernelMode, FALSE, NULL);
}

static NTSTATUS RunCpuLoop(PG_GUEST *Vm, ULONG CpuIndex, PIRP Irp, PEX_TIMER Timer)
{
    uint64_t resume = 0;
    const uint64_t start = KeQueryInterruptTime();
    const uint64_t budget = Vm->Block.Pool ? 3000000000ULL :
        (Vm->Header.Kind == GuestFixture ? 30000000ULL : 300000000ULL);
    const BOOLEAN display = (Vm->Header.Flags & PG_GUEST_DISPLAY) != 0;
    const BOOLEAN interactive = (Vm->Header.Flags & PG_GUEST_INTERACTIVE) != 0;
    for (ULONG i = 0; CpuIndex || display || interactive ||
         ((Vm->Block.Pool || i < PG_RUN_LIMIT) && KeQueryInterruptTime() - start < budget); ++i) {
        if (CpuIndex) {
            if (InterlockedCompareExchange(&Vm->StopWorker, 0, 0))
                return STATUS_SUCCESS;
        } else {
            NTSTATUS worker = InterlockedCompareExchange(&Vm->WorkerStatus, 0, 0);
            if (!NT_SUCCESS(worker))
                return worker;
            NTSTATUS graphics = InterlockedCompareExchange(&Vm->GraphicsStatus, 0, 0);
            if (!NT_SUCCESS(graphics))
                return graphics;
            if (InterlockedCompareExchange(&Vm->WorkerExited, 0, 0))
                Vm->Rm.State = PG_RM_EXITED;
        }
        if (!CpuIndex && !(i & 31)) {
            if (Irp->Cancel)
                return STATUS_CANCELLED;
            if (Vm->Graphics.Gpu && PgDisplayStopRequested())
                return STATUS_CANCELLED;
            BOOLEAN stop = FALSE;
            LockDevices(Vm);
            NTSTATUS tick = PollDevices(Vm, display || interactive, &stop);
            UnlockDevices(Vm);
            if (!NT_SUCCESS(tick) || stop)
                return tick;
            BOOLEAN progress;
            NTSTATUS poll = PgRmPoll(&Vm->Rm, &progress);
            if (!NT_SUCCESS(poll))
                return poll;
        }
        if (!CpuIndex && Vm->Rm.State == PG_RM_EXITED)
            return STATUS_SUCCESS;

        uint64_t out[5];
        NTSTATUS status = PianoCallHvc(PG_RUN, Vm->Cpu[CpuIndex], resume, 0, 0, out);
        if (!NT_SUCCESS(status))
            return status;
        if (CpuIndex) {
            if (Vm->SecondaryCalls[CpuIndex] != UINT32_MAX)
                ++Vm->SecondaryCalls[CpuIndex];
        } else {
            if (Vm->Result->RunCalls != UINT32_MAX)
                ++Vm->Result->RunCalls;
            Vm->Result->LastRunStatus = out[0];
            Vm->Result->LastRunState = out[1];
        }
        if ((int32_t)out[0] == -2) {
            WaitForVcpu(Timer);
            continue;
        }
        if (out[0])
            return STATUS_DEVICE_PROTOCOL_ERROR;

        resume = 0;
        switch (out[1]) {
            case 0: case 3:
                if (!(i & 31))
                    WaitForVcpu(Timer);
                break;
            case 1: case 2:
                WaitForVcpu(Timer);
                break;
            case 4: case 5:
                status = RunVcpuMmio(Vm, out, &resume);
                if (!NT_SUCCESS(status))
                    return status;
                break;
            case 0x100:
                if (CpuIndex)
                    InterlockedExchange(&Vm->WorkerExited, TRUE);
                else
                    Vm->Rm.State = PG_RM_EXITED;
                return STATUS_SUCCESS;
            default:
                LockDevices(Vm);
                Vm->Result->FaultAddress = out[2];
                UnlockDevices(Vm);
                return STATUS_DEVICE_PROTOCOL_ERROR;
        }
    }
    return STATUS_IO_TIMEOUT;
}

static NTSTATUS RunCpu(PG_GUEST *Vm, ULONG CpuIndex, PIRP Irp)
{
    PEX_TIMER timer = NULL;
    if (Vm->Graphics.Gpu && (Vm->Header.Flags & PG_GUEST_INTERACTIVE))
        timer = ExAllocateTimer(NULL, NULL, EX_TIMER_HIGH_RESOLUTION);

    NTSTATUS status = RunCpuLoop(Vm, CpuIndex, Irp, timer);
    if (timer)
        ExDeleteTimer(timer, TRUE, TRUE, NULL);
    return status;
}

typedef struct {
    PG_GUEST *Vm;
    ULONG Index;
    HANDLE Thread;
} PG_CPU_WORKER;

static VOID RunSecondaryCpu(PVOID Context)
{
    PG_CPU_WORKER *worker = Context;
    NTSTATUS status = RunCpu(worker->Vm, worker->Index, NULL);
    if (!NT_SUCCESS(status))
        InterlockedCompareExchange(&worker->Vm->WorkerStatus, status, STATUS_SUCCESS);
    PsTerminateSystemThread(status);
}

static NTSTATUS Run(PG_GUEST *Vm, PIRP Irp)
{
    if (!(Vm->Header.Flags & PG_GUEST_SMP))
        return RunCpu(Vm, 0, Irp);

    // Keep per-vCPU HVC state on each thread. Only shared device emulation and
    // host polling take the mutex, at PASSIVE_LEVEL for backing-file I/O.
    KeInitializeMutex(&Vm->Devices, 0);
    OBJECT_ATTRIBUTES attributes;
    InitializeObjectAttributes(&attributes, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    HANDLE graphics = NULL;
    if (Vm->Graphics.Gpu && (Vm->Header.Flags & PG_GUEST_INTERACTIVE)) {
        KeInitializeMutex(&Vm->GraphicsLock, 0);
        KeInitializeEvent(&Vm->GraphicsKick, SynchronizationEvent, FALSE);
        // The virtqueue worker owns GPU command execution. A guest doorbell can
        // resume its vCPU while gfxstream is completing the previous command.
        Vm->AsyncGraphics = NT_SUCCESS(PsCreateSystemThread(&graphics, SYNCHRONIZE,
                                                            &attributes, NULL, NULL, RunGraphics, Vm));
    }
    PG_CPU_WORKER workers[PG_ANDROID_CPUS_MAX - 1] = {0};
    NTSTATUS status = STATUS_SUCCESS;
    ULONG started = 0;
    for (ULONG index = 1; index < Vm->RequestedCpus; ++index) {
        PG_CPU_WORKER *worker = &workers[started];
        worker->Vm = Vm;
        worker->Index = index;
        status = PsCreateSystemThread(&worker->Thread, SYNCHRONIZE, &attributes, NULL, NULL,
                                      RunSecondaryCpu, worker);
        if (!NT_SUCCESS(status))
            break;
        ++started;
    }
    if (NT_SUCCESS(status))
        status = RunCpu(Vm, 0, Irp);
    // Join even a partially started set before touching the parcel or returning
    // from this stack frame. Only the primary thread aggregates run counters.
    InterlockedExchange(&Vm->StopWorker, TRUE);
    uint64_t calls = 0;
    for (ULONG i = 0; i < started; ++i) {
        ZwWaitForSingleObject(workers[i].Thread, FALSE, NULL);
        ZwClose(workers[i].Thread);
        calls += Vm->SecondaryCalls[workers[i].Index];
    }
    Vm->Result->SecondaryRunCalls = (ULONG)min(calls, UINT32_MAX);
    if (InterlockedCompareExchange(&Vm->WorkerExited, 0, 0))
        Vm->Rm.State = PG_RM_EXITED;
    if (NT_SUCCESS(status))
        status = Vm->WorkerStatus;
    if (Vm->AsyncGraphics) {
        InterlockedExchange(&Vm->StopGraphics, TRUE);
        KeSetEvent(&Vm->GraphicsKick, IO_NO_INCREMENT, FALSE);
        ZwWaitForSingleObject(graphics, FALSE, NULL);
        ZwClose(graphics);
        if (NT_SUCCESS(status))
            status = Vm->GraphicsStatus;
    }
    return status;
}

static NTSTATUS Reclaim(PG_GUEST *Vm, uint32_t *Parcel)
{
    if (*Parcel == PG_INVALID_PARCEL)
        return STATUS_SUCCESS;
    uint8_t request[8] = {0};
    PgWrite32(request, *Parcel);
    NTSTATUS status = RmCall(Vm, GuestReclaim, PG_RM_MEM_RECLAIM, request, sizeof(request), NULL, 0, NULL);
    if (NT_SUCCESS(status))
        *Parcel = PG_INVALID_PARCEL;
    return status;
}

static NTSTATUS Teardown(PG_GUEST *Vm)
{
    if (Vm->Uncertain || Vm->Scm.Uncertain)
        return STATUS_DEVICE_BUSY;
    NTSTATUS status = STATUS_SUCCESS;
    if (Vm->Started && Vm->Rm.State != PG_RM_EXITED) {
        uint8_t stop[8] = {0};
        PgWrite16(stop, Vm->Rm.GuestVmid);
        stop[2] = 1;
        PgWrite32(stop + 4, 3);
        status = RmCall(Vm, GuestStop, PG_RM_VM_STOP, stop, sizeof(stop), NULL, 0, NULL);
        if (NT_SUCCESS(status))
            status = WaitVm(Vm, PG_RM_EXITED, GuestStop);
    }
    if (NT_SUCCESS(status) && Vm->Configured) {
        status = VmCommand(Vm, GuestReset, PG_RM_VM_RESET);
        if (NT_SUCCESS(status))
            status = WaitVm(Vm, PG_RM_RESET, GuestReset);
    }
    if (NT_SUCCESS(status))
        status = Reclaim(Vm, &Vm->BlockParcel);
    if (NT_SUCCESS(status))
        status = Reclaim(Vm, &Vm->Parcel);
    if (!NT_SUCCESS(status))
        return status;

    uint64_t raw = UINT64_MAX;
    for (ULONG i = 0; i < Vm->ExtentCount; ++i) {
        if (!Vm->Extents[i].Assigned)
            continue;
        status = PgScmAssign(&Vm->Scm, &Vm->Extents[i], Vm->Rm.GuestVmid, (BOOLEAN)(Vm->Header.Flags & PG_GUEST_LEND), TRUE, 7, &raw);
        if (!NT_SUCCESS(status) || i == Vm->ExtentCount - 1)
            Event(Vm, GuestRestore, 0x42000c16, status, i + 1, raw);
        if (!NT_SUCCESS(status))
            return status;
    }
    for (ULONG i = 0; i < Vm->BlockExtentCount; ++i) {
        if (!Vm->BlockExtents[i].Assigned)
            continue;
        status = PgScmAssign(&Vm->Scm, &Vm->BlockExtents[i], Vm->Rm.GuestVmid, FALSE, TRUE, PG_MEM_RW, &raw);
        if (!NT_SUCCESS(status) || i == Vm->BlockExtentCount - 1)
            Event(Vm, GuestRestore, 0x42000c16, status, PG_BLOCK_MEM_LABEL, raw);
        if (!NT_SUCCESS(status))
            return status;
    }
    if (Vm->GpuArenaMdl && !Vm->GpuArenaLeaseTimedOut)
        IoFreeMdl(Vm->GpuArenaMdl);
    if (Vm->BlockMdl && !Vm->GpuArenaLeaseTimedOut) {
        if (Vm->Block.Pool)
            MmUnmapLockedPages(Vm->Block.Pool, Vm->BlockMdl);
        MmFreePagesFromMdl(Vm->BlockMdl);
        ExFreePool(Vm->BlockMdl);
    } else if (!Vm->BlockMdl && Vm->Block.Pool) {
        MmFreeContiguousMemory(Vm->Block.Pool);
    }
    for (ULONG i = 0; i < Vm->BatchCount; ++i) {
        PG_RAM_BATCH_VIEW *batch = &Vm->Batches[i];
        if (batch->View)
            MmUnmapLockedPages(batch->View, batch->Mdl);
        MmFreePagesFromMdl(batch->Mdl);
        ExFreePool(batch->Mdl);
    }
    for (ULONG i = 0; i < Vm->ChunkCount; ++i)
        if (Vm->Chunks[i].AllocationBytes)
            MmFreeContiguousMemory(Vm->Chunks[i].Address);
    if (Vm->Chunks)
        ExFreePoolWithTag(Vm->Chunks, PG_VM_TAG);
    if (Vm->Extents)
        ExFreePoolWithTag(Vm->Extents, PG_VM_TAG);
    Vm->ChunkCount = 0;

    NTSTATUS close = PgScmClose(&Vm->Scm, &raw);
    if (NT_SUCCESS(status) && Vm->Allocated) {
        status = VmCommand(Vm, GuestFreeId, PG_RM_VM_DEALLOC);
        if (NT_SUCCESS(status))
            Vm->Allocated = FALSE;
    }
    if (Vm->GpuArenaLeaseTimedOut && NT_SUCCESS(status) && NT_SUCCESS(close))
        return STATUS_DEVICE_BUSY;
    return NT_SUCCESS(close) ? status : close;
}

NTSTATUS PianoRunGuest(const UCHAR *Input, ULONG InputBytes, PG_GUEST_RESULT *Result, PIRP Irp)
{
    if (InterlockedCompareExchange(&Quarantined, 0, 0))
        return STATUS_DEVICE_BUSY;
    PG_GUEST *vm = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(PG_GUEST), PG_VM_TAG);
    if (!vm)
        return STATUS_INSUFFICIENT_RESOURCES;
    vm->Result = Result;
    vm->Parcel = vm->BlockParcel = PG_INVALID_PARCEL;
    Result->Parcel = PG_INVALID_PARCEL;
    Result->Stage = GuestVerify;
    NTSTATUS status = Verify(vm, Input, InputBytes);
    if (NT_SUCCESS(status) && (vm->Header.Flags & PG_GUEST_GPU_ARENA) &&
        IoGetRequestorProcess(Irp) != PsGetCurrentProcess())
        status = STATUS_INVALID_DEVICE_REQUEST;
    if (NT_SUCCESS(status) && (vm->Header.Flags & PG_GUEST_BLOCK)) {
        HANDLE handle = (HANDLE)(ULONG_PTR)PgRead64(vm->Header.Reserved);
        status = PgBlockOpen(&vm->Block, handle, (vm->Header.Flags & PG_GUEST_BLOCK_RO) != 0);
    }
    if (NT_SUCCESS(status) && (vm->Header.Flags & PG_GUEST_GPU)) {
        const uint32_t windowFlags = PG_GUEST_INTERACTIVE | PG_GUEST_GPU_ARENA;
        vm->Graphics.GpuEdid = (vm->Header.Flags & windowFlags) == windowFlags;
        status = PgGpuCreate(&vm->Graphics.Gpu, (vm->Header.Flags & PG_GUEST_LARGE_DMA) != 0);
    }
    if (NT_SUCCESS(status) && (vm->Header.Flags & PG_GUEST_VSOCK))
        status = PgVsockAttach(&vm->Socket.Socket);
    BOOLEAN display = FALSE;
    if (NT_SUCCESS(status) && (vm->Header.Flags & (PG_GUEST_DISPLAY | PG_GUEST_GPU))) {
        status = PgDisplayAttach();
        display = NT_SUCCESS(status);
    }
    if (NT_SUCCESS(status)) {
        Result->Stage = GuestAllocateMemory;
        status = AllocateMemory(vm, Input);
    }
    if (NT_SUCCESS(status)) {
        Result->Stage = GuestOpenRm;
        status = OpenRm(vm);
    }
    if (NT_SUCCESS(status)) {
        Result->Stage = GuestSecureAssign;
        status = Share(vm);
    }
    if (NT_SUCCESS(status))
        status = Boot(vm);
    if (NT_SUCCESS(status)) {
        Result->Stage = GuestRun;
        status = Run(vm, Irp);
        if (NT_SUCCESS(status) && (vm->Header.Flags & PG_GUEST_DISPLAY) && !PgDisplayHasFrame() && !PgDisplayStopRequested())
            status = STATUS_DEVICE_NOT_READY;
        static const char panic[] = "Kernel panic - not syncing:";
        if (NT_SUCCESS(status) && vm->Header.Kind == GuestAndroid &&
            ConsoleContains(Result, panic, sizeof(panic) - 1))
            status = STATUS_UNSUCCESSFUL;
        static const char fixture[] = "PIANO_GUNYAH_FIXTURE";
        static const char init[] = "PIANO_LINUX_INIT";
        static const char shell_crlf[] = "\nPIANO_SHELL_OK\r\n";
        static const char shell_lf[] = "\nPIANO_SHELL_OK\n";
        if (NT_SUCCESS(status) && !display && vm->Header.Kind != GuestAndroid) {
            BOOLEAN verified = vm->Header.Kind == GuestFixture ?
                ConsoleContains(Result, fixture, sizeof(fixture) - 1) :
                ConsoleContains(Result, init, sizeof(init) - 1) &&
                (ConsoleContains(Result, shell_crlf, sizeof(shell_crlf) - 1) ||
                 ConsoleContains(Result, shell_lf, sizeof(shell_lf) - 1));
            if (!verified)
                status = STATUS_DATA_ERROR;
        }
    }

    if (vm->Block.File) {
        Event(vm, GuestRun, PG_BLOCK_MEM_LABEL, STATUS_SUCCESS, vm->Block.Errors,
              ((uint64_t)vm->Block.Reads << 32) | vm->Block.Writes);
        PgBlockClose(&vm->Block);
    }
    if (vm->GpuArenaView) {
        ExAcquireFastMutex(&GpuWindowLock);
        GpuWindowClosing = TRUE;
        KeSetEvent(&GpuRendererCommandEvent, IO_NO_INCREMENT, FALSE);
        InterlockedExchange(&GpuRendererOnline, FALSE);
        ExReleaseFastMutex(&GpuWindowLock);
        LARGE_INTEGER wait = { .QuadPart = -100000000LL };
        NTSTATUS released = KeWaitForSingleObject(&GpuWindowReleased, Executive, KernelMode, FALSE, &wait);
        if (released == STATUS_TIMEOUT) {
            vm->GpuArenaLeaseTimedOut = TRUE;
            if (NT_SUCCESS(status))
                status = STATUS_IO_TIMEOUT;
        }
        ExAcquireFastMutex(&GpuWindowLock);
        uint8_t *command = GpuCommand;
        GpuCommand = NULL;
        GpuWindowProcess = NULL;
        RtlZeroMemory(&GpuWindow, sizeof(GpuWindow));
        ExReleaseFastMutex(&GpuWindowLock);
        if (command)
            ExFreePoolWithTag(command, PG_VM_TAG);
        if (!vm->GpuArenaLeaseTimedOut)
            MmUnmapLockedPages(vm->GpuArenaView, vm->GpuArenaMdl);
    }
    NTSTATUS cleanup = Teardown(vm);
    if (vm->Graphics.Gpu) {
        Event(vm, GuestRun, 0x50475055U, STATUS_SUCCESS, vm->Graphics.Errors, PgGpuProgress(vm->Graphics.Gpu));
        PgGpuDestroy(vm->Graphics.Gpu);
    }
    if (vm->Socket.Socket)
        PgVsockDetach(vm->Socket.Socket);
    if (display)
        PgDisplayDetach();
    Result->CleanupStatus = (uint32_t)cleanup;
    Result->VmStatus = vm->Rm.State;
    if (NT_SUCCESS(status) && NT_SUCCESS(cleanup))
        Result->Stage = GuestDone;
    if (!NT_SUCCESS(cleanup)) {
        // Keep the guest memory out of Windows allocation until ownership
        // and lifetime can be confirmed. The runner leaves the driver loaded.
        InterlockedExchange(&Quarantined, 1);
        Result->Quarantined = TRUE;
    } else {
        ExFreePoolWithTag(vm, PG_VM_TAG);
    }
    return status;
}
