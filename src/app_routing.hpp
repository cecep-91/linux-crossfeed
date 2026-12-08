// Per-application routing policy for the PipeWire backend.
// Sink-input identity comes from `pactl -f json list sink-inputs` (parsed with
// the shared protocol codec); stream-node identity comes from pw-dump. All of
// this runs on the link thread, never the audio path.
//
// Excluded apps are never moved into the crossfeed sink, and any that sit on
// it are moved back to the active target. Included in unit tests via fakes.
#include "pipewire_backend.hpp"
#include "protocol.hpp"
#include <cstdio>
#include <set>
#include <strings.h>

namespace crossfeed {

struct SinkInput {
    long long index = -1;
    long long sink = -1;
    std::string app_name;    // application.name
    std::string process;     // application.process.binary
    std::string node_name;   // node.name
};

// One coherent sink-input snapshot; empty result with ok=false on failure.
inline bool query_sink_inputs(std::vector<SinkInput>& out) {
    out.clear();
    FILE* fp = popen("pactl -f json list sink-inputs 2>/dev/null", "r");
    if (!fp) return false;
    std::string json;
    char buf[8192];
    size_t n;
    while ((n = fread(buf, 1, sizeof(buf), fp)) > 0) json.append(buf, n);
    if (pclose(fp) != 0) return false;
    protocol::Json doc;
    if (!protocol::parse(json, doc) || doc.type != protocol::Json::Type::Array) return false;
    for (const auto& entry : doc.array) {
        if (entry.type != protocol::Json::Type::Object) continue;
        SinkInput input;
        input.index = static_cast<long long>(entry.numeric("index", -1));
        input.sink = static_cast<long long>(entry.numeric("sink", -1));
        if (const protocol::Json* props = entry.find("properties"); props && props->type == protocol::Json::Type::Object) {
            input.app_name = props->text("application.name");
            input.process = props->text("application.process.binary");
            input.node_name = props->text("node.name");
        }
        if (input.index >= 0 && input.sink >= 0) out.push_back(input);
    }
    return true;
}

// An input is excluded when any of its identities matches the exclusion list (case-insensitive).
inline bool input_excluded(const SinkInput& input, const std::set<std::string>& excluded) {
    if (excluded.empty()) return false;
    for (const auto& ex : excluded) {
        if ((!input.app_name.empty() && strcasecmp(ex.c_str(), input.app_name.c_str()) == 0) ||
            (!input.process.empty() && strcasecmp(ex.c_str(), input.process.c_str()) == 0) ||
            (!input.node_name.empty() && strcasecmp(ex.c_str(), input.node_name.c_str()) == 0)) {
            return true;
        }
    }
    return false;
}

// Apply the routing policy: move every non-excluded foreign input into
// `destination`, skip EasyEffects passthrough, and move excluded inputs that
// sit on `crossfeed_index` back to `fallback`. Returns the number of moves.
inline int apply_app_routing(const std::vector<SinkInput>& inputs,
                             const std::set<std::string>& excluded,
                             long long crossfeed_index, long long easyeffects_index,
                             const std::string& destination, const std::string& fallback,
                             bool have_fallback) {
    const bool dest_valid = is_valid_port_name(destination);
    const bool fallback_valid = have_fallback && is_valid_port_name(fallback);
    int moves = 0;
    for (const auto& input : inputs) {
        if (input.index < 0) continue;
        const bool excluded_now = input_excluded(input, excluded);
        if (excluded_now) {
            if (fallback_valid && input.sink == crossfeed_index) {
                std::string cmd = "pactl move-sink-input " + std::to_string(input.index) +
                    " \"" + fallback + "\" 2>/dev/null";
                if (system(cmd.c_str()) == 0) ++moves;
            }
            continue;
        }
        if (!dest_valid || input.sink == crossfeed_index || input.sink == easyeffects_index) continue;
        std::string cmd = "pactl move-sink-input " + std::to_string(input.index) +
            " \"" + destination + "\" 2>/dev/null";
        if (system(cmd.c_str()) == 0) ++moves;
    }
    return moves;
}

// Distinct application identities currently routed, with their routing state.
struct AppStatus {
    std::string name;
    bool excluded = false;
    bool on_crossfeed = false;
};

inline std::vector<AppStatus> list_app_statuses(const std::vector<SinkInput>& inputs,
                                                const std::set<std::string>& excluded,
                                                long long crossfeed_index) {
    std::vector<AppStatus> statuses;
    std::set<std::string> seen;
    for (const auto& input : inputs) {
        std::string name = input.app_name.empty() ? input.node_name : input.app_name;
        if (name.empty() || !seen.insert(name).second) continue;
        AppStatus status;
        status.name = name;
        status.excluded = input_excluded(input, excluded);
        status.on_crossfeed = input.sink == crossfeed_index;
        statuses.push_back(status);
    }
    return statuses;
}

} // namespace crossfeed
