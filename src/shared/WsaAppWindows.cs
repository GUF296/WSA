// SPDX-License-Identifier: BSD-2-Clause-Patent
using System;
using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.Runtime.InteropServices;
using System.Text;

internal static class WsaAppWindows
{
    internal static string RuntimeRoot()
    {
        string pointer=Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.UserProfile),
                                    ".wsa-gunyah","Runtime.txt");
        try {
            string path=File.ReadAllText(pointer).Trim();
            return Path.IsPathRooted(path) && Directory.Exists(path) ? path : null;
        } catch (IOException) { return null; }
          catch (UnauthorizedAccessException) { return null; }
          catch (ArgumentException) { return null; }
    }

    private delegate bool EnumProc(IntPtr hwnd, IntPtr data);
    [DllImport("user32.dll")] static extern bool EnumWindows(EnumProc callback, IntPtr data);
    [DllImport("user32.dll")] static extern IntPtr GetForegroundWindow();
    [DllImport("user32.dll")] static extern bool EnumChildWindows(IntPtr parent,EnumProc callback,IntPtr data);
    [DllImport("user32.dll",CharSet=CharSet.Unicode)] static extern int GetClassName(IntPtr hwnd,StringBuilder name,int count);
    [DllImport("kernel32.dll")] static extern IntPtr OpenProcess(uint access,bool inherit,int pid);
    [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr handle);
    [DllImport("kernel32.dll",CharSet=CharSet.Unicode)] static extern int GetCurrentPackageFamilyName(ref uint length,StringBuilder name);
    [DllImport("kernel32.dll",CharSet=CharSet.Unicode)] static extern int GetApplicationUserModelId(IntPtr process,ref uint length,StringBuilder name);
    [DllImport("user32.dll", CharSet=CharSet.Unicode)] static extern bool SetProp(IntPtr hwnd, string key, IntPtr value);
    [DllImport("user32.dll", CharSet=CharSet.Unicode)] static extern IntPtr GetProp(IntPtr hwnd, string key);
    [DllImport("user32.dll", CharSet=CharSet.Unicode)] static extern IntPtr RemoveProp(IntPtr hwnd, string key);
    [DllImport("user32.dll")] static extern uint GetWindowThreadProcessId(IntPtr hwnd, out int pid);
    [DllImport("user32.dll")] static extern bool IsIconic(IntPtr hwnd);
    [DllImport("user32.dll")] static extern bool ShowWindowAsync(IntPtr hwnd, int state);
    [DllImport("user32.dll")] static extern bool SetForegroundWindow(IntPtr hwnd);
    [DllImport("user32.dll")] static extern bool PostMessage(IntPtr hwnd, uint msg, IntPtr wp, IntPtr lp);

    static string Key(string package) { return "Wsa.App." + package; }

    static bool IsSettings(IntPtr window,string appId)
    {
        int pid;
        if (GetWindowThreadProcessId(window,out pid)==0) return false;
        IntPtr process=OpenProcess(0x1000,false,pid); // PROCESS_QUERY_LIMITED_INFORMATION
        if (process==IntPtr.Zero) return false;
        try {
            uint length=256;
            var actual=new StringBuilder((int)length);
            return GetApplicationUserModelId(process,ref length,actual)==0 &&
                String.Equals(actual.ToString(),appId,StringComparison.OrdinalIgnoreCase);
        } finally { CloseHandle(process); }
    }

    internal static bool SettingsInFront()
    {
        uint length=256;
        var family=new StringBuilder((int)length);
        if (GetCurrentPackageFamilyName(ref length,family)!=0) return false;
        string id=family+"!SettingsApp";
        IntPtr top=GetForegroundWindow();
        if (top==IntPtr.Zero) return false;
        if (IsSettings(top,id)) return true;
        // UWP Settings can be a CoreWindow inside ApplicationFrameHost.
        var cls=new StringBuilder(64);
        GetClassName(top,cls,cls.Capacity);
        if (cls.ToString()!="ApplicationFrameWindow") return false;
        bool found=false;
        EnumChildWindows(top,delegate(IntPtr child,IntPtr ignored) {
            found=IsSettings(child,id);
            return !found;
        },IntPtr.Zero);
        return found;
    }

    internal static void Mark(IntPtr window, string package, bool present)
    {
        if (present) SetProp(window,Key(package),new IntPtr(1));
        else RemoveProp(window,Key(package));
    }

    // Scope window operations to this user's processes from this installation.
    // Never identify an application by its localized title.
    internal static bool Find(string package, bool close)
    {
        string key = Key(package);
        string root = AppDomain.CurrentDomain.BaseDirectory;
        bool found = false;
        EnumWindows(delegate(IntPtr hwnd, IntPtr ignored) {
            if (GetProp(hwnd,key) != new IntPtr(1)) return true;
            int pid;
            if (GetWindowThreadProcessId(hwnd,out pid) == 0) return true;
            try {
                using (var process = Process.GetProcessById(pid)) {
                    string path = process.MainModule.FileName;
                    if (!String.Equals(path,Path.Combine(root,"WsaClient.exe"),StringComparison.OrdinalIgnoreCase) &&
                        !String.Equals(path,Path.Combine(root,"WsaDirectWindow.exe"),StringComparison.OrdinalIgnoreCase))
                        return true;
                }
            } catch (ArgumentException) { return true; }
              catch (InvalidOperationException) { return true; }
              catch (Win32Exception) { return true; }
            if (GetProp(hwnd,key) != new IntPtr(1)) return true;
            if (close) {
                found |= PostMessage(hwnd,0x0010,IntPtr.Zero,IntPtr.Zero);
                return true;
            }
            if (IsIconic(hwnd)) ShowWindowAsync(hwnd,9);
            SetForegroundWindow(hwnd);
            found = true;
            return false;
        },IntPtr.Zero);
        return found;
    }
}
