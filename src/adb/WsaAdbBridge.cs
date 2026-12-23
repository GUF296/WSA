// SPDX-License-Identifier: BSD-2-Clause-Patent
using System;
using System.Diagnostics;
using System.Net;
using System.Net.Sockets;
using System.Runtime.InteropServices;
using System.Threading;
using Microsoft.Win32.SafeHandles;

internal static class WsaAdbBridge
{
    private const uint Connect = 0x22a020, Write = 0x22a024, Read = 0x226028,
                       Close = 0x22a02c, State = 0x226030;

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern SafeFileHandle CreateFile(string name, uint access, uint share, IntPtr security,
                                                     uint disposition, uint flags, IntPtr template);
    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool DeviceIoControl(SafeFileHandle handle, uint code, [In] byte[] input,
        uint inputSize, [Out] byte[] output, uint outputSize, out uint received, IntPtr overlapped);

    [DllImport("winmm.dll")]
    private static extern uint timeBeginPeriod(uint period);
    [DllImport("winmm.dll")]
    private static extern uint timeEndPeriod(uint period);

    private static bool Call(SafeFileHandle device, uint code, byte[] input, int length, byte[] output,
                             out uint received)
    {
        return DeviceIoControl(device, code, input, (uint)length, output,
                               output == null ? 0 : (uint)output.Length, out received, IntPtr.Zero);
    }

    private static bool OpenStream(SafeFileHandle device, byte[] status)
    {
        uint n;
        if (!Call(device, Connect, null, 0, null, out n))
            return false;
        var deadline = DateTime.UtcNow.AddSeconds(6);
        do {
            if (!Call(device, State, null, 0, status, out n) || n != 4)
                return false;
            uint state = BitConverter.ToUInt32(status, 0);
            if (state != 1)
                return state == 2;
            Thread.Sleep(25);
        } while (DateTime.UtcNow < deadline);
        return false;
    }

    private static void Forward(Socket peer, string devicePath)
    {
        using (var device = CreateFile(devicePath, 0xc0000000U, 3,
                                       IntPtr.Zero, 3, 0, IntPtr.Zero)) {
            if (device.IsInvalid) return;
            uint n;
            var status = new byte[4];
            bool timerRequested = false;
            try {
                if (!OpenStream(device, status)) return;
                timerRequested = timeBeginPeriod(1) == 0;
                var outbound = new byte[4096];
                var inbound = new byte[4096];
                int pending = 0;
                int idleMilliseconds = 1;
                peer.SendTimeout = 1500;
                while (true) {
                    if (pending == 0 && peer.Poll(0, SelectMode.SelectRead)) {
                        pending = peer.Receive(outbound);
                        if (pending == 0) break;
                    }
                    bool transferred = pending > 0 && Call(device, Write, outbound, pending, null, out n);
                    if (transferred)
                        pending = 0;
                    if (!Call(device, Read, null, 0, inbound, out n))
                        break;
                    int sent = 0;
                    while (sent < n) {
                        int written = peer.Send(inbound, sent, (int)n - sent, SocketFlags.None);
                        if (written == 0) return;
                        sent += written;
                    }
                    if (transferred || n != 0) {
                        idleMilliseconds = 1;
                        continue;
                    }

                    // Read is nonblocking. Drain active frames at once and back off when idle.
                    if (pending == 0)
                        peer.Poll(idleMilliseconds * 1000, SelectMode.SelectRead);
                    else
                        Thread.Sleep(idleMilliseconds);
                    idleMilliseconds = Math.Min(idleMilliseconds * 2, 8);
                }
            } finally {
                if (timerRequested)
                    timeEndPeriod(1);
                Call(device, Close, null, 0, null, out n);
            }
        }
    }

    private static int Main(string[] args)
    {
        int port;
        if (args.Length < 1 || args.Length > 3 || !Int32.TryParse(args[0], out port) || port < 1024 || port > 65535)
            return 2;
        string devicePath = @"\\.\PianoGunyahRmProbeLive";
        if (args.Length == 3) {
            if (args[2] != "--gpu-probe")
                return 2;
            devicePath = @"\\.\PianoGunyahRmProbeGpu";
        }
        Process owner = null;
        if (args.Length >= 2) {
            int ownerId;
            if (!Int32.TryParse(args[1], out ownerId) || ownerId <= 0)
                return 2;
            try {
                owner = Process.GetProcessById(ownerId);
                owner.Exited += (sender, eventArgs) => Environment.Exit(0);
                owner.EnableRaisingEvents = true;
                if (owner.HasExited)
                    return 0;
            } catch (ArgumentException) {
                return 0;
            }
        }
        var listener = new TcpListener(IPAddress.Loopback, port);
        listener.ExclusiveAddressUse = true;
        try {
            listener.Start(2);
        } catch (SocketException e) {
            if (owner != null) owner.Dispose();
            return e.SocketErrorCode == SocketError.AddressAlreadyInUse ? 3 : 1;
        }
        try {
            while (true) {
                using (var peer = listener.AcceptSocket()) {
                    try {
                        peer.NoDelay = true;
                        Forward(peer, devicePath);
                    } catch (SocketException) {
                        // The local adb server disconnected.
                    }
                }
            }
        } finally {
            listener.Stop();
            if (owner != null) owner.Dispose();
        }
    }
}
