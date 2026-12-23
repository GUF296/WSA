// SPDX-License-Identifier: BSD-2-Clause-Patent
using System;
using System.Diagnostics;
using System.IO;
using System.Threading;

// A launch has exactly one viewer and one loading window. A PID or a window
// handle alone says nothing about whether Android has produced any pixels.
internal sealed class WsaLaunchHandoff : IDisposable
{
    const string Prefix = @"Local\WSA.AppLaunch.";
    readonly EventWaitHandle ready, cancelled;
    internal readonly string Token;

    internal WsaLaunchHandoff(string token)
    {
        Token=token ?? Guid.NewGuid().ToString("N");
        string name=Prefix+Token;
        ready=token==null ? new EventWaitHandle(false,EventResetMode.ManualReset,name+".Frame")
                          : EventWaitHandle.OpenExisting(name+".Frame");
        try {
            cancelled=token==null ? new EventWaitHandle(false,EventResetMode.ManualReset,name+".Cancel")
                                  : EventWaitHandle.OpenExisting(name+".Cancel");
        } catch { ready.Dispose(); throw; }
    }

    internal bool Cancelled { get { return cancelled.WaitOne(0); } }
    internal void Presented() { ready.Set(); }
    internal void Wait(Process viewer,CancellationToken cancel)
    {
        using (cancel.Register(delegate { cancelled.Set(); })) {
            var clock=Stopwatch.StartNew();
            while (!ready.WaitOne(40)) {
                cancel.ThrowIfCancellationRequested();
                if (viewer.HasExited && !ready.WaitOne(0))
                    throw new IOException("Android 应用窗口在显示第一帧之前已退出。");
                if (clock.ElapsedMilliseconds >= 30000) {
                    cancelled.Set();
                    throw new TimeoutException("Android 应用在 30 秒内没有显示第一帧。");
                }
            }
        }
    }
    public void Dispose() { cancelled.Dispose(); ready.Dispose(); }
}
