# luckfox_tcs34725_histogram

A light logger for a **Luckfox Pico Ultra** (RV1106G3) with an **ams TCS34725** RGB + clear light sensor
or an **ams OSRAM AS7343** 14-channel or **AS7341** 11-channel spectral sensor, whichever is fitted (detected at start-up). It records the live sensor output to CSV files, keeps a **log-binned light histogram**, and serves a
small web page from the board. The goal is to compare lens filters under the same light: label each
recording on the page in your own words (e.g. "glasses lens, not blue filter"), record as many datasets
as you like in a session, then analyse them on the Mac.

The board runs a **histogram-only Buildroot image** built by this project, and is flashed, reached
and viewed over the **USB cable**. Build tooling, code style and the web page's look come
from [`luckfox_buildroot_yolo`](../luckfox_buildroot_yolo), which this project does not modify.

```
TCS34725 (0x29) or AS7343/AS7341 (0x39) ──I2C2──► tcs_logger (one static binary on the board)
                            ├─ sample at the end of every integration (AINT flag)
                            ├─ lux + CCT (ams DN40), counts normalised per ms·gain
                            ├─ log lux histogram: live + one per dataset
                            ├─ sessions of labelled datasets → /userdata/tcs_logs/session-NNN_…/
                            └─ web page + JSON API on :80 and :8081, luckfox.local (mDNS)
Laptop over USB: http://luckfox.local/ · Mac tools: open_page.sh · pull_logs.sh · analysis/compare_ab.py
```

## Quick start (any laptop)

1. Flash the image once (see [Build and flash](#build-and-flash)), or take a board that already has it.
2. Plug the board's USB-C into a Mac, Windows 11 or Linux laptop with **default network settings**. No
   driver, no address to type in: the board gives the laptop an address itself.
3. After ~20 s open **http://luckfox.local/** (or **http://172.32.0.70/**, which always works).

The laptop's Wi-Fi and internet keep working: the board hands out no default route and no DNS server.

To log in: `ssh root@luckfox.local` (or `root@172.32.0.70`), password **`luckfox`**. Every Mac, Linux
and Windows 10/11 laptop has `ssh` built in. The same works later over Wi-Fi or Ethernet.

For a board without the logger, as a base for other projects, flash the
[bare image](#bare-image-for-other-projects): same plug-in-and-go USB link and login, no logger.

## Wiring

The sensor uses the header's **I2C2_M0** pins. In the stock device tree that bus is disabled; the image
turns it on through Luckfox's own `luckfox-config` (see [Setup](#setup)).

Pins, from Luckfox's pinout for the Pico Ultra / Ultra W (wiki "Pico Ultra Diagram", checked against
`luckfox-config`). Hold the board component side up with the USB-C port pointing away from you. There
are two 2×13 headers:

- **Header 1 runs down the left edge**, on the Ethernet side. The sensor goes here.
- **Header 2 runs down the right edge**, on the mic side. It is not used. Its pin 1 is 5V and its
  pin 2 is 1.8V, so don't mix the two headers up.

On both headers, pin 1 is at the USB-C end. On header 1, odd pins run down the outer (edge) row and
even pins down the inner row. To check with a meter (board powered, black probe on pin 9): header 1
pin 1 reads 3.3 V and pin 2 reads 5 V.

```
   Top view, USB-C pointing away from you
          ┌──────────[USB-C]──────────┐
          │ ■ ·                   ■ · │  ■ = pin 1
          │ · ·                   · · │
          │ Header 1         Header 2 │
          │ (sensor)         (unused) │
          │ · ·                   · · │
          │   [Ethernet]       Mic    │
          └───────────────────────────┘

            Header 1, top rows (pins 1–10)
                               edge  inner
                           3V3 ─   1    2  ─ 5V
  I2C2_M0_SCL · GPIO1_A0 (32)  ─   3    4  ─ 5V
  I2C2_M0_SDA · GPIO1_A1 (33)  ─   5    6  ─ GND
                GPIO1_B0 (40)  ─   7    8  ─ GPIO1_B2 (42)
                           GND ─   9   10  ─ GPIO1_B3 (43)
```
(32, 33, … are Linux GPIO numbers, not pin numbers.)

| TCS34725 breakout | Pico Ultra pin | Signal | |
|---|---|---|---|
| VIN | **1** | 3V3 | Breakouts with a regulator also take 5 V; 3V3 is safe for both kinds |
| GND | **9** | GND | Pin 6 is GND too |
| SCL | **3** | GPIO1_A0 · I2C2_M0_SCL | |
| SDA | **5** | GPIO1_A1 · I2C2_M0_SDA | |
| LED | **7** | GPIO1_B0 | Lets the page switch the breakout's white LED (**Breakout LED** in the Sensor box; it starts off). Keep it off when measuring light through a filter: its light bounces back into the sensor. Without a wire to pin 7, jumper LED to GND instead (see below) |
| INT | | not connected | The logger reads the interrupt flag over I2C instead |
| 3V3 (output) | | not connected | |

- All five wires go to the edge row of header 1 (pins 1, 3, 5, 7, 9). Breakout pin order varies between
  makers: match by the printed labels, not by position.
- The LED pin is pulled up on the breakout, so the LED is on until the logger starts and sets pin 7
  low (a few seconds after boot). The setting is `--led-gpio 40` in `/root/tcs_logger/tcs_logger.env`
  (40 is GPIO1_B0's Linux GPIO number). Each recording's CSV header says `# led=on` or `# led=off`.
- No LED control wanted: tie LED to GND (a short jumper to the breakout's own GND pin) and **remove
  `--led-gpio 40`** from `tcs_logger.env`. Otherwise "LED on" would drive pin 7 high straight into GND.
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

The board runs **this project's own Buildroot image**, which holds only the histogram logger: Luckfox's
stock SDK kernel and Buildroot, with the camera app (rkipc), telnet and Samba turned off, I2C2 on, and the
logger started at boot. It is built from the Luckfox SDK and flashed over the USB cable.

### One-time setup on the Mac

- Docker Desktop running, with the `luckfox-sdk` image and volume from `luckfox_buildroot_yolo`. The first
  image build copies that volume to this project's own `luckfox-sdk-tcs` volume (about 17 GB); the YOLO
  volume is never changed.
- `brew install libusb` (for `rkdeveloptool`, which `tools/flash.sh` copies from the YOLO project's
  `build/` along with the RV1106 loader).
- Nothing for the network: the board's DHCP server sets the Mac's USB address. A Mac that was set up by
  hand for the YOLO board (service `rk3xxx` at 172.32.0.1/16) can go back to the default, though the manual
  setting also keeps working (it's the same address):
  ```bash
  networksetup -setdhcp "rk3xxx"
  ```

### Build and flash

```bash
bash tools/build.sh
```
```bash
bash tools/build_image.sh
```
Then put the board in **maskrom** mode: unplug it, hold the **BOOT** button, plug the USB-C cable in,
release BOOT. Then:
```bash
bash tools/flash.sh
```
This replaces everything on the board's eMMC. The image's partition table (`.env.txt`) gives the sectors;
the method is the one `luckfox_buildroot_yolo` verified on this hardware. The board reboots by itself.

### Bare image (for other projects)

```bash
bash tools/build_image.sh --bare
```
This builds the same system without the logger, as a base to flash for other projects: stock Luckfox
Buildroot with I2C2_M0 on (`/dev/i2c-2`, 100 kHz), the plug-and-play USB link (DHCP for the laptop,
`luckfox.local`), SSH as root with password `luckfox`, and rkipc, telnet and Samba off. Plug it in and
`ssh root@luckfox.local`. It goes to
`build/buildroot-image-bare-<stamp>/` (named in `build/LATEST_BARE_IMAGE`); flash it with
`bash tools/flash.sh build/buildroot-image-bare-<stamp>`. Other buses are set up in `/etc/luckfox.cfg`
or with `luckfox-config`.

Both images carry a one-line fix to Luckfox's `luckfox-config`. As shipped, it can't enable I2C on this
SDK's device tree: the node path is found twice, under `/aliases` and `/__symbols__`, so the overlay it
generates doesn't parse.

### The USB link (plug and play)

The image brings up a USB **NCM** network gadget (the YOLO board's method). macOS, Linux and Windows 11
have the NCM driver built in; Windows 10 has no driver for it in most versions (not tested). On the link:

- The board is always **172.32.0.70**/16, and also **169.254.70.70**/16 (link-local). If a laptop
  ever gives up waiting for DHCP and takes a 169.254 address of its own (macOS does this after about a
  minute), it can still reach the board there, and `luckfox.local` answers with whichever address is on
  the asker's subnet. The tools try 169.254.70.70 by themselves.
- A **health check** (`S99usb0config`, every 5 s) puts back the addresses, the DHCP server and the mDNS
  responder if any of them is ever lost or dies, so a long run or many replugs never leave the board
  unreachable.
- The board runs a **DHCP server** (`dnsmasq`, [`/etc/dnsmasq.conf`](buildroot/overlay-tcs/etc/dnsmasq.conf),
  started by `S51dnsmasq`). The laptop gets **172.32.0.1** (its end of the link always has the same MAC);
  any other client gets one from 172.32.0.100–199. It sends **no router and no DNS server**, and runs no
  DNS, so the laptop's own internet connection and name lookups are untouched. Leases live in `/tmp`, so
  every boot starts clean; unplugging and replugging gets the same address again.
- **luckfox.local** is answered by `luckfox-mdns` ([`src/luckfox_mdns.c`](src/luckfox_mdns.c), started
  by `S52mdns`, in both images), a minimal mDNS responder. It answers on every interface with that
  interface's address, so the name also works once the board is on Wi-Fi or Ethernet. macOS,
  Windows 10/11 and desktop Linux (Avahi) resolve `.local` names this way; if a laptop doesn't, use the
  address.
- The logger's page is on port **80** as well as 8081, so no port number is needed.
- The board's own DHCP client (`dhcpcd`) is kept off `usb0`.

`tools/deploy.sh` also brings a board already running this image up to date (the two start-up scripts
and the mDNS responder), so these improvements need no reflash.

To test the image: flash it, set the laptop's USB network back to automatic/DHCP if it was set by hand,
plug in, wait ~20 s and open http://luckfox.local/. On a Mac, `ipconfig getifaddr en<N>` (or the Network
settings pane) shows 172.32.0.1; on Windows, `ipconfig` shows 172.32.0.1 with no default gateway on the
new adapter; on Linux, `ip addr`. The board logs DHCP to `/tmp/dnsmasq.log`.

### SSH over USB

```bash
ssh -o HostKeyAlias=luckfox-tcs34725 root@172.32.0.70
```

Login: root, password **`luckfox`** (Luckfox's factory password), from any laptop and any network.
The public SSH key of whoever builds the image (`~/.ssh/id_ed25519.pub`, else `id_ecdsa`/`id_rsa`, or
`SSH_PUBKEY=<file>`) is built into it by `tools/build_image.sh`, so the tools log in with no password.
The key is not kept in git.
Security isn't a goal for these boards: change the password (`passwd`) if one ever matters. The
host-key alias keeps this board's key apart from the YOLO board's, which uses the same address. The tools
use this link by default (`tools/board.sh`).

**On a new laptop** (no key on the board yet):
- **Just using it** needs nothing: plug in, open http://luckfox.local/ or http://172.32.0.70/. The
  logger starts at boot and the board gives the laptop its address over USB.
- **The tools** (`deploy.sh`, `check_board.sh`, `pull_logs.sh`) fall back to **ADB** over the same USB
  cable when this laptop's SSH key isn't on the board, so they need no password either. They need `adb`
  (`brew install --cask android-platform-tools`) and print "using ADB over USB" when they do this.
- **SSH without a password** from that laptop: add its key once (asks for `luckfox` that one time):
  ```bash
  ssh-copy-id -o HostKeyAlias=luckfox-tcs34725 root@172.32.0.70
  ```
  The key lives on the board's root filesystem, so a reflash removes it; add it again afterwards, or
  build it into the image as for this Mac.
- **macOS Local Network permission:** if `ssh` or the page says "No route to host" while `ping
  172.32.0.70` works, allow the app you're using under System Settings → Privacy & Security → Local
  Network (Terminal usually is).

### Open the page

```bash
bash tools/open_page.sh
```
It opens **http://172.32.0.70:8081/** (from any laptop, no tools: http://luckfox.local/). The board is plug and play: power it up and the logger starts
(`/etc/init.d/S99tcs_logger`, restarted if it exits; log `/tmp/tcs_logger.log`). Sessions go to
`/userdata/tcs_logs/`, a partition of its own, so reflashing only the system keeps them.

The board has no reliable clock: the page sets it from the browser when opened (not while recording).
Health check (bus, sensor ID, log): `bash tools/check_board.sh`.

### Updating only the logger

After a code change there's no need to reflash: `bash tools/build.sh && bash tools/deploy.sh` copies the
new program and page over SSH (via [`board/install_on_board.sh`](board/install_on_board.sh)).

Other transports: `BOARD=usb` (SSH tunnelled through ADB, for Luckfox's factory Ubuntu image, whose RNDIS
USB link macOS can't use), `BOARD=adb` (plain adb), or `BOARD=root@<ip>` (Ethernet/WiFi).

## Using it

The web page uses the same layout and style as the YOLO project's page:

- **Live:** lux, CCT, a C/R/G/B bar chart, raw and normalised counts, and how much of the sensor's range
  is in use (it shows **SATURATED** in red if it overflows).
- **Record:**
  - **Label:** free text, up to 80 characters (e.g. `glasses lens, not blue filter`). Labels already
    used in the session are offered as you type.
  - **● Record snapshot** saves a new dataset with that label: the next **10 readings** (about 1 s on
    the TCS34725 at 101 ms, 2–4 s on an AS734x), after which recording stops by itself. The dataset
    is their average (and their histogram). The live charts keep running the whole time. (The card is
    titled **Record Test Scenario**; there is no Stop button since a snapshot ends by itself.
    `/api/start?samples=0&seconds=N` still makes a timed recording and `/api/stop` ends one, for scripts.)
  - **+ New session** saves any recording in progress and starts a new, empty session. Earlier sessions
    stay on the board untouched, and nothing is ever deleted or overwritten.
- **Log light histogram:** the fraction of samples per bin, 10 bins per decade of lux. Grey is live since
  the last reset; every dataset of the current session is overlaid in its own colour. Click a chip to
  hide or show it.
- **Colour curve (estimate):** light across wavelength (400–700 nm) as a smooth curve: live (dashed grey)
  and each dataset's mean, in the same colours, hidden with the same chips. The sensor has only three
  colour channels (blue ≈465 nm, green ≈525 nm, red ≈615 nm), so the curve is a fit through those three
  readings (the dots), not a measured spectrum: fine for seeing how a filter shifts the colour balance,
  but it can't show narrow lines or bands. **Shape only** scales each curve to its own peak, to compare
  colour without the brightness difference.
- **Colour seen by the sensor:** a colour wheel with the overall colour of the light: the curve
  weighted by the CIE 1931 colour-matching functions, converted to sRGB, and plotted as hue (angle) and
  saturation (distance from the white centre), with a swatch for live and each dataset. Each is named
  after the nearest of the 12 colours of the artist's colour wheel: primaries (red, yellow, blue),
  secondaries (orange, green, violet) and tertiaries (red-orange, yellow-green, blue-violet…), with
  "pale" for a tint and "white" when almost colourless. Without the lamp calibration (see
  [Calibration](#calibration)) the sensor's own channel sensitivities aren't corrected for, so use it to
  compare filters, not as an absolute colour measurement.
- **⏻ Shut down** (top right): asks first, saves any recording, disconnects the USB link (the laptop
  sees the board go away within a few seconds), then halts the board. It stays off until it is unplugged
  and plugged back in. (It halts rather than powers off: the board can't switch its own power off, and
  `poweroff` resets the chip, so the board would restart by itself about 15 s later.) Unplugging is safe
  any time after pressing it. Plugging it back in boots it and the logger starts by itself
  (installed as a boot service by `deploy.sh`); the page reconnects on its own.
- **↻ Restart** (green, next to the red ⏻ Shut down): asks first, saves any recording, restarts the
  board. The logger starts again and the page reconnects by itself in about 30 s.
- **⬇ Save page** (top right): downloads the whole dashboard as it is now as one static HTML file
  (`dashboard_<session>_<time>.html`) to keep for reference. Charts are saved as pictures, settings are
  frozen and there are no scripts, so it opens offline in any browser. Its CSV links download from the
  board while it is connected.
- **Datasets in this session:** the mean normalised C/R/G/B of each dataset, and C%/R%/G%/B% relative to
  the reference dataset. The reference is the first dataset; pick another with its ◉ button.
- **Live:** lux, CCT, C/R/G/B bars, raw and normalised counts, and how much of the sensor's range is in
  use (it shows **SATURATED** in red if it overflows).
- **Lux, last 5 minutes:** a log-scale strip chart.
- **Sensor:** a **Light level** menu sets gain and integration together:

  | Light level | Gain | Integration | For |
  |---|---|---|---|
  | Auto | 1–512× | 24–614 ms | a look around: raises the gain, then the integration, until the brightest band is 15–85% of full scale; holds still while a snapshot records |
  | Bright | 1× | 50 ms | a lamp close up, daylight |
  | Indoor | 16× | 100 ms | room lighting |
  | Low light | 256× | 300 ms | a dim room, a screen |
  | Very low light | 512× | 614 ms | very dim light; about one reading a second |
  | Custom | any | any | set gain (1–512×; TCS34725 1/4/16/60×) and integration (2.4–614 ms) yourself |

  "Range" in the Live card warns when the light is too dark to measure well (under 2% of full scale:
  a count or two of noise is then a large share) or saturated. Every reading's gain and integration are in
  the CSV, each file's header names the light level, and `datasets.tsv` has `gain`, `atime_ms` and
  `light_level` per snapshot (`mixed` if the setting changed during it).
- **Sessions on the board:** every session with its datasets. Click a dataset to download its CSV, or
  "whole session" to get every dataset of that session as one CSV.

A session holds up to 99 datasets. If the board restarts, the logger carries on in the latest session
with its datasets and histograms reloaded.

### Comparing filters

1. **+ New session** for the day's test.
2. With no filter (or your reference filter) in place, choose a gain and integration time that put
   "Range" at roughly 20–70% and never saturated. Use a fixed light level (not Auto), so every dataset uses the
   same settings.
3. Label `no filter`, **● Record snapshot**. Don't touch anything until it stops (a few seconds).
4. Fit the next filter, type its label (e.g. `glasses lens, not blue filter`), **● Record snapshot**.
   Repeat for each filter.
5. Recommended: record the reference again at the end. If the two runs agree, the light was stable.
6. The **Datasets** table shows the transmission percentages right away. For the full analysis, see below.

## Calibration

Optional, AS7341/AS7343 only. Out of the box the logger gives **relative** numbers: fine for comparing
filters with each other (the chip's quirks cancel in a ratio), not for absolute colour or lux. Three steps
in the page's **Calibration** card fix most of that with equipment an amateur can get for about £20–40.
Each step averages the next 10 readings, so keep everything still for a few seconds. The result is kept on
the board (`/userdata/tcs_logs/calibration.txt`), survives restarts and redeploys, and every CSV notes
which calibration it used. Raw counts in the CSVs always stay as measured; the `*_n` band columns,
`r_n/g_n/b_n` and `lux` have it applied, so a recording can be re-worked later either way.

**What you need**

| Item | Cost | Used for |
|---|---|---|
| Black electrical tape, a lens cap or kitchen foil | ~£1 | dark step |
| A clear (not frosted or coloured) **halogen** or **incandescent** bulb, with its colour temperature on the box (2700–3000 K for household halogens; photographic "3200 K" lamps are best) | £3–15 | lamp step: a hot tungsten filament is very nearly a blackbody, whose spectrum is known exactly from its temperature (Planck's law) |
| A basic digital **lux meter** (stated accuracy around ±4–5% of reading) | £15–30 | lux step. Lux meters are calibrated with CIE illuminant A, which *is* a 2856 K tungsten lamp, so they are at their most accurate under the same halogen lamp |
| A dark room | | keeps daylight and LED lighting out of the lamp and lux steps |

A phone's light sensor is not good enough for the lux step (often 20–30% off); LED bulbs are no use for
the lamp step (their spectrum isn't a blackbody and varies by make).

**Steps** (fix the gain and integration you will use: a fixed light level, not Auto)

1. **Dark.** Cover the sensor completely and press **1 · Dark**. This measures the small per-band
   offset the chip reads in no light and subtracts it from then on. It matters only in dim light.
2. **Lamp.** Room dark, halogen lamp at full power (not dimmed: dimming lowers its colour temperature),
   warmed up for a few minutes, 30–100 cm from the sensor and facing it squarely. Adjust the distance or gain
   so that "Range" is 20–70% and nothing saturates. Enter the lamp's colour temperature (2850 K if the
   box doesn't say) and press **2 · Lamp**. The logger compares each band with the Planck curve for that
   temperature and stores a correction factor per band, scaled so the 555 nm band keeps its value.
   The spectrum curve and the colour wheel are corrected from then on.
3. **Lux.** Same lamp. Put the lux meter's sensor right beside this one, facing the same way, at the
   same distance. Enter the meter's reading and press **3 · Lux**. "Light (rel.)" becomes "Lux", and
   the histogram's axis changes to lux (press **Reset live** to clear the older relative readings).

Redo steps 2 and 3 if you change the gain or integration a lot, fit a different sensor, or put a window or
diffuser in front of it. **Clear calibration** goes back to relative units.

**Expected error ranges**

The chip figures are from the AS7343 datasheet (ams-OSRAM DS001046 v6-00, optical characteristics at
25 °C). The AS7341 is the same family and should be similar, but its own datasheet figures weren't checked
here. The rest are estimates from how the method works, not measurements.

| Quantity | Without calibration | With calibration | Why |
|---|---|---|---|
| Sensitivity of each band, chip to chip | ±25% (some bands −25%/+35%) | corrected by the lamp step | datasheet min/typ/max responsivity per channel |
| Shape of the spectrum (one band against another) | up to ~30% between bands | ~±4–6% (480–680 nm), ~±8–11% (415–445 nm), ~±12% (910 nm), relative to 555 nm | limited by how well the lamp's temperature is known: ±100 K tilts the Planck curve by those amounts (calculated). Quartz/UV-blocking envelopes may cut a few % more off the 415 nm band |
| Lux | relative units only | about ±5% under the halogen lamp; about ±10% under LEDs and daylight (estimate) | the meter's own accuracy, plus the error of building V(λ) from 8–12 bands and the meter's own spectral mismatch away from tungsten light |
| Changing gain | ±5% per setting (±10–20% at 1024×/2048×) | not corrected | datasheet gain-ratio tolerances: keep one gain for a whole comparison: a fixed light level, not Auto |
| Noise and dark offset | 0.05% of full scale noise (100 ms); 0–5 dark counts | dark removed | datasheet. Keep "Range" above ~10%: at 1% of full scale a few counts are already several % |
| Filter transmission (filter / no filter, same set-up) | ±1–3% (estimate) | ±1–3% (estimate) | the chip's sensitivity cancels in the ratio, so calibration hardly matters; what's left is lamp drift and putting the filter back the same way. Record the reference again at the end to check |

Things no calibration removes: the sensor sees a 40° half-cone (datasheet), and its interference filters
shift to shorter wavelengths for light arriving at an angle, so keep the geometry the same between
readings. Lamps that flicker (most LED bulbs, fluorescent tubes) are best measured with integration times
of 100 ms or more. And this is not a laboratory spectrometer: with 8–12 bands about 20–50 nm wide, narrow
spectral features are smoothed out whatever the calibration.

## Which sensor

The logger works with any of the three chips and finds it by itself at start-up: it tries **0x39**
first, where the chip ID tells an **AS7343** (0x81) from an **AS7341** (0x24), then a **TCS34725 at
0x29**, and uses whichever answers (`--sensor tcs34725|as7343|as7341` forces the family).
The page header shows which one it found. Both use the same four wires (3V3 pin 1, SCL pin 3, SDA pin 5,
GND pin 9). Swap chips with the board off; the logger picks the new one at the next start.

The AS7343 module drawn in `specifications/as7343.avif` (oval, 21 × 13 mm) has its header in the order
**VIN GND SCL SDA**, unlike the TCS34725 breakout, so check each wire by its label, not by position.
Its INT and GPIO pins are not used. The matching sensor-only lid is `LuckFox Lid_as7343.stl` in
`luckfox_externals`. The chip datasheet is `specifications/AS7343_DS001046_6-00.pdf`.

**The module fitted here, sold as an AS7343, carries an AS7341** (checked on the board on 2026-11-24:
register 0x92 reads 0x24, the AS7341 ID, and the AS7343 ID register reads 0x00). The board and pins
are the same, so the wiring and the lid don't change, and the logger handles both. A genuine AS7343
can replace it later with nothing to change: the logger picks the chip by its ID at the next start.

| | TCS34725 | AS7343 | AS7341 |
|---|---|---|---|
| Channels | clear, red, green, blue | 12 bands 405–855 nm (F1 405, F2 425, FZ 450, F3 475, F4 515, F5 550, FY 555, FXL 600, F6 640, F7 690, F8 745, NIR 855) + clear + flicker | 9 bands 415–910 nm (F1 415, F2 445, F3 480, F4 515, F5 555, F6 590, F7 630, F8 680, NIR 910) + clear + flicker |
| Page curve | colour curve fitted through 3 points | measured 12-band spectrum, 400–880 nm | measured 9-band spectrum, 400–935 nm |
| Lux | ams DN40 formula | photopic-weighted sum of the bands, **uncalibrated (relative)**, shown as "Light (rel.)" | same as AS7343 |
| Gain | 1, 4, 16, 60 | 1, 4, 16, 64, 256, 512 | 1, 4, 16, 64, 256, 512 |
| One reading | one integration | three integrations (the chip reads 6 channels at a time) | two integrations (F1–F4, then F5–F8) |
| LED | breakout LED pin → header pin 7 (`--led-gpio 40`) | the chip's own LED driver, over I2C; pin 7 not used | same as AS7343 |

With an AS734x the CSV columns `c r g b` hold the clear channel and the bands nearest the TCS34725's
(AS7343: FXL 600, F4 515, F3 475 nm; AS7341: F7 630, F4 515, F3 480 nm) and `ir` the NIR band, so the
analysis scripts keep working. The bands follow as extra columns named by wavelength (`f405 … nir855`
or `f415 … nir910` raw, the same with `_n` per ms·gain), and `datasets.tsv` gets the per-band means.
The CSV header says which chip recorded it. **Both AS734x drivers are tested against the simulator**
(`make sim` with `--sensor as7343` or `as7341`); the AS7341 also runs on the board (2026-11-24: 9 bands
at about 2.5 readings per second, LED switch working). The AS7343 path is still untested on hardware.

## Data

```
/userdata/tcs_logs/
  session-001_20261030-101500/
    datasets.tsv                          index: dataset, file, label, start, samples, means
    01_no-filter.csv                      one row per sample (~10 per second at 101 ms)
    01_no-filter_hist.csv                 log lux histogram, written when the dataset stops
    02_glasses-lens-not-blue-filter.csv
    02_glasses-lens-not-blue-filter_hist.csv
  session-002_20261031-093000/
    ...
```

Each dataset file starts with its label and metadata:

```
# tcs_logger 2
# session=session-001_20261030-101500
# dataset=2
# label=glasses lens, not blue filter
# sensor=tcs34725
# sensor_id=0x44
# started_utc=2026-10-30T10:16:12Z
# duration_s=0
# snapshot_samples=10
# led=off
t_unix,t_rel_s,seq,dataset,label,atime_ms,gain,c,r,g,b,c_n,r_n,g_n,b_n,ir,lux,cct_k,saturated
1793355372.406,0.041,611,2,"glasses lens, not blue filter",100.8,4,508,294,160,53,1.26,0.729,0.397,0.131,0.0,135.8,2501,0
```

| Column | |
|---|---|
| `dataset`, `label` | dataset number in the session, and its label (quoted when it contains a comma) |
| `c r g b` | raw 16-bit counts |
| `c_n r_n g_n b_n` | counts ÷ (integration ms × gain): **the values to compare**, valid across settings |
| `ir` | infrared estimate, (R+G+B−C)/2 |
| `lux`, `cct_k` | ams DN40 formulas, coefficients for an uncovered sensor. With a filter in front they are relative values, not calibrated lux |
| `saturated` | 1 if the clear channel hit full scale (dropped by the analysis) |
| `f405 … nir855`, `f405_n … nir855_n` | AS7343 / AS7341 only: the bands, raw and per ms·gain, named by wavelength (AS7341: `f415 … nir910`; see [Which sensor](#which-sensor)) |

`_hist.csv` holds the log lux histogram (`lo_lux,hi_lux,count`, with under- and over-range rows). The
dataset file is flushed after every row and synced to eMMC every 5 s, so a power cut loses at most a few
seconds. `datasets.tsv` is updated when each dataset starts and stops.

## Analysis (on the Mac)

```bash
bash tools/pull_logs.sh
```
```bash
pip3 install -r analysis/requirements.txt
```
```bash
python3 analysis/compare_ab.py --latest-session data/board
```

`tools/pull_logs.sh` copies every session to `data/board/` (files already there are kept). Then:

| Command | Compares |
|---|---|
| `--latest-session data/board` | every dataset of the newest session; the first is the reference |
| `--session data/board/session-001_…` | one particular session |
| `--session DIR --ref 3` | the same, with dataset #3 as the reference |
| `file1.csv file2.csv …` | any dataset files, even from different sessions; the first is the reference |

Use `--skip 2` to drop the first seconds of each dataset.

It prints and saves to `analysis/out/<timestamp>/`:
- `report.md`, `summary.csv`: per dataset and channel, the mean, std, CV, median and 5/95th percentiles.
- `ratios.csv`: the transmission of each dataset relative to the reference, per channel, with a 95% CI and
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
`make sim` runs the logger with a simulated sensor at http://localhost:8081/, with sessions in
`data/sim/`. In simulation each label gets its own made-up filter (a label containing "no filter",
"none", "open" or "bare" gets none, and one containing "blue" cuts blue strongly), so the whole path can
be tested end to end. For the AS7343 or AS7341:
```bash
./build/tcs_logger --sim --sensor as7343 --www www --logdir data/sim
./build/tcs_logger --sim --sensor as7341 --www www --logdir data/sim
```

## Layout

| Path | |
|---|---|
| `src/tcs34725.[ch]` | TCS34725 driver (i2c-dev), DN40 lux/CCT, saturation, simulator |
| `src/as7343.[ch]` | AS7343 / AS7341 driver (i2c-dev; AS7343 auto-SMUX 18 channels, AS7341 two SMUX passes), LED, simulator |
| `src/hist.[ch]` | log-binned histogram |
| `src/tcs_logger.c` | sampling loop, sessions and datasets, HTTP server and JSON API |
| `www/index.html` | the page (self-contained; works offline over USB) |
| `board/` | init script, settings file, on-board installer |
| `tools/` | `build.sh`, `deploy.sh`, `open_page.sh`, `pull_logs.sh`, `check_board.sh` |
| `analysis/` | `compare_ab.py` |
| `tests/` | unit tests (`make test`) |

### HTTP API (ports 80 and 8081)

| Endpoint | |
|---|---|
| `/api/live` | latest sample, settings, session, recording state |
| `/api/hist`, `/api/hist/reset` | live histogram, and every dataset of the session (histogram + means) |
| `/api/start?label=<text>`, `/api/stop` | record a new dataset (a 10-reading snapshot; `samples=N` for another count, `samples=0&seconds=N` for a timed recording, `seconds=0` too for until stopped) / stop it |
| `/api/session/new` | stop any recording and start a new session |
| `/api/settings?gain=16&atime_ms=153.6&autogain=0&mode=custom&led=0` | sensor settings, LED; `mode` is the light level name recorded in the CSVs |
| `/api/sessions` | every session and its datasets |
| `/files/<session>/<file>`, `/files/<session>/all.csv` | download a dataset, or a whole session as one CSV |
| `/api/poweroff?confirm=1`, `/api/reboot?confirm=1` | saves any recording, flushes the disks and powers the board off / restarts it (the page's ⏻ Shut down / ↻ Restart) |
| `/api/cal`, `/api/cal/dark`, `/api/cal/lamp?cct=2850`, `/api/cal/lux?lux=<meter>`, `/api/cal/clear?what=dark\|lamp\|lux\|all` | calibration status; the three steps (each waits for 10 readings); clear (AS734x only) |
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

AS7343:
- Integration is (ATIME+1) × (ASTEP+1) × 2.78 µs; the logger fixes ASTEP at 999 (2.78 ms steps) and sets
  ATIME from the chosen time. Full scale is (ATIME+1) × 1000 counts, capped at 65535.
- Auto-SMUX 18-channel mode: one reading is three integrations of six channels; reading ASTATUS
  latches all 18 results, which are read in one block. New data is signalled the same way as on the
  TCS34725 (spectral interrupt, persistence 0, AINT polled and cleared).
- References: ams OSRAM AS7343 datasheet; SparkFun AS7343 Arduino library (register cross-check).

AS7341:
- Told apart from the AS7343 by register 0x92 (ID bits 7:2 = 0x24), read without any bank switch, so
  probing an AS7341 writes nothing but power-on.
- Same integration formula and ASTEP as the AS7343 (ASTEP at 0xCA/0xCB). Six ADCs, so one reading is two
  integrations: the logger writes the SMUX table for F1–F4 + clear + NIR, waits for AVALID, keeps the
  result (ASTATUS read first latches it), rewrites the SMUX for F5–F8 + clear + NIR and integrates again.
  Clear and NIR are the mean of the two.
- LED: LED_SEL in CONFIG (0x70) and LED (0x74), both in register bank 1 (CFG0 0xA9 bit 4).
- References: ams OSRAM AS7341 datasheet (DS000504); Adafruit AS7341 library (SMUX tables).
