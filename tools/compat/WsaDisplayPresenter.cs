// SPDX-License-Identifier: BSD-2-Clause-Patent
using System;
using System.Collections.Generic;
using System.IO;
using System.Runtime.InteropServices;

internal sealed class WsaDisplayPresenter : IDisposable
{
    [StructLayout(LayoutKind.Sequential)]
    internal struct DisplayResource
    {
        public uint Size, Width, Height, Format, ImageFlags, Usage, MemoryType, Reserved;
        public ulong AllocationSize;
        public IntPtr Display, Opaque;
    }
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    internal delegate int ExportResource(uint id, ref DisplayResource resource);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate IntPtr Create(IntPtr window);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate int Import(IntPtr display, uint id, ref DisplayResource resource);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate int Present(IntPtr display, uint id, uint width, uint height);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate void RemoveSlot(IntPtr display, uint id);
    [UnmanagedFunctionPointer(CallingConvention.Cdecl)]
    private delegate void Destroy(IntPtr display);

    [DllImport("kernel32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
    private static extern IntPtr LoadLibraryEx(string path, IntPtr file, uint flags);
    [DllImport("kernel32.dll", CharSet=CharSet.Ansi, ExactSpelling=true)]
    private static extern IntPtr GetProcAddress(IntPtr module, string name);
    [DllImport("kernel32.dll")]
    private static extern bool FreeLibrary(IntPtr module);

    private readonly IntPtr module;
    private readonly ExportResource export;
    private readonly Create create;
    private readonly Import import;
    private readonly Present present;
    private readonly RemoveSlot remove;
    private readonly Destroy destroy;
    private IntPtr display;
    private IntPtr window;
    private readonly HashSet<uint> resources = new HashSet<uint>();

    private static T Function<T>(IntPtr module, string name) where T : class
    {
        IntPtr address = GetProcAddress(module, name);
        return address == IntPtr.Zero ? null :
            (T)(object)Marshal.GetDelegateForFunctionPointer(address, typeof(T));
    }

    internal static WsaDisplayPresenter TryLoad(ExportResource export)
    {
        if (export == null || Environment.GetEnvironmentVariable("WSA_GUNYAH_SHARED_DISPLAY") != "1")
            return null;
        string path = Environment.GetEnvironmentVariable("WSA_GUNYAH_DISPLAY_DLL");
        if (String.IsNullOrEmpty(path))
            path = Path.Combine(AppDomain.CurrentDomain.BaseDirectory, "WsaDisplayPresent.dll");
        if (!File.Exists(path)) return null;
        IntPtr module = LoadLibraryEx(path, IntPtr.Zero, 0x1100);
        if (module == IntPtr.Zero) return null;
        var value = new WsaDisplayPresenter(module, export);
        if (value.create == null || value.import == null || value.present == null ||
            value.remove == null || value.destroy == null) {
            value.Dispose();
            return null;
        }
        return value;
    }

    private WsaDisplayPresenter(IntPtr module, ExportResource export)
    {
        this.module = module;
        this.export = export;
        create = Function<Create>(module, "wsa_display_create");
        import = Function<Import>(module, "wsa_display_import");
        present = Function<Present>(module, "wsa_display_present");
        remove = Function<RemoveSlot>(module, "wsa_display_remove");
        destroy = Function<Destroy>(module, "wsa_display_destroy");
    }

    internal bool TryPresent(IntPtr hwnd, uint id, uint width, uint height)
    {
        if (display == IntPtr.Zero || window != hwnd) {
            if (display != IntPtr.Zero) destroy(display);
            display = create(hwnd);
            window = hwnd;
            resources.Clear();
            if (display == IntPtr.Zero) return false;
        }
        if (!resources.Contains(id)) {
            var resource = new DisplayResource { Size=(uint)Marshal.SizeOf(typeof(DisplayResource)) };
            if (export(id, ref resource) != 0 || import(display, id, ref resource) != 0)
                return false;
            resources.Add(id);
        }
        return present(display, id, width, height) == 0;
    }

    internal void Remove(uint id)
    {
        if (display != IntPtr.Zero && resources.Remove(id))
            remove(display, id);
    }

    public void Dispose()
    {
        if (display != IntPtr.Zero) destroy(display);
        display = IntPtr.Zero;
        resources.Clear();
        if (module != IntPtr.Zero) FreeLibrary(module);
    }
}
