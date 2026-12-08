#include "pulse_backend.hpp"
#include <iostream>
#include <cstring>
#include <cctype>
#include <chrono>
#include <thread>
#include <pulse/error.h>

namespace crossfeed {

static inline void run_sys_cmd(const std::string& cmd) {
    int res = system(cmd.c_str());
    (void)res;
}

static bool is_crossfeed_sink_name(const std::string& name) {
    return name == "crossfeed" || name == "crossfeed_sink" ||
           name == "Crossfeed" || name == "crossfeed-dsp";
}

PulseBackend::PulseBackend() = default;

PulseBackend::~PulseBackend() {
    cleanup();
}

struct ContextQuery {
    pa_mainloop* ml = nullptr;
    pa_mainloop_api* api = nullptr;
    std::string default_sink;
    std::vector<SinkDevice> sinks;
    bool server_info_done = false;
    bool sink_list_done = false;
    bool done = false;
    bool error = false;
};

static void server_info_cb(pa_context* /*c*/, const pa_server_info* i, void* userdata) {
    auto* q = static_cast<ContextQuery*>(userdata);
    if (!i) {
        q->error = true;
        q->done = true;
        return;
    }
    if (i->default_sink_name) {
        q->default_sink = i->default_sink_name;
    }
    q->server_info_done = true;
    if (q->sink_list_done) {
        q->done = true;
    }
}

static void sink_list_cb(pa_context* /*c*/, const pa_sink_info* i, int eol, void* userdata) {
    auto* q = static_cast<ContextQuery*>(userdata);
    if (eol < 0) {
        q->error = true;
        q->done = true;
        return;
    }
    if (eol > 0) {
        q->sink_list_done = true;
        if (q->server_info_done) {
            q->done = true;
        }
        return;
    }
    if (i) {
        SinkDevice s;
        s.name = i->name ? i->name : "";
        s.description = i->description ? i->description : "";
        q->sinks.push_back(s);
    }
}

static void context_state_cb(pa_context* c, void* userdata) {
    auto* q = static_cast<ContextQuery*>(userdata);
    pa_context_state_t state = pa_context_get_state(c);
    switch (state) {
        case PA_CONTEXT_READY:
            if (pa_operation* op = pa_context_get_server_info(c, server_info_cb, userdata)) {
                pa_operation_unref(op);
            }
            if (pa_operation* op = pa_context_get_sink_info_list(c, sink_list_cb, userdata)) {
                pa_operation_unref(op);
            }
            break;
        case PA_CONTEXT_FAILED:
            q->error = true;
            q->done = true;
            break;
        case PA_CONTEXT_TERMINATED:
            q->done = true;
            break;
        default:
            break;
    }
}

bool PulseBackend::query_sinks(std::string& default_sink, std::vector<SinkDevice>& sinks) {
    ContextQuery q;
    q.ml = pa_mainloop_new();
    if (!q.ml) return false;
    q.api = pa_mainloop_get_api(q.ml);

    pa_context* ctx = pa_context_new(q.api, "CrossfeedSinkDiscovery");
    if (!ctx) {
        pa_mainloop_free(q.ml);
        return false;
    }

    pa_context_set_state_callback(ctx, context_state_cb, &q);
    if (pa_context_connect(ctx, nullptr, PA_CONTEXT_NOFLAGS, nullptr) < 0) {
        pa_context_unref(ctx);
        pa_mainloop_free(q.ml);
        return false;
    }

    auto start = std::chrono::steady_clock::now();
    while (!q.done && !q.error) {
        if (pa_mainloop_prepare(q.ml, 50000) < 0 ||
            pa_mainloop_poll(q.ml) < 0 ||
            pa_mainloop_dispatch(q.ml) < 0) {
            q.error = true;
            break;
        }
        if (std::chrono::steady_clock::now() - start > std::chrono::seconds(2)) {
            break; // timeout
        }
    }

    pa_context_disconnect(ctx);
    pa_context_unref(ctx);
    pa_mainloop_free(q.ml);

    if (q.error || !q.done) return false;

    default_sink = q.default_sink;
    sinks = q.sinks;
    for (auto& s : sinks) {
        s.is_default = (s.name == default_sink);
    }
    return true;
}

std::vector<SinkDevice> PulseBackend::list_sinks() {
    std::string def;
    std::vector<SinkDevice> all_sinks;
    query_sinks(def, all_sinks);
    std::vector<SinkDevice> physical;
    for (auto& s : all_sinks) {
        if (is_crossfeed_sink_name(s.name)) continue;
        if (!active_target_.empty()) {
            s.is_default = (s.name == active_target_);
        }
        physical.push_back(std::move(s));
    }
    return physical;
}

// Index of the crossfeed virtual sink, or empty when it is not listed. Used so
// only the streams this instance actually captured are ever moved — never
// streams playing on unrelated devices.
static std::string crossfeed_sink_index() {
    FILE* fp = popen("pactl list short sinks 2>/dev/null | awk '$2 == \"crossfeed\" {print $1; exit}'", "r");
    if (!fp) return {};
    char buf[64] = {0};
    const bool read_ok = fgets(buf, sizeof(buf), fp) != nullptr;
    pclose(fp);
    if (!read_ok) return {};
    std::string index = buf;
    while (!index.empty() && std::isspace(static_cast<unsigned char>(index.back()))) index.pop_back();
    for (char c : index)
        if (!std::isdigit(static_cast<unsigned char>(c))) return {};
    return index;
}

bool PulseBackend::load_null_sink() {
    // 1. Check if module-null-sink for crossfeed is already loaded
    FILE* fp = popen("pactl list short modules 2>/dev/null | awk '/module-null-sink/ && /(^|[[:space:]])sink_name=crossfeed([[:space:]]|$)/ {print $1; exit}'", "r");
    if (fp) {
        char buf[64] = {0};
        if (fgets(buf, sizeof(buf), fp)) {
            try {
                null_sink_module_index_ = std::stoul(buf);
                own_module_ = false;
                pclose(fp);
                return true;
            } catch (...) {}
        }
        pclose(fp);
    }

    if (null_sink_module_index_ == PA_INVALID_INDEX) {
        // 2. Load module-null-sink
        fp = popen("pactl load-module module-null-sink sink_name=crossfeed sink_properties=device.description=Crossfeed 2>/dev/null", "r");
        if (!fp) return false;
        char buf[64] = {0};
        if (fgets(buf, sizeof(buf), fp)) {
            try {
                null_sink_module_index_ = std::stoul(buf);
                own_module_ = true;
            } catch (...) {}
        }
        pclose(fp);
    }

    if (null_sink_module_index_ == PA_INVALID_INDEX) {
        return false;
    }

    // 3. Migrate streams playing on other devices into crossfeed so ongoing
    // audio is processed immediately. Streams already on crossfeed or on an
    // intermediate filter sink (EasyEffects) are never touched.
    const std::string cf_idx = crossfeed_sink_index();
    if (cf_idx.empty()) {
        std::cerr << "[crossfeed] Crossfeed sink not listed; leaving stream routing untouched.\n";
        return true;
    }
    std::string init_move_cmd =
        "ee_idx=$(pactl list short sinks 2>/dev/null | awk '$2 == \"easyeffects_sink\" {print $1; exit}'); "
        "pactl list short sink-inputs 2>/dev/null | while read -r id s_idx rest; do "
        "  [ -n \"$id\" ] && [ -n \"$s_idx\" ] && [ \"$s_idx\" != \"" + cf_idx + "\" ] && [ \"$s_idx\" != \"$ee_idx\" ] && pactl move-sink-input \"$id\" crossfeed 2>/dev/null; "
        "done";
    run_sys_cmd(init_move_cmd);

    // 4. Set crossfeed as default sink
    run_sys_cmd("pactl set-default-sink crossfeed 2>/dev/null");
    return true;
}

static bool is_valid_sink_name(const std::string& name) {
    if (name.empty() || name.length() > 256) return false;
    for (char c : name) {
        const unsigned char u = static_cast<unsigned char>(c);
        if (!std::isalnum(u) && c != '_' && c != '-' && c != '.' && c != ':' && c != ' ')
            return false;
    }
    return true;
}

void PulseBackend::unload_null_sink() {
    if (null_sink_module_index_ == PA_INVALID_INDEX) return;

    std::string restore_sink = original_default_sink_;
    if (restore_sink.empty() || is_crossfeed_sink_name(restore_sink)) {
        restore_sink = active_target_;
    }
    if (!restore_sink.empty() && !is_valid_sink_name(restore_sink)) {
        std::cerr << "[crossfeed] Refusing to restore malformed sink name.\n";
        restore_sink.clear();
    }
    if (!restore_sink.empty() && !is_crossfeed_sink_name(restore_sink)) {
        // Restore only the streams this instance moved onto crossfeed; other
        // devices' playback must not be hijacked on teardown.
        const std::string cf_idx = crossfeed_sink_index();
        if (cf_idx.empty()) {
            std::cerr << "[crossfeed] Crossfeed sink already unlisted; sink inputs left in place.\n";
        } else {
            std::string move_cmd =
                "pactl list short sink-inputs 2>/dev/null | while read -r id s_idx rest; do "
                "  [ -n \"$id\" ] && [ -n \"$s_idx\" ] && [ \"$s_idx\" = \"" + cf_idx + "\" ] && pactl move-sink-input \"$id\" \"" + restore_sink + "\" 2>/dev/null; "
                "done";
            run_sys_cmd(move_cmd);
        }
        std::string def_cmd = "pactl set-default-sink \"" + restore_sink + "\" 2>/dev/null";
        run_sys_cmd(def_cmd);
    }

    if (own_module_) {
        run_sys_cmd("pactl unload-module " + std::to_string(null_sink_module_index_) + " >/dev/null 2>&1");
    }
    null_sink_module_index_ = PA_INVALID_INDEX;
    own_module_ = false;
}

std::string PulseBackend::resolve_target_sink(const std::string& requested, const std::string& default_sink, const std::vector<SinkDevice>& sinks) {
    // If explicit target requested and not self, check if it exists
    if (!requested.empty() && requested != "auto" && !is_crossfeed_sink_name(requested)) {
        for (const auto& s : sinks) {
            if (s.name == requested) {
                return requested;
            }
        }
        std::cerr << "[crossfeed] Requested target sink '" << requested << "' not found, falling back to auto." << std::endl;
    }

    // If default sink is valid and NOT self, use default sink!
    if (!default_sink.empty() && !is_crossfeed_sink_name(default_sink)) {
        return default_sink;
    }

    // Otherwise, default sink IS self (user set Crossfeed as system default!)
    // Select the best non-crossfeed physical sink from the system
    std::string fallback;
    for (const auto& s : sinks) {
        if (!is_crossfeed_sink_name(s.name)) {
            if (fallback.empty()) fallback = s.name;
            std::string lower = s.name + " " + s.description;
            for (char& c : lower) c = std::tolower(static_cast<unsigned char>(c));
            if (lower.find("hdmi") == std::string::npos &&
                (lower.find("headphone") != std::string::npos ||
                 lower.find("speaker") != std::string::npos ||
                 lower.find("analog") != std::string::npos)) {
                std::cout << "[crossfeed] Default sink is Crossfeed. Routing playback to physical sink: "
                          << s.name << " (" << s.description << ")" << std::endl;
                return s.name;
            }
        }
    }

    if (!fallback.empty()) {
        std::cout << "[crossfeed] Default sink is Crossfeed. Routing playback to physical sink: "
                  << fallback << std::endl;
        return fallback;
    }

    return "";
}

bool PulseBackend::init(CrossfeedDSP* dsp, const std::string& target_sink, uint32_t sample_rate, uint32_t buffer_frames) {
    cleanup();
    stop_requested_.store(false, std::memory_order_release);
    if (!dsp || buffer_frames == 0 || buffer_frames > 65536 ||
        !CrossfeedDSP::valid_sample_rate(static_cast<float>(sample_rate))) {
        return false;
    }

    dsp_ = dsp;
    requested_target_ = target_sink.empty() ? "auto" : target_sink;
    sample_rate_ = sample_rate;
    buffer_frames_ = buffer_frames;

    // 1. Discover sinks and resolve target
    std::string default_sink;
    std::vector<SinkDevice> sinks;
    if (!query_sinks(default_sink, sinks)) {
        std::cerr << "[crossfeed] Failed to query sound server for sinks." << std::endl;
        return false;
    }

    active_target_ = resolve_target_sink(requested_target_, default_sink, sinks);
    if (active_target_.empty()) {
        std::cerr << "[crossfeed] Error: No suitable playback sink found." << std::endl;
        return false;
    }

    original_default_sink_ = default_sink;
    if (is_crossfeed_sink_name(original_default_sink_) || original_default_sink_.empty()) {
        original_default_sink_ = active_target_;
    }

    std::cout << "[crossfeed] Active output target: " << active_target_ << std::endl;

    // 2. Ensure virtual sink exists
    if (!load_null_sink()) {
        std::cerr << "[crossfeed] Failed to create or find 'crossfeed' virtual sink." << std::endl;
        return false;
    }

    const auto req = dsp_->get_requested_params();
    if (!dsp_->set_all_params(static_cast<float>(sample_rate_), req.level_db, req.freq_hz,
                              req.delay_us, req.enabled, req.limiter)) {
        cleanup();
        return false;
    }
    return true;
}

bool PulseBackend::run() {
    if (!dsp_ || active_target_.empty()) {
        return false;
    }
    if (stop_requested_.load(std::memory_order_acquire)) {
        cleanup();
        return true;
    }

    pa_sample_spec ss;
    ss.format = PA_SAMPLE_FLOAT32LE;
    ss.rate = sample_rate_;
    ss.channels = 2;

    pa_buffer_attr ba;
    ba.maxlength = static_cast<uint32_t>(-1);
    ba.tlength = buffer_frames_ * 2 * sizeof(float) * 2;
    ba.prebuf = static_cast<uint32_t>(-1);
    ba.minreq = static_cast<uint32_t>(-1);
    ba.fragsize = buffer_frames_ * sizeof(float) * 2;

    int error = 0;
    std::string monitor_source = "crossfeed.monitor";

    rec_stream_ = pa_simple_new(
        nullptr,
        "Crossfeed",
        PA_STREAM_RECORD,
        monitor_source.c_str(),
        "Crossfeed Capture",
        &ss,
        nullptr,
        &ba,
        &error
    );

    if (!rec_stream_) {
        std::cerr << "[crossfeed] Failed to create record stream from " << monitor_source
                  << ": " << pa_strerror(error) << std::endl;
        cleanup();
        return false;
    }

    play_stream_ = pa_simple_new(
        nullptr,
        "Crossfeed",
        PA_STREAM_PLAYBACK,
        active_target_.c_str(),
        "Crossfeed Output",
        &ss,
        nullptr,
        &ba,
        &error
    );

    if (!play_stream_) {
        std::cerr << "[crossfeed] Failed to create playback stream to " << active_target_
                  << ": " << pa_strerror(error) << std::endl;
        cleanup();
        return false;
    }

    running_.store(true, std::memory_order_release);
    std::cout << "[crossfeed] Engine started. Processing audio ("
              << sample_rate_ << " Hz, " << buffer_frames_ << " frames/buffer)..." << std::endl;

    std::vector<float> in_buf(buffer_frames_ * 2);
    std::vector<float> out_buf(buffer_frames_ * 2);
    const size_t bytes = buffer_frames_ * sizeof(float) * 2;
    bool fatal_error = false;

    int blocks = 0;
    while (!stop_requested_.load(std::memory_order_acquire)) {
        if (pa_simple_read(rec_stream_, in_buf.data(), bytes, &error) < 0) {
            if (!stop_requested_.load(std::memory_order_acquire)) {
                std::cerr << "[crossfeed] Record error: " << pa_strerror(error) << std::endl;
                fatal_error = true;
            }
            break;
        }

        dsp_->process_interleaved(in_buf.data(), out_buf.data(), buffer_frames_);

        if (pa_simple_write(play_stream_, out_buf.data(), bytes, &error) < 0) {
            if (!stop_requested_.load(std::memory_order_acquire)) {
                std::cerr << "[crossfeed] Playback error: " << pa_strerror(error) << std::endl;
                fatal_error = true;
            }
            break;
        }
        // Poll both streams' reported latency every ~10 blocks (500 ms at
        // 256/48k): worker thread, control-side only, sum of both paths.
        if (++blocks % 10 == 0) {
            pa_usec_t capture_us = 0, playback_us = 0;
            int latency_error = 0;
            capture_us = pa_simple_get_latency(rec_stream_, &latency_error);
            const bool capture_ok = capture_us != static_cast<pa_usec_t>(-1);
            playback_us = capture_ok ? pa_simple_get_latency(play_stream_, &latency_error) : 0;
            const bool playback_ok = playback_us != static_cast<pa_usec_t>(-1);
            reported_latency_us_.store(
                capture_ok && playback_ok && capture_us + playback_us <= 0xFFFFFFFFu
                    ? static_cast<uint32_t>(capture_us + playback_us)
                    : 0,
                std::memory_order_relaxed);
        }
    }
    reported_latency_us_.store(0, std::memory_order_relaxed);

    running_.store(false, std::memory_order_release);
    cleanup();
    return !fatal_error || stop_requested_.load(std::memory_order_acquire);
}

void PulseBackend::stop() {
    stop_requested_.store(true, std::memory_order_release);
}

void PulseBackend::cleanup() {
    running_.store(false);
    unload_null_sink();
    if (play_stream_) {
        // Do not drain on cancellation: the owner is closing the stream.
        pa_simple_free(play_stream_);
        play_stream_ = nullptr;
    }
    if (rec_stream_) {
        pa_simple_free(rec_stream_);
        rec_stream_ = nullptr;
    }
}

} // namespace crossfeed
