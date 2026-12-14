#!/usr/bin/env python3
"""W-Beacon USB configuration tool.

Talks to the firmware's console over the dongle's native USB serial port.

Examples:
  wbeacon.py --list
  wbeacon.py -p COM4 show
  wbeacon.py -p COM4 set ssid=LabAP psk=12345678 channel=11 power=8.5 --apply
  wbeacon.py -p COM4 set psk=none --apply            # open network
  wbeacon.py -p COM4 status
  wbeacon.py -p COM4 json status                    # machine readable
  wbeacon.py -p COM4 raw "clients"                  # any console command
Exit status is non-zero when the firmware reports an error or does not answer.
Requires: pip install pyserial
"""
import argparse
import codecs
import json
import re
import sys
import time

try:
    import serial
    import serial.tools.list_ports
except ImportError:
    sys.exit("pyserial is required: pip install pyserial")

PROMPT = "wbeacon>"
ESPRESSIF_VID = 0x303A
ANSI = re.compile(r"\x1b\[[0-9;?]*[A-Za-z]")
LOG_LINE = re.compile(r"^[IWEDV] \(\d+\) ")
# whole-line diagnostics printed by the esp_console REPL itself
FAIL_PREFIXES = ("Command returned non-zero error code", "Internal error:")
FAIL_LINES = ("Unrecognized command",)
MAX_LINE = 900            # firmware refuses lines from ~944 characters (1024-byte buffer)
MAX_ARGS = 29             # settings per 'set' (esp_console: 32 argv entries incl. command + NULL)


def is_fail_line(line):
    t = line.strip()
    return t in FAIL_LINES or t.startswith(FAIL_PREFIXES) or t.startswith("error:")


def check_ascii(text):
    """The firmware console keeps only printable ASCII (0x20-0x7e) and silently drops the rest,
    which could turn a PSK into something else (or empty). Refuse such input up front."""
    bad = sorted({c for c in text if not (0x20 <= ord(c) <= 0x7E)})
    if bad:
        raise ConsoleError("unsupported character(s) %s: only printable ASCII can be sent to the console"
                           % ", ".join(repr(c) for c in bad))


class ConsoleError(Exception):
    def __init__(self, msg, output=""):
        super().__init__(msg)
        self.output = output      # everything received before the failure


# exact lines the firmware prints right before esp_restart(), per command
REBOOT_ACKS = {
    "apply": re.compile(r"^ok, board is .+: rebooting$", re.M),
    "save": re.compile(r"^ok, board is .+: rebooting$", re.M),
    "reboot": re.compile(r"^rebooting$", re.M),
    "factory": re.compile(r"^configuration erased, rebooting$", re.M),
}
EXPECT_OK = ("apply", "save", "discard", "defaults", "kick", "log", "set")
EXPECT_OUTPUT = ("show", "status", "clients", "events", "version", "params", "json", "help")


def find_port():
    for p in serial.tools.list_ports.comports():
        if p.vid == ESPRESSIF_VID:
            return p.device
    return None


class Console:
    def __init__(self, port, timeout=5.0):
        s = serial.Serial()
        s.port = port
        s.baudrate = 115200
        s.timeout = 0.05
        # do not toggle DTR/RTS: on the USB-Serial/JTAG that resets the chip
        s.dtr = False
        s.rts = False
        s.open()
        self.s = s
        self.timeout = timeout
        self._sync()

    def _read_until_prompt(self, timeout):
        dec = codecs.getincrementaldecoder("utf-8")("replace")
        buf = ""
        end = time.time() + timeout
        while time.time() < end:
            try:
                data = self.s.read(4096)
            except serial.SerialException as e:          # USB device vanished (e.g. reboot)
                raise ConsoleError(f"serial port lost: {e}", ANSI.sub("", buf))
            if data:
                buf += dec.decode(data)
                if "\x1b[6n" in buf:              # linenoise terminal probe
                    self.s.write(b"\x1b[1;1R")
                    buf = buf.replace("\x1b[6n", "")
                clean = ANSI.sub("", buf)
                if clean.rstrip().endswith(PROMPT):
                    return clean
        raise ConsoleError(f"no prompt within {timeout:.0f}s; partial output: {ANSI.sub('', buf)[-200:]!r}",
                           ANSI.sub("", buf))

    def _sync(self):
        for _ in range(3):
            self.s.reset_input_buffer()
            self.s.write(b"\r")                  # firmware stdin uses CR line endings
            try:
                self._read_until_prompt(1.5)
                time.sleep(0.1)
                self.s.reset_input_buffer()
                return
            except ConsoleError:
                continue
        raise ConsoleError("no console prompt (is the W-Beacon firmware running on this port?)")

    def cmd(self, line, timeout=None):
        """Run one command; returns (ok, text). What counts as success depends on the verb:
        state changes need an 'ok' line, reads need output, reboots need their exact ack."""
        verb = line.split()[0] if line.split() else ""
        expect_ok = verb in EXPECT_OK
        expect_output = verb in EXPECT_OUTPUT
        check_ascii(line)
        if len(line.encode()) > MAX_LINE:
            raise ConsoleError(f"command too long for the console ({len(line.encode())} > {MAX_LINE} bytes); split it")
        self.s.reset_input_buffer()
        self.s.write(line.encode() + b"\r")
        try:
            out = self._read_until_prompt(timeout or self.timeout)
        except ConsoleError as e:
            rx = REBOOT_ACKS.get(verb)
            ack = rx.search(e.output.replace("\r", "")) if rx else None
            if ack:                              # the device restarts before printing a prompt
                return True, ack.group(0)
            raise
        lines = out.replace("\r", "").split("\n")
        body = []
        for l in lines:
            t = l.strip()
            if not t or t.startswith(PROMPT) or t == line.strip() or LOG_LINE.match(t):
                continue
            body.append(l)
        ok = not any(is_fail_line(l) for l in body)
        if expect_ok and not any(l.strip().startswith("ok") for l in body):
            ok = False
        if expect_output and not body:
            ok = False
        if verb in ("reboot", "factory") and not REBOOT_ACKS[verb].search("\n".join(l.strip() for l in body)):
            ok = False                           # these must print their exact acknowledgment
        if not ok and any(l.strip().startswith("error:") for l in body):
            # firmware already explained: drop only the REPL's generic diagnostic lines
            body = [l for l in body if l.strip().startswith("error:") or not is_fail_line(l)]
        text = "\n".join(body)
        if not text and not ok:
            text = "error: no response"
        return ok, text

    def close(self):
        self.s.close()


def quote(arg):
    if arg == "" or any(c in arg for c in ' "\\'):
        return '"' + arg.replace("\\", "\\\\").replace('"', '\\"') + '"'
    return arg


def main():
    ap = argparse.ArgumentParser(description="W-Beacon USB configuration tool")
    ap.add_argument("-p", "--port", help="serial port (default: first Espressif USB device)")
    ap.add_argument("--list", action="store_true", help="list serial ports")
    ap.add_argument("--apply", action="store_true", help="run 'apply' after 'set'")
    ap.add_argument("command", nargs="*", help="show | set k=v ... | apply | status | clients | events | json [what] | raw <line>")
    a = ap.parse_args()

    if a.list:
        for p in serial.tools.list_ports.comports():
            tag = "  <- Espressif" if p.vid == ESPRESSIF_VID else ""
            print(f"{p.device:10} {p.description}{tag}")
        return 0
    if not a.command:
        ap.print_help()
        return 1

    port = a.port or find_port()
    if not port:
        sys.exit("no Espressif USB device found; use -p PORT")

    try:
        c = Console(port)
    except (ConsoleError, serial.SerialException) as e:
        print(f"error: {e}", file=sys.stderr)
        return 2
    try:
        verb, rest = a.command[0], a.command[1:]
        if verb == "raw":
            ok, out = c.cmd(" ".join(rest), timeout=20)
            print(out)
            return 0 if ok else 1
        if verb == "json":
            ok, out = c.cmd("json " + (rest[0] if rest else "status"))
            line = next((l for l in out.split("\n") if l.lstrip().startswith(("{", "["))), None)
            if not ok or line is None:
                print(out, file=sys.stderr)
                return 1
            print(json.dumps(json.loads(line), indent=2))
            return 0
        if verb == "set":
            if not rest or any("=" not in kv for kv in rest):
                sys.exit("usage: set key=value [key=value ...]")
            # one command: the firmware stages all values atomically or none
            if len(rest) > MAX_ARGS:
                sys.exit(f"too many settings in one command (max {MAX_ARGS}); split them")
            ok, out = c.cmd("set " + " ".join(quote(kv) for kv in rest))
            print(out)
            if not ok:
                return 1
            if a.apply:
                ok, out = c.cmd("apply", timeout=20)
                print(out)
                return 0 if ok else 1
            print("(staged; run 'apply' or pass --apply)")
            return 0
        line = " ".join([verb] + [quote(x) for x in rest])
        ok, out = c.cmd(line, timeout=20)
        print(out)
        return 0 if ok else 1
    except ConsoleError as e:
        print(f"error: {e}", file=sys.stderr)
        return 2
    finally:
        c.close()


if __name__ == "__main__":
    sys.exit(main())
