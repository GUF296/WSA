// SPDX-License-Identifier: BSD-2-Clause-Patent
using System;
using System.Diagnostics;
using System.Collections.Generic;
using System.Globalization;
using System.IO;
using System.Runtime.InteropServices;
using System.Text.RegularExpressions;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Input;
using System.Windows.Interop;
using System.Windows.Media;
using System.Windows.Media.Imaging;
using System.Windows.Threading;

internal sealed class WsaDirectWindow
{
    private readonly string adb, prefix, component, guestPath;
    private readonly TextWriter log;
    private readonly Window window;
    private readonly Image image;
    private readonly Grid viewport;
    private readonly DispatcherTimer resizeTimer;
    private readonly Stopwatch sampling = Stopwatch.StartNew();
    private readonly Stopwatch startup = Stopwatch.StartNew();
    private bool keepGuestFiles;
    private long clientStarted;
#if WSA_RUNTIME
    private WsaLaunchHandoff loading;
    [DllImport("dwmapi.dll")]
    private static extern int DwmSetWindowAttribute(IntPtr hwnd,int attribute,ref int value,int size);
    private void Cloak(bool hide)
    {
        int mode=hide ? 1 : 0;
        int hr=DwmSetWindowAttribute(new WindowInteropHelper(window).Handle,13,ref mode,4);
        if (hr < 0) log.WriteLine("DWM-CLOAK {0} {1:X}",hide,hr);
    }
#endif
    private readonly VulkanChild nativeChild;
    private bool useNativeWindow;
    private Process guest;
    private WriteableBitmap bitmap;
    private long seen, frames;
    private int display, targetWidth = 640, targetHeight = 480;
    private readonly HashSet<int> heldKeys = new HashSet<int>();
    private bool dragging;
    private bool closing;
    private Point lastPoint;

    private sealed class VulkanChild : HwndHost
    {
        private const int ChildWindowStyle = 0x40000000;
        private const int VisibleWindowStyle = 0x10000000;
        private const int StaticNotifyStyle = 0x0100;

        [DllImport("user32.dll", CharSet=CharSet.Unicode, SetLastError=true)]
        private static extern IntPtr CreateWindowEx(int exStyle, string className, string title,
            int style, int x, int y, int width, int height, IntPtr parent, IntPtr menu, IntPtr instance, IntPtr data);
        [DllImport("user32.dll")]
        private static extern bool DestroyWindow(IntPtr window);
        [DllImport("user32.dll")]
        private static extern IntPtr SetCapture(IntPtr window);
        [DllImport("user32.dll")]
        private static extern bool ReleaseCapture();
        [DllImport("user32.dll")]
        private static extern bool ScreenToClient(IntPtr window, ref NativePoint point);
        [DllImport("user32.dll")]
        private static extern bool GetClientRect(IntPtr window, out NativeRect rect);

        [StructLayout(LayoutKind.Sequential)]
        private struct NativePoint { public int X, Y; }
        [StructLayout(LayoutKind.Sequential)]
        private struct NativeRect { public int Left, Top, Right, Bottom; }

        private readonly Action<string,int,int,int> input;
        private bool captured;
        private NativePoint last;

        public VulkanChild(Action<string,int,int,int> input)
        {
            this.input = input;
        }

        internal bool ClientSize(out int width, out int height)
        {
            NativeRect rect;
            if (Handle != IntPtr.Zero && GetClientRect(Handle, out rect) &&
                rect.Right > 0 && rect.Bottom > 0) {
                width = rect.Right;
                height = rect.Bottom;
                return true;
            }
            width = height = 0;
            return false;
        }

        protected override HandleRef BuildWindowCore(HandleRef parent)
        {
            IntPtr child = CreateWindowEx(0, "STATIC", "", ChildWindowStyle | VisibleWindowStyle | StaticNotifyStyle, 0, 0, 1, 1,
                                           parent.Handle, IntPtr.Zero, IntPtr.Zero, IntPtr.Zero);
            if (child == IntPtr.Zero)
                throw new System.ComponentModel.Win32Exception();
            return new HandleRef(this, child);
        }

        protected override void DestroyWindowCore(HandleRef child)
        {
            DestroyWindow(child.Handle);
        }

        protected override IntPtr WndProc(IntPtr handle, int message, IntPtr wParam, IntPtr lParam,
                                           ref bool handled)
        {
            long value = lParam.ToInt64();
            var position = new NativePoint { X=(short)value, Y=(short)(value >> 16) };
            switch (message) {
                case 0x0201:
                    SetCapture(handle);
                    captured = true;
                    Send("down", position, 0);
                    break;
                case 0x0200:
                    if (captured)
                        Send("move", position, 0);
                    break;
                case 0x0202:
                    if (captured) {
                        captured = false;
                        Send("up", position, 0);
                        ReleaseCapture();
                    }
                    break;
                case 0x0215:
                    if (captured) {
                        captured = false;
                        Send("cancel", last, 0);
                    }
                    break;
                case 0x020a:
                    if (ScreenToClient(handle, ref position))
                        Send("scroll", position, (short)(wParam.ToInt64() >> 16));
                    break;
            }
            return base.WndProc(handle, message, wParam, lParam, ref handled);
        }

        private void Send(string action, NativePoint point, int delta)
        {
            NativeRect bounds;
            if (!GetClientRect(Handle, out bounds) || bounds.Right <= 0 || bounds.Bottom <= 0)
                return;
            last = point;
            int x = Math.Max(0, Math.Min(10000, point.X * 10000 / bounds.Right));
            int y = Math.Max(0, Math.Min(10000, point.Y * 10000 / bounds.Bottom));
            input(action, x, y, delta);
        }
    }

    private WsaDirectWindow(string adb, string serial, string guestPath, string component,
                            string title, TextWriter log)
    {
        this.adb = adb;
        this.guestPath = guestPath;
        this.component = component;
        this.log = log;
        prefix = "-P 15037 -s " + serial;
        image = new Image { Stretch=Stretch.Uniform, Focusable=true, SnapsToDevicePixels=true };
        viewport = new Grid { Focusable=true };
        // The focused Android editor owns the IME. A Windows input method
        // can otherwise consume letter keys before PreviewKeyDown.
        InputMethod.SetIsInputMethodEnabled(viewport, false);
        InputMethod.SetIsInputMethodEnabled(image, false);
        viewport.Children.Add(image);
        if (File.Exists(Path.Combine(AppDomain.CurrentDomain.BaseDirectory, "VulkanWindow.enabled"))) {
            useNativeWindow = true;
            nativeChild = new VulkanChild((action, x, y, delta) => {
                if (action == "down") viewport.Focus();
                x = Math.Min(targetWidth - 1, x * targetWidth / 10000);
                y = Math.Min(targetHeight - 1, y * targetHeight / 10000);
                WriteGuest(String.Format(CultureInfo.InvariantCulture, "{0} {1} {2} {3}", action, x, y, delta));
            });
            viewport.Children.Add(nativeChild);
        }
        window = new Window {
            Content=viewport, Title=title, Width=660, Height=530, MinWidth=280, MinHeight=310,
            Background=Brushes.Black, WindowStartupLocation=WindowStartupLocation.CenterScreen,
            UseLayoutRounding=true
        };
#if WSA_RUNTIME
        int slash=component.IndexOf('/');
        WsaWindowBrand.Apply(window,slash > 0 ? component.Substring(0,slash) : null);
#endif
        resizeTimer = new DispatcherTimer(DispatcherPriority.Background) {
            Interval=TimeSpan.FromMilliseconds(180)
        };
        resizeTimer.Tick += (sender, args) => {
            resizeTimer.Stop();
            ResizeGuest();
        };
        window.Loaded += (sender, args) => viewport.Focus();
        window.PreviewKeyDown += ForwardKey;
        window.PreviewKeyUp += ForwardKey;
        window.Deactivated += (sender, args) => ReleaseKeys();
        window.Closing += (sender, args) => ReleaseKeys();
        window.StateChanged += (sender, args) => {
            if (display == 0) return;
            bool minimized = window.WindowState == WindowState.Minimized;
            WriteGuest(minimized ? "pause" : "resume");
            if (!minimized) QueueResize();
        };
        window.SizeChanged += (sender, args) => QueueResize();
        window.DpiChanged += (sender, args) => QueueResize();
        window.Closed += (sender, args) => {
            closing = true;
            resizeTimer.Stop();
        };
        image.MouseLeftButtonDown += (sender, args) => {
            image.Focus();
            dragging = image.CaptureMouse();
            if (dragging)
                Pointer("down", args.GetPosition(image));
        };
        image.MouseMove += (sender, args) => {
            if (dragging)
                Pointer("move", args.GetPosition(image));
        };
        image.MouseLeftButtonUp += (sender, args) => {
            if (!dragging)
                return;
            Pointer("up", args.GetPosition(image));
            dragging = false;
            image.ReleaseMouseCapture();
        };
        image.LostMouseCapture += (sender, args) => {
            if (dragging)
                Pointer("cancel", lastPoint);
            dragging = false;
        };
        image.MouseWheel += (sender, args) => Pointer("scroll", args.GetPosition(image), args.Delta);
    }

    // Android key codes, independent of Windows scan codes and host DPI.
    internal static int AndroidKey(Key key)
    {
        if (key >= Key.A && key <= Key.Z) return 29 + (key - Key.A);
        if (key >= Key.D0 && key <= Key.D9) return 7 + (key - Key.D0);
        if (key >= Key.NumPad0 && key <= Key.NumPad9) return 144 + (key - Key.NumPad0);
        if (key >= Key.F1 && key <= Key.F12) return 131 + (key - Key.F1);
        switch (key) {
            case Key.Escape: case Key.BrowserBack: return 4;
            case Key.Up: return 19;
            case Key.Down: return 20;
            case Key.Left: return 21;
            case Key.Right: return 22;
            case Key.OemComma: return 55;
            case Key.OemPeriod: return 56;
            case Key.LeftAlt: return 57;
            case Key.RightAlt: return 58;
            case Key.LeftShift: return 59;
            case Key.RightShift: return 60;
            case Key.Tab: return 61;
            case Key.Space: return 62;
            case Key.Return: return 66;
            case Key.Back: return 67;
            case Key.Oem3: return 68;
            case Key.OemMinus: return 69;
            case Key.OemPlus: return 70;
            case Key.Oem4: return 71;
            case Key.Oem6: return 72;
            case Key.Oem5: return 73;
            case Key.Oem1: return 74;
            case Key.Oem7: return 75;
            case Key.Oem2: return 76;
            case Key.PageUp: return 92;
            case Key.PageDown: return 93;
            case Key.Delete: return 112;
            case Key.LeftCtrl: return 113;
            case Key.RightCtrl: return 114;
            case Key.Home: return 122;
            case Key.End: return 123;
            case Key.Insert: return 124;
            case Key.Divide: return 154;
            case Key.Multiply: return 155;
            case Key.Subtract: return 156;
            case Key.Add: return 157;
            case Key.Decimal: return 158;
            default: return 0;
        }
    }

    private void ForwardKey(object sender, KeyEventArgs e)
    {
        if (display == 0 || closing) return;
        Key key = e.Key == Key.System ? e.SystemKey :
                  e.Key == Key.ImeProcessed ? e.ImeProcessedKey : e.Key;
        int code = AndroidKey(key);
        if (code == 0) return;
        ModifierKeys mods = Keyboard.Modifiers;
        if (e.IsDown) {
            if ((mods & ModifierKeys.Windows) != 0 ||
                ((mods & ModifierKeys.Alt) != 0 && (key == Key.F4 || key == Key.Space || key == Key.Tab)))
                return;
            if (!heldKeys.Add(code) && !e.IsRepeat) return;
        } else if (!heldKeys.Remove(code)) {
            return;
        }
        int meta = ((mods & ModifierKeys.Shift) != 0 ? 1 : 0) |
                   ((mods & ModifierKeys.Alt) != 0 ? 2 : 0) |
                   ((mods & ModifierKeys.Control) != 0 ? 0x1000 : 0) |
                   (Keyboard.IsKeyToggled(Key.CapsLock) ? 0x100000 : 0) |
                   (Keyboard.IsKeyToggled(Key.NumLock) ? 0x200000 : 0);
        WriteGuest(String.Format(CultureInfo.InvariantCulture, "key {0} {1} {2}", code, e.IsDown ? 1 : 0, meta));
        e.Handled = true;
    }

    private void ReleaseKeys()
    {
        var release = new List<int>(heldKeys);
        heldKeys.Clear();
        foreach (int code in release)
            WriteGuest("key " + code.ToString(CultureInfo.InvariantCulture) + " 0 0");
    }

    private ProcessStartInfo AdbCommand(string arguments)
    {
        return new ProcessStartInfo(adb, prefix + " " + arguments) {
            UseShellExecute=false, CreateNoWindow=true
        };
    }

    private void WriteGuest(string command)
    {
        if (guest == null || guest.HasExited || closing)
            return;
        try {
            guest.StandardInput.WriteLine(command);
        } catch (IOException) {
            window.Close();
        }
    }

    private void QueueResize()
    {
        if (display == 0)
            return;
        resizeTimer.Stop();
        resizeTimer.Start();
    }

    private void ResizeGuest()
    {
        if (window.WindowState == WindowState.Minimized)
            return;
        int width, height;
        if (!MeasureGuest(out width, out height) || (width == targetWidth && height == targetHeight))
            return;
        targetWidth = width;
        targetHeight = height;
        WriteGuest(String.Format(CultureInfo.InvariantCulture, "size {0} {1}", width, height));
    }

    private bool MeasureGuest(out int width, out int height)
    {
        if (!useNativeWindow || !nativeChild.ClientSize(out width, out height)) {
            var dpi = VisualTreeHelper.GetDpi(viewport);
            width = (int)Math.Round(viewport.ActualWidth * dpi.DpiScaleX);
            height = (int)Math.Round(viewport.ActualHeight * dpi.DpiScaleY);
        }
        if (width <= 0 || height <= 0)
            return false;
        // RGBA is not chroma subsampled. Keep odd physical dimensions so a
        // 1-pixel rounding error does not force a fullscreen resample.
        double scale = Math.Min(1.0, (double)WsaDirectFrame.MaxDimension / Math.Max(width, height));
        width = Math.Max(240, (int)Math.Round(width * scale));
        height = Math.Max(240, (int)Math.Round(height * scale));
        return true;
    }

    private void Pointer(string action, Point position, int delta = 0)
    {
        if (bitmap == null || image.ActualWidth <= 0 || image.ActualHeight <= 0)
            return;
        lastPoint = position;
        double scale = Math.Min(image.ActualWidth / bitmap.PixelWidth, image.ActualHeight / bitmap.PixelHeight);
        int x = (int)((position.X - (image.ActualWidth - bitmap.PixelWidth * scale) / 2) / scale);
        int y = (int)((position.Y - (image.ActualHeight - bitmap.PixelHeight * scale) / 2) / scale);
        x = Math.Max(0, Math.Min(bitmap.PixelWidth - 1, x));
        y = Math.Max(0, Math.Min(bitmap.PixelHeight - 1, y));
        WriteGuest(String.Format(CultureInfo.InvariantCulture, "{0} {1} {2} {3}", action, x, y, delta));
    }

    private void Launch(int id)
    {
        string intent;
        if (component == "settings:developer") intent = "android.settings.APPLICATION_DEVELOPMENT_SETTINGS";
        else if (component == "settings:privacy") intent = "android.settings.PRIVACY_SETTINGS";
        else if (component == "settings:legal") intent = "android.settings.LICENSE";
        else if (component.StartsWith("settings:details:", StringComparison.Ordinal))
            intent = "android.settings.APPLICATION_DETAILS_SETTINGS -d package:" + component.Substring(17);
        else intent = "android.intent.action.MAIN -c android.intent.category.LAUNCHER -n '" + component + "'";
        var command = AdbCommand("shell am start -W --display " + id + " -a " + intent);
        command.RedirectStandardOutput = true;
        using (var process = Process.Start(command)) {
            process.OutputDataReceived += (sender, args) => {
                if (args.Data != null)
                    log.WriteLine(args.Data);
            };
            process.BeginOutputReadLine();
            if (!process.WaitForExit(12000))
                process.Kill();
            else
                process.WaitForExit();
        }
    }

    private unsafe bool Present(IntPtr pixels, int width, int height)
    {
        if (bitmap == null || bitmap.PixelWidth != width || bitmap.PixelHeight != height) {
            bitmap = new WriteableBitmap(width, height, 96, 96, PixelFormats.Bgr32, null);
            image.Source = bitmap;
            log.WriteLine("WINDOW-SIZE {0} {1}", width, height);
        }
        bitmap.Lock();
        try {
            byte* source = (byte*)pixels.ToPointer();
            byte* destination = (byte*)bitmap.BackBuffer.ToPointer();
            for (int y = 0; y < height; ++y) {
                byte* sourceRow = source + y * width * 4;
                byte* destinationRow = destination + y * bitmap.BackBufferStride;
                for (int x = 0; x < width; ++x) {
                    destinationRow[0] = sourceRow[2];
                    destinationRow[1] = sourceRow[1];
                    destinationRow[2] = sourceRow[0];
                    destinationRow[3] = sourceRow[3];
                    sourceRow += 4;
                    destinationRow += 4;
                }
            }
            bitmap.AddDirtyRect(new Int32Rect(0, 0, width, height));
        } finally {
            bitmap.Unlock();
        }
        return true;
    }

    private void Render(WsaDirectFrame shared)
    {
#if WSA_RUNTIME
        if (loading != null && loading.Cancelled) {
            if (!closing) window.Close();
            return;
        }
#endif
        if (useNativeWindow) {
            long nativeFrame = shared.ReadNativeFrame();
            if (nativeFrame < 0) {
                shared.EnableSoftwareFrames();
                useNativeWindow = false;
                seen = frames = 0;
                nativeChild.Visibility = Visibility.Collapsed;
                log.WriteLine("VULKAN-WINDOW-UNAVAILABLE");
            } else if (nativeFrame > seen) {
                frames += nativeFrame - seen;
                seen = nativeFrame;
            }
        }
        if (!useNativeWindow && shared.Read(ref seen, Present)) {
            ++frames;
        }
        if (seen > 0 && startup.IsRunning) {
            startup.Stop();
#if WSA_RUNTIME
            if (loading != null) {
                Cloak(false);
                window.Activate();
                loading.Presented();
                loading=null;
            }
#endif
            log.WriteLine("FIRST-FRAME-OBSERVED {0} ms {1}", startup.ElapsedMilliseconds,
                          useNativeWindow ? "native" : "software");
            if (clientStarted > 0)
                log.WriteLine("CLIENT-TO-FRAME {0} ms", (Stopwatch.GetTimestamp() - clientStarted) * 1000L / Stopwatch.Frequency);
        }
        double elapsed = sampling.Elapsed.TotalSeconds;
        if (elapsed >= 1) {
            log.WriteLine(String.Format(CultureInfo.InvariantCulture, "WINDOW-FRAMES {0} {1:F3} {2}",
                                       frames, elapsed, seen));
            frames = 0;
            sampling.Restart();
        }
    }

    private int Run(Application app)
    {
        string token = Guid.NewGuid().ToString("N");
        using (var shared = WsaDirectFrame.Create(token)) {
            if (nativeChild == null)
                shared.EnableSoftwareFrames();
            if (nativeChild != null) {
                window.Loaded += (sender, eventArgs) => {
                    shared.NativeWindow = nativeChild.Handle;
                    log.WriteLine("VULKAN-WINDOW {0:X}", nativeChild.Handle.ToInt64());
                };
                window.Closing += (sender, eventArgs) => shared.NativeWindow = IntPtr.Zero;
            }
            bool cachedApp = keepGuestFiles && !component.StartsWith("settings:", StringComparison.Ordinal);
#if WSA_GUEST_LAUNCH
            bool guestLaunch = cachedApp;
#else
            // A cached helper can still implement the original four-argument protocol.
            bool guestLaunch = false;
#endif
#if WSA_RUNTIME
            if (loading != null) {
                // Let the native swapchain render at its final size while the
                // loading window remains the only visible surface.
                window.ShowActivated=false;
                window.SourceInitialized += delegate { Cloak(true); };
            }
            if (cachedApp) {
                string package = component.Substring(0, component.IndexOf('/'));
                var interop = new WindowInteropHelper(window);
                window.SourceInitialized += (sender, e) => WsaAppWindows.Mark(interop.Handle, package, true);
                window.Closing += (sender, e) => WsaAppWindows.Mark(interop.Handle, package, false);
            }
#endif
            if (keepGuestFiles) {
                window.Show();
                window.UpdateLayout();
                int width, height;
                if (MeasureGuest(out width, out height)) {
                    targetWidth = width;
                    targetHeight = height;
                }
                log.WriteLine("INITIAL-SIZE {0} {1}", targetWidth, targetHeight);
            }
            var args = "shell -T CLASSPATH=" + guestPath + "/DirectDisplay.jar app_process /system/bin WsaDirectDisplay " +
                guestPath + "/libwsadirect.so " + token + " " + targetWidth + " " + targetHeight +
                (guestLaunch ? " '" + component + "'" : "");
            var start = AdbCommand(args);
            start.RedirectStandardInput = start.RedirectStandardOutput = start.RedirectStandardError = true;
            using (guest = Process.Start(start)) {
                guest.Exited += (sender, e) => window.Dispatcher.BeginInvoke(new Action(() => {
                    if (!closing)
                        window.Close();
                }));
                guest.EnableRaisingEvents = true;
                guest.StandardInput.AutoFlush = true;
                guest.OutputDataReceived += (sender, e) => {
                    if (e.Data == null)
                        return;
                    log.WriteLine(e.Data);
                    var ready = Regex.Match(e.Data, @"^READY ([0-9]+) ");
                    if (ready.Success) {
                        log.WriteLine("DISPLAY-READY {0} ms", startup.ElapsedMilliseconds);
                        int id = Int32.Parse(ready.Groups[1].Value, CultureInfo.InvariantCulture);
                        window.Dispatcher.BeginInvoke(new Action(() => {
                            display = id;
                            if (window.WindowState == WindowState.Minimized) WriteGuest("pause");
                            QueueResize();
                        }));
                        if (!guestLaunch) Launch(id);
                    } else if (guestLaunch && e.Data.StartsWith("LAUNCH-RETRY ", StringComparison.Ordinal)) {
                        int retryId;
                        if (Int32.TryParse(e.Data.Substring(13), out retryId) && retryId > 0) Launch(retryId);
                    }
                };
                guest.ErrorDataReceived += (sender, e) => {
                    if (e.Data != null)
                        log.WriteLine(e.Data);
                };
                guest.BeginOutputReadLine();
                guest.BeginErrorReadLine();
                EventHandler render = (sender, e) => Render(shared);
                // Native presentation runs on the renderer thread. Do not
                // schedule WPF draws just to poll a frame counter at vsync.
                var monitor = new DispatcherTimer(DispatcherPriority.Background) {
                    Interval=TimeSpan.FromMilliseconds(16)
                };
                monitor.Tick += (sender, e) => {
                    Render(shared);
                    if (!startup.IsRunning && monitor.Interval.TotalMilliseconds < 100)
                        monitor.Interval=TimeSpan.FromMilliseconds(100);
                    if (!useNativeWindow) {
                        monitor.Stop();
                        CompositionTarget.Rendering += render;
                    }
                };
                if (useNativeWindow)
                    monitor.Start();
                else
                    CompositionTarget.Rendering += render;
                try {
                    return keepGuestFiles ? app.Run() : app.Run(window);
                } finally {
                    monitor.Stop();
                    CompositionTarget.Rendering -= render;
                    guest.StandardInput.Close();
                    if (!guest.WaitForExit(5000))
                        guest.Kill();
                    guest.WaitForExit();
                    if (!keepGuestFiles)
                    using (var cleanup = Process.Start(AdbCommand("shell rm -f " + guestPath + "/DirectDisplay.jar " + guestPath + "/libwsadirect.so; rmdir " + guestPath))) {
                        if (!cleanup.WaitForExit(2500))
                            cleanup.Kill();
                    }
                }
            }
        }
    }

    [STAThread]
    internal static int Main(string[] args)
    {
        bool handoff=false;
#if WSA_RUNTIME
        handoff=args.Length==10 && args[8]=="--handoff" && Regex.IsMatch(args[9],@"\A[0-9a-f]{32}\z");
#endif
        if ((args.Length != 6 && ((args.Length != 8 && !handoff) || args[6] != "--cached")) ||
            !Regex.IsMatch(args[1], @"^127\.0\.0\.1:[0-9]{4,5}$") ||
            !Regex.IsMatch(args[2], @"^/data/local/tmp/wsa-direct-[0-9a-f]{32}$") ||
            !Regex.IsMatch(args[3], @"\A(?:[A-Za-z][A-Za-z0-9_.]+/[A-Za-z0-9_.$]+|settings:(?:developer|privacy|legal|details:[A-Za-z][A-Za-z0-9_.]+))\z"))
            return 2;
        using (var stream = new StreamWriter(args[5]) { AutoFlush=true }) {
            var log = TextWriter.Synchronized(stream);
            log.WriteLine("VIEWER-PID {0}",Process.GetCurrentProcess().Id);
            try {
                var client = new WsaDirectWindow(args[0], args[1], args[2], args[3], args[4], log);
                client.keepGuestFiles = args.Length >= 8;
                if (client.keepGuestFiles && !Int64.TryParse(args[7], out client.clientStarted)) return 2;
#if WSA_RUNTIME
                if (handoff) {
                    using (var loading=new WsaLaunchHandoff(args[9])) {
                        if (loading.Cancelled) return 0;
                        client.loading=loading;
                        return client.Run(new Application());
                    }
                }
#endif
                return client.Run(new Application());
            } catch (Exception ex) {
                log.WriteLine(ex);
                return 1;
            }
        }
    }
}
