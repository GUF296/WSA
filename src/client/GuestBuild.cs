/* SPDX-License-Identifier: BSD-2-Clause-Patent */
using System;
using System.IO;
using System.Security.Cryptography;

// Retain the on-device helper cache across upgrades when the binaries are unchanged.
internal static class GuestBuild
{
    static readonly Lazy<string> Version = new Lazy<string>(() =>
        Fingerprint("DirectDisplay.jar") + Fingerprint("libwsadirect.so"));

    internal static string Id { get { return Version.Value; } }

    static string Fingerprint(string file)
    {
        using (var stream = File.OpenRead(Path.Combine(AppDomain.CurrentDomain.BaseDirectory, file)))
        using (var sha = SHA256.Create())
            return BitConverter.ToString(sha.ComputeHash(stream), 0, 8).Replace("-", "").ToLowerInvariant();
    }
}
