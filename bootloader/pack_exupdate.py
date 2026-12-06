#!/usr/bin/env python3
"""
pack_exupdate.py - EX-word(i.MX 7ULP A7)の EXECUTE SECURE ADDIN 用 EXUPDATE.bin を生成。

ローダ sub_60039540 実機仕様 (dataout.img 検証済み):
  - ファイル最小サイズ: 0x02800100 (~40 MiB)
  - Open #1 (r2=0, 平文):
      ブロックA (file 0x00..0x7F):
        +0x40 (8B): 機種ID == [[0x6232e5d8]+0x10] ("DY890\0\0\0")
        +0x48 (u16): count > dev_idx (既定 0xFFFF)
        +0x4A/+0x4E (u16): ヘッダCRC: (sum(A)&0xFF) == (u16@4A + u16@4E)&0xFF
        +0x4C (u16): 復号後本体(ブロックB+コード, size B)の総和 & 0xFFFF
  - Open #2 (r2=1, AES-128-CBC, Key@0x60148f44):
      file 0x00140000..0x001401FF (0x200B, base_off=0x80000):
        0x6000841c が 0x0013FFF0 から読むため、実効IV = file[0x0013FFF0:0x00140000]。
        復号後 +0x10..0x17 == 機種ID、u16@+0x44 == BlockA.count(> dev_idx)。
  - Open #3 (r2=3, AES-128-CBC, Key@0x60148f64, IV@0x60148f54):
      file 0x80..0x80+size (ブロックB + 本体コード, 16B倍数必須):
        ブロックB: magic "CASIO DY3xx ADDIN MODULE FOR RELEASE ROM\0" /
                   +0x30 load / +0x34 size / +0x38 entry
        ローダは 0x600149a8 で 0x63700000..0x67100000 (58MiB) を RWX マップし、
        load へコピー→D-cache clean→loc_cpu→blx entry(0,0,0)。

使い方:
  # 自分の端末の eMMC ダンプ (dataout.img) から鍵/IV を自動抽出して生成:
  pack_exupdate.py --firmware dataout.img --code boot.bin -o EXUPDATE.bin

  # または環境変数 / CLI 引数で鍵を指定して生成:
  pack_exupdate.py --code boot.bin --key-r2-1 <32hex> --key-r2-3 <32hex> --iv-r2-3 <32hex> -o EXUPDATE.bin
"""
import os, sys, struct, argparse

MAGIC = b"CASIO DY3xx ADDIN MODULE FOR RELEASE ROM"   # 40B
assert len(MAGIC) == 40

# DY890 ファームウェア (dataout.img) 内での鍵/IV 格納位置:
#   file_off = VA - 0x60000000 + 0x01090200
FW_VA_BASE   = 0x60000000
FW_FILE_OFF  = 0x01090200
VA_IV_R2_1   = 0x60148f34  # Open #2 / ENCFILE.BIN 固定 IV (16B)
VA_KEY_R2_1  = 0x60148f44  # Open #2 / ENCFILE.BIN AES-128 鍵 (16B)
VA_IV_R2_3   = 0x60148f54  # Open #3 (BlockB + body) 固定 IV (16B)
VA_KEY_R2_3  = 0x60148f64  # Open #3 (BlockB + body) AES-128 鍵 (16B)

HDR2_OFFSET = 0x00140000
HDR2_SIZE   = 0x200

def load_keys(args):
    """手元のファームウェアダンプ、CLI引数、または環境変数から AES-128 鍵/IV を読み込む。"""
    def parse_hex16(val, name):
        if not val:
            return None
        b = bytes.fromhex(val.replace(' ', ''))
        if len(b) != 16:
            raise SystemExit(f"Error: {name} must be 16 bytes (32 hex chars)")
        return b

    key_r2_1 = parse_hex16(args.key_r2_1 or os.environ.get('EXWORD_KEY_R2_1'), 'key-r2-1')
    iv_r2_1  = parse_hex16(args.iv_r2_1  or os.environ.get('EXWORD_IV_R2_1'),  'iv-r2-1')
    key_r2_3 = parse_hex16(args.key_r2_3 or os.environ.get('EXWORD_KEY_R2_3'), 'key-r2-3')
    iv_r2_3  = parse_hex16(args.iv_r2_3  or os.environ.get('EXWORD_IV_R2_3'),  'iv-r2-3')

    if args.firmware:
        fw_off = int(args.fw_file_off, 0)
        with open(args.firmware, 'rb') as f:
            def read_va(va):
                f.seek(va - FW_VA_BASE + fw_off)
                data = f.read(16)
                if len(data) != 16:
                    raise SystemExit(f"Error: firmware dump too small for VA {va:#x}")
                return data
            if iv_r2_1  is None: iv_r2_1  = read_va(VA_IV_R2_1)
            if key_r2_1 is None: key_r2_1 = read_va(VA_KEY_R2_1)
            if iv_r2_3  is None: iv_r2_3  = read_va(VA_IV_R2_3)
            if key_r2_3 is None: key_r2_3 = read_va(VA_KEY_R2_3)

    missing = []
    if key_r2_1 is None: missing.append('--key-r2-1 / EXWORD_KEY_R2_1')
    if key_r2_3 is None: missing.append('--key-r2-3 / EXWORD_KEY_R2_3')
    if iv_r2_3  is None: missing.append('--iv-r2-3 / EXWORD_IV_R2_3')
    if args.emit_aes_test and iv_r2_1 is None:
        missing.append('--iv-r2-1 / EXWORD_IV_R2_1')
    if missing:
        raise SystemExit(
            "Error: AES keys/IVs are not hardcoded in this repository.\n"
            "Pass --firmware <path/to/dataout.img> to extract them from your own dump,\n"
            "or provide: " + ", ".join(missing)
        )
    return key_r2_1, iv_r2_1, key_r2_3, iv_r2_3

# ---- 外部依存なしの純 Python AES-128-CBC (FIPS-197 自己検証付き) ----
_SBOX = (
    0x63,0x7c,0x77,0x7b,0xf2,0x6b,0x6f,0xc5,0x30,0x01,0x67,0x2b,0xfe,0xd7,0xab,0x76,
    0xca,0x82,0xc9,0x7d,0xfa,0x59,0x47,0xf0,0xad,0xd4,0xa2,0xaf,0x9c,0xa4,0x72,0xc0,
    0xb7,0xfd,0x93,0x26,0x36,0x3f,0xf7,0xcc,0x34,0xa5,0xe5,0xf1,0x71,0xd8,0x31,0x15,
    0x04,0xc7,0x23,0xc3,0x18,0x96,0x05,0x9a,0x07,0x12,0x80,0xe2,0xeb,0x27,0xb2,0x75,
    0x09,0x83,0x2c,0x1a,0x1b,0x6e,0x5a,0xa0,0x52,0x3b,0xd6,0xb3,0x29,0xe3,0x2f,0x84,
    0x53,0xd1,0x00,0xed,0x20,0xfc,0xb1,0x5b,0x6a,0xcb,0xbe,0x39,0x4a,0x4c,0x58,0xcf,
    0xd0,0xef,0xaa,0xfb,0x43,0x4d,0x33,0x85,0x45,0xf9,0x02,0x7f,0x50,0x3c,0x9f,0xa8,
    0x51,0xa3,0x40,0x8f,0x92,0x9d,0x38,0xf5,0xbc,0xb6,0xda,0x21,0x10,0xff,0xf3,0xd2,
    0xcd,0x0c,0x13,0xec,0x5f,0x97,0x44,0x17,0xc4,0xa7,0x7e,0x3d,0x64,0x5d,0x19,0x73,
    0x60,0x81,0x4f,0xdc,0x22,0x2a,0x90,0x88,0x46,0xee,0xb8,0x14,0xde,0x5e,0x0b,0xdb,
    0xe0,0x32,0x3a,0x0a,0x49,0x06,0x24,0x5c,0xc2,0xd3,0xac,0x62,0x91,0x95,0xe4,0x79,
    0xe7,0xc8,0x37,0x6d,0x8d,0xd5,0x4e,0xa9,0x6c,0x56,0xf4,0xea,0x65,0x7a,0xae,0x08,
    0xba,0x78,0x25,0x2e,0x1c,0xa6,0xb4,0xc6,0xe8,0xdd,0x74,0x1f,0x4b,0xbd,0x8b,0x8a,
    0x70,0x3e,0xb5,0x66,0x48,0x03,0xf6,0x0e,0x61,0x35,0x57,0xb9,0x86,0xc1,0x1d,0x9e,
    0xe1,0xf8,0x98,0x11,0x69,0xd9,0x8e,0x94,0x9b,0x1e,0x87,0xe9,0xce,0x55,0x28,0xdf,
    0x8c,0xa1,0x89,0x0d,0xbf,0xe6,0x42,0x68,0x41,0x99,0x2d,0x0f,0xb0,0x54,0xbb,0x16,
)
_RCON = (0x01,0x02,0x04,0x08,0x10,0x20,0x40,0x80,0x1b,0x36)

def _xtime(a):
    return ((a << 1) ^ 0x1b) & 0xff if (a & 0x80) else (a << 1)

def _expand_key_128(key):
    assert len(key) == 16
    w = [list(key[i:i+4]) for i in range(0, 16, 4)]
    for i in range(4, 44):
        t = w[i - 1][:]
        if i % 4 == 0:
            t = [_SBOX[t[1]] ^ _RCON[i // 4 - 1], _SBOX[t[2]], _SBOX[t[3]], _SBOX[t[0]]]
        w.append([w[i - 4][j] ^ t[j] for j in range(4)])
    return [[b for col in w[r*4:(r+1)*4] for b in col] for r in range(11)]

def _aes128_encrypt_block(block, rkeys):
    s = [block[i] ^ rkeys[0][i] for i in range(16)]
    for rnd in range(1, 11):
        s = [_SBOX[b] for b in s]
        # ShiftRows (column-major: index = col*4 + row)
        s = [
            s[0], s[5], s[10], s[15],
            s[4], s[9], s[14], s[3],
            s[8], s[13], s[2], s[7],
            s[12], s[1], s[6], s[11],
        ]
        if rnd < 10:
            ns = [0] * 16
            for c in range(4):
                a0, a1, a2, a3 = s[c*4 : c*4+4]
                t = a0 ^ a1 ^ a2 ^ a3
                ns[c*4+0] = a0 ^ t ^ _xtime(a0 ^ a1)
                ns[c*4+1] = a1 ^ t ^ _xtime(a1 ^ a2)
                ns[c*4+2] = a2 ^ t ^ _xtime(a2 ^ a3)
                ns[c*4+3] = a3 ^ t ^ _xtime(a3 ^ a0)
            s = ns
        rk = rkeys[rnd]
        s = [s[i] ^ rk[i] for i in range(16)]
    return bytes(s)

def aes128_cbc_encrypt(key, iv, data):
    assert len(key) == 16 and len(iv) == 16 and len(data) % 16 == 0
    rkeys = _expand_key_128(key)
    out = bytearray()
    prev = iv
    for off in range(0, len(data), 16):
        x = bytes(data[off + i] ^ prev[i] for i in range(16))
        c = _aes128_encrypt_block(x, rkeys)
        out.extend(c)
        prev = c
    return bytes(out)

# FIPS-197 Appendix B 自己検証
assert aes128_cbc_encrypt(
    bytes.fromhex("2b7e151628aed2a6abf7158809cf4f3c"),
    bytes(16),
    bytes.fromhex("3243f6a8885a308d313198a2e0370734"),
) == bytes.fromhex("3925841d02dc09fbdc118597196a0b32")

def build_block_b(load, size, entry):
    b = bytearray(0x80)
    b[0:len(MAGIC)] = MAGIC
    b[len(MAGIC)] = 0x00                 # 0x28 NUL terminator (必須)
    struct.pack_into('<I', b, 0x30, load)
    struct.pack_into('<I', b, 0x34, size)
    struct.pack_into('<I', b, 0x38, entry)
    return bytes(b)

def build_block_a(model_id, body_plain, count=0xFFFF):
    assert len(model_id) == 8, "model-id は 8 バイト"
    a = bytearray(0x80)
    a[0x40:0x48] = model_id
    struct.pack_into('<H', a, 0x48, count & 0xFFFF)
    # 本体CRC(復号後の平文 body に対する uxth 総和)
    body_sum = sum(body_plain) & 0xFFFF
    struct.pack_into('<H', a, 0x4C, body_sum)
    # ヘッダCRC: (sum(a[0:0x80]) & 0xFF) == ((u16@0x4A + u16@0x4E) & 0xFF)
    struct.pack_into('<H', a, 0x4E, 0)
    S = (sum(a) - a[0x4A] - a[0x4B]) & 0xFF
    a[0x4A] = 0
    a[0x4B] = (-S) & 0xFF
    lhs = sum(a) & 0xFF
    rhs = (struct.unpack_from('<H', a, 0x4A)[0] + struct.unpack_from('<H', a, 0x4E)[0]) & 0xFF
    assert lhs == rhs, (hex(lhs), hex(rhs))
    return bytes(a)

def build_hdr2_plain(model_id, count=0xFFFF):
    h = bytearray(HDR2_SIZE)
    h[0x10:0x18] = model_id
    struct.pack_into('<H', h, 0x44, count & 0xFFFF)
    return bytes(h)

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--code', required=True, help='本体ARMコードの生バイナリ(.bin)')
    ap.add_argument('--firmware', help='鍵/IV 自動抽出用の eMMC ダンプ (dataout.img)')
    ap.add_argument('--fw-file-off', default=hex(FW_FILE_OFF), help='ダンプ内のファーム先頭オフセット (既定 0x01090200)')
    ap.add_argument('--key-r2-1', help='Open #2 用 AES-128 鍵 (32桁hex, または env EXWORD_KEY_R2_1)')
    ap.add_argument('--iv-r2-1',  help='AESテスト用 IV (32桁hex, または env EXWORD_IV_R2_1)')
    ap.add_argument('--key-r2-3', help='Open #3 用 AES-128 鍵 (32桁hex, または env EXWORD_KEY_R2_3)')
    ap.add_argument('--iv-r2-3',  help='Open #3 用 IV (32桁hex, または env EXWORD_IV_R2_3)')
    ap.add_argument('--load', default='0x63700000', help='ロードアドレス(既定 0x63700000 = 0x600149a8 のRWX領域)')
    ap.add_argument('--model-id', default='4459383930000000', help='機種ID 8バイト(既定 DY890\\0\\0\\0)')
    ap.add_argument('--entry-off', default='0x80', help='エントリのload先頭からのoffset(既定0x80=コード先頭)')
    ap.add_argument('--count', default='0xFFFF')
    ap.add_argument('--min-size', default='0x02800100', help='ファイル最小サイズ(下限ゲート)')
    ap.add_argument('--pad-byte', default='0xFF', help='パディングバイト(既定0xFF)')
    ap.add_argument('--emit-aes-test', metavar='DIR', help='実機 AES DECRYPTION ON FILE SYSTEM 用の DECFILE.BIN / ENCFILE.BIN も出力')
    ap.add_argument('-o', '--out', default='EXUPDATE.bin')
    a = ap.parse_args()

    key_r2_1, iv_r2_1, key_r2_3, iv_r2_3 = load_keys(a)

    code = open(a.code, 'rb').read()
    load = int(a.load, 0)
    mid = bytes.fromhex(a.model_id.replace(' ', ''))
    entry = load + int(a.entry_off, 0)
    count = int(a.count, 0)
    min_size = int(a.min_size, 0)
    pad_byte = int(a.pad_byte, 0) & 0xFF

    # 0x60008730 は暗号領域長を16B境界へ切り捨てるため、本体(BlockB+code)を16B倍数にパディング必須
    pad_code_len = (-len(code)) % 16
    code_padded = code + (b'\x00' * pad_code_len)
    size = 0x80 + len(code_padded)
    assert size % 16 == 0
    assert 0x80 + size <= HDR2_OFFSET - 0x10, "body が 0x0013FFF0 に衝突"
    assert min_size >= HDR2_OFFSET + HDR2_SIZE, "min-size が 0x00140200 未満"

    block_b = build_block_b(load, size, entry)
    body_plain = block_b + code_padded
    block_a = build_block_a(mid, body_plain, count)
    body_enc = aes128_cbc_encrypt(key_r2_3, iv_r2_3, body_plain)

    # Open #2 (r2=1): 0x00140000..0x001401FF の実効 IV は file[0x0013FFF0:0x00140000]
    hdr2_iv = bytes([pad_byte]) * 16
    hdr2_plain = build_hdr2_plain(mid, count)
    hdr2_enc = aes128_cbc_encrypt(key_r2_1, hdr2_iv, hdr2_plain)

    out = bytearray([pad_byte]) * min_size
    out[0x00:0x80] = block_a
    out[0x80:0x80 + size] = body_enc
    out[HDR2_OFFSET:HDR2_OFFSET + HDR2_SIZE] = hdr2_enc

    open(a.out, 'wb').write(out)
    print(f"wrote {a.out}: {len(out)} bytes (min-size {min_size:#x}, pad 0x{pad_byte:02x})")
    print(f"  load={load:#x} entry={entry:#x} size(body)={size:#x} (code={len(code)}B + pad={pad_code_len}B)")
    print(f"  model_id={mid.hex()} ({mid!r}) count={count:#x}")
    print(f"  bodyCRC(plain uxth)={sum(body_plain)&0xFFFF:#06x} @A:0x4C")
    print(f"  body encrypted (r2=3 AES-128-CBC) @0x80..{0x80+size:#x}")
    print(f"  hdr2 encrypted (r2=1 AES-128-CBC, IV=0x{pad_byte:02x}*16) @{HDR2_OFFSET:#x}..{HDR2_OFFSET+HDR2_SIZE:#x}")

    if a.emit_aes_test:
        os.makedirs(a.emit_aes_test, exist_ok=True)
        dec = bytes(range(256))
        enc = aes128_cbc_encrypt(key_r2_1, iv_r2_1, dec)
        p_dec = os.path.join(a.emit_aes_test, 'DECFILE.BIN')
        p_enc = os.path.join(a.emit_aes_test, 'ENCFILE.BIN')
        open(p_dec, 'wb').write(dec)
        open(p_enc, 'wb').write(enc)
        print(f"  wrote AES test pair: {p_dec} & {p_enc} ({len(dec)}B)")

if __name__ == '__main__':
    main()
