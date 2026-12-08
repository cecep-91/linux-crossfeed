#include "ipc.hpp"
#include "presets.hpp"
#include "protocol.hpp"
#include "service.hpp"
#include "shutdown.hpp"
#include "user_presets.hpp"
#include "version.hpp"
#include <algorithm>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstring>
#include <dirent.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <limits>
#include <string>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace crossfeed;

namespace {

size_t count_open_fds() {
    DIR* dir = opendir("/proc/self/fd");
    if (!dir) return 0;
    size_t count = 0;
    while (readdir(dir) != nullptr) ++count;
    closedir(dir);
    return count;
}

bool has_tmp_artifacts(const std::string& dir_path) {
    std::error_code ec;
    if (!std::filesystem::exists(dir_path, ec)) return false;
    for (const auto& entry : std::filesystem::directory_iterator(dir_path, ec)) {
        const std::string name = entry.path().filename().string();
        if (name.find(".tmp-") != std::string::npos) return true;
    }
    return false;
}

class TestBackend : public AudioBackend {
public:
    bool init(CrossfeedDSP*, const std::string&, uint32_t, uint32_t) override { return true; }
    bool run() override { return true; }
    void stop() override { stopped.store(true); }
    std::string get_backend_name() const override { return "test"; }
    std::string get_active_target() const override { return "test-sink"; }
    std::string get_requested_target() const override {
        std::lock_guard<std::mutex> lock(mu);
        return requested_target;
    }
    std::string get_output_state() const override { return "waiting"; }
    void set_excluded_apps(const std::vector<std::string>& apps) override {
        std::lock_guard<std::mutex> lock(mu);
        excluded = apps;
    }
    std::vector<std::pair<std::string, bool>> app_statuses() override {
        std::lock_guard<std::mutex> lock(mu);
        return {{"Firefox", std::find(excluded.begin(), excluded.end(), "Firefox") != excluded.end()},
                {"mpv", std::find(excluded.begin(), excluded.end(), "mpv") != excluded.end()}};
    }
    std::vector<SinkDevice> list_sinks() override {
        return {
            {"usb.dac", "USB \"Hi-Fi\" DAC", true},
            {"analog.speaker", "Built-in\tSpeaker", false},
        };
    }
    bool set_target(const std::string& target) override {
        if (target == "invalid") return false;
        for (char c : target) {
            const unsigned char u = static_cast<unsigned char>(c);
            if (!std::isalnum(u) && c != '_' && c != '-' && c != '.' && c != ':' && c != ' ')
                return false;
        }
        std::lock_guard<std::mutex> lock(mu);
        requested_target = target.empty() ? "auto" : target;
        return true;
    }
    uint32_t get_sample_rate() const override { return reported_rate.load(); }
    uint32_t get_buffer_frames() const override { return 1024; }
    uint32_t get_reported_latency_us() const override { return 5333; }
    bool is_running() const override { return !stopped.load(); }

    mutable std::mutex mu;
    std::vector<std::string> excluded;
    std::string requested_target = "auto";
    std::atomic<uint32_t> reported_rate{48000};
    std::atomic<bool> stopped{false};
};

int dial_raw(const std::string& socket_path) {
    struct sockaddr_un addr{};
    addr.sun_family = AF_UNIX;
    assert(socket_path.size() < sizeof(addr.sun_path));
    std::memcpy(addr.sun_path, socket_path.data(), socket_path.size());
    const int fd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    assert(fd >= 0);
    assert(connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0);
    return fd;
}

std::string drain_raw(int fd) {
    std::string response;
    char buf[512];
    while (true) {
        const ssize_t n = read(fd, buf, sizeof(buf));
        if (n > 0) {
            response.append(buf, static_cast<size_t>(n));
            continue;
        }
        if (n < 0 && errno == EINTR) continue;
        break;
    }
    close(fd);
    return response;
}

void test_socket_lifecycle_and_safety(const std::string& directory) {
    CrossfeedDSP dsp;
    TestBackend backend;
    ConfigState config;
    IpcServer server(&dsp, &backend, &config);

    std::string resp;
    // Empty and oversized socket paths must fail without creating truncated files.
    assert(!server.start(""));
    assert(!IpcClient::send_command("", "PING", resp));
    const std::string long_path = directory + "/" + std::string(140, 's') + ".sock";
    assert(!server.start(long_path));
    assert(!IpcClient::send_command(long_path, "PING", resp));

    // Missing parent runtime directory fails cleanly with no FD leak.
    const size_t fds_before = count_open_fds();
    assert(!server.start(directory + "/missing_dir/control.sock"));
    assert(count_open_fds() == fds_before);

    // Existing regular file at socket path must NOT be unlinked!
    const std::string reg_file = directory + "/important_regular_file";
    {
        std::ofstream out(reg_file);
        out << "do-not-delete";
    }
    assert(!server.start(reg_file));
    assert(std::filesystem::exists(reg_file));
    std::filesystem::remove(reg_file);

    // Read-only directory (skip when running as root since root bypasses 0500).
    if (geteuid() != 0) {
        const std::string ro_dir = directory + "/readonly_rt";
        std::filesystem::create_directories(ro_dir);
        assert(chmod(ro_dir.c_str(), 0500) == 0);
        assert(!server.start(ro_dir + "/control.sock"));
        assert(chmod(ro_dir.c_str(), 0700) == 0);
        std::filesystem::remove_all(ro_dir);
    }

    // Stale Unix socket recovery: create an orphaned AF_UNIX socket inode on disk.
    const std::string stale_sock = directory + "/stale.sock";
    {
        const int orphan = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        assert(orphan >= 0);
        struct sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::memcpy(addr.sun_path, stale_sock.data(), stale_sock.size());
        assert(bind(orphan, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0);
        close(orphan); // Socket path remains on disk with no listener.
        assert(std::filesystem::exists(stale_sock));
    }
    assert(server.start(stale_sock));
    struct stat st{};
    assert(stat(stale_sock.c_str(), &st) == 0);
    assert((st.st_mode & 0777) == 0600);
    assert(IpcClient::send_command(stale_sock, "PING", resp) && resp == "PONG");

    // Live socket protection: a second IpcServer must NOT steal a live engine's socket.
    IpcServer contender(&dsp, &backend, &config);
    assert(!contender.start(stale_sock));
    assert(IpcClient::send_command(stale_sock, "PING", resp) && resp == "PONG");

    // Restarting the same server instance cleans up previous resources cleanly.
    const std::string second_sock = directory + "/second.sock";
    assert(server.start(second_sock));
    assert(!std::filesystem::exists(stale_sock));
    assert(IpcClient::send_command(second_sock, "PING", resp) && resp == "PONG");
    server.stop();
    server.stop(); // Idempotent double-stop.
    assert(!std::filesystem::exists(second_sock));
    assert(count_open_fds() == fds_before);

    // Client against dead accept-and-close or hung server must return false.
    const std::string silent_sock = directory + "/silent.sock";
    {
        const int sfd = ::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
        assert(sfd >= 0);
        struct sockaddr_un addr{};
        addr.sun_family = AF_UNIX;
        std::memcpy(addr.sun_path, silent_sock.data(), silent_sock.size());
        assert(bind(sfd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0);
        assert(listen(sfd, 4) == 0);

        // Case 1: Server accepts and immediately closes with 0 bytes.
        std::thread immediate_close([sfd] {
            const int c = accept(sfd, nullptr, nullptr);
            if (c >= 0) close(c);
        });
        resp = "untouched";
        assert(!IpcClient::send_command(silent_sock, "PING", resp));
        assert(resp == "untouched");
        immediate_close.join();

        // Case 2: Server accepts and stalls past client receive timeout (500 ms).
        std::thread hung_peer([sfd] {
            const int c = accept(sfd, nullptr, nullptr);
            if (c >= 0) {
                char buf[32];
                (void)read(c, buf, sizeof(buf));
                std::this_thread::sleep_for(std::chrono::milliseconds(650));
                close(c);
            }
        });
        assert(!IpcClient::send_command(silent_sock, "STATUS", resp));
        hung_peer.join();

        close(sfd);
        unlink(silent_sock.c_str());
    }
}

void test_config_and_presets_and_service(const std::string& directory) {
    const std::string cfg_root = directory + "/cfg_suite";
    setenv("XDG_CONFIG_HOME", cfg_root.c_str(), 1);

    // Config: non-finite floats and invalid strings sanitize cleanly on save and round-trip.
    {
        ConfigState dirty;
        dirty.level_db = std::numeric_limits<float>::quiet_NaN();
        dirty.freq_hz = std::numeric_limits<float>::infinity();
        dirty.delay_us = -std::numeric_limits<float>::infinity();
        dirty.preamp_db = 999.0f;
        dirty.backend = "nonexistent_backend";
        dirty.target_sink = "bad\"quote";
        dirty.alsa_in_device = "bad\\slash";
        dirty.sample_rate = 123;
        dirty.buffer_frames = 0;
        dirty.excluded_apps = {"ValidApp", "bad$app", std::string(70, 'x')};
        assert(Config::save_state(dirty));
        assert(!has_tmp_artifacts(Config::get_config_dir()));

        std::ifstream raw_in(Config::get_state_file_path());
        std::string raw_json((std::istreambuf_iterator<char>(raw_in)), std::istreambuf_iterator<char>());
        protocol::Json parsed_state;
        assert(protocol::parse(raw_json, parsed_state) && parsed_state.is(protocol::Json::Type::Object));

        ConfigState clean;
        assert(Config::load_state(clean));
        assert(clean.level_db == DEFAULT_LEVEL_DB);
        assert(clean.freq_hz == DEFAULT_FREQ_HZ);
        assert(clean.delay_us == DEFAULT_DELAY_US);
        assert(clean.preamp_db == 12.0f);
        assert(clean.backend == "auto");
        assert(clean.target_sink == "auto");
        assert(clean.alsa_in_device == "default");
        assert(clean.sample_rate == 48000);
        assert(clean.buffer_frames == 256);
        assert(clean.excluded_apps.size() == 1 && clean.excluded_apps[0] == "ValidApp");
    }

    // Config: oversized (> 64 KiB) or hostile state.json preserves defaults safely.
    {
        {
            std::ofstream huge(Config::get_state_file_path(), std::ios::binary);
            huge << "{\"level_db\":-5,\"pad\":\"" << std::string(70000, 'A') << "\"}";
        }
        ConfigState defaults;
        assert(Config::load_state(defaults));
        assert(defaults.level_db == DEFAULT_LEVEL_DB);

        {
            std::ofstream hostile(Config::get_state_file_path());
            hostile << "{\"backend\":\"evil\",\"target_sink\":\"x$(id)\",\"alsa_in_device\":\"a;b\"}";
        }
        ConfigState guarded;
        assert(Config::load_state(guarded));
        assert(guarded.backend == "auto");
        assert(guarded.target_sink == "auto");
        assert(guarded.alsa_in_device == "default");
    }

    // Config: atomic rollback when directory is read-only leaves existing state.json intact.
    if (geteuid() != 0) {
        ConfigState pinned;
        pinned.level_db = -11.5f;
        assert(Config::save_state(pinned));
        const std::string dir = Config::get_config_dir();
        assert(chmod(dir.c_str(), 0500) == 0);
        ConfigState blocked;
        blocked.level_db = -25.0f;
        assert(!Config::save_state(blocked));
        assert(chmod(dir.c_str(), 0700) == 0);
        assert(!has_tmp_artifacts(dir));
        ConfigState preserved;
        assert(Config::load_state(preserved) && preserved.level_db == -11.5f);
    }

    // UserPresets: empty library save/load (deleting the last user preset), CRLF,
    // Unicode/quotes/backslashes, 128-preset boundary, invalid UTF-8, atomic rollback.
    {
        std::string err;
        std::vector<UserPreset> out;
        const std::string pfile = UserPresets::path();

        // Empty collection round-trip (0 saved presets after deleting last entry).
        assert(UserPresets::save(pfile, {}, err));
        assert(UserPresets::load(pfile, out, err) && out.empty());

        // CRLF v1, v2, and v3 files with blank/whitespace lines and Unicode/escaped quotes.
        assert(UserPresets::decode(
            "CROSSFEED_PRESETS 3\r\n   \r\n\"Café \\\"Studio\\\" \\\\ 🎧\" -12.5 850 120 -3.5 1\r\n",
            out, err));
        assert(out.size() == 1);
        assert(out[0].name == "Café \"Studio\" \\ 🎧");
        assert(out[0].params.level_db == -12.5f && out[0].params.freq_hz == 850.0f);
        assert(out[0].params.delay_us == 120.0f && out[0].params.preamp_db == -3.5f);
        assert(out[0].params.limiter);

        assert(UserPresets::decode(
            "CROSSFEED_PRESETS 1\r\n\"Legacy CRLF\" -10 700 250 1500 -2 3200 1 -3\r\n",
            out, err));
        assert(out.size() == 1 && out[0].params.delay_us == 250.0f && !out[0].params.limiter);

        // Exact 80-byte name boundary and 128-preset max boundary.
        std::vector<UserPreset> max_lib;
        for (int i = 0; i < 128; ++i) {
            UserPreset up;
            up.name = (i == 0) ? std::string(80, 'A') : ("Preset #" + std::to_string(i));
            up.params.level_db = -30.0f + static_cast<float>(i % 28);
            up.params.freq_hz = 200.0f + static_cast<float>((i * 13) % 1801);
            up.params.delay_us = static_cast<float>((i * 7) % 501);
            up.params.preamp_db = -24.0f + static_cast<float>(i % 37);
            up.params.limiter = (i % 2) == 0;
            max_lib.push_back(up);
        }
        assert(UserPresets::save(pfile, max_lib, err));
        assert(UserPresets::load(pfile, out, err) && out.size() == 128);
        assert(out[0].name.size() == 80);

        // 129 presets rejected on both save and decode.
        auto over_lib = max_lib;
        over_lib.push_back({"Preset #128", FilterParams{}});
        assert(!UserPresets::save(pfile, over_lib, err));
        assert(!UserPresets::decode(UserPresets::encode(over_lib), out, err));
        assert(out.size() == 128); // Output unmodified on failed decode.

        // Name validation: empty, >80 bytes, whitespace-only, control bytes, invalid UTF-8.
        assert(!UserPresets::valid_name(""));
        assert(!UserPresets::valid_name("    "));
        assert(!UserPresets::valid_name(std::string(81, 'A')));
        assert(!UserPresets::valid_name("bad\x7fname"));
        assert(!UserPresets::valid_name("bad\nname"));
        assert(!UserPresets::valid_name(std::string("nul\0byte", 8)));
        assert(!UserPresets::valid_name("\xFF\xFE"));             // Invalid lead bytes
        assert(!UserPresets::valid_name("\xC0\xAF"));             // Overlong 2-byte
        assert(!UserPresets::valid_name("\xE0\x80\xAF"));         // Overlong 3-byte
        assert(!UserPresets::valid_name("\xED\xA0\x80"));         // UTF-16 surrogate U+D800
        assert(!UserPresets::valid_name("\xF0\x80\x80\xAF"));     // Overlong 4-byte
        assert(!UserPresets::valid_name("\xF4\x90\x80\x80"));     // > U+10FFFF
        assert(!UserPresets::valid_name("\xE2\x82"));             // Truncated 3-byte

        // Malformed lines: unquoted name, out-of-range params, invalid limiter, trailing garbage.
        const char* bad_preset_docs[] = {
            "",
            "CROSSFEED_PRESETS 0\n",
            "CROSSFEED_PRESETS 3\nunquoted -10 700 0 0 0\n",
            "CROSSFEED_PRESETS 3\n\"p\" -30.1 700 0 0 0\n",
            "CROSSFEED_PRESETS 3\n\"p\" -2.9 700 0 0 0\n",
            "CROSSFEED_PRESETS 3\n\"p\" -10 199.9 0 0 0\n",
            "CROSSFEED_PRESETS 3\n\"p\" -10 2000.1 0 0 0\n",
            "CROSSFEED_PRESETS 3\n\"p\" -10 700 -0.1 0 0\n",
            "CROSSFEED_PRESETS 3\n\"p\" -10 700 500.1 0 0\n",
            "CROSSFEED_PRESETS 3\n\"p\" -10 700 0 -24.1 0\n",
            "CROSSFEED_PRESETS 3\n\"p\" -10 700 0 12.1 0\n",
            "CROSSFEED_PRESETS 3\n\"p\" -10 700 0 0 2\n",
            "CROSSFEED_PRESETS 3\n\"p\" -10 700 0 0 0 trailing\n",
            "CROSSFEED_PRESETS 3\n\"unterminated -10 700 0 0 0\n",
        };
        for (const char* bad_doc : bad_preset_docs) {
            assert(!UserPresets::decode(bad_doc, out, err));
        }

        // Loading a directory path fails cleanly.
        assert(!UserPresets::load(Config::get_config_dir(), out, err));

        // Read-only dir atomic rollback for UserPresets::save and write_file_if.
        if (geteuid() != 0) {
            const std::string dir = Config::get_config_dir();
            assert(chmod(dir.c_str(), 0500) == 0);
            assert(!UserPresets::save(pfile, {{"Blocked", FilterParams{}}}, err));
            assert(!write_file_if(dir + "/unit.service", CROSSFEED_UNIT_TEMPLATE));
            assert(chmod(dir.c_str(), 0700) == 0);
            assert(!has_tmp_artifacts(dir));
            assert(UserPresets::load(pfile, out, err) && out.size() == 128);
        }
    }

    // service.hpp atomic write_file_if & path helpers.
    {
        const std::string unit = systemd_unit_path();
        const std::string desktop = autostart_desktop_path();
        assert(unit == cfg_root + "/systemd/user/crossfeed.service");
        assert(desktop == cfg_root + "/autostart/crossfeed.desktop");
        assert(!write_file_if("", "x"));
        assert(write_file_if(unit, CROSSFEED_UNIT_TEMPLATE));
        assert(autostart_enabled() == false);
        assert(write_file_if(desktop, "[Desktop Entry]\nType=Application\n"));
        assert(autostart_enabled() == true);
    }

    setenv("XDG_CONFIG_HOME", directory.c_str(), 1);
}

} // namespace

int main() {
    char temporary[] = "/tmp/crossfeed-ipc-XXXXXX";
    const char* directory = mkdtemp(temporary);
    assert(directory);
    const char* old_config = std::getenv("XDG_CONFIG_HOME");
    const std::string old_value = old_config ? old_config : "";
    const bool had_config = old_config != nullptr;
    setenv("XDG_CONFIG_HOME", directory, 1);

    // 1. Socket lifecycle, stale recovery, regular-file safety, permissions, timeouts.
    test_socket_lifecycle_and_safety(directory);

    // 2. Config, UserPresets, and service.hpp exhaustive tests.
    test_config_and_presets_and_service(directory);

    // 3. Full IPC server + ShutdownSignals/ShutdownWatcher integration & stress.
    {
        ShutdownSignals signals; // Before any threads are spawned.
        TestBackend backend;
        ShutdownWatcher watcher(signals, backend);
        CrossfeedDSP dsp;
        ConfigState config;
        IpcServer server(&dsp, &backend, &config);
        server.set_stop_callback([&backend] { backend.stop(); });
        const std::string socket = std::string(directory) + "/control.sock";
        const size_t base_fds = count_open_fds();
        assert(server.start(socket));

        auto send = [&](const std::string& command) {
            std::string response;
            assert(IpcClient::send_command(socket, command, response));
            return response;
        };

        assert(send("PING") == "PONG");
        {
            protocol::Json hello;
            assert(protocol::parse(send("HELLO"), hello));
            assert(hello.numeric("proto") == 1);
            assert(hello.text("engine") == CROSSFEED_VERSION_STRING);
        }

        // STATUS structure, latency, and unsupported-rate passthrough reporting.
        {
            protocol::Json st;
            assert(protocol::parse(send("STATUS"), st));
            assert(st.text("output_state") == "waiting");
            assert(st.numeric("buffer_frames") == 1024);
            assert(std::abs(st.numeric("latency_ms") - 5.33) < 0.02);
            assert(!st.flag("passthrough", true));

            backend.reported_rate.store(384000);
            assert(protocol::parse(send("STATUS"), st) && st.flag("passthrough"));
            backend.reported_rate.store(48000);
        }

        // SINKS JSON escaping and active sink reporting.
        {
            protocol::Json sinks_doc;
            assert(protocol::parse(send("SINKS"), sinks_doc));
            assert(sinks_doc.text("active") == "test-sink");
            const auto* arr = sinks_doc.find("sinks");
            assert(arr && arr->is(protocol::Json::Type::Array) && arr->array.size() == 2);
            assert(arr->array[0].text("description") == "USB \"Hi-Fi\" DAC");
            assert(arr->array[0].flag("default"));
            assert(arr->array[1].text("description") == "Built-in\tSpeaker");
        }

        // TARGET valid, empty -> auto, invalid, and shell-injection rejection.
        const auto target_response = send("TARGET usb.dac");
        assert(target_response.find("\"requested_target\": \"usb.dac\"") != std::string::npos);
        ConfigState saved_target;
        assert(Config::load_state(saved_target) && saved_target.target_sink == "usb.dac");
        assert(send("TARGET invalid").find("error") != std::string::npos);
        assert(Config::load_state(saved_target) && saved_target.target_sink == "usb.dac");
        assert(send("TARGET").find("error") == std::string::npos);
        assert(Config::load_state(saved_target) && saved_target.target_sink == "auto");
        assert(send("TARGET auto").find("error") == std::string::npos);

        // TOGGLE / ON / OFF commands and persistence.
        assert(send("OFF").find("\"enabled\": false") != std::string::npos);
        assert(!dsp.is_enabled());
        assert(send("ON").find("\"enabled\": true") != std::string::npos);
        assert(dsp.is_enabled());
        assert(send("TOGGLE").find("\"enabled\": false") != std::string::npos);
        assert(send("TOGGLE").find("\"enabled\": true") != std::string::npos);

        // Transactional SET error paths leave generation and config untouched.
        auto before = dsp.get_params();
        for (const char* command : {"SET", "SET   ", "SET =1", "SET level=", "SET level",
                                    "SET level=-20 delay=nan", "SET freq=inf", "SET preamp=-inf",
                                    "SET freq=123junk", "SET limiter=maybe", "SET trim=-2",
                                    "SET bogus=1", "SET level=inf freq=1e999"}) {
            assert(send(command).find("error") != std::string::npos);
            assert(dsp.get_params().generation == before.generation);
            assert(config.level_db == DEFAULT_LEVEL_DB);
        }

        // All SET aliases and boolean spellings.
        assert(send("SET level_db=-14 freq_hz=800 delay_us=200 preamp_db=-3 enabled=on safety=true")
                   .find("error") == std::string::npos);
        assert(dsp.get_level_db() == -14.0f && dsp.get_freq_hz() == 800.0f && dsp.get_delay_us() == 200.0f);
        assert(dsp.get_params().preamp_db == -3.0f && dsp.is_enabled() && dsp.get_limiter());
        assert(send("SET enabled=off limiter=false").find("error") == std::string::npos);
        assert(!dsp.is_enabled() && !dsp.get_limiter());
        assert(send("SET enabled=1 limiter=1 preamp=-6").find("error") == std::string::npos);

        // Every built-in PRESET plus invalid/empty PRESET commands.
        for (const auto& preset : g_presets) {
            const std::string res = send(std::string("PRESET ") + preset.id);
            protocol::Json doc;
            assert(protocol::parse(res, doc));
            assert(doc.text("preset") == preset.name);
            assert(dsp.get_limiter()); // Presets never clobber limiter or preamp.
        }
        assert(send("PRESET").find("unknown_preset") != std::string::npos);
        assert(send("PRESET   ").find("unknown_preset") != std::string::npos);
        assert(send("PRESET nope").find("unknown_preset") != std::string::npos);
        assert(send("PRESET meier").find("Jan Meier") != std::string::npos);

        // A/B comparison slots A and B, empty_slot errors, and STATUS slot fields.
        assert(send("AB A").find("empty_slot") != std::string::npos);
        assert(send("AB B").find("empty_slot") != std::string::npos);
        assert(send("AB STORE A").find("\"slot_a\": true") != std::string::npos);
        assert(send("SET level=-20 freq=1200 delay=150 limiter=0").find("error") == std::string::npos);
        assert(send("AB STORE B").find("\"slot_b\": true") != std::string::npos);
        {
            protocol::Json st;
            assert(protocol::parse(send("STATUS"), st));
            assert(st.flag("slot_a") && st.flag("slot_b"));
            assert(!st.flag("slot_a_active") && st.flag("slot_b_active"));
            assert(st.numeric("slot_b_level_db") == -20.0);
        }
        assert(send("AB A").find("error") == std::string::npos);
        assert(dsp.get_level_db() == -9.5f && dsp.get_limiter());
        assert(send("AB B").find("error") == std::string::npos);
        assert(dsp.get_level_db() == -20.0f && !dsp.get_limiter());
        assert(send("AB DRY").find("\"enabled\": false") != std::string::npos);
        assert(send("ON").find("\"enabled\": true") != std::string::npos);

        // Split byte-by-byte stream delivery, truncated frames, NUL bytes, oversized frames,
        // abrupt client disconnect mid-write, and stalled client non-blocking isolation.
        {
            // 1. Byte-by-byte delivery with CRLF.
            const int byte_fd = dial_raw(socket);
            const std::string slow_cmd = "SET level=-16.5 freq=950 delay=110\r\n";
            for (char ch : slow_cmd) {
                assert(write(byte_fd, &ch, 1) == 1);
                usleep(400);
            }
            protocol::Json byte_doc;
            assert(protocol::parse(drain_raw(byte_fd), byte_doc));
            assert(byte_doc.find("error") == nullptr);
            assert(dsp.get_level_db() == -16.5f && dsp.get_freq_hz() == 950.0f);

            // 2. Truncated frame without newline (e.g. client crashed mid-write of "-30\n" at "-3"):
            // server MUST reject as bad_request and MUST NOT mutate DSP state to -3 dB!
            const int trunc_fd = dial_raw(socket);
            assert(write(trunc_fd, "SET level=-3", 12) == 12);
            shutdown(trunc_fd, SHUT_WR);
            const std::string trunc_reply = drain_raw(trunc_fd);
            assert(trunc_reply.find("bad_request") != std::string::npos);
            assert(dsp.get_level_db() == -16.5f);

            // 3. Abrupt disconnect mid-write (immediate close without shutdown/read) + mid-reply close.
            for (int i = 0; i < 8; ++i) {
                const int drop_fd = dial_raw(socket);
                (void)::send(drop_fd, "SET level=-5", 12, MSG_NOSIGNAL);
                close(drop_fd);

                const int unread_fd = dial_raw(socket);
                (void)::send(unread_fd, "STATUS\n", 7, MSG_NOSIGNAL);
                close(unread_fd);
            }
            assert(dsp.get_level_db() == -16.5f);
            assert(send("PING") == "PONG");

            // 4. Embedded NUL byte and empty/whitespace-only frames -> bad_request.
            const int nul_fd = dial_raw(socket);
            const std::string nul_frame("PING\0STOP\n", 10);
            assert(::send(nul_fd, nul_frame.data(), nul_frame.size(), MSG_NOSIGNAL) == 10);
            assert(drain_raw(nul_fd).find("bad_request") != std::string::npos);
            assert(!backend.stopped.load());

            const int empty_line_fd = dial_raw(socket);
            assert(::send(empty_line_fd, "   \r\n", 5, MSG_NOSIGNAL) == 5);
            assert(drain_raw(empty_line_fd).find("bad_request") != std::string::npos);

            // 5. Exact 4096-byte frame boundary: 4096 bytes parses as command, 4097 bytes -> bad_request.
            const int exact_fd = dial_raw(socket);
            const std::string exact_cmd = std::string(4096, 'X') + "\n";
            assert(::send(exact_fd, exact_cmd.data(), exact_cmd.size(), MSG_NOSIGNAL) ==
                   static_cast<ssize_t>(exact_cmd.size()));
            assert(drain_raw(exact_fd).find("unknown command") != std::string::npos);

            const int over_fd = dial_raw(socket);
            const std::string over_cmd = std::string(4097, 'X') + "\n";
            assert(::send(over_fd, over_cmd.data(), over_cmd.size(), MSG_NOSIGNAL) ==
                   static_cast<ssize_t>(over_cmd.size()));
            assert(drain_raw(over_fd).find("bad_request") != std::string::npos);

            // 6. Multi-line pipeline on one connection: only first line executes.
            const int mixed = dial_raw(socket);
            const std::string payload = "PING\nSTOP\n";
            assert(::send(mixed, payload.data(), payload.size(), MSG_NOSIGNAL) ==
                   static_cast<ssize_t>(payload.size()));
            assert(drain_raw(mixed).find("PONG") == 0);
            assert(!backend.stopped.load());

            // 7. Slow/stalled clients must NOT head-of-line block healthy concurrent clients!
            std::vector<int> stalled;
            for (int i = 0; i < 6; ++i) {
                const int sfd = dial_raw(socket);
                assert(::send(sfd, "SET level=-9", 12, MSG_NOSIGNAL) == 12); // No newline!
                stalled.push_back(sfd);
            }
            const auto t0 = std::chrono::steady_clock::now();
            for (int i = 0; i < 10; ++i) {
                assert(send("PING") == "PONG");
            }
            const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - t0).count();
            assert(elapsed_ms < 250); // Healthy clients finished well before 500 ms stall timeout!
            std::this_thread::sleep_for(std::chrono::milliseconds(600));
            for (int sfd : stalled) close(sfd);
            assert(dsp.get_level_db() == -16.5f); // None of the timed-out partial frames ran!
        }

        // Temporary 8 kHz Nyquist clamp preserves pristine requested cutoff.
        dsp.request_sample_rate(8000);
        assert(dsp.service_sample_rate());
        assert(send("SET freq=2000").find("error") == std::string::npos);
        assert(dsp.get_requested_params().freq_hz == 2000.0f);
        dsp.request_sample_rate(48000);
        assert(dsp.service_sample_rate());
        assert(dsp.get_params().freq_hz == 2000.0f);

        // Per-application exclusion policy including 32-app cap and invalid names.
        {
            assert(send("EXCLUDE").find("invalid_app_name") != std::string::npos);
            assert(send("INCLUDE").find("invalid_app_name") != std::string::npos);
            assert(send("EXCLUDE bad$name").find("invalid_app_name") != std::string::npos);
            assert(send("TARGET a\"; rm -rf /").find("failed_to_set_target") != std::string::npos);
            assert(send("TARGET $(reboot)").find("failed_to_set_target") != std::string::npos);

            for (int i = 0; i < 35; ++i) {
                const std::string app = "App_" + std::to_string(i);
                assert(send("EXCLUDE " + app).find("error") == std::string::npos);
            }
            ConfigState capped;
            assert(Config::load_state(capped) && capped.excluded_apps.size() == 32);
            for (int i = 0; i < 35; ++i) {
                send("INCLUDE App_" + std::to_string(i));
            }
            assert(Config::load_state(capped) && capped.excluded_apps.empty());
        }

        // METERS telemetry: clipping, NaN input sanitization flag, limiter gain reduction, and reset.
        {
            assert(send("SET limiter=1 preamp=6").find("error") == std::string::npos);
            std::vector<float> in(512 * 2, 0.9f), out(512 * 2);
            in[0] = 1.25f;
            in[2] = std::numeric_limits<float>::quiet_NaN();
            dsp.process_interleaved(in.data(), out.data(), 512);
            protocol::Json mdoc;
            assert(protocol::parse(send("METERS"), mdoc));
            for (const char* key : {"in_l", "in_r", "out_l", "out_r", "env_in_l", "env_in_r",
                                    "env_out_l", "env_out_r", "hold_in_l", "hold_in_r",
                                    "hold_out_l", "hold_out_r", "rms_out", "tp_in", "tp_out",
                                    "clip_in", "clip_out", "input_invalid", "gr_db"}) {
                assert(mdoc.find(key) != nullptr);
            }
            assert(mdoc.flag("clip_in"));
            assert(mdoc.flag("input_invalid"));
            assert(mdoc.numeric("gr_db", -1.0) >= 0.0);

            assert(send("METERS RESET").find("error") == std::string::npos);
            std::fill(in.begin(), in.end(), 0.0f);
            dsp.process_interleaved(in.data(), out.data(), 256);
            assert(protocol::parse(send("METERS"), mdoc));
            assert(!mdoc.flag("clip_in") && !mdoc.flag("input_invalid"));
        }

        // Concurrent client flood: 48 threads x 8 commands = 384 concurrent RPCs.
        {
            constexpr int kThreads = 48;
            constexpr int kOpsPerThread = 8;
            std::vector<std::thread> clients;
            std::atomic<int> healthy{0};
            for (int t = 0; t < kThreads; ++t) {
                clients.emplace_back([&, t] {
                    for (int op = 0; op < kOpsPerThread; ++op) {
                        std::string r;
                        const int kind = (t + op) % 4;
                        if (kind == 0) {
                            if (IpcClient::send_command(socket, "PING", r) && r == "PONG")
                                healthy.fetch_add(1);
                        } else if (kind == 1) {
                            protocol::Json doc;
                            if (IpcClient::send_command(socket, "STATUS", r) && protocol::parse(r, doc))
                                healthy.fetch_add(1);
                        } else if (kind == 2) {
                            protocol::Json doc;
                            if (IpcClient::send_command(socket, "METERS", r) && protocol::parse(r, doc))
                                healthy.fetch_add(1);
                        } else {
                            const std::string cmd = "SET level=" + std::to_string(-20 + (op % 10));
                            protocol::Json doc;
                            if (IpcClient::send_command(socket, cmd, r) &&
                                protocol::parse(r, doc) && doc.find("error") == nullptr)
                                healthy.fetch_add(1);
                        }
                    }
                });
            }
            for (auto& th : clients) th.join();
            assert(healthy.load() == kThreads * kOpsPerThread);
        }

        for (int i = 0; i < 4; ++i) assert(send("STOP").find("stopping") != std::string::npos);
        assert(backend.stopped.load());
        server.stop();

        // Verify zero leaked file descriptors after all socket floods and disconnects.
        assert(count_open_fds() == base_fds);

        // ShutdownWatcher + ShutdownSignals: burst of SIGTERM + SIGINT requests stop,
        // and queued signals after watcher destruction are drained before unmasking!
        backend.stopped.store(false);
        assert(kill(getpid(), SIGTERM) == 0);
        assert(kill(getpid(), SIGINT) == 0);
        for (int i = 0; i < 100 && !backend.stopped.load(); ++i)
            std::this_thread::sleep_for(std::chrono::milliseconds(5));
        assert(backend.stopped.load());
    } // ~ShutdownWatcher joins; let's also verify a pending signal queued right before ~ShutdownSignals:
    {
        ShutdownSignals sig2;
        assert(kill(getpid(), SIGTERM) == 0);
        assert(kill(getpid(), SIGINT) == 0);
    } // ~ShutdownSignals drains both queued signals before restoring mask — process stays alive!

    std::filesystem::remove_all(directory);
    if (had_config) setenv("XDG_CONFIG_HOME", old_value.c_str(), 1);
    else unsetenv("XDG_CONFIG_HOME");
    std::cout << "PASS: exhaustive IPC commands, byte-stream/truncated/oversized/NUL framing, 48-thread flood, stale-socket/FD safety, Config/UserPresets/service atomicity, and signalfd drain verified.\n";
    return 0;
}
