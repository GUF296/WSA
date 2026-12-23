// SPDX-License-Identifier: BSD-2-Clause-Patent
using System;
using System.ComponentModel;
using System.Diagnostics;
using System.Runtime.InteropServices;
using System.Threading;

public static partial class WsaGraphicsProbe
{
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    private static extern IntPtr LoadLibraryEx(string path, IntPtr file, uint flags);

    [DllImport("kernel32.dll", CharSet = CharSet.Ansi, ExactSpelling = true)]
    private static extern IntPtr GetProcAddress(IntPtr module, string name);
    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    private static extern IntPtr CreateFileMapping(IntPtr file, IntPtr attributes, uint protection,
                                                   uint sizeHigh, uint sizeLow, string name);
    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern IntPtr MapViewOfFile(IntPtr mapping, uint access, uint offsetHigh,
                                              uint offsetLow, UIntPtr bytes);
    [DllImport("kernel32.dll")]
    private static extern bool UnmapViewOfFile(IntPtr address);
    [DllImport("kernel32.dll")]
    private static extern bool CloseHandle(IntPtr handle);
    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool FreeLibrary(IntPtr module);

    [StructLayout(LayoutKind.Sequential)]
    private struct Parameter
    {
        internal ulong Key;
        internal ulong Value;

        internal Parameter(ulong key, ulong value)
        {
            Key = key;
            Value = value;
        }
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct Resource
    {
        public uint Handle, Target, Format, Bind, Width, Height, Depth, Layers, LastLevel, Samples, Flags;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct Blob
    {
        public uint Memory, Flags;
        public ulong Id, Size;
    }

    [StructLayout(LayoutKind.Sequential)]
    private struct Command
    {
        public uint Context, Size;
        public IntPtr Data;
        public uint FenceCount;
        public IntPtr Fences;
    }

    // The original Windows renderer receives its blob allocator from the VMM.
    [StructLayout(LayoutKind.Sequential)]
    private struct LatteOperations
    {
        public IntPtr Allocate, Free, Reserved;
    }

    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate int Initialize([In] Parameter[] parameters, ulong count);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate void Shutdown();
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate void Capset(uint id, out uint version, out uint size);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate void FillCapset(uint id, uint version, [Out] byte[] data);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate int CreateContext(uint id, uint nameLength, [MarshalAs(UnmanagedType.LPStr)] string name,
                                       uint contextInit);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate int CreateResource(ref Resource resource, IntPtr backing, uint backingCount);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate void Release(uint id);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate int CreateBlob(uint context, uint handle, ref Blob blob, IntPtr backing,
                                    uint backingCount, IntPtr externalHandle);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate int MapBlob(uint handle, out IntPtr address, out ulong size);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate int UnmapBlob(uint handle);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate int Submit(ref Command command);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate IntPtr AllocateBlob(UIntPtr bytes);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate void FreeBlob(IntPtr address);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate void SetLatteOperations(ref LatteOperations operations);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate void SetRingBlobAllocator(AllocateBlob allocate, FreeBlob free);

    private static SetRingBlobAllocator ResolveBlobAllocator(IntPtr module, out SetLatteOperations legacy)
    {
        IntPtr entry = GetProcAddress(module, "gfxstream_set_ring_blob_allocator");
        legacy = entry == IntPtr.Zero
            ? (SetLatteOperations)Export(module, "gfxstream_set_latte_operations", typeof(SetLatteOperations))
            : null;
        return entry == IntPtr.Zero ? null :
            (SetRingBlobAllocator)Marshal.GetDelegateForFunctionPointer(entry, typeof(SetRingBlobAllocator));
    }

    // A non-context fence callback is required during renderer initialization.
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate void Fence(IntPtr cookie, uint sequence);

    private static Delegate Export(IntPtr module, string name, Type type)
    {
        IntPtr address = GetProcAddress(module, name);
        if (address == IntPtr.Zero)
            throw new EntryPointNotFoundException(name);
        return Marshal.GetDelegateForFunctionPointer(address, type);
    }

    private static int SubmitAddressSpaceCommand(Submit submit, uint context, int opcode, uint resource)
    {
        IntPtr data = Marshal.AllocHGlobal(8);
        try {
            Marshal.WriteInt32(data, opcode);
            Marshal.WriteInt32(data, 4, (int)resource);
            var command = new Command { Context=context, Size=8, Data=data };
            return submit(ref command);
        } finally {
            Marshal.FreeHGlobal(data);
        }
    }

    private static uint ProbeVulkanRing(Submit submit, uint context, uint resource, IntPtr ring)
    {
        // gfxstream ASG v1 uses three pages of ring metadata followed by the transfer buffer.
        const int Page = 4096, WritePosition = 8, ReadPosition = 64, RingData = 128, Error = 2204;
        const int FromHost = 2 * Page, Buffer = 3 * Page;
        const int EnumerateInstanceVersion = 20137, NotifyAvailable = 0x1002;
        // First packet carries the connection flags, then opcode, byte count, sequence and output field.
        Marshal.WriteInt32(ring, Buffer, 0);
        Marshal.WriteInt32(ring, Buffer + 4, EnumerateInstanceVersion);
        Marshal.WriteInt32(ring, Buffer + 8, 16);
        Marshal.WriteInt32(ring, Buffer + 12, 1);
        Marshal.WriteInt32(ring, Buffer + 16, 0);
        Marshal.WriteInt32(ring, RingData, 0);
        Marshal.WriteInt32(ring, RingData + 4, 20);
        Thread.MemoryBarrier();
        Marshal.WriteInt32(ring, WritePosition, 8);
        if (SubmitAddressSpaceCommand(submit, context, NotifyAvailable, resource) != 0)
            throw new InvalidOperationException("Gfxstream rejected the address-space notification.");

        var wait = Stopwatch.StartNew();
        while (Marshal.ReadInt32(ring, FromHost + WritePosition) < 8) {
            if (Marshal.ReadInt32(ring, Error) != 0 || wait.ElapsedMilliseconds >= 3000)
                throw new InvalidOperationException("The gfxstream ring did not return a Vulkan response.");
            Thread.Sleep(10);
        }
        Thread.MemoryBarrier();
        uint version = unchecked((uint)Marshal.ReadInt32(ring, Buffer));
        int result = Marshal.ReadInt32(ring, Buffer + 4);
        Thread.MemoryBarrier();
        Marshal.WriteInt32(ring, FromHost + ReadPosition, 8);
        if (result != 0 || version < (1U << 22))
            throw new InvalidOperationException("The gfxstream Vulkan version query returned invalid data.");
        return version;
    }

    private static IntPtr OpenRenderer(string library)
    {
        const uint SearchDllDirectory = 0x100;
        const uint SearchDefaultDirectories = 0x1000;
        IntPtr module = LoadLibraryEx(System.IO.Path.GetFullPath(library), IntPtr.Zero,
                                     SearchDllDirectory | SearchDefaultDirectories);
        if (module == IntPtr.Zero)
            throw new Win32Exception();
        return module;
    }

    public static string Run(string library)
    {
        IntPtr module = OpenRenderer(library);
        try {
            return ProbeRenderer(module);
        } finally {
            FreeLibrary(module);
        }
    }

    private static string ProbeRenderer(IntPtr module)
    {
        var initialize = (Initialize)Export(module, "stream_renderer_init", typeof(Initialize));
        var shutdown = (Shutdown)Export(module, "stream_renderer_teardown", typeof(Shutdown));
        var capset = (Capset)Export(module, "stream_renderer_get_cap_set", typeof(Capset));
        var fillCapset = (FillCapset)Export(module, "stream_renderer_fill_caps", typeof(FillCapset));
        var createContext = (CreateContext)Export(module, "stream_renderer_context_create", typeof(CreateContext));
        var destroyContext = (Release)Export(module, "stream_renderer_context_destroy", typeof(Release));
        var createResource = (CreateResource)Export(module, "stream_renderer_resource_create", typeof(CreateResource));
        var releaseResource = (Release)Export(module, "stream_renderer_resource_unref", typeof(Release));
        var createBlob = (CreateBlob)Export(module, "stream_renderer_create_blob", typeof(CreateBlob));
        var mapBlob = (MapBlob)Export(module, "stream_renderer_resource_map", typeof(MapBlob));
        var unmapBlob = (UnmapBlob)Export(module, "stream_renderer_resource_unmap", typeof(UnmapBlob));
        var submit = (Submit)Export(module, "stream_renderer_submit_cmd", typeof(Submit));
        Fence fence = delegate(IntPtr cookie, uint sequence) {};
        SetLatteOperations setOperations;
        var setAllocator = ResolveBlobAllocator(module, out setOperations);
        const uint PageReadWrite = 4, FileMapWrite = 2, FileMapRead = 4;
        const uint MaxBlobBytes = 4 * 1024 * 1024;
        IntPtr section = IntPtr.Zero;
        IntPtr sectionView = IntPtr.Zero;
        AllocateBlob allocate = delegate(UIntPtr size) {
            ulong count = size.ToUInt64();
            if (section != IntPtr.Zero || count == 0 || count > MaxBlobBytes)
                return IntPtr.Zero;
            section = CreateFileMapping(new IntPtr(-1), IntPtr.Zero, PageReadWrite, 0, (uint)count, null);
            if (section == IntPtr.Zero)
                return IntPtr.Zero;
            sectionView = MapViewOfFile(section, FileMapRead | FileMapWrite, 0, 0, size);
            if (sectionView == IntPtr.Zero) {
                CloseHandle(section);
                section = IntPtr.Zero;
            }
            return sectionView;
        };
        FreeBlob free = delegate(IntPtr address) {
            if (address != IntPtr.Zero && address == sectionView) {
                UnmapViewOfFile(address);
                CloseHandle(section);
                sectionView = section = IntPtr.Zero;
            }
        };
        var operations = new LatteOperations {
            Allocate=Marshal.GetFunctionPointerForDelegate(allocate),
            Free=Marshal.GetFunctionPointerForDelegate(free)
        };
        if (setAllocator != null)
            setAllocator(allocate, free);
        else
            setOperations(ref operations);

        const ulong SurfacelessVulkan = (1UL << 3) | (1UL << 5);
        const uint GfxstreamVulkanCapset = 3;
        var parameters = new[] {
            new Parameter(1, 0), new Parameter(2, SurfacelessVulkan),
            new Parameter(3, (ulong)Marshal.GetFunctionPointerForDelegate(fence).ToInt64()),
            new Parameter(4, 64), new Parameter(5, 64)
        };
        bool initialized = false;
        try {
            int result = initialize(parameters, (ulong)parameters.Length);
            if (result != 0)
                throw new InvalidOperationException("gfxstream initialization returned " + result);
            initialized = true;
            uint version, bytes;
            capset(GfxstreamVulkanCapset, out version, out bytes);
            if (bytes < 12 || bytes > 4096)
                throw new InvalidOperationException("Unexpected gfxstream Vulkan capset size.");
            byte[] capabilities = new byte[bytes];
            fillCapset(GfxstreamVulkanCapset, version, capabilities);
            // The Vulkan capset starts with the protocol version and the two ASG sizes.
            uint protocol = BitConverter.ToUInt32(capabilities, 0);
            uint ringBytes = BitConverter.ToUInt32(capabilities, 4);
            uint bufferBytes = BitConverter.ToUInt32(capabilities, 8);
            ulong blobBytes = (ulong)ringBytes + bufferBytes;
            if (protocol != 1 || ringBytes != 12288 || bufferBytes < 20 || blobBytes > MaxBlobBytes)
                throw new InvalidOperationException("Invalid gfxstream address-space ring parameters.");
            Console.WriteLine("gfxstream Vulkan protocol {0}, ring {1} bytes, buffer {2} bytes.",
                              protocol, ringBytes, bufferBytes);

            const string ContextName = "GunyahWsaProbe";
            const uint ContextId = 1;
            if (createContext(ContextId, (uint)ContextName.Length, ContextName, GfxstreamVulkanCapset) != 0)
                throw new InvalidOperationException("Could not create a host gfxstream Vulkan context.");
            const uint RingHandle = 2, Host3D = 2, Mappable = 1;
            bool ringCreated = false;
            uint vulkanVersion;
            try {
                const uint Texture2D = 2, GlRgba8 = 0x8058, VirglRgba8 = 67, RenderTarget = 2;
                var resource = new Resource {
                    Handle=1, Target=Texture2D, Format=setAllocator == null ? GlRgba8 : VirglRgba8, Bind=RenderTarget,
                    Width=64, Height=64, Depth=1, Layers=1
                };
                if (createResource(ref resource, IntPtr.Zero, 0) != 0)
                    throw new InvalidOperationException("Could not allocate a gfxstream render target.");
                releaseResource(resource.Handle);

                var blob = new Blob { Memory=Host3D, Flags=Mappable, Size=blobBytes };
                if (createBlob(ContextId, RingHandle, ref blob, IntPtr.Zero, 0, IntPtr.Zero) != 0)
                    throw new InvalidOperationException("Could not create a gfxstream ring blob.");
                ringCreated = section != IntPtr.Zero;
                if (!ringCreated)
                    throw new InvalidOperationException("The gfxstream ring blob has no Windows section.");
                IntPtr address;
                ulong mappedSize;
                if (mapBlob(RingHandle, out address, out mappedSize) != 0)
                    throw new InvalidOperationException("Could not map the gfxstream ring blob.");
                try {
                    if (address != sectionView || mappedSize != blob.Size)
                        throw new InvalidOperationException("Gfxstream returned an invalid ring mapping.");
                    IntPtr secondView = MapViewOfFile(section, FileMapRead, 0, 0, new UIntPtr(blob.Size));
                    if (secondView == IntPtr.Zero)
                        throw new Win32Exception();
                    try {
                        const int Marker = 0x13579ace;
                        Marshal.WriteInt32(address, Marker);
                        if (Marshal.ReadInt32(secondView) != Marker)
                            throw new InvalidOperationException("The two ring views do not share the same storage.");
                    } finally {
                        Marshal.WriteInt32(address, 0);
                        UnmapViewOfFile(secondView);
                    }

                    const int CreateAddressSpaceContext = 0x1001;
                    if (SubmitAddressSpaceCommand(submit, ContextId, CreateAddressSpaceContext, RingHandle) != 0)
                        throw new InvalidOperationException("Gfxstream could not open the address-space ring.");
                    vulkanVersion = ProbeVulkanRing(submit, ContextId, RingHandle, address);
                } finally {
                    unmapBlob(RingHandle);
                }
            } finally {
                destroyContext(ContextId);
                if (ringCreated)
                    releaseResource(RingHandle);
            }
            return String.Format("Host gfxstream allocated a 64x64 target and returned Vulkan {0}.{1}.{2} through the shared {3}+{4} byte ring. Capset {5}, version {6}, {7} bytes.",
                                 (vulkanVersion >> 22) & 0x7f, (vulkanVersion >> 12) & 0x3ff, vulkanVersion & 0xfff,
                                 ringBytes, bufferBytes, GfxstreamVulkanCapset, version, bytes);
        } finally {
            if (initialized)
                shutdown();
            if (setAllocator != null) {
                setAllocator(null, null);
            } else {
                operations = new LatteOperations();
                setOperations(ref operations);
            }
            free(sectionView);
            GC.KeepAlive(allocate);
            GC.KeepAlive(free);
            GC.KeepAlive(fence);
        }
    }
}
