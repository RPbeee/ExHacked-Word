#!/usr/bin/env python3
"""
build_payload.py - EX-word(i.MX 7ULP A7, ARM A32)アドイン用ペイロードを手エンコードで生成。
cross-asm 無しで動くよう、各命令を直接エンコードし capstone で自己検証する。

ローダ 0x60039540 は blx entry 直前(IsDiagMode 時)に 0x60015d38 を呼び、
LCD パネルを DISPOFF/SLPIN/電源OFF にしてから割込禁止(loc_cpu)で飛び込んでくる。
さらに本機の LCD は eLCDIF ではなく FlexBus(0xB0000000)接続のコマンドモード液晶(MIPI-DBI)。

そのため proof ペイロードは:
  1. LCD 電源・リセット復帰 (0x400F00C4/C8 bit18, 0x400F0004/08 bit19)
  2. ROM内 Himax パネル初期化テーブル実行: 0x60015238(0x6015f48c)
  3. IDMOFF(0x38) / バックライト最大(0x51=0xC6 + レンジGPIO) / DISPON(0x29)
  4. ROM内ウィンドウ設定+RAMWR: 0x6001537c(0, 480, 0, 864)
  5. 0xB0000000 へ RGB565 マゼンタ(0xF81FF81F)を 480*864/2=207360 回書込
  6. b . で停止(画面保持。確認後に電源再投入)

すべて ROM 内の非RTOS関数(0x60001f18 / 0x60015238 / 0x6001537c)と直レジスタ書込のみで完結し、
位置独立(PIC)で loc_cpu(割込禁止)下でも安全に動作する。

使い方: build_payload.py [out.bin]   (既定 proof.bin)
"""
import sys, struct

# ---- A32 エンコーダ(cond=AL=0xE 既定) ----
def movw(rd, i):           return 0xE3000000 | (((i >> 12) & 0xF) << 16) | (rd << 12) | (i & 0xFFF)
def movt(rd, i):           return 0xE3400000 | (((i >> 12) & 0xF) << 16) | (rd << 12) | (i & 0xFFF)
def mov_i(rd, i):          return 0xE3A00000 | (rd << 12) | (i & 0xFF)
def str_imm(rt, rn, off=0):return 0xE5800000 | (rn << 16) | (rt << 12) | (off & 0xFFF)
def strh_imm(rt, rn, off=0):
    hi = (off >> 4) & 0xF
    lo = off & 0xF
    return 0xE1C000B0 | (rn << 16) | (rt << 12) | (hi << 8) | lo
def subs_i(rd, rn, i):     return 0xE2500000 | (rn << 16) | (rd << 12) | (i & 0xFF)
def blx_reg(rm):           return 0xE12FFF30 | (rm & 0xF)
def dmb_sy():              return 0xF57FF05F
def dsb_sy():              return 0xF57FF04F

AL, NE = 0xE, 0x1
def branch(cond, cur, tgt):
    return (cond << 28) | (0xA << 24) | (((tgt - (cur + 8)) >> 2) & 0xFFFFFF)

def load32(emit, rd, val):
    emit(movw(rd, val & 0xFFFF))
    emit(movt(rd, (val >> 16) & 0xFFFF))

# ハードウェア / ROM 定数
RGPIO1_PSOR   = 0x400F0004   # +0x00=PSOR, +0x04=PCOR, +0xC0=RGPIO4_PSOR, +0xC4=RGPIO4_PCOR
RGPIO_BL2_SET = 0x4100F044   # バックライト電流レンジ bit11 (0x800)
LCD_PORT      = 0xB0000000   # FlexBus パラレルLCDポート
FN_DELAY_MS   = 0x60001F18   # ビジーウェイト ms 遅延 (loc_cpu 下で動作実績あり)
FN_LCD_INIT   = 0x60015238   # パネル初期化コマンド表プレイヤ (非RTOS)
LCD_INIT_TBL  = 0x6015F48C   # Himax パネル初期化テーブル
FN_SET_WIN    = 0x6001537C   # CASET(0x2A)+PASET(0x2B)+RAMWR(0x2C) (非RTOS)

LCD_W         = 480
LCD_H         = 864
WORDS_FULL    = (LCD_W * LCD_H) // 2   # 207360 = 0x32A00 (2px/word)
COLOR         = 0xF81FF81F             # RGB565 マゼンタ ×2px

def build_proof():
    p = []
    def A(w): p.append(w)
    def pc(): return len(p) * 4

    def send_cmd(cmd):
        # D/C = 0 (CMD): RGPIO1_PCOR = 0x10000
        A(str_imm(6, 4, 4))
        A(dmb_sy())
        A(mov_i(0, cmd))
        A(strh_imm(0, 5, 0))
        A(dmb_sy())
        # D/C = 1 (DATA): RGPIO1_PSOR = 0x10000
        A(str_imm(6, 4, 0))
        A(dmb_sy())

    def send_data(val):
        A(mov_i(0, val))
        A(strh_imm(0, 5, 0))
        A(dmb_sy())

    # 共通レジスタ設定
    load32(A, 4, RGPIO1_PSOR)     # r4 = 0x400F0004
    load32(A, 5, LCD_PORT)        # r5 = 0xB0000000
    load32(A, 6, 0x00010000)      # r6 = bit16 (D/C)
    load32(A, 7, FN_DELAY_MS)     # r7 = 0x60001F18

    # 1. LCD 電源ピン(RGPIO4 bit18 = 0x40000)を 0x600158ec と同一手順で立ち上げ
    load32(A, 9, 0x00040000)      # r9 = bit18
    A(mov_i(8, 10))               # r8 = 10
    pwr_loop = pc()
    A(str_imm(9, 4, 0xC0))        # 0x400F00C4 = 0x40000 (HIGH)
    A(dsb_sy())
    A(mov_i(0, 2))
    A(blx_reg(7))                 # delay(2ms)
    A(str_imm(9, 4, 0xC4))        # 0x400F00C8 = 0x40000 (LOW)
    A(dsb_sy())
    A(mov_i(0, 2))
    A(blx_reg(7))                 # delay(2ms)
    A(subs_i(8, 8, 1))
    A(branch(NE, pc(), pwr_loop))
    A(str_imm(9, 4, 0xC0))        # 0x400F00C4 = 0x40000 (HIGH 維持)
    A(dsb_sy())

    # 2. LCD リセットピン(RGPIO1 bit19 = 0x80000)パルス + 待機(670ms)
    load32(A, 9, 0x00080000)      # r9 = bit19
    A(str_imm(9, 4, 4))           # 0x400F0008 = 0x80000 (RESET LOW)
    A(dsb_sy())
    A(mov_i(0, 10))
    A(blx_reg(7))                 # delay(10ms)
    A(str_imm(9, 4, 0))           # 0x400F0004 = 0x80000 (RESET HIGH)
    A(dsb_sy())
    A(mov_i(8, 67))               # 0x32 + 0x11 = 67 × 10ms (0x60015938 準拠)
    rst_wait = pc()
    A(mov_i(0, 10))
    A(blx_reg(7))
    A(subs_i(8, 8, 1))
    A(branch(NE, pc(), rst_wait))

    # 3. Himax パネル初期化テーブル実行: 0x60015238(0x6015f48c)
    load32(A, 0, LCD_INIT_TBL)
    load32(A, 3, FN_LCD_INIT)
    A(blx_reg(3))

    # 4. IDMOFF(0x38) / バックライト輝度最大(0x51=0xC6 + レンジ2) / DISPON(0x29)
    send_cmd(0x38)
    send_cmd(0x51)
    send_data(0xC6)
    # レンジ2 (0x600155b0 + 0x600155c4 準拠: 0x400F00C8=0x10, 0x4100F044=0x800)
    A(mov_i(0, 0x10))
    A(str_imm(0, 4, 0xC4))
    A(dsb_sy())
    load32(A, 1, RGPIO_BL2_SET)
    load32(A, 0, 0x00000800)
    A(str_imm(0, 1, 0))
    A(dsb_sy())
    send_cmd(0x29)

    # 5. 全画面ウィンドウ設定 + RAMWR: 0x6001537c(0, 480, 0, 864)
    A(mov_i(0, 0))
    A(movw(1, LCD_W))
    A(mov_i(2, 0))
    A(movw(3, LCD_H))
    load32(A, 12, FN_SET_WIN)
    A(blx_reg(12))

    # 6. 0xB0000000 へ RGB565 マゼンタを全画面分ストリーム書込
    load32(A, 0, COLOR)
    load32(A, 1, WORDS_FULL)
    fill_loop = pc()
    A(str_imm(0, 5, 0))
    A(subs_i(1, 1, 1))
    A(branch(NE, pc(), fill_loop))

    # 7. 停止(画面保持)
    A(branch(AL, pc(), pc()))

    return b''.join(struct.pack('<I', w) for w in p)

def selfcheck(code):
    try:
        from capstone import Cs, CS_ARCH_ARM, CS_MODE_ARM, CS_MODE_LITTLE_ENDIAN
    except ImportError:
        print("(capstone未導入: 検証スキップ)"); return
    md = Cs(CS_ARCH_ARM, CS_MODE_ARM | CS_MODE_LITTLE_ENDIAN)
    for ins in md.disasm(code, 0):
        print(f"  {ins.address:#05x}: {ins.bytes.hex()}  {ins.mnemonic:<7} {ins.op_str}")

if __name__ == '__main__':
    out = sys.argv[1] if len(sys.argv) > 1 else 'proof.bin'
    code = build_proof()
    open(out, 'wb').write(code)
    print(f"wrote {out}: {len(code)} bytes (ARM A32, 位置独立)")
    selfcheck(code)
