/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#pragma once

// A failed large allocation changes only the backing granularity. The
// selected RAM size is invariant. The remaining tail may span several MDLs.
#define PG_RAM_GRANULE (64U * 1024U)
#define PG_RAM_BATCH (128U * 1024U * 1024U)
#define PG_RAM_PREFERRED (32U * 1024U * 1024U)
#define PG_RAM_TIERS 6U
#define PG_RAM_BATCHES ((PG_ANDROID_RAM_MAX / PG_GUEST_CHUNK) + 64U)
#define PG_RAM_ALIGNMENT(Tier) (PG_GUEST_CHUNK >> (Tier))
_Static_assert(PG_RAM_ALIGNMENT(PG_RAM_TIERS - 1) == PG_RAM_GRANULE, "RAM tiers");
_Static_assert(PG_RAM_BATCH % PG_GUEST_CHUNK == 0, "RAM alignment");

typedef struct {
    uint64_t Remaining, Allocated[PG_RAM_TIERS], Runs;
    uint32_t Tier;
} PG_RAM_PLAN;

static inline uint32_t PgRamContiguousRequest(uint64_t Remaining, uint32_t Preferred)
{
    while (Preferred > Remaining)
        Preferred >>= 1;
    return Preferred >= PG_GUEST_CHUNK ? Preferred : 0;
}

// A 1 MiB free run may straddle a 1 MiB boundary. Requiring both ends
// to be naturally aligned discards these runs. SCM takes page-aligned
// ranges. Each guest slice is still exactly 64 KiB, even for these runs.
#define PG_RAM_RUN_MIN (6U * PG_RAM_GRANULE)
static inline uint32_t PgRamRunRequest(uint64_t Remaining, uint32_t Ceiling)
{
    const uint32_t lengths[] = {
        32U * PG_RAM_GRANULE, 24U * PG_RAM_GRANULE, 16U * PG_RAM_GRANULE,
        12U * PG_RAM_GRANULE, 8U * PG_RAM_GRANULE, PG_RAM_RUN_MIN
    };
    for (uint32_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); ++i)
        if (lengths[i] <= Ceiling && lengths[i] <= Remaining)
            return lengths[i];
    return 0;
}

static inline int PgRamAcceptRun(PG_RAM_PLAN *Plan, uint32_t Bytes)
{
    if (!Bytes || Bytes != PgRamRunRequest(Plan->Remaining, Bytes))
        return 0;
    Plan->Runs += Bytes;
    Plan->Remaining -= Bytes;
    return 1;
}

static inline uint32_t PgRamAlignment(const PG_RAM_PLAN *Plan)
{
    return PG_RAM_ALIGNMENT(Plan->Tier);
}

static inline uint32_t PgRamRequest(const PG_RAM_PLAN *Plan)
{
    const uint32_t available = Plan->Remaining > PG_RAM_BATCH ? PG_RAM_BATCH : (uint32_t)Plan->Remaining;
    return available & ~(PgRamAlignment(Plan) - 1);
}

static inline int PgRamNextTier(PG_RAM_PLAN *Plan)
{
    if (Plan->Tier + 1 >= PG_RAM_TIERS)
        return 0;
    ++Plan->Tier;
    return 1;
}

static inline int PgRamAccept(PG_RAM_PLAN *Plan, uint32_t Bytes)
{
    if (!Bytes || Bytes > PgRamRequest(Plan) || Bytes % PgRamAlignment(Plan))
        return 0;
    Plan->Allocated[Plan->Tier] += Bytes;
    Plan->Remaining -= Bytes;
    return 1;
}
