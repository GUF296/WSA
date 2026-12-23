// SPDX-License-Identifier: BSD-2-Clause-Patent
using System;
using System.IO;
using System.Globalization;
using System.Runtime.InteropServices;
using System.Threading;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Controls.Primitives;
using System.Windows.Media;
using System.Windows.Media.Imaging;
using System.Windows.Threading;
using Microsoft.Win32.SafeHandles;

internal sealed class WsaWindow
{
    private const int Width = 800, Height = 480, Stride = Width * 4;
    private const uint Status = 0x22600c, Frame = 0x226010, Serial = 0x226018;
    private readonly byte[] serial = new byte[32768];
    private readonly byte[] state = new byte[24], pixels = new byte[Stride * Height];
    private readonly string devicePath;
    private uint lastFrame;

    private WsaWindow(bool vulkan)
    {
        devicePath = vulkan ? @"\\.\PianoGunyahRmProbeGpu" : @"\\.\PianoGunyahRmProbeLive";
    }

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    private static extern SafeFileHandle CreateFile(string name, uint access, uint share, IntPtr security,
                                                     uint disposition, uint flags, IntPtr template);
    [DllImport("kernel32.dll", SetLastError = true)]
    private static extern bool DeviceIoControl(SafeFileHandle handle, uint code, IntPtr input,
        uint inputSize, [Out] byte[] output, uint outputSize, out uint received, IntPtr overlapped);

    private static bool Read(SafeFileHandle handle, uint code, byte[] output)
    {
        uint received;
        return DeviceIoControl(handle, code, IntPtr.Zero, 0, output, (uint)output.Length,
                               out received, IntPtr.Zero) && received == output.Length;
    }

    private bool Poll(out bool active)
    {
        active = false;
        using (var device = CreateFile(devicePath, 0x80000000U, 3,
                                       IntPtr.Zero, 3, 0, IntPtr.Zero)) {
            if (device.IsInvalid || !Read(device, Status, state) || BitConverter.ToUInt32(state, 0) != 1)
                return false;
            active = BitConverter.ToUInt32(state, 4) != 0;
            if (!active) {
                lastFrame = 0;
                return false;
            }
            uint frame = BitConverter.ToUInt32(state, 16);
            if (frame == 0 || frame == lastFrame || !Read(device, Frame, pixels))
                return false;
            lastFrame = frame;
            return true;
        }
    }

    private void RecordSerial(string path)
    {
        using (var device = CreateFile(devicePath, 0x80000000U, 3,
                                       IntPtr.Zero, 3, 0, IntPtr.Zero)) {
            uint received;
            if (!device.IsInvalid &&
                DeviceIoControl(device, Serial, IntPtr.Zero, 0, serial, (uint)serial.Length,
                                out received, IntPtr.Zero) && received > 0) {
                using (var output = File.Create(path))
                    output.Write(serial, 0, (int)received);
            }
        }
    }

    private int Record(string path)
    {
        bool captured = false;
        DateTime deadline = DateTime.UtcNow.AddMinutes(6), nextSave = DateTime.MinValue;
        string log = Path.ChangeExtension(path, ".live-serial.txt");
        DateTime nextSerial = DateTime.MinValue;
        while (DateTime.UtcNow < deadline) {
            if (DateTime.UtcNow >= nextSerial) {
                RecordSerial(log);
                nextSerial = DateTime.UtcNow.AddSeconds(2);
            }
            bool active = false;
            if (DateTime.UtcNow >= nextSave && Poll(out active)) {
                var source = BitmapSource.Create(Width, Height, 96, 96, PixelFormats.Bgr32,
                                                 null, pixels, Stride);
                var png = new PngBitmapEncoder();
                png.Frames.Add(BitmapFrame.Create(source));
                string temp = path + ".tmp";
                using (var output = File.Create(temp))
                    png.Save(output);
                if (File.Exists(path))
                    File.Replace(temp, path, null);
                else
                    File.Move(temp, path);
                nextSave = DateTime.UtcNow.AddSeconds(2);
                captured = true;
            } else if (DateTime.UtcNow >= nextSave) {
                if (captured && !active)
                    break;
            }
            Thread.Sleep(200);
        }
        return captured ? 0 : 1;
    }

    private static Brush Color(byte r, byte g, byte b)
    {
        return new SolidColorBrush(System.Windows.Media.Color.FromRgb(r, g, b));
    }

    private static Button NavigationButton(string label, string description, Action clicked)
    {
        var button = new Button { Content = label, ToolTip = description, Padding = new Thickness(12, 5, 12, 5),
                                  MinHeight = 34, Margin = new Thickness(4, 0, 4, 0), Focusable = false };
        button.Click += (sender, e) => clicked();
        return button;
    }

    private void Run(string adb, int adbServer, int adbPort)
    {
        var app = new Application();
        string spacing = Path.Combine(AppDomain.CurrentDomain.BaseDirectory, "WsaWslSpacing.xaml");
        if (File.Exists(spacing))
            app.Resources.MergedDictionaries.Add(new ResourceDictionary { Source = new Uri(spacing) });

        WsaInputChannel connection = string.IsNullOrWhiteSpace(adb) ? null :
            new WsaInputChannel(adb, adbServer, adbPort, Width, Height);
        WsaWindowInput controls = null;
        var bitmap = new WriteableBitmap(Width, Height, 96, 96, PixelFormats.Bgr32, null);
        var image = new Image { Source = bitmap, Stretch = Stretch.Uniform, UseLayoutRounding = true,
                                SnapsToDevicePixels = true };
        RenderOptions.SetBitmapScalingMode(image, BitmapScalingMode.NearestNeighbor);
        System.Windows.Automation.AutomationProperties.SetName(image, "Android 画面");
        var notice = new TextBlock { Text = "正在启动 Android", Foreground = Brushes.Gainsboro,
                                    VerticalAlignment = VerticalAlignment.Center,
                                    HorizontalAlignment = HorizontalAlignment.Center, FontSize = 15,
                                    IsHitTestVisible = false };
        var display = new Grid { Background = Color(16, 20, 24), ClipToBounds = true };
        display.Children.Add(image);
        display.Children.Add(notice);
        var screen = new Border { Child = display, Background = display.Background, CornerRadius = new CornerRadius(8),
                                  Padding = new Thickness(1) };
        screen.SetResourceReference(FrameworkElement.MarginProperty, "MediumLeftRightMargin");

        var layout = new DockPanel { Background = Color(241, 244, 247), LastChildFill = true };
        var toolbar = new DockPanel { LastChildFill = false, Margin = new Thickness(24, 12, 24, 12) };
        DockPanel.SetDock(toolbar, Dock.Top);
        layout.Children.Add(toolbar);
        var title = new TextBlock { Text = "Android", FontSize = 21, FontWeight = FontWeights.SemiBold,
                                    VerticalAlignment = VerticalAlignment.Center, Foreground = Color(22, 35, 47) };
        DockPanel.SetDock(title, Dock.Left);
        toolbar.Children.Add(title);

        var actions = new StackPanel { Orientation = Orientation.Horizontal, VerticalAlignment = VerticalAlignment.Center };
        DockPanel.SetDock(actions, Dock.Right);
        toolbar.Children.Add(actions);
        var back = NavigationButton("返回", "返回 Android 上一页", () => { if (controls != null) controls.AndroidKey(158); });
        var home = NavigationButton("主屏幕", "打开 Android 主屏幕", () => { if (controls != null) controls.AndroidKey(172); });
        var recent = NavigationButton("最近任务", "显示 Android 最近使用的应用", () => { if (controls != null) controls.AndroidKey(580); });
        actions.Children.Add(back);
        actions.Children.Add(home);
        actions.Children.Add(recent);
        var capture = new ToggleButton { Content = "捕获鼠标", ToolTip = "使用 Android 鼠标。按 Esc 返回直接点击。",
            Padding = new Thickness(12, 5, 12, 5), Margin = new Thickness(4, 0, 0, 0), MinHeight = 34,
            Focusable = false };
        actions.Children.Add(capture);

        var state = new TextBlock { Foreground = Color(52, 70, 82), VerticalAlignment = VerticalAlignment.Center };
        var hint = new TextBlock { Text = "点击画面把键盘焦点交给 Android",
                                  Foreground = Color(72, 89, 100), VerticalAlignment = VerticalAlignment.Center };
        var statusbar = new DockPanel { Margin = new Thickness(24, 9, 24, 9), LastChildFill = false };
        DockPanel.SetDock(state, Dock.Left);
        DockPanel.SetDock(hint, Dock.Right);
        statusbar.Children.Add(state);
        statusbar.Children.Add(hint);
        DockPanel.SetDock(statusbar, Dock.Bottom);
        layout.Children.Add(statusbar);
        layout.Children.Add(screen);

        var window = new Window { Title = "WSA", Width = 1000, Height = 650, MinWidth = 620,
                                  MinHeight = 360, WindowStartupLocation = WindowStartupLocation.CenterScreen,
                                  Content = layout, UseLayoutRounding = true, FontFamily = new FontFamily("Segoe UI"),
                                  Background = layout.Background };
        if (connection != null)
            controls = new WsaWindowInput(window, image, capture, connection, Width, Height);
        var timer = new DispatcherTimer { Interval = TimeSpan.FromMilliseconds(33) };
        bool started = false;
        timer.Tick += (sender, args) => {
            bool active;
            if (Poll(out active)) {
                bitmap.WritePixels(new Int32Rect(0, 0, Width, Height), pixels, Stride, 0);
                notice.Visibility = Visibility.Collapsed;
                started = true;
            } else if (!active) {
                notice.Text = started ? "Android 已停止" : "正在启动 Android";
                notice.Visibility = Visibility.Visible;
            }

            bool input = active && connection != null && connection.Ready;
            back.IsEnabled = home.IsEnabled = recent.IsEnabled = capture.IsEnabled = input;
            state.Text = !active ? "Gunyah  ·  等待虚拟机" : connection == null ? "Gunyah  ·  画面已连接" :
                input ? "Gunyah  ·  输入已连接" : "Gunyah  ·  正在连接输入";
            state.ToolTip = connection == null ? null : connection.Failure;
            hint.Text = capture.IsChecked == true ? "已捕获鼠标，按 Esc 释放" : "点击画面把键盘焦点交给 Android";
            if (controls != null)
                controls.Refresh();
        };
        bool closing = false, canClose = false;
        window.Closing += (sender, args) => {
            if (canClose || connection == null || !connection.Ready)
                return;
            args.Cancel = true;
            if (closing)
                return;
            closing = true;
            controls.ReleaseControls();
            var shutdown = new Thread(() => {
                try {
                    connection.ShutdownGuest();
                } catch (System.ComponentModel.Win32Exception) {
                    // The viewer watchdog also stops an abandoned guest.
                } catch (InvalidOperationException) {
                    // ADB exited while conveying the request.
                } finally {
                    window.Dispatcher.BeginInvoke(new Action(() => {
                        canClose = true;
                        window.Close();
                    }));
                }
            }) { IsBackground = true };
            shutdown.Start();
        };
        window.Closed += (sender, args) => {
            timer.Stop();
            if (controls != null)
                controls.ReleaseControls();
            if (connection != null)
                connection.Dispose();
        };
        timer.Start();
        app.Run(window);
    }

    private void KeepAlive()
    {
        while (true) {
            using (var device = CreateFile(devicePath, 0x80000000U, 3,
                                           IntPtr.Zero, 3, 0, IntPtr.Zero)) {
                if (!device.IsInvalid)
                    Read(device, Status, state);
            }
            Thread.Sleep(750);
        }
    }

    [STAThread]
    private static void Main(string[] args)
    {
        bool vulkan = args.Length > 0 && args[0] == "--gpu-probe";
        if (vulkan)
            args = Array.FindAll(args, arg => arg != "--gpu-probe");
        var viewer = new WsaWindow(vulkan);
        int server, port;
        if (args.Length == 2 && args[0] == "--capture") {
            Environment.ExitCode = viewer.Record(Path.GetFullPath(args[1]));
        } else if (args.Length == 1 && args[0] == "--keep-alive") {
            viewer.KeepAlive();
        } else if (args.Length == 4 && args[0] == "--input" &&
                   int.TryParse(args[2], NumberStyles.None, CultureInfo.InvariantCulture, out server) &&
                   int.TryParse(args[3], NumberStyles.None, CultureInfo.InvariantCulture, out port)) {
            viewer.Run(args[1], server, port);
        } else if (args.Length == 0) {
            viewer.Run(null, 0, 0);
        }
    }
}
