"""Verify the Bloodborne interpreter runner's local NRO against its ELF, XML and trophy grade icons."""
import argparse
import hashlib
import struct
from pathlib import Path


def require(value, message):
    if not value:
        raise ValueError(message)


def span(data, start, size):
    require(0 <= start <= len(data) and 0 <= size <= len(data) - start,
            f"out-of-bounds range at {start:#x}, length {size:#x}")
    return data[start:start + size]


def align(value, unit):
    return (value + unit - 1) // unit * unit


def verify_segments(nro, elf):
    hdr = struct.unpack_from("<16sHHIQQQIHHHHHH", elf)
    ident, kind, machine, version, entry, phoff, shoff, _, _, phsize, phnum, shsize, shnum, _ = hdr
    require(ident[:7] == b"\x7fELF\x02\x01\x01" and (kind, machine, version, entry) == (3, 183, 1, 0),
            "expected little-endian AArch64 ET_DYN runner, with image entry zero")
    require(phsize == 56 and shsize == 64, "unexpected ELF header entry size")
    ph = list(struct.iter_unpack("<IIQQQQQQ", span(elf, phoff, phsize * phnum)))
    loads = [p for p in ph if p[0] == 1]
    require([p[1] for p in loads] == [5, 4, 6], "ELF load segments differ from RX, R, RW")
    require(nro[0x10:0x14] == b"NRO0", "missing NRO header")
    size = struct.unpack_from("<I", nro, 0x18)[0]
    segs = list(struct.iter_unpack("<II", span(nro, 0x20, 24)))
    bss = struct.unpack_from("<I", nro, 0x38)[0]
    cursor = 0
    for i, ((addr, length), (_, _, off, va, _, filesz, memsz, _)) in enumerate(zip(segs, loads)):
        require(addr == va == cursor and length == align(filesz, 4096) and filesz <= memsz,
                f"NRO segment {i} address or size does not match ELF")
        n = span(nro, addr, length)
        e = span(elf, off, filesz)
        # elf2nro fills the NRO header over the reserved range inside .text.
        if i == 0:
            require(n[:16] == e[:16] and not any(e[16:128]), "unexpected ELF startup layout")
            require(n[128:filesz] == e[128:], "NRO text differs from ELF")
        else:
            require(n[:filesz] == e, f"NRO segment {i} differs from ELF")
        require(not any(n[filesz:]), f"nonzero segment {i} padding")
        cursor += length
    require(size == cursor and bss == align(loads[-1][6], 4096) - segs[-1][1],
            "NRO executable or BSS length mismatch")
    mod = struct.unpack_from("<I", nro, 4)[0]
    require(span(nro, mod, 4) == b"MOD0", "missing module information")
    require(struct.pack("<4sII", b"OUN0", 2, 1) in span(nro, mod, 128),
            "missing Switch 2 platform marker")
    sh = list(struct.iter_unpack("<IIQQQQIIQQ", span(elf, shoff, shsize * shnum)))
    notes = [span(elf, h[4], h[5]) for h in sh if h[1] == 7]
    ids = []
    for note in notes:
        pos = 0
        while pos < len(note):
            namesz, descsz, tag = struct.unpack_from("<III", note, pos)
            pos += 12
            name = span(note, pos, namesz)
            pos += align(namesz, 4)
            desc = span(note, pos, descsz)
            pos += align(descsz, 4)
            if name == b"GNU\0" and tag == 3:
                ids.append(desc)
    require(len(ids) == 1 and 0 < len(ids[0]) <= 32 and ids[0].ljust(32, b"\0") == nro[0x40:0x60],
            "NRO and ELF GNU build IDs do not match")
    print(f"ELF/NRO byte match, AArch64 Switch 2. Build ID {ids[0].hex()}")
    print(f"Text {segs[0][1]:,}; read-only {segs[1][1]:,}; data {segs[2][1]:,}; "
          f"BSS {bss:,}; NRO executable {size:,} bytes")
    return size, sh


def verify_interpreter(nro, elf, sections):
    functions = {}
    for h in sections:
        if h[1] != 2:
            continue
        require(h[9] == 24 and h[6] < len(sections), "invalid ELF symbol table")
        strings = sections[h[6]]
        names = span(elf, strings[4], strings[5])
        for name, info, _, index, value, size in struct.iter_unpack("<IBBHQQ", span(elf, h[4], h[5])):
            if index == 0 or info & 15 != 2:
                continue
            end = names.find(b"\0", name)
            require(end >= name, "invalid ELF symbol name offset")
            functions[names[name:end]] = (value, size)
    expected = (b"main", b"bb_switch_boot_prepare", b"bb_switch_cpu_register", b"bb_switch_relocate",
                b"bbcpu_run", b"bbcpu_step", b"bbcpu_call_on_stack", b"bb_switch_hle_resolve")
    require(all(f in functions for f in expected), "one or more retail interpreter symbols missing")
    # The translator is the real one; its code memory comes from kaiHEN's RO
    # (runner/cpu/bb_switch_jit.c), never from Horizon directly.
    name, op = b"bbcpu_jit_run", 0x52800000
    require(name in functions and span(nro, *functions[name]) != struct.pack("<II", op, 0xd65f03c0),
            f"{name.decode()} is the fallback stub")
    require(all(f in functions for f in (b"bb_switch_jit_map", b"__nx_jit_map_code", b"__nx_jit_map_alias")),
            "kaiHEN code mapping missing")
    # The recompiled-code lookup is bbcpu's real one (recomp.c); the game's
    # functions compiled ahead of time are in the NRO when bb_recomp_init is linked.
    require(b"bbcpu_recomp_at" in functions and b"bbcpu_recomp_load" in functions,
            "recompiled-code runtime (recomp.c) missing")
    # Horizon kills an app that reads cntvct_el0 (MRS Xt, CNTVCT_EL0), with no fault record;
    # only cntpct_el0 is readable. No build may contain one.
    text_off, text_size = struct.unpack_from("<II", nro, 0x20)
    words = struct.unpack_from(f"<{text_size // 4}I", nro, text_off)
    bad = [text_off + 4 * i for i, w in enumerate(words) if (w & 0xffffffe0) == 0xd53be040]
    require(not bad, f"{len(bad)} cntvct_el0 reads in the code (first at NRO offset {bad[0]:#x})"
            if bad else "")
    linked = b"bb_recomp_init" in functions
    print("Retail boot, relocation and interpreter symbols present; translator linked (kaiHEN); recompiled game code "
          + ("LINKED (bb_recomp_init)" if linked else "absent (interpreter only)"))


def verify_assets(nro, exe_size, expected):
    assets = nro[exe_size:]
    magic, version, *ranges = struct.unpack_from("<4sI6Q", assets)
    require((magic, version) == (b"ASET", 0), "invalid asset header")
    pos = 56
    contents = []
    for offset, size in zip(ranges[::2], ranges[1::2]):
        require(offset == pos and size > 0, "asset sections have gaps, overlap, or zero size")
        contents.append(span(assets, offset, size))
        pos += size
    require(pos == len(assets), "trailing content after asset sections")
    icon, nacp, rom = contents
    require(icon.startswith(b"\xff\xd8") and icon.endswith(b"\xff\xd9"), "invalid icon JPEG markers")
    require(len(nacp) == 0x4000, "unexpected NACP size")
    header, *table_fields, data_off = struct.unpack_from("<10Q", rom)
    require(header == 0x50 and header <= data_off, "invalid RomFS header")
    tables = list(zip(table_fields[::2], table_fields[1::2]))
    cursor = tables[0][0]
    for offset, length in tables:
        require(offset == cursor and length > 0, "RomFS metadata bounds mismatch")
        span(rom, offset, length)
        cursor += length
    require(cursor == len(rom), "trailing RomFS metadata")
    dir_hash, dirs, file_hash, files = (span(rom, *table) for table in tables)
    sentinel = 0xffffffff
    # The RomFS holds the built-in patch file and shadPS4's trophy grade icons
    # (runner/release/trophy-icons), and nothing else: walk its directory and file tables.
    found, seen_dirs = {}, set()

    def walk(offset, path):
        require(offset not in seen_dirs and offset + 24 <= len(dirs), "RomFS directory loop or bounds")
        seen_dirs.add(offset)
        parent, sibling, child_dir, child_file, hash_next, name_length = struct.unpack_from("<6I", dirs, offset)
        name = span(dirs, offset + 24, name_length).decode()
        here = path + name + "/" if offset else "/"
        child = child_file
        while child != sentinel:
            require(child + 32 <= len(files), "RomFS file entry out of bounds")
            f_parent, f_sibling, rel, size, _, f_name_length = struct.unpack_from("<IIQQII", files, child)
            require(f_parent == offset, "RomFS file entry has the wrong parent")
            file_path = here + span(files, child + 32, f_name_length).decode()
            require(file_path not in found, f"RomFS lists {file_path} twice")
            found[file_path] = (rel, size)
            child = f_sibling
        child = child_dir
        while child != sentinel:
            require(struct.unpack_from("<I", dirs, child)[0] == offset, "RomFS directory has the wrong parent")
            walk(child, here)
            child = struct.unpack_from("<I", dirs, child + 4)[0]

    walk(0, "")
    # Directory entries link their hash chain at +16 (24 bytes before the name), files at +24 (32).
    for hashed, table, link, count in ((dir_hash, dirs, 16, len(seen_dirs)), (file_hash, files, 24, len(found))):
        chained = 0
        for (value,) in struct.iter_unpack("<I", hashed):
            while value != sentinel:
                require(value + link + 8 <= len(table) and chained < count, "invalid RomFS hash table")
                chained += 1
                value = struct.unpack_from("<I", table, value + link)[0]
        require(chained == count, "invalid RomFS hash table")
    require(set(found) == set(expected), "RomFS must contain exactly " + ", ".join(sorted(expected))
            + " (it has " + ", ".join(sorted(found)) + ")")
    regions = []
    for file_path, (rel, size) in found.items():
        require(span(rom, data_off + rel, size) == expected[file_path],
                f"embedded {file_path} differs from pinned input")
        regions.append((data_off + rel, data_off + rel + size))
    require(not any(rom[header:data_off]), "unexpected bytes around RomFS file data")
    cursor = data_off
    for start, end in sorted(regions):
        require(start >= cursor and not any(rom[cursor:start]), "RomFS file data overlaps or has stray bytes")
        cursor = end
    require(cursor <= tables[0][0] and not any(rom[cursor:tables[0][0]]), "unexpected bytes around RomFS file data")
    print(f"Assets: icon {len(icon):,}; NACP {len(nacp):,}; RomFS {len(rom):,} bytes")
    for file_path in sorted(found):
        print(f"RomFS file: {file_path} ({len(expected[file_path]):,} bytes), SHA-256 "
              f"{hashlib.sha256(expected[file_path]).hexdigest()}")


def main():
    ap = argparse.ArgumentParser(description=__doc__)
    for name in ("nro", "elf", "xml"):
        ap.add_argument(name, type=Path)
    # shadPS4's trophy grade icons, shipped in the RomFS.
    ap.add_argument("--trophy-icons", type=Path,
                    default=Path(__file__).resolve().parent / "release" / "trophy-icons")
    args = ap.parse_args()
    nro, elf = args.nro.read_bytes(), args.elf.read_bytes()
    size, sections = verify_segments(nro, elf)
    verify_interpreter(nro, elf, sections)
    expected = {"/Bloodborne.xml": args.xml.read_bytes()}
    for grade in ("platinum", "gold", "silver", "bronze"):
        expected[f"/trophy-icons/{grade}.png"] = (args.trophy_icons / f"{grade}.png").read_bytes()
    verify_assets(nro, size, expected)
    print(f"PASS NRO ({len(nro):,} bytes), SHA-256 {hashlib.sha256(nro).hexdigest()}")


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, struct.error) as exc:
        raise SystemExit(f"FAIL {exc}")
