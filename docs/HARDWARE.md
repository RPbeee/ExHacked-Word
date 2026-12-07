# EX-word DY890 (i.MX 7ULP) 実機ハードウェアダンプ解析 (`DUMP.jpg`)

取得日: 2026-12-05 (`dumper.c` を `EXUPDATE.bin` 経由で `0x63700080` から実行)

## 1. CPU / 特権・ブート条件（Linux ブートに理想的な状態）

| レジスタ | 実測値 | 意味 |
|---|---|---|
| `MIDR` | `0x410FC075` | **ARM Cortex-A7 r0p5** |
| `MPIDR` | `0x80000F00` | シングルコア A7 |
| `PFR1` | `0x00011011` | Security / Virtualization / Generic Timer すべて有効 |
| `CPSR` | `0x8000019F` | **SYS モード (`0x1F`)**, `A=1, I=1, F=0` → Linux 起動時は `cpsid if, #0x13` (SVC) に切替 |
| `SCR` | `0x00000000` | **フル Secure モード (`NS=0`)** — 全 CP15・GIC・タイマ制御が可能 |
| `SCTLR` | `0x00C5187D` | MMU=1, D-Cache=1, I-Cache=1, Z=1, V=0 (Linux 起動前に D-Cache clean & MMU/C/I=0) |
| `TTBR0` | `0x62200019` | L1 ページテーブル基底 `0x62200000` |
| `VBAR` | `0x60000000` | ファーム先頭ベクタ |

## 2. ARM Generic Timer（★要注意点あり）

| 項目 | 実測値 | 備考 |
|---|---|---|
| `CNTFRQ` | **`0x00000000`** | **ファームが未設定**。Linux 起動前にブートローダから `CNTFRQ` を書く（＋DTB 指定）必要あり |
| `CNTPCT` (`T0`) | `0x0097F810` | カウンタ自体は稼働中 |
| `D100MS` (`rom_delay(100)` 間の増分) | `0x0000271F` (`10,015`) | `rom_delay` の単位が 100µs（`100` = 10ms）とすると **1.00 MHz**（i.MX 7ULP 標準 `SYSCTR = 1 MHz` と一致。念のため `SYSCTR` レジスタ実値も確認推奨） |

## 3. 物理メモリ構成（MMDC & RAM プローブ結果）

| レジスタ | DCD値 (`dataout.img`) | 実機値 (`DUMP.jpg`) | 解釈 |
|---|---|---|---|
| `MMDC_MDCTL` (`0x40AB0000`) | `0xC2010000` | `0xC2010000` | **`SDE_0=1, SDE_1=1`**（CS0・CS1 両方有効）, 32-bit, ROW=13, COL=9 |
| `MMDC_MDMISC` (`0x40AB0018`) | `0x00211708` | `0xC0211708` | LPDDR2/3 設定 |
| `MMDC_MDASP` (`0x40AB0040`) | `0x00000033` | **`0x0000003F`** | **CS0 終了境界 = `(0x3F+1)*32MiB = 0x80000000`**（CS0 窓が 512 MiB 分に広がっている） |
| `MMDC_MDPDC` (`0x40AB0004`) | `0x00020064` | `0x00020052` | パワーダウン設定 |
| `MMDC_MAPSR` (`0x40AB0404`) | `0x00010106` | `0x00000176` | 自動パワーセーブ状態 |

### プローブ結果 (`0x60..0x77`, 16 MiB 刻み)
- **`0x60..0x67`**: 全 8 スロット `OK` → **CS0 = 128 MiB (`0x60000000..0x67FFFFFF`, 1 Gbit) 実在確定**。
- **`0x68` = `=0` / `0x70` = `=0`**: ちょうど **128 MiB 周期で `0x60000000` に折り返し**（`0x69..0x6F` が `OK` 表示なのは参照先が `0x60` のみだったためで、`0x61..0x67` のエイリアス）。
- **増設 1 Gbit (+128 MiB) の所在（次確認ポイント）**:
  - `MDCTL` で `SDE_1=1`（CS1 有効）かつ `MDASP=0x3F` のため、**CS1（2枚目の 128 MiB）は `0x80000000..0x87FFFFFF` にマップされている可能性が非常に高い**（実際、ファーム MMU 表 `[12..23]` にも `pa=0x80000000..` が並んでいる）。
  - 次回 `0x80..0x8F` をプローブすれば、**合計 256 MiB (`0x60000000` 128 MiB + `0x80000000` 128 MiB)** が実在するか確定できる（Linux DTB では不連続2バンクの `memory` ノードとしてそのまま両方使える）。

## 4. クロック・割込・ウォッチドッグ・有効ペリフェラル

- **GIC-400 (`CBAR = 0x40020000` 実機確定!)**: i.MX 7ULP の A7 `PERIPHBASE` は **`0x40020000`**（**`GICD = 0x40021000`**, **`GICC = 0x40022000`**。メインライン Linux `imx7ulp.dtsi` の `interrupt-controller@40021000` と完全一致）。`0xF0001000/2000` は Data Abort（`0xF0000000` 域は別用途）。
- **WDOG1 (`0x403D0000`)**: `CS = 0x00000520`, `CNT = 0`, `TOVAL = 0xFFFF` → **A7 ウォッチドッグは無効 (`EN=0`)**。
- **SCG1 (`0x403E0000`)**: `CSR = 0x060000F0` (SPLL 駆動), `DDR = 0x00000001`, `NIC = 0x10110550`, `APLL = 0x01000001/0x00160002`, `SPLL = 0x03000001/0x00160002`。
- **有効 PCC2 (`0x403F`)**: `0x020`, `0x03C`, `0x040`, `0x084`, `0x088`, `0x090`, `0x094`, `0x098`, `0x09C`, `0x0E0`, `0x0E8`, `0x0F8`, `0x0FC`, `0x100`
- **有効 PCC3 (`0x40B3`)**: `0x040`, `0x084`, `0x088`, `0x0AC`, `0x0B0`, `0x0B4`, `0x0B8`, `0x0BC`, `0x0C0`, `0x0C4`, `0x0CC`, `0x0D4`
- **M4 共有 OCRAM (`0x2F029204`)**: `00000000 0000000A 00000000 00000000 / 00000101 00000101 FEFF7F00 00000000`
- **デバイス情報**: `DEV_PTR = 0x6232EBF8`, `IDX = 0x0004`

---

## 5. ファーム (`dataout.img`) 静的解析で確定した Linux DTB 用ハードウェアマップ

### ストレージ ①: SD カードスロット (`uSDHC0 @ 0x40370000`)
- **クロック**: `PCC2 + 0xDC` (`0x403F00DC`)
- **4-bit バスピン (`IOMUXC1`, すべて ALT8, `0x60035c8c` で設定)**:
  - `PTD1` (`0x40AC0084`): `USDHC0_CMD`
  - `PTD2` (`0x40AC0088`): `USDHC0_CLK`
  - `PTD7` (`0x40AC009C`): `USDHC0_D0`
  - `PTD8` (`0x40AC00A0`): `USDHC0_D1`
  - `PTD9` (`0x40AC00A4`): `USDHC0_D2`
  - `PTD10` (`0x40AC00A8`): `USDHC0_D3`
- **電源制御 (`vmmc-supply` 固定レギュレータ, 必須!)**:
  - **`PTD6`** (`0x400F0044` PSOR bit6 = ON / `0x400F0048` PCOR bit6 = OFF, **GPIO_ACTIVE_HIGH**, `0x60035da4` / `0x60035e14`)
- **カード検出 (`cd-gpios`)**:
  - **`PTB14`** (`0x4100F050` PDIR bit14 反転, **GPIO_ACTIVE_LOW**, `0x60035f64`)

### ストレージ ②: 内蔵 eMMC (`uSDHC1 @ 0x40380000`)
- **クロック**: `PCC2 + 0xE0` (`0x403F00E0`, `DUMP.jpg` でも `0xC5` 有効確認済)
- **8-bit バスピン (`IOMUXC1`, `0x600ae2f0..0x600ae4c8`)**: `PTE0..PTE11` (`0x40AC0100..0x40AC012C`)

### USB OTG (`USB0 @ 0x40330000` / `USBPHY @ 0x40350000`)
- **標準 ChipIdea USB OTG (`fsl,imx7ulp-usb` / `ci_hdrc_imx`)** をファーム自身が直接駆動（`0x40330140` USBCMD / `0x40330184` PORTSC1 / `0x403301A4` OTGSC / `0x403301A8` USBMODE）。
- クロック: `PCC2 + 0xCC` (USB0), `PCC2 + 0xD4` (USB PHY)。
- Linux 起動後は **USB Gadget（CDC-ACM シリアルコンソール / RNDIS・ECM イーサネット SSH）** がメインラインドライバそのまま使える最有力候補。

### A7 ↔ M4 連携 (`MU_B @ 0x40220000` / `MU_A @ 0x41022000`)
- A7 側 Messaging Unit は **`MU_B (0x40220000)`**（クロック `PCC3 + 0xB8 = 0xE0`、ドライバ `0x6017bc80..0x6017c300`）。
- `0x600b0000..0x600c6000`（Thumb-2）に M4 側コード（`MU_A = 0x41022000`, `IOMUXC0 = 0x4103D000` を操作）が存在。
- 共有 OCRAM `0x2F029204` に電源・バッテリー・SD 状態、SEMA42 で排他制御。`dumper.c` 実行中に割込停止 (`wfi`) しても M4 が強制電源断しないことは実機で確認済。

### PCC2 / PCC3 クロック対応（Linux `imx7ulp-clock.h` 照合）
- **PCC2 (`0x403F0000`)**: `0x020`=DMA1, `0x03C`=RGPIO2P, `0x040`=FlexBus, `0x084`=TPM4/CAAM, `0x094/98`=LPSPI2/3, `0x09C`=LPI2C4, `0x0A4`=LPUART4, `0x0B4`=LPUART5, `0x0CC`=USB0, `0x0D4`=USB_PHY, `0x0DC`=uSDHC0(SD), `0x0E0`=uSDHC1(eMMC)
- **PCC3 (`0x40B30000`)**: `0x084/88`=LPUART6/7 or TPM6/7, `0x0AC`=MMDC, `0x0B0`=IOMUXC1, `0x0B4`=IOMUXC_DDR, `0x0B8`=MU_B

---

## 6. Dumper v3 実測結果 (`DUMP2.jpg`)

| 項目 | 実測値 | 結論 |
|---|---|---|
| `CBAR` | `0x40020000` | A7 `PERIPHBASE` 確定 |
| `GICD` (`0x40021000`) | `CTLR=00000001`, `TYPER=0000FC04`, `IIDR=0100143B` | **ARM GIC-400** (160 IRQ, SecurityExt=1) 完全確認 |
| `GICC` (`0x40022000`) | `CTLR=00000003`, `PMR=000000F8`, `IIDR=0102143B` | CPU Interface r0p1 確認 |
| `uSDHC1` (`0x40380000`, eMMC) | `PRES=FF888088`, `PROT=08800024`, `CAP=07F3B407` | **8-bit eMMC** 稼働中を確認 |
| `uSDHC0` / `LPUART4-7` / `USB0` | `ABT` | アイドル時は PCC2/PCC3 クロックゲート OFF（Linux 側 clk ドライバで有効化） |
| `DLY_200` (`0x20002090`) | `E3A01064 E0000091 EAFFFFF1` | `mov r1, #100; mul r0, r1, r0; b 0x20002060` (ビジーウェイト) |
| **物理 RAM (`0x60..0x6F`)** | `60..67: OK` / `68..6F: 60..67` | **CS0 = 厳密に 128 MiB (`0x60000000..0x67FFFFFF`, 1 Gbit) 実在確定** |
| **物理 RAM (`0x80:`)** | `80:` で AXI バスハング | CS1 は未実装または DCD で MRW/ZQ 未初期化（`MDASP=0x3F` かつ DCD が CS0 のみ初期化のため）。Linux DTB は **`reg = <0x60000000 0x08000000>` (128 MiB)** で確定！ |

---

## 7. Linux 6.12 実機検証済みペリフェラル総覧（A7 / M4 全域）

> アドレス対応（`dataout.img`）:
> - **A7 ファーム (ARM32/Thumb-2)**: `file_off = VA - 0x60000000 + 0x01090200`
> - **M4 ファーム (Thumb-2)**: `file_off = VA - 0x1ffd0000 + 0x01141490`

### 7.1 物理キーボード（9×8 直接 GPIO マトリクス）
- **ハードウェア**: M4 ドメイン `RGPIO0` (`0x4100F000`: PTA `+0x00`, PTB `+0x40`)、`IOMUXC0` (`0x4103D000`)、`PCTLA` (`0x4103F000`)、`PCTLB` (`0x41040000`)。
- **M4 共存の重要仕様**: M4 側でキー割込が発火すると Linux 稼働中の A7 をハング/リセットさせるため、ドライバ初期化時に `PCTLA` / `PCTLB` の列ピン割込を無効化（M4 `0x1ffdb5d4` と同一）してから A7 側で 15ms 周期ポーリング走査する。
- **列ピン (8本, 入力, `0x1ffd0d48` [0..7])**: `PTB6` (電源キー専用), `PTA3`, `PTA13`, `PTA14`, `PTA18`, `PTA19`, `PTA23`, `PTA31`
- **行ピン (9本, 出力, `0x1ffd0d48` [8..16])**: 48 キー配置表は M4 `@0x1ffd0e14` から抽出済み（[exword_mukbd.c](../kernel/drivers/exword_mukbd.c)）。
- **蓋開閉センサー (Hall)**: **`PTB7`** (`RGPIO0 0x4100F050` bit7: `1` = 開, `0` = 閉; M4 `0x1ffd7718` / 起動判定 `0x1ffe2612`)。
  - M4 側: `PCTLB_PCR7` (`0x4104001C`) を `0x000B0000`（両エッジ, `0x1ffd772a`）/ `0x000A0000`（立下り, `0x1ffd775c`）で使用、ISR `0x1ffd7782` は状態を共有 OCRAM `0x2F029204+0x80`（開 = `0xFFFFFFFF`）へ記録し、蓋監視フラグ `0x1ffea028` が立っていれば A7 へ MU 通知 / 電源タスクへイベント。
  - 蓋監視の ON/OFF は MU コマンド **`0x8002`**（`arg≠0` で有効, `arg=0` で無効; ディスパッチャ `0x1ffd5510` → `0x1ffd7844`）。Linux は起動時に `arg=0` ＋ `PCR7=0` で抑止（*実機未検証*）。

### 7.2 Wi-Fi (`ATWINC1510-MR210PB` / `LPSPI2`)
- **モジュール**: Microchip/Atmel `ATWINC1510-MR210PB`（`ATWINC1500B`, `chip_id=0x001003a0`, `rf_rev=0x1`, 内蔵 FW `19.6.7`, **Ethernet Bypass Mode** 対応）。
- **電源レール**: `LPI2C3` (`0x41035000`, `PCC0+0xD4`) スレーブ `0x4B` (PMIC) レジスタ `0x1B = 0xEA`。
- **制御 GPIO**:
  - `PTF6` (`RGPIO1 0x400F00C4/C8` bit6): CHIP_EN / 電源制御 1
  - `PTA0` (`RGPIO0 0x4100F004/08` bit0): RESETN / 電源制御 2
  - `PTF0` (`RGPIO1 0x400F00D0` bit0): IRQN (Active-Low)
- **純正電源 OFF 手順 (`0x601c94c4` / `0x601d31bc`)**: `PTA0` LOW（PDIR 確認）→ 50ms → `PTF6` LOW → 50ms → 共有 OCRAM `0x2F029204+0x98 = 0` → PMIC `0x4B` reg **`0x1B = 0xEE`** → 50ms。電源 ON (`0x601c92e8`) は `0x1B = 0xEA` → 50ms → `PTF6` HIGH → 100ms → `PTA0` HIGH → 10ms。
- **SPI バス (`LPSPI2 @ 0x40290000`)**:
  - ピン (`IOMUXC1`): `PTF8`=SIN (ALT3), `PTF9`=SOUT (ALT3), `PTF10`=SCK (ALT3), `PTF5`=CS (GPIO)
  - **独立クロック (`PCC2_LPSPI2 @ 0x403F00A4`)**: 純正の `nic1_bus_clk` (`PCS=5`) だと A7 CPUfreq 変更時に SPI クロックが変動するため、Linux ドライバでは **`FIRC_BUS_CLK` (`PCS=3`, 48 MHz 固定, SCK=8 MHz)** を選択し CPUfreq から完全独立化済み。

### 7.3 バッテリー & USB 電源監視 (`LPADC1` + `PTB19`)
- **バッテリー ADC**: `LPADC1 @ 0x410AD000`、`PCC1_ADC1 @ 0x410B20B4 = 0x41000000` (SOSC 24 MHz)。
  - 入力ピン: **`PTB12`** (`IOMUXC0 +0xB0 = 0`, CH13)。
  - 計測方式（純正 M4 完全一致）: `CFG=0x80000010`, `TCTRL0=0x01000000`, `CMDL1=0x0000200D`, `CMDH1=0x00020200`（3 サンプル連続取得 → 最小値を除外し上位 2 個の平均を `>> 2` → 10-bit 値 `0..1023`, `VREF = 3.300 V`）。
  - 単3電池×2本（USB からの充電機能は非搭載）。電池抜き判定: `adc10 < 286` (`0x11E`, 約 0.92V)。
  - 純正しきい値 (`0x60163504`): アルカリ `598 / 640 / 726`、Ni-MH `598 / 655 / 703`。
- **USB VBUS 検出**: **`PTB19`** (`RGPIO0 0x4100F050` bit19: `1` = USB 給電中, `0` = 電池駆動)。

### 7.4 オーディオ (`SAI0` + `eDMA0` + `LPI2C3` Codec `0x1A`)
- **コーデック制御**: `LPI2C3 @ 0x41035000` (`PCC0+0xD4`)、7-bit アドレス **`0x1A`**（8-bit 書込 `0x34`）。ページ切替レジスタ `0x1D` (Page 0/1/2)、全レジスタ奇数アドレス。
- **オーディオ電源・ジャック検出 GPIO**:
  - `PTD0` (`RGPIO1 0x400F0044/48` bit0): コーデック電源 / リセット解除（HIGH 後 100ms 待機）
  - `PTA8` (`RGPIO0 0x4100F004/08` bit8): スピーカーアンプ / レール有効化 (`0x1ffd9e3e`)
  - `PTB13` (`RGPIO0 0x4100F050` bit13): イヤホンジャック検出（`1` = イヤホン挿入, `0` = スピーカー）
- **クロック & SAI0 (`0x41037000`)**:
  - `SCG0_APLL @ 0x41027500`: M4 起動時に 491.52 MHz / 20 = 24.576 MHz (`APLLCFG=0x19140000`, `APLLPFD=0x80808052`, `PFD0=18`) でロック済み。
  - `PCC0_SAI0 @ 0x410260DC = 0x44000001`: `APLL_PFD0 / 2` = **12.288 MHz MCLK**。
  - **IOMUXC0 ピン設定（★要注意）**: M4 起動/停止時は `PTA1=0x00010102` (IBE+PD), `PTA5/6/7=0x00020100` (OBE) にされているため、音声開始時はパッド制御ビットを全クリアして **`0x00000700` (ALT7)** を書き込む必要がある（`PTA1` MCLK, `PTA5` TX_BCLK, `PTA6` TX_FS, `PTA7` TXD0, `PTA10`, `PTA12` + Select-Input `0x1BC=1, 0x1C0=1, 0x1C4=1, 0x1B8=1, 0x1DC=2`）。
  - フォーマット: **Left-Justified 16-bit (`S16_LE`)**, 32-bit スロット (`TCR4=0x10011F11`, `TCR5=0x1F1F0F00`), Master BCLK/FS (`TCR2=0x07000000 | div`)。対応レート: 16 / 24 / 32 / 48 kHz、1ch / 2ch。
- **ハードウェア DMA (`eDMA0 @ 0x41008000` + `DMAMUX0 @ 0x41020000`)**:
  - `DMAMUX0 CH0 = 0x8000002C`（ソース 44 = `SAI0 TX`）、`TCD0 @ 0x41009000` でリングバッファ自動循環 (`SLAST = -buf_bytes`, `DREQ=0`)。
- **マイク録音（純正 M4 録音モード, *実機未検証*）**:
  - Codec: mode 5 表 `0x1ffe386c` (16) + `0x1ffe3914` (55)、パッチ `0x1ffe2c40`、末尾 `0x210E` / `0x0D06` / `0x1301`。マイクゲイン表 `0x1ffe3a80` (`00 3B 4E 56 5E 66 6E 76`, 既定 index 3)。
  - `SAI0 RX` (非同期マスター): `RCR1=8`, `RCR2=0x07000000|DIV`（16k:`5` / 32k:`2` / 48k:`1`）, `RCR3=0x00010000`, `RCR4=0x00011F11`, `RCR5=0x1F1F0F00`, `RMR=1`（モノラル）, `RCSR=0x02000001`→`0x82000001`。
  - `DMAMUX0 CH1 = 0x8000002B`（ソース 43 = `SAI0 RX`）, `eDMA0 TCD1 @ 0x41009020`: `SADDR=0x410370A0 (RDR0)`, `SOFF=0`, `ATTR=0x0101`, `NBYTES=16`, `DOFF=2`。
- **M4 ディープスリープ抑止 (`SEMA42_0 GATE0 @ 0x4101B000`) ★最重要発見**:
  - M4 `IdleTask` (`0x1ffda066` → `0x1ffd54a4`) は `SEMA42_0 GATE0` が `0`（未ロック）だと M4 ドメインを **`VLPS/STOP` ディープスリープ**（`SMC0_PMCTRL=2`, `SLEEPDEEP=1`）に入れ、`APLL` / `SAI0` / `eDMA0` クロックを約 90% の時間停止させる。
  - 音声再生中は A7 ドメイン値 **`2`** を `0x4101B000` に書き込んでロック（純正 A7 `0x6017aed4` と同一）することで M4 を通常 `WAIT` に留め、終了時に `0` で解放して省電力へ戻す。

### 7.5 CPU 周波数スケーリング (`SCG1` / `SMC1` / `PMC1`)
- 標準 RUN モード最大 **475.2 MHz**（`SPLL` 経由）、純正 HSRUN モード **678.86 MHz**、実験的 HSRUN モード **720 MHz** に対応（[exword_cpufreq.c](../kernel/drivers/exword_cpufreq.c)）。

### 7.6 サスペンド to RAM（`SMC1` / `TPM5`, *実機未検証*）
- **純正 A7 低電力エントリ (`0x600b0ef4`, SRAM 再配置実行)**: `PMC1+0x14 &= ~BIT(28)` → `SMC1_PMCTRL (0x40410010)`: `STOPM[2:0] = 2 (VLPS)`, bit[9:8] クリア → 条件付きで `MU_B_TR3 = 0x40CA55AA` → `DSB; WFI`。復帰は M4 からの MU 割込が前提。
- **`SMC1_PMCTRL` ビット配置**（mainline `pm-imx7ulp.c` と照合）: `STOPM[2:0]`, `RUNM[9:8]`（CCF の `arm` mux = HSRUN 切替）, `PSTOPO[17:16]`（`1` = PSTOP1: システム/バスクロック停止, `3` = PSTOP3）。
- **Linux の方式**: `STOPM = STOP` + `PSTOPO = PSTOP1` で `WFI`。起床源は `TPM5 @ 0x40260000`（`fsl,imx7ulp-tpm`, GIC SPI 22, `per` クロック ÷ `SC` プリスケーラ）のチャネル0 ソフトウェアコンペア 50ms。起床ごとに `PTB6`（電源キー, 行 `PTB2` LOW 駆動時に押下で LOW）と `PTB7`（蓋）を読み、該当しなければ再度 STOP へ。
