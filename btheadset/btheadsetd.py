#!/usr/bin/env python3
"""btheadsetd - Raspberry Pi Bluetooth headset emulator control daemon.

Line based text protocol, one JSON object per response line.
Listens on:
  * USB gadget serial  (HS_SERIAL, default /dev/ttyGS0)
  * unix socket        (HS_SOCK,   default $XDG_RUNTIME_DIR/btheadset.sock)
Type 'help' for commands.
"""
import array
import json
import math
import os
import shlex
import socket
import subprocess
import sys
import termios
import time
import traceback
import wave

import dbus
import dbus.mainloop.glib
import dbus.service
from gi.repository import GLib

VERSION = "0.1"
UID = os.getuid()
RUNTIME = os.environ.get("XDG_RUNTIME_DIR", f"/run/user/{UID}")
SERIAL_DEV = os.environ.get("HS_SERIAL", "/dev/ttyGS0")
SOCK_PATH = os.environ.get("HS_SOCK", os.path.join(RUNTIME, "btheadset.sock"))
ALIAS = os.environ.get("HS_NAME", "Pi Headset")
AUTOCONNECT = os.environ.get("HS_AUTOCONNECT", "1") == "1"
RX_DEFAULT = os.environ.get("HS_RX", "1") == "1"
PAIR_AUTOSTOP = os.environ.get("HS_PAIR_AUTOSTOP", "1") == "1"
JACK_SINK = os.environ.get("HS_JACK_SINK", "")  # node.name override
SCO_ROUTE = os.environ.get("HS_SCO_ROUTE", "1") == "1"

BLUEZ = "org.bluez"
ADAPTER_IF = "org.bluez.Adapter1"
DEVICE_IF = "org.bluez.Device1"
PROPS_IF = "org.freedesktop.DBus.Properties"
OM_IF = "org.freedesktop.DBus.ObjectManager"
AGENT_PATH = "/org/btheadset/agent"
TEL = "org.pipewire.Telephony"
TEL_PATH = "/org/pipewire/Telephony"
MIC_NODE = os.environ.get("HS_MIC_NODE", "btheadset_mic")

UUID_NAMES = {
    "0000111f": "HFP-AG", "0000111e": "HFP-HF",
    "00001112": "HSP-AG", "00001108": "HSP-HS",
    "0000110a": "A2DP-Source", "0000110b": "A2DP-Sink",
    "0000110e": "AVRCP", "0000110c": "AVRCP-TG",
    "0000112f": "PBAP", "00001132": "MAP",
}

HELP = [
    "status                     adapter / connection / audio state",
    "list [all]                 paired devices (all: also unpaired known)",
    "pair on [sec]              start pairing mode (default 120s, 0=no limit)",
    "pair off                   stop pairing mode",
    "remove <addr|all>          delete pairing",
    "connect <addr>             connect to a paired phone",
    "disconnect <addr|all>      disconnect",
    "beep [hz] [sec] [vol%] [melody|pulse|sweep|tone] [bt|jack]  (default 1000 1 50 melody bt)",
    "say [bt|jack] <text>       Japanese TTS (Open JTalk) -> phone (or jack)",
    "voice [bt|jack]            fixed test phrase (same as ESP32 version)",
    "beep stop                  stop tone/playback",
    "play <wavfile> [bt|jack]   send a file",
    "rx on|off                  phone audio -> headphone jack (on) / muted (off)",
    "audio on                   open SCO audio link to phone (no call needed)",
    "dial <number> | answer | hangup | calls | dtmf <digits>   call control",
    "volume [pct]               get/set headphone jack volume",
    "name [alias]               get/set Bluetooth name",
    "events on|off              async event lines on this port",
    "echo on|off                echo typed characters (terminal use)",
    "ping | version | help",
    "prefix '#<id> ' to any command to get \"id\" back in the reply",
]


def log(*a):
    print(time.strftime("%H:%M:%S"), *a, file=sys.stderr, flush=True)


def py(v):
    """dbus -> plain python"""
    if isinstance(v, dbus.Boolean):
        return bool(v)
    if isinstance(v, (dbus.Int16, dbus.Int32, dbus.Int64, dbus.UInt16,
                      dbus.UInt32, dbus.UInt64, dbus.Byte)):
        return int(v)
    if isinstance(v, (dbus.String, dbus.ObjectPath)):
        return str(v)
    if isinstance(v, (dbus.Array, list)):
        return [py(x) for x in v]
    if isinstance(v, (dbus.Dictionary, dict)):
        return {str(k): py(x) for k, x in v.items()}
    return v


def norm_addr(a):
    a = a.strip().upper().replace("-", ":").replace("_", ":")
    if len(a) == 12 and ":" not in a:
        a = ":".join(a[i:i + 2] for i in range(0, 12, 2))
    return a


# --------------------------------------------------------------- pipewire

def pw_dump():
    try:
        out = subprocess.run(["pw-dump", "--no-colors"], capture_output=True,
                             text=True, timeout=5).stdout
        return json.loads(out) if out.strip() else []
    except Exception as e:
        log("pw-dump failed:", e)
        return []


class PW:
    def __init__(self, dump=None):
        self.dump = pw_dump() if dump is None else dump
        self.nodes, self.ports, self.links = {}, {}, {}
        for o in self.dump:
            t = o.get("type", "")
            info = o.get("info") or {}
            if t.endswith(":Node"):
                self.nodes[o["id"]] = {"id": o["id"], "props": info.get("props", {}),
                                       "state": info.get("state")}
            elif t.endswith(":Port"):
                self.ports[o["id"]] = {"id": o["id"], "props": info.get("props", {}),
                                       "dir": info.get("direction")}
            elif t.endswith(":Link"):
                self.links[o["id"]] = (info.get("output-port-id"), info.get("input-port-id"))

    def bt_nodes(self):
        """bluez audio nodes. dir: rx = phone->pi, tx = pi->phone"""
        r = []
        for n in self.nodes.values():
            p = n["props"]
            if p.get("device.api") != "bluez5":
                continue
            cls = p.get("media.class", "")
            if cls in ("Audio/Source", "Stream/Output/Audio"):
                d = "rx"
            elif cls in ("Audio/Sink", "Stream/Input/Audio"):
                d = "tx"
            else:
                continue
            prof = str(p.get("api.bluez5.profile", ""))
            r.append({"id": n["id"], "name": p.get("node.name"), "class": cls, "dir": d,
                      "kind": "a2dp" if "a2dp" in prof else "sco",
                      "address": p.get("api.bluez5.address", ""), "profile": prof,
                      "codec": p.get("api.bluez5.codec"), "state": n["state"],
                      "mute": self.node_mute(n["id"])})
        return r

    def node_mute(self, nid):
        for o in self.dump:
            if o.get("id") == nid:
                for pr in ((o.get("info") or {}).get("params") or {}).get("Props", []):
                    if "mute" in pr:
                        return bool(pr["mute"])
        return None

    def node_by_name(self, name):
        for n in self.nodes.values():
            if n["props"].get("node.name") == name:
                return n
        return None

    def jack_sink(self):
        for n in self.nodes.values():
            p = n["props"]
            if p.get("media.class") != "Audio/Sink":
                continue
            if JACK_SINK:
                if p.get("node.name") == JACK_SINK:
                    return n
            elif "Headphones" in str(p.get("alsa.card_name", "")) or \
                    "Headphones" in str(p.get("api.alsa.card.name", "")):
                return n
        return None

    def node_ports(self, node_id, direction):
        r = []
        for pt in self.ports.values():
            p = pt["props"]
            if p.get("node.id") != node_id or pt["dir"] != direction:
                continue
            if p.get("port.monitor"):
                continue
            r.append(pt)
        r.sort(key=lambda x: x["props"].get("port.id", 0))
        return r


PATTERNS = ("melody", "pulse", "sweep", "tone")


def pattern_freq(pat, base, t):
    """instantaneous frequency (0 = silent) and envelope gain at t (sec). period 1s."""
    fade = 0.005
    if pat == "pulse":                       # 250ms on / 250ms off
        u = t % 0.5
        return (base, min(1.0, min(u, 0.25 - u) / fade)) if u < 0.25 else (0, 0)
    if pat == "sweep":                       # 300 -> 3000 Hz chirp
        u = t % 1.0
        return 300.0 * 10 ** u, min(1.0, min(u, 1.0 - u) / fade)
    if pat == "melody":                      # 4 notes x (200ms + 50ms gap)
        u = t % 1.0
        k = int(u / 0.25)
        v = u - k * 0.25
        if v >= 0.2:
            return 0, 0
        return base * (1.0, 1.25, 1.5, 2.0)[k & 3], min(1.0, min(v, 0.2 - v) / fade)
    return base, 1.0


def make_tone(path, hz, sec, vol, rate=16000, pattern="melody"):
    hz = max(20.0, min(float(hz), rate / 2 - 1))
    amp = 32767 * max(0, min(vol, 100)) / 100.0
    one = array.array("h")          # 1s period (all patterns repeat every 1s)
    ph = 0.0
    for i in range(rate):
        f, g = pattern_freq(pattern, hz, i / rate)
        if f <= 0 or f >= rate / 2:
            one.append(0)
            continue
        ph += 2 * math.pi * f / rate
        one.append(int(amp * g * math.sin(ph)))
    if pattern == "tone":            # keep integer cycles so the 1s block loops cleanly
        hz = round(hz)
        one = array.array("h", (int(amp * math.sin(2 * math.pi * hz * i / rate)) for i in range(rate)))
    total = int(rate * sec)
    data = array.array("h")
    while len(data) + rate <= total:
        data.extend(one)
    data.extend(one[:total - len(data)])
    fade = min(int(rate * 0.01), len(data) // 2)
    for i in range(fade):
        g = i / fade
        data[i] = int(data[i] * g)
        data[-1 - i] = int(data[-1 - i] * g)
    with wave.open(path, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(rate)
        w.writeframes(data.tobytes())


VOICE_TEXT = "こちらはテスト用ヘッドセットです。聞こえますか？"
JTALK_DIC = "/var/lib/mecab/dic/open-jtalk/naist-jdic"
JTALK_VOICE = "/usr/share/hts-voice/nitech-jp-atr503-m001/nitech_jp_atr503_m001.htsvoice"


def tts(path, text, vol=100):
    """Japanese TTS with Open JTalk -> 16 kHz mono wav, normalized to -3 dBFS * vol%"""
    raw = path + ".raw.wav"
    r = subprocess.run(["open_jtalk", "-x", JTALK_DIC, "-m", JTALK_VOICE, "-s", "16000", "-p", "80",
                        "-ow", raw], input=text.encode(), capture_output=True, timeout=30)
    if r.returncode != 0:
        raise RuntimeError("open_jtalk failed: " + r.stderr.decode(errors="replace")[:200])
    with wave.open(raw) as w:
        d = array.array("h", w.readframes(w.getnframes()))
    os.unlink(raw)
    pk = max((abs(x) for x in d), default=0) or 1
    g = 0.7 * 32767 / pk * max(0, min(vol, 400)) / 100
    d = array.array("h", (max(-32768, min(32767, int(x * g))) for x in d))
    with wave.open(path, "wb") as w:
        w.setnchannels(1)
        w.setsampwidth(2)
        w.setframerate(16000)
        w.writeframes(d.tobytes())
    return len(d) / 16000


def sco_route_hci(dev="hci0"):
    """Broadcom/Cypress: route SCO audio over HCI instead of PCM pins."""
    try:
        r = subprocess.run(["hcitool", "-i", dev, "cmd", "0x3f", "0x1c",
                            "0x01", "0x02", "0x00", "0x01", "0x01"],
                           capture_output=True, text=True, timeout=5)
        ok = r.returncode == 0 and "01 1C FC 00" in r.stdout.replace("\n", " ")
        log("SCO->HCI route:", "ok" if ok else "FAILED", r.stdout.strip().replace("\n", " "),
            r.stderr.strip())
        return ok
    except Exception as e:
        log("SCO route error:", e)
        return False


# ------------------------------------------------------------------ agent

class Rejected(dbus.DBusException):
    _dbus_error_name = "org.bluez.Error.Rejected"


class Agent(dbus.service.Object):
    def __init__(self, bus, d):
        super().__init__(bus, AGENT_PATH)
        self.d = d

    def _allow(self, device, what):
        ok = self.d.pairing_active() or self.d.device_prop(device, "Paired")
        log(f"agent {what} {device}: {'accept' if ok else 'reject'}")
        if not ok:
            raise Rejected("not in pairing mode")

    @dbus.service.method("org.bluez.Agent1", in_signature="", out_signature="")
    def Release(self):
        log("agent released")

    @dbus.service.method("org.bluez.Agent1", in_signature="os", out_signature="")
    def AuthorizeService(self, device, uuid):
        self._allow(device, f"AuthorizeService {uuid}")

    @dbus.service.method("org.bluez.Agent1", in_signature="o", out_signature="s")
    def RequestPinCode(self, device):
        self._allow(device, "RequestPinCode")
        return "0000"

    @dbus.service.method("org.bluez.Agent1", in_signature="o", out_signature="u")
    def RequestPasskey(self, device):
        self._allow(device, "RequestPasskey")
        return dbus.UInt32(0)

    @dbus.service.method("org.bluez.Agent1", in_signature="ouq", out_signature="")
    def DisplayPasskey(self, device, passkey, entered):
        log(f"agent DisplayPasskey {device} {passkey:06d}")

    @dbus.service.method("org.bluez.Agent1", in_signature="os", out_signature="")
    def DisplayPinCode(self, device, pincode):
        log(f"agent DisplayPinCode {device} {pincode}")

    @dbus.service.method("org.bluez.Agent1", in_signature="ou", out_signature="")
    def RequestConfirmation(self, device, passkey):
        self._allow(device, f"RequestConfirmation {passkey:06d}")

    @dbus.service.method("org.bluez.Agent1", in_signature="o", out_signature="")
    def RequestAuthorization(self, device):
        self._allow(device, "RequestAuthorization")

    @dbus.service.method("org.bluez.Agent1", in_signature="", out_signature="")
    def Cancel(self):
        log("agent cancel")


# ------------------------------------------------------------- connection

class Conn:
    MAXOUT = 256 * 1024

    def __init__(self, d, fd, kind, on_close=None):
        self.d, self.fd, self.kind, self.on_close = d, fd, kind, on_close
        self.buf = b""
        self.out = b""
        self.echo = False
        self.events = False
        self.closed = False
        self.wwatch = None
        self.rwatch = GLib.io_add_watch(fd, GLib.PRIORITY_DEFAULT,
                                        GLib.IO_IN | GLib.IO_HUP | GLib.IO_ERR, self._on_in)

    def _on_in(self, fd, cond):
        if cond & GLib.IO_IN:
            try:
                data = os.read(fd, 4096)
            except BlockingIOError:
                return True
            except OSError as e:
                log(f"{self.kind} read error: {e}")
                self.rwatch = None
                self.close()
                return False
            if data:
                self._feed(data)
                return True
        self.rwatch = None
        self.close()
        return False

    def _feed(self, data):
        for b in data:
            if b in (10, 13):
                if self.echo:
                    self._raw(b"\r\n")
                line = self.buf.decode("utf-8", "replace").strip()
                self.buf = b""
                if line:
                    self.d.handle(self, line)
            elif b in (8, 127):
                if self.buf:
                    self.buf = self.buf[:-1]
                    if self.echo:
                        self._raw(b"\b \b")
            elif b >= 32 or b == 9:
                if len(self.buf) < 4096:
                    self.buf += bytes([b])
                    if self.echo:
                        self._raw(bytes([b]))

    def send(self, obj):
        self._raw((json.dumps(obj, ensure_ascii=False) + "\r\n").encode())

    def _raw(self, data):
        if self.closed:
            return
        self.out += data
        if len(self.out) > self.MAXOUT:  # nobody reading: drop
            self.out = b""
        self._flush()

    def _flush(self):
        if self.closed:
            return
        try:
            while self.out:
                n = os.write(self.fd, self.out)
                self.out = self.out[n:]
        except BlockingIOError:
            pass
        except OSError as e:
            log(f"{self.kind} write error: {e}")
            self.close()
            return
        if self.out and self.wwatch is None:
            self.wwatch = GLib.io_add_watch(self.fd, GLib.PRIORITY_DEFAULT, GLib.IO_OUT, self._on_out)

    def _on_out(self, fd, cond):
        self.wwatch = None
        self._flush()
        return False

    def close(self):
        if self.closed:
            return
        self.closed = True
        for w in (self.rwatch, self.wwatch):
            if w is not None:
                GLib.source_remove(w)
        self.rwatch = self.wwatch = None
        try:
            os.close(self.fd)
        except OSError:
            pass
        if self.on_close:
            self.on_close(self)


# ----------------------------------------------------------------- daemon

class Daemon:
    def __init__(self):
        dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
        self.bus = dbus.SystemBus()
        self.agent = Agent(self.bus, self)
        self.clients = set()
        self.serial = None
        self.pair_until = None   # None=off, 0=unlimited, else epoch
        self.pair_timer = None
        self.rx = RX_DEFAULT
        self.rx_links = set()
        self.player = None       # (pid, info)
        self.sco_ok = None
        self.autoconnected = False
        self._sbus = None
        self.cmds = {
            "help": self.c_help, "ping": self.c_ping, "version": self.c_ping,
            "status": self.c_status, "list": self.c_list, "pair": self.c_pair,
            "remove": self.c_remove, "unpair": self.c_remove,
            "connect": self.c_connect, "disconnect": self.c_disconnect,
            "beep": self.c_beep, "play": self.c_play, "say": self.c_say, "voice": self.c_voice, "stop": self.c_stop,
            "rx": self.c_rx, "volume": self.c_volume, "name": self.c_name,
            "events": self.c_events, "echo": self.c_echo,
            "audio": self.c_audio, "dial": self.c_dial, "answer": self.c_answer,
            "hangup": self.c_hangup, "calls": self.c_calls, "dtmf": self.c_dtmf,
        }

        self.bus.add_signal_receiver(self.on_props, dbus_interface=PROPS_IF,
                                     signal_name="PropertiesChanged", bus_name=BLUEZ,
                                     path_keyword="path")
        self.bus.add_signal_receiver(self.on_removed, dbus_interface=OM_IF,
                                     signal_name="InterfacesRemoved", bus_name=BLUEZ)
        self.bus.add_signal_receiver(self.on_added, dbus_interface=OM_IF,
                                     signal_name="InterfacesAdded", bus_name=BLUEZ)
        self.bus.watch_name_owner(BLUEZ, self.on_bluez_owner)

        self.open_socket()
        self.open_serial()
        GLib.timeout_add_seconds(2, self.rx_tick)
        GLib.timeout_add_seconds(1, self._audio_init)

    def _audio_init(self):
        try:
            pw = PW()
            self.ensure_mic(pw)
            self.ensure_default_sink(pw)
        except Exception as e:
            log("audio init:", e)
        return False

    # ---------------------------------------------------------- bluez helpers
    def objects(self):
        om = dbus.Interface(self.bus.get_object(BLUEZ, "/"), OM_IF)
        return om.GetManagedObjects()

    def adapter_path(self, objs=None):
        for p, ifs in (objs or self.objects()).items():
            if ADAPTER_IF in ifs:
                return p
        return None

    def props(self, path):
        return dbus.Interface(self.bus.get_object(BLUEZ, path), PROPS_IF)

    def set_adapter(self, name, value):
        p = self.adapter_path()
        if not p:
            raise RuntimeError("no bluetooth adapter")
        self.props(p).Set(ADAPTER_IF, name, value)

    def adapter(self):
        objs = self.objects()
        p = self.adapter_path(objs)
        if not p:
            return None, objs
        return objs[p][ADAPTER_IF], objs

    def device_prop(self, path, name):
        try:
            return bool(self.props(path).Get(DEVICE_IF, name))
        except dbus.DBusException:
            return False

    def devices(self, objs=None):
        objs = objs or self.objects()
        r = []
        for path, ifs in objs.items():
            d = ifs.get(DEVICE_IF)
            if d is None:
                continue
            r.append(self.dev_info(path, d))
        r.sort(key=lambda x: (not x["connected"], not x["paired"], x["name"]))
        return r

    def dev_info(self, path, d):
        uu = [UUID_NAMES.get(str(u)[:8]) for u in d.get("UUIDs", [])]
        return {"address": str(d.get("Address", "")),
                "name": str(d.get("Alias", d.get("Name", ""))),
                "paired": bool(d.get("Paired", False)),
                "bonded": bool(d.get("Bonded", False)),
                "trusted": bool(d.get("Trusted", False)),
                "connected": bool(d.get("Connected", False)),
                "rssi": int(d["RSSI"]) if "RSSI" in d else None,
                "profiles": [u for u in uu if u],
                "path": str(path)}

    def device_path(self, addr):
        addr = norm_addr(addr)
        for path, ifs in self.objects().items():
            d = ifs.get(DEVICE_IF)
            if d and str(d.get("Address", "")).upper() == addr:
                return path
        raise RuntimeError(f"unknown device {addr}")

    def pairing_active(self):
        if self.pair_until is None:
            return False
        return self.pair_until == 0 or time.time() < self.pair_until

    # ---------------------------------------------------------- bluez events
    def on_bluez_owner(self, owner):
        if owner:
            log("bluetoothd is up:", owner)
            GLib.timeout_add(500, self.setup_bluez)
        else:
            log("bluetoothd went away")

    def setup_bluez(self):
        try:
            am = dbus.Interface(self.bus.get_object(BLUEZ, "/org/bluez"), "org.bluez.AgentManager1")
            try:
                am.UnregisterAgent(AGENT_PATH)
            except dbus.DBusException:
                pass
            am.RegisterAgent(AGENT_PATH, "NoInputNoOutput")
            am.RequestDefaultAgent(AGENT_PATH)
            log("agent registered")
            ad, _ = self.adapter()
            if ad is None:
                log("no adapter yet (rfkill?) - retry in 3s")
                GLib.timeout_add_seconds(3, self.setup_bluez)
                return False
            if str(ad.get("Alias", "")) != ALIAS and str(ad.get("Alias", "")) in ("", str(ad.get("Name", ""))):
                self.set_adapter("Alias", dbus.String(ALIAS))
            if not bool(ad.get("Powered")):
                self.set_adapter("Powered", dbus.Boolean(True))
            elif SCO_ROUTE:
                self.sco_ok = sco_route_hci()
            if not self.pairing_active():
                self.set_adapter("Discoverable", dbus.Boolean(False))
                self.set_adapter("Pairable", dbus.Boolean(False))
            if AUTOCONNECT and not self.autoconnected:
                self.autoconnected = True
                GLib.timeout_add_seconds(2, self.autoconnect)
        except Exception as e:
            log("setup_bluez error:", e)
            GLib.timeout_add_seconds(3, self.setup_bluez)
        return False

    def autoconnect(self):
        todo = [d for d in self.devices() if d["paired"] and not d["connected"]]

        def step():
            if not todo:
                return
            d = todo.pop(0)
            log("autoconnect", d["address"], d["name"])
            dev = dbus.Interface(self.bus.get_object(BLUEZ, d["path"]), DEVICE_IF)
            dev.Connect(timeout=30, reply_handler=lambda: (log("autoconnected", d["address"]), step()),
                        error_handler=lambda e: (log("autoconnect failed", d["address"], e), step()))
        step()
        return False

    def on_props(self, iface, changed, invalidated, path=None):
        changed = py(changed)
        if iface == ADAPTER_IF:
            if changed.get("Powered") is True and SCO_ROUTE:
                GLib.timeout_add(300, lambda: (setattr(self, "sco_ok", sco_route_hci()), False)[1])
            self.event("adapter", **changed)
        elif iface == DEVICE_IF:
            keys = {k: v for k, v in changed.items() if k in ("Connected", "Paired", "Trusted", "Alias")}
            if not keys:
                return
            addr = path.rsplit("dev_", 1)[-1].replace("_", ":") if path else ""
            if changed.get("Paired") is True:
                log("paired", addr)
                try:
                    self.props(path).Set(DEVICE_IF, "Trusted", dbus.Boolean(True))
                except dbus.DBusException as e:
                    log("set trusted failed:", e)
                if PAIR_AUTOSTOP and self.pairing_active():
                    self.pair_off()
            if "Connected" in changed:
                log("connected" if changed["Connected"] else "disconnected", addr)
            self.event("device", address=addr, **keys)
        elif iface == "org.bluez.MediaTransport1" and "State" in changed:
            self.event("a2dp", path=path, state=changed["State"])

    def on_added(self, path, ifs):
        ifs = py(ifs)
        if ADAPTER_IF in ifs:
            log("adapter added")
            GLib.timeout_add(500, self.setup_bluez)

    def on_removed(self, path, ifs):
        if DEVICE_IF in ifs:
            self.event("device", address=str(path).rsplit("dev_", 1)[-1].replace("_", ":"), removed=True)

    def event(self, kind, **kw):
        msg = {"event": kind, "t": round(time.time(), 3)}
        msg.update(kw)
        for c in list(self.clients):
            if c.events:
                c.send(msg)

    # ---------------------------------------------------------- pairing mode
    def pair_on(self, sec):
        self.set_adapter("Powered", dbus.Boolean(True))
        self.set_adapter("Pairable", dbus.Boolean(True))
        self.set_adapter("PairableTimeout", dbus.UInt32(0))
        self.set_adapter("DiscoverableTimeout", dbus.UInt32(sec))
        self.set_adapter("Discoverable", dbus.Boolean(True))
        if self.pair_timer:
            GLib.source_remove(self.pair_timer)
            self.pair_timer = None
        self.pair_until = 0 if sec == 0 else time.time() + sec
        if sec:
            self.pair_timer = GLib.timeout_add_seconds(sec, self._pair_expire)
        log(f"pairing mode on ({sec or 'unlimited'}s)")
        self.event("pairing", active=True, timeout=sec)

    def _pair_expire(self):
        self.pair_timer = None
        self.pair_off()
        return False

    def pair_off(self):
        if self.pair_timer:
            GLib.source_remove(self.pair_timer)
            self.pair_timer = None
        self.pair_until = None
        try:
            self.set_adapter("Discoverable", dbus.Boolean(False))
            self.set_adapter("Pairable", dbus.Boolean(False))
        except Exception as e:
            log("pair_off:", e)
        log("pairing mode off")
        self.event("pairing", active=False)

    # ---------------------------------------------------------------- audio
    def ensure_mic(self, pw=None):
        pw = pw or PW()
        if pw.node_by_name(MIC_NODE):
            return True
        subprocess.run(["pw-cli", "create-node", "adapter",
                        "{ factory.name=support.null-audio-sink node.name=%s "
                        "node.description=\"BT headset mic (to phone)\" media.class=Audio/Duplex "
                        "audio.position=[MONO] object.linger=true priority.session=3000 }" % MIC_NODE],
                       capture_output=True, timeout=5)
        log("created virtual mic", MIC_NODE)
        return False

    def ensure_default_sink(self, pw=None):
        pw = pw or PW()
        sink = pw.jack_sink()
        if sink:
            subprocess.run(["wpctl", "set-default", str(sink["id"])], capture_output=True, timeout=5)

    def tx_ready(self, pw=None):
        pw = pw or PW()
        return any(n["dir"] == "tx" and n["kind"] == "sco" for n in pw.bt_nodes())

    def play_file(self, path, target, info, cleanup=False):
        pw = PW()
        if target == "jack":
            n = pw.jack_sink()
            if not n:
                raise RuntimeError("headphone sink not found")
            node = n["props"]["node.name"]
        else:
            self.ensure_mic(pw)
            node = MIC_NODE
        self.stop_player()
        proc = subprocess.Popen(["pw-play", "--target", str(node), path],
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        info = dict(info, target=node, started=round(time.time(), 3))
        self.player = (proc, info)

        def done(pid, status):
            if self.player and self.player[0].pid == pid:
                self.player = None
            if cleanup:
                try:
                    os.unlink(path)
                except OSError:
                    pass
            self.event("playback", done=True, **info)
        GLib.child_watch_add(GLib.PRIORITY_DEFAULT, proc.pid, done)
        return info

    def with_tx(self, reply, fn):
        """run fn() once the SCO uplink exists; activate it via telephony if needed"""
        if self.tx_ready():
            reply(fn())
            return
        try:
            self.tel_activate()
        except Exception as e:
            log("activate:", e)
        t0 = time.time()

        def poll():
            if self.tx_ready():
                try:
                    reply(fn())
                except Exception as e:
                    reply({"ok": False, "error": str(e)})
                return False
            if time.time() - t0 > 5:
                reply({"ok": False, "error": "no SCO audio link to phone (connect HFP / start a call)"})
                return False
            return True
        GLib.timeout_add(250, poll)

    def stop_player(self):
        if self.player:
            try:
                self.player[0].terminate()
            except Exception:
                pass
            self.player = None
            return True
        return False

    def rx_tick(self):
        try:
            pw = PW()
            if not pw.node_by_name(MIC_NODE):
                self.ensure_mic(pw)
            self.rx_apply(pw)
        except Exception as e:
            log("rx_tick:", e)
        return True

    def rx_apply(self, pw):
        """rx on: phone audio audible on the jack; off: muted"""
        for n in pw.bt_nodes():
            if n["dir"] != "rx":
                continue
            if n["mute"] is not None and n["mute"] == (not self.rx):
                continue
            subprocess.run(["wpctl", "set-mute", str(n["id"]), "0" if self.rx else "1"],
                           capture_output=True, timeout=5)
            if n["class"] == "Audio/Source" and self.rx:
                self.rx_link(pw, n)

    def rx_link(self, pw, n):
        sink = pw.jack_sink()
        if not sink:
            return
        ins = pw.node_ports(sink["id"], "input")
        outs = pw.node_ports(n["id"], "output")
        existing = set(pw.links.values())
        for idx, o in enumerate(outs):
            for i in (ins if len(outs) == 1 else ins[idx:idx + 1]):
                if (o["id"], i["id"]) not in existing:
                    subprocess.run(["pw-link", f'{n["name"]}:{o["props"].get("port.name")}',
                                    f'{sink["props"]["node.name"]}:{i["props"].get("port.name")}'],
                                   capture_output=True, timeout=5)

    def audio_info(self):
        pw = PW()
        sink = pw.jack_sink()
        nodes = pw.bt_nodes()
        return {
            "bt_nodes": nodes,
            "sco": any(n["kind"] == "sco" for n in nodes),
            "a2dp": any(n["kind"] == "a2dp" for n in nodes),
            "tx_ready": any(n["dir"] == "tx" and n["kind"] == "sco" for n in nodes),
            "mic_node": MIC_NODE if pw.node_by_name(MIC_NODE) else None,
            "jack_sink": sink["props"].get("node.name") if sink else None,
            "jack_state": sink["state"] if sink else None,
            "rx": self.rx,
            "playing": self.player[1] if self.player else None,
            "sco_route_hci": self.sco_ok,
        }

    # ------------------------------------------------------------ telephony
    def sbus(self):
        if self._sbus is None:
            self._sbus = dbus.SessionBus()
        return self._sbus

    def tel_objects(self):
        om = dbus.Interface(self.sbus().get_object(TEL, TEL_PATH), OM_IF)
        return py(om.GetManagedObjects())

    def tel_info(self):
        ags, calls = [], []
        try:
            objs = self.tel_objects()
        except dbus.DBusException as e:
            return {"available": False, "error": e.get_dbus_message()}
        for path, ifs in sorted(objs.items()):
            if TEL + ".AudioGateway1" in ifs:
                t = ifs.get(TEL + ".AudioGatewayTransport1", {})
                ags.append({"path": path, "address": ifs[TEL + ".AudioGateway1"].get("Address"),
                            "sco_state": t.get("State"), "codec": {1: "CVSD", 2: "mSBC", 3: "LC3-SWB"}.get(t.get("Codec"), t.get("Codec"))})
            if TEL + ".Call1" in ifs:
                c = dict(ifs[TEL + ".Call1"])
                c["path"] = path
                calls.append(c)
        return {"available": True, "ag": ags, "calls": calls}

    def tel_ag(self, addr=None):
        ags = self.tel_info().get("ag", [])
        if addr:
            ags = [a for a in ags if str(a["address"]).upper() == norm_addr(addr)]
        if not ags:
            raise RuntimeError("no HFP audio gateway (phone not connected via HFP)")
        return ags[0]["path"]

    def tel_call(self, path, iface, method, *args):
        obj = self.sbus().get_object(TEL, path)
        return getattr(dbus.Interface(obj, iface), method)(*args)

    def tel_activate(self, addr=None):
        self.tel_call(self.tel_ag(addr), TEL + ".AudioGatewayTransport1", "Activate")

    # ------------------------------------------------------------- commands
    def handle(self, conn, line):
        rid = None
        try:
            args = shlex.split(line)
        except ValueError as e:
            conn.send({"ok": False, "error": f"parse error: {e}"})
            return
        if args and args[0].startswith("#"):
            rid = args.pop(0)[1:]
        if not args:
            return
        cmd = args[0].lower()

        def reply(obj):
            out = {"ok": obj.pop("ok", True), "cmd": cmd}
            if rid is not None:
                out["id"] = rid
            out.update(obj)
            conn.send(out)

        fn = self.cmds.get(cmd)
        if not fn:
            reply({"ok": False, "error": f"unknown command '{cmd}' (try help)"})
            return
        try:
            r = fn(conn, args[1:], reply)
            if r is not None:
                reply(r)
        except dbus.DBusException as e:
            reply({"ok": False, "error": e.get_dbus_message() or e.get_dbus_name()})
        except Exception as e:
            log("command error:", traceback.format_exc())
            reply({"ok": False, "error": str(e)})

    def c_help(self, c, a, r):
        return {"help": HELP}

    def c_ping(self, c, a, r):
        return {"version": VERSION, "time": round(time.time(), 3)}

    def c_status(self, c, a, r):
        ad, objs = self.adapter()
        if ad is None:
            adapter = {"present": False}
        else:
            adapter = {"present": True, "address": str(ad.get("Address")),
                       "name": str(ad.get("Alias")), "powered": bool(ad.get("Powered")),
                       "discoverable": bool(ad.get("Discoverable")),
                       "pairable": bool(ad.get("Pairable")),
                       "class": "0x%06x" % int(ad.get("Class", 0))}
        pairing = {"active": self.pairing_active()}
        if self.pairing_active():
            pairing["remaining"] = None if self.pair_until == 0 else int(self.pair_until - time.time())
        devs = [d for d in self.devices(objs) if d["connected"]] if ad is not None else []
        res = {"adapter": adapter, "pairing": pairing, "connected": devs, "audio": self.audio_info(),
               "telephony": self.tel_info()}
        try:
            t = subprocess.run(["vcgencmd", "get_throttled"], capture_output=True, text=True,
                               timeout=3).stdout.strip().split("=")[-1]
            v = int(t, 16)
            res["power"] = {"throttled": t, "undervoltage_now": bool(v & 1),
                            "undervoltage_seen": bool(v & 0x10000)}
        except Exception:
            pass
        return res

    def c_list(self, c, a, r):
        devs = self.devices()
        if not (a and a[0] == "all"):
            devs = [d for d in devs if d["paired"] or d["bonded"]]
        return {"devices": devs}

    def c_pair(self, c, a, r):
        if not a or a[0] in ("on", "start"):
            sec = int(a[1]) if len(a) > 1 else 120
            self.pair_on(sec)
            return {"pairing": True, "timeout": sec}
        if a[0] in ("off", "stop"):
            self.pair_off()
            return {"pairing": False}
        if a[0] == "status":
            return {"pairing": self.pairing_active()}
        raise RuntimeError("usage: pair on [sec] | pair off")

    def c_remove(self, c, a, r):
        if not a:
            raise RuntimeError("usage: remove <addr|all>")
        ap = self.adapter_path()
        adp = dbus.Interface(self.bus.get_object(BLUEZ, ap), ADAPTER_IF)
        if a[0] == "all":
            targets = [d for d in self.devices()]
        else:
            p = self.device_path(a[0])
            targets = [{"path": p, "address": norm_addr(a[0])}]
        for d in targets:
            adp.RemoveDevice(dbus.ObjectPath(d["path"]))
        return {"removed": [d["address"] for d in targets]}

    def c_connect(self, c, a, r):
        if not a:
            raise RuntimeError("usage: connect <addr>")
        p = self.device_path(a[0])
        dev = dbus.Interface(self.bus.get_object(BLUEZ, p), DEVICE_IF)
        dev.Connect(timeout=30,
                    reply_handler=lambda: r({"connected": norm_addr(a[0])}),
                    error_handler=lambda e: r({"ok": False, "error": e.get_dbus_message() or str(e)}))
        return None

    def c_disconnect(self, c, a, r):
        if not a:
            raise RuntimeError("usage: disconnect <addr|all>")
        if a[0] == "all":
            paths = [d["path"] for d in self.devices() if d["connected"]]
        else:
            paths = [self.device_path(a[0])]
        for p in paths:
            dbus.Interface(self.bus.get_object(BLUEZ, p), DEVICE_IF).Disconnect()
        return {"disconnected": len(paths)}

    def c_beep(self, c, a, r):
        if a and a[0] == "stop":
            return {"stopped": self.stop_player()}
        nums, pattern, target = [], "melody", "bt"
        for x in a:
            if x in PATTERNS:
                pattern = x
            elif x in ("bt", "jack") or ":" in x:
                target = x
            else:
                nums.append(float(x))
        hz, sec, vol = (nums + [1000.0, 1.0, 50.0][len(nums):])[:3]
        if not (0 < sec <= 3600):
            raise RuntimeError("sec must be 0..3600")
        path = os.path.join(RUNTIME, f"btheadset-beep-{os.getpid()}-{time.time_ns()}.wav")
        make_tone(path, hz, sec, vol, pattern=pattern)
        meta = {"type": "beep", "pattern": pattern, "hz": hz, "sec": sec, "vol": vol}

        def go():
            return {"playing": self.play_file(path, target, meta, cleanup=True)}
        if target == "jack":
            return go()
        self.with_tx(r, go)
        return None

    def c_say(self, c, a, r, text=None):
        target = "bt"
        args = list(a)
        if args and args[0] in ("bt", "jack"):
            target = args.pop(0)
        text = text or " ".join(args)
        if not text:
            raise RuntimeError("usage: say [bt|jack] <text>")
        path = os.path.join(RUNTIME, f"btheadset-say-{os.getpid()}-{time.time_ns()}.wav")
        sec = tts(path, text)
        meta = {"type": "say", "text": text, "sec": round(sec, 2)}

        def go():
            return {"playing": self.play_file(path, target, meta, cleanup=True)}
        if target == "jack":
            return go()
        self.with_tx(r, go)
        return None

    def c_voice(self, c, a, r):
        return self.c_say(c, [x for x in a if x in ("bt", "jack")], r, text=VOICE_TEXT)

    def c_play(self, c, a, r):
        if not a:
            raise RuntimeError("usage: play <file> [bt|jack]")
        if not os.path.isfile(a[0]):
            raise RuntimeError(f"no such file {a[0]}")
        target = a[1] if len(a) > 1 else "bt"

        def go():
            return {"playing": self.play_file(a[0], target, {"type": "file", "file": a[0]})}
        if target == "jack":
            return go()
        self.with_tx(r, go)
        return None

    def c_stop(self, c, a, r):
        return {"stopped": self.stop_player()}

    def c_rx(self, c, a, r):
        if a and a[0] in ("on", "off"):
            self.rx = a[0] == "on"
            self.rx_apply(PW())
        return {"rx": self.rx}

    def c_audio(self, c, a, r):
        if not a or a[0] != "on":
            raise RuntimeError("usage: audio on [addr]")
        if self.tx_ready():
            return {"sco": "already active"}
        self.with_tx(r, lambda: {"sco": "active"})
        return None

    def c_dial(self, c, a, r):
        if not a:
            raise RuntimeError("usage: dial <number>")
        self.tel_call(self.tel_ag(), TEL + ".AudioGateway1", "Dial", a[0])
        return {"dialing": a[0]}

    def c_answer(self, c, a, r):
        calls = [x for x in self.tel_info().get("calls", []) if x.get("State") in ("incoming", "waiting")]
        if not calls:
            raise RuntimeError("no incoming call")
        self.tel_call(calls[0]["path"], TEL + ".Call1", "Answer")
        return {"answered": calls[0].get("LineIdentification")}

    def c_hangup(self, c, a, r):
        self.tel_call(self.tel_ag(), TEL + ".AudioGateway1", "HangupAll")
        return {"hangup": True}

    def c_calls(self, c, a, r):
        return {"telephony": self.tel_info()}

    def c_dtmf(self, c, a, r):
        if not a:
            raise RuntimeError("usage: dtmf <digits>")
        self.tel_call(self.tel_ag(), TEL + ".AudioGateway1", "SendTones", a[0])
        return {"dtmf": a[0]}

    def c_volume(self, c, a, r):
        sink = PW().jack_sink()
        if not sink:
            raise RuntimeError("headphone sink not found")
        sid = str(sink["id"])
        if a:
            pct = max(0.0, min(float(a[0]), 150.0))
            subprocess.run(["wpctl", "set-mute", sid, "0"], timeout=5)
            subprocess.run(["wpctl", "set-volume", sid, f"{pct / 100:.2f}"], timeout=5, check=True)
        out = subprocess.run(["wpctl", "get-volume", sid], capture_output=True, text=True,
                             timeout=5).stdout.strip()
        parts = out.split()
        vol = round(float(parts[1]) * 100) if len(parts) > 1 else None
        return {"volume": vol, "muted": "MUTED" in out}

    def c_name(self, c, a, r):
        if a:
            self.set_adapter("Alias", dbus.String(" ".join(a)))
        ad, _ = self.adapter()
        return {"name": str(ad.get("Alias")) if ad else None}

    def c_events(self, c, a, r):
        if a:
            c.events = a[0] == "on"
        return {"events": c.events}

    def c_echo(self, c, a, r):
        if a:
            c.echo = a[0] == "on"
        return {"echo": c.echo}

    # ----------------------------------------------------------- transports
    def open_socket(self):
        try:
            os.unlink(SOCK_PATH)
        except FileNotFoundError:
            pass
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s.bind(SOCK_PATH)
        os.chmod(SOCK_PATH, 0o660)
        s.listen(8)
        s.setblocking(False)
        self.lsock = s

        def accept(fd, cond):
            try:
                cs, _ = s.accept()
            except BlockingIOError:
                return True
            cs.setblocking(False)
            fdn = cs.detach()
            self.clients.add(Conn(self, fdn, "sock", self.clients.discard))
            return True
        GLib.io_add_watch(s.fileno(), GLib.PRIORITY_DEFAULT, GLib.IO_IN, accept)
        log("listening on", SOCK_PATH)

    def open_serial(self):
        if not os.path.exists(SERIAL_DEV):
            GLib.timeout_add_seconds(3, self._retry_serial)
            return
        try:
            fd = os.open(SERIAL_DEV, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
            at = termios.tcgetattr(fd)
            at[0] = 0                                     # iflag
            at[1] = 0                                     # oflag
            at[2] = (at[2] | termios.CLOCAL | termios.CREAD | termios.CS8) & ~termios.HUPCL
            at[3] = 0                                     # lflag (raw, no echo)
            at[6][termios.VMIN] = 1
            at[6][termios.VTIME] = 0
            termios.tcsetattr(fd, termios.TCSANOW, at)
        except OSError as e:
            log("serial open failed:", e)
            GLib.timeout_add_seconds(3, self._retry_serial)
            return

        def closed(conn):
            self.clients.discard(conn)
            self.serial = None
            log("serial closed; reopen in 2s")
            GLib.timeout_add_seconds(2, self._retry_serial)
        self.serial = Conn(self, fd, "serial", closed)
        self.clients.add(self.serial)
        log("serial open", SERIAL_DEV)

    def _retry_serial(self):
        if self.serial is None:
            self.open_serial()
        return False


def main():
    d = Daemon()
    loop = GLib.MainLoop()
    log(f"btheadsetd {VERSION} started")
    try:
        loop.run()
    except KeyboardInterrupt:
        pass
    finally:
        d.stop_player()
        try:
            os.unlink(SOCK_PATH)
        except OSError:
            pass


if __name__ == "__main__":
    main()
