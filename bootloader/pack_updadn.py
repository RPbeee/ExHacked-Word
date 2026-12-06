#!/usr/bin/env python3
"""
pack_updadn.py - Build a plaintext UPDADN_Z.BIN addin image for CASIO EX-word
DY890 (i.MX 7ULP A7), loaded via TEST MENU -> OS UPDATE (sub_6003905c /
sub_6003926c).

Unlike EXUPDATE.bin (EXECUTE SECURE ADDIN), TEST MENU -> OS UPDATE loads
\\crd0\\UPDADN_Z.BIN (scanning Z..A, 9..1) in plaintext:
  - No firmware dump / AES-128 keys required
  - No 40 MiB padding required (~16 KiB total)
  - No checksum / model-ID header required

File layout (parsed by sub_6003926c + sub_60039454):
  +0x00..0x28 : "CASIO DY3xx ADDIN MODULE FOR RELEASE ROM\\0" (41 bytes)
  +0x30 (u32) : load address  (default 0x63700000, RWX-mapped by 0x600149a8)
  +0x34 (u32) : total size    (0x80 + len(code), read from offset 0 into load)
  +0x38 (u32) : entry address (default 0x63700080 = load + 0x80)
  +0x80..     : flat ARM32 binary linked at entry
"""
import argparse
import struct

MAGIC = b"CASIO DY3xx ADDIN MODULE FOR RELEASE ROM\x00"
assert len(MAGIC) == 41


def main():
    ap = argparse.ArgumentParser(
        description="Pack a flat ARM32 binary into plaintext UPDADN_Z.BIN for EX-word TEST MENU -> OS UPDATE"
    )
    ap.add_argument("--code", required=True, help="Flat ARM32 payload (e.g. boot.bin)")
    ap.add_argument("-o", "--out", default="UPDADN_Z.BIN", help="Output file (default: UPDADN_Z.BIN)")
    ap.add_argument("--load", type=lambda x: int(x, 0), default=0x63700000, help="Load address (default: 0x63700000)")
    ap.add_argument("--entry", type=lambda x: int(x, 0), default=None, help="Entry address (default: load + 0x80)")
    args = ap.parse_args()

    entry = args.entry if args.entry is not None else args.load + 0x80
    if entry != args.load + 0x80:
        raise SystemExit(f"Warning: entry ({entry:#x}) should equal load + 0x80 ({args.load + 0x80:#x})")

    with open(args.code, "rb") as f:
        code = f.read()
    if not code:
        raise SystemExit("Error: empty code file")

    # Pad code to 16-byte alignment for cleanliness
    pad = (-len(code)) & 0xF
    code_padded = code + b"\x00" * pad
    total_size = 0x80 + len(code_padded)

    hdr = bytearray(0x80)
    hdr[0x00:len(MAGIC)] = MAGIC
    struct.pack_into("<III", hdr, 0x30, args.load, total_size, entry)

    with open(args.out, "wb") as f:
        f.write(hdr)
        f.write(code_padded)

    print(
        f"Wrote {args.out}: {total_size} bytes "
        f"(load={args.load:#x}, entry={entry:#x}, code={len(code)} bytes)"
    )


if __name__ == "__main__":
    main()
