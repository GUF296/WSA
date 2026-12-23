/* SPDX-License-Identifier: BSD-2-Clause-Patent */
// User-mode test of the real serialized VirtIO GPU command parser. The runner
// substitutes this preamble for the kernel header, without loading any driver.
#include <assert.h>
#include <stdint.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

typedef uint32_t ULONG, *PULONG;
typedef int BOOLEAN, NTSTATUS;
typedef void VOID;
#define TRUE 1
#define FALSE 0
#define STATUS_SUCCESS 0
#define STATUS_INSUFFICIENT_RESOURCES -1
#define POOL_FLAG_NON_PAGED 0
#define PG_GPU_F_EDID 2
#define PG_GPU_COMMAND_MAX 65536U
#define PG_GPU_REPLY_MAX 384U
#define PG_DISPLAY_WIDTH 800U
#define PG_DISPLAY_HEIGHT 480U
#ifndef min
#define min(a,b) ((a)<(b)?(a):(b))
#endif
#define RtlCopyMemory memcpy
#define RtlZeroMemory(p,n) memset((p),0,(n))
typedef struct _PG_GPU PG_GPU;
typedef struct { PG_GPU *Gpu; ULONG DriverFeatures, PoolSize, Errors; uint64_t GpuArenaIpa; } PG_BLOCK;
typedef struct { uint8_t *Data; ULONG Size; BOOLEAN Write; } PG_VIRTIO_BUFFER;
static int active, fail, appMode, requested, readbacks, displayed;
static uint8_t pool[128];
static void *allocate(size_t bytes) {
    if (fail) return NULL;
    void *ptr = calloc(1, bytes);
    if (ptr) ++active;
    return ptr;
}
#define ExAllocatePool2(flags,n,tag) allocate(n)
#define ExFreePoolWithTag(ptr,tag) do { free(ptr); --active; } while (0)
static ULONG PgRead32(const void *ptr) { ULONG v; memcpy(&v, ptr, 4); return v; }
static uint64_t PgRead64(const void *ptr) { uint64_t v; memcpy(&v, ptr, 8); return v; }
static void PgWrite32(void *ptr, ULONG v) { memcpy(ptr, &v, 4); }
static void PgWrite64(void *ptr, uint64_t v) { memcpy(ptr, &v, 8); }
static int PgGpuRendererReady(void) { return 1; }
static int PgGpuRendererMirrorsColorBuffers(void) { return 1; }
static int PgGpuRendererTransfersColorBuffers(void) { return 1; }
static int PgGpuRendererAppWindows(void) { return appMode; }
static int PgDisplayFrameRequested(void) { return requested; }
static void *PgVirtioShared(const PG_BLOCK *dev, uint64_t addr, ULONG bytes) {
    return addr < dev->PoolSize && bytes <= dev->PoolSize - addr ? pool + addr : NULL;
}
static ULONG PgGpuForward(const uint8_t *cmd, ULONG length, uint8_t *dst, PULONG size) {
    (void)cmd; (void)length; (void)dst; *size = 0; return 0x1100;
}
static ULONG PgGpuForwardPixels(const uint8_t *cmd, ULONG length, uint8_t *dst, ULONG size, BOOLEAN upload) {
    (void)cmd; (void)length;
    if (!upload) { ++readbacks; memset(dst, 0x66, size); }
    return 0x1100;
}
static void PgDisplayPublish(const uint8_t *data, ULONG pitch, BOOLEAN swap) {
    assert(*data == 0x66 && pitch == 3200 && swap); ++displayed;
}

#include "guest-gpu-under-test.c"

static ULONG sendCommand(PG_BLOCK *dev, uint8_t *cmd, ULONG len) {
    uint8_t response[24] = {0};
    const uint64_t fence = 0xabcddcba12345678ULL;
    PgWrite32(cmd + 4, 1); PgWrite64(cmd + 8, fence); PgWrite32(cmd + 16, 47);
    PG_VIRTIO_BUFFER io[] = {{cmd,len,0},{response,sizeof(response),1}};
    assert(PgGpuRequest(dev,FALSE,io,2) == sizeof(response));
    assert(PgRead32(response+4)==1 && PgRead64(response+8)==fence && PgRead32(response+16)==47);
    return PgRead32(response);
}

int main(void) {
    PG_BLOCK dev = {.DriverFeatures = 1, .PoolSize = sizeof(pool), .GpuArenaIpa = 1};
    assert(PgGpuCreate(&dev.Gpu, FALSE) == 0);
    assert(CreateResource(dev.Gpu,1,67,2049,480) == GPU_ERR_PARAMETER);
    PgGpuDestroy(dev.Gpu);
    assert(active==0 && PgGpuCreate(&dev.Gpu, TRUE)==0);
    PG_GPU *gpu = dev.Gpu;
    assert(CreateResource(gpu,1,67,4097,1) == GPU_ERR_PARAMETER);
    assert(CreateResource(gpu,1,67,1,0) == GPU_ERR_PARAMETER);
    assert(CreateResource(gpu,1,999,1,1) == GPU_ERR_PARAMETER);
    for (int i=1;i<=8;++i) assert(CreateResource(gpu,i,67,4096,4096)==GPU_OK);
    assert(gpu->Bytes==0 && gpu->LogicalBytes==GPU_LARGE_LOGICAL);
    assert(CreateResource(gpu,9,67,1,1)==GPU_ERR_NOMEM);
    fail=1;
    assert(!EnsurePixels(gpu,Find(gpu,1)) && !gpu->Bytes);
    fail=0;
    for (int i=1;i<=3;++i) assert(EnsurePixels(gpu,Find(gpu,i)));
    assert(gpu->Bytes==GPU_LARGE_TOTAL && !EnsurePixels(gpu,Find(gpu,4)));
    PgGpuReset(gpu);
    assert(!gpu->LogicalBytes && !gpu->Bytes && active==2);
    assert(CreateResource(gpu,1,67,4,4)==GPU_OK);
    GPU_RESOURCE *small = Find(gpu,1);
    uint8_t backing[64] = {0};
    PgWrite32(backing+28,2); PgWrite32(backing+40,21);
    PgWrite64(backing+48,32); PgWrite32(backing+56,43);
    assert(Attach(&dev,small,backing,sizeof(backing))==GPU_OK);
    memset(pool,9,sizeof(pool)); memset(pool+32,8,43);
    assert(Transfer(gpu,small,1,1,1,1,20,16,backing,64,TRUE)==GPU_OK);
    assert(small->Pixels[19]==0 && small->Pixels[20]==9 && small->Pixels[21]==8 &&
           small->Pixels[23]==8 && !small->Pixels[24]);
    assert(Transfer(gpu,small,1,1,1,1,61,16,backing,64,TRUE)==GPU_ERR_PARAMETER);
    PgGpuReset(gpu);
    uint8_t cmd[72] = {0};
    PgWrite32(cmd,0x204); PgWrite32(cmd+24,2); PgWrite32(cmd+28,2); PgWrite32(cmd+32,67);
    PgWrite32(cmd+40,800); PgWrite32(cmd+44,480); PgWrite32(cmd+48,1); PgWrite32(cmd+52,1);
    assert(sendCommand(&dev,cmd,72)==GPU_OK && !gpu->Bytes);
    memset(cmd,0,sizeof(cmd));
    PgWrite32(cmd,0x103); PgWrite32(cmd+32,800); PgWrite32(cmd+36,480); PgWrite32(cmd+44,2);
    assert(sendCommand(&dev,cmd,48)==GPU_OK);
    PgWrite32(cmd,0x104); PgWrite32(cmd+40,2);
    appMode=1;
    for (int i=0;i<120;++i) assert(sendCommand(&dev,cmd,48)==GPU_OK);
    assert(gpu->Frames==120 && readbacks==1 && displayed==1);
    requested=1;
    assert(sendCommand(&dev,cmd,48)==GPU_OK && displayed==2 && readbacks==2);
    requested=0; appMode=0;
    assert(sendCommand(&dev,cmd,48)==GPU_OK && displayed==3 && readbacks==3);
    PgGpuDestroy(gpu);
    assert(active==0);
    puts("GPU parser PASS: bounds, lazy allocation, memory limits, split backing, fences, on-demand scanout, cleanup");
    return 0;
}
