# distro/ — Alpine ベースの EX-word DY890 向けディストリビューション

このディレクトリは、リポジトリ本体（ブートローダ・カーネルドライバ・解析資料）の成果物を
**署名付き apk パッケージと書き込むだけで起動する SD イメージ**にまとめるためのものです。
ユーザーランドは Alpine Linux をそのまま使い、機種固有の部分だけを独自パッケージとして足します。

利用者向けの書き込み・起動手順は [docs/INSTALL.md](docs/INSTALL.md) にあります。

> 名前・バージョン・Alpine の版などは [distro.conf](distro.conf) 1 ファイルで決まります。
> `DISTRO_NAME` / `DISTRO_ID` は仮の値です。公開前に正式名へ変更してください。

## 構成

```text
distro/
├── distro.conf                 # 名前・版・Alpine ブランチ・カーネル設定・イメージ寸法
├── aports/                     # APKBUILD 群（Alpine aports と同じ書式）
│   ├── exword-base/            # rcS / inittab / fstab / os-release、wifi・brightness・cpu-mode・reboot-test、exword-update-boot・exword-firstboot
│   ├── linux-exword/           # カーネル (linux-exword = GUI 版, linux-exword-cui = CUI 版) ※ ZIMAGE + DTB
│   ├── exword-bootloader/      # UPDADN_Z.BIN (TEST MENU -> OS UPDATE 用ローダ)
│   ├── exword-desktop/         # Xorg + Glamor + i3wm 一式 (config/x11/ から取り込み) + libglycin_fix.so
│   ├── exword-lang-ja/         # 日本語パック共通: LANG=ja_JP.UTF-8 (日本語を描ける端末のみ) + JST
│   ├── exword-lang-ja-console/ # CUI: tty1 ログインで yaft を起動 (日本語表示のみ)
│   ├── exword-lang-ja-desktop/ # GUI: fcitx5 + Anthy (XIM)・IPAex ゴシック・xterm 設定
│   └── yaft/                   # 日本語ビットマップフォント内蔵のフレームバッファ端末 (上流 MIT, Alpine 未収録)
├── scripts/
│   ├── build.sh                # 下記 4 段階をまとめて実行
│   ├── build-kernel.sh         # kernel/make_kernel.sh で GUI / CUI カーネルをクロスビルド
│   ├── build-bootloader.sh     # bootloader/Makefile で UPDADN_Z.BIN を生成
│   ├── build-packages.sh       # armv7 Alpine コンテナ内の abuild で署名付きリポジトリを作成
│   ├── mkimage.sh              # apk リポジトリから SD イメージ (.img.xz) を作成
│   └── in-container/           # コンテナ内で動くスクリプト
├── docs/INSTALL.md             # 利用者向けインストールガイド
├── out/                        # 生成物 (git 管理外)
└── keys/                       # apk 署名鍵 (git 管理外・初回自動生成)
```

`kernel/setup_alpine_sd.sh`（既存の SD インストーラ）も `aports/exword-base/` と
`aports/exword-desktop/` の同じファイルを使うため、設定ファイルの実体は 1 か所だけです。

## ビルド

必要なもの: Docker（ARM32 以外のホストでは qemu binfmt。Docker Desktop なら標準で有効）、
ブートローダ用の `clang` と `python3`。ホストで root 権限やループデバイスは使いません。

```sh
sh distro/scripts/build.sh             # すべて (カーネル → ローダ → パッケージ → 4 種類のイメージ)

# 個別に
sh distro/scripts/build-kernel.sh      # out/kernel/{gui,cui}/{ZIMAGE,EXWORD.DTB}
sh distro/scripts/build-bootloader.sh  # out/boot/UPDADN_Z.BIN
sh distro/scripts/build-packages.sh    # out/repo/exword/armv7/*.apk + APKINDEX.tar.gz
sh distro/scripts/mkimage.sh gui       # out/images/<id>-<version>-<YYYYMMDD>-<HHMM>-gui.img.xz (+ .sha256)
sh distro/scripts/mkimage.sh cui
sh distro/scripts/mkimage.sh gui-ja    # 日本語版 (gui-ja / cui-ja)
```

- `FLAVORS="gui"` / `PACKAGES="exword-base"` / `IMAGES="cui cui-ja"` で対象を絞れます。
- ネットから取得するソース（`yaft`）は APKBUILD の `sha512sums` で固定しています。それ以外の aport はビルド時にチェックサムを作り直します。
- カーネルは armv7 エミュレーション上で abuild すると数時間かかるため、Docker でクロスビルドした
  `ZIMAGE` / `EXWORD.DTB` を `linux-exword` がそのまま包む方式です（ドライバはすべて組み込みでモジュールなし）。
- `UPDADN_Z.BIN` も同様に、実機で検証したものと同一バイナリを包みます。

### バージョン番号（ビルド日時）

`build-packages.sh` は実行するたびに UTC のビルド日時をバージョンに入れるので、再ビルドすれば必ず `apk upgrade` の対象になります。

| 項目 | 例（2026-12-08 15:30:12 UTC にビルド） |
|---|---|
| パッケージ | `exword-base-0.1.0_git20261208-r153012`、`linux-exword-6.12_git20261208-r153012` |
| `/etc/os-release` | `VERSION="0.1.0 (build 20261208.153012, 46b84ac1f2)"`、`BUILD_ID="20261208.153012-46b84ac1f2-alpine-3.25"` |
| イメージ | `exhacked-0.1.0-20261208-1530-gui.img.xz` |

- `BUILD_ID` にはビルド元のコミット（`git describe`）が入ります。未コミットの変更があると `-dirty` が付くので、公開用はコミット後にビルドしてください。
- `SOURCE_DATE_EPOCH=<UNIX 時刻>` を指定すると日時を固定できます（同じ版の作り直し用）。
- `DISTRO_VERSION` を上げると（例 `0.2.0`）、日時に関係なくそれより新しい版になります。

### 署名鍵

初回の `build-packages.sh` が `distro/keys/<KEY_NAME>.rsa`（秘密鍵）と `.rsa.pub`（公開鍵）を作ります。

- **秘密鍵はコミットも配布もしない**でください（`.gitignore` 済み）。失うと既存ユーザーが更新を受け取れなくなるので、別の場所にバックアップしてください。
- 公開鍵はイメージの `/etc/apk/keys/` に入ります。リポジトリを公開するときは公開鍵も一緒に置きます。

## SD イメージ

| 種類 | 中身 | 言語・時刻 |
|---|---|---|
| `gui` | GUI カーネル + `exword-desktop` | 英語・UTC |
| `cui` | CUI カーネル | 英語・UTC |
| `gui-ja` | `gui` + `exword-lang-ja-desktop` | 日本語（X 上）・JST、Ctrl+Space で日本語入力 |
| `cui-ja` | `cui` + `exword-lang-ja-console` | 日本語表示（yaft）・JST、入力は英数のみ |

イメージ名の末尾が種類です（例 `exhacked-0.1.0-20261208-1530-gui-ja.img.xz`）。あとから
`apk add exword-lang-ja-desktop`（GUI）／`apk add exword-lang-ja-console`（CUI）で日本語化、`apk del` で元に戻せます。

| パーティション | 形式 | 中身 |
|---|---|---|
| 1 | FAT32 (`EXWORD_BOOT`, `BOOT_PART_MIB`) | `UPDADN_Z.BIN`, `ZIMAGE`, `EXWORD.DTB` |
| 2 | ext4 (`EXWORD_ROOT`) | Alpine (`ALPINE_BRANCH`) + `exword-base` + カーネル + ローダ (+ `exword-desktop`) |

```sh
xzcat exhacked-0.1.0-gui.img.xz | sudo dd of=/dev/sdX bs=4M conv=fsync status=progress
```

書き込み後は `TEST MENU` → `OS UPDATE` で起動します。

### 初回起動時の処理

イメージには `/etc/exword/firstboot/` に目印のファイルが 2 つ入っており、処理が済むと消えます。

| 目印 | 処理 |
|---|---|
| `resize-rootfs` | `rcS` が `exword-firstboot resize` をバックグラウンドで実行。最後のパーティション（ルート）を SD カードの末尾まで広げ（`sfdisk` + `partx`）、マウントしたまま `resize2fs` で拡張する。ログは `/var/log/exword-firstboot.log`。カーネルに新しいサイズを反映できなかった場合は次回起動時に拡張する |
| `set-root-password` | root の最初の対話ログインで `passwd` を求める（`/etc/profile.d/exword-firstboot.sh`）。設定するまで毎回求める |

ルートは「使用量＋`ROOT_EXTRA_MIB`」の大きさで作るため、イメージが小さく済み、書き込みも速くなります。
`kernel/setup_alpine_sd.sh` で作った環境には目印がないので、これらの処理は行われません。

## 日本語対応の設計

DY890 の性能（RAM 128 MiB・Cortex-A7）に合わせ、軽い部品だけを選んでいます。

| 場面 | 表示 | 入力 | 備考 |
|---|---|---|---|
| GUI (X) | xterm: ASCII は DejaVu Sans Mono、全角は IPAex ゴシック（`faceNameDoublesize`） | fcitx5 + Anthy を **XIM** で使用（D-Bus セッション不要）、**Ctrl+Space** で切替 | GUI 版に約 72 MB 追加。Mozc は Alpine に無く、uim は GTK3 と Python を引き込むため不採用 |
| CUI (LCD) | **yaft**（16 px 漢字内蔵・約 310 KB）が tty1 で起動 | 英数のみ | コンソールで日本語入力（uim-fep）すると 100 MB 超になるため対象外 |
| USB シリアル | ホスト PC の端末が描画 | ホスト側の IME | `LANG=ja_JP.UTF-8` |

- カーネルの LCD コンソール（`TERM=linux`）は日本語を描けないため、そこでは `LANG` を英語のままにします（文字化け防止）。
- musl には日本語のメッセージ翻訳が無いため、BusyBox などの標準メッセージは英語のままです。日本語になるのは、自前の翻訳を持つアプリ（GTK アプリなど）です。
- `cui-ja` で yaft を使いたくないときは `touch /etc/exword/no-yaft`。`exword-desktop` が入っている環境では yaft は自動起動しません（`startx` と tty1 を取り合うため）。
- i3 のウィンドウタイトルとバーは速度優先のビットマップフォント（`misc-fixed`）のままなので、日本語のタイトルは表示されません。
- 入力切替キーは fcitx5 標準の Ctrl+Space です。物理キーは 48 個すべて割当済みのため、1 キーで切り替えたい場合は Fn+Space などをドライバ側で割り当てる必要があります（未対応）。

## 実機での更新

```sh
apk update && apk upgrade
```

- `linux-exword` / `exword-bootloader` の更新時は、インストールスクリプトが `exword-update-boot` で
  FAT パーティション (`/boot`) の `ZIMAGE` / `EXWORD.DTB` / `UPDADN_Z.BIN` を書き換えます。
  旧ファイルは `*.old` として残るので、起動しなくなった場合は PC で名前を戻せば元に戻ります。
- GUI 版 ↔ CUI 版の切替: `apk add linux-exword-cui`（`linux-exword` と排他なので自動的に入れ替わります）。
- `exword-base` は Alpine の `/etc/inittab` などを置き換えます（元のファイルは `*.alpine` として保存）。
  `/etc/os-release` は `exword-base` の版を指し、`ID_LIKE=alpine` です。

## 配布物に入れてはいけないもの

`dataout.img`、`sys_bak/`、`EXUPDATE.bin`、`CASIO_*.EXE` など**純正ファームウェア由来のデータ**は、
ビルド入力として一切使いません。`build-packages.sh` が取り込むのは
`out/kernel/`・`out/boot/UPDADN_Z.BIN`・`config/x11/` と `aports/` だけです。
旧ローダ `EXUPDATE.bin`（ダンプ鍵が必要）はパッケージ化しません。

## ライセンス

| 対象 | ライセンス |
|---|---|
| `linux-exword`（Linux 6.12 + `kernel/drivers/*.c`） | GPL-2.0-only |
| `exword-base` / `exword-bootloader` / `exword-desktop` / このディレクトリのスクリプト | MIT（リポジトリの [LICENSE](../LICENSE)） |
| Alpine Linux のパッケージ | 各パッケージのライセンス |

GPL のソースはこのリポジトリ（`kernel/`）で公開されています。イメージを配布するときは、
対応するリポジトリのタグ（またはコミット）をリリースノートに明記してください。

## 未確認事項

- Docker 上でパッケージのビルドとイメージ作成、ループデバイスでのルート拡張（マウント中の拡張）、Xvfb 上での日本語表示と fcitx5 + Anthy による変換（Ctrl+Space →「にほんご」→「日本語」→確定）までは確認済みです。yaft はフレームバッファが無い環境では試せていません。**生成した `.img` での実機起動はまだ確認していません。**
- [docs/INSTALL.md](docs/INSTALL.md) の TEST MENU への入り方（キー操作）は未記入です。
- `feat/lid-mic-suspend` ブランチ（蓋センサー・マイク・サスペンド）は実機確認待ちのため、このディレクトリのカーネルには含めていません。
