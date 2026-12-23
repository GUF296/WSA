// SPDX-License-Identifier: BSD-2-Clause-Patent
using System;
using System.Collections.Concurrent;
using System.Diagnostics;
using System.Globalization;
using System.Linq;
using System.Text;
using System.Threading.Tasks;
using System.Threading;

internal sealed class WsaInputChannel : IDisposable
{
    internal const int Keyboard = 1, Mouse = 2, Touchscreen = 3;
    internal const int Contacts = 10;
    internal const int Syn = 0, Key = 1, Relative = 2, Absolute = 3;
    internal const int TouchButton = 330, Slot = 47, PositionX = 53, PositionY = 54, TrackingId = 57;

    private readonly string adb, target, server;
    private readonly int width, height;
    private readonly BlockingCollection<string> reports = new BlockingCollection<string>(256);
    private readonly Thread worker;
    private volatile bool closed, ready, reconnect;
    private volatile string failure;
    private int generation;

    internal WsaInputChannel(string adbPath, int serverPort, int guestPort, int width, int height)
    {
        adb = adbPath;
        target = "127.0.0.1:" + guestPort.ToString(CultureInfo.InvariantCulture);
        server = "-P " + serverPort.ToString(CultureInfo.InvariantCulture);
        this.width = width;
        this.height = height;
        worker = new Thread(Run) { IsBackground = true, Name = "WSA Android input" };
        worker.Start();
    }

    internal bool Ready { get { return ready; } }
    internal int Generation { get { return Volatile.Read(ref generation); } }
    internal string Failure { get { return failure; } }

    internal bool Send(int id, params int[] events)
    {
        if (!ready || closed || reconnect)
            return false;
        var report = "{\"id\":" + id + ",\"command\":\"inject\",\"events\":[" +
                     string.Join(",", events) + ",0,0,0]}";
        if (reports.TryAdd(report))
            return true;
        // Dropping a release can leave a pressed button or touch contact behind.
        reconnect = true;
        return false;
    }

    internal void ShutdownGuest()
    {
        if (!closed)
            Command("-s " + target + " shell -T su 0 reboot -p");
    }

    private Process Start(string args, bool input)
    {
        return Process.Start(new ProcessStartInfo(adb, server + " " + args) {
            UseShellExecute = false, CreateNoWindow = true, RedirectStandardOutput = true,
            RedirectStandardError = true, RedirectStandardInput = input
        });
    }

    private string Command(string args)
    {
        using (var process = Start(args, false)) {
            var stdout = process.StandardOutput.ReadToEndAsync();
            var stderr = process.StandardError.ReadToEndAsync();
            if (!process.WaitForExit(3000)) {
                process.Kill();
                return "";
            }
            return process.ExitCode == 0 && stdout.Wait(300) ? stdout.Result.Trim() :
                (stderr.Wait(300) ? stderr.Result.Trim() : "");
        }
    }

    private static string Config(string kind, params int[] values)
    {
        return "{\"type\":\"UI_SET_" + kind + "BIT\",\"data\":[" + string.Join(",", values) + "]}";
    }

    private static string Axis(int code, int max)
    {
        return "{\"code\":" + code + ",\"info\":{\"value\":0,\"minimum\":0,\"maximum\":" + max +
               ",\"fuzz\":0,\"flat\":0,\"resolution\":0}}";
    }

    private static void Register(Process process, int id, string name, string axis, params string[] bits)
    {
        process.StandardInput.WriteLine("{\"id\":" + id + ",\"command\":\"register\",\"name\":\"WSA " + name +
            "\",\"vid\":0,\"pid\":" + id + ",\"bus\":\"usb\",\"configuration\":[" + string.Join(",", bits) + "]" +
            (axis == null ? "}" : ",\"abs_info\":[" + axis + "]}"));
        process.StandardInput.WriteLine("{\"id\":" + id + ",\"command\":\"delay\",\"duration\":700}");
        process.StandardInput.WriteLine("{\"id\":" + id + ",\"command\":\"sync\",\"syncToken\":\"device-" + id + "\"}");
    }

    private static void ReadSyncResponses(Process process, ConcurrentDictionary<string, byte> devices)
    {
        // Android writes JSON responses to stdout without line delimiters.
        var frame = new StringBuilder();
        try {
            var reader = process.StandardOutput;
            for (int ch; (ch = reader.Read()) >= 0;) {
                if (ch == '{')
                    frame.Clear();
                if (frame.Length < 1024)
                    frame.Append((char)ch);
                if (ch != '}')
                    continue;
                string message = frame.ToString();
                if (message.Contains("\"sync\"")) {
                    for (int i = Keyboard; i <= Touchscreen; ++i)
                        if (message.Contains("\"device-" + i + "\""))
                            devices.TryAdd("device-" + i, 0);
                }
                frame.Clear();
            }
        } catch (System.IO.IOException) {
            // The session closed while reading its response.
        } catch (InvalidOperationException) {
            // The ADB process ended before registration finished.
        }
    }

    private void RunSession()
    {
        var pending = new ConcurrentDictionary<string, byte>();
        using (var process = Start("-s " + target + " shell -T su 0 /system/bin/uinput -", true)) {
            Task.Run(() => ReadSyncResponses(process, pending));
            process.ErrorDataReceived += (sender, e) => {
                if (!string.IsNullOrWhiteSpace(e.Data))
                    failure = e.Data;
            };
            process.BeginErrorReadLine();
            try {
                var keys = Enumerable.Range(1, 83).Concat(Enumerable.Range(86, 33))
                    .Concat(new[] { 125, 126, 127, 139, 142, 158, 172, 183, 184, 185, 186, 217, 580 });
                Register(process, Keyboard, "Keyboard", null, Config("EV", Key), Config("KEY", keys.ToArray()));
                Register(process, Mouse, "Mouse", null, Config("EV", Key, Relative),
                         Config("KEY", 272, 273, 274, 275, 276), Config("REL", 0, 1, 6, 8));
                Register(process, Touchscreen, "Touchscreen",
                         string.Join(",", Axis(Slot, Contacts - 1), Axis(PositionX, width - 1),
                                     Axis(PositionY, height - 1), Axis(TrackingId, 65535)),
                         Config("EV", Key, Absolute), Config("KEY", TouchButton),
                         Config("ABS", Slot, PositionX, PositionY, TrackingId), Config("PROP", 1));
                process.StandardInput.Flush();
                var timer = Stopwatch.StartNew();
                while (!closed && !process.HasExited && pending.Count != 3 && timer.ElapsedMilliseconds < 6500)
                    Thread.Sleep(50);
                if (pending.Count != 3 || process.HasExited || closed)
                    return;

                // The registered devices outlive each command and disappear when the stream closes.
                failure = null;
                Interlocked.Increment(ref generation);
                ready = true;
                while (!closed && !reconnect && !process.HasExited) {
                    string report;
                    if (reports.TryTake(out report, 150)) {
                        process.StandardInput.WriteLine(report);
                        process.StandardInput.Flush();
                    }
                }
            } finally {
                ready = false;
                if (!process.HasExited) {
                    try {
                        process.StandardInput.Close();
                        if (!process.WaitForExit(500))
                            process.Kill();
                    } catch (InvalidOperationException) {
                        // The guest exited while the stream was closing.
                    }
                }
            }
        }
    }

    private void Run()
    {
        while (!closed) {
            try {
                var state = Command("-s " + target + " get-state");
                if (state.Contains("offline"))
                    Command("disconnect " + target);
                if (state != "device") {
                    Command("connect " + target);
                    state = Command("-s " + target + " get-state");
                }
                if (state == "device" && !closed)
                    RunSession();
            } catch (System.ComponentModel.Win32Exception error) {
                failure = error.Message;
            } catch (System.IO.IOException error) {
                failure = error.Message;
            } catch (InvalidOperationException error) {
                failure = error.Message;
            } finally {
                ready = false;
                reconnect = false;
                string stale;
                while (reports.TryTake(out stale)) { }
            }
            if (!closed)
                Thread.Sleep(500);
        }
    }

    public void Dispose()
    {
        closed = true;
    }
}
