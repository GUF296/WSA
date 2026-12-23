/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "guest-private.h"

#define GPU_TABLE 32U
#define GPU_TOTAL (64U * 1024U * 1024U)
#define GPU_LARGE_TABLE 128U
#define GPU_LARGE_TOTAL (192U * 1024U * 1024U)
// Mirrored Vulkan resources need kernel pixels only for a 2D transfer or scanout.
// Limit renderer resources separately from the nonpaged shadow allocation budget.
#define GPU_LARGE_LOGICAL (512U * 1024U * 1024U)
#define GPU_LARGE_DIMENSION 4096U
#define GPU_TAG 'uGgP'
#define GPU_OK 0x1100U
#define GPU_DISPLAY_INFO 0x1101U
#define GPU_EDID 0x1104U
#define GPU_EDID_OFFSET 32U
#define GPU_EDID_REPLY_BYTES (GPU_EDID_OFFSET + 1024U)
#define GPU_ERR_UNSPEC 0x1200U
#define GPU_ERR_NOMEM 0x1201U
#define GPU_ERR_SCANOUT 0x1202U
#define GPU_ERR_RESOURCE 0x1203U
#define GPU_ERR_PARAMETER 0x1205U

// EDID 1.4 for the 800x480 scanout. The preferred mode is 120 Hz
// (55.44 MHz, 880x525 totals), with a 60 Hz mode using the same timings.
static const uint8_t ScanoutEdid[128] = {
    0x00, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0x00, 0x5e, 0x61, 0x01, 0x00, 0x00, 0x00, 0x00, 0x00,
    0x01, 0x24, 0x01, 0x04, 0x80, 0x00, 0x00, 0x78, 0x02, 0xee, 0x91, 0xa3, 0x54, 0x4c, 0x99, 0x26,
    0x0f, 0x50, 0x54, 0x00, 0x00, 0x00, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01,
    0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0xa8, 0x15, 0x20, 0x50, 0x30, 0xe0, 0x2d, 0x10, 0x10, 0x20,
    0x36, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1e, 0xd4, 0x0a, 0x20, 0x50, 0x30, 0xe0, 0x2d, 0x10,
    0x10, 0x20, 0x36, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x1e, 0x00, 0x00, 0x00, 0xfc, 0x00, 0x57,
    0x53, 0x41, 0x20, 0x64, 0x69, 0x73, 0x70, 0x6c, 0x61, 0x79, 0x0a, 0x20, 0x00, 0x00, 0x00, 0x10,
    0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x8a,
};

typedef struct {
    uint8_t *Data;
    ULONG Length;
} GPU_SPAN;

typedef struct {
    ULONG Id, Width, Height, Format;
    uint8_t *Pixels;
    GPU_SPAN *Spans;
    ULONG SpanCount, BackingBytes;
    BOOLEAN ColorBufferMirrored;
} GPU_RESOURCE;

struct _PG_GPU {
    GPU_RESOURCE Resources[GPU_LARGE_TABLE];
    uint8_t *Command;
    ULONG Scanout, ScanX, ScanY;
    ULONG ResourceLimit, ByteLimit, Bytes, LogicalBytes, Frames, Commands, LastError;
};

static VOID ReleaseBacking(GPU_RESOURCE *Resource)
{
    if (Resource->Spans)
        ExFreePoolWithTag(Resource->Spans, GPU_TAG);
    Resource->Spans = NULL;
    Resource->SpanCount = Resource->BackingBytes = 0;
}

static VOID ReleaseResource(PG_GPU *Gpu, GPU_RESOURCE *Resource)
{
    if (Resource->ColorBufferMirrored && PgGpuRendererReady()) {
        uint8_t command[32] = {0};
        uint8_t unused;
        ULONG payloadBytes = 0;
        PgWrite32(command, 0x0102); // RESOURCE_UNREF
        PgWrite32(command + 24, Resource->Id);
        PgGpuForward(command, sizeof(command), &unused, &payloadBytes);
    }
    ReleaseBacking(Resource);
    const ULONG size = Resource->Width * Resource->Height * 4;
    if (Resource->Pixels) {
        ExFreePoolWithTag(Resource->Pixels, GPU_TAG);
        Gpu->Bytes -= size;
    }
    Gpu->LogicalBytes -= size;
    if (Resource->Id == Gpu->Scanout)
        Gpu->Scanout = 0;
    RtlZeroMemory(Resource, sizeof(*Resource));
}

NTSTATUS PgGpuCreate(PG_GPU **Gpu, BOOLEAN LargePool)
{
    *Gpu = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(PG_GPU), GPU_TAG);
    if (!*Gpu)
        return STATUS_INSUFFICIENT_RESOURCES;
    (*Gpu)->Command = ExAllocatePool2(POOL_FLAG_NON_PAGED, PG_GPU_COMMAND_MAX, GPU_TAG);
    if (!(*Gpu)->Command) {
        ExFreePoolWithTag(*Gpu, GPU_TAG);
        *Gpu = NULL;
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    (*Gpu)->ResourceLimit = LargePool ? GPU_LARGE_TABLE : GPU_TABLE;
    (*Gpu)->ByteLimit = LargePool ? GPU_LARGE_TOTAL : GPU_TOTAL;
    return STATUS_SUCCESS;
}

VOID PgGpuReset(PG_GPU *Gpu)
{
    for (ULONG i = 0; i < Gpu->ResourceLimit; ++i)
        ReleaseResource(Gpu, &Gpu->Resources[i]);
}

VOID PgGpuDestroy(PG_GPU *Gpu)
{
    PgGpuReset(Gpu);
    if (Gpu->Command)
        ExFreePoolWithTag(Gpu->Command, GPU_TAG);
    ExFreePoolWithTag(Gpu, GPU_TAG);
}

static GPU_RESOURCE *Find(PG_GPU *Gpu, ULONG Id)
{
    for (ULONG i = 0; i < Gpu->ResourceLimit; ++i) {
        if (Gpu->Resources[i].Id == Id)
            return &Gpu->Resources[i];
    }
    return NULL;
}

static ULONG CreateResource(PG_GPU *Gpu, ULONG Id, ULONG Format, ULONG Width, ULONG Height)
{
    const BOOLEAN large = Gpu->ResourceLimit == GPU_LARGE_TABLE;
    const ULONG maxDimension = large ? GPU_LARGE_DIMENSION : 2048U;
    if (!Id || Find(Gpu, Id) || !Width || Width > maxDimension || !Height || Height > maxDimension)
        return GPU_ERR_PARAMETER;
    // B8G8R8A8, B8G8R8X8, R8G8B8A8, and R8G8B8X8.
    if (Format != 1 && Format != 2 && Format != 67 && Format != 134)
        return GPU_ERR_PARAMETER;
    const ULONG size = Width * Height * 4;
    GPU_RESOURCE *resource = Find(Gpu, 0);
    const ULONG logicalLimit = large ? GPU_LARGE_LOGICAL : Gpu->ByteLimit;
    if (!resource || size > logicalLimit - Gpu->LogicalBytes)
        return GPU_ERR_NOMEM;
    *resource = (GPU_RESOURCE){ .Id = Id, .Width = Width, .Height = Height, .Format = Format };
    Gpu->LogicalBytes += size;
    return GPU_OK;
}

// Requests on the control queue are serialized. ExAllocatePool2 zeroes the
// shadow so a partial first upload cannot publish uninitialized rows.
static BOOLEAN EnsurePixels(PG_GPU *Gpu, GPU_RESOURCE *Resource)
{
    if (Resource->Pixels)
        return TRUE;
    const ULONG size = Resource->Width * Resource->Height * 4;
    if (size > Gpu->ByteLimit - Gpu->Bytes)
        return FALSE;
    Resource->Pixels = ExAllocatePool2(POOL_FLAG_NON_PAGED, size, GPU_TAG);
    if (!Resource->Pixels)
        return FALSE;
    Gpu->Bytes += size;
    return TRUE;
}

static ULONG Attach(const PG_BLOCK *Device, GPU_RESOURCE *Resource, const uint8_t *Data, ULONG Length)
{
    const ULONG count = PgRead32(Data + 28);
    if (!count || count > (Length - 32) / 16 || Resource->Spans)
        return GPU_ERR_PARAMETER;
    GPU_SPAN *spans = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*spans) * count, GPU_TAG);
    if (!spans)
        return GPU_ERR_NOMEM;
    ULONG total = 0;
    for (ULONG i = 0; i < count; ++i) {
        const uint8_t *entry = Data + 32 + 16 * i;
        const ULONG bytes = PgRead32(entry + 8);
        uint8_t *pointer = PgVirtioShared(Device, PgRead64(entry), bytes);
        if (!pointer || !bytes || bytes > Device->PoolSize - total) {
            ExFreePoolWithTag(spans, GPU_TAG);
            return GPU_ERR_PARAMETER;
        }
        spans[i] = (GPU_SPAN){pointer, bytes};
        total += bytes;
    }
    Resource->Spans = spans;
    Resource->SpanCount = count;
    Resource->BackingBytes = total;
    return GPU_OK;
}

static BOOLEAN Rectangle(const GPU_RESOURCE *Resource, const uint8_t *Data, PULONG X, PULONG Y,
                         PULONG Width, PULONG Height)
{
    *X = PgRead32(Data + 24);
    *Y = PgRead32(Data + 28);
    *Width = PgRead32(Data + 32);
    *Height = PgRead32(Data + 36);
    return *Width && *Height && *X <= Resource->Width && *Y <= Resource->Height &&
           *Width <= Resource->Width - *X && *Height <= Resource->Height - *Y;
}

static VOID TransferBacking(const GPU_RESOURCE *Resource, ULONG Offset, uint8_t *Pixels, ULONG Bytes,
                            BOOLEAN Upload)
{
    for (ULONG i = 0; i < Resource->SpanCount && Bytes; ++i) {
        const GPU_SPAN *span = &Resource->Spans[i];
        if (Offset >= span->Length) {
            Offset -= span->Length;
            continue;
        }
        const ULONG count = min(Bytes, span->Length - Offset);
        if (Upload)
            RtlCopyMemory(Pixels, span->Data + Offset, count);
        else
            RtlCopyMemory(span->Data + Offset, Pixels, count);
        Pixels += count;
        Bytes -= count;
        Offset = 0;
    }
}

static ULONG Transfer(PG_GPU *Gpu, GPU_RESOURCE *Resource, ULONG X, ULONG Y, ULONG Width, ULONG Height,
                      uint64_t Offset, ULONG Stride, const uint8_t *Command, ULONG Length, BOOLEAN Upload)
{
    if (!Width || !Height || X >= Resource->Width || Y >= Resource->Height ||
        Width > Resource->Width - X || Height > Resource->Height - Y)
        return GPU_ERR_PARAMETER;
    const ULONG pitch = Resource->Width * 4;
    const ULONG stride = Stride ? Stride : pitch;
    if (stride < Width * 4 || Offset > Resource->BackingBytes ||
        (uint64_t)(Height - 1) * stride + Width * 4 > Resource->BackingBytes - Offset)
        return GPU_ERR_PARAMETER;
    const BOOLEAN mirror = Resource->ColorBufferMirrored && PgGpuRendererTransfersColorBuffers();
    if (!Upload && !mirror)
        return GPU_ERR_UNSPEC;
    if (!EnsurePixels(Gpu, Resource))
        return GPU_ERR_NOMEM;
    if (!Upload) {
        ULONG status = PgGpuForwardPixels(Command, Length, Resource->Pixels, pitch * Resource->Height, FALSE);
        if (status != GPU_OK)
            return status;
    }
    for (ULONG row = 0; row < Height; ++row)
        TransferBacking(Resource, (ULONG)Offset + row * stride,
                        Resource->Pixels + (Y + row) * pitch + X * 4, Width * 4, Upload);
    if (Upload && mirror)
        return PgGpuForwardPixels(Command, Length, Resource->Pixels, pitch * Resource->Height, TRUE);
    return GPU_OK;
}

static ULONG Execute(PG_BLOCK *Device, const uint8_t *Data, ULONG Length, uint8_t *Reply,
                     PULONG ReplyLength)
{
    PG_GPU *gpu = Device->Gpu;
    const ULONG type = PgRead32(Data);
    GPU_RESOURCE *resource;
    ULONG id, x, y, width, height;
    ++gpu->Commands;
    switch (type) {
        case 0x0100: // GET_DISPLAY_INFO
            *ReplyLength = 24 + 16 * 24;
            PgWrite32(Reply + 32, PG_DISPLAY_WIDTH);
            PgWrite32(Reply + 36, PG_DISPLAY_HEIGHT);
            PgWrite32(Reply + 40, 1);
            return GPU_DISPLAY_INFO;
        case 0x010a: // GET_EDID
            if (Length != 32 || !(Device->DriverFeatures & PG_GPU_F_EDID))
                return GPU_ERR_PARAMETER;
            if (PgRead32(Data + 24))
                return GPU_ERR_SCANOUT;
            *ReplyLength = GPU_EDID_REPLY_BYTES;
            PgWrite32(Reply + 24, sizeof(ScanoutEdid));
            RtlCopyMemory(Reply + GPU_EDID_OFFSET, ScanoutEdid, sizeof(ScanoutEdid));
            return GPU_EDID;
        case 0x0101: // RESOURCE_CREATE_2D
            if (Length < 40)
                return GPU_ERR_PARAMETER;
            return CreateResource(gpu, PgRead32(Data + 24), PgRead32(Data + 28),
                                  PgRead32(Data + 32), PgRead32(Data + 36));
        case 0x0204: // RESOURCE_CREATE_3D
            // minigbm also sends this form for linear 2D buffers with guest backing.
            if (Length != 72 || PgRead32(Data + 28) != 2 || PgRead32(Data + 48) != 1 ||
                PgRead32(Data + 52) != 1 || PgRead32(Data + 56) || PgRead32(Data + 60) > 1)
                return GPU_ERR_PARAMETER;
            return CreateResource(gpu, PgRead32(Data + 24), PgRead32(Data + 32),
                                  PgRead32(Data + 40), PgRead32(Data + 44));
        case 0x0205: // TRANSFER_TO_HOST_3D
        case 0x0206: // TRANSFER_FROM_HOST_3D
            if (Length != 72 || PgRead32(Data + 32) || PgRead32(Data + 44) != 1 ||
                PgRead32(Data + 60))
                return GPU_ERR_PARAMETER;
            id = PgRead32(Data + 56);
            resource = id ? Find(gpu, id) : NULL;
            if (!resource)
                return GPU_ERR_RESOURCE;
            return Transfer(gpu, resource, PgRead32(Data + 24), PgRead32(Data + 28), PgRead32(Data + 36),
                            PgRead32(Data + 40), PgRead64(Data + 48), PgRead32(Data + 64),
                            Data, Length, type == 0x0205);
        case 0x0202: // CTX_ATTACH_RESOURCE
        case 0x0203: // CTX_DETACH_RESOURCE
            // Local 2D resources use guest backing, independent of a renderer context.
            if (Length != 32)
                return GPU_ERR_PARAMETER;
            id = PgRead32(Data + 24);
            return id && Find(gpu, id) ? GPU_OK : GPU_ERR_RESOURCE;
        case 0x0102: // RESOURCE_UNREF
        case 0x0107: // RESOURCE_DETACH_BACKING
            if (Length < 32)
                return GPU_ERR_PARAMETER;
            resource = Find(gpu, PgRead32(Data + 24));
            if (!resource || !resource->Id)
                return GPU_ERR_RESOURCE;
            if (type == 0x0102)
                ReleaseResource(gpu, resource);
            else
                ReleaseBacking(resource);
            return GPU_OK;
        case 0x0103: // SET_SCANOUT
            if (Length < 48)
                return GPU_ERR_PARAMETER;
            if (PgRead32(Data + 40))
                return GPU_ERR_SCANOUT;
            id = PgRead32(Data + 44);
            if (!id) {
                gpu->Scanout = 0;
                return GPU_OK;
            }
            resource = Find(gpu, id);
            if (!resource)
                return GPU_ERR_RESOURCE;
            if (!Rectangle(resource, Data, &x, &y, &width, &height) ||
                width != PG_DISPLAY_WIDTH || height != PG_DISPLAY_HEIGHT)
                return GPU_ERR_PARAMETER;
            gpu->Scanout = id;
            gpu->ScanX = x;
            gpu->ScanY = y;
            return GPU_OK;
        case 0x0104: // RESOURCE_FLUSH
        case 0x0105: // TRANSFER_TO_HOST_2D
            if (Length < (type == 0x0104 ? 48U : 56U))
                return GPU_ERR_PARAMETER;
            resource = Find(gpu, PgRead32(Data + (type == 0x0104 ? 40 : 48)));
            if (!resource || !resource->Id)
                return GPU_ERR_RESOURCE;
            if (type == 0x0105)
                return Transfer(gpu, resource, PgRead32(Data + 24), PgRead32(Data + 28), PgRead32(Data + 32),
                                PgRead32(Data + 36), PgRead64(Data + 40), 0, Data, Length, TRUE);
            if (gpu->Scanout == resource->Id) {
                // In background mode Android renders the 800x480 primary
                // scanout alongside every app display. Keep the initial
                // readiness frame, then avoid the readback IOCTL, kernel
                // copy and channel conversion until a pixel viewer connects.
                // The caller still writes the VirtIO response and fence.
                if (gpu->Frames && resource->ColorBufferMirrored &&
                    PgGpuRendererAppWindows() && !PgDisplayFrameRequested()) {
                    ++gpu->Frames;
                    return GPU_OK;
                }
                if (!EnsurePixels(gpu, resource))
                    return GPU_ERR_NOMEM;
                if (resource->ColorBufferMirrored && PgGpuRendererTransfersColorBuffers()) {
                    ULONG status = PgGpuForwardPixels(Data, Length, resource->Pixels,
                        resource->Width * resource->Height * 4, FALSE);
                    if (status != GPU_OK)
                        return status;
                }
                PgDisplayPublish(resource->Pixels + (gpu->ScanY * resource->Width + gpu->ScanX) * 4,
                                 resource->Width * 4, resource->Format == 67 || resource->Format == 134);
                ++gpu->Frames;
            }
            return GPU_OK;
        case 0x0106: // RESOURCE_ATTACH_BACKING
            if (Length < 32)
                return GPU_ERR_PARAMETER;
            resource = Find(gpu, PgRead32(Data + 24));
            return resource && resource->Id ? Attach(Device, resource, Data, Length) : GPU_ERR_RESOURCE;
        default:
            return GPU_ERR_UNSPEC;
    }
}

static BOOLEAN ForRenderer(PG_BLOCK *Device, const uint8_t *Command, ULONG Length)
{
    if (!Device->GpuArenaIpa || !(Device->DriverFeatures & 1) || !PgGpuRendererReady())
        return FALSE;
    const ULONG command = PgRead32(Command);
    switch (command) {
        case 0x0108: // GET_CAPSET_INFO
        case 0x0109: // GET_CAPSET
        case 0x010c: // RESOURCE_CREATE_BLOB
        case 0x0200: // CTX_CREATE
        case 0x0201: // CTX_DESTROY
        case 0x0207: // SUBMIT_3D
        case 0x0208: // RESOURCE_MAP_BLOB
        case 0x0209: // RESOURCE_UNMAP_BLOB
            return TRUE;
        case 0x0102: // RESOURCE_UNREF
        case 0x0202: // CTX_ATTACH_RESOURCE
        case 0x0203: // CTX_DETACH_RESOURCE
            return Length >= 32 && !Find(Device->Gpu, PgRead32(Command + 24));
        default:
            return FALSE;
    }
}

ULONG PgGpuRequest(PG_BLOCK *Device, BOOLEAN Cursor, const PG_VIRTIO_BUFFER *Buffers, ULONG Count)
{
    if (Cursor)
        return 0;
    ULONG length = 0, readable = 0, replyCapacity = 0;
    for (ULONG i = 0; i < Count; ++i) {
        const PG_VIRTIO_BUFFER *buffer = &Buffers[i];
        if (buffer->Write) {
            replyCapacity += min(buffer->Size, GPU_EDID_REPLY_BYTES - replyCapacity);
        } else {
            if (replyCapacity || buffer->Size > PG_GPU_COMMAND_MAX - length)
                return 0;
            length += buffer->Size;
            ++readable;
        }
    }
    if (length < 24 || replyCapacity < 24)
        return 0;
    if (!Device->Gpu->Command)
        return 0;
    uint8_t *command = Device->Gpu->Command;
    ULONG offset = 0;
    for (ULONG i = 0; i < readable; ++i) {
        RtlCopyMemory(command + offset, Buffers[i].Data, Buffers[i].Size);
        offset += Buffers[i].Size;
    }
    uint8_t reply[GPU_EDID_REPLY_BYTES] = {0};
    ULONG replyLength = 24;
    ULONG status;
    if (ForRenderer(Device, command, length)) {
        ULONG payloadBytes = min(replyCapacity - 24, PG_GPU_REPLY_MAX);
        status = PgGpuForward(command, length, reply + 24, &payloadBytes);
        replyLength += payloadBytes;
        ++Device->Gpu->Commands;
    } else {
        status = Execute(Device, command, length, reply, &replyLength);
        if (status == GPU_OK && PgRead32(command) == 0x0204 && Device->GpuArenaIpa &&
            (Device->DriverFeatures & 1) && PgGpuRendererMirrorsColorBuffers()) {
            GPU_RESOURCE *resource = Find(Device->Gpu, PgRead32(command + 24));
            ULONG payloadBytes = 0;
            status = PgGpuForward(command, length, reply + 24, &payloadBytes);
            if (status == GPU_OK)
                resource->ColorBufferMirrored = TRUE;
            else
                ReleaseResource(Device->Gpu, resource);
        }
    }
    if (replyLength > replyCapacity) {
        replyLength = 24;
        status = GPU_ERR_PARAMETER;
    }
    if (status >= GPU_ERR_UNSPEC) {
        ++Device->Errors;
        Device->Gpu->LastError = PgRead32(command);
    }
    PgWrite32(reply, status);
    PgWrite32(reply + 4, PgRead32(command + 4) & 3U);
    PgWrite64(reply + 8, PgRead64(command + 8));
    PgWrite32(reply + 16, PgRead32(command + 16));
    reply[20] = command[20];
    offset = 0;
    for (ULONG i = readable; i < Count && offset < replyLength; ++i) {
        ULONG copy = min(Buffers[i].Size, replyLength - offset);
        RtlCopyMemory(Buffers[i].Data, reply + offset, copy);
        offset += copy;
    }
    return offset;
}

uint64_t PgGpuProgress(const PG_GPU *Gpu)
{
    return ((uint64_t)Gpu->Frames << 32) | Gpu->Commands;
}
