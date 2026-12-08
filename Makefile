CXX ?= g++
CXXFLAGS ?= -O3 -std=c++17 -Wall -Wextra -Wformat=2 -fno-math-errno -fno-trapping-math -pthread
SANITIZE_FLAGS ?= -O1 -g -std=c++17 -Wall -Wextra -Wformat=2 -fno-math-errno -fno-trapping-math -pthread \
	-fsanitize=address,undefined,float-cast-overflow -fno-omit-frame-pointer
TSAN_FLAGS ?= -O1 -g -std=c++17 -Wall -Wextra -Wformat=2 -fno-math-errno -fno-trapping-math -pthread \
	-fsanitize=thread -fno-omit-frame-pointer
VERSION ?= 3.0.0
.DEFAULT_GOAL := all
PREFIX ?= /usr/local
BINDIR ?= $(PREFIX)/bin
DATADIR ?= $(PREFIX)/share

# Check for libraries via pkg-config, or fallback to standard flags
PKG_CONFIG ?= pkg-config
PW_LIBS := $(shell $(PKG_CONFIG) --libs libpipewire-0.3 2>/dev/null || echo "-lpipewire-0.3")
PW_CFLAGS := $(shell $(PKG_CONFIG) --cflags libpipewire-0.3 2>/dev/null || echo "-I/usr/include/pipewire-0.3 -I/usr/include/spa-0.2")

PULSE_LIBS := $(shell $(PKG_CONFIG) --libs libpulse libpulse-simple 2>/dev/null || echo "-lpulse -lpulse-simple")
PULSE_CFLAGS := $(shell $(PKG_CONFIG) --cflags libpulse libpulse-simple 2>/dev/null || echo "")

ALSA_LIBS := $(shell $(PKG_CONFIG) --libs alsa 2>/dev/null || echo "-lasound")
ALSA_CFLAGS := $(shell $(PKG_CONFIG) --cflags alsa 2>/dev/null || echo "")

GTK_LIBS := $(shell $(PKG_CONFIG) --libs gtk+-3.0 ayatana-appindicator3-0.1 2>/dev/null || echo "-lgtk-3 -layatana-appindicator3")
GTK_CFLAGS := $(shell $(PKG_CONFIG) --cflags gtk+-3.0 ayatana-appindicator3-0.1 2>/dev/null || echo "-I/usr/include/gtk-3.0")

COMMON_CPPFLAGS := -Isrc -DCROSSFEED_VERSION='"$(VERSION)"' -MMD -MP
ALL_LIBS := $(PW_LIBS) $(PULSE_LIBS) $(ALSA_LIBS) $(GTK_LIBS) -pthread

GUI_SRCS = src/gui.cpp \
           src/gui_bridge.cpp \
           src/gui_tray.cpp \
           src/ui/window.cpp \
           src/ui/listening.cpp \
           src/ui/library.cpp \
           src/ui/response.cpp

SRCS = src/main.cpp \
       src/dsp.cpp \
       src/config.cpp \
       src/protocol.cpp \
       src/ipc.cpp \
       $(GUI_SRCS) \
       src/audio_backend.cpp \
       src/pipewire_backend.cpp \
       src/pulse_backend.cpp \
       src/alsa_backend.cpp \
       src/benchmark.cpp

std_objs = $(patsubst %.cpp,build/std/%.o,$(1))
asan_objs = $(patsubst %.cpp,build/asan/%.o,$(1))
tsan_objs = $(patsubst %.cpp,build/tsan/%.o,$(1))

OBJS := $(call std_objs,$(SRCS))
TARGET := bin/crossfeed

DSP_TEST_SRCS := test/test_dsp.cpp src/dsp.cpp src/config.cpp src/protocol.cpp
IPC_TEST_SRCS := test/test_ipc.cpp src/ipc.cpp src/dsp.cpp src/config.cpp src/protocol.cpp
RESPONSE_TEST_SRCS := test/test_response.cpp src/dsp.cpp
LISTENING_TEST_SRCS := test/test_listening.cpp src/dsp.cpp src/config.cpp src/protocol.cpp
PROTOCOL_TEST_SRCS := test/test_protocol.cpp src/protocol.cpp
RT_TEST_SRCS := test/test_rt.cpp src/dsp.cpp
GUI_TEST_SRCS := test/test_gui.cpp $(GUI_SRCS) src/ipc.cpp src/dsp.cpp src/config.cpp src/protocol.cpp
PW_ROUTING_SRCS := test/pipewire_routing_driver.cpp src/pipewire_backend.cpp src/dsp.cpp src/protocol.cpp
PULSE_ROUTING_SRCS := test/pulse_routing_driver.cpp src/pulse_backend.cpp src/dsp.cpp
RENDER_RESPONSE_SRCS := test/render_response.cpp src/dsp.cpp

# Per-TU external library header flags. Core DSP/IPC/protocol/response tests
# stay free of GTK/PipeWire/Pulse requirements per AGENTS.md.
GTK_TUS := src/main.cpp $(GUI_SRCS) test/test_gui.cpp
PW_TUS := src/pipewire_backend.cpp src/audio_backend.cpp test/pipewire_routing_driver.cpp
PULSE_TUS := src/pulse_backend.cpp src/audio_backend.cpp test/pulse_routing_driver.cpp
ALSA_TUS := src/alsa_backend.cpp src/audio_backend.cpp test/test_dsp.cpp

GTK_VARIANT_OBJS := $(call std_objs,$(GTK_TUS)) $(call asan_objs,$(GTK_TUS)) $(call tsan_objs,$(GTK_TUS))
PW_VARIANT_OBJS := $(call std_objs,$(PW_TUS)) $(call asan_objs,$(PW_TUS)) $(call tsan_objs,$(PW_TUS))
PULSE_VARIANT_OBJS := $(call std_objs,$(PULSE_TUS)) $(call asan_objs,$(PULSE_TUS)) $(call tsan_objs,$(PULSE_TUS))
ALSA_VARIANT_OBJS := $(call std_objs,$(ALSA_TUS)) $(call asan_objs,$(ALSA_TUS)) $(call tsan_objs,$(ALSA_TUS))

$(GTK_VARIANT_OBJS): EXTRA_CFLAGS += $(GTK_CFLAGS)
$(GTK_VARIANT_OBJS): | check-deps
$(PW_VARIANT_OBJS): EXTRA_CFLAGS += $(PW_CFLAGS)
$(PULSE_VARIANT_OBJS): EXTRA_CFLAGS += $(PULSE_CFLAGS)
$(ALSA_VARIANT_OBJS): EXTRA_CFLAGS += $(ALSA_CFLAGS)

ALL_CPP_SOURCES := $(sort \
	$(SRCS) \
	$(DSP_TEST_SRCS) \
	$(IPC_TEST_SRCS) \
	$(RESPONSE_TEST_SRCS) \
	$(LISTENING_TEST_SRCS) \
	$(PROTOCOL_TEST_SRCS) \
	$(RT_TEST_SRCS) \
	$(GUI_TEST_SRCS) \
	$(PW_ROUTING_SRCS) \
	$(PULSE_ROUTING_SRCS) \
	$(RENDER_RESPONSE_SRCS))

ALL_TRACKED_OBJS := \
	$(call std_objs,$(ALL_CPP_SOURCES)) \
	$(call asan_objs,$(ALL_CPP_SOURCES)) \
	$(call tsan_objs,$(ALL_CPP_SOURCES))

TEST_TARGET := bin/test_dsp
UNIT_BINS := $(TEST_TARGET) bin/test_ipc bin/test_response bin/test_listening bin/test_protocol
SANITIZE_BINS := bin/test_dsp_sanitize bin/test_ipc_sanitize bin/test_response_sanitize bin/test_listening_sanitize bin/test_protocol_sanitize
TSAN_BINS := bin/test_dsp_tsan bin/test_ipc_tsan bin/test_response_tsan bin/test_listening_tsan bin/test_protocol_tsan
E2E_SCRIPTS := $(sort $(wildcard test/test_e2e_*.py))

.PHONY: all clean install uninstall bench deb rpm xbps pkg check-deps \
        test test-rt test-tsan test-sanitize test-gui test-gui-headless test-gui-sanitize \
        test-routing test-routing-sanitize test-routing-tsan test-cli test-e2e \
        test-perf test-all preview update upgrade check-update

all: $(TARGET)

check-deps:
	@if ! $(PKG_CONFIG) --exists gtk+-3.0 2>/dev/null; then \
		echo "=================================================================" >&2; \
		echo "ERROR: GTK 3 development headers (gtk/gtk.h) not found!" >&2; \
		echo "" >&2; \
		echo "KDE Plasma and minimal desktop systems do not include GTK headers by default." >&2; \
		echo "Install the development packages for your distribution:" >&2; \
		echo "" >&2; \
		echo "  Fedora / RHEL:        sudo dnf install gtk3-devel libayatana-appindicator-gtk3-devel" >&2; \
		echo "  Debian / Ubuntu:      sudo apt install libgtk-3-dev libayatana-appindicator3-dev" >&2; \
		echo "  Arch Linux / Manjaro: sudo pacman -S gtk3 libayatana-appindicator" >&2; \
		echo "  openSUSE:             sudo zypper install gtk3-devel libayatana-appindicator3-devel" >&2; \
		echo "  Void Linux:           sudo xbps-install gtk+3-devel libayatana-appindicator-devel" >&2; \
		echo "" >&2; \
		echo "TIP: To avoid compiling, install the pre-built packages in dist/ directly:" >&2; \
		echo "  Fedora / rpm-ostree:  sudo dnf install dist/*.rpm" >&2; \
		echo "  Ubuntu / Debian:      sudo apt install dist/*.deb" >&2; \
		echo "  Void Linux:           sudo xbps-install -R dist crossfeed" >&2; \
		echo "=================================================================" >&2; \
		exit 1; \
	fi

build/std/%.o: %.cpp Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(CXXFLAGS) $(COMMON_CPPFLAGS) $(EXTRA_CFLAGS) -c $< -o $@

build/asan/%.o: %.cpp Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(SANITIZE_FLAGS) $(COMMON_CPPFLAGS) $(EXTRA_CFLAGS) -c $< -o $@

build/tsan/%.o: %.cpp Makefile
	@mkdir -p $(dir $@)
	$(CXX) $(TSAN_FLAGS) $(COMMON_CPPFLAGS) $(EXTRA_CFLAGS) -c $< -o $@

bin:
	mkdir -p bin

$(TARGET): $(OBJS) | bin
	$(CXX) $(CXXFLAGS) $(LDFLAGS) $(OBJS) $(ALL_LIBS) -o $@

# Core unit test binaries
$(TEST_TARGET): $(call std_objs,$(DSP_TEST_SRCS)) | bin
	$(CXX) $(CXXFLAGS) $(LDFLAGS) $(filter %.o,$^) -o $@

bin/test_ipc: $(call std_objs,$(IPC_TEST_SRCS)) | bin
	$(CXX) $(CXXFLAGS) $(LDFLAGS) $(filter %.o,$^) -o $@

bin/test_response: $(call std_objs,$(RESPONSE_TEST_SRCS)) | bin
	$(CXX) $(CXXFLAGS) $(LDFLAGS) $(filter %.o,$^) -o $@

bin/test_listening: $(call std_objs,$(LISTENING_TEST_SRCS)) | bin
	$(CXX) $(CXXFLAGS) $(LDFLAGS) $(filter %.o,$^) -o $@

bin/test_protocol: $(call std_objs,$(PROTOCOL_TEST_SRCS)) test/fixtures/status.json | bin
	$(CXX) $(CXXFLAGS) $(LDFLAGS) $(filter %.o,$^) -o $@

test: $(UNIT_BINS)
	./$(TEST_TARGET)
	./bin/test_ipc
	./bin/test_response
	./bin/test_listening
	./bin/test_protocol

# Real-time check overrides operator new and wraps pthread_mutex_lock; kept
# separate from ASan/TSan, whose runtime interceptors hook those symbols.
bin/test_rt: $(call std_objs,$(RT_TEST_SRCS)) | bin
	$(CXX) $(CXXFLAGS) $(LDFLAGS) $(filter %.o,$^) -Wl,--wrap=pthread_mutex_lock -o $@

test-rt: bin/test_rt
	./bin/test_rt

# Address + UndefinedBehavior + float-cast-overflow + leak checks
bin/test_dsp_sanitize: $(call asan_objs,$(DSP_TEST_SRCS)) | bin
	$(CXX) $(SANITIZE_FLAGS) $(LDFLAGS) $(filter %.o,$^) -o $@

bin/test_ipc_sanitize: $(call asan_objs,$(IPC_TEST_SRCS)) | bin
	$(CXX) $(SANITIZE_FLAGS) $(LDFLAGS) $(filter %.o,$^) -o $@

bin/test_response_sanitize: $(call asan_objs,$(RESPONSE_TEST_SRCS)) | bin
	$(CXX) $(SANITIZE_FLAGS) $(LDFLAGS) $(filter %.o,$^) -o $@

bin/test_listening_sanitize: $(call asan_objs,$(LISTENING_TEST_SRCS)) | bin
	$(CXX) $(SANITIZE_FLAGS) $(LDFLAGS) $(filter %.o,$^) -o $@

bin/test_protocol_sanitize: $(call asan_objs,$(PROTOCOL_TEST_SRCS)) test/fixtures/status.json | bin
	$(CXX) $(SANITIZE_FLAGS) $(LDFLAGS) $(filter %.o,$^) -o $@

test-sanitize: $(SANITIZE_BINS)
	./bin/test_dsp_sanitize
	./bin/test_ipc_sanitize
	./bin/test_response_sanitize
	./bin/test_listening_sanitize
	./bin/test_protocol_sanitize

# ThreadSanitizer checks
bin/test_dsp_tsan: $(call tsan_objs,$(DSP_TEST_SRCS)) | bin
	$(CXX) $(TSAN_FLAGS) $(LDFLAGS) $(filter %.o,$^) -o $@

bin/test_ipc_tsan: $(call tsan_objs,$(IPC_TEST_SRCS)) | bin
	$(CXX) $(TSAN_FLAGS) $(LDFLAGS) $(filter %.o,$^) -o $@

bin/test_response_tsan: $(call tsan_objs,$(RESPONSE_TEST_SRCS)) | bin
	$(CXX) $(TSAN_FLAGS) $(LDFLAGS) $(filter %.o,$^) -o $@

bin/test_listening_tsan: $(call tsan_objs,$(LISTENING_TEST_SRCS)) | bin
	$(CXX) $(TSAN_FLAGS) $(LDFLAGS) $(filter %.o,$^) -o $@

bin/test_protocol_tsan: $(call tsan_objs,$(PROTOCOL_TEST_SRCS)) test/fixtures/status.json | bin
	$(CXX) $(TSAN_FLAGS) $(LDFLAGS) $(filter %.o,$^) -o $@

test-tsan: $(TSAN_BINS)
	./bin/test_dsp_tsan
	./bin/test_ipc_tsan
	./bin/test_response_tsan
	./bin/test_listening_tsan
	./bin/test_protocol_tsan

# GTK3 GUI test targets. Preview mode never contacts the audio engine.
# Use xvfb-run -a make test-gui, or make test-gui-headless (supports both
# xvfb-run and direct Xvfb -displayfd, isolated from any Wayland session).
bin/test_gui: $(call std_objs,$(GUI_TEST_SRCS)) | bin
	$(CXX) $(CXXFLAGS) $(LDFLAGS) $(filter %.o,$^) $(GTK_LIBS) -o $@

bin/test_gui_sanitize: $(call asan_objs,$(GUI_TEST_SRCS)) | bin
	$(CXX) $(SANITIZE_FLAGS) $(LDFLAGS) $(filter %.o,$^) $(GTK_LIBS) -o $@

test-gui: bin/test_gui
	./bin/test_gui

define RUN_HEADLESS_GUI
	@set -eu; \
	guidir="$$(mktemp -d -t crossfeed-gui-test-XXXXXX)"; \
	tmpf=""; xvfb_pid=""; \
	cleanup() { \
		if [ -n "$$xvfb_pid" ]; then kill "$$xvfb_pid" 2>/dev/null || true; wait "$$xvfb_pid" 2>/dev/null || true; fi; \
		if [ -n "$$tmpf" ]; then rm -f "$$tmpf"; fi; \
		rm -rf "$$guidir"; \
	}; \
	trap cleanup EXIT INT TERM; \
	themes="$${GTK_THEME:-Adwaita Adwaita:dark}"; \
	if command -v xvfb-run >/dev/null 2>&1; then \
		for theme in $$themes; do \
			echo "Running $(1) under xvfb-run (GTK_THEME=$$theme)..."; \
			$(2) GDK_BACKEND=x11 WAYLAND_DISPLAY= GTK_THEME="$$theme" xvfb-run -a ./$(1) "$$guidir"; \
		done; \
	elif command -v Xvfb >/dev/null 2>&1; then \
		tmpf="$$(mktemp -t crossfeed-xvfb-XXXXXX)"; \
		Xvfb -displayfd 3 -screen 0 1280x900x24 -nolisten tcp 3>"$$tmpf" >/dev/null 2>&1 & \
		xvfb_pid="$$!"; \
		for _ in $$(seq 1 50); do [ -s "$$tmpf" ] && break; sleep 0.05; done; \
		disp="$$(head -n 1 "$$tmpf" | tr -d '[:space:]')"; \
		if [ -z "$$disp" ]; then echo "error: Xvfb failed to report a display number." >&2; exit 1; fi; \
		for theme in $$themes; do \
			echo "Running $(1) under Xvfb :$$disp (GTK_THEME=$$theme)..."; \
			$(2) GDK_BACKEND=x11 WAYLAND_DISPLAY= DISPLAY=":$$disp" GTK_THEME="$$theme" ./$(1) "$$guidir"; \
		done; \
	elif [ "$${REQUIRE_XVFB:-0}" = "1" ]; then \
		echo "error: Neither xvfb-run nor Xvfb found (REQUIRE_XVFB=1)." >&2; \
		exit 1; \
	else \
		echo "Skipping $(1): neither xvfb-run nor Xvfb is installed."; \
	fi
endef

test-gui-headless: bin/test_gui
	$(call RUN_HEADLESS_GUI,bin/test_gui,)

# GTK3/GLib/fontconfig retain process-lifetime caches; disable LSan while
# keeping ASan, UBSan, and float-cast-overflow active across GUI interactions.
test-gui-sanitize: bin/test_gui_sanitize
	$(call RUN_HEADLESS_GUI,bin/test_gui_sanitize,ASAN_OPTIONS=detect_leaks=0)

# CLI, isolated fake-graph routing, and isolated real-env E2E targets
test-cli: $(TARGET)
	python3 test/test_cli.py

bin/test_pipewire_routing: $(call std_objs,$(PW_ROUTING_SRCS)) | bin
	$(CXX) $(CXXFLAGS) $(LDFLAGS) $(filter %.o,$^) $(PW_LIBS) -o $@

bin/test_pulse_routing: $(call std_objs,$(PULSE_ROUTING_SRCS)) | bin
	$(CXX) $(CXXFLAGS) $(LDFLAGS) $(filter %.o,$^) $(PULSE_LIBS) -o $@

bin/test_pipewire_routing_sanitize: $(call asan_objs,$(PW_ROUTING_SRCS)) | bin
	$(CXX) $(SANITIZE_FLAGS) $(LDFLAGS) $(filter %.o,$^) $(PW_LIBS) -o $@

bin/test_pulse_routing_sanitize: $(call asan_objs,$(PULSE_ROUTING_SRCS)) | bin
	$(CXX) $(SANITIZE_FLAGS) $(LDFLAGS) $(filter %.o,$^) $(PULSE_LIBS) -o $@

bin/test_pipewire_routing_tsan: $(call tsan_objs,$(PW_ROUTING_SRCS)) | bin
	$(CXX) $(TSAN_FLAGS) $(LDFLAGS) $(filter %.o,$^) $(PW_LIBS) -o $@

bin/test_pulse_routing_tsan: $(call tsan_objs,$(PULSE_ROUTING_SRCS)) | bin
	$(CXX) $(TSAN_FLAGS) $(LDFLAGS) $(filter %.o,$^) $(PULSE_LIBS) -o $@

test-routing: $(TARGET) bin/test_pipewire_routing bin/test_pulse_routing
	python3 test/test_pipewire_lifecycle.py
	python3 test/test_pipewire_routing.py
	python3 test/test_pulse_fake.py

test-routing-sanitize: bin/test_pipewire_routing_sanitize bin/test_pulse_routing_sanitize
	CROSSFEED_ROUTING_DRIVER="$(CURDIR)/bin/test_pipewire_routing_sanitize" python3 test/test_pipewire_routing.py
	CROSSFEED_PULSE_DRIVER="$(CURDIR)/bin/test_pulse_routing_sanitize" python3 test/test_pulse_fake.py

test-routing-tsan: bin/test_pipewire_routing_tsan bin/test_pulse_routing_tsan
	CROSSFEED_ROUTING_DRIVER="$(CURDIR)/bin/test_pipewire_routing_tsan" python3 test/test_pipewire_routing.py
	CROSSFEED_PULSE_DRIVER="$(CURDIR)/bin/test_pulse_routing_tsan" python3 test/test_pulse_fake.py

test-e2e: $(TARGET)
	@for script in $(E2E_SCRIPTS); do \
		echo "Running $$script..."; \
		python3 "$$script" || exit 1; \
	done

test-all: $(TARGET) $(UNIT_BINS) bin/test_rt $(SANITIZE_BINS) $(TSAN_BINS) \
          bin/test_pipewire_routing bin/test_pulse_routing bin/test_gui bin/render_response
	$(MAKE) test
	$(MAKE) test-rt
	$(MAKE) test-sanitize
	$(MAKE) test-tsan
	$(MAKE) test-cli
	$(MAKE) test-routing
	$(MAKE) test-e2e
	$(MAKE) test-gui-headless
	$(MAKE) preview

bench: $(TARGET)
	./$(TARGET) bench

bin/render_response: $(call std_objs,$(RENDER_RESPONSE_SRCS)) | bin
	$(CXX) $(CXXFLAGS) $(LDFLAGS) $(filter %.o,$^) -o $@

preview: bin/render_response
	python3 scripts/render-walkthrough.py

deb: $(TARGET)
	bash ./scripts/package.sh deb

rpm: $(TARGET)
	bash ./scripts/package.sh rpm

xbps: $(TARGET)
	bash ./scripts/package.sh xbps

pkg: $(TARGET)
	bash ./scripts/package.sh all

# Fails the build on a >2x steady-state regression vs the checked-in baseline.
# Absolute numbers are machine-class specific; see test/check_perf.py.
test-perf: $(TARGET)
	python3 test/check_perf.py

check-update:
	@bash ./scripts/update.sh --check

update upgrade:
	@bash ./scripts/update.sh

clean:
	rm -f src/*.o src/*.d src/ui/*.o src/ui/*.d test/*.o test/*.d $(TARGET) $(TEST_TARGET)
	rm -rf bin dist build

-include $(ALL_TRACKED_OBJS:.o=.d)

install: $(TARGET)
	install -d $(DESTDIR)$(BINDIR)
	install -m 755 $(TARGET) $(DESTDIR)$(BINDIR)/crossfeed
	install -d $(DESTDIR)$(DATADIR)/applications
	install -m 644 data/crossfeed.desktop $(DESTDIR)$(DATADIR)/applications/crossfeed.desktop
	install -d $(DESTDIR)$(DATADIR)/icons/hicolor/scalable/apps
	install -m 644 data/crossfeed.svg $(DESTDIR)$(DATADIR)/icons/hicolor/scalable/apps/crossfeed.svg
	install -d $(DESTDIR)$(DATADIR)/licenses/crossfeed
	install -m 644 LICENSE $(DESTDIR)$(DATADIR)/licenses/crossfeed/LICENSE

uninstall:
	rm -f $(DESTDIR)$(BINDIR)/crossfeed
	rm -f $(DESTDIR)$(DATADIR)/applications/crossfeed.desktop
	rm -f $(DESTDIR)$(DATADIR)/icons/hicolor/scalable/apps/crossfeed.svg
	rm -rf $(DESTDIR)$(DATADIR)/licenses/crossfeed
