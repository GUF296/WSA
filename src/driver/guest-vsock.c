/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include "guest-private.h"

#define SOCKET_TAG 'sGgP'
#define SOCKET_BUFFER (32U * 1024U)
#define SOCKET_PACKET 4096U
#define SOCKET_HEADER 44U
#define SOCKET_STREAM 1U
#define SOCKET_CONNECTIONS 2U

enum SocketOperation { Connect = 1, Accept, Reset, Shutdown, ReadWrite, CreditUpdate, CreditRequest };
enum SocketState { Closed, Connecting, Connected };

typedef struct {
    uint8_t FromGuest[SOCKET_BUFFER], ToGuest[SOCKET_BUFFER];
    ULONG RxHead, RxCount, RxForward, TxHead, TxCount, TxSent;
    ULONG PeerAllocation, PeerForward, HostPort;
    ULONG State, Pending;
    PFILE_OBJECT Owner;
} PG_VSOCK_STREAM;

struct _PG_VSOCK {
    PG_VSOCK_STREAM Streams[SOCKET_CONNECTIONS];
    ULONG NextPort, NextStream;
    ULONG RejectedPort, RejectedHostPort;
};

static FAST_MUTEX Lock;
static PG_VSOCK *Active;

VOID PgVsockInitialize(VOID)
{
    ExInitializeFastMutex(&Lock);
}

NTSTATUS PgVsockAttach(PG_VSOCK **Link)
{
    *Link = ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(PG_VSOCK), SOCKET_TAG);
    if (!*Link)
        return STATUS_INSUFFICIENT_RESOURCES;
    (*Link)->NextPort = 40000;
    ExAcquireFastMutex(&Lock);
    Active = *Link;
    ExReleaseFastMutex(&Lock);
    return STATUS_SUCCESS;
}

VOID PgVsockDetach(PG_VSOCK *Link)
{
    ExAcquireFastMutex(&Lock);
    Active = NULL;
    ExReleaseFastMutex(&Lock);
    ExFreePoolWithTag(Link, SOCKET_TAG);
}

static VOID Close(PG_VSOCK_STREAM *Stream)
{
    Stream->State = Closed;
    Stream->Pending = 0;
    Stream->Owner = NULL;
    Stream->TxHead = Stream->TxCount = Stream->TxSent = 0;
    Stream->RxHead = Stream->RxCount = Stream->RxForward = 0;
    Stream->PeerAllocation = Stream->PeerForward = 0;
}

static VOID RequestClose(PG_VSOCK_STREAM *Stream)
{
    if (Stream->State == Connected || (Stream->State == Connecting && Stream->Pending != Connect)) {
        Stream->Owner = NULL;
        Stream->Pending = Reset;
    } else {
        Close(Stream);
    }
}

static PG_VSOCK_STREAM *FindOwner(PFILE_OBJECT Owner)
{
    if (Active && Owner) {
        for (ULONG i = 0; i < SOCKET_CONNECTIONS; ++i)
            if (Active->Streams[i].Owner == Owner)
                return &Active->Streams[i];
    }
    return NULL;
}

VOID PgVsockCleanup(PFILE_OBJECT Owner)
{
    ExAcquireFastMutex(&Lock);
    PG_VSOCK_STREAM *stream = FindOwner(Owner);
    if (stream)
        RequestClose(stream);
    ExReleaseFastMutex(&Lock);
}

VOID PgVsockReset(PG_VSOCK *Link)
{
    ExAcquireFastMutex(&Lock);
    for (ULONG i = 0; i < SOCKET_CONNECTIONS; ++i)
        Close(&Link->Streams[i]);
    Link->RejectedPort = 0;
    ExReleaseFastMutex(&Lock);
}

static VOID RingPut(uint8_t *Ring, ULONG Head, ULONG Pending, const uint8_t *Data, ULONG Length)
{
    const ULONG at = (Head + Pending) % SOCKET_BUFFER;
    const ULONG first = min(Length, SOCKET_BUFFER - at);
    RtlCopyMemory(Ring + at, Data, first);
    if (first < Length)
        RtlCopyMemory(Ring, Data + first, Length - first);
}

static VOID RingGet(const uint8_t *Ring, ULONG *Head, uint8_t *Data, ULONG Length)
{
    const ULONG first = min(Length, SOCKET_BUFFER - *Head);
    RtlCopyMemory(Data, Ring + *Head, first);
    if (first < Length)
        RtlCopyMemory(Data + first, Ring, Length - first);
    *Head = (*Head + Length) % SOCKET_BUFFER;
}

NTSTATUS PgVsockControl(PFILE_OBJECT Owner, ULONG Control, PVOID Buffer, ULONG Input, ULONG Output, PULONG Returned)
{
    NTSTATUS status = STATUS_SUCCESS;
    ExAcquireFastMutex(&Lock);
    PG_VSOCK_STREAM *stream = FindOwner(Owner);
    if (!Active) {
        status = STATUS_DEVICE_NOT_READY;
    } else if (Control == PG_VSOCK_STATE && !Input && Output == sizeof(ULONG)) {
        PgWrite32(Buffer, stream ? stream->State : Closed);
        *Returned = sizeof(ULONG);
    } else if (Control == PG_VSOCK_CONNECT && !Input && !Output) {
        if (stream) {
            status = STATUS_DEVICE_BUSY;
        } else {
            for (ULONG i = 0; i < SOCKET_CONNECTIONS; ++i) {
                if (Active->Streams[i].State == Closed) {
                    stream = &Active->Streams[i];
                    break;
                }
            }
            if (!stream) {
                status = STATUS_DEVICE_BUSY;
            } else {
                stream->Owner = Owner;
                stream->HostPort = Active->NextPort++;
                stream->State = Connecting;
                stream->Pending = Connect;
            }
        }
    } else if (Control == PG_VSOCK_CLOSE && !Input && !Output) {
        if (stream)
            RequestClose(stream);
    } else if (Control == PG_VSOCK_WRITE && Input && Input <= SOCKET_PACKET && !Output) {
        if (!stream || stream->State != Connected) {
            status = STATUS_PIPE_DISCONNECTED;
        } else if (Input > SOCKET_BUFFER - stream->TxCount) {
            status = STATUS_DEVICE_BUSY;
        } else {
            RingPut(stream->ToGuest, stream->TxHead, stream->TxCount, Buffer, Input);
            stream->TxCount += Input;
        }
    } else if (Control == PG_VSOCK_READ && !Input && Output && Output <= SOCKET_PACKET) {
        if (!stream || stream->State != Connected) {
            status = STATUS_PIPE_DISCONNECTED;
        } else {
            const ULONG count = min(Output, stream->RxCount);
            RingGet(stream->FromGuest, &stream->RxHead, Buffer, count);
            stream->RxCount -= count;
            stream->RxForward += count;
            if (count && !stream->Pending)
                stream->Pending = CreditUpdate;
            *Returned = count;
        }
    } else {
        status = STATUS_INVALID_PARAMETER;
    }
    ExReleaseFastMutex(&Lock);
    return status;
}

static BOOLEAN Transfer(const PG_VIRTIO_BUFFER *Buffers, ULONG Count, ULONG Skip,
                        uint8_t *Data, ULONG Length, BOOLEAN Write)
{
    for (ULONG i = 0; i < Count && Length; ++i) {
        const PG_VIRTIO_BUFFER *buffer = &Buffers[i];
        if (buffer->Write != Write)
            return FALSE;
        if (Skip >= buffer->Size) {
            Skip -= buffer->Size;
            continue;
        }
        const ULONG bytes = min(Length, buffer->Size - Skip);
        if (Write)
            RtlCopyMemory(buffer->Data + Skip, Data, bytes);
        else
            RtlCopyMemory(Data, buffer->Data + Skip, bytes);
        Data += bytes;
        Length -= bytes;
        Skip = 0;
    }
    return !Length;
}

BOOLEAN PgVsockReceive(PG_VSOCK *Link, const PG_VIRTIO_BUFFER *Buffers, ULONG Count, PULONG Written)
{
    ULONG size = 0, op = 0, port = PG_VSOCK_PORT, host = 0, budget = 0;
    PG_VSOCK_STREAM *stream = NULL;
    uint8_t packet[SOCKET_HEADER + SOCKET_PACKET];
    ExAcquireFastMutex(&Lock);
    if (Link->RejectedPort) {
        op = Reset;
        port = Link->RejectedPort;
        host = Link->RejectedHostPort;
    } else {
        for (ULONG i = 0; i < SOCKET_CONNECTIONS; ++i) {
            const ULONG index = (Link->NextStream + i) % SOCKET_CONNECTIONS;
            PG_VSOCK_STREAM *candidate = &Link->Streams[index];
            op = candidate->Pending;
            if (!op && candidate->State == Connected && candidate->TxCount) {
                const ULONG sent = candidate->TxSent - candidate->PeerForward;
                if (sent < candidate->PeerAllocation) {
                    budget = candidate->PeerAllocation - sent;
                    op = ReadWrite;
                }
            }
            if (op) {
                stream = candidate;
                host = stream->HostPort;
                Link->NextStream = (index + 1) % SOCKET_CONNECTIONS;
                break;
            }
        }
    }
    if (!op) {
        ExReleaseFastMutex(&Lock);
        return FALSE;
    }

    ULONG available = 0;
    for (ULONG i = 0; i < Count && available < sizeof(packet); ++i) {
        if (!Buffers[i].Write)
            break;
        available += min(Buffers[i].Size, sizeof(packet) - available);
    }
    if (available >= SOCKET_HEADER) {
        if (op == ReadWrite) {
            size = min(min(available - SOCKET_HEADER, stream->TxCount), budget);
            if (!size) {
                ExReleaseFastMutex(&Lock);
                return FALSE;
            }
            RingGet(stream->ToGuest, &stream->TxHead, packet + SOCKET_HEADER, size);
            stream->TxCount -= size;
            stream->TxSent += size;
        }

        PgWrite64(packet, PG_VSOCK_HOST);
        PgWrite64(packet + 8, PG_VSOCK_GUEST);
        PgWrite32(packet + 16, host);
        PgWrite32(packet + 20, port);
        PgWrite32(packet + 24, size);
        PgWrite16(packet + 28, SOCKET_STREAM);
        PgWrite16(packet + 30, (uint16_t)op);
        PgWrite32(packet + 32, 0);
        PgWrite32(packet + 36, SOCKET_BUFFER);
        PgWrite32(packet + 40, stream ? stream->RxForward : 0);
        if (Transfer(Buffers, Count, 0, packet, SOCKET_HEADER + size, TRUE))
            *Written = SOCKET_HEADER + size;
        if (!stream)
            Link->RejectedPort = 0;
        else if (op == Reset)
            Close(stream);
        else
            stream->Pending = 0;
    }
    ExReleaseFastMutex(&Lock);
    return TRUE;
}

VOID PgVsockSend(PG_VSOCK *Link, const PG_VIRTIO_BUFFER *Buffers, ULONG Count)
{
    uint8_t header[SOCKET_HEADER];
    if (!Transfer(Buffers, Count, 0, header, sizeof(header), FALSE) ||
        PgRead64(header) != PG_VSOCK_GUEST || PgRead64(header + 8) != PG_VSOCK_HOST ||
        PgRead16(header + 28) != SOCKET_STREAM)
        return;
    const ULONG port = PgRead32(header + 16), host = PgRead32(header + 20);
    const ULONG size = PgRead32(header + 24), op = PgRead16(header + 30);
    const ULONG capacity = PgRead32(header + 36), ack = PgRead32(header + 40);
    ExAcquireFastMutex(&Lock);
    PG_VSOCK_STREAM *stream = NULL;
    if (port == PG_VSOCK_PORT) {
        for (ULONG i = 0; i < SOCKET_CONNECTIONS; ++i) {
            PG_VSOCK_STREAM *candidate = &Link->Streams[i];
            if (candidate->HostPort == host && candidate->State != Closed) {
                stream = candidate;
                break;
            }
        }
    }
    if (!stream) {
        if (op != Reset && port && host && !Link->RejectedPort) {
            Link->RejectedPort = port;
            Link->RejectedHostPort = host;
        }
    } else {
        stream->PeerAllocation = capacity;
        stream->PeerForward = ack;
        if (op == Accept && stream->State == Connecting)
            stream->State = Connected;
        else if (op == Reset)
            Close(stream);
        else if (op == Shutdown)
            stream->Pending = Reset;
        else if (op == CreditRequest && !stream->Pending)
            stream->Pending = CreditUpdate;
        else if (op == ReadWrite && stream->State == Connected && stream->Pending != Reset && size) {
            // The peer may send the entire credit window in one scatter/gather packet.
            const ULONG offset = (stream->RxHead + stream->RxCount) % SOCKET_BUFFER;
            const ULONG first = min(size, SOCKET_BUFFER - offset);
            if (size <= SOCKET_BUFFER - stream->RxCount &&
                Transfer(Buffers, Count, SOCKET_HEADER, stream->FromGuest + offset, first, FALSE) &&
                Transfer(Buffers, Count, SOCKET_HEADER + first, stream->FromGuest, size - first, FALSE))
                stream->RxCount += size;
            else
                stream->Pending = Reset;
        }
    }
    ExReleaseFastMutex(&Lock);
}
