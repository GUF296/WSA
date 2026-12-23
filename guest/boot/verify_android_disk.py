"""Verify a Piano Android disk file against the Android build artifacts."""
from argparse import ArgumentParser
from hashlib import sha256
from pathlib import Path
import os
import struct
from zlib import crc32

from guest_packet import check
from make_android_disk import android_partitions, sparse_header, write_sparse, SECTOR, BUFFER_BYTES


class CompareDisk:
    def __init__(self, disk, label):
        self.disk = disk
        self.label = label

    def write(self, data):
        check(self.disk.read(len(data)) == data, f"Payload mismatch in {self.label}")

    def seek(self, amount, whence=os.SEEK_CUR):
        return self.disk.seek(amount, whence)


def partitions(disk, lba):
    disk.seek(lba * SECTOR)
    header = bytearray(disk.read(SECTOR))
    check(header[:8] == b"EFI PART", "Missing GPT signature")
    _, _, size, expected = struct.unpack_from("<8sIII", header)
    check(92 <= size <= SECTOR, "Invalid GPT header size")
    header[16:20] = bytes(4)
    check(crc32(header[:size]) == expected, "GPT header CRC mismatch")
    table, count, entry, expected = struct.unpack_from("<QIII", header, 72)
    own_lba, other_lba, first_lba, last_lba = struct.unpack_from("<4Q", header, 24)
    check(own_lba == lba and count == 128 and entry == 128, "Unexpected GPT geometry")
    disk.seek(table * SECTOR)
    entries = disk.read(count * entry)
    check(len(entries) == count * entry and crc32(entries) == expected, "GPT table CRC mismatch")
    result = {}
    for offset in range(0, len(entries), entry):
        if entries[offset:offset + 16] == bytes(16):
            continue
        first, last = struct.unpack_from("<QQ", entries, offset + 32)
        name = entries[offset + 56:offset + entry].decode("utf-16-le").rstrip("\0")
        check(name and name not in result and first_lba <= first <= last <= last_lba,
              "Invalid GPT partition bounds or name")
        result[name] = (first, last)
    return other_lba, result


def super_names(disk, sector):
    disk.seek(sector * SECTOR + 4096)
    geometry = bytearray(disk.read(4096))
    magic, size = struct.unpack_from("<II", geometry)
    check(magic == 0x616c4467 and 52 <= size <= 4096, "Invalid Android super geometry")
    checksum = bytes(geometry[8:40])
    geometry[8:40] = bytes(32)
    check(sha256(geometry[:size]).digest() == checksum, "Android super geometry checksum mismatch")
    metadata_size, slots = struct.unpack_from("<II", geometry, 40)
    check(1 <= slots <= 4 and 512 <= metadata_size <= 1024**2, "Invalid Android super slot geometry")

    disk.seek(sector * SECTOR + 3 * 4096)
    header = bytearray(disk.read(metadata_size))
    magic, major, _, header_size = struct.unpack_from("<IHHI", header)
    check(magic == 0x414c5030 and major == 10 and 128 <= header_size <= metadata_size,
          "Invalid Android super metadata header")
    header_hash = bytes(header[12:44])
    header[12:44] = bytes(32)
    tables_size, = struct.unpack_from("<I", header, 44)
    check(header_size + tables_size <= metadata_size and
          sha256(header[:header_size]).digest() == header_hash and
          sha256(header[header_size:header_size + tables_size]).digest() == header[48:80],
          "Android super metadata checksum mismatch")
    offset, count, entry = struct.unpack_from("<3I", header, 80)
    check(entry >= 36 and offset + count * entry <= tables_size, "Invalid Android partition descriptor")
    start = header_size + offset
    return [header[start + i * entry:start + i * entry + 36].rstrip(b"\0").decode("ascii")
            for i in range(count)]


def verify(path, images, fresh_userdata=False):
    check(path.is_file() and path.suffix.lower() == ".raw", "Select a .raw virtual disk file")
    with path.open("rb") as disk:
        size = os.fstat(disk.fileno()).st_size
        check(size % SECTOR == 0, "Virtual disk size is not sector aligned")
        other, primary = partitions(disk, 1)
        check(other == size // SECTOR - 1, "GPT backup header is not at end of file")
        first, backup = partitions(disk, other)
        check(first == 1 and primary == backup, "GPT backup differs from primary table")
        if images:
            parts = android_partitions(images, fresh_userdata)
            expected = {part.name for part in parts}
            check(set(primary) in (expected, expected - {"frp"}), "Unexpected GPT partition list")
            for part in parts:
                if part.source:
                    first, _ = primary[part.name]
                    disk.seek(first * SECTOR)
                    with part.source.open("rb") as source:
                        comparator = CompareDisk(disk, part.name)
                        sparse = sparse_header(source)
                        if sparse:
                            write_sparse(source, comparator, sparse)
                        else:
                            while data := source.read(BUFFER_BYTES):
                                comparator.write(data)
                    print(f"{part.name}: verified", flush=True)
            names = super_names(disk, primary["super"][0])
            check({"system_a", "vendor_a", "system_dlkm_a", "vendor_dlkm_a"}.issubset(names),
                  "Required Android logical partitions are absent from super")
            print("super: " + ", ".join(names))
        print("GPT primary and backup tables verified")


if __name__ == "__main__":
    parser = ArgumentParser(description=__doc__)
    parser.add_argument("--disk", type=Path, required=True)
    parser.add_argument("--images", type=Path)
    parser.add_argument("--fresh-userdata", action="store_true",
                        help="Verify system payloads of a disk built for first-boot userdata formatting")
    args = parser.parse_args()
    if args.fresh_userdata and not args.images:
        parser.error("--fresh-userdata requires --images")
    verify(args.disk, args.images, args.fresh_userdata)
