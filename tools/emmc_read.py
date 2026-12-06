#!/usr/bin/env python3
"""
emmc_read.py - EX-word eMMC イメージ(FAT16/CASIO v1)の任意位置リーダ

使い方:
  emmc_read.py IMG --off 0x11f8848 --len 64           # バイトオフセットから64B
  emmc_read.py IMG --lba 0 --len 512                  # LBA(512B/sector)指定
  emmc_read.py IMG --cluster 998 --len 256            # FATクラスタ番号指定
  emmc_read.py IMG --off 0x11f8848 --len 0x400 --out out.bin   # 生データをファイル保存
  emmc_read.py IMG --off 0x11f8848 --len 64 --disasm           # ARM逆アセンブル表示
  emmc_read.py IMG --off 0x11f8848 --who                       # この位置の所属(クラスタ/ファイル)だけ

デフォルト出力は hex+ASCII ダンプ。--raw で生バイトを標準出力へ。
"""
import sys, struct, argparse

# --- CASIO v1 FAT16 レイアウト(このイメージ実測値) ---
BPS   = 512          # bytes/sector
SPC   = 32           # sectors/cluster
CS    = BPS * SPC    # 16384 bytes/cluster
FAT1  = 0x04000
FAT2  = 0x24000
ROOT  = 0x44000
NROOT = 512
# 注意: このイメージはデータ領域が通常計算より +1クラスタ ずれている
DATA  = 0x4C000      # クラスタ2の先頭(実測)

# --- メインファーム(ARM)の VA <-> ファイル(=eMMC/MYDATAOUT.BIN)対応 ---
# 確定事実:
#   メインファーム先頭(ARM例外ベクタ b #0x40 / ldr pc,[pc,#0x18]…)がファイル
#   オフセット 0x01090200 にあり、実行時 VA 0x60000000 にロードされる。
#   i.MX IVT @ 0x0127a998 : tag=0xd1 ver=0x40 entry=0x60000040 csf=0(HAB署名なし)。
#   => file_off = VA - FW_VA_BASE + FW_FILE_OFF
FW_VA_BASE  = 0x60000000
FW_FILE_OFF = 0x01090200
FW_SIZE     = 0x0127a998 - FW_FILE_OFF   # ベクタ先頭〜IVT手前 ≒ ファーム本体長

def va_to_emmc(va):
    rel = va - FW_VA_BASE
    if not (0 <= rel < FW_SIZE):
        return None
    return rel + FW_FILE_OFF

def clus_to_off(c):   return DATA + (c - 2) * CS
def off_to_clus(o):   return (o - DATA) // CS + 2 if o >= DATA else None

def load_fat(d):
    return struct.unpack_from('<%dH' % (0x20000 // 2), d, FAT1)

def read_dir(d, raw):
    """ディレクトリの32Bエントリを (name, attr, clus, size) で返す"""
    out = []
    lfn = ''
    for i in range(0, len(raw), 32):
        e = raw[i:i+32]
        if e[0] == 0: break
        if e[0] == 0xE5: lfn = ''; continue
        if e[11] == 0x0F: continue
        name = e[0:8].decode('cp932', 'replace').rstrip()
        ext  = e[8:11].decode('cp932', 'replace').rstrip()
        full = name + ('.' + ext if ext else '')
        clus = struct.unpack_from('<H', e, 26)[0]
        size = struct.unpack_from('<I', e, 28)[0]
        out.append((full, e[11], clus, size))
    return out

def chain(fat, c):
    out = []
    seen = set()
    while 2 <= c < 0xFFF8 and c not in seen:
        seen.add(c); out.append(c); c = fat[c]
    return out

def locate(d, fat, off):
    """バイトoffが属する領域/クラスタ/ファイルパスを返す文字列"""
    if off < FAT1:  return "boot sector (0x0-0x3fff)"
    if off < FAT2:  return "FAT #1"
    if off < ROOT:  return "FAT #2 (unused/zero)"
    if off < DATA:  return "root directory / gap"
    c = off_to_clus(off)
    within = (off - DATA) % CS
    # 全ディレクトリを走査して、このクラスタを含むファイルを探す
    def walk(raw, path):
        for name, attr, cl, size in read_dir(d, raw):
            if name in ('.', '..'): continue
            cl_chain = chain(fat, cl) if cl else []
            if attr & 0x10:  # dir
                if cl in cl_chain or c in cl_chain:
                    if c in cl_chain:
                        return f"{path}/{name}/ (directory, cluster {c}, +{within:#x} in cluster)"
                    sub = b''.join(d[clus_to_off(x):clus_to_off(x)+CS] for x in cl_chain)
                    r = walk(sub, path + '/' + name)
                    if r: return r
            else:
                if c in cl_chain:
                    idx = cl_chain.index(c)
                    file_off = idx * CS + within
                    tag = " (BEYOND EOF/slack)" if file_off >= size else ""
                    return (f"{path}/{name}  (file, size {size:,}; "
                            f"byte {file_off:#x} within file{tag})")
        return None
    root = d[ROOT:ROOT + NROOT*32]
    hit = walk(root, '')
    if hit: return hit
    if c is not None and fat[c] == 0:
        return f"cluster {c} (+{within:#x}) — UNALLOCATED (deleted/slack data)"
    return f"cluster {c} (+{within:#x}) — allocated, owner not found (orphan chain?)"

def hexdump(data, base):
    lines = []
    for i in range(0, len(data), 16):
        chunk = data[i:i+16]
        hexs = ' '.join(f'{b:02x}' for b in chunk)
        asc  = ''.join(chr(b) if 32 <= b < 127 else '.' for b in chunk)
        lines.append(f"{base+i:#010x}  {hexs:<47}  {asc}")
    return '\n'.join(lines)

def disasm(data, base, thumb=False):
    try:
        from capstone import Cs, CS_ARCH_ARM, CS_MODE_ARM, CS_MODE_THUMB, CS_MODE_LITTLE_ENDIAN
    except ImportError:
        return "(capstone 未インストール: venv の python で実行してください)"
    mode = (CS_MODE_THUMB if thumb else CS_MODE_ARM) | CS_MODE_LITTLE_ENDIAN
    md = Cs(CS_ARCH_ARM, mode)
    out = []
    for ins in md.disasm(data, base):
        b = ' '.join(f'{x:02x}' for x in ins.bytes)
        out.append(f"{ins.address:#010x}  {b:<12}  {ins.mnemonic:<7} {ins.op_str}")
    return '\n'.join(out) or "(逆アセンブル結果なし)"

def main():
    ap = argparse.ArgumentParser(description="EX-word eMMC image byte reader")
    ap.add_argument("img")
    g = ap.add_mutually_exclusive_group()
    g.add_argument("--off", help="eMMCバイトオフセット (0x.. 可)")
    g.add_argument("--va", help="実行時メモリアドレス(ファームVA, 0x60.. )。eMMCへ自動変換")
    g.add_argument("--lba", help="セクタ番号 (512B/sector)")
    g.add_argument("--cluster", help="FATクラスタ番号")
    ap.add_argument("--len", default="256", help="読み出すバイト数 (既定256)")
    ap.add_argument("--out", help="生データの保存先ファイル")
    ap.add_argument("--raw", action="store_true", help="hexではなく生バイトを標準出力へ")
    ap.add_argument("--disasm", action="store_true", help="ARM A32で逆アセンブル")
    ap.add_argument("--thumb", action="store_true", help="--disasm を Thumb で")
    ap.add_argument("--who", action="store_true", help="所属(クラスタ/ファイル)だけ表示")
    a = ap.parse_args()

    d = open(a.img, 'rb').read()
    if   a.off is not None:     off = int(a.off, 0)
    elif a.va is not None:
        va = int(a.va, 0)
        off = va_to_emmc(va)
        if off is None:
            sys.exit(f"VA {va:#x} はファームblobの範囲外 "
                     f"(VA {LINK_BASE:#x}..{LINK_BASE+BLOB_SIZE:#x})")
        sys.stderr.write(f"# VA {va:#x} -> eMMC {off:#x}\n")
    elif a.lba is not None:     off = int(a.lba, 0) * BPS
    elif a.cluster is not None: off = clus_to_off(int(a.cluster, 0))
    else:                       off = 0
    n = int(a.len, 0)

    if off < 0 or off >= len(d):
        sys.exit(f"オフセット {off:#x} はイメージ範囲外 (size {len(d):#x})")
    n = min(n, len(d) - off)
    data = d[off:off+n]

    fat = load_fat(d)
    where = locate(d, fat, off)
    if a.who:
        print(f"{off:#010x} (LBA {off//BPS}, cluster {off_to_clus(off)}): {where}")
        return
    sys.stderr.write(f"# offset {off:#x}  len {n:#x}  @ {where}\n")

    if a.out:
        open(a.out, 'wb').write(data)
        sys.stderr.write(f"# wrote {n} bytes -> {a.out}\n")
    if a.raw:
        sys.stdout.buffer.write(data)
    elif a.disasm:
        print(disasm(data, off, a.thumb))
    else:
        print(hexdump(data, off))

if __name__ == "__main__":
    main()
