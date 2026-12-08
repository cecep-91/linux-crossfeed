"""Exercise native hotplug recovery using only a stateful fake audio graph.

The C++ driver calls the production routing code but never initializes PipeWire.
Both commands are stubs; runtime/config/server addresses are private as well.
"""
import fcntl
import json
import os
from pathlib import Path
import select
import subprocess
import sys
import tempfile
import time
from contextlib import contextmanager

DRIVER = Path(os.environ.get("CROSSFEED_ROUTING_DRIVER", Path(__file__).resolve().parents[1] / "bin/test_pipewire_routing"))
STUB = r'''import fcntl, json, os, sys
from pathlib import Path
root = Path(os.environ["CROSSFEED_ROUTING_FAKE"])
with (root / "lock").open("a") as lock:
    fcntl.flock(lock, fcntl.LOCK_EX)
    state = json.loads((root / "state.json").read_text())
    args = sys.argv[1:]
    command = Path(sys.argv[0]).name
    state["calls"].append([command] + args)
    FIXED_OUT = ["crossfeed:monitor_FL", "crossfeed:monitor_FR", "crossfeed-dsp:out_FL",
                 "crossfeed-dsp:out_FR", "player:out_FL", "player:out_FR"]
    FIXED_IN = ["crossfeed:playback_FL", "crossfeed:playback_FR", "crossfeed-dsp:in_FL", "crossfeed-dsp:in_FR"]
    outputs = set(FIXED_OUT)
    inputs = set(FIXED_IN)
    for sink, ports in state["sinks"].items():
        for port in ports:
            outputs.add(sink + ":" + port)
            inputs.add(sink + ":" + port)
    code = 0
    if command == "pw-dump":
        state["discoveries"] += 1
        if state.get("graph_failure") or state.get("discovery_failure"):
            code = 1
        elif state.get("fixture"):
            print(Path(state["fixture"]).read_text())
        else:
            dump = []
            nodes = {}
            ports_by_name = {}
            def emit_node(name):
                if name not in nodes:
                    media = "Audio/DSP" if name == "crossfeed-dsp" else "Audio/Sink"
                    nodes[name] = len(nodes) + 100
                    dump.append({"id": nodes[name], "type": "PipeWire:Interface:Node",
                                 "info": {"props": {"node.name": name, "media.class": media}}})
                return nodes[name]
            def emit_port(node_name, port_name, direction):
                emit_node(node_name)
                pid = len(ports_by_name) + 500
                ports_by_name[(node_name, port_name)] = pid
                dump.append({"id": pid, "type": "PipeWire:Interface:Port",
                             "info": {"props": {"node.id": nodes[node_name], "port.name": port_name,
                                                "port.direction": direction}}})
            for p in ("playback_FL", "playback_FR"): emit_port("crossfeed", p, "in")
            for p in ("monitor_FL", "monitor_FR"): emit_port("crossfeed", p, "out")
            for p in ("in_FL", "in_FR"): emit_port("crossfeed-dsp", p, "in")
            for p in ("out_FL", "out_FR"): emit_port("crossfeed-dsp", p, "out")
            for p in ("out_FL", "out_FR"): emit_port("player", p, "out")
            for sink, ps in state["sinks"].items():
                for p in ps: emit_port(sink, p, "in")  # Real device sinks consume playback ports.
            for stream_name, ps in state.get("stream_nodes", {}).items():
                nodes[stream_name] = len(nodes) + 300
                dump.append({"id": nodes[stream_name], "type": "PipeWire:Interface:Node",
                             "info": {"props": {"node.name": stream_name,
                                                "media.class": "Stream/Output/Audio",
                                                "application.name": stream_name}}})
                for p, direction in ps:
                    pid = len(ports_by_name) + 700
                    ports_by_name[(stream_name, p)] = pid
                    dump.append({"id": pid, "type": "PipeWire:Interface:Port",
                                 "info": {"props": {"node.id": nodes[stream_name],
                                                    "port.name": p,
                                                    "port.direction": direction}}})
            if state.get("inject_missing_ids"):
                dump.append({"type": "PipeWire:Interface:Node",
                             "info": {"props": {"node.name": "ghost.sink", "media.class": "Audio/Sink"}}})
                dump.append({"type": "PipeWire:Interface:Port",
                             "info": {"props": {"port.name": "playback_FL", "port.direction": "in"}}})
                dump.append({"type": "PipeWire:Interface:Link",
                             "info": {"output-node-id": -1, "input-node-id": -1}})
            for source, target in [l for l in state["links"] if l[0] in outputs and l[1] in inputs]:
                sn, sp = source.rsplit(":", 1)
                tn, tp = target.rsplit(":", 1)
                dump.append({"id": len(dump) + 900, "type": "PipeWire:Interface:Link",
                             "info": {"output-node-id": nodes[sn], "output-port-id": ports_by_name[(sn, sp)],
                                      "input-node-id": nodes[tn], "input-port-id": ports_by_name[(tn, tp)]}})
            meta_val = json.dumps({"name": state["default"]}) if state.get("string_json_meta") else {"name": state["default"]}
            dump.append({"id": 990, "type": "PipeWire:Interface:Metadata",
                         "info": {"metadata": [{"key": "default.audio.sink",
                                                "value": meta_val}]}})
            if state.get("reverse_dump"):
                dump.reverse()
            print(json.dumps(dump))
    elif command == "pw-link":
        if args[:1] == ["-d"]:
            link = args[1:]
            if link in state["links"]: state["links"].remove(link)
            else: code = 1
        elif len(args) == 2:
            if args[0] not in outputs or args[1] not in inputs: code = 1
            elif state.get("fail_destination") == args[1]:
                state.pop("fail_destination")
                code = 1
            elif args in state["links"]: code = 1  # Match EEXIST; healthy routes must be observed, not recreated.
            else: state["links"].append(args)
        else: raise AssertionError(args)
    elif command == "pactl":
        if args == ["-f", "json", "list", "sink-inputs"]:
            print(json.dumps([{"index": e[0], "sink": e[1],
                               "properties": {"application.name": e[2], "node.name": e[2]}}
                              for e in state["sink_inputs"]]))
        elif args[:1] == ["move-sink-input"]:
            target = 99 if args[2] == "crossfeed" else None
            if target is None:
                for index, name in enumerate(state["sinks"]):
                    if name == args[2]:
                        target = index
                        break
            if target is not None:
                for e in state["sink_inputs"]:
                    if str(e[0]) == args[1]:
                        e[1] = target
                        break
        elif args[:1] == ["set-default-sink"]: state["default"] = args[1]
        elif args == ["list", "short", "sinks"]:
            print("99\tcrossfeed\tfake\tfloat32le 2ch 48000Hz\tRUNNING")
            for idx, name in state.get("extra_sinks", []):
                print(str(idx) + "\t" + name + "\tfake\tfloat32le 2ch 48000Hz\tRUNNING")
            for index, sink in enumerate(state["sinks"]): print(str(index) + "\t" + sink + "\tfake\tfloat32le 2ch 48000Hz\tRUNNING")
        elif args == ["list", "short", "sink-inputs"]: pass
        elif args[:1] == ["move-sink-input"]: pass
        else: raise AssertionError(args)
    else: raise AssertionError(command)
    state["links"] = [link for link in state["links"] if link[0] in outputs and link[1] in inputs]
    (root / "state.json").write_text(json.dumps(state))
    sys.exit(code)
'''

STEREO = ["playback_FL", "playback_FR"]
SPEAKER = "analog.speaker"
DAC = "usb.dac"


class Graph:
    def __init__(self, root):
        self.root = root
        self.write(sinks={SPEAKER: STEREO, DAC: STEREO}, default=DAC, links=[], calls=[], discoveries=0,
                   sink_inputs=[[100, 0, "Firefox"], [101, 0, "mpv"]])

    def write(self, **changes):
        with (self.root / "lock").open("a") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            path = self.root / "state.json"
            state = json.loads(path.read_text()) if path.exists() else {}
            state.update(changes)
            path.write_text(json.dumps(state))

    def read(self):
        with (self.root / "lock").open("a") as lock:
            fcntl.flock(lock, fcntl.LOCK_EX)
            return json.loads((self.root / "state.json").read_text())

    def linked(self, sink, ports=STEREO):
        links = self.read()["links"]
        return all(["crossfeed-dsp:out_" + channel, sink + ":" + port] in links
                   for channel, port in zip(("FL", "FR"), ports))


@contextmanager
def session(loop=False):
    with tempfile.TemporaryDirectory(prefix="crossfeed-hotplug-") as directory:
        root = Path(directory)
        graph = Graph(root)
        commands = root / "commands"
        commands.mkdir()
        for name in ("pactl", "pw-link", "pw-dump"):
            path = commands / name
            path.write_text(f"#!{sys.executable}\n" + STUB)
            path.chmod(0o755)
        runtime = root / "runtime"
        runtime.mkdir(mode=0o700)
        env = dict(os.environ, PATH=str(commands) + os.pathsep + os.environ["PATH"],
                   XDG_RUNTIME_DIR=str(runtime), PIPEWIRE_RUNTIME_DIR=str(runtime),
                   PIPEWIRE_REMOTE="unreachable-hotplug-test", PULSE_SERVER="unix:" + str(runtime / "no-pulse"),
                   XDG_CONFIG_HOME=str(root), CROSSFEED_ROUTING_FAKE=str(root))
        process = subprocess.Popen([str(DRIVER)] + (["--loop"] if loop else []), env=env,
                                   stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True)

        def command(value="STEP"):
            process.stdin.write(value + "\n")
            process.stdin.flush()
            assert select.select([process.stdout], [], [], 10)[0], "Routing step timed out"
            line = process.stdout.readline().rstrip("\n")
            assert line, f"Driver exited: {process.poll()}"
            return line.split("\t")

        try:
            yield graph, command
        finally:
            if process.poll() is None:
                process.stdin.write("QUIT\n")
                process.stdin.flush()
            assert process.wait(timeout=10) == 0


def ready(command, sink):
    result = command()
    assert result[1:3] == ["ready", sink], result


def default_set_count(state):
    return sum(1 for call in state["calls"] if call[:2] == ["pactl", "set-default-sink"])


with session() as (graph, command):
    ready(command, DAC)
    assert graph.linked(DAC)
    for _ in range(16): ready(command, DAC)
    # A user moving the system default is an opt-out, never something to claw back.
    baseline = default_set_count(graph.read())
    graph.write(default=SPEAKER)  # Same sinks and links; only the default moves.
    result = command()
    assert result[1:3] == ["user_default", DAC], result
    assert graph.linked(DAC)
    for _ in range(4):
        assert command()[1] == "user_default"
    assert default_set_count(graph.read()) == baseline  # No re-set, ever.
    graph.write(default="crossfeed")  # The opt-out clears when crossfeed returns.
    ready(command, DAC)
    assert default_set_count(graph.read()) == baseline
    graph.write(sinks={SPEAKER: STEREO}, default=SPEAKER)
    ready(command, SPEAKER)
    # A remembered DAC wins over the temporary physical default on return.
    graph.write(sinks={SPEAKER: STEREO, DAC: STEREO}, default=SPEAKER)
    ready(command, DAC)
    assert graph.linked(DAC) and not graph.linked(SPEAKER)
    # Same sink name, new ports (e.g. a USB profile switch).
    ports = ["playback_AUX0", "playback_AUX1"]
    graph.write(sinks={SPEAKER: STEREO, DAC: ports})
    ready(command, DAC)
    assert graph.linked(DAC, ports)
    # Repair a single lost channel on an otherwise unchanged sink.
    state = graph.read()
    graph.write(links=[link for link in state["links"] if link != ["crossfeed-dsp:out_FR", DAC + ":playback_AUX1"]])
    ready(command, DAC)
    assert graph.linked(DAC, ports)
    # Query failures leave established routing intact and retry automatically.
    graph.write(discovery_failure=True)
    assert command()[1] == "reconnecting"
    assert graph.linked(DAC, ports)
    graph.write(discovery_failure=False, graph_failure=True)
    assert command()[1] == "reconnecting"
    graph.write(graph_failure=False)
    ready(command, DAC)
    assert command("TARGET crossfeed")[0] == "error"
    assert command("TARGET crossfeed-dsp")[0] == "error"
    # Prefer named stereo channels if a device also exposes auxiliary ports.
    graph.write(sinks={DAC: STEREO + ["playback_AUX0", "playback_AUX1"]})
    ready(command, DAC)
    assert graph.linked(DAC)
    assert not graph.linked(DAC, ["playback_AUX0", "playback_AUX1"])

with session() as (graph, command):
    assert command("TARGET " + DAC)[0] == "ok"
    ready(command, DAC)
    graph.write(sinks={SPEAKER: STEREO}, default=SPEAKER)
    assert command()[1] == "waiting"
    assert not graph.linked(SPEAKER) # Explicit selection never falls back to speakers.
    graph.write(sinks={SPEAKER: STEREO, DAC: ["playback_FL"]})
    assert command()[1] == "waiting" # Wait until both channels register.
    graph.write(sinks={SPEAKER: STEREO, DAC: STEREO})
    ready(command, DAC)
    assert graph.linked(DAC)
    # Manual target changes only publish; the worker applies them.
    previous = graph.read()["calls"]
    assert command("TARGET " + SPEAKER)[3] == SPEAKER
    assert graph.read()["calls"] == previous
    ready(command, SPEAKER)

with session() as (graph, command):
    graph.write(sinks={}, default="crossfeed")
    assert command()[1] == "waiting"
    assert not any(call[1:2] == ["set-default-sink"] for call in graph.read()["calls"])
    graph.write(sinks={DAC: STEREO}, fail_destination=DAC + ":playback_FR")
    assert command()[1] == "reconnecting"
    assert not graph.linked(DAC)
    assert not any(call[1:2] == ["set-default-sink"] for call in graph.read()["calls"])
    ready(command, DAC)
    assert graph.linked(DAC)

with session() as (graph, command):
    ready(command, DAC)
    graph.write(sinks={}, default="crossfeed")
    assert command()[1] == "waiting"
    graph.write(sinks={SPEAKER: STEREO, DAC: STEREO}, default=SPEAKER)
    ready(command, DAC)

with session() as (graph, command):
    graph.write(sinks={SPEAKER: STEREO}, default=SPEAKER)
    ready(command, SPEAKER)
    graph.write(sinks={SPEAKER: STEREO, DAC: STEREO}, fail_destination=DAC + ":playback_FR")
    result = command()
    assert result[1:3] == ["reconnecting", SPEAKER], result
    assert graph.linked(SPEAKER) and not graph.linked(DAC)
    ready(command, DAC)
    assert not graph.linked(SPEAKER)
    # Moving the default away is an opt-out, not a re-target: DAC stays served,
    # the default is never clawed back, and the state says so.
    graph.write(default=SPEAKER)
    result = command()
    assert result[1:3] == ["user_default", DAC], result
    command("TARGET " + SPEAKER)
    for _ in range(4): ready(command, SPEAKER)
    command("TARGET auto")
    # Without clawing the default back, auto now follows the user's chosen
    # default instead of resurrecting the previous DAC.
    ready(command, SPEAKER)


# Per-application exclusions: case-insensitive exact match never moves into
# crossfeed, and an excluded input already inside is returned to the target.
with session() as (graph, command):
    command("EXCLUDE firefox")
    ready(command, DAC)  # Activation: mpv moves in, Firefox does not.
    state = graph.read()
    firefox = next(e for e in state["sink_inputs"] if e[2] == "Firefox")
    mpv = next(e for e in state["sink_inputs"] if e[2] == "mpv")
    cf_index = 99  # The stub lists crossfeed at index 99.
    dac_index = next(i for i, n in enumerate(state["sinks"]) if n == DAC)
    assert firefox[1] != cf_index, firefox  # Never moved in.
    assert mpv[1] == cf_index, mpv          # Unrelated app processed.
    # Pre-move Firefox onto crossfeed manually; the next pass releases it.
    firefox[1] = cf_index
    graph.write(sink_inputs=state["sink_inputs"])
    command("STEP")
    state = graph.read()
    firefox = next(e for e in state["sink_inputs"] if e[2] == "Firefox")
    assert firefox[1] == dac_index, firefox  # Released back to the target.
    command("INCLUDE firefox")
    command("STEP")
    state = graph.read()
    firefox = next(e for e in state["sink_inputs"] if e[2] == "Firefox")
    assert firefox[1] == cf_index, firefox  # Included again on the next pass.

# Excluded apps alongside EasyEffects never hijack EasyEffects streams, and
# policy updates wake/defer routing to the worker without inline pactl calls.
with session() as (graph, command):
    ee_index = 88
    graph.write(extra_sinks=[[ee_index, "easyeffects_sink"]],
                sink_inputs=[[100, 0, "Firefox"], [101, 0, "mpv"], [102, ee_index, "Spotify"]])
    before_calls = len(graph.read()["calls"])
    command("EXCLUDE firefox")
    assert len(graph.read()["calls"]) == before_calls  # No synchronous pactl on control call.
    ready(command, DAC)
    state = graph.read()
    spotify = next(e for e in state["sink_inputs"] if e[2] == "Spotify")
    assert spotify[1] == ee_index, spotify
    # Put Firefox on crossfeed manually so steady-state exclusion recovery runs.
    state["sink_inputs"][0][1] = 99
    graph.write(sink_inputs=state["sink_inputs"])
    command("STEP")
    state = graph.read()
    spotify = next(e for e in state["sink_inputs"] if e[2] == "Spotify")
    firefox = next(e for e in state["sink_inputs"] if e[2] == "Firefox")
    assert spotify[1] == ee_index, spotify
    assert firefox[1] != 99, firefox
    # Toggling policy after activation triggers no pactl calls before STEP and
    # continues preserving EasyEffects once STEP runs.
    before_calls = len(graph.read()["calls"])
    command("INCLUDE firefox")
    assert len(graph.read()["calls"]) == before_calls
    command("STEP")
    state = graph.read()
    spotify = next(e for e in state["sink_inputs"] if e[2] == "Spotify")
    firefox = next(e for e in state["sink_inputs"] if e[2] == "Firefox")
    assert spotify[1] == ee_index, spotify
    assert firefox[1] == 99, firefox

# Original desktop default sink is preserved across hotplug switches and restored on unload.
with session() as (graph, command):
    HEADPHONE = "analog.headphone"
    graph.write(sinks={SPEAKER: STEREO, DAC: STEREO}, default=SPEAKER)
    ready(command, SPEAKER)
    graph.write(sinks={SPEAKER: STEREO, DAC: STEREO, HEADPHONE: STEREO})
    ready(command, HEADPHONE)
    command("UNLOAD")
    assert graph.read()["default"] == SPEAKER, graph.read()

# Out-of-order pw-dump (Links and Ports emitted before Nodes/Metadata) still routes cleanly.
with session() as (graph, command):
    graph.write(reverse_dump=True)
    ready(command, DAC)
    assert graph.linked(DAC)

# A checked-in pw-dump fixture must drive the real parser end to end, and a
# steady graph must issue exactly one discovery call and nothing else per pass.
with session() as (graph, command):
    graph.write(fixture=str(Path(__file__).resolve().parent / "fixtures" / "pw-dump.json"))
    ready(command, DAC)
    assert graph.linked(DAC)
    graph.write(fixture="")  # Live dumps from here; the fixture world is frozen.
    marker = len(graph.read()["calls"])
    for _ in range(5): ready(command, DAC)
    fresh = graph.read()["calls"][marker:]
    assert all(call == ["pw-dump"] for call in fresh), fresh  # No redundant mutations.

# A hostile node.name must never become a route or reach any command line:
# the parser only accepts the routing charset, so a fake default pointing at
# it falls back to the best valid sink instead of waiting on shell bait.
with session() as (graph, command):
    HOSTILE = 'x"; touch pwned'
    graph.write(sinks={SPEAKER: STEREO, DAC: STEREO, HOSTILE: STEREO}, default=HOSTILE)
    ready(command, DAC)
    assert graph.linked(DAC)
    calls = graph.read()["calls"]
    assert not any(HOSTILE in " ".join(call) for call in calls), calls
    assert not any(HOSTILE in " ".join(link) for link in graph.read()["links"])

# An explicit headphone output outranks a USB interface for crossfeed, and a
# bare "dp" token no longer penalizes names that merely contain the letters.
with session() as (graph, command):
    HEADPHONE = "analog.headphone"
    graph.write(sinks={SPEAKER: STEREO, DAC: STEREO}, default=SPEAKER)
    ready(command, SPEAKER)
    graph.write(sinks={SPEAKER: STEREO, DAC: STEREO, HEADPHONE: STEREO})
    ready(command, HEADPHONE)
    assert graph.linked(HEADPHONE) and not graph.linked(DAC)
    # A USB DAC keeps outranking analog speakers and Bluetooth-style names.
    graph.write(sinks={SPEAKER: STEREO, DAC: STEREO, HEADPHONE: STEREO, "bluez_sink.aa.bb": STEREO})
    ready(command, HEADPHONE)
    assert not graph.linked(DAC) and not graph.linked("bluez_sink.aa.bb")

# A Bluetooth device whose name also says "headset" must not stack both bonuses
# past the wired headphone jack: the codec re-encodes, so wired stays preferred.
with session() as (graph, command):
    HEADPHONE = "analog.headphone"
    BLUETOOTH_HEADSET = "bluez_sink.aa.bb.headset"
    graph.write(sinks={SPEAKER: STEREO, DAC: STEREO}, default=SPEAKER)
    ready(command, SPEAKER)
    graph.write(sinks={SPEAKER: STEREO, DAC: STEREO, HEADPHONE: STEREO, BLUETOOTH_HEADSET: STEREO})
    ready(command, HEADPHONE)
    assert graph.linked(HEADPHONE) and not graph.linked(BLUETOOTH_HEADSET)

# Kernel DisplayPort names like "dp1" keep the dp penalty: digits delimit the
# token, so a newcomer dp output cannot outrank an equally penalized hdmi one.
with session() as (graph, command):
    graph.write(sinks={"hdmi.tv": STEREO}, default="hdmi.tv")
    ready(command, "hdmi.tv")
    graph.write(sinks={"hdmi.tv": STEREO, "dp1": STEREO})
    ready(command, "hdmi.tv")
    assert not graph.linked("dp1")

# Spa:String:JSON default.audio.sink metadata, Stream/* nodes with playback_* ports,
# missing/negative object IDs, and physical sinks containing "crossfeed" substring.
with session() as (graph, command):
    SUB_DAC = "usb.crossfeed_edition.dac"
    graph.write(
        sinks={SPEAKER: STEREO, SUB_DAC: STEREO},
        default=SPEAKER,
        string_json_meta=True,
        inject_missing_ids=True,
        stream_nodes={"rogue.headphone": [["playback_FL", "in"], ["playback_FR", "in"]],
                      "out.headphone": [["playback_FL", "out"], ["playback_FR", "out"]]},
    )
    ready(command, SPEAKER)  # String-encoded JSON default sink honored; Stream/* never becomes a route.
    assert graph.linked(SPEAKER)
    assert command("TARGET " + SUB_DAC)[0] == "ok"
    ready(command, SUB_DAC)
    assert graph.linked(SUB_DAC)

# Run the actual background loop beyond the old saturated stable counter.
# This specifically prevents a regression to polling only at stable_count % 4.
with session(loop=True) as (graph, command):
    deadline = time.monotonic() + 25
    while graph.read()["discoveries"] < 13:
        assert time.monotonic() < deadline, "Stable routing stopped discovering devices"
        time.sleep(.1)
    assert command("STATUS")[1:3] == ["ready", DAC]
    graph.write(sinks={SPEAKER: STEREO}, default=SPEAKER)
    deadline = time.monotonic() + 5
    while command("STATUS")[1:3] != ["ready", SPEAKER]:
        assert time.monotonic() < deadline, "Fallback did not recover"
        time.sleep(.1)
    graph.write(sinks={SPEAKER: STEREO, DAC: STEREO})
    deadline = time.monotonic() + 5
    while command("STATUS")[1:3] != ["ready", DAC]:
        assert time.monotonic() < deadline, ("DAC did not return after a stable session", graph.read())
        time.sleep(.1)
    assert graph.linked(DAC)
    command("STRESS") # Publish requests while the worker and status readers run.

print("PASS: native hotplug after stable sessions, DAC return, explicit targets, staged/profile replug, stereo repair, failed links/queries, waiting startup and concurrent requests; no audio server used.")
