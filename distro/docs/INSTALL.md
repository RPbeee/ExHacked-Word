# インストールガイド（SD イメージ版）

CASIO EX-word **DY890** で、SD カードから Linux を起動するための手順です。
本体の内蔵メモリ（eMMC）には一切書き込まないため、SD カードを抜けばいつもの電子辞書に戻ります。

> ⚠ まだ開発中のディストリビューションです。生成した SD イメージでの実機起動は、執筆時点で確認中です。

## 1. 用意するもの

| もの | 備考 |
|---|---|
| EX-word DY890 | 他機種は未対応 |
| microSD カード | CUI 版は 1 GB 以上、GUI 版は 2 GB 以上（4 GB 以上推奨）。中身はすべて消えます |
| SD カードリーダー付きの PC | Windows / macOS / Linux |
| 電源 | USB 給電を推奨（単3電池でも動作します） |

イメージは 4 種類あります。ファイル名の末尾で選んでください。

| ファイル | 内容 |
|---|---|
| `…-gui.img.xz` | Xorg + i3wm のデスクトップ、スタイラス、GPU 描画入り（英語・UTC） |
| `…-gui-ja.img.xz` | GUI 版 ＋ 日本語表示・日本語入力（Ctrl+Space）・日本時間 |
| `…-cui.img.xz` | コンソールのみ。メモリの空きが最大になる軽量版（英語・UTC） |
| `…-cui-ja.img.xz` | CUI 版 ＋ 画面で日本語を表示（入力は英数のみ）・日本時間 |

## 2. ダウンロードしたファイルの確認

イメージと同じ場所にある `.sha256` で、ファイルが壊れていないか確認します。

```sh
# Linux
sha256sum -c exhacked-0.1.0-YYYYMMDD-HHMM-gui.img.xz.sha256
# macOS
shasum -a 256 -c exhacked-0.1.0-YYYYMMDD-HHMM-gui.img.xz.sha256
```

`OK` と表示されれば問題ありません。

## 3. SD カードへの書き込み

### かんたんな方法（推奨）

[Raspberry Pi Imager](https://www.raspberrypi.com/software/)（「カスタムイメージを使う」）または
[balenaEtcher](https://etcher.balena.io/) で、`.img.xz` を**展開せずにそのまま**選んで SD カードへ書き込みます。

### コマンドで書き込む場合

書き込み先を間違えると PC のディスクを消してしまいます。`/dev/sdX` / `/dev/diskN` は必ず確認してください。

```sh
# Linux（lsblk で SD カードを確認）
xzcat exhacked-…-gui.img.xz | sudo dd of=/dev/sdX bs=4M conv=fsync status=progress

# macOS（diskutil list で SD カードを確認）
diskutil unmountDisk /dev/diskN
xzcat exhacked-…-gui.img.xz | sudo dd of=/dev/rdiskN bs=4m
diskutil eject /dev/diskN
```

書き込むと、SD カードは次の 2 つのパーティションになります。

| パーティション | 形式 | 中身 |
|---|---|---|
| 1 | FAT32 (`EXWORD_BOOT`) | `UPDADN_Z.BIN`（ローダ）, `ZIMAGE`（カーネル）, `EXWORD.DTB` |
| 2 | ext4 (`EXWORD_ROOT`) | Linux 本体（Windows / macOS からは見えません） |

## 4. 起動

1. SD カードを DY890 に挿入します。
2. **TEST MENU** を開きます。
   <!-- TODO: TEST MENU への入り方（キー操作）を記入 -->
   > **TODO**: TEST MENU への入り方（キー操作）をここに書く。
3. **`OS UPDATE`** を選びます。画面に `NOW LOADING UPDATE MODULE 0:Z .. OK` と出たあと、Linux が起動します。
4. ログイン画面（`login:`）が出たら起動完了です。

USB ケーブルで PC とつなぐと、PC 側にシリアルポート（Linux: `/dev/ttyACM0`、macOS: `/dev/cu.usbmodem…`）が現れ、
115200 bps でログインすることもできます（例: `screen /dev/cu.usbmodemXXXX 115200`）。

## 5. 初回起動時の処理

### ルートファイルシステムの自動拡張

イメージのルート領域は数百 MB しかないため、初回起動時に **SD カードの残り全体まで自動で広げます**。
バックグラウンドで行われ、数十秒〜数分で終わります。結果は次のコマンドで確認できます。

```sh
cat /var/log/exword-firstboot.log
df -h /
```

### root パスワードの設定

ユーザー名 **`root`** でログインします（初回はパスワードなし）。ログイン直後に
**root のパスワードを設定するよう求められる**ので、新しいパスワードを 2 回入力してください。
設定が終わるまで、ログインするたびに同じ画面が出ます。

## 6. 基本の使い方

```sh
# Wi-Fi（2.4 GHz のみ）
wifi scan
wifi connect <SSID> <パスワード>
wifi save <SSID> <パスワード>      # 次回起動時から自動接続

# 画面の明るさ・CPU の省電力モード
brightness 120                     # 0..255
cpu-mode eco                       # eco / low / turbo / status

# GUI 版: デスクトップを起動
startx -- vt1
```

### 日本語版（`-ja`）について

- **GUI 版**: デスクトップ（`startx -- vt1`）の中では日本語が表示され、**`Ctrl` + `Space`** で日本語入力（ローマ字かな変換）を ON/OFF します。変換は `Space`、確定は `Enter` です。
- **CUI 版**: 画面（tty1）でログインすると日本語を表示できる端末（yaft）が起動します。入力は英数のみです。`exit` でログアウトします。
  yaft を使わない場合は `touch /etc/exword/no-yaft` を実行してください。
- 時刻は日本時間（JST）になります。英語版でも `apk add exword-lang-ja-desktop`（GUI）または `apk add exword-lang-ja-console`（CUI）で日本語化できます。
- コマンドのエラーメッセージなどは、日本語版でも英語のままです。

キー割り当てやオーディオ、電源まわりのコマンドはリポジトリの [README](../../README.md#よく使うコマンドalpine-linux-起動後) を参照してください。

## 7. 電子辞書に戻る・電源を切る

| 操作 | 結果 |
|---|---|
| `reboot` | 通常の電子辞書として再起動 |
| `reboot-test` | キー操作なしで TEST MENU へ再起動（もう一度 Linux を起動するとき便利） |
| `poweroff` | 電源オフ。電源ボタンで電子辞書として起動 |

SD カードを抜いても電子辞書は普段どおり使えます。内蔵の辞書データや設定には影響しません。

## 8. 更新

ソフトウェアは Alpine Linux と同じ `apk` で更新します（Wi-Fi 接続が必要です）。

```sh
apk update
apk upgrade
```

- カーネル（`linux-exword`）やローダ（`exword-bootloader`）が更新されると、SD カードのパーティション 1 にある
  `ZIMAGE` / `EXWORD.DTB` / `UPDADN_Z.BIN` も自動で書き換わります。次回の `OS UPDATE` から新しいカーネルで起動します。
- 更新前のファイルは `ZIMAGE.old` のように **`.old` 付きで残ります**。

> 独自パッケージの配信リポジトリはまだ公開前です。公開までは、更新は新しいイメージを書き込み直す形になります。

### GUI 版と CUI 版の切り替え

```sh
apk add linux-exword-cui     # CUI カーネルへ（GUI カーネルは自動で外れる）
apk add linux-exword exword-desktop   # GUI へ
```

切り替え後は `reboot-test` → `OS UPDATE` で再起動してください。

## 9. 困ったときは

| 症状 | 確認すること |
|---|---|
| `OS UPDATE` で何も起きない／ローダが見つからない | SD カードのパーティション 1 が FAT32 で、直下に `UPDADN_Z.BIN` があるか。書き込みをやり直す |
| ローダは動くがカーネルが起動しない | パーティション 1 に `ZIMAGE` と `EXWORD.DTB` があるか |
| 更新後に起動しなくなった | PC でパーティション 1 を開き、`ZIMAGE.old` → `ZIMAGE`、`EXWORD.DTB.old` → `EXWORD.DTB` に名前を戻す |
| Wi-Fi がつながらない | 2.4 GHz の SSID か。`wifi status` と `dmesg \| grep -i winc` を確認 |
| 空き容量が増えない | `cat /var/log/exword-firstboot.log` を確認。「next boot」とあれば、もう一度起動すると拡張されます |
| 電子辞書に戻したい | `reboot`、または SD カードを抜いて電源を入れ直す |

不具合は [GitHub の Issues](https://github.com/RPbeee/ExHacked-Word/issues) へ。報告するときは
`cat /etc/os-release` の `BUILD_ID` と `dmesg` の内容を添えてください。
