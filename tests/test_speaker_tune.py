#!/usr/bin/env python3
"""Comprehensive C/LADSPA DSP & runtime XML decoupling verification for speaker_tune.so."""

from __future__ import annotations

import array
import ctypes
import math
import os
from pathlib import Path
import sys
import tempfile
import time
import xml.etree.ElementTree as ET

FS = 48000
BLOCK = 256
LATENCY = 512

PORT_NAMES_EXPECTED = [
    b"in_l",
    b"in_r",
    b"out_l",
    b"out_r",
    b"Profile",
    b"Leveler Enable",
    b"Virtualizer Enable",
    b"Regulator Enable",
    b"Hardware Offload",
]

SYNTH_XML_A = """<?xml version="1.0" encoding="utf-8"?>
<audio_tuning>
  <constant>
    <band_20_freq fs_48000="47, 141, 234, 328, 469, 656, 844, 1031, 1313, 1688, 2250, 3000, 3750, 4688, 5813, 7125, 9000, 11250, 13875, 19688"/>
    <array_20_zero target="0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0"/>
    <ieq_balanced target="-32, -16, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 16, 16, 32, 32, 16, 0"/>
  </constant>
  <endpoint type="internal_speaker" operating_mode="normal">
    <profile type="off">
      <tuning-cp>
        <volume-leveler-enable value="0"/>
        <ieq-enable value="0"/>
        <dialog-enhancer-enable value="0"/>
        <output-mode-partial-surround-virtualizer-enable value="0"/>
        <volmax-boost value="0"/>
      </tuning-cp>
      <tuning-vlldp>
        <audio-optimizer-enable value="0"/>
        <regulator-speaker-dist-enable value="0"/>
        <mb-compressor-enable value="0"/>
      </tuning-vlldp>
    </profile>
    <profile type="movie">
      <tuning-cp>
        <volume-leveler-enable value="1"/>
        <volume-leveler-amount value="10"/>
        <volume-leveler-in-target value="-288"/>
        <ieq-enable value="1"/>
        <ieq-amount value="16"/>
        <ieq-bands-set preset="ieq_balanced"/>
        <dialog-enhancer-enable value="1"/>
        <dialog-enhancer-amount value="16"/>
        <output-mode-partial-surround-virtualizer-enable value="1"/>
        <surround-boost value="96"/>
        <volmax-boost value="96"/>
      </tuning-cp>
      <tuning-vlldp>
        <audio-optimizer-enable value="1"/>
        <audio-optimizer-bands>
          <ch_00 value="0, 32, 16, 0, -16, 0, 0, 0, 16, 16, 32, 48, 64, 64, 80, 96, 80, 64, 32, -16"/>
          <ch_01 value="0, 32, 16, 0, -16, 0, 0, 0, 16, 16, 32, 48, 64, 64, 80, 96, 80, 64, 32, -16"/>
        </audio-optimizer-bands>
        <regulator-speaker-dist-enable value="1"/>
        <regulator-distortion-slope value="16"/>
        <regulator-timbre-preservation value="12"/>
        <regulator-tuning>
          <threshold_high value="-96, -80, -64, -64, -64, -48, -32, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0"/>
          <threshold_low value="-288, -272, -256, -256, -256, -240, -224, -192, -192, -192, -192, -192, -192, -192, -192, -192, -192, -192, -192, -192"/>
          <isolated_band value="1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0"/>
        </regulator-tuning>
        <mb-compressor-enable value="0"/>
      </tuning-vlldp>
    </profile>
    <profile type="music">
      <tuning-cp>
        <volume-leveler-enable value="0"/>
        <ieq-enable value="1"/>
        <ieq-amount value="8"/>
        <ieq-bands-set preset="ieq_balanced"/>
        <dialog-enhancer-enable value="0"/>
        <output-mode-partial-surround-virtualizer-enable value="0"/>
        <volmax-boost value="96"/>
      </tuning-cp>
      <tuning-vlldp>
        <audio-optimizer-enable value="1"/>
        <audio-optimizer-bands>
          <ch_00 value="0, 32, 16, 0, -16, 0, 0, 0, 16, 16, 32, 48, 64, 64, 80, 96, 80, 64, 32, -16"/>
        </audio-optimizer-bands>
        <regulator-speaker-dist-enable value="1"/>
        <regulator-distortion-slope value="16"/>
        <regulator-timbre-preservation value="12"/>
        <regulator-tuning>
          <threshold_high value="-96, -80, -64, -64, -64, -48, -32, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0"/>
          <threshold_low value="-288, -272, -256, -256, -256, -240, -224, -192, -192, -192, -192, -192, -192, -192, -192, -192, -192, -192, -192, -192"/>
          <isolated_band value="1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0"/>
        </regulator-tuning>
        <mb-compressor-enable value="1"/>
        <mb-compressor-tuning>
          <group_count value="2"/>
          <band_group_0 value="4, -128, 12288, 10, 120, 64"/>
          <band_group_1 value="20, -64, 10923, 10, 150, 32"/>
        </mb-compressor-tuning>
      </tuning-vlldp>
    </profile>
    <profile type="dynamic">
      <tuning-cp>
        <volume-leveler-enable value="1"/>
        <volume-leveler-amount value="8"/>
        <volume-leveler-in-target value="-288"/>
        <volmax-boost value="64"/>
      </tuning-cp>
      <tuning-vlldp>
        <audio-optimizer-enable value="1"/>
        <audio-optimizer-bands><ch_00 preset="array_20_zero"/></audio-optimizer-bands>
        <regulator-speaker-dist-enable value="1"/>
        <regulator-tuning>
          <threshold_high preset="array_20_zero"/>
          <threshold_low value="-192, -192, -192, -192, -192, -192, -192, -192, -192, -192, -192, -192, -192, -192, -192, -192, -192, -192, -192, -192"/>
          <isolated_band preset="array_20_zero"/>
        </regulator-tuning>
      </tuning-vlldp>
    </profile>
    <profile type="game">
      <tuning-cp><volmax-boost value="48"/></tuning-cp>
      <tuning-vlldp><regulator-speaker-dist-enable value="1"/></tuning-vlldp>
    </profile>
    <profile type="voice">
      <tuning-cp><dialog-enhancer-enable value="1"/><dialog-enhancer-amount value="16"/></tuning-cp>
      <tuning-vlldp><regulator-speaker-dist-enable value="1"/></tuning-vlldp>
    </profile>
  </endpoint>
  <endpoint type="headphone" operating_mode="normal">
    <profile type="movie">
      <tuning-cp>
        <volume-leveler-enable value="1"/>
        <volume-leveler-amount value="6"/>
        <volume-leveler-in-target value="-288"/>
        <output-mode-partial-surround-virtualizer-enable value="1"/>
        <surround-boost value="48"/>
      </tuning-cp>
      <tuning-vlldp><audio-optimizer-enable value="0"/><regulator-speaker-dist-enable value="0"/></tuning-vlldp>
    </profile>
  </endpoint>
</audio_tuning>
"""

SYNTH_XML_B = """<?xml version="1.0" encoding="utf-8"?>
<audio_tuning>
  <constant>
    <band_20_freq fs_48000="47, 141, 234, 328, 469, 656, 844, 1031, 1313, 1688, 2250, 3000, 3750, 4688, 5813, 7125, 9000, 11250, 13875, 19688"/>
  </constant>
  <endpoint type="internal_speaker" operating_mode="normal">
    <profile type="movie">
      <tuning-cp>
        <volume-leveler-enable value="0"/>
        <ieq-enable value="0"/>
        <dialog-enhancer-enable value="0"/>
        <output-mode-partial-surround-virtualizer-enable value="0"/>
        <volmax-boost value="0"/>
      </tuning-cp>
      <tuning-vlldp>
        <audio-optimizer-enable value="1"/>
        <audio-optimizer-bands>
          <ch_00 value="64, 64, 64, 48, 32, 16, 0, 0, 0, 0, -32, -48, -64, -80, -96, -96, -96, -96, -96, -96"/>
        </audio-optimizer-bands>
        <regulator-speaker-dist-enable value="0"/>
        <mb-compressor-enable value="0"/>
      </tuning-vlldp>
    </profile>
  </endpoint>
</audio_tuning>
"""


class LadspaPortRangeHint(ctypes.Structure):
    _fields_ = [
        ("HintDescriptor", ctypes.c_int),
        ("LowerBound", ctypes.c_float),
        ("UpperBound", ctypes.c_float),
    ]


class LadspaDescriptor(ctypes.Structure):
    pass


INSTANTIATE_FN = ctypes.CFUNCTYPE(ctypes.c_void_p, ctypes.POINTER(LadspaDescriptor), ctypes.c_ulong)
CONNECT_PORT_FN = ctypes.CFUNCTYPE(None, ctypes.c_void_p, ctypes.c_ulong, ctypes.POINTER(ctypes.c_float))
ACTIVATE_FN = ctypes.CFUNCTYPE(None, ctypes.c_void_p)
RUN_FN = ctypes.CFUNCTYPE(None, ctypes.c_void_p, ctypes.c_ulong)
CLEANUP_FN = ctypes.CFUNCTYPE(None, ctypes.c_void_p)

LadspaDescriptor._fields_ = [
    ("UniqueID", ctypes.c_ulong),
    ("Label", ctypes.c_char_p),
    ("Properties", ctypes.c_int),
    ("Name", ctypes.c_char_p),
    ("Maker", ctypes.c_char_p),
    ("Copyright", ctypes.c_char_p),
    ("PortCount", ctypes.c_ulong),
    ("PortDescriptors", ctypes.POINTER(ctypes.c_int)),
    ("PortNames", ctypes.POINTER(ctypes.c_char_p)),
    ("PortRangeHints", ctypes.POINTER(LadspaPortRangeHint)),
    ("ImplementationData", ctypes.c_void_p),
    ("instantiate", INSTANTIATE_FN),
    ("connect_port", CONNECT_PORT_FN),
    ("activate", ACTIVATE_FN),
    ("run", RUN_FN),
    ("run_adding", ctypes.c_void_p),
    ("set_run_adding_gain", ctypes.c_void_p),
    ("deactivate", ctypes.c_void_p),
    ("cleanup", CLEANUP_FN),
]


class PluginRunner:
    def __init__(self, lib: ctypes.CDLL, desc_idx: int) -> None:
        self.desc = lib.ladspa_descriptor(desc_idx)
        assert self.desc, f"Missing descriptor {desc_idx}"
        self.handle = self.desc.contents.instantiate(self.desc, FS)
        assert self.handle, f"instantiate({desc_idx}) returned NULL"
        self.ctrl = {
            "profile": ctypes.c_float(1.0),
            "vl": ctypes.c_float(-1.0),
            "virt": ctypes.c_float(-1.0),
            "reg": ctypes.c_float(-1.0),
            "hw": ctypes.c_float(1.0),
        }
        self.in_l = (ctypes.c_float * BLOCK)()
        self.in_r = (ctypes.c_float * BLOCK)()
        self.out_l = (ctypes.c_float * BLOCK)()
        self.out_r = (ctypes.c_float * BLOCK)()

        conn = self.desc.contents.connect_port
        conn(self.handle, 0, self.in_l)
        conn(self.handle, 1, self.in_r)
        conn(self.handle, 2, self.out_l)
        conn(self.handle, 3, self.out_r)
        conn(self.handle, 4, ctypes.byref(self.ctrl["profile"]))
        conn(self.handle, 5, ctypes.byref(self.ctrl["vl"]))
        conn(self.handle, 6, ctypes.byref(self.ctrl["virt"]))
        conn(self.handle, 7, ctypes.byref(self.ctrl["reg"]))
        conn(self.handle, 8, ctypes.byref(self.ctrl["hw"]))
        self.desc.contents.activate(self.handle)

    def reset(self) -> None:
        self.desc.contents.activate(self.handle)

    def process(self, left: list[float], right: list[float]) -> tuple[list[float], list[float]]:
        n = len(left)
        out_l: list[float] = []
        out_r: list[float] = []
        run_fn = self.desc.contents.run
        for pos in range(0, n, BLOCK):
            chunk = min(BLOCK, n - pos)
            self.in_l[:chunk] = left[pos : pos + chunk]
            self.in_r[:chunk] = right[pos : pos + chunk]
            run_fn(self.handle, chunk)
            out_l.extend(self.out_l[:chunk])
            out_r.extend(self.out_r[:chunk])
        return out_l, out_r

    def close(self) -> None:
        if self.handle:
            self.desc.contents.cleanup(self.handle)
            self.handle = None


def sine(freq: float, amp: float, n: int, phase: float = 0.0) -> list[float]:
    w = 2.0 * math.pi * freq / FS
    return [amp * math.sin(w * i + phase) for i in range(n)]


def add_sig(a: list[float], b: list[float]) -> list[float]:
    return [x + y for x, y in zip(a, b)]


def rms_db(xs: list[float]) -> float:
    p = sum(x * x for x in xs) / max(1, len(xs))
    return 10.0 * math.log10(max(p, 1e-18))


def tone_db(xs: list[float], freq: float) -> float:
    """Coherent Goertzel-like DFT probe amplitude in dBFS (peak=1 sine -> 0 dBFS)."""
    n = len(xs)
    w = 2.0 * math.pi * freq / FS
    re = sum(x * math.cos(w * i) for i, x in enumerate(xs)) * (2.0 / n)
    im = sum(x * math.sin(w * i) for i, x in enumerate(xs)) * (2.0 / n)
    amp = math.hypot(re, im)
    return 20.0 * math.log10(max(amp / math.sqrt(2.0), 1e-12))


def set_ctrl(r: PluginRunner, profile: int, vl: int = -1, virt: int = -1, reg: int = -1, hw: int = 1) -> None:
    r.ctrl["profile"].value = float(profile)
    r.ctrl["vl"].value = float(vl)
    r.ctrl["virt"].value = float(virt)
    r.ctrl["reg"].value = float(reg)
    r.ctrl["hw"].value = float(hw)
    r.reset()


def find_xml_feature_profiles(xml_path: Path) -> dict[str, int | bool]:
    """Read XML (internal_speaker/normal) to pick active profiles for per-profile features."""
    order = ("movie", "dynamic", "music", "game", "voice")
    root = ET.fromstring(xml_path.read_bytes())
    ep = root.find(".//endpoint[@type='internal_speaker'][@operating_mode='normal']")
    assert ep is not None, f"Missing internal_speaker/normal in {xml_path}"
    res: dict[str, int | bool] = {"ieq_prof": 0, "de_prof": 0, "has_iso0": False}
    for idx, pname in enumerate(order, start=1):
        prof = ep.find(f"profile[@type='{pname}']")
        if prof is None:
            continue
        cp = prof.find("tuning-cp")
        vl = prof.find("tuning-vlldp")
        if cp is not None:
            ieq_en = cp.find("ieq-enable")
            ieq_amt = cp.find("ieq-amount")
            if (
                not res["ieq_prof"]
                and ieq_en is not None
                and ieq_en.attrib.get("value") == "1"
                and (ieq_amt is None or int(ieq_amt.attrib.get("value", "0")) > 0)
            ):
                res["ieq_prof"] = idx
            de_en = cp.find("dialog-enhancer-enable")
            de_amt = cp.find("dialog-enhancer-amount")
            if (
                not res["de_prof"]
                and de_en is not None
                and de_en.attrib.get("value") == "1"
                and (de_amt is None or int(de_amt.attrib.get("value", "0")) > 0)
            ):
                res["de_prof"] = idx
        if idx == 1 and vl is not None:
            reg = vl.find("regulator-tuning")
            if reg is not None:
                iso = reg.find("isolated_band")
                if iso is not None and "value" in iso.attrib:
                    vals = [int(t.strip()) for t in iso.attrib["value"].split(",") if t.strip()]
                    res["has_iso0"] = bool(vals and vals[0] == 1)
    return res


def verify_dsp_suite(lib: ctypes.CDLL, xml_path: Path, is_synth_a: bool) -> None:
    os.environ["SPEAKER_TUNE_XML"] = str(xml_path)
    feat = find_xml_feature_profiles(xml_path)
    runner = PluginRunner(lib, 0)
    try:
        # 1. Bit-exact bypass (Profile=0) in float32 LADSPA domain
        set_ctrl(runner, profile=0, hw=1)
        x = [ctypes.c_float(v).value for v in sine(1000.0, 0.25, 2048)]
        yl, yr = runner.process(x, x)
        max_err = max(max(abs(a - b) for a, b in zip(yl, x)), max(abs(a - b) for a, b in zip(yr, x)))
        assert max_err == 0.0, f"Profile=0 bypass not bit-exact: max_err={max_err}"

        # 2. Volume Leveler: quiet boost + loud cut (hw_offload=1)
        n_long = FS  # 1.0s
        quiet = sine(1000.0, 10.0 ** (-38.0 / 20.0), n_long)
        hot = sine(1000.0, 10.0 ** (-4.0 / 20.0), n_long)

        set_ctrl(runner, profile=1, vl=1, virt=0, reg=0, hw=1)
        ql_on, _ = runner.process(quiet, quiet)
        set_ctrl(runner, profile=1, vl=0, virt=0, reg=0, hw=1)
        ql_off, _ = runner.process(quiet, quiet)
        vl_quiet_diff = rms_db(ql_on[-16384:]) - rms_db(ql_off[-16384:])
        assert vl_quiet_diff > 2.0, f"Expected VL quiet boost > +2.0 dB, got {vl_quiet_diff:+.2f} dB"

        set_ctrl(runner, profile=1, vl=1, virt=0, reg=0, hw=1)
        hl_on, _ = runner.process(hot, hot)
        set_ctrl(runner, profile=1, vl=0, virt=0, reg=0, hw=1)
        hl_off, _ = runner.process(hot, hot)
        vl_hot_diff = rms_db(hl_on[-16384:]) - rms_db(hl_off[-16384:])
        assert vl_hot_diff < -0.5, f"Expected VL hot cut < -0.5 dB, got {vl_hot_diff:+.2f} dB"

        # 3. ISO-226 Equal-Loudness Contour on quiet bass+mid two-tone
        a_lo = 10.0 ** (-45.0 / 20.0)
        a_hi = 10.0 ** (-45.0 / 20.0)
        two_q = add_sig(sine(70.0, a_lo, n_long), sine(2000.0, a_hi, n_long))
        set_ctrl(runner, profile=1, vl=1, virt=0, reg=0, hw=1)
        iso_on, _ = runner.process(two_q, two_q)
        set_ctrl(runner, profile=1, vl=0, virt=0, reg=0, hw=1)
        iso_off, _ = runner.process(two_q, two_q)
        tilt_on = tone_db(iso_on[-16384:], 70.0) - tone_db(iso_on[-16384:], 2000.0)
        tilt_off = tone_db(iso_off[-16384:], 70.0) - tone_db(iso_off[-16384:], 2000.0)
        assert (tilt_on - tilt_off) > 0.6, f"Expected ISO-226 bass tilt > +0.6 dB, got {tilt_on - tilt_off:+.2f} dB"

        # 4. Intelligent EQ + Dialog Enhancer (tested on XML's active IEQ/DE profile with VL/Virt/Reg=0)
        # Compensate probe amplitudes by sqrt(bins_in_band) so per-bin PSD strictly increases toward treble
        ieq_prof = int(feat["ieq_prof"])
        assert ieq_prof > 0, f"Expected an active IEQ profile in {xml_path}"
        f20_probes = [47, 141, 234, 328, 469, 656, 844, 1031, 1313, 1688, 2250, 3000, 3750, 4688, 5813, 7125, 9000, 11250, 13875, 19688]
        bin_counts = [1, 2, 2, 2, 3, 4, 4, 4, 6, 8, 12, 16, 16, 20, 24, 28, 40, 48, 56, 125]
        bright_sig = [0.0] * n_long
        for b_idx, (fc, nbins) in enumerate(zip(f20_probes, bin_counts)):
            psd_tilt_db = -32.0 + (b_idx / 19.0) * 18.0  # per-bin PSD rises +18 dB from bass to treble
            amp_b = (10.0 ** (psd_tilt_db / 20.0)) * math.sqrt(nbins) * 0.12
            w_b = 2.0 * math.pi * fc / FS
            for i in range(n_long):
                bright_sig[i] += amp_b * math.sin(w_b * i + 0.37 * b_idx)
        set_ctrl(runner, profile=ieq_prof, vl=0, virt=0, reg=0, hw=1)
        ieq_l, _ = runner.process(bright_sig, bright_sig)
        in_tilt = tone_db(bright_sig[-16384:], 141.0) - tone_db(bright_sig[-16384:], 9000.0)
        out_tilt = tone_db(ieq_l[-16384:], 141.0) - tone_db(ieq_l[-16384:], 9000.0)
        assert (out_tilt - in_tilt) > 1.0, f"IEQ failed to correct extreme spectral tilt: delta={out_tilt - in_tilt:+.2f} dB"

        # Band-limited IEQ neutrality: dense 47..2578 Hz passband (silent >= 3 kHz)
        # Use anti-coherent stereo (L = -R) so Mid=0 keeps Dialog Enhancer inactive and isolates IEQ
        bl_sig = [0.0] * n_long
        two_pi_n_fs = 2.0 * math.pi / FS
        for k in range(1, 56):
            w_k = k * (48000.0 / 1024.0) * two_pi_n_fs
            ph_k = 0.618 * k
            for i in range(n_long):
                bl_sig[i] += 0.015 * math.sin(w_k * i + ph_k)
        set_ctrl(runner, profile=ieq_prof, vl=0, virt=0, reg=0, hw=1)
        bl_out, _ = runner.process(bl_sig, [-v for v in bl_sig])
        bl_shift = abs(rms_db(bl_out[-16384:]) - rms_db(bl_sig[-16384:]))
        assert bl_shift < 1.5, f"Band-limited IEQ shifted active-band level by {bl_shift:.2f} dB"

        # Dialog Enhancer: coherent L=R 1200 Hz speech vs anti-coherent L!=R with weaker mid
        de_prof = int(feat["de_prof"])
        assert de_prof > 0, f"Expected an active Dialog Enhancer profile in {xml_path}"
        m_tone = sine(1200.0, 0.05, n_long)
        s_tone = sine(1200.0, 0.08, n_long, phase=0.7)
        set_ctrl(runner, profile=de_prof, vl=0, virt=0, reg=0, hw=1)
        de_coh_l, de_coh_r = runner.process(m_tone, m_tone)
        de_mid_coh = tone_db([0.5 * (a + b) for a, b in zip(de_coh_l[-16384:], de_coh_r[-16384:])], 1200.0)
        set_ctrl(runner, profile=de_prof, vl=0, virt=0, reg=0, hw=1)
        de_mix_l, de_mix_r = runner.process(add_sig(m_tone, s_tone), add_sig(m_tone, [-v for v in s_tone]))
        de_mid_side = tone_db([0.5 * (a + b) for a, b in zip(de_mix_l[-16384:], de_mix_r[-16384:])], 1200.0)
        de_boost_delta = de_mid_coh - de_mid_side
        assert de_boost_delta > 1.0, f"Dialog Enhancer coherence gate delta too small: {de_boost_delta:+.2f} dB"

        # 5. Surround Virtualizer XTC + FDN wet tail
        burst_l = sine(1000.0, 0.25, 16384) + [0.0] * 16384
        burst_r = [0.0] * len(burst_l)
        set_ctrl(runner, profile=1, vl=0, virt=1, reg=0, hw=1)
        vl_on, vr_on = runner.process(burst_l, burst_r)
        set_ctrl(runner, profile=1, vl=0, virt=0, reg=0, hw=1)
        vl_off, vr_off = runner.process(burst_l, burst_r)
        xtc_r = rms_db(vr_on[2048:16384])
        tail_on = rms_db(vl_on[16384 + 2048 :])
        tail_off = rms_db(vl_off[16384 + 2048 :])
        assert xtc_r > -40.0, f"Surround XTC missing cross-channel energy: {xtc_r:.2f} dBFS"
        assert (tail_on - tail_off) > 20.0, f"FDN wet tail missing: on={tail_on:.2f}, off={tail_off:.2f}"

        # 6. 20-Band Regulator: isolated sub-bass vs coupled mid-bass timbre preservation
        sub_hot = add_sig(sine(65.0, 0.85, n_long), sine(2000.0, 0.05, n_long))
        mid_hot = add_sig(sine(250.0, 0.85, n_long), sine(2000.0, 0.05, n_long))
        set_ctrl(runner, profile=1, vl=0, virt=0, reg=1, hw=1)
        sub_out, _ = runner.process(sub_hot, sub_hot)
        sub_probe_delta = tone_db(sub_out[-16384:], 2000.0) - tone_db(sub_hot[-16384:], 2000.0)
        set_ctrl(runner, profile=1, vl=0, virt=0, reg=1, hw=1)
        mid_out, _ = runner.process(mid_hot, mid_hot)
        mid_probe_delta = tone_db(mid_out[-16384:], 2000.0) - tone_db(mid_hot[-16384:], 2000.0)
        assert mid_probe_delta < sub_probe_delta - 1.0, (
            f"Regulator isolated vs coupled check failed: sub_probe={sub_probe_delta:+.2f} dB, mid_probe={mid_probe_delta:+.2f} dB"
        )

        # HW offload (hw=1, reg=-1) must avoid double Regulator compared with reg=0
        set_ctrl(runner, profile=1, vl=0, virt=0, reg=-1, hw=1)
        hw_reg_auto, _ = runner.process(mid_hot, mid_hot)
        set_ctrl(runner, profile=1, vl=0, virt=0, reg=0, hw=1)
        hw_reg_off, _ = runner.process(mid_hot, mid_hot)
        dup_reg_delta = abs(tone_db(hw_reg_auto[-16384:], 2000.0) - tone_db(hw_reg_off[-16384:], 2000.0))
        assert dup_reg_delta < 0.05, (
            f"Expected hw=1 reg=-1 to skip SW Regulator (delta vs reg=0: {dup_reg_delta:.4f} dB)"
        )

        # 7. Software mode (hw_offload=0): AO EQ + Music MBC + VolMax
        probe_sw = add_sig(sine(469.0, 0.02, n_long), sine(7125.0, 0.02, n_long))
        set_ctrl(runner, profile=1, vl=0, virt=0, reg=0, hw=0)
        sw_ao, _ = runner.process(probe_sw, probe_sw)
        set_ctrl(runner, profile=1, vl=0, virt=0, reg=0, hw=1)
        hw_noao, _ = runner.process(probe_sw, probe_sw)
        ao_boost_delta = (tone_db(sw_ao[-16384:], 7125.0) - tone_db(sw_ao[-16384:], 469.0)) - (
            tone_db(hw_noao[-16384:], 7125.0) - tone_db(hw_noao[-16384:], 469.0)
        )
        assert ao_boost_delta > 4.0, f"Software AO EQ tilt too small: {ao_boost_delta:+.2f} dB"

        if is_synth_a:
            quiet_mus = sine(200.0, 0.03, n_long)
            set_ctrl(runner, profile=3, vl=0, virt=0, reg=0, hw=0)
            mus_sw, _ = runner.process(quiet_mus, quiet_mus)
            set_ctrl(runner, profile=3, vl=0, virt=0, reg=0, hw=1)
            mus_hw, _ = runner.process(quiet_mus, quiet_mus)
            mus_gain = rms_db(mus_sw[-16384:]) - rms_db(mus_hw[-16384:])
            # Synth A Music has +4 dB MBC makeup +6 dB VolMax +3 dB AO@200Hz => ~ +13 dB
            assert mus_gain > 8.0, f"Software Music MBC+VolMax gain too low: {mus_gain:+.2f} dB"

        # 8. Limiter ceiling + NaN/Inf resilience
        set_ctrl(runner, profile=1, vl=1, virt=1, reg=1, hw=0)
        over = sine(1000.0, 2.0, 32768)
        lim_l, _ = runner.process(over, over)
        peak = max(abs(v) for v in lim_l)
        assert peak <= 0.9821, f"Limiter ceiling breached: peak={peak:.5f}"

        nan_buf = [float("nan"), float("inf"), float("-inf")] * 100 + sine(1000.0, 0.1, 4096)
        nl, nr = runner.process(nan_buf, nan_buf)
        assert all(math.isfinite(v) for v in nl) and all(math.isfinite(v) for v in nr), "NaN/Inf leaked to output"

        # 9. CPU benchmark: 10 seconds of 48 kHz stereo in < 1.0% CPU (hw=0 full SW stack)
        bench_len = FS * 10
        bench_l = (ctypes.c_float * BLOCK)(*sine(997.0, 0.1, BLOCK))
        bench_r = (ctypes.c_float * BLOCK)(*sine(1499.0, 0.1, BLOCK))
        set_ctrl(runner, profile=1, vl=1, virt=1, reg=1, hw=0)
        conn = runner.desc.contents.connect_port
        conn(runner.handle, 0, bench_l)
        conn(runner.handle, 1, bench_r)
        run_fn = runner.desc.contents.run
        t0 = time.perf_counter()
        for _ in range(bench_len // BLOCK):
            run_fn(runner.handle, BLOCK)
        dt = time.perf_counter() - t0
        cpu_pct = (dt / 10.0) * 100.0
        assert cpu_pct < 1.0, f"speaker_tune CPU too high: {cpu_pct:.3f}% (> 1.0%)"
        print(
            f"[PASS] {xml_path.name}: VL({vl_quiet_diff:+.2f}/{vl_hot_diff:+.2f}dB) "
            f"ISO({tilt_on - tilt_off:+.2f}dB) IEQ({out_tilt - in_tilt:+.2f}dB) "
            f"DE({de_boost_delta:+.2f}dB) XTC({xtc_r:.1f}dBFS) SW_AO({ao_boost_delta:+.2f}dB) CPU={cpu_pct:.3f}%"
        )
    finally:
        runner.close()


def verify_decoupling_and_descriptors(lib: ctypes.CDLL) -> None:
    expected = [(0x53505401, b"speaker_tune_speaker"), (0x53505402, b"speaker_tune_headphone"), (0x53505403, b"speaker_tune")]
    for idx, (uid, lbl) in enumerate(expected):
        d = lib.ladspa_descriptor(idx)
        assert d, f"Missing descriptor {idx}"
        assert d.contents.UniqueID == uid
        assert d.contents.Label == lbl
        assert d.contents.PortCount == 9
        names = [d.contents.PortNames[p] for p in range(9)]
        assert names == PORT_NAMES_EXPECTED, f"Port names mismatch: {names}"
    assert not lib.ladspa_descriptor(3), "Expected NULL after index 2"

    with tempfile.TemporaryDirectory(prefix="speaker-tune-xml-test-") as td:
        p_a = Path(td) / "a.xml"
        p_b = Path(td) / "b.xml"
        p_a.write_text(SYNTH_XML_A, encoding="utf-8")
        p_b.write_text(SYNTH_XML_B, encoding="utf-8")

        verify_dsp_suite(lib, p_a, is_synth_a=True)

        # Runtime decoupling: SPEAKER_TUNE_SPEAKER_XML swaps calibration cleanly without recompiling .so
        probe = add_sig(sine(150.0, 0.04, FS), sine(7125.0, 0.04, FS))
        os.environ["SPEAKER_TUNE_SPEAKER_XML"] = str(p_a)
        ra = PluginRunner(lib, 0)
        set_ctrl(ra, profile=1, vl=0, virt=0, reg=0, hw=0)
        out_al, _ = ra.process(probe, probe)
        ra.close()

        os.environ["SPEAKER_TUNE_SPEAKER_XML"] = str(p_b)
        rb = PluginRunner(lib, 0)
        set_ctrl(rb, profile=1, vl=0, virt=0, reg=0, hw=0)
        out_bl, _ = rb.process(probe, probe)
        # With hw=1 and reg=-1 when all CPU stages are disabled, output is bit-exact pass-through
        set_ctrl(rb, profile=1, vl=-1, virt=-1, reg=-1, hw=1)
        pass_in = [ctypes.c_float(v).value for v in sine(1000.0, 0.25, 2048)]
        pass_l, pass_r = rb.process(pass_in, pass_in)
        pass_err = max(max(abs(a - b) for a, b in zip(pass_l, pass_in)), max(abs(a - b) for a, b in zip(pass_r, pass_in)))
        assert pass_err == 0.0, f"hw=1 with disabled CPU stages not bit-exact: max_err={pass_err}"
        rb.close()
        os.environ.pop("SPEAKER_TUNE_SPEAKER_XML", None)

        tilt_a = tone_db(out_al[-16384:], 7125.0) - tone_db(out_al[-16384:], 150.0)
        tilt_b = tone_db(out_bl[-16384:], 7125.0) - tone_db(out_bl[-16384:], 150.0)
        assert abs(tilt_b - tilt_a) > 4.0, f"Runtime XML swap did not change EQ response ({tilt_a:.2f} vs {tilt_b:.2f})"

        # Regulator relaxation XML parsing & soft-knee relaxation check
        p_relax = Path(td) / "a_relax.xml"
        p_relax.write_text(
            SYNTH_XML_A.replace(
                '<volmax-boost value="96"/>\n      </tuning-cp>',
                '<volmax-boost value="96"/>\n        <regulator-relaxation-amount value="96"/>\n      </tuning-cp>',
                1,
            ),
            encoding="utf-8",
        )
        mid_tone = sine(1000.0, (10.0 ** (-6.0 / 20.0)) * math.sqrt(2.0), FS)
        mid_anti = [-v for v in mid_tone]
        os.environ["SPEAKER_TUNE_SPEAKER_XML"] = str(p_a)
        rr_base = PluginRunner(lib, 0)
        set_ctrl(rr_base, profile=1, vl=0, virt=0, reg=1, hw=1)
        rr_base_l, _ = rr_base.process(mid_tone, mid_anti)
        rr_base.close()

        os.environ["SPEAKER_TUNE_SPEAKER_XML"] = str(p_relax)
        rr_rel = PluginRunner(lib, 0)
        set_ctrl(rr_rel, profile=1, vl=0, virt=0, reg=1, hw=1)
        rr_rel_l, _ = rr_rel.process(mid_tone, mid_anti)
        rr_rel.close()
        os.environ.pop("SPEAKER_TUNE_SPEAKER_XML", None)
        relax_gain_diff = rms_db(rr_rel_l[-16384:]) - rms_db(rr_base_l[-16384:])
        assert relax_gain_diff > 0.3, (
            f"Expected regulator-relaxation-amount to reduce soft-knee compression > +0.3 dB, got {relax_gain_diff:+.2f} dB"
        )

        # Headphone role
        os.environ["SPEAKER_TUNE_HEADPHONE_XML"] = str(p_a)
        rh = PluginRunner(lib, 1)
        set_ctrl(rh, profile=1, hw=0)
        hl, _ = rh.process(probe, probe)
        rh.close()
        os.environ.pop("SPEAKER_TUNE_HEADPHONE_XML", None)
        assert all(math.isfinite(v) for v in hl)

        # Missing XML fallback -> safe pass-through
        os.environ["SPEAKER_TUNE_XML"] = str(Path(td) / "does-not-exist.xml")
        rf = PluginRunner(lib, 2)
        set_ctrl(rf, profile=1, hw=0)
        fl, _ = rf.process(probe, probe)
        rf.close()
        assert abs(rms_db(fl[-16384:]) - rms_db(probe[-16384:])) < 0.5
        print("[PASS] Descriptors, XML decoupling, headphone role, missing-XML fallback")


def main() -> int:
    if len(sys.argv) < 2:
        print(f"Usage: {sys.argv[0]} <speaker_tune.so> [extra_xml ...]", file=sys.stderr)
        return 2
    so_path = Path(sys.argv[1]).resolve()
    lib = ctypes.CDLL(str(so_path))
    lib.ladspa_descriptor.argtypes = [ctypes.c_ulong]
    lib.ladspa_descriptor.restype = ctypes.POINTER(LadspaDescriptor)

    verify_decoupling_and_descriptors(lib)
    for raw_xml in sys.argv[2:]:
        verify_dsp_suite(lib, Path(raw_xml).resolve(), is_synth_a=False)
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
