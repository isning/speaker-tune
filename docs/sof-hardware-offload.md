# SOF4 IPC4 Hardware Offload Guide

When `hardwareOffload.enable = true`, `speaker-tune` moves fixed speaker calibration (Audio Optimizer EQ, VolMax boost, and 3-band loudspeaker excursion safety) into the Intel SOF4 IPC4 DSP firmware on `pipeline.2`.

## What `speaker-tune-sof-tplg` Patches

[`tools/speaker-tune-sof-tplg.py`](../tools/speaker-tune-sof-tplg.py) decompiles a base `.tplg` via `alsatplg`, rewrites `pipeline.2` (`Speaker HDA Analog Playback`), preserves original widget pipeline indexes, recompiles with `alsatplg`, and runs binary/mathematical round-trip verification:

```text
Before:
  mixout.2.1 -> gain.2.1 -> eqiir.2.1 -> eqfir.2.1 -> drc.2.1 -> dai-copier.HDA.Analog.playback

After:
  mixout.2.1 -> gain.2.1 -> eqiir.2.1 (10-biquad AO + preamp)
    -> multiband_drc.2.1 (Post Mixer Analog Music MBDRC)
    -> multiband_drc.2.2 (Post Mixer Analog Reg MBDRC, 3-band LR4 safety + VolMax/preamp restore)
    -> dai-copier.HDA.Analog.playback
```

### DSP Blob Construction

1. **`eqiir.2.1` (`Post Mixer Analog Playback IIR Eq bytes`)**:
   - Fits a 10-stage cascaded peaking biquad EQ (`scipy.optimize.least_squares`) + headroom preamp against the 20-band `audio-optimizer-bands` curve of `--profile` (default `movie`), quantized to SOF Q2.30 fixed-point coefficients.
2. **`multiband_drc.2.1` (`Post Mixer Analog Music MBDRC bytes` & `... switch`)**:
   - Translates up to 4 `<mb-compressor-tuning>` groups from `--music-profile` (merging tail groups above band 2 into a 3-band SOF crossover) with thresholds shifted by the IIR preamp.
3. **`multiband_drc.2.2` (`Post Mixer Analog Reg MBDRC bytes` & `... switch`)**:
   - Builds a 3-band Linkwitz-Riley LR4 crossover (`sub` / `woofer` / `tweeter` boundaries derived from `regulator-tuning/threshold_high`), verifies `< 0.001 dB` crossover summation error, solves exact SOF thresholds for speaker excursion ceilings, and restores `-preamp_db + volmax_boost_db`.

## Interaction with PipeWire Volume Feedback

Because SOF `pipeline.2` places `eqiir` and both `multiband_drc` widgets **downstream** of `gain.2.1` (the hardware playback volume control), enabling SOF `Music MBDRC` at normal listening volumes (e.g. `-30 dB` system volume) causes compressor thresholds calibrated in the pre-volume domain to never trigger or trigger inconsistently across profiles.

Therefore, by design:

- When **PipeWire + WirePlumber volume feedback is active** (`System Volume dB <= 0.5`), `speaker-tune.so` runs XML `mb-compressor` **pre-volume** inside PipeWire (with an `AO^2`-weighted sidechain so dynamic tracking matches post-AO speaker energy), and `speaker-tune-ctl` keeps `Post Mixer Analog Music MBDRC switch` **off** at runtime.
- Your ALSA UCM (`BootSequence` / `EnableSequence`) should also initialize `Post Mixer Analog Music MBDRC switch` to `off` (while keeping `Post Mixer Analog Reg MBDRC switch` `on` for downstream hardware protection).
- When switching to `Profile == off (0)` or `speaker-tune-ctl bypass on`, `speaker-tune-ctl` caches the active `Post Mixer Analog Playback IIR Eq bytes` TLV payload to `$XDG_STATE_HOME/speaker-tune/active-eqiir-card<N>.bin`, writes the stock unity-bypass 120-byte IIR blob, and turns `Reg MBDRC switch` off; restoring `bypass off` writes the cached IIR bytes back without rebooting.

## Verification & Troubleshooting

1. **Inspect active ALSA & PipeWire state**:
   ```sh
   speaker-tune-ctl status
   ```
   Healthy offload output shows `HardwareOffload=1.0`, `SysVol=-xx.xdB`, `Reg=True`, `Music=False`, and `IIR=...B (active)`.
2. **Custom ALSA control names**:
   If your topology uses different mixer/TLV control names, override `alsa_controls` in `/etc/speaker-tune/ctl.json` (or `endpoints.<name>.hardwareOffload.alsaControls` in NixOS) with keys `iirBytes`, `regSwitch`, and `musicSwitch`.
3. **Standalone CLI patching test**:
   ```sh
   speaker-tune-sof-tplg \
     --base-tplg /path/to/stock.tplg \
     --xml /path/to/calibration.xml \
     --out-tplg /tmp/patched.tplg
   ```
   By default this immediately runs `alsatplg` round-trip verification (`--no-verify` disables it).
