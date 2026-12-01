<div align="center">
  <img src="data/crossfeed.svg" width="96" height="96" alt="Crossfeed logo" />
  <h1>Crossfeed</h1>
  <p><strong>Headphone crossfeed for Linux, with a native GTK interface and an interactive response graph.</strong></p>
  <p>
    <a href="https://github.com/cecep-91/linux-crossfeed/releases/latest"><img src="https://img.shields.io/github/v/release/cecep-91/linux-crossfeed?color=blue&label=Release" alt="Latest release" /></a>
    <a href="https://github.com/cecep-91/linux-crossfeed/actions/workflows/ci.yml"><img src="https://github.com/cecep-91/linux-crossfeed/actions/workflows/ci.yml/badge.svg?branch=development" alt="CI status" /></a>
    <img src="https://img.shields.io/badge/C%2B%2B-17-00599C?logo=c%2B%2B" alt="C++17" />
    <img src="https://img.shields.io/badge/Audio-PipeWire%20%7C%20PulseAudio%20%7C%20ALSA-informational" alt="Audio backends" />
    <a href="LICENSE"><img src="https://img.shields.io/badge/License-MIT-green" alt="MIT license" /></a>
  </p>
  <p><a href="#install">Install</a> · <a href="#using-the-gui">GUI</a> · <a href="#command-line">CLI</a> · <a href="#processing-and-presets">DSP and presets</a> · <a href="#development">Development</a></p>
</div>

Crossfeed blends a filtered portion of each stereo channel into the opposite ear, reducing extreme left/right separation in headphone listening. One C++17 executable provides the audio engine, GTK3 controls, tray menu, and CLI, with PipeWire, PulseAudio, and ALSA backends.

**Crossfeed** blends a filtered portion of each stereo channel into the opposite ear using an acoustic 1st-order complementary filter, reducing extreme left/right separation in headphone listening without hollowing out the center image. One C++17 executable provides the audio engine, GTK3 controls, tray menu, and CLI, with PipeWire, PulseAudio, and ALSA backends.

| Adwaita · light | Breeze · dark |
| --- | --- |
| [![Crossfeed with Adwaita, showing presets, the response graph, and tuning controls](data/screenshots/adwaita.png)](data/screenshots/adwaita.png) | [![Crossfeed with KDE's Breeze GTK theme in dark mode](data/screenshots/breeze-dark.png)](data/screenshots/breeze-dark.png) |

Actual screenshots in disconnected preview mode. The interface was checked with Adwaita and Breeze in light/dark variants, plus HighContrast. Fonts, controls, and colors follow the active GTK theme; KDE styling uses the installed Breeze GTK theme.

## Install

### Release packages

Download the package for your system from [GitHub Releases](https://github.com/cecep-91/linux-crossfeed/releases/latest). Release binaries are currently built for Linux **x86_64**. Run the appropriate command from the directory containing your download:

```sh
# Debian / Ubuntu
sudo apt install ./crossfeed_2.8.0-1_amd64.deb

# Fedora
sudo dnf install ./crossfeed-2.8.0-1.x86_64.rpm

# Void Linux: index the downloaded XBPS package as a local repository
xbps-rindex -a ./crossfeed-2.8.0_1.x86_64.xbps
sudo xbps-install -R . crossfeed
```

Packages install the binary under `/usr/bin`, along with a desktop launcher, icon, and license. On Fedora systems using rpm-ostree, the RPM can be layered with `rpm-ostree install ./crossfeed-2.8.0-1.x86_64.rpm`.

For a per-user installation, download and extract `pipewire-crossfeed-2.8.0-linux-x86_64.tar.gz`, then run `./install.sh` inside the extracted directory. It installs to `~/.local/bin` and `~/.local/share`; make sure `~/.local/bin` is on your shell's `PATH`. The user desktop launcher points directly to this installation, even if an older system package is also present.

The binary links to GTK3, Ayatana AppIndicator, and the audio-backend libraries; the tarball is not a static build. Native PipeWire routing also uses `pw-link` and `pactl`, including a reachable PulseAudio-compatible server to create the virtual sink.

### Build from source

You need a C++17 compiler, Make, pkg-config, and the development headers for the linked libraries.

| Distribution | Build dependencies |
| --- | --- |
| Void Linux | `sudo xbps-install -S base-devel pipewire-devel pulseaudio-devel alsa-lib-devel gtk+3-devel libayatana-appindicator-devel` |
| Debian / Ubuntu | `sudo apt install build-essential pkg-config libpipewire-0.3-dev libpulse-dev libasound2-dev libgtk-3-dev libayatana-appindicator3-dev` |
| Fedora | `sudo dnf install gcc-c++ make pkgconf-pkg-config pipewire-devel pulseaudio-libs-devel alsa-lib-devel gtk3-devel libayatana-appindicator-gtk3-devel` |
| Arch Linux | `sudo pacman -S --needed base-devel pipewire libpulse alsa-lib gtk3 libayatana-appindicator` |

```sh
git clone https://github.com/cecep-91/linux-crossfeed.git
cd linux-crossfeed
make -j"$(nproc)"
./install.sh
```

`./install.sh` performs a per-user installation without sudo. To remove it, run `./install.sh --uninstall` from a source checkout or extracted release. Saved preferences are preserved. For a system package, use your package manager to uninstall it.

## Quick start

```sh
crossfeed                   # Open the GUI; start the engine if needed
crossfeed gui --preview     # Explore the interface without touching audio
crossfeed preset meier      # Apply the Meier preset, or save it if stopped
crossfeed status            # Show engine settings and routing
```

Normal GUI/engine operation changes audio routing to feed the crossfeed processor. Preview mode starts no engine, contacts no engine IPC endpoint, creates no tray icon, and saves no settings. Its controls are interactive; close the preview window to exit. Before installing, use `./bin/crossfeed gui --preview` from the source directory.

## Using the GUI

- **Crossfeed switch:** turn crossfeed on or bypass to the original audio. Controls remain available while bypassed; shared preamp volume and safety limiting stay active on both paths.
- **Tune tab:** adjust **Blend** (`-30` to `-3 dB` DC channel separation), **Crossover** (`200` to `2000 Hz` low-pass rolloff), and optional **Extra Delay** (`0` to `500 µs`). Spin boxes provide numeric entry; double-click a slider or drag the crossover marker directly on the frequency response graph.
- **Presets tab:** choose **Jan Meier**, **Chu Moy**, **Bauer BS2B**, **Linkwitz**, **Studio 30°**, or **JM-1 Diffuse**, with non-destructive hover/focus response curve previews.
- **Saved tab:** save, recall, rename, duplicate, delete, import, or export `.crossfeed` presets (portable v3 format, backward-compatible with v1/v2 preset files).
- **Optional comparison tools:** enable **Menu → A/B Audition Tools** (hidden by default) to reveal Original / With Crossfeed toggling, session **A/B slots**, **Preamp** trim, the **Lookahead Limiter**, and **Input/Output Stereo Meters** (sample-peak + 24 dB/s envelope with clip holds and true-peak / GR readouts).
- **Output and buffer/quantum:** inspect the selected device, backend, negotiated rate, and block size. Block duration is not total audio latency.

Presets wrap and tuning controls move into one column on smaller windows. Scrolling over sliders or spin boxes scrolls the view instead of changing their values.

### Compare cleanly with A/B audition tools

1. Open the app menu (☰) and enable **A/B Audition Tools**. The card is hidden by default; this GUI-only preference is remembered in `gui.ini` beside engine settings. Preview mode keeps the choice temporary.
2. Choose **Original audio** or **With crossfeed**. Both share the configured **Preamp** and **Lookahead Limiter**, so level adjustments and bypass transitions remain click-free and comparable.
3. Expand **A / B Comparison Slots (Session)** to store **A** and **B** snapshots (including level, frequency, delay, preamp, and limiter) and switch seamlessly with `20 ms` crossfades.

![Optional comparison tools showing shared preamp and meters](data/screenshots/listening.png)

Because the complementary filter sums `D(z) + C(z) = 1`, `delay = 0 µs` produces a flat `0.00 dB` mono response across the entire spectrum, while the low-pass filter naturally provides realistic low-frequency interaural time delay (~255–345 µs at `100 Hz`) without adding mid-band comb notches.

Expand **Volume, Limiter & Meters** inside the optional card for **Preamp** (`-12` to `+12 dB`), **Safety Limiter**, and L/R peak/envelope meters with clip holds until **Reset Peaks**. Both inter-sample true peak (`4x` Catmull-Rom) and block sample peak are monitored continuously.

User presets include filter settings, preamp, and limiter state, and are stored in `presets.crossfeed` beside `state.json`. Export writes the selected preset; import validates the complete file and deduplicates names. The portable text format is limited to 128 presets and 64 KiB and saved atomically. Preview-mode presets are temporary and import/export is disabled.

### Reading the graph

| Trace | Meaning |
| --- | --- |
| **Solid — Mono (L + R)** | Direct + crossfeed: the response to identical left and right inputs (`0.00 dB` flat at `delay = 0 µs`) |
| **Dashed — Side (L − R)** | Direct − crossfeed: the response to opposite-polarity left and right inputs (crossfeed narrowing at low frequencies) |

The graph is a **calculated steady-state filter response**, not a live spectrum analyzer. It updates with sliders, presets, delay, bypass, preamp, and reported sample rate, using the DSP's exact 1st-order coefficients and fractional delay model. Dry/bypass displays a flat response at the active preamp gain. At lower sample rates, the graph stops below Nyquist.

### Keyboard and tray controls

| Shortcut | Action |
| --- | --- |
| `Ctrl+B` | Toggle bypass |
| `Ctrl+1` … `Ctrl+6` | Select a preset |
| `Ctrl+R` | Reset to defaults |
| `Esc` / `Ctrl+W` | Hide the normal GUI window; exit in preview mode |
| `Ctrl+Q` | Quit the GUI and request engine shutdown |

In normal mode, closing the window hides it while the engine continues running. Open Crossfeed again to show it. Where the desktop supports tray indicators, the tray menu also provides bypass, presets, engine start/stop, and Quit.

## Command line

The same executable provides engine control without opening the GUI:

```sh
# Engine and status
crossfeed start
crossfeed status --json
crossfeed stop
crossfeed restart

# Bypass
crossfeed toggle
crossfeed on
crossfeed off

# Presets and tuning
crossfeed presets
crossfeed preset meier
crossfeed set --level -9.5 --freq 650 --delay 0
crossfeed set --preamp -3 --limiter 1
crossfeed preset "My preset"  # Exact name from the saved preset library

# Optional A/B listening (engine must be running)
crossfeed ab store a
crossfeed preset chumoy
crossfeed ab store b
crossfeed status --json      # Includes A/B slots and peak holds
crossfeed ab a
crossfeed ab b
crossfeed ab dry             # Follows active preamp and limiter setting
crossfeed meters reset

# Offline computation benchmark and command reference
crossfeed bench
crossfeed help
```

To run in the foreground, stop any background engine first, then use `crossfeed run --backend pipewire`. Backend choices are `auto`, `pipewire`, `pulse`, and `alsa` (experimental — see below). Use `--target` to select an output, `--rate` for the requested sample rate, and `--buffer` for the requested block size. PipeWire reports its negotiated rate and quantum.

**The ALSA backend is experimental.** Raw ALSA has no system-mix monitor: capturing from `default` is usually a microphone, not what your applications play. To process system audio, load the `snd-aloop` kernel module, have applications play to `hw:Loopback,1,0`, and run `crossfeed run --backend alsa --alsa-in hw:Loopback,1,1 --target <your-output>`. The engine refuses to start when capture and playback negotiate different rates (it will not pitch-shift), and no latency claims apply to this path.

Settings are saved under `$XDG_CONFIG_HOME/pipewire-crossfeed/state.json`, or `~/.config/pipewire-crossfeed/state.json` when `XDG_CONFIG_HOME` is unset.

## Processing and presets

All backends process stereo float32 PCM through a complementary 1st-order network:

- `g = 10^(level_db / 20)`, `k = g / (1 + g)` so DC inter-channel separation equals `|level_db|` cleanly across the full `-30` to `-3 dB` range with zero bass inversion.
- **Direct path:** `D(z) = 1 - k * L1(z)` (matched complementary high-shelf boost on mids/highs above cutoff).
- **Cross-ear path:** `C(z) = k * L1(z) * z^-delay` (1st-order bilinear low-pass at `freq_hz`, plus optional sub-sample cubic/linear fractional delay `0–500 µs`).
- **Output stage:** shared `preamp_db` gain and optional stereo-linked 4x oversampled lookahead limiter (`-0.1 dBFS` ceiling), applied identically to processed and bypassed audio.

Preset names acknowledge familiar crossfeed designs (adapted cleanly to the complementary filter model).

| Preset / CLI ID | Blend (`level_db`) | Crossover (`freq_hz`) | Extra Delay (`delay_us`) |
| --- | --- | --- | --- |
| Jan Meier / `meier` | −9.5 dB | 650 Hz | 0 µs |
| Chu Moy / `chumoy` | −6.0 dB | 700 Hz | 0 µs |
| Bauer BS2B / `bs2b` | −4.5 dB | 700 Hz | 0 µs |
| Linkwitz / `linkwitz` | −7.0 dB | 1200 Hz | 70 µs |
| Studio 30° / `studio` | −8.0 dB | 850 Hz | 0 µs |
| JM-1 Diffuse / `jm1` | −10.0 dB | 750 Hz | 0 µs |

### Real-time behavior and limits

- Audio processing uses fixed storage and ownership-based parameter snapshots. Control writers may lock; the audio callback does not take that mutex or compute filter coefficients.
- Ordinary parameter, mode, and bypass changes crossfade over **20 ms**. Delay changes also ramp. Initial processing and explicit resets apply immediately.
- Supported rates are **8–192 kHz**. Cutoffs are capped at **45% of sample rate**, and non-finite control values are rejected.
- PipeWire prepares changed-rate coefficients on its control loop. Audio uses dry passthrough until a matching snapshot is available, then fades processing in. Clock changes can still be audible.
- Coefficients use double intermediates, with float storage and states. Processing scopes denormal handling on x86 SSE2 and AArch64; global `-ffast-math` is not used.
- Routing restoration is best effort. Removed devices/ports and simultaneous routing edits need care. PulseAudio's blocking simple API can delay shutdown until I/O returns.
- The ALSA backend is experimental: raw ALSA offers no system-mix monitor. Capturing `default` is usually a microphone; use the `snd-aloop` kernel module (`--alsa-in hw:Loopback,1,1` with applications playing to `hw:Loopback,1,0`) or a PipeWire/PulseAudio backend. Mismatched capture/playback rates fail startup instead of pitch-shifting.

See [the DSP implementation](src/dsp.cpp), [parameter ownership](src/dsp.hpp), and [the graph model](src/response.hpp) for details.

## Updating

For a per-user installation:

```sh
crossfeed check-update
crossfeed upgrade
```

The GUI's menu also has **Check for Updates…** and an upgrade action. The updater uses a source checkout when available, otherwise a release tarball, and installs under `~/.local`. It restarts an engine that was running; this can interrupt playback. Reopen the GUI after upgrading to use the new interface.

From a source checkout, `make update` or `./install.sh --update` runs the updater. For a package-managed installation, install the newer release package with your package manager to keep that installation under package-manager control.

## Development

```sh
make -j4
make test test-rt test-routing test-cli
make test-sanitize
make test-tsan
make bench

# GTK interaction checks on a private virtual display (requires Xvfb)
GTK_THEME=Adwaita xvfb-run -a make test-gui
GTK_THEME=Adwaita:dark xvfb-run -a make test-gui
```

| Check | Coverage |
| --- | --- |
| `make test` | DSP/IPC regressions, graph-model agreement, shared dry/processed output trim, preset serialization, peak holds, and concurrent telemetry |
| `make test-rt` | Instrumented processing checks for C++ allocations and pthread mutex locks |
| `make test-cli` | Saved user-preset recall and listening commands against an isolated fake engine |
| `make test-routing` | Native startup failure with fake routing commands and an isolated runtime directory |
| `make test-sanitize` | Address, undefined-behavior, float-cast-overflow, and leak checks |
| `make test-tsan` | DSP and IPC thread-race checks |
| `make test-gui` | Actual GTK controls in disconnected preview mode: switches, graph updates, presets, rate bounds, narrow layout, and stopped state |
| `make bench` | Offline callback computation time for steady input, decaying silence, parameter changes, A/B recalls, and bypass |

Listening tests verify that dry and processed paths share preamp and lookahead limiting across 8–192 kHz, exact `|level_db|` DC separation, flat `0.00 dB` mono sum at `0 µs`, planar/interleaved equivalence, smoothed transitions, A/B recall, rate fallback/recovery, graph agreement, clipping/true-peak metering, preset v1/v2/v3 compatibility, and concurrent control/telemetry. GUI tests verify the hidden-by-default menu option, preference persistence, preview isolation, linear meter ballistics, and narrow layouts.

Core tests do not require GTK development headers. IPC tests require local Unix socket permissions; routing tests require Python 3 and the full application build. Sanitizer targets need the compiler's matching runtime/development packages. GTK tests require a display or Xvfb and write screenshots to `/tmp/crossfeed-gui-preview`. Other installed themes can be tested with `GTK_THEME=Breeze`, `GTK_THEME=Breeze-Dark`, or `GTK_THEME=HighContrast`.

CI runs the regression, sanitizer, and GTK light/dark checks, then exercises packages on Linux distributions. The graph and theme checks do not establish measured end-to-end latency, hotplug reliability, or subjective listening quality. Benchmark results describe computation time, not an xrun guarantee.

### Build packages

```sh
make deb       # Requires dpkg-deb
make rpm       # Requires rpmbuild
make xbps      # Requires xbps-create
make pkg       # All three; outputs are written to dist/
```

The [release workflow](.github/workflows/release.yml) builds Debian/RPM packages and a binary tarball on Ubuntu, and the XBPS package in a Void Linux container.

## Acknowledgments and license

Crossfeed draws inspiration from Meier, Moy, Bauer, and Linkwitz complementary crossfeed networks. Thanks to the PipeWire, PulseAudio, ALSA, GTK, and Ayatana communities for the underlying audio and desktop infrastructure.

Released under the [MIT License](LICENSE).
