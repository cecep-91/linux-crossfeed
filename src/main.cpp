#include "dsp.hpp"
#include "config.hpp"
#include "ipc.hpp"
#include "protocol.hpp"
#include "service.hpp"
#include "version.hpp"
#include "audio_backend.hpp"
#include "benchmark.hpp"
#include "gui.hpp"
#include "presets.hpp"
#include "user_presets.hpp"
#include "shutdown.hpp"
#include <cctype>
#include <cmath>
#include <csignal>
#include <iomanip>
#include <iostream>
#include <limits.h>
#include <locale>
#include <sstream>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

using namespace crossfeed;

static bool parse_cli_float(const std::string& opt_name, const char* str_val, float& out_val) {
    const std::string s(str_val ? str_val : "");
    bool has_space = s.empty();
    for (unsigned char c : s) {
        if (std::isspace(c)) {
            has_space = true;
            break;
        }
    }
    if (!has_space) {
        std::istringstream iss(s);
        iss.imbue(std::locale::classic());
        double v = 0.0;
        iss >> v;
        if (!iss.fail() && iss.eof() && std::isfinite(v)) {
            out_val = static_cast<float>(v);
            if (std::isfinite(out_val)) return true;
        }
    }
    std::cerr << "[crossfeed] Error: Invalid numeric value for " << opt_name << ": '" << s << "'\n";
    return false;
}

static bool parse_cli_uint(const std::string& opt_name, const char* str_val, uint32_t& out_val) {
    const std::string s(str_val ? str_val : "");
    if (s.empty()) {
        std::cerr << "[crossfeed] Error: Invalid integer value for " << opt_name << ": '" << s << "'\n";
        return false;
    }
    uint64_t v = 0;
    for (unsigned char c : s) {
        if (!std::isdigit(c)) {
            std::cerr << "[crossfeed] Error: Invalid integer value for " << opt_name << ": '" << s << "'\n";
            return false;
        }
        v = v * 10 + static_cast<uint64_t>(c - '0');
        if (v > 0xFFFFFFFFULL) {
            std::cerr << "[crossfeed] Error: Invalid integer value for " << opt_name << ": '" << s << "'\n";
            return false;
        }
    }
    out_val = static_cast<uint32_t>(v);
    return true;
}

static bool is_valid_cli_backend(const std::string& name) {
    return name == "auto" || name == "pipewire" || name == "pulse" || name == "alsa";
}

static bool is_self_sink_name(const std::string& name) {
    return name == "crossfeed" || name == "crossfeed_sink" ||
           name == "Crossfeed" || name == "crossfeed-dsp";
}

static bool is_valid_cli_device(const std::string& value) {
    if (value.empty() || value.length() > 256) return false;
    for (char c : value) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (c == '"' || c == '\\' || std::iscntrl(u)) return false;
        if (!std::isalnum(u) && c != '_' && c != '-' && c != '.' && c != ':' && c != ',' && c != ' ')
            return false;
    }
    return true;
}

static bool has_ipc_error(const std::string& resp) {
    protocol::Json doc;
    if (protocol::parse(resp, doc) && doc.type == protocol::Json::Type::Object) {
        return doc.find("error") != nullptr;
    }
    return resp.find("\"error\"") != std::string::npos;
}

static void print_help(const char* prog) {
    std::cout << "Usage: " << prog << " [command] [options]\n\n"
              << "A standalone, ultra-low-latency headphone crossfeed audio processor\n"
              << "compatible with any Linux distribution and sound server.\n\n"
              << "Commands:\n"
              << "  gui, app          Launch the graphical user interface with system tray (default)\n"
              << "  run               Run the crossfeed engine in the foreground\n"
              << "  install-service   Install a systemd user unit for the engine\n"
              << "  uninstall-service Remove the systemd user unit\n"
              << "  start             Start the crossfeed engine in the background (daemon)\n"
              << "  stop              Stop the running crossfeed engine\n"
              << "  restart           Restart the crossfeed engine\n"
              << "  status            Display engine status and active audio routing\n"
              << "  toggle            Toggle crossfeed filtering on/off (bypass)\n"
              << "  on                Enable crossfeed filtering\n"
              << "  off               Bypass crossfeed (shared output volume still applies)\n"
              << "  presets           List available crossfeed presets\n"
              << "  preset <name>     Apply a preset (e.g. meier, chumoy, bs2b, linkwitz, studio, jm1)\n"
              << "  sinks             List available physical audio output devices\n"
              << "  target <name>     Switch target output device (or 'auto' for smart hotplug)\n"
              << "  apps              List routed applications and their exclusion status\n"
              << "  exclude <name>    Keep an application out of crossfeed processing\n"
              << "  include <name>    Route an application through crossfeed again\n"
              << "  set               Adjust filter parameters live (including --preamp <dB>)\n"
              << "  ab store a|b      Save current sound to an A/B slot (engine session)\n"
              << "  ab a|b|dry        Listen to slot A, slot B, or dry audio\n"
              << "  meters reset      Clear peak holds and clip indicators\n"
              << "  bench             Run DSP throughput and CPU performance benchmark\n"
              << "  upgrade, update   Upgrade crossfeed to the latest release\n"
              << "  check-update      Check if a newer version is available on GitHub\n"
              << "  help, --help      Show this help message\n"
              << "  --version         Show version information\n\n"
              << "Run Options:\n"
              << "  --backend <name>  Audio backend: 'auto' (default), 'pipewire', 'pulse', 'alsa' (experimental)\n"
              << "  --target <sink>   Target output sink (default: auto non-crossfeed sink)\n"
              << "  --alsa-in <dev>   ALSA capture device (experimental; e.g. hw:Loopback,1,1 with snd-aloop)\n"
              << "  --level <dB>      Crossfeed blend level in dB (-30.0 to -3.0, default: -9.5)\n"
              << "  --freq <Hz>       Crossover frequency in Hz (200 to 2000, default: 650)\n"
              << "  --delay <us>      Extra cross-ear delay in microseconds (0 to 500, default: 0)\n"
              << "  --preamp <dB>     Output volume trim in dB (-24.0 to +12.0, default: 0.0)\n"
              << "  --limiter <0|1>   Enable the safety limiter (lookahead, -0.1 dBFS ceiling)\n"
              << "  --rate <Hz>       Sample rate (8000–192000, default: 48000)\n"
              << "  --buffer <frames> Buffer size; PipeWire reports negotiated quantum (default: 256)\n"
              << "  --bypass          Start in bypassed state\n"
              << "  --enabled         Start with filtering active\n\n"
              << "GUI Options:\n"
              << "  gui --preview     Explore the interface without starting or contacting the engine\n\n"
              << "Set Options:\n"
              << "  --level <dB>      Set blend level in dB (-30.0 to -3.0)\n"
              << "  --freq <Hz>       Set crossover frequency in Hz (200 to 2000)\n"
              << "  --delay <us>      Set extra cross-ear delay in microseconds (0 to 500)\n"
              << "  --preamp <dB>     Set output volume in dB (-24.0 to +12.0)\n"
              << "  --limiter <0|1>   Enable (1) or disable (0) the safety limiter\n"
              << "  --enabled <0|1>   Set filter active (1) or bypassed (0)\n\n"
              << "Status Options:\n"
              << "  --json            Output status in JSON format\n";
}

static bool parse_run_args(int argc, char** argv, ConfigState& config) {
    for (int i = 2; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--backend") {
            if (i + 1 >= argc) {
                std::cerr << "[crossfeed] Error: Option " << arg << " requires an argument.\n";
                return false;
            }
            config.backend = argv[++i];
            if (!is_valid_cli_backend(config.backend)) {
                std::cerr << "[crossfeed] Error: Unknown backend '" << config.backend
                          << "' (expected auto, pipewire, pulse, or alsa).\n";
                return false;
            }
        } else if (arg == "--target") {
            if (i + 1 >= argc) {
                std::cerr << "[crossfeed] Error: Option " << arg << " requires an argument.\n";
                return false;
            }
            config.target_sink = argv[++i];
            if (config.target_sink.empty()) config.target_sink = "auto";
            if (!is_valid_cli_device(config.target_sink) || is_self_sink_name(config.target_sink)) {
                std::cerr << "[crossfeed] Error: Invalid target sink '" << config.target_sink << "'.\n";
                return false;
            }
        } else if (arg == "--alsa-in") {
            if (i + 1 >= argc) {
                std::cerr << "[crossfeed] Error: Option " << arg << " requires an argument.\n";
                return false;
            }
            config.alsa_in_device = argv[++i];
            if (!is_valid_cli_device(config.alsa_in_device)) {
                std::cerr << "[crossfeed] Error: Option " << arg << " requires a valid non-empty device name.\n";
                return false;
            }
        } else if (arg == "--level") {
            if (i + 1 >= argc) {
                std::cerr << "[crossfeed] Error: Option " << arg << " requires an argument.\n";
                return false;
            }
            if (!parse_cli_float(arg, argv[++i], config.level_db)) return false;
        } else if (arg == "--freq") {
            if (i + 1 >= argc) {
                std::cerr << "[crossfeed] Error: Option " << arg << " requires an argument.\n";
                return false;
            }
            if (!parse_cli_float(arg, argv[++i], config.freq_hz)) return false;
        } else if (arg == "--delay") {
            if (i + 1 >= argc) {
                std::cerr << "[crossfeed] Error: Option " << arg << " requires an argument.\n";
                return false;
            }
            if (!parse_cli_float(arg, argv[++i], config.delay_us)) return false;
        } else if (arg == "--preamp") {
            if (i + 1 >= argc) {
                std::cerr << "[crossfeed] Error: Option " << arg << " requires an argument.\n";
                return false;
            }
            if (!parse_cli_float(arg, argv[++i], config.preamp_db)) return false;
        } else if (arg == "--limiter") {
            if (i + 1 >= argc) {
                std::cerr << "[crossfeed] Error: Option " << arg << " requires an argument.\n";
                return false;
            }
            const std::string value = argv[++i];
            if (value != "0" && value != "1") {
                std::cerr << "[crossfeed] Error: Invalid boolean value for " << arg << ": '" << value << "' (expected 0 or 1)\n";
                return false;
            }
            config.limiter = (value == "1");
        } else if (arg == "--rate") {
            if (i + 1 >= argc) {
                std::cerr << "[crossfeed] Error: Option " << arg << " requires an argument.\n";
                return false;
            }
            if (!parse_cli_uint(arg, argv[++i], config.sample_rate)) return false;
        } else if (arg == "--buffer") {
            if (i + 1 >= argc) {
                std::cerr << "[crossfeed] Error: Option " << arg << " requires an argument.\n";
                return false;
            }
            if (!parse_cli_uint(arg, argv[++i], config.buffer_frames)) return false;
        } else if (arg == "--bypass") {
            config.enabled = false;
        } else if (arg == "--enabled") {
            config.enabled = true;
        } else {
            std::cerr << "[crossfeed] Error: Unknown option '" << arg << "'\n";
            return false;
        }
    }
    if (!CrossfeedDSP::valid_sample_rate(static_cast<float>(config.sample_rate)) ||
        config.buffer_frames == 0 || config.buffer_frames > 65536) {
        std::cerr << "[crossfeed] Rate must be 8000–192000 Hz and buffer 1–65536 frames.\n";
        return false;
    }
    return true;
}

static int cmd_run(int argc, char** argv) {
    ConfigState config;
    Config::load_state(config);
    if (!parse_run_args(argc, argv, config)) return 1;

    // A second engine would steal the control socket and fight the first one
    // over the null sink's links; refuse instead of stacking instances. This
    // runs after argument validation so a bad invocation still reports its own
    // error instead of being masked by the already-running notice.
    std::string ping;
    if (IpcClient::send_command(Config::get_socket_path(), "PING", ping) && ping == "PONG") {
        std::cout << "Crossfeed engine is already running. Use 'crossfeed stop' first.\n";
        return 0;
    }

    std::cout << "[crossfeed] Starting standalone crossfeed audio engine...\n"
              << "  Backend: " << config.backend << "\n"
              << "  Target: " << config.target_sink << "\n"
              << "  Level: " << config.level_db << " dB\n"
              << "  Freq: " << config.freq_hz << " Hz\n"
              << "  Extra Delay: " << config.delay_us << " µs\n"
              << "  Preamp: " << config.preamp_db << " dB\n"
              << "  Filter: " << (config.enabled ? "ENABLED" : "BYPASSED") << "\n";

    ShutdownSignals signals;
    CrossfeedDSP dsp;
    if (!dsp.set_all_params(static_cast<float>(config.sample_rate), config.level_db, config.freq_hz,
                            config.delay_us, config.enabled, config.limiter)) {
        std::cerr << "[crossfeed] Invalid non-finite DSP settings.\n";
        return 1;
    }

    dsp.set_preamp_db(config.preamp_db);

    auto backend = create_backend(config.backend);
    if (!backend) {
        std::cerr << "[crossfeed] Error: Failed to create backend '" << config.backend << "'\n";
        return 1;
    }

    backend->configure_capture(config.alsa_in_device);
    backend->set_excluded_apps(config.excluded_apps);
    if (!backend->init(&dsp, config.target_sink, config.sample_rate, config.buffer_frames)) {
        std::cerr << "[crossfeed] Error: Failed to initialize backend.\n";
        return 1;
    }

    ShutdownWatcher shutdown(signals, *backend);

    std::string sock_path = Config::get_socket_path();
    IpcServer ipc(&dsp, backend.get(), &config);
    ipc.set_stop_callback([backend_ptr = backend.get()]() {
        if (backend_ptr) backend_ptr->stop();
    });

    if (!ipc.start(sock_path)) {
        std::string probe;
        if (IpcClient::send_command(sock_path, "PING", probe) && probe == "PONG") {
            std::cout << "Crossfeed engine is already running. Use 'crossfeed stop' first.\n";
        } else {
            std::cerr << "[crossfeed] Error: Failed to start IPC socket server at " << sock_path << "\n";
        }
        backend->stop();
        return probe == "PONG" ? 0 : 1;
    }
    std::cout << "[crossfeed] IPC control listening at " << sock_path << "\n";

    bool ok = backend->run();

    ipc.stop();
    std::cout << "[crossfeed] Engine shutdown cleanly.\n";
    return ok ? 0 : 1;
}

static int cmd_start(int argc, char** argv) {
    ConfigState check_cfg;
    Config::load_state(check_cfg);
    if (!parse_run_args(argc, argv, check_cfg)) return 1;

    std::string resp;
    if (IpcClient::send_command(Config::get_socket_path(), "PING", resp) && resp == "PONG") {
        std::cout << "Crossfeed engine is already running.\n";
        return 0;
    }

    pid_t pid = fork();
    if (pid < 0) {
        std::cerr << "Failed to fork process.\n";
        return 1;
    }
    if (pid > 0) {
        for (int i = 0; i < 20; ++i) {
            usleep(100000);
            int status = 0;
            if (waitpid(pid, &status, WNOHANG) == pid) {
                if (WIFEXITED(status) && WEXITSTATUS(status) == 0) return 0;
                std::cerr << "Failed to start Crossfeed engine (run 'crossfeed run' to see details).\n";
                return (WIFEXITED(status) && WEXITSTATUS(status) != 0) ? WEXITSTATUS(status) : 1;
            }
            if (IpcClient::send_command(Config::get_socket_path(), "PING", resp) && resp == "PONG") {
                std::cout << "Crossfeed engine started successfully in background (PID: " << pid << ").\n";
                return 0;
            }
        }
        std::cout << "Crossfeed background process launched (PID: " << pid << ").\n";
        return 0;
    }

    setsid();
    (void)!freopen("/dev/null", "r", stdin);
    (void)!freopen("/dev/null", "w", stdout);
    (void)!freopen("/dev/null", "w", stderr);

    std::vector<char*> run_argv(argc + 1);
    run_argv[0] = argv[0];
    run_argv[1] = const_cast<char*>("run");
    for (int i = 2; i < argc; ++i) {
        run_argv[i] = argv[i];
    }
    run_argv[argc] = nullptr;

    return cmd_run(argc, run_argv.data());
}

static int cmd_stop() {
    std::string resp;
    if (!IpcClient::send_command(Config::get_socket_path(), "STOP", resp)) {
        std::cout << "Crossfeed is not running.\n";
        return 0;
    }
    std::cout << "Sent stop command to Crossfeed engine.\n";
    for (int i = 0; i < 20; ++i) {
        usleep(100000);
        if (!IpcClient::send_command(Config::get_socket_path(), "PING", resp)) {
            std::cout << "Crossfeed stopped successfully.\n";
            return 0;
        }
    }
    return 0;
}

static int cmd_status(bool json_output) {
    std::string resp;
    if (!IpcClient::send_command(Config::get_socket_path(), "STATUS", resp)) {
        if (json_output) {
            std::cout << "{\"status\":\"stopped\"}\n";
        } else {
            std::cout << "Crossfeed is NOT running.\n"
                      << "Start it with: crossfeed start\n";
        }
        return 1;
    }

    if (json_output) {
        std::cout << resp << "\n";
        return 0;
    }

    std::cout << "========================================\n"
              << "       Crossfeed Engine Status          \n"
              << "========================================\n";

    protocol::Json doc;
    const bool parsed = protocol::parse(resp, doc) && doc.type == protocol::Json::Type::Object;
    auto get_field = [&](const std::string& key) -> std::string {
        if (!parsed) return "";
        const protocol::Json* field = doc.find(key);
        if (!field) return "";
        if (field->type == protocol::Json::Type::String) return field->string;
        if (field->type == protocol::Json::Type::Bool) return field->boolean ? "true" : "false";
        if (field->type == protocol::Json::Type::Number) {
            std::ostringstream value;
            value.imbue(std::locale::classic());
            value << field->number;
            return value.str();
        }
        return "";
    };

    std::string st = get_field("status");
    std::string en = get_field("enabled");
    std::string lvl = get_field("level_db");
    std::string frq = get_field("freq_hz");
    std::string del = get_field("delay_us");
    std::string prs = get_field("preset");
    std::string bk = get_field("backend");
    std::string tgt = get_field("target");
    std::string sr = get_field("sample_rate");
    std::string buf = get_field("buffer_frames");

    std::cout << "  State:          " << (st == "running" ? "● Running" : "○ Stopped") << "\n"
              << "  Filter:         " << (en == "true" ? "ON (Processing active)" : "OFF (Bypassed)") << "\n"
              << "  Preset:         " << (prs.empty() ? "Custom" : prs) << "\n"
              << "  Blend:          " << lvl << " dB\n"
              << "  Crossover:      " << frq << " Hz\n"
              << "  Extra Delay:    " << (del.empty() ? "0" : del) << " µs\n"
              << "  Output volume:  " << get_field("preamp_db") << " dB\n"
              << "  Safety Limiter: " << (get_field("limiter") == "true" ? "ON" : "OFF")
              << " (gain reduction " << get_field("limiting") << " dB)\n"
              << "  Backend:        " << bk << "\n"
              << "  Output Sink:    " << tgt << "\n"
              << "  Sample Rate:    " << sr << " Hz\n"
              << "  Buffer Size:    " << buf << " frames\n"
              << "========================================\n";
    return 0;
}

static int cmd_toggle() {
    std::string resp;
    if (!IpcClient::send_command(Config::get_socket_path(), "TOGGLE", resp)) {
        std::cerr << "Error: Crossfeed engine is not running.\n"
                  << "Start it first with: crossfeed start\n";
        return 1;
    }
    if (has_ipc_error(resp)) {
        std::cerr << resp << "\n";
        return 1;
    }
    protocol::Json doc;
    const bool enabled = (protocol::parse(resp, doc) && doc.type == protocol::Json::Type::Object)
        ? doc.flag("enabled", false)
        : (resp.find("\"enabled\": true") != std::string::npos);
    std::cout << "Crossfeed: " << (enabled ? "ON" : "OFF (Bypassed)") << "\n";
    return 0;
}

static int cmd_set_enabled(bool enabled) {
    std::string cmd = enabled ? "ON" : "OFF";
    std::string resp;
    if (!IpcClient::send_command(Config::get_socket_path(), cmd, resp)) {
        std::cerr << "Error: Crossfeed engine is not running.\n";
        return 1;
    }
    if (has_ipc_error(resp)) {
        std::cerr << resp << "\n";
        return 1;
    }
    std::cout << "Crossfeed: " << (enabled ? "ON" : "OFF (Bypassed)") << "\n";
    return 0;
}

static int cmd_set(int argc, char** argv) {
    std::string cmd = "SET";
    for (int i = 2; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--level") {
            if (i + 1 >= argc) {
                std::cerr << "[crossfeed] Error: Option " << arg << " requires an argument.\n";
                return 1;
            }
            float val;
            if (!parse_cli_float(arg, argv[++i], val)) return 1;
            cmd += " level=" + std::string(argv[i]);
        } else if (arg == "--freq") {
            if (i + 1 >= argc) {
                std::cerr << "[crossfeed] Error: Option " << arg << " requires an argument.\n";
                return 1;
            }
            float val;
            if (!parse_cli_float(arg, argv[++i], val)) return 1;
            cmd += " freq=" + std::string(argv[i]);
        } else if (arg == "--delay") {
            if (i + 1 >= argc) {
                std::cerr << "[crossfeed] Error: Option " << arg << " requires an argument.\n";
                return 1;
            }
            float val;
            if (!parse_cli_float(arg, argv[++i], val)) return 1;
            cmd += " delay=" + std::string(argv[i]);
        } else if (arg == "--preamp") {
            if (i + 1 >= argc) {
                std::cerr << "[crossfeed] Error: Option " << arg << " requires an argument.\n";
                return 1;
            }
            float value;
            if (!parse_cli_float(arg, argv[++i], value)) return 1;
            cmd += " preamp=" + std::string(argv[i]);
        } else if (arg == "--limiter") {
            if (i + 1 >= argc) {
                std::cerr << "[crossfeed] Error: Option " << arg << " requires an argument.\n";
                return 1;
            }
            std::string val = argv[++i];
            if (val != "0" && val != "1") {
                std::cerr << "[crossfeed] Error: Invalid boolean value for " << arg << ": '" << val << "' (expected 0 or 1)\n";
                return 1;
            }
            cmd += " limiter=" + val;
        } else if (arg == "--enabled") {
            if (i + 1 >= argc) {
                std::cerr << "[crossfeed] Error: Option " << arg << " requires an argument.\n";
                return 1;
            }
            std::string val = argv[++i];
            if (val != "0" && val != "1") {
                std::cerr << "[crossfeed] Error: Invalid boolean value for " << arg << ": '" << val << "' (expected 0 or 1)\n";
                return 1;
            }
            cmd += " enabled=" + val;
        } else {
            std::cerr << "[crossfeed] Error: Unknown option '" << arg << "'\n";
            return 1;
        }
    }
    if (cmd == "SET") {
        std::cerr << "Usage: crossfeed set [--level <dB>] [--freq <Hz>] [--delay <us>] [--preamp <dB>] [--limiter <0|1>] [--enabled <0|1>]\n";
        return 1;
    }

    std::string resp;
    if (!IpcClient::send_command(Config::get_socket_path(), cmd, resp)) {
        std::cerr << "Error: Crossfeed engine is not running.\n";
        return 1;
    }
    if (has_ipc_error(resp)) { std::cerr << resp << "\n"; return 1; }
    std::cout << "Settings applied successfully.\n";
    return cmd_status(false);
}

static int cmd_presets() {
    std::cout << "=================================================================\n"
              << "             Crossfeed Acoustic Emulation Presets                \n"
              << "=================================================================\n\n";
    for (const auto& p : g_presets) {
        std::cout << "  " << std::left << std::setw(10) << p.id
                  << " " << p.name << "\n"
                  << "             " << p.description << "\n"
                  << "             Blend: " << std::fixed << std::setprecision(1) << p.level_db << " dB | "
                  << "Cutoff: " << std::setprecision(0) << p.freq_hz << " Hz | "
                  << "Extra Delay: " << p.delay_us << " µs\n\n";
    }
    std::vector<UserPreset> saved;
    std::string library_error;
    if (UserPresets::load(UserPresets::path(), saved, library_error) && !saved.empty()) {
        std::cout << "Saved user presets (exact names):\n";
        for (const auto& entry : saved) std::cout << "  " << entry.name << "\n";
        std::cout << '\n';
    }
    std::cout << "Usage:\n"
              << "  crossfeed preset <name>    Apply preset live or save to configuration\n"
              << "=================================================================\n";
    return 0;
}

static int cmd_preset(int argc, char** argv) {
    if (argc < 3) {
        std::cerr << "Error: Preset name required.\n\n";
        cmd_presets();
        return 1;
    }
    if (argc > 3) {
        std::cerr << "Usage: crossfeed preset <name>\n";
        return 1;
    }
    std::string name = argv[2];
    std::vector<UserPreset> saved;
    std::string library_error;
    if (UserPresets::load(UserPresets::path(), saved, library_error)) for (const auto& entry : saved) {
        if (entry.name != name) continue;
        const auto& p = entry.params;
        std::ostringstream command;
        command.imbue(std::locale::classic());
        command << std::setprecision(9);
        command << "SET level=" << p.level_db << " freq=" << p.freq_hz << " delay=" << p.delay_us
                << " preamp=" << p.preamp_db << " limiter=" << int(p.limiter);
        std::string response;
        if (IpcClient::send_command(Config::get_socket_path(), command.str(), response)) {
            if (has_ipc_error(response)) { std::cerr << response << '\n'; return 1; }
            return cmd_status(false);
        }
        ConfigState cfg;
        Config::load_state(cfg);
        cfg.level_db = p.level_db;
        cfg.freq_hz = p.freq_hz;
        cfg.delay_us = p.delay_us;
        cfg.preamp_db = p.preamp_db;
        cfg.limiter = p.limiter;
        if (!Config::save_state(cfg)) { std::cerr << "Could not save preset settings.\n"; return 1; }
        std::cout << "Engine is stopped. Saved preset '" << name << "' to configuration.\n";
        return 0;
    }
    const auto* p = find_preset(name);
    if (!p) {
        std::cerr << "Error: Unknown preset '" << name << "'.\n\n";
        cmd_presets();
        return 1;
    }

    std::string resp;
    if (IpcClient::send_command(Config::get_socket_path(), "PRESET " + std::string(p->id), resp)) {
        if (has_ipc_error(resp)) {
            std::cerr << resp << "\n";
            return 1;
        }
        std::cout << "Applied preset '" << p->name << "' successfully.\n";
        return cmd_status(false);
    } else {
        ConfigState cfg;
        Config::load_state(cfg);
        cfg.level_db = p->level_db;
        cfg.freq_hz = p->freq_hz;
        cfg.delay_us = p->delay_us;
        if (!Config::save_state(cfg)) {
            std::cerr << "Could not save preset settings.\n";
            return 1;
        }
        std::cout << "Engine is stopped. Saved preset '" << p->name << "' to configuration.\n";
        return 0;
    }
}

static int cmd_sinks(bool json_output = false) {
    std::string resp;
    if (!IpcClient::send_command(Config::get_socket_path(), "SINKS", resp)) {
        std::cerr << "Crossfeed engine is not running.\n";
        return 1;
    }
    if (json_output) {
        std::cout << resp << "\n";
        return 0;
    }

    protocol::Json doc;
    const bool parsed = protocol::parse(resp, doc) && doc.type == protocol::Json::Type::Object;
    const std::string active_sink = parsed ? doc.text("active") : "";

    std::cout << "================================================================================\n"
              << "                         Audio Output Devices                           \n"
              << "================================================================================\n"
              << "  STATUS    DEVICE NAME / ENDPOINT\n"
              << "--------------------------------------------------------------------------------\n";

    if (parsed) {
        if (const protocol::Json* list = doc.find("sinks"); list && list->type == protocol::Json::Type::Array) {
            for (const auto& entry : list->array) {
                const std::string name = entry.text("name", "");
                if (name.empty()) continue;
                const bool is_active = (!active_sink.empty() && name == active_sink);
                std::cout << "  " << (is_active ? "● ACTIVE  " : "          ") << name << "\n";
            }
        }
    }

    std::cout << "================================================================================\n"
              << "Target switch: crossfeed target <device|auto>\n";
    return 0;
}

static int cmd_target(int argc, char** argv) {
    if (argc != 3) {
        std::cerr << "Usage: crossfeed target <sink_name|auto>\n";
        return 1;
    }
    std::string target = argv[2];
    if (target.empty()) target = "auto";
    if (!is_valid_cli_device(target) || is_self_sink_name(target)) {
        std::cerr << "[crossfeed] Error: Invalid target output '" << target << "'.\n";
        return 1;
    }
    std::string resp;
    if (IpcClient::send_command(Config::get_socket_path(), "TARGET " + target, resp)) {
        if (has_ipc_error(resp)) {
            std::cerr << resp << "\n";
            return 1;
        }
        std::cout << "Target output set to: " << target << "\n";
        return 0;
    }
    ConfigState cfg;
    Config::load_state(cfg);
    cfg.target_sink = target;
    if (!Config::save_state(cfg)) {
        std::cerr << "Could not save target output.\n";
        return 1;
    }
    std::cout << "Engine is stopped. Saved target output '" << target << "' to configuration.\n";
    return 0;
}

static int cmd_apps() {
    std::string resp;
    if (!IpcClient::send_command(Config::get_socket_path(), "APPS", resp)) {
        std::cerr << "Crossfeed engine is not running.\n";
        return 1;
    }
    protocol::Json doc;
    if (!protocol::parse(resp, doc) || doc.type != protocol::Json::Type::Object) {
        std::cerr << "Engine returned an unreadable application list.\n";
        return 1;
    }
    const protocol::Json* apps = doc.find("apps");
    std::cout << "=========================================================================\n"
              << "                     Routed Applications                     \n"
              << "=========================================================================\n"
              << "  STATUS        APPLICATION\n"
              << "-------------------------------------------------------------------------\n";
    bool any = false;
    if (apps && apps->type == protocol::Json::Type::Array) {
        for (const auto& entry : apps->array) {
            const std::string name = entry.text("name", "");
            if (name.empty()) continue;
            any = true;
            std::cout << "  " << (entry.flag("excluded", false) ? "EXCLUDED   " : "processed  ") << name << "\n";
        }
    }
    if (!any) std::cout << "  (no applications are currently routed)\n";
    std::cout << "=========================================================================\n"
              << "Exclude: crossfeed exclude <name>   Include: crossfeed include <name>\n";
    return 0;
}

static int cmd_exclude(const std::string& name, bool exclude) {
    if (name.empty()) {
        std::cerr << "Usage: crossfeed " << (exclude ? "exclude" : "include") << " <application>\n";
        return 1;
    }
    std::string resp;
    const std::string command = std::string(exclude ? "EXCLUDE " : "INCLUDE ") + name;
    if (!IpcClient::send_command(Config::get_socket_path(), command, resp)) {
        std::cerr << "Crossfeed engine is not running.\n";
        return 1;
    }
    if (has_ipc_error(resp)) {
        std::cerr << resp << "\n";
        return 1;
    }
    std::cout << (exclude ? "Excluded " : "Included ") << name << " successfully.\n";
    return 0;
}

static int cmd_service(bool install) {
    const std::string unit = systemd_unit_path();
    if (unit.empty()) {
        std::cerr << "Could not determine user config directory.\n";
        return 1;
    }
    if (install) {
        if (!write_file_if(unit, CROSSFEED_UNIT_TEMPLATE)) {
            std::cerr << "Could not write " << unit << "\n";
            return 1;
        }
        std::cout << "Wrote " << unit << "\n";
        if (!systemd_available()) {
            std::cout << "Notice: systemd is not active on this host (e.g. Void Linux / runit / OpenRC).\n"
                      << "Crossfeed does not require systemd: run 'crossfeed start' for a standalone daemon,\n"
                      << "or enable 'Start with the desktop' in the GUI application menu (XDG autostart).\n";
            return 0;
        }
        const int res = system("systemctl --user daemon-reload 2>/dev/null && "
                               "systemctl --user enable --now crossfeed.service 2>/dev/null");
        if (res != 0)
            std::cout << "Unit written. systemctl enable failed or systemd is unavailable;\n"
                         "the engine still starts on demand via the GUI or 'crossfeed start'.\n";
        else
            std::cout << "Enabled and started crossfeed.service (systemd --user).\n";
        return 0;
    }
    (void)system("systemctl --user disable --now crossfeed.service 2>/dev/null");
    std::error_code ec;
    const bool removed = std::filesystem::remove(std::filesystem::path(unit), ec);
    std::cout << (removed ? "Removed " : "No unit at ") << unit << "\n";
    return 0;
}

static int cmd_update(int argc, char** argv, bool check_only) {
    std::vector<std::string> forwarded;
    if (check_only) forwarded.push_back("--check");
    for (int i = 2; i < argc; ++i) {
        std::string a = argv[i];
        if (a == "--check") {
            if (!check_only) forwarded.push_back(a);
        } else if (a == "--json" || a == "--force" || a == "-f" || a == "--help" || a == "-h") {
            forwarded.push_back(a);
        } else {
            std::cerr << "[crossfeed] Error: Unknown option for updater: '" << a << "'\n";
            return 1;
        }
    }

    std::string script_path;
    std::vector<std::string> candidates;

    char exe_buf[PATH_MAX];
    ssize_t len = readlink("/proc/self/exe", exe_buf, sizeof(exe_buf) - 1);
    if (len > 0) {
        exe_buf[len] = '\0';
        std::string exe_path(exe_buf);
        size_t last_slash = exe_path.find_last_of('/');
        if (last_slash != std::string::npos) {
            std::string dir = exe_path.substr(0, last_slash);
            candidates.push_back(dir + "/../scripts/update.sh");
            candidates.push_back(dir + "/scripts/update.sh");
        }
    }

    const char* home = std::getenv("HOME");
    if (home && *home) {
        candidates.push_back(std::string(home) + "/.local/share/pipewire-crossfeed/update.sh");
    }
    candidates.push_back("/usr/share/pipewire-crossfeed/update.sh");
    candidates.push_back("/usr/local/share/pipewire-crossfeed/update.sh");

    for (const auto& c : candidates) {
        if (access(c.c_str(), X_OK) == 0) {
            script_path = c;
            break;
        }
    }

    if (script_path.empty()) {
        std::cerr << "[crossfeed] Error: Local updater script not found.\n"
                  << "Update using your system package manager or download a verified release from\n"
                  << "https://github.com/cecep-91/linux-crossfeed/releases\n";
        return 1;
    }

    std::vector<char*> exec_argv;
    exec_argv.push_back(const_cast<char*>(script_path.c_str()));
    for (auto& arg : forwarded) exec_argv.push_back(arg.data());
    exec_argv.push_back(nullptr);

    const pid_t pid = fork();
    if (pid < 0) {
        std::cerr << "[crossfeed] Error: Failed to start updater process.\n";
        return 1;
    }
    if (pid == 0) {
        execv(script_path.c_str(), exec_argv.data());
        _exit(127);
    }
    int status = 0;
    if (waitpid(pid, &status, 0) < 0) return 1;
    if (WIFEXITED(status)) return WEXITSTATUS(status);
    return 1;
}

int main(int argc, char** argv) {
    if (argc < 2) {
        return run_gui(argc, argv);
    }

    std::string cmd = argv[1];
    if (cmd == "gui" || cmd == "app" || cmd == "--gui") {
        return run_gui(argc, argv);
    } else if (cmd == "run") {
        return cmd_run(argc, argv);
    } else if (cmd == "start" || cmd == "--daemon") {
        return cmd_start(argc, argv);
    } else if (cmd == "stop") {
        if (argc > 2) {
            std::cerr << "Usage: crossfeed stop\n";
            return 1;
        }
        return cmd_stop();
    } else if (cmd == "restart") {
        ConfigState check_cfg;
        Config::load_state(check_cfg);
        if (!parse_run_args(argc, argv, check_cfg)) return 1;
        cmd_stop();
        std::string ping_resp;
        for (int i = 0; i < 30; ++i) {
            usleep(100000);
            if (!IpcClient::send_command(Config::get_socket_path(), "PING", ping_resp)) {
                break;
            }
        }
        usleep(100000);
        return cmd_start(argc, argv);
    } else if (cmd == "status") {
        if (argc > 3 || (argc == 3 && std::string(argv[2]) != "--json")) {
            std::cerr << "Usage: crossfeed status [--json]\n";
            return 1;
        }
        bool json = (argc == 3);
        return cmd_status(json);
    } else if (cmd == "toggle") {
        if (argc > 2) { std::cerr << "Usage: crossfeed toggle\n"; return 1; }
        return cmd_toggle();
    } else if (cmd == "on") {
        if (argc > 2) { std::cerr << "Usage: crossfeed on\n"; return 1; }
        return cmd_set_enabled(true);
    } else if (cmd == "off") {
        if (argc > 2) { std::cerr << "Usage: crossfeed off\n"; return 1; }
        return cmd_set_enabled(false);
    } else if (cmd == "presets") {
        if (argc > 2) { std::cerr << "Usage: crossfeed presets\n"; return 1; }
        return cmd_presets();
    } else if (cmd == "preset") {
        return cmd_preset(argc, argv);
    } else if (cmd == "sinks") {
        if (argc > 3 || (argc == 3 && std::string(argv[2]) != "--json")) {
            std::cerr << "Usage: crossfeed sinks [--json]\n";
            return 1;
        }
        return cmd_sinks(argc == 3);
    } else if (cmd == "install-service") {
        if (argc > 2) { std::cerr << "Usage: crossfeed install-service\n"; return 1; }
        return cmd_service(true);
    } else if (cmd == "uninstall-service") {
        if (argc > 2) { std::cerr << "Usage: crossfeed uninstall-service\n"; return 1; }
        return cmd_service(false);
    } else if (cmd == "apps") {
        if (argc > 2) { std::cerr << "Usage: crossfeed apps\n"; return 1; }
        return cmd_apps();
    } else if (cmd == "exclude" || cmd == "include") {
        const bool exclude = (cmd == "exclude");
        if (argc != 3) {
            return cmd_exclude("", exclude);
        }
        return cmd_exclude(argv[2], exclude);
    } else if (cmd == "target") {
        return cmd_target(argc, argv);
    } else if (cmd == "set") {
        return cmd_set(argc, argv);
    } else if (cmd == "ab" || cmd == "meters") {
        std::string request;
        const std::string action = argc > 2 ? argv[2] : "";
        if (cmd == "ab" && argc == 3 && (action == "a" || action == "b" || action == "dry")) {
            request = action == "a" ? "AB A" : action == "b" ? "AB B" : "AB DRY";
        } else if (cmd == "ab" && argc == 4 && action == "store" &&
                   (std::string(argv[3]) == "a" || std::string(argv[3]) == "b")) {
            request = std::string(argv[3]) == "a" ? "AB STORE A" : "AB STORE B";
        } else if (cmd == "meters" && argc == 3 && action == "reset") request = "METERS RESET";
        else { std::cerr << "Usage: crossfeed ab store a|b; ab a|b|dry; meters reset\n"; return 1; }
        std::string response;
        if (!IpcClient::send_command(Config::get_socket_path(), request, response)) {
            std::cerr << "Crossfeed engine is not running.\n"; return 1;
        }
        std::cout << response << '\n';
        return has_ipc_error(response) ? 1 : 0;
    } else if (cmd == "upgrade" || cmd == "update") {
        return cmd_update(argc, argv, false);
    } else if (cmd == "check-update" || cmd == "check") {
        return cmd_update(argc, argv, true);
    } else if (cmd == "bench") {
        run_benchmark(argc, argv);
        return 0;
    } else if (cmd == "--version" || cmd == "-v") {
        std::cout << "pipewire-crossfeed " << CROSSFEED_VERSION_STRING << " (standalone)\n";
        return 0;
    } else if (cmd == "help" || cmd == "--help" || cmd == "-h") {
        print_help(argv[0]);
        return 0;
    } else {
        std::cerr << "Unknown command: " << cmd << "\n\n";
        print_help(argv[0]);
        return 1;
    }
}
