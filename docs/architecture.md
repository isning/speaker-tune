# Architecture & Signal Flow

`speaker-tune` splits real-time psychoacoustic conditioning (in a PipeWire pre-volume LADSPA filter-graph), system volume observation (in WirePlumber), and optional fixed loudspeaker protection/EQ (in SOF4 DSP hardware offload).

## Signal Flow

```mermaid
flowchart LR
    PW["PipeWire Client Audio"] --> LADSPA["speaker_tune.so (WOLA 1024/512 @ 48kHz)"]
    WP["WirePlumber mixer-api"] -->|"System Volume dB"| LADSPA
    LADSPA -->|"Bypass when Profile=off"| VOL["PipeWire Sink Channel Volume"]
    VOL -->|"hw=0 (Software)"| DAC["ALSA Playback / Codec"]
    VOL -->|"hw=1 (SOF Offload)"| IIR["SOF eqiir.2.1 (10-biquad AO + preamp)"]
    IIR --> MMBC["SOF multiband_drc.2.1 (Music MBDRC, OFF when VF active)"]
    MMBC --> REG["SOF multiband_drc.2.2 (3-band LR4 Regulator + VolMax)"]
    REG --> DAI["dai-copier / Codec"]
```

## Source Modules (`src/`)

| Module | Responsibility |
|---|---|
| [`src/ladspa_abi.h`](../src/ladspa_abi.h) | Self-contained LADSPA v1.1 ABI structs/flags and `ST_EXPORT` visibility macro (only `ladspa_descriptor` is exported). |
| [`src/speaker_tune_tables.h`](../src/speaker_tune_tables.h) | 20-band auditory center frequencies (`ST_F20_HZ`), Dialog Enhancer weights, published ISO 226 (2004) tables, FFT bin mappings, VL contour slopes/alphas, and 4-ch orthonormal FDN coefficients. Zero device-specific XML constants are embedded here. |
| [`src/speaker_tune_fft.h`](../src/speaker_tune_fft.h), [`src/speaker_tune_fft.c`](../src/speaker_tune_fft.c) | Thread-safe `pthread_once` shared table builder (Hann square-root analysis/synthesis window, bit-reversal/twiddle tables, ITU-R BS.1770-4 K-weighting power curve, per-octave band widths, ISO 226 log-interpolated parameters) and in-place 1024-pt complex radix-2 FFT. |
| [`src/speaker_tune_dsp.h`](../src/speaker_tune_dsp.h), [`src/speaker_tune_dsp.c`](../src/speaker_tune_dsp.c) | LADSPA-independent WOLA STFT DSP core cleanly decomposed into per-stage functions with `all_off` bit-exact bypass and instant-attack / 30 ms-release safety limiter. |
| [`src/speaker_tune_xml.h`](../src/speaker_tune_xml.h), [`src/speaker_tune_xml.c`](../src/speaker_tune_xml.c) | Expat streaming XML parser extracting `<constant>` presets and `<endpoint>/<profile>` parameters into `SpeakerTuneCalibration`. |
| [`src/speaker_tune_ladspa.c`](../src/speaker_tune_ladspa.c) | Thin LADSPA adapter resolving runtime XML environment variables, control port overrides, and calling `st_dsp_*`. |

## DSP Processing Stages

The WOLA engine packs stereo `(L, R)` into a single 1024-point complex FFT every 512 samples (`10.67 ms` hop at 48 kHz), unpacks Hermitian L/R spectra into interleaved `StStereoSpec`, runs all active stages per hop, and overlap-adds back to the time domain:

1. **Frame Analysis (`analyze_stft_frame`)**
   - Scans pre-window hop peak (`crest_db = peak_dBFS - l_inst_db`) for transient protection.
   - Computes ITU-R BS.1770-4 K-weighted hop power `l_inst_db`, opening the shared noise gate at `-55.0 dBFS`.
   - Accumulates 20-band Mid (`(L+R)/2`), Side (`(L-R)/2`), and Total spectral energy.

2. **Speech Features & Content-Adaptive Steering (`compute_speech_features`, `compute_mi_steering`)**
   - Combines speech-band ratio, Mid/Side coherence, 80 ms smoothed Spectral Flatness Measure (`sfm`) tonality over bins `7..72` (~328–3375 Hz), and 3–8 Hz syllabic envelope modulation depth (`tau_fast = 20 ms`, `tau_slow = 65 ms`) into `p_speech_raw`.
   - When any `mi-*-steering-enable` flag is active, drives a 3-way classifier (`Voice` / `Music` / `Movie`, `tau = 1.8 s`) that modulates Dialog Enhancer strength, asymmetric Leveler boost/cut weights, Intelligent EQ intensity, and Virtualizer/Surround scaling.

3. **Stage 1a: Volume Leveler (`stage_volume_leveler`)**
   - Momentary (`0.4 s`) + relative-gated short-term (`3.0 s`) EBU R128 loudness tracker with gentle unlock after sustained quiet gaps (`>= 140` hops / ~1.5 s).
   - Asymmetric leveling around `vl_target_db`: boosts below target, leaves a `+4 dB` comfort deadzone above target, and slows downward gain changes on high-crest transients (`crest_db > 10 dB`).
   - When `volume-leveler-drc-enable` is set, adds up to `+2.4 dB` short-term upward DRC for signals still below `-10 dBFS` post-VL.
   - Applies a 20-band dynamic loudness contour (`ST_VOL_EQ_SLOPE_20`, scaled down to `0.35x` when Stage 1b ISO 226 compensation is active).

4. **Stage 1b: ISO 226 Volume-Linked Equal-Loudness Compensation (`stage_iso226_loudness`)**
   - Engages automatically below `-1.0 dB` system volume (unless overridden via `"Loudness Comp Enable"` or `Profile == off`).
   - Evaluates published ISO 226 (Suzuki & Takeshima 2004) equal-loudness deviation from a `78 phon` reference anchored at band 7 (`1031 Hz = 0 dB`), applying `0.45x` partial compensation weighted by `ST_LOUD_BAND_WT` and clamped to `[-2.0, +7.5] dB` to protect sub-bass excursion.

5. **Stage 2: Intelligent EQ (`stage_intelligent_eq`)**
   - Uses constant-Q per-octave critical-band normalization (`band_inv_oct`) rather than unweighted bin sums so wide upper bands do not create artificial bass-cut tilt.
   - Weights active bands smoothly (`max_env - 34 dB .. max_env - 18 dB`), re-centers relative target means, applies `±4.5 dB` `tanh` saturation, and runs a 3-tap `[0.25, 0.50, 0.25]` spectral smoother.

6. **Stage 3: Dialog Enhancer (`stage_dialog_enhancer`)**
   - Scales Mid energy across `ST_DE_WT_20` (up to `+7.5 dB` peak boost) proportionally to speech probability `de_prob`, while gently ducking overlapping Side energy (`-1.5 dB` max) when speech dominates.

7. **Stage 4: Surround Virtualizer & Pre-Volume AO (`stage_apply_spectral_and_virtualizer`)**
   - **Duplex-Theory Regularized Dipole XTC**: replaces unstable `1/H_M` inversion with `L_M * conj(L_S) / (|L_S|^2 + beta_p)`, clamping low-frequency ITD phase below `f_itd` and applying a smooth ILD shelf above `f_itd` across `180 Hz .. 9.5 kHz`.
   - **4-Ch Orthonormal FDN Decorrelator**: injects early-reflection Side energy through a 4x4 orthonormal matrix across delay hops `{1, 2, 3, 4}` with a 240–480 Hz HP / 5–10 kHz HF-damped envelope (`wet <= 0.06`).
   - **Software Audio Optimizer**: applies `ao_bin_lin_l/r` only when `hw_offload == 0`.

8. **Stage 5a & 5b: Multi-Band Compressor, VolMax & Multiband Regulator**
   - **`stage_mb_compressor`**: evaluates 1..4 XML crossover groups using peak-equivalent power (`4 * inv_n2`) plus `volmax_boost_db` in the pre-volume threshold domain; if Audio Optimizer is offloaded to SOF (`!ao_en && prof->ao_enable`), weights the sidechain by `ao^2` so compression tracking matches Windows post-AO dynamics. Runs whenever `(!hw_offload || vol_fb_active) && mbc_enable`.
   - **`stage_multiband_regulator`**: applies per-band soft-knee attenuation above `reg_th_low_db + reg_relaxation_db .. reg_th_high_db`, coupled across non-isolated bands via `reg_timbre_pres`. When `hw_offload == 1`, adds `sys_vol_db`, `ao_db`, `volmax_boost_db` (and predicted `mbc_off` if pre-volume MBC didn't already run) to predict speaker excitation at the transducer.

9. **Safety Limiter (`st_dsp_process_block`)**
   - Per-sample instant-attack / 30 ms-release limiter at `-0.20 dBFS` (`0.9772372`) with a `-0.158 dBFS` (`0.982`) hard ceiling.

## Stage Ownership Matrix

| Stage / Function | SW (`hw=0`) | HW Offload + Vol Feedback (`hw=1, sys_vol<=0.5`) | HW Offload Unlinked (`hw=1, sys_vol>0.5`) |
|---|---|---|---|
| VL / VL-DRC / ISO 226 / IEQ / DE / Virtualizer | LADSPA | LADSPA | LADSPA |
| Audio Optimizer (`ao_db`) + VolMax boost | LADSPA | SOF (`eqiir` + `reg` makeup) | SOF (`eqiir` + `reg` makeup) |
| XML Multi-Band Compressor (`mb-compressor`) | LADSPA (pre-vol) | LADSPA (pre-vol, AO^2 SC) | SOF `multiband_drc.2.1` (if enabled) |
| 20-Band Volume-Aware Regulator | LADSPA | LADSPA (predicts downstream level) + SOF safety | SOF `multiband_drc.2.2` only |
| Hard Peak Safety | LADSPA `-0.20 dBFS` + SOF safety | LADSPA + SOF `multiband_drc.2.2` | SOF `multiband_drc.2.2` |

## LADSPA v1.1 ABI Contract

Three descriptors are exported via `ladspa_descriptor(index)`:

| Index | UniqueID | Label | XML Endpoint Role | Primary Path Env |
|---|---|---|---|---|
| `0` | `0x53505401` | `speaker_tune_speaker` | `internal_speaker` | `SPEAKER_TUNE_SPEAKER_XML` |
| `1` | `0x53505402` | `speaker_tune_headphone` | `headphone` | `SPEAKER_TUNE_HEADPHONE_XML` |
| `2` | `0x53505403` | `speaker_tune` | `SPEAKER_TUNE_ENDPOINT` | `SPEAKER_TUNE_XML` |

All three expose the same 11 ports:

| Port | Name | Type | Range / Default | Semantics |
|---|---|---|---|---|
| `0` | `in_l` | Audio In | — | Left audio input |
| `1` | `in_r` | Audio In | — | Right audio input |
| `2` | `out_l` | Audio Out | — | Left audio output |
| `3` | `out_r` | Audio Out | — | Right audio output |
| `4` | `Profile` | Control In (Int) | `0..5` (def `1`) | `0=off, 1=movie, 2=dynamic, 3=music, 4=game, 5=voice` |
| `5` | `Leveler Enable` | Control In (Int) | `-1..1` (def `-1`) | `-1=auto (XML), 0=off, 1=force on` |
| `6` | `Virtualizer Enable` | Control In (Int) | `-1..1` (def `-1`) | `-1=auto (XML), 0=off, 1=force on` |
| `7` | `Regulator Enable` | Control In (Int) | `-1..1` (def `-1`) | `-1=auto, 0=off, 1=force on` |
| `8` | `Hardware Offload` | Control In (Int) | `0..1` (def `0`) | `0=full SW DSP, 1=offload AO+VolMax+safety to SOF` |
| `9` | `System Volume dB` | Control In (Float) | `-96.0..1.0` (def `1.0`) | `<= 0.5` = live WirePlumber feedback in dB; `> 0.5` = unlinked sentinel |
| `10` | `Loudness Comp Enable` | Control In (Int) | `-1..1` (def `-1`) | `-1=auto (< -1 dB sys vol), 0=off, 1=force on` |
