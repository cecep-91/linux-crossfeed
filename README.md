<div align="center">
  <img src="data/crossfeed.svg" width="96" height="96" alt="Crossfeed logo" />
  <h1>Crossfeed</h1>
  <p><strong>Headphone crossfeed for Linux, with a theme-native GTK3 interface and an interactive response graph.</strong></p>
  <p>
    <a href="https://github.com/cecep-91/linux-crossfeed/releases/latest"><img src="https://img.shields.io/github/v/release/cecep-91/linux-crossfeed?color=blue&label=Release" alt="Latest release" /></a>
    <a href="https://github.com/cecep-91/linux-crossfeed/actions/workflows/ci.yml"><img src="https://github.com/cecep-91/linux-crossfeed/actions/workflows/ci.yml/badge.svg?branch=development" alt="CI status" /></a>
    <img src="https://img.shields.io/badge/C%2B%2B-17-00599C?logo=c%2B%2B" alt="C++17" />
    <img src="https://img.shields.io/badge/Audio-PipeWire%20%7C%20PulseAudio%20%7C%20ALSA-informational" alt="Audio backends" />
    <a href="LICENSE"><img src="https://img.shields.io/badge/License-MIT-green" alt="MIT license" /></a>
  </p>
  <p><a href="#install">Install</a> · <a href="#using-the-gui">GUI</a> · <a href="#command-line">CLI</a> · <a href="#processing-and-presets">DSP and presets</a> · <a href="#development">Development</a></p>
</div>

**Crossfeed** blends a filtered portion of each stereo channel into the opposite ear using an acoustic 1st-order complementary filter, reducing extreme left/right separation in headphone listening while keeping centered mono vocals and bass flat at `0.00 dB`. One standalone C++17 executable provides the real-time audio engine, GTK3 interface, system tray menu, and CLI, with native PipeWire, PulseAudio, and ALSA backends.

| Adwaita · light | Adwaita · dark |
| --- | --- |
| [![Crossfeed with Adwaita light, showing the preset identity header, steady-state transfer-response chart, and studio tuning tiles](data/screenshots/adwaita.png)](data/screenshots/adwaita.png) | [![Crossfeed with Adwaita dark, showing the preset identity header, steady-state transfer-response chart, and studio tuning tiles](data/screenshots/adwaita-dark.png)](data/screenshots/adwaita-dark.png) |

Actual screenshots captured from `./bin/crossfeed gui --preview` (`Adwaita` and `Adwaita:dark`). Scoped CSS uses only GTK3 semantic theme tokens (`@theme_bg_color`, `@theme_fg_color`, `@theme_base_color`, `@theme_selected_bg_color`, `@borders`), so fonts, widgets, and contrast adapt natively to any installed GTK3 theme—including Adwaita, KDE's Breeze GTK theme, and `HighContrast`.

## Install

### Release packages

Download the package for your distribution from [GitHub Releases](https://github.com/cecep-91/linux-crossfeed/releases/latest). Release binaries are built for Linux **x86_64**. Run the command matching your system from the download directory:

```sh
# Debian / Ubuntu
sudo apt install ./crossfeed_3.0.0-1_amd64.deb

# Fedora
sudo dnf install ./crossfeed-3.0.0-1.x86_64.rpm

# Void Linux: index the downloaded XBPS package as a local repository
xbps-rindex -a ./crossfeed-3.0.0_1.x86_64.xbps
sudo xbps-install -R . crossfeed
```

Packages install `/usr/bin/crossfeed` along with a desktop launcher, scalable icon, and license. On Fedora systems using `rpm-ostree`, layer the RPM with `rpm-ostree install ./crossfeed-3.0.0-1.x86_64.rpm`.

For a per-user installation without root privileges, extract `pipewire-crossfeed-3.0.0-linux-x86_64.tar.gz` and run `./install.sh` inside the extracted folder. It installs to `~/.local/bin` and `~/.local/share`; ensure `~/.local/bin` is on your `PATH`. The generated user desktop entry points directly to `~/.local/bin/crossfeed`, taking precedence over any older system package.

The binary links dynamically against GTK3, Ayatana AppIndicator, and the audio-backend libraries. Native PipeWire routing inspects the graph via `pw-dump` and manages links and the virtual sink with `pw-link` and `pactl` (requiring a reachable PulseAudio-compatible server interface such as `pipewire-pulse`).

### Build from source

You need a C++17 compiler, GNU Make, `pkg-config`, and development headers for PipeWire, PulseAudio, ALSA, GTK3, and Ayatana AppIndicator:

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

`./install.sh` performs a per-user installation without `sudo`. Remove it anytime with `./install.sh --uninstall` (saved preferences in `~/.config/pipewire-crossfeed/` are preserved). For a system package, uninstall through your package manager.

## Quick start

```sh
crossfeed                   # Open the GUI; starts the engine if needed
crossfeed gui --preview     # Explore the interface without touching audio
crossfeed preset meier      # Apply the Jan Meier preset, or save it if stopped
crossfeed status            # Show engine settings, limiter state, and routing
```

Normal GUI and engine operation routes system playback through the crossfeed processor. Disconnected preview mode (`crossfeed gui --preview`) starts no engine, contacts no IPC socket, creates no system tray icon, changes no audio routing, and writes no configuration or preset files; close the window to exit. Before installing, run `./bin/crossfeed gui --preview` from the build checkout.

## Using the GUI

- **Crossfeed switch (`Ctrl+B`):** toggle between active crossfeed processing and bypassed original audio. Tuning controls remain interactive while bypassed, and shared **Output volume** (`preamp_db`) plus the **Safety limiter** apply identically to both paths.
- **Preset identity & transfer-response card:** displays the active preset title, a quick preset selector combo box, a live lineage badge (`Factory preset`, `Saved preset`, or `Modified · <Origin>` when a control is adjusted away from its starting preset), an active mode pill (`Pure 1st-Order · Flat Mono`, `Delayed · +<N> µs`, `Bypassed · Original`, or `Passthrough · Dry`, plus `· Limiter` when limiting is enabled), a one-click reset button (`Ctrl+R`), and the recessed steady-state filter frequency-response chart.
- **Workspaces (`Tune` / `Presets` / `Saved`, `Alt+1`…`Alt+3`):** switch views cleanly without altering audio:
  - **Tune (`Alt+1`):** adjust **Crossfeed blend** (`-30.0` to `-3.0 dB` low-band L/R separation), **Crossover** (`200` to `2000 Hz` head-shadow cutoff), and **Extra delay** (`0` to `500 µs` cross-ear time shift) via sliders, `−` / `+` fine-step buttons, or direct numeric entry. Double-click any slider to reset its default value, drag the `fc` crossover handle directly on the chart, or expand **Acoustic guide · how the 3 controls interact**.
  - **Presets (`Alt+2`):** choose **Jan Meier**, **Chu Moy**, **Bauer BS2B**, **Linkwitz**, **Studio 30°**, or **JM-1 Diffuse**. Hovering or keyboard-focusing any card overlays a non-destructive preview curve on the response graph before you apply it.
  - **Saved (`Alt+3`):** recall or save personal presets (**Use preset**, **Save current…**) and open **More…** for file-management actions (**Rename selected…**, **Duplicate selected…**, **Delete selected…**, **Import file…**, **Export selected…**) using portable `.crossfeed` v3 files (backward-compatible with v1 and v2 preset files).
- **Menu routing & desktop options (☰):** switch **Output Device** (`Auto` smart hotplug or a specific hardware sink), manage per-stream PipeWire routing under **Applications** (uncheck individual apps to bypass crossfeed, or click **Route All Streams (Whole System)**), toggle **Start with the desktop** (XDG autostart), or enable **Show comparison tools**.
- **Status & actions strip:** inspect live state (`Active`, `Original audio`, `Passthrough`, `Waiting for output`, `Reconnecting`), active target sink, backend, reported path latency / block duration (`frames @ kHz` — block duration is not total hardware latency), and quick **Restart** / **Stop** engine controls.

Preset cards and studio tiles reflow into a single column at compact window widths (`520 px`), and mouse-wheel scrolling over sliders or spin buttons scrolls the page instead of accidentally altering filter values.

### Compare cleanly with level-matched audition tools

1. Open the main menu (**☰**) and enable **Show comparison tools** to reveal the **Hear the difference** card. It is hidden by default and remembered as a GUI-only preference in `gui.ini` alongside `state.json` (preview mode never persists it, and window/tray `show_all` calls preserve its hidden state).
2. Switch between **Original audio** and **With crossfeed**. Both mutually exclusive options share the active **Output volume** and **Safety limiter**, keeping bypass transitions smoothed (`20 ms` crossfade) and gain-matched without automatic loudness measurement waits.
3. Expand **A/B Quick Slots** to store session snapshots in **Slot A** and **Slot B** (**Save current as A/B** / **Replace A/B with current**) and audition them with **Listen to A** / **Listen to B** while overlaying the alternate slot's curve on the response chart.

![Hear the difference comparison card showing Original audio / With crossfeed, A/B Quick Slots, L/R peak meters, Output volume, and Safety limiter](data/screenshots/listening.png)

Because the complementary filter satisfies `D(z) + C(z) = 1` at `0 µs` extra delay, centered mono content stays flat at `0.00 dB` across the entire audible band while the 1st-order low-pass filter contributes natural low-frequency interaural group delay (`~255–345 µs` at `100 Hz`) without mid-band comb notches.

Expand **Volume & meters** inside **Hear the difference** for:
- **Input · peak** and **Output · peak** dual horizontal `L`/`R` stereo meters (`-60` to `0 dBFS`) with `24 dB/s` decaying peak-hold envelopes, continuous `4×` Catmull-Rom inter-sample true-peak monitoring, clip/non-finite fault latches, and **Clear peak readings**.
- **Output volume** (`-24.0` to `+12.0 dB` shared preamp) and **Safety limiter (-0.1 dBFS lookahead ceiling)** (`5 ms` stereo-linked `4×` true-peak brickwall lookahead limiter with live gain-reduction readout).

Saved user presets store blend, crossover, extra delay, output volume, and safety limiter state in `presets.crossfeed` beside `state.json`. The portable text format is bounded to `128` presets and `64 KiB`, validates complete files before applying imports, deduplicates colliding names, and writes atomically. In `--preview` mode, preset edits stay in memory and file import/export is disabled.

### Reading the graph

| Trace | Meaning |
| --- | --- |
| **Solid — `Mono sum · L + R`** | Direct + crossfeed transfer response to identical left and right inputs (`0.00 dB` flat when `Extra delay = 0 µs`) |
| **Dashed — `Side diff · L − R`** | Direct − crossfeed transfer response to opposite-polarity inputs (low-frequency stereo narrowing) |
| **Dashed accent overlay** | Non-destructive candidate curve when hovering/focusing a preset card or comparing stored **Slot A** / **Slot B** |

The recessed chart plots a **calculated steady-state filter frequency response** (never a live audio spectrum analyzer), reusing coefficients prepared by a dedicated GUI-owned `CrossfeedDSP` model including exact fractional cross-ear delay and shared output volume. It features a bold `0 dB` unity reference, shaded low-frequency blend envelope, draggable `fc` crossover handle (`Drag fc ↔`), and pointer/keyboard crosshair HUD readouts (`Hz`, Mono dB, Side dB, phase `Δθ`, and group delay `µs`). Bypass plots a flat line at the active `Output volume` gain, and low sample rates cap the frequency axis below Nyquist.

### Keyboard and tray controls

| Shortcut | Action |
| --- | --- |
| `Ctrl+B` (or `Space` unfocused) | Toggle crossfeed / original audio bypass |
| `Ctrl+1` … `Ctrl+6` | Apply factory presets 1–6 (**Jan Meier** through **JM-1 Diffuse**) |
| `Alt+1` / `Alt+2` / `Alt+3` | Switch between **Tune**, **Presets**, and **Saved** workspaces |
| `Left` / `Right` (chart focused) | Inspect frequency response in `1/12`-octave steps (`Ctrl+Left` / `Ctrl+Right` for `1/3` octave; `Home` / `End` for bounds) |
| `Shift+Left` / `Shift+Right` (chart focused) | Nudge crossover frequency `fc` by `±10 Hz` (`Ctrl+Shift+Left` / `Ctrl+Shift+Right` for `±50 Hz`) |
| `Ctrl+R` | Reset filter controls to **Jan Meier** factory defaults |
| `Esc` / `Ctrl+W` | Hide the GUI window to the system tray (exits in `--preview` mode) |
| `Ctrl+Q` | Quit the GUI (and stop the engine unless managed by `systemd --user`) |

In normal mode, closing the window hides it so audio keeps playing seamlessly; launch `crossfeed` again or use **Show Window** from the tray indicator to bring it back. Where the desktop supports StatusNotifier / AppIndicator tray icons, the tray menu also provides live status, **Bypass Filter** / **Enable Filter**, **Presets**, **Check for Updates...**, **Start Engine** / **Stop Engine**, and **Quit Crossfeed**.

## Command line

The same `crossfeed` binary manages the background engine, routing, presets, A/B comparisons, and benchmarks without opening the GUI:

```sh
# Engine lifecycle, systemd user unit, and status
crossfeed start
crossfeed status
crossfeed status --json
crossfeed restart
crossfeed stop
crossfeed install-service       # Install & enable ~/.config/systemd/user/crossfeed.service
crossfeed uninstall-service

# Bypass control
crossfeed toggle
crossfeed on
crossfeed off                   # Bypass filtering (shared output volume still applies)

# Factory and saved user presets + live parameter tuning
crossfeed presets
crossfeed preset meier          # Accepts ID, display name, or unambiguous prefix (e.g. jm1)
crossfeed preset "My preset"    # Exact name from ~/.config/pipewire-crossfeed/presets.crossfeed
crossfeed set --level -9.5 --freq 650 --delay 0
crossfeed set --preamp -3.0 --limiter 1 --enabled 1

# Output device selection and per-application PipeWire routing
crossfeed sinks
crossfeed sinks --json
crossfeed target auto           # Or a sink name from `crossfeed sinks`
crossfeed apps                  # List routed playback streams and exclusion status
crossfeed exclude Firefox       # Route an application directly around crossfeed
crossfeed include Firefox       # Route an application through crossfeed again

# Session A/B listening slots and telemetry peak holds (engine must be running)
crossfeed ab store a
crossfeed preset linkwitz
crossfeed ab store b
crossfeed ab a
crossfeed ab b
crossfeed ab dry                # Dry audio with shared --preamp and --limiter
crossfeed meters reset          # Clear held peaks and clip/fault indicators

# Offline DSP benchmark, self-updater, and help
crossfeed bench
crossfeed check-update          # Supports --json
crossfeed upgrade               # Alias: update (supports --json and --force)
crossfeed --version
crossfeed help
```

To run the engine in the foreground (for debugging or custom supervises), stop any running instance first and invoke `crossfeed run`:

```sh
crossfeed run --backend pipewire --target auto --level -9.5 --freq 650 --delay 0 \
              --preamp 0.0 --limiter 0 --rate 48000 --buffer 256 --enabled
```

Supported `--backend` choices are `auto` (default), `pipewire`, `pulse`, and `alsa` (experimental; add `--alsa-in <device>`). `start` and `restart` accept the same run flags (`--backend`, `--target`, `--alsa-in`, `--level`, `--freq`, `--delay`, `--preamp`, `--limiter`, `--rate`, `--buffer`, `--bypass`, `--enabled`). PipeWire reports its negotiated graph sample rate and quantum in `crossfeed status`.

**The ALSA backend is experimental.** Raw ALSA has no system-mix monitor: capturing from `default` usually records a microphone rather than application playback. To process system audio over raw ALSA, load the `snd-aloop` kernel module, point applications at `hw:Loopback,1,0`, and run `crossfeed run --backend alsa --alsa-in hw:Loopback,1,1 --target <your-output>`. Startup fails cleanly if capture and playback negotiate mismatched sample rates (it will never pitch-shift), and no latency guarantees apply to this path.

Engine settings persist in `$XDG_CONFIG_HOME/pipewire-crossfeed/state.json` (or `~/.config/pipewire-crossfeed/state.json`), GUI display preferences in `gui.ini`, and user presets in `presets.crossfeed`.

## Processing and presets

All backends process stereo `float32` PCM through a unified 1st-order complementary crossfeed network:

- Given blend `level_db` (`-30.0` to `-3.0 dB`), `g = 10^(level_db / 20)` and `k = g / (1 + g)`, yielding exact `|level_db|` DC inter-channel separation without bass buildup or phase inversion.
- **Direct path:** `D(z) = 1 − k · L1(z)` (matched complementary high-shelf lift above `freq_hz`).
- **Cross-ear path:** `C(z) = k · L1(z) · z^(−delay)` (1st-order bilinear low-pass `L1(z)` at `freq_hz` `200–2000 Hz`, followed by optional Catmull-Rom cubic / linear sub-sample fractional delay `0–500 µs`).
- **Shared output stage:** `preamp_db` (`-24.0` to `+12.0 dB`) and an optional `5 ms` stereo-linked `4×` Catmull-Rom inter-sample true-peak lookahead limiter (`-0.1 dBFS` ceiling, `80 ms` release), applied identically to processed and bypassed audio.

Factory presets adapt classic crossfeed voicings and studio targets to the complementary model:

| Preset / CLI ID | Blend (`level_db`) | Crossover (`freq_hz`) | Extra delay (`delay_us`) | Mono at DC |
| --- | --- | --- | --- | --- |
| Jan Meier / `meier` | −9.5 dB | 650 Hz | 0 µs | 0.00 dB |
| Chu Moy / `chumoy` | −6.0 dB | 700 Hz | 0 µs | 0.00 dB |
| Bauer BS2B / `bs2b` | −4.5 dB | 700 Hz | 0 µs | 0.00 dB |
| Linkwitz / `linkwitz` | −7.0 dB | 1200 Hz | 70 µs | 0.00 dB |
| Studio 30° / `studio` | −8.0 dB | 850 Hz | 0 µs | 0.00 dB |
| JM-1 Diffuse / `jm1` | −10.0 dB | 750 Hz | 0 µs | 0.00 dB |

### Real-time behavior and limits

- **Lock-free ownership:** `CrossfeedDSP` uses fixed storage and three distinct parameter-snapshot owners (serialized control writer, atomic acquire/release exchange slot, and single audio-thread reader), plus a separate inverse triple buffer for meter telemetry. The audio callback never allocates memory, locks a mutex, logs, spawns subprocesses, or runs coefficient trigonometry.
- **Smoothed transitions:** ordinary parameter, preset, A/B slot, preamp, limiter, and bypass changes crossfade two preallocated filter engines over **20 ms** while ramping delay per sample. Bypass and lookahead-limiter rings stay warm; startup and explicit `reset()` adopt target settings immediately.
- **Sample-rate safety:** supported rates are **8–192 kHz**. Cutoffs clamp to at most **45% of sample rate** (preserving the requested user cutoff when returning to higher rates), and non-finite control values (`NaN`, `±Inf`) are rejected without mutating state. Non-finite input audio samples are silenced and trigger clean filter-state recovery on the next block.
- **Asynchronous PipeWire rate preparation:** the PipeWire audio callback posts observed sample-rate changes atomically; a `5 ms` main-loop control timer prepares matching coefficients. Unsupported or not-yet-prepared rates use unscaled dry passthrough, then fade in smoothly once valid coefficients arrive.
- **Numeric environment:** filter coefficients compute in `double` and store as `float` with `float` state variables. Audio blocks scope denormal flushing (`FTZ`/`DAZ` on x86 SSE2, `FZ` on AArch64) and restore the caller's floating-point environment on exit; global `-ffast-math` is intentionally absent.
- **IPC & lifecycle bounds:** the Unix control socket (`0600` permissions, `SO_PEERCRED` UID verification) uses a single-threaded multiplexed `poll()` + `eventfd` loop supporting concurrent non-blocking clients with `500 ms` deadlines and `4 KiB` frame limits. `SIGINT`/`SIGTERM` are consumed deterministically via `signalfd`. PulseAudio's blocking simple API can still delay cancellation while blocked in server I/O, and external graph restoration remains best-effort if devices disappear mid-session.

See [src/dsp.cpp](src/dsp.cpp), [src/dsp.hpp](src/dsp.hpp), and [src/response.hpp](src/response.hpp) for implementation details.

## Updating

For a per-user or source-checkout installation:

```sh
crossfeed check-update
crossfeed upgrade
```

You can also check and apply updates from **Menu → Check for Updates...** in the GUI, or run `make update` / `./install.sh --update` from a source checkout. Release tarball upgrades verify `SHA256SUMS` before stopping a running engine or replacing files under `~/.local`, and the GUI surfaces a non-disruptive **Restart Now** banner whenever the on-disk executable changes. For distribution packages (`.deb`, `.rpm`, `.xbps`), upgrade with your system package manager so package ownership stays consistent.

## Development

The `Makefile` tracks standard, ASan/UBSan, and ThreadSanitizer object trees separately under `build/{std,asan,tsan}/` with `-MMD -MP` header dependency generation and per-translation-unit external library flags—so core DSP, IPC, protocol, listening, and transfer-response tests build without GTK or audio-server headers:

```sh
make -j"$(nproc)"
make test-all                   # Full unit, RT, ASan/UBSan, TSan, CLI, routing, E2E, headless GUI, and preview suite
make bench                      # Offline callback throughput benchmark
make test-perf                  # Steady-state DSP throughput regression gate
```

```sh
# Individual verification suites
make test test-rt test-cli test-routing test-e2e
make test-sanitize test-routing-sanitize
make test-tsan test-routing-tsan
REQUIRE_XVFB=1 make test-gui-headless
REQUIRE_XVFB=1 make test-gui-sanitize
make preview
```

| Target | Coverage |
| --- | --- |
| `make test-all` | Runs `test`, `test-rt`, `test-sanitize`, `test-tsan`, `test-cli`, `test-routing`, `test-e2e`, `test-gui-headless`, and `preview` |
| `make test` | Core unit suites (`test_dsp`, `test_ipc`, `test_response`, `test_listening`, `test_protocol`): complementary transfer curves, impulse agreement across `8–192 kHz`, shared preamp/limiter parity, `4×` true-peak & envelope metering, `.crossfeed` v1/v2/v3 serialization, and multiplexed IPC framing |
| `make test-rt` | Linker-wrapped real-time processing audit verifying zero heap allocations (`operator new`) and zero `pthread_mutex_lock` calls |
| `make test-cli` | CLI preset recall, listening/A/B commands, service unit generation, untrusted-CWD guard, and `SHA256SUMS` updater rejection against an isolated fake engine |
| `make test-routing` | Native PipeWire startup rollback, hotplug sink scoring/recovery, per-app exclusions, and PulseAudio stream safety using fake routing tools and isolated runtime dirs |
| `make test-e2e` | [test/test_e2e_real_env.py](test/test_e2e_real_env.py): hermetically isolated real-environment **PipeWire + WirePlumber**, **PipeWire-Pulse**, and **ALSA** loopback E2E audio & routing tests (verifies before/after host `$XDG_RUNTIME_DIR` snapshots for zero host interference) |
| `make test-sanitize` | Core DSP, IPC, response, listening, and protocol suites under AddressSanitizer, UndefinedBehaviorSanitizer, `float-cast-overflow`, and LeakSanitizer |
| `make test-tsan` | Concurrent control publication, inverse triple-buffer telemetry, and multiplexed IPC race checks under ThreadSanitizer |
| `make test-gui-headless` | Headless GTK3 widget, Cairo chart/DSP steady-state sweep agreement, preset `.crossfeed` dialog, `gui.ini` isolation, `520 px` narrow layout, and live `GuiBridge` + `IpcServer` round-trip tests in `Adwaita` and `Adwaita:dark` (`xvfb-run -a` with automatic direct `Xvfb -displayfd` fallback and isolated temp screenshot/config dirs) |
| `make test-gui-sanitize` | Full headless GTK3 interaction suite compiled with ASan, UBSan, and `float-cast-overflow` (`ASAN_OPTIONS=detect_leaks=0` for GTK/fontconfig process caches) |
| `make test-routing-sanitize` / `make test-routing-tsan` | Native PipeWire and PulseAudio routing drivers exercised under ASan/UBSan and ThreadSanitizer |
| `make test-perf` | Offline DSP steady-state performance regression check (`test/check_perf.py`) against `crossfeed bench` |
| `make preview` | Runs `bin/render_response` and `scripts/render-walkthrough.py` to embed measured 48 kHz impulse transfer data into the local HTML walkthrough |

Override `GTK_THEME` (for example `GTK_THEME="Breeze Breeze-Dark HighContrast" make test-gui-headless`) to exercise additional installed GTK3 themes, or set `REQUIRE_XVFB=1` in CI so missing `xvfb-run` / `Xvfb` fails instead of skipping.

[CI](.github/workflows/ci.yml) runs `shellcheck`, Python syntax checks, GCC and Clang builds, unit/RT/CLI/routing/isolated-E2E suites, headless light/dark GTK + ASan checks, ASan/UBSan and TSan suites, `make preview`, `make test-perf`, and package installation tests across Ubuntu, Fedora, and Void Linux containers. Offline benchmarks and virtual-display checks do not claim end-to-end hardware latency or xrun immunity.

### Build packages

```sh
make deb       # Build Debian/Ubuntu .deb in dist/ (requires dpkg-deb)
make rpm       # Build Fedora/RHEL .rpm in dist/ (requires rpmbuild)
make xbps      # Build Void Linux .xbps in dist/ (requires xbps-create)
make pkg       # Build all three package formats in dist/
```

The [release workflow](.github/workflows/release.yml) builds `.deb`, `.rpm`, `.xbps`, a binary `.tar.gz`, and `SHA256SUMS` automatically when a `v*` tag is pushed.

## Acknowledgments and license

Crossfeed draws inspiration from Jan Meier, Chu Moy, Bauer (`bs2b`), and Siegfried Linkwitz crossfeed designs. Thanks to the PipeWire, PulseAudio, ALSA, GTK, and Ayatana communities for the underlying Linux audio and desktop infrastructure.

Released under the [MIT License](LICENSE).
