# ExHacked-Word *(pronounced "exact-word")*

**CASIO EX-word DY890 (NXP i.MX 7ULP)** 上で **メインライン Linux 6.12 LTS + 永続 Alpine Linux (`armv7`)** を非破壊（microSD カード起動・内蔵 eMMC 無改変）で動作させるブートローダ・カスタムドライバ群・ハードウェア解析ドキュメントのリポジトリです。

![EX-word DY890 booting Linux 6.12](docs/images/SUCCESS.jpg)

---

## 動作確認済みハードウェア一覧

| 機能 | ハードウェア / 実装 | Linux デバイス / 状態 |
|---|---|---|
| **ブートローダ** | `TEST MENU -> OS UPDATE` (`UPDADN_Z.BIN`, 平文 7.3 KB・鍵不要)<br>（従来の `DEVELOPER MENU -> EXECUTE SECURE ADDIN` も互換対応） | 非破壊・SD カード起動（内蔵 eMMC は完全無改変） |
| **ディスプレイ (DRM/KMS)** | 864×480 RGB565 FlexBus MIPI-DBI LCD (`0xB0000000`, HX8398 系)<br>64×64 ARGB8888 カーソルプレーン + 差分矩形 `writesl()` 転送 + 3段GPIO/MIPI-DBI `0x51` バックライト + 画面スリープ (`DISPOFF`/`SLPIN`) | `/dev/dri/card0` (`panel-mipi-dbi`), `/dev/fb0` (`fbcon`), `/sys/class/backlight/exword-backlight`, DRM DPMS ([exword_drm.c](kernel/drivers/exword_drm.c)) |
| **3D / 2D GPU** | Vivante **GC600 / GC7000NanoUltra** (`0x41800000`, 3D) + **GC320** (`0x41880000`, 2D) | `/dev/dri/renderD128` (`etnaviv` DRM + Mesa `kmsro` OpenGL 2.0/2.1 & GLES 2.0) |
| **タッチパネル / スタイラス** | **ROHM BU21029MUV** (`LPI2C1 @ 0x41035000`, addr `0x40`) + `PTB3` PENIRQ<br>M4 SRAM (`0x1ffea3f4`) の工場キャリブレーション値を自動読込 | `/dev/input/event1` (`ABS_X`/`ABS_Y`/`BTN_TOUCH`, 100 Hz) ([exword_touch.c](kernel/drivers/exword_touch.c)) |
| **物理キーボード / 蓋センサー** | M4 ドメイン `RGPIO0` 9×8 直接マトリクス走査（48 キー＋Fn 層）<br>蓋 Hall センサー `PTB7`（M4 蓋割込を MU `0x8002` + `PCTLB_PCR7` で抑止） | `/dev/input/event0` 同時押し対応 + `SW_LID`（閉じで LCD スリープ, *実機未検証*） ([exword_mukbd.c](kernel/drivers/exword_mukbd.c)) |
| **microSD ストレージ** | `uSDHC0` (`0x40370000`) + `PTD6` 電源レギュレータ | `/dev/mmcblk0p1` (FAT32 `/boot`), `/dev/mmcblk0p2` (ext4 Alpine) |
| **USB シリアル** | ChipIdea USB OTG (`0x40330000`) Gadget CDC-ACM | `/dev/ttyGS0`（ホスト PC からシリアルログイン可能） |
| **Wi-Fi** | Microchip `ATWINC1510-MR210PB` (FW 19.6.7, Ethernet Bypass Mode)<br>`LPSPI2` を独立 `FIRC_BUS_CLK` (48 MHz, SCK=8 MHz) 駆動 | `wlan0` / WPA2-PSK / DHCP / `sshd` ([exword_winc1500.c](kernel/drivers/exword_winc1500.c)) |
| **CPU 周波数・省電力制御** | i.MX 7ULP Cortex-A7 (`SCG1` / `SMC1` / `PMC1`) | `327.7 MHz @ 1.00V` (RUN `powersave`/`ondemand`) ↔ `475.2 MHz` ↔ `720 MHz @ 1.125V` (HSRUN), `cpu-mode` ([exword_cpufreq.c](kernel/drivers/exword_cpufreq.c)) |
| **電源 / RTC / 再起動 / シャットダウン** | `LPADC1` CH13 電池監視 + `PTB19` VBUS + PMIC `0x4B` 内蔵 RTC (M4 MU `0xB004`/`0xB003`) + `WDOG0` リセット + M4 VLLS `poweroff` (`0x8003`) | `/sys/class/power_supply/exword-{battery,usb}`, `/dev/rtc0` (`hwclock`), `reboot` / `reboot-test` / `poweroff`（電源ボタン復帰対応）, `echo mem > /sys/power/state`（`SMC1 STOP`、電源ボタン/蓋開きで復帰, *実機未検証*）([exword_power.c](kernel/drivers/exword_power.c)) |
| **オーディオ (ALSA)** | `SAI0` + `eDMA0` + `LPI2C3` Codec `0x1A` + `SEMA42_0 GATE0` M4 覚醒ロック | `hw:0,0` / スピーカー・イヤホン自動切替 / 16 段階音量 / MP3 再生 / マイク録音 `arecord`（mono 16/32/48 kHz, *実機未検証*） ([exword_audio.c](kernel/drivers/exword_audio.c)) |
| **GUI デスクトップ (実験)** | Xorg + `i3wm` + `i3bar` (`DefaultDepth 16` RGB565 ネイティブ)<br>標準: `modesetting`+`Glamor` (GC600) / **デュアルGPU**: `armada`+`etnadrm_gpu` (**GC320 2D+Xv** & **GC600 3D DRI3**) | GC320 2D+`mpv --vo=xv` 24fps 0ドロップ・Xorg 省メモリ化 / GC600 3D OpenGL 2.1 同時稼働 ([config/x11/](config/x11/)) |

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
|   - FlexBus CS0 (0xB0000000)  --> exword_drm (card0/fb0) + lcdcon |
|   - Vivante GPU (0x41800000)  --> etnaviv (GC600 3D + GC320 2D)   |
|   - uSDHC0      (0x40370000)  --> mmcblk0 (FAT32 /boot + ext4 /)  |
|   - USB0 OTG    (0x40330000)  --> g_serial (/dev/ttyGS0)          |
|   - LPSPI2      (0x40290000)  --> exword_winc1500 (wlan0, FIRC)   |
|   - SCG1/SMC1   (0x403E0000)  --> exword_cpufreq                  |
|                                                                   |
|  [Cross-Domain -> M4 Domain Peripherals]                          |
|   - RGPIO0/PCTL (0x4100F000)  --> exword_mukbd (M4 IRQ 抑止+走査) |
|   - LPI2C1+PTB3 (0x41035000)  --> exword_touch (ROHM BU21029MUV)  |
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
│   ├── Makefile                   # boot.bin / UPDADN_Z.BIN / EXUPDATE.bin / dumper.bin ビルド
│   ├── boot.c                     # 常設 ARM32 Linux ブートローダ (LCD + uSDHC0 FAT32 -> zImage/DTB)
│   ├── dumper.c                   # 実機レジスタ・RAM 調査用ベアメタルダンプツール
│   ├── build_payload.py           # 初期実機検証用 A32 最小ペイロード生成スクリプト
│   ├── elf2bin.py                 # 依存なし単一オブジェクト ARM32 ELF -> フラットバイナリ変換
│   ├── pack_updadn.py             # 平文 UPDADN_Z.BIN パッカ（TEST MENU -> OS UPDATE 用・鍵不要 7.3 KB）
│   └── pack_exupdate.py           # 旧 EXUPDATE.bin パッカ（EXECUTE SECURE ADDIN 用・要ダンプ鍵抽出）
├── kernel/
│   ├── Dockerfile.builder         # Linux 6.12 ARMv7 クロスビルド用 Docker イメージ定義
│   ├── make_kernel.sh             # Linux 6.12 + BusyBox initramfs 一括ビルド（GUI / CUI 切替対応）
│   ├── setup_alpine_sd.sh         # microSD 第2パーティション用 Alpine インストーラ（--gui / --cui 対応）
│   ├── dts/
│   │   └── imx7ulp-exword-dy890.dts
│   └── drivers/
│       ├── exword_lcdcon.c        # 起動直後用 FlexBus LCD テキストコンソール
│       ├── exword_drm.c           # 864x480 FlexBus DRM/KMS (EXWORD_GUI=1 時: panel-mipi-dbi + 64x64 カーソル)
│       ├── exword_fb.c            # 軽量 fbdev ドライバ (EXWORD_GUI=0 CUI 専用ビルド時)
│       ├── exword_mukbd.c         # 9x8 GPIO マトリクスキーボードドライバ
│       ├── exword_touch.c         # ROHM BU21029MUV スタイラス・タッチスクリーン (LPI2C1)
│       ├── exword_winc1500.c      # ATWINC1510 SPI Wi-Fi (Ethernet Bypass Mode)
│       ├── exword_cpufreq.c       # Cortex-A7 動的周波数スケーリング (起動時自動設定対応)
│       ├── exword_power.c         # LPADC1 バッテリー監視 + USB VBUS 電源ドライバ
│       └── exword_audio.c         # SAI0 + eDMA0 + LPI2C3 Codec 0x1A ALSA ドライバ
├── distro/                        # Alpine ベース配布物: APKBUILD 群・署名付き apk リポジトリ・SD イメージ作成 (distro/README.md)
├── config/
│   └── x11/                       # Xorg (modesetting+Glamor) / i3wm / mpv.conf / exword-status / glycin_fix.c 一式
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

> **SD イメージで始める場合**: [distro/](distro/README.md) のスクリプトで、ローダ・カーネル・Alpine ユーザーランドを含む書き込むだけの SD イメージ（`.img.xz`）と署名付き apk リポジトリを作れます（`sh distro/scripts/build.sh`）。以下は各部品を手動でビルドする手順です。

### 1. ブートローダ (`UPDADN_Z.BIN`) のビルド

`TEST MENU -> OS UPDATE` が読み込む平文ローダ形式（`UPDADN_Z.BIN`, 約 7.3 KB）を使用するため、**ファームウェアダンプや AES 鍵の抽出は一切不要**です。

```sh
cd bootloader
make updadn       # ../UPDADN_Z.BIN (~7.3 KB) を生成
```

<details>
<summary>従来の暗号化ローダ (<code>EXUPDATE.bin</code> / <code>EXECUTE SECURE ADDIN</code>) を使う場合</summary>

ご自身の端末からダンプしたファームウェア（`dataout.img`）を指定してビルドできます：
```sh
cd bootloader
make exupdate FIRMWARE=../dataout.img OUT=../EXUPDATE.bin
```
</details>

### 2. Linux 6.12 カーネル (`ZIMAGE` / `EXWORD.DTB`) のビルド

```sh
# 1. ビルド用 Docker イメージ作成
docker build -t exword-arm-builder -f kernel/Dockerfile.builder kernel

# 2. Linux 6.12 ソースを永続ボリュームへ展開（初回のみ）
docker volume create exword_linux_src
docker run --rm -v exword_linux_src:/build exword-arm-builder bash -c \
  "curl -fsSL https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-6.12.tar.xz | tar -xJ -C /build"

# 3. ZIMAGE と EXWORD.DTB をビルド（2回目以降は約 10 秒）
#    オプション:
#      -e EXWORD_GUI=1           : GUI 構成（既定: DRM/KMS + Vivante GPU + タッチ + namespaces + 24 MiB CMA）
#      -e EXWORD_GUI=0           : CUI 専用軽量構成（exword_fb のみ、DRM/GPU/CMA 無効で空き RAM 最大化）
#      -e EXWORD_STOCK_HSRUN=1   : 純正 HSRUN 678.86 MHz 有効化
#      -e EXWORD_STOCK_HSRUN=720 : 実験 720 MHz 有効化
#      -e EXWORD_BOOT_FREQ=720   : 起動時に自動で指定周波数へ切替（475 / 678 / 720 / max）
mkdir -p linux_out
docker run --rm \
  -e EXWORD_GUI=1 \
  -e EXWORD_STOCK_HSRUN=720 \
  -e EXWORD_BOOT_FREQ=720 \
  -v exword_linux_src:/build \
  -v "$PWD/kernel:/src_in:ro" \
  -v "$PWD/linux_out:/out" \
  exword-arm-builder bash /src_in/make_kernel.sh
```

### 3. microSD カードのセットアップ

microSD カードを以下のようにパーティション分割します：
- **第 1 パーティション (FAT32)**: `UPDADN_Z.BIN`, `linux_out/ZIMAGE`, `linux_out/EXWORD.DTB` をルートへ配置
- **第 2 パーティション (ext4, 任意)**: 永続 Alpine Linux ルート FS を入れる場合、Linux PC 上で以下を実行（`--cui` / `--gui` 省略時は対話メニューで選択可能）：
  ```sh
  # GUI 構成（Xorg + Vivante GC600 Glamor + i3wm + スタイラス + GTK3 対策を組み込み）
  sudo bash kernel/setup_alpine_sd.sh /dev/sdX2 --gui

  # CUI 専用軽量構成（コンソール + Wi-Fi + ALSA のみ）
  sudo bash kernel/setup_alpine_sd.sh /dev/sdX2 --cui
  ```
  - `--gui` 実行時、ホスト PC に `qemu-user-static`（`qemu-arm-static`）があれば chroot 内で Xorg / Mesa / i3wm / `libglycin_fix.so` まで事前導入します。無い場合も全設定ファイルと `/usr/local/bin/exword-install-gui` が自動配置されるため、実機起動後に Wi-Fi 接続して `exword-install-gui` を実行するだけで完了します。
  - 第 2 パーティションが無い場合は内蔵 BusyBox initramfs シェルでそのまま起動します。

### 4. 実機での起動

1. microSD カードを EX-word DY890 に挿入（USB 給電推奨）。
2. `TEST MENU` → **`OS UPDATE`** を実行（`NOW LOADING UPDATE MODULE 0:Z .. OK`）。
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

### 省電力・バックライト・画面スリープ・内蔵時計・電源制御
```sh
# バックライト輝度調整 (0..255, +/-) と画面スリープ
brightness 120
brightness -
brightness +
brightness sleep    # LCD DISPOFF+SLPIN + バックライト消灯
brightness wake     # SLPOUT+DISPON + 再描画

# CPU 省電力プロファイル切替
cpu-mode eco        # RUN モード ondemand (327.7 <-> 475.2 MHz @ 1.00V)
cpu-mode low        # powersave 固定 (327.7 MHz @ 1.00V)
cpu-mode turbo      # 720 MHz @ 1.125V HSRUN
cpu-mode status

# 内蔵電池バックアップ RTC (/dev/rtc0, 起動時に自動反映・終了時に自動保存)
hwclock -r          # ハードウェア RTC 読み出し
hwclock -w          # 現在システム時刻を RTC へ保存

# バッテリー・USB 電源状態の確認
cat /sys/class/power_supply/exword-usb/online
cat /sys/class/power_supply/exword-battery/{present,status,voltage_now,capacity,battery_type}
# Ni-MH (eneloop 等) を使う場合:
echo nimh > /sys/class/power_supply/exword-battery/battery_type

# クリーンシャットダウン（M4 VLLS 完全電源OFF、電源ボタンで復帰）
poweroff

# クリーン再起動（通常の電子辞書へ戻る）
reboot

# 複数キー同時押しなしで直接 TEST MENU へ再起動（OS UPDATE で Linux 再起動するときに超便利）
reboot-test
```

### 実験的 GUI（X11 + `i3wm` + Vivante 3D GPU + スタイラス）
`setup_alpine_sd.sh --gui` で構築した場合、設定ファイルは自動配置済みです（ホスト側 chroot 導入が無かった場合のみ、実機で Wi-Fi 接続後に `exword-install-gui` を 1 回実行してください）。

既存環境へ手動導入する場合：
1. Alpine Linux 上で必要パッケージを導入：
   ```sh
   apk add xorg-server xinit xf86-input-evdev mesa-dri-gallium mesa-demos \
           i3wm dmenu xterm xsetroot xset xrdb font-dejavu font-misc-misc alsa-utils
   ```
2. [config/x11/](config/x11/) の設定ファイルを配置：
   - `10-exword.conf` → `/etc/X11/xorg.conf.d/10-exword.conf`
   - `xserverrc` → `/root/.xserverrc` (`chmod +x`)
   - `xinitrc` → `/root/.xinitrc` (`chmod +x`)
   - `Xresources` → `/root/.Xresources`
   - `i3.config` → `/root/.config/i3/config`
   - `mpv.conf` → `/root/.config/mpv/mpv.conf`（Vivante GC600 `vo=gpu` + 128 MiB 向け省メモリ設定）
   - `exword-status` → `/usr/local/bin/exword-status` (`chmod +x`)
   - （メモリ不足対策）カーネルは `CONFIG_ZRAM`（LZ4）を有効化済みで、`rcS` 起動時に **microSD 書き込みゼロの 96 MiB 圧縮 RAM スワップ (`/dev/zram0`)** を自動有効化します。
   - （GTK3 / `deadbeef` 等の `glycin` 128 MiB メモリ上限対策）`glycin_fix.c` をコンパイルして `/usr/local/lib/libglycin_fix.so` へ配置：
     ```sh
     gcc -shared -fPIC -O2 config/x11/glycin_fix.c -o /usr/local/lib/libglycin_fix.so -ldl
     ```
3. （任意・推奨）**2D GPU (`Vivante GC320`) + ハードウェア XVideo (`Xv`) + 3D (`GC600` DRI3) デュアル GPU 構成**へ切り替える場合：
   ```sh
   sh config/x11/build_armada_gc320.sh
   ```
   - `xf86-video-armada`（`armada_drv.so` + `etnadrm_gpu.so`）をビルド・導入し、2D 描画・`A8` フォント描画・`mpv --vo=xv`（YUV→RGB565 ハードウェア拡大縮小）を **GC320 2D GPU** へオフロードしつつ、OpenGL 3D は **GC600 (DRI3)** で同時稼働させます（Xorg メモリ消費も大幅削減）。
4. 実機コンソールから起動：
   ```sh
   startx -- vt1
   ```

| キー（Alt/Super 不要） | 動作 |
| :--- | :--- |
| `F1` / `F2` / `F3`（上段辞書キー） | ワークスペース 1〜3 切替（`Shift` 併用で移動） |
| `F4` / `Shift+F4` | 分割⇔タブ切替 / フルスクリーン |
| `F5` / `F6` | `xterm` 起動 / `dmenu_run` 起動（`Shift+F5`/`F6` でバックライト暗/明） |
| `Ctrl+Shift+s` / `Ctrl+Shift+p` | 画面スリープ (`xset dpms force off`) / CPU `eco`↔`turbo` トグル |
| `Ctrl+Shift` + 矢印 / `h` / `v` | フォーカス移動 / 横分割 / 縦分割 |
| `Ctrl+Shift+z` / `q` / `e` | リサイズモード / ウィンドウ終了 / X11 終了 |
| スタイラス（750ms 長押し） | 左クリック・ドラッグ（長押しで右クリック） |

---

## 免責事項 / Disclaimer

- 本リポジトリは所有する実機での教育・研究・ハードウェア互換性検証を目的としています。
- カシオ計算機株式会社の純正ファームウェア・辞書コンテンツ・暗号鍵は一切含まれていません。
- 実行はすべて自己責任で行ってください。

## ライセンス / License

このリポジトリは部分ごとにライセンスが異なります。

| 対象 | ライセンス |
|---|---|
| `kernel/drivers/*.c`・`kernel/dts/`（Linux カーネルに組み込まれるドライバと Device Tree） | **GPL-2.0**（各ファイル先頭の `SPDX-License-Identifier` に従う） |
| 上記以外（`bootloader/`・`tools/`・`config/`・`distro/` のスクリプトや設定・ドキュメント） | **MIT**（[LICENSE](LICENSE)） |

`kernel/` 配下の各ファイルが宣言している識別子は `GPL-2.0`・`GPL-2.0-only`・`GPL-2.0+` のいずれかです（実際の宣言は各ファイル先頭の `SPDX-License-Identifier` が正）。GPL-2.0 の全文は [LICENSES/GPL-2.0](LICENSES/GPL-2.0)（SPDX `GPL-2.0-only` の標準テキスト）に収録しています。

配布するカーネル（`ZIMAGE`）は、Linux 6.12 の公式ソースに [kernel/make_kernel.sh](kernel/make_kernel.sh) がドライバを追加・修正してビルドしたものです。対応するソースはすべてこのリポジトリと kernel.org の Linux 6.12 tarball で揃います。[distro/](distro/README.md) で作るイメージやパッケージには、ビルドした時点のコミット（`/etc/os-release` の `BUILD_ID`）が記録されます。
