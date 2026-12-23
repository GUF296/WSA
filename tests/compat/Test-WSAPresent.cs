// SPDX-License-Identifier: BSD-2-Clause-Patent
using System;
using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.IO.MemoryMappedFiles;
using System.Runtime.InteropServices;
using System.Threading;
using System.Windows.Forms;

// Exercises the production Vulkan window exports without starting a VM.
// The source is a pair of alternating RGBA ColorBuffers. Timings measure
// completed post calls, not Android frame production or physical scanout.
public static partial class WsaGraphicsProbe
{
    [DllImport("user32.dll")]
    private static extern IntPtr SetThreadDpiAwarenessContext(IntPtr dpi);
    [DllImport("user32.dll", SetLastError = true)]
    private static extern bool SetWindowPos(IntPtr window, IntPtr after, int x, int y, int width, int height, uint flags);
    [DllImport("user32.dll")]
    private static extern bool GetClientRect(IntPtr window, out Bounds bounds);
    [DllImport("user32.dll")]
    private static extern IntPtr WindowFromPoint(System.Drawing.Point point);
    [DllImport("user32.dll")]
    private static extern bool GetWindowRect(IntPtr window, out Bounds bounds);
    [DllImport("user32.dll", CharSet = CharSet.Unicode)]
    private static extern int GetClassName(IntPtr h, System.Text.StringBuilder name, int size);
    [DllImport("dwmapi.dll")]
    private static extern int DwmGetWindowAttribute(IntPtr h, uint attribute, out uint data, int size);
    [StructLayout(LayoutKind.Sequential)]
    private struct Bounds { public int Left, Top, Right, Bottom; }

    private sealed class Surface : Form
    {
        internal bool Passive { get { return ShowWithoutActivation; } }
        protected override bool ShowWithoutActivation {
            get { return Environment.GetEnvironmentVariable("WSA_TEST_VISIBLE") != "1"; }
        }
    }

    private static void Check(bool value, string action)
    {
        if (!value) throw new InvalidOperationException(action);
    }

    private static void CheckControlAndFallback()
    {
        string token = Guid.NewGuid().ToString("N");
        string name = @"Local\WsaDirect-" + token;
        const int edge = WsaDirectFrame.MaxDimension;
        long seen = 0;
        WsaDirectFrame producer;
        using (var viewer = WsaDirectFrame.Create(token)) {
            producer = WsaDirectFrame.Open(token);
            try {
                using (var ctl = MemoryMappedFile.OpenExisting(name))
                using (var view = ctl.CreateViewAccessor())
                    Check(view.Capacity <= Environment.SystemPageSize, "control exceeds one page");
                try {
                    using (MemoryMappedFile.OpenExisting(name + "-Pixels"))
                        throw new InvalidOperationException("native path allocated pixel backing");
                } catch (FileNotFoundException) { }
                viewer.NativeWindow = new IntPtr(123);
                Check(producer.NativeWindow.ToInt64() == 123, "native handle");
                Check(!producer.FailedNativeFrame() && !producer.FailedNativeFrame(), "transient failure");
                producer.NoteNativeFrame();
                Check(viewer.ReadNativeFrame() == 1, "native counter");
                Check(!producer.FailedNativeFrame() && !producer.FailedNativeFrame() &&
                      producer.FailedNativeFrame() && viewer.ReadNativeFrame() < 0 &&
                      viewer.NativeWindow == IntPtr.Zero, "consecutive failures");
                viewer.EnableSoftwareFrames();
                Check(!producer.Publish(edge + 1, 1, true, _ => true) &&
                      !producer.Publish(1, 0, true, _ => true), "invalid dimensions");
                Check(!producer.Publish(1, 1, true, _ => false), "failed producer");
                for (int n=1; n<=9; ++n) {
                    Check(producer.Publish(edge, edge, true, ptr => {
                        Marshal.WriteInt32(ptr, n);
                        Marshal.WriteInt32(ptr, edge*edge*4-4, -n);
                        return true;
                    }), "publish at maximum size");
                }
                Check(!viewer.Read(ref seen, (ptr,w,h) => false) && seen==0, "retry on busy viewer");
                Check(viewer.Read(ref seen, (ptr,w,h) => w==edge && h==edge &&
                      Marshal.ReadInt32(ptr)==9 && Marshal.ReadInt32(ptr,edge*edge*4-4)==-9) &&
                      seen==9, "latest complete frame");
                Check(!viewer.Read(ref seen, (ptr,w,h) => true), "stale frame");
            } catch {
                producer.Dispose();
                throw;
            }
        }
        using (producer)
            Check(!producer.IsAvailable && !producer.Publish(1,1,true,_ => true), "closed viewer");
        Console.WriteLine("Shared control, fallback, bounds, frame recycling and shutdown verified");
    }

    private static long PrivateBytes()
    {
        using (var process = Process.GetCurrentProcess()) return process.PrivateMemorySize64;
    }

    private static void Measure(IntPtr module, IntPtr hwnd, uint firstId, uint width, uint height,
                                int targetWidth, int targetHeight, int frames, bool upload, CancellationToken stop, WindowLink link)
    {
        var create = (CreateResource)Export(module, "stream_renderer_resource_create", typeof(CreateResource));
        var release = (Release)Export(module, "stream_renderer_resource_unref", typeof(Release));
        var write = (TransferColorBuffer)Export(module, "stream_renderer_transfer_write_iov", typeof(TransferColorBuffer));
        var read = (TransferColorBuffer)Export(module, "stream_renderer_transfer_read_iov", typeof(TransferColorBuffer));
        var present = (PresentColorBuffer)Export(module, "gfxstream_present_window_color_buffer", typeof(PresentColorBuffer));
        bool sampleDesktop = Environment.GetEnvironmentVariable("WSA_TEST_VISIBLE") == "1";
        bool singleBuffer = Environment.GetEnvironmentVariable("WSA_TEST_SINGLE_BUFFER") == "1";
        bool rotateBuffers = Environment.GetEnvironmentVariable("WSA_TEST_ROTATE_BUFFERS") == "1";
        uint rotation = Environment.GetEnvironmentVariable("WSA_TEST_ROTATION_COUNT") == "4" ? 4u : 8u;
        bool recreate = Environment.GetEnvironmentVariable("WSA_TEST_RECREATE") == "1";
        var remove = (RemovePresentWindow)Export(module,"gfxstream_remove_present_window",typeof(RemovePresentWindow));
        if (link != null) link.Resize(targetWidth,targetHeight);
        else Check(SetWindowPos(hwnd, sampleDesktop ? new IntPtr(-1) : IntPtr.Zero, 0, 0, targetWidth, targetHeight,
                                sampleDesktop ? 0x10u : 0x14u), "resize");
        Bounds bounds;
        Check(GetClientRect(hwnd, out bounds) && bounds.Right == targetWidth && bounds.Bottom == targetHeight, "physical client size");
        int bytes = checked((int)(width * height * 4));
        var box = new TransferBox { Width=width, Height=height, Depth=1 };
        var data = new PixelIov { Address=Marshal.AllocHGlobal(bytes), Length=new UIntPtr((uint)bytes) };
        int created = 0;
        try {
            var row = new int[width];
            var stripe = new int[width];
            var checkRow = new int[width];
            for (uint i = 0; i < (rotateBuffers ? rotation : 2u); ++i) {
                var resource = new Resource { Handle=firstId+i, Target=2, Format=67, Bind=2,
                                              Width=width, Height=height, Depth=1, Layers=1 };
                Check(create(ref resource, IntPtr.Zero, 0) == 0, "create ColorBuffer");
                ++created;
                // Low contrast between frames to avoid high-frequency flashing.
                int color = unchecked((int)(0xff553321u + i * 0x030301u));
                for (int x=0; x < row.Length; ++x) row[x] = color;
                for (int y=0; y < height; ++y) {
                    row[y % row.Length] = color ^ ((y + 1) << 4);
                    Marshal.Copy(row, 0, IntPtr.Add(data.Address, y * row.Length * 4), row.Length);
                    row[y % row.Length] = color;
                }
                Check(write(firstId+i, 0, 0, width*4, 0, ref box, 0, ref data, 1)==0, "write ColorBuffer");
                for (int y=0; y < height; ++y)
                    Marshal.Copy(checkRow, 0, IntPtr.Add(data.Address, y * row.Length * 4), row.Length);
                Check(read(firstId+i, 0, 0, width*4, 0, ref box, 0, ref data, 1)==0, "read ColorBuffer");
                for (int y=0; y < height; ++y) {
                    Marshal.Copy(IntPtr.Add(data.Address, y * row.Length * 4), checkRow, 0, row.Length);
                    for (int x=0; x<row.Length; ++x)
                        if (checkRow[x] != (x == y % row.Length ? color ^ ((y+1)<<4) : color))
                            throw new InvalidOperationException("RGBA mismatch at " + x + "," + y);
                }
                if (i == 0 && width == 875 && height == 616) {
                    // A one-pixel patch must preserve the rest of the previous full upload.
                    var part = new TransferBox { X=5, Y=7, Width=1, Height=1, Depth=1 };
                    int where = checked((int)((7*width + 5)*4));
                    int value = color ^ 0x00010203;
                    Marshal.WriteInt32(data.Address, 0, 0);
                    Marshal.WriteInt32(data.Address, where, value);
                    Check(write(firstId,0,0,width*4,0,ref part,0,ref data,1)==0, "partial upload");
                    Marshal.WriteInt32(data.Address, where, 0);
                    Check(read(firstId,0,0,width*4,0,ref box,0,ref data,1)==0 &&
                          Marshal.ReadInt32(data.Address,where)==value &&
                          Marshal.ReadInt32(data.Address,0)==(color ^ 16), "partial preservation");
                }
                Array.Clear(checkRow, 0, checkRow.Length);
            }
            Console.WriteLine("RGBA verified {0}x{1} x{2} HWND={3:X}",width,height,created,hwnd.ToInt64());
            var times = new double[frames];
            var uploads = new double[frames];
            var posts = new double[frames];
            long baseline = 0, start = 0, peak = 0;
            for (int i=-16; i<frames; ++i) {
                stop.ThrowIfCancellationRequested();
                if (i==0) {
                    baseline = peak = PrivateBytes();
                    start = Stopwatch.GetTimestamp();
                }
                long then = Stopwatch.GetTimestamp();
                uint id = singleBuffer ? firstId : firstId + (uint)(i & 1);
                // Warm the producer, then alternate that id with fresh imports.
                if (rotateBuffers)
                    id = firstId + (i < 0 || (i & 1) == 0 ? 0u : 1u + ((uint)i >> 1) % (rotation - 1));
                if (upload) {
                    // Change a narrow stripe even when two adjacent snapshots
                    // are skipped. Desktop sampling can distinguish real updates.
                    int marker = unchecked((int)0xff604030) + (i & 31);
                    for (int x=0; x<stripe.Length; ++x) stripe[x]=marker;
                    for (int y=(int)height/2; y<(int)height/2+8; ++y)
                        Marshal.Copy(stripe, 0, IntPtr.Add(data.Address, y * row.Length * 4), row.Length);
                    Check(write(id, 0, 0, width*4, 0, ref box, 0, ref data, 1)==0, "upload");
                }
                long uploaded = Stopwatch.GetTimestamp();
                bool posted = link == null ? present(hwnd,id,width,height)==0 :
                    link.Send(id,width,height,read,present);
                Check(posted, "present frame " + i);
                // Exercise a swapchain teardown with work outstanding, then
                // update the same live source again. This is a stress mode.
                if (recreate && i >= 0 && ((i & 31) == 31 || i == frames - 1)) remove(hwnd);
                if (i >= 0) {
                    long now = Stopwatch.GetTimestamp();
                    times[i] = (now-then)*1000.0/Stopwatch.Frequency;
                    uploads[i] = (uploaded-then)*1000.0/Stopwatch.Frequency;
                    posts[i] = (now-uploaded)*1000.0/Stopwatch.Frequency;
                }
                if (i >= 0 && (i & 31)==31) {
                    if (sampleDesktop) {
                        var sample = new System.Drawing.Point(targetWidth/3 + 24, targetHeight/2);
                        Check(ClientToScreen(hwnd,ref sample), "test location");
                        IntPtr hit = WindowFromPoint(sample);
                        if (hit == IntPtr.Zero || GetAncestor(hit, 2) != GetAncestor(hwnd, 2)) {
                            var name = new System.Text.StringBuilder(128);
                            GetClassName(hit,name,name.Capacity);
                            uint cloaked;
                            DwmGetWindowAttribute(hwnd,14,out cloaked,4);
                            throw new InvalidOperationException("test stripe is occluded at " + sample +
                                ", class=" + name + ", cloaked=" + cloaked);
                        }
                    }
                    peak = Math.Max(peak,PrivateBytes());
                    Check(peak-baseline < 384L*1024*1024, "private bytes grew by over 384 MiB");
                }
            }
            double seconds=(Stopwatch.GetTimestamp()-start)/(double)Stopwatch.Frequency;
            long after=PrivateBytes();
            Array.Sort(times);
            Array.Sort(uploads);
            Array.Sort(posts);
            Console.WriteLine("{0}x{1} -> {2}x{3} {4} N={5} post/s={6:F2} p50={7:F3}ms p95={8:F3}ms p99={9:F3}ms delta={10:F2}MiB peakGrowth={11:F2}MiB uploadP50={12:F3}ms uploadP95={13:F3}ms presentP50={14:F3}ms",
                width,height,targetWidth,targetHeight,upload ? "upload+present" : "present",frames,frames/seconds,
                times[frames/2],times[(frames-1)*95/100],times[(frames-1)*99/100],(after-baseline)/1048576.0,
                (Math.Max(peak,after)-baseline)/1048576.0, uploads[frames/2],
                uploads[(frames-1)*95/100], posts[frames/2]);
        } finally {
            Marshal.FreeHGlobal(data.Address);
            for (uint i=0; i<created; ++i) release(firstId+i);
        }
    }

    [STAThread]
    public static int Main(string[] args)
    {
        try {
            if (Environment.GetEnvironmentVariable("WSA_TEST_PEER")=="1") return SimulateDisplay(args);
            CheckControlAndFallback();
            if (args.Length == 1 && args[0] == "control") return 0;
            if (args.Length < 3) throw new ArgumentException("renderer.dll frameCount WxH[:WxH][:upload] ...");
            int count = Int32.Parse(args[1]);
            Check(count >= 8 && count <= 10000, "frame count");
            SetThreadDpiAwarenessContext(new IntPtr(-4));
            Environment.SetEnvironmentVariable("ANDROID_EMU_VK_LOADER_PATH", System.IO.Path.Combine(Environment.SystemDirectory,"vulkan-1.dll"));
            Environment.SetEnvironmentVariable("VK_LOADER_DRIVERS_SELECT", "qcvk_icd_arm64x.json");
            Environment.SetEnvironmentVariable("GFXSTREAM_GUNYAH_STAGED_AHB", "1");
            Environment.SetEnvironmentVariable("GFXSTREAM_GUNYAH_TRACE_MEMORY", "1");
            Environment.SetEnvironmentVariable("GFXSTREAM_GUNYAH_VERIFY_LINEAR", "1");
            Environment.SetEnvironmentVariable("GFXSTREAM_GUNYAH_CACHE_COLORBUFFER_READBACK", "1");
            IntPtr module = LoadLibraryEx(System.IO.Path.GetFullPath(args[0]), IntPtr.Zero, 0x1100);
            if (module == IntPtr.Zero) throw new Win32Exception();
            var initialize = (Initialize)Export(module,"stream_renderer_init",typeof(Initialize));
            var shutdown = (Shutdown)Export(module,"stream_renderer_teardown",typeof(Shutdown));
            var remove = (RemovePresentWindow)Export(module,"gfxstream_remove_present_window",typeof(RemovePresentWindow));
            RendererFenceCallback fence = (cookie,data) => {};
            RendererDebugCallback debug = (cookie,data) => {
                if (data != IntPtr.Zero) Console.Error.WriteLine(Marshal.PtrToStringAnsi(Marshal.ReadIntPtr(data,IntPtr.Size)));
            };
            var parameters = new[] {
                new Parameter(1,0), new Parameter(2,(1UL<<3)|(1UL<<5)|(1UL<<8)),
                new Parameter(3,(ulong)Marshal.GetFunctionPointerForDelegate(fence).ToInt64()),
                new Parameter(4,800), new Parameter(5,480),
                new Parameter(6,(ulong)Marshal.GetFunctionPointerForDelegate(debug).ToInt64())
            };
            string viewer = Environment.GetEnvironmentVariable("WSA_TEST_VIEWER");
            using (var link = String.IsNullOrEmpty(viewer) ? null : new WindowLink(viewer))
            using (var stop = new CancellationTokenSource())
            using (var timer = new RendererTimerPeriod())
            using (var form = new Surface { Text="WSA display test", FormBorderStyle=FormBorderStyle.None,
                                           ShowInTaskbar=false, StartPosition=FormStartPosition.Manual }) {
                bool finished = false;
                Exception failure = null;
                IntPtr hwnd = link == null ? form.Handle : link.Client;
                Thread worker = new Thread(() => {
                    SetThreadDpiAwarenessContext(new IntPtr(-4));
                    bool initialized = false;
                    try {
                        Check(initialize(parameters,6)==0,"renderer init");
                        initialized = true;
                        long initialBytes = PrivateBytes();
                        Console.WriteLine("Initialized private={0:F2}MiB",initialBytes/1048576.0);
                        for (int i=2; i<args.Length; ++i) {
                            string[] spec = args[i].Split(':');
                            string[] src=spec[0].Split('x'), dst=spec.Length>1 && spec[1]!="upload" ? spec[1].Split('x') : src;
                            uint w=UInt32.Parse(src[0]), h=UInt32.Parse(src[1]);
                            int tw=Int32.Parse(dst[0]), th=Int32.Parse(dst[1]);
                            Check(w>=240 && h>=240 && w<=WsaDirectFrame.MaxDimension && h<=WsaDirectFrame.MaxDimension &&
                                  tw>=240 && th>=240 && tw<=4096 && th<=4096,"dimensions");
                            stop.Token.ThrowIfCancellationRequested();
                            Measure(module,hwnd,(uint)i*8,w,h,tw,th,count,spec[spec.Length-1]=="upload",stop.Token,link);
                            Console.WriteLine("After release private={0:F2}MiB growth={1:F2}MiB",
                                              PrivateBytes()/1048576.0,(PrivateBytes()-initialBytes)/1048576.0);
                            if (link!=null) {
                                link.CheckCounter((long)(i-1)*(count+16));
                                if (i==2) link.CheckPause();
                            }
                        }
                    } catch (Exception error) {
                        failure = error;
                    } finally {
                        if (initialized) {
                            remove(hwnd);
                            Console.WriteLine("After window removal private={0:F2}MiB",PrivateBytes()/1048576.0);
                            if (Environment.GetEnvironmentVariable("WSA_TEST_WAIT_IDLE") == "1") {
                                Thread.Sleep(2000);
                                Console.WriteLine("After idle private={0:F2}MiB",PrivateBytes()/1048576.0);
                            }
                            shutdown();
                            Console.WriteLine("After shutdown private={0:F2}MiB",PrivateBytes()/1048576.0);
                        }
                        GC.KeepAlive(fence);
                        GC.KeepAlive(debug);
                        if (link==null) form.BeginInvoke(new Action(() => { finished = true; form.Close(); }));
                    }
                });
                // Production windows have a separate dispatcher. Keep pumping
                // Win32 messages during frame acquisition, presentation and resize.
                worker.IsBackground = true;
                form.FormClosing += (sender,e) => {
                    if (finished) return;
                    stop.Cancel();
                    e.Cancel = true; // Keep the HWND alive until the last present has completed.
                };
                form.Shown += (sender,e) => {
                    if (!form.Passive) {
                        form.TopMost = true;
                        form.Activate();
                    }
                    worker.Start();
                };
                if (link==null) {
                    Application.Run(form);
                    Check(worker.Join(5000), "renderer thread did not stop");
                } else {
                    worker.Start();
                    worker.Join(); // The PowerShell wrapper also bounds this child process.
                }
                if (failure != null) throw new InvalidOperationException("Display test failed", failure);
            }
            return 0;
        } catch (Exception ex) {
            Console.Error.WriteLine(ex);
            return 1;
        }
    }
}

