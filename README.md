# speaker-tune

Device-independent Linux audio enhancement and speaker protection LADSPA plugin (`speaker_tune.so`), PipeWire in-place filter-graph module, unified runtime CLI (`speaker-tune-ctl`), and SOF4 IPC4 DSP topology patcher (`speaker-tune-sof-tplg`) calibrated at runtime from an external XML file.

## Features

- **In-place PipeWire filter-graph (`audioconvert.filter-graph.0`) + WirePlumber volume feedback**: attaches directly to physical `Audio/Sink` nodes without creating a second virtual sink, running pre-volume at `< 0.6%` CPU per stereo 48 kHz stream:
  1. ITU-R BS.1770-4 / EBU R128 Gated Volume Leveler + Transient Preservation + ISO 226 Volume-Linked Equal-Loudness Compensation
  2. Intelligent EQ (20-band adaptive spectral tilt)
  3. Dialog Enhancer (3-8 Hz syllabic modulation, SFM tonality, coherence gating & clarity ducking)
  4. Speaker Surround Virtualizer (Tikhonov-regularized spherical-head XTC + 4-ch orthonormal FDN)
  5. Content-Adaptive Steering (`mi-*-steering` for `dynamic` profile adaptation)
  6. Software Audio Optimizer, 1..4-group Multi-Band Compressor, and Makeup Boost (active when `Hardware Offload == 0`)
  7. Volume-aware 20-band C1 soft-knee Multiband Regulator with timbre preservation + `-0.20 dBFS` safety limiter
- **Optional SOF4 IPC4 Hardware Offload (`hardwareOffload.enable = true`)**:
  - `speaker-tune-sof-tplg` patches SOF topology `pipeline.2` into 10-biquad `eqiir.2.1`, Stage 1 Music `multiband_drc.2.1`, and Stage 2 3-band LR4 safety `multiband_drc.2.2`.
  - When `Hardware Offload == 1`, PipeWire skips redundant software Audio Optimizer, MBC, and default Regulator stages (offloaded to SOF `eqiir` + `multiband_drc`), while preserving manual `Regulator Enable = 1` override with downstream excitation sidechain prediction.
- **Multi-endpoint & Regex Support**: configure speakers and headphones independently with role-specific XMLs, profile defaults, and `~regex` PipeWire `node.name` matching.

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

Import `speaker-tune.nixosModules.default` and optionally apply `speaker-tune.overlays.default` (otherwise `services.speaker-tune.package` falls back cleanly to building directly from the module):

```nix
{ speaker-tune, ... }:
{
  imports = [ speaker-tune.nixosModules.default ];
  nixpkgs.overlays = [ speaker-tune.overlays.default ];

  services.speaker-tune = {
    enable = true;
    calibrationXml = ./calibration.xml;
    endpoints.speaker = {
      # Check your target sink node.name via `wpctl status` or `pw-dump`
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
    calibrationXml = ./calibration.xml;
    defaultEndpoint = "speaker";

    endpoints = {
      speaker = {
        # Inspect node.name via `pw-dump` and card ID via `cat /proc/asound/cards`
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
        };
      };
    };
  };
}
```

### Standalone SOF Topology Helper (`lib.patchSofTopology`)

If your host uses a custom topology derivation (such as a custom UCM / kernel module setup), call `speaker-tune.lib.patchSofTopology` or `pkgs.speaker-tune-sof-tplg`:

```nix
patchedFirmware = speaker-tune.lib.patchSofTopology {
  inherit pkgs;
  baseTopology = ./base.tplg;
  calibrationXml = ./calibration.xml;
  outputFilename = "speaker-tune.tplg";
};
```

## Runtime Control (`speaker-tune-ctl`)

```sh
speaker-tune-ctl endpoints                  # list configured endpoints (* = default)
speaker-tune-ctl status                     # inspect default endpoint state (+ ALSA switches)
speaker-tune-ctl -e headphone profile music # switch a specific endpoint to music
speaker-tune-ctl profile movie              # off | movie | dynamic | music | game | voice
speaker-tune-ctl bypass on                  # save active profile & switch to bit-exact bypass
speaker-tune-ctl bypass off                 # restore saved profile
speaker-tune-ctl leveler auto               # auto | on | off (also: virtualizer, regulator, loudness)
```

## Standard Linux Build (`make`)

Requires `gcc`, `gnumake`, `libexpat` headers (`expat-devel` / `libexpat1-dev`), and `python3` (`numpy`, `scipy`, and `alsatplg` if running `speaker-tune-sof-tplg`):

```sh
make
make check
sudo make install PREFIX=/usr/local
```

## XML Calibration Layout

Calibration files follow the structure in `examples/calibration.xml`:

- `<constant>`: 20-band frequency table (`<band_20_freq fs_48000="..."/>`) and reusable 20-band presets (`<ieq_balanced target="..."/>`).
- `<endpoint type="internal_speaker|headphone" operating_mode="normal">`: contains `<profile type="off|movie|dynamic|music|game|voice">` with `<tuning-cp>` (Leveler, IEQ, Dialog Enhancer, Surround Virtualizer, VolMax) and `<tuning-vlldp>` (Audio Optimizer, Multiband Regulator thresholds, 1..4-group Multi-Band Compressor).
