# Raspberry Pi 4 Bluetooth ヘッドセット エミュレータ

スマホからは「Pi Headset」(HFP/HSP ヘッドセット + A2DP スピーカー) に見える。
PC とは USB-C で接続し、USB シリアル経由でコマンド操作する。

## 構成
| ファイル | 内容 |
|---|---|
| `btheadsetd.py` | 制御デーモン (systemd: `btheadsetd.service`) |
| `hsctl` | Pi 上で使うクライアント（Unix ソケット経由） |
| `pc/hs.py` | PC 用クライアント (`pip install pyserial`) |
| `system/usb-gadget.sh` | USB ガジェット（CDC-ACM ×2）を作るスクリプト |
| `setup.sh` | インストーラー (`sudo ./setup.sh`) |
| `~/.config/wireplumber/wireplumber.conf.d/80-btheadset.conf` | PipeWire をヘッドセット役にする設定（控えを `user-config/` に置いてある） |
| `~/.config/pipewire/pipewire.conf.d/80-btheadset.conf` | 仮想マイク `btheadset_mic`（Pi → スマホへの送信元）を作る設定（控えを `user-config/` に置いてある） |

## USB
- Pi4 の **USB-C** を PC に接続（給電も兼ねる）。PC からは CDC-ACM ポートが 2 つ見える。
  - 1 つ目（インターフェース 0）: コマンド用 … Windows `COMx` / Linux `/dev/ttyACM0` / mac `/dev/cu.usbmodem*1`
  - 2 つ目: ログインコンソール（getty）
- 通信速度の設定は何でもよい。1 行 1 コマンド、応答は 1 行の JSON。
- Linux PC の場合、ModemManager がポートに `AT` を送ってくることがある。気になる場合は
  `ATTRS{idVendor}=="1d6b", ATTRS{idProduct}=="0104", ENV{ID_MM_DEVICE_IGNORE}="1"` という udev ルールを追加する。
- 電圧不足は `status` の `power.undervoltage_*` で確認できる。

## コマンド
```
status                     状態（アダプタ / 接続中の機器 / 音声 / 電源）
list [all]                 ペアリング済み一覧
pair on [sec]              ペアリングモード開始（既定 120 秒、0 = 無期限。1 台ペアリングすると自動終了）
pair off                   ペアリングモード停止
remove <addr|all>          ペアリング削除
connect <addr> / disconnect <addr|all>
beep [hz] [sec] [vol%] [melody|pulse|sweep|tone] [bt|jack]   ビープ送信（既定 1000Hz 1 秒 50% melody、送り先 = スマホ）
say [bt|jack] <文章>       日本語の音声合成（Open JTalk）でスマホへ送る
voice [bt|jack]            定型文（ESP32 版と同じ）を送る
beep stop                  再生停止
play <wav> [bt|jack]
rx on|off                  スマホからの音声をイヤホンジャックへ出す / ミュート（既定 on）
audio on                   SCO 音声経路を Pi 側から開く（通話なしでも可）
dial <番号> / answer / hangup / calls / dtmf <数字>   通話操作
volume [pct]               イヤホンジャックの音量
name [alias]               Bluetooth 名
events on|off              非同期イベントを通知する
echo on|off                ターミナルソフトで打つときのエコー
```
コマンドの先頭に `#<id> ` を付けると、応答にも `"id"` が付いて返る。

PC から使う例:
```
python hs.py pair on 120
python hs.py status
python hs.py beep 1000 3
python hs.py -e          # イベント監視
```

## 注意
- 音声の流れ: ビープ → `btheadset_mic` → SCO → スマホ。スマホから届いた音声はイヤホンジャックへ出る。
- `beep` を実行したとき SCO が開いていなければ、デーモンが Telephony API の `Activate` で開こうとする。
  開けなかった場合は Meet や通話を始めてから送る。状態は `status` の `audio.tx_ready` / `telephony` で確認する。
- Pi 内蔵 BT の SCO はデーモンが自動で HCI 経由に切り替える（`sco_route_hci`）。音質は CVSD（8kHz）。
- ログは `journalctl -u btheadsetd -f` で見られる。

## 音声素材のクレジット
日本語音声は Open JTalk で合成している（声：HTS Voice "NIT ATR503 M001"、Nagoya Institute of Technology、CC-BY 3.0）。
