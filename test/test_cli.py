#!/usr/bin/env python3
"""Exercise listening CLI commands against an isolated fake engine, never live audio.

Also drives a copied scripts/update.sh through a fake GitHub (canned curl) so
the release-tarball upgrade path aborts on checksum mismatches offline."""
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
    (config / "presets.crossfeed").write_text(
        'CROSSFEED_PRESETS 1\n"Meier custom" -14 900 123 1600 -2 3500 0 -4\n'
    )

    def run(*arguments):
        return subprocess.run([str(BINARY), *arguments], env=env, text=True, capture_output=True, timeout=5)

    # systemd unit install/uninstall: file content pinned to the template.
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
    assert subprocess.run([str(BINARY), "install-service"], env=nested_env, text=True, capture_output=True, timeout=5).returncode == 0
    assert (nested_xdg / "systemd" / "user" / "crossfeed.service").exists()
    assert not (root / "systemd" / "user" / "crossfeed.service").exists()
    assert subprocess.run([str(BINARY), "uninstall-service"], env=nested_env, text=True, capture_output=True, timeout=5).returncode == 0

    listed = run("presets")
    assert listed.returncode == 0 and "Meier custom" in listed.stdout
    selected = run("preset", "Meier custom")
    assert selected.returncode == 0, selected.stderr
    state = json.loads((config / "state.json").read_text())
    assert state["level_db"] == -14 and state["preamp_db"] == -4
    assert state["delay_us"] == 0
    assert run("set", "--preamp", "nan").returncode != 0
    assert run("set", "--bogus", "1").returncode != 0
    assert run("run", "--bogus").returncode != 0
    assert run("start", "--bogus").returncode != 0
    assert run("ab", "store", "c").returncode != 0
    assert run("update", "--repo=evil").returncode != 0
    assert run("update", "https://evil.com").returncode != 0

    cases = [
        (("apps",), "APPS"),
        (("exclude", "Firefox"), "EXCLUDE Firefox"),
        (("exclude", "mirror-error"), "EXCLUDE mirror-error"),
        (("include", "Firefox"), "INCLUDE Firefox"),
        (("set", "--limiter", "1"), "SET limiter=1"),
        (("set", "--limiter", "0"), "SET limiter=0"),
        (("ab", "store", "a"), "AB STORE A"),
        (("ab", "store", "b"), "AB STORE B"),
        (("ab", "a"), "AB A"),
        (("ab", "b"), "AB B"),
        (("ab", "dry"), "AB DRY"),
        (("meters", "reset"), "METERS RESET"),
    ]
    requests = []
    # `set` also fetches STATUS after applying, so expect two connections for it.
    total_connections = sum(2 if arguments[0] == "set" else 1 for arguments, _ in cases)
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as server:
        server.bind(str(root / "crossfeed.sock"))
        server.listen()
        server.settimeout(5)

        def serve():
            for _ in range(total_connections):
                connection, _ = server.accept()
                with connection:
                    requests.append(connection.recv(1024).decode().strip())
                    connection.sendall(b'{"status":"running"}\n')

        worker = threading.Thread(target=serve)
        worker.start()
        for arguments, expected in cases:
            result = run(*arguments)
            assert result.returncode == 0, result.stderr
        worker.join(timeout=5)
        assert not worker.is_alive()
        expected_requests = []
        for arguments, expected in cases:
            expected_requests.append(expected)
            if arguments[0] == "set":
                expected_requests.append("STATUS")
        assert requests == expected_requests

    # Single-instance guard: a live engine answering PING stops a second
    # `run` before it touches the audio server or steals the socket.
    (root / "crossfeed.sock").unlink(missing_ok=True)
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as server:
        server.bind(str(root / "crossfeed.sock"))
        server.listen()
        server.settimeout(5)

        def serve_ping():
            for _ in range(2):
                connection, _ = server.accept()
                with connection:
                    request = connection.recv(1024).decode().strip()
                    assert request == "PING", request
                    connection.sendall(b"PONG\n")

        worker = threading.Thread(target=serve_ping)
        worker.start()
        for _ in range(2):
            result = run("run")
            assert result.returncode == 0, result.stderr
            assert "already running" in result.stdout, result.stdout
        worker.join(timeout=5)
        assert not worker.is_alive()

    # Updater trust: run a COPY of scripts/update.sh from a directory with no
    # .git above it, so the prebuilt-tarball branch is taken. A fake curl in
    # PATH answers every network request from this sandbox; a fake crossfeed
    # reports version 1.0.0 and "not running". Nothing leaves the machine.
    scripts = root / "scripts"
    scripts.mkdir()
    shutil.copy(Path(__file__).resolve().parents[1] / "scripts" / "update.sh", scripts / "update.sh")
    fake_bin = root / "fakebin"
    fake_bin.mkdir()
    arch = {"x86_64": "x86_64", "aarch64": "aarch64", "arm64": "aarch64"}.get(platform.machine(), platform.machine())
    fake_curl = f"""#!/usr/bin/env python3
import os, sys
args = sys.argv[1:]
urls = [a for a in args if a.startswith("http")]
out = args[args.index("-o") + 1] if "-o" in args else None
url = urls[0] if urls else ""
if "api.github.com" in url:
    print('{{"tag_name": "v9.9.9", "html_url": "https://example.com/tag/v9.9.9"}}')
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

print("PASS: saved-preset CLI recall, persistence, invalid input, listening commands use isolated IPC,")
print("PASS: updater aborts on checksum mismatch/unlisted tarball before extraction; --check --json stays a report.")
