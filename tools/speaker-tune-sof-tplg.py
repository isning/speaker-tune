#!/usr/bin/env python3
"""Device-independent SOF4 IPC4 topology patcher parameterized from XML calibration.

Upgrades SOF pipeline.2 (Speaker HDA Analog Playback):
  mixout.2.1 -> gain.2.1 -> eqiir.2.1 -> eqfir.2.1 -> drc.2.1 -> dai-copier
to:
  mixout.2.1 -> gain.2.1 -> eqiir.2.1 (10-biquad XML Audio Optimizer + preamp)
    -> multiband_drc.2.1 (XML Music Multi-Band Compressor, dedicated ALSA switch)
    -> multiband_drc.2.2 (3-band LR4 safety Regulator + VolMax/preamp restore, dedicated switch)
    -> dai-copier.HDA.Analog.playback

Note: when PipeWire volume feedback is active, `speaker-tune-ctl` keeps
`Post Mixer Analog Music MBDRC switch` off at runtime while the PipeWire
LADSPA stage runs the XML Multi-Band Compressor pre-volume.
"""

from __future__ import annotations

import argparse
from dataclasses import dataclass
import math
from pathlib import Path
import re
import struct
import subprocess
import tempfile
import xml.etree.ElementTree as ET

import numpy as np
from scipy.optimize import least_squares

FS_HZ = 48000.0
VERSION = "0.2.0"
XML_DB_SCALE = 16.0
Q30_SCALE = 1 << 30
Q24_SCALE = 1 << 24
Q20_SCALE = 1 << 20
Q14_SCALE = 1 << 14
Q12_SCALE = 1 << 12
Q30_LIMIT = 2_145_000_000
INT32_MIN = -(1 << 31)
INT32_MAX = (1 << 31) - 1
SOF_EXP_MAX_ABS = 7.8
MAX_TLV_PAYLOAD_BYTES = 1024
SOF_ABI_VERSION = 0x0301A000
TPLG_MAGIC = 0x41536F43
TPLG_TYPE_DAPM_WIDGET = 5

FALLBACK_BAND20_HZ = (
    47,
    141,
    234,
    328,
    469,
    656,
    844,
    1031,
    1313,
    1688,
    2250,
    3000,
    3750,
    4688,
    5813,
    7125,
    9000,
    11250,
    13875,
    19688,
)

MB_DRC_UUID = "56:22:9f:0d:4f:8e:b3:47:84:48:23:9a:33:4f:11:91"
DEFAULT_RELEASE_ZONE = (0.09, 0.16, 0.42, 0.98)
DEFAULT_RELEASE_SPACING = 5
DEFAULT_PRE_DELAY_S = 0.006

_REL_POLY_MATRIX = (
    (0.9999999999999998, 1.8432219684323923e-16, -1.9373394351676423e-16, 8.824516011816245e-18),
    (-1.5788320352845888, 2.3305837032074286, -0.9141194204840429, 0.1623677525612032),
    (0.5334142869106424, -1.272736789213631, 0.9258856042207512, -0.18656310191776226),
    (0.08783463138207234, -0.1694162967925622, 0.08588057951595272, -0.00429891410546283),
    (-0.042416883008123074, 0.1115693827987602, -0.09764676325265872, 0.028494263462021576),
)

MUSIC_MBDRC_PREFIX = "Post Mixer Analog Music MBDRC"
MUSIC_MBDRC_SWITCH = f"{MUSIC_MBDRC_PREFIX} switch"
MUSIC_MBDRC_BYTES = f"{MUSIC_MBDRC_PREFIX} bytes"
REG_MBDRC_PREFIX = "Post Mixer Analog Reg MBDRC"
REG_MBDRC_SWITCH = f"{REG_MBDRC_PREFIX} switch"
REG_MBDRC_BYTES = f"{REG_MBDRC_PREFIX} bytes"


@dataclass(frozen=True)
class XmlCalibration:
    xml_path: Path
    freqs_hz: np.ndarray
    ao_enable: bool
    ao_db: np.ndarray
    reg_th_high_db: np.ndarray
    reg_th_low_db: np.ndarray
    reg_isolated: np.ndarray
    volmax_boost_db: float
    music_mbc_groups: tuple[dict[str, float | int], ...]


@dataclass(frozen=True)
class MbDrcBandSpec:
    name: str
    threshold_db: float
    knee_db: float
    ratio: float
    attack_s: float
    release_s: float
    pre_delay_s: float = DEFAULT_PRE_DELAY_S
    release_spacing: int = DEFAULT_RELEASE_SPACING
    release_zone: tuple[float, float, float, float] = DEFAULT_RELEASE_ZONE
    makeup_db: float | None = None
    post_gain_db: float = 0.0
    enabled: int = 1


def _parse_csv_ints(raw: str) -> list[int]:
    return [int(tok.strip()) for tok in raw.split(",") if tok.strip()]


def _resolve_array20(el: ET.Element | None, presets: dict[str, list[int]], ctx: str) -> list[int] | None:
    if el is None:
        return None
    raw = el.attrib.get("value") or el.attrib.get("target")
    if raw:
        vals = _parse_csv_ints(raw)
        if len(vals) != 20:
            raise ValueError(f"Expected 20 integers in {ctx}, got {len(vals)}")
        return vals
    pname = el.attrib.get("preset")
    if pname:
        if pname not in presets:
            raise ValueError(f"Unknown preset '{pname}' in {ctx}")
        return list(presets[pname])
    return None


def load_xml_calibration(
    xml_path: Path,
    endpoint: str = "internal_speaker",
    mode: str = "normal",
    profile: str = "movie",
    music_profile: str = "music",
) -> XmlCalibration:
    if not xml_path.is_file():
        raise FileNotFoundError(f"Calibration XML not found: {xml_path}")

    root = ET.fromstring(xml_path.read_bytes())
    const = root.find("constant")
    presets: dict[str, list[int]] = {}
    freqs = list(FALLBACK_BAND20_HZ)
    if const is not None:
        bf = const.find("band_20_freq")
        if bf is not None and "fs_48000" in bf.attrib:
            parsed_freqs = _parse_csv_ints(bf.attrib["fs_48000"])
            if len(parsed_freqs) == 20:
                freqs = parsed_freqs
        for child in const:
            raw = child.attrib.get("target") or child.attrib.get("value")
            if raw:
                vals = _parse_csv_ints(raw)
                if len(vals) == 20:
                    presets[child.tag] = vals
    freqs_hz = np.array(freqs, dtype=float)

    ep = root.find(f".//endpoint[@type='{endpoint}'][@operating_mode='{mode}']")
    if ep is None:
        raise ValueError(f"Missing endpoint[@type='{endpoint}'][@operating_mode='{mode}'] in {xml_path}")

    prof = ep.find(f"profile[@type='{profile}']")
    if prof is None:
        raise ValueError(f"Missing profile[@type='{profile}'] under {endpoint}/{mode}")
    vl = prof.find("tuning-vlldp")
    cp = prof.find("tuning-cp")
    if vl is None:
        raise ValueError(f"Missing tuning-vlldp under profile '{profile}'")

    ao_en_el = vl.find("audio-optimizer-enable")
    ao_enable = bool(ao_en_el is not None and int(ao_en_el.attrib.get("value", "0")) != 0)
    ao_bands = vl.find("audio-optimizer-bands")
    ao_ch0 = _resolve_array20(ao_bands.find("ch_00") if ao_bands is not None else None, presets, "audio-optimizer ch_00")
    ao_db = (np.array(ao_ch0, dtype=float) / XML_DB_SCALE) if ao_ch0 is not None else np.zeros(20, dtype=float)

    reg = vl.find("regulator-tuning")
    th_hi_raw = _resolve_array20(reg.find("threshold_high") if reg is not None else None, presets, "threshold_high")
    th_lo_raw = _resolve_array20(reg.find("threshold_low") if reg is not None else None, presets, "threshold_low")
    iso_raw = _resolve_array20(reg.find("isolated_band") if reg is not None else None, presets, "isolated_band")
    reg_th_high_db = (np.array(th_hi_raw, dtype=float) / XML_DB_SCALE) if th_hi_raw is not None else np.zeros(20)
    reg_th_low_db = (np.array(th_lo_raw, dtype=float) / XML_DB_SCALE) if th_lo_raw is not None else np.full(20, -12.0)
    reg_isolated = np.array(iso_raw, dtype=int) if iso_raw is not None else np.zeros(20, dtype=int)

    vm_el = cp.find("volmax-boost") if cp is not None else None
    volmax_boost_db = (float(int(vm_el.attrib["value"])) / XML_DB_SCALE) if (vm_el is not None and "value" in vm_el.attrib) else 0.0

    music_mbc: list[dict[str, float | int]] = []
    m_prof = ep.find(f"profile[@type='{music_profile}']")
    if m_prof is not None:
        m_vl = m_prof.find("tuning-vlldp")
        if m_vl is not None:
            mb_en = m_vl.find("mb-compressor-enable")
            mb_tun = m_vl.find("mb-compressor-tuning")
            if mb_en is not None and int(mb_en.attrib.get("value", "0")) != 0 and mb_tun is not None:
                gc_el = mb_tun.find("group_count")
                gc = int(gc_el.attrib["value"]) if (gc_el is not None and "value" in gc_el.attrib) else 0
                for idx in range(gc):
                    bg_el = mb_tun.find(f"band_group_{idx}")
                    if bg_el is None or "value" not in bg_el.attrib:
                        continue
                    vals = _parse_csv_ints(bg_el.attrib["value"])
                    if len(vals) != 6:
                        continue
                    x_idx, thr_raw, gain_raw, att_raw, rel_raw, mk_raw = vals
                    ratio = 1.01 if gain_raw >= 32767 else (100.0 if gain_raw <= 0 else max(1.01, 32768.0 / gain_raw))
                    xover_hz = float(freqs[x_idx]) if 0 <= x_idx < len(freqs) else FS_HZ * 0.5
                    music_mbc.append(
                        {
                            "group": idx,
                            "xover_idx": x_idx,
                            "xover_hz": xover_hz,
                            "threshold_db": thr_raw / XML_DB_SCALE,
                            "ratio": ratio,
                            "attack_s": max(0.001, att_raw / 1000.0),
                            "release_s": max(0.005, rel_raw / 1000.0),
                            "makeup_db": mk_raw / XML_DB_SCALE,
                        }
                    )

    return XmlCalibration(
        xml_path=xml_path,
        freqs_hz=freqs_hz,
        ao_enable=ao_enable,
        ao_db=ao_db,
        reg_th_high_db=reg_th_high_db,
        reg_th_low_db=reg_th_low_db,
        reg_isolated=reg_isolated,
        volmax_boost_db=volmax_boost_db,
        music_mbc_groups=tuple(music_mbc),
    )


def round_octave(x: float) -> int:
    return int(math.floor(x + 0.5)) if x >= 0.0 else -int(math.floor(-x + 0.5))


def quant_q(val: float, bits: int, qf: int) -> int:
    cmax = (1 << (bits - 1)) - 1
    cmin = -(1 << (bits - 1))
    qv = round_octave(val * (1 << qf))
    return max(cmin, min(cmax, qv))


def peaking_biquad(fc_hz: float, q_val: float, gain_db: float, fs_hz: float = FS_HZ) -> tuple[np.ndarray, np.ndarray]:
    amp = 10.0 ** (gain_db / 40.0)
    w0 = 2.0 * math.pi * fc_hz / fs_hz
    alpha = math.sin(w0) / (2.0 * q_val)
    cos_w0 = math.cos(w0)
    b = np.array([1.0 + alpha * amp, -2.0 * cos_w0, 1.0 - alpha * amp], dtype=float)
    a = np.array([1.0 + alpha / amp, -2.0 * cos_w0, 1.0 - alpha / amp], dtype=float)
    return b / a[0], a / a[0]


def quantize_biquads(
    biquad_specs: tuple[tuple[float, float, float], ...],
    preamp_db: float,
) -> list[tuple[int, int, int, int, int, int, int]]:
    if preamp_db > 0.0:
        raise ValueError(f"preamp_db must be <= 0.0, got {preamp_db}")
    rows: list[tuple[int, int, int, int, int, int, int]] = []
    for idx, (fc_hz, q_val, gain_db) in enumerate(biquad_specs):
        b, a = peaking_biquad(fc_hz, q_val, gain_db)
        a1, a2 = float(a[1]), float(a[2])
        if not (a2 < 1.0 and (1.0 + a1 + a2) > 0.0 and (1.0 - a1 + a2) > 0.0):
            raise ValueError(f"Unstable pole at section {idx} (fc={fc_hz}, a1={a1}, a2={a2})")
        b_s = b * 0.5
        q_vals = (
            int(round(-a2 * Q30_SCALE)),
            int(round(-a1 * Q30_SCALE)),
            int(round(float(b_s[2]) * Q30_SCALE)),
            int(round(float(b_s[1]) * Q30_SCALE)),
            int(round(float(b_s[0]) * Q30_SCALE)),
        )
        for qv in q_vals:
            if abs(qv) > Q30_LIMIT:
                raise ValueError(f"Q2.30 coefficient {qv} exceeds {Q30_LIMIT} at section {idx}")
        if idx == 0:
            out_gain = int(round(2.0 * (10.0 ** (preamp_db / 20.0)) * Q14_SCALE))
            out_gain = max(1, min(32767, out_gain))
        else:
            out_gain = 32767
        rows.append((*q_vals, 0, out_gain))
    return rows


def build_iir_tlv_payload(biquad_specs: tuple[tuple[float, float, float], ...], preamp_db: float) -> bytes:
    rows = quantize_biquads(biquad_specs, preamp_db)
    n_sec = len(rows)
    header = bytearray(28)
    assign = struct.pack("<2i", 0, 0)
    df2t_hdr = struct.pack("<6I", n_sec, n_sec, 0, 0, 0, 0)
    sec_bytes = b"".join(struct.pack("<7i", *row) for row in rows)
    body_size = len(header) + len(assign) + len(df2t_hdr) + len(sec_bytes)
    struct.pack_into("<7I", header, 0, body_size, 2, 1, 0, 0, 0, 0)
    body = bytes(header) + assign + df2t_hdr + sec_bytes
    abi_hdr = struct.pack("<4sIIIIIII", b"SOF4", 0, len(body), SOF_ABI_VERSION, 0, 0, 0, 0)
    payload = abi_hdr + body
    if len(payload) > MAX_TLV_PAYLOAD_BYTES:
        raise ValueError(f"IIR TLV size {len(payload)} exceeds {MAX_TLV_PAYLOAD_BYTES}")
    return payload


def eval_quantized_iir_db(payload: bytes, freqs_hz: np.ndarray) -> np.ndarray:
    magic, _abi_type, body_size, _abi_ver = struct.unpack_from("<4sIII", payload, 0)
    if magic != b"SOF4" or 32 + body_size != len(payload):
        raise ValueError("Invalid SOF4 IIR payload")
    body = payload[32:]
    resp_a, resp_b = struct.unpack_from("<2i", body, 28)
    if resp_a < 0 or resp_b < 0:
        return np.zeros_like(freqs_hz, dtype=float)
    num_sec, _ = struct.unpack_from("<2I", body, 36)
    w = 2.0 * math.pi * freqs_hz / FS_HZ
    z1 = np.exp(-1j * w)
    z2 = np.exp(-2j * w)
    resp = np.ones_like(z1, dtype=complex)
    for idx in range(num_sec):
        q_ma2, q_ma1, q_b2, q_b1, q_b0, shift, out_gain = struct.unpack_from("<7i", body, 60 + idx * 28)
        b0, b1, b2 = q_b0 / Q30_SCALE, q_b1 / Q30_SCALE, q_b2 / Q30_SCALE
        ma1, ma2 = q_ma1 / Q30_SCALE, q_ma2 / Q30_SCALE
        gain = (out_gain / Q14_SCALE) * (2.0 ** (-shift))
        resp *= gain * (b0 + b1 * z1 + b2 * z2) / (1.0 - ma1 * z1 - ma2 * z2)
    return 20.0 * np.log10(np.maximum(np.abs(resp), 1e-12))


def _eval_10_biquads_db(params: np.ndarray, freqs_hz: np.ndarray) -> np.ndarray:
    w = (2.0 * math.pi * freqs_hz / FS_HZ)[None, :]
    z1 = np.exp(-1j * w)
    z2 = z1 * z1

    log_fc = params[0::3]
    q_val = params[1::3]
    g_db = params[2::3]
    w0 = (2.0 * math.pi * (10.0 ** log_fc) / FS_HZ)[:, None]
    amp = (10.0 ** (g_db / 40.0))[:, None]
    alpha = np.sin(w0) / (2.0 * q_val[:, None])
    cos_w0 = np.cos(w0)
    a0 = 1.0 + alpha / amp
    b0 = (1.0 + alpha * amp) / a0
    b1 = (-2.0 * cos_w0) / a0
    b2 = (1.0 - alpha * amp) / a0
    a1 = (-2.0 * cos_w0) / a0
    a2 = (1.0 - alpha / amp) / a0

    h = (b0 + b1 * z1 + b2 * z2) / (1.0 + a1 * z1 + a2 * z2)
    tot = np.prod(h, axis=0)
    return 20.0 * np.log10(np.maximum(np.abs(tot), 1e-12))


def fit_ao_iir_payload(cal: XmlCalibration) -> tuple[bytes, float, float]:
    """Fit 10 RBJ peaking biquads to XML audio-optimizer curve; return (blob, preamp_db, rmse_db)."""
    if not cal.ao_enable or float(np.max(np.abs(cal.ao_db))) < 1e-3:
        biquads = tuple((1000.0, 1.0, 0.0) for _ in range(10))
        payload = build_iir_tlv_payload(biquads, 0.0)
        q_db = eval_quantized_iir_db(payload, cal.freqs_hz)
        rmse = float(np.sqrt(np.mean((q_db - cal.ao_db) ** 2)))
        return payload, 0.0, rmse

    preamp_db = min(0.0, -float(np.max(cal.ao_db)))
    target_bands_db = cal.ao_db + preamp_db

    f_dense = np.geomspace(float(cal.freqs_hz[0]), float(cal.freqs_hz[-1]), 80)
    y_dense = np.interp(np.log10(f_dense), np.log10(cal.freqs_hz), cal.ao_db)
    f_fit = np.concatenate([cal.freqs_hz, f_dense])
    y_fit = np.concatenate([cal.ao_db, y_dense])
    w_fit = np.concatenate([np.full_like(cal.freqs_hz, 5.0), np.full_like(f_dense, 0.35)])

    lo = np.tile([math.log10(35.0), 0.4, -14.0], 10)
    hi = np.tile([math.log10(22000.0), 7.5, 14.0], 10)

    salience = np.abs(cal.ao_db) + 0.5 * np.abs(np.gradient(cal.ao_db))
    top_idx = np.sort(np.argsort(salience)[-10:])
    seed_sal_fc = cal.freqs_hz[top_idx]
    seed_a_fc = np.array([130.0, 245.0, 465.0, 1068.0, 1225.0, 2212.0, 3734.0, 6967.0, 11930.0, 19765.0])
    seed_b_fc = np.geomspace(float(cal.freqs_hz[0]) * 1.2, float(cal.freqs_hz[-1]) * 0.98, 10)

    best: tuple[float, bytes] | None = None
    for fcs in (seed_sal_fc, seed_a_fc, seed_b_fc):
        init_g = np.clip(0.55 * np.interp(np.log10(fcs), np.log10(cal.freqs_hz), cal.ao_db), -12.0, 12.0)
        x0 = np.empty(30, dtype=float)
        x0[0::3] = np.clip(np.log10(fcs), lo[0::3] + 1e-3, hi[0::3] - 1e-3)
        x0[1::3] = 1.6
        x0[2::3] = init_g

        res = least_squares(
            lambda p: w_fit * (_eval_10_biquads_db(p, f_fit) - y_fit),
            x0,
            bounds=(lo, hi),
            method="trf",
            max_nfev=400,
        )
        specs = tuple(
            (float(10.0 ** res.x[3 * i]), float(res.x[3 * i + 1]), float(res.x[3 * i + 2]))
            for i in range(10)
        )
        try:
            payload = build_iir_tlv_payload(specs, preamp_db)
        except ValueError:
            continue
        q_db = eval_quantized_iir_db(payload, cal.freqs_hz)
        rmse = float(np.sqrt(np.mean((q_db - target_bands_db) ** 2)))
        if best is None or rmse < best[0]:
            best = (rmse, payload)

    if best is None:
        raise RuntimeError("Failed to find stable quantized 10-biquad SOF4 IIR solution")
    rmse, payload = best
    if rmse >= 0.50:
        raise ValueError(f"10-biquad IIR fit RMSE {rmse:.4f} dB exceeds 0.50 dB budget")
    return payload, preamp_db, rmse


def lp_2nd_butterworth(fc_hz: float, fs_hz: float) -> tuple[list[float], list[float]]:
    cutoff = max(0.0, min(fc_hz / (fs_hz * 0.5), 1.0))
    if cutoff in (0.0, 1.0):
        return [cutoff, 0.0, 0.0], [1.0, 0.0, 0.0]
    d = math.sqrt(2.0)
    theta = math.pi * cutoff
    sn = 0.5 * d * math.sin(theta)
    beta = 0.5 * (1.0 - sn) / (1.0 + sn)
    gamma = (0.5 + beta) * math.cos(theta)
    alpha = 0.25 * (0.5 + beta - gamma)
    return [2.0 * alpha, 4.0 * alpha, 2.0 * alpha], [1.0, -2.0 * gamma, 2.0 * beta]


def hp_2nd_butterworth(fc_hz: float, fs_hz: float) -> tuple[list[float], list[float]]:
    cutoff = max(0.0, min(fc_hz / (fs_hz * 0.5), 1.0))
    if cutoff in (0.0, 1.0):
        return [1.0 - cutoff, 0.0, 0.0], [1.0, 0.0, 0.0]
    d = math.sqrt(2.0)
    theta = math.pi * cutoff
    sn = 0.5 * d * math.sin(theta)
    beta = 0.5 * (1.0 - sn) / (1.0 + sn)
    gamma = (0.5 + beta) * math.cos(theta)
    alpha = 0.25 * (0.5 + beta + gamma)
    return [2.0 * alpha, -4.0 * alpha, 2.0 * alpha], [1.0, -2.0 * gamma, 2.0 * beta]


def _quant_biquad_q30(b: list[float], a: list[float], shift: int = 0, gain: float = 1.0) -> list[int]:
    return [
        quant_q(-a[2], 32, 30),
        quant_q(-a[1], 32, 30),
        quant_q(b[2], 32, 30),
        quant_q(b[1], 32, 30),
        quant_q(b[0], 32, 30),
        int(shift),
        quant_q(gain, 16, 14),
    ]


def gen_crossover_coefs(num_bands: int, fs_hz: float, fcs_hz: tuple[float, ...]) -> list[int]:
    flat = ([1.0, 0.0, 0.0], [0.0, 0.0, 0.0])
    if num_bands == 1:
        lp_stages = [flat, flat, flat]
        hp_stages = [flat, flat, flat]
    elif num_bands == 2:
        if len(fcs_hz) != 1:
            raise ValueError(f"2-way crossover expects 1 cutoff, got {fcs_hz}")
        fc = fcs_hz[0]
        lp_stages = [lp_2nd_butterworth(fc, fs_hz), flat, flat]
        hp_stages = [hp_2nd_butterworth(fc, fs_hz), flat, flat]
    elif num_bands == 3:
        if len(fcs_hz) != 2 or not (0.0 < fcs_hz[0] < fcs_hz[1] < fs_hz * 0.5):
            raise ValueError(f"3-way crossover expects ordered (fc_low, fc_high), got {fcs_hz}")
        fc_low, fc_high = fcs_hz
        lp_stages = [
            lp_2nd_butterworth(fc_low, fs_hz),
            lp_2nd_butterworth(fc_high, fs_hz),
            lp_2nd_butterworth(fc_high, fs_hz),
        ]
        hp_stages = [
            hp_2nd_butterworth(fc_low, fs_hz),
            hp_2nd_butterworth(fc_high, fs_hz),
            hp_2nd_butterworth(fc_high, fs_hz),
        ]
    else:
        raise ValueError(f"Unsupported num_bands={num_bands}")
    coefs: list[int] = []
    for lp, hp in zip(lp_stages, hp_stages):
        coefs.extend(_quant_biquad_q30(*lp))
        coefs.extend(_quant_biquad_q30(*hp))
    return coefs


def _emp_deemp_stage(gain: float, f1_norm: float, f2_norm: float) -> tuple[list[float], list[float]]:
    gk = 1.0 - gain / 20.0
    z1 = math.exp(-(f1_norm * gk) * math.pi)
    p1 = math.exp(-(f1_norm / gk) * math.pi)
    z2 = math.exp(-(f2_norm * gk) * math.pi)
    p2 = math.exp(-(f2_norm / gk) * math.pi)
    b0, b1, b2 = 1.0, -(z1 + z2), z1 * z2
    a0, a1, a2 = 1.0, -(p1 + p2), p1 * p2
    alpha = (a0 + a1 + a2) / (b0 + b1 + b2)
    beta = (b0 + b1 + b2) / (a0 + a1 + a2)
    return [-a2, -a1, b2, b1, b0, 0.0, alpha], [-b2, -b1, a2 * beta, a1 * beta, a0 * beta, 0.0, 1.0]


def gen_emp_deemp(
    stage_gain: float = 0.01,
    stage_ratio: float = 2.0,
    anchor_hz: float = 15000.0,
    fs_hz: float = FS_HZ,
) -> tuple[list[int], list[int]]:
    anchor = anchor_hz / (fs_hz * 0.5)
    emp1, deemp1 = _emp_deemp_stage(stage_gain, anchor, anchor / stage_ratio)
    anchor2 = anchor / (stage_ratio * stage_ratio)
    emp2, deemp2 = _emp_deemp_stage(stage_gain, anchor2, anchor2 / stage_ratio)
    gain_prod = emp1[6] * emp2[6]
    rshift = 0
    while abs(gain_prod) >= 2.0:
        gain_prod /= 2.0
        rshift -= 1
    emp1_adj = [*emp1[:5], 0.0, 1.0]
    emp2_adj = [*emp2[:5], float(rshift), gain_prod]

    def _quant_stage(row: list[float]) -> list[int]:
        return [quant_q(v, 32, 30) for v in row[:5]] + [int(row[5]), quant_q(row[6], 16, 14)]

    return _quant_stage(emp1_adj) + _quant_stage(emp2_adj), _quant_stage(deemp1) + _quant_stage(deemp2)


def drc_knee_curve(lin_thr: float, x: float, k: float) -> float:
    if x < lin_thr:
        return x
    return lin_thr + (1.0 - math.exp(-k * (x - lin_thr))) / k


def drc_slope_at(lin_thr: float, x: float, k: float) -> float:
    if x < lin_thr:
        return 1.0
    x2 = x * 1.001
    y1 = drc_knee_curve(lin_thr, x, k)
    y2 = drc_knee_curve(lin_thr, x2, k)
    return (math.log10(y2) - math.log10(y1)) / (math.log10(x2) - math.log10(x))


def sof_drc_k_at_slope(db_thr: float, db_knee: float, lin_thr: float, desired_slope: float) -> float:
    x = 10.0 ** ((db_thr + db_knee) / 20.0)
    min_k, max_k, k = 0.1, 10000.0, 5.0
    for _ in range(15):
        if drc_slope_at(lin_thr, x, k) < desired_slope:
            max_k = k
        else:
            min_k = k
        k = math.sqrt(min_k * max_k)
    return k


def compute_drc_curve_params(
    db_threshold: float, db_knee: float, ratio: float
) -> tuple[float, float, float, float, float, float, float]:
    lin_thr = 10.0 ** (db_threshold / 20.0)
    knee_thr = 10.0 ** ((db_threshold + db_knee) / 20.0)
    inv_ratio = 1.0 / ratio
    k = sof_drc_k_at_slope(db_threshold, db_knee, lin_thr, inv_ratio)
    alpha = lin_thr + 1.0 / k
    beta = -math.exp(k * lin_thr) / k
    y0 = drc_knee_curve(lin_thr, knee_thr, k)
    ratio_base = y0 * (knee_thr ** (-inv_ratio))
    return lin_thr, knee_thr, inv_ratio, k, alpha, beta, ratio_base


def solve_drc_threshold_for_ceiling(ceiling_db: float, knee_db: float, ratio: float, makeup_db: float) -> float:
    mg = 10.0 ** (makeup_db / 20.0)
    target = 10.0 ** (ceiling_db / 20.0)
    lo, hi = -60.0, 0.0
    for _ in range(80):
        mid = 0.5 * (lo + hi)
        lin_thr, knee_thr, inv_r, k, _a, _b, ratio_base = compute_drc_curve_params(mid, knee_db, ratio)
        y1 = ratio_base * (1.0 ** inv_r) if 1.0 >= knee_thr else drc_knee_curve(lin_thr, 1.0, k)
        if y1 * mg < target:
            lo = mid
        else:
            hi = mid
    return 0.5 * (lo + hi)


def gen_drc_params_ints(band: MbDrcBandSpec, fs_hz: float = FS_HZ) -> list[int]:
    lin_thr, knee_thr, inv_ratio, k, alpha, beta, ratio_base = compute_drc_curve_params(
        band.threshold_db, band.knee_db, band.ratio
    )
    max_exp_arg = k * min(knee_thr, 1.0)
    if max_exp_arg > SOF_EXP_MAX_ABS:
        raise ValueError(
            f"Band '{band.name}' k*min(knee_thr,1.0)={max_exp_arg:.4f} exceeds {SOF_EXP_MAX_ABS}"
        )
    if band.makeup_db is not None:
        master_linear_gain = 10.0 ** (band.makeup_db / 20.0)
    else:
        full_range_makeup = (1.0 / ratio_base) ** 0.6
        master_linear_gain = (10.0 ** (band.post_gain_db / 20.0)) * full_range_makeup

    attack_time = max(0.001, band.attack_s)
    one_over_attack_frames = 1.0 / (attack_time * fs_hz)
    release_frames = band.release_s * fs_hz
    sat_release_frames = 0.0025 * fs_hz
    sat_release_frames_inv_neg = -1.0 / sat_release_frames
    sat_release_rate_neg_2db = 10.0 ** ((-2.0 * sat_release_frames_inv_neg) / 20.0) - 1.0
    y = [rz * release_frames for rz in band.release_zone]
    poly_k = [sum(row[j] * y[j] for j in range(4)) for row in _REL_POLY_MATRIX]

    ints = [
        int(band.enabled),
        quant_q(band.threshold_db, 32, 24),
        quant_q(band.knee_db, 32, 24),
        quant_q(band.ratio, 32, 24),
        quant_q(band.pre_delay_s, 32, 30),
        quant_q(lin_thr, 32, 30),
        quant_q(inv_ratio, 32, 30),
        quant_q(k, 32, 20),
        quant_q(alpha, 32, 24),
        quant_q(beta, 32, 24),
        quant_q(knee_thr, 32, 24),
        quant_q(ratio_base, 32, 30),
        quant_q(master_linear_gain, 32, 24),
        quant_q(one_over_attack_frames, 32, 30),
        quant_q(sat_release_frames_inv_neg, 32, 30),
        quant_q(sat_release_rate_neg_2db, 32, 30),
        int(band.release_spacing),
        *(quant_q(kv, 32, 12) for kv in poly_k),
    ]
    for idx, val in enumerate(ints):
        if not (INT32_MIN <= val <= INT32_MAX):
            raise ValueError(f"Band '{band.name}' field[{idx}]={val} overflows int32")
    return ints


def build_mbdrc_tlv_payload(
    num_bands: int,
    enable_emp_deemp: int,
    crossover_fcs_hz: tuple[float, ...],
    bands: tuple[MbDrcBandSpec, ...],
    fs_hz: float = FS_HZ,
) -> bytes:
    if len(bands) != num_bands:
        raise ValueError(f"Expected {num_bands} bands, got {len(bands)}")
    emp_coefs, deemp_coefs = gen_emp_deemp(fs_hz=fs_hz)
    xover_coefs = gen_crossover_coefs(num_bands, fs_hz, crossover_fcs_hz)
    drc_ints: list[int] = []
    for band in bands:
        drc_ints.extend(gen_drc_params_ints(band, fs_hz=fs_hz))
    body_words = 1 + 1 + 1 + 8 + len(emp_coefs) + len(deemp_coefs) + len(xover_coefs) + len(drc_ints)
    body_size = 4 * body_words
    all_words = (
        [body_size, num_bands, int(enable_emp_deemp)]
        + [0] * 8
        + emp_coefs
        + deemp_coefs
        + xover_coefs
        + drc_ints
    )
    body = struct.pack(f"<{len(all_words)}i", *all_words)
    abi_hdr = struct.pack("<4sIIIIIII", b"SOF4", 0, body_size, SOF_ABI_VERSION, 0, 0, 0, 0)
    return abi_hdr + body


def build_music_mbdrc_blob(cal: XmlCalibration, preamp_db: float = 0.0) -> bytes:
    """Build Stage 1 Music MBC blob supporting 0..4 XML MBC groups safely (1..3 SOF bands)."""
    raw_groups = list(cal.music_mbc_groups)
    if not raw_groups:
        return build_mbdrc_tlv_payload(
            num_bands=1,
            enable_emp_deemp=0,
            crossover_fcs_hz=(),
            bands=(
                MbDrcBandSpec(
                    name="music-bypass",
                    threshold_db=0.0,
                    knee_db=6.0,
                    ratio=1.01,
                    attack_s=0.003,
                    release_s=0.25,
                    makeup_db=0.0,
                    enabled=0,
                ),
            ),
        )

    if len(raw_groups) > 3:
        tail = raw_groups[2:]
        merged = {
            "xover_hz": float(tail[-1]["xover_hz"]),
            "threshold_db": float(np.mean([float(g["threshold_db"]) for g in tail])),
            "ratio": float(np.mean([float(g["ratio"]) for g in tail])),
            "attack_s": float(np.mean([float(g["attack_s"]) for g in tail])),
            "release_s": float(np.mean([float(g["release_s"]) for g in tail])),
            "makeup_db": float(np.mean([float(g["makeup_db"]) for g in tail])),
        }
        groups = [raw_groups[0], raw_groups[1], merged]
    else:
        groups = raw_groups

    num_bands = len(groups)
    crossovers = tuple(float(groups[i]["xover_hz"]) for i in range(num_bands - 1))
    bands = tuple(
        MbDrcBandSpec(
            name=f"music-band{idx}",
            threshold_db=max(-60.0, float(g["threshold_db"]) + preamp_db),
            knee_db=6.0,
            ratio=float(g["ratio"]),
            attack_s=float(g["attack_s"]),
            release_s=float(g["release_s"]),
            makeup_db=float(g["makeup_db"]),
        )
        for idx, g in enumerate(groups)
    )
    return build_mbdrc_tlv_payload(
        num_bands=num_bands,
        enable_emp_deemp=0,
        crossover_fcs_hz=crossovers,
        bands=bands,
    )


def build_regulator_mbdrc_blob(cal: XmlCalibration, preamp_db: float) -> bytes:
    """Build Stage 2 (620 B) 3-band phase-aligned Regulator + VolMax blob from XML."""
    th_hi = cal.reg_th_high_db
    max_hi = float(np.max(th_hi))
    high_start = next((i for i in range(2, len(th_hi)) if th_hi[i] >= max_hi - 1e-3), None)
    if high_start is None:
        high_start = 7

    fc_low = math.sqrt(float(cal.freqs_hz[0]) * float(cal.freqs_hz[1]))
    fc_high = math.sqrt(float(cal.freqs_hz[high_start - 1]) * float(cal.freqs_hz[high_start]))
    makeup = -preamp_db + cal.volmax_boost_db

    ceil_sub = max(-18.0, min(-0.30, float(th_hi[0]) + 2.1125))
    ceil_mid = max(-18.0, min(-0.30, float(np.max(th_hi[1:high_start])) + 1.70))
    ceil_high = max(-18.0, min(-0.10, float(th_hi[-1]) - 0.10))

    band_specs = (
        (f"reg-sub(<{fc_low:.1f}Hz)", ceil_sub, 15.0, 5.5),
        (f"reg-woofer({fc_low:.1f}..{fc_high:.1f}Hz)", ceil_mid, 15.0, 5.5),
        (f"reg-tweeter(>={fc_high:.1f}Hz)", ceil_high, 10.0, 4.0),
    )
    bands = tuple(
        MbDrcBandSpec(
            name=name,
            threshold_db=solve_drc_threshold_for_ceiling(ceil, knee, ratio, makeup),
            knee_db=knee,
            ratio=ratio,
            attack_s=0.003,
            release_s=0.10,
            makeup_db=makeup,
        )
        for name, ceil, ratio, knee in band_specs
    )
    return build_mbdrc_tlv_payload(
        num_bands=3,
        enable_emp_deemp=0,
        crossover_fcs_hz=(fc_low, fc_high),
        bands=bands,
    )


def decode_mbdrc_summary(payload: bytes) -> dict[str, object]:
    magic, abi_type, body_size, abi_ver = struct.unpack_from("<4sIII", payload, 0)
    if magic != b"SOF4" or len(payload) != 32 + body_size:
        raise ValueError(f"Malformed SOF4 MBDRC payload: len={len(payload)}, body_size={body_size}")
    size_field, num_bands, emp_en = struct.unpack_from("<3i", payload, 32)
    if size_field != body_size:
        raise ValueError(f"Inner size {size_field} != body_size {body_size}")
    xover_offset = 32 + 4 * (11 + 14 + 14)
    xover_ints = list(struct.unpack_from("<42i", payload, xover_offset))
    drc_offset = xover_offset + 4 * 42
    bands_info = []
    for b_idx in range(num_bands):
        vals = struct.unpack_from("<22i", payload, drc_offset + b_idx * 88)
        k_val = vals[7] / Q20_SCALE
        knee_thr = vals[10] / Q24_SCALE
        mg = vals[12] / Q24_SCALE
        bands_info.append(
            {
                "band": b_idx,
                "enabled": vals[0],
                "threshold_db": round(vals[1] / Q24_SCALE, 4),
                "knee_db": round(vals[2] / Q24_SCALE, 4),
                "ratio": round(vals[3] / Q24_SCALE, 4),
                "k_min_knee_or_1": round(k_val * min(knee_thr, 1.0), 4),
                "makeup_db": round(20.0 * math.log10(mg), 4),
            }
        )
    return {
        "total_bytes": len(payload),
        "abi": hex(abi_ver),
        "abi_type": hex(abi_type),
        "num_bands": num_bands,
        "enable_emp_deemp": emp_en,
        "xover_ints": xover_ints,
        "bands": bands_info,
    }


def _eval_df1_biquad(coefs_7: list[int], z: np.ndarray) -> np.ndarray:
    a2 = -coefs_7[0] / Q30_SCALE
    a1 = -coefs_7[1] / Q30_SCALE
    b2 = coefs_7[2] / Q30_SCALE
    b1 = coefs_7[3] / Q30_SCALE
    b0 = coefs_7[4] / Q30_SCALE
    gain = (coefs_7[6] / Q14_SCALE) * (2.0 ** (-coefs_7[5]))
    num = (b0 + b1 * (z**-1) + b2 * (z**-2)) * gain
    den = 1.0 + a1 * (z**-1) + a2 * (z**-2)
    return num / den


def eval_crossover_flatness(xover_ints: list[int], num_bands: int, fs_hz: float = FS_HZ) -> tuple[float, float]:
    if num_bands == 1:
        return 0.0, 0.0
    freqs = np.geomspace(20.0, 20000.0, 4000)
    z = np.exp(1j * 2.0 * math.pi * freqs / fs_hz)
    lp0 = _eval_df1_biquad(xover_ints[0:7], z) ** 2
    hp0 = _eval_df1_biquad(xover_ints[7:14], z) ** 2
    lp1 = _eval_df1_biquad(xover_ints[14:21], z) ** 2
    hp1 = _eval_df1_biquad(xover_ints[21:28], z) ** 2
    lp2 = _eval_df1_biquad(xover_ints[28:35], z) ** 2
    hp2 = _eval_df1_biquad(xover_ints[35:42], z) ** 2
    if num_bands == 2:
        h_sum = lp0 + hp0
    elif num_bands == 3:
        h_sum = lp0 * (lp1 + hp1) + hp0 * lp2 + hp0 * hp2
    else:
        raise ValueError(f"Unsupported num_bands={num_bands}")
    mag_db = 20.0 * np.log10(np.maximum(np.abs(h_sum), 1e-12))
    return float(np.min(mag_db)), float(np.max(mag_db))


def format_tplg_bytes(data: bytes, indent: str = "\t\t") -> str:
    chunks = [":".join(f"{b:02x}" for b in data[i : i + 8]) for i in range(0, len(data), 8)]
    if len(chunks) == 1:
        return f"'{chunks[0]}'"
    lines = [f"'{chunks[0]}:"]
    for idx, chunk in enumerate(chunks[1:], start=1):
        suffix = "'" if idx == len(chunks) - 1 else ":"
        lines.append(f"{indent} {chunk}{suffix}")
    return "\n".join(lines)


def parse_ctrl_bytes_block(conf_text: str, ctrl_name: str) -> bytes:
    ctrl_pat = rf"\t'{re.escape(ctrl_name)}' \{{(?:[^{{}}]|\{{[^{{}}]*\}})*?\n\t\tdata '([^']+)'\n\t\}}"
    cm = re.search(ctrl_pat, conf_text, flags=re.DOTALL)
    if not cm:
        raise ValueError(f"Missing bytes control '{ctrl_name}' in topology conf")
    data_name = cm.group(1)
    m = re.search(rf"'{re.escape(data_name)}'\.bytes\s+'([^']+)'", conf_text, flags=re.MULTILINE)
    if not m:
        raise ValueError(f"Missing bytes block '{data_name}' in topology conf")
    return bytes(int(tok, 16) for tok in re.findall(r"[0-9a-fA-F]{2}", m.group(1)))


def replace_once(text: str, old: str, new: str, label: str) -> str:
    count = text.count(old)
    if count != 1:
        raise ValueError(f"Expected 1 occurrence for {label}, found {count}")
    return text.replace(old, new, 1)


def _mbdrc_tokens_block(name: str) -> str:
    return (
        f"\t'{name}' {{\n"
        "\t\ttoken417 417\n"
        "\t\ttoken405 405\n"
        "\t\ttoken416 416\n"
        "\t\ttoken415 415\n"
        "\t\ttoken412 412\n"
        "\t\ttoken411 411\n"
        "\t\ttoken1970 1970\n"
        "\t\ttoken1908 1908\n"
        "\t\ttoken1907 1907\n"
        "\t\ttoken1906 1906\n"
        "\t\ttoken1905 1905\n"
        "\t\ttoken1904 1904\n"
        "\t\ttoken1903 1903\n"
        "\t\ttoken1900 1900\n"
        "\t\ttoken1901 1901\n"
        "\t\ttoken1902 1902\n"
        "\t\ttoken1938 1938\n"
        "\t\ttoken1971 1971\n"
        "\t\ttoken1937 1937\n"
        "\t\ttoken1936 1936\n"
        "\t\ttoken1935 1935\n"
        "\t\ttoken1934 1934\n"
        "\t\ttoken1933 1933\n"
        "\t\ttoken1930 1930\n"
        "\t\ttoken1931 1931\n"
        "\t\ttoken1932 1932\n"
        "\t}"
    )


def _mbdrc_tuples_block(widget_name: str) -> str:
    return (
        f"\t'{widget_name}:tuple0' {{\n"
        f"\t\ttokens '{widget_name}'\n"
        "\t\ttuples {\n"
        "\t\t\t0_bool.token417 1\n"
        f"\t\t\t1_uuid.token405 '{MB_DRC_UUID}'\n"
        "\t\t\t2_word {\n"
        "\t\t\t\ttoken416 1\n"
        "\t\t\t\ttoken415 1\n"
        "\t\t\t\ttoken412 1\n"
        "\t\t\t\ttoken411 1\n"
        "\t\t\t}\n"
        "\t\t\t3_word {\n"
        "\t\t\t\ttoken1970 384\n"
        "\t\t\t\ttoken1908 1\n"
        "\t\t\t\ttoken1907 73730\n"
        "\t\t\t\ttoken1906 0\n"
        "\t\t\t\ttoken1905 1\n"
        "\t\t\t\ttoken1904 0xffffff10\n"
        "\t\t\t\ttoken1903 2\n"
        "\t\t\t\ttoken1900 48000\n"
        "\t\t\t\ttoken1901 32\n"
        "\t\t\t\ttoken1902 32\n"
        "\t\t\t}\n"
        "\t\t\t4_word {\n"
        "\t\t\t\ttoken1938 1\n"
        "\t\t\t\ttoken1971 384\n"
        "\t\t\t\ttoken1937 73730\n"
        "\t\t\t\ttoken1936 0\n"
        "\t\t\t\ttoken1935 1\n"
        "\t\t\t\ttoken1934 0xffffff10\n"
        "\t\t\t\ttoken1933 2\n"
        "\t\t\t\ttoken1930 48000\n"
        "\t\t\t\ttoken1931 32\n"
        "\t\t\t\ttoken1932 32\n"
        "\t\t\t}\n"
        "\t\t}\n"
        "\t}"
    )


def _switch_control_block(ctrl_name: str, data_prefix: str) -> str:
    return (
        f"\t'{ctrl_name}' {{\n"
        "\t\tchannel.fc.reg 1\n"
        "\t\tmax 1\n"
        "\t\tops.0 {\n"
        "\t\t\tinfo 'volsw'\n"
        "\t\t\tget 259\n"
        "\t\t\tput 259\n"
        "\t\t}\n"
        "\t\taccess.0 'read_write'\n"
        f"\t\tdata '{data_prefix}:tuple0'\n"
        "\t}"
    )


def _bytes_control_block(ctrl_name: str, data_prefix: str) -> str:
    return (
        f"\t'{ctrl_name}' {{\n"
        "\t\tmax 1024\n"
        "\t\tops.0.info 'bytes'\n"
        "\t\textops.0 {\n"
        "\t\t\tget 258\n"
        "\t\t\tput 258\n"
        "\t\t}\n"
        "\t\taccess [\n"
        "\t\t\t'tlv_read_write'\n"
        "\t\t\t'tlv_callback'\n"
        "\t\t]\n"
        f"\t\tdata '{data_prefix}:data0'\n"
        "\t}"
    )


def patch_tplg_conf(
    stock_conf: str, iir_blob: bytes, music_blob: bytes, reg_blob: bytes
) -> tuple[str, int]:
    """Patch decompiled SOF4 topology conf on pipeline.2; return (patched_conf, orig_scale_count)."""
    orig_scale_count = stock_conf.count("\tmin 0xffffdcd8")
    if orig_scale_count < 1:
        raise ValueError("Expected at least 1 'min 0xffffdcd8' scale line in decompiled conf")
    text = stock_conf.replace("\tmin 0xffffdcd8", "\tmin -9000")

    old_switch = _switch_control_block("Post Mixer Analog Playback DRC switch", "Post Mixer Analog Playback DRC")
    new_switches = (
        _switch_control_block(MUSIC_MBDRC_SWITCH, MUSIC_MBDRC_PREFIX)
        + "\n"
        + _switch_control_block(REG_MBDRC_SWITCH, REG_MBDRC_PREFIX)
    )
    text = replace_once(text, old_switch, new_switches, "SectionControlMixer DRC switch")

    old_bytes = (
        _bytes_control_block("Post Mixer Analog Playback FIR Eq bytes", "Post Mixer Analog Playback FIR")
        + "\n"
        + _bytes_control_block("Post Mixer Analog Playback DRC bytes", "Post Mixer Analog Playback DRC")
    )
    new_bytes = (
        _bytes_control_block(MUSIC_MBDRC_BYTES, MUSIC_MBDRC_PREFIX)
        + "\n"
        + _bytes_control_block(REG_MBDRC_BYTES, REG_MBDRC_PREFIX)
    )
    text = replace_once(text, old_bytes, new_bytes, "SectionControlBytes FIR/DRC")

    old_widgets = (
        "\t'eqfir.2.1' {\n"
        "\t\ttype 'effect'\n"
        "\t\tno_pm 1\n"
        "\t\tbytes 'Post Mixer Analog Playback FIR Eq bytes'\n"
        "\t\tdata 'eqfir.2.1:tuple0'\n"
        "\t}\n"
        "\t'drc.2.1' {\n"
        "\t\ttype 'effect'\n"
        "\t\tno_pm 1\n"
        "\t\tmixer 'Post Mixer Analog Playback DRC switch'\n"
        "\t\tbytes 'Post Mixer Analog Playback DRC bytes'\n"
        "\t\tdata 'drc.2.1:tuple0'\n"
        "\t}"
    )
    new_widgets = (
        "\t'multiband_drc.2.1' {\n"
        "\t\ttype 'effect'\n"
        "\t\tno_pm 1\n"
        f"\t\tmixer '{MUSIC_MBDRC_SWITCH}'\n"
        f"\t\tbytes '{MUSIC_MBDRC_BYTES}'\n"
        "\t\tdata 'multiband_drc.2.1:tuple0'\n"
        "\t}\n"
        "\t'multiband_drc.2.2' {\n"
        "\t\ttype 'effect'\n"
        "\t\tno_pm 1\n"
        f"\t\tmixer '{REG_MBDRC_SWITCH}'\n"
        f"\t\tbytes '{REG_MBDRC_BYTES}'\n"
        "\t\tdata 'multiband_drc.2.2:tuple0'\n"
        "\t}"
    )
    text = replace_once(text, old_widgets, new_widgets, "SectionWidget eqfir/drc")

    iir_pat = r"\t'Post Mixer Analog Playback IIR:data0'\.bytes\n\t\t'[^']+'"
    text, iir_n = re.subn(
        iir_pat,
        f"\t'Post Mixer Analog Playback IIR:data0'.bytes\n\t\t{format_tplg_bytes(iir_blob)}",
        text,
        count=2,
        flags=re.MULTILINE,
    )
    if iir_n != 1:
        raise ValueError(f"Expected 1 IIR:data0 block, matched {iir_n}")

    data_pat = (
        r"\t'eqfir\.2\.1:tuple0'\.tuples 'eqfir\.2\.1:tuple0'\n"
        r"\t'Post Mixer Analog Playback FIR:data0'\.bytes\n\t\t'[^']+'\n"
        r"\t'drc\.2\.1:tuple0'\.tuples 'drc\.2\.1:tuple0'\n"
        r"\t'Post Mixer Analog Playback DRC:data0'\.bytes\n\t\t'[^']+'\n"
        r"\t'Post Mixer Analog Playback DRC:tuple0'\.tuples 'Post Mixer Analog Playback DRC:tuple0'"
    )
    new_data = (
        "\t'multiband_drc.2.1:tuple0'.tuples 'multiband_drc.2.1:tuple0'\n"
        f"\t'{MUSIC_MBDRC_PREFIX}:data0'.bytes\n"
        f"\t\t{format_tplg_bytes(music_blob)}\n"
        f"\t'{MUSIC_MBDRC_PREFIX}:tuple0'.tuples '{MUSIC_MBDRC_PREFIX}:tuple0'\n"
        "\t'multiband_drc.2.2:tuple0'.tuples 'multiband_drc.2.2:tuple0'\n"
        f"\t'{REG_MBDRC_PREFIX}:data0'.bytes\n"
        f"\t\t{format_tplg_bytes(reg_blob)}\n"
        f"\t'{REG_MBDRC_PREFIX}:tuple0'.tuples '{REG_MBDRC_PREFIX}:tuple0'"
    )
    text, data_n = re.subn(data_pat, new_data, text, count=2, flags=re.MULTILINE)
    if data_n != 1:
        raise ValueError(f"Expected 1 FIR/DRC SectionData block, matched {data_n}")

    old_tokens = (
        _mbdrc_tokens_block("eqfir.2.1")
        + "\n"
        + _mbdrc_tokens_block("drc.2.1")
        + "\n"
        + "\t'Post Mixer Analog Playback DRC switch' {\n"
        "\t\ttoken1301 1301\n"
        "\t\ttoken1300 1300\n"
        "\t}"
    )
    new_tokens = (
        _mbdrc_tokens_block("multiband_drc.2.1")
        + "\n"
        + f"\t'{MUSIC_MBDRC_SWITCH}' {{\n"
        "\t\ttoken1301 1301\n"
        "\t\ttoken1300 1300\n"
        "\t}\n"
        + _mbdrc_tokens_block("multiband_drc.2.2")
        + "\n"
        + f"\t'{REG_MBDRC_SWITCH}' {{\n"
        "\t\ttoken1301 1301\n"
        "\t\ttoken1300 1300\n"
        "\t}"
    )
    text = replace_once(text, old_tokens, new_tokens, "SectionVendorTokens")

    tuples_pat = (
        r"\t'eqfir\.2\.1:tuple0' \{.*?\n\t\}\n"
        r"\t'drc\.2\.1:tuple0' \{.*?\n\t\}\n"
        r"\t'Post Mixer Analog Playback DRC:tuple0' \{\n"
        r"\t\ttokens 'Post Mixer Analog Playback DRC switch'\n"
        r"\t\ttuples\.0_word \{\n"
        r"\t\t\ttoken1301 0\n"
        r"\t\t\ttoken1300 0\n"
        r"\t\t\}\n"
        r"\t\}"
    )
    new_tuples = (
        _mbdrc_tuples_block("multiband_drc.2.1")
        + "\n"
        + f"\t'{MUSIC_MBDRC_PREFIX}:tuple0' {{\n"
        f"\t\ttokens '{MUSIC_MBDRC_SWITCH}'\n"
        "\t\ttuples.0_word {\n"
        "\t\t\ttoken1301 0\n"
        "\t\t\ttoken1300 0\n"
        "\t\t}\n"
        "\t}\n"
        + _mbdrc_tuples_block("multiband_drc.2.2")
        + "\n"
        + f"\t'{REG_MBDRC_PREFIX}:tuple0' {{\n"
        f"\t\ttokens '{REG_MBDRC_SWITCH}'\n"
        "\t\ttuples.0_word {\n"
        "\t\t\ttoken1301 0\n"
        "\t\t\ttoken1300 0\n"
        "\t\t}\n"
        "\t}"
    )
    text, tup_n = re.subn(tuples_pat, new_tuples, text, count=2, flags=re.DOTALL)
    if tup_n != 1:
        raise ValueError(f"Expected 1 eqfir/drc SectionVendorTuples block, matched {tup_n}")

    text = replace_once(
        text,
        "\t\t\t'dai-copier.HDA.Analog.playback, , drc.2.1'",
        "\t\t\t'dai-copier.HDA.Analog.playback, , multiband_drc.2.2'",
        "SectionGraph DAI link",
    )
    old_graph2 = (
        "\t\t\t'gain.2.1, , mixout.2.1'\n"
        "\t\t\t'eqiir.2.1, , gain.2.1'\n"
        "\t\t\t'eqfir.2.1, , eqiir.2.1'\n"
        "\t\t\t'drc.2.1, , eqfir.2.1'"
    )
    new_graph2 = (
        "\t\t\t'gain.2.1, , mixout.2.1'\n"
        "\t\t\t'eqiir.2.1, , gain.2.1'\n"
        "\t\t\t'multiband_drc.2.1, , eqiir.2.1'\n"
        "\t\t\t'multiband_drc.2.2, , multiband_drc.2.1'"
    )
    text = replace_once(text, old_graph2, new_graph2, "SectionGraph pipeline.2")

    for pat in (r"eqfir\.2\.1", r"(?<![a-z0-9_])drc\.2\.1", r"Playback FIR", r"Playback DRC", r"0xffffdcd8"):
        if re.search(pat, text):
            raise ValueError(f"Stale token matching '{pat}' remained in patched conf")
    return text, orig_scale_count


def extract_tplg_structure(tplg_path: Path) -> tuple[list[tuple[int, int, int]], dict[str, int]]:
    """Parse binary ALSA topology headers to preserve (type, index, count) blocks and widget indexes."""
    data = tplg_path.read_bytes()
    pos = 0
    blocks: list[tuple[int, int, int]] = []
    widget_idx: dict[str, int] = {}
    while pos + 36 <= len(data):
        magic, _abi, _ver, typ, size, _vtype, psize, idx, count = struct.unpack_from("<IIIIIIIII", data, pos)
        if magic != TPLG_MAGIC:
            raise ValueError(f"Invalid topology header magic {hex(magic)} at offset {pos} in {tplg_path}")
        if size < 36 or pos + size + psize > len(data):
            raise ValueError(f"Corrupt topology header bounds at offset {pos} in {tplg_path}")
        blocks.append((typ, idx, count))
        if typ == TPLG_TYPE_DAPM_WIDGET:
            wpos = pos + size
            wend = wpos + psize
            for _ in range(count):
                wsize, _wid = struct.unpack_from("<II", data, wpos)
                wname = data[wpos + 8 : wpos + 52].split(b"\x00", 1)[0].decode("utf-8")
                num_kcontrols, priv_size = struct.unpack_from("<II", data, wpos + wsize - 8)
                widget_idx[wname] = idx
                wpos += wsize + priv_size
                for _ in range(num_kcontrols):
                    hdr_size = struct.unpack_from("<I", data, wpos)[0]
                    ctrl_size = struct.unpack_from("<I", data, wpos + hdr_size)[0]
                    ctrl_priv = struct.unpack_from("<I", data, wpos + ctrl_size - 4)[0]
                    wpos += ctrl_size + ctrl_priv
            if wpos != wend:
                raise AssertionError(f"Widget block end mismatch in pipeline index {idx}: {wpos} != {wend}")
        pos += size + psize
    if pos != len(data):
        raise AssertionError(f"Trailing bytes after topology blocks in {tplg_path}: {pos} != {len(data)}")
    return blocks, widget_idx


def inject_widget_indexes(conf_text: str, widget_idx: dict[str, int]) -> str:
    """Restore per-widget `index <pipeline_id>` attributes stripped by `alsatplg -d`."""
    m = re.search(r"^SectionWidget \{\n(.*?)\n\}", conf_text, flags=re.DOTALL | re.MULTILINE)
    if not m:
        raise ValueError("Missing SectionWidget block in decompiled topology conf")

    injected_count = 0
    seen_names: set[str] = set()

    def _add_idx(match: re.Match[str]) -> str:
        nonlocal injected_count
        wname = match.group(1)
        if wname not in widget_idx:
            raise ValueError(f"Widget '{wname}' missing from expected binary pipeline index map")
        seen_names.add(wname)
        injected_count += 1
        return f"\t'{wname}' {{\n\t\tindex {widget_idx[wname]}\n"

    new_body = re.sub(r"^\t'([^']+)' \{\n", _add_idx, m.group(1), flags=re.MULTILINE)
    if injected_count != len(widget_idx) or seen_names != set(widget_idx.keys()):
        raise ValueError(
            f"Widget index injection mismatch: injected={injected_count}, expected={len(widget_idx)}"
        )
    return conf_text[: m.start(1)] + new_body + conf_text[m.end(1) :]


def verify_compiled_tplg(
    tplg_path: Path,
    iir_blob: bytes,
    music_blob: bytes,
    reg_blob: bytes,
    orig_scale_count: int,
    expected_blocks: list[tuple[int, int, int]],
    expected_widget_idx: dict[str, int],
) -> tuple[dict[str, object], dict[str, object]]:
    out_blocks, out_widget_idx = extract_tplg_structure(tplg_path)
    if out_blocks != expected_blocks:
        raise AssertionError(f"Topology binary block mismatch:\n  expected={expected_blocks}\n  got={out_blocks}")
    if out_widget_idx != expected_widget_idx:
        raise AssertionError("Widget pipeline index mismatch after alsatplg recompile")

    with tempfile.TemporaryDirectory() as tmpdir:
        decompiled = Path(tmpdir) / "roundtrip.conf"
        subprocess.run(
            ["alsatplg", "-d", str(tplg_path), "-o", str(decompiled)],
            check=True,
            capture_output=True,
            text=True,
        )
        conf_text = decompiled.read_text(encoding="utf-8")

    rt_count = conf_text.count("\tmin 0xffffdcd8")
    if rt_count != orig_scale_count:
        raise AssertionError(f"Scale min count mismatch: expected {orig_scale_count}, got {rt_count}")
    for required in (
        "'multiband_drc.2.1'",
        "'multiband_drc.2.2'",
        f"'{MUSIC_MBDRC_SWITCH}'",
        f"'{MUSIC_MBDRC_BYTES}'",
        f"'{REG_MBDRC_SWITCH}'",
        f"'{REG_MBDRC_BYTES}'",
        "'dai-copier.HDA.Analog.playback, , multiband_drc.2.2'",
        "'multiband_drc.2.1, , eqiir.2.1'",
        "'multiband_drc.2.2, , multiband_drc.2.1'",
    ):
        if required not in conf_text:
            raise AssertionError(f"Missing expected topology element: {required}")

    parsed_iir = parse_ctrl_bytes_block(conf_text, "Post Mixer Analog Playback IIR Eq bytes")
    parsed_music = parse_ctrl_bytes_block(conf_text, MUSIC_MBDRC_BYTES)
    parsed_reg = parse_ctrl_bytes_block(conf_text, REG_MBDRC_BYTES)
    if parsed_iir != iir_blob or parsed_music != music_blob or parsed_reg != reg_blob:
        raise AssertionError("Blob round-trip mismatch after alsatplg compile/decompile")

    music_sum = decode_mbdrc_summary(parsed_music)
    reg_sum = decode_mbdrc_summary(parsed_reg)
    for label, summary in (("music", music_sum), ("regulator", reg_sum)):
        for b in summary["bands"]:  # type: ignore[attr-defined]
            if b["k_min_knee_or_1"] > SOF_EXP_MAX_ABS:
                raise AssertionError(f"{label} band exp arg {b['k_min_knee_or_1']} > {SOF_EXP_MAX_ABS}")
        lo_db, hi_db = eval_crossover_flatness(
            summary["xover_ints"], int(summary["num_bands"])  # type: ignore[arg-type]
        )
        if max(abs(lo_db), abs(hi_db)) >= 0.001:
            raise AssertionError(f"{label} LR4 crossover flatness error [{lo_db:+.5f}, {hi_db:+.5f}] dB")
    return music_sum, reg_sum


def main() -> int:
    parser = argparse.ArgumentParser(description="Patch SOF4 topology with XML speaker DSP calibration")
    parser.add_argument("-V", "--version", action="version", version=f"%(prog)s {VERSION}")
    parser.add_argument("--base-tplg", required=True, type=Path)
    parser.add_argument("--xml", required=True, type=Path)
    parser.add_argument("--out-tplg", required=True, type=Path)
    parser.add_argument("--endpoint", default="internal_speaker")
    parser.add_argument("--mode", default="normal")
    parser.add_argument("--profile", default="movie")
    parser.add_argument("--music-profile", default="music")
    parser.add_argument("--no-verify", action="store_true")
    args = parser.parse_args()

    cal = load_xml_calibration(
        args.xml,
        endpoint=args.endpoint,
        mode=args.mode,
        profile=args.profile,
        music_profile=args.music_profile,
    )
    iir_blob, preamp_db, iir_rmse = fit_ao_iir_payload(cal)
    music_blob = build_music_mbdrc_blob(cal, preamp_db)
    reg_blob = build_regulator_mbdrc_blob(cal, preamp_db)

    base_blocks, base_widget_idx = extract_tplg_structure(args.base_tplg)
    if "eqfir.2.1" not in base_widget_idx or "drc.2.1" not in base_widget_idx:
        raise ValueError("Expected 'eqfir.2.1' and 'drc.2.1' in base topology widgets")
    expected_widget_idx = dict(base_widget_idx)
    eqfir_idx = expected_widget_idx.pop("eqfir.2.1")
    drc_idx = expected_widget_idx.pop("drc.2.1")
    expected_widget_idx["multiband_drc.2.1"] = eqfir_idx
    expected_widget_idx["multiband_drc.2.2"] = drc_idx

    with tempfile.TemporaryDirectory() as tmpdir:
        base_conf = Path(tmpdir) / "base.conf"
        patched_conf = Path(tmpdir) / "patched.conf"
        subprocess.run(
            ["alsatplg", "-d", str(args.base_tplg), "-o", str(base_conf)],
            check=True,
            capture_output=True,
            text=True,
        )
        patched_text, orig_scale_count = patch_tplg_conf(
            base_conf.read_text(encoding="utf-8"), iir_blob, music_blob, reg_blob
        )
        patched_text = inject_widget_indexes(patched_text, expected_widget_idx)
        patched_conf.write_text(patched_text, encoding="utf-8")
        args.out_tplg.parent.mkdir(parents=True, exist_ok=True)
        subprocess.run(
            ["alsatplg", "-c", str(patched_conf), "-o", str(args.out_tplg)],
            check=True,
            capture_output=True,
            text=True,
        )

    if not args.no_verify:
        music_sum, reg_sum = verify_compiled_tplg(
            args.out_tplg,
            iir_blob,
            music_blob,
            reg_blob,
            orig_scale_count,
            base_blocks,
            expected_widget_idx,
        )
        print(
            f"speaker-tune-sof-tplg: {args.out_tplg} | IIR={len(iir_blob)}B (preamp={preamp_db:+.2f} dB, RMSE={iir_rmse:.4f} dB) | "
            f"Music={music_sum['total_bytes']}B ({music_sum['num_bands']} bands) | "
            f"Reg={reg_sum['total_bytes']}B ({reg_sum['num_bands']} bands)"
        )
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
