# ExHacked-Word *(pronounced "exact-word")*

**CASIO EX-word DY890 (NXP i.MX 7ULP)** 上で **メインライン Linux 6.12 LTS + 永続 Alpine Linux (`armv7`)** を非破壊（microSD カード起動・内蔵 eMMC 無改変）で動作させるブートローダ・カスタムドライバ群・ハードウェア解析ドキュメントのリポジトリです。

![EX-word DY890 booting Linux 6.12](docs/images/SUCCESS.jpg)

---

## 動作確認済みハードウェア一覧

| 機能 | ハードウェア / 実装 | Linux デバイス / 状態 |
|---|---|---|
| **ブートローダ** | `DEVELOPER MENU -> EXECUTE SECURE ADDIN` (`EXUPDATE.bin`) | 非破壊・SD カード起動（内蔵 eMMC は完全無改変） |
| **ディスプレイ** | 864×480 RGB565 FlexBus MIPI-DBI LCD (`0xB0000000`, HX8398 系) | `/dev/fb0` + `fbcon` + 輝度調整 ([exword_fb.c](kernel/drivers/exword_fb.c)) |
| **物理キーボード** | M4 ドメイン `RGPIO0` 9×8 直接マトリクス走査（48 キー＋Fn 層） | `/dev/input/event0` 同時押し対応 ([exword_mukbd.c](kernel/drivers/exword_mukbd.c)) |
| **microSD ストレージ** | `uSDHC0` (`0x40370000`) + `PTD6` 電源レギュレータ | `/dev/mmcblk0p1` (FAT32 `/boot`), `/dev/mmcblk0p2` (ext4 Alpine) |
| **USB シリアル** | ChipIdea USB OTG (`0x40330000`) Gadget CDC-ACM | `/dev/ttyGS0`（ホスト PC からシリアルログイン可能） |
| **Wi-Fi** | Microchip `ATWINC1510-MR210PB` (FW 19.6.7, Ethernet Bypass Mode)<br>`LPSPI2` を独立 `FIRC_BUS_CLK` (48 MHz, SCK=8 MHz) 駆動 | `wlan0` / WPA2-PSK / DHCP / `sshd` ([exword_winc1500.c](kernel/drivers/exword_winc1500.c)) |
| **CPU 周波数制御** | i.MX 7ULP Cortex-A7 (`SCG1` / `SMC1` / `PMC1`) | `/sys/devices/system/cpu/cpufreq` 最大 678 MHz（実験 720 MHz）([exword_cpufreq.c](kernel/drivers/exword_cpufreq.c)) |
| **バッテリー / USB 電源** | `LPADC1` CH13 (`PTB12`, 単3×2本 アルカリ/Ni-MH) + `PTB19` VBUS | `/sys/class/power_supply/exword-{battery,usb}` ([exword_power.c](kernel/drivers/exword_power.c)) |
| **オーディオ (ALSA)** | `SAI0` + `eDMA0` + `LPI2C3` Codec `0x1A` + `SEMA42_0 GATE0` M4 覚醒ロック | `hw:0,0` / スピーカー・イヤホン自動切替 / 16 段階音量 / MP3 再生 ([exword_audio.c](kernel/drivers/exword_audio.c)) |

> **安全設計**: 内蔵 eMMC（`uSDHC1`）は Device Tree で意図的に無効化し、ATWINC1500 の内部 SPI フラッシュ（純正ファームウェア / Wi-Fi 認証情報）にも一切書き込みません。電源を入れ直せばいつでも純正の電子辞書としてそのまま起動します。

---

## アーキテクチャ概要

i.MX 7ULP は **Cortex-A7** と **Cortex-M4** のヘテロ構成です。本プロジェクトでは起動済みの純正 Cortex-M4 RTOS を止めずに共存させつつ、A7 側メインライン Linux 6.12 から全ペリフェラルを制御しています。

```text
+-------------------------------------------------------------------+
|  Cortex-A7 : Mainline Linux 6.12 LTS + Alpine Linux (armv7)       |
|  128 MiB LPDDR (0x60000000..0x67FFFFFF), GIC-400 (0x40020000)     |
|                                                                   |
|  [A7 Domain]                                                      |
|   - FlexBus CS0 (0xB0000000)  --> exword_fb / exword_lcdcon       |
|   - uSDHC0      (0x40370000)  --> mmcblk0 (FAT32 /boot + ext4 /)  |
|   - USB0 OTG    (0x40330000)  --> g_serial (/dev/ttyGS0)          |
|   - LPSPI2      (0x40290000)  --> exword_winc1500 (wlan0, FIRC)   |
|   - SCG1/SMC1   (0x403E0000)  --> exword_cpufreq                  |
|                                                                   |
|  [Cross-Domain -> M4 Domain Peripherals]                          |
|   - RGPIO0/PCTL (0x4100F000)  --> exword_mukbd (M4 IRQ 抑止+走査) |
|   - LPADC1 CH13 (0x410AD000)  --> exword_power (電池残量+VBUS)    |
|   - SAI0+eDMA0  (0x41037000)  --> exword_audio (ALSA + LPI2C3)    |
|   - SEMA42_0    (0x4101B000)  --> GATE0 ロックで再生中 M4 STOP 抑止|
+-------------------------------------------------------------------+
```

---

## ディレクトリ構成

```text
.
├── README.md
├── bootloader/
│   ├── Makefile                   # boot.bin / dumper.bin / EXUPDATE.bin ビルド
│   ├── boot.c                     # 常設 ARM32 Linux ブートローダ (LCD + uSDHC0 FAT32 -> zImage/DTB)
│   ├── dumper.c                   # 実機レジスタ・RAM 調査用ベアメタルダンプツール
│   ├── build_payload.py           # 初期実機検証用 A32 最小ペイロード生成スクリプト
│   ├── elf2bin.py                 # 依存なし単一オブジェクト ARM32 ELF -> フラットバイナリ変換
│   └── pack_exupdate.py           # EXUPDATE.bin パッカ（鍵は手元の dataout.img から抽出）
├── kernel/
│   ├── Dockerfile.builder         # Linux 6.12 ARMv7 クロスビルド用 Docker イメージ定義
│   ├── make_kernel.sh             # Linux 6.12 + BusyBox initramfs + switch_root 一括ビルド
│   ├── setup_alpine_sd.sh         # microSD 第2パーティション用 Alpine Linux インストーラ
│   ├── dts/
│   │   └── imx7ulp-exword-dy890.dts
│   └── drivers/
│       ├── exword_lcdcon.c        # 起動直後用 FlexBus LCD テキストコンソール
│       ├── exword_fb.c            # 864x480 RGB565 fbdev ドライバ + バックライト制御
│       ├── exword_mukbd.c         # 9x8 GPIO マトリクスキーボードドライバ
│       ├── exword_winc1500.c      # ATWINC1510 SPI Wi-Fi (Ethernet Bypass Mode)
│       ├── exword_cpufreq.c       # Cortex-A7 動的周波数スケーリング
│       ├── exword_power.c         # LPADC1 バッテリー監視 + USB VBUS 電源ドライバ
│       └── exword_audio.c         # SAI0 + eDMA0 + LPI2C3 Codec 0x1A ALSA ドライバ
├── tools/
│   ├── disasm.py                  # Capstone ARM32/Thumb-2 逆アセンブラ補助
│   └── emmc_read.py               # eMMC イメージ (FAT16 / VA 変換) 解析補助
└── docs/
    ├── TECHNICAL_OVERVIEW.md      # ブート〜全ドライバ・M4 共存・デバッグ記録の技術総説
    ├── HARDWARE.md                # 実測＋解析済みハードウェア・レジスタ・ピンマップ総覧
    ├── DRIVERS.md                 # 各カスタム Linux ドライバ設計と解析メモ
    ├── EXECUTE_SECURE_ADDIN.md    # EXUPDATE.bin ローダ (`sub_60039540`) 仕様解析
    ├── BRINGUP.md                 # 初回コード実行から Linux 6.12 完動までの記録
    └── images/                    # 実機動作写真 (SUCCESS / KEYBOARD / DUMP / KERNELPANIC)
```

詳しくは技術総説ドキュメント [docs/TECHNICAL_OVERVIEW.md](docs/TECHNICAL_OVERVIEW.md) を参照してください。

---

## クイックスタート

### 1. ブートローダ (`EXUPDATE.bin`) のビルド

本リポジトリにはカシオ純正ファームウェアおよび AES 鍵は含まれていません。ご自身の端末からダンプしたファームウェアイメージ（`DATAOUT.BIN`）を指定すると、`pack_exupdate.py` が必要な鍵/IV を自動抽出して `EXUPDATE.bin` を生成します。

```sh
cd bootloader
make boot.bin
make exupdate FIRMWARE=../dataout.img OUT=../EXUPDATE.bin
```

### 2. Linux 6.12 カーネル (`ZIMAGE` / `EXWORD.DTB`) のビルド

```sh
# 1. ビルド用 Docker イメージ作成
docker build -t exword-arm-builder -f kernel/Dockerfile.builder kernel

# 2. Linux 6.12 ソースを永続ボリュームへ展開（初回のみ）
docker volume create exword_linux_src
docker run --rm -v exword_linux_src:/build exword-arm-builder bash -c \
  "curl -fsSL https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-6.12.tar.xz | tar -xJ -C /build"

# 3. ZIMAGE と EXWORD.DTB をビルド（2回目以降は約 10 秒）
#    オプション: -e EXWORD_STOCK_HSRUN=1 (678.86MHz) / -e EXWORD_STOCK_HSRUN=720 (720MHz)
mkdir -p linux_out
docker run --rm \
  -e EXWORD_STOCK_HSRUN=720 \
  -v exword_linux_src:/build \
  -v "$PWD/kernel:/src_in:ro" \
  -v "$PWD/linux_out:/out" \
  exword-arm-builder bash /src_in/make_kernel.sh
```

### 3. microSD カードのセットアップ

microSD カードを以下のようにパーティション分割します：
- **第 1 パーティション (FAT32)**: `EXUPDATE.bin`, `linux_out/ZIMAGE`, `linux_out/EXWORD.DTB` をルートへ配置
- **第 2 パーティション (ext4, 任意)**: 永続 Alpine Linux ルート FS を入れる場合、Linux PC 上で以下を実行：
  ```sh
  sudo bash kernel/setup_alpine_sd.sh /dev/sdX2
  ```
  （第 2 パーティションが無い場合は内蔵 BusyBox initramfs シェルでそのまま起動します。）

### 4. 実機での起動

1. microSD カードを EX-word DY890 に挿入（USB 給電推奨）。
2. `DEVELOPER MENU` → **`EXECUTE SECURE ADDIN`** を実行。
3. ブートローダが `ZIMAGE` と `EXWORD.DTB` を読み込み、Linux 6.12（および Alpine Linux）が起動します！

---

## よく使うコマンド（Alpine Linux 起動後）

### Wi-Fi 接続（自動接続保存・NTP 時刻同期対応）
```sh
wifi scan
wifi connect <SSID> <PASSWORD>
wifi save <SSID> <PASSWORD>   # 次回起動時から自動接続 + sshd 起動
```

### オーディオ再生（スピーカー / イヤホン自動切替）
```sh
# 音量調整 (0..15) / 出力切替
amixer sset Master 10
amixer sset 'Output Route' Auto   # Auto / Speaker / Headphone

# 44.1kHz の MP3 等も自動リサンプルで再生するための /etc/asound.conf
cat << 'EOF' > /etc/asound.conf
pcm.!default { type plug; slave.pcm "hw:0,0"; }
ctl.!default { type hw; card 0; }
EOF

apk add mpg123
mpg123 song.mp3
```

### CPU 周波数変更（`EXWORD_STOCK_HSRUN=720` 付き DTB の場合）
```sh
cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_available_frequencies
echo 720000 > /sys/devices/system/cpu/cpu0/cpufreq/scaling_setspeed
cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq
```

### バッテリー・USB 電源状態の確認
```sh
cat /sys/class/power_supply/exword-usb/online
cat /sys/class/power_supply/exword-battery/{present,status,voltage_now,capacity,battery_type}
# Ni-MH (eneloop 等) を使う場合:
echo nimh > /sys/class/power_supply/exword-battery/battery_type
```

---

## 免責事項 / Disclaimer

- 本リポジトリは所有する実機での教育・研究・ハードウェア互換性検証を目的としています。
- カシオ計算機株式会社の純正ファームウェア・辞書コンテンツ・暗号鍵は一切含まれていません。
- 実行はすべて自己責任で行ってください。
