/* SPDX-License-Identifier: BSD-2-Clause-Patent */
#include <stdint.h>
#define PG_GUEST_CHUNK 0x200000U
#define PG_ANDROID_RAM_MAX (16384ULL * 1024U * 1024U)
#include "guest-ram-plan.h"

#define CHECK(pred) do { if (!(pred)) return __LINE__; } while (0)

static int CheckPlan(uint64_t target, uint32_t pattern, unsigned mode)
{
    PG_RAM_PLAN plan = { .Remaining = target };
    uint64_t total = 0;
    unsigned calls = 0;
    uint32_t preferred = PG_RAM_PREFERRED;
    uint64_t contiguous = 0;
    while (plan.Remaining) {
        const uint32_t request = PgRamContiguousRequest(plan.Remaining, preferred);
        if (!request) break;
        CHECK(request >= PG_GUEST_CHUNK && request <= plan.Remaining && !(request & (request - 1)));
        if (!mode || mode >= 3 || (mode == 1 && total >= target / 2)) {
            preferred = request >> 1;
            continue;
        }
        CHECK(PgRamAccept(&plan, request));
        total += request;
        contiguous += request;
        preferred = request;
    }
    if (mode == 2) CHECK(!plan.Remaining && contiguous == target);
    else if (!mode || mode >= 3) CHECK(!contiguous && plan.Remaining == target);
    else CHECK(contiguous && plan.Remaining);
    if (mode >= 3) {
        uint32_t ceiling = PG_GUEST_CHUNK;
        const uint64_t goal = mode == 3 ? target : (target * (pattern % 32)) / 32;
        while (total < goal) {
            const uint32_t bytes = PgRamRunRequest(plan.Remaining, ceiling);
            if (!bytes) break;
            CHECK(bytes <= ceiling && bytes <= plan.Remaining);
            CHECK(bytes >= PG_RAM_RUN_MIN && !(bytes % PG_RAM_GRANULE));
            if (ceiling > PG_RAM_RUN_MIN && (pattern & (bytes / PG_RAM_GRANULE))) {
                ceiling = bytes - 1;
                continue;
            }
            CHECK(PgRamAcceptRun(&plan, bytes));
            total += bytes;
            CHECK(total == plan.Runs && plan.Remaining + total == target);
        }
    }
    while (plan.Remaining) {
        CHECK(++calls < PG_RAM_BATCHES * 2);
        while (!PgRamRequest(&plan)) CHECK(PgRamNextTier(&plan));
        const uint32_t request = PgRamRequest(&plan);
        CHECK(request && request <= plan.Remaining);
        const uint32_t align = PgRamAlignment(&plan);
        uint32_t selector = (pattern >> ((calls - 1) & 15)) & 3;
        if (selector == 0 && plan.Tier + 1 < PG_RAM_TIERS) {
            CHECK(PgRamNextTier(&plan)); // no MDL at this alignment
            continue;
        }
        uint32_t got = request;
        if (selector == 1 && request > align)
            got = request - align;
        CHECK(got && got % align == 0 && got <= request);
        CHECK(PgRamAccept(&plan, got));
        total += got;
        CHECK(total + plan.Remaining == target);
    }
    uint64_t sum = plan.Runs;
    for (uint32_t i = 0; i < PG_RAM_TIERS; ++i) {
        CHECK(plan.Allocated[i] % PG_RAM_ALIGNMENT(i) == 0);
        sum += plan.Allocated[i];
    }
    CHECK(sum == target && total == target);
    return 0;
}

int RamTest(void)
{
    const uint32_t sizes[] = {64, 126, 128, 130, 2048, 2560, 4096, 6144, 8192, 12288, 16382, 16384};
    for (unsigned i = 0; i < sizeof(sizes)/sizeof(sizes[0]); ++i)
        for (unsigned mask = 0; mask < 1024; ++mask) {
            for (unsigned mode = 0; mode < 5; ++mode) {
                int error = CheckPlan((uint64_t)sizes[i] << 20, mask, mode);
                if (error) return error;
            }
        }
    PG_RAM_PLAN plan = { .Remaining = PG_ANDROID_RAM_MAX };
    CHECK(!PgRamAcceptRun(&plan, 0));
    CHECK(!PgRamAcceptRun(&plan, PG_RAM_RUN_MIN - 1));
    CHECK(!PgRamAcceptRun(&plan, PG_RAM_RUN_MIN + PG_RAM_GRANULE));
    CHECK(!PgRamAcceptRun(&plan, PG_GUEST_CHUNK + 1));
    CHECK(PgRamRunRequest(PG_RAM_RUN_MIN - 1, PG_GUEST_CHUNK) == 0);
    CHECK(!plan.Runs && plan.Remaining == PG_ANDROID_RAM_MAX);
    CHECK(!PgRamAccept(&plan, 0));
    CHECK(!PgRamAccept(&plan, PG_RAM_BATCH + PG_GUEST_CHUNK));
    CHECK(!PgRamAccept(&plan, PG_RAM_ALIGNMENT(0) - 1));
    CHECK(plan.Tier == 0 && plan.Remaining == PG_ANDROID_RAM_MAX);
    for (unsigned i = 1; i < PG_RAM_TIERS; ++i) {
        CHECK(PgRamNextTier(&plan));
        CHECK(PgRamAlignment(&plan) == (PG_GUEST_CHUNK >> i));
    }
    CHECK(!PgRamNextTier(&plan) && PgRamAlignment(&plan) == PG_RAM_GRANULE);
    return 0;
}
