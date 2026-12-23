// SPDX-License-Identifier: BSD-2-Clause-Patent
#include <jni.h>
#include <stdint.h>
#include <stddef.h>

// Android ARM64 uses the Linux DRM ioctl layout. The display helper only
// needs PRIME import, resource info, context initialization and execbuffer.
#define DRM_IOCTL(direction, number, type) \
    (((unsigned long)(direction) << 30) | (sizeof(type) << 16) | (0x64U << 8) | (number))

typedef struct { uint32_t handle, flags; int32_t fd; } PrimeHandle;
typedef struct { uint32_t handle, pad; } GemClose;
typedef struct { uint32_t handle, resource, size, blobMemory; } ResourceInfo;
typedef struct { uint32_t count, pad; uint64_t parameters; } ContextInit;
typedef struct {
    uint64_t param;
    uint64_t value;
} GetParam;
typedef struct {
    uint32_t flags, size;
    uint64_t command, buffers;
    uint32_t bufferCount;
    int32_t fenceFd;
    uint32_t ring, syncobjStride, inputCount, outputCount;
    uint64_t inputs, outputs;
} ExecBuffer;

typedef struct { int fd; short events, revents; } PollFd;
typedef struct { int version, numFds, numInts, data[]; } NativeHandle;
typedef struct AHardwareBuffer AHardwareBuffer;
typedef struct {
    uint32_t width, height, layers, format;
    uint64_t usage;
    uint32_t stride, reserved0;
    uint64_t reserved1;
} BufferDescription;

extern int open(const char *, int, ...);
extern int close(int);
extern int dup(int);
extern int ioctl(int, unsigned long, ...);
extern int poll(PollFd *, unsigned long, int);
extern int *__errno(void);
extern void *calloc(unsigned long, unsigned long);
extern void free(void *);
extern AHardwareBuffer *AHardwareBuffer_fromHardwareBuffer(JNIEnv *, jobject);
extern const NativeHandle *AHardwareBuffer_getNativeHandle(const AHardwareBuffer *);
extern int AHardwareBuffer_getId(const AHardwareBuffer *, uint64_t *);
extern void AHardwareBuffer_describe(const AHardwareBuffer *, BufferDescription *);

enum {
    CAPSET_ID = 1, GFXSTREAM_VULKAN = 3, FENCE_FD_OUT = 2,
    OPEN_RDWR = 2, OPEN_CLOEXEC = 0x80000, POLL_IN = 1,
    ERROR_INVALID = 22, ERROR_IO = 5, ERROR_INTERRUPTED = 4, ERROR_NOMEM = 12,
    IMPORT_COUNT = 4,
    FRAME_COMMAND = 0x57534146U,
};

typedef struct {
    uint32_t opcode, resource, width, height, format;
    char token[32];
} FrameCommand;

typedef struct {
    uint64_t id, lastUse;
    uint32_t handle, resource;
    int pending; // dup of release fence + 1, zero for an idle import
} FrameImport;

typedef struct {
    int fd;
    uint64_t lastUse;
    FrameImport imports[IMPORT_COUNT];
    char token[32];
    int submit;
} GpuSession;

_Static_assert(sizeof(ExecBuffer) == 64, "VirtIO GPU execbuffer layout");
_Static_assert(sizeof(FrameCommand) == 52, "Direct display command layout");

static int WaitAndClose(int fd)
{
    if (fd < 0)
        return -ERROR_INVALID;
    PollFd fence = {fd, POLL_IN, 0};
    int ready;
    do {
        ready = poll(&fence, 1, -1);
    } while (ready < 0 && *__errno() == ERROR_INTERRUPTED);
    close(fd);
    return ready == 1 && (fence.revents & POLL_IN) && !(fence.revents & 8) ? 0 : -ERROR_IO;
}

static int FinishImport(FrameImport *entry)
{
    if (!entry->pending)
        return 0;
    int fd = entry->pending - 1;
    entry->pending = 0;
    return WaitAndClose(fd);
}

static void ReleaseImport(int fd, FrameImport *imported)
{
    if (!imported->handle)
        return;
    FinishImport(imported);
    GemClose entry = {imported->handle, 0};
    ioctl(fd, DRM_IOCTL(1, 0x09, GemClose), &entry);
    imported->handle = 0;
}

static int ImportFrame(GpuSession *gpu, const AHardwareBuffer *buffer,
                       FrameImport *temporary, FrameImport **imported)
{
    uint64_t id = 0;
    const int stableId = AHardwareBuffer_getId(buffer, &id) == 0;
    FrameImport *oldest = &gpu->imports[0];
    for (unsigned i = 0; i < IMPORT_COUNT; ++i) {
        FrameImport *entry = &gpu->imports[i];
        if (stableId && entry->handle && entry->id == id) {
            entry->lastUse = ++gpu->lastUse;
            *imported = entry;
            return 0;
        }
        if (!entry->handle || (oldest->handle && entry->lastUse < oldest->lastUse))
            oldest = entry;
    }

    const NativeHandle *native = AHardwareBuffer_getNativeHandle(buffer);
    if (!native || native->numFds < 1)
        return -ERROR_INVALID;
    PrimeHandle prime = {.fd = native->data[0]};
    if (ioctl(gpu->fd, DRM_IOCTL(3, 0x2e, PrimeHandle), &prime) < 0)
        return -*__errno();
    for (unsigned i = 0; i < IMPORT_COUNT; ++i) {
        FrameImport *entry = &gpu->imports[i];
        if (entry->handle == prime.handle) {
            // PRIME returns the existing handle when another HardwareBuffer
            // wraps the same dma-buf in this DRM file.
            if (stableId)
                entry->id = id;
            entry->lastUse = ++gpu->lastUse;
            *imported = entry;
            return 0;
        }
    }

    FrameImport entry = {.id = id, .lastUse = ++gpu->lastUse, .handle = prime.handle};
    ResourceInfo info = {.handle = prime.handle};
    if (ioctl(gpu->fd, DRM_IOCTL(3, 0x45, ResourceInfo), &info) < 0 || !info.resource) {
        ReleaseImport(gpu->fd, &entry);
        return -ERROR_IO;
    }
    entry.resource = info.resource;
    *imported = stableId ? oldest : temporary;
    ReleaseImport(gpu->fd, *imported);
    **imported = entry;
    return 0;
}

JNIEXPORT jlong JNICALL Java_WsaDirectDisplay_openGpu(JNIEnv *env, jclass type, jstring token)
{
    const int probe = (*env)->GetStringLength(env, token) != 32;
    (void)type;
    int fd = open("/dev/dri/renderD128", OPEN_RDWR | OPEN_CLOEXEC);
    if (fd < 0)
        return -*__errno();
    if (!probe) {
        const uint64_t parameters[] = {CAPSET_ID, GFXSTREAM_VULKAN};
        ContextInit context = {1, 0, (uintptr_t)parameters};
        if (ioctl(fd, DRM_IOCTL(3, 0x4b, ContextInit), &context) < 0) {
            int error = *__errno();
            close(fd);
            return -error;
        }
    }
    GpuSession *gpu = calloc(1, sizeof(*gpu));
    if (!gpu) {
        close(fd);
        return -ERROR_NOMEM;
    }
    gpu->fd = fd;
    gpu->submit = !probe;
    if (!probe) {
        // Java validates exactly 32 ASCII hex digits before opening the session.
        char encoded[33] = {0};
        (*env)->GetStringUTFRegion(env, token, 0, 32, encoded);
        for (int i = 0; i < 32; ++i)
            gpu->token[i] = encoded[i];
    }
    return (jlong)(uintptr_t)gpu;
}

JNIEXPORT jlong JNICALL Java_WsaDirectDisplay_probeVirtioParam(JNIEnv *env, jclass type, jint param)
{
    (void)env;
    (void)type;
    int fd = open("/dev/dri/renderD128", OPEN_RDWR | OPEN_CLOEXEC);
    if (fd < 0)
        return -*__errno();
    int value = 0;
    GetParam query = { .param = (uint64_t)(uint32_t)param, .value = (uint64_t)(uintptr_t)&value };
    int result = ioctl(fd, DRM_IOCTL(3, 0x43, GetParam), &query);
    int error = result < 0 ? -*__errno() : 0;
    close(fd);
    return error ? error : (jlong)value;
}

JNIEXPORT void JNICALL Java_WsaDirectDisplay_clearImports(JNIEnv *env, jclass type, jlong session)
{
    (void)env;
    (void)type;
    GpuSession *gpu = (GpuSession *)(uintptr_t)session;
    for (unsigned i = 0; i < IMPORT_COUNT; ++i)
        ReleaseImport(gpu->fd, &gpu->imports[i]);
}

JNIEXPORT void JNICALL Java_WsaDirectDisplay_closeGpu(JNIEnv *env, jclass type, jlong session)
{
    (void)env;
    (void)type;
    GpuSession *gpu = (GpuSession *)(uintptr_t)session;
    for (unsigned i = 0; i < IMPORT_COUNT; ++i)
        ReleaseImport(gpu->fd, &gpu->imports[i]);
    close(gpu->fd);
    free(gpu);
}

static int SubmitFrame(GpuSession *gpu, AHardwareBuffer *buffer, int *releaseFence)
{
    if (!buffer)
        return -ERROR_INVALID;
    FrameImport temporary = {0};
    FrameImport *imported;
    int result = ImportFrame(gpu, buffer, &temporary, &imported);
    if (result < 0)
        return result;
    if (FinishImport(imported) < 0)
        return -ERROR_IO;
    // Limit output to two submissions. A pending import is never evicted
    // until its fence signals, even if BufferQueue replaces all of its slots.
    if (releaseFence) {
        unsigned pending = 0;
        FrameImport *first = NULL;
        for (unsigned i = 0; i < IMPORT_COUNT; ++i) {
            FrameImport *entry = &gpu->imports[i];
            if (!entry->pending)
                continue;
            ++pending;
            if (!first || entry->lastUse < first->lastUse)
                first = entry;
        }
        if (pending >= 2 && FinishImport(first) < 0) {
            ReleaseImport(gpu->fd, &temporary);
            return -ERROR_IO;
        }
    }

    result = (int)imported->resource;
    if (gpu->submit) {
        BufferDescription desc;
        AHardwareBuffer_describe(buffer, &desc);
        FrameCommand frame = {FRAME_COMMAND, imported->resource, desc.width, desc.height, desc.format, {0}};
        for (int i = 0; i < 32; ++i)
            frame.token[i] = gpu->token[i];
        // Keep the GEM import alive until completion. The NDK path returns
        // the buffer with the fence, the synchronous path waits in place.
        ExecBuffer submission = {
            .flags = FENCE_FD_OUT, .size = sizeof(frame), .command = (uintptr_t)&frame,
            .buffers = (uintptr_t)&imported->handle, .bufferCount = 1, .fenceFd = -1,
        };
        if (ioctl(gpu->fd, DRM_IOCTL(3, 0x42, ExecBuffer), &submission) < 0) {
            result = -*__errno();
        } else {
            int hold = releaseFence && imported != &temporary ? dup(submission.fenceFd) : -1;
            if (hold >= 0) {
                imported->pending = hold + 1;
                *releaseFence = submission.fenceFd;
            } else if (WaitAndClose(submission.fenceFd) < 0) {
                result = -ERROR_IO;
            }
        }
    }
    if (result < 0 && imported != &temporary)
        ReleaseImport(gpu->fd, imported);
    ReleaseImport(gpu->fd, &temporary);
    return result;
}

JNIEXPORT jint JNICALL Java_WsaDirectDisplay_publish(JNIEnv *env, jclass type, jlong session,
                                                    jobject hardwareBuffer)
{
    (void)type;
    return SubmitFrame((GpuSession *)(uintptr_t)session,
                       AHardwareBuffer_fromHardwareBuffer(env, hardwareBuffer), NULL);
}

JNIEXPORT jboolean JNICALL Java_WsaDirectDisplay_hasNativeReader(JNIEnv *env, jclass type)
{
    (void)env;
    (void)type;
#ifdef WSA_NATIVE_READER
    return JNI_TRUE;
#else
    return JNI_FALSE;
#endif
}

#ifdef WSA_NATIVE_READER
#include "WsaNativeReader.h"
#endif
