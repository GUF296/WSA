// SPDX-License-Identifier: BSD-2-Clause-Patent
// Linked only into the isolated, non-registered Markor test executable.
using System;
using System.IO;
using System.Web.Script.Serialization;

internal static class WsaOptimalTest
{
    public sealed class Run
    {
        public string Disk { get; set; }
        public string RendererDll { get; set; }
        public int DmaPoolMiB { get; set; }
        public int InitialMemoryMiB { get; set; }
        public int CpuCount { get; set; }
        public bool OptimalWindow { get; set; }
    }

    static string Disk(string root)
    {
        return Path.Combine(root, @"Validation\VirtIO3D\Android-21\Android-test.raw");
    }

    static string Renderer(string root)
    {
        return Path.Combine(root, @"Validation\Dma-Swiotlb\Boot\Renderer-Optimal\gfxstream_backend.dll");
    }

    internal static string StartOptions(string root)
    {
        if (String.IsNullOrEmpty(root) || !File.Exists(Disk(root)) || !File.Exists(Renderer(root)))
            throw new FileNotFoundException("Missing the isolated Android display test.");
        return " -ProducerWindow -TestDisplayDma -ReuseProducerWindow -OptimalWindow" +
            " -TraceGraphicsMemory -CpuCount 2 -MemoryMiB 6144 -Disk \"" + Disk(root) + "\"";
    }

    internal static void CheckActiveGuest(string root, string serial)
    {
        if (String.IsNullOrEmpty(root) || serial != "127.0.0.1:15555")
            throw new InvalidOperationException("No Android display test bridge.");
        string latest = null;
        foreach (string path in Directory.EnumerateDirectories(Path.Combine(root, "Runs"), "????????-??????-???"))
            if (String.CompareOrdinal(path, latest) > 0) latest = path;
        string file = latest == null ? null : Path.Combine(latest, "Resources.json");
        Run active = File.Exists(file) ? new JavaScriptSerializer().Deserialize<Run>(File.ReadAllText(file)) : null;
        if (active == null || !active.OptimalWindow || active.CpuCount != 2 ||
            active.InitialMemoryMiB != 6144 || active.DmaPoolMiB != 384 ||
            !String.Equals(active.Disk, Disk(root), StringComparison.OrdinalIgnoreCase) ||
            !String.Equals(active.RendererDll, Renderer(root), StringComparison.OrdinalIgnoreCase))
            throw new InvalidOperationException("Another Android profile is active. It was left running.");
    }
}
