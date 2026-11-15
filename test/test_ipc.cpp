#include "ipc.hpp"
#include "protocol.hpp"
#include "shutdown.hpp"
#include <atomic>
#include <thread>
#include <vector>
#include <sys/socket.h>
#include <sys/un.h>
#include <cassert>
#include <cstring>
#include <chrono>
#include <filesystem>
#include <iostream>
#include <unistd.h>

using namespace crossfeed;

class TestBackend : public AudioBackend {
public:
    bool init(CrossfeedDSP*, const std::string&, uint32_t, uint32_t) override { return true; }
    bool run() override { return true; }
    void stop() override { stopped.store(true); }
    std::string get_backend_name() const override { return "test"; }
    std::string get_active_target() const override { return "test-sink"; }
    std::string get_requested_target() const override { return requested_target; }
    std::string get_output_state() const override { return "waiting"; }
    void set_excluded_apps(const std::vector<std::string>& apps) override { excluded = apps; }
    std::vector<std::pair<std::string, bool>> app_statuses() override {
        return {{"Firefox", std::find(excluded.begin(), excluded.end(), "Firefox") != excluded.end()},
                {"mpv", false}};
    }
    std::vector<std::string> excluded;
    bool set_target(const std::string& target) override {
        if (target == "invalid") return false;
        // Mirror the production charset gate (pipewire_backend.cpp) so the
        // fuzz expectations below match real-backend behavior.
        for (char c : target) {
            const unsigned char u = static_cast<unsigned char>(c);
            if (!std::isalnum(u) && c != '_' && c != '-' && c != '.' && c != ':' && c != ' ')
                return false;
        }
        requested_target = target;
        return true;
    }
    std::string requested_target = "auto";
    uint32_t get_sample_rate() const override { return 48000; }
    uint32_t get_buffer_frames() const override { return 1024; }
    bool is_running() const override { return !stopped.load(); }
    std::atomic<bool> stopped{false};
};

int main() {
    ShutdownSignals signals; // Before any threads are spawned.
    TestBackend backend;
    ShutdownWatcher watcher(signals, backend);
    char temporary[] = "/tmp/crossfeed-ipc-XXXXXX";
    const char* directory = mkdtemp(temporary);
    assert(directory);
    const char* old_config = std::getenv("XDG_CONFIG_HOME");
    const std::string old_value = old_config ? old_config : "";
    const bool had_config = old_config != nullptr;
    setenv("XDG_CONFIG_HOME", directory, 1);
    CrossfeedDSP dsp;
    ConfigState config;
    IpcServer server(&dsp, &backend, &config);
    server.set_stop_callback([&backend] { backend.stop(); });
    const std::string socket = std::string(directory) + "/control.sock";
    assert(server.start(socket));
    auto send = [&](const std::string& command) {
        std::string response;
        assert(IpcClient::send_command(socket, command, response));
        return response;
    };

    assert(send("PING") == "PONG");
    assert(send("STATUS").find("\"output_state\": \"waiting\"") != std::string::npos);
    const auto target_response = send("TARGET usb.dac");
    assert(target_response.find("\"requested_target\": \"usb.dac\"") != std::string::npos);
    ConfigState saved_target;
    assert(Config::load_state(saved_target) && saved_target.target_sink == "usb.dac");
    assert(send("TARGET invalid").find("error") != std::string::npos);
    assert(Config::load_state(saved_target) && saved_target.target_sink == "usb.dac");
    assert(send("TARGET auto").find("error") == std::string::npos);
    assert(Config::load_state(saved_target) && saved_target.target_sink == "auto");
    auto before = dsp.get_params();
    for (const char* command : {"SET level=-20 delay=nan", "SET freq=inf", "SET trim=-inf",
                                "SET freq=123junk", "SET advanced=maybe"}) {
        assert(send(command).find("error") != std::string::npos);
        assert(dsp.get_params().generation == before.generation);
        assert(config.level_db == DEFAULT_LEVEL_DB);
    }
    assert(send("SET level=-14 freq=800 pure=1").find("error") == std::string::npos);
    assert(dsp.get_params().generation == before.generation + 1);
    assert(dsp.get_level_db() == -14 && !dsp.get_advanced_effects());
    before = dsp.get_params();
    assert(send("PRESET meier").find("Jan Meier") != std::string::npos);
    assert(dsp.get_params().generation == before.generation + 1);
    assert(send("STATUS").find("1024") != std::string::npos);
    assert(send("SET preamp=nan level=-20").find("error") != std::string::npos);
    assert(send("SET preamp=-6").find("error") == std::string::npos);
    assert(dsp.get_params().preamp_db == -6);
    assert(send("SET limiter=1").find("error") == std::string::npos);
    assert(dsp.get_limiter());
    {
        const std::string status = send("STATUS");
        assert(status.find("\"limiter\": true") != std::string::npos);
        assert(status.find("\"limiting\": 0.00") != std::string::npos);
    }
    ConfigState saved_limiter;
    assert(Config::load_state(saved_limiter) && saved_limiter.limiter);
    assert(send("PRESET meier").find("error") == std::string::npos);
    assert(dsp.get_limiter()); // Presets must not silently disable the limiter.
    assert(send("SET safety=0").find("error") == std::string::npos);
    assert(!dsp.get_limiter());
    assert(send("SET limiter=1").find("error") == std::string::npos);
    assert(send("AB A").find("empty_slot") != std::string::npos);
    assert(send("AB STORE A").find("\"slot_a\": true") != std::string::npos);
    send("SET level=-20");
    assert(send("AB A").find("error") == std::string::npos);
    assert(dsp.get_level_db() == -9.5f);
    assert(send("AB DRY").find("\"enabled\": false") != std::string::npos);
    assert(send("STATUS").find("\"bypass_follows_trim\": true") != std::string::npos);
    ConfigState saved;
    assert(Config::load_state(saved) && saved.preamp_db == -6);
    assert(send("METERS RESET").find("error") == std::string::npos);
    // Protocol handshake and framed commands (after the A/B flow so slot
    // contents stay untouched by the level edits below).
    assert(send("HELLO").find("\"proto\":1") != std::string::npos);
    assert(send("HELLO").find("\"engine\"") != std::string::npos);
    {
        struct sockaddr_un addr {};
        addr.sun_family = AF_UNIX;
        strncpy(addr.sun_path, socket.c_str(), sizeof(addr.sun_path) - 1);
        auto dial = [&]() {
            const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
            assert(fd >= 0);
            assert(connect(fd, reinterpret_cast<struct sockaddr*>(&addr), sizeof(addr)) == 0);
            return fd;
        };
        auto drain = [&](int fd) {
            std::string response;
            char buf[512];
            ssize_t n;
            while ((n = read(fd, buf, sizeof(buf) - 1)) > 0) {
                buf[n] = '\0';
                response += buf;
            }
            close(fd);
            return response;
        };
        // Fragmented arrival of one command line.
        const int frag = dial();
        assert(write(frag, "SET level=-1", 12) == 12);
        usleep(100000);
        assert(write(frag, "6\n", 2) == 2);
        const std::string fragmented = drain(frag);
        assert(fragmented.find("error") == std::string::npos);
        assert(dsp.get_level_db() == -16.0f);
        // Oversized command line is rejected outright.
        const int big = dial();
        const std::string huge(5000, 'A');
        assert(write(big, huge.data(), huge.size()) == static_cast<ssize_t>(huge.size()));
        assert(write(big, "\n", 1) == 1);
        assert(drain(big).find("bad_request") != std::string::npos);
    }
    // A temporary rate-ceiling clamp must not destroy the requested cutoff.
    dsp.request_sample_rate(8000);
    assert(dsp.service_sample_rate());
    assert(send("SET freq=2000").find("error") == std::string::npos);
    assert(dsp.get_requested_params().freq_hz == 2000.0f);
    dsp.request_sample_rate(48000);
    assert(dsp.service_sample_rate());
    assert(dsp.get_params().freq_hz == 2000.0f);
    // Presets must keep the active voicing mode (not silently reset it to the
    // legacy default) and persist everything they applied.
    assert(send("SET flat=1").find("error") == std::string::npos);
    assert(!dsp.get_params().legacy_voicing);
    assert(send("PRESET bs2b").find("error") == std::string::npos);
    assert(!dsp.get_params().legacy_voicing);
    assert(send("STATUS").find("\"legacy_voicing\": false") != std::string::npos);
    {
        ConfigState saved_voicing;
        assert(Config::load_state(saved_voicing) && !saved_voicing.legacy_voicing);
    }
    // A/B recall restores limiter and voicing with the slot; the saved state
    // must agree with what the engine is now playing.
    assert(send("SET limiter=1").find("error") == std::string::npos);
    assert(send("AB STORE A").find("\"slot_a\": true") != std::string::npos);
    assert(send("SET limiter=0").find("error") == std::string::npos);
    assert(send("SET legacy=1").find("error") == std::string::npos);
    assert(send("AB A").find("error") == std::string::npos);
    assert(dsp.get_limiter() && !dsp.get_params().legacy_voicing);
    {
        ConfigState saved_ab;
        assert(Config::load_state(saved_ab) && saved_ab.limiter && !saved_ab.legacy_voicing);
    }
    // Fuzz: hostile inputs must produce clean errors, never crashes.
    assert(send("SET bogus=1").find("unknown_parameter") != std::string::npos);
    assert(send("SET level=nan").find("invalid_number") != std::string::npos);
    assert(send("SET level=inf freq=1e999").find("invalid_number") != std::string::npos);
    assert(send("SET level").find("invalid_parameters") != std::string::npos);
    assert(send("TARGET a\"; rm -rf /").find("failed_to_set_target") != std::string::npos);
    assert(send("TARGET $(reboot)").find("failed_to_set_target") != std::string::npos);
    // Embedded newline: framing takes the first line; the rest is a new
    // (unknown) command on this connection, not an injected second command.
    {
        const int mixed = ::socket(AF_UNIX, SOCK_STREAM, 0);
        assert(mixed >= 0);
        struct sockaddr_un mixed_addr {};
        mixed_addr.sun_family = AF_UNIX;
        strncpy(mixed_addr.sun_path, socket.c_str(), sizeof(mixed_addr.sun_path) - 1);
        assert(connect(mixed, reinterpret_cast<struct sockaddr*>(&mixed_addr), sizeof(mixed_addr)) == 0);
        const std::string payload = "PING\nSTOP\n";
        assert(write(mixed, payload.data(), payload.size()) == static_cast<ssize_t>(payload.size()));
        char buf[256] = {0};
        const ssize_t got = read(mixed, buf, sizeof(buf) - 1);
        close(mixed);
        assert(got > 0 && std::string(buf).find("PONG") == 0); // Only the first line ran.
    }
    // Ten concurrent clients must all get coherent answers.
    {
        std::vector<std::thread> clients;
        std::atomic<int> healthy{0};
        for (int client = 0; client < 10; ++client) {
            clients.emplace_back([&socket, &healthy] {
                std::string response;
                if (IpcClient::send_command(socket, "STATUS", response) &&
                    response.find("\"status\"") != std::string::npos)
                    healthy.fetch_add(1);
                if (IpcClient::send_command(socket, "PING", response) && response == "PONG")
                    healthy.fetch_add(1);
            });
        }
        for (auto& thread : clients) thread.join();
        assert(healthy.load() == 20);
    }
    // Per-application exclusion policy.
    {
        const std::string apps = send("APPS");
        assert(apps.find("Firefox") != std::string::npos && apps.find("mpv") != std::string::npos);
        assert(send("EXCLUDE Firefox").find("Firefox") != std::string::npos);
        assert(send("APPS").find("\"excluded\": true") != std::string::npos);
        assert(send("EXCLUDE bad$name").find("invalid_app_name") != std::string::npos);
        assert(send("INCLUDE Firefox").find("error") == std::string::npos);
        assert(send("APPS").find("\"excluded\": false") != std::string::npos);
        ConfigState saved_apps;
        assert(Config::load_state(saved_apps) && saved_apps.excluded_apps.empty());
        assert(send("EXCLUDE mpv").find("mpv") != std::string::npos);
        assert(Config::load_state(saved_apps) && saved_apps.excluded_apps.size() == 1 &&
               saved_apps.excluded_apps[0] == "mpv");
    }
    {
        // rms_out feeds the GUI loudness match; it must reflect processed audio.
        std::vector<float> in(256 * 2), out(256 * 2);
        for (size_t i = 0; i < 256; ++i) { in[2 * i] = in[2 * i + 1] = 0.5f; }
        dsp.process_interleaved(in.data(), out.data(), 256);
        const std::string meters = send("METERS");
        protocol::Json doc;
        assert(protocol::parse(meters, doc) && doc.type == protocol::Json::Type::Object);
        for (const char* key : {"in_l", "in_r", "out_l", "out_r", "env_in_l", "env_in_r",
                                "env_out_l", "env_out_r", "hold_in_l", "hold_in_r",
                                "hold_out_l", "hold_out_r", "rms_out", "tp_in", "tp_out",
                                "clip_in", "clip_out", "input_invalid", "gr_db"})
            assert(doc.find(key));
        assert(doc.numeric("rms_out", -1.0) > 0.0);
        assert(doc.numeric("tp_out", -1.0) > 0.0);
        assert(!doc.flag("clip_in", true) && !doc.flag("clip_out", true));
        assert(doc.numeric("gr_db", -1.0) == 0.0);
    }
    for (int i = 0; i < 4; ++i) assert(send("STOP").find("stopping") != std::string::npos);
    assert(backend.stopped.load());
    server.stop(); // Joins the response thread; no detached callback remains.

    backend.stopped.store(false);
    assert(kill(getpid(), SIGTERM) == 0);
    for (int i = 0; i < 100 && !backend.stopped.load(); ++i)
        std::this_thread::sleep_for(std::chrono::milliseconds(5));
    assert(backend.stopped.load());
    std::filesystem::remove_all(directory);
    if (had_config) setenv("XDG_CONFIG_HOME", old_value.c_str(), 1);
    else unsetenv("XDG_CONFIG_HOME");
    std::cout << "PASS: IPC rejects partial/invalid updates, presets publish once, STOP and SIGTERM request joined shutdown.\n";
}
