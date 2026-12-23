// SPDX-License-Identifier: BSD-2-Clause-Patent
using System;
using System.IO;
using System.Text.RegularExpressions;
using System.Windows;
using System.Windows.Media.Imaging;

internal static class WsaWindowBrand
{
    private static BitmapFrame Decode(string path)
    {
        try {
            if (!File.Exists(path) || new FileInfo(path).Length > 4194304) return null;
            using (var input = File.OpenRead(path)) {
                var decoder = BitmapDecoder.Create(input, BitmapCreateOptions.PreservePixelFormat, BitmapCacheOption.OnLoad);
                BitmapFrame best = null;
                foreach (var frame in decoder.Frames)
                    if (best == null || frame.PixelWidth > best.PixelWidth) best = frame;
                if (best != null) best.Freeze();
                return best;
            }
        } catch (IOException) {}
          catch (UnauthorizedAccessException) {}
          catch (NotSupportedException) {}
          catch (ArgumentException) {}
          catch (System.Runtime.InteropServices.COMException) {}
        return null;
    }

    // The caption, task switcher and the loading surface share the same catalog
    // icon. Keep the ICO decoder alive through its frame for native small icons.
    internal static BitmapFrame Apply(Window window, string package)
    {
        var assets = Path.GetFullPath(Path.Combine(AppDomain.CurrentDomain.BaseDirectory, "..", "Assets"));
        if (!File.Exists(Path.Combine(assets,"app.ico")))
            assets = Path.Combine(AppDomain.CurrentDomain.BaseDirectory,"Assets");
        string runtime = WsaAppWindows.RuntimeRoot();
        BitmapFrame app = null;
        if (runtime != null && package != null &&
            Regex.IsMatch(package, @"\A[A-Za-z][A-Za-z0-9_]*(?:\.[A-Za-z][A-Za-z0-9_]*)+\z"))
            app = Decode(Path.Combine(runtime, "AppIcons", package + ".ico"));
        var caption = app ?? Decode(Path.Combine(assets, "app.ico"));
        if (caption != null) window.Icon = caption;
        return app ?? Decode(Path.Combine(assets, "LatteLogo.png")) ?? caption;
    }
}
