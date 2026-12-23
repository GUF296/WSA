// SPDX-License-Identifier: Apache-2.0
#pragma once
#include <stdint.h>
// Two NT handles for a single dedicated allocation. Both belong to the caller.
// Do not use the resource after the corresponding ColorBuffer is released.
struct GfxstreamDisplayResource {
    uint32_t size, width, height, format;
    uint32_t imageFlags, usage, memoryType, reserved;
    uint64_t allocationSize;
    void* display;
    void* opaque;
};
