using System;
using System.Globalization;
using System.IO;
using System.Reflection;
using System.Text;

internal static class Program
{
    private sealed class Options
    {
        internal string Device = "PianoGunyahRmProbeGpu";
        internal string Packet;
        internal string Disk;
        internal string Renderer;
        internal string ProfileDirectory;
        internal int Cores = 2;
        internal int MemoryMiB = 4096;
        internal bool DisplayDma;
        internal bool DiskReadOnly;
        internal bool SelfTest;

        internal static Options Parse(string[] args)
        {
            var result = new Options();
            for (int i = 0; i < args.Length; ++i)
            {
                string arg = args[i];
                switch (arg)
                {
                    case "--device": result.Device = Next(args, ref i, arg); break;
                    case "--packet": result.Packet = Next(args, ref i, arg); break;
                    case "--disk": result.Disk = Next(args, ref i, arg); break;
                    case "--renderer": result.Renderer = Next(args, ref i, arg); break;
                    case "--profile-dir": result.ProfileDirectory = Next(args, ref i, arg); break;
                    case "--cores": result.Cores = Int32.Parse(Next(args, ref i, arg), CultureInfo.InvariantCulture); break;
                    case "--memory-mib": result.MemoryMiB = Int32.Parse(Next(args, ref i, arg), CultureInfo.InvariantCulture); break;
                    case "--display-dma": result.DisplayDma = true; break;
                    case "--readonly": result.DiskReadOnly = true; break;
                    case "--self-test": result.SelfTest = true; break;
                    default: throw new ArgumentException("Unknown option " + arg + "\n\n" + Usage());
                }
            }
            return result;
        }

        private static string Next(string[] args, ref int index, string option)
        {
            if (++index >= args.Length || args[index].StartsWith("--", StringComparison.Ordinal))
                throw new ArgumentException("Missing value for " + option);
            return args[index];
        }

        internal static string Usage()
        {
            return "WsaGunyahHost [--packet <.pgv> | --profile-dir <dir>] [--cores <n>] [--memory-mib <MiB>] [--display-dma] [--disk <.raw>] [--renderer <gfxstream_backend.dll>] [--readonly] [--device <name>]\n" +
                   "WsaGunyahHost --self-test --renderer <gfxstream_backend.dll>\n" +
                   "WsaGunyahHost --help";
        }
    }

    private static int Main(string[] args)
    {
        try
        {
            if (args.Length == 1 && args[0] == "--help")
            {
                Console.WriteLine(Options.Usage());
                return 0;
            }
            Options options = Options.Parse(args);
            if (options.SelfTest)
            {
                if (string.IsNullOrEmpty(options.Renderer))
                    throw new ArgumentException("--self-test requires --renderer");
                Console.WriteLine(WsaGraphicsProbe.Run(options.Renderer));
                return 0;
            }
            if (string.IsNullOrEmpty(options.Packet)) {
                if (string.IsNullOrEmpty(options.ProfileDirectory))
                    throw new ArgumentException("--packet or --profile-dir is required\n\n" + Options.Usage());
                options.Packet = Path.Combine(Path.GetTempPath(), "wsa-" + Guid.NewGuid().ToString("N") + ".pgv");
                File.WriteAllBytes(options.Packet, Wsa.Host.BootProfile.Load(options.ProfileDirectory,
                                    options.Cores, options.MemoryMiB, options.DisplayDma));
            }
            byte[] packet = File.ReadAllBytes(options.Packet);
            byte[] result;
            if (string.IsNullOrEmpty(options.Renderer))
            {
                result = PianoGunyahClient.RunGuest(options.Device, packet, options.Disk, options.DiskReadOnly);
            }
            else
            {
                MethodInfo worker = typeof(WsaGraphicsProbe).GetMethod("ServeGuest", BindingFlags.Public | BindingFlags.Static);
                if (worker == null)
                    throw new MissingMethodException("WsaGraphicsProbe.ServeGuest");
                result = PianoGunyahClient.RunGpuGuest(options.Device, packet, options.Disk,
                                                       options.DiskReadOnly, worker, options.Renderer);
            }
            return PrintResult(result);
        }
        catch (Exception error)
        {
            Console.Error.WriteLine(error);
            return 1;
        }
    }

    private static int PrintResult(byte[] result)
    {
        if (result == null || result.Length < 1440)
            throw new InvalidDataException("The kernel returned a truncated Guest result.");
        uint stage = BitConverter.ToUInt32(result, 8);
        uint status = BitConverter.ToUInt32(result, 12);
        uint cleanup = BitConverter.ToUInt32(result, 16);
        uint vmStatus = BitConverter.ToUInt32(result, 44);
        uint consoleBytes = Math.Min(BitConverter.ToUInt32(result, 52), (uint)(result.Length - 1440));
        string console = Encoding.UTF8.GetString(result, 1440, (int)consoleBytes);
        Console.WriteLine("Guest stage={0} ntstatus=0x{1:X8} cleanup=0x{2:X8} vm=0x{3:X8}",
                          stage, status, cleanup, vmStatus);
        if (console.Length != 0)
            Console.Write(console);
        return status == 0 && cleanup == 0 ? 0 : 1;
    }
}
