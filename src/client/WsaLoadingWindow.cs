// SPDX-License-Identifier: BSD-2-Clause-Patent
using System;
using System.Numerics;
using System.Runtime.InteropServices;
using System.Reflection;
using System.Threading;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Interop;
using System.Windows.Media;
using System.Windows.Media.Animation;
using System.Windows.Media.Effects;
using System.Windows.Threading;
using Windows.ApplicationModel.Resources;
using Windows.UI.Composition;
using Windows.UI.Composition.Desktop;
using Windows.UI.ViewManagement;
using WpfColor = System.Windows.Media.Color;

// WsaClient 2407's app loading window is distinct from the package activation bitmap.
internal sealed class WsaLoadingWindow : IDisposable
{
    [StructLayout(LayoutKind.Sequential)]
    struct Options { internal int Size, ThreadType, Apartment; }
    [DllImport("CoreMessaging.dll")]
    static extern int CreateDispatcherQueueController(Options options, out IntPtr controller);
    [DllImport("user32.dll")] static extern uint GetDpiForWindow(IntPtr window);
    [DllImport("user32.dll")] static extern int GetSystemMetricsForDpi(int index, uint dpi);
    [DllImport("user32.dll",EntryPoint="GetWindowLongW")] static extern int GetWindowLong(IntPtr hwnd,int index);
    [DllImport("user32.dll",EntryPoint="SetWindowLongW")] static extern int SetWindowLong(IntPtr hwnd,int index,int value);
    [DllImport("user32.dll")] static extern bool SetWindowPos(IntPtr hwnd,IntPtr after,int x,int y,int w,int h,uint flags);
    [DllImport("dwmapi.dll")] static extern int DwmSetWindowAttribute(IntPtr hwnd, int attribute, ref int value, int size);
    [ComImport, Guid("29E691FA-4567-4DCA-B319-D0F207EB6807"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
    interface ICompositorDesktopInterop
    {
        void CreateDesktopWindowTarget(IntPtr hwnd, [MarshalAs(UnmanagedType.Bool)] bool topmost, out IntPtr target);
    }

    readonly Window window;
    readonly Canvas surface;
    readonly Image logo;
    readonly TextBlock status;
    readonly object accent;
    readonly object foregroundColor;
    readonly string key;
    readonly int dark;
    IntPtr controller, hwnd;
    Compositor compositor;
    DesktopWindowTarget target;
    Border fallback;
    uint layoutDpi;
    double lastWidth, lastHeight;

    static byte ColorByte(object color, string name)
    {
        return Convert.ToByte(color.GetType().GetProperty(name, BindingFlags.Instance | BindingFlags.Public).GetValue(color, null));
    }

    static SolidColorBrush Brush(object color)
    {
        return new SolidColorBrush(WpfColor.FromArgb(ColorByte(color,"A"),ColorByte(color,"R"),
            ColorByte(color,"G"),ColorByte(color,"B")));
    }

    [DllImport("kernel32.dll", CharSet=CharSet.Unicode, ExactSpelling=true)]
    static extern int GetCurrentPackageFullName(ref uint length, IntPtr name);

    static string Resource(string name, string fallback)
    {
        // Standalone validation hosts have no PRI. In some Windows builds
        // initializing MRT without package identity terminates the process
        // before managed code can catch the exception.
        uint length = 0;
        const int InsufficientBuffer = 122;
        if (GetCurrentPackageFullName(ref length, IntPtr.Zero) != InsufficientBuffer || length == 0)
            return fallback;
        try {
            string text = ResourceLoader.GetForViewIndependentUse().GetString(name);
            if (!String.IsNullOrWhiteSpace(text)) return text;
        } catch (Exception) { /* Standalone builds have no package resource map. */ }
        return fallback;
    }

    WsaLoadingWindow(string appName, string package, string launchKey)
    {
        key = "loading." + launchKey;
        var settings = new UISettings();
        var background = settings.GetColorValue(UIColorType.Background);
        var foreground = settings.GetColorValue(UIColorType.Foreground);
        foregroundColor = foreground;
        accent = settings.GetColorValue(UIColorType.Accent);
        dark = ColorByte(background,"R") < ColorByte(foreground,"R") ? 1 : 0;
        surface = new Canvas { Background = Brush(background), Width=604, Height=310, ClipToBounds=true };
        window = new Window {
            Title = String.IsNullOrEmpty(appName)
                ? Resource("WsaDisplayName", "Windows Subsystem for Android™")
                : Resource("LoadingWindowTitleTemplate", "Loading %1").Replace("%1", appName),
            WindowStyle=WindowStyle.SingleBorderWindow, ResizeMode=ResizeMode.CanResize,
            SizeToContent=SizeToContent.WidthAndHeight, WindowStartupLocation=WindowStartupLocation.CenterScreen,
            Content=surface, Background=surface.Background, ShowInTaskbar=true,
            Topmost=WsaAppWindows.SettingsInFront()
        };
        // Protocol activation may leave Settings above the new window.
        // Promote only our own Settings launch, and only through the first paint.
        window.ContentRendered += delegate {
            if (window.Topmost) { window.Activate(); window.Topmost=false; }
        };
        logo = new Image {
            Source=WsaWindowBrand.Apply(window,package), Stretch=Stretch.Uniform,
            Effect=new DropShadowEffect { BlurRadius=5, ShadowDepth=1, Direction=270, Opacity=.4 }
        };
        RenderOptions.SetBitmapScalingMode(logo,BitmapScalingMode.HighQuality);
        status = new TextBlock {
            Text=Resource("SplashScreenSubtitle", "Starting Windows Subsystem for Android™..."),
            Foreground=Brush(foreground), FontFamily=new FontFamily("Segoe UI"),
            FontSize=SystemFonts.CaptionFontSize, FontWeight=SystemFonts.CaptionFontWeight,
            SnapsToDevicePixels=true, TextTrimming=TextTrimming.CharacterEllipsis
        };
        TextOptions.SetTextFormattingMode(status,TextFormattingMode.Ideal);
        surface.Children.Add(logo);
        surface.Children.Add(status);
        window.SourceInitialized += delegate {
            hwnd = new WindowInteropHelper(window).Handle;
            // Keep WS_THICKFRAME so DWM uses its regular 31-DIP caption and
            // native icon inset. ResizeMode.NoResize changes both by 7 DIPs.
            const int Style=-16, MinMaxBoxes=0x30000;
            SetWindowLong(hwnd,Style,GetWindowLong(hwnd,Style) & ~MinMaxBoxes);
            SetWindowPos(hwnd,IntPtr.Zero,0,0,0,0,0x37); // FRAMECHANGED, no move, size, activation or z-order
            HwndSource.FromHwnd(hwnd).AddHook(LoadingChrome);
            WsaAppWindows.Mark(hwnd,key,true);
            int mode = dark;
            DwmSetWindowAttribute(hwnd,20,ref mode,4);
            try {
                Marshal.ThrowExceptionForHR(CreateDispatcherQueueController(
                    new Options { Size=12, ThreadType=2, Apartment=2 }, out controller));
                compositor = new Compositor();
                IntPtr ptr;
                ((ICompositorDesktopInterop)(object)compositor).CreateDesktopWindowTarget(hwnd,true,out ptr);
                try { target=(DesktopWindowTarget)Marshal.GetObjectForIUnknown(ptr); }
                finally { Marshal.Release(ptr); }
            } catch (Exception e) { ReleaseTarget(e); }
        };
        surface.Loaded += delegate { Layout(); };
        surface.SizeChanged += delegate { Layout(); };
        window.DpiChanged += delegate { window.Dispatcher.BeginInvoke(new Action(Layout)); };
        window.Closing += delegate { WsaAppWindows.Mark(hwnd,key,false); };
    }

    static IntPtr LoadingChrome(IntPtr hwnd,int message,IntPtr wp,IntPtr lp,ref bool handled)
    {
        // Ignore SC_SIZE and SC_MAXIMIZE while preserving native dragging, the
        // system menu, high-DPI layout and normal non-client accessibility.
        if (message==0x0112) {
            long command=wp.ToInt64() & 0xfff0;
            if (command==0xf000 || command==0xf030) handled=true;
        }
        return IntPtr.Zero;
    }

    void Layout()
    {
        if (hwnd == IntPtr.Zero || surface.ActualWidth <= 0 || surface.ActualHeight <= 0) return;
        uint dpi = GetDpiForWindow(hwnd);
        double width=surface.ActualWidth, height=surface.ActualHeight;
        if (dpi == layoutDpi && width == lastWidth && height == lastHeight) return;
        layoutDpi=dpi; lastWidth=width; lastHeight=height;
        double scale=dpi/96.0, sx=width/620, sy=height/349;
        // A regular caption plus the resize frame is 31 DIPs at 96 DPI but
        // only 29 DIPs on a 192-DPI desktop. Keep the artwork at the same
        // visual offset from the outer edge without drawing our own chrome.
        double caption=GetSystemMetricsForDpi(4,dpi)/scale;
        double frame=(GetSystemMetricsForDpi(33,dpi)+GetSystemMetricsForDpi(92,dpi))/scale;
        double inset=Math.Max(0,31-caption-frame);
        surface.Margin=new Thickness(0,inset,0,0);
        double side=72*sx, top=(height-side-caption)/2;
        logo.Width=logo.Height=side;
        Canvas.SetLeft(logo,(width-side)/2);
        Canvas.SetTop(logo,top);
        Canvas.SetLeft(status,15*sx);
        Canvas.SetBottom(status,12*sy);
        status.Width=width-30*sx;
        double left=(width-146*sx)/2, y=top+side+48*sy;
        if (target != null) {
            try {
                DrawTrack((float)(left*scale),(float)((y+inset)*scale),(float)(sx*scale),(float)(sy*scale));
                return;
            } catch (Exception e) { ReleaseTarget(e); }
        }
        DrawFallback(left,y,sx,sy);
    }

    CompositionColorBrush CompositionBrush(object color)
    {
        var method = compositor.GetType().GetMethod("CreateColorBrush", BindingFlags.Instance | BindingFlags.Public,
            null, new[] { color.GetType() }, null);
        if (method == null) throw new MissingMethodException("CreateColorBrush");
        return (CompositionColorBrush)method.Invoke(compositor, new[] { color });
    }

    ShapeVisual Pill(float width, float height, object color)
    {
        var geometry = compositor.CreateRoundedRectangleGeometry();
        geometry.Size = new Vector2(width,height);
        geometry.CornerRadius = new Vector2(height/2);
        var shape = compositor.CreateSpriteShape(geometry);
        shape.FillBrush = CompositionBrush(color);
        var visual = compositor.CreateShapeVisual();
        visual.Size = geometry.Size;
        visual.Shapes.Add(shape);
        return visual;
    }

    void DrawTrack(float x, float y, float sx, float sy)
    {
        // All composition coordinates are physical pixels. Convert from DIPs once.
        var root = compositor.CreateContainerVisual();
        root.Offset = new Vector3(x,y,0);
        root.Size = new Vector2(146*sx,3*sy);
        root.Clip = compositor.CreateInsetClip();
        root.Children.InsertAtBottom(Pill(146*sx,3*sy,foregroundColor));
        var band = Pill(50*sx,3*sy,accent);
        root.Children.InsertAtTop(band);
        var motion = compositor.CreateVector3KeyFrameAnimation();
        motion.Duration = TimeSpan.FromTicks(10000000);
        motion.IterationBehavior = AnimationIterationBehavior.Forever;
        motion.InsertKeyFrame(0,new Vector3(-50*sx,0,0));
        motion.InsertKeyFrame(.5f,new Vector3(50*sx,0,0),
            compositor.CreateCubicBezierEasingFunction(new Vector2(.5f,0),new Vector2(1,1)));
        motion.InsertKeyFrame(1,new Vector3(146*sx,0,0),
            compositor.CreateCubicBezierEasingFunction(new Vector2(0,0),new Vector2(.5f,1)));
        band.StartAnimation("Offset",motion);
        target.Root=root;
    }

    void DrawFallback(double x,double y,double sx,double sy)
    {
        if (fallback != null) surface.Children.Remove(fallback);
        var transform = new TranslateTransform();
        var band = new Border { Background=Brush(accent), Width=50*sx, Height=3*sy,
            RenderTransform=transform, HorizontalAlignment=HorizontalAlignment.Left, CornerRadius=new CornerRadius(1.5*sy) };
        fallback = new Border { Width=146*sx, Height=3*sy, Child=band, Background=Brushes.LightGray,
            CornerRadius=new CornerRadius(1.5*sy), ClipToBounds=true };
        Canvas.SetLeft(fallback,x); Canvas.SetTop(fallback,y);
        surface.Children.Add(fallback);
        var motion=new DoubleAnimationUsingKeyFrames { Duration=TimeSpan.FromSeconds(1), RepeatBehavior=RepeatBehavior.Forever };
        motion.KeyFrames.Add(new DiscreteDoubleKeyFrame(-50*sx,TimeSpan.Zero));
        motion.KeyFrames.Add(new SplineDoubleKeyFrame(50*sx,TimeSpan.FromMilliseconds(500),new KeySpline(.5,0,1,1)));
        motion.KeyFrames.Add(new SplineDoubleKeyFrame(146*sx,TimeSpan.FromSeconds(1),new KeySpline(0,0,.5,1)));
        transform.BeginAnimation(TranslateTransform.XProperty,motion);
    }

    void ReleaseTarget(Exception error)
    {
        if (error != null) System.Diagnostics.Trace.WriteLine("Loading animation fallback: " + error);
        if (target != null) { target.Root=null; target.Dispose(); target=null; }
        if (compositor != null) { compositor.Dispose(); compositor=null; }
        if (controller != IntPtr.Zero) { Marshal.Release(controller); controller=IntPtr.Zero; }
    }

    public void Dispose() { ReleaseTarget(null); }

    internal static int Run(string title,string package,string launchKey,Func<CancellationToken,int> action)
    {
        bool created;
        using (var gate=new Mutex(false,@"Local\WSA.Loading."+launchKey,out created)) {
            if (!created) { WsaAppWindows.Find("loading."+launchKey,false); return 0; }
            return Show(title,package,launchKey,action);
        }
    }

    static int Show(string title,string package,string launchKey,Func<CancellationToken,int> action)
    {
        var app=new Application { ShutdownMode=ShutdownMode.OnMainWindowClose };
        using (var loading=new WsaLoadingWindow(title,package,launchKey)) {
            var cancel=new CancellationTokenSource();
            var window=loading.window;
            int result=1;
            var worker=new Thread(() => {
                Exception failure=null;
                try { result=action(cancel.Token); }
                catch (OperationCanceledException error) {
                    // Cancellation caused by closing this window is silent.
                    // A declined UAC request is an action failure and must be
                    // visible instead of leaving a blank or waiting splash.
                    if (cancel.IsCancellationRequested) result=0;
                    else failure=error;
                }
                catch (Exception e) { failure=e; }
                if (cancel.IsCancellationRequested) return;
                window.Dispatcher.BeginInvoke(new Action(() => {
                    if (cancel.IsCancellationRequested) return;
                    if (failure == null) { window.Close(); return; }
                    loading.ReleaseTarget(null);
                    if (loading.fallback != null) loading.fallback.Visibility=Visibility.Hidden;
                    loading.status.Text=failure.Message;
                    loading.status.ToolTip=failure.Message;
                    loading.status.TextWrapping=TextWrapping.Wrap;
                    loading.status.MaxHeight=80;
                    loading.status.Foreground=loading.dark==0 ? Brushes.DarkRed : Brushes.Salmon;
                    var timer=new DispatcherTimer { Interval=TimeSpan.FromSeconds(8) };
                    timer.Tick += delegate { timer.Stop(); window.Close(); };
                    timer.Start();
                }));
            }) { IsBackground=true };
            window.Closed += delegate { cancel.Cancel(); if (result==1 && worker.IsAlive) result=0; };
            // The HWND and animation must exist before ADB, disk or elevation work.
            window.Loaded += delegate { worker.Start(); };
            app.Run(window);
            return result;
        }
    }
}
