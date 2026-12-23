// SPDX-License-Identifier: BSD-2-Clause-Patent
// Exercise WsaDirectWindow as an independent process. Only the Android
// control peer and the frame contents are synthetic. No ADB server is used.
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Drawing;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;

public static partial class WsaGraphicsProbe
{
    [DllImport("user32.dll")]
    private static extern bool ShowWindowAsync(IntPtr window, int mode);
    [DllImport("user32.dll")]
    private static extern bool SetForegroundWindow(IntPtr window);
    [DllImport("user32.dll")]
    private static extern bool ClientToScreen(IntPtr window, ref Point point);
    [DllImport("user32.dll")]
    private static extern uint GetWindowThreadProcessId(IntPtr window, out uint processId);

    private static int SimulateDisplay(string[] args)
    {
        int index = Array.IndexOf(args, "WsaDirectDisplay");
        if (index < 0) return 0; // am start and cleanup
        string token = args[index + 2];
        Console.WriteLine("PEER {0}", token);
        Console.WriteLine("READY 7 120.000");
        string line;
        while ((line = Console.ReadLine()) != null) {
            Console.WriteLine("COMMAND " + line);
            if (line.StartsWith("size ")) Console.WriteLine("SIZE " + line.Substring(5));
        }
        return 0;
    }

    private sealed class WindowLink : IDisposable
    {
        private readonly Dictionary<uint,Resource> images = new Dictionary<uint,Resource>();
        private readonly Dictionary<uint,WsaDirectFrame> frames = new Dictionary<uint,WsaDirectFrame>();
        private readonly Dictionary<uint,IntPtr> windows = new Dictionary<uint,IntPtr>();
        private readonly byte[] request = new byte[92];
        private readonly string log;
        private readonly Process process;
        internal IntPtr Client, Root;
        private WsaDirectFrame frame;

        internal WindowLink(string viewer)
        {
            string probe = typeof(WsaGraphicsProbe).Assembly.Location;
            log = Path.Combine(Path.GetDirectoryName(probe), "window-" + Guid.NewGuid().ToString("N") + ".txt");
            var start = new ProcessStartInfo(viewer, "\"" + probe + "\" 127.0.0.1:15555 /data/local/tmp/wsa-direct-" +
                Guid.NewGuid().ToString("N") + " test.display/.Main \"WSA window test\" \"" + log + "\"");
            start.UseShellExecute = false;
            start.EnvironmentVariables["WSA_TEST_PEER"] = "1";
            process = Process.Start(start);
            Console.WriteLine("Window control log {0}",log);
            try {
                string token = WaitFor("PEER ",0).Substring(5);
                Check(token.Length == 32, "frame token");
                frame = WsaDirectFrame.Open(token);
                frames.Add(1,frame);
                Encoding.ASCII.GetBytes(token).CopyTo(request,60);
                WaitFor("VULKAN-WINDOW ",0);
                Client = frame.NativeWindow;
                Root = GetAncestor(Client,2);
                uint pid;
                Check(Client != IntPtr.Zero && Root != IntPtr.Zero && Client != Root &&
                      GetWindowThreadProcessId(Root,out pid)!=0 && process.Id==pid, "viewer ownership");
                WaitFor("READY ",0);
                Thread.Sleep(350);
            } catch {
                Dispose();
                throw;
            }
        }

        private string[] LogLines()
        {
            if (!File.Exists(log)) return new string[0];
            using (var file = File.Open(log,FileMode.Open,FileAccess.Read,FileShare.ReadWrite))
            using (var reader = new StreamReader(file))
                return reader.ReadToEnd().Split(new[] {"\r\n","\n"}, StringSplitOptions.RemoveEmptyEntries);
        }

        private string WaitFor(string prefix,int first)
        {
            var clock = Stopwatch.StartNew();
            do {
                string[] lines = LogLines();
                for (int i=first;i<lines.Length;++i)
                    if (lines[i].StartsWith(prefix, StringComparison.Ordinal)) return lines[i];
                if (process.HasExited) break;
                Thread.Sleep(20);
            } while(clock.ElapsedMilliseconds < 7000);
            throw new InvalidOperationException("Missing " + prefix + " in " + log);
        }

        internal void Resize(int width, int height)
        {
            Bounds outer, inner;
            bool visible = Environment.GetEnvironmentVariable("WSA_TEST_VISIBLE") == "1";
            if (visible) SetForegroundWindow(Root);
            int first = LogLines().Length;
            for (int attempt=0;attempt<4;++attempt) {
                Check(GetWindowRect(Root,out outer),"viewer rect");
                Check(GetClientRect(Client,out inner),"child rect");
                if (inner.Right == width && inner.Bottom == height) break;
                Check(SetWindowPos(Root,visible ? new IntPtr(-1) : IntPtr.Zero,30,30,
                                   outer.Right-outer.Left+width-inner.Right,
                                   outer.Bottom-outer.Top+height-inner.Bottom,visible ? 0u : 0x14u),"viewer resize");
                Thread.Sleep(100);
            }
            Check(GetClientRect(Client,out inner) && inner.Right==width && inner.Bottom==height, "viewer child size");
            string expected = "SIZE " + width + " " + height;
            string last = Array.FindLast(LogLines(), line => line.StartsWith("SIZE "));
            if (last != expected) Check(WaitFor(expected,first)==expected,"resize acknowledgment");
            Console.WriteLine("Physical child and peer agree {0}x{1}", width,height);
        }

        internal bool Send(uint id,uint width,uint height,TransferColorBuffer read,PresentColorBuffer present)
        {
            if (!images.ContainsKey(id)) images.Add(id,new Resource { Handle=id, Format=67, Width=width, Height=height });
            BitConverter.GetBytes(id).CopyTo(request,44);
            BitConverter.GetBytes(width).CopyTo(request,48);
            BitConverter.GetBytes(height).CopyTo(request,52);
            BitConverter.GetBytes(1U).CopyTo(request,56);
            return PublishDirectFrame(request,1,images,frames,read,present,windows,null);
        }

        internal void CheckPause()
        {
            int first = LogLines().Length;
            ShowWindowAsync(Root,6);
            WaitFor("COMMAND pause",first);
            ShowWindowAsync(Root,9);
            WaitFor("COMMAND resume",first);
            Thread.Sleep(350);
            Check(!IsIconic(Root) && frame.NativeWindow==Client && frame.ReadNativeFrame()>0, "resume");
            Console.WriteLine("Minimize and resume verified");
        }

        internal void CheckCounter(long expected)
        {
            Check(frame.ReadNativeFrame()==expected, "native frame counter");
            Check(!Array.Exists(LogLines(), line => line=="VULKAN-WINDOW-UNAVAILABLE"),"unexpected fallback");
        }

        public void Dispose()
        {
            if (frame!=null) frame.Dispose();
            if (!process.HasExited) {
                process.CloseMainWindow();
                if (!process.WaitForExit(9000)) process.Kill();
            }
            process.Dispose();
        }
    }
}
