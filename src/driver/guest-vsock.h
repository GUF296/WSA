/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once

#define PG_VSOCK_HOST 2U
#define PG_VSOCK_GUEST 3U
#define PG_VSOCK_PORT 5555U
#define PG_VSOCK_IRQ 4U

#define PG_VSOCK_CONNECT 0x0022a020U
#define PG_VSOCK_WRITE   0x0022a024U
#define PG_VSOCK_READ    0x00226028U
#define PG_VSOCK_CLOSE   0x0022a02cU
#define PG_VSOCK_STATE   0x00226030U

typedef struct _PG_VSOCK PG_VSOCK;

VOID PgVsockInitialize(VOID);
NTSTATUS PgVsockAttach(PG_VSOCK **Link);
VOID PgVsockDetach(PG_VSOCK *Link);
VOID PgVsockReset(PG_VSOCK *Link);
NTSTATUS PgVsockControl(PFILE_OBJECT Owner, ULONG Control, PVOID Buffer, ULONG Input, ULONG Output, PULONG Returned);
VOID PgVsockCleanup(PFILE_OBJECT Owner);
BOOLEAN PgVsockReceive(PG_VSOCK *Link, const PG_VIRTIO_BUFFER *Buffers, ULONG Count, PULONG Written);
VOID PgVsockSend(PG_VSOCK *Link, const PG_VIRTIO_BUFFER *Buffers, ULONG Count);
