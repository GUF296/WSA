/* SPDX-License-Identifier: BSD-2-Clause-Patent
 * Qualcomm platform op for an RM managed shared parcel. The temporary secure
 * descriptors use their own SHM bridge; guest pages stay owned by HLOS as well.
 */
#include "guest-private.h"

#define SCM_SUPPORTED 0x42000601U
#define SCM_BRIDGE_CREATE 0x42000c1eU
#define SCM_BRIDGE_DELETE 0x42000c1dU
#define SCM_ASSIGN 0x42000c16U
#define SCM_ASSIGN_ARGS 0x1117U
#define SCM_HLOS 3U
#define SCM_RM_MANAGED 0x3aU
#define SCM_BRIDGE_RW 6U
#define SCM_VM_COUNT_1 0x200U

extern VOID PianoScm(const uint64_t Args[8], uint64_t Output[5]);

static NTSTATUS Scm(PG_SCM_SESSION *Session, uint64_t Args[8], uint64_t Out[5], uint64_t *Raw)
{
    *Raw = UINT64_MAX;
    for (ULONG retries = 0; retries < 32; ++retries) {
        __try {
            PianoScm(Args, Out);
        } __except (GetExceptionCode() == STATUS_ILLEGAL_INSTRUCTION ||
                    GetExceptionCode() == STATUS_PRIVILEGED_INSTRUCTION ?
                    EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
            return GetExceptionCode();
        }
        *Raw = Out[0] ? Out[0] : Out[1];
        if (Out[0] == 1) {
            Args[0] = 1;
            Args[6] = Out[4];
            continue;
        }
        if (Out[0] == 2) {
            // No shared secure wait-queue interrupt handler is registered here.
            Session->Uncertain = TRUE;
            return STATUS_DEVICE_BUSY;
        }
        if ((int32_t)Out[0] == -12)
            return STATUS_DEVICE_BUSY;
        if (Out[0])
            return STATUS_DEVICE_PROTOCOL_ERROR;
        return STATUS_SUCCESS;
    }
    Session->Uncertain = TRUE;
    return STATUS_IO_TIMEOUT;
}

static NTSTATUS Supported(PG_SCM_SESSION *Session, uint32_t Function, uint64_t *Raw)
{
    uint64_t in[8] = {SCM_SUPPORTED, 1, Function & 0x3fffffffU};
    uint64_t out[5];
    NTSTATUS status = Scm(Session, in, out, Raw);
    return NT_SUCCESS(status) && !out[1] ? STATUS_NOT_SUPPORTED : status;
}

NTSTATUS PgScmProbeQcom(PBOOLEAN Present, uint64_t *FirstWords, uint64_t *LastWords)
{
    const uint64_t in[8] = {PG_SCM_QCOM_UID};
    uint64_t out[5];
    *Present = FALSE;
    *FirstWords = UINT64_MAX;
    *LastWords = UINT64_MAX;
    __try {
        PianoScm(in, out);
    } __except (GetExceptionCode() == STATUS_ILLEGAL_INSTRUCTION ||
                GetExceptionCode() == STATUS_PRIVILEGED_INSTRUCTION ?
                EXCEPTION_EXECUTE_HANDLER : EXCEPTION_CONTINUE_SEARCH) {
        return GetExceptionCode();
    }
    *FirstWords = (uint32_t)out[0] | ((uint64_t)(uint32_t)out[1] << 32);
    *LastWords = (uint32_t)out[2] | ((uint64_t)(uint32_t)out[3] << 32);
    *Present = *FirstWords == 0x1b57370bbd54bd19ULL && *LastWords == 0xe69d53549b606f94ULL;
    return STATUS_SUCCESS;
}

NTSTATUS PgScmOpen(PG_SCM_SESSION *Session, uint64_t *Raw)
{
    NTSTATUS status = Supported(Session, SCM_ASSIGN, Raw);
    if (NT_SUCCESS(status))
        status = Supported(Session, SCM_BRIDGE_CREATE, Raw);
    if (NT_SUCCESS(status))
        status = Supported(Session, SCM_BRIDGE_DELETE, Raw);
    if (!NT_SUCCESS(status))
        return status;
    PHYSICAL_ADDRESS high;
    high.QuadPart = MAXLONGLONG;
    Session->Page = MmAllocateContiguousMemory(PAGE_SIZE, high);
    if (!Session->Page)
        return STATUS_INSUFFICIENT_RESOURCES;
    RtlZeroMemory(Session->Page, PAGE_SIZE);
    Session->Physical = (uint64_t)MmGetPhysicalAddress(Session->Page).QuadPart;
    uint64_t in[8] = {SCM_BRIDGE_CREATE, 4, Session->Physical | SCM_BRIDGE_RW,
                      Session->Physical | SCM_BRIDGE_RW, PAGE_SIZE | SCM_VM_COUNT_1, SCM_HLOS};
    uint64_t out[5];
    status = Scm(Session, in, out, Raw);
    if (!NT_SUCCESS(status))
        return status;
    if (out[1])
        return STATUS_REQUEST_NOT_ACCEPTED;
    if (!out[2]) {
        Session->Uncertain = TRUE;
        return STATUS_DATA_ERROR;
    }
    Session->Bridge = out[2];
    Session->Bridged = TRUE;
    *Raw = out[2];
    return STATUS_SUCCESS;
}

NTSTATUS PgScmClose(PG_SCM_SESSION *Session, uint64_t *Raw)
{
    if (Session->Uncertain)
        return STATUS_DEVICE_BUSY;
    if (Session->Bridged) {
        uint64_t in[8] = {SCM_BRIDGE_DELETE, 1, Session->Bridge};
        uint64_t out[5];
        NTSTATUS status = Scm(Session, in, out, Raw);
        if (!NT_SUCCESS(status))
            return status;
        Session->Bridged = FALSE;
    }
    if (Session->Page) {
        RtlZeroMemory(Session->Page, PAGE_SIZE);
        MmFreeContiguousMemory(Session->Page);
        Session->Page = NULL;
    }
    return STATUS_SUCCESS;
}

NTSTATUS PgScmAssign(PG_SCM_SESSION *Session, PG_PHYS_EXTENT *Extent,
                    uint16_t GuestId, BOOLEAN Lend, BOOLEAN Restore, ULONG Rights, uint64_t *Raw)
{
    if (!Session->Bridged || Session->Uncertain || Extent->Assigned == !Restore ||
        !Extent->Size || Extent->Physical % PAGE_SIZE || Extent->Size % PAGE_SIZE ||
        !GuestId || GuestId == SCM_HLOS || GuestId == 0xff || GuestId == UINT16_MAX)
        return STATUS_INVALID_PARAMETER;

    const uint32_t guest = GuestId <= 63 ? GuestId : SCM_RM_MANAGED;
    uint8_t *buffer = Session->Page;
    const uint64_t pa = Session->Physical;
    RtlZeroMemory(buffer, 256);

    // Owner list, memory range, destination permissions, and extended SMC args.
    PgWrite32(buffer, Restore && Lend ? guest : SCM_HLOS);
    if (Restore && !Lend)
        PgWrite32(buffer + 4, guest);
    PgWrite64(buffer + 64, Extent->Physical);
    PgWrite64(buffer + 72, Extent->Size);
    PgWrite32(buffer + 128, Restore ? SCM_HLOS : guest);
    PgWrite32(buffer + 132, Restore ? 7 : Rights);
    if (!Restore && !Lend) {
        PgWrite32(buffer + 152, SCM_HLOS);
        PgWrite32(buffer + 156, 7);
    }
    PgWrite64(buffer + 192, Restore && !Lend ? 8 : 4);
    PgWrite64(buffer + 200, pa + 128);
    PgWrite64(buffer + 208, Restore || Lend ? 24 : 48);
    PianoCleanCache(buffer, 256);

    uint64_t in[8] = {SCM_ASSIGN, SCM_ASSIGN_ARGS, pa + 64, 16, pa, pa + 192};
    uint64_t out[5];
    NTSTATUS status = Scm(Session, in, out, Raw);
    if (!NT_SUCCESS(status))
        return status;
    if (out[1])
        return STATUS_REQUEST_NOT_ACCEPTED;
    Extent->Assigned = !Restore;
    return STATUS_SUCCESS;
}
