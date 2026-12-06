#!/usr/bin/env python3
"""
elf2bin.py - Single-object ARM32 ELF (.o) -> flat binary linker at a fixed load address.
Uses only Python stdlib so Apple clang (--target=armv7a-none-eabi -c) works without GNU ld/lld.
"""
import sys, struct, argparse

SHT_PROGBITS = 1
SHT_SYMTAB   = 2
SHT_NOBITS   = 8
SHT_REL      = 9
SHF_ALLOC    = 2
SHF_EXEC     = 4

R_ARM_NONE        = 0
R_ARM_ABS32       = 2
R_ARM_REL32       = 3
R_ARM_CALL        = 28
R_ARM_JUMP24      = 29
R_ARM_TARGET1     = 38
R_ARM_PREL31      = 42
R_ARM_MOVW_ABS_NC = 43
R_ARM_MOVT_ABS    = 44
R_ARM_V4BX        = 40

def s32(x):
    return x - 0x100000000 if x & 0x80000000 else x

def link_single_obj(obj_path, base_addr, entry_sym="_start"):
    data = open(obj_path, "rb").read()
    assert data[:4] == b"\x7fELF" and data[4] == 1 and data[5] == 1, "Need 32-bit LE ELF"
    e_shoff, = struct.unpack_from("<I", data, 32)
    e_shentsize, e_shnum, e_shstrndx = struct.unpack_from("<HHH", data, 46)

    secs = []
    for i in range(e_shnum):
        off = e_shoff + i * e_shentsize
        sh = struct.unpack_from("<10I", data, off)
        secs.append({
            "idx": i, "name_off": sh[0], "type": sh[1], "flags": sh[2],
            "addr": sh[3], "offset": sh[4], "size": sh[5], "link": sh[6],
            "info": sh[7], "align": max(sh[8], 1), "entsize": sh[9],
        })
    shstr = data[secs[e_shstrndx]["offset"] : secs[e_shstrndx]["offset"] + secs[e_shstrndx]["size"]]
    for s in secs:
        end = shstr.index(b"\x00", s["name_off"])
        s["name"] = shstr[s["name_off"]:end].decode("ascii", "replace")

    # Order allocatable sections: .text.entry first, then other exec, then rodata/data, then bss
    alloc = [s for s in secs if (s["flags"] & SHF_ALLOC) and s["size"] > 0]
    def sort_key(s):
        if s["name"] == ".text.entry": return (0, s["idx"])
        if s["flags"] & SHF_EXEC:      return (1, s["idx"])
        if s["type"] != SHT_NOBITS:    return (2, s["idx"])
        return (3, s["idx"])
    alloc.sort(key=sort_key)

    cur = base_addr
    for s in alloc:
        al = s["align"]
        cur = (cur + al - 1) & ~(al - 1)
        s["vaddr"] = cur
        cur += s["size"]
    total_size = cur - base_addr
    out = bytearray(total_size)
    for s in alloc:
        if s["type"] != SHT_NOBITS:
            o = s["vaddr"] - base_addr
            out[o : o + s["size"]] = data[s["offset"] : s["offset"] + s["size"]]

    # Parse symbol table
    symsec = next(s for s in secs if s["type"] == SHT_SYMTAB)
    strsec = secs[symsec["link"]]
    strtab = data[strsec["offset"] : strsec["offset"] + strsec["size"]]
    syms = []
    for off in range(symsec["offset"], symsec["offset"] + symsec["size"], 16):
        st_name, st_value, st_size, st_info, st_other, st_shndx = struct.unpack_from("<IIIBBH", data, off)
        end = strtab.index(b"\x00", st_name)
        name = strtab[st_name:end].decode("ascii", "replace")
        syms.append((name, st_value, st_shndx))

    def sym_addr(idx):
        name, val, shndx = syms[idx]
        if shndx == 0:
            raise RuntimeError(f"Unresolved external symbol: {name}")
        if shndx == 0xFFF1: # SHN_ABS
            return val
        sec = secs[shndx]
        if "vaddr" not in sec:
            raise RuntimeError(f"Symbol {name} in unallocated section {sec['name']}")
        return sec["vaddr"] + val

    # Apply relocations
    for rsec in secs:
        if rsec["type"] != SHT_REL:
            continue
        tsec = secs[rsec["info"]]
        if "vaddr" not in tsec:
            continue
        for off in range(rsec["offset"], rsec["offset"] + rsec["size"], 8):
            r_offset, r_info = struct.unpack_from("<II", data, off)
            r_sym = r_info >> 8
            r_type = r_info & 0xFF
            P = tsec["vaddr"] + r_offset
            img_off = P - base_addr
            S = sym_addr(r_sym)
            w, = struct.unpack_from("<I", out, img_off)

            if r_type in (R_ARM_NONE, R_ARM_V4BX):
                continue
            elif r_type in (R_ARM_ABS32, R_ARM_TARGET1):
                w = (S + w) & 0xFFFFFFFF
            elif r_type == R_ARM_REL32:
                w = (S + w - P) & 0xFFFFFFFF
            elif r_type in (R_ARM_CALL, R_ARM_JUMP24):
                addend = w & 0x00FFFFFF
                if addend & 0x00800000:
                    addend -= 0x01000000
                addend <<= 2
                delta = (S + addend - P) >> 2
                assert -0x800000 <= delta < 0x800000, f"branch out of range: {delta:#x}"
                w = (w & 0xFF000000) | (delta & 0x00FFFFFF)
            elif r_type == R_ARM_MOVW_ABS_NC:
                addend = ((w >> 4) & 0xF000) | (w & 0x0FFF)
                if addend & 0x8000:
                    addend -= 0x10000
                val = (S + addend) & 0xFFFF
                w = (w & 0xFFF0F000) | ((val & 0xF000) << 4) | (val & 0x0FFF)
            elif r_type == R_ARM_MOVT_ABS:
                addend = ((w >> 4) & 0xF000) | (w & 0x0FFF)
                if addend & 0x8000:
                    addend -= 0x10000
                val = ((S + addend) >> 16) & 0xFFFF
                w = (w & 0xFFF0F000) | ((val & 0xF000) << 4) | (val & 0x0FFF)
            elif r_type == R_ARM_PREL31:
                addend = w & 0x7FFFFFFF
                if addend & 0x40000000:
                    addend -= 0x80000000
                val = (S + addend - P) & 0x7FFFFFFF
                w = (w & 0x80000000) | val
            else:
                raise RuntimeError(f"Unsupported ARM reloc type {r_type} for {syms[r_sym][0]}")
            struct.pack_into("<I", out, img_off, w)

    # Check entry symbol
    entry_va = None
    for idx, (name, val, shndx) in enumerate(syms):
        if name == entry_sym:
            entry_va = sym_addr(idx)
            break
    return bytes(out), entry_va, alloc

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("obj")
    ap.add_argument("--base", default="0x63700080")
    ap.add_argument("--entry", default="_start")
    ap.add_argument("-o", "--out", required=True)
    a = ap.parse_args()
    base = int(a.base, 0)
    raw, entry_va, alloc = link_single_obj(a.obj, base, a.entry)
    open(a.out, "wb").write(raw)
    print(f"linked {a.obj} -> {a.out}: {len(raw)} bytes @ base={base:#x} entry={entry_va:#x}")
    for s in alloc:
        print(f"  {s['name']:<16} va={s['vaddr']:#010x} size={s['size']:#x}")

if __name__ == "__main__":
    main()
