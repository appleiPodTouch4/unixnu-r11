#!/usr/bin/env python3
"""Mach-O object surgery for Linux hosts: the operations UniXNU asked llvm-objcopy for.

llvm-objcopy on this host is Ubuntu's LLVM 18, whose Mach-O backend rejects the options the build
uses:

    llvm-objcopy --remove-section=__DATA,__mod_init_func --globalize-symbol=__GLOBAL__sub_I_... in out
    -> llvm-objcopy: error: option is not supported for MachO

Why the build wants it (scripts/build-platform-power.py): the C++ static initializer of the PMGR
bridge must not be registered in __mod_init_func of the kernel (the kernel calls the bridge
explicitly), and the symbol has to be externally visible so the kernel can reference it.

Implementation note: the section header is blanked in place rather than removed. Removing it would
shrink __LINKEDIT-relative offsets or force a rewrite of every file offset in the object; a
zeroed, empty-named, zero-size section header is ignored by ld64 and by our own parsers, so the
effect is the same without moving a byte.

Supported:
    --remove-section=SEG,SECT     blank that section header (in place)
    --globalize-symbol=NAME       set N_EXT on that symbol
"""
import struct
import sys

LC_SEGMENT_64 = 0x19
LC_SYMTAB = 0x02
N_EXT = 0x01
SECTION_SIZE = 80


def find_commands(data):
    magic = struct.unpack_from("<I", data, 0)[0]
    if magic != 0xFEEDFACF:
        raise SystemExit(f"not a 64-bit little-endian Mach-O (magic 0x{magic:08X})")
    ncmds, sizeofcmds = struct.unpack_from("<II", data, 16)
    cmds, off = [], 32
    for _ in range(ncmds):
        cmd, cmdsize = struct.unpack_from("<II", data, off)
        cmds.append((cmd, off, cmdsize))
        off += cmdsize
    return cmds, sizeofcmds


def remove_section(data, segname, sectname):
    """Blank the header of section (segname, sectname).

    In a relocatable object (MH_OBJECT) the LC_SEGMENT_64 that carries the sections has an EMPTY
    segment name; the "segname" lives in each section header. Executables keep the segment name in
    both places, so match on the section's own segname.
    """
    cmds, _ = find_commands(data)
    for cmd, off, cmdsize in cmds:
        if cmd != LC_SEGMENT_64:
            continue
        nsects = struct.unpack_from("<I", data, off + 64)[0]
        base = off + 72
        for i in range(nsects):
            so = base + i * SECTION_SIZE
            section_seg = data[so + 16:so + 32].rstrip(b"\0").decode("ascii", "replace")
            section_name = data[so:so + 16].rstrip(b"\0").decode("ascii", "replace")
            if section_seg == segname and section_name == sectname:
                struct.pack_into("<16s16s", data, so, b"", b"")
                struct.pack_into("<QQQ", data, so + 32, 0, 0, 0)   # addr, size, offset
                struct.pack_into("<II", data, so + 56, 0, 0)       # reloff, nreloc
                struct.pack_into("<I", data, so + 64, 0)           # flags
                return data, f"blanked section {segname},{sectname}"
    raise SystemExit(f"no section {segname},{sectname}")


def globalize_symbol(data, symbol):
    cmds, _ = find_commands(data)
    for cmd, off, cmdsize in cmds:
        if cmd != LC_SYMTAB:
            continue
        symoff, nsyms, stroff, strsize = struct.unpack_from("<IIII", data, off + 8)
        for i in range(nsyms):
            eo = symoff + i * 16
            strx, ntype, nsect, ndesc, nvalue = struct.unpack_from("<IBBHQ", data, eo)
            if strx >= strsize:
                continue
            end = data.index(b"\0", stroff + strx)
            name = data[stroff + strx:end].decode("ascii", "replace")
            if name == symbol:
                struct.pack_into("<B", data, eo + 4, ntype | N_EXT)
                return data, f"globalized {symbol} (n_type 0x{ntype:02X} -> 0x{ntype | N_EXT:02X})"
        raise SystemExit(f"symbol {symbol} not found in LC_SYMTAB")
    raise SystemExit("no LC_SYMTAB")


def main(argv):
    src = dst = None
    remove = None
    glb = []
    i = 0
    while i < len(argv):
        a = argv[i]
        if a.startswith("--remove-section="):
            remove = a.split("=", 1)[1].split(",")
        elif a.startswith("--globalize-symbol="):
            glb.append(a.split("=", 1)[1])
        elif src is None:
            src = a
        elif dst is None:
            dst = a
        i += 1
    if not src or not dst:
        raise SystemExit(__doc__)
    raw = bytearray(open(src, "rb").read())
    msgs = []
    if remove:
        raw, m = remove_section(raw, remove[0], remove[1])
        msgs.append(m)
    for s in glb:
        raw, m = globalize_symbol(raw, s)
        msgs.append(m)
    open(dst, "wb").write(raw)
    for m in msgs:
        print(f"  macho-object-copy: {m}")


if __name__ == "__main__":
    main(sys.argv[1:])
