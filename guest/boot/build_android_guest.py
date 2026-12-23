"""Build the direct-boot package for the Piano Android ARM64 guest."""
from argparse import ArgumentParser
from pathlib import Path
import struct
import subprocess
import tempfile

from guest_packet import (make_dtb, initrd_properties, stage_kernel, packet, aligned, check, MIB,
                          ANDROID_GUEST, ANDROID_PACKET_LIMIT, ANDROID_RAM_MAX, ANDROID_CPUS_MAX,
                          CPU_SHIFT, SOURCE)
BLOCK_FLAG = 4
BLOCK_PCI_FLAG = 16
GPU_FLAG = 32
VSOCK_FLAG = 64
CUTTLEFISH_CONSOLE_FLAG = 128
INTERACTIVE_FLAG = 256
SMP_FLAG = 1024
LARGE_DMA_FLAG = 2048
GPU_ARENA_FLAG = 4096
GPU_LARGE_ARENA_FLAG = 8192
DISPLAY_DMA_FLAG = 32768
CUTTLEFISH_CONSOLE_SLOTS = range(4, 24)
BLOCK_POOL = 2 * MIB
GPU_POOL = 32 * MIB
GPU_LARGE_POOL = 128 * MIB
GPU_DISPLAY_POOL = 384 * MIB
GPU_ARENA_SIZE = 16 * MIB
GPU_LARGE_ARENA_SIZE = 64 * MIB
BOOTCONFIG_MAGIC = b"#BOOTCONFIG\n"


def bounded_read(path, capacity):
    check(capacity > 0, "No space remains in the Android boot package")
    with path.open("rb") as source:
        data = source.read(capacity + 1)
    check(0 < len(data) <= capacity, f"{path.name} is empty or exceeds its size limit")
    return data


def android_initrd(ramdisk, config):
    check(not ramdisk.endswith(BOOTCONFIG_MAGIC), "Pass the ramdisk before attaching bootconfig")
    check(b"\0" not in config and config.strip(), "Expected a plain Android bootconfig file")
    config = config.replace(b"\r\n", b"\n").rstrip() + b"\n\0"
    check(len(config) <= 32767, "Bootconfig is too large")
    config += bytes(-(len(ramdisk) + len(config)) % 4)
    trailer = struct.pack("<II", len(config), sum(config)) + BOOTCONFIG_MAGIC
    return ramdisk + config + trailer


def android_dtb(dtc, work, memory, reserve, *, init="", bootargs="", virtio=None, gpu=False, vsock=False,
                cuttlefish_console=False, cpus=1, large_dma=False, gpu_arena=False, raw_gpu_fixture=False,
                large_gpu_arena=False, display_dma=False):
    devices = vdevices = ""
    pool_size = GPU_POOL if gpu or vsock or cuttlefish_console else BLOCK_POOL
    if large_dma:
        pool_size = GPU_DISPLAY_POOL if display_dma else GPU_LARGE_POOL
    arena_size = GPU_LARGE_ARENA_SIZE if large_gpu_arena else (GPU_ARENA_SIZE if gpu_arena else 0)
    if large_gpu_arena:
        pool_size += arena_size
    dma_size = pool_size - arena_size
    if virtio:
        # The pool is normal RAM from the guest perspective, reserved to the
        # VirtIO DMA API, and a separate SHARE parcel from the host perspective.
        pool = 0x80000000 + memory
        arena = pool + dma_size
        devices = f'''reserved-memory {{
            #address-cells = <2>;
            #size-cells = <2>;
            ranges;
            dma_pool: dma-pool@{pool:x} {{
                compatible = "restricted-dma-pool";
                reg = /bits/ 64 <{pool:#x} {pool_size:#x}>;
            }};
        }};'''
        if virtio == "pci":
            gpu_irq = "0x1000 0 0 1 &gic 0 3 1" if gpu else ""
            vsock_irq = "0x1800 0 0 1 &gic 0 4 1" if vsock else ""
            console_irq = " ".join(f"{slot << 11:#x} 0 0 1 &gic 0 5 1"
                                   for slot in CUTTLEFISH_CONSOLE_SLOTS) if cuttlefish_console else ""
            bar_size = 0x100000 if cuttlefish_console else 0x10000
            ranges = f"0x02000000 0 0x31000000 0 0x31000000 0 {bar_size:#x}"
            if gpu_arena and not raw_gpu_fixture:
                check(arena % arena_size == 0, "GPU shared BAR must be naturally aligned")
                cells = f"{arena >> 32:#x} {arena & 0xffffffff:#x}"
                ranges += f" 0x43000000 {cells} {cells} 0 {arena_size:#x}"
            devices += f'''pcie@30000000 {{
                compatible = "pci-host-ecam-generic";
                device_type = "pci";
                #address-cells = <3>;
                #size-cells = <2>;
                #interrupt-cells = <1>;
                reg = <0 0x30000000 0 0x100000>;
                bus-range = <0 0>;
                ranges = <{ranges}>;
                interrupt-map-mask = <0xf800 0 0 7>;
                interrupt-map = <0x800 0 0 1 &gic 0 2 1 {gpu_irq} {vsock_irq} {console_irq}>;
                dma-coherent;
                memory-region = <&dma_pool>;
            }};'''
        else:
            devices += '''virtio_mmio@b000000 {
                compatible = "virtio,mmio";
                reg = <0 0x0b000000 0 0x1000>;
                interrupts = <0 2 1>;
                dma-coherent;
                memory-region = <&dma_pool>;
            };'''
        vdevices = f'''block-dma {{
            vdevice-type = "shm";
            peer-default;
            dma_base = /bits/ 64 <0>;
            memory {{
                label = <0x50424c4b>;
                #address-cells = <2>;
                base = /bits/ 64 <{pool:#x}>;
            }};
        }};
        block-interrupt {{
            vdevice-type = "doorbell";
            label = <2>;
            generate = "/hypervisor/block-interrupt";
            peer-default;
            source-can-clear;
            interrupts = <0 2 1>;
        }};'''
    if gpu:
        vdevices += '''gpu-interrupt {
            vdevice-type = "doorbell";
            label = <3>;
            generate = "/hypervisor/gpu-interrupt";
            peer-default;
            source-can-clear;
            interrupts = <0 3 1>;
        };'''
    if vsock:
        vdevices += '''vsock-interrupt {
            vdevice-type = "doorbell";
            label = <4>;
            generate = "/hypervisor/vsock-interrupt";
            peer-default;
            source-can-clear;
            interrupts = <0 4 1>;
        };'''
    if cuttlefish_console:
        vdevices += '''console-interrupt {
            vdevice-type = "doorbell";
            label = <5>;
            generate = "/hypervisor/console-interrupt";
            peer-default;
            source-can-clear;
            interrupts = <0 5 1>;
        };'''
    visible_pool = dma_size if gpu_arena and not raw_gpu_fixture else pool_size
    return make_dtb(dtc, work, memory + (visible_pool if virtio else 0), reserve,
                    image_name="piano-android", init=init, bootargs=bootargs,
                    devices=devices, vdevices=vdevices, cpus=cpus)


def stage_gpu_kernel(kernel, memory, large_dma, llvm, work, large_gpu_arena=False, display_dma=False):
    first, second = struct.unpack_from("<2I", kernel)
    check(first == 0xfa405a4d and second >> 26 == 5 and struct.unpack_from("<Q", kernel, 8)[0] == 0,
          "GPU startup requires a direct ARM64 Linux Image with the EFI signature and entry branch")
    pool = 0x80000000 + memory
    dma_size = GPU_DISPLAY_POOL if display_dma else (GPU_LARGE_POOL if large_dma else GPU_POOL)
    arena_size = GPU_LARGE_ARENA_SIZE if large_gpu_arena else GPU_ARENA_SIZE
    if large_gpu_arena:
        dma_size += arena_size
    definitions = (f"-DGPU_DMA_HIGH={pool >> 32}", f"-DGPU_DMA_LOW={pool & 0xffffffff}",
                   f"-DGPU_DMA_BYTES={dma_size}", f"-DGPU_ARENA_BYTES={arena_size}",
                   f"-DGPU_RAM_BYTES={memory}")
    obj, code = work / "GpuEntry.o", work / "GpuEntry.bin"
    subprocess.run([llvm / "clang.exe", "--target=aarch64-none-elf", *definitions, "-c",
                    SOURCE / "AndroidGpuEntry.S", "-o", obj], check=True, timeout=30)
    subprocess.run([llvm / "llvm-objcopy.exe", "--only-section=.text", "-O", "binary", obj, code],
                   check=True, timeout=30)
    distance = aligned(len(kernel), 4)
    check(distance < 0x8000000, "GPU startup code is outside the ARM64 direct branch range")
    return (struct.pack("<I", 0x14000000 | (distance // 4)) + kernel[4:] +
            bytes(distance - len(kernel)) + code.read_bytes())


def build(image, ramdisk, bootconfig, dtc, memory_mib, vendor_ramdisk=None, virtio=None,
          console_command=None, gpu=False, vsock=False, cuttlefish_console=False, interactive=False, cpus=1,
          large_dma=False, gpu_arena=False, llvm=Path("C:/Program Files/LLVM/bin"), large_gpu_arena=False, display_dma=False):
    check(64 <= memory_mib <= ANDROID_RAM_MAX // MIB and memory_mib % 2 == 0,
          "Choose an even Android guest memory size between 64 and 16384 MiB")
    check(1 <= cpus <= ANDROID_CPUS_MAX, "Choose 1 to 8 Android guest vCPUs")
    check(not (gpu or vsock or cuttlefish_console) or virtio == "pci",
          "The Android display, vsock and Cuttlefish consoles require PCI VirtIO")
    check(not interactive or gpu, "An interactive session requires the GPU viewer")
    check(not large_dma or gpu, "A large DMA pool requires the Android VirtIO GPU")
    check(not gpu_arena or gpu, "The shared graphics arena requires VirtIO GPU")
    check(not large_gpu_arena or (gpu_arena and large_dma), "A 64 MiB graphics arena requires GPU arena and large DMA")
    check(not display_dma or large_gpu_arena, "Display DMA needs a large GPU arena")
    memory = memory_mib * MIB
    kernel = bounded_read(image, ANDROID_PACKET_LIMIT)
    check(len(kernel) >= 64 and kernel[56:60] == b"ARMd", "Expected an uncompressed ARM64 Image")
    entry, image_size, flags = struct.unpack_from("<QQQ", kernel, 8)
    check(entry <= 2 * MIB and entry % 4096 == 0 and
          image_size >= len(kernel) and image_size <= memory and (flags & 7) in (0, 2),
          "Unsupported ARM64 Image geometry or page size")
    capacity = ANDROID_PACKET_LIMIT - entry - len(kernel) - 2 * MIB
    archive = bounded_read(ramdisk, capacity)
    if vendor_ramdisk:
        # Android appends the generic ramdisk immediately after vendor data.
        archive = bounded_read(vendor_ramdisk, capacity - len(archive)) + archive
    config = bounded_read(bootconfig, 32767)
    config = b"\n".join(f'androidboot.ddr_size = "{memory_mib}MB"'.encode("ascii")
                        if line.partition(b"=")[0].strip() == b"androidboot.ddr_size" else line
                        for line in config.splitlines())
    initrd = android_initrd(archive, config)
    init_offset = aligned(entry + image_size, 2 * MIB)
    dtb_reserve = 2 * MIB
    check(init_offset + len(initrd) <= memory - dtb_reserve,
          "Kernel and Android ramdisk overlap the DTB reservation")
    with tempfile.TemporaryDirectory(prefix="PianoAndroid-") as directory:
        work = Path(directory)
        staged = (stage_gpu_kernel(kernel, memory, large_dma, llvm, work, large_gpu_arena, display_dma)
                  if gpu_arena else stage_kernel(kernel, entry))
        check(len(staged) <= init_offset, "The Android entry code overlaps its ramdisk")
        dtb = android_dtb(dtc, work, memory, dtb_reserve,
                          init=initrd_properties(init_offset, len(initrd)), bootargs=" bootconfig",
                          virtio=virtio, gpu=gpu, vsock=vsock, cuttlefish_console=cuttlefish_console,
                          cpus=cpus, large_dma=large_dma, gpu_arena=gpu_arena, large_gpu_arena=large_gpu_arena,
                          display_dma=display_dma)
    flags = 1 | (BLOCK_FLAG if virtio else 0) | (BLOCK_PCI_FLAG if virtio == "pci" else 0)
    if gpu:
        flags |= GPU_FLAG
    if vsock:
        flags |= VSOCK_FLAG
    if cuttlefish_console:
        flags |= CUTTLEFISH_CONSOLE_FLAG
    if interactive:
        flags |= INTERACTIVE_FLAG
    if cpus >= 2:
        flags |= SMP_FLAG
        if cpus > 2:
            flags |= cpus << CPU_SHIFT
    if large_dma:
        flags |= LARGE_DMA_FLAG
    if gpu_arena:
        flags |= GPU_ARENA_FLAG
    if large_gpu_arena:
        flags |= GPU_LARGE_ARENA_FLAG
    if display_dma:
        flags |= DISPLAY_DMA_FLAG
    command = b""
    if console_command:
        check(virtio, "A console command requires an Android virtual disk")
        command = bounded_read(console_command, 512).strip() + b"\r"
        check(len(command) <= 512 and all(0x20 <= byte <= 0x7e for byte in command[:-1]),
              "The console command must be one ASCII line")
    return packet(ANDROID_GUEST, memory, dtb, [(0, staged), (init_offset, initrd)],
                  command=command, flags=flags)


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("--image", type=Path, required=True, help="Piano Android guest's uncompressed ARM64 Image")
    parser.add_argument("--ramdisk", type=Path, required=True, help="Piano Android guest's prepared initramfs")
    parser.add_argument("--vendor-ramdisk", type=Path, help="Piano Android guest's vendor ramdisk")
    parser.add_argument("--bootconfig", type=Path, required=True, help="Piano Android guest boot configuration")
    parser.add_argument("--memory", type=int, default=2048, metavar="MIB")
    parser.add_argument("--cpus", type=int, choices=range(1, ANDROID_CPUS_MAX + 1), default=1)
    parser.add_argument("--dtc", type=Path, required=True)
    parser.add_argument("--llvm", type=Path, default=Path("C:/Program Files/LLVM/bin"))
    parser.add_argument("--virtio", nargs="?", const="pci", choices=("pci", "mmio"),
                        help="Describe the Gunyah VirtIO block device (default transport: PCI)")
    parser.add_argument("--gpu", action="store_true", help="Expose a VirtIO 2D display")
    parser.add_argument("--gpu-arena", action="store_true", help="Expose the experimental host-visible GPU BAR")
    parser.add_argument("--large-gpu-arena", action="store_true", help="Use 64 MiB of shared GPU memory with --gpu-arena --large-dma")
    parser.add_argument("--display-dma", action="store_true", help="Reserve 384 MiB for high-resolution DMA with --large-gpu-arena")
    parser.add_argument("--large-dma", action="store_true", help="Reserve a larger DMA pool for multi-window graphics")
    parser.add_argument("--vsock", action="store_true", help="Expose the local ADB vsock path")
    parser.add_argument("--cuttlefish-console", action="store_true", help="Expose Cuttlefish HVC devices")
    parser.add_argument("--interactive", action="store_true", help="Keep the guest alive while the viewer is connected")
    parser.add_argument("--console-command", type=Path, help="One debug command for the Android serial shell")
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    try:
        blob = build(args.image, args.ramdisk, args.bootconfig, args.dtc.resolve(), args.memory,
                     args.vendor_ramdisk, args.virtio, args.console_command, args.gpu, args.vsock,
                     args.cuttlefish_console, args.interactive, args.cpus, args.large_dma, args.gpu_arena,
                     args.llvm.resolve(), args.large_gpu_arena, args.display_dma)
        with args.out.open("xb") as output:
            output.write(blob)
    except (ValueError, OSError, subprocess.SubprocessError) as error:
        message = getattr(error, "stderr", None) or str(error)
        parser.exit(1, (message.decode(errors="replace") if isinstance(message, bytes) else message) + "\n")
