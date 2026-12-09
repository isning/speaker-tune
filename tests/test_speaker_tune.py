#!/usr/bin/env python3
"""Comprehensive C/LADSPA DSP & runtime XML decoupling verification for speaker_tune.so."""

from __future__ import annotations

import array
import ctypes
import math
import os
from pathlib import Path
import random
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
    b"System Volume dB",
    b"Loudness Comp Enable",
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
        <virtualizer-front-speaker-angle value="10"/>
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
        <volume-leveler-drc-enable value="1"/>
        <volume-leveler-amount value="8"/>
        <volume-leveler-in-target value="-288"/>
        <ieq-enable value="1"/>
        <ieq-amount value="10"/>
        <ieq-bands-set preset="ieq_balanced"/>
        <dialog-enhancer-enable value="1"/>
        <dialog-enhancer-amount value="5"/>
        <output-mode-partial-surround-virtualizer-enable value="1"/>
        <surround-boost value="96"/>
        <virtualizer-front-speaker-angle value="10"/>
        <mi-dialog-enhancer-steering-enable value="1"/>
        <mi-dv-leveler-steering-enable value="1"/>
        <mi-ieq-steering-enable value="1"/>
        <mi-surround-compressor-steering-enable value="1"/>
        <mi-virt-steering-enable value="1"/>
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
            "sys_vol": ctypes.c_float(1.0),
            "loudness": ctypes.c_float(-1.0),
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
        conn(self.handle, 9, ctypes.byref(self.ctrl["sys_vol"]))
        conn(self.handle, 10, ctypes.byref(self.ctrl["loudness"]))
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


def set_ctrl(
    r: PluginRunner,
    profile: int,
    vl: int = -1,
    virt: int = -1,
    reg: int = -1,
    hw: int = 1,
    sys_vol: float = 1.0,
    loudness: int = -1,
) -> None:
    r.ctrl["profile"].value = float(profile)
    r.ctrl["vl"].value = float(vl)
    r.ctrl["virt"].value = float(virt)
    r.ctrl["reg"].value = float(reg)
    r.ctrl["hw"].value = float(hw)
    r.ctrl["sys_vol"].value = float(sys_vol)
    r.ctrl["loudness"].value = float(loudness)
    r.reset()


def bandpass_speech_noise(n: int, target_rms: float = 0.05) -> list[float]:
    """Deterministic white noise biquad-bandpassed around 1400 Hz (Q=0.9) for SFM testing."""
    rng = random.Random(42)
    f0 = 1400.0
    q = 0.9
    w0 = 2.0 * math.pi * f0 / FS
    alpha = math.sin(w0) / (2.0 * q)
    a0 = 1.0 + alpha
    b0 = alpha / a0
    b2 = -alpha / a0
    a1 = (-2.0 * math.cos(w0)) / a0
    a2 = (1.0 - alpha) / a0
    x1 = x2 = y1 = y2 = 0.0
    raw = []
    for _ in range(n + 512):
        x0 = rng.gauss(0.0, 1.0)
        y0 = b0 * x0 + b2 * x2 - a1 * y1 - a2 * y2
        x2, x1 = x1, x0
        y2, y1 = y1, y0
        raw.append(y0)
    raw = raw[512:]
    cur_rms = math.sqrt(sum(v * v for v in raw) / len(raw))
    sc = target_rms / max(cur_rms, 1e-12)
    return [v * sc for v in raw]


def find_xml_feature_profiles(xml_path: Path) -> dict[str, int | bool]:
    """Read XML (internal_speaker/normal) to pick active profiles for per-profile features."""
    order = ("movie", "dynamic", "music", "game", "voice")
    root = ET.fromstring(xml_path.read_bytes())
    ep = root.find(".//endpoint[@type='internal_speaker'][@operating_mode='normal']")
    assert ep is not None, f"Missing internal_speaker/normal in {xml_path}"
    res: dict[str, int | bool] = {"ieq_prof": 0, "de_prof": 0, "de_only_prof": 0, "mi_prof": 0, "has_iso0": False}
    for idx, pname in enumerate(order, start=1):
        prof = ep.find(f"profile[@type='{pname}']")
        if prof is None:
            continue
        cp = prof.find("tuning-cp")
        vl = prof.find("tuning-vlldp")
        if cp is not None:
            ieq_en = cp.find("ieq-enable")
            ieq_amt = cp.find("ieq-amount")
            has_ieq = (
                ieq_en is not None
                and ieq_en.attrib.get("value") == "1"
                and (ieq_amt is None or int(ieq_amt.attrib.get("value", "0")) > 0)
            )
            if not res["ieq_prof"] and has_ieq:
                res["ieq_prof"] = idx
            de_en = cp.find("dialog-enhancer-enable")
            de_amt = cp.find("dialog-enhancer-amount")
            has_de = (
                de_en is not None
                and de_en.attrib.get("value") == "1"
                and (de_amt is None or int(de_amt.attrib.get("value", "0")) > 0)
            )
            if not res["de_prof"] and has_de:
                res["de_prof"] = idx
            if has_de and not has_ieq and (not res["de_only_prof"] or pname == "voice"):
                res["de_only_prof"] = idx
            mi_de = cp.find("mi-dialog-enhancer-steering-enable")
            if not res["mi_prof"] and mi_de is not None and mi_de.attrib.get("value") == "1":
                res["mi_prof"] = idx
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
        # Constant-Q / per-octave spectral tilt from -9 dB (bass) to +9 dB (treble) relative to 1/f pink
        ieq_prof = int(feat["ieq_prof"])
        assert ieq_prof > 0, f"Expected an active IEQ profile in {xml_path}"
        f20_probes = [47, 141, 234, 328, 469, 656, 844, 1031, 1313, 1688, 2250, 3000, 3750, 4688, 5813, 7125, 9000, 11250, 13875, 19688]
        bounds20 = [0.5 * (f20_probes[b] + f20_probes[b + 1]) for b in range(len(f20_probes) - 1)]
        oct_bw = [0.0] * len(f20_probes)
        for k in range(1, 513):
            fk = k * (float(FS) / 1024.0)
            b = 0
            while b < len(bounds20) and fk > bounds20[b]:
                b += 1
            oct_bw[b] += (0.5 if k == 512 else 1.0) / k

        bright_sig = [0.0] * n_long
        for b_idx, fc in enumerate(f20_probes):
            tilt_db = -9.0 + (b_idx / 19.0) * 18.0
            amp_b = (10.0 ** (tilt_db / 20.0)) * math.sqrt(oct_bw[b_idx]) * 0.06
            w_b = 2.0 * math.pi * fc / FS
            for i in range(n_long):
                bright_sig[i] += amp_b * math.sin(w_b * i + 0.37 * b_idx)
        set_ctrl(runner, profile=ieq_prof, vl=0, virt=0, reg=0, hw=1)
        ieq_l, _ = runner.process(bright_sig, bright_sig)
        in_tilt = tone_db(bright_sig[-16384:], 141.0) - tone_db(bright_sig[-16384:], 9000.0)
        out_tilt = tone_db(ieq_l[-16384:], 141.0) - tone_db(ieq_l[-16384:], 9000.0)
        assert (out_tilt - in_tilt) > 1.0, f"IEQ failed to correct extreme spectral tilt: delta={out_tilt - in_tilt:+.2f} dB"

        # IEQ neutral pink-spectrum bass preservation (equal per-octave energy per band, L=-R to isolate IEQ)
        pink_sig = [0.0] * n_long
        for b_idx, fc in enumerate(f20_probes):
            amp_p = 0.055 * math.sqrt(oct_bw[b_idx])
            w_b = 2.0 * math.pi * fc / FS
            for i in range(n_long):
                pink_sig[i] += amp_p * math.sin(w_b * i + 0.53 * b_idx)
        set_ctrl(runner, profile=ieq_prof, vl=0, virt=0, reg=0, hw=1)
        pink_out, _ = runner.process(pink_sig, [-v for v in pink_sig])
        pink_bass_delta = tone_db(pink_out[-16384:], 141.0) - tone_db(pink_sig[-16384:], 141.0)
        pink_mid_delta = tone_db(pink_out[-16384:], 3000.0) - tone_db(pink_sig[-16384:], 3000.0)
        assert pink_bass_delta > -2.5, f"IEQ crushed bass on pink spectrum: {pink_bass_delta:+.2f} dB"
        assert abs(pink_mid_delta - pink_bass_delta) < 3.5, (
            f"IEQ megaphone tilt on pink spectrum too large: 3k={pink_mid_delta:+.2f}, 141={pink_bass_delta:+.2f}"
        )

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

        # XTC smoothness (no 3.75 kHz suckout or 5.8 kHz spike) & hard-pan solidity
        xtc_side_probe = add_sig(sine(3750.0, 0.08, n_long), sine(5813.0, 0.08, n_long))
        set_ctrl(runner, profile=1, vl=0, virt=1, reg=0, hw=1)
        xs_l, xs_r = runner.process(xtc_side_probe, [-v for v in xtc_side_probe])
        side_out = [0.5 * (a - b) for a, b in zip(xs_l[-16384:], xs_r[-16384:])]
        g_3750 = tone_db(side_out, 3750.0) - tone_db(xtc_side_probe[-16384:], 3750.0)
        g_5813 = tone_db(side_out, 5813.0) - tone_db(xtc_side_probe[-16384:], 5813.0)
        assert g_3750 > -0.5, f"XTC 3.75 kHz Side suckout: {g_3750:+.2f} dB"
        assert g_5813 < 4.5, f"XTC 5.8 kHz resonance spike: {g_5813:+.2f} dB"
        assert abs(g_5813 - g_3750) < 2.0, f"XTC 3.75-5.8 kHz comb ripple too high: {g_3750:+.2f} vs {g_5813:+.2f}"

        hard_l_probe = sine(1000.0, 0.15, n_long)
        set_ctrl(runner, profile=1, vl=0, virt=1, reg=0, hw=1)
        hl_out_l, hl_out_r = runner.process(hard_l_probe, [0.0] * n_long)
        hl_dom = rms_db(hl_out_l[-16384:]) - rms_db(hl_out_r[-16384:])
        assert hl_dom > 6.0, f"XTC weakened hard-left localization: L-R={hl_dom:+.2f} dB"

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

        # 9. ISO 226 Volume-Linked Loudness Compensation
        vol_probe = add_sig(sine(141.0, 0.04, n_long), sine(1031.0, 0.04, n_long))
        set_ctrl(runner, profile=1, vl=0, virt=0, reg=0, hw=1, sys_vol=-30.0, loudness=0)
        loff_l, _ = runner.process(vol_probe, vol_probe)
        base_141 = tone_db(loff_l[-16384:], 141.0)
        base_1031 = tone_db(loff_l[-16384:], 1031.0)

        set_ctrl(runner, profile=1, vl=0, virt=0, reg=0, hw=1, sys_vol=0.0, loudness=-1)
        l0_l, _ = runner.process(vol_probe, vol_probe)
        flat_err = max(abs(tone_db(l0_l[-16384:], 141.0) - base_141), abs(tone_db(l0_l[-16384:], 1031.0) - base_1031))
        assert flat_err < 0.05, f"Expected ISO 226 flat at 0 dB volume, got {flat_err:.3f} dB"

        set_ctrl(runner, profile=1, vl=0, virt=0, reg=0, hw=1, sys_vol=-30.0, loudness=-1)
        l30_l, _ = runner.process(vol_probe, vol_probe)
        d141 = tone_db(l30_l[-16384:], 141.0) - base_141
        d1031 = tone_db(l30_l[-16384:], 1031.0) - base_1031
        iso_vol_tilt = d141 - d1031
        assert 2.0 <= iso_vol_tilt <= 5.5, f"Expected ISO 226 bass lift +2.0..+5.5 dB at -30 dB, got {iso_vol_tilt:+.2f} dB"
        assert abs(d1031) < 0.1, f"Expected 1 kHz anchor near 0 dB, got {d1031:+.2f} dB"

        set_ctrl(runner, profile=0, hw=1, sys_vol=-30.0, loudness=1)
        bx_l, bx_r = runner.process(x, x)
        bx_err = max(max(abs(a - b) for a, b in zip(bx_l, x)), max(abs(a - b) for a, b in zip(bx_r, x)))
        assert bx_err == 0.0, f"Profile=0 bypass broken with loudness=1: max_err={bx_err}"

        # 10. Volume-Aware 20-Band Coupled Regulator (hw=1, reg=-1)
        set_ctrl(runner, profile=1, vl=0, virt=0, reg=0, hw=1, sys_vol=-24.0, loudness=0)
        ref_reg_l, _ = runner.process(mid_hot, mid_hot)
        ref_2k = tone_db(ref_reg_l[-16384:], 2000.0)

        set_ctrl(runner, profile=1, vl=0, virt=0, reg=-1, hw=1, sys_vol=-24.0, loudness=0)
        lowv_reg_l, _ = runner.process(mid_hot, mid_hot)
        lowv_delta = abs(tone_db(lowv_reg_l[-16384:], 2000.0) - ref_2k)
        assert lowv_delta < 0.1, f"Expected 0 dB Regulator GR at -24 dB volume, got {lowv_delta:.3f} dB"

        set_ctrl(runner, profile=1, vl=0, virt=0, reg=-1, hw=1, sys_vol=0.0, loudness=0)
        hiv_reg_l, _ = runner.process(mid_hot, mid_hot)
        hiv_delta = tone_db(hiv_reg_l[-16384:], 2000.0) - ref_2k
        assert hiv_delta < -1.0, f"Expected Volume-Aware Regulator coupling at 0 dB volume, got {hiv_delta:+.2f} dB"

        # 11. EBU R128 -10 LU relative gate (no noise pumping) & transient preservation
        prog_and_pause = sine(1000.0, 10.0 ** (-16.0 / 20.0), FS) + sine(1000.0, 10.0 ** (-45.0 / 20.0), int(0.6 * FS))
        set_ctrl(runner, profile=1, vl=1, virt=0, reg=0, hw=1)
        pp_on, _ = runner.process(prog_and_pause, prog_and_pause)
        set_ctrl(runner, profile=1, vl=0, virt=0, reg=0, hw=1)
        pp_off, _ = runner.process(prog_and_pause, prog_and_pause)
        gain_prog = rms_db(pp_on[FS // 2 : FS - 1024]) - rms_db(pp_off[FS // 2 : FS - 1024])
        gain_pause = rms_db(pp_on[int(1.15 * FS) : int(1.55 * FS)]) - rms_db(pp_off[int(1.15 * FS) : int(1.55 * FS)])
        assert abs(gain_pause - gain_prog) < 0.9, (
            f"VL noise pumping across -10 LU pause: prog={gain_prog:+.2f} dB, pause={gain_pause:+.2f} dB"
        )

        # Transient drum train vs steady loud sine of matching peak (0.85)
        period = 7680
        burst_hit = [0.85 * math.exp(-i / 180.0) * math.sin(2.0 * math.pi * 800.0 * i / FS) for i in range(period)]
        burst_train = (burst_hit * ((FS + period - 1) // period))[:FS]
        steady_loud = sine(800.0, 0.85, FS)
        set_ctrl(runner, profile=1, vl=1, virt=0, reg=0, hw=1)
        bt_on, _ = runner.process(burst_train, burst_train)
        set_ctrl(runner, profile=1, vl=0, virt=0, reg=0, hw=1)
        bt_off, _ = runner.process(burst_train, burst_train)
        set_ctrl(runner, profile=1, vl=1, virt=0, reg=0, hw=1)
        sl_on, _ = runner.process(steady_loud, steady_loud)
        set_ctrl(runner, profile=1, vl=0, virt=0, reg=0, hw=1)
        sl_off, _ = runner.process(steady_loud, steady_loud)
        burst_pk_delta = 20.0 * math.log10(max(abs(v) for v in bt_on[-period:]) / max(abs(v) for v in bt_off[-period:]))
        steady_pk_delta = 20.0 * math.log10(max(abs(v) for v in sl_on[-period:]) / max(abs(v) for v in sl_off[-period:]))
        assert burst_pk_delta > steady_pk_delta + 0.8, (
            f"Expected transient peak better preserved than steady tone: burst={burst_pk_delta:+.2f} dB, steady={steady_pk_delta:+.2f} dB"
        )

        # 12. Dialog Enhancer SFM rejection (speech-band white noise rejected vs modulated formants)
        de_test_prof = int(feat["de_only_prof"] or feat["de_prof"])
        sp_noise = bandpass_speech_noise(n_long, target_rms=0.05)
        mod_formants = [
            (0.55 + 0.45 * math.sin(2.0 * math.pi * 4.0 * i / FS))
            * (0.035 * math.sin(2.0 * math.pi * 656.0 * i / FS)
               + 0.04 * math.sin(2.0 * math.pi * 1313.0 * i / FS)
               + 0.04 * math.sin(2.0 * math.pi * 1688.0 * i / FS))
            for i in range(n_long)
        ]
        set_ctrl(runner, profile=de_test_prof, vl=0, virt=0, reg=0, hw=1)
        dn_on, _ = runner.process(sp_noise, sp_noise)
        noise_boost = rms_db(dn_on[-16384:]) - rms_db(sp_noise[-16384:])
        set_ctrl(runner, profile=de_test_prof, vl=0, virt=0, reg=0, hw=1)
        ds_on, _ = runner.process(mod_formants, mod_formants)
        speech_lift = rms_db(ds_on[-16384:]) - rms_db(mod_formants[-16384:])
        assert abs(noise_boost) < 0.25 and speech_lift > 0.8 and (speech_lift - noise_boost) > 0.8, (
            f"DE SFM gating failed (prof={de_test_prof}): noise_boost={noise_boost:+.2f} dB, speech_lift={speech_lift:+.2f} dB"
        )

        # 13. Regularized XTC: bass preservation (<140 Hz)
        bass_burst_l = sine(100.0, 0.25, 16384) + [0.0] * 16384
        bass_burst_r = [0.0] * len(bass_burst_l)
        set_ctrl(runner, profile=1, vl=0, virt=1, reg=0, hw=1)
        bl_on, br_on = runner.process(bass_burst_l, bass_burst_r)
        set_ctrl(runner, profile=1, vl=0, virt=0, reg=0, hw=1)
        bl_off, _ = runner.process(bass_burst_l, bass_burst_r)
        bass_lvl_err = abs(rms_db(bl_on[2048:16384]) - rms_db(bl_off[2048:16384]))
        bass_leak_r = rms_db(br_on[2048:16384])
        assert bass_lvl_err < 0.15 and bass_leak_r < -35.0, (
            f"XTC bass protection failed: lvl_err={bass_lvl_err:.3f} dB, leak_r={bass_leak_r:.2f} dBFS"
        )

        # 14. mi-*-steering dynamic content adaptation
        mi_prof = int(feat["mi_prof"])
        if mi_prof > 0:
            n_mi = FS * 2
            sp_sig = [
                (0.55 + 0.45 * math.sin(2.0 * math.pi * 4.0 * i / FS))
                * (0.04 * math.sin(2.0 * math.pi * 450.0 * i / FS)
                   + 0.04 * math.sin(2.0 * math.pi * 1200.0 * i / FS)
                   + 0.03 * math.sin(2.0 * math.pi * 1700.0 * i / FS))
                for i in range(n_mi)
            ]
            # Wide stereo music: bass + out-of-phase 1.2 kHz mid + treble
            mus_l = [
                0.05 * math.sin(2.0 * math.pi * 80.0 * i / FS)
                + 0.04 * math.sin(2.0 * math.pi * 1200.0 * i / FS)
                + 0.03 * math.sin(2.0 * math.pi * 8000.0 * i / FS)
                for i in range(n_mi)
            ]
            mus_r = [
                0.05 * math.sin(2.0 * math.pi * 80.0 * i / FS)
                - 0.04 * math.sin(2.0 * math.pi * 1200.0 * i / FS)
                + 0.03 * math.sin(2.0 * math.pi * 8000.0 * i / FS + 0.9)
                for i in range(n_mi)
            ]
            set_ctrl(runner, profile=mi_prof, vl=0, virt=-1, reg=0, hw=1)
            mi_sl, mi_sr = runner.process(sp_sig, sp_sig)
            mi_sp_mid = rms_db([0.5 * (a + b) for a, b in zip(mi_sl[-16384:], mi_sr[-16384:])]) - rms_db(sp_sig[-16384:])
            set_ctrl(runner, profile=mi_prof, vl=0, virt=-1, reg=0, hw=1)
            mi_ml, mi_mr = runner.process(mus_l, mus_r)
            in_side = rms_db([0.5 * (a - b) for a, b in zip(mus_l[-16384:], mus_r[-16384:])])
            out_side = rms_db([0.5 * (a - b) for a, b in zip(mi_ml[-16384:], mi_mr[-16384:])])
            assert mi_sp_mid > 0.6, f"Expected MI speech DE boost > +0.6 dB, got {mi_sp_mid:+.2f} dB"
            assert out_side >= in_side - 0.5, f"Expected MI music width preserved, got {out_side - in_side:+.2f} dB"

            # 14b. Windows-aligned pre-volume Music MBC & Dynamic loudness parity at hw=1, sys_vol=-36 dB
            n_par = FS * 3
            bass_loud = sine(150.0, (10.0 ** (-10.0 / 20.0)) * math.sqrt(2.0), n_par)
            bass_quiet = sine(150.0, (10.0 ** (-30.0 / 20.0)) * math.sqrt(2.0), n_par)
            set_ctrl(runner, profile=3, vl=0, virt=0, reg=0, hw=1, sys_vol=-36.0, loudness=-1)
            bl_out, _ = runner.process(bass_loud, bass_loud)
            set_ctrl(runner, profile=3, vl=0, virt=0, reg=0, hw=1, sys_vol=-36.0, loudness=-1)
            bq_out, _ = runner.process(bass_quiet, bass_quiet)
            g_mbc_loud = rms_db(bl_out[-16384:]) - rms_db(bass_loud[-16384:])
            g_mbc_quiet = rms_db(bq_out[-16384:]) - rms_db(bass_quiet[-16384:])
            assert g_mbc_loud < g_mbc_quiet - 1.0, (
                f"Expected pre-volume Music MBC compression at sys_vol=-36 dB: loud={g_mbc_loud:+.2f}, quiet={g_mbc_quiet:+.2f}"
            )

            # -13 dBFS stereo broadband music: dynamic and music loudness stay aligned within +-2.2 dB
            raw_ml = [
                0.55 * math.sin(2.0 * math.pi * 80.0 * i / FS)
                + 0.45 * math.sin(2.0 * math.pi * 200.0 * i / FS + 0.4)
                + 0.40 * math.sin(2.0 * math.pi * 1200.0 * i / FS)
                + 0.30 * math.sin(2.0 * math.pi * 3500.0 * i / FS + 0.8)
                + 0.20 * math.sin(2.0 * math.pi * 8000.0 * i / FS + 1.1)
                for i in range(n_par)
            ]
            raw_mr = [
                0.55 * math.sin(2.0 * math.pi * 80.0 * i / FS)
                + 0.45 * math.sin(2.0 * math.pi * 200.0 * i / FS + 0.7)
                - 0.40 * math.sin(2.0 * math.pi * 1200.0 * i / FS)
                + 0.30 * math.sin(2.0 * math.pi * 3500.0 * i / FS + 1.9)
                - 0.20 * math.sin(2.0 * math.pi * 8000.0 * i / FS + 0.3)
                for i in range(n_par)
            ]
            cur_m_rms = math.sqrt(0.5 * (sum(x * x for x in raw_ml) + sum(x * x for x in raw_mr)) / n_par)
            sc_13 = (10.0 ** (-13.0 / 20.0)) / cur_m_rms
            ml_13 = [x * sc_13 for x in raw_ml]
            mr_13 = [x * sc_13 for x in raw_mr]
            set_ctrl(runner, profile=3, vl=-1, virt=-1, reg=-1, hw=1, sys_vol=-36.0, loudness=-1)
            m13_l, m13_r = runner.process(ml_13, mr_13)
            set_ctrl(runner, profile=mi_prof, vl=-1, virt=-1, reg=-1, hw=1, sys_vol=-36.0, loudness=-1)
            d13_l, d13_r = runner.process(ml_13, mr_13)
            m13_db = 0.5 * (rms_db(m13_l[-16384:]) + rms_db(m13_r[-16384:]))
            d13_db = 0.5 * (rms_db(d13_l[-16384:]) + rms_db(d13_r[-16384:]))
            assert abs(d13_db - m13_db) <= 2.2, (
                f"Expected -13 dBFS dynamic vs music parity within +-2.2 dB: dyn={d13_db:+.2f}, mus={m13_db:+.2f}"
            )

            # Quiet -30 dBFS stereo content: dynamic + VL-DRC lifts strongly (> +3 dB and >= music - 0.5 dB)
            sc_30 = (10.0 ** (-30.0 / 20.0)) / cur_m_rms
            ml_30 = [x * sc_30 for x in raw_ml]
            mr_30 = [x * sc_30 for x in raw_mr]
            set_ctrl(runner, profile=3, vl=-1, virt=-1, reg=-1, hw=1, sys_vol=-36.0, loudness=-1)
            m30_l, m30_r = runner.process(ml_30, mr_30)
            set_ctrl(runner, profile=mi_prof, vl=-1, virt=-1, reg=-1, hw=1, sys_vol=-36.0, loudness=-1)
            d30_l, d30_r = runner.process(ml_30, mr_30)
            in30_db = 0.5 * (rms_db(ml_30[-16384:]) + rms_db(mr_30[-16384:]))
            m30_db = 0.5 * (rms_db(m30_l[-16384:]) + rms_db(m30_r[-16384:]))
            d30_db = 0.5 * (rms_db(d30_l[-16384:]) + rms_db(d30_r[-16384:]))
            assert (d30_db - in30_db) > 3.0 and d30_db >= m30_db - 0.5, (
                f"Expected quiet -30 dBFS dynamic lift >+3 dB and >=music-0.5: dyn={d30_db - in30_db:+.2f}, mus={m30_db - in30_db:+.2f}"
            )

        # 15. CPU benchmark: 10 seconds of 48 kHz stereo in < 1.0% CPU (hw=0 full SW stack + loudness)
        bench_len = FS * 10
        bench_l = (ctypes.c_float * BLOCK)(*sine(997.0, 0.1, BLOCK))
        bench_r = (ctypes.c_float * BLOCK)(*sine(1499.0, 0.1, BLOCK))
        set_ctrl(runner, profile=1, vl=1, virt=1, reg=1, hw=0, sys_vol=-20.0, loudness=-1)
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

        # 16. Denormal-free silence decay (64-sample quantum, active Virtualizer/FDN + adaptive smoothers)
        dn_runner = PluginRunner(lib, 0)
        try:
            q_blk = 64
            dn_in_l = (ctypes.c_float * q_blk)()
            dn_in_r = (ctypes.c_float * q_blk)()
            dn_out_l = (ctypes.c_float * q_blk)()
            dn_out_r = (ctypes.c_float * q_blk)()
            set_ctrl(dn_runner, profile=1, vl=1, virt=1, reg=1, hw=1, sys_vol=-30.0, loudness=-1)
            dn_conn = dn_runner.desc.contents.connect_port
            dn_conn(dn_runner.handle, 0, dn_in_l)
            dn_conn(dn_runner.handle, 1, dn_in_r)
            dn_conn(dn_runner.handle, 2, dn_out_l)
            dn_conn(dn_runner.handle, 3, dn_out_r)
            dn_run = dn_runner.desc.contents.run

            active_hops_us: list[float] = []
            phase = 0
            for q in range(1128):  # 1.504s (multiple of 8 quanta so every hop is 512 samples)
                for i in range(q_blk):
                    t = (phase + i) / float(FS)
                    dn_in_l[i] = 0.25 * math.sin(2.0 * math.pi * 440.0 * t) + 0.15 * math.sin(2.0 * math.pi * 1234.0 * t)
                    dn_in_r[i] = 0.20 * math.sin(2.0 * math.pi * 440.0 * t + 0.7) + 0.15 * math.sin(2.0 * math.pi * 2345.0 * t)
                phase += q_blk
                t_s = time.perf_counter_ns()
                dn_run(dn_runner.handle, q_blk)
                hop_us = (time.perf_counter_ns() - t_s) / 1000.0
                if q % 8 == 7:
                    active_hops_us.append(hop_us)

            for i in range(q_blk):
                dn_in_l[i] = 0.0
                dn_in_r[i] = 0.0
            silence_hops_us: list[float] = []
            for q in range(4500):  # 6.0s silence covers full decay into subnormal range without FTZ/DAZ
                t_s = time.perf_counter_ns()
                dn_run(dn_runner.handle, q_blk)
                hop_us = (time.perf_counter_ns() - t_s) / 1000.0
                if q % 8 == 7:
                    silence_hops_us.append(hop_us)
                    assert all(math.isfinite(dn_out_l[j]) and math.isfinite(dn_out_r[j]) for j in range(q_blk))

            active_hops_us.sort()
            silence_hops_us.sort()
            active_p50 = active_hops_us[len(active_hops_us) // 2]
            silence_p95 = silence_hops_us[int(len(silence_hops_us) * 0.95)]
            assert silence_p95 < max(active_p50 * 4.0, 500.0), (
                f"Denormal latency spike during silence: active_p50={active_p50:.1f}us, silence_p95={silence_p95:.1f}us"
            )
        finally:
            dn_runner.close()

        print(
            f"[PASS] {xml_path.name}: VL({vl_quiet_diff:+.2f}/{vl_hot_diff:+.2f}dB) "
            f"ISO({tilt_on - tilt_off:+.2f}dB) Loud30({iso_vol_tilt:+.2f}dB) "
            f"VolReg({hiv_delta:+.2f}dB) IEQ({out_tilt - in_tilt:+.2f}dB) "
            f"DE({de_boost_delta:+.2f}dB, noise={noise_boost:+.2f}dB) "
            f"XTC({xtc_r:.1f}dBFS, bass_leak={bass_leak_r:.1f}) SW_AO({ao_boost_delta:+.2f}dB) "
            f"CPU={cpu_pct:.3f}% Denorm(p95={silence_p95:.1f}us)"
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
        assert d.contents.PortCount == 11
        names = [d.contents.PortNames[p] for p in range(11)]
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

        # Virtualizer front speaker angle variation (10 deg vs 30 deg XTC)
        p_ang30 = Path(td) / "a_ang30.xml"
        p_ang30.write_text(
            SYNTH_XML_A.replace(
                '<virtualizer-front-speaker-angle value="10"/>',
                '<virtualizer-front-speaker-angle value="30"/>',
                1,
            ),
            encoding="utf-8",
        )
        burst_ang_l = sine(1000.0, 0.25, 16384)
        burst_ang_r = [0.0] * 16384
        os.environ["SPEAKER_TUNE_SPEAKER_XML"] = str(p_a)
        ra10 = PluginRunner(lib, 0)
        set_ctrl(ra10, profile=1, vl=0, virt=1, reg=0, hw=1)
        _, r10 = ra10.process(burst_ang_l, burst_ang_r)
        ra10.close()

        os.environ["SPEAKER_TUNE_SPEAKER_XML"] = str(p_ang30)
        ra30 = PluginRunner(lib, 0)
        set_ctrl(ra30, profile=1, vl=0, virt=1, reg=0, hw=1)
        _, r30 = ra30.process(burst_ang_l, burst_ang_r)
        ra30.close()
        os.environ.pop("SPEAKER_TUNE_SPEAKER_XML", None)
        ang_delta = abs(rms_db(r30[2048:]) - rms_db(r10[2048:]))
        assert ang_delta > 0.3, f"Expected virtualizer angle 10 vs 30 deg XTC diff > 0.3 dB, got {ang_delta:.3f} dB"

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
