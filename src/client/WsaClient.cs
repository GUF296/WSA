// SPDX-License-Identifier: BSD-2-Clause-Patent
// Unprivileged client. Never elevate this program or load an executable from the catalog.
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Reflection;
using System.Runtime.InteropServices;
using System.ServiceProcess;
using System.Text;
using System.Text.RegularExpressions;
using System.Threading;
using TimeoutException = System.TimeoutException;
using System.Web.Script.Serialization;
[assembly: AssemblyTitle("Windows Subsystem for Android")]
[assembly: AssemblyProduct("Windows Subsystem for Android")]

internal static class WsaClient
{
    const string Package = @"[A-Za-z][A-Za-z0-9_]*(?:\.[A-Za-z][A-Za-z0-9_]*)+";
    static readonly string Root = AppDomain.CurrentDomain.BaseDirectory;
    static readonly string Adb = Path.Combine(Root, "Platform-Tools", "adb.exe");
    static readonly string Cache = "/data/local/tmp/wsa-direct-" + GuestBuild.Id;
    static readonly string State = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "WSA", "AppRuns");
    static readonly long Started = Stopwatch.GetTimestamp();
    static readonly Stopwatch Clock = Stopwatch.StartNew();
    static string serial = "127.0.0.1:15555";

    [DllImport("kernel32.dll", CharSet=CharSet.Unicode)]
    static extern int GetCurrentPackageFamilyName(ref uint length, StringBuilder value);
    [DllImport("user32.dll")] static extern bool AllowSetForegroundWindow(int processId);

    static string Quote(string value)
    {
        if (value.Length == 0 || value.IndexOfAny(new[] {'"', '\r', '\n', '\0'}) >= 0 || value.EndsWith("\\"))
            throw new ArgumentException("Invalid argument.");
        return "\"" + value + "\"";
    }

    static string Run(string command, int timeout)
    {
        var start = new ProcessStartInfo(Adb, "-P 15037 -s " + serial + " " + command) {
            UseShellExecute=false, CreateNoWindow=true, WorkingDirectory=Root,
            RedirectStandardError=true, RedirectStandardOutput=true,
            StandardOutputEncoding=Encoding.UTF8, StandardErrorEncoding=Encoding.UTF8
        };
        using (var p = Process.Start(start)) {
            var output = p.StandardOutput.ReadToEndAsync();
            var error = p.StandardError.ReadToEndAsync();
            if (!p.WaitForExit(timeout)) {
                try { p.Kill(); } catch (InvalidOperationException) {}
                throw new TimeoutException("Android did not respond within the time limit.");
            }
            if (!System.Threading.Tasks.Task.WaitAll(new System.Threading.Tasks.Task[] {output, error}, 1500))
                throw new TimeoutException("Android transport did not close.");
            if (p.ExitCode != 0) throw new IOException(error.Result.Trim() + " " + output.Result.Trim());
            return output.Result.Replace("\r", "").Trim();
        }
    }
    static string Shell(string cmd) { return Run("shell -T " + Quote(cmd), 6000); }

    static string AdbCommand(string arguments, int timeout)
    {
        if (!File.Exists(Adb)) return String.Empty;
        var start = new ProcessStartInfo(Adb, arguments) {
            UseShellExecute=false, CreateNoWindow=true, WorkingDirectory=Root,
            RedirectStandardError=true, RedirectStandardOutput=true,
            StandardOutputEncoding=Encoding.UTF8, StandardErrorEncoding=Encoding.UTF8
        };
        using (var p = Process.Start(start)) {
            string output = p.StandardOutput.ReadToEnd();
            string error = p.StandardError.ReadToEnd();
            if (!p.WaitForExit(timeout)) {
                try { p.Kill(); } catch (InvalidOperationException) {}
                return String.Empty;
            }
            return output.Replace("\r", "") + error.Replace("\r", "");
        }
    }

    static void ConnectCandidate(string candidate)
    {
        // Connecting is idempotent and also clears an ADB server's stale
        // endpoint cache after a guest has been restarted.
        AdbCommand("-P 15037 connect " + candidate, 5000);
    }

    // One round trip for readiness, component resolution, third-party membership and cache.
    static string Query(string suffix)
    {
        // Package manager commands must wait until boot has completed.
        string cmd = "boot=$(getprop sys.boot_completed); echo boot=$boot; " +
            "[ x$boot = x1 ] || exit 0; echo renderer=$(getprop debug.hwui.renderer)" + suffix;
        // Gunyah uses the configured bridge port 15555.  The fallback 58526 is
        // kept for an older WSA bridge, but it must not become sticky during a
        // cold start or the client will wait on an endpoint that never appears.
#if WSA_OPTIMAL_TEST
        string[] candidates = { "127.0.0.1:15555" };
#else
        string[] candidates = serial == "127.0.0.1:15555"
            ? new[] { serial, "127.0.0.1:58526" }
            : new[] { serial, "127.0.0.1:15555" };
#endif
        Exception last = null;
        foreach (string candidate in candidates) {
            try {
                serial = candidate;
                ConnectCandidate(candidate);
                string result = Shell(cmd);
                if (!result.StartsWith("boot=1\n",StringComparison.Ordinal))
                    throw new InvalidOperationException("Android is still starting.");
                return result;
            } catch (Exception error) {
                serial = candidate;
                if (error is InvalidOperationException &&
                    error.Message == "Android is still starting.") throw;
                if (error is IOException &&
                    Regex.IsMatch(error.Message, "device .*not found|device offline|no devices", RegexOptions.IgnoreCase)) {
                    last = error;
                    continue;
                }
                throw;
            }
        }
        serial = "127.0.0.1:15555";
        if (last != null) throw last;
        throw new IOException("Android ADB bridge is unavailable.");
    }

    static void Upload()
    {
        string tmp = Cache + ".tmp-" + Guid.NewGuid().ToString("N");
        string cleanup = "rm -f " + tmp + "/DirectDisplay.jar " + tmp + "/libwsadirect.so; rmdir " + tmp;
        Shell("mkdir -m 700 " + tmp);
        try {
            Run("push " + Quote(Path.Combine(Root,"DirectDisplay.jar")) + " " +
                Quote(Path.Combine(Root,"libwsadirect.so")) + " " + tmp + "/", 10000);
            // Only publish a completed directory. Concurrent clients can share the winner.
            Shell("chmod 444 " + tmp + "/* && (mv -T " + tmp + " " + Cache +
                  " || (test -s " + Cache + "/DirectDisplay.jar && test -s " + Cache +
                  "/libwsadirect.so && " + cleanup.Replace("; ", " && ") + "))");
        } catch {
            try { Shell(cleanup); } catch (Exception) {}
            throw;
        }
    }

    public sealed class App { public string PackageName {get;set;} public string Title {get;set;} }
    public sealed class Catalog { public App[] Apps {get;set;} }
    static string Title(string package)
    {
        // A catalog supplies labels only. Do not use it for app membership or executable paths.
        try {
            string runtime=WsaAppWindows.RuntimeRoot();
            if (runtime==null) return package;
            string catalog = Path.Combine(runtime,"AppRuns","SettingsApps.json");
            if (!File.Exists(catalog) || new FileInfo(catalog).Length > 1048576) return package;
            var apps = new JavaScriptSerializer().Deserialize<Catalog>(File.ReadAllText(catalog));
            foreach (var app in apps.Apps) {
                if (app.PackageName == package && !String.IsNullOrWhiteSpace(app.Title) &&
                    !Regex.IsMatch(app.Title, "[\\x00-\\x1f\"\\\\]") && app.Title.Length <= 100) return app.Title;
            }
        } catch (Exception) {}
        return package;
    }

    static bool GuestReady()
    {
        try {
            Query("");
            return true;
        } catch (Exception error) {
            if (error is InvalidOperationException || error is IOException ||
                error is TimeoutException) return false;
            throw;
        }
    }

    static string ResolveDisk(string runtime)
    {
        string[] pointers = {
            Path.Combine(runtime, "WSA.vulkan.disk"),
            Path.Combine(Directory.GetParent(runtime).FullName, "WSA.vulkan.disk")
        };
        foreach (string pointer in pointers) {
            try {
                if (!File.Exists(pointer)) continue;
                string value = File.ReadAllText(pointer).Trim();
                if (value.Length == 0) continue;
                string candidate = Path.IsPathRooted(value)
                    ? value
                    : Path.GetFullPath(Path.Combine(Path.GetDirectoryName(pointer), value));
                if (File.Exists(candidate)) return candidate;
            } catch (IOException) {}
              catch (UnauthorizedAccessException) {}
              catch (ArgumentException) {}
        }
        string raw = Path.Combine(runtime, "Android.raw");
        if (File.Exists(raw)) return raw;
        return null;
    }

    static Process StartBackend(string runtime,string requestId)
    {
        string backendRoot = runtime;
        string nestedRoot = Path.Combine(runtime, "Runtime-Vulkan");
        if (!File.Exists(Path.Combine(backendRoot, "WsaGunyahHost.exe")) &&
            File.Exists(Path.Combine(nestedRoot, "WsaGunyahHost.exe")))
            backendRoot = nestedRoot;
        string host = Path.Combine(backendRoot, "WsaGunyahHost.exe");
        string displayProfiles = Path.Combine(backendRoot, "Profiles-Display");
        string profiles = Path.Combine(backendRoot, "Profiles");
        string renderer = Path.Combine(backendRoot, "Renderer", "gfxstream_backend.dll");
        string disk = ResolveDisk(runtime);
        if (File.Exists(host) && File.Exists(Path.Combine(backendRoot, "WsaAdbBridge.exe")) &&
            (Directory.Exists(displayProfiles) || Directory.Exists(profiles)) && File.Exists(renderer)) {
            // BootProfile.Load receives the runtime root and appends the
            // display/profile subdirectory itself. Passing Profiles-Display
            // here made every cold start fail before the ADB bridge existed.
            string args = "--profile-dir " + Quote(runtime) + " --cores 2 --memory-mib 4096 --display-dma" +
                          " --adb-port 15555" +
                          " --renderer " + Quote(renderer);
            if (File.Exists(disk)) args += " --disk " + Quote(disk);
            return Process.Start(new ProcessStartInfo(host, args) {
                UseShellExecute=true, Verb="runas", WindowStyle=ProcessWindowStyle.Hidden,
                WorkingDirectory=backendRoot
            });
        }
#if WSA_OPTIMAL_TEST
        string script = Path.Combine(runtime,"Start-WSADmaTest.ps1");
        string options = WsaOptimalTest.StartOptions(runtime);
#else
        string script = runtime == null ? null : Path.Combine(runtime,"Start-WSA.ps1");
        string options = "";
#endif
        if (String.IsNullOrEmpty(script) || !File.Exists(script))
            throw new InvalidOperationException("WSA runtime startup is not installed.");
        // The host launcher performs its own preflight and, only when needed,
        // starts the VM outside the package DLL search context.
        string powershell = Path.Combine(Environment.SystemDirectory,@"WindowsPowerShell\v1.0\powershell.exe");
        try {
            return Process.Start(new ProcessStartInfo(powershell,
                "-NoProfile -ExecutionPolicy Bypass -File " + Quote(script) + options + " -Background -RequestId " + requestId) {
                // Start the fixed host launcher directly. This makes UAC
                // cancellation observable by the loading window instead of
                // leaving a detached ShellExecute child behind.
                UseShellExecute=true, Verb="runas", WindowStyle=ProcessWindowStyle.Hidden,
                WorkingDirectory=runtime
            });
        } catch (System.ComponentModel.Win32Exception error) {
            if (error.NativeErrorCode == 1223)
                throw new OperationCanceledException("未确认 Windows 提权请求，Android 未启动。", error);
            throw;
        }
    }

    static bool BridgeActive()
    {
        string output = AdbCommand("-P 15037 devices", 5000);
        foreach (string line in output.Split('\n')) {
            string[] fields = line.Trim().Split('\t');
            if (fields.Length >= 2 && fields[1] == "device" &&
                (fields[0] == "127.0.0.1:15555" || fields[0] == "127.0.0.1:58526"))
                return true;
        }
        return false;
    }

    static bool HostActive()
    {
        int session = Process.GetCurrentProcess().SessionId;
        foreach (var process in Process.GetProcessesByName("WsaGunyahHost"))
            using (process) {
                try {
                    if (process.SessionId == session && !process.HasExited) return true;
                } catch (InvalidOperationException) {}
            }
        return false;
    }

    static void StopOfflineBridges()
    {
        if (BridgeActive() || HostActive()) return;
        int session = Process.GetCurrentProcess().SessionId;
        foreach (var process in Process.GetProcessesByName("WsaAdbBridge"))
            using (process) {
                try {
                    if (process.SessionId != session || process.HasExited) continue;
                    process.Kill();
                    process.WaitForExit(1500);
                } catch (InvalidOperationException) {}
                  catch (System.ComponentModel.Win32Exception) {}
            }
    }

    public sealed class GuestResult
    {
        public string Stage {get;set;}
        public string NtStatus {get;set;}
        public string CleanupNtStatus {get;set;}
        public bool? Quarantined {get;set;}
        public long? MemoryBytes {get;set;}
        public long? RunCalls {get;set;}
    }
    public sealed class BootResult { public GuestResult Guest {get;set;} public string FinishedAt {get;set;} }

    static string FindRun(string runtime,string requestId,DateTime since)
    {
        string root=Path.Combine(runtime,"Runs");
        if (!Directory.Exists(root)) return null;
        string first=since.ToLocalTime().AddSeconds(-2).ToString("yyyyMMdd-HHmmss-fff",System.Globalization.CultureInfo.InvariantCulture);
        foreach (string run in Directory.EnumerateDirectories(root,"????????-??????-???")) {
            if (String.CompareOrdinal(Path.GetFileName(run),first)<0) continue;
            string transcript=Path.Combine(run,"Launch.log");
            if (!File.Exists(transcript)) continue;
            using (var input=new FileStream(transcript,FileMode.Open,FileAccess.Read,FileShare.ReadWrite))
            using (var reader=new StreamReader(input)) {
                char[] header=new char[4096];
                int length=reader.Read(header,0,header.Length);
                if (new string(header,0,length).IndexOf(requestId,StringComparison.OrdinalIgnoreCase)>=0)
                    return Path.Combine(run,"Android.json");
            }
        }
        return null;
    }

    static string ReadFailure(string report)
    {
        if (report==null || !File.Exists(report)) return null;
        try {
            var result=new JavaScriptSerializer().Deserialize<BootResult>(File.ReadAllText(report));
            if (result==null || String.IsNullOrEmpty(result.FinishedAt)) return null;
            if (result.Guest==null || String.IsNullOrEmpty(result.Guest.Stage)) return "Android 未能完成启动。";
            if (result.Guest.NtStatus=="0x00000000" && result.Guest.Stage=="Done") return null;
            var g = result.Guest;
            if (g.Stage=="SCM assign" && g.NtStatus=="0xC0000186" && g.RunCalls==0 &&
                g.MemoryBytes.GetValueOrDefault()>0 && g.CleanupNtStatus=="0x00000000" &&
                g.Quarantined==false)
                return String.Format("Windows \u5df2\u5206\u914d {0} MiB\uff0c\u4f46 SCM \u5185\u5b58\u4ea4\u63a5\u5931\u8d25 (0xC0000186)\u3002Android \u672a\u542f\u52a8\uff0c\u5185\u5b58\u5df2\u56de\u6536\u3002", g.MemoryBytes.Value/1048576);
            return "Android 启动失败 (" + result.Guest.Stage + "  " + result.Guest.NtStatus + ")";
        } catch (ArgumentException) { return null; } // Host is still writing the JSON.
          catch (InvalidOperationException) { return null; }
    }

    static void EnsureGuest(CancellationToken cancel, bool probed = false)
    {
        if (!probed && GuestReady()) return;
        // Several shortcuts can arrive during one boot. Only one client starts it.
        using (var gate=new Mutex(false,@"Local\WSA.Android.Boot")) {
            var deadline=Stopwatch.StartNew();
            try {
                while (!gate.WaitOne(200)) {
                    cancel.ThrowIfCancellationRequested();
                    if (deadline.ElapsedMilliseconds>180000) throw new TimeoutException("等待 Android 启动超时。");
                }
            } catch (AbandonedMutexException) {}
            try {
                cancel.ThrowIfCancellationRequested();
                if (GuestReady()) return;
                string runtime=WsaAppWindows.RuntimeRoot();
                if (runtime==null) throw new InvalidOperationException("未找到 Android 运行环境。");
                string id=Guid.NewGuid().ToString("N");
                string failed=Path.Combine(runtime,"AppRuns",id+".failed"), report=null;
                DateTime since=DateTime.UtcNow;
                cancel.ThrowIfCancellationRequested();
                bool backendActive = BridgeActive() || HostActive();
                if (!backendActive) StopOfflineBridges();
                using (var launcher=backendActive ? null : StartBackend(runtime,id)) {
                    while (deadline.ElapsedMilliseconds<180000) {
                        cancel.ThrowIfCancellationRequested();
                        string error=null;
                        try {
                            if (launcher!=null && report==null) report=FindRun(runtime,id,since);
                            error=ReadFailure(report);
                            if (String.IsNullOrEmpty(error) && File.Exists(failed))
                                error=File.ReadAllText(failed).Trim();
                        } catch (IOException) { /* Retry while the host is flushing its report. */ }
                        if (!String.IsNullOrEmpty(error)) throw new InvalidOperationException(error);
                        if (GuestReady()) return;
                        if (launcher!=null && launcher.HasExited && launcher.ExitCode!=0 && !BridgeActive() && !HostActive())
                            throw new InvalidOperationException("Android 启动程序已退出 ("+launcher.ExitCode+")。");
                        if (launcher==null && !BridgeActive() && !HostActive())
                            throw new InvalidOperationException("Android 在启动完成前已停止。");
                        cancel.WaitHandle.WaitOne(300);
                    }
                    throw new TimeoutException("等待 Android 启动超时。");
                }
            } finally { gate.ReleaseMutex(); }
        }
    }

    // On a warm guest the same shell reply supplies boot state, cache,
    // package membership and the launcher component. The slow path always
    // rechecks readiness under the boot mutex before starting a backend.
    static string ResolveLaunch(string suffix, CancellationToken cancel)
    {
        cancel.ThrowIfCancellationRequested();
        bool probed = false;
        try {
#if WSA_OPTIMAL_TEST
            // Keep app queries off any guest outside the isolated test.
            WsaOptimalTest.CheckActiveGuest(WsaAppWindows.RuntimeRoot(), serial);
#endif
            probed = true;
            return Query(suffix);
        } catch (InvalidOperationException) {}
          catch (IOException) {}
          catch (TimeoutException) {}
        EnsureGuest(cancel, probed);
        cancel.ThrowIfCancellationRequested();
#if WSA_OPTIMAL_TEST
        WsaOptimalTest.CheckActiveGuest(WsaAppWindows.RuntimeRoot(), serial);
#endif
        return Query(suffix);
    }

    static int OpenApplication(string package, string page, CancellationToken cancel)
    {
        bool settings = page != null;
        bool files = !settings && package == "com.android.documentsui";
        if (!settings && WsaAppWindows.Find(package,false)) {
            Console.WriteLine("activated existing window");
            return 0;
        }
        string suffix = "; if [ -s " + Cache + "/DirectDisplay.jar ] && [ -s " + Cache +
            "/libwsadirect.so ]; then echo cached; fi";
        if (package != null && !files) suffix += "; cmd package list packages -3 " + package;
        if (!settings) suffix += "; cmd package query-activities --brief --components -a android.intent.action.MAIN" +
            " -c android.intent.category.LAUNCHER -p " + package;
        string result = ResolveLaunch(suffix,cancel);
        var lines = new List<string>(result.Split('\n'));
        if (!files && package != null && !lines.Contains("package:" + package))
            throw new InvalidOperationException("Not an installed third-party app.");
        string target = settings ? "settings:" + page + (package == null ? "" : ":" + package) :
            lines.Find(line => Regex.IsMatch(line, @"\A" + Regex.Escape(package) + @"/[A-Za-z0-9_.$]+\z"));
        if (target == null) throw new InvalidOperationException("No launcher activity found.");
        long queryMs = Clock.ElapsedMilliseconds;
        bool cached = lines.Contains("cached");
        cancel.ThrowIfCancellationRequested();
        if (!cached) Upload();
        string title = settings ? "Android settings" : files ? "Files" : Title(package);
        Directory.CreateDirectory(State);
        string log = Path.Combine(State, DateTime.UtcNow.ToString("yyyyMMdd-HHmmss-fff") + "-" +
                                        Process.GetCurrentProcess().Id + ".log");
        var arguments = new[] { Adb, serial, Cache, target, title, log };
        // A long-lived viewer must not inherit a console caller's output pipes.
        // The only shell target here is our fixed, asInvoker GUI executable.
        var start = new ProcessStartInfo(Path.Combine(Root,"WsaDirectWindow.exe"),
            String.Join(" ", Array.ConvertAll(arguments,Quote)) + " --cached " + Started) {
            UseShellExecute=true, WorkingDirectory=Root
        };
        cancel.ThrowIfCancellationRequested();
#if WSA_GUI
        using (var loading=new WsaLaunchHandoff(null)) {
            start.Arguments += " --handoff "+loading.Token;
#endif
            using (var p = Process.Start(start)) {
                Console.WriteLine("pid={0} cache={1} queryMs={2} dispatchMs={3} log={4}", p.Id,
                                  cached ? "hit" : "miss",queryMs,Clock.ElapsedMilliseconds,log);
#if WSA_GUI
                AllowSetForegroundWindow(p.Id);
                loading.Wait(p,cancel);
#endif
            }
#if WSA_GUI
        }
#endif
        return 0;
    }

    static int Open(string package, string page)
    {
#if WSA_GUI
        if (WsaAppWindows.Find("loading."+(page ?? "app")+"."+package,false)) return 0;
        if (page == null && WsaAppWindows.Find(package,false)) return 0;
        string title = page != null ? "Android settings" :
            package == "com.android.documentsui" ? "Files" : Title(package);
        return WsaLoadingWindow.Run(title, page == null ? package : null, (page ?? "app")+"."+package, cancel => {
            // Do the readiness probe inside the loading surface.  A cold ADB
            // connection can take several seconds and must never leave a click
            // without visible feedback.
            return OpenApplication(package, page,cancel);
        });
#else
        return OpenApplication(package, page,CancellationToken.None);
#endif
    }

    static int StartGuest()
    {
#if WSA_GUI
        return WsaLoadingWindow.Run(null,null,"system",cancel => {
            EnsureGuest(cancel);
            return 0;
        });
#else
        EnsureGuest(CancellationToken.None);
        return 0;
#endif
    }

    static int Settings()
    {
        uint n = 256;
        var family = new StringBuilder((int)n);
        if (GetCurrentPackageFamilyName(ref n, family) != 0)
            throw new InvalidOperationException("Settings requires the installed MSIX package.");
        Process.Start(new ProcessStartInfo(Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.Windows),
            "explorer.exe"), "shell:AppsFolder\\" + family + "!SettingsApp") {UseShellExecute=false});
        return 0;
    }

    [STAThread]
    static int Main(string[] args)
    {
        try {
#if WSA_OPTIMAL_TEST
            // Standalone validation executable. Never register it for a URI.
            if (args.Length != 0) return 2;
            return Open("net.gsantner.markor",null);
#else
            string verb = args.Length == 0 ? "/settings" : args[0].ToLowerInvariant();
            if (args.Length <= 1) {
                if (verb == "/settings") return Settings();
                if (verb == "/status") {
                    Console.WriteLine(Query("") + "\nserial=" + serial);
                    return 0;
                }
                if (verb == "/start") return StartGuest();
                if (verb == "/apps") {
                    var apps = new List<App>();
                    foreach (var line in Query("; cmd package list packages -3").Split('\n')) {
                        if (!Regex.IsMatch(line, @"\Apackage:" + Package + @"\z")) continue;
                        var package = line.Substring(8);
                        apps.Add(new App {PackageName=package,Title=Title(package)});
                    }
                    Console.WriteLine(new JavaScriptSerializer().Serialize(apps));
                    return 0;
                }
                if (verb == "/stop" || verb == "/shutdown") {
                    Query("");
                    Shell("su 0 setprop sys.powerctl shutdown");
                    WaitForShutdown();
                    return 0;
                }
            } else if (args.Length == 2) {
                if (verb == "/force-stop" && Regex.IsMatch(args[1], @"\A" + Package + @"\z")) {
                    string installed = Query("; cmd package list packages -3 " + args[1]);
                    if (!Array.Exists(installed.Split('\n'), line => line == "package:" + args[1]))
                        throw new InvalidOperationException("Not an installed third-party app.");
                    Shell("am force-stop " + args[1]);
                    WsaAppWindows.Find("loading.app."+args[1],true);
                    WsaAppWindows.Find(args[1],true);
                    return 0;
                }
                if (verb == "/launch") {
                    Match uri = Regex.Match(args[1], @"\Awsa://(system|" + Package + @")/?\z");
                    if (uri.Success) {
                        if (uri.Groups[1].Value == "system") return StartGuest();
                        return Open(uri.Groups[1].Value,null);
                    }
                }
                if (verb == "/deeplink") {
                    Match link = Regex.Match(args[1], @"\Awsa-client://(developer|privacy|legal)-settings/?\z");
                    if (link.Success) return Open(null,link.Groups[1].Value);
                    link = Regex.Match(args[1], @"\Awsa-client://app-settings/?\?package=(" + Package + @")\z");
                    if (link.Success) return Open(link.Groups[1].Value,"details");
                }
            }
            Console.Error.WriteLine("Unsupported command or link.");
            return 2;
#endif
        } catch (Exception e) {
            Console.Error.WriteLine(e.Message);
            return 1;
        }
    }

    static void WaitForShutdown()
    {
        var deadline = Stopwatch.StartNew();
        do {
            bool running = false;
            foreach (var service in ServiceController.GetDevices()) {
                using (service) {
                    if (service.ServiceName == "PianoGunyahRmProbeGpu" || service.ServiceName == "PianoGunyahRmProbeLive")
                        running |= service.Status != ServiceControllerStatus.Stopped;
                }
            }
            if (!running) return;
            Thread.Sleep(400);
        } while (deadline.ElapsedMilliseconds < 35000);
        throw new TimeoutException("Android accepted shutdown but the VM driver is still active.");
    }
}
