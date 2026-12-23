// SPDX-License-Identifier: BSD-2-Clause-Patent
using System;
using System.Diagnostics;
using System.IO;
using System.Reflection;
using System.Text.RegularExpressions;

[assembly: AssemblyTitle("WSA on Gunyah")]
[assembly: AssemblyProduct("WSA on Gunyah")]

internal static class WsaLink
{
    private static int Main(string[] args)
    {
        string uri = args.Length == 1 ? args[0] : args.Length == 2 && args[0] == "/open" ? args[1] : null;
        if (uri == null || !Regex.IsMatch(uri,
            @"\A(?:wsa://(?:system|[A-Za-z][A-Za-z0-9_]*(?:\.[A-Za-z][A-Za-z0-9_]*)+)/?"
            + @"|wsa-client://(?:(?:developer-settings|privacy-settings|legal-settings)/?|app-settings/?\?package="
            + @"[A-Za-z][A-Za-z0-9_]*(?:\.[A-Za-z][A-Za-z0-9_]*)+))\z",
            RegexOptions.IgnoreCase | RegexOptions.CultureInvariant))
            return 2;

        string root = AppDomain.CurrentDomain.BaseDirectory;
        if (!File.Exists(Path.Combine(root, "Open-WSAUri.ps1"))) {
            string home = Environment.GetFolderPath(Environment.SpecialFolder.UserProfile);
            string settings = Path.Combine(home, @".wsa-gunyah\Runtime.txt");
            if (!File.Exists(settings))
                return 3;
            root = File.ReadAllText(settings).Trim();
        }
        if (String.IsNullOrEmpty(root) || !Path.IsPathRooted(root))
            return 3;
        string powershell = Path.Combine(Environment.SystemDirectory, @"WindowsPowerShell\v1.0\powershell.exe");
        string script = Path.Combine(root, "Open-WSAUri.ps1");
        if (!File.Exists(script))
            return 3;
        var launch = new ProcessStartInfo(powershell,
            "-NoProfile -ExecutionPolicy Bypass -File \"" + script + "\" \"" + uri + "\"") {
            WorkingDirectory = root, UseShellExecute = false, CreateNoWindow = true
        };
        using (Process process = Process.Start(launch)) {
            if (process == null) return 1;
            process.WaitForExit();
            return process.ExitCode;
        }
    }
}
