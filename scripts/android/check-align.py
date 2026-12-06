#!/usr/bin/env python3
"""16 KB page-size check for an APK (docs/android-port-spec.md §4.5, concern C7).

Every lib/<abi>/*.so must be stored uncompressed at a 16 KB-aligned zip offset, and every ELF
PT_LOAD segment must be aligned to at least 16 KB. Invoked by `task android:check:align`.
Usage: check-align.py <apk>
"""
import struct
import sys
import zipfile

PAGE = 16384
PT_LOAD = 1


def elf_load_aligns(data: bytes) -> list[int]:
    if data[:4] != b"\x7fELF" or data[4] != 2:  # ELFCLASS64 only (arm64-v8a)
        raise ValueError("not a 64-bit ELF")
    e_phoff, = struct.unpack_from("<Q", data, 0x20)
    e_phentsize, e_phnum = struct.unpack_from("<HH", data, 0x36)
    aligns = []
    for i in range(e_phnum):
        off = e_phoff + i * e_phentsize
        p_type, = struct.unpack_from("<I", data, off)
        if p_type == PT_LOAD:
            p_align, = struct.unpack_from("<Q", data, off + 0x30)
            aligns.append(p_align)
    return aligns


def main() -> int:
    apk = sys.argv[1]
    bad = 0
    count = 0
    with zipfile.ZipFile(apk) as z, open(apk, "rb") as raw:
        for info in z.infolist():
            if not (info.filename.startswith("lib/") and info.filename.endswith(".so")):
                continue
            count += 1
            raw.seek(info.header_offset)
            header = raw.read(30)
            name_len, extra_len = struct.unpack_from("<HH", header, 26)
            data_offset = info.header_offset + 30 + name_len + extra_len
            problems = []
            if info.compress_type != zipfile.ZIP_STORED:
                problems.append("compressed")
            if data_offset % PAGE:
                problems.append(f"zip offset {data_offset:#x} not 16 KB aligned")
            aligns = elf_load_aligns(z.read(info))
            if any(a < PAGE for a in aligns):
                problems.append("PT_LOAD align " + ",".join(hex(a) for a in aligns))
            status = "ok " if not problems else "BAD"
            print(f"  {status} {info.filename}" + (f"  ({'; '.join(problems)})" if problems else ""))
            bad += bool(problems)
    if count == 0:
        print("no native libraries in", apk)
        return 1
    print(f"{count - bad}/{count} libraries 16 KB aligned")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
