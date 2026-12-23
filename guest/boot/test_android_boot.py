"""Build a tiny ARM64 self-test for the Piano Android launch path."""
from argparse import ArgumentParser
from pathlib import Path
import re
import struct
import subprocess
import tempfile

from build_android_guest import ANDROID_GUEST, BOOTCONFIG_MAGIC, build
from guest_packet import BASE, MIB, SOURCE, check

BOOTCONFIG = b'androidboot.hardware = "piano"\n'


def verify(blob, memory_mib, dtc, work):
    header = struct.unpack_from("<16I", blob)
    check(header[:5] == (0x31564750, 1, len(blob), ANDROID_GUEST, memory_mib * MIB), "PGV header")
    check(header[5] == 0 and header[8:11] == (3, 0, 1), "PGV entry, command and lend flag")
    (_, text, _), (ramdisk, address, size), (fdt, fdt_address, reserve) = [
        struct.unpack_from("<III", blob, 64 + 16 * i) for i in range(3)
    ]
    check(text == 0 and address == 2 * MIB and fdt_address == memory_mib * MIB - reserve, "Segment layout")
    magic_at = ramdisk + size - len(BOOTCONFIG_MAGIC)
    config_size, checksum = struct.unpack_from("<II", blob, magic_at - 8)
    config = blob[magic_at - 8 - config_size:magic_at - 8]
    check(blob[magic_at:magic_at + 12] == BOOTCONFIG_MAGIC and
          config.rstrip(b"\0") == BOOTCONFIG and sum(config) == checksum, "Bootconfig trailer")
    path = work / "test.dtb"
    path.write_bytes(blob[fdt:fdt + reserve])
    source = subprocess.check_output([str(dtc), "-I", "dtb", "-O", "dts", str(path)],
                                     text=True, timeout=15)

    def cells(node, prop):
        body = re.search(r"\b" + node + r"\s*\{([^{}]*)\}", source).group(1)
        values = re.search(r"\b" + prop + r"\s*=\s*<([^>]+)>", body).group(1)
        return [int(cell, 0) for cell in values.split()]

    check(cells("memory", "reg") == [0, BASE, 0, memory_mib * MIB], "DTB /memory")
    check(cells("chosen", "linux,initrd-start") == [0, BASE + address] and
          cells("chosen", "linux,initrd-end") == [0, BASE + address + size], "DTB initrd bounds")


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("--dtc", type=Path, required=True)
    parser.add_argument("--llvm", type=Path, default=Path("C:/Program Files/LLVM/bin"))
    parser.add_argument("--memory", type=int, default=2048)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="PianoAndroidTest-") as temp:
        work = Path(temp)
        image = work / "Image"
        ramdisk = work / "initramfs.cpio"
        config = work / "bootconfig"
        obj = work / "fixture.o"
        subprocess.run([str(args.llvm / "clang.exe"), "--target=aarch64-none-elf", "-c",
                        str(SOURCE / "AndroidBootFixture.S"), "-o", str(obj)], check=True, timeout=30)
        subprocess.run([str(args.llvm / "llvm-objcopy.exe"), "--only-section=.text", "-O", "binary",
                        str(obj), str(image)], check=True, timeout=30)
        cpio = b"070701" + b"".join(f"{field:08x}".encode() for field in
                                   (0, 0, 0, 0, 1, 0, 0, 0, 0, 0, 0, 11, 0)) + b"TRAILER!!!\0"
        ramdisk.write_bytes(cpio + bytes(-len(cpio) % 4))
        config.write_bytes(BOOTCONFIG)
        blob = build(image, ramdisk, config, args.dtc.resolve(), args.memory)
        verify(blob, args.memory, args.dtc.resolve(), work)
        with args.out.open("xb") as output:
            output.write(blob)
