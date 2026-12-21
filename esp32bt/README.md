# EmuBT for ESP32（Freenove FNK0090A / ESP32-D0WD-V3）

Pi 版（btheadsetd）と同じコマンド体系で動く、ESP32 用の Bluetooth ヘッドセットエミュレータ。
スマホからは「ESP32 Headset」（HFP ヘッドセット + A2DP スピーカー）に見える。
音声の出力先はないので、受信した音声はレベルのログとしてコンソールに出す。
送信（スマホのマイク側）はビープ音か無音。

## ビルドと書き込み（Pi 上で実行）
```
~/esp-idf/install.sh esp32          # 初回のみ（ツールのインストール）
. ~/esp-idf/export.sh
cd ~/work/esp32bt/firmware
idf.py set-target esp32             # 初回のみ
idf.py -p /dev/ttyUSB0 build flash monitor     # monitor は Ctrl-] で終了
```

## 使い方
UART0（CH340, 115200bps）。1 行 1 コマンド、応答は `{` で始まる JSON の行。
ESP_LOG のログ（`I (1234) EMUBT: ...`）も同じポートに出る。

```
python3 hs.py -p /dev/ttyUSB0 status
python3 hs.py -p /dev/ttyUSB0 pair on 120
python3 hs.py -p /dev/ttyUSB0 beep 1000 3
python3 hs.py -p /dev/ttyUSB0 -e        # ログとイベントを流しっぱなしで表示（「何か来た」の確認用）
```
`hs.py` は DTR/RTS を個別に操作しないので、ポートを開いても ESP32 はリセットされない。
（`idf.py monitor` などで開くと、ESP32 はリセットされる）

## コマンド（Pi 版との差分）
| コマンド | ESP32 版 |
|---|---|
| status / list / pair / remove / name / events / echo / ping | 同じ |
| connect [addr] / disconnect [addr\|all] | アドレスを省略すると前回接続した機器が対象 |
| beep [hz] [sec] [vol%] [melody\|pulse\|sweep\|tone] | 送り先はスマホのみ（`jack` は使えない）。SCO が閉じていれば自動で開く |
| voice [vol%] [repeat] | 埋め込みの日本語音声（「こちらはテスト用ヘッドセットです。聞こえますか？」3.4 秒）をスマホへ送る |
| rx on\|off | 受信レベルのログを出す / 止める（既定 on） |
| audio on\|off | SCO を開く / 閉じる |
| dial / redial / answer / hangup / dtmf | 通話操作 |
| reboot | ESP32 を再起動 |
| play / volume | なし（音声の出力先がないため） |

## コンソールに出るログの例
```
I (5123) EMUBT: HFP slc_connected D4:3A:2C:82:AC:AE
I (8200) EMUBT: HFP audio(SCO) connected_msbc
I (8210) EMUBT: [RX SCO] audio data started
I (9210) EMUBT: [RX SCO] level  -32.5 dBFS peak  -12.0 dBFS 32000 B/s |#################
I (9300) EMUBT: A2DP stream STARTED (phone is playing media)
I (9800) EMUBT: RING!
I (9810) EMUBT: Caller ID: 09012345678
```

## 音声素材のクレジット
日本語音声は Open JTalk で合成している（声：HTS Voice "NIT ATR503 M001"、Nagoya Institute of Technology、CC-BY 3.0）。
埋め込み音声は `firmware/main/voice_16k.pcm`（16kHz、16bit、モノラル、生データ）。
