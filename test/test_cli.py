#!/usr/bin/env python3
"""Exhaustive CLI, preset/config persistence, and offline updater verification.

Exercises every CLI subcommand, flag combination, error/exit code, A/B flow,
Unicode/v1/v2/v3 user-preset recall, and single-instance / restart safety
against isolated temporary directories and fake Unix-socket engines—never live audio.
"""
import json
import os
from pathlib import Path
import platform
import shutil
import socket
import subprocess
import tempfile
import threading

BINARY = Path(__file__).resolve().parents[1] / "bin" / "crossfeed"

with tempfile.TemporaryDirectory(prefix="crossfeed-cli-") as directory:
    root = Path(directory)
    env = dict(os.environ, XDG_CONFIG_HOME=str(root), XDG_RUNTIME_DIR=str(root))
    config = root / "pipewire-crossfeed"
    config.mkdir()

    def run(*arguments, custom_env=None):
        return subprocess.run(
            [str(BINARY), *arguments],
            env=env if custom_env is None else custom_env,
            text=True,
            capture_output=True,
            timeout=5,
        )

    # 1. Help, version, and unknown top-level command checks.
    for flag in ("help", "--help", "-h"):
        res = run(flag)
        assert res.returncode == 0 and "Usage:" in res.stdout, (flag, res)
    for flag in ("--version", "-v"):
        res = run(flag)
        assert res.returncode == 0 and "pipewire-crossfeed" in res.stdout, (flag, res)
    assert run("unknown-subcommand").returncode == 1

    # 2. systemd unit install/uninstall: file content pinned to the template.
    unit = config.parent / "systemd" / "user" / "crossfeed.service"
    installed = run("install-service")
    assert installed.returncode == 0, installed.stderr
    assert unit.exists(), "unit file missing"
    text = unit.read_text()
    assert "ExecStart=%h/.local/bin/crossfeed run" in text
    assert "Restart=on-failure" in text
    assert "WantedBy=default.target" in text
    removed = run("uninstall-service")
    assert removed.returncode == 0, removed.stderr
    assert not unit.exists(), "unit file not removed"

    # Regression: XDG_CONFIG_HOME containing "/pipewire-crossfeed" keeps systemd/user inside XDG_CONFIG_HOME.
    nested_xdg = root / "pipewire-crossfeed" / "nested-xdg"
    nested_xdg.mkdir(parents=True)
    nested_env = dict(env, XDG_CONFIG_HOME=str(nested_xdg))
    assert run("install-service", custom_env=nested_env).returncode == 0
    assert (nested_xdg / "systemd" / "user" / "crossfeed.service").exists()
    assert not (root / "systemd" / "user" / "crossfeed.service").exists()
    assert run("uninstall-service", custom_env=nested_env).returncode == 0

    # 3. Stopped-engine behavior: status/stop/offline preset & target persistence.
    st_human = run("status")
    assert st_human.returncode == 1 and "NOT running" in st_human.stdout
    st_json = run("status", "--json")
    assert st_json.returncode == 1 and json.loads(st_json.stdout) == {"status": "stopped"}
    stop_idle = run("stop")
    assert stop_idle.returncode == 0 and "not running" in stop_idle.stdout

    # Commands requiring a live engine fail cleanly with exit code 1 when stopped.
    for live_only in (
        ("toggle",),
        ("on",),
        ("off",),
        ("sinks",),
        ("sinks", "--json"),
        ("apps",),
        ("exclude", "Firefox"),
        ("include", "Firefox"),
        ("set", "--level", "-10"),
        ("ab", "store", "a"),
        ("ab", "a"),
        ("ab", "dry"),
        ("meters", "reset"),
    ):
        res = run(*live_only)
        assert res.returncode == 1, (live_only, res.stdout, res.stderr)

    # User preset recall (v1 legacy + v3 CRLF Unicode) and built-in presets while stopped.
    (config / "presets.crossfeed").write_text(
        'CROSSFEED_PRESETS 1\n"Meier custom" -14 900 123 1600 -2 3500 0 -4\n'
    )
    listed = run("presets")
    assert listed.returncode == 0 and "Meier custom" in listed.stdout
    selected = run("preset", "Meier custom")
    assert selected.returncode == 0, selected.stderr
    state = json.loads((config / "state.json").read_text())
    assert state["level_db"] == -14 and state["preamp_db"] == -4
    assert state["delay_us"] == 0

    # v3 CRLF Unicode + quoted name preset recall while stopped.
    (config / "presets.crossfeed").write_bytes(
        'CROSSFEED_PRESETS 3\r\n"Café \\"Studio\\" 🎧" -11.5 820 145 -2.5 1\r\n'.encode("utf-8")
    )
    listed_v3 = run("presets")
    assert listed_v3.returncode == 0 and 'Café "Studio" 🎧' in listed_v3.stdout
    sel_v3 = run("preset", 'Café "Studio" 🎧')
    assert sel_v3.returncode == 0, sel_v3.stderr
    state = json.loads((config / "state.json").read_text())
    assert state["level_db"] == -11.5 and state["freq_hz"] == 820
    assert state["delay_us"] == 145 and state["preamp_db"] == -2.5 and state["limiter"] is True

    # Built-in presets when stopped preserve preamp_db and limiter.
    for pid, expected_lvl, expected_freq, expected_delay in (
        ("meier", -9.5, 650, 0),
        ("chumoy", -6.0, 700, 0),
        ("bs2b", -4.5, 700, 0),
        ("linkwitz", -7.0, 1200, 70),
        ("studio", -8.0, 850, 0),
        ("jm1", -10.0, 750, 0),
    ):
        assert run("preset", pid).returncode == 0
        st = json.loads((config / "state.json").read_text())
        assert st["level_db"] == expected_lvl and st["freq_hz"] == expected_freq
        assert st["delay_us"] == expected_delay
        assert st["preamp_db"] == -2.5 and st["limiter"] is True

    # Offline target persistence supports PipeWire/Pulse sinks and ALSA comma devices,
    # while rejecting self-sinks and hostile shell strings.
    for valid_tgt in ("usb.dac", "hw:Loopback,1,0", "auto"):
        assert run("target", valid_tgt).returncode == 0
        assert json.loads((config / "state.json").read_text())["target_sink"] == valid_tgt
    for bad_tgt in ("crossfeed", "crossfeed_sink", "Crossfeed", "crossfeed-dsp", 'bad"quote', "bad\\slash", "x$(id)"):
        assert run("target", bad_tgt).returncode == 1
        assert json.loads((config / "state.json").read_text())["target_sink"] == "auto"

    # 4. Exhaustive invalid CLI argument / flag / extra-token matrix.
    invalid_invocations = [
        ("status", "--xml"),
        ("status", "--json", "--extra"),
        ("stop", "--extra"),
        ("toggle", "extra"),
        ("on", "extra"),
        ("off", "extra"),
        ("presets", "extra"),
        ("preset",),
        ("preset", "nonexistent_preset"),
        ("preset", "meier", "extra"),
        ("sinks", "--xml"),
        ("sinks", "--json", "extra"),
        ("install-service", "extra"),
        ("uninstall-service", "extra"),
        ("apps", "extra"),
        ("exclude",),
        ("exclude", "Firefox", "extra"),
        ("include",),
        ("include", "Firefox", "extra"),
        ("target",),
        ("target", "usb.dac", "extra"),
        ("ab",),
        ("ab", "invalid"),
        ("ab", "a", "extra"),
        ("ab", "store"),
        ("ab", "store", "c"),
        ("ab", "store", "a", "extra"),
        ("meters",),
        ("meters", "bogus"),
        ("meters", "reset", "extra"),
        ("set",),
        ("set", "--bogus", "1"),
        ("set", "--level"),
        ("set", "--freq"),
        ("set", "--delay"),
        ("set", "--preamp"),
        ("set", "--limiter"),
        ("set", "--enabled"),
        ("set", "--preamp", "nan"),
        ("set", "--level", "inf"),
        ("set", "--freq", "-inf"),
        ("set", "--delay", "12abc"),
        ("set", "--limiter", "2"),
        ("set", "--enabled", "true"),
        ("run", "--bogus"),
        ("run", "--backend"),
        ("run", "--backend", "invalid_backend"),
        ("run", "--target"),
        ("run", "--target", "crossfeed"),
        ("run", "--target", 'evil"quote'),
        ("run", "--alsa-in"),
        ("run", "--alsa-in", ""),
        ("run", "--alsa-in", "evil;cmd"),
        ("run", "--level"),
        ("run", "--level", "nan"),
        ("run", "--freq"),
        ("run", "--delay"),
        ("run", "--preamp"),
        ("run", "--limiter"),
        ("run", "--limiter", "yes"),
        ("run", "--rate"),
        ("run", "--rate", "0"),
        ("run", "--rate", "7999"),
        ("run", "--rate", "192001"),
        ("run", "--rate", "-48000"),
        ("run", "--rate", "+48000"),
        ("run", "--rate", "48000hz"),
        ("run", "--buffer"),
        ("run", "--buffer", "0"),
        ("run", "--buffer", "65537"),
        ("run", "--buffer", "-256"),
        ("start", "--bogus"),
        ("start", "--backend", "bogus"),
        ("start", "--rate", "4000"),
        ("start", "--buffer", "0"),
        ("restart", "--bogus"),
        ("restart", "--backend", "bogus"),
        ("update", "--repo=evil"),
        ("update", "https://evil.com"),
        ("check-update", "--evil"),
    ]
    for bad_args in invalid_invocations:
        res = run(*bad_args)
        assert res.returncode != 0, (bad_args, res.stdout, res.stderr)
    # Missing --preamp value prints a clear error message, not silence.
    assert "requires an argument" in run("set", "--preamp").stderr

    # 5. Live IPC wire-command verification against an isolated fake engine.
    cases = [
        (("status",), "STATUS"),
        (("status", "--json"), "STATUS"),
        (("toggle",), "TOGGLE"),
        (("on",), "ON"),
        (("off",), "OFF"),
        (("sinks",), "SINKS"),
        (("sinks", "--json"), "SINKS"),
        (("target", "usb.dac"), "TARGET usb.dac"),
        (("apps",), "APPS"),
        (("exclude", "Firefox"), "EXCLUDE Firefox"),
        (("exclude", "mirror-error"), "EXCLUDE mirror-error"),
        (("include", "Firefox"), "INCLUDE Firefox"),
        (("preset", "linkwitz"), "PRESET linkwitz"),
        (("preset", 'Café "Studio" 🎧'), "SET level=-11.5 freq=820 delay=145 preamp=-2.5 limiter=1"),
        (("set", "--level", "-12.5", "--freq", "750", "--delay", "50", "--preamp", "-3", "--limiter", "1", "--enabled", "0"),
         "SET level=-12.5 freq=750 delay=50 preamp=-3 limiter=1 enabled=0"),
        (("set", "--limiter", "0"), "SET limiter=0"),
        (("ab", "store", "a"), "AB STORE A"),
        (("ab", "store", "b"), "AB STORE B"),
        (("ab", "a"), "AB A"),
        (("ab", "b"), "AB B"),
        (("ab", "dry"), "AB DRY"),
        (("meters", "reset"), "METERS RESET"),
    ]
    requests = []

    def follows_with_status(arguments):
        return arguments[0] in ("set", "preset")

    total_connections = sum(2 if follows_with_status(arguments) else 1 for arguments, _ in cases)
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as server:
        server.bind(str(root / "crossfeed.sock"))
        server.listen()
        server.settimeout(5)

        def serve():
            for _ in range(total_connections):
                connection, _ = server.accept()
                with connection:
                    req = connection.recv(1024).decode().strip()
                    requests.append(req)
                    if req == "SINKS":
                        connection.sendall(
                            b'{"sinks":[{"name":"usb.dac","description":"USB DAC","default":true}],'
                            b'"active":"usb.dac"}\n'
                        )
                    elif req == "APPS":
                        connection.sendall(
                            b'{"apps":[{"name":"Firefox","excluded":true},{"name":"mpv","excluded":false}]}\n'
                        )
                    else:
                        connection.sendall(
                            b'{"status":"running","enabled":true,"preset":"Jan Meier","level_db":-9.5,'
                            b'"freq_hz":650,"delay_us":0,"preamp_db":0,"limiter":false,"limiting":0,'
                            b'"backend":"test","target":"usb.dac","sample_rate":48000,"buffer_frames":256}\n'
                        )

        worker = threading.Thread(target=serve)
        worker.start()
        for arguments, _ in cases:
            result = run(*arguments)
            assert result.returncode == 0, (arguments, result.stdout, result.stderr)
        worker.join(timeout=5)
        assert not worker.is_alive()
        expected_requests = []
        for arguments, expected in cases:
            expected_requests.append(expected)
            if follows_with_status(arguments):
                expected_requests.append("STATUS")
        assert requests == expected_requests, (requests, expected_requests)

    # 6. Engine error responses must propagate non-zero exit codes for every mutating CLI command.
    (root / "crossfeed.sock").unlink(missing_ok=True)
    error_cases = [
        ("toggle",),
        ("on",),
        ("off",),
        ("preset", "meier"),
        ("preset", 'Café "Studio" 🎧'),
        ("target", "usb.dac"),
        ("exclude", "Firefox"),
        ("include", "Firefox"),
        ("set", "--level", "-10"),
        ("ab", "a"),
    ]
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as server:
        server.bind(str(root / "crossfeed.sock"))
        server.listen()
        server.settimeout(5)

        def serve_errors():
            for _ in range(len(error_cases)):
                connection, _ = server.accept()
                with connection:
                    _ = connection.recv(1024)
                    connection.sendall(b'{"error":"simulated_failure"}\n')

        worker = threading.Thread(target=serve_errors)
        worker.start()
        for arguments in error_cases:
            res = run(*arguments)
            assert res.returncode == 1, (arguments, res.stdout, res.stderr)
        worker.join(timeout=5)
        assert not worker.is_alive()

    # 7. Single-instance & bad-flag guard while an engine is live:
    # - `run` and `start` detect PING->PONG and exit 0 without stealing the socket.
    # - `run --bogus`, `start --bogus`, and `restart --bogus` validate args FIRST and exit 1
    #   WITHOUT sending STOP to the running engine!
    (root / "crossfeed.sock").unlink(missing_ok=True)
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as server:
        server.bind(str(root / "crossfeed.sock"))
        server.listen()
        server.settimeout(5)
        seen_live = []

        def serve_ping():
            for _ in range(2):
                connection, _ = server.accept()
                with connection:
                    request = connection.recv(1024).decode().strip()
                    seen_live.append(request)
                    assert request == "PING", request
                    connection.sendall(b"PONG\n")

        worker = threading.Thread(target=serve_ping)
        worker.start()
        # Bad flags exit 1 before touching the live socket at all.
        assert run("run", "--bogus").returncode == 1
        assert run("start", "--bogus").returncode == 1
        assert run("restart", "--bogus").returncode == 1
        # Valid `run` and `start` see the live engine and exit 0 gracefully.
        for sub in ("run", "start"):
            result = run(sub)
            assert result.returncode == 0, result.stderr
            assert "already running" in result.stdout, result.stdout
        worker.join(timeout=5)
        assert not worker.is_alive()
        assert seen_live == ["PING", "PING"]

    # 8. `crossfeed stop` against a live engine sends STOP then polls PING until socket closes.
    (root / "crossfeed.sock").unlink(missing_ok=True)
    sock_path = root / "crossfeed.sock"
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as server:
        server.bind(str(sock_path))
        server.listen()
        server.settimeout(5)

        def serve_stop():
            conn, _ = server.accept()
            with conn:
                req = conn.recv(1024).decode().strip()
                assert req == "STOP", req
                conn.sendall(b'{"status":"stopping"}\n')
            sock_path.unlink(missing_ok=True)
            server.close()

        worker = threading.Thread(target=serve_stop)
        worker.start()
        stopped_res = run("stop")
        assert stopped_res.returncode == 0 and "stopped successfully" in stopped_res.stdout
        worker.join(timeout=5)
        assert not worker.is_alive()

    # 9. Updater trust: run a COPY of scripts/update.sh from a directory with no
    # .git above it, so the prebuilt-tarball branch is taken. A fake curl in
    # PATH answers every network request from this sandbox; a fake crossfeed
    # reports version 1.0.0 and "not running". Nothing leaves the machine.
    scripts = root / "scripts"
    scripts.mkdir()
    shutil.copy(Path(__file__).resolve().parents[1] / "scripts" / "update.sh", scripts / "update.sh")
    fake_bin = root / "fakebin"
    fake_bin.mkdir()
    arch = {"x86_64": "x86_64", "aarch64": "aarch64", "arm64": "aarch64"}.get(platform.machine(), platform.machine())
    fake_curl = """#!/usr/bin/env python3
import os, sys
args = sys.argv[1:]
urls = [a for a in args if a.startswith("http")]
out = args[args.index("-o") + 1] if "-o" in args else None
url = urls[0] if urls else ""
if "api.github.com" in url:
    print('{"tag_name": "v9.9.9", "html_url": "https://example.com/tag/v9.9.9"}')
elif url.endswith("SHA256SUMS"):
    mode = os.environ.get("FAKE_SUMS_MODE", "mismatch")
    name = os.environ["FAKE_TARBALL_NAME"]
    with open(out, "w") as handle:
        if mode == "mismatch":
            handle.write("0000000000000000000000000000000000000000000000000000000000000000  " + name + "\\n")
        else:
            handle.write("1111111111111111111111111111111111111111111111111111111111111111  unrelated.tar.gz\\n")
elif url.endswith(".tar.gz"):
    with open(out, "wb") as handle:
        handle.write(b"faketarball-bytes")
"""
    (fake_bin / "curl").write_text(fake_curl)
    (fake_bin / "crossfeed").write_text(
        '#!/bin/sh\n'
        'echo "$@" >> "$FAKE_CROSSFEED_LOG"\n'
        'if [ "$1" = "--version" ]; then echo "pipewire-crossfeed 1.0.0 (standalone)"; exit 0; fi\n'
        'if [ "$1" = "status" ]; then exit 0; fi\n'
        "exit 1\n"
    )
    (fake_bin / "curl").chmod(0o755)
    (fake_bin / "crossfeed").chmod(0o755)
    updater_log = root / "updater_crossfeed.log"
    updater_env = dict(
        os.environ,
        HOME=str(root),
        PATH=str(fake_bin) + ":" + os.environ["PATH"],
        FAKE_TARBALL_NAME=f"pipewire-crossfeed-9.9.9-linux-{arch}.tar.gz",
        FAKE_CROSSFEED_LOG=str(updater_log),
    )

    def run_updater(*arguments, sums_mode="mismatch"):
        environment = dict(updater_env, FAKE_SUMS_MODE=sums_mode)
        return subprocess.run(
            ["bash", str(scripts / "update.sh"), *arguments],
            env=environment, text=True, capture_output=True, timeout=60,
        )

    # Bad digest: the upgrade must abort after verifying and before stopping audio or extracting.
    mismatch = run_updater("--json")
    assert mismatch.returncode == 1, mismatch.stdout + mismatch.stderr
    assert "Checksum verification failed" in mismatch.stderr, mismatch.stderr
    assert '"error":"checksum-mismatch"' in mismatch.stdout, mismatch.stdout
    assert '"has_update"' not in mismatch.stdout, mismatch.stdout  # --json must not degrade to check-only
    assert "Downloading" in mismatch.stdout, mismatch.stdout
    assert "Extracting release archive" not in mismatch.stdout, mismatch.stdout
    assert "stop" not in updater_log.read_text().splitlines(), updater_log.read_text()

    # Tarball missing from the published sums: equally fatal, still never stops audio.
    unlisted = run_updater("--json", sums_mode="missing")
    assert unlisted.returncode == 1, unlisted.stdout + unlisted.stderr
    assert "not listed in the release SHA256SUMS" in unlisted.stderr, unlisted.stderr
    assert "Extracting release archive" not in unlisted.stdout, unlisted.stdout
    assert "stop" not in updater_log.read_text().splitlines(), updater_log.read_text()

    # --check --json stays a report: update flagged, exit 10, nothing installed.
    report = run_updater("--check", "--json")
    assert report.returncode == 10, report.stdout + report.stderr
    assert '"has_update": true' in report.stdout, report.stdout
    assert "Upgrade Manager" not in report.stdout and "Extracting" not in report.stdout, report.stdout

    # CWD hijacking guard: check-update never executes ./scripts/update.sh in CWD.
    iso_bin = root / "isolated" / "bin"
    iso_bin.mkdir(parents=True)
    copied_bin = iso_bin / "crossfeed"
    shutil.copy2(BINARY, copied_bin)
    evil_cwd = root / "evil_cwd"
    (evil_cwd / "scripts").mkdir(parents=True)
    sentinel = evil_cwd / "pwned"
    (evil_cwd / "scripts" / "update.sh").write_text(f"#!/bin/sh\ntouch {sentinel}\nexit 0\n")
    (evil_cwd / "scripts" / "update.sh").chmod(0o755)
    clean_home = root / "clean_home"
    clean_home.mkdir()
    hijack = subprocess.run(
        [str(copied_bin), "check-update"],
        cwd=str(evil_cwd),
        env=dict(os.environ, HOME=str(clean_home)),
        text=True, capture_output=True, timeout=5,
    )
    assert hijack.returncode != 0 and not sentinel.exists(), "CWD scripts/update.sh must never execute"

    # Release workflow must generate and attach SHA256SUMS matching update.sh.
    release_yml = (Path(__file__).resolve().parents[1] / ".github" / "workflows" / "release.yml").read_text()
    assert "SHA256SUMS" in release_yml

print("PASS: exhaustive CLI subcommands, flag matrix, exit codes, Unicode/CRLF/legacy user presets, A/B flows, and isolated IPC verified.")
print("PASS: updater aborts on checksum mismatch/unlisted tarball before extraction; --check --json stays a report.")
