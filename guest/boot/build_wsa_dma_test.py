# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Build a separate large-DMA boot tree for the exact Android 16 GKI test packet.

The source fix is android-6.12-restricted-dma.patch. For this prebuilt, use
the guest's zeroed vmalloc allocator directly for the CPU-only slot table.
No disk image, host binary or installed base packet is opened for writing.
"""
import argparse
import hashlib
import json
from pathlib import Path
import struct
import sys

if sys.flags.isolated:
    sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_wsa_display_dma import verify

IMAGE_SHA = "f722bdd809bfd3485917a564b053b8a6d4938408734091f420c3297a8e3b20c8"
# Normal and allocation-profiling paths, then failure to allocate ->areas.
CALLS = ((0x53da40, 0x0fc1c0, 0x2a4e10),
         (0x53db88, 0x0fc1c0, 0x2a4e10),
         (0x53dbd4, 0x0a1d38, 0x0b4128))
SYMBOLS = {"_text": 0, "rmem_swiotlb_device_init": 0x53d9c0,
           "__kmalloc_noprof": 0xfc1c0, "kfree": 0xa1d38,
           "vzalloc_noprof": 0x2a4e10, "kvfree": 0x0b4128}


def require(ok, msg):
    if not ok:
        raise ValueError(msg)


def call(pc, dst):
    offset = dst - pc
    require(offset % 4 == 0 and -(1 << 27) <= offset < (1 << 27), "Invalid ARM64 call")
    return struct.pack("<I", 0x94000000 | ((offset >> 2) & 0x3ffffff))


def build_test_packet(base, symbols):
    offset, _, length, _ = struct.unpack_from("<4I", base, 64)
    require(base[:4] == b"PGV1" and offset == 112 and len(base) == 66120424,
            "Expected the Android Vulkan test base")
    branch, = struct.unpack_from("<I", base, offset)
    end = offset + (branch & 0x3ffffff) * 4
    require(branch >> 26 == 5 and offset < end < offset + length, "Invalid GPU entry")
    image = b"MZ\x40\xfa" + base[offset + 4:end]
    require(hashlib.sha256(image).hexdigest() == IMAGE_SHA, "Unexpected GKI build")
    found = {}
    for line in symbols.splitlines():
        fields = line.split()
        if len(fields) == 3 and fields[2] in SYMBOLS and fields[1] in ("t", "T"):
            found[fields[2]] = int(fields[0], 16)
    require("_text" in found and {k: v-found["_text"] for k, v in found.items()} == SYMBOLS,
            "System.map does not match this GKI")
    packet = bytearray(base)
    for pc, old, new in CALLS:
        require(image[pc:pc+4] == call(pc, old), "Unexpected slot operation")
        # Existing x0 is size in bytes for vzalloc or slot pointer for kvfree.
        # Leave the other allocations, allocation hooks and DMA pages intact.
        packet[offset+pc:offset+pc+4] = call(pc, new)
    return packet


def make_tree(runtime, system_map, output):
    require(__debug__, "Run Python without -O for profile checks")
    base = (runtime / "Android-2C-2048.pgv").read_bytes()
    packet = build_test_packet(base, system_map.read_text(encoding="ascii"))
    profiles = sorted((runtime / "Profiles-Display").glob("Android-*C-*.json"))
    require(len(profiles) == 72, "Incomplete set of hardware profiles")
    for profile in profiles:
        verify(profile, 384)
        header = json.loads(profile.read_bytes())
        require(header["BaseLength"] == len(packet) and header["EntryOffset"] == 42031728,
                "Profile belongs to a different kernel")
    output.mkdir(parents=True, exist_ok=True)
    target = output / "Android-2C-2048.pgv"
    require(not target.exists(), "Choose a fresh destination for the test packet")
    with target.open("xb") as stream:
        stream.write(packet)
    dest = output / "Profiles-Display"
    dest.mkdir()
    for profile in profiles:
        with (dest / profile.name).open("xb") as stream:
            stream.write(profile.read_bytes())
    print(f"{len(profiles)} profiles, 384 MiB restricted DMA, 64 MiB BAR")
    print(hashlib.sha256(packet).hexdigest(), target)


if __name__ == "__main__":
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument("runtime", type=Path)
    ap.add_argument("system_map", type=Path)
    ap.add_argument("output", type=Path)
    args = ap.parse_args()
    make_tree(args.runtime, args.system_map, args.output)
