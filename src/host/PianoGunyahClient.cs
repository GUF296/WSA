using System;
using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.Reflection;
using System.Runtime.InteropServices;
using System.Threading;
using System.Threading.Tasks;
using Microsoft.Win32.SafeHandles;

public static class PianoGunyahClient {
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern SafeFileHandle CreateFile(string path, uint access, uint share, IntPtr attrs,
                                                     uint creation, uint flags, IntPtr template);
    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool DeviceIoControl(SafeFileHandle file, uint code, IntPtr input, uint size,
                                                [Out] byte[] output, uint capacity, out uint read, IntPtr ol);
    [DllImport("kernel32.dll", EntryPoint = "DeviceIoControl", SetLastError = true)]
    private static extern bool GuestIoControl(SafeFileHandle file, uint code, [In] byte[] input, uint size,
                                               [Out] byte[] output, uint capacity, out uint read, IntPtr ol);
    [DllImport("kernel32.dll")]
    private static extern IntPtr GetCurrentProcess();
    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool ReadProcessMemory(IntPtr process, IntPtr address, out int value,
                                                  UIntPtr size, out UIntPtr read);
    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool WriteProcessMemory(IntPtr process, IntPtr address, ref int value,
                                                   UIntPtr size, out UIntPtr written);
    public static byte[] RunGuest(string device, byte[] packet, string disk, bool diskReadOnly) {
        using (var backing = String.IsNullOrEmpty(disk) ? null : new FileStream(disk, FileMode.Open,
                diskReadOnly ? FileAccess.Read : FileAccess.ReadWrite, FileShare.None))
        using (var file = CreateFile(@"\\.\" + device, 0x80000000, 0, IntPtr.Zero, 3, 0, IntPtr.Zero)) {
            if (file.IsInvalid) throw new Win32Exception(Marshal.GetLastWin32Error(), "Open Guest probe");
            if (backing != null) {
                if (diskReadOnly) packet[40] |= 8;
                long handle = backing.SafeFileHandle.DangerousGetHandle().ToInt64();
                Buffer.BlockCopy(BitConverter.GetBytes(handle), 0, packet, 56, 8);
            }
            var result = new byte[34208];
            uint size;
            if (!GuestIoControl(file, 0x226008, packet, (uint)packet.Length, result, (uint)result.Length, out size, IntPtr.Zero))
                throw new Win32Exception(Marshal.GetLastWin32Error(), "Run Guest");
            if (size != result.Length || BitConverter.ToUInt32(result, 0) != 1 ||
                BitConverter.ToUInt32(result, 4) != result.Length)
                throw new InvalidOperationException("Invalid kernel Guest response.");
            return result;
        }
    }
    public static byte[] RunGpuGuest(string device, byte[] packet, string disk, bool diskReadOnly,
                                     MethodInfo worker, string renderer) {
        using (var control = CreateFile(@"\\.\" + device, 0x80000000, 0, IntPtr.Zero, 3, 0, IntPtr.Zero)) {
            if (control.IsInvalid) throw new Win32Exception(Marshal.GetLastWin32Error(), "Open GPU arena probe");
            var guest = Task.Run(() => RunGuest(device, packet, disk, diskReadOnly));
            var wait = Stopwatch.StartNew();
            var window = new byte[24];
            uint read;
            bool passed = false;
            while (!guest.IsCompleted && wait.ElapsedMilliseconds < 90000) {
                if (DeviceIoControl(control, 0x226040, IntPtr.Zero, 0, window, (uint)window.Length, out read, IntPtr.Zero)) {
                    try {
                        int size = BitConverter.ToInt32(window, 16);
                        var arena = new IntPtr(BitConverter.ToInt64(window, 0));
                        int expectedSize = (packet[41] & 0x20) != 0 ? 64 * 1024 * 1024 : 16 * 1024 * 1024;
                        if (worker != null && read == window.Length && arena != IntPtr.Zero && size == expectedSize) {
                            try {
                                worker.Invoke(null, new object[] { control, arena, size, renderer });
                            } catch (TargetInvocationException error) {
                                Console.Error.WriteLine(error.InnerException ?? error);
                            }
                        } else if (worker == null && read == window.Length && arena != IntPtr.Zero &&
                                   size == 16 * 1024 * 1024 && BitConverter.ToUInt64(window, 8) == 0x89000000UL) {
                            IntPtr process = GetCurrentProcess();
                            var word = new UIntPtr(4);
                            int value = 0x47505531;
                            UIntPtr copied;
                            if (WriteProcessMemory(process, arena, ref value, word, out copied)) {
                                while (!guest.IsCompleted && wait.ElapsedMilliseconds < 6000) {
                                    if (!ReadProcessMemory(process, IntPtr.Add(arena, size - 4), out value, word, out copied))
                                        break;
                                    if (value == 0x47505532) {
                                        value = 0x47505533;
                                        passed = WriteProcessMemory(process, IntPtr.Add(arena, 4), ref value, word, out copied);
                                        break;
                                    }
                                    Thread.Sleep(5);
                                }
                            }
                        }
                    } finally {
                        DeviceIoControl(control, 0x226044, IntPtr.Zero, 0, null, 0, out read, IntPtr.Zero);
                    }
                    break;
                }
                Thread.Sleep(5);
            }
            byte[] result = guest.GetAwaiter().GetResult();
            // Preserve the driver's failure record, even when the exchange fails.
            if (passed)
                Console.WriteLine("GPU arena shares the same 16 MiB of pages with the guest.");
            return result;
        }
    }
    public static byte[] Probe(string device, bool lifecycle) {
        using (var file = CreateFile(@"\\.\" + device, 0x80000000, 0, IntPtr.Zero, 3, 0, IntPtr.Zero)) {
            if (file.IsInvalid) throw new Win32Exception(Marshal.GetLastWin32Error(), "Open kernel probe");
            var result = new byte[128];
            uint size;
            if (!DeviceIoControl(file, lifecycle ? 0x226004u : 0x226000u, IntPtr.Zero, 0, result, (uint)result.Length, out size, IntPtr.Zero))
                throw new Win32Exception(Marshal.GetLastWin32Error(), "Query RM");
            if (size != result.Length || BitConverter.ToUInt32(result, 0) != 2 ||
                BitConverter.ToUInt32(result, 4) != result.Length)
                throw new InvalidOperationException("Invalid kernel probe response size or version.");
            return result;
        }
    }
}
