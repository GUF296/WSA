# SPDX-License-Identifier: BSD-2-Clause-Patent
"""Check compact WSA profile entry constants, DMA pool and 64-bit PCI BAR offline."""
import argparse
import base64
import json
from pathlib import Path
import re
import struct


def verify(profile, dma_mib):
    parts = json.loads(profile.read_bytes())
    header, entry, tail = (base64.b64decode(parts[key], validate=True) for key in ("Header", "Entry", "Tail"))
    cpu, ram = map(int, re.fullmatch(r"Android-(\d)C-(\d+)", profile.stem).groups())
    flags, = struct.unpack_from("<I", header, 40)
    ram <<= 20
    pool = 0x80000000 + ram
    dma = dma_mib << 20
    bar = 64 << 20
    arena = pool + dma
    assert bool(flags & 32768) == (dma_mib == 384)
    assert flags & (8192 | 4096 | 2048) == 8192 | 4096 | 2048
    assert (flags >> 16 & 15 or (2 if flags & 1024 else 1)) == cpu
    assert arena % bar == 0
    literals = struct.pack("<QQIIII", ram + dma + bar, ram + dma, pool >> 32,
                           pool & 0xffffffff, dma + bar, dma)
    assert entry.count(literals) == 1, "The ARM64 entry must expose only the DMA prefix to Linux"
    start, = struct.unpack_from("<I", header, 96)
    fdt = tail[start - parts["ConfigOffset"]:]
    magic, size, dt, strings = struct.unpack_from(">4I", fdt)
    assert magic == 0xd00dfeed and 40 <= dt < strings < size <= 2 << 20
    fdt = fdt.ljust(size, b"\0")
    nodes, props = [], {}
    while dt < strings:
        token, = struct.unpack_from(">I", fdt, dt)
        dt += 4
        if token == 1:
            end = fdt.index(0, dt)
            nodes.append(fdt[dt:end].decode())
            dt = (end + 4) & ~3
        elif token == 2:
            nodes.pop()
        elif token == 3:
            length, name_at = struct.unpack_from(">II", fdt, dt)
            dt += 8
            name_at += strings
            name = fdt[name_at:fdt.index(0, name_at)].decode()
            props["/".join(nodes), name] = fdt[dt:dt + length]
            dt = (dt + length + 3) & ~3
        elif token == 9:
            assert not nodes
            break
        else:
            assert token == 4
    else:
        raise ValueError("No FDT_END")
    dma_node = f"/reserved-memory/dma-pool@{pool:x}"
    assert props[dma_node, "compatible"] == b"restricted-dma-pool\0"
    assert props[dma_node, "reg"] == struct.pack(">QQ", pool, dma + bar)
    assert props[dma_node, "phandle"] == props["/pcie@30000000", "memory-region"]
    pci = props["/pcie@30000000", "ranges"]
    assert pci.endswith(struct.pack(">IQQQ", 0x43000000, arena, arena, bar))
    memory = next(n for (n, k), val in props.items() if k == "device_type" and val == b"memory\0")
    assert props[memory, "reg"] == struct.pack(">QQ", 0x80000000, ram + dma)
    return cpu, ram >> 20


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("--dma", type=int, choices=(128, 384), required=True)
    args = parser.parse_args()
    configs = set()
    for profile in sorted(args.directory.glob("Android-*C-*.json")):
        try:
            configs.add(verify(profile, args.dma))
        except Exception as error:
            raise RuntimeError(f"Invalid entry or FDT in {profile}") from error
    expected = {(c, m) for c in range(1, 9) for m in (2048, 2304, 2560, 3072, 4096, 6144, 8192, 12288, 16384)}
    if args.dma == 128:
        expected.remove((2, 2048))  # The original PGV supplies the base profile.
    assert configs == expected, (expected - configs, configs - expected)
    print(f"Verified {len(configs)} DMA profiles at {args.dma} MiB with a 64 MiB GPU BAR.")
