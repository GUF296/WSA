/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Gunyah RM wire format and reply lifecycle cross-checked against
 * AuxiliaryOS kernel/virt/gunyah/{rpc,rm}.c and the Qualcomm RM API.
 */
#include "guest-private.h"

#define PG_RM_QUEUE_EMPTY 60U
#define PG_RM_QUEUE_FULL 61U
#define PG_RM_DEADLINE 18000000ULL

static NTSTATUS Send(PG_RM_CHANNEL *Rm, ULONG Size, BOOLEAN Last, uint64_t Deadline)
{
    do {
        uint64_t out[4];
        NTSTATUS status = PianoCallHvc(PIANO_GUNYAH_SEND, Rm->Tx, Size, (uintptr_t)Rm->Packet, Last, out);
        if (!NT_SUCCESS(status))
            return status;
        Rm->Raw = out[0];
        if (!out[0])
            return STATUS_SUCCESS;
        if (out[0] != PG_RM_QUEUE_FULL)
            return STATUS_DEVICE_PROTOCOL_ERROR;
        PgDelay();
    } while (KeQueryInterruptTime() < Deadline);
    return STATUS_IO_TIMEOUT;
}

static NTSTATUS Receive(PG_RM_CHANNEL *Rm, ULONG *Size)
{
    uint64_t out[4];
    NTSTATUS status = PianoCallHvc(PIANO_GUNYAH_RECEIVE, Rm->Rx, (uintptr_t)Rm->Packet, PIANO_RM_PACKET, 0, out);
    if (!NT_SUCCESS(status))
        return status;
    Rm->Raw = out[0];
    *Size = 0;
    if (out[0] == PG_RM_QUEUE_EMPTY)
        return STATUS_SUCCESS;
    if (out[0])
        return STATUS_DEVICE_PROTOCOL_ERROR;
    if (out[1] < 8 || out[1] > PIANO_RM_PACKET || Rm->Packet[0] != 0x21)
        return STATUS_DATA_ERROR;
    *Size = (ULONG)out[1];
    return STATUS_SUCCESS;
}

static VOID Notification(PG_RM_CHANNEL *Rm, ULONG Length, uint32_t Id)
{
    const uint8_t *p = Rm->Packet;
    if ((p[1] & 3) != 3 || Length < 16 || !Rm->GuestVmid ||
        PgRead16(p + 8) != Rm->GuestVmid)
        return;
    if (Id == PG_RM_VM_STATUS && Length == 16 && !PgRead16(p + 10) && p[12] <= PG_RM_RESET)
        Rm->State = p[12];
    else if (Id == PG_RM_VM_EXITED)
        Rm->State = PG_RM_EXITED;
}

NTSTATUS PgRmPoll(PG_RM_CHANNEL *Rm, PBOOLEAN Progress)
{
    ULONG size;
    NTSTATUS status = Receive(Rm, &size);
    *Progress = NT_SUCCESS(status) && size != 0;
    if (*Progress)
        Notification(Rm, size, PgRead32(Rm->Packet + 4));
    return status;
}

NTSTATUS PgRmCall(PG_RM_CHANNEL *Rm, uint32_t Id, const void *Payload, ULONG Bytes,
                  void *Reply, ULONG Capacity, ULONG *ReplyBytes)
{
    const uint8_t *data = Payload;
    uint8_t *reply = Reply;
    const uint64_t deadline = KeQueryInterruptTime() + PG_RM_DEADLINE;
    ULONG last = Bytes ? (Bytes - 1) / PG_RM_PACKET_BODY : 0;
    Rm->ErrorValid = FALSE;
    Rm->Sent = FALSE;
    Rm->Error = 0;
    Rm->Raw = UINT64_MAX;
    if (ReplyBytes)
        *ReplyBytes = 0;
    if (last >= PG_RM_MAX_FRAGMENTS)
        return STATUS_BUFFER_OVERFLOW;
    if (++Rm->Sequence == 0)
        ++Rm->Sequence;

    for (ULONG i = 0; i <= last; ++i) {
        ULONG offset = i * PG_RM_PACKET_BODY;
        ULONG part = min(Bytes - offset, PG_RM_PACKET_BODY);
        Rm->Packet[0] = 0x21;
        Rm->Packet[1] = (uint8_t)((last << 2) | (i ? 0 : 1));
        PgWrite16(Rm->Packet + 2, Rm->Sequence);
        PgWrite32(Rm->Packet + 4, Id);
        if (part)
            RtlCopyMemory(Rm->Packet + 8, data + offset, part);
        NTSTATUS status = Send(Rm, 8 + part, i == last, deadline);
        if (!NT_SUCCESS(status))
            return status;
        Rm->Sent = TRUE;
    }

    ULONG received = 0, expect = 0, total = 0;
    BOOLEAN first = TRUE;
    do {
        ULONG size = 0;
        NTSTATUS status = Receive(Rm, &size);
        if (!NT_SUCCESS(status))
            return status;
        if (!size) {
            PgDelay();
            continue;
        }
        const uint8_t *p = Rm->Packet;
        const ULONG type = p[1] & 3;
        const ULONG fragments = p[1] >> 2;
        const uint32_t message = PgRead32(p + 4);
        if (type == 3) {
            Notification(Rm, size, message);
            continue;
        }
        if (message != Id || PgRead16(p + 2) != Rm->Sequence)
            continue;

        ULONG offset = 8;
        if (first) {
            if (type != 2 || size < 12 || fragments >= PG_RM_MAX_FRAGMENTS)
                return STATUS_DATA_ERROR;
            expect = fragments;
            Rm->Error = PgRead32(p + 8);
            Rm->ErrorValid = TRUE;
            if (Rm->Error)
                return STATUS_REQUEST_NOT_ACCEPTED;
            first = FALSE;
            offset = 12;
        } else if (type || fragments != expect || ++received > expect) {
            return STATUS_DATA_ERROR;
        }

        const ULONG part = size - offset;
        if (part > Capacity - total)
            return STATUS_BUFFER_OVERFLOW;
        if (part)
            RtlCopyMemory(reply + total, p + offset, part);
        total += part;
        if (received == expect) {
            if (ReplyBytes)
                *ReplyBytes = total;
            return STATUS_SUCCESS;
        }
    } while (KeQueryInterruptTime() < deadline);
    return STATUS_IO_TIMEOUT;
}
