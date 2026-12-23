// SPDX-License-Identifier: BSD-2-Clause-Patent
using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;
using Microsoft.Win32.SafeHandles;

public static partial class WsaGraphicsProbe
{
    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool DeviceIoControl(SafeFileHandle device, uint code, byte[] input, uint size,
                                               [Out] byte[] output, uint capacity, out uint read, IntPtr overlapped);

    // gfxstream's Windows ring waits and the native Vulkan driver's fence waits
    // can otherwise round up to the default timer interval.
    private sealed class RendererTimerPeriod : IDisposable
    {
        private const uint Milliseconds = 1;

        [DllImport("winmm.dll", ExactSpelling = true)]
        private static extern uint timeBeginPeriod(uint period);

        [DllImport("winmm.dll", ExactSpelling = true)]
        private static extern uint timeEndPeriod(uint period);

        // The renderer runs in a hidden helper. The visible app HWND is
        // owned by WsaDirectWindow, so Windows may throttle this process.
        [StructLayout(LayoutKind.Sequential)]
        private struct PowerPolicy { public uint Version, Control, State; }
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool GetProcessInformation(IntPtr h, int kind, ref PowerPolicy policy, uint size);
        [DllImport("kernel32.dll", SetLastError = true)]
        private static extern bool SetProcessInformation(IntPtr h, int kind, ref PowerPolicy policy, uint size);
        private const int PowerThrottling = 4;
        private const uint IgnoreTimerResolution = 4;
        private static readonly IntPtr Self = new IntPtr(-1);
        private PowerPolicy prior;
        private readonly bool restore;
        private readonly bool active;

        public RendererTimerPeriod()
        {
            uint result = timeBeginPeriod(Milliseconds);
            active = result == 0;
            if (active && Environment.GetEnvironmentVariable("WSA_GUNYAH_DISPLAY_TIMING") == "1") {
                prior.Version = 1;
                if (GetProcessInformation(Self, PowerThrottling, ref prior, 12)) {
                    var render = prior;
                    render.Control |= IgnoreTimerResolution;
                    render.State &= ~IgnoreTimerResolution;
                    restore = SetProcessInformation(Self, PowerThrottling, ref render, 12);
                }
                Console.Error.WriteLine("WSA renderer timer policy applied={0} previous={1}/{2}",
                    restore, prior.Control, prior.State);
            }
            if (active)
                Console.Error.WriteLine("The Vulkan renderer requested 1 ms timer resolution.");
            else
                Console.Error.WriteLine("Could not set the Vulkan renderer timer resolution (status {0}).", result);
        }

        public void Dispose()
        {
            if (restore)
                SetProcessInformation(Self, PowerThrottling, ref prior, 12);
            if (active)
                timeEndPeriod(Milliseconds);
        }
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct FenceData
    {
        public uint Flags;
        public ulong Id;
        public uint Context;
        public byte Ring;
    }

    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate void RendererFenceCallback(IntPtr cookie, IntPtr data);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate void RendererDebugCallback(IntPtr cookie, IntPtr data);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate int CreateFence(ref FenceData fence);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate void ContextResource(uint context, uint resource);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate void SetRingBlobAllocator(AllocateBlob allocate, FreeBlob free);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate int SetBlobStaging(uint context, ulong blob, IntPtr address, ulong bytes);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate int TransferColorBuffer(uint id, uint context, uint level, uint stride,
        uint layerStride, ref TransferBox box, ulong offset, ref PixelIov pixels, uint count);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate int PresentColorBuffer(IntPtr window, uint resource, uint width, uint height);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate void RemovePresentWindow(IntPtr window);

    [StructLayout(LayoutKind.Sequential)]
    private struct TransferBox
    {
        public uint X, Y, Z, Width, Height, Depth;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct PixelIov
    {
        public IntPtr Address;
        public UIntPtr Length;
    }

    private sealed class BlobResource
    {
        public uint Context, Size;
        public ulong BlobId;
        public int Offset = -1;
        public bool Created, Mapped;
    }

    private static bool TransferPixels(SafeFileHandle device, byte[] request, uint token, uint opcode,
                                       Resource image, TransferColorBuffer transfer, ref byte[] scratch)
    {
        const uint Ioctl = 0x226054;
        bool upload = opcode == 0x0105 || opcode == 0x0205;
        uint byteCount = image.Width * image.Height * 4;
        if (scratch == null || scratch.Length < byteCount + 4)
            scratch = new byte[byteCount + 4];
        byte[] header = BitConverter.GetBytes(token);
        uint returned;
        if (upload && (!DeviceIoControl(device, Ioctl, header, 4, scratch, byteCount, out returned, IntPtr.Zero) ||
                       returned != byteCount))
            return false;
        var box = new TransferBox { Width=image.Width, Height=image.Height, Depth=1 };
        if (opcode != 0x0104) {
            int extent = opcode == 0x0105 ? 40 : 44;
            box.X = BitConverter.ToUInt32(request, 32);
            box.Y = BitConverter.ToUInt32(request, 36);
            box.Width = BitConverter.ToUInt32(request, extent);
            box.Height = BitConverter.ToUInt32(request, extent + 4);
        }
        GCHandle pinned = GCHandle.Alloc(scratch, GCHandleType.Pinned);
        try {
            var pixels = new PixelIov {
                Address=IntPtr.Add(pinned.AddrOfPinnedObject(), upload ? 0 : 4),
                Length=new UIntPtr(byteCount)
            };
            if (transfer(image.Handle, 0, 0, image.Width * 4, 0, ref box, 0, ref pixels, 1) != 0)
                return false;
        } finally {
            pinned.Free();
        }
        if (upload)
            return true;
        Buffer.BlockCopy(header, 0, scratch, 0, 4);
        return DeviceIoControl(device, Ioctl, scratch, byteCount + 4, null, 0, out returned, IntPtr.Zero);
    }

    [DllImport("user32.dll")]
    private static extern bool IsWindowVisible(IntPtr window);
    [DllImport("user32.dll")]
    private static extern bool IsIconic(IntPtr window);
    [DllImport("user32.dll")]
    private static extern IntPtr GetAncestor(IntPtr window, uint flags);

    private static bool PublishDirectFrame(byte[] request, uint context, Dictionary<uint,Resource> images,
        Dictionary<uint,WsaDirectFrame> frames, TransferColorBuffer read, PresentColorBuffer present,
        Dictionary<uint,IntPtr> nativeWindows, WsaDisplayPresenter sharedDisplay)
    {
        uint id = BitConverter.ToUInt32(request, 44);
        uint width = BitConverter.ToUInt32(request, 48);
        uint height = BitConverter.ToUInt32(request, 52);
        uint format = BitConverter.ToUInt32(request, 56);
        Resource image;
        if (!images.TryGetValue(id, out image) || width != image.Width || height != image.Height ||
            width == 0 || height == 0 || width > WsaDirectFrame.MaxDimension || height > WsaDirectFrame.MaxDimension ||
            format != 1 || (image.Format != 67 && image.Format != 134))
            return false;

        WsaDirectFrame frame;
        if (!frames.TryGetValue(context, out frame)) {
            string token = Encoding.ASCII.GetString(request, 60, 32);
            foreach (char digit in token)
                if ((digit < '0' || digit > '9') && (digit < 'a' || digit > 'f'))
                    return false;
            try {
                frame = WsaDirectFrame.Open(token);
                frames.Add(context, frame);
            } catch (FileNotFoundException) {
                return false;
            } catch (WaitHandleCannotBeOpenedException) {
                return false;
            } catch (UnauthorizedAccessException) {
                return false;
            } catch (IOException) {
                return false;
            }
        }

        IntPtr window = frame.NativeWindow;
        if (window != IntPtr.Zero) {
            if (present != null) {
                nativeWindows[context] = window;
                if (!IsWindowVisible(window) || IsIconic(GetAncestor(window, 2)))
                    return true; // The Android pause command can lag the HWND.
                if (sharedDisplay != null && sharedDisplay.TryPresent(window, id, width, height)) {
                    frame.NoteNativeFrame();
                    return true;
                }
                if (present(window, id, width, height) != 0) {
                    // A transient resize must not permanently disable Vulkan.
                    if (frame.FailedNativeFrame())
                        Console.Error.WriteLine("Switching to software presentation after three failed posts.");
                    return false;
                }
                frame.NoteNativeFrame();
                return true;
            }
            frame.DeclineNativeWindow();
        }

        bool rgba = image.Format == 67 || image.Format == 134;
        return frame.Publish((int)width, (int)height, rgba, address => {
            var box = new TransferBox { Width=width, Height=height, Depth=1 };
            var pixels = new PixelIov { Address=address, Length=new UIntPtr(width * height * 4) };
            return read(id, 0, 0, width * 4, 0, ref box, 0, ref pixels, 1) == 0;
        });
    }

    public static void ServeGuest(SafeFileHandle device, IntPtr arena, int capacity, string library)
    {
        const uint Enable = 0x226048, Next = 0x22604c, Reply = 0x226050;
        const uint VulkanCapability = 3, Success = 0x1100, Unsupported = 0x1200, Invalid = 0x1205;
        const int HeaderBytes = 32; // The host transaction header followed by the VirtIO control header.
        IntPtr module = LoadLibraryEx(library, IntPtr.Zero, 0x1100);
        if (module == IntPtr.Zero)
            throw new Win32Exception();

        var initialize = (Initialize)Export(module, "stream_renderer_init", typeof(Initialize));
        var shutdown = (Shutdown)Export(module, "stream_renderer_teardown", typeof(Shutdown));
        var capset = (Capset)Export(module, "stream_renderer_get_cap_set", typeof(Capset));
        var fill = (FillCapset)Export(module, "stream_renderer_fill_caps", typeof(FillCapset));
        var createContext = (CreateContext)Export(module, "stream_renderer_context_create", typeof(CreateContext));
        var destroyContext = (Release)Export(module, "stream_renderer_context_destroy", typeof(Release));
        var attachResource = (ContextResource)Export(module, "stream_renderer_ctx_attach_resource", typeof(ContextResource));
        var detachResource = (ContextResource)Export(module, "stream_renderer_ctx_detach_resource", typeof(ContextResource));
        var createBlob = (CreateBlob)Export(module, "stream_renderer_create_blob", typeof(CreateBlob));
        var map = (MapBlob)Export(module, "stream_renderer_resource_map", typeof(MapBlob));
        var unmap = (UnmapBlob)Export(module, "stream_renderer_resource_unmap", typeof(UnmapBlob));
        var release = (Release)Export(module, "stream_renderer_resource_unref", typeof(Release));
        var submit = (Submit)Export(module, "stream_renderer_submit_cmd", typeof(Submit));
        var createFence = (CreateFence)Export(module, "stream_renderer_create_fence", typeof(CreateFence));
        IntPtr allocatorEntry = GetProcAddress(module, "gfxstream_set_ring_blob_allocator");
        var setAllocator = allocatorEntry == IntPtr.Zero ? null :
            (SetRingBlobAllocator)Marshal.GetDelegateForFunctionPointer(allocatorEntry, typeof(SetRingBlobAllocator));
        var setOperations = setAllocator != null ? null :
            (SetLatteOperations)Export(module, "gfxstream_set_latte_operations", typeof(SetLatteOperations));
        var createColorBuffer = setAllocator == null ? null :
            (CreateResource)Export(module, "stream_renderer_resource_create", typeof(CreateResource));
        var stagingEntry = GetProcAddress(module, "gfxstream_set_blob_staging");
        var setBlobStaging = stagingEntry == IntPtr.Zero ? null :
            (SetBlobStaging)Marshal.GetDelegateForFunctionPointer(stagingEntry, typeof(SetBlobStaging));
        var transferRead = setAllocator == null ? null :
            (TransferColorBuffer)Export(module, "stream_renderer_transfer_read_iov", typeof(TransferColorBuffer));
        var transferWrite = setAllocator == null ? null :
            (TransferColorBuffer)Export(module, "stream_renderer_transfer_write_iov", typeof(TransferColorBuffer));
        IntPtr presentEntry = GetProcAddress(module, "gfxstream_present_window_color_buffer");
        IntPtr removeEntry = GetProcAddress(module, "gfxstream_remove_present_window");
        bool nativePresentation = presentEntry != IntPtr.Zero && removeEntry != IntPtr.Zero &&
            Environment.GetEnvironmentVariable("WSA_GUNYAH_NATIVE_PRESENT") == "1";
        var present = nativePresentation
            ? (PresentColorBuffer)Marshal.GetDelegateForFunctionPointer(presentEntry, typeof(PresentColorBuffer)) : null;
        var removeWindow = nativePresentation
            ? (RemovePresentWindow)Marshal.GetDelegateForFunctionPointer(removeEntry, typeof(RemovePresentWindow)) : null;
        IntPtr exportEntry = GetProcAddress(module, "gfxstream_export_display_resource");
        var exportResource = exportEntry == IntPtr.Zero ? null :
            (WsaDisplayPresenter.ExportResource)Marshal.GetDelegateForFunctionPointer(
                exportEntry, typeof(WsaDisplayPresenter.ExportResource));
        var sharedDisplay = WsaDisplayPresenter.TryLoad(exportResource);

        // The renderer's ring allocation callback runs inside create_blob. Its
        // storage is the host view of the PCI BAR at the offset chosen by the guest.
        IntPtr pendingAllocation = IntPtr.Zero;
        uint pendingBytes = 0;
        AllocateBlob allocate = size => size.ToUInt64() == pendingBytes ? pendingAllocation : IntPtr.Zero;
        FreeBlob free = address => {};
        var operations = new LatteOperations {
            Allocate=Marshal.GetFunctionPointerForDelegate(allocate),
            Free=Marshal.GetFunctionPointerForDelegate(free)
        };
        var contexts = new HashSet<uint>();
        var displayContexts = new HashSet<uint>();
        var resources = new Dictionary<uint,BlobResource>();
        var colorBuffers = new Dictionary<uint,Resource>();
        byte[] pixelScratch = null;
        // The display helper uses one VirtIO GPU context per virtual display.
        var directFrames = new Dictionary<uint,WsaDirectFrame>();
        var nativeWindows = new Dictionary<uint,IntPtr>();
        bool stagedColorBuffers = setAllocator != null &&
            Environment.GetEnvironmentVariable("GFXSTREAM_GUNYAH_STAGED_AHB") == "1";
        using (var timerPeriod = stagedColorBuffers ? new RendererTimerPeriod() : null)
        using (var fenceEvent = new AutoResetEvent(false)) {
            long completedFence = 0, nextFence = 0;
            RendererFenceCallback callback = delegate(IntPtr cookie, IntPtr data) {
                // This renderer supports both the original integer callback
                // and the fence structure callback. VMM IDs here start at one.
                long id = data.ToInt64();
                if (id > UInt32.MaxValue)
                    id = Marshal.ReadInt64(data, 8);
                Interlocked.Exchange(ref completedFence, id);
                fenceEvent.Set();
            };
            RendererDebugCallback debug = delegate(IntPtr cookie, IntPtr data) {
                if (data != IntPtr.Zero)
                    Console.Error.WriteLine(Marshal.PtrToStringAnsi(Marshal.ReadIntPtr(data, IntPtr.Size)));
            };
            var parameters = new[] {
                new Parameter(1, 0), new Parameter(2, (1UL << 3) | (1UL << 5) |
                    (nativePresentation ? 1UL << 8 : 0)),
                new Parameter(3, (ulong)Marshal.GetFunctionPointerForDelegate(callback).ToInt64()),
                new Parameter(4, 800), new Parameter(5, 480),
                new Parameter(6, (ulong)Marshal.GetFunctionPointerForDelegate(debug).ToInt64())
            };
            if (setAllocator != null)
                setAllocator(allocate, free);
            else
                setOperations(ref operations);
            bool started = false;
            try {
                if (initialize(parameters, setAllocator != null ? 6UL : 5UL) != 0)
                    throw new InvalidOperationException("gfxstream failed to initialize for the guest.");
                started = true;
                uint capVersion, capBytes, returned;
                capset(VulkanCapability, out capVersion, out capBytes);
                // stream_renderer_get_cap_set leaves max_ver unspecified.
                // The gfxstream Vulkan capset ABI published to VirtIO is v1.
                capVersion = 1;
                if (setAllocator == null ? capBytes != 84 : (capBytes < 84 || capBytes > 384))
                    throw new InvalidOperationException("Unexpected gfxstream Vulkan capability layout.");
                var caps = new byte[capBytes];
                fill(VulkanCapability, capVersion, caps);
                // Modern Ranchu must use the Vulkan encoder directly. This
                // bridge exposes the Vulkan ASG stream, with no legacy
                // renderControl connection for feature negotiation.
                const int NoRenderControlEncoder = 24;
                Buffer.BlockCopy(BitConverter.GetBytes(1U), 0, caps, NoRenderControlEncoder, sizeof(uint));
                uint ringSize = BitConverter.ToUInt32(caps, 4) + BitConverter.ToUInt32(caps, 8);
                if (ringSize == 0 || ringSize > capacity || (ringSize & 4095) != 0)
                    throw new InvalidOperationException("Invalid gfxstream blob size.");
                bool appWindows = nativePresentation &&
                    Environment.GetEnvironmentVariable("WSA_GUNYAH_APP_WINDOWS") == "1";
                uint mode = createColorBuffer == null ? 0U : (appWindows ? 4U : 3U);
                // Older drivers only understand modes 2 (mirror) and 3
                // (mirror plus transfers). Mode 4 skips unused primary output.
                for (;;) {
                    byte[] rendererMode = mode == 0 ? null : BitConverter.GetBytes(mode);
                    uint rendererModeBytes = mode == 0 ? 0U : 4U;
                    if (DeviceIoControl(device, Enable, rendererMode, rendererModeBytes, null, 0, out returned, IntPtr.Zero))
                        break;
                    int error = Marshal.GetLastWin32Error();
                    if (error != 21 || mode <= 2)
                        throw new Win32Exception(error, "Enable VirtIO GPU 3D");
                    --mode;
                }
                Console.Error.WriteLine("VirtIO GPU renderer mode {0}, primary scanout {1}.",
                    mode, mode == 4 ? "on demand" : "enabled");
                byte[] request = new byte[65536 + 8];
                int rejected = 0;
                int traced = 0;
                int tracedStaging = 0;
                int presented = 0;
                bool traceMemory = Environment.GetEnvironmentVariable("GFXSTREAM_GUNYAH_TRACE_MEMORY") == "1";
                bool traceTime = Environment.GetEnvironmentVariable("WSA_GUNYAH_DISPLAY_TIMING") == "1";
                long presentTicks = 0, maxPresentTicks = 0, notifyTicks = 0, fenceTicks = 0;
                int notificationCount = 0, fenceCount = 0, sampleCount = 0;
                for (;;) {
                    if (!DeviceIoControl(device, Next, null, 0, request, (uint)request.Length, out returned, IntPtr.Zero)) {
                        int error = Marshal.GetLastWin32Error();
                        if (error == 21 && !device.IsClosed) {
                            Thread.Sleep(1);
                            continue;
                        }
                        if (error == 303 || error == 1167)
                            break;
                        throw new Win32Exception(error, "Read VirtIO GPU command, Win32 error " + error);
                    }
                    if (returned == 0)
                        break;
                    if (returned < HeaderBytes || returned != 8 + BitConverter.ToUInt32(request, 4))
                        throw new InvalidOperationException("Invalid kernel GPU transaction length.");
                    uint token = BitConverter.ToUInt32(request, 0);
                    uint opcode = BitConverter.ToUInt32(request, 8);
                    uint flags = BitConverter.ToUInt32(request, 12);
                    uint context = BitConverter.ToUInt32(request, 24);
                    uint id = returned >= 36 ? BitConverter.ToUInt32(request, 32) : 0;
                    bool displayContext = displayContexts.Contains(context);
                    uint status = Invalid;
                    byte[] payload = null;
                    BlobResource ring;
                    switch (opcode) {
                        case 0x0108: // GET_CAPSET_INFO
                            if (returned == 40 && id == 0) {
                                payload = new byte[16];
                                Buffer.BlockCopy(BitConverter.GetBytes(VulkanCapability), 0, payload, 0, 4);
                                Buffer.BlockCopy(BitConverter.GetBytes(capVersion), 0, payload, 4, 4);
                                Buffer.BlockCopy(BitConverter.GetBytes(capBytes), 0, payload, 8, 4);
                                status = 0x1102;
                            }
                            break;
                        case 0x0109: // GET_CAPSET
                            // Android's Mesa and Ranchu clients query version 0.
                            if (returned == 40 && id == VulkanCapability &&
                                BitConverter.ToUInt32(request, 36) <= capVersion) {
                                payload = caps;
                                status = 0x1103;
                            }
                            break;
                        case 0x0200: // CTX_CREATE
                            if (returned < 40 || returned > 104 || id > returned - 40 ||
                                context == 0 || contexts.Contains(context) ||
                                displayContext || contexts.Count + displayContexts.Count >= 64)
                                break;
                            uint capability = BitConverter.ToUInt32(request, 36);
                            if (capability == 0) {
                                displayContexts.Add(context);
                                displayContext = true;
                                status = Success;
                            } else if (capability == VulkanCapability) {
                                string name = Encoding.ASCII.GetString(request, 40, (int)id).Replace('\0', '_');
                                if (createContext(context, id, name, capability) == 0) {
                                    contexts.Add(context);
                                    status = Success;
                                }
                            }
                            break;
                        case 0x0201: // CTX_DESTROY
                            if (returned != HeaderBytes)
                                break;
                            if (contexts.Remove(context)) {
                                IntPtr nativeWindow;
                                if (nativeWindows.TryGetValue(context, out nativeWindow)) {
                                    removeWindow(nativeWindow);
                                    nativeWindows.Remove(context);
                                }
                                WsaDirectFrame direct;
                                if (directFrames.TryGetValue(context, out direct)) {
                                    direct.Dispose();
                                    directFrames.Remove(context);
                                }
                                destroyContext(context);
                                status = Success;
                            } else if (displayContexts.Remove(context)) {
                                status = Success;
                            }
                            break;
                        case 0x010c: // RESOURCE_CREATE_BLOB
                            if (returned == 64 && id != 0 && contexts.Contains(context) && !resources.ContainsKey(id) &&
                                !colorBuffers.ContainsKey(id) &&
                                resources.Count < 256 && BitConverter.ToUInt32(request, 36) == 2 &&
                                BitConverter.ToUInt32(request, 40) == 1 && BitConverter.ToUInt32(request, 44) == 0) {
                                ulong blobId = BitConverter.ToUInt64(request, 48);
                                ulong bytes = BitConverter.ToUInt64(request, 56);
                                if (blobId == 0 ? bytes == ringSize :
                                    setBlobStaging != null && bytes != 0 && bytes <= (ulong)capacity) {
                                    resources.Add(id, new BlobResource { Context=context, Size=(uint)bytes, BlobId=blobId });
                                    status = Success;
                                }
                            }
                            break;
                        case 0x0208: // RESOURCE_MAP_BLOB
                            if (returned == 48 && resources.TryGetValue(id, out ring) && !ring.Mapped) {
                                ulong offset = BitConverter.ToUInt64(request, 40);
                                if (offset > (ulong)capacity - ring.Size || (offset & 4095) != 0)
                                    break;
                                if (ring.Offset == -1) {
                                    bool overlap = false;
                                    foreach (var other in resources.Values)
                                        overlap |= other.Offset >= 0 && offset < (ulong)other.Offset + other.Size &&
                                            (ulong)other.Offset < offset + ring.Size;
                                    if (overlap || !contexts.Contains(ring.Context))
                                        break;
                                    IntPtr address = IntPtr.Add(arena, (int)offset);
                                    if (!ring.Created) {
                                        var blob = new Blob { Memory=2, Flags=1, Id=ring.BlobId, Size=ring.Size };
                                        if (ring.BlobId == 0) {
                                            pendingAllocation = address;
                                            pendingBytes = ring.Size;
                                            Marshal.Copy(new byte[ring.Size], 0, address, (int)ring.Size);
                                        }
                                        int result = createBlob(ring.Context, id, ref blob, IntPtr.Zero, 0, IntPtr.Zero);
                                        pendingAllocation = IntPtr.Zero;
                                        pendingBytes = 0;
                                        if (result != 0)
                                            break;
                                        ring.Created = true;
                                    }
                                    if (ring.BlobId != 0) {
                                        if (setBlobStaging(ring.Context, ring.BlobId, address, ring.Size) != 0)
                                            break;
                                        if (tracedStaging++ < 16)
                                            Console.Error.WriteLine("Vulkan blob {0} mapped to guest BAR: {1} bytes, context {2}.",
                                                                    ring.BlobId, ring.Size, ring.Context);
                                    }
                                    ring.Offset = (int)offset;
                                }
                                IntPtr host;
                                ulong size;
                                if ((ulong)ring.Offset == offset && map(id, out host, out size) == 0 &&
                                    size == ring.Size && (ring.BlobId != 0 || host == IntPtr.Add(arena, ring.Offset))) {
                                    ring.Mapped = true;
                                    payload = new byte[8];
                                    payload[0] = 1; // Cached.
                                    status = 0x1106;
                                }
                            }
                            break;
                        case 0x0209: // RESOURCE_UNMAP_BLOB
                        case 0x0102: // RESOURCE_UNREF
                            if (opcode == 0x0102 && returned == 40 && colorBuffers.Remove(id)) {
                                if (sharedDisplay != null) sharedDisplay.Remove(id);
                                release(id);
                                status = Success;
                                break;
                            }
                            if (returned == 40 && resources.TryGetValue(id, out ring)) {
                                if (ring.Mapped && unmap(id) != 0)
                                    break;
                                if (ring.Offset >= 0 && ring.BlobId != 0) {
                                    setBlobStaging(ring.Context, ring.BlobId, IntPtr.Zero, 0);
                                    ring.Offset = -1;
                                }
                                ring.Mapped = false;
                                if (opcode == 0x0102) {
                                    if (ring.Created)
                                        release(id);
                                    resources.Remove(id);
                                }
                                status = Success;
                            }
                            break;
                        case 0x0204: // RESOURCE_CREATE_3D, after the driver creates the guest-backed resource.
                            if (createColorBuffer != null && returned == 80 && id != 0 &&
                                !resources.ContainsKey(id) && !colorBuffers.ContainsKey(id)) {
                                // The separate host image can use optimal Vulkan tiling.
                                var image = new Resource {
                                    Handle = id, Target = 2, Bind = 2, Depth = 1, Layers = 1,
                                    Format = BitConverter.ToUInt32(request, 40),
                                    Width = BitConverter.ToUInt32(request, 48),
                                    Height = BitConverter.ToUInt32(request, 52)
                                };
                                if (image.Width > 0 && image.Height > 0 &&
                                    image.Width <= WsaDirectFrame.MaxDimension &&
                                    image.Height <= WsaDirectFrame.MaxDimension &&
                                    createColorBuffer(ref image, IntPtr.Zero, 0) == 0) {
                                    colorBuffers.Add(id, image);
                                    status = Success;
                                }
                            }
                            break;
                        case 0x0104: // RESOURCE_FLUSH
                        case 0x0105: // TRANSFER_TO_HOST_2D
                        case 0x0205: // TRANSFER_TO_HOST_3D
                        case 0x0206: // TRANSFER_FROM_HOST_3D
                            int expectedBytes = opcode == 0x0104 ? 56 : (opcode == 0x0105 ? 64 : 80);
                            if (returned == expectedBytes) {
                                int resourceAt = opcode == 0x0104 ? 48 : (opcode == 0x0105 ? 56 : 64);
                                Resource transferImage;
                                if (colorBuffers.TryGetValue(BitConverter.ToUInt32(request, resourceAt), out transferImage)) {
                                    var transfer = opcode == 0x0205 || opcode == 0x0105 ? transferWrite : transferRead;
                                    status = TransferPixels(device, request, token, opcode, transferImage, transfer,
                                                            ref pixelScratch) ? Success : Unsupported;
                                    displayContext = true;
                                }
                            }
                            break;
                        case 0x0202: // CTX_ATTACH_RESOURCE
                        case 0x0203: // CTX_DETACH_RESOURCE
                            if (returned == 40 && contexts.Contains(context) &&
                                resources.TryGetValue(id, out ring) && ring.Offset >= 0 && ring.Context == context) {
                                (opcode == 0x0202 ? attachResource : detachResource)(context, id);
                                status = Success;
                            }
                            break;
                        case 0x0207: // SUBMIT_3D
                            if (returned == 92 && id == 52 && BitConverter.ToUInt32(request, 40) == 0x57534146 &&
                                transferRead != null && contexts.Contains(context)) {
                                // This display command terminates here. The kernel replies with
                                // the submitted fence once gfxstream has supplied the pixels.
                                displayContext = true;
                                long startPost = traceTime ? Stopwatch.GetTimestamp() : 0;
                                if (PublishDirectFrame(request, context, colorBuffers, directFrames, transferRead,
                                                       present, nativeWindows, sharedDisplay)) {
                                    status = Success;
                                    if (traceTime) {
                                        long elapsed = Stopwatch.GetTimestamp() - startPost;
                                        presentTicks += elapsed;
                                        maxPresentTicks = Math.Max(maxPresentTicks, elapsed);
                                        if (++sampleCount == 128) {
                                            double ms = 1000.0 / Stopwatch.Frequency;
                                            Console.Error.WriteLine("WSA timing n=128 presentMs={0:F3} maxMs={1:F3} asgN={2} asgMs={3:F3} fenceN={4} fenceMs={5:F3}",
                                                presentTicks * ms / sampleCount, maxPresentTicks * ms,
                                                notificationCount, notifyTicks * ms / Math.Max(1, notificationCount),
                                                fenceCount, fenceTicks * ms / Math.Max(1, fenceCount));
                                            presentTicks = maxPresentTicks = notifyTicks = fenceTicks = 0;
                                            sampleCount = notificationCount = fenceCount = 0;
                                        }
                                    }
                                    if (traceMemory && ++presented % 64 == 0) {
                                        using (var host = System.Diagnostics.Process.GetCurrentProcess()) {
                                            Console.Error.WriteLine("GPU frames={0} private={1} managed={2} colors={3} blobs={4} windows={5}",
                                                presented, host.PrivateMemorySize64, GC.GetTotalMemory(false),
                                                colorBuffers.Count, resources.Count, directFrames.Count);
                                        }
                                    }
                                }
                                break;
                            }
                            if (returned == 48 && id == 8 && contexts.Contains(context)) {
                                int operation = BitConverter.ToInt32(request, 40);
                                uint resource = BitConverter.ToUInt32(request, 44);
                                if ((operation == 0x1001 || operation == 0x1002) &&
                                    resources.TryGetValue(resource, out ring) && ring.Mapped && ring.Context == context &&
                                    ring.BlobId == 0) {
                                    long startNotify = traceTime ? Stopwatch.GetTimestamp() : 0;
                                    status = SubmitAddressSpaceCommand(submit, context, operation, resource) == 0
                                        ? Success : Unsupported;
                                    if (traceTime) {
                                        notifyTicks += Stopwatch.GetTimestamp() - startNotify;
                                        ++notificationCount;
                                    }
                                }
                            }
                            if (setBlobStaging != null && returned >= 44 && returned == 40 + id &&
                                contexts.Contains(context)) {
                                uint operation = BitConverter.ToUInt32(request, 40);
                                if (((operation == 0xa000 || operation == 0xa001) && id == 20) ||
                                    ((operation == 0xa002 || operation == 0xf002) && id == 12)) {
                                    GCHandle pinned = GCHandle.Alloc(request, GCHandleType.Pinned);
                                    try {
                                        var command = new Command { Context=context, Size=id,
                                            Data=IntPtr.Add(pinned.AddrOfPinnedObject(), 40) };
                                        status = submit(ref command) == 0 ? Success : Unsupported;
                                    } finally {
                                        pinned.Free();
                                    }
                                }
                            }
                            break;
                    }
                    if (status < 0x1200 && (flags & 1) != 0 && !displayContext && opcode != 0x0204) {
                        long startFence = traceTime ? Stopwatch.GetTimestamp() : 0;
                        var fence = new FenceData { Flags=(flags & 3), Id=(ulong)++nextFence, Context=context, Ring=request[28] };
                        if (createFence(ref fence) != 0 || !fenceEvent.WaitOne(1000) ||
                            Interlocked.Read(ref completedFence) != nextFence) {
                            status = Unsupported;
                            payload = null;
                        }
                        if (traceTime) {
                            fenceTicks += Stopwatch.GetTimestamp() - startFence;
                            ++fenceCount;
                        }
                    }
                    if (status >= 0x1200 && rejected++ < 24) {
                        Console.Error.WriteLine("VirtIO GPU command 0x{0:x} ({1} bytes), context {2}, argument {3}, returned 0x{4:x}.",
                                                opcode, returned - 8, context, id, status);
                        if (opcode == 0x010c && returned >= 64)
                            Console.Error.WriteLine("VirtIO GPU blob memory={0}, flags=0x{1:x}, entries={2}, blob={3}, bytes={4}.",
                                BitConverter.ToUInt32(request, 36), BitConverter.ToUInt32(request, 40),
                                BitConverter.ToUInt32(request, 44), BitConverter.ToUInt64(request, 48),
                                BitConverter.ToUInt64(request, 56));
                    } else if (status < 0x1200 && traced++ < 24) {
                        Console.Error.WriteLine("VirtIO GPU command 0x{0:x} completed, context {1}, flags 0x{2:x}.",
                                                opcode, context, flags);
                    }
                    byte[] response = new byte[8 + (payload == null ? 0 : payload.Length)];
                    Buffer.BlockCopy(BitConverter.GetBytes(token), 0, response, 0, 4);
                    Buffer.BlockCopy(BitConverter.GetBytes(status), 0, response, 4, 4);
                    if (payload != null)
                        Buffer.BlockCopy(payload, 0, response, 8, payload.Length);
                    if (!DeviceIoControl(device, Reply, response, (uint)response.Length, null, 0, out returned, IntPtr.Zero))
                        throw new Win32Exception(Marshal.GetLastWin32Error(), "Reply to VirtIO GPU command");
                }
            } finally {
                foreach (var pair in resources)
                    if (pair.Value.Created) {
                        if (pair.Value.Offset >= 0 && pair.Value.BlobId != 0)
                            setBlobStaging(pair.Value.Context, pair.Value.BlobId, IntPtr.Zero, 0);
                        release(pair.Key);
                    }
                foreach (WsaDirectFrame frame in directFrames.Values)
                    frame.Dispose();
                foreach (IntPtr nativeWindow in nativeWindows.Values)
                    removeWindow(nativeWindow);
                if (sharedDisplay != null)
                    sharedDisplay.Dispose();
                foreach (uint context in contexts)
                    destroyContext(context);
                foreach (uint id in colorBuffers.Keys)
                    release(id);
                if (started)
                    shutdown();
                if (setAllocator != null) {
                    setAllocator(null, null);
                } else {
                    operations = new LatteOperations();
                    setOperations(ref operations);
                }
                GC.KeepAlive(callback);
                GC.KeepAlive(debug);
                GC.KeepAlive(allocate);
                GC.KeepAlive(free);
            }
        }
    }
}
