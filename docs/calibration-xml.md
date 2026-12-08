# Calibration XML Reference

`speaker_tune_xml.c` parses calibration XML files at `instantiate()` time via `libexpat`, and `speaker-tune-sof-tplg.py` reads the same schema when patching SOF4 topologies. An example file is provided in [`examples/calibration.xml`](../examples/calibration.xml).

## Environment Lookup Precedence

1. **XML file path**:
   - Role-specific env var first: `SPEAKER_TUNE_SPEAKER_XML` (`speaker_tune_speaker`) or `SPEAKER_TUNE_HEADPHONE_XML` (`speaker_tune_headphone`)
   - Shared fallback env var: `SPEAKER_TUNE_XML`
   - Built-in default path: `/etc/speaker-tune/calibration.xml`
2. **Endpoint role (`<endpoint type="...">`)**: fixed by descriptor label for `speaker_tune_speaker` (`internal_speaker`) and `speaker_tune_headphone` (`headphone`), or read from `SPEAKER_TUNE_ENDPOINT` (default `internal_speaker`) for generic `speaker_tune`.
3. **Operating mode (`<endpoint operating_mode="...">`)**: read from `SPEAKER_TUNE_MODE` (default `normal`).

If no file exists or no `<profile>` matches, `speaker-tune` initializes neutral fallback defaults and keeps audio flowing safely.

## Top-Level Structure & Units

```xml
<?xml version="1.0" encoding="utf-8"?>
<audio_tuning>
  <constant>
    <band_20_freq fs_48000="47, 141, 234, ..."/>
    <array_20_zero target="0, 0, ..."/>
    <ieq_balanced target="-32, -16, ..."/>
  </constant>
  <endpoint type="internal_speaker" operating_mode="normal">
    <profile type="movie">
      <tuning-cp>...</tuning-cp>
      <tuning-vlldp>...</tuning-vlldp>
    </profile>
  </endpoint>
</audio_tuning>
```

### Fixed-Point Conventions

| Quantity | XML Representation | Runtime Conversion |
|---|---|---|
| Gains / thresholds | `1/16 dB` integer (`32` = `+2.0 dB`, `-320` = `-20.0 dB`) | `val / 16.0` |
| Compression ratio | Q15 inverse slope (`val`) | `32768.0 / val` (`<=0` -> `100:1`, `>=32767` -> `1:1`) |
| Attack / release | Milliseconds integer | `val / 1000.0` seconds |
| Virtualizer angle | Integer degrees | Clamped to `5..45°` |

## Supported Tags

### `<constant>`

- `<band_20_freq fs_48000="..."/>`: 20 center frequencies in Hz (used by `speaker-tune-sof-tplg` to derive crossover boundaries; LADSPA uses the matching 48 kHz 20-band table `ST_F20_HZ`).
- `<preset_name target="..."/>` (or `value="..."`): 20-element reusable `1/16 dB` preset array. Any tag whose name starts with `ieq_` is also registered as a selectable Intelligent EQ target curve (automatically zero-meaned).

### `<profile type="...">`

Recognized `type` attributes: `off`, `movie`, `dynamic`, `music`, `game`, `voice`. Unknown profile names are ignored.

### `<tuning-cp>`

| Tag | Unit / Type | Default | Meaning |
|---|---|---|---|
| `<volume-leveler-enable value="..."/>` | bool (`0/1`) | `0` | Enable Stage 1a Volume Leveler |
| `<volume-leveler-drc-enable value="..."/>` | bool (`0/1`) | `0` | Enable upward VL-DRC below `-10 dBFS` post-VL |
| `<volume-leveler-amount value="..."/>` | scalar (`0..10`) | `0` | Volume Leveler strength |
| `<volume-leveler-in-target value="..."/>` | `1/16 dB` | `-320` (`-20 dB`) | Leveler target loudness (dBFS) |
| `<ieq-enable value="..."/>` | bool (`0/1`) | `0` | Enable Stage 2 Intelligent EQ |
| `<ieq-amount value="..."/>` | scalar (`0..16`) | `0` | Intelligent EQ depth |
| `<ieq-bands-set preset="..." \| value="..."/>` | 20-int / preset name | curve `0` | Select or inline a 20-band IEQ target curve |
| `<dialog-enhancer-enable value="..."/>` | bool (`0/1`) | `0` | Enable Stage 3 Dialog Enhancer |
| `<dialog-enhancer-amount value="..."/>` | scalar (`0..16`) | `0` | Dialog Enhancer strength |
| `<output-mode-partial-surround-virtualizer-enable value="..."/>` | bool (`0/1`) | `0` | Enable Stage 4 XTC + 4-ch FDN |
| `<surround-boost value="..."/>` | `1/16 dB` | `0` | XTC peak / ILD & FDN wet boost |
| `<virtualizer-front-speaker-angle value="..."/>` | degrees | `10` | Physical speaker half-angle (`5..45°`) driving dipole XTC spacing |
| `<mi-dialog-enhancer-steering-enable value="..."/>` | bool (`0/1`) | `0` | Steer DE amount via Voice/Music/Movie weights |
| `<mi-dv-leveler-steering-enable value="..."/>` | bool (`0/1`) | `0` | Steer VL boost & cut weights via content classifier |
| `<mi-ieq-steering-enable value="..."/>` | bool (`0/1`) | `0` | Steer IEQ depth via content classifier |
| `<mi-surround-compressor-steering-enable value="..."/>` | bool (`0/1`) | `0` | Steer FDN ambience compression scaling |
| `<mi-virt-steering-enable value="..."/>` | bool (`0/1`) | `0` | Steer XTC/FDN strength via content classifier |
| `<volmax-boost value="..."/>` | `1/16 dB` | `0` | Pre-regulator VolMax makeup boost (applied in LADSPA when `hw=0`, or in SOF Stage 2 when `hw=1`) |
| `<regulator-relaxation-amount value="..."/>` | `1/16 dB` | `0` | Raises soft-knee lower threshold up to `+12 dB` toward `threshold_high` |

### `<tuning-vlldp>`

| Tag | Unit / Type | Default | Meaning |
|---|---|---|---|
| `<audio-optimizer-enable value="..."/>` | bool (`0/1`) | `0` | Enable speaker frequency-response correction |
| `<audio-optimizer-bands>` -> `<ch_00 .../>`, `<ch_01 .../>` | 20-int `1/16 dB` | `0` | Per-channel 20-band EQ (`ch_01` copies `ch_00` if omitted) |
| `<regulator-speaker-dist-enable value="..."/>` | bool (`0/1`) | `0` | Enable Multiband Regulator |
| `<regulator-timbre-preservation value="..."/>` | `1/16` (`0..16`) | `12` (`0.75`) | Coupled gain-reduction link strength across non-isolated bands |
| `<regulator-distortion-slope value="..."/>` | `1/16` (`0..16`) | `16` (`1.0`) | Over-threshold limiting slope |
| `<regulator-tuning>` -> `<threshold_high>`, `<threshold_low>`, `<isolated_band>` | 20-int / preset | `0`, `-192`, `0` | Per-band high/low excursion limits (`1/16 dB`) and isolation mask (`0/1`) |
| `<mb-compressor-enable value="..."/>` | bool (`0/1`) | `0` | Enable XML Multi-Band Compressor |
| `<mb-compressor-tuning>` -> `<group_count value="1..4"/>`, `<band_group_0..3 value="..."/>` | 6 CSV ints each | `0` groups | `xover_band_idx, thresh_16dB, inv_ratio_q15, attack_ms, release_ms, makeup_16dB` |
