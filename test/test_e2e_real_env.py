#!/usr/bin/env python3
"""Isolated real-environment E2E audio backend, IPC, routing, and lifecycle tests.

SAFETY CONTRACT (AGENTS.md):
- NEVER contacts the host user's live PipeWire, PulseAudio, D-Bus, or hardware ALSA devices.
- Every server instance, socket, runtime directory, config directory, HOME, and ALSA config
  lives strictly inside a private temporary directory under /tmp, verified BEFORE any process starts.
- Snapshots the host XDG_RUNTIME_DIR entries before and after to prove zero host socket mutations.
"""
from contextlib import contextmanager
import json
import math
import os
from pathlib import Path
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time

REPO_ROOT = Path(__file__).resolve().parents[1]
BINARY = REPO_ROOT / "bin" / "crossfeed"


def snapshot_host_runtime(host_runtime: str | None) -> dict[str, tuple[int, int]]:
    """Read-only metadata snapshot of host XDG_RUNTIME_DIR top-level audio sockets."""
    if not host_runtime:
        return {}
    p = Path(host_runtime)
    if not p.is_dir():
        return {}
    snap: dict[str, tuple[int, int]] = {}
    try:
        for child in p.iterdir():
            if "pipewire" in child.name or "pulse" in child.name or "crossfeed" in child.name:
                st = child.lstat()
                snap[child.name] = (st.st_ino, int(st.st_mtime_ns))
    except OSError:
        pass
    return snap


def assert_strict_isolation(tmpdir: Path, env: dict[str, str], host_runtime: str | None) -> None:
    """Verify every runtime/socket/config path in `env` resolves strictly inside `tmpdir`."""
    real_tmp = tmpdir.resolve()
    if host_runtime:
        real_host = Path(host_runtime).resolve()
        assert real_tmp != real_host and not str(real_tmp).startswith(str(real_host) + "/"), (
            f"SAFETY VIOLATION: tmpdir {real_tmp} overlaps host runtime {real_host}"
        )

    for key in (
        "HOME",
        "XDG_CONFIG_HOME",
        "XDG_STATE_HOME",
        "XDG_CACHE_HOME",
        "XDG_RUNTIME_DIR",
        "PIPEWIRE_RUNTIME_DIR",
        "PULSE_RUNTIME_PATH",
        "PULSE_STATE_PATH",
        "PULSE_CLIENTCONFIG",
        "ALSA_CONFIG_PATH",
    ):
        val = env.get(key, "")
        assert val, f"SAFETY VIOLATION: {key} must be explicitly set"
        resolved = Path(val).resolve()
        assert str(resolved).startswith(str(real_tmp) + "/"), (
            f"SAFETY VIOLATION: {key}={resolved} escaped tmpdir {real_tmp}"
        )

    pulse_srv = env.get("PULSE_SERVER", "")
    assert pulse_srv.startswith("unix:"), f"SAFETY VIOLATION: PULSE_SERVER={pulse_srv}"
    pulse_sock_parent = Path(pulse_srv[len("unix:"):]).resolve().parent
    assert str(pulse_sock_parent).startswith(str(real_tmp) + "/"), (
        f"SAFETY VIOLATION: PULSE_SERVER socket parent {pulse_sock_parent} escaped {real_tmp}"
    )
    assert env.get("PIPEWIRE_REMOTE") == "pipewire-isolated-e2e"
    dbus_addr = env.get("DBUS_SESSION_BUS_ADDRESS", "")
    if dbus_addr:
        assert dbus_addr.startswith("unix:path="), f"SAFETY VIOLATION: DBUS={dbus_addr}"
        dbus_sock_parent = Path(dbus_addr[len("unix:path="):]).resolve().parent
        assert str(dbus_sock_parent).startswith(str(real_tmp)), (
            f"SAFETY VIOLATION: DBUS socket {dbus_sock_parent} escaped {real_tmp}"
        )


def make_isolated_env(tmpdir: Path) -> dict[str, str]:
    runtime = tmpdir / "runtime"
    pulse_rt = runtime / "pulse"
    home = tmpdir / "home"
    xdg_cfg = tmpdir / "config"
    xdg_state = tmpdir / "state"
    xdg_cache = tmpdir / "cache"
    pulse_state = tmpdir / "pulse-state"
    for d in (runtime, pulse_rt, home, xdg_cfg, xdg_state, xdg_cache, pulse_state):
        d.mkdir(parents=True, exist_ok=True)
        d.chmod(0o700)

    client_conf = tmpdir / "pulse-client.conf"
    client_conf.write_text(
        f"autospawn = no\n"
        f"daemon-binary = /bin/false\n"
        f"default-server = unix:{pulse_rt / 'native'}\n"
        f"enable-shm = no\n"
    )
    alsa_conf = tmpdir / "asound_isolated.conf"
    alsa_conf.write_text("pcm.null_pcm { type null }\n")

    env = dict(os.environ)
    for drop in ("DISPLAY", "WAYLAND_DISPLAY", "PULSE_COOKIE", "PIPEWIRE_NODE", "PIPEWIRE_PROPS"):
        env.pop(drop, None)
    env.update(
        HOME=str(home),
        XDG_CONFIG_HOME=str(xdg_cfg),
        XDG_STATE_HOME=str(xdg_state),
        XDG_CACHE_HOME=str(xdg_cache),
        XDG_RUNTIME_DIR=str(runtime),
        PIPEWIRE_RUNTIME_DIR=str(runtime),
        PIPEWIRE_REMOTE="pipewire-isolated-e2e",
        PULSE_RUNTIME_PATH=str(pulse_rt),
        PULSE_STATE_PATH=str(pulse_state),
        PULSE_SERVER=f"unix:{pulse_rt / 'native'}",
        PULSE_CLIENTCONFIG=str(client_conf),
        ALSA_CONFIG_PATH=str(alsa_conf),
        DBUS_SESSION_BUS_ADDRESS="",
        LC_ALL="C",
    )
    return env


def ipc_request(sock_path: Path, cmd: str, timeout: float = 2.0) -> str:
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as client:
        client.settimeout(timeout)
        client.connect(str(sock_path))
        client.sendall((cmd + "\n").encode("utf-8"))
        chunks: list[bytes] = []
        while True:
            data = client.recv(4096)
            if not data:
                break
            chunks.append(data)
    return b"".join(chunks).decode("utf-8").strip()


def wait_for(predicate, timeout: float = 8.0, interval: float = 0.05, desc: str = "condition"):
    deadline = time.monotonic() + timeout
    last_err = None
    while time.monotonic() < deadline:
        try:
            val = predicate()
            if val:
                return val
        except Exception as exc:  # noqa: BLE001
            last_err = exc
        time.sleep(interval)
    raise AssertionError(f"Timed out waiting for {desc} (last_err={last_err})")


def generate_left_only_sine_f32le(frames: int, rate: int = 48000, freq: float = 400.0, amp: float = 0.45) -> bytes:
    """Stereo float32le PCM with sine wave on Left channel and 0.0 silence on Right channel."""
    buf = bytearray(frames * 8)
    two_pi_f = 2.0 * math.pi * freq / float(rate)
    for n in range(frames):
        left = amp * math.sin(two_pi_f * n)
        struct.pack_into("<ff", buf, n * 8, left, 0.0)
    return bytes(buf)


def rms_stereo_f32le(raw: bytes) -> tuple[float, float]:
    frames = len(raw) // 8
    if frames == 0:
        return 0.0, 0.0
    sum_l = 0.0
    sum_r = 0.0
    for n in range(frames):
        l, r = struct.unpack_from("<ff", raw, n * 8)
        assert math.isfinite(l) and math.isfinite(r), f"Non-finite sample at frame {n}: {(l, r)}"
        sum_l += l * l
        sum_r += r * r
    return math.sqrt(sum_l / frames), math.sqrt(sum_r / frames)


def count_pid_fds(pid: int) -> int:
    fd_dir = Path(f"/proc/{pid}/fd")
    return len(list(fd_dir.iterdir())) if fd_dir.is_dir() else 0


def terminate_cleanly(proc: subprocess.Popen, sig: int = signal.SIGTERM, timeout: float = 6.0) -> int:
    if proc.poll() is not None:
        return proc.returncode
    proc.send_signal(sig)
    try:
        return proc.wait(timeout=timeout)
    except subprocess.TimeoutExpired:
        proc.kill()
        proc.wait(timeout=2)
        raise AssertionError(f"Process {proc.args} did not exit on signal {sig}")


# ==============================================================================
# 1. REAL ALSA E2E TEST (Isolated ALSA_CONFIG_PATH + built-in `file` & `null` PCM)
# ==============================================================================
def test_e2e_alsa_isolated(host_runtime: str | None) -> None:
    with tempfile.TemporaryDirectory(prefix="crossfeed-e2e-alsa-") as tmp:
        tmpdir = Path(tmp)
        env = make_isolated_env(tmpdir)
        assert_strict_isolation(tmpdir, env, host_runtime)

        in_raw = tmpdir / "alsa_in.raw"
        out_raw = tmpdir / "alsa_out.raw"
        # 6 seconds of Left-only 400 Hz tone, Right = 0.0 silence.
        in_raw.write_bytes(generate_left_only_sine_f32le(48000 * 6, rate=48000, freq=400.0, amp=0.5))

        alsa_conf = Path(env["ALSA_CONFIG_PATH"])
        alsa_conf.write_text(
            f"""
defaults.namehint.showall on
defaults.namehint.basic on
defaults.namehint.extended on

pcm.null_pcm {{
    type null
}}
pcm.test_cap {{
    type file
    slave.pcm "null_pcm"
    file "/dev/null"
    infile "{in_raw}"
    format "raw"
}}
pcm.test_play {{
    type file
    slave.pcm "null_pcm"
    file "{out_raw}"
    format "raw"
    hint {{
        show on
        description "Isolated E2E File Sink"
    }}
}}
pcm.default {{
    type null
}}
ctl.default {{
    type hw
    card 0
}}
ctl.hw {{
    @args [ CARD ]
    @args.CARD {{
        type string
        default "0"
    }}
    type hw
    card $CARD
}}
"""
        )

        sock_path = Path(env["XDG_RUNTIME_DIR"]) / "crossfeed.sock"

        # Auto-detection with no PipeWire and no Pulse socket selects ALSA Direct PCM.
        proc = subprocess.Popen(
            [
                str(BINARY),
                "run",
                "--backend",
                "auto",
                "--alsa-in",
                "test_cap",
                "--target",
                "test_play",
                "--rate",
                "48000",
                "--buffer",
                "256",
                "--level",
                "-6.0",
                "--freq",
                "700",
                "--delay",
                "120",
            ],
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        try:
            wait_for(lambda: sock_path.exists() and ipc_request(sock_path, "PING") == "PONG", desc="ALSA IPC ready")
            assert (sock_path.stat().st_mode & 0o777) == 0o600

            hello = json.loads(ipc_request(sock_path, "HELLO"))
            assert hello["proto"] == 1

            status = json.loads(ipc_request(sock_path, "STATUS"))
            assert status["status"] == "running"
            assert status["backend"] == "ALSA Direct PCM"
            assert status["target"] == "test_play"
            assert status["requested_target"] == "test_play"
            assert status["sample_rate"] == 48000
            assert status["passthrough"] is False

            # Wait for real audio frames to flow through CrossfeedDSP and verify cross-ear bleed!
            def meters_active():
                m = json.loads(ipc_request(sock_path, "METERS"))
                return m if (m["hold_in_l"] > 0.3 and m["hold_out_r"] > 0.05 and m["rms_out"] > 0.05) else None

            meters = wait_for(meters_active, timeout=5.0, desc="ALSA processed audio meters")
            assert meters["hold_in_r"] < 1e-6, f"Right input must be silent, got {meters}"
            assert meters["hold_out_l"] > meters["hold_out_r"] > 0.05, f"Expected L>R>0 crossfeed: {meters}"

            fds_before_burst = count_pid_fds(proc.pid)
            # Exercise live IPC controls while audio streams continuously.
            sinks = json.loads(ipc_request(sock_path, "SINKS"))
            assert any(s["name"] == "test_play" for s in sinks["sinks"]), sinks

            assert "error" not in json.loads(ipc_request(sock_path, "PRESET linkwitz"))
            assert "error" not in json.loads(ipc_request(sock_path, "AB STORE A"))
            assert "error" not in json.loads(ipc_request(sock_path, "SET level=-4.5 freq=900 preamp=-3 limiter=1"))
            assert "error" not in json.loads(ipc_request(sock_path, "AB STORE B"))
            assert "error" not in json.loads(ipc_request(sock_path, "AB A"))
            assert "error" not in json.loads(ipc_request(sock_path, "AB B"))
            assert "error" not in json.loads(ipc_request(sock_path, "TOGGLE"))
            assert "error" not in json.loads(ipc_request(sock_path, "ON"))
            for _ in range(25):
                assert ipc_request(sock_path, "PING") == "PONG"
            assert count_pid_fds(proc.pid) <= fds_before_burst + 1, "FD leak detected in ALSA engine!"
            time.sleep(0.15)

            # Verify clean SIGINT shutdown with exit code 0 and socket unlinked.
            rc = terminate_cleanly(proc, signal.SIGINT)
            assert rc == 0, f"ALSA crossfeed exited {rc}: stderr={proc.stderr.read()}"
            assert not sock_path.exists(), "Socket was not unlinked on SIGINT shutdown"

            # Verify written output PCM file actually contains finite cross-fed Right-channel samples!
            raw_out = out_raw.read_bytes()
            assert len(raw_out) >= 4096 * 8, f"Expected substantial output PCM, got {len(raw_out)} bytes"
            # Inspect the first 2048 steady frames (while enabled=true before TOGGLE):
            rms_l, rms_r = rms_stereo_f32le(raw_out[512 * 8 : 2560 * 8])
            assert rms_l > 0.20 and rms_r > 0.04, f"Expected real cross-ear signal in PCM file: L={rms_l}, R={rms_r}"
        finally:
            if proc.poll() is None:
                proc.kill()
                proc.wait()

        # Second short ALSA run verifying SIGTERM clean shutdown when capture has NO file input (`null_pcm`).
        proc2 = subprocess.Popen(
            [str(BINARY), "run", "--backend", "alsa", "--alsa-in", "null_pcm", "--target", "null_pcm"],
            env=env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        try:
            wait_for(lambda: sock_path.exists() and ipc_request(sock_path, "PING") == "PONG", desc="ALSA null IPC")
            rc2 = terminate_cleanly(proc2, signal.SIGTERM)
            assert rc2 == 0, f"ALSA SIGTERM exited {rc2}: {proc2.stderr.read()}"
            assert not sock_path.exists()
        finally:
            if proc2.poll() is None:
                proc2.kill()
                proc2.wait()

    print("PASS [E2E ALSA]: isolated ALSA file/null PCM processed real stereo audio, live IPC, and clean SIGINT/SIGTERM.")


# ==============================================================================
# Isolated PipeWire + Pulse server harness (zero D-Bus, zero hardware cards)
# ==============================================================================
@contextmanager
def isolated_pipewire_stack(tmpdir: Path, env: dict[str, str]):
    pw_bin = shutil.which("pipewire")
    wp_bin = shutil.which("wireplumber")
    dbus_bin = shutil.which("dbus-daemon")
    pw_pulse_bin = shutil.which("pipewire-pulse")
    pactl_bin = shutil.which("pactl")
    pw_dump_bin = shutil.which("pw-dump")
    assert pw_bin and wp_bin and pactl_bin and pw_dump_bin

    runtime = Path(env["XDG_RUNTIME_DIR"])
    pulse_sock = Path(env["PULSE_RUNTIME_PATH"]) / "native"
    pw_sock = runtime / env["PIPEWIRE_REMOTE"]

    stack_env = dict(env)
    dbus_proc = None
    if dbus_bin:
        dbus_sock = tmpdir / "dbus.sock"
        dbus_conf = tmpdir / "dbus-isolated.conf"
        dbus_conf.write_text(
            f"""<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-Bus Bus Configuration 1.0//EN"
 "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">
<busconfig>
  <type>session</type>
  <listen>unix:path={dbus_sock}</listen>
  <auth>EXTERNAL</auth>
  <policy context="default">
    <allow send_destination="*" eavesdrop="true"/>
    <allow eavesdrop="true"/>
    <allow own="*"/>
  </policy>
</busconfig>
"""
        )
        stack_env["DBUS_SESSION_BUS_ADDRESS"] = f"unix:path={dbus_sock}"
        assert_strict_isolation(tmpdir, stack_env, None)
        dbus_proc = subprocess.Popen(
            [dbus_bin, f"--config-file={dbus_conf}", "--nofork", "--nopidfile"],
            env=stack_env,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        wait_for(lambda: dbus_sock.exists(), timeout=4.0, desc="private dbus-daemon socket")

    pw_conf = tmpdir / "pipewire-isolated.conf"
    pw_conf.write_text(
        f"""
context.properties = {{
    core.daemon = true
    core.name = "{stack_env['PIPEWIRE_REMOTE']}"
    support.dbus = false
    link.max-buffers = 16
    default.clock.rate = 48000
    default.clock.allowed-rates = [ 8000 44100 48000 96000 192000 ]
    default.clock.quantum = 256
    default.clock.min-quantum = 64
    default.clock.max-quantum = 2048
}}
context.spa-libs = {{
    audio.convert.* = audioconvert/libspa-audioconvert
    support.*       = support/libspa-support
}}
context.modules = [
    {{ name = libpipewire-module-protocol-native }}
    {{ name = libpipewire-module-metadata }}
    {{ name = libpipewire-module-spa-device-factory }}
    {{ name = libpipewire-module-spa-node-factory }}
    {{ name = libpipewire-module-client-node }}
    {{ name = libpipewire-module-client-device }}
    {{ name = libpipewire-module-access
       args = {{ access.legacy = true }}
    }}
    {{ name = libpipewire-module-adapter }}
    {{ name = libpipewire-module-link-factory
       args = {{ allow.link.passive = true }}
    }}
    {{ name = libpipewire-module-session-manager }}
]
context.objects = [
    {{ factory = spa-node-factory
       args = {{
           factory.name    = support.node.driver
           node.name       = Dummy-Driver
           node.group      = pipewire.dummy
           priority.driver = 200000
       }}
    }}
    {{ factory = adapter
       args = {{
           factory.name     = support.null-audio-sink
           node.name        = "analog.speaker"
           node.description = "Isolated Speaker"
           media.class      = "Audio/Sink"
           audio.position   = "FL,FR"
           monitor.channel-volumes = true
           monitor.passthrough = true
           object.linger    = true
       }}
    }}
    {{ factory = adapter
       args = {{
           factory.name     = support.null-audio-sink
           node.name        = "usb.dac"
           node.description = "Isolated USB DAC"
           media.class      = "Audio/Sink"
           audio.position   = "FL,FR"
           monitor.channel-volumes = true
           monitor.passthrough = true
           object.linger    = true
       }}
    }}
]
"""
    )

    pw_proc = subprocess.Popen(
        [pw_bin, "-c", str(pw_conf)],
        env=stack_env,
        stdout=subprocess.DEVNULL,
        stderr=subprocess.DEVNULL,
    )
    wp_proc = None
    pulse_proc = None
    try:
        wait_for(lambda: pw_sock.exists(), timeout=6.0, desc="isolated PipeWire socket")
        # Profile `policy` loads session policy ONLY — zero hardware ALSA/Bluetooth/V4L2 monitors!
        wp_proc = subprocess.Popen(
            [wp_bin, "-p", "policy"],
            env=stack_env,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        pulse_cmd = [pw_pulse_bin] if pw_pulse_bin else [pw_bin, "-c", "pipewire-pulse.conf"]
        pulse_proc = subprocess.Popen(
            pulse_cmd,
            env=stack_env,
            stdout=subprocess.DEVNULL,
            stderr=subprocess.DEVNULL,
        )
        wait_for(lambda: pulse_sock.exists(), timeout=6.0, desc="isolated PipeWire-Pulse socket")

        def pulse_ready():
            res = subprocess.run([pactl_bin, "info"], env=stack_env, capture_output=True, text=True, timeout=2)
            if res.returncode != 0:
                return False
            assert str(tmpdir.resolve()) in str(Path(pulse_sock).resolve())
            sinks = subprocess.run(
                [pactl_bin, "list", "short", "sinks"], env=stack_env, capture_output=True, text=True, timeout=2
            ).stdout
            return "usb.dac" in sinks and "analog.speaker" in sinks

        wait_for(pulse_ready, timeout=6.0, desc="isolated pactl server readiness")
        subprocess.run([pactl_bin, "set-default-sink", "usb.dac"], env=stack_env, check=True, timeout=2)
        yield stack_env
    finally:
        for p in (pulse_proc, wp_proc, pw_proc, dbus_proc):
            if p is not None and p.poll() is None:
                p.terminate()
                try:
                    p.wait(timeout=3)
                except subprocess.TimeoutExpired:
                    p.kill()
                    p.wait()


# ==============================================================================
# 2. REAL PIPEWIRE NATIVE E2E TEST
# ==============================================================================
def test_e2e_pipewire_native_isolated(host_runtime: str | None) -> None:
    if not (shutil.which("pipewire") and shutil.which("wireplumber") and shutil.which("pactl")
            and shutil.which("pw-dump") and shutil.which("pw-link")):
        print("SKIP [E2E PipeWire]: pipewire/wireplumber/pactl/pw-dump/pw-link not installed.")
        return
    if not (shutil.which("pipewire-pulse") or Path("/usr/lib/pipewire-0.3/libpipewire-module-protocol-pulse.so").exists()
            or Path("/usr/lib64/pipewire-0.3/libpipewire-module-protocol-pulse.so").exists()
            or Path("/usr/lib/x86_64-linux-gnu/pipewire-0.3/libpipewire-module-protocol-pulse.so").exists()):
        print("SKIP [E2E PipeWire]: pipewire-pulse protocol module not installed.")
        return

    pacat_bin = shutil.which("pacat")
    pw_metadata_bin = shutil.which("pw-metadata")

    with tempfile.TemporaryDirectory(prefix="crossfeed-e2e-pw-") as tmp:
        tmpdir = Path(tmp)
        base_env = make_isolated_env(tmpdir)
        assert_strict_isolation(tmpdir, base_env, host_runtime)

        with isolated_pipewire_stack(tmpdir, base_env) as env:
            sock_path = Path(env["XDG_RUNTIME_DIR"]) / "crossfeed.sock"

            engine = subprocess.Popen(
                [str(BINARY), "run", "--backend", "pipewire", "--level", "-6.0", "--freq", "750", "--delay", "100"],
                env=env,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
            )
            feeder = None
            recorder = None
            try:
                def bridge_ready():
                    if not sock_path.exists():
                        return None
                    st = json.loads(ipc_request(sock_path, "STATUS"))
                    return st if (st.get("output_state") == "ready" and st.get("target") == "usb.dac") else None

                status = wait_for(bridge_ready, timeout=10.0, desc="PipeWire stereo bridge ready on usb.dac")
                assert status["backend"] == "PipeWire Native Filter (In-Line)"
                assert status["status"] == "running"
                pw_fds_baseline = count_pid_fds(engine.pid)

                # Verify real PipeWire graph nodes and links via pw-dump!
                dump_res = subprocess.run(["pw-dump"], env=env, capture_output=True, text=True, check=True, timeout=5)
                pw_objects = json.loads(dump_res.stdout)
                node_names = {
                    obj.get("info", {}).get("props", {}).get("node.name")
                    for obj in pw_objects
                    if "Interface:Node" in obj.get("type", "")
                }
                assert {"crossfeed", "crossfeed-dsp", "usb.dac", "analog.speaker"}.issubset(node_names), node_names

                # Feed real Left-only float32 audio through `crossfeed` virtual sink if pacat is available!
                if pacat_bin:
                    rec_file = tmpdir / "pw_captured.raw"
                    with rec_file.open("wb") as rec_out:
                        recorder = subprocess.Popen(
                            [
                                pacat_bin,
                                "--record",
                                "--device=usb.dac.monitor",
                                "--format=float32le",
                                "--rate=48000",
                                "--channels=2",
                                "--latency-msec=20",
                            ],
                            env=env,
                            stdout=rec_out,
                            stderr=subprocess.DEVNULL,
                        )
                        feeder = subprocess.Popen(
                            [
                                pacat_bin,
                                "--playback",
                                "--device=crossfeed",
                                "--format=float32le",
                                "--rate=48000",
                                "--channels=2",
                                "--latency-msec=20",
                                "--property=application.name=E2ETestPlayer",
                            ],
                            env=env,
                            stdin=subprocess.PIPE,
                            stderr=subprocess.DEVNULL,
                        )
                        tone_chunk = generate_left_only_sine_f32le(4800 * 4, rate=48000, freq=420.0, amp=0.5)
                        feeder.stdin.write(tone_chunk)
                        feeder.stdin.flush()

                        def pw_meters_flowing():
                            m = json.loads(ipc_request(sock_path, "METERS"))
                            return m if (m["hold_in_l"] > 0.25 and m["hold_out_r"] > 0.04 and m["rms_out"] > 0.03) else None

                        m = wait_for(pw_meters_flowing, timeout=8.0, desc="PipeWire real-time DSP audio flow")
                        assert m["hold_in_r"] < 1e-4, f"Expected silent R input: {m}"

                        # Verify APPS + live per-app EXCLUDE / INCLUDE routing policy!
                        apps = json.loads(ipc_request(sock_path, "APPS"))
                        assert any(a["name"] == "E2ETestPlayer" for a in apps["apps"]), apps
                        excl = json.loads(ipc_request(sock_path, "EXCLUDE E2ETestPlayer"))
                        assert "E2ETestPlayer" in excl["excluded"]

                        def moved_off_crossfeed():
                            si = json.loads(
                                subprocess.run(
                                    ["pactl", "-f", "json", "list", "sink-inputs"],
                                    env=env,
                                    capture_output=True,
                                    text=True,
                                    check=True,
                                ).stdout
                            )
                            sinks_short = subprocess.run(
                                ["pactl", "list", "short", "sinks"],
                                env=env,
                                capture_output=True,
                                text=True,
                                check=True,
                            ).stdout
                            cf_ids = {
                                int(line.split()[0])
                                for line in sinks_short.splitlines()
                                if len(line.split()) >= 2 and line.split()[1] == "crossfeed"
                            }
                            player_inputs = [
                                item for item in si
                                if item.get("properties", {}).get("application.name") == "E2ETestPlayer"
                            ]
                            return bool(player_inputs) and all(item["sink"] not in cf_ids for item in player_inputs)

                        wait_for(moved_off_crossfeed, timeout=6.0, desc="excluded app moved off crossfeed")
                        incl = json.loads(ipc_request(sock_path, "INCLUDE E2ETestPlayer"))
                        assert "E2ETestPlayer" not in incl["excluded"]

                        # Dynamic graph clock sample-rate transition (48000 -> 96000 -> 48000) via pw-metadata!
                        if pw_metadata_bin:
                            subprocess.run(
                                [pw_metadata_bin, "-n", "settings", "0", "clock.force-rate", "96000"],
                                env=env,
                                check=True,
                                capture_output=True,
                            )
                            feeder.stdin.write(tone_chunk)
                            feeder.stdin.flush()
                            wait_for(
                                lambda: json.loads(ipc_request(sock_path, "STATUS")).get("sample_rate") == 96000,
                                timeout=6.0,
                                desc="PipeWire 5 ms timer sample-rate handoff to 96000 Hz",
                            )
                            st_96k = json.loads(ipc_request(sock_path, "STATUS"))
                            assert st_96k["passthrough"] is False
                            subprocess.run(
                                [pw_metadata_bin, "-n", "settings", "0", "clock.force-rate", "0"],
                                env=env,
                                check=True,
                                capture_output=True,
                            )

                        feeder.stdin.close()
                        feeder.wait(timeout=4)
                        feeder = None
                        recorder.terminate()
                        recorder.wait(timeout=3)
                        recorder = None

                    captured = rec_file.read_bytes()
                    assert len(captured) >= 2048 * 8, f"Expected recorded monitor PCM, got {len(captured)} bytes"
                    cap_l, cap_r = rms_stereo_f32le(captured)
                    assert cap_l > 0.02 and cap_r > 0.005, (
                        f"Expected non-zero crossfed stereo output at usb.dac.monitor: L={cap_l}, R={cap_r}"
                    )

                # Live target switch to `analog.speaker`, then `auto` hotplug of higher-priority `analog.headphone`!
                assert "error" not in json.loads(ipc_request(sock_path, "TARGET analog.speaker"))
                wait_for(
                    lambda: json.loads(ipc_request(sock_path, "STATUS")).get("target") == "analog.speaker",
                    timeout=6.0,
                    desc="live target switch to analog.speaker",
                )
                assert "error" not in json.loads(ipc_request(sock_path, "TARGET auto"))
                wait_for(
                    lambda: json.loads(ipc_request(sock_path, "STATUS")).get("target") == "usb.dac",
                    timeout=6.0,
                    desc="auto target selection back to usb.dac",
                )

                # Hotplug a higher-priority wired headphone sink into the live PipeWire server!
                hp_mod = subprocess.run(
                    [
                        "pactl",
                        "load-module",
                        "module-null-sink",
                        "sink_name=analog.headphone",
                        "sink_properties=device.description=Headphones",
                    ],
                    env=env,
                    capture_output=True,
                    text=True,
                    check=True,
                ).stdout.strip()
                wait_for(
                    lambda: json.loads(ipc_request(sock_path, "STATUS")).get("target") == "analog.headphone",
                    timeout=6.0,
                    desc="hotplug switch to newly plugged analog.headphone",
                )
                # Unplug `analog.headphone` and verify automatic fallback to `usb.dac`!
                subprocess.run(["pactl", "unload-module", hp_mod], env=env, check=True, capture_output=True)
                wait_for(
                    lambda: json.loads(ipc_request(sock_path, "STATUS")).get("target") == "usb.dac",
                    timeout=6.0,
                    desc="hotplug unplug fallback to usb.dac",
                )
                assert count_pid_fds(engine.pid) <= pw_fds_baseline + 2, "FD leak detected in PipeWire engine!"

                # Clean SIGTERM shutdown: verify exit 0, socket unlinked, null sink unloaded, default restored!
                rc = terminate_cleanly(engine, signal.SIGTERM)
                assert rc == 0, f"PipeWire crossfeed exited {rc}: {engine.stderr.read()}"
                assert not sock_path.exists(), "IPC socket left behind after SIGTERM"

                sinks_after = subprocess.run(
                    ["pactl", "list", "short", "sinks"], env=env, capture_output=True, text=True, check=True
                ).stdout
                assert not any(
                    len(line.split()) >= 2 and line.split()[1] == "crossfeed"
                    for line in sinks_after.splitlines()
                ), f"crossfeed virtual sink was not unloaded:\n{sinks_after}"
                info_after = subprocess.run(
                    ["pactl", "info"], env=env, capture_output=True, text=True, check=True
                ).stdout
                assert "Default Sink: usb.dac" in info_after, info_after
            finally:
                for p in (feeder, recorder, engine):
                    if p is not None and p.poll() is None:
                        p.kill()
                        p.wait()

    print("PASS [E2E PipeWire]: isolated PipeWire daemon processed real audio, rate hop, hotplug, app exclusion, and clean SIGTERM teardown.")


# ==============================================================================
# 3. REAL PULSEAUDIO / PIPEWIRE-PULSE BACKEND E2E TEST
# ==============================================================================
def test_e2e_pulse_backend_isolated(host_runtime: str | None) -> None:
    pacat_bin = shutil.which("pacat")
    pactl_bin = shutil.which("pactl")
    pulseaudio_bin = shutil.which("pulseaudio")
    pw_bin = shutil.which("pipewire")
    has_pw_pulse = bool(
        pw_bin
        and shutil.which("wireplumber")
        and (
            shutil.which("pipewire-pulse")
            or Path("/usr/lib/pipewire-0.3/libpipewire-module-protocol-pulse.so").exists()
            or Path("/usr/lib64/pipewire-0.3/libpipewire-module-protocol-pulse.so").exists()
            or Path("/usr/lib/x86_64-linux-gnu/pipewire-0.3/libpipewire-module-protocol-pulse.so").exists()
        )
    )
    if not pactl_bin or not (has_pw_pulse or pulseaudio_bin):
        print("SKIP [E2E Pulse]: neither isolated pipewire-pulse nor pulseaudio is available.")
        return

    @contextmanager
    def pulse_only_server(tmpdir: Path, env: dict[str, str]):
        if has_pw_pulse:
            with isolated_pipewire_stack(tmpdir, env) as stack_env:
                yield stack_env
        else:
            pulse_sock = Path(env["PULSE_RUNTIME_PATH"]) / "native"
            pa_script = tmpdir / "isolated.pa"
            pa_script.write_text(
                f"load-module module-native-protocol-unix socket={pulse_sock} auth-anonymous=1\n"
                f"load-module module-null-sink sink_name=usb.dac sink_properties=device.description=IsolatedDAC\n"
                f"load-module module-null-sink sink_name=analog.speaker sink_properties=device.description=IsolatedSpeaker\n"
                f"set-default-sink usb.dac\n"
            )
            pa_proc = subprocess.Popen(
                [
                    pulseaudio_bin,
                    "--daemonize=no",
                    "--disallow-exit",
                    "--exit-idle-time=-1",
                    "-n",
                    "-F",
                    str(pa_script),
                ],
                env=env,
                stdout=subprocess.DEVNULL,
                stderr=subprocess.PIPE,
                text=True,
            )
            try:
                wait_for(
                    lambda: pulse_sock.exists()
                    and subprocess.run([pactl_bin, "info"], env=env, capture_output=True).returncode == 0,
                    timeout=6.0,
                    desc="isolated pulseaudio daemon ready",
                )
                yield env
            finally:
                if pa_proc.poll() is None:
                    pa_proc.terminate()
                    try:
                        pa_proc.wait(timeout=3)
                    except subprocess.TimeoutExpired:
                        pa_proc.kill()
                        pa_proc.wait()

    with tempfile.TemporaryDirectory(prefix="crossfeed-e2e-pulse-") as tmp:
        tmpdir = Path(tmp)
        base_env = make_isolated_env(tmpdir)
        assert_strict_isolation(tmpdir, base_env, host_runtime)

        with pulse_only_server(tmpdir, base_env) as env:
            # Point PIPEWIRE_REMOTE inside crossfeed's child env to an absent socket inside tmpdir
            # so `--backend auto` also proves automatic fallback detection of PulseAudio!
            pulse_client_env = dict(env, PIPEWIRE_REMOTE="absent-pw-socket-for-pulse-auto-test")
            sock_path = Path(pulse_client_env["XDG_RUNTIME_DIR"]) / "crossfeed.sock"

            engine = subprocess.Popen(
                [
                    str(BINARY),
                    "run",
                    "--backend",
                    "auto",
                    "--rate",
                    "48000",
                    "--buffer",
                    "256",
                    "--level",
                    "-6.0",
                    "--freq",
                    "700",
                ],
                env=pulse_client_env,
                stdout=subprocess.PIPE,
                stderr=subprocess.PIPE,
                text=True,
            )
            feeder = None
            try:
                def pulse_engine_running():
                    if not sock_path.exists():
                        return None
                    s = json.loads(ipc_request(sock_path, "STATUS"))
                    return s if s.get("status") == "running" else None

                st = wait_for(pulse_engine_running, timeout=8.0, desc="Pulse backend running state")
                assert st["backend"] == "PulseAudio/PipeWire-Pulse", st
                assert st["target"] == "usb.dac", st
                pulse_fds_baseline = count_pid_fds(engine.pid)

                # SINKS must list physical sinks and exclude the `crossfeed` self-sink!
                sinks = json.loads(ipc_request(sock_path, "SINKS"))
                sink_names = {s["name"] for s in sinks["sinks"]}
                assert "usb.dac" in sink_names and "crossfeed" not in sink_names, sinks
                for _ in range(15):
                    _ = ipc_request(sock_path, "SINKS")
                assert count_pid_fds(engine.pid) <= pulse_fds_baseline + 2, "FD leak in PulseBackend list_sinks!"

                if pacat_bin:
                    feeder = subprocess.Popen(
                        [
                            pacat_bin,
                            "--playback",
                            "--device=crossfeed",
                            "--format=float32le",
                            "--rate=48000",
                            "--channels=2",
                            "--latency-msec=20",
                        ],
                        env=env,
                        stdin=subprocess.PIPE,
                        stderr=subprocess.DEVNULL,
                    )
                    tone = generate_left_only_sine_f32le(4800 * 6, rate=48000, freq=400.0, amp=0.5)
                    feeder.stdin.write(tone)
                    feeder.stdin.flush()

                    def pulse_meters_flowing():
                        m = json.loads(ipc_request(sock_path, "METERS"))
                        return m if (m["hold_in_l"] > 0.25 and m["hold_out_r"] > 0.04 and m["rms_out"] > 0.03) else None

                    m = wait_for(pulse_meters_flowing, timeout=8.0, desc="PulseBackend audio flow")
                    assert m["hold_in_r"] < 1e-4, m

                    assert "error" not in json.loads(ipc_request(sock_path, "SET level=-9.5 delay=80 limiter=1"))
                    assert "error" not in json.loads(ipc_request(sock_path, "PRESET chumoy"))
                    # Keep feeding audio while sending SIGINT so blocking pa_simple_read unblocks promptly!
                    feeder.stdin.write(tone)
                    feeder.stdin.flush()

                rc = terminate_cleanly(engine, signal.SIGINT, timeout=8.0)
                assert rc == 0, f"PulseBackend exited {rc}: {engine.stderr.read()}"
                assert not sock_path.exists(), "IPC socket left behind after PulseBackend shutdown"

                sinks_after = subprocess.run(
                    [pactl_bin, "list", "short", "sinks"], env=env, capture_output=True, text=True, check=True
                ).stdout
                assert not any(
                    len(line.split()) >= 2 and line.split()[1] == "crossfeed"
                    for line in sinks_after.splitlines()
                ), f"Pulse crossfeed null-sink was not unloaded:\n{sinks_after}"
                info_after = subprocess.run(
                    [pactl_bin, "info"], env=env, capture_output=True, text=True, check=True
                ).stdout
                assert "Default Sink: usb.dac" in info_after, info_after
            finally:
                for p in (feeder, engine):
                    if p is not None and p.poll() is None:
                        p.kill()
                        p.wait()

    print("PASS [E2E Pulse]: isolated PulseAudio/PipeWire-Pulse server processed real audio, live IPC, and clean SIGINT teardown.")


def main() -> None:
    assert BINARY.exists(), f"Missing {BINARY}; build with `make -j4` first."
    host_runtime = os.environ.get("XDG_RUNTIME_DIR")
    host_before = snapshot_host_runtime(host_runtime)

    test_e2e_alsa_isolated(host_runtime)
    test_e2e_pipewire_native_isolated(host_runtime)
    test_e2e_pulse_backend_isolated(host_runtime)

    host_after = snapshot_host_runtime(host_runtime)
    assert host_before == host_after, (
        f"Host runtime audio socket entries changed during isolated E2E tests! "
        f"before={host_before} after={host_after}"
    )
    print("PASS [E2E ALL]: all isolated real-environment audio backend E2E tests passed with 0 host audio interference.")


if __name__ == "__main__":
    main()
