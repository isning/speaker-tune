# Changelog

All notable changes to `speaker-tune` are documented in this file.

## [0.2.0] - 2026-12-08

### Added
- WirePlumber 0.5+ real-time volume synchronization (`speaker-tune-volume-sync.lua` and NixOS `services.speaker-tune.volumeFeedback.enable`) feeding physical sink dB gain into LADSPA port `System Volume dB`.
- ISO 226 (Suzuki & Takeshima 2004) volume-linked equal-loudness compensation stage and `"Loudness Comp Enable"` control port (`auto` / `on` / `off`).
- `<volume-leveler-drc-enable>` XML parser support and EBU-R128-gated short-term upward Volume Leveler DRC (`+2.4 dB` ceiling below `-10 dBFS` post-VL).
- Constant-Q critical-band normalization, Duplex-Theory regularized dipole XTC, and FDN 240 Hz / 5–10 kHz bandpass damping.
- Non-NixOS WirePlumber drop-in (`examples/60-speaker-tune-wireplumber.conf`), `/etc/speaker-tune/ctl.json` template (`examples/ctl.json`), `make uninstall`, `-V`/`--version` CLI flags, architecture/XML/SOF documentation under `docs/`, and GitHub Actions CI.

### Changed
- Modularized C sources into [`src/ladspa_abi.h`](src/ladspa_abi.h), `speaker_tune_fft.{h,c}`, `speaker_tune_dsp.{h,c}`, and a thin LADSPA wrapper in `src/speaker_tune_ladspa.c`, exporting only `ladspa_descriptor`.
- Unified Nix derivation builds directly around `Makefile`.
- Executed XML `mb-compressor` pre-volume inside LADSPA whenever volume feedback is active while keeping SOF `Post Mixer Analog Music MBDRC switch` off, preserving full pre-volume dynamics parity across profiles.

## [0.1.0] - 2026-12-07

### Added
- Initial release with device-independent LADSPA plugin (`speaker_tune_speaker`, `speaker_tune_headphone`, `speaker_tune`), runtime expat XML loader, `speaker-tune-ctl`, `speaker-tune-sof-tplg`, NixOS module, and PipeWire integration tests.
