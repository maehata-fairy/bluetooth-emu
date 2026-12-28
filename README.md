# Bluetooth ヘッドセット エミュレータ（Raspberry Pi 4 / ESP32）

スマホから見て「Bluetooth ヘッドセット」として振る舞う装置を、PC から USB シリアルで操作するためのツール一式。
ペアリング、接続・切断、通話の音声経路の開閉、テスト音声の送信、受信音声の確認、通話操作ができる。

| | Raspberry Pi 4 版（`btheadset/`） | ESP32 版（`esp32bt/`） |
|---|---|---|
| スマホから見える名前 | Pi Headset | ESP32 Headset |
| プロファイル | HFP/HSP（ヘッドセット側）+ A2DP（受信側） | HFP（ヘッドセット側）+ A2DP（受信側） |
| PC との接続 | USB-C（Pi が USB 機器として見える。CDC-ACM） | ボードの USB（CH340 の USB シリアル） |
| スマホから受信した音声 | イヤホンジャックに出力 | 音量レベルをログに出力 |
| スマホへ送る音声 | ビープ / WAV ファイル / 日本語音声合成（Open JTalk） | ビープ / 埋め込みの日本語音声 / 日本語音声合成（awa-tts） |
| 構築手順 | [btheadset/README.md](btheadset/README.md) | [esp32bt/README.md](esp32bt/README.md) |

## ディレクトリ構成
```
client/hs.py      PC 用の USB シリアルクライアント（Pi 版・ESP32 版で共通）
btheadset/        Raspberry Pi 4 版（制御デーモン、セットアップスクリプト、設定）
esp32bt/          ESP32 版（ESP-IDF のファームウェア）
```

## PC からの操作（client/hs.py）
```
pip install pyserial
python3 client/hs.py status                  # ポートを自動検出
python3 client/hs.py -p /dev/ttyACM0 status   # Pi 版を指定   （Windows: COMx / mac: /dev/cu.usbmodem*）
python3 client/hs.py -p /dev/ttyUSB0 status   # ESP32 版を指定
python3 client/hs.py                          # 対話モード
python3 client/hs.py -e                       # イベント（ESP32 版はログも）を流しっぱなしで表示
```
- 自動検出：Pi 版（USB ID `1d6b:0104`）を優先し、なければ ESP32 ボードでよく使われる USB シリアル変換（CH340 / CP210x / FTDI）を使う。
- オプション：`-r`（JSON を 1 行で表示）、`-t 秒`（応答待ちの時間、既定 35 秒）
- ESP32 ボードは、DTR/RTS 信号の動かし方によってリセットされる。`hs.py` は信号を個別に操作しないので、ポートを開いてもリセットされない。
- ESP32 のシリアルポートは、同時に 1 つのプログラムしか開けない。ログを見ながら操作したいときは対話モードを使う。
- ESP32 版の `say` は、ひらがな（と長音「ー」）だけ、10 文字までに制限している。それ以外は送らずにエラーにする（Pi 版には制限なし）。

### sudo なしで使う / Dev Container から使う（Linux PC）
シリアルポートは `root:dialout` の権限なので、そのままでは一般ユーザーやコンテナから開けない。PC 側に udev ルールを入れる。
```
# /etc/udev/rules.d/99-btheadset.rules
SUBSYSTEM=="tty", ATTRS{idVendor}=="1d6b", ATTRS{idProduct}=="0104", MODE="0666", SYMLINK+="btheadset%n", ENV{ID_MM_DEVICE_IGNORE}="1"
SUBSYSTEM=="tty", ATTRS{idVendor}=="1a86", ATTRS{idProduct}=="7523", MODE="0666"
```
```
sudo udevadm control --reload && sudo udevadm trigger --subsystem-match=tty
```
Dev Container の場合は、`devcontainer.json` でシリアルデバイスへのアクセスを許可する。
番号指定にしておくと、挿し直してデバイス名が変わっても使える。
```json
"runArgs": [
  "--device-cgroup-rule=c 166:* rmw",
  "--device-cgroup-rule=c 188:* rmw",
  "-v", "/dev:/dev"
]
```
166 は `/dev/ttyACM*`（Pi 版）、188 は `/dev/ttyUSB*`（ESP32 版）のデバイス番号（メジャー番号）。

## プロトコル
- 1 行 1 コマンド（改行は CR / LF のどちらでもよい）。応答は 1 行の JSON（`{"ok":true,"cmd":"status",...}`）。
- コマンドの先頭に `#<id> ` を付けると、応答にも `"id"` が付いて返る（`hs.py` は自動で付ける）。
- `events on` にすると、接続状態の変化などが `{"event":...}` の行で非同期に届く。
- ESP32 版は、ESP-IDF のログ行（`I (1234) EMUBT: ...`）も同じポートに流れる。JSON の行は必ず `{` で始まる。

## コマンド一覧
| コマンド | 内容 | Pi | ESP32 |
|---|---|:-:|:-:|
| `status` | アダプタ / 接続 / 音声 / 通話の状態 | ✓ | ✓ |
| `list [all]` | ペアリング済みの機器一覧 | ✓ | ✓ |
| `pair on [秒]` / `pair off` | ペアリングモード（既定 120 秒、0 = 無期限。1 台ペアリングすると自動終了） | ✓ | ✓ |
| `remove <addr\|all>` | ペアリング削除 | ✓ | ✓ |
| `connect <addr>` / `disconnect <addr\|all>` | 接続 / 切断（ESP32 版はアドレスを省略すると前回の機器） | ✓ | ✓ |
| `audio on` | 通話の音声経路（SCO）を開く（ESP32 版は `audio off` も可） | ✓ | ✓ |
| `beep [hz] [秒] [音量%] [melody\|pulse\|sweep\|tone]` | テスト音をスマホへ送る（既定 1000 1 50 melody） | ✓ | ✓ |
| `beep stop` / `stop` | 送信を止める（ビープ / 音声 / 音声合成） | ✓ | ✓ |
| `voice` | 定型の日本語音声（「こちらはテスト用ヘッドセットです。聞こえますか？」）を送る | ✓ | ✓ |
| `say [bt\|jack] <文章>` | 日本語の音声合成で送る（Pi：Open JTalk、ESP32：awa-tts。ESP32 版は `bt` のみで、`hs.py` からは**ひらがな 10 文字まで**） | ✓ | ✓ |
| `say test <文章>` | 合成だけ行い、送らない（スマホなしで試せる。速度とメモリをログに出す） | | ✓ |
| `play <wav> [bt\|jack]` | WAV ファイルを送る | ✓ | |
| `rx on\|off` | Pi：受信音声をイヤホンジャックへ出す / ミュート。ESP32：受信レベルのログを出す / 止める | ✓ | ✓ |
| `volume [%]` | イヤホンジャックの音量 | ✓ | |
| `dial <番号>` / `answer` / `hangup` / `dtmf <数字>` | 通話操作（ESP32 版は `redial` も可） | ✓ | ✓ |
| `calls` | 通話の一覧 | ✓ | |
| `name [名前]` | Bluetooth の名前 | ✓ | ✓ |
| `events on\|off` / `echo on\|off` | 非同期イベント / 入力のエコー（ターミナルソフトで打つとき用） | ✓ | ✓ |
| `ping` / `version` / `help` | 生存確認 / バージョン / ヘルプ | ✓ | ✓ |
| `reboot` | 再起動 | | ✓ |

送り先の `bt` はスマホ、`jack` は Pi のイヤホンジャック（Pi 版のみ。動作確認用）。

### 注意
- スマホへ音声を送るには、通話の音声経路（SCO）が開いている必要がある。開いていなければ自動で開こうとするが、
  Android は通話中でないとすぐ閉じることがある。確実に試すなら、通話や Google Meet などを始めてから送る。
- 1 台のスマホが Pi 版と ESP32 版の両方につながっていると、通話音声がどちらに流れるかはスマホ次第になる。

## 音声素材のクレジット
- Pi 版の `say` / `voice` と、ESP32 版の `voice`（埋め込み音声）は Open JTalk で合成している
  （声：HTS Voice "NIT ATR503 M001"、Nagoya Institute of Technology、CC-BY 3.0）。
- ESP32 版の `say` は [awa-tts](https://github.com/sizumita/awa-tts)（Apache License 2.0）をファームウェアに組み込んでいる。
  詳細は [esp32bt/firmware/main/awa/README.md](esp32bt/firmware/main/awa/README.md)。
