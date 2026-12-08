# CASIO EX-word DY890 (i.MX 7ULP) へのメインライン Linux 6.12 移植と全ペリフェラル解析・ドライバ実装

対象実機: **CASIO EX-word DY890**（NXP i.MX 7ULP: Cortex-A7 + Cortex-M4, LPDDR 128 MiB）  
リポジトリ: **ExHacked-Word** — https://github.com/RPbeee/ExHacked-Word

本記事は、CASIO EX-word DY890 上で内蔵 eMMC を一切改変せず（microSD 起動・完全非破壊）、**メインライン Linux 6.12 LTS + 永続 Alpine Linux (`armv7`)** を動作させ、LCD・物理キーボード・USB Gadget・Wi-Fi・CPUFreq・バッテリー/USB 電源監視・ALSA オーディオまで一通り実機稼働させた際の**ハードウェア解析結果・ドライバ設計・主な技術的障壁と解決策**をまとめた技術メモです。

---

## 1. システム構成と A7 / M4 ヘテロ共存アーキテクチャ

NXP i.MX 7ULP は **Cortex-A7（メイン）** と **Cortex-M4（リアルタイム / 電源管理）** の 2 ドメイン構成をとっています。本移植では起動済みの純正 Cortex-M4 ファームウェア（FreeRTOS）を停止させず、A7 側のメインライン Linux 6.12 から一部 M4 ドメインペリフェラルを跨いで制御する構成を採用しました。

```text
+------------------------------------------------------------------------+
|  NXP i.MX 7ULP (CASIO EX-word DY890)                                   |
|  DRAM: 128 MiB LPDDR on CS0 (0x60000000..0x67FFFFFF)                   |
|                                                                        |
|  [Cortex-A7 Domain : Mainline Linux 6.12 LTS + Alpine Linux (armv7)]   |
|   - GIC-400      0x40020000 (GICD 0x40021000 / GICC 0x40022000)        |
|   - FlexBus CS0  0xB0000000 -> exword_lcdcon / exword_fb (864x480)     |
|   - uSDHC0       0x40370000 -> microSD (FAT32 /boot + ext4 rootfs)     |
|   - uSDHC1       0x40380000 -> 内蔵 eMMC (DTB で意図的に disabled)      |
|   - USB0 OTG     0x40330000 -> ci_hdrc_imx + g_serial (/dev/ttyGS0)    |
|   - LPSPI2       0x40290000 -> exword_winc1500 (FIRC_BUS_CLK 48MHz)    |
|   - SCG1 / SMC1  0x403E0000 -> exword_cpufreq (475 / 678 / 720 MHz)    |
|                                                                        |
|  [Cross-Domain Access -> M4 Domain (純正 M4 RTOS 稼働中)]               |
|   - RGPIO0/PCTL  0x4100F000 / 0x4103F000 -> exword_mukbd (9x8 matrix)  |
|   - LPADC1 CH13  0x410AD000              -> exword_power (電池+VBUS)   |
|   - LPI2C3       0x41035000              -> PMIC 0x4B / Codec 0x1A     |
|   - SAI0 + eDMA0 0x41037000 / 0x41008000 -> exword_audio (ALSA PCM)    |
|   - SEMA42_0     0x4101B000              -> GATE0 ロックで M4 STOP抑止  |
+------------------------------------------------------------------------+
```

### ファームウェアダンプ (`DATAOUT.BIN`) のアドレス対応
解析時の仮想アドレス（VA）と eMMC ダンプ内ファイルオフセットの対応は以下の通りです。

- **A7 ファーム (ARM32 + Thumb-2 混在)**: `file_off = VA - 0x60000000 + 0x01090200`（IVT `@0x0127a998`, `csf=0` = HAB 署名なし）
- **M4 ファーム (Thumb-2)**: `file_off = VA - 0x1ffd0000 + 0x01141490`

---

## 2. ブートチェーン解析と常設 Linux ブートローダ

### 2.1 `EXECUTE SECURE ADDIN` (`sub_60039540`) のロード仕様
`DEVELOPER MENU` の `EXECUTE SECURE ADDIN` は microSD 直下の `\crd0\EXUPDATE.bin` を読み込むローダ（`VA 0x60039540`）を呼び出します。静的解析と実機検証の結果、非対称暗号署名は無く、以下のフォーマットおよび i.MX 7ULP LTC ハードウェア AES-128-CBC（`0x4102A000`, `LTC_CTL=0x00F30001` = 標準 NIST バイト順）による復号・チェックサム検査のみで構成されていました。

```text
+0x00000000 ┌───────────────────────────────────────────────┐
            │ Block A (0x80B, 平文)                          │ +0x40: 機種ID ("DY890\0\0\0")
            │                                               │ +0x48: count (u16 > dev_idx)
            │                                               │ +0x4A/+0x4E: ヘッダ checksum
            │                                               │ +0x4C: 復号後本体 checksum (uxth)
+0x00000080 ├───────────────────────────────────────────────┤ ─┐
            │ Block B (0x80B)                               │  │ Open #3 (r2=3, AES-128-CBC)
            │   +0x00: "CASIO DY3xx ADDIN MODULE FOR        │  │ Key @0x60148f64 / IV @0x60148f54
            │           RELEASE ROM\0" (41B)                │  │ 16B 倍数必須
            │   +0x30: load / +0x34: size / +0x38: entry    │  │ 復号後 load(0x63700000) へ展開
+0x00000100 │ ARM32 コード本体 + 16B 整列パディング          │  │
            ├───────────────────────────────────────────────┤ ─┘
            │ パディング (0xFF) ※ 0x0013FFF0..F が Open#2 IV │
+0x00140000 ├───────────────────────────────────────────────┤
            │ 第2ヘッダ (0x200B, Open #2 r2=1 AES-128-CBC)  │ Key @0x60148f44, IV = file[0x13FFF0:0x140000]
            │   +0x10: 機種ID / +0x44: count                │
+0x00140200 ├───────────────────────────────────────────────┤
            │ パディング (最小ファイルサイズ 0x02800100)     │
+0x02800100 └───────────────────────────────────────────────┘
```

ローダは検証通過後、`0x600149a8` → `0x60014bf0(0x63700000, 0x03a00000, 1)` で `0x63700000..0x67100000` (58 MiB) を 1:1 RWX マップし、本体を展開・D-cache clean・割込禁止（`loc_cpu`）・LCD 電源 OFF（`0x60015d38`）を実行してから `blx entry(0, 0, 0)` へ遷移します。

> 公開リポジトリの `bootloader/pack_exupdate.py` にはファームウェア由来の鍵バイト列を含めず、`--firmware DATAOUT.BIN` で手元のダンプから VA `0x60148f34..0x60148f74` を自動抽出する設計にしています。

### 2.1.1 平文ローダ `TEST MENU -> OS UPDATE` (`UPDADN_Z.BIN`, 推奨)
追加解析の結果、`TEST MENU` 直下の **`OS UPDATE`**（`0x600527bc -> 0x6003905c -> 0x6003926c`）は `\crd0\UPDADN_Z.BIN`（`Z..A, 9..1` の降順探索）を **平文・AES なし・40 MiB パディングなし**（128 B のブロック B ヘッダ＋`boot.bin` の計約 7.3 KB）で読み込み、まったく同じ実行環境（`0x63700000` RWX・割込禁止・`blx 0x63700080`）へ遷移することが判明しました。`bootloader/pack_updadn.py`（`make -C bootloader updadn`）を使えば、ファームウェアダンプや鍵抽出を一切行わず Linux 6.12 を起動できます。

### 2.2 ベアメタル実機プローブ (`dumper.c`) による前提条件の確定
Linux ブート前に `dumper.c` を `0x63700080` から実行し、ランタイム状態を実測しました。

![実機レジスタ・メモリダンプ (dumper v1)](images/DUMP.jpg)
![GIC-400・RAM バンク境界検証 (dumper v3)](images/DUMP2.jpg)

| 項目 | 実測値 | Linux 起動における意味 |
|---|---|---|
| `MIDR` / `MPIDR` | `0x410FC075` / `0x80000F00` | シングルコア Cortex-A7 r0p5 |
| `CPSR` / `SCR` | `0x8000019F` (SYS) / `0x00000000` (`NS=0`) | **フル Secure モード**。起動直前に `cpsid if, #0x13` (SVC) へ切替 |
| `SCTLR` | `0x00C5187D` | MMU / D-Cache / I-Cache 有効 → 起動前に全レベル clean+invalidate & 無効化 |
| `CBAR` | `0x40020000` | **ARM GIC-400**（`GICD=0x40021000`, `GICC=0x40022000`, 160 IRQ） |
| `CNTFRQ` | **`0x00000000`（未設定）** | `CNTPCT` は 1 MHz（i.MX 7ULP `SYSCTR`）で動作中。ブートローダから `CNTFRQ = 1000000` の書込が必須 |
| `WDOG1` (`0x403D0000`) | `CS=0x00000520` (`EN=0`) | A7 ウォッチドッグ無効 |
| 物理 RAM (`MMDC`) | CS0 `0x60..0x67` OK / `0x68..` は折り返し / `0x80:` でハング | **実実装 RAM は CS0 単独 128 MiB (`0x60000000..0x67FFFFFF`) で確定** |

### 2.3 常設 Linux ブートローダ (`bootloader/boot.c`)
上記の前提をもとに、以下をベアメタルで完結させる常設ブートローダ `boot.c`（リンク基底 `0x63700080`）を実装しました。

1. `EXECUTE SECURE ADDIN` が消灯した LCD の電源・リセット・初期化表 (`0x6015f48c`)・最大輝度を復帰（Linux へ点灯状態のまま引き渡し）。
2. `PTD6` (`RGPIO2` bit6 HIGH) で microSD 電源を投入し、`PTD1/2/7..10` を ALT8、`PCC2_USDHC0` を有効化。
3. 割込・DMA なしのポーリング `uSDHC0` (`0x40370000`) ドライバで FAT32 ルートから `ZIMAGE` → `0x61000000`、`EXWORD.DTB` → `0x63000000` へロード。
4. Secure モードで `CNTFRQ = 1000000` を設定し、L1/L2 D-Cache clean+invalidate・I-Cache invalidate・MMU/Cache 無効化・SVC モード切替を行って `zImage(r0=0, r1=0xFFFFFFFF, r2=0x63000000)` へジャンプ。

---

## 3. メインライン Linux 6.12 の起動とカーネル側パッチ

![初回 Linux 6.12 起動時のカーネルパニック](images/KERNELPANIC.jpg)
![フレームバッファコンソール・Tux ロゴ表示での起動成功](images/SUCCESS.jpg)

### 3.1 カーネル側で必要だった 2 つの修正 (`kernel/make_kernel.sh`)
1. **`drivers/usb/phy/phy-mxs-usb.c` の initcall 順序バグ**:
   - Linux 6.12 で built-in (`CONFIG_USB_MXS_PHY=y`) にすると、`postcore_initcall(mxs_phy_module_init)` が `regulator_dummy_init()`（`subsys_initcall`）より先に実行され、`devm_regulator_get("phy-3p0")` 内で NULL ポインタ参照パニックを起こす。
   - `device_initcall(mxs_phy_module_init)` へ変更することで解消。
2. **`drivers/clk/imx/clk-pllv4.c` のロック失敗時リカバリ**:
   - `clk_pllv4_prepare()` がロックタイムアウトした場合に `PLL_EN` を戻さずに返ると CPUFreq 側のフォールバックが破綻するため、失敗時に元のレジスタ状態へ戻すパッチを適用。

### 3.2 Device Tree (`kernel/dts/imx7ulp-exword-dy890.dts`) の要点
- `memory@60000000`: `<0x60000000 0x08000000>`（128 MiB）
- `usdhc0`: `vmmc-supply = <&reg_vsd_3v3>`（`gpio_ptd 6 GPIO_ACTIVE_HIGH`, `regulator-boot-on`）、`broken-cd`、`no-1-8-v`、`assigned-clock-parents = <&scg1 IMX7ULP_CLK_APLL_PFD1>`
- `usdhc1`（内蔵 eMMC）: 意図的に無効化（純正 eMMC 保護）
- `usbotg1`: `dr_mode = "peripheral"`（`CONFIG_USB_G_SERIAL=y` で `/dev/ttyGS0` CDC-ACM シェル）
- 起動フロー: 最小 BusyBox initramfs が `/dev/mmcblk0p2` (ext4) の存在を確認し、`/sbin/init` があれば **Alpine Linux (`armv7`) へ自動 `switch_root`**、無ければ initramfs シェルへフォールバック。

---

## 4. カスタムドライバ群のハードウェア仕様と実装

### 4.1 ディスプレイ (`exword_lcdcon.c` / `exword_fb.c`)
純正ファームの静的解析では `eLCDIF` (`0x40250000`) への参照も散見されましたが、実機を駆動していたのは **FlexBus CS0 (`0xB0000000`) 接続の MIPI-DBI コマンドモード液晶（Himax HX8398 系, 864×480 RGB565）** でした。

| 信号 / ポート | レジスタ / ビット | 用途 |
|---|---|---|
| FlexBus データ/コマンド | `0xB0000000` | コマンド/引数は `writew`、RGB565 ピクセルは `writel`（2px/word） |
| D/C 切替 | `RGPIO1` (`0x400F0004/08`) bit16 | `0` = CMD, `1` = DATA |
| RESET | `RGPIO1` (`0x400F0004/08`) bit19 | LOW 10ms → HIGH 670ms |
| LCD 電源 | `RGPIO4` (`0x400F00C4/C8`) bit18 | 起動時 2ms 間隔 10 回トグル後 HIGH 維持 |
| TE (Tearing Effect) | `0x400F00D0` bit9 | フレーム同期入力 |
| バックライト | `cmd 0x51` + `0x400F00C4/C8` bit4 + `0x4100F044/48` bit11 | 6 段階輝度制御（Lv6: `0x51=0xC6`） |

パネル初期化表 `0x6015f48c` 末尾で **`MADCTL (0x36) = 0x60`**（横向き 864×480）が設定されるため、純正のような 90 度転置転送は不要で、`CASET(0..863)` / `PASET(0..479)` へリニアに RGB565 を書き込めます。Linux では起動直後用の `exword_lcdcon.c` から `fb_deferred_io` ベースの `exword_fb.c` (`/dev/fb0`) へ引き継ぎます。

### 4.2 物理キーボード (`exword_mukbd.c`)

![物理キーボードによるコンソール入力](images/KEYBOARD.jpg)

物理 48 キーは M4 ドメインの `RGPIO0` (`0x4100F000`) 9 行 × 8 列マトリクスに配線されています。Linux 稼働中に M4 側のキー割込が発火すると M4 ファームウェアが異常を検知してハードウェアリセットを引き起こすため、以下の方式を採用しました。

1. `probe()` 時に M4 自身の割込抑止手順（`0x1ffdb5d4`）と同じく `PCTLA` (`0x4103F000`) / `PCTLB` (`0x41040000`) の列ピン割込を無効化。
2. `IOMUXC0` (`0x4103D000`) + `RGPIO0` 経由で 9 本の行ピンを順次駆動し、8 本の列ピン（`PTB6`, `PTA3`, `PTA13`, `PTA14`, `PTA18`, `PTA19`, `PTA23`, `PTA31`）を 15ms 周期でポーリング走査（2 サンプルデバウンス）。
3. M4 ファーム `@0x1ffd0e14` から抽出した 9×8 キーコード表へマッピングし、全キー同時押し（`Shift` / `Ctrl` / `Fn` 数字・記号レイヤ）に対応。
4. **蓋開閉センサー（Hall, `PTB7`）**: M4 は `PCTLB_PCR7` を両エッジ割込 (`0x1ffd772a`, `IRQC=0xB`) に設定し、ISR `0x1ffd7782` が蓋の開閉ごとに A7 への MU 通知 (`0x1ffd7c04`) または M4 電源タスクへのイベント (`0x1ffd53ba(2, 8)`) を発行します。Linux 稼働中はこれが暴発リセットの原因になるため、`probe()` で
   - MU コマンド **`0x8002` (`arg=0`)** を送信（M4 ディスパッチャ `0x1ffd5510` グループ0/サブ2 → `0x1ffd7844(0)` が蓋監視フラグ `0x1ffea028` を 0 にし、ISR が通知もイベントも出さなくなる）、
   - `PCTLB_PCR7 = 0`（M4 自身の `0x1ffd77fc` と同一）＋ `PCTLB_ISFR` bit7 クリア、
   - 走査ごとに `PCR6`/`PCR7` の `IRQC` を監視し、M4 が再アーム（`0x1ffd7e00` 経由など）したら即座に再抑止、

   の三重で抑止した上で、A7 側で `PTB7` を 2 サンプルデバウンスして標準 **`SW_LID`**（`EV_SW`）を公開します。極性は M4 の `0x1ffd7718` と起動判定 `0x1ffe2612`（`PTB7 = 1` のときのみ復帰続行）から **`1` = 開 / `0` = 閉** と確定。蓋閉じで `exword_drm_set_lid_blank()` により LCD を `DISPOFF`/`SLPIN`、開きで自動復帰します。

### 4.3 Wi-Fi (`exword_winc1500.c`) と CPUFreq (`exword_cpufreq.c`) のクロック独立化

#### ATWINC1510-MR210PB の駆動
- **チップ**: `ATWINC1510-MR210PB`（`chip_id = 0x001003a0`, `rf_rev = 0x1`, 内蔵 FW `19.6.7`）
- **電源・制御**: `LPI2C3` (`0x41035000`) PMIC スレーブ `0x4B` reg `0x1B = 0xEA`、`PTF6` (`RGPIO1` bit6) / `PTA0` (`RGPIO0` bit0) で電源・リセット制御、`PTF0` (`RGPIO1` bit0) Active-Low IRQN。
- **モード**: 純正内蔵 FW の **Ethernet Bypass Mode** をそのまま利用し、内蔵 SPI フラッシュ（FW およびカシオ側 Wi-Fi 設定）には一切書き込まず標準 `net_device` (`wlan0`) を提供。CRC7 初期シード `0x7F` および起動マジック値は純正 `0x601c4dbc..0x601c4e40` に一致させています。

#### CPUFreq と LPSPI2 クロック独立化
- `exword_cpufreq.c` は `SCG1` / `SMC1` / `PMC1` を制御し、通常 RUN モード最大 **475.2 MHz**、DTB フラグ `casio,experimental-stock-hsrun` で純正 HSRUN **678.86 MHz**、`casio,experimental-hsrun-720mhz` で **720 MHz** 動作に対応します（ビルド時に `-e EXWORD_STOCK_HSRUN=720` で DTB へ付与）。
- 純正の `LPSPI2` (`0x40290000`, `PTF8/9/10` ALT3 + `PTF5` CS) は `PCC2_LPSPI2` (`0x403F00A4`) の親クロックが `nic1_bus_clk` (`PCS=5`) になっていたため、CPUFreq 切替時に SPI クロックが変動して Wi-Fi が不安定化していました。
- Linux ドライバでは `PCC2_LPSPI2` を固定 48 MHz の **`FIRC_BUS_CLK` (`PCS=3`, SCK = 8 MHz)** へ切り替え、`LPSPI_SR.MBF` 完了待ちと CS セットアップ/ホールドマージンを入れることで、CPUFreq から完全に独立させました。

### 4.4 電源監視・内蔵RTC・再起動・シャットダウン・省電力 (`exword_power.c` / `exword_drm.c`)
- **バッテリー ADC**: M4 ドメイン `LPADC1` (`0x410AD000`)、`PCC1_ADC1` (`0x410B20B4`) = `0x41000000` (SOSC 24 MHz)、入力ピン `PTB12` (`IOMUXC0 +0xB0 = 0`, CH13)。
- **サンプリング式（純正完全一致）**: `CFG=0x80000010`, `TCTRL0=0x01000000`, `CMDL1=0x0000200D`, `CMDH1=0x00020200` で 3 サンプル連続取得し、最小値を捨てて上位 2 サンプルの平均を `>> 2` することで 10-bit ADC 値（`0..1023`, `VREF = 3.300 V`）を得ます。
- **内蔵電池バックアップ RTC (`/dev/rtc0`)**:
  - i.MX 7ULP 内蔵 SNVS (`0x41070000`) は M4 ドメイン専用で A7 からゼロ読み出しとなる一方、実機の時計は **ROHM PMIC (I2C `0x4B`, reg `0x2D..0x35`)** の BCD RTC を M4 が管理していることを特定。
  - 共通 `mutex` 排他付きの MU チャネル 2 RPC (`exword_mu_rpc()`) 経由で **`0xB004`（読出・7バイト BCD）** / **`0xB003`（書込・6バイト BCD）** を呼び出し、標準 `/dev/rtc0`（`CONFIG_RTC_HCTOSYS=y`）として公開しています。
- **バックライト輝度＆画面スリープ (`exword_drm.c`)**:
  - 純正テーブル (`[(222,0), (133,1), (204,1), (155,2), (198,2)]`) に基づき、LED 電流レンジ GPIO 2 本（`PTF4` @ `0x400F00C4/C8`、`PTB11` @ `0x4100F044/48`）と MIPI-DBI `0x51` (`WRDISBV`) を純正フリッカー防止順序（レンジ低下時は GPIO 先行、上昇時は `0x51`→400µs→GPIO）で 0..255 制御。
  - `bl_power` および DRM CRTC `atomic_disable`/`atomic_enable`（`xset dpms` 連携）でバックライト消灯＋`0x28` (`DISPOFF`)＋`0x10` (`SLPIN`) へ移行し、復帰時は `0x11` (`SLPOUT`)→120ms→`0x29` (`DISPON`)→`shadow` 全画面再描画→輝度復元を行います。
- **低クロック省電力 (`exword_cpufreq.c`)**:
  - `exword_mu_rpc()` で RTC と MU 競合を排他しつつ、`exword_set_mode()` を `readl_poll_timeout_atomic` 化。`cpu-mode eco` では RUN モード内 `ondemand`（`327.7 ↔ 475.2 MHz @ 1.00V`、VCO 再ロック・PMIC 切替なし）でアイドル時 CPU 消費電力を大幅低減し、`cpu-mode turbo` で `720 MHz @ 1.125V` へ切り替え可能です。
- **ハードウェア再起動 (`register_restart_handler`)**:
  - 純正 A7 リセットスタブ（SRAM `0x20005910`）を解析し、通常はクロック停止されている `PCC0_WDOG0`（`0x410260A8 |= BIT(30)`）を解除した上で `WDOG0`（`0x41025000`: `TOVAL=0x100`, `CS=0x1A0`）＋ `MU_B_CR` (`0x40220064 |= BIT(3)`) ＋ `SIM_M4` (`0x410A3000 |= BIT(0)`) によるフルチップ・ウォームリセットを実装。
  - リセット前に共有 SRAM `0x20007810` へ `0xca00` を書けば通常の電子辞書へ、**`0xca07`（`/sys/class/power_supply/exword-battery/reboot_mode = test` / `reboot-test` コマンド）を書けば複数キー同時押し不要で直接 `TEST MENU` へ再起動**します。
- **ハードウェアシャットダウン (`pm_power_off`)**:
  - `exword_drm_panel_poweroff()` で LCD/バックライトを消灯し、`exword_kbd_prepare_poweroff()` で Linux キーボード走査停止＋Row 0 (`PTB2`) LOW 駆動＋M4 電源ボタン割込 (`PCTLB_PCR6 = 0x00080000`, `PTB6`) を復旧。
  - A7 を HSRUN→RUN (`FIRC` 48 MHz + PMIC `1.00V`) へ落とした後、MU コマンド **`0x8003` (`arg=1`)** を送信して A7 を **VLLS (`PMC1+0x14 |= BIT(28)`, `SMC1_PMCTRL = 4`, `WFI`)** へ移行。M4 (`0x1ffe2040`) が `MU_A_SR[6:5] == 3` を確認して A7 電源レールを完全遮断し、LLWU0 経由で電源ボタン押下によるクリーン復帰を実現しています。
- **判定・カーブ**:
  - 電池未装着: `adc10 < 286` (`0x11E`, 約 0.92V)
  - 純正しきい値 (`0x60163504`): アルカリ `598 / 640 / 726`、Ni-MH `598 / 655 / 703`（`battery_type` sysfs で切替可）
  - USB VBUS 検出: `RGPIO0 PTB19` (`0x4100F050` bit19: `1` = USB 給電中, `0` = 電池駆動)
- 標準の `/sys/class/power_supply/exword-battery` と `/sys/class/power_supply/exword-usb` として公開しています。

### 4.5 蓋センサーとサスペンド to RAM (`exword_mukbd.c` / `exword_power.c`, 実機未検証)

> ★ このセクションの機能はファーム解析とビルド（GUI/CUI 両構成）まで完了しています。実機での動作はまだ確認していません。

電源キー (`PTB6`) と蓋センサー (`PTB7`) は M4 ドメインのピンで、A7 の GIC からは割込を受けられません。純正では M4 がこれらを処理して A7 を MU で起こしますが、Linux 稼働中に M4 側でキー/蓋処理を走らせるとリセットに至るため、**A7 だけで完結する「STOP + 短周期ポーリング」方式**を採りました。

純正 A7 の低電力エントリ (`0x600b0ef4`, SRAM に再配置されて実行) は `PMC1+0x14 &= ~BIT(28)` → `SMC1_PMCTRL.STOPM = 2 (VLPS)` → `WFI` という構成で、M4 が MU 経由で A7 を起こす前提です。Linux 版は M4 に頼らないため、mainline `cpuidle-imx7ulp` と同じ **`STOPM = STOP` + `PSTOPO = PSTOP1`**（システム/バスクロック停止）を使い、`TPM5`（mainline のクロックイベント）の非同期クロックで起床します。

`echo mem > /sys/power/state` の流れ:

1. **全プロセス凍結**（カーネル標準 freezer。`exword-winc1500` ワーカーも `set_freezable()` 化）。
2. **cpufreq (`.suspend`)**: RUN 最低段へ下げて HSRUN を抜け（PMIC は RUN 電圧 **1.00 V**）、A7 コア mux を **`FIRC` 48 MHz** に退避。`policy->cur` は保持し、`.resume` で SPLL に戻して元の周波数（720 MHz 等）を復元。
3. **デバイス suspend**:
   - `exword_drm`: `pm_blanked` でバックライト 0 → `DISPOFF` → `SLPIN`
   - `exword_winc1500`: 純正 `0x601c94c4` と同じ `PTA0` LOW → 50ms → `PTF6` LOW → 50ms → PMIC `0x4B` reg `0x1B = 0xEE`（ON は `0xEA`）で Wi-Fi 完全電源断
   - `exword_audio`: 再生/録音停止、Codec・アンプ OFF、`SEMA42_0 GATE0` 解放（M4 が VLPS に入れる）
   - `exword_mukbd`: 走査停止、行 0 (`PTB2`) を LOW 駆動して電源キーを `PTB6` で読める状態に
   - `exword_touch` / `exword_power`（電池 ADC）: ポーリング停止
4. **`.enter()`** (`exword_power.c`, IRQ 禁止状態):
   - CUI 構成向けフォールバックとして `PTB11` バックライトを消灯
   - `tick_suspend()` で停止済みの `TPM5` チャネル0を借用し、`CNT + 50ms` のソフトウェアコンペアを設定（`IRQF_TIMER` なので GIC 上は有効のまま）
   - `SMC1_PMCTRL` を `STOP`/`PSTOP1` にして `WFI` → TPM5 で起床 → `PMCTRL` 復元 → TPM5 チャネル停止
   - `PTB6`（電源キー：一度離された状態を確認後、押下を 1 サンプル検出）または `PTB7`（閉→開を 2 サンプル連続＝100ms）を検出するまで繰り返し
5. **復帰**: `.wake` でウェイク要因（`power key` / `lid opened`）とポーリング回数を `dmesg` に記録。DRM が LCD を `SLPOUT`/`DISPON` で復帰、cpufreq が元の周波数へ戻し、Wi-Fi はワーカーが約 0.3 秒かけて再起動＋前回 SSID へ自動再接続します。

#### 実機での確認手順（未実施）

```sh
# 1. 蓋センサー
dmesg | grep exword-kbd            # "lid=open" 表示, MU 0x8002 の失敗警告が無いこと
evtest /dev/input/event0           # 蓋を閉じる/開くで SW_LID 1/0、閉じで LCD が消え開きで戻る、リセットしないこと

# 2. サスペンド（電源ボタン／蓋開きで復帰）
cat /sys/power/state               # "mem" が含まれること
echo mem > /sys/power/state        # LCD 消灯 → 電源ボタン or 蓋の閉→開で復帰
dmesg | grep -E "resumed from STOP|parked on FIRC|WINC1500"
cat /sys/devices/system/cpu/cpu0/cpufreq/scaling_cur_freq   # 元の周波数に戻っていること
cat /sys/class/net/wlan0/winc_status                         # ready=1 / 再接続
```

---

## 5. ALSA オーディオ (`exword_audio.c`) と M4 ディープスリープの罠

オーディオ系は M4 ファームウェア（`0x01141490`）の逆アセンブルから以下の構成を特定しました。

| ブロック | アドレス / 設定 | 詳細 |
|---|---|---|
| クロック | `SCG0_APLL` (`0x41027500`) → `PCC0_SAI0` (`0x410260DC`) | M4 ロック済み 24.576 MHz (`APLLCFG=0x19140000`, `PFD0=18`) ÷ 2 = **12.288 MHz MCLK** (`0x44000001`) |
| `SAI0` | `0x41037000` (`PTA1/5/6/7/10/12` ALT7) | Left-Justified 16-bit (`S16_LE`), 32-bit スロット, `TCR4=0x10011F11`, `TCR5=0x1F1F0F00`, 16/24/32/48 kHz, 1/2 ch |
| `eDMA0` / `DMAMUX0` | `0x41008000` / `0x41020000` | `DMAMUX0 CH0 = 0x8000002C` (src 44 = SAI0 TX), TCD0 循環バッファ (`SLAST = -buf_bytes`, `DREQ=0`) |
| Codec | `LPI2C3` (`0x41035000`), 7-bit addr **`0x1A`** | ページ切替 `0x1D` (Page 0/1/2), 奇数レジスタ空間, 16 段階音量テーブル (`0x1ffe3a20` / `0x1ffe3a50`) |
| 電源・ジャック | `PTD0` (Codec EN+100ms), `PTA8` (Amp EN), `PTB13` (HP 検出) | `PTB13 == 1` でイヤホン、`0` でスピーカー（500ms 監視で自動切替） |
| ★マイク録音 (`SAI0 RX`) | 非同期マスター, `RCR2=0x07000000\|DIV` (16k:`5` / 32k:`2` / 48k:`1`), `RCR4=0x00011F11`, `RCR5=0x1F1F0F00`, `RMR=1` | S16_LE **モノラル** 16 / 32 / 48 kHz（*実機未検証*） |
| ★録音 DMA | `DMAMUX0 CH1 = 0x8000002B` (src 43 = SAI0 RX), `eDMA0 TCD1` | `SADDR=RDR0 (0x410370A0)`, `SOFF=0`, `NBYTES=16`, `DOFF=2`, 循環 (`DLAST_SGA = -buf_bytes`) |

### マイク録音（`SNDRV_PCM_STREAM_CAPTURE`, 実機未検証）

純正 M4 のオーディオ状態機械 (`0x1ffe4174`) はモード `[0x1ffecd58+8]` が `1` のとき録音パス（`0x1ffe2806(1)` → `0x1ffe49b8` → `0x1ffe4d0c`）を通ります。ここから以下を抽出しました。

- **Codec 録音初期化 (mode 5, `0x1ffe2986`)**: 表 `0x1ffe386c`（16 語）→ 表 `0x1ffe3914`（55 語）→ 50ms → `0x210E` → 50ms → `0x0D06` → `0x1301`。各表はパッチ関数 `0x1ffe2c40` でサンプルレート（reg `0x01`, `0x59`, page1 `0x05`/`0x13`）、マイクゲイン（reg `0x73` ← 表 `0x1ffe3a80` = `00 3B 4E 56 5E 66 6E 76`、reg `0x5B` bit[7:5]）、フラグ（reg `0x69` bit1, reg `0xDB` bit0）を書き換えます。パラメータ構造体 `0x1ffecdac` の既定値（`0x1ffe4376`）はゲイン段 **3**・両フラグ **1**。
- **停止**: 純正モード 2 (`0x1ffe29ea`) と同じくジャック状態に応じた OFF 表 → `0x1300`。
- **`SAI0 RX` / `eDMA0 CH1`**: NXP SDK の `SAI_RxInit` / `SAI_TransferRxSetFormatEDMA` / `SAI_TransferReceiveEDMA` を **Unicorn で M4 コードごとエミュレート**して MMIO 書き込みを記録し、上表の値を確定（16/32/48 kHz の 3 レートで分周値を検証）。純正は 3 バッファの scatter/gather ですが、Linux では再生と同じ循環 TCD にしています。
- **排他**: 純正同様 `SAI0` は再生か録音のどちらか一方のみ（同時オープンは `-EBUSY`）。
- **ALSA**: `hw:0,0` のキャプチャ側、ミキサー **`Mic Capture Volume`**（0..7, 既定 3）は録音中もライブ反映。

```sh
arecord -D hw:0,0 -f S16_LE -c 1 -r 16000 -d 5 /tmp/mic.wav && aplay /tmp/mic.wav
amixer -c 0 cset name='Mic Capture Volume' 5
```

### 実機デバッグで踏んだ 2 つの致命的バグと切り分け

初期実装では `/dev/zero` 再生は完全無音であるにもかかわらず、サイン波を流すと激しい歪みノイズになる問題が発生しました。段階的な切り分けにより、**2 つの独立した原因**を特定しました。

#### 原因 1: `IOMUXC0` パッド制御ビットの残留（`PTA1` = プルダウン入力）
- M4 起動時（`0x1ffdf690`）および音声停止時（`0x1ffe4c3a`）に、`PTA1 (I2S0_MCLK)` は **`0x00010102`**（`IBE=1, PE=1, PS=0` = 入力バッファ有効＋プルダウン）、`PTA5/6/7` は **`0x00020100`**（`OBE=1`）に設定されていました。
- 一方、M4 音声開始処理（`0x1ffe49be`）はパッド制御ビットを全クリアして **`0x00000700`**（ALT7 のみ）を書き込んでいました。
- ドライバ側が MUX ビット `[11:8]` のみ RMW していたため `PTA1` に `0x00010702` が残留していたのを `0x00000700` 全書換に修正したところ、**CPU から `SAI0_TDR0` へ直接書き込むテストでは 16 kHz / 48 kHz とも完全にクリーンな音が出力される**ようになりました。

#### 原因 2: M4 `VLPS/STOP` ディープスリープによるクロック停止（`SEMA42_0 GATE0`）
CPU 直送は正常、さらに `eDMA0` の DDR→DDR コピー自己診断も 100% ビット一致したにもかかわらず、`eDMA0` → `SAI0_TDR0` 再生だけノイズが残りました。そこで 16 kHz mono 条件で経過時間ごとの実転送サンプル数を計測した結果が以下です。

| 方式 | 経過時間 | 実転送サンプル数 | 理論値 | 備考 |
|---|---|---|---|---|
| CPU 直送 (`udelay` ポーリング) | `199,411 us` | `3,200` | `3,200` (100%) | 誤差 0.3% で厳密に 16,000 Hz |
| `eDMA0` (`msleep` 待機中) | `288,762 us` | **`470`** | `4,620` (**10.2%**) | `TFR0` は `WFP - RFP = 9..10`、`FEF=0`（アンダーランなし） |

FIFO アンダーラン無しで実効レートだけが約 1/10 に落ちる現象を M4 ファーム側で追跡したところ、`IdleTask`（`0x1ffda066` → `0x1ffd54a4`）に以下の分岐を発見しました。

```asm
; M4 0x1ffd54a4: can_enter_deep_sleep()
ldr.w  r0, =0x4101b000   ; SEMA42_0 GATE0
ldrb   r1, [r0]          ; GATE0 == 0 なら 1 を返す
...
; M4 0x1ffda066:
bl     0x1ffd54a4
cmp    r0, #0
beq    normal_wait       ; GATE0 != 0 -> 通常 WAIT (SLEEPDEEP=0, M4クロック維持)
; GATE0 == 0 -> SMC0_PMCTRL = 2 (VLPS/STOP), SCB->SCR |= 4 (SLEEPDEEP), WFI!
```

- CPU テスト時は A7 が毎 µs M4 バスを叩いていたため M4 がスリープできず 100% 速度で動いていた一方、`eDMA0` 再生時は A7 がアイドルになった瞬間に M4 が **`VLPS/STOP` に突入して `APLL` / `SAI0` / `eDMA0` クロックを 90% の時間停止**させていました。
- 純正 A7 ファーム（`0x6017aed4`）と同様に、`exword_pcm_prepare()` で **`SEMA42_0 GATE0` (`0x4101B000`) に A7 ドメイン値 `2` を書き込んでロック**し、`exword_pcm_close()` で `0` を書き込んで解放するようにしたところ、再生中のみ M4 が通常 `WAIT` に留まり、ALSA 再生・`amixer` 音量・ヘッドホン自動切替・44.1 kHz MP3（`/etc/asound.conf` の `plug` 経由リサンプル + `mpg123`）まですべてクリアに動作しました。

---

## 6. 実験的 GUI・ROHM スタイラス・Vivante 3D GPU (`etnaviv`)

### 6.1 ROHM BU21029MUV タッチパネル (`exword_touch.c`)
M4 ファームの `TouchTask`（`0x1ffdbfd6`）および A7 側の 2 点キャリブレーション処理（`0x6001e9cc`）を解析した結果、スタイラス入力の構成が完全に判明しました。

- **コントローラ**: **ROHM BU21029MUV**（7-bit I2C アドレス `0x40`、8-bit `0x80`/`0x81`）
- **バス**: M4 ドメイン **`LPI2C1` (`0x41035000`)**（`PTA24=SCL`, `PTA25=SDA`, `PCC0_LPI2C1=0x410260d4`）
- **PENIRQ & M4 共存**: **`RGPIO0 PTB3`**（`0x4100f050` bit 3, Active-Low）。プローブ時に **`PCTLB_PCR3` (`0x4104000c`) を `0` へクリア**して M4 のタッチ割込を抑止することで、キーボード同様 M4 とのバス競合をゼロにしています。
- **工場キャリブレーション自動読込**: M4 TCML の `0x1ffea3f4` には実機ごとの `{x_min, y_min, x_scale, y_scale}`（実測 `153, 222, 1005, 1930` → 864×480 領域＋右端 108px アイコン帯）が保持されています。`exword_touch.c` は起動時にこの構造体を自動読込し、`px = ((raw - min) * 256) / scale` で無調整のまま画面座標へ一致させます。

### 6.2 内蔵 Vivante 3D/2D GPU の発見と `etnaviv` DRM 起動
i.MX 7ULP の `PCC3_GPU3D` (`0x40b30140`) / `PCC3_GPU2D` (`0x40b30144`) を一時カーネルモジュールから有効化して MMIO を直接プローブしたところ、DY890 に搭載された SoC は GPU ヒューズがすべて有効な **`MCIMX7U5` 系** であることが判明しました。

| コア | 物理アドレス | `CHIP_MODEL` | `CHIP_REV` | `PRODUCT_ID` | メインラインドライバ |
|---|---|---|---|---|---|
| **GPU3D** | `0x41800000` (IRQ 44) | `0x0600` (GC600 / GC7000NanoUltra) | `0x4653` | `0x00070005` | `CONFIG_DRM_ETNAVIV` + Mesa `etnaviv` |
| **GPU2D** | `0x41880000` (IRQ 52) | `0x0320` (GC320) | `0x5341` | `0x00003202` | `CONFIG_DRM_ETNAVIV` + `xf86-video-armada` (`etnadrm_gpu`) |

DTB に両ノード（親クロック `NIC1_DIV`）と 24 MiB CMA を追加しただけで `/dev/dri/renderD128` が認識され、Mesa 26.3 (`mesa-dri-gallium`) にて **OpenGL 2.0 / OpenGL ES 2.0 ハードウェアアクセラレーション**がそのまま稼働しました。さらに **`xf86-video-armada` (`etnadrm_gpu`)** に以下の実機向けパッチを適用してビルドするスクリプト ([build_armada_gc320.sh](../config/x11/build_armada_gc320.sh)) により、**GC320 (2D / `A8` フォント / ハードウェア XVideo `Xv`)** と **GC600 (3D OpenGL 2.1 via DRI3)** の**デュアル GPU 同時稼働**も実現しています：
- `armada_module.c`: KMS 認識リストへ `panel-mipi-dbi` 追加 + musl 即時 `dlopen` 向け weak スタブ追加
- `armada_drm.c`: `DamageRegister` + `BlockHandler` で `drmModeDirtyFB()` 差分矩形転送を追加（FlexBus コマンドモード LCD 連携）
- `etnadrm.c`: Linux 6.12 で廃止された `drm_driver.date`（空文字→`0`）を `ETNAVIV_DATE_PENGUTRONIX4` へフォールバック
- `etnaviv_dri3.c` / `etnaviv.c`: DRI3 で `/dev/dri/renderD128` を直接開く修正＋インポート済み dmabuf への `ST_DMABUF` 付与＋`BlockHandler` 時の同期コミット
- 実測: Xorg RSS が Glamor 時（約 35〜45 MiB）から **6〜20 MiB** へ軽量化し、`mpv --vo=xv`（GC320 ハードウェア YUV→RGB565 スケーリング）が **24 fps ドロップ 0**、`glxgears`（GC600 DRI3）が **28.5 FPS** で同時動作します。

### 6.3 FlexBus DRM/KMS (`exword_drm.c`) と Xorg `Glamor` の最適化
X11 (`i3wm`) から Vivante GC600 を直接使うため、従来の `exword_fb.c` を発展させた DRM/KMS ドライバ [exword_drm.c](../kernel/drivers/exword_drm.c) を実装しました。

- **Mesa `kmsro` 自動連携**: DRM ドライバ名を上流互換の **`panel-mipi-dbi`** とすることで、Mesa 側を一切改造せずに `/dev/dri/card0`（FlexBus 表示）と `/dev/dri/renderD128`（Vivante GPU）が PRIME 経由で自動結合されます（`/dev/fb0` コンソール＋Tux ロゴも `drm_fbdev_dma_setup(drm, 16)` で維持）。
- **64×64 ARGB8888 カーソルプレーン & バースト転送**: `DRM_PLANE_TYPE_CURSOR` を独立プレーンとしてカーネル側で合成し、プライマリ面は L1 キャッシュ `rowbuf` への `memcpy()` バースト読み出し（非キャッシュ Write-Combining CMA メモリの 1-word 読み律速を解消）＋ X/Y 差分矩形 `writesl()` 転送を実装しました。
- **遭遇した主なデバッグ事例**:
  1. **ARMv7 `atomic64_t` アライメントパニック**: `framebuffer_alloc()` が確保する `info->par` は 4 バイト境界のため、64-bit アトミック命令（`ldrexd`/`strexd`）が最初の 1 フレーム目で Alignment Fault を発生。32-bit `atomic_t` へ修正。
  2. **`Glamor` の GLES 2.0 フォールバックと `i3bar` 文字欠け**: Vivante GC600 は標準で OpenGL 2.0 通知のため `Glamor` が GLES 2.0 へ落ちて `depth 8` FBO 未対応となり Pango/Cairo の `A8` 文字が消失。`~/.xserverrc` で `MESA_GL_VERSION_OVERRIDE=2.1` を指定し、`i3bar` を X11 コアのビットマップフォントに変更して解決。
  3. **タイル→リニア Resolve 遅延による残像**: `ETNA_MESA_DEBUG=no_ts,flush_all` で残像は消えるが描画ごとに同期フラッシュして 9 FPS へ低下。代わりに **`ETNA_MESA_DEBUG=no_ts,linear_pe`**（Pixel Engine 直接リニア出力＋Tile Status 無効化）としたところ、**残像ゼロ・スタイラス追従最大 100 FPS** を両立できました。
  4. **ネイティブ RGB565 (`DefaultDepth 16`)＋ゼロコピー最適化**: プロファイリングの結果、FlexBus 生帯域は Casio 純正 `FB_CSCR0=0x004c07c0`（`WS=1, BSTW=0`, 23.2 MB/s = 全画面 35.7 ms）が HX8398 パネルの電気的上限である一方、Depth 24 (`XRGB8888`) では WC 読込 7.7 ms＋RGB565 変換 5.5 ms＋`stage` コピー 1.0 ms の計 ~14.2 ms を CPU が消費していた。Xorg を **`DefaultDepth 16` (RGB565 ネイティブ)** に切り替え、`exword_drm.c` にカーソル非重複時のゼロコピー転送を導入した結果、**`glxgears` が 25 FPS → 42〜43 FPS (+70%)**、`mpv --vo=gpu`（480×270 @ 24 fps）が **ドロップ 1/72（実測 23.7 FPS）** まで高速化しました。

---

## 7. ビルド・再現方法の要点

詳細はリポジトリの `README.md` にまとめています。

1. **ブートローダ生成（手元の `DATAOUT.BIN` から鍵を自動抽出）**:
   ```sh
   cd bootloader
   make boot.bin
   make exupdate FIRMWARE=../DATAOUT.BIN OUT=../EXUPDATE.bin
   ```
2. **Linux 6.12 + 720 MHz 自動起動 DTB のビルド（Docker）**:
   ```sh
   docker build -t exword-arm-builder -f kernel/Dockerfile.builder kernel
   docker volume create exword_linux_src
   docker run --rm -v exword_linux_src:/build exword-arm-builder bash -c \
     "curl -fsSL https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-6.12.tar.xz | tar -xJ -C /build"
   docker run --rm -e EXWORD_STOCK_HSRUN=720 -e EXWORD_BOOT_FREQ=720 \
     -v exword_linux_src:/build -v "$PWD/kernel:/src_in:ro" -v "$PWD/linux_out:/out" \
     exword-arm-builder bash /src_in/make_kernel.sh
   ```
3. **microSD 配置**:
   - p1 (FAT32): `EXUPDATE.bin`, `linux_out/ZIMAGE`, `linux_out/EXWORD.DTB`
   - p2 (ext4, 任意): `sudo bash kernel/setup_alpine_sd.sh /dev/sdX2` で永続 Alpine Linux を展開

---

## リポジトリ・免責事項

- **GitHub**: https://github.com/RPbeee/ExHacked-Word
- 本記事およびリポジトリにはカシオ純正ファームウェア・辞書データ・暗号鍵は一切含まれていません。検証はすべて所有する実機上で行っています。
