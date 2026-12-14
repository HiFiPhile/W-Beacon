# W-Beacon — Wi-Fi AP test beacon for ESP32-S3 dongles

Firmware that turns an ESP32-S3 USB dongle into a configurable 2.4 GHz test access point.

* **Boards**: LilyGO **T-Dongle-S3** and **Pocket-Dongle-S3** (ESP32-S3 0.96" LCD). One binary for both; the board is selected at runtime.
* **USB configuration**: SSID, PSK (or open), auth mode, channel, TX power, bandwidth, PHY mode, hidden SSID, max clients, beacon interval, DTIM, country, AP IP and more. Changes are staged, applied live and saved to flash.
* **Metrics for connected devices**: an HTTP dashboard and JSON endpoints list every client (MAC, IP, hostname, RSSI, PHY, connected time), a connect/disconnect log with reason codes, and the beacon's own AP, CPU, temperature, heap and iperf state. `/metrics` exports the main gauges in Prometheus format.
* **iperf3 server** (port 5201): TCP and UDP; normal, `-R` reverse and `--bidir` modes; up to 8 data streams in total (`-P 8`, or `--bidir -P 4`); `-b`, `-t`, `-n`, `-k`, `-O`, `--get-server-output`, `--udp-counters-64bit`. UDP block size up to 1472 bytes; the server does not burst its own transmissions (`-b rate/burst`); a bursting client is allowed for in the inactivity timeout. As in upstream iperf3, the client ends `-n`/`-k` tests. A test is dropped when no data moves for 10 s (longer at very low `-b` rates), when the client leaves the AP, or when the control connection's keepalive fails (about 20 s). Without PSRAM the stream limit is 4.
* **LCD**: 4 pages (overview / clients / iperf / system). The display switches to the iperf page automatically while a test runs; the last-result view shows UDP loss/jitter for one-direction tests and throughput only for `--bidir`.

## Build & flash

Needs ESP-IDF **v6.x**. `espressif/cjson` is fetched automatically by the component manager.

```
idf.py set-target esp32s3
idf.py build
idf.py -p COM4 flash monitor
```

To flash, hold BOOT while plugging the dongle in if it doesn't enter download mode automatically.

After flashing, some ESP32-S3 revisions stay at `waiting for download` (esptool's RTS reset leaves the
force-download flag latched on the USB-Serial/JTAG port). Start the firmware with a watchdog reset or replug:

```
python -m esptool --port COM4 --after watchdog-reset chip-id
```
The default board is T-Dongle-S3. Change it with `idf.py menuconfig` → *W-Beacon*, or at runtime with `set board pocket` + `apply`.

## Hardware notes (from the schematics in `doc/`)

| | T-Dongle-S3 | Pocket-Dongle-S3 |
|---|---|---|
| LCD | ST7735S 80×160, MOSI 3, SCLK 5, CS 4, DC 2, RST 1 | ST7735S 80×160, MOSI 11, SCLK 10, CS 12, DC 13, RST 14 |
| Backlight | GPIO38 via P-FET (active low, PWM) | always on (LEDK → 10 Ω → GND) |
| Button | GPIO0 | GPIO0 |
| RGB LED | APA102, DI 40 / CI 39 | — |

PSRAM is used when present (ESP32-S3R8, octal): Wi-Fi and lwIP buffers prefer it, with internal RAM as fallback. On the Pocket-Dongle-S3 this kept at least 55 KB of internal RAM free under full iperf load (it could otherwise drop below 1 KB). Boards without PSRAM still boot, with iperf limited to 4 streams; their throughput and memory headroom have not been measured. `status` and `/api/device` report internal heap and PSRAM separately.

If the picture is shifted, has wrong colours or is upside down, adjust these without rebuilding:

```
set lcd_colofs 24
set lcd_rowofs 0
set lcd_invert 0
set lcd_bgr 0
set lcd_flip 1
apply
```

`lcd_colofs` / `lcd_rowofs`: panel offsets (defaults 26 / 1, some panels need 24 / 0). `lcd_invert 0` if colours look like a negative, `lcd_bgr 0` if red and blue are swapped, `lcd_flip 1` to rotate 180°. (The console has no comments: don't paste text after the values.)

**Button**: a short press selects the next page; holding it for 1 s turns the screen on or off.
**LED** (T-Dongle only): blue = no clients, green = clients connected, blinking magenta = iperf running, red = AP stopped.

## USB console

Open the dongle's serial port (`idf.py monitor` or any terminal; the baud rate is ignored). Commands:

| Command | |
|---|---|
| `show` / `show <key>` / `show -j` | `show`: running config, with pending edits marked `*`; `show <key>` and `show -j`: staged values |
| `params` | list all parameters with help |
| `set <key> <value>` or `set k=v k=v …` | stage changes (quote a whole argument with spaces: `set ssid "My AP"`) |
| `apply` (`save`) | validate, restart the AP if needed, save to NVS |
| `discard`, `defaults`, `factory` | drop edits / stage defaults / erase and reboot |
| `status`, `clients`, `events` | human-readable views (add `-j` for JSON) |
| `json [status\|clients\|events\|device\|ap\|iperf\|config]` | single-line JSON |
| `kick <mac>` | deauthenticate a station |
| `log <level> [tag]`, `version`, `reboot`, `help` | |

Parameters: `ssid`, `psk` (`none` = no passphrase: an open network with `auth auto` or `auth open`; an empty value is refused so that a mistyped or stripped PSK can't open the network), `auth` (auto/open/wpa2/wpa3/wpa2wpa3/wpawpa2), `channel`, `power` (requested maximum, dBm 2–20; the driver maps ranges to its supported levels, e.g. 10 → 8.5 and 19.75 → 18, and `status` shows the driver-reported maximum, not a radiated-power measurement), `bw` (20/40), `proto` (b/bg/bgn), `hidden`, `maxconn` (1–15), `beacon` (TU, multiple of 100), `dtim`, `country`, `ip`, `gateway`, `iperf`, `iperf_port`, `board`, `lcd_*`, `led`.

`gateway` (default 0): the beacon has no uplink, so by default its DHCP server offers no router. Clients such as a laptop on Ethernet keep their own internet route while they test. Set `gateway 1` for clients that refuse a network without a gateway. A DNS server is never offered: the firmware runs its own small DHCP server (`main/dhcps.c`), because ESP-IDF's always advertises the AP as DNS. It is authoritative for the /24: after a beacon reboot a client gets its previous address back if no other station took it first. The pool is 32 addresses from .2 (.2–.33, or up to .34 when the AP address itself is inside that range); use .35–.254 for static clients.

`set` checks each value's range; `apply` validates the whole configuration (PSK vs auth mode, channel vs country, reserved ports). If the AP cannot be started, `apply` tries to restore the previous settings and reports separately if that also fails. A new iperf port (with `iperf 1`) is confirmed listening before it is saved; if it fails, the previous listener is restored and checked. Running `apply` with no pending changes also restarts a stopped AP.

```
wbeacon> set "ssid=Lab AP 1" psk=12345678 ch=11 power=8.5
wbeacon> apply
ok, AP restarted: 'Lab AP 1' ch 11, tx power 8.50 dBm
```

Defaults: SSID `W-Beacon-XXXX` (last bytes of the MAC), PSK `wbeacon123`, WPA2, channel 6, 20 dBm, HT20, country CN, AP IP 192.168.4.1, no DHCP gateway, never a DHCP DNS server.

### Host script

`tools/wbeacon.py` (needs `pip install pyserial`) automates the console. It exits non-zero when the firmware reports an error, doesn't answer, or a state change gets no `ok`. Commands over 900 bytes, more than 29 settings per `set`, and non-ASCII characters are refused instead of being truncated or stripped. The firmware console accepts printable ASCII only, so SSIDs and PSKs must be ASCII; it refuses a `set` line of about 944+ characters or 30+ settings, because its 1024-byte line buffer could have cut it:

```
python tools/wbeacon.py --list
python tools/wbeacon.py -p COM4 set ssid=Lab psk=none channel=1 power=2 --apply
python tools/wbeacon.py -p COM4 json clients
```

## For connected clients

Join the AP, then open `http://192.168.4.1/`:

| Endpoint | Content |
|---|---|
| `/` | live dashboard |
| `/api/status` | everything: device, ap, clients, iperf, lwIP counters |
| `/api/clients` | associated stations |
| `/api/self` | the requesting station's own entry (RSSI as seen by the AP, etc.) |
| `/api/events` | connect / disconnect / DHCP log with reason codes |
| `/api/device`, `/api/iperf` | sub-sections |
| `/metrics` | Prometheus text format |

iperf3:

```
iperf3 -c 192.168.4.1              # upload (client → beacon)
iperf3 -c 192.168.4.1 -R           # download
iperf3 -c 192.168.4.1 --bidir -P 2
iperf3 -c 192.168.4.1 -u -b 30M    # UDP upload: loss/jitter measured by the beacon
iperf3 -c 192.168.4.1 -u -b 30M -R # UDP download: loss/jitter reported by the client
iperf3 -c 192.168.4.1 -u -b 10M --bidir
```

The server handles one test at a time; other clients get "server is busy".

## Source layout

```
main/main.c          startup
main/board.c         per-board pin maps
main/config.c        parameter table, validation, NVS storage
main/wifi_ap.c       SoftAP control, client table, event log
main/dhcps.c         DHCP server (no DNS option, optional router)
main/iperf3.c        iperf3 protocol server
main/metrics.c       CPU/temp sampling, JSON + Prometheus builders
main/web.c           HTTP server (+ web_index.html)
main/lcd.c, ui.c     ST7735 driver, 5x7 font, screen pages, button
main/led.c           APA102 status LED
main/console_cmds.c  USB console commands
tools/wbeacon.py     host-side configuration script
```
