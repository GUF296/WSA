// SPDX-License-Identifier: BSD-2-Clause-Patent
// Exercise the actual loading surface, with no ADB, launcher or elevation.
using System;
using System.Diagnostics;
using System.Reflection;
using System.Threading;

internal static class TestStandaloneLoading
{
    [STAThread]
    static int Main(string[] args)
    {
        var a = Assembly.LoadFrom(args[0]);
        var loading = a.GetType("WsaLoadingWindow", true);
        var run = loading.GetMethod("Run", BindingFlags.Static|BindingFlags.NonPublic);
        bool called = false;
        Func<CancellationToken,int> action = cancel => {
            called = true;
            Thread.Sleep(700);
            return 0;
        };
        int rc = (int)run.Invoke(null, new object[] {
            "Markor", "net.gsantner.markor", "verify."+Process.GetCurrentProcess().Id, action
        });
        Console.WriteLine("Loaded and closed: {0}, rc={1}", called, rc);
        return called ? rc : 2;
    }
}
