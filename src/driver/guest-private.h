/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once
#include <ntddk.h>
#include "guest.h"
#include "guest-block.h"
#include "guest-vsock.h"

#define PG_RM_GET_LOG        0x00000005U
#define PG_RM_VM_ALLOC       0x56000001U
#define PG_RM_VM_DEALLOC     0x56000002U
#define PG_RM_VM_START       0x56000004U
#define PG_RM_VM_STOP        0x56000005U
#define PG_RM_VM_RESET       0x56000006U
#define PG_RM_VM_CONFIG      0x56000009U
#define PG_RM_VM_INIT        0x5600000bU
#define PG_RM_VM_RESOURCES   0x56000020U
#define PG_RM_VM_CONTEXT     0x56000031U
#define PG_RM_VM_LAYOUT      0x56000034U
#define PG_RM_MEM_LEND       0x51000012U
#define PG_RM_MEM_SHARE      0x51000013U
#define PG_RM_MEM_APPEND     0x51000018U
#define PG_RM_MEM_RECLAIM    0x51000015U
#define PG_RM_MEM_LOOKUP_SGL 0x5100001aU
#define PG_MEM_RW 6U
#define PG_MEM_RWX 7U
#define PG_RM_MEM_INVALID    0x0000000aU
#define PG_RM_UNIMPLEMENTED  UINT32_MAX
#define PG_RM_VM_EXITED      0x56100001U
#define PG_RM_VM_STATUS      0x56100008U
#define PG_RM_PACKET_BODY    232U
#define PG_RM_MAX_FRAGMENTS  8U
#define PG_RM_READY          2U
#define PG_RM_RUNNING        3U
#define PG_RM_INIT_FAILED    8U
#define PG_RM_EXITED         9U
#define PG_RM_RESET          11U
#define PG_SCM_QCOM_UID      0x86003f01U

typedef struct {
    uint64_t Tx, Rx;
    uint16_t Sequence, GuestVmid;
    uint32_t State;
    uint32_t Error;
    uint64_t Raw;
    BOOLEAN ErrorValid, Sent;
    uint8_t Packet[PIANO_RM_PACKET];
} PG_RM_CHANNEL;

typedef struct {
    uint64_t Physical, Size;
    BOOLEAN Assigned;
} PG_PHYS_EXTENT;

typedef struct {
    PVOID Page;
    uint64_t Physical;
    uint64_t Bridge;
    BOOLEAN Bridged, Uncertain;
} PG_SCM_SESSION;

typedef struct {
    ULONG Index, Capacity;
} PG_RM_LOG_CURSOR;

static __forceinline uint16_t PgRead16(const void *Data)
{
    const uint8_t *p = Data;
    return (uint16_t)(p[0] | ((uint16_t)p[1] << 8));
}
static __forceinline uint32_t PgRead32(const void *Data)
{
    const uint8_t *p = Data;
    return (uint32_t)PgRead16(p) | ((uint32_t)PgRead16(p + 2) << 16);
}
static __forceinline uint64_t PgRead64(const void *Data)
{
    const uint8_t *p = Data;
    return (uint64_t)PgRead32(p) | ((uint64_t)PgRead32(p + 4) << 32);
}
static __forceinline void PgWrite16(void *Data, uint16_t Value)
{
    uint8_t *p = Data;
    p[0] = (uint8_t)Value;
    p[1] = (uint8_t)(Value >> 8);
}
static __forceinline void PgWrite32(void *Data, uint32_t Value)
{
    uint8_t *p = Data;
    PgWrite16(p, (uint16_t)Value);
    PgWrite16(p + 2, (uint16_t)(Value >> 16));
}
static __forceinline void PgWrite64(void *Data, uint64_t Value)
{
    uint8_t *p = Data;
    PgWrite32(p, (uint32_t)Value);
    PgWrite32(p + 4, (uint32_t)(Value >> 32));
}
static __forceinline void PgDelay(void)
{
    LARGE_INTEGER delay;
    delay.QuadPart = -10000;
    KeDelayExecutionThread(KernelMode, FALSE, &delay);
}

NTSTATUS PgRmCall(PG_RM_CHANNEL *Rm, uint32_t Id, const void *Payload, ULONG Bytes,
                  void *Reply, ULONG Capacity, ULONG *ReplyBytes);
NTSTATUS PgRmPoll(PG_RM_CHANNEL *Rm, PBOOLEAN Progress);
NTSTATUS PianoGetFirmwareRmLog(PHYSICAL_ADDRESS *Address, PULONG Size);
NTSTATUS PgReadFirmwareRmLog(PG_RM_LOG_CURSOR *Cursor, PULONG Finding);
NTSTATUS PgScmProbeQcom(PBOOLEAN Present, uint64_t *FirstWords, uint64_t *LastWords);
NTSTATUS PgScmOpen(PG_SCM_SESSION *Session, uint64_t *Raw);
NTSTATUS PgScmClose(PG_SCM_SESSION *Session, uint64_t *Raw);
NTSTATUS PgScmAssign(PG_SCM_SESSION *Session, PG_PHYS_EXTENT *Extent,
                    uint16_t GuestId, BOOLEAN Lend, BOOLEAN Restore, ULONG Rights, uint64_t *Raw);
VOID PianoCleanCache(const VOID *Address, SIZE_T Size);
NTSTATUS PgDisplayAttach(VOID);
VOID PgDisplayDetach(VOID);
NTSTATUS PgDisplayTick(PBOOLEAN Stop);
BOOLEAN PgDisplayStopRequested(VOID);
BOOLEAN PgDisplayHasFrame(VOID);
VOID PgDisplayPublish(const uint8_t *Pixels, ULONG Pitch, BOOLEAN SwapRedBlue);
VOID PgDisplaySerial(uint8_t Letter);
BOOLEAN PgGpuRendererReady(VOID);
BOOLEAN PgGpuRendererMirrorsColorBuffers(VOID);
BOOLEAN PgGpuRendererTransfersColorBuffers(VOID);
BOOLEAN PgGpuRendererAppWindows(VOID);
BOOLEAN PgDisplayFrameRequested(VOID);
ULONG PgGpuForward(const uint8_t *Command, ULONG Length, uint8_t *Payload, PULONG PayloadBytes);
ULONG PgGpuForwardPixels(const uint8_t *Command, ULONG Length, uint8_t *Pixels, ULONG Bytes, BOOLEAN Upload);
BOOLEAN PgDisplayMmio(BOOLEAN Write, uint64_t Address, ULONG Bytes, uint64_t *Value);
