// SPDX-License-Identifier: BSD-2-Clause-Patent
import android.app.ActivityThread;
import android.content.Context;
import android.graphics.PixelFormat;
import android.hardware.HardwareBuffer;
import android.hardware.SyncFence;
import android.hardware.display.DisplayManager;
import android.hardware.display.VirtualDisplay;
import android.hardware.display.VirtualDisplayConfig;
import android.hardware.input.InputManager;
import android.hardware.input.InputManagerGlobal;
import android.media.Image;
import android.media.ImageReader;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.Looper;
import android.os.PowerManager;
import android.os.SystemClock;
import android.view.InputDevice;
import android.view.MotionEvent;
import android.view.KeyCharacterMap;
import android.view.KeyEvent;
import android.view.Surface;

import java.io.BufferedReader;
import java.io.InputStreamReader;
import java.time.Duration;
import java.util.concurrent.ExecutionException;
import java.util.concurrent.FutureTask;
import java.util.concurrent.atomic.AtomicInteger;

public final class WsaDirectDisplay {
    private static final int DPI = 160;
    private static final int MAX_DIMENSION = 4096;
    private static final int PENDING_FRAME_LIMIT = 2;
    private static final int FLAGS = DisplayManager.VIRTUAL_DISPLAY_FLAG_PUBLIC
            | DisplayManager.VIRTUAL_DISPLAY_FLAG_PRESENTATION
            | DisplayManager.VIRTUAL_DISPLAY_FLAG_OWN_CONTENT_ONLY
            | DisplayManager.VIRTUAL_DISPLAY_FLAG_DESTROY_CONTENT_ON_REMOVAL
            | DisplayManager.VIRTUAL_DISPLAY_FLAG_SUPPORTS_TOUCH
            | DisplayManager.VIRTUAL_DISPLAY_FLAG_TRUSTED
            | DisplayManager.VIRTUAL_DISPLAY_FLAG_ALWAYS_UNLOCKED
            | DisplayManager.VIRTUAL_DISPLAY_FLAG_OWN_FOCUS;

    private final Handler worker;
    private final PowerManager power;
    private final long gpu;
    private boolean paused;
    private final Handler publisher;
    private final boolean probe;
    private VirtualDisplay display;
    private volatile ImageReader reader;
    private final boolean nativeFrames;
    private volatile long nativeReader;
    private Surface output;
    private int displayWidth, displayHeight;
    private int frames;
    private final AtomicInteger failures = new AtomicInteger();
    private long lastReport;
    private long totalFrames;
    private long pointerDownTime;
    private final long[] keyTimes = new long[KeyEvent.getMaxKeyCode() + 1];
    private final int[] keyRepeats = new int[keyTimes.length];
    // At most one in flight and one replaceable image. Retaining a stale
    // queued frame and discarding the final update can freeze the last scroll.
    private final Object mailbox = new Object();
    private Image queuedImage;
    private ImageReader queuedSource;
    private final AtomicInteger superseded = new AtomicInteger();
    private long acquireNanos, publishNanos;

    private static native long openGpu(String token);
    private static native void clearImports(long session);
    private static native void closeGpu(long session);
    private static native int publish(long session, HardwareBuffer buffer);
    private static native boolean hasNativeReader();
    private static native long createReader(int width, int height);
    private static native Surface readerSurface(long handle);
    private static native void wakeReader(long handle);
    private static native void deleteReader(long handle);
    private static native boolean waitReader(long handle);
    private static native int postLatest(long session, long handle);
    // Read-only DRM capability query used by the test branch.  Keeping this
    // beside the existing render-node open avoids adding a second guest
    // package just to inspect the VirtIO GPU feature bits.
    private static native long probeVirtioParam(int param);

    private WsaDirectDisplay(Handler worker, Handler publisher, PowerManager power, long gpu, String token) {
        this.worker = worker;
        this.publisher = publisher;
        this.power = power;
        this.gpu = gpu;
        probe = token.equals("probe");
        nativeFrames = !probe && hasNativeReader();
    }

    private static void checkSize(int width, int height) {
        if (width < 240 || height < 240 || width > MAX_DIMENSION || height > MAX_DIMENSION) {
            throw new IllegalArgumentException("Display dimensions must be between 240 and 4096");
        }
    }

    private ImageReader makeReader(int width, int height) {
        ImageReader next = ImageReader.newInstance(width, height, PixelFormat.RGBA_8888, PENDING_FRAME_LIMIT + 2,
                HardwareBuffer.USAGE_GPU_SAMPLED_IMAGE);
        next.setOnImageAvailableListener(this::frameAvailable, worker);
        return next;
    }

    private void start(DisplayManager manager, int width, int height) {
        checkSize(width, height);
        displayWidth = width;
        displayHeight = height;
        if (nativeFrames) {
            changeNativeReader(width, height);
        } else {
            reader = makeReader(width, height);
            output = reader.getSurface();
        }
        VirtualDisplayConfig config = new VirtualDisplayConfig.Builder("WSA application", width, height, DPI)
                .setFlags(FLAGS)
                .setRequestedRefreshRate(120)
                .setSurface(output)
                .build();
        display = manager.createVirtualDisplay(config);
        if (display == null) {
            throw new IllegalStateException("Could not create an Android virtual display");
        }
        lastReport = System.nanoTime();
        System.out.printf("READY %d %.3f%n", display.getDisplay().getDisplayId(), display.getDisplay().getRefreshRate());
        keepActive();
    }

    private void keepActive() {
        if (display == null) {
            return;
        }
        if (!paused) {
            power.userActivity(SystemClock.uptimeMillis(), PowerManager.USER_ACTIVITY_EVENT_OTHER, 0);
        }
        worker.postDelayed(this::keepActive, 7000);
    }

    private void pause(boolean value) {
        if (display == null || value == paused) return;
        display.setSurface(value ? null : output);
        paused = value;
        if (!value) power.userActivity(SystemClock.uptimeMillis(), PowerManager.USER_ACTIVITY_EVENT_OTHER, 0);
    }

    private void resize(int width, int height) {
        checkSize(width, height);
        if (displayWidth == width && displayHeight == height) {
            return;
        }
        if (nativeFrames) {
            changeNativeReader(width, height);
            displayWidth = width;
            displayHeight = height;
            System.out.printf("SIZE %d %d%n", width, height);
            return;
        }
        ImageReader next = makeReader(width, height);
        try {
            display.resize(width, height, DPI);
            if (!paused) display.setSurface(next.getSurface());
        } catch (RuntimeException e) {
            next.close();
            throw e;
        }
        ImageReader previous = reader;
        reader = next;
        output = next.getSurface();
        displayWidth = width;
        displayHeight = height;
        retireReader(previous);
        System.out.printf("SIZE %d %d%n", width, height);
    }

    // Only the publisher touches the DRM import cache. A generation is
    // retired after its pump returns, before the next pump can submit.
    private void changeNativeReader(int width, int height) {
        long next = createReader(width, height);
        if (next == 0) throw new IllegalStateException("Cannot create an NDK image reader");
        Surface surface = null;
        try {
            surface = readerSurface(next);
            if (surface == null) throw new IllegalStateException("Cannot obtain reader surface");
            if (display != null) {
                display.resize(width, height, DPI);
                if (!paused) display.setSurface(surface);
            }
        } catch (RuntimeException e) {
            if (surface != null) surface.release();
            deleteReader(next);
            throw e;
        }
        replaceNativeReader(next, surface);
    }

    private void replaceNativeReader(long next, Surface surface) {
        long old = nativeReader;
        Surface previous = output;
        nativeReader = next;
        output = surface;
        if (old != 0) {
            wakeReader(old);
            publisher.post(() -> {
                clearImports(gpu);
                previous.release();
                deleteReader(old);
            });
        }
        if (next != 0) publisher.post(() -> pump(next));
    }

    private void pump(long source) {
        int async = 0, sync = 0, skipped = 0;
        long start = System.nanoTime(), cost = 0;
        while (nativeReader == source && waitReader(source)) {
            if (nativeReader != source) break;
            long before = System.nanoTime();
            int result = postLatest(gpu, source);
            long now = System.nanoTime();
            if (result == 0) continue;
            if (result < 0) {
                if (failures.getAndIncrement() < 8)
                    System.err.printf("NDK frame submission failed (%d)%n", result);
                continue;
            }
            skipped += result >>> 8;
            if ((result & 255) == 2) async++; else sync++;
            cost += now - before;
            ++totalFrames;
            if (now - start >= 1_000_000_000L) {
                int submitted = async + sync;
                System.out.printf(java.util.Locale.ROOT, "FRAMES %d %.3f %d%n",
                        submitted, (now - start) / 1e9, totalFrames);
                System.out.printf(java.util.Locale.ROOT,
                        "NDK-TIMES submitMs=%.3f async=%d sync=%d failures=%d superseded=%d%n",
                        cost / (1e6 * submitted), async, sync, failures.get(), skipped);
                async = sync = skipped = 0;
                cost = 0;
                start = now;
            }
        }
    }

    private void key(int code, boolean down, int meta) {
        if (display == null || code <= 0 || code >= keyTimes.length) {
            return;
        }
        long now = SystemClock.uptimeMillis();
        if (down && keyTimes[code] == 0) {
            keyTimes[code] = now;
            keyRepeats[code] = 0;
        } else if (down) {
            ++keyRepeats[code];
        } else if (keyTimes[code] == 0) {
            return;
        }
        KeyEvent event = new KeyEvent(keyTimes[code], now, down ? KeyEvent.ACTION_DOWN : KeyEvent.ACTION_UP,
                code, down ? keyRepeats[code] : 0, meta, KeyCharacterMap.VIRTUAL_KEYBOARD,
                0, KeyEvent.FLAG_FROM_SYSTEM, InputDevice.SOURCE_KEYBOARD);
        try {
            event.setDisplayId(display.getDisplay().getDisplayId());
            InputManagerGlobal.getInstance().injectInputEvent(event, InputManager.INJECT_INPUT_EVENT_MODE_ASYNC);
        } finally {
            event.recycle();
            if (!down) {
                keyTimes[code] = 0;
            }
        }
    }

    private void pointer(String actionName, int x, int y, int delta) {
        if (x < 0 || y < 0 || x >= displayWidth || y >= displayHeight) {
            return;
        }
        boolean wheel = actionName.equals("scroll");
        int action;
        switch (actionName) {
            case "down": action = MotionEvent.ACTION_DOWN; break;
            case "move": action = MotionEvent.ACTION_MOVE; break;
            case "up": action = MotionEvent.ACTION_UP; break;
            case "cancel": action = MotionEvent.ACTION_CANCEL; break;
            case "scroll": action = MotionEvent.ACTION_SCROLL; break;
            default: return;
        }
        long now = SystemClock.uptimeMillis();
        if (action == MotionEvent.ACTION_DOWN) {
            pointerDownTime = now;
        }
        if (!wheel && pointerDownTime == 0) {
            return;
        }
        MotionEvent.PointerProperties pointer = new MotionEvent.PointerProperties();
        pointer.id = 0;
        pointer.toolType = wheel ? MotionEvent.TOOL_TYPE_MOUSE : MotionEvent.TOOL_TYPE_FINGER;
        MotionEvent.PointerCoords position = new MotionEvent.PointerCoords();
        position.x = x;
        position.y = y;
        position.pressure = action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL ? 0f : 1f;
        if (wheel) {
            position.setAxisValue(MotionEvent.AXIS_VSCROLL, delta / 120f);
        }
        int source = wheel ? InputDevice.SOURCE_MOUSE : InputDevice.SOURCE_TOUCHSCREEN;
        MotionEvent event = MotionEvent.obtain(wheel ? now : pointerDownTime, now, action, 1,
                new MotionEvent.PointerProperties[] {pointer}, new MotionEvent.PointerCoords[] {position},
                0, 0, 1f, 1f, 0, 0, source, 0);
        try {
            event.setDisplayId(display.getDisplay().getDisplayId());
            InputManagerGlobal.getInstance().injectInputEvent(event, InputManager.INJECT_INPUT_EVENT_MODE_ASYNC);
        } finally {
            event.recycle();
        }
        if (action == MotionEvent.ACTION_UP || action == MotionEvent.ACTION_CANCEL) {
            pointerDownTime = 0;
        }
    }

    private void frameAvailable(ImageReader source) {
        if (source != reader) {
            return;
        }
        Image image;
        try {
            image = source.acquireLatestImage();
        } catch (Exception e) {
            if (failures.getAndIncrement() < 8) {
                System.err.println(e);
            }
            return;
        }
        if (image == null) {
            return;
        }
        Image dropped;
        synchronized (mailbox) {
            dropped = queuedImage;
            queuedImage = image;
            queuedSource = source;
            if (dropped == null && !publisher.post(this::publishNext)) {
                dropped = queuedImage;
                queuedImage = null;
                queuedSource = null;
            }
        }
        if (dropped != null) {
            superseded.incrementAndGet();
            dropped.close();
        }
    }

    private void publishNext() {
        Image image;
        ImageReader source;
        synchronized (mailbox) {
            image = queuedImage;
            source = queuedSource;
            queuedImage = null;
            queuedSource = null;
        }
        publishImage(source, image);
    }

    private void publishImage(ImageReader source, Image image) {
        try {
            if (source != reader) {
                return;
            }
            long start = System.nanoTime();
            try (SyncFence fence = image.getFence(); HardwareBuffer buffer = image.getHardwareBuffer()) {
                if (buffer != null && fence.await(Duration.ofMillis(100))) {
                    long ready = System.nanoTime();
                    int result = publish(gpu, buffer);
                    acquireNanos += ready - start;
                    publishNanos += System.nanoTime() - ready;
                    if (result > 0) {
                        frames++;
                        totalFrames++;
                        if (probe && totalFrames <= 16) {
                            System.out.printf("RESOURCE %d %d %d %d%n", result, buffer.getWidth(),
                                    buffer.getHeight(), buffer.getFormat());
                        }
                    } else if (failures.getAndIncrement() < 8) {
                        System.err.printf("GPU resource publish failed (%d)%n", result);
                    }
                } else if (failures.getAndIncrement() < 8) {
                    System.err.println("Missing image or acquire fence timed out");
                }
            }
        } catch (Exception e) {
            if (failures.getAndIncrement() < 8) {
                System.err.println(e);
            }
        } finally {
            image.close();
        }
        long now = System.nanoTime();
        if (now - lastReport >= 1_000_000_000L) {
            System.out.printf("FRAMES %d %.3f %d%n", frames, (now - lastReport) / 1e9, totalFrames);
            System.out.printf(java.util.Locale.ROOT,
                    "FRAME-TIMES acquireMs=%.3f publishMs=%.3f superseded=%d failures=%d%n",
                    acquireNanos / (1e6 * Math.max(1, frames)), publishNanos / (1e6 * Math.max(1, frames)),
                    superseded.getAndSet(0), failures.get());
            frames = 0;
            acquireNanos = publishNanos = 0;
            lastReport = now;
        }
    }

    private void retireReader(ImageReader previous) {
        previous.setOnImageAvailableListener(null, null);
        // The publisher closes every acquired image before releasing its reader.
        publisher.post(() -> {
            previous.close();
            clearImports(gpu);
        });
    }

    private void stop() {
        if (display != null) {
            for (int code = 1; code < keyTimes.length; ++code) {
                if (keyTimes[code] != 0) {
                    key(code, false, 0);
                }
            }
            display.release();
            display = null;
        }
        if (nativeFrames) {
            replaceNativeReader(0, null);
            return;
        }
        ImageReader previous = reader;
        reader = null;
        if (previous != null) {
            retireReader(previous);
        }
    }

    private static void runOn(Handler worker, Runnable action) throws Exception {
        FutureTask<Void> task = new FutureTask<>(action, null);
        if (!worker.post(task)) {
            throw new IllegalStateException("Android window worker is unavailable");
        }
        try {
            task.get();
        } catch (ExecutionException e) {
            throw new IllegalStateException(e.getCause());
        }
    }

    public static void main(String[] args) throws Exception {
        if (args.length == 2 && "params".equals(args[1])) {
            System.load(args[0]);
            for (int param = 1; param <= 8; ++param) {
                System.out.printf("VIRTGPU_PARAM %d %d%n", param, probeVirtioParam(param));
            }
            return;
        }
        if ((args.length != 4 && args.length != 5) || !args[1].matches("probe|[0-9a-f]{32}")) {
            throw new IllegalArgumentException("Expected JNI library path, window token, width and height");
        }
        if (args.length == 5 && !args[4].matches("[A-Za-z][A-Za-z0-9_.]+/[A-Za-z0-9_.$]+")) {
            throw new IllegalArgumentException("Invalid launcher component");
        }
        int width = Integer.parseInt(args[2]);
        int height = Integer.parseInt(args[3]);
        checkSize(width, height);
        System.load(args[0]);
        long gpu = openGpu(args[1]);
        // Android may tag ARM64 pointers in the top byte.
        if (gpu >= -4095 && gpu <= 0) {
            throw new IllegalStateException("Could not open Android VirtIO GPU (" + gpu + ")");
        }

        Looper.prepareMainLooper();
        Context system = ActivityThread.systemMain().getSystemContext();
        Context context = system.createPackageContext("com.android.shell", 0);
        DisplayManager manager = context.getSystemService(DisplayManager.class);
        HandlerThread thread = new HandlerThread("WSA virtual display");
        thread.start();
        Handler worker = new Handler(thread.getLooper());
        HandlerThread publishThread = new HandlerThread("WSA frame publisher");
        publishThread.start();
        Handler publisher = new Handler(publishThread.getLooper());
        WsaDirectDisplay session = new WsaDirectDisplay(worker, publisher,
                context.getSystemService(PowerManager.class), gpu, args[1]);
        try (BufferedReader commands = new BufferedReader(new InputStreamReader(System.in))) {
            runOn(worker, () -> session.start(manager, width, height));
            if (args.length == 5) {
                int id = session.display.getDisplay().getDisplayId();
                // app_process is the shell UID. Use the activity service's shell
                // entry point with an argv vector, without a second adb transport.
                Process launch = null;
                try {
                    launch = new ProcessBuilder("/system/bin/cmd", "activity", "start-activity",
                            "-W", "--display", Integer.toString(id), "-a", "android.intent.action.MAIN",
                            "-c", "android.intent.category.LAUNCHER", "-n", args[4])
                            .redirectErrorStream(true).start();
                } catch (java.io.IOException exception) {
                    System.err.println("Activity command unavailable: " + exception);
                    System.out.printf("LAUNCH-RETRY %d%n", id);
                }
                if (launch != null) {
                    final Process child = launch;
                    // A child that inherits stdout can split a publisher's
                    // FRAMES record with its own "Status: ok" mid-line.
                    // Drain concurrently under the same PrintStream lock.
                    Thread output = new Thread(() -> {
                        try (BufferedReader lines = new BufferedReader(
                                new InputStreamReader(child.getInputStream()))) {
                            for (String line; (line = lines.readLine()) != null;) {
                                synchronized (System.out) { System.out.println(line); }
                            }
                        } catch (java.io.IOException error) {
                            System.err.println("Activity output closed: " + error);
                        }
                    }, "WSA activity output");
                    output.setDaemon(true);
                    output.start();
                    try {
                        child.getOutputStream().close();
                        if (!child.waitFor(12, java.util.concurrent.TimeUnit.SECONDS))
                            throw new IllegalStateException("Application launch timed out");
                        output.join(1000);
                        if (child.exitValue() != 0)
                            throw new IllegalStateException("Application launch failed");
                    } finally {
                        if (child.isAlive()) child.destroyForcibly();
                    }
                }
            }
            for (String command; (command = commands.readLine()) != null;) {
                String[] words = command.split(" ");
                if (command.equals("pause") || command.equals("resume")) {
                    boolean pause = command.equals("pause");
                    runOn(worker, () -> session.pause(pause));
                } else if (words.length == 3 && words[0].equals("size")) {
                    int resizedWidth = Integer.parseInt(words[1]);
                    int resizedHeight = Integer.parseInt(words[2]);
                    runOn(worker, () -> session.resize(resizedWidth, resizedHeight));
                } else if (words.length == 4) {
                    final int x = Integer.parseInt(words[1]);
                    final int y = Integer.parseInt(words[2]);
                    final int delta = Integer.parseInt(words[3]);
                    if ("key".equals(words[0])) {
                        worker.post(() -> session.key(x, y != 0, delta));
                    } else {
                        worker.post(() -> session.pointer(words[0], x, y, delta));
                    }
                }
            }
        } finally {
            runOn(worker, session::stop);
            publishThread.quitSafely();
            publishThread.join();
            thread.quitSafely();
            thread.join();
            closeGpu(gpu);
        }
    }
}
