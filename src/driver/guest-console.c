/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "guest-private.h"

#define PG_CUTTLEFISH_OEMLOCK 10U
#define PG_CUTTLEFISH_SENSORS_CONTROL 18U
#define PG_CUTTLEFISH_HEADER 8U
#define PG_CUTTLEFISH_RESPONSE (1U << 31)

static VOID AppendReply(PG_CONSOLE *Port, ULONG Command, const void *Payload, ULONG Length)
{
    uint8_t *header = Port->Reply + Port->ReplyBytes;
    PgWrite32(header, Command | PG_CUTTLEFISH_RESPONSE);
    PgWrite32(header + 4, Length);
    RtlCopyMemory(header + PG_CUTTLEFISH_HEADER, Payload, Length);
    Port->ReplyBytes += PG_CUTTLEFISH_HEADER + Length;
}

/* Both Cuttlefish HALs use little-endian SharedFdChannel framing. */
static VOID ParseRequests(PG_CONSOLE *Port)
{
    while (Port->PendingBytes >= PG_CUTTLEFISH_HEADER &&
           Port->ReplyBytes <= sizeof(Port->Reply) - PG_CUTTLEFISH_HEADER - 2) {
        const ULONG command = PgRead32(Port->Pending);
        const ULONG length = PgRead32(Port->Pending + 4);
        if ((command & PG_CUTTLEFISH_RESPONSE) || length > sizeof(Port->Pending) - PG_CUTTLEFISH_HEADER) {
            Port->PendingBytes = 0;
            break;
        }
        const ULONG frame = PG_CUTTLEFISH_HEADER + length;
        if (Port->PendingBytes < frame)
            break;
        if (Port->Number == PG_CUTTLEFISH_OEMLOCK && command <= 3 && length <= 1) {
            /* The virtual bootloader stays locked. Mutating requests
               return the same immutable state. */
            const uint8_t value = (uint8_t)(command == 3);
            AppendReply(Port, command, &value, sizeof(value));
        } else if (Port->Number == PG_CUTTLEFISH_SENSORS_CONTROL && command == 0) {
            static const char listSensors[] = "list-sensors";
            if (length >= sizeof(listSensors) - 1 &&
                RtlCompareMemory(Port->Pending + PG_CUTTLEFISH_HEADER, listSensors,
                                 sizeof(listSensors) - 1) == sizeof(listSensors) - 1) {
                static const char noSensors[] = "0\n";
                AppendReply(Port, 2, noSensors, sizeof(noSensors) - 1);
            }
        }
        Port->PendingBytes -= frame;
        RtlMoveMemory(Port->Pending, Port->Pending + frame, Port->PendingBytes);
    }
}

VOID PgConsoleWrite(PG_CONSOLE *Port, const PG_VIRTIO_BUFFER *Buffers, ULONG Count)
{
    if (Port->Number != PG_CUTTLEFISH_OEMLOCK && Port->Number != PG_CUTTLEFISH_SENSORS_CONTROL)
        return;
    for (ULONG i = 0; i < Count; ++i)
        if (Buffers[i].Write)
            return;
    for (ULONG i = 0; i < Count; ++i) {
        const uint8_t *data = Buffers[i].Data;
        ULONG remaining = Buffers[i].Size;
        while (remaining) {
            const ULONG bytes = min(remaining, (ULONG)sizeof(Port->Pending) - Port->PendingBytes);
            if (!bytes)
                return;
            RtlCopyMemory(Port->Pending + Port->PendingBytes, data, bytes);
            Port->PendingBytes += bytes;
            data += bytes;
            remaining -= bytes;
            ParseRequests(Port);
        }
    }
}

BOOLEAN PgConsoleRead(PG_CONSOLE *Port, const PG_VIRTIO_BUFFER *Buffers, ULONG Count, PULONG Written)
{
    if (!Port->ReplyBytes)
        return FALSE;
    for (ULONG i = 0; i < Count; ++i)
        if (!Buffers[i].Write)
            return TRUE;
    ULONG offset = 0;
    for (ULONG i = 0; i < Count && offset < Port->ReplyBytes; ++i) {
        const ULONG bytes = min(Buffers[i].Size, Port->ReplyBytes - offset);
        RtlCopyMemory(Buffers[i].Data, Port->Reply + offset, bytes);
        offset += bytes;
    }
    *Written = offset;
    Port->ReplyBytes -= offset;
    RtlMoveMemory(Port->Reply, Port->Reply + offset, Port->ReplyBytes);
    ParseRequests(Port);
    return TRUE;
}
