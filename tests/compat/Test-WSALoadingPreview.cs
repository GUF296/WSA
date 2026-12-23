// SPDX-License-Identifier: BSD-2-Clause-Patent
// Test executable only. Use the release client's actual loading window with a
// timed callback. Never dispatch a URI, run ADB or start the host from here.
using System;
using System.IO;
using System.Reflection;
using System.Threading;

internal static class LoadingPreview
{
    [STAThread]
    static int Main(string[] args)
    {
        string mode=args.Length==0 ? "Markor" : args[0];
        string package;
        switch (mode) {
        case "Markor": package="net.gsantner.markor"; break;
        case "Calculator": package="org.fossify.math"; break;
        case "System": package=null; break;
        default: return 2;
        }
        var path=Path.Combine(AppDomain.CurrentDomain.BaseDirectory,"WsaClient.exe");
        var loading=Assembly.LoadFrom(path).GetType("WsaLoadingWindow",true);
        var run=loading.GetMethod("Run",BindingFlags.Static|BindingFlags.NonPublic);
        Func<CancellationToken,int> show=delegate(CancellationToken token) {
            token.WaitHandle.WaitOne(TimeSpan.FromSeconds(12));
            return 0;
        };
        return (int)run.Invoke(null,new object[]{package==null ? null : mode,package,"preview."+mode,show});
    }
}
