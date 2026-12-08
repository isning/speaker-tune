# speaker-tune

Device-independent Linux audio enhancement and speaker protection suite calibrated at runtime from an external XML profile:

- **`speaker_tune.so`** — hard-real-time LADSPA v1.1 DSP plugin (`< 0.6%` CPU per stereo 48 kHz stream) attached in-place to PipeWire sinks via `audioconvert.filter-graph.0` without creating extra virtual sinks.
- **`speaker-tune-volume-sync.lua`** — WirePlumber 0.5+ Lua script feeding real-time endpoint volume (`dB`) back into the pre-volume LADSPA filter-graph for ISO 226 equal-loudness compensation and volume-aware protection.
- **`speaker-tune-ctl`** — unified runtime CLI to switch tuning profiles, toggle live bypass, override individual DSP stages, and synchronize SOF ALSA mixer switches/TLV payloads.
- **`speaker-tune-sof-tplg`** — offline SOF4 IPC4 topology patcher (`eqiir` + dual `multiband_drc`) for optional DSP hardware offload.

## Signal Flow Overview

```text
  PipeWire Stream
        │
        ▼  (pre-volume in-place filter-graph, 1024-pt / 512-hop 48 kHz WOLA)
  ┌─────────────────────────────────────────────────────────────────────┐
  │ speaker_tune.so                                                     │
  │  Stage 1a: EBU R128 Volume Leveler + VL-DRC + dynamic contour       │
  │  Stage 1b: ISO 226 volume-linked equal-loudness (78 phon ref)       │
  │  Stage 2:  Constant-Q 20-band Intelligent EQ                        │
  │  Stage 3:  SFM & 3-8 Hz syllabic Dialog Enhancer + Side ducking     │
  │  Stage 4:  Duplex-Theory XTC Surround Virtualizer + 4-ch FDN        │
  │  Stage 5a: Pre-volume XML 1..4-group Multi-Band Compressor (+VolMax)│
  │  Stage 5b: Volume-aware 20-band C1 Multiband Regulator + Limiter    │
  └─────────────────────────────────────────────────────────────────────┘
        │                                    ▲
        ▼                                    │ SysVol dB + VolumeFeedback
  PipeWire Sink Volume ────────────────► WirePlumber (`api.mixer`)
        │
        ├──[ Hardware Offload = 0 ]──► ALSA / Hardware DAC
        │     (SW AO + VolMax + MBC + Regulator run in LADSPA)
        │
        └──[ Hardware Offload = 1 ]──► SOF4 DSP (`pipeline.2`)
              • eqiir.2.1: 10-biquad XML Audio Optimizer + preamp
              • multiband_drc.2.1: Music MBDRC (kept OFF when PipeWire runs pre-vol MBC)
              • multiband_drc.2.2: 3-band LR4 safety Regulator + VolMax restore
```

See [docs/architecture.md](docs/architecture.md) for per-stage DSP details, [docs/calibration-xml.md](docs/calibration-xml.md) for XML tag semantics, and [docs/sof-hardware-offload.md](docs/sof-hardware-offload.md) for SOF4 offload integration.

## Features

- **In-place PipeWire Filter-Graph (`audioconvert.filter-graph.0`)**: attaches directly to physical `Audio/Sink` nodes via `node.rules`, preserving bit-exact memcpy bypass when `Profile == off (0)`.
- **WirePlumber Real-Time Volume Feedback**: `speaker-tune-volume-sync.lua` synchronizes sink channel volumes (`cubic` or `linear` scale -> dBFS) into `"System Volume dB"` so ISO 226 loudness compensation and Multiband Regulator excursion prediction track system volume accurately.
- **Pre-Volume Dynamics Parity**: when volume feedback is active, XML `mb-compressor` runs pre-volume inside LADSPA (even in Hardware Offload mode, while SOF `Post Mixer Analog Music MBDRC switch` stays `off`) so profile thresholds remain immune to post-volume attenuation.
- **Multi-Endpoint & Regex Matching**: configure internal speakers and headphones independently with role-specific XML files, default profiles, feature overrides, and `~regex` PipeWire `node.name` matchers.
- **SOF4 IPC4 Hardware Offload (`hardwareOffload.enable = true`)**: `speaker-tune-sof-tplg` fits 10-biquad `eqiir.2.1` + builds dual `multiband_drc` blobs and verifies compiled topologies via `alsatplg` round-trip checks.

## NixOS Flake Integration

Add `speaker-tune` to your flake inputs:

```nix
{
  inputs = {
    nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
    speaker-tune = {
      url = "github:isning/speaker-tune";
      inputs.nixpkgs.follows = "nixpkgs";
    };
  };
}
```

### Single-Endpoint Configuration

Import `speaker-tune.nixosModules.default` and optionally apply `speaker-tune.overlays.default` (otherwise `services.speaker-tune.package` builds directly from the module):

```nix
{ speaker-tune, ... }:
{
  imports = [ speaker-tune.nixosModules.default ];
  nixpkgs.overlays = [ speaker-tune.overlays.default ];

  services.speaker-tune = {
    enable = true;
    calibrationXml = ./calibration.xml;
    endpoints.speaker = {
      # Inspect target sink `node.name` via `wpctl status` or `pw-dump`
      nodeTarget = "alsa_output.<your-speaker-sink>";
      defaultProfile = "movie";
    };
  };
}
```

### Multi-Endpoint + SOF4 Hardware Offload Example

```nix
{ speaker-tune, pkgs, ... }:
{
  imports = [ speaker-tune.nixosModules.default ];
  nixpkgs.overlays = [ speaker-tune.overlays.default ];

  services.speaker-tune = {
    enable = true;
    volumeFeedback.enable = true;
    calibrationXml = ./calibration.xml;
    defaultEndpoint = "speaker";

    endpoints = {
      speaker = {
        # Inspect `node.name` via `pw-dump` and card ID via `cat /proc/asound/cards`
        nodeTarget = "alsa_output.<your-speaker-sink>";
        role = "internal_speaker";
        defaultProfile = "movie";
        hardwareOffload = {
          enable = true;
          alsaCard = "<your-alsa-card>";
          # Optional: patch a base .tplg/.tplg.zst and install into hardware.firmware:
          # baseTopology = ./base.tplg;
          # topologyFilename = "speaker-tune.tplg";
        };
      };

      headphone = {
        nodeTarget = ''~alsa_output\..*Headphones.*'';
        role = "headphone";
        calibrationXml = ./headphone-calibration.xml;
        defaultProfile = "music";
        overrides = {
          leveler = "auto";
          virtualizer = "off";
          loudness = "auto";
        };
      };
    };
  };
}
```

### Standalone SOF Topology Helper (`lib.patchSofTopology`)

For hosts with custom UCM or firmware derivations, call `speaker-tune.lib.patchSofTopology` or `pkgs.speaker-tune-sof-tplg`:

```nix
patchedFirmware = speaker-tune.lib.patchSofTopology {
  inherit pkgs;
  baseTopology = ./base.tplg;
  calibrationXml = ./calibration.xml;
  outputFilename = "speaker-tune.tplg";
};
```

## Standard Linux Build (`make`)

Requires `gcc`, `gnumake`, `libexpat` development headers (`expat-devel` / `libexpat1-dev`), and `python3` (`numpy`, `scipy`, plus `alsatplg` from `alsa-utils` for `speaker-tune-sof-tplg`).

```sh
make
make check
sudo make install PREFIX=/usr/local
```

Then configure PipeWire, WirePlumber, and `speaker-tune-ctl`:

1. Place your device calibration XML at `/etc/speaker-tune/calibration.xml` (template in [examples/calibration.xml](examples/calibration.xml)).
2. Copy [examples/60-speaker-tune.conf](examples/60-speaker-tune.conf) to `~/.config/pipewire/pipewire.conf.d/` (or `/etc/pipewire/pipewire.conf.d/`) and update `node.name` to match your sink (`wpctl status` / `pw-dump`).
3. Ensure `LADSPA_PATH` seen by PipeWire includes `/usr/local/lib/ladspa`.
4. Copy [examples/60-speaker-tune-wireplumber.conf](examples/60-speaker-tune-wireplumber.conf) to `~/.config/wireplumber/wireplumber.conf.d/` and ensure `speaker-tune-volume-sync.lua` is in `~/.config/wireplumber/scripts/` (or `/usr/share/wireplumber/scripts/`).
5. Optionally copy [examples/ctl.json](examples/ctl.json) to `/etc/speaker-tune/ctl.json` (or point `SPEAKER_TUNE_CTL_CONFIG` to it) so `speaker-tune-ctl` finds endpoints without `--node`.

## Runtime Control (`speaker-tune-ctl`)

```sh
speaker-tune-ctl --version                   # print version
speaker-tune-ctl endpoints                   # list configured endpoints (* = default)
speaker-tune-ctl status                      # inspect default endpoint controls (+ ALSA switches)
speaker-tune-ctl -e headphone profile music  # switch a specific endpoint to music
speaker-tune-ctl profile movie               # off | movie | dynamic | music | game | voice
speaker-tune-ctl bypass on                   # save active profile & switch to bit-exact bypass
speaker-tune-ctl bypass off                  # restore saved profile
speaker-tune-ctl leveler auto                # auto | on | off (also: virtualizer, regulator, loudness)
```

## Repository Layout

| Path | Purpose |
|---|---|
| `src/` | Modular C LADSPA adapter, FFT/perceptual tables, DSP pipeline core, and expat XML parser |
| `tools/` | `speaker-tune-ctl.py`, `speaker-tune-sof-tplg.py`, and `speaker-tune-volume-sync.lua` |
| `nix/` | NixOS module (`module.nix`), PipeWire/WirePlumber config builders, and SOF topology helper |
| `examples/` | Calibration XML template, non-NixOS PipeWire/WirePlumber drop-ins, and `ctl.json` |
| `tests/` | Standalone DSP/LADSPA unit suite and live PipeWire + WirePlumber integration harness |
| `docs/` | Architecture, calibration XML reference, and SOF4 hardware offload guide |

## Development & Verification

```sh
# Fast C/LADSPA DSP & ABI verification
make check

# Full Nix flake check (C unit tests, SOF tool check, PipeWire+WirePlumber integration, NixOS module assertions)
nix flake check --no-write-lock-file -L
```

See [CHANGELOG.md](CHANGELOG.md) for release notes. Licensed under the [MIT License](LICENSE).
