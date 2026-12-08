#!/usr/bin/env python3
"""Unified CLI control for speaker-tune (PipeWire filter-graph + SOF ALSA switches)."""

from __future__ import annotations

import argparse
import fcntl
import json
import os
from pathlib import Path
import re
import struct
import subprocess
import sys

VERSION = "0.2.0"
PROFILES = ("off", "movie", "dynamic", "music", "game", "voice")
OVERRIDE_MAP = {"auto": -1.0, "on": 1.0, "off": 0.0}

CTRL_IIR_BYTES = "Post Mixer Analog Playback IIR Eq bytes"
CTRL_REG_SWITCH = "Post Mixer Analog Reg MBDRC switch"
CTRL_MUSIC_SWITCH = "Post Mixer Analog Music MBDRC switch"

MAX_TLV_PAYLOAD_BYTES = 1024
ALSA_TLV_TYPE = 0x3
SNDRV_CTL_IOCTL_TLV_READ = (3 << 30) | (8 << 16) | (ord("U") << 8) | 0x1A
SNDRV_CTL_IOCTL_TLV_WRITE = (3 << 30) | (8 << 16) | (ord("U") << 8) | 0x1B

STOCK_BYPASS_IIR_PAYLOAD = bytes.fromhex(
    "534f4634000000005800000000a00103"
    "00000000000000000000000000000000"
    "58000000020000000100000000000000"
    "000000000000000000000000ffffffff"
    "ffffffff010000000100000000000000"
    "00000000000000000000000000000000"
    "0000000000000000000000009e731320"
    "00000000b27f0000"
)


def _normalize_endpoint_entry(raw: object) -> dict[str, object]:
    entry: dict[str, object] = {
        "node_target": "",
        "filter_name": "speaker_tune",
        "role": "internal_speaker",
        "hardware_offload": False,
        "alsa_card": "",
    }
    if isinstance(raw, dict):
        entry.update(raw)
    return entry


def resolve_alsa_controls(ep_cfg: dict[str, object]) -> tuple[str, str, str]:
    raw = ep_cfg.get("alsa_controls")
    ac = raw if isinstance(raw, dict) else {}
    return (
        str(ac.get("iir_bytes") or CTRL_IIR_BYTES),
        str(ac.get("reg_switch") or CTRL_REG_SWITCH),
        str(ac.get("music_switch") or CTRL_MUSIC_SWITCH),
    )


def load_ctl_config() -> tuple[str | None, dict[str, dict[str, object]]]:
    cfg_path = Path(os.environ.get("SPEAKER_TUNE_CTL_CONFIG", "/etc/speaker-tune/ctl.json"))
    if not cfg_path.is_file():
        return "default", {"default": _normalize_endpoint_entry(None)}

    loaded = json.loads(cfg_path.read_text(encoding="utf-8"))
    if not isinstance(loaded, dict):
        raise RuntimeError(f"Expected JSON object in {cfg_path}")

    if "endpoints" in loaded:
        raw_eps = loaded.get("endpoints")
        if not isinstance(raw_eps, dict):
            raise RuntimeError(f"Expected object for 'endpoints' in {cfg_path}")
        endpoints = {str(k): _normalize_endpoint_entry(v) for k, v in raw_eps.items()}
        default_ep = loaded.get("default_endpoint")
        if default_ep is not None:
            default_ep = str(default_ep)
        elif endpoints:
            default_ep = next(iter(endpoints))
        return default_ep, endpoints

    return "default", {"default": _normalize_endpoint_entry(loaded)}


def select_endpoint(
    default_ep: str | None,
    endpoints: dict[str, dict[str, object]],
    requested_ep: str | None,
    node_override: str | None,
) -> tuple[str, dict[str, object]]:
    if requested_ep is not None:
        if requested_ep not in endpoints:
            available = ", ".join(sorted(endpoints.keys())) if endpoints else "(none)"
            raise RuntimeError(f"Unknown endpoint '{requested_ep}'; configured endpoints: {available}")
        return requested_ep, dict(endpoints[requested_ep])

    if default_ep and default_ep in endpoints:
        return default_ep, dict(endpoints[default_ep])
    if endpoints:
        first_key = next(iter(endpoints))
        return first_key, dict(endpoints[first_key])
    if node_override is not None:
        return "cli", _normalize_endpoint_entry(None)
    raise RuntimeError("No endpoints configured; configure /etc/speaker-tune/ctl.json or pass --node")


def resolve_alsa_card(card_spec: object) -> int:
    text = str(card_spec).strip()
    if not text:
        raise RuntimeError("ALSA card not specified; set hardwareOffload.alsaCard or pass --card")
    if text.isdigit():
        return int(text)
    cards_path = Path("/proc/asound/cards")
    if cards_path.is_file():
        for line in cards_path.read_text(encoding="utf-8", errors="ignore").splitlines():
            m = re.match(r"^\s*(\d+)\s+\[([^\]]+)\]:(.*)$", line)
            if m:
                idx, cid = int(m.group(1)), m.group(2).strip()
                if cid == text or text in line:
                    return idx
    raise RuntimeError(f"Could not find ALSA card matching '{text}'")


def find_pipewire_node(node_target: str) -> tuple[int, dict[str, object]]:
    out = subprocess.check_output(["pw-dump"], text=True)
    objs = json.loads(out)
    pattern = re.compile(node_target[1:]) if node_target.startswith("~") else None
    for obj in objs:
        if obj.get("type") != "PipeWire:Interface:Node":
            continue
        info = obj.get("info", {})
        props = info.get("props", {})
        node_name = props.get("node.name")
        if not isinstance(node_name, str):
            continue
        matched = bool(pattern.fullmatch(node_name)) if pattern is not None else (node_name == node_target)
        if matched:
            return int(obj["id"]), info
    raise RuntimeError(f"PipeWire node '{node_target}' not found in pw-dump")


def extract_node_controls(info: dict[str, object]) -> dict[str, object]:
    controls: dict[str, object] = {}
    props_list = info.get("params", {}).get("Props", [])
    if not isinstance(props_list, list):
        return controls
    for entry in props_list:
        if not isinstance(entry, dict):
            continue
        params = entry.get("params")
        if isinstance(params, dict):
            controls.update(params)
        elif isinstance(params, list):
            for i in range(0, len(params) - 1, 2):
                controls[str(params[i])] = params[i + 1]
    return controls


def pw_set_param(node_id: int, key: str, value: float | bool) -> None:
    if isinstance(value, bool):
        val_str = "true" if value else "false"
    else:
        val_str = f"{value:.6f}"
    pod_arg = f'{{ params = [ "{key}" {val_str} ] }}'
    subprocess.run(["pw-cli", "s", str(node_id), "Props", pod_arg], check=True, stdout=subprocess.DEVNULL)


def list_card_numids(card: int) -> dict[str, int]:
    out = subprocess.check_output(["amixer", "-c", str(card), "controls"], text=True)
    numids: dict[str, int] = {}
    for line in out.splitlines():
        m = re.match(r"^numid=(\d+),.*,name='([^']+)'", line)
        if m:
            numids[m.group(2)] = int(m.group(1))
    return numids


def read_switch(card: int, name: str) -> bool | None:
    try:
        out = subprocess.check_output(
            ["amixer", "-c", str(card), "cget", f"name='{name}'"],
            text=True,
            stderr=subprocess.DEVNULL,
        )
    except subprocess.CalledProcessError:
        return None
    m = re.search(r":\s*values=(on|off|1|0)", out)
    return (m.group(1) in ("on", "1")) if m else None


def write_switch(card: int, name: str, enabled: bool) -> None:
    subprocess.run(
        ["amixer", "-c", str(card), "-q", "cset", f"name='{name}'", "on" if enabled else "off"],
        check=True,
    )


def read_tlv_payload(card: int, numid: int) -> bytes:
    dev = f"/dev/snd/controlC{card}"
    buf = bytearray(8 + MAX_TLV_PAYLOAD_BYTES)
    struct.pack_into("<II", buf, 0, numid, MAX_TLV_PAYLOAD_BYTES)
    with open(dev, "rb") as fh:
        fcntl.ioctl(fh, SNDRV_CTL_IOCTL_TLV_READ, buf)
    tlv_type, tlv_len = struct.unpack_from("<II", buf, 8)
    if tlv_type != ALSA_TLV_TYPE or tlv_len > MAX_TLV_PAYLOAD_BYTES:
        raise RuntimeError(f"Unexpected ALSA TLV header type={hex(tlv_type)} len={tlv_len}")
    return bytes(buf[16 : 16 + tlv_len])


def write_tlv_payload(card: int, numid: int, payload: bytes) -> None:
    dev = f"/dev/snd/controlC{card}"
    hdr = struct.pack("<IIII", numid, 8 + len(payload), ALSA_TLV_TYPE, len(payload))
    buf = bytearray(hdr + payload)
    with open(dev, "r+b", buffering=0) as fh:
        fcntl.ioctl(fh, SNDRV_CTL_IOCTL_TLV_WRITE, buf)


def state_cache_path(card: int) -> Path:
    state_dir = Path(os.environ.get("XDG_STATE_HOME", str(Path.home() / ".local/state"))) / "speaker-tune"
    state_dir.mkdir(parents=True, exist_ok=True)
    return state_dir / f"active-eqiir-card{card}.bin"


def profile_cache_path(endpoint_key: str) -> Path:
    state_dir = Path(os.environ.get("XDG_STATE_HOME", str(Path.home() / ".local/state"))) / "speaker-tune"
    state_dir.mkdir(parents=True, exist_ok=True)
    safe_key = re.sub(r"[^A-Za-z0-9_.-]+", "_", endpoint_key).strip("_") or "default"
    return state_dir / f"saved-profile-{safe_key}.txt"


def sync_hardware_offload(
    card: int,
    profile_idx: int,
    alsa_controls: tuple[str, str, str] = (CTRL_IIR_BYTES, CTRL_REG_SWITCH, CTRL_MUSIC_SWITCH),
) -> list[str]:
    iir_ctrl, reg_ctrl, music_ctrl = alsa_controls
    numids = list_card_numids(card)
    notes: list[str] = []
    enable = profile_idx != 0

    iir_numid = numids.get(iir_ctrl)
    if iir_numid is not None:
        cache_file = state_cache_path(card)
        cur_iir = read_tlv_payload(card, iir_numid)
        if cur_iir != STOCK_BYPASS_IIR_PAYLOAD:
            cache_file.write_bytes(cur_iir)
        if enable:
            if cur_iir == STOCK_BYPASS_IIR_PAYLOAD and cache_file.is_file():
                write_tlv_payload(card, iir_numid, cache_file.read_bytes())
                notes.append("IIR=active(restored)")
            elif cur_iir != STOCK_BYPASS_IIR_PAYLOAD:
                notes.append(f"IIR=active({len(cur_iir)}B)")
        else:
            if cur_iir != STOCK_BYPASS_IIR_PAYLOAD:
                write_tlv_payload(card, iir_numid, STOCK_BYPASS_IIR_PAYLOAD)
            notes.append("IIR=bypass(120B)")

    if reg_ctrl in numids:
        write_switch(card, reg_ctrl, enable)
        notes.append(f"Reg={'on' if enable else 'off'}")
    if music_ctrl in numids:
        write_switch(card, music_ctrl, False)
        notes.append("Music=off")
    return notes


def parse_profile_arg(raw: str) -> int:
    low = raw.strip().lower()
    if low in PROFILES:
        return PROFILES.index(low)
    if low.isdigit() and 0 <= int(low) < len(PROFILES):
        return int(low)
    raise ValueError(f"Unknown profile '{raw}'; expected one of {PROFILES} or 0..5")


def main() -> int:
    default_ep, endpoints = load_ctl_config()

    parser = argparse.ArgumentParser(description="Control speaker-tune PipeWire filter-graph and SOF DSP switches")
    parser.add_argument("-V", "--version", action="version", version=f"%(prog)s {VERSION}")
    parser.add_argument("-e", "--endpoint", default=None, help="Configured endpoint name from ctl.json")
    parser.add_argument("--node", default=None, help="Override PipeWire target node.name (supports leading '~' regex)")
    parser.add_argument("--filter-name", default=None, help="Override LADSPA filter node name")
    parser.add_argument("--card", default=None, help="Override ALSA card ID or index")
    parser.add_argument(
        "--hardware-offload",
        action=argparse.BooleanOptionalAction,
        default=None,
        help="Override SOF DSP hardware offload sync behavior",
    )

    sub = parser.add_subparsers(dest="cmd", required=True)
    sub.add_parser("endpoints", help="List configured endpoints from ctl.json")
    sub.add_parser("status", help="Show PipeWire node and ALSA switch status")
    sub.add_parser("on", help="Enable speaker-tune (alias for 'profile movie')")
    sub.add_parser("off", help="Disable speaker-tune cleanly (alias for 'profile off')")
    p_prof = sub.add_parser("profile", help="Set tuning profile (off/movie/dynamic/music/game/voice)")
    p_prof.add_argument("value")
    p_byp = sub.add_parser("bypass", help="Toggle PipeWire filter-graph bypass (on/off)")
    p_byp.add_argument("value", choices=("on", "off"))
    for feature in ("leveler", "virtualizer", "regulator", "loudness"):
        p_feat = sub.add_parser(feature, help=f"Override {feature} (auto/on/off)")
        p_feat.add_argument("value", choices=("auto", "on", "off"))

    args = parser.parse_args()

    try:
        if args.cmd == "endpoints":
            if not endpoints:
                print("(no endpoints configured)")
                return 0
            eff_default = default_ep if (default_ep and default_ep in endpoints) else next(iter(endpoints))
            for name, ep in endpoints.items():
                marker = "*" if name == eff_default else " "
                hw_str = f"on (card={ep['alsa_card']})" if ep["hardware_offload"] else "off"
                print(
                    f"{marker} {name}: node={ep['node_target']!r} role={ep['role']} "
                    f"filter={ep['filter_name']} hw={hw_str}"
                )
            return 0

        ep_key, ep_cfg = select_endpoint(default_ep, endpoints, args.endpoint, args.node)
        node_target = str(args.node if args.node is not None else ep_cfg["node_target"])
        filter_name = str(args.filter_name if args.filter_name is not None else ep_cfg["filter_name"])
        alsa_card = str(args.card if args.card is not None else ep_cfg["alsa_card"])
        alsa_controls = resolve_alsa_controls(ep_cfg)
        iir_ctrl, reg_ctrl, music_ctrl = alsa_controls
        hardware_offload = bool(
            args.hardware_offload if args.hardware_offload is not None else ep_cfg["hardware_offload"]
        )

        if not node_target:
            raise RuntimeError(
                "No target PipeWire node configured; pass --node <node.name> or configure /etc/speaker-tune/ctl.json"
            )

        node_id, info = find_pipewire_node(node_target)
        if args.cmd == "status":
            controls = extract_node_controls(info)
            disabled = controls.get("audioconvert.filter-graph.disable")
            prof_raw = controls.get(f"{filter_name}:Profile")
            prof_str = str(prof_raw)
            if isinstance(prof_raw, (int, float)):
                idx = int(round(prof_raw))
                if 0 <= idx < len(PROFILES):
                    prof_str = f"{PROFILES[idx]} ({idx})"
            sys_vol_raw = controls.get(f"{filter_name}:System Volume dB")
            if isinstance(sys_vol_raw, (int, float)):
                sys_vol_str = "unlinked" if float(sys_vol_raw) > 0.5 else f"{float(sys_vol_raw):.1f}dB"
            else:
                sys_vol_str = str(sys_vol_raw)
            print(f"PipeWire node: {node_target} (id={node_id}, filter-graph.disable={disabled})")
            print(
                "PipeWire controls: "
                f"Profile={prof_str}, "
                f"Leveler={controls.get(f'{filter_name}:Leveler Enable')}, "
                f"Virtualizer={controls.get(f'{filter_name}:Virtualizer Enable')}, "
                f"Regulator={controls.get(f'{filter_name}:Regulator Enable')}, "
                f"Loudness={controls.get(f'{filter_name}:Loudness Comp Enable')}, "
                f"SysVol={sys_vol_str}, "
                f"HardwareOffload={controls.get(f'{filter_name}:Hardware Offload')}"
            )
            if hardware_offload:
                card = resolve_alsa_card(alsa_card)
                reg_sw = read_switch(card, reg_ctrl)
                mus_sw = read_switch(card, music_ctrl)
                numids = list_card_numids(card)
                iir_len = None
                if iir_ctrl in numids:
                    try:
                        iir_bytes = read_tlv_payload(card, numids[iir_ctrl])
                        iir_len = f"{len(iir_bytes)}B ({'bypass' if iir_bytes == STOCK_BYPASS_IIR_PAYLOAD else 'active'})"
                    except OSError as exc:
                        iir_len = f"unreadable ({exc})"
                print(f"ALSA card {card}: Reg={reg_sw}, Music={mus_sw}, IIR={iir_len}")
            return 0

        if args.cmd in ("on", "off", "profile"):
            p_idx = 1 if args.cmd == "on" else (0 if args.cmd == "off" else parse_profile_arg(args.value))
            pw_set_param(node_id, f"{filter_name}:Profile", float(p_idx))
            hw_notes: list[str] = []
            if hardware_offload:
                card = resolve_alsa_card(alsa_card)
                hw_notes = sync_hardware_offload(card, p_idx, alsa_controls)
            suffix = f" [HW: {', '.join(hw_notes)}]" if hw_notes else ""
            print(f"speaker-tune profile -> {PROFILES[p_idx]} ({p_idx}) on node {node_id}{suffix}")
            return 0

        if args.cmd == "bypass":
            bypass_on = args.value == "on"
            controls = extract_node_controls(info)
            prof_file = profile_cache_path(ep_key)
            hw_notes = []
            if bypass_on:
                cur = controls.get(f"{filter_name}:Profile")
                if isinstance(cur, (int, float)):
                    iv = int(round(cur))
                    if 1 <= iv < len(PROFILES):
                        prof_file.write_text(str(iv), encoding="utf-8")
                pw_set_param(node_id, f"{filter_name}:Profile", 0.0)
                target_hw_prof = 0
            else:
                restore_prof = 1
                if prof_file.is_file():
                    saved = prof_file.read_text(encoding="utf-8").strip()
                    if saved.isdigit() and 1 <= int(saved) < len(PROFILES):
                        restore_prof = int(saved)
                else:
                    cur = controls.get(f"{filter_name}:Profile")
                    if isinstance(cur, (int, float)):
                        iv = int(round(cur))
                        if 1 <= iv < len(PROFILES):
                            restore_prof = iv
                pw_set_param(node_id, f"{filter_name}:Profile", float(restore_prof))
                target_hw_prof = restore_prof
            if hardware_offload:
                card = resolve_alsa_card(alsa_card)
                hw_notes = sync_hardware_offload(card, target_hw_prof, alsa_controls)
            suffix = f" [HW: {', '.join(hw_notes)}]" if hw_notes else ""
            print(f"speaker-tune bypass -> {args.value} on node {node_id}{suffix}")
            return 0

        port_map = {
            "leveler": f"{filter_name}:Leveler Enable",
            "virtualizer": f"{filter_name}:Virtualizer Enable",
            "regulator": f"{filter_name}:Regulator Enable",
            "loudness": f"{filter_name}:Loudness Comp Enable",
        }
        val = OVERRIDE_MAP[args.value]
        pw_set_param(node_id, port_map[args.cmd], val)
        print(f"{port_map[args.cmd]} -> {args.value} ({val:+.0f}) on node {node_id}")
        return 0
    except Exception as exc:  # noqa: BLE001
        print(f"speaker-tune-ctl error: {exc}", file=sys.stderr)
        return 1


if __name__ == "__main__":
    raise SystemExit(main())
