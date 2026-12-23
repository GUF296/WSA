"""Shared Gunyah guest DTB and PGV v1 builders."""
from pathlib import Path
import struct
import subprocess

SOURCE = Path(__file__).resolve().parent
BASE = 0x80000000
MIB = 1024 * 1024
PACKET_LIMIT = 48 * MIB
ANDROID_PACKET_LIMIT = 64 * MIB
ANDROID_GUEST = 3
ANDROID_RAM_4G = 4096 * MIB
RAM_4G_FLAG = 512
RAM_MIB_FLAG = 16384
ANDROID_RAM_MAX = 16384 * MIB
ANDROID_CPUS_MAX = 8
CPU_SHIFT = 16


def check(value, message):
    if not value:
        raise ValueError(message)


def aligned(value, alignment):
    return (value + alignment - 1) & -alignment


def make_dtb(dtc, work, memory, capacity, *, image_name, init="", bootargs="", framebuffer="",
             devices="", vdevices="", cpus=1):
    source = (SOURCE / "Guest.dts.in").read_text(encoding="utf-8")
    gicr_bytes = cpus * 0x20000
    max_memory = max(ANDROID_RAM_4G, memory)
    check(1 <= cpus <= ANDROID_CPUS_MAX, "Invalid vCPU count")
    secondary = "".join("""
        cpu@%x {
            device_type = "cpu";
            compatible = "arm,armv8";
            reg = <0 %d>;
            enable-method = "psci";
        };""" % (i, i) for i in range(1, cpus))
    replacements = {"RAM": f"{memory >> 32:#x} {memory & 0xffffffff:#x}",
                    "MAX_RAM": f"{max_memory >> 32:#x} {max_memory & 0xffffffff:#x}",
                    "CPU_COUNT": str(cpus), "SECONDARY_CPU": secondary,
                    "GICR_BASE": hex(0x3fff0000 - gicr_bytes), "GICR_BYTES": hex(gicr_bytes),
                    "IMAGE_NAME": image_name, "INITRD": init,
                    "BOOTARGS": bootargs, "FRAMEBUFFER": framebuffer, "DEVICES": devices, "VDEVICES": vdevices}
    for key, value in replacements.items():
        source = source.replace(f"@{key}@", value)
    (work / "guest.dts").write_text(source, encoding="ascii")
    subprocess.run([str(dtc), "-I", "dts", "-O", "dtb", "-o", "guest.dtb", "guest.dts"],
                   cwd=work, check=True, capture_output=True, timeout=30)
    blob = (work / "guest.dtb").read_bytes()
    check(struct.unpack_from(">II", blob) == (0xd00dfeed, len(blob)), "Invalid DTB length")
    check(len(blob) <= capacity, "DTB exceeds its reservation")
    return blob.ljust(capacity, b"\0")


def initrd_properties(start, size):
    return (f"linux,initrd-start = /bits/ 64 <{BASE + start:#x}>; "
            f"linux,initrd-end = /bits/ 64 <{BASE + start + size:#x}>;")


def stage_kernel(kernel, entry):
    if entry:
        # RM can fall back to the memory base. Keep the DTB in x0.
        stub = struct.pack("<IIQ", 0x58000050, 0xd61f0200, BASE + entry)
        return stub.ljust(entry, b"\0") + kernel
    return kernel


def packet(kind, memory, dtb, sections, command=b"", flags=1):
    # PGV1 section addresses are 32-bit offsets. Keep boot data in the
    # first 4 GiB, even when the RM maps a larger 64-bit guest RAM parcel.
    if kind == ANDROID_GUEST:
        check(0 < memory <= ANDROID_RAM_MAX, "Invalid Android RAM size")
    dtb_at = min(memory, ANDROID_RAM_4G) - len(dtb)
    sections = [*sections, (dtb_at, dtb)]
    offset = 64 + 16 * len(sections) + len(command)
    length = offset + sum(len(data) for _, data in sections)
    limit = ANDROID_PACKET_LIMIT if kind == ANDROID_GUEST else PACKET_LIMIT
    check(length <= limit, f"Kernel, ramdisk and DTB exceed the {limit // MIB} MiB PGV limit")
    descriptors = bytearray()
    contents = bytearray()
    for guest, data in sections:
        check(0 <= guest and data and guest + len(data) <= memory, "Section falls outside guest memory")
        check(guest + len(data) <= ANDROID_RAM_4G, "PGV1 section exceeds low boot memory")
        descriptors.extend(struct.pack("<4I", offset, guest, len(data), 0))
        contents.extend(data)
        offset += len(data)
    if kind == ANDROID_GUEST and memory == ANDROID_RAM_4G:
        # The v1 header has a 32-bit byte count. An explicit flag disambiguates 4 GiB.
        memory = 0
        flags |= RAM_4G_FLAG
    elif kind == ANDROID_GUEST and memory > ANDROID_RAM_4G:
        check(not memory % MIB, "Large Android RAM must be in whole MiB")
        memory //= MIB
        flags |= RAM_MIB_FLAG
    header = struct.pack("<16I", 0x31564750, 1, length, kind, memory, 0, dtb_at, len(dtb),
                         len(sections), len(command), flags, 0, 0, BASE, 0, 0)
    return header + descriptors + command + contents
