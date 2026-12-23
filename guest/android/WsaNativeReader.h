// SPDX-License-Identifier: BSD-2-Clause-Patent
// Private implementation included by WsaDirectDisplay.c for the NDK build.
// Minimal public ARM64 NDK ABI declarations for the freestanding build.
typedef struct AImage AImage;
typedef struct AImageReader AImageReader;
typedef struct ANativeWindow ANativeWindow;
typedef struct {
    void *context;
    void (*onImageAvailable)(void *, AImageReader *);
} ImageListener;
extern int AImageReader_newWithUsage(int, int, int, uint64_t, int, AImageReader **);
extern int AImageReader_getWindow(AImageReader *, ANativeWindow **);
extern int AImageReader_setImageListener(AImageReader *, ImageListener *);
extern int AImageReader_acquireNextImageAsync(AImageReader *, AImage **, int *);
extern void AImageReader_delete(AImageReader *);
extern int AImage_getHardwareBuffer(const AImage *, AHardwareBuffer **);
extern void AImage_deleteAsync(AImage *, int);
extern jobject ANativeWindow_toSurface(JNIEnv *, ANativeWindow *);
extern int eventfd(unsigned, int);
extern int eventfd_write(int, uint64_t);
extern int eventfd_read(int, uint64_t *);

typedef struct {
    int signal;
    AImageReader *reader;
} NativeReader;

enum { NO_BUFFER_AVAILABLE = -30001, FORMAT_RGBA8888 = 1, GPU_SAMPLED_IMAGE = 1 << 8 };

// The NDK callback only signals the publisher. It never touches the session,
// GEM cache, Java objects, or memory belonging to an old reader.
static void NotifyReader(void *context, AImageReader *reader)
{
    (void)reader;
    while (eventfd_write((int)(intptr_t)context, 1) < 0 && *__errno() == ERROR_INTERRUPTED) {}
}

JNIEXPORT jlong JNICALL Java_WsaDirectDisplay_createReader(JNIEnv *env, jclass type,
                                                         jint width, jint height)
{
    (void)env;
    (void)type;
    NativeReader *r = calloc(1, sizeof(*r));
    if (!r)
        return 0;
    r->signal = eventfd(0, OPEN_CLOEXEC);
    ImageListener listener = {(void *)(intptr_t)r->signal, NotifyReader};
    if (r->signal < 0 ||
        // Four buffers absorb one SurfaceFlinger scheduling gap without
        // allowing the publisher to build an unbounded queue. Five was
        // measured and reduced the usable rate on this 2-vCPU guest.
        AImageReader_newWithUsage(width, height, FORMAT_RGBA8888, GPU_SAMPLED_IMAGE, 4,
                                  &r->reader) != 0 ||
        AImageReader_setImageListener(r->reader, &listener) != 0) {
        if (r->reader)
            AImageReader_delete(r->reader);
        if (r->signal >= 0)
            close(r->signal);
        free(r);
        return 0;
    }
    return (jlong)(uintptr_t)r;
}

JNIEXPORT jobject JNICALL Java_WsaDirectDisplay_readerSurface(JNIEnv *env, jclass type, jlong handle)
{
    (void)type;
    NativeReader *r = (NativeReader *)(uintptr_t)handle;
    ANativeWindow *window = NULL;
    if (AImageReader_getWindow(r->reader, &window) || !window)
        return NULL;
    return ANativeWindow_toSurface(env, window);
}

JNIEXPORT void JNICALL Java_WsaDirectDisplay_wakeReader(JNIEnv *env, jclass type, jlong handle)
{
    (void)env;
    (void)type;
    NativeReader *r = (NativeReader *)(uintptr_t)handle;
    NotifyReader((void *)(intptr_t)r->signal, NULL);
}

JNIEXPORT void JNICALL Java_WsaDirectDisplay_deleteReader(JNIEnv *env, jclass type, jlong handle)
{
    (void)env;
    (void)type;
    NativeReader *r = (NativeReader *)(uintptr_t)handle;
    AImageReader_setImageListener(r->reader, NULL);
    AImageReader_delete(r->reader);
    close(r->signal);
    free(r);
}

JNIEXPORT jboolean JNICALL Java_WsaDirectDisplay_waitReader(JNIEnv *env, jclass type, jlong handle)
{
    (void)env;
    (void)type;
    NativeReader *r = (NativeReader *)(uintptr_t)handle;
    uint64_t signals;
    int status;
    do {
        status = eventfd_read(r->signal, &signals);
    } while (status < 0 && *__errno() == ERROR_INTERRUPTED);
    return status == 0;
}

// Low byte: 0 for a stale callback, 1 for sync, 2 for a release fence.
// The upper bits count superseded images, each returned with its own fence.
JNIEXPORT jint JNICALL Java_WsaDirectDisplay_postLatest(JNIEnv *env, jclass type, jlong session,
                                                        jlong handle)
{
    (void)env;
    (void)type;
    GpuSession *gpu = (GpuSession *)(uintptr_t)session;
    NativeReader *r = (NativeReader *)(uintptr_t)handle;
    AImage *image = NULL;
    int acquire = -1, release = -1;
    int skipped = 0;
    // Keep each acquire fd paired with the image it protects. In particular
    // the Android acquireLatest implementation can overwrite the previous
    // fd when it dequeues multiple buffers after a resize or scheduling gap.
    for (;;) {
        AImage *next = NULL;
        int nextAcquire = -1;
        int status = AImageReader_acquireNextImageAsync(r->reader, &next, &nextAcquire);
        if (status == NO_BUFFER_AVAILABLE)
            break;
        if (status != 0) {
            if (image)
                AImage_deleteAsync(image, acquire);
            return status;
        }
        if (image) {
            AImage_deleteAsync(image, acquire);
            ++skipped;
        }
        image = next;
        acquire = nextAcquire;
        if (skipped == 2)
            break; // Bound work even if SurfaceFlinger keeps queueing.
    }
    if (!image)
        return 0;
    AHardwareBuffer *buffer = NULL;
    int result = acquire < 0 ? 0 : WaitAndClose(acquire);
    if (result == 0) {
        result = AImage_getHardwareBuffer(image, &buffer);
        if (result == 0)
            result = SubmitFrame(gpu, buffer, &release);
    } else {
        result = -1001; // acquire fence could not be waited on
    }
    // Ownership of release passes to BufferQueue. The cache retains its own
    // fd so teardown can wait even while Android holds the original.
    AImage_deleteAsync(image, release);
    return result < 0 ? result : ((skipped << 8) | (release >= 0 ? 2 : 1));
}
