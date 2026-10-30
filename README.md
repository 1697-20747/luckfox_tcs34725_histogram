# luckfox_tcs34725_histogram

A light logger for a **Luckfox Pico Ultra** (RV1106G3) with an **ams TCS34725** RGB + clear light sensor.
It records the live sensor output to CSV files, keeps a **log-binned light histogram**, and serves a
small web page from the board. The goal is to compare **lens filter A against filter B** under the same
light, then analyse the recordings on the Mac.

It runs on a **new board with Luckfox's factory Buildroot image**, with no firmware rebuild. It is
installed and viewed over the **USB cable**. Build tooling, code style and the web page's look come
from [`luckfox_buildroot_yolo`](../luckfox_buildroot_yolo), which this project does not modify.

```
TCS34725 ──I2C2 (0x29)──► tcs_logger (one static binary on the board)
                            ├─ sample at the end of every integration (AINT flag)
                            ├─ lux + CCT (ams DN40), counts normalised per ms·gain
                            ├─ log lux histogram: live + one per label (A, B, …)
                            ├─ CSV per recording → /userdata/tcs_logs/
                            └─ web page + JSON API on :8081
Mac: tools/open_page.sh (adb forward) · tools/pull_logs.sh · analysis/compare_ab.py
```

## Wiring

The sensor uses the header's **I2C2_M0** pins. On factory firmware that bus is disabled; the installer
turns it on through Luckfox's own `luckfox-config` (see [Setup](#setup)).

Pins, from Luckfox's pin diagram for the Pico Ultra (`luckfox-config` on the board). They are the top
of the left-hand header column:

```
                 Luckfox Pico Ultra (header, top left)
                        + - + - +
              3V3   [1] |       | 5V
 I2C2_M0_SCL GPIO1_A0 [2] |       | 5V
 I2C2_M0_SDA GPIO1_A1 [3] |       | GND
            GPIO1_B0  [4] |       | GPIO1_B2
              GND   [5] |       | GPIO1_B3
```
(`[n]` = position down the column, not the silkscreen pin number.)

| TCS34725 breakout | Luckfox Pico Ultra | |
|---|---|---|
| VIN | 3V3 | Breakouts with a regulator also take 5 V; 3V3 is safe for both kinds |
| GND | GND | |
| SCL | GPIO1_A0 · I2C2_M0_SCL | |
| SDA | GPIO1_A1 · I2C2_M0_SDA | |
| LED | GND | **Turns the white LED off.** It must be off when measuring light through a filter |
| INT | not connected | The logger reads the interrupt flag over I2C instead |
| 3V3 (output) | not connected | |

- Address **0x29** (fixed). The bus runs at 100 kHz.
- Breakout boards (Adafruit 1334 and clones) have their own 10 kΩ pull-ups, so no extra resistors are needed.
- Keep the wires short (under ~20 cm). For a longer run, use twisted pairs (SDA+GND, SCL+GND).

### Filter mount

Measure **light through the filter**, so only the filter changes between A and B:

- Mount the sensor in a dark tube or holder, with the filter flat across the opening. Every other path
  for light should be blocked.
- Use a stable light source at a fixed distance. A DC-driven LED or halogen works; avoid daylight and
  PWM-dimmed lamps.
- Swap only the filter. Don't move the sensor, the light or the holder.

## Setup

On the Mac, once:
```bash
brew install --cask android-platform-tools
```
(`adb`. A factory board's USB network is RNDIS, which macOS has no driver for, but ADB works over the same
cable.) The board build uses the Luckfox SDK Docker image and volume (`luckfox-sdk`) that are already
set up for `luckfox_buildroot_yolo`. They are mounted read only.

Plug the board in by its USB-C port, then:
```bash
bash tools/build.sh
```
```bash
bash tools/deploy.sh
```
```bash
bash tools/open_page.sh
```

`deploy.sh` copies the files over ADB and runs [`board/install_on_board.sh`](board/install_on_board.sh)
on the board. That script:
- installs `/root/tcs_logger/` (the program, `www/` and `tcs_logger.env`) and `/etc/init.d/S99tcs_logger`,
  which starts the logger at every boot and restarts it if it exits;
- creates `/userdata/tcs_logs/`;
- adds `I2C2_M0_STATUS=1` and `I2C2_M0_SPEED=100000` to `/etc/luckfox.cfg`. Luckfox's
  `S99luckfoxconfigload` applies that file at every boot.

**On a new board the first deploy reboots it once**, because I2C2 only appears after a reboot. After
that, the board is plug and play: power it up and the logger starts. `tools/open_page.sh` forwards the
board's port 8081 and opens **http://localhost:8081/**. Run it again after replugging.

Health check (sensor ID, bus, log): `bash tools/check_board.sh`.

Over a network instead of ADB (Ethernet, WiFi, or a Linux/Windows host where RNDIS at 172.32.0.93 works),
put `BOARD=root@<ip>` in front of any tool.

## Using it

The web page uses the same layout and style as the YOLO project's page:

- **Live:** lux, CCT, a C/R/G/B bar chart, raw and normalised counts, and how much of the sensor's range
  is in use (it shows **SATURATED** in red if it overflows).
- **Log light histogram:** the fraction of samples per bin, 10 bins per decade of lux. Grey is live since
  the last reset; each label's latest recording is overlaid in its own colour.
- **Lux, last 5 minutes:** a log-scale strip chart.
- **A vs B:** mean normalised C/R/G/B for each label, and each label as a percentage of the first one.
- **Record:** a label (A/B toggle, or type any label), a note, a duration (fixed, or until stopped),
  Start / Stop.
- **Sensor:** gain (1/4/16/60×), integration time (2.4–614 ms), auto-gain.
- **Recordings:** click a file to download it.

### A vs B procedure

1. Fit filter **A**. Choose a gain and integration time that put "Range" at roughly 20–70% and never
   saturated. Leave auto-gain **off**, so both recordings use the same settings.
2. Label **A**, note (e.g. "Hoya UV, LED panel 30 cm"), 60 s, **Start**. Don't touch anything until it stops.
3. Fit filter **B** and record it with label **B**, same settings.
4. Optional, recommended: record **A** again. If both A runs agree, the light was stable.
5. The **A vs B** card shows the transmission ratios right away. For the full analysis, see below.

## Data

`/userdata/tcs_logs/<YYYYmmdd-HHMMSS>_<label>.csv`, one row per sample (~10 per second at 101 ms):

```
# tcs_logger 1
# label=A
# note=Hoya UV, LED panel 30 cm
# sensor_id=0x44
# started_utc=2026-10-30T10:13:06Z
# duration_s=60
t_unix,t_rel_s,seq,label,atime_ms,gain,c,r,g,b,c_n,r_n,g_n,b_n,ir,lux,cct_k,saturated
1793355186.320,0.101,12,A,100.8,4,1054,432,366,256,2.61409,1.07143,0.90774,0.63492,0.0,246.317,3653,0
```

| Column | |
|---|---|
| `c r g b` | raw 16-bit counts |
| `c_n r_n g_n b_n` | counts ÷ (integration ms × gain): **the values to compare**, valid across settings |
| `ir` | infrared estimate, (R+G+B−C)/2 |
| `lux`, `cct_k` | ams DN40 formulas, coefficients for an uncovered sensor. With a filter in front they are relative values, not calibrated lux |
| `saturated` | 1 if the clear channel hit full scale (dropped by the analysis) |

When a recording stops, `<name>_hist.csv` is written next to it: the log lux histogram
(`lo_lux,hi_lux,count`, with under/over-range rows). The file is flushed after every row and synced to
eMMC every 5 s, so a power cut loses at most a few seconds.

## Analysis (on the Mac)

```bash
bash tools/pull_logs.sh
```
```bash
pip3 install -r analysis/requirements.txt
```
```bash
python3 analysis/compare_ab.py --latest data/board
```

Or name the files yourself (the first is the reference): `python3 analysis/compare_ab.py A.csv B.csv A2.csv`.
Use `--skip 2` to drop the first seconds of each recording.

It prints and saves to `analysis/out/<timestamp>/`:
- `report.md`, `summary.csv`: per file and channel, the mean, std, CV, median and 5/95th percentiles.
- `ratios.csv`: the transmission of each file relative to the reference, per channel, with a 95% CI and
  Welch's t.
- `histogram.png` (log light histograms overlaid), `channels.png` (distributions and transmission bars),
  `timeseries.png`.

## Development without the board

```bash
make test
```
```bash
make sim
```
`make sim` runs the logger with a simulated sensor at http://localhost:8081/, with recordings in
`data/sim/`. In simulation, label **B** imitates a blue-cutting filter, so the A/B path can be tested
end to end.

## Layout

| Path | |
|---|---|
| `src/tcs34725.[ch]` | sensor driver (i2c-dev), DN40 lux/CCT, saturation, simulator |
| `src/hist.[ch]` | log-binned histogram |
| `src/tcs_logger.c` | sampling loop, recordings, HTTP server and JSON API |
| `www/index.html` | the page (self-contained; works offline over USB) |
| `board/` | init script, settings file, on-board installer |
| `tools/` | `build.sh`, `deploy.sh`, `open_page.sh`, `pull_logs.sh`, `check_board.sh` |
| `analysis/` | `compare_ab.py` |
| `tests/` | unit tests (`make test`) |

### HTTP API (port 8081)

| Endpoint | |
|---|---|
| `/api/live` | latest sample, settings, recording state |
| `/api/hist`, `/api/hist/reset` | live and per-label histograms (and label means) |
| `/api/start?label=A&note=…&seconds=60`, `/api/stop` | recordings |
| `/api/settings?gain=16&atime_ms=153.6&autogain=0` | sensor settings |
| `/api/files`, `/files/<name>` | list and download recordings |
| `/api/time?epoch_ms=…` | the page sets the board clock (no RTC battery); ignored while recording |

### Settings

`/root/tcs_logger/tcs_logger.env` on the board, read at boot: `TCS_ARGS="--gain 16 --atime 153.6"`.
Options: `tcs_logger --help`. `deploy.sh` keeps the board's copy unless run with `FORCE_ENV=1`.

## Sensor notes

- Integration is 2.4 ms × cycles (1–256). Full scale is 1024 counts per cycle, capped at 65535; below
  150 ms the ADC ripple saturates it at 75% of that (ams application note).
- The AVALID status bit stays set after the first cycle, so it can't signal new data. The logger
  enables the RGBC interrupt with persistence 0, so AINT is raised at the end of every integration;
  it polls that flag and clears it after each read. The INT pin is not used.
- The first sample after any change of settings is discarded, because it mixes the old and new settings.
- References: ams TCS3472 datasheet (TCS34725), ams DN40 "Lux and CCT calculations using ams colour sensors".
