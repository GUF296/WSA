/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#ifndef PIANO_GUNYAH_HANDOFF_H
#define PIANO_GUNYAH_HANDOFF_H

#include <stdint.h>
#include <stddef.h>

#define PG_MAGIC 0x31484750U
#define PG_VERSION 2U
#define PG_V1_BYTES 760U
#define PG_MAX_RM_LOG_BYTES (1024U * 1024U)
#define PG_RECORD_ADDRESS 0xff6f6000ULL
#define PG_MAX_RM 8U
#define PG_IRQ_WORDS 12U

enum PgFdtState {
    PgFdtMissing, PgFdtAddressRejected, PgFdtMalformed, PgFdtReadFault,
    PgFdtParsed, PgFdtSkipped
};

enum PgProbeFlags {
    PgUidHvc = 1U << 0, PgUidSmc = 1U << 1, PgApiReply = 1U << 2,
    PgRmApiSupported = 1U << 3, PgHypervisorNode = 1U << 4,
    PgCandidatesTruncated = 1U << 5, PgProbeFault = 1U << 6,
    PgHypervisorDisabled = 1U << 7, PgPvmfwPresent = 1U << 8,
    PgVmCommPresent = 1U << 9, PgVmCommDynamic = 1U << 10
};

enum PgRmFlags {
    PgRmPreferred = 1U << 0, PgRmIrqsExtended = 1U << 1,
    PgRmIrqParentGic = 1U << 2
};

typedef struct {
    uint64_t Tx;
    uint64_t Rx;
    uint32_t IrqParent;
    uint32_t IrqWordCount;
    uint32_t IrqCellCount;
    uint32_t Flags;
    uint32_t Irq[PG_IRQ_WORDS];
} PG_RM;

typedef struct {
    uint32_t Magic;
    uint16_t Version;
    uint16_t Length;
    uint32_t EntryEl;
    uint32_t FdtState;
    uint64_t FdtAddress;
    uint32_t FdtSize;
    uint32_t Flags;
    uint32_t Uid[4];
    uint64_t Api;
    uint64_t Features[3];
    uint64_t PvmfwBase;
    uint64_t PvmfwSize;
    uint64_t VmCommBase;
    uint64_t VmCommSize;
    uint32_t RmCount;
    uint32_t FaultEsr;
    PG_RM Rm[PG_MAX_RM];
    uint32_t RmLogAddress;
    uint32_t RmLogSize;
} PG_HANDOFF;

_Static_assert(sizeof(PG_HANDOFF) == 768, "PGHY v2 layout");
_Static_assert(offsetof(PG_HANDOFF, RmLogAddress) == PG_V1_BYTES, "PGHY v1 prefix");
_Static_assert(offsetof(PG_HANDOFF, RmCount) == 112, "assembly layout");
_Static_assert(offsetof(PG_HANDOFF, FaultEsr) == 116, "assembly layout");

#endif
