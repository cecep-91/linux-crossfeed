#include "audio_backend.hpp"
#include "pipewire_backend.hpp"
#include "pulse_backend.hpp"
#include "alsa_backend.hpp"
#include <unistd.h>
#include <sys/stat.h>
#include <cstdlib>
#include <iostream>

namespace crossfeed {

static std::string runtime_dir() {
    const char* xdg_runtime = std::getenv("XDG_RUNTIME_DIR");
    if (xdg_runtime && *xdg_runtime) return xdg_runtime;
    return "/run/user/" + std::to_string(getuid());
}

static bool has_pipewire_server() {
    const char* pw_dir = std::getenv("PIPEWIRE_RUNTIME_DIR");
    const char* pw_remote = std::getenv("PIPEWIRE_REMOTE");
    const std::string remote = (pw_remote && *pw_remote) ? pw_remote : "pipewire-0";
    const std::string pw_sock = remote.front() == '/'
        ? remote
        : std::string((pw_dir && *pw_dir) ? pw_dir : runtime_dir()) + "/" + remote;
    struct stat st;
    return (stat(pw_sock.c_str(), &st) == 0);
}

static bool has_pulse_server() {
    if (std::getenv("PULSE_SERVER")) return true;
    const std::string pulse_sock = runtime_dir() + "/pulse/native";
    struct stat st;
    return (stat(pulse_sock.c_str(), &st) == 0);
}

std::unique_ptr<AudioBackend> create_backend(const std::string& name) {
    if (name == "pipewire") {
        return std::make_unique<PipeWireBackend>();
    } else if (name == "pulse") {
        return std::make_unique<PulseBackend>();
    } else if (name == "alsa") {
        return std::make_unique<AlsaBackend>();
    } else { // "auto"
        if (has_pipewire_server()) {
            std::cout << "[crossfeed] PipeWire server detected. Using Native In-Line Filter." << std::endl;
            return std::make_unique<PipeWireBackend>();
        } else if (has_pulse_server()) {
            std::cout << "[crossfeed] PulseAudio server detected. Using PulseAudio backend." << std::endl;
            return std::make_unique<PulseBackend>();
        } else {
            std::cout << "[crossfeed] No sound server detected. Using ALSA Direct PCM." << std::endl;
            return std::make_unique<AlsaBackend>();
        }
    }
}

} // namespace crossfeed
