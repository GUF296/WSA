// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#if defined(__clang__) && defined(__aarch64__)
#include <arm_neon.h>
#endif

// The guest may already be preparing another command in the same mapping.
// Skip clean ranges, then preserve the original byte-granular ownership rule.
// In particular, never store a whole vector back into a guest mapping.
static inline void wsaMergeCoherentStaging(uint8_t* guest, uint8_t* host, uint8_t* snapshot,
                                           size_t size, int upload) {
    const uint8_t* changed = upload ? guest : host;
    if (!size || memcmp(changed, snapshot, size) == 0) return;
    int denseReadback = 0;
#if defined(__clang__) && defined(__aarch64__)
    // For dense results, avoid comparing every cache line twice. The samples
    // choose the loop shape only. Every byte still obeys the merge rule.
    if (!upload && size >= 256) {
        const size_t mid = size / 2;
        uint8x16_t equal = vceqq_u8(vld1q_u8(host), vld1q_u8(snapshot));
        equal = vorrq_u8(equal, vceqq_u8(vld1q_u8(host+mid), vld1q_u8(snapshot+mid)));
        equal = vorrq_u8(equal, vceqq_u8(vld1q_u8(host+size-16), vld1q_u8(snapshot+size-16)));
        denseReadback = !vmaxvq_u8(equal);
    }
#endif
    for (size_t base = 0; base < size;) {
        size_t length = size - base;
        if (!denseReadback && length > 64) length = 64;
        const size_t end = base + length;
        if (denseReadback || size <= 64 || memcmp(changed + base, snapshot + base, length) != 0) {
            size_t i = base;
#if defined(__clang__) && defined(__aarch64__)
            // Only store whole lanes on upload if every byte changed. Leave GPU
            // results in unchanged bytes alone even inside a dirty cache line.
            if (upload) {
                for (; end - i >= 16; i += 16) {
                    const uint8x16_t current = vld1q_u8(guest+i);
                    const uint8x16_t same = vceqq_u8(current, vld1q_u8(snapshot+i));
                    if (!vmaxvq_u8(same)) {
                        vst1q_u8(host+i,current);
                        vst1q_u8(snapshot+i,current);
                    } else if (!vminvq_u8(same)) {
                        for (size_t j=i; j<i+16; ++j) {
                            const uint8_t byte = guest[j];
                            if (byte != snapshot[j]) host[j] = snapshot[j] = byte;
                        }
                    }
                }
            }
#endif
            for (; i < end; ++i) {
                const uint8_t value = guest[i];
                if (upload) {
                    if (value != snapshot[i]) {
                        host[i] = value;
                        snapshot[i] = value;
                    }
                } else if (value == snapshot[i]) {
                    const uint8_t completed = host[i];
                    if (completed != value) {
                        guest[i] = completed;
                        snapshot[i] = completed;
                    }
                }
            }
        }
        base = end;
    }
}
