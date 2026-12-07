# ドライバ設計・解析メモ (ExHacked-Word / DY890)

## 0. Linux 6.12 カスタムドライバ一覧（実機検証済み）

現在 [kernel/drivers/](../kernel/drivers/) に実装されたドライバ群です。★印の機能（蓋センサー・マイク録音・サスペンド）は M4/A7 純正ファーム解析とビルド確認まで完了しており、実機での動作確認はまだです（手順は [TECHNICAL_OVERVIEW.md §4.5](TECHNICAL_OVERVIEW.md#45-蓋センサーとサスペンド-to-ram-exword_mukbdc--exword_powerc-実機未検証)）。それ以外は DY890 実機で動作確認済みです。

| ファイル | 対象ハードウェア | 主な実装ポイント |
|---|---|---|
| [exword_lcdcon.c](../kernel/drivers/exword_lcdcon.c) | FlexBus LCD 起動コンソール (`0xB0000000`) | カーネル起動直後の `earlycon`/`console=exword0` テキスト描画、`exword_drm` への引き継ぎ |
| [exword_drm.c](../kernel/drivers/exword_drm.c) | 864×480 FlexBus MIPI-DBI LCD (`0xB0000000`, HX8398 系) + バックライト (`PTF4`/`PTB11` + `0x51`) | `panel-mipi-dbi` DRM/KMS（`/dev/dri/card0` + `/dev/fb0`）、64×64 カーソルプレーン、差分矩形 `writesl()`、`exword-backlight`（0..255 3段電流レンジ＋フリッカー防止順序）、`DISPOFF`/`SLPIN` 画面スリープ（`bl_power` & DRM DPMS 連携） |
| [exword_fb.c](../kernel/drivers/exword_fb.c) | 864×480 RGB565 FlexBus LCD (レガシー fbdev) | `fb_deferred_io` ベースの参照用 fbdev 実装（`exword_drm` 移行後も保存） |
| *(メインライン `etnaviv` + `xf86-video-armada`)* | Vivante GC600/GC7000NanoUltra 3D (`0x41800000`) + GC320 2D (`0x41880000`) | `PCC3_GPU3D/2D` (`NIC1_DIV`) + `CONFIG_DRM_ETNAVIV=y` + 24 MiB CMA、`/dev/dri/renderD128` にて GC600 3D (DRI3 OpenGL 2.1) ＋ GC320 2D (`etnadrm_gpu` X11 2D/`A8`/ハードウェア `Xv`) を同時稼働 |
| [exword_mukbd.c](../kernel/drivers/exword_mukbd.c) | M4 `RGPIO0` 9×8 物理キーボードマトリクス + 蓋 Hall センサー (`PTB7`) | `PCTLA`/`PCTLB` の M4 列割込を抑止し、A7 側から 15ms 走査＋全 48 キー同時押し・Fn 層対応。★蓋: MU `0x8002`(arg=0) で M4 蓋監視停止＋`PCTLB_PCR7` 抑止、`SW_LID` 公開・閉じで LCD スリープ（*実機未検証*） |
| [exword_touch.c](../kernel/drivers/exword_touch.c) | ROHM BU21029MUV 抵抗膜タッチパネル (`LPI2C1 @ 0x41035000`, addr `0x40`) | `PCTLB_PCR3` で M4 タッチ割込を抑止、`RGPIO0 PTB3` PENIRQ を 10ms 監視、M4 TCML (`0x1ffea3f4`) の工場キャリブレーション値を自動取得し `/dev/input/event1` 出力。サスペンド中はポーリング停止 |
| [exword_winc1500.c](../kernel/drivers/exword_winc1500.c) | ATWINC1510-MR210PB Wi-Fi (`LPSPI2`) | 純正 FW 19.6.7 を Ethernet Bypass Mode で使用（SPI フラッシュ無書換）、`FIRC_BUS_CLK` 48 MHz 独立クロック化。★サスペンド時は純正手順で電源 OFF（PMIC `0x1B=0xEE`）、復帰後ワーカーが再起動＋前回 SSID へ自動再接続（*実機未検証*） |
| [exword_cpufreq.c](../kernel/drivers/exword_cpufreq.c) | Cortex-A7 動的周波数制御 (`SCG1`/`SMC1`) | `327.7 MHz @ 1.00V` (RUN `powersave`/`ondemand`)〜`475.2 MHz`〜`720 MHz @ 1.125V` (HSRUN) 切替、共通 `exword_mu_rpc` 排他制御・atomic `SMC1` 待機、`casio,boot-freq-khz` 対応。★サスペンド時は RUN 最低段→`FIRC` 48 MHz (1.00V) へ退避し復帰時に元周波数へ戻す（*実機未検証*） |
| [exword_power.c](../kernel/drivers/exword_power.c) | 電源監視 (`LPADC1`/`PTB19`) + PMIC RTC (`0x4B`) + `WDOG0` リセット + M4 VLLS `poweroff` | 排他制御付き共通 `exword_mu_rpc()`、`/dev/rtc0`（M4 MU `0xB004`/`0xB003` 経由の電池バックアップ BCD RTC）、`reboot`/`reboot-test`（`PCC0_WDOG0`+`0x20007810`）、`poweroff`（`PTB2`/`PTB6` 電源ボタン割込復旧＋MU `0x8003`＋A7 `VLLS`）。★`echo mem > /sys/power/state`: `suspend_set_ops()` で `SMC1 STOP`(`PSTOP1`) へ入り、`TPM5` 50ms ティックで電源キー/蓋開きを監視して復帰（*実機未検証*） |
| [exword_audio.c](../kernel/drivers/exword_audio.c) | `SAI0` + `eDMA0` + `LPI2C3` Codec `0x1A` | ALSA PCM + Mixer（16 段階音量・ミュート・スピーカー/イヤホン自動切替）、`SEMA42_0 GATE0` M4 覚醒ロック。★マイク録音 `SNDRV_PCM_STREAM_CAPTURE`（純正 M4 録音モード: Codec mode 5 表＋`SAI0 RX`＋`eDMA0 CH1`, S16_LE mono 16/32/48 kHz, `Mic Capture Volume` 0..7）（*実機未検証*） |

---

## 以下: 初期ファームウェア静的解析アーカイブ

対象: `dataout.img` 内メインファーム。
SoC: **NXP i.MX 7ULP**(Cortex-A7 + Cortex-M4 のヘテロ構成)。本ファームは **A7 側**で、ARM **A32 + Thumb-2 混在** / LE + NEON。
QSPI XIP = VA 0x60000000。IVT+HAB(csf=0=署名なし)も HABv4 で整合。
VA↔file: `file_off = VA - 0x60000000 + 0x01090200`。
**0x62xxxxxx 空間は書込可能な主RAM(LPDDR/DRAM)**:コード低位、VRAM(~0x62280000)と表示パラメータ構造体(0x62420000)が高位。
A7↔M4 連携は **MU(Messaging Unit)**(タスク名 `MU_InputTask` 等 / `PwctrlA7` が痕跡)。

> 注意: 一部ドライバ(0x600bxxxx 系)は **Thumb-2**。`ann.py`(ARM固定)では崩れるので capstone `CS_MODE_THUMB` で読むこと。

---

## 画面出力(LCD / FlexBus パラレル MIPI-DBI)

### ★ 確定(2026-12-05 実機描画成功): 本機のLCDは FlexBus (`0xB0000000`) 接続のコマンドモード液晶 (Himax HX8398系)
eLCDIF の常時スキャンではなく、**FlexBus CS0 (`0xB0000000`) 経由の MIPI-DBI (8080/6800パラレル) コマンドモード液晶**。`FBtable (0x6228038c)` は DRAM 上のソフトウェア裏バッファであり、`0x60016058` → `0x601b7b1c` が TE 待ち後に `0xB0000000` へピクセル転送することで初めて実画面に反映される。

| 対象 | アドレス / 値 | 役割・確認内容 |
|---|---|---|
| **FlexBus データ/コマンドポート** | **`0xB0000000`** | コマンド・引数は `strh`、RGB565 ピクセルは `str`（2px/word）で書込。MMU表 `[9]` で Strongly Ordered マップ済 |
| **D/C 切替ピン** | RGPIO1 bit16 (`0x00010000`) | `0x400F0008` (PCOR) = **CMD (0)**、`0x400F0004` (PSOR) = **DATA (1)** |
| **LCD リセットピン** | RGPIO1 bit19 (`0x00080000`) | `0x400F0008` = LOW (10ms) → `0x400F0004` = HIGH (670ms待機) |
| **LCD 電源ピン** | RGPIO4 bit18 (`0x00040000`) | `0x400F00C4` (PSOR) / `0x400F00C8` (PCOR)。起動時は 2ms 間隔で10回トグル後 HIGH 維持 (`0x600158ec`) |
| **バックライト電流レンジピン** | `0x400F00C4/C8` bit4 (`0x10`), `0x4100F044/48` bit11 (`0x800`) | 輝度テーブル `@0x6015f474` の6段階。最大(Lv6): `cmd 0x51 = 0xC6` + `0x400F00C8=0x10` + `0x4100F044=0x800` |
| **TE (Tearing Effect) 入力** | `0x400F00D0` bit9 (`0x200`) | `0x601b7b84` でポーリング |
| **解像度 / フォーマット** | **864×480 / RGB565 (16bpp)** | `0x3A = 0x55` (16bpp)。パネル初期化表 `@0x6015f48c` は `0xB9 FF 52 98` (Himax HX8398系) |
| **MADCTL (`0x36`) と向き** | **`0x60` = 横向き(864×480)** / `0x40` = 縦向き(480×864) | 初期化表 `0x6015f48c` 末尾で `0x36 = 0x60` (MV=1, MX=1: 横向き `X=0..863, Y=0..479`) を設定。純正描画 `0x601b7b1c` は `0x6001545c(1)` で `0x36 = 0x40` (縦向き) に切り替えてから `0x601b6034` で90度転置転送している |
| **ROM 内ユーティリティ(非RTOS)** | `0x60001f18(ms)` / `0x60015238(tbl)` / `0x6001537c(x0,w,y0,h)` | 割込禁止(`loc_cpu`)下でも動作するビジーウェイト遅延・初期化コマンド表プレイヤ・`CASET(0x2A)+PASET(0x2B)+RAMWR(0x2C)` 関数 |
| **LCD 電源OFF / ON** | OFF=`0x60015d38` / ON=`0x600158c4`, `0x60015a78` | `EXECUTE SECURE ADDIN` ローダは `blx entry` 直前に `0x60015d38`（`0x51=0`, `0x28`, `0x10`, `0xB1=0x71`, 電源ピンLOW）を呼ぶため、アドイン側で電源・初期化復帰が必須 |

> **実機テストメモ(2026-12-05)**: `proof.bin` 初回実行で画面左半分が紫単色・右半分がノイズ（未初期化GRAM）になった原因は、初期化表 `0x6015f48c` が `MADCTL=0x60`（横向き: 幅864×高さ480）を設定したままだったのに、`0x6001537c(0, 480, 0, 864)` と縦向き前提の引数（X幅=480）を渡したため（左480pxだけ塗られ、右384pxが未書込だった）。横向きそのままなら **`0x6001537c(0, 864, 0, 480)`** で全画面が素直な横向きリニア描画になる。

---

### (旧解析メモ) 0x62420000・eLCDIF 調査ログ
- firmware が 0x62xxxxxx を広範に `str` 書換え = 書込可能RAM。0x62420000 は約50の無関係アプリ関数が byte/halfword で触る**グローバル設定/状態ワークエリア**。
- DISPLAY TEST(FRAME FREQ / FrontPorch 等)は**このシャドウ値を編集**しているだけ。HW反映は別ドライバ。
- 以前の「LCDCベース=0x62420000」は誤り。

### 本物の eLCDIF(確証度:高)
- **ベース = 0x40250000、IRQ = 53(0x35)**(7ULP の LCDIF 割込と一致)。
- ペリフェラル記述表 **@0x6015e3d4**(base配列)/ **0x6015e3e0**(IRQ配列):
  - [0] 0x40250000 / IRQ 53 … eLCDIF(LCDIF)
  - [1] 0x40a20000 / IRQ 56 … 第2表示系/DMA(推定)
  - [2] 0x40260000 / IRQ 54 … PXP 等(推定)
- A7コードは base をレジスタ間接(`str [base,#off]`)で叩くため、0x4025xxxx の直値はほぼ出ない(前回見落とし原因)。

### eLCDIF ドライバ関数(VA)
| VA | 役割 | 備考 |
|----|------|------|
| 0x6003aa80 付近 | enable/reset/clock。表 0x6015e3d4 から base取得、CTRL_CLR(+0x08)に2→0、CTRL1(+0x10)を bic/orr #0x58/#0x48。index 0/1/2 で3系統切替 | ARM |
| **0x600b39f8**(双子 0x600b3958) | CTRL/ピクセルフォーマット設定。CTRL(+0)の WORD_LENGTH/DATA_FORMAT(bit26-27), INPUT/CSC/回転(bit30-31), bit24/25 を tbb で選択 | **Thumb-2** |
| 0x6003ab60 | 表示HAL/クロック電源層。'sys0'/'data' ドメイン。PCC `0x403f0094, 0x40b30084/88, 0x40a20084` を叩く(ゲート/リセット) | ARM |

### フレームバッファ(VRAM, DRAM常駐)
| VA | 役割 |
|----|------|
| **0x601b7810** | `GetVramAddr(index)`:`index<7 ? FBtable[index] : 0`。FBポインタ配列 **@0x6228038c**(DRAM, 最大7面)。実体 ~0x62280000 |
| **0x601b7824** | present(面切替):表示ページ番号を DRAMシャドウ **0x6242021c** に strh(16bit)。**物理アドレスではなくページ/面index** |
| 0x601b7830 | 同ページ index の getter(ldrh) |
| **0x601b5440** | クリア/塗り(NEON)。**ストライド 0x6C0=1728 B/行 × 480 行**、1面≈0xCA800(829,440)B、塗り16bit単位 |
| 0x601d3dc0 付近 | 4bppニブルパックのビットマップ/フォント描画(呼出元 0x601d411c/41ec) |

- **実FB物理アドレス → eLCDIF CUR_BUF(+0x40)/NEXT_BUF(+0x50) への書込は静的特定できず**。eLCDIF VSYNC ISR(IRQ53)がページ番号→DRAMアドレス変換して更新する設計と推定(ページ対応表=0x6228038c の7面=ダブル/マルチバッファ)。または M4 側担当の可能性。

### レジスタマップ eLCDIF @0x40250000(i.MX標準レイアウト)
| offset | 役割 | 確認 |
|--------|------|------|
| +0x00 CTRL | 有効化/WORD_LENGTH/DATA_FORMAT/回転/CSC | 0x600b39f8 で bit操作=確認 |
| +0x04 CTRL_SET | セット側 | 確認 |
| +0x08 CTRL_CLR | クリア側(reset時2書込) | 0x6003aa80=確認 |
| +0x0C CTRL_TOG | トグル | レイアウト上 |
| +0x10 CTRL1 | 割込/バッファ(bic/orr 0x48/0x58) | 0x6003aa80=確認 |
| +0x30 TRANSFER_COUNT | 解像度 V<<16\|H | 推定(実値未取得) |
| +0x40/+0x50 CUR_BUF/NEXT_BUF | FB物理アドレス | 未特定(ISR推定) |
| +0x60〜0xB0 VDCTRL0-4 等 | H/V SYNC・ポーチ | 未特定 |

### 解像度/ピクセルフォーマット(確証度:中)
- 確実なのは塗りルーチンの **1728 B/行 × 480 行、16bit単位**のみ。
- 16bpp(RGB565系)なら幅 **864px** → **864×480 / 16bpp が最有力**。ただし eLCDIF TRANSFER_COUNT の実値は未確認(前回の 0x01E00360 一致は Thumb命令バイトの偶然=偽陽性だった)。

### バックライト/電源(確証度:中)
- on/off 入口 **0x6004ea58**(ARM):`r0`=4(ON)/2(OFF) を 0x601d2a8c(パネル制御層 0x601d2xxx)へ。
- GPIO/PWM 候補:**0x40220000 ブロック**(offset 0x40/44/48/4c/60/64)を 0x6006ceec/0x600b0870/0x601cfb28 等が参照(7ULP RGPIO/TPM の BL EN/PWM と見られる、照合未完)。

### フロー要約
```
DISPLAY TEST handler → DRAMシャドウ(0x62420000)編集
描画: 0x601b5440(GetVram 0x601b7810 で 0x6228038c 表からFB取得 → NEON塗り)
      → present 0x601b7824 が DRAMシャドウ 0x6242021c にページ番号
      → eLCDIF(0x40250000)側で VSYNC ISR が NEXT_BUF 更新 → ハード表示
初期化/クロック: 0x6003aa80 / 0x6003ab60(PCCゲート) / 0x600b39f8(CTRL/フォーマット)
```

### ⚠ 新発見: A7が実駆動する表示コントローラは 0x41026000/0x41027000(≠ eLCDIF)
0x600bxxxx/0x600cxxxx の **Thumb-2 コンポジタ・モジュール**が、絶対リテラルで以下を直接プログラム(eLCDIFのSET/CLR/TOGとは別物=**実ピクセル・タイミング制御**):

| レジスタ(絶対) | 役割(推定) | 根拠/値 |
|---|---|---|
| 0x410260dc | ソフトリセット/enable | 0x4000001→0x44000001→0(トグル起動)@0x600b3a00付近 |
| +0x10 | ピクセルクロック分周 | `udiv; >>1; -1; &0xff` @0x600b3c18 |
| +0x1c | H同期/ポーチ幅 | 0x1f1f1f00 / (0x1f1f0000\|((w-1)<<8&0x1f00)) |
| +0x60 | タイミング(config[8]) | str [r0,#0x60] |
| +0x14 | フォーマット/ビット深度 | bic #0xf0000; (1<<config[0x11])<<16 |
| +0xc | モード(config[0x10]) | strb |
| 0x41027014/100/200/300/500/600(0x100間隔) | レイヤ/ウィンドウ or LUT | 複数面構成 |

- ドライバ(Thumb-2): **0x600b39f8**(CTRL/format)、**0x600b3c18**(timing/clk-div, 呼出元 **0x600c2978**)、リセット **~0x600b3a00**(0x410260dc)。ハンドルテーブルは OCRAM 0x1ffea004。
- **0x40250000(eLCDIF)との関係は未解決**。有力仮説:**0x40250000系(表の3基 0x40250000/0x40a20000/0x40260000, IRQ53/56/54)はクロック・リセット・VSYNC割込側、データパス(実駆動)は 0x41026000**。確証度:中。

### IRQ53 ISR は静的特定不可(理由確定)
- `0x6017c744`(enable_irq)を逆アセンブルした結果、**RTOSカーネルのsyscallゲートウェイ**だった(`ldr =0x6017c94c; func id 0xffff9601; b 0x6017fc78(dispatch)`)。IRQ有効化もハンドラ登録もカーネルコール経由で、**IRQ番号→ハンドラ表はカーネルのRAMデータ上**。イメージのコードに静的な関数ポインタ配列として無い → **IRQ53のISR本体VAは静的に割出不可**。
- 補強:eLCDIFレジスタ(0x40250030/40/50)のリテラル参照は **A7全域で0件**。表 0x6015e3d4 を参照するのも clock/reset ドライバ(0x6003aa80)のみ。
- ⇒ eLCDIF のデータパス書込(もしあれば)は **カーネルISR(表はRAM)か M4側ファーム(別イメージ)**。確証度:高(「A7直書き無し」について)。

### インライン解析で確定した経路(前段)
- enable_irq=**0x6017c744** / disable_irq=**0x6017d068**(カーネルsyscallラッパ)。
- eLCDIF clock/reset enable=**0x6003aa80**(表0x6015e3d4からbase, +0x08 CTRL_CLR, +0x10 CTRL1)。enable/disable=0x6003aacc(IRQ有効化含む, index0=IRQ53)。
- eLCDIF HAL本設定=**0x6003ab60**(FBはスタック引数で8KB整列検証, PCC 0x403f0094/0x40b30084,88/0x40a20084, 'sys0'/'data', DRAMシャドウ0x6242025e)→ 下位 0x6003b348(ディスクリプタ構築, RAM状態0x622e75xx, cache flush 0x6017cf44)→ 0x601ceaa4(MMUでFB領域を非キャッシュマップ)。※どれも素のeLCDIFレジスタ書込ではない。

### 未確定(表示系)
1. **実ピクセル駆動は 0x41026000 側**と判明したが、**0x40250000(eLCDIF)との役割分担**が未確定(eLCDIF=クロック/VSYNC, 0x41026000=データパス、が有力)。0x41026000 が 7ULP の何のIP(別LCDC/ブリッジ/2D)かはデータシート照合要。
2. **IRQ53 ISR本体**はカーネルRAMの登録表 or M4側。静的には追えず(実機RAMダンプ or M4イメージが必要)。
3. 解像度/フォーマットは**実行時コンフィグ構造体**供給で静的固定値なし。塗りルーチン 0x601b5440(1728B/行×480行, 16bit)から **864×480/16bpp 最有力**だが独立確証なし(24bppなら576×480)。TRANSFER_COUNT=0x01E00360 の一致は Thumb偶然の偽陽性(再確認済)。上流の 0x600c2978 引数元を辿れば確定可能。

---

## キーボード入力

構成: **イベント駆動のカーネル・メールボックス方式**。アプリがGPIOを直接ポーリングするのではなく、
走査タスクがキーイベントを生成 → メールボックスへ送信 → 上位が受信、という流れ。

### 入力取得パス(確証度:高)
| VA | 役割 |
|----|------|
| 0x62148f00 (RAM) | カーネル・オブジェクトプール(メールボックス表, +0x60〜) |
| 0x601e6e58 | 汎用 `rcv_mbx`(r0=オブジェクトID, ID=1 が入力キュー) |
| 0x601dac6c | rcv ラッパ(syscallトランポリン 0x6017e370 経由)。同系 0x601dac84/9c/b4 |
| 0x60009fb0 / 0x60009f68 | 低レベル受信(ブロッキング / ポーリング prcv)。イベント0x28B(タッチ)/0x14B(キー) |
| 0x60012c98 | イベント取得コア(0x14/0x28B コピー+分岐)。ラッパ 0x600125b8 他 |
| **0x60048254** | アプリ向け **getevent**(type が 0x12/0x17 になるまでループ取得) |

### イベント形式・キーコード
- **type 0x12 = タッチ**, **type 0x17 = キー**。
- キーイベント = `{u16 type=0x17, u32 state, u16 keycode, …}`(0x14B)。keycode は 0x80〜0xFF 台。
- 例:AUTO KEYテストのハンドラが `type==0x17 && state==1 && keycode==0x95` を照合。

### キーテスト入口(ハンドラ 0x6005e000〜0x6005f300 に集中)
- 0x6005ea38 … KEYS PRESS / AUTO KEY チェック本体(0x60048254でキー取得→type0x17判定)
- 0x6005e9c0 付近 … type/state/keycode 照合
- 文字列: `AUTO KEY CHECK !` 0x60165614, `KEYS PRESS CHECK !` 0x60165860, `PUSH 'MODORU' key` 0x60165908

### 名前/IDテーブル
- 登録表(名前→ID)基底 **0x6015ede0**: `KEY=3, ADC=4, TMS=5, TCHCYC=6, KEYSCAN=7, AUDIO=0xb, POWER=0x19, SOFTKEY=0x1a`
- タスク名表 **0x600b18bc**: `KeyTask / KeyScanTask / EventTask / TouchTask / MU_InputTask / PowerManageTask / PwctrlA7 …`
  - **`MU_*Task`(Messaging Unit)+ `PwctrlA7` の存在 = マルチコア(A7↔M4, MU連携)を裏付け**。

### ⚠ 訂正: 入力の本体は「タッチ座標→矩形ヒットテスト→keycode」
物理GPIOマトリクス走査ループは**可達ARMコードに不在**(GPIO3基底0x401c0000を作るmovw/movtは全FW0件。0x6147d47e〜はピン設定初期化データのみ)。実際の入力デコードはタッチ座標ベース:

| VA | 役割 | 確証度 |
|----|------|--------|
| **0x6002ffe4** | **入力イベントプロセッサ(生産者本体)**。event[+0x18]=フェーズ(1=down/2=up/3=move)で分岐、ヒットテスト→変換→ジェスチャ処理→最終イベント構築→送信。この 0x6002xxxx 群が実質 KeyScan | 高 |
| 0x6002ef18 | ヒットテスト:event座標(x@+8,y@+0xa)を keymap 0x622e3cc8 の128矩形と比較→索引0..0x7F | 高 |
| 0x6002f024 | 変換:keymap[idx][+8]=keycode を event[+8] へ、flags([+0xc] tst#2)で確定 | 高 |
| 0x60030260 / 0x6003022c | イベント→mbx送信ラッパ(dest id=event[+0xa]) | 高 |
| 0x601dacb4 → impl **0x601e73c8** | **イベント送信実体**(メールボックス +0x60 表へ enqueue)。キー/タッチの実送信 | 高 |

### キーマップ(核心)
- **keymap 本体: 0x622e3cc8(RAM, 128エントリ × 16B)**。各エントリ = `{x0@+0, y0@+2, x1@+4, y1@+6, keycode@+8(0xFFFF=終端), flags@+0xc}`。座標矩形→keycode(ソフト/タッチキー定義)。**画面ごとに動的登録される作業表**(単一ROM原本なし、直接参照2箇所のみ)。
- 有効領域境界: 0x622e44d0/d4/d8/dc(RAM)。
- **KEY_* シンボル表: 0x60471b90〜0x604721f4**(keycode順宣言):KEY_OK/ESC/MENU/JUMP/ZOOM/HOME/SHIFTOK/A..Z/UP/DOWN/LEFT/RIGHT/MSOFTICON1-6/DRAWMEMO 等。物理キー+ソフトアイコンキー混在。数値束縛はROMに無し。
- keycode 値域 **0x90〜0xFF**(例 0x90〜0x94=UNLOCK判定@0x60048300、0x95/0x96)。

### カーネルIPC原語 / 生成表
- 送信 0x601dacb4→**0x601e73c8** / 受信 0x601dac6c→0x601e6e58 / 生成 0x6018c030→0x601e6ae4。プール 0x62148f00、enqueueコア 0x601e853c。
- イベントフラグ生成表 **0x6015edcc**: TCH=1, KEY=2, ADC=3, KEYSCAN=10, SOFTKEY=25, POWER=33…
- GUIメールボックス生成表 **0x6015ef8c**: **MainTask=1, EventTask=2**, TimerTask=3, IdleTask=4。
- 入力系初期化: 0x6004a270(flg/queue/task/mbx 生成)。

### ハードウェア層(確証度:中)
- タッチは外付け **ROHM製コントローラ**("CALIBRATION for ROHM")。タッチISR候補 0x601b7890(0x40b10034 を叩く)。電池は ADC。
- **物理キーの読取りハード層は可達ARMに無い** → タッチ同様イベント化されて供給されるか、companion(M4)/サブDD側の可能性。

### 入力の流れ(概要)
```
タッチ(ROHM)→ 座標イベント → 0x6002ffe4(フェーズ分岐)
 → 0x6002ef18(矩形ヒットテスト, keymap 0x622e3cc8)→ 0x6002f024(index→keycode)
 → 0x60030260 → 0x601dacb4→0x601e73c8(mbx enqueue, dest=MainTask=1)
 → getevent 0x60048254 → 0x600125b8 → 0x60009fb0 → rcv 0x601e6e58
 → アプリ処理。イベント先頭 0x17=KEY / 0x12=TOUCH。
```

### 未確定(キー系)
- **物理キー(ハードマトリクス)の読取り経路**:可達ARMに不在。M4側 or 別DD の可能性(タッチ座標デコードが本体なのは命令列から確実)。
- **KeyScanTask エントリVA**:タスク名はRAM展開用ROMコピーで未参照、束縛不可。
- **keymap 0x622e3cc8 の数値ROM原本**:画面別に動的登録される作業表のため単一ROM表なし。登録API(矩形+keycodeを書く所)を辿れば画面別定義が取れる。
