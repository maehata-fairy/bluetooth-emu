# ESP32 版 — ビルドと書き込み

ESP32 をスマホ用の Bluetooth ヘッドセット「ESP32 Headset」にするファームウェア。
コマンド体系は Pi 版と同じで、操作方法とコマンド一覧は [トップの README](../README.md) を参照。

- 対象：無印 ESP32（従来型の Bluetooth に対応したもの）。動作確認は Freenove FNK0090A（ESP32-D0WD-V3、USB シリアルは CH340）。
  - ESP32-S3 / C3 などは BLE しか持たず、HFP を使えないので非対応。
- 音声の出力先はない。スマホから受信した音声は、1 秒ごとの音量レベルとしてログに出る。
- スマホへ送る音声は、生成したビープ、ファームウェアに埋め込んだ日本語音声、または `say` コマンドの音声合成（awa-tts）。

## 構成
| ファイル | 内容 |
|---|---|
| `firmware/main/main.c` | ファームウェア本体（Bluedroid：HFP HF + A2DP sink、シリアルのコマンド処理） |
| `firmware/main/voice_16k.pcm` | 埋め込みの日本語音声（16kHz、16bit、モノラル、生データ、3.4 秒） |
| `firmware/main/tts.c` | `say` の本体（文を区切って順に合成し、通話音声として送り出すタスク） |
| `firmware/main/tts_dsp.c` | 文の区切りと、24kHz → 16kHz / 8kHz の変換 |
| `firmware/main/awa/` | 取り込んだ awa-tts（[変更点](firmware/main/awa/README.md)） |
| `firmware/sdkconfig.defaults` | ビルド設定（BR/EDR のみ、HFP クライアント、SCO を HCI 経由、A2DP sink、アプリ領域 1.5MB） |

## ビルド環境（初回のみ）
ESP-IDF v6.1 を使う。Raspberry Pi 4（arm64）上でビルドできることを確認済み。
```
sudo apt install git cmake ninja-build python3-venv libffi-dev libssl-dev dfu-util libusb-1.0-0 flex bison gperf ccache
git clone -b v6.1.1 --recursive --shallow-submodules https://github.com/espressif/esp-idf.git ~/esp-idf
~/esp-idf/install.sh esp32
```

## ビルドと書き込み
```
. ~/esp-idf/export.sh
cd esp32bt/firmware
idf.py set-target esp32                 # 初回のみ（sdkconfig が作られる）。sdkconfig.defaults を変えたあとも、sdkconfig を消してやり直す
idf.py build
idf.py -p /dev/ttyUSB0 flash
idf.py -p /dev/ttyUSB0 monitor          # 起動ログの確認（Ctrl-] で終了。開くと ESP32 はリセットされる）
```
起動すると、次のようなログが出る。
```
I (1237) EMUBT: EmuBT 0.1-esp32 ready: name "ESP32 Headset" address 88:F1:55:A3:40:42. type 'help'
```
書き込み後は前回接続していた機器に自動で再接続する。ペアリング情報と名前は NVS（内蔵フラッシュ）に残る。
すべて消したいときは `idf.py -p /dev/ttyUSB0 erase-flash` をしてから書き込み直す。

## 動作確認
```
python3 ../../client/hs.py -p /dev/ttyUSB0 status
python3 ../../client/hs.py -p /dev/ttyUSB0 pair on 120      # スマホから「ESP32 Headset」をペアリング
python3 ../../client/hs.py -p /dev/ttyUSB0 -e               # ログとイベントを流しっぱなしで表示
```
ログの例：
```
I (5123) EMUBT: HFP slc_connected D4:3A:2C:82:AC:AE
I (8200) EMUBT: HFP audio(SCO) connected_msbc
I (8210) EMUBT: [RX SCO] audio data started
I (9210) EMUBT: [RX SCO] level  -32.5 dBFS peak  -12.0 dBFS 32000 B/s |#################
I (9300) EMUBT: A2DP stream STARTED (phone is playing media)
I (9800) EMUBT: RING!
I (9810) EMUBT: Caller ID: 09012345678
```

## 音声合成（say）
```
python3 ../../client/hs.py -p /dev/ttyUSB0 say こんにちは
python3 ../../client/hs.py -p /dev/ttyUSB0 say test こんにちは      # 合成だけ行い、送らない（スマホなしで試せる）
```
- 合成は ESP32 の中で行う。PC からは文章を送るだけ。
- **`hs.py` から送れるのは、ひらがな（と長音「ー」）だけ、10 文字まで。** それ以外（漢字、カタカナ、句読点、空白、11 文字以上）は
  `hs.py` が送らずにエラーにする。空きメモリが少なく、長い文や漢字では動作が不安定になりやすいため、確実に動く範囲に絞っている。
  - 上限は `client/hs.py` の `SAY_MAX`。
  - 制限は `hs.py` 側だけにあり、ファームウェアは制限していない。ターミナルソフトなどから直接送れば、長い文や漢字かな交じり文も
    受け付ける（12 かな前後の塊に区切って順に合成する。漢字の読みは 5.6KB の小さなモデルによる変換で、よく間違える）。
- 合成の速さは実時間の約 2 倍（4.5 秒の音声に 2.1 秒）。
- 声は awa-tts の 2KB モデルによるもので、Open JTalk の埋め込み音声（`voice`）とは別の声・音質になる。
- 終わると、ログに 1 行出る（`events on` なら `playback` イベントも届く）。`underruns` は、合成が間に合わず音が途切れた回数。
  ```
  I (10887) EMUBT: [TX] say done: 4.5 s of speech, synthesized in 2.1 s, underruns 0 (stack free 6672, heap min 40776)
  ```

## 埋め込み音声の作り直し
Open JTalk で合成し、前後の無音を削って、最大音量の 70% に揃えてから生データにする（Pi 上で実行）。
声のモデルは 48kHz 用なので、16kHz で出力するときは `-p 80` が必要（付けないと話す速さが遅くなる）。
```
sudo apt install open-jtalk open-jtalk-mecab-naist-jdic hts-voice-nitech-jp-atr503-m001
echo "こちらはテスト用ヘッドセットです。聞こえますか？" | open_jtalk \
  -x /var/lib/mecab/dic/open-jtalk/naist-jdic \
  -m /usr/share/hts-voice/nitech-jp-atr503-m001/nitech_jp_atr503_m001.htsvoice \
  -s 16000 -p 80 -ow voice.wav
python3 - <<'EOF'
import wave, array
w = wave.open("voice.wav"); d = array.array("h", w.readframes(w.getnframes()))
idx = [i for i, x in enumerate(d) if abs(x) > 300]
d = d[max(0, idx[0] - 800):idx[-1] + 800]
g = 0.7 * 32767 / max(abs(x) for x in d)
open("firmware/main/voice_16k.pcm", "wb").write(array.array("h", (int(x * g) for x in d)).tobytes())
EOF
```
文言を変えたら、`main.c` の `c_voice()` にある `"text"` の文字列も合わせて直す。
アプリ領域（1.5MB）の空きは残り約 31%（約 470KB）。

## メモ
- 通話の音声は、ソフトウェアで直接やりとりする方式（Voice over HCI）。広帯域（mSBC）と通常品質（CVSD）のどちらにも対応している。
- 送信のビープは、通話アプリのノイズ抑制で崩れやすい。聞き取りにくいときは `voice` か `beep ... pulse` / `sweep` を使う。
