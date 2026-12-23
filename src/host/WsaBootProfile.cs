// SPDX-License-Identifier: BSD-2-Clause-Patent
using System;
using System.Globalization;
using System.IO;
using System.Runtime.Serialization;
using System.Runtime.Serialization.Json;
using System.Text.RegularExpressions;

namespace Wsa.Host
{
    // Builds the driver input in memory. Has no driver, disk or elevation side effects.
    public static class BootProfile
    {
        const int MaxPacket = 64 * 1024 * 1024;
        [DataContract]
        sealed class Parts
        {
            [DataMember(IsRequired=true)] public int BaseLength {get;set;}
            [DataMember(IsRequired=true)] public int Length {get;set;}
            [DataMember(IsRequired=true)] public int EntryOffset {get;set;}
            [DataMember(IsRequired=true)] public int ConfigOffset {get;set;}
            [DataMember(IsRequired=true)] public string Header {get;set;}
            [DataMember(IsRequired=true)] public string Entry {get;set;}
            [DataMember(IsRequired=true)] public string Tail {get;set;}
        }

        static void Check(bool ok)
        {
            if (!ok) throw new InvalidDataException("Invalid Android boot profile or mismatched hardware.");
        }

        static void Validate(byte[] header, int length, int cores, int memory)
        {
            Check(header.Length >= 112 && BitConverter.ToUInt32(header,0) == 0x31564750 &&
                BitConverter.ToUInt32(header,4) == 1 && BitConverter.ToUInt32(header,8) == length &&
                BitConverter.ToUInt32(header,12) == 3);
            uint flags = BitConverter.ToUInt32(header,40);
            uint count = (flags & 0xf0000) != 0 ? (flags >> 16) & 15 : (flags & 1024) != 0 ? 2u : 1u;
            uint field = BitConverter.ToUInt32(header,16);
            long bytes = (flags & 16384) != 0 ? ((long)field << 20) :
                (flags & 512) != 0 ? (4096L << 20) : field;
            Check(count == cores && bytes == ((long)memory << 20));
        }

        public static byte[] Load(string directory, int cores, int memoryMiB, bool displayDma)
        {
            Check(cores >= 1 && cores <= 8 && memoryMiB >= 2048 && memoryMiB <= 16384);
            string root = Path.GetFullPath(directory);
            string baseFile = Path.Combine(root, "Android-2C-2048.pgv");
            using (var source = File.OpenRead(baseFile)) {
                Check(source.Length >= 112 && source.Length <= MaxPacket);
                if (!displayDma && cores == 2 && memoryMiB == 2048) {
                    byte[] original = new byte[(int)source.Length];
                    ReadPrefix(source,original,original.Length);
                    Validate(original,original.Length,cores,memoryMiB);
                    return original;
                }
                string profile = Path.Combine(root, displayDma ? "Profiles-Display" : "Profiles",
                    String.Format(CultureInfo.InvariantCulture,"Android-{0}C-{1}.json",cores,memoryMiB));
                Parts parts;
                using (var stream = File.OpenRead(profile)) {
                    Check(stream.Length <= 65536);
                    parts = (Parts)new DataContractJsonSerializer(typeof(Parts)).ReadObject(stream);
                }
                Check(parts != null && parts.BaseLength == source.Length &&
                      parts.Length >= 112 && parts.Length <= MaxPacket);
                byte[] header = Convert.FromBase64String(parts.Header);
                byte[] entry = Convert.FromBase64String(parts.Entry);
                byte[] tail = Convert.FromBase64String(parts.Tail);
                Check(header.Length == 112 && parts.EntryOffset >= 112 &&
                      (long)parts.EntryOffset + entry.Length <= parts.ConfigOffset &&
                      parts.ConfigOffset <= source.Length && (long)parts.ConfigOffset + tail.Length <= parts.Length);
                Validate(header,parts.Length,cores,memoryMiB);
                var packet = new byte[parts.Length];
                ReadPrefix(source,packet,parts.ConfigOffset);
                Buffer.BlockCopy(header,0,packet,0,header.Length);
                Buffer.BlockCopy(entry,0,packet,parts.EntryOffset,entry.Length);
                Buffer.BlockCopy(tail,0,packet,parts.ConfigOffset,tail.Length);
                return packet;
            }
        }

        static void ReadPrefix(Stream stream, byte[] packet, int count)
        {
            for (int pos=0;pos<count;) {
                int n = stream.Read(packet,pos,count-pos);
                if (n <= 0) throw new EndOfStreamException("Truncated base packet.");
                pos += n;
            }
        }
    }
}
