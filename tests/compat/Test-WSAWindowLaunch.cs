// SPDX-License-Identifier: BSD-2-Clause-Patent
// Isolated transport fixture. Compile alongside WsaDirectFrame.cs into a fresh
// test directory. Never replace a deployed platform-tools or renderer binary.
using System;
using System.Diagnostics;
using System.IO;
using System.Runtime.InteropServices;
using System.Text.RegularExpressions;
using System.Threading;

internal static class WindowLaunchTest
{
    [DllImport("user32.dll")] static extern IntPtr GetAncestor(IntPtr hwnd,uint flag);
    [DllImport("dwmapi.dll")] static extern int DwmGetWindowAttribute(IntPtr hwnd,int attribute,out int value,int size);

    static int Cloaked(IntPtr child)
    {
        int value;
        int hr=DwmGetWindowAttribute(GetAncestor(child,2),14,out value,4);
        return hr==0 ? value : -1;
    }

    static int Main(string[] args)
    {
        string command=String.Join(" ",args);
        if (command.Contains("getprop sys.boot_completed")) {
            Console.WriteLine("boot=1\nrenderer=skiavk\ncached");
            foreach(string name in new[]{"org.fossify.math","net.gsantner.markor"}) {
                if (!command.Contains(name)) continue;
                Console.WriteLine("package:"+name);
                Console.WriteLine(name+"/.MainActivity");
            }
            return 0;
        }
        Match match=Regex.Match(command,@"libwsadirect\.so ([a-f0-9]{32}) ");
        if (!match.Success) return 2;
        using (var frame=WsaDirectFrame.Open(match.Groups[1].Value)) {
            Console.WriteLine("READY 9 640 480");
            var timeout=Stopwatch.StartNew();
            while (frame.NativeWindow==IntPtr.Zero && timeout.ElapsedMilliseconds<2500) Thread.Sleep(10);
            var child=frame.NativeWindow;
            if (child==IntPtr.Zero) return 3;
            Console.WriteLine("TEST-CLOAK-BEFORE "+Cloaked(child));
            Thread.Sleep(850);
            string mode=Environment.GetEnvironmentVariable("WSA_TEST_HANDOFF");
            if (mode=="exit") return 4;
            if (mode=="software") {
                frame.DeclineNativeWindow();
                byte[] pixels=new byte[64*64*4];
                for (int i=0;i<pixels.Length;i+=4) {
                    pixels[i]=60; pixels[i+1]=115; pixels[i+2]=160; pixels[i+3]=255;
                }
                for (int i=0;i<16;++i) {
                    Thread.Sleep(25);
                    frame.Publish(64,64,true,delegate(IntPtr dest) {
                        Marshal.Copy(pixels,0,dest,pixels.Length); return true;
                    });
                }
            } else {
                frame.NoteNativeFrame();
            }
            Thread.Sleep(330);
            Console.WriteLine("TEST-CLOAK-AFTER "+Cloaked(child));
            Thread.Sleep(550);
        }
        return 0;
    }
}
