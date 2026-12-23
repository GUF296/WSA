"""Create a sparse GPT VirtIO disk for the Piano Android guest."""
from argparse import ArgumentParser
from dataclasses import dataclass
from pathlib import Path
import ctypes
from ctypes import wintypes
import os
import shutil
import struct
from uuid import UUID, uuid4
from zlib import crc32

from guest_packet import MIB, aligned, check

SECTOR = 512
GPT_ENTRIES = 128
ENTRY_SIZE = 128
GPT_TYPE_LINUX = UUID("0fc63daf-8483-4772-8e79-3d69d8477de4")
SPARSE_MAGIC = 0xed26ff3a
CHUNK_RAW, CHUNK_FILL, CHUNK_SKIP, CHUNK_CRC32 = range(0xcac1, 0xcac5)
BUFFER_BYTES = MIB
SPARSE_FILE = 0x900c4


@dataclass
class Partition:
    name: str
    source: Path | None
    minimum: int
    first: int = 0
    sectors: int = 0


def sparse_header(file):
    header = file.read(28)
    if len(header) < 4 or struct.unpack_from("<I", header)[0] != SPARSE_MAGIC:
        file.seek(0)
        return None
    check(len(header) == 28, "Truncated Android sparse header")
    _, major, _, file_header, chunk_header, block, blocks, chunks, checksum = struct.unpack("<I4H4I", header)
    check(major == 1 and file_header >= 28 and chunk_header >= 12 and
          block >= SECTOR and block % SECTOR == 0 and blocks and chunks,
          "Invalid Android sparse geometry")
    file.seek(file_header)
    return block, blocks, chunks, chunk_header, checksum


def input_size(path):
    with path.open("rb") as file:
        sparse = sparse_header(file)
        return sparse[0] * sparse[1] if sparse else os.fstat(file.fileno()).st_size


def write_sparse(source, output, sparse):
    block_size, blocks, chunks, chunk_header_size, expected_crc = sparse
    input_length = os.fstat(source.fileno()).st_size
    logical_blocks = 0
    checksum = 0
    check_crc = bool(expected_crc)

    for _ in range(chunks):
        header = source.read(chunk_header_size)
        check(len(header) == chunk_header_size, "Missing Android sparse chunk")
        kind, _, block_count, total_bytes = struct.unpack_from("<HHII", header)
        data_bytes = total_bytes - chunk_header_size
        check(0 <= data_bytes <= input_length - source.tell(), "Sparse chunk exceeds the image")
        payload = block_count * block_size
        logical_blocks += block_count
        check(logical_blocks <= blocks, "Sparse chunk exceeds the partition")
        if kind == CHUNK_RAW:
            check(data_bytes == payload, "Malformed raw chunk")
            for remaining in range(payload, 0, -BUFFER_BYTES):
                read = source.read(min(remaining, BUFFER_BYTES))
                output.write(read)
                if check_crc:
                    checksum = crc32(read, checksum)
        elif kind in (CHUNK_SKIP, CHUNK_FILL):
            check(data_bytes == (4 if kind == CHUNK_FILL else 0), "Malformed fill or skip chunk")
            value = source.read(4) if kind == CHUNK_FILL else bytes(4)
            data = value * (BUFFER_BYTES // 4)
            if value == bytes(4):
                output.seek(payload, os.SEEK_CUR)
            for remaining in range(payload, 0, -BUFFER_BYTES):
                part = data[:remaining]
                if value != bytes(4):
                    output.write(part)
                if check_crc:
                    checksum = crc32(part, checksum)
                elif value == bytes(4):
                    break
        elif kind == CHUNK_CRC32:
            check(block_count == 0 and data_bytes == 4, "Malformed sparse CRC chunk")
            recorded_crc = struct.unpack("<I", source.read(4))[0]
            if check_crc:
                check(recorded_crc == checksum, "Sparse chunk CRC mismatch")
        else:
            raise ValueError(f"Unknown sparse chunk {kind:#x}")
    check(logical_blocks == blocks, "Sparse image is missing blocks")
    if check_crc:
        check(checksum == expected_crc, "Sparse image CRC mismatch")


def mark_sparse(output):
    if os.name != "nt":
        return
    import msvcrt

    ioctl = ctypes.WinDLL("kernel32", use_last_error=True).DeviceIoControl
    ioctl.argtypes = (wintypes.HANDLE, wintypes.DWORD, ctypes.c_void_p, wintypes.DWORD,
                      ctypes.c_void_p, wintypes.DWORD, ctypes.POINTER(wintypes.DWORD), ctypes.c_void_p)
    ioctl.restype = wintypes.BOOL
    done = wintypes.DWORD()
    if not ioctl(msvcrt.get_osfhandle(output.fileno()), SPARSE_FILE, None, 0, None, 0, ctypes.byref(done), None):
        raise ctypes.WinError(ctypes.get_last_error())


def table_header(lba, backup, entries_lba, last_data, guid, entries_checksum):
    header = bytearray(struct.pack("<8s4I4Q16sQ3I", b"EFI PART", 0x10000, 92, 0, 0,
                                   lba, backup, 34, last_data, guid, entries_lba,
                                   GPT_ENTRIES, ENTRY_SIZE, entries_checksum))
    struct.pack_into("<I", header, 16, crc32(header))
    return header.ljust(SECTOR, b"\0")


def create(output, parts):
    check(output.suffix.lower() == ".raw", "Choose a new .raw virtual disk file")
    if os.name == "nt":
        check(len(output.resolve().drive) == 2 and output.resolve().drive.endswith(":"),
              "Choose a local drive path for the virtual disk")
    check(0 < len(parts) <= GPT_ENTRIES and len({part.name for part in parts}) == len(parts),
          "GPT partition names must be unique")
    offsets = bytearray()
    lba = MIB // SECTOR
    for part in parts:
        title = part.name.encode("utf-16-le")
        check(0 < len(title) <= 72, "GPT partition name length is invalid")
        length = max(input_size(part.source) if part.source else 0, part.minimum)
        check(0 < length <= 64 * 1024 * MIB, "Invalid Android partition length")
        part.first, part.sectors = lba, aligned(length, MIB) // SECTOR
        offsets.extend(struct.pack("<16s16s3Q72s", GPT_TYPE_LINUX.bytes_le, uuid4().bytes_le,
                                   lba, lba + part.sectors - 1, 0, title))
        lba += part.sectors
    table = offsets.ljust(GPT_ENTRIES * ENTRY_SIZE, b"\0")
    backup_table = lba
    backup_header = backup_table + len(table) // SECTOR
    last_usable = backup_table - 1
    guid = uuid4().bytes_le
    entries_crc = crc32(table)

    with output.open("x+b") as disk:
        mark_sparse(disk)
        disk.truncate((backup_header + 1) * SECTOR)
        mbr = bytearray(SECTOR)
        struct.pack_into("<BBBBBBBBII", mbr, 446, 0, 0, 2, 0, 0xee, 0xff, 0xff, 0xff,
                         1, min(backup_header, 0xffffffff))
        mbr[510:512] = b"\x55\xaa"
        disk.write(mbr)
        disk.write(table_header(1, backup_header, 2, last_usable, guid, entries_crc))
        disk.write(table)
        for part in parts:
            if part.source:
                disk.seek(part.first * SECTOR)
                with part.source.open("rb") as source:
                    sparse = sparse_header(source)
                    if sparse:
                        write_sparse(source, disk, sparse)
                    else:
                        shutil.copyfileobj(source, disk, BUFFER_BYTES)
                check(disk.tell() <= (part.first + part.sectors) * SECTOR, "Partition input grew during assembly")
            print(f"{part.name} {part.first} {part.sectors}", flush=True)
        disk.seek(backup_table * SECTOR)
        disk.write(table)
        disk.write(table_header(backup_header, 1, backup_table, last_usable, guid, entries_crc))
        disk.flush()
        os.fsync(disk.fileno())


def android_partitions(images, fresh_userdata=False):
    fields = ("boot", "init_boot", "vendor_boot", "vbmeta", "vbmeta_system",
              "vbmeta_system_dlkm", "vbmeta_vendor_dlkm")
    normal = [Partition(name + "_a", images / (name + ".img"), MIB) for name in fields]
    return [Partition("misc", None, MIB), *normal, Partition("metadata", None, 64 * MIB),
            Partition("super", images / "super.img", MIB),
            Partition("userdata", None if fresh_userdata else images / "userdata.img", 8192 * MIB),
            Partition("frp", None, MIB)]


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("--images", type=Path, help="Matched AOSP Android image contents")
    parser.add_argument("--fresh-userdata", action="store_true", help="Leave userdata empty for Android first-boot formatting")
    parser.add_argument("--probe", action="store_true", help="Create a tiny disk with a single diagnostic partition")
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    if bool(args.images) == args.probe:
        parser.error("Choose either --images or --probe")
    if args.fresh_userdata and not args.images:
        parser.error("--fresh-userdata requires --images")
    parts = [Partition("piano_probe", None, MIB)] if args.probe else android_partitions(args.images, args.fresh_userdata)
    create(args.out, parts)
