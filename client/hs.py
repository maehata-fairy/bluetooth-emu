#!/usr/bin/env python3
"""USB serial client for the BT headset emulators (Raspberry Pi / ESP32).

Both devices speak the same line protocol: one command per line, one JSON reply line.

  pip install pyserial
  python hs.py status                    # auto-detect (Pi gadget 1d6b:0104, or CH340/CP210x/FTDI)
  python hs.py -p /dev/ttyACM0 pair on   # Pi   (Windows: COMx, mac: /dev/cu.usbmodem*)
  python hs.py -p /dev/ttyUSB0 beep      # ESP32
  python hs.py                           # interactive
  python hs.py -e                        # stream events (and ESP32 log lines)
"""
import argparse, json, os, shlex, sys, time

import serial
from serial.tools import list_ports

VID, PID = 0x1D6B, 0x0104
ESP_VIDS = {0x1A86, 0x10C4, 0x0403}   # CH340 / CP210x / FTDI (ESP32 boards)
SAY_MAX = 10                          # ESP32 `say`: longest text, in characters


def is_pi(port):
    real = os.path.realpath(port)
    return any(p.vid == VID and p.pid == PID and os.path.realpath(p.device) == real
               for p in list_ports.comports())


def check_say(line):
    """ESP32 only: its on-board speech synthesis is reliable only for short hiragana text.
    Returns the command line to send; raises ValueError if the text is not acceptable."""
    words = line.split()
    if not words or words[0].lower() != "say":
        return line
    opts = []
    rest = words[1:]
    while rest and rest[0] in ("bt", "test"):
        opts.append(rest.pop(0))
    text = " ".join(rest).strip("'\"")
    if not text:
        raise ValueError("usage: say [test] <hiragana>")
    bad = sorted({c for c in text if not ("\u3041" <= c <= "\u3096" or c == "\u30fc")})
    if bad:
        raise ValueError("say: hiragana only on the ESP32 (not allowed: %s)" % " ".join(repr(c) for c in bad))
    if len(text) > SAY_MAX:
        raise ValueError("say: at most %d characters on the ESP32 (got %d)" % (SAY_MAX, len(text)))
    return " ".join(["say"] + opts + [text])


def find_port():
    cands = [p for p in list_ports.comports() if p.vid == VID and p.pid == PID]
    # interface 0 = command port, interface 2 = console
    def key(p):
        loc = (p.location or "") + " " + (p.hwid or "") + " " + p.device
        return (0 if (loc.rstrip().endswith(".0") or "MI_00" in loc or ":1.0" in loc) else 1, p.device)
    cands.sort(key=key)
    if not cands:
        cands = [p for p in list_ports.comports() if p.vid in ESP_VIDS]
    if not cands:
        sys.exit("device not found (Pi: VID 1d6b PID 0104 / ESP32: CH340,CP210x,FTDI). use -p PORT")
    return cands[0].device


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("-p", "--port")
    ap.add_argument("-e", "--events", action="store_true", help="stream events")
    ap.add_argument("-r", "--raw", action="store_true", help="print raw JSON line")
    ap.add_argument("-t", "--timeout", type=float, default=35)
    ap.add_argument("cmd", nargs="*")
    a = ap.parse_args()

    port = a.port or find_port()
    # Do not touch DTR/RTS: on ESP32 auto-reset circuits both lines move together
    # on open/close (no reset); toggling them one by one would reset the board.
    s = serial.Serial(port, 115200, timeout=0.2)
    s.reset_input_buffer()
    seq = [0]
    esp32 = not is_pi(port)

    def send(line):
        if esp32:
            try:
                line = check_say(line)
            except ValueError as e:
                print(e, file=sys.stderr)
                return {"ok": False}
        seq[0] += 1
        rid = f"{seq[0]}"
        s.write(f"#{rid} {line}\n".encode())
        end = time.time() + a.timeout
        buf = b""
        while time.time() < end:
            buf += s.readline()
            if not buf.endswith(b"\n"):
                continue
            line_, buf = buf.decode("utf-8", "replace").strip(), b""
            if not line_.startswith("{"):
                continue
            o = json.loads(line_)
            if "event" in o:
                print(json.dumps(o, ensure_ascii=False))
                continue
            if o.get("id") != rid:
                continue
            print(json.dumps(o, ensure_ascii=False) if a.raw else json.dumps(o, ensure_ascii=False, indent=2))
            return o
        print("timeout", file=sys.stderr)
        return {"ok": False}

    if a.events:
        send("events on")
        while True:
            l = s.readline().decode("utf-8", "replace").strip()
            if l:
                print(l, flush=True)
    elif a.cmd:
        o = send(" ".join(shlex.quote(c) for c in a.cmd))
        sys.exit(0 if o.get("ok") else 1)
    else:
        print(f"connected {port}. 'help' for commands, Ctrl-D/Ctrl-C to quit")
        while True:
            try:
                line = input("hs> ")
            except (EOFError, KeyboardInterrupt):
                break
            if line.strip():
                send(line)


if __name__ == "__main__":
    main()
