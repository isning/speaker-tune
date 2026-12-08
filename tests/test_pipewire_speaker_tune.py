#!/usr/bin/env python3
"""Integration test for speaker_tune LADSPA + PipeWire filter-graph + speaker-tune-ctl."""

from __future__ import annotations

import json
import math
import os
from pathlib import Path
import shutil
import struct
import subprocess
import sys
import tempfile
import threading
import time


def rms_dbfs(raw_bytes: bytes, skip_samples: int = 12000) -> float:
    n_floats = len(raw_bytes) // 4
    if n_floats <= skip_samples * 2 + 256:
        raise AssertionError(f"Captured audio too short: {n_floats} floats")
    samples = struct.unpack(f"<{n_floats}f", raw_bytes[: n_floats * 4])
    tail = samples[skip_samples * 2 :]
    mean_sq = sum(x * x for x in tail) / len(tail)
    return 10.0 * math.log10(max(mean_sq, 1e-18))


def main() -> int:
    if len(sys.argv) not in (5, 6):
        print(
            f"Usage: {sys.argv[0]} <speaker_tune_pkg> <pipewire_cfg_pkg> <xml_path> <wireplumber_pkg> [wp_cfg_pkg]",
            file=sys.stderr,
        )
        return 2

    pkg_dir, pw_cfg_pkg, xml_path, wireplumber = (Path(p) for p in sys.argv[1:5])
    wp_cfg_pkg = Path(sys.argv[5]) if len(sys.argv) == 6 else None

    with tempfile.TemporaryDirectory(prefix="speaker-tune-pw-check-") as directory:
        root = Path(directory)
        pw_cfg_dir = root / "pw-config"
        (pw_cfg_dir / "pipewire.conf.d").mkdir(parents=True)
        shutil.copy2(
            pw_cfg_pkg / "share/pipewire/pipewire.conf.d/60-speaker-tune.conf",
            pw_cfg_dir / "pipewire.conf.d/60-speaker-tune.conf",
        )

        wp_base_dir = wireplumber / "share/wireplumber"
        wp_merged_dir = wp_base_dir
        if wp_cfg_pkg is not None:
            wp_merged_dir = root / "wp-config"
            wp_merged_dir.mkdir(parents=True)
            for item in wp_base_dir.iterdir():
                if item.name in ("wireplumber.conf.d", "scripts"):
                    sub = wp_merged_dir / item.name
                    sub.mkdir(parents=True, exist_ok=True)
                    for child in item.iterdir():
                        (sub / child.name).symlink_to(child)
                else:
                    (wp_merged_dir / item.name).symlink_to(item)
            for rel_dir in ("wireplumber.conf.d", "scripts"):
                src_sub = wp_cfg_pkg / "share/wireplumber" / rel_dir
                dst_sub = wp_merged_dir / rel_dir
                dst_sub.mkdir(parents=True, exist_ok=True)
                if src_sub.is_dir():
                    for child in src_sub.iterdir():
                        dst_child = dst_sub / child.name
                        if dst_child.exists() or dst_child.is_symlink():
                            dst_child.unlink()
                        dst_child.symlink_to(child)

        fifo = root / "spk.fifo"
        os.mkfifo(fifo)
        chunks: list[bytes] = []
        lock = threading.Lock()
        stop_evt = threading.Event()

        def fifo_reader() -> None:
            fd = os.open(fifo, os.O_RDONLY | os.O_NONBLOCK)
            try:
                while not stop_evt.is_set():
                    try:
                        data = os.read(fd, 65536)
                        if data:
                            with lock:
                                chunks.append(data)
                        else:
                            time.sleep(0.01)
                    except BlockingIOError:
                        time.sleep(0.01)
            finally:
                os.close(fd)

        def capture_fifo_rms_db(settle_s: float = 0.25, capture_s: float = 0.65) -> float:
            time.sleep(settle_s)
            with lock:
                chunks.clear()
            time.sleep(capture_s)
            with lock:
                raw = b"".join(chunks)
            return rms_dbfs(raw)

        reader_thread = threading.Thread(target=fifo_reader, daemon=True)
        reader_thread.start()

        (pw_cfg_dir / "pipewire.conf").write_text(
            f"""
context.properties = {{ core.daemon = true core.name = pipewire-0 }}
context.spa-libs = {{
    support.* = support/libspa-support
    audio.convert.* = audioconvert/libspa-audioconvert
}}
context.modules = [
    {{ name = libpipewire-module-protocol-native }}
    {{ name = libpipewire-module-metadata }}
    {{ name = libpipewire-module-spa-node-factory }}
    {{ name = libpipewire-module-client-node }}
    {{ name = libpipewire-module-adapter }}
    {{ name = libpipewire-module-link-factory }}
    {{ name = libpipewire-module-access args = {{ access.legacy = true }} }}
    {{ name = libpipewire-module-pipe-tunnel args = {{
        tunnel.mode = sink
        pipe.filename = "{fifo}"
        node.name = test.speaker
        audio.format = F32LE
        audio.rate = 48000
        audio.channels = 2
        audio.position = [ FL FR ]
        stream.props = {{ media.class = Audio/Sink }}
    }} }}
]
context.objects = [
    {{ factory = spa-node-factory args = {{
        factory.name = support.node.driver node.name = Test-Driver
        node.group = pipewire.dummy priority.driver = 20000
    }} }}
]
""",
            encoding="utf-8",
        )

        ctl_cfg = root / "ctl.json"
        ctl_cfg.write_text(
            json.dumps(
                {
                    "default_endpoint": "speaker",
                    "endpoints": {
                        "speaker": {
                            "node_target": "test.speaker",
                            "filter_name": "speaker_tune",
                            "role": "internal_speaker",
                            "hardware_offload": False,
                            "alsa_card": "0",
                        },
                        "speaker_regex": {
                            "node_target": r"~test\.spea.*",
                            "filter_name": "speaker_tune",
                            "role": "internal_speaker",
                            "hardware_offload": False,
                            "alsa_card": "0",
                        },
                    },
                }
            ),
            encoding="utf-8",
        )

        env = os.environ | {
            "XDG_RUNTIME_DIR": directory,
            "PIPEWIRE_RUNTIME_DIR": directory,
            "XDG_CONFIG_HOME": directory,
            "XDG_CONFIG_DIRS": directory,
            "XDG_STATE_HOME": directory,
            "XDG_DATA_HOME": directory,
            "PIPEWIRE_REMOTE": "pipewire-0",
            "WIREPLUMBER_CONFIG_DIR": str(wp_merged_dir),
            "WIREPLUMBER_DATA_DIR": str(wp_merged_dir),
            "LADSPA_PATH": f"{pkg_dir}/lib/ladspa",
            "SPEAKER_TUNE_XML": str(xml_path),
            "SPEAKER_TUNE_CTL_CONFIG": str(ctl_cfg),
        }
        server_env = env | {"PIPEWIRE_CONFIG_DIR": str(pw_cfg_dir)}

        processes: list[subprocess.Popen[str]] = []
        logs: list = []

        def start(args: list[str], proc_env: dict[str, str] | None = None) -> subprocess.Popen[str]:
            log = (root / f"proc-{len(logs)}.log").open("w+", encoding="utf-8")
            logs.append(log)
            proc = subprocess.Popen(args, env=proc_env or env, stdout=log, stderr=log, text=True)
            processes.append(proc)
            return proc

        def cmd(*args: str) -> str:
            return subprocess.check_output(args, env=env, text=True, timeout=15)

        def wait_for(fn):
            deadline = time.monotonic() + 15.0
            while time.monotonic() < deadline:
                res = fn()
                if res:
                    return res
                for p in processes:
                    if p.poll() is not None:
                        raise AssertionError(
                            f"Background audio daemon exited early: {p.args} ({p.returncode})"
                        )
                time.sleep(0.05)
            raise AssertionError("Timed out waiting for PipeWire graph state")

        def all_nodes() -> list[dict]:
            return [
                obj
                for obj in json.loads(cmd("pw-dump"))
                if obj.get("type") == "PipeWire:Interface:Node"
            ]

        def nodes_by_name() -> dict[str, dict]:
            return {
                obj["info"]["props"].get("node.name"): obj
                for obj in all_nodes()
                if obj["info"]["props"].get("node.name")
            }

        def node_controls(node_obj: dict) -> dict[str, object]:
            controls: dict[str, object] = {}
            for entry in node_obj.get("info", {}).get("params", {}).get("Props", []):
                params = entry.get("params")
                if isinstance(params, dict):
                    controls.update(params)
                elif isinstance(params, list):
                    for i in range(0, len(params) - 1, 2):
                        controls[str(params[i])] = params[i + 1]
            return controls

        try:
            start(["pipewire"], proc_env=server_env)
            wait_for(lambda: (root / "pipewire-0").exists())
            start([f"{wireplumber}/bin/wireplumber", "-p", "policy"])

            spk = wait_for(lambda: nodes_by_name().get("test.speaker"))
            spk_id = int(spk["id"])
            sinks = [n for n in all_nodes() if n["info"]["props"].get("media.class") == "Audio/Sink"]
            assert len(sinks) == 1, (
                f"Expected single Audio/Sink node, got {[s['info']['props'].get('node.name') for s in sinks]}"
            )

            # Generate 20s of -20 dBFS 1 kHz stereo sine and play so audioconvert negotiates 48 kHz.
            fs = 48000
            amp = 10.0 ** (-20.0 / 20.0) * math.sqrt(2.0)
            frame_period = [
                struct.pack(
                    "<ff",
                    amp * math.sin(2.0 * math.pi * 1000.0 * i / fs),
                    amp * math.sin(2.0 * math.pi * 1000.0 * i / fs),
                )
                for i in range(48)
            ]
            tone_raw = root / "tone.raw"
            tone_raw.write_bytes(b"".join(frame_period) * 20000)

            start(
                [
                    "pw-cat",
                    "--playback",
                    "--raw",
                    "--format",
                    "f32",
                    "--rate",
                    "48000",
                    "--channels",
                    "2",
                    "--target",
                    "test.speaker",
                    str(tone_raw),
                ]
            )
            wait_for(lambda: nodes_by_name()["test.speaker"]["info"]["state"] == "running")
            if wp_cfg_pkg is not None:
                wait_for(
                    lambda: abs(
                        float(
                            node_controls(nodes_by_name()["test.speaker"]).get(
                                "speaker_tune:System Volume dB", 1.0
                            )
                        )
                        - 0.0
                    )
                    < 0.5
                )

            ctl = str(pkg_dir / "bin/speaker-tune-ctl")

            eps_out = cmd(ctl, "endpoints")
            assert "* speaker:" in eps_out, eps_out
            assert "  speaker_regex:" in eps_out, eps_out

            # Movie profile (Profile=1) vs Off (Profile=0)
            out_on = cmd(ctl, "on")
            assert "movie (1)" in out_on, out_on
            wait_for(
                lambda: abs(
                    float(node_controls(nodes_by_name()["test.speaker"]).get("speaker_tune:Profile", -99.0)) - 1.0
                )
                < 1e-4
            )
            lvl_movie = capture_fifo_rms_db()
            assert lvl_movie > -16.0, f"Expected Movie boosted level > -16.0 dBFS, got {lvl_movie:.2f}"

            out_off = cmd(ctl, "off")
            assert "off (0)" in out_off, out_off
            wait_for(
                lambda: abs(
                    float(node_controls(nodes_by_name()["test.speaker"]).get("speaker_tune:Profile", -99.0)) - 0.0
                )
                < 1e-4
            )
            lvl_off = capture_fifo_rms_db()
            assert abs(lvl_off - (-20.0)) < 0.8, f"Expected Off bypass near -20 dBFS, got {lvl_off:.2f}"
            assert lvl_movie > lvl_off + 2.5, (
                f"Expected Movie RMS ({lvl_movie:.2f}) > Off ({lvl_off:.2f}) + 2.5 dB"
            )

            # Pre-volume filter-graph check: channelVolumes=[0.1, 0.1] drops output ~20 dB
            cmd(ctl, "on")
            wait_for(
                lambda: abs(
                    float(node_controls(nodes_by_name()["test.speaker"]).get("speaker_tune:Profile", -99.0)) - 1.0
                )
                < 1e-4
            )
            cmd("pw-cli", "s", str(spk_id), "Props", "{ channelVolumes = [ 0.1 0.1 ] }")
            if wp_cfg_pkg is not None:
                wait_for(
                    lambda: abs(
                        float(
                            node_controls(nodes_by_name()["test.speaker"]).get(
                                "speaker_tune:System Volume dB", 1.0
                            )
                        )
                        - (-20.0)
                    )
                    < 0.5
                )
            lvl_vol01 = capture_fifo_rms_db()
            assert lvl_vol01 < lvl_movie - 16.0, (
                f"Pre-volume check failed: full={lvl_movie:.2f}, vol0.1={lvl_vol01:.2f}"
            )
            cmd("pw-cli", "s", str(spk_id), "Props", "{ channelVolumes = [ 1.0 1.0 ] }")
            if wp_cfg_pkg is not None:
                wait_for(
                    lambda: abs(
                        float(
                            node_controls(nodes_by_name()["test.speaker"]).get(
                                "speaker_tune:System Volume dB", 1.0
                            )
                        )
                        - 0.0
                    )
                    < 0.5
                )

            # Profile preservation across live speaker-tune-ctl bypass on/off
            cmd(ctl, "profile", "music")
            wait_for(
                lambda: abs(
                    float(node_controls(nodes_by_name()["test.speaker"]).get("speaker_tune:Profile", -99.0)) - 3.0
                )
                < 1e-4
            )
            cmd(ctl, "bypass", "on")
            wait_for(
                lambda: abs(
                    float(node_controls(nodes_by_name()["test.speaker"]).get("speaker_tune:Profile", -99.0)) - 0.0
                )
                < 1e-4
            )
            lvl_bypass = capture_fifo_rms_db()
            assert abs(lvl_bypass - (-20.0)) < 0.8, (
                f"Expected bypass near -20 dBFS, got {lvl_bypass:.2f}"
            )

            cmd(ctl, "bypass", "off")
            wait_for(
                lambda: abs(
                    float(node_controls(nodes_by_name()["test.speaker"]).get("speaker_tune:Profile", -99.0)) - 3.0
                )
                < 1e-4
            )
            lvl_restored = capture_fifo_rms_db()
            assert lvl_restored > lvl_bypass + 2.5, (
                f"Expected bypass off restore ({lvl_restored:.2f} vs {lvl_bypass:.2f})"
            )

            # Feature override commands, status, and regex endpoint selection
            cmd(ctl, "leveler", "off")
            wait_for(
                lambda: abs(
                    float(node_controls(nodes_by_name()["test.speaker"]).get("speaker_tune:Leveler Enable", -99.0))
                    - 0.0
                )
                < 1e-4
            )
            cmd(ctl, "virtualizer", "off")
            wait_for(
                lambda: abs(
                    float(
                        node_controls(nodes_by_name()["test.speaker"]).get("speaker_tune:Virtualizer Enable", -99.0)
                    )
                    - 0.0
                )
                < 1e-4
            )
            cmd(ctl, "regulator", "on")
            wait_for(
                lambda: abs(
                    float(
                        node_controls(nodes_by_name()["test.speaker"]).get("speaker_tune:Regulator Enable", -99.0)
                    )
                    - 1.0
                )
                < 1e-4
            )
            cmd(ctl, "loudness", "off")
            wait_for(
                lambda: abs(
                    float(
                        node_controls(nodes_by_name()["test.speaker"]).get("speaker_tune:Loudness Comp Enable", -99.0)
                    )
                    - 0.0
                )
                < 1e-4
            )
            st_out = cmd(ctl, "status")
            assert "Profile=music (3)" in st_out, st_out
            assert ("Leveler=0," in st_out or "Leveler=0.0," in st_out), st_out
            assert ("Virtualizer=0," in st_out or "Virtualizer=0.0," in st_out), st_out
            assert ("Regulator=1," in st_out or "Regulator=1.0," in st_out), st_out
            assert ("Loudness=0," in st_out or "Loudness=0.0," in st_out), st_out
            assert "SysVol=" in st_out, st_out
            cmd(ctl, "loudness", "auto")
            wait_for(
                lambda: abs(
                    float(
                        node_controls(nodes_by_name()["test.speaker"]).get("speaker_tune:Loudness Comp Enable", -99.0)
                    )
                    - (-1.0)
                )
                < 1e-4
            )

            st_regex_out = cmd(ctl, "-e", "speaker_regex", "status")
            assert "Profile=music (3)" in st_regex_out, st_regex_out

            print(
                f"Private PipeWire speaker-tune passed: movie={lvl_movie:.2f}dBFS off={lvl_off:.2f}dBFS "
                f"vol0.1={lvl_vol01:.2f}dBFS bypass={lvl_bypass:.2f}dBFS restored={lvl_restored:.2f}dBFS"
            )
            return 0
        except BaseException:
            for log in logs:
                log.flush()
                log.seek(0)
                print(log.read(), file=sys.stderr)
            raise
        finally:
            stop_evt.set()
            for proc in reversed(processes):
                proc.terminate()
            for proc in reversed(processes):
                try:
                    proc.wait(timeout=10)
                except subprocess.TimeoutExpired:
                    proc.kill()
            reader_thread.join(timeout=2)
            for log in logs:
                log.close()


if __name__ == "__main__":
    raise SystemExit(main())
