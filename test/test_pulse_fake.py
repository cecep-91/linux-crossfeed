"""Assert the Pulse backend only ever moves streams it actually captured.

The C++ driver calls the production load/unload helpers with a stateful fake
pactl on PATH; no PulseAudio-compatible server is contacted.
"""
import fcntl
import json
import os
from pathlib import Path
import select
import subprocess
import sys
import tempfile
from contextlib import contextmanager

DRIVER = Path(os.environ.get("CROSSFEED_PULSE_DRIVER", Path(__file__).resolve().parents[1] / "bin/test_pulse_routing"))

STUB = r'''import fcntl, json, os, sys
from pathlib import Path
root = Path(os.environ["CROSSFEED_PULSE_FAKE"])
with (root / "lock").open("a") as lock:
    fcntl.flock(lock, fcntl.LOCK_EX)
    state = json.loads((root / "state.json").read_text())
    args = sys.argv[1:]
    state["calls"].append(["pactl"] + args)
    if args[:3] == ["list", "short", "modules"]:
        for index, module in enumerate(state["modules"]): print(f"{index}\t{module}\targ")
    elif args[:1] == ["load-module"]:
        state["modules"].append(" ".join(args[1:]))
        print(len(state["modules"]) - 1)
    elif args[:3] == ["list", "short", "sinks"]:
        for index, name in state["sinks"]: print(f"{index}\t{name}\tmodule\tfloat32le 2ch 48000Hz\tRUNNING")
    elif args[:3] == ["list", "short", "sink-inputs"]:
        for entry in state["sink_inputs"]: print(f"{entry[0]}\t{entry[1]}\tprotocol\tfloat32le 2ch 48000Hz\tRUNNING")
    elif args[:1] == ["move-sink-input"]:
        moved = {name for index, name in state["sinks"] if name == args[2] or str(index) == args[2]}
        if not moved: sys.exit(1)
        for entry in state["sink_inputs"]:
            if str(entry[0]) == args[1]: entry[1] = moved.pop()
    elif args[:1] == ["unload-module"]:
        try: state["modules"].pop(int(args[1]))
        except (IndexError, ValueError): sys.exit(1)
    elif args[:1] != ["set-default-sink"]:
        raise AssertionError(args)
    (root / "state.json").write_text(json.dumps(state))
    sys.exit(0)
'''

CF, EE, SPEAKERS = 5, 7, 3
SINKS = [[CF, "crossfeed"], [EE, "easyeffects_sink"], [SPEAKERS, "analog.speakers"]]


def calls(state, prefix):
    # Recorded calls carry a leading "pactl" element; compare and return args only.
    return [call[1:] for call in state["calls"] if call[1:1 + len(prefix)] == list(prefix)]


@contextmanager
def session(sink_inputs, sinks=SINKS, modules=()):
    with tempfile.TemporaryDirectory(prefix="crossfeed-pulse-") as directory:
        root = Path(directory)
        (root / "state.json").write_text(json.dumps(
            {"sinks": sinks, "sink_inputs": sink_inputs, "modules": list(modules), "calls": []}))
        commands = root / "commands"
        commands.mkdir()
        path = commands / "pactl"
        path.write_text(f"#!{sys.executable}\n" + STUB)
        path.chmod(0o755)
        env = dict(os.environ, PATH=str(commands) + os.pathsep + os.environ["PATH"],
                   XDG_CONFIG_HOME=str(root), XDG_RUNTIME_DIR=str(root),
                   PULSE_SERVER="unix:" + str(root / "no-pulse"),
                   CROSSFEED_PULSE_FAKE=str(root))
        process = subprocess.Popen([str(DRIVER)], env=env, stdin=subprocess.PIPE,
                                   stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)

        def command(value):
            process.stdin.write(value + "\n")
            process.stdin.flush()
            assert select.select([process.stdout], [], [], 10)[0], "Driver step timed out"
            line = process.stdout.readline().rstrip("\n")
            assert line, f"Driver exited: {process.poll()}"
            return line

        def state():
            with (root / "lock").open("a") as lock:
                fcntl.flock(lock, fcntl.LOCK_EX)
                return json.loads((root / "state.json").read_text())

        try:
            yield command, state
        finally:
            if process.poll() is None:
                process.stdin.write("QUIT\n")
                process.stdin.flush()
            assert process.wait(timeout=10) == 0


# Load: only the foreign stream (100 on speakers) migrates; the one already on
# crossfeed (101) and the EasyEffects one (102) must not be touched.
with session([[100, SPEAKERS], [101, CF], [102, EE]]) as (command, state):
    assert command("PRIME analog.speakers analog.speakers") == "ok"
    assert command("LOAD") == "loaded"
    moved = calls(state(), ["move-sink-input"])
    assert [m[1] for m in moved] == ["100"], moved
    assert moved[0][2] == "crossfeed", moved
    assert calls(state(), ["set-default-sink"]) == [["set-default-sink", "crossfeed"]]
    # Unload: only the captured stream (101) returns to the restore sink.
    assert command("UNLOAD") == "unloaded"
    moved = calls(state(), ["move-sink-input"])
    assert [m[1] for m in moved] == ["100", "101"], moved
    assert moved[1][2] == "analog.speakers", moved
    assert ["set-default-sink", "analog.speakers"] in calls(state(), ["set-default-sink"])
    assert calls(state(), ["unload-module"]), "module unloaded exactly once"

# Module already present: nothing loads and no stream is moved by step 1.
with session([], modules=["module-null-sink sink_name=crossfeed sink_properties=x"]) as (command, state):
    assert command("LOAD") == "loaded"
    assert calls(state(), ["load-module"]) == []
    assert calls(state(), ["move-sink-input"]) == []

# Crossfeed sink not listed (lookup fails): move nothing, still succeed.
with session([[100, SPEAKERS]], sinks=[[SPEAKERS, "analog.speakers"]]) as (command, state):
    assert command("PRIME analog.speakers analog.speakers") == "ok"
    assert command("LOAD") == "loaded"
    assert calls(state(), ["move-sink-input"]) == []
    assert command("UNLOAD") == "unloaded"
    assert calls(state(), ["move-sink-input"]) == []

# Empty inputs at load and unload: no moves, default still restored.
with session([]) as (command, state):
    assert command("PRIME analog.speakers analog.speakers") == "ok"
    assert command("LOAD") == "loaded"
    assert command("UNLOAD") == "unloaded"
    assert calls(state(), ["move-sink-input"]) == []
    assert ["set-default-sink", "analog.speakers"] in calls(state(), ["set-default-sink"])

# Hostile original default sink name must never be interpolated into unload shell commands.
with session([[100, SPEAKERS], [101, CF]]) as (command, state):
    assert command("PRIME foo$(id) analog.speakers") == "ok"
    assert command("LOAD") == "loaded"
    assert command("UNLOAD") == "unloaded"
    assert calls(state(), ["set-default-sink"]) == [["set-default-sink", "crossfeed"]]
    assert [m[1] for m in calls(state(), ["move-sink-input"])] == ["100"]

# Unrelated module `sink_name=crossfeed_other` and sink `usb.crossfeed.dac` must NOT
# collide with exact `crossfeed` module/sink matching.
ALT_SINKS = [[2, "usb.crossfeed.dac"], [CF, "crossfeed"], [SPEAKERS, "analog.speakers"]]
with session([[100, 2], [101, CF]], sinks=ALT_SINKS,
             modules=["module-null-sink sink_name=crossfeed_other"]) as (command, state):
    assert command("PRIME analog.speakers analog.speakers") == "ok"
    assert command("LOAD") == "loaded"
    assert len(calls(state(), ["load-module"])) == 1
    moved = calls(state(), ["move-sink-input"])
    assert [m[1] for m in moved] == ["100"], moved
    assert command("UNLOAD") == "unloaded"
    moved = calls(state(), ["move-sink-input"])
    assert [m[1] for m in moved] == ["100", "101"], moved
    assert moved[1][2] == "analog.speakers"
    assert len(calls(state(), ["unload-module"])) == 1

print("PASS: Pulse load/unload only moves streams on the crossfeed sink; hostile sink names are never passed to shell.")
