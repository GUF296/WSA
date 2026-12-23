"""Build compact Vulkan boot profiles from the working 2 CPU, 2 GiB PGV."""
from argparse import ArgumentParser
from base64 import b64encode
import json
from pathlib import Path
import struct
import tempfile

from build_android_guest import build, BOOTCONFIG_MAGIC
from guest_packet import ANDROID_CPUS_MAX, ANDROID_GUEST, MIB, check

MEMORY = (2048, 2304, 2560, 3072, 4096, 6144, 8192, 12288, 16384)
HEADER = 64 + 3 * 16


def unpack_base(base, work):
    h = struct.unpack_from("<16I", base)
    check(h[:5] == (0x31564750, 1, len(base), ANDROID_GUEST, 2048 * MIB)
          and h[8:11] == (3, 0, 15861), "Expected the working 2C/2048 Vulkan PGV")
    image, _, kernel_size, _ = struct.unpack_from("<4I", base, 64)
    init, _, init_length, _ = struct.unpack_from("<4I", base, 80)
    check(image == HEADER and image + kernel_size == init, "Unexpected kernel location")
    branch, = struct.unpack_from("<I", base, image)
    entry = image + 4 * (branch & 0x3ffffff)
    check(branch >> 26 == 5 and image < entry < init and base[image+56:image+60] == b"ARMd",
          "Missing ARM64 GPU entry")
    rd = base[init:init + init_length]
    check(rd.endswith(BOOTCONFIG_MAGIC), "Missing Android bootconfig")
    size, checksum = struct.unpack_from("<II", rd, -20)
    config = rd[-20-size:-20]
    check(0 < size <= 32767 and sum(config) == checksum, "Invalid bootconfig")
    (work / "Image").write_bytes(struct.pack("<I", 0xfa405a4d) + base[image+4:entry])
    (work / "Ramdisk").write_bytes(rd[:-20-size])
    (work / "Bootconfig").write_bytes(config.rstrip(b"\0"))
    return entry, init, init + len(rd) - 20 - size


def build_profiles(path, output, dtc, llvm, memory=MEMORY, cpus=range(1, ANDROID_CPUS_MAX + 1),
                   display_dma=False):
    base = path.read_bytes()
    output.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="WsaProfiles-") as tmp:
        work = Path(tmp)
        entry, init, config = unpack_base(base, work)
        # Validate the untouched template before generating any deltas. The
        # display profile needs its own delta even at the original 2C/2 GiB.
        combos = [(m, c) for m in memory for c in cpus if display_dma or (m, c) != (2048, 2)]
        for index, (mib, count) in enumerate([(2048, 2)] + combos):
            blob = build(work / "Image", work / "Ramdisk", work / "Bootconfig", dtc, mib,
                         virtio="pci", gpu=True, vsock=True, cuttlefish_console=True, interactive=True,
                         cpus=count, large_dma=True, gpu_arena=True, large_gpu_arena=True, llvm=llvm,
                         display_dma=display_dma and index != 0)
            if index == 0:
                check(blob == base, "Template does not match this kernel, bootconfig or DTB generator")
                continue
            # Only the PGV header, GPU entry constants, bootconfig and FDT vary.
            # The kernel and virtio-gpu overlay remain in the original PGV.
            check(blob[HEADER:entry] == base[HEADER:entry] and blob[init:config] == base[init:config],
                  "Unexpected change to shared boot data")
            fields = dict(BaseLength=len(base), Length=len(blob), EntryOffset=entry, ConfigOffset=config)
            fields.update({k: b64encode(data).decode("ascii") for k, data in (
                ("Header", blob[:HEADER]), ("Entry", blob[entry:init]), ("Tail", blob[config:].rstrip(b"\0")))})
            (output / f"Android-{count}C-{mib}.json").write_text(json.dumps(fields) + "\n", encoding="ascii")
            print(f"{count} vCPU, {mib} MiB", flush=True)


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("--base", required=True, type=Path)
    parser.add_argument("--out", required=True, type=Path)
    parser.add_argument("--dtc", required=True, type=Path)
    parser.add_argument("--llvm", type=Path, default=Path("C:/Program Files/LLVM/bin"))
    parser.add_argument("--display-dma", action="store_true", help="Build the separate Profiles-Display directory")
    args = parser.parse_args()
    build_profiles(args.base, args.out, args.dtc.resolve(), args.llvm.resolve(), display_dma=args.display_dma)
