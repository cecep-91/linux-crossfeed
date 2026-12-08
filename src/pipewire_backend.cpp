#include "pipewire_backend.hpp"
#include "app_routing.hpp"
#include "protocol.hpp"
#include <spa/param/audio/format-utils.h>
#include <iostream>
#include <sstream>
#include <cstring>
#include <chrono>
#include <unistd.h>
#include <map>
#include <cctype>
#include <algorithm>

#ifndef PW_KEY_PORT_PASSIVE
#define PW_KEY_PORT_PASSIVE "port.passive"
#endif

namespace crossfeed {

bool is_valid_port_name(const std::string& name) {
    if (name.empty() || name.length() > 256) return false;
    for (char c : name) {
        if (!std::isalnum(static_cast<unsigned char>(c)) &&
            c != '_' && c != '-' && c != '.' && c != ':' && c != ' ') {
            return false;
        }
    }
    return true;
}

static inline void run_sys_cmd(const std::string& cmd) {
    const int res = system(cmd.c_str());
    if (res != 0) {
        const size_t space = cmd.find(' ');
        std::cerr << "[crossfeed] routing command failed (status " << res << "): "
                  << cmd.substr(0, space == std::string::npos ? cmd.size() : space) << "\n";
    }
}

// True when token appears in lower delimited by non-alphanumerics (or the
// string edges), so a bare "dp" penalty never fires inside "dragonfly".
// Digits count as boundaries too: kernel device names like "dp1" must keep
// the penalty a plain substring match used to give them.
static bool contains_delimited_token(const std::string& lower, const char* token) {
    const size_t length = std::strlen(token);
    size_t pos = lower.find(token);
    while (pos != std::string::npos) {
        const char before = pos == 0 ? '\0' : lower[pos - 1];
        const bool left_ok = pos == 0 || !std::isalnum(static_cast<unsigned char>(before)) ||
                             std::isdigit(static_cast<unsigned char>(before));
        const size_t end = pos + length;
        const char after = end == lower.size() ? '\0' : lower[end];
        const bool right_ok = end == lower.size() || !std::isalnum(static_cast<unsigned char>(after)) ||
                              std::isdigit(static_cast<unsigned char>(after));
        if (left_ok && right_ok) return true;
        pos = lower.find(token, pos + 1);
    }
    return false;
}

static bool is_crossfeed_sink(const std::string& name) {
    return name == "crossfeed" || name == "crossfeed_sink" || name == "Crossfeed" || name == "crossfeed-dsp";
}

static int score_physical_sink(const std::string& name) {
    if (name.empty() || name.length() > 256) return -1;
    if (is_crossfeed_sink(name)) return -1;

    std::string lower = name;
    for (char& c : lower) c = std::tolower(static_cast<unsigned char>(c));

    int score = 1000;

    const bool bluetooth = lower.find("bluez") != std::string::npos ||
                           lower.find("bluetooth") != std::string::npos ||
                           lower.find("a2dp") != std::string::npos;

    // Crossfeed is for headphones: an explicit wired headphone output outranks
    // everything else, including interfaces that may drive monitor speakers.
    // The bonus never stacks onto a bluetooth link: a headset dongle must not
    // use its "headset" name to outrank the wired jack the codec re-encodes.
    if (!bluetooth &&
        (lower.find("headphone") != std::string::npos || // Covers "headphones".
         lower.find("headset") != std::string::npos)) {
        score += 4000;
    }

    // USB Audio Interfaces / DACs (e.g. FiiO, Topping, Schiit, Dragonfly, Focusrite, etc.)
    if (lower.find("usb") != std::string::npos ||
        lower.find("dac") != std::string::npos ||
        lower.find("fiio") != std::string::npos ||
        lower.find("topping") != std::string::npos ||
        lower.find("dragonfly") != std::string::npos ||
        lower.find("audioquest") != std::string::npos ||
        lower.find("focusrite") != std::string::npos ||
        lower.find("schiit") != std::string::npos ||
        lower.find("motu") != std::string::npos ||
        lower.find("rme") != std::string::npos ||
        lower.find("soundblaster") != std::string::npos ||
        lower.find("creative") != std::string::npos) {
        score += 3000;
    }

    // Bluetooth headphones: convenient, but the codec re-encodes, so wired
    // headphone outputs stay ahead of it.
    if (bluetooth) {
        score += 2500;
    }

    // Analog line out / Stereo
    if (lower.find("analog") != std::string::npos ||
        lower.find("lineout") != std::string::npos) {
        score += 1500;
    }

    // Built-in Speaker
    if (lower.find("speaker") != std::string::npos) {
        score += 500;
    }

    // HDMI / DisplayPort (least preferred for crossfeed headphone listening)
    if (lower.find("hdmi") != std::string::npos ||
        lower.find("displayport") != std::string::npos ||
        contains_delimited_token(lower, "dp")) {
        score -= 800;
    }

    return score;
}

struct OutputRoute { std::string sink, left, right; };

// One pw-dump pass distilled into the same model the routing logic consumes:
// output routes, the port graph, and the metadata default sink. Everything
// below is pure parsing and fully exercised by the fake-pw-dump tests.
struct DumpView {
    std::vector<OutputRoute> routes;
    std::map<std::string, std::pair<std::vector<std::string>, std::vector<std::string>>> graph;
    std::string default_sink;
    // Stream (application) nodes: (node name -> application name). Feeds the
    // per-app routing policy; never the audio path.
    std::map<std::string, std::string> node_to_app;
};

static bool parse_pw_dump(const std::string& json, DumpView& out) {
    out = DumpView{};
    protocol::Json dump;
    if (!protocol::parse(json, dump) || dump.type != protocol::Json::Type::Array) return false;

    struct PortRef { std::string node; std::string port; };
    std::map<long long, std::string> node_names;                 // global id -> node name
    std::map<long long, std::string> node_media;                 // global id -> media.class
    std::map<long long, PortRef> ports;                          // global id -> node/port
    std::map<std::string, std::set<std::string>> sink_playback;  // sink node -> port names
    struct LinkRef { long long out_port = -1, in_port = -1; bool valid = false; };
    std::vector<LinkRef> links;

    // Pass 1: nodes and metadata (PipeWire objects may appear in any order).
    for (const auto& object : dump.array) {
        if (object.type != protocol::Json::Type::Object) continue;
        const long long id = static_cast<long long>(object.numeric("id", -1));
        const std::string type = object.text("type");
        const protocol::Json* info = object.find("info");
        const protocol::Json* props = info ? info->find("props") : nullptr;
        if (type.find("Interface:Node") != std::string::npos && props) {
            if (id < 0) continue;
            const std::string node_name = props->text("node.name");
            const std::string media = props->text("media.class");
            node_names[id] = node_name;
            node_media[id] = media;
            if (media.rfind("Stream", 0) == 0) {
                const std::string app_name = props->text("application.name");
                if (!node_name.empty() && !app_name.empty()) {
                    out.node_to_app[node_name] = app_name;
                }
            }
        } else if (type.find("Interface:Metadata") != std::string::npos) {
            const protocol::Json* entries = info ? info->find("metadata") : nullptr;
            if (!entries) entries = object.find("metadata");
            if (entries && entries->type == protocol::Json::Type::Array) {
                for (const auto& entry : entries->array) {
                    if (entry.text("key") != "default.audio.sink") continue;
                    if (const protocol::Json* value = entry.find("value")) {
                        if (value->type == protocol::Json::Type::String) {
                            protocol::Json inner;
                            if (!value->string.empty() && value->string.front() == '{' &&
                                protocol::parse(value->string, inner) &&
                                inner.type == protocol::Json::Type::Object) {
                                out.default_sink = inner.text("name");
                            } else {
                                out.default_sink = value->string;
                            }
                        } else {
                            out.default_sink = value->text("name");
                        }
                    }
                }
            }
        }
    }

    // Pass 2: ports (now all node IDs are known).
    for (const auto& object : dump.array) {
        if (object.type != protocol::Json::Type::Object) continue;
        const long long id = static_cast<long long>(object.numeric("id", -1));
        if (id < 0) continue;
        const std::string type = object.text("type");
        const protocol::Json* info = object.find("info");
        const protocol::Json* props = info ? info->find("props") : nullptr;
        if (type.find("Interface:Port") != std::string::npos && props) {
            const long long node_id = static_cast<long long>(props->numeric("node.id", -1));
            if (node_id < 0) continue;
            auto node_it = node_names.find(node_id);
            PortRef ref{node_it != node_names.end() ? node_it->second : std::string(),
                        props->text("port.name")};
            if (ref.node.empty() || ref.port.empty()) continue;
            ports[id] = ref;
            const std::string dir = props->text("port.direction");
            const auto media_it = node_media.find(node_id);
            const std::string& media = media_it != node_media.end() ? media_it->second : std::string();
            if (ref.port.rfind("playback_", 0) == 0 && dir != "out" && media.rfind("Stream", 0) != 0)
                sink_playback[ref.node].insert(ref.port);
        }
    }

    // Pass 3: links (now all port IDs are known).
    for (const auto& object : dump.array) {
        if (object.type != protocol::Json::Type::Object) continue;
        const std::string type = object.text("type");
        const protocol::Json* info = object.find("info");
        if (type.find("Interface:Link") != std::string::npos && info) {
            LinkRef link;
            link.out_port = static_cast<long long>(info->numeric("output-port-id", -1));
            link.in_port = static_cast<long long>(info->numeric("input-port-id", -1));
            link.valid = link.out_port >= 0 && link.in_port >= 0 &&
                         ports.count(link.out_port) && ports.count(link.in_port);
            links.push_back(link);
        }
    }

    // Routes: non-crossfeed sink nodes exposing a known stereo playback pair.
    // The sink name reaches pw-link and pactl command lines, so it must pass
    // the same charset gate as any other port name; node.name is arbitrary
    // client-controlled text and is rejected here before it can travel on.
    const std::pair<const char*, const char*> channels[] = {
        {"playback_FL", "playback_FR"}, {"playback_0", "playback_1"}, {"playback_AUX0", "playback_AUX1"}
    };
    for (const auto& sink : sink_playback) {
        if (is_crossfeed_sink(sink.first) || !is_valid_port_name(sink.first)) continue;
        for (const auto& pair : channels) {
            if (sink.second.count(pair.first) && sink.second.count(pair.second)) {
                out.routes.push_back({sink.first, sink.first + ":" + pair.first, sink.first + ":" + pair.second});
                break;
            }
        }
    }

    // Graph: link output port -> input port, named "node:port" as pw-link does.
    for (const auto& link : links) {
        if (!link.valid) continue;
        const std::string source = ports[link.out_port].node + ":" + ports[link.out_port].port;
        const std::string target = ports[link.in_port].node + ":" + ports[link.in_port].port;
        if (!is_valid_port_name(source) || !is_valid_port_name(target)) continue;
        out.graph[source].second.push_back(target);
        out.graph[target].first.push_back(source);
    }
    return true;
}

// One pw-dump invocation per pass replaces the pw-link/pactl discovery chain.
static bool query_pw_dump(DumpView& out, bool* discovery_failed = nullptr) {
    FILE* fp = popen("pw-dump 2>/dev/null", "r");
    if (!fp) return false;
    std::string json;
    char buf[4096];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) json.append(buf, n);
    const int status = pclose(fp);
    if (discovery_failed) *discovery_failed = (status != 0);
    return parse_pw_dump(json, out);
}

static std::vector<std::string> get_available_physical_sinks() {
    DumpView view;
    if (!query_pw_dump(view)) return {};
    std::vector<std::string> sinks;
    for (const auto& route : view.routes) sinks.push_back(route.sink);
    return sinks;
}

static std::string find_best_physical_sink() {
    const auto sinks = get_available_physical_sinks();
    std::string best_sink;
    int best_score = -1;
    for (const auto& s : sinks) {
        int sc = score_physical_sink(s);
        if (sc > best_score) {
            best_score = sc;
            best_sink = s;
        }
    }
    return best_sink;
}

bool PipeWireBackend::safe_pw_link(const std::string& src, const std::string& dst, bool disconnect) {
    if (!is_valid_port_name(src) || !is_valid_port_name(dst)) {
        return false;
    }
    std::string cmd = "pw-link ";
    if (disconnect) {
        cmd += "-d ";
    }
    cmd += "\"" + src + "\" \"" + dst + "\" 2>/dev/null";
    return system(cmd.c_str()) == 0;
}

static void on_filter_process(void *userdata, struct spa_io_position *position) {
    auto *backend = static_cast<PipeWireBackend*>(userdata);
    backend->process_audio(position);
}

static const struct pw_filter_events filter_events = {
    .version = PW_VERSION_FILTER_EVENTS,
    .destroy = nullptr,
    .state_changed = [](void* data, enum pw_filter_state, enum pw_filter_state state, const char* error) {
        static_cast<PipeWireBackend*>(data)->filter_state_changed(state, error);
    },
    .io_changed = nullptr,
    .param_changed = nullptr,
    .add_buffer = nullptr,
    .remove_buffer = nullptr,
    .process = on_filter_process,
    .drained = nullptr,
    .command = nullptr
};

PipeWireBackend::PipeWireBackend() = default;

PipeWireBackend::~PipeWireBackend() {
    cleanup();
}

std::string PipeWireBackend::get_active_target() const {
    std::lock_guard<std::mutex> lock(target_mutex_);
    return reported_target_;
}

void PipeWireBackend::set_active_target(const std::string& target) {
    active_target_sink_ = target; // Lifecycle/link thread only.
    std::lock_guard<std::mutex> lock(target_mutex_);
    reported_target_ = target;
}

std::string PipeWireBackend::get_requested_target() const {
    std::lock_guard<std::mutex> lock(request_mutex_);
    return requested_target_;
}

std::string PipeWireBackend::get_output_state() const {
    switch (output_state_.load()) {
        case OutputState::Ready: return "ready";
        case OutputState::Waiting: return "waiting";
        case OutputState::UserDefault: return "user_default";
        default: return "reconnecting";
    }
}

bool PipeWireBackend::load_null_sink() {
    // 1. Check if module-null-sink for crossfeed is already loaded
    FILE* fp = popen("pactl list short modules 2>/dev/null | awk '/module-null-sink/ && /(^|[[:space:]])sink_name=crossfeed([[:space:]]|$)/ {print $1; exit}'", "r");
    if (fp) {
        char buf[64] = {0};
        if (fgets(buf, sizeof(buf), fp)) {
            try {
                null_sink_module_index_ = std::stoul(buf);
                own_module_ = false;
            } catch (...) {}
        }
        pclose(fp);
    }

    // 2. Load module-null-sink
    if (null_sink_module_index_ == 0xFFFFFFFFU) {
        fp = popen("pactl load-module module-null-sink sink_name=crossfeed sink_properties=device.description=Crossfeed 2>/dev/null", "r");
        if (fp) {
            char buf[64] = {0};
            if (fgets(buf, sizeof(buf), fp)) {
                try {
                    null_sink_module_index_ = std::stoul(buf);
                    own_module_ = true;
                } catch (...) {}
            }
            pclose(fp);
        }
    }

    if (null_sink_module_index_ == 0xFFFFFFFFU) {
        return false;
    }

    return true;
}

static long long sink_index_by_name(const char* sink_name) {
    if (!sink_name || !is_valid_port_name(sink_name)) return -1;
    const std::string cmd = std::string("pactl list short sinks 2>/dev/null | awk '$2 == \"") + sink_name + "\" {print $1; exit}'";
    FILE* fp = popen(cmd.c_str(), "r");
    if (!fp) return -1;
    char buf[64] = {0};
    const bool read_ok = fgets(buf, sizeof(buf), fp) != nullptr;
    pclose(fp);
    if (!read_ok) return -1;
    try {
        return std::stoll(buf);
    } catch (...) {
        return -1;
    }
}

long long PipeWireBackend::crossfeed_sink_index() {
    return sink_index_by_name("crossfeed");
}

std::set<std::string> PipeWireBackend::excluded_snapshot() {
    std::lock_guard<std::mutex> lock(request_mutex_);
    return excluded_apps_;
}

void PipeWireBackend::migrate_inputs_to_crossfeed(bool fallback_shell) {
    excluded_dirty_.store(false, std::memory_order_release);
    std::vector<SinkInput> inputs;
    if (query_sink_inputs(inputs)) {
        const auto excluded = excluded_snapshot();
        const long long cf = crossfeed_sink_index();
        const long long ee = sink_index_by_name("easyeffects_sink");
        apply_app_routing(inputs, excluded, cf, ee, "crossfeed",
                          active_target_sink_, !active_target_sink_.empty());
    } else if (fallback_shell) {
        std::string init_move_cmd =
            "cf_idx=$(pactl list short sinks 2>/dev/null | awk '$2 == \"crossfeed\" {print $1; exit}'); "
            "ee_idx=$(pactl list short sinks 2>/dev/null | awk '$2 == \"easyeffects_sink\" {print $1; exit}'); "
            "pactl list short sink-inputs 2>/dev/null | while read -r id s_idx rest; do "
            "  [ -n \"$id\" ] && [ -n \"$s_idx\" ] && [ \"$s_idx\" != \"$cf_idx\" ] && [ \"$s_idx\" != \"$ee_idx\" ] && pactl move-sink-input \"$id\" crossfeed 2>/dev/null; "
            "done";
        run_sys_cmd(init_move_cmd);
    }
}

void PipeWireBackend::activate_routing() {
    // 3. Move active sink inputs to crossfeed so ongoing audio immediately
    // routes through the filter, preserving intermediate chains (EasyEffects)
    // and honoring per-app exclusions: excluded apps stay on, or return to,
    // the active physical target.
    migrate_inputs_to_crossfeed(true);

    // 4. Set crossfeed as default sink
    run_sys_cmd("pactl set-default-sink crossfeed 2>/dev/null");
    routing_active_.store(true);
}

void PipeWireBackend::unload_null_sink() {
    // 1. Restore original default sink and move active crossfeed streams back.
    // The name is interpolated into pactl command lines, so anything that does
    // not pass the charset gate is discarded rather than passed to a shell.
    std::string restore_sink = original_default_sink_;
    if (routing_active_.load()) {
        const auto available = get_available_physical_sinks();
        if (!available.empty() &&
            std::find(available.begin(), available.end(), restore_sink) == available.end()) {
            restore_sink.clear();
        }
        if (restore_sink.empty() || is_crossfeed_sink(restore_sink)) {
            if (available.empty() ||
                std::find(available.begin(), available.end(), active_target_sink_) != available.end()) {
                restore_sink = active_target_sink_;
            }
        }
        if (restore_sink.empty() || is_crossfeed_sink(restore_sink)) {
            int best_score = -1;
            for (const auto& s : available) {
                const int sc = score_physical_sink(s);
                if (sc > best_score) {
                    best_score = sc;
                    restore_sink = s;
                }
            }
        }
    } else if (restore_sink.empty() || is_crossfeed_sink(restore_sink)) {
        restore_sink = active_target_sink_;
    }
    if (routing_active_.load() && !restore_sink.empty() && !is_valid_port_name(restore_sink)) {
        // The name reaches pactl command lines, so anything failing the charset
        // gate is discarded — but streams still need somewhere to land before
        // the null sink unloads, so fall back to a real physical sink once.
        std::cerr << "[crossfeed] Refusing to restore malformed sink name.\n";
        restore_sink = find_best_physical_sink();
        if (!is_valid_port_name(restore_sink)) restore_sink.clear();
    }

    if (routing_active_.load() && !restore_sink.empty()) {
        std::string move_cmd =
            "cf_idx=$(pactl list short sinks 2>/dev/null | awk '$2 == \"crossfeed\" {print $1; exit}'); "
            "pactl list short sink-inputs 2>/dev/null | while read -r id s_idx rest; do "
            "  [ -n \"$id\" ] && [ -n \"$s_idx\" ] && [ \"$s_idx\" = \"$cf_idx\" ] && pactl move-sink-input \"$id\" \"" + restore_sink + "\" 2>/dev/null; "
            "done";
        run_sys_cmd(move_cmd);
        std::string def_cmd = "pactl set-default-sink \"" + restore_sink + "\" 2>/dev/null";
        run_sys_cmd(def_cmd);
    }

    // Never unload a sink that was already present before this instance.
    if (own_module_ && null_sink_module_index_ != 0xFFFFFFFFU) {
        run_sys_cmd("pactl unload-module " + std::to_string(null_sink_module_index_) + " >/dev/null 2>&1");
    }
    null_sink_module_index_ = 0xFFFFFFFFU;
    own_module_ = false;
    routing_active_.store(false);
}

std::vector<SinkDevice> PipeWireBackend::list_sinks() {
    std::vector<SinkDevice> sinks;
    const auto raw_sinks = get_available_physical_sinks();
    std::string current_target = get_active_target();
    for (const auto& s : raw_sinks) {
        SinkDevice dev;
        dev.name = s;
        dev.description = s;
        dev.is_default = (s == current_target);
        sinks.push_back(dev);
    }
    return sinks;
}

void PipeWireBackend::set_excluded_apps(const std::vector<std::string>& apps) {
    {
        std::lock_guard<std::mutex> lock(request_mutex_);
        excluded_apps_.clear();
        for (const auto& app : apps) {
            if (!app.empty() && excluded_apps_.size() < 32) excluded_apps_.insert(app);
        }
    }
    // Wake the link worker so policy changes take effect on the worker thread
    // instead of blocking IPC callers in synchronous pactl subprocesses.
    excluded_dirty_.store(true, std::memory_order_release);
    wake_worker_.store(true, std::memory_order_release);
}

std::vector<std::pair<std::string, bool>> PipeWireBackend::app_statuses() {
    std::vector<std::pair<std::string, bool>> result;
    std::vector<SinkInput> inputs;
    if (!query_sink_inputs(inputs)) return result;
    const auto excluded = excluded_snapshot();
    for (const auto& status : list_app_statuses(inputs, excluded, crossfeed_sink_index()))
        result.emplace_back(status.name, status.excluded);
    return result;
}

bool PipeWireBackend::set_target(const std::string& target) {
    const std::string requested = target.empty() ? "auto" : target;
    if (requested != "auto" && (!is_valid_port_name(requested) || is_crossfeed_sink(requested))) return false;
    {
        std::lock_guard<std::mutex> lock(request_mutex_);
        requested_target_ = requested;
    }
    wake_worker_.store(true, std::memory_order_release);
    return true;
}

bool PipeWireBackend::reconcile_target(const DumpView& view) {
    const auto& routes = view.routes;
    observed_default_sink_ = view.default_sink;
    if (original_default_sink_.empty() && !routing_active_.load() &&
        !view.default_sink.empty() && !is_crossfeed_sink(view.default_sink) &&
        is_valid_port_name(view.default_sink)) {
        original_default_sink_ = view.default_sink;
    }
    LinkGraph graph;
    for (const auto& entry : view.graph)
        graph[entry.first] = {entry.second.first, entry.second.second};
    // The server also changes its default automatically during unplug/replug.
    // After initial selection, keep Auto's remembered preference rather than
    // interpreting a transient fallback default as an explicit user request.
    const auto find_route = [&](const std::string& name) -> const OutputRoute* {
        for (const auto& route : routes) if (route.sink == name) return &route;
        return nullptr;
    };
    const OutputRoute* best = nullptr;
    for (const auto& route : routes)
        if (!best || score_physical_sink(route.sink) > score_physical_sink(best->sink)) best = &route;

    const std::string requested = get_requested_target();
    if (requested != applied_request_) {
        applied_request_ = requested;
        auto_preferred_sink_.clear();
        auto_preferred_missing_ = false;
        user_opt_out_ = false; // An explicit target selection is a fresh instruction.
    }
    const OutputRoute* desired = nullptr;
    if (requested != "auto") {
        desired = find_route(requested);
    } else {
        const auto* system_default = find_route(observed_default_sink_);
        const auto* preferred = find_route(auto_preferred_sink_);
        const bool returning = preferred && (auto_preferred_missing_ || active_target_sink_ != auto_preferred_sink_);
        if (auto_preferred_sink_.empty()) {
            desired = system_default ? system_default : best;
            if (desired) auto_preferred_sink_ = desired->sink;
        } else if (!preferred) {
            auto_preferred_missing_ = true;
            desired = best; // Temporary fallback; remember the disconnected DAC.
        } else {
            desired = preferred;
            if (!returning && best && !previous_physical_sinks_.count(best->sink) &&
                score_physical_sink(best->sink) > score_physical_sink(preferred->sink)) {
                desired = best;
                auto_preferred_sink_ = desired->sink;
            }
        }
    }
    previous_physical_sinks_.clear();
    for (const auto& route : routes) previous_physical_sinks_.insert(route.sink);

    const auto linked = [&](const std::string& source, const std::string& destination) {
        const auto found = graph.find(source);
        return found != graph.end() && std::find(found->second.outputs.begin(), found->second.outputs.end(), destination) != found->second.outputs.end();
    };
    if (!desired) {
        // An explicit missing target waits rather than playing on another device.
        for (const char* source : {"crossfeed-dsp:out_FL", "crossfeed-dsp:out_FR"}) {
            const auto found = graph.find(source);
            if (found != graph.end()) for (const auto& destination : found->second.outputs)
                safe_pw_link(source, destination, true);
        }
        output_state_.store(OutputState::Waiting);
        return false;
    }

    // Connect both new channels before retiring a working route. On partial
    // failure, undo only links created by this attempt and retry next pass.
    const bool had_left = linked("crossfeed-dsp:out_FL", desired->left);
    const bool had_right = linked("crossfeed-dsp:out_FR", desired->right);
    const bool left = had_left || safe_pw_link("crossfeed-dsp:out_FL", desired->left);
    const bool right = had_right || safe_pw_link("crossfeed-dsp:out_FR", desired->right);
    if (!left || !right) {
        if (left && !had_left) safe_pw_link("crossfeed-dsp:out_FL", desired->left, true);
        if (right && !had_right) safe_pw_link("crossfeed-dsp:out_FR", desired->right, true);
        output_state_.store(OutputState::Reconnecting);
        return false;
    }
    for (const auto& channel : {std::make_pair("crossfeed-dsp:out_FL", desired->left),
                                std::make_pair("crossfeed-dsp:out_FR", desired->right)}) {
        const auto found = graph.find(channel.first);
        if (found != graph.end()) for (const auto& destination : found->second.outputs)
            if (destination != channel.second) safe_pw_link(channel.first, destination, true);
    }
    if (desired->sink == auto_preferred_sink_) auto_preferred_missing_ = false;
    set_active_target(desired->sink);
    target_playback_fl_ = desired->left;
    target_playback_fr_ = desired->right;
    return true;
}

bool PipeWireBackend::init(CrossfeedDSP* dsp, const std::string& target_sink, uint32_t sample_rate, uint32_t buffer_frames) {
    cleanup();
    stop_requested_.store(false, std::memory_order_release);
    failed_.store(false, std::memory_order_release);
    if (!dsp || buffer_frames == 0 || buffer_frames > 65536) return false;

    dsp_ = dsp;
    sample_rate_ = sample_rate;
    buffer_frames_ = buffer_frames;
    if (!set_target(target_sink)) {
        std::cerr << "[crossfeed] Error: Invalid target sink name.\n";
        return false;
    }
    // Keep the service alive if no output is present yet. Routing is activated
    // only after the worker has verified the complete stereo bridge.
    std::cout << "[crossfeed] Native PipeWire filter waiting for output routing.\n";

    if (!load_null_sink()) {
        std::cerr << "[crossfeed] Failed to initialize 'crossfeed' virtual sink." << std::endl;
        return false;
    }

    pw_init(nullptr, nullptr);
    pw_initialized_ = true;

    loop_ = pw_main_loop_new(nullptr);
    if (!loop_) {
        cleanup();
        return false;
    }
    control_timer_ = pw_loop_add_timer(pw_main_loop_get_loop(loop_),
        [](void* data, uint64_t) { static_cast<PipeWireBackend*>(data)->service_control(); }, this);
    if (!control_timer_) {
        cleanup();
        return false;
    }
    timespec interval{0, 5000000}; // 5 ms; runs off the RT data thread.
    if (pw_loop_update_timer(pw_main_loop_get_loop(loop_), control_timer_, &interval, &interval, false) < 0) {
        cleanup();
        return false;
    }

    struct pw_properties *props = pw_properties_new(
        PW_KEY_MEDIA_TYPE, "Audio",
        PW_KEY_MEDIA_CATEGORY, "Filter",
        PW_KEY_MEDIA_ROLE, "DSP",
        PW_KEY_NODE_NAME, "crossfeed-dsp",
        PW_KEY_NODE_DESCRIPTION, "Crossfeed DSP Filter",
        PW_KEY_NODE_PASSIVE, "true",
        PW_KEY_NODE_AUTOCONNECT, "false",
        NULL
    );

    filter_ = pw_filter_new_simple(
        pw_main_loop_get_loop(loop_),
        "crossfeed-dsp",
        props,
        &filter_events,
        this
    );
    if (!filter_) {
        cleanup();
        return false;
    }

    in_port_l_ = pw_filter_add_port(
        filter_, PW_DIRECTION_INPUT, PW_FILTER_PORT_FLAG_MAP_BUFFERS,
        0, pw_properties_new(
            PW_KEY_FORMAT_DSP, "32 bit float mono audio",
            PW_KEY_PORT_NAME, "in_FL",
            PW_KEY_AUDIO_CHANNEL, "FL",
            PW_KEY_PORT_PASSIVE, "true",
            NULL),
        NULL, 0
    );
    in_port_r_ = pw_filter_add_port(
        filter_, PW_DIRECTION_INPUT, PW_FILTER_PORT_FLAG_MAP_BUFFERS,
        0, pw_properties_new(
            PW_KEY_FORMAT_DSP, "32 bit float mono audio",
            PW_KEY_PORT_NAME, "in_FR",
            PW_KEY_AUDIO_CHANNEL, "FR",
            PW_KEY_PORT_PASSIVE, "true",
            NULL),
        NULL, 0
    );

    out_port_l_ = pw_filter_add_port(
        filter_, PW_DIRECTION_OUTPUT, PW_FILTER_PORT_FLAG_MAP_BUFFERS,
        0, pw_properties_new(
            PW_KEY_FORMAT_DSP, "32 bit float mono audio",
            PW_KEY_PORT_NAME, "out_FL",
            PW_KEY_AUDIO_CHANNEL, "FL",
            PW_KEY_PORT_PASSIVE, "true",
            NULL),
        NULL, 0
    );
    out_port_r_ = pw_filter_add_port(
        filter_, PW_DIRECTION_OUTPUT, PW_FILTER_PORT_FLAG_MAP_BUFFERS,
        0, pw_properties_new(
            PW_KEY_FORMAT_DSP, "32 bit float mono audio",
            PW_KEY_PORT_NAME, "out_FR",
            PW_KEY_AUDIO_CHANNEL, "FR",
            PW_KEY_PORT_PASSIVE, "true",
            NULL),
        NULL, 0
    );

    if (!in_port_l_ || !in_port_r_ || !out_port_l_ || !out_port_r_) {
        cleanup();
        return false;
    }

    if (pw_filter_connect(filter_, PW_FILTER_FLAG_RT_PROCESS, nullptr, 0) < 0) {
        std::cerr << "[crossfeed] Failed to connect pw_filter." << std::endl;
        cleanup();
        return false;
    }

    dsp_->request_sample_rate(sample_rate_.load());
    if (!dsp_->service_sample_rate()) {
        cleanup();
        return false;
    }
    return true;
}

void PipeWireBackend::service_control() {
    if (stop_requested_.load()) {
        pw_main_loop_quit(loop_);
        return;
    }
    dsp_->service_sample_rate();
}

void PipeWireBackend::filter_state_changed(enum pw_filter_state state, const char* error) {
    if (state == PW_FILTER_STATE_ERROR) {
        std::cerr << "[crossfeed] PipeWire filter error: " << (error ? error : "unknown") << '\n';
        failed_.store(true);
        stop();
    }
}

void PipeWireBackend::process_audio(struct spa_io_position *position) {
    const uint32_t n_samples = position ? position->clock.duration : buffer_frames_.load();
    if (n_samples == 0) return;
    buffer_frames_.store(n_samples, std::memory_order_relaxed);
    if (position) {
        const auto& rate = position->clock.rate;
        const uint32_t hz = rate.num > 0
            ? static_cast<uint32_t>((static_cast<uint64_t>(rate.denom) + rate.num / 2) / rate.num)
            : 0;
        sample_rate_.store(hz, std::memory_order_relaxed);
        // Reported graph delay for this node, converted to microseconds;
        // 0 means "unknown". Relaxed: telemetry only, never audio decisions.
        if (hz > 0 && position->clock.delay >= 0) {
            const uint64_t delay_us = static_cast<uint64_t>(position->clock.delay) * 1000000ULL / hz;
            reported_latency_us_.store(
                static_cast<uint32_t>(std::min<uint64_t>(delay_us, 0xFFFFFFFFULL)),
                std::memory_order_relaxed);
        } else {
            reported_latency_us_.store(0, std::memory_order_relaxed);
        }
        // A nonzero invalid rate keeps DSP in dry fallback until negotiation
        // supplies a supported rate. No getters, mutexes, or coefficient math.
        dsp_->request_sample_rate(hz == 0 ? 1 : hz);
    }

    float *in_l = static_cast<float*>(pw_filter_get_dsp_buffer(in_port_l_, n_samples));
    float *in_r = static_cast<float*>(pw_filter_get_dsp_buffer(in_port_r_, n_samples));
    float *out_l = static_cast<float*>(pw_filter_get_dsp_buffer(out_port_l_, n_samples));
    float *out_r = static_cast<float*>(pw_filter_get_dsp_buffer(out_port_r_, n_samples));

    if (!out_l || !out_r) return;

    if (in_l && in_r) {
        dsp_->process_planar(in_l, in_r, out_l, out_r, n_samples);
    } else if (in_l) {
        dsp_->process_planar(in_l, in_l, out_l, out_r, n_samples);
    } else if (in_r) {
        dsp_->process_planar(in_r, in_r, out_l, out_r, n_samples);
    } else {
        std::memset(out_l, 0, n_samples * sizeof(float));
        std::memset(out_r, 0, n_samples * sizeof(float));
    }
}

void PipeWireBackend::link_manager_loop() {
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    int consecutive_stable = 0;
    while (!stop_requested_.load()) {
        // Discovery runs on EVERY pass, even after an arbitrarily long stable
        // session. Health-based backoff must never disable hotplug detection.
        const bool healthy = service_routing();
        consecutive_stable = healthy ? std::min(consecutive_stable + 1, 4) : 0;
        const int sleep_ms = consecutive_stable >= 4 ? 1000 : 250;
        for (int elapsed = 0; elapsed < sleep_ms && !stop_requested_.load(); elapsed += 50) {
            if (wake_worker_.exchange(false, std::memory_order_acq_rel)) break;
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }
}

bool PipeWireBackend::service_routing() {
    if (stop_requested_.load()) return false;
    // One pw-dump pass supplies routes, the link graph, and the default sink.
    DumpView view;
    bool discovery_failed = false;
    if (!query_pw_dump(view, &discovery_failed) || discovery_failed) {
        output_state_.store(OutputState::Reconnecting);
        return false; // A failed query is not proof that a device was unplugged.
    }
    LinkGraph graph;
    for (const auto& entry : view.graph)
        graph[entry.first] = {entry.second.first, entry.second.second};
    const bool output_ready = reconcile_target(view);

    // 1. Maintain input bridge: crossfeed:monitor -> crossfeed-dsp:in
    // Ensure ONLY crossfeed:monitor is connected to crossfeed-dsp:in.
    // If rogue streams connected directly to crossfeed-dsp:in, redirect them to crossfeed virtual sink.
    bool in_fl_linked = false;
    auto in_fl_it = graph.find("crossfeed-dsp:in_FL");
    if (in_fl_it != graph.end()) {
        for (const auto& src : in_fl_it->second.inputs) {
            if (src == "crossfeed:monitor_FL") {
                in_fl_linked = true;
            } else {
                // Rogue stream bypassing virtual mixer directly into DSP port!
                safe_pw_link(src, "crossfeed-dsp:in_FL", true);
                safe_pw_link(src, "crossfeed:playback_FL");
            }
        }
    }
    if (!in_fl_linked) {
        in_fl_linked = safe_pw_link("crossfeed:monitor_FL", "crossfeed-dsp:in_FL");
    }

    bool in_fr_linked = false;
    auto in_fr_it = graph.find("crossfeed-dsp:in_FR");
    if (in_fr_it != graph.end()) {
        for (const auto& src : in_fr_it->second.inputs) {
            if (src == "crossfeed:monitor_FR") {
                in_fr_linked = true;
            } else {
                safe_pw_link(src, "crossfeed-dsp:in_FR", true);
                safe_pw_link(src, "crossfeed:playback_FR");
            }
        }
    }
    if (!in_fr_linked) {
        in_fr_linked = safe_pw_link("crossfeed:monitor_FR", "crossfeed-dsp:in_FR");
    }

    // Prune stale rerouted-link journal entries whose source/redirected link vanished.
    rerouted_links_.erase(std::remove_if(rerouted_links_.begin(), rerouted_links_.end(),
        [&](const ReroutedLink& entry) {
            const auto found = graph.find(entry.source);
            if (found == graph.end()) return true;
            const auto& outs = found->second.outputs;
            return std::find(outs.begin(), outs.end(), entry.redirected) == outs.end();
        }), rerouted_links_.end());

    const auto record_rerouted = [&](const std::string& src, const std::string& orig, const std::string& redir) {
        if (rerouted_links_.size() >= 256) return;
        for (const auto& entry : rerouted_links_) {
            if (entry.source == src && entry.original == orig && entry.redirected == redir) return;
        }
        rerouted_links_.push_back({src, orig, redir});
    };

    // 3. Auto-reroute any stream playing directly to target physical sink into crossfeed virtual sink
    bool rogue_target_found = false;
    const auto excluded = excluded_snapshot();
    const auto is_port_excluded = [&](const std::string& port) {
        if (excluded.empty()) return false;
        const auto colon = port.find(':');
        const std::string node = colon == std::string::npos ? port : port.substr(0, colon);
        const auto app_it = view.node_to_app.find(node);
        const std::string& app = app_it != view.node_to_app.end() ? app_it->second : std::string();
        for (const auto& ex : excluded) {
            if (strcasecmp(ex.c_str(), node.c_str()) == 0 ||
                (!app.empty() && strcasecmp(ex.c_str(), app.c_str()) == 0)) {
                return true;
            }
        }
        return false;
    };

    const auto is_self_port = [](const std::string& port) {
        const auto colon = port.find(':');
        const std::string node = colon == std::string::npos ? port : port.substr(0, colon);
        return is_crossfeed_sink(node);
    };

    if (output_ready && !target_playback_fl_.empty()) {
        auto tgt_fl_it = graph.find(target_playback_fl_);
        if (tgt_fl_it != graph.end()) {
            for (const auto& src : tgt_fl_it->second.inputs) {
                if (!is_self_port(src) && is_valid_port_name(src)) {
                    if (is_port_excluded(src)) continue; // Respect per-app exclusions!
                    const std::string redirected = "crossfeed:playback_FL";
                    if (safe_pw_link(src, redirected)) {
                        if (safe_pw_link(src, target_playback_fl_, true)) {
                            record_rerouted(src, target_playback_fl_, redirected);
                            rogue_target_found = true;
                        } else {
                            safe_pw_link(src, redirected, true);
                        }
                    }
                }
            }
        }
    }

    if (output_ready && !target_playback_fr_.empty()) {
        auto tgt_fr_it = graph.find(target_playback_fr_);
        if (tgt_fr_it != graph.end()) {
            for (const auto& src : tgt_fr_it->second.inputs) {
                if (!is_self_port(src) && is_valid_port_name(src)) {
                    if (is_port_excluded(src)) continue; // Respect per-app exclusions!
                    const std::string redirected = "crossfeed:playback_FR";
                    if (safe_pw_link(src, redirected)) {
                        if (safe_pw_link(src, target_playback_fr_, true)) {
                            record_rerouted(src, target_playback_fr_, redirected);
                            rogue_target_found = true;
                        } else {
                            safe_pw_link(src, redirected, true);
                        }
                    }
                }
            }
        }
    }

    // If rogue streams bypassed Crossfeed to play directly to physical sink,
    // also migrate sink-inputs bound to physical sinks into crossfeed so
    // WirePlumber updates its stream restore preference — excluding apps the
    // user has asked to keep out, and returning any excluded app that ended
    // up inside back to the active target.
    if (rogue_target_found) {
        migrate_inputs_to_crossfeed(true);
    }

    // Excluded apps must never sit inside crossfeed, even on steady passes
    // (e.g. excluded after activation, or moved by the desktop environment).
    if (output_ready && routing_active_.load()) {
        const bool policy_dirty = excluded_dirty_.exchange(false, std::memory_order_acq_rel);
        if (policy_dirty) {
            migrate_inputs_to_crossfeed(false);
        } else if (!excluded.empty() && !active_target_sink_.empty()) {
            std::vector<SinkInput> inputs;
            if (query_sink_inputs(inputs)) {
                const long long cf = crossfeed_sink_index();
                bool on_cf = false;
                for (const auto& input : inputs)
                    if (input.sink == cf && input_excluded(input, excluded)) { on_cf = true; break; }
                if (on_cf) {
                    const long long ee = sink_index_by_name("easyeffects_sink");
                    apply_app_routing(inputs, excluded, cf, ee, "crossfeed",
                                      active_target_sink_, true);
                }
            }
        }
    }

    const bool bridge_ready = in_fl_linked && in_fr_linked && output_ready;
    if (bridge_ready) {
        if (!routing_active_.load()) {
            activate_routing(); // Claims the default sink exactly once.
            user_opt_out_ = false;
        } else if (!user_opt_out_ && prev_healthy_default_ == "crossfeed" &&
                   !observed_default_sink_.empty() && observed_default_sink_ != "crossfeed" &&
                   !prev_healthy_target_.empty() && prev_healthy_target_ == active_target_sink_) {
            // Same healthy target but the system default moved away from us:
            // a deliberate user choice. Never claw it back; keep serving the
            // streams already routed through crossfeed. (A server fallback
            // during device churn also changes the target, which this rules
            // out by requiring an unchanged active target.)
            user_opt_out_ = true;
        } else if (observed_default_sink_ == "crossfeed") {
            user_opt_out_ = false;
        }
        prev_healthy_default_ = observed_default_sink_;
        prev_healthy_target_ = active_target_sink_;
        output_state_.store(user_opt_out_ ? OutputState::UserDefault : OutputState::Ready);
    } else if (output_ready) {
        output_state_.store(OutputState::Reconnecting);
    }
    return bridge_ready && !rogue_target_found;
}

void PipeWireBackend::restore_all_links() {
    for (const auto& link : rerouted_links_) {
        // If the user removed our link in the meantime, leave their route alone.
        if (safe_pw_link(link.source, link.redirected, true))
            safe_pw_link(link.source, link.original);
    }
    rerouted_links_.clear();
    safe_pw_link("crossfeed:monitor_FL", "crossfeed-dsp:in_FL", true);
    safe_pw_link("crossfeed:monitor_FR", "crossfeed-dsp:in_FR", true);
    safe_pw_link("crossfeed-dsp:out_FL", target_playback_fl_, true);
    safe_pw_link("crossfeed-dsp:out_FR", target_playback_fr_, true);
    unload_null_sink();
}

bool PipeWireBackend::run() {
    if (!loop_ || !filter_) return false;
    if (stop_requested_.load(std::memory_order_acquire)) {
        cleanup();
        return !failed_.load();
    }

    running_.store(true, std::memory_order_release);
    link_thread_ = std::thread(&PipeWireBackend::link_manager_loop, this);

    std::cout << "[crossfeed] Native PipeWire DSP filter running. Real-time audio active.\n";
    pw_main_loop_run(loop_);

    cleanup();
    return !failed_.load();
}

void PipeWireBackend::stop() {
    stop_requested_.store(true);
}

void PipeWireBackend::cleanup() {
    stop_requested_.store(true);
    running_.store(false);
    if (link_thread_.joinable()) link_thread_.join();
    if (filter_) {
        pw_filter_set_active(filter_, false);
        restore_all_links();
        pw_filter_destroy(filter_);
        filter_ = nullptr;
    } else if (null_sink_module_index_ != 0xFFFFFFFFU) {
        unload_null_sink();
    }
    if (loop_) {
        if (control_timer_) {
            pw_loop_destroy_source(pw_main_loop_get_loop(loop_), control_timer_);
            control_timer_ = nullptr;
        }
        pw_main_loop_destroy(loop_);
        loop_ = nullptr;
    }
    if (pw_initialized_) {
        pw_deinit();
        pw_initialized_ = false;
    }
}

} // namespace crossfeed
