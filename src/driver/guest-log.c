/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "guest-private.h"

#define PG_LOG_HEADER 8U
#define PG_LOG_TAIL 8192U
#define PG_LOG_TAG 'lRgP'

static NTSTATUS CopyLog(PHYSICAL_ADDRESS Address, uint8_t *Buffer, ULONG Length)
{
    SIZE_T copied = 0;
    const MM_COPY_ADDRESS source = {.PhysicalAddress = Address};
    NTSTATUS status = MmCopyMemory(Buffer, source, Length, MM_COPY_MEMORY_PHYSICAL, &copied);
    if (NT_SUCCESS(status) && copied == Length)
        return STATUS_SUCCESS;

    // This boot-provided read-only diagnostic range can be outside OS RAM.
    PVOID mapped = MmMapIoSpaceEx(Address, Length, PAGE_READONLY | PAGE_NOCACHE);
    if (!mapped)
        return NT_SUCCESS(status) ? STATUS_PARTIAL_COPY : status;
    __try {
        READ_REGISTER_BUFFER_UCHAR(mapped, Buffer, Length);
        status = STATUS_SUCCESS;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        status = GetExceptionCode();
    }
    MmUnmapIoSpace(mapped, Length);
    return status;
}

static BOOLEAN Contains(const uint8_t *Buffer, ULONG Length, const char *Text, ULONG TextLength)
{
    if (TextLength > Length)
        return FALSE;
    for (ULONG i = 0; i <= Length - TextLength; ++i)
        if (RtlCompareMemory(Buffer + i, Text, TextLength) == TextLength)
            return TRUE;
    return FALSE;
}

NTSTATUS PgReadFirmwareRmLog(PG_RM_LOG_CURSOR *Cursor, PULONG Finding)
{
    PHYSICAL_ADDRESS physical;
    ULONG length;
    NTSTATUS status = PianoGetFirmwareRmLog(&physical, &length);
    if (!NT_SUCCESS(status))
        return status;

    const ULONG read = Finding ? length : PG_LOG_HEADER;
    uint8_t *copy = ExAllocatePool2(POOL_FLAG_NON_PAGED, read, PG_LOG_TAG);
    if (!copy)
        return STATUS_INSUFFICIENT_RESOURCES;

    status = CopyLog(physical, copy, read);
    if (!NT_SUCCESS(status))
        goto out;
    ULONG index = PgRead32(copy);
    const ULONG capacity = PgRead32(copy + 4);
    if (!capacity || capacity > length - PG_LOG_HEADER || index > capacity) {
        status = STATUS_DATA_ERROR;
        goto out;
    }
    if (index == capacity)
        index = 0;
    if (!Finding) {
        Cursor->Index = index;
        Cursor->Capacity = capacity;
        goto out;
    }
    if (Cursor->Capacity != capacity || Cursor->Index == index) {
        status = STATUS_NOT_FOUND;
        goto out;
    }

    const ULONG delta = index >= Cursor->Index ? index - Cursor->Index : capacity - Cursor->Index + index;
    const ULONG count = min(delta, PG_LOG_TAIL);
    const ULONG start = (capacity + index - count) % capacity;
    uint8_t *tail = ExAllocatePool2(POOL_FLAG_NON_PAGED, count, PG_LOG_TAG);
    if (!tail) {
        status = STATUS_INSUFFICIENT_RESOURCES;
        goto out;
    }
    const ULONG first = min(count, capacity - start);
    RtlCopyMemory(tail, copy + PG_LOG_HEADER + start, first);
    RtlCopyMemory(tail + first, copy + PG_LOG_HEADER, count - first);
    static const char map[] = "map_dtb: memparcel_map_rm failed";
    static const char header[] = "map_dtb: invalid dtb";
    static const char size[] = "map_dtb: fdt_totalsize";
    static const char fallback[] = "failed to map device tree";
    static const char vdevices[] = "failed to create vdevices";
    static const char parcel[] = "process_memparcels";
    if (Contains(tail, count, map, sizeof(map) - 1))
        *Finding = 1;
    else if (Contains(tail, count, header, sizeof(header) - 1))
        *Finding = 2;
    else if (Contains(tail, count, size, sizeof(size) - 1))
        *Finding = 3;
    else if (Contains(tail, count, fallback, sizeof(fallback) - 1))
        *Finding = 4;
    else if (Contains(tail, count, vdevices, sizeof(vdevices) - 1))
        *Finding = 5;
    else if (Contains(tail, count, parcel, sizeof(parcel) - 1))
        *Finding = 6;
    else
        status = STATUS_NOT_FOUND;
    Cursor->Index = index;
    ExFreePoolWithTag(tail, PG_LOG_TAG);
out:
    ExFreePoolWithTag(copy, PG_LOG_TAG);
    return status;
}
