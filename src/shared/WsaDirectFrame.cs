// SPDX-License-Identifier: BSD-2-Clause-Patent
using System;
using System.IO;
using System.IO.MemoryMappedFiles;
using System.Threading;

internal sealed class WsaDirectFrame : IDisposable
{
    internal const int MaxDimension = 4096;
    private const int HeaderSize = 64;
    private const int SlotCount = 3;
    private const int SlotMetadataSize = 32;
    private const int FrameBytes = MaxDimension * MaxDimension * 4;
    private const int DataOffset = HeaderSize + SlotCount * SlotMetadataSize;
    private const long PixelCapacity = (long)SlotCount * FrameBytes;
    private const int Signature = 0x57444633;
    private const string Prefix = @"Local\WsaDirect-";
    private const int Free = 0;
    private const int Writing = 1;
    private const int Published = 2;
    private const int Reading = 3;
    private readonly MemoryMappedFile file;
    private readonly MemoryMappedViewAccessor view;
    private readonly Mutex mutex;
    private readonly bool viewer;
    private readonly string pixelName;
    private MemoryMappedFile pixels;
    private MemoryMappedViewAccessor pixelView;
    private int presentFailures;

    private WsaDirectFrame(MemoryMappedFile file, Mutex mutex, bool viewer, string name)
    {
        this.file = file;
        this.mutex = mutex;
        this.viewer = viewer;
        pixelName = name + "-Pixels";
        view = file.CreateViewAccessor(0, DataOffset, MemoryMappedFileAccess.ReadWrite);
        if (viewer)
            view.Write(0, Signature);
    }

    internal static WsaDirectFrame Create(string token)
    {
        return Acquire(token, true);
    }

    internal static WsaDirectFrame Open(string token)
    {
        return Acquire(token, false);
    }

    private static WsaDirectFrame Acquire(string token, bool viewer)
    {
        string name = Prefix + token;
        var file = viewer
            ? MemoryMappedFile.CreateNew(name, DataOffset, MemoryMappedFileAccess.ReadWrite)
            : MemoryMappedFile.OpenExisting(name, MemoryMappedFileRights.ReadWrite);
        Mutex mutex = null;
        try {
            mutex = viewer ? new Mutex(false, name + "-Frames") : Mutex.OpenExisting(name + "-Frames");
            return new WsaDirectFrame(file, mutex, viewer, name);
        } catch {
            if (mutex != null)
                mutex.Dispose();
            file.Dispose();
            throw;
        }
    }

    private bool TryEnter()
    {
        try {
            return mutex.WaitOne(0);
        } catch (AbandonedMutexException) {
            return true;
        }
    }

    private void Enter()
    {
        try {
            mutex.WaitOne();
        } catch (AbandonedMutexException) {
        }
    }

    private static long SlotOffset(int slot)
    {
        return HeaderSize + (long)slot * SlotMetadataSize;
    }

    private static long SlotDataOffset(int slot)
    {
        return (long)slot * FrameBytes;
    }

    // The Vulkan route shares only the HWND and counters. The viewer owns
    // the pixel section so the elevated renderer can open it on fallback.
    internal void EnableSoftwareFrames()
    {
        if (!viewer)
            throw new InvalidOperationException();
        if (pixelView != null)
            return;
        MapPixels(MemoryMappedFile.CreateNew(pixelName, PixelCapacity, MemoryMappedFileAccess.ReadWrite));
        Enter();
        try {
            view.Write(32, 0L);
            view.Write(48, 1);
        } finally { mutex.ReleaseMutex(); }
    }

    private void MapPixels(MemoryMappedFile section)
    {
        try {
            pixelView = section.CreateViewAccessor(0, PixelCapacity, MemoryMappedFileAccess.ReadWrite);
            pixels = section;
        } catch {
            section.Dispose();
            throw;
        }
    }

    private int FindWritableSlot()
    {
        int oldest = -1;
        long oldestFrame = long.MaxValue;
        for (int slot = 0; slot < SlotCount; ++slot) {
            long metadata = SlotOffset(slot);
            int state = view.ReadInt32(metadata);
            if (state == Free)
                return slot;
            if (state == Published) {
                long frame = view.ReadInt64(metadata + 8);
                if (frame < oldestFrame) {
                    oldest = slot;
                    oldestFrame = frame;
                }
            }
        }
        return oldest;
    }

    internal bool IsAvailable
    {
        get { return view.ReadInt32(0) == Signature; }
    }

    internal IntPtr NativeWindow
    {
        get { return IsAvailable ? new IntPtr(view.ReadInt64(32)) : IntPtr.Zero; }
        set { view.Write(32, value.ToInt64()); }
    }

    internal void NoteNativeFrame()
    {
        if (!IsAvailable)
            return;
        presentFailures = 0;
        Enter();
        try { view.Write(40, view.ReadInt64(40) + 1); }
        finally { mutex.ReleaseMutex(); }
    }

    internal long ReadNativeFrame()
    {
        if (!TryEnter())
            return 0;
        try { return view.ReadInt64(40); }
        finally { mutex.ReleaseMutex(); }
    }

    internal bool FailedNativeFrame()
    {
        if (++presentFailures < 3)
            return false;
        DeclineNativeWindow();
        return true;
    }

    internal void DeclineNativeWindow()
    {
        Enter();
        try {
            view.Write(32, 0L);
            view.Write(40, -1L);
        }
        finally { mutex.ReleaseMutex(); }
    }

    internal bool Publish(int width, int height, bool rgba, Func<IntPtr, bool> read)
    {
        if (width <= 0 || width > MaxDimension || height <= 0 || height > MaxDimension)
            return false;
        if (!IsAvailable || !TryEnter())
            return IsAvailable;

        int slot;
        try {
            if (!IsAvailable)
                return false;
            if (view.ReadInt32(48) == 0)
                return true; // HWND creation or teardown in progress.
            if (pixelView == null) {
                try {
                    MapPixels(MemoryMappedFile.OpenExisting(pixelName, MemoryMappedFileRights.ReadWrite));
                } catch (IOException) {
                    return false;
                } catch (UnauthorizedAccessException) {
                    return false;
                }
            }
            slot = FindWritableSlot();
            if (slot < 0)
                return true;
            view.Write(SlotOffset(slot), Writing);
        } finally {
            mutex.ReleaseMutex();
        }

        bool complete = false;
        try {
            complete = read(IntPtr.Add(pixelView.SafeMemoryMappedViewHandle.DangerousGetHandle(),
                                       (int)SlotDataOffset(slot)));
            return complete;
        } finally {
            Enter();
            try {
                long metadata = SlotOffset(slot);
                if (complete && IsAvailable) {
                    long frame = view.ReadInt64(8) + 1;
                    view.Write(8, frame);
                    view.Write(metadata + 8, frame);
                    view.Write(metadata + 16, width);
                    view.Write(metadata + 20, height);
                    view.Write(metadata + 24, rgba ? 1 : 0);
                    view.Write(metadata, Published);
                } else {
                    view.Write(metadata, Free);
                }
            } finally {
                mutex.ReleaseMutex();
            }
        }
    }

    internal bool Read(ref long seen, Func<IntPtr,int,int,bool> present)
    {
        if (!TryEnter())
            return false;

        int selected = -1;
        long frame = seen;
        int width = 0;
        int height = 0;
        try {
            if (!IsAvailable)
                return false;
            for (int slot = 0; slot < SlotCount; ++slot) {
                long metadata = SlotOffset(slot);
                if (view.ReadInt32(metadata) != Published)
                    continue;
                long candidate = view.ReadInt64(metadata + 8);
                if (candidate <= seen) {
                    view.Write(metadata, Free);
                } else if (candidate > frame) {
                    selected = slot;
                    frame = candidate;
                }
            }
            if (selected < 0)
                return false;
            long selectedMetadata = SlotOffset(selected);
            width = view.ReadInt32(selectedMetadata + 16);
            height = view.ReadInt32(selectedMetadata + 20);
            if (width < 1 || width > MaxDimension || height < 1 || height > MaxDimension)
                throw new InvalidDataException("Unexpected dimensions for a shared Vulkan frame.");
            view.Write(selectedMetadata, Reading);
        } finally {
            mutex.ReleaseMutex();
        }

        bool presented = false;
        try {
            presented = present(IntPtr.Add(pixelView.SafeMemoryMappedViewHandle.DangerousGetHandle(),
                                            (int)SlotDataOffset(selected)), width, height);
            if (presented)
                seen = frame;
            return presented;
        } finally {
            Enter();
            try { view.Write(SlotOffset(selected), presented ? Free : Published); }
            finally { mutex.ReleaseMutex(); }
        }
    }

    public void Dispose()
    {
        if (viewer)
            view.Write(0, 0);
        if (pixelView != null)
            pixelView.Dispose();
        if (pixels != null)
            pixels.Dispose();
        view.Dispose();
        mutex.Dispose();
        file.Dispose();
    }
}
