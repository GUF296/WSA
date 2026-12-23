// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <chrono>
#include "gfxstream/common/logging.h"
#include "gfxstream/system/System.h"

// Only the two synchronous, host-owned completion points use this short poll.
// Guest timeouts, externally observable status queries and queue-idle semantics
// stay untouched. VK_TIMEOUT here means the caller must use the normal wait.
template <bool WindowPost>
static VkResult wsaTryCompletedFence(PFN_vkGetFenceStatus status, VkDevice device, VkFence fence) {
    static const unsigned budgetUs = []() -> unsigned {
        const auto value = gfxstream::base::getEnvironmentVariable("GFXSTREAM_GUNYAH_FENCE_POLL_US");
        if (value == "250") return 250;
        if (value == "600") return 600;
        if (value == "950") return 950;
        return 0;
    }();
    if (!budgetUs || !status) return VK_TIMEOUT;
    using Clock = std::chrono::steady_clock;
    static const bool trace = gfxstream::base::getEnvironmentVariable(
        "GFXSTREAM_GUNYAH_TRACE_MEMORY") == "1";
    // Avoid burning a full budget every frame if work routinely runs longer.
    static thread_local unsigned misses = 0, cooldown = 0;
    if (cooldown) {
        --cooldown;
        return VK_TIMEOUT;
    }
    const auto start = Clock::now();
    const auto deadline = start + std::chrono::microseconds(budgetUs);
    VkResult result;
    do {
        result = status(device,fence);
        if (result != VK_NOT_READY) break;
        YieldProcessor();
    } while (Clock::now() < deadline);
    if (result == VK_NOT_READY) {
        if (++misses == 4) {
            misses = 0;
            cooldown = 16;
        }
    } else {
        misses = 0;
    }
    if (trace) {
        static thread_local unsigned polls = 0, hits = 0;
        static thread_local uint64_t elapsed = 0;
        elapsed += std::chrono::duration_cast<std::chrono::microseconds>(Clock::now()-start).count();
        hits += result == VK_SUCCESS;
        if (++polls == 256) {
            GFXSTREAM_INFO("WSA fence poll stage=%s budgetUs=%u polls=%u hits=%u totalUs=%llu",
                           WindowPost ? "window" : "release", budgetUs, polls, hits,
                           (unsigned long long)elapsed);
            polls = hits = 0;
            elapsed = 0;
        }
    }
    return result == VK_NOT_READY ? VK_TIMEOUT : result;
}
