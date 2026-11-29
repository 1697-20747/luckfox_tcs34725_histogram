# Changelog

## 2026-11-29 — Light levels for dim light

- Page: **Light level** menu on the Sensor card: Auto, Bright (1×, 50 ms), Indoor (16×, 100 ms), Low
  light (256×, 300 ms), Very low light (512×, 614 ms), Custom. Replaces the auto-gain tick box.
- **Auto** now also lengthens the integration time once the gain is at its maximum (and shortens it again
  in brighter light), and holds still while a snapshot records.
- AS7341/AS7343: **512×** gain added (both chips have it).
- "Range" uses the brightest band, warns under 2% of full scale ("too dark to measure well") and says
  what to do when saturated.
- Gain in the output data: each CSV row already had `gain` and `atime_ms`; now each file's header has
  `# light_level=… gain=… atime_ms=… auto_gain=…`, `datasets.tsv` gains `gain`, `atime_ms` and
  `light_level` columns (`mixed` if they changed during a snapshot; older files still read), and
  `/api/hist` and `/api/live` report them.
- Prompted by readings of 0–3 counts at 4× under a keyboard backlight: noise-limited, so they jumped.

## 2026-11-29 — Plug and play, whatever happens

- A Mac had been asking the board for an address for 9 hours with no answer: the board was most likely
  halted by Shut down and left plugged in. On this board a halt keeps the USB device alive, so the Mac
  kept seeing a network adapter that never answered. Fixes:
  - **Shut down** now stops the USB watcher, unplugs the USB gadget, then runs `halt` (not `poweroff`):
    the board can't cut its own power and `poweroff` resets the chip, so it restarted by itself ~15 s
    later. Tested: the Mac sees the board go 4 s after Shut down, and it stays off (watched 60 s) until
    replugged. That also makes the 9-hour outage more likely a hang during boot than a halted board; a
    hardware watchdog (kernel change + reflash) would cover that, not done.
  - usb0 also gets the **link-local 169.254.70.70/16**, so a laptop that gave up on DHCP still reaches the
    board; `luckfox-mdns` answers `luckfox.local` with the address on the asker's subnet.
    `tools/board.sh` tries 169.254.70.70 before ADB.
  - `S99usb0config` checks every 5 s and restores the address, the link-local address, dnsmasq and
    luckfox-mdns if any is lost.
  - `tools/build.sh` also builds `luckfox-mdns`; `tools/deploy.sh` installs the two start-up scripts and
    the responder on a board running this image (no reflash needed).
- Calibration deployed to the board. Tested on the board: deploy, reboot (back in 21 s, Mac got
  172.32.0.1 by itself, both addresses at boot), mDNS answer. Not tested: the 169.254 path from a Mac
  without 172.32.0.1.

## 2026-11-28 — Calibration

- **Calibration** card (AS7341/AS7343): 1 dark (sensor covered), 2 halogen/incandescent lamp of known
  colour temperature (per-band factors from Planck's law, 555 nm band unchanged), 3 lux meter reading
  (lux scale). Each averages the next 10 readings. Kept in `<logdir>/calibration.txt`; applied to the
  `*_n` band columns, r_n/g_n/b_n and lux (raw counts stay raw); each CSV header notes the calibration.
  `/api/cal[/dark|/lamp?cct=|/lux?lux=|/clear?what=]`. With the lux step done the page shows lux, not "rel.".
- README **Calibration**: equipment an amateur can get (tape, a halogen bulb, a £15–30 lux meter), the
  steps, and expected error ranges from the AS7343 datasheet plus estimates for the method.
- Tested in the simulator only; the board was not connected.

## 2026-11-28 — Public repository

- `tools/build_image.sh` builds the builder's own SSH public key into the image (root's
  `authorized_keys`, `SSH_PUBKEY=<file>` to choose); the key file is no longer kept in git. `specifications/`
  (vendor datasheets) stays out of git.

## 2026-11-24 (late night) — Restart button

- Page: green **↻ Restart** button beside **⏻ Shut down**, which is now red. `/api/reboot?confirm=1`
  saves any recording, syncs and reboots; the page reconnects by itself. Save page leaves both out.

## 2026-11-24 (night) — Shut down button, Record Test Scenario

- Page: **⏻ Shut down** button (top right) with a confirmation; `/api/poweroff?confirm=1` saves any
  recording, syncs and runs `poweroff`. The logger starts again at boot when the board is plugged in.
  `--sim` only logs that it would power off.
- The Record card is titled **Record Test Scenario**. The Stop button is gone (snapshots stop by
  themselves); `/api/stop` stays for scripts.
- Save page leaves out the Shut down button; the Record card is in the saved copy.
- When the board comes back after being unreachable (Mac asleep, cable pulled, board restarted) the
  page re-sends the clock and refreshes the charts and session list, without a reload.

## 2026-11-24 (evening) — Histogram explainer, Save page

- Page: the log light histogram card has a short plain explainer (axes, how to read peaks, lux on the
  TCS34725 vs relative brightness on the AS734x).
- **⬇ Save page** (top right) downloads the whole dashboard as it is now as one static HTML file
  (`dashboard_<session>_<time>.html`): charts as pictures, settings frozen, no scripts, opens offline.
  Its CSV links point at the board.

## 2026-11-24 (evening) — Smaller colour wheel, artist colour names

- The colour wheel is smaller (110 px) and the card grows only with the number of datasets.
- Colours are named after the nearest of the 12 colours of the artist's (RYB) colour wheel, marked
  primary, secondary or tertiary, "pale" for tints and "white" when almost colourless.

## 2026-11-24 (later) — Record takes a snapshot

- **● Record snapshot** saves the next 10 readings as the dataset (their average and histogram) and
  stops by itself; the duration picker is gone. The live histogram and spectrum keep running.
  `/api/start` defaults to `samples=10`; `samples=0&seconds=N` still records by time. The CSV header
  gains `# snapshot_samples=`; `/api/live`'s `rec` gains `samples`. The page shows the new dataset as
  soon as the snapshot ends.
- Tested with the AS7341 simulator on the Mac (API, CSV, page).
- `tools/board.sh`: when this computer's SSH key isn't on the board (a new laptop) and no `BOARD` is
  set, the tools use ADB over the USB cable instead, so they need no password. README: new-laptop notes
  (page needs nothing; `ssh-copy-id` for passwordless SSH; macOS Local Network permission).
- Page: **Colour seen by the sensor** card, a colour wheel with the perceived colour (CIE 1931 weighting
  of the curve → sRGB → hue and saturation) for live and each dataset, with swatches and colour names.

## 2026-11-24 — AS7341 (the "AS7343" module carries one)

- The module bought as an AS7343 answers at 0x39 with the AS7341's ID (register 0x92 = 0x24; the
  AS7343 ID register reads 0x00), so the AS7343 driver turned it away.
- `src/as7343.[ch]` now drives both: the ID picks the model. AS7341: 9 bands (F1 415 … F8 680, NIR
  910) read in two SMUX passes, clear, LED driver; simulator with `--sim --sensor as7341`.
- The logger takes the band list from the chip: CSV columns, `datasets.tsv` (bands read back from its
  header), the JSON (`bands_nm` live, `mean.nm` per dataset) and the CSV comment name the chip's own
  bands. `c r g b ir` map to F7 630 / F4 515 / F3 480 / NIR 910 on the AS7341. Photopic lux weights are
  now computed from each band's wavelength (same values as before for the AS7343).
- Page: sensor labels, spectrum title, hint and wavelength range follow the chip's bands; dataset
  curves use their own wavelengths.
- `check_board.sh` reads the AS7341 ID (read-only).
- Tested with all three simulators on the Mac (API, recording, session reload, page), and on the
  board: deployed, the logger finds the AS7341 (ID 0x24), reads all 9 bands at about 2.5 readings per
  second in room light, and the page's LED switch lights the module's LED.
- `tools/board.sh`: dropped `tar -m`, which the board's BusyBox tar rejects (deploy failed on it).

## 2026-11-10 (later) — AS7343 spectral sensor, either chip

- `src/as7343.[ch]`: AS7343 driver (12 bands 405–855 nm via auto-SMUX 18, clear, LED driver) and
  simulator. The logger auto-detects the fitted chip (AS7343 at 0x39, then TCS34725 at 0x29;
  `--sensor` forces one). CSV and `datasets.tsv` gain per-band columns with the AS7343; existing
  columns keep their meaning (c/r/g/b mapped to clear and the nearest bands).
- Page: with the AS7343 the curve card becomes the measured 12-band spectrum (400–880 nm), the Live
  bars show the bands in their colours, the gain list is 1/4/16/64/256, lux is labelled relative, and
  the LED switch drives the chip's LED. With the TCS34725 nothing changes.
- `check_board.sh` looks for both chips. Tested with both simulators on the Mac; the AS7343 driver is
  untested on hardware (no chip yet).

## 2026-11-10 — breakout LED switch

- `tcs_logger --led-gpio N [--led on|off]`: the breakout's LED pin wired to a header GPIO. The page
  gets a **Breakout LED** switch (Sensor box; `/api/settings?led=0|1`, `led` in `/api/live`: -1 = not
  controlled). Each recording's CSV header records `# led=…`. Default wiring is now LED → header 1
  pin 7 (GPIO1_B0, Linux GPIO 40), and `tcs_logger.env` sets `--led-gpio 40`; the LED starts off.
- README: header orientation corrected (the sensor header runs down the left edge, Ethernet side).
- Tested with `--sim` on the Mac (switch, API, CSV header). Not yet tested on the board.
- Page: **Colour curve (estimate)** card under the lux histogram: a smooth curve over 400–700 nm fitted
  through the R/G/B readings (live and each dataset), with a "shape only" option. Three channels, so it
  is an estimate of the colour balance, not a spectrum. Checked with `--sim` in the browser.

## 2026-11-07 (evening) — plug and play over USB

- Any laptop with default network settings can reach the board over USB: the image runs a DHCP server
  on `usb0` (`dnsmasq`, `S51dnsmasq`) that gives the laptop 172.32.0.1/16 with no router and no DNS,
  so its internet connection is unaffected. The board stays at 172.32.0.70; the NCM gadget is unchanged.
  `dhcpcd` is kept off `usb0`. No more `networksetup -setmanual` on the Mac.
- `tcs_logger`: `--port` can be given more than once (S99tcs_logger serves :80 and :8081).
- `luckfox-mdns` (`src/luckfox_mdns.c`, `S52mdns`), in both images: answers luckfox.local on every
  interface, so the page is at http://luckfox.local/ and SSH at root@luckfox.local.
- SSH password login: root / `luckfox` (Luckfox's factory password), over USB and any other network.
  The built-in key still works. Plug in a laptop and `ssh root@luckfox.local`.
- The bare image (`--bare`) gets all of this too: a plug-and-play base for other projects.
- Flashed to the board and checked from the Mac (2026-11-08): dnsmasq serving DHCP on usb0, page on :80
  and :8081, `luckfox.local` resolving, SSH by name and password login (root / luckfox); with the Mac
  on automatic it got 172.32.0.1 by DHCP at 7 s after boot, no router, Wi-Fi default route kept. Found and fixed: macOS waited 5 s on every
  `luckfox.local` lookup for an IPv6 answer; `luckfox-mdns` now answers AAAA queries with an NSEC
  record ("A only"), and lookups take ~5 ms. S52mdns and S99tcs_logger detach their restart loop from
  the caller's output (starting them over SSH used to hang the session).
- Fix in `S99usb0config`: its retry counter was never reset, so after a few unplug/replug cycles usb0
  no longer got its address back. It now also restarts dnsmasq should it have died.

## 2026-11-07 (later) — fresh histogram-only Buildroot install

- The board was wiped and flashed with **this project's own Buildroot image** (`tools/build_image.sh`,
  `tools/flash.sh`). The Ubuntu system and the YOLO26n/YOLO11s detectors are gone. Built from a copy
  of the SDK volume (`luckfox-sdk-tcs`); `luckfox_buildroot_yolo` and its `luckfox-sdk` volume are unchanged.
- The image is the stock Luckfox kernel and Buildroot, with rkipc, telnet and Samba off. It has I2C2_M0
  on, the root filesystem mounted read-write, a USB **NCM** link (board 172.32.0.70, the YOLO board's
  method), SSH key login only (every password locked), and the logger started at boot.
- **Bare image** for other projects: `tools/build_image.sh --bare` is the same system without the logger.
- Fix: Luckfox's `luckfox-config` couldn't enable I2C2 on this SDK's device tree. It reads the node path
  twice (from `/aliases` and `/__symbols__`), so the overlay it generates fails to parse. The image ships a
  copy patched to keep the first match.
- `tools/board.sh` now defaults to `root@172.32.0.70`; `BOARD=usb` (the ADB tunnel) remains for the
  factory Ubuntu image.

## 2026-11-07 — installed on the board

- The board runs Luckfox's **Ubuntu 22.04** image (systemd), not Buildroot. Added `tcs_logger.service`;
  the installer uses it when systemd is present, otherwise the init script.
- SSH over USB is now **tunnelled through ADB** (`BOARD=usb`, the default; key login). The YOLO board's
  RNDIS→NCM method was tried first. This kernel has no NCM/ECM gadget, so the factory USB script was put
  back (saved as `/root/S50usbdevice.rndis.orig` on the board).
- Installed and running: service enabled, page served on :8081. **The sensor isn't wired yet**, so it shows
  "no answer: check wiring". Timeouts now get that hint too.
- Tool transport fixes: no macOS xattrs in tar, and file times are not restored (the board clock is unreliable).

## 2026-10-30 (later) — sessions and free-text labels

- Recordings are now **datasets in sessions**. The label is free text typed on the page (e.g. "glasses
  lens, not blue filter", up to 80 characters). Each press of Record starts a new numbered dataset with
  that label, and the same label can be recorded any number of times.
- **New session** button: starts the next `session-NNN_<time>/` folder. Earlier sessions are never
  changed or deleted. Each session keeps a `datasets.tsv` index. At start-up the newest session is
  resumed, with its datasets and histograms reloaded.
- Page: the histogram overlays every dataset of the session (click to hide or show), a datasets table
  with a selectable reference and C/R/G/B %, and a list of every session on the board with downloads
  (per dataset, or a whole session as one CSV).
- CSV gains `dataset` and `label` columns (labels quoted when they contain a comma). File format v2.
- `compare_ab.py`: `--session DIR`, `--latest-session ROOT`, `--ref N`. `pull_logs.sh` copies session
  folders.

## 2026-10-30 — first version

- New project for a new Luckfox Pico Ultra on the factory Buildroot image, with a TCS34725 on header
  I2C2_M0 (SCL GPIO1_A0, SDA GPIO1_A1). Build tooling, code style and the web page's look come from
  `luckfox_buildroot_yolo` (that project is unchanged).
- `tcs_logger` (C, static, uclibc): TCS34725 over i2c-dev, sampled on the AINT flag (persistence 0),
  DN40 lux/CCT, counts normalised per ms·gain, saturation flag, optional auto-gain. Log-binned lux
  histogram (10 bins/decade, 0.01 lux to 1e6), live and per label. Labelled CSV recordings with an
  optional fixed duration, plus a `_hist.csv` per recording. Web page and JSON API on :8081.
- Factory-board install over ADB (`tools/deploy.sh`): enables I2C2 through `/etc/luckfox.cfg`
  (`luckfox-config`, applied at boot), adds a boot script, and reboots once on the first install.
  `tools/open_page.sh` forwards the page to http://localhost:8081.
- `analysis/compare_ab.py`: per-channel statistics, transmission ratios with 95% CI and Welch's t,
  and histogram, channel and time-series plots.
- Tested: unit tests, the simulated sensor end to end (A/B recordings, API, page, analysis and plots),
  and the cross-compile. **Not yet run on real hardware.**
