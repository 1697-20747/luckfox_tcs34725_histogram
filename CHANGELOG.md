# Changelog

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
