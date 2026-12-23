// SPDX-License-Identifier: BSD-2-Clause-Patent
using System;
using System.Diagnostics;
using System.IO;
using System.Reflection;
using System.Text.RegularExpressions;

[assembly: AssemblyTitle("Gunyah WSA Client")]
[assembly: AssemblyProduct("Gunyah WSA Client")]

internal static class WsaClient
{
    private const string PackageName = @"[A-Za-z][A-Za-z0-9_]*(?:\.[A-Za-z][A-Za-z0-9_]*)+";
    private const string LaunchUri = @"wsa://(?:system|" + PackageName + ")/?";
    private const string SettingsUri = @"wsa-client://(?:(?:developer-settings|privacy-settings|legal-settings)/?|app-settings/?\?package="
        + PackageName + ")";

    private static bool Matches(string value, string pattern)
    {
        return Regex.IsMatch(value, @"\A(?:" + pattern + @")\z", RegexOptions.IgnoreCase | RegexOptions.CultureInvariant);
    }

    private static int Main(string[] args)
    {
        string action = null;
        string argument = null;
        if (args.Length == 0)
            action = "Settings";
        else if (args.Length == 1) {
            switch (args[0].ToLowerInvariant()) {
                case "/settings": action = "Settings"; break;
                case "/start": action = "Start"; break;
                case "/status": action = "Status"; break;
                case "/plan": action = "Plan"; break;
                case "/apps": action = "Apps"; break;
                case "/publish-apps": action = "PublishApps"; break;
                case "/stop":
                case "/shutdown": action = "Stop"; break;
            }
        } else if (args.Length == 2) {
            string verb = args[0].ToLowerInvariant();
            if ((verb == "/launch" && Matches(args[1], LaunchUri))
                || (verb == "/deeplink" && Matches(args[1], SettingsUri))) {
                action = "Open";
                argument = args[1];
            } else if (verb == "/force-stop" && Matches(args[1], PackageName)) {
                action = "ForceStop";
                argument = args[1];
            }
        }
        if (action == null) {
            Console.Error.WriteLine("Unsupported WSA client command or link.");
            return 2;
        }

        string root = AppDomain.CurrentDomain.BaseDirectory;
        string script = Path.Combine(root, "Invoke-WSAClient.ps1");
        string powershell = Path.Combine(Environment.SystemDirectory, @"WindowsPowerShell\v1.0\powershell.exe");
        string command = "-NoProfile -ExecutionPolicy Bypass -File \"" + script + "\" -Action " + action;
        if (argument != null)
            command += " -Argument \"" + argument + "\"";

        try {
            // Launch commands can leave a viewer running. Keep its handles separate from the CLI.
            bool opensWindow = action == "Open" || action == "Start" || action == "Settings";
            var startInfo = new ProcessStartInfo(powershell, command) {
                WorkingDirectory = root,
                UseShellExecute = opensWindow,
                WindowStyle = ProcessWindowStyle.Hidden,
                CreateNoWindow = !opensWindow,
                RedirectStandardOutput = !opensWindow,
                RedirectStandardError = !opensWindow
            };
            using (Process process = Process.Start(startInfo)) {
                if (process == null)
                    return 1;
                if (!opensWindow) {
                    process.OutputDataReceived += delegate(object sender, DataReceivedEventArgs eventArgs) {
                        if (eventArgs.Data != null)
                            Console.WriteLine(eventArgs.Data);
                    };
                    process.ErrorDataReceived += delegate(object sender, DataReceivedEventArgs eventArgs) {
                        if (eventArgs.Data != null)
                            Console.Error.WriteLine(eventArgs.Data);
                    };
                    process.BeginOutputReadLine();
                    process.BeginErrorReadLine();
                }
                process.WaitForExit();
                if (opensWindow && process.ExitCode != 0)
                    Console.Error.WriteLine("The WSA launch failed. Check the Gunyah runtime's AppRuns and Runs logs.");
                return process.ExitCode;
            }
        } catch (System.ComponentModel.Win32Exception error) {
            Console.Error.WriteLine(error.Message);
            return 1;
        }
    }
}
