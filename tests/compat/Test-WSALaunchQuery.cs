// SPDX-License-Identifier: BSD-2-Clause-Patent
// Isolated transport and viewer fixture. Does not connect to a device.
using System;
using System.IO;
using System.Reflection;
internal static class LaunchTransport
{
    static int Main(string[] args)
    {
        string module = Path.GetFileName(Assembly.GetExecutingAssembly().Location);
        if (module == "WsaDirectWindow.exe") {
            File.WriteAllText("Viewer.txt",args[3]);
            return 0;
        }
        string request = String.Join(" ",args);
        File.AppendAllText("Queries.txt", request + Environment.NewLine);
        if (File.Exists("BootPending.txt")) {
            File.Delete("BootPending.txt");
            Console.WriteLine("boot=0");
            return 0;
        }
        Console.WriteLine("boot=1\nrenderer=skiavk");
        if (request.Contains("/DirectDisplay.jar") && request.Contains("/libwsadirect.so"))
            Console.WriteLine("cached");
        if (request.Contains("cmd package list packages -3 net.gsantner.markor"))
            Console.WriteLine("package:net.gsantner.markor");
        if (request.Contains("cmd package query-activities ") && request.Contains("-p net.gsantner.markor"))
            Console.WriteLine("net.gsantner.markor/.TestActivity");
        return 0;
    }
}
