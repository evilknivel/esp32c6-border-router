# ESP32-C6 OpenThread Border Router

Setup and notes for running a standalone [OpenThread Border Router](https://openthread.io/guides/border-router)
on an ESP32-C6. The ESP32-C6 hosts both Wi-Fi (station) and the 802.15.4 radio,
so a single chip bridges a Thread network to the Wi-Fi LAN — no separate RCP module needed.

> **Note on terminology.** In Espressif's reference designs, the "border router" usually runs on an
> ESP32-S3/C5/P4 connected to an external H2/C6 acting as a Radio Co-Processor (RCP). Here the
> C6 runs the whole stack itself. The reference example in
> `esp-thread-br/examples/basic_thread_border_router` is primarily tailored to the S3/C5/P4 + RCP
> layout — we keep using it because it adds a web UI and HA-friendly defaults on top of the
> upstream [`esp-idf/examples/openthread/ot_br`](https://github.com/espressif/esp-idf/tree/master/examples/openthread/ot_br),
> but several of its defaults (UART RCP transport, RCP auto-update) need to be overridden for
> the single-chip layout — see the menuconfig table below.

## Layout

```
.
├── esp-idf/           # ESP-IDF SDK (submodule, pinned to v5.5.4)
└── esp-thread-br/     # Espressif Thread Border Router components & examples (submodule)
    └── examples/
        └── basic_thread_border_router/   # reference implementation we build from
```

## Submodules

| Submodule        | Repo                                                | Pin       |
|------------------|-----------------------------------------------------|-----------|
| `esp-idf`        | https://github.com/espressif/esp-idf                | `v5.5.4`  |
| `esp-thread-br`  | https://github.com/espressif/esp-thread-br          | tracks default branch |

After a fresh clone:

```bash
git clone <this-repo>
cd esp32-c6-border-router
git submodule update --init --recursive
```

`--recursive` is required because `esp-idf` itself pulls in many nested submodules (mbedTLS, OpenThread, etc.).

## One-time toolchain install

ESP-IDF ships its own installer that fetches the RISC-V toolchain and Python deps into `~/.espressif/`.

```bash
cd esp-idf
./install.sh esp32c6
. ./export.sh         # exports IDF_PATH and PATH; run in every new shell
cd ..
```

You must `source esp-idf/export.sh` (or wire it into your shell rc) before any `idf.py` command.

## Build & flash

The example is built out-of-tree from `esp-thread-br/examples/basic_thread_border_router`.

```bash
cd esp-thread-br/examples/basic_thread_border_router
idf.py set-target esp32c6
idf.py menuconfig                       # see "menuconfig knobs" below
idf.py -p /dev/cu.usbmodem* build flash monitor
```

## menuconfig knobs

The example's `sdkconfig.defaults` is tuned for the **ESP-Thread-Border-Router devkit** (S3 host + external H2 RCP over UART). For a single-chip ESP32-C6 you need to override several of these.
Locations below are the path you navigate to inside `idf.py menuconfig`.

### Single-chip C6 essentials (required)

All four of these must be set or the build will fail / produce a broken binary:

| Setting | menuconfig path | Why |
|---|---|---|
| `OPENTHREAD_RADIO_NATIVE=y` | `Component config → OpenThread → Thread Core Features → Thread 15.4 Radio Link → Config the Thread radio type with 15.4 link → Native 15.4 radio` | Use the C6's built-in 802.15.4 radio. The default in `sdkconfig.defaults` is `OPENTHREAD_RADIO_SPINEL_UART`, which expects an external RCP — switch it. |
| `OPENTHREAD_BORDER_ROUTER=y` | `Component config → OpenThread → Thread Core Features → Enable Border Router` | Border-router features. Already on via `sdkconfig.defaults`. |
| `ESP_BR_BOARD_STANDALONE=y` | `ESP Thread Border Router Example → Border router board type → Standalone dev kits` | Tells the example we are not on the integrated devkit. Overrides the default `ESP_BR_BOARD_DEV_KIT`. |
| `ESP_CONSOLE_USB_SERIAL_JTAG=y` | `Component config → ESP System Settings → Channel for console output → USB Serial/JTAG Controller` | C6 devkits expose console over native USB. Pick `Default: UART0` instead if you're wired up to the UART pins. |

### Disable RCP image bundling (required for single-chip)

The defaults try to pack an external RCP firmware into the BR binary, which makes no sense
on a single-chip C6 and **will fail the build** with `FileNotFoundError: …/ot_rcp/build/rcp_version`
if left on. Turn both off:

| Setting | menuconfig path |
|---|---|
| `AUTO_UPDATE_RCP=n` | `Component config → OpenThread RCP Update → Update RCP automatically` |
| `CREATE_OTA_IMAGE_WITH_RCP_FW=n` | `Component config → OpenThread RCP Update → Create the OTA image with rcp for border router` |

### Wi-Fi credentials (headless bring-up)

| Setting | menuconfig path |
|---|---|
| `OPENTHREAD_BR_AUTO_START=y` | `ESP Thread Border Router Example → Enable the automatic start mode in Thread Border Router.` |
| `EXAMPLE_WIFI_SSID` | `Example Connection Configuration → WiFi SSID` |
| `EXAMPLE_WIFI_PASSWORD` | `Example Connection Configuration → WiFi Password` |

With `OPENTHREAD_BR_AUTO_START` off, you configure Wi-Fi at runtime with the `wifi connect -s … -p …` CLI.

### Optional features

| Setting | menuconfig path | Notes |
|---|---|---|
| `OPENTHREAD_BR_START_WEB=y` | `ESP Thread Border Router Example → Enable the web server in Thread Border Router.` | Web GUI for Thread network config. Pulls in commissioner/joiner. |
| `OPENTHREAD_BR_SOFTAP_SETUP=y` | `ESP Thread Border Router Example → Enable SoftAP Wi-Fi configuration mode` | Falls back to a SoftAP at `http://192.168.4.1` when Wi-Fi creds are missing. |

After saving, run `idf.py build flash monitor` (add `erase-flash` on the first flash to clear stale NVS).

### If `idf.py set-target` hangs or fails with `cmake process terminated`

CMake auto-initialises ESP-IDF's nested submodules at configure time. The download is large
(~1 GB: Wi-Fi, OpenThread, lwIP, mbedTLS, BT libs, …) and if it's interrupted you'll get an
exit code of `-2` (SIGINT) and a half-populated `esp-idf/components/*`. Easiest fix is to
fetch them yourself with visible progress, then retry:

```bash
cd esp-idf
git submodule update --init --recursive --progress
cd ../esp-thread-br/examples/basic_thread_border_router
rm -rf build           # clear the half-finished cmake state
idf.py set-target esp32c6
```

## Use with Home Assistant

Home Assistant's Thread integration auto-discovers any OpenThread Border Router that
advertises `_meshcop._udp` on the LAN via mDNS. The Espressif OTBR does this automatically
once it has joined Wi-Fi and formed a Thread network — no HA add-on is needed.

### Required menuconfig settings

On top of the single-chip C6 essentials above:

| Setting | menuconfig path | Why |
|---|---|---|
| `OPENTHREAD_BR_AUTO_START=y` | `ESP Thread Border Router Example → Enable the automatic start mode in Thread Border Router.` | Headless boot: connects to Wi-Fi and forms a Thread network on power-up. |
| `EXAMPLE_WIFI_SSID` / `EXAMPLE_WIFI_PASSWORD` | `Example Connection Configuration → WiFi SSID / WiFi Password` | 2.4 GHz Wi-Fi credentials. |
| `OPENTHREAD_BR_START_WEB=y` | `ESP Thread Border Router Example → Enable the web server in Thread Border Router.` | Selects commissioner + joiner. HA needs commissioner support to push its Thread credentials to the BR. Also exposes a web UI at `http://<br-ip>/` for inspection. |

Optional — pre-seed a deterministic Thread network under
`Component config → OpenThread → Thread Core Features → Thread Operational Dataset` (`OPENTHREAD_NETWORK_NAME`,
`_CHANNEL`, `_PANID`, `_EXTPANID`, `_MASTERKEY`, `_PSKC`). Otherwise the BR auto-generates
one on first boot; HA will then adopt those credentials when it marks this BR as preferred.

### Verifying before adding to HA

From any host on the same L2 segment as the BR and HA:

```bash
dns-sd -B _meshcop._udp                 # macOS
avahi-browse -r _meshcop._udp -t        # Linux
```

One entry for the C6 means mDNS discovery is working.

### IPv6 plumbing

The BR advertises an on-mesh IPv6 prefix via ICMPv6 router advertisements on Wi-Fi.
For Thread devices to be reachable from HA you need:

- Your Wi-Fi router must forward RAs (most consumer routers do; some "AP isolation" modes drop them).
- HA OS / Supervised handles RA acceptance automatically. For HA Container on a plain Linux host,
  set on the Wi-Fi interface:
  ```bash
  sudo sysctl -w net/ipv6/conf/<wlan-iface>/accept_ra=2
  sudo sysctl -w net/ipv6/conf/<wlan-iface>/accept_ra_rt_info_max_plen=128
  ```

### Adding to Home Assistant

1. *Settings → Devices & Services* — the Thread integration should auto-discover the BR. Accept it.
2. Open the Thread integration, find the BR entry, and mark it **preferred border router** if you
   want HA to push its Thread credentials to it (so Matter/Thread devices commissioned via HA join
   this BR's mesh).

If you have other border routers on the LAN (HomePod, Nest Hub, SkyConnect with OTBR add-on),
they merge networks only when they share credentials — HA's "preferred" flag controls which BR
receives credential pushes.

## Pin to a known-good IDF version

The example currently recommends **ESP-IDF v5.5.4**, which is the tag this repo pins. To bump,
inside `esp-idf/`:

```bash
git fetch --tags
git checkout vX.Y.Z
cd ..
git add esp-idf
git commit -m "Bump esp-idf to vX.Y.Z"
```

Re-run `./install.sh esp32c6` after switching IDF versions.

## References

- [OpenThread Border Router guide](https://openthread.io/guides/border-router)
- [esp-thread-br repo](https://github.com/espressif/esp-thread-br)
- [esp-idf repo](https://github.com/espressif/esp-idf)
- [ESP-IDF Get Started](https://docs.espressif.com/projects/esp-idf/en/v5.5.4/esp32c6/get-started/index.html)
- [ESP32-C6 datasheet](https://www.espressif.com/sites/default/files/documentation/esp32-c6_datasheet_en.pdf)
