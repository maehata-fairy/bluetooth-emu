# Raspberry Pi 4 版 — 構築手順

Pi 4 をスマホ用の Bluetooth ヘッドセット「Pi Headset」にし、USB-C で接続した PC から操作できるようにする。
操作方法とコマンド一覧は [トップの README](../README.md) を参照。

## 構成
```
PC ──USB-C──> Pi 4（USB 機器として見える。CDC-ACM ×2：コマンド用 / ログインコンソール）
                ├ btheadsetd（制御デーモン。BlueZ を D-Bus で操作）
                └ PipeWire / WirePlumber（ヘッドセット側の役割）
                     ├ 送信：beep / say / play → 仮想マイク btheadset_mic → スマホ
                     └ 受信：スマホの音声 → イヤホンジャック
```

| ファイル | 内容 |
|---|---|
| `btheadsetd.py` | 制御デーモン（systemd：`btheadsetd.service`、ユーザー権限で動く） |
| `hsctl` | Pi 上で使うクライアント（Unix ソケット経由。シリアルを使わずに試せる） |
| `setup.sh` | インストーラー（root で実行） |
| `system/usb-gadget.sh`, `system/btheadset-usb-gadget.service` | USB ガジェット（CDC-ACM ×2）の作成 |
| `user-config/wireplumber-80-btheadset.conf` | WirePlumber：ヘッドセット側の役割（HFP/HSP HF + A2DP sink）、seat 監視の無効化 |
| `user-config/pipewire-80-btheadset.conf` | PipeWire：仮想マイク `btheadset_mic`（スマホへの送信元） |

## 前提
- Raspberry Pi 4 Model B、Raspberry Pi OS（Debian 13 trixie ベース）
- PipeWire / WirePlumber / BlueZ（標準で入っている）
- sudo できるユーザー（以下の例では `kenta`）

## 手順

### 1. パッケージ
```
sudo apt install python3-dbus python3-gi bluez open-jtalk open-jtalk-mecab-naist-jdic hts-voice-nitech-jp-atr503-m001
```
`open-jtalk` 一式は `say` / `voice` コマンドで使う。

### 2. PipeWire / WirePlumber の設定（デーモンを動かすユーザーで実行）
```
mkdir -p ~/.config/wireplumber/wireplumber.conf.d ~/.config/pipewire/pipewire.conf.d
cp user-config/wireplumber-80-btheadset.conf ~/.config/wireplumber/wireplumber.conf.d/80-btheadset.conf
cp user-config/pipewire-80-btheadset.conf    ~/.config/pipewire/pipewire.conf.d/80-btheadset.conf
systemctl --user restart pipewire wireplumber
```

### 3. インストーラー
```
sudo ./setup.sh
```
次の作業をまとめて行う。
- `/boot/firmware/config.txt` に `dtoverlay=dwc2,dr_mode=peripheral` を追加する（USB-C を USB 機器側にする）。元のファイルは `config.txt.bak-btheadset` に保存する。
- USB ガジェットのサービスを入れる（`/usr/local/sbin/btheadset-usb-gadget`）。
- `/etc/bluetooth/main.conf` に名前「Pi Headset」、機器の種類（Class）`0x240404`（ヘッドセット）などを設定する。元のファイルは `main.conf.bak-btheadset` に保存する。
- Bluetooth のブロック（rfkill）を解除し、起動時にも毎回解除する。保存されていた「ブロック」状態が起動時に戻されて、Bluetooth の電源が入らなくなるのを防ぐ。
- ユーザーのセッションを、ログインしていなくても動かす（linger）。PipeWire を常に動かすため。
- `btheadsetd.service` を入れて有効にする（`User=` は `sudo` を実行したユーザー）。

### 4. 再起動
```
sudo reboot
```
USB デバイスモードは再起動後に有効になる。Pi の USB-C を PC につなぐと、PC に COM ポートが 2 つ出る（1 つ目がコマンド用）。

### 5. 動作確認
```
./hsctl status          # "powered": true、"class": "0x...0404" になっていること
./hsctl pair on 120     # スマホの Bluetooth 設定から「Pi Headset」をペアリング
./hsctl say jack テストです   # イヤホンジャックから音声が出れば、音声まわりは正常
```

## 更新するとき
- `btheadsetd.py` を変えたとき：`sudo systemctl restart btheadsetd`
- `user-config/` を変えたとき：手順 2 のコピーと再起動をやり直す
- `setup.sh` は何度実行してもよい（設定は重複して書き込まれない）

## 給電
PC の USB だけで給電する場合は電力が足りないことがある。
`status` の `power.undervoltage_now` / `power.undervoltage_seen` が `true` なら電力不足。
足りない場合は、USB-C の電源・データ分岐アダプタを使って、Pi の電源を別に取る。

## ログとトラブルシューティング
```
journalctl -u btheadsetd -f          # デーモンのログ
wpctl status                          # PipeWire のノードとリンク
busctl --user tree org.pipewire.Telephony   # 通話操作 API（HFP 接続中に ag1 が現れる）
```
| 症状 | 確認すること |
|---|---|
| `pair on` が `Failed` になる | `rfkill list bluetooth` でブロックされていないか |
| 通話の音声ノードが出てこない | スマホ側で通話または Meet を開始する（通話の音声経路は、そのときだけ作られる） |
| スマホに自分の声やイヤホンジャックの音が返る | `btheadset_mic` があるか（`wpctl status`）。なければ手順 2 をやり直す |
| PC にシリアルポートが出ない | `ls /sys/class/udc` が空でないか、`config.txt` の `dwc2` の行、`systemctl status btheadset-usb-gadget` |

- Pi 内蔵の Bluetooth チップは、通話の音声（SCO）を初期設定で専用ピンに流す。デーモンが起動時と電源投入時に、HCI 経由へ切り替えるコマンドを送っている（`status` の `audio.sco_route_hci`）。
- 音質は通常品質（CVSD、8kHz）に固定している（`bluez5.enable-msbc = false`）。
