CXX ?= g++
CXXFLAGS ?= -O3 -std=c++17 -Wall -Wextra -fno-math-errno -fno-trapping-math -pthread
VERSION ?= 2.8.0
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

ALL_CFLAGS := $(CXXFLAGS) $(PW_CFLAGS) $(PULSE_CFLAGS) $(ALSA_CFLAGS) $(GTK_CFLAGS) \
	-DCROSSFEED_VERSION='"$(VERSION)"' -MMD -MP
ALL_LIBS := $(PW_LIBS) $(PULSE_LIBS) $(ALSA_LIBS) $(GTK_LIBS) -pthread

SRCS = src/main.cpp \
       src/dsp.cpp \
       src/config.cpp \
       src/protocol.cpp \
       src/ipc.cpp \
       src/gui.cpp \
       src/gui_bridge.cpp \
       src/gui_tray.cpp \
       src/ui/window.cpp \
       src/ui/listening.cpp \
       src/ui/library.cpp \
       src/ui/response.cpp \
       src/audio_backend.cpp \
       src/pipewire_backend.cpp \
       src/pulse_backend.cpp \
       src/alsa_backend.cpp \
       src/benchmark.cpp

OBJS = $(SRCS:.cpp=.o)
TARGET = bin/crossfeed

.PHONY: all clean install uninstall bench deb rpm xbps pkg check-deps test test-rt test-tsan test-sanitize preview update upgrade check-update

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

$(TARGET): $(OBJS) | bin
	$(CXX) $(CXXFLAGS) $(LDFLAGS) $(OBJS) $(ALL_LIBS) -o $@

$(OBJS): Makefile | check-deps

%.o: %.cpp
	$(CXX) $(ALL_CFLAGS) -c $< -o $@

bin:
	mkdir -p bin

TEST_TARGET = bin/test_dsp
TEST_SRCS = test/test_dsp.cpp src/dsp.cpp src/config.cpp src/protocol.cpp

test: $(TEST_TARGET) bin/test_ipc bin/test_response bin/test_listening bin/test_protocol
	./$(TEST_TARGET)
	./bin/test_ipc
	./bin/test_response
	./bin/test_listening
	./bin/test_protocol


bin/test_listening: test/test_listening.cpp src/dsp.cpp src/config.cpp src/protocol.cpp $(wildcard src/*.hpp) Makefile | bin
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -Isrc test/test_listening.cpp src/dsp.cpp src/config.cpp src/protocol.cpp -o $@

bin/test_listening_sanitize: test/test_listening.cpp src/dsp.cpp src/config.cpp src/protocol.cpp $(wildcard src/*.hpp) Makefile | bin
	$(CXX) -O1 -g -std=c++17 -Wall -Wextra -pthread -fsanitize=address,undefined,float-cast-overflow -fno-omit-frame-pointer -Isrc test/test_listening.cpp src/dsp.cpp src/config.cpp src/protocol.cpp -o $@

bin/test_listening_tsan: test/test_listening.cpp src/dsp.cpp src/config.cpp src/protocol.cpp $(wildcard src/*.hpp) Makefile | bin
	$(CXX) -O1 -g -std=c++17 -Wall -Wextra -pthread -fsanitize=thread -fno-omit-frame-pointer -Isrc test/test_listening.cpp src/dsp.cpp src/config.cpp src/protocol.cpp -o $@

bin/test_protocol: test/test_protocol.cpp src/protocol.cpp src/protocol.hpp test/fixtures/status.json Makefile | bin
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -Isrc test/test_protocol.cpp src/protocol.cpp -o $@

bin/test_response: test/test_response.cpp src/dsp.cpp src/dsp.hpp src/response.hpp src/presets.hpp src/audio_math.hpp Makefile | bin
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -Isrc test/test_response.cpp src/dsp.cpp -o $@

GUI_SRCS = src/gui.cpp src/gui_bridge.cpp src/gui_tray.cpp src/ui/window.cpp src/ui/listening.cpp src/ui/library.cpp src/ui/response.cpp
bin/test_gui: test/test_gui.cpp $(GUI_SRCS) src/gui_app.hpp src/ipc.cpp src/dsp.cpp src/config.cpp src/protocol.cpp $(wildcard src/*.hpp) Makefile | bin
	$(CXX) $(CXXFLAGS) $(GTK_CFLAGS) $(LDFLAGS) -Isrc test/test_gui.cpp $(GUI_SRCS) src/ipc.cpp src/dsp.cpp src/config.cpp src/protocol.cpp $(GTK_LIBS) -o $@

# Use xvfb-run -a make test-gui on a headless machine. Preview mode never
# contacts the audio engine. GTK_THEME can select Adwaita, Adwaita:dark or Breeze.
.PHONY: test-gui
test-gui: bin/test_gui
	./bin/test_gui

bin/test_ipc: test/test_ipc.cpp src/ipc.cpp src/dsp.cpp src/config.cpp src/protocol.cpp $(wildcard src/*.hpp) Makefile | bin
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -Isrc test/test_ipc.cpp src/ipc.cpp src/dsp.cpp src/config.cpp src/protocol.cpp -o $@

bin/test_rt: test/test_rt.cpp src/dsp.cpp src/dsp.hpp src/audio_math.hpp Makefile | bin
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -Isrc test/test_rt.cpp src/dsp.cpp -Wl,--wrap=pthread_mutex_lock -o $@

test-rt: bin/test_rt
	./bin/test_rt

.PHONY: test-routing test-cli
test-cli: $(TARGET)
	python3 test/test_cli.py

bin/test_pipewire_routing: test/pipewire_routing_driver.cpp src/pipewire_backend.cpp src/pipewire_backend.hpp src/app_routing.hpp src/audio_backend.hpp src/dsp.cpp src/dsp.hpp src/protocol.cpp src/protocol.hpp Makefile | bin
	$(CXX) $(CXXFLAGS) $(PW_CFLAGS) $(LDFLAGS) -Isrc test/pipewire_routing_driver.cpp src/pipewire_backend.cpp src/dsp.cpp src/protocol.cpp $(PW_LIBS) -o $@

bin/test_pulse_routing: test/pulse_routing_driver.cpp src/pulse_backend.cpp src/pulse_backend.hpp src/audio_backend.hpp src/dsp.cpp src/dsp.hpp Makefile | bin
	$(CXX) $(CXXFLAGS) $(PULSE_CFLAGS) $(LDFLAGS) -Isrc test/pulse_routing_driver.cpp src/pulse_backend.cpp src/dsp.cpp $(PULSE_LIBS) -o $@

test-routing: $(TARGET) bin/test_pipewire_routing bin/test_pulse_routing
	python3 test/test_pipewire_lifecycle.py
	python3 test/test_pipewire_routing.py
	python3 test/test_pulse_fake.py

$(TEST_TARGET): $(TEST_SRCS) $(wildcard src/*.hpp) Makefile | bin
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -Isrc $(TEST_SRCS) -o $@

bin/test_dsp_tsan: $(TEST_SRCS) $(wildcard src/*.hpp) Makefile | bin
	$(CXX) -O1 -g -std=c++17 -Wall -Wextra -pthread -fsanitize=thread -fno-omit-frame-pointer -Isrc $(TEST_SRCS) -o $@

bin/test_ipc_tsan: test/test_ipc.cpp src/ipc.cpp src/dsp.cpp src/config.cpp src/protocol.cpp $(wildcard src/*.hpp) Makefile | bin
	$(CXX) -O1 -g -std=c++17 -Wall -Wextra -pthread -fsanitize=thread -fno-omit-frame-pointer -Isrc test/test_ipc.cpp src/ipc.cpp src/dsp.cpp src/config.cpp src/protocol.cpp -o $@

test-tsan: bin/test_dsp_tsan bin/test_ipc_tsan bin/test_listening_tsan
	./bin/test_dsp_tsan
	./bin/test_ipc_tsan
	./bin/test_listening_tsan

bin/test_dsp_sanitize: $(TEST_SRCS) $(wildcard src/*.hpp) Makefile | bin
	$(CXX) -O1 -g -std=c++17 -Wall -Wextra -pthread -fsanitize=address,undefined,float-cast-overflow -fno-omit-frame-pointer -Isrc $(TEST_SRCS) -o $@

bin/test_ipc_sanitize: test/test_ipc.cpp src/ipc.cpp src/dsp.cpp src/config.cpp src/protocol.cpp $(wildcard src/*.hpp) Makefile | bin
	$(CXX) -O1 -g -std=c++17 -Wall -Wextra -pthread -fsanitize=address,undefined,float-cast-overflow -fno-omit-frame-pointer -Isrc test/test_ipc.cpp src/ipc.cpp src/dsp.cpp src/config.cpp src/protocol.cpp -o $@

bin/test_protocol_sanitize: test/test_protocol.cpp src/protocol.cpp src/protocol.hpp Makefile | bin
	$(CXX) -O1 -g -std=c++17 -Wall -Wextra -pthread -fsanitize=address,undefined,float-cast-overflow -fno-omit-frame-pointer -Isrc test/test_protocol.cpp src/protocol.cpp -o $@

test-sanitize: bin/test_dsp_sanitize bin/test_ipc_sanitize bin/test_listening_sanitize bin/test_protocol_sanitize
	./bin/test_dsp_sanitize
	./bin/test_ipc_sanitize
	./bin/test_listening_sanitize
	./bin/test_protocol_sanitize

bench: $(TARGET)
	./$(TARGET) bench

bin/render_response: test/render_response.cpp src/dsp.cpp src/dsp.hpp src/presets.hpp src/audio_math.hpp Makefile | bin
	$(CXX) $(CXXFLAGS) $(LDFLAGS) -Isrc test/render_response.cpp src/dsp.cpp -o $@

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
.PHONY: test-perf
test-perf: $(TARGET)
	python3 test/check_perf.py

check-update:
	@bash ./scripts/update.sh --check

update upgrade:
	@bash ./scripts/update.sh

clean:
	rm -f $(OBJS) $(OBJS:.o=.d) $(TARGET) $(TEST_TARGET)
	rm -rf bin dist build

-include $(OBJS:.o=.d)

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
