# ブリングアップ記録 (初期コード実行 → Linux 6.12 完動)

目的: 静的に取れないランタイムデータ(カーネルIRQ表 / 表示コンフィグ / 0x41026000 レジスタ /
keymap 0x622e3cc8 / 機種ID 等)を、実機で読んで**既存の初期化済み描画**で画面出力する自作アドインから開始し、最終的にメインライン Linux 6.12 LTS を起動するまでの記録。
対象は自分の端末(i.MX 7ULP, HAB無効=csf0)。EXECUTE SECURE ADDIN 経路は暗号署名ではなく
フォーマット検査のみ(→ [EXECUTE_SECURE_ADDIN.md](EXECUTE_SECURE_ADDIN.md))。

## パイプライン(3部品)
1. **パッカ [`bootloader/pack_exupdate.py`](../bootloader/pack_exupdate.py)** … 完成&実機検証済み（純 Python AES-128-CBC 内蔵、Open #1〜#3 全ゲート通過確認済）。
   `python3 bootloader/pack_exupdate.py --firmware dataout.img --code bootloader/boot.bin -o EXUPDATE.bin`
   - ブロックA（平文: 機種ID `DY890\0\0\0` / count `0xFFFF` / ヘッダCRC / 平文本体CRC）、`0x00140000` 第2ヘッダ（AES `r2=1`, IV=`file[0x0013FFF0:0x00140000]`）、`0x80` ブロックB＋16B整列コード（AES `r2=3`）、最小サイズ `0x02800100` を自動生成。
2. **ペイロード(A7/A32) [`bootloader/build_payload.py`](../bootloader/build_payload.py) / [`bootloader/boot.c`](../bootloader/boot.c)** … 完成&実機実行成功。LCD電源・リセット復帰 → `0x60015238(0x6015f48c)` → 輝度最大 → `uSDHC0` FAT32 から `ZIMAGE`/`EXWORD.DTB` をロードし Linux 6.12 を起動。
3. **実機前提条件** … すべて確定（下記）。

## 実機依存の未知3点
### ① 機種ID(ブロックA 0x40, 8バイト)= 起動の最大ゲート  ★確定: `44 59 38 39 30 00 00 00` ("DY890"+NUL×3)
- **確定(2026-12-05)**: 機種ID = ASCII `"DY890\0\0\0"` = `4459383930000000`。
  - 根拠: VERSION画面表示「DY890 Rev.F」。イメージ各所のヘッダ形式
    `+0x00 "CASIODICS06"+rev(12B) / +0x0C "D890"(4B) / +0x10 "DY890\0\0\0"(8B)` で、
    ローダ照合位置 struct+0x10 がちょうど `DY890\0\0\0`。全バイト<0x80(ldrsb条件OK)、マジック"CASIO DY3xx"のxx=890とも一致。
  - firmwareヘッダ実例: file 0x01090000 "CASIODICS06B"、VA 0x60259000 "..06A"、VA 0x60ac7800 "..06F"(=本機Rev.F)。
  - ※CPU UID DISPLAYはOCOTPチップ個体UID(`B351/828F/A00E/2638`)で機種IDではない(ローダはdevice側をldrsbで読む→0x80以上は永久不一致)。
- 検査: `[0x6232e5d8]+0x10` の8バイトと一致必須。
- 所在確定: **P = [0x6232e5d8] = 0x6232ebf8(RAM)**、**機種ID = P+0x10 = `0x6232ec08`**。
- 供給: 起動時に **NVM/デバイス情報レコード**(読出 0x60021c74/0x6002172c, 充填 0x60021b48→0x60021b28)
  から組み立て。M4-ready を OCRAM 0x20007800[+0x240] でゲート。**静的な固定flash定数ではない**。
- 近傍のplatform文字列: 0x601492c4 "CASIOPVOS800" / 0x601492d4 "CASIODICS06"(識別用。ただし+0x10の8Bとは別)。
- **入手**: 実機で値を取る。候補:
  - dev メニュー **CPU UID DISPLAY**(submenu @0x6006f968 の index2, 文字列0x601684b0)。
    ※このメニューは CPU/クロック設定群(A7/M4 Core Setting等)内 → **OCOTPチップUID(個体固有)**の疑い。
    これが 0x6232ec08 と一致するかは静的に未確定。
  - **経験的確認が早い**: CPU UID DISPLAY の8バイトで addin をビルド→起動すれば model-ID=CPU UID 確定。
    起動しなければ別物 → RAM-peek手段 or M4/NVM解析が必要。
    (起動できれば、その addin 自身で 0x6232ec08 を読んで確定&以後のダンプに流用できる)

### ② ロードアドレス + エントリ(ブロックB 0x30/0x38) ★確定: `load = 0x63700000` / `entry = 0x63700080`
- ローダ `0x60039850` が `0x600149a8` → `0x60014bf0(0x63700000, 0x03a00000, 1)` を呼び、**`0x63700000..0x67100000` (58 MiB) を 1:1 RWX（実行可能）マップ**した上でロード先を 32 KiB 単位で `memset(0)` → コピー → D-cache clean → `loc_cpu` → `blx entry(0,0,0)`。
- 実機で `load = 0x63700000`, `entry = 0x63700080` の実行に成功。

### ③ 描画 ★確定: FlexBus (`0xB0000000`) 接続のコマンドモード LCD (MIPI-DBI)
- DRAM の `FBtable (0x6228038c)` はソフトウェア裏バッファであり、直書きしても表示されない。
- さらにローダが `blx entry` 直前に `0x60015d38` で LCD パネルを電源OFF（ディープスタンバイ）にする。
- ペイロード内で電源ピン/リセット復帰 → `0x60015238(0x6015f48c)` → `0x38`/`0x51=0xC6`+レンジGPIO/`0x29` → `0x6001537c(0, 864, 0, 480)`（`MADCTL=0x60` 横向きそのまま）→ `0xB0000000` へ RGB565 直書きすれば、RTOS・割込停止状態でも確実に描画できる（詳細 → [DRIVERS.md](DRIVERS.md)）。

## 進め方(インクリメンタル)
1. 最小「proof」アドイン(FB塗り/矩形)→ パッケージ→ロード→実行→描画 の全経路 + ②ロードアドレス検証。
2. 通ったら dumper+hexフォントに拡張。ダンプ対象候補:
   - 機種ID 0x6232ec08 / デバイス情報struct 0x6232ebf8
   - keymap 0x622e3cc8(128×16B) / イベント形式
   - 表示: FB表 0x6228038c / 0x41026000 レジスタ / DRAMシャドウ 0x62420000
   - IRQ: カーネルIRQ登録表(RAM) / 0x20007800(M4共有OCRAM)

## ペイロード
- ビルダ **`build_payload.py`**(cross-asm無し。各A32命令を手エンコード→capstone自己検証。位置独立)。
  - keystone は Py3.15 で distutils不在+dylib不可のため不採用。手エンコード方式で確定。
- **proof.bin(68B, 生成済)**: FBポインタ配列 0x6228038c の全7面を順に、非NULLなら 0xCA800 バイトを
  RGB565マゼンタ(0xF81F)で塗って **b .(停止)**。→ 画面がマゼンタになれば「ロード→実行→描画」全経路OK。
  停止するので確認後に電源再投入。
- ビルド: `build_payload.py proof.bin` → `pack_exupdate.py --code proof.bin --load 0x<addr> --model-id <16hex> -o EXUPDATE.bin`

## 達成タイムライン (2026-12-05 〜 2026-12-06 完動！)
1. **任意 ARM32 ベアメタルコード実行成功 (`proof.bin`)**: `EXECUTE SECURE ADDIN` の全ゲートを突破し LCD 直書きに成功。
2. **ハードウェアダンプ (`dumper.c`, `DUMP.jpg` / `DUMP2.jpg`)**: 128 MiB LPDDR (`0x60000000..0x67FFFFFF`), `GIC-400` (`0x40020000`), `CNTFRQ` 未設定 (1 MHz) を実測確定。
3. **常設 Linux ブートローダ (`boot.c`) & Linux 6.12 LTS 起動 (`SUCCESS.jpg`)**: FlexBus LCD + `uSDHC0` FAT32 ローダから `ZIMAGE` + `EXWORD.DTB` を起動、`/dev/fb0` + `fbcon` + USB Gadget `/dev/ttyGS0` が動作。
4. **物理キーボード (`KEYBOARD.jpg`)**: M4 の `PCTLA`/`PCTLB` 列割込を抑止し、A7 側で 9×8 GPIO マトリクスを直接走査する完全マルチキー対応ドライバ (`exword_mukbd.c`) を実装。
5. **Wi-Fi (`exword_winc1500.c`) & 永続 Alpine Linux (`setup_alpine_sd.sh`)**: ATWINC1510 を Ethernet Bypass Mode で駆動し、LPSPI2 を独立 `FIRC_BUS_CLK` 48 MHz へ分離。SD 第 2 パーティションの Alpine Linux への自動 `switch_root`・`apk`・`sshd` を確立。
6. **CPU 周波数制御 (`exword_cpufreq.c`) & 電源監視 (`exword_power.c`)**: 最大 678 MHz（実験 720 MHz）のスケーリング、および `LPADC1` CH13 バッテリー残量＋`PTB19` USB 給電検出を実装。
7. **ALSA オーディオ (`exword_audio.c`)**: `SAI0` + `eDMA0` + `LPI2C3` Codec `0x1A` を実装。M4 起動時ピン制御クリア (`0x00000700`) と **`SEMA42_0 GATE0` (`0x4101B000`) による M4 `VLPS/STOP` ディープスリープ抑止** の発見により、スピーカー・イヤホン自動切替・音量調整・MP3 再生が完全動作！
