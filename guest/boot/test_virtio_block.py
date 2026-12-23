"""Build an ARM64 guest and blank raw disk for the VirtIO device checks."""
from argparse import ArgumentParser
from pathlib import Path
import subprocess
import tempfile

from build_android_guest import android_dtb, BLOCK_FLAG, BLOCK_PCI_FLAG, GPU_FLAG, GPU_ARENA_FLAG
from guest_packet import ANDROID_GUEST, MIB, SOURCE, packet

if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("--dtc", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--llvm", type=Path, default=Path("C:/Program Files/LLVM/bin"))
    kind = parser.add_mutually_exclusive_group()
    kind.add_argument("--gpu-arena", action="store_true", help="Test the host-visible VirtIO GPU BAR instead")
    kind.add_argument("--gpu-control", action="store_true", help="Test PCI enumeration of the two-dimensional GPU")
    kind.add_argument("--gpu-3d", action="store_true", help="Exercise the gfxstream command and fence path")
    parser.add_argument("--gpu-transfer", action="store_true", help="Verify renderer pixels return to guest backing")
    args = parser.parse_args()
    if args.gpu_transfer and not args.gpu_3d:
        parser.error("--gpu-transfer requires --gpu-3d")
    with tempfile.TemporaryDirectory(prefix="PianoVirtioBlock-") as tmp:
        work = Path(tmp)
        linker = work / "layout.ld"
        linker.write_text("SECTIONS { . = 0x80000000; .text : { *(.text.start) *(.text*) *(.rodata*) } }")
        obj, elf, binary = [work / name for name in ("block.o", "block.elf", "block.bin")]
        arena = args.gpu_arena or args.gpu_3d
        gpu = arena or args.gpu_control
        fixture = "VirtioGpuFixture.c" if gpu else "VirtioBlockFixture.c"
        defines = ["-DGPU_CONTROL=1"] if args.gpu_control else (["-DGPU_3D=1"] if args.gpu_3d else [])
        if args.gpu_transfer:
            defines.append("-DGPU_TRANSFER=1")
        subprocess.run([args.llvm / "clang.exe", "--target=aarch64-none-elf", "-O2",
                        "-ffreestanding", "-fno-stack-protector", *defines, "-c",
                        SOURCE / fixture, "-o", obj], check=True)
        subprocess.run([args.llvm / "ld.lld.exe", "-T", linker, "-e", "_start", "-o", elf, obj], check=True)
        subprocess.run([args.llvm / "llvm-objcopy.exe", "-O", "binary", elf, binary], check=True)
        flags = 1 | BLOCK_FLAG
        if gpu:
            flags |= BLOCK_PCI_FLAG | GPU_FLAG
        if arena:
            flags |= GPU_ARENA_FLAG
        dtb = android_dtb(args.dtc.resolve(), work, 128 * MIB, 16 * 1024,
                          virtio="pci" if gpu else "mmio", gpu=gpu, gpu_arena=arena, raw_gpu_fixture=arena)
        blob = packet(ANDROID_GUEST, 128 * MIB, dtb, [(0, binary.read_bytes())], flags=flags)
    args.out.mkdir()
    name = "GpuFixture" if gpu else "BlockFixture"
    (args.out / (name + ".pgv")).write_bytes(blob)
    (args.out / (name + ".raw")).write_bytes(bytes(MIB))
